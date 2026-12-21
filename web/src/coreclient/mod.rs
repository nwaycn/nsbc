//! Web→core realtime control channel client (REQ-WEB-004 primary, REQ-WEB-013/014 auxiliary).
//!
//! The sole real channel: the core's obs_control UNIX domain stream socket
//! (cfg `oam.control_sock: unix:<path>`, file mode 0600, privileged local account only).
//! Line-text protocol, each frame terminated by prompt `nsbc> `:
//!   Connect banner: `NSBC <v> control interface (try 'help')\nnsbc> `
//!   `version`             → `nsbcd <v>\n`
//!   `show calls`          → `active=N total=N failed=N\n`
//!   `show channels`       → one line per call `call a_callid=.. a_state=.. …`
//!                           + trailing summary line `channels=N truncated=0|1`
//!   `uuid_dump <call-id>` → per-Leg `leg N state/proto/cseq/tags/media/…`
//!                           SDP segment length-framed (`leg N sdp_offer <len>` followed
//!                           by raw bytes)
//!   `config.get <key>`    → header line `config key=.. layer=.. secret=0|1`
//!                           + value on its own line (sensitive keys: secret=1, value is ****)
//!   `config.export`       → header line `config-export keys=N redact=1`
//!                           + one key per line `<dotted.key>: <value|****>`
//!   `show registrations`  → `registrations=N\n`
//!   `stats`               → Prometheus exposition (`# HELP/# TYPE` + `name value`)
//! Core-side rejections start with an `ERR` line. Read-only queries go through request();
//! write operations (hangup) and read-only commands that need their own notfound branching
//! (uuid_dump/config.get) go through send_cmd; Web-side write entry points like config.set
//! are not yet exposed (P1 unified command registry + Idempotency-Key).
//!
//! Fault tolerance (REQ-WEB-014): connect / I/O / timeout / protocol errors are explicitly
//! classified; routes map them to 502/504. The sidecar does not cache or fabricate core data.
//! All parsers are pure functions with cross-platform unit tests; UDS transport only compiles
//! under `cfg(unix)`, Windows development builds return [`CoreError::Unsupported`].

use std::future::Future;

mod parser;
mod real;
mod types;
#[cfg(test)]
mod tests;

#[allow(unused_imports)]
pub use parser::{
    parse_ban_list, parse_call_action_ok_err, parse_call_counters, parse_call_detail,
    parse_call_list, parse_cdr_recent, parse_config_export, parse_config_set,
    parse_config_validate, parse_config_value, parse_hangup, parse_metrics, parse_registrations,
    parse_show_balances, parse_show_rates, parse_show_resv, parse_show_transcode, parse_snapshot,
    parse_status, parse_version,
};
pub use real::RealCore;
#[allow(unused_imports)]
pub use types::{
    AccountBalance, AccountList, AppInfo, BanEntry, BindingEntry, BridgeList, BridgeSession,
    CallCounters, CallDetail, CallList, CallSummary, CdrEvent, CodecInfo, ConfigExport,
    ConfigExportItem, ConfigSetResult, ConfigValue, CoreError, LegDump, LegMedia, MetricSnapshot,
    RateEntry, RateList, RegistrationSummary, ResvEntry, ResvList, SnapshotJob, SnapshotSkip,
    SnapshotStart, StatusInfo, VersionInfo,
};

#[cfg(test)]
pub(crate) use tests::MockCore;

/// Core control socket default path (matches configs/nsbc.yaml oam.control_sock).
pub const DEFAULT_SOCK_PATH: &str = "/var/run/nsbc/control.sock";

/// Core control-plane read-only capabilities. Generic injection (not `dyn`);
/// production uses [`RealCore`], routing tests use mocks; no extra deps like async-trait needed.
///
/// Return type explicitly declared as `impl Future + Send` (not bare `async fn`): axum handler's
/// Future must be Send; bare RPITIT lacks Send constraint, causing generic handlers to not satisfy Handler.
pub trait CoreApi: Send + Sync {
    fn version(&self) -> impl Future<Output = Result<VersionInfo, CoreError>> + Send;
    fn call_counters(
        &self,
    ) -> impl Future<Output = Result<CallCounters, CoreError>> + Send;
    fn registrations(
        &self,
    ) -> impl Future<Output = Result<RegistrationSummary, CoreError>> + Send;
    fn metrics(&self) -> impl Future<Output = Result<MetricSnapshot, CoreError>> + Send;
    /// In-progress call list (`show channels`, L0 read-only, REQ-OAM-007).
    fn list_calls(
        &self,
    ) -> impl Future<Output = Result<CallList, CoreError>> + Send;
    /// Single call dual-leg diagnosis (`uuid_dump <call-id>`, L0 read-only,
    /// REQ-OAM-007/010): Call-ID ended/not found -> [`CoreError::NotFound`].
    fn call_detail(
        &self,
        call_id: &str,
    ) -> impl Future<Output = Result<CallDetail, CoreError>> + Send;
    /// Effective value of a single config key (`config.get <key>`, L0 read-only, REQ-CFG-011):
    /// key not found -> [`CoreError::NotFound`]; sensitive keys value=None/secret=true.
    fn config_get(
        &self,
        key: &str,
    ) -> impl Future<Output = Result<ConfigValue, CoreError>> + Send;
    /// Full desensitized effective view (`config.export`, L0 read-only, REQ-CFG-013):
    /// sensitive keys value=None/secret=true; core rejection -> [`CoreError::CoreRejected`].
    fn config_export(&self)
        -> impl Future<Output = Result<ConfigExport, CoreError>> + Send;
    /// Force hangup (REQ-OAM-004, write op / L1 audit): success Ok; target not found
    /// [`CoreError::NotFound`]; core rejection -> [`CoreError::CoreRejected`].
    fn hangup(
        &self,
        call_id: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// Start video snapshot job(s) (`snapshot <call-id> [leg] [frames]`, L1 audit,
    /// V2 §3.4.4). Returns the started jobs (one per leg for leg=None/-1); call not
    /// found -> [`CoreError::NotFound`]; no video / rate limited / busy ->
    /// [`CoreError::CoreRejected`] with the core-side reason (NO_VIDEO/BUSY/...).
    fn snapshot(
        &self,
        call_id: &str,
        leg: Option<i32>,
        frames: Option<u32>,
    ) -> impl Future<Output = Result<SnapshotStart, CoreError>> + Send;

    /// Dialplan Application registry (`show apps`, L0 read-only, REQ-DP-APP-001/REQ-AI-001).
    /// Returns the list of all registered dialplan apps (answer/ai/bridge/...),
    /// empty array when the dialplan module is not loaded. Core side uses `app_help` to output
    /// each line in `name  help` format; Web parses into JSON. */
    fn dialplan_apps(&self)
        -> impl Future<Output = Result<Vec<AppInfo>, CoreError>> + Send;

    /// Pull codec registry from core side (`show codecs`).
    /// W-06 dynamic codec list routing; once C side codec_registry self-registers,
    /// all mod_codecs / mod_av / future iLBC/AMR init entries show up automatically.
    /// Empty array when no codec module loaded (not CoreRejected).
    fn show_codecs(&self)
        -> impl Future<Output = Result<Vec<CodecInfo>, CoreError>> + Send;

    /// Hot-set a config key (`config.set <k> <v>`, L1, REQ-CFG-011, core side audit).
    /// Returns `ConfigSetResult` with applied/changed flags; core rejection ->
    /// [`CoreError::CoreRejected`]; key not found / illegal value etc. -> core ERR.
    fn config_set(
        &self,
        key: &str,
        value: &str,
    ) -> impl Future<Output = Result<ConfigSetResult, CoreError>> + Send;

    /// Dry-run validate a config key (`config.validate <k> <v>`, L0, REQ-CFG-011, not applied).
    /// Ok means key and value passed core-side validation; core rejection -> [`CoreError::CoreRejected`].
    fn config_validate(
        &self,
        key: &str,
        value: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// Pull recent CDR from core side (`cdr.recent [N]`, REQ-OBS-006 P1).
    /// Multi-frame dynamic output, trailing `cdrs=N` anchor line; not implemented on core ->
    /// [`CoreError::CoreRejected`] (ERR unknown command).
    fn cdr_recent(
        &self,
        limit: u32,
    ) -> impl Future<Output = Result<Vec<CdrEvent>, CoreError>> + Send;

    // ===== Security ban management (security.ban.* commands) =====

    /// `security.ban.list [filter]` — ban/watch entries (filter=IP substring search).
    fn security_ban_list(
        &self,
        filter: &str,
    ) -> impl Future<Output = Result<Vec<BanEntry>, CoreError>> + Send;

    fn security_ban_add(
        &self,
        ip: &str,
        duration_s: u64,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `security.ban.unban <ip>` — unban (clear all counts and ban state for that IP).
    fn security_ban_unban(
        &self,
        ip: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    // ===== reload commands (Web DB -> C memory, C side implements cmd_register) =====

    /// `extensions.reload <json>` — full extension table replace.
    fn reload_extensions(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `gateways.reload <json>` — full gateway/route group table replace.
    fn reload_gateways(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `trunks.reload <json>` — full trunk table replace.
    fn reload_trunks(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `dialplan-rules.reload <json>` — full dialplan rules table replace.
    fn reload_dialplan_rules(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `queues.reload <json>` — full ACD queue table replace (REQ-PBX-CC-002).
    fn reload_queues(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `conference.reload <json>` — full conference room table replace (REQ-MEET).
    fn reload_conferences(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `profiles.reload <json>` — SIP Profile table RCU atomic replace.
    fn reload_sip_profiles(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `security.blacklist.reload <json>` — full static security blacklist (IP CIDR/UA) table replace.
    fn reload_security_blacklist(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `ha.reload <json>` — reload HA groups (Core no-op, Web DB authoritative).
    fn reload_ha_groups(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `ivr.reload <json>` — reload IVR menus (Core no-op, Web DB authoritative).
    fn reload_ivr_menus(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `route_groups.reload <json>` — reload route groups (Core no-op, Web DB authoritative).
    fn reload_route_groups(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    // ===== REQ-CCMD-001 command enhancements: call-level L2 write ops + originate + status =====

    /// Generic call-level write op (uuid_kill/hold/transfer/record/answer/send_dtmf/
    /// broadcast/break/bridge — routed via cmd_registry).
    /// `action` maps to core command name (e.g. `"kill"` -> `uuid_kill`),
    /// `args` concatenated into subsequent space-separated params. Returns Ok(()) if core accepted;
    /// Call-ID not found -> [`CoreError::NotFound`]; core rejection -> [`CoreError::CoreRejected`].
    fn call_action(
        &self,
        call_id: &str,
        action: &str,
        args: &[&str],
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `send_msg <call-id> <body>` — send MESSAGE within a dialog (REQ-SIP-MSG-001).
    /// Independent from call_action because core command name has no prefix, and body may contain spaces.
    fn send_message(
        &self,
        call_id: &str,
        body: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `originate <call-url>` — initiate a new outbound call (L2). call-url format is defined by Dialplan
    /// originate command (see command enhancement doc REQ-CCMD-001). Core accepts -> Ok(());
    /// illegal params / core rejection -> [`CoreError::CoreRejected`].
    fn originate(
        &self,
        call_url: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `status` — overall status snapshot (L1, REQ-CCMD-001).
    fn status(
        &self,
    ) -> impl Future<Output = Result<StatusInfo, CoreError>> + Send;

    // ===== REQ-OAM-009: billing management read-only =====

    /// `show rates` — list all rate entries (L0).
    fn show_rates(
        &self,
    ) -> impl Future<Output = Result<RateList, CoreError>> + Send;

    /// `show balances` — list all account balances (L0).
    fn show_balances(
        &self,
    ) -> impl Future<Output = Result<AccountList, CoreError>> + Send;

    /// `show resv` — active reservations (L4v2 tick debug, L0 read-only).
    fn show_resv(
        &self,
    ) -> impl Future<Output = Result<ResvList, CoreError>> + Send;

    // ===== REQ-OAM-010: media bridge active sessions =====

    /// `show transcode` — active bridge/relay session list (L0).
    fn show_transcode(
        &self,
    ) -> impl Future<Output = Result<BridgeList, CoreError>> + Send;

    // ===== REQ-OAM-009: billing write commands (rate reload + account open/topup) =====

    /// `rate.reload <json>` — full rate table replace (RCU atomic pointer swap).
    fn reload_rates(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `accounts.reload <json>` — DB accounts full upsert (REQ-OAM-009 L1).
    /// Upsert-only: JSON array → 逐条 account_open；不删除 JSON 外账户
    /// （resv[] 里可能有活跃 reservation 需要 bill_settle 结算）。
    fn reload_accounts(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `rate_plans.reload <json>` — full rate plans table replace.
    fn reload_rate_plans(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `rate_plan_entries.reload <json>` — full rate plan entries table replace.
    fn reload_rate_plan_entries(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `rate.upsert <json>` — single rate entry upsert (JSON object).
    fn rate_upsert_json(
        &self,
        json: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `rate.delete <prefix>` — delete rate entries matching a prefix.
    fn rate_delete(
        &self,
        prefix: &str,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `account.open <key> <balance_uc> <credit_limit_uc>` — open account.
    fn account_open(
        &self,
        key: &str,
        balance_uc: i64,
        credit_limit_uc: i64,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// `account.topup <key> <delta_uc>` — account topup (can be negative = deduction).
    fn account_topup(
        &self,
        key: &str,
        delta_uc: i64,
    ) -> impl Future<Output = Result<(), CoreError>> + Send;

    /// REQ-EXT-API-002: 透明代理 —— 把任意控制命令直接发给 core 并返回原始文本输出。
    /// 等价于 nsbc_cli / fs_cli 的手动 REPL：外部系统可以执行任何已注册命令
    /// （show / uuid_* / config.* / sofia / dialplan.* / reload.* / originate 等）。
    /// 命令文本不含换行符；成功返回命令 stdout（纯文本）；core 拒绝返回
    /// CoreError::CoreRejected 含 "ERR ..." 行内容。
    fn exec_cmd(
        &self,
        cmd: &str,
    ) -> impl Future<Output = Result<String, CoreError>> + Send;
}
