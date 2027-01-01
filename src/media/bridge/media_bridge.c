/*
 * NSBC media bridge — RTP relay, DTLS-SRTP, SDP rewrite, transcoding orchestration.
 * Copyright 2024-2026 李浩 (Li Hao), 上海宁卫信息技术有限公司
 * Contact: 1354608370@qq.com
 *
 * Licensed under the Apache License, Version 2.0. See LICENSE in project root.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "media_bridge.h"
#include "conf_engine.h"  /* 会议腿视频 tap / DTMF 主持人指令入口 */
#include "b2bua.h"        /* b2b_call_t.muted[] + .ivr_sess — uuid_mute + DTMF→IVR 入口 */
#include "sip_profile.h"  /* sip_profile_t.enable_precondition — RFC 3312 gate 守卫 */
#include "sdp.h"
#include "rtp.h"
#include "dtmf.h"         /* dtmf_rx_t — RFC4733 去重器，relay_recv_one 喂 */
#include "ivr.h"          /* ivr_on_dtmf — relay_recv_one 消费 DTMF */
#include "sip_common.h"   /* sip_ci_eq */
#include "media_bug.h"
#include "bridge_internal.h"
#include "rtp_video.h"     /* §3.4 snapshot：AU 关键帧判定 */
#include "media_video.h"   /* P0: video_build_pli — RTCP PLI 关键帧请求 */
#include "recorder.h"      /* M1: rec_feed_video —— 视频帧喂录音 sess */
#ifdef NSBC_WITH_OPENSSL
#include "openssl_compat.h" /* NSBC_OPENSSL_HAS_DTLS_FEED 版本探测（先于 dtls_srtp.h） */
#endif
#include "dtls_srtp.h"
#include "net_sock.h"
#include "net_mmsg.h"
#include "nsbc_id.h"
#include "log.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 映射拆出至 bridge_internal.h / bridge_sdp.c 的内部原语，保持热路径零侵入 */
#define ptr_shard mb__ptr_shard
#define entry_find mb__entry_find
#define pt_to_codec mb__pt_to_codec
#define sdp_fmtp_for_pt mb__sdp_fmtp_for_pt
#define is_webrtc_sdp mb__is_webrtc_sdp
#define inject_peer_fp mb__inject_peer_fp
#define sdp_inject_per_section mb__sdp_inject_per_section
#define sdp_ensure_video_mline mb__sdp_ensure_video_mline
#define sdp_build_webrtc_answer mb__sdp_build_webrtc_answer
#define sdp_ensure_rtcp_mux mb__sdp_ensure_rtcp_mux
#define sdp_truncate_mlines mb__sdp_truncate_mlines
#define tok_copy mb__tok_copy
#define sdp_video_select mb__sdp_video_select
#define sdp_xc_add_offer_audio mb__sdp_xc_add_offer_audio
#define sdp_xc_bundle_dedup_pt mb__sdp_xc_bundle_dedup_pt
#define sdp_answer_fix_directions mb__sdp_answer_fix_directions
#define sdp_answer_add_ssrc mb__sdp_answer_add_ssrc
#define sdp_answer_add_media_ssrc mb__sdp_answer_add_media_ssrc
#define sdp_xc_answer_for_a mb__sdp_xc_answer_for_a
#define sdp_extract_audio_codecs mb__sdp_extract_audio_codecs
#define sdp_extract_video_codecs mb__sdp_extract_video_codecs
#define find_dtmf_pt mb__find_dtmf_pt


static __thread unsigned rec_hook_dispatch_depth;

/* P2-4：动态 rec_hooks 全局有效计数（__atomic 访问）——为 0 时热路径零锁短路跳过 hook 块；
 * >0 时仍走原「rec_hook_lock 快照 + refs 引用计数 + 注销等待归零」逻辑，保证注销 free 安全。 */
static int g_rec_hook_cnt;


static uint32_t smap_lookup(smap_t *m, uint32_t in)
{
    /* 先试 hint 槽（稳定音频流 99% 命中 — O(1)） */
    uint8_t h = m->hint;
    if (h < SSRC_MAP_N && m->e[h].used && m->e[h].in == in)
        return m->e[h].out;
    /* 全表扫描找到命中槽，更新 hint */
    for (int i = 0; i < SSRC_MAP_N; ++i) {
        if (m->e[i].used && m->e[i].in == in) {
            m->hint = (uint8_t)i;
            return m->e[i].out;
        }
    }
    /* 未命中：找空槽分配新映射 */
    for (int i = 0; i < SSRC_MAP_N; ++i) {
        if (!m->e[i].used) {
            m->e[i].used = 1;
            m->e[i].in = in;
            do
                m->e[i].out = nsbc_ssrc_random();
            while (!m->e[i].out || m->e[i].out == in);
            m->hint = (uint8_t)i;
            return m->e[i].out;
        }
    }
    return in; /* 表满：原样（计数异常可观测） */
}

static void relay_rtcp_observe(rtp_relay_t *r, int side, const uint8_t *buf,
                               size_t len);

/* REQ-MEDIA-SSRC-003②：从远端 SDP 提取所有 a=ssrc: / a=ssrc-group:FID，
 * 预登记进 ssrc_policy，避免 "先来先学" 策略让后到的视频 SSRC 被 inject_drops 丢弃。
 *
 * 位置：bridge_offer_hook（side=0，offer SDP）和 bridge_answer_hook（side=1，answer SDP），
 * 必须在 bridge_rewrite_sdp 之前（rewrite 会剥掉 a=ssrc: / a=ssrc-group: 行）。 */
static void admit_ssrc_from_sdp(rtp_relay_t *r, int side,
                                const char *sdp, size_t len)
{
    if (!r || !sdp || !len || side < 0 || side > 1)
        return;
    ssrc_policy_t *pol = &r->pol[side];
    int admitted = 0;

    /* 扫描所有 a=ssrc:<n> ... 行 */
    const char *p = sdp;
    const char *end = sdp + len;
    while (p < end) {
        const char *line_end = memchr(p, '\n', (size_t)(end - p));
        const char *line_end_nul = line_end ? line_end : end;
        size_t llen = (size_t)(line_end_nul - p);

        /* 去掉尾部 \r */
        while (llen > 0 && p[llen - 1] == '\r') --llen;

        if (llen >= 8 && strncmp(p, "a=ssrc:", 7) == 0) {
            uint32_t ssrc = 0;
            const char *num_start = p + 7;
            char *tail = NULL;
            unsigned long v = strtoul(num_start, &tail, 10);
            if (tail != num_start) {
                ssrc = (uint32_t)v;
                ssrc_policy_admit(pol, ssrc, 0);  /* 先按主源登记 */
                ++admitted;
            }
        } else if (llen >= 20 && strncmp(p, "a=ssrc-group:FID ", 18) == 0) {
            /* a=ssrc-group:FID <primary> <rtx> — primary 主源，secondary RTX 修复流 */
            uint32_t primary = 0, rtx = 0;
            const char *nums = p + 18;
            char *p2 = NULL, *r2 = NULL;
            unsigned long v1 = strtoul(nums, &p2, 10);
            if (p2 && *p2 == ' ') {
                unsigned long v2 = strtoul(p2 + 1, &r2, 10);
                if (r2 != p2 + 1) {
                    primary = (uint32_t)v1;
                    rtx = (uint32_t)v2;
                    ssrc_policy_admit(pol, primary, 0);  /* primary */
                    ssrc_policy_admit(pol, rtx, 1);      /* RTX aux   */
                    admitted += 2;
                }
            }
        }
        /* a=rtpmap:<pt> rtx/... — 登记 RTX payload type，让 is_aux_pt(pt) 命中 */
        /* 这条是额外保险：即使漏扫 FID group，rtpmap 也能让 RTX pt 被识别 */
        if (llen >= 16 && strncmp(p, "a=rtpmap:", 9) == 0) {
            /* a=rtpmap:103 rtx/90000 cname:... — rtx 在斜杠前的 token */
            const char *pt_end = memchr(p + 9, ' ', llen - 9);
            if (pt_end && pt_end > p + 9) {
                char pt_buf[16];
                size_t ptlen = (size_t)(pt_end - (p + 9));
                if (ptlen < sizeof(pt_buf)) {
                    memcpy(pt_buf, p + 9, ptlen);
                    pt_buf[ptlen] = '\0';
                    int pt = atoi(pt_buf);
                    if (pt > 0 && pt < 256) {
                        /* 查一下本行里有没有 "rtx/" */
                        const char *rtx_marker = memmem(p, llen, "rtx/", 4);
                        if (rtx_marker)
                            ssrc_policy_set_aux_pt(pol, (uint8_t)pt);
                    }
                }
            }
        }

        /*  REQ-MEDIA-VIDEO-003 / REQ-MEDIA-AUDIO-003：m=audio / m=video
         * <port> <proto> <pt1> <pt2> ... 提取所有 payload type 进对应白名单。
         * 让后续到达的全新 SSRC（传统 SIP 不带 a=ssrc:）也能通过 policy。
         * 音频必须有这张表：G.729 带 DTX 时音频首包可能晚于视频首包，
         * 只有 video 白名单会导致"视频先占住第一个源 → 音频 SSRC 被永久
         * 丢弃 → 对端听不到本端语音"。 */
        if (llen >= 8 &&
            (strncmp(p, "m=video ", 8) == 0 ||
             strncmp(p, "m=audio ", 8) == 0)) {
            const int is_vid_line = (p[2] == 'v');
            const char *tok = p + 8;  /* 跳过 "m=video " / "m=audio " */
            const char *line_end_ptr = p + llen;
            /* skip port token */
            while (tok < line_end_ptr && *tok != ' ') ++tok;
            while (tok < line_end_ptr && *tok == ' ') ++tok;
            /* skip proto token */
            while (tok < line_end_ptr && *tok != ' ') ++tok;
            while (tok < line_end_ptr && *tok == ' ') ++tok;
            /* fmt-list：逐个提取 PT 数字 */
            char *tail = NULL;
            while (tok < line_end_ptr) {
                unsigned long v = strtoul(tok, &tail, 10);
                if (tail == tok) break;  /* 不再是数字，fmt-list 结束 */
                if (v < 256) {
                    if (is_vid_line)
                        ssrc_policy_set_video_pt(pol, (uint8_t)v);
                    else
                        ssrc_policy_set_audio_pt(pol, (uint8_t)v);
                }
                tok = tail;
                while (tok < line_end_ptr && *tok == ' ') ++tok;
            }
        }

        if (!line_end) break;
        p = line_end + 1;
    }
    /* 每次 SDP 一条 INFO，便于现场确认 audio/video 白名单是否解析到位：
     * Linphone 明文腿 admitted=0（无 a=ssrc:），全靠 PT 表放行音频/视频源。 */
    llog(LOG_INFO, "media",
         "admit_ssrc_from_sdp side=%d admitted=%d audio_n=%d video_n=%d "
         "aux_n=%d max_sources=%d",
         side, admitted, pol->cfg.n_audio_pt, pol->cfg.n_video_pt,
         pol->cfg.n_aux_pt, pol->cfg.max_sources);
}

/* 首字节分型（与 dtls_srtp.c pkt_classify 同规则的本文件拷贝）：
 * 1=STUN 2=DTLS 3=RTP/SRTP -1=未知 */
static int rx_classify(const uint8_t *buf, size_t len)
{
    if (len < 2) return -1;
    uint16_t t = (uint16_t)((buf[0] << 8) | buf[1]);
    if ((t & 0xC000) == 0x0000 && len >= 20) {
        /* 用 memcpy 避免 ARM/SPARC 严格对齐平台 SIGBUS (CVE-style 防御) */
        uint32_t ck_raw;
        memcpy(&ck_raw, buf + 4, sizeof(ck_raw));
        uint32_t ck = ntohl(ck_raw);
        if (ck == 0x2112A442u) return 1;
    }
    if (buf[0] >= 20 && buf[0] <= 25) return 2;
    if ((buf[0] & 0xC0) == 0x80) return 3;
    return -1;
}

/*  RFC 5761 §4 rtcp-mux 解复用（纯 RTP/RTCP 包判别，不含 STUN/DTLS）：
 *
 * RTP：byte[1] = M(1) | PT(7)，PT∈0-127 → byte[1] 可以是 0-127（M=0）
 *       或 128-255（M=1, PT≥0）
 * RTCP：byte[1] = PT(8)，PT∈192-223（RFC 5760）
 *
 * 冲突区：RTP(M=1) 且 PT∈64-95 时 byte[1] 会落进 192-223，与 RTCP 撞车
 *         （本项目 SDP 不会协商 64-95 的 PT，实际不会发生）
 *
 * 两级验证：
 *   L1. compound 精确匹配：所有 RTCP 子包 length 正好铺满 buffer → RTCP
 *   L2. 弱验证回退（L1 失败时）：第一个子包 PT ∈[192,223] 且 length 合理
 *       且子包不溢出 → 判 RTCP（Chrome 有时发非标准 padding 的 compound）
 *   RTP 的 seq 字段当 RTCP length 解析会巨大（>64KB）→ 溢出 → RTP */
static int is_rtcp_packet(const uint8_t *buf, size_t len)
{
    if (len < 4)
        return 0;
    /* RTP/RTCP Version 必须是 2（高两位 10） */
    if ((buf[0] & 0xC0) != 0x80)
        return 0;
    uint8_t pt_byte = buf[1];
    /*  RTCP PT 合法区间是 192..223（RFC 5760）。
     * 不能再用 "byte[1] >= 200 就当 RTCP"：RTP 的 byte[1] = (Marker<<7)|PT，
     * 视频 PT 96 的每帧末包是 0xE0(224)、动态音频 PT 101 的末包是 0xE5(229)，
     * 旧判定会把它们当 RTCP → 走 SRTCP 加/解密（只保留前 8 字节、SSRC 被加密
     * 成随机值）→ 对端 RTP 头损坏、整帧缺末包无法解码。
     * 实测：Linphone→WebRTC 方向每帧末包被误判，Chrome 一直黑屏刷 PLI。 */
    if (pt_byte < 192 || pt_byte > 223)
        return 0;   /* 224..255 = RTP Marker+PT≥96，明确不是 RTCP */

    /*  L1：精确 compound 匹配 */
    size_t offset = 0;
    int all_ok = 1;
    while (offset + 4 <= len) {
        uint16_t lw = (uint16_t)((buf[offset + 2] << 8) | buf[offset + 3]);
        size_t sub_len = ((size_t)lw + 1) * 4;
        if (sub_len < 4) {
            all_ok = 0; break;  /* 非法 length */
        }
        if (offset + sub_len > len) {
            all_ok = 0; break;  /* 子包超出 buffer */
        }
        offset += sub_len;
    }
    if (all_ok && offset == len)
        return 1;               /* L1 精确匹配成功 */

    /*  L2：弱验证回退。
     * 第一个子包必须 PT ∈[192,223]（上面已保证），
     * length 字段解析后子包不溢出 buffer → 判 RTCP。
     * 真 RTP 包的 bytes[2-3] 是 sequence number（通常 > 1000），
     * 解析成 sub_len 后会 > len → 溢出 → L2 也失败 → RTP。
     * 注意：视频流首包的 seq 也可能很小（实测从 0 开始），
     * 所以入口的 224-255 排除（M=1,PT≥96）才是硬门禁，L2 只做兜底。 */
    uint16_t lw1 = (uint16_t)((buf[2] << 8) | buf[3]);
    size_t sub_len1 = ((size_t)lw1 + 1) * 4;
    if (sub_len1 >= 4 && sub_len1 <= len) {
        /* 第一个子包合法且不溢出 → RTCP */
        return 1;
    }
    return 0;   /* 弱验证也失败 → RTP */
}

/* ---------- 运行时转码辅助函数（放在 relay_recv_one 之前避免隐式声明） ---------- */

/* 判断一个 PT 是否在允许列表里 */
static int pt_in_list(uint8_t pt, const uint8_t *list, int count)
{
    for (int i = 0; i < count; ++i)
        if (list[i] == pt) return 1;
    return 0;
}

/* M1+ 视频帧回调 —— vid_reasm 重组出完整 H.264 access unit 后调用。
 * side=0 → call->rec[0]（A 腿音频录音 sess）
 * side=1 → call->rec[1]（B 腿音频录音 sess）
 * 两条腿都挂 video=1（recording.c start 时设置）；无 rec_sess（纯视频通话无录音）则跳过。 */
#if 0
static void bridge_video_frame_cb(void *ud, const uint8_t *frame,
                                  size_t len, uint32_t ts)
{
    vid_hook_ud_t *u = (vid_hook_ud_t *)ud;
    if (u == NULL || u->node == NULL || !b2b_call_is_alive(u->node->call))
        return;
    b2b_call_t *call = (b2b_call_t *)u->node->call;
    int leg = u->side;  /* side=0 → leg A, side=1 → leg B */
    if (leg < 0 || leg > 1) return;
    rec_sess_t *sess = (rec_sess_t *)call->rec[leg];
    if (sess != NULL)
        rec_feed_video(sess, frame, len, ts);

    /* §3.4 snapshot：把完整 AU 投递给 BUG_VIDEO_AU 消费者。
     * 仅在有消费者时才解析关键帧标志，避免无谓开销。 */
    if (media_bug_video_active()) {
        int key = rtp_video_is_keyframe(RTP_PAYLOAD_H264, frame, (size_t)len);
        uint32_t vssrc = __atomic_load_n(&u->node->relay->vid_ssrc[leg],
                                         __ATOMIC_RELAXED);
        media_bug_dispatch_video_au(call, leg, frame, len, CODEC_H264, key, ts,
                                    vssrc);
    }
}
#endif

/* M1+ 视频录制 —— H.264 腿 vid_reasm 零转码路径的 AU 回调。
 * vid_frame_cb_t 签名（4 参数）：与 bridge_rec_au_cb（5 参数，带 key）不同。
 * Annex-B 重组完整 AU 后调用，喂 rec_feed_video 落盘。 */
static void bridge_reasm_au_cb(void *ud, const uint8_t *au, size_t len,
                               uint32_t ts)
{
    vid_hook_ud_t *u = (vid_hook_ud_t *)ud;
    if (u == NULL || u->node == NULL || !b2b_call_is_alive(u->node->call))
        return;
    b2b_call_t *call = (b2b_call_t *)u->node->call;
    int leg = u->side;
    if (leg < 0 || leg > 1) return;
    /* rec stop 用 __atomic_exchange(NULL) 摘 sess —— 这里必须原子读取 */
    rec_sess_t *sess = (rec_sess_t *)__atomic_load_n(&call->rec[leg],
                                                     __ATOMIC_ACQUIRE);
    if (sess != NULL)
        rec_feed_video(sess, au, len, ts);
}

/* M2 视频录制 —— VP8/VP9/H.265 腿经 rec_xcode 转成 H.264 后的 AU 回调。
 * 与 bridge_reasm_au_cb 等价（前者零转码，后者重编码），签名多一个 key 参数。 */
static void bridge_rec_au_cb(void *ud, const uint8_t *au, size_t len,
                             uint32_t ts, int key)
{
    (void)key;   /* rec_feed_video 不需要关键帧标志；首帧已由 xcode 强制 IDR */
    vid_hook_ud_t *u = (vid_hook_ud_t *)ud;
    if (u == NULL || u->node == NULL || !b2b_call_is_alive(u->node->call))
        return;
    b2b_call_t *call = (b2b_call_t *)u->node->call;
    int leg = u->side;
    if (leg < 0 || leg > 1) return;
    /* rec stop 用 __atomic_exchange(NULL) 摘 sess —— 这里必须原子读取 */
    rec_sess_t *sess = (rec_sess_t *)__atomic_load_n(&call->rec[leg],
                                                     __ATOMIC_ACQUIRE);
    if (sess != NULL)
        rec_feed_video(sess, au, len, ts);
}

/* 观察实例（tap）的 AU 回调：交付源编码完整帧（H.264/H.265 为 Annex-B，
 * VP8/VP9 为裸帧），供 BUG_VIDEO_AU 消费者（抓图）使用。
 * 录像需要 H.264 落盘，仍由 vid_reasm / rec_xcode 负责。 */
static void bridge_tap_au_cb(void *ud, const uint8_t *au, size_t len,
                             uint32_t ts, int key)
{
    vid_hook_ud_t *u = (vid_hook_ud_t *)ud;
    if (u == NULL || u->node == NULL || !b2b_call_is_alive(u->node->call))
        return;
    if (!media_bug_video_active()) return;   /* 无抓图消费者：零开销 */
    int leg = u->side;
    if (leg < 0 || leg > 1 || au == NULL || len == 0) return;
    uint32_t vssrc = 0;
    if (u->node->relay != NULL)
        vssrc = __atomic_load_n(&u->node->relay->vid_ssrc[leg],
                                __ATOMIC_RELAXED);
    media_bug_dispatch_video_au(u->node->call, leg, au, len, u->cid, key, ts,
                                vssrc);
}

/* 从原始 SDP 提取指定 PT 的 a=fmtp 值（去掉前缀 "a=fmtp:<pt> "）。
 * 找不到返回 0；buf 始终 '\0' 结尾。 */

/* 入包 PT → 该腿音频 codec_id（仅 audio_pt/audio_cid 快照命中才返回非 NONE）*/
static codec_id_t leg_audio_pt_to_cid(const cnode_t *e, int side, int pt)
{
    int i;
    if (e == NULL || side < 0 || side > 1) return CODEC_NONE;
    for (i = 0; i < e->audio_n[side]; ++i) {
        if (e->audio_pt[side][i] == (uint8_t)pt)
            return e->audio_cid[side][i];
    }
    return CODEC_NONE;
}

/* 对端是否接受该 codec（按 codec 身份，而非 PT 数字——
 * 两腿 PT 空间独立，动态 PT 相同不代表同一 codec）。 */
static int peer_accepts_audio_cid(const cnode_t *e, int side, int pt)
{
    codec_id_t cid;
    int other = 1 - side, i;
    if (e == NULL) return 0;
    cid = leg_audio_pt_to_cid(e, side, pt);
    if (cid == CODEC_NONE) return 0;
    for (i = 0; i < e->audio_n[other]; ++i) {
        if (e->audio_cid[other][i] == cid) return 1;
    }
    return 0;
}

/* 入包 PT 在本腿 payload map 中的条目（NULL=map 未建立或该 PT 未协商）*/
static const leg_payload_t *leg_map_entry(const cnode_t *e, int side, int pt)
{
    if (e == NULL || side < 0 || side > 1 || e->pmap_n[side] <= 0)
        return NULL;
    return codec_payload_map_find(e->pmap[side], e->pmap_n[side], pt);
}

/* 对端腿能否按原 payload 零转码接收该入包 PT。
 * 有 payload map 时按「同 cid + fmtp 兼容」判断，否则退回 cid 列表。 */
static int peer_accepts_payload(const cnode_t *e, int side, int pt)
{
    const leg_payload_t *a;
    int other = side ^ 1, i;
    if (e == NULL) return 0;
    a = leg_map_entry(e, side, pt);
    if (a == NULL) return peer_accepts_audio_cid(e, side, pt);
    if (a->is_event) {
        for (i = 0; i < e->pmap_n[other]; ++i) {
            if (e->pmap[other][i].is_event &&
                e->pmap[other][i].cid == a->cid)
                return 1;
        }
        return 0;
    }
    for (i = 0; i < e->pmap_n[other]; ++i) {
        if (codec_payload_map_can_relay(a, &e->pmap[other][i]))
            return 1;
    }
    return 0;
}

/* 旁路载荷（CN/red/rtx）在目标腿的 PT；0xFF=对端未协商同 cid 载荷 */
static uint8_t peer_event_pt(const cnode_t *e, int side, int pt)
{
    const leg_payload_t *a;
    int other = side ^ 1, i;
    if (e == NULL) return 0xFF;
    a = leg_map_entry(e, side, pt);
    if (a == NULL || !a->is_event) return 0xFF;
    for (i = 0; i < e->pmap_n[other]; ++i) {
        if (e->pmap[other][i].is_event && e->pmap[other][i].cid == a->cid)
            return e->pmap[other][i].pt;
    }
    return 0xFF;
}

/* ---------- relay_recv_one ---------- */

static int mb_ipv4_is_private(const char *ip);  /* 定义见文件后部 */

/*  明文腿视频 RTP 的发送目标选择（含 NAT 回退）。
 *  优先级：comedia 视频 latch（真实源）> SDP 视频 peer > 音频 latch。
 *  NAT 回退：SDP 视频地址是私网（服务器不可达）时，把 IP 换成音频
 *  comedia latch 学到的公网 IP，端口仍用 SDP 视频端口——不能直接把视频
 *  发到音频 latch 的端口，否则对端会把视频 RTP 当成音频流丢弃。
 *  注意：对端若从未从视频 socket 发过包（Linphone a=recvonly / 未开视频），
 *  NAT 上不存在该端口的映射，任何地址都无法命中，必须由对端开启视频。 */
static const nsbc_sa_t *relay_video_dst_sel(rtp_relay_t *r, int side)
{
    if (r == NULL || side < 0 || side > 1) return NULL;
    if (r->fd_vrtp[side] < 0) {
        /* WebRTC 腿：音视频共用 BUNDLE 地址，走 audio latch/peer */
        return r->latched[side] ? &r->latch[side]
                                : (r->have_peer[side] ? &r->peer[side]
                                                      : &r->latch[side]);
    }
    if (r->vlatched[side]) return &r->vlatch[side];
    if (r->vhave_peer[side]) {
        if (r->latched[side] &&
            r->vpeer[side].ss.ss_family == AF_INET &&
            r->latch[side].ss.ss_family == AF_INET) {
            char ipa[INET_ADDRSTRLEN] = {0};
            inet_ntop(AF_INET,
                      &((const struct sockaddr_in *)&r->vpeer[side].ss)->sin_addr,
                      ipa, sizeof(ipa));
            if (mb_ipv4_is_private(ipa)) {
                r->vnat_fb[side] = r->latch[side];
                ((struct sockaddr_in *)&r->vnat_fb[side].ss)->sin_port =
                    ((const struct sockaddr_in *)&r->vpeer[side].ss)->sin_port;
                if (!r->vnat_fb_logged[side]) {
                    r->vnat_fb_logged[side] = 1;
                    llog(LOG_WARN, "relay",
                         "VIDEO_NAT_FALLBACK side=%d SDP 视频地址 %s 为私网 → "
                         "改用音频 latch 公网 IP + 视频端口 %u",
                         side, ipa,
                         (unsigned)ntohs(((struct sockaddr_in *)
                                          &r->vnat_fb[side].ss)->sin_port));
                }
                return &r->vnat_fb[side];
            }
        }
        return &r->vpeer[side];
    }
    return &r->latch[side];
}

/* 视频转码输出回调上下文：把 video_xcode 产出的 RTP 包发往对侧 */
typedef struct {
    rtp_relay_t *r;
    int          side;
    int          other;
} relay_video_ctx_t;

/* #2 出向 SRTP protect 串行化：send_ctx 由媒体转发与外部注入线程共享。
 * 锁内只做一次 libsrtp protect（纯内存运算），绝不跨 sendto I/O 或外部回调；
 * 预留 ≥32B 余量避免 srtp_session.c 内部容量检查每包打 LOG_WARN。 */
static int relay_srtp_protect(rtp_relay_t *r, int side, uint8_t *buf,
                              size_t *len, size_t cap, int is_rtcp)
{
    nsbc_srtp_sess_t *sr = __atomic_load_n(&r->srtp[side], __ATOMIC_ACQUIRE);
    if (!sr) return NSBC_OK;
    if (*len + 32 > cap) return NSBC_NOSPC;
    pthread_mutex_lock(&r->srtp_tx_lock[side]);
    int rc = is_rtcp
        ? nsbc_srtp_protect_rtcp(sr, buf, len, cap)
        : nsbc_srtp_protect_rtp(sr, buf, len, cap);
    pthread_mutex_unlock(&r->srtp_tx_lock[side]);
    return rc;
}

static void relay_video_emit(void *ud, const uint8_t *pkt, size_t len)
{
    relay_video_ctx_t *c = (relay_video_ctx_t *)ud;
    if (!c || !c->r || !pkt || len == 0) return;
    rtp_relay_t *r = c->r;

    /*  目标腿若拥有独立视频 socket，必须使用视频 latch/peer + 视频 fd；
     *  WebRTC 腿视频与音频共用地址，回退到 audio latch/fd。
     *  NAT 回退（SDP 视频私网 → 音频 latch 公网 IP）在 relay_video_dst_sel 内。 */

    const nsbc_sa_t *dst = relay_video_dst_sel(r, c->other);
    if (dst == NULL || dst->ss.ss_family == AF_UNSPEC || dst->len == 0) return;

    uint8_t sbuf[RELAY_BUF];
    if (len + 128 > sizeof(sbuf)) return;
    memcpy(sbuf, pkt, len);
    size_t slen = len;
    if (r->srtp[c->other] && r->node && r->node->dtls[c->other]) {
        if (relay_srtp_protect(r, c->other, sbuf, &slen,
                               sizeof(sbuf), 0) != NSBC_OK)
            return;
    }
    /*  明文腿有独立视频 socket 时从该端口发出（源端口与对端发送目标一致，
     *  避免严格 symmetric-RTP 的 UA 丢弃源端口不匹配的视频）。 */
    int ofd = (r->fd_vrtp[c->other] >= 0) ? r->fd_vrtp[c->other]
                                          : r->fd_rtp[c->other];
    /*  视频转码输出（transcode），不是透传中继。复用 diag_vrx 计数限频：
     *  前 5 帧 + 每 100 帧一条 NOTICE，避免刷屏又能在短通话里看到。 */
    if (r->diag_vrx[c->side] <= 5 || r->diag_vrx[c->side] % 100 == 0) {
        llog(LOG_NOTICE, "relay",
             " SENDTO side=%d→%d pt=%u vid=1 path=transcode len=%zu（视频转码后转发）",
             c->side, c->other, (unsigned)(sbuf[1] & 0x7F), slen);
    }
    (void)sendto(ofd, sbuf, slen, MSG_NOSIGNAL,
                 (const struct sockaddr *)&dst->ss, dst->len);
}

/*  视频 RTCP（PLI/FIR/SR/RR）的发送目标与 fd。
 *  - 明文腿（有独立视频 socket）：优先 comedia 从 fd_vrtcp 学到的真实
 *    RTCP 源——NAT 后 RTCP 端口与 SDP 的 RTP+1 完全无关（实测 Linphone
 *    SDP 52633 被映射成 38160）；未学到时按 RFC 3550 用 SDP 视频地址 +1，
 *    并从 fd_vrtcp 发出（源端口必须是对端看到的 RTCP 端口）。
 *  - WebRTC BUNDLE 腿：RTCP 与 RTP 共用 socket，走 audio latch + fd_rtp。
 *  返回 0 成功；-1 无可用目标。 */
static int relay_vrtcp_dst(rtp_relay_t *r, int side, nsbc_sa_t *out,
                           int *out_fd)
{
    if (!r || !out || !out_fd || side < 0 || side > 1)
        return -1;
    if (r->fd_vrtp[side] >= 0) {
        if (r->vrlatched[side]) {
            /* 已从 RTCP comedia 学到对端 RTCP 源端口（RTP+1），直接用 */
            *out = r->vrlatch[side];
        } else {
            *out = r->vlatched[side]
                       ? r->vlatch[side]
                       : (r->vhave_peer[side] ? r->vpeer[side] : r->latch[side]);
            /*  RFC 5761 rtcp-mux：WebRTC 腿 (a_ws/b_ws) 声明 a=rtcp-mux，
             *  RTCP 与 RTP 共用同一端口，不能 +1。
             *  只有明文腿（无 rtcp-mux）且未从 RTCP comedia 学到时才 +1。 */
            const int peer_mux = (!r->node) ? 1
                : (side == 0 ? (int)r->node->a_ws
                             : (int)r->node->b_ws);
            if (!peer_mux) {
                if (out->ss.ss_family == AF_INET) {
                    struct sockaddr_in *sin = (struct sockaddr_in *)&out->ss;
                    sin->sin_port = htons((uint16_t)(ntohs(sin->sin_port) + 1));
                } else if (out->ss.ss_family == AF_INET6) {
                    struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&out->ss;
                    sin6->sin6_port = htons((uint16_t)(ntohs(sin6->sin6_port) + 1));
                }
            }
        }
        *out_fd = r->fd_vrtcp[side];
    } else {
        *out = r->latched[side]
                   ? r->latch[side]
                   : (r->have_peer[side] ? r->peer[side] : r->latch[side]);
        *out_fd = r->fd_rtp[side];
    }
    if (out->ss.ss_family == AF_UNSPEC || out->len == 0)
        return -1;
    return 0;
}

/* 视频转码缺少关键帧时，向源侧请求 PLI（500ms 限频，与录制路径共享计时） */
static void relay_video_request_pli(rtp_relay_t *r, int side, uint32_t media_ssrc,
                                   int force)
{
    uint64_t now = nsbc_now_ms();
    if (!force && now - r->last_pli_ms[side] < 500) return;
    r->last_pli_ms[side] = now;

    uint8_t pli_buf[64];
    size_t pli_len = 0;
    const uint32_t pli_src_ssrc = 0x4E534243;  /* "NSBC" */
    if (video_build_pli(media_ssrc, pli_src_ssrc, pli_buf, sizeof(pli_buf),
                        &pli_len) != NSBC_OK)
        return;

    uint8_t pli_send[64];
    size_t pli_send_len = pli_len;
    memcpy(pli_send, pli_buf, pli_len);
    if (r->srtp[side])
        relay_srtp_protect(r, side, pli_send, &pli_send_len,
                           sizeof(pli_send), 1);

    nsbc_sa_t dst;
    int ofd = -1;
    if (relay_vrtcp_dst(r, side, &dst, &ofd) != 0) return;
    (void)sendto(ofd, pli_send, pli_send_len, MSG_NOSIGNAL,
                 (const struct sockaddr *)&dst.ss, dst.len);
}

/*  REQ-MEDIA-SSRC-004：mixed-mode（明文腿 → WebRTC 腿）转发 RTCP 时，
 *  把**发送方 SSRC**改写成与该方向 RTP 头一致的出向 SSRC。
 *  否则 RTP 用 plan_out_ssrc[side]，而 SR/SDES 仍带明文腿原始 SSRC，
 *  Chrome 按 SR 建立/维护接收流时对不上 SSRC → inbound-rtp 恒为 0
 *  （RFC 3550 §6.4：SR 用于接收端关联发送者；JSEP §5.9）。
 *
 *  必须在 SRTCP 加密之前调用：认证标签覆盖改写后的整包。
 *  报告块内的 source SSRC 与 FCI 一律不动（那是远端源语义）。
 *  from=入向主源 SSRC，vid=本腿视频 SSRC（视频通道另走 map，不套用固定值）。 */
static void relay_rtcp_rewrite_ssrc(uint8_t *buf, size_t len, uint32_t to,
                                    uint32_t from, uint32_t vid)
{
    if (!buf || from == 0 || to == 0 || from == to || from == vid || len < 8)
        return;
    size_t pos = 0;
    while (pos + 4 <= len) {
        uint8_t pt = buf[pos + 1];
        size_t sub_len = ((size_t)((buf[pos + 2] << 8) | buf[pos + 3]) + 1) * 4;
        if (pos + sub_len > len)
            break;  /* 结构非法（padding 等）：停止，不做猜测性改写 */
        switch (pt) {
        case 200: /* SR */
        case 201: /* RR */
        case 205: /* RTPFB（NACK/PLI 的发送方 SSRC） */
        case 206: /* PSFB */
            {
                uint32_t s = 0;
                memcpy(&s, buf + pos + 4, 4);
                if (ntohl(s) == from) {
                    uint32_t v = htonl(to);
                    memcpy(buf + pos + 4, &v, 4);
                }
            }
            break;
        case 202: /* SDES：只改第一个 chunk 的 SSRC（每腿单一媒体源） */
            {
                uint32_t s = 0;
                memcpy(&s, buf + pos + 4, 4);
                if (ntohl(s) == from) {
                    uint32_t v = htonl(to);
                    memcpy(buf + pos + 4, &v, 4);
                }
            }
            break;
        case 203: /* BYE：SSRC 列表 */
            {
                int cnt = buf[pos] & 0x1F;
                if (cnt > 31) cnt = 31;
                for (int i = 0; i < cnt; ++i) {
                    size_t off = pos + 4 + (size_t)i * 4;
                    if (off + 4 > pos + sub_len) break;
                    uint32_t s = 0;
                    memcpy(&s, buf + off, 4);
                    if (ntohl(s) == from) {
                        uint32_t v = htonl(to);
                        memcpy(buf + off, &v, 4);
                    }
                }
            }
            break;
        default:
            break;
        }
        pos += sub_len;
    }
}

/* P0-2：截断报文丢弃统计（多 reactor 媒体线程并发累加，第 1 次及每 100 次限频 WARN） */
static uint64_t g_relay_trunc_drops;

static void relay_note_trunc_drop(rtp_relay_t *r, int fd, ssize_t n, size_t bufsize)
{
    uint64_t drops = __atomic_add_fetch(&g_relay_trunc_drops, 1,
                                        __ATOMIC_RELAXED);
    if (r)
        ++r->drops;
    if (drops == 1 || drops % 100 == 0) {
        llog(LOG_WARN, "media",
             "relay recv truncated datagram drop fd=%d len=%zd bufsize=%zu drops=%llu",
             fd, n, bufsize, (unsigned long long)drops);
    }
}

static void relay_recv_one(rtp_relay_t *r, int side, int is_rtcp,
                           int fd, uint64_t now_ms)
{
    uint8_t buf[RELAY_BUF];
    /* REQ-DTLS-001：本侧是否 DTLS lane（WebRTC 混流 fd：STUN/DTLS/SRTP）。
     * 方向无关：dtls[side] 非空即本侧是 WebRTC（A 或 B 侧均可能）。 */
    dtls_server_t *ds =
        (r->node && r->node->dtls[side])
            ? (dtls_server_t *)r->node->dtls[side] : NULL;
    const int srtp_lane = (ds != NULL);

    /* DIAG 2026-10-15：无差别方向计数——两侧各前 5 次 RECV 都打
     * SIP 侧（side=0）是明文 RTP srtp_lane=0，之前 DIAG ENTRY 只打 srtp_lane=1
     * 导致 SIP 侧零 RX 时整条 DIAG 静默，根本不知道是不是收不到包 */
    int slot = side * 2 + is_rtcp;
    /* P2-18：per-relay 计数（原函数级 static 全呼叫共享） */
    if (r->diag_any_seen[slot] < 5) {
        llog(LOG_DEBUG, "relay",
             "RECV side=%d fd=%d is_rtcp=%d srtp_lane=%d rtp_port=%u",
             side, fd, is_rtcp, srtp_lane, (unsigned)r->rtp_port[side]);
        ++r->diag_any_seen[slot];
    }
    int drain_budget = 64;   /* P2-8：单次回调最多处理 64 个报文，避免水平触发下饿死其它 fd */
    for (;;) {
        /*  P0-2 RACE-FIX: 每次循环开头检查 dead flag。rtp_relay_stop
         * 置 dead=1 后，即使 reactor_call 返回时本回调还在跑（内核队列
         * 有残留数据包），也会在这里立即退出，不会在 bridge_release_call
         * free(r/e) 后继续访问 r→node 等成员。 */
        if (__atomic_load_n(&r->dead, __ATOMIC_ACQUIRE))
            return;
        /*  P2-8：用尽预算即返回；未读尽的数据仍在 socket 队列，epoll 会再次触发本回调。 */
        if (--drain_budget < 0)
            return;
        nsbc_sa_t src;
        struct sockaddr_storage ss;
        socklen_t sl = sizeof(ss);
        /* GCC 12 -O2 因 goto packet_ready 跨块跳转误报 'n' may be used uninitialized
         * （实际每条路径使用前都已赋值），-Werror 下不初始化编译不过。 */
        ssize_t n = -1;

        if (srtp_lane) {
            /*  P1-4：DTLS 握手完成后 BIO 不再从 fd 读取，所有报文都可由本函数
             * 消费并分派，无需 MSG_PEEK + 二次 recvfrom（每包系统调用减半）。
             * 握手未完成时仍需 PEEK：OpenSSL<1.1.1 无 BIO 注入通道，DTLS record
             * 必须留在内核队列给 BIO_dgram 自读；STUN 则必须我们消费并立即应答
             * （BIO 会把它当垃圾丢弃，浏览器 ICE check 无应答 = 480 根因）。 */
            int established = ds && dtls_server_state(ds) == DTLS_ST_ESTABLISHED;
            ssize_t pn;
            if (established) {
                pn = recvfrom(fd, buf, sizeof(buf), MSG_TRUNC,
                              (struct sockaddr *)&ss, &sl);
                if (pn <= 0)
                    return;
                if (pn > (ssize_t)sizeof(buf)) {
                    /* P0-2：带 MSG_TRUNC 时返回真实数据报长度，超长即截断直接丢弃 */
                    relay_note_trunc_drop(r, fd, pn, sizeof(buf));
                    continue;
                }
                n = pn;
                src.ss = ss;
                src.len = sl;
            } else {
                pn = recvfrom(fd, buf, sizeof(buf), MSG_PEEK | MSG_TRUNC,
                              (struct sockaddr *)&ss, &sl);
                if (pn <= 0)
                    return;
                if (pn > (ssize_t)sizeof(buf)) {
                    /* P0-2：MSG_PEEK 下截断包仍在内核队列，必须先消费丢弃防反复 peek 活锁 */
                    ssize_t dn = recvfrom(fd, buf, sizeof(buf), MSG_TRUNC,
                                          (struct sockaddr *)&ss, &sl);
                    if (dn <= 0)
                        return;
                    relay_note_trunc_drop(r, fd, dn, sizeof(buf));
                    continue;
                }
            }
            int cls = rx_classify(buf, (size_t)pn);
            if (cls == 1) { /* STUN：消费 + Binding Response（ICE consent） */
                if (!established) {
                    n = recvfrom(fd, buf, sizeof(buf), MSG_TRUNC,
                                 (struct sockaddr *)&ss, &sl);
                    if (n <= 0)
                        return;
                    if (n > (ssize_t)sizeof(buf)) {
                        relay_note_trunc_drop(r, fd, n, sizeof(buf));
                        continue;
                    }
                    src.ss = ss;
                    src.len = sl;
                }
                /*  REQ-ICE-LATCH-001：用 STUN 源地址建立 latch。
                 * WebRTC 复用同一 UDP socket 收发 STUN/DTLS/RTP
                 * （RFC 8445 §14.1 强制要求）—— 收到 STUN 的源地址就是
                 * 对端收 RTP 的地址。之前只在收 RTP 时 latch，导致
                 * "对端只发 STUN 不发 RTP（track 未启用等）" 时 latched 永为 0，
                 * 对侧 RTP 全被 "other latch not ready" 丢弃。
                 *  同 RTP latch：清 have_peer 避免旧 SDP 地址导致 mismatch */
                if (!r->latched[side] && !r->have_peer[side]) {
                    r->latch[side] = src;
                    r->latched[side] = 1;
                    r->have_peer[side] = 0;
                    __atomic_store_n(&r->d_latched[side], 1, __ATOMIC_RELEASE);
                    llog(LOG_DEBUG, "relay", "LATCH side=%d by STUN "
                         "from_family=%d", side, ss.ss_family);
                }
                char ipa[INET6_ADDRSTRLEN] = {0};
                uint16_t port = 0;
                if (ss.ss_family == AF_INET) {
                    inet_ntop(AF_INET,
                              &((struct sockaddr_in *)&ss)->sin_addr,
                              ipa, sizeof(ipa));
                    port = ntohs(((struct sockaddr_in *)&ss)->sin_port);
                } else if (ss.ss_family == AF_INET6) {
                    inet_ntop(AF_INET6,
                              &((struct sockaddr_in6 *)&ss)->sin6_addr,
                              ipa, sizeof(ipa));
                    port = ntohs(((struct sockaddr_in6 *)&ss)->sin6_port);
                }
                llog(LOG_DEBUG, "dtls", "STUN rx side=%d fd=%d from=%s:%u len=%zd",
                     side, fd, ipa, (unsigned)port, n);
                int rc = dtls_ice_handle_stun(ds, buf, (size_t)n, &src);
                llog(LOG_DEBUG, "dtls", "STUN Binding resp side=%d rc=%d", side, rc);
                continue;
            }
            if (cls == 2) { /* DTLS record：喂握手 */
                if (established) {
                    /* P1-4：已建立后的残留 record 已随单次 recvfrom 消费，直接丢弃 */
                    continue;
                }
                int st_before = dtls_server_state(ds);
#if NSBC_OPENSSL_HAS_DTLS_FEED
                n = recvfrom(fd, buf, sizeof(buf), MSG_TRUNC,
                             (struct sockaddr *)&ss, &sl);
                if (n > (ssize_t)sizeof(buf)) {
                    /* P0-2：截断的 DTLS record 不喂 dtls_server_feed，防破坏握手状态机 */
                    relay_note_trunc_drop(r, fd, n, sizeof(buf));
                    continue;
                }
                if (n > 0)
                    dtls_server_feed(ds, buf, (size_t)n); /* 注入+握手+导出 */
#else
                if (dtls_server_state(ds) == DTLS_ST_ESTABLISHED) {
                    /* ESTABLISHED 后的残留 record（close_notify 等）：
                     * 消费丢弃——此路径 BIO_dgram 已不再读 fd，不消费
                     * 的话 peek 会反复命中同一包形成死循环 */
                    recvfrom(fd, buf, sizeof(buf), MSG_TRUNC,
                             (struct sockaddr *)&ss, &sl);
                } else {
                    /* 不消费——BIO_dgram 从 fd 自读 + SSL_accept 推进 */
                    dtls_server_on_read(ds);
                }
#endif
                int st_after = dtls_server_state(ds);
                if (st_before != DTLS_ST_ESTABLISHED && st_after == DTLS_ST_ESTABLISHED) {
                    llog(LOG_INFO, "dtls", "DTLS ESTABLISHED side=%d fd=%d", side, fd);
                }
                if (dtls_server_state(ds) == DTLS_ST_ESTABLISHED &&
                    !r->srtp[side]) {
                    r->srtp[side] = dtls_server_take_srtp(ds);
                    llog(LOG_DEBUG, "dtls", "SRTP relay: session attached "
                         "side=%d", side);
                }
                continue;
            }
            /* cls==3（SRTP/RTP）或 -1：落入下方统一 recvfrom 消费 */
            /* DIAG 2026-10-13：DTLS ESTABLISHED 后 WebRTC fd 流量探测
             * 若 Chrome 不发 SRTP 回来（单通根因），此处 cls 永远不会到 3 */
            if (srtp_lane && ds &&
                dtls_server_state(ds) == DTLS_ST_ESTABLISHED) {
                /* P2-1：诊断计数改为线程局部，避免多 reactor 无锁竞争 */
                static _Thread_local int diag_post_dtls_seen[2] = {0};
                if (diag_post_dtls_seen[side] < 5) {
                    llog(LOG_DEBUG, "relay",
                         "DIAG POST-DTLS-RX side=%d fd=%d cls=%d pn=%zd "
                         "srtp_sess=%p",
                         side, fd, cls, pn, (void *)r->srtp[side]);
                    ++diag_post_dtls_seen[side];
                }
            }
            if (established) {
                /* P1-4：报文已在上面单次 recvfrom 收好，直接进入 RTP 处理 */
                goto packet_ready;
            }
        }

        n = recvfrom(fd, buf, sizeof(buf), MSG_TRUNC,
                     (struct sockaddr *)&ss, &sl);
        if (n <= 0)
            return;
        if (n > (ssize_t)sizeof(buf)) {
            relay_note_trunc_drop(r, fd, n, sizeof(buf));
            continue;
        }
        src.ss = ss;
        src.len = sl;
packet_ready:

        /*  明文腿收到 STUN：必须在 comedia latch / media_bug / rtp_parse
         * 之前消费掉。现场（2026-11-24）：Linphone 尽管 SDP 里没有任何
         * ICE 属性，仍每 500ms 往 RTP/RTCP 端口各发一个 Binding Request。
         * 旧路径把它当明文 RTP 处理：
         *   1) 先进入 latch 学习 —— 若 STUN 源端口与真实 RTP 源端口不同，
         *      出向媒体会被改发到该端口（对端整段收不到）；
         *   2) 被 media_bug_dispatch_rtp_raw 当作 RTP 投递；
         *   3) rtp_parse 版本校验失败后计入 drops，污染丢包统计。
         * 本腿没有协商 ICE，SBC 也不参与该端点的连通性检查，静默丢弃即可
         * （回 Binding Error 反而会让侧端 ICE 状态机误判连通性）。 */
        if (!srtp_lane && rx_classify(buf, (size_t)n) == 1) {
            static _Thread_local int diag_plain_stun[2] = {0};
            if (diag_plain_stun[side] < 3 || diag_plain_stun[side] % 200 == 0) {
                llog(LOG_DEBUG, "relay",
                     "STUN rx on plaintext leg side=%d fd=%d is_rtcp=%d n=%zd "
                     "→ ignored (no ICE on this leg)",
                     side, fd, is_rtcp, n);
            }
            ++diag_plain_stun[side];
            /*  2026-11-28：视频专用 socket 上的 STUN 兜底学习。
             *  对端 answer 为 a=recvonly 时，视频 socket 从不收发 RTP，
             *  vlatched 永远建立不了，视频只能发往 "信令源 IP + SDP 端口"；
             *  而不保端口的 NAT 上该端口没有映射，视频整段进黑洞
             *  （现场：SDP 61210 → NAT 实际映射 62791，只有 Binding Request
             *  暴露了这个端口）。Binding Request 与 RTP 出自同一 socket、
             *  同一五元组，NAT 映射一致，可作首次兜底。
             *  仅在尚未从 RTP 学到时写入：真实 RTP 到达后下方 comedia
             *  学习仍会覆盖，不会重现 2026-11-24 的端口错发问题。 */
            if (fd == r->fd_vrtp[side] && !r->vlatched[side]) {
                r->vlatch[side] = src;
                r->vlatched[side] = 1;
                /*  之前发往旧地址的关键帧已丢，主动向源腿要一帧
                 *  注意：STUN 可能早于源腿首帧到达（race），此时
                 *  vid_ssrc 尚未建立，不能直接用 ssrc=0 发 PLI
                 *  （浏览器普遍不认 0x00000000 SSRC）。改走 pli_req
                 *  延迟请求：等源腿视频到达、vid_ssrc 生效后，
                 *  由 1897 行的 pli_req 检查触发真正的 PLI。 */
                uint32_t vssrc =
                    __atomic_load_n(&r->vid_ssrc[side ^ 1], __ATOMIC_RELAXED);
                llog(LOG_INFO, "relay",
                     " VIDEO_LATCH_BY_STUN side=%d → 请求源腿关键帧 ssrc=0x%08x",
                     side, vssrc);
                /*  force=1：网络状态切换（端口从 SDP 地址变为 NAT 映射
                 *  地址），之前发往旧地址的关键帧全部丢弃，必须绕开
                 *  500ms 限频立即请求新的。 */
                if (vssrc) {
                    relay_video_request_pli(r, side ^ 1, vssrc, 1);
                } else {
                    __atomic_store_n(&r->pli_req[side ^ 1], 1, __ATOMIC_RELEASE);
                }
            } else if (fd == r->fd_vrtcp[side] && !r->vrlatched[side]) {
                r->vrlatch[side] = src;
                r->vrlatched[side] = 1;
            }
            continue;
        }

        if (srtp_lane && r->srtp[side]) {
            /* SRTP → 解密后继续明文 relay 路径。
             * RTP/RTCP 判别见文件头 is_rtcp_packet() 注释（含 M-bit 冲突处理）。 */
            int pkt_rtcp = is_rtcp_packet(buf, (size_t)n);
            size_t slen = (size_t)n;
            int rc = pkt_rtcp
                ? nsbc_srtp_unprotect_rtcp(r->srtp[side], buf, &slen)
                : nsbc_srtp_unprotect_rtp(r->srtp[side], buf, &slen);
            if (rc != NSBC_OK) {
                /*  REQ-MEDIA-SEC-001：RTCP unprotect 失败静默 drop
                 *
                 * 根因：libsrtp2 的 ssrc_any_inbound 通配对 RTP OK，
                 * 但 RTCP 仍做 SSRC 硬校验 (rc=14 ssrc_mismatch)，
                 * 且 RTP/RTCP 共享 replay window 导致序号竞争 (rc=7).
                 * 这些都是 RTCP 统计包（Sender/Receiver Report），
                 * 丢失只影响 MOS/丢包率等诊断数据，不影响 RTP 媒体流。
                 * 声音正常说明 RTP 解密完全 OK，密钥方向正确。 */
                if (pkt_rtcp) {
                    if ((r->drops + r->pkts) % 100 == 0) {
                        llog(LOG_DEBUG, "relay", "SRTP RTCP unprotect "
                             "silent-drop side=%d rc=%d n=%zd (libsrtp2 "
                             "ssrc_any_inbound RTCP bug, non-fatal)",
                             side, rc, n);
                    }
                    continue;  /* 静默丢弃 RTCP 密文，不 WARN 不计 drops */
                }
                /* RTP 解密失败仍然严重（密钥错或包损坏）——保持 WARN + drop + 计数 */
                char hex[64] = {0};
                size_t hlen = (size_t)n < 16 ? (size_t)n : 16;
                for (size_t i = 0; i < hlen && i * 3 < sizeof(hex) - 1; ++i)
                    snprintf(hex + i * 3, sizeof(hex) - i * 3,
                             "%02x ", buf[i]);
                /*  2026-11-22：加上来源地址/PT/seq/ssrc，并限流。
                 *  之前一条 FAIL 只有 side，无法判断失败包到底来自哪一端
                 *  （A 的明文 RTP 打到 B 的 SRTP socket 时，日志与"B 发坏包"
                 *   完全无法区分）；1286 条同样的 WARN 也把现场淹掉了。 */
                {
                    char fipa[INET6_ADDRSTRLEN] = {0};
                    uint16_t fport = 0;
                    if (src.ss.ss_family == AF_INET) {
                        inet_ntop(AF_INET, &((struct sockaddr_in *)&src)->sin_addr,
                                  fipa, sizeof(fipa));
                        fport = ntohs(((struct sockaddr_in *)&src)->sin_port);
                    } else if (src.ss.ss_family == AF_INET6) {
                        inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&src)->sin6_addr,
                                  fipa, sizeof(fipa));
                        fport = ntohs(((struct sockaddr_in6 *)&src)->sin6_port);
                    }
                    uint16_t fseq = 0;
                    uint32_t fssrc = 0;
                    if (n >= 12) {
                        memcpy(&fseq, buf + 2, 2);
                        fseq = ntohs(fseq);
                        memcpy(&fssrc, buf + 8, 4);
                        fssrc = ntohl(fssrc);
                    }
                    if (r->diag_srtp_fail[side] < 5 ||
                        r->diag_srtp_fail[side] % 200 == 0) {
                        llog(LOG_WARN, "relay", "SRTP RTP unprotect FAIL side=%d rc=%d "
                             "n=%zd pt=%u seq=%u ssrc=0x%08x from=%s:%u first16=[%s]",
                             side, rc, n, (unsigned)(n >= 2 ? (buf[1] & 0x7F) : 0),
                             (unsigned)fseq, fssrc, fipa, (unsigned)fport, hex);
                    }
                    ++r->diag_srtp_fail[side];
                }
                ++r->drops;
                continue;
            }
            n = (ssize_t)slen;
            is_rtcp = pkt_rtcp;
            /*  关键 INFO 日志：确认 unprotect 真的在跑。
             * 之前是 DEBUG 级别，混在海量 TC-GUARD 里看不到。 */

        }

        /*  M1 视频录制 hook —— SRTP unprotect 之后、latch/转发门控之前。
         * 此处 buf 已是明文 RTP：先取 PT 字节做零开销预筛（非 video PT 直接过），
         * 命中该腿完整视频 PT 集合（vid_feed_pt）才 rtp_parse + 喂 H.264 重组器。
         * latch 未就绪 / precondition / direction gate 均不影响录制路径。 */
        if (!is_rtcp && n >= 2 && r->node != NULL &&
            (__atomic_load_n(&r->node->vid_reasm[side], __ATOMIC_ACQUIRE) != NULL ||
             __atomic_load_n(&r->node->rec_xcode[side], __ATOMIC_ACQUIRE) != NULL ||
             __atomic_load_n(&r->node->tap_xcode[side], __ATOMIC_ACQUIRE) != NULL)) {
            uint8_t vpt = (uint8_t)(buf[1] & 0x7F);
            /* ★ P1-14 RCU FIX: double-check —— bridge_confirm 是 reactor 线程
             * 写 vid_feed_pt[] + vid_feed_pt_n[]，本函数 media 线程无锁读。
             * 先 load version（acquire fence），读完数组后再 load 一次。
             * 如果两次 version 不同 → bridge_confirm 在中间改过字段 → 放弃本包
             * 视频录制（转发路径安全，数组 race 只影响录制 hook）。 */
            uint64_t rc_v1 = __atomic_load_n(&r->node->version, __ATOMIC_ACQUIRE);
            /*  用完整视频 PT 集合（vid_feed_pt）而非转发面收窄后的白名单：
             *  浏览器/第三方终端常按自己的 PT 发视频，收窄白名单会把该腿视频
             *  全部挡在抓图/录制之外，表现为“只有单边图”。 */
            if (pt_in_list(vpt, r->node->vid_feed_pt[side],
                           r->node->vid_feed_pt_n[side])) {
                uint64_t rc_v2 = __atomic_load_n(&r->node->version, __ATOMIC_ACQUIRE);
                if (rc_v1 != rc_v2) goto p14_video_restart;  /* 中间态，放弃录制 */
                rtp_pkt_t pkt;
                if (rtp_parse(buf, (size_t)n, &pkt) == NSBC_OK &&
                    pkt.version == 2) {
                    /* H.264 腿：vid_reasm 重组 Annex-B → 单次 acquire load 后统一用本地 vr */
                    vid_reasm_t *vr = __atomic_load_n(&r->node->vid_reasm[side],
                                                      __ATOMIC_ACQUIRE);
                    if (vr != NULL) {
                        vid_reasm_feed(vr,
                                       pkt.payload, pkt.payload_len,
                                       pkt.marker, pkt.seq, pkt.ts,
                                       nsbc_now_ms());

                        /*  P0：vid_reasm 检测到 seq gap / frame_drop → 请求 RTCP PLI
                         *   Chrome SVC WebRTC 只发初始 IDR，丢包后参考链永久断裂 → 花屏。
                         *   发 PLI 请求新关键帧，Chrome 收到后立即发新 IDR → 参考链重置。
                         *   限频：同 side 间隔 ≥ 2 秒才发（避免淹没 RTCP 通道）。 */
                        if (vid_reasm_consume_pli_request(vr)) {
                            /* P2-18：per-relay 限频（原函数级 static 使所有呼叫共用计时） */
                            uint64_t now = nsbc_now_ms();
                            if (now - r->last_pli_ms[side] >= 2000) {
                                r->last_pli_ms[side] = now;
                                uint8_t pli_buf[64];
                                size_t pli_len = 0;
                                /*  Sender SSRC 不能填 0 —— Chrome 会忽略 Sender SSRC=0 的 PLI。
                                 * 用固定魔法值 0x4E534243 ("NSBC") 作为 nsbcd 作为 SFU 的 RTCP SSRC。 */
                                const uint32_t pli_src_ssrc = 0x4E534243;
                                if (video_build_pli(pkt.ssrc, pli_src_ssrc, pli_buf, sizeof(pli_buf), &pli_len) == NSBC_OK) {
                                    uint8_t pli_send[64];
                                    size_t pli_send_len = pli_len;
                                    memcpy(pli_send, pli_buf, pli_len);
                                    if (r->srtp[side]) {
                                        relay_srtp_protect(r, side, pli_send, &pli_send_len, sizeof(pli_send), 1);
                                    }
                                    /* 关键帧请求同样必须走视频 RTCP 端口（见 relay_vrtcp_dst） */
                                    nsbc_sa_t kf_dst;
                                    int kf_fd = -1;
                                    if (relay_vrtcp_dst(r, side, &kf_dst, &kf_fd) == 0) {
                                        ssize_t pret = sendto(kf_fd, pli_send, pli_send_len, MSG_NOSIGNAL,
                                                              (const struct sockaddr *)&kf_dst.ss, kf_dst.len);
                                        llog(LOG_INFO, "relay",
                                             " PLI_SENT side=%d src_ssrc=0x%08x media_ssrc=0x%08x send_len=%zu ret=%zd",
                                             side, pli_src_ssrc, pkt.ssrc, pli_send_len, pret);
                                    }
                                }
                            }
                        }
                    }

                    /*  VP8/VP9/H.265 腿：rec_xcode 定向转码到 H.264；
                     *  重编码 AU 经 au sink（bridge_rec_au_cb）直接落录音，
                     *  因此这里 emit 传 NULL —— 不产出 RTP 包，不影响转发面。 */
                    video_xcode_t *rx = __atomic_load_n(
                        &r->node->rec_xcode[side], __ATOMIC_ACQUIRE);
                    if (rx != NULL) {
                        (void)video_xcode_input(rx, pkt.payload, pkt.payload_len,
                                                pkt.marker, pkt.seq, pkt.ts,
                                                NULL, NULL);
                        if (video_xcode_take_pli(rx))
                            relay_video_request_pli(r, side, pkt.ssrc, 0);
                    }

                    /*  观察实例：源编码 AU → media_bug（抓图）。只解包，
                     *  不改写转发面；与 rec_xcode 并存时各自独立解包。 */
                    video_xcode_t *tx = __atomic_load_n(
                        &r->node->tap_xcode[side], __ATOMIC_ACQUIRE);
                    if (tx != NULL) {
                        (void)video_xcode_input(tx, pkt.payload, pkt.payload_len,
                                                pkt.marker, pkt.seq, pkt.ts,
                                                NULL, NULL);
                        if (video_xcode_take_pli(tx)) {
                            /* 与 vid_reasm 共用 2s 限频，避免关键帧等待期刷 PLI */
                            uint64_t tnow = nsbc_now_ms();
                            if (tnow - r->last_pli_ms[side] >= 2000) {
                                r->last_pli_ms[side] = tnow;
                                relay_video_request_pli(r, side, pkt.ssrc, 0);
                            }
                        }
                    }
                }
            }
        }
        /* ★ P1-14 RCU FIX: version mismatch → bridge_confirm 在录制 hook 中间态
         * 改写了 vid_feed_pt[]/vid_feed_pt_n[]。保守：跳过本包视频录制路径，
         * 转发路径（下一段 srtp drop → latch → precond → dir → send）继续正常走。 */
    p14_video_restart:
        /*  REQ-MEDIA-SEC-005b：srtp_lane 但 srtp 会话还没建立 → 直接 drop。
         * 之前注释说"握手未完的早到媒体当明文处理"——但浏览器发的是加密 SRTP，
         * 不是明文 RTP！RTP/SRTP 头部结构相同（12B + PT/SSRC），rtp_parse() 会恰好
         * 把密文解析成"合法 RTP"，转发到对端 → 对端解不开 → 全丢。
         * DTLS record（cls=2）和 STUN（cls=1）已在上文 PEEK 分支被消费，
         * 能走到这里的 cls==3 只有 SRTP——必须等 DTLS 握手完成才能解密转发。
         *
         *  P0 关键诊断：DTLS ESTABLISHED 前 Chrome 会一直发 SRTP 过来，
         * 但 dtls_server 状态机卡住时所有这些包都被 drop 形成"单向不通"。
         * 这里前 10 次 drop 明确告诉用户 dtls_server 当前 state +
         * 等待时长，grep "SRTP-DROP-BEFORE-DTLS" 即可定位。 */
        if (srtp_lane && !r->srtp[side]) {
            /* P2-1：诊断计数/起点改为线程局部 */
            static _Thread_local int diag_drop_before_dtls[2] = {0};
            static _Thread_local struct timespec diag_dtls_start[2] = {0};
            ++r->drops;
            if (diag_drop_before_dtls[side] < 10) {
                /* 首次记录起点 */
                if (diag_drop_before_dtls[side] == 0) {
                    clock_gettime(CLOCK_MONOTONIC, &diag_dtls_start[side]);
                }
                int dtls_st = ds ? (int)dtls_server_state(ds) : -1;
                struct timespec now;
                clock_gettime(CLOCK_MONOTONIC, &now);
                double wait_ms = (now.tv_sec - diag_dtls_start[side].tv_sec) * 1000.0 +
                                 (now.tv_nsec - diag_dtls_start[side].tv_nsec) / 1e6;
                llog(LOG_WARN, "relay",
                     "SRTP-DROP-BEFORE-DTLS side=%d drops=%d dtls_state=%d "
                     "srtp_sess=NULL wait=%.0fms (Chrome 以为 DTLS connected "
                     "但 SBC dtls_server 没 ESTABLISHED — 检查 DTLS ClientHello "
                     "是否到达 dtls fd=%d)",
                     side, diag_drop_before_dtls[side]++, dtls_st, wait_ms,
                     fd);
            } else if (diag_drop_before_dtls[side] == 10) {
                llog(LOG_ERR, "relay",
                     " FATAL side=%d srtp_lane=%d DTLS never ESTABLISHED "
                     "after %d drops — WebRTC↔SIP 全不通。grep 'DTLS' in logs",
                     side, srtp_lane, diag_drop_before_dtls[side]);
                ++diag_drop_before_dtls[side];  /* 停打 */
            }
            continue;
        }

        /* #3 latch/comedia 前置最低合法性过滤：只让 V=2 的 RTP/RTCP 参与
         * peer mismatch / comedia 学习，非 RTP 垃圾包直接丢弃，防单包劫持 latch。
         * 正常 RTP 首包（V=2、≥12B）与 STUN（前文已消费）均不受影响。 */
        if (n < 4 || (buf[0] & 0xC0) != 0x80 || (!is_rtcp && n < 12)) {
            ++r->drops;
            continue;
        }

        /*  本包是否来自视频专用 socket（RTP 或 RTCP）。
         *  必须把 fd_vrtcp 也算进来：否则视频 RTCP 的源端口会被当作
         *  audio comedia 学习，把 audio 的发送目标改到 A 的视频端口。 */
        const int vid_fd = (fd == r->fd_vrtp[side] || fd == r->fd_vrtcp[side]);
        /*  视频包校验视频 peer，音频包校验音频 peer —— 两套地址互不干扰。 */
        const nsbc_sa_t *cur_peer = vid_fd ? &r->vpeer[side] : &r->peer[side];
        int *cur_have = vid_fd ? &r->vhave_peer[side] : &r->have_peer[side];
        if (*cur_have && !nsbc_sa_eq_addr(&src, cur_peer)) {
            /*  P0 修复：第一次 peer mismatch drop 后立即清 have_peer。
             * 原代码：have_peer[side] 是 SDP 预设的旧地址，NAT 后分机真实源不同，
             * 每次收到都触发 mismatch drop，永远走不到下面的 comedia 学习。
             * 清 have_peer 后，后续包跳过 mismatch 检查直接进入 comedia 学习。 */
            /* P2-1：诊断计数改为线程局部 */
            static _Thread_local int diag_mismatch[4] = {0};  /* 2 side × (rtp+rtcp) */
            int slot = side * 2 + is_rtcp;
            if (diag_mismatch[slot] < 5) {
                char ipa[INET6_ADDRSTRLEN] = {0}, ppa[INET6_ADDRSTRLEN] = {0};
                uint16_t sp = 0, pp = 0;
                if (src.ss.ss_family == AF_INET) {
                    inet_ntop(AF_INET, &((struct sockaddr_in *)&src)->sin_addr,
                              ipa, sizeof(ipa));
                    sp = ntohs(((struct sockaddr_in *)&src)->sin_port);
                }
                if (cur_peer->ss.ss_family == AF_INET) {
                    inet_ntop(AF_INET, &((struct sockaddr_in *)cur_peer)->sin_addr,
                              ppa, sizeof(ppa));
                    pp = ntohs(((struct sockaddr_in *)cur_peer)->sin_port);
                }
                llog(LOG_WARN, "relay",
                     "PEER-MISMATCH side=%d vid=%d drop#%d have_peer=1 "
                     "src=%s:%u peer(SDP)=%s:%u → CLEAR have_peer + 立即 comedia 学习",
                     side, vid_fd, diag_mismatch[slot]++, ipa, sp, ppa, pp);
            }
            *cur_have = 0;  /*  立即清！让下次包走 comedia */
            /*  ★ 只清 have_peer 不够：必须立刻用本包真实源做 comedia 学习。
             *  bridge_send_raw（AI / IVR 注入方向）选 dst 的顺序是
             *    latched[side] → have_peer[side] → NULL
             *  清掉 have_peer 而 latched 仍为 0 时 dst=NULL → 返回 -ENODEV，
             *  表现为"AI 放音第一帧发出后，后续整段 RTP 全部被丢弃"。
             *  主叫侧静默（没有后续上行包）时永远学不回来 → AI 完全没声音。
             *  音频/视频 RTP 各自 latch；RTCP 源端口是 RTP+1，禁止学习。 */
            if (!is_rtcp) {
                if (vid_fd) {
                    r->vlatch[side] = src;
                    r->vlatched[side] = 1;
                } else {
                    r->latch[side] = src;
                    r->latched[side] = 1;
                    __atomic_store_n(&r->d_latched[side], 1, __ATOMIC_RELEASE);
                }
            }
            ++r->drops;
            continue;
        }
        /* === REQ-NAT-001 comedia 学习（FreeSWITCH comedia=on 等效）===
         * NAT 场景：SDP c= 是私网地址，但 recvfrom 拿到真实公网 src。
         * 旧逻辑：set_peer 预设 latch=SDP 地址后，latched=1 → 不再更新 → NAT 后分机 RTP 被判 mismatch DROP。
         * 新逻辑：每次收到 RTP 都学习最新 src 覆盖 latch，允许 NAT 穿透。
         *         Latched 首次设 1（OAM 视角 gate_open=1）；后续每次更新实际地址。
         *         对称 NAT 场景 src 每次都变（不可能命中同一端口）——这种场景本项目依赖 STUN/ICE
         *         （WebRTC 已覆盖），非 WebRTC 的对称 NAT 需用户侧 STUN 辅助。
         *
         *  P0 关键修复：comedia 学习到真实源地址后，必须清除 have_peer[side]！
         * 根因：answer_hook/offer_hook 会 set_peer_a/set_peer_b 把 have_peer[side]=1
         * 设为 SDP 里的 c=/m= 地址。但 NAT 后分机的真实 RTP 源完全不同。
         * 旧代码在 comedia 学习后只更新 latch[side]，但 have_peer[side] 保持为旧地址，
         * 导致 line 545 的 peer addr mismatch 检查：
         *   if (have_peer[side] && !sa_eq(src, peer[side])) → 每次收到 NAT 后的 RTP 都 drop！
         * 清除 have_peer 后，peer addr mismatch 检查恒为假，comedia 学到的真实
         * latch[side] 就成为唯一可信的源地址。 */
        /*  明文腿视频走独立 socket：迟到/首包学习必须与 audio 分开，
         *  否则视频源端口会覆盖 audio 的目标端口。
         *  且只从视频 RTP 学习：视频 RTCP 的源端口是 video+1，
         *  用它当发送目标会把 RTP 发错端口。
         *  ★ 音频同理（2026-11-22 现场日志）：对端 audio RTCP 源端口是
         *  RTP+1（实测出向语音被打到 139.226.66.211:13193，而 RTP 端口是
         *  13192）。一旦用 RTCP 源更新 audio latch，接下来所有出向语音都会
         *  发到对端的 RTCP 端口被整段丢弃——表现为"能听到但对端声音断续/
         *  偏小"。音频 latch 只允许 RTP 学习。 */
        if (vid_fd) {
            /*  视频 RTCP 源单独学习：PLI/SR/RR 要回送明文腿的 RTCP 端口，
             *  不能复用 RTP 的 vlatch（那是 RTP 目标），也不能反过来用
             *  RTCP 源覆盖 vlatch。 */
            if (is_rtcp && fd == r->fd_vrtcp[side] &&
                (!r->vrlatched[side] ||
                 !nsbc_sa_eq(&src, &r->vrlatch[side]))) {
                r->vrlatch[side] = src;
                r->vrlatched[side] = 1;
            }
            if (!is_rtcp &&
                (!r->vlatched[side] || !nsbc_sa_eq(&src, &r->vlatch[side]))) {
                r->vlatch[side] = src;
                r->vlatched[side] = 1;
                /*  视频目标地址变化（首次 comedia 学习，或端口漂移）：
                 *  之前发到旧地址（SDP peer 或旧端口）的视频包——尤其是
                 *  关键帧——很可能已丢失。linphone 又从不发 PLI/FIR
                 *  （现场日志 RTCP_FB=0），只能干等 Chrome 周期关键帧，
                 *  实测要 50s 才出图。这里主动向视频源腿请求关键帧，
                 *  把出图时间压到 1~2s。
                 *  vid_ssrc[other] 可能尚未记录（源腿还没发过视频），
                 *  此时 vssrc=0 直接跳过，安全。 */
                uint32_t vssrc =
                    __atomic_load_n(&r->vid_ssrc[side ^ 1], __ATOMIC_RELAXED);
                if (vssrc) {
                    llog(LOG_NOTICE, "relay",
                         " VIDEO_LATCH_CHANGE side=%d → 请求源腿关键帧 ssrc=0x%08x",
                         side, vssrc);
                    relay_video_request_pli(r, side ^ 1, vssrc, 1);
                }
                llog(LOG_DEBUG, "relay",
                     " LATCH video side=%d latched[0]=%d latched[1]=%d",
                     side, r->vlatched[0], r->vlatched[1]);
            }
        } else if (!is_rtcp && !r->latched[side]) {
            /* 首次：锁定 latch，标志 relay "已就绪" */
            r->latch[side] = src;
            r->latched[side] = 1;
            r->have_peer[side] = 0;  /* comedia 覆盖 SDP 预设地址 */
            __atomic_store_n(&r->d_latched[side], 1, __ATOMIC_RELEASE);
            llog(LOG_DEBUG, "relay", " LATCH side=%d by RTP src_fam=%d latched[0]=%d latched[1]=%d",
                 side, src.ss.ss_family, r->latched[0], r->latched[1]);
        } else if (!is_rtcp && !nsbc_sa_eq(&src, &r->latch[side])) {
            /* comedia：真实 RTP 源变化（NAT 穿透）→ 覆盖 latch，不丢弃
             * 非对称 NAT：首次 RTP 即从 NAT 后真实地址到达 → 覆盖 SDP 预设私网地址
             * 对称 NAT：src 每次都变 — 此处会反复覆盖，发回最新 src（尽力而为）
             *  关键：变化也清 have_peer，避免 stale peer 地址导致 mismatch drop */
            llog(LOG_DEBUG, "relay", "comedia learn side=%d latch updated", side);
            r->latch[side] = src;
            r->have_peer[side] = 0;  /*  同样清除 */
        }

        int other = side ^ 1;
        /*  转发路径标记（诊断用）：
         *    transcode  = 做了编解码转换（音频 G.729↔PCMA、视频 VP8↔H264）
         *    rtp-relay  = 纯 RTP 中继/透传（含 PT rewrite——只改 RTP 头
         *                 PT 字节，不做 PCM/像素往返，仍算中继）。 */
        const char *path = "rtp-relay";
        /*  RTCP PLI/FIR 翻译：对端 PLI/FIR 里的 media SSRC 是 SBC 出向后
         *  重写过的值，视频源端不认识 → 原样转发拿不到关键帧，
         *  解码端只能等周期关键帧（表现为"视频第一帧很慢/久不出图"）。
         *  这里用本侧记录的真实源 SSRC 重新生成一条 PLI 发给源腿；
         *  原始 RTCP 仍照常转发，不改变既有行为。
         *  FMT=1 是 PLI、FMT=4 是 FIR（linphone 出图前常发 FIR），
         *  两者都统一翻译成 PLI——源端（Chrome/linphone）都认 PLI。 */
        if (is_rtcp && n >= 8) {
            size_t roff = 0;
            while (roff + 8 <= (size_t)n) {
                uint8_t rpt = buf[roff + 1];
                uint8_t rfmt = (uint8_t)(buf[roff] & 0x1Fu);
                size_t rlen = (((size_t)buf[roff + 2] << 8) |
                               (size_t)buf[roff + 3]) + 1;
                rlen *= 4;
                if (rpt == 206 && (rfmt == 1 || rfmt == 4)) { /* PSFB PLI/FIR */
                    /*  两侧 relay 回调可能在不同 reactor 线程，vid_ssrc
                     *  用原子读避免跨线程读到撕裂值。 */
                    uint32_t vssrc =
                        __atomic_load_n(&r->vid_ssrc[other], __ATOMIC_RELAXED);
                    llog(LOG_NOTICE, "relay",
                         " RTCP_FB side=%d→%d fmt=%u(%s) src_ssrc=0x%08x %s",
                         side, other, rfmt,
                         rfmt == 1 ? "PLI" : "FIR", vssrc,
                         vssrc ? "→ 重新生成 PLI 发给源腿"
                               : "（vid_ssrc 未记录，无法翻译）");
                    if (vssrc)
                        relay_video_request_pli(r, other, vssrc, 0);
                    break;
                }
                if (rlen < 4 || roff + rlen > (size_t)n) break;
                roff += rlen;
            }
        }
        /* REQ-ORIGINATE-003 &echo：环回模式把包发回同一侧（side→side）。
         * 其余 latch 检查、peer 选择、sendto fd 下标全部复用 other 变量
         * —— 不引入新变量、不分支，零额外热路径开销。 */
        if (r->echo_mode)
            other = side;
        /* REQ-NAT-001 comedia：对侧是否就绪看 latched OR have_peer
         * （have_peer 来自 SDP，可公网直达；latched 来自 comedia 学习）。
         *  只有对侧也是明文腿（有独立视频 socket）时才查视频 latch/peer；
         *  WebRTC 腿没有视频通道，视频与音频共用地址，必须回退到 audio
         *  就绪状态，否则 A→B 视频会被永久判"对侧未就绪"丢弃。 */
        const int other_ready =
            (vid_fd && r->fd_vrtp[other] >= 0)
                ? (r->vlatched[other] || r->vhave_peer[other])
                : (r->latched[other] || r->have_peer[other]);
        if (!other_ready) {
            /* 对侧尚未就绪：丢弃早期突发 */
            if ((r->drops + r->pkts) % 100 == 0) {
                llog(LOG_DEBUG, "relay", " DROP other latch not ready "
                     "side=%d other=%d latched[0]=%d latched[1]=%d have_peer[0]=%d have_peer[1]=%d",
                     side, other,
                     r->latched[0], r->latched[1],
                     r->have_peer[0], r->have_peer[1]);
            }
            ++r->drops;
            continue;
        }

        /*  RFC 3312 Precondition 前提条件门控：
         * offer_hook 解析 offer SDP 置 precond_active=1，
         * answer_hook 解析 answer SDP 置 precond_met=1。
         * active 但未 met → 所有 RTP/RTCP 丢包（gate=LOCKED）。 */
        if (r->node && r->node->precond_active && !r->node->precond_met) {
            ++r->drops;
            continue;
        }

        /*  re-INVITE media_update 方向门控：
         * side X 发来的 RTP，只有 dir[X] 表明 X 可以发送时才放行。
         * SENDONLY(3)=只能发不能收 → 能发 RTP → 允许
         * SENDRECV(2)=收发均可 → 能发 → 允许
         * RECVONLY(4)=只能收不能发 → 不能发 RTP → 丢
         * INACTIVE(5)=hold → 丢 */
        if (r->node) {
            sdp_dir_t d = r->node->dir[side];
            if (d == SDP_DIR_INACTIVE || d == SDP_DIR_RECVONLY) {
                ++r->drops;
                continue;
            }
        }

        /* REQ-MEDIA-BUG-001：BUG_RAW_RTP + BUG_RTCP_MIRROR 原始帧投递
         * 所有经 relay 的 RTP/RTCP 帧，在 SSRC 重写 + 转发 之前捕获。
         * src=latch[side]（真实源地址），dst=peer/latch[other]（对端地址）。
         * IPv4 仅（P0），IPv6 填 0；地址提取一次，RTP/RTCP 分支共用。 */
        /* === REQ-NAT-001 comedia：对侧目标地址选择 ===
         * 优先 latched[other]（comedia 学到的真实 RTP 源，NAT 后可达），
         * fallback 到 have_peer[other]（SDP 预设地址，公网直达场景）。 */
        const nsbc_sa_t *dst_hint = r->latched[other]
                                    ? &r->latch[other]
                                    : (r->have_peer[other]
                                       ? &r->peer[other]
                                       : &r->latch[other]);
        uint32_t s_ip = 0, d_ip = 0;
        uint16_t s_port = 0, d_port = 0;
        if (src.ss.ss_family == AF_INET) {
            struct sockaddr_in *sin = (struct sockaddr_in *)&src.ss;
            s_ip = sin->sin_addr.s_addr;
        }
        if (dst_hint->ss.ss_family == AF_INET) {
            struct sockaddr_in *sin = (struct sockaddr_in *)&dst_hint->ss;
            d_ip = sin->sin_addr.s_addr;
        }

        if (!is_rtcp && r->node && r->node->call) {
            static __thread int mb_cnt = 0;
            if (mb_cnt++ < 5 || mb_cnt % 1000 == 0)
                llog(LOG_DEBUG, "relay", "MEDIA_BUG_DISPATCH side=%d call=%p n=%zu",
                     side, r->node->call, (size_t)n);
            media_bug_dispatch_rtp_raw(r->node->call, side,
                buf, (size_t)n, s_ip, s_port, d_ip, d_port);
        } else {
            static __thread int mb_skip = 0;
            if (mb_skip++ < 5)
                llog(LOG_WARN, "relay", "MEDIA_BUG_SKIP is_rtcp=%d node=%p call=%p",
                     is_rtcp, (void*)r->node,
                     r->node ? (void*)r->node->call : NULL);
        }

        if (!is_rtcp) {
            rtp_pkt_t pkt;
            if (rtp_parse(buf, (size_t)n, &pkt) != NSBC_OK ||
                pkt.version != 2) {
                ++r->drops;
                continue;
            }
            /*  会议腿视频 tap：conf_engine_attach 打开后才走这里。
             *  只挑动态 PT（>=96）：会议视频一律动态 PT，音频 G.711/G.722
             *  不进入该分支，热路径只多读一个字节 + 一次比较。 */
            if (r->node && r->node->conf_video && pkt.pt >= 96 &&
                r->node->call)
                conf_engine_video_in(r->node->call, side, buf, (size_t)n);
            /*  REQ-VQ-001：RTP seq-gap 丢包计数——按 SSRC 分槽
             * 多 SSRC（audio + rejected video 交替）不再互相污染。
             * relay_cb 单线程写 primed/ssrc/last_seq（无原子），
             * expected/lost 用 __atomic_fetch_add（OAM view 无锁 __atomic_load_n 读）。 */
            {
                seq_track_t *st = NULL;
                for (int i = 0; i < SEQ_SLOTS; ++i) {
                    if (r->seq[side][i].primed &&
                        r->seq[side][i].ssrc == pkt.ssrc) {
                        st = &r->seq[side][i];
                        break;
                    }
                }
                if (!st) {
                    for (int i = 0; i < SEQ_SLOTS; ++i) {
                        if (!r->seq[side][i].primed) {
                            st = &r->seq[side][i];
                            st->primed    = 1;
                            st->ssrc      = pkt.ssrc;
                            st->last_seq  = pkt.seq;
                            __atomic_store_n(&st->expected, 1u, __ATOMIC_RELEASE);
                            __atomic_store_n(&st->lost,     0u, __ATOMIC_RELEASE);
                            break;
                        }
                    }
                }
                if (st) {
                    int16_t diff = (int16_t)(pkt.seq - st->last_seq);
                    if (diff > 0) {
                        __atomic_fetch_add(&st->expected, (uint32_t)diff,
                                           __ATOMIC_RELAXED);
                        if (diff > 1)
                            __atomic_fetch_add(&st->lost, (uint32_t)(diff - 1),
                                               __ATOMIC_RELAXED);
                        st->last_seq = pkt.seq;
                    }
                }
            }
            src_decision_t dc = ssrc_policy_on_rtp(
                &r->pol[side], pkt.ssrc, (uint8_t)pkt.pt, now_ms);
            if (dc == SRC_DEC_DROP) {
                /*  诊断日志：ssrc_policy 丢弃了这个 SSRC。
                 * 如果大量出现 pt=96-127（视频 PT 范围），说明 ssrc_policy 默认策略
                 * 只认第一个到达的 SSRC（音频），后到的视频 SSRC 全被 drop。 */
                static __thread int drop_log_burst = 0;
                if (drop_log_burst < 50 || ++drop_log_burst % 1000 == 0) {
                    llog(LOG_DEBUG, "relay",
                         "SSRC_DROP side=%d ssrc=%08x pt=%u total_drops=%u",
                         side, pkt.ssrc, (unsigned)pkt.pt, (unsigned)r->drops);
                }
                ++r->drops;
                /*  REQ-REC-009：被 ssrc_policy 丢弃的 G.711 音频包也要喂录音。
                 * 录音是旁路采集，不该被转发面门控截断（与视频 vid_reasm hook
                 * 放在门控之前同理）。WebRTC 断线重连/换设备会换 SSRC —— policy
                 * 未学习新源期间丢的包，之前直接导致"这边说话声没录上"。
                 * 只放行静态 G.711 PT（0/8）：rec_feed_raw 只解 G.711；
                 * 动态 PT 的解码依赖后级 transcode，被丢的包没有后级。
                 * 转发与录音互斥（这里喂完就 continue，不会双重写）。 */
                /*  2026-11-17 修复：SSRC_DROP 也要喂动态 rec_hooks 链表（ai_dialog）。
                 * 之前只喂了 cfg.rec_feed_fn 主槽，动态 hook 完全漏掉。 */
                if (r->m->cfg.rec_feed_fn && r->node && r->node->call &&
                    ((uint8_t)pkt.pt == 0 || (uint8_t)pkt.pt == 8)) {
                    r->m->cfg.rec_feed_fn(r->m->cfg.rec_feed_ud,
                                          r->node->call,
                                          pkt.payload, pkt.payload_len,
                                          side, (int)pkt.pt);
                }
                /*  动态 hooks（ai_dialog）：SSRC 被 drop 但 G.711 音频仍然喂 */
                if ((uint8_t)pkt.pt == 0 || (uint8_t)pkt.pt == 8) {
                    /* P2-4：原子计数为 0 时零锁跳过；>0 走原持锁引用计数逻辑 */
                    void *hhead = __atomic_load_n(&g_rec_hook_cnt, __ATOMIC_ACQUIRE) > 0
                        ? __atomic_load_n(&r->m->rec_hooks, __ATOMIC_ACQUIRE) : NULL;
                    if (hhead) {
                        static __thread int dh_cnt = 0;
                        if (dh_cnt++ < 3)
                            llog(LOG_DEBUG, "relay", "SSRC_DROP_REC_HOOK m=%p hooks=%p side=%d pt=%u len=%zu",
                                 (void *)r->m, hhead, side, (unsigned)pkt.pt, pkt.payload_len);
                        mb_rec_hook_t *local[MB_REC_HOOK_MAX];
                        int nh = 0;
                        pthread_mutex_lock(&r->m->rec_hook_lock);
                        /* 必须在锁内重新读链表头：锁外的 hhead 只是“是否为空”的提示，
                         * 期间注销方可能已摘链并 free 节点，直接遍历 hhead 会 UAF。 */
                        for (mb_rec_hook_t *h =
                                 __atomic_load_n(&r->m->rec_hooks, __ATOMIC_RELAXED);
                             h && nh < MB_REC_HOOK_MAX; h = h->next) {
                            __atomic_add_fetch(&h->refs, 1, __ATOMIC_RELAXED);
                            local[nh++] = h;
                        }
                        pthread_mutex_unlock(&r->m->rec_hook_lock);
                        ++rec_hook_dispatch_depth;
                        for (int hi = 0; hi < nh; ++hi)
                            local[hi]->fn(local[hi]->ud,
                                          r->node ? r->node->call : NULL,
                                          pkt.payload, pkt.payload_len,
                                          side, (int)pkt.pt);
                        --rec_hook_dispatch_depth;
                        /* P1-2：引用计数原子回退；仅当确有注销等待者时才加锁唤醒。
                         * 用 SEQ_CST 与注销侧构成 Dekker 配对，避免弱内存序下漏唤醒。 */
                        if (nh > 0) {
                            int wake = 0;
                            for (int hi = 0; hi < nh; ++hi) {
                                if (__atomic_sub_fetch(&local[hi]->refs, 1,
                                                       __ATOMIC_SEQ_CST) == 0 &&
                                    __atomic_load_n(&r->m->rec_hook_waiters,
                                                    __ATOMIC_SEQ_CST) > 0)
                                    wake = 1;
                            }
                            if (wake) {
                                pthread_mutex_lock(&r->m->rec_hook_lock);
                                pthread_cond_broadcast(&r->m->rec_hook_cond);
                                pthread_mutex_unlock(&r->m->rec_hook_lock);
                            }
                        }
                    }
                }
                continue;
            }

            /*  DTMF RFC4733：本侧 telephone-event PT。仅被本地 IVR/会议实际消费时才截获；
             * 无本地消费者（普通呼叫）透传给对端（下游 peer_event_pt 会做 TE PT 映射）。
             * 位置：SSRC policy 之后（过了合法性校验），PT rewrite/transcode 之前。 */
            uint8_t dtmf_pt = r->node
                ? __atomic_load_n(&r->node->dtmf_pt[side], __ATOMIC_ACQUIRE) : 0;
            if (r->node && dtmf_pt &&
                (uint8_t)pkt.pt == dtmf_pt &&
                (int)pkt.payload_len >= 4) {  /* RFC4733 最少 4 字节 payload */
                int dtmf_consumed = 0;
                rtp_dtmf_t d;
                if (rtp_parse_dtmf(pkt.payload, pkt.payload_len, &d) == NSBC_OK) {
                    dtmf_rx_t *dx = (dtmf_rx_t *)__atomic_load_n(
                        &r->node->dtmf_rx[side], __ATOMIC_ACQUIRE);
                    dtmf_event_t ev;
                    if (dx && dtmf_rx_on_rfc4733(dx, &d, &ev) == 1) {
                        /* dtmf_rx 去重通过（首个 end-of-event 包或状态转移）→ 喂 IVR */
                        b2b_call_t *call = (b2b_call_t *)r->node->call;
                        if (call && b2b_call_is_alive(call)) {
                            /* 消费标志存栈上：回调内可能重入 call_destroy → bridge_release_call
                             * → rtp_relay_stop。返回后只读局部变量，不碰可能已释放的 call。 */
                            if (call->conf_room[0]) {
                                /* 会议主持人指令：*1 静音 / *3 锁房 / *4 录音 */
                                dtmf_consumed = 1;
                                (void)conf_engine_dtmf(call, ev.digit);
                            } else if (call->ivr_sess) {
                                /* 统一走 IVR glue：状态机 + 终态动作（转接/挂机）+ 会话回收 */
                                dtmf_consumed = 1;
                                int rc = ivr_glue_on_dtmf(call, ev.digit);
                                static __thread int di_cnt = 0;
                                ++di_cnt;
                                if (di_cnt < 20 || di_cnt % 500 == 0)
                                    llog(LOG_INFO, "dtmf",
                                         "DTMF rx side=%d digit='%c' ivr_rc=%d call=%p",
                                         side, ev.digit, rc, call);
                            }
                        }
                    }
                }
                if (dtmf_consumed)
                    continue;  /* 本地 IVR/会议已消费，不重复发给对端 */
            }

            /*  视频转码（VP9↔H264）：本腿视频 PT 且已规划 video_xcode。
             *  完全独立于音频转码器——video PT 永不进入 transcode_sess。
             *  收齐完整帧后解码/重编码，按 mtu 分片发往对侧。 */
            if (r->node) {
                video_xcode_t *vx = __atomic_load_n(&r->node->vxcode[side],
                                                    __ATOMIC_ACQUIRE);
                int is_vpt = (uint8_t)pkt.pt != dtmf_pt &&
                             r->node->video_pt_allowed_count[side] > 0 &&
                             pt_in_list((uint8_t)pkt.pt,
                                        r->node->video_pt_allowed[side],
                                        r->node->video_pt_allowed_count[side]);
                /*  记录入向视频的原始 SSRC（SSRC 重写前），供 PLI 翻译：
                 *  对端 PLI 引用的是 SBC 出向改写后的 SSRC，源端不认。
                 *  WebRTC 腿视频与音频共用 socket（vid_fd=0），且浏览器常
                 *  按自己的 PT（如 96）发视频而不是信令里的 97，is_vpt 也
                 *  不成立——需用"动态 PT + 大 payload"兜底识别，否则
                 *  vid_ssrc[1] 恒为 0，A→B 的 PLI 无法翻译。 */
                const int looks_video =
                    is_vpt || vid_fd ||
                    (r->node->neg_v_valid && pkt.pt >= 96 &&
                     pkt.pt != r->node->dtmf_pt[side] &&
                     pkt.payload_len > 200);
                if (looks_video && pkt.pt < 128) {
                    __atomic_store_n(&r->vid_ssrc[side], pkt.ssrc,
                                     __ATOMIC_RELAXED);
                    /* §3.4 snapshot 请求的关键帧：由媒体线程发送 PLI，
                     * 与 SRTP/发送路径同线程，避免跨线程使用 SRTP 会话。 */
                    if (__atomic_exchange_n(&r->pli_req[side], 0,
                                            __ATOMIC_ACQ_REL)) {
                        relay_video_request_pli(r, side, pkt.ssrc, 1);
                    }
                    /*  视频 seq 缺口 → 代接收端向源腿补发 PLI。
                     *  Linphone 不发 PLI/FIR，WebRTC 源端又只在收到 PLI 时
                     *  重出 IDR；中继链路丢包后接收端参考帧链断裂，画面就
                     *  永久定格（本抓包：11.2s 起 10 处缺口，SBC→Linphone
                     *  之后再无任何关键帧）。检测到缺口立刻要一帧 IDR。
                     *  只更新前向 seq（负 diff 视为乱序，不改基线）；
                     *  SSRC 变化视为换源，重新同步。 */
                    if (r->vgap_primed[side] &&
                        r->vgap_ssrc[side] == pkt.ssrc) {
                        int16_t vd = (int16_t)(pkt.seq - r->vgap_last_seq[side]);
                        if (vd > 0) {
                            if (vd > 1) {
                                uint64_t vnow = nsbc_now_ms();
                                if (vnow - r->vgap_pli_ms[side] >= 2000) {
                                    r->vgap_pli_ms[side] = vnow;
                                    if (r->diag_vgap[side] < 10 ||
                                        r->diag_vgap[side] % 100 == 0)
                                        llog(LOG_NOTICE, "relay",
                                             "VIDEO_GAP side=%d ssrc=0x%08x "
                                             "lost=%d → 代接收端请求关键帧(n=%u)",
                                             side, pkt.ssrc, (int)(vd - 1),
                                             r->diag_vgap[side] + 1);
                                    ++r->diag_vgap[side];
                                    relay_video_request_pli(r, side, pkt.ssrc, 0);
                                }
                            }
                            r->vgap_last_seq[side] = pkt.seq;
                        }
                    } else {
                        r->vgap_primed[side] = 1;
                        r->vgap_ssrc[side] = pkt.ssrc;
                        r->vgap_last_seq[side] = pkt.seq;
                    }
                }
                /*  视频流起始主动向源腿要一次关键帧：bridge_confirm 之前的
                 *  I 帧没有 latch/计划会被丢弃，而 VP8/H264 若首帧不是 I 帧
                 *  就永远黑屏（Linphone 显示 no video，浏览器也不会自发重发
                 *  I 帧）。限频 500ms，每侧最多 2 次，代价仅一个 RTCP PSFB。 */
                if (looks_video && r->node->neg_v_valid &&
                    r->diag_vkf[side] < 2) {
                    ++r->diag_vkf[side];
                    llog(LOG_INFO, "relay",
                         "VIDEO_KF_REQ side=%d pt=%u ssrc=0x%08x（首包主动请求关键帧）",
                         side, (unsigned)pkt.pt, pkt.ssrc);
                    relay_video_request_pli(r, side, pkt.ssrc, 0);
                }
                /*  视频载荷指纹：每侧前 3 包打印首 8 字节。
                 *  信令里的 codec 名不可全信（客户端会改写 answer 文本），
                 *  用载荷首字节区分 H.264（bit6=1，单 NAL/FU-A/STAP-A 的
                 *  NRI 位）与 VP8（bit6 恒 0，描述符 R 位保留为 0）。 */
                if (looks_video && pkt.payload_len >= 8 &&
                    r->diag_vsniff[side] < 3) {
                    const uint8_t *pp = pkt.payload;
                    char hx[3 * 8 + 1];
                    int hp = 0;
                    for (size_t hi = 0; hi < 8; ++hi)
                        hp += snprintf(hx + (size_t)hp,
                                       sizeof(hx) - (size_t)hp,
                                       "%02x", pp[hi]);
                    llog(LOG_NOTICE, "relay",
                         "VIDEO_SNIFF side=%d pt=%u len=%zu hex=%s guess=%s",
                         side, (unsigned)pkt.pt, pkt.payload_len, hx,
                         (pp[0] & 0x40) ? "H264" : "VP8/other");
                    ++r->diag_vsniff[side];
                }
                if (!is_vpt && r->node->neg_v_valid && pkt.pt >= 96 &&
                    pkt.pt != r->node->dtmf_pt[side] && pkt.payload_len > 200 &&
                    !pt_in_list((uint8_t)pkt.pt, r->node->audio_pt[side],
                                r->node->audio_n[side])) {
                    /*  信令协商的视频 PT 与实际发送 PT 不一致。以前只做诊断、
                     *  继续往下走"原样转发"：但此时该 PT 不在目标腿的视频表里，
                     *  out_vid=0，包会按音频流发到目标腿的音频端口（或音频 latch），
                     *  对端按未协商 PT 丢弃，同时还污染音频流。
                     *  改为直接丢弃：等对端按当前 SDP 的 PT 重发。
                     *  （正常协商下 video_pt_allowed 与对端 answer 一致，不会命中这里。） */
                    if (r->diag_vrx_nox[side] < 3 ||
                        r->diag_vrx_nox[side] % 500 == 0)
                        llog(LOG_WARN, "relay",
                             "VIDEO_PT_MISMATCH side=%d pt=%u len=%zu "
                             "allowed_count=%d（信令与实际 PT 不一致，丢弃）",
                             side, (unsigned)pkt.pt, pkt.payload_len,
                             r->node->video_pt_allowed_count[side]);
                    ++r->diag_vrx_nox[side];
                    if (r->diag_vdrop[side] < 3 || r->diag_vdrop[side] % 500 == 0)
                        llog(LOG_WARN, "relay",
                             "VIDEO_PT_DROP side=%d pt=%u len=%zu ssrc=0x%08x "
                             "（未协商的视频 PT，不落到音频路径）",
                             side, (unsigned)pkt.pt, pkt.payload_len, pkt.ssrc);
                    ++r->diag_vdrop[side];
                    continue;
                }
                if (vx && is_vpt) {
                    if (r->diag_vrx[side] < 5 || r->diag_vrx[side] % 500 == 0)
                        llog(LOG_INFO, "relay",
                             "VIDEO_RX side=%d pt=%u len=%zu marker=%d ts=%u",
                             side, (unsigned)pkt.pt, pkt.payload_len,
                             pkt.marker, (unsigned)pkt.ts);
                    ++r->diag_vrx[side];
                    relay_video_ctx_t vc;
                    vc.r = r;
                    vc.side = side;
                    vc.other = other;
                    (void)video_xcode_input(vx, pkt.payload, pkt.payload_len,
                                            pkt.marker, pkt.seq, pkt.ts,
                                            relay_video_emit, &vc);
                    if (video_xcode_take_pli(vx))
                        relay_video_request_pli(r, side, pkt.ssrc, 0);
                    ++r->pkts;
                    continue;
                }
            }

            /*  诊断（不丢包）：本腿 audio PT 既不在协商集合、也不是
             *  DTMF / 视频 PT，且没走下面任何 PT-rewrite / 转码分支 →
             *  原样转发会让对端收到未协商的 PT（对端通常直接丢弃 = 静音）。
             *  典型场景：信令协商 PCMA(8)，浏览器实际发 PCMU(0)，
             *  按 PCMA 建的转码器永远不命中。 */
            if (r->node && r->node->audio_n[side] > 0 &&
                pkt.pt != r->node->dtmf_pt[side] &&
                !pt_in_list((uint8_t)pkt.pt, r->node->audio_pt[side],
                            r->node->audio_n[side]) &&
                !pt_in_list((uint8_t)pkt.pt, r->node->video_pt_allowed[side],
                            r->node->video_pt_allowed_count[side])) {
                int *bad = &r->node->audio_badpt_diag[side];
                if (*bad < 3 || (*bad % 500) == 0) {
                    llog(LOG_WARN, "relay",
                         "AUDIO_PT_UNNEGOTIATED side=%d pt=%u len=%zu "
                         "ssrc=0x%08x negotiated_n=%d pt0=%u pt1=%u "
                         "— 信令与媒体不一致，已原样转发",
                         side, (unsigned)pkt.pt, pkt.payload_len, pkt.ssrc,
                         r->node->audio_n[side],
                         (unsigned)r->node->audio_pt[side][0],
                         (unsigned)r->node->audio_pt[side][1]);
                }
                ++(*bad);
            }

            /*  视频同 codec 不同 PT：只改 RTP header PT 字节（不转码）。 */
            if (r->node && r->node->video_rewrite_active[side] &&
                (uint8_t)pkt.pt == r->node->video_rewrite_src_pt[side]) {
                uint8_t vnew = r->node->video_rewrite_dst_pt[side];
                buf[1] = (uint8_t)((buf[1] & 0x80) | (vnew & 0x7F));
                pkt.pt = vnew;
            }

            /*  PT rewrite fast-path：同 codec 不同 PT
             * 例：WebRTC G729 PT=96 → SIP G729 PT=18
             * 只改 RTP header PT 字节，payload 不动，零开销。 */
            if (r->node && r->node->pt_rewrite_active[side] &&
                (uint8_t)pkt.pt == r->node->pt_rewrite[side].src_pt) {
                uint8_t new_pt = r->node->pt_rewrite[side].dst_pt;
                buf[1] = (buf[1] & 0x80) | (new_pt & 0x7F);
                pkt.pt = new_pt;
            }
            /*  旁路载荷直转（§2.2）：CN/red/rtx 等 is_event payload 不进入
             *  PCM 转码器，只按目标腿协商的 PT 重写后转发。telephone-event
             *  已在上方 DTMF 分支消费，不会到这里。 */
            if (r->node) {
                uint8_t ept = peer_event_pt(r->node, side, (int)pkt.pt);
                if (ept != 0xFF && ept != (uint8_t)pkt.pt) {
                    buf[1] = (uint8_t)((buf[1] & 0x80) | (ept & 0x7F));
                    pkt.pt = ept;
                }
            }
            /*  REQ-TRANS-004 P0：运行时 G.711 转码
             *
             * 触发条件：
             *   1) cnode.mode == MB_TRANSCODE 且 transcode[side] 存在
             *   2) 当前 RTP 的 PT 不在对侧允许的 fmt-list 里
             *
             * 执行：用 transcode_sess 把 payload 从 src_codec 解成 PCM
             *       再编成 dst_codec 的 payload，重写 RTP header 的 PT 字段。
             *
             * G.711 PCMA↔PCMU payload 大小不变（1 byte/sample），
             * 所以 RTP header 的 timestamp/seq/marker 全部保留原值即可。 */
            {
                /*  2026-10-16 转码入口守卫：说明为何没进转码（静态在函数内，
                 * relay per-call 所以等价于 per-call，不会跨呼叫泄漏）
                 *  2026-10-16 v2：去掉 transcode[side] 条件 — side=1(WebRTC)
                 * 即使没有 transcode 也要打，才能看到 Chrome 是否持续发 RTP。 */
                //static int guard_seen[2] = {0};
                if (r->node) {
                    // if (guard_seen[side] < 5 || ++guard_seen[side] % 100 == 0) {
                    //     int in_list = pt_in_list((uint8_t)pkt.pt,
                    //                               r->node->pt_allowed[other],
                    //                               r->node->pt_allowed_count[other]);
                    //     llog(LOG_INFO, "relay",
                    //          "TC-GUARD side=%d in_pt=%u transcode=%p "
                    //          "pt_allowed[%d]=(n=%d) in_list=%d WILL_XCODE=%d",
                    //          side, (unsigned)pkt.pt,
                    //          (void *)r->node->transcode[side],
                    //          other, r->node->pt_allowed_count[other],
                    //          in_list, !in_list);
                    // }
                }
            }
            transcode_sess_t *tc =
                r->node ? __atomic_load_n(&r->node->transcode[side],
                                          __ATOMIC_ACQUIRE) : NULL;
            if (r->node && tc &&
                !peer_accepts_payload(r->node, side, pkt.pt) &&
                /*  视频 PT 属于源腿 → 绝不能进音频转码器。 */
                !pt_in_list((uint8_t)pkt.pt,
                            r->node->video_pt_allowed[side],
                            r->node->video_pt_allowed_count[side]) &&
                /*  入口校验：入包 PT 必须属于该腿音频 codec，且与转码源一致。 */
                leg_audio_pt_to_cid(r->node, side, pkt.pt) ==
                    transcode_src_codec_id(tc)) {
                size_t new_out_len = 0;
                uint8_t old_pt = (uint8_t)pkt.pt;
                /* cap = relay buffer 剩余空间：sizeof(buf) - header_ext_len
                 * 允许未来 G.729/Opus 等输出大于输入的 codec
                 * pkt.payload 是 rtp_pkt_t 视图（const），底层是可写的 buf[]，
                 * cast 掉 const 原地覆盖是安全的。 */
                size_t cap = sizeof(buf) - (size_t)(pkt.payload - buf);
                int rc = transcode_process(tc,
                                           pkt.payload, pkt.payload_len,
                                           (uint8_t *)pkt.payload, cap,
                                           &new_out_len);
                if (rc == NSBC_OK && new_out_len == 0) {
                    /* 编码器尚未产出（缓冲/DTX），保留原包不发送空载荷 */
                    rc = NSBC_AGAIN;
                }
                if (rc == NSBC_OK) {
                    /* ★ P1-21 FIX: 转码成功后必须清理 RTP header P(bit5) 位。
                     * 原包可能带 padding（如 opus DTX 末尾 0xff 填充），
                     * 转码后载荷长度变了，保留 P=1 会让接收端按原 pad_len
                     * 在已缩短的包上再截断 → 持续丢 4B + 相位错位。 */
                    buf[0] &= ~0x20;
                    /* 转码成功 — 更新 payload_len + 总包长 n */
                    pkt.payload_len = new_out_len;
                    n = (ssize_t)((pkt.payload - buf) + new_out_len);
                    /* RTP header byte 1：M(bit7) + PT(bit6-0)
                     * 优先使用协商出的目标 PT（xcode_dst_pt），
                     * 未设置时才退回 codec default_pt。 */
                    codec_id_t dst_id = transcode_dst_codec_id(tc);
                    uint8_t new_pt = transcode_get_dst_pt(tc);
                    if (new_pt == 0xFF) {
                        const codec_ops_t *ops_dst = codec_registry_find(dst_id);
                        if (ops_dst && ops_dst->default_pt >= 0 &&
                            ops_dst->default_pt < 256)
                            new_pt = (uint8_t)ops_dst->default_pt;
                        else
                            new_pt = (uint8_t)(dst_id & 0x7F);
                    }
                    /* 保留 marker bit (bit7)，替换低 7 位为新 PT */
                    buf[1] = (buf[1] & 0x80) | (new_pt & 0x7F);
                    pkt.pt = new_pt;
                    path = "transcode";   /* 音频做了编解码转换 */
                    /*  诊断：用 cnode->transcode_seen_diag[side]（per-call），
                     * 从 static __thread 改过来——避免媒体线程跨呼叫累积
                     * 导致短通话（~400 包）碰不到 %1000 静默。周期改 %100 更易观察。 */
                    if (r->node) {
                        int *ts = &r->node->transcode_seen_diag[side];
                        ++(*ts);  /*  无条件先递增，避免 || 短路导致计数器永远停在 0 */
                        if (*ts <= 10 || *ts % 100 == 0) {
                            llog(LOG_DEBUG, "relay",
                                 "TRANSCODE side=%d pt_in=%u→%u "
                                 "bytes=%zu call=%p",
                                 side, (unsigned)old_pt, (unsigned)new_pt,
                                 pkt.payload_len,
                                 (void *)(r->node ? r->node->call : NULL));
                        }
                    }
                } else if (rc == NSBC_AGAIN) {
                    /* 编码器缓冲中，尚未产出新载荷；不记错误 */
                } else if (rc == NSBC_NOTSUP) {
                    /* codec registry 未注册目标 codec — 记一次 WARN，
                     * 继续转发原始包（让上层决定是否丢弃） */
                    static __thread int notsup_seen = 0;
                    if (++notsup_seen <= 5 || notsup_seen % 1000 == 0) {
                        llog(LOG_WARN, "relay",
                             "transcode_process side=%d pt=%u rc=%d — "
                             "payload forwarded as-is (codec not registered)",
                             side, (unsigned)pkt.pt, rc);
                    }
                } else {
                    /* 其他错误（NOMEM / INVAL）— 限频 WARN（首 5 次 + 每 1000 次）后继续原样转发 */
                    uint32_t xn = ++r->diag_xcode_fail[side];
                    if (xn <= 5 || xn % 1000 == 0)
                        llog(LOG_WARN, "relay",
                             "transcode_process FAIL side=%d pt=%u rc=%d (total=%u)",
                             side, (unsigned)pkt.pt, rc, (unsigned)xn);
                }
            }
            /* REQ-REC-006：raw RTP payload 录制回调
             * 在 SSRC 重写之前喂（payload 与 SSRC 无关，保持原始）。
             * call_key=r->node->call（b2b_call_t*，供回调反查 rec_sess_t）。
             * cfg.rec_feed_fn 为 NULL 时跳过（未接线）。 */
            if (r->m->cfg.rec_feed_fn && pkt.payload && pkt.payload_len &&
                /*  video PT 不进录音 raw 通道（G.711 sidecar）——
                 * H.264 走 vid_reasm → rec_feed_video 专用链路，
                 * 喂进来只会污染 raw 文件 + 触发无意义的 PT 告警。
                 * 独立视频 socket 上到达的包同样一律不喂。 */
                !vid_fd &&
                !(r->node && pt_in_list((uint8_t)pkt.pt,
                                        r->node->video_pt_allowed[side],
                                        r->node->video_pt_allowed_count[side]))) {
                r->m->cfg.rec_feed_fn(r->m->cfg.rec_feed_ud,
                                      r->node ? r->node->call : NULL,
                                      pkt.payload, pkt.payload_len,
                                      side, (int)pkt.pt);
            }
            /* REQ-AI-001：动态 hook 链表（ai_dialog 等可选模块运行时注册）。
             * cfg.rec_feed_fn 是 signaling 创建时设的录音主槽；rec_hooks 是
             * 模块 dlopen 后追加的 hook。锁内拷贝 fn+ud 到栈、解锁后执行 ——
             * Phase 0: 锁内执行外部 hook 会嵌套 recording.c 的 sess.lock（之前 P0-2 锁内套锁）。*/
            {
                void *hooks_head = __atomic_load_n(&g_rec_hook_cnt, __ATOMIC_ACQUIRE) > 0
                    ? __atomic_load_n(&r->m->rec_hooks, __ATOMIC_ACQUIRE) : NULL;
                static __thread int rh_cnt = 0;
                if (rh_cnt++ < 5)
                    llog(LOG_DEBUG, "relay", "REC_HOOK_CHECK m=%p hooks=%p side=%d pt=%u len=%zu payload=%p",
                         (void *)r->m, hooks_head, side, (unsigned)pkt.pt, pkt.payload_len, pkt.payload);
                if (pkt.payload && pkt.payload_len && hooks_head) {
                    mb_rec_hook_t *local[MB_REC_HOOK_MAX];
                    int nh = 0;
                    pthread_mutex_lock(&r->m->rec_hook_lock);
                    for (mb_rec_hook_t *h =
                             __atomic_load_n(&r->m->rec_hooks, __ATOMIC_RELAXED);
                         h && nh < MB_REC_HOOK_MAX; h = h->next) {
                        __atomic_add_fetch(&h->refs, 1, __ATOMIC_RELAXED);
                        local[nh++] = h;
                    }
                    pthread_mutex_unlock(&r->m->rec_hook_lock);
                    /* 锁外遍历执行 hook —— 各自内部锁互不嵌套 */
                    ++rec_hook_dispatch_depth;
                    for (int hi = 0; hi < nh; ++hi)
                        local[hi]->fn(local[hi]->ud, r->node ? r->node->call : NULL,
                                      pkt.payload, pkt.payload_len, side, (int)pkt.pt);
                    --rec_hook_dispatch_depth;
                    /* P1-2：引用计数原子回退；仅当确有注销等待者时才加锁唤醒。
                     * 用 SEQ_CST 与注销侧构成 Dekker 配对，避免弱内存序下漏唤醒。 */
                    if (nh > 0) {
                        int wake = 0;
                        for (int hi = 0; hi < nh; ++hi) {
                            if (__atomic_sub_fetch(&local[hi]->refs, 1,
                                                   __ATOMIC_SEQ_CST) == 0 &&
                                __atomic_load_n(&r->m->rec_hook_waiters,
                                                __ATOMIC_SEQ_CST) > 0)
                                wake = 1;
                        }
                        if (wake) {
                            pthread_mutex_lock(&r->m->rec_hook_lock);
                            pthread_cond_broadcast(&r->m->rec_hook_cond);
                            pthread_mutex_unlock(&r->m->rec_hook_lock);
                        }
                    }
                }
            }
            /* ← 关 line 1141 REC_HOOK_CHECK 外层块 */
            /* 出向 SSRC 重写（固定头偏移 8，4 字节网络序）
             * 之前 Bug：只改 p[3] 一个字节，导致 SSRC 变成 orig[0..2] | (new & 0xFF)。
             *
             *  REQ-MEDIA-SSRC-002 双 WebRTC 透传优化：
             *   两侧都是 WebRTC 时，两端各自生成天然不冲突的 SSRC，Chrome 走
             *   mid/msid 匹配 track，不依赖 SSRC 数值。此时做 SSRC 重写反而
             *   造成 RTP 与未重写的 RTCP SR sender SSRC / SDES SSRC 不一致
             *   → Chrome 丢弃收到的 RTP/RTCP。
             *   mixed-mode（一端明文 SIP）才需要重写（防两端 SSRC 碰撞）。 */
            uint32_t newssrc;
            if (r->echo_mode) {
                /* REQ-ORIGINATE-003 &echo 环回：透传原始 SSRC，
                 * 否则 UA 收到改写后的 SSRC 可能导致 jitter buffer reset 或丢弃 */
                newssrc = pkt.ssrc;
            } else if (r->node && r->node->dtls[side] && r->node->dtls[other]) {
                /* 双 WebRTC：透传原始 SSRC，不重写 */
                newssrc = pkt.ssrc;
            } else {
                /*  mixed-mode（一端明文、一端 WebRTC）：音频固定使用 relay_start
                 *  预分配的出向 SSRC —— answer SDP 用 a=ssrc 宣告的就是同一个
                 *  值（JSEP/SKILL §4.2），Chrome 才能按 a=ssrc 建立接收 sink。
                 *  视频仍走 map（video_xcode / 独立 vid 通道自行维护 SSRC，
                 *  未在 answer 里宣告，不能套用音频的固定值）。 */
                int is_vid = vid_fd ||
                    (r->node && pt_in_list((uint8_t)pkt.pt,
                                           r->node->video_pt_allowed[side],
                                           r->node->video_pt_allowed_count[side]));
                int dest_ws = (r->node && r->node->dtls[other] != NULL);
                int src_plain = (r->node == NULL || r->node->dtls[side] == NULL);
                if (!is_vid && dest_ws && src_plain && r->plan_out_ssrc[side])
                    newssrc = r->plan_out_ssrc[side];
                else
                    newssrc = smap_lookup(&r->map[side], pkt.ssrc);
                uint32_t newssrc_net = htonl(newssrc);
                memcpy(buf + 8, &newssrc_net, 4);
            }
            /* 主源学习/切换：记录入向↔出向 SSRC 对（OAM 诊断） */
            if (dc == SRC_DEC_PRIMARY || dc == SRC_DEC_NEW_PRIMARY) {
                __atomic_store_n(&r->d_in_ssrc[side], pkt.ssrc,
                                 __ATOMIC_RELEASE);
                __atomic_store_n(&r->d_out_ssrc[side], newssrc,
                                 __ATOMIC_RELEASE);
            }
            /* === REQ-MEDIA-MUTE-001：mute 侧音频（uuid_mute 实现）===
             * call->muted[side]=1 → 把该侧收到的 RTP payload 清零。
             * 这里还在 RTP 分支内（pkt 在作用域）；SSRC 已重写、payload 还在 buf。
             * RTCP 不经过此处（走下面 else 分支），协议控制必须继续流动。 */
            if (pkt.payload && pkt.payload_len && r->node &&
                b2b_call_is_alive(r->node->call)) {
                b2b_call_t *bc = (b2b_call_t *)r->node->call;
                if (bc->muted[side]) {
                    /* payload 在 buf 里紧跟 header 之后，偏移 = pkt.hdr_len */
                    if (pkt.hdr_len + pkt.payload_len <= sizeof(buf)) {
                        memset(buf + pkt.hdr_len, 0, pkt.payload_len);
                    }
                }
            }
        } else {
            /* ★ P1-17 FIX: RTCP 入向加来源校验 + BYE 丢弃。
             * 原实现完全旁路——明文腿攻击者可注入 BYE 让对端结束 SSRC，
             * 或注入 PSFB 强制发 IDR 打高码率。
             * 修复：sender SSRC 过 ssrc_policy，BYE 直接丢。 */
            if (n < 8) {
                ++r->drops;
                continue;
            }
            uint8_t rtcp_pt = buf[1];
            uint32_t rtcp_ssrc = 0;
            memcpy(&rtcp_ssrc, buf + 4, 4);
            rtcp_ssrc = ntohl(rtcp_ssrc);
            /* BYE (PT=203)：拆除由信令层负责，媒体面直接丢弃 */
            if (rtcp_pt == 203) {
                static __thread int p17_bye = 0;
                if (p17_bye++ % 100 == 0)
                    llog(LOG_WARN, "relay",
                         "★RTCP_BYE_DROP side=%d ssrc=0x%08x (media-side BYE)",
                         side, rtcp_ssrc);
                ++r->drops;
                continue;
            }
            /* SSRC 白名单：过 ssrc_policy（与 RTP 一致） */
            src_decision_t rdc = ssrc_policy_on_rtp(
                &r->pol[side], rtcp_ssrc, rtcp_pt, now_ms);
            if (rdc == SRC_DEC_DROP) {
                static __thread int p17_drp = 0;
                if (p17_drp++ % 1000 == 0)
                    llog(LOG_WARN, "relay",
                         "★RTCP_SSRC_DROP side=%d pt=%u ssrc=0x%08x",
                         side, rtcp_pt, rtcp_ssrc);
                ++r->drops;
                continue;
            }
            relay_rtcp_observe(r, side, buf, (size_t)n);
            /* REQ-MEDIA-BUG-001：BUG_RTCP_MIRROR 投递（与 RTP 分支共用 src/dst） */
            if (r->node && r->node->call) {
                media_bug_dispatch_rtcp(r->node->call, side,
                    buf, (size_t)n, s_ip, s_port, d_ip, d_port);
            }
        }
        /*  出向流种类：改完 PT 后按"目标腿的视频 PT 表"判定。
         *  不能直接用入向 socket 判断——B(WebRTC) 发来的视频收在共享
         *  socket 上，却要发往 A(明文) 的独立视频端口。
         *  但入向若是明文腿的独立视频 socket，包必为视频，直接放行，
         *  不再受目标腿 PT 表收窄的影响。 */
        int out_vid = !is_rtcp && r->node &&
                      (vid_fd ||
                       (r->node->video_pt_allowed_count[other] > 0 &&
                        pt_in_list((uint8_t)(buf[1] & 0x7F),
                                   r->node->video_pt_allowed[other],
                                   r->node->video_pt_allowed_count[other])));
        /* === REQ-NAT-001 comedia：sendto 目标地址 ===
         * 与上方 dst_hint 同逻辑：优先 comedia 学到的真实 latch。
         *  只有目标腿拥有独立视频 socket 时才可用视频 latch——
         *  WebRTC 腿的视频与音频共用同一地址，必须走 audio latch
         *  （那是 ICE 打洞后学到的真实可达地址）。 */
        /*  视频 RTCP 的目的地：明文腿有独立视频 socket 时，PLI/FIR/SR/RR
         *  必须发到它的 RTCP 端口并从 RTCP socket 发出（正值错误见
         *  relay_video_request_pli 注释）。判定：PSFB(206) 必属视频；
         *  SR/RR 用报文首个子包的发送方 SSRC 与本腿已记录的视频 SSRC 比对，
         *  对不上就按音频流走原路径（WebRTC BUNDLE 腿 fd_vrtcp<0 也走原路径）。 */
        int rtcp_vid_dst = 0;
        if (is_rtcp && r->fd_vrtcp[other] >= 0) {
            /*  RTCP 的 byte[1] 是完整 8 位 PT（没有 Marker 位），不能 &0x7F */
            if (buf[1] == 206) {
                rtcp_vid_dst = 1;
            } else if (n >= 8) {
                uint32_t rtcp_sender = 0;
                memcpy(&rtcp_sender, buf + 4, 4);
                rtcp_sender = ntohl(rtcp_sender);
                if (rtcp_sender &&
                    rtcp_sender ==
                        __atomic_load_n(&r->vid_ssrc[side], __ATOMIC_RELAXED))
                    rtcp_vid_dst = 1;
            }
        }
        /*  对端是否协商了 rtcp-mux（RFC 5761）：WebRTC 腿恒 mux（SBC 在
         *  answer 里声明 a=rtcp-mux，音视频共用一条传输）；明文腿 SBC 已
         *  剥掉 a=rtcp-mux，RTCP 必须按 RFC 3550 §11 发到 RTP 端口 + 1，
         *  否则对端把 SR/RR 丢弃（PLI 也到不了，视频定格）。 */
        const int peer_mux = (!r->node) ? 1
                           : ((other == 0) ? (int)r->node->a_ws
                                           : (int)r->node->b_ws);
        int dst_is_rtcp_port = 0;   /* dst 已经是 RTCP 端口（comedia 学到的 RTCP 源） */
        nsbc_sa_t rtcp_dst_fix;
        const nsbc_sa_t *dst;
        if (rtcp_vid_dst) {
            if (r->vrlatched[other]) {
                dst = &r->vrlatch[other];
                dst_is_rtcp_port = 1;
            } else {
                dst = r->vhave_peer[other] ? &r->vpeer[other] : &r->latch[other];
            }
        } else if (out_vid && r->fd_vrtp[other] >= 0) {
            /*  明文腿视频：vlatch > SDP 视频 peer > 音频 latch；
             *  视频 peer 是私网时在 helper 内回退到音频 latch 的公网 IP。 */
            dst = relay_video_dst_sel(r, other);
        } else {
            dst = r->latched[other]
                  ? &r->latch[other]
                  : (r->have_peer[other] ? &r->peer[other] : &r->latch[other]);
        }
        /*  RTCP 目的地是"RTP 端口"（latch/SDP）时，未协商 rtcp-mux 的对端
         *  实际监听端口是 RTP+1 —— 上面所有 latch 都只从 RTP 包学习
         *  （音频/视频 RTCP 源另有 vrlatch 单独记录），这里统一补 +1。 */
        if (is_rtcp && !peer_mux && !dst_is_rtcp_port) {
            uint16_t dp = nsbc_sa_port(dst);
            if (dp > 0 && dp < 65535) {
                rtcp_dst_fix = *dst;
                nsbc_sa_set_port(&rtcp_dst_fix, (uint16_t)(dp + 1));
                dst = &rtcp_dst_fix;
            }
        }
        /* ★ P1-16 FIX: RTCP SSRC 改写条件从 mixed-mode 放宽到
         * "任何方向做过 SSRC 改写"。原条件要求 dtls[other] &&
         * !dtls[side] && plan_out_ssrc — 只 mixed-mode 调。但 RTP
         * 路径 L2336-2339 在双明文场景下走 smap_lookup 也会改
         * SSRC，RTCP 却因 dtls 条件不满足而原样转发 → SR/SDES
         * 的 sender SSRC 与 RTP 头不一致，Chrome inbound-rtp=0，
         * 接收端 VQ 统计错乱。修复：plan_out_ssrc 非空 OR smap
         * 有映射都改。 */
        if (is_rtcp && !r->echo_mode && n >= 8) {
            uint32_t rtcp_from = 0;
            memcpy(&rtcp_from, buf + 4, 4);
            rtcp_from = ntohl(rtcp_from);
            uint32_t rtcp_to = 0;
            if (r->plan_out_ssrc[side]) {
                rtcp_to = r->plan_out_ssrc[side];
            } else {
                /* 双明文：smap_lookup 命中/创建映射（RTP 已经改了
                 * SSRC，RTCP 必须同步；RTCP 先来也没关系，smap
                 * 创建的新映射 RTP 后续也会复用） */
                rtcp_to = smap_lookup(&r->map[side], rtcp_from);
                if (rtcp_to == rtcp_from) rtcp_to = 0; /* 表满：无法改写 */
            }
            uint32_t rtcp_vid = __atomic_load_n(&r->vid_ssrc[side], __ATOMIC_RELAXED);
            if (rtcp_to && rtcp_to != rtcp_from)
                relay_rtcp_rewrite_ssrc(buf, (size_t)n, rtcp_to, rtcp_from, rtcp_vid);
        }
        /* REQ-DTLS-001：明文 RTP → WebRTC 侧（对侧有 dtls 终结器）前加密。
         * RTP/RTCP 按 PT 字节判（与入向对称，rtcp-mux 兼容）。
         * RELAY_BUF=2048 对 1500B 以太网包 + AEAD tag(~30B) 余量充足。 */
        size_t send_len = (size_t)n;
        if (r->node && r->node->dtls[other] && r->srtp[other]) {
            int out_rtcp = is_rtcp_packet(buf, (size_t)n);
            size_t cap = sizeof(buf);
            int rc = relay_srtp_protect(r, other, buf, &send_len, cap, out_rtcp);
            if (rc != NSBC_OK) {
                /* #12 热路径日志防洪：per-relay 首 5 次 + 每 1000 次一条 */
                uint32_t pn = ++r->diag_srtp_prot_fail[other];
                if (pn <= 5 || pn % 1000 == 0)
                    llog(LOG_WARN, "relay", "SRTP protect FAIL side=%d→%d rc=%d "
                         "out_rtcp=%d send_len_before=%zu cap=%zu (total=%u)",
                         side, other, rc, out_rtcp, send_len, cap, (unsigned)pn);
                ++r->drops;
                continue;
            }
        }
        /*  诊断：sendto 目标地址（前 5 包 + 每 500 包；P2-6/P3-16 降为 DEBUG）
         * 确认 SBC 把 SRTP 发到 Chrome ICE 候选的真实地址
         *  2026-11-22 per-call 计数 */
        {
            /* per-call 计数：前 5 包 + 每 500 包一条（短通话也可见） */
            uint32_t seen = r->diag_sendto[side]++;
            if ((seen < 5 || seen % 500 == 0) && log_get_level() >= LOG_DEBUG) {
            char ipa[INET6_ADDRSTRLEN] = {0};
            uint16_t dport = 0;
            if (dst->ss.ss_family == AF_INET) {
                inet_ntop(AF_INET, &((struct sockaddr_in *)&dst->ss)->sin_addr,
                          ipa, sizeof(ipa));
                dport = ntohs(((struct sockaddr_in *)&dst->ss)->sin_port);
            } else if (dst->ss.ss_family == AF_INET6) {
                inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&dst->ss)->sin6_addr,
                          ipa, sizeof(ipa));
                dport = ntohs(((struct sockaddr_in6 *)&dst->ss)->sin6_port);
            }
            /* 从 RTP header 取 SSRC（offset 8, 4 bytes）— mixed-mode 下是重写后的值 */
            uint32_t ssrc = 0;
            if (n >= 12) {
                memcpy(&ssrc, buf + 8, 4);
                ssrc = ntohl(ssrc);
            }
            /* (diag_sendto 已在进入本分支前自增) */
                llog(LOG_DEBUG, "relay",
                     " SENDTO side=%d→%d pt=%u vid=%d rtcp=%d path=%s ssrc=0x%08x dst=%s:%u send_len=%zu "
                     "latched[other]=%d have_peer[other]=%d srtp_protect=%d",
                     side, other, (unsigned)(buf[1] & 0x7F), out_vid, is_rtcp, path, ssrc,
                     ipa, (unsigned)dport, send_len,
                     r->latched[other], r->have_peer[other],
                     !!(r->node && r->node->dtls[other] && r->srtp[other]));
            }
        }
        /*  明文腿的视频必须从独立视频端口发出：源端口与对端发送目标一致，
         *  避免严格 symmetric-RTP 的 UA 丢弃源端口不匹配的视频包。
         *  非 rtcp-mux 对端的 RTCP 从通告的 RTCP socket（RTP+1）发出，
         *  与 SDP 告知对端的端口一致（RFC 3550 §11 / 对称 RTCP）。 */
        int out_fd = rtcp_vid_dst ? r->fd_vrtcp[other]
                     : ((out_vid && r->fd_vrtp[other] >= 0)
                        ? r->fd_vrtp[other] : r->fd_rtp[other]);
        if (is_rtcp && !rtcp_vid_dst && !peer_mux && r->fd_rtcp[other] >= 0)
            out_fd = r->fd_rtcp[other];
        ssize_t sret = sendto(out_fd, buf, send_len, MSG_NOSIGNAL,
                              (const struct sockaddr *)&dst->ss, dst->len);
        if (sret != (ssize_t)send_len) {
            uint32_t sn = ++r->diag_sendto_fail[side];
            if (sn <= 5 || sn % 1000 == 0)
                llog(LOG_WARN, "relay", "sendto FAIL side=%d→%d ret=%zd errno=%d "
                     "expected=%zd dst=%s (total=%u)",
                     side, other, sret, errno, send_len, "?", (unsigned)sn);
        }
        ++r->pkts;
        /*  诊断：每 100 包打一条（P3-16：降为 DEBUG，避免默认级别下每通话刷屏） */
        if (r->pkts % 100 == 0) {
            llog(LOG_DEBUG, "relay", " FWD pkts=%llu drops=%u "
                 "latched[0]=%d latched[1]=%d srtp[0]=%p srtp[1]=%p",
                 (unsigned long long)r->pkts, (unsigned)r->drops,
                 r->latched[0], r->latched[1],
                 (void *)r->srtp[0], (void *)r->srtp[1]);
        }
    }
}

/* RTCP 旁路 VQ 聚合 + SDES CNAME 绑定（REQ-MEDIA-SEC-003⑤ / REQ-OBS-010）：
 * 只解析不干预转发。
 * P0 单音频 m-line：取 compound 中首个带报告块的 SR(200)/RR(201) 的
 * 第一块（fraction lost/累计丢包/到达抖动，RFC 3550 §6.4.1），并扫
 * SDES(pt=202) 取 CNAME 与当前侧已学习主源 SSRC 匹配。
 * jitter 为媒体时钟 tick 原值（时钟率随 payload，未解析不做 ms 换算，
 * 严禁估算）；R-Factor/MOS 模型 P1。 */
static void relay_rtcp_observe(rtp_relay_t *r, int side, const uint8_t *buf,
                               size_t len)
{
    rtcp_iter_t it;
    rtcp_pkt_t pk;
    int rr_seen = 0;
    rtcp_iter_init(&it, buf, len);
    while (rtcp_next(&it, &pk)) {
        /* SDES(pt=202)：CNAME 与本侧已学习入向主源 SSRC 匹配则落槽。
         * 不匹配则跳过（可能是附加流或 BUNDLE 其他 m-line 的 SDES，
         * P0 单音频场景无冲突，多 m-line 取首段）。 */
        if (pk.pt == 202) {
            uint32_t ssrc;
            sip_tok_t cname;
            if (rtcp_sdes_cname(&pk, &ssrc, &cname) == NSBC_OK &&
                cname.len > 0) {
                uint32_t learned = __atomic_load_n(
                    &r->d_in_ssrc[side], __ATOMIC_ACQUIRE);
                if (learned && ssrc == learned) {
                    size_t n = cname.len < sizeof(r->d_cname[side]) - 1
                                   ? cname.len
                                   : sizeof(r->d_cname[side]) - 1;
                    /* 序列计数器守护：先清 0 让 OAM 读者跳过，
                     * memcpy 完成后置 len+1（≥1，REVISION）。
                     * 读者 double-check 防 torn read（char 数组非原子）。 */
                    __atomic_store_n(&r->d_have_cname[side], 0,
                                     __ATOMIC_RELEASE);
                    memcpy(r->d_cname[side], cname.p, n);
                    r->d_cname[side][n] = '\0';
                    __atomic_store_n(&r->d_have_cname[side], (int)(n + 1),
                                     __ATOMIC_RELEASE);
                }
            }
            continue;
        }
        if (rr_seen)
            continue;
        if ((pk.pt != 200 && pk.pt != 201) || pk.rc < 1)
            continue;
        rtcp_rb_t rb;
        if (rtcp_rb_get(&pk, 0, &rb) != NSBC_OK)
            continue;
        __atomic_store_n(&r->d_have_rr[side], 1, __ATOMIC_RELEASE);
        __atomic_store_n(&r->d_rr_frac[side], (uint32_t)rb.fraction,
                         __ATOMIC_RELEASE);
        __atomic_store_n(&r->d_rr_lost[side], rb.lost, __ATOMIC_RELEASE);
        __atomic_store_n(&r->d_rr_jitter[side], rb.jitter,
                         __ATOMIC_RELEASE);
        rr_seen = 1;
    }
}

/* 就地替换对象（vid_reasm / dtmf_rx）的退役节点：只挂链不就地销毁，
 * 统一在 cnode_destroy_all（release 或重入延迟释放）时析构。 */
struct mb_retire_node {
    void *ptr;
    void (*dtor)(void *);
    struct mb_retire_node *next;
};

static void retire_dtor_vid_reasm(void *p) { vid_reasm_destroy((vid_reasm_t *)p); }
static void retire_dtor_dtmf_rx(void *p)   { dtmf_rx_destroy((dtmf_rx_t *)p); }

static void cnode_retire_ptr(cnode_t *e, void *old, void (*dtor)(void *))
{
    if (!e || !old || !dtor) return;
    struct mb_retire_node *n = (struct mb_retire_node *)malloc(sizeof(*n));
    if (!n) {
        /* ENOMEM 极端路径宁可保留旧实例内存到进程回收也绝不提前 destroy（防 UAF） */
        llog(LOG_WARN, "media", "retire node ENOMEM — old obj kept leaked for safety");
        return;
    }
    n->ptr = old;
    n->dtor = dtor;
    n->next = e->retire_list;
    e->retire_list = n;
}

static void cnode_drop_vid_reasm(cnode_t *e, int side)
{
    if (!e || side < 0 || side > 1) return;
    vid_reasm_t *old = __atomic_exchange_n(&e->vid_reasm[side], NULL,
                                           __ATOMIC_ACQ_REL);
    if (old) cnode_retire_ptr(e, old, retire_dtor_vid_reasm);
}

static void cnode_drop_dtmf_rx(cnode_t *e, int side)
{
    if (!e || side < 0 || side > 1) return;
    void *old = __atomic_exchange_n(&e->dtmf_rx[side], NULL, __ATOMIC_ACQ_REL);
    if (old) cnode_retire_ptr(e, old, retire_dtor_dtmf_rx);
}

/* DTLS 终结器由 cnode 统一持有销毁（原在 rtp_relay_stop 经 r->node 销毁，
 * 改为 cnode 侧销毁避免延迟释放 r 时反向触碰可能已释放的 r->node）。 */
static void cnode_destroy_dtls(cnode_t *e)
{
    if (!e) return;
    for (int i = 0; i < 2; ++i) {
        if (e->dtls[i]) {
            dtls_server_destroy((dtls_server_t *)e->dtls[i]);
            e->dtls[i] = NULL;
        }
    }
}

/* 调用前提：e 已从 shard 摘链，且不会有任何线程再经 shard 找到 e；
 * 对当前/曾挂载该 e 的 relay 也已确保不在 relay_recv_one 栈内访问 e。 */
static void cnode_destroy_all(cnode_t *e)
{
    if (!e) return;
    cnode_destroy_dtls(e);
    /*  转码会话清理（REQ-TRANS-004）：当前 + re-INVITE 退役的旧会话 */
    for (int si = 0; si < 2; ++si) {
        transcode_sess_t *tc =
            __atomic_load_n(&e->transcode[si], __ATOMIC_ACQUIRE);
        if (tc) transcode_close(tc);
        e->transcode[si] = NULL;
    }
    for (int i = 0; i < e->n_xcode_retired; ++i) {
        if (e->xcode_retired[i])
            transcode_close(e->xcode_retired[i]);
        e->xcode_retired[i] = NULL;
    }
    e->n_xcode_retired = 0;
    /*  视频转码会话清理（VP9↔H264）：当前 + re-INVITE 退役的旧会话 */
    for (int si = 0; si < 2; ++si) {
        video_xcode_t *vx =
            __atomic_load_n(&e->vxcode[si], __ATOMIC_ACQUIRE);
        if (vx) video_xcode_destroy(vx);
        e->vxcode[si] = NULL;
    }
    for (int i = 0; i < e->n_vxcode_retired; ++i) {
        if (e->vxcode_retired[i])
            video_xcode_destroy(e->vxcode_retired[i]);
        e->vxcode_retired[i] = NULL;
    }
    e->n_vxcode_retired = 0;
    /*  DTMF RFC4733 去重器清理 */
    for (int si = 0; si < 2; ++si) {
        dtmf_rx_t *dx = (dtmf_rx_t *)__atomic_exchange_n(&e->dtmf_rx[si], NULL,
                                                         __ATOMIC_ACQ_REL);
        if (dx) dtmf_rx_destroy(dx);
        __atomic_store_n(&e->dtmf_pt[si], 0, __ATOMIC_RELEASE);
    }
    /* M1 视频重组器清理 */
    for (int si = 0; si < 2; ++si) {
        vid_reasm_t *vr = __atomic_exchange_n(&e->vid_reasm[si], NULL,
                                              __ATOMIC_ACQ_REL);
        if (vr) vid_reasm_destroy(vr);
    }
    /* M2 录制定向转码清理（VP8/VP9/H.265 → H.264） */
    for (int si = 0; si < 2; ++si) {
        video_xcode_t *rx =
            __atomic_load_n(&e->rec_xcode[si], __ATOMIC_ACQUIRE);
        if (rx) video_xcode_destroy(rx);
        e->rec_xcode[si] = NULL;
    }
    /* 观察实例（tap）清理：只解包，无解码/编码资源 */
    for (int si = 0; si < 2; ++si) {
        video_xcode_t *tx =
            __atomic_load_n(&e->tap_xcode[si], __ATOMIC_ACQUIRE);
        if (tx) video_xcode_destroy(tx);
        e->tap_xcode[si] = NULL;
    }
    struct mb_retire_node *rn = e->retire_list;
    while (rn) {
        struct mb_retire_node *nx = rn->next;
        if (rn->dtor) rn->dtor(rn->ptr);
        free(rn);
        rn = nx;
    }
    e->retire_list = NULL;
    free(e->a_offer_sdp);
    e->a_offer_sdp = NULL;
    e->a_offer_len = 0;
    free(e->b_offer_sdp);
    e->b_offer_sdp = NULL;
    e->b_offer_len = 0;
    free(e->b_answer_sdp);
    e->b_answer_sdp = NULL;
    e->b_answer_len = 0;
    free(e);
}

/* refs 最后引用归零时的真实析构（调用方保证 relay slot 已从 home_reactor 摘除，
 * 且无其他 relay_recv_one / 外部发送者并发持有 r）。绝不触碰 r->node。 */
void mb__relay_free_final(struct rtp_relay *r)
{
    if (!r) return;
    bridge_mgr_t *m = r->m;
    for (int i = 0; i < 2; ++i) {
        if (r->srtp[i]) {
            nsbc_srtp_session_destroy(r->srtp[i]);
            r->srtp[i] = NULL;
        }
    }
    for (int i = 0; i < 2; ++i) {
        if (r->fd_rtp[i] >= 0) {
            close(r->fd_rtp[i]);
            r->fd_rtp[i] = -1;
        }
        if (r->fd_rtcp[i] >= 0) {
            close(r->fd_rtcp[i]);
            r->fd_rtcp[i] = -1;
        }
        if (r->fd_vrtp[i] >= 0) {
            close(r->fd_vrtp[i]);
            r->fd_vrtp[i] = -1;
        }
        if (r->fd_vrtcp[i] >= 0) {
            close(r->fd_vrtcp[i]);
            r->fd_vrtcp[i] = -1;
        }
        if (m && m->cfg.ptable) {
            if (r->rtp_port[i])
                ptable_release_pair(m->cfg.ptable, m->cfg.local_ip,
                                    r->rtp_port[i]);
            if (r->vrtp_port[i])
                ptable_release_pair(m->cfg.ptable, m->cfg.local_ip,
                                    r->vrtp_port[i]);
        }
        r->rtp_port[i] = 0;
        r->vrtp_port[i] = 0;
    }
    free(r->inj_q);
    r->inj_q = NULL;
    pthread_mutex_destroy(&r->inj_lock);
    for (int i = 0; i < 2; ++i)
        pthread_mutex_destroy(&r->srtp_tx_lock[i]);
    if (r->retire_node) {
        cnode_destroy_all(r->retire_node);
        r->retire_node = NULL;
    }
    free(r);
}

static void relay_cb(int fd, uint32_t ev, void *arg)
{
    (void)ev;
    rtp_relay_t *r = arg;
    if (!r) return;
    /* P0-3 RACE-FIX: dead flag 入口守卫 —— 防止 reactor batch 内已 dispatch
     * 的 callback 在 rtp_relay_stop 执行 free(r) 后还访问 r 成员（UAF）。
     * dead 是在 reactor_call 之前就置 1 的，所以即使 reactor_del 还没来得及
     * 清 slots[fd].cb，这里也能拦截。 */
    if (__atomic_load_n(&r->dead, __ATOMIC_ACQUIRE))
        return;
    /* #1 在途计数：若回调栈内重入 rtp_relay_stop（DTMF → IVR → call_destroy），
     * 资源释放延后到本函数退出（relay_recv_one 已完全出栈）再执行。 */
    __atomic_add_fetch(&r->in_cb, 1, __ATOMIC_RELAXED);
    /* DEBUG 已清除（热路径 fprintf(stderr) 全局锁争用 P0 — 生产日志走 llog） */
    /* REQ-DTLS-001：STUN/DTLS/SRTP demux 全在 relay_recv_one 内部
     * （peek 分型：STUN 应答、DTLS 喂握手、SRTP 解密后 relay）——
     * 此处不做状态分流，避免 BIO_dgram 与 relay 层抢读同 fd。 */
    /* P1-6：每次回调批量收包入口取一次毫秒时间，批内 ssrc_policy_on_rtp 复用 */
    const uint64_t batch_now_ms = nsbc_now_ms();
    for (int side = 0; side < 2; ++side) {
        int is_rtcp = -1;
        if (fd == r->fd_rtp[side]) is_rtcp = 0;
        else if (fd == r->fd_rtcp[side]) is_rtcp = 1;
        /* 明文腿独立视频通道（与 audio 同一套 PT 分流逻辑） */
        else if (fd == r->fd_vrtp[side]) is_rtcp = 0;
        else if (fd == r->fd_vrtcp[side]) is_rtcp = 1;
        if (is_rtcp >= 0) {
            relay_recv_one(r, side, is_rtcp, fd, batch_now_ms);
            break;
        }
    }
    if (__atomic_sub_fetch(&r->in_cb, 1, __ATOMIC_ACQ_REL) == 0 &&
        __atomic_load_n(&r->stop_pending, __ATOMIC_ACQUIRE)) {
        mb__relay_unref(r);
    }
}


/* ------------------------------------------------------------------ */
/* mgr                                                                  */
/* ------------------------------------------------------------------ */
int bridge_mgr_create(const mb_cfg_t *cfg, bridge_mgr_t **out)
{
    bridge_mgr_t *m = calloc(1, sizeof(*m));
    if (!m)
        return NSBC_NOMEM;
    m->cfg = *cfg;
    if (!m->cfg.local_ip)
        m->cfg.local_ip = "0.0.0.0";
    for (int i = 0; i < BR_SHARDS; ++i)
        pthread_mutex_init(&m->sh[i].lock, NULL);
    pthread_mutex_init(&m->rec_hook_lock, NULL);  /* REQ-AI-001 */
    pthread_cond_init(&m->rec_hook_cond, NULL);

    /* codec 注册由 src/mod/codecs 模块 init 自注册到全局 codec_registry，
     * 本函数只负责 bridge 管理器创建，不硬编码任何 codec。
     * bridge_confirm 查 registry，没 codec 就跳过转码。 */

    *out = m;
    return NSBC_OK;
}

void bridge_mgr_destroy(bridge_mgr_t *m)
{
    if (!m)
        return;
    pthread_mutex_lock(&m->rec_hook_lock);
    mb_rec_hook_t *h = __atomic_load_n(&m->rec_hooks, __ATOMIC_RELAXED);
    __atomic_store_n(&m->rec_hooks, NULL, __ATOMIC_RELEASE);
    if (h)
        __atomic_add_fetch(&m->rec_hook_waiters, 1, __ATOMIC_SEQ_CST);
    for (mb_rec_hook_t *it = h; it; it = it->next) {
        while (__atomic_load_n(&it->refs, __ATOMIC_SEQ_CST) > 0)
            pthread_cond_wait(&m->rec_hook_cond, &m->rec_hook_lock);
    }
    if (h)
        __atomic_sub_fetch(&m->rec_hook_waiters, 1, __ATOMIC_SEQ_CST);
    pthread_mutex_unlock(&m->rec_hook_lock);
    while (h) {
        mb_rec_hook_t *nx = h->next;
        __atomic_sub_fetch(&g_rec_hook_cnt, 1, __ATOMIC_RELAXED);
        free(h);
        h = nx;
    }
    pthread_cond_destroy(&m->rec_hook_cond);
    pthread_mutex_destroy(&m->rec_hook_lock);
    free(m);
}


/* ------------------------------------------------------------------ */
/* relay 生命周期                                                       */
/* ------------------------------------------------------------------ */
int rtp_relay_start(bridge_mgr_t *m, rtp_relay_t **out,
                    relay_ports_t *ports,
                    uint16_t range_lo, uint16_t range_hi)
{
    llog(LOG_INFO, "media", "relay_start: ENTER local_ip=%s range=%u-%u ptable=%p",
         m->cfg.local_ip ? m->cfg.local_ip : "(null)",
         (unsigned)range_lo, (unsigned)range_hi, (void *)m->cfg.ptable);
    rtp_relay_t *r = calloc(1, sizeof(*r));
    if (!r)
        return NSBC_NOMEM;
    /* calloc 已把 dead/armed 等全部清零 → dead=0, armed=0 天然正确 */
    r->m = m;
    pthread_mutex_init(&r->inj_lock, NULL);
    for (int i = 0; i < 2; ++i)
        pthread_mutex_init(&r->srtp_tx_lock[i], NULL);
    __atomic_store_n(&r->refs, 1, __ATOMIC_RELAXED);
    /*  mixed-mode 出向音频 SSRC 预分配：answer SDP 要在此之前宣告 a=ssrc，
     *  故不能等到首包再随机分配。两方向都预置，值互不相同且非 0。 */
    r->plan_out_ssrc[0] = nsbc_ssrc_random();
    r->plan_out_ssrc[1] = nsbc_ssrc_random();
    if (r->plan_out_ssrc[0] == 0)
        r->plan_out_ssrc[0] = 0x4e534243u; /* "NSBC" */
    if (r->plan_out_ssrc[1] == 0 || r->plan_out_ssrc[1] == r->plan_out_ssrc[0])
        r->plan_out_ssrc[1] = r->plan_out_ssrc[0] ^ 0x00000001u;
    for (int i = 0; i < 2; ++i) {
        r->fd_rtp[i] = r->fd_rtcp[i] = -1;
        r->fd_vrtp[i] = r->fd_vrtcp[i] = -1;
        ssrc_policy_cfg_t pc = {0};
        ssrc_policy_init(&r->pol[i], &pc);
        /* ★ P1-20 FIX: relay 启动时把 plan_out_ssrc[] 注册为 local_ssrc，
         * 让 ssrc_policy 的 SSRC 冲突检测（ssrc == local_ssrc → DROP）生效。
         * 之前 ssrc_policy_set_local() 全项目无调用点，冲突检测是死代码。 */
        if (r->plan_out_ssrc[i])
            ssrc_policy_set_local(&r->pol[i], r->plan_out_ssrc[i]);
    }
    uint16_t r0 = 0, c0 = 0, r1 = 0, c1 = 0;
    uint16_t v0 = 0, vc0 = 0, v1 = 0, vc1 = 0;
    int want_vid_a = (ports && (ports->want_video & 1)) != 0;
    int want_vid_b = (ports && (ports->want_video & 2)) != 0;
    int quad = 0;
    /*  A 腿视频端口：与 A 腿 audio 一起做连续四口分配（audio=r0/r0+1、
     *  video=r0+2/r0+3），满足 linphone 等 UA "video 挪到 audio+2" 的习惯；
     *  段内放不下连续四口时降级为仅分配音频对（视频与音频同端口）。
     *  quad 分配内部保证 video RTP 不越出 range_hi。 */
    if (want_vid_a) {
        if (ptable_alloc_quad_range(m->cfg.ptable, m->cfg.local_ip, r,
                                    range_lo, range_hi,
                                    &r0, &c0, &v0, &vc0) == NSBC_OK) {
            quad = 1;
            llog(LOG_INFO, "media",
                 "relay_start: quad #0 r0=%u c0=%u rv0=%u cv0=%u",
                 (unsigned)r0, (unsigned)c0, (unsigned)v0, (unsigned)vc0);
        } else {
            llog(LOG_WARN, "media",
                 "relay_start: alloc quad#0 FAILED (降级: 视频与音频同端口)");
            want_vid_a = 0;
        }
    }
    if (!quad) {
        llog(LOG_INFO, "media", "relay_start: before alloc pair #0");
        if (ptable_alloc_pair_range(m->cfg.ptable, m->cfg.local_ip, r,
                                    range_lo, range_hi, &r0, &c0) != NSBC_OK) {
            llog(LOG_ERR, "media", "relay_start: alloc #0 FAILED");
            free(r);
            return NSBC_NOSPC;
        }
        llog(LOG_INFO, "media", "relay_start: pair #0 r0=%u c0=%u", (unsigned)r0, (unsigned)c0);
    }
    llog(LOG_INFO, "media", "relay_start: before alloc pair #1");
    if (ptable_alloc_pair_range(m->cfg.ptable, m->cfg.local_ip, r,
                                range_lo, range_hi, &r1, &c1) != NSBC_OK) {
        llog(LOG_ERR, "media", "relay_start: alloc #1 FAILED, releasing #0");
        ptable_release_pair(m->cfg.ptable, m->cfg.local_ip, r0);
        if (want_vid_a)
            ptable_release_pair(m->cfg.ptable, m->cfg.local_ip, v0);
        free(r);
        return NSBC_NOSPC;
    }
    llog(LOG_INFO, "media", "relay_start: pair #1 r1=%u c1=%u", (unsigned)r1, (unsigned)c1);
    if (want_vid_b) {
        if (ptable_alloc_pair_range(m->cfg.ptable, m->cfg.local_ip, r,
                                    range_lo, range_hi, &v1, &vc1) != NSBC_OK) {
            llog(LOG_WARN, "media", "relay_start: alloc video#1 FAILED (降级: 视频与音频同端口)");
            want_vid_b = 0;
        } else {
            llog(LOG_INFO, "media", "relay_start: video#1 rv1=%u cv1=%u", (unsigned)v1, (unsigned)vc1);
        }
    }
    r->rtp_port[0] = r0;
    r->rtp_port[1] = r1;
    r->vrtp_port[0] = want_vid_a ? v0 : 0;
    r->vrtp_port[1] = want_vid_b ? v1 : 0;
    /* P0 relay 纯 IPv4：dualstack=0 避免 v4-mapped family 不匹配
     * （recvfrom 返回 sockaddr_in6 但 peer 为 sockaddr_in → nsbc_sa_eq_addr
     * family 比较直接失败，所有 RTP 被 drop）。 */
    net_udp_cfg_t uc = {0, 0, 0, 0, 0};
    llog(LOG_INFO, "media", "relay_start: before udp_open rtp0");
    r->fd_rtp[0] = net_udp_open(m->cfg.local_ip, r0, &uc);
    llog(LOG_INFO, "media", "relay_start: rtp0 fd=%d", r->fd_rtp[0]);
    r->fd_rtcp[0] = net_udp_open(m->cfg.local_ip, c0, &uc);
    llog(LOG_INFO, "media", "relay_start: rtcp0 fd=%d", r->fd_rtcp[0]);
    if (want_vid_a) {
        r->fd_vrtp[0] = net_udp_open(m->cfg.local_ip, v0, &uc);
        r->fd_vrtcp[0] = net_udp_open(m->cfg.local_ip, vc0, &uc);
        llog(LOG_INFO, "media", "relay_start: vrtp0 fd=%d vrtcp0 fd=%d",
             r->fd_vrtp[0], r->fd_vrtcp[0]);
    }
    r->fd_rtp[1] = net_udp_open(m->cfg.local_ip, r1, &uc);
    llog(LOG_INFO, "media", "relay_start: rtp1 fd=%d", r->fd_rtp[1]);
    r->fd_rtcp[1] = net_udp_open(m->cfg.local_ip, c1, &uc);
    llog(LOG_INFO, "media", "relay_start: rtcp1 fd=%d", r->fd_rtcp[1]);
    if (want_vid_b) {
        r->fd_vrtp[1] = net_udp_open(m->cfg.local_ip, v1, &uc);
        r->fd_vrtcp[1] = net_udp_open(m->cfg.local_ip, vc1, &uc);
        llog(LOG_INFO, "media", "relay_start: vrtp1 fd=%d vrtcp1 fd=%d",
             r->fd_vrtp[1], r->fd_vrtcp[1]);
    }
    if (r->fd_rtp[0] < 0 || r->fd_rtp[1] < 0) {
        llog(LOG_WARN, "media",
             "relay_start: UDP open FAIL rtp0=%d rtp1=%d",
             r->fd_rtp[0], r->fd_rtp[1]);
        rtp_relay_stop(r);
        return NSBC_ERR;
    }
    /*  视频 socket 打开失败 → 该腿降级为与音频共用端口，
     *  绝不能广告一个没有 socket 的视频端口。 */
    for (int i = 0; i < 2; ++i) {
        int want = (i == 0) ? want_vid_a : want_vid_b;
        if (want && r->fd_vrtp[i] < 0) {
            llog(LOG_WARN, "media",
                 "relay_start: video socket#%d open FAIL → 降级共用音频端口", i);
            if (r->fd_vrtcp[i] >= 0) {
                close(r->fd_vrtcp[i]);
                r->fd_vrtcp[i] = -1;
            }
            ptable_release_pair(m->cfg.ptable, m->cfg.local_ip, r->vrtp_port[i]);
            r->vrtp_port[i] = 0;
            if (i == 0) want_vid_a = 0; else want_vid_b = 0;
        }
    }
    llog(LOG_DEBUG, "media",
         "relay_start: OK r0=%d r1=%d fd0=%d fd1=%d local_ip=%s (defer arm)",
         r0, r1, r->fd_rtp[0], r->fd_rtp[1],
         m->cfg.local_ip ? m->cfg.local_ip : "(null)");
    /*  RACE-FIX: 延迟 reactor_add — 先构造 relay（open fd + alloc port），
     * 但不注册 reactor。offer_hook/answer_hook 在 dtls_server_create + admit_ssrc
     * 等所有初始化完成后再调 rtp_relay_arm 一次性注册。
     * 之前 relay_start 里先 reactor_add，reactor 线程立刻能收 STUN record
     * 触发 relay_cb，但此时 e->dtls[] / r->pol[] 还没初始化好 → data race
     * → SRTP 密文被当明文转发/SSRC 预登记半写 → 概率性单向视频。 */
    r->armed = 0;
    ports->a_rtp = r0; /* 对 A 广告（answer_hook 改写 answer 时用） */
    ports->a_rtcp = c0;
    ports->b_rtp = r1; /* 对 B 广告（offer_hook 改写 offer 时用） */
    ports->b_rtcp = c1;
    ports->a_vrtp = r->vrtp_port[0];
    ports->a_vrtcp = want_vid_a ? vc0 : 0;
    ports->b_vrtp = r->vrtp_port[1];
    ports->b_vrtcp = want_vid_b ? vc1 : 0;
    *out = r;
    return NSBC_OK;
}

/* P3: reactor_call 批量 arm/stop 目标函数。
 *
 * reactor_add/del 必须在 reactor owner 线程执行（P1 编译开关已防护）。
 * 批量提交代替 4 次跨线程调用，降低延迟。
 * 更重要的是：del + 后续 callback/fd close 在同一 owner 线程串行化——
 * 修复了之前 stop() 从业务线程 free relay 而 relay_cb 还在跑的 race。 */
/* F-11 修复：检查每次 reactor_add 返回值；部分失败时回滚已成功的 add。
 * 之前无条件 armed=1 导致部分 fd 注册失败时调用方仍认为 relay 完整 armed。 */
static int relay_batch_arm_fn(void *arg)
{
    rtp_relay_t *r = (rtp_relay_t *)arg;
    if (!r) return NSBC_INVAL;
    /* 并发 stop 先于 arm 到达 owner 时不再注册已废弃 relay */
    if (__atomic_load_n(&r->dead, __ATOMIC_ACQUIRE)) return NSBC_ERR;
    if (__atomic_load_n(&r->armed, __ATOMIC_ACQUIRE)) return NSBC_OK;
    reactor_t *target = r->home_reactor;
    if (!target) return NSBC_INVAL;

    /* DEBUG 2026-11-13: 诊断 reactor_add 是否真的执行 + 返回值 */
    llog(LOG_NOTICE, "media",
         "relay_batch_arm_fn ENTER r=%p target=%p home_reactor=%p armed=%d "
         "fd_rtp[0]=%d fd_rtp[1]=%d fd_rtcp[0]=%d fd_rtcp[1]=%d",
         (void *)r, (void *)target, (void *)r->home_reactor,
         __atomic_load_n(&r->armed, __ATOMIC_RELAXED),
         r->fd_rtp[0], r->fd_rtp[1], r->fd_rtcp[0], r->fd_rtcp[1]);

    int rc;
    int ok_count = 0;
    int ok_fds[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };  /* 记录哪些 fd 注册成功用于回滚 */

    rc = reactor_add(target, r->fd_rtp[0], EPOLLIN, relay_cb, r);
    llog(LOG_NOTICE, "media", "reactor_add rtp[0]=%d rc=%d", r->fd_rtp[0], rc);
    if (rc != NSBC_OK) goto rollback;
    ok_fds[ok_count++] = r->fd_rtp[0];

    rc = reactor_add(target, r->fd_rtp[1], EPOLLIN, relay_cb, r);
    llog(LOG_NOTICE, "media", "reactor_add rtp[1]=%d rc=%d", r->fd_rtp[1], rc);
    if (rc != NSBC_OK) goto rollback;
    ok_fds[ok_count++] = r->fd_rtp[1];

    if (r->fd_rtcp[0] >= 0) {
        rc = reactor_add(target, r->fd_rtcp[0], EPOLLIN, relay_cb, r);
        if (rc != NSBC_OK) goto rollback;
        ok_fds[ok_count++] = r->fd_rtcp[0];
    }
    if (r->fd_rtcp[1] >= 0) {
        rc = reactor_add(target, r->fd_rtcp[1], EPOLLIN, relay_cb, r);
        if (rc != NSBC_OK) goto rollback;
        ok_fds[ok_count++] = r->fd_rtcp[1];
    }
    /* 明文腿的独立视频 RTP/RTCP 通道 */
    for (int i = 0; i < 2; ++i) {
        if (r->fd_vrtp[i] >= 0) {
            rc = reactor_add(target, r->fd_vrtp[i], EPOLLIN, relay_cb, r);
            if (rc != NSBC_OK) goto rollback;
            ok_fds[ok_count++] = r->fd_vrtp[i];
        }
        if (r->fd_vrtcp[i] >= 0) {
            rc = reactor_add(target, r->fd_vrtcp[i], EPOLLIN, relay_cb, r);
            if (rc != NSBC_OK) goto rollback;
            ok_fds[ok_count++] = r->fd_vrtcp[i];
        }
    }

    __atomic_store_n(&r->armed, 1, __ATOMIC_RELEASE);
    return NSBC_OK;

rollback:
    llog(LOG_WARN, "media",
         "relay_batch_arm: reactor_add failed rc=%d — rolling back %d succeeded",
         rc, ok_count);
    for (int i = ok_count - 1; i >= 0; --i)
        reactor_del(target, ok_fds[i]);
    return rc;
}

static int relay_batch_stop_fn(void *arg)
{
    rtp_relay_t *r = (rtp_relay_t *)arg;
    if (!r) return NSBC_INVAL;
    reactor_t *target = r->home_reactor;
    if (!target) return NSBC_INVAL;

    /* 在 reactor owner 线程里一次性删除所有 fd。
     * 删除后 epoll 不再触发这些 fd 的事件，已在本次 epoll_wait 里的事件会继续处理
     * 但 reactor_del 会把 slot 里的回调清除 → 安全。 */
    reactor_del(target, r->fd_rtp[0]);
    reactor_del(target, r->fd_rtp[1]);
    if (r->fd_rtcp[0] >= 0)
        reactor_del(target, r->fd_rtcp[0]);
    if (r->fd_rtcp[1] >= 0)
        reactor_del(target, r->fd_rtcp[1]);
    for (int i = 0; i < 2; ++i) {
        if (r->fd_vrtp[i] >= 0)
            reactor_del(target, r->fd_vrtp[i]);
        if (r->fd_vrtcp[i] >= 0)
            reactor_del(target, r->fd_vrtcp[i]);
    }
    __atomic_store_n(&r->armed, 0, __ATOMIC_RELEASE);
    return NSBC_OK;
}

/* reactor_call 在 stop 时持续失败（队列满/停机中）的兜底重投线程。
 * 非 reactor / ticker 回调，允许 20ms 休眠；slot 摘除成功前绝不释放 r。 */
/* AMR 仅支持 octet-align=1：远端 fmtp 显式声明 octet-align=0 时该候选不可用，
 * 选码阶段跳过以便回退到其它双向可编解码的 codec，绝不强写错误 fmtp 上线。 */
static int mb_fmtp_usable(codec_id_t cid, const char *sdp, size_t len, int pt)
{
    if (cid != CODEC_AMR_NB && cid != CODEC_AMR_WB) return 1;
    if (!sdp || len == 0 || pt < 0) return 1;
    char tag[32];
    int tn = snprintf(tag, sizeof(tag), "a=fmtp:%d", pt);
    if (tn <= 0 || (size_t)tn >= sizeof(tag)) return 0;
    const char *end = sdp + len;
    const char *p = sdp;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *eol = nl ? nl : end;
        const char *le = eol;
        if (le > p && le[-1] == '\r') --le;
        if ((size_t)(le - p) > (size_t)tn &&
            memcmp(p, tag, (size_t)tn) == 0 &&
            (p[tn] == ' ' || p[tn] == '\t')) {
            const char *q = p + tn;
            while (q < le) {
                while (q < le && (*q == ' ' || *q == '\t' || *q == ';')) ++q;
                if (q >= le) break;
                const char *ks = q;
                while (q < le && *q != ';') ++q;
                const char *ke = q;
                while (ke > ks && (ke[-1] == ' ' || ke[-1] == '\t')) --ke;
                if ((size_t)(ke - ks) == sizeof("octet-align=0") - 1 &&
                    memcmp(ks, "octet-align=0", sizeof("octet-align=0") - 1) == 0)
                    return 0;
            }
        }
        p = nl ? nl + 1 : end;
    }
    return 1;
}

static void *relay_stop_retry_thread(void *arg)
{
    rtp_relay_t *r = (rtp_relay_t *)arg;
    reactor_t *hr = r->home_reactor;
    int ok = 0;
    for (int i = 0; i < 1500; ++i) {
        if (reactor_call(hr, relay_batch_stop_fn, r) == NSBC_OK) {
            ok = 1;
            break;
        }
        usleep(20000);
    }
    if (ok) {
        mb__relay_unref(r);
    } else {
        /* 极端：owner 卡死超过 30s 且 loop 未退出 —— 保留 dead=1 空壳不释放，绝不 UAF */
        llog(LOG_ERR, "media",
             "relay_stop: give up slot detach r=%p reactor=%p — keep dead shell",
             (void *)r, (void *)hr);
    }
    return NULL;
}

/*  RACE-FIX: 延迟 arm — 所有 dtls 创建 + admit_ssrc 完成后才注册 reactor fd。
 *
 * P3 多 reactor：按 relay 起始端口 hash 路由到 reactor owner，
 * 通过 reactor_call 一次性批量注册（比 4 次跨线程调用延迟低）。
 * reactor_call 同步等待 owner 完成后才返回——arm 完成即表示 fd 已注册完毕。 */
static void rtp_relay_arm(bridge_mgr_t *m, rtp_relay_t *r)
{
    if (!m || !r || __atomic_load_n(&r->armed, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&r->dead, __ATOMIC_ACQUIRE))
        return;

    reactor_t *target = NULL;
    if (m->cfg.mgr) {
        /* P3: 多 reactor 模式——按 rtp_port[0] hash 路由 */
        uint64_t hk = r->rtp_port[0] + (uint64_t)r->rtp_port[1] * 31;
        unsigned rid = reactor_mgr_route(m->cfg.mgr, hk);
        target = reactor_mgr_get(m->cfg.mgr, rid);
        llog(LOG_DEBUG, "media", "relay_arm: hash_key=%llu → reactor[%u]",
             (unsigned long long)hk, rid);
    } else {
        /* 旧路径：单 reactor */
        target = m->cfg.re;
    }
    if (!target) return;

    r->home_reactor = target;
    int rc = reactor_call(target, relay_batch_arm_fn, r);
    if (rc != NSBC_OK) {
        llog(LOG_WARN, "media", "relay_arm: reactor_call rc=%d", rc);
        r->home_reactor = NULL;
    } else {
        llog(LOG_DEBUG, "media", "relay_arm: fd0=%d fd1=%d reactor_armed",
             r->fd_rtp[0], r->fd_rtp[1]);
    }
}

void rtp_relay_stop(rtp_relay_t *r)
{
    if (!r)
        return;

    /* 幂等 guard：只允许第一个 stopper 拆解，防止重入/并发二次进 reactor_call
     * 或重复释放生命周期引用（原 armed==0 && dead 判断在多线程下不原子）。 */
    if (__atomic_exchange_n(&r->stopping, 1, __ATOMIC_ACQ_REL) != 0) {
        llog(LOG_DEBUG, "media", "relay_stop: SKIP (already stopped) r=%p", (void *)r);
        return;
    }

    /*  P0-2 RACE-FIX: 先置 dead=1 再 reactor_call。
     * relay_recv_one for(;;) 循环每次迭代检查 dead，检测到立即 return。 */
    __atomic_store_n(&r->dead, 1, __ATOMIC_RELEASE);

    /* P3: 通过 reactor_call 在 reactor owner 线程里批量删除所有 fd。
     * reactor_call 同步等待——owner 执行完 reactor_del 才返回，之后 slot cb 已清 NULL。
     * #4 修复：删除旧的非 owner 直接 reactor_del fallback（与 reactor_wait 并发读写
     * slots[fd] 的 UAF 风险），失败时改重试 / 兜底线程异步重投，slot 摘除前绝不 close/free。 */
    if (r->home_reactor) {
        int rc = reactor_call(r->home_reactor, relay_batch_stop_fn, r);
        if (rc != NSBC_OK) {
            for (int k = 0; k < 32 && rc != NSBC_OK; ++k) {
                sched_yield();
                rc = reactor_call(r->home_reactor, relay_batch_stop_fn, r);
            }
            if (rc != NSBC_OK) {
                pthread_t th;
                if (pthread_create(&th, NULL, relay_stop_retry_thread, r) == 0) {
                    pthread_detach(th);
                    llog(LOG_WARN, "media",
                         "relay_stop: reactor_call rc=%d — retry thread takes over r=%p",
                         rc, (void *)r);
                    return;
                }
                /* 兜底线程也创建失败：保留 dead=1 空壳（slot cb 入口见 dead 直接返回），
                 * 不跨线程 reactor_del 也不 free，宁可驻留也不 UAF。 */
                llog(LOG_ERR, "media",
                     "relay_stop: reactor_call rc=%d & thread create fail — keep dead shell r=%p",
                     rc, (void *)r);
                return;
            }
        }
    }

    /* 到这里：r 的 fd 均已从 home_reactor 摘除（或从未 arm / home_reactor 为空）。 */
    if (r->home_reactor &&
        reactor_is_current(r->home_reactor) &&
        __atomic_load_n(&r->in_cb, __ATOMIC_ACQUIRE) > 0) {
        /* #1 DTMF/IVR 重入：当前仍在 relay_cb → relay_recv_one 栈内，r 及其资源
         * 原样保留给栈上剩余代码安全使用；生命周期引用挂到 relay_cb 退出再 drop。 */
        __atomic_store_n(&r->stop_pending, 1, __ATOMIC_RELEASE);
        return;
    }

    /* 非重入路径：跨线程 reactor_call 返回时已构成屏障（owner 不在任何 relay_cb 内，
     * 且 slot cb 已清 NULL）；生命周期引用 drop 后若无外部临时引用则同步释放 r。 */
    mb__relay_unref(r);
}

void rtp_relay_set_peer_a(rtp_relay_t *r, const nsbc_sa_t *sa)
{
    /* A 的报文收在 fd_rtp[0]：answer 对 A 广告 a_rtp(r0)，
     * A 按 SDP 发往 r0 → relay 侧 0 收到（上轮端口方向修正后 peer
     * 设置必须同步，否则两侧包全被 peer 检查丢弃）。 */
    r->peer[0] = *sa;
    r->latch[0] = *sa;
    r->have_peer[0] = 1;
    __atomic_store_n(&r->d_latched[0], 1, __ATOMIC_RELEASE);
}
void rtp_relay_set_peer_b(rtp_relay_t *r, const nsbc_sa_t *sa)
{
    /* B 的报文收在 fd_rtp[1]：offer 对 B 广告 b_rtp(r1)。 */
    r->peer[1] = *sa;
    r->latch[1] = *sa;
    r->have_peer[1] = 1;
    __atomic_store_n(&r->d_latched[1], 1, __ATOMIC_RELEASE);
}

/*  视频 m-line 的对端地址（明文腿专用）。与 set_peer_a/b 分开记录，
 *  避免 audio 的端口被当成 video 的目标端口（反之亦然）。 */
void rtp_relay_set_peer_video(rtp_relay_t *r, int side, const nsbc_sa_t *sa)
{
    if (!r || side < 0 || side > 1 || !sa) return;
    r->vpeer[side] = *sa;
    r->vhave_peer[side] = 1;
}

/*  HA P3-2: failover rebuild 预填 SSRC 重写映射
 * 让 STANDBY→ACTIVE 新建的 relay 对同一路 UA 发同样的 out SSRC —
 * UA 侧（软电话/WebRTC）不感知 SSRC 漂移，RTP session 不 drop。
 *
 * 预填只占 map[side].e[0] 一个槽（hint 指它），后续自动学习的新 SSRC
 * 会占 e[1..15]，不冲突。
 *
 * ⚠️ 必须在 rtp_relay_arm 之前调用 — 否则 relay thread 并发读写 smap。 */
void rtp_relay_preset_ssrc(rtp_relay_t *r, int side,
                           uint32_t in_ssrc, uint32_t out_ssrc)
{
    if (!r || side < 0 || side > 1 || !in_ssrc || !out_ssrc) return;
    smap_t *m = &r->map[side];
    m->e[0].used = 1;
    m->e[0].in   = in_ssrc;
    m->e[0].out  = out_ssrc;
    m->hint = 0;
    /* OAM view 也反映预填值 — UA-A 发来的 SSRC 是 in_ssrc；
     * relay 发往对侧的是 out_ssrc */
    __atomic_store_n(&r->d_in_ssrc[side],  in_ssrc,  __ATOMIC_RELEASE);
    __atomic_store_n(&r->d_out_ssrc[side], out_ssrc, __ATOMIC_RELEASE);
}

uint64_t rtp_relay_pkts(const rtp_relay_t *r)
{
    return r ? r->pkts : 0;
}
uint64_t rtp_relay_drops(const rtp_relay_t *r)
{
    return r ? r->drops : 0;
}

/* REQ-ORIGINATE-003 &echo：开启/关闭 RTP 环回。
 * on=1：relay_recv_one 把 side 收到的 RTP 发回 side 自己（side→side）。
 *      两侧各自环回自己的 peer，实现"通话方听到自己回声"。
 * on=0：恢复正常 side→other 转发。
 * 调用时机：b2b_originate B 腿 LEG_CONFIRMED 之后，OAM 线程调。
 * 线程安全：echo_mode 是普通 int，仅在外部模块设置一次（B 腿 confirm 后）
 * + 媒体线程在 relay_recv_one 里读 —— RCU-like 单次写入，原子性不要求，
 * 允许一两包在"切换瞬间"走错方向（下一个 recv 循环即生效）。 */
void rtp_relay_set_echo(rtp_relay_t *r, int on)
{
    if (!r) return;
    int want = on ? 1 : 0;
    if (r->echo_mode == want) return;  /* 幂等 */
    r->echo_mode = want;
    llog(LOG_INFO, "relay", "echo_mode %d (call bridge)", want);
}

/*  HA P3-3: failover rebuild — 把 ACTIVE 侧 SRTP session 挂进新 relay
 * 调用者（b2b_repl_rebuild_from_buf）保证 side ∈ [0,1] 且在 arm relay 之前 */
void rtp_relay_set_srtp(rtp_relay_t *r, int side, nsbc_srtp_sess_t *sr)
{
    if (!r || side < 0 || side > 1) return;
    r->srtp[side] = sr;
}

/* ------------------------------------------------------------------ */
/* b2bua 挂接                                                           */
/* ------------------------------------------------------------------ */
static void parse_media_addr(const char *sdp, size_t len, char *ip,
                             size_t ipsz, uint16_t *port)
{
    sdp_t s;
    memset(ip, 0, ipsz);
    *port = 0;
    int rc = sdp_parse(&s, sdp, len);
    if (rc != NSBC_OK)
        return;
    for (int i = 0; i < s.nmedia; ++i) {
        const sdp_conn_t *c = sdp_media_effective_conn(&s, &s.media[i]);
        if (c && c->addr.p) {
            size_t n = c->addr.len < ipsz - 1 ? c->addr.len : ipsz - 1;
            memcpy(ip, c->addr.p, n);
            ip[n] = '\0';
            *port = (uint16_t)s.media[i].port;
            return;
        }
    }
}

/*  RFC1918/CGNAT/回环判断 —— 用于"对端 SDP 宣告的是私网地址，服务器不可达"
 *  的兜底（offer_hook 里改用信令源 IP 作为 RTP 目标）。 */
static int mb_ipv4_is_private(const char *ip)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    if (!ip || !ip[0])
        return 0;
    if (sscanf(ip, "%u.%u.%u.%u", &a, &b, &c, &d) != 4)
        return 0;
    if (a == 0 || a == 10 || a == 127)
        return 1;
    if (a == 100 && b >= 64 && b <= 127)   /* CGNAT 100.64/10 */
        return 1;
    if (a == 169 && b == 254)              /* link-local */
        return 1;
    if (a == 172 && b >= 16 && b <= 31)
        return 1;
    if (a == 192 && b == 168)
        return 1;
    return 0;
}

/* 某条腿对端的信令源 IP（0=A / 1=B）。非 b2b 呼叫 / 非 IPv4 → 空串。
 * 与 offer_hook / answer_hook 既有 NAT 兜底同口径：
 * b2b_call_is_alive 先校验 call_key 没被释放，再读 leg[].dst。 */
static void mb_leg_sip_peer_ip(void *call, int leg, char *out, size_t outsz)
{
    b2b_call_t *bc;
    if (!out || outsz == 0)
        return;
    out[0] = '\0';
    if (!call || (leg != 0 && leg != 1))
        return;
    bc = b2b_call_is_alive(call) ? (b2b_call_t *)call : NULL;
    if (!bc || bc->leg[leg].dst.ss.ss_family != AF_INET)
        return;
    inet_ntop(AF_INET,
              &((const struct sockaddr_in *)&bc->leg[leg].dst.ss)->sin_addr,
              out, outsz);
}

/* SDP c= / ICE candidate 通告给某条腿的媒体地址。
 * 原实现一律用 profile.external_rtp_ip（SBC 在 NAT 后的公网映射），同一份
 * 地址也被通告给内网端点：内网端点按 SDP 把 RTP 发往公网 IP，家宽/企业
 * 网关普遍不做 RTP 端口映射/hairpin → 包到不了 nsbcd，comedia latch 学不到
 * 真实地址，服务器也不回包 → 双向静音（现场：LAN 内 nsip 客户端呼叫
 * 3500 会议，nsbcd 侧 relay 始终 latched[0]=0，客户端 recv=0）。
 * 规则：该腿对端的信令源是私网（内网直达）→ 通告 local_ip；
 *       对端在公网 → 保持 external_rtp_ip（NAT 场景必需）。 */
static const char *mb_sdp_adv_ip(const bridge_mgr_t *m, const cnode_t *e,
                                 int side)
{
    const char *local = m->cfg.local_ip;
    char peer[64] = "";
    mb_leg_sip_peer_ip(e ? e->call : NULL, side, peer, sizeof(peer));
    if (local && local[0] && peer[0] && mb_ipv4_is_private(peer)) {
        if (e && e->external_rtp_ip[0]) {
            static __thread int adv_diag = 0;
            if (adv_diag++ < 8)
                llog(LOG_INFO, "media",
                     "SDP_ADV_IP side=%d peer=%s 内网 → 通告 local_ip=%s"
                     "（忽略 external_rtp_ip=%s）",
                     side, peer, local, e->external_rtp_ip);
        }
        return local;
    }
    return (e && e->external_rtp_ip[0]) ? e->external_rtp_ip : local;
}

/*  构造 WebRTC 腿的 ICE 附件（per-section 注入的公共实现）。
 *
 *  历史 bug：原来每个 candidate 只广告一个"推断出来的"地址
 *  （对端私网→local_ip，否则 external_rtp_ip）。WebRTC 分机走 WS 接入，
 *  传输层没有 UDP 信令对端，mb_leg_sip_peer_ip() 返回空 → 推断失败 →
 *  退回 external_rtp_ip。内网浏览器拿到 NAT 后的公网映射地址后连不上
 *  （家宽/企业网关不做 UDP hairpin），STUN/DTLS 一个包都到不了服务器，
 *  iceDisconnected → 20 多秒后客户端主动挂断，表现为"接通但没音视频"。
 *  反过来，公网浏览器也连不到内网 local_ip。
 *
 *  ICE 本来就允许一次广告多个候选、由客户端并发做连通性检查，所以这里
 *  同时广告「relay 实际绑定的本机地址」和「profile 配置的外网映射地址」，
 *  由 ICE 自己选出可达的那条——接入方式（内网/公网、SIP/WebRTC）不再需要
 *  在代码里区分。 */
static int mb_ice_extra_build(const bridge_mgr_t *m, const cnode_t *e, int side,
                              uint16_t port, const char *setup,
                              char *buf, size_t cap)
{
    const dtls_cfg_t *dcp;
    if (!m || !e || !e->dtls[side] || !buf || cap < 128)
        return 0;
    dcp = dtls_server_cfg((const dtls_server_t *)e->dtls[side]);
    if (!dcp)
        return 0;

    int off = snprintf(buf, cap,
                       "a=ice-ufrag:%s\r\n"
                       "a=ice-pwd:%s\r\n"
                       "a=fingerprint:sha-256 %s\r\n"
                       "a=setup:%s\r\n",
                       dcp->ice_ufrag, dcp->ice_pwd, dcp->fp_sha256,
                       setup ? setup : "passive");
    if (off <= 0 || (size_t)off >= cap)
        return -1;

    const char *local = m->cfg.local_ip;
    const char *ext = (e->external_rtp_ip[0] &&
                       (!local || strcmp(e->external_rtp_ip, local) != 0))
                      ? e->external_rtp_ip : NULL;
    int k = 0;
    if (local && local[0] && strcmp(local, "0.0.0.0") != 0) {
        off += snprintf(buf + off, cap - (size_t)off,
                        "a=candidate:%d 1 udp 2113937151 %s %u typ host\r\n",
                        ++k, local, (unsigned)port);
    }
    if (ext && ext[0]) {
        off += snprintf(buf + off, cap - (size_t)off,
                        "a=candidate:%d 1 udp 1694498815 %s %u typ host\r\n",
                        ++k, ext, (unsigned)port);
    }
    if (k == 0) {
        const char *adv = mb_sdp_adv_ip(m, e, side);
        off += snprintf(buf + off, cap - (size_t)off,
                        "a=candidate:1 1 udp 2113937151 %s %u typ host\r\n",
                        adv ? adv : "0.0.0.0", (unsigned)port);
    }
    if (off <= 0 || (size_t)off >= cap)
        return -1;
    return off;
}

static cnode_t *entry_get(bridge_mgr_t *m, void *call)
{
    br_shard_t *s = &m->sh[ptr_shard(call)];
    pthread_mutex_lock(&s->lock);
    cnode_t *e = entry_find(m, call);
    if (e) {
        pthread_mutex_unlock(&s->lock);
        return e;
    }
    e = calloc(1, sizeof(*e));
    if (!e) {
        pthread_mutex_unlock(&s->lock);
        return NULL;
    }
    e->call = call;
    e->mode = MB_RELAY;
    e->xcode_src_pt[0] = e->xcode_src_pt[1] = 0xFF;
    e->xcode_dst_pt[0] = e->xcode_dst_pt[1] = 0xFF;
    e->neg_a_pt = e->neg_b_pt = 0xFF;
    e->dir[0] = e->dir[1] = SDP_DIR_SENDRECV;
    e->next = s->head;
    s->head = e;
    pthread_mutex_unlock(&s->lock);
    return e;
}


int bridge_offer_hook(void *call, const char *in, size_t inlen,
                      char *out, size_t outsz, void *ud)
{
    bridge_mgr_t *m = ud;
    mb_mode_t mode;
    bridge_decide(m, in, inlen, NULL, 0, &mode);
    cnode_t *e = entry_get(m, call);
    if (!e) {
        llog(LOG_WARN, "media", "offer_hook: entry_get NOMEM call=%p", call);
        return NSBC_NOMEM;
    }
    /*  第 1 项：保存 A 原始 offer —— answer_hook 逐腿终结时据此重建
     * "回给 A 的 answer"。每次 offer（含 re-INVITE）都覆盖；malloc 失败
     * 则清空，绝不让 answer_hook 用到陈旧 SDP。同时复位上一轮的终结结果。 */
    e->neg_valid = 0;
    e->neg_a_pt = e->neg_b_pt = 0xFF;
    e->neg_v_valid = 0;
    e->neg_v_a_pt = e->neg_v_b_pt = 0xFF;
    e->neg_v_a_cid = e->neg_v_b_cid = CODEC_NONE;
    {
        char *cp = NULL;
        if (in && inlen) {
            cp = (char *)malloc(inlen + 1);
            if (cp) {
                memcpy(cp, in, inlen);
                cp[inlen] = '\0';
            }
        }
        free(e->a_offer_sdp);
        e->a_offer_sdp = cp;
        e->a_offer_len = cp ? inlen : 0;
    }
    /*  RFC 3312 Precondition 前提条件门控：
     * profile->enable_precondition=0（企业 PBX 等场景关闭）→ 永远置 0，gate 常开；
     * profile=NULL（无归属 profile）→ 默认关闭（普通 PSTN/SIP 中继场景）。
     * 只有显式 enable_precondition=1 的 profile 才解析 a=des/a=curr。 */
    e->precond_active = 0;
    e->precond_met = 0;
    {
        /*  三层守卫：cfg（无）→ force_precondition (dialplan 三态) → profile.enable_precondition
         *  REQ-ARCH-011：call_key 由 signaling 创建、media 仅消费。异步 resolve
         *  期间呼叫可能已被 call_destroy 归还 slab 并复用，此时强转会读到垃圾
         *  （实测 prof 读到 SDP 文本 "a=rtcp-f" 导致 SIGSEGV）。必须先做 magic
         *  存活校验，未通过则视为"无呼叫上下文"，按默认关处理。 */
        b2b_call_t *bc = b2b_call_is_alive(call) ? (b2b_call_t *)call : NULL;
        if (!bc && call) {
            /* 诊断：call_key 非空但 magic 不匹配 → 陈旧/被复用指针。
             * 这里绝不解引用，仅限频告警，便于定位呼叫生命周期问题。 */
            static uint32_t stale_n = 0;
            uint32_t sn = __atomic_add_fetch(&stale_n, 1, __ATOMIC_RELAXED);
            if (sn == 1 || sn % 100 == 0)
                llog(LOG_WARN, "media",
                     "offer_hook: call_key stale (total=%u) — 跳过 precondition 解析", sn);
        }
        sip_profile_t *pr = bc ? bc->prof : NULL;
        int prof_en = (pr && pr->enable_precondition) ? 1 : 0;  /* profile NULL 默认关 */
        int force_f = bc ? bc->force_precondition : 0;
        int enabled = (force_f == 1) ? 1 : (force_f == 2 ? 0 : prof_en);
        if (enabled && inlen > 0) {
            sdp_t s; memset(&s, 0, sizeof(s));
            if (sdp_parse(&s, in, inlen) == NSBC_OK && s.nmedia > 0) {
                e->precond_active = (uint8_t)sdp_media_preconditions_active(&s.media[0]);
                if (e->precond_active)
                    llog(LOG_INFO, "media", "offer_hook: precondition ACTIVE (wait answer met)");
            }
        }
    }
    /*  REQ-NAT-002：per-call NAT 公网 RTP IP —— offer 阶段查一次缓存到 cnode，
     * answer_hook 直接复用。profile 没配 → external_rtp_ip 空字符串 → fallback local_ip */
    e->external_rtp_ip[0] = '\0';
    if (m->cfg.call_external_rtp_ip) {
        const char *nip = m->cfg.call_external_rtp_ip(m->cfg.call_external_rtp_ip_ud, call);
        if (nip && nip[0]) {
            snprintf(e->external_rtp_ip, sizeof(e->external_rtp_ip), "%s", nip);
            llog(LOG_INFO, "media", "offer_hook: NAT ext_rtp_ip=[%s]", nip);
        } else {
            llog(LOG_INFO, "media", "offer_hook: NAT ext_rtp_ip EMPTY (profile not set)");
        }
    }

    /*  REQ-DTLS-001 方向感知 + REQ-MEDIA-DP-001 rule override
     * a_ws —— offer SDP 带 WebRTC 特征 → A 腿是浏览器；
     * b_ws —— call_b_is_ws 回调从 leg[1] 反查 B 腿注册类型。
     * 三层决策，依次应用：
     *   ① 腿组合硬约束（webRTC 腿不能走明文 RELAY）：
     *      mixed_ws → 强制 SRTP_RELAY，rule=bypass 无效（打 WARN）
     *      both_ws + mode=RELAY（明文 relay） → 强制 SRTP_RELAY
     *        （明文 relay 无法终结 DTLS，浏览器 SDP 端口/媒体类型对不上会 488）
     *      both_ws + mode=BYPASS + rule=auto → 强制 SRTP_RELAY
     *        （auto 保守锚定，公网 ICE 穿透经常失败丢媒体；
     *         rule=bypass 时才放开让浏览器 P2P）
     *   ② rule override（rule=auto(0) 时不动）：
     *      rule=bypass → 强制 BYPASS（both_ws 时让浏览器 P2P，明文腿时直连）
     *      rule=relay → 强制 SRTP_RELAY（both_ws）或 RELAY（明文腿）
     */
    const int a_ws = is_webrtc_sdp(in, inlen);
    int b_ws = 0;
    if (m->cfg.call_b_is_ws)
        b_ws = m->cfg.call_b_is_ws(m->cfg.call_b_is_ws_ud, call);
    const int mixed_ws = (a_ws != b_ws);   /* 恰好一侧 WebRTC */
    const int both_ws  = (a_ws && b_ws);   /* 两侧都是 WebRTC */

    /*  存端点 WebRTC 标志到 cnode——answer_hook 需要读取，
     * 独立于 dtls[]（Phase C SRTP_RELAY 下双侧都创建 DTLS server，
     * 不再能从 dtls[] 反推端点类型）。 */
    e->a_ws = (uint8_t)a_ws;
    e->b_ws = (uint8_t)b_ws;

    /*  数 A 原始 offer 的 m= 段数（RFC 3264 answer 段数对齐用）。
     * offer_hook 为 WebRTC B 追加 rejected video m-line 后段数 +1，
     * 浏览器 answer 会原样回显 → answer_hook 需要按 a_mlcount 截断。 */
    {
        int mc = 0;
        const char *mp = in;
        const char *mend = in + inlen;
        while (mp < mend) {
            const char *me = memchr(mp, '\n', (size_t)(mend - mp));
            const char *mle = me ? me : mend;
            size_t mll = (size_t)(mle - mp);
            if (mll >= 2 && mp[0] == 'm' && mp[1] == '=') ++mc;
            mp = me ? me + 1 : mend;
        }
        e->a_mlcount = (uint8_t)mc;
    }

    uint8_t rule_mm = 0;  /* 默认 auto */
    if (m->cfg.call_media_mode)
        rule_mm = m->cfg.call_media_mode(m->cfg.call_media_mode_ud, call);

    /* ① 硬约束
     * mixed_ws (混合 WebRTC + SIP 明文) 强制 MB_RELAY：
     *   - WebRTC 侧 DTLS-SRTP 由 bridge 终结
     *   - SIP 侧走 RTP/AVP 明文
     *   - bridge 做 SRTP↔RTP 加解密转换
     *   - 绝不能用 MB_SRTP_RELAY —— SRTP_RELAY 要求两端都是 WebRTC/DTLS-SRTP，
     *     SIP 明文端不支持 DTLS，会导致 media bridge 卡死在等待 ClientHello。
     * both_ws (两端都是 WebRTC) 才强制 MB_SRTP_RELAY。 */
    if (mixed_ws) {
        if (rule_mm == 1)
            llog(LOG_WARN, "media", "offer_hook: rule=bypass but mixed-leg WebRTC (ignored, forcing RELAY)");
        if (mode != MB_RELAY) {
            mode = MB_RELAY;
            llog(LOG_INFO, "media", "offer_hook: mixed WebRTC leg → force RELAY (WebRTC DTLS + SIP RTP/AVP via SRTP↔RTP bridge)");
        }
    }
    if (both_ws && rule_mm == 0) {
        /* auto 模式下 both_ws 强制 SRTP_RELAY——保守锚定，让 SBC 终结两侧 DTLS；
         * 只有 rule=bypass 才放开 P2P（rule=relay 也走 SRTP_RELAY，下方 override 处理） */
        if (mode != MB_SRTP_RELAY) {
            llog(LOG_INFO, "media", "offer_hook: both WebRTC auto → SRTP_RELAY (was %d)", mode);
            mode = MB_SRTP_RELAY;
        }
    }

    /* ② rule override（rule=auto(0) 时跳过） */
    if (rule_mm == 1) {  /* rule=bypass */
        if (mixed_ws) {
            /* 混合腿 rule=bypass 已在上面打 WARN，此处不动 mode（已被强制 RELAY） */
        } else {
            llog(LOG_INFO, "media", "offer_hook: rule→force BYPASS%s", both_ws ? " (WebRTC↔WebRTC P2P)" : "");
            mode = MB_BYPASS;
        }
    } else if (rule_mm == 2) {  /* rule=relay */
        llog(LOG_INFO, "media", "offer_hook: rule→force RELAY%s", both_ws ? " (WebRTC↔WebRTC DTLS termination)" : "");
        mode = both_ws ? MB_SRTP_RELAY : MB_RELAY;
    }

    e->mode = mode;
    llog(LOG_INFO, "media", "offer_hook: call=%p mode=%d a_ws=%d b_ws=%d "
         "local_ip=%s", call, mode, a_ws, b_ws,
         m->cfg.local_ip ? m->cfg.local_ip : "(null)");

    /* A 的媒体地址（relay 对端）；A=WebRTC 时见下方 set_peer 注释 */
    parse_media_addr(in, inlen, e->a_ip, sizeof(e->a_ip), &e->a_port);
    llog(LOG_INFO, "media", "offer_hook: parse_media_addr done, a_ip=%s a_port=%u",
         e->a_ip[0] ? e->a_ip : "(null)", (unsigned)e->a_port);

    /*  NAT 兜底（2026-11-23）：端点换到 NAT 后面后，SDP 的 c= 变成私网地址
     *  （如 10.0.0.137），服务器直接往这个地址发 RTP 是必然不可达的；
     *  而端点若又不先发 RTP（现场日志 latched[0]=0 持续 30s+），comedia
     *  latch 永远学不到真实地址 → 双向无声、无图。
     *  规则：SDP 私网 + 信令源是公网 → 用信令源 IP 替代（端口保留 SDP 值，
     *  家宽/4G NAT 普遍保端口）。一旦对端发出 RTP，latch 仍会覆盖成实测地址，
     *  因此这是纯兜底，不改变既有 comedia 行为。 */
    {
        /* magic 存活校验：call_key 陈旧时不解引用（见 offer_hook 注释）。 */
        b2b_call_t *bc0 = b2b_call_is_alive(call) ? (b2b_call_t *)call : NULL;
        char sip_src[64] = "";
        if (bc0 && bc0->leg[0].dst.ss.ss_family == AF_INET) {
            const struct sockaddr_in *sin0 =
                (const struct sockaddr_in *)&bc0->leg[0].dst.ss;
            inet_ntop(AF_INET, &sin0->sin_addr, sip_src, sizeof(sip_src));
        }
        if (sip_src[0] && mb_ipv4_is_private(e->a_ip) &&
            !mb_ipv4_is_private(sip_src)) {
            llog(LOG_WARN, "media",
                 "offer_hook: A SDP 私网地址 %s 不可达（信令源 %s，NAT 后）"
                 " → RTP 目标改用信令源 IP，端口保留 %u",
                 e->a_ip, sip_src, (unsigned)e->a_port);
            snprintf(e->a_ip, sizeof(e->a_ip), "%s", sip_src);
        }
    }

    /* 3.3：队列 hold 期已由 bridge_local_start 建 relay，A 腿 183 SDP 已通告
     * 该 relay 的 A 侧端口。此时建 B 腿必须复用同一 relay；若降级 BYPASS，
     * B 会拿到 A 的原始地址，与 183 通告不一致 → 媒体断流。 */
    if (e->relay && mode == MB_BYPASS) {
        llog(LOG_WARN, "media",
             "offer_hook: hold relay exists → force RELAY (bypass disabled) call=%p",
             call);
        mode = MB_RELAY;
        e->mode = mode;
    }

    if (mode == MB_BYPASS) {
        if (inlen >= outsz)
            return NSBC_NOSPC;
        memcpy(out, in, inlen);
        out[inlen] = '\0';
        return (int)inlen;
    }
    /* REQ-SIP-PROFILE-001：per-call RTP 端口段——组合根按 call_key 归属
     * profile 提供（回调内解引用，本层仅取值）；未注册/无归属 → (0,0)
     * 表默认段。段内耗尽回落表默认段（隔离失败不拆呼叫，仅失去隔离）。 */
    uint16_t rlo = 0, rhi = 0;
    if (m->cfg.call_port_range)
        m->cfg.call_port_range(m->cfg.call_port_range_ud, call, &rlo, &rhi);
    llog(LOG_INFO, "media", "offer_hook: port_range=%u-%u call_port_range=%p",
         (unsigned)rlo, (unsigned)rhi, (void *)m->cfg.call_port_range);

    relay_ports_t ports;
    memset(&ports, 0, sizeof(ports));
    /* 明文 A 腿 audio/video 各自独立端口；WebRTC 腿 BUNDLE 复用同一端口 */
    ports.want_video = (uint8_t)((a_ws ? 0 : 1) | (b_ws ? 0 : 2));
    if (e->relay) {
        /* 3.3：复用 hold 期 relay（端口已在 183 SDP 中通告给 A 腿） */
        ports.a_rtp  = rtp_relay_port(e->relay, 0);
        ports.b_rtp  = rtp_relay_port(e->relay, 1);
        ports.a_rtcp = (uint16_t)(ports.a_rtp ? ports.a_rtp + 1 : 0);
        ports.b_rtcp = (uint16_t)(ports.b_rtp ? ports.b_rtp + 1 : 0);
        ports.a_vrtp = rtp_relay_video_port(e->relay, 0);
        ports.b_vrtp = rtp_relay_video_port(e->relay, 1);
        e->local_media = 0;   /* 交接给 B 腿：不再按单腿 AI/discard 处理 */
        llog(LOG_INFO, "media",
             "offer_hook: reuse existing relay (hold/pre_answer/queue) call=%p "
             "a_rtp=%u b_rtp=%u",
             call, (unsigned)ports.a_rtp, (unsigned)ports.b_rtp);
    } else {
        llog(LOG_INFO, "media", "offer_hook: about to rtp_relay_start");
        if (rtp_relay_start(m, &e->relay, &ports, rlo, rhi) != NSBC_OK &&
            (rlo != 0 || rhi != 0)) {
            llog(LOG_WARN, "media",
                 "offer_hook: profile port range %u-%u exhausted, "
                 "fallback to default range", rlo, rhi);
            if (rtp_relay_start(m, &e->relay, &ports, 0, 0) != NSBC_OK) {
                llog(LOG_WARN, "media", "offer_hook: relay_start FAIL");
                return NSBC_NOSPC;
            }
        }
    }
    if (!e->relay) {
        llog(LOG_WARN, "media", "offer_hook: relay_start FAIL");
        return NSBC_NOSPC;
    }
    e->relay->node = e;
    llog(LOG_INFO, "media", "offer_hook: relay_start OK rtp0=%d rtp1=%d",
         ports.a_rtp, ports.b_rtp);
    /*  REQ-MEDIA-SSRC-003③：offer SDP 的 SSRC 预登记到 side=0（offer 来自 A 侧）。
     * 必须在 bridge_rewrite_sdp 之前（rewrite 剥 a=ssrc: 行）。 */
    admit_ssrc_from_sdp(e->relay, 0, in, inlen);
    if (e->a_ip[0] && !a_ws) {
        /* A=WebRTC 时不设固定 peer：ICE 实际源地址/端口与 SDP c=/m=
         * 可能不同（浏览器任选候选），该侧纯 latch 首包学习。 */
        nsbc_sa_t sa;
        if (nsbc_sa_from(&sa, e->a_ip, e->a_port, AF_UNSPEC) == NSBC_OK)
            rtp_relay_set_peer_a(e->relay, &sa);
        /* 视频 m-line 是独立端口，单独记录，避免与 audio 端口混用 */
        sdp_vsel_t va;
        if (sdp_video_select(in, inlen, &va) && va.port > 0 &&
            nsbc_sa_from(&sa, e->a_ip, (uint16_t)va.port, AF_UNSPEC) == NSBC_OK)
            rtp_relay_set_peer_video(e->relay, 0, &sa);
    }
    /* B 侧 INVITE 重写：offer SDP 告诉 B 把 RTP 发到 SBC 的 B 侧 relay 端口
     * （b_rtp=fd_rtp[1]）。方向决定改写形态——最终根据 mode+dtls 结果选：
     *   MB_BYPASS  → ASIS：透传原始 SDP（不改地址/proto）
     *   B=WebRTC   → WS：proto→SAVPF，剥 A 旧凭证后下方注入本侧新凭证；
     *   A=WebRTC   → PLAIN：消毒（proto→RTP/AVP + 剥 ICE/DTLS）给明文端；
     *   双明文     → ASIS：仅改地址端口。 */

    /* REQ-DTLS-001：SRTP_RELAY 模式 → 只给**端点是 WebRTC** 的那一侧建 DTLS server。
     *
     *  2026-10-16 关键修复：之前双侧无条件建 DTLS，导致 mixed_ws 下明文 SIP 侧
     * （side=1 朝 SIP，b_ws=0）也创建了 dtls_server。relay_recv_one 检测到
     * dtls[1] 非空 → srtp_lane=1，但 SIP 端发的是明文 RTP、永远不会发 DTLS
     * ClientHello → dtls_state 卡死 NOT_ESTABLISHED → srtp[1]=NULL → 所有 SIP
     * 发来的 RTP 被 drop 在 "SRTP-DROP-BEFORE-DTLS side=1"，媒体桥接彻底不通。
     *
     * 按端点类型条件创建：
     *   side=0 ↔ A 腿 ↔ a_ws 为真时才建 DTLS
     *   side=1 ↔ B 腿 ↔ b_ws 为真时才建 DTLS
     *   明文侧不建 → relay_recv_one 里 srtp_lane=0 → 明文字段直接转发。
     *
     * 边界情况：如果 b_ws=0 但 B 腿实际发了带 a=fingerprint 的 DTLS-SRTP answer
     * （某些 UDP SIP 端点也支持），answer_hook 里 is_webrtc_sdp(answer) 检测到后
     * 会补建 side=1 的 DTLS server —— 见 answer_hook 修复。 */
    if ((mode == MB_SRTP_RELAY || mode == MB_RELAY) && m->cfg.re) {
        dtls_cfg_t dc = {
            .srtp_profile_id = 0x0007, /* SRTP_AEAD_AES_128_GCM */
        };
        int any_dtls_ok = 0;
        /* side ↔ 端点绑定：side=0↔A(a_ws), side=1↔B(b_ws) */
        const int need_dtls_on_side[2] = { a_ws, b_ws };
        for (int side = 0; side < 2; ++side) {
            if (!need_dtls_on_side[side])
                continue; /* 明文侧跳过，不建 DTLS server */
            /*  已存在的 DTLS server 同样算“可用”：re-INVITE/会话刷新时
             *  dtls[side] 通常早已由首 INVITE 建好，这里直接 continue 会让
             *  any_dtls_ok 保持 0 → 误判“无可用终结器”降级 BYPASS →
             *  发给 WebRTC 的 offer 退回明文 SDP → 浏览器回 488 →
             *  905s 左右会话刷新失败、双方挂断（15 分 11 秒问题）。 */
            if (e->dtls[side]) {
                any_dtls_ok = 1;
                continue;
            }
            dtls_server_t *ds = NULL;
            if (dtls_server_create(e->relay->fd_rtp[side], DTLS_ROLE_SERVER,
                                   &dc, &ds) == NSBC_OK) {
                e->dtls[side] = ds;
                any_dtls_ok = 1;
                llog(LOG_INFO, "dtls", "SRTP_RELAY: dtls[%d] on fd=%d "
                     "(side=%d, ws=%d)", side, e->relay->fd_rtp[side],
                     side, need_dtls_on_side[side]);
                /* side=0 的 peer fingerprint 在 offer SDP 里，立即注入 */
                if (side == 0)
                    inject_peer_fp(ds, in, inlen);
            } else {
                llog(LOG_WARN, "dtls", "dtls_server_create FAIL on fd=%d "
                     "(side=%d) — DTLS-SRTP 不可用",
                     e->relay->fd_rtp[side], side);
            }
        }
        /*  降级条件：只有**需要 DTLS 的那侧**真的建失败才降级。
         *   both_plain（need_dtls=[0,0]）→ 明文 RELAY，**不降级**！
         *   mixed_ws 下一侧 DTLS 成功就够了。
         *
         *  2026-11-13 修复：之前 !any_dtls_ok 把 both_plain 也降级了，
         *   导致 sipp↔sipp 全明文场景永远走 BYPASS → relay 不 arm →
         *   rec_feed_hook 不触发 → recording bytes=0。 */
        const int need_any_dtls = need_dtls_on_side[0] || need_dtls_on_side[1];
        if (!any_dtls_ok && need_any_dtls) {
            llog(LOG_WARN, "media",
                 "DTLS-SRTP 无可用终结器 — 降级 BYPASS 让两端直连 "
                 "(need_dtls=[%d,%d])",
                 need_dtls_on_side[0], need_dtls_on_side[1]);
            if (e->relay) {
                rtp_relay_t *old_r = e->relay;
                /* 先在 shard 锁内摘除 e->relay 再 stop：持 shard 锁读 e->relay 的
                 * OAM/diag 查询不会再拿到即将释放的 r */
                br_shard_t *s = &m->sh[ptr_shard(call)];
                pthread_mutex_lock(&s->lock);
                e->relay = NULL;
                pthread_mutex_unlock(&s->lock);
                rtp_relay_stop(old_r);
                cnode_destroy_dtls(e);
            }
            e->mode = MB_BYPASS;
            /*  降级后必须立即按 BYPASS 返回原始 SDP。
             *  原实现只改 e->mode 继续往下走：b_ws 时下方 “ICE/DTLS 注入”
             *  会解引用 e->dtls[1]（此处必为 NULL）→ snprintf("%s", dcp->…)
             *  段错误。re-INVITE/会话刷新（Session-Expires=1800 → 900s 刷新）
             *  走进该分支必崩，表现为“15 分钟后通话被挂断 + nsbcd core dump”。 */
            mode = MB_BYPASS;
            if (inlen >= outsz)
                return NSBC_NOSPC;
            memcpy(out, in, inlen);
            out[inlen] = '\0';
            return (int)inlen;
        }
    }
    /*  RACE-FIX: dtls 创建 + node 赋值 + admit_ssrc 全部完成后，
     * 最后一次性注册 reactor fd。之前 relay_start 里先 reactor_add
     * 再逐步设 dtls[] → reactor 线程收到 STUN record 时 dtls 还没好
     * → srtp_lane=0 → SRTP 密文被当明文转发 → 概率性单向视频。 */
    if (e->relay)
        rtp_relay_arm(m, e->relay);

    /* ---- SDP 改写 ----
     * dir 选择——BYPASS 和 SRTP_RELAY 用同一套逻辑（都要按接收端类型
     * 改 proto + 消毒/注入 ICE/DTLS 属性），区别只在端口：
     *   BYPASS     → 端口不改（两端 LAN 直连，用 SDP 原始 c=/m=）
     *   SRTP_RELAY → 端口改 relay 端口（SBC 媒体中继）
     *   双明文     → ASIS（不改 proto，只改端口） */
    mb_sdp_dir_t dir;
    uint16_t rewrite_port = ports.b_rtp;
    const int is_bypass = (mode == MB_BYPASS || e->mode == MB_BYPASS);
    if (is_bypass) {
        /* BYPASS = 两端 LAN 直连 = SDP 必须完整透传！
         * 不能改 proto（保留 SAVPF）、不能剥 ICE/DTLS、不能改端口。
         * 否则浏览器收到残缺 SDP → createAnswer 报 "transport is missing"。 */
        dir = MB_SDP_ASIS;
        rewrite_port = 0;
    } else {
        /* SRTP_RELAY：按接收端类型选 dir（DTLS-SRTP 终结器决定了消毒/注入策略） */
        dir = b_ws ? MB_SDP_WS : (a_ws ? MB_SDP_PLAIN : MB_SDP_ASIS);
    }
    /* B 腿视频端口：只有明文 B 腿才有独立端口；WebRTC B 腿 BUNDLE 复用 b_rtp */
    uint16_t rewrite_vport = 0;
    if (!is_bypass && dir != MB_SDP_WS && e->relay)
        rewrite_vport = rtp_relay_video_port(e->relay, 1);
    int n = bridge_rewrite_sdp(in, inlen, out, outsz,
                               mb_sdp_adv_ip(m, e, 1),
                               rewrite_port, rewrite_vport, dir);
    llog(LOG_INFO, "media",
         "REWRITE_CALL: rewrite_port=%u video_port=%u dir=%d mode=%d is_bypass=%d a_ws=%d b_ws=%d n=%d",
         (unsigned)rewrite_port, (unsigned)rewrite_vport, dir, mode, is_bypass, a_ws, b_ws, n);
    if (n < 0) return NSBC_NOSPC;

    /*  明文腿 offer：不再改写 H.264 profile-level-id。
     *  历史上曾把 Chrome offer 里的 42e01f（宽松 Baseline）改成 x264 encoder
     *  的 42c01f（Constrained Baseline），但这在部分硬 SIP 终端（Linphone）
     *  上触发了解码初始化失败。解码器兼容子集方向是严格子集可被超集解码器
     *  解，所以保留 Chrome 原值（超集）始终安全。 */

    /*  暴力 dump：rewrite 输出逐行打，确认 video m= 行到底是什么！ */
    {
        const char *dp = out; const char *dend = out + n;
        int in_video = 0;
        for (int di = 0; dp && dp < dend; ++di) {
            const char *de = memchr(dp, '\n', (size_t)(dend - dp));
            size_t dl = de ? (size_t)(de - dp) : strlen(dp);
            while (dl > 0 && dp[dl - 1] == '\r') --dl;
            if (dl >= 7 && memcmp(dp, "m=video", 7) == 0) in_video = 1;
            if (dl >= 2 && dp[0] == 'm' && dp[1] == '=' && memcmp(dp + 2, "audio", 5) != 0) in_video = 0;
            /* 全量打印 m=video 之后所有行 + 后续 a= 属性 */
            if (dl >= 2 && ((dp[0] == 'm' && dp[1] == '=') || dp[0] == 'c' ||
                (in_video && dp[0] == 'a' && dp[1] == '='))) {
                llog(LOG_INFO, "media", "REWRITE_OUT[%d%s]: %.*s", di,
                     in_video ? "(video)" : "", (int)dl, dp);
            }
            dp = de ? de + 1 : NULL;
        }
    }

    /*  第 1 项：offer → B 时追加 SBC 可双向处理的静态音频 PT。
     * A 只提供 G729 而 B 只会 PCMA 时，B 必须能在 offer 里看到 PCMA，
     * 否则永远无法协商出可转码的目标。BYPASS / 双 WebRTC 不改写。 */
    if (!is_bypass && !(a_ws && b_ws)) {
        size_t xl = (size_t)n;
        int xadd = sdp_xc_add_offer_audio(out, &xl, outsz);
        if (xadd > 0) {
            n = (int)xl;
            llog(LOG_INFO, "media",
                 "offer_hook: per-leg SDP termination — appended %d SBC audio PT(s), n=%d",
                 xadd, n);
        }
    }

    /*  向 WebRTC 侧发送的 SDP，如果源 offer 只有 audio 一段没有 video，
     * Chrome 收到后 setRemoteDescription 无法匹配本地 video transceiver →
     * 报 WebRTC Error。补一个 rejected video m-line（port=0）。
     * 用 b_ws（端点标志）而非 e->dtls[1]——Phase C 后 SRTP_RELAY 双侧都建 DTLS server。 */
    if (b_ws) {
        sdp_ensure_video_mline(out, outsz, &n, "UDP/TLS/RTP/SAVPF");
    }

    /* ICE/DTLS 凭证注入（仅 SRTP_RELAY + B=WebRTC 时执行）。
     * 关键：必须 per-section 注入——每个 m= 段都要有一套相同的凭证。
     * 用 b_ws 而非 e->dtls[1]（Phase C 后 dtls[] 与端点类型解耦）。 */
    if (b_ws && !e->dtls[1])
        llog(LOG_WARN, "dtls",
             "offer_hook: b_ws but dtls[1]==NULL — skip ICE/DTLS inject call=%p",
             call);
    if (b_ws && e->dtls[1]) {
            char ice_extra[512];
            int ne = mb_ice_extra_build(m, e, 1, ports.b_rtp, "actpass",
                                        ice_extra, sizeof(ice_extra));
            if (ne <= 0 || (size_t)ne >= sizeof(ice_extra)) {
                llog(LOG_WARN, "dtls", "offer ice_extra truncated ne=%d", ne);
            } else {
                char tmp[8192];
                /*  和 answer_hook 对称的 guard：
                 * A 侧端点是普通 SIP（!a_ws）→ SBC 构造 offer 发给 B（WebRTC），
                 *   原始 offer 没有 BUNDLE/mid/rtcp-mux，必须用 sdp_build_webrtc_answer
                 *   补骨架 + 注入 ICE。
                 * A 侧也是 WebRTC（a_ws）→ 原始 offer 已有完整骨架，
                 *   只注入新的 relay ICE 凭证即可。
                 * 注意：不能用 dtls[0] 判断——Phase C 后 SRTP_RELAY 双侧都建 DTLS server，
                 * dtls[] 只表示 relay 加密能力，与端点类型无关。 */
                int n2;
                if (!a_ws) {
                    const char *rejected_fmt = "a=inactive\r\n";
                    n2 = sdp_build_webrtc_answer(
                        out, (size_t)n, tmp, sizeof(tmp),
                        ice_extra, (size_t)ne,
                        rejected_fmt, strlen(rejected_fmt),
                        0 /* start_mid */);
                } else {
                    n2 = sdp_inject_per_section(out, (size_t)n, tmp, sizeof(tmp),
                                                ice_extra, (size_t)ne, 1);
                }
                if (n2 > 0) {
                    if ((size_t)n2 >= outsz) {
                        llog(LOG_WARN, "dtls", "offer inject outsz overflow n2=%d outsz=%zu", n2, outsz);
                        return NSBC_NOSPC;
                    }
                    memcpy(out, tmp, (size_t)n2);
                    n = n2;
                    out[n] = '\0';
                }
            }
            llog(LOG_DEBUG, "dtls", "SRTP_RELAY: offer inject B-side ICE "
                 "credentials fd=%d n=%d", e->relay->fd_rtp[1], ne);
    }
    /*  REQ-MEDIA-BUNDLE-PT-001：本腿是 WebRTC（BUNDLE + 单端口），而 offer
     *  来自明文 SIP 腿时，各 m= 段自带的动态 PT 号会撞车（软电话常见
     *  audio 96=AMR / video 96=H264）。BUNDLE 组内 PT 必须全局唯一
     *  （RFC 9143 §7），否则 Chrome/JsSIP 解析失败直接回 488。
     *  只有检测到冲突才会改写，其余场景输出与原来逐字节一致。 */
    if (b_ws && !a_ws && !is_bypass && n > 0 && (size_t)n < 8192) {
        char dtmp[8192];
        int n3 = sdp_xc_bundle_dedup_pt(out, (size_t)n, dtmp, sizeof(dtmp));
        if (n3 > 0) {
            memcpy(out, dtmp, (size_t)n3);
            n = n3;
            out[n] = '\0';
            llog(LOG_INFO, "media",
                 "offer_hook: BUNDLE PT 去重后重写 offer n=%d", n);
        }
    }
    /*  诊断：原始 A 的 offer + 最终 offer（改写后） */
    {
        const char *lp = in;
        for (int li = 0; lp && lp < in + inlen; ++li) {
            const char *le = memchr(lp, '\n', (size_t)(in + inlen - lp));
            size_t ll = le ? (size_t)(le - lp) : strlen(lp);
            llog(LOG_DEBUG, "dtls", "A_OFFER_RAW[%d]: %.*s", li, (int)ll, lp);
            lp = le ? le + 1 : NULL;
        }
    }
    {
        FILE *f = fopen("/tmp/nsbc_offer.sdp", "wb");
        if (f) { fwrite(out, 1, (size_t)n, f); fclose(f); }
        /*  日志也打印完整 SDP（每一行单独 INFO，grep "OFFER" 即可） */
        {
            const char *lp = out;
            for (int li = 0; lp && lp < out + n; ++li) {
                const char *le = memchr(lp, '\n', (size_t)(out + n - lp));
                size_t ll = le ? (size_t)(le - lp) : strlen(lp);
                llog(LOG_DEBUG, "dtls", "OFFER_OUT[%d]: %.*s", li, (int)ll, lp);
                lp = le ? le + 1 : NULL;
            }
        }
        /* 专项诊断：video m-line 检查 */
        {
            const char *vid = memmem(out, (size_t)n, "m=video", 7);
            if (vid) {
                const char *eol = memchr(vid, '\n', (size_t)(out + n - vid));
                size_t vlen = eol ? (size_t)(eol - vid) : 80;
                llog(LOG_DEBUG, "dtls", " OFFER VIDEO LINE: %.*s", (int)vlen, vid);
            } else {
                llog(LOG_WARN, "dtls", " OFFER MISSING m=video!");
            }
        }
    }
    return n;
}

/*  单腿本地媒体（AI 内循环）：A 腿单独接通，无 B 腿。
 * 与 offer_hook 的差别：
 *   - 不重写"给 B 的 offer"，而是生成"回给 A 的 200 OK SDP"（指向 relay A 侧端口）
 *   - B 侧设一个 discard sink（127.0.0.1:9），只为让 relay 转发路径/rec hook
 *     （ai rx）正常触发；AI 的音频注入走 bridge_send_raw → cnode->local_media
 *     强制 dst_side=0 发回 A，不会产生回声。
 *   - A 腿是 WebRTC（会议 / 网页话机）时与两腿路径完全同构：
 *     在 relay A 侧 fd 上终结 DTLS-SRTP，向 answer 注入 ICE/DTLS 凭证，
 *     引擎只看到明文 RTP。WebRTC 与 SIP 终端在媒体面不再有区别。 */
int bridge_local_start(void *call_key, const char *offer, size_t offer_len,
                       char *out, size_t outsz, void *ud)
{
    bridge_mgr_t *m = ud;
    if (!m || !call_key || !offer || !offer_len || !out || !outsz)
        return NSBC_INVAL;

    /*  A 腿端点类型：SDP 带 UDP/TLS + fingerprint + ice-ufrag 即 WebRTC。
     *  与 offer_hook 的 a_ws 判定同一函数，保证两条路径语义一致——
     *  接入方式（SIP / WebRTC / WS）只影响传输与加密形态，不影响业务能力。 */
    const int a_ws = is_webrtc_sdp(offer, offer_len);

    cnode_t *e = entry_get(m, call_key);
    if (!e) {
        llog(LOG_WARN, "media", "local_start: entry_get NOMEM call=%p", call_key);
        return NSBC_NOMEM;
    }
    e->mode = MB_RELAY;
    e->local_media = 1;
    e->a_ws = (uint8_t)a_ws;
    e->b_ws = 0;
    e->precond_active = 0;
    e->precond_met = 0;

    /* per-call NAT 公网 RTP IP（与 offer_hook 同源） */
    e->external_rtp_ip[0] = '\0';
    if (m->cfg.call_external_rtp_ip) {
        const char *nip = m->cfg.call_external_rtp_ip(
            m->cfg.call_external_rtp_ip_ud, call_key);
        if (nip && nip[0])
            snprintf(e->external_rtp_ip, sizeof(e->external_rtp_ip), "%s", nip);
    }
    parse_media_addr(offer, offer_len, e->a_ip, sizeof(e->a_ip), &e->a_port);

    uint16_t rlo = 0, rhi = 0;
    if (m->cfg.call_port_range)
        m->cfg.call_port_range(m->cfg.call_port_range_ud, call_key, &rlo, &rhi);
    relay_ports_t ports;
    memset(&ports, 0, sizeof(ports));
    /*  明文腿（SIP 话机/网关）：A 腿需要独立视频端口，视频包从该 socket 收发。
     *  WebRTC 腿：BUNDLE 语义——音视频共用第一对端口，视频随 SRTP 走
     *  fd_rtp[0]，与 offer_hook 的 ports.want_video 位完全一致。 */
    ports.want_video = a_ws ? 0 : 1;
    if (rtp_relay_start(m, &e->relay, &ports, rlo, rhi) != NSBC_OK &&
        (rlo != 0 || rhi != 0)) {
        llog(LOG_WARN, "media",
             "local_start: port range %u-%u exhausted, fallback default",
             (unsigned)rlo, (unsigned)rhi);
        if (rtp_relay_start(m, &e->relay, &ports, 0, 0) != NSBC_OK)
            return NSBC_NOSPC;
    }
    if (!e->relay) return NSBC_NOSPC;
    e->relay->node = e;

    admit_ssrc_from_sdp(e->relay, 0, offer, offer_len);

    /*  单腿本地媒体的视频 PT 登记（会议 SFU 必需）：
     *  - relay 靠 video_pt_allowed 区分视频/音频，避免把 H264 当音频转码；
     *  - conf_engine_video_in 也用同一份协商结果对照（见 conf_engine.c）；
     *  - vid_feed_pt 供录制/抓图旁路使用。 */
    {
        uint8_t vpts[8];
        int vn = sdp_extract_video_codecs(offer, offer_len, vpts, 8);
        if (vn > 0) {
            e->video_pt_allowed_count[0] = vn;
            memcpy(e->video_pt_allowed[0], vpts, (size_t)vn);
            e->vid_feed_pt_n[0] = vn;
            memcpy(e->vid_feed_pt[0], vpts, (size_t)vn);
            e->neg_v_valid = 1;
        }
    }

    /*  明文腿：SDP c=/m= 就是真实 RTP 目标，预先设 peer（comedia 仍可覆盖）。
     *  WebRTC 腿：ICE 选出的候选地址/端口与 SDP c= 不一致，一律交给
     *  comedia latch 从首包学习（与 offer_hook 的 set_peer_a(!a_ws) 同口径）。 */
    if (e->a_ip[0] && !a_ws) {
        nsbc_sa_t sa;
        if (nsbc_sa_from(&sa, e->a_ip, e->a_port, AF_UNSPEC) == NSBC_OK)
            rtp_relay_set_peer_a(e->relay, &sa);
        sdp_vsel_t va;
        if (sdp_video_select(offer, offer_len, &va) && va.port > 0 &&
            nsbc_sa_from(&sa, e->a_ip, (uint16_t)va.port, AF_UNSPEC) == NSBC_OK)
            rtp_relay_set_peer_video(e->relay, 0, &sa);
    }
    /* B 侧 discard sink：让 relay 认为对侧就绪（rec hook 正常触发）；
     * 转发的包打到 127.0.0.1:9，不会形成回声。 */
    {
        nsbc_sa_t sink;
        if (nsbc_sa_from(&sink, "127.0.0.1", 9, AF_UNSPEC) == NSBC_OK)
            rtp_relay_set_peer_b(e->relay, &sink);
    }

    /*  DTLS-SRTP 终结（与 offer_hook 同一套实现）：
     *  dtls_server 直接挂在 relay 的裸 fd 上，由 relay_recv_one 统一 demux
     *  （STUN→回 Binding Response / DTLS→推进握手 / SRTP→解密后走明文路径），
     *  握手完成时 relay 侧自动 take_srtp 填 r->srtp[0]，之后入向解密、
     *  出向（bridge_send_raw / bridge_send_video）自动加密。
     *  没有这一步，浏览器发的是 SRTP，SBC 按明文丢弃 → 双向无声 → 客户端
     *  等不到媒体发 BYE（历史现象：attach 成功后 16ms 就被挂断）。 */
    if (a_ws && m->cfg.re) {
        dtls_cfg_t dc = { .srtp_profile_id = 0x0007 };  /* SRTP_AEAD_AES_128_GCM */
        dtls_server_t *ds = NULL;
        if (dtls_server_create(e->relay->fd_rtp[0], DTLS_ROLE_SERVER,
                               &dc, &ds) == NSBC_OK) {
            e->dtls[0] = ds;
            /* 对端（浏览器 offer）的 fingerprint 立即注入，握手时校验 */
            inject_peer_fp(ds, offer, offer_len);
            llog(LOG_INFO, "dtls",
                 "local_start: dtls[0] attached fd=%d (WebRTC A-leg, "
                 "DTLS-SRTP termination enabled)",
                 e->relay->fd_rtp[0]);
        } else {
            /* 不静默降级：没有 DTLS 终结器，浏览器发的是 SRTP、SBC 只能按
             * 明文丢弃 → 必然"接通即挂断"。直接失败，让上层回 488，
             * 现场一眼能看出是构建缺 OpenSSL/SRTP，而不是"能打通但没声音"。 */
            llog(LOG_ERR, "dtls",
                 "local_start: dtls_server_create FAIL fd=%d — WebRTC A-leg "
                 "无法终结 DTLS(检查 OpenSSL/SRTP 编译开关) → 488",
                 e->relay->fd_rtp[0]);
            rtp_relay_t *old_r = e->relay;
            {
                br_shard_t *s = &m->sh[ptr_shard(call_key)];
                pthread_mutex_lock(&s->lock);
                e->relay = NULL;
                pthread_mutex_unlock(&s->lock);
            }
            rtp_relay_stop(old_r);
            cnode_destroy_dtls(e);
            return NSBC_NOTSUP;
        }
    }
    /*  RACE-FIX（同 offer_hook）：DTLS server / peer / ssrc 全部就绪后再
     * 注册 reactor fd，避免首包 ClientHello 到达时 dtls[0] 还没挂上。 */
    rtp_relay_arm(m, e->relay);

    /* 单腿本地媒体（IVR/AI 等无 B leg）没有 bridge_confirm 流程，
     * 必须在这里单独完成 RFC4733 收号初始化，否则 relay_recv_one 里
     * dtmf_pt[0]==0 → DTMF 分支永不命中 → IVR 收不到按键。 */
    uint8_t l_dtmf_pt = find_dtmf_pt(offer, offer_len);
    __atomic_store_n(&e->dtmf_pt[0], l_dtmf_pt, __ATOMIC_RELEASE);
    cnode_drop_dtmf_rx(e, 0);
    if (l_dtmf_pt) {
        dtmf_rx_t *rx = NULL;
        if (dtmf_rx_create((int)l_dtmf_pt, &rx) == NSBC_OK)
            __atomic_store_n(&e->dtmf_rx[0], rx, __ATOMIC_RELEASE);
        llog(LOG_INFO, "media",
             "local_start DTMF call=%p dtmf_pt[0]=%u rx=%s",
             call_key, (unsigned)l_dtmf_pt, rx ? "ok" : "fail");
    }

    /*  answer SDP 改写方向（与 offer_hook / answer_hook 同一套枚举）：
     *    ASIS —— 明文腿：proto 不改（RTP/AVP），只把 c=/m= 指向 relay；
     *    WS   —— WebRTC 腿：proto 保持 UDP/TLS/RTP/SAVPF，剥掉对端旧
     *            ICE/DTLS 凭证后由下面注入 SBC 自己的（否则浏览器收不到
     *            a=fingerprint 就不发 DTLS ClientHello，媒体永远建不起来）。
     *  WebRTC 腿 BUNDLE：所有 m= 段共用 fd_rtp[0] 端口 → video_port 传 0。 */
    mb_sdp_dir_t dir = a_ws ? MB_SDP_WS : MB_SDP_ASIS;
    uint16_t vport = a_ws ? 0 : ports.a_vrtp;
    int n = bridge_rewrite_sdp(offer, offer_len, out, outsz,
                               mb_sdp_adv_ip(m, e, 0),
                               ports.a_rtp, vport, dir);
    if (n < 0) return NSBC_NOSPC;

    /*  WebRTC answer 补齐：ICE 凭证 / DTLS 指纹 / setup / rtcp-mux / 方向 /
     *  出向 SSRC。次序与 answer_hook 一致，缺任何一项浏览器都会拒收。 */
    if (a_ws) {
        if (e->dtls[0]) {
            char ice_extra[512];
            int ne = mb_ice_extra_build(m, e, 0, ports.a_rtp, "passive",
                                        ice_extra, sizeof(ice_extra));
            if (ne <= 0 || (size_t)ne >= sizeof(ice_extra)) {
                llog(LOG_WARN, "dtls", "local_start ice_extra truncated ne=%d", ne);
            } else {
                char tmp[8192];
                int n2 = sdp_inject_per_section(out, (size_t)n, tmp, sizeof(tmp),
                                                ice_extra, (size_t)ne, 1);
                if (n2 > 0 && (size_t)n2 < outsz) {
                    memcpy(out, tmp, (size_t)n2);
                    n = n2;
                    out[n] = '\0';
                } else if (n2 > 0) {
                    return NSBC_NOSPC;
                }
            }
        }
        /*  RFC 5761：BUNDLE 每段都要显式 a=rtcp-mux */
        {
            int mn = sdp_ensure_rtcp_mux(out, outsz, (size_t)n);
            if (mn > 0) n = mn;
        }
        /*  answer 媒体方向必须相对 offer 反向推导（offer sendonly → answer
         *  recvonly），直接照抄 offer 会让浏览器以为对端也在发。 */
        {
            size_t dl = sdp_answer_fix_directions(out, (size_t)n, outsz,
                                                  offer, offer_len);
            if (dl > 0 && dl != (size_t)n) n = (int)dl;
        }
        /*  出向 SSRC 由会议引擎/SFU 决定，answer 里无法预知——由
         *  b2bua 在 conf_engine_attach 之后调用 bridge_answer_add_media_ssrc
         *  补齐（a=ssrc 缺失时 Chrome 按"未声明 SSRC"丢弃媒体）。 */
    }

    llog(LOG_INFO, "media",
         "local_start: call=%p a_ws=%d a_rtp=%u b_rtp=%u a_vrtp=%u a_ip=%s "
         "a_port=%u dtls=%d sdp=%dB",
         call_key, a_ws, (unsigned)ports.a_rtp, (unsigned)ports.b_rtp,
         (unsigned)ports.a_vrtp,
         e->a_ip[0] ? e->a_ip : "(null)", (unsigned)e->a_port,
         e->dtls[0] ? 1 : 0, n);
    return n;
}

/*  单腿本地媒体：对话内 re-INVITE/UPDATE（hold/resume、客户端重新锚定
 *  本地 RTP 端口）后刷新 relay 的 A 侧媒体目标。
 *  原先 local_media 呼叫对入向 re-INVITE 一律回 491，客户端 hold 失败；
 *  即使放行，混音/AI 回送也还发往旧端口 → 恢复后单向无声。
 *  sdp 为客户端本次 offer：c=/m= 给出新的接收地址与端口。
 *  hold（m= 端口 0 或 c=0.0.0.0）不更新，保留原目标（latch 仍可纠正）。 */
int bridge_local_update(void *call_key, const char *sdp, size_t sdp_len,
                        void *ud)
{
    bridge_mgr_t *m = ud;
    cnode_t *e;
    char ip[64] = "";
    uint16_t port = 0;
    sdp_vsel_t va;

    if (!m || !call_key || !sdp || !sdp_len)
        return NSBC_INVAL;
    e = entry_get(m, call_key);
    if (!e || !e->relay)
        return NSBC_NOENT;

    memset(&va, 0, sizeof(va));
    parse_media_addr(sdp, sdp_len, ip, sizeof(ip), &port);
    /* c=0.0.0.0（legacy hold）与 m= 端口 0 都不代表可用接收地址 */
    if (!ip[0] || port == 0 || strcmp(ip, "0.0.0.0") == 0) {
        llog(LOG_INFO, "media",
             "local_update: call=%p hold/无媒体地址 ip=%s port=%u（保持原目标）",
             call_key, ip[0] ? ip : "(null)", (unsigned)port);
        return NSBC_OK;
    }
    snprintf(e->a_ip, sizeof(e->a_ip), "%s", ip);
    e->a_port = port;

    /*  WebRTC 腿（BUNDLE/ICE）：SDP c=/m= 只是候选之一，真实源由 comedia
     *  latch 学习。re-INVITE 后若把 SDP 地址写成固定 peer，会覆盖 latch 并
     *  触发 PEER-MISMATCH 丢弃 → 恢复通话后单向无声。这里只更新明文腿。 */
    if (e->a_ws) {
        llog(LOG_INFO, "media",
             "local_update: call=%p WebRTC A-leg → keep comedia latch "
             "(sdp=%s:%u ignored as peer)", call_key, ip, (unsigned)port);
        return NSBC_OK;
    }

    nsbc_sa_t sa;
    if (nsbc_sa_from(&sa, ip, port, AF_UNSPEC) == NSBC_OK)
        rtp_relay_set_peer_a(e->relay, &sa);
    if (sdp_video_select(sdp, sdp_len, &va) && va.port > 0 &&
        nsbc_sa_from(&sa, ip, (uint16_t)va.port, AF_UNSPEC) == NSBC_OK)
        rtp_relay_set_peer_video(e->relay, 0, &sa);
    llog(LOG_INFO, "media",
         "local_update: call=%p a_ip=%s a_port=%u vport=%u",
         call_key, ip, (unsigned)port, (unsigned)va.port);
    return NSBC_OK;
}

/*  单腿本地媒体恢复（AI 转人工座席挂机后把呼叫交还给 AI/IVR）：
 *  转人工期间 offer/answer hook 已把这条 relay 交接给 B 腿
 *  （local_media=0、peer_b=坐席 RTP 地址），这里切回单腿本地形态：
 *   - 复用同一个 relay：A 腿 200 OK 里通告过的端口不能变，否则主叫
 *     继续往老端口发 RTP，恢复后单向无声；
 *   - B 侧目标改回 discard sink，A 音继续只走 rec hook（AI rx）；
 *   - local_media=1 → bridge_send_raw 的注入重新只发 A 腿（side 0）。
 *  B 侧 DTLS/SRTP 不在这里拆：坐席腿已结束，残留状态只影响发往 discard
 *  的包，而销毁 dtls server 会与 relay 线程竞争（relay_stop 统一释放）。 */
int bridge_local_resume(void *call_key, void *ud)
{
    bridge_mgr_t *m = ud;
    if (!m || !call_key)
        return NSBC_INVAL;
    cnode_t *e = entry_get(m, call_key);
    if (!e || !e->relay)
        return NSBC_NOENT;

    e->mode = MB_RELAY;
    e->local_media = 1;
    e->b_ws = 0;
    e->b_answer_fresh = 0;   /* 坐席腿的 SDP 作废（buffer 由 release 统一释放） */
    {
        nsbc_sa_t sink;
        if (nsbc_sa_from(&sink, "127.0.0.1", 9, AF_UNSPEC) == NSBC_OK)
            rtp_relay_set_peer_b(e->relay, &sink);
    }
    llog(LOG_INFO, "media",
         "local_resume: call=%p 单腿本地媒体恢复（B 侧回 discard，AI 接管）",
         call_key);
    return NSBC_OK;
}

int bridge_answer_hook(void *call, const char *in, size_t inlen,
                       char *out, size_t outsz, void *ud)
{
    bridge_mgr_t *m = ud;
    cnode_t *e = NULL;
    {
        br_shard_t *s = &m->sh[ptr_shard(call)];
        pthread_mutex_lock(&s->lock);
        e = entry_find(m, call);
        /*  ★ B 腿 codec/PT 的权威来源：in 是本轮 B 的原始 200 OK（后续
         *  hook 会把它改写成回给 A 的 answer，PT 换成 A 侧编号）。
         *  bridge_confirm 必须基于原始 SDP 建 pmap[1]/answer_pts，否则
         *  A→B 入包会误判"对端接受"而跳过转码。 */
        if (e && e->relay && in && inlen) {
            char *cp = (char *)malloc(inlen + 1);
            if (cp) {
                memcpy(cp, in, inlen);
                cp[inlen] = '\0';
                free(e->b_answer_sdp);
                e->b_answer_sdp = cp;
                e->b_answer_len = inlen;
                e->b_answer_fresh = 1;
            }
        }
        pthread_mutex_unlock(&s->lock);
    }
    if (!e || !e->relay) {
        if (inlen >= outsz)
            return NSBC_NOSPC;
        memcpy(out, in, inlen);
        out[inlen] = '\0';
        return (int)inlen;
    }
    mb_mode_t mode;
    if (bridge_decide(m, NULL, 0, in, inlen, &mode) == NSBC_OK &&
        mode == MB_TRANSCODE) {
        /*  第 1 项后转码已由 bridge_confirm 逐腿规划执行，
         *  不再在此拦截成 NSBC_NOTSUP（旧 P0 限制）。 */
        llog(LOG_INFO, "media",
             "answer_hook: transcode required — handled by per-leg plan");
    }
    /*  RFC 3312 Precondition met 检测：
     * 三层守卫同 offer_hook：force_precondition (dialplan) → profile.enable_precondition。
     * 同样先做 magic 存活校验，call_key 陈旧时不强转（见 offer_hook 注释）。 */
    {
        b2b_call_t *bc = b2b_call_is_alive(call) ? (b2b_call_t *)call : NULL;
        sip_profile_t *pr = bc ? bc->prof : NULL;
        int prof_en = (pr && pr->enable_precondition) ? 1 : 0;
        int force_f = bc ? bc->force_precondition : 0;
        int enabled = (force_f == 1) ? 1 : (force_f == 2 ? 0 : prof_en);
        if (enabled && inlen > 0) {
            sdp_t s; memset(&s, 0, sizeof(s));
            if (sdp_parse(&s, in, inlen) == NSBC_OK && s.nmedia > 0) {
                if (sdp_media_preconditions_active(&s.media[0]))
                    e->precond_active = 1;
                int new_met = sdp_media_preconditions_met(&s.media[0]);
                if (new_met && !e->precond_met)
                    llog(LOG_INFO, "media", "answer_hook: precondition MET (gate OPEN)");
                e->precond_met = (uint8_t)new_met;
            }
        }
    }
    relay_ports_t ports;
    memset(&ports, 0, sizeof(ports)); /* 已分配：取 fd 实际端口 */
    /* B 对端地址 */
    char ip[64];
    uint16_t port = 0;
    parse_media_addr(in, inlen, ip, sizeof(ip), &port);
    llog(LOG_INFO, "media",
         "answer_hook: B media addr %s:%u (dtls=%d) call=%p",
         ip[0] ? ip : "(null)", (unsigned)port, e->dtls[1] ? 1 : 0, call);

    /*  NAT 兜底（与 offer_hook A 腿同口径）：SDP c= 私网 + 信令源公网 →
     *  用信令源 IP 替代（端口保留 SDP 值）。否则 RTP 全部发往私网地址，
     *  对端收不到也就不会回包，comedia 永远学不到真实地址 → 双向无声。
     *  纯兜底：对端一旦回包，latch 仍会覆盖成实测地址。 */
    if (ip[0] && !e->dtls[1]) {
        b2b_call_t *bc1 = b2b_call_is_alive(call) ? (b2b_call_t *)call : NULL;
        char sip_src[64] = "";
        if (bc1 && bc1->leg[1].dst.ss.ss_family == AF_INET) {
            const struct sockaddr_in *sin1 =
                (const struct sockaddr_in *)&bc1->leg[1].dst.ss;
            inet_ntop(AF_INET, &sin1->sin_addr, sip_src, sizeof(sip_src));
        }
        if (sip_src[0] && mb_ipv4_is_private(ip) &&
            !mb_ipv4_is_private(sip_src)) {
            llog(LOG_WARN, "media",
                 "answer_hook: B SDP 私网地址 %s 不可达（信令源 %s，NAT 后）"
                 " → RTP 目标改用信令源 IP，端口保留 %u",
                 ip, sip_src, (unsigned)port);
            snprintf(ip, sizeof(ip), "%s", sip_src);
        }
    }

    if (ip[0] && !e->dtls[1]) {
        /* B=WebRTC（dtls[1] 非空）时不设固定 peer：ICE 实际源地址/端口
         * 与 SDP c=/m= 可能不同（浏览器任选候选），该侧纯 latch 首包
         * 学习——与 offer_hook 的 set_peer_a(!a_ws) 同口径。 */
        nsbc_sa_t sa;
        int rc = nsbc_sa_from(&sa, ip, port, AF_UNSPEC);
        if (rc == NSBC_OK)
            rtp_relay_set_peer_b(e->relay, &sa);
        /* 明文 B 腿：视频 m-line 独立端口，单独记录 */
        sdp_vsel_t vb;
        if (sdp_video_select(in, inlen, &vb) && vb.port > 0 &&
            nsbc_sa_from(&sa, ip, (uint16_t)vb.port, AF_UNSPEC) == NSBC_OK)
            rtp_relay_set_peer_video(e->relay, 1, &sa);
    }
    /* 对 A 广告 a_rtp（从 relay A 侧 fd 取——answer SDP 告诉 A 把 RTP 发到
     * relay 的 A 侧端口；原代码错取 fd_rtp[1]=B 侧，导致 A 发错端口收不到） */
    struct sockaddr_storage ss;
    socklen_t sl = sizeof(ss);
    if (getsockname(e->relay->fd_rtp[0], (struct sockaddr *)&ss, &sl) == 0) {
        nsbc_sa_t a;
        a.ss = ss;
        a.len = sl;
        ports.a_rtp = nsbc_sa_port(&a);
    }
    /*  REQ-MEDIA-SSRC-003③：answer SDP 的 SSRC 预登记到 side=1（answer 来自 B 侧）。
     * 必须在 bridge_rewrite_sdp 之前（rewrite 剥 a=ssrc: 行）。 */
    admit_ssrc_from_sdp(e->relay, 1, in, inlen);
    /*  2026-10-16 P0 修复补漏：offer_hook 按 b_ws 条件创建 side=1 DTLS，但 b_ws 是
     * 从 B 腿注册类型（回调）反查的——注册类型可能是 SIP 但 B 腿实际发了 DTLS-SRTP
     * answer（某些 UDP SIP 端点也支持）。如果 answer 里有 a=fingerprint 且
     * e->dtls[1] 还空着，现在补建 side=1 的 DTLS server。 */
    if (!e->dtls[1] && m->cfg.re && e->mode == MB_SRTP_RELAY) {
        if (is_webrtc_sdp(in, inlen) && memmem(in, inlen, "a=fingerprint:", 14)) {
            dtls_cfg_t dc = { .srtp_profile_id = 0x0007 };
            dtls_server_t *ds = NULL;
            if (dtls_server_create(e->relay->fd_rtp[1], DTLS_ROLE_SERVER,
                                   &dc, &ds) == NSBC_OK) {
                e->dtls[1] = ds;
                e->b_ws = 1;
                llog(LOG_INFO, "dtls",
                     "answer_hook: 补建 side=1 dtls_server on fd=%d "
                     "(answer has fingerprint, b_ws upgraded 0→1)",
                     e->relay->fd_rtp[1]);
                inject_peer_fp(ds, in, inlen);
            } else {
                llog(LOG_WARN, "dtls",
                     "answer_hook: dtls_server_create FAIL on fd=%d "
                     "(side=1, answer has fingerprint)",
                     e->relay->fd_rtp[1]);
            }
        }
    }
    /* answer 改写方向（与 offer 对称、反着来）：
     *   BYPASS     → ASIS：完整透传（两端 LAN 直连）；
     *   A=WebRTC（dtls[0] 非空）→ WS：proto→SAVPF + 下方注入 A 侧新凭证；
     *   B=WebRTC（dtls[1] 非空）→ PLAIN：消毒（proto→RTP/AVP + 剥 ICE/DTLS）；
     *   双明文 → ASIS：仅改地址端口（a_rtp=fd_rtp[0] 侧）。 */
    mb_sdp_dir_t adir;
    uint16_t a_rewrite_port = ports.a_rtp;
    int a_bypass = 0;
    {
        mb_mode_t fmode;
        bridge_decide(m, NULL, 0, in, inlen, &fmode);
        /*  关键 guard：只要 offer_hook 已经决定了 SRTP_RELAY（dtls[0] 或 dtls[1]
         * 已创建），answer_hook 就绝对不能降级 BYPASS。
         * 根因：MicroSIP 内网普通 SIP answer → bridge_decide(answer-only) 会因
         * trust_private + 内网 IP 返回 MB_BYPASS，导致 adir=ASIS + port=0 透传
         * B 的原始 RTP/AVP SDP，然后叠加 SBC 的 ICE/DTLS → 四不像被 JsSIP 拒绝。
         * offer_hook 已有对称 guard（line 1325-1329），answer_hook 之前缺。 */
        const int web_rtc_any = (e->dtls[0] || e->dtls[1]);
        a_bypass = !web_rtc_any &&
            (fmode == MB_BYPASS || e->mode == MB_BYPASS
             || (!e->dtls[0] && !e->dtls[1]
                 && (bridge_decide(m, NULL, 0, NULL, 0, &fmode),
                     fmode == MB_BYPASS)));
        if (a_bypass) {
            adir = MB_SDP_ASIS;
            a_rewrite_port = 0;
        } else {
            /*  用端点标志而非 dtls[]——Phase C 后 SRTP_RELAY 双侧都建 DTLS server，
             * dtls[] 不再能区分端点类型。A 侧端点是 WebRTC → WS 模式保留 WebRTC
             * SDP 属性；否则 PLAIN 模式消毒传统 SIP answer。 */
            adir = e->a_ws ? MB_SDP_WS : MB_SDP_PLAIN;
        }
    }
    /* A 腿视频端口：只有明文 A 腿才有独立端口；WebRTC A 腿 BUNDLE 复用 a_rtp */
    uint16_t a_rewrite_vport = 0;
    if (!a_bypass && adir != MB_SDP_WS && e->relay)
        a_rewrite_vport = rtp_relay_video_port(e->relay, 0);
    int n = bridge_rewrite_sdp(in, inlen, out, outsz,
                               mb_sdp_adv_ip(m, e, 0),
                               a_rewrite_port, a_rewrite_vport, adir);
    if (n < 0) return NSBC_NOSPC;
    llog(LOG_INFO, "media",
         "ANSWER_REWRITE: media_port=%u video_port=%u dir=%d a_ws=%d b_ws=%d",
         (unsigned)a_rewrite_port, (unsigned)a_rewrite_vport, adir,
         (int)e->a_ws, (int)e->b_ws);

    /*  RFC 3264 段数对齐：把 answer 截断到 A 原始 offer 的 m= 段数。
     * 多出来的 rejected video 段是 offer_hook 为 WebRTC B 追加、浏览器
     * 回显回来的，不能发给只 offer 了 audio 的 A（MicroSIP/PJSIP）
     * —— 段数不符 EINVANSW → ACK 后 0ms BYE。
     * 放在 sdp_ensure_video_mline（a_ws 路径往回补段）之前。 */
    {
        int tn = sdp_truncate_mlines(out, (size_t)n, (int)e->a_mlcount);
        if (tn >= 0 && (size_t)tn < (size_t)n) {
            llog(LOG_INFO, "dtls", "answer_hook: truncate m-lines %d→%d "
                 "(a_mlcount=%d)", n, tn, (int)e->a_mlcount);
            n = tn;
        }
    }

    /*  第 1 项：每腿独立 SDP 终结 —— 只向 A 宣告双方最终协商的 A 侧
     *  音频 codec（以及 A 自己的 telephone-event PT），绝不把 B 腿的
     *  PT 泄漏给 A；同时把定型结果写入 cnode，供 bridge_confirm 直接采用
     *  （两侧各自启发式推导会得到不一致的收发 codec）。
     *  双 WebRTC 保持 Opus/P2P 语义，BYPASS 不改写。 */
    if (!a_bypass && !(e->a_ws && e->b_ws) &&
        e->a_offer_sdp && e->a_offer_len && inlen > 0) {
        e->neg_valid = 0;   /* 先失效，只有重建成功才重新置位 */
        e->pmap_n[0] = e->pmap_n[1] = 0;   /* payload map 随协商失效 */
        e->neg_v_valid = 0;
        e->neg_v_a_pt = e->neg_v_b_pt = 0xFF;
        e->neg_v_a_cid = e->neg_v_b_cid = CODEC_NONE;
        uint8_t apts[8], bpts[8];
        codec_id_t acids[8], bcids[8];
        int an = sdp_extract_audio_codecs(e->a_offer_sdp, e->a_offer_len,
                                          apts, acids, 8);
        int bn = sdp_extract_audio_codecs(in, inlen, bpts, bcids, 8);
        int ai = -1, bi = -1;
        for (int i = 0; i < an; ++i) {
            if (acids[i] != CODEC_NONE && codec_can_decode(acids[i]) &&
                codec_can_encode(acids[i]) &&
                mb_fmtp_usable(acids[i], e->a_offer_sdp, e->a_offer_len, apts[i])) {
                ai = i;
                break;
            }
        }
        for (int i = 0; i < bn; ++i) {
            if (bcids[i] != CODEC_NONE && codec_can_decode(bcids[i]) &&
                codec_can_encode(bcids[i]) &&
                mb_fmtp_usable(bcids[i], in, (size_t)inlen, bpts[i])) {
                bi = i;
                break;
            }
        }
        if (ai >= 0 && bi >= 0) {
            size_t xl = (size_t)n;
            if (sdp_xc_answer_for_a(out, &xl, outsz,
                                    e->a_offer_sdp, e->a_offer_len,
                                    (int)apts[ai])) {
                const codec_ops_t *ao = codec_registry_find(acids[ai]);
                const codec_ops_t *bo = codec_registry_find(bcids[bi]);
                n = (int)xl;
                e->neg_a_pt = apts[ai];
                e->neg_a_cid = acids[ai];
                e->neg_b_pt = bpts[bi];
                e->neg_b_cid = bcids[bi];
                e->neg_a_te = find_dtmf_pt(e->a_offer_sdp, e->a_offer_len);
                e->neg_b_te = find_dtmf_pt(in, inlen);
                e->neg_valid = 1;
                llog(LOG_INFO, "media",
                     "answer_hook: per-leg SDP termination A=%s(pt=%u) "
                     "B=%s(pt=%u) te=%u/%u",
                     ao ? ao->name : "?", (unsigned)e->neg_a_pt,
                     bo ? bo->name : "?", (unsigned)e->neg_b_pt,
                     (unsigned)e->neg_a_te, (unsigned)e->neg_b_te);
            } else {
                e->neg_a_pt = e->neg_b_pt = 0xFF;
            }
        }

        /* 视频逐腿终结：A offer / B answer 都存在 SBC 可双向处理的
         * H264/VP9 时记录映射；两侧 codec 不同由 video_xcode 转码。 */
        {
            sdp_vsel_t va, vb;
            int va_ok = sdp_video_select(e->a_offer_sdp, e->a_offer_len, &va);
            int vb_ok = sdp_video_select(in, inlen, &vb);
            if (va_ok && va.port > 0 && vb_ok && vb.port > 0) {
                /*  以 B 的 answer 为权威：answer 里的 PT/codec 就是对端实际
                 *  收发视频用的 PT。SBC 在发往 B 的 offer 里追加过 VP8/VP9
                 *  候选（sdp_xc_add_offer_audio），浏览器合法地挑这些 PT 时
                 *  answer 只剩 97/98，这是 RFC 3264 允许的 fmt 子集，不是
                 *  "客户端改写 answer 文本"。
                 *  旧逻辑拿 A 的原始 offer 校验 answer PT，一旦浏览器选了
                 *  追加候选就回退成 A 侧 codec，两腿 codec 不同却又不建转码：
                 *  A 发的 H264 以 PT=96 到 B（answer 里没 96）被丢，B 发的
                 *  VP8/97 原样到 A（只认 96）也被丢 → 视频双向全黑。
                 *  现在按 answer 定 B 腿，A/B codec 不同由下面的 video_xcode
                 *  （H264↔VP8/VP9）转码。 */
                e->neg_v_a_pt  = (uint8_t)va.pt;
                e->neg_v_a_cid = va.cid;
                e->neg_v_b_pt  = (uint8_t)vb.pt;
                e->neg_v_b_cid = vb.cid;
                e->neg_v_valid = 1;
                llog(LOG_INFO, "media",
                     "answer_hook: video A=%s(pt=%u) B=%s(pt=%u)",
                     va.enc, (unsigned)va.pt, vb.enc, (unsigned)vb.pt);
            } else {
                llog(LOG_WARN, "media",
                     "answer_hook: video NOT negotiated — A[ok=%d port=%d "
                     "enc=%s pt=%d cid=%d] B[ok=%d port=%d enc=%s pt=%d cid=%d]",
                     va_ok, va.port, va.enc, va.pt, (int)va.cid,
                     vb_ok, vb.port, vb.enc, vb.pt, (int)vb.cid);
            }
        }
    }

    /*  answer 方向同理：A=WebRTC（a_ws=1）时，B 侧普通 SIP answer
     * 可能只有 audio，补 rejected video m-line 让 Chrome 能正常协商。
     * 用 e->a_ws（端点标志）而非 e->dtls[0]——Phase C 后 SRTP_RELAY 双侧都建 DTLS server。 */
    if (e->a_ws) {
        sdp_ensure_video_mline(out, outsz, &n, "UDP/TLS/RTP/SAVPF");
    }

    /* A=WebRTC：answer 注入 A 侧（fd_rtp[0]）ICE 凭证 + host candidate。
     * setup:passive——浏览器是 Offerer（其 offer 带 setup:actpass），
     * answer 回 passive 则浏览器转 DTLS Client 发起握手，NSBC 恒 Server。
     * 凭证取自 dtls_server 实例（create 内部生成，调用方栈上的 dc 是空壳，
     * 与 offer_hook 注释同理）。
     * 同样必须 per-section 注入——每个 m= 段都要有一套相同的凭证。
     * 用 e->a_ws 而非 e->dtls[0]（Phase C 后 dtls[] 与端点类型解耦）。 */
    if (e->a_ws && !e->dtls[0])
        llog(LOG_WARN, "dtls",
             "answer_hook: a_ws but dtls[0]==NULL — skip ICE/DTLS inject call=%p",
             call);
    if (e->a_ws && e->dtls[0]) {
        char ice_extra[512];
        int ne = mb_ice_extra_build(m, e, 0, ports.a_rtp, "passive",
                                    ice_extra, sizeof(ice_extra));
        if (ne <= 0 || (size_t)ne >= sizeof(ice_extra)) {
            llog(LOG_WARN, "dtls", "answer ice_extra truncated ne=%d", ne);
        } else {
            char tmp[8192];
            /*  关键 guard：只在 B 侧是普通 SIP（!b_ws）时补全 answer 骨架。
             * B 侧是 WebRTC（b_ws）时 answer 已有 BUNDLE/mid/rtcp-mux，
             * 用 sdp_inject_per_section 只注入 ICE 凭证即可，重复注入会被拒。
             * 注意：不能用 dtls[1] 判断——Phase C 后 SRTP_RELAY 双侧都建 DTLS server，
             * dtls[] 只表示 relay 加密能力，与端点类型无关。 */
            int n2;
            if (!e->b_ws) {
                /* B 侧是普通 SIP，answer 是 B 生成的传统 SIP SDP，
                 * 需要补全 WebRTC 骨架才能被 Chrome/JsSIP 接受 */
                const char *rejected_fmt = "a=inactive\r\n";
                n2 = sdp_build_webrtc_answer(
                    out, (size_t)n, tmp, sizeof(tmp),
                    ice_extra, (size_t)ne,
                    rejected_fmt, strlen(rejected_fmt),
                    0 /* start_mid */);
            } else {
                /* 双 WebRTC：B 的 answer 已有 BUNDLE/mid/rtcp-mux，只注入 ICE */
                n2 = sdp_inject_per_section(out, (size_t)n, tmp, sizeof(tmp),
                                            ice_extra, (size_t)ne, 1);
            }
            if (n2 > 0) {
                if ((size_t)n2 >= outsz) {
                    llog(LOG_WARN, "dtls", "answer inject outsz overflow n2=%d outsz=%zu", n2, outsz);
                    return NSBC_NOSPC;
                }
                memcpy(out, tmp, (size_t)n2);
                n = n2;
                out[n] = '\0';
            }
        }
        llog(LOG_DEBUG, "dtls", "SRTP_RELAY: answer inject A-side ICE "
             "credentials fd=%d n=%d", e->relay->fd_rtp[0], ne);
    }
    /*  RFC 5761 最终兜底：WebRTC 腿音视频共用同一媒体端口（BUNDLE）时，
     *  answer 每个未拒绝 m= 段都必须显式带 a=rtcp-mux。骨架缺失/被上游
     *  重建丢掉时在这里补齐；已有则不重复（函数内部判断端口是否复用）。 */
    if (e->a_ws) {
        int mn = sdp_ensure_rtcp_mux(out, outsz, (size_t)n);
        if (mn > 0) {
            llog(LOG_INFO, "media",
                 "answer_hook: injected a=rtcp-mux for shared BUNDLE port "
                 "(n=%d)", mn);
            n = mn;
        }
    }
    /*  REQ-MEDIA-DIR-002：answer 的媒体段方向按 A 的 offer 重算，
     *  绝不把 B 腿 answer 的方向属性透传给 A（B 可能是 a=recvonly）。
     *  逐腿独立终结后，SBC 对 A 恒为 sendrecv 能力。 */
    if (!a_bypass && e->a_offer_sdp && e->a_offer_len) {
        size_t dl = sdp_answer_fix_directions(out, (size_t)n, outsz,
                                              e->a_offer_sdp,
                                              e->a_offer_len);
        if (dl > 0 && dl != (size_t)n) {
            llog(LOG_INFO, "media",
                 "answer_hook: per-leg media direction rewritten (%d→%zu B)",
                 n, dl);
            n = (int)dl;
        }
    }
    /*  REQ-MEDIA-SSRC-004（JSEP / SKILL.md §4.2）：A 是 WebRTC、B 是明文
     *  （mixed-mode）时，answer 的 audio 段必须有 a=ssrc 宣告 SBC 实际发出的
     *  那个 SSRC。值直接取 relay 预分配并固定使用的 plan_out_ssrc[1]
     *  （B→A 方向），与实际 RTP 头里的 SSRC 严格一致，否则 Chrome 会把
     *  收不到 sink 的包丢掉。双 WebRTC 时 SSRC 透传 B 的原值，由 B 的
     *  answer 自带 a=ssrc，这里不重复注入。 */
    if (e->a_ws && !e->b_ws && e->relay && e->relay->plan_out_ssrc[1]) {
        size_t sl = sdp_answer_add_ssrc(out, (size_t)n, outsz,
                                        e->relay->plan_out_ssrc[1]);
        if (sl > (size_t)n) {
            llog(LOG_INFO, "media",
                 "answer_hook: injected a=ssrc:%u cname:nsbc%08x for audio "
                 "section (n=%d→%zu)",
                 (unsigned)e->relay->plan_out_ssrc[1],
                 (unsigned)e->relay->plan_out_ssrc[1], n, sl);
            n = (int)sl;
        }
    }
    /* B=WebRTC：answer SDP 来自 B（此时 answer_hook 的 in 就是 B 的 answer），
     * 提取 B 的 fingerprint 注入 dtls[1]，完成后握手自动校验。
     * 注意：dtls[1] 早在 offer_hook 就已创建，当时 B 的 answer SDP 还没来，
     * 所以 B 的 fingerprint 必须推迟到这里才注入——这就是 dtls_server_set_peer_fp
     * 存在的唯一理由。 */
    if (e->dtls[1]) {
        inject_peer_fp(e->dtls[1], in, inlen);
    }
    /*  诊断：①原始 B 的 answer（改写前）②最终 answer（改写后） */
    {
        const char *lp = in;
        for (int li = 0; lp && lp < in + inlen; ++li) {
            const char *le = memchr(lp, '\n', (size_t)(in + inlen - lp));
            size_t ll = le ? (size_t)(le - lp) : strlen(lp);
            llog(LOG_INFO, "dtls", "B_ANSWER_RAW[%d]: %.*s", li, (int)ll, lp);
            lp = le ? le + 1 : NULL;
        }
    }
    {
        const char *lp = out;
        for (int li = 0; lp && lp < out + n; ++li) {
            const char *le = memchr(lp, '\n', (size_t)(out + n - lp));
            size_t ll = le ? (size_t)(le - lp) : strlen(lp);
            llog(LOG_INFO, "dtls", "ANSWER_OUT[%d]: %.*s", li, (int)ll, lp);
            lp = le ? le + 1 : NULL;
        }
    }
    return n;
}

/* ==================================================================
 * B 发起 re-INVITE 的对称逐腿终结（第 1 项 · 反向）
 * ==================================================================
 * 角色约定（与正向 hook 参数顺序保持一致：in = 收到的 SDP，out = 发出去的 SDP）：
 *   bridge_offer_hook_rev  : in = B 的原始 offer，out = 发往 A 的 offer
 *   bridge_answer_hook_rev : in = A 的原始 answer，out = 发往 B 的 answer
 *
 * 原始终态 SDP 仍由 b2bua 保管（leg[1].offer / leg[0].answer），
 * bridge_confirm 从中提取每腿 codec；本层只额外保存 B 原始 offer，
 * 用于 A 的 answer 回来时重建"回给 B 的 answer"。
 * BYPASS / 任一腿 WebRTC 保持原样（WebRTC 的 ICE/DTLS 重协商不在本期范围）。 */
int bridge_offer_hook_rev(void *call, const char *in, size_t inlen,
                          char *out, size_t outsz, void *ud)
{
    bridge_mgr_t *m = ud;
    cnode_t *e = NULL;
    {
        br_shard_t *s = &m->sh[ptr_shard(call)];
        pthread_mutex_lock(&s->lock);
        e = entry_find(m, call);
        pthread_mutex_unlock(&s->lock);
    }
    if (!e || !in || !inlen) {
        /* 无 relay 记录 / 无 body：原样透传（不制造 cnode） */
        if (inlen >= outsz) return NSBC_NOSPC;
        if (inlen) memcpy(out, in, inlen);
        out[inlen] = '\0';
        return (int)inlen;
    }

    /* 复位上一轮终结结果，并保存 B 原始 offer（覆盖式，失败清空） */
    e->neg_valid = 0;
    e->rev_pending = 0;
    e->neg_a_pt = e->neg_b_pt = 0xFF;
    e->neg_v_valid = 0;
    e->neg_v_a_pt = e->neg_v_b_pt = 0xFF;
    e->neg_v_a_cid = e->neg_v_b_cid = CODEC_NONE;
    {
        char *cp = (char *)malloc(inlen + 1);
        if (cp) {
            memcpy(cp, in, inlen);
            cp[inlen] = '\0';
        }
        free(e->b_offer_sdp);
        e->b_offer_sdp = cp;
        e->b_offer_len = cp ? inlen : 0;
        e->rev_pending = cp ? 1 : 0;
    }

    if (inlen >= outsz) return NSBC_NOSPC;
    memcpy(out, in, inlen);
    out[inlen] = '\0';
    int n = (int)inlen;

    /* BYPASS / 任一腿 WebRTC：不改写（保持既有透传语义） */
    if (!e->relay || e->mode == MB_BYPASS || e->a_ws || e->b_ws)
        return n;

    /* 双明文：先把 B 的 offer 锚定到 relay 的 A 侧端口（对称于正向
     * offer → B 用 b_rtp），否则 A 会拿到 B 的原始地址，re-INVITE 后
     * 两端直连绕过 SBC，转码与录音同时失效。dir=ASIS 只改端口/c=。 */
    {
        int rn = bridge_rewrite_sdp(in, inlen, out, outsz,
                                    mb_sdp_adv_ip(m, e, 0),
                                    rtp_relay_port(e->relay, 0),
                                    rtp_relay_video_port(e->relay, 0),
                                    MB_SDP_ASIS);
        if (rn < 0) return NSBC_NOSPC;
        n = rn;
        out[n] = '\0';
    }

    /* B → A：在 B 的 fmt-list 尾部追加 SBC 可双向处理的静态音频 PT，
     * 让 A 有机会选中 SBC 支持且可转码的 codec。 */
    size_t xl = (size_t)n;
    int xadd = sdp_xc_add_offer_audio(out, &xl, outsz);
    if (xadd > 0) {
        n = (int)xl;
        llog(LOG_INFO, "media",
             "offer_rev_hook: per-leg SDP termination — appended %d SBC audio PT(s), n=%d",
             xadd, n);
    }
    return n;
}

int bridge_answer_hook_rev(void *call, const char *in, size_t inlen,
                           char *out, size_t outsz, void *ud)
{
    bridge_mgr_t *m = ud;
    cnode_t *e = NULL;
    {
        br_shard_t *s = &m->sh[ptr_shard(call)];
        pthread_mutex_lock(&s->lock);
        e = entry_find(m, call);
        pthread_mutex_unlock(&s->lock);
    }
    if (!e || !e->relay || !in || !inlen) {
        if (inlen >= outsz) return NSBC_NOSPC;
        if (inlen) memcpy(out, in, inlen);
        out[inlen] = '\0';
        return (int)inlen;
    }
    if (e->mode == MB_BYPASS || e->a_ws || e->b_ws ||
        !e->rev_pending || !e->b_offer_sdp || !e->b_offer_len) {
        if (inlen >= outsz) return NSBC_NOSPC;
        memcpy(out, in, inlen);
        out[inlen] = '\0';
        return (int)inlen;
    }
    e->rev_pending = 0;   /* 只处理这一轮 offer 对应的 answer */

    e->neg_valid = 0;   /* 先失效，只有重建成功才重新置位 */
    e->pmap_n[0] = e->pmap_n[1] = 0;   /* payload map 随协商失效 */
    e->neg_v_valid = 0;
    e->neg_v_a_pt = e->neg_v_b_pt = 0xFF;
    e->neg_v_a_cid = e->neg_v_b_cid = CODEC_NONE;
    uint8_t apts[8], bpts[8];
    codec_id_t acids[8], bcids[8];
    int an = sdp_extract_audio_codecs(in, inlen, apts, acids, 8);
    int bn = sdp_extract_audio_codecs(e->b_offer_sdp, e->b_offer_len,
                                      bpts, bcids, 8);
    int ai = -1, bi = -1;
    for (int i = 0; i < an; ++i) {
        if (acids[i] != CODEC_NONE && codec_can_decode(acids[i]) &&
            codec_can_encode(acids[i]) &&
            mb_fmtp_usable(acids[i], in, (size_t)inlen, apts[i])) {
            ai = i;
            break;
        }
    }
    for (int i = 0; i < bn; ++i) {
        if (bcids[i] != CODEC_NONE && codec_can_decode(bcids[i]) &&
            codec_can_encode(bcids[i]) &&
            mb_fmtp_usable(bcids[i], e->b_offer_sdp, e->b_offer_len, bpts[i])) {
            bi = i;
            break;
        }
    }
    if (ai < 0 || bi < 0) {
        e->neg_a_pt = e->neg_b_pt = 0xFF;
        if (inlen >= outsz) return NSBC_NOSPC;
        memcpy(out, in, inlen);
        out[inlen] = '\0';
        return (int)inlen;
    }

    /* 回给 B 的 answer 先锚定到 relay 的 B 侧端口（对称于正向 answer → A
     * 用 a_rtp），否则 B 会把远端地址改成 A，re-INVITE 后绕过 SBC。 */
    int rn = bridge_rewrite_sdp(in, inlen, out, outsz,
                                mb_sdp_adv_ip(m, e, 1),
                                rtp_relay_port(e->relay, 1),
                                rtp_relay_video_port(e->relay, 1),
                                MB_SDP_PLAIN);
    if (rn < 0) return NSBC_NOSPC;
    out[rn] = '\0';

    /* 回给 B 的 answer 只保留 B 侧最终音频 codec 与 B 的 telephone-event PT，
     * 绝不把 A 腿的 PT 泄漏给 B（否则 B 收到未 offer 过的 PT → 488/BYE）。 */
    size_t xl = (size_t)rn;
    if (!sdp_xc_answer_for_a(out, &xl, outsz, e->b_offer_sdp, e->b_offer_len,
                             (int)bpts[bi])) {
        e->neg_a_pt = e->neg_b_pt = 0xFF;
        if (inlen >= outsz) return NSBC_NOSPC;
        memcpy(out, in, inlen);
        out[inlen] = '\0';
        return (int)inlen;
    }
    e->neg_a_pt = apts[ai];
    e->neg_a_cid = acids[ai];
    e->neg_b_pt = bpts[bi];
    e->neg_b_cid = bcids[bi];
    e->neg_a_te = find_dtmf_pt(in, inlen);
    e->neg_b_te = find_dtmf_pt(e->b_offer_sdp, e->b_offer_len);
    e->neg_valid = 1;
    {
        const codec_ops_t *ao = codec_registry_find(acids[ai]);
        const codec_ops_t *bo = codec_registry_find(bcids[bi]);
        llog(LOG_INFO, "media",
             "answer_rev_hook: per-leg SDP termination A=%s(pt=%u) "
             "B=%s(pt=%u) te=%u/%u",
             ao ? ao->name : "?", (unsigned)e->neg_a_pt,
             bo ? bo->name : "?", (unsigned)e->neg_b_pt,
             (unsigned)e->neg_a_te, (unsigned)e->neg_b_te);
    }

    /* 视频逐腿终结（B 发起 re-INVITE）：B offer / A answer 的映射。
     * 注意从 in（A 原始 answer）取 A 侧视频 codec，不能从 out 取——
     * out 已被 sdp_xc_answer_for_a 改写成 B 侧 codec。 */
    {
        sdp_vsel_t vb_off, va_ans;
        if (sdp_video_select(e->b_offer_sdp, e->b_offer_len, &vb_off) &&
            vb_off.port > 0 &&
            sdp_video_select(in, inlen, &va_ans) && va_ans.port > 0) {
            e->neg_v_b_pt  = (uint8_t)vb_off.pt;
            e->neg_v_b_cid = vb_off.cid;
            e->neg_v_a_pt  = (uint8_t)va_ans.pt;
            e->neg_v_a_cid = va_ans.cid;
            e->neg_v_valid = 1;
            llog(LOG_INFO, "media",
                 "answer_rev_hook: video B=%s(pt=%u) A=%s(pt=%u)",
                 vb_off.enc, (unsigned)vb_off.pt,
                 va_ans.enc, (unsigned)va_ans.pt);
        }
    }
    return (int)xl;
}

void bridge_release_call(bridge_mgr_t *m, void *call)
{
    if (!m || !call) return;
    br_shard_t *s = &m->sh[ptr_shard(call)];
    cnode_t *found = NULL;
    pthread_mutex_lock(&s->lock);
    cnode_t **pp = &s->head;
    while (*pp) {
        if ((*pp)->call == call) {
            found = *pp;
            *pp = found->next;
            found->next = NULL;
            break;
        }
        pp = &(*pp)->next;
    }
    rtp_relay_t *r = found ? found->relay : NULL;
    if (r)
        /* cnode 所有权统一移交 r->retire_node（已摘 shard 链，外部注入不再能找到），
         * 由 mb__relay_free_final 在 r 最后引用归零时销毁：
         *  - 普通路径：rtp_relay_stop 内 reactor_call 屏障后同步 drop 引用即完成销毁；
         *  - 回调栈内重入路径：延后到 relay_cb 退出（relay_recv_one 出栈后）销毁；
         *  - reactor_call 持续失败兜底路径：等 slot 真正摘除后再销毁。
         * 三种路径下 e 都不会在 relay_recv_one 或外部发送者仍使用时被提前释放。 */
        r->retire_node = found;
    pthread_mutex_unlock(&s->lock);
    if (!found) {
        llog(LOG_INFO, "media", "bridge_release_call: call=%p NOT FOUND in shard", call);
        return;
    }

    llog(LOG_INFO, "media", "bridge_release_call: call=%p relay=%p mode=%d",
         call, (void *)r, found->mode);
    if (r) {
        rtp_relay_stop(r);
        /* 此后 r 与 found 均已由 r 的引用计数链接管，绝不再解引用 */
    } else {
        cnode_destroy_all(found);
    }
}

/*  HA P1: 反向绑定 — 给定新 call_key 挂入 bridge_mgr shard。
 * 和 bridge_release_call 对称：同 ptr_shard → 同 shard 锁 → 同 cnode 生命周期。
 * rebuild 侧负责 rtp_relay_start + set_peer 把 relay 内部状态建好再调此函数；
 * 本函数补齐 relay->node 绑定并在锁外 arm relay（b2b_ha.c 依赖此契约）。 */
int bridge_register_call(bridge_mgr_t *m, void *call_key,
                         rtp_relay_t *relay, mb_mode_t mode)
{
    if (!m || !call_key || !relay) return NSBC_INVAL;

    br_shard_t *s = &m->sh[ptr_shard(call_key)];
    pthread_mutex_lock(&s->lock);

    /* 幂等: 已存在就跳过。FULL resync 重发同一 dialog 多次时这里会 hit */
    cnode_t *dup = entry_find(m, call_key);
    if (dup) {
        pthread_mutex_unlock(&s->lock);
        return NSBC_AGAIN;
    }

    cnode_t *ne = calloc(1, sizeof(*ne));
    if (!ne) { pthread_mutex_unlock(&s->lock); return NSBC_NOMEM; }
    ne->call  = call_key;
    ne->relay = relay;
    ne->mode  = mode;
    ne->xcode_src_pt[0] = ne->xcode_src_pt[1] = 0xFF;
    ne->xcode_dst_pt[0] = ne->xcode_dst_pt[1] = 0xFF;
    ne->neg_a_pt = ne->neg_b_pt = 0xFF;
    ne->dir[0] = ne->dir[1] = SDP_DIR_SENDRECV;
    ne->next  = s->head;
    s->head   = ne;
    /* #10 补齐反向指针，与 offer_hook 的 e->relay->node = e 对称 */
    relay->node = ne;

    pthread_mutex_unlock(&s->lock);
    /* #10 在 shard 锁外 arm（内部走 reactor_call，禁止持 shard 锁跨线程等待） */
    rtp_relay_arm(m, relay);
    llog(LOG_INFO, "media", "HA rebuild: bridge_register_call call=%p relay=%p mode=%d",
         call_key, (void *)relay, mode);
    return NSBC_OK;
}

/* 录音回调统一分发：主槽 cfg.rec_feed_fn + 动态 rec_hooks（recording 模块自注册）。
 * RX 方向原本内联了一份；注入方向（bridge_send_raw）也必须走同一套 ——
 * recording 模块 Phase 0 起已改为 bridge_add_rec_feed_hook 自注册，
 * cfg.rec_feed_fn 往往是 NULL，只喂主槽 → AI/IVR 注入音频进不了录音。 */
static void bridge_rec_dispatch(bridge_mgr_t *m, void *call_key,
                                const void *payload, size_t len, int leg, int pt)
{
    if (!m || !payload || len == 0) return;
    if (m->cfg.rec_feed_fn)
        m->cfg.rec_feed_fn(m->cfg.rec_feed_ud, call_key, payload, len, leg, pt);

    void *head = __atomic_load_n(&g_rec_hook_cnt, __ATOMIC_ACQUIRE) > 0
        ? __atomic_load_n(&m->rec_hooks, __ATOMIC_ACQUIRE) : NULL;
    if (!head) return;

    mb_rec_hook_t *local[MB_REC_HOOK_MAX];
    int nh = 0;
    pthread_mutex_lock(&m->rec_hook_lock);
    for (mb_rec_hook_t *h = __atomic_load_n(&m->rec_hooks, __ATOMIC_RELAXED);
         h && nh < MB_REC_HOOK_MAX; h = h->next) {
        __atomic_add_fetch(&h->refs, 1, __ATOMIC_RELAXED);
        local[nh++] = h;
    }
    pthread_mutex_unlock(&m->rec_hook_lock);

    ++rec_hook_dispatch_depth;
    for (int hi = 0; hi < nh; ++hi)
        local[hi]->fn(local[hi]->ud, call_key, payload, len, leg, pt);
    --rec_hook_dispatch_depth;

    if (nh > 0) {
        int wake = 0;
        for (int hi = 0; hi < nh; ++hi) {
            if (__atomic_sub_fetch(&local[hi]->refs, 1, __ATOMIC_SEQ_CST) == 0 &&
                __atomic_load_n(&m->rec_hook_waiters, __ATOMIC_SEQ_CST) > 0)
                wake = 1;
        }
        if (wake) {
            pthread_mutex_lock(&m->rec_hook_lock);
            pthread_cond_broadcast(&m->rec_hook_cond);
            pthread_mutex_unlock(&m->rec_hook_lock);
        }
    }
}

/* 当前发送目标：comedia latch 优先，SDP peer 兜底，都没有返回 NULL */
static const nsbc_sa_t *relay_raw_dst(const rtp_relay_t *r, int side)
{
    return r->latched[side] ? &r->latch[side]
         : (r->have_peer[side] ? &r->peer[side] : NULL);
}

/* 把一帧明文 RTP 发到指定 side（必要时 SRTP protect，成功喂录音）。
 * frame 会被就地加密，因此调用方不要再引用 frame 的内容。
 * 返回 sendto 结果（>0 字节数 / <0 失败）。 */
static int relay_raw_send(rtp_relay_t *r, bridge_mgr_t *m, void *call_key,
                          int side, uint8_t *frame, size_t *frame_len,
                          size_t cap, const void *payload, size_t payload_len,
                          uint8_t pt)
{
    const nsbc_sa_t *dst = relay_raw_dst(r, side);
    if (!dst) return -ENODEV;

    size_t flen = *frame_len;
    /* ★ P1-22 FIX: 注入方向必须经过 SRTP protect 再发。
     * 原实现直接 sendto 明文 RTP —— AI 音频注入在 mixed-mode
     * （明文腿 → WebRTC 腿）下会被 WebRTC 客户端丢弃（解不开 SRTP）。 */
    if (__atomic_load_n(&r->srtp[side], __ATOMIC_ACQUIRE)) {
        int prc = relay_srtp_protect(r, side, frame, &flen, cap, 0);
        if (prc != NSBC_OK) {
            static __thread int p22_seen = 0;
            if (p22_seen++ % 100 == 0)
                llog(LOG_WARN, "media",
                     "★BRIDGE_RAW_SRTP_PROTECT_FAIL side=%d rc=%d", side, prc);
            return -EIO;
        }
    }
    *frame_len = flen;

    ssize_t ret = sendto(r->fd_rtp[side], frame, flen, MSG_NOSIGNAL,
                         (const struct sockaddr *)&dst->ss, dst->len);
    if (ret > 0) {
        /* ★ 录音"系统侧"轨（2026-12-23）：AI / IVR / 回铃音的注入音频以前
         * 完全不进录音，只有主叫话机喇叭的回声（音量极小），所以录音里
         * AI 声音"听得见但很小"。这里按 leg=1 喂给录音（B 腿＝系统侧：
         * 转人工前后分别是"人工座席 / AI"），配合 recorder 的时间轴对齐，
         * 立体声 mix 左=主叫、右=AI或座席，时间轴一致。
         * 注意必须走 bridge_rec_dispatch：recording 模块是动态 hook 注册，
         * 只喂 cfg.rec_feed_fn（可能为 NULL）等于没喂。 */
        bridge_rec_dispatch(m, call_key, payload, payload_len, 1, (int)pt);
    }
    return (int)ret;
}

/* 入队一帧明文 RTP。成功返回 1；帧过大/分配失败返回 0（调用方走原路径）。 */
static int relay_inj_enqueue(rtp_relay_t *r, int side,
                             const uint8_t *frame, size_t flen)
{
    if (flen > MB_INJ_SLOT_MAX) return 0;

    pthread_mutex_lock(&r->inj_lock);
    if (!r->inj_q) {
        r->inj_q = malloc((size_t)MB_INJ_SLOTS * MB_INJ_SLOT_MAX);
        if (!r->inj_q) {
            pthread_mutex_unlock(&r->inj_lock);
            return 0;
        }
        r->inj_q_hop = r->inj_q_top = 0;
    }
    uint16_t next = (uint16_t)((r->inj_q_hop + 1) % MB_INJ_SLOTS);
    if (next == r->inj_q_top) {
        /* 队列满：丢最老一帧保最新（宁可开头截断也不能整段停住） */
        r->inj_q_len[r->inj_q_top] = 0;
        r->inj_q_top = (uint16_t)((r->inj_q_top + 1) % MB_INJ_SLOTS);
        ++r->inj_q_drop;
    }
    uint8_t *slot = r->inj_q + (size_t)r->inj_q_hop * MB_INJ_SLOT_MAX;
    memcpy(slot, frame, flen);
    r->inj_q_len[r->inj_q_hop]  = (uint16_t)flen;
    r->inj_q_side[r->inj_q_hop] = (uint8_t)side;
    if (!r->inj_q_first_ms) r->inj_q_first_ms = nsbc_now_ms();
    r->inj_q_hop = next;
    pthread_mutex_unlock(&r->inj_lock);
    return 1;
}

/* 冲刷积压帧（按入队顺序真正发出）。
 * max_frames > 0 时本次最多发这么多帧（限速：让积压按几倍速排出，
 * 而不是瞬间灌出上百个包把终端抖动缓冲冲掉）。
 * 返回本次成功发出的帧数；队列排空时打印累计条数。 */
static int relay_inj_flush(rtp_relay_t *r, bridge_mgr_t *m, void *call_key,
                           int max_frames)
{
    if (!r->inj_q) return 0;

    int sent = 0;
    uint8_t pbuf[MB_INJ_SLOT_MAX];
    pthread_mutex_lock(&r->inj_lock);
    while (r->inj_q_top != r->inj_q_hop &&
           (max_frames <= 0 || sent < max_frames)) {
        uint8_t *slot = r->inj_q + (size_t)r->inj_q_top * MB_INJ_SLOT_MAX;
        size_t flen = r->inj_q_len[r->inj_q_top];
        int    side = r->inj_q_side[r->inj_q_top];
        r->inj_q_len[r->inj_q_top] = 0;
        r->inj_q_top = (uint16_t)((r->inj_q_top + 1) % MB_INJ_SLOTS);
        if (flen <= 12) continue;
        /* slot 内是入队时未加密的明文 RTP；protect 会就地加密，因此录音用的
         * 明文 payload 先拷到栈上，否则录到的是密文。 */
        size_t plen = flen - 12;
        memcpy(pbuf, slot + 12, plen);
        int rc = relay_raw_send(r, m, call_key, side, slot, &flen,
                                MB_INJ_SLOT_MAX, pbuf, plen,
                                (uint8_t)(slot[1] & 0x7F));
        if (rc > 0) ++sent;
    }
    r->inj_q_flushed += (uint32_t)sent;
    if (r->inj_q_top == r->inj_q_hop) {
        /* 排空：打一条汇总日志（限速的话会分多次调用才走完） */
        if (r->inj_q_flushed > 0)
            llog(LOG_INFO, "mb",
                 "send_raw FLUSH DONE call=%p total=%u frames (开场白补发完毕)",
                 call_key, r->inj_q_flushed);
        r->inj_q_flushed = 0;
        r->inj_q_first_ms = 0;
    }
    pthread_mutex_unlock(&r->inj_lock);
    return sent;
}

/* 丢弃全部积压帧（等 latch 超时放弃时用）。返回丢弃帧数。 */
static int relay_inj_drop_all(rtp_relay_t *r)
{
    if (!r->inj_q) return 0;

    int n = 0;
    pthread_mutex_lock(&r->inj_lock);
    while (r->inj_q_top != r->inj_q_hop) {
        n += r->inj_q_len[r->inj_q_top] ? 1 : 0;
        r->inj_q_len[r->inj_q_top] = 0;
        r->inj_q_top = (uint16_t)((r->inj_q_top + 1) % MB_INJ_SLOTS);
    }
    r->inj_q_first_ms = 0;
    pthread_mutex_unlock(&r->inj_lock);
    return n;
}

/* ======================================================================
 * REQ-AI-001：RTP payload 注入（给 ai_dialog / hold / 未来 broadcast 用）
 * 桥接层只做：找 relay → 选 dst（latch 优先 peer fallback）→ 构造 RTP 头 → sendto
 * 不做 codec 转换、不做 SSRC 白名单校验（外部注入走内部 SSRC 是已知可信场景）。
 * 每次调用自动推进 *seq / *ts（供下一次用）。
 * ====================================================================== */
int bridge_send_raw(bridge_mgr_t *m, void *call_key, int leg,
                    const void *payload, size_t len, uint8_t pt,
                    uint32_t ssrc, uint16_t *seq, uint32_t *ts, uint32_t ts_inc){
    if (!m || !call_key || !payload || len == 0 || leg < 0 || leg > 1) return -EINVAL;

    rtp_relay_t *r = NULL;
    int local_media = 0;
    {
        br_shard_t *s = &m->sh[ptr_shard(call_key)];
        pthread_mutex_lock(&s->lock);
        cnode_t *e = entry_find(m, call_key);
        if (e && e->relay) {
            r = e->relay;
            mb__relay_ref(r);
            local_media = e->local_media ? 1 : 0;
        }
        pthread_mutex_unlock(&s->lock);
    }
    if (!r || __atomic_load_n(&r->dead, __ATOMIC_ACQUIRE)) {
        if (r) mb__relay_unref(r);
        return -ENODEV;
    }

    int dst_side = 1 - leg;  /* 向 leg 对侧发 */
    int ret = 0;
    /*  单腿本地媒体：只有 A 侧（side=0），AI 注入一律发回 A，
     * 否则 1-leg 会算到不存在对侧 → -ENODEV（"听不到 AI"根因之一）。 */
    if (local_media)
        dst_side = 0;
    const nsbc_sa_t *dst = relay_raw_dst(r, dst_side);

    /* 诊断：前 10 次打印发送方向 + 真实目标地址，确认 AI 注入发往哪里 */
    if (dst) {
        static unsigned dbg = 0;
        if (dbg++ % 25 == 0) {
            char dipa[INET6_ADDRSTRLEN] = {0};
            uint16_t dport = 0;
            if (dst->ss.ss_family == AF_INET) {
                inet_ntop(AF_INET, &((struct sockaddr_in *)&dst->ss)->sin_addr,
                          dipa, sizeof(dipa));
                dport = ntohs(((struct sockaddr_in *)&dst->ss)->sin_port);
            } else if (dst->ss.ss_family == AF_INET6) {
                inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&dst->ss)->sin6_addr,
                          dipa, sizeof(dipa));
                dport = ntohs(((struct sockaddr_in6 *)&dst->ss)->sin6_port);
            }
            llog(LOG_INFO, "mb",
                 "send_raw leg=%d dst_side=%d dst=%s:%u local_media=%d "
                 "latched[0]=%d latched[1]=%d have_peer[0]=%d have_peer[1]=%d "
                 "srtp[0]=%d srtp[1]=%d fd=%d len=%zu",
                 leg, dst_side, dipa, (unsigned)dport,
                 local_media,
                 r->latched[0], r->latched[1], r->have_peer[0], r->have_peer[1],
                 r->srtp[0] ? 1 : 0, r->srtp[1] ? 1 : 0,
                 r->fd_rtp[dst_side], len);
        }
    }

    if (len + 12 > 2048) { ret = -EMSGSIZE; goto out; } /* 大帧安全兜底 */

    /* 构造 RTP 头 + payload —— 栈上 2KB，不分配 */
    unsigned char frame[2048];
    frame[0] = 0x80;          /* V=2, P=0, X=0, CC=0 */
    frame[1] = pt & 0x7F;     /* M=0, PT（bit 7 是 marker）*/
    uint16_t seq_cur = *seq;
    uint32_t ts_cur  = *ts;
    frame[2] = (seq_cur >> 8) & 0xFF; frame[3] = seq_cur & 0xFF;
    frame[4] = (ts_cur >> 24) & 0xFF; frame[5] = (ts_cur >> 16) & 0xFF;
    frame[6] = (ts_cur >> 8) & 0xFF;  frame[7] = ts_cur & 0xFF;
    frame[8] = (ssrc >> 24) & 0xFF;   frame[9] = (ssrc >> 16) & 0xFF;
    frame[10] = (ssrc >> 8) & 0xFF;   frame[11] = ssrc & 0xFF;
    memcpy(frame + 12, payload, len);

    /*  BUG-A：latch 未建立时 SDP 地址未必可达（软电话把公网/私网地址写进 SDP），
     *  盲发等于把 AI 音频整段丢掉。先按序缓存，latch 后统一冲刷。 */
    if (local_media && !r->latched[dst_side] && !r->inj_q_giveup) {
        uint64_t now = nsbc_now_ms();
        if (r->inj_q_first_ms && now - r->inj_q_first_ms > MB_INJ_GIVEUP_MS) {
            int dropped = relay_inj_drop_all(r);
            r->inj_q_giveup = 1;
            llog(LOG_WARN, "media",
                 "INJ_GIVEUP call=%p 等 latch 超时 %ums，丢弃 %d 帧后回退盲发",
                 call_key, (unsigned)MB_INJ_GIVEUP_MS, dropped);
        } else if (relay_inj_enqueue(r, dst_side, frame, 12 + len)) {
            /* 计数器照常推进：调用方（AI TX）的节拍不因缓冲而停滞 */
            *seq = (uint16_t)(seq_cur + 1);
            *ts  = ts_cur + ts_inc;
            static unsigned inj_dbg = 0;
            if (inj_dbg++ % 25 == 0)
                llog(LOG_INFO, "mb",
                     "send_raw BUFFER leg=%d dst_side=%d latched=0 have_peer=%d "
                     "len=%zu drop=%u (等 comedia latch 后补发)",
                     leg, dst_side, r->have_peer[dst_side], len, r->inj_q_drop);
            ret = (int)(12 + len);
            goto out;
        }
        /* 入队失败（帧过大 / 内存不足）→ 落到下面的原路径 */
    }

    /* latch 已建立：按节拍限速补发积压帧（不能一次灌完，见 MB_INJ_FLUSH_PER_CALL） */
    if (r->inj_q && r->inj_q_top != r->inj_q_hop) {
        relay_inj_flush(r, m, call_key, MB_INJ_FLUSH_PER_CALL);
    }

    if (!dst) { ret = -ENODEV; goto out; }

    size_t frame_len = 12 + len;
    ret = relay_raw_send(r, m, call_key, dst_side, frame, &frame_len,
                         sizeof(frame), payload, len, pt);
    if (ret > 0) {
        /* 成功才推进计数器（让调用方知道下次用什么值） */
        *seq = (uint16_t)(seq_cur + 1);
        *ts  = ts_cur + ts_inc;
    }
out:
    mb__relay_unref(r);
    return ret;
}

/* ======================================================================
 * 会议视频回送（conf_engine）：整包 RTP 注入到指定腿
 *
 * 与 bridge_send_raw 的差异：
 *   - 保留调用方组好的完整 RTP 包（PT/marker/时间戳/分片语义不变）
 *   - 走该腿的视频 fd（明文腿 fd_vrtp，WebRTC BUNDLE 腿回退 fd_rtp）
 *   - 目标地址用 relay_video_dst_sel（含 NAT 回退与 comedia latch）
 *   - SRTP 腿自动 protect
 * 返回 sendto 字节数；<0 表示失败（-ENODEV 未 latch / 无 relay）。
 * ====================================================================== */
int bridge_send_video(bridge_mgr_t *m, void *call_key, int leg,
                      const void *rtp_pkt, size_t len)
{
    rtp_relay_t *r = NULL;
    const nsbc_sa_t *dst;
    uint8_t buf[RELAY_BUF];
    size_t slen;
    int dst_side, ofd, ret, local_media = 0;

    if (!m || !call_key || !rtp_pkt || len < 12 || leg < 0 || leg > 1)
        return -EINVAL;

    /* #2 同 bridge_send_raw：shard 锁内取引用 + 读 local_media，解锁后只碰 r */
    {
        br_shard_t *s = &m->sh[ptr_shard(call_key)];
        pthread_mutex_lock(&s->lock);
        cnode_t *e = entry_find(m, call_key);
        if (e && e->relay) {
            r = e->relay;
            mb__relay_ref(r);
            local_media = e->local_media ? 1 : 0;
        }
        pthread_mutex_unlock(&s->lock);
    }
    if (!r || __atomic_load_n(&r->dead, __ATOMIC_ACQUIRE)) {
        if (r) mb__relay_unref(r);
        return -ENODEV;
    }

    dst_side = 1 - leg;
    if (local_media)
        dst_side = 0;

    dst = relay_video_dst_sel(r, dst_side);
    if (!dst || dst->ss.ss_family == AF_UNSPEC || dst->len == 0) {
        ret = -ENODEV;
        goto out;
    }
    if (len + 128 > sizeof(buf)) {
        ret = -EMSGSIZE;
        goto out;
    }

    memcpy(buf, rtp_pkt, len);
    slen = len;
    if (__atomic_load_n(&r->srtp[dst_side], __ATOMIC_ACQUIRE)) {
        if (relay_srtp_protect(r, dst_side, buf, &slen, sizeof(buf), 0) != NSBC_OK) {
            ret = -EIO;
            goto out;
        }
    }
    ofd = (r->fd_vrtp[dst_side] >= 0) ? r->fd_vrtp[dst_side]
                                      : r->fd_rtp[dst_side];
    ret = (int)sendto(ofd, buf, slen, MSG_NOSIGNAL,
                      (const struct sockaddr *)&dst->ss, dst->len);
out:
    mb__relay_unref(r);
    return ret;
}

int bridge_enable_conf_video(bridge_mgr_t *m, void *call_key, int on)
{
    cnode_t *e;
    if (!m || !call_key)
        return NSBC_INVAL;
    e = entry_get(m, call_key);
    if (!e)
        return NSBC_NOENT;
    __atomic_store_n(&e->conf_video, on ? 1 : 0, __ATOMIC_RELEASE);
    return NSBC_OK;
}

/*  A 腿端点是否 WebRTC（单腿本地媒体 / 会议腿）。
 *  返回 1=WebRTC，0=明文 SIP，<0=无此呼叫。
 *  上层（b2bua）据此决定是否给 answer 补 a=ssrc 等 WebRTC 专属属性——
 *  业务层不重复解析 SDP，端点类型由媒体层单一来源给出。 */
int bridge_call_is_webrtc(void *call_key, void *ud)
{
    bridge_mgr_t *m = ud;
    cnode_t *e;
    if (!m || !call_key)
        return NSBC_INVAL;
    e = entry_get(m, call_key);
    if (!e)
        return NSBC_NOENT;
    return e->a_ws ? 1 : 0;
}

/*  给 answer 的指定 m= 段（media="audio"/"video"）追加 a=ssrc 声明。
 *  WebRTC 必需：SBC 会重写/自选出向 SSRC（会议引擎每腿独立 SSRC），
 *  不在 SDP 里声明，浏览器按"未声明 SSRC"把整条流丢弃。
 *  返回新长度；未变更返回原 len。 */
size_t bridge_answer_add_media_ssrc(char *ans, size_t len, size_t cap,
                                    const char *media, uint32_t ssrc)
{
    if (!ans || !media || !ssrc || len == 0 || len >= cap)
        return len;
    return sdp_answer_add_media_ssrc(ans, len, cap, media, ssrc);
}


/* REQ-AI-001：rec_feed_fn 动态 hook 注册。
 * add 返回 hook 节点指针（调用方保存，remove 时传同指针）。
 * 线程安全：持 rec_hook_lock 增删；移除会等待已开始的媒体回调结束。
 * hook 节点 malloc 在 mgr 上，bridge_mgr_destroy 时统一 free。 */
void *bridge_add_rec_feed_hook(bridge_mgr_t *m, mb_rec_hook_fn fn, void *ud)
{
    if (!m || !fn) return NULL;
    mb_rec_hook_t *h = (mb_rec_hook_t *)calloc(1, sizeof(*h));
    if (!h) return NULL;
    h->fn = fn;
    h->ud = ud;
    pthread_mutex_lock(&m->rec_hook_lock);
    unsigned count = 0;
    for (mb_rec_hook_t *it =
             __atomic_load_n(&m->rec_hooks, __ATOMIC_RELAXED);
         it; it = it->next)
        ++count;
    if (count >= MB_REC_HOOK_MAX) {
        pthread_mutex_unlock(&m->rec_hook_lock);
        free(h);
        llog(LOG_WARN, "media", "recording hook limit reached (%u)",
             MB_REC_HOOK_MAX);
        return NULL;
    }
    h->next = __atomic_load_n(&m->rec_hooks, __ATOMIC_RELAXED);
    __atomic_store_n(&m->rec_hooks, h, __ATOMIC_RELEASE);
    /* 先挂链发布再递增有效计数：读者在 cnt>0 后还会进锁重读链表，顺序安全 */
    __atomic_add_fetch(&g_rec_hook_cnt, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&m->rec_hook_lock);
    return h;
}

int bridge_remove_rec_feed_hook(bridge_mgr_t *m, void *hook_ptr)
{
    if (!m || !hook_ptr) return -EINVAL;
    if (rec_hook_dispatch_depth > 0) return -EDEADLK;
    mb_rec_hook_t *target = (mb_rec_hook_t *)hook_ptr;
    pthread_mutex_lock(&m->rec_hook_lock);
    mb_rec_hook_t *head =
        __atomic_load_n(&m->rec_hooks, __ATOMIC_RELAXED);
    mb_rec_hook_t *prev = NULL;
    for (mb_rec_hook_t *h = head; h; h = h->next) {
        if (h == target) {
            if (prev)
                prev->next = h->next;
            else
                __atomic_store_n(&m->rec_hooks, h->next, __ATOMIC_RELEASE);
            __atomic_add_fetch(&m->rec_hook_waiters, 1, __ATOMIC_SEQ_CST);
            while (__atomic_load_n(&target->refs, __ATOMIC_SEQ_CST) > 0)
                pthread_cond_wait(&m->rec_hook_cond, &m->rec_hook_lock);
            __atomic_sub_fetch(&m->rec_hook_waiters, 1, __ATOMIC_SEQ_CST);
            pthread_mutex_unlock(&m->rec_hook_lock);
            /* 已摘链并确认无在途回调后再减计数：cnt 归零时绝无可达 hook 残留 */
            __atomic_sub_fetch(&g_rec_hook_cnt, 1, __ATOMIC_RELEASE);
            free(target);
            return 0;
        }
        prev = h;
    }
    pthread_mutex_unlock(&m->rec_hook_lock);
    return -ENOENT;
}

/* ------------------------------------------------------------------ */
/* 最终模式确认 + OAM 只读视图（REQ-MEDIA-SEC-003⑤/REQ-OBS-010）         */
/* ------------------------------------------------------------------ */


/* 选择转码目标：候选必须来自"目标腿"的 codec 列表（不是源腿），
 * 且该 codec 必须能编码。优先选源腿也支持的 codec（便于对侧 re-INVITE）。
 * out_pt 返回目标腿 SDP 中该 codec 的协商 PT。 */
static codec_id_t find_xcode_dst(codec_id_t src,
                                 const uint8_t *dst_pts,
                                 const codec_id_t *dst_cids, int dst_n,
                                 const codec_id_t *src_cids, int src_n,
                                 uint8_t *out_pt)
{
    if (out_pt) *out_pt = 0xFF;
    /* 第一优先级：目标腿 codec ∩ 源腿 codec */
    for (int i = 0; i < dst_n; ++i) {
        if (dst_cids[i] == CODEC_NONE || dst_cids[i] == src) continue;
        if (!codec_can_encode(dst_cids[i])) continue;
        for (int j = 0; j < src_n; ++j) {
            if (src_cids[j] == dst_cids[i]) {
                if (out_pt) *out_pt = dst_pts[i];
                return dst_cids[i];
            }
        }
    }
    /* 第二优先级：目标腿第一个可编码 codec */
    for (int i = 0; i < dst_n; ++i) {
        if (dst_cids[i] == CODEC_NONE || dst_cids[i] == src) continue;
        if (!codec_can_encode(dst_cids[i])) continue;
        if (out_pt) *out_pt = dst_pts[i];
        return dst_cids[i];
    }
    return CODEC_NONE;
}

/* 安全替换转码会话：旧会话可能仍被媒体线程读取，延迟到 release 释放 */
static int cnode_install_xcode(cnode_t *e, int side, transcode_sess_t *tc,
                               uint8_t src_pt, uint8_t dst_pt)
{
    transcode_sess_t *old;
    if (e == NULL || side < 0 || side > 1) return NSBC_INVAL;
    old = __atomic_load_n(&e->transcode[side], __ATOMIC_ACQUIRE);
    if (old != NULL) {
        if (e->n_xcode_retired >= (int)(sizeof(e->xcode_retired) /
                                        sizeof(e->xcode_retired[0]))) {
            llog(LOG_WARN, "media",
                 "xcode retire list full (call=%p side=%d) — keep old session",
                 e->call, side);
            return NSBC_BUSY;
        }
        e->xcode_retired[e->n_xcode_retired++] = old;
    }
    transcode_set_dst_pt(tc, dst_pt);
    e->xcode_src_pt[side] = src_pt;
    e->xcode_dst_pt[side] = dst_pt;
    e->xcode_sig[side] = ((int)transcode_dst_codec_id(tc) << 16) | (int)dst_pt;
    __atomic_store_n(&e->transcode[side], tc, __ATOMIC_RELEASE);
    return NSBC_OK;
}

static void cnode_drop_xcode(cnode_t *e, int side)
{
    transcode_sess_t *old;
    if (e == NULL || side < 0 || side > 1) return;
    old = __atomic_load_n(&e->transcode[side], __ATOMIC_ACQUIRE);
    if (old == NULL) {
        e->xcode_dst_pt[side] = 0xFF;
        e->xcode_sig[side] = 0;
        return;
    }
    if (e->n_xcode_retired >= (int)(sizeof(e->xcode_retired) /
                                    sizeof(e->xcode_retired[0]))) {
        llog(LOG_WARN, "media", "xcode retire list full — cannot drop call=%p",
             e->call);
        return;
    }
    __atomic_store_n(&e->transcode[side], NULL, __ATOMIC_RELEASE);
    e->xcode_retired[e->n_xcode_retired++] = old;
    e->xcode_src_pt[side] = 0xFF;
    e->xcode_dst_pt[side] = 0xFF;
    e->xcode_sig[side] = 0;
}

/* 视频转码会话退役：只摘指针，真正的 destroy 在 bridge_release_call
 * （媒体线程可能仍持有旧指针，必须等呼叫结束再释放）。 */
static void cnode_retire_vxcode(cnode_t *e, int side, video_xcode_t *old)
{
    if (!e || !old) return;
    if (e->n_vxcode_retired >= (int)(sizeof(e->vxcode_retired) /
                                    sizeof(e->vxcode_retired[0]))) {
        /* 退役槽满：宁可继续用新会话，旧会话泄漏到 release 时统一清理 */
        llog(LOG_WARN, "media", "vxcode retire list full call=%p", e->call);
        return;
    }
    e->vxcode_retired[e->n_vxcode_retired++] = old;
    (void)side;
}

static void cnode_drop_vxcode(cnode_t *e, int side)
{
    if (!e || side < 0 || side > 1) return;
    video_xcode_t *old = __atomic_load_n(&e->vxcode[side], __ATOMIC_ACQUIRE);
    if (old) {
        __atomic_store_n(&e->vxcode[side], NULL, __ATOMIC_RELEASE);
        cnode_retire_vxcode(e, side, old);
    }
    e->vxcode_sig[side] = 0;
    e->vxcode_src_pt[side] = 0xFF;
    e->vxcode_dst_pt[side] = 0xFF;
    e->video_rewrite_active[side] = 0;
}

/* 录制定向转码会话退役：与 vxcode 一样只摘指针，destroy 留到 release，
 * 避免媒体线程仍在使用旧实例。 */
static void cnode_drop_rec_xcode(cnode_t *e, int side)
{
    if (!e || side < 0 || side > 1) return;
    video_xcode_t *old = __atomic_load_n(&e->rec_xcode[side], __ATOMIC_ACQUIRE);
    if (old) {
        __atomic_store_n(&e->rec_xcode[side], NULL, __ATOMIC_RELEASE);
        cnode_retire_vxcode(e, side, old);
    }
    e->rec_xcode_sig[side] = 0;
    e->rec_xcode_pt[side] = 0xFF;
}

/* 观察实例退役：同 rec_xcode，destroy 延后到 release */
static void cnode_drop_tap(cnode_t *e, int side)
{
    if (!e || side < 0 || side > 1) return;
    video_xcode_t *old = __atomic_load_n(&e->tap_xcode[side], __ATOMIC_ACQUIRE);
    if (old) {
        __atomic_store_n(&e->tap_xcode[side], NULL, __ATOMIC_RELEASE);
        cnode_retire_vxcode(e, side, old);
    }
    e->tap_xcode_sig[side] = 0;
    e->tap_xcode_pt[side] = 0xFF;
}




/* 构建单腿 payload map（§2.2）：只收录该腿最终接受的 PT，名字做主键，
 * fmtp/rate/channels 一并保存；SDP 解析失败时按协商 PT+cid 列表兜底。 */
static void build_leg_pmap(cnode_t *e, int side, const char *sdp, size_t len,
                           const uint8_t *allow, const codec_id_t *allow_cids,
                           int allow_n)
{
    const int cap = (int)NSBC_ARRAY_SIZE(e->pmap[0]);
    sdp_t s;
    int n = 0;
    if (e == NULL || side < 0 || side > 1) return;
    e->pmap_n[side] = 0;
    if (sdp == NULL || len == 0 || allow == NULL || allow_n <= 0) return;
    memset(&s, 0, sizeof(s));
    if (sdp_parse(&s, sdp, len) == NSBC_OK) {
        for (int i = 0; i < s.nmedia; ++i) {
            sdp_media_t *m = &s.media[i];
            if (m->type != SDP_M_AUDIO) continue;
            if (!m->codecs_built) sdp_media_build_codecs(&s, m);
            for (int j = 0; j < m->ncodecs && n < cap; ++j) {
                const sdp_codec_t *c = &m->codecs[j];
                char chbuf[8], fbuf[128];
                int rate = 0, ch = 0;
                if (!pt_in_list((uint8_t)c->pt, allow, allow_n)) continue;
                if (c->rate.p && c->rate.len) {
                    for (size_t k = 0; k < c->rate.len &&
                                       c->rate.p[k] >= '0' &&
                                       c->rate.p[k] <= '9'; ++k)
                        rate = rate * 10 + (c->rate.p[k] - '0');
                }
                if (c->channels.p && c->channels.len) {
                    tok_copy(chbuf, sizeof(chbuf), c->channels);
                    ch = atoi(chbuf);
                }
                tok_copy(fbuf, sizeof(fbuf), c->fmtp);
                n = codec_payload_map_add(e->pmap[side], cap, n,
                                          c->pt, c->enc.p, c->enc.len,
                                          rate, ch, fbuf[0] ? fbuf : NULL);
            }
            break;   /* 只看第一个 audio m-line，与 sdp_extract 同口径 */
        }
    }
    /* 兜底：名字未命中/SDP 不可解析时，用协商 PT + codec_id 补齐条目，
     * 保证 relay 判定与旁路载荷识别不依赖 SDP 文本。 */
    for (int i = 0; i < allow_n && n < cap; ++i) {
        leg_payload_t *x;
        const codec_ops_t *ops;
        if (codec_payload_map_find(e->pmap[side], n, allow[i]) != NULL)
            continue;
        if (allow_cids == NULL || allow_cids[i] == CODEC_NONE) continue;
        ops = codec_registry_find(allow_cids[i]);
        x = &e->pmap[side][n++];
        memset(x, 0, sizeof(*x));
        x->pt = allow[i];
        x->cid = allow_cids[i];
        x->rtp_rate = ops ? codec_rtp_clock_rate(ops) : 8000;
        x->pcm_rate = ops ? codec_pcm_sample_rate(ops) : x->rtp_rate;
        x->channels = (ops && ops->channels > 0) ? ops->channels : 1;
        x->ptime_hint = (ops && ops->ptime_ms > 0) ? ops->ptime_ms : 20;
        x->is_event = (ops && (ops->caps & CODEC_CAP_EVENT)) ? 1 : 0;
        if (x->cid == CODEC_TELEPHONE_EVENT || x->cid == CODEC_CN)
            x->is_event = 1;
    }
    e->pmap_n[side] = n;
    llog(LOG_INFO, "media", "payload map side=%d n=%d", side, n);
}

/* ──────────── 视频录制规划（late-start 补建 vid_reasm / rec_xcode 的独立入口） ────────────
 *
 * 和 bridge_confirm 内部录像规划块同逻辑。录像时按源 codec 分流：
 *   1) H.264 腿    → vid_reasm 零转码路径
 *                    （Annex-B RTP 重组 → bridge_reasm_au_cb → rec_feed_video）
 *   2) 非 H.264 腿 → rec_xcode 定向重编码（src→H264 → bridge_rec_au_cb → rec_feed_video）
 *
 * 没有录像 sess 时所有腿都不建（省 CPU）。late-start 场景（recording.c app_record 触发）
 * 录像 sess 此刻应已非空。幂等：cid+pt 签名查重，late-start 再调时跳过已建好的实例。
 *
 * ★ 锁纪律（防自死锁，2026-12-01 事故教训）：
 *   - _locked 版：调用方已持有 shard 锁（bridge_confirm 内部），
 *     直接复用传入的 e，绝不 entry_get（entry_get 会再锁同一 shard → 死锁）
 *   - 对外版：无锁上下文（signaling resolve_cb / recording app_record），
 *     自持 shard 锁用 entry_find 拿 e 后调 _locked（全程持锁，禁止再 entry_get） */
static int bridge_plan_video_recording_locked(bridge_mgr_t *m, cnode_t *e,
                                              void *call_key)
{
    if (!m || !e || !call_key) return NSBC_INVAL;

    /* 拿 offer / B-SDP（bridge_confirm 执行过，SDP 原文已 stash 到 entry）*/
    const char *offer   = e->a_offer_sdp;
    size_t      offer_l = e->a_offer_len;
    const char *b_sdp   = e->b_answer_sdp;
    size_t      b_sdp_l = e->b_answer_len;
    if (!b_sdp && e->b_offer_sdp) {   /* B 发起 re-INVITE 场景 */
        b_sdp = e->b_offer_sdp;
        b_sdp_l = e->b_offer_len;
    }

    uint8_t offer_vpts[8], ans_vpts[8];
    int offer_vn = (offer && offer_l) ?
        sdp_extract_video_codecs(offer, offer_l, offer_vpts, 8) : 0;
    int ans_vn = (b_sdp && b_sdp_l) ?
        sdp_extract_video_codecs(b_sdp, b_sdp_l, ans_vpts, 8) : 0;

    /* 协商 codec（优先用 answer_hook 算好的 neg_v_*，fallback sdp_video_select）*/
    codec_id_t r_cid[2] = { CODEC_NONE, CODEC_NONE };
    uint8_t    r_pt[2]  = { 0xFF, 0xFF };
    if (e->neg_v_valid) {
        r_cid[0] = e->neg_v_a_cid; r_pt[0] = e->neg_v_a_pt;
        r_cid[1] = e->neg_v_b_cid; r_pt[1] = e->neg_v_b_pt;
    } else {
        if (offer && offer_l) {
            sdp_vsel_t va;
            if (sdp_video_select(offer, offer_l, &va) && va.port > 0) {
                r_cid[0] = va.cid; r_pt[0] = (uint8_t)va.pt;
            }
        }
        if (b_sdp && b_sdp_l) {
            sdp_vsel_t vb;
            if (sdp_video_select(b_sdp, b_sdp_l, &vb) && vb.port > 0) {
                r_cid[1] = vb.cid; r_pt[1] = (uint8_t)vb.pt;
            }
        }
    }

    b2b_call_t *bc = (b2b_call_t *)call_key;
    for (int side = 0; side < 2; ++side) {
        int have_video = (offer_vn > 0 && ans_vn > 0);
        codec_id_t cid = have_video ? r_cid[side] : CODEC_NONE;

        /* ① 该腿无视频 → 清理所有视频节点 */
        if (cid == CODEC_NONE) {
            if (e->rec_xcode[side] != NULL)  cnode_drop_rec_xcode(e, side);
            if (e->tap_xcode[side] != NULL)  cnode_drop_tap(e, side);
            if (e->vid_reasm[side] != NULL)
                cnode_drop_vid_reasm(e, side); /* retire 延迟释放，防媒体线程并发 feed UAF */
            continue;
        }

        /* ② 观察实例（tap）—— 所有视频腿始终建（抓图用）。
         *    tap_xcode 只做 RTP depack（不解码不编码），把源编码完整 AU 喂给
         *    bridge_tap_au_cb → media_bug_dispatch_video_au → snapshot_job worker
         *    线程做 FFmpeg H.264/Vp8 decode → MJPEG encode → 落盘。
         *    与 vid_reasm / rec_xcode 并存（各自 sink 独立）。
         *    ★ 注释见 video_xcode_create_tap: "供录像(H.264腿)与抓图(全部编码)使用" */
        {
            int tsig = ((int)cid << 24) ^ ((int)r_pt[side] << 8);
            if (e->tap_xcode[side] == NULL ||
                e->tap_xcode_sig[side] != tsig ||
                e->tap_xcode_pt[side]  != r_pt[side]) {
                if (e->tap_xcode[side] != NULL) cnode_drop_tap(e, side);
                video_xcode_t *tv = video_xcode_create_tap(cid, r_pt[side]);
                if (tv) {
                    e->tap_ud[side].node = e;
                    e->tap_ud[side].side = side;
                    e->tap_ud[side].cid  = cid;
                    video_xcode_set_au_sink(tv, bridge_tap_au_cb,
                                            &e->tap_ud[side]);
                    e->tap_xcode_sig[side] = tsig;
                    e->tap_xcode_pt[side]  = r_pt[side];
                    __atomic_store_n(&e->tap_xcode[side], tv, __ATOMIC_RELEASE);
                    llog(LOG_INFO, "media",
                         "VIDEO_TAP call=%p side=%d codec=%d(pt=%u) CREATED (snapshot)",
                         call_key, side, (int)cid, (unsigned)r_pt[side]);
                } else {
                    llog(LOG_WARN, "media",
                         "VIDEO_TAP call=%p side=%d CREATE FAIL codec=%d(pt=%u)",
                         call_key, side, (int)cid, (unsigned)r_pt[side]);
                }
            }
        }

        /* ③ 检查该腿是否有录音 sess —— 无 sess 不建任何录视频节点（省 CPU）*/
        rec_sess_t *rs = bc ? (rec_sess_t *)__atomic_load_n(&bc->rec[side],
                                                            __ATOMIC_ACQUIRE) : NULL;
        if (rs == NULL) {
            /* 清理之前残留的 vid_reasm / rec_xcode（re-INVITE 后 codec 变化）*/
            if (e->rec_xcode[side] != NULL) {
                cnode_drop_rec_xcode(e, side);
                llog(LOG_INFO, "media",
                     "VIDEO_REC_XCODE call=%p side=%d DESTROYED (no rec sess)",
                     call_key, side);
            }
            if (e->vid_reasm[side] != NULL) {
                cnode_drop_vid_reasm(e, side); /* retire 延迟释放 */
                llog(LOG_INFO, "media",
                     "VIDEO_REASM call=%p side=%d DESTROYED (no rec sess)",
                     call_key, side);
            }
            continue;
        }

        /* ── 按 codec 分流 ── */
        if (cid == CODEC_H264) {
            /* ④-H：H.264 腿 → vid_reasm 零转码路径
             *    RTP 喂入 vid_reasm → Annex-B 重组 → bridge_reasm_au_cb → rec_feed_video
             *    比 rec_xcode（libx264 decode + encode）省 CPU，质量无损。 */
            if (e->rec_xcode[side] != NULL) {
                /* H264 腿不该有 rec_xcode —— 清理掉（可能之前强制建了）*/
                cnode_drop_rec_xcode(e, side);
                llog(LOG_INFO, "media",
                     "VIDEO_REC_XCODE call=%p side=%d DROPPED (H264 uses vid_reasm)",
                     call_key, side);
            }
            if (e->vid_reasm[side] != NULL) {
                llog(LOG_DEBUG, "media",
                     "VIDEO_REASM call=%p side=%d SKIP (already built H264 pt=%u)",
                     call_key, side, (unsigned)r_pt[side]);
                continue;
            }
            vid_reasm_t *vr = NULL;
            int rc = vid_reasm_create(&vr, bridge_reasm_au_cb, &e->rec_ud[side]);
            if (rc != NSBC_OK || vr == NULL) {
                llog(LOG_WARN, "media",
                     "VIDEO_REASM call=%p side=%d CREATE FAIL H264(pt=%u)"
                     " — video 轨将缺失（检查内存）",
                     call_key, side, (unsigned)r_pt[side]);
                continue;
            }
            e->rec_ud[side].node = e;
            e->rec_ud[side].side = side;
            __atomic_store_n(&e->vid_reasm[side], vr, __ATOMIC_RELEASE);
            llog(LOG_INFO, "media",
                 "VIDEO_REASM call=%p side=%d H264(pt=%u) CREATED (零转码录制)",
                 call_key, side, (unsigned)r_pt[side]);
            continue;
        }

        /* ④-V：非 H.264 腿 → rec_xcode 定向重编码（src→H264 落盘）*/

        /* 清理之前残留的 vid_reasm（非 H264 腿不该有）*/
        if (e->vid_reasm[side] != NULL) {
            cnode_drop_vid_reasm(e, side); /* retire 延迟释放 */
            llog(LOG_INFO, "media",
                 "VIDEO_REASM call=%p side=%d DESTROYED (non-H264 uses rec_xcode)",
                 call_key, side);
        }

        /* 复用通话转码 —— 该腿已有 vxcode 且目标是 H264 时，
         * 把录制 sink 挂到现有 vxcode 上，省掉一条独立解码+编码链 */
        codec_id_t dst_cid = r_cid[1 - side];
        if (e->vxcode[side] != NULL && dst_cid == CODEC_H264) {
            if (e->rec_xcode[side] != NULL) cnode_drop_rec_xcode(e, side);
            e->rec_ud[side].node = e;
            e->rec_ud[side].side = side;
            video_xcode_set_au_sink(e->vxcode[side], bridge_rec_au_cb,
                                    &e->rec_ud[side]);
            llog(LOG_INFO, "media",
                 "VIDEO_REC_XCODE call=%p side=%d REUSED vxcode (dst=H264)",
                 call_key, side);
            continue;
        }

        /* 强制建 rec_xcode —— VP8/VP9/H.265 腿 src→H264 重编码 */
        int sig = ((int)cid << 24) ^ ((int)r_pt[side] << 8);
        if (e->rec_xcode[side] != NULL &&
            e->rec_xcode_sig[side] == sig &&
            e->rec_xcode_pt[side]  == r_pt[side]) {
            /* 同组合已建好 —— 幂等跳过 */
            if (e->rec_xcode[side] != NULL) {
                llog(LOG_DEBUG, "media",
                     "VIDEO_REC_XCODE call=%p side=%d SKIP (already built %d->H264 pt=%u)",
                     call_key, side, (int)cid, (unsigned)r_pt[side]);
            }
            continue;
        }

        uint32_t ssrc = 0x4E534300u ^
                        (uint32_t)((uintptr_t)e & 0xFFFFu) ^
                        ((uint32_t)side << 1);
        video_xcode_t *nv =
            video_xcode_create(cid, CODEC_H264, r_pt[side], 255, ssrc);
        if (nv == NULL) {
            llog(LOG_WARN, "media",
                 "VIDEO_REC_XCODE call=%p side=%d CREATE FAIL %d->H264(pt=%u)"
                 " — video轨将缺失（检查 mod_av 编码器 availability）",
                 call_key, side, (int)cid, (unsigned)r_pt[side]);
            if (e->rec_xcode[side] != NULL) cnode_drop_rec_xcode(e, side);
            continue;
        }
        e->rec_ud[side].node = e;
        e->rec_ud[side].side = side;
        video_xcode_set_au_sink(nv, bridge_rec_au_cb, &e->rec_ud[side]);
        if (e->rec_xcode[side] != NULL) cnode_drop_rec_xcode(e, side);
        e->rec_xcode_sig[side] = sig;
        e->rec_xcode_pt[side]  = r_pt[side];
        __atomic_store_n(&e->rec_xcode[side], nv, __ATOMIC_RELEASE);
        llog(LOG_INFO, "media",
             "VIDEO_REC_XCODE call=%p side=%d %d(pt=%u) -> H264 CREATED (录制重编码)",
             call_key, side, (int)cid, (unsigned)r_pt[side]);
    }

    return NSBC_OK;
}

/* 对外版（无锁上下文用）：自持 shard 锁查已存在的 e 并调 _locked（不新建孤儿 entry）。
 * 呼叫尚未建 entry 时返回 NSBC_NOENT（调用方仅记 WARN，bridge_confirm 会再次规划）；
 * 锁全程覆盖 _locked 期间，release 无法并发 free(e)。 */
int bridge_plan_video_recording(bridge_mgr_t *m, void *call_key)
{
    if (!m || !call_key) return NSBC_INVAL;
    int rc;
    br_shard_t *s = &m->sh[ptr_shard(call_key)];
    pthread_mutex_lock(&s->lock);
    cnode_t *e = entry_find(m, call_key);
    rc = e ? bridge_plan_video_recording_locked(m, e, call_key) : NSBC_NOENT;
    pthread_mutex_unlock(&s->lock);
    return rc;
}

int bridge_confirm(bridge_mgr_t *m, void *call, const char *offer,
                   size_t offer_len, const char *answer, size_t answer_len)
{
    if (!m || !call || !offer || !offer_len || !answer || !answer_len)
        return NSBC_INVAL;

    /*  完整 SDP dump：offer=A 腿原始 INVITE SDP；answer 是调用方传入的
     *  SDP（入呼场景为 answer hook 回给 A 的改写 answer，B 原始 200 OK
     *  另由 b_answer_sdp stash，见下方解析）
     * 分段打（每 256B 一行），避免单行过长被日志截断 */
    llog(LOG_INFO, "media",
         "BRIDGE_CONFIRM call=%p offer_len=%zu answer_len=%zu",
         call, offer_len, answer_len);
    llog(LOG_INFO, "media", "OFFER_DUMP_BEGIN total=%zu", offer_len);
    for (size_t off = 0; off < offer_len; off += 256) {
        size_t chunk = offer_len - off;
        if (chunk > 256) chunk = 256;
        llog(LOG_INFO, "media", "OFFER[%zu..%zu]: %.*s",
             off, off + chunk, (int)chunk, offer + off);
    }
    llog(LOG_INFO, "media", "OFFER_DUMP_END");
    llog(LOG_INFO, "media", "ANSWER_DUMP_BEGIN total=%zu", answer_len);
    for (size_t off = 0; off < answer_len; off += 256) {
        size_t chunk = answer_len - off;
        if (chunk > 256) chunk = 256;
        llog(LOG_INFO, "media", "ANSWER[%zu..%zu]: %.*s",
             off, off + chunk, (int)chunk, answer + off);
    }
    llog(LOG_INFO, "media", "ANSWER_DUMP_END");

    /* bridge_decide 全路径返回 NSBC_OK（与 offer/answer hook 同口径，
     * 不检查返回值）；初值兜底，决策结果必被其写入。 */
    mb_mode_t final_mode = MB_BYPASS;

    /*  A 腿（side 0）codec 列表：offer 就是 A 的原始 INVITE SDP。
     *  完整逐腿 PT/cid 列表（payload map 输入）——逐腿终结会把 offer_n/answer_n
     *  收窄到 1 条最终 codec，但 map 需要保留全部协商 PT（含 telephone-event/
     *  CN 旁路载荷），否则事件包无法识别与转发。 */
    uint8_t offer_pts[8];
    codec_id_t offer_cids[8];
    int offer_n = sdp_extract_audio_codecs(offer, offer_len, offer_pts, offer_cids, 8);
    uint8_t offer_all_pts[8];
    codec_id_t offer_all_cids[8];
    int offer_all_n = offer_n;
    if (offer_all_n > 0) {
        memcpy(offer_all_pts, offer_pts, (size_t)offer_all_n);
        memcpy(offer_all_cids, offer_cids,
               sizeof(codec_id_t) * (size_t)offer_all_n);
    }

    /*  REQ-MEDIA-VIDEO-003：video PT 提取 —— 独立于 audio codec，
     * 因为 pt_allowed[8] 槽给 audio 用刚好够。video PT 单独存 video_pt_allowed。 */
    uint8_t offer_video_pts[8];
    int offer_video_n = sdp_extract_video_codecs(offer, offer_len, offer_video_pts, 8);

    br_shard_t *s = &m->sh[ptr_shard(call)];
    pthread_mutex_lock(&s->lock);
    cnode_t *e = entry_find(m, call);
    if (!e) {
        pthread_mutex_unlock(&s->lock);
        return NSBC_NOENT;
    }

    /*  ★ B 腿（side 1）的 codec/PT 必须基于 B 的原始 200 OK：
     *  answer 参数是 answer hook 回给 A 的改写 SDP（A 侧 PT 编号），
     *  拿它建 pmap[1]/answer_pts 会让"A→B 的入包"误判对端接受同 codec，
     *  运行时跳过转码直接 relay（浏览器收到 G.729 无声）。
     *  bridge_answer_hook 已把 B 原始 200 OK stash 到 b_answer_sdp 并置
     *  fresh；没有 fresh（B 发起 re-INVITE 方向反转）时回退 answer 参数。 */
    const char *b_sdp = answer;
    size_t b_sdp_len = answer_len;
    if (e->b_answer_fresh && e->b_answer_sdp && e->b_answer_len) {
        b_sdp = e->b_answer_sdp;
        b_sdp_len = e->b_answer_len;
    }
    e->b_answer_fresh = 0;
    llog(LOG_INFO, "media",
         "BRIDGE_B_SDP call=%p source=%s len=%zu",
         call, (b_sdp == answer) ? "param" : "raw200", b_sdp_len);

    bridge_decide(m, offer, offer_len, b_sdp, b_sdp_len, &final_mode);

    /*  通用 codec 列表提取（PT + codec_id）
     * 无论 bridge_decide 返回什么，都解析拿到两侧 audio codec 列表，
     * 为运行时通用转码做准备（G.711 互转 + G.729 互转 + 跨 codec）。 */
    uint8_t answer_pts[8];
    codec_id_t answer_cids[8];
    int answer_n = sdp_extract_audio_codecs(b_sdp, b_sdp_len, answer_pts, answer_cids, 8);
    uint8_t answer_all_pts[8];
    codec_id_t answer_all_cids[8];
    int answer_all_n = answer_n;
    if (answer_all_n > 0) {
        memcpy(answer_all_pts, answer_pts, (size_t)answer_all_n);
        memcpy(answer_all_cids, answer_cids,
               sizeof(codec_id_t) * (size_t)answer_all_n);
    }
    uint8_t answer_video_pts[8];
    int answer_video_n = sdp_extract_video_codecs(b_sdp, b_sdp_len, answer_video_pts, 8);

    if (e->relay) {
        /*  第 1 项：逐腿 SDP 终结后两侧音频 codec 已在 answer_hook 定型，
         *  直接用这对 (A,B) 做转码计划，保证与回给 A 的 answer 完全一致。
         *  offer_n==0（如 originate 无 A 腿 offer）不采用，保持原行为。 */
        if (e->neg_valid && offer_n > 0 && answer_n > 0 &&
            e->neg_a_pt != 0xFF && e->neg_b_pt != 0xFF) {
            offer_pts[0] = e->neg_a_pt;
            offer_cids[0] = e->neg_a_cid;
            offer_n = 1;
            answer_pts[0] = e->neg_b_pt;
            answer_cids[0] = e->neg_b_cid;
            answer_n = 1;
            llog(LOG_INFO, "media",
                 "BRIDGE_TERMINATED call=%p A_pt=%u A_cid=%d B_pt=%u B_cid=%d",
                 call, (unsigned)offer_pts[0], (int)offer_cids[0],
                 (unsigned)answer_pts[0], (int)answer_cids[0]);
        }
        /* 媒体面已锚定：不降级 bypass
         *
         *  pt_allowed[side] 语义：转发到 side 这一侧时，对端接受的 PT 列表
         *   （relay_recv_one 检查 pt_allowed[other] —— 收到的包要发给 other，
         *    必须符合 other 这一侧的对端接受的 PT）：
         *     pt_allowed[0] = offer_pts   (A 腿=side 0，accepts offer's audio PTs)
         *     pt_allowed[1] = answer_pts  (B 腿=side 1，accepts answer's audio PTs)
         *   当 side=0 (A→NSBC) 收到包要转发到 other=1 (B)：检查 pt_allowed[1]=answer_pts
         *   当 side=1 (B→NSBC) 收到包要转发到 other=0 (A)：检查 pt_allowed[0]=offer_pts
         */
        e->pt_allowed_count[0] = offer_n;
        memcpy(e->pt_allowed[0], offer_pts, (size_t)offer_n);
        e->pt_allowed_count[1] = answer_n;
        memcpy(e->pt_allowed[1], answer_pts, (size_t)answer_n);

        /* 逐腿音频 codec 快照（运行时入包校验 + 出包 PT 反查）*/
        e->audio_n[0] = offer_n;
        memcpy(e->audio_pt[0], offer_pts, (size_t)offer_n);
        memcpy(e->audio_cid[0], offer_cids, sizeof(codec_id_t) * (size_t)offer_n);
        e->audio_n[1] = answer_n;
        memcpy(e->audio_pt[1], answer_pts, (size_t)answer_n);
        memcpy(e->audio_cid[1], answer_cids, sizeof(codec_id_t) * (size_t)answer_n);

        /*  逐腿终结后每腿只协商一个音频 codec（+ telephone-event）：
         *  pmap 收窄到该 PT，否则 peer_accepts_payload 会拿"offer/answer
         *  里列过但未选中"的 codec 误判可零转码中继（例如 A 的 offer 里
         *  也列了 PCMA，但最终协商是 G.729）。 */
        const uint8_t *map_pts0 = offer_all_pts;
        const codec_id_t *map_cids0 = offer_all_cids;
        int map_n0 = offer_all_n;
        const uint8_t *map_pts1 = answer_all_pts;
        const codec_id_t *map_cids1 = answer_all_cids;
        int map_n1 = answer_all_n;
        uint8_t narrow0[2], narrow1[2];
        codec_id_t narrow_c0[2], narrow_c1[2];
        if (e->neg_valid && e->neg_a_pt != 0xFF && e->neg_b_pt != 0xFF) {
            int n0 = 0, n1 = 0;
            narrow0[n0] = e->neg_a_pt;
            narrow_c0[n0] = e->neg_a_cid;
            ++n0;
            if (e->neg_a_te) {
                narrow0[n0] = e->neg_a_te;
                narrow_c0[n0] = CODEC_TELEPHONE_EVENT;
                ++n0;
            }
            narrow1[n1] = e->neg_b_pt;
            narrow_c1[n1] = e->neg_b_cid;
            ++n1;
            if (e->neg_b_te) {
                narrow1[n1] = e->neg_b_te;
                narrow_c1[n1] = CODEC_TELEPHONE_EVENT;
                ++n1;
            }
            map_pts0 = narrow0;
            map_cids0 = narrow_c0;
            map_n0 = n0;
            map_pts1 = narrow1;
            map_cids1 = narrow_c1;
            map_n1 = n1;
        }

        /* 每腿 payload map（§2.2）：名字做主键、PT 做索引，保存 rate/fmtp。
         * 运行时 relay/transcode 判定与旁路载荷转发都查这张表。 */
        build_leg_pmap(e, 0, offer, offer_len,
                       map_pts0, map_cids0, map_n0);
        build_leg_pmap(e, 1, b_sdp, b_sdp_len,
                       map_pts1, map_cids1, map_n1);



        /*  保存 B 的 answer：leg 1 的 fmtp（如 H.264 sprop-parameter-sets）
         *  仅存在于该 SDP 中。b_sdp 已经是 answer hook stash 的原始 200 OK
         *  时无需重复拷贝；否则（如 B 发起 re-INVITE 方向反转）覆盖。 */
        if (b_sdp != e->b_answer_sdp) {
            char *cp = NULL;
            if (b_sdp && b_sdp_len) {
                cp = (char *)malloc(b_sdp_len + 1);
                if (cp) {
                    memcpy(cp, b_sdp, b_sdp_len);
                    cp[b_sdp_len] = '\0';
                }
            }
            free(e->b_answer_sdp);
            e->b_answer_sdp = cp;
            e->b_answer_len = cp ? b_sdp_len : 0;
        }

        e->video_pt_allowed_count[0] = offer_video_n;
        memcpy(e->video_pt_allowed[0], offer_video_pts, (size_t)offer_video_n);
        e->video_pt_allowed_count[1] = answer_video_n;
        memcpy(e->video_pt_allowed[1], answer_video_pts, (size_t)answer_video_n);
        /* 抓图/录制用完整集合（见 cnode_t.vid_feed_pt 注释），下面逐腿终结
         * 只会收窄 video_pt_allowed，不影响这里。 */
        e->vid_feed_pt_n[0] = offer_video_n;
        memcpy(e->vid_feed_pt[0], offer_video_pts, (size_t)offer_video_n);
        e->vid_feed_pt_n[1] = answer_video_n;
        memcpy(e->vid_feed_pt[1], answer_video_pts, (size_t)answer_video_n);

        /*  视频转码规划（VP9↔H264）：
         *    - 优先采用 answer hook 的逐腿选择（neg_v_*），否则从原始
         *      offer/answer 各挑第一个 H264/VP9；
         *    - 两侧 codec 不同 → video_xcode 转码；
         *    - 两侧相同但 PT 不同 → 仅改 RTP 头 PT；
         *    - 任一侧不可用 → 两个会话都退役，保持原透传。 */
        {
            uint8_t v_apt = 0xFF, v_bpt = 0xFF;
            codec_id_t v_acid = CODEC_NONE, v_bcid = CODEC_NONE;
            /*  双 WebRTC 才保持原透传：浏览器之间按 ICE/DTLS-SRTP 语义
             *  直接协商同一 codec，SBC 不介入转码；混合腿（SIP↔WebRTC）
             *  必须转码——SRTP 已由 relay 终结，转码输出经
             *  relay_video_emit 重新加密后发往 WebRTC 侧。 */
            if (e->a_ws && e->b_ws) {
                for (int side = 0; side < 2; ++side)
                    cnode_drop_vxcode(e, side);
                goto video_plan_done;
            }
            if (e->neg_v_valid) {
                v_apt  = e->neg_v_a_pt;
                v_acid = e->neg_v_a_cid;
                v_bpt  = e->neg_v_b_pt;
                v_bcid = e->neg_v_b_cid;
            } else {
                sdp_vsel_t va, vb;
                if (sdp_video_select(offer, offer_len, &va) && va.port > 0 &&
                    sdp_video_select(b_sdp, b_sdp_len, &vb) && vb.port > 0) {
                    v_apt  = (uint8_t)va.pt;
                    v_acid = va.cid;
                    v_bpt  = (uint8_t)vb.pt;
                    v_bcid = vb.cid;
                }
            }

            if (v_apt != 0xFF && v_bpt != 0xFF &&
                v_acid != CODEC_NONE && v_bcid != CODEC_NONE) {
                /* 逐腿终结后每侧只接收自己 codec 的 PT */
                e->video_pt_allowed_count[0] = 1;
                e->video_pt_allowed[0][0] = v_apt;
                e->video_pt_allowed_count[1] = 1;
                e->video_pt_allowed[1][0] = v_bpt;

                for (int side = 0; side < 2; ++side) {
                    uint8_t    spt  = (side == 0) ? v_apt : v_bpt;
                    uint8_t    dpt  = (side == 0) ? v_bpt : v_apt;
                    codec_id_t scid = (side == 0) ? v_acid : v_bcid;
                    codec_id_t dcid = (side == 0) ? v_bcid : v_acid;

                    if (scid == dcid) {
                        cnode_drop_vxcode(e, side);
                        if (spt != dpt) {
                            e->video_rewrite_src_pt[side] = spt;
                            e->video_rewrite_dst_pt[side] = dpt;
                            e->video_rewrite_active[side] = 1;
                        } else {
                            /* 同 codec 同 PT：清掉上一轮 re-INVITE 的 PT 改写 */
                            e->video_rewrite_active[side] = 0;
                        }
                        continue;
                    }

                    int sig = ((int)scid << 24) ^ ((int)dcid << 16) ^
                              ((int)spt << 8) ^ (int)dpt;
                    video_xcode_t *cur =
                        __atomic_load_n(&e->vxcode[side], __ATOMIC_ACQUIRE);
                    if (cur && e->vxcode_sig[side] == sig &&
                        e->vxcode_src_pt[side] == spt &&
                        e->vxcode_dst_pt[side] == dpt) {
                        continue;   /* 已按同一组合建好 */
                    }

                    uint32_t ssrc = 0x4E534200u ^
                                    (uint32_t)((uintptr_t)e & 0xFFFFu) ^
                                    ((uint32_t)side << 1);
                    video_xcode_t *nv =
                        video_xcode_create(scid, dcid, spt, dpt, ssrc);
                    if (nv == NULL) {
                        llog(LOG_WARN, "media",
                             "VIDEO_XCODE call=%p side=%d CREATE FAIL %d->%d — 保持透传",
                             call, side, (int)scid, (int)dcid);
                        continue;
                    }
                    if (cur) cnode_retire_vxcode(e, side, cur);
                    e->vxcode_sig[side]    = sig;
                    e->vxcode_src_pt[side] = spt;
                    e->vxcode_dst_pt[side] = dpt;
                    e->video_rewrite_active[side] = 0;
                    __atomic_store_n(&e->vxcode[side], nv, __ATOMIC_RELEASE);
                    llog(LOG_INFO, "media",
                         "VIDEO_XCODE call=%p side=%d %d(pt=%u) -> %d(pt=%u)",
                         call, side, (int)scid, (unsigned)spt,
                         (int)dcid, (unsigned)dpt);
                }
            } else {
                for (int side = 0; side < 2; ++side)
                    cnode_drop_vxcode(e, side);
            }
            /* 抓图排障：把逐腿视频计划与入包 PT 白名单一起打出来。
             * 只出一张图（另一条腿没建 job）时，看这里就能判断是
             * 白名单为空（has_video=0）还是 codec/PT 认错。 */
            if (v_apt != 0xFF || v_bpt != 0xFF) {
                llog(LOG_INFO, "media",
                     "VIDEO_PLAN call=%p A=%d(pt=%u) B=%d(pt=%u) "
                     "allowed A=%d(first=%u) B=%d(first=%u) feed A=%d B=%d",
                     call, (int)v_acid, (unsigned)v_apt,
                     (int)v_bcid, (unsigned)v_bpt,
                     e->video_pt_allowed_count[0],
                     (unsigned)(e->video_pt_allowed_count[0] > 0
                                ? e->video_pt_allowed[0][0] : 0xFF),
                     e->video_pt_allowed_count[1],
                     (unsigned)(e->video_pt_allowed_count[1] > 0
                                ? e->video_pt_allowed[1][0] : 0xFF),
                     e->vid_feed_pt_n[0], e->vid_feed_pt_n[1]);
            }
video_plan_done: ;
        }
        if (offer_video_n > 0 || answer_video_n > 0) {
            llog(LOG_INFO, "media",
                 "BRIDGE_VIDEO_PTS call=%p offer_video_n=%d answer_video_n=%d",
                 call, offer_video_n, answer_video_n);
        }

        /* 视频录制规划：所有视频腿统一走 rec_xcode 重编码
         * (H.264→H.264 也走)，替代旧的 reasm 零转码路径。
         * late-start 录像在 recording.c 里也会调同一个函数补建 rec_xcode。
         * 幂等：sig 签名查重，bridge_confirm 早期已跑过一次，late-start 再调跳过。
         * ★ 此刻 shard 锁正被持有（L8013 lock → 函数尾才 unlock）——
         *   必须调 _locked 版直接传 e，绝不能调对外版（entry_get 会再锁同一
         *   shard → 非递归 mutex 自死锁 → TU 线程冻结 → 呼叫不通+注册无响应） */
        {
            int rc = bridge_plan_video_recording_locked(m, e, call);
            if (rc != NSBC_OK) {
                llog(LOG_WARN, "media",
                     "BRIDGE_VIDEO_REC_PLAN call=%p rc=%d — video recording nodes may be incomplete",
                     call, rc);
            }
        }

        /*  DTMF RFC4733：扫描 offer/answer SDP 提取 telephone-event PT
         * 顶层 static find_dtmf_pt（函数外定义）负责实际解析 */
        uint8_t dpt0 = find_dtmf_pt(offer, offer_len);
        uint8_t dpt1 = find_dtmf_pt(b_sdp, b_sdp_len);
        /*  第 1 项：answer 已改写成 A 的 PT 域 —— 不能再用它推断 B 侧的
         *  telephone-event PT，必须用终结时从 B 原始 answer 里取的值。 */
        if (e->neg_valid) {
            if (e->neg_a_te) dpt0 = e->neg_a_te;
            if (e->neg_b_te) dpt1 = e->neg_b_te;
        }
        __atomic_store_n(&e->dtmf_pt[0], dpt0, __ATOMIC_RELEASE);
        __atomic_store_n(&e->dtmf_pt[1], dpt1, __ATOMIC_RELEASE);
        /* ★ P1-15 FIX: re-INVITE/refresh 重建 dtmf_rx 前先 destroy 旧实例。
         * 原实现直接 e->dtmf_rx[side] = rx 覆盖 → 旧 dtmf_rx 对象泄漏。
         * 900s session timer refresh 每通小时级泄漏 8 个对象 →
         * dtmf_rx_create 最终失败 → DTMF 静默失效。
         * 修复：两方向统一 摘旧 + create 新（PT 变 0 时只摘旧）；
         * #5 旧实例改挂 retire 链延迟到 release 销毁，防媒体线程并发 on_rfc4733 UAF。 */
        {
            if (dpt0 || dpt1)
                llog(LOG_INFO, "media",
                     "DTMF call=%p dtmf_pt[0]=%u dtmf_pt[1]=%u",
                     call, (unsigned)dpt0, (unsigned)dpt1);
            for (int si = 0; si < 2; ++si) {
                uint8_t spt = (si == 0) ? dpt0 : dpt1;
                cnode_drop_dtmf_rx(e, si); /* 原子置 NULL 并 retire 旧实例 */
                if (spt) {
                    dtmf_rx_t *rx = NULL;
                    if (dtmf_rx_create((int)spt, &rx) == NSBC_OK && rx)
                        __atomic_store_n(&e->dtmf_rx[si], rx, __ATOMIC_RELEASE);
                }
            }
        }

        /*  re-INVITE media_update：方向门控刷新
         * bridge_confirm 每次被调用（初始 + re-INVITE re-entry）都会跑这段，
         * 保证新 SDP 的 hold/unhold/codec renegotiation 立即生效。
         * side 0 = offer 侧（朝 A leg），side 1 = answer 侧（朝 B leg）。 */
        {
            sdp_dir_t nd[2] = { SDP_DIR_SENDRECV, SDP_DIR_SENDRECV };
            sdp_t sd;
            if (offer_len > 0) {
                memset(&sd, 0, sizeof(sd));
                if (sdp_parse(&sd, offer, offer_len) == NSBC_OK && sd.nmedia > 0) {
                    nd[0] = sdp_media_effective_dir(&sd, &sd.media[0]);
                    if (sdp_media_is_legacy_hold(&sd, &sd.media[0]))
                        nd[0] = SDP_DIR_INACTIVE;
                }
            }
            if (b_sdp_len > 0) {
                memset(&sd, 0, sizeof(sd));
                if (sdp_parse(&sd, b_sdp, b_sdp_len) == NSBC_OK && sd.nmedia > 0) {
                    nd[1] = sdp_media_effective_dir(&sd, &sd.media[0]);
                    if (sdp_media_is_legacy_hold(&sd, &sd.media[0]))
                        nd[1] = SDP_DIR_INACTIVE;
                }
            }
            if (nd[0] != e->dir[0] || nd[1] != e->dir[1]) {
                llog(LOG_INFO, "media",
                     "BRIDGE_DIR call=%p dir[0]: %d→%d dir[1]: %d→%d",
                     call, e->dir[0], nd[0], e->dir[1], nd[1]);
                e->dir[0] = nd[0];
                e->dir[1] = nd[1];
            }
        }

        if (final_mode == MB_TRANSCODE && e->mode != MB_TRANSCODE) {
            e->mode = MB_TRANSCODE;
            llog(LOG_INFO, "media",
                 "call %p codec mismatch SDP-level, entering TRANSCODE mode",
                 call);
        }

        /*  通用 codec 交集检查（REQ-TRANS-004 P1 泛化）
         * 对 offer 里每个 PT，检查 answer 有没有接受；没接受 → 用 find_transcode_dst
         * 找一个已注册的目标 codec → transcode_open(src→dst)。
         *
         * 覆盖场景：
         *   G.711 互转（offer=0+8, answer=8 only → 0→8）
         *   G.729 互转（offer=G729 PT=96, answer=G729 PT=18 → 96→18）
         *   跨 codec （offer=0, answer=18 → 0→18 走 G711 PCMA→PCM→G729） */

        /* --- 音频转码规划：每次 bridge_confirm 重算（支持 re-INVITE）---
         * side=0：A(offer) → B(answer)；side=1：B(answer) → A(offer)。
         * dst 候选必须来自"目标腿"列表，杜绝用源腿列表选目标。 */
        e->pt_rewrite_active[0] = 0;
        e->pt_rewrite_active[1] = 0;

        for (int side = 0; side < 2; ++side) {
            const uint8_t    *sp = (side == 0) ? offer_pts : answer_pts;
            const codec_id_t *sc = (side == 0) ? offer_cids : answer_cids;
            int sn = (side == 0) ? offer_n : answer_n;
            const uint8_t    *dp = (side == 0) ? answer_pts : offer_pts;
            const codec_id_t *dc = (side == 0) ? answer_cids : offer_cids;
            int dn = (side == 0) ? answer_n : offer_n;

            int need = 0, rewrite = 0;
            codec_id_t src = CODEC_NONE, dst = CODEC_NONE;
            uint8_t src_pt = 0xFF, dst_pt = 0xFF, rw_dst_pt = 0xFF;

            for (int i = 0; i < sn; ++i) {
                int same_cid = 0;
                uint8_t same_pt = 0xFF;
                if (sc[i] == CODEC_NONE) continue;
                if (!codec_can_decode(sc[i])) continue;
                /* 按 codec 身份判断（PT 空间两腿独立，不能只比 PT 数字）。
                 * 注：fmtp 差异交由运行时 peer_accepts_payload() 处理，
                 * 计划层保持「同 cid 即中继」以免 answer fmtp 裁剪
                 * （如 AMR mode-set）把同 codec 通话误判成需要转码。 */
                for (int j = 0; j < dn; ++j) {
                    if (dc[j] == sc[i]) { same_cid = 1; same_pt = dp[j]; break; }
                }
                if (same_cid && same_pt == sp[i])
                    continue;               /* 同 codec 同 PT：直接中继 */
                need = 1;
                src = sc[i];
                src_pt = sp[i];
                if (same_cid) {
                    rewrite = 1;
                    rw_dst_pt = same_pt;    /* 同 codec 不同 PT：只改 PT */
                } else {
                    dst = find_xcode_dst(src, dp, dc, dn, sc, sn, &dst_pt);
                }
                break;
            }

            if (!need) {
                e->src_codec[side] = CODEC_NONE;
                e->dst_codec[side] = CODEC_NONE;
                cnode_drop_xcode(e, side);
                continue;
            }

            if (rewrite) {
                cnode_drop_xcode(e, side);
                e->pt_rewrite[side].src_pt = src_pt;
                e->pt_rewrite[side].dst_pt = rw_dst_pt;
                e->pt_rewrite_active[side] = 1;
                const codec_ops_t *ops = codec_registry_find(src);
                llog(LOG_INFO, "media",
                     "call %p PT rewrite[%d] %s(pt=%u)→pt=%u (same codec)",
                     call, side, ops ? ops->name : "?",
                     (unsigned)src_pt, (unsigned)rw_dst_pt);
                continue;
            }

            if (dst == CODEC_NONE) {
                llog(LOG_WARN, "media",
                     "call %p side=%d src=%s(pt=%u) no encodable target codec "
                     "on peer leg — payload may be dropped",
                     call, side,
                     codec_registry_find(src) ? codec_registry_find(src)->name : "?",
                     (unsigned)src_pt);
                continue;
            }

            {
                const codec_ops_t *so = codec_registry_find(src);
                const codec_ops_t *eo = codec_registry_find(dst);
                int sig = ((int)dst << 16) | (int)dst_pt;
                transcode_sess_t *cur =
                    __atomic_load_n(&e->transcode[side], __ATOMIC_ACQUIRE);

                e->src_codec[side] = src;
                e->dst_codec[side] = dst;
                if (cur && e->xcode_sig[side] == sig &&
                    e->xcode_src_pt[side] == src_pt) {
                    e->mode = MB_TRANSCODE;   /* 计划未变，沿用现有会话 */
                    continue;
                }

                transcode_sess_t *tc = NULL;
                char s_fmtp[128], d_fmtp[128];
                const char *src_sdp = (side == 0) ? e->a_offer_sdp
                                                  : e->b_offer_sdp;
                size_t src_sdp_len = (side == 0) ? e->a_offer_len
                                                 : e->b_offer_len;
                /* 目标腿 SDP：side=0 目标是 B（answer），side=1 目标是 A（offer）*/
                const char *dst_sdp = (side == 0) ? b_sdp : offer;
                size_t dst_sdp_len = (side == 0) ? b_sdp_len : offer_len;
                /* fmtp 透传：优先取 payload map 里协商好的 fmtp（名字命中、
                 * 已校验 rate），缺失时回退 SDP 文本扫描。 */
                s_fmtp[0] = '\0';
                d_fmtp[0] = '\0';
                {
                    const leg_payload_t *mse = leg_map_entry(e, side, src_pt);
                    const leg_payload_t *mde =
                        leg_map_entry(e, side ^ 1, dst_pt);
                    if (mse != NULL && mse->fmtp[0] != '\0')
                        snprintf(s_fmtp, sizeof(s_fmtp), "%s", mse->fmtp);
                    else
                        sdp_fmtp_for_pt(src_sdp, src_sdp_len, src_pt,
                                        s_fmtp, sizeof(s_fmtp));
                    if (mde != NULL && mde->fmtp[0] != '\0')
                        snprintf(d_fmtp, sizeof(d_fmtp), "%s", mde->fmtp);
                    else
                        sdp_fmtp_for_pt(dst_sdp, dst_sdp_len, dst_pt,
                                        d_fmtp, sizeof(d_fmtp));
                }
                int rc = transcode_open_ex(src, dst,
                                           so ? codec_pcm_sample_rate(so) : 8000,
                                           eo ? codec_pcm_sample_rate(eo) : 8000,
                                           so ? so->channels : 1,
                                           s_fmtp[0] ? s_fmtp : NULL,
                                           d_fmtp[0] ? d_fmtp : NULL, &tc);
                if (rc == NSBC_OK) {
                    rc = cnode_install_xcode(e, side, tc, src_pt, dst_pt);
                    if (rc != NSBC_OK) {
                        transcode_close(tc);
                    } else {
                        e->mode = MB_TRANSCODE;
                        llog(LOG_INFO, "media",
                             "call %p transcode[%d]=%s(pt=%u)→%s(pt=%u) enabled",
                             call, side,
                             so ? so->name : "?", (unsigned)src_pt,
                             eo ? eo->name : "?", (unsigned)dst_pt);
                    }
                } else {
                    llog(LOG_WARN, "media",
                         "call %p transcode_open2(%s→%s) rc=%d — payload may be dropped",
                         call, so ? so->name : "?", eo ? eo->name : "?", rc);
                }
            }
        }

        if (e->mode == MB_TRANSCODE &&
            !__atomic_load_n(&e->transcode[0], __ATOMIC_ACQUIRE) &&
            !__atomic_load_n(&e->transcode[1], __ATOMIC_ACQUIRE)) {
            llog(LOG_WARN, "media",
                 "call %p codec mismatch but no transcode session created "
                 "(registry missing target codecs) — running plain relay",
                 call);
        }
    } else {
        e->mode = MB_BYPASS; /* 无 relay 实例：实际路径即透传 */
    }

    /*  bridge_confirm 最终状态快照 — 单通/静音调试时一目了然 */
    if (e->relay) {
        llog(LOG_INFO, "media",
             "bridge_confirm FINAL call=%p mode=%d transcode[0]=%p transcode[1]=%p "
             "rewrite[0]=%d(%u→%u) rewrite[1]=%d(%u→%u) "
             "pt_allowed[0]=(n=%d)[",
             call, e->mode,
             e->transcode[0], e->transcode[1],
             e->pt_rewrite_active[0], e->pt_rewrite[0].src_pt, e->pt_rewrite[0].dst_pt,
             e->pt_rewrite_active[1], e->pt_rewrite[1].src_pt, e->pt_rewrite[1].dst_pt,
             e->pt_allowed_count[0]);
        for (int i = 0; i < e->pt_allowed_count[0]; ++i)
            llog(LOG_INFO, "media", "  pt_allowed[0][%d]=%u", i, e->pt_allowed[0][i]);
        llog(LOG_INFO, "media", "  pt_allowed[1]=(n=%d)[", e->pt_allowed_count[1]);
        for (int i = 0; i < e->pt_allowed_count[1]; ++i)
            llog(LOG_INFO, "media", "  pt_allowed[1][%d]=%u", i, e->pt_allowed[1][i]);
        if (e->video_pt_allowed_count[0] || e->video_pt_allowed_count[1]) {
            llog(LOG_INFO, "media",
                 "  video_pt_allowed[0]=(n=%d)[", e->video_pt_allowed_count[0]);
            for (int i = 0; i < e->video_pt_allowed_count[0]; ++i)
                llog(LOG_INFO, "media",
                     "  video_pt_allowed[0][%d]=%u", i, e->video_pt_allowed[0][i]);
            llog(LOG_INFO, "media",
                 "  video_pt_allowed[1]=(n=%d)[", e->video_pt_allowed_count[1]);
            for (int i = 0; i < e->video_pt_allowed_count[1]; ++i)
                llog(LOG_INFO, "media",
                     "  video_pt_allowed[1][%d]=%u", i, e->video_pt_allowed[1][i]);
        }
    }
    /* ★ P1-14 RCU FIX: writer release fence —— 所有字段写入完毕后最后 store。
     * relay_recv_one 的 acquire load 在 release 之后，保证看到所有数组字段。 */
    __atomic_store_n(&e->version, e->version + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s->lock);
    return NSBC_OK;
}
