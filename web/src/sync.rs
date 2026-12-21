//! Web DB → C core full configuration push (REQ-DATA-SVC-003, hybrid sync S4/S5).
//!
//! NOTE: All public fn in this module are **reserved API surface** — they are
//! compiled, type-checked, and ready for the S4/S5 wiring, but currently only
//! `spawn_push_single` is called from route handlers. `#[allow(dead_code)]` is
//! intentional, not accidental.
#![allow(dead_code)]
//!
//! Data flow: Web database (sqlite/postgres/mysql) is the single source of truth →
//! control.sock `*.reload <json>` command → C-side in-memory table whole-table replacement.
//!
//! Triggers:
//!   - UDS HELLO ([`crate::uds_server`]): core process start/reconnect succeeds →
//!     [`on_hello`] pushes all four (extensions → trunks → dialplan-rules → sip-profiles)
//!   - After CRUD save (various routes handlers): [`spawn_push`] single-kind push
//!     (300ms debounced merge)
//!
//! Reliability: each kind retries independently (backoff 500ms→8s, 5 times total);
//! one kind failure does not block others; if all retries are exhausted it logs ERROR
//! and waits for the next trigger (HELLO reconnect / CRUD / manual reload endpoint).
//!
//! Security: extension push goes through [`ExtSyncDto`] (no plaintext password, only
//! HA1 is sent down).

use std::collections::HashMap;
use std::hash::{Hash, Hasher};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{SystemTime, UNIX_EPOCH};

use crate::AppState;
use crate::coreclient::{CoreApi, CoreError};

/// Extension sync DTO: DB Extension → C ext_table_reload_json.
/// Password never leaves Web side (C side only needs HA1 for Digest verification).
#[derive(Debug, serde::Serialize)]
pub struct ExtSyncDto {
    pub extension:    String,
    pub realm:        String,
    pub ha1:          String,
    pub enabled:      bool,
    pub clip:         String,
    pub clir:         bool,
    pub max_contacts: i64,
}

impl From<&crate::db::Extension> for ExtSyncDto {
    fn from(x: &crate::db::Extension) -> Self {
        Self {
            extension:    x.extension.clone(),
            realm:        x.realm.clone(),
            ha1:          x.ha1.clone(),
            enabled:      x.enabled != 0,
            clip:         x.clip.clone(),
            clir:         x.clir != 0,
            max_contacts: x.max_contacts,
        }
    }
}

/// members_json 归一化：DB 里有两种历史格式
///   1) ["1000","1001"]（API/旧数据直接写入）
///   2) [{"extension":"1000","weight":10,"enabled":true}]（Web 队列成员编辑器）
/// C 侧协议只认字符串数组，这里统一成 Vec<String> 并跳过 enabled=false / 空值。
/// 所有向 C 推送队列的入口（启动全量同步 / Kind::Queues 增量 / /queues/reload）
/// 必须共用本函数，否则对象格式会被解析成空成员 → C 侧 "no members, skip" → 队列不可用。
pub fn normalize_queue_members(members_json: &str) -> Vec<String> {
    match serde_json::from_str::<Vec<serde_json::Value>>(members_json) {
        Ok(vals) => vals
            .into_iter()
            .filter_map(|v| match v {
                serde_json::Value::String(s) if !s.is_empty() => Some(s),
                serde_json::Value::Object(o) => {
                    // ★ enabled 可能是布尔，也可能是数字 0/1（历史数据 / 手写 SQL）。
                    //   原来只用 as_bool()，数字会返回 None ⇒ unwrap_or(true) ⇒
                    //   明明标了 enabled=0 的成员照样被推给内核、照样振铃。
                    let on = o.get("enabled").map(|x| match x {
                        serde_json::Value::Bool(b) => *b,
                        serde_json::Value::Number(n) => {
                            n.as_i64().map(|i| i != 0).unwrap_or(true)
                        }
                        serde_json::Value::Null => true,
                        _ => true,
                    }).unwrap_or(true);
                    if !on {
                        return None;
                    }
                    o.get("extension")
                        .or_else(|| o.get("ext"))
                        .and_then(|x| x.as_str())
                        .filter(|s| !s.is_empty())
                        .map(|s| s.to_string())
                }
                _ => None,
            })
            .collect(),
        Err(_) => Vec::new(),
    }
}

/// Queue sync DTO: DB Queue → C queue_table_reload_json.
/// Field names/types strictly match C-side parsing schema (the reload handler in queue.c).
///
/// | DTO field        | C-side purpose       | Rust source                  |
/// |------------------|----------------------|------------------------------|
/// | tenant           | Match queue slot by tenant | tenant_id:i64 → format!("{id}") |
/// | name             | Queue unique name    | name: String                 |
/// | enabled          | json_truthy bool    | enabled:i64 != 0             |
/// | strategy         | CQ_STRATEGY_* parsing | ring_strategy: String      |
/// | max_wait_s       | Timeout overflow (s) | max_wait_sec: i64            |
/// | wrap_time_s      | Agent after-call wrap-up (s) | wrap_time_s: i64 |
/// | require_skill    | Skill routing filter | require_skill: String |
/// | overflow         | Overflow target after max wait | overflow: String |
/// | moh_sound        | Hold music WAV path ("default"/empty → ./sounds/default/moh.wav) | moh_sound: String |
/// | members          | Member extension list | members_json: String → parse Vec<String> |
#[derive(Debug, serde::Serialize)]
pub struct QueueSyncDto {
    pub tenant:       String,
    pub name:         String,
    pub enabled:      bool,
    pub strategy:     String,
    pub max_wait_s:   i64,
    pub wrap_time_s:  i64,
    pub require_skill: String,
    pub overflow:     String,
    pub moh_sound:    String,
    pub members:      Vec<String>,
}

/// Conference room sync DTO: DB ConferenceRoom → C `conference.reload` JSON array.
/// Field names/types strictly match C-side conf_rooms_reload_json (src/media/conf/conf_room.c).
#[derive(Debug, serde::Serialize)]
pub struct ConferenceRoomSyncDto {
    pub tenant:             String,
    pub name:               String,
    pub profile:            String,
    pub pin:                String,
    pub mod_pin:            String,
    pub max_members:        i64,
    pub announce_join_leave: i64,
    pub record_enabled:     i64,
    pub locked:             i64,
    pub wait_for_moderator: i64,
    pub mix_mode:           i64,
    pub video:              i64,
    pub video_mode:         String,
    pub audio_codecs:       String,
    // 会议管理面补列：字段名全部 snake_case，与 C 侧后续对齐。
    // 当前 C 侧 conf_rooms_reload_json 不认识的 key 会被忽略（多字段不影响下发）。
    pub enabled:            i64,
    pub display_name:       String,
    pub layout:             String,
    pub video_codec:        String,
    pub welcome_sound:      String,
    pub moh_sound:          String,
    pub options_json:       String,
}

impl From<(crate::db::ConferenceRoom, String)> for ConferenceRoomSyncDto {
    fn from((c, tenant_name): (crate::db::ConferenceRoom, String)) -> Self {
        Self {
            tenant:             tenant_name,
            name:               c.name.clone(),
            profile:            c.profile.clone(),
            pin:                c.pin.clone(),
            mod_pin:            c.mod_pin.clone(),
            max_members:        c.max_members,
            announce_join_leave: (c.announce_join_leave != 0) as i64,
            record_enabled:     (c.record_enabled != 0) as i64,
            locked:             (c.locked != 0) as i64,
            wait_for_moderator: (c.wait_for_moderator != 0) as i64,
            mix_mode:           c.mix_mode,
            video:              (c.video != 0) as i64,
            video_mode:         c.video_mode.clone(),
            audio_codecs:       c.audio_codecs.clone(),
            enabled:            (c.enabled != 0) as i64,
            display_name:       c.display_name.clone(),
            layout:             c.layout.clone(),
            video_codec:        c.video_codec.clone(),
            welcome_sound:      c.welcome_sound.clone(),
            moh_sound:          c.moh_sound.clone(),
            options_json:       c.options_json.clone(),
        }
    }
}

/// Security-blacklist sync DTO: DB SecurityBlacklist → C security_blacklist_reload_json.
/// Field names strictly match C-side parsing schema (security.c: kind/type/value/comment/enabled).
#[derive(Debug, serde::Serialize)]
pub struct BlacklistSyncDto {
    pub kind:       String,
    #[serde(rename = "type")]
    pub rule_type:  String,
    pub value:      String,
    pub comment:    String,
    pub enabled:    bool,
}

impl From<&crate::db::SecurityBlacklist> for BlacklistSyncDto {
    fn from(x: &crate::db::SecurityBlacklist) -> Self {
        Self {
            kind:       x.kind.clone(),
            rule_type:  x.rule_type.clone(),
            value:      x.value.clone(),
            comment:    x.comment.clone(),
            enabled:    x.enabled != 0,
        }
    }
}

/// Config kinds that can be pushed (one-to-one mapping with C-side reload commands).
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Kind {
    Extensions,
    Trunks,
    DialplanRules,
    SipProfiles,
    Queues,
    ConferenceRooms,
    SecurityBlacklist,
    Gateways,
    HaGroups,
    IvrMenus,
    RouteGroups,
    Rates,
    Accounts,
    RatePlans,
    RatePlanEntries,
}

impl Kind {
    pub const ALL: [Kind; 15] = [
        Kind::Extensions,
        Kind::Trunks,
        Kind::DialplanRules,
        Kind::SipProfiles,
        Kind::Queues,
        Kind::ConferenceRooms,
        Kind::SecurityBlacklist,
        Kind::Gateways,
        Kind::HaGroups,
        Kind::IvrMenus,
        Kind::RouteGroups,
        Kind::Rates,
        Kind::Accounts,
        Kind::RatePlans,
        Kind::RatePlanEntries,
    ];
    fn name(self) -> &'static str {
        match self {
            Kind::Extensions        => "extensions",
            Kind::Trunks            => "trunks",
            Kind::DialplanRules     => "dialplan-rules",
            Kind::SipProfiles       => "sip-profiles",
            Kind::Queues            => "queues",
            Kind::ConferenceRooms   => "conference-rooms",
            Kind::SecurityBlacklist => "security-blacklist",
            Kind::Gateways          => "gateways",
            Kind::HaGroups          => "ha-groups",
            Kind::IvrMenus          => "ivr-menus",
            Kind::RouteGroups       => "route-groups",
            Kind::Rates             => "rates",
            Kind::Accounts          => "accounts",
            Kind::RatePlans         => "rate-plans",
            Kind::RatePlanEntries   => "rate-plan-entries",
        }
    }
}

/// Query DB → build JSON (single-kind full snapshot).
async fn snapshot<C: CoreApi + Clone + Send + Sync>(
    st: &Arc<AppState<C>>,
    kind: Kind,
) -> Result<(String, usize), String> {
    match kind {
        Kind::Extensions => {
            let rows = st
                .db
                .list_enabled_extensions()
                .await
                .map_err(|e| format!("db: {e}"))?;
            let dtos: Vec<ExtSyncDto> = rows.iter().map(ExtSyncDto::from).collect();
            let n = dtos.len();
            serde_json::to_string(&dtos).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::Trunks => {
            let rows = st
                .db
                .list_enabled_trunks()
                .await
                .map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::DialplanRules => {
            let rows = st
                .db
                .list_enabled_dialplan_rules(None)
                .await
                .map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::SipProfiles => {
            let rows = st
                .db
                .list_enabled_sip_profiles()
                .await
                .map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::Queues => {
            let rows = st
                .db
                .list_enabled_queues()
                .await
                .map_err(|e| format!("db: {e}"))?;
            // rows is Vec<(Queue, tenant_name)> — realm from JOIN with tenants
            let dtos: Vec<QueueSyncDto> = rows.into_iter().map(|(q, tenant_name)| {
                let members = normalize_queue_members(&q.members_json);
                QueueSyncDto {
                    tenant:       tenant_name,
                    name:         q.name.clone(),
                    enabled:      q.enabled != 0,
                    strategy:     q.ring_strategy.clone(),
                    max_wait_s:   q.max_wait_sec,
                    wrap_time_s:  q.wrap_time_s,
                    require_skill: q.require_skill.clone(),
                    overflow:     q.overflow.clone(),
                    moh_sound:    q.moh_sound.clone(),
                    members,
                }
            }).collect();
            let n = dtos.len();
            serde_json::to_string(&dtos).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::ConferenceRooms => {
            let rows = st
                .db
                .list_enabled_conference_rooms()
                .await
                .map_err(|e| format!("db: {e}"))?;
            // rows is Vec<(ConferenceRoom, tenant_name)> — realm from tenants table
            let dtos: Vec<ConferenceRoomSyncDto> = rows
                .into_iter()
                .map(ConferenceRoomSyncDto::from)
                .collect();
            let n = dtos.len();
            serde_json::to_string(&dtos).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::SecurityBlacklist => {
            let rows = st
                .db
                .list_enabled_security_blacklist()
                .await
                .map_err(|e| format!("db: {e}"))?;
            let dtos: Vec<BlacklistSyncDto> = rows.iter().map(BlacklistSyncDto::from).collect();
            let n = dtos.len();
            let cfg = st.db.get_security_config().await
                .map_err(|e| format!("db: {e}"))?;
            let obj = serde_json::json!({
                "fence_mode":                cfg.fence_mode,
                "method_blocked":            cfg.method_blocked,
                "auto_ban":                  cfg.auto_ban,
                "authfail_threshold":        cfg.authfail_threshold,
                "authfail_window_s":         cfg.authfail_window_s,
                "ban_duration_s":            cfg.ban_duration_s,
                "ratelimit_regs":            cfg.ratelimit_regs,
                "ratelimit_window_s":        cfg.ratelimit_window_s,
                "ratelimit_invites":         cfg.ratelimit_invites,
                "ratelimit_invites_active":  cfg.ratelimit_invites_active,
                "rules":                     dtos,
            });
            serde_json::to_string(&obj).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::Gateways => {
            let rows = st.db.list_enabled_gateways().await.map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::HaGroups => {
            let rows = st.db.list_enabled_ha_groups().await.map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::IvrMenus => {
            let rows = st.db.list_enabled_ivr_menus().await.map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::RouteGroups => {
            let rows = st.db.list_enabled_routes().await.map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::Rates => {
            let (rows, _total) = st.db.list_rates(None, Some(true), None, i64::MAX, 0).await
                .map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::Accounts => {
            /* accounts.reload 全量 upsert — DB 里所有账户。
             * C 侧 account_reload_json 是 upsert-only（不删 JSON 外账户，
             * 因为 resv[] 活跃 reservation 要结算），所以空数组=无新账户，
             * 已存在账户完全保留。 */
            let (rows, _total) = st.db.list_accounts(None, i64::MAX, 0).await
                .map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::RatePlans => {
            let rows = st.db.list_enabled_rate_plans().await
                .map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
        Kind::RatePlanEntries => {
            let rows = st.db.list_enabled_rate_plan_entries().await
                .map_err(|e| format!("db: {e}"))?;
            let n = rows.len();
            serde_json::to_string(&rows).map(|j| (j, n)).map_err(|e| e.to_string())
        }
    }
}

// ---------------------------------------------------------------------------
// Global core-down cooldown — kills retry storms.
//
// 当 Core UDS 通道断了（Connect/Io/Timeout/Protocol），push_all(bypass=true)
// 会绕过 per-kind cooldown，14 kinds × 6 attempts = 84 次 snapshot+retry
// 并发执行 — 这就是"nsbc-web CPU 持续几分钟跑满 2 核"的根因。
//
// 全局 cooldown 在 attempt==0 硬故障时触发（不管 bypass 与否），后续 15s 内
// 所有 kind 直接 bail，不做任何 DB 查询/UDS 调用。任何一次成功 push 立即清除。
//
// 与 per-kind cooldown 的分工：
//   - global  级：CoreError 硬故障（链路断）— 15s 内全部 bail
//   - per-kind级：单 kind 大 payload  framing overflow — 只影响自己
//   - CoreRejected/NotFound：软故障，不触发 global（C 是活的，命令只是暂时拒绝）
// ---------------------------------------------------------------------------
static CORE_DOWN_COOLDOWN: AtomicU64 = AtomicU64::new(0);

fn mark_core_down(reason: &str) {
    let until = now_ms() + 15_000;
    let prev = CORE_DOWN_COOLDOWN.swap(until, Ordering::Relaxed);
    if prev < now_ms() {
        tracing::warn!(reason, "core UDS 通道熔断 — 15s 内所有 sync bail");
    }
}

fn core_in_cooldown() -> bool {
    let exp = CORE_DOWN_COOLDOWN.load(Ordering::Relaxed);
    exp > 0 && now_ms() < exp
}

fn clear_core_down() {
    CORE_DOWN_COOLDOWN.store(0, Ordering::Relaxed);
}

// 哪些 CoreError 是硬故障（熔断级，retry 没用）
fn is_core_hard_error(e: &CoreError) -> bool {
    matches!(e,
        CoreError::Connect(_) | CoreError::Io(_) |
        CoreError::Timeout    | CoreError::Protocol(_) | CoreError::Unsupported(_)
    )
}

// ---------------------------------------------------------------------------
// Per-kind cooldown — one kind's failure (e.g. extensions large payload framing
// overflow) must NOT block other kinds (dialplan-rules / sip-profiles / trunks)
// from retrying immediately. Previously a single global AtomicU64 cooldown
// caused a single kind's CoreError to skip all 14 kinds for 15s, which is the
// root cause of "extensions.reload broke, then dialplan-rules.reload never retried".
// ---------------------------------------------------------------------------
fn kind_cooldowns() -> &'static Mutex<HashMap<Kind, u64>> {
    static CDS: OnceLock<Mutex<HashMap<Kind, u64>>> = OnceLock::new();
    CDS.get_or_init(|| Mutex::new(HashMap::new()))
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

fn kind_in_cooldown(kind: Kind) -> bool {
    let cds = kind_cooldowns().lock().unwrap();
    match cds.get(&kind) {
        Some(&until) if until > now_ms() => true,
        _ => false,
    }
}

fn mark_kind_down(kind: Kind) {
    let until = now_ms() + 15_000;
    let mut cds = kind_cooldowns().lock().unwrap();
    cds.insert(kind, until);
}

fn clear_kind_cooldown(kind: Kind) {
    let mut cds = kind_cooldowns().lock().unwrap();
    cds.remove(&kind);
}

/// C core 重新连上时，清除所有 kind 的 cooldown，让后续的 push_all 立即生效。
/// （否则 Web 启动后周期性同步先跑失败会让所有 kind 进入 15s cooldown，
///  C 连上触发的 push_all 会全部被跳过）。
///
/// ★ 同时清掉 global 熔断（CORE_DOWN_COOLDOWN）：该熔断是"C 链路断了"的判定，
/// 而调用本函数的前提就是 C 已重新发帧（通道确认活着）。不清的话每次重连后
/// 立刻触发的 push_all 会被 14×2 条 "core unreachable (global 熔断)" 全部打回，
/// 配置要等到 60s 周期推送才会下发。
pub fn clear_all_cooldowns() {
    clear_core_down();
    let mut cds = kind_cooldowns().lock().unwrap();
    if !cds.is_empty() {
        let n = cds.len();
        cds.clear();
        tracing::info!(n, "C 侧连接 —— 清除了 {n} 个 kind cooldown");
    }
}

// ---------------------------------------------------------------------------
// Dirty-only push：上次推送 JSON hash 相同则跳过（防周期性空转推 + 日志刷屏）
// ---------------------------------------------------------------------------

/// 每个 kind 记录上次 **成功推送** 的 JSON hash。push_kind 前对比 DB 新快照 hash，
/// 相同 → 跳过（打 DEBUG "unchanged"），不同才真推。
///
/// 设计理由：
///   之前 spawn_periodic_push 每 60s 推全部 14 kinds，DB 没变化时 14 次全空转 —
///   Rust 端 serialize JSON → UDS sendto → C 端 reload handler memcmp 相同跳过，
///   但 C 端还是要解析/遍历/分配，且每次 dispatch 打 INFO/NOTICE 刷屏。
///   改成 dirty-only：只有 DB 真变了才推，C 端无额外开销。
///
/// mark_all_dirty() 在 HELLO（C 重连）时强制清空所有 hash —— C 重启后内存里
/// 是空的，即使 JSON 内容没变也必须重新推。
// ---------------------------------------------------------------------------
fn kind_hashes() -> &'static Mutex<HashMap<Kind, u64>> {
    static H: OnceLock<Mutex<HashMap<Kind, u64>>> = OnceLock::new();
    H.get_or_init(|| Mutex::new(HashMap::new()))
}

fn json_hash(json: &str) -> u64 {
    let mut hasher = std::collections::hash_map::DefaultHasher::new();
    json.hash(&mut hasher);
    hasher.finish()
}

pub fn mark_all_dirty() {
    let mut h = kind_hashes().lock().unwrap();
    if !h.is_empty() {
        let n = h.len();
        h.clear();
        tracing::debug!(n, "dirty-only: mark {n} kinds dirty (C reconnected)");
    }
}

/// Single-kind push: snapshot → CoreApi.reload_*; retry on failure with [500ms,1s,2s,4s,8s].
/// Per-kind cooldown: a kind that fails at attempt==0 (CoreError) marks ONLY itself
/// cooldown 15s — other kinds are unaffected. This prevents one kind's large-payload
/// framing overflow from blacking out the entire config push pipeline.
///
/// `bypass_cooldown=true` 用于 push_all（C 连接触发的最高优先级路径）—— 它必须
/// 绕过 cooldown 检查，且 attempt==0 失败也不能标记 cooldown（可能是 extensions
/// 仍在处理中，60s timeout 还没到）。
async fn push_kind<C: CoreApi + Clone + Send + Sync>(
    st: &Arc<AppState<C>>,
    kind: Kind,
    bypass_cooldown: bool,
) -> Result<(), String> {
    // ★ Global core-down cooldown —— 熔断级 bail，防止 CPU spike。
    // push_all(bypass=true) 会触发 14 kinds 并发 retry 循环
    // （6 attempts × 14 = 84 次 DB 查询+backoff sleep）→ 2 核 tokio runtime 满负载。
    // 一旦某 kind 在 attempt==0 检测到硬故障（Connect/Io/Timeout），
    // 立即 mark_core_down(15s) → 其他 13 个 kind 到这里就 bail。
    // 不管 bypass 与否 —— bypass 是为了绕过 per-kind cooldown，
    // 但 global cooldown 是为了防止 retry storm（更高级别的熔断）。
    if core_in_cooldown() {
        return Err(format!("core unreachable (global 熔断)"));
    }
    // Per-kind cooldown bail — save CPU and disk I/O for THIS kind only.
    if !bypass_cooldown && kind_in_cooldown(kind) {
        return Err(format!("core unreachable ({kind:?} cooldown)"));
    }

    const DELAYS_MS: [u64; 5] = [500, 1_000, 2_000, 4_000, 8_000];

    for attempt in 0..=DELAYS_MS.len() {
        let (json, n) = match snapshot(st, kind).await {
            Ok(v) => v,
            Err(e) => {
                tracing::warn!(kind = kind.name(), attempt, error = %e, "sync snapshot failed");
                // ★ snapshot 失败（DB pool timed out 等）在 attempt==0 时也立即熔断。
                // 因为 push_all(bypass=true) 14 并发 push_kind 会把 DB pool 瞬间耗尽，
                // 导致所有 kind 都 pool timed out —— 这就是 retry storm 的连锁反应。
                if attempt == 0 {
                    mark_core_down("snapshot failed (DB)");
                    return Err(format!("sync snapshot 失败（全局熔断）: {e}"));
                }
                if attempt == DELAYS_MS.len() {
                    return Err(e);
                }
                tokio::time::sleep(std::time::Duration::from_millis(DELAYS_MS[attempt])).await;
                continue;
            }
        };

        // ★ Dirty-only check：新快照 hash == 上次成功 push 的 hash → 跳过
        // bypass_cooldown=true 也需要这个检查 —— 即便是 HELLO 全推，
        // 如果 DB 没变过（Web 没重启过），也不需要再推一遍。
        let h = json_hash(&json);
        let already_pushed = kind_hashes().lock().unwrap()
            .get(&kind).copied() == Some(h);
        if already_pushed {
            tracing::debug!(kind = kind.name(), count = n,
                "dirty-only: skip (hash unchanged)");
            return Ok(());
        }

        let r = match kind {
            Kind::Extensions    => st.core.reload_extensions(&json).await,
            Kind::Trunks        => st.core.reload_trunks(&json).await,
            Kind::DialplanRules => st.core.reload_dialplan_rules(&json).await,
            Kind::SipProfiles   => st.core.reload_sip_profiles(&json).await,
            Kind::Queues        => st.core.reload_queues(&json).await,
            Kind::ConferenceRooms => st.core.reload_conferences(&json).await,
            Kind::SecurityBlacklist => st.core.reload_security_blacklist(&json).await,
            Kind::Gateways          => st.core.reload_gateways(&json).await,
            Kind::HaGroups          => st.core.reload_ha_groups(&json).await,
            Kind::IvrMenus          => st.core.reload_ivr_menus(&json).await,
            Kind::RouteGroups       => st.core.reload_route_groups(&json).await,
            Kind::Rates             => st.core.reload_rates(&json).await,
            Kind::Accounts          => st.core.reload_accounts(&json).await,
            Kind::RatePlans         => st.core.reload_rate_plans(&json).await,
            Kind::RatePlanEntries   => st.core.reload_rate_plan_entries(&json).await,
        };
        match r {
            Ok(()) => {
                // ★ 成功后清全局熔断 —— C 活了，后续 push 立即恢复
                clear_core_down();
                kind_hashes().lock().unwrap().insert(kind, h);
                tracing::info!(kind = kind.name(), count = n, attempt, "pushed to core");
                clear_kind_cooldown(kind);
                return Ok(());
            }
            Err(e) => {
                // ★ Global cooldown on attempt==0 hard error —— 不管 bypass 与否！
                // bypass=true 的原意是绕过 per-kind cooldown（extensions 大 payload
                // 可能临时 framing overflow），但 retry storm 是更高级别的熔断需求。
                // attempt==0 硬故障：14 并发 push_kind 里第一个触发熔断 → 剩下 13 个
                // 下次循环入口 core_in_cooldown() 就 bail，不会继续 retry。
                if attempt == 0 {
                    let reason = match &e {
                        CoreError::Connect(_)     => "connect refused",
                        CoreError::CoreRejected(_)=> "command rejected",
                        CoreError::Timeout        => "timeout",
                        CoreError::Io(_)          => "io error",
                        CoreError::NotFound(_)    => "notfound (unexpected for reload)",
                        CoreError::Protocol(_)   => "protocol error",
                        CoreError::Unsupported(_)=> "unsupported",
                    };
                    // 硬故障 → 全局熔断（C 链路断了，retry 没用）
                    if is_core_hard_error(&e) {
                        mark_core_down(reason);
                    }
                    if !bypass_cooldown {
                        tracing::warn!(kind = kind.name(), error = ?e,
                            "kind reload failed ({reason}) — entering 15s per-kind cooldown");
                        mark_kind_down(kind);
                    }
                    return Err(format!("core channel broken ({reason}): {e:?}"));
                }
                tracing::warn!(kind = kind.name(), attempt, error = ?e, "reload cmd failed");
                if attempt == DELAYS_MS.len() {
                    return Err(format!("reload failed after retries: {e:?}"));
                }
                tokio::time::sleep(std::time::Duration::from_millis(DELAYS_MS[attempt])).await;
            }
        }
    }
    unreachable!()
}

/// 单飞标志：同一次重连会从两条路径各触发一次 push_all
/// （cmd 首帧记录 peer path 后一次 + 随后 FT_HELLO 的 on_hello 一次），
/// 并发跑两轮会让 14 kinds 各被推两遍（extensions 大表时双倍耗时/双倍 DB 快照）。
static PUSH_ALL_RUNNING: AtomicBool = AtomicBool::new(false);

/// Full push —— 14 kinds **并发**发送。
///
/// 为什么必须并发：C 侧 recv_cmd_once 是单线程 poll 循环，所有 CMD_REQ 串行处理
/// （extensions.reload 90K entries 实测 ~41s，其他 kinds 毫秒级）。如果 Web 串行发，
/// 第一个 extensions 会 60s timeout 才返回（成功），但后续 13 种在 Rust 侧各自独立
/// timeout（旧 2s 不够），先超时放弃。并发 send 让 14 个 datagram 同时进 C 侧
/// kernel queue，单线程 poll 串行处理后，所有 RSP 在 extensions 完后密集返回。
///
/// 每种 kind 内部仍保留独立的 retry backoff (500ms→8s) 和 per-kind cooldown 逻辑。
pub async fn push_all<C: CoreApi + Clone + Send + Sync + 'static>(st: Arc<AppState<C>>) {
    /* 已有 full push 在跑 → 直接跳过；它覆盖的是同一份 DB 快照。 */
    if PUSH_ALL_RUNNING.swap(true, Ordering::AcqRel) {
        tracing::info!("full config push already running — skip duplicate");
        return;
    }
    struct RunningGuard;
    impl Drop for RunningGuard {
        fn drop(&mut self) { PUSH_ALL_RUNNING.store(false, Ordering::Release); }
    }
    let _running = RunningGuard;

    tracing::info!("full config push begin (concurrent x{})", Kind::ALL.len());

    // 每种 kind spawn 独立 task —— 14 种同时 sendto C 侧 kernel queue
    let mut handles: Vec<(Kind, tokio::task::JoinHandle<Result<(), String>>)> = Vec::new();
    for kind in Kind::ALL {
        let st_clone = st.clone();
        let handle = tokio::spawn(async move {
            push_kind(&st_clone, kind, true).await  // bypass cooldown — C 连接最高优先级
        });
        handles.push((kind, handle));
    }

    let mut failed = Vec::new();
    for (kind, handle) in handles {
        match handle.await {
            Ok(Ok(())) => {},
            Ok(Err(e)) => {
                tracing::error!(kind = kind.name(), error = %e, "full push kind failed");
                failed.push(kind.name().to_string());
            }
            Err(join_err) => {
                tracing::error!(kind = kind.name(), error = %join_err, "push task panicked");
                failed.push(kind.name().to_string());
            }
        }
    }
    if failed.is_empty() {
        tracing::info!("full config push done");
    } else {
        tracing::error!(kinds = ?failed, "full config push finished with failures");
    }
}

/// UDS HELLO entry point: core connects/reconnects → 清空所有 dirty hash（C 重启后
/// 内存是空的，必须重新推）→ 全量 push（background task, does not block HELLO_ACK）.
pub fn on_hello<C: CoreApi + Clone + Send + Sync + 'static>(st: Arc<AppState<C>>) {
    mark_all_dirty();   // C 重启 → 强制所有 kind 重新推
    tokio::spawn(async move {
        push_all(st).await;
    });
}

// ---------------------------------------------------------------------------
// Single-kind push after CRUD save (S5): 300ms debounce + merge same-kind tasks
// ---------------------------------------------------------------------------

type GateMap = Mutex<HashMap<Kind, tokio::task::JoinHandle<()>>>;

fn gates() -> &'static GateMap {
    static GATES: OnceLock<GateMap> = OnceLock::new();
    GATES.get_or_init(|| Mutex::new(HashMap::new()))
}

/// Called after CRUD succeeds: schedule a single-kind push.
///
/// Debounce: the task sleeps 300ms first to merge consecutive modifications within the
/// window (after waking up, the DB snapshot already contains all of them).
/// Merge: if there is already a pending/running task for the same kind, skip — that
/// task will cover this change.
pub fn spawn_push<C: CoreApi + Clone + Send + Sync + 'static>(
    st: Arc<AppState<C>>,
    kind: Kind,
) {
    let mut g = gates().lock().unwrap();
    if let Some(h) = g.get(&kind) {
        if !h.is_finished() {
            return; // Already a pending push, will cover this change
        }
    }
    let h = tokio::spawn(async move {
        tokio::time::sleep(std::time::Duration::from_millis(300)).await;
        if let Err(e) = push_kind(&st, kind, false).await {
            tracing::error!(kind = kind.name(), error = %e, "spawned push failed");
        }
    });
    g.insert(kind, h);
}

// ---------------------------------------------------------------------------
// Periodic full re-push (HA dual-node config consistency guarantee)
// ---------------------------------------------------------------------------

/// Every 60 seconds, full re-push five kinds of config to the local nsbcd.
///
/// Why this is needed: CRUD pushes (spawn_push) only happen on the Web instance that
/// handled that HTTP request — in a dual-node deployment VIP traffic only goes to one,
/// the other's nsbcd only ever gets the HELLO snapshot, so runtime config changes never
/// reach it. After failover it would serve with stale profile / dialplan rules /
/// extension table. This also covers the "Web restart while core did not (no new HELLO)"
/// timing scenario.
///
/// Idempotent: C-side reload does whole-table RCU atomic replace, repeated pushes have
/// no side effects; also harmless in single-node deployments. Success is silent
/// (avoid per-minute log spam); failures are WARN and retried next cycle. Interval
/// hardcoded at 60s, no config knob introduced.
pub fn spawn_periodic_push<C: CoreApi + Clone + Send + Sync + 'static>(
    st: Arc<AppState<C>>,
) {
    tokio::spawn(async move {
        // interval's first tick completes immediately: push full set once at startup
        let mut tick = tokio::time::interval(std::time::Duration::from_secs(60));
        tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);
        loop {
            tick.tick().await;
            for kind in Kind::ALL {
                if let Err(e) = push_kind(&st, kind, false).await {
                    // Cooldown bail is noisy when core is down — debug only.
                    // Real push failures (attempted and failed) stay WARN.
                    let is_cooldown = e.contains("cooldown") || e.contains("channel broken");
                    if is_cooldown {
                        tracing::debug!(kind = kind.name(), error = %e, "periodic push skipped (cooldown)");
                    } else {
                        tracing::warn!(kind = kind.name(), error = %e, "periodic push failed");
                    }
                }
            }
        }
    });
}
