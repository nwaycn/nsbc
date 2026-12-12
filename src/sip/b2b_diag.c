/*
 * NSBC B2BUA — 在线诊断快照、呼叫列表与在途 VQ 刷新（从 b2bua.c 拆出）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "b2b_internal.h"
#include "app_ctx.h"
#include "media_bridge.h"
#include "realtime.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* 在线诊断快照（REQ-OAM-007 / REQ-OBS-010，OAM 低频路径）              */
/* ------------------------------------------------------------------ */

/* 媒体层无此呼叫记录（未确认/已释放/无回调）：五字段整行 UNAVAILABLE。
 * bypass Leg 有 mode/gate 真值但 SSRC/VQ 逐字段 UNAVAILABLE（设备不过媒体，
 * REQ-OBS-010 严禁估算）。 */
#define DUMP_UNAVAIL \
    "mode=UNAVAILABLE gate=UNAVAILABLE ssrc_in=UNAVAILABLE " \
    "ssrc_out=UNAVAILABLE vq=UNAVAILABLE"

static const char *leg_state_name(leg_state_t s)
{
    switch (s) {
    case LEG_IDLE:        return "IDLE";
    case LEG_CALLING:     return "CALLING";
    case LEG_EARLY:       return "EARLY";
    case LEG_CONFIRMED:   return "CONFIRMED";
    case LEG_TERMINATING: return "TERMINATING";
    case LEG_TERMINATED:  return "TERMINATED";
    }
    return "?";
}

static const char *proto_name(sip_tr_proto_t p)
{
    switch (p) {
    case SIP_TR_UDP: return "udp";
    case SIP_TR_TCP: return "tcp";
    case SIP_TR_TLS: return "tls";
    case SIP_TR_WS:  return "ws";
    case SIP_TR_WSS: return "wss";
    }
    return "?";
}

/* 网络来的 Call-ID/tag 可能含空格/控制字符：只回显可见 ASCII，否则 '?'，
 * 杜绝响应帧注入；空值回显 '-'。 */
static const char *safe_tok(const char *s)
{
    if (!s[0])
        return "-";
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x21 || *p > 0x7e)
            return "?";
    }
    return s;
}

/* 有界格式化拼接：空间不足置 pos=cap 并返回 NSBC_NOSPC（同时导出供 b2b_status 复用）。 */
int b2b__buf_put(char *out, size_t cap, size_t *pos, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (*pos >= cap)
        return NSBC_NOSPC;
    va_start(ap, fmt);
    n = vsnprintf(out + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n < 0)
        return NSBC_ERR;
    if ((size_t)n >= cap - *pos) {
        *pos = cap;
        return NSBC_NOSPC;
    }
    *pos += (size_t)n;
    return NSBC_OK;
}
#define buf_put b2b__buf_put

/* 有界原始字节拼接（长度分帧的 SDP 段用）。 */
static int buf_raw(char *out, size_t cap, size_t *pos, const char *p, size_t n)
{
    if (n > cap - *pos)
        return NSBC_NOSPC;
    memcpy(out + *pos, p, n);
    *pos += n;
    return NSBC_OK;
}

/* 单 Leg 快照（持 call 锁时填充；含 SDP 故较大，OAM 栈可接受）。 */
typedef struct {
    int have;
    leg_state_t state;
    sip_tr_proto_t proto;
    int reliable;
    long cseq;
    int nroutes;
    char callid[DLG_CALLID_MAX];
    char loc_tag[DLG_TAG_MAX];
    char rem_tag[DLG_TAG_MAX];
    char offer[B2B_SDP_MAX];
    size_t offer_len;
    char answer[B2B_SDP_MAX];
    size_t answer_len;
    b2b_media_view_t mv; /* W5：持 call 锁经 media_view 回调拍照 */
} leg_snap_t;

static void snap_leg(const b2b_leg_t *l, leg_snap_t *s)
{
    memset(s, 0, sizeof(*s));
    s->have = l->callid[0] != '\0';
    s->state = l->state;
    s->proto = l->proto;
    s->reliable = l->reliable;
    s->cseq = l->cseq;
    s->nroutes = l->nroutes;
    snprintf(s->callid, sizeof(s->callid), "%s", l->callid);
    snprintf(s->loc_tag, sizeof(s->loc_tag), "%s", l->loc_tag);
    snprintf(s->rem_tag, sizeof(s->rem_tag), "%s", l->rem_tag);
    if (l->offer_len) {
        s->offer_len = l->offer_len < sizeof(s->offer)
                           ? l->offer_len : sizeof(s->offer);
        memcpy(s->offer, l->offer, s->offer_len);
    }
    if (l->answer_len) {
        s->answer_len = l->answer_len < sizeof(s->answer)
                            ? l->answer_len : sizeof(s->answer);
        memcpy(s->answer, l->answer, s->answer_len);
    }
}

static const char *media_mode_name(b2b_media_mode_t m)
{
    switch (m) {
    case B2B_M_BYPASS:    return "BYPASS";
    case B2B_M_RELAY:     return "RELAY";
    case B2B_M_TRANSCODE: return "TRANSCODE";
    }
    return "?";
}

/* 媒体行渲染（帧格式不变：leg N media mode=.. gate=.. ssrc_in=..
 * ssrc_out=.. vq=..；vq 单 token，斜杠分隔 fl/lost/jit）。 */
static int render_media(char *out, size_t outsz, size_t *pos, int leg,
                        const b2b_media_view_t *mv)
{
    if (!mv->valid)
        return buf_put(out, outsz, pos, "leg %d media %s\n", leg,
                       DUMP_UNAVAIL);
    char sin[16], sout[16], cname[64], vq[40];
    if (mv->have_ssrc_in)
        snprintf(sin, sizeof(sin), "%08x", mv->ssrc_in);
    else
        snprintf(sin, sizeof(sin), "UNAVAILABLE");
    if (mv->have_ssrc_out)
        snprintf(sout, sizeof(sout), "%08x", mv->ssrc_out);
    else
        snprintf(sout, sizeof(sout), "UNAVAILABLE");
    /* REQ-MEDIA-SEC-003⑤ P0：CNAME（SDES）↔入向 SSRC 绑定 */
    if (mv->have_cname && mv->cname[0])
        snprintf(cname, sizeof(cname), "%s", mv->cname);
    else
        snprintf(cname, sizeof(cname), "UNAVAILABLE");
    if (mv->have_vq)
        snprintf(vq, sizeof(vq), "fl=%u/lost=%u/jit=%u",
                 (unsigned)mv->vq_fraction, (unsigned)mv->vq_lost,
                 (unsigned)mv->vq_jitter);
    else
        snprintf(vq, sizeof(vq), "UNAVAILABLE");
    /* 前 5 个 key 保持 DUMP_UNAVAIL 的 mode/gate/ssrc_in/ssrc_out/vq 序，
     * Web 现有解析零改兼容；cname/unauthorized/collision 为 P0 增量。
     * unauthorized ≈ ssrc_unauthorized（白名单外陌生 SSRC 注入丢弃数，
     * 取 ssrc_policy.inject_drops 近似）；collision 为 end 侧 SSRC 与对端
     * 撞号后自恢复次数。 */
    return buf_put(
        out, outsz, pos,
        "leg %d media mode=%s gate=%s ssrc_in=%s cname=%s ssrc_out=%s "
        "vq=%s unauthorized=%llu collision=%llu\n",
        leg, media_mode_name(mv->mode), mv->gate_open ? "OPEN" : "LOCKED",
        sin, cname, sout, vq,
        (unsigned long long)mv->ssrc_inject_drops,
        (unsigned long long)mv->ssrc_collision_drops);
}

/* REQ-OAM-007：在途呼叫 VQ 实时刷新。
 * signaling.c 的 sig_on_end_cb 只在呼叫结束时算一次 VQ，在途时
 * c->rtp_loss_pct/jitter/mos 恒为 0，show channels 因此永远看不到
 * 丢包/MOS。这里按与 on_end 完全相同的公式从 bridge 视图重算并写回，
 * 无 relay（bypass / 未桥接）或尚未产生 RTP 统计时保持未采集。 */
static void call_refresh_vq(b2b_call_t *c, bridge_mgr_t *bm)
{
    if (!c || !bm)
        return;
    uint64_t now = nsbc_now_ms();
    if (c->vq_refresh_ms && now - c->vq_refresh_ms < 1000)
        return;
    c->vq_refresh_ms = now;

    mb_view_t mv;
    memset(&mv, 0, sizeof(mv));
    if (bridge_call_view(bm, c, &mv) != NSBC_OK || !mv.valid || !mv.gate_open[0])
        return;

    /* P1-17：丢包统计统一为单一来源，禁止 RTCP RR 与 RTP 序列缺口叠加。
     * 优先 RTP seq-gap（rtp_expected/rtp_lost）；仅当两侧 rtp_expected
     * 均为 0 时才回退 RR。RR 回退不再用区间 fraction 反推累计 expected
     *（旧实现 rr_lost*256/fraction 会把区间比当累计比，与 seq-gap 叠加
     * 后 loss_q 可 >1000），而是直接用 RR 区间丢包率，单源且天然有界。
     * ★ 交叉引用：signaling.c sig_on_end_cb 使用逐行一致的同一逻辑。 */
    uint32_t exp = mv.rtp_expected[0] + mv.rtp_expected[1];
    uint32_t lost = mv.rtp_lost[0] + mv.rtp_lost[1];
    uint32_t jitter_ticks = 0;
    int have_rr = 0;
    for (int i = 0; i < 2; i++) {
        if (mv.have_rr[i]) {
            jitter_ticks += mv.rr_jitter[i];
            have_rr = 1;
        }
    }
    int32_t loss_q = -1;
    if (exp > 0) {
        loss_q = (int32_t)((uint64_t)lost * 1000u / exp); /* 千分比 */
    } else if (have_rr) {
        uint32_t fe = mv.rr_fraction[0];
        if (mv.rr_fraction[1] > fe)
            fe = mv.rr_fraction[1];
        if (fe > 0)
            loss_q = (int32_t)((uint64_t)fe * 1000u / 256u);
    }
    if (loss_q < 0)
        return; /* 无 RTP/RR 数据：保持未采集 */
    if (loss_q > 1000)
        loss_q = 1000; /* 钳制 0..1000（fraction 最大 255 → 996） */
    /* 与 signaling.c sig_on_end_cb 保持同一套 ITU-T G.113/G.107 E-model
     * （G.711：Ie=0, Bpl=25.1）：
     *   Ie_eff = 95 * Ppl / (Ppl + 25.1)，R = 93.2 - Ie_eff，
     *   MOS = 1 + 0.035R + 7R(R-60)(100-R)×1e-6（R 为百分制）。
     * 0% 丢包 → R=93.2 → MOS≈4.41。 */
    float ppl    = (float)loss_q / 10.0f;
    float ie_eff = 95.0f * ppl / (ppl + 25.1f);
    float r_val  = 93.2f - ie_eff;
    if (r_val < 0.0f)   r_val = 0.0f;
    if (r_val > 100.0f) r_val = 100.0f;
    float mos_val = 1.0f + 0.035f * r_val
        + 7.0f * r_val * (r_val - 60.0f) * (100.0f - r_val) * 1e-6f;
    if (mos_val < 1.0f) mos_val = 1.0f;
    if (mos_val > 4.5f) mos_val = 4.5f;
    c->mos_x1000 = (int32_t)(mos_val * 1000.0f + 0.5f);
    c->rtp_loss_pct = (loss_q >= 0 && loss_q <= 1000)
        ? (uint8_t)((loss_q + 5) / 10) : 0;
    if (have_rr && jitter_ticks > 0) {
        uint32_t n = mv.have_rr[0] + mv.have_rr[1];
        if (n > 0)
            c->rtp_jitter_ms = (uint16_t)(jitter_ticks / n * 125 / 1000);
    }
}

int b2b_list_calls(b2b_core_t *co, char *out, size_t outsz)
{
    if (!co || !out || outsz == 0)
        return NSBC_INVAL;
    size_t pos = 0;
    unsigned shown = 0;
    int truncated = 0;
    /* 单调代数去重：一个呼叫经 A/B 两条 link 出现在两个分片。
     * 锁序恒为 shard→call（tbl_link/unlink 从不反向持锁）。 */
    uint32_t gen = (uint32_t)__sync_add_and_fetch(&co->dump_gen, 1);
    /* 单行上限：2×DLG_CALLID_MAX(80) + caller/callee(96) + start/ans/dur(60)
     * + codec 成对(64) + from_ip(45) + 两腿 RTP peer(2×64) + VQ
     * loss/jitter/mos + 键名/状态名/空白 ≈ 860；预留 1024，保证任何截断点
     * 之后尾行（≤32B）必能完整落帧。 */
    const size_t row_reserve = 1024;
    /* 在途 VQ 数据源：媒体桥。取不到（未启用媒体/BYPASS）时保持未采集。 */
    nsbc_ctx_t *vq_ctx = nsbc_get_ctx();
    bridge_mgr_t *vq_bm = vq_ctx ? (bridge_mgr_t *)vq_ctx->bridge : NULL;
    for (int si = 0; si < B2B_CALL_SHARDS; ++si) {
        call_shard_t *sh = &co->sh[si];
        pthread_mutex_lock(&sh->lock);
        for (call_link_t *p = sh->head; p; p = p->next) {
            b2b_call_t *c = p->call;
            call_lock(c);
            if (c->dead || c->dump_mark == gen) {
                call_unlock(c);
                continue;
            }
            if (outsz - pos < row_reserve) {
                /* 不足一整行+尾行：停在此处，尾行仍完整，帧可解析 */
                call_unlock(c);
                truncated = 1;
                break;
            }
            c->dump_mark = gen;
            /* 在途实时 VQ（节流 1s/呼叫）——on_end 才会算一次，这里补上
             * 呼叫进行中的丢包/抖动/MOS，否则列表恒为未采集。 */
            call_refresh_vq(c, vq_bm);
            const char *a_id = safe_tok(c->leg[0].callid);
            const char *b_id = safe_tok(c->leg[1].callid);
            const char *codec_a = c->codec_a[0] ? c->codec_a : "-";
            const char *codec_b = c->codec_b[0] ? c->codec_b : "-";
            /* uptime → wall 转换（同 emit CDR） */
            uint64_t now_mon = nsbc_now_ms();
            uint64_t now_wall = nsbc_wall_ms();
            uint64_t sm = c->start_ms ? c->start_ms : now_mon;
            uint64_t start_wall = now_wall - (now_mon - sm);
            uint64_t ans_wall = 0;
            if (c->answer_ms)
                ans_wall = now_wall - (now_mon - c->answer_ms);
            uint64_t dur_ms = start_wall ? (now_wall - start_wall) : 0;
            int rc = buf_put(
                out, outsz, &pos,
                "call a_callid=%s a_state=%s b_callid=%s b_state=%s "
                "caller=%s callee=%s "
                "start_ms=%llu answer_ms=%llu duration_ms=%llu "
                "codec_a=%s codec_b=%s "
                "from_ip=%s a_peer_ip=%s b_peer_ip=%s "
                "rtp_loss_pct=%d rtp_jitter_ms=%d mos_x1000=%d\n",
                c->leg[0].callid[0] ? a_id : "-",
                leg_state_name(c->leg[0].state),
                c->leg[1].callid[0] ? b_id : "-",
                leg_state_name(c->leg[1].state),
                c->orig_number[0] ? c->orig_number : "-",
                c->dst_number[0]  ? c->dst_number  : "-",
                (unsigned long long)start_wall,
                (unsigned long long)ans_wall,
                (unsigned long long)dur_ms,
                codec_a, codec_b,
                c->from_ip[0] ? c->from_ip : "-",
                c->peer_a[0]  ? c->peer_a  : "-",
                c->peer_b[0]  ? c->peer_b  : "-",
                /* mos_x1000<=0 = 未采集（memset 初值 0，on_end 无数据为 -1）：
                 * 此时 loss/jitter 同样无效，统一输出 -1 让 Web 显示 "-"，
                 * 避免把"未采集"的 0 误显示成"零丢包 / 0ms 抖动"。 */
                (c->mos_x1000 > 0) ? (int)c->rtp_loss_pct  : -1,
                (c->mos_x1000 > 0) ? (int)c->rtp_jitter_ms : -1,
                (c->mos_x1000 > 0) ? (int)c->mos_x1000     : -1);
            call_unlock(c);
            if (rc == NSBC_NOSPC) {
                truncated = 1;
                break;
            }
            ++shown;
        }
        pthread_mutex_unlock(&sh->lock);
        if (truncated)
            break;
    }
    /* 汇总在尾行（行数先渲染后才知道，避免两遍持锁）；缓冲不足时
     * truncated=1，channels 为实际写出的呼叫行数。 */
    if (buf_put(out, outsz, &pos, "channels=%u truncated=%d\n",
                shown, truncated) != NSBC_OK)
        return NSBC_NOSPC;
    return NSBC_OK;
}

int b2b_dump_call(b2b_core_t *co, const char *callid, size_t len,
                  char *out, size_t outsz)
{
    if (!co || !callid || len == 0 || len >= DLG_CALLID_MAX || !out ||
        outsz == 0)
        return NSBC_INVAL;
    /* P0-3：查找方持引用，快照完成后再释放，防止并发 call_destroy */
    b2b_call_t *c = b2b__tbl_find_ref(co, callid, len, NULL);
    if (!c)
        return NSBC_NOENT;

    leg_snap_t s[2];
    call_lock(c);
    if (c->dead) {
        call_unlock(c);
        b2b__call_put(c);
        return NSBC_NOENT;
    }
    snap_leg(&c->leg[0], &s[0]);
    snap_leg(&c->leg[1], &s[1]);
    /* 媒体视图必须在 call 锁内拍：回调经 call_key 查媒体表，呼叫存活
     * 保证 relay 记录有效；NOENT/无回调 → mv.valid=0 整行 UNAVAILABLE。
     * Phase 0：media_view 从 cfg 单槽改为全局多槽链 g_mv_hooks。 */
    if (b2b__media_view_hook_count() > 0) {
        for (int i = 0; i < 2; ++i) {
            if (!s[i].have) continue;
            if (!b2b__run_media_view_hooks(c, i, &s[i].mv))
                memset(&s[i].mv, 0, sizeof(s[i].mv));
        }
    }
    call_unlock(c);
    b2b__call_put(c);   /* P0-3：快照完成，后续只用 leg_snap_t s[]，不再访问 c */

    size_t pos = 0;
    int rc = buf_put(
        out, outsz, &pos, "call a_callid=%s a_state=%s b_callid=%s b_state=%s\n",
        s[0].have ? safe_tok(s[0].callid) : "-",
        s[0].have ? leg_state_name(s[0].state) : "-",
        s[1].have ? safe_tok(s[1].callid) : "-",
        s[1].have ? leg_state_name(s[1].state) : "-");
    if (rc != NSBC_OK)
        return rc == NSBC_NOSPC ? NSBC_NOSPC : NSBC_ERR;

    for (int i = 0; i < 2; ++i) {
        if (!s[i].have)
            continue;
        rc = buf_put(out, outsz, &pos,
                     "leg %d state=%s proto=%s reliable=%d cseq=%ld routes=%d\n",
                     i, leg_state_name(s[i].state), proto_name(s[i].proto),
                     s[i].reliable, s[i].cseq, s[i].nroutes);
        if (rc != NSBC_OK)
            return NSBC_NOSPC;
        rc = buf_put(out, outsz, &pos, "leg %d tags local=%s remote=%s\n", i,
                     safe_tok(s[i].loc_tag), safe_tok(s[i].rem_tag));
        if (rc != NSBC_OK)
            return NSBC_NOSPC;
        /* REQ-MEDIA-SEC-003⑤/REQ-OBS-010：mode/gate/SSRC 映射/VQ 真值；
         * 无媒体记录或 bypass Leg 的缺失字段逐值 UNAVAILABLE（禁估算）。 */
        rc = render_media(out, outsz, &pos, i, &s[i].mv);
        if (rc != NSBC_OK)
            return NSBC_NOSPC;
        if (s[i].offer_len) {
            rc = buf_put(out, outsz, &pos, "leg %d sdp_offer %zu\n", i,
                         s[i].offer_len);
            if (rc != NSBC_OK)
                return NSBC_NOSPC;
            if (buf_raw(out, outsz, &pos, s[i].offer, s[i].offer_len) !=
                    NSBC_OK ||
                buf_put(out, outsz, &pos, "\n") != NSBC_OK)
                return NSBC_NOSPC;
        }
        if (s[i].answer_len) {
            rc = buf_put(out, outsz, &pos, "leg %d sdp_answer %zu\n", i,
                         s[i].answer_len);
            if (rc != NSBC_OK)
                return NSBC_NOSPC;
            if (buf_raw(out, outsz, &pos, s[i].answer, s[i].answer_len) !=
                    NSBC_OK ||
                buf_put(out, outsz, &pos, "\n") != NSBC_OK)
                return NSBC_NOSPC;
        }
    }
    return NSBC_OK;
}
