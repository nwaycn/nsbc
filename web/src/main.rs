//! NSBC Web management sidecar (REQ-WEB-001~021, P0 skeleton)
//!
//! Copyright 2024-2026 李浩 (Li Hao), 上海宁卫信息技术有限公司
//! Contact: 1354608370@qq.com
//! Licensed under the Apache License, Version 2.0. See LICENSE in project root.
//!
//! Isolation principle (REQ-WEB-001/013): separate process / separate account /
//! separate dependency tree; access to the core is only through the REST API
//! (REQ-OAM-001) and the real-time control protocol (REQ-OAM-004). Faults,
//! jitter and releases do not affect the call plane. The core applies unified
//! rate-limiting / auth / audit for all clients; the sidecar never bypasses
//! permissions (REQ-WEB-020).
//!
//! Security baseline: #![deny(unsafe_code)] (REQ-WEB-011); API version discovery
//! cross-boundary fail-closed (REQ-WEB-020); RBAC L0/L1/L2 is aligned with the
//! core command registry (REQ-WEB-008 / REQ-OAM-008).
#![deny(unsafe_code)]

mod auth;
mod ban_snapshot;
mod config;
mod coreclient;
mod tls;
mod db;
mod error;
mod fw;
mod middleware;
mod poller;
mod ai_agent;
mod routes;
mod setup;
mod static_files;
mod sync;
mod uds_server;
mod ws;                          // REQ-AI-WS-001: Self-implemented WebSocket
use std::net::SocketAddr;
use std::sync::Arc;

use axum::{middleware as axmw, Router};
use axum::http::{HeaderName, HeaderValue};
use tokio::net::TcpListener;
use tokio_rustls::TlsAcceptor;
use tower_http::limit::RequestBodyLimitLayer;
use tower_http::set_header::SetResponseHeaderLayer;
use tracing_subscriber::EnvFilter;
use tracing_subscriber::fmt::time::FormatTime;

use auth::AuthSvc;
use middleware::{apiversion, ratelimit, rbac};
use coreclient::{CoreApi, RealCore};

/// Local short-format timestamp ("HH:MM:SS.mmm") for JSON logs.
struct LocalShortTimer;

impl FormatTime for LocalShortTimer {
    fn format_time(&self, w: &mut tracing_subscriber::fmt::format::Writer<'_>) -> std::fmt::Result {
        // Only use now_utc() — avoids the local-offset feature pulling in a missing vendor dep
        let now = time::OffsetDateTime::now_utc();
        // Short format: MMDD HH:MM:SS.mmm UTC (17 chars, balances date with readability;
        // UTC makes timezone unambiguous)
        let mo = now.month() as u8;
        let d  = now.day();
        let h  = now.hour();
        let m  = now.minute();
        let s  = now.second();
        let ms = now.nanosecond() / 1_000_000;
        write!(w, "{:02}{:02} {:02}:{:02}:{:02}.{:03}Z", mo, d, h, m, s, ms)
    }
}

/// Writer wrapper: rename tracing-subscriber's JSON layer hard-coded "timestamp" field to "tm".
struct TsRenamingWriter(std::io::Stderr);

impl std::io::Write for TsRenamingWriter {
    fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
        static OLD: &[u8] = b"\"timestamp\":\"";
        static NEW: &[u8] = b"\"tm\":\"";
        let mut pos = 0usize;
        let out = &mut self.0;
        while let Some(idx) = buf[pos..].windows(OLD.len()).position(|w| w == OLD) {
            let abs = pos + idx;
            out.write_all(&buf[pos..abs])?;
            out.write_all(NEW)?;
            pos = abs + OLD.len();
        }
        if pos < buf.len() {
            out.write_all(&buf[pos..])?;
        }
        Ok(buf.len())
    }
    fn flush(&mut self) -> std::io::Result<()> { self.0.flush() }
}

/// File version: timestamp → tm, writes to a file.
struct TsRenamingFile(Arc<std::sync::Mutex<std::fs::File>>);

impl std::io::Write for TsRenamingFile {
    fn write(&mut self, buf: &[u8]) -> std::io::Result<usize> {
        static OLD: &[u8] = b"\"timestamp\":\"";
        static NEW: &[u8] = b"\"tm\":\"";
        let mut pos = 0usize;
        let mut out = self.0.lock().unwrap();
        while let Some(idx) = buf[pos..].windows(OLD.len()).position(|w| w == OLD) {
            let abs = pos + idx;
            out.write_all(&buf[pos..abs])?;
            out.write_all(NEW)?;
            pos = abs + OLD.len();
        }
        if pos < buf.len() {
            out.write_all(&buf[pos..])?;
        }
        Ok(buf.len())
    }
    fn flush(&mut self) -> std::io::Result<()> { self.0.lock().unwrap().flush() }
}


/// Client (REQ-WEB-013, the sole channel); tests use a mock, no dyn dispatch or global
/// singletons. Auth domain (accounts/JWT/session state) is in [`AuthSvc`] (REQ-WEB-008).
/// Persistence domain (CDR/audit/config_history) is in [`Db`] (optional, REQ-WEB-013).
#[derive(Clone)]
pub struct AppState<C: CoreApi + Clone> {
    pub core:          C,
    pub auth:          Arc<AuthSvc>,
    pub db:            db::Db,
    pub api_major:     u32,
    pub bind:          SocketAddr,
    pub recording_root: std::path::PathBuf,
    /// REQ-DP-UPLOAD: dialplan playback/ringback wav files live here.
    /// Uploaded files get saved under this dir; app_chain.data uses either
    /// absolute paths or filenames that C-side player resolves from its own
    /// sounds directory — we keep both in sync by setting the same path.
    pub sounds_root: std::path::PathBuf,
    /// REQ-EXT-API-004: true → 即使 127.0.0.1 / ::1 也必须 Bearer Token（默认，安全边界）。
    /// 仅显式设为 false 才允许 loopback 免鉴权（反代部署必须保持 true）。
    pub require_loopback_auth: bool,
    /// P2-13：是否信任反向代理的 X-Forwarded-For（默认 false，见 WebSection::trust_proxy）
    pub trust_proxy: bool,
    /// SESSION real-time event broadcast (nsbc-esl-web §8#1): SESSION events pushed via
    /// C→Web data.sock are fan-out'd through this channel to all `/calls/stream` (SSE)
    /// subscribers — front-end uses this to replace 5-second polling with real-time
    /// refresh. Slow consumers are handled by the broadcast ring buffer (cap 256);
    /// lagging is recorded as lagged, the UDS dispatch hot path never blocks (no back-
    /// pressure, matching project constraints).
    pub calls_tx:      tokio::sync::broadcast::Sender<String>,
    /// VAD_EVENT real-time broadcast (REQ-AI-BARGEIN-001): {"kind":"vad_event",
    /// "payload":{event:"VAD_EVENT",...}} pushed by the C core's vad_engine is fan-out'd
    /// through this channel to the ai_agent module for barge-in decisions. Larger
    /// buffer (cap 1024) because VAD frames are high-frequency.
    pub vad_tx:        tokio::sync::broadcast::Sender<String>,
    /// Persistent snapshot of nsbcd's dynamic ban table (fail2ban). Manual
    /// permanent bans already live in Postgres; this file covers the
    /// auto-banned IPs that would otherwise be lost on nsbcd restart.
    /// Restored on startup, refreshed every 60s in background.
    pub ban_snapshot:  ban_snapshot::SnapshotState,
}

pub const API_MAJOR: u32 = 1;

/// /api/v1 business routes (auth/version governance layered at main assembly,
/// REQ-WEB-009/012/013). login/refresh are public endpoints (no rbac); logout and
/// the rest are rbac-protected.
///
/// The rbac middleware needs to read [`AppState`] (JWT/session table), and axum's
/// `from_fn` does not inject State — we must give it with `from_fn_with_state` at
/// assembly time, so this function directly consumes state and returns a finished
/// `Router<()>`.
fn api_router<C: CoreApi + Clone + 'static>(st: Arc<AppState<C>>) -> Router {
    let protected = Router::new()
        .merge(routes::system::router())
        .merge(routes::extensions::router())
        .merge(routes::gateways::router())
        .merge(routes::trunks::router())
        .merge(routes::sip_profiles::router())
        .merge(routes::route_groups::router())
        .merge(routes::dialplan_rules::router())
        .merge(routes::dialplan_apps::router())
        .merge(routes::ai_backends::router())
        .merge(routes::codecs::router())
        .merge(routes::ha_groups::router())
        .merge(routes::time_groups::router())
        .merge(routes::queues::router())
        .merge(routes::conferences::router())
        .merge(routes::ivr_menus::router())
        .merge(routes::ivr_prompts::router())
        .merge(routes::config::router())
        .merge(routes::calls::router())
        .merge(routes::registrations::router())
        .merge(routes::metrics::router())
        .merge(routes::cdrs::router())
        .merge(routes::report::router())
        .merge(routes::security::router())
        .merge(routes::recordings::router())
        .merge(routes::sounds::router())          // ← 声音文件管理（REQ-DP-UPLOAD）
        .merge(routes::billing::router())
        .merge(routes::transcode::router())
        .merge(routes::tenants::router())
        .merge(routes::auth::protected_router())
        .merge(routes::ext_admin::router())
        .layer(axmw::from_fn_with_state(st.clone(), rbac::require_auth::<C>));
    Router::new()
        .merge(routes::auth::public_router())
        .merge(protected)
        .layer(axmw::from_fn_with_state(st.clone(), ratelimit::enforce::<C>))
        .layer(axmw::from_fn(apiversion::enforce))
        .layer(RequestBodyLimitLayer::new(1024 * 1024))
        .with_state(st)
}

/// REQ-EXT-API-001: External API surface `/ext/v1/*`.
///
/// 和 Web UI 的 `/api/v1/*`（JWT + rbac）**完全隔离** —— 外部系统只需要一个
/// API Key（Bearer `nsbc_live_<32bytes>`）就能完成控制（originate/hangup）、
/// 监控（calls/system）、事件接收（SSE stream）三件事。
/// 走自己的 middleware 链：ext_key（API Key 鉴权）→ ratelimit（限流），
/// **不走** rbac（Web UI JWT）和 apiversion（Web UI 版本治理）。
fn ext_router<C: CoreApi + Clone + 'static>(st: Arc<AppState<C>>) -> Router {
    // 和 api_router 完全相同的内部模式：
    // Router::new() 被 merge 的 Router<Arc<AppState<C>>> 推断成同样的类型
    // layer 注入 middleware（from_fn_with_state 捕获 Arc<AppState<C>>）
    // 最后 .with_state(st) 保持 Router<Arc<AppState<C>>>
    // 函数签名 -> Router（默认 Router<()>）靠隐式转换匹配 api_router 同模式
    Router::new()
        .merge(routes::ext::router::<C>())
        // REQ-AI-ROUTE-001: 同一套 dialplan handler 以 ext_key 鉴权暴露给 AI Agent，
        // 使其无需 Web UI JWT（登录强制验证码）即可自动同步呼入路由规则。
        // handler 不依赖 JWT claims，仅复用 State/body，逻辑零改动。
        .merge(routes::dialplan_rules::router::<C>())
        // REQ-AI-LINE-001: 中继列表以 ext_key 暴露，供 AI Agent 线路组页面勾选绑定。
        .merge(routes::trunks::router::<C>())
        // REQ-AI-DIRECTORY-001: 分机 / 分机队列（座席组）只读目录，供 AI Agent 转人工选目标。
        // 独立 handler（字段白名单，绝不下发 password/ha1），不复用 /api/v1/extensions。
        .merge(routes::ext_directory::router::<C>())
        .layer(axmw::from_fn_with_state(st.clone(), middleware::ext_key::require_ext_key::<C>))
        .layer(axmw::from_fn_with_state(st.clone(), middleware::ratelimit::enforce::<C>))
        .with_state(st)
}

/// Full application: /api/v1 business surface + unauthenticated /health probe +
/// security response headers. **Plus /ext/v1 external API surface** (REQ-EXT-API-001):
/// independent from Web UI JWT — uses API Key auth, lets call-centers / CRMs / AI Agents
/// control + monitor + receive events with zero client deployment.
fn app_router<C: CoreApi + Clone + 'static>(state: Arc<AppState<C>>) -> Router {
    let ws_router = ws::router::<C>(state.clone())
        .layer(axmw::from_fn_with_state(state.clone(), crate::middleware::ratelimit::enforce::<C>));
    let rec_router = routes::recordings::protected_file_router(state.clone())
        .layer(axmw::from_fn_with_state(state.clone(), crate::middleware::ratelimit::enforce::<C>));
    let app = Router::new()
        .nest("/api/v1", api_router(state.clone()))
        .nest("/ext/v1", ext_router(state.clone()))
        .nest("/ws", ws_router)  // REQ-AI-WS-001: /ws/ai-media/:call_id — 内部自验 token + 限流
        .merge(rec_router)       // ← /recordings/*（JWT 鉴权 + 限流）
        .route("/health", axum::routing::get(routes::system::health))
        // 正常模式下显式告知前端“已配置完成”，用于初始化向导重启后的自动刷新判断
        .route("/setup/status", axum::routing::get(setup_not_required))
        .merge(static_files::router());
    harden(app)
}

async fn setup_not_required() -> axum::Json<serde_json::Value> {
    axum::Json(serde_json::json!({ "required": false }))
}

/// Security response headers layer (OWASP baseline). NOTE: the UI loads
/// `vendor/vue.global.prod.js` and defines components with `template:` strings,
/// so Vue's runtime template compiler calls `new Function()` → 'unsafe-eval' is
/// required. It can only be dropped after migrating to build-time precompiled
/// render functions (or a CSP nonce-based compile step). inline scripts + style
/// attributes in index.html still require 'unsafe-inline'. media-src adds blob:
/// because recordings are fetched with Authorization and played via
/// URL.createObjectURL(blob).
pub(crate) fn harden(app: Router) -> Router {
    let csp = "default-src 'self'; \
        script-src 'self' 'unsafe-inline' 'unsafe-eval'; \
        style-src 'self' 'unsafe-inline'; \
        img-src 'self' data:; \
        media-src 'self' blob:; \
        font-src 'self'; \
        connect-src 'self' ws: wss: stun: stuns:; \
        frame-ancestors 'none'; \
        base-uri 'self'; \
        form-action 'self'";

    // Add security headers layer by layer (SetResponseHeaderLayer overwrites duplicates)
    app.layer(SetResponseHeaderLayer::if_not_present(
        HeaderName::from_static("content-security-policy"),
        HeaderValue::from_static(csp),
    ))
    .layer(SetResponseHeaderLayer::if_not_present(
        HeaderName::from_static("x-frame-options"),
        HeaderValue::from_static("DENY"),
    ))
    .layer(SetResponseHeaderLayer::if_not_present(
        HeaderName::from_static("x-content-type-options"),
        HeaderValue::from_static("nosniff"),
    ))
    .layer(SetResponseHeaderLayer::if_not_present(
        HeaderName::from_static("referrer-policy"),
        HeaderValue::from_static("strict-origin-when-cross-origin"),
    ))
    .layer(SetResponseHeaderLayer::if_not_present(
        HeaderName::from_static("permissions-policy"),
        HeaderValue::from_static("camera=(self), microphone=(self), geolocation=()"),
    ))
    .layer(SetResponseHeaderLayer::if_not_present(
        HeaderName::from_static("strict-transport-security"),
        HeaderValue::from_static("max-age=31536000; includeSubDomains"),
    ))
}

/// 生效 DSN 候选（未做文件存在性检查）：NSBC_DB_DSN 环境变量 > cfg.db.dsn（向导写回的 nsbc.yaml）。
fn configured_dsn(cfg: &config::DbSection) -> Option<(String, &'static str)> {
    if let Ok(v) = std::env::var("NSBC_DB_DSN") {
        if !v.trim().is_empty() {
            return Some((v, "environment override"));
        }
    }
    if !cfg.dsn.is_empty() {
        return Some((cfg.dsn.clone(), "config"));
    }
    None
}

/// Phase 4 DB DSN bootstrap:
/// Precedence: NSBC_DB_DSN env > cfg.db.dsn（向导写回的 nsbc.yaml）> 遗留 SQLite 文件 > 未配置。
/// 返回 None 表示需要进入 Web 初始化向导（setup.rs），由用户在首页选择数据库。
///
/// ★ 不可回退约定（删除库 = 重新进入 setup）：只要最终生效的 DSN 指向的 SQLite 文件不存在，
///   无论它来自环境变量还是 yaml，一律进入初始化向导，绝不静默重建空库——否则运维删库后
///   会被自动补一个空库，用户永远拿不到“重新选择数据库后端”的机会。
fn resolve_db_dsn(cfg: &config::DbSection) -> Option<String> {
    let Some((dsn, source)) = configured_dsn(cfg) else {
        // 旧版隐式默认库（db/web.db）不再静默接管：文件存在时只提示，
        // 由初始化向导让管理员确认是否继续使用它；否则删除库目录后仍会直接
        // 进入登录页，无法重新选择数据库后端。
        let legacy = std::path::PathBuf::from("db/web.db");
        if legacy.exists() {
            tracing::warn!(
                path = %legacy.display(),
                "legacy default SQLite file found — entering Web setup wizard (choose sqlite to keep it)"
            );
        }
        return None;
    };
    if let Some(p) = config::sqlite_dsn_path(&dsn) {
        if !p.exists() {
            tracing::warn!(
                source,
                dsn = %dsn,
                path = %p.display(),
                "SQLite database file is missing — entering Web setup wizard"
            );
            return None;
        }
    }
    tracing::info!(source, "database DSN resolved");
    Some(dsn)
}

/// 初始化向导里 SQLite 的预填路径：沿用生效 DSN（env > yaml）里的原路径，
/// 这样删除库文件后向导默认填的就是原来的位置。
fn setup_sqlite_hint(cfg: &config::DbSection) -> Option<std::path::PathBuf> {
    configured_dsn(cfg).and_then(|(dsn, _)| config::sqlite_dsn_path(&dsn))
}

#[tokio::main]
async fn main() -> Result<(), Box<dyn std::error::Error>> {
    // rustls 0.23 requires explicit CryptoProvider install before any TLS operation
    // certon (may pull aws-lc-rs) + us (ring) dual provider together causes rustls to
    // fail auto-selection → panic. Use ring uniformly (matches Cargo.toml ring 0.17 /
    // rcgen(ring) / rustls(ring))
    let _ = rustls::crypto::ring::default_provider().install_default();

    // Sub-commands first (hash-password does not load any Web domain)
    let args: Vec<String> = std::env::args().collect();
    if args.get(1).map(String::as_str) == Some("hash-password") {
        run_hash_password(&args[2..]); // returns !
    }

    // Parse -c/--config argument
    let mut config_path: Option<&str> = None;
    let mut i = 1;
    while i < args.len() {
        match args[i].as_str() {
            "-c" | "--config" => {
                config_path = args.get(i + 1).map(String::as_str);
                i += 2;
            }
            "-h" | "--help" => {
                println!(
                    "nsbc-web - NSBC Web management sidecar\n\n\
                     USAGE:\n  nsbc-web [-c|--config <path>] [hash-password <user> <L0|L1|L2>]\n\n\
                     OPTIONS:\n  -c, --config PATH   Config file (default: ./conf/nsbc.yaml or /etc/nsbc/nsbc.yaml)\n  -h, --help          Show this help"
                );
                std::process::exit(0);
            }
            _ => i += 1,
        }
    }

    // Logging: logs/nsbc-web.log under binary directory by default.
    // NSBC_LOG_DIR can override it — Debian 包里程序目录 /usr/lib/nsbc 是只读的
    // （ProtectSystem=full），日志必须落到 /var/log/nsbc 才写得进去。
    let exe_dir = std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(|d| d.to_path_buf()))
        .unwrap_or_else(|| std::path::PathBuf::from("."));
    let log_dir = match std::env::var_os("NSBC_LOG_DIR") {
        Some(v) if !v.is_empty() => std::path::PathBuf::from(v),
        _ => exe_dir.join("logs"),
    };
    if let Err(e) = std::fs::create_dir_all(&log_dir) {
        eprintln!("nsbc-web: cannot create {}: {e}; falling back to stderr", log_dir.display());
    }
    let log_path = log_dir.join("nsbc-web.log");
    match std::fs::OpenOptions::new().create(true).append(true).open(&log_path) {
        Ok(f) => {
            let file = Arc::new(std::sync::Mutex::new(f));
            tracing_subscriber::fmt()
                .with_env_filter(EnvFilter::try_from_default_env()
                    .unwrap_or_else(|_| "nsbc_web=info,tower_http=warn".into()))
                .with_writer(move || TsRenamingFile(file.clone()))
                .with_timer(LocalShortTimer)
                .json()
                .init();
            eprintln!("nsbc-web: logging to {}", log_path.display());
        }
        Err(e) => {
            eprintln!("nsbc-web: cannot open {}: {e}; falling back to stderr", log_path.display());
            tracing_subscriber::fmt()
                .with_env_filter(EnvFilter::try_from_default_env()
                    .unwrap_or_else(|_| "nsbc_web=info,tower_http=warn".into()))
                .with_writer(|| TsRenamingWriter(std::io::stderr()))
                .with_timer(LocalShortTimer)
                .json()
                .init();
        }
    }

    // Load configuration (env > file > defaults)
    let cfg = config::WebConfig::load(config_path)?;
    let bind: SocketAddr = cfg.bind_addr()?;

    // 安全边界提示：非 loopback 监听 + 关闭 loopback 鉴权 = 任何来源都可免 Key 调用 /ext/v1。
    if !bind.ip().is_loopback() && !cfg.web.ext.require_loopback_auth {
        tracing::warn!(
            %bind,
            "web.ext.require_loopback_auth=false while listening on a non-loopback address; \
             all /ext/v1 requests bypass API Key authentication — set require_loopback_auth: true \
             unless this deployment is fully trusted"
        );
    }

    // TLS certificates: auto-generate self-signed / explicit PEM / public ACME (certmagic)
    let tls_source = if cfg.web.tls.enabled {
        match tls::init(&cfg.web.tls, bind).await {
            Ok(src) => {
                match &src {
                    tls::TlsSource::Internal { renew_task, .. } => {
                        tracing::info!(
                            "TLS ready ✅ (cert mode = internal, auto-renew = {})",
                            renew_task.is_some()
                        );
                    }
                    #[cfg(feature = "acme")]
                    tls::TlsSource::Public { .. } => {
                        tracing::info!("TLS ready ✅ (cert mode = public ACME via rustls-acme TLS-ALPN-01)");
                    }
                    tls::TlsSource::PlainHttp => unreachable!(),
                }
                Some(src)
            }
            Err(e) => {
                // W-04 安全修复：tls.enabled=true 但初始化失败 → fail-closed
                // 不再静默降级为明文 HTTP。生产配置必须正确。
                tracing::error!(
                    "tls cert setup failed: {e}; refusing to fall back to plain HTTP (tls.enabled=true)"
                );
                return Err(e.into());
            }
        }
    } else {
        tracing::warn!("tls disabled — WebRTC getUserMedia will only work on localhost");
        None
    };

    if bind.ip().is_unspecified() {
        let tls_on = tls_source.is_some();
        tracing::warn!(
            "binding on wildcard; {}",
            if tls_on { "TLS enabled" }
            else { "no TLS — production behind mTLS terminator" }
        );
    }

    // ---------- 首次启动：数据库未配置 → Web 初始化向导 ----------
    // 不再走 TTY 交互：直接提供首页向导，由用户选择 sqlite/postgres/mysql；
    // JWT 密钥、初始管理员密码由服务端自动生成（见 setup.rs）。
    let dsn = match resolve_db_dsn(&cfg.db) {
        Some(d) => d,
        None => {
            let config_file = config::config_file_path(config_path);
            // 默认库沿用项目约定 <项目根>/db/web.db（与 conf/nsbc.yaml 中
            // sqlite:///../db/web.db 示例一致）；若原配置指向的 sqlite 文件
            // 已丢失则沿用原路径，其次优先已存在的 CWD/db/web.db。
            let default_sqlite = match config_file.parent() {
                // 配置文件在 conf/ 下 → 项目根/db/web.db
                Some(conf) if conf.file_name().and_then(|n| n.to_str()) == Some("conf") => {
                    conf.parent()
                        .map(|root| root.join("db").join("web.db"))
                        .unwrap_or_else(|| exe_dir.join("db").join("web.db"))
                }
                // 找不到配置文件时与可执行文件同级 → exe_dir/db/web.db
                _ => exe_dir.join("db").join("web.db"),
            };
            let sqlite_path = setup_sqlite_hint(&cfg.db)
                .or_else(|| {
                    std::env::current_dir()
                        .ok()
                        .map(|d| d.join("db").join("web.db"))
                        .filter(|p| p.exists())
                })
                .unwrap_or(default_sqlite);
            tracing::warn!(
                config = %config_file.display(),
                sqlite = %sqlite_path.display(),
                "database not configured — entering Web setup wizard mode (open the Web UI)"
            );
            // 启动日志落到文件，这里额外在控制台提示运维直接打开首页完成初始化
            eprintln!(
                "nsbc-web: database not configured — open {}://{}/ in a browser to finish setup",
                if tls_source.is_some() { "https" } else { "http" },
                bind
            );
            let app = setup::router(Arc::new(setup::SetupCtx { config_file, sqlite_path }));
            serve_app(app, bind, tls_source).await?;
            return Ok(());
        }
    };

    // Core control channel: use cfg.core.control_sock instead of hard-coded from_env
    let core = RealCore::from_config(&cfg.core);
    tracing::info!(?core, "core control client initialized");

    // ---------- Phase 4 Web DB bootstrap ----------
    // dsn 已在上面解析（env > nsbc.yaml > 遗留 SQLite）；这里只负责建池与建表。
    let db = db::Db::from_dsn(&dsn).await;

    // Auth domain: use cfg.auth instead of from_env (includes default account injection)
    // 无 DB 时忽略 YAML 内置 JWT 密钥，改用进程内随机值（开源默认值不能当签名密钥用）；
    // 显式设置的 NSBC_JWT_SECRET 仍优先。
    let auth = Arc::new(if !db.is_available() {
        AuthSvc::from_config_ephemeral(&cfg.auth)?
    } else {
        AuthSvc::from_config(&cfg.auth)?
    });

    // Startup seed: 仅在 web_users 里没有可用 admin 时建号（幂等，已有口令绝不覆盖）。
    // Password hash generated by auth::accounts::hash_password_argon2id (argon2id, production parameters).
    // 密码来源优先级：NSBC_DEFAULT_ADMIN_PW 环境变量 > auth.default_admin_pw 配置 > fallback "Admin123"。
    // 数据库是唯一权威：库里已有 admin 且 password_phc 非空 → 登录一律用库里的口令，
    // 启动 seed 不做任何覆盖；运维应急重置用 NSBC_RESET_ADMIN=1 重启一次。
    {
        use auth::accounts::hash_password_argon2id;
        let admin_pw = std::env::var("NSBC_DEFAULT_ADMIN_PW").ok()
            .or_else(|| {
                if cfg.auth.default_admin_pw.is_empty() { None }
                else { Some(cfg.auth.default_admin_pw.clone()) }
            })
            .unwrap_or_else(|| {
                tracing::warn!(
                    "no admin password configured — falling back to hardcoded 'Admin123'; \
                     production MUST set NSBC_DEFAULT_ADMIN_PW or auth.default_admin_pw in YAML. \
                     (NSBC is open-source — default password is intentional for out-of-box usability)"
                );
                "Admin123".to_string()
            });
        match hash_password_argon2id(&admin_pw) {
            Ok(phc) => {
                // 已有 admin 行（password_phc 非空）→ 一律沿用库里的口令，不覆盖
                db.ensure_default_web_user("admin", "L2", &phc).await;
            }
            Err(e) => {
                tracing::error!(error = %e,
                    "failed to hash admin password for web_users seed");
            }
        }
    }

    // RW-H5 hardening: background session purge. Every 60s drop expired entries
    // from active/used/denied tables to prevent HashMap memory bloat when traffic
    // stops. SessionStore has lazy purge on capacity edges, but no traffic = no purge.
    {
        let auth_purge = Arc::clone(&auth);
        tokio::spawn(async move {
            let mut tick = tokio::time::interval(tokio::time::Duration::from_secs(60));
            tick.tick().await; // skip immediate first tick, give system time to settle
            loop {
                tick.tick().await;
                let now = auth::tokens::now_secs();
                let (a, u, d) = auth_purge.sessions.purge_expired(now);
                tracing::debug!(active = a, used = u, denied = d, "session store purged");
            }
        });
    }

    // registrations 过期行兜底回收：C 侧 loc_sweep 只能删「内存里还存在」的绑定，
    // nsbcd 重启后 loc_db 为空，重启前写入的行永远等不到 DELETE → 定期回收，
    // 避免幽灵行永久堆积（过期行任何时刻删除都安全，与 HA 角色无关）。
    if db.is_available() {
        let db_purge = db.clone();
        tokio::spawn(async move {
            let mut tick = tokio::time::interval(tokio::time::Duration::from_secs(60));
            tick.tick().await; // 跳过立即触发，等系统稳定
            loop {
                tick.tick().await;
                match db_purge.purge_expired_registrations(120).await {
                    Ok(n) if n > 0 => {
                        tracing::debug!(rows = n, "expired registration rows purged");
                    }
                    Ok(_) => {}
                    Err(e) => tracing::warn!(error = %e, "purge expired registrations failed"),
                }
            }
        });
    }

    let recording_root = std::path::PathBuf::from(&cfg.recording.path);
    // Ensure recording_root dir exists — nsbcd may not have created it yet when nsbc-web starts first.
    if !recording_root.exists() {
        if let Err(e) = std::fs::create_dir_all(&recording_root) {
            tracing::warn!(path = %recording_root.display(), err = %e, "create recording_root failed");
        } else {
            tracing::info!(path = %recording_root.display(), "created recording_root");
        }
    }
    tracing::info!(
        "recording_root = {} (exists={})",
        recording_root.display(),
        recording_root.exists()
    );

    // REQ-DP-UPLOAD: sounds_root — dialplan playback/ringback wav files.
    // C-side player default is /var/sounds; web side writes to the same dir
    // so app_chain.data can use the same absolute path that C resolves.
    let sounds_root: std::path::PathBuf = std::path::PathBuf::from("/var/sounds");
    if !sounds_root.exists() {
        if let Err(e) = std::fs::create_dir_all(&sounds_root) {
            tracing::warn!(path = %sounds_root.display(), err = %e, "create sounds_root failed");
        } else {
            tracing::info!(path = %sounds_root.display(), "created sounds_root");
        }
    }
    tracing::info!(
        "sounds_root = {} (exists={})",
        sounds_root.display(),
        sounds_root.exists()
    );

    // Persistent ban snapshot: nsbcd's fail2ban table is pure in-memory. We
    // own the on-disk copy here — on startup we re-arm still-active bans from
    // `data_dir/security_bans.json` into nsbcd via UDS, then spawn a 60s
    // background tick that refreshes the file from `security.ban.list`.
    // Manual permanent bans already live in Postgres (security_blacklist);
    // this file only covers auto-banned IPs.
    let ban_snapshot_dir = exe_dir.join("data");
    let ban_snapshot_state = match ban_snapshot::new_state(&ban_snapshot_dir) {
        Ok(s) => s,
        Err(e) => {
            tracing::error!(
                path = %ban_snapshot_dir.display(), error = %e,
                "ban snapshot dir unavailable — auto-ban persistence disabled"
            );
            // Fall back to a state pointing at /dev/null-ish path; restore/save
            // will just no-op on missing file. We still want handlers to compile.
            ban_snapshot::new_state(std::path::Path::new("/tmp/nsbc-ban-snapshot"))
                .unwrap_or_else(|_| ban_snapshot::new_state(std::path::Path::new(".")).expect("cwd data dir"))
        }
    };
    tracing::info!(
        path = %ban_snapshot_state.path().display(),
        "ban snapshot state ready"
    );
    // Restore active bans from disk into nsbcd (non-fatal if core offline).
    ban_snapshot::restore(&ban_snapshot_state, &core).await;
    // Background refresher: pull ban list → rewrite file every 60s.
    ban_snapshot::spawn(ban_snapshot_state.clone(), core.clone());

    let state = Arc::new(AppState {
        core,
        auth,
        db,
        api_major: API_MAJOR,
        bind,
        recording_root: recording_root.clone(),
        sounds_root: sounds_root.clone(),
        require_loopback_auth: cfg.web.ext.require_loopback_auth,
        trust_proxy: cfg.web.trust_proxy,
        calls_tx: tokio::sync::broadcast::channel(256).0,
        vad_tx:   tokio::sync::broadcast::channel(1024).0,
        ban_snapshot: ban_snapshot_state,
    });

    // CDR background poller: fetch core-side cdr.recent every 15s → write DB.
    poller::spawn(state.clone(), 15, 100);

    // nftables auto-ban synchronizer: every 60s pull security.ban.list → push
    // all still-banned IPs into nftables table `inet nsbc_ban`, dropping packets
    // at NIC level so reactor threads / slab pools are not even woken up by flood.
    // Fail-open: if nft binary missing on host, task logs once then retries silently;
    // dynamic ban still works inside nsbc — firewall sync is a hardening layer.
    fw::spawn(state.clone(), 60);

    // AI Agent barge-in background task (REQ-AI-BARGEIN-001 P0):
    // Subscribe to VAD_EVENT pushed by C core's vad_engine; auto-mute AI side when user speaks.
    ai_agent::spawn(state.clone());

    // HA: every 60s full re-push config to local nsbcd (standby node does not handle CRUD,
    // relies on this to keep core in-memory tables fresh; idempotent, single-node deployments
    // are also harmless).
    sync::spawn_periodic_push(state.clone());

    // UDS Data Service: C→Web write-through (CDR/registrations/runtime state written into DB
    // in real time). Strip "unix:" prefix — UnixListener::bind needs a plain file path
    let uds_path = std::path::PathBuf::from(
        cfg.core.data_sock
            .strip_prefix("unix:")
            .unwrap_or(&cfg.core.data_sock),
    );
    match uds_server::start(state.clone(), uds_path.clone()) {
        Ok(_) => {
            tracing::info!(path = %uds_path.display(), "UDS Data Service bound (C→Web write-through)");
        }
        Err(e) => {
            tracing::error!(error = %e, path = %uds_path.display(), "UDS Data Service bind failed — write-through disabled, poller fallback active");
        }
    }

    let app = app_router(state);
    serve_app(app, bind, tls_source).await
}

/// 统一的 HTTP/HTTPS 服务入口：初始化向导模式与正常模式共用同一套 TLS/accept 逻辑。
async fn serve_app(
    app: Router,
    bind: SocketAddr,
    tls_source: Option<tls::TlsSource>,
) -> Result<(), Box<dyn std::error::Error>> {
    let listener = TcpListener::bind(bind).await?;

    // ---- accept loop (three TlsSource branches) ----
    match tls_source {
        Some(tls::TlsSource::Internal { holder, .. }) => {
            tracing::info!(
                "nsbc-web listening on https://{}/api/v1 (internal TLS + hot-renew)",
                bind
            );
            // Per-iteration fresh ctrl_c() future — tokio 1.54+ makes it a hard panic if the
            // SAME signal future / JoinHandle gets polled twice after completion. Creating a
            // brand-new CtrlC per loop keeps each poll isolated.
            loop {
                tokio::select! {
                    biased;
                    _ = tokio::signal::ctrl_c() => break,
                    accept_result = listener.accept() => {
                        let (stream, peer) = match accept_result {
                            Ok(v) => v,
                            Err(e) => { tracing::warn!("tcp accept: {e}"); continue; }
                        };
                        let acceptor = {
                            let guard = holder.read().expect("holder poisoned");
                            guard.clone()
                        };
                        let app = app.clone();
                        tokio::spawn(async move {
                            handle_tls_stream(acceptor, stream, peer, app).await;
                        });
                    }
                }
            }
        }

        #[cfg(feature = "acme")]
        Some(tls::TlsSource::Public { rustls_config }) => {
            tracing::info!(
                "nsbc-web listening on https://{}/api/v1 (rustls-acme TLS-ALPN-01 — dynamic ResolvesServerCert)",
                bind
            );
            // TlsAcceptor::from already wraps Arc internally; clone is O(1)
            let acceptor = Arc::new(TlsAcceptor::from(rustls_config));
            // Same per-iteration fresh ctrl_c() as the Internal branch — avoids the
            // tokio 1.54+ JoinHandle double-poll panic.
            loop {
                tokio::select! {
                    biased;
                    _ = tokio::signal::ctrl_c() => break,
                    accept_result = listener.accept() => {
                        let (stream, peer) = match accept_result {
                            Ok(v) => v,
                            Err(e) => { tracing::warn!("tcp accept: {e}"); continue; }
                        };
                        let acceptor = acceptor.clone();
                        let app = app.clone();
                        tokio::spawn(async move {
                            handle_tls_stream(acceptor, stream, peer, app).await;
                        });
                    }
                }
            }
        }

        _ => {
            tracing::info!("nsbc-web listening on http://{}/api/v1", bind);
            axum::serve(
                listener,
                app.into_make_service_with_connect_info::<SocketAddr>(),
            )
            .with_graceful_shutdown(shutdown_signal())
            .await?;
            return Ok(());
        }
    }
    Ok(())
}

async fn handle_tls_stream(
    acceptor: Arc<TlsAcceptor>,
    stream: tokio::net::TcpStream,
    peer: SocketAddr,
    app: axum::Router,
) {
    let tls_stream = match acceptor.as_ref().accept(stream).await {
        Ok(s) => s,
        Err(e) => {
            let emsg = format!("{e}");
            if emsg.contains("InvalidContentType") {
                tracing::debug!(%peer, "tls accept skipped (non-TLS client): {emsg}");
            } else {
                tracing::warn!(%peer, "tls accept failed: {emsg}");
            }
            return;
        }
    };

    // RFC 8737: TLS-ALPN-01 挑战握手完成后必须立即关闭连接，绝不交给 HTTP 路由
    #[cfg(feature = "acme")]
    if tls_stream.get_ref().1.alpn_protocol() == Some(rustls_acme::acme::ACME_TLS_ALPN_NAME) {
        tracing::debug!(%peer, "completed TLS-ALPN-01 challenge handshake");
        return;
    }

    let io = hyper_util::rt::TokioIo::new(tls_stream);

    // ─── REQ-EXT-API-004: 在 TLS 分支也注入 peer ConnectInfo ───
    // HTTP 分支用 axum::serve + into_make_service_with_connect_info::<SocketAddr>() 自动注入；
    // TLS 分支是我们手动 accept loop → 必须自己在每个 Request 里塞 ConnectInfo(peer)，
    // 否则 ext_key middleware 的 loopback 短路永远看不到 peer IP。
    use tower::ServiceBuilder;
    let inner = ServiceBuilder::new()
        .map_request(move |mut req: axum::http::Request<hyper::body::Incoming>| {
            req.extensions_mut().insert(axum::extract::ConnectInfo(peer));
            req
        })
        .service(app.clone().into_service());
    // tower::Service → hyper::Service 桥接（MapRequest 只实现 tower trait，
    // hyper serve_connection 要 hyper::Service trait）
    let svc = hyper_util::service::TowerToHyperService::new(inner);

    /* ★ with_upgrades() 必须显式开启：/ws/ai-media/:call_id 是手写 101 握手 +
     * hyper::upgrade::on()，未开启时 upgrade::on 立刻返回
     * "upgrade expected but low level API in use" → 连接被 drop →
     * Go agent 侧表现为连上即 EOF（AI 全程无输入）。 */
    let _ = hyper::server::conn::http1::Builder::new()
        .keep_alive(true)
        .serve_connection(io, svc)
        .with_upgrades()
        .await;
}

/// `hash-password` subcommand implementation (synchronous, one-shot CLI; exits 1 on failure).
fn run_hash_password(args: &[String]) -> ! {
    let usage = "usage: nsbc-web hash-password <username> <L0|L1|L2>\n\
                 password is read from stdin (one line, trimmed trailing CR/LF)";
    let (username, role_s) = match (args.first(), args.get(1)) {
        (Some(u), Some(r)) => (u.as_str(), r.as_str()),
        _ => {
            eprintln!("{usage}");
            std::process::exit(2);
        }
    };
    let role = match auth::Role::parse(role_s) {
        Some(r) => r,
        None => {
            eprintln!("error: role must be one of L0/L1/L2");
            std::process::exit(2);
        }
    };
    if !auth::valid_username(username) {
        eprintln!("error: invalid username (1..64 bytes, alnum and . _ - @)");
        std::process::exit(2);
    }
    use std::io::Read;
    let mut input = String::new();
    if std::io::stdin().read_to_string(&mut input).is_err() {
        eprintln!("error: failed to read password from stdin");
        std::process::exit(1);
    }
    let password = input.trim_end_matches(['\r', '\n']);
    let policy = auth::accounts::PasswordPolicy::from_env().unwrap_or_default();
    if let Err(e) = policy.validate(password) {
        eprintln!("error: {e}");
        std::process::exit(1);
    }
    match auth::accounts::hash_password_argon2id(password) {
        Ok(phc) => {
            println!("{}:{}:{phc}", role.as_str(), username);
            std::process::exit(0);
        }
        Err(e) => {
            eprintln!("error: {e}");
            std::process::exit(1);
        }
    }
}

async fn shutdown_signal() {
    let _ = tokio::signal::ctrl_c().await;
    tracing::info!("shutdown signal received, draining");
}

#[cfg(test)]
mod tests {
    //! Full-link (JWT login sessions + version governance + RBAC + routes + mock core)
    //! smoke tests.
    use std::collections::BTreeMap;
    use std::net::SocketAddr;
    use std::sync::Arc;

    use axum::body::Body;
    use axum::http::{HeaderName, Method, Request, StatusCode};
    use serde_json::Value;
    use tower::ServiceExt;

    use argon2::password_hash::SaltString;
    use argon2::{Algorithm, Argon2, Params, PasswordHasher, Version};

    use crate::auth::AuthSvc;
    use crate::coreclient::{CoreError, MockCore};
    use crate::{app_router, AppState, API_MAJOR};

    const API_HDR: HeaderName = HeaderName::from_static("x-nsbc-api-version");

    /// Test argon2id PHC (low-cost parameters; verify algorithm path is identical to prod).
    fn phc(password: &str) -> String {
        let mut raw = [0u8; 16];
        getrandom::getrandom(&mut raw).unwrap();
        let salt = SaltString::encode_b64(&raw).unwrap();
        // m=4MiB/t=1/p=1: below production recommendation but enough to cover argon2id
        // verification path.
        let arg = Argon2::new(
            Algorithm::Argon2id,
            Version::V0x13,
            Params::new(4096, 1, 1, None).unwrap(),
        );
        arg.hash_password(password.as_bytes(), &salt).unwrap().to_string()
    }

    async fn app() -> (axum::Router, Arc<AppState<MockCore>>) {
        // Two local accounts: u0=L0 read-only, u1=L1 operation.
        let accounts = format!("L0:u0:{};L1:u1:{}", phc("pw0"), phc("pw1"));
        app_with(Arc::new(AuthSvc::for_test(&accounts))).await
    }

    /// Assemble a full-link app with custom AuthSvc (lock/rate-limit thresholds, audit file).
    async fn app_with(auth: Arc<AuthSvc>) -> (axum::Router, Arc<AppState<MockCore>>) {
        std::env::set_var("NSBC_SKIP_PUBLIC_IP_DETECT", "1");
        let db = crate::db::Db::from_dsn("sqlite::memory:").await;
        db.ensure_default_web_user("u0", "L0", &phc("pw0")).await;
        db.ensure_default_web_user("u1", "L1", &phc("pw1")).await;

        let canned = BTreeMap::from([
            ("show calls".to_string(), Ok("active=1 total=2 failed=0\n".into())),
            (
                "show channels".to_string(),
                Ok("call a_callid=c1 a_state=CONFIRMED b_callid=c1 b_state=CONFIRMED\n\
channels=1 truncated=0\n".into()),
            ),
            (
                "uuid_dump:c1".to_string(),
                Ok("call a_callid=c1 a_state=CONFIRMED b_callid=c1 b_state=CONFIRMED\n\
leg 0 state=CONFIRMED proto=udp reliable=0 cseq=9 routes=0\n\
leg 0 tags local=la remote=ra\n\
leg 0 media mode=UNAVAILABLE gate=UNAVAILABLE ssrc_in=UNAVAILABLE \
ssrc_out=UNAVAILABLE vq=UNAVAILABLE\n".into()),
            ),
            (
                "config.get:log.level".to_string(),
                Ok("config key=log.level layer=system secret=0\n6\n".into()),
            ),
            (
                "config.export".to_string(),
                Ok("config-export keys=2 redact=1\n\
                    log.level: 6\n\
                    db.dsn: ****\n"
                    .into()),
            ),
            // hangup: c1 succeeds; other ids not present → core 404 semantics
            ("hangup".to_string(), Ok("OK hungup c1\n".into())),
            (
                "hangup:gone".to_string(),
                Err(CoreError::NotFound("x".into())),
            ),
        ]);
        let core = MockCore {
            calls: Arc::new(std::sync::Mutex::new(Vec::new())),
            canned: Arc::new(std::sync::Mutex::new(canned)),
        };
        let st = Arc::new(AppState {
            core,
            auth,
            db,
            api_major: API_MAJOR,
            bind: SocketAddr::from(([127, 0, 0, 1], 0)),
            recording_root: std::path::PathBuf::from("/tmp/nsbc-test-recordings"),
            sounds_root: std::path::PathBuf::from("/tmp/nsbc-test-sounds"),
            require_loopback_auth: false,
            trust_proxy: false,
            calls_tx: tokio::sync::broadcast::channel(256).0,
            vad_tx:   tokio::sync::broadcast::channel(1024).0,
            ban_snapshot: crate::ban_snapshot::new_state(std::path::Path::new("/tmp/nsbc-test-ban-snapshot"))
                .expect("test ban snapshot dir"),
        });
        (app_router(st.clone()), st)
    }

    /// Send request: default carries version header; bearer/JSON body optional.
    /// Returns (status code, response body).
    async fn call(
        app: &axum::Router,
        method: Method,
        uri: &str,
        bearer: Option<&str>,
        json: Option<&str>,
        version_hdr: bool,
    ) -> (StatusCode, String) {
        let mut b = Request::builder().method(method).uri(uri);
        if version_hdr {
            b = b.header(&API_HDR, "1");
        }
        if let Some(t) = bearer {
            b = b.header(axum::http::header::AUTHORIZATION, format!("Bearer {t}"));
        }
        let body = match json {
            Some(j) => {
                b = b.header(axum::http::header::CONTENT_TYPE, "application/json");
                Body::from(j.to_string())
            }
            None => Body::empty(),
        };
        let resp = app.clone().oneshot(b.body(body).unwrap()).await.unwrap();
        let status = resp.status();
        let bytes = axum::body::to_bytes(resp.into_body(), 1 << 16).await.unwrap();
        (status, String::from_utf8(bytes.to_vec()).unwrap())
    }

    async fn login(
        app: &axum::Router,
        st: &AppState<MockCore>,
        user: &str,
        pw: &str,
    ) -> (StatusCode, Value) {
        let cid = "test-captcha-id";
        let ccode = "ABCD";
        st.auth.captcha.insert_for_test(cid, ccode);
        let (s, b) = call(
            app,
            Method::POST,
            "/api/v1/auth/login",
            None,
            Some(&format!(
                r#"{{"username":"{user}","password":"{pw}","captcha_id":"{cid}","captcha_code":"{ccode}"}}"#
            )),
            true,
        )
        .await;
        (s, serde_json::from_str(&b).unwrap_or(Value::Null))
    }

    fn tokens(v: &Value) -> (String, String) {
        (
            v["access_token"].as_str().unwrap().to_string(),
            v["refresh_token"].as_str().unwrap().to_string(),
        )
    }

    #[tokio::test]
    async fn login_jwt_session_rbac_and_core_proxy() {
        let (app, st) = app().await;

        // /health: no auth, no version header
        assert_eq!(call(&app, Method::GET, "/health", None, None, false).await.0, StatusCode::OK);

        // Login endpoint also subject to version governance: missing version header → 400
        assert_eq!(
            call(&app, Method::POST, "/api/v1/auth/login", None, Some("{}"), false)
                .await
                .0,
            StatusCode::BAD_REQUEST
        );
        // Wrong password → unified 401 (no leak whether user exists)
        let (s, _) = login(&app, &st, "u0", "wrong").await;
        assert_eq!(s, StatusCode::UNAUTHORIZED);
        st.auth.captcha.insert_for_test("ghost-cap", "WXYZ");
        let (s, b) = call(
            &app, Method::POST, "/api/v1/auth/login", None,
            Some(r#"{"username":"ghost","password":"pw0","captcha_id":"ghost-cap","captcha_code":"WXYZ"}"#), true).await;
        assert_eq!(s, StatusCode::UNAUTHORIZED);
        assert!(b.contains("INVALID_CREDENTIALS"), "body={b}");
        // Username outside whitelist → 400
        let (s, _) = call(
            &app, Method::POST, "/api/v1/auth/login", None,
            Some(r#"{"username":"bad name!","password":"x"}"#), true).await;
        assert_eq!(s, StatusCode::BAD_REQUEST);

        // L0 login success, get access/refresh
        let (s, v0) = login(&app, &st, "u0", "pw0").await;
        assert_eq!(s, StatusCode::OK);
        assert_eq!(v0["token_type"], "Bearer");
        assert_eq!(v0["expires_in"], 900);
        let (a0, _r0) = tokens(&v0);

        // No token / garbage token → 401
        assert_eq!(
            call(&app, Method::GET, "/api/v1/calls", None, None, true).await.0,
            StatusCode::UNAUTHORIZED
        );
        assert_eq!(
            call(&app, Method::GET, "/api/v1/calls", Some("garbage"), None, true).await.0,
            StatusCode::UNAUTHORIZED
        );
        // Version mismatch still fail-closed (version layer checked even with token)
        assert_eq!(
            call(&app, Method::GET, "/api/v1/calls", Some(&a0), None, false).await.0,
            StatusCode::BAD_REQUEST
        );
        // L0 read-only → 200 real core data; L0 hangup → 403
        assert_eq!(
            call(&app, Method::GET, "/api/v1/calls", Some(&a0), None, true).await.0,
            StatusCode::OK
        );
        // Call detail is also L0 read-only (rbac special-case for the last segment of Call-ID)
        assert_eq!(
            call(&app, Method::GET, "/api/v1/channels", Some(&a0), None, true).await.0,
            StatusCode::OK
        );
        assert_eq!(
            call(&app, Method::GET, "/api/v1/calls/c1", Some(&a0), None, true).await.0,
            StatusCode::OK
        );
        // Config effective-value query is also L0 read-only (rbac config/ single-segment special-case)
        assert_eq!(
            call(&app, Method::GET, "/api/v1/config/log.level", Some(&a0), None, true)
                .await
                .0,
            StatusCode::OK
        );
        // Full redacted export is also L0 read-only
        assert_eq!(
            call(&app, Method::GET, "/api/v1/config", Some(&a0), None, true)
                .await
                .0,
            StatusCode::OK
        );
        assert_eq!(
            call(&app, Method::POST, "/api/v1/calls/c1/hangup", Some(&a0), None, true).await.0,
            StatusCode::FORBIDDEN
        );

        // L1 login → hangup 200 / notfound 404
        let (s, v1) = login(&app, &st, "u1", "pw1").await;
        assert_eq!(s, StatusCode::OK);
        let (a1, _r1) = tokens(&v1);
        assert_eq!(
            call(&app, Method::POST, "/api/v1/calls/c1/hangup", Some(&a1), None, true).await.0,
            StatusCode::OK
        );
        assert_eq!(
            call(&app, Method::POST, "/api/v1/calls/gone/hangup", Some(&a1), None, true).await.0,
            StatusCode::NOT_FOUND
        );

        // Expired access → 401 TOKEN_EXPIRED
        let now = crate::auth::tokens::now_secs();
        let ((old_access, _), _) = st.auth.tokens.issue_pair("u1", 1, None, now - 10_000);
        let (s, b) =
            call(&app, Method::GET, "/api/v1/calls", Some(&old_access), None, true).await;
        assert_eq!(s, StatusCode::UNAUTHORIZED);
        assert!(b.contains("TOKEN_EXPIRED"), "body={b}");

        // Core unreachable (uncanned command "stats") → 502, not 500
        assert_eq!(
            call(&app, Method::GET, "/api/v1/metrics", Some(&a0), None, true).await.0,
            StatusCode::BAD_GATEWAY
        );
        // /api/v1/registrations reads DB directly → 200 when DB is initialized
        assert_eq!(
            call(&app, Method::GET, "/api/v1/registrations", Some(&a0), None, true).await.0,
            StatusCode::OK
        );
    }

    #[tokio::test]
    async fn refresh_rotation_replay_and_logout() {
        let (app, st) = app().await;

        let (_, v) = login(&app, &st, "u1", "pw1").await;
        let (a1, r1) = tokens(&v);
        // access token is usable directly
        assert_eq!(
            call(&app, Method::GET, "/api/v1/calls", Some(&a1), None, true).await.0,
            StatusCode::OK
        );

        // Refresh: successful rotation, returns new token pair
        let (s, body) = call(
            &app, Method::POST, "/api/v1/auth/refresh", None,
            Some(&format!(r#"{{"refresh_token":"{r1}"}}"#)), true).await;
        assert_eq!(s, StatusCode::OK, "body={body}");
        let v2: Value = serde_json::from_str(&body).unwrap();
        let (a2, r2) = tokens(&v2);
        assert_ne!(a1, a2);
        // Old refresh is single-use: present again → 401 TOKEN_REPLAY
        let (s, b) = call(
            &app, Method::POST, "/api/v1/auth/refresh", None,
            Some(&format!(r#"{{"refresh_token":"{r1}"}}"#)), true).await;
        assert_eq!(s, StatusCode::UNAUTHORIZED);
        assert!(b.contains("TOKEN_REPLAY"), "body={b}");
        // New access/refresh work
        assert_eq!(
            call(&app, Method::GET, "/api/v1/calls", Some(&a2), None, true).await.0,
            StatusCode::OK
        );

        // Logout: revoke current access (up to its exp) + optional refresh
        let (s, _) = call(
            &app, Method::POST, "/api/v1/auth/logout", Some(&a2),
            Some(&format!(r#"{{"refresh_token":"{r2}"}}"#)), true).await;
        assert_eq!(s, StatusCode::OK);
        // access becomes invalid immediately (don't have to wait 15min)
        assert_eq!(
            call(&app, Method::GET, "/api/v1/calls", Some(&a2), None, true).await.0,
            StatusCode::UNAUTHORIZED
        );
        // refresh already logged out → 401
        let (s, _) = call(
            &app, Method::POST, "/api/v1/auth/refresh", None,
            Some(&format!(r#"{{"refresh_token":"{r2}"}}"#)), true).await;
        assert_eq!(s, StatusCode::UNAUTHORIZED);

        // Logout is idempotent: logout with no token → 401 (protected endpoint);
        // empty body does not affect it
        let (s, _) = call(
            &app, Method::POST, "/api/v1/auth/logout", Some(&a2),
            Some("{}"), true).await;
        assert_eq!(s, StatusCode::UNAUTHORIZED);

        // Refresh used as access → type mix-up 401
        let (_, v3) = login(&app, &st, "u0", "pw0").await;
        let (_, r3) = tokens(&v3);
        assert_eq!(
            call(&app, Method::GET, "/api/v1/calls", Some(&r3), None, true).await.0,
            StatusCode::UNAUTHORIZED
        );
        // r3 not consumed, still refreshes normally
        let (s, _) = call(
            &app, Method::POST, "/api/v1/auth/refresh", None,
            Some(&format!(r#"{{"refresh_token":"{r3}"}}"#)), true).await;
        assert_eq!(s, StatusCode::OK);
    }

    #[tokio::test]
    async fn lockout_rate_limit_unknown_fields_and_audit() {
        use crate::auth::audit::AuditLog;
        use crate::auth::limiter::Limits;

        // Audit goes to a temp file, verify full-link events.
        let apath = std::env::temp_dir().join(format!(
            "nsbc_w3b_audit_{}_{}.jsonl",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH).unwrap().as_nanos()
        ));
        let audit = AuditLog::open(apath.to_str().unwrap()).unwrap();
        let accounts = format!("L0:u0:{};L1:u1:{}", phc("pw0"), phc("pw1"));
        // login bucket 6/min, lock threshold 3; pick values that hit both within a small sequence.
        let limits = Limits {
            lock_threshold: 3,
            rl_login: 6,
            ..Limits::default()
        };
        let (app, st) = app_with(Arc::new(AuthSvc::build(&accounts, limits, audit))).await;

        // 1) REQ-WEB-009: reject unknown fields → 422 (consumes one login quota)
        let (s, _) = call(
            &app, Method::POST, "/api/v1/auth/login", None,
            Some(r#"{"username":"u0","password":"pw0","bogus":1}"#), true).await;
        assert_eq!(s, StatusCode::UNPROCESSABLE_ENTITY);

        // 2) 3 consecutive wrong passwords: all 401; 3rd triggers lockout (still 401 on that attempt)
        for _ in 0..3 {
            let (s, b) = login(&app, &st, "u0", "wrong").await;
            assert_eq!(s, StatusCode::UNAUTHORIZED);
            assert_eq!(b["error"]["code"], "INVALID_CREDENTIALS");
        }
        // 3) Even correct password returns 423 after lockout (no argon2 verification performed)
        let (s, b) = login(&app, &st, "u0", "pw0").await;
        assert_eq!(s, StatusCode::LOCKED);
        assert_eq!(b["error"]["code"], "ACCOUNT_LOCKED");
        // 4) Lockout is per-username: u1 is unaffected (this is the 6th login request total,
        // exactly fills the quota)
        let (s, _) = login(&app, &st, "u1", "pw1").await;
        assert_eq!(s, StatusCode::OK);
        // 5) 7th login → 429 with Retry-After
        let req = Request::builder()
            .method(Method::POST)
            .uri("/api/v1/auth/login")
            .header(&API_HDR, "1")
            .header(axum::http::header::CONTENT_TYPE, "application/json")
            .body(Body::from(r#"{"username":"u0","password":"x"}"#))
            .unwrap();
        let resp = app.clone().oneshot(req).await.unwrap();
        assert_eq!(resp.status(), StatusCode::TOO_MANY_REQUESTS);
        assert!(resp.headers().get("retry-after").is_some());

        // Audit file: must contain at least login_failed / account_locked / login_locked /
        // login_success event types, with required fields present.
        let text = std::fs::read_to_string(&apath).unwrap();
        for ev in ["login_failed", "account_locked", "login_locked", "login_success"] {
            assert!(text.contains(&format!("\"event\":\"{ev}\"")), "missing {ev}: {text}");
        }
        assert!(text.contains("\"sub\":\"u1\""));
        std::fs::remove_file(&apath).unwrap();
    }
}
