//! 首次启动 Web 初始化向导（数据库选择 + 安全材料自动生成）。
//!
//! 触发条件：启动时既没有 `NSBC_DB_DSN`，也没有 `db.dsn`。
//! 该模块只挂载静态页面 + 两个公开端点，不构建 AuthSvc / AppState：
//!   GET  /setup/status  → 前端据此切换到初始化页面
//!   POST /setup         → 建库 + 建表 + 生成 JWT 密钥/管理员密码 + 写回主配置
//! 成功后把 `db.dsn` / `auth.jwt_secret` 写回 `conf/nsbc.yaml`（0600），
//! 并 re-exec 自身进程：新进程读到配置即进入正常业务流程，不产生第二份配置文件。
//!
//! 安全说明：
//! - 只在“完全未配置数据库”的首次启动窗口内可用，配置成功后该路由不再挂载；
//! - 仅允许一次成功写入（成功/失败都记录日志，失败可重试）；
//! - 日志里的 DSN 一律脱敏，管理员密码只在 HTTP 响应中返回一次
//!   （同时写入数据库的是 argon2id PHC，不落明文）。

use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;

use axum::extract::{ConnectInfo, Request, State};
use axum::middleware::Next;
use axum::response::{IntoResponse, Response};
use axum::routing::{get, post};
use axum::{Json, Router};
use serde::Deserialize;
use serde_json::{json, Value};
use tower_http::limit::RequestBodyLimitLayer;

use crate::auth::accounts::hash_password_argon2id;
use crate::db;
use crate::error::{ApiError, ApiResult};

/// 支持的数据库后端。
const BACKENDS: [&str; 3] = ["sqlite", "postgres", "mysql"];

/// 初始化上下文：主配置 YAML 路径 + 默认 SQLite 文件路径。
#[derive(Clone)]
pub struct SetupCtx {
    pub config_file: PathBuf,
    pub sqlite_path: PathBuf,
}

/// 单飞：避免并发请求重复建库/重复写文件。
static BUSY: AtomicBool = AtomicBool::new(false);

/// ★ 初始化来源策略：服务器端应用没有图形界面，初始化必须能从运维机器（内网 /
/// 跨网段 / NAT 出口 / 反向代理）打开，因此**默认不限制来源地址**。
///
/// 安全边界靠“窗口期”而不是来源 IP：setup 路由只在“数据库未配置”的首次启动期间
/// 挂载，初始化成功后不再存在。确实需要收紧时设 `NSBC_SETUP_LOOPBACK_ONLY=1`，
/// 恢复为仅 127.0.0.1 / ::1（此时请用 SSH 端口转发在运维机上打开）。
fn setup_loopback_only() -> bool {
    matches!(
        std::env::var("NSBC_SETUP_LOOPBACK_ONLY").as_deref(),
        Ok("1") | Ok("true")
    )
}

async fn require_local_source(req: Request, next: Next) -> Response {
    let peer = req
        .extensions()
        .get::<ConnectInfo<std::net::SocketAddr>>()
        .copied();
    // 只有显式收紧时才检查来源；默认放行（服务端没有本机浏览器）
    let allowed = if setup_loopback_only() {
        match peer {
            // to_canonical 兼容双栈监听下 IPv4-mapped IPv6（::ffff:127.0.0.1）
            Some(addr) => addr.ip().to_canonical().is_loopback(),
            None => false,
        }
    } else {
        true
    };
    if !allowed {
        tracing::warn!(
            ?peer,
            "setup: blocked access (NSBC_SETUP_LOOPBACK_ONLY=1 restricts the wizard to localhost)"
        );
        return (
            axum::http::StatusCode::FORBIDDEN,
            "setup wizard is restricted to localhost by NSBC_SETUP_LOOPBACK_ONLY=1; \
             remove that env var (or use an SSH tunnel) to initialize from a remote machine",
        )
            .into_response();
    }
    next.run(req).await
}

pub fn router(ctx: Arc<SetupCtx>) -> Router {
    if !setup_loopback_only() {
        tracing::warn!(
            "setup wizard is reachable from the network (a server has no local GUI); \
             anyone who can reach this port during this one-time initialization window can \
             configure the database. Set NSBC_SETUP_LOOPBACK_ONLY=1 to restrict to localhost."
        );
    }
    let app = Router::new()
        // ★ 初始化模式必须有“自带页面”：不依赖 static/ui2 构建产物。
        //   旧版前端产物（没有 setup 路由/仍有无限加载验证码的旧 Login）会把人带到
        //   /ui2/login 并卡死；根路径直接 302 到服务端内置的 GET /setup，永远有选择余地。
        .route("/", get(root_to_setup))
        .route("/setup", get(setup_page).post(create))
        .route("/setup/status", get(status))
        .layer(RequestBodyLimitLayer::new(64 * 1024))
        .layer(axum::middleware::from_fn(require_local_source))
        .with_state(ctx)
        .merge(crate::static_files::router());
    crate::harden(app)
}

/// 初始化模式下根路径直接进内置向导（SPA 的 /ui2/setup 仍然可用，二者不冲突）。
async fn root_to_setup() -> axum::response::Redirect {
    axum::response::Redirect::temporary("/setup")
}

/// 内置初始化页（零构建依赖）：提交 POST /setup，成功后轮询 /setup/status 等重启。
async fn setup_page() -> axum::response::Html<&'static str> {
    axum::response::Html(SETUP_HTML)
}

async fn status(State(ctx): State<Arc<SetupCtx>>) -> Json<Value> {
    Json(json!({
        "required": true,
        "sqlite_path": ctx.sqlite_path.to_string_lossy(),
        "version": env!("CARGO_PKG_VERSION"),
    }))
}

/// 服务端内置的初始化页：纯 HTML + 原生 JS，不依赖 web/ui2 编译产物。
const SETUP_HTML: &str = r#"<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>NSBC — 系统初始化 / System initialization</title>
<style>
  *{box-sizing:border-box}
  body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;
       font-family:system-ui,-apple-system,"Segoe UI",sans-serif;
       background:linear-gradient(135deg,#0f0f10,#1a1433 55%,#2d1b5e);color:#0f172a;padding:24px}
  .card{width:100%;max-width:520px;background:#fff;border-radius:16px;padding:28px 30px;
        box-shadow:0 18px 48px rgba(0,0,0,.35)}
  h1{margin:0 0 4px;font-size:20px}
  .sub{margin:0 0 18px;font-size:12px;color:#64748b;line-height:1.6}
  .row{display:flex;align-items:center;gap:10px;margin:10px 0}
  label{width:96px;flex:0 0 96px;text-align:right;font-size:13px;color:#334155}
  input,select{flex:1;min-width:0;padding:8px 10px;border:1px solid #cbd5e1;border-radius:8px;
               font-size:14px;background:#fff;color:#0f172a}
  input:focus,select:focus{outline:2px solid #6366f1;outline-offset:1px;border-color:#6366f1}
  .hint{margin:2px 0 10px 106px;font-size:11px;color:#94a3b8;word-break:break-all}
  button{width:100%;margin-top:16px;padding:11px;border:0;border-radius:10px;cursor:pointer;
         font-size:15px;font-weight:600;color:#fff;background:#4f46e5}
  button:disabled{opacity:.6;cursor:default}
  .msg{margin-top:14px;padding:10px 12px;border-radius:8px;font-size:13px;line-height:1.6;display:none}
  .err{background:#fef2f2;border:1px solid #fecaca;color:#b91c1c}
  .ok{background:#ecfdf5;border:1px solid #a7f3d0;color:#047857}
  .cred{margin-top:10px;padding:12px;background:#f8fafc;border:1px solid #e2e8f0;border-radius:8px;
        font-family:ui-monospace,Consolas,monospace;font-size:13px;line-height:1.8}
  .foot{margin-top:16px;font-size:11px;color:#94a3b8;line-height:1.6}
</style>
</head>
<body>
<div class="card">
  <h1>系统初始化 / System initialization</h1>
  <p class="sub" id="sub">安全令牌自动生成；新库初始管理员 admin / Admin123（可用 NSBC_DEFAULT_ADMIN_PW 覆盖），已有库沿用原口令。只需选择数据库位置。</p>

  <div id="form">
    <div class="row">
      <label for="backend">数据库</label>
      <select id="backend">
        <option value="sqlite">SQLite（单机，推荐）</option>
        <option value="postgres">PostgreSQL</option>
        <option value="mysql">MySQL</option>
      </select>
    </div>
    <p class="hint" id="sqliteHint"></p>
    <div id="remote" style="display:none">
      <div class="row"><label for="host">主机</label><input id="host" placeholder="127.0.0.1"></div>
      <div class="row"><label for="port">端口</label><input id="port" type="number" placeholder="5432"></div>
      <div class="row"><label for="database">数据库名</label><input id="database" placeholder="nsbc"></div>
      <div class="row"><label for="user">用户名</label><input id="user" placeholder="nsbc"></div>
      <div class="row"><label for="password">密码</label><input id="password" type="password" placeholder="••••••••"></div>
    </div>
    <button id="submit">初始化并重启 / Initialize and restart</button>
  </div>

  <div id="msg" class="msg"></div>
  <div id="done" style="display:none">
    <div class="cred" id="cred"></div>
    <p class="foot" id="restartHint">服务正在重启，页面会自动刷新…</p>
  </div>

  <p class="foot">本页由 nsbc-web 服务端直接输出，不依赖 Web 控制台构建产物。</p>
</div>

<script>
(function () {
  var $ = function (id) { return document.getElementById(id); };
  var backend = $('backend'), remote = $('remote'), hint = $('sqliteHint');
  var msg = $('msg'), done = $('done'), form = $('form'), btn = $('submit');

  function showMsg(text, ok) {
    msg.style.display = 'block';
    msg.className = 'msg ' + (ok ? 'ok' : 'err');
    msg.textContent = text;
  }
  function sync() {
    var b = backend.value;
    remote.style.display = b === 'sqlite' ? 'none' : 'block';
    $('port').placeholder = b === 'mysql' ? '3306' : '5432';
    hint.textContent = b === 'sqlite' ? ('将自动创建：' + (hint.dataset.path || '默认路径')) : '';
  }
  backend.addEventListener('change', sync);

  fetch('/setup/status', { cache: 'no-store' })
    .then(function (r) { return r.json(); })
    .then(function (d) {
      if (d && d.sqlite_path) { hint.dataset.path = d.sqlite_path; }
      sync();
    })
    .catch(function () { sync(); });

  btn.addEventListener('click', function () {
    btn.disabled = true;
    msg.style.display = 'none';
    var b = backend.value;
    var body = {
      backend: b,
      host: $('host').value || '',
      port: parseInt($('port').value, 10) || 0,
      user: $('user').value || '',
      password: $('password').value || '',
      database: $('database').value || ''
    };
    fetch('/setup', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body)
    }).then(function (r) {
      return r.text().then(function (t) {
        var d = null;
        try { d = t ? JSON.parse(t) : null; } catch (e) { d = null; }
        if (!r.ok) {
          var m = (d && d.error && d.error.message) || t || ('HTTP ' + r.status);
          throw new Error(m);
        }
        return d;
      });
    }).then(function (d) {
      form.style.display = 'none';
      done.style.display = 'block';
      $('cred').innerHTML = 'user: <b>' + ((d && d.admin_user) || 'admin') + '</b><br>pass: <b>'
        + ((d && d.admin_password) || '沿用已有口令') + '</b>';
      if (d && d.restart) { poll(); } else {
        $('restartHint').textContent = '配置已保存，请手动重启 nsbc-web 后访问首页。';
      }
    }).catch(function (e) {
      btn.disabled = false;
      showMsg(e.message || String(e), false);
    });
  });

  function poll() {
    var n = 0;
    var t = setInterval(function () {
      n++;
      fetch('/setup/status', { cache: 'no-store' })
        .then(function (r) { return r.json(); })
        .then(function (d) {
          if (d && d.required === false) { clearInterval(t); location.href = '/'; }
        })
        .catch(function () { /* 重启窗口内连接被拒，继续等 */ });
      if (n > 90) {
        clearInterval(t);
        $('restartHint').textContent = '自动重启未完成，请手动重启 nsbc-web 后访问首页。';
      }
    }, 1000);
  }
})();
</script>
</body>
</html>"#;


#[derive(Debug, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SetupReq {
    pub backend: String,
    #[serde(default)]
    pub host: String,
    #[serde(default)]
    pub port: u16,
    #[serde(default)]
    pub user: String,
    #[serde(default)]
    pub password: String,
    #[serde(default)]
    pub database: String,
}

async fn create(
    State(ctx): State<Arc<SetupCtx>>,
    Json(req): Json<SetupReq>,
) -> ApiResult<Json<Value>> {
    if BUSY.swap(true, Ordering::SeqCst) {
        return Err(ApiError::Conflict("setup already in progress".into()));
    }
    let result = do_create(&ctx, req).await;
    if result.is_err() {
        // 失败允许修正参数后重试
        BUSY.store(false, Ordering::SeqCst);
    }
    result
}

async fn do_create(ctx: &SetupCtx, req: SetupReq) -> ApiResult<Json<Value>> {
    let backend = req.backend.trim().to_ascii_lowercase();
    if !BACKENDS.contains(&backend.as_str()) {
        return Err(ApiError::BadRequest(
            "backend must be sqlite / postgres / mysql".into(),
        ));
    }

    let dsn = build_dsn(&backend, &req, &ctx.sqlite_path)?;

    // NSBC_DB_DSN 环境变量优先级高于配置文件写回：若它与向导选择不一致，重启后仍会走旧 DSN，
    // 用户的选择被静默忽略（表现为“初始化完又回到 setup”）。宁可显式报错，也不能假成功。
    if let Ok(env_dsn) = std::env::var("NSBC_DB_DSN") {
        let env_dsn = env_dsn.trim();
        if !env_dsn.is_empty() && !same_db_target(env_dsn, &dsn) {
            return Err(ApiError::BadRequest(format!(
                "环境变量 NSBC_DB_DSN 已设置为 {}，其优先级高于配置写回，向导选择不会生效。\
                 请先移除该环境变量（或改成与所选数据库一致）后重启再初始化。",
                mask_dsn(env_dsn)
            )));
        }
    }
    tracing::info!(backend = %backend, dsn = %mask_dsn(&dsn),
                   "setup: testing database connection");

    let db = db::Db::from_dsn(&dsn).await;
    if !db.is_available() {
        return Err(ApiError::BadRequest(format!(
            "无法连接 {backend} 数据库，请检查地址、端口、账号密码与服务状态"
        )));
    }

    // 安全材料全部自动生成，不要求用户填写：
    // JWT 签名密钥 = 32 字节随机数（64 位 hex，写回 nsbc.yaml，重启后旧令牌继续有效）
    let jwt_secret = random_hex(32)?;
    // 初始管理员口令：默认固定为 Admin123（开源项目开箱即用约定），
    // 可用 NSBC_DEFAULT_ADMIN_PW 覆盖；首次登录后应尽快修改。
    let admin_pw = std::env::var("NSBC_DEFAULT_ADMIN_PW")
        .ok()
        .filter(|v| !v.is_empty())
        .unwrap_or_else(|| "Admin123".to_string());

    // 已有管理员且 password_phc 非空 → 不覆盖，提示沿用原密码（数据库是唯一权威）。
    // 仅当库里还没有可用 admin（行不存在 / PHC 为空）时才用默认口令建号。
    let existing = db
        .get_web_user("admin")
        .await
        .map_err(|e| ApiError::Db(format!("query web_users failed: {e}")))?;
    let generated = match existing {
        Some(u) if !u.password_phc.is_empty() => false,
        _ => {
            let phc = hash_password_argon2id(&admin_pw)
                .map_err(|e| ApiError::Db(format!("hash admin password failed: {e}")))?;
            db.ensure_default_web_user("admin", "L2", &phc).await;
            match db.get_web_user("admin").await {
                Ok(Some(u)) if !u.password_phc.is_empty() => true,
                _ => return Err(ApiError::Db("写入初始管理员账号失败".into())),
            }
        }
    };

    crate::config::write_config_file(&ctx.config_file, &dsn, &jwt_secret)
        .map_err(|e| ApiError::Db(format!("写回配置文件失败: {e}")))?;
    tracing::warn!(path = %ctx.config_file.display(), backend = %backend,
                   "setup completed; restarting nsbc-web to enter normal mode");

    #[cfg(unix)]
    {
        schedule_reexec();
    }
    #[cfg(not(unix))]
    {
        tracing::warn!("automatic restart is only supported on unix; restart nsbc-web manually");
    }

    // 只有本次真的建号（或重置）时才回显口令；库中已有口令则提示沿用
    let admin_password: Option<String> = if generated { Some(admin_pw) } else { None };
    Ok(Json(json!({
        "ok": true,
        "backend": backend,
        "admin_user": "admin",
        "admin_password": admin_password,
        "restart": cfg!(unix),
    })))
}

/// 构造 DSN：SQLite 用默认数据目录，其它后端用表单字段。
fn build_dsn(backend: &str, req: &SetupReq, sqlite_path: &Path) -> ApiResult<String> {
    match backend {
        "sqlite" => {
            if let Some(parent) = sqlite_path.parent() {
                std::fs::create_dir_all(parent).map_err(|e| {
                    ApiError::BadRequest(format!("创建数据目录失败: {e}"))
                })?;
            }
            let abs = sqlite_path.to_string_lossy();
            // Unix: sqlite:// + /abs/path → sqlite:///abs/path（三斜杠）
            // Windows: sqlite://D:\path（与 config.rs 的相对路径解析结果保持一致）
            Ok(format!("sqlite://{}", abs))
        }
        "postgres" | "mysql" => {
            let (def_port, scheme) = if backend == "postgres" {
                (5432u16, "postgres")
            } else {
                (3306u16, "mysql")
            };
            let host = if req.host.trim().is_empty() { "127.0.0.1" } else { req.host.trim() };
            if !host_ok(host) {
                return Err(ApiError::BadRequest("host 非法".into()));
            }
            let port = if req.port == 0 { def_port } else { req.port };
            let user = if req.user.trim().is_empty() { "nsbc" } else { req.user.trim() };
            let database = if req.database.trim().is_empty() { "nsbc" } else { req.database.trim() };
            if !ident_ok(database) {
                return Err(ApiError::BadRequest("database 名称非法".into()));
            }
            Ok(format!(
                "{}://{}:{}@{}:{}/{}",
                scheme,
                pct(user),
                pct(&req.password),
                host,
                port,
                database
            ))
        }
        _ => Err(ApiError::BadRequest("unsupported backend".into())),
    }
}

/// 判断两个 DSN 是否指向同一个数据库目标（SQLite 比对归一化后的文件路径）。
fn same_db_target(a: &str, b: &str) -> bool {
    if a == b {
        return true;
    }
    match (crate::config::sqlite_dsn_path(a), crate::config::sqlite_dsn_path(b)) {
        (Some(pa), Some(pb)) => normalize_path(&pa) == normalize_path(&pb),
        _ => false,
    }
}

/// 相对路径按进程 CWD 转绝对路径；能 canonicalize 就用真实路径（消解 `..`）。
fn normalize_path(p: &Path) -> PathBuf {
    let abs = if p.is_absolute() {
        p.to_path_buf()
    } else {
        std::env::current_dir()
            .map(|d| d.join(p))
            .unwrap_or_else(|_| p.to_path_buf())
    };
    std::fs::canonicalize(&abs).unwrap_or(abs)
}

fn host_ok(h: &str) -> bool {
    !h.is_empty()
        && h.len() <= 253
        && h.bytes().all(|b| {
            b.is_ascii_alphanumeric() || matches!(b, b'.' | b'-' | b':' | b'[' | b']')
        })
}

fn ident_ok(s: &str) -> bool {
    !s.is_empty()
        && s.len() <= 64
        && s.bytes().all(|b| b.is_ascii_alphanumeric() || matches!(b, b'_' | b'-' | b'.'))
}

/// URL userinfo 百分号编码（只保留 RFC 3986 unreserved）。
fn pct(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for b in s.bytes() {
        if b.is_ascii_alphanumeric() || matches!(b, b'-' | b'.' | b'_' | b'~') {
            out.push(b as char);
        } else {
            out.push('%');
            out.push_str(&format!("{b:02X}"));
        }
    }
    out
}

fn random_hex(n: usize) -> ApiResult<String> {
    let mut buf = vec![0u8; n];
    getrandom::getrandom(&mut buf).map_err(|e| ApiError::Db(format!("rng failure: {e}")))?;
    let mut out = String::with_capacity(n * 2);
    for b in buf {
        out.push_str(&format!("{b:02x}"));
    }
    Ok(out)
}

/// 日志脱敏：postgres://user:pass@host → postgres://user:****@host
fn mask_dsn(dsn: &str) -> String {
    if let Some(i) = dsn.find("://") {
        let rest = &dsn[i + 3..];
        if let Some(at) = rest.find('@') {
            let user = rest[..at].split(':').next().unwrap_or("");
            return format!("{}://{}:****@{}", &dsn[..i], user, &rest[at + 1..]);
        }
    }
    dsn.to_string()
}

/// 响应发出后 re-exec 自身：配置已写回 YAML，新进程直接进入正常模式。
/// Unix 下 exec 会保留 PID/环境/参数，CLOEXEC 让旧监听套接字自动关闭。
#[cfg(unix)]
fn schedule_reexec() {
    tokio::spawn(async {
        tokio::time::sleep(std::time::Duration::from_millis(800)).await;
        use std::os::unix::process::CommandExt;
        let exe = match std::env::current_exe() {
            Ok(p) => p,
            Err(e) => {
                tracing::error!("re-exec skipped: current_exe failed: {e}");
                return;
            }
        };
        let args: Vec<String> = std::env::args().skip(1).collect();
        tracing::warn!(exe = %exe.display(), ?args, "re-executing nsbc-web");
        let err = std::process::Command::new(exe).args(args).exec();
        tracing::error!("re-exec failed: {err}; restart nsbc-web manually");
    });
}
