//! nftables firewall synchronizer for nsbc.
//!
//! Purpose: push the core's dynamic ban list (security.ban.*) down into kernel
//! nftables so that packets from banned IPs are dropped at NIC level — before
//! they reach the nsbc UDP socket (no reactor wake-up, no slab pressure).
//!
//! Scope: this module only manages the **nsbc-auto-ban** table/chain/set.
//! All other nftables rules on the host are left untouched (operator owns them).
//!
//! Architecture (zero-dependency, std::process::Command only):
//!   Table:  inet  nsbc_ban
//!   Chain:  input    — hook input priority -100 (runs BEFORE default INPUT)
//!   Sets:   banned_ips  (ipv4) + banned_ips6 (ipv6), size 10240, auto-merge
//!   Rule:   ip saddr @banned_ips  drop comment "nsbc-auto-ban"
//!           ip6 saddr @banned_ips6 drop comment "nsbc-auto-ban"
//!
//! All mutations are idempotent — the only destructive op is `flush set banned_ips`
//! inside sync_all(), which is intentional (全量替换 = 差集，幂等).

use std::collections::BTreeSet;
use std::process::{Command, Stdio};
use std::sync::Arc;
use std::time::Duration;

use tokio::time::MissedTickBehavior;
use tracing::{error, info, warn};

use crate::coreclient::{CoreApi, CoreError};

pub const NFT_TABLE: &str = "inet nsbc_ban";
pub const NFT_CHAIN: &str = "inet nsbc_ban input";
pub const NFT_SET_V4: &str = "inet nsbc_ban banned_ips";
pub const NFT_SET_V6: &str = "inet nsbc_ban banned_ips6";

#[allow(dead_code)]
#[derive(Debug)]
pub enum FwError {
    NftMissing(String),
    NftFailed { cmd: String, stderr: String },
    #[allow(dead_code)]
    Parse(String),
    Core(CoreError),
}

impl std::fmt::Display for FwError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            FwError::NftMissing(e) => write!(f, "nft not found or not executable: {e}"),
            FwError::NftFailed { cmd, stderr } => {
                write!(f, "nft command failed ({cmd}): {stderr}")
            }
            FwError::Parse(e) => write!(f, "fw parse error: {e}"),
            FwError::Core(e) => write!(f, "core: {e}"),
        }
    }
}
impl std::error::Error for FwError {}
impl From<CoreError> for FwError {
    fn from(e: CoreError) -> Self { FwError::Core(e) }
}

impl FwError {
    fn nft_failed(cmd: &str, stderr: String) -> Self {
        Self::NftFailed {
            cmd: cmd.to_string(),
            stderr: if stderr.len() > 400 {
                let mut s = stderr;
                s.truncate(400);
                s
            } else {
                stderr
            },
        }
    }
}

#[allow(dead_code)] // 保留：单测覆盖点分四段判定，生产路径已改用 parse_ban_target
fn ipv4(s: &str) -> bool {
    // minimal: contains '.' and 4 dot-separated octets
    let parts: Vec<&str> = s.split('.').collect();
    if parts.len() != 4 {
        return false;
    }
    parts.iter().all(|p| {
        p.len() >= 1
            && p.len() <= 3
            && p.chars().all(|c| c.is_ascii_digit())
            && p.parse::<u16>().map(|v| v <= 255).unwrap_or(false)
    })
}

/// 解析单个 IP 或 CIDR，返回 `(是否 IPv4, 规范化后的 nft 元素)`。
///
/// - `40.124.187.47/24` → `40.124.187.0/24`（host 位清零：nft 的 interval set
///   要求元素是网络地址对齐，否则 `add element` 会报错）
/// - `1.2.3.4` → `1.2.3.4`
/// - 含空白 / 超长 / prefix 越界 → None
fn parse_ban_target(s: &str) -> Option<(bool, String)> {
    let s = s.trim();
    if s.is_empty() || s.len() > 64 {
        return None;
    }
    if s.contains(|c: char| c.is_whitespace()) {
        return None;
    }
    let (addr_s, prefix) = match s.split_once('/') {
        Some((a, p)) => {
            if p.is_empty() || !p.bytes().all(|b| b.is_ascii_digit()) {
                return None;
            }
            (a, Some(p.parse::<u8>().ok()?))
        }
        None => (s, None),
    };
    let ip: std::net::IpAddr = addr_s.parse().ok()?;
    let is_v4 = ip.is_ipv4();
    match prefix {
        None => Some((is_v4, ip.to_string())),
        Some(p) => {
            let max = if is_v4 { 32 } else { 128 };
            if p > max {
                return None;
            }
            let elem = match ip {
                std::net::IpAddr::V4(v4) => {
                    let m = if p == 0 { 0u32 } else { u32::MAX << (32 - p as u32) };
                    let net = std::net::Ipv4Addr::from(u32::from(v4) & m);
                    format!("{net}/{p}")
                }
                std::net::IpAddr::V6(v6) => {
                    let m = if p == 0 { 0u128 } else { u128::MAX << (128 - p as u32) };
                    let net = std::net::Ipv6Addr::from(u128::from(v6) & m);
                    format!("{net}/{p}")
                }
            };
            Some((is_v4, elem))
        }
    }
}

/// Ensure the nsbc_ban table/chain/sets exist **and exactly two drop rules**.
///
/// `nft add rule` always appends — it does NOT deduplicate identical rules.
/// The old implementation called it on every 60s sync, so a long-running
/// deployment accumulated hundreds/thousands of duplicate
/// `ip saddr @banned_ips drop` rules (every packet walks all of them).
/// Reconcile by counting our comment-tagged rules and rebuilding the chain
/// only when the count is off (also self-heals legacy duplicates).
pub fn ensure_table() -> Result<(), FwError> {
    // Quick pre-flight: is nft present and executable?
    if Command::new("nft").arg("--version").output().is_err() {
        return Err(FwError::NftMissing(
            "nft not found; install `nftables` package (apt install nftables)".into(),
        ));
    }

    // table/chain/sets — `add` returns error when exists; we ignore that.
    for stmt in [
        format!("add table {NFT_TABLE}"),
        format!("add chain {NFT_CHAIN} {{ type filter hook input priority -100; }}"),
        format!("add set {NFT_SET_V4} {{ type ipv4_addr; flags interval; size 10240; }}"),
        format!("add set {NFT_SET_V6} {{ type ipv6_addr; flags interval; size 10240; }}"),
    ] {
        // errors (e.g. "object exists") are OK
        let _ = run(&stmt);
    }

    // Reconcile rules: expected exactly one v4 + one v6 drop rule.
    if chain_rule_count() != 2 {
        let _ = run(&format!("flush chain {NFT_CHAIN}"));
        let _ = run(&format!(
            "add rule  {NFT_CHAIN} ip saddr @banned_ips drop comment \"nsbc-auto-ban\""
        ));
        let _ = run(&format!(
            "add rule  {NFT_CHAIN} ip6 saddr @banned_ips6 drop comment \"nsbc-auto-ban\""
        ));
    }
    Ok(())
}

/// Count our own rules in the input chain (`comment "nsbc-auto-ban"`).
/// Missing chain/list error is tolerated as 0 so the caller rebuilds.
fn chain_rule_count() -> usize {
    match run(&format!("list chain {NFT_CHAIN}")) {
        Ok(out) => out.lines().filter(|l| l.contains("nsbc-auto-ban")).count(),
        Err(_) => 0,
    }
}

fn run(stmt: &str) -> Result<String, FwError> {
    let out = Command::new("nft")
        .arg(stmt)
        .stdin(Stdio::null())
        .output()
        .map_err(|e| FwError::NftMissing(format!("{e}")))?;
    if !out.status.success() {
        let stderr = String::from_utf8_lossy(&out.stderr).to_string();
        // Silently tolerate "object already exists" — that's just ensure_table idempotency.
        let trimmed = stderr.trim();
        if trimmed.contains("already exists")
            || trimmed.contains("already exists.")
            || trimmed.contains("No such file or directory")
        {
            return Ok(String::new());
        }
        return Err(FwError::nft_failed(stmt, trimmed.to_string()));
    }
    Ok(String::from_utf8_lossy(&out.stdout).to_string())
}

/// Add ONE ip or CIDR to the nsbc_ban set (v4/v6 determined by parsed address).
/// CIDR host bits are zeroed so nft's interval set accepts the element.
/// No-op if already present.
pub fn add_ip(ip: &str) -> Result<(), FwError> {
    let (is_v4, elem) = parse_ban_target(ip)
        .ok_or_else(|| FwError::nft_failed("validate_ip", "invalid IP/CIDR literal".into()))?;
    let set = if is_v4 { NFT_SET_V4 } else { NFT_SET_V6 };
    run(&format!("add element {set} {{ {elem} }}"))?;
    Ok(())
}

/// Remove ONE ip or CIDR from the nsbc_ban set.
/// No-op if absent.
pub fn remove_ip(ip: &str) -> Result<(), FwError> {
    let (is_v4, elem) = parse_ban_target(ip)
        .ok_or_else(|| FwError::nft_failed("validate_ip", "invalid IP/CIDR literal".into()))?;
    let set = if is_v4 { NFT_SET_V4 } else { NFT_SET_V6 };
    let r = run(&format!("delete element {set} {{ {elem} }}"));
    // "No such file" on delete means IP wasn't in set — silent.
    match r {
        Ok(_) => Ok(()),
        Err(FwError::NftFailed { stderr, .. }) if stderr.contains("No such file") => {
            Ok(())
        }
        Err(e) => Err(e),
    }
}

/// Fetch IPs currently in the nsbc_ban set (v4 ∪ v6).
/// Parses `nft list set ...` output; empty = "No such file" silently → vec empty.
pub fn list_ips() -> Result<Vec<String>, FwError> {
    let mut all = BTreeSet::new();
    for (set, is_v4) in [(NFT_SET_V4, true), (NFT_SET_V6, false)] {
        let out = match run(&format!("list set {set}")) {
            Ok(s) => s,
            Err(FwError::NftFailed { stderr, .. }) if stderr.contains("No such file") => continue,
            Err(e) => return Err(e),
        };
        for tok in parse_elements(&out) {
            // nft 会把相邻元素合并成区间（如 a-b），按所属 set 原样保留展示；
            // 其余（单 IP 或 CIDR）按地址族过滤。
            if tok.contains('-') {
                all.insert(tok);
                continue;
            }
            if let Some((v4, _)) = parse_ban_target(&tok) {
                if v4 == is_v4 {
                    all.insert(tok);
                }
            }
        }
    }
    Ok(all.into_iter().collect())
}

/// Extract the IP literals from an `nft list set` output.
///
/// Real nft output is tab-indented and wraps long element lists:
///
/// ```text
/// \tset banned_ips {
/// \t\ttype ipv4_addr
/// \t\tsize 10240
/// \t\tflags interval
/// \t\telements = { 192.0.2.1,
/// \t\t\t     198.51.100.7 }
/// \t}
/// ```
///
/// So the `elements = {` marker is *not* at line start, and the list may span
/// several lines — match the marker anywhere and gather tokens until the
/// closing brace.
fn parse_elements(out: &str) -> Vec<String> {
    let mut ips = Vec::new();
    let mut collecting = false;
    for line in out.lines() {
        if !collecting {
            // Skip until the "elements = {" marker (nft may indent it).
            let Some(pos) = line.find("elements =") else { continue };
            let rest = &line[pos + "elements =".len()..];
            let Some(rest) = rest.trim_start().strip_prefix('{') else { continue };
            collecting = true;
            if let Some(end) = rest.find('}') {
                // Single-line form: "elements = { 1.2.3.4 }"
                collect_tokens(&rest[..end], &mut ips);
                collecting = false;
            } else {
                collect_tokens(rest, &mut ips);
            }
            continue;
        }
        // Inside the braces: stop at the closing one.
        let (body, closed) = match line.find('}') {
            Some(i) => (&line[..i], true),
            None => (line, false),
        };
        collect_tokens(body, &mut ips);
        if closed {
            collecting = false;
        }
    }
    ips
}

/// Split a fragment of nft element output into bare IP literals.
fn collect_tokens(frag: &str, out: &mut Vec<String>) {
    for tok in frag.split([',', ' ', '\t', '\n', '\r']) {
        let tok = tok.trim();
        if tok.is_empty() { continue; }
        out.push(tok.to_string());
    }
}

/// Full-replace the nsbc_ban set with `ips` (差集 = flush + add all).
/// This is the **only** write path used by the auto-sync poller — flushing the
/// set before adding guarantees old entries are removed (e.g. IPs whose ban just expired).
pub fn sync_all(ips: &[String]) -> Result<(usize, usize), FwError> {
    ensure_table()?;
    // 先全部校验再 flush：add 到非法 IP 时提前 return 会把封禁表清空
    // parse_ban_target 同时接受单 IP 与 CIDR（host 位清零），非法项直接忽略。
    let mut add_v4: Vec<String> = Vec::new();
    let mut add_v6: Vec<String> = Vec::new();
    for ip in ips {
        if let Some((is_v4, elem)) = parse_ban_target(ip) {
            if is_v4 {
                add_v4.push(elem);
            } else {
                add_v6.push(elem);
            }
        }
    }

    run(&format!("flush set {NFT_SET_V4}"))?;
    run(&format!("flush set {NFT_SET_V6}"))?;

    let mut v4 = 0usize;
    let mut v6 = 0usize;
    for ip in &add_v4 {
        run(&format!("add element {NFT_SET_V4} {{ {ip} }}"))?;
        v4 += 1;
    }
    for ip in &add_v6 {
        run(&format!("add element {NFT_SET_V6} {{ {ip} }}"))?;
        v6 += 1;
    }
    Ok((v4, v6))
}

// --------------------------------------------------------------------------
// Auto-sync background task (spawn from main.rs)
// --------------------------------------------------------------------------

/// Background loop: every `interval_s` seconds pull the core's active ban list
/// and push it into nftables. Silently skips when nft is missing or core is down —
/// those conditions are surfaced on first tick, not every tick.
pub fn spawn<C>(state: Arc<crate::AppState<C>>, interval_s: u64) -> tokio::task::JoinHandle<()>
where
    C: CoreApi + Clone + 'static,
{
    let mut interval = tokio::time::interval(Duration::from_secs(interval_s.max(5)));
    interval.set_missed_tick_behavior(MissedTickBehavior::Skip);

    tokio::spawn(async move {
        let mut warned_nft_missing = false;
        let mut warned_core_down = false;

        // ensure_table at start (fail-fast on boot misconfig).
        if let Err(e) = ensure_table() {
            warn!("fw: ensure_table failed: {e} — auto-sync disabled");
            return;
        }
        info!("fw: nsbc-auto-ban nftables sync task started, interval={interval_s}s");

        // tick immediately after boot so bans pushed by manual control.sock
        // show up in firewall within ~5s of restart.
        interval.tick().await;

        loop {
            interval.tick().await;

            // 1) pull ban list from core (remaining_s > 0 = still banned)
            let mut bans: Vec<String> = match state.core.security_ban_list("").await {
                Ok(list) => list
                    .into_iter()
                    .filter(|e| e.remaining_s > 0)
                    .map(|e| e.ip)
                    .collect::<Vec<_>>(),
                Err(e) => {
                    if !warned_core_down {
                        error!("fw: security.ban.list failed: {e}");
                        warned_core_down = true;
                    }
                    continue;
                }
            };
            warned_core_down = false;

            // 1b) 手工永久封禁（blacklist: kind=deny & rule_type=ip_cidr）也纳入 nftables。
            //     否则每轮 flush+replace 会把它们冲掉；fence_mode=0 时内核层是唯一生效层。
            if let Ok(rows) = state.db.list_enabled_security_blacklist().await {
                for r in rows {
                    if r.kind == "deny" && r.rule_type == "ip_cidr" {
                        bans.push(r.value);
                    }
                }
            }

            // 2) push to nftables
            match sync_all(&bans) {
                Ok((v4, v6)) => {
                    if !bans.is_empty() {
                        info!("fw: nftables synced {v4} v4 + {v6} v6 banned IPs");
                    }
                    warned_nft_missing = false;
                }
                Err(FwError::NftMissing(e)) => {
                    if !warned_nft_missing {
                        error!("fw: nft missing: {e} — auto-sync will keep retrying");
                        warned_nft_missing = true;
                    }
                }
                Err(e) => {
                    warn!("fw: sync_all failed: {e}");
                }
            }
        }
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Real `nft list set` output is tab-indented — the old parser required the
    /// line to start with "elements =", so it never matched and the API always
    /// reported an empty ban set.
    #[test]
    fn parse_elements_single_line_tab_indented() {
        let out = "table inet nsbc_ban {\n\tset banned_ips {\n\t\ttype ipv4_addr\n\t\tsize 10240\n\t\tflags interval\n\t\telements = { 192.0.2.1 }\n\t}\n}\n";
        assert_eq!(parse_elements(out), vec!["192.0.2.1".to_string()]);
    }

    /// nft wraps long element lists across lines.
    #[test]
    fn parse_elements_multiline_wrapped() {
        let out = "table inet nsbc_ban {\n\tset banned_ips {\n\t\ttype ipv4_addr\n\t\tsize 10240\n\t\tflags interval\n\t\telements = { 192.0.2.1,\n\t\t\t     198.51.100.7,\n\t\t\t     203.0.113.9 }\n\t}\n}\n";
        assert_eq!(
            parse_elements(out),
            vec![
                "192.0.2.1".to_string(),
                "198.51.100.7".to_string(),
                "203.0.113.9".to_string()
            ]
        );
    }

    /// Empty set — nft prints no elements line at all.
    #[test]
    fn parse_elements_empty_set() {
        let out = "table inet nsbc_ban {\n\tset banned_ips {\n\t\ttype ipv4_addr\n\t\tsize 10240\n\t\tflags interval\n\t}\n}\n";
        assert!(parse_elements(out).is_empty());
    }

    /// IPv6 set — the v6 set prints bare v6 literals.
    #[test]
    fn parse_elements_v6() {
        let out = "table inet nsbc_ban {\n\tset banned_ips6 {\n\t\ttype ipv6_addr\n\t\tsize 10240\n\t\tflags interval\n\t\telements = { 2001:db8::1 }\n\t}\n}\n";
        assert_eq!(parse_elements(out), vec!["2001:db8::1".to_string()]);
    }

    #[test]
    fn ipv4_accepts_only_dotted_quad() {
        assert!(ipv4("192.0.2.1"));
        assert!(ipv4("0.0.0.0"));
        assert!(!ipv4("192.0.2"));
        assert!(!ipv4("192.0.2.256"));
        assert!(!ipv4("2001:db8::1"));
    }
}
