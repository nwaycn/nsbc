/* CCMD 呼叫级命令组（REQ-CCMD-001，P0）
 *
 * 命令：uuid_kill / uuid_hold / uuid_transfer / uuid_bridge /
 *       uuid_broadcast / uuid_break / uuid_record / uuid_answer /
 *       uuid_send_dtmf / uuid_getvar / uuid_setvar / originate / status
 *
 * 与 obs_control.c 内建命令（show channels/show calls/hangup/config.* 等）
 * 分离：内建命令保持在 dispatch() 硬编码 if 链，新命令全部注册到
 * cmd_registry（参数校验 + 权限分级 + 审计铁律一次实现）。
 *
 * L1/L2 分级：
 *   uuid_kill / uuid_record (start) / uuid_transfer / uuid_hold /
 *   uuid_bridge / originate / sofia profile <rescan> → L2（写操作）
 *   uuid_dump / uuid_getvar / status → L1（只读）
 *   uuid_answer / uuid_break / uuid_send_dtmf → L2（修改媒体/状态）
 *
 * 安全铁律：
 *   - Call-ID 白名单（b2b_valid_callid）参数先行校验，杜绝帧注入；
 *   - uuid_kill 同步触发 BYE/CANCEL + 释放端口 + 写 CDR（REQ-CDR-001，
 *     b2b_terminate_callid 内部已做）；
 *   - 所有 L2 命令全程审计（log_audit，参数快照但不暴露敏感值）。
 */
#include "app_ctx.h"
#include "b2bua.h"
#include "cmd_registry.h"
#include "conference.h"   /* conference <url> <verb>：会议室控制面 */
#include "log.h"
#include "media_bug.h"
#include "media_bridge.h"   /* §3.4 snapshot：视频状态 / PLI */
#include "media_codec.h"    /* codec_conformance_selftest */
#include "codec_plugin.h"   /* §4 P2：codec 动态装载 */
#include "snapshot_job.h"   /* §3.4 视频抓图作业 */
#include "hep_sink.h"
#include "vad_engine.h"
#include "playback_engine.h"
#include "nsbc_common.h"
#include "obs_sub.h"       /* obs_sub_global + obs_sub_add — siptrace on 自动订阅当前连接 */
#include "sip_transport.h"
#include "uDS_client.h"
#include "ai_backend_registry.h"  /* REQ-AI-MEDIA-001: ai_set_producer / ai_get_rx_audio / ai_send_tx_audio / ai_request_transfer */
#include "vad_engine.h"           /* REQ-AI-BARGEIN-001: vad_start_for_call / vad_stop_for_call / vad_query_for_call */
#include <cjson/cJSON.h>
#include <time.h>
#include <stdint.h>
#include <inttypes.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   /* strcasecmp */
#include <unistd.h>

/* ---- 通用辅助：从 cmd_ctx.ud 拿 nsbc_ctx_t ---- */
static nsbc_ctx_t *ctx_from_ud(void *ud)
{
    return (nsbc_ctx_t *)ud;
}

static b2b_core_t *b2b_from_ctx(nsbc_ctx_t *c)
{
    return c ? (b2b_core_t *)c->b2b : NULL;
}

/* ---- Call-ID 参数提取 + 白名单 ---- */
static int pick_callid(cmd_ctx_t *c, char **argv, int argc, char **callid_out)
{
    (void)c;
    if (argc < 2 || !argv[1] || argv[1][0] == '\0') {
        if (c && c->io_printf) c->io_printf(c->io_ud, "ERR missing call-id\n");
        return 0;
    }
    size_t len = strlen(argv[1]);
    if (!b2b_valid_callid(argv[1], len)) {
        if (c && c->io_printf) c->io_printf(c->io_ud, "ERR invalid call-id\n");
        return 0;
    }
    *callid_out = argv[1];
    return 1;
}

/* ==================================================================
 * uuid_kill <call-id> [cause]（REQ-CCMD-001，L2）
 *   cause 默认 487（正常放弃），可选 16(BUSY) / 486(CONGESTION) 等。
 *   审计记 cause + call-id（不暴露其他）。
 * ==================================================================*/

static int cmd_uuid_kill(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    int cause = 487;
    if (argc >= 3 && argv[2][0] != '\0')
        cause = atoi(argv[2]);
    if (cause < 1 || cause > 699) {
        c->io_printf(c->io_ud, "ERR invalid cause range [1..699]\n");
        return NSBC_INVAL;
    }

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) {
        c->io_printf(c->io_ud, "ERR b2b not available\n");
        return NSBC_ERR;
    }
    int rc = b2b_terminate_callid(b, callid, strlen(callid), cause);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK killed %s cause=%d\n", callid, cause);
        log_audit("oam", "uuid-kill", "call-id=%s cause=%d result=ok",
                  callid, cause);
    } else if (rc == NSBC_NOENT) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        log_audit("oam", "uuid-kill", "call-id=%s result=notfound", callid);
    } else {
        c->io_printf(c->io_ud, "ERR kill failed rc=%d\n", rc);
        log_audit("oam", "uuid-kill", "call-id=%s result=err rc=%d", callid, rc);
    }
    return rc == NSBC_OK ? NSBC_OK : NSBC_ERR;
}

/* ==================================================================
 * uuid_cancel <call-id> [leg]（REQ-CCMD-001，L2）
 *   leg=-1（默认）双腿都 cancel；0=仅 A；1=仅 B。
 *   腿状态 CALLING/EARLY/reinv 才发 CANCEL；已 confirm/终止 → skip。
 * ==================================================================*/
static int cmd_uuid_cancel(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    int leg = -1;
    if (argc >= 3 && argv[2][0] != '\0') {
        leg = atoi(argv[2]);
        if (leg < -1 || leg > 1) {
            c->io_printf(c->io_ud, "ERR leg must be -1|0|1\n"); return NSBC_INVAL;
        }
    }

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        log_audit("oam", "uuid-cancel", "call-id=%s leg=%d result=notfound", callid, leg);
        return NSBC_NOENT;
    }
    int rc = b2b_cancel_call(call, leg);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK cancel dispatched leg=%d %s\n", leg, callid);
        log_audit("oam", "uuid-cancel", "call-id=%s leg=%d result=ok", callid, leg);
    } else if (rc == NSBC_NOENT) {
        c->io_printf(c->io_ud, "ERR no-early-leg (all confirmed/terminated)\n");
        log_audit("oam", "uuid-cancel", "call-id=%s leg=%d result=no-early-leg", callid, leg);
    } else {
        c->io_printf(c->io_ud, "ERR cancel failed rc=%d\n", rc);
        log_audit("oam", "uuid-cancel", "call-id=%s leg=%d result=err rc=%d", callid, leg, rc);
    }
    return rc;
}

/* ==================================================================
 * uuid_mute <call-id> [on|off] [leg]（REQ-CCMD-001，L2）
 *   默认 on；leg=-1（默认）双腿；0=仅 A；1=仅 B。
 *   改 call->muted[leg] 标志，媒体线程下一个 RTP 包自动清零 payload。
 * ==================================================================*/
static int cmd_uuid_mute(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    int on = 1;
    int leg = -1;
    if (argc >= 3 && argv[2][0] != '\0') {
        on = (strcmp(argv[2], "on") == 0) ? 1 : 0;
    }
    if (argc >= 4 && argv[3][0] != '\0') {
        leg = atoi(argv[3]);
        if (leg < -1 || leg > 1) {
            c->io_printf(c->io_ud, "ERR leg must be -1|0|1\n"); return NSBC_INVAL;
        }
    }

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        log_audit("oam", "uuid-mute", "call-id=%s on=%d leg=%d result=notfound", callid, on, leg);
        return NSBC_NOENT;
    }
    int rc = b2b_mute_call(call, leg, on);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK mute=%d leg=%d %s\n", on, leg, callid);
        log_audit("oam", "uuid-mute", "call-id=%s on=%d leg=%d result=ok", callid, on, leg);
    } else {
        c->io_printf(c->io_ud, "ERR mute failed rc=%d\n", rc);
        log_audit("oam", "uuid-mute", "call-id=%s on=%d leg=%d result=err rc=%d", callid, on, leg, rc);
    }
    return rc;
}

/* ==================================================================
 * uuid_vad_start <call-id> [threshold] — 对指定呼叫启动 VAD 监控
 * uuid_vad_stop  <call-id>            — 停止 VAD 监控
 * ==================================================================*/

static int cmd_uuid_vad_start(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    (void)ud;

    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    uint16_t threshold = 0; /* 0 = 用默认值 */
    if (argc >= 3 && argv[2][0] != '\0') {
        int t = atoi(argv[2]);
        if (t < 100 || t > 30000) {
            c->io_printf(c->io_ud, "ERR threshold must be 100..30000\n");
            return NSBC_INVAL;
        }
        threshold = (uint16_t)t;
    }

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        log_audit("oam", "uuid-vad-start", "call-id=%s result=notfound", callid);
        return NSBC_NOENT;
    }

    int rc = vad_start_for_call(call, 3 /* leg_mask=3 双腿 */, threshold);
    if (rc == 0) {
        c->io_printf(c->io_ud, "OK vad_start call=%s threshold=%u\n", callid,
                     threshold ? threshold : VAD_DEFAULT_THRESHOLD);
        log_audit("oam", "uuid-vad-start", "call-id=%s threshold=%u result=ok",
                  callid, threshold ? threshold : VAD_DEFAULT_THRESHOLD);
    } else {
        c->io_printf(c->io_ud, "ERR vad_start failed rc=%d\n", rc);
        log_audit("oam", "uuid-vad-start", "call-id=%s result=err rc=%d", callid, rc);
    }
    return rc == 0 ? NSBC_OK : NSBC_ERR;
}

static int cmd_uuid_vad_stop(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    (void)ud;

    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        log_audit("oam", "uuid-vad-stop", "call-id=%s result=notfound", callid);
        return NSBC_NOENT;
    }

    int rc = vad_stop_for_call(call);
    if (rc == 0) {
        c->io_printf(c->io_ud, "OK vad_stop call=%s\n", callid);
        log_audit("oam", "uuid-vad-stop", "call-id=%s result=ok", callid);
    } else {
        c->io_printf(c->io_ud, "ERR vad_stop failed rc=%d\n", rc);
    }
    return rc == 0 ? NSBC_OK : NSBC_ERR;
}

/* ==================================================================
 * uuid_hold <call-id> [on|off]（REQ-CCMD-001，L2）
 *   默认 hold=on；P0 占位 NOTSUP。
 * ==================================================================*/

static int cmd_uuid_hold(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    int hold = 1;
    if (argc >= 3 && argv[2][0] != '\0')
        hold = (strcmp(argv[2], "on") == 0) ? 1 : 0;

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        log_audit("oam", "uuid-hold", "call-id=%s hold=%d result=notfound", callid, hold);
        return NSBC_NOENT;
    }
    int rc = b2b_hold_call(call, -1, hold, NULL, 0);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK hold=%d %s\n", hold, callid);
        log_audit("oam", "uuid-hold", "call-id=%s hold=%d result=ok", callid, hold);
        /* REQ-UDS-002：payload 补齐 from/to，Rust 侧写入 calls 表。
         * state 字段已有（held/active），正确表达 hold/unhold 后状态。
         * cause 不适用；dir 沿用 calls 表已有值（空串保护生效）。*/
        {
            char sess[384];
            char efrom[256], eruri[256];
            /* leg[0].from 是完整 From 头值（含显示名引号），必须转义后再入 JSON */
            b2b_json_sip_field(call->leg[0].from, efrom, sizeof(efrom));
            b2b_json_sip_field(call->leg[0].ruri, eruri, sizeof(eruri));
            snprintf(sess, sizeof(sess),
                     "{\"event\":\"%s\",\"call_id\":\"%s\",\"state\":\"%s\","
                     "\"from\":\"%s\",\"to\":\"%s\"}",
                     hold ? "hold" : "unhold", callid, hold ? "held" : "active",
                     efrom, eruri);
            uds_send_session(sess);
        }
    } else if (rc == NSBC_NOTSUP) {
        c->io_printf(c->io_ud, "ERR not-supported\n");
    } else {
        c->io_printf(c->io_ud, "ERR hold failed rc=%d\n", rc);
    }
    return rc;
}

/* ==================================================================
 * REQ-AI-MEDIA-001: AI pass-through OAM 命令组
 *
 *   ai-set-producer <call-id> <0|1>        — 切换 producer 模式（1=外部 AI 接管）
 *   ai-request-transfer <call-id> <dest>   — 请求转人工座席（blind REFER）
 *   ai-get-rx <call-id> <max-bytes>        — 拉用户语音（PCMU 8kHz），base64 输出
 *   ai-send-tx <call-id> <format> <base64> — 推回复音频，base64 输入
 *
 * 语义：
 *   外部 AI agent（Python/Go/Rust）通过 /ext/v1/cmd HTTP 透明代理调这些命令。
 *   ai-get-rx / ai-send-tx 走 base64 编码是因为 UDS/HTTP 文本协议不能直接传二进制。
 * ==================================================================*/

/* ---- base64 encode/decode（ai-get-rx / ai-send-tx 用） ---- */
static const char *b64_tbl =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static int b64_encode(const uint8_t *in, size_t in_len, char *out, size_t out_cap)
{
    size_t need = ((in_len + 2) / 3) * 4 + 1;
    if (out_cap < need) return -1;
    size_t o = 0;
    for (size_t i = 0; i + 3 <= in_len; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i+1] << 8) | in[i+2];
        out[o++] = b64_tbl[(v >> 18) & 0x3f];
        out[o++] = b64_tbl[(v >> 12) & 0x3f];
        out[o++] = b64_tbl[(v >> 6) & 0x3f];
        out[o++] = b64_tbl[v & 0x3f];
    }
    size_t rem = in_len % 3;
    if (rem == 1) {
        uint32_t v = ((uint32_t)in[in_len-1]) << 16;
        out[o++] = b64_tbl[(v >> 18) & 0x3f];
        out[o++] = b64_tbl[(v >> 12) & 0x3f];
        out[o++] = '=';
        out[o++] = '=';
    } else if (rem == 2) {
        uint32_t v = ((uint32_t)in[in_len-2] << 16) | ((uint32_t)in[in_len-1] << 8);
        out[o++] = b64_tbl[(v >> 18) & 0x3f];
        out[o++] = b64_tbl[(v >> 12) & 0x3f];
        out[o++] = b64_tbl[(v >> 6) & 0x3f];
        out[o++] = '=';
    }
    out[o] = '\0';
    return (int)o;
}

static int b64_val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
static int b64_decode(const char *in, uint8_t *out, size_t out_cap)
{
    size_t il = strlen(in), o = 0;
    int have = 0;
    uint32_t buf = 0;
    for (size_t i = 0; i < il; ++i) {
        char c = in[i];
        if (c == '=' || c == '\n' || c == ' ') continue;
        int v = b64_val(c);
        if (v < 0) return -1;
        buf = (buf << 6) | v;
        have++;
        if (have == 4) {
            if (o + 1 > out_cap) return -1;
            out[o++] = (buf >> 16) & 0xff;
            out[o++] = (buf >> 8) & 0xff;
            out[o++] = buf & 0xff;
            have = 0; buf = 0;
        }
    }
    if (have == 2) { buf <<= 12; if (o + 1 > out_cap) return -1; out[o++] = (buf >> 16) & 0xff; }
    else if (have == 3) { buf <<= 6; if (o + 2 > out_cap) return -1; out[o++] = (buf >> 16) & 0xff; out[o++] = (buf >> 8) & 0xff; }
    return (int)o;
}

/* ---- ai-set-producer ---- */
static int cmd_ai_set_producer(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 3 || !argv[2] || argv[2][0] == '\0') {
        c->io_printf(c->io_ud, "ERR missing producer (0|1)\n"); return NSBC_INVAL;
    }
    int producer = atoi(argv[2]) ? 1 : 0;
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }
    int rc = ai_set_producer(call, producer);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK producer=%d call=%s\n", producer, callid);
        /* REQ-AI-BARGEIN-001: producer=1 时自动启动 VAD（barge-in 依赖） */
        if (producer) {
            int vrc = vad_start_for_call(call, /*leg_mask=*/3 /*双腿*/, /*threshold=*/0 /*默认*/);
            if (vrc == 0) {
                c->io_printf(c->io_ud, "OK vad_start legs=AB threshold=default (barge-in ready)\n");
            } else {
                c->io_printf(c->io_ud, "WARN vad_start rc=%d (barge-in disabled)\n", vrc);
            }
        } else {
            vad_stop_for_call(call);
            c->io_printf(c->io_ud, "OK vad_stop call=%s\n", callid);
        }
        log_audit("oam", "ai-set-producer", "call-id=%s producer=%d", callid, producer);
    } else {
        c->io_printf(c->io_ud, "ERR rc=%d\n", rc);
    }
    return rc;
}

/* ---- ai-vad-state <call-id> — REQ-AI-BARGEIN-001：查询当前 VAD 状态 ---- */
static int cmd_ai_vad_state(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }
    vad_state_t a_state = VAD_STATE_SILENCE, b_state = VAD_STATE_SILENCE;
    uint16_t a_rms = 0, b_rms = 0;
    int a_rc = vad_query_for_call(call, 0, &a_state, &a_rms);
    int b_rc = vad_query_for_call(call, 1, &b_state, &b_rms);
    const char *a_str = (a_state == VAD_STATE_SPEECH) ? "SPEECH" : "SILENCE";
    const char *b_str = (b_state == VAD_STATE_SPEECH) ? "SPEECH" : "SILENCE";
    c->io_printf(c->io_ud, "OK A_leg=%s rms=%u vad_active=%d\n", a_str, a_rms, a_rc == 0);
    c->io_printf(c->io_ud, "OK B_leg=%s rms=%u vad_active=%d\n", b_str, b_rms, b_rc == 0);
    return NSBC_OK;
}

/* ---- ai-request-transfer ---- */
static int cmd_ai_request_transfer(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 3 || !argv[2] || argv[2][0] == '\0') {
        c->io_printf(c->io_ud, "ERR missing dest\n"); return NSBC_INVAL;
    }
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }
    int rc = ai_request_transfer(call, argv[2]);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK transfer-pending dest=%s call=%s\n", argv[2], callid);
        log_audit("oam", "ai-request-transfer", "call-id=%s dest=%s", callid, argv[2]);
    } else {
        c->io_printf(c->io_ud, "ERR rc=%d\n", rc);
    }
    return rc;
}

/* ---- ai-get-rx <call-id> <max-bytes> — 输出 base64 PCM16 LE 8kHz mono（AI unified format) ---- */
static int cmd_ai_get_rx(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    int max_bytes = (argc >= 3 && argv[2] && argv[2][0]) ? atoi(argv[2]) : 4096;
    if (max_bytes <= 0 || max_bytes > 65536) max_bytes = 4096;
    /* 回复体是单条 printf："OK rx_bytes=N call=<id>\nb64:<4/3 倍膨胀>"。
     * 这里先按 OAM 控制通道单条回复 4096 字节上限反推 max_bytes，并强制偶数：
     *   - 超限会让客户端拿到的字节数少于 ring 已消费的字节数，且差额是奇数时
     *     PCM16 采样边界整体错 1 字节（sound = 噪声，实测 4096→3027 丢 1069）
     *   - 奇数长度同样会打乱 16bit 对齐（一个样本半字节）
     * 即使 ctl_vprintf 已改为堆分配，此处仍保守钳制，兼容旧版 nsbcd。 */
    size_t hdr = 23 + 6 + strlen(callid) + 16;   /* 固定串 + 位数上限 + call-id + 余量 */
    size_t cap = ((4096 - hdr) / 4) * 3;
    cap &= ~(size_t)1;
    if (cap < 320) cap = 320;
    if ((size_t)max_bytes > cap) max_bytes = (int)cap;
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }
    uint8_t *buf = malloc(max_bytes);
    if (!buf) { c->io_printf(c->io_ud, "ERR nomem\n"); return NSBC_NOMEM; }
    size_t n = ai_get_rx_audio(call, buf, max_bytes);
    if (n == 0) {
        free(buf);
        c->io_printf(c->io_ud, "OK empty call=%s\n", callid);
        return NSBC_OK;
    }
    char *b64 = malloc(((n + 2) / 3) * 4 + 2);
    if (!b64) { free(buf); c->io_printf(c->io_ud, "ERR nomem\n"); return NSBC_NOMEM; }
    b64_encode(buf, n, b64, ((n + 2) / 3) * 4 + 2);
    c->io_printf(c->io_ud, "OK rx_bytes=%zu call=%s\nb64:%s\n", n, callid, b64);
    free(buf); free(b64);
    return NSBC_OK;
}

/* ---- ai-tx-ready <call-id> — 查 A 腿是否已 latch（收到过对端 RTP） ----
 * NAT 场景下 SDP 声明的媒体地址可能不可达 / NAT 映射未建立，此时推
 * 开场白会发到无效地址。agent 轮询本命令，等 latched=1 再推。 */
static int cmd_ai_tx_ready(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    nsbc_ctx_t *xc = ctx_from_ud(ud);
    if (!xc || !xc->bridge) {
        c->io_printf(c->io_ud, "ERR media bridge not available\n");
        return NSBC_ERR;
    }
    b2b_core_t *b = b2b_from_ctx(xc);
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }

    rtp_relay_t *r = NULL;
    nsbc_sa_t peer[2];
    bridge_mgr_t *m = (bridge_mgr_t *)xc->bridge;
    int latched = 0;
    if (bridge_lookup_relay(m, call, &r, peer) == NSBC_OK && r)
        latched = rtp_relay_latched(r, 0);
    c->io_printf(c->io_ud, "OK latched=%d\n", latched);
    return NSBC_OK;
}

/* ---- ai-send-tx <call-id> <format> <base64> — format=0 PCMU / 1 PCM16 ---- */
static int cmd_ai_send_tx(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 4 || !argv[2] || !argv[3] || argv[2][0] == '\0' || argv[3][0] == '\0') {
        c->io_printf(c->io_ud, "ERR usage: ai-send-tx <call-id> <0|1> <base64>\n");
        return NSBC_INVAL;
    }
    int format = atoi(argv[2]) ? 1 : 0;
    const char *b64 = argv[3];
    size_t b64_len = strlen(b64);
    size_t bin_cap = (b64_len / 4) * 3 + 2;
    if (bin_cap > 65536) { c->io_printf(c->io_ud, "ERR too large\n"); return NSBC_INVAL; }
    uint8_t *buf = malloc(bin_cap);
    if (!buf) { c->io_printf(c->io_ud, "ERR nomem\n"); return NSBC_NOMEM; }
    int n = b64_decode(b64, buf, bin_cap);
    if (n < 0) { free(buf); c->io_printf(c->io_ud, "ERR bad-base64\n"); return NSBC_INVAL; }
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { free(buf); c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    llog(LOG_INFO, "cmd", "ai-send-tx ENTER callid=%s format=%d b64len=%zu", callid, format, b64_len);
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { free(buf); c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }
    int rc = ai_send_tx_audio(call, buf, (size_t)n, format);
    llog(LOG_INFO, "cmd", "ai-send-tx DONE callid=%s rc=%d n=%d", callid, rc, n);
    free(buf);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK tx_bytes=%d format=%d call=%s\n", n, format, callid);
    } else {
        c->io_printf(c->io_ud, "ERR rc=%d\n", rc);
    }
    return rc;
}

/* ==================================================================
 * uuid_transfer <call-id> <dest>（REQ-CCMD-001，L2）
 *   P0 占位 NOTSUP。
 * ==================================================================*/

static int cmd_uuid_transfer(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 3 || !argv[2] || argv[2][0] == '\0') {
        c->io_printf(c->io_ud, "ERR missing dest\n");
        return NSBC_INVAL;
    }
    const char *dest = argv[2];
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        log_audit("oam", "uuid-transfer", "call-id=%s dest=%s result=notfound",
                  callid, dest);
        return NSBC_NOENT;
    }
    int rc = b2b_transfer_call(call, -1, dest, 0, NULL, NULL);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK transfered %s → %s\n", callid, dest);
        log_audit("oam", "uuid-transfer", "call-id=%s dest=%s result=ok", callid, dest);
    } else if (rc == NSBC_NOTSUP) {
        c->io_printf(c->io_ud, "ERR not-supported\n");
    } else {
        c->io_printf(c->io_ud, "ERR transfer failed rc=%d\n", rc);
    }
    return rc;
}

/* ==================================================================
 * uuid_bridge <call-id-A> <call-id-B>（REQ-CCMD-001，L2）
 * ==================================================================*/

static int cmd_uuid_bridge(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 3) { c->io_printf(c->io_ud, "ERR usage: uuid_bridge <A> <B>\n"); return NSBC_INVAL; }
    const char *a = argv[1], *b = argv[2];
    if (!b2b_valid_callid(a, strlen(a)) || !b2b_valid_callid(b, strlen(b))) {
        c->io_printf(c->io_ud, "ERR invalid call-id\n"); return NSBC_INVAL;
    }
    b2b_core_t *core = b2b_from_ctx(ctx_from_ud(ud));
    if (!core) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    int rc = b2b_bridge(core, a, b);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK bridged %s ↔ %s\n", a, b);
        log_audit("oam", "uuid-bridge", "a=%s b=%s result=ok", a, b);
    } else if (rc == NSBC_NOENT) {
        c->io_printf(c->io_ud, "ERR notfound\n");
    } else if (rc == NSBC_NOTSUP) {
        c->io_printf(c->io_ud, "ERR not-supported\n");
    } else {
        c->io_printf(c->io_ud, "ERR bridge failed rc=%d\n", rc);
    }
    return rc;
}

/* ==================================================================
 * uuid_broadcast / uuid_break（REQ-CCMD-001，L2）
 *   uuid_broadcast <call-id> <path>   注入音频
 *   uuid_break <call-id>              打断当前媒体流
 * ==================================================================*/

static int cmd_uuid_broadcast(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 3) { c->io_printf(c->io_ud, "ERR missing wav path\n"); return NSBC_INVAL; }
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }
    int rc = b2b_broadcast_start(call, -1, argv[2]);
    if (rc == NSBC_OK) c->io_printf(c->io_ud, "OK broadcast %s %s\n", callid, argv[2]);
    else if (rc == NSBC_NOTSUP) c->io_printf(c->io_ud, "ERR not-supported\n");
    else c->io_printf(c->io_ud, "ERR broadcast failed rc=%d\n", rc);
    return rc;
}

static int cmd_uuid_break(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }

    /* §8 双模扩展：通过 ctx 槽位（非反向 include）停 pb + cancel sleep */
    nsbc_ctx_t *ctx = ctx_from_ud(ud);
    int pb = 0, sl = 0;
    if (ctx) {
        if (ctx->pb_stop_if_playing) pb = ctx->pb_stop_if_playing(call);
        if (ctx->dp_sleep_cancel)   sl = ctx->dp_sleep_cancel(call);
    }

    /* 原有：打断 media_bug/broadcast（NOTSUP 也不是错误——说明没挂 broadcast） */
    int rc = b2b_broadcast_break(call, -1);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK break %s (pb=%d sleep=%d)\n", callid, pb, sl);
    } else if (rc == NSBC_NOTSUP) {
        c->io_printf(c->io_ud, "OK break %s (pb=%d sleep=%d) [broadcast not-active]\n",
                     callid, pb, sl);
        rc = NSBC_OK;  /* broadcast 未挂但 pb/sleep 可能已停——算成功 */
    } else {
        c->io_printf(c->io_ud, "ERR break failed rc=%d\n", rc);
    }

    /* fire ESL 事件 */
    if (ctx && ctx->esl_event_fire) {
        ctx->esl_event_fire("PLAYBACK_STOP",
                            "{\"reason\":\"uuid_break\"}",
                            strlen("{\"reason\":\"uuid_break\"}"));
    }
    return rc;
}

/* ==================================================================
 * uuid_playback <call-id> <wav|chain> [side=-1] [loop=0]（L2）
 *
 * wav 支持管道符拼接："9.wav|5.wav|2.wav|7.wav|agent.wav"
 *   → pb_start_chain EOF 自动串播；单文件等价 pb_start。
 * side: -1=both(默认), 0=A, 1=B
 * loop: 0=播一次 EOF 停(默认), 1=循环（chain 模式忽略 loop）
 * ==================================================================*/

#define PB_CHAIN_MAX_OAM 8

static int cmd_uuid_playback(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 3 || !argv[2] || argv[2][0] == '\0') {
        c->io_printf(c->io_ud, "ERR missing wav path (chain: a.wav|b.wav|c.wav)\n");
        return NSBC_INVAL;
    }

    int side = PB_SIDE_BOTH; /* -1 */
    int loop = 0;
    if (argc >= 4 && argv[3][0] != '\0') {
        side = atoi(argv[3]);
        if (side != -1 && side != 0 && side != 1) {
            c->io_printf(c->io_ud, "ERR side must be -1|0|1\n");
            return NSBC_INVAL;
        }
    }
    if (argc >= 5 && argv[4][0] != '\0') {
        loop = atoi(argv[4]);
        if (loop != 0 && loop != 1) {
            c->io_printf(c->io_ud, "ERR loop must be 0|1\n");
            return NSBC_INVAL;
        }
    }

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }

    /* 解析管道符 chain —— 原地切分需要可写副本 */
    const char *chain = argv[2];
    size_t cl = strlen(chain);
    char *chain_copy = (char *)malloc(cl + 1);
    if (!chain_copy) { c->io_printf(c->io_ud, "ERR nomem\n"); return NSBC_NOMEM; }
    memcpy(chain_copy, chain, cl + 1);

    const char *wav_list[PB_CHAIN_MAX_OAM] = {0};
    int n = 0;
    char *p = chain_copy;
    while (*p && n < PB_CHAIN_MAX_OAM) {
        wav_list[n++] = p;
        char *pipe = strchr(p, '|');
        if (pipe) { *pipe = '\0'; p = pipe + 1; }
        else break;
    }

    pb_ctx_t *pb = NULL;
    int rc;
    if (n == 1) {
        /* 单文件 → pb_start（支持 loop 语义） */
        rc = pb_start(call, wav_list[0], side, loop, &pb);
    } else {
        /* 多文件 chain → pb_start_chain（chain 忽略 loop，内部 EOF 自动切下一个） */
        rc = pb_start_chain(call, wav_list, n, side, &pb);
    }

    free(chain_copy);

    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK playback n=%d side=%d %s\n", n, side, callid);
        log_audit("oam", "uuid-playback",
                  "call-id=%s n=%d side=%d loop=%d result=ok",
                  callid, n, side, loop);
        return NSBC_OK;
    } else if (rc == NSBC_NOENT) {
        c->io_printf(c->io_ud, "ERR call not found\n");
    } else if (rc == NSBC_NOTSUP) {
        c->io_printf(c->io_ud, "ERR not-supported\n");
    } else {
        c->io_printf(c->io_ud, "ERR playback failed rc=%d\n", rc);
    }
    log_audit("oam", "uuid-playback",
              "call-id=%s n=%d side=%d result=err rc=%d",
              callid, n, side, rc);
    return rc;
}

/* ==================================================================
 * uuid_playback_stop <call-id>（L2）—— 强制停止播放（幂等）
 * ==================================================================*/

static int cmd_uuid_playback_stop(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }

    int rc = pb_stop(call);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK playback stopped %s\n", callid);
        log_audit("oam", "uuid-playback-stop", "call-id=%s result=ok", callid);
        return NSBC_OK;
    } else if (rc == NSBC_NOENT) {
        /* 没在播也算成功（幂等） */
        c->io_printf(c->io_ud, "OK no-active-playback %s\n", callid);
        return NSBC_OK;
    }
    c->io_printf(c->io_ud, "ERR playback stop failed rc=%d\n", rc);
    return rc;
}

/* ==================================================================
 * uuid_playback_status <call-id>（L1 只读）—— active/side/loop
 * ==================================================================*/

static int cmd_uuid_playback_status(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }

    int side = 0, loop = 0;
    int active = pb_status(call, &side, &loop);
    if (active) {
        c->io_printf(c->io_ud,
                     "OK playback active=1 side=%d loop=%d call=%s\n",
                     side, loop, callid);
    } else {
        c->io_printf(c->io_ud,
                     "OK playback active=0 call=%s\n", callid);
    }
    return NSBC_OK;
}

/* ==================================================================
 * uuid_record <call-id> start|stop [path]（REQ-CCMD-001，L2）
 * ==================================================================*/

static int cmd_uuid_record(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 3) { c->io_printf(c->io_ud, "ERR usage: uuid_record <id> start|stop [path]\n"); return NSBC_INVAL; }
    const char *action = argv[2];
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }

    int rc;
    if (strcmp(action, "start") == 0) {
        rc = b2b_record_start(call, 0 /* MIXED */,
                              argc >= 4 ? argv[3] : NULL, "manual");
    } else if (strcmp(action, "stop") == 0) {
        char path[256] = {0};
        rc = b2b_record_stop(call, "manual", path, sizeof(path));
        if (rc == NSBC_OK) {
            c->io_printf(c->io_ud, "OK record stopped %s path=%s\n", callid, path[0] ? path : "-");
            {
                char sess[512];
                snprintf(sess, sizeof(sess),
                         "{\"event\":\"record_stop\",\"call_id\":\"%s\",\"path\":\"%s\"}",
                         callid, path[0] ? path : "");
                uds_send_session(sess);
            }
            return NSBC_OK;
        }
    } else {
        c->io_printf(c->io_ud, "ERR invalid action (start|stop)\n");
        return NSBC_INVAL;
    }
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK record start %s\n", callid);
        {
            char sess[512];
            snprintf(sess, sizeof(sess),
                     "{\"event\":\"record_start\",\"call_id\":\"%s\"}",
                     callid);
            uds_send_session(sess);
        }
        return NSBC_OK;
    }
    if (rc == NSBC_NOTSUP) c->io_printf(c->io_ud, "ERR not-supported\n");
    else c->io_printf(c->io_ud, "ERR record failed rc=%d\n", rc);
    return rc;
}

/* ==================================================================
 * uuid_answer <call-id>（REQ-CCMD-001，L2）——P0 已实装
 * ==================================================================*/

static int cmd_uuid_answer(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }
    int rc = b2b_answer_call(call, -1, NULL, 0);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK answered %s\n", callid);
        log_audit("oam", "uuid-answer", "call-id=%s result=ok", callid);
        return NSBC_OK;
    }
    if (rc == NSBC_NOENT) { c->io_printf(c->io_ud, "ERR already-connected\n"); return NSBC_OK; }
    c->io_printf(c->io_ud, "ERR answer failed rc=%d\n", rc);
    return rc;
}

/* ==================================================================
 * uuid_send_dtmf <call-id> <digits>（REQ-CCMD-001，L2）
 * ==================================================================*/

static int cmd_uuid_send_dtmf(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 3 || !argv[2] || argv[2][0] == '\0' || strlen(argv[2]) > 32) {
        c->io_printf(c->io_ud, "ERR invalid digits len [1..32]\n");
        return NSBC_INVAL;
    }
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }
    int rc = b2b_send_dtmf(call, 0 /* A 腿（入信令端） */,
                           argv[2], strlen(argv[2]), 26, 100);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK dtmf sent %s %s\n", callid, argv[2]);
        {
            char sess[256];
            snprintf(sess, sizeof(sess),
                     "{\"event\":\"dtmf\",\"call_id\":\"%s\",\"digits\":\"%s\"}",
                     callid, argv[2]);
            uds_send_session(sess);
        }
    } else if (rc == NSBC_NOTSUP) c->io_printf(c->io_ud, "ERR not-supported\n");
    else c->io_printf(c->io_ud, "ERR dtmf failed rc=%d\n", rc);
    return rc;
}

/* ==================================================================
 * send_msg <call-id> <body> / send_msg <body>（无 call-id → 当前会话占位）
 * 对话内发送 MESSAGE（RFC 3428，REQ-CCMD-001），L2，审计。
 * 实际当前会话 UUID 定位是 P1（需会话表）；P0 版本强制 call-id 位置参数。
 * ==================================================================*/
static int cmd_send_msg(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    /* body 从 argv[2] 起（含后续所有 argv 拼接，支持空格文本） */
    if (argc < 3 || !argv[2] || argv[2][0] == '\0') {
        c->io_printf(c->io_ud, "ERR missing message body\n");
        return NSBC_INVAL;
    }
    size_t body_cap = 4096;
    char *body = alloca(body_cap);
    body[0] = '\0';
    size_t used = 0;
    for (int i = 2; i < argc; ++i) {
        size_t al = strlen(argv[i]);
        if (used + al + 2 >= body_cap) break;
        if (used) body[used++] = ' ';
        memcpy(body + used, argv[i], al);
        used += al;
    }
    body[used] = '\0';

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) { c->io_printf(c->io_ud, "ERR notfound\n"); return NSBC_NOENT; }

    log_audit("oam", "send_msg", "callid=%s body=%s", callid, body);

    int rc = b2b_send_message(call, -1 /* 自动选对端 */, body, used);
    if (rc == NSBC_OK) c->io_printf(c->io_ud, "OK msg sent %s %s\n", callid, body);
    else if (rc == NSBC_NOENT) c->io_printf(c->io_ud, "ERR notfound\n");
    else if (rc == NSBC_AGAIN) c->io_printf(c->io_ud, "ERR busy (in-dialog pending)\n");
    else c->io_printf(c->io_ud, "ERR send_msg failed rc=%d\n", rc);
    return rc;
}

/* ==================================================================
 * uuid_getvar / uuid_setvar <call-id> <name> [value]（L1/L2）
 *
 * 通道变量需先挂在 b2b_call_t 上（P1 接线）。P0 占位：
 *   getvar → ERR not-supported
 *   setvar → ERR not-supported
 * 注：uuid_setvar 是 L2（写操作），uuid_getvar 是 L1（只读）。
 * ==================================================================*/

static int cmd_uuid_getvar(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 3 || !argv[2] || argv[2][0] == '\0') {
        c->io_printf(c->io_ud, "ERR missing var name\n"); return NSBC_INVAL;
    }
    const char *name = argv[2];

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        return NSBC_NOENT;
    }
    char val[512];
    int rc = b2b_call_get_var(call, -1, name, val, sizeof(val));
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK %s=%s\n", name, val);
    } else if (rc == NSBC_NOENT) {
        c->io_printf(c->io_ud, "ERR var not found\n");
    } else {
        c->io_printf(c->io_ud, "ERR getvar failed rc=%d\n", rc);
    }
    return rc;
}

static int cmd_uuid_setvar(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 3 || !argv[2] || argv[2][0] == '\0') {
        c->io_printf(c->io_ud, "ERR missing var name\n"); return NSBC_INVAL;
    }
    const char *name = argv[2];
    const char *value = (argc >= 4 && argv[3]) ? argv[3] : "";

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        log_audit("oam", "uuid-setvar", "call-id=%s name=%s result=notfound", callid, name);
        return NSBC_NOENT;
    }
    int rc = b2b_call_set_var(call, -1, name, value);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK set %s\n", name);
        log_audit("oam", "uuid-setvar", "call-id=%s name=%s result=ok", callid, name);
    } else if (rc == NSBC_PERM_DENIED) {
        c->io_printf(c->io_ud, "ERR permission denied (system readonly)\n");
        log_audit("oam", "uuid-setvar", "call-id=%s name=%s result=perm-denied", callid, name);
    } else {
        c->io_printf(c->io_ud, "ERR setvar failed rc=%d\n", rc);
        log_audit("oam", "uuid-setvar", "call-id=%s name=%s result=err rc=%d", callid, name, rc);
    }
    return rc;
}

/* ==================================================================
 * FS 风格 {k=v,k=v} 变量块解析（originate / uuid_bridge 共用）
 *
 * 解析 argv[1] 里最前方的 "{...}" 变量块；无变量块时 *out_buf 指向 src。
 * 变量名大小写不敏感；白名单外变量只 warn 不 reject。
 * ==================================================================*/
static int parse_fs_brace_vars(const char *src, const char **out_buf,
                                int *opt_timeout,
                                char *opt_orig_num, size_t opt_orig_num_sz,
                                char *opt_orig_name, size_t opt_orig_name_sz,
                                char *opt_realm, size_t opt_realm_sz,
                                char *opt_audio_codecs, size_t opt_audio_sz,
                                char *opt_video_codecs, size_t opt_video_sz,
                                int *opt_sched_hangup_s,
                                int *opt_originate_call_timeout_s)
{
    if (!src || !*src || !out_buf) return NSBC_INVAL;
    /* 跳过开头空白 */
    while (*src == ' ' || *src == '\t') src++;
    if (*src != '{') { *out_buf = src; return NSBC_OK; }
    const char *rb = strchr(src + 1, '}');
    if (!rb) { *out_buf = src; return NSBC_INVAL; }
    /* 变量串 */
    size_t blen = (size_t)(rb - src - 1);
    if (blen == 0) { *out_buf = rb + 1; return NSBC_OK; }
    char buf[1024];
    if (blen >= sizeof(buf)) blen = sizeof(buf) - 1;
    memcpy(buf, src + 1, blen); buf[blen] = '\0';

    /* 按 ',' 分隔 k=v */
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
        /* trim 前后空格 */
        while (*tok == ' ' || *tok == '\t') tok++;
        size_t tlen = strlen(tok);
        while (tlen > 0 && (tok[tlen-1] == ' ' || tok[tlen-1] == '\t')) tok[--tlen] = '\0';
        if (!*tok) continue;
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *key = tok;
        const char *val = eq + 1;
        if (!*val) continue;

        /* 变量名白名单（strcasecmp 实现大小写不敏感） */
        if (!strcasecmp(key, "originate_timeout")) {
            if (*opt_timeout == 0) { /* 允许 argv[2..] 后置覆盖 */
                int is_num = 1;
                for (const char *p = val; *p; ++p) if (*p < '0' || *p > '9') { is_num = 0; break; }
                if (is_num) {
                    int t = atoi(val);
                    if (t >= 0 && t <= 3600) *opt_timeout = t;
                }
            }
        } else if (!strcasecmp(key, "origination_caller_id_number")) {
            if (!opt_orig_num[0] && strlen(val) < opt_orig_num_sz)
                snprintf(opt_orig_num, opt_orig_num_sz, "%s", val);
        } else if (!strcasecmp(key, "effective_caller_id_number")) {
            /* effective 是 FS 别名 —— 只在 origination 未设时填 */
            if (!opt_orig_num[0] && strlen(val) < opt_orig_num_sz)
                snprintf(opt_orig_num, opt_orig_num_sz, "%s", val);
        } else if (!strcasecmp(key, "origination_caller_id_name")) {
            if (!opt_orig_name[0] && strlen(val) < opt_orig_name_sz)
                snprintf(opt_orig_name, opt_orig_name_sz, "%s", val);
        } else if (!strcasecmp(key, "realm") || !strcasecmp(key, "tenant")) {
            /* 多租户：显式指定被叫所在 realm（租户域）。
             * cmd_originate 会用它把 call-url 重写成 user@realm 格式再调 resolve。 */
            if (opt_realm && opt_realm_sz && !opt_realm[0] && strlen(val) < opt_realm_sz)
                snprintf(opt_realm, opt_realm_sz, "%s", val);
        } else if (!strcasecmp(key, "audio_codecs") || !strcasecmp(key, "codecs")) {
            /* REQ-ORIGINATE-004：自动 SDP 的音频 codec 列表。
             * 例 {audio_codecs=PCMU,PCMA,G722} → 生成 3 个 a=rtpmap + m=audio 行 PT 列表。 */
            if (opt_audio_codecs && opt_audio_sz && !opt_audio_codecs[0] && strlen(val) < opt_audio_sz)
                snprintf(opt_audio_codecs, opt_audio_sz, "%s", val);
        } else if (!strcasecmp(key, "video_codecs")) {
            /* REQ-ORIGINATE-004：自动 SDP 的视频 codec 列表。
             * 例 {video_codecs=H264} → 生成 m=video 行 + a=rtpmap，offer_hook 激活端口。 */
            if (opt_video_codecs && opt_video_sz && !opt_video_codecs[0] && strlen(val) < opt_video_sz)
                snprintf(opt_video_codecs, opt_video_sz, "%s", val);
        } else if (!strcasecmp(key, "sched_hangup")) {
            /* REQ-DP-TIMEOUT-001：接通后最大通话时长（秒）。
             * 例 {sched_hangup=3600} → 通话 1h 后强制挂断（cause=486）。
             * 0=不限；范围 0..86400（24h）。 */
            if (opt_sched_hangup_s) {
                int is_num = 1;
                for (const char *p = val; *p; ++p) if (*p < '0' || *p > '9') { is_num = 0; break; }
                if (is_num) {
                    int t = atoi(val);
                    if (t >= 0 && t <= 86400) *opt_sched_hangup_s = t;
                }
            }
        } else if (!strcasecmp(key, "originate_call_timeout")) {
            /* REQ-DP-TIMEOUT-001：originate B-leg 等待接通超时（秒）。
             * 例 {originate_call_timeout=30} → B-leg 只等 30s 就 486。
             * 0=走全局默认 50s；范围 0..3600。 */
            if (opt_originate_call_timeout_s) {
                int is_num = 1;
                for (const char *p = val; *p; ++p) if (*p < '0' || *p > '9') { is_num = 0; break; }
                if (is_num) {
                    int t = atoi(val);
                    if (t >= 0 && t <= 3600) *opt_originate_call_timeout_s = t;
                }
            }
        } else {
            /* 其他 FS 变量（ignore_early_media / export_media / hangup_after_bridge 等）
             * 暂不处理，只 warn */
            llog(LOG_INFO, "oam", "originate brace var skip: %s", key);
        }
    }
    /* out_buf = '}' 之后，跳过后续空白 */
    const char *p = rb + 1;
    while (*p == ' ' || *p == '\t') p++;
    *out_buf = p;
    return NSBC_OK;
}

/* ==================================================================
 * originate [FS-brace-vars]<call-url> [&bridge(url)|&park|...] [key=value...]
 *
 * 完整 FS API 风格 + 原有 key=value 后置兼容。
 * ==================================================================*/

/* 解析 &ai 的括号后端名：&ai → 默认后端（out 置空）；&ai(<name>) → name。
 * 只允许 [A-Za-z0-9._-]（直接进 ai_backends.name / 日志），长度 1..63。
 * 返回 1=可用（out 已填或为空=用默认），0=括号内非法（调用方按默认后端继续）。 */
static int originate_parse_ai_backend(const char *app, char *out, size_t outsz)
{
    out[0] = '\0';
    const char *lp = strchr(app, '(');
    if (!lp) return 1;                       /* &ai → 用默认后端 */
    const char *rp = strchr(lp + 1, ')');
    if (!rp || rp == lp + 1) return 0;
    size_t n = (size_t)(rp - lp - 1);
    if (n >= outsz || n >= 64) return 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)lp[1 + i];
        int ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
              || (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
        if (!ok) return 0;
    }
    memcpy(out, lp + 1, n);
    out[n] = '\0';
    return 1;
}

static int cmd_originate(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 2 || !argv[1] || argv[1][0] == '\0') {
        c->io_printf(c->io_ud, "ERR missing call-url\n"); return NSBC_INVAL;
    }
    /* ---- 1. FS 大括号变量块 ---- */
    int opt_timeout = 0;
    char opt_caller[128] = {0};
    char opt_caller_name[128] = {0};
    char opt_realm[128] = {0};
    char opt_audio_codecs[128] = {0};   /* REQ-ORIGINATE-004 */
    char opt_video_codecs[128] = {0};   /* REQ-ORIGINATE-004 */
    int opt_sched_hangup_s = 0;         /* REQ-DP-TIMEOUT-001 */
    int opt_originate_call_timeout_s = 0; /* REQ-DP-TIMEOUT-001 */
    char bridge_url_buf[512] = {0};  /* 前置：argv[2+] 位置参数先写这里 */
    const char *bridge_url_saved = NULL;
    int post_app = B2B_APP_NONE;
    char ai_backend_buf[64] = {0};   /* &ai(<backend>) 的后端名（复用给 o.ai_backend）*/
    const char *rest = NULL;
    int rc = parse_fs_brace_vars(argv[1], &rest, &opt_timeout,
                                  opt_caller, sizeof(opt_caller),
                                  opt_caller_name, sizeof(opt_caller_name),
                                  opt_realm, sizeof(opt_realm),
                                  opt_audio_codecs, sizeof(opt_audio_codecs),
                                  opt_video_codecs, sizeof(opt_video_codecs),
                                  &opt_sched_hangup_s,
                                  &opt_originate_call_timeout_s);
    if (rc != NSBC_OK) {
        c->io_printf(c->io_ud, "ERR invalid brace-vars\n"); return NSBC_INVAL;
    }
    if (!rest || !*rest) {
        c->io_printf(c->io_ud, "ERR empty call-url after brace-vars\n"); return NSBC_INVAL;
    }

    /* rest 里可能还有 &app —— 先切出 dest 部分（& 之前） */
    const char *url = rest;
    size_t ul = strlen(url);
    if (ul > 512) { c->io_printf(c->io_ud, "ERR call-url too long\n"); return NSBC_INVAL; }
    const char *amp = strchr(url, '&');
    /* URL 字符集检查（& 之前部分） */
    {
        size_t url_ul = amp ? (size_t)(amp - url) : ul;
        for (size_t i = 0; i < url_ul; ++i) {
            unsigned char ch = (unsigned char)url[i];
            if (ch < 0x21 || ch > 0x7e) { c->io_printf(c->io_ud, "ERR invalid call-url\n"); return NSBC_INVAL; }
        }
    }

    /* ---- 2. argv[2..]：key=value 或位置参数（bridge 目标）----
     * FS 风格 "originate url1 url2" → url2 是 bridge 目标；
     * 也可以混合："originate {vars}url1 url2 timeout=30"。 */
    for (int i = 2; i < argc; ++i) {
        const char *kv = argv[i];
        if (!kv || !*kv) continue;
        const char *eq = strchr(kv, '=');
        if (!eq) {
            /* ★ FS app 语法：独立 argv token 以 & 开头。
             * 例 `originate user/1005 &bridge(user/1004)` —— ESL/cmd 分词后
             * argv[1]="user/1005"、argv[2]="&bridge(user/1004)"。
             *
             * BUGFIX：此分支必须排在「位置参数当 bridge 目标」之前。
             * 旧代码把 "&bridge(...)" 当 bridge 目标，用 strchr('&') 切出
             * ulen = & 下标 = 0 → bridge_url 被写成空串 → bridge 模式不成立，
             * 只呼 A 腿，B 腿（1004）永远不响。 */
            if (kv[0] == '&') {
                const char *app = kv + 1;
                size_t an = 0;
                while (app[an] && app[an] != '(' && app[an] != ')' &&
                       app[an] != ' ' && app[an] != '\t') an++;
                if (an == 6 && !strncasecmp(app, "bridge", 6)) {
                    const char *lp = strchr(app, '(');
                    const char *rp = lp ? strchr(lp + 1, ')') : NULL;
                    if (lp && rp && rp > lp + 1) {
                        size_t blen = (size_t)(rp - lp - 1);
                        if (blen < sizeof(bridge_url_buf)) {
                            memcpy(bridge_url_buf, lp + 1, blen);
                            bridge_url_buf[blen] = '\0';
                            bridge_url_saved = bridge_url_buf;
                            llog(LOG_INFO, "oam",
                                 "originate: argv app bridge-url='%s'", bridge_url_buf);
                        }
                    } else {
                        c->io_printf(c->io_ud, "ERR &bridge missing url\n");
                        return NSBC_INVAL;
                    }
                } else if (an == 4 && !strncasecmp(app, "park", 4)) {
                    post_app = B2B_APP_PARK;
                } else if (an == 6 && !strncasecmp(app, "hangup", 6)) {
                    post_app = B2B_APP_HANGUP;
                } else if (an == 4 && !strncasecmp(app, "echo", 4)) {
                    post_app = B2B_APP_ECHO;
                } else if (an == 2 && !strncasecmp(app, "ai", 2)) {
                    post_app = B2B_APP_AI;
                    if (!originate_parse_ai_backend(app, ai_backend_buf,
                                                    sizeof(ai_backend_buf)))
                        llog(LOG_INFO, "oam",
                             "originate &ai backend 非法 → 用默认后端");
                } else if (an > 0) {
                    llog(LOG_INFO, "oam", "originate argv-app skip: %.*s",
                         (int)an, app);
                }
                continue;
            }
            /* 非 key=value → bridge 目标（FS 位置参数风格） */
            if (bridge_url_buf[0]) {
                c->io_printf(c->io_ud, "ERR duplicate-bridge-url:%s\n", kv);
                return NSBC_INVAL;
            }
            size_t ulen = strlen(kv);
            if (ulen >= sizeof(bridge_url_buf)) {
                c->io_printf(c->io_ud, "ERR bridge-url too long\n");
                return NSBC_INVAL;
            }
            /* 如果这个位置参数还带 &app（如 "1001&echo"），切出 & 前部分当 bridge URL */
            const char *pa = strchr(kv, '&');
            if (pa) {
                ulen = (size_t)(pa - kv);
                /* & 后面的 app 也解析（同 &app 逻辑） */
                const char *app = pa + 1;
                size_t an = 0;
                while (app[an] && app[an] != '(' && app[an] != ')' &&
                       app[an] != ' ' && app[an] != '\t') an++;
                if (an == 6 && !strncasecmp(app, "bridge", 6)) {
                    /* 嵌套 bridge → 忽略（只支持一层） */
                } else if (an == 4 && !strncasecmp(app, "park", 4)) {
                    post_app = B2B_APP_PARK;
                } else if (an == 6 && !strncasecmp(app, "hangup", 6)) {
                    post_app = B2B_APP_HANGUP;
                } else if (an == 4 && !strncasecmp(app, "echo", 4)) {
                    post_app = B2B_APP_ECHO;
                } else if (an == 2 && !strncasecmp(app, "ai", 2)) {
                    /* 外呼转 AI：answer 后把该通呼叫挂到 AI 会话 */
                    post_app = B2B_APP_AI;
                    if (!originate_parse_ai_backend(app, ai_backend_buf,
                                                    sizeof(ai_backend_buf)))
                        llog(LOG_INFO, "oam",
                             "originate &ai backend 非法（只允许 [A-Za-z0-9._-]）→ 用默认后端");
                } else if (an > 0) {
                    llog(LOG_INFO, "oam", "originate argv-app skip: %.*s", (int)an, app);
                }
            }
            memcpy(bridge_url_buf, kv, ulen);
            bridge_url_buf[ulen] = '\0';
            bridge_url_saved = bridge_url_buf;
            llog(LOG_INFO, "oam", "originate: argv[2+] bridge-url='%s'", bridge_url_buf);
            continue;
        }
        size_t klen = (size_t)(eq - kv);
        size_t vlen = strlen(eq + 1);
        if (klen == 0 || vlen == 0) {
            c->io_printf(c->io_ud, "ERR empty-key-or-value in %s\n", kv);
            return NSBC_INVAL;
        }
        if (klen > 32) {
            c->io_printf(c->io_ud, "ERR key-too-long in %s\n", kv);
            return NSBC_INVAL;
        }
        char key[33] = {0};
        memcpy(key, kv, klen);

        if (strcmp(key, "timeout") == 0) {
            const char *v = eq + 1;
            int is_num = 1;
            for (const char *p = v; *p; ++p) if (*p < '0' || *p > '9') { is_num = 0; break; }
            if (!is_num) { c->io_printf(c->io_ud, "ERR timeout:not-an-integer\n"); return NSBC_INVAL; }
            opt_timeout = atoi(v);
            if (opt_timeout < 0 || opt_timeout > 3600) {
                c->io_printf(c->io_ud, "ERR timeout:out-of-range (0..3600)\n"); return NSBC_INVAL;
            }
        } else if (strcmp(key, "orig_caller_id") == 0) {
            if (vlen > 64) { c->io_printf(c->io_ud, "ERR orig_caller_id:too-long\n"); return NSBC_INVAL; }
            const char *v = eq + 1;
            for (const char *p = v; *p; ++p) {
                unsigned char ch = (unsigned char)*p;
                int ok = (ch >= '0' && ch <= '9') || ch == '+' || ch == '-' || ch == '*' || ch == '#';
                if (!ok) { c->io_printf(c->io_ud, "ERR orig_caller_id:invalid-char\n"); return NSBC_INVAL; }
            }
            snprintf(opt_caller, sizeof(opt_caller), "%s", v);
        } else if (strcmp(key, "orig_caller_name") == 0) {
            if (vlen >= sizeof(opt_caller_name)) {
                c->io_printf(c->io_ud, "ERR orig_caller_name:too-long\n"); return NSBC_INVAL;
            }
            snprintf(opt_caller_name, sizeof(opt_caller_name), "%s", eq + 1);
        } else {
            c->io_printf(c->io_ud, "ERR unknown-param:%s\n", key);
            return NSBC_INVAL;
        }
    }

    /* ---- 3. 尾随 app 解析（&bridge(url) / &park / &hangup / &echo） ----
     * 注意：bridge_url_buf / bridge_url_saved / post_app 已在函数顶部声明，
     * argv[2+] 位置参数可能已写值——这里 &app 解析时要先检查冲突。 */
    if (amp) {
        const char *app = amp + 1;
        /* app 名 = 到 '(' / ')' / 空白 / '\0' 为止 */
        size_t an = 0;
        while (app[an] && app[an] != '(' && app[an] != ')' &&
               app[an] != ' ' && app[an] != '\t') an++;
        if (an == 6 && !strncasecmp(app, "bridge", 6)) {
            const char *lp = strchr(app, '(');
            if (lp) {
                /* &bridge(url) —— 提取括号内 url */
                const char *rp = strchr(lp + 1, ')');
                if (rp && rp > lp + 1) {
                    size_t blen = (size_t)(rp - lp - 1);
                    if (blen < sizeof(bridge_url_buf)) {
                        memcpy(bridge_url_buf, lp + 1, blen);
                        bridge_url_buf[blen] = '\0';
                        bridge_url_saved = bridge_url_buf;
                    }
                }
            }
        } else if (an == 4 && !strncasecmp(app, "park", 4)) {
            post_app = B2B_APP_PARK;      /* REQ-ORIGINATE-003 待补：answer 后 hold 双腿 */
        } else if (an == 6 && !strncasecmp(app, "hangup", 6)) {
            post_app = B2B_APP_HANGUP;    /* REQ-ORIGINATE-003 待补：answer 后挂断 */
        } else if (an == 4 && !strncasecmp(app, "echo", 4)) {
            post_app = B2B_APP_ECHO;      /* 预留（无环回媒体，运行时告警） */
        } else if (an == 2 && !strncasecmp(app, "ai", 2)) {
            /* 外呼转 AI：originate 尾部 &ai / &ai(<backend>) */
            post_app = B2B_APP_AI;
            if (!originate_parse_ai_backend(app, ai_backend_buf, sizeof(ai_backend_buf)))
                llog(LOG_INFO, "oam",
                     "originate &ai backend 非法（只允许 [A-Za-z0-9._-]）→ 用默认后端");
        } else if (an > 0) {
            /* 其他 app（playback/answer 等）暂不支持，忽略不拒 */
            llog(LOG_INFO, "oam", "originate app skip: %.*s", (int)an, app);
        }
    }

    /* ---- 3a. 冲突检测：bridge 模式与 post_app 互斥 ----
     * argv[2+] 位置参数可能先填了 bridge_url，argv[1] 的 &app 又写了 post_app —— 报错。 */
    if (bridge_url_buf[0] && post_app != B2B_APP_NONE) {
        c->io_printf(c->io_ud,
                     "ERR bridge-url AND post-app are mutually exclusive\n");
        return NSBC_INVAL;
    }

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    /* ---- 4. 主 dest 路由解析 ---- */
    char ruri[512];
    size_t rlen = amp ? (size_t)(amp - url) : ul;
    if (rlen >= sizeof(ruri)) rlen = sizeof(ruri) - 1;
    memcpy(ruri, url, rlen);
    ruri[rlen] = '\0';

    /* ---- 4a. FS call-url → SIP URI 重写（多租户 realm）----
     * 如果大括号块里显式传了 realm/tenant，且 ruri 里没有 '@'（纯 FS 风格
     * `user/1001` 或 `1001`），重写成 `1001@realm` 让 resolve 正确路由到
     * 租户的 Location DB。有 '@'（已是 SIP URI 格式）则原样透传。 */
    if (opt_realm[0] && !strchr(ruri, '@')) {
        /* 支持两种 FS 格式：
         *   "user/1001" → "1001@realm"
         *   "1001"      → "1001@realm" */
        const char *fs_num = ruri;           /* 默认整个 ruri 就是号码 */
        const char *slash = strchr(ruri, '/');
        if (slash) fs_num = slash + 1;        /* user/1001 → 取 / 后面 */
        size_t num_len = strlen(fs_num);
        size_t realm_len = strlen(opt_realm);
        size_t new_len = num_len + 1 /* @ */ + realm_len;
        if (new_len < sizeof(ruri)) {
            memmove(ruri, fs_num, num_len);   /* 覆盖写 */
            ruri[num_len] = '@';
            memcpy(ruri + num_len + 1, opt_realm, realm_len);
            ruri[new_len] = '\0';
            rlen = new_len;
            llog(LOG_INFO, "oam", "originate: ruri rewritten → '%s' (realm=%s)",
                 ruri, opt_realm);
        }
    }

    b2b_orig_t o;
    memset(&o, 0, sizeof(o));
    o.from_user = "nsbc-api";
    o.to_uri = ruri;

    nsbc_sa_t dst;
    b2b_resolve_meta_t res_meta;
    char out_ruri[256];
    char out_to[256];
    memset(&dst, 0, sizeof(dst));
    memset(&res_meta, 0, sizeof(res_meta));
    rc = b2b_resolve_dst(b, ruri, rlen, &dst,
                             out_ruri, sizeof(out_ruri),
                             out_to, sizeof(out_to),
                             &res_meta);
    if (rc != NSBC_OK) {
        c->io_printf(c->io_ud, "ERR resolve failed rc=%d\n", rc);
        log_audit("oam", "originate", "url=%s result=resolve-fail rc=%d", argv[1], rc);
        return rc;
    }
    o.to_uri = out_ruri[0] ? out_ruri : ruri;
    o.dst = dst;
    o.resolve_meta = res_meta;  /* ★ 把 resolve 拿到的 transport/NAT meta 直接传进 b2b_originate */

    /* ---- 5. bridge URL 路由解析（如有） ---- */
    if (bridge_url_saved && bridge_url_buf[0]) {
        char br_ruri[512];
        size_t br_len = strlen(bridge_url_buf);
        memcpy(br_ruri, bridge_url_buf, br_len + 1);

        /* ---- 5a. bridge URL 也需要 FS → SIP URI 重写（realm）----
         * 同主 dest：有 realm 且无 @ → 重写成 user@realm */
        if (opt_realm[0] && !strchr(br_ruri, '@')) {
            const char *fs_num = br_ruri;
            const char *slash = strchr(br_ruri, '/');
            if (slash) fs_num = slash + 1;
            size_t num_len = strlen(fs_num);
            size_t realm_len = strlen(opt_realm);
            size_t new_len = num_len + 1 + realm_len;
            if (new_len < sizeof(br_ruri)) {
                memmove(br_ruri, fs_num, num_len);
                br_ruri[num_len] = '@';
                memcpy(br_ruri + num_len + 1, opt_realm, realm_len);
                br_ruri[new_len] = '\0';
                br_len = new_len;
                llog(LOG_INFO, "oam",
                     "originate: bridge-ruri rewritten → '%s' (realm=%s)",
                     br_ruri, opt_realm);
            }
        }

        nsbc_sa_t br_dst;
        b2b_resolve_meta_t br_meta;
        char br_out_ruri[256], br_out_to[256];
        memset(&br_dst, 0, sizeof(br_dst));
        memset(&br_meta, 0, sizeof(br_meta));
        rc = b2b_resolve_dst(b, br_ruri, br_len, &br_dst,
                                br_out_ruri, sizeof(br_out_ruri),
                                br_out_to, sizeof(br_out_to),
                                &br_meta);
        if (rc != NSBC_OK) {
            c->io_printf(c->io_ud, "ERR bridge resolve failed rc=%d\n", rc);
            log_audit("oam", "originate", "bridge=%s result=resolve-fail rc=%d", bridge_url_buf, rc);
            return rc;
        }
        /* ★ BUGFIX：B 腿必须使用 resolve_cb 规范化后的 SIP URI。
         *
         * 旧代码直接 o.bridge_url = bridge_url_buf（原始 FS 风格 "user/1004"），
         * 而 bw_start_b_task 会把它原样写进 leg[1].to/ruri/target，最终
         * send_invite_b 拼出的请求行是 "INVITE user/1004 SIP/2.0" ——
         * Request-URI 不是 sip:/sips: scheme，对端软电话直接拒收/丢弃，
         * 表现为「A 腿（1005）正常振铃，B 腿（1004）完全不响」。
         *
         * A 腿（上面 1512 行）一直用的是 out_ruri，所以 A 腿正常。
         * br_out_ruri 是本函数栈缓冲；b2b_originate 内部会把它 snprintf 拷贝
         * 进 bridge_wait_item.bridge_url，不存在生命周期问题。 */
        o.bridge_url = br_out_ruri[0] ? br_out_ruri : br_ruri;
        o.bridge_dst = br_dst;
        o.bridge_resolve_meta = br_meta;
        llog(LOG_INFO, "oam", "originate: bridge-url normalized '%s' -> '%s'",
             bridge_url_buf, o.bridge_url);
    }

    /* ---- 6. 传递参数 ---- */
    if (opt_audio_codecs[0] || opt_video_codecs[0])
        llog(LOG_INFO, "oam",
             "originate: codecs audio=[%s] video=[%s]",
             opt_audio_codecs[0] ? opt_audio_codecs : "-",
             opt_video_codecs[0] ? opt_video_codecs : "-");
    if (opt_timeout > 0)
        o.timeout_ms = opt_timeout * 1000;
    if (opt_caller[0])
        o.orig_caller_id = opt_caller;
    if (opt_caller_name[0])
        o.orig_caller_id_name = opt_caller_name;
    /* REQ-ORIGINATE-003 待补：尾随 app（&park/&hangup/&echo），bridge 模式此值为 NONE */
    o.post_app = post_app;
    /* 外呼转 AI：&ai(<backend>) 指定的后端名（空=Go agent 默认后端）。
     * ai_backend_buf 是 cmd_originate 的栈缓冲 —— b2b_originate 入口已把它
     * 拷进 call（post_ai_backend），后置 app 由 TimerThread 在 B 腿接通后
     * 执行，不再依赖本栈缓冲的生命周期。 */
    o.ai_backend = ai_backend_buf[0] ? ai_backend_buf : NULL;

    /* REQ-ORIGINATE-004：auto SDP codec 控制 */
    if (opt_audio_codecs[0]) {
        snprintf(o.audio_codecs, sizeof(o.audio_codecs), "%s", opt_audio_codecs);
        llog(LOG_INFO, "oam", "originate: audio_codecs='%s'", opt_audio_codecs);
    }
    if (opt_video_codecs[0]) {
        snprintf(o.video_codecs, sizeof(o.video_codecs), "%s", opt_video_codecs);
        llog(LOG_INFO, "oam", "originate: video_codecs='%s'", opt_video_codecs);
    }

    /* REQ-DP-TIMEOUT-001：OAM brace var 新支持 — 接通后最大通话时长 + B-leg 等待接通超时 */
    if (opt_sched_hangup_s > 0) {
        o.sched_hangup_s = opt_sched_hangup_s;
        llog(LOG_INFO, "oam", "originate: sched_hangup=%ds", opt_sched_hangup_s);
    }
    if (opt_originate_call_timeout_s > 0) {
        o.originate_call_timeout_s = opt_originate_call_timeout_s;
        llog(LOG_INFO, "oam", "originate: originate_call_timeout=%ds", opt_originate_call_timeout_s);
    }

    b2b_call_t *call = NULL;
    rc = b2b_originate(b, &o, &call);
    if (rc == NSBC_OK) {
        char cid[DLG_CALLID_MAX] = {0};
        if (call) {
            call_lock(call);
            /* bridge 模式：report 先呼的 leg[0]（A 腿）；单腿模式：leg[1] */
            int report_leg = (bridge_url_saved && bridge_url_buf[0]) ? 0 : 1;
            snprintf(cid, sizeof(cid), "%s", call->leg[report_leg].callid[0]
                     ? call->leg[report_leg].callid : "");
            call_unlock(call);
        }
        c->io_printf(c->io_ud, "OK originate-dispatched call-id=%s\n", cid);
        log_audit("oam", "originate", "url=%s call-id=%s bridge=%s result=ok",
                  argv[1], cid, bridge_url_buf[0] ? bridge_url_buf : "-");
    } else if (rc == NSBC_NOSPC) {
        c->io_printf(c->io_ud, "ERR no-space (concurrent limit)\n");
        log_audit("oam", "originate", "url=%s result=no-space", argv[1]);
    } else if (rc == NSBC_TIMEOUT) {
        c->io_printf(c->io_ud, "ERR originate timeout\n");
        log_audit("oam", "originate", "url=%s result=timeout", argv[1]);
    } else {
        c->io_printf(c->io_ud, "ERR originate failed rc=%d\n", rc);
        log_audit("oam", "originate", "url=%s result=err rc=%d", argv[1], rc);
    }
    return rc;
}

/* ==================================================================
 * status（REQ-CCMD-001，L1 只读）—— 系统综合状态
 * ==================================================================*/

static int cmd_status(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv;
    if (!c || !c->io_printf) return NSBC_INVAL;
    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    char out[4096];
    int rc = b2b_status(b, out, sizeof(out));
    if (rc == NSBC_OK)
        c->io_printf(c->io_ud, "%s", out);
    else
        c->io_printf(c->io_ud, "ERR status unavailable\n");
    return rc;
}

/* ==================================================================
 * sofia profile <name> rescan（REQ-SIP-PROFILE-001，L2）
 *
 * 与 sip_profiles_reload_json 同口径——reload_commands.c 已有
 * profiles.reload，这里做别名：解析出 profile 名 → 调 sip_profile 重加载。
 * P0 占位：直接返回 ERR not-supported（实际 reloadjson 接口需 JSON 体）。
 * ==================================================================*/

/* ==================================================================
 * SIP trace on/off — 辅助函数
 * on=1 时：
 *   1) sip_tr_set_trace(1)                     — 打开 trace 开关
 *   2) obs_sub_add 当前连接到 OBS_TOPIC_TRACE   — 独立 topic，不污染 log
 *
 * on=0 时对称清理：
 *   1) sip_tr_set_trace(0)                     — 关 trace
 *   2) obs_sub_del 当前连接的 OBS_TOPIC_TRACE  — 退订（只碰 TRACE，不碰 LOG）
 *
 * ⚠️ 不自动升 loglevel！sip_trace_dump 走 obs_sub_publish_trace（独立
 * TRACE topic），CLI 订阅 trace topic 就能实时收到，完全不依赖 loglevel。
 * auto-loglevel-upgrade was a severe old bug: global DEBUG floods all module DEBUG logs
 * 疯狂产出 → log topic 帧爆炸 → CLI event_hook 疯狂 poll → CPU 飙 200%+。
 * 需要看 DEBUG 日志的用户自己调 console loglevel。
 *
 * ⚠️ 永远不碰 LOG topic！LOG 由 CLI auto-sub 或用户手动 sub 管，
 * siptrace 只负责 TRACE topic。职责分离，避免影响其他 topic。
 * ==================================================================*/
static void siptrace_apply(cmd_ctx_t *c, int on, const char *cmd_name)
{
    sip_tr_set_trace(on);
    if (c && c->io_ud) {
        obs_sub_hub_t *hub = obs_sub_global();
        if (hub) {
            if (on) {
                /* 加订 TRACE（幂等；已经订了不会重复加） */
                obs_sub_add(hub, c->io_ud, OBS_TOPIC_TRACE);
            } else {
                /* 退订 TRACE（对称清理；没订过也安全，obs_sub_del 幂等） */
                obs_sub_del(hub, c->io_ud, OBS_TOPIC_TRACE);
            }
        }
    }
    if (c && c->io_printf)
        c->io_printf(c->io_ud,
                     "OK %s siptrace %s\n", cmd_name, on ? "on" : "off");
    log_audit("oam", cmd_name, "siptrace=%d", on);
}

static int cmd_sofia(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    /* sofia global siptrace on|off  — 全局 SIP 包 trace 开关 */
    if (argc >= 4 && argv[1] && strcmp(argv[1], "global") == 0 &&
        argv[2] && strcmp(argv[2], "siptrace") == 0) {
        int on = (strcmp(argv[3], "on") == 0 || strcmp(argv[3], "1") == 0 ||
                  strcasecmp(argv[3], "true") == 0);
        siptrace_apply(c, on, "sofia global");
        return NSBC_OK;
    }
    /* sofia siptrace on|off  — 简写 */
    if (argc >= 3 && argv[1] && strcmp(argv[1], "siptrace") == 0) {
        int on = (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "1") == 0 ||
                  strcasecmp(argv[2], "true") == 0);
        siptrace_apply(c, on, "sofia");
        return NSBC_OK;
    }
    /* sofia profile <name> rescan — 沿用 FreeSWITCH 别名，当前 Web DB 是权威 */
    if (argc < 4 || !argv[1] || strcmp(argv[1], "profile") != 0 ||
        !argv[2] || argv[2][0] == '\0' || !argv[3] || strcmp(argv[3], "rescan") != 0) {
        c->io_printf(c->io_ud, "ERR usage: sofia profile <name> rescan | sofia [global] siptrace on|off\n");
        return NSBC_INVAL;
    }
    c->io_printf(c->io_ud, "ERR not-supported (use profiles.reload)\n");
    log_audit("oam", "sofia-profile-rescan", "name=%s result=not-supported", argv[2]);
    return NSBC_NOTSUP;
}

/* ==================================================================
 * console loglevel <level> — 动态切换日志级别（类似 FreeSWITCH console loglevel）
 *   level: 0=EMERG 1=ALERT 2=CRIT 3=ERR 4=WARN 5=NOTICE 6=INFO 7=DEBUG
 *          或字符串 emerg/alert/crit/err/warn/notice/info/debug
 *   例：console loglevel 7     — 打开 DEBUG
 *       console loglevel info  — 切回 INFO
 *       console loglevel       — 显示当前级别
 *
 * console siptrace on|off — 简写（等价 sofia siptrace on|off）
 * ==================================================================*/
static int cmd_console(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;

    if (argc < 2) {
        /* 无参数 — 显示当前状态 */
        log_level_t cur = log_get_level();
        const char *names[] = {"EMERG","ALERT","CRIT","ERR","WARN","NOTICE","INFO","DEBUG"};
        int on = sip_tr_get_trace();
        c->io_printf(c->io_ud, "console loglevel=%d(%s) siptrace=%s\n",
                     (int)cur, cur >= 0 && cur <= 7 ? names[cur] : "?",
                     on ? "on" : "off");
        return NSBC_OK;
    }

    /* console siptrace on|off */
    if (strcmp(argv[1], "siptrace") == 0) {
        if (argc < 3) {
            c->io_printf(c->io_ud, "ERR usage: console siptrace on|off\n");
            return NSBC_INVAL;
        }
        int on = (strcmp(argv[2], "on") == 0 || strcmp(argv[2], "1") == 0 ||
                  strcasecmp(argv[2], "true") == 0);
        siptrace_apply(c, on, "console");
        return NSBC_OK;
    }

    /* console loglevel <level> */
    if (strcmp(argv[1], "loglevel") == 0) {
        /* 回显当前 */
        if (argc < 3) {
            log_level_t cur = log_get_level();
            const char *names[] = {"EMERG","ALERT","CRIT","ERR","WARN","NOTICE","INFO","DEBUG"};
            c->io_printf(c->io_ud, "console loglevel=%d(%s)\n",
                         (int)cur, cur >= 0 && cur <= 7 ? names[cur] : "?");
            return NSBC_OK;
        }
        int lvl = -1;
        const char *s = argv[2];
        /* 纯数字：0-7 */
        if (*s >= '0' && *s <= '7' && s[1] == '\0') {
            lvl = *s - '0';
        } else if (strcasecmp(s, "emerg") == 0 || strcasecmp(s, "emergency") == 0) lvl = 0;
        else if (strcasecmp(s, "alert") == 0) lvl = 1;
        else if (strcasecmp(s, "crit") == 0 || strcasecmp(s, "critical") == 0) lvl = 2;
        else if (strcasecmp(s, "err") == 0 || strcasecmp(s, "error") == 0) lvl = 3;
        else if (strcasecmp(s, "warn") == 0 || strcasecmp(s, "warning") == 0) lvl = 4;
        else if (strcasecmp(s, "notice") == 0) lvl = 5;
        else if (strcasecmp(s, "info") == 0 || strcasecmp(s, "informational") == 0) lvl = 6;
        else if (strcasecmp(s, "debug") == 0 || strcasecmp(s, "trace") == 0) lvl = 7;

        if (lvl < 0 || lvl > 7) {
            c->io_printf(c->io_ud,
                         "ERR invalid level '%s' (0-7 or emerg/alert/crit/err/warn/notice/info/debug)\n", s);
            return NSBC_INVAL;
        }
        log_level_t old = log_get_level();
        log_set_level((log_level_t)lvl);
        const char *names[] = {"EMERG","ALERT","CRIT","ERR","WARN","NOTICE","INFO","DEBUG"};
        c->io_printf(c->io_ud,
                     "OK console loglevel %d(%s) → %d(%s)\n",
                     (int)old, old >= 0 && old <= 7 ? names[old] : "?",
                     lvl, names[lvl]);
        log_audit("oam", "console-loglevel", "old=%d new=%d", (int)old, lvl);
        return NSBC_OK;
    }

    c->io_printf(c->io_ud, "ERR unknown console subcmd: %s (usage: console [loglevel|siptrace])\n",
                 argv[1]);
    return NSBC_INVAL;
}

/* ==================================================================
 * uuid_media_bug <call-id> start|stop|list [type-mask] [filter]
 *
 * REQ-MEDIA-BUG-001 L2：为指定 call 的媒体流附加 bug。
 *   start [mask=0x1F] [filter]  — mask 可省略默认全开；filter 未来用
 *   stop  [bug-id]               — 不指定 bug-id 则停所有 per-call bugs
 *   list                         — 列所有 per-call bugs（含 id/type/attach_time）
 * ==================================================================*/

static int cmd_uuid_media_bug(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 3) {
        c->io_printf(c->io_ud, "ERR usage: uuid_media_bug <call-id> start|stop|list [mask]\n");
        return NSBC_INVAL;
    }
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    const char *action = argv[2];

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    /* P0-1：find_ref 契约 —— 作用域守卫负责 put（含所有提前 return） */
    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;

    if (strcmp(action, "start") == 0) {
        uint32_t mask = 0x0F; /* 默认全开：RAW_RTP|RTCP|HEADER|SIP */
        if (argc >= 4 && argv[3]) {
            mask = (uint32_t)strtoul(argv[3], NULL, 0);
            if (mask == 0 || mask > 0xFF) {
                c->io_printf(c->io_ud, "ERR invalid mask (0x1..0xFF)\n");
                return NSBC_INVAL;
            }
        }
        if (!call) {
            c->io_printf(c->io_ud, "ERR call not found %s\n", callid);
            return NSBC_NOENT;
        }
        /* leg_mask=3 双腿；cb=NULL 让帧只被全局 consumers（hep_sink）处理 */
        uint64_t bug_id = media_bug_attach(call, 3,
                                           (media_bug_type_t)mask, NULL, NULL);
        if (bug_id > 0) {
            c->io_printf(c->io_ud, "OK bug started id=%lu mask=0x%x %s\n",
                         (unsigned long)bug_id, mask, callid);
            log_audit("oam", "uuid-media-bug",
                      "call-id=%s mask=0x%x result=ok id=%lu",
                      callid, mask, (unsigned long)bug_id);
            return NSBC_OK;
        }
        c->io_printf(c->io_ud, "ERR attach failed\n");
        return NSBC_ERR;
    }
    if (strcmp(action, "stop") == 0) {
        if (argc >= 4 && argv[3]) {
            uint64_t bug_id = (uint64_t)strtoull(argv[3], NULL, 0);
            media_bug_detach(bug_id);
            c->io_printf(c->io_ud, "OK bug %lu stopped\n", (unsigned long)bug_id);
            log_audit("oam", "uuid-media-bug",
                      "call-id=%s action=stop id=%lu",
                      callid, (unsigned long)bug_id);
        } else {
            if (!call) {
                c->io_printf(c->io_ud, "ERR call not found %s\n", callid);
                return NSBC_NOENT;
            }
            media_bug_detach_all_for_call(call);
            c->io_printf(c->io_ud, "OK all bugs stopped for %s\n", callid);
            log_audit("oam", "uuid-media-bug",
                      "call-id=%s action=stop-all", callid);
        }
        return NSBC_OK;
    }
    if (strcmp(action, "list") == 0) {
        char out[4096];
        media_bug_status(out, sizeof(out));
        c->io_printf(c->io_ud, "%s", out);
        return NSBC_OK;
    }
    c->io_printf(c->io_ud, "ERR unknown action (start|stop|list)\n");
    return NSBC_INVAL;
}

/* ==================================================================
 * media_bug purge_all — 全局强制清理所有 bugs（L2，审计）
 * ==================================================================*/

static int cmd_media_bug_purge(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    media_bug_purge_all();
    /* purge_all 返回 void；用 status 再看一眼清理后的 per-call bugs 数 */
    char out[4096];
    media_bug_status(out, sizeof(out));
    c->io_printf(c->io_ud, "OK purged all bugs\n%s", out);
    log_audit("oam", "media-bug-purge", "all purged");
    return NSBC_OK;
}

/* ==================================================================
 * snapshot <call-id> [leg=-1|0|1] [frames=1..3] — 视频抓图（L2，审计）
 * snapshot_status <job-id> — 查询抓图作业（L1）
 * codec_selftest — codec 编解码一致性自测（L1）
 * ==================================================================*/

static int cmd_snapshot(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;

    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    int leg = -1;   /* -1 = 双腿，谁有视频抓谁 */
    if (argc >= 3) {
        leg = atoi(argv[2]);
        if (leg < -1 || leg > 1) {
            c->io_printf(c->io_ud, "ERR leg must be -1|0|1\n");
            return NSBC_INVAL;
        }
    }
    int frames = 1;
    if (argc >= 4) {
        frames = atoi(argv[3]);
        if (frames < 1 || frames > SNAPSHOT_MAX_FRAMES) {
            c->io_printf(c->io_ud, "ERR frames must be 1..%d\n",
                         SNAPSHOT_MAX_FRAMES);
            return NSBC_INVAL;
        }
    }

    nsbc_ctx_t *xc = ctx_from_ud(ud);
    if (!xc || !xc->bridge) {
        c->io_printf(c->io_ud, "ERR media bridge not available\n");
        return NSBC_ERR;
    }
    b2b_core_t *b = b2b_from_ctx(xc);
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        log_audit("oam", "snapshot", "call-id=%s result=notfound", callid);
        return NSBC_NOENT;
    }

    bridge_mgr_t *m = (bridge_mgr_t *)xc->bridge;
    int started = 0;
    int count = (leg < 0) ? 2 : 1;
    for (int k = 0; k < count; ++k) {
        int L = (leg < 0) ? k : leg;
        if (!media_bridge_call_has_video(m, call, L)) {
            /* leg<0（web 抓图）时回一行 SKIP 给前端，避免"只有单边图"且无解释；
             * 服务端另留一条日志，区分"该腿没协商视频"与"job 失败"。 */
            llog(LOG_INFO, "oam",
                 "snapshot: skip leg=%d call=%s (video_pt_allowed_count=0)",
                 L, callid);
            if (leg >= 0) {
                c->io_printf(c->io_ud, "ERR no video on leg %d\n", L);
            } else {
                /* web 一次抓两条腿：把跳过原因回给前端，避免"只有单边图"无解释 */
                c->io_printf(c->io_ud, "SKIP snapshot leg=%d reason=NO_VIDEO\n", L);
            }
            continue;
        }
        snapshot_result_t why = SNAPSHOT_OK;
        uint64_t id = snapshot_job_start(m, call, L, 0, frames, NULL, NULL,
                                         &why);
        if (id == 0) {
            c->io_printf(c->io_ud, "ERR snapshot %s (leg %d)\n",
                         snapshot_result_name(why), L);
            if (leg < 0)
                c->io_printf(c->io_ud, "SKIP snapshot leg=%d reason=%s\n",
                             L, snapshot_result_name(why));
            continue;
        }
        c->io_printf(c->io_ud, "OK snapshot job=%" PRIu64
                     " leg=%d frames=%d result via snapshot_status\n",
                     id, L, frames);
        log_audit("oam", "snapshot", "call-id=%s job=%" PRIu64
                  " leg=%d frames=%d", callid, id, L, frames);
        ++started;
    }
    if (started == 0 && leg < 0)
        c->io_printf(c->io_ud, "ERR no video on any leg\n");
    return started > 0 ? NSBC_OK : NSBC_ERR;
}

static int cmd_snapshot_status(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 2) {
        c->io_printf(c->io_ud, "ERR usage: snapshot_status <job-id>\n");
        return NSBC_INVAL;
    }
    uint64_t id = strtoull(argv[1], NULL, 10);
    snapshot_result_info_t info;
    int running = 0;
    int rc = snapshot_job_get(id, &info, &running);
    if (rc != NSBC_OK) {
        c->io_printf(c->io_ud, "ERR job %" PRIu64 " not found\n", id);
        return NSBC_NOENT;
    }
    if (running) {
        c->io_printf(c->io_ud, "OK job=%" PRIu64 " running leg=%d\n",
                     id, info.leg);
    } else {
        c->io_printf(c->io_ud,
                     "OK job=%" PRIu64 " result=%s leg=%d %dx%d frames=%d "
                     "%" PRIu64 "ms %" PRIu64 " bytes path=%s\n",
                     id, snapshot_result_name(info.result), info.leg,
                     info.width, info.height, info.frames_captured,
                     info.elapsed_ms, info.bytes,
                     info.path[0] ? info.path : "-");
    }
    return NSBC_OK;
}

static int cmd_media_bug_selftest(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    char out[4096];
    int issues = media_bug_selftest(out, sizeof(out));
    c->io_printf(c->io_ud, "%s", out);
    log_audit("oam", "media-bug-selftest", "issues=%d", issues);
    return issues == 0 ? NSBC_OK : NSBC_ERR;
}

/* ==================================================================
 * codec_load <abs .so path> — 动态加载 codec 插件（L2，审计）
 * codec_plugins — 列出已加载插件（L1 只读）
 * ==================================================================*/

static int cmd_codec_load(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 2 || argv[1][0] == '\0') {
        c->io_printf(c->io_ud, "ERR usage: codec_load <abs-path.so>\n");
        return NSBC_INVAL;
    }

    char name[64];
    int rc = codec_plugin_load(argv[1], name, sizeof(name));
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK codec_load plugin=%s total=%d\n",
                     name, codec_plugin_count());
        log_audit("oam", "codec-load", "path=%s plugin=%s result=ok",
                  argv[1], name);
    } else if (rc == NSBC_EXISTS) {
        c->io_printf(c->io_ud, "ERR already loaded\n");
        log_audit("oam", "codec-load", "path=%s result=exists", argv[1]);
    } else if (rc == NSBC_NOMEM) {
        c->io_printf(c->io_ud, "ERR plugin slots full\n");
        log_audit("oam", "codec-load", "path=%s result=slots-full", argv[1]);
    } else if (rc == NSBC_INVAL) {
        c->io_printf(c->io_ud,
                     "ERR invalid plugin (path/abi/symbol)\n");
        log_audit("oam", "codec-load", "path=%s result=invalid", argv[1]);
    } else {
        c->io_printf(c->io_ud, "ERR load failed rc=%d\n", rc);
        log_audit("oam", "codec-load", "path=%s result=err rc=%d",
                  argv[1], rc);
    }
    return rc == NSBC_OK ? NSBC_OK : NSBC_ERR;
}

typedef struct {
    cmd_ctx_t *c;
    int        n;
} codec_plugin_list_ctx_t;

static int codec_plugin_list_cb(const nsbc_codec_plugin_t *p,
                                const char *path, void *ud)
{
    codec_plugin_list_ctx_t *l = (codec_plugin_list_ctx_t *)ud;
    l->c->io_printf(l->c->io_ud, "codec_plugin[%d] name=%s version=%s "
                    "codec=%s id=%u path=%s\n",
                    l->n++, p->name,
                    p->version != NULL ? p->version : "-",
                    p->ops->name, (unsigned)p->ops->id, path);
    return 0;
}

static int cmd_codec_plugins(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    int total = codec_plugin_count();
    c->io_printf(c->io_ud, "codec_plugins: total=%d\n", total);
    if (total > 0) {
        codec_plugin_list_ctx_t l = { c, 0 };
        (void)codec_plugin_foreach(codec_plugin_list_cb, &l);
    }
    return NSBC_OK;
}

static int cmd_codec_selftest(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    char out[4096];
    int fails = codec_conformance_selftest(out, sizeof(out));
    c->io_printf(c->io_ud, "%s", out);
    log_audit("oam", "codec-selftest", "failures=%d", fails);
    return fails == 0 ? NSBC_OK : NSBC_ERR;
}

/* ==================================================================
 * hep status|flush|reload — HEP3 推流 OAM（REQ-MEDIA-HEP-001）
 * ==================================================================*/

static int cmd_hep(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 2) { c->io_printf(c->io_ud, "ERR usage: hep status|flush|reload\n"); return NSBC_INVAL; }
    const char *action = argv[1];
    char out[2048];
    if (strcmp(action, "status") == 0) {
        hep_cmd_status(out, sizeof(out));
        c->io_printf(c->io_ud, "%s", out);
        return NSBC_OK;
    }
    if (strcmp(action, "flush") == 0) {
        hep_cmd_flush(out, sizeof(out));
        c->io_printf(c->io_ud, "%s", out);
        return NSBC_OK;
    }
    if (strcmp(action, "reload") == 0) {
        hep_cmd_reload(out, sizeof(out));
        c->io_printf(c->io_ud, "%s", out);
        return NSBC_OK;
    }
    c->io_printf(c->io_ud, "ERR unknown action (status|flush|reload)\n");
    return NSBC_INVAL;
}

/* ==================================================================
 * test_push_cdr — 往 data.sock 推一条模拟 CDR，验证 write-through 链路
 *   用法: test_push_cdr
 *   返回: OK pushed <call_id> → 走 uds_send_cdr → data.sock → Web → SQLite
 *         ERR uds_client not started → data.sock 没连上
 *         ERR uds_send_cdr rc=N → push 失败
 * ==================================================================*/
static int cmd_test_push_cdr(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;

    time_t now = time(NULL);
    char cid[64];
    snprintf(cid, sizeof(cid), "TEST-%ld", (long)now);

    cJSON *j = cJSON_CreateObject();
    cJSON_AddStringToObject(j, "call_id",     cid);
    cJSON_AddStringToObject(j, "tenant",      "test");
    cJSON_AddStringToObject(j, "from",        "1001");
    cJSON_AddStringToObject(j, "to",          "1002");
    cJSON_AddStringToObject(j, "trunk",       "SIP-TEST");
    cJSON_AddStringToObject(j, "rec_path",    "TEST");
    cJSON_AddStringToObject(j, "dir",         "outbound");
    cJSON_AddStringToObject(j, "phase",       "setup");
    cJSON_AddStringToObject(j, "disposition", "NORMAL_CLEARING");
    cJSON_AddNumberToObject(j, "start_ms",    (double)(now * 1000));
    cJSON_AddNumberToObject(j, "answer_ms",   (double)(now * 1000 + 1000));
    cJSON_AddNumberToObject(j, "end_ms",       (double)(now * 1000 + 5000));
    cJSON_AddNumberToObject(j, "billsec",      4);
    cJSON_AddNumberToObject(j, "duration_s",   5);
    cJSON_AddNumberToObject(j, "cause",        16);
    cJSON_AddBoolToObject(j,   "emergency",    0);

    char *s = cJSON_PrintUnformatted(j);
    if (!s) {
        c->io_printf(c->io_ud, "ERR json build failed\n");
        cJSON_Delete(j);
        return NSBC_ERR;
    }

    int rc = uds_send_cdr(s);
    cJSON_free(s);
    cJSON_Delete(j);

    if (rc != NSBC_OK) {
        c->io_printf(c->io_ud, "ERR uds_send_cdr rc=%d\n", rc);
        return rc;
    }
    uds_flush_now();
    c->io_printf(c->io_ud, "OK pushed %s → data.sock → Web → SQLite\n", cid);
    return NSBC_OK;
}

/* ==================================================================
 * uuid_displace <call-id>（REQ-CCMD-001 L2）
 *   FreeSWITCH 风格：让 B 腿 answer + A 腿 unhold，接管通话。
 *   实现：若 B 腿已 CONFIRMED 则直接 unhold A 腿；否则先 answer B 腿再 unhold。
 *   复用 b2b_answer_call + b2b_hold_call。
 * ==================================================================*/
static int cmd_uuid_displace(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        return NSBC_NOENT;
    }

    /* 1) B 腿尚未接通 → 先 answer（200 OK） */
    leg_state_t bs = b2b_leg_state(call, 1);
    if (bs != LEG_CONFIRMED) {
        int rc = b2b_answer_call(call, 1, NULL, 0);
        if (rc != NSBC_OK && rc != NSBC_NOENT) {
            c->io_printf(c->io_ud, "ERR answer B-leg failed rc=%d\n", rc);
            return rc;
        }
    }

    /* 2) A 腿 unhold（hold=0）——这就是 displace 的核心 */
    int rc = b2b_hold_call(call, 0, 0, NULL, 0);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK displaced %s\n", callid);
        log_audit("oam", "uuid-displace", "call-id=%s result=ok", callid);
    } else {
        c->io_printf(c->io_ud, "ERR displace failed rc=%d\n", rc);
        log_audit("oam", "uuid-displace", "call-id=%s result=err rc=%d", callid, rc);
    }
    return rc;
}

/* ==================================================================
 * uuid_park <call-id>（REQ-CCMD-001 L2）
 *   Park = A 腿 hold（媒体停、SIP dialog 保留）。
 *   直接复用 b2b_hold_call(call, leg=-1, hold=1, ...) 双腿 hold。
 * ==================================================================*/
static int cmd_uuid_park(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        return NSBC_NOENT;
    }
    int rc = b2b_hold_call(call, -1, 1 /*hold*/, NULL, 0);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK parked %s\n", callid);
        log_audit("oam", "uuid-park", "call-id=%s result=ok", callid);
    } else {
        c->io_printf(c->io_ud, "ERR park failed rc=%d\n", rc);
        log_audit("oam", "uuid-park", "call-id=%s result=err rc=%d", callid, rc);
    }
    return rc;
}

/* ==================================================================
 * uuid_unpark <call-id>（REQ-CCMD-001 L2）
 *   反向 park：双腿 unhold，恢复媒体。
 * ==================================================================*/
static int cmd_uuid_unpark(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        return NSBC_NOENT;
    }
    int rc = b2b_hold_call(call, -1, 0 /*unhold*/, NULL, 0);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK unparked %s\n", callid);
        log_audit("oam", "uuid-unpark", "call-id=%s result=ok", callid);
    } else {
        c->io_printf(c->io_ud, "ERR unpark failed rc=%d\n", rc);
        log_audit("oam", "uuid-unpark", "call-id=%s result=err rc=%d", callid, rc);
    }
    return rc;
}

/* ==================================================================
 * uuid_deflect <call-id> <dest>（REQ-CCMD-001 L2）
 *   盲转（blind transfer via REFER，FreeSWITCH 风格叫 deflect）。
 *   复用 b2b_transfer_call(call, -1, dest, CCF_XFER_BLIND, NULL)。
 * ==================================================================*/
static int cmd_uuid_deflect(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;
    if (argc < 3 || !argv[2] || argv[2][0] == '\0') {
        c->io_printf(c->io_ud, "ERR missing dest\n");
        return NSBC_INVAL;
    }
    const char *dest = argv[2];

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        log_audit("oam", "uuid-deflect", "call-id=%s dest=%s result=notfound",
                  callid, dest);
        return NSBC_NOENT;
    }

    int rc = b2b_transfer_call(call, -1, dest, 0 /*CCF_XFER_BLIND*/, NULL, NULL);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK deflected %s → %s\n", callid, dest);
        log_audit("oam", "uuid-deflect", "call-id=%s dest=%s result=ok", callid, dest);
    } else if (rc == NSBC_NOTSUP) {
        c->io_printf(c->io_ud, "ERR not-supported\n");
    } else {
        c->io_printf(c->io_ud, "ERR deflect failed rc=%d\n", rc);
        log_audit("oam", "uuid-deflect", "call-id=%s dest=%s result=err rc=%d",
                  callid, dest, rc);
    }
    return rc;
}

/* ==================================================================
 * uuid_wait_for_answer <call-id> [timeout_ms]（REQ-CCMD-001 L1 读+微阻塞）
 *   阻塞轮询 B 腿状态，等 LEG_CONFIRMED（200 OK 收到）或 LEG_TERMINATED（失败/挂断）。
 *   默认 30s 超时，每 20ms 轮询一次（调用 call_lock 持锁读 state）。
 *   注意：OAM 线程持 reactor 的 call->lock 不会阻塞 reactor 太久——轮询间隔短、
 *   锁持有极短（仅读 state 立即释放），对实时性影响可忽略。
 * ==================================================================*/
static int cmd_uuid_wait_for_answer(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    char *callid = NULL;
    if (!pick_callid(c, argv, argc, &callid)) return NSBC_INVAL;

    int timeout_ms = 30000;
    if (argc >= 3 && argv[2] && argv[2][0] != '\0') {
        int is_num = 1;
        for (const char *p = argv[2]; *p; ++p)
            if (*p < '0' || *p > '9') { is_num = 0; break; }
        if (!is_num) {
            c->io_printf(c->io_ud, "ERR timeout:not-an-integer\n");
            return NSBC_INVAL;
        }
        long tv = strtol(argv[2], NULL, 10);
        if (tv <= 0) {
            c->io_printf(c->io_ud, "ERR timeout:out-of-range (1..120000)\n");
            return NSBC_INVAL;
        }
        /* F#11：上限钳位到 120s，防止长等待占满慢命令 worker */
        if (tv > 120000) tv = 120000;
        timeout_ms = (int)tv;
    }

    b2b_core_t *b = b2b_from_ctx(ctx_from_ud(ud));
    if (!b) { c->io_printf(c->io_ud, "ERR b2b not available\n"); return NSBC_ERR; }

    B2B_CALL_GUARD(_cg, b, callid, strlen(callid));
    b2b_call_t *call = _cg.c;
    if (!call) {
        c->io_printf(c->io_ud, "ERR notfound\n");
        return NSBC_NOENT;
    }

    /* 轮询 B 腿 state（呼叫销毁/双腿终态提前退出，不死等满 timeout） */
    int waited = 0;
    int step_ms = 20;
    while (waited < timeout_ms) {
        leg_state_t bs, as;
        int dead;
        call_lock(call);
        bs = call->leg[1].state;
        as = call->leg[0].state;
        dead = __atomic_load_n(&call->dead, __ATOMIC_ACQUIRE);
        call_unlock(call);

        if (dead || as == LEG_TERMINATED) {
            c->io_printf(c->io_ud, "ERR call terminated before answer\n");
            log_audit("oam", "uuid-wait-for-answer",
                      "call-id=%s result=call_dead", callid);
            return NSBC_ERR;
        }
        if (bs == LEG_CONFIRMED) {
            c->io_printf(c->io_ud, "OK answered after %d ms\n", waited);
            log_audit("oam", "uuid-wait-for-answer",
                      "call-id=%s waited_ms=%d result=ok", callid, waited);
            return NSBC_OK;
        }
        if (bs == LEG_TERMINATED || bs == LEG_TERMINATING) {
            c->io_printf(c->io_ud, "ERR B-leg failed (state=TERMINATED) before answer\n");
            log_audit("oam", "uuid-wait-for-answer",
                      "call-id=%s result=terminated", callid);
            return NSBC_ERR;
        }
        usleep((useconds_t)step_ms * 1000);
        waited += step_ms;
    }
    c->io_printf(c->io_ud, "ERR timeout after %d ms\n", timeout_ms);
    log_audit("oam", "uuid-wait-for-answer",
              "call-id=%s timeout_ms=%d result=timeout", callid, timeout_ms);
    return NSBC_TIMEOUT;
}

/* ==================================================================
 * 命令注册函数（供 oam 模块 start 时调）
 *   reg   : cmd_registry 句柄（obs_control.c 里的 cmd_reg）
 *   ctx   : 全局 nsbc_ctx_t（每个 cmd_desc_t.ud 共享，命令内解引用拿 b2b/sip_tr/rec_mgr）
 * ==================================================================*/

/* ==================================================================
 * conference <url> <verb> [args]（REQ-MEET，L2 审计）
 *   url   = [conference:]<room>[@<profile>][:<pin>]
 *   verbs = list/show/count/get/set/kick/hup/mute/unmute/vmute/vunmute/
 *           deaf/undeaf/set_moderator/unset_moderator/lock/unlock/
 *           record/floor/dial/transfer/destroy
 * 输出由控制面统一渲染（与 REST 共用 conf_cmd_exec）；本函数只做权限、
 * 审计与 IO。dial 需要组合根注入回调（当前未接线，返回 NOTSUP）。
 * ==================================================================*/
static int cmd_conference(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    char out[8192];
    int rc;
    const char *url = (argc > 1) ? argv[1] : "-";
    const char *verb = (argc > 2) ? argv[2] : "-";
    (void)ud;

    if (!c || !c->io_printf)
        return NSBC_INVAL;
    rc = conf_cmd_exec(conf_global(), argc, argv, out, sizeof(out));
    if (out[0])
        c->io_printf(c->io_ud, "%s", out);
    log_audit("oam", "conference", "url=%s verb=%s result=%s rc=%d",
              url, verb, rc == NSBC_OK ? "ok" : "err", rc);
    return rc;
}

void call_commands_register(cmd_reg_t *reg, nsbc_ctx_t *ctx)
{
    if (!reg) return;
    /* ud 统一传 ctx，命令函数内部按需解引用拿 b2b/bridge 等 */
    cmd_desc_t descs[] = {
        /* ---- b2b 呼叫级 ---- */
        { "uuid_getvar",   "获取通道变量（L1，只读）",
          "b2b", CMD_L1_MONITOR, cmd_uuid_getvar, ctx },
        { "status",        "系统综合状态（L1，只读）",
          "b2b", CMD_L1_MONITOR, cmd_status, ctx },
        { "uuid_kill",     "强制挂断通话 [cause]（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_kill, ctx },
        { "uuid_cancel",   "CANCEL 早期 INVITE [leg=-1|0|1]（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_cancel, ctx },
        { "uuid_hold",     "hold/resume on|off（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_hold, ctx },
        { "uuid_mute",     "mute/resume on|off [leg=-1|0|1]（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_mute, ctx },
        { "uuid_vad_start","启动 VAD 监控 <call-id> [threshold]（L2，AI barge-in P0）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_vad_start, ctx },
        { "uuid_vad_stop", "停止 VAD 监控 <call-id>（L2，AI barge-in P0）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_vad_stop, ctx },
        { "uuid_transfer", "盲转 REFER 到 dest（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_transfer, ctx },
        { "uuid_displace", "B-leg answer + A-leg unhold 接管通话（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_displace, ctx },
        { "uuid_park",     "hold 双腿暂停媒体（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_park, ctx },
        { "uuid_unpark",   "unhold 双腿恢复媒体（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_unpark, ctx },
        { "uuid_deflect",  "盲转 REFER 到 dest（FreeSWITCH deflect 别名，L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_deflect, ctx },
        { "uuid_wait_for_answer", "阻塞等待 B-leg 200 OK [timeout_ms]（L1 读+微阻塞）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_wait_for_answer, ctx },
        { "uuid_bridge",   "桥接两呼叫（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_bridge, ctx },

        /* ---- REQ-AI-MEDIA-001 + REQ-AI-BARGEIN-001: AI pass-through + barge-in 命令组 ---- */
        { "ai-set-producer",     "切换 AI producer 模式 <call-id> <0|1>（自动启/停 VAD）（L2）",
          "ai", CMD_L2_ADMIN, cmd_ai_set_producer, ctx },
        { "ai-request-transfer", "请求 AI 转人工座席 <call-id> <dest>（L2）",
          "ai", CMD_L2_ADMIN, cmd_ai_request_transfer, ctx },
        { "ai-get-rx",          "拉 AI 接收用户语音（PCMU 8kHz base64） <call-id> [max-bytes]（L1 读）",
          "ai", CMD_L1_MONITOR, cmd_ai_get_rx, ctx },
        { "ai-send-tx",         "推 AI 回复音频（base64） <call-id> <0|1> <base64>（L2）",
          "ai", CMD_L2_ADMIN, cmd_ai_send_tx, ctx },
        { "ai-tx-ready",       "查 A 腿是否已 latch（收到对端 RTP），NAT 场景等待后再推开场白（L1 读）",
          "ai", CMD_L1_MONITOR, cmd_ai_tx_ready, ctx },
        { "ai-vad-state",       "REQ-AI-BARGEIN-001 查询 VAD A/B 腿状态（SPEECH/SILENCE + RMS） <call-id>（L1 读）",
          "ai", CMD_L1_MONITOR, cmd_ai_vad_state, ctx },

        { "uuid_broadcast","向通话注入音频（L2）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_broadcast, ctx },
        { "uuid_break",    "打断当前媒体流（L2）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_break, ctx },
        { "uuid_playback", "启动播放（支持 chain 管道符）<id> <wav|a.wav|b.wav> [side=-1] [loop=0]（L2）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_playback, ctx },
        { "uuid_playback_stop", "强制停止播放 <id>（L2，幂等）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_playback_stop, ctx },
        { "uuid_playback_status","查询播放状态 active/side/loop <id>（L1 只读）",
          "b2b", CMD_L1_MONITOR, cmd_uuid_playback_status, ctx },
        { "uuid_record",   "start|stop 录制（L2）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_record, ctx },
        { "uuid_answer",   "200 OK 应答（L2）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_answer, ctx },
        { "uuid_send_dtmf","发送 DTMF 序列（L2）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_send_dtmf, ctx },
        { "send_msg",      "对话内发送 MESSAGE 消息体（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_send_msg, ctx },
        { "uuid_setvar",   "设置通道变量（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_uuid_setvar, ctx },
        { "originate",     "发起外呼 call-url [&app]（L2，审计）",
          "b2b", CMD_L2_ADMIN, cmd_originate, ctx },

        /* ---- infra 基础设施 ---- */
        { "sofia",         "sofia [global] siptrace on|off / profile <name> rescan（L2，审计）",
          "infra", CMD_L2_ADMIN, cmd_sofia, ctx },
        { "console",       "console loglevel <0-7|name> / console siptrace on|off（L2，审计）",
          "infra", CMD_L2_ADMIN, cmd_console, ctx },

        /* ---- media_bug 媒体 bug ---- */
        { "uuid_media_bug","附加/媒体 bug start|stop|list（L2，审计）",
          "media_bug", CMD_L2_ADMIN, cmd_uuid_media_bug, ctx },
        { "media_bug",     "media_bug purge_all（L2，强制清理）",
          "media_bug", CMD_L2_ADMIN, cmd_media_bug_purge, ctx },

        /* ---- §3.4 snapshot 视频抓图 ---- */
        { "snapshot",      "视频抓图 <call-id> [leg=-1|0|1] [frames=1..3]（L2，审计）",
          "media_bug", CMD_L2_ADMIN, cmd_snapshot, ctx },
        { "snapshot_status","查询抓图作业 <job-id>（L1 只读）",
          "media_bug", CMD_L1_MONITOR, cmd_snapshot_status, ctx },
        { "codec_selftest","codec 编解码一致性自测（L1 只读）",
          "codec", CMD_L1_MONITOR, cmd_codec_selftest, ctx },
        { "codec_load",    "动态加载 codec 插件 <abs-path.so>（L2，审计）",
          "codec", CMD_L2_ADMIN, cmd_codec_load, ctx },
        { "codec_plugins", "列出已加载 codec 插件（L1 只读）",
          "codec", CMD_L1_MONITOR, cmd_codec_plugins, ctx },
        { "media_bug_selftest","media_bug 注册/快照一致性自检（L1 只读）",
          "media_bug", CMD_L1_MONITOR, cmd_media_bug_selftest, ctx },

        /* ---- hep HEP3 推流 ---- */
        { "hep",           "hep status|flush|reload（L1/L2 混合，审计）",
          "hep", CMD_L2_ADMIN, cmd_hep, ctx },

        /* ---- misc 测试 ---- */
        { "test_push_cdr", "往 data.sock 推一条模拟 CDR 验证 write-through",
          "misc", CMD_L2_ADMIN, cmd_test_push_cdr, ctx },

        /* ---- 会议室（REQ-MEET）---- */
        { "conference",    "会议室管理 <room[@profile][:pin]> <verb> [args]（L2，审计）",
          "conf", CMD_L2_ADMIN, cmd_conference, ctx },
    };
    for (size_t i = 0; i < sizeof(descs)/sizeof(descs[0]); ++i) {
        int rc = cmd_register(reg, &descs[i]);
        if (rc != NSBC_OK)
            llog(LOG_WARN, "oam", "cmd '%s' register rc=%d", descs[i].name, rc);
    }
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
