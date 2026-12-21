//! 核心 UDS 传输客户端 `RealCore` 与 `CoreApi` 生产实现（从 coreclient.rs 拆出）。

use std::path::{Path, PathBuf};
use std::time::Duration;

use super::parser::*;
use super::types::*;
use super::{CoreApi, DEFAULT_SOCK_PATH};

/// RW-H1 hardening: sanitize a command argument before injecting into obs_control
/// line-text protocol. Reject spaces / newlines / control chars that would be split
/// into multiple commands by the core's whitespace tokenizer. Replace disallowed
/// chars with underscore to keep the command well-formed.
pub(super) fn sanitize_arg(s: &str) -> String {
    s.chars()
        .map(|c| {
            // 与核心 b2b_valid_callid 的字符集对齐：可打印 ASCII 原样保留，
            // 只替换空白/控制字符/非 ASCII —— 行协议只按空白切分，
            // 保留 '~' '?' '%' '#' 等标点才不会把 Call-ID 改坏。
            if ('!'..='~').contains(&c) { c } else { '_' }
        })
        .collect()
}

const PROMPT: &[u8] = b"nsbc> ";
/// Core control-socket response frame size cap.
/// show registrations with 10k+ bindings at ~260 bytes/line ≈ 2.6MB,
/// plus prompt overhead → set to 8MB to leave headroom. Core side allocates
/// its own per-command buffer matching this cap (obs_control.c REG_OUT_MAX).
#[cfg_attr(not(unix), allow(dead_code))]
const MAX_FRAME: usize = 8 * 1024 * 1024;
const DEFAULT_TIMEOUT_MS: u64 = 2000;

/// Real core client: short connection (each command is an independent frame on core side), cheap Clone for sharing config.
#[derive(Clone, Debug)]
pub struct RealCore {
    sock_path: PathBuf,
    timeout: Duration,
}

impl RealCore {
    pub fn new(sock_path: PathBuf, timeout: Duration) -> Self {
        Self { sock_path, timeout }
    }

    /// Strip `unix:` prefix — config.rs resolve_uds_path keeps this prefix,
    /// but tokio::net::UnixStream::connect needs the plain file path.
    fn to_path_buf(s: String) -> PathBuf {
        if let Some(rest) = s.strip_prefix("unix:") {
            PathBuf::from(rest)
        } else {
            PathBuf::from(s)
        }
    }

    /// Env config: `NSBC_CONTROL_SOCK` (default /var/run/nsbc/control.sock),
    /// `NSBC_CORE_TIMEOUT_MS` (default 2000ms, REQ-WEB-014).
    #[allow(dead_code)]
    pub fn from_env() -> Self {
        let sock_path = std::env::var("NSBC_CONTROL_SOCK")
            .map(Self::to_path_buf)
            .unwrap_or_else(|_| PathBuf::from(DEFAULT_SOCK_PATH));
        let timeout = std::env::var("NSBC_CORE_TIMEOUT_MS")
            .ok()
            .and_then(|v| v.parse::<u64>().ok())
            .map(Duration::from_millis)
            .unwrap_or_else(|| Duration::from_millis(DEFAULT_TIMEOUT_MS));
        Self::new(sock_path, timeout)
    }

    /// Construct from WebConfig::CoreSection (env var may still override sock path).
    /// cfg.control_sock may carry `unix:` prefix — strip uniformly.
    pub fn from_config(cfg: &crate::config::CoreSection) -> Self {
        let sock_path = std::env::var("NSBC_CONTROL_SOCK")
            .map(Self::to_path_buf)
            .unwrap_or_else(|_| {
                let raw = if cfg.control_sock.is_empty() {
                    DEFAULT_SOCK_PATH.to_string()
                } else {
                    cfg.control_sock.clone()
                };
                Self::to_path_buf(raw)
            });
        let timeout = std::env::var("NSBC_CORE_TIMEOUT_MS")
            .ok()
            .and_then(|v| v.parse::<u64>().ok())
            .map(Duration::from_millis)
            .unwrap_or_else(|| Duration::from_millis(DEFAULT_TIMEOUT_MS));
        Self::new(sock_path, timeout)
    }

    /// All reload commands: migrated from obs_control.sock line protocol to
    /// data_cmd.sock UDS frame protocol with built-in fragmentation for large
    /// payloads (e.g. extensions.reload 12.6MB JSON).
    ///
    /// Builds: derive data_cmd.sock path from uds_server default base path.
    /// Sends: line-text "<cmd_name>.reload <json>" as CMD_REQ (may fragment).
    /// Receives: raw bytes → String → check_rejected → Ok(()) or CoreRejected.
    #[cfg(unix)]
    async fn reload_via_uds(&self, cmd_name: &str, json: &str) -> Result<(), CoreError> {
        let base = crate::uds_server::default_sock_base_path();
        let base_str = base.to_string_lossy();
        let cmd_path = if let Some(dot) = base_str.rfind('.') {
            let prefix = &base_str[..dot];
            std::path::PathBuf::from(format!("{prefix}_cmd.sock"))
        } else {
            std::path::PathBuf::from(format!("{base_str}_cmd.sock"))
        };

        let cmd_text = format!("{cmd_name}.reload {json}");
        /* 所有 reload 统一 60s timeout：
         * C 侧 recv_cmd_once 是单线程 poll 循环，14 种 CMD_REQ 在 kernel queue 串行处理。
         * extensions.reload 90K entries 实测约 41s，其他小 payload 虽毫秒级但必须等
         * extensions 先处理完。push_all 改为并发 send 后，所有 RSP 会在 extensions 完后
         * 密集返回 —— 60s 足够覆盖整个串行队列处理周期。 */
        let timeout_ms = 60_000u64;
        match crate::uds_server::send_core_cmd_via_uds(&cmd_path, &cmd_text, timeout_ms).await {
            Ok(bytes) => {
                let text = String::from_utf8(bytes)
                    .map_err(|e| CoreError::Protocol(format!("non-UTF8 RSP: {e}")))?;
                check_rejected(&text)
            }
            Err(e) => Err(CoreError::Io(e)),
        }
    }

    /// Windows dev fallback: reload_via_uds is cfg(unix) only, this stub keeps
    /// the trait impl compiling on non-unix. We delegate back to obs_control
    /// send_cmd on Windows since there is no UDS transport there anyway.
    #[cfg(not(unix))]
    async fn reload_via_uds(&self, cmd_name: &str, json: &str) -> Result<(), CoreError> {
        send_cmd(&self.sock_path, self.timeout, &format!("{cmd_name}.reload {json}"))
            .await.and_then(|b| check_rejected(&b))
    }
}

impl CoreApi for RealCore {
    async fn version(&self) -> Result<VersionInfo, CoreError> {
        parse_version(&request(&self.sock_path, self.timeout, "version").await?)
    }
    async fn call_counters(&self) -> Result<CallCounters, CoreError> {
        parse_call_counters(&request(&self.sock_path, self.timeout, "show calls").await?)
    }
    async fn registrations(&self) -> Result<RegistrationSummary, CoreError> {
        parse_registrations(
            &request(&self.sock_path, self.timeout, "show registrations").await?,
        )
    }
    async fn metrics(&self) -> Result<MetricSnapshot, CoreError> {
        Ok(parse_metrics(
            &request(&self.sock_path, self.timeout, "stats").await?,
        ))
    }
    async fn list_calls(&self) -> Result<CallList, CoreError> {
        parse_call_list(
            &request(&self.sock_path, self.timeout, "show channels").await?,
        )
    }
    async fn call_detail(&self, call_id: &str) -> Result<CallDetail, CoreError> {
        // Same as hangup: notfound must map to 404; use send_cmd, skip the unified ERR pre-check.
        let cmd = format!("uuid_dump {}", sanitize_arg(call_id));
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_call_detail(&body)
    }
    async fn config_get(&self, key: &str) -> Result<ConfigValue, CoreError> {
        // Read-only but must self-dispatch notfound -> 404 (invalid key is blocked earlier by routing layer).
        let cmd = format!("config.get {}", sanitize_arg(key));
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_config_value(&body)
    }
    async fn config_export(&self) -> Result<ConfigExport, CoreError> {
        // Pure read-only with no notfound semantics: ERR is pre-checked as CoreRejected by request().
        parse_config_export(
            &request(&self.sock_path, self.timeout, "config.export").await?,
        )
    }
    async fn hangup(&self, call_id: &str) -> Result<(), CoreError> {
        // Build command string as owned first so we do not borrow input params across await; call_id validity
        // (length/charset) is validated twice by routing layer and core; transport layer only sends faithfully.
        let cmd = format!("hangup {}", sanitize_arg(call_id));
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_hangup(&body)
    }
    async fn snapshot(
        &self,
        call_id: &str,
        leg: Option<i32>,
        frames: Option<u32>,
    ) -> Result<SnapshotStart, CoreError> {
        // Core syntax: `snapshot <call-id> [leg] [frames]` — positional, so an
        // explicit frames value requires a leg placeholder (-1 = both legs).
        let mut cmd = format!("snapshot {}", sanitize_arg(call_id));
        if let Some(f) = frames {
            cmd.push_str(&format!(" {} {f}", leg.unwrap_or(-1)));
        } else if let Some(l) = leg {
            cmd.push_str(&format!(" {l}"));
        }
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_snapshot(&body)
    }
    async fn dialplan_apps(&self) -> Result<Vec<AppInfo>, CoreError> {
        // show apps -> header apps=N + each line "name  help"; when dialplan module is not loaded
        // output is "(no app registry ...)", parse_show_apps skips it and returns empty array.
        let body = send_cmd(&self.sock_path, self.timeout, "show apps").await?;
        Ok(parse_show_apps(&body))
    }
    async fn show_codecs(&self) -> Result<Vec<CodecInfo>, CoreError> {
        // show codecs -> header "codecs=N (audio=.., video=..)" + audio/video 两张表
        // (NAME PT RATE CH PTIME DEC ENC SOURCE)；when codec module not loaded output is
        // "(no codecs registered ...)", parse_show_codecs skips it and returns empty array.
        let body = send_cmd(&self.sock_path, self.timeout, "show codecs").await?;
        Ok(parse_show_codecs(&body))
    }
    async fn config_set(&self, key: &str, value: &str) -> Result<ConfigSetResult, CoreError> {
        // split_kv splits key from value at first space; value may contain spaces;
        // Empty value (deletion) is expressed by a trailing space in `config.set <key> `.
        let cmd = format!("config.set {} {}", sanitize_arg(key), sanitize_arg(value));
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_config_set(&body, key)
    }
    async fn config_validate(&self, key: &str, value: &str) -> Result<(), CoreError> {
        let cmd = format!("config.validate {} {}", sanitize_arg(key), sanitize_arg(value));
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_config_validate(&body)
    }
    async fn cdr_recent(&self, limit: u32) -> Result<Vec<CdrEvent>, CoreError> {
        let cmd = if limit > 0 { format!("cdr.recent {limit}") } else { "cdr.recent".into() };
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_cdr_recent(&body)
    }
    async fn security_ban_list(&self, filter: &str) -> Result<Vec<BanEntry>, CoreError> {
        let cmd = if filter.is_empty() {
            "security.ban.list".to_string()
        } else {
            format!("security.ban.list {}", sanitize_arg(filter))
        };
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_ban_list(&body)
    }
    async fn security_ban_add(&self, ip: &str, duration_s: u64) -> Result<(), CoreError> {
        let dur_str = if duration_s == 0 {
            String::new()
        } else {
            format!(" {duration_s}")
        };
        let cmd = format!("security.ban.add {}{}", sanitize_arg(ip), dur_str);
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        if body.trim_start().starts_with("OK") {
            Ok(())
        } else {
            let msg = body.trim().strip_prefix("ERR").unwrap_or(body.trim());
            Err(CoreError::CoreRejected(msg.trim().to_string()))
        }
    }
    async fn security_ban_unban(&self, ip: &str) -> Result<(), CoreError> {
        let cmd = format!("security.ban.unban {}", sanitize_arg(ip));
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        if body.trim_start().starts_with("OK") {
            Ok(())
        } else {
            // "ERR security.ban.unban ip=X not found" etc.
            let msg = body.trim().strip_prefix("ERR").unwrap_or(body.trim());
            Err(CoreError::CoreRejected(msg.trim().to_string()))
        }
    }

    async fn reload_extensions(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("extensions", json).await
    }
    async fn reload_gateways(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("gateways", json).await
    }
    async fn reload_trunks(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("trunks", json).await
    }
    async fn reload_dialplan_rules(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("dialplan-rules", json).await
    }
    async fn reload_queues(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("queues", json).await
    }
    async fn reload_conferences(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("conference", json).await
    }
    async fn reload_sip_profiles(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("profiles", json).await
    }
    async fn reload_security_blacklist(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("security.blacklist", json).await
    }

    async fn reload_ha_groups(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("ha", json).await
    }
    async fn reload_ivr_menus(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("ivr", json).await
    }
    async fn reload_route_groups(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("route_groups", json).await
    }

    async fn call_action(
        &self,
        call_id: &str,
        action: &str,
        args: &[&str],
    ) -> Result<(), CoreError> {
        // Build `uuid_<action> <call_id> <args...>`（消毒 action/call_id/args 防空白分词参数注入）
        let act = sanitize_arg(action);
        let cid = sanitize_arg(call_id);
        let args_str = if args.is_empty() {
            String::new()
        } else {
            args.iter().map(|a| sanitize_arg(a)).collect::<Vec<_>>().join(" ")
        };
        let cmd = if args_str.is_empty() {
            format!("uuid_{act} {cid}")
        } else {
            format!("uuid_{act} {cid} {args_str}")
        };
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_call_action_ok_err(&body, call_id)
    }

    async fn send_message(&self, call_id: &str, body: &str) -> Result<(), CoreError> {
        // send_msg <call-id> <body>：C 侧把 argv[2..] 用空格拼回正文，
        // 因此空格/中文必须原样保留；只把会破坏行协议的 \r\n\0 换成空格。
        let clean_body: String = body
            .chars()
            .map(|c| if c == '\r' || c == '\n' || c == '\0' { ' ' } else { c })
            .collect();
        let cmd = format!("send_msg {} {}", sanitize_arg(call_id), clean_body);
        let resp = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_call_action_ok_err(&resp, call_id)
    }

    async fn originate(&self, call_url: &str) -> Result<(), CoreError> {
        let cmd = format!("originate {}", sanitize_arg(call_url));
        let body = send_cmd(&self.sock_path, self.timeout, &cmd).await?;
        parse_call_action_ok_err(&body, call_url)
    }

    async fn status(&self) -> Result<StatusInfo, CoreError> {
        parse_status(&request(&self.sock_path, self.timeout, "status").await?)
    }

    async fn show_rates(&self) -> Result<RateList, CoreError> {
        let body = request(&self.sock_path, self.timeout, "show rates").await?;
        parse_show_rates(&body)
    }

    async fn show_balances(&self) -> Result<AccountList, CoreError> {
        let body = request(&self.sock_path, self.timeout, "show balances").await?;
        parse_show_balances(&body)
    }

    async fn show_resv(&self) -> Result<ResvList, CoreError> {
        let body = request(&self.sock_path, self.timeout, "show resv").await?;
        parse_show_resv(&body)
    }

    async fn show_transcode(&self) -> Result<BridgeList, CoreError> {
        let body = request(&self.sock_path, self.timeout, "show transcode").await?;
        parse_show_transcode(&body)
    }

    async fn reload_rates(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("rate", json).await
    }
    async fn reload_accounts(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("accounts", json).await
    }
    async fn reload_rate_plans(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("rate_plans", json).await
    }
    async fn reload_rate_plan_entries(&self, json: &str) -> Result<(), CoreError> {
        self.reload_via_uds("rate_plan_entries", json).await
    }
    async fn rate_upsert_json(&self, json: &str) -> Result<(), CoreError> {
        send_cmd(&self.sock_path, self.timeout, &format!("rate.upsert {json}"))
            .await.and_then(|b| check_rejected(&b))
    }
    async fn rate_delete(&self, prefix: &str) -> Result<(), CoreError> {
        let p = sanitize_arg(prefix);
        send_cmd(&self.sock_path, self.timeout, &format!("rate.delete {p}"))
            .await.and_then(|b| check_rejected(&b))
    }
    async fn account_open(&self, key: &str, balance_uc: i64, credit_limit_uc: i64) -> Result<(), CoreError> {
        let k = sanitize_arg(key);
        send_cmd(&self.sock_path, self.timeout, &format!("account.open {k} {balance_uc} {credit_limit_uc}"))
            .await.and_then(|b| check_rejected(&b))
    }
    async fn account_topup(&self, key: &str, delta_uc: i64) -> Result<(), CoreError> {
        let k = sanitize_arg(key);
        send_cmd(&self.sock_path, self.timeout, &format!("account.topup {k} {delta_uc}"))
            .await.and_then(|b| check_rejected(&b))
    }

    /// REQ-EXT-API-002: 透明代理 —— 任意命令直送 core。
    /// 不做 check_rejected：ERR 行也是命令输出的一部分（外部调用方自己判断），
    /// 我们只在 UDS 连接/I/O/超时 三类底层错误上返回 Err。
    async fn exec_cmd(&self, cmd: &str) -> Result<String, CoreError> {
        // 防御：去换行 + 限长（避免注入多行命令）
        let mut clean: String = cmd.chars().filter(|c| *c != '\n' && *c != '\r').collect();
        if clean.len() > 4096 {
            // Truncate on a UTF-8 char boundary — slicing at a byte offset can panic
            // when it lands inside a multi-byte character.
            let mut end = 4096usize;
            while end > 0 && !clean.is_char_boundary(end) {
                end -= 1;
            }
            clean.truncate(end);
        }
        send_cmd(&self.sock_path, self.timeout, &clean).await
    }
}

/// Send a single command and return response text before the prompt (already trimmed, ERR lines already classified).
async fn request(
    sock: &Path,
    timeout: Duration,
    cmd: &str,
) -> Result<String, CoreError> {
    let body = send_cmd(sock, timeout, cmd).await?;
    check_rejected(&body)?;
    Ok(body)
}

/// Only fetch response text, do not pre-check ERR (write commands need to distinguish ERR semantics, e.g. notfound->404).
async fn send_cmd(
    sock: &Path,
    timeout: Duration,
    cmd: &str,
) -> Result<String, CoreError> {
    // 统一入口防御：CR/LF/NUL 会被 C 侧按行/按 C 字符串解析成第二条命令，直接拒发。
    if cmd.bytes().any(|b| b == b'\r' || b == b'\n' || b == 0) {
        return Err(CoreError::Protocol(
            "command contains CR/LF/NUL — refusing to send".into(),
        ));
    }
    let buf = request_raw(sock, timeout, cmd).await?;
    let text = String::from_utf8(buf).map_err(|e| CoreError::Protocol(e.to_string()))?;
    Ok(text
        .split(str::from_utf8(PROMPT).unwrap_or("nsbc> "))
        .next()
        .unwrap_or("")
        .trim()
        .to_string())
}

/// UDS transport (unix targets only): connect -> drain connection banner -> send command -> read until next prompt.
#[cfg(unix)]
async fn request_raw(
    sock: &Path,
    timeout: Duration,
    cmd: &str,
) -> Result<Vec<u8>, CoreError> {
    use tokio::io::AsyncWriteExt;
    use tokio::net::UnixStream;

    let mut stream = match tokio::time::timeout(timeout, UnixStream::connect(sock)).await {
        Ok(Ok(s)) => s,
        Ok(Err(e)) => return Err(CoreError::Connect(e.to_string())),
        Err(_) => return Err(CoreError::Timeout),
    };

    // Banner ends at first prompt; drain but do not parse (version mismatch does not affect subsequent commands).
    let mut banner = Vec::new();
    read_until_prompt(&mut stream, timeout, &mut banner).await?;

    stream
        .write_all(cmd.as_bytes())
        .await
        .map_err(|e| CoreError::Io(e.to_string()))?;
    stream
        .write_all(b"\n")
        .await
        .map_err(|e| CoreError::Io(e.to_string()))?;

    let mut body = Vec::new();
    read_until_prompt(&mut stream, timeout, &mut body).await?;
    Ok(body)
}

#[cfg(unix)]
async fn read_until_prompt<R: tokio::io::AsyncRead + Unpin>(
    r: &mut R,
    timeout: Duration,
    buf: &mut Vec<u8>,
) -> Result<(), CoreError> {
    use tokio::io::AsyncReadExt;

    let mut chunk = [0u8; 1024];
    loop {
        let n = match tokio::time::timeout(timeout, r.read(&mut chunk)).await {
            Ok(Ok(0)) => return Err(CoreError::Protocol(
                "connection closed before prompt".into(),
            )),
            Ok(Ok(n)) => n,
            Ok(Err(e)) => return Err(CoreError::Io(e.to_string())),
            Err(_) => return Err(CoreError::Timeout),
        };
        buf.extend_from_slice(&chunk[..n]);
        if buf.windows(PROMPT.len()).any(|w| w == PROMPT) {
            return Ok(());
        }
        if buf.len() > MAX_FRAME {
            return Err(CoreError::Protocol("oversized control frame".into()));
        }
    }
}

/// Non-unix target (Windows dev machine): transport does not compile, explicitly Unsupported,
/// parsing layer and routing logic can still build and test on this machine.
#[cfg(not(unix))]
async fn request_raw(
    _sock: &Path,
    _timeout: Duration,
    _cmd: &str,
) -> Result<Vec<u8>, CoreError> {
    Err(CoreError::Unsupported(
        "core UDS control transport is only built on unix targets",
    ))
}
