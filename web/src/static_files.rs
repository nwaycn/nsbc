//! Static assets read from disk at runtime (replaces compile-time rust-embed embedding).
//!
//! [Temporary solution] User requested to temporarily remove compile-time embed, switch to runtime disk reading from `static/`
//! directory. During development, HTML/JS changes take effect by refreshing the browser without recompile.
//! When embed is needed again later, revert this file to the rust-embed version (git history preserved).
//!
//! At deploy time, place a `static/` subdirectory next to the nsbc-web binary.

use axum::body::Body;
use axum::http::{header, StatusCode, Uri};
use axum::response::{IntoResponse, Response};
use axum::routing::get;
use axum::Router;
use std::path::{Path, PathBuf};

/// Static files root directory (relative to nsbc-web process working directory).
const STATIC_DIR: &str = "static";

/// Static file route (fallback handler).
/// Must be placed after nested routes, otherwise it would swallow /api/v1.
///
/// Note: no SPA fallback (Vue Router history mode needs extra handling).
/// Currently only serves standalone pages like webrtc.html, does not affect REST API.
pub fn router() -> Router {
    Router::new().fallback(get(static_handler))
}

async fn static_handler(uri: Uri) -> Response {
    let path = uri.path().trim_start_matches('/');
    if path.is_empty() {
        return serve("index.html").await;
    }
    // Prevent directory traversal: strip all ../
    let clean = path.replace("..", "");
    // 访问 /ui2 时补全尾斜杠，确保 Vite base="/ui2/" 资源路径解析正确
    if clean == "ui2" {
        return (
            StatusCode::TEMPORARY_REDIRECT,
            [(header::LOCATION, "/ui2/")],
        )
            .into_response();
    }
    // ui2 是 Vue Router history 模式的 SPA：/ui2/<route> 这类深链在磁盘上没有
    // 对应文件，直接 404 会让「收藏 / 直接贴地址」都用不了 ⇒ 回落到 ui2/index.html，
    // 由前端路由接管。带扩展名的路径（assets/*、*.js）照常按真实文件返回，
    // 缺文件时 404 比回落成 HTML 更明确。
    if let Some(sub) = clean.strip_prefix("ui2/") {
        if sub.is_empty() || !sub.contains('.') {
            return serve("ui2/index.html").await;
        }
    }
    serve(&clean).await
}

/// 当 web/static/ui2/index.html 尚未构建时返回友好的自解释提示页，
/// 避免不熟悉构建式前端的开发者遇到冷冰冰的纯文本 404。
fn ui2_not_built_response() -> Response {
    const HTML: &str = r#"<!doctype html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>NSBC UI2 尚未构建</title>
<style>
  body{font-family:system-ui,-apple-system,sans-serif;background:#f8fafc;color:#0f172a;margin:0;padding:48px 20px;line-height:1.6}
  .card{max-width:640px;margin:0 auto;background:#fff;border:1px solid #e2e8f0;border-radius:12px;padding:28px 32px;box-shadow:0 4px 16px rgba(15,23,42,.06)}
  h1{margin:0 0 8px;font-size:20px}
  p{margin:8px 0;color:#334155}
  pre{background:#0f172a;color:#e2e8f0;padding:12px 16px;border-radius:8px;overflow:auto;font-size:13px}
  .btn{display:inline-block;margin-top:12px;padding:8px 16px;border-radius:8px;background:#2563eb;color:#fff;text-decoration:none;font-weight:500}
  .muted{font-size:13px;color:#64748b;margin-top:16px}
</style>
</head>
<body>
  <div class="card">
    <h1>新版控制台（UI2）尚未构建 / UI2 Not Built Yet</h1>
    <p>UI2 是构建式前端（源码在 <code>web/ui2/</code>，编译产物 <code>web/static/ui2/</code> 不入 Git 仓库）。</p>
    <p>请在仓库根目录执行以下命令完成编译（<strong>无需安装 Node，有 Docker 也会自动编好</strong>）：</p>
    <pre>make build-webui</pre>
    <p>如果使用 <code>make dev-docker</code>、<code>.deb</code>、<code>.rpm</code> 或离线 Tarball，UI2 已自动内置，无需手动编译。</p>
    <a class="btn" href="/">先访问旧版控制台 / Open Legacy UI</a>
    <p class="muted">详细说明见仓库 <code>web/ui2/README.md</code></p>
  </div>
</body>
</html>"#;
    (
        StatusCode::NOT_FOUND,
        [
            (header::CONTENT_TYPE, "text/html; charset=utf-8"),
            (header::CACHE_CONTROL, "no-store"),
        ],
        HTML,
    )
        .into_response()
}

async fn serve(rel: &str) -> Response {
    let dir = Path::new(STATIC_DIR);
    let full: PathBuf = dir.join(rel);

    // Only allow paths inside static/ directory
    let canonical = match full.canonicalize() {
        Ok(p) => p,
        Err(_) => {
            if rel == "ui2/index.html" {
                return ui2_not_built_response();
            }
            return (StatusCode::NOT_FOUND, "not found").into_response();
        }
    };
    let dir_canonical = match dir.canonicalize() {
        Ok(p) => p,
        Err(_) => return (StatusCode::NOT_FOUND, "static dir missing").into_response(),
    };
    if !canonical.starts_with(&dir_canonical) {
        return (StatusCode::FORBIDDEN, "forbidden").into_response();
    }

    match tokio::fs::read(&canonical).await {
        Ok(data) => {
            let ctype = content_type(&canonical);
            // Cache-Control 策略：
            // - HTML (index.html 等): no-store，绝不缓存，每次都去服务器拿最新
            // - 带 ?v= 的 JS/CSS: public, max-age=31536000, immutable（版本号变了就新 URL）
            // - vendor/* 不带版本号: public, max-age=3600（最多缓存 1 小时）
            let is_html = canonical.extension().and_then(|e| e.to_str()) == Some("html");
            let is_vendor = rel.starts_with("vendor/");
            let cache_control = if is_html {
                "no-store"
            } else if is_vendor {
                "public, max-age=3600"
            } else {
                // 带 ?v= 的业务 JS/CSS
                "public, max-age=31536000, immutable"
            };
            (
                StatusCode::OK,
                [
                    (header::CONTENT_TYPE, ctype),
                    (header::CACHE_CONTROL, cache_control),
                ],
                Body::from(data),
            )
                .into_response()
        }
        Err(_) => (StatusCode::NOT_FOUND, "not found").into_response(),
    }
}

fn content_type(p: &Path) -> &'static str {
    match p.extension().and_then(|e| e.to_str()) {
        Some("html") => "text/html; charset=utf-8",
        Some("js")   => "application/javascript; charset=utf-8",
        Some("css")  => "text/css; charset=utf-8",
        Some("json") => "application/json; charset=utf-8",
        Some("svg")  => "image/svg+xml",
        Some("png")  => "image/png",
        Some("ico")  => "image/x-icon",
        Some("woff") => "font/woff",
        Some("woff2")=> "font/woff2",
        Some("ttf")  => "font/ttf",
        _            => "application/octet-stream",
    }
}
