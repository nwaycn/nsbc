//! AI backend configuration REST — 2026-11-19 NEW
//! Six endpoints: list / get / create / update / delete / reload.

use std::sync::Arc;

use axum::{
    extract::{Path, Query, State},
    http::StatusCode,
    response::IntoResponse,
    routing::get,
    Json, Router,
};
use serde::Deserialize;
use serde_json::json;

use crate::coreclient::CoreApi;
use crate::db::{AiBackendCreate, AiBackendUpdate};
use crate::error::ApiError;
use crate::AppState;

pub fn router<C>() -> Router<Arc<AppState<C>>>
where
    C: CoreApi + Clone + 'static,
{
    Router::new()
        .route("/ai-backends", get(list::<C>).post(create::<C>))
        .route(
            "/ai-backends/:id",
            get(get_one::<C>).put(update::<C>).delete(delete_one::<C>),
        )
}

#[derive(Debug, Deserialize, Default)]
pub struct ListQuery {
    pub enabled: Option<String>,
    pub keyword: Option<String>,
}

pub async fn list<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>,
    Query(q): Query<ListQuery>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let enabled = match q.enabled.as_deref() {
        Some("true")  => Some(true),
        Some("false") => Some(false),
        _ => None,
    };
    let items = st.db
        .list_ai_backends(enabled, q.keyword.as_deref())
        .await.map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(Json(json!({ "items": items, "total": items.len() })))
}

pub async fn get_one<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>,
    Path(id): Path<i64>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let row = st.db.get_ai_backend(id).await
        .map_err(|e| ApiError::Db(e.to_string()))?
        .ok_or_else(|| ApiError::NotFound("ai backend not found".into()))?;
    Ok(Json(row))
}

/// 校验 AI 后端外部 HTTP(S) URL，阻断明显非 HTTP scheme 与云元数据地址（防 SSRF）。
fn validate_ai_url(field: &str, url: &str) -> Result<(), ApiError> {
    let trimmed = url.trim();
    if trimmed.is_empty() {
        return Ok(());
    }
    let rest = trimmed
        .strip_prefix("https://")
        .or_else(|| trimmed.strip_prefix("http://"))
        .ok_or_else(|| ApiError::BadRequest(format!("{field} must start with http:// or https://")))?;
    let authority = rest.split(['/', '?', '#']).next().unwrap_or("");
    let hostport = authority.rsplit_once('@').map(|(_, h)| h).unwrap_or(authority);
    let host = if let Some(v6) = hostport.strip_prefix('[') {
        v6.split(']').next().unwrap_or("")
    } else if hostport.matches(':').count() == 1 {
        hostport.split(':').next().unwrap_or("")
    } else {
        hostport
    }
    .to_ascii_lowercase();
    if host.is_empty() {
        return Err(ApiError::BadRequest(format!("{field} missing host")));
    }
    // 阻断云元数据服务域名与链路本地/CGNAT 元数据 IP
    if host == "metadata.google.internal"
        || host == "metadata.goog"
        || host == "169.254.169.254"
        || host == "100.100.100.200"
        || host == "fd00:ec2::254"
    {
        return Err(ApiError::BadRequest(format!("{field} targets forbidden metadata address")));
    }
    if let Ok(std::net::IpAddr::V4(v4)) = host.parse::<std::net::IpAddr>() {
        let o = v4.octets();
        if (o[0] == 169 && o[1] == 254) || (o[0] == 100 && (o[1] & 0xc0) == 64) {
            return Err(ApiError::BadRequest(format!("{field} targets forbidden link-local/metadata range")));
        }
    }
    Ok(())
}

pub async fn create<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>,
    Json(body): Json<AiBackendCreate>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    validate_ai_url("nsb_web_url", &body.nsb_web_url)?;
    if let Some(ref ep) = body.llm_endpoint {
        validate_ai_url("llm_endpoint", ep)?;
    }

    // 唯一性校验：name 不能重复
    if st.db.get_ai_backend_by_name(&body.name).await
        .map_err(|e| ApiError::Db(e.to_string()))?.is_some()
    {
        return Err(ApiError::BadRequest(format!(
            "ai backend '{}' already exists", body.name
        )));
    }

    let row = st.db.create_ai_backend(body).await.map_err(|e| {
        if let sqlx::Error::Database(ref db_err) = e {
            let msg = db_err.message().to_ascii_lowercase();
            if msg.contains("unique") || msg.contains("duplicate") {
                ApiError::BadRequest("ai backend name already exists".into())
            } else {
                ApiError::Db(e.to_string())
            }
        } else {
            ApiError::Db(e.to_string())
        }
    })?;
    Ok((StatusCode::CREATED, Json(row)))
}

pub async fn update<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>,
    Path(id): Path<i64>,
    Json(body): Json<AiBackendUpdate>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    if let Some(ref u) = body.nsb_web_url {
        validate_ai_url("nsb_web_url", u)?;
    }
    if let Some(ref ep) = body.llm_endpoint {
        validate_ai_url("llm_endpoint", ep)?;
    }

    // 存在性校验
    let _ = st.db.get_ai_backend(id).await
        .map_err(|e| ApiError::Db(e.to_string()))?
        .ok_or_else(|| ApiError::NotFound("ai backend not found".into()))?;

    let row = st.db.update_ai_backend(id, body).await.map_err(|e| {
        if let sqlx::Error::Database(ref db_err) = e {
            let msg = db_err.message().to_ascii_lowercase();
            if msg.contains("unique") || msg.contains("duplicate") {
                ApiError::BadRequest("ai backend name conflict".into())
            } else {
                ApiError::Db(e.to_string())
            }
        } else {
            ApiError::Db(e.to_string())
        }
    })?;
    Ok(Json(row))
}

pub async fn delete_one<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>,
    Path(id): Path<i64>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let deleted = st.db.delete_ai_backend(id).await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    if !deleted {
        return Err(ApiError::NotFound("ai backend not found".into()));
    }
    Ok(StatusCode::NO_CONTENT)
}
