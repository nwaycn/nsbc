//! 外部只读目录（REQ-AI-DIRECTORY-001）：分机 + 分机队列（座席组）。
//!
//! AI Agent 的「转人工」需要知道 NSBC 里真实存在的分机与队列，才能拼出正确的
//! `ai-request-transfer <call> <dest>`（分机号 / `queue:<name>`）。控制台页面用的是
//! `/api/v1/extensions`、`/api/v1/queues`（JWT + RBAC，agent 拿不到），所以在
//! `/ext/v1/*` 面补两个只读端点，走 ext_key 鉴权。
//!
//! 安全：**不复用** `routes::extensions` 的 handler —— `Extension` 结构体带
//! 明文 password / ha1 / ha1b，直接暴露等于把分机密码交给外部 Key。
//! 这里只回传「选目标 + 展示」需要的白名单字段。

use std::collections::HashMap;
use std::sync::Arc;

use axum::{
    extract::{Extension, Query, State},
    response::IntoResponse,
    routing::get,
    Json, Router,
};
use serde::Deserialize;
use serde_json::json;
use tower::ServiceBuilder;
use tower_http::trace::TraceLayer;

use crate::coreclient::CoreApi;
use crate::error::ApiError;
use crate::middleware::ext_key::{ApiKeyScope, ExtKeyClaims};
use crate::AppState;

pub fn router<C>() -> Router<Arc<AppState<C>>>
where
    C: CoreApi + Clone + 'static,
{
    Router::new()
        .route("/extensions", get(list_extensions::<C>))
        .route("/queues", get(list_queues::<C>))
        .layer(ServiceBuilder::new().layer(TraceLayer::new_for_http()))
}

fn require_scope(claims: &ExtKeyClaims, need: ApiKeyScope) -> Result<(), ApiError> {
    if !claims.scope.allows(need) {
        return Err(ApiError::Forbidden { required: "insufficient scope" });
    }
    Ok(())
}

#[derive(Debug, Deserialize, Default)]
pub struct ListQuery {
    pub tenant_id: Option<i64>,
    pub enabled:   Option<String>, // "true" / "false" / 空
    pub keyword:   Option<String>,
    pub limit:     Option<i64>,
    pub offset:    Option<i64>,
}

impl ListQuery {
    fn enabled(&self) -> Option<bool> {
        match self.enabled.as_deref() {
            Some("true")  => Some(true),
            Some("false") => Some(false),
            _ => None,
        }
    }
    fn limit(&self) -> i64 { self.limit.unwrap_or(500).clamp(1, 500) }
    fn offset(&self) -> i64 { self.offset.unwrap_or(0).max(0) }
}

// ======================================================================
// GET /ext/v1/extensions —— 分机目录（脱敏）
// ======================================================================

async fn list_extensions<C>(
    State(st): State<Arc<AppState<C>>>,
    Extension(claims): Extension<ExtKeyClaims>,
    Query(q): Query<ListQuery>,
) -> Result<impl IntoResponse, ApiError>
where
    C: CoreApi + Clone + 'static,
{
    require_scope(&claims, ApiKeyScope::Readonly)?;
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;

    let (rows, total) = st.db
        .list_extensions(
            q.tenant_id,
            None,
            None,
            q.enabled(),
            q.keyword.as_deref(),
            q.limit(),
            q.offset(),
        )
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;

    // 字段白名单：password / ha1 / ha1b 一律不出网。
    // tenant_name 直接用 realm（extensions.realm 就是租户 SIP 域，见 sip_entities.rs）。
    let items: Vec<serde_json::Value> = rows
        .iter()
        .map(|e| {
            json!({
                "id":          e.id,
                "tenant_id":   e.tenant_id,
                "tenant_name": e.realm,
                "extension":   e.extension,
                "realm":       e.realm,
                "enabled":     e.enabled != 0,
                "ext_type":    e.ext_type,
                "clip":        e.clip,
                "description": e.description,
            })
        })
        .collect();

    Ok(Json(json!({ "items": items, "total": total })))
}

// ======================================================================
// GET /ext/v1/queues —— 分机队列（座席组）目录
// ======================================================================

/// 队列成员：兼容两种历史格式（与 sync::normalize_queue_members 语义一致）
///   1) ["1000","1001"]
///   2) [{"extension":"1000","weight":10,"enabled":true}]
#[derive(Debug, Clone)]
struct Member {
    extension: String,
    weight:    i64,
    enabled:   bool,
}

fn parse_members(members_json: &str) -> Vec<Member> {
    let Ok(vals) = serde_json::from_str::<Vec<serde_json::Value>>(members_json) else {
        return Vec::new();
    };
    let mut out = Vec::with_capacity(vals.len());
    for v in vals {
        match v {
            serde_json::Value::String(s) => {
                let s = s.trim();
                if !s.is_empty() {
                    out.push(Member { extension: s.to_string(), weight: 10, enabled: true });
                }
            }
            serde_json::Value::Object(o) => {
                // enabled 可能是布尔，也可能是数字 0/1（历史数据 / 手写 SQL）
                let on = o.get("enabled").map(|x| match x {
                    serde_json::Value::Bool(b) => *b,
                    serde_json::Value::Number(n) => n.as_i64().map(|i| i != 0).unwrap_or(true),
                    serde_json::Value::Null => true,
                    _ => true,
                }).unwrap_or(true);
                let ext = o.get("extension")
                    .or_else(|| o.get("ext"))
                    .and_then(|x| x.as_str())
                    .map(str::trim)
                    .unwrap_or("");
                if ext.is_empty() {
                    continue;
                }
                let weight = o.get("weight")
                    .and_then(|x| x.as_i64().or_else(|| x.as_f64().map(|f| f as i64)))
                    .unwrap_or(10);
                out.push(Member { extension: ext.to_string(), weight, enabled: on });
            }
            _ => {}
        }
    }
    out
}

async fn list_queues<C>(
    State(st): State<Arc<AppState<C>>>,
    Extension(claims): Extension<ExtKeyClaims>,
    Query(q): Query<ListQuery>,
) -> Result<impl IntoResponse, ApiError>
where
    C: CoreApi + Clone + 'static,
{
    require_scope(&claims, ApiKeyScope::Readonly)?;
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;

    let (rows, total) = st.db
        .list_queues(
            q.tenant_id,
            q.enabled(),
            q.keyword.as_deref(),
            q.limit(),
            q.offset(),
        )
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;

    // tenant_id → tenant_name：C 侧队列按 tenant_name（= SIP realm）匹配，
    // agent 需要它判断「这个队列的租户是否与本呼叫的 realm 一致」。
    let mut tnames: HashMap<i64, String> = HashMap::new();
    for qt in rows.iter().map(|r| r.tenant_id) {
        if tnames.contains_key(&qt) {
            continue;
        }
        let name = st.db
            .get_tenant(qt)
            .await
            .ok()
            .flatten()
            .map(|t| t.tenant_name)
            .unwrap_or_else(|| format!("{}", qt));
        tnames.insert(qt, name);
    }

    let items: Vec<serde_json::Value> = rows
        .iter()
        .map(|r| {
            let members: Vec<serde_json::Value> = parse_members(&r.members_json)
                .into_iter()
                .map(|m| json!({
                    "extension": m.extension,
                    "weight":    m.weight,
                    "enabled":   m.enabled,
                }))
                .collect();
            json!({
                "id":            r.id,
                "tenant_id":     r.tenant_id,
                "tenant_name":   tnames.get(&r.tenant_id).cloned().unwrap_or_default(),
                "name":          r.name,
                "enabled":       r.enabled != 0,
                "ring_strategy": r.ring_strategy,
                "max_wait_sec":  r.max_wait_sec,
                "wrap_time_s":   r.wrap_time_s,
                "require_skill": r.require_skill,
                "overflow":      r.overflow,
                "moh_sound":     r.moh_sound,
                "description":   r.description,
                "members":       members,
            })
        })
        .collect();

    Ok(Json(json!({ "items": items, "total": total })))
}
