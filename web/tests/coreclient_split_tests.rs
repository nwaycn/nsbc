//! `web/src/coreclient/` 拆分后的纯解析器独立单元测试。
//!
//! 绕过原 `coreclient/tests.rs` 里尚未修复的旧 MockCore 债务，直接加载
//! `src/coreclient/types.rs` 与 `src/coreclient/parser.rs`，覆盖全部核心协议解析分支。

#![allow(dead_code)]

#[path = "../src/coreclient/types.rs"]
mod types;

#[path = "../src/coreclient/parser.rs"]
mod parser;

use parser::*;
use types::*;

#[test]
fn parse_version_and_counters_and_status() {
    assert_eq!(
        parse_version("nsbcd 2.5.5\n").unwrap(),
        VersionInfo { core: "2.5.5".into() }
    );
    assert!(matches!(parse_version("bad\n"), Err(CoreError::Protocol(_))));

    assert_eq!(
        parse_call_counters("active=3 total=120 failed=4\n").unwrap(),
        CallCounters {
            active: 3,
            total: 120,
            failed: 4,
        }
    );
    assert!(matches!(
        parse_call_counters("active=3\n"),
        Err(CoreError::Protocol(_))
    ));

    let st = parse_status("status active_calls=7 total_calls=99 failed_calls=2\nalive=1\n").unwrap();
    assert_eq!(st.active_calls, 7);
    assert_eq!(st.total_calls, 99);
    assert_eq!(st.failed_calls, 2);
}

#[test]
fn parse_registrations_and_ban_list() {
    let reg_body = "\
reg aor=1001@nsbc.local user=1001 contact=sip:1001@10.0.0.1:5060 expires_sec=120 transport=udp\n\
registrations=1\n";
    let reg = parse_registrations(reg_body).unwrap();
    assert_eq!(reg.registrations, 1);
    assert_eq!(reg.bindings.len(), 1);
    assert_eq!(reg.bindings[0].aor, "1001@nsbc.local");
    assert_eq!(reg.bindings[0].user, "1001");

    let ban_body = "\
ent ip=203.0.113.9 state=ban fails=5 remaining_s=3500 act_ago_s=12\n\
bans=1 shown=1 total=1\n";
    let bans = parse_ban_list(ban_body).unwrap();
    assert_eq!(bans.len(), 1);
    assert_eq!(bans[0].ip, "203.0.113.9");
    assert_eq!(bans[0].state, "ban");
    assert_eq!(bans[0].fails, 5);

    assert!(matches!(
        parse_ban_list("ERR forbidden\n"),
        Err(CoreError::CoreRejected(_))
    ));
}

#[test]
fn parse_calls_and_call_detail_and_hangup() {
    let list_body = "\
call a_callid=cid-a1 a_state=CONFIRMED b_callid=cid-b1 b_state=CONFIRMED caller=1001 callee=1002 age_s=15\n\
channels=1 truncated=0\n";
    let cl = parse_call_list(list_body).unwrap();
    assert!(!cl.truncated);
    assert_eq!(cl.calls.len(), 1);
    assert_eq!(cl.calls[0].a_call_id.as_deref(), Some("cid-a1"));
    assert_eq!(cl.calls[0].b_state.as_deref(), Some("CONFIRMED"));

    let dump_body = "\
call a_callid=cid-a1 b_callid=cid-b1 active=1 media_done=1 a_final=200\n\
leg 0 state=CONFIRMED proto=udp reliable=0 cseq=1 routes=0 callid=cid-a1 loc_tag=lt0 rem_tag=rt0\n\
leg 0 media mode=RELAY gate=OPEN ssrc_in=11111111 cname=leg0@test ssrc_out=22222222 vq=fl=0/lost=0/jit=10 unauthorized=0 collision=0\n\
leg 0 sdp_offer 5\n\
v=0\r\n\
leg 1 state=CONFIRMED proto=udp reliable=0 cseq=2 routes=0 callid=cid-b1 loc_tag=lt1 rem_tag=rt1\n\
leg 1 media mode=UNAVAILABLE gate=UNAVAILABLE ssrc_in=UNAVAILABLE ssrc_out=UNAVAILABLE vq=UNAVAILABLE\n";
    let detail = parse_call_detail(dump_body).unwrap();
    assert_eq!(detail.a_call_id.as_deref(), Some("cid-a1"));
    assert_eq!(detail.legs.len(), 2);
    assert_eq!(detail.legs[0].offer.as_deref(), Some("v=0\r\n"));
    assert_eq!(detail.legs[0].media.ssrc_in.as_deref(), Some("11111111"));
    assert_eq!(detail.legs[1].media.mode, None);

    assert!(parse_hangup("OK hungup cid-a1\n").is_ok());
    assert!(matches!(
        parse_hangup("ERR notfound\n"),
        Err(CoreError::NotFound(_))
    ));
}

#[test]
fn parse_config_metrics_and_codecs() {
    let cfg_body = "config key=sip.port layer=yaml secret=0\n5060\n";
    let cv = parse_config_value(cfg_body).unwrap();
    assert_eq!(cv.key, "sip.port");
    assert_eq!(cv.value.as_deref(), Some("5060"));
    assert!(!cv.secret);

    let exp_body = "config-export keys=2 redact=1\nsip.port: 5060\nauth.jwt_secret: ****\n";
    let exp = parse_config_export(exp_body).unwrap();
    assert_eq!(exp.items.len(), 2);
    assert!(exp.redacted);

    // 畸形超大 keys=N 回归：不得触发 Vec::with_capacity OOM/panic，应安全返回 Protocol 错误
    assert!(matches!(
        parse_config_export("config-export keys=9999999999999999 redact=1\nsip.port: 5060\n"),
        Err(CoreError::Protocol(_))
    ));

    // 指标解析：跳过 NaN / inf 非有限浮点
    let m = parse_metrics("# HELP c help\nnsbc_calls_active{node=\"a\"} 12\nnsbc_calls_total 456\nnsbc_bad_nan NaN\nnsbc_bad_inf inf\n");
    assert_eq!(m.0.get("nsbc_calls_active"), Some(&12.0));
    assert_eq!(m.0.get("nsbc_calls_total"), Some(&456.0));
    assert!(!m.0.contains_key("nsbc_bad_nan"));
    assert!(!m.0.contains_key("nsbc_bad_inf"));

    // 真实 C 侧表格输出（含 dyn PT、视频分区、SOURCE 带空格）
    let codecs = parse_show_codecs(
        "codecs=4 (audio=3, video=1)\n\
         \n--- Audio Codecs ---\n\
         NAME               PT    RATE   CH   PTIME   DEC   ENC SOURCE\n\
         PCMU             0       8000 1       20ms   ✓   ✓ built-in\n\
         avcodec_g722     9      16000 1       20ms   ✓   ✓ FFmpeg (mod_av)\n\
         telephone-event  dyn     8000 1        0ms     -     - built-in\n\
         \n--- Video Codecs ---\n\
         NAME               PT    RATE   CH   PTIME   DEC   ENC SOURCE\n\
         avcodec_h264     96     90000 -        0ms   ✓   ✓ FFmpeg (mod_av)\n",
    );
    assert_eq!(codecs.len(), 4);
    assert_eq!(codecs[0].name, "PCMU");
    assert_eq!(codecs[0].pt, Some(0));
    assert_eq!(codecs[1].pt, Some(9));
    assert_eq!(codecs[1].sample_rate, 16000);
    assert_eq!(codecs[1].source, "FFmpeg (mod_av)");
    assert_eq!(codecs[2].pt, None);
    assert!(!codecs[2].decode);
    assert_eq!(codecs[3].media_type, "video");
    assert_eq!(codecs[3].channels, 0);

    // 旧 k=v 单行格式仍需可用
    let kv = parse_show_codecs("codecs=2\ng711u PT=0 rate=8000 ch=1 ptime=20ms\n");
    assert_eq!(kv.len(), 1);
    assert_eq!(kv[0].name, "g711u");
    assert_eq!(kv[0].pt, Some(0));

    // 未加载 codec 模块时的提示行不得产出条目
    assert!(parse_show_codecs("codecs=0\n  (no codecs registered — mod_codecs/mod_av may not be loaded)\n").is_empty());

    let apps = parse_show_apps("apps=2\nbridge\npark\n");
    assert_eq!(apps.len(), 2);
    assert_eq!(apps[0].name, "bridge");
}
