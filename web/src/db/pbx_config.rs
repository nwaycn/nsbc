//! 路由、拨号规则、AI 后端、HA 组、时间组、队列、IVR、SIP Profile 与租户 CRUD（从 db/mod.rs 拆出）。

use super::dialect::{
    bool_i64, default_1, default_10, default_3, default_internal, default_true, fix_ph,
    json_text_as_value, strip_returning,
};
use super::Db;

// ---------- dialplan_rules + routes CRUD（REQ-WEB-016 / REQ-PBX-DP-001）----------

/// Route policy group (corresponds to C side route_group_t — route selection policy container).
/// A route may associate with multiple trunks (via trunk.gateway_name or an independent join table —
/// currently using gateway_name string association; will decide at compile time later whether to add a route_trunks join table).
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct Route {
    pub id:            i64,
    pub name:          String,
    pub strategy:       String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:       i64,
    pub description:   String,
    pub created_at:    String,
    pub updated_at:    String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RouteCreate {
    pub name:          String,
    #[serde(default = "default_priority")]
    pub strategy:       String,
    #[serde(default = "default_true")]
    pub enabled:       bool,
    #[serde(default)]
    pub description:   String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RouteUpdate {
    pub name:          Option<String>,
    pub strategy:       Option<String>,
    pub enabled:       Option<bool>,
    pub description:   Option<String>,
}

/// Extension/DID/outbound rule (corresponds to C side dp_rule).
/// - layer: "ext" extension internal call / "biz" enterprise business number / "out" outbound route
/// - match_expr: called/calling pattern ("2000" / "100[0-9]" / "_44XXX" etc., pm_pattern_t matching)
/// - target: out layer = route/trunk name; ext/biz layer = extension number/IVR/queue
/// - action: JSON {"clip":"...", "clir":true, "record":true, "emergency":false, ...}
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct DialplanRule {
    pub id:         i64,
    pub tenant_id:  i64,
    pub name:       String,
    pub layer:          String,
    /* §15 new: forced partition key + per-rule IP admission */
    pub profile_name:   String,  /* DEFAULT 'internal' */
    pub src_ip_cidr:    String,  /* DEFAULT '0.0.0.0/0' — default open, per-rule tighten in UI */
    pub match_expr:     String,
    pub caller_match:   String,
    pub prio:           i64,
    pub strip:          i64,
    pub target:         String,
    pub rec_action:     i64,  /* 0=none 1=start 2=stop — C side dp_execute carries independently per rule */
    pub rec_path_template: String,  /* optional path template, empty=default yyyymmdd/callid_mix_seq.wav */
    pub rec_fmt:        String,  /* §19 规则级录音格式：''=全局默认 wav/mp3/opus/mp4 */
    /* IMS force-override 三态字段：0=inherit 1=force on 2=force off */
    pub force_prack:       i64,
    pub force_precondition: i64,
    pub force_timer:       i64,
    pub force_gruu:        i64,
    /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override（秒，0=不限/走全局） */
    pub sched_hangup_s:           i64,
    pub originate_call_timeout_s: i64,
    /* 计费配置（每个呼叫规则都要计费）：呼出账户 + 费率组 + 可选的具体费率明细 */
    pub billing_account:          String,
    pub rate_plan_id:             i64,
    #[serde(default)]
    pub rate_entry_id:            i64,
    #[serde(with = "json_text_as_value")]
    pub action_json:    String,
    /* REQ-DP-APP-001: Application chain JSON array — pushed to C side dp_json_parse_one on reload.
     * DB 存 JSON 文本（TEXT 列），但 serde 序列化时要还原成真正的 JSON array/object 节点，
     * 不能把 String 原样序列化成带引号的字符串（会让 C 端 cJSON_IsArray 返回 false）。 */
    #[serde(with = "json_text_as_value")]
    pub app_chain:      String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:        i64,
    pub description:    String,
    pub created_at:     String,
    pub updated_at:     String,
}

#[derive(Debug, Clone, serde::Deserialize)]
pub struct DialplanRuleCreate {
    pub tenant_id:  i64,
    pub name:       String,
    /* §15: layer kept but deprecated, auto-inferred from target prefix — no longer required from frontend */
    #[serde(default = "default_ext")]
    pub layer:          String,
    /* §15 new: default 'internal' and RFC1918 intranet subnets, backward-compatible with old API callers */
    #[serde(default = "default_internal")]
    pub profile_name:   String,
    #[serde(default = "default_rfc1918")]
    pub src_ip_cidr:    String,
    pub match_expr:     String,
    #[serde(default)]
    pub caller_match:   String,
    #[serde(default = "default_1")]
    pub prio:           i64,
    #[serde(default)]
    pub strip:          i64,
    pub target:         String,
    #[serde(default)]
    pub rec_action:     i64,  /* 0=none 1=start 2=stop */
    #[serde(default)]
    pub rec_path_template: String,  /* optional path template, empty=system default */
    #[serde(default)]
    pub rec_fmt:        String,  /* §19 规则级录音格式：''=全局默认 */
    /* IMS force-override 三态字段，default 0 = inherit */
    #[serde(default)]
    pub force_prack:       i64,
    #[serde(default)]
    pub force_precondition: i64,
    #[serde(default)]
    pub force_timer:       i64,
    #[serde(default)]
    pub force_gruu:        i64,
    /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override（秒，0=不限/走全局） */
    #[serde(default)]
    pub sched_hangup_s:           i64,
    #[serde(default)]
    pub originate_call_timeout_s: i64,
    /* 计费配置（每个呼叫规则都要计费） */
    #[serde(default)]
    pub billing_account:          String,
    #[serde(default)]
    pub rate_plan_id:             i64,
    /* 规则上手动选定的具体费率明细（rate_plan_entries.id）；0 = 按组内最长前缀匹配 */
    #[serde(default)]
    pub rate_entry_id:            i64,
    #[serde(default = "default_empty_json")]
    pub action_json:    String,
    /* REQ-DP-APP-001: default empty array (skip when no app_chain) */
    #[serde(default = "default_empty_array")]
    pub app_chain:      String,
    #[serde(default = "default_true")]
    pub enabled:        bool,
    #[serde(default)]
    pub description:    String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
pub struct DialplanRuleUpdate {
    pub tenant_id:  Option<i64>,
    pub name:       Option<String>,
    pub layer:      Option<String>,
    /* §15 new: updates allowed */
    pub profile_name:   Option<String>,
    pub src_ip_cidr:    Option<String>,
    pub match_expr:     Option<String>,
    pub caller_match:   Option<String>,
    pub prio:           Option<i64>,
    pub strip:          Option<i64>,
    pub target:         Option<String>,
    pub rec_action:     Option<i64>,  /* 0=none 1=start 2=stop */
    pub rec_path_template: Option<String>,  /* optional path template */
    pub rec_fmt:        Option<String>,  /* §19 规则级录音格式：''=全局默认 */
    /* IMS force-override 三态字段 */
    pub force_prack:       Option<i64>,
    pub force_precondition: Option<i64>,
    pub force_timer:       Option<i64>,
    pub force_gruu:        Option<i64>,
    /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override */
    pub sched_hangup_s:           Option<i64>,
    pub originate_call_timeout_s: Option<i64>,
    /* 计费配置（每个呼叫规则都要计费） */
    pub billing_account:          Option<String>,
    pub rate_plan_id:             Option<i64>,
    pub rate_entry_id:            Option<i64>,
    pub action_json:    Option<String>,
    /* REQ-DP-APP-001 */
    pub app_chain:      Option<String>,
    pub enabled:        Option<bool>,
    pub description:    Option<String>,
}

// ===== ai_backends =====  (2026-11-19 NEW)

#[derive(Clone, Debug, Default, sqlx::FromRow, serde::Serialize)]
pub struct AiBackend {
    pub id: i64,
    pub name: String,
    pub description: Option<String>,

    pub nsb_web_url: String,
    pub nsb_web_token: Option<String>,
    pub transport: String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub insecure: i64,

    pub llm_provider: String,
    pub llm_api_key: Option<String>,
    pub llm_model: Option<String>,
    pub llm_endpoint: Option<String>,

    pub asr_provider: String,
    pub asr_addr: Option<String>,

    pub tts_provider: String,
    pub tts_addr: Option<String>,

    pub transfer_dest: Option<String>,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub barge_in: i64,
    pub vad_threshold: Option<String>,
    pub vad_mode: String,
    pub record_dir: Option<String>,

    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled: i64,
    pub updated_at: String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
pub struct AiBackendCreate {
    pub name: String,
    #[serde(default)]
    pub description: Option<String>,

    #[serde(default = "default_https_url")]
    pub nsb_web_url: String,
    #[serde(default)]
    pub nsb_web_token: Option<String>,
    #[serde(default = "default_https")]
    pub transport: String,
    #[serde(default)]
    pub insecure: bool,

    #[serde(default = "default_mock")]
    pub llm_provider: String,
    #[serde(default)]
    pub llm_api_key: Option<String>,
    #[serde(default = "default_gpt_model")]
    pub llm_model: Option<String>,
    #[serde(default)]
    pub llm_endpoint: Option<String>,

    #[serde(default = "default_nway")]
    pub asr_provider: String,
    #[serde(default = "default_asr_addr")]
    pub asr_addr: Option<String>,

    #[serde(default = "default_nway")]
    pub tts_provider: String,
    #[serde(default = "default_tts_addr")]
    pub tts_addr: Option<String>,

    #[serde(default)]
    pub transfer_dest: Option<String>,
    #[serde(default = "default_true")]
    pub barge_in: bool,
    #[serde(default = "default_vad")]
    pub vad_threshold: Option<String>,
    #[serde(default = "default_vad_mode")]
    pub vad_mode: String,
    #[serde(default = "default_record_dir")]
    pub record_dir: Option<String>,

    #[serde(default = "default_true")]
    pub enabled: bool,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
pub struct AiBackendUpdate {
    pub name: Option<String>,
    pub description: Option<String>,

    pub nsb_web_url: Option<String>,
    pub nsb_web_token: Option<String>,
    pub transport: Option<String>,
    pub insecure: Option<bool>,

    pub llm_provider: Option<String>,
    pub llm_api_key: Option<String>,
    pub llm_model: Option<String>,
    pub llm_endpoint: Option<String>,

    pub asr_provider: Option<String>,
    pub asr_addr: Option<String>,

    pub tts_provider: Option<String>,
    pub tts_addr: Option<String>,

    pub transfer_dest: Option<String>,
    pub barge_in: Option<bool>,
    pub vad_threshold: Option<String>,
    pub vad_mode: Option<String>,
    pub record_dir: Option<String>,

    pub enabled: Option<bool>,
}

fn default_https_url() -> String { "https://127.0.0.1:443".to_string() }
fn default_https() -> String { "https".to_string() }
fn default_mock() -> String { "mock".to_string() }
fn default_gpt_model() -> Option<String> { Some("gpt-4o-mini".to_string()) }
fn default_nway() -> String { "nway".to_string() }
fn default_asr_addr() -> Option<String> { Some("127.0.0.1:8089".to_string()) }
fn default_tts_addr() -> Option<String> { Some("127.0.0.1:8090".to_string()) }
fn default_vad() -> Option<String> { Some("default".to_string()) }
fn default_vad_mode() -> String { "external".to_string() }
fn default_record_dir() -> Option<String> { Some("records".to_string()) }

fn default_priority() -> String { "priority".to_string() }
fn default_empty_json() -> String { "{}".to_string() }
fn default_ivr_entry() -> String { "main".to_string() }
fn default_ivr_nodes_json() -> String {
    r#"[{"name":"main","prompt":"","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,"choices":[],"timeout_action":{"act":"hangup","arg":""},"invalid_action":{"act":"hangup","arg":""}}]"#.to_string()
}
fn default_one() -> i64 { 1 }
fn default_empty_array() -> String { "[]".to_string() }
/* §15 RFC1918 intranet subnets (default IP admission, toll fraud prevention) */
/* 默认放行所有源 IP。安全边界在 auth/profile 层，CIDR 仅做额外闸门。 */
const RFC1918_CIDR_DEFAULT: &str = "0.0.0.0/0";
fn default_ext() -> String { "ext".to_string() }
/* default_internal() already defined at L2633 */
/* §15 RFC1918 intranet subnets default IP admission (toll fraud prevention) */
fn default_rfc1918() -> String { RFC1918_CIDR_DEFAULT.to_string() }

// ---------- ha_groups CRUD (对齐 conf/ha配置.md 双机主备 Active-Standby 模型) ----------

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct HaGroup {
    pub id:                     i64,
    pub name:                   String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:                i64,
    pub peer:                   String,
    pub heartbeat_ms:           i64,
    pub failover_ms:            i64,
    pub priority:               i64,
    pub evlag_warn_ms:          i64,
    pub evlag_fail_ms:          i64,
    pub cpu_warn_pct:           i64,
    pub cpu_fail_pct:           i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub replica_enabled:        i64,
    pub replica_port:           i64,
    pub replica_ring_cap:       i64,
    pub replica_payload_max:    i64,
    pub replica_lag_warn:       i64,
    pub replica_full_resync_interval: i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub bfd_enabled:            i64,
    pub bfd_local_disc:         i64,
    pub bfd_tx_interval:        i64,
    pub bfd_rx_interval:        i64,
    pub bfd_detect_mult:        i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub hitless_enabled:        i64,
    pub hitless_shm_prefix:     String,
    pub hitless_freeze_ms:      i64,
    pub hitless_timeout_ms:     i64,
    pub state:                  String,
    pub description:            String,
    pub created_at:             String,
    pub updated_at:             String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct HaGroupCreate {
    pub name:             String,
    #[serde(default)]
    pub enabled:          bool,
    #[serde(default)]
    pub peer:             String,
    #[serde(default = "default_500")]
    pub heartbeat_ms:     i64,
    #[serde(default = "default_3000")]
    pub failover_ms:      i64,
    #[serde(default = "default_100")]
    pub priority:         i64,
    #[serde(default = "default_evlag_warn")]
    pub evlag_warn_ms:    i64,
    #[serde(default = "default_evlag_fail")]
    pub evlag_fail_ms:    i64,
    #[serde(default = "default_cpu_warn")]
    pub cpu_warn_pct:     i64,
    #[serde(default = "default_cpu_fail")]
    pub cpu_fail_pct:     i64,
    #[serde(default)]
    pub replica_enabled:  bool,
    #[serde(default = "default_5071")]
    pub replica_port:     i64,
    #[serde(default = "default_8192")]
    pub replica_ring_cap: i64,
    #[serde(default = "default_payload_max")]
    pub replica_payload_max: i64,
    #[serde(default = "default_10000")]
    pub replica_lag_warn: i64,
    #[serde(default)]
    pub replica_full_resync_interval: i64,
    #[serde(default)]
    pub bfd_enabled:      bool,
    #[serde(default = "default_ha_disc")]
    pub bfd_local_disc:   i64,
    #[serde(default = "default_ha_tx")]
    pub bfd_tx_interval:  i64,
    #[serde(default = "default_ha_rx")]
    pub bfd_rx_interval:  i64,
    #[serde(default = "default_ha_mult")]
    pub bfd_detect_mult:  i64,
    #[serde(default)]
    pub hitless_enabled:  bool,
    #[serde(default = "default_shm_prefix")]
    pub hitless_shm_prefix: String,
    #[serde(default = "default_ha_freeze")]
    pub hitless_freeze_ms:   i64,
    #[serde(default = "default_ha_timeout")]
    pub hitless_timeout_ms:  i64,
    #[serde(default = "default_standby")]
    pub state:            String,
    #[serde(default)]
    pub description:      String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct HaGroupUpdate {
    pub enabled:           Option<bool>,
    pub peer:              Option<String>,
    pub heartbeat_ms:      Option<i64>,
    pub failover_ms:       Option<i64>,
    pub priority:          Option<i64>,
    pub evlag_warn_ms:     Option<i64>,
    pub evlag_fail_ms:     Option<i64>,
    pub cpu_warn_pct:      Option<i64>,
    pub cpu_fail_pct:      Option<i64>,
    pub replica_enabled:   Option<bool>,
    pub replica_port:      Option<i64>,
    pub replica_ring_cap:  Option<i64>,
    pub replica_payload_max: Option<i64>,
    pub replica_lag_warn:  Option<i64>,
    pub replica_full_resync_interval: Option<i64>,
    pub bfd_enabled:       Option<bool>,
    pub bfd_local_disc:    Option<i64>,
    pub bfd_tx_interval:   Option<i64>,
    pub bfd_rx_interval:   Option<i64>,
    pub bfd_detect_mult:   Option<i64>,
    pub hitless_enabled:   Option<bool>,
    pub hitless_shm_prefix: Option<String>,
    pub hitless_freeze_ms:    Option<i64>,
    pub hitless_timeout_ms:   Option<i64>,
    pub state:             Option<String>,
    pub description:       Option<String>,
}

fn default_evlag_warn() -> i64 { 200 }
fn default_evlag_fail() -> i64 { 1000 }
fn default_cpu_warn() -> i64 { 80 }
fn default_cpu_fail() -> i64 { 95 }
fn default_payload_max() -> i64 { 4096 }
fn default_ha_rx() -> i64 { 200 }
fn default_shm_prefix() -> String { "nsbc_ha_".to_string() }

fn default_500() -> i64 { 500 }
fn default_3000() -> i64 { 3000 }
fn default_100() -> i64 { 100 }
fn default_5071() -> i64 { 5071 }
fn default_8192() -> i64 { 8192 }
fn default_10000() -> i64 { 10000 }
fn default_ha_disc() -> i64 { 1 }
fn default_ha_tx() -> i64 { 200 }
fn default_ha_mult() -> i64 { 3 }
fn default_ha_freeze() -> i64 { 1000 }
fn default_ha_timeout() -> i64 { 10000 }
fn default_standby() -> String { "standby".to_string() }

// ---------- time_groups CRUD ----------

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct TimeGroup {
    pub id:          i64,
    pub name:        String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:     i64,
    pub time_ranges: String,
    pub fallback_to: String,
    pub description: String,
    pub created_at:  String,
    pub updated_at:  String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TimeGroupCreate {
    pub name:         String,
    #[serde(default = "default_true")]
    pub enabled:      bool,
    #[serde(default = "default_empty_json")]
    pub time_ranges:  String,
    #[serde(default)]
    pub fallback_to:  String,
    #[serde(default)]
    pub description:  String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TimeGroupUpdate {
    pub enabled:      Option<bool>,
    pub time_ranges:  Option<String>,
    pub fallback_to:  Option<String>,
    pub description:  Option<String>,
}

// ---------- queues CRUD ----------

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct Queue {
    pub id:            i64,
    pub tenant_id:     i64,
    pub name:          String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:       i64,
    pub ring_strategy: String,
    pub max_wait_sec:  i64,
    pub wrap_time_s:   i64,
    pub require_skill: String,
    pub overflow:      String,
    pub moh_sound:     String,
    pub members_json:  String,
    pub description:   String,
    pub created_at:    String,
    pub updated_at:    String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct QueueCreate {
    pub tenant_id:     i64,
    pub name:            String,
    #[serde(default = "default_true")]
    pub enabled:         bool,
    #[serde(default = "default_ringall")]
    pub ring_strategy:   String,
    #[serde(default = "default_600")]
    pub max_wait_sec:    i64,
    #[serde(default = "default_30")]
    pub wrap_time_s:     i64,
    #[serde(default)]
    pub require_skill:   String,
    #[serde(default)]
    pub overflow:        String,
    #[serde(default = "default_moh")]
    pub moh_sound:       String,
    #[serde(default = "default_empty_json")]
    pub members_json:    String,
    #[serde(default)]
    pub description:     String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct QueueUpdate {
    pub tenant_id:       Option<i64>,
    pub name:            Option<String>,
    pub enabled:         Option<bool>,
    pub ring_strategy:   Option<String>,
    pub max_wait_sec:    Option<i64>,
    pub wrap_time_s:     Option<i64>,
    pub require_skill:   Option<String>,
    pub overflow:        Option<String>,
    pub moh_sound:       Option<String>,
    pub members_json:    Option<String>,
    pub description:     Option<String>,
}

fn default_ringall() -> String { "ringall".to_string() }
fn default_600() -> i64 { 600 }
fn default_30() -> i64 { 30 }
fn default_moh() -> String { "default".to_string() }

// ---------- conference_rooms CRUD（会议室）----------
// 字段与 C 侧 conf_room_t / conf_rooms_reload_json 的 JSON key 保持一致（snake_case）。

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct ConferenceRoom {
    pub id:                  i64,
    pub tenant_id:           i64,
    pub name:                String,
    pub profile:             String,
    pub pin:                 String,
    pub mod_pin:             String,
    pub max_members:         i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub announce_join_leave: i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub record_enabled:      i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub locked:              i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub wait_for_moderator:  i64,
    pub mix_mode:            i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub video:               i64,
    pub video_mode:          String,
    pub audio_codecs:        String,
    // 会议管理面补充字段（enabled 用 bool_i64 序列化，前端 el-switch 才能直接绑定）
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:             i64,
    pub display_name:        String,
    pub layout:              String,
    pub video_codec:         String,
    pub welcome_sound:       String,
    pub moh_sound:           String,
    pub options_json:        String,
    pub created_at:          String,
    pub updated_at:          String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct ConferenceRoomCreate {
    pub tenant_id:           i64,
    pub name:                String,
    #[serde(default = "default_conf_profile")]
    pub profile:             String,
    #[serde(default)]
    pub pin:                 String,
    #[serde(default)]
    pub mod_pin:             String,
    #[serde(default = "default_conf_max_members")]
    pub max_members:         i64,
    #[serde(default)]
    pub announce_join_leave: bool,
    #[serde(default)]
    pub record_enabled:      bool,
    #[serde(default)]
    pub locked:              bool,
    #[serde(default)]
    pub wait_for_moderator:  bool,
    #[serde(default)]
    pub mix_mode:            i64,
    #[serde(default)]
    pub video:               bool,
    #[serde(default = "default_conf_video_mode")]
    pub video_mode:          String,
    #[serde(default = "default_conf_codecs")]
    pub audio_codecs:        String,
    #[serde(default = "default_true")]
    pub enabled:             bool,
    #[serde(default)]
    pub display_name:        String,
    #[serde(default = "default_conf_layout")]
    pub layout:              String,
    #[serde(default = "default_conf_video_codec")]
    pub video_codec:         String,
    #[serde(default)]
    pub welcome_sound:       String,
    #[serde(default)]
    pub moh_sound:           String,
    #[serde(default = "default_empty_json")]
    pub options_json:        String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct ConferenceRoomUpdate {
    pub tenant_id:           Option<i64>,
    pub name:                Option<String>,
    pub profile:             Option<String>,
    pub pin:                 Option<String>,
    pub mod_pin:             Option<String>,
    pub max_members:         Option<i64>,
    pub announce_join_leave: Option<bool>,
    pub record_enabled:      Option<bool>,
    pub locked:              Option<bool>,
    pub wait_for_moderator:  Option<bool>,
    pub mix_mode:            Option<i64>,
    pub video:               Option<bool>,
    pub video_mode:          Option<String>,
    pub audio_codecs:        Option<String>,
    pub enabled:             Option<bool>,
    pub display_name:        Option<String>,
    pub layout:              Option<String>,
    pub video_codec:         Option<String>,
    pub welcome_sound:       Option<String>,
    pub moh_sound:           Option<String>,
    pub options_json:        Option<String>,
}

fn default_conf_profile() -> String { "default".to_string() }
fn default_conf_max_members() -> i64 { 32 }
fn default_conf_video_mode() -> String { "sfu".to_string() }
fn default_conf_codecs() -> String { "PCMA,PCMU".to_string() }
fn default_conf_layout() -> String { "grid-2x2".to_string() }
fn default_conf_video_codec() -> String { "h264".to_string() }

// ---------- ivr_menus CRUD ----------

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct IvrMenu {
    pub id:             i64,
    pub tenant_id:      i64,
    pub name:           String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:        i64,
    pub entry_node:     String,
    pub nodes_json:     String,
    pub prompt_audio:   String,
    pub invalid_audio:  String,
    pub timeout_sec:    i64,
    pub max_attempts:   i64,
    pub options_json:   String,
    pub timeout_target: String,
    pub invalid_target: String,
    pub description:    String,
    pub created_at:     String,
    pub updated_at:     String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct IvrMenuCreate {
    #[serde(default = "default_one")]
    pub tenant_id:       i64,
    pub name:             String,
    #[serde(default = "default_true")]
    pub enabled:          bool,
    #[serde(default = "default_ivr_entry")]
    pub entry_node:       String,
    #[serde(default = "default_ivr_nodes_json")]
    pub nodes_json:       String,
    #[serde(default)]
    pub prompt_audio:     String,
    #[serde(default)]
    pub invalid_audio:    String,
    #[serde(default = "default_10")]
    pub timeout_sec:      i64,
    #[serde(default = "default_3")]
    pub max_attempts:     i64,
    #[serde(default = "default_empty_json")]
    pub options_json:     String,
    #[serde(default)]
    pub timeout_target:   String,
    #[serde(default)]
    pub invalid_target:   String,
    #[serde(default)]
    pub description:      String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct IvrMenuUpdate {
    pub enabled:         Option<bool>,
    pub entry_node:      Option<String>,
    pub nodes_json:      Option<String>,
    pub prompt_audio:    Option<String>,
    pub invalid_audio:   Option<String>,
    pub timeout_sec:     Option<i64>,
    pub max_attempts:    Option<i64>,
    pub options_json:    Option<String>,
    pub timeout_target:  Option<String>,
    pub invalid_target:  Option<String>,
    pub description:     Option<String>,
}

/// SIP transport profile (multi-instance: each profile has independent socket/RTP/protocol characteristics).
/// Fields align 1:1 with C side src/include/sip_profile.h sip_profile_t.
#[derive(Clone, Debug, sqlx::FromRow, serde::Serialize, serde::Deserialize)]
pub struct SipProfile {
    pub id:              i64,
    pub name:            String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:         i64,
    pub sip_ip:          String,
    pub external_sip_ip: String,
    pub rtp_ip:          String,
    pub external_rtp_ip: String,
    pub sip_udp_port:    i64,
    pub sip_tcp_port:    i64,
    pub sip_tls_port:    i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_udp:      i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_tcp:      i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_tls:      i64,
    pub rtp_port_start:  i64,
    pub rtp_port_end:    i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_prack:    i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_update:   i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_t140:     i64,
    /* 3GPP IMS 协议特性开关（与 C 端 sip_profile_t 1:1 对齐） */
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_precondition: i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_timer:    i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_gruu:     i64,
    pub dtmf_mode:       String,
    pub realm:           String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub auth_calls:      i64,
    pub ip_whitelist:    String,
    pub ip_blacklist:    String,
    pub description:     String,
    pub created_at:      String,
    pub updated_at:      String,
}

#[derive(Clone, Debug, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SipProfileCreate {
    pub name:            String,
    pub enabled:         Option<bool>,
    pub sip_ip:          Option<String>,
    pub external_sip_ip: Option<String>,
    pub rtp_ip:          Option<String>,
    pub external_rtp_ip: Option<String>,
    pub sip_udp_port:    Option<i64>,
    pub sip_tcp_port:    Option<i64>,
    pub sip_tls_port:    Option<i64>,
    pub enable_udp:      Option<bool>,
    pub enable_tcp:      Option<bool>,
    pub enable_tls:      Option<bool>,
    pub rtp_port_start:  Option<i64>,
    pub rtp_port_end:    Option<i64>,
    pub enable_prack:    Option<bool>,
    pub enable_update:   Option<bool>,
    pub enable_t140:     Option<bool>,
    /* 3GPP IMS 协议特性开关（与 C 端 sip_profile_t 1:1 对齐） */
    pub enable_precondition: Option<bool>,
    pub enable_timer:    Option<bool>,
    pub enable_gruu:     Option<bool>,
    pub dtmf_mode:       Option<String>,
    pub realm:           Option<String>,
    pub auth_calls:      Option<bool>,
    pub ip_whitelist:    Option<String>,
    pub ip_blacklist:    Option<String>,
    pub description:     Option<String>,
}

#[derive(Clone, Debug, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SipProfileUpdate {
    pub name:            Option<String>,
    pub enabled:         Option<bool>,
    pub sip_ip:          Option<String>,
    pub external_sip_ip: Option<String>,
    pub rtp_ip:          Option<String>,
    pub external_rtp_ip: Option<String>,
    pub sip_udp_port:    Option<i64>,
    pub sip_tcp_port:    Option<i64>,
    pub sip_tls_port:    Option<i64>,
    pub enable_udp:      Option<bool>,
    pub enable_tcp:      Option<bool>,
    pub enable_tls:      Option<bool>,
    pub rtp_port_start:  Option<i64>,
    pub rtp_port_end:    Option<i64>,
    pub enable_prack:    Option<bool>,
    pub enable_update:   Option<bool>,
    pub enable_t140:     Option<bool>,
    /* 3GPP IMS 协议特性开关（与 C 端 sip_profile_t 1:1 对齐） */
    pub enable_precondition: Option<bool>,
    pub enable_timer:    Option<bool>,
    pub enable_gruu:     Option<bool>,
    pub dtmf_mode:       Option<String>,
    pub realm:           Option<String>,
    pub auth_calls:      Option<bool>,
    pub ip_whitelist:    Option<String>,
    pub ip_blacklist:    Option<String>,
    pub description:     Option<String>,
}


impl Db {
    // ===== routes =====

    pub async fn list_routes(
        &self, enabled: Option<bool>, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<Route>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(v) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if v { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM routes {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM routes {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, Route>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_route(&self, id: i64) -> Result<Option<Route>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, Route>(&fix_ph("SELECT * FROM routes WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_route(&self, c: RouteCreate) -> Result<Route, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let raw_sql = "INSERT INTO routes (name, strategy, enabled, description)
             VALUES ($1, $2, $3, $4) RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(&c.name).bind(&c.strategy).bind(c.enabled as i64).bind(&c.description)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM routes WHERE id = ?", backend);
            return sqlx::query_as::<_, Route>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, Route>(&sql)
        .bind(&c.name).bind(&c.strategy).bind(c.enabled as i64).bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_route(
        &self, id: i64, u: RouteUpdate,
    ) -> Result<Route, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(n) = u.name { idx += 1; sets.push(format!("name = ${idx}")); binds.push(n); }
        if let Some(s) = u.strategy { idx += 1; sets.push(format!("strategy = ${idx}")); binds.push(s); }
        if let Some(en) = u.enabled { idx += 1; sets.push(format!("enabled = ${idx}")); binds.push(if en { "1".into() } else { "0".into() }); }
        if let Some(d) = u.description { idx += 1; sets.push(format!("description = ${idx}")); binds.push(d); }

        if sets.is_empty() {
            return self.get_route(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match self.backend() { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let backend = self.backend();
        let raw_sql = format!("UPDATE routes SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if backend == "mysql" {
            // MySQL 不支持 UPDATE ... RETURNING：先执行再回读
            let sql = fix_ph(&strip_returning(&raw_sql), backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q.bind(id).execute(pool).await?;
            return self.get_route(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let sql = fix_ph(&raw_sql, backend);
        let mut q = sqlx::query_as::<_, Route>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_route(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM routes WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_routes(&self) -> Result<Vec<Route>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, Route>("SELECT * FROM routes WHERE enabled = 1 ORDER BY name")
            .fetch_all(pool).await
    }

    // ===== dialplan_rules =====

    pub async fn list_dialplan_rules(
        &self,
        tenant_id: Option<i64>,
        layer: Option<&str>,
        enabled: Option<bool>,
        keyword: Option<&str>,
        limit: i64,
        offset: i64,
    ) -> Result<(Vec<DialplanRule>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(t) = tenant_id {
            if t > 0 { idx += 1; clauses.push(format!("tenant_id = ${idx}")); binds.push(t.to_string()); }
        }
        if let Some(l) = layer { idx += 1; clauses.push(format!("layer = ${idx}")); binds.push(l.to_string()); }
        if let Some(en) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if en { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; let p1 = idx;
                idx += 1; let p2 = idx;
                idx += 1; let p3 = idx;
                clauses.push(format!("(profile_name LIKE ${p1} OR rule_name LIKE ${p2} OR pattern LIKE ${p3})"));
                for _ in 0..3 { binds.push(format!("%{}%", kw)); }
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM dialplan_rules {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);

        let l = idx + 1;
        let o = idx + 2;
        let rows_sql = fix_ph(&format!("SELECT * FROM dialplan_rules {where_sql} ORDER BY layer, prio, name LIMIT ${l} OFFSET ${o}"), backend);
        let mut q = sqlx::query_as::<_, DialplanRule>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_dialplan_rule(&self, id: i64) -> Result<Option<DialplanRule>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, DialplanRule>(&fix_ph("SELECT * FROM dialplan_rules WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_dialplan_rule(
        &self, c: DialplanRuleCreate,
    ) -> Result<DialplanRule, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let act = if c.action_json.is_empty() { "{}".to_string() } else { c.action_json };
        let ac = if c.app_chain.is_empty() { "[]".to_string() } else { c.app_chain };
        // 新建"出局"规则若没配计费账户，默认挂统一账户 default。
        // 只认明确指向中继/网关/路由的目标（trunk:/gateway:/route:），
        // 纯号码 / ${1} 变量 / extension:/local:/ivr:/queue:/conference: 均视为内部，不挂账户。
        let outbound_target = c.target.starts_with("trunk:")
            || c.target.starts_with("gateway:")
            || c.target.starts_with("route:");
        let bill_acct: String = if c.billing_account.trim().is_empty() && outbound_target {
            "default".to_string()
        } else {
            c.billing_account.clone()
        };
        let raw_sql = "INSERT INTO dialplan_rules
                (tenant_id, name, layer, profile_name, src_ip_cidr, match_expr, caller_match,
                 prio, strip, target, rec_action, rec_path_template, rec_fmt,
                 force_prack, force_precondition, force_timer, force_gruu,
                 sched_hangup_s, originate_call_timeout_s,
                 billing_account, rate_plan_id, rate_entry_id,
                 action_json, app_chain, enabled, description)
             VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, $17, $18, $19, $20, $21, $22, $23, $24, $25, $26)
             RETURNING *";
        if backend == "mysql" {
            let mut tx = pool.begin().await?;
            let exec_sql = fix_ph(&strip_returning(raw_sql), backend);
            sqlx::query(&exec_sql)
                .bind(c.tenant_id).bind(&c.name).bind(&c.layer).bind(&c.profile_name).bind(&c.src_ip_cidr)
                .bind(&c.match_expr).bind(&c.caller_match)
                .bind(c.prio).bind(c.strip).bind(&c.target).bind(c.rec_action).bind(&c.rec_path_template).bind(&c.rec_fmt)
                .bind(c.force_prack).bind(c.force_precondition).bind(c.force_timer).bind(c.force_gruu)
                .bind(c.sched_hangup_s).bind(c.originate_call_timeout_s)
                .bind(&bill_acct).bind(c.rate_plan_id).bind(c.rate_entry_id)
                .bind(&act).bind(&ac)
                .bind(c.enabled as i64).bind(&c.description)
                .execute(&mut *tx).await?;
            let id: i64 = sqlx::query_scalar("SELECT LAST_INSERT_ID()").fetch_one(&mut *tx).await?;
            let row = sqlx::query_as::<_, DialplanRule>(&fix_ph("SELECT * FROM dialplan_rules WHERE id = $1", backend))
                .bind(id).fetch_one(&mut *tx).await?;
            tx.commit().await?;
            Ok(row)
        } else {
            sqlx::query_as::<_, DialplanRule>(&fix_ph(raw_sql, backend))
                .bind(c.tenant_id).bind(&c.name).bind(&c.layer).bind(&c.profile_name).bind(&c.src_ip_cidr)
                .bind(&c.match_expr).bind(&c.caller_match)
                .bind(c.prio).bind(c.strip).bind(&c.target).bind(c.rec_action).bind(&c.rec_path_template).bind(&c.rec_fmt)
                .bind(c.force_prack).bind(c.force_precondition).bind(c.force_timer).bind(c.force_gruu)
                .bind(c.sched_hangup_s).bind(c.originate_call_timeout_s)
                .bind(&bill_acct).bind(c.rate_plan_id).bind(c.rate_entry_id)
                .bind(&act).bind(&ac)
                .bind(c.enabled as i64).bind(&c.description)
                .fetch_one(pool).await
        }
    }

    pub async fn update_dialplan_rule(
        &self, id: i64, u: DialplanRuleUpdate,
    ) -> Result<DialplanRule, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_sr {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_ir {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_br {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_ir!("tenant_id", u.tenant_id);
        set_sr!("name", u.name.clone());
        set_sr!("layer", u.layer.clone());
        set_sr!("profile_name", u.profile_name.clone());
        set_sr!("src_ip_cidr", u.src_ip_cidr.clone());
        set_sr!("match_expr", u.match_expr.clone());
        set_sr!("caller_match", u.caller_match.clone());
        set_ir!("prio", u.prio);
        set_ir!("strip", u.strip);
        set_sr!("target", u.target.clone());
        set_ir!("rec_action", u.rec_action);  /* §16 new: recording control per rule independently */
        set_sr!("rec_path_template", u.rec_path_template.clone());  /* §18 new: optional path template */
        set_sr!("rec_fmt", u.rec_fmt.clone());  /* §19 规则级录音格式 */
        /* IMS force-override 三态字段 */
        set_ir!("force_prack", u.force_prack);
        set_ir!("force_precondition", u.force_precondition);
        set_ir!("force_timer", u.force_timer);
        set_ir!("force_gruu", u.force_gruu);
        /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override */
        set_ir!("sched_hangup_s", u.sched_hangup_s);
        set_ir!("originate_call_timeout_s", u.originate_call_timeout_s);
        set_sr!("billing_account", u.billing_account.clone());
        set_ir!("rate_plan_id", u.rate_plan_id);
        set_ir!("rate_entry_id", u.rate_entry_id);
        set_sr!("action_json", u.action_json.clone());
        set_sr!("app_chain", u.app_chain.clone());  /* REQ-DP-APP-001 */
        set_br!("enabled", u.enabled);
        set_sr!("description", u.description.clone());

        if sets.is_empty() {
            return self.get_dialplan_rule(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE dialplan_rules SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM dialplan_rules WHERE id = ?", backend);
            return sqlx::query_as::<_, DialplanRule>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, DialplanRule>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_dialplan_rule(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM dialplan_rules WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_dialplan_rules(
        &self, layer: Option<&str>,
    ) -> Result<Vec<DialplanRule>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        let backend = self.backend();
        let rows = if let Some(l) = layer {
            sqlx::query_as::<_, DialplanRule>(&fix_ph(
                "SELECT * FROM dialplan_rules WHERE enabled = 1 AND layer = $1 \
                 ORDER BY profile_name, prio, id", backend
            )).bind(l).fetch_all(pool).await?
        } else {
            sqlx::query_as::<_, DialplanRule>(&fix_ph(
                "SELECT * FROM dialplan_rules WHERE enabled = 1 \
                 ORDER BY profile_name, prio, id", backend
            )).fetch_all(pool).await?
        };
        Ok(rows)
    }

    // ===== ai_backends CRUD =====  (2026-11-19 NEW)

    pub async fn list_ai_backends(
        &self, enabled: Option<bool>, keyword: Option<&str>,
    ) -> Result<Vec<AiBackend>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        let backend = self.backend();
        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(v) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if v { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; let p1 = idx;
                idx += 1; let p2 = idx;
                idx += 1; let p3 = idx;
                idx += 1; let p4 = idx;
                idx += 1; let p5 = idx;
                clauses.push(format!("(name LIKE ${p1} OR description LIKE ${p2} OR llm_provider LIKE ${p3} OR asr_provider LIKE ${p4} OR tts_provider LIKE ${p5})"));
                for _ in 0..5 { binds.push(format!("%{}%", kw)); }
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };
        let sql = fix_ph(&format!("SELECT * FROM ai_backends {where_sql} ORDER BY name"), backend);
        let mut q = sqlx::query_as::<_, AiBackend>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q.fetch_all(pool).await
    }

    pub async fn get_ai_backend(&self, id: i64) -> Result<Option<AiBackend>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, AiBackend>(&fix_ph("SELECT * FROM ai_backends WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn get_ai_backend_by_name(&self, name: &str) -> Result<Option<AiBackend>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, AiBackend>(&fix_ph("SELECT * FROM ai_backends WHERE name = $1", backend))
            .bind(name).fetch_optional(pool).await
    }

    pub async fn create_ai_backend(&self, c: AiBackendCreate) -> Result<AiBackend, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let raw_sql = "INSERT INTO ai_backends
            (name, description, nsb_web_url, nsb_web_token, transport, insecure,
             llm_provider, llm_api_key, llm_model, llm_endpoint,
             asr_provider, asr_addr,
             tts_provider, tts_addr,
             transfer_dest, barge_in, vad_threshold, vad_mode, record_dir,
             enabled)
         VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,$20)
         RETURNING *";

        if backend == "mysql" {
            let exec_sql = fix_ph(&strip_returning(raw_sql), backend);
            sqlx::query(&exec_sql)
                .bind(&c.name).bind(&c.description)
                .bind(&c.nsb_web_url).bind(&c.nsb_web_token)
                .bind(&c.transport).bind(c.insecure as i64)
                .bind(&c.llm_provider).bind(&c.llm_api_key)
                .bind(&c.llm_model).bind(&c.llm_endpoint)
                .bind(&c.asr_provider).bind(&c.asr_addr)
                .bind(&c.tts_provider).bind(&c.tts_addr)
                .bind(&c.transfer_dest)
                .bind(c.barge_in as i64)
                .bind(&c.vad_threshold).bind(&c.vad_mode).bind(&c.record_dir)
                .bind(c.enabled as i64)
                .execute(pool).await?;
            let row = sqlx::query_as::<_, AiBackend>(
                "SELECT * FROM ai_backends WHERE id = LAST_INSERT_ID()"
            ).fetch_one(pool).await?;
            Ok(row)
        } else {
            let exec_sql = fix_ph(raw_sql, backend);
            Ok(sqlx::query_as::<_, AiBackend>(&exec_sql)
                .bind(&c.name).bind(&c.description)
                .bind(&c.nsb_web_url).bind(&c.nsb_web_token)
                .bind(&c.transport).bind(c.insecure as i64)
                .bind(&c.llm_provider).bind(&c.llm_api_key)
                .bind(&c.llm_model).bind(&c.llm_endpoint)
                .bind(&c.asr_provider).bind(&c.asr_addr)
                .bind(&c.tts_provider).bind(&c.tts_addr)
                .bind(&c.transfer_dest)
                .bind(c.barge_in as i64)
                .bind(&c.vad_threshold).bind(&c.vad_mode).bind(&c.record_dir)
                .bind(c.enabled as i64)
                .fetch_one(pool).await?)
        }
    }

    pub async fn update_ai_backend(
        &self, id: i64, u: AiBackendUpdate,
    ) -> Result<AiBackend, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_s {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_b {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_s!("name", u.name.clone());
        set_s!("description", u.description.clone());
        set_s!("nsb_web_url", u.nsb_web_url.clone());
        set_s!("nsb_web_token", u.nsb_web_token.clone());
        set_s!("transport", u.transport.clone());
        set_b!("insecure", u.insecure);
        set_s!("llm_provider", u.llm_provider.clone());
        set_s!("llm_api_key", u.llm_api_key.clone());
        set_s!("llm_model", u.llm_model.clone());
        set_s!("llm_endpoint", u.llm_endpoint.clone());
        set_s!("asr_provider", u.asr_provider.clone());
        set_s!("asr_addr", u.asr_addr.clone());
        set_s!("tts_provider", u.tts_provider.clone());
        set_s!("tts_addr", u.tts_addr.clone());
        set_s!("transfer_dest", u.transfer_dest.clone());
        set_b!("barge_in", u.barge_in);
        set_s!("vad_threshold", u.vad_threshold.clone());
        set_s!("vad_mode", u.vad_mode.clone());
        set_s!("record_dir", u.record_dir.clone());
        set_b!("enabled", u.enabled);

        if sets.is_empty() {
            return self.get_ai_backend(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend {
            "sqlite" => "datetime('now')",
            "postgres" => "CAST(NOW() AS TEXT)",
            _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)",
        };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw_sql = format!("UPDATE ai_backends SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));

        if backend == "mysql" {
            let exec_sql = fix_ph(&strip_returning(&raw_sql), backend);
            let mut q = sqlx::query(&exec_sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let row_sql = fix_ph("SELECT * FROM ai_backends WHERE id = $1", backend);
            let row = sqlx::query_as::<_, AiBackend>(&row_sql).bind(id).fetch_one(pool).await?;
            Ok(row)
        } else {
            let exec_sql = fix_ph(&raw_sql, backend);
            let mut q = sqlx::query_as::<_, AiBackend>(&exec_sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.fetch_one(pool).await
        }
    }

    pub async fn delete_ai_backend(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM ai_backends WHERE id = $1", backend))
            .bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    // ===== ha_groups =====

    pub async fn list_ha_groups(
        &self, enabled: Option<bool>, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<HaGroup>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(v) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if v { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };
        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM ha_groups {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM ha_groups {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, HaGroup>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_ha_group(&self, id: i64) -> Result<Option<HaGroup>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, HaGroup>(&fix_ph("SELECT * FROM ha_groups WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_ha_group(&self, c: HaGroupCreate) -> Result<HaGroup, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let raw_sql = "INSERT INTO ha_groups
                (name, enabled, peer, heartbeat_ms, failover_ms, priority,
                 evlag_warn_ms, evlag_fail_ms, cpu_warn_pct, cpu_fail_pct,
                 replica_enabled, replica_port, replica_ring_cap, replica_payload_max, replica_lag_warn, replica_full_resync_interval,
                 bfd_enabled, bfd_local_disc, bfd_tx_interval, bfd_rx_interval, bfd_detect_mult,
                 hitless_enabled, hitless_shm_prefix, hitless_freeze_ms, hitless_timeout_ms,
                 state, description)
             VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,$20,$21,$22,$23,$24,$25,$26,$27)
             RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(&c.name).bind(c.enabled as i64).bind(&c.peer)
                .bind(c.heartbeat_ms).bind(c.failover_ms).bind(c.priority)
                .bind(c.evlag_warn_ms).bind(c.evlag_fail_ms).bind(c.cpu_warn_pct).bind(c.cpu_fail_pct)
                .bind(c.replica_enabled as i64).bind(c.replica_port).bind(c.replica_ring_cap).bind(c.replica_payload_max).bind(c.replica_lag_warn).bind(c.replica_full_resync_interval)
                .bind(c.bfd_enabled as i64).bind(c.bfd_local_disc).bind(c.bfd_tx_interval).bind(c.bfd_rx_interval).bind(c.bfd_detect_mult)
                .bind(c.hitless_enabled as i64).bind(&c.hitless_shm_prefix).bind(c.hitless_freeze_ms).bind(c.hitless_timeout_ms)
                .bind(&c.state).bind(&c.description)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM ha_groups WHERE id = ?", backend);
            return sqlx::query_as::<_, HaGroup>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, HaGroup>(&sql)
        .bind(&c.name).bind(c.enabled as i64).bind(&c.peer)
        .bind(c.heartbeat_ms).bind(c.failover_ms).bind(c.priority)
        .bind(c.evlag_warn_ms).bind(c.evlag_fail_ms).bind(c.cpu_warn_pct).bind(c.cpu_fail_pct)
        .bind(c.replica_enabled as i64).bind(c.replica_port).bind(c.replica_ring_cap).bind(c.replica_payload_max).bind(c.replica_lag_warn).bind(c.replica_full_resync_interval)
        .bind(c.bfd_enabled as i64).bind(c.bfd_local_disc).bind(c.bfd_tx_interval).bind(c.bfd_rx_interval).bind(c.bfd_detect_mult)
        .bind(c.hitless_enabled as i64).bind(&c.hitless_shm_prefix).bind(c.hitless_freeze_ms).bind(c.hitless_timeout_ms)
        .bind(&c.state).bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_ha_group(&self, id: i64, u: HaGroupUpdate) -> Result<HaGroup, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_sr {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_ir {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_br {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_br!("enabled", u.enabled);
        set_sr!("peer", u.peer.clone());
        set_ir!("heartbeat_ms", u.heartbeat_ms);
        set_ir!("failover_ms", u.failover_ms);
        set_ir!("priority", u.priority);
        set_ir!("evlag_warn_ms", u.evlag_warn_ms);
        set_ir!("evlag_fail_ms", u.evlag_fail_ms);
        set_ir!("cpu_warn_pct", u.cpu_warn_pct);
        set_ir!("cpu_fail_pct", u.cpu_fail_pct);
        set_br!("replica_enabled", u.replica_enabled);
        set_ir!("replica_port", u.replica_port);
        set_ir!("replica_ring_cap", u.replica_ring_cap);
        set_ir!("replica_payload_max", u.replica_payload_max);
        set_ir!("replica_lag_warn", u.replica_lag_warn);
        set_ir!("replica_full_resync_interval", u.replica_full_resync_interval);
        set_br!("bfd_enabled", u.bfd_enabled);
        set_ir!("bfd_local_disc", u.bfd_local_disc);
        set_ir!("bfd_tx_interval", u.bfd_tx_interval);
        set_ir!("bfd_rx_interval", u.bfd_rx_interval);
        set_ir!("bfd_detect_mult", u.bfd_detect_mult);
        set_br!("hitless_enabled", u.hitless_enabled);
        set_sr!("hitless_shm_prefix", u.hitless_shm_prefix.clone());
        set_ir!("hitless_freeze_ms", u.hitless_freeze_ms);
        set_ir!("hitless_timeout_ms", u.hitless_timeout_ms);
        set_sr!("state", u.state.clone());
        set_sr!("description", u.description.clone());

        if sets.is_empty() {
            return self.get_ha_group(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE ha_groups SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM ha_groups WHERE id = ?", backend);
            return sqlx::query_as::<_, HaGroup>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, HaGroup>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_ha_group(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM ha_groups WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_ha_groups(&self) -> Result<Vec<HaGroup>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, HaGroup>("SELECT * FROM ha_groups WHERE enabled = 1 ORDER BY name")
            .fetch_all(pool).await
    }

    // ===== time_groups =====

    pub async fn list_time_groups(
        &self, enabled: Option<bool>, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<TimeGroup>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(v) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if v { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM time_groups {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM time_groups {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, TimeGroup>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_time_group(&self, id: i64) -> Result<Option<TimeGroup>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, TimeGroup>(&fix_ph("SELECT * FROM time_groups WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_time_group(&self, c: TimeGroupCreate) -> Result<TimeGroup, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let tr = if c.time_ranges.is_empty() { "[]".to_string() } else { c.time_ranges };
        let raw_sql = "INSERT INTO time_groups (name, enabled, time_ranges, fallback_to, description)
             VALUES ($1, $2, $3, $4, $5) RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(&c.name).bind(c.enabled as i64).bind(&tr).bind(&c.fallback_to).bind(&c.description)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM time_groups WHERE id = ?", backend);
            return sqlx::query_as::<_, TimeGroup>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, TimeGroup>(&sql)
        .bind(&c.name).bind(c.enabled as i64).bind(&tr).bind(&c.fallback_to).bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_time_group(&self, id: i64, u: TimeGroupUpdate) -> Result<TimeGroup, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_sr_ {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_br_ {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_br_!("enabled", u.enabled);
        set_sr_!("time_ranges", u.time_ranges.clone());
        set_sr_!("fallback_to", u.fallback_to.clone());
        set_sr_!("description", u.description.clone());

        if sets.is_empty() {
            return self.get_time_group(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE time_groups SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM time_groups WHERE id = ?", backend);
            return sqlx::query_as::<_, TimeGroup>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, TimeGroup>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_time_group(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM time_groups WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_time_groups(&self) -> Result<Vec<TimeGroup>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, TimeGroup>("SELECT * FROM time_groups WHERE enabled = 1 ORDER BY name")
            .fetch_all(pool).await
    }

    // ===== queues =====

    pub async fn list_queues(
        &self, tenant_id: Option<i64>, enabled: Option<bool>, keyword: Option<&str>,
        limit: i64, offset: i64,
    ) -> Result<(Vec<Queue>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(t) = tenant_id {
            if t > 0 { idx += 1; clauses.push(format!("tenant_id = ${idx}")); binds.push(t.to_string()); }
        }
        if let Some(en) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if en { "1".to_string() } else { "0".to_string() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM queues {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM queues {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, Queue>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_queue(&self, id: i64) -> Result<Option<Queue>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, Queue>(&fix_ph("SELECT * FROM queues WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_queue(&self, c: QueueCreate) -> Result<Queue, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let members = if c.members_json.is_empty() { "[]".to_string() } else { c.members_json };
        let raw_sql = "INSERT INTO queues (tenant_id, name, enabled, ring_strategy, max_wait_sec, wrap_time_s, require_skill, overflow, moh_sound, members_json, description)
             VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11) RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(c.tenant_id).bind(&c.name).bind(c.enabled as i64).bind(&c.ring_strategy)
                .bind(c.max_wait_sec).bind(c.wrap_time_s).bind(&c.require_skill).bind(&c.overflow)
                .bind(&c.moh_sound).bind(&members).bind(&c.description)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM queues WHERE id = ?", backend);
            return sqlx::query_as::<_, Queue>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, Queue>(&sql)
        .bind(c.tenant_id).bind(&c.name).bind(c.enabled as i64).bind(&c.ring_strategy)
        .bind(c.max_wait_sec).bind(c.wrap_time_s).bind(&c.require_skill).bind(&c.overflow)
        .bind(&c.moh_sound).bind(&members).bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_queue(&self, id: i64, u: QueueUpdate) -> Result<Queue, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_srq {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_iq {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_bq {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_bq!("enabled", u.enabled);
        set_srq!("ring_strategy", u.ring_strategy.clone());
        set_iq!("max_wait_sec", u.max_wait_sec);
        set_iq!("wrap_time_s", u.wrap_time_s);
        set_srq!("require_skill", u.require_skill.clone());
        set_srq!("overflow", u.overflow.clone());
        set_srq!("moh_sound", u.moh_sound.clone());
        set_srq!("members_json", u.members_json.clone());
        set_srq!("description", u.description.clone());

        if sets.is_empty() {
            return self.get_queue(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE queues SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM queues WHERE id = ?", backend);
            return sqlx::query_as::<_, Queue>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, Queue>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_queue(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM queues WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    /// List all enabled queues (for C side reload). Also JOINs tenants table to get tenant_name,
    /// because C side queue_table_reload_json matches on tenant_name string (SIP realm),
    /// cannot use tenant_id numeric string.
    pub async fn list_enabled_queues(&self) -> Result<Vec<(Queue, String)>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        // Use LEFT JOIN approach to handle deleted tenants (fallback uses tenant_id numeric string)
        // sqlx::query_as does not support tuples with Option<T>; use manual Fetch then assemble
        let rows: Vec<Queue> = sqlx::query_as::<_, Queue>(
            "SELECT q.* FROM queues q WHERE q.enabled = 1 ORDER BY q.name"
        ).fetch_all(pool).await?;
        // Batch fetch tenant_id -> tenant_name mapping
        let tenant_ids: Vec<i64> = rows.iter().map(|q| q.tenant_id).collect();
        let mut map: std::collections::HashMap<i64, String> = std::collections::HashMap::new();
        if !tenant_ids.is_empty() {
            // Use individual lookups to fetch tenant_name (multi-backend param placeholders all use $1 binding per slice entry)
            // Simple approach: query each one separately (queue count is typically <100, O(n) acceptable)
            for tid in &tenant_ids {
                if map.contains_key(tid) { continue; }
                let name: Option<String> = sqlx::query_scalar(&fix_ph(
                    "SELECT tenant_name FROM tenants WHERE id = $1",
                    self.backend(),
                ))
                    .bind(tid).fetch_optional(pool).await.unwrap_or(None);
                let tn = name.unwrap_or_else(|| format!("{}", tid));
                map.insert(*tid, tn);
            }
        }
        Ok(rows.into_iter().map(|q| {
            let tn = map.get(&q.tenant_id).cloned().unwrap_or_else(|| format!("{}", q.tenant_id));
            (q, tn)
        }).collect())
    }

    // ===== conference_rooms =====

    pub async fn list_conference_rooms(
        &self, tenant_id: Option<i64>, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<ConferenceRoom>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(t) = tenant_id {
            if t > 0 { idx += 1; clauses.push(format!("tenant_id = ${idx}")); binds.push(t.to_string()); }
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM conference_rooms {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM conference_rooms {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, ConferenceRoom>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_conference_room(&self, id: i64) -> Result<Option<ConferenceRoom>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, ConferenceRoom>(&fix_ph("SELECT * FROM conference_rooms WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_conference_room(&self, c: ConferenceRoomCreate) -> Result<ConferenceRoom, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let raw_sql = "INSERT INTO conference_rooms (tenant_id, name, profile, pin, mod_pin, max_members, announce_join_leave, record_enabled, locked, wait_for_moderator, mix_mode, video, video_mode, audio_codecs, enabled, display_name, layout, video_codec, welcome_sound, moh_sound, options_json)
             VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, $17, $18, $19, $20, $21) RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(c.tenant_id).bind(&c.name).bind(&c.profile).bind(&c.pin).bind(&c.mod_pin)
                .bind(c.max_members).bind(c.announce_join_leave as i64).bind(c.record_enabled as i64)
                .bind(c.locked as i64).bind(c.wait_for_moderator as i64).bind(c.mix_mode)
                .bind(c.video as i64).bind(&c.video_mode).bind(&c.audio_codecs)
                .bind(c.enabled as i64).bind(&c.display_name).bind(&c.layout).bind(&c.video_codec)
                .bind(&c.welcome_sound).bind(&c.moh_sound).bind(&c.options_json)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM conference_rooms WHERE id = ?", backend);
            return sqlx::query_as::<_, ConferenceRoom>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, ConferenceRoom>(&sql)
        .bind(c.tenant_id).bind(&c.name).bind(&c.profile).bind(&c.pin).bind(&c.mod_pin)
        .bind(c.max_members).bind(c.announce_join_leave as i64).bind(c.record_enabled as i64)
        .bind(c.locked as i64).bind(c.wait_for_moderator as i64).bind(c.mix_mode)
        .bind(c.video as i64).bind(&c.video_mode).bind(&c.audio_codecs)
        .bind(c.enabled as i64).bind(&c.display_name).bind(&c.layout).bind(&c.video_codec)
        .bind(&c.welcome_sound).bind(&c.moh_sound).bind(&c.options_json)
        .fetch_one(pool).await
    }

    pub async fn update_conference_room(&self, id: i64, u: ConferenceRoomUpdate) -> Result<ConferenceRoom, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_srq {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_iq {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_bq {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        // tenant_id / name 是会议 URL 的身份（同 queues：改名等于换房间），创建后不可改
        set_srq!("profile", u.profile.clone());
        set_srq!("pin", u.pin.clone());
        set_srq!("mod_pin", u.mod_pin.clone());
        set_iq!("max_members", u.max_members);
        set_bq!("announce_join_leave", u.announce_join_leave);
        set_bq!("record_enabled", u.record_enabled);
        set_bq!("locked", u.locked);
        set_bq!("wait_for_moderator", u.wait_for_moderator);
        set_iq!("mix_mode", u.mix_mode);
        set_bq!("video", u.video);
        set_srq!("video_mode", u.video_mode.clone());
        set_srq!("audio_codecs", u.audio_codecs.clone());
        set_bq!("enabled", u.enabled);
        set_srq!("display_name", u.display_name.clone());
        set_srq!("layout", u.layout.clone());
        set_srq!("video_codec", u.video_codec.clone());
        set_srq!("welcome_sound", u.welcome_sound.clone());
        set_srq!("moh_sound", u.moh_sound.clone());
        set_srq!("options_json", u.options_json.clone());

        if sets.is_empty() {
            return self.get_conference_room(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE conference_rooms SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM conference_rooms WHERE id = ?", backend);
            return sqlx::query_as::<_, ConferenceRoom>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, ConferenceRoom>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_conference_room(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM conference_rooms WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    /// List all conference rooms (for C side `conference.reload`), JOINed with tenants
    /// to get tenant_name — C side conf_rooms_reload_json matches on the realm string.
    pub async fn list_enabled_conference_rooms(&self) -> Result<Vec<(ConferenceRoom, String)>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        let rows: Vec<ConferenceRoom> = sqlx::query_as::<_, ConferenceRoom>(
            "SELECT c.* FROM conference_rooms c WHERE c.enabled <> 0 ORDER BY c.name"
        ).fetch_all(pool).await?;
        let mut map: std::collections::HashMap<i64, String> = std::collections::HashMap::new();
        for tid in rows.iter().map(|c| c.tenant_id) {
            if map.contains_key(&tid) { continue; }
            let name: Option<String> = sqlx::query_scalar(&fix_ph(
                "SELECT tenant_name FROM tenants WHERE id = $1",
                self.backend(),
            ))
                .bind(tid).fetch_optional(pool).await.unwrap_or(None);
            map.insert(tid, name.unwrap_or_else(|| format!("{}", tid)));
        }
        Ok(rows.into_iter().map(|c| {
            let tn = map.get(&c.tenant_id).cloned().unwrap_or_else(|| format!("{}", c.tenant_id));
            (c, tn)
        }).collect())
    }

    // ===== ivr_menus =====

    pub async fn list_ivr_menus(
        &self, enabled: Option<bool>, tenant_id: Option<i64>,
        keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<IvrMenu>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);
        let mut where_parts: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        if let Some(v) = enabled {
            where_parts.push("enabled = $1".to_string());
            binds.push(if v { "1".to_string() } else { "0".to_string() });
        }
        if let Some(tid) = tenant_id {
            let ph = format!("${}", binds.len() + 1);
            where_parts.push(format!("tenant_id = {ph}"));
            binds.push(tid.to_string());
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                where_parts.push(format!("name LIKE ${}", binds.len() + 1));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if where_parts.is_empty() { String::new() } else { format!("WHERE {}", where_parts.join(" AND ")) };
        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM ivr_menus {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total: i64 = cq.fetch_one(pool).await?;
        let rows_sql = fix_ph(&format!("SELECT * FROM ivr_menus {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, IvrMenu>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_ivr_menu(&self, id: i64) -> Result<Option<IvrMenu>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, IvrMenu>(&fix_ph("SELECT * FROM ivr_menus WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_ivr_menu(&self, c: IvrMenuCreate) -> Result<IvrMenu, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let opts = if c.options_json.is_empty() { "[]".to_string() } else { c.options_json };
        let nodes = if c.nodes_json.is_empty() { default_ivr_nodes_json() } else { c.nodes_json };
        let raw_sql = "INSERT INTO ivr_menus
                (tenant_id, name, enabled, entry_node, nodes_json, prompt_audio, invalid_audio,
                 timeout_sec, max_attempts, options_json, timeout_target, invalid_target, description)
             VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13)
             RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(c.tenant_id).bind(&c.name).bind(c.enabled as i64)
                .bind(&c.entry_node).bind(&nodes)
                .bind(&c.prompt_audio).bind(&c.invalid_audio)
                .bind(c.timeout_sec).bind(c.max_attempts)
                .bind(&opts).bind(&c.timeout_target).bind(&c.invalid_target)
                .bind(&c.description)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM ivr_menus WHERE id = ?", backend);
            return sqlx::query_as::<_, IvrMenu>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, IvrMenu>(&sql)
        .bind(c.tenant_id).bind(&c.name).bind(c.enabled as i64)
        .bind(&c.entry_node).bind(&nodes)
        .bind(&c.prompt_audio).bind(&c.invalid_audio)
        .bind(c.timeout_sec).bind(c.max_attempts)
        .bind(&opts).bind(&c.timeout_target).bind(&c.invalid_target)
        .bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_ivr_menu(&self, id: i64, u: IvrMenuUpdate) -> Result<IvrMenu, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_siv {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_iiv {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_biv {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_biv!("enabled", u.enabled);
        set_siv!("entry_node", u.entry_node.clone());
        set_siv!("nodes_json", u.nodes_json.clone());
        set_siv!("prompt_audio", u.prompt_audio.clone());
        set_siv!("invalid_audio", u.invalid_audio.clone());
        set_iiv!("timeout_sec", u.timeout_sec);
        set_iiv!("max_attempts", u.max_attempts);
        set_siv!("options_json", u.options_json.clone());
        set_siv!("timeout_target", u.timeout_target.clone());
        set_siv!("invalid_target", u.invalid_target.clone());
        set_siv!("description", u.description.clone());

        if sets.is_empty() {
            return self.get_ivr_menu(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE ivr_menus SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM ivr_menus WHERE id = ?", backend);
            return sqlx::query_as::<_, IvrMenu>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, IvrMenu>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_ivr_menu(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM ivr_menus WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_ivr_menus(&self) -> Result<Vec<IvrMenu>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, IvrMenu>("SELECT * FROM ivr_menus WHERE enabled = 1 ORDER BY name")
            .fetch_all(pool).await
    }

    // ===== sip_profiles =====

    pub async fn list_sip_profiles(
        &self, enabled: Option<bool>, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<SipProfile>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(v) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if v { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM sip_profiles {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM sip_profiles {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, SipProfile>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_sip_profile(&self, id: i64) -> Result<Option<SipProfile>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, SipProfile>(&fix_ph(
            "SELECT * FROM sip_profiles WHERE id = ?", backend
        )).bind(id).fetch_optional(pool).await
    }

    pub async fn create_sip_profile(
        &self, c: SipProfileCreate,
    ) -> Result<SipProfile, sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Err(sqlx::Error::AnyDriverError("DB not configured".into()));
        };
        let backend = self.backend();
        let default = SipProfileCreate {
            name: c.name,
            enabled: c.enabled.or(Some(true)),
            sip_ip: c.sip_ip.or_else(|| Some("0.0.0.0".into())),
            external_sip_ip: c.external_sip_ip.or_else(|| Some("".into())),
            rtp_ip: c.rtp_ip.or_else(|| Some("0.0.0.0".into())),
            external_rtp_ip: c.external_rtp_ip.or_else(|| Some("".into())),
            sip_udp_port: c.sip_udp_port.or(Some(5060)),
            sip_tcp_port: c.sip_tcp_port.or(Some(5060)),
            sip_tls_port: c.sip_tls_port.or(Some(5061)),
            enable_udp: c.enable_udp.or(Some(true)),
            enable_tcp: c.enable_tcp.or(Some(true)),
            enable_tls: c.enable_tls.or(Some(false)),
            rtp_port_start: c.rtp_port_start.or(Some(10000)),
            rtp_port_end: c.rtp_port_end.or(Some(59999)),
            enable_prack: c.enable_prack.or(Some(false)),
            enable_update: c.enable_update.or(Some(true)),
            enable_t140: c.enable_t140.or(Some(false)),
            /* 3GPP IMS：默认全关——需要 IMS 的客户显式开，普通中继场景保持原样 */
            enable_precondition: c.enable_precondition.or(Some(false)),
            enable_timer: c.enable_timer.or(Some(false)),
            enable_gruu: c.enable_gruu.or(Some(false)),
            dtmf_mode: c.dtmf_mode.or_else(|| Some("rfc4733".into())),
            realm: c.realm.or_else(|| Some("nsbc.local".into())),
            auth_calls: c.auth_calls.or(Some(true)),
            ip_whitelist: c.ip_whitelist.or_else(|| Some("".into())),
            ip_blacklist: c.ip_blacklist.or_else(|| Some("".into())),
            description: c.description.or_else(|| Some("".into())),
        };
        let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
        let sql = fix_ph(&format!(
            "INSERT INTO sip_profiles \
             (name, enabled, sip_ip, external_sip_ip, rtp_ip, external_rtp_ip, \
              sip_udp_port, sip_tcp_port, sip_tls_port, enable_udp, enable_tcp, enable_tls, \
              rtp_port_start, rtp_port_end, enable_prack, enable_update, enable_t140, \
              enable_precondition, enable_timer, enable_gruu, \
              dtmf_mode, realm, \
              auth_calls, ip_whitelist, ip_blacklist, description, created_at, updated_at) \
             VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, {ts}, {ts})"
        ), backend);
        let res = sqlx::query(&sql)
            .bind(&default.name)
            .bind(i64::from(default.enabled.unwrap_or(true)))
            .bind(&default.sip_ip.unwrap())
            .bind(&default.external_sip_ip.unwrap())
            .bind(&default.rtp_ip.unwrap())
            .bind(&default.external_rtp_ip.unwrap())
            .bind(default.sip_udp_port.unwrap_or(5060))
            .bind(default.sip_tcp_port.unwrap_or(5060))
            .bind(default.sip_tls_port.unwrap_or(5061))
            .bind(i64::from(default.enable_udp.unwrap_or(true)))
            .bind(i64::from(default.enable_tcp.unwrap_or(true)))
            .bind(i64::from(default.enable_tls.unwrap_or(false)))
            .bind(default.rtp_port_start.unwrap_or(10000))
            .bind(default.rtp_port_end.unwrap_or(59999))
            .bind(i64::from(default.enable_prack.unwrap_or(false)))
            .bind(i64::from(default.enable_update.unwrap_or(true)))
            .bind(i64::from(default.enable_t140.unwrap_or(false)))
            .bind(i64::from(default.enable_precondition.unwrap_or(false)))
            .bind(i64::from(default.enable_timer.unwrap_or(false)))
            .bind(i64::from(default.enable_gruu.unwrap_or(false)))
            .bind(&default.dtmf_mode.unwrap())
            .bind(&default.realm.unwrap())
            .bind(i64::from(default.auth_calls.unwrap_or(true)))
            .bind(&default.ip_whitelist.unwrap())
            .bind(&default.ip_blacklist.unwrap())
            .bind(&default.description.unwrap())
            .execute(pool).await?;
        let id = res.last_insert_id();
        sqlx::query_as::<_, SipProfile>(&fix_ph(
            "SELECT * FROM sip_profiles WHERE id = ?", backend
        )).bind(id).fetch_one(pool).await
    }

    pub async fn update_sip_profile(
        &self, id: i64, u: SipProfileUpdate,
    ) -> Result<SipProfile, sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Err(sqlx::Error::Configuration("DB not configured".into()));
        };
        let backend = self.backend();
        let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();

        macro_rules! set_s {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { sets.push(format!("{col} = ?", col=$col)); binds.push(v); }
            }};
        }
        macro_rules! set_i {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { sets.push(format!("{col} = CAST(? AS INTEGER)", col=$col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_b {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { sets.push(format!("{col} = CAST(? AS INTEGER)", col=$col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_s!("name", u.name);
        set_b!("enabled", u.enabled);
        set_s!("sip_ip", u.sip_ip);
        set_s!("external_sip_ip", u.external_sip_ip);
        set_s!("rtp_ip", u.rtp_ip);
        set_s!("external_rtp_ip", u.external_rtp_ip);
        set_i!("sip_udp_port", u.sip_udp_port);
        set_i!("sip_tcp_port", u.sip_tcp_port);
        set_i!("sip_tls_port", u.sip_tls_port);
        set_b!("enable_udp", u.enable_udp);
        set_b!("enable_tcp", u.enable_tcp);
        set_b!("enable_tls", u.enable_tls);
        set_i!("rtp_port_start", u.rtp_port_start);
        set_i!("rtp_port_end", u.rtp_port_end);
        set_b!("enable_prack", u.enable_prack);
        set_b!("enable_update", u.enable_update);
        set_b!("enable_t140", u.enable_t140);
        /* 3GPP IMS 协议特性开关（与 C 端 sip_profile_t 1:1 对齐） */
        set_b!("enable_precondition", u.enable_precondition);
        set_b!("enable_timer", u.enable_timer);
        set_b!("enable_gruu", u.enable_gruu);
        set_s!("dtmf_mode", u.dtmf_mode);
        set_s!("realm", u.realm);
        set_b!("auth_calls", u.auth_calls);
        set_s!("ip_whitelist", u.ip_whitelist);
        set_s!("ip_blacklist", u.ip_blacklist);
        set_s!("description", u.description);

        if sets.is_empty() {
            return self.get_sip_profile(id).await.and_then(|r| r.ok_or(sqlx::Error::RowNotFound));
        }
        sets.push(format!("updated_at = {ts}"));
        let raw = format!("UPDATE sip_profiles SET {} WHERE id = ? RETURNING *", sets.join(", "));
        let is_mysql = backend == "mysql";
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM sip_profiles WHERE id = ?", backend);
            return sqlx::query_as::<_, SipProfile>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, SipProfile>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_sip_profile(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph(
            "DELETE FROM sip_profiles WHERE id = ?", backend
        )).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_sip_profiles(&self) -> Result<Vec<SipProfile>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, SipProfile>("SELECT * FROM sip_profiles WHERE enabled = 1 ORDER BY name")
            .fetch_all(pool).await
    }

}

// ==================== Tenants (REQ-TENANT-001) ====================

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct Tenant {
    pub id:             i64,
    pub tenant_name:    String,
    pub description:    String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:        i64,
    pub match_domain:   String,
    pub match_did_prefix: String,
    pub match_trunk:    String,
    pub created_at:     String,
    pub updated_at:     String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TenantCreate {
    pub tenant_name:    String,
    #[serde(default)] pub description: String,
    #[serde(default = "default_true_i64")] pub enabled: i64,
    #[serde(default)] pub match_domain: String,
    #[serde(default)] pub match_did_prefix: String,
    #[serde(default)] pub match_trunk: String,
}
fn default_true_i64() -> i64 { 1 }

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TenantUpdate {
    pub tenant_name:      Option<String>,
    pub description:      Option<String>,
    pub enabled:          Option<bool>,
    pub match_domain:     Option<String>,
    pub match_did_prefix: Option<String>,
    pub match_trunk:      Option<String>,
}

impl Db {
    pub async fn list_tenants(
        &self, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<Tenant>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; let p1 = idx;
                idx += 1; let p2 = idx;
                clauses.push(format!("tenant_name LIKE ${p1} OR description LIKE ${p2}"));
                for _ in 0..2 { binds.push(format!("%{}%", kw)); }
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM tenants {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM tenants {where_sql} ORDER BY id LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, Tenant>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_tenant(&self, id: i64) -> Result<Option<Tenant>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, Tenant>(&fix_ph("SELECT * FROM tenants WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_tenant(&self, c: TenantCreate) -> Result<Tenant, sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Err(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()));
        };
        let backend = self.backend();
        let sql_with_ret = "INSERT INTO tenants (tenant_name, description, enabled, match_domain, match_did_prefix, match_trunk) VALUES ($1, $2, $3, $4, $5, $6) RETURNING *";
        let is_mysql = backend == "mysql";
        if is_mysql {
            let sql = fix_ph(&strip_returning(sql_with_ret), backend);
            sqlx::query(&sql)
                .bind(&c.tenant_name)
                .bind(&c.description)
                .bind(c.enabled)
                .bind(&c.match_domain)
                .bind(&c.match_did_prefix)
                .bind(&c.match_trunk)
                .execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM tenants WHERE id = LAST_INSERT_ID()", backend);
            return sqlx::query_as::<_, Tenant>(&pick_sql).fetch_one(pool).await;
        }
        sqlx::query_as::<_, Tenant>(&fix_ph(sql_with_ret, backend))
        .bind(&c.tenant_name)
        .bind(&c.description)
        .bind(c.enabled)
        .bind(&c.match_domain)
        .bind(&c.match_did_prefix)
        .bind(&c.match_trunk)
        .fetch_one(pool).await
    }

    pub async fn update_tenant(&self, id: i64, u: TenantUpdate) -> Result<Tenant, sqlx::Error> {
        let Some(pool) = self.pool() else { return Err(sqlx::Error::RowNotFound); };
        let backend = self.backend();
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<(&str, String)> = Vec::new();
        let mut idx = 1usize;
        if let Some(v) = u.tenant_name      { sets.push(format!("tenant_name = ${idx}"));       binds.push(("t", v)); idx += 1; }
        if let Some(v) = u.description      { sets.push(format!("description = ${idx}"));       binds.push(("t", v)); idx += 1; }
        if let Some(v) = u.enabled          { sets.push(format!("enabled = ${idx}"));           binds.push(("t", (v as i64).to_string())); idx += 1; }
        if let Some(v) = u.match_domain     { sets.push(format!("match_domain = ${idx}"));      binds.push(("t", v)); idx += 1; }
        if let Some(v) = u.match_did_prefix { sets.push(format!("match_did_prefix = ${idx}"));  binds.push(("t", v)); idx += 1; }
        if let Some(v) = u.match_trunk      { sets.push(format!("match_trunk = ${idx}"));       binds.push(("t", v)); idx += 1; }
        if sets.is_empty() {
            let sql = fix_ph("SELECT * FROM tenants WHERE id = $1", backend);
            return sqlx::query_as::<_, Tenant>(&sql).bind(id).fetch_one(pool).await;
        }
        let ts = match backend {
            "postgres" => "updated_at = NOW()",
            "mysql"    => "updated_at = CURRENT_TIMESTAMP(3)",
            _          => "updated_at = datetime('now')",
        };
        sets.push(ts.into());
        let raw_sql = format!("UPDATE tenants SET {} WHERE id = ${} RETURNING *", sets.join(", "), idx);
        let is_mysql = backend == "mysql";
        if is_mysql {
            let plain_sql = fix_ph(&strip_returning(&raw_sql), backend);
            let mut q = sqlx::query(&plain_sql);
            for (_, v) in &binds { q = q.bind(v.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM tenants WHERE id = $1", backend);
            return sqlx::query_as::<_, Tenant>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw_sql, backend);
        let mut q = sqlx::query_as::<_, Tenant>(&sql);
        for (_, v) in &binds { q = q.bind(v); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    /// P2-14：删除租户前检查是否仍被业务表引用（扩展/中继/拨号规则/费率计划/队列/IVR）。
    /// 用 SELECT 1 ... LIMIT 1 判断存在性，避免各后端 COUNT 返回类型差异。
    pub async fn tenant_has_refs(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        for tbl in ["extensions", "trunks", "dialplan_rules", "rate_plans", "queues", "conference_rooms", "ivr_menus"] {
            let sql = fix_ph(&format!("SELECT 1 FROM {} WHERE tenant_id = $1 LIMIT 1", tbl), backend);
            if sqlx::query(&sql).bind(id).fetch_optional(pool).await?.is_some() {
                return Ok(true);
            }
        }
        Ok(false)
    }

    pub async fn delete_tenant(&self, id: i64) -> Result<bool, sqlx::Error> {
        if id == 1 { return Ok(false); } // default tenant cannot be deleted
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM tenants WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }
}
