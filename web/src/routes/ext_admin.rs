//! REQ-EXT-API-001: API Key / Webhook 管理接口（Web UI 用）
//!
//! merge 到 protected router → nest 到 /api/v1 → 被 rbac::require_auth 保护。
//! 路径实际是 /api/v1/ext-keys 和 /api/v1/webhooks。

use axum::{
    extract::{Extension, Path, State},
    http::StatusCode,
    routing::{delete, get, post},
    Json, Router,
};
use ring::digest::{Context, SHA256};
use serde::{Deserialize, Serialize};

use std::sync::Arc;

use crate::auth::Identity;
use crate::auth::Role;
use crate::error::ApiError;
use crate::AppState;

type ApiResult<T> = Result<T, ApiError>;

fn hex_encode(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(bytes.len() * 2);
    for b in bytes {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0x0f) as usize] as char);
    }
    out
}

fn hash_key(raw: &str) -> String {
    let mut h = Context::new(&SHA256);
    h.update(raw.as_bytes());
    hex_encode(h.finish().as_ref())
}

fn require_l2(Identity(claims): &Identity) -> Result<(), ApiError> {
    if claims.role < Role::L2 as u8 {
        return Err(ApiError::Forbidden { required: "L2" });
    }
    Ok(())
}

// ======================================================================
// API Key CRUD
// ======================================================================

#[derive(Debug, Serialize)]
pub struct ExtKeyRow {
    pub id: i64,
    pub label: String,
    pub scope: String,
    pub created_at: String,
    pub last_used_at: Option<String>,
    pub revoked_at: Option<String>,
    pub active: bool,
}

#[derive(Debug, Deserialize)]
pub struct ExtKeyCreate {
    pub label: String,
    #[serde(default = "default_scope")]
    pub scope: String,
}
fn default_scope() -> String { "readwrite".into() }

#[derive(Debug, Serialize)]
pub struct ExtKeyCreated {
    pub id: i64,
    pub raw_key: String,
    pub label: String,
    pub scope: String,
}

pub fn router<C>() -> Router<Arc<AppState<C>>>
where
    C: crate::coreclient::CoreApi + Clone + 'static,
{
    Router::new()
        // === REQ-EXT-API-003: Introspection（JWT 侧，给 Web UI guide 页用）===
        .route("/ext-docs", get(ext_docs::<C>))
        // === REQ-EXT-API-001: API Key / Webhook CRUD ===
        .route("/ext-keys", get(list_ext_keys::<C>))
        .route("/ext-keys", post(create_ext_key::<C>))
        .route("/ext-keys/:id/revoke", post(revoke_ext_key::<C>))
        .route("/ext-keys/:id", delete(delete_ext_key::<C>))
        .route("/webhooks", get(list_webhooks::<C>))
        .route("/webhooks", post(create_webhook::<C>))
        .route("/webhooks/:id", delete(delete_webhook::<C>))
}

// ======================================================================
// REQ-EXT-API-003: GET /api/v1/ext-docs — Web UI JWT 侧的 introspection
// 返回 /ext/v1/* 所有端点清单（从 ext.rs 导入的 ENDPOINTS/SCOPES）
// + nsbcd help 命令解析成 JSON（动态从 core 拿）
// L1 只读即可（文档不应要求 L2）
// ======================================================================

#[derive(Debug, Serialize)]
pub struct ExtDocsResp {
    pub api_major: u32,
    pub web_version: &'static str,
    pub base_path: &'static str,
    pub scopes: &'static [crate::routes::ext::ScopeDesc],
    pub endpoints: &'static [crate::routes::ext::EndpointDesc],
    pub cmds: Vec<crate::routes::ext::CmdDescJson>,
    pub cmd_count: usize,
}

async fn ext_docs<C>(
    State(st): State<Arc<AppState<C>>>,
    Extension(_identity): Extension<Identity>,
) -> ApiResult<Json<ExtDocsResp>>
where
    C: crate::coreclient::CoreApi + Clone + 'static,
{
    // 从 ext.rs 导入元信息（compile-time const，和 router 注册一一对应）
    let scopes = crate::routes::ext::SCOPES;
    let endpoints = crate::routes::ext::ENDPOINTS;

    // 动态调 nsbcd 拿 help 列表
    let raw = st.core.exec_cmd("help").await?;
    let mut cmds = Vec::new();
    for line in raw.lines() {
        let line = line.trim();
        if line.is_empty() || !line.contains('[') { continue; }
        if let Some(bracket_pos) = line.find(" [") {
            let name = line[..bracket_pos].trim().to_string();
            let rest = &line[bracket_pos + 2..];
            if let Some(level_end) = rest.find(']') {
                let level_char = rest[..level_end].chars().next().unwrap_or('1');
                let help = rest[level_end + 1..].trim().to_string();
                let level: u8 = if level_char == '2' { 2 } else { 1 };
                if !name.is_empty() {
                    cmds.push(crate::routes::ext::CmdDescJson { name, level, help });
                }
            }
        }
    }
    cmds.sort_by(|a, b| a.name.cmp(&b.name));

    Ok(Json(ExtDocsResp {
        api_major: st.api_major,
        web_version: env!("CARGO_PKG_VERSION"),
        base_path: "/ext/v1",
        scopes,
        endpoints,
        cmd_count: cmds.len(),
        cmds,
    }))
}

// --- List ---

async fn list_ext_keys<C: crate::coreclient::CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Extension(identity): Extension<Identity>,
) -> ApiResult<Json<Vec<ExtKeyRow>>> {
    require_l2(&identity)?;
    let pool = st.db.pool().ok_or(ApiError::DbUnavailable)?;

    let rows: Vec<(i64, String, String, String, Option<String>, Option<String>)> = sqlx::query_as(
        "SELECT id, label, scope, created_at, last_used_at, revoked_at \
         FROM ext_api_keys ORDER BY id DESC LIMIT 500",
    )
    .fetch_all(pool)
    .await
    .map_err(|_| ApiError::Db("query failed".into()))?;

    Ok(Json(
        rows.into_iter()
            .map(|(id, label, scope, created_at, last_used_at, revoked_at)| ExtKeyRow {
                id, label, scope, created_at, last_used_at: last_used_at.clone(),
                revoked_at: revoked_at.clone(), active: revoked_at.is_none(),
            })
            .collect(),
    ))
}

// --- Create（生成随机 key，返回一次）---

async fn create_ext_key<C: crate::coreclient::CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Extension(identity): Extension<Identity>,
    Json(body): Json<ExtKeyCreate>,
) -> ApiResult<Json<ExtKeyCreated>> {
    require_l2(&identity)?;
    if body.label.is_empty() || body.label.len() > 128 {
        return Err(ApiError::BadRequest("label 1..128 bytes".into()));
    }
    if !matches!(body.scope.as_str(), "readonly" | "readwrite" | "admin") {
        return Err(ApiError::BadRequest("scope must be readonly/readwrite/admin".into()));
    }

    let pool = st.db.pool().ok_or(ApiError::DbUnavailable)?;
    let backend = st.db.backend();

    let mut random = [0u8; 32];
    getrandom::getrandom(&mut random).map_err(|_| {
        ApiError::ServiceUnavailable("getrandom failed".into())
    })?;
    let raw_key = format!("nsbc_live_{}", hex_encode(&random));
    let key_hash = hash_key(&raw_key);

    // INSERT — 分 backend：postgres/sqlite 用 RETURNING 拿 id；MySQL 用本次执行的 last_insert_id
    let sql = match backend {
        "postgres" =>
            "INSERT INTO ext_api_keys (key_hash, label, scope) VALUES ($1, $2, $3) RETURNING id",
        "sqlite" =>
            "INSERT INTO ext_api_keys (key_hash, label, scope) VALUES (?, ?, ?) RETURNING id",
        _ =>
            "INSERT INTO ext_api_keys (key_hash, label, scope) VALUES (?, ?, ?)",
    };

    let id: i64 = match backend {
        "postgres" | "sqlite" => sqlx::query_as::<_, (i64,)>(sql)
            .bind(&key_hash).bind(&body.label).bind(&body.scope)
            .fetch_one(pool).await
            .map_err(|e| { tracing::error!("create_ext_key insert error: {e}");
                ApiError::Db("insert failed".into()) })?
            .0,
        _ => {
            // LAST_INSERT_ID() 是连接级的：从本次 execute 的 Result 取，避免换连接查错 id
            let res = sqlx::query(sql)
                .bind(&key_hash).bind(&body.label).bind(&body.scope)
                .execute(pool).await
                .map_err(|e| { tracing::error!("create_ext_key insert error: {e}");
                    ApiError::Db("insert failed".into()) })?;
            res.last_insert_id()
                .ok_or_else(|| ApiError::Db("insert id unavailable".into()))?
        }
    };

    tracing::warn!(
        "🔑 new ext-api-key id={id} scope={} label='{}' raw_key=*** (shown once to caller)",
        body.scope, body.label,
    );

    Ok(Json(ExtKeyCreated { id, raw_key, label: body.label, scope: body.scope }))
}

// --- Revoke（soft-delete）---

async fn revoke_ext_key<C: crate::coreclient::CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Extension(identity): Extension<Identity>,
    Path(id): Path<i64>,
) -> ApiResult<StatusCode> {
    require_l2(&identity)?;
    let pool = st.db.pool().ok_or(ApiError::DbUnavailable)?;
    let backend = st.db.backend();

    let now_expr = match backend {
        "postgres" => "NOW()::text",
        "mysql" => "CURRENT_TIMESTAMP",
        _ => "datetime('now')",
    };
    let sql = crate::db::fix_ph(&format!(
        "UPDATE ext_api_keys SET revoked_at = {now_expr} WHERE id = $1 AND revoked_at IS NULL"
    ), backend);

    let rc = sqlx::query(&sql).bind(id).execute(pool).await
        .map_err(|_| ApiError::Db("revoke failed".into()))?;

    if rc.rows_affected() == 0 { return Err(ApiError::NotFound("ext_api_key".into())); }
    Ok(StatusCode::OK)
}

// --- Delete（hard delete）---

async fn delete_ext_key<C: crate::coreclient::CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Extension(identity): Extension<Identity>,
    Path(id): Path<i64>,
) -> ApiResult<StatusCode> {
    require_l2(&identity)?;
    let pool = st.db.pool().ok_or(ApiError::DbUnavailable)?;
    let backend = st.db.backend();

    let sql = crate::db::fix_ph("DELETE FROM ext_api_keys WHERE id = $1", backend);
    let rc = sqlx::query(&sql).bind(id).execute(pool).await
        .map_err(|_| ApiError::Db("delete failed".into()))?;

    if rc.rows_affected() == 0 { return Err(ApiError::NotFound("ext_api_key".into())); }
    Ok(StatusCode::OK)
}

// ======================================================================
// Webhook 管理（P1 dispatcher 后续加，先建表 + CRUD）
// ======================================================================

#[derive(Debug, Serialize)]
pub struct WebhookRow {
    pub id: i64,
    pub url: String,
    pub events_filter: String,
    pub active: bool,
    pub last_ok_at: Option<String>,
    pub fail_count: i64,
}

#[derive(Debug, Deserialize)]
pub struct WebhookCreate {
    pub url: String,
    #[serde(default = "default_events")]
    pub events_filter: String,
}
fn default_events() -> String { "CALL_INCOMING,CALL_ANSWERED,CALL_END".into() }

/// SSRF guard: whitelist http(s) and reject loopback / private / link-local hosts.
/// `validate_webhook_dns` additionally resolves hostnames before accepting one
/// (P2-6), so a DNS name pointing at an internal address cannot be registered.
fn webhook_host(url: &str) -> Result<String, &'static str> {
    let rest = url
        .strip_prefix("https://")
        .or_else(|| url.strip_prefix("http://"))
        .ok_or("url must start with http(s)://")?;
    let authority = rest
        .split(|c| c == '/' || c == '?' || c == '#')
        .next()
        .unwrap_or("");
    if authority.is_empty() {
        return Err("url missing host");
    }
    // Drop userinfo (`user:pass@host`) before host extraction.
    let hostport = authority.rsplit_once('@').map(|(_, h)| h).unwrap_or(authority);
    let host = if let Some(v6) = hostport.strip_prefix('[') {
        v6.split(']').next().unwrap_or("")
    } else if hostport.matches(':').count() == 1 {
        hostport.split(':').next().unwrap_or("")
    } else {
        hostport
    };
    if host.is_empty() {
        return Err("url missing host");
    }
    Ok(host.to_ascii_lowercase())
}

fn validate_webhook_url(url: &str) -> Result<(), &'static str> {
    let host = webhook_host(url)?;
    if host == "localhost" || host.ends_with(".localhost") {
        return Err("webhook host not allowed");
    }
    // Strip an IPv6 zone id (`fe80::1%25eth0`) before parsing the literal.
    let host_ip = host.split('%').next().unwrap_or(&host);
    if let Ok(ip) = host_ip.parse::<std::net::IpAddr>() {
        if is_forbidden_ip(ip) {
            return Err("webhook host not allowed");
        }
    }
    Ok(())
}

/// P2-6: resolve every A/AAAA record and reject if any points into a
/// loopback/private/link-local range. Literal IPs were already validated by
/// `validate_webhook_url`, so only hostnames hit the resolver here.
/// (Delivery-time DNS rebinding remains the outbound client's concern; the
/// delivery implementation is not in `src/` yet.)
async fn validate_webhook_dns(url: &str) -> Result<(), &'static str> {
    let host = webhook_host(url)?;
    let literal = host.split('%').next().unwrap_or(&host);
    if literal.parse::<std::net::IpAddr>().is_ok() {
        return Ok(());
    }
    let addrs = tokio::net::lookup_host(format!("{host}:80"))
        .await
        .map_err(|_| "webhook host resolve failed")?;
    let mut any = false;
    for sa in addrs {
        any = true;
        if is_forbidden_ip(sa.ip()) {
            return Err("webhook host resolves to a private address");
        }
    }
    if !any {
        return Err("webhook host resolve failed");
    }
    Ok(())
}

fn is_forbidden_ip(ip: std::net::IpAddr) -> bool {
    match ip {
        std::net::IpAddr::V4(v4) => {
            let o = v4.octets();
            o[0] == 0                                          // 0.0.0.0/8 未指定
                || o[0] == 10                                  // 10.0.0.0/8 私网
                || o[0] == 127                                 // 127.0.0.0/8 环回
                || (o[0] == 100 && (o[1] & 0xc0) == 64)        // 100.64.0.0/10 CGNAT / 云元数据 (100.100.100.200)
                || (o[0] == 169 && o[1] == 254)                // 169.254.0.0/16 链路本地 / 云元数据
                || (o[0] == 172 && (o[1] & 0xf0) == 16)        // 172.16.0.0/12 私网
                || (o[0] == 192 && o[1] == 0 && o[2] == 0)     // 192.0.0.0/24 IETF 协议保留
                || (o[0] == 192 && o[1] == 0 && o[2] == 2)     // 192.0.2.0/24 TEST-NET-1
                || (o[0] == 192 && o[1] == 168)                // 192.168.0.0/16 私网
                || (o[0] == 198 && (o[1] == 18 || o[1] == 19)) // 198.18.0.0/15 基准测试段
                || (o[0] == 198 && o[1] == 51 && o[2] == 100)  // 198.51.100.0/24 TEST-NET-2
                || (o[0] == 203 && o[1] == 0 && o[2] == 113)   // 203.0.113.0/24 TEST-NET-3
                || o[0] >= 224                                 // 224.0.0.0/4 组播 & 240.0.0.0/4 保留/广播
        }
        std::net::IpAddr::V6(v6) => {
            let o = v6.octets();
            let loopback = o[..15].iter().all(|b| *b == 0) && o[15] == 1;
            let unspecified = o.iter().all(|b| *b == 0);
            let unique_local = (o[0] & 0xfe) == 0xfc;                 // fc00::/7
            let link_local = o[0] == 0xfe && (o[1] & 0xc0) == 0x80;   // fe80::/10
            let multicast = o[0] == 0xff;                             // ff00::/8
            let nat64 = o[0] == 0x00 && o[1] == 0x64 && o[2] == 0xff && o[3] == 0x9b; // 64:ff9b::/96
            let six_to_four = o[0] == 0x20 && o[1] == 0x02;           // 2002::/16
            let v4_mapped = o[..10].iter().all(|b| *b == 0) && o[10] == 0xff && o[11] == 0xff;
            let mapped_forbidden = v4_mapped
                && is_forbidden_ip(std::net::IpAddr::V4(std::net::Ipv4Addr::new(
                    o[12], o[13], o[14], o[15],
                )));
            loopback || unspecified || unique_local || link_local || multicast
                || nat64 || six_to_four || mapped_forbidden
        }
    }
}

async fn list_webhooks<C: crate::coreclient::CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Extension(identity): Extension<Identity>,
) -> ApiResult<Json<Vec<WebhookRow>>> {
    require_l2(&identity)?;
    let pool = st.db.pool().ok_or(ApiError::DbUnavailable)?;

    let rows: Vec<(i64, String, String, bool, Option<String>, i64)> = sqlx::query_as(
        "SELECT id, url, events_filter, active, last_ok_at, fail_count \
         FROM ext_webhooks ORDER BY id DESC LIMIT 500",
    )
    .fetch_all(pool)
    .await
    .map_err(|_| ApiError::Db("query failed".into()))?;

    Ok(Json(rows.into_iter().map(|(id, url, events_filter, active, last_ok_at, fail_count)| {
        WebhookRow { id, url, events_filter, active, last_ok_at, fail_count }
    }).collect()))
}

async fn create_webhook<C: crate::coreclient::CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Extension(identity): Extension<Identity>,
    Json(body): Json<WebhookCreate>,
) -> ApiResult<Json<WebhookRow>> {
    require_l2(&identity)?;
    if body.url.len() > 512 {
        return Err(ApiError::BadRequest("url too long".into()));
    }
    if let Err(reason) = validate_webhook_url(&body.url) {
        return Err(ApiError::BadRequest(reason.into()));
    }
    // P2-6：主机名必须解析后仍落在公网地址（防 DNS 指向内网 SSRF）
    if let Err(reason) = validate_webhook_dns(&body.url).await {
        return Err(ApiError::BadRequest(reason.into()));
    }

    let pool = st.db.pool().ok_or(ApiError::DbUnavailable)?;
    let backend = st.db.backend();

    let id: i64 = match backend {
        "postgres" => {
            sqlx::query_as::<_, (i64,)>(
                "INSERT INTO ext_webhooks (url, events_filter) VALUES ($1, $2) RETURNING id",
            )
            .bind(&body.url).bind(&body.events_filter)
            .fetch_one(pool).await
            .map_err(|e| { tracing::error!("create_webhook insert error: {e}");
                ApiError::Db("insert failed".into()) })?
            .0
        }
        _ => {
            sqlx::query("INSERT INTO ext_webhooks (url, events_filter) VALUES (?, ?)")
                .bind(&body.url).bind(&body.events_filter)
                .execute(pool).await
                .map_err(|e| { tracing::error!("create_webhook insert error: {e}");
                    ApiError::Db("insert failed".into()) })?;
            let (v,): (i64,) = if backend == "mysql" {
                sqlx::query_as("SELECT LAST_INSERT_ID()").fetch_one(pool).await
                    .map_err(|_| ApiError::Db("id lookup failed".into()))?
            } else {
                sqlx::query_as("SELECT last_insert_rowid()").fetch_one(pool).await
                    .map_err(|_| ApiError::Db("id lookup failed".into()))?
            };
            v
        }
    };

    Ok(Json(WebhookRow {
        id, url: body.url, events_filter: body.events_filter,
        active: true, last_ok_at: None, fail_count: 0,
    }))
}

async fn delete_webhook<C: crate::coreclient::CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Extension(identity): Extension<Identity>,
    Path(id): Path<i64>,
) -> ApiResult<StatusCode> {
    require_l2(&identity)?;
    let pool = st.db.pool().ok_or(ApiError::DbUnavailable)?;
    let backend = st.db.backend();

    let sql = crate::db::fix_ph("DELETE FROM ext_webhooks WHERE id = $1", backend);
    let rc = sqlx::query(&sql).bind(id).execute(pool).await
        .map_err(|_| ApiError::Db("delete failed".into()))?;

    if rc.rows_affected() == 0 { return Err(ApiError::NotFound("webhook".into())); }
    Ok(StatusCode::OK)
}
