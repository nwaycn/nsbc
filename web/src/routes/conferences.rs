//! Conference room REST (REQ-MEET). CRUD + 房间动作端点。
//!
//! CRUD 保存后走 `conference.reload <json>` 下发（同 queues.reload）。
//! 动作端点一律通过 core 控制面命令 `conference <url> <verb> [args]` 执行，
//! url = `<name>@<profile>`（见 src/oam/call_commands.c: cmd_conference）。

use std::sync::Arc;

use axum::{
    extract::{Path, Query, State},
    http::StatusCode,
    response::IntoResponse,
    routing::{get, post},
    Json, Router,
};
use serde::Deserialize;
use serde_json::json;
use tower::ServiceBuilder;
use tower_http::trace::TraceLayer;

use crate::coreclient::CoreApi;
use crate::error::ApiError;
use crate::AppState;

pub fn router<C>() -> Router<Arc<AppState<C>>>
where C: CoreApi + Clone + 'static,
{
    Router::new()
        .route("/conferences", get(list::<C>).post(create::<C>))
        .route("/conferences/reload", post(reload::<C>))
        .route("/conferences/:id",
            get(get_one::<C>).put(update::<C>).delete(delete_one::<C>))
        .route("/conferences/:id/members", get(members::<C>))
        .route("/conferences/:id/kick/:member", post(kick::<C>))
        .route("/conferences/:id/mute/:member", post(mute::<C>))
        .route("/conferences/:id/mute", post(mute_body::<C>))
        .route("/conferences/:id/unmute/:member", post(unmute::<C>))
        .route("/conferences/:id/moderator/:member", post(set_moderator::<C>))
        .route("/conferences/:id/moderator", post(moderator_body::<C>))
        .route("/conferences/:id/lock", post(lock::<C>))
        .route("/conferences/:id/unlock", post(unlock::<C>))
        .route("/conferences/:id/record", post(record::<C>))
        .route("/conferences/:id/floor/:member", post(floor::<C>))
        .route("/conferences/:id/floor", post(floor_body::<C>))
        .route("/conferences/:id/transfer", post(transfer::<C>))
        .route("/conferences/:id/dial", post(dial::<C>))
        .route("/conferences/:id/room_type",
            get(room_type::<C>).post(set_room_type::<C>))
        .layer(ServiceBuilder::new().layer(TraceLayer::new_for_http()))
}

#[derive(Debug, Deserialize, Default)]
pub struct ListQuery {
    pub tenant_id: Option<i64>,
    pub keyword:   Option<String>,
    pub limit:     Option<i64>,
    pub offset:    Option<i64>,
}

pub async fn list<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Query(q): Query<ListQuery>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let (items, total) = st.db
        .list_conference_rooms(q.tenant_id, q.keyword.as_deref(),
            q.limit.unwrap_or(50).clamp(1, 500), q.offset.unwrap_or(0).max(0))
        .await.map_err(|e| ApiError::Db(e.to_string()))?;
    Ok(Json(json!({ "items": items, "total": total })))
}

pub async fn get_one<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let row = st.db.get_conference_room(id).await.map_err(|e| ApiError::Db(e.to_string()))?
        .ok_or_else(|| ApiError::NotFound("conference room not found".into()))?;
    Ok(Json(row))
}

/// 引擎硬上限：C 侧 conf_room.c 的 CONF_MEMBER_MAX = 32，超过无意义且会被截断，
/// 所以在 REST 层直接拒（400），避免库里存一个永远达不到的值。
pub const CONF_MAX_MEMBERS_HARD_CAP: i64 = 32;

fn check_max_members(n: i64) -> Result<(), ApiError> {
    if n < 1 || n > CONF_MAX_MEMBERS_HARD_CAP {
        return Err(ApiError::BadRequest(format!(
            "max_members must be 1..={CONF_MAX_MEMBERS_HARD_CAP} (engine hard cap)"
        )));
    }
    Ok(())
}

pub async fn create<C: CoreApi + Clone + Send + Sync + 'static>(
    State(st): State<Arc<AppState<C>>>, Json(body): Json<crate::db::ConferenceRoomCreate>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    check_max_members(body.max_members)?;
    let row = st.db.create_conference_room(body).await.map_err(|e| {
        if let sqlx::Error::Database(ref de) = e {
            let m = de.message().to_ascii_lowercase();
            if m.contains("unique") || m.contains("duplicate") { return ApiError::Conflict("conference room name already exists".into()); }
        }
        ApiError::Db(e.to_string())
    })?;
    let _ = st.db.insert_config_history("api","create",&format!("conferences/{}",row.id),None,&format!("room={}",row.name)).await;
    crate::sync::spawn_push(st.clone(), crate::sync::Kind::ConferenceRooms);
    Ok((StatusCode::CREATED, Json(row)))
}

pub async fn update<C: CoreApi + Clone + Send + Sync + 'static>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
    Json(body): Json<crate::db::ConferenceRoomUpdate>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    if let Some(n) = body.max_members { check_max_members(n)?; }
    let row = st.db.update_conference_room(id, body).await.map_err(|e| match e {
        sqlx::Error::RowNotFound => ApiError::NotFound("conference room not found".into()),
        other => ApiError::Db(other.to_string()),
    })?;
    let _ = st.db.insert_config_history("api","update",&format!("conferences/{}",row.id),None,&format!("room={}",row.name)).await;
    crate::sync::spawn_push(st.clone(), crate::sync::Kind::ConferenceRooms);
    Ok(Json(row))
}

pub async fn delete_one<C: CoreApi + Clone + Send + Sync + 'static>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    if !st.db.delete_conference_room(id).await.map_err(|e| ApiError::Db(e.to_string()))? {
        return Err(ApiError::NotFound("conference room not found".into()));
    }
    let _ = st.db.insert_config_history("api","delete",&format!("conferences/{id}"),None,"deleted").await;
    crate::sync::spawn_push(st.clone(), crate::sync::Kind::ConferenceRooms);
    Ok(StatusCode::NO_CONTENT)
}

pub async fn reload<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>,
) -> Result<impl IntoResponse, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    // list_enabled_conference_rooms returns (ConferenceRoom, tenant_name) — realm from tenants
    let rows = st.db.list_enabled_conference_rooms().await
        .map_err(|e| ApiError::Db(e.to_string()))?;
    let dtos: Vec<crate::sync::ConferenceRoomSyncDto> = rows
        .into_iter()
        .map(crate::sync::ConferenceRoomSyncDto::from)
        .collect();
    let n = dtos.len();
    let json = serde_json::to_string(&dtos).map_err(|e| ApiError::Db(e.to_string()))?;
    st.core.reload_conferences(&json).await
        .map_err(|_| ApiError::CoreUnavailable)?;
    tracing::info!(count = n, "conference.reload pushed to core");
    let _ = st.db.insert_config_history(
        "api", "reload", "conferences", None,
        &format!("loaded {} conference rooms", n),
    ).await;
    Ok(Json(json!({ "loaded": n })))
}

// ===================================================================
// 房间动作端点（C 侧 control 命令 `conference <url> <verb> [args]`）
//   url = <name>@<profile>；verb 与 conf_cmd_exec 的动词表一一对应。
// ===================================================================

/// UDS 命令参数白名单：name/profile/member 会直接拼命令行，禁止空格/换行/引号
/// （同 queues::safe_tok：命令行按空格分词，任何空白都会变成额外参数）
fn safe_tok(s: &str, max: usize) -> bool {
    !s.is_empty()
        && s.len() <= max
        && s.chars().all(|c| {
            c.is_ascii_alphanumeric() || matches!(c, '_' | '-' | '.' | '@' | '*')
        })
}

/// SIP URI 额外需要 `:` `;` `=` `+` `%` `/` 等字符；协议要求不能含空白/控制字符。
fn safe_uri(s: &str, max: usize) -> bool {
    !s.is_empty()
        && s.len() <= max
        && s.chars().all(|c| c.is_ascii_graphic())
}

/// 录音文件路径：允许目录分隔与常见文件名字符，但绝不能含空白（会被分词成额外参数）。
fn safe_path(s: &str, max: usize) -> bool {
    !s.is_empty()
        && s.len() <= max
        && s.chars().all(|c| c.is_ascii_graphic())
        && !s.contains("..")
}

async fn room_url<C: CoreApi + Clone + Send + Sync>(
    st: &AppState<C>, id: i64,
) -> Result<String, ApiError> {
    st.db.require_available().ok_or(ApiError::DbUnavailable)?;
    let row = st.db.get_conference_room(id).await.map_err(|e| ApiError::Db(e.to_string()))?
        .ok_or_else(|| ApiError::NotFound("conference room not found".into()))?;
    if !safe_tok(&row.name, 32) {
        return Err(ApiError::BadRequest("invalid conference room name".into()));
    }
    if !safe_tok(&row.profile, 32) {
        return Err(ApiError::BadRequest("invalid conference profile".into()));
    }
    Ok(format!("{}@{}", row.name, row.profile))
}

/// core 返回以 `ERR` 开头即为业务失败（房间不存在 / 成员不存在 / 未接线）。
fn core_out(out: String) -> Result<String, ApiError> {
    let t = out.trim();
    if let Some(rest) = t.strip_prefix("ERR") {
        let msg = rest.trim().to_string();
        if msg.contains("not found") {
            return Err(ApiError::NotFound(msg));
        }
        return Err(ApiError::BadRequest(msg));
    }
    Ok(t.to_string())
}

/// 执行 `conference <url> <tail>` 并返回 core 原文输出。
async fn exec_room_cmd<C: CoreApi + Clone + Send + Sync>(
    st: &AppState<C>, id: i64, tail: &str,
) -> Result<String, ApiError> {
    let url = room_url(st, id).await?;
    let out = st.core.exec_cmd(&format!("conference {} {}", url, tail)).await?;
    core_out(out)
}

fn check_member(member: &str) -> Result<(), ApiError> {
    if !safe_tok(member, 64) {
        return Err(ApiError::BadRequest("invalid member".into()));
    }
    Ok(())
}

/// 解析 `room=<name> tenant=<t> members=<n>/<max> locked=<0|1> mix=<..> video=<..>`
/// （C 侧 render_members 的第一行头部）。
fn parse_room_head(line: &str) -> serde_json::Value {
    let mut name = String::new();
    let mut tenant = String::new();
    let mut members = 0i64;
    let mut max_members = 0i64;
    let mut locked = false;
    let mut mix = String::new();
    let mut video = String::new();
    let mut room_type = String::new();
    let mut caps = 0i64;
    let mut layout = String::new();
    let mut mcu_cap = 0i64;
    for tok in line.split_whitespace() {
        let Some((k, v)) = tok.split_once('=') else { continue };
        match k {
            "room" => name = v.to_string(),
            "tenant" => tenant = v.to_string(),
            "members" => {
                // 形如 "3/32"
                let (a, b) = v.split_once('/').unwrap_or((v, "0"));
                members = a.parse().unwrap_or(0);
                max_members = b.parse().unwrap_or(0);
            }
            "locked" => locked = v == "1" || v.eq_ignore_ascii_case("true"),
            "mix" => mix = v.to_string(),
            "video" => video = v.to_string(),
            // C 侧 render_members 头部的房间类型与能力位（1=SFU 2=MCU）
            "room_type" | "type" => room_type = v.to_string(),
            "caps" => caps = v.parse().unwrap_or(0),
            // MCU 合屏布局与其格子数上限（前端据此置灰按钮、提示何时降级）
            "layout" => layout = v.to_string(),
            "mcu_cap" => mcu_cap = v.parse().unwrap_or(0),
            _ => {}
        }
    }
    json!({
        "name": name,
        "tenant": tenant,
        "members": members,
        "max_members": max_members,
        "locked": locked,
        "mix": mix,
        "video": video,
        "room_type": room_type,
        "caps": caps,
        "layout": layout,
        "mcu_cap": mcu_cap,
    })
}

/// 成员表行：`%-3d %-16s %-10s %-6s %-5s %-5s %-6llus %p`
/// → 序号 / 分机 / 角色 / 静音 / 视频 / 发言 / 入会秒数 / call_key。
/// C 侧当前没有 floor 与"最后发言时间"字段，这里留 null，前端显示 "-"（后续 C 补了直接加列）。
fn parse_member_line(line: &str) -> Option<serde_json::Value> {
    let t: Vec<&str> = line.split_whitespace().collect();
    if t.len() < 7 { return None; }
    let seq: i64 = t[0].parse().ok()?;
    let duration_s: i64 = t[6].trim_end_matches('s').parse().unwrap_or(0);
    Some(json!({
        "seq": seq,
        "ext": t[1],
        "role": t[2],
        "muted": t[3].eq_ignore_ascii_case("yes"),
        "video": t[4],
        "floor": serde_json::Value::Null,
        "duration_s": duration_s,
        "talking": t[5].eq_ignore_ascii_case("yes"),
        "last_talk": serde_json::Value::Null,
        "call": t.get(7).copied().unwrap_or("-"),
    }))
}

pub async fn members<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
) -> Result<impl IntoResponse, ApiError> {
    // `conference <url> list` 的渲染结果是固定宽度文本表；这里解析成结构化 JSON
    // （前端"实时成员"抽屉按字段渲染，raw 原样回传便于排障）。
    let out = exec_room_cmd(&st, id, "list").await?;
    let mut lines = out.lines();
    let room = lines.next().map(parse_room_head).unwrap_or_else(|| json!({}));
    let members: Vec<serde_json::Value> = lines
        .filter(|l| !l.trim_start().starts_with('#'))
        .filter_map(parse_member_line)
        .collect();
    let count = members.len();
    Ok(Json(json!({ "room": room, "count": count, "members": members, "raw": out })))
}

pub async fn kick<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path((id, member)): Path<(i64, String)>,
) -> Result<impl IntoResponse, ApiError> {
    check_member(&member)?;
    let out = exec_room_cmd(&st, id, &format!("kick {}", member)).await?;
    tracing::info!(room_id = id, member, "conference member kicked");
    Ok(Json(json!({ "ok": true, "output": out })))
}

pub async fn mute<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path((id, member)): Path<(i64, String)>,
) -> Result<impl IntoResponse, ApiError> {
    check_member(&member)?;
    let out = exec_room_cmd(&st, id, &format!("mute {}", member)).await?;
    Ok(Json(json!({ "ok": true, "output": out })))
}

pub async fn unmute<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path((id, member)): Path<(i64, String)>,
) -> Result<impl IntoResponse, ApiError> {
    check_member(&member)?;
    let out = exec_room_cmd(&st, id, &format!("unmute {}", member)).await?;
    Ok(Json(json!({ "ok": true, "output": out })))
}

/// body 形式静音开关：`{ "ext": "1003", "muted": true }`
/// muted=true → `mute <ext>`；false → `unmute <ext>`。
/// 路径参数形式 `/mute/:member`、`/unmute/:member` 原样保留（不破坏已有调用）。
#[derive(Debug, Deserialize, Default)]
pub struct MuteBody {
    pub ext: String,
    #[serde(default)]
    pub muted: bool,
}

pub async fn mute_body<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
    Json(body): Json<MuteBody>,
) -> Result<impl IntoResponse, ApiError> {
    let member = body.ext.trim();
    check_member(member)?;
    let verb = if body.muted { "mute" } else { "unmute" };
    let out = exec_room_cmd(&st, id, &format!("{} {}", verb, member)).await?;
    let _ = st.db.insert_config_history(
        "api", "conference.mute", &format!("conferences/{id}"), None,
        &format!("{verb} {member}"),
    ).await;
    Ok(Json(json!({ "ok": true, "verb": verb, "muted": body.muted, "output": out })))
}

pub async fn set_moderator<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path((id, member)): Path<(i64, String)>,
) -> Result<impl IntoResponse, ApiError> {
    check_member(&member)?;
    // 路径里写 "none" 等价于撤主持（空 ext 无法出现在路径段里，用 none 表达）
    if member.eq_ignore_ascii_case("none") {
        let out = exec_room_cmd(&st, id, "unset_moderator").await?;
        return Ok(Json(json!({ "ok": true, "moderator": null, "output": out })));
    }
    let out = exec_room_cmd(&st, id, &format!("set_moderator {}", member)).await?;
    Ok(Json(json!({ "ok": true, "output": out })))
}

/// body 形式设置/撤销主持：`{ "ext": "1003" }` / `{ "ext": "" }`
/// ext 为空（或缺省）→ `unset_moderator`。
#[derive(Debug, Deserialize, Default)]
pub struct ExtBody {
    #[serde(default)]
    pub ext: String,
}

pub async fn moderator_body<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
    Json(body): Json<ExtBody>,
) -> Result<impl IntoResponse, ApiError> {
    let member = body.ext.trim();
    let tail = if member.is_empty() || member.eq_ignore_ascii_case("none") {
        "unset_moderator".to_string()
    } else {
        check_member(member)?;
        format!("set_moderator {}", member)
    };
    let out = exec_room_cmd(&st, id, &tail).await?;
    let _ = st.db.insert_config_history(
        "api", "conference.moderator", &format!("conferences/{id}"), None, &tail,
    ).await;
    Ok(Json(json!({ "ok": true, "output": out })))
}

pub async fn lock<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
) -> Result<impl IntoResponse, ApiError> {
    let out = exec_room_cmd(&st, id, "lock").await?;
    Ok(Json(json!({ "ok": true, "locked": true, "output": out })))
}

pub async fn unlock<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
) -> Result<impl IntoResponse, ApiError> {
    let out = exec_room_cmd(&st, id, "unlock").await?;
    Ok(Json(json!({ "ok": true, "locked": false, "output": out })))
}

pub async fn floor<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path((id, member)): Path<(i64, String)>,
) -> Result<impl IntoResponse, ApiError> {
    check_member(&member)?;
    // "none" = 取消 floor（C 侧 `conference <url> unfloor`）
    if member.eq_ignore_ascii_case("none") {
        let out = exec_room_cmd(&st, id, "unfloor").await?;
        return Ok(Json(json!({ "ok": true, "floor": null, "output": out })));
    }
    let out = exec_room_cmd(&st, id, &format!("floor {}", member)).await?;
    Ok(Json(json!({ "ok": true, "output": out })))
}

/// body 形式视频 floor：`{ "ext": "1003" }`；ext 为空或 "none" → `unfloor`。
pub async fn floor_body<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
    Json(body): Json<ExtBody>,
) -> Result<impl IntoResponse, ApiError> {
    let member = body.ext.trim();
    let tail = if member.is_empty() || member.eq_ignore_ascii_case("none") {
        "unfloor".to_string()
    } else {
        check_member(member)?;
        format!("floor {}", member)
    };
    let out = exec_room_cmd(&st, id, &tail).await?;
    let _ = st.db.insert_config_history(
        "api", "conference.floor", &format!("conferences/{id}"), None, &tail,
    ).await;
    Ok(Json(json!({ "ok": true, "output": out })))
}

/// 换会议 / 转出：`{ "ext": "1003", "room": "other" }`
/// → `conference <url> transfer <ext> <room>`（C 侧 run_actions 的 transfer，dest 可为分机或房间）。
#[derive(Debug, Deserialize, Default)]
pub struct TransferBody {
    #[serde(default)]
    pub ext:  String,
    #[serde(default)]
    pub room: String,
}

pub async fn transfer<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
    Json(body): Json<TransferBody>,
) -> Result<impl IntoResponse, ApiError> {
    let member = body.ext.trim();
    check_member(member)?;
    // 目标房间：房间名或 <room>@<profile>；不允许空白（会被 UDS 按空格分词成额外参数）
    let dest = body.room.trim();
    if dest.is_empty() || !safe_tok(dest, 64) {
        return Err(ApiError::BadRequest("invalid target room".into()));
    }
    let out = exec_room_cmd(&st, id, &format!("transfer {} {}", member, dest)).await?;
    let _ = st.db.insert_config_history(
        "api", "conference.transfer", &format!("conferences/{id}"), None,
        &format!("ext={member} room={dest}"),
    ).await;
    Ok(Json(json!({ "ok": true, "ext": member, "room": dest, "output": out })))
}

#[derive(Debug, Deserialize, Default)]
pub struct RecordBody {
    /// start | stop（缺省 start）
    pub action: Option<String>,
    /// 可选录音文件路径（不含空白）
    pub path:   Option<String>,
}

pub async fn record<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
    Json(body): Json<RecordBody>,
) -> Result<impl IntoResponse, ApiError> {
    let action = body.action.as_deref().unwrap_or("start").trim().to_string();
    if action != "start" && action != "stop" {
        return Err(ApiError::BadRequest("action must be start|stop".into()));
    }
    let mut tail = format!("record {}", action);
    if let Some(p) = body.path.as_deref().map(str::trim).filter(|p| !p.is_empty()) {
        if !safe_path(p, 256) {
            return Err(ApiError::BadRequest("invalid record path".into()));
        }
        tail.push(' ');
        tail.push_str(p);
    }
    let out = exec_room_cmd(&st, id, &tail).await?;
    Ok(Json(json!({ "ok": true, "action": action, "output": out })))
}

#[derive(Debug, Deserialize)]
pub struct DialBody {
    pub uri:  String,
    #[serde(default)]
    pub role: String,
}

// ===================================================================
// 房间类型（voice / sfu / mcu）实时切换
//   与 UI 的三选一语义一致；内部仍落到 C 侧 video + video_mode
//   （none / sfu / layout），不断呼叫、不重新协商 SDP。
// ===================================================================

#[derive(Debug, Deserialize, Default)]
pub struct RoomTypeBody {
    #[serde(default)]
    pub room_type: String,
}

fn valid_room_type(s: &str) -> bool {
    matches!(s, "voice" | "sfu" | "mcu")
}

/// GET：当前房间类型 + 本进程能力（mcu 需要 mod_av/FFmpeg，不可用时前端置灰）
pub async fn room_type<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
) -> Result<impl IntoResponse, ApiError> {
    let out = exec_room_cmd(&st, id, "get room_type").await?;
    let rt = out.lines().next().unwrap_or("").trim().to_string();
    // 能力查询失败不影响主流程：保守认为 sfu 可用、mcu 不可用
    let mut sfu = true;
    let mut mcu = false;
    if let Ok(caps_out) = exec_room_cmd(&st, id, "get video_caps").await {
        for tok in caps_out.split_whitespace() {
            if let Some(v) = tok.strip_prefix("sfu=") { sfu = v == "1"; }
            if let Some(v) = tok.strip_prefix("mcu=") { mcu = v == "1"; }
        }
    }
    Ok(Json(json!({
        "room_type": rt,
        "caps": { "sfu": sfu, "mcu": mcu },
    })))
}

/// POST：`{ "room_type": "voice|sfu|mcu" }`；失败返回 C 侧原因（如 mcu 不可用）
pub async fn set_room_type<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
    Json(body): Json<RoomTypeBody>,
) -> Result<impl IntoResponse, ApiError> {
    let requested = body.room_type.trim().to_ascii_lowercase();
    if !valid_room_type(&requested) {
        return Err(ApiError::BadRequest("room_type must be voice|sfu|mcu".into()));
    }
    let out = exec_room_cmd(&st, id, &format!("set room_type {}", requested)).await?;
    // C 侧输出：`OK room_type=<effective> effective=<effective>`
    let effective = out
        .split_whitespace()
        .find_map(|t| t.strip_prefix("effective="))
        .unwrap_or(requested.as_str())
        .to_string();
    let _ = st.db.insert_config_history(
        "api", "conference.room_type", &format!("conferences/{id}"), None,
        &format!("requested={requested} effective={effective}"),
    ).await;
    Ok(Json(json!({
        "ok": true,
        "requested": requested,
        "effective": effective,
        "output": out,
    })))
}

pub async fn dial<C: CoreApi + Clone + Send + Sync>(
    State(st): State<Arc<AppState<C>>>, Path(id): Path<i64>,
    Json(body): Json<DialBody>,
) -> Result<impl IntoResponse, ApiError> {
    let uri = body.uri.trim();
    if !safe_uri(uri, 256) {
        return Err(ApiError::BadRequest("invalid uri".into()));
    }
    let role = body.role.trim();
    if role.is_empty() {
        let out = exec_room_cmd(&st, id, &format!("dial {}", uri)).await?;
        return Ok(Json(json!({ "ok": true, "output": out })));
    }
    if !safe_tok(role, 32) {
        return Err(ApiError::BadRequest("invalid role".into()));
    }
    let out = exec_room_cmd(&st, id, &format!("dial {} {}", uri, role)).await?;
    Ok(Json(json!({ "ok": true, "output": out })))
}
