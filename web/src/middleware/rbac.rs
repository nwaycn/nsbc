//! RBAC role mapping (REQ-WEB-008 / REQ-OAM-008).
//!
//! Three privilege tiers, aligned with the core command registry's per-command
//! level annotations:
//!   L0 read-only:   view config / calls / metrics / alerts
//!   L1 operations:  reload, hangup, record trigger (snapshot + audit)
//!   L2 high-risk:   change listen addr / certs / ACLs, restart → MUST require
//!                   secondary authorization (P1: short-lived token or dual-confirm,
//!                   REQ-OAM-008)
//!
//! Since W3a identity is issued on login as an HS256 JWT (access token, see crate::auth):
//! after verifying signature/type/expiry/revocation, inject Identity into request
//! extensions. The dev token table (NSBC_DEV_TOKENS) has been removed; mTLS cert
//! CN/O mapping is a follow-up integration item.

use std::sync::Arc;

use axum::extract::{Request, State};
use axum::http::{header, Method};
use axum::middleware::Next;
use axum::response::Response;

use serde_json::json;

use crate::auth::tokens::{now_secs, TokenKind};
use crate::auth::{Identity, PeerCtx, Role};
use crate::coreclient::CoreApi;
use crate::error::ApiError;
use crate::AppState;
/// RW-H3: canonicalize a URL path segment (resolve `..`, `.`, collapse `//`).
/// Prevents `..%2f` / `..` / `//` path traversal bypass of RBAC level checks.
fn canonicalize_path(path: &str) -> String {
    let mut segs: Vec<&str> = Vec::new();
    for seg in path.split('/') {
        match seg {
            "" | "." => {}                         // skip empty & current-dir
            ".." => { segs.pop(); }                // parent-dir: drop prev segment
            s => segs.push(s),
        }
    }
    let mut out = String::with_capacity(path.len());
    for s in segs {
        out.push('/');
        out.push_str(s);
    }
    if out.is_empty() { out.push('/'); }
    out
}

/// Declare required level by request method + path (P0 minimal set; complete table is
/// pushed by the core command registry).
fn required_level(method: &Method, path: &str) -> Role {
    // RW-H3 hardening: canonicalize path before matching to defeat traversal tricks
    let path = canonicalize_path(path);
    let item = path.trim_start_matches('/').trim_end_matches('/');
    let action = item.rsplit('/').next().unwrap_or(item);
    // GET last-segment is a literal resource rather than a fixed-action read-only nested
    // route (whitelist enumeration only, no blanket prefix open): /calls/{id}
    // (uuid_dump diagnostic), /config/{key} (config.get effective value), plus any
    // nested /recordings/{path} (recording file download; handler enforces root
    // containment + extension whitelist). Only GET hits; POST .../hangup naturally
    // unaffected by method difference.
    let get_nested_readonly = method == Method::GET
        && (item.starts_with("recordings/")
            || ["calls/", "config/"].into_iter().any(|p| {
                item.strip_prefix(p)
                    .is_some_and(|rest| !rest.is_empty() && !rest.contains('/'))
            }));
    // 密钥/回调类写操作（POST /ext-keys、POST /ext-keys/:id/revoke、
    // DELETE /ext-keys/:id、POST /webhooks、DELETE /webhooks/:id）末段可能是
    // 数字 id，无法按 action 匹配，因此按路径段识别。
    let ext_admin_write = !matches!(method, &Method::GET | &Method::HEAD | &Method::OPTIONS)
        && item.split('/').any(|s| s == "ext-keys" || s == "webhooks");
    // ACL/防火墙规则变更（POST /security/firewall/{add,del,sync}）与证书、监听
    // 同级：必须 L2 + step-up。按路径识别（"del"/"sync" 不放入通用 action 表，
    // 否则会误伤其他资源的同名动作）。
    let firewall_write = method == Method::POST && {
        let segs: Vec<&str> = item.split('/').collect();
        segs.windows(2).any(|w| w[0] == "security" && w[1] == "firewall")
    };
    match (method, action) {
        // Read-only L0: nested read-only resources (priority over action whitelist,
        // last-segment is literal)
        _ if get_nested_readonly => Role::L0,
        // 密钥/Webhook 写操作：与证书、ACL 同级，需 step-up
        _ if ext_admin_write => Role::L2,
        // 防火墙/ACL 变更：改规则即改攻击面，需 step-up
        _ if firewall_write => Role::L2,
        // Read-only L0
        (
            &Method::GET,
            "version" | "config" | "listens" | "calls" | "channels"
            | "registrations" | "metrics" | "cdrs" | "recordings" | "bans"
            | "blacklist",
        ) => Role::L0,
        // Write-operation dry-run is still read-only (does not change core state)
        (&Method::POST, "validate") => Role::L0,
        // High-risk L2 (resource-level truly dangerous operations)
        (&Method::PUT | &Method::PATCH | &Method::DELETE, "config")
        | (&Method::POST, "restart")
        // W-02 安全修复：呼叫控制命令端点（REQ-CCMD-001 新增的 L2 命令）
        // POST /calls/:id/{kill,answer,hold,mute,broadcast,vad-start,vad-stop,
        //                  transfer,record,send-dtmf,send-msg,originate}
        // 这些端点之前因为 action 名不在显式 L2 表中，会 fall-through 到默认 L1，
        // 导致 L1 JWT 可以执行杀通话、转移、录音等高风险操作。
        | (&Method::POST, "kill" | "answer" | "hold" | "mute" | "broadcast"
           | "vad-start" | "vad-stop" | "transfer" | "record"
           | "send-dtmf" | "send-msg" | "originate"
           // 资金类：POST /balances/:id/{topup,refund}
           | "topup" | "refund") => Role::L2,
        // ★ P1-31 FIX: 写操作兜底从 L1 升到 L2（fail-closed）。
        // 原实现 `_ => Role::L1` 让任何未显式列举的写操作（新 endpoint、
        // 漏项、core 命令被转发到 web 但 web 侧没匹配到）自动对 L1 开放 ——
        // 操作员可执行未预料的危险操作。改为：GET/HEAD/OPTIONS 兜底 L0，
        // 写方法（POST/PUT/PATCH/DELETE）兜底 L2 —— 必须显式降级才能让 L1 操作。
        _ => if matches!(method, &Method::GET | &Method::HEAD | &Method::OPTIONS) {
            Role::L0
        } else {
            Role::L2
        },
    }
}

pub async fn require_auth<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    mut req: Request,
    next: Next,
) -> Result<Response, ApiError> {
    let token = req
        .headers()
        .get(header::AUTHORIZATION)
        .and_then(|v| v.to_str().ok())
        .and_then(|s| s.strip_prefix("Bearer "))
        .ok_or(ApiError::Unauthenticated)?;
    if token.len() > 4096 {
        return Err(ApiError::TokenInvalid);
    }
    let now = now_secs();
    let claims = st
        .auth
        .tokens
        .verify(token, TokenKind::Access, now)?;
    let role = Role::from_u8(claims.role).ok_or(ApiError::TokenInvalid)?;
    if st.auth.sessions.access_revoked(&claims.jti, now) {
        return Err(ApiError::TokenInvalid);
    }

    let need = required_level(req.method(), req.uri().path());
    if role < need {
        return Err(ApiError::Forbidden {
            required: match need {
                Role::L0 => "L0",
                Role::L1 => "L1",
                Role::L2 => "L2",
            },
        });
    }

    // --- RW-C3 hardening: L2 operations require secondary step-up token ---
    // The step-up token is a very short-lived (≤60s) JWT of kind StepUp, bound to
    // the same subject as the access token. Frontend must obtain one via
    // POST /auth/step-up (requires fresh password re-entry) before executing
    // any L2 action (kill/transfer/restart/...).
    if need == Role::L2 {
        let step_tok = req
            .headers()
            .get("x-nsbc-step-up")
            .and_then(|v| v.to_str().ok())
            .ok_or(ApiError::Forbidden { required: "L2+step-up" })?;
        match st.auth.tokens.verify(step_tok, TokenKind::StepUp, now) {
            Ok(step_claims) => {
                if step_claims.sub != claims.sub {
                    tracing::warn!(
                        access_sub = %claims.sub, step_sub = %step_claims.sub,
                        "RBAC step-up token subject mismatch"
                    );
                    return Err(ApiError::Forbidden { required: "L2+step-up" });
                }
                // Max age 60s — reject if older
                if now.saturating_sub(step_claims.iat) > 60 {
                    tracing::warn!(iat = step_claims.iat, now, "RBAC step-up token too old");
                    return Err(ApiError::Forbidden { required: "L2+step-up-expired" });
                }
            }
            Err(_) => {
                tracing::warn!("RBAC step-up token invalid");
                return Err(ApiError::Forbidden { required: "L2+step-up" });
            }
        }
    }
    // REQ-WEB-010: write operations (L1/L2, i.e. non-safe methods) have Web-side
    // independent audit records, including actor / source / method / path / response
    // status; handler-level parameter snapshots are handled per-handler (follow-up).
    // The core side has its own log_audit for commands reaching the control plane (two
    // independent layers).
    let auditable = !matches!(req.method(), &Method::GET | &Method::HEAD | &Method::OPTIONS);
    let peer = req
        .extensions()
        .get::<PeerCtx>()
        .cloned()
        .unwrap_or_default();
    let sub = claims.sub.clone();
    let method = req.method().to_string();
    let path = req.uri().path().to_string();
    req.extensions_mut().insert(Identity(claims));
    let resp = next.run(req).await;
    if auditable {
        st.auth.audit.record(
            "api_write",
            Some(&sub),
            &peer,
            json!({"method": method, "path": path, "status": resp.status().as_u16(),
                  "required_level": need.as_str()}),
        );
    }
    Ok(resp)
}
