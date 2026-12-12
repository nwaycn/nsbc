/*
 * NSBC Media Bridge — OAM 诊断只读视图、活跃会话遍历与只读状态查询（从 media_bridge.c 拆出）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "bridge_internal.h"
#include "log.h"
#include <stdio.h>
#include <string.h>

#define ptr_shard mb__ptr_shard
#define entry_find mb__entry_find
#define sdp_fmtp_for_pt mb__sdp_fmtp_for_pt

int bridge_call_view(bridge_mgr_t *m, void *call, mb_view_t *v)
{
    if (!m || !call || !v)
        return NSBC_INVAL;
    memset(v, 0, sizeof(*v));
    br_shard_t *s = &m->sh[ptr_shard(call)];
    pthread_mutex_lock(&s->lock);
    cnode_t *e = entry_find(m, call);
    if (!e) {
        pthread_mutex_unlock(&s->lock);
        return NSBC_NOENT;
    }
    v->valid = 1;
    v->mode = e->mode;
    rtp_relay_t *r = e->relay;
    if (!r) {
        /* bypass：设备不过媒体，gate 恒 OPEN，SSRC/VQ 无值（禁估算） */
        v->gate_open[0] = v->gate_open[1] = 1;
        pthread_mutex_unlock(&s->lock);
        return NSBC_OK;
    }
    /* 持 shard 锁读：与 release 的 free(relay) 互斥；原子槽由媒体线程
     * 并发写，OAM 低频读不阻塞转发路径（relay_cb 不持本锁）。 */
    for (int i = 0; i < 2; ++i) {
        v->gate_open[i] =
            __atomic_load_n(&r->d_latched[i], __ATOMIC_ACQUIRE);
        uint32_t sin =
            __atomic_load_n(&r->d_in_ssrc[i], __ATOMIC_ACQUIRE);
        if (sin) {
            v->ssrc_in[i] = sin;
            v->have_ssrc_in[i] = 1;
        }
        uint32_t sout =
            __atomic_load_n(&r->d_out_ssrc[i], __ATOMIC_ACQUIRE);
        if (sout) {
            v->ssrc_out[i] = sout;
            v->have_ssrc_out[i] = 1;
        }
        if (__atomic_load_n(&r->d_have_rr[i], __ATOMIC_ACQUIRE)) {
            v->have_rr[i] = 1;
            v->rr_fraction[i] = (uint8_t)__atomic_load_n(
                &r->d_rr_frac[i], __ATOMIC_ACQUIRE);
            v->rr_lost[i] =
                __atomic_load_n(&r->d_rr_lost[i], __ATOMIC_ACQUIRE);
            v->rr_jitter[i] =
                __atomic_load_n(&r->d_rr_jitter[i], __ATOMIC_ACQUIRE);
        }
        /*  REQ-VQ-001：RTP seq-gap 本地丢包推断——按 SSRC 分槽累加
         * 之前单槽 d_rtp_expected/d_rtp_lost 被 audio+video 交替污染成假数据。 */
        {
            uint32_t te = 0, tl = 0;
            for (int si = 0; si < SEQ_SLOTS; ++si) {
                if (__atomic_load_n(&r->seq[i][si].primed, __ATOMIC_ACQUIRE)) {
                    te += __atomic_load_n(&r->seq[i][si].expected, __ATOMIC_ACQUIRE);
                    tl += __atomic_load_n(&r->seq[i][si].lost,     __ATOMIC_ACQUIRE);
                }
            }
            v->rtp_expected[i] = te;
            v->rtp_lost[i]     = tl;
        }
        /*  HA P3-3: SRTP material — 每侧独立。
         * relay->srtp[i] = 该侧 DTLS-SRTP 会话（WebRTC 侧可能有，SIP 侧通常 NULL 明文）。
         * get_material 只 memcpy struct 字段 — 桥层持 shard 锁 + material 只读安全。
         * ⚠️ ROC 同步暂未做（libsrtp opaque struct 内部，无公共 API） —
         * 下一阶段在 relay 层自己维护 send_roc/recv_roc 计数器。 */
        {
            nsbc_srtp_sess_t *sr = __atomic_load_n(&r->srtp[i], __ATOMIC_ACQUIRE);
            if (sr) {
                nsbc_srtp_material_t m_out = {0}, m_in = {0};
                nsbc_srtp_cipher_t cipher = 0;
                if (nsbc_srtp_session_get_material(sr, &m_out, &m_in, &cipher) == NSBC_OK) {
                    v->srtp_cipher[i] = (uint8_t)cipher;
                    v->srtp_keylen[i] = (uint8_t)m_out.keylen;
                    if (m_out.keylen > 0)
                        memcpy(v->srtp_out[i], m_out.key, SRTP_KEY_MAX);
                    if (m_in.keylen > 0)
                        memcpy(v->srtp_in[i], m_in.key, SRTP_KEY_MAX);
                }
            }
        }
        /* REQ-MEDIA-SEC-003⑤ P0：CNAME 绑定 + 安全计数。
         * d_have_cname 序列计数器：0=未写，≥1=写完且值为 len+1。
         * char 数组非原子，OAM 低频读 double-check 防 torn read（媒体线程
         * 写：先清 0→memcpy→store len+1；读者：load→memcpy→reload 若一致则
         * 安全，否则最多重试 4 次放弃）。 */
        for (int retry = 0; retry < 4; ++retry) {
            int seq = __atomic_load_n(&r->d_have_cname[i],
                                      __ATOMIC_ACQUIRE);
            if (seq <= 0)
                break;
            size_t len = (size_t)(seq - 1);
            if (len >= sizeof(v->cname[i]))
                len = sizeof(v->cname[i]) - 1;
            memcpy(v->cname[i], r->d_cname[i], len);
            v->cname[i][len] = '\0';
            if (__atomic_load_n(&r->d_have_cname[i],
                                __ATOMIC_ACQUIRE) == seq) {
                v->have_cname[i] = 1;
                break;
            }
        }
        v->ssrc_inject_drops[i] = ssrc_policy_inject_drops(&r->pol[i]);
        v->ssrc_collision_drops[i] =
            ssrc_policy_collision_drops(&r->pol[i]);
    }
    pthread_mutex_unlock(&s->lock);
    return NSBC_OK;
}

/*  取媒体层最终定型的音频 codec 名称（side 0=A / 1=B）。
 *  信令层的 leg[1].answer 在入呼场景存的是"SBC 回给 A 的 answer"，
 *  直接解析会把 B 腿（WebRTC）显示成 A 的 codec；真实协商结果
 *  （含转码后两端各自的 codec）只有 bridge_confirm 的 neg_* 知道。 */
int bridge_negotiated_codec_name(bridge_mgr_t *m, void *call_key, int side,
                                 char *name, size_t cap)
{
    if (!m || !call_key || !name || cap == 0 || side < 0 || side > 1)
        return 0;
    name[0] = '\0';
    br_shard_t *s = &m->sh[ptr_shard(call_key)];
    pthread_mutex_lock(&s->lock);
    cnode_t *e = entry_find(m, call_key);
    int ok = 0;
    if (e && e->neg_valid) {
        const codec_ops_t *ops =
            codec_registry_find(side ? e->neg_b_cid : e->neg_a_cid);
        /*  ops->name 是内嵌数组，恒非 NULL；只有 sdp_name 是可选指针。 */
        if (ops && ops->name[0]) {
            snprintf(name, cap, "%s",
                     ops->sdp_name ? ops->sdp_name : ops->name);
            ok = 1;
        }
    }
    pthread_mutex_unlock(&s->lock);
    return ok;
}

/*  183 早期媒体透传前置条件：两腿音频 codec 是否一致。
 *  一致（无需转码）才能把落地的早期媒体 payload 直接转给另一腿；
 *  需要转码时转码器要到 bridge_confirm（200/ACK）才建立，此时转发会把
 *  B 编码的 payload 按 A 的 PT 送出 → 主叫听到噪声，故调用方应降级本地 183。
 *  返回 1=需要转码，0=无需转码，<0=尚未定型（无从判断）。 */
int bridge_answer_needs_transcode(bridge_mgr_t *m, void *call_key)
{
    if (!m || !call_key)
        return -1;
    br_shard_t *s = &m->sh[ptr_shard(call_key)];
    pthread_mutex_lock(&s->lock);
    cnode_t *e = entry_find(m, call_key);
    int need = -1;
    /* 计划层口径：同 cid 即视为可中继（与 bridge_confirm 一致）。 */
    if (e && e->neg_valid)
        need = (e->neg_a_cid != e->neg_b_cid) ? 1 : 0;
    pthread_mutex_unlock(&s->lock);
    return need;
}

/* ---- OAM 活跃会话遍历 ---- */

int bridge_foreach_call(bridge_mgr_t *m, bridge_iter_cb cb, void *ud)
{
    int si, rc = NSBC_OK;
    if (!m || !cb) return NSBC_INVAL;
    for (si = 0; si < BR_SHARDS && rc == NSBC_OK; ++si) {
        pthread_mutex_lock(&m->sh[si].lock);
        cnode_t *e = m->sh[si].head;
        while (e && rc == NSBC_OK) {
            rtp_relay_t *r = e->relay;
            uint16_t a_rtp = 0, b_rtp = 0;
            uint64_t pkts = 0, drops = 0;
            if (r) {
                /* relay->rtp_port[0]=朝A(fd_rtp[0])、[1]=朝B(fd_rtp[1])——
                 * 与 relay_start 的 ports->a_rtp=r0/b_rtp=r1 同口径 */
                a_rtp = r->rtp_port[0];
                b_rtp = r->rtp_port[1];
                pkts  = __atomic_load_n(&r->pkts,  __ATOMIC_RELAXED);
                drops = __atomic_load_n(&r->drops, __ATOMIC_RELAXED);
            }
            rc = cb(e->call, e->mode, a_rtp, b_rtp, pkts, drops, ud);
            e = e->next;
        }
        pthread_mutex_unlock(&m->sh[si].lock);
    }
    return rc;
}

int bridge_active_count(bridge_mgr_t *m)
{
    int si, n = 0;
    if (!m) return 0;
    for (si = 0; si < BR_SHARDS; ++si) {
        pthread_mutex_lock(&m->sh[si].lock);
        cnode_t *e = m->sh[si].head;
        while (e) { ++n; e = e->next; }
        pthread_mutex_unlock(&m->sh[si].lock);
    }
    return n;
}

/* ---------- Phase 3 Playback Engine 桥接 ---------- */

int bridge_lookup_relay(bridge_mgr_t *m, void *call_key,
                        rtp_relay_t **out_relay, nsbc_sa_t out_peer[2])
{
    if (!m || !call_key || !out_relay || !out_peer)
        return NSBC_INVAL;
    *out_relay = NULL;
    memset(out_peer, 0, 2 * sizeof(nsbc_sa_t));

    br_shard_t *s = &m->sh[ptr_shard(call_key)];
    pthread_mutex_lock(&s->lock);
    cnode_t *e = s->head;
    while (e && e->call != call_key)
        e = e->next;
    if (!e || !e->relay) {
        pthread_mutex_unlock(&s->lock);
        return NSBC_NOENT;
    }
    *out_relay = e->relay;
    /* 输出 peer：优先已 latch 的真实对端地址（入向学习到的），
     * 未 latch 则用 SDP offer 时记录的静态 peer。 */
    out_peer[0] = e->relay->latched[0] ? e->relay->latch[0] : e->relay->peer[0];
    out_peer[1] = e->relay->latched[1] ? e->relay->latch[1] : e->relay->peer[1];
    pthread_mutex_unlock(&s->lock);
    return NSBC_OK;
}

/* ---------- §3.4 snapshot：视频状态查询 / 关键帧请求 ---------- */

int media_bridge_call_has_video(bridge_mgr_t *m, void *call_key, int leg)
{
    if (!m || !call_key || leg < 0 || leg > 1) return 0;
    br_shard_t *s = &m->sh[ptr_shard(call_key)];
    pthread_mutex_lock(&s->lock);
    cnode_t *e = entry_find(m, call_key);
    int has = (e != NULL && e->video_pt_allowed_count[leg] > 0) ? 1 : 0;
    pthread_mutex_unlock(&s->lock);
    return has;
}

/* 向该腿对端请求关键帧（RTCP PLI）。与转码/录制路径共享 500ms 限频。
 * 返回 NSBC_AGAIN 表示尚未学习到视频 SSRC（对端还没发过视频包），调用方稍后重试。 */
int media_bridge_request_keyframe(bridge_mgr_t *m, void *call_key, int leg)
{
    if (!m || !call_key || leg < 0 || leg > 1) return NSBC_INVAL;

    br_shard_t *s = &m->sh[ptr_shard(call_key)];
    pthread_mutex_lock(&s->lock);
    cnode_t *e = entry_find(m, call_key);
    if (e == NULL || e->relay == NULL) {
        pthread_mutex_unlock(&s->lock);
        return NSBC_NOENT;
    }
    uint32_t ssrc = __atomic_load_n(&e->relay->vid_ssrc[leg], __ATOMIC_RELAXED);
    if (ssrc == 0) {
        pthread_mutex_unlock(&s->lock);
        return NSBC_AGAIN;
    }
    /* 只置标志，真正的 RTCP PLI 由媒体线程在下一包视频时发送：
     * relay_video_request_pli 会走 SRTP protect + sendto，必须与媒体线程
     * 同线程，否则共享 SRTP 会话状态会被并发破坏。 */
    __atomic_store_n(&e->relay->pli_req[leg], 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s->lock);
    return NSBC_OK;
}

/* 该腿视频 fmtp：snapshot 用它取 sprop-parameter-sets 补齐 SPS/PPS。
 * leg 0 = A 的 offer；leg 1 = B 的 answer（re-INVITE 前可能尚未保存）。 */
int media_bridge_call_video_fmtp(bridge_mgr_t *m, void *call_key, int leg,
                                 char *out, size_t cap)
{
    if (!m || !call_key || !out || cap == 0 || leg < 0 || leg > 1)
        return 0;
    out[0] = '\0';

    br_shard_t *s = &m->sh[ptr_shard(call_key)];
    pthread_mutex_lock(&s->lock);
    cnode_t *e = entry_find(m, call_key);
    int ok = 0;
    if (e != NULL) {
        const char *sdp = (leg == 0) ? e->a_offer_sdp : e->b_answer_sdp;
        size_t len = (leg == 0) ? e->a_offer_len : e->b_answer_len;
        for (int i = 0; i < e->video_pt_allowed_count[leg] && !ok; ++i)
            ok = sdp_fmtp_for_pt(sdp, len, e->video_pt_allowed[leg][i], out, cap);
    }
    pthread_mutex_unlock(&s->lock);
    return ok;
}

int rtp_relay_fd(const rtp_relay_t *r, int side){
    if (!r || side < 0 || side > 1) return -1;
    return r->fd_rtp[side];
}

uint16_t rtp_relay_port(const rtp_relay_t *r, int side)
{
    if (!r || side < 0 || side > 1) return 0;
    return r->rtp_port[side];
}

uint16_t rtp_relay_video_port(const rtp_relay_t *r, int side)
{
    if (!r || side < 0 || side > 1) return 0;
    return r->vrtp_port[side];
}

const char *bridge_local_ip(const bridge_mgr_t *m)
{
    return (m && m->cfg.local_ip) ? m->cfg.local_ip : NULL;
}

int rtp_relay_latched(const rtp_relay_t *r, int side)
{
    if (!r || side < 0 || side > 1) return 0;
    return r->latched[side];
}

nsbc_sa_t rtp_relay_latch_addr(const rtp_relay_t *r, int side)
{
    nsbc_sa_t empty; memset(&empty, 0, sizeof(empty));
    if (!r || side < 0 || side > 1 || !r->latched[side]) return empty;
    return r->latch[side];
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
