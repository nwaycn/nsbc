//! IVR 提示音文件管理（按 IVR 菜单隔离）。
//!
//! 每个菜单一个目录：`<prompts_root>/ivr/<menu>/`，对应节点 prompt 里填
//! `ivr/<menu>/xxx.wav`（C 侧 ivr_resolve_clip 会拼成 `prompts/ivr/<menu>/xxx.wav`）。
//! `<prompts_root>/ivr/*.wav`（旧版全局目录）仍然可读/可引用，作为“共享语音”。
//!
//!   GET    /ivr-prompts/:menu          — 列表（本菜单 + 共享）
//!   POST   /ivr-prompts/:menu?name=..  — 新建提示音（随机存储名，显示名=上传文件名）
//!   PUT    /ivr-prompts/:menu/:name    — 替换已有提示音内容（存储名不变，引用不断）
//!   GET    /ivr-prompts/:menu/:name    — 试听 / 下载（找不到时回落到共享目录）
//!   DELETE /ivr-prompts/:menu/:name    — 删除本菜单提示音（共享目录只读）
//!
//! 存储名与显示名分离：磁盘上是随机 id（`.index.json` 记录显示名），
//! 这样多级菜单/重名上传都不会互相覆盖。
//!
//! 目录优先级：环境变量 NSBC_PROMPTS_DIR → exe/prompts（开发）
//!            → exe/../prompts（安装布局 /usr/lib/nsbc/prompts）→ cwd/prompts。

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

use axum::{
    body::{Body, Bytes},
    extract::{Path as AxumPath, Query, State},
    http::StatusCode,
    response::{IntoResponse, Response},
    routing::{get, post},
    Json, Router,
};
use serde::{Deserialize, Serialize};
use serde_json::json;

use crate::coreclient::CoreApi;
use crate::error::ApiError;
use crate::AppState;

pub fn router<C>() -> Router<std::sync::Arc<AppState<C>>>
where
    C: CoreApi + Clone + Send + Sync + 'static,
{
    Router::new()
        .route("/ivr-prompts/:menu", get(list::<C>).post(upload_new::<C>))
        .route(
            "/ivr-prompts/:menu/:name",
            get(download::<C>).put(upload_replace::<C>).delete(delete_one::<C>),
        )
}

const MAX_UPLOAD_BYTES: usize = 8 * 1024 * 1024; /* 8 MB，8k mono wav 约 16KB/s */
const INDEX_FILE: &str = ".index.json";
const INDEX_TMP_FILE: &str = ".index.json.tmp";

/// 进程内串行化 `.index.json` 的读-改-写：并发上传/删除同名菜单时，
/// 两个请求都读到旧索引再各自回写会丢掉一条映射（文件多进程部署时仍需文件锁）。
static INDEX_LOCK: std::sync::OnceLock<std::sync::Mutex<()>> = std::sync::OnceLock::new();

fn index_guard() -> std::sync::MutexGuard<'static, ()> {
    INDEX_LOCK
        .get_or_init(|| std::sync::Mutex::new(()))
        .lock()
        /* 中毒只影响显示名映射，继续用当前值而不是 panic */
        .unwrap_or_else(|e| e.into_inner())
}

#[derive(Debug, Serialize)]
pub struct PromptFile {
    /// 磁盘上的随机存储名（如 3f9a...c1.wav），也是 API 路径里的 :name
    pub name:      String,
    /// 上传时的原始文件名，仅用于展示
    pub display_name: String,
    pub size:      u64,
    pub mtime:     u64,
    /// "ivr/<menu>/<name>"（本菜单）或 "ivr/<name>"（共享）
    pub clip:      String,
    /// menu = 本菜单目录；shared = prompts/ivr 下的共享只读文件
    pub scope:     String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub sample_rate: Option<u32>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub channels:    Option<u16>,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub bits:        Option<u16>,
}

#[derive(Debug, Default, Serialize, Deserialize)]
struct PromptIndex {
    #[serde(default)]
    files: BTreeMap<String, IndexEntry>,
}

#[derive(Debug, Serialize, Deserialize)]
struct IndexEntry {
    display: String,
}

#[derive(Debug, Deserialize)]
struct UploadQuery {
    #[serde(default)]
    name: String,
}

fn prompts_root() -> PathBuf {
    if let Ok(p) = std::env::var("NSBC_PROMPTS_DIR") {
        if !p.trim().is_empty() {
            return PathBuf::from(p);
        }
    }
    let exe_dir = std::env::current_exe().ok().and_then(|p| p.parent().map(PathBuf::from));
    let mut cands: Vec<PathBuf> = Vec::new();
    if let Some(d) = &exe_dir {
        // 开发：nsbc-web 与 prompts/ 同级（make 把二进制拷到仓库根）
        cands.push(d.join("prompts"));
        // 安装：/usr/lib/nsbc/web/nsbc-web → /usr/lib/nsbc/prompts
        cands.push(d.join("../prompts"));
        cands.push(d.join("../nsbc/prompts"));
    }
    cands.push(PathBuf::from("prompts"));
    cands.push(PathBuf::from("../prompts"));
    for c in &cands {
        if c.exists() {
            return c.clone();
        }
    }
    // 一个都不存在：与 nsbcd 同级（安装布局 /usr/lib/nsbc/prompts），否则 exe/prompts
    if let Some(d) = &exe_dir {
        if d.join("../nsbcd").exists() || d.join("../nsbcd.exe").exists() {
            return d.join("../prompts");
        }
        return d.join("prompts");
    }
    PathBuf::from("prompts")
}

fn ivr_dir() -> PathBuf {
    prompts_root().join("ivr")
}

/// 本菜单的语音目录：prompts/ivr/<menu>/
fn menu_dir(menu: &str) -> PathBuf {
    ivr_dir().join(menu)
}

fn is_valid_name(name: &str) -> bool {
    !name.is_empty()
        && name.len() <= 64
        && !name.starts_with('.')
        && !name.contains("..")
        && name
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'-' | b'_'))
}

fn is_wav(name: &str) -> bool {
    name.to_ascii_lowercase().ends_with(".wav")
}

/// 显示名（上传时的原始文件名）：允许中文，但必须是安全的 basename
fn is_valid_display(name: &str) -> bool {
    !name.is_empty()
        && name.len() <= 120
        && !name.starts_with('.')
        && !name
            .chars()
            .any(|c| c == '/' || c == '\\' || c.is_control())
        && is_wav(name)
}

fn index_path(dir: &Path) -> PathBuf {
    dir.join(INDEX_FILE)
}

fn read_index(dir: &Path) -> PromptIndex {
    match std::fs::read(index_path(dir)) {
        Ok(b) => serde_json::from_slice(&b).unwrap_or_else(|e| {
            tracing::warn!(dir = %dir.display(), error = %e,
                "ivr prompt index parse failed → 按空索引处理（显示名退化为随机存储名）");
            PromptIndex::default()
        }),
        Err(_) => PromptIndex::default(),
    }
}

/// 原子写：先写同目录临时文件再 rename 覆盖，进程崩溃/掉电不会留下半截 JSON
/// （半截 JSON 会让 read_index 回退空索引 → 整份显示名映射丢失）。
fn write_index(dir: &Path, idx: &PromptIndex) -> std::io::Result<()> {
    let data = serde_json::to_vec_pretty(idx)
        .map_err(|e| std::io::Error::new(std::io::ErrorKind::Other, e))?;
    let tmp = dir.join(INDEX_TMP_FILE);
    std::fs::write(&tmp, data)?;
    std::fs::rename(&tmp, index_path(dir))
}

/// 随机存储名（16 hex）：避免多级菜单/同名上传互相覆盖
fn random_id() -> String {
    let mut b = [0u8; 8];
    if getrandom::getrandom(&mut b).is_err() {
        let n = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0);
        return format!("{n:x}{:x}", std::process::id());
    }
    b.iter().map(|x| format!("{x:02x}")).collect()
}

fn validate_wav_body(body: &Bytes) -> Result<(), ApiError> {
    if body.len() < 12 || &body[0..4] != b"RIFF" || &body[8..12] != b"WAVE" {
        return Err(ApiError::BadRequest("不是合法的 WAV 文件（缺少 RIFF/WAVE 头）".into()));
    }
    if body.len() > MAX_UPLOAD_BYTES {
        return Err(ApiError::BadRequest(format!(
            "文件过大（上限 {} MB）",
            MAX_UPLOAD_BYTES / (1024 * 1024)
        )));
    }
    Ok(())
}

fn safe_join(dir: &Path, name: &str) -> Result<PathBuf, String> {
    if !is_valid_name(name) {
        return Err("文件名非法（仅允许 A-Z a-z 0-9 . _ -，最长 64）".into());
    }
    let candidate = dir.join(name);
    if candidate.exists() {
        let root = dir.canonicalize().map_err(|e| format!("canonicalize {}: {e}", dir.display()))?;
        let canon = candidate
            .canonicalize()
            .map_err(|e| format!("canonicalize {}: {e}", candidate.display()))?;
        if !canon.starts_with(&root) {
            return Err("路径越界".into());
        }
        Ok(canon)
    } else {
        Ok(candidate)
    }
}

/// 解析 RIFF/WAVE fmt 块（只读文件头前 1KB，列表刷新也不会卡 IO）
fn probe_wav(path: &Path) -> Option<(u32, u16, u16)> {
    use std::io::Read;
    let mut f = std::fs::File::open(path).ok()?;
    let mut buf = vec![0u8; 1024];
    let n = f.read(&mut buf).ok()?;
    let b = &buf[..n];
    if b.len() < 12 || &b[0..4] != b"RIFF" || &b[8..12] != b"WAVE" {
        return None;
    }
    let mut off = 12usize;
    while off + 8 <= b.len() {
        let id = &b[off..off + 4];
        let sz = u32::from_le_bytes([b[off + 4], b[off + 5], b[off + 6], b[off + 7]]) as usize;
        if id == b"fmt " && off + 8 + 16 <= b.len() {
            let channels = u16::from_le_bytes([b[off + 10], b[off + 11]]);
            let rate = u32::from_le_bytes([
                b[off + 12], b[off + 13], b[off + 14], b[off + 15],
            ]);
            let bits = u16::from_le_bytes([b[off + 22], b[off + 23]]);
            return Some((rate, channels, bits));
        }
        off = off.saturating_add(8).saturating_add(sz).saturating_add(sz & 1);
    }
    None
}

fn file_entry(path: &Path, clip_prefix: &str, scope: &str, display: &str) -> Option<PromptFile> {
    let name = path.file_name()?.to_str()?.to_string();
    if !is_wav(&name) {
        return None;
    }
    let meta = std::fs::metadata(path).ok()?;
    if !meta.is_file() {
        return None;
    }
    let mtime = meta
        .modified()
        .ok()
        .and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok())
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let (sample_rate, channels, bits) = match probe_wav(path) {
        Some((r, c, b)) => (Some(r), Some(c), Some(b)),
        None => (None, None, None),
    };
    Some(PromptFile {
        clip: format!("{clip_prefix}{name}"),
        scope: scope.to_string(),
        display_name: display.to_string(),
        name,
        size: meta.len(),
        mtime,
        sample_rate,
        channels,
        bits,
    })
}

fn scan_dir(dir: &Path, scope: &str, index: &PromptIndex) -> Vec<PromptFile> {
    let mut out = Vec::new();
    let prefix = if scope == "shared" {
        "ivr/".to_string()
    } else {
        format!("ivr/{}/", dir.file_name().and_then(|s| s.to_str()).unwrap_or(""))
    };
    if let Ok(rd) = std::fs::read_dir(dir) {
        for e in rd.flatten() {
            let fname = e.file_name();
            let fname = fname.to_string_lossy();
            let display = index
                .files
                .get(fname.as_ref())
                .map(|m| m.display.as_str())
                .unwrap_or(fname.as_ref());
            if let Some(f) = file_entry(&e.path(), &prefix, scope, display) {
                out.push(f);
            }
        }
    }
    out.sort_by(|a, b| a.display_name.cmp(&b.display_name).then_with(|| a.name.cmp(&b.name)));
    out
}

/// GET /ivr-prompts/:menu —— 本菜单语音 + 共享语音（prompts/ivr/*.wav，只读）
async fn list<C: CoreApi + Clone + Send + Sync + 'static>(
    State(_st): State<std::sync::Arc<AppState<C>>>,
    AxumPath(menu): AxumPath<String>,
) -> Result<impl IntoResponse, ApiError> {
    if !is_valid_name(&menu) {
        return Err(ApiError::BadRequest("菜单名非法".into()));
    }
    let dir = menu_dir(&menu);
    let idx = read_index(&dir);
    let files = scan_dir(&dir, "menu", &idx);
    let shared = scan_dir(&ivr_dir(), "shared", &PromptIndex::default());
    Ok(Json(json!({
        "menu": menu,
        "dir": dir.display().to_string(),
        "files": files,
        "shared": shared,
        "preferred": { "sample_rate": 8000, "channels": 1, "bits": 16 },
    })))
}

fn wav_warnings(path: &Path) -> (Option<u32>, Option<u16>, Option<u16>, Vec<String>) {
    let (sr, ch, bits) = probe_wav(path)
        .map(|(r, c, b)| (Some(r), Some(c), Some(b)))
        .unwrap_or((None, None, None));
    let mut warnings = Vec::new();
    if let (Some(sr), Some(ch), Some(b)) = (sr, ch, bits) {
        if sr != 8000 || ch != 1 || b != 16 {
            warnings.push(format!(
                "当前 {sr}Hz/{ch}ch/{b}bit，建议转为 8000Hz 单声道 16bit（宽窄带 G.711 放音）"
            ));
        }
    } else {
        warnings.push("未能解析 WAV fmt 块，请确认文件未损坏".to_string());
    }
    (sr, ch, bits, warnings)
}

/// POST /ivr-prompts/:menu?name=<原始文件名> —— 新建，磁盘随机命名，显示名保留原文件名
async fn upload_new<C: CoreApi + Clone + Send + Sync + 'static>(
    State(_st): State<std::sync::Arc<AppState<C>>>,
    AxumPath(menu): AxumPath<String>,
    Query(q): Query<UploadQuery>,
    body: Bytes,
) -> Result<impl IntoResponse, ApiError> {
    if !is_valid_name(&menu) {
        return Err(ApiError::BadRequest("菜单名非法".into()));
    }
    if !is_valid_display(&q.name) {
        return Err(ApiError::BadRequest(
            "文件名非法（必须是 .wav 的 basename，最长 120 字节）".into(),
        ));
    }
    validate_wav_body(&body)?;

    let dir = menu_dir(&menu);
    if !dir.exists() {
        std::fs::create_dir_all(&dir)
            .map_err(|e| ApiError::Db(format!("创建 {}: {e}", dir.display())))?;
    }
    let stored = format!("{}.wav", random_id());
    let dest = safe_join(&dir, &stored).map_err(ApiError::BadRequest)?;
    tokio::fs::write(&dest, &body)
        .await
        .map_err(|e| ApiError::Db(format!("写 {}: {e}", dest.display())))?;

    // 索引写失败不致命：文件已落盘，列表会退化为显示随机名
    {
        let _g = index_guard();
        let mut idx = read_index(&dir);
        idx.files.insert(stored.clone(), IndexEntry { display: q.name.clone() });
        if let Err(e) = write_index(&dir, &idx) {
            tracing::warn!(dir = %dir.display(), error = %e, "ivr prompt index write failed");
        }
    }

    let (sr, ch, bits, warnings) = wav_warnings(&dest);
    tracing::info!(path = %dest.display(), menu = %menu, display = %q.name, "ivr prompt created");
    Ok(Json(json!({
        "menu": menu,
        "name": stored,
        "display_name": q.name,
        "clip": format!("ivr/{menu}/{stored}"),
        "size": body.len(),
        "replaced": false,
        "sample_rate": sr,
        "channels": ch,
        "bits": bits,
        "warnings": warnings,
    })))
}

/// PUT /ivr-prompts/:menu/:name —— 替换已有提示音内容（存储名/引用不变）
async fn upload_replace<C: CoreApi + Clone + Send + Sync + 'static>(
    State(_st): State<std::sync::Arc<AppState<C>>>,
    AxumPath((menu, name)): AxumPath<(String, String)>,
    body: Bytes,
) -> Result<impl IntoResponse, ApiError> {
    if !is_valid_name(&menu) {
        return Err(ApiError::BadRequest("菜单名非法".into()));
    }
    if !is_valid_name(&name) || !is_wav(&name) {
        return Err(ApiError::BadRequest("存储名非法".into()));
    }
    validate_wav_body(&body)?;

    let dir = menu_dir(&menu);
    let dest = safe_join(&dir, &name).map_err(ApiError::BadRequest)?;
    if !dest.exists() {
        return Err(ApiError::NotFound(format!("提示音不存在: {menu}/{name}")));
    }
    tokio::fs::write(&dest, &body)
        .await
        .map_err(|e| ApiError::Db(format!("写 {}: {e}", dest.display())))?;

    let idx = read_index(&dir);
    let display = idx.files.get(&name).map(|m| m.display.clone()).unwrap_or_else(|| name.clone());
    let (sr, ch, bits, warnings) = wav_warnings(&dest);
    tracing::info!(path = %dest.display(), menu = %menu, "ivr prompt replaced");
    Ok(Json(json!({
        "menu": menu,
        "name": name,
        "display_name": display,
        "clip": format!("ivr/{menu}/{name}"),
        "size": body.len(),
        "replaced": true,
        "sample_rate": sr,
        "channels": ch,
        "bits": bits,
        "warnings": warnings,
    })))
}

/// DELETE /ivr-prompts/:menu/:name —— 仅本菜单目录，共享文件只读
async fn delete_one<C: CoreApi + Clone + Send + Sync + 'static>(
    State(_st): State<std::sync::Arc<AppState<C>>>,
    AxumPath((menu, name)): AxumPath<(String, String)>,
) -> Result<impl IntoResponse, ApiError> {
    if !is_valid_name(&menu) {
        return Err(ApiError::BadRequest("菜单名非法".into()));
    }
    let dir = menu_dir(&menu);
    let target = safe_join(&dir, &name).map_err(ApiError::BadRequest)?;
    if !target.exists() {
        return Err(ApiError::NotFound(format!("提示音不存在: {menu}/{name}")));
    }
    std::fs::remove_file(&target)
        .map_err(|e| ApiError::Db(format!("删除 {}: {e}", target.display())))?;
    {
        let _g = index_guard();
        let mut idx = read_index(&dir);
        if idx.files.remove(&name).is_some() {
            if let Err(e) = write_index(&dir, &idx) {
                tracing::warn!(dir = %dir.display(), error = %e, "ivr prompt index write failed");
            }
        }
    }
    tracing::info!(path = %target.display(), "ivr prompt deleted");
    Ok(StatusCode::NO_CONTENT)
}

/// GET /ivr-prompts/:menu/:name —— 试听 / 下载（本菜单优先，回落到共享目录）
async fn download<C: CoreApi + Clone + Send + Sync + 'static>(
    State(_st): State<std::sync::Arc<AppState<C>>>,
    AxumPath((menu, name)): AxumPath<(String, String)>,
) -> Result<Response, ApiError> {
    if !is_valid_name(&menu) {
        return Err(ApiError::BadRequest("菜单名非法".into()));
    }
    let mut target = safe_join(&menu_dir(&menu), &name).map_err(ApiError::BadRequest)?;
    if !target.exists() {
        target = safe_join(&ivr_dir(), &name).map_err(ApiError::BadRequest)?;
    }
    if !target.exists() {
        return Err(ApiError::NotFound(format!("提示音不存在: {menu}/{name}")));
    }
    let bytes = tokio::fs::read(&target)
        .await
        .map_err(|e| ApiError::Db(format!("读 {}: {e}", target.display())))?;
    let total = bytes.len();
    Ok((
        StatusCode::OK,
        [
            ("content-type".to_string(), "audio/wav".to_string()),
            ("content-length".to_string(), total.to_string()),
            (
                "content-disposition".to_string(),
                format!("inline; filename=\"{name}\""),
            ),
        ],
        Body::from(bytes),
    )
        .into_response())
}
