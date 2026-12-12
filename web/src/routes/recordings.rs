//! Recording-related routes:
//!   GET /api/v1/recordings        — paginated list (protected by RBAC, L0 read-only)
//!   GET /recordings/*path         — file download (RBAC-protected; browser sends the
//!                                   JWT and plays the response as a Blob)
//!
//! File download route security:
//!   1) Root directory decided by config `recording.path` (default `/var/lib/nsbc/recordings`)
//!   2) `..` components are stripped from the URL `*path` to prevent directory traversal
//!   3) After canonicalization, the path must still be within the root directory or 403
//!   4) Non .wav / .g711a / .pcm extensions directly return 403 (only allow recording files)
//!   5) Error bodies never echo absolute paths (generic 404 / 500 only)
//!
//! Recording file naming: nsbcd recording_stop writes to cfg recording.path;
//! path format decided by `rec_path_template` (default {caller}-{callee}-{callid}.wav
//! or yyyymmdd/callid_mix_seq.wav); CDR metadata.rec_path stores exactly this relative path.
use tracing;

use std::path::{Path, PathBuf};
use std::pin::Pin;
use std::sync::Arc;
use std::task::{Context, Poll};

use axum::body::{Body, Bytes};
use tokio::io::{AsyncRead, AsyncSeekExt, ReadBuf};
use axum::extract::{Extension, Query, State};
use axum::http::{header, HeaderMap, StatusCode};
use axum::response::{IntoResponse, Response};
use axum::routing::get;
use axum::{Json, Router};
use serde::Deserialize;
use serde_json::{json, Value};

use crate::auth::Identity;
use crate::db::{self, RecordingQuery};
use crate::error::{ApiError, ApiResult};
use crate::{AppState, CoreApi};

// ============================================================
// RBAC-protected recording list
// ============================================================

pub fn router<C>() -> Router<Arc<AppState<C>>>
where
    C: CoreApi + Clone + 'static,
{
    Router::new()
        .route("/recordings", get(list_recordings::<C>))
}

#[derive(Deserialize)]
pub struct RecordingQueryParams {
    pub caller: Option<String>,
    pub callee: Option<String>,
    pub from: Option<String>,
    pub to: Option<String>,
    pub limit: Option<u32>,
    pub offset: Option<u32>,
}

/// GET /api/v1/recordings — paginated recording list (L0 read-only).
///
/// Query params (all optional):
///   `caller` / `callee`  — fuzzy match (LIKE %X%)
///   `from` / `to`        — start_time ISO string (>= and <=)
///   `limit`              — 1-500, default 50
///   `offset`             — default 0
///
/// ★ P1-32: 租户过滤强制生效（同 CDR）。
///
/// Response: `{ items: RecordingRow[], total: N }`; DB not configured → 503.
async fn list_recordings<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    /* ★ P1-32: 从 Identity 取 tenant_id */
    Extension(Identity(access)): Extension<Identity>,
    Query(p): Query<RecordingQueryParams>,
) -> ApiResult<Json<Value>> {
    let pool = st.db.pool().ok_or(ApiError::DbUnavailable)?;
    let backend = st.db.backend();

    let q = RecordingQuery {
        caller: p.caller,
        callee: p.callee,
        from:   p.from,
        to:     p.to,
        limit:  p.limit,
        offset: p.offset,
        /* ★ P1-32: JWT 的 tenant_id 必须匹配 */
        tenant_id: access.tenant_id,
    };

    let (rows, total) = db::query_recordings(pool, &q, backend)
        .await
        .map_err(|e| ApiError::Db(e.to_string()))?;

    Ok(Json(json!({
        "items": rows,
        "total": total,
    })))
}

// ============================================================
// File download (RBAC-protected)
// ============================================================

/// Recordings file download — **requires a valid Web JWT** (RBAC L0 read-only).
/// The browser fetches this with `Authorization: Bearer <jwt>` and plays the
/// response through a Blob object URL, so the token never appears in the URL.
pub fn protected_file_router<C>(state: Arc<AppState<C>>) -> Router
where
    C: CoreApi + Clone + 'static,
{
    Router::new()
        .route("/recordings/*path", get(download_recording::<C>))
        .layer(axum::middleware::from_fn_with_state(
            state.clone(),
            crate::middleware::rbac::require_auth::<C>,
        ))
        .with_state(state)
}

/// Allowed recording file extensions only (whitelist, prevent arbitrary file download).
/// mp3/opus/mp4 are produced by the ffmpeg post-convert pipeline (recording.format
/// or per-rule "record start format=mp4").
const ALLOWED_EXTS: &[&str] = &["wav", "g711a", "g711u", "pcm", "raw", "mp3", "opus", "mp4"];

async fn download_recording<C: CoreApi + Clone + 'static>(
    State(st): State<Arc<AppState<C>>>,
    headers: HeaderMap,
    axum::extract::Path(rel): axum::extract::Path<String>,
) -> Response {
    let root = st.recording_root.clone();

    // 0) Pre-check the root directory exists (fail early with a clear error, don't wait
    //    for a later canonicalize on a file that's not there)
    if !root.exists() || !root.is_dir() {
        tracing::warn!(path = %root.display(), "recording root missing");
        return (
            StatusCode::NOT_FOUND,
            [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
            "recording not found",
        )
            .into_response();
    }
    let root_canon = match root.canonicalize() {
        Ok(p) => p,
        Err(e) => {
            tracing::warn!(path = %root.display(), err = %e, "recording root resolve failed");
            return (
                StatusCode::INTERNAL_SERVER_ERROR,
                [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
                "recording not found",
            ).into_response();
        }
    };

    // 1) Whitelist extension check
    let p = Path::new(&rel);
    let ext_ok = p.extension()
        .and_then(|e| e.to_str())
        .map(|e| ALLOWED_EXTS.contains(&e.to_ascii_lowercase().as_str()))
        .unwrap_or(false);
    if !ext_ok {
        return (
            StatusCode::FORBIDDEN,
            [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
            "forbidden extension",
        ).into_response();
    }

    // 2) Directory-traversal defense: strip all ".." and "."
    let safe_rel: String = rel
        .split('/')
        .filter(|seg| !seg.is_empty() && *seg != ".." && *seg != ".")
        .collect::<Vec<_>>()
        .join("/");
    if safe_rel.is_empty() {
        return (
            StatusCode::BAD_REQUEST,
            [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
            "empty path",
        ).into_response();
    }

    // Insurance layer: older nsbcd versions wrote CDR rec_path with a base_dir prefix
    // (e.g. "../recordings/20261011/xxx.wav" → browser parses it as
    // recordings/20261011/xxx.wav). If safe_rel's first segment happens to match the
    // root's directory name, strip it.
    let safe_rel = {
        let bn = root_canon.file_name().and_then(|n| n.to_str().map(|s| s.to_string()));
        if let Some(bn) = bn {
            let mut parts = safe_rel.splitn(2, '/');
            if parts.next() == Some(bn.as_str()) {
                if let Some(rest) = parts.next() {
                    if !rest.is_empty() {
                        rest.to_string()
                    } else {
                        safe_rel
                    }
                } else {
                    safe_rel
                }
            } else {
                safe_rel
            }
        } else {
            safe_rel
        }
    };

    let full: PathBuf = root.join(&safe_rel);

    // 3) After canonicalization the path must still be within root
    tracing::info!(
        "recording req: rel='{}' safe_rel='{}' root='{}' full='{}' full_exists={}",
        rel, safe_rel, root.display(), full.display(), full.exists()
    );

    // Existence pre-check — canonicalize() fails on non-existent paths,
    // but we want a clear error with the safe_rel path (not full which may contain
    // internal symlinks).
    if !full.exists() {
        tracing::warn!(
            rel = %rel, safe_rel = %safe_rel, root = %root.display(),
            "recording download 404"
        );
        return (
            StatusCode::NOT_FOUND,
            [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
            "recording not found",
        ).into_response();
    }

    let canon = match full.canonicalize() {
        Ok(p) => p,
        Err(e) => {
            tracing::warn!(err = %e, path = %full.display(), "canonicalize failed");
            return (
                StatusCode::INTERNAL_SERVER_ERROR,
                [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
                "recording not found",
            ).into_response();
        }
    };
    if !canon.starts_with(&root_canon) {
        return (
            StatusCode::FORBIDDEN,
            [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
            "path traversal blocked",
        ).into_response();
    }

    // 4) Open file + Content-Type
    // P2-12：改为分块流式输出，避免大录音文件整件读入内存
    let mut file = match tokio::fs::File::open(&canon).await {
        Ok(f) => f,
        Err(e) => {
            tracing::warn!(err = %e, path = %canon.display(), "open recording failed");
            return (
                StatusCode::INTERNAL_SERVER_ERROR,
                [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
                "recording not found",
            ).into_response();
        }
    };
    let total = match file.metadata().await {
        Ok(m) => m.len(),
        Err(e) => {
            tracing::warn!(err = %e, path = %canon.display(), "stat recording failed");
            return (
                StatusCode::INTERNAL_SERVER_ERROR,
                [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
                "recording not found",
            ).into_response();
        }
    };

    let ctype = match canon.extension().and_then(|e| e.to_str()) {
        Some("wav")   => "audio/wav",
        Some("mp3")   => "audio/mpeg",
        Some("opus")  => "audio/ogg",
        Some("mp4")   => "video/mp4",  /* M1: mp4 可含 H.264 视频轨；音频-only 同样兼容 */
        Some("g711a") | Some("g711u") | Some("pcm") | Some("raw") => "application/octet-stream",
        _             => "application/octet-stream",
    };

    // 5) Range request support (simple implementation: only handles bytes=start- format)
    if let Some(range) = headers.get(header::RANGE) {
        if let Ok(s) = range.to_str() {
            if let Some(start_str) = s.strip_prefix("bytes=").and_then(|v| v.split('-').next()) {
                if let Ok(start) = start_str.parse::<u64>() {
                    if start < total {
                        if let Err(e) = file.seek(std::io::SeekFrom::Start(start)).await {
                            tracing::warn!(err = %e, path = %canon.display(), "seek recording failed");
                            return (
                                StatusCode::INTERNAL_SERVER_ERROR,
                                [(header::CONTENT_TYPE, "text/plain; charset=utf-8")],
                                "recording not found",
                            ).into_response();
                        }
                        let end = total - 1;
                        let resp = (
                            StatusCode::PARTIAL_CONTENT,
                            [
                                (header::CONTENT_TYPE, ctype.to_string()),
                                (header::CONTENT_LENGTH, (total - start).to_string()),
                                (header::ACCEPT_RANGES, "bytes".to_string()),
                                (header::CONTENT_RANGE,
                                 format!("bytes {start}-{end}/{total}")),
                            ],
                            Body::from_stream(FileChunks::new(file)),
                        ).into_response();
                        return resp;
                    }
                }
            }
        }
    }

    (
        StatusCode::OK,
        [
            (header::CONTENT_TYPE, ctype.to_string()),
            (header::CONTENT_LENGTH, total.to_string()),
            (header::ACCEPT_RANGES, "bytes".to_string()),
            (header::CACHE_CONTROL, "no-cache".to_string()),
        ],
        Body::from_stream(FileChunks::new(file)),
    ).into_response()
}

/// 录音下载分块流：按 64KiB 读取，避免整文件驻留内存
struct FileChunks {
    file: tokio::fs::File,
    buf: Vec<u8>,
}

impl FileChunks {
    fn new(file: tokio::fs::File) -> Self {
        Self { file, buf: vec![0u8; 64 * 1024] }
    }
}

impl tokio_stream::Stream for FileChunks {
    type Item = std::io::Result<Bytes>;

    fn poll_next(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Option<Self::Item>> {
        let this = &mut *self;
        let mut rb = ReadBuf::new(&mut this.buf);
        match Pin::new(&mut this.file).poll_read(cx, &mut rb) {
            Poll::Pending => Poll::Pending,
            Poll::Ready(Err(e)) => Poll::Ready(Some(Err(e))),
            Poll::Ready(Ok(())) => {
                let n = rb.filled().len();
                if n == 0 {
                    Poll::Ready(None)
                } else {
                    Poll::Ready(Some(Ok(Bytes::copy_from_slice(&this.buf[..n]))))
                }
            }
        }
    }
}
