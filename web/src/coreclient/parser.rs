//! 核心 obs_control 行文本协议纯函数解析层（从 coreclient.rs 拆出）。

use std::collections::BTreeMap;

use super::types::*;

/// Parse `show codecs` output (obs_control.c 表格格式):
///   codecs=19 (audio=16, video=3)
///   --- Audio Codecs ---
///   NAME          PT   RATE   CH   PTIME   DEC   ENC   SOURCE
///   PCMU           0   8000    1    20ms    ✓     ✓     built-in
///   avcodec_g722   9  16000    1    20ms    ✓     ✓     FFmpeg (mod_av)
///   ...（动态 PT 打印为 dyn，SOURCE 可含空格）
/// 兼容旧 k=v 单行格式： NAME PT=8 rate=8000 ch=1 ptime=20ms
pub(super) fn parse_show_codecs(buf: &str) -> Vec<CodecInfo> {
    let mut out = Vec::new();
    let mut media_type = "audio";
    for line in buf.lines() {
        let trimmed = line.trim();
        if trimmed.is_empty() { continue; }
        // 头行 codecs=N (audio=M, video=K)
        if trimmed.starts_with("codecs=") { continue; }
        // 分区标题 --- Audio Codecs --- / --- Video Codecs ---
        if trimmed.starts_with("---") {
            media_type = if trimmed.to_ascii_lowercase().contains("video") { "video" } else { "audio" };
            continue;
        }
        let parts: Vec<&str> = trimmed.split_whitespace().collect();
        if parts.len() < 2 { continue; }
        // 表头 NAME/PT/... 与 "(no codecs registered ...)" 提示行
        if parts[0].eq_ignore_ascii_case("NAME") || parts[0].starts_with('(') { continue; }

        if let Some(info) = parse_codec_table_row(&parts, media_type) {
            out.push(info);
        } else if let Some(info) = parse_codec_kv_line(parts[0], &parts[1..], media_type) {
            out.push(info);
        }
    }
    out
}

/// 表格行：name pt rate ch ptime dec enc source...
/// pt 为 "dyn"（动态）或静态 PT；ch 为 "-"（视频）或声道数；SOURCE 是剩余全部 token。
fn parse_codec_table_row(parts: &[&str], media_type: &str) -> Option<CodecInfo> {
    if parts.len() < 8 { return None; }
    let pt = if parts[1].eq_ignore_ascii_case("dyn") {
        None
    } else {
        Some(parts[1].parse::<u8>().ok()?)
    };
    let sample_rate: u32 = parts[2].parse().ok()?;
    let channels: u32 = if parts[3] == "-" { 0 } else { parts[3].parse().ok()? };
    let ptime_ms: u32 = parts[4].strip_suffix("ms")?.trim().parse().ok()?;
    let flag = |t: &str| t == "✓" || t.eq_ignore_ascii_case("yes");
    let source = parts[7..].join(" ");
    Some(CodecInfo {
        name: parts[0].to_string(),
        pt,
        sample_rate,
        channels,
        ptime_ms,
        decode: flag(parts[5]),
        encode: flag(parts[6]),
        source,
        media_type: media_type.to_string(),
    })
}

/// Parse k=v tokens of the C-side `show codecs` line, e.g. `PT=8 rate=8000 ch=1 ptime=20ms`.
/// rate defaults to 8000; 无法从 k=v 判断解码/编码能力，按支持处理。
fn parse_codec_kv_line(name: &str, tokens: &[&str], media_type: &str) -> Option<CodecInfo> {
    let mut pt: Option<u8> = None;
    let mut sample_rate: u32 = 8000;
    let mut channels: u32 = 1;
    let mut ptime_ms: u32 = 0;
    let mut has_kv = false;
    for t in tokens {
        if let Some(v) = t.strip_prefix("PT=") {
            pt = v.parse().ok();
            has_kv = true;
        } else if let Some(v) = t.strip_prefix("rate=") {
            if let Ok(r) = v.parse() { sample_rate = r; }
            has_kv = true;
        } else if let Some(v) = t.strip_prefix("ch=") {
            if let Ok(c) = v.parse() { channels = c; }
            has_kv = true;
        } else if let Some(v) = t.strip_prefix("ptime=") {
            if let Some(ms) = v.strip_suffix("ms") {
                if let Ok(p) = ms.parse() { ptime_ms = p; }
            }
            has_kv = true;
        }
    }
    if !has_kv { return None; }
    Some(CodecInfo {
        name: name.to_string(),
        pt,
        sample_rate,
        channels,
        ptime_ms,
        decode: true,
        encode: true,
        source: "-".to_string(),
        media_type: media_type.to_string(),
    })
}

/// Parse show apps output: header line apps=N, then each subsequent line "name  help"
/// (help can be empty).
pub(super) fn parse_show_apps(buf: &str) -> Vec<AppInfo> {
    let mut out = Vec::new();
    for line in buf.lines() {
        if let Some(rest) = line.strip_prefix("apps=") {
            if rest.trim().is_empty() { continue; }
            continue;
        }
        let trimmed = line.trim();
        if trimmed.is_empty() { continue; }
        // Skip bracket prompt "(no app registry...)"
        if trimmed.starts_with('(') && trimmed.ends_with(')') { continue; }
        // "name  help" — split on the first double space; help may contain single spaces
        let mut parts = trimmed.splitn(2, "  ");
        let name = parts.next().unwrap_or("").trim().to_string();
        let help = parts.next().unwrap_or("").trim().to_string();
        if !name.is_empty() {
            out.push(AppInfo { name, help });
        }
    }
    out
}

/// Parse `security.ban.list [filter]` response frame:
/// each line is `ent ip=X state=ban|watch fails=N remaining_s=N act_ago_s=N`,
/// trailing line `bans=N shown=M total=K` (skipped); ERR prefix -> CoreRejected.
pub fn parse_ban_list(body: &str) -> Result<Vec<BanEntry>, CoreError> {
    let mut out = Vec::new();
    for line in body.lines() {
        let line = line.trim();
        if line.is_empty() { continue; }
        if let Some(msg) = line.strip_prefix("ERR") {
            return Err(CoreError::CoreRejected(msg.trim().to_string()));
        }
        let Some(rest) = line.strip_prefix("ent ") else { continue };
        let toks: Vec<&str> = rest.split_whitespace().collect();
        let kv = |k: &str| {
            toks.iter()
                .find(|t| t.starts_with(k) && t.len() > k.len() && t.as_bytes()[k.len()] == b'=')
                .map(|t| &t[k.len() + 1..])
        };
        let (Some(ip), Some(state)) = (kv("ip"), kv("state")) else {
            return Err(CoreError::Protocol("ban ent missing ip/state".into()));
        };
        out.push(BanEntry {
            ip: ip.to_string(),
            state: state.to_string(),
            fails: kv("fails").and_then(|v| v.parse().ok()).unwrap_or(0),
            remaining_s: kv("remaining_s").and_then(|v| v.parse().ok()).unwrap_or(0),
            act_ago_s: kv("act_ago_s").and_then(|v| v.parse().ok()).unwrap_or(0),
        });
    }
    Ok(out)
}

/// Core `ERR ...` line -> [`CoreError::CoreRejected`].
pub(super) fn check_rejected(body: &str) -> Result<(), CoreError> {
    for line in body.lines() {
        let t = line.trim();
        if let Some(msg) = t.strip_prefix("ERR") {
            return Err(CoreError::CoreRejected(msg.trim().to_string()));
        }
    }
    Ok(())
}

/// Parse `nsbcd <version>`.
pub fn parse_version(body: &str) -> Result<VersionInfo, CoreError> {
    let line = body.lines().next().unwrap_or("").trim();
    let mut it = line.split_whitespace();
    match (it.next(), it.next()) {
        (Some("nsbcd"), Some(v)) if !v.is_empty() => {
            Ok(VersionInfo { core: v.to_string() })
        }
        _ => Err(CoreError::Protocol(format!("bad version response: {body:?}"))),
    }
}

/// Extract a u64 key from a single `k=v k=v ...` line.
fn kv_u64(line: &str, key: &str) -> Option<u64> {
    line.split_whitespace()
        .filter_map(|tok| tok.split_once('='))
        .find(|(k, _)| *k == key)
        .and_then(|(_, v)| v.parse::<u64>().ok())
}

/// Parse `active=N total=N failed=N` (key order insensitive; missing key is protocol error).
pub fn parse_call_counters(body: &str) -> Result<CallCounters, CoreError> {
    let line = body.lines().next().unwrap_or("");
    match (
        kv_u64(line, "active"),
        kv_u64(line, "total"),
        kv_u64(line, "failed"),
    ) {
        (Some(active), Some(total), Some(failed)) => {
            Ok(CallCounters { active, total, failed })
        }
        _ => Err(CoreError::Protocol(format!(
            "bad call counters: {body:?}"
        ))),
    }
}

/// Parse show registrations: one `reg k=v k=v ...` line per valid binding,
/// trailing line `registrations=N truncated=T` (channels=N same pattern).
pub fn parse_registrations(body: &str) -> Result<RegistrationSummary, CoreError> {
    let mut bindings = Vec::new();
    let mut total: u64 = 0;
    let mut saw_total = false;
    let mut truncated = false;
    for line in body.lines() {
        let line = line.trim();
        if let Some(rest) = line.strip_prefix("reg ") {
            let toks: Vec<&str> = rest.split_whitespace().collect();
            bindings.push(BindingEntry {
                aor: kv_opt(toks.iter().copied(), "aor").unwrap_or_default(),
                user: kv_opt(toks.iter().copied(), "user").unwrap_or_default(),
                contact: kv_opt(toks.iter().copied(), "contact").unwrap_or_default(),
                expires_sec: kv_opt(toks.iter().copied(), "expires_sec")
                    .and_then(|v| v.parse::<i64>().ok()),
                alive_sec: kv_opt(toks.iter().copied(), "alive_sec")
                    .and_then(|v| v.parse::<i64>().ok()),
                q: kv_opt(toks.iter().copied(), "q")
                    .and_then(|v| v.parse::<i64>().ok())
                    .filter(|&v| v > 0),
                /* REQ-NAT-001: NAT metadata parsing. Older C core may not yet emit these fields,
                 * kv_opt returns None -> each String field unwrap_or_default() yields empty string,
                 * integer fields become None. Frontend display handles them safely via Optional. */
                nat_detected: kv_opt(toks.iter().copied(), "nat")
                    .and_then(|v| v.parse::<i64>().ok()),
                transport: kv_opt(toks.iter().copied(), "transport").unwrap_or_default(),
                received_ip: kv_opt(toks.iter().copied(), "received_ip")
                    .map(|s| if s == "-" { String::new() } else { s.to_string() })
                    .unwrap_or_default(),
                received_port: kv_opt(toks.iter().copied(), "received_port")
                    .and_then(|v| v.parse::<i64>().ok())
                    .filter(|&v| v > 0),
                public_contact: kv_opt(toks.iter().copied(), "pub_contact")
                    .unwrap_or_default(),
            });
        } else if let Some(rest) = line.strip_prefix("registrations=") {
            let mut rest = rest.split_whitespace();
            let Some(n) = rest.next().and_then(|v| v.parse::<u64>().ok()) else {
                return Err(CoreError::Protocol(format!("bad registrations line: {line:?}")));
            };
            total = n;
            saw_total = true;
            truncated = rest.find_map(|t| t.strip_prefix("truncated="))
                .map(|v| v == "1").unwrap_or(false);
        } else if line.is_empty() {
            continue;
        }
        // Backward-compatible with old version that only outputs registrations=N (no reg lines)
        else if let Some(n) = kv_u64(line, "registrations") {
            total = n;
            saw_total = true;
        }
    }
    if !saw_total {
        return Err(CoreError::Protocol(format!("missing registrations summary: {body:?}")));
    }
    Ok(RegistrationSummary { bindings, registrations: total, truncated })
}

/// Parse `hangup <call-id>` response frame (C side obs_control cmd_hangup):
/// `OK hungup [call-id]` → Ok(())；`ERR notfound` → [`CoreError::NotFound`]；
/// Any other `ERR ...` -> [`CoreError::CoreRejected`]; contract mismatch -> Protocol.
pub fn parse_hangup(body: &str) -> Result<(), CoreError> {
    let line = body.lines().next().unwrap_or("").trim();
    if line == "OK hungup" || line.starts_with("OK hungup ") {
        Ok(())
    } else if line == "ERR notfound" {
        Err(CoreError::NotFound("call-id not found".into()))
    } else if let Some(msg) = line.strip_prefix("ERR") {
        Err(CoreError::CoreRejected(msg.trim().to_string()))
    } else {
        Err(CoreError::Protocol(format!("bad hangup response: {body:?}")))
    }
}

/// Parse `snapshot <call-id> [leg] [frames]` response (src/oam/call_commands.c
/// cmd_snapshot). Core emits one line per started job:
///   `OK snapshot job=12 leg=0 frames=1 ...`
/// fanning out to both legs when leg=-1; failures are `ERR notfound` or
/// `ERR snapshot <REASON> (leg N)` / `ERR no video on leg N`.
pub fn parse_snapshot(body: &str) -> Result<SnapshotStart, CoreError> {
    let mut jobs = Vec::new();
    let mut skipped = Vec::new();
    let mut last_err: Option<String> = None;
    for raw in body.lines() {
        let line = raw.trim();
        if line.is_empty() {
            continue;
        }
        if line == "ERR notfound" {
            return Err(CoreError::NotFound("call-id not found".into()));
        }
        if let Some(rest) = line.strip_prefix("SKIP snapshot ") {
            let mut leg = -1i32;
            let mut reason = String::from("UNKNOWN");
            for tok in rest.split_whitespace() {
                if let Some(v) = tok.strip_prefix("leg=") {
                    leg = v.parse().unwrap_or(-1);
                } else if let Some(v) = tok.strip_prefix("reason=") {
                    reason = v.to_string();
                }
            }
            skipped.push(SnapshotSkip { leg, reason });
            continue;
        }
        if let Some(rest) = line.strip_prefix("OK snapshot job=") {
            let mut job_id = 0u64;
            let mut leg = -1i32;
            let mut frames = 1u32;
            for (idx, tok) in rest.split_whitespace().enumerate() {
                if idx == 0 {
                    job_id = tok.parse().unwrap_or(0);
                } else if let Some(v) = tok.strip_prefix("leg=") {
                    leg = v.parse().unwrap_or(-1);
                } else if let Some(v) = tok.strip_prefix("frames=") {
                    frames = v.parse().unwrap_or(1);
                }
            }
            jobs.push(SnapshotJob { job_id, leg, frames });
            continue;
        }
        if let Some(msg) = line.strip_prefix("ERR") {
            last_err = Some(msg.trim().to_string());
        }
    }
    /* 双腿都没起来（例如都没协商视频）时也要把 SKIP 明细回给前端，
     * 否则只剩一条 “ERR no video on any leg”，前端无法说明是哪条腿。 */
    if !jobs.is_empty() || !skipped.is_empty() {
        return Ok(SnapshotStart { jobs, skipped });
    }
    if let Some(msg) = last_err {
        return Err(CoreError::CoreRejected(msg));
    }
    Err(CoreError::Protocol(format!("bad snapshot response: {body:?}")))
}

/// Parse `config.set <k> <v>` / `config.validate <k> <v>` response (C side obs_control
/// cmd_config_propose; see src/oam/obs_control.c):
///   `OK set <key>` / `OK unchanged <key>` → Ok(ConfigSetResult{changed})
///   `ERR ...` → CoreRejected
pub fn parse_config_set(body: &str, key: &str) -> Result<ConfigSetResult, CoreError> {
    let line = body.lines().next().unwrap_or("").trim();
    check_err_line(line)?;
    if let Some(rest) = line.strip_prefix("OK set ") {
        Ok(ConfigSetResult { key: rest.trim().to_string(), changed: true })
    } else if let Some(rest) = line.strip_prefix("OK unchanged ") {
        Ok(ConfigSetResult { key: rest.trim().to_string(), changed: false })
    } else {
        // Some core branches may return `OK set <key> <reason>`; try permissive match first
        if line.starts_with("OK set ") {
            let rest = line.strip_prefix("OK set ").unwrap_or("").trim();
            let reported_key = rest.split_whitespace().next().unwrap_or(key);
            Ok(ConfigSetResult { key: reported_key.to_string(), changed: true })
        } else if line.starts_with("OK unchanged ") {
            let rest = line.strip_prefix("OK unchanged ").unwrap_or("").trim();
            let reported_key = rest.split_whitespace().next().unwrap_or(key);
            Ok(ConfigSetResult { key: reported_key.to_string(), changed: false })
        } else {
            Err(CoreError::Protocol(format!("bad config.set response: {body:?}")))
        }
    }
}

/// Parse `config.validate <k> <v>` response:
///   `OK` / `OK valid` → Ok(())
///   `ERR ...` → CoreRejected
pub fn parse_config_validate(body: &str) -> Result<(), CoreError> {
    let line = body.lines().next().unwrap_or("").trim();
    if line == "OK" || line.starts_with("OK ") { Ok(()) }
    else if let Some(msg) = line.strip_prefix("ERR") {
        Err(CoreError::CoreRejected(msg.trim().to_string()))
    } else {
        Err(CoreError::Protocol(format!("bad config.validate response: {body:?}")))
    }
}

/// Parse `cdr.recent [N]` response frame (C side obs_control cmd_cdr_recent, P1):
/// Header may be `cdrs=N` (similar to `channels=N truncated=0` from show channels);
/// One CDR per line, key-value pairs:
///   `cdr call_id=X tenant=Y from=A to=B [trunk=T] [rec=R] dir=<in|out|int|unk>
///    phase=<start|answer|end> disp=<answered|noanswer|busy|failed|abandoned>
///    start_ms=U answer_ms=U end_ms=U billsec=U duration_s=U cause=N emergency=0|1`
/// Trailing `cdrs=N` summary anchor line possible; when no CDRs, only `cdrs=0`.
pub fn parse_cdr_recent(body: &str) -> Result<Vec<CdrEvent>, CoreError> {
    let mut cdrs = Vec::new();
    let mut skipped: u32 = 0;
    let mut first_bad = String::new();
    for line in body.lines() {
        let line = line.trim();
        if line.is_empty() { continue; }
        if let Some(msg) = line.strip_prefix("ERR") {
            return Err(CoreError::CoreRejected(msg.trim().to_string()));
        }
        if let Some(rest) = line.strip_prefix("cdr ") {
            let toks: Vec<&str> = rest.split_whitespace().collect();
            /* 单条坏记录不能让整批失败：cdr.recent 是 poller 唯一兜底通道，
             * 一条毒记录（例如扫描器 INVITE 触发 dp silent-drop，C 侧
             * fmt_one 把空 to 打成 "to=-"）会让后续每次轮询都返回 Err，
             * 直到 ring 被覆盖（CDR_RING_CAP=8192）——生产表现为
             * "cdr missing to" 每 4 分钟刷一次、poller 永久瘫痪。 */
            match parse_cdr_line(&toks) {
                Ok(c) => cdrs.push(c),
                Err(e) => {
                    skipped += 1;
                    if first_bad.is_empty() { first_bad = format!("{e} | {line}"); }
                }
            }
        }
        // Skip `cdrs=N` summary line (already parsed line by line)
    }
    if skipped > 0 {
        tracing::warn!(skipped, first_bad = %first_bad,
                       "cdr.recent: skipped malformed record(s)");
    }
    Ok(cdrs)
}

/// Single-line parsing (`cdr` prefix already stripped, remaining `k=v k=v ...` token sequence).
fn parse_cdr_line(toks: &[&str]) -> Result<CdrEvent, CoreError> {
    let kv = |k: &str| kv_opt(toks.iter().copied(), k);
    let kvi64 = |k: &str| kv_opt(toks.iter().copied(), k).and_then(|v| v.parse::<i32>().ok());
    let kvu64 = |k: &str| kv_opt(toks.iter().copied(), k).and_then(|v| v.parse::<u64>().ok()).unwrap_or(0);
    let kvu32 = |k: &str| kv_opt(toks.iter().copied(), k).and_then(|v| v.parse::<u32>().ok()).unwrap_or(0);

    let call_id = kv("call_id").ok_or_else(|| CoreError::Protocol("cdr missing call_id".into()))?;
    /* from/to 允许缺失（空串）：C 侧 fmt_one 把空值打成 "-"（kv_opt 过滤为 None），
     * 扫描器触发 dp silent-drop 的话单就是这种。与 UDS write-through 的
     * submit_cdr（空串照收）保持同口径 —— 不能因为缺 to 丢掉整条话单。 */
    let from_num = kv("from").unwrap_or_default();
    let to_num = kv("to").unwrap_or_default();
    let dir = kv("dir").unwrap_or_else(|| "unknown".into());
    let phase = kv("phase").unwrap_or_else(|| "end".into());
    let disp = kv("disp").unwrap_or_else(|| "failed".into());
    let emergency = kv_opt(toks.iter().copied(), "emergency")
        .map(|v| v == "1")
        .unwrap_or(false);

    Ok(CdrEvent {
        call_id,
        tenant: kv("tenant"),
        from_num,
        to_num,
        trunk: kv("trunk"),
        rec_path: kv("rec"),
        dir, phase, disposition: disp,
        start_ms: kvu64("start_ms"),
        answer_ms: kvu64("answer_ms"),
        end_ms: kvu64("end_ms"),
        billsec: kvu32("billsec"),
        duration_s: kvu32("duration_s"),
        cause: kvi64("cause").unwrap_or(0),
        emergency,
        /* codec/IP/threat extension fields: fmt_one (cdr.c) emits them since
         * REQ-CDR-002 completion; "-" placeholder filtered out for absent values.
         * Cores without these tokens simply yield None (backward compatible). */
        from_ip: kv_opt(toks.iter().copied(), "from_ip").filter(|v| v != "-"),
        a_peer_ip: kv_opt(toks.iter().copied(), "a_peer").filter(|v| v != "-"),
        b_peer_ip: kv_opt(toks.iter().copied(), "b_peer").filter(|v| v != "-"),
        codec_a: kv_opt(toks.iter().copied(), "codec_a").filter(|v| v != "-"),
        codec_b: kv_opt(toks.iter().copied(), "codec_b").filter(|v| v != "-"),
        is_malicious: kv_opt(toks.iter().copied(), "mal")
            .map(|v| v == "1")
            .unwrap_or(false),
        threat_reason: kv_opt(toks.iter().copied(), "threat").filter(|v| v != "-"),
    })
}

fn check_err_line(line: &str) -> Result<(), CoreError> {
    if let Some(msg) = line.strip_prefix("ERR") {
        Err(CoreError::CoreRejected(msg.trim().to_string()))
    } else { Ok(()) }
}

/// Generic uuid_* call-level write op / originate command response parsing (core cmd_registry
/// dispatch output):
///   `OK <action> [<detail>]` → Ok(())
///   `ERR notfound` / `ERR call-id not found` → [`CoreError::NotFound`]
///   `ERR ...` → [`CoreError::CoreRejected`]
///   empty response / other -> [`CoreError::Protocol`]
pub fn parse_call_action_ok_err(body: &str, target: &str) -> Result<(), CoreError> {
    let line = body.lines().next().unwrap_or("").trim();
    if line.starts_with("OK") {
        Ok(())
    } else if line == "ERR notfound" || line == "ERR call-id not found" {
        Err(CoreError::NotFound(target.to_string()))
    } else if let Some(msg) = line.strip_prefix("ERR") {
        Err(CoreError::CoreRejected(msg.trim().to_string()))
    } else if line.is_empty() {
        Err(CoreError::Protocol("empty response".into()))
    } else {
        Err(CoreError::Protocol(format!("bad response: {body:?}")))
    }
}

/// Parse `status` command output (REQ-CCMD-001 L1 read-only):
/// First line key-value pairs `status active_calls=N total=N failed=N registrations=N
/// profiles=N started_ago_ms=U` (`status` is the command line itself; core output does not include the command name,
/// directly starting from `active_calls=`); `alive=1` is the trailing anchor line.
/// Missing fields default to 0 (non-required); protocol violation (empty response / no alive anchor) returns Protocol.
pub fn parse_status(body: &str) -> Result<StatusInfo, CoreError> {
    let mut active_calls = 0u64;
    let mut total_calls = 0u64;
    let mut failed_calls = 0u64;
    let mut registrations = 0u64;
    let mut profiles = 0u64;
    let mut started_ago_ms = 0u64;
    let mut saw_alive = false;

    for line in body.lines() {
        let line = line.trim();
        if line.is_empty() { continue; }
        if line.starts_with("ERR") {
            return Err(CoreError::CoreRejected(line.strip_prefix("ERR").unwrap_or(line).trim().to_string()));
        }
        if let Some(rest) = line.strip_prefix("alive=") {
            saw_alive = rest.starts_with('1');
            continue;
        }
        // Key-value pair line: may start with "status " (command echo-back); strip then process uniformly
        let stripped = line.strip_prefix("status ").unwrap_or(line);
        for tok in stripped.split_whitespace() {
            if let Some((k, v)) = tok.split_once('=') {
                let parse_u = |s: &str| s.parse::<u64>().unwrap_or(0);
                match k {
                    "active_calls" => active_calls = parse_u(v),
                    "total_calls" => total_calls = parse_u(v),
                    "failed_calls" => failed_calls = parse_u(v),
                    "registrations" => registrations = parse_u(v),
                    "profiles" => profiles = parse_u(v),
                    "started_ago_ms" => started_ago_ms = parse_u(v),
                    _ => {} // unknown keys ignored, permissive protocol
                }
            }
        }
    }
    if !saw_alive {
        return Err(CoreError::Protocol(format!("status frame missing alive=1: {body:?}")));
    }
    Ok(StatusInfo {
        active_calls, total_calls, failed_calls, registrations,
        profiles, started_ago_ms,
    })
}

/// Parse `show rates` frame (REQ-OAM-009):
/// Header `rates=N` + one rate per line `rate prefix=X name=Y price_per_min_uc=N
/// connect_fee_uc=F bill_inc_s=I min_bill_s=M initial_s=S enabled=B`。
pub fn parse_show_rates(body: &str) -> Result<RateList, CoreError> {
    let mut rates = Vec::new();
    let mut total = 0i64;
    let mut saw_head = false;
    for line in body.lines() {
        let line = line.trim();
        if line.is_empty() { continue; }
        if let Some(msg) = line.strip_prefix("ERR") {
            return Err(CoreError::CoreRejected(msg.trim().to_string()));
        }
        if let Some(rest) = line.strip_prefix("rates=") {
            total = rest.trim().parse::<i64>().unwrap_or(0);
            saw_head = true;
        } else if let Some(rest) = line.strip_prefix("rate ") {
            let toks: Vec<&str> = rest.split_whitespace().collect();
            let prefix = kv_opt(toks.iter().copied(), "prefix")
                .ok_or_else(|| CoreError::Protocol("rate missing prefix".into()))?;
            rates.push(RateEntry {
                prefix,
                name: kv_opt(toks.iter().copied(), "name").unwrap_or_default(),
                price_per_min_uc: kv_opt(toks.iter().copied(), "price_per_min_uc")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                connect_fee_uc: kv_opt(toks.iter().copied(), "connect_fee_uc")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                bill_inc_s: kv_opt(toks.iter().copied(), "bill_inc_s")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                min_bill_s: kv_opt(toks.iter().copied(), "min_bill_s")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                initial_s: kv_opt(toks.iter().copied(), "initial_s")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                enabled: kv_opt(toks.iter().copied(), "enabled")
                    .map(|v| v == "1").unwrap_or(false),
            });
        }
    }
    if !saw_head {
        return Err(CoreError::Protocol(format!("missing rates header: {body:?}")));
    }
    Ok(RateList { rates, total })
}

/// Parse `show balances` frame: header `accounts=N` + per-line `account key=K
/// balance_uc=B reserved_uc=R credit_limit_uc=C`。
pub fn parse_show_balances(body: &str) -> Result<AccountList, CoreError> {
    let mut accounts = Vec::new();
    let mut total = 0i64;
    let mut saw_head = false;
    for line in body.lines() {
        let line = line.trim();
        if line.is_empty() { continue; }
        if let Some(msg) = line.strip_prefix("ERR") {
            return Err(CoreError::CoreRejected(msg.trim().to_string()));
        }
        if let Some(rest) = line.strip_prefix("accounts=") {
            total = rest.trim().parse::<i64>().unwrap_or(0);
            saw_head = true;
        } else if let Some(rest) = line.strip_prefix("account ") {
            let toks: Vec<&str> = rest.split_whitespace().collect();
            let key = kv_opt(toks.iter().copied(), "key")
                .ok_or_else(|| CoreError::Protocol("account missing key".into()))?;
            accounts.push(AccountBalance {
                key,
                balance_uc: kv_opt(toks.iter().copied(), "balance_uc")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                reserved_uc: kv_opt(toks.iter().copied(), "reserved_uc")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                credit_limit_uc: kv_opt(toks.iter().copied(), "credit_limit_uc")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
            });
        }
    }
    if !saw_head {
        return Err(CoreError::Protocol(format!("missing accounts header: {body:?}")));
    }
    Ok(AccountList { accounts, total })
}

/// Parse `show resv` frame (L4v2 tick debug):
/// Header `reservations=N (active=N)` + per-line
/// `resv id=I call=C acct=A billsec=B reserved_uc=R called=P trunk_id=T`.
pub fn parse_show_resv(body: &str) -> Result<ResvList, CoreError> {
    let mut reservations = Vec::new();
    let mut total = 0i64;
    let mut saw_head = false;
    for line in body.lines() {
        let line = line.trim();
        if line.is_empty() { continue; }
        if let Some(msg) = line.strip_prefix("ERR") {
            return Err(CoreError::CoreRejected(msg.trim().to_string()));
        }
        if let Some(rest) = line.strip_prefix("reservations=") {
            // "reservations=2 (active=2)" — take first token
            let head_tok = rest.split_whitespace().next().unwrap_or("0");
            total = head_tok.parse::<i64>().unwrap_or(0);
            saw_head = true;
        } else if let Some(rest) = line.strip_prefix("resv ") {
            let toks: Vec<&str> = rest.split_whitespace().collect();
            reservations.push(ResvEntry {
                id: kv_opt(toks.iter().copied(), "id")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                call: kv_opt(toks.iter().copied(), "call").unwrap_or_default(),
                acct: kv_opt(toks.iter().copied(), "acct").unwrap_or_default(),
                billsec: kv_opt(toks.iter().copied(), "billsec")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                reserved_uc: kv_opt(toks.iter().copied(), "reserved_uc")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                called: kv_opt(toks.iter().copied(), "called").unwrap_or_default(),
                trunk_id: kv_opt(toks.iter().copied(), "trunk_id")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
            });
        }
    }
    if !saw_head {
        return Err(CoreError::Protocol(format!("missing reservations header: {body:?}")));
    }
    Ok(ResvList { reservations, total })
}

/// Parse `show transcode` frame: header `sessions=N` + per-line `bridge idx=I
/// call_key=P mode=M a_rtp=A b_rtp=B pkts=N drops=D`。
pub fn parse_show_transcode(body: &str) -> Result<BridgeList, CoreError> {
    let mut sessions = Vec::new();
    let mut total = 0i64;
    let mut saw_head = false;
    for line in body.lines() {
        let line = line.trim();
        if line.is_empty() { continue; }
        if let Some(msg) = line.strip_prefix("ERR") {
            return Err(CoreError::CoreRejected(msg.trim().to_string()));
        }
        if let Some(rest) = line.strip_prefix("sessions=") {
            total = rest.trim().parse::<i64>().unwrap_or(0);
            saw_head = true;
        } else if let Some(rest) = line.strip_prefix("bridge ") {
            let toks: Vec<&str> = rest.split_whitespace().collect();
            sessions.push(BridgeSession {
                idx: kv_opt(toks.iter().copied(), "idx")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                call_key_ptr: kv_opt(toks.iter().copied(), "call_key")
                    .unwrap_or_default(),
                mode: kv_opt(toks.iter().copied(), "mode").unwrap_or_default(),
                a_rtp: kv_opt(toks.iter().copied(), "a_rtp")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                b_rtp: kv_opt(toks.iter().copied(), "b_rtp")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                pkts: kv_opt(toks.iter().copied(), "pkts")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
                drops: kv_opt(toks.iter().copied(), "drops")
                    .and_then(|v| v.parse().ok()).unwrap_or(0),
            });
        }
    }
    if !saw_head {
        return Err(CoreError::Protocol(format!("missing sessions header: {body:?}")));
    }
    Ok(BridgeList { sessions, total })
}

/// Extract a string key from `k=v k=v ...` token sequence; "-" and missing both treated as None.
fn kv_opt<'a, I, S>(toks: I, key: &str) -> Option<String>
where
    I: IntoIterator<Item = &'a S>,
    S: AsRef<str> + ?Sized + 'a,
{
    toks.into_iter()
        .filter_map(|t| t.as_ref().split_once('='))
        .find(|(k, _)| *k == key)
        .map(|(_, v)| v)
        .filter(|v| !v.is_empty() && *v != "-")
        .map(str::to_string)
}

/// Parse `show channels` frame:
/// `call a_callid=X a_state=S b_callid=Y b_state=S` (one line per call,
/// "-" -> None) + trailing line `channels=N truncated=0|1` (protocol anchor; missing one is an error).
pub fn parse_call_list(body: &str) -> Result<CallList, CoreError> {
    let mut calls = Vec::new();
    let mut summary = false;
    let mut truncated = false;
    for line in body.lines() {
        let line = line.trim();
        if let Some(rest) = line.strip_prefix("call ") {
            let toks: Vec<&str> = rest.split_whitespace().collect();
            let start_ms = kv_opt(toks.iter().copied(), "start_ms")
                .and_then(|v| v.parse::<u64>().ok());
            let answer_ms = kv_opt(toks.iter().copied(), "answer_ms")
                .and_then(|v| if v == "-" || v == "0" { None } else { v.parse::<u64>().ok() });
            let duration_ms = kv_opt(toks.iter().copied(), "duration_ms")
                .and_then(|v| v.parse::<u64>().ok());
            calls.push(CallSummary {
                a_call_id: kv_opt(toks.iter().copied(), "a_callid").filter(|v| v != "-"),
                a_state: kv_opt(toks.iter().copied(), "a_state").filter(|v| v != "-"),
                b_call_id: kv_opt(toks.iter().copied(), "b_callid").filter(|v| v != "-"),
                b_state: kv_opt(toks.iter().copied(), "b_state").filter(|v| v != "-"),
                caller: kv_opt(toks.iter().copied(), "caller").filter(|v| v != "-"),
                callee: kv_opt(toks.iter().copied(), "callee").filter(|v| v != "-"),
                start_ms,
                answer_ms,
                duration_ms,
                codec_a: kv_opt(toks.iter().copied(), "codec_a").filter(|v| v != "-"),
                codec_b: kv_opt(toks.iter().copied(), "codec_b").filter(|v| v != "-"),
                from_ip: kv_opt(toks.iter().copied(), "from_ip").filter(|v| v != "-"),
                a_peer_ip: kv_opt(toks.iter().copied(), "a_peer_ip").filter(|v| v != "-"),
                b_peer_ip: kv_opt(toks.iter().copied(), "b_peer_ip").filter(|v| v != "-"),
                rtp_loss_pct: kv_opt(toks.iter().copied(), "rtp_loss_pct")
                    .and_then(|v| if v == "-" { None } else { v.parse::<u32>().ok() }),
                rtp_jitter_ms: kv_opt(toks.iter().copied(), "rtp_jitter_ms")
                    .and_then(|v| if v == "-" { None } else { v.parse::<u32>().ok() }),
                // 核心侧：-1 = 未采集（无 relay / 尚无 RTP 统计 / BYPASS），
                // 0..5000 = 有效 MOS*1000（正常范围 1000..4500）。
                mos_x1000: kv_opt(toks.iter().copied(), "mos_x1000")
                    .and_then(|v| if v == "-" || v == "-1" { None } else { v.parse::<i32>().ok() })
                    .filter(|&v| v > 0),
            });
        } else if let Some(rest) = line.strip_prefix("channels=") {
            // channels=N truncated=T (two k=v on the same trailing line)
            let mut toks = rest.split_whitespace();
            if toks.next().and_then(|v| v.parse::<u64>().ok()).is_none() {
                return Err(CoreError::Protocol(format!("bad channels: {body:?}")));
            }
            truncated = toks
                .find_map(|t| t.strip_prefix("truncated="))
                .map(|v| v == "1")
                .unwrap_or(false);
            summary = true;
        }
    }
    if !summary {
        return Err(CoreError::Protocol(format!("missing channels summary: {body:?}")));
    }
    Ok(CallList { calls, truncated })
}

/// Parse `uuid_dump <call-id>` frame (length-framed, SDP may contain newlines):
/// Header `call a_callid=.. a_state=.. b_callid=.. b_state=..`;
/// Per leg: three groups of state/tags/media key-value lines + optional `leg N sdp_offer|sdp_answer <len>`
/// followed immediately by len bytes of raw text. Media UNAVAILABLE -> None; notfound/ERR explicitly classified.
pub fn parse_call_detail(body: &str) -> Result<CallDetail, CoreError> {
    let line0 = body.lines().next().unwrap_or("").trim();
    if line0 == "ERR notfound" {
        return Err(CoreError::NotFound("call-id not found".into()));
    }
    if let Some(msg) = line0.strip_prefix("ERR") {
        return Err(CoreError::CoreRejected(msg.trim().to_string()));
    }
    let bytes = body.as_bytes();
    let mut pos = 0usize;
    let mut head: Option<(Option<String>, Option<String>, Option<String>,
                          Option<String>)> = None;
    let mut legs = std::collections::BTreeMap::<u8, LegDump>::new();
    let mut saw_leg = false;

    while pos < bytes.len() {
        let nl = bytes[pos..]
            .iter()
            .position(|&x| x == b'\n')
            .map(|rel| pos + rel)
            .unwrap_or(bytes.len());
        let line = std::str::from_utf8(&bytes[pos..nl])
            .map_err(|_| CoreError::Protocol("non-utf8 dump header".into()))?
            .trim_end_matches('\r');
        let after_nl = if nl < bytes.len() { nl + 1 } else { bytes.len() };

        if let Some(rest) = line.strip_prefix("call ") {
            let toks: Vec<&str> = rest.split_whitespace().collect();
            head = Some((
                kv_opt(toks.iter().copied(), "a_callid"),
                kv_opt(toks.iter().copied(), "a_state"),
                kv_opt(toks.iter().copied(), "b_callid"),
                kv_opt(toks.iter().copied(), "b_state"),
            ));
            pos = after_nl;
        } else if let Some(rest) = line.strip_prefix("leg ") {
            // Line format:
            //   N state=.. proto=.. reliable=B cseq=K routes=R (no command keyword)
            //   N tags local=.. remote=..
            //   N media mode=.. gate=.. ssrc_in=.. ssrc_out=.. vq=..
            //   N sdp_offer|sdp_answer <len>
            let mut it = rest.split_whitespace();
            let n: u8 = it
                .next()
                .and_then(|s| s.parse().ok())
                .ok_or_else(|| CoreError::Protocol(format!("bad leg line: {line:?}")))?;
            let key = it.next().unwrap_or("");
            let rest_toks: Vec<&str> = it.collect();
            // First token of state line is state=X; first token of remaining lines is a command keyword.
            if key.starts_with("state=") {
                saw_leg = true;
                let mut toks = vec![key];
                toks.extend(rest_toks);
                {
                    let get = |k: &str| kv_opt(toks.iter().copied(), k);
                    let state = get("state")
                        .ok_or_else(|| CoreError::Protocol(format!("no state: {line:?}")))?;
                    let reliable = toks
                        .iter()
                        .find_map(|t| t.strip_prefix("reliable="))
                        .is_some_and(|v| v == "1");
                    let cseq = toks
                        .iter()
                        .find_map(|t| t.strip_prefix("cseq="))
                        .and_then(|v| v.parse::<i64>().ok())
                        .ok_or_else(|| CoreError::Protocol(format!("bad cseq: {line:?}")))?;
                    let routes = toks
                        .iter()
                        .find_map(|t| t.strip_prefix("routes="))
                        .and_then(|v| v.parse::<u32>().ok())
                        .unwrap_or(0);
                    let leg = legs.entry(n).or_insert_with(|| LegDump {
                        leg: n, state: String::new(), proto: String::new(),
                        reliable: false, cseq: 0, routes: 0,
                        local_tag: None, remote_tag: None,
                        offer: None, answer: None, media: LegMedia::default(),
                    });
                    leg.state = state;
                    leg.proto = get("proto").unwrap_or_else(|| "?".into());
                    leg.reliable = reliable;
                    leg.cseq = cseq;
                    leg.routes = routes;
                }
            } else if key == "tags" {
                let leg = legs.entry(n).or_insert_with(|| LegDump {
                    leg: n, state: "?".into(), proto: "?".into(),
                    reliable: false, cseq: 0, routes: 0,
                    local_tag: None, remote_tag: None,
                    offer: None, answer: None, media: LegMedia::default(),
                });
                leg.local_tag = kv_opt(rest_toks.iter().copied(), "local");
                leg.remote_tag = kv_opt(rest_toks.iter().copied(), "remote");
            } else if key == "media" {
                // UNAVAILABLE = core has no source (P0 media plane / bypass leg) -> null,
                // must not map to any estimated value.
                let val = |k: &str| {
                    kv_opt(rest_toks.iter().copied(), k)
                        .filter(|v| v != "UNAVAILABLE")
                };
                let leg = legs.entry(n).or_insert_with(|| LegDump {
                    leg: n, state: "?".into(), proto: "?".into(),
                    reliable: false, cseq: 0, routes: 0,
                    local_tag: None, remote_tag: None,
                    offer: None, answer: None, media: LegMedia::default(),
                });
                leg.media = LegMedia {
                    mode: val("mode"),
                    gate: val("gate"),
                    ssrc_in: val("ssrc_in"),
                    ssrc_out: val("ssrc_out"),
                    vq: val("vq"),
                };
            } else if key == "sdp_offer" || key == "sdp_answer" {
                let len: usize = rest_toks
                    .first()
                    .and_then(|v| v.parse().ok())
                    .ok_or_else(|| CoreError::Protocol(format!("bad sdp len: {line:?}")))?;
                let end = after_nl.checked_add(len).ok_or_else(|| {
                    CoreError::Protocol("sdp length overflow".into())
                })?;
                if end > bytes.len() {
                    return Err(CoreError::Protocol(format!(
                        "truncated sdp section: want {len} bytes")));
                }
                let raw = std::str::from_utf8(&bytes[after_nl..end])
                    .map_err(|_| CoreError::Protocol("non-utf8 sdp".into()))?
                    .to_string();
                let leg = legs.get_mut(&n).ok_or_else(|| {
                    CoreError::Protocol("sdp before leg state line".into())
                })?;
                if key == "sdp_offer" {
                    leg.offer = Some(raw);
                } else {
                    leg.answer = Some(raw);
                }
                // Core always appends a '\n' separator after raw SDP (SDP itself
                // trailing CRLF counts toward len, not part of separator).
                pos = if end < bytes.len() && bytes[end] == b'\n' {
                    end + 1
                } else {
                    end
                };
                continue;
            } else {
                return Err(CoreError::Protocol(format!("bad leg key: {line:?}")));
            }
            pos = after_nl;
        } else {
            pos = after_nl; // blank/unknown lines skipped
        }
    }

    let (a_call_id, a_state, b_call_id, b_state) = head.ok_or_else(|| {
        CoreError::Protocol(format!("missing call header: {body:?}"))
    })?;
    if !saw_leg {
        return Err(CoreError::Protocol(format!("no leg sections: {body:?}")));
    }
    Ok(CallDetail {
        a_call_id,
        a_state,
        b_call_id,
        b_state,
        legs: legs.into_values().collect(),
    })
}

/// Parse `config.get <key>` frame (two lines):
/// `config key=<k> layer=<name> secret=<0|1>` + one raw value line.
/// Sensitive key secret=1: value=None (core **** redacted, placeholder does not leak upward).
/// Note: transport trims the whole frame; scalar empty values cannot be framed (declared keys all have defaults, not expected).
pub fn parse_config_value(body: &str) -> Result<ConfigValue, CoreError> {
    let line0 = body.lines().next().unwrap_or("").trim_end();
    if line0 == "ERR notfound" {
        return Err(CoreError::NotFound("config key not found".into()));
    }
    if let Some(msg) = line0.strip_prefix("ERR") {
        return Err(CoreError::CoreRejected(msg.trim().to_string()));
    }
    let rest = line0
        .strip_prefix("config ")
        .ok_or_else(|| CoreError::Protocol(format!("bad config frame: {body:?}")))?;
    let toks: Vec<&str> = rest.split_whitespace().collect();
    let key = kv_opt(toks.iter().copied(), "key")
        .ok_or_else(|| CoreError::Protocol(format!("missing key: {body:?}")))?;
    let layer = kv_opt(toks.iter().copied(), "layer")
        .ok_or_else(|| CoreError::Protocol(format!("missing layer: {body:?}")))?;
    let secret = toks
        .iter()
        .find_map(|t| t.strip_prefix("secret="))
        .is_some_and(|v| v == "1");
    let raw = body
        .lines()
        .nth(1)
        .ok_or_else(|| CoreError::Protocol(format!("missing value line: {body:?}")))?;
    Ok(ConfigValue {
        key,
        value: if secret { None } else { Some(raw.to_string()) },
        layer,
        secret,
    })
}

/// Parse `config.export` frame: header `config-export keys=N redact=1`,
/// followed by one key per line `<dotted.key>: <value|****>` (split at first ':'; value may contain
/// spaces/':'; empty-value line `key:` is valid, value is empty string). Skip `#` comments and blank lines;
/// **** maps to None/secret=true; declared key count vs actual line count mismatch treated as protocol violation.
pub fn parse_config_export(body: &str) -> Result<ConfigExport, CoreError> {
    let mut lines = body.lines();
    let head = lines.next().unwrap_or("").trim_end();
    let rest = head
        .strip_prefix("config-export ")
        .ok_or_else(|| CoreError::Protocol(format!("bad export frame: {body:?}")))?;
    let toks: Vec<&str> = rest.split_whitespace().collect();
    let declared = toks
        .iter()
        .find_map(|t| t.strip_prefix("keys="))
        .and_then(|v| v.parse::<usize>().ok())
        .ok_or_else(|| CoreError::Protocol(format!("missing keys: {body:?}")))?;
    let redacted = toks
        .iter()
        .find_map(|t| t.strip_prefix("redact="))
        .is_some_and(|v| v == "1");
    // 限制预分配上限，防止畸形 keys=N 响应触发 capacity overflow panic / OOM
    let mut items = Vec::with_capacity(declared.min(4096));
    for line in lines {
        let line = line.trim_end();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        /* Key charset is [A-Za-z0-9._-], does not contain ':', so first ':' is the delimiter.
         * Do not require ": ": empty-value lines (e.g. ha.peer:) have no trailing space after trim_end. */
        let ci = line
            .find(':')
            .ok_or_else(|| CoreError::Protocol(format!("bad export line: {line:?}")))?;
        let key = line[..ci].trim_end();
        let val = line[ci + 1..].trim_start();
        if key.is_empty() {
            return Err(CoreError::Protocol(format!("empty export key: {body:?}")));
        }
        let secret = val == "****";
        items.push(ConfigExportItem {
            key: key.to_string(),
            value: if secret { None } else { Some(val.to_string()) },
            secret,
        });
    }
    if items.len() != declared {
        return Err(CoreError::Protocol(format!(
            "export keys mismatch: header={declared} parsed={}",
            items.len()
        )));
    }
    Ok(ConfigExport { redacted, items })
}

/// Parse Prometheus exposition into `name -> value`; skip comments/blank lines/illegal samples.
pub fn parse_metrics(body: &str) -> MetricSnapshot {
    let mut out = BTreeMap::new();
    for line in body.lines() {
        let line = line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let mut it = line.split_whitespace();
        let (Some(name), Some(value), None) = (it.next(), it.next(), it.next()) else {
            continue;
        };
        let name = name.split('{').next().unwrap_or(name);
        if let Ok(v) = value.parse::<f64>() {
            if v.is_finite() {
                out.insert(name.to_string(), v);
            }
        }
    }
    MetricSnapshot(out)
}
