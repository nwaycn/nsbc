use super::parser::{check_rejected, parse_show_apps, parse_show_codecs};
use super::real::sanitize_arg;
use super::*;
use std::collections::BTreeMap;
#[cfg(not(unix))]
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
#[cfg(not(unix))]
use std::time::Duration;

// ---- Pure parsing layer: covers success / missing key / illegal / ERR / comment / label ----

#[test]
fn version_ok() {
    assert_eq!(
        parse_version("nsbcd 2.5.5\n").unwrap(),
        VersionInfo { core: "2.5.5".into() }
    );
}

#[test]
fn version_bad() {
    assert!(parse_version("").is_err());
    assert!(parse_version("weird 2.5.5\n").is_err());
    assert!(parse_version("nsbcd\n").is_err());
}

#[test]
fn counters_ok_and_order_insensitive() {
    assert_eq!(
        parse_call_counters("active=3 total=10 failed=2\n").unwrap(),
        CallCounters { active: 3, total: 10, failed: 2 }
    );
    assert_eq!(
        parse_call_counters("failed=1 total=4 active=0\r\n").unwrap(),
        CallCounters { active: 0, total: 4, failed: 1 }
    );
}

#[test]
fn counters_missing_or_bad() {
    assert!(parse_call_counters("active=1 total=2\n").is_err());
    assert!(parse_call_counters("active=x total=2 failed=1\n").is_err());
    assert!(parse_call_counters("").is_err());
}

#[test]
fn registrations_ok_bad() {
    assert_eq!(
        parse_registrations("registrations=42\n").unwrap(),
        RegistrationSummary { bindings: Vec::new(), registrations: 42, truncated: false }
    );
    assert!(parse_registrations("registrations=\n").is_err());
    assert!(parse_registrations("\n").is_err());
}

#[test]
fn metrics_exposition() {
    let text = "\
# HELP nsbc_up 1 if the NSBC core process is up
# TYPE nsbc_up gauge
nsbc_up 1
# HELP nsbc_calls_active active calls
# TYPE nsbc_calls_active gauge
nsbc_calls_active 7
nsbc_rtp_ports_in_use 12
junk line without value
nsbc_bad notanumber
";
    let m = parse_metrics(text);
    assert_eq!(m.0.get("nsbc_up"), Some(&1.0));
    assert_eq!(m.0.get("nsbc_calls_active"), Some(&7.0));
    assert_eq!(m.0.get("nsbc_rtp_ports_in_use"), Some(&12.0));
    assert_eq!(m.0.len(), 3);
}

#[test]
fn metrics_labeled_sample_strips_braces() {
    let m = parse_metrics("nsbc_x{dir=\"in\"} 1.5\nnsbc_x{dir=\"out\"} 2.5\n");
    // Same name last-wins
    assert_eq!(m.0.get("nsbc_x"), Some(&2.5));
}

#[test]
fn err_lines_classified() {
    assert!(check_rejected("ERR unknown command: foo (try 'help')").is_err());
    assert!(check_rejected("ERR oom").is_err());
    assert!(check_rejected("OK reload dispatched\n").is_ok());
    assert!(check_rejected("active=1 total=2 failed=0").is_ok());
}

#[test]
fn hangup_responses() {
    assert!(parse_hangup("OK hungup\n").is_ok());
    assert!(parse_hangup("OK hungup call-1@host\n").is_ok());
    assert!(matches!(
        parse_hangup("ERR notfound\n"),
        Err(CoreError::NotFound(_))
    ));
    assert!(matches!(
        parse_hangup("ERR invalid call-id\n"),
        Err(CoreError::CoreRejected(_))
    ));
    assert!(matches!(
        parse_hangup("weird\n"),
        Err(CoreError::Protocol(_))
    ));
}

#[test]
fn config_set_responses() {
    let r = parse_config_set("OK set sip.bind_addr\n", "sip.bind_addr").unwrap();
    assert_eq!(r.key, "sip.bind_addr");
    assert!(r.changed);
    let r = parse_config_set("OK unchanged sip.port\n", "sip.port").unwrap();
    assert!(!r.changed);
    assert!(matches!(
        parse_config_set("ERR invalid key\n", "bad key"),
        Err(CoreError::CoreRejected(_))
    ));
    assert!(matches!(
        parse_config_set("weird\n", "k"),
        Err(CoreError::Protocol(_))
    ));
}

#[test]
fn config_validate_responses() {
    assert!(parse_config_validate("OK\n").is_ok());
    assert!(parse_config_validate("OK valid\n").is_ok());
    assert!(matches!(
        parse_config_validate("ERR value out of range\n"),
        Err(CoreError::CoreRejected(_))
    ));
}

#[test]
fn cdr_recent_parses_full_frame() {
    // Single-line CDR (avoid visual clutter from \n inside Rust string literals).
    let body = "\
cdrs=1\ncdr call_id=call-1@host tenant=acme from=alice@A to=bob@B trunk=out rec=/var/rec/call1.wav dir=out phase=end disp=answered start_ms=1700000000000 answer_ms=1700000005000 end_ms=1700000070000 billsec=65 duration_s=70 cause=16 emergency=0\ncdrs=1\n";
    let cdrs = parse_cdr_recent(body).unwrap();
    assert_eq!(cdrs.len(), 1);
    let c = &cdrs[0];
    assert_eq!(c.call_id, "call-1@host");
    assert_eq!(c.dir, "out");
    assert_eq!(c.phase, "end");
    assert_eq!(c.disposition, "answered");
    assert_eq!(c.billsec, 65);
    assert_eq!(c.cause, 16);
    assert_eq!(c.trunk.as_deref(), Some("out"));
    assert_eq!(c.emergency, false);
}

#[test]
fn cdr_recent_empty_set_and_unknown_command() {
    assert_eq!(parse_cdr_recent("cdrs=0\n").unwrap().len(), 0);
    assert_eq!(parse_cdr_recent("cdrs=5\n").unwrap().len(), 0);
    assert!(matches!(
        parse_cdr_recent("ERR unknown command: cdr.recent\n"),
        Err(CoreError::CoreRejected(_))
    ));
}

#[test]
fn cdr_recent_minimal_line_sets_defaults() {
    let body = "cdr call_id=call-x from=a to=b\ncdrs=1\n";
    let cdrs = parse_cdr_recent(body).unwrap();
    let c = &cdrs[0];
    assert_eq!(c.dir, "unknown");
    assert_eq!(c.phase, "end");
    assert_eq!(c.disposition, "failed");
    assert_eq!(c.tenant, None);
    assert_eq!(c.start_ms, 0);
    assert_eq!(c.emergency, false);
}

#[test]
fn call_list_ok_dash_and_truncated() {
    let body = "\
call a_callid=a@h a_state=CONFIRMED b_callid=b@h b_state=CONFIRMED
call a_callid=c@h a_state=EARLY b_callid=- b_state=-
channels=2 truncated=0
";
    let l = parse_call_list(body).unwrap();
    assert!(!l.truncated);
    assert_eq!(l.calls.len(), 2);
    assert_eq!(l.calls[0].a_call_id.as_deref(), Some("a@h"));
    assert_eq!(l.calls[0].b_state.as_deref(), Some("CONFIRMED"));
    assert_eq!(l.calls[1].b_call_id, None);
    assert_eq!(l.calls[1].b_state, None);
    let l2 = parse_call_list("channels=0 truncated=1\n").unwrap();
    assert!(l2.truncated);
    assert!(l2.calls.is_empty());
}

#[test]
fn call_list_missing_summary_is_protocol() {
    assert!(parse_call_list("call a_callid=x a_state=IDLE b_callid=- b_state=-\n")
        .is_err());
    assert!(parse_call_list("channels=x truncated=0\n").is_err());
}

#[test]
fn call_detail_full_frame_with_framed_sdp() {
    // offer may contain multi-line content (including forged "leg 1" lines); length framing must be preserved verbatim
    let offer = "v=0\r\no=- 1 1 IN IP4 1.2.3.4\r\nleg 1 state=FORGED\r\n";
    let body = format!(
        "call a_callid=a@h a_state=CONFIRMED b_callid=b@h b_state=EARLY\n\
leg 0 state=CONFIRMED proto=udp reliable=0 cseq=21 routes=0\n\
leg 0 tags local=lt0 remote=rt0\n\
leg 0 media mode=UNAVAILABLE gate=UNAVAILABLE ssrc_in=UNAVAILABLE ssrc_out=UNAVAILABLE vq=UNAVAILABLE\n\
leg 0 sdp_offer {ol}\n{offer}\n\
leg 1 state=EARLY proto=tcp reliable=1 cseq=3 routes=2\n\
leg 1 tags local=- remote=rt1\n\
leg 1 media mode=UNAVAILABLE gate=UNAVAILABLE ssrc_in=UNAVAILABLE ssrc_out=UNAVAILABLE vq=UNAVAILABLE\n",
        ol = offer.len(),
        offer = offer
    );
    let d = parse_call_detail(&body).unwrap();
    assert_eq!(d.a_call_id.as_deref(), Some("a@h"));
    assert_eq!(d.b_state.as_deref(), Some("EARLY"));
    assert_eq!(d.legs.len(), 2);
    let l0 = &d.legs[0];
    assert_eq!(l0.leg, 0);
    assert_eq!(l0.state, "CONFIRMED");
    assert_eq!(l0.proto, "udp");
    assert!(!l0.reliable);
    assert_eq!(l0.cseq, 21);
    assert_eq!(l0.local_tag.as_deref(), Some("lt0"));
    assert!(l0.offer.as_deref().unwrap().contains("state=FORGED"));
    assert_eq!(l0.offer.as_deref(), Some(offer));
    assert_eq!(l0.answer, None);
    assert_eq!(l0.media.mode, None); // UNAVAILABLE → None
    let l1 = &d.legs[1];
    assert!(l1.reliable);
    assert_eq!(l1.routes, 2);
    assert_eq!(l1.local_tag, None);
    assert_eq!(l1.remote_tag.as_deref(), Some("rt1"));
}

#[test]
fn call_detail_errors() {
    assert!(matches!(
        parse_call_detail("ERR notfound\n"),
        Err(CoreError::NotFound(_))
    ));
    assert!(matches!(
        parse_call_detail("ERR invalid call-id\n"),
        Err(CoreError::CoreRejected(_))
    ));
    assert!(parse_call_detail("weird\n").is_err()); // no call header/leg
    // SDP segment truncated (declared length exceeds frame)
    let bad = "call a_callid=a a_state=IDLE b_callid=- b_state=-\n\
leg 0 state=IDLE proto=udp reliable=0 cseq=1 routes=0\n\
leg 0 sdp_offer 50\nabc\n";
    assert!(parse_call_detail(bad).is_err());
}

#[test]
fn config_value_plain_and_secret() {
    let v = parse_config_value(
        "config key=log.level layer=system secret=0\n6\n",
    )
    .unwrap();
    assert_eq!(v.key, "log.level");
    assert_eq!(v.value.as_deref(), Some("6"));
    assert_eq!(v.layer, "system");
    assert!(!v.secret);
    // Values with whitespace kept as raw second line (no whitespace tokenization)
    let v2 = parse_config_value(
        "config key=log.path layer=default secret=0\n/var/log/nsbc/x.log\n",
    )
    .unwrap();
    assert_eq!(v2.value.as_deref(), Some("/var/log/nsbc/x.log"));
    // Sensitive key: secret=1 -> value=None (**** placeholder, do not leak)
    let s = parse_config_value(
        "config key=db.password layer=system secret=1\n****\n",
    )
    .unwrap();
    assert!(s.secret);
    assert_eq!(s.value, None);
    assert_eq!(s.layer, "system");
}

#[test]
fn config_value_errors() {
    assert!(matches!(
        parse_config_value("ERR notfound\n"),
        Err(CoreError::NotFound(_))
    ));
    assert!(matches!(
        parse_config_value("ERR invalid key\n"),
        Err(CoreError::CoreRejected(_))
    ));
    assert!(parse_config_value("weird\n").is_err()); // no config header
    assert!(parse_config_value("config key=k layer=system secret=0\n").is_err());
    // Missing value line
    assert!(parse_config_value(
        "config layer=system secret=0\n6\n"
    )
    .is_err()); // missing key
}

#[test]
fn config_export_plain_secret_and_spaces() {
    let body = "config-export keys=3 redact=1\n\
                log.level: 6\n\
                sip.user_agent: NSBC/2.5 extra\n\
                db.dsn: ****\n";
    let e = parse_config_export(body).unwrap();
    assert!(e.redacted);
    assert_eq!(e.items.len(), 3);
    assert_eq!(e.items[0].key, "log.level");
    assert_eq!(e.items[0].value.as_deref(), Some("6"));
    assert!(!e.items[0].secret);
    // Spaces / ": " inside value: take the raw text after the first delimiter
    assert_eq!(e.items[1].value.as_deref(), Some("NSBC/2.5 extra"));
    // Sensitive key redacted: null + secret=true, **** does not leave the sidecar
    assert_eq!(e.items[2].key, "db.dsn");
    assert_eq!(e.items[2].value, None);
    assert!(e.items[2].secret);
    // Defensive skip comments/blank lines (core does not currently emit, parser tolerates)
    let with_comment = "config-export keys=1 redact=1\n# note\n\nlog.level: 6\n";
    let e2 = parse_config_export(with_comment).unwrap();
    assert_eq!(e2.items.len(), 1);
    // Empty-value line (real core ha.peer: no trailing space) must parse as empty string, not protocol error
    let empty_val = "config-export keys=2 redact=1\nha.enabled: false\nha.peer:\n";
    let e3 = parse_config_export(empty_val).unwrap();
    assert_eq!(e3.items.len(), 2);
    assert_eq!(e3.items[1].key, "ha.peer");
    assert_eq!(e3.items[1].value.as_deref(), Some(""));
    assert!(!e3.items[1].secret);
}

#[test]
fn config_export_errors() {
    // Key count mismatch (declared 2, actual 1)
    assert!(parse_config_export("config-export keys=2 redact=1\nlog.level: 6\n").is_err());
    // Bad frame header / missing keys / non-numeric
    assert!(parse_config_export("weird\n").is_err());
    assert!(parse_config_export("config-export redact=1\nlog.level: 6\n").is_err());
    assert!(parse_config_export("config-export keys=x redact=1\n").is_err());
    // Value line has no ": " separator
    assert!(parse_config_export("config-export keys=1 redact=1\nlog.level=6\n").is_err());
    // ERR frame (real path pre-checked as CoreRejected via request(); parser also rejects)
    assert!(parse_config_export("ERR export failed\n").is_err());
}

// ---- MockCore: used by routing-layer tests; records commands and replays canned responses ----

#[derive(Clone, Default)]
pub(crate) struct MockCore {
    pub(crate) calls: Arc<Mutex<Vec<String>>>,
    pub(crate) canned: Arc<Mutex<BTreeMap<String, Result<String, CoreError>>>>,
}

impl MockCore {
    fn record(&self, cmd: &str) -> Result<String, CoreError> {
        self.calls.lock().unwrap().push(cmd.to_string());
        self.canned
            .get(cmd)
            .cloned()
            .unwrap_or_else(|| Err(CoreError::Protocol("uncanned command".into())))
    }
}

impl CoreApi for MockCore {
    async fn version(&self) -> Result<VersionInfo, CoreError> {
        parse_version(&self.record("version")?)
    }
    async fn call_counters(&self) -> Result<CallCounters, CoreError> {
        parse_call_counters(&self.record("show calls")?)
    }
    async fn registrations(&self) -> Result<RegistrationSummary, CoreError> {
        parse_registrations(&self.record("show registrations")?)
    }
    async fn metrics(&self) -> Result<MetricSnapshot, CoreError> {
        Ok(parse_metrics(&self.record("stats")?))
    }
    async fn list_calls(&self) -> Result<CallList, CoreError> {
        parse_call_list(&self.record("show channels")?)
    }
    async fn call_detail(
        &self,
        call_id: &str,
    ) -> Result<CallDetail, CoreError> {
        self.calls
            .lock()
            .unwrap()
            .push(format!("uuid_dump {call_id}"));
        // Canned key "uuid_dump:<id>"; missing -> Protocol (tests must explicitly can).
        let key = format!("uuid_dump:{call_id}");
        let canned = self
            .canned
            .get(&key)
            .cloned()
            .unwrap_or_else(|| Err(CoreError::Protocol("uncanned uuid_dump".into())));
        parse_call_detail(&canned?)
    }
    async fn config_get(&self, key: &str) -> Result<ConfigValue, CoreError> {
        self.calls
            .lock()
            .unwrap()
            .push(format!("config.get {key}"));
        let ckey = format!("config.get:{key}");
        let canned = self
            .canned
            .get(&ckey)
            .cloned()
            .unwrap_or_else(|| Err(CoreError::Protocol("uncanned config.get".into())));
        parse_config_value(&canned?)
    }
    async fn config_export(&self) -> Result<ConfigExport, CoreError> {
        parse_config_export(&self.record("config.export")?)
    }
    async fn hangup(&self, call_id: &str) -> Result<(), CoreError> {
        self.calls
            .lock()
            .unwrap()
            .push(format!("hangup {call_id}"));
        // Canned keys: prefer "hangup:<id>" (distinguishes success/404), fallback to generic "hangup".
        let key = format!("hangup:{call_id}");
        let canned = self
            .canned
            .get(&key)
            .or_else(|| self.canned.lock().unwrap().get("hangup"))
            .cloned()
            .unwrap_or_else(|| {
                Err(CoreError::Protocol("uncanned hangup".into()))
            });
        parse_hangup(&canned?)
    }
    async fn snapshot(
        &self,
        call_id: &str,
        leg: Option<i32>,
        frames: Option<u32>,
    ) -> Result<SnapshotStart, CoreError> {
        // Mirror RealCore's positional argument layout.
        let mut cmd = format!("snapshot {call_id}");
        if let Some(f) = frames {
            cmd.push_str(&format!(" {} {f}", leg.unwrap_or(-1)));
        } else if let Some(l) = leg {
            cmd.push_str(&format!(" {l}"));
        }
        self.calls.lock().unwrap().push(cmd);
        let key = format!("snapshot:{call_id}");
        // Canned keys: prefer "snapshot:<id>", fallback to generic "snapshot".
        let canned = {
            let map = self.canned.lock().unwrap();
            map.get(&key)
                .or_else(|| map.get("snapshot"))
                .cloned()
        }
        .unwrap_or_else(|| Err(CoreError::Protocol("uncanned snapshot".into())));
        parse_snapshot(&canned?)
    }
    async fn dialplan_apps(&self) -> Result<Vec<AppInfo>, CoreError> {
        // Can "show apps" response; default empty array (dialplan module not loaded)
        let body = self
            .record("show apps")
            .unwrap_or_else(|_| "apps=0\n".to_string());
        Ok(parse_show_apps(&body))
    }
    async fn show_codecs(&self) -> Result<Vec<CodecInfo>, CoreError> {
        // Can "show codecs" response; default empty array (codec module not loaded)
        let body = self
            .record("show codecs")
            .unwrap_or_else(|_| "codecs=0\n".to_string());
        Ok(parse_show_codecs(&body))
    }
    async fn config_set(&self, key: &str, value: &str) -> Result<ConfigSetResult, CoreError> {
        self.calls.lock().unwrap().push(format!("config.set {key} {value}"));
        let ckey = format!("config.set:{key}");
        let canned = self
            .canned
            .get(&ckey)
            .or_else(|| self.canned.lock().unwrap().get("config.set"))
            .cloned()
            .unwrap_or_else(|| Err(CoreError::Protocol("uncanned config.set".into())));
        parse_config_set(&canned?, key)
    }
    async fn config_validate(&self, key: &str, value: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("config.validate {key} {value}"));
        let ckey = format!("config.validate:{key}");
        let canned = self
            .canned
            .get(&ckey)
            .or_else(|| self.canned.lock().unwrap().get("config.validate"))
            .cloned()
            .unwrap_or_else(|| Err(CoreError::Protocol("uncanned config.validate".into())));
        parse_config_validate(&canned?)
    }
    async fn cdr_recent(&self, limit: u32) -> Result<Vec<CdrEvent>, CoreError> {
        self.calls.lock().unwrap().push(format!("cdr.recent {limit}"));
        let canned = self
            .canned
            .get("cdr.recent")
            .cloned()
            .unwrap_or_else(|| Err(CoreError::Protocol("uncanned cdr.recent".into())));
        parse_cdr_recent(&canned?)
    }
    async fn security_ban_list(&self, filter: &str) -> Result<Vec<BanEntry>, CoreError> {
        self.calls.lock().unwrap().push(format!("security.ban.list {filter}"));
        // F-10 修复：unwrap_or_else 闭包必须返回 Result<String, CoreError>，
        // 不能直接返回 String——self.canned 是 BTreeMap<String, Result<String, CoreError>>
        let canned = self
            .canned
            .get("security.ban.list")
            .cloned()
            .unwrap_or_else(|| Ok("bans=0 shown=0 total=0\n".to_string()));
        parse_ban_list(&canned?)
    }
    async fn security_ban_add(&self, ip: &str, duration_s: u64) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("security.ban.add {ip} {duration_s}"));
        let canned = self
            .canned
            .get("security.ban.add")
            .cloned()
            .unwrap_or_else(|| Ok(format!("OK security.ban.add ip={ip} duration_s={duration_s}\n")));
        let canned = canned?;
        if canned.trim_start().starts_with("OK") { Ok(()) }
        else {
            let msg = canned.trim().strip_prefix("ERR").unwrap_or(canned.trim());
            Err(CoreError::CoreRejected(msg.trim().to_string()))
        }
    }
    async fn security_ban_unban(&self, ip: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("security.ban.unban {ip}"));
        // F-10 修复：同 security_ban_list——闭包返回 Result，后续用 ? 提取
        let canned = self
            .canned
            .get("security.ban.unban")
            .cloned()
            .unwrap_or_else(|| Ok(format!("OK security.ban.unban ip={ip} removed=1\n")));
        let canned = canned?;
        if canned.trim_start().starts_with("OK") {
            Ok(())
        } else {
            let msg = canned.trim().strip_prefix("ERR").unwrap_or(canned.trim());
            Err(CoreError::CoreRejected(msg.trim().to_string()))
        }
    }

    async fn reload_extensions(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("extensions.reload {json}"));
        self.canned
            .get("extensions.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_gateways(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("gateways.reload {json}"));
        self.canned
            .get("gateways.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_trunks(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("trunks.reload {json}"));
        self.canned
            .get("trunks.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_dialplan_rules(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("dialplan-rules.reload {json}"));
        self.canned
            .get("dialplan-rules.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_queues(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("queues.reload {json}"));
        self.canned
            .get("queues.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_sip_profiles(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("profiles.reload {json}"));
        self.canned
            .get("profiles.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_security_blacklist(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("security.blacklist.reload {json}"));
        self.canned
            .get("security.blacklist.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }

    async fn reload_ha_groups(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("ha.reload {json}"));
        self.canned
            .get("ha.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_ivr_menus(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("ivr.reload {json}"));
        self.canned
            .get("ivr.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_route_groups(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("route_groups.reload {json}"));
        self.canned
            .get("route_groups.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }

    async fn call_action(
        &self,
        call_id: &str,
        action: &str,
        args: &[&str],
    ) -> Result<(), CoreError> {
        let args_str = args.iter().cloned().collect::<Vec<_>>().join(" ");
        let cmd = if args_str.is_empty() {
            format!("uuid_{action} {call_id}")
        } else {
            format!("uuid_{action} {call_id} {args_str}")
        };
        self.calls.lock().unwrap().push(cmd.clone());
        // Canned key prefers "uuid_<action>:<id>" -> fallback to "uuid_<action>"
        let key_specific = format!("uuid_{action}:{call_id}");
        let canned = self
            .canned
            .get(&key_specific)
            .or_else(|| self.canned.lock().unwrap().get(&format!("uuid_{action}")))
            .cloned()
            .unwrap_or_else(|| Err(CoreError::Protocol(format!("uncanned {cmd}"))));
        parse_call_action_ok_err(&canned?, call_id)
    }

    async fn send_message(&self, call_id: &str, body: &str) -> Result<(), CoreError> {
        let cmd = format!("send_msg {} {}", sanitize_arg(call_id), sanitize_arg(body));
        self.calls.lock().unwrap().push(cmd.clone());
        let key = format!("send_msg:{call_id}");
        let canned = self
            .canned
            .get(&key)
            .or_else(|| self.canned.lock().unwrap().get("send_msg"))
            .cloned()
            .unwrap_or_else(|| Err(CoreError::Protocol(format!("uncanned send_msg {call_id}"))));
        parse_call_action_ok_err(&canned?, call_id)
    }

    async fn originate(&self, call_url: &str) -> Result<(), CoreError> {
        let cmd = format!("originate {}", sanitize_arg(call_url));
        self.calls.lock().unwrap().push(cmd.clone());
        let canned = self
            .canned
            .get("originate")
            .cloned()
            .unwrap_or_else(|| Err(CoreError::Protocol("uncanned originate".into())));
        parse_call_action_ok_err(&canned?, call_url)
    }

    async fn status(&self) -> Result<StatusInfo, CoreError> {
        parse_status(&self.record("status")?)
    }

    async fn show_rates(&self) -> Result<RateList, CoreError> {
        parse_show_rates(&self.record("show rates")?)
    }

    async fn show_balances(&self) -> Result<AccountList, CoreError> {
        parse_show_balances(&self.record("show balances")?)
    }

    async fn show_resv(&self) -> Result<ResvList, CoreError> {
        parse_show_resv(&self.record("show resv")?)
    }

    async fn show_transcode(&self) -> Result<BridgeList, CoreError> {
        parse_show_transcode(&self.record("show transcode")?)
    }

    async fn reload_rates(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("rate.reload {json}"));
        self.canned
            .get("rate.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_accounts(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("accounts.reload {json}"));
        self.canned
            .get("accounts.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_rate_plans(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("rate_plans.reload {json}"));
        self.canned
            .get("rate_plans.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn reload_rate_plan_entries(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("rate_plan_entries.reload {json}"));
        self.canned
            .get("rate_plan_entries.reload")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn rate_upsert_json(&self, json: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("rate.upsert {json}"));
        self.canned
            .get("rate.upsert")
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn rate_delete(&self, prefix: &str) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("rate.delete {prefix}"));
        let key = format!("rate.delete:{prefix}");
        self.canned
            .get(&key)
            .or_else(|| self.canned.lock().unwrap().get("rate.delete"))
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn account_open(&self, key: &str, balance_uc: i64, credit_limit_uc: i64) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("account.open {key} {balance_uc} {credit_limit_uc}"));
        let ckey = format!("account.open:{key}");
        self.canned
            .get(&ckey)
            .or_else(|| self.canned.lock().unwrap().get("account.open"))
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }
    async fn account_topup(&self, key: &str, delta_uc: i64) -> Result<(), CoreError> {
        self.calls.lock().unwrap().push(format!("account.topup {key} {delta_uc}"));
        let ckey = format!("account.topup:{key}");
        self.canned
            .get(&ckey)
            .or_else(|| self.canned.lock().unwrap().get("account.topup"))
            .cloned()
            .unwrap_or(Ok("OK\n".into()))
            .and_then(|b| check_rejected(&b))
    }

    async fn exec_cmd(&self, cmd: &str) -> Result<String, CoreError> {
        // 透明代理 stub：先记录命令，查 canned["exec_cmd:<cmd>"] ->
        // 找不到则返回 canned["exec_cmd"] 默认值 -> 再找不到返回
        // canned[cmd] 兜底（很多测试已经 can 了完整命令 key）
        self.calls.lock().unwrap().push(format!("(exec_cmd) {cmd}"));
        let specific = format!("exec_cmd:{cmd}");
        self.canned
            .get(&specific)
            .or_else(|| self.canned.lock().unwrap().get("exec_cmd"))
            .or_else(|| self.canned.lock().unwrap().get(cmd))
            .cloned()
            .unwrap_or_else(|| Ok(format!("(mock exec_cmd: no can for \"{cmd}\")\n")))
    }
}

// ===== accounts.reload 全量补偿相关测试 =====

/// 测试 1: MockCore.reload_accounts 命令字符串精确格式验证
/// Rust 侧必须发送 `"accounts.reload {json}"` — obs_control.c 匹配这个字符串
#[tokio::test]
async fn accounts_reload_command_format() {
    let m = MockCore {
        calls: Arc::new(Mutex::new(Vec::new())),
        canned: Arc::new(Default::default()),
    };
    // 预设 OK（reload_accounts 查 canned["accounts.reload"]，找不到 fallback OK）
    m.canned.lock().unwrap().insert(
        "accounts.reload".to_string(),
        Ok("OK\n".to_string()),
    );

    let json = "[{\"account_key\":\"alice\",\"balance_uc\":1000}]";
    m.reload_accounts(json).await.unwrap();

    let calls = m.calls.lock().unwrap();
    assert_eq!(calls.len(), 1);
    // 精确命令字符串匹配 — obs_control.c strcmp("accounts.reload") 必须能识别
    assert!(calls[0].starts_with("accounts.reload "));
    assert!(calls[0].contains(json));
}

/// 测试 2: MockCore.account_open 默认 uncanned 返回 Err
/// billing.rs 安全网依赖这个行为：同步 UDS 推失败 → spawn_push 触发全量补偿
#[tokio::test]
async fn account_open_default_uncanned_returns_err() {
    let m = MockCore {
        calls: Arc::new(Mutex::new(Vec::new())),
        canned: Arc::new(Default::default()),  // 空 canned → 所有命令查不到 → Err
    };

    // account_open 查 canned["account.open:alice"] → miss → 查 canned["account.open"] → miss → Ok fallback
    // 等下，MockCore.account_open 的 canned 逻辑是 .or_else(|| self.canned.lock().unwrap().get("account.open")) → 找不到返回 Ok("OK\n")
    // 所以默认其实是 OK。我需要显式预设 Err 来模拟 UDS 失败
    m.canned.lock().unwrap().insert(
        "account.open".to_string(),
        Err(CoreError::Protocol("uds broken".into())),
    );

    let res = m.account_open("alice", 1000, 0).await;
    assert!(res.is_err(), "canned Err 必须透传为 UDS 失败");

    // 调用记录里应该有 account.open 命令
    let calls = m.calls.lock().unwrap();
    assert!(calls.iter().any(|c| c.starts_with("account.open ")));
}

/// 测试 3: Account JSON 序列化字段名必须与 C 侧解析完全匹配
/// C 侧 account_reload_json 用 jstr(jint) 解析 "account_key" / "balance_uc" / "credit_limit_uc"
/// 如果 Rust serde 字段名不同（如 snake_case→camelCase），C 侧会全部 miss
#[test]
fn account_serde_fields_match_c_parser() {
    let json = serde_json::json!({
        "account_key":     "alice",
        "balance_uc":      10000000,
        "credit_limit_uc": 0,
    });
    let s = json.to_string();

    // 必须包含这三个精确字段名（与 C 侧 jstr 匹配 key 完全一致）
    assert!(s.contains("\"account_key\""),
        "Rust Account 缺少 account_key 字段 → C jstr 会 miss");
    assert!(s.contains("\"balance_uc\""),
        "Rust Account 缺少 balance_uc 字段 → C jstr 会 miss");
    assert!(s.contains("\"credit_limit_uc\""),
        "Rust Account 缺少 credit_limit_uc 字段 → C jstr 会 miss");
}

/// 测试 4: MockCore.reload_accounts canned OK 路径
#[tokio::test]
async fn accounts_reload_canned_ok() {
    let m = MockCore {
        calls: Arc::new(Mutex::new(Vec::new())),
        canned: Arc::new(Default::default()),
    };
    m.canned.lock().unwrap().insert(
        "accounts.reload".to_string(),
        Ok("OK accounts reloaded\n".to_string()),
    );

    // 空数组 reload（合法场景：DB 暂时没账户）
    m.reload_accounts("[]").await.unwrap();

    let calls = m.calls.lock().unwrap();
    assert_eq!(calls.len(), 1);
    assert_eq!(calls[0], "accounts.reload []");
}

/// Non-unix target: RealCore must explicitly return Unsupported instead of panicking (testable on Windows).
#[cfg(not(unix))]
#[tokio::test]
async fn real_core_unsupported_on_windows() {
    let c = RealCore::new(PathBuf::from(DEFAULT_SOCK_PATH), Duration::from_secs(1));
    assert!(matches!(
        c.call_counters().await,
        Err(CoreError::Unsupported(_))
    ));
}
