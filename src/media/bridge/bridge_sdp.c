/*
 * NSBC Media Bridge — SDP 模式决策、ICE/DTLS/WebRTC 重写、编解码终结与解析（从 media_bridge.c 拆出）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "bridge_internal.h"
#include "sip_common.h"
#include "log.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* 保持内部调用简洁，映射到导出的 mb__* 符号 */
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
#define sdp_xc_answer_for_a mb__sdp_xc_answer_for_a
#define sdp_extract_audio_codecs mb__sdp_extract_audio_codecs
#define sdp_extract_video_codecs mb__sdp_extract_video_codecs
#define find_dtmf_pt mb__find_dtmf_pt

int sdp_fmtp_for_pt(const char *sdp, size_t len, int pt,
                           char *buf, size_t cap)
{
    size_t i;
    if (buf == NULL || cap == 0) return 0;
    buf[0] = '\0';
    if (sdp == NULL) return 0;
    for (i = 0; i + 7 < len; ++i) {
        const char *p;
        int v = 0, digits = 0;
        size_t n = 0;
        if (memcmp(sdp + i, "a=fmtp:", 7) != 0) continue;
        p = sdp + i + 7;
        while (p < sdp + len && *p >= '0' && *p <= '9' && digits < 3) {
            v = v * 10 + (*p - '0');
            ++p;
            ++digits;
        }
        if (digits == 0 || v != pt || p >= sdp + len || *p != ' ') continue;
        ++p;
        while (p < sdp + len && *p != '\r' && *p != '\n' && n + 1 < cap)
            buf[n++] = *p++;
        buf[n] = '\0';
        return 1;
    }
    return 0;
}

/* 同时提取 PT 和 codec_id 映射。优先静态 PT → pt_to_codec()，
 * 未命中则用 codec name（sdp_codec_t.enc）查 registry——覆盖 WebRTC 动态 PT 场景。 */
int sdp_extract_audio_codecs(const char *sdp, size_t len,
                                    uint8_t *out_pts, codec_id_t *out_cids,
                                    int out_cap)
{
    sdp_t s;
    if (sdp_parse(&s, sdp, len) != NSBC_OK) {
        llog(LOG_WARN, "media", "sdp_extract_audio_codecs: sdp_parse FAIL len=%zu "
             "(bump SDP_MAX_ATTRS? trying fallback raw m= scan)", len);
        /*  防御性 fallback：sdp_parse 因 attr 超限/未知 type 行等失败时，
         * 手动扫 m=audio 行的 fmt 字段。最糟情况返回 0 跟原来一样，
         * 好情况能救回 PT 列表让 bridge 正常跑。
         * —— 之前 Chrome WebRTC offer attr 数 > 48 直接导致整 parse 挂，
         * codec 协商全废，RTP 因 PT 不被识别被转码分支 drop */
        const char *p = sdp;
        const char *end = sdp + len;
        while (p < end) {
            if ((size_t)(end - p) < 7) break;
            if (p[0] == 'm' && p[1] == '=' &&
                strncmp(p + 2, "audio", 5) == 0 &&
                (p[7] == ' ' || p[7] == '\t')) {
                /* 找到了 m=audio 行 — 后面是 "port proto fmt1 fmt2 ..." */
                const char *q = p + 8;  /* 跳过 "m=audio " */
                /* 跳过 port 和 proto 两个字段 */
                int field = 0;
                while (q < end && field < 2) {
                    while (q < end && *q != ' ' && *q != '\r' && *q != '\n') ++q;
                    ++field;
                    if (q < end && *q == ' ') ++q;
                }
                /* 现在 q 指向 fmt 列表 */
                int n = 0;
                while (q < end && *q != '\r' && *q != '\n' && n < out_cap) {
                    while (q < end && (*q == ' ' || *q == '\t')) ++q;
                    if (q >= end || *q == '\r' || *q == '\n') break;
                    const char *fs = q;
                    while (q < end && *q != ' ' && *q != '\r' && *q != '\n') ++q;
                    char buf[16];
                    size_t fl = (size_t)(q - fs);
                    if (fl >= sizeof(buf)) fl = sizeof(buf) - 1;
                    memcpy(buf, fs, fl); buf[fl] = '\0';
                    char *ep = NULL;
                    long pt = strtol(buf, &ep, 10);
                    if (ep != buf && pt >= 0 && pt <= 255) {
                        out_pts[n] = (uint8_t)pt;
                        out_cids[n] = pt_to_codec((int)pt);
                        ++n;
                    }
                }
                if (n > 0) {
                    llog(LOG_WARN, "media",
                         "sdp_extract_audio_codecs: FALLBACK raw scan got n=%d PTs "
                         "(sdp_parse FAIL but bridge should still work)", n);
                }
                return n;
            }
            /* 找下一行 */
            while (p < end && *p != '\n') ++p;
            if (p < end && *p == '\n') ++p;
        }
        llog(LOG_WARN, "media", "sdp_extract_audio_codecs: fallback also no audio m-line");
        return 0;
    }
    for (int i = 0; i < s.nmedia; ++i) {
        sdp_media_t *m = &s.media[i];
        llog(LOG_INFO, "media",
             "sdp_extract_audio_codecs: media[%d] type=%d nfmt=%d ncodecs=%d built=%d",
             i, m->type, m->nfmt, m->ncodecs, m->codecs_built);
        if (m->type != SDP_M_AUDIO) continue;
        /*  关键：sdp_parse 只填 fmt[]，codecs[] 是延迟构建的
         * 不调 build_codecs → ncodecs=0 → pt_allowed=(n=0) → 所有 RTP 包被静默丢弃 */
        if (!m->codecs_built)
            sdp_media_build_codecs(&s, m);
        llog(LOG_INFO, "media",
             "sdp_extract_audio_codecs: after build_codecs ncodecs=%d", m->ncodecs);
        int n = 0;
        for (int j = 0; j < m->ncodecs && n < out_cap; ++j) {
            const sdp_codec_t *c = &m->codecs[j];
            int rtp_rate = 0;
            codec_id_t cid = CODEC_NONE;
            out_pts[n] = (uint8_t)c->pt;
            if (c->rate.len > 0 && c->rate.p) {
                int v = 0;
                for (size_t k = 0; k < c->rate.len &&
                                   c->rate.p[k] >= '0' && c->rate.p[k] <= '9'; ++k)
                    v = v * 10 + (c->rate.p[k] - '0');
                rtp_rate = v;
            }
            llog(LOG_INFO, "media",
                 "sdp_extract_audio_codecs: codec[%d] pt=%u enc.len=%zu enc=[%.*s]",
                 j, (unsigned)c->pt, c->enc.len,
                 (int)c->enc.len, c->enc.p ? c->enc.p : "(null)");

            /* 名字做主键：rtpmap enc name → codec（覆盖动态 PT）；
             * 命中后校验 RTP 时钟率，G.722 特判 8000/16000 */
            if (c->enc.len > 0 && c->enc.p) {
                const codec_ops_t *ops =
                    codec_registry_find_name(c->enc.p, c->enc.len);
                if (ops != NULL) {
                    int ok = 1;
                    if (rtp_rate > 0) {
                        if (ops->id == CODEC_G722)
                            ok = (rtp_rate == 8000 || rtp_rate == 16000);
                        else
                            ok = (rtp_rate == codec_rtp_clock_rate(ops));
                    }
                    if (ok) {
                        cid = ops->id;
                    } else {
                        llog(LOG_WARN, "media",
                             "codec name=[%.*s] rate=%d 与注册表 rtp_rate=%d 不符，"
                             "按 PT 回落 pt=%u",
                             (int)c->enc.len, c->enc.p, rtp_rate,
                             codec_rtp_clock_rate(ops), (unsigned)c->pt);
                    }
                }
            }
            /* 名字未命中 / 校验失败 → 静态 PT 表 */
            if (cid == CODEC_NONE)
                cid = pt_to_codec(c->pt);
            out_cids[n] = cid;
            ++n;
        }
        llog(LOG_INFO, "media", "sdp_extract_audio_codecs: audio media return n=%d", n);
        return n;
    }
    llog(LOG_WARN, "media", "sdp_extract_audio_codecs: no audio m-line, nmedia=%d", s.nmedia);
    return 0;
}

/* REQ-MEDIA-VIDEO-003：从 SDP 所有 m=video 行的 fmt-list 提取 PT。
 * 复用 audio 版本的 sdp_parse + fallback raw scan 双路径，
 * 但只返回 PT（不需要 codec_id——video 转码没注册）。
 * 多次 m=video（rare but 合法）的 PT 合并去重。 */
int sdp_extract_video_codecs(const char *sdp, size_t len,
                                    uint8_t *out_pts, int out_cap)
{
    int n = 0;
    sdp_t s;
    if (sdp_parse(&s, sdp, len) == NSBC_OK) {
        for (int i = 0; i < s.nmedia && n < out_cap; ++i) {
            sdp_media_t *m = &s.media[i];
            if (m->type != SDP_M_VIDEO) continue;
            /* m=video 0（含 SBC 为纯音频补的 m=video 0 99）表示媒体被拒绝/停用，
             * 不能算该腿有视频；否则抓图会空等关键帧直到 NO_KEYFRAME。 */
            if (m->rejected || m->port <= 0) continue;
            if (!m->codecs_built)
                sdp_media_build_codecs(&s, m);
            for (int j = 0; j < m->ncodecs && n < out_cap; ++j) {
                uint8_t pt = (uint8_t)m->codecs[j].pt;
                /* 去重 */
                int dup = 0;
                for (int k = 0; k < n; ++k)
                    if (out_pts[k] == pt) { dup = 1; break; }
                if (!dup) {
                    out_pts[n++] = pt;
                    llog(LOG_INFO, "media",
                         "sdp_extract_video_codecs: video media[%d] codec[%d] pt=%u",
                         i, j, (unsigned)pt);
                }
            }
        }
    }
    if (n > 0) {
        llog(LOG_INFO, "media", "sdp_extract_video_codecs: return n=%d PTs (via sdp_parse)", n);
        return n;
    }

    /* Fallback：sdp_parse 失败或没找到 video m-line —— raw scan */
    const char *p = sdp;
    const char *end = sdp + len;
    while (p < end && n < out_cap) {
        if ((size_t)(end - p) >= 8 &&
            p[0] == 'm' && p[1] == '=' &&
            strncmp(p + 2, "video", 5) == 0 &&
            (p[7] == ' ' || p[7] == '\t')) {
            const char *q = p + 8; /* 跳过 "m=video " */
            /* 先取 port：0 = 媒体被拒绝/停用，跳过本行（与 sdp_parse 路径一致） */
            char *pe = NULL;
            long vport = strtol(q, &pe, 10);
            if (pe == q || vport <= 0) {
                while (p < end && *p != '\n') ++p;
                if (p < end && *p == '\n') ++p;
                continue;
            }
            /* 跳过 port 和 proto */
            int field = 0;
            while (q < end && field < 2) {
                while (q < end && *q != ' ' && *q != '\r' && *q != '\n') ++q;
                ++field;
                if (q < end && *q == ' ') ++q;
            }
            /* fmt-list */
            while (q < end && *q != '\r' && *q != '\n' && n < out_cap) {
                while (q < end && (*q == ' ' || *q == '\t')) ++q;
                if (q >= end || *q == '\r' || *q == '\n') break;
                const char *fs = q;
                while (q < end && *q != ' ' && *q != '\r' && *q != '\n') ++q;
                char buf[16];
                size_t fl = (size_t)(q - fs);
                if (fl >= sizeof(buf)) fl = sizeof(buf) - 1;
                memcpy(buf, fs, fl); buf[fl] = '\0';
                char *ep = NULL;
                long pt = strtol(buf, &ep, 10);
                if (ep != buf && pt >= 0 && pt <= 255) {
                    int dup = 0;
                    for (int k = 0; k < n; ++k)
                        if (out_pts[k] == (uint8_t)pt) { dup = 1; break; }
                    if (!dup) out_pts[n++] = (uint8_t)pt;
                }
            }
        }
        while (p < end && *p != '\n') ++p;
        if (p < end && *p == '\n') ++p;
    }
    if (n > 0)
        llog(LOG_INFO, "media",
             "sdp_extract_video_codecs: FALLBACK raw scan got n=%d PTs", n);
    else
        llog(LOG_DEBUG, "media",
             "sdp_extract_video_codecs: no video m-line, nmedia=%zu",
             sdp_parse(&s, sdp, len) == NSBC_OK ? (size_t)s.nmedia : 0);
    return n;
}

uint8_t find_dtmf_pt(const char *sdp, size_t len) {
    const char *p = sdp;
    const char *end = sdp + len;
    while ((p = memmem(p, (size_t)(end - p), "a=rtpmap:", 9)) != NULL) {
        p += 9;
        if (p >= end) break;
        const char *pt_start = p;
        while (pt_start < end && *pt_start >= '0' && *pt_start <= '9') pt_start++;
        if (pt_start == p) { p = pt_start; continue; }
        const char *q = pt_start;
        while (q < end && *q == ' ') q++;
        if (q + 14 <= end && memcmp(q, "telephone-event", 14) == 0) {
            unsigned pt = (unsigned)strtoul(p, NULL, 10);
            if (pt < 256) return (uint8_t)pt;
        }
        p = pt_start;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 决策                                                                 */
/* ------------------------------------------------------------------ */
static int is_private_v4(const char *ip)
{
    unsigned a = 0, b = 0;
    if (sscanf(ip, "%u.%u", &a, &b) != 2)
        return 0;
    if (a == 10 || a == 127 || (a == 169 && b == 254))
        return 1;
    if (a == 172 && b >= 16 && b <= 31)
        return 1;
    if (a == 192 && b == 168)
        return 1;
    return 0;
}

/* 令牌转 NUL 串后判私网 */
static int is_private_tok(const char *ip, size_t len)
{
    char tmp[64];
    if (len >= sizeof(tmp))
        len = sizeof(tmp) - 1;
    memcpy(tmp, ip, len);
    tmp[len] = '\0';
    return is_private_v4(tmp);
}

static int codec_intersect(const char *off, size_t ol, const char *ans,
                           size_t al)
{
    sdp_t so, sa;
    if (sdp_parse(&so, off, ol) != NSBC_OK ||
        sdp_parse(&sa, ans, al) != NSBC_OK)
        return 1; /* 解析保守不判 transcode */
    const sdp_media_t *mo = NULL, *ma = NULL;
    for (int i = 0; i < so.nmedia; ++i)
        if (so.media[i].type == SDP_M_AUDIO) { mo = &so.media[i]; break; }
    for (int i = 0; i < sa.nmedia; ++i)
        if (sa.media[i].type == SDP_M_AUDIO) { ma = &sa.media[i]; break; }
    if (!mo || !ma)
        return 1;
    sdp_media_build_codecs(&so, (sdp_media_t *)mo);
    sdp_media_build_codecs(&sa, (sdp_media_t *)ma);
    for (int i = 0; i < ma->ncodecs; ++i) {
        for (int j = 0; j < mo->ncodecs; ++j) {
            if (ma->codecs[i].enc.len == mo->codecs[j].enc.len &&
                !memcmp(ma->codecs[i].enc.p, mo->codecs[j].enc.p,
                        ma->codecs[i].enc.len))
                return 1;
        }
    }
    return 0;
}

/* WebRTC SDP 特征：DTLS-SRTP + ICE。
 * relay 层仅处理明文 RTP（RTP/AVP / RTP/SAVP 非加密），
 * WebRTC 的 UDP/TLS/RTP/SAVPF / a=fingerprint / a=ice-ufrag 必须 BYPASS，
 * 让浏览器走 P2P ICE/DTLS 直连。内网场景 NAT 穿透可用 host candidate。 */
int is_webrtc_sdp(const char *sdp, size_t len)
{
    if (!sdp || !len) return 0;
    if (memmem(sdp, len, "UDP/TLS", 7)) return 1;
    if (memmem(sdp, len, "a=fingerprint:", 14)) return 1;
    if (memmem(sdp, len, "a=ice-ufrag:", 13)) return 1;
    return 0;
}

/*  REQ-MEDIA-SEC-004：从 SDP 里提取 a=fingerprint:sha-256
 * 之前用 sdp_parse → sdp_fingerprint_get，但 sdp_parse 对 CRLF 行尾
 * 或某些浏览器 SDP 的细节会返回 FAIL，导致 peer_fp 永远没注入 →
 * DTLS 握手走"宽松模式"（不校验证书指纹）。
 * 按行定位 a=fingerprint:，哈希名与十六进制大小写不敏感，算法间允许空格/tab，
 * 严格校验 32 组冒号分隔 hex（95 字符）后做小写规范化。 */
static int extract_fp_simple(const char *sdp, size_t len,
                             char *out, size_t outsz)
{
    static const char lpfx[] = "a=fingerprint:";
    static const char alg[] = "sha-256";
    if (!sdp || !out || outsz < NSBC_SSL_FP_SHA256_SIZE) return -1;
    const char *p = sdp, *endp = sdp + len;
    while (p < endp) {
        const char *nl = memchr(p, '\n', (size_t)(endp - p));
        const char *le = nl ? nl : endp;
        while (le > p && (le[-1] == '\r' || le[-1] == ' ' || le[-1] == '\t')) --le;
        size_t ll = (size_t)(le - p);
        if (ll >= sizeof(lpfx) - 1 &&
            memcmp(p, lpfx, sizeof(lpfx) - 1) == 0) {
            const char *q = p + sizeof(lpfx) - 1;
            if ((size_t)(le - q) >= sizeof(alg) &&
                strncasecmp(q, alg, sizeof(alg) - 1) == 0 &&
                (q[sizeof(alg) - 1] == ' ' || q[sizeof(alg) - 1] == '\t')) {
                q += sizeof(alg) - 1;
                while (q < le && (*q == ' ' || *q == '\t')) ++q;
                size_t n = (size_t)(le - q);
                if (n == 95 && n < outsz) {
                    int ok = 1;
                    for (size_t i = 0; i < n; ++i) {
                        if (i % 3 == 2) {
                            if (q[i] != ':') { ok = 0; break; }
                        } else if (!isxdigit((unsigned char)q[i])) {
                            ok = 0; break;
                        }
                    }
                    if (ok) {
                        for (size_t i = 0; i < n; ++i)
                            out[i] = (char)tolower((unsigned char)q[i]);
                        out[n] = '\0';
                        return 0;
                    }
                }
            }
        }
        p = nl ? nl + 1 : endp;
    }
    return -1;
}

void inject_peer_fp(dtls_server_t *ds, const char *sdp, size_t len)
{
    if (!ds || !sdp || len == 0) return;
    char fp_str[NSBC_SSL_FP_SHA256_SIZE];
    if (extract_fp_simple(sdp, len, fp_str, sizeof(fp_str)) != 0) {
        /* fail-closed：对端声明了 a=fingerprint: 但无法提取合法 sha-256 时，
         * 注入不可能匹配的哨兵串，强制 dtls_verify_peer_fp 失败，绝不落入空串宽松免验。
         * 未携带 a=fingerprint: 的 SDP（非 DTLS 场景）保持原策略不动。 */
        if (memmem(sdp, len, "a=fingerprint:", 14)) {
            llog(LOG_WARN, "dtls",
                 "inject_peer_fp: invalid sha-256 fp fd=%d → fail-closed",
                 dtls_server_fd(ds));
            dtls_server_set_peer_fp(ds, "INVALID_MISSING_FP");
        } else {
            llog(LOG_WARN, "dtls", "inject_peer_fp: fp extract FAIL fd=%d",
                 dtls_server_fd(ds));
        }
        return;
    }
    llog(LOG_INFO, "dtls", "inject_peer_fp: fd=%d fp=[%s]",
         dtls_server_fd(ds), fp_str);
    dtls_server_set_peer_fp(ds, fp_str);
}

int bridge_decide(bridge_mgr_t *m, const char *offer, size_t offer_len,
                  const char *answer, size_t answer_len, mb_mode_t *mode)
{
    if (!m || !mode)
        return NSBC_INVAL;
    /* DTLS-SRTP (WebRTC) 腿 → 模式决策：
     *   两侧都是 WebRTC (offer_ws && answer_ws) → 可以 BYPASS
     *     （两端浏览器用 ICE/DTLS 建 P2P 隧道，SBC 只转发 SIP 信令；
     *      L840-844 注释原本就写明 WebRTC "必须 BYPASS 让浏览器走 P2P
     *      ICE/DTLS 直连"，之前手滑写成 OR 错误强制 RELAY）；
     *   只有一侧 WebRTC (offer_ws XOR answer_ws) → 必须 SRTP_RELAY
     *     （另一侧 MicrosIP 等软电话不支持 DTLS-SRTP，SBC 终结 WebRTC
     *     侧 DTLS，明文侧走 RTP relay）。
     * 关键：offer 侧是 WebRTC 但 answer 还没到（answer=NULL，bridge_offer_hook
     * 阶段）时，此处不提前强制 SRTP_RELAY——hook 层有 b_ws 回调从 leg[1]
     * 反查 B 腿是否也是 WebRTC，权威信息更完整。 */
    const int offer_ws = is_webrtc_sdp(offer, offer_len);
    const int answer_ws = answer ? is_webrtc_sdp(answer, answer_len) : 0;
    const int answer_present = answer != NULL;
    const int mixed_ws = answer_present && (offer_ws != answer_ws);
    const int both_ws  = answer_present && offer_ws && answer_ws;

    /* 混合腿（恰好一侧 WebRTC 且 answer 已知）→ 必须 SRTP_RELAY */
    if (mixed_ws) {
        *mode = MB_SRTP_RELAY;
        return NSBC_OK;
    }
    /* 两侧都 WebRTC 且 answer 已知 → auto 默认 SRTP_RELAY（SBC 终结两侧 DTLS）
     *   BYPASS 让浏览器 P2P 必须由 rule=bypass 显式指定，auto 不盲目放
     *   （两侧浏览器同网段 NAT-free 才值得 P2P，公网场景 ICE 穿透经常失败
     *    反而丢媒体——auto 保守锚定；rule=bypass 作为优化路径）。*/
    if (both_ws) {
        *mode = MB_SRTP_RELAY;
        return NSBC_OK;
    }
    /* offer 是 WebRTC 但 answer 还没到 → 留给 hook 层完整决策（hook 有 b_ws 回调
     * 从 leg[1] 反查 B 腿类型，比 bridge_decide 信息更完整） */
    if (offer_ws && !answer_present) {
        /* 继续往下跑 NAT/allow_bypass 决策作为初始值，hook 层稍后会修正 */
    }

    if (answer) {
        if (!codec_intersect(offer, offer_len, answer, answer_len)) {
            /* codec 不相交 → 保守走 RELAY 而不是强制 TRANSCODE
             *
             * P0 保守策略：TRANSCODE 依赖 codec_registry（g711_register 必须成功），
             * 如果 registry 空或 transcode_open 失败，走 TRANSCODE 会 drop 媒体。
             * RELAY 模式下 codec 不同不会主动 drop——RTP payload 原样透传，
             * 两端各自按自己的 codec 解码（SBC 不做 transcoding，只做 transport）。
             * 这是参考版能正常转发的关键：纯 relay，不碰 codec。
             *
             * 真正需要 TRANSCODE 的场景（G711↔Opus 异构）P1 再上。 */
            llog(LOG_INFO, "media",
                 "bridge_decide: codec_intersect=0 → RELAY (codec mismatch, conservative)");
            *mode = m->cfg.allow_bypass ? MB_BYPASS : MB_RELAY;
            return NSBC_OK;
        }
        /* 双方地址（取首个音频 c=） */
        sdp_t sa;
        sip_tok_t ip = {NULL, 0};
        if (sdp_parse(&sa, answer, answer_len) == NSBC_OK) {
            for (int i = 0; i < sa.nmedia; ++i) {
                const sdp_conn_t *c =
                    sdp_media_effective_conn(&sa, &sa.media[i]);
                if (c && c->addr.p) { ip = c->addr; break; }
            }
        }
        if (m->cfg.trust_private && ip.p &&
            is_private_tok(ip.p, ip.len)) {
            *mode = MB_BYPASS;
            return NSBC_OK;
        }
    }
    *mode = m->cfg.allow_bypass ? MB_BYPASS : MB_RELAY;
    return NSBC_OK;
}

/* ------------------------------------------------------------------ */
/* SDP 重写                                                             */
/* ------------------------------------------------------------------ */
/* 写一行到 out buffer。溢出返回 NSBC_NOSPC，而非静默丢弃——
 * 之前静默 return 导致 bridge_rewrite_sdp 在 buffer 紧张时输出残缺 SDP
 * （半截属性行 + 后续行错位），上层 memcpy 出来就是脏数据。 */
static int put_line(char *out, size_t cap, size_t *used, const char *p,
                    size_t n)
{
    if (*used + n > cap)
        return NSBC_NOSPC;
    memcpy(out + *used, p, n);
    *used += n;
    return NSBC_OK;
}

/* 需剥离的 ICE/DTLS 属性行前缀（PLAIN 消毒 / WS 换凭证 共用）：
 * PLAIN——WebRTC 特征行明文端不认识（MicroSIP 400 Bad SDP 根因）；
 * WS——剥对端旧凭证，调用方随后注入本侧 dtls_server 的新凭证。 */
static int attr_is_ice_dtls(const char *p, size_t llen)
{
    static const char *const pfx[] = {
        "a=ice-ufrag:", "a=ice-pwd:", "a=ice-options:",
        "a=fingerprint:", "a=setup:", "a=candidate:",
        "a=remote-candidates:", "a=identity:",
        /* REQ-MEDIA-SSRC-001：剥掉 SSRC 声明行
         * relay 会重写入向 RTP 的 SSRC —— Chrome 严格按 a=ssrc: 匹配，
         * 剥掉后走 mid/msid 匹配。 */
        "a=ssrc:", "a=ssrc-group:", "a=ssrc-semantics:",
        /* 注意：a=rtcp: / a=X-nat: 不在此表——它们是 answer 方向专属需求
         * （WebRTC answer 清理：避免普通 SIP answer 私货泄漏到 WebRTC 引发歧义或与 rtcp-mux 冲突），
         * 但 offer 方向（dir=PLAIN，发给 Linphone/FreeSWITCH 等传统 SIP 端）
         * 必须保留 a=rtcp: 告诉对端 RTCP 接收端口，否则 Linphone 会回 a=recvonly！
         * 这两个前缀在 bridge_rewrite_sdp 剥离段做了方向门控处理。 */
        NULL,
    };
    for (int i = 0; pfx[i]; ++i) {
        size_t n = strlen(pfx[i]);
        if (llen >= n && memcmp(p, pfx[i], n) == 0)
            return 1;
    }
    return 0;
}

/* 剥掉 b=AS: / b=TIAS: 带通行（session 级 + media 级都可能出现）。
 * WebRTC answer 不需要这些传统 SIP 带通声明。 */
static int line_is_bandwidth(const char *p, size_t llen)
{
    static const char *const pfx[] = { "b=AS:", "b=TIAS:", NULL };
    for (int i = 0; pfx[i]; ++i) {
        size_t n = strlen(pfx[i]);
        if (llen >= n && memcmp(p, pfx[i], n) == 0)
            return 1;
    }
    return 0;
}

/* PLEN 方向（A=WebRTC → B=UDP 明文侧）额外剥离属性：
 * 这些是 WebRTC 浏览器私货，UDP 呼叫中心/IVR/FreeSWITCH 不认识，
 * 而且让 SDP 体积膨胀 2~3KB（每种 H264 profile + RTX + rtcp-fb 各占几行）。
 *
 * 目标：把 WebRTC offer 4KB+ 精简到 <1400B，避开 UDP SIP MTU 分片风险。
 *
 * ★ 2026-11-28 重大教训：**绝对不能按 PT 号硬编码判断 codec 类型！**
 * 之前硬编码 "a=rtpmap:119" 注释成"H264 RTX 冗余 PT"，但 Chrome 恰恰把
 * PT=119 用作 H264 主 codec（RTX 用 PT=97）！结果所有非 VP8 的 rtpmap 被
 * 剥光 → PLEN slim 只剩 PT=96 → Linphone 只有 VP8 可选 → 答 recvonly。
 *
 * 正确做法：**一律按 codec name 动态匹配**，永不硬编码 PT 号。 */
static int attr_is_webrtc_only(const char *p, size_t llen)
{
    /* 分组/协商、ICE/DTLS/extmap/msid/mid — 浏览器专用，无 PT 歧义，硬编码安全 */
    static const char *const pfx[] = {
        "a=group:", "a=msid-semantic:", "a=extmap:", "a=mid:",
        "a=ice-", "a=fingerprint:", "a=setup:",
        "a=rtcp-mux", "a=rtcp-rsize", "a=msid:", "a=candidate:",
        /* RTCP feedback — 硬 SIP 不认，全部剥 */
        "a=rtcp-fb:",
        NULL,
    };
    for (int i = 0; pfx[i]; ++i) {
        size_t n = strlen(pfx[i]);
        if (llen >= n && memcmp(p, pfx[i], n) == 0)
            return 1;
    }
    /* ★ rtpmap 行：按 codec name 动态判断（永不看 PT 号！） */
    if (llen >= 9 && memcmp(p, "a=rtpmap:", 9) == 0) {
        /* 冗余传输 codec — 任意 PT 都剥 */
        if (memmem(p, llen, " rtx/", 5) || memmem(p, llen, " red/", 5) ||
            memmem(p, llen, "ulpfec", 6) || memmem(p, llen, "flexfec", 7))
            return 1;
        /* VP9 — 硬 SIP 话机默认只支持 H264/VP8，留着干扰 RFC 3264 选择 */
        if (memmem(p, llen, " VP9/", 5)) return 1;
        /* H265/HEVC — 同理 */
        if (memmem(p, llen, " H265/", 6) || memmem(p, llen, " HEVC/", 6)) return 1;
        /* 48k telephone-event — PLEN audio 只协商 8k (PT=126) */
        if (memmem(p, llen, "telephone-event", 15) &&
            memmem(p, llen, "/48000", 6)) return 1;
    }
    /* ★ fmtp 行：剥掉 RTX/red 专用的 apt= 参数 */
    if (llen >= 7 && memcmp(p, "a=fmtp:", 7) == 0) {
        if (memmem(p, llen, "apt=", 4)) return 1;
    }
    return 0;
}

/*  PLEN 方向预扫描：收集 m=video 段里最终会带 a=rtpmap 输出的 PT 集合。
 *
 *  2026-11-24 抓包确认的缺陷：attr_is_webrtc_only() 会把浏览器大把
 *  a=rtpmap:<pt> 行剥掉（只留 VP8/rtx/H264 + 后面追加的 VP9），
 *  而 plen_slim_fmt_list() 之前把 m=video 的 20 个 PT 全部透传，
 *  结果 offer 里 m=video 列 21 个 PT、只有 4 条 rtpmap → 非法 SDP，
 *  Linphone 直接丢弃整个视频段（200 OK 只剩 m=audio），
 *  连媒体会话都没起来（抓包零 RTP/RTCP）。
 *  这里按"真正会输出的 rtpmap"构建允许集合，供 slim 收窄 fmt-list。 */
static void sdp_plain_video_pt_set(const char *sdp, size_t len, uint8_t ok[128])
{
    memset(ok, 0, 128);
    const char *p = sdp, *end = sdp + len;
    int in_video = 0;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        size_t ll = (size_t)(le - p);
        while (ll > 0 && p[ll - 1] == '\r') --ll;

        if (ll >= 2 && p[0] == 'm' && p[1] == '=') {
            in_video = (ll >= 7 && memcmp(p + 2, "video ", 6) == 0);
        } else if (in_video && ll >= 9 &&
                   memcmp(p, "a=rtpmap:", 9) == 0 &&
                   !attr_is_webrtc_only(p, ll)) {
            int pt = atoi(p + 9);
            if (pt >= 0 && pt < 128) ok[pt] = 1;
        }
        p = eol ? eol + 1 : end;
    }
}

/* 精简 m= 行的 fmt-list —— PLEN 模式只保留原始 offer 里已有的子集：
 *   audio 段：PCMA(8) / PCMU(0) + telephone-event 8k(126)
 *   video 段：只保留最终会输出 a=rtpmap 的 PT（见 sdp_plain_video_pt_set）
 * 关键：从原始 fmt-list 挑子集，**不塞新 PT**（否则后面没 rtpmap 会让 SIP 端困惑）。
 * 原始 m=audio "8 110 126" → 精简成 "8 126"
 * 原始 m=video "96 97 102 ...(20 个)" → 只留 96/97/102（其余 rtpmap 已被剥掉）
 *
 * 2026-11-24 视频不再硬编码 PT=102 为 H264：
 *   WebRTC/浏览器对 PT 分配是动态的（同一次 offer，H264 可能是 PT=96 也可能是 PT=102），
 *   把非 H264 PT 当作 H264 发给 Linphone 会让对方 answer 带 video_port=0 退化成纯音频。
 *   现在把 m=video 的 fmt-list 原样透传给 SIP 端点，让它自己从 rtpmap 里挑支持的 codec。 */
static int plen_slim_fmt_list(char *mline, size_t mline_cap,
                              const uint8_t *video_pt_ok)
{
    /* m=<type> <port> <proto> <pt1> <pt2> ... → 只留前三个 token + 精简后的 PT 子集 */
    const char *sp1 = strchr(mline, ' ');
    if (!sp1) return 0;
    const char *sp2 = strchr(sp1 + 1, ' ');
    if (!sp2) return 0;
    const char *sp3 = strchr(sp2 + 1, ' ');
    if (!sp3) return 0;  /* 已经没 fmt-list，不用精 */
    /*  media_type 要跳过 "m=" 前缀！mline="m=audio 59996..." → media_type="audio" */
    const char *media_type = mline + 2;  /* skip "m=" */
    size_t type_len = (size_t)(sp1 - media_type);  /* "audio"=5, "video"=5 */
    const char *port_str = sp1 + 1;
    size_t port_len = (size_t)(sp2 - sp1 - 1);
    const char *proto_str = sp2 + 1;
    size_t proto_len = (size_t)(sp3 - sp2 - 1);

    const char *pt_tail = sp3 + 1;  /* 原始 fmt-list 开始 */
    while (*pt_tail == ' ') ++pt_tail;  /* 跳过 proto 和 fmt-list 之间的空格 */
    char buf[128];
    size_t tlen = strlen(pt_tail);
    if (tlen >= sizeof(buf)) tlen = sizeof(buf) - 1;
    memcpy(buf, pt_tail, tlen); buf[tlen] = '\0';

    char keep[128]; keep[0] = '\0';
    char *saveptr = NULL;
    for (char *tok = strtok_r(buf, " \t\r\n", &saveptr); tok;
         tok = strtok_r(NULL, " \t\r\n", &saveptr)) {
        int keep_it = 0;
        if (type_len == 5 && memcmp(media_type, "audio", 5) == 0) {
            keep_it = (strcmp(tok, "8") == 0       /* PCMA */
                    || strcmp(tok, "0") == 0       /* PCMU */
                    || strcmp(tok, "126") == 0);   /* telephone-event 8k */
        } else if (type_len == 5 && memcmp(media_type, "video", 5) == 0) {
            /*  只保留最终会带 rtpmap 输出的 PT：m=video 里列了 PT 却没有
             *  对应 a=rtpmap 属非法 SDP，Linphone 会丢弃整个视频段。 */
            int ptv = atoi(tok);
            keep_it = (video_pt_ok && ptv >= 0 && ptv < 128 && video_pt_ok[ptv]);
        }
        if (keep_it) {
            size_t cur = strlen(keep);
            if (cur + strlen(tok) + 2 < sizeof(keep)) {
                if (cur > 0) { keep[cur] = ' '; cur++; }
                strncpy(keep + cur, tok, sizeof(keep) - cur - 1);
                keep[sizeof(keep) - 1] = '\0';
            }
        }
    }
    if (!keep[0]) {
        llog(LOG_WARN, "media", "plen_slim: KEEP_EMPTY type=%.*s orig='%s'",
             (int)type_len, media_type, mline);
        return 0;
    }

    char tmp[128];
    int n = snprintf(tmp, sizeof(tmp),
                     "m=%.*s %.*s %.*s %s",
                     (int)type_len, media_type,
                     (int)port_len, port_str,
                     (int)proto_len, proto_str,
                     keep);
    /* tmp 是 128 字节内层缓冲：snprintf 截断时 n 会 ≥ sizeof(tmp)，
     * 若仅按外层 mline_cap 判断就会把 tmp 之外栈数据拷进 mline */
    if (n > 0 && (size_t)n < sizeof(tmp) && (size_t)n < mline_cap) {
        memcpy(mline, tmp, (size_t)n);
        mline[n] = '\0';
        return n;
    }
    return 0;
}

/* ---- per-section ICE/DTLS 注入 ----
 *
 * 原始 offer/answer 里的 a=ice-* / a=fingerprint / a=setup / a=candidate
 * 行会被 bridge_rewrite_sdp(dir=WS) 全部剥掉。调用方（offer_hook/answer_hook）
 * 需要把 dtls_server 自己生成的凭证注入回去。
 *
 * 关键约束：浏览器对 BUNDLE 模式要求**每个 m= 段**（audio + video ...）
 * 都必须有 a=fingerprint + a=setup + a=candidate。如果只在末尾追加一份，
 * 按 RFC 4566 媒体级属性属于"紧接前面的 m= 段"——导致只有最后一个媒体段
 * 有凭证、前面的段全空。Chrome 对 BUNDLE base（通常是 audio/mid:0）做检查时
 * 发现没 fingerprint → setRemoteDescription 直接失败 → 480。
 *
 * 所以这里实现：扫描 SDP，在每个 m= 段末尾（下一个 m= 行之前或 SDP 结尾）
 * 插入注入块，每段一份相同的。 */
int sdp_inject_per_section(const char *in, size_t inlen,
                                  char *out, size_t outsz,
                                  const char *inject, size_t inject_len,
                                  int skip_rejected)
{
    if (!in || !out || !inject || inlen == 0 || inject_len == 0)
        return NSBC_INVAL;
    if (inlen >= outsz)
        return NSBC_NOSPC;
    memset(out, 0, outsz);  /* 防御：out 不能带脏数据 */
    size_t used = 0;
    const char *p = in;
    const char *end = in + inlen;
    int has_section = 0;
    int section_rejected = 0;  /* 当前 m= 段是否被拒（port=0） */
    int ice_lite_done = 0;     /* 会话级 a=ice-lite 是否已补 */
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = eol ? eol : end;
        size_t llen = (size_t)(line_end - p);

        if (llen >= 2 && p[0] == 'm' && p[1] == '=') {
            /*  首个 m= 行之前补会话级 a=ice-lite（RFC 8445 §2.5：ICE-Lite
             *  必须在 SDP 中声明）。NSBC 只发 host candidate、不主动发起
             *  connectivity check，是标准 ICE-Lite 角色；不声明会让部分
             *  full-ICE 实现按对等 full agent 处理。输入已带则跳过。 */
            if (!ice_lite_done) {
                ice_lite_done = 1;
                static const char ICE_LITE_LINE[] = "a=ice-lite\r\n";
                if (!memmem(in, inlen, "a=ice-lite", 10)) {
                    if (used + sizeof(ICE_LITE_LINE) - 1 >= outsz)
                        return NSBC_NOSPC;
                    memcpy(out + used, ICE_LITE_LINE, sizeof(ICE_LITE_LINE) - 1);
                    used += sizeof(ICE_LITE_LINE) - 1;
                }
            }
            /* 新媒体段开始——先把上一段的注入块写出去（如果有且未拒绝） */
            if (has_section && !section_rejected) {
                if (used + inject_len >= outsz) return NSBC_NOSPC;
                memcpy(out + used, inject, inject_len);
                used += inject_len;
            }
            has_section = 1;
            /* 检测本段是否被拒：m=<media> 0 <proto> ... */
            section_rejected = 0;
            if (skip_rejected) {
                const char *mt_end = p + 2;
                while (mt_end < line_end && *mt_end != ' ') ++mt_end;
                const char *ps = mt_end;
                while (ps < line_end && *ps == ' ') ++ps;
                if (ps < line_end && *ps == '0' &&
                    (ps[1] == ' ' || ps[1] == '\r'))
                    section_rejected = 1;
            }
        }
        /* 原样复制当前行 + 行尾 \n */
        if (used + llen + 1 >= outsz) return NSBC_NOSPC;
        memcpy(out + used, p, llen);
        used += llen;
        if (eol) { out[used] = '\n'; ++used; }

        p = eol ? eol + 1 : end;
    }
    /* 最后一段也要注入（如果未拒绝） */
    if (has_section && !section_rejected) {
        if (used + inject_len >= outsz) return NSBC_NOSPC;
        memcpy(out + used, inject, inject_len);
        used += inject_len;
    }
    if (used >= outsz) return NSBC_NOSPC;
    out[used] = '\0';
    return (int)used;
}

/* ---- 缺失 video m-line 补全 ----
 *
 * 纯 SIP 终端（MicroSIP）的 offer/answer 可能只有 audio m-line（没有 m=video）。
 * 但 WebRTC 侧（Chrome）的 RTCPeerConnection 默认创建 audio + video 两个
 * transceivers —— setRemoteDescription 收到只有 1 段 m= 的 offer 时，Chrome
 * 无法匹配本地 video transceiver → 报 WebRTC Error。
 *
 * 修复：向 WebRTC 侧（dtls[0] 或 dtls[1] 非空）发送的 SDP 里，如果没有 video
 * m-line，补一个 rejected video m-line（port=0 + 空 PT 列表 + a=inactive）。
 *
 * 这个函数在 bridge_rewrite_sdp 之后调用，只做"有没有 m=video"检测 + 追加
 * rejected video 段。追加后后续的 sdp_inject_per_section / sdp_build_webrtc_answer
 * 会正常识别并处理 skip_rejected（不注入 ICE，只补 mid/inactive）。 */
int sdp_ensure_video_mline(char *buf, size_t cap, int *len,
                                  const char *proto_line)
{
    const char *needle = "m=video ";
    if (strstr(buf, needle)) {
        llog(LOG_INFO, "sdp",
             "ENSURE_VIDEO: m=video already present (skip append)");
        return NSBC_OK;   /* 已经有 video m-line，什么都不做 */
    }

    llog(LOG_WARN, "sdp",
         "ENSURE_VIDEO: NO m=video found! Appending port=0 placeholder...");

    /* 追加 rejected video 段——RFC 4566 要求 m= 行必须有 fmt-list，
     * rejected 段至少放一个 PT（96 是动态 payload type），且必须带
     * 对应的 a=rtpmap 声明（JsSIP 严格校验 fmt-list 里的每个 PT
     * 都要有 rtpmap，即使 port=0 拒绝段也不例外）。
     *
     * 后续 sdp_build_webrtc_answer 会在 c= 行后补 a=mid:N + a=inactive
     * + a=rtcp-mux（skip_rejected 路径，不注入 ICE），产出完整的拒绝段。 */
    char extra[256];
    int ne = snprintf(extra, sizeof(extra),
        "m=video 0 %s 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtpmap:96 H264/90000\r\n",
        proto_line ? proto_line : "UDP/TLS/RTP/SAVPF");
    if (ne <= 0) return NSBC_NOSPC;

    if ((size_t)*len + (size_t)ne >= cap) {
        llog(LOG_WARN, "sdp", "ensure_video_mline overflow len=%d ne=%d cap=%zu",
             *len, ne, cap);
        return NSBC_NOSPC;
    }
    memcpy(buf + *len, extra, (size_t)ne);
    *len += ne;
    buf[*len] = '\0';
    llog(LOG_DEBUG, "sdp", "ensure_video_mline: appending rejected m=video 0");
    return NSBC_OK;
}

/* ---- WebRTC answer 骨架补全 ----
 *
 * bridge_rewrite_sdp(dir=WS) 只做了 proto/port/c= 的替换 + 剥掉 ICE/DTLS 旧属性。
 * 但 answer 还需要 WebRTC 特有的骨架才能被 Chrome/JsSIP 接受：
 *   a=group:BUNDLE 0 1 2 ...             ← session 级（第一 m= 之前）
 *   每段：a=mid:<idx> + a=rtcp-mux        ← BUNDLE 强制要求
 *   非拒绝段：追加 ice_extra（ICE/DTLS 凭证）
 *   拒绝段（port=0）：追加 rejected_extra（a=inactive），不加 ICE
 * 这个函数替代 answer_hook 里对 sdp_inject_per_section 的调用。 */
int sdp_build_webrtc_answer(
    const char *in, size_t inlen,
    char *out, size_t outsz,
    const char *ice_extra, size_t ice_extra_len,
    const char *rejected_extra, size_t rejected_extra_len,
    int start_mid)
{
    if (!in || !out || inlen == 0 || inlen >= outsz) return NSBC_INVAL;
    memset(out, 0, outsz);
    size_t used = 0;
    const char *p = in;
    const char *end = in + inlen;
    int media_idx = 0;
    int first_mline = 1;   /* 还没遇到第一个 m= 行 */
    int section_rejected = 0;
    /* 先扫一遍数 m= 段数量，构建 BUNDLE 字符串——我们需要知道后面有几个才好拼 */
    int n_mline = 0;
    {
        const char *sp = in;
        while (sp < end) {
            const char *se = memchr(sp, '\n', (size_t)(end - sp));
            const char *se_nul = se ? se : end;
            size_t slen = (size_t)(se_nul - sp);
            if (slen >= 2 && sp[0] == 'm' && sp[1] == '=') ++n_mline;
            if (!se) break;
            sp = se + 1;
        }
    }
    /* 构建 session 级 a=group:BUNDLE 字符串："a=group:BUNDLE 0 1 ... \r\n" */
    char bundle_line[128];
    int bpos = snprintf(bundle_line, sizeof(bundle_line), "a=group:BUNDLE");
    for (int i = 0; i < n_mline && bpos > 0 && (size_t)bpos < sizeof(bundle_line) - 16; ++i) {
        bpos += snprintf(bundle_line + bpos, sizeof(bundle_line) - (size_t)bpos,
                         " %d", start_mid + i);
    }
    if (bpos > 0 && (size_t)bpos < sizeof(bundle_line) - 4)
        bpos += snprintf(bundle_line + bpos, sizeof(bundle_line) - (size_t)bpos, "\r\n");

    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = eol ? eol : end;
        size_t llen = (size_t)(line_end - p);
        int fix_rejected_video_pt = 0;  /*  提到外层作用域——在 m= 块内设置，块外复制时使用 */

        /*  在 session 级（还没遇到任何 m= 行）跳过 a=group: 和 a=sendrecv
         * sdp_build_webrtc_answer 会在第一个 m= 行前（media_idx==0）自己重建这俩行。
         * bridge_rewrite_sdp(dir=WS) 不剥 a=group:（attr_is_webrtc_only 只在 dir=PLAIN 时生效），
         * 如果这里不手动跳过就会导致输出 SDP 里 a=group:BUNDLE × 2 → 浏览器
         * setRemoteDescription 报 "duplicate group" → reject → 488 Not Acceptable Here。 */
        if (first_mline && llen >= 2 && p[0] == 'a' && p[1] == '=') {
            if ((llen >= 14 && memcmp(p, "a=group:BUNDLE", 14) == 0) ||
                (llen >= 13 && memcmp(p, "a=sendrecv\r\n", 12) == 0) ||
                (llen >= 11 && memcmp(p, "a=sendrecv", 10) == 0)) {
                p = eol ? eol + 1 : end;
                continue;
            }
        }

        if (llen >= 2 && p[0] == 'm' && p[1] == '=') {
            /* 新媒体段 —— 先处理上一段的尾巴 */
            if (!first_mline) {
                /* 上一段（非拒绝）：补 mid/rtcp-mux + ICE */
                if (!section_rejected) {
                    char mid_line[64], mux_line[32];
                    int ml = snprintf(mid_line, sizeof(mid_line),
                                      "a=mid:%d\r\n", start_mid + media_idx - 1);
                    int rl = snprintf(mux_line, sizeof(mux_line), "a=rtcp-mux\r\n");
                    if (ml > 0 && used + (size_t)ml < outsz) {
                        memcpy(out + used, mid_line, (size_t)ml); used += (size_t)ml;
                    }
                    if (rl > 0 && used + (size_t)rl < outsz) {
                        memcpy(out + used, mux_line, (size_t)rl); used += (size_t)rl;
                    }
                    /* ICE/DTLS 凭证（如果有） */
                    if (ice_extra && ice_extra_len > 0 &&
                        used + ice_extra_len < outsz) {
                        memcpy(out + used, ice_extra, ice_extra_len);
                        used += ice_extra_len;
                    }
                } else {
                    /* 上一段被拒：补 a=mid + rejected_extra（通常是 a=inactive）。
                     * 不补 ICE（rejected 段不参与 DTLS）、不补 rtcp-mux
                     * （没有实际 RTP 流，rtcp-mux 无意义）。
                     * 关键：a=mid 必须有，BUNDLE 组里列了这个 mid，
                     * Chrome 需要 a=mid 来匹配 transceiver → direction=inactive。 */
                    char mid_line[64];
                    int ml = snprintf(mid_line, sizeof(mid_line),
                                      "a=mid:%d\r\n", start_mid + media_idx - 1);
                    if (ml > 0 && used + (size_t)ml < outsz) {
                        memcpy(out + used, mid_line, (size_t)ml); used += (size_t)ml;
                    }
                    if (rejected_extra && rejected_extra_len > 0 &&
                        used + rejected_extra_len < outsz) {
                        memcpy(out + used, rejected_extra, rejected_extra_len);
                        used += rejected_extra_len;
                    }
                }
            }
            first_mline = 0;
            /*  检测本段是否被拒：m=<media> 0 <proto> ...
             *
             * 只对**明确声明的 rejected 段**生效：port=0 且确实想拒绝。
             * 关键：**video 段即使 port=0 也不判 rejected！** 因为：
             *   a) auto_offer 给 video 分配了 placeholder port（1 或 0），
             *      想表示"有 video codec 但还没分配 relay"，不是想 reject；
             *   b) bridge_rewrite_sdp 可能没处理到 video 段（PLAIN 模式只改 audio）；
             *   c) 浏览器看到 m=video 0 + a=inactive 会**直接丢弃 video 段**，
             *      answer 里不回 m=video 段 → 视频协商彻底失败。
             *
             * 所以 video 段保留原样（port 哪怕 0），让浏览器自己决定要不要协商。
             * 如果 rewrite 成功改了 video port → 正常 ICE/DTLS 注入 → 双向 video；
             * 如果 rewrite 没改 → port=0 但 fmt-list 正确 → 浏览器可能仍协商成功。 */
            section_rejected = 0;
            const char *mt_end = p + 2;
            while (mt_end < line_end && *mt_end != ' ') ++mt_end;
            const char *mt_name = p + 2;
            size_t mt_name_len = (size_t)(mt_end - mt_name);
            const char *ps = mt_end;
            while (ps < line_end && *ps == ' ') ++ps;

            /* 只有 audio 段的 port=0 才判 rejected。
             * video 段保留原样——哪怕 port=0 也让浏览器决定。 */
            if (mt_name_len == 5 && memcmp(mt_name, "audio", 5) == 0 &&
                ps < line_end && *ps == '0' &&
                (ps[1] == ' ' || ps[1] == '\r' || ps[1] == '\n')) {
                section_rejected = 1;
                llog(LOG_INFO, "dtls",
                     "ANSWER_MLINE_REJECTED: audio port=0 at_idx=%d", media_idx);
            }

            /*  REQ-MEDIA-VIDEO-002：rejected video m-line 必须带合法 PT 列表。
             * bridge_rewrite_sdp 对 port=0 清空了 tail_len（避免 PCMU PT=0），
             * 结果变成 m=video 0 UDP/TLS/RTP/SAVPF（无 PT）→ RFC 4566 非法。
             * 而且就算保留了 B 的 PT=0（PCMU 音频），video 段也不能用音频 PT。
             * 所以在复制 m= 行之前，对 rejected video 段整行替换为合法视频 PT 列表。
             * port=0 + a=inactive 已经表达拒绝语义，Chrome 不会真的解码。 */
            if (section_rejected && memcmp(p, "m=video ", 8) == 0)
                fix_rejected_video_pt = 1;

            /* 注入 session 级 BUNDLE（在第一个 m= 行之前） + a=sendrecv 强制双向
             * REQ-MEDIA-DIR-001：SIP PBX 的原始 offer 方向可能是 recvonly（"我只收"），
             * Chrome 作为 answerer 会被迫选 sendonly（只发不收）→ SBC 转过去的 SRTP
             * Chrome 不播放，形成单通。这里强制 a=sendrecv，B2BUA 必须双向音频。 */
            if (media_idx == 0) {
                char dir_line[32];
                int dl = snprintf(dir_line, sizeof(dir_line), "a=sendrecv\r\n");
                if (dl > 0 && used + (size_t)dl < outsz) {
                    memcpy(out + used, dir_line, (size_t)dl); used += (size_t)dl;
                }
                /*  会话级 a=ice-lite（RFC 8445 §2.5）：NSBC 只提供 host
                 *  candidate 并被动应答 Binding Request，属标准 ICE-Lite。 */
                static const char ICE_LITE_LINE[] = "a=ice-lite\r\n";
                if (!memmem(in, inlen, "a=ice-lite", 10) &&
                    used + sizeof(ICE_LITE_LINE) - 1 < outsz) {
                    memcpy(out + used, ICE_LITE_LINE, sizeof(ICE_LITE_LINE) - 1);
                    used += sizeof(ICE_LITE_LINE) - 1;
                }
                if (bpos > 0 && (size_t)bpos < outsz - used) {
                    memcpy(out + used, bundle_line, (size_t)bpos);
                    used += (size_t)bpos;
                }
            }
            ++media_idx;
        }
        /*  复制当前行——如果是 rejected video m-line 且 PT 需要修复，
         * 输出带合法 PT 列表的新行；否则原样复制。 */
        {
            static const char *VIDEO_REJECT_MLINE =
                "m=video 0 UDP/TLS/RTP/SAVPF "
                "102 103 104 107 108 109 114 115 116 117 39 40 98 99 100 101 118 119";
            const char *to_copy;
            size_t to_copy_len;
            if (fix_rejected_video_pt) {
                /* 新行必须包含行尾 \r\n 或 \n——但我们要先把原行的 \r\n 跳过去，
                 * 因为下面 memcpy 会覆盖。实际上这里更简单：输出新的完整 m= 行
                 * 带 \r\n，不复制原行。 */
                to_copy = VIDEO_REJECT_MLINE;
                to_copy_len = strlen(VIDEO_REJECT_MLINE);
            } else {
                to_copy = p;
                to_copy_len = llen;
            }
            if (used + to_copy_len + 1 >= outsz) return NSBC_NOSPC;
            memcpy(out + used, to_copy, to_copy_len);
            used += to_copy_len;
            if (fix_rejected_video_pt) {
                /* 手动加 \r\n（原行尾不管，后面 memmove 跳过它） */
                if (used + 2 >= outsz) return NSBC_NOSPC;
                out[used++] = '\r';
                out[used++] = '\n';
            } else {
                if (eol) { out[used] = '\n'; ++used; }
            }
        }

        p = eol ? eol + 1 : end;
    }
    /* 最后一段尾巴 */
    if (!first_mline) {
        if (!section_rejected) {
            char mid_line[64], mux_line[32];
            int ml = snprintf(mid_line, sizeof(mid_line),
                              "a=mid:%d\r\n", start_mid + media_idx - 1);
            int rl = snprintf(mux_line, sizeof(mux_line), "a=rtcp-mux\r\n");
            if (ml > 0 && used + (size_t)ml < outsz) {
                memcpy(out + used, mid_line, (size_t)ml); used += (size_t)ml;
            }
            if (rl > 0 && used + (size_t)rl < outsz) {
                memcpy(out + used, mux_line, (size_t)rl); used += (size_t)rl;
            }
            if (ice_extra && ice_extra_len > 0 && used + ice_extra_len < outsz) {
                memcpy(out + used, ice_extra, ice_extra_len);
                used += ice_extra_len;
            }
        } else {
            /* 最后一段被拒：同样补 a=mid + rejected_extra */
            char mid_line[64];
            int ml = snprintf(mid_line, sizeof(mid_line),
                              "a=mid:%d\r\n", start_mid + media_idx - 1);
            if (ml > 0 && used + (size_t)ml < outsz) {
                memcpy(out + used, mid_line, (size_t)ml); used += (size_t)ml;
            }
            if (rejected_extra && rejected_extra_len > 0 &&
                used + rejected_extra_len < outsz) {
                memcpy(out + used, rejected_extra, rejected_extra_len);
                used += rejected_extra_len;
            }
        }
    }
    if (used >= outsz) return NSBC_NOSPC;
    out[used] = '\0';
    return (int)used;
}

/*  RFC 8843(BUNDLE)/5761(rtcp-mux)：WebRTC 腿的多条 m= 段共用同一个传输
 *  端口（bridge_rewrite_sdp 在 dir=WS 且 video_port==0 时让 video 复用
 *  audio 端口）。共用端口必须在 answer 的每个未拒绝 m= 段显式声明
 *  a=rtcp-mux，否则对端按 RFC 3550 认为 RTCP 在 RTP 端口 + 1，SR/RR/PLI
 *  全部落空（视频定格、质量统计失效）。
 *  answer 骨架通常由 sdp_build_webrtc_answer 补齐；本函数是最终兜底：
 *  只在确实存在"两个非零端口相同"时工作，给缺少 a=rtcp-mux 的段补一行，
 *  已声明则不重复。返回新长度；0=未改动（调用方保留原长度）。 */
int sdp_ensure_rtcp_mux(char *buf, size_t cap, size_t len)
{
    if (!buf || len == 0 || len >= cap) return 0;
    /* 1) 是否存在非零端口复用 */
    uint16_t seen[8];
    int nseen = 0, shared = 0;
    const char *p = buf, *end = buf + len;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        size_t ll = (size_t)(le - p);
        if (ll >= 8 && p[0] == 'm' && p[1] == '=') {
            const char *q = p + 2;
            while (q < le && *q != ' ') ++q;
            while (q < le && *q == ' ') ++q;
            unsigned v = 0;
            while (q < le && *q >= '0' && *q <= '9')
                v = v * 10u + (unsigned)(*q++ - '0');
            if (v > 0 && v <= 65535u) {
                for (int i = 0; i < nseen; ++i)
                    if (seen[i] == (uint16_t)v) shared = 1;
                if (nseen < 8) seen[nseen++] = (uint16_t)v;
            }
        }
        p = eol ? eol + 1 : end;
    }
    if (!shared) return 0;

    /* 2) 逐段复制，段尾补 a=rtcp-mux（已有则不补） */
    static const char MUX[] = "a=rtcp-mux\r\n";
    const size_t mux_len = sizeof(MUX) - 1;
    char *nb = (char *)malloc(cap);
    if (!nb) return 0;
    size_t used = 0;
    int have_sect = 0, sect_port = 0, sect_mux = 0, overflow = 0;
    p = buf;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        size_t ll = (size_t)(le - p);
        size_t cl = ll;
        while (cl > 0 && p[cl - 1] == '\r') --cl;

        int flush_mux = 0;
        if (cl >= 8 && p[0] == 'm' && p[1] == '=') {
            if (have_sect && sect_port > 0 && !sect_mux) flush_mux = 1;
            const char *q = p + 2;
            while (q < p + cl && *q != ' ') ++q;
            while (q < p + cl && *q == ' ') ++q;
            unsigned v = 0;
            while (q < p + cl && *q >= '0' && *q <= '9')
                v = v * 10u + (unsigned)(*q++ - '0');
            sect_port = (int)v;
            sect_mux = 0;
            have_sect = 1;
        } else if (have_sect && cl >= 10 && memcmp(p, "a=rtcp-mux", 10) == 0) {
            sect_mux = 1;
        }
        if (flush_mux) {
            if (used + mux_len >= cap) { overflow = 1; break; }
            memcpy(nb + used, MUX, mux_len);
            used += mux_len;
        }
        if (used + ll >= cap) { overflow = 1; break; }
        memcpy(nb + used, p, ll);
        used += ll;
        if (eol) {
            if (used >= cap) { overflow = 1; break; }
            nb[used++] = '\n';
        }
        p = eol ? eol + 1 : end;
    }
    if (!overflow && have_sect && sect_port > 0 && !sect_mux) {
        /* 末行可能没有换行符（非标准但防御）：先补 CRLF 再落属性 */
        if (used > 0 && nb[used - 1] != '\n') {
            if (used + 2 >= cap) {
                overflow = 1;
            } else {
                nb[used++] = '\r';
                nb[used++] = '\n';
            }
        }
        if (!overflow) {
            if (used + mux_len < cap) {
                memcpy(nb + used, MUX, mux_len);
                used += mux_len;
            } else {
                overflow = 1;
            }
        }
    }
    if (overflow || used == 0 || used >= cap) {
        free(nb);
        return 0;
    }
    memcpy(buf, nb, used);
    buf[used] = '\0';
    free(nb);
    return (int)used;
}

/*  RFC 3264 段数对齐：answer 的 m= 段数必须等于 A 原始 offer 的段数。
 * offer_hook 会为 WebRTC B 追加 rejected video m-line（sdp_ensure_video_mline），
 * 浏览器 answer 把它原样回显 → answer 比 A 的 offer 多一段。
 * PJSIP pjmedia_sdp_neg 校验 offer/answer 段数不符 → EINVANSW
 * → MicroSIP ACK 200 OK 后 0ms 发 BYE。
 * 从第 (max_m+1) 个 m= 行行首截断：SBC 追加的段总在尾部，
 * 其后的属性行都属于该段，直接砍到缓冲区尾即可。 */
int sdp_truncate_mlines(char *sdp, size_t len, int max_m)
{
    if (!sdp || max_m <= 0) return (int)len;
    const char *p = sdp;
    const char *end = sdp + len;
    int cnt = 0;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        size_t ll = (size_t)(le - p);
        if (ll >= 2 && p[0] == 'm' && p[1] == '=') {
            ++cnt;
            if (cnt > max_m) {
                size_t keep = (size_t)(p - sdp);
                sdp[keep] = '\0';
                return (int)keep;
            }
        }
        p = eol ? eol + 1 : end;
    }
    return (int)len;
}

int bridge_rewrite_sdp(const char *in, size_t in_len, char *out,
                       size_t outsz, const char *ip, uint16_t rtp_port,
                       uint16_t video_port, mb_sdp_dir_t dir)
{
    if (!in || !out || !ip || outsz == 0)
        return NSBC_INVAL;
    size_t used = 0;
    const char *p = in;
    const char *end = in + in_len;
    uint16_t media_port = rtp_port;
    uint16_t sec_rtp_port = 0;  /* 当前 m= 段改写后的 RTP 端口（a=rtcp 占位改写用） */
    int media_idx = 0;
    /*  PLEN 方向：先算出 m=video 里最终保留 rtpmap 的 PT 集合，
     *  避免 fmt-list 保留全部 PT 而 rtpmap 只输出少数几条（非法 SDP）。 */
    uint8_t vpt_ok[128];
    if (dir == MB_SDP_PLAIN)
        sdp_plain_video_pt_set(in, in_len, vpt_ok);
    int in_video = 0;   /* 当前 m= 段是否 video（孤儿属性清理用） */

    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = eol ? eol : end;
        size_t llen = (size_t)(line_end - p);

        /*  FIX: 统一回剥行尾 \r。
         * 所有行（原样复制 / 改写）都不再自带 \r，
         * 由各自的 put_line("\r\n") 统一补回。
         * 消除混合行尾 (\n vs \r\n) 和双 \r 问题。 */
        while (llen > 0 && p[llen - 1] == '\r')
            --llen;

        const char *outp = p;
        size_t outlen = llen;
        char tmp[256];

        /* ---- 剥离行（ICE/DTLS/WebRTC-only/bandwidth）---- */
        if (dir != MB_SDP_ASIS && llen >= 2 && p[0] == 'a' && p[1] == '=' &&
            attr_is_ice_dtls(p, llen)) {
            p = eol ? eol + 1 : end;
            continue;
        }
        /* 方向门控剥离：a=rtcp: / a=X-nat: 只在 dir==WS 时剥。
         * 理由：rtcp-mux 是 WebRTC（WS）专属机制，a=rtcp: 与 rtcp-mux 语义冲突——
         * rtcp-mux 声明 RTCP 与 RTP 共用端口，a=rtcp: 又说 RTCP 在另一端口，浏览器拒。
         * 传统 SIP 端（PLAIN/ASIS）不认 rtcp-mux，必须保留 a=rtcp: 告诉 RTCP 端口，
         * 否则 Linphone/FreeSWITCH 等会因 offer 不完整而回 a=recvonly。 */
        if (dir == MB_SDP_WS && llen >= 2 && p[0] == 'a' && p[1] == '=' &&
            (memcmp(p, "a=rtcp:", 7) == 0 || memcmp(p, "a=X-nat:", 8) == 0)) {
            p = eol ? eol + 1 : end;
            continue;
        }
        /*  PLAIN：对外通告的 RTCP 地址必须是 SBC 自己的（本段 RTP 端口 + 1，
         *  RFC 3550 §11）。原实现只改写 a=rtcp:9 IN IP4 0.0.0.0 占位，对端
         *  SDP 里的真实值（如 a=rtcp:4017 IN IP4 112.64.68.154）会原样透传
         *  ——既把被叫真实地址泄漏给主叫（违反拓扑隐藏），又让主叫的
         *  RTCP/PLI/FIR 绕过 SBC 直连被叫，视频关键帧请求路径错乱。
         *  这里对 PLAIN 方向统一改写；端口/地址取当前 m= 段改写后的值。 */
        if (dir == MB_SDP_PLAIN && llen >= 7 &&
            memcmp(p, "a=rtcp:", 7) == 0 && sec_rtp_port != 0) {
            int n = snprintf(tmp, sizeof(tmp), "a=rtcp:%u IN IP4 %s",
                             (unsigned)(sec_rtp_port + 1u), ip);
            if (n > 0 && (size_t)n < sizeof(tmp)) {
                if (outp == p)
                    llog(LOG_INFO, "media",
                         "rewrite: a=rtcp -> %u IN IP4 %s (dir=PLAIN)",
                         (unsigned)(sec_rtp_port + 1u), ip);
                outp = tmp;
                outlen = (size_t)n;
            }
        }
        if (dir == MB_SDP_PLAIN && llen >= 2 && p[0] == 'a' && p[1] == '=' &&
            attr_is_webrtc_only(p, llen)) {
            p = eol ? eol + 1 : end;
            continue;
        }
        /*  孤儿属性清理（SKILL.md 红线 #2）：video 段里 PT 不在最终 fmt-list
         *  （vpt_ok 集合）的 a=rtpmap/a=fmtp/a=rtcp-fb 一律剥掉。
         *  根因：attr_is_webrtc_only() 按 codec name 剥 rtpmap（如 VP9 pt=98），
         *  plen_slim_fmt_list() 同步把该 PT 移出 fmt-list，但 a=fmtp:98
         *  profile-id=0 不含 apt= 而漏剥 → 留下孤儿 fmtp。
         *  安全性：slim 后的 fmt-list 是 vpt_ok 的子集，保留 PT 的 fmtp 不会被误剥；
         *  in_video 门控确保 audio 段 fmtp（110/126）不受影响。 */
        if (dir == MB_SDP_PLAIN && in_video && llen >= 7 &&
            p[0] == 'a' && p[1] == '=') {
            int opt = -1;
            if (llen >= 9 && memcmp(p, "a=rtpmap:", 9) == 0)
                opt = atoi(p + 9);
            else if (memcmp(p, "a=fmtp:", 7) == 0)
                opt = atoi(p + 7);
            else if (llen >= 10 && memcmp(p, "a=rtcp-fb:", 10) == 0)
                opt = atoi(p + 10);
            if (opt >= 0 && opt < 128 && !vpt_ok[opt]) {
                p = eol ? eol + 1 : end;
                continue;
            }
        }
        if (dir != MB_SDP_ASIS && llen >= 2 && p[0] == 'b' && p[1] == '=' &&
            line_is_bandwidth(p, llen)) {
            p = eol ? eol + 1 : end;
            continue;
        }

        /* ---- o= 行改写 ---- */
        if (dir != MB_SDP_ASIS && llen >= 2 && p[0] == 'o' && p[1] == '=') {
            const char *in_ip4 = memmem(p, llen, "IN IP4", 6);
            if (in_ip4) {
                const char *after_in_ip4 = in_ip4 + 6;
                const char *addr_ip = after_in_ip4;
                while (addr_ip < p + llen && *addr_ip == ' ')
                    ++addr_ip;
                const char *addr_end = addr_ip;
                while (addr_end < p + llen && *addr_end != ' ' && *addr_end != '\r')
                    ++addr_end;
                /* tail 只保留 addr 之后的非空白字符（通常为空） */
                size_t tail_len = 0;
                size_t head_len = (size_t)(after_in_ip4 - p);
                if (head_len + 1 + strlen(ip) + tail_len + 1 < sizeof(tmp)) {
                    char *tp = tmp;
                    memcpy(tp, p, head_len); tp += head_len;
                    *tp++ = ' ';
                    memcpy(tp, ip, strlen(ip)); tp += strlen(ip);
                    /* tail_len == 0 时不拷贝 */
                    *tp = '\0';
                    outp = tmp;
                    outlen = (size_t)(tp - tmp);
                }
            }
            /*  o= 行改写后 fall-through 到通用写入，
             * 通用路径现在统一补 \r\n，不再丢 \r */
        }

        /* ---- c= 行改写 ---- */
        if (media_port != 0 && llen >= 2 && p[0] == 'c' && p[1] == '=') {
            int n = snprintf(tmp, sizeof(tmp), "c=IN IP4 %s", ip);
            if (n > 0) {
                outp = tmp;
                outlen = (size_t)n;
            }
            /*  c= 行独立写入 + \r\n，不 fall-through */
            if (put_line(out, outsz, &used, outp, outlen) != NSBC_OK) {
                out[0] = '\0';
                return NSBC_NOSPC;
            }
            if (put_line(out, outsz, &used, "\r\n", 2) != NSBC_OK) {
                out[0] = '\0';
                return NSBC_NOSPC;
            }
            p = eol ? eol + 1 : end;
            continue;
        }

        /* ---- m= 行改写 ---- */
        if (llen >= 2 && p[0] == 'm' && p[1] == '=') {
            const char *mt = p + 2;
            const char *mt_end = mt;
            while (mt_end < p + llen && *mt_end != ' ') ++mt_end;
            in_video = (mt_end - mt == 5 && memcmp(mt, "video", 5) == 0);

            /* DEBUG: 每个 m= 段都打一条 */
            llog(LOG_INFO, "media",
                 "REWRITE_MLINE: type=%.*s media_idx=%d media_port=%u video_port=%u dir=%d",
                 (int)(mt_end - mt), mt, media_idx,
                 (unsigned)media_port, (unsigned)video_port, dir);

            /*  PLAIN 方向（发给硬 SIP 端）：
             *
             * 原始逻辑：跳过非 audio m-line + 后续属性行。
             * 原始意图：硬话机（CiscoSPA/PJMEDIA）不认识 m=video 段 → 400 Bad SDP。
             *
             * 但这个逻辑有致命 BUG：WebRTC originate 场景下，
             * a_ws=0（auto_offer 是 RTP/AVP 无 WebRTC 特征），
             * b_ws 还没判定（call_b_is_ws 可能返回 0），
             * dir 先被算成 PLAIN → video 段被删 → sdp_ensure_video_mline
             * 追加 port=0 占位 → 浏览器 answer 丢 video 段 → 协商彻底失败！
             *
             * 修复：**永远不跳过任何 m= 段！**
             *   - 硬话机遇到 m=video 段：大多数会忽略（RFC 3264 说 UA 可忽略未知媒体类型）
             *   - 真有硬话机 reject video 段：那也是边缘情况，比 WebRTC video 全灭优先级低
             *   - 所有 dir 都走统一 rewrite 流程 → video 段 port/proto/c= 都被正确改写 */
            if (dir == MB_SDP_PLAIN &&
                !(mt_end - mt == 5 && memcmp(mt, "audio", 5) == 0)) {
                /* 不再 skip！fall through 到下面的正常 m= 段改写逻辑！ */
            }
            const char *sp1 = mt_end;
            while (sp1 < p + llen && *sp1 == ' ') ++sp1;
            const char *port_start = sp1;
            const char *port_end = port_start;
            while (port_end < p + llen && *port_end >= '0' && *port_end <= '9')
                ++port_end;

            if (port_end > port_start) {
                uint32_t orig_port = 0;
                for (const char *q = port_start; q < port_end; ++q)
                    orig_port = orig_port * 10u + (uint32_t)(*q - '0');

                uint16_t this_port;
                if (!media_port) {
                    /* 没有 relay 要转发（BYPASS）→ 原样保留 orig_port */
                    this_port = (uint16_t)orig_port;
                    llog(LOG_INFO, "media",
                         "REWRITE_BRANCH[%d]: orig_port=%u media_port=0 → BYPASS keep port=%u",
                         media_idx, orig_port, this_port);
                } else if (orig_port == 0) {
                    /*  RFC 3264 语义：m=xxx 0 = 拒绝/关闭该媒体流
                     *   - answer 里 port=0 → 对端明确拒绝（如 MicroSIP 拒 video）
                     *   - offer 里 port=0 → hold 或关闭该媒体
                     *    必须保持原样，绝对不能改写成 relay 真实端口——
                     *     改写 = 硬启用被拒绝的媒体 → WebRTC setRemoteDescription
                     *     检测到 answer 声称启用但 offer ICE 不可达 → reject → BYE 立挂。
                     *   后续 this_port==0 分支（L2239+L2256）已正确处理：
                     *     - proto 保持原始（不做 WS/SAVPF 注入）
                     *     - tail 只保留第一个 fmt token */
                    this_port = 0;
                    llog(LOG_INFO, "media",
                         "REWRITE_BRANCH[%d]: orig_port=0 (media REJECTED/CLOSED) → keep port=0 (no rewrite)",
                         media_idx);
                } else {
                    /*  明文腿：video m-line 用独立的 video_port（专用 socket）。
                     *  WebRTC 腿（video_port==0）保持 BUNDLE 语义，所有 m-line
                     *  共用第一条 ICE/DTLS 传输的端口。
                     *  不能给明文腿 two m-lines 同端口——对端（linphone）会把
                     *  video 自行挪到 port+2，正好落到对侧 socket 上被当 SRTP
                     *  解密而全丢（音频正常、视频零流量）。 */
                    this_port = (uint16_t)media_port;
                    if (video_port != 0 &&
                        mt_end - mt == 5 && memcmp(mt, "video", 5) == 0)
                        this_port = video_port;
                    (void)media_idx;
                }
                /* 记录本段改写后的真实 RTP 端口 —— a=rtcp 占位改写要用。
                 * 覆盖上面三个分支（BYPASS 保留原端口 / port=0 拒绝 / relay 端口）。 */
                sec_rtp_port = this_port;

                const char *ps = port_end;
                while (ps < p + llen && *ps == ' ') ++ps;
                const char *pe = ps;
                while (pe < p + llen && *pe != ' ') ++pe;

                const char *proto_token;
                if (this_port == 0) {
                    /*  port=0 的 rejected m-line：保持原始 proto（如 RTP/AVP），
                     * 不做 WS/SAVPF 注入——对方明确说拒绝，不需要给它注入 DTLS 语义。 */
                    proto_token = (pe > ps) ? ps : "RTP/AVP";
                } else if (dir != MB_SDP_ASIS && pe > ps) {
                    proto_token = (dir == MB_SDP_WS)
                                     ? "UDP/TLS/RTP/SAVPF" : "RTP/AVP";
                } else if (pe > ps) {
                    proto_token = ps;
                } else {
                    proto_token = "RTP/AVP";
                }
                size_t proto_len = (proto_token == ps)
                                       ? (size_t)(pe - ps)
                                       : strlen(proto_token);

                size_t tail_len;
                const char *tail_src = pe;
                if (this_port == 0) {
                    /* rejected 段：保留第一个 fmt token */
                    const char *ts = pe;
                    while (ts < p + llen && *ts == ' ') ++ts;
                    const char *te = ts;
                    while (te < p + llen && *te != ' ' && *te != '\r') ++te;
                    if (te > ts) {
                        tail_len = (size_t)(te - pe);
                    } else {
                        tail_src = " 0";
                        tail_len = 2;
                    }
                } else {
                    /*  FIX: tail 不回剥 \r（已在循环开头统一回剥），
                     * 直接用 llen 边界计算 */
                    tail_len = (size_t)((p + llen) - pe);
                }

                int nh = snprintf(tmp, sizeof(tmp),
                                  "m=%.*s %u %.*s",
                                  (int)(mt_end - mt), mt,
                                  (unsigned)this_port,
                                  (int)proto_len, proto_token);
                if (nh > 0 && (size_t)nh + tail_len + 1 < sizeof(tmp)) {
                    memcpy(tmp + nh, tail_src, tail_len);
                    tmp[nh + tail_len] = '\0';

                    if (dir == MB_SDP_PLAIN && this_port != 0) {
                        llog(LOG_INFO, "media", "rewrite: PLEN slim_fmt IN: %s", tmp);
                        int slim = plen_slim_fmt_list(tmp, sizeof(tmp), vpt_ok);
                        if (slim > 0) {
                            outlen = (size_t)slim;
                            llog(LOG_INFO, "media", "rewrite: PLEN slim_fmt OK out=%s", tmp);
                        } else {
                            llog(LOG_WARN, "media", "rewrite: PLEN slim_fmt FAILED (rc=0), keeping original tail");
                            outlen = (size_t)nh + tail_len;
                        }
                    } else {
                        outlen = (size_t)nh + tail_len;
                    }
                    outp = tmp;

                    /* 防御性截断：防止 NUL 泄漏到输出 */
                    size_t actual_len = strlen(outp);
                    if (outlen > actual_len)
                        outlen = actual_len;

                    /* DEBUG: 每个 m= 段改写后的结果 */
                    llog(LOG_INFO, "media",
                         "REWRITE_MLINE_OUT: %.*s",
                         (int)outlen, outp);

                    if (used + outlen > outsz) break;
                    if (put_line(out, outsz, &used, outp, outlen) != NSBC_OK) {
                        out[0] = '\0';
                        return NSBC_NOSPC;
                    }
                    if (put_line(out, outsz, &used, "\r\n", 2) != NSBC_OK) {
                        out[0] = '\0';
                        return NSBC_NOSPC;
                    }
                    p = eol ? eol + 1 : end;
                    ++media_idx;
                    continue;
                }
            }
        }

        /* ---- 通用行写入（原样复制 / o= 改写 fall-through）---- */
        if (put_line(out, outsz, &used, outp, outlen) != NSBC_OK) {
            out[0] = '\0';
            return NSBC_NOSPC;
        }
        /*  FIX: 统一输出 \r\n。
         * 原代码 put_line(eol, 1) 只写 \n，导致改写行丢 \r。
         * 配合循环开头的 llen 回剥，原样复制行也不会双 \r。 */
        if (eol) {
            if (put_line(out, outsz, &used, "\r\n", 2) != NSBC_OK) {
                out[0] = '\0';
                return NSBC_NOSPC;
            }
        }
        p = eol ? eol + 1 : end;
    }

    if (used >= outsz) {
        out[0] = '\0';
        return NSBC_NOSPC;
    }
    out[used] = '\0';
    return (int)used;
}

/*  明文腿 H.264 fmtp 的 profile-level-id 必须描述本机编码器实际发出的码流
 *  （RFC 6184 §8.1：SDP 参数与码流不一致时，严格实现按 SDP 预置解码器）。
 *
 *  2026-11-28 更正：本地 x264（profile=baseline/level=3.1）实测输出的 SPS
 *  为 67 42 C0 1F，即 42C01F；x264 没有输出 42E01F 的开关
 *  （x264-params 不认 constrained-baseline），SDP 只能如实宣告 42c01f。
 *
 *  只在本机转码时调用（调用方 bridge_offer_hook() 判定 A 侧视频编码不是
 *  H264，B 若选 H264 必由本机 x264 产生）。透传腿的码流来自 A 侧源端，
 *  保留其 profile-level-id，不调用本函数。
 *
 *  只改 fmtp 中 "profile-level-id=" 后的 6 个十六进制字符（等长原地替换），
 *  packetization-mode 等其余参数与其它行一律不动；非 H.264 的 fmtp 不动。
 *  只处理 Baseline 系（profile_idc=0x42）：Main/High 等码流若是对端透传的，
 *  改 profile 反而会与真实码流不符，故不动。
 * 返回改写的 fmtp 行数（0=无需改动）。 */
#if 0  /* profile-level-id 强制对齐已废弃 */
#define NSBC_H264_LOCAL_PROFILE_ID "42c01f"

static int sdp_name_is(const char *s, size_t n, const char *want)
{
    size_t wl = strlen(want);
    if (n < wl) return 0;
    for (size_t i = 0; i < wl; ++i) {
        char a = s[i], b = want[i];
        if (a >= 'a' && a <= 'z') a = (char)(a - 'a' + 'A');
        if (b >= 'a' && b <= 'z') b = (char)(b - 'a' + 'A');
        if (a != b) return 0;
    }
    return 1;
}

static int sdp_align_h264_profile(char *sdp, size_t len)
{
    if (sdp == NULL || len == 0) return 0;
    uint8_t h264_pt[128];
    memset(h264_pt, 0, sizeof(h264_pt));

    /* 第 1 遍：a=rtpmap:<pt> H264/90000 → 标记 H.264 的 PT */
    size_t pos = 0;
    while (pos < len) {
        const char *nl = memchr(sdp + pos, '\n', len - pos);
        size_t line_end = nl ? (size_t)(nl - sdp) : len;
        size_t ll = line_end - pos;
        if (ll > 9 && memcmp(sdp + pos, "a=rtpmap:", 9) == 0) {
            const char *q = sdp + pos + 9;
            int pt = atoi(q);
            const char *sp = memchr(q, ' ', ll - 9);
            if (sp != NULL && pt >= 0 && pt < 128) {
                size_t navail = (size_t)(sdp + line_end - (sp + 1));
                if (sdp_name_is(sp + 1, navail, "H264") &&
                    (navail == 4 || sp[1 + 4] == '/'))
                    h264_pt[pt] = 1;
            }
        }
        if (nl == NULL) break;
        pos = line_end + 1;
    }

    /* 第 2 遍：a=fmtp:<pt> ... profile-level-id=XXXXXX → 换成编码器实际值 */
    int fixed = 0;
    pos = 0;
    while (pos < len) {
        const char *nl = memchr(sdp + pos, '\n', len - pos);
        size_t line_end = nl ? (size_t)(nl - sdp) : len;
        size_t ll = line_end - pos;
        if (ll > 7 && memcmp(sdp + pos, "a=fmtp:", 7) == 0) {
            int pt = atoi(sdp + pos + 7);
            if (pt >= 0 && pt < 128 && h264_pt[pt]) {
                char *key = memmem(sdp + pos, ll, "profile-level-id=", 17);
                if (key != NULL) {
                    char *val = key + 17;
                    size_t vavail = (size_t)(sdp + line_end - val);
                    int hex6 = (vavail >= 6);
                    for (int i = 0; hex6 && i < 6; ++i)
                        if (!isxdigit((unsigned char)val[i])) hex6 = 0;
                    if (hex6 && vavail > 6 &&
                        isxdigit((unsigned char)val[6]))
                        hex6 = 0;  /* 非标准的长值，不动 */
                    /* 只对齐 Baseline 系（profile_idc=0x42） */
                    if (hex6 && !(val[0] == '4' && val[1] == '2'))
                        hex6 = 0;
                    if (hex6 &&
                        memcmp(val, NSBC_H264_LOCAL_PROFILE_ID, 6) != 0) {
                        memcpy(val, NSBC_H264_LOCAL_PROFILE_ID, 6);
                        ++fixed;
                    }
                }
            }
        }
        if (nl == NULL) break;
        pos = line_end + 1;
    }
    return fixed;
}

#endif /* sdp_align_h264_profile block */

/* ------------------------------------------------------------------ */
/* 每腿独立 SDP 终结（第 1 项）                                          */
/* ------------------------------------------------------------------ */
/*  SBC 作为 B2BUA，对每条腿独立终结 SDP，而不是把一腿的 fmt-list 原样
 *  丢给另一腿：
 *   1) offer → B：在 A 的 m=audio fmt-list 尾部追加 SBC 注册表里
 *      "既能解码又能编码"的静态 PT（A 未提供的），让 B 有选择 SBC 支持
 *      codec 的机会（A=G729-only、B=PCMA-only 时转码才可能成立）；
 *   2) answer → A：只向 A 宣告定型后的 A 侧音频 codec 与 A 自己的
 *      telephone-event PT，绝不把 B 腿的 PT 泄漏给 A（否则 A 收到
 *      未 offer 过的 PT 会拒绝 SDP → 488/BYE）。
 *  视频：编码名与 PT 完全一致才保留；否则视频段 port=0 降级纯音频
 *  （视频转码尚未实现，不能伪造 PT）。BYPASS 完全不改写。 */
#define SDP_XC_MAXPT 32   /* 2026-11-24 从 16 提到 32：WebRTC m=video 可有 20+ 个 PT
                              (含 rtx/red/ulpfec 等冗余 codec)，sdp_xc_parse 截断到 16 会
                              把 VP9 PT=98 这类 codec 漏掉 → present 检查未命中 →
                              sdp_xc_add_offer_audio 追加一个新 PT=98（fmt-list 重复），
                              Linphone answer 里整条 m=video section 消失。 */

typedef struct {
    int found;      /* 是否存在该类型媒体段 */
    int port;       /* m= 端口（0=被拒绝） */
    int n;
    struct {
        int  pt;
        char enc[24];
        char rate[12];
        int  ch;
        char fmtp[512];  /* H.265 sprop-vps/sps/pps 较长，96 已不够 */
        int  te;    /* telephone-event */
    } c[SDP_XC_MAXPT];
} sdp_xc_mline_t;


void tok_copy(char *dst, size_t cap, sip_tok_t t)
{
    if (dst == NULL || cap == 0) return;
    size_t n = t.p ? t.len : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(dst, t.p, n);
    dst[n] = '\0';
}

/* 编码名归一化比较：忽略大小写与 '.'/'-'/'_'（G.722 == g722 等） */
static char xc_norm_ch(char c)
{
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    if (c == '.' || c == '-' || c == '_') return 0;
    return c;
}

static int xc_enc_eq(const char *a, const char *b)
{
    if (a == NULL || b == NULL) return 0;
    for (;;) {
        char ca = 0, cb = 0;
        while (*a && (ca = xc_norm_ch(*a)) == 0) ++a;
        while (*b && (cb = xc_norm_ch(*b)) == 0) ++b;
        if (ca != cb) return 0;
        if (ca == '\0') return 1;
        ++a;
        ++b;
    }
}

/* 解析指定类型的第一个媒体段（含 codecs 构建） */
static void sdp_xc_parse(const char *sdp, size_t len, sdp_mtype_t type,
                         sdp_xc_mline_t *out)
{
    memset(out, 0, sizeof(*out));
    if (sdp == NULL || len == 0) return;
    sdp_t s;
    memset(&s, 0, sizeof(s));
    if (sdp_parse(&s, sdp, len) != NSBC_OK) return;
    for (int i = 0; i < s.nmedia; ++i) {
        sdp_media_t *m = &s.media[i];
        if (m->type != type) continue;
        out->found = 1;
        out->port = m->port;
        if (!m->codecs_built)
            sdp_media_build_codecs(&s, m);
        for (int j = 0; j < m->ncodecs && out->n < SDP_XC_MAXPT; ++j) {
            sdp_codec_t *c = &m->codecs[j];
            int k = out->n++;
            out->c[k].pt = c->pt;
            tok_copy(out->c[k].enc, sizeof(out->c[k].enc), c->enc);
            tok_copy(out->c[k].rate, sizeof(out->c[k].rate), c->rate);
            out->c[k].ch = 0;
            if (c->channels.p && c->channels.len) {
                char tmp[8];
                tok_copy(tmp, sizeof(tmp), c->channels);
                out->c[k].ch = atoi(tmp);
            }
            tok_copy(out->c[k].fmtp, sizeof(out->c[k].fmtp), c->fmtp);
            out->c[k].te = c->telephone_event;
        }
        return;
    }
}

/* 视频 codec 名称 → id，只看名称与类别，不看本机有没有编解码器。
 *  两侧 codec 相同时是纯透传，SBC 不需要解码/编码（无 FFmpeg 构建同样要能
 *  协商视频）；若在这里按能力过滤，合法的 m=video 会被摘成 port=0，
 *  表现为对端完全没有视频。 */
static codec_id_t xc_video_cid_name(const char *enc)
{
    if (enc == NULL || enc[0] == '\0') return CODEC_NONE;
    size_t nlen = strlen(enc);
    const codec_ops_t *ops = codec_find_by_name_kind(enc, nlen, CODEC_KIND_VIDEO);
    if (ops == NULL) {
        /*  兜底：按名称查一次再校验类别。
         * 部分第三方 SDP 的 rtpmap 名与注册表 sdp_name 不完全一致（别名/大小写），
         * 且按 kind 查找会因 kind 未填而漏掉，这里补一条不限 kind 的查找。 */
        const codec_ops_t *o2 = codec_registry_find_name(enc, nlen);
        if (o2 && o2->kind == CODEC_KIND_VIDEO) ops = o2;
    }
    if (ops == NULL) return CODEC_NONE;
    if (ops->id != CODEC_H264 && ops->id != CODEC_VP9 &&
        ops->id != CODEC_VP8 && ops->id != CODEC_H265)
        return CODEC_NONE;
    return ops->id;
}

/* 视频 codec 是否可双向处理（能作为 video_xcode 转码的一端）。
 * 返回 CODEC_NONE 表示该编码名不能作为视频转码的一端。 */
static codec_id_t xc_video_cid(const char *enc)
{
    codec_id_t c = xc_video_cid_name(enc);
    if (c == CODEC_NONE) return CODEC_NONE;
    /* H.265：常见于“只透传 / 仅录制（H265→H264）”场景，只需要解码器；
     * 是否具备编码器由具体转码方向在 video_xcode_create 时决定并记录告警。 */
    if (c == CODEC_H265)
        return codec_can_decode(c) ? c : CODEC_NONE;
    if (!codec_can_decode(c) || !codec_can_encode(c))
        return CODEC_NONE;
    return c;
}


/* 从 SDP 的视频段里挑选第一个 SBC 可双向处理的 codec（H264/VP9）。 */
int sdp_video_select(const char *sdp, size_t len, sdp_vsel_t *out)
{
    if (out == NULL) return 0;
    memset(out, 0, sizeof(*out));
    sdp_xc_mline_t vm;
    sdp_xc_parse(sdp, len, SDP_M_VIDEO, &vm);
    if (!vm.found) return 0;
    out->port = vm.port;
    for (int i = 0; i < vm.n; ++i) {
        if (vm.c[i].te) continue;
        codec_id_t cid = xc_video_cid_name(vm.c[i].enc);
        if (cid == CODEC_NONE) continue;
        out->ok   = 1;
        out->pt   = vm.c[i].pt;
        out->cid  = cid;
        snprintf(out->enc, sizeof(out->enc), "%s", vm.c[i].enc);
        snprintf(out->rate, sizeof(out->rate), "%s",
                 vm.c[i].rate[0] ? vm.c[i].rate : "90000");
        snprintf(out->fmtp, sizeof(out->fmtp), "%s", vm.c[i].fmtp);
        return 1;
    }
    return 0;
}

/* 从 m= 行里定位 fmt-list 起点（跳过 "<type> <port> <proto>" 三个字段） */
static const char *xc_mline_fmt_start(const char *p, size_t cl)
{
    const char *end = p + cl;
    const char *q = p + 2;
    int field = 0;
    while (q < end && field < 3) {
        while (q < end && *q != ' ' && *q != '\t') ++q;
        if (q >= end) return end;
        ++field;
        while (q < end && (*q == ' ' || *q == '\t')) ++q;
    }
    return q;
}

/* 定位 m= 行的 port 字段 [start,end) */
static void xc_mline_port_span(const char *p, size_t cl,
                               const char **ps, const char **pe)
{
    const char *end = p + cl;
    const char *q = p + 2;
    while (q < end && *q != ' ' && *q != '\t') ++q;   /* type */
    while (q < end && (*q == ' ' || *q == '\t')) ++q;
    *ps = q;
    while (q < end && *q >= '0' && *q <= '9') ++q;
    *pe = q;
}

/* offer → B：追加 SBC 可双向处理的静态音频 PT，以及视频 H264/VP9 动态 PT。
 * 视频两侧 codec 不同时由 video_xcode 转码（VP9↔H264）。
 * 返回追加个数（0=未改动，缓冲区不动）。 */
int sdp_xc_add_offer_audio(char *sdp, size_t *lenp, size_t cap)
{
    if (sdp == NULL || lenp == NULL || *lenp == 0) return 0;
    size_t len = *lenp;
    sdp_xc_mline_t am, vm;
    sdp_xc_parse(sdp, len, SDP_M_AUDIO, &am);
    sdp_xc_parse(sdp, len, SDP_M_VIDEO, &vm);

    int add_pt[SDP_XC_MAXPT];
    int nadd = 0;
    /*  只追加 RFC 3551 静态音频 PT 的保守白名单，且必须在 registry 中
     *  "可解码 + 可编码"。不扫全静态区间——避免把 G722/16000 之类
     *  SDP 时钟与采样率不一致的 codec 强塞给对端。
     *
     *  ★ 顺序与取舍很关键：PCMA 优先，且 PCMA 可用时不再追加 PCMU。
     *  典型故障（2026-11-22 实测）：offer 尾部是 "0 8" 时，Chrome 对
     *  G.711 的偏好会选 PCMU(0)；而本仓库 WebRTC 页的 codec 白名单只保留
     *  PCMA 并据此改写"信令里的 answer"→ 信令宣告 8(PCMA)、实际媒体却是
     *  0(PCMU)。SBC 按 PCMA 建的转码器永远不命中，未协商的 PT=0 被原样
     *  转发给 G729 对端 → 对方完全静音（本端却能听到对方）。
     *  只给 PCMA 可从源头消除这个二义性：所有 G.711 端点都支持 PCMA。 */
    static const int cand[] = { 8 /* PCMA */, 18 /* G729 */, 0 /* PCMU */ };
    int have_pcma = 0;
    if (am.found && am.port > 0) {
        for (size_t ci = 0; ci < sizeof(cand) / sizeof(cand[0]); ++ci) {
            int pt = cand[ci];
            const codec_ops_t *ops = codec_find_by_pt_kind(pt, CODEC_KIND_AUDIO);
            if (!ops) continue;
            if (!codec_can_decode(ops->id) || !codec_can_encode(ops->id))
                continue;
            /*  PCMA 已可协商 → 不再给对端 PCMU，避免它选到 0。 */
            if (pt == 0 && have_pcma) continue;
            int present = 0;
            for (int j = 0; j < am.n; ++j) {
                if (am.c[j].pt == pt ||
                    xc_enc_eq(am.c[j].enc, ops->name) ||
                    (ops->sdp_name && xc_enc_eq(am.c[j].enc, ops->sdp_name))) {
                    present = 1;
                    break;
                }
            }
            if (pt == 8) have_pcma = 1;
            if (!present)
                add_pt[nadd++] = pt;
        }
    }

    /* 视频候选：H264 / VP9（video_xcode 支持的两个方向） */
    int add_vpt[4];
    codec_id_t add_vcid[4];
    int nvadd = 0;
    if (vm.found && vm.port > 0) {
        /* 扫原始 m=video 行所有 PT token（跳过 "m=video <port> <proto>" 后），
         * 构建全量 used PT 位图，弥补 vm.c[] 截断（SDP_XC_MAXPT 上限）的漏洞。
         * 这是 present 命中 + PT used 检查的主数据源。 */
        int video_used[128] = {0};  /* PT 范围 0..127 */
        const char *scan = sdp;
        int safety1 = 0;
        while (scan < sdp + len && safety1++ < 4096) {
            if ((size_t)(sdp + len - scan) >= 5 &&
                memcmp(scan, "m=vid", 5) == 0) break;  /* 找到第一个 m=video  */
            scan = memchr(scan, '\n', (size_t)(sdp + len - scan));
            if (!scan) break;
            ++scan;
        }
        if (scan && (size_t)(sdp + len - scan) >= 5) {
            /* scan 指向 "m=video ..." 行 */
            const char *lend = memchr(scan, '\n', (size_t)(sdp + len - scan));
            if (!lend) lend = sdp + len;
            const char *tok = scan;
            /* 跳过前三个 token: "m=video", port, proto */
            for (int skip = 0; skip < 3; ++skip) {
                const char *sp = memchr(tok, ' ', (size_t)(lend - tok));
                if (!sp) break;
                tok = sp + 1;
            }
            /* 扫剩余的 PT token，全部标记 used（只读解析，不修改 const sdp 缓冲） */
            int safety2 = 0;
            while (tok < lend && safety2++ < 128) {
                while (tok < lend && (*tok == ' ' || *tok == '\r' || *tok == '\n')) ++tok;
                if (tok >= lend) break;
                const char *next = tok;
                while (next < lend && *next != ' ' && *next != '\r' && *next != '\n') ++next;
                if (next == tok) break;  /* 零长度 token → 死循环保护 */
                int pt_val = 0;
                const char *dig = tok;
                while (dig < next && *dig >= '0' && *dig <= '9') {
                    if (pt_val < 1000) pt_val = pt_val * 10 + (*dig - '0');
                    ++dig;
                }
                if (dig == next && pt_val >= 0 && pt_val < 128) video_used[pt_val] = 1;
                tok = next;
            }
        }
        char vubuf[256] = ""; size_t vubp = 0;
        for (int j = 0; j < 128 && vubp < 250; j++)
            if (video_used[j])
                vubp += snprintf(vubuf + vubp, sizeof(vubuf) - vubp,
                                 "%s%d", vubp ? "," : "", j);
        llog(LOG_INFO, "media", "sdp_xc_add: vm.n=%d vm.port=%d video_used=[%s]",
             vm.n, vm.port, vubuf);

        static const codec_id_t vcand[] = { CODEC_H264, CODEC_VP8, CODEC_VP9 };
        for (size_t ci = 0; ci < sizeof(vcand) / sizeof(vcand[0]); ++ci) {
            const codec_ops_t *ops = codec_registry_find(vcand[ci]);
            if (!ops || ops->kind != CODEC_KIND_VIDEO) continue;
            if (!codec_can_decode(ops->id) || !codec_can_encode(ops->id))
                continue;
            int present = 0;
            for (int j = 0; j < vm.n; ++j) {
                if (xc_enc_eq(vm.c[j].enc, ops->name) ||
                    (ops->sdp_name && xc_enc_eq(vm.c[j].enc, ops->sdp_name))) {
                    present = 1;
                    break;
                }
            }
            llog(LOG_INFO, "media", "sdp_xc_add: vcand[%zu] id=%d name='%s' present=%d",
                 ci, (int)ops->id, ops->name ? ops->name : "(null)", present);
            if (present) continue;

            /* 选一个未使用的动态 PT（96..127），用 video_used 全量位图 */
            int pt = -1;
            for (int cand_pt = CODEC_PT_DYN_MIN; cand_pt <= 127; ++cand_pt) {
                if (video_used[cand_pt]) continue;
                int dup = 0;
                for (int j = 0; j < nvadd; ++j) if (add_vpt[j] == cand_pt) dup = 1;
                for (int j = 0; j < am.n; ++j) if (am.c[j].pt == cand_pt) dup = 1;
                if (!dup) { pt = cand_pt; break; }
            }
            if (pt < 0) break;
            llog(LOG_INFO, "media", "sdp_xc_add: append video codec id=%d name='%s' pt=%d",
                 (int)ops->id, ops->name, pt);
            video_used[pt] = 1;
            add_vcid[nvadd] = ops->id;
            add_vpt[nvadd++] = pt;
        }
    }

    if (nadd == 0 && nvadd == 0) return 0;
    llog(LOG_INFO, "media", "sdp_xc_add_offer_audio: ENTER nadd=%d nvadd=%d len=%zu",
         nadd, nvadd, len);

    char *nb = (char *)malloc(cap + 1);
    if (nb == NULL) return 0;
    size_t used = 0;
    const char *p = sdp, *end = sdp + len;
    int overflow = 0;
    int loop_safety = 0;
    /*  追加的 a=rtpmap/a=fmtp 必须落到媒体段末尾，不能紧跟 m= 行。
     *  RFC 4566 的媒体描述顺序是 m= → i= → c= → b= → k= → a=，
     *  紧跟 m= 输出会得到 "m=audio .../a=rtpmap:18/c=IN IP4 ..." 的非法
     *  顺序（2026-11-24 实测：Linphone/belle-sip 只认 c= 之前的属性，
     *  于是只回 PT=18、video 段整个消失，且因远端地址解析失败而不发 RTP）。
     *  这里先缓存，遇到下一个 m= 或 SDP 结束再输出。 */
    char pend[2048];
    size_t pendl = 0;
    while (p < end && loop_safety++ < 65536) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        size_t ll = (size_t)(le - p);
        size_t cl = ll;
        while (cl > 0 && p[cl - 1] == '\r') --cl;
        const int is_m = (cl >= 2 && p[0] == 'm' && p[1] == '=');
        const int is_audio_m =
            is_m && cl >= 8 && memcmp(p + 2, "audio", 5) == 0 &&
            (p[7] == ' ' || p[7] == '\t');
        const int is_video_m =
            is_m && cl >= 8 && memcmp(p + 2, "video", 5) == 0 &&
            (p[7] == ' ' || p[7] == '\t');

        /* 段尾冲刷：上一个媒体段的追加属性在这里落盘 */
        if (is_m && pendl > 0) {
            if (put_line(nb, cap, &used, pend, pendl) != NSBC_OK) {
                overflow = 1;
                break;
            }
            pendl = 0;
        }

        if (is_audio_m && nadd > 0) {
            /* parse + 去重 + 重建 fmt-list；严格检查 snprintf 截断，防止 size_t 无符号下溢写 */
            char rebuilt[1024]; size_t rb = 0;
            int first_tok = 1;
            const char *tok = p, *line_end = p + cl;
            for (int skip = 0; skip < 3 && tok < line_end; ++skip) {
                while (tok < line_end && *tok == ' ') ++tok;
                if (tok >= line_end) break;
                const char *next = tok;
                while (next < line_end && *next != ' ') ++next;
                if (!first_tok) {
                    int n = snprintf(rebuilt + rb, sizeof(rebuilt) - rb, " ");
                    if (n < 0 || (size_t)n >= sizeof(rebuilt) - rb) { overflow = 1; break; }
                    rb += (size_t)n;
                }
                int n = snprintf(rebuilt + rb, sizeof(rebuilt) - rb, "%.*s",
                                 (int)(next - tok), tok);
                if (n < 0 || (size_t)n >= sizeof(rebuilt) - rb) { overflow = 1; break; }
                rb += (size_t)n;
                tok = next;
                first_tok = 0;
            }
            int seen[128] = {0};
            int safety3 = 0;
            while (!overflow && tok < line_end && safety3++ < 128) {
                while (tok < line_end && (*tok == ' ' || *tok == '\r' || *tok == '\n')) ++tok;
                if (tok >= line_end) break;
                const char *next = tok;
                while (next < line_end && *next != ' ' && *next != '\r' && *next != '\n') ++next;
                if (next == tok) break;
                int pv = 0;
                const char *dig = tok;
                while (dig < next && *dig >= '0' && *dig <= '9') {
                    if (pv < 1000) pv = pv * 10 + (*dig - '0');
                    ++dig;
                }
                if (dig == next && pv >= 0 && pv < 128 && !seen[pv]) {
                    seen[pv] = 1;
                    int n = snprintf(rebuilt + rb, sizeof(rebuilt) - rb, " %d", pv);
                    if (n < 0 || (size_t)n >= sizeof(rebuilt) - rb) { overflow = 1; break; }
                    rb += (size_t)n;
                }
                tok = next;
            }
            for (int i = 0; !overflow && i < nadd; ++i) {
                if (seen[add_pt[i]]) continue;
                seen[add_pt[i]] = 1;
                int n = snprintf(rebuilt + rb, sizeof(rebuilt) - rb, " %d", add_pt[i]);
                if (n < 0 || (size_t)n >= sizeof(rebuilt) - rb) { overflow = 1; break; }
                rb += (size_t)n;
            }
            if (overflow) break;
            rebuilt[rb] = '\0';
            if (put_line(nb, cap, &used, rebuilt, rb) != NSBC_OK) {
                overflow = 1;
                break;
            }
            if (overflow) break;
            if (put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                overflow = 1;
                break;
            }
            /* 在段内补 rtpmap（追加格式项必须有 rtpmap，否则对端无法识别）。
             * 先缓存到 pend，等本段 c=/a= 行输出完，下一个 m= 前再写。 */
            for (int i = 0; i < nadd; ++i) {
                const codec_ops_t *ops =
                    codec_find_by_pt_kind(add_pt[i], CODEC_KIND_AUDIO);
                if (!ops) continue;
                const char *nm = ops->sdp_name ? ops->sdp_name : ops->name;
                /* G.722 等：SDP 时钟率必须用 RTP 时钟率（8000），
                 * 不能用 PCM 采样率（16000），否则写出非标准 G722/16000 */
                int rate = codec_rtp_clock_rate(ops);
                int an = snprintf(pend + pendl, sizeof(pend) - pendl,
                                  "a=rtpmap:%d %s/%d\r\n",
                                  add_pt[i], nm, rate);
                if (an <= 0 || (size_t)an >= sizeof(pend) - pendl) {
                    overflow = 1;
                    break;
                }
                pendl += (size_t)an;
            }
            if (overflow) break;
            p = eol ? eol + 1 : end;
            continue;
        }

        if (is_video_m && nvadd > 0) {
            /* 重建 video fmt-list：保持 offer 原始 PT 顺序
             * （RFC 3264 §6.1 answerer 选第一个自己支持的 codec）。
             * 历史上曾强制 H264 排第一以规避 VP8 转码问题，但 VP8→VP8
             * 直通（video_xcode_create 在 src==dst 时返回 NULL）本身无问题，
             * 强制重排反而导致 H264 被选中时 x264 encoder 输出 profile 与
             * 对端 answer 不一致、甚至被严格解码器拒绝。追加的 PT 统一
             * 放到末尾。绝对不允许重复 PT。 */
            char rebuilt[1024]; size_t rb = 0;
            int first_tok = 1;
            const char *tok = p, *line_end = p + cl;
            /* 1. 先复制前三个 token（m=video、port、proto）不去重；检查截断防下溢 */
            for (int skip = 0; skip < 3 && tok < line_end; ++skip) {
                while (tok < line_end && *tok == ' ') ++tok;
                if (tok >= line_end) break;
                const char *next = tok;
                while (next < line_end && *next != ' ') ++next;
                if (!first_tok) {
                    int n = snprintf(rebuilt + rb, sizeof(rebuilt) - rb, " ");
                    if (n < 0 || (size_t)n >= sizeof(rebuilt) - rb) { overflow = 1; break; }
                    rb += (size_t)n;
                }
                int n = snprintf(rebuilt + rb, sizeof(rebuilt) - rb, "%.*s",
                                 (int)(next - tok), tok);
                if (n < 0 || (size_t)n >= sizeof(rebuilt) - rb) { overflow = 1; break; }
                rb += (size_t)n;
                tok = next;
                first_tok = 0;
            }
            /* 2. 收集所有原始 fmt PT，保持原顺序 + seen[] 去重（只读解析） */
            int seen2[128] = {0};
            int safety4 = 0;
            while (!overflow && tok < line_end && safety4++ < 128) {
                while (tok < line_end && (*tok == ' ' || *tok == '\r' || *tok == '\n')) ++tok;
                if (tok >= line_end) break;
                const char *next = tok;
                while (next < line_end && *next != ' ' && *next != '\r' && *next != '\n') ++next;
                if (next == tok) break;
                int pv = 0;
                const char *dig = tok;
                while (dig < next && *dig >= '0' && *dig <= '9') {
                    if (pv < 1000) pv = pv * 10 + (*dig - '0');
                    ++dig;
                }
                if (dig == next && pv >= 0 && pv < 128 && !seen2[pv]) {
                    seen2[pv] = 1;
                    int n = snprintf(rebuilt + rb, sizeof(rebuilt) - rb, " %d", pv);
                    if (n < 0 || (size_t)n >= sizeof(rebuilt) - rb) { overflow = 1; break; }
                    rb += (size_t)n;
                }
                tok = next;
            }
            /* 3. 追加 add_vpt 里未出现的 */
            for (int i = 0; !overflow && i < nvadd; ++i) {
                if (seen2[add_vpt[i]]) continue;  /* 原始 fmt-list 里已经有了，跳过 */
                seen2[add_vpt[i]] = 1;
                int n = snprintf(rebuilt + rb, sizeof(rebuilt) - rb, " %d", add_vpt[i]);
                if (n < 0 || (size_t)n >= sizeof(rebuilt) - rb) { overflow = 1; break; }
                rb += (size_t)n;
            }
            if (overflow) break;
            rebuilt[rb] = '\0';
            if (put_line(nb, cap, &used, rebuilt, rb) != NSBC_OK) {
                overflow = 1;
                break;
            }
            if (overflow) break;
            if (put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                overflow = 1;
                break;
            }
            for (int i = 0; i < nvadd; ++i) {
                /* 编码名以注册表为准（H264 / H265 / VP8 / VP9） */
                const codec_ops_t *vops = codec_registry_find(add_vcid[i]);
                const char *nm = "H264";
                if (vops) {
                    if (vops->sdp_name && vops->sdp_name[0])
                        nm = vops->sdp_name;
                    else if (vops->name[0])
                        nm = vops->name;
                }
                char abuf[768];
                int an = snprintf(abuf, sizeof(abuf), "a=rtpmap:%d %s/90000",
                                  add_vpt[i], nm);
                an = (an > 0 && (size_t)an < sizeof(abuf)) ? an : -1;
                if (an < 0) {
                    overflow = 1;
                    break;
                }
                int pn = snprintf(pend + pendl, sizeof(pend) - pendl,
                                  "%s\r\n", abuf);
                if (pn <= 0 || (size_t)pn >= sizeof(pend) - pendl) {
                    overflow = 1;
                    break;
                }
                pendl += (size_t)pn;
                /* fmtp 由 codec 元数据提供（desc->default_fmtp）：
                 *   H.264 packetization-mode/profile-level-id
                 *   H.265 sprop-max-don-diff=0;sprop-vps/sps/pps
                 *   VP8/VP9 为空 → 不输出 fmtp */
                const char *xf =
                    (vops && vops->default_fmtp && vops->default_fmtp[0])
                        ? vops->default_fmtp : NULL;
                if (!xf && add_vcid[i] == CODEC_H264)
                    /* 与 av_codec.c default_fmtp 保持一致（含 level-asymmetry-allowed=1） */
                    xf = "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42c01f";
                if (xf) {
                    an = snprintf(abuf, sizeof(abuf), "a=fmtp:%d %s",
                                  add_vpt[i], xf);
                    if (an <= 0 || (size_t)an >= sizeof(abuf)) {
                        overflow = 1;
                        break;
                    }
                    pn = snprintf(pend + pendl, sizeof(pend) - pendl,
                                  "%s\r\n", abuf);
                    if (pn <= 0 || (size_t)pn >= sizeof(pend) - pendl) {
                        overflow = 1;
                        break;
                    }
                    pendl += (size_t)pn;
                }
            }
            if (overflow) break;
            p = eol ? eol + 1 : end;
            continue;
        }

        if (put_line(nb, cap, &used, p, ll) != NSBC_OK) {
            overflow = 1;
            break;
        }
        if (eol && put_line(nb, cap, &used, "\n", 1) != NSBC_OK) {
            overflow = 1;
            break;
        }
        p = eol ? eol + 1 : end;
    }
    /* SDP 结束时冲刷最后一段的追加属性 */
    if (!overflow && pendl > 0 &&
        put_line(nb, cap, &used, pend, pendl) != NSBC_OK)
        overflow = 1;
    if (overflow || used >= cap) {
        free(nb);
        return 0;
    }
    nb[used] = '\0';
    memcpy(sdp, nb, used);
    sdp[used] = '\0';
    *lenp = used;
    free(nb);
    return nadd + nvadd;
}

/* ==================================================================
 * BUNDLE 内 PT 去重（RFC 9143 §7）—— REQ-MEDIA-BUNDLE-PT-001
 * ==================================================================
 *  明文腿的 SDP 里 PT 号作用域是**单个 m= 段**，多段可以复用同一个号：
 *  Linphone 类软电话常见 audio 96=AMR / 97=AMR-WB，video 又用 96=H264。
 *  这份 offer 一旦被套进 WebRTC 的 a=group:BUNDLE + 单一 relay 端口，
 *  PT 就变成整个 BUNDLE 组共享 → 同一个 96 既是 AMR 又是 H264，
 *  RFC 9143 §7 要求 "payload types MUST be unique across bundled m= lines"。
 *  严格实现（Chrome / JsSIP）解析失败 → setRemoteDescription 抛错 →
 *  对 INVITE 回 488 Not Acceptable Here（现场：SIP→WebRTC 必失败）。
 *
 *  策略：按 m= 段顺序扫描，把与"前面段"编码名不同的动态 PT 重新分配到
 *  BUNDLE 内空闲号，并同步改写该段的 m= fmt-list / a=rtpmap /
 *  a=fmtp / a=rtcp-fb。**无冲突时返回 0 且完全不触碰 out**，
 *  因此对所有已正常工作的场景（WebRTC↔WebRTC、WebRTC→明文）零影响。
 *  成功返回写出的新长度。
 */
int sdp_xc_bundle_dedup_pt(const char *in, size_t inlen, char *out, size_t outsz)
{
    enum { XC_MAXSEC = 6, XC_MAXFMT = 24 };
    struct xc_sec { int n; int pt[XC_MAXFMT]; char enc[XC_MAXFMT][24]; };
    struct xc_sec secs[XC_MAXSEC];
    int remap[128], remap_sec[128];
    size_t used = 0;
    const char *p, *end;
    int sec = -1;

#define XC_APP(s_, l_)                                                       \
    do {                                                                     \
        size_t xl_ = (l_);                                                   \
        if (used + xl_ >= outsz) return 0;                                    \
        memcpy(out + used, (s_), xl_);                                        \
        used += xl_;                                                          \
    } while (0)

    if (!in || !inlen || !out || outsz == 0) return 0;
    memset(secs, 0, sizeof(secs));
    for (int i = 0; i < 128; ++i) { remap[i] = -1; remap_sec[i] = -1; }

    /* ---------- Pass 1：收集每段 fmt 列表 + rtpmap 编码名 ---------- */
    p = in; end = in + inlen;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        size_t ll = (size_t)(le - p);
        if (ll >= 2 && p[0] == 'm' && p[1] == '=') {
            ++sec;
            if (sec >= XC_MAXSEC) return 0;   /* 段数超预期：放弃改写，保持原样 */
            const char *t = p;
            for (int skip = 0; skip < 3 && t < le; ++skip) {
                const char *sp = memchr(t, ' ', (size_t)(le - t));
                if (!sp) { t = le; break; }
                t = sp + 1;
            }
            int guard = 0;
            while (t < le && guard++ < XC_MAXFMT) {
                while (t < le && (*t == ' ' || *t == '\r' || *t == '\n')) ++t;
                if (t >= le) break;
                const char *nx = t;
                while (nx < le && *nx != ' ' && *nx != '\r' && *nx != '\n') ++nx;
                if (nx == t) break;
                int v = 0; const char *d = t;
                while (d < nx && *d >= '0' && *d <= '9') {
                    if (v < 1000) v = v * 10 + (*d - '0');
                    ++d;
                }
                if (d == nx && v >= 0 && v < 128)
                    secs[sec].pt[secs[sec].n++] = v;
                t = nx;
            }
        } else if (sec >= 0 && ll > 9 && memcmp(p, "a=rtpmap:", 9) == 0) {
            const char *t = p + 9;
            int v = 0; const char *d = t;
            while (d < le && *d >= '0' && *d <= '9') {
                if (v < 1000) v = v * 10 + (*d - '0');
                ++d;
            }
            if (d > t && d < le && *d == ' ') {
                const char *e = d + 1;
                while (e < le && *e != '/' && *e != ' ' && *e != '\r' && *e != '\n') ++e;
                size_t el = (size_t)(e - (d + 1));
                if (el > 0 && el < 24) {
                    for (int k = 0; k < secs[sec].n; ++k) {
                        if (secs[sec].pt[k] == v) {
                            memcpy(secs[sec].enc[k], d + 1, el);
                            secs[sec].enc[k][el] = '\0';
                            break;
                        }
                    }
                }
            }
        }
        p = eol ? eol + 1 : end;
    }
    if (sec < 1) return 0;   /* 单段 SDP 不存在段间 PT 冲突 */

    /* ---------- 冲突判定 + 重新分配 ---------- */
    int need_any = 0;
    for (int s = 1; s < sec + 1; ++s) {
        for (int i = 0; i < secs[s].n; ++i) {
            int pt = secs[s].pt[i];
            if (pt < 96 || secs[s].enc[i][0] == '\0') continue;  /* 只重编动态 PT */
            if (remap[pt] >= 0) continue;
            for (int q = 0; q < s; ++q) {
                int hit = 0, same_enc = 0;
                for (int j = 0; j < secs[q].n; ++j) {
                    if (secs[q].pt[j] != pt) continue;
                    hit = 1;
                    if (secs[q].enc[j][0] &&
                        xc_enc_eq(secs[q].enc[j], secs[s].enc[i]))
                        same_enc = 1;
                    break;
                }
                if (!hit || same_enc) continue;
                /* 分配一个 BUNDLE 内完全没被占用的动态 PT */
                int np = -1;
                for (int cand = 96; cand <= 127 && np < 0; ++cand) {
                    int busy = 0;
                    for (int ss = 0; ss < sec + 1 && !busy; ++ss)
                        for (int k = 0; k < secs[ss].n; ++k)
                            if (secs[ss].pt[k] == cand) { busy = 1; break; }
                    for (int k = 0; k < 128 && !busy; ++k)
                        if (remap[k] == cand) busy = 1;
                    if (!busy) np = cand;
                }
                if (np < 0) return 0;   /* 没有空号：放弃改写，保持原样 */
                llog(LOG_INFO, "media",
                     "BUNDLE_PT_DEDUP: sec=%d %s pt=%d → %d（与前段冲突）",
                     s, secs[s].enc[i], pt, np);
                remap[pt] = np;
                remap_sec[pt] = s;
                need_any = 1;
                break;
            }
        }
    }
    if (!need_any) return 0;

    /* ---------- Pass 2：改写 m= fmt-list 与 rtpmap/fmtp/rtcp-fb ---------- */
    p = in; sec = -1;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        size_t ll = (size_t)(le - p);
        int is_m = (ll >= 2 && p[0] == 'm' && p[1] == '=');
        if (is_m) ++sec;

        /* 本行是否含需要改写的 PT */
        int line_remap = 0, pt_v = -1;
        size_t pfx = 0;
        if (is_m) {
            for (int k = 0; k < 128; ++k)
                if (remap[k] >= 0 && remap_sec[k] == sec) { line_remap = 1; break; }
        } else if (sec >= 0 && ll > 7) {
            if (ll > 9 && memcmp(p, "a=rtpmap:", 9) == 0) pfx = 9;
            else if (memcmp(p, "a=fmtp:", 7) == 0) pfx = 7;
            else if (ll > 10 && memcmp(p, "a=rtcp-fb:", 10) == 0) pfx = 10;
            if (pfx) {
                const char *t = p + pfx, *d = t;
                int v = 0;
                while (d < le && *d >= '0' && *d <= '9') {
                    if (v < 1000) v = v * 10 + (*d - '0');
                    ++d;
                }
                if (d > t && (d >= le || *d == ' ')) {
                    pt_v = v;
                    if (v >= 0 && v < 128 && remap[v] >= 0 && remap_sec[v] == sec)
                        line_remap = 1;
                }
            }
        }

        if (!line_remap) {
            XC_APP(p, ll);
            if (eol) XC_APP("\n", 1);
            p = eol ? eol + 1 : end;
            continue;
        }

        if (is_m) {
            /* 前三个 token（m=<type> <port> <proto>）原样，其余按 remap 重写 */
            const char *t = p;
            for (int skip = 0; skip < 3 && t < le; ++skip) {
                const char *sp = memchr(t, ' ', (size_t)(le - t));
                if (!sp) { t = le; break; }
                t = sp + 1;
            }
            XC_APP(p, (size_t)(t - p));
            int first = 1;
            while (t < le) {
                const char *nx = t;
                while (nx < le && *nx != ' ' && *nx != '\r' && *nx != '\n') ++nx;
                if (nx == t) break;
                if (!first) XC_APP(" ", 1);
                int v = 0, isnum = 1;
                for (const char *c = t; c < nx; ++c) {
                    if (*c < '0' || *c > '9') { isnum = 0; break; }
                    if (v < 1000) v = v * 10 + (*c - '0');
                }
                if (isnum && v < 128 && remap[v] >= 0 && remap_sec[v] == sec) {
                    char nb2[8];
                    int n2 = snprintf(nb2, sizeof(nb2), "%d", remap[v]);
                    if (n2 > 0) XC_APP(nb2, (size_t)n2);
                } else {
                    XC_APP(t, (size_t)(nx - t));
                }
                first = 0;
                t = nx;
                while (t < le && *t == ' ') ++t;
                if (t < le && (*t == '\r' || *t == '\n')) break;
            }
            XC_APP(t, (size_t)(le - t));   /* 尾随 "\r" */
        } else {
            char nb2[8];
            int n2 = snprintf(nb2, sizeof(nb2), "%d", remap[pt_v]);
            XC_APP(p, pfx);
            if (n2 > 0) XC_APP(nb2, (size_t)n2);
            {
                const char *d = p + pfx;
                while (d < le && *d >= '0' && *d <= '9') ++d;
                XC_APP(d, (size_t)(le - d));   /* " <enc>/<rate>" 或 " <fmtp>" */
            }
        }
        if (eol) XC_APP("\n", 1);
        p = eol ? eol + 1 : end;
    }

#undef XC_APP
    out[used] = '\0';
    return (int)used;
}

/* ==================================================================
 * answer 媒体段方向终结（REQ-MEDIA-DIR-002）
 * ==================================================================
 *  B2BUA 每条腿的 SDP 必须独立终结：SBC 自身的媒体能力恒为 sendrecv，
 *  回给对端的方向只能由"该对端 offer 声明的方向"决定，绝不能继承另一条腿
 *  （B 腿）answer 里的方向属性。
 *  现场故障：Linphone 的 200 OK 在 m=video 里写 a=recvonly（只收不发），
 *  该行被原样透传进回给 Chrome 的 answer → Chrome 的 video transceiver
 *  退化成 sendonly：1000 只发不收、不产生远端 video track（控制台只有
 *  ONTRACK: audio），也永远不会发出 PLI/关键帧请求。
 *  这里按 RFC 3264 §6.1 取交集重算（answer 方向以 SBC 视角表达）：
 *    offer sendrecv/未声明 → a=sendrecv
 *    offer recvonly        → a=sendonly
 *    offer sendonly        → a=recvonly
 *    offer inactive        → a=inactive
 *  端口为 0 的拒绝段统一 a=inactive。
 *  返回改写后的长度；失败返回原长度，ans 内容保持不变。
 */
static const char *sdp_dir_attr(sdp_dir_t d)
{
    switch (d) {
    case SDP_DIR_SENDONLY: return "a=sendonly";
    case SDP_DIR_RECVONLY: return "a=recvonly";
    case SDP_DIR_INACTIVE: return "a=inactive";
    default:               return "a=sendrecv";
    }
}

/* 应答方向 = 对端 offer 方向 ∩ SBC(sendrecv) */
static sdp_dir_t sdp_answer_dir(sdp_dir_t offer_dir)
{
    switch (offer_dir) {
    case SDP_DIR_RECVONLY: return SDP_DIR_SENDONLY;
    case SDP_DIR_SENDONLY: return SDP_DIR_RECVONLY;
    case SDP_DIR_INACTIVE: return SDP_DIR_INACTIVE;
    default:               return SDP_DIR_SENDRECV;
    }
}

/* 写出本段的方向属性，并记录偏移（供 a=inactive 回溯改写） */
static int sdp_put_dir_line(char *nb, size_t cap, size_t *used,
                            size_t *dir_off, sdp_dir_t d)
{
    char db[24];
    int dn = snprintf(db, sizeof(db), "%s\r\n", sdp_dir_attr(d));
    if (dn <= 0 || (size_t)dn >= sizeof(db)) return NSBC_ERR;
    size_t off = *used;
    if (put_line(nb, cap, used, db, (size_t)dn) != NSBC_OK) return NSBC_ERR;
    if (dir_off) *dir_off = off;
    return NSBC_OK;
}

size_t sdp_answer_fix_directions(char *ans, size_t len, size_t cap,
                                        const char *offer, size_t offer_len)
{
    if (!ans || len == 0 || len > cap || !offer || offer_len == 0) return len;

    sdp_t os;
    memset(&os, 0, sizeof(os));
    if (sdp_parse(&os, offer, offer_len) != NSBC_OK) return len;

    char *nb = (char *)malloc(cap + 1);
    if (nb == NULL) return len;

    size_t used = 0;
    int seen[SDP_M_IMAGE + 1];
    memset(seen, 0, sizeof(seen));
    int sect_fix = 0;    /* 1=当前段是 audio/video，需要重算方向 */
    int dir_pending = 0; /* 1=方向待写（放到本段 c= 之后，保持 RFC 4566 字段顺序） */
    sdp_dir_t pending_dir = SDP_DIR_SENDRECV;
    size_t dir_off = 0;  /* 本段已写入方向属性的偏移（用于 a=inactive 回溯修正） */
    int failed = 0;      /* 1=缓冲溢出/写失败，整段放弃 */

    const char *p = ans, *end = ans + len;
    while (p < end && !failed) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        size_t ll = (size_t)(le - p);
        size_t cl = ll;
        while (cl > 0 && p[cl - 1] == '\r') --cl;
        const int is_m = (cl >= 2 && p[0] == 'm' && p[1] == '=');
        const int is_c = (cl >= 2 && p[0] == 'c' && p[1] == '=');
        const int is_a = (cl >= 2 && p[0] == 'a' && p[1] == '=');
        const int is_dir = (cl == 10 &&
                            (memcmp(p, "a=sendrecv", 10) == 0 ||
                             memcmp(p, "a=sendonly", 10) == 0 ||
                             memcmp(p, "a=recvonly", 10) == 0 ||
                             memcmp(p, "a=inactive", 10) == 0));

        if (is_m) {
            /* 上一段没有 c= 行时在这里补写方向 */
            if (dir_pending) {
                if (sdp_put_dir_line(nb, cap, &used, &dir_off, pending_dir)
                    != NSBC_OK) {
                    failed = 1;
                    break;
                }
                dir_pending = 0;
            }
            int t = -1;
            if (cl >= 8 && memcmp(p + 2, "audio", 5) == 0)
                t = (int)SDP_M_AUDIO;
            else if (cl >= 8 && memcmp(p + 2, "video", 5) == 0)
                t = (int)SDP_M_VIDEO;
            sect_fix = (t >= 0);

            /* 原样写出 m= 行 */
            if (put_line(nb, cap, &used, p, ll) != NSBC_OK ||
                (eol && put_line(nb, cap, &used, "\n", 1) != NSBC_OK)) {
                failed = 1;
                break;
            }
            if (!sect_fix) {   /* 非 audio/video 段：方向原样保留 */
                p = eol ? eol + 1 : end;
                continue;
            }

            int port_zero = 0;
            {
                const char *ps = NULL, *pe = NULL;
                xc_mline_port_span(p, cl, &ps, &pe);
                if (ps && pe && pe > ps && *ps == '0') port_zero = 1;
            }
            /* 按媒体类型 + 出现序号匹配 offer 的对应段 */
            sdp_dir_t od = SDP_DIR_SENDRECV;
            {
                int occ = seen[t]++;
                for (int i = 0; i < os.nmedia; ++i) {
                    if ((int)os.media[i].type != t) continue;
                    if (occ-- > 0) continue;
                    od = sdp_media_effective_dir(&os, &os.media[i]);
                    break;
                }
            }
            pending_dir = port_zero ? SDP_DIR_INACTIVE : sdp_answer_dir(od);
            dir_pending = 1;
            p = eol ? eol + 1 : end;
            continue;
        }

        /* 媒体段内原有的方向属性一律丢弃（由本函数重算的结果取代） */
        if (sect_fix && is_a && is_dir) {
            if (dir_pending) {
                /*  B 腿在 answer 里声明 a=inactive（呼叫建立即 hold / 拒绝媒体），
                 *  这是有语义的状态，不能被 sendrecv 覆盖掉。 */
                if (cl == 10 && memcmp(p, "a=inactive", 10) == 0)
                    pending_dir = SDP_DIR_INACTIVE;
            } else if (cl == 10 && memcmp(p, "a=inactive", 10) == 0 &&
                       dir_off + 12 <= used) {
                /* 方向属性都是 12 字节，原位改写 */
                memcpy(nb + dir_off, "a=inactive\r\n", 12);
            }
            p = eol ? eol + 1 : end;
            continue;
        }

        if (put_line(nb, cap, &used, p, ll) != NSBC_OK ||
            (eol && put_line(nb, cap, &used, "\n", 1) != NSBC_OK)) {
            failed = 1;
            break;
        }
        /* 方向属性放在本段 c= 行之后（RFC 4566 字段顺序 m=,i=,c=,b=,k=,a=） */
        if (sect_fix && dir_pending && is_c) {
            if (sdp_put_dir_line(nb, cap, &used, &dir_off, pending_dir)
                != NSBC_OK) {
                failed = 1;
                break;
            }
            dir_pending = 0;
        }
        p = eol ? eol + 1 : end;
    }

    /* 段尾（最后一段没有 c= 行）补写方向 */
    if (!failed && dir_pending) {
        if (sdp_put_dir_line(nb, cap, &used, &dir_off, pending_dir) != NSBC_OK)
            failed = 1;
    }

    if (failed || used >= cap) {
        free(nb);
        return len;
    }
    memcpy(ans, nb, used);
    ans[used] = '\0';
    free(nb);
    return used;
}

/*  REQ-MEDIA-SSRC-004（JSEP / SKILL.md §4.2）：向 WebRTC 腿的 answer 里每个
 *  未拒绝的 audio m= 段末尾补 a=ssrc:<ssrc> cname:<cname>。
 *  追加位置在该段其它所有 a= 之后（§1.1：追加属性写在段末，绝不插到 c= 前）。
 *  段内已存在同 SSRC 的 a=ssrc 则不重复注入。
 *  成功返回新长度；任何失败返回原长度（缓冲区不动）。 */
size_t mb__sdp_answer_add_media_ssrc(char *ans, size_t len, size_t cap,
                                     const char *media, uint32_t ssrc)
{
    if (ans == NULL || media == NULL || media[0] == '\0' || ssrc == 0 ||
        len == 0 || len >= cap)
        return len;
    const size_t mlen = strlen(media);
    char line[80];
    int ll = snprintf(line, sizeof(line), "a=ssrc:%u cname:nsbc%08x\r\n",
                      (unsigned)ssrc, (unsigned)ssrc);
    if (ll <= 0 || (size_t)ll >= sizeof(line))
        return len;

    char *nb = (char *)malloc(cap + 1);
    if (nb == NULL)
        return len;

    size_t used = 0;
    int in_media = 0, dup = 0;
    const char *p = ans, *end = ans + len;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        size_t cl = (size_t)(le - p);
        size_t tl = cl;
        if (tl > 0 && p[tl - 1] == '\r') --tl;

        if (tl >= 2 && p[0] == 'm' && p[1] == '=') {
            /* 上一段结束：若它是目标媒体类型的有效段且未重复声明，追加在段末 */
            if (in_media && !dup) {
                if (used + (size_t)ll >= cap) { free(nb); return len; }
                memcpy(nb + used, line, (size_t)ll);
                used += (size_t)ll;
            }
            in_media = 0;
            dup = 0;
            /* 只处理未拒绝（port != 0）的目标媒体段 */
            if (tl >= 2 + mlen && memcmp(p + 2, media, mlen) == 0 &&
                (tl == 2 + mlen || p[2 + mlen] == ' ')) {
                const char *ps = NULL, *pe = NULL;
                xc_mline_port_span(p, tl, &ps, &pe);
                int port = 0;
                if (ps && pe && pe > ps && (size_t)(pe - ps) < 12) {
                    char pb[12];
                    size_t pl = (size_t)(pe - ps);
                    memcpy(pb, ps, pl);
                    pb[pl] = '\0';
                    port = atoi(pb);
                }
                in_media = (port != 0);
            }
        } else if (in_media && tl > 7 && memcmp(p, "a=ssrc:", 7) == 0) {
            unsigned v = 0;
            const char *q = p + 7;
            while (q < p + tl && *q >= '0' && *q <= '9') {
                v = v * 10u + (unsigned)(*q - '0');
                ++q;
            }
            if (v == ssrc)
                dup = 1;
        }

        if (used + cl + (eol ? 1u : 0u) >= cap) { free(nb); return len; }
        memcpy(nb + used, p, cl);
        used += cl;
        if (eol) {
            nb[used++] = '\n';
            p = eol + 1;
        } else {
            p = end;
        }
    }
    /* SDP 末尾的目标媒体段（后面没有下一个 m=）同样追加 */
    if (in_media && !dup) {
        /* 兜底：SDP 末行若没有以换行结束，先补 CRLF，避免与新属性粘连 */
        if (used > 0 && nb[used - 1] != '\n') {
            if (used + 2 >= cap) { free(nb); return len; }
            nb[used++] = '\r';
            nb[used++] = '\n';
        }
        if (used + (size_t)ll >= cap) { free(nb); return len; }
        memcpy(nb + used, line, (size_t)ll);
        used += (size_t)ll;
    }
    if (used >= cap) { free(nb); return len; }

    memcpy(ans, nb, used);
    ans[used] = '\0';
    free(nb);
    return used;
}

size_t sdp_answer_add_ssrc(char *ans, size_t len, size_t cap,
                                  uint32_t ssrc)
{
    return mb__sdp_answer_add_media_ssrc(ans, len, cap, "audio", ssrc);
}

/* answer → A：只保留 A 侧选定的音频 codec + A 的 telephone-event。
 * 失败/不适用返回 0（缓冲区不动）。 */
int sdp_xc_answer_for_a(char *ans, size_t *lenp, size_t cap,
                               const char *a_offer, size_t a_off_len,
                               int a_pt)
{
    if (ans == NULL || lenp == NULL || a_offer == NULL || a_pt < 0)
        return 0;
    size_t len = *lenp;
    sdp_xc_mline_t aa, av, ba, bv;
    sdp_xc_parse(a_offer, a_off_len, SDP_M_AUDIO, &aa);
    sdp_xc_parse(a_offer, a_off_len, SDP_M_VIDEO, &av);
    sdp_xc_parse(ans, len, SDP_M_AUDIO, &ba);
    sdp_xc_parse(ans, len, SDP_M_VIDEO, &bv);
    if (!aa.found || !ba.found || ba.port == 0) return 0;

    /* A 侧 a_pt 的 rtpmap 元数据（重建 answer 属性用） */
    const char *aenc = NULL, *arate = NULL, *afmtp = NULL;
    int ach = 0, a_te = 0;
    for (int i = 0; i < aa.n; ++i) {
        if (aa.c[i].te && a_te == 0 && aa.c[i].pt > 0)
            a_te = aa.c[i].pt;
        if (aa.c[i].pt == a_pt) {
            aenc = aa.c[i].enc;
            arate = aa.c[i].rate;
            ach = aa.c[i].ch;
            afmtp = aa.c[i].fmtp;
        }
    }
    if (aenc == NULL || aenc[0] == '\0') return 0;  /* 无 rtpmap 无法重建 */

    /* 视频逐腿终结：
     *   - 两侧都有 SBC 可双向处理的视频 codec（H264/VP9）→ 回给 offer 侧
     *     的视频段只保留 offer 侧选定 codec（对侧由 video_xcode 转码）；
     *   - 否则 port=0 降级纯音频（绝不伪造 PT）。 */
    int vport_zero = 0;
    int v_rewrite = 0;
    int a_vidx = -1;
    if (av.found && bv.found && bv.port > 0) {
        codec_id_t a_cid = CODEC_NONE, b_cid = CODEC_NONE;
        const char *a_enc = NULL, *b_enc = NULL;
        for (int i = 0; i < av.n; ++i) {
            if (av.c[i].te) continue;
            a_cid = xc_video_cid_name(av.c[i].enc);
            if (a_cid != CODEC_NONE) {
                a_vidx = i;
                a_enc = av.c[i].enc;
                break;
            }
        }
        for (int i = 0; i < bv.n; ++i) {
            if (bv.c[i].te) continue;
            codec_id_t c = xc_video_cid_name(bv.c[i].enc);
            if (c != CODEC_NONE) {
                b_cid = c;
                b_enc = bv.c[i].enc;
                break;
            }
        }
        if (a_cid != CODEC_NONE && b_cid != CODEC_NONE) {
            /*  两侧同一 codec = 纯透传，本机不需要编解码器（无 FFmpeg 构建
             *  也必须保留视频段）；只有两侧 codec 不同才依赖 video_xcode
             *  的双向编解码能力，缺能力时才降级成纯音频。 */
            if (a_cid == b_cid) {
                v_rewrite = 1;
            } else if (xc_video_cid(a_enc) != CODEC_NONE &&
                       xc_video_cid(b_enc) != CODEC_NONE) {
                v_rewrite = 1;
            } else {
                vport_zero = 1;
            }
        } else {
            vport_zero = 1;
        }
        if (vport_zero) {
            llog(LOG_WARN, "media",
                 "sdp_xc_answer_for_a: video rejected — A[found=%d port=%d "
                 "n=%d cid=%d enc=%s] B[found=%d port=%d n=%d cid=%d enc=%s]",
                 av.found, av.port, av.n, (int)a_cid, a_enc ? a_enc : "-",
                 bv.found, bv.port, bv.n, (int)b_cid, b_enc ? b_enc : "-");
        }
    } else {
        llog(LOG_INFO, "media",
             "sdp_xc_answer_for_a: no video section A[found=%d port=%d] "
             "B[found=%d port=%d]",
             av.found, av.port, bv.found, bv.port);
    }

    char *nb = (char *)malloc(cap + 1);
    if (nb == NULL) return 0;
    size_t used = 0;
    const char *p = ans, *end = ans + len;
    int overflow = 0, sect_audio = 0, sect_video = 0;
    int in_media = 0;
    /*  183 的形状是"会话级 c= + 媒体段内没有 c="，Linphone 接受并正常收发。
     *  200 OK 的会话级 c= 被写在了 t=0 0 之后（RFC 4566 会话字段顺序是
     *  v o s i u e p c b t r z k a，c= 必须在 t= 之前），Linphone 判定
     *  answer SDP 非法 → ACK 后同毫秒 BYE。这里统一成 183 的形状：会话级
     *  c= 提前到 t= 之前，段内与之一致的 c= 去掉。 */
    char cinip[64] = {0};
    int has_sess_c = 0;   /* 1=已由本函数写出会话级 c= */
    {
        const char *q = ans, *qe = ans + len;
        while (q < qe) {
            const char *nl = memchr(q, '\n', (size_t)(qe - q));
            const char *le2 = nl ? nl : qe;
            if ((size_t)(le2 - q) > 9 && q[0] == 'c' && q[1] == '=' &&
                memcmp(q, "c=IN IP4 ", 9) == 0) {
                const char *v = q + 9, *ve = le2;
                while (ve > v && (ve[-1] == '\r' || ve[-1] == ' ')) --ve;
                if ((size_t)(ve - v) < sizeof(cinip)) {
                    memcpy(cinip, v, (size_t)(ve - v));
                    cinip[ve - v] = '\0';
                }
                break;
            }
            q = nl ? nl + 1 : qe;
        }
    }
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *le = eol ? eol : end;
        size_t ll = (size_t)(le - p);
        size_t cl = ll;
        while (cl > 0 && p[cl - 1] == '\r') --cl;
        const int is_m = (cl >= 2 && p[0] == 'm' && p[1] == '=');
        int mtype = -1;                    /* 0=audio 1=video */
        if (is_m) {
            if (cl >= 8 && memcmp(p + 2, "audio", 5) == 0)
                mtype = 0;
            else if (cl >= 8 && memcmp(p + 2, "video", 5) == 0)
                mtype = 1;
            sect_audio = (mtype == 0);
            sect_video = (mtype == 1);
            in_media = 1;
            /* 兜底：SDP 里没有 t= 行时，退化为在首个 m= 之前补会话级 c= */
            if (!has_sess_c && cinip[0]) {
                char cbuf[96];
                int cn = snprintf(cbuf, sizeof(cbuf),
                                  "c=IN IP4 %s\r\n", cinip);
                if (cn <= 0 || (size_t)cn >= sizeof(cbuf) ||
                    put_line(nb, cap, &used, cbuf, (size_t)cn) != NSBC_OK) {
                    overflow = 1;
                    break;
                }
                has_sess_c = 1;
            }
        }

        if (sect_audio && is_m) {
            /* 音频 m= 行：替换整个 fmt-list 为 A 选定 PT（+ TE） */
            const char *fs = xc_mline_fmt_start(p, cl);
            if (put_line(nb, cap, &used, p, (size_t)(fs - p)) != NSBC_OK) {
                overflow = 1;
                break;
            }
            char tmp[32];
            int tn = snprintf(tmp, sizeof(tmp), "%d", a_pt);
            if (tn <= 0 || (size_t)tn >= sizeof(tmp) ||
                put_line(nb, cap, &used, tmp, (size_t)tn) != NSBC_OK) {
                overflow = 1;
                break;
            }
            if (a_te > 0 && a_te != a_pt) {
                tn = snprintf(tmp, sizeof(tmp), " %d", a_te);
                if (tn <= 0 || (size_t)tn >= sizeof(tmp) ||
                    put_line(nb, cap, &used, tmp, (size_t)tn) != NSBC_OK) {
                    overflow = 1;
                    break;
                }
            }
            if (put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                overflow = 1;
                break;
            }
            /* 紧随 m= 行重建 rtpmap / fmtp —— 原 B 腿载荷属性在下方被丢弃 */
            char abuf[192];
            int an = snprintf(abuf, sizeof(abuf), "a=rtpmap:%d %s/%s%s",
                              a_pt, aenc, (arate && arate[0]) ? arate : "8000",
                              (ach > 1) ? "/2" : "");
            if (an <= 0 || (size_t)an >= sizeof(abuf) ||
                put_line(nb, cap, &used, abuf, (size_t)an) != NSBC_OK ||
                put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                overflow = 1;
                break;
            }
            if (afmtp && afmtp[0]) {
                /* 协商阶段把 fmtp 交给 codec（AMR octet-align / Opus bitrate 等），
                 * codec 未实现协商器时原样透传 */
                char nfmt[192];
                const codec_ops_t *fo = codec_find_by_name_kind(
                    aenc, aenc ? strlen(aenc) : 0, CODEC_KIND_AUDIO);
                codec_id_t fcid = fo ? fo->id : pt_to_codec(a_pt);
                int fn = 0;
                nfmt[0] = '\0';
                int frc = codec_fmtp_negotiate(fcid, afmtp, NULL,
                                              nfmt, sizeof(nfmt));
                if (frc != NSBC_OK) {
                    /* 协商器明确拒绝（如 AMR octet-align=0）或该 codec 未注册：
                     * 绝不把被拒的远端 afmtp 照抄进 answer，判不适用返回 0 交上层回退 */
                    overflow = 1;
                    break;
                }
                if (nfmt[0] == '\0') {
                    size_t fl = strlen(afmtp);
                    if (fl >= sizeof(nfmt)) fl = sizeof(nfmt) - 1;
                    memcpy(nfmt, afmtp, fl);
                    nfmt[fl] = '\0';
                }
                fn = snprintf(abuf, sizeof(abuf), "a=fmtp:%d %s", a_pt, nfmt);
                if (fn <= 0 || (size_t)fn >= sizeof(abuf) ||
                    put_line(nb, cap, &used, abuf, (size_t)fn) != NSBC_OK ||
                    put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                    overflow = 1;
                    break;
                }
            }
            if (a_te > 0) {
                const char *terate = "8000";
                const char *tefmtp = NULL;
                for (int i = 0; i < aa.n; ++i) {
                    if (aa.c[i].pt == a_te) {
                        if (aa.c[i].rate[0]) terate = aa.c[i].rate;
                        tefmtp = aa.c[i].fmtp;
                        break;
                    }
                }
                an = snprintf(abuf, sizeof(abuf),
                              "a=rtpmap:%d telephone-event/%s", a_te, terate);
                if (an <= 0 || (size_t)an >= sizeof(abuf) ||
                    put_line(nb, cap, &used, abuf, (size_t)an) != NSBC_OK ||
                    put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                    overflow = 1;
                    break;
                }
                if (tefmtp && tefmtp[0]) {
                    an = snprintf(abuf, sizeof(abuf), "a=fmtp:%d %s",
                                  a_te, tefmtp);
                    if (an <= 0 || (size_t)an >= sizeof(abuf) ||
                        put_line(nb, cap, &used, abuf, (size_t)an) != NSBC_OK ||
                        put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                        overflow = 1;
                        break;
                    }
                }
            }
            p = eol ? eol + 1 : end;
            continue;
        }

        if (sect_audio && !is_m && cl >= 2 && p[0] == 'a' && p[1] == '=') {
            /* 丢弃 B 腿的载荷相关属性，避免与 A 的 PT 冲突 */
            if ((cl >= 9 && memcmp(p, "a=rtpmap:", 9) == 0) ||
                (cl >= 7 && memcmp(p, "a=fmtp:", 7) == 0) ||
                (cl >= 10 && memcmp(p, "a=rtcp-fb:", 10) == 0)) {
                p = eol ? eol + 1 : end;
                continue;
            }
        }

        if (sect_video && is_m && v_rewrite) {
            /* 视频 m= 行：保留对侧端口/proto，fmt-list 收敛到 offer 侧选定 PT，
             * 紧随其后重建 rtpmap/fmtp（原对侧载荷属性在下方被丢弃）。 */
            const char *fs = xc_mline_fmt_start(p, cl);
            size_t pre = (size_t)(fs - p);
            /* fs 已跳过 proto 后的空白；若前缀最后一个字符已是空白，
             * 追加 PT 时不能再加前导空格，否则会出现 "RTP/AVP  96"
             * 这类双空格，严格 SDP 解析器会判为无效 fmt-list。 */
            int sp = (pre > 0 && (p[pre - 1] == ' ' || p[pre - 1] == '\t'));
            char tmp[32];
            char abuf[768];
            int tn = snprintf(tmp, sizeof(tmp), sp ? "%d" : " %d",
                              av.c[a_vidx].pt);
            if (put_line(nb, cap, &used, p, pre) != NSBC_OK ||
                tn <= 0 || (size_t)tn >= sizeof(tmp) ||
                put_line(nb, cap, &used, tmp, (size_t)tn) != NSBC_OK ||
                put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                overflow = 1;
                break;
            }
            int an = snprintf(abuf, sizeof(abuf), "a=rtpmap:%d %s/%s",
                              av.c[a_vidx].pt, av.c[a_vidx].enc,
                              av.c[a_vidx].rate[0] ? av.c[a_vidx].rate
                                                   : "90000");
            if (an <= 0 || (size_t)an >= sizeof(abuf) ||
                put_line(nb, cap, &used, abuf, (size_t)an) != NSBC_OK ||
                put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                overflow = 1;
                break;
            }
            if (av.c[a_vidx].fmtp[0]) {
                /* 视频 fmtp（H.265 sprop-vps/sps/pps 可超 200 字节）：
                 * 缓冲已按 fmtp[512] + abuf[768] 放大，仍超长则判失败，
                 * 绝不发出被截断的 sprop 参数 */
                an = snprintf(abuf, sizeof(abuf), "a=fmtp:%d %s",
                              av.c[a_vidx].pt, av.c[a_vidx].fmtp);
                if (an <= 0 || (size_t)an >= sizeof(abuf) ||
                    put_line(nb, cap, &used, abuf, (size_t)an) != NSBC_OK ||
                    put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                    overflow = 1;
                    break;
                }
            }
            /*  RFC 4585：answer 必须显式列出本端接受的反馈消息，否则对端
             * "无权"发 PLI。之前这里把源头 offer 的 a=rtcp-fb 全丢了，导致
             * Linphone 收到无 rtcp-fb 的 answer → 丢包后从不请求关键帧 →
             * 远端画面永久定格（实测 A 侧 RTCP_FB=0，只有 SR 没有 PLI）。
             * SBC 已实现 PLI 中继（relay_video_request_pli + 入向 PLI/FIR
             * 翻译，见 relay_recv_one），所以只宣告 nack pli —— 这是 RFC 4585
             * 的必选反馈，Linphone/Chrome 都认；ccm fir 是可选扩展，不宣告。 */
            an = snprintf(abuf, sizeof(abuf), "a=rtcp-fb:%d nack pli",
                          av.c[a_vidx].pt);
            if (an <= 0 || (size_t)an >= sizeof(abuf) ||
                put_line(nb, cap, &used, abuf, (size_t)an) != NSBC_OK ||
                put_line(nb, cap, &used, "\r\n", 2) != NSBC_OK) {
                overflow = 1;
                break;
            }
            p = eol ? eol + 1 : end;
            continue;
        }

        if (sect_video && !is_m && v_rewrite && cl >= 2 &&
            p[0] == 'a' && p[1] == '=') {
            if ((cl >= 9 && memcmp(p, "a=rtpmap:", 9) == 0) ||
                (cl >= 7 && memcmp(p, "a=fmtp:", 7) == 0) ||
                (cl >= 10 && memcmp(p, "a=rtcp-fb:", 10) == 0) ||
                (cl >= 7 && memcmp(p, "a=ssrc:", 7) == 0) ||
                (cl >= 13 && memcmp(p, "a=ssrc-group:", 13) == 0)) {
                p = eol ? eol + 1 : end;
                continue;
            }
        }

        if (sect_video && is_m && vport_zero) {
            /* 视频无法安全映射 → port=0（拒绝该媒体流，降级纯音频） */
            const char *ps = NULL, *pe = NULL;
            xc_mline_port_span(p, cl, &ps, &pe);
            if (ps && pe && put_line(nb, cap, &used, p,
                                     (size_t)(ps - p)) == NSBC_OK &&
                put_line(nb, cap, &used, "0", 1) == NSBC_OK &&
                put_line(nb, cap, &used, pe, (size_t)(p + cl - pe)) == NSBC_OK &&
                put_line(nb, cap, &used, "\r\n", 2) == NSBC_OK) {
                p = eol ? eol + 1 : end;
                continue;
            }
            overflow = 1;
            break;
        }

        /* 会话级已有 c=，段内重复的同地址 c= 去掉（183 就是这个形状，
         * Linphone 接受；同时避免 c= 落到 a= 之后违反 RFC 4566 顺序）。 */
        if (in_media && !is_m && cl >= 2 && p[0] == 'c' && p[1] == '=' &&
            cinip[0]) {
            const char *v = p + 2, *ve = p + cl;
            if ((size_t)(ve - v) > 7 && memcmp(v, "IN IP4 ", 7) == 0) {
                v += 7;
                while (ve > v && (ve[-1] == ' ' || ve[-1] == '\r')) --ve;
                if ((size_t)(ve - v) == strlen(cinip) &&
                    memcmp(v, cinip, (size_t)(ve - v)) == 0) {
                    p = eol ? eol + 1 : end;
                    continue;
                }
            }
        }

        /*  会话级 c= 必须在 t= 之前（RFC 4566 会话字段顺序
         *  v o s i u e p c b t r z k a）。ans 里原位置的会话级 c=
         *  一律丢弃，统一在 t= 行前写出；没有 t= 行时由 is_m
         *  兜底分支在首个 m= 前补。 */
        if (!in_media && cl >= 2) {
            if (!has_sess_c && cinip[0] && p[0] == 't' && p[1] == '=') {
                char cbuf[96];
                int cn = snprintf(cbuf, sizeof(cbuf),
                                  "c=IN IP4 %s\r\n", cinip);
                if (cn <= 0 || (size_t)cn >= sizeof(cbuf) ||
                    put_line(nb, cap, &used, cbuf, (size_t)cn) != NSBC_OK) {
                    overflow = 1;
                    break;
                }
                has_sess_c = 1;
            }
            if (cinip[0] && p[0] == 'c' && p[1] == '=') {
                p = eol ? eol + 1 : end;
                continue;
            }
        }

        if (put_line(nb, cap, &used, p, ll) != NSBC_OK) {
            overflow = 1;
            break;
        }
        if (eol && put_line(nb, cap, &used, "\n", 1) != NSBC_OK) {
            overflow = 1;
            break;
        }
        p = eol ? eol + 1 : end;
    }
    if (overflow || used >= cap) {
        free(nb);
        return 0;
    }
    nb[used] = '\0';
    memcpy(ans, nb, used);
    ans[used] = '\0';
    *lenp = used;
    free(nb);
    return 1;
}
