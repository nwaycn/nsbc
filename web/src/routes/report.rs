//! 财务报表 REST（需求 V1.2 §7.1）：
//!   GET /api/v1/report/summary | trend | trunk-ranking | rule-ranking |
//!       account-ranking | rate-plan-ranking | reconcile | export
//!
//! 口径全部在 `db::billing_report` 落地（金额微元、后端不做除法）；
//! 本文件只做参数解析、400 校验与 CSV 渲染。

use std::sync::Arc;

use axum::extract::{Query, State};
use axum::http::{header, StatusCode};
use axum::response::{IntoResponse, Response};
use axum::routing::get;
use axum::{Json, Router};
use serde::Deserialize;
use serde_json::{json, Value};

use crate::db::billing_report::{ReportFilter, TIMEZONE};
use crate::error::{ApiError, ApiResult};
use crate::{AppState, CoreApi};

pub fn router<C>() -> Router<Arc<AppState<C>>>
where
    C: CoreApi + Clone + 'static,
{
    Router::new()
        .route("/report/summary", get(summary::<C>))
        .route("/report/trend", get(trend::<C>))
        .route("/report/trunk-ranking", get(trunk_ranking::<C>))
        .route("/report/rule-ranking", get(rule_ranking::<C>))
        .route("/report/account-ranking", get(account_ranking::<C>))
        .route("/report/rate-plan-ranking", get(rate_plan_ranking::<C>))
        .route("/report/reconcile", get(reconcile::<C>))
        .route("/report/export", get(export::<C>))
}

#[derive(Deserialize)]
pub struct ReportParams {
    pub from_ms: Option<i64>,
    pub to_ms: Option<i64>,
    /// 逗号分隔多值（`account_key=a,b`）；前端多选按此拼装
    pub account_key: Option<String>,
    /// 来源方向：inbound / outbound（internal / unknown 通过不传看到）
    pub dir: Option<String>,
    pub trunk_in: Option<String>,
    pub trunk_out: Option<String>,
    /// 逗号分隔；允许 0（未命中规则）
    pub rule_id: Option<String>,
    /// 中继排行方向：inbound / outbound（必填）
    pub trunk_dir: Option<String>,
    pub limit: Option<i64>,
    pub sort_by: Option<String>,
    pub sort_dir: Option<String>,
    /// 导出类型（query 名 `type`）
    #[serde(rename = "type")]
    pub kind: Option<String>,
}

fn split_csv(raw: &Option<String>) -> Vec<String> {
    raw.as_deref()
        .map(|s| {
            s.split(',')
                .map(|x| x.trim())
                .filter(|x| !x.is_empty())
                .map(str::to_string)
                .collect()
        })
        .unwrap_or_default()
}

fn split_i64(raw: &Option<String>) -> Vec<i64> {
    split_csv(raw).into_iter().filter_map(|x| x.parse::<i64>().ok()).collect()
}

/// 组筛选条件；`from_ms/to_ms` 必填（缺参 400，§7.1 / D-17）。
fn parse_filter(p: &ReportParams) -> Result<ReportFilter, ApiError> {
    let (Some(from_ms), Some(to_ms)) = (p.from_ms, p.to_ms) else {
        return Err(ApiError::BadRequest(
            "from_ms / to_ms are required (left-closed right-open [from, to))".into(),
        ));
    };
    if to_ms <= from_ms {
        return Err(ApiError::BadRequest("to_ms must be greater than from_ms".into()));
    }
    Ok(ReportFilter {
        from_ms,
        to_ms,
        account_keys: split_csv(&p.account_key),
        dir: p.dir.clone().filter(|d| d == "inbound" || d == "outbound"),
        trunk_ins: split_csv(&p.trunk_in),
        trunk_outs: split_csv(&p.trunk_out),
        rule_ids: split_i64(&p.rule_id),
    })
}

fn limit_of(p: &ReportParams) -> i64 {
    p.limit.unwrap_or(20).clamp(1, 200)
}

/// 微元 → 元 4 位（整数运算，避免浮点误差）。
fn yuan(uc: i64) -> String {
    let neg = uc < 0;
    let a = uc.unsigned_abs();
    let int = a / 1_000_000;
    let frac = (a % 1_000_000) / 100;
    format!("{}{}.{:04}", if neg { "-" } else { "" }, int, frac)
}

fn csv_field(s: &str) -> String {
    if s.contains(',') || s.contains('"') || s.contains('\n') || s.contains('\r') {
        format!("\"{}\"", s.replace('"', "\"\""))
    } else {
        s.to_string()
    }
}

fn csv_response(filename: String, body: String) -> Response {
    let mut out = String::with_capacity(body.len() + 3);
    out.push('\u{feff}'); // UTF-8 BOM：Excel 中文不乱码
    out.push_str(&body);
    (
        StatusCode::OK,
        [
            (header::CONTENT_TYPE, "text/csv; charset=utf-8".to_string()),
            (
                header::CONTENT_DISPOSITION,
                format!("attachment; filename=\"{}\"", filename),
            ),
        ],
        out,
    )
        .into_response()
}

async fn summary<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Query(p): Query<ReportParams>,
) -> ApiResult<Json<Value>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let f = parse_filter(&p)?;
    let s = st.db.report_summary(&f).await.map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(Json(serde_json::to_value(s).map_err(|e| ApiError::Db(e.to_string()))?))
}

async fn trend<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Query(p): Query<ReportParams>,
) -> ApiResult<Json<Value>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let f = parse_filter(&p)?;
    let rows = st.db.report_trend(&f).await.map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(Json(json!({ "timezone": TIMEZONE, "items": rows })))
}

async fn trunk_ranking<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Query(p): Query<ReportParams>,
) -> ApiResult<Json<Value>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let f = parse_filter(&p)?;
    let trunk_dir = p
        .trunk_dir
        .as_deref()
        .filter(|d| *d == "inbound" || *d == "outbound")
        .ok_or_else(|| ApiError::BadRequest("trunk_dir is required (inbound|outbound)".into()))?;
    let rows = st
        .db
        .report_trunk_ranking(
            &f,
            trunk_dir,
            limit_of(&p),
            p.sort_by.as_deref().unwrap_or("revenue_uc"),
            p.sort_dir.as_deref().unwrap_or("desc"),
        )
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(Json(json!({ "timezone": TIMEZONE, "trunk_dir": trunk_dir, "items": rows })))
}

async fn rule_ranking<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Query(p): Query<ReportParams>,
) -> ApiResult<Json<Value>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let f = parse_filter(&p)?;
    let rows = st
        .db
        .report_rule_ranking(&f, limit_of(&p))
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(Json(json!({ "timezone": TIMEZONE, "items": rows })))
}

async fn account_ranking<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Query(p): Query<ReportParams>,
) -> ApiResult<Json<Value>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let f = parse_filter(&p)?;
    let rows = st
        .db
        .report_account_ranking(&f, limit_of(&p))
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(Json(json!({ "timezone": TIMEZONE, "items": rows })))
}

async fn rate_plan_ranking<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Query(p): Query<ReportParams>,
) -> ApiResult<Json<Value>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let f = parse_filter(&p)?;
    let rows = st
        .db
        .report_rate_plan_ranking(&f, limit_of(&p))
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(Json(json!({ "timezone": TIMEZONE, "items": rows })))
}

async fn reconcile<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Query(p): Query<ReportParams>,
) -> ApiResult<Json<Value>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let f = parse_filter(&p)?;
    let r = st.db.report_reconcile(&f).await.map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(Json(json!({ "timezone": TIMEZONE, "reconcile": r })))
}

/// 聚合表 CSV 导出（不设行数上限，结果集天然 ≤ limit 行）。
async fn export<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Query(p): Query<ReportParams>,
) -> Result<Response, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let f = parse_filter(&p)?;
    let kind = p.kind.as_deref().unwrap_or("");
    let limit = limit_of(&p);
    let (body, name) = match kind {
        "trunk-ranking" => {
            let trunk_dir = p.trunk_dir.as_deref()
                .filter(|d| *d == "inbound" || *d == "outbound")
                .ok_or_else(|| ApiError::BadRequest(
                    "trunk_dir is required when type=trunk-ranking (inbound|outbound)".into()))?;
            let rows = st.db
                .report_trunk_ranking(&f, trunk_dir, limit,
                                     p.sort_by.as_deref().unwrap_or("revenue_uc"),
                                     p.sort_dir.as_deref().unwrap_or("desc"))
                .await.map_err(|e| ApiError::Db(e.to_string()))?;
            let mut s = String::from("中继,方向,总话单,已接通,通话时长(秒),收入(元)\n");
            for r in rows {
                s.push_str(&format!(
                    "{},{},{},{},{},{}\n",
                    csv_field(r.trunk_name.as_deref().unwrap_or("未知中继")),
                    csv_field(&r.trunk_dir),
                    r.total_calls,
                    r.answered_calls,
                    r.billsec_sum,
                    yuan(r.revenue_uc),
                ));
            }
            (s, format!("report_trunk_{}_{}.csv", trunk_dir, f.from_ms))
        }
        "rule-ranking" => {
            let rows = st.db
                .report_rule_ranking(&f, limit)
                .await.map_err(|e| ApiError::Db(e.to_string()))?;
            let mut s = String::from("规则ID,规则名,匹配式,总话单,已接通,通话时长(秒),收入(元)\n");
            for r in rows {
                let rn = r.rule_name.clone()
                    .unwrap_or_else(|| format!("规则#{}", r.rule_id));
                s.push_str(&format!(
                    "{},{},{},{},{},{},{}\n",
                    r.rule_id,
                    csv_field(&rn),
                    csv_field(r.match_expr.as_deref().unwrap_or("")),
                    r.total_calls,
                    r.answered_calls,
                    r.billsec_sum,
                    yuan(r.revenue_uc),
                ));
            }
            (s, format!("report_rule_{}.csv", f.from_ms))
        }
        "account-ranking" => {
            let rows = st.db
                .report_account_ranking(&f, limit)
                .await.map_err(|e| ApiError::Db(e.to_string()))?;
            let mut s = String::from(
                "账户,显示名,当前余额(元),收入(元),充值(元),返还(元),调账(元)\n",
            );
            for r in rows {
                s.push_str(&format!(
                    "{},{},{},{},{},{},{}\n",
                    csv_field(r.account_key.as_deref().unwrap_or("")),
                    csv_field(r.display_name.as_deref().unwrap_or("")),
                    yuan(r.balance_current_uc),
                    yuan(r.revenue_uc),
                    yuan(r.topup_uc),
                    yuan(r.refund_uc),
                    yuan(r.adjust_uc),
                ));
            }
            (s, format!("report_account_{}.csv", f.from_ms))
        }
        "rate-plan-ranking" => {
            let rows = st.db
                .report_rate_plan_ranking(&f, limit)
                .await.map_err(|e| ApiError::Db(e.to_string()))?;
            let mut s = String::from("费率组ID,费率组名,前缀,方向,周期数,收入(元)\n");
            for r in rows {
                s.push_str(&format!(
                    "{},{},{},{},{},{}\n",
                    r.rate_plan_id,
                    csv_field(r.plan_name.as_deref().unwrap_or("")),
                    csv_field(r.matched_prefix.as_deref().unwrap_or("")),
                    csv_field(r.dir.as_deref().unwrap_or("")),
                    r.cycles_sum,
                    yuan(r.revenue_uc),
                ));
            }
            (s, format!("report_rate_plan_{}.csv", f.from_ms))
        }
        _ => {
            return Err(ApiError::BadRequest(
                "type must be one of trunk-ranking | rule-ranking | account-ranking | rate-plan-ranking"
                    .into(),
            ))
        }
    };
    Ok(csv_response(name, body))
}
