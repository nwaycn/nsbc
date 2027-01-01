//! CDR history query (REQ-WEB-004 extension / REQ-WEB-013 persistence layer).
//!
//! Depends on the database pool configured via the NSBC_DB_DSN env var. When not
//! configured or initialization fails, all endpoints return 503 Service Unavailable,
//! and the front-end shows a "persistence not configured" prompt.
//!
//! GET /cdrs — paginated query with caller/callee/time window filters (L0 read-only)

use std::sync::Arc;

use axum::extract::{Extension, Query, State};
use axum::http::{header, StatusCode};
use axum::response::{IntoResponse, Response};
use axum::routing::get;
use axum::{Json, Router};
use serde::Deserialize;
use serde_json::{json, Value};

use crate::auth::Identity;
use crate::db::{CdrQuery, CdrRow};
use crate::error::{ApiError, ApiResult};
use crate::{AppState, CoreApi};

pub fn router<C>() -> Router<Arc<AppState<C>>>
where
    C: CoreApi + Clone + 'static,
{
    Router::new()
        .route("/cdrs", get(list_cdrs::<C>))
        .route("/cdrs/export", get(export_cdrs::<C>))
}

#[derive(Deserialize)]
pub struct CdrQueryParams {
    pub caller: Option<String>,
    pub callee: Option<String>,
    /// Call-ID LIKE 搜索
    pub call_id: Option<String>,
    /// 源 IP LIKE 搜索（从 metadata JSON 解析，Rust 侧 filter）
    pub from_ip: Option<String>,
    pub from: Option<String>,
    pub to: Option<String>,
    /// 通话时长范围（秒）
    pub duration_min: Option<i64>,
    pub duration_max: Option<i64>,
    #[serde(default = "default_limit")]
    pub limit: Option<u32>,
    #[serde(default)]
    pub offset: Option<u32>,
    /* REQ-SEC-005: disposition + is_malicious filters（前端 Tab 分流） */
    pub disposition: Option<String>,
    /// `malicious=1` → 只看恶意；`malicious=0` → 只看正常；不提供 → 全部
    pub malicious: Option<u8>,
    /// 排序：sort_by=duration|answer|caller|callee|start_time（默认 start_time），sort_dir=asc|desc（默认 desc）
    pub sort_by: Option<String>,
    pub sort_dir: Option<String>,
    /* ---- 需求 V1.2 §7.2 增量参数 ---- */
    /// 按 start_ms 过滤，左闭右开
    pub from_ms: Option<i64>,
    pub to_ms: Option<i64>,
    /// 主叫 / 被叫模糊匹配（独立于 caller / callee 精确前缀口径）
    pub caller_like: Option<String>,
    pub callee_like: Option<String>,
    pub account_key: Option<String>,
    /// 来源方向：只接受 inbound | outbound
    pub dir: Option<String>,
    pub trunk_in: Option<String>,
    pub trunk_out: Option<String>,
    pub rule_id: Option<i64>,
    pub rate_plan_id: Option<i64>,
    pub charge_min_uc: Option<i64>,
    pub charge_max_uc: Option<i64>,
    /// 三态：不传=全部；true=billsec>0；false=billsec=0
    pub answered: Option<bool>,
}
fn default_limit() -> Option<u32> { Some(20) }

impl CdrQueryParams {
    fn into_query(self) -> CdrQuery {
        // caller_like / callee_like 优先于 caller / callee（同一字段，模糊 VS 精确由前端选）
        let caller = self.caller_like.or(self.caller);
        let callee = self.callee_like.or(self.callee);
        CdrQuery {
            caller,
            callee,
            call_id: self.call_id,
            from_ip: self.from_ip,
            from: self.from,
            to: self.to,
            duration_min: self.duration_min,
            duration_max: self.duration_max,
            limit: self.limit.unwrap_or(20),
            offset: self.offset.unwrap_or(0),
            disposition: self.disposition,
            is_malicious: self.malicious,
            sort_by: self.sort_by,
            sort_dir: self.sort_dir,
            from_ms: self.from_ms,
            to_ms: self.to_ms,
            account_key: self.account_key,
            dir: self.dir.filter(|d| d == "inbound" || d == "outbound"),
            trunk_in: self.trunk_in,
            trunk_out: self.trunk_out,
            rule_id: self.rule_id,
            rate_plan_id: self.rate_plan_id,
            charge_min_uc: self.charge_min_uc,
            charge_max_uc: self.charge_max_uc,
            answered: self.answered,
            tenant_id: None,
        }
    }
}

/// GET /api/v1/cdrs — paginated CDR history (L0 read-only).
///
/// Response format: `{ items: [...], total: N }`; returns 503 when DB is not configured.
///
/// All filter params:
///   caller / callee / call_id / from_ip  → SQL LIKE / Rust metadata LIKE
///   from / to                            → start_time range
///   duration_min / duration_max          → duration_sec range
///   disposition=answered|failed|busy     → cause_text = ?
///   malicious=1|0                        → is_malicious filter（metadata JSON）
///   sort_by=duration|answer|caller|callee|start_time  sort_dir=asc|desc
///
/// ★ P1-32: 租户过滤强制生效 — JWT 的 tenant_id 必须匹配；
///   L0 平台管理员（tenant=None）不受限。
async fn list_cdrs<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    /* ★ P1-32: 从 Identity 取 tenant_id */
    Extension(Identity(access)): Extension<Identity>,
    Query(p): Query<CdrQueryParams>,
) -> ApiResult<Json<Value>> {
    if !st.db.is_available() {
        return Err(ApiError::DbUnavailable);
    }
    let mut q = p.into_query();
    /* ★ P1-32: tenant_id 进查询；None = 不追加过滤（L2 平台管理员跨租户）*/
    q.tenant_id = access.tenant_id;
    let (rows, total) = st
        .db
        .query_cdrs(&q)
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(Json(json!({
        "items": rows,
        "total": total,
    })))
}

/// GET /api/v1/cdrs/export — CDR 明细 CSV（需求 V1.2 FR-CDR-15）。
///
/// 与 `/report/export` 职责分离：前者导明细、后者导聚合表。
/// 上限 `NSBC_CDR_EXPORT_MAX_ROWS`（默认 100000），超限返回 413。
async fn export_cdrs<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Extension(Identity(access)): Extension<Identity>,
    Query(p): Query<CdrQueryParams>,
) -> Result<Response, ApiError> {
    if !st.db.is_available() {
        return Err(ApiError::DbUnavailable);
    }
    let max_rows: u32 = std::env::var("NSBC_CDR_EXPORT_MAX_ROWS")
        .ok()
        .and_then(|v| v.parse::<u32>().ok())
        .unwrap_or(100_000)
        .max(1);

    let mut q = p.into_query();
    q.tenant_id = access.tenant_id;
    q.offset = 0;
    q.limit = max_rows;

    let (rows, total) = st
        .db
        .query_cdrs(&q)
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    if total > max_rows as i64 {
        return Ok((
            StatusCode::PAYLOAD_TOO_LARGE,
            Json(json!({
                "code": "EXPORT_TOO_LARGE",
                "message": format!(
                    "matched {} rows > limit {} (NSBC_CDR_EXPORT_MAX_ROWS); 请缩小时间范围",
                    total, max_rows
                ),
            })),
        )
            .into_response());
    }

    let body = cdr_csv(&rows);
    let mut out = String::with_capacity(body.len() + 3);
    out.push('\u{feff}'); // UTF-8 BOM
    out.push_str(&body);
    Ok((
        StatusCode::OK,
        [
            (header::CONTENT_TYPE, "text/csv; charset=utf-8".to_string()),
            (
                header::CONTENT_DISPOSITION,
                "attachment; filename=\"cdrs.csv\"".to_string(),
            ),
        ],
        out,
    )
        .into_response())
}

/// 微元 → 元 4 位（整数运算）。
fn yuan(uc: i64) -> String {
    let neg = uc < 0;
    let a = uc.unsigned_abs();
    format!("{}{}.{:04}", if neg { "-" } else { "" }, a / 1_000_000, (a % 1_000_000) / 100)
}

fn csv_field(s: &str) -> String {
    if s.contains(',') || s.contains('"') || s.contains('\n') || s.contains('\r') {
        format!("\"{}\"", s.replace('"', "\"\""))
    } else {
        s.to_string()
    }
}

fn cdr_csv(rows: &[CdrRow]) -> String {
    let mut s = String::from(
        "开始时间,主叫,被叫,A腿号码,B腿号码,计费方向,来源方向,账户,入中继,出中继,规则,费率组,前缀,计费秒,费用(元),终止原因\n",
    );
    for r in rows {
        // 计费方向（bill_inbound）：1=入中继 / 0=出中继 / NULL=内部或未知
        let bill_dir = match r.bill_inbound {
            Some(1) => "入中继",
            Some(0) => "出中继",
            _ => "内部/未计费",
        };
        let rule = match (r.rule_id, r.rule_name.as_deref()) {
            (Some(0), _) | (None, _) => "未命中规则".to_string(),
            (Some(id), Some(name)) => name.to_string(),
            (Some(id), None) => format!("规则#{}", id),
        };
        s.push_str(&format!(
            "{},{},{},{},{},{},{},{},{},{},{},{},{},{},{},{}\n",
            csv_field(&r.start_time),
            csv_field(r.caller.as_deref().unwrap_or("")),
            csv_field(r.callee.as_deref().unwrap_or("")),
            csv_field(r.a_leg_number.as_deref().unwrap_or("")),
            csv_field(r.b_leg_number.as_deref().unwrap_or("")),
            bill_dir,
            csv_field(r.dir.as_deref().unwrap_or("")),
            csv_field(r.account_key.as_deref().unwrap_or("")),
            csv_field(r.trunk_in.as_deref().unwrap_or("")),
            csv_field(r.trunk_out.as_deref().unwrap_or("")),
            csv_field(&rule),
            r.rate_plan_id.map(|v| v.to_string()).unwrap_or_default(),
            csv_field(r.matched_prefix.as_deref().unwrap_or("")),
            r.billsec.unwrap_or(0),
            yuan(r.charge_uc.unwrap_or(0)),
            csv_field(r.cause_text.as_deref().unwrap_or("")),
        ));
    }
    s
}
