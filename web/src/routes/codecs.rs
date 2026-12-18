//! Codec registry REST (W-06 / Phase 3 mod_av aligned).
//!
//! Single endpoint: `GET /codecs`
//!   → JSON array [{ "name": "PCMA", "pt": "8", "sample_rate": 8000,
//!                  "channels": 1, "ptime_ms": 20, "decode": true, "encode": true,
//!                  "source": "built-in", "media_type": "audio"}, ...]
//!   pt 为 "dyn" 表示动态 PT（对应 core 侧 dyn）。
//!
//! Data source: core-side UDS `show codecs` command (codec_registry is
//! self-registered at init time by mod_codecs (G711/G729), mod_av
//! (G722/Opus/H264/VP8/VP9), or future iLBC/AMR modules).
//!
//! Typical use:
//!   - Front-end extension editor codec dropdown (grouped by media_type audio/video)
//!   - Front-end transcode page codec selection
//!   - Ops dashboard showing the current codec list

use std::sync::Arc;

use axum::{
    extract::State,
    http::StatusCode,
    response::IntoResponse,
    routing::get,
    Json, Router,
};
use serde::Serialize;
use serde_json::json;
use tower::ServiceBuilder;
use tower_http::trace::TraceLayer;

use crate::coreclient::{CodecInfo, CoreApi};
use crate::error::ApiError;
use crate::AppState;

pub fn router<C>() -> Router<Arc<AppState<C>>>
where
    C: CoreApi + Clone + 'static,
{
    Router::new()
        .route("/codecs", get(list::<C>))
        .layer(ServiceBuilder::new().layer(TraceLayer::new_for_http()))
}

/// Route-layer Codec entry (pass-through from coreclient::CodecInfo, no extra processing).
#[derive(Debug, Serialize)]
pub struct CodecEntry {
    pub name: String,
    /// 静态 PT 的十进制字符串，动态 PT 为 "dyn"
    pub pt: String,
    pub sample_rate: u32,
    pub channels: u32,
    pub ptime_ms: u32,
    pub decode: bool,
    pub encode: bool,
    pub source: String,
    pub media_type: String,
}

pub async fn list<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>,
) -> Result<impl IntoResponse, ApiError> {
    let codecs = st.core.show_codecs().await
        .map_err(|_| ApiError::CoreUnavailable)?;
    let entries: Vec<CodecEntry> = codecs
        .into_iter()
        .map(|c: CodecInfo| CodecEntry {
            name: c.name,
            pt: c.pt.map(|p| p.to_string()).unwrap_or_else(|| "dyn".to_string()),
            sample_rate: c.sample_rate,
            channels: c.channels,
            ptime_ms: c.ptime_ms,
            decode: c.decode,
            encode: c.encode,
            source: c.source,
            media_type: c.media_type,
        })
        .collect();
    Ok((StatusCode::OK, Json(json!({ "items": entries }))))
}
