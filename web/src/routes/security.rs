//! Security center API: dynamic bans (security.ban.* command surface) + static fence CRUD + global config.
//!
//! Dynamic ban (built-in fail2ban) view/search/unban entry point when real customers get falsely banned:
//!   GET    /security/bans?query=IP fragment → list (L0 read-only)
//!   DELETE /security/bans/{ip}              → unban (L1 write by default)
//!
//! System firewall (nftables nsbc-auto-ban table — kernel-level DROP at NIC):
//!   GET    /security/firewall            → list IPs currently pushed into nftables
//!   POST   /security/firewall/sync       → pull live ban list from core + push all to nftables (差集, 幂等)
//!   POST   /security/firewall/add        → push ONE IP into nftables (manual, independent of core ban list)
//!   POST   /security/firewall/del        → remove ONE IP from nftables
//!   All of these run inside spawn_blocking — nft binary is synchronous.
//!   Background auto-sync task (fw::spawn in main.rs) keeps nftables in lockstep every 60s.
//!
//! Static fence (NIP three layers: IP CIDR / UA / number prefix, deny+allow dual mode):
//!   GET    /security/blacklist?kind=deny|allow&type=... → list (L0)
//!   POST   /security/blacklist                          → add (L1)
//!   PUT    /security/blacklist/{id}                     → change remark/enable
//!   DELETE /security/blacklist/{id}                     → delete
//!   After write: spawn_push(Kind::SecurityBlacklist) → C reload
//!
//! Global fence config (single-row security_config table):
//!   GET    /security/config → fence_mode + method_blocked
//!   PUT    /security/config → upsert then spawn_push
//!
//! Command injection defense: query/filter and ip are directly concatenated into UDS command lines
//! (`security.ban.list <filter>` / `security.ban.unban <ip>`), so the charset MUST
//! be whitelist-validated (IPv4 dotted / IPv6 colon + hex), forbidding space/newline
//! and other token separators from entering the command line.

use std::collections::HashMap;
use std::io::{Read, Write};
use std::net::{IpAddr, TcpStream, ToSocketAddrs};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

use axum::{
    extract::{Path, Query, State},
    http::StatusCode,
    routing::{delete, get, post, put},
    Json, Router,
};
use serde::Deserialize;
use serde_json::{json, Value};

use crate::coreclient::CoreApi;
use crate::db::{SecurityBlacklistCreate, SecurityBlacklistUpdate, SecurityConfig};
use crate::error::{ApiError, ApiResult};
use crate::fw;
use crate::AppState;

pub fn router<C>() -> Router<Arc<AppState<C>>>
where
    C: CoreApi + Clone + 'static,
{
    Router::new()
        .route("/security/bans", get(list_bans::<C>).post(manual_ban::<C>))
        .route("/security/bans/:ip", delete(unban::<C>))
        .route("/security/firewall", get(fw_list::<C>))
        .route("/security/firewall/sync", post(fw_sync::<C>))
        .route("/security/firewall/add", post(fw_add::<C>))
        .route("/security/firewall/del", post(fw_del::<C>))
        .route(
            "/security/blacklist",
            get(list_blacklist::<C>).post(create_blacklist::<C>),
        )
        .route(
            "/security/blacklist/:id",
            put(update_blacklist::<C>).delete(delete_blacklist::<C>),
        )
        .route(
            "/security/config",
            get(get_config::<C>).put(put_config::<C>),
        )
        // 来访 IP 归属地：服务端代查（国内免费接口不开 CORS，浏览器直连必失败）
        .route("/security/geo", get(ip_geo::<C>))
}

// ====================== Dynamic bans ======================

/// IP 查询片段白名单：仅允许十六进制数字、'.'、':'（供列表模糊筛选）。
fn is_safe_ip_fragment(s: &str) -> bool {
    s.len() <= 45
        && s.bytes()
            .all(|b| b.is_ascii_hexdigit() || b == b'.' || b == b':')
}

/// 严格单 IP 校验（用于 ban/unban 与 nftables 增删，防止非法字符进入防火墙命令）。
fn is_valid_ip_literal(s: &str) -> bool {
    s.trim().parse::<std::net::IpAddr>().is_ok()
}

#[derive(Deserialize, Default)]
pub struct BanQueryParams {
    pub query:  Option<String>,
    pub limit:  Option<i64>,
    pub offset: Option<i64>,
}

async fn list_bans<C: CoreApi + Clone>(
    State(st): State<Arc<AppState<C>>>,
    Query(q): Query<BanQueryParams>,
) -> ApiResult<axum::Json<Value>> {
    let filter = q.query.as_deref().unwrap_or("").trim();
    if !is_safe_ip_fragment(filter) {
        return Err(ApiError::BadRequest(
            "query must be an IP fragment (alnum . : only)".into(),
        ));
    }
    let bans = st.core.security_ban_list(filter).await?;
    let total = bans.len();
    let limit  = q.limit.unwrap_or(50).clamp(1, 500) as usize;
    let offset = q.offset.unwrap_or(0).max(0) as usize;
    let data: Vec<_> = bans.into_iter().skip(offset).take(limit).collect();
    Ok(axum::Json(json!({ "total": total, "data": data })))
}

/// POST /security/bans — ops 手动封 IP，跳过 fail2ban 阈值。
/// Body: { "ip": "1.2.3.4", "duration_s": 3600 }  (duration_s 可选，默认 security.ban_duration_s)
/// 两层同步生效：先写 core ban 表（nsbc 进程内立即丢弃），再即时推 nftables drop（内核层静默）。
/// 若 IP 已被 auto-ban，会延长剩余时间到 max(auto, now+duration)（不削短）。
async fn manual_ban<C: CoreApi + Clone + Send + Sync + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Json(body): Json<BanIpBody>,
) -> ApiResult<axum::Json<Value>> {
    if !is_valid_ip_literal(&body.ip) {
        return Err(ApiError::BadRequest("invalid ip".into()));
    }
    let duration_s = body.duration_s.unwrap_or(0); // 0 → core 用自己的 ban_duration_s 配置

    // 1) core 写入 ban entry（立即生效）
    st.core
        .security_ban_add(&body.ip, duration_s)
        .await
        .map_err(|e| ApiError::ServiceUnavailable(format!("core reject: {e}")))?;

    // 2) 同步推 nftables（不等 60s auto-sync）
    let ip2 = body.ip.clone();
    let _ = tokio::task::spawn_blocking(move || fw::add_ip(&ip2)).await;

    // 3) 立即刷新磁盘快照（后台 fire-and-forget，不阻塞 HTTP 响应）
    crate::ban_snapshot::request_save(st.ban_snapshot.clone(), st.core.clone());

    Ok(axum::Json(json!({
        "ok": true, "ip": body.ip, "duration_s": duration_s, "fw_synced": true,
        "note": "core ban + nftables drop 同步生效；unban 走 DELETE /security/bans/{ip} 一键清两层",
    })))
}

#[derive(Deserialize)]
pub struct BanIpBody {
    pub ip: String,
    #[serde(default)]
    pub duration_s: Option<u64>,
}

async fn unban<C: CoreApi + Clone + Send + Sync + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Path(ip): Path<String>,
) -> ApiResult<axum::Json<Value>> {
    if !is_valid_ip_literal(&ip) {
        return Err(ApiError::BadRequest("invalid ip".into()));
    }
    st.core.security_ban_unban(&ip).await?;

    // Also remove from nftables immediately — do NOT wait for the 60s auto-sync
    // tick that would otherwise purge it on the next flush+replace. This covers
    // the "ops unban after auto-ban false-positive" case — packets must flow again NOW.
    // Fail-open: if fw remove fails (e.g. nft missing, or IP was never pushed to fw),
    // the core unban already took effect — auto-sync will clean up eventually.
    let ip2 = ip.clone();
    let _ = tokio::task::spawn_blocking(move || {
        let _ = fw::remove_ip(&ip2);
    })
    .await;

    // 解禁后立即刷新磁盘快照（避免下一次 60s tick 之前快照还指向这个 IP）
    crate::ban_snapshot::request_save(st.ban_snapshot.clone(), st.core.clone());

    Ok(axum::Json(json!({ "ok": true, "ip": ip, "fw_synced": true })))
}

// ====================== Validation helpers ======================

const VALID_KINDS: [&str; 2] = ["deny", "allow"];
const VALID_TYPES: [&str; 4] = ["ip_cidr", "ua", "called_prefix", "caller_prefix"];

/// CIDR normalization: single IP auto-padded with /32 (v4) or /128 (v6);
/// when a prefix is present, validate the format and range.
fn normalize_cidr(v: &str) -> Result<String, String> {
    let v = v.trim();
    if v.is_empty() || v.len() > 64 {
        return Err("cidr must be 1-64 chars".into());
    }
    if v.contains(|c: char| c.is_whitespace()) {
        return Err("whitespace not allowed".into());
    }
    match v.split_once('/') {
        Some((ip_s, mask_s)) => {
            let ip: std::net::IpAddr = ip_s
                .parse()
                .map_err(|_| format!("invalid ip: {ip_s}"))?;
            if !mask_s.bytes().all(|b| b.is_ascii_digit()) || mask_s.is_empty() {
                return Err(format!("invalid prefix: {mask_s}"));
            }
            let mask: u8 = mask_s
                .parse()
                .map_err(|_| format!("invalid prefix: {mask_s}"))?;
            let max = if ip.is_ipv4() { 32 } else { 128 };
            if mask > max {
                return Err(format!("prefix /{mask} out of range 0-{max}"));
            }
            Ok(format!("{ip}/{mask}"))
        }
        None => {
            let ip: std::net::IpAddr = v
                .parse()
                .map_err(|_| format!("invalid ip or cidr: {v}"))?;
            Ok(format!("{ip}/{}", if ip.is_ipv4() { 32 } else { 128 }))
        }
    }
}

/// Extract the bare IP from a CIDR string only when it's a single-host mask
/// (/32 v4, /128 v6). Returns None for real CIDR ranges (/24, /16, etc.) —
/// we never want to clear fail2ban counters for an entire subnet when ops
/// only permanently banned the network block itself.
fn cidr_to_single_ip(cidr: &str) -> Option<String> {
    let (ip_s, mask_s) = cidr.split_once('/')?;
    let ip: std::net::IpAddr = ip_s.parse().ok()?;
    let mask: u8 = mask_s.parse().ok()?;
    let max = if ip.is_ipv4() { 32 } else { 128 };
    if mask == max {
        Some(ip_s.to_string())
    } else {
        None
    }
}

/// UA rule validation: 1-128 bytes, control characters forbidden (case-insensitive substring)
fn validate_ua(v: &str) -> Result<String, String> {
    let v = v.trim();
    if v.is_empty() || v.len() > 128 {
        return Err("ua must be 1-128 bytes".into());
    }
    if v.bytes().any(|b| b < 0x20 || b == 0x7f) {
        return Err("control characters not allowed".into());
    }
    Ok(v.to_string())
}

/// Number prefix validation (called/caller): 1-128 bytes;
/// allows trailing '*' prefix wildcard (e.g. "100*"); otherwise exact match (e.g. "100").
/// Forbids control chars / whitespace / letters (pure digits + optional trailing '*').
fn validate_prefix(v: &str) -> Result<String, String> {
    let v = v.trim();
    if v.is_empty() || v.len() > 128 {
        return Err("prefix must be 1-128 bytes".into());
    }
    if v.bytes().any(|b| b < 0x20 || b == 0x7f || b == b' ') {
        return Err("control characters and whitespace not allowed".into());
    }
    let is_wild = v.ends_with('*');
    let core = if is_wild { &v[..v.len() - 1] } else { v };
    if core.is_empty() {
        return Err("prefix cannot be bare '*'".into());
    }
    if !core.bytes().all(|b| b.is_ascii_digit()) {
        return Err("prefix body must be digits only (optional trailing '*' wildcard)".into());
    }
    Ok(v.to_string())
}

// ====================== Static fence CRUD ======================

#[derive(Deserialize, Default)]
pub struct BlacklistQueryParams {
    pub kind:       Option<String>,   // deny | allow (default = all)
    #[serde(rename = "type", alias = "rule_type")]
    pub rule_type:  Option<String>,
    pub enabled:    Option<String>,
    pub keyword:    Option<String>,
    pub limit:      Option<i64>,
    pub offset:     Option<i64>,
}

async fn list_blacklist<C: CoreApi + Clone>(
    State(st): State<Arc<AppState<C>>>,
    Query(q): Query<BlacklistQueryParams>,
) -> ApiResult<axum::Json<Value>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;

    let kind = match q.kind.as_deref() {
        Some("") | None => None,
        Some(k) if VALID_KINDS.contains(&k) => Some(k),
        Some(other) => {
            return Err(ApiError::BadRequest(format!(
                "kind must be deny or allow, got: {other}"
            )))
        }
    };
    let rule_type = match q.rule_type.as_deref() {
        Some("") | None => None,
        Some(t) if VALID_TYPES.contains(&t) => Some(t),
        Some(other) => {
            return Err(ApiError::BadRequest(format!(
                "type must be one of [ip_cidr, ua, called_prefix, caller_prefix], got: {other}"
            )))
        }
    };
    let enabled = match q.enabled.as_deref() {
        Some("true") => Some(true),
        Some("false") => Some(false),
        _ => None,
    };

    let (items, total) = st
        .db
        .list_security_blacklist(
            kind,
            rule_type,
            enabled,
            q.keyword.as_deref(),
            q.limit.unwrap_or(200).clamp(1, 500),
            q.offset.unwrap_or(0).max(0),
        )
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(axum::Json(json!({ "items": items, "total": total })))
}

async fn create_blacklist<C: CoreApi + Clone + Send + Sync + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Json(mut body): Json<SecurityBlacklistCreate>,
) -> ApiResult<(StatusCode, axum::Json<Value>)> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;

    body.kind = body.kind.trim().to_string();
    if body.kind.is_empty() { body.kind = "deny".into(); }
    if !VALID_KINDS.contains(&body.kind.as_str()) {
        return Err(ApiError::BadRequest(format!(
            "kind must be deny or allow, got: {}", body.kind
        )));
    }

    body.rule_type = body.rule_type.trim().to_string();
    match body.rule_type.as_str() {
        "ip_cidr" => body.value = normalize_cidr(&body.value).map_err(ApiError::BadRequest)?,
        "ua" => body.value = validate_ua(&body.value).map_err(ApiError::BadRequest)?,
        "called_prefix" | "caller_prefix" => {
            body.value = validate_prefix(&body.value).map_err(ApiError::BadRequest)?;
        }
        other => {
            return Err(ApiError::BadRequest(format!(
                "type must be one of [ip_cidr, ua, called_prefix, caller_prefix], got: {other}"
            )))
        }
    }
    body.comment = body.comment.trim().chars().take(64).collect();

    let row = st
        .db
        .create_security_blacklist(body)
        .await
        .map_err(|e| {
            if let sqlx::Error::Database(ref db_err) = e {
                let msg = db_err.message().to_ascii_lowercase();
                if msg.contains("unique") || msg.contains("duplicate") {
                    return ApiError::Conflict("rule already exists".into());
                }
            }
            ApiError::Db(e.to_string())
        })?;
    let _ = st
        .db
        .insert_config_history(
            "api", "create", &format!("security-blacklist/{}", row.id),
            None, &format!("kind={} type={} value={}", row.kind, row.rule_type, row.value),
        )
        .await;

    /* ★ 手动永久封 deny ip_cidr 时，顺带清掉 core ban 表里该 IP 的 observing 计数：
     * 已经走永久黑名单的 IP 不该再挂在「观察中」列表里（fail2ban 计数残留
     * 会让前端 Tab1 同时出现「永久封禁」和「观察中」两条目，用户看不懂）。
     * fire-and-forget：unban 失败（如 core 离线）不影响 blacklist 落库——
     * 后台 60s fw::sync 也会把这个 IP 推到 nftables，core 这边残留最多再等
     * 计数窗口过期自然消失。 */
    if row.kind == "deny" && row.rule_type == "ip_cidr" {
        if let Some(ip_only) = cidr_to_single_ip(&row.value) {
            let core = st.core.clone();
            let ip_for_unban = ip_only;
            tokio::spawn(async move {
                match core.security_ban_unban(&ip_for_unban).await {
                    Ok(_) => tracing::info!(
                        ip = %ip_for_unban,
                        "manual deny ip_cidr: cleared observing counter in core ban table"
                    ),
                    Err(e) => tracing::debug!(
                        ip = %ip_for_unban, error = %e,
                        "manual deny ip_cidr: core unban failed (observing residue will age out)"
                    ),
                }
            });
        }
    }

    crate::sync::spawn_push(st.clone(), crate::sync::Kind::SecurityBlacklist);
    Ok((StatusCode::CREATED, axum::Json(json!({ "item": row }))))
}

async fn update_blacklist<C: CoreApi + Clone + Send + Sync + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Path(id): Path<i64>,
    Json(mut body): Json<SecurityBlacklistUpdate>,
) -> ApiResult<axum::Json<Value>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    if let Some(ref mut c) = body.comment {
        *c = c.trim().chars().take(64).collect();
    }
    let row = st
        .db
        .update_security_blacklist(id, body)
        .await
        .map_err(|e| match e {
            sqlx::Error::RowNotFound => ApiError::NotFound("rule not found".into()),
            other => ApiError::Db(other.to_string()),
        })?;
    let _ = st
        .db
        .insert_config_history(
            "api", "update", &format!("security-blacklist/{id}"),
            None, &format!("kind={} type={} value={} enabled={}", row.kind, row.rule_type, row.value, row.enabled != 0),
        )
        .await;
    crate::sync::spawn_push(st.clone(), crate::sync::Kind::SecurityBlacklist);
    Ok(axum::Json(json!({ "item": row })))
}

async fn delete_blacklist<C: CoreApi + Clone + Send + Sync + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Path(id): Path<i64>,
) -> ApiResult<StatusCode> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let row = st.db.get_security_blacklist(id).await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    let deleted = st
        .db
        .delete_security_blacklist(id)
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    if !deleted {
        return Err(ApiError::NotFound("rule not found".into()));
    }
    if let Some(r) = row {
        let _ = st.db.insert_config_history(
            "api", "delete", &format!("security-blacklist/{id}"), None,
            &format!("kind={} type={} value={}", r.kind, r.rule_type, r.value),
        ).await;
    }
    crate::sync::spawn_push(st.clone(), crate::sync::Kind::SecurityBlacklist);
    Ok(StatusCode::NO_CONTENT)
}

// ====================== Global fence config ======================

async fn get_config<C: CoreApi + Clone>(
    State(st): State<Arc<AppState<C>>>,
) -> ApiResult<axum::Json<SecurityConfig>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let cfg = st.db.get_security_config().await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(axum::Json(cfg))
}

/// PUT /security/config — fence_mode + method_blocked + fail2ban five-dimensional config.
/// Field-range validation: fence_mode=0/1, method_blocked=uint32, auto_ban=0/1,
/// threshold=1-1000, window_s=1-86400, ban_duration_s=1-604800(7d),
/// ratelimit_regs=1-1000, ratelimit_window_s=1-3600.
/// After writing: spawn_push lets C reload take effect.
async fn put_config<C: CoreApi + Clone + Send + Sync + 'static>(
    State(st): State<Arc<AppState<C>>>,
    Json(body): Json<Value>,
) -> ApiResult<axum::Json<SecurityConfig>> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;

    let fence_mode = body.get("fence_mode")
        .and_then(|v| v.as_i64())
        .ok_or_else(|| ApiError::BadRequest("fence_mode (0 or 1) required".into()))?;
    if fence_mode != 0 && fence_mode != 1 {
        return Err(ApiError::BadRequest("fence_mode must be 0 (performance) or 1 (security)".into()));
    }

    let method_blocked = body.get("method_blocked")
        .and_then(|v| v.as_i64())
        .ok_or_else(|| ApiError::BadRequest("method_blocked (uint32 bitmap) required".into()))?;
    if method_blocked < 0 || method_blocked > 0xffffffff {
        return Err(ApiError::BadRequest("method_blocked out of uint32 range".into()));
    }

    // fail2ban five dimensions (optional, default values filled when omitted)
    let auto_ban = body.get("auto_ban").and_then(|v| v.as_i64()).unwrap_or(1);
    if auto_ban != 0 && auto_ban != 1 {
        return Err(ApiError::BadRequest("auto_ban must be 0 or 1".into()));
    }
    let authfail_threshold = body.get("authfail_threshold").and_then(|v| v.as_i64()).unwrap_or(5);
    if authfail_threshold < 1 || authfail_threshold > 1000 {
        return Err(ApiError::BadRequest("authfail_threshold must be 1-1000".into()));
    }
    let authfail_window_s = body.get("authfail_window_s").and_then(|v| v.as_i64()).unwrap_or(60);
    if authfail_window_s < 1 || authfail_window_s > 86400 {
        return Err(ApiError::BadRequest("authfail_window_s must be 1-86400".into()));
    }
    let ban_duration_s = body.get("ban_duration_s").and_then(|v| v.as_i64()).unwrap_or(3600);
    if ban_duration_s < 1 || ban_duration_s > 604800 {
        return Err(ApiError::BadRequest("ban_duration_s must be 1-604800 (7d)".into()));
    }
    let ratelimit_regs = body.get("ratelimit_regs").and_then(|v| v.as_i64()).unwrap_or(20);
    if ratelimit_regs < 1 || ratelimit_regs > 1000 {
        return Err(ApiError::BadRequest("ratelimit_regs must be 1-1000".into()));
    }
    let ratelimit_window_s = body.get("ratelimit_window_s").and_then(|v| v.as_i64()).unwrap_or(60);
    if ratelimit_window_s < 1 || ratelimit_window_s > 3600 {
        return Err(ApiError::BadRequest("ratelimit_window_s must be 1-3600".into()));
    }

    let ratelimit_invites = body.get("ratelimit_invites").and_then(|v| v.as_i64()).unwrap_or(0);
    if ratelimit_invites < 0 || ratelimit_invites > 1000 {
        return Err(ApiError::BadRequest("ratelimit_invites must be 0-1000".into()));
    }
    let ratelimit_invites_active = body.get("ratelimit_invites_active").and_then(|v| v.as_i64()).unwrap_or(0);
    if ratelimit_invites_active < 0 || ratelimit_invites_active > 1000 {
        return Err(ApiError::BadRequest("ratelimit_invites_active must be 0-1000".into()));
    }

    let cfg = SecurityConfig {
        fence_mode, method_blocked, auto_ban, authfail_threshold, authfail_window_s,
        ban_duration_s, ratelimit_regs, ratelimit_window_s,
        ratelimit_invites, ratelimit_invites_active,
    };
    let saved = st.db.upsert_security_config(&cfg).await
        .map_err(|e| ApiError::Db(e.to_string()))?;

    let _ = st.db.insert_config_history(
        "api", "update", "security-config", None,
        &format!("fence={} blocked=0x{:x} auto_ban={} thr={} win={}s ban={}s rl_regs={} rl_win={}s",
            saved.fence_mode, saved.method_blocked, saved.auto_ban,
            saved.authfail_threshold, saved.authfail_window_s, saved.ban_duration_s,
            saved.ratelimit_regs, saved.ratelimit_window_s),
    ).await;

    // Trigger C reload (re-reads cfg from YAML via cfg_get)
    crate::sync::spawn_push(st.clone(), crate::sync::Kind::SecurityBlacklist);
    Ok(axum::Json(saved))
}

// ====================== nftables firewall ======================

/// GET /security/firewall — list IPs currently in the nftables `nsbc_ban` set.
async fn fw_list<C: CoreApi + Clone>(
    State(_st): State<Arc<AppState<C>>>,
) -> ApiResult<axum::Json<Value>> {
    let ips = tokio::task::spawn_blocking(fw::list_ips)
        .await
        .map_err(|e| {
            tracing::warn!(error = %e, "fw_list join error");
            ApiError::ServiceUnavailable("firewall operation failed".into())
        })?
        .map_err(|e| {
            tracing::warn!(error = %e, "fw_list nft error");
            ApiError::ServiceUnavailable("firewall operation failed".into())
        })?;
    Ok(axum::Json(json!({
        "table": fw::NFT_TABLE,
        "set_v4": fw::NFT_SET_V4,
        "set_v6": fw::NFT_SET_V6,
        "count": ips.len(),
        "ips": ips,
    })))
}

/// POST /security/firewall/sync — pull live ban list from core, push all still-banned IPs into nftables.
/// 差集语义：先 flush 再 add，自动清理过期 ban。幂等（重复调用结果相同）。
async fn fw_sync<C: CoreApi + Clone + Send + Sync + 'static>(
    State(st): State<Arc<AppState<C>>>,
) -> ApiResult<axum::Json<Value>> {
    let bans = st.core.security_ban_list("").await.map_err(|e| {
        ApiError::ServiceUnavailable(format!("security.ban.list failed: {e}"))
    })?;
    let active = bans
        .into_iter()
        .filter(|b| b.remaining_s > 0)
        .map(|b| b.ip)
        .collect::<Vec<_>>();

    let active2 = active.clone();
    let (v4, v6) = tokio::task::spawn_blocking(move || fw::sync_all(&active2))
        .await
        .map_err(|e| {
            tracing::warn!(error = %e, "fw_sync join error");
            ApiError::ServiceUnavailable("firewall sync failed".into())
        })?
        .map_err(|e| {
            tracing::warn!(error = %e, "fw_sync nft error");
            ApiError::ServiceUnavailable("firewall sync failed".into())
        })?;

    Ok(axum::Json(json!({
        "total_banned": active.len(),
        "pushed_v4": v4,
        "pushed_v6": v6,
        "note": "差集同步：nftables 已 flush + replace，过期 ban 已自动剔除",
    })))
}

#[derive(Deserialize)]
pub struct FwIpBody { pub ip: String }

/// POST /security/firewall/add — manually push ONE IP into nftables (independent of core ban list).
/// Useful when ops wants to pre-block an IP before core's ban threshold fires.
async fn fw_add<C: CoreApi + Clone + Send + Sync + 'static>(
    State(_st): State<Arc<AppState<C>>>,
    Json(body): Json<FwIpBody>,
) -> ApiResult<axum::Json<Value>> {
    if !is_valid_ip_literal(&body.ip) {
        return Err(ApiError::BadRequest("invalid ip".into()));
    }
    let ip = body.ip.trim().to_string();
    tokio::task::spawn_blocking(move || -> Result<(), fw::FwError> {
        fw::ensure_table()?;
        fw::add_ip(&ip)?;
        Ok(())
    })
    .await
    .map_err(|e| {
        tracing::warn!(error = %e, "fw_add join error");
        ApiError::ServiceUnavailable("firewall add failed".into())
    })?
    .map_err(|e| {
        tracing::warn!(error = %e, "fw_add nft error");
        ApiError::ServiceUnavailable("firewall add failed".into())
    })?;
    Ok(axum::Json(json!({ "ok": true, "ip": body.ip.trim() })))
}

/// POST /security/firewall/del — remove ONE IP from nftables.
async fn fw_del<C: CoreApi + Clone + Send + Sync + 'static>(
    State(_st): State<Arc<AppState<C>>>,
    Json(body): Json<FwIpBody>,
) -> ApiResult<axum::Json<Value>> {
    if !is_valid_ip_literal(&body.ip) {
        return Err(ApiError::BadRequest("invalid ip".into()));
    }
    let ip = body.ip.trim().to_string();
    tokio::task::spawn_blocking(move || -> Result<(), fw::FwError> {
        fw::ensure_table()?;
        fw::remove_ip(&ip)?;
        Ok(())
    })
    .await
    .map_err(|e| {
        tracing::warn!(error = %e, "fw_del join error");
        ApiError::ServiceUnavailable("firewall delete failed".into())
    })?
    .map_err(|e| {
        tracing::warn!(error = %e, "fw_del nft error");
        ApiError::ServiceUnavailable("firewall delete failed".into())
    })?;
    Ok(axum::Json(json!({ "ok": true, "ip": body.ip.trim() })))
}

// ====================== IP geolocation (server-side proxy) ======================
//
// 前端不能直连国内 IP 归属地接口：免费可用的那几个（百度 opendata 等）都不返回
// Access-Control-Allow-Origin，浏览器跨域会被 CORS 拦；而 CSP 也不该为此放宽到
// 允许脚本/连接任意第三方域。因此由 nsbc-web 代查（服务器在国内，出网正常），
// 同源返回给前端。
//
// 依赖约束：web/ 用 vendor/ 离线构建，不能引入 reqwest 等 HTTP 客户端，
// 这里直接用 std::net::TcpStream 走明文 HTTP（opendata.baidu.com 支持 :80），
// 放进 spawn_blocking 执行，不阻塞 tokio reactor。

#[derive(Deserialize)]
pub struct GeoQueryParams {
    /// 缺省为空串（axum 的 Query 默认会因缺字段 400，这里宽容处理）
    #[serde(default)]
    pub ip: String,
}

/// 归属地缓存：ip -> (归属地, 写入时刻)。归属地几乎不变，
/// TTL 6 小时可把外网请求压到最低（同时满足"最小化传输"要求）。
static GEO_CACHE: Mutex<Option<HashMap<String, (String, Instant)>>> = Mutex::new(None);
const GEO_TTL: Duration = Duration::from_secs(6 * 3600);
const GEO_CACHE_MAX: usize = 4096;

fn geo_cache_get(ip: &str) -> Option<String> {
    let guard = GEO_CACHE.lock().ok()?;
    let map = guard.as_ref()?;
    let (val, at) = map.get(ip)?;
    if at.elapsed() < GEO_TTL {
        Some(val.clone())
    } else {
        None
    }
}

fn geo_cache_put(ip: &str, val: &str) {
    if let Ok(mut guard) = GEO_CACHE.lock() {
        let map = guard.get_or_insert_with(HashMap::new);
        if map.len() >= GEO_CACHE_MAX {
            map.clear(); // 简单上限，归属地数据可随时重新获取
        }
        map.insert(ip.to_string(), (val.to_string(), Instant::now()));
    }
}

fn is_private_addr(ip: &IpAddr) -> bool {
    match ip {
        IpAddr::V4(v4) => {
            v4.is_private() || v4.is_loopback() || v4.is_link_local() || v4.is_unspecified()
        }
        IpAddr::V6(v6) => v6.is_loopback() || v6.is_unspecified(),
    }
}

/// 百度 data[0].location 形如 "上海市上海市 联通" / "法国斯特拉斯堡"：
/// 去掉空格起的运营商后缀，并折叠直辖市重复的"省+市"。
fn clean_location(raw: &str) -> String {
    let s = raw.trim();
    if s.is_empty() {
        return String::new();
    }
    let base = match s.find(' ') {
        Some(i) => s[..i].trim(),
        None => s,
    };
    let chars: Vec<char> = base.chars().collect();
    if !chars.is_empty() && chars.len() % 2 == 0 {
        let half = chars.len() / 2;
        let (a, b) = chars.split_at(half);
        if a == b {
            return a.iter().collect();
        }
    }
    base.to_string()
}

/// 阻塞式查询百度 IP 归属地（明文 HTTP）。
/// 返回 None 表示查询失败或该 IP 查不到归属地（如 IPv6）。
fn fetch_geo_blocking(ip: &str) -> Option<String> {
    const HOST: &str = "opendata.baidu.com";
    let path = format!("/api.php?query={}&co=&resource_id=6006&oe=utf8", ip);
    let addr = (HOST, 80u16).to_socket_addrs().ok()?.next()?;
    let mut stream = TcpStream::connect_timeout(&addr, Duration::from_secs(5)).ok()?;
    stream.set_read_timeout(Some(Duration::from_secs(6))).ok()?;
    stream.set_write_timeout(Some(Duration::from_secs(5))).ok()?;
    // HTTP/1.0 + Connection: close ⇒ 服务端返回后关闭连接，读到 EOF 即可
    let req = format!(
        "GET {} HTTP/1.0\r\nHost: {}\r\nUser-Agent: nsbc-web\r\nAccept: application/json\r\nConnection: close\r\n\r\n",
        path, HOST
    );
    stream.write_all(req.as_bytes()).ok()?;
    let mut buf = Vec::with_capacity(2048);
    stream.read_to_end(&mut buf).ok()?;
    let text = String::from_utf8_lossy(&buf);
    let body = match text.find("\r\n\r\n") {
        Some(i) => &text[i + 4..],
        None => return None,
    };
    let v: Value = serde_json::from_str(body).ok()?;
    let raw = v.get("data")?.get(0)?.get("location")?.as_str()?.to_string();
    let cleaned = clean_location(&raw);
    if cleaned.is_empty() {
        None
    } else {
        Some(cleaned)
    }
}

/// GET /security/geo?ip=1.2.3.4 → { "ip": "...", "location": "上海市" }
/// 非法/内网 IP 不发起外网请求，直接返回空或"内网/本机"。
async fn ip_geo<C: CoreApi + Clone>(
    State(_st): State<Arc<AppState<C>>>,
    Query(q): Query<GeoQueryParams>,
) -> ApiResult<Json<Value>> {
    let ip = q.ip.trim().to_string();
    let parsed: IpAddr = match ip.parse() {
        Ok(v) => v,
        // 非法输入不回显进外网请求 URL，直接给空结果
        Err(_) => return Ok(Json(json!({ "ip": ip, "location": "" }))),
    };
    if is_private_addr(&parsed) {
        return Ok(Json(json!({ "ip": ip, "location": "内网/本机" })));
    }
    if let Some(hit) = geo_cache_get(&ip) {
        return Ok(Json(json!({ "ip": ip, "location": hit })));
    }
    let ip2 = ip.clone();
    let found = tokio::task::spawn_blocking(move || fetch_geo_blocking(&ip2))
        .await
        .ok()
        .flatten()
        .unwrap_or_default();
    if !found.is_empty() {
        geo_cache_put(&ip, &found);
    }
    Ok(Json(json!({ "ip": ip, "location": found })))
}
