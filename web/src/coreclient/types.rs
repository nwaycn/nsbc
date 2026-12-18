//! 核心控制面错误分类与全部只读/控制 DTO 数据结构（从 coreclient.rs 拆出）。

use std::collections::BTreeMap;
use std::fmt;

use serde::Serialize;

/// Error classification for core control-plane interaction (REQ-WEB-014).
/// Connect/Io/Timeout are only constructed by the cfg(unix) real transport; under
/// Windows builds the classification is still covered by mock unit tests and the
/// route 502/504 mapping, so non-unix targets allow dead_code.
#[derive(Clone, Debug, PartialEq, Eq)]
#[cfg_attr(not(unix), allow(dead_code))]
pub enum CoreError {
    /// Failed to connect to the control socket (core not running / permission denied / path absent)
    Connect(String),
    /// Stream I/O failure after connect (peer reset, etc.)
    Io(String),
    /// Single request timeout
    Timeout,
    /// Target object not found (e.g. Call-ID for hangup already ended/absent) → HTTP 404
    NotFound(String),
    /// Protocol violation: truncated frame, invalid UTF-8, output did not match contract
    Protocol(String),
    /// Core returned an ERR line
    CoreRejected(String),
    /// Current build target does not support this transport (Windows has no UDS control socket)
    #[allow(dead_code)]  /* reserved for non-Unix targets; keep enum exhaustive */
    Unsupported(&'static str),
}

impl fmt::Display for CoreError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            CoreError::Connect(e) => write!(f, "core connect failed: {e}"),
            CoreError::Io(e) => write!(f, "core socket io error: {e}"),
            CoreError::Timeout => f.write_str("core control request timed out"),
            CoreError::NotFound(w) => write!(f, "core object not found: {w}"),
            CoreError::Protocol(e) => write!(f, "core protocol error: {e}"),
            CoreError::CoreRejected(e) => write!(f, "core rejected: {e}"),
            CoreError::Unsupported(e) => write!(f, "unsupported core transport: {e}"),
        }
    }
}

impl std::error::Error for CoreError {}

/// `version` response.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct VersionInfo {
    /// Core version string (e.g. "2.5.5")
    pub core: String,
}

/// `show calls` counters (REQ-WEB-004 realtime traffic read-only subset).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct CallCounters {
    pub active: u64,
    pub total: u64,
    pub failed: u64,
}

/// Single dialplan Application (show apps per line "name  help").
/// REQ-DP-APP-001 / REQ-AI-001: used by the front-end app_chain editor dropdown.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct AppInfo {
    pub name: String,
    pub help: String,
}

/// Single Codec description —— 对应 core 侧 `show codecs` 表格的一行
/// （obs_control.c：NAME PT RATE CH PTIME DEC ENC SOURCE）。
/// Source: core-side codec_registry self-registered entries; mod_codecs (G711/G729),
/// mod_av (G722/Opus/H264/VP8/VP9), or future iLBC/AMR modules fill them at init.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct CodecInfo {
    /// Codec name, e.g. "PCMA" / "G729" / "avcodec_g722" / "avcodec_h264"
    pub name: String,
    /// RTP 静态 PT；动态协商（C 侧打印 dyn）为 None
    pub pt: Option<u8>,
    /// Sample rate (Hz): 8000 / 16000 / 48000 / 90000 (video)
    pub sample_rate: u32,
    /// 声道数；0 = 视频/无声道
    pub channels: u32,
    /// 建议帧长（ms）；0 = 不适用
    pub ptime_ms: u32,
    /// 支持解码
    pub decode: bool,
    /// 支持编码
    pub encode: bool,
    /// 实现来源：built-in / bcg729/vendor / FFmpeg (mod_av)
    pub source: String,
    /// Media type: "audio" / "video" — front-end extension editor groups codec dropdown by type
    pub media_type: String,
}


/// Single registration binding (show registrations per line).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct BindingEntry {
    pub aor: String,
    pub user: String,
    pub contact: String,
    pub expires_sec: Option<i64>,
    pub alive_sec: Option<i64>,
    pub q: Option<i64>,
    /* === NAT metadata (REQ-NAT-001) ===
     * C-side obs_control.c cmd_reg_line_cb output: nat=N transport=X received_ip=X received_port=N pub_contact=X */
    pub nat_detected: Option<i64>,
    pub transport: String,
    pub received_ip: String,
    pub received_port: Option<i64>,
    pub public_contact: String,
}

/// `show registrations` full output: one line per binding + trailing summary line.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct RegistrationSummary {
    pub bindings: Vec<BindingEntry>,
    pub registrations: u64,
    pub truncated: bool,
}

/// Effective-value view of `config.get <key>` (REQ-CFG-011).
/// When secret=true, value is always None (core side masks with ****; Web does not echo placeholders);
/// layer indicates the matched config layer (default/system/env/profile/runtime/session).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct ConfigValue {
    pub key: String,
    pub value: Option<String>,
    pub layer: String,
    pub secret: bool,
}

/// Single key item in the full `config.export` snapshot (REQ-CFG-013).
/// When secret=true under desensitized export, value is always None (core side masks with ****;
/// placeholders do not leave the sidecar).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct ConfigExportItem {
    pub key: String,
    pub value: Option<String>,
    pub secret: bool,
}

/// Desensitized full effective view of `config.export` (GET /config).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize)]
pub struct ConfigExport {
    pub redacted: bool,
    pub items: Vec<ConfigExportItem>,
}

/// `show channels` single row: A/B Leg summary of one in-progress call (REQ-OAM-007).
/// Missing legs (e.g. originate with only B leg in the round) or fields not collected by core are None.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct CallSummary {
    pub a_call_id: Option<String>,
    pub a_state: Option<String>,
    pub b_call_id: Option<String>,
    pub b_state: Option<String>,
    pub caller: Option<String>,
    pub callee: Option<String>,
    pub start_ms: Option<u64>,
    pub answer_ms: Option<u64>,
    pub duration_ms: Option<u64>,
    pub codec_a: Option<String>,
    pub codec_b: Option<String>,
    pub from_ip: Option<String>,
    pub a_peer_ip: Option<String>,
    pub b_peer_ip: Option<String>,
    pub rtp_loss_pct: Option<u32>,
    pub rtp_jitter_ms: Option<u32>,
    pub mos_x1000: Option<i32>,
}

/// Full `show channels` snapshot (REQ-OAM-007: L0 read-only). `truncated=true` means
/// the core-side buffer was insufficient and the tail was clipped; the caller must
/// surface this to the front-end so operators know the list is partial.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize)]
pub struct CallList {
    pub calls: Vec<CallSummary>,
    pub truncated: bool,
}

/// One video snapshot job started by `snapshot <call-id> [leg] [frames]`.
/// Core returns one OK line per leg (leg=-1 fans out to both legs with video).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct SnapshotJob {
    pub job_id: u64,
    pub leg: i32,
    pub frames: u32,
}

/// Leg that could not be captured (no negotiated video / job start failure).
/// Core emits `SKIP snapshot leg=<n> reason=<NAME>` per leg when leg=-1.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct SnapshotSkip {
    pub leg: i32,
    pub reason: String,
}

/// Result of starting snapshot job(s) (V2 §3.4.4, L1 audit). The JPEG is produced
/// asynchronously; the caller polls `snapshot_status`/`snapshot-status` by job_id or
/// subscribes to the `SNAPSHOT` event.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize)]
pub struct SnapshotStart {
    pub jobs: Vec<SnapshotJob>,
    /// Legs that were requested but not captured, with the core-side reason.
    /// Lets the UI show both A-leg and B-leg cards (image or explicit reason).
    pub skipped: Vec<SnapshotSkip>,
}

/// Single Leg media plane view (REQ-OBS-010). None = core has no collection source
/// (UNAVAILABLE, e.g. P0 media did not yet attach to b2b or a bypass leg does not transit
/// through this device); strictly forbidden to fill with estimated values.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize)]
pub struct LegMedia {
    pub mode: Option<String>,
    pub gate: Option<String>,
    pub ssrc_in: Option<String>,
    pub ssrc_out: Option<String>,
    /// Packet loss/jitter/RTT/R-Factor/MOS and other VQ metrics (P0 always None).
    pub vq: Option<String>,
}

/// Single Leg detail from `uuid_dump`: FSM/transport/CSeq/tag + negotiated SDP raw + media view.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct LegDump {
    pub leg: u8,
    pub state: String,
    pub proto: String,
    pub reliable: bool,
    pub cseq: i64,
    pub routes: u32,
    pub local_tag: Option<String>,
    pub remote_tag: Option<String>,
    pub offer: Option<String>,
    pub answer: Option<String>,
    pub media: LegMedia,
}

/// `uuid_dump <call-id>` dual-leg diagnosis (REQ-OBS-010: does not create a separate ID,
/// anchored on A/B Leg Call-ID; bypass/unconnected fields are expressed truthfully via LegMedia=None).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct CallDetail {
    pub a_call_id: Option<String>,
    pub a_state: Option<String>,
    pub b_call_id: Option<String>,
    pub b_state: Option<String>,
    pub legs: Vec<LegDump>,
}

/// `stats` Prometheus exposition snapshot: `metric_name -> value`.
/// Current core metrics are all gauge with no labels; label-bearing `{...}` samples are
/// aggregated by metric name (last occurrence wins), for read-only dashboard display.
/// Authoritative counts still come from dedicated commands.
#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct MetricSnapshot(pub BTreeMap<String, f64>);

/// `config.set` response. `changed=true` means core actually modified the value;
/// `changed=false` means the key already had the new value (idempotent success, not counted as a write).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct ConfigSetResult {
    pub key: String,
    pub changed: bool,
}

/// Ban/watch entry (parsed from the `ent` lines of `security.ban.list`).
/// state: "ban" = banned (remaining_s>0); "watch" = count in window has not reached threshold.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct BanEntry {
    pub ip: String,
    pub state: String,
    pub fails: u32,
    pub remaining_s: u64,
    pub act_ago_s: u64,
}


/// Recent CDR from core (parsed single-line output of `cdr.recent` command).
/// Fields align 1:1 with cdr_event_t; `end_ms/billsec/duration_s` etc. are 0 when unanswered.
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize)]
pub struct CdrEvent {
    pub call_id: String,
    pub tenant: Option<String>,
    pub from_num: String,
    pub to_num: String,
    pub trunk: Option<String>,
    pub rec_path: Option<String>,
    pub dir: String,
    pub phase: String,
    pub disposition: String,
    pub start_ms: u64,
    pub answer_ms: u64,
    pub end_ms: u64,
    pub billsec: u32,
    pub duration_s: u32,
    pub cause: i32,
    pub emergency: bool,
    /* ---- network endpoint + codec (aligns 1:1 with cdr_event_t) ---- */
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub from_ip: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub a_peer_ip: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub b_peer_ip: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub codec_a: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub codec_b: Option<String>,
    /* ---- REQ-SEC-005 threat marking (poller fallback path, aligns with UDS write_cdr) ---- */
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub is_malicious: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub threat_reason: Option<String>,
}

/// `status` overall status snapshot (L1, REQ-CCMD-001, new command added by core cmd_registry).
/// Core output format: `status active_calls=N total=N failed=N registrations=N
/// profiles=N started_ago_ms=U\nalive=1` (first line key-value pairs; `alive=1` is trailing anchor line).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct StatusInfo {
    pub active_calls: u64,
    pub total_calls: u64,
    pub failed_calls: u64,
    pub registrations: u64,
    pub profiles: u64,
    pub started_ago_ms: u64,
}

/// Single rate entry from `show rates` (aligns with C side rate_entry_t, REQ-OAM-009).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct RateEntry {
    pub prefix: String,
    pub name: String,
    pub price_per_min_uc: i64,
    pub connect_fee_uc: i64,
    pub bill_inc_s: i32,
    pub min_bill_s: i32,
    pub initial_s: i32,
    pub enabled: bool,
}

/// `show rates` list + summary.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct RateList {
    pub rates: Vec<RateEntry>,
    pub total: i64,
}

/// Single account from `show balances`.
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct AccountBalance {
    pub key: String,
    pub balance_uc: i64,
    pub reserved_uc: i64,
    pub credit_limit_uc: i64,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct AccountList {
    pub accounts: Vec<AccountBalance>,
    pub total: i64,
}

/// Single active reservation from `show resv` (L4v2 tick debug, L0 read-only).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct ResvEntry {
    pub id: u64,
    pub call: String,
    pub acct: String,
    pub billsec: i64,
    pub reserved_uc: i64,
    pub called: String,
    pub trunk_id: i64,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct ResvList {
    pub reservations: Vec<ResvEntry>,
    pub total: i64,
}

/// Single active bridge session from `show transcode` (REQ-OAM-010).
#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct BridgeSession {
    pub idx: i64,
    #[serde(rename = "call_key_ptr")]
    pub call_key_ptr: String,
    pub mode: String,
    pub a_rtp: u16,
    pub b_rtp: u16,
    pub pkts: u64,
    pub drops: u64,
}

#[derive(Clone, Debug, PartialEq, Eq, Serialize)]
pub struct BridgeList {
    pub sessions: Vec<BridgeSession>,
    pub total: i64,
}
