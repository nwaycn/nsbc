/* G.729 (ITU-T G.729 Annex B) —— 帧级编解码器（bcg729 库）
 *
 * 编码：每 10ms = 80 样本 PCM → 10 字节码流（+ annexB SID 舒适噪声帧 2 字节）
 * 解码：每 10 字节码流 → 80 样本 PCM
 *
 * bcg729 是 Belledonne Communications 的开源实现，FreeSWITCH/Asterisk 都用它。
 * 用 NSBC_WITH_BCG729=1 编译开关启用；否则退化为 stub（注册 ops 但 init 返回 NOTSUP），
 * 保证整个工程编译不受 bcg729 是否存在的影响。
 *
 * codec_sess_t 内部包含：
 *   - bcg729EncoderChannelContextStruct *enc_ctx（bcg729 编码器上下文）
 *   - bcg729DecoderChannelContextStruct *dec_ctx（bcg729 解码器上下文）
 *   - int16_t pcm_buf[16800]（编码侧跨包帧缓冲，容量覆盖单包最大 PCM 不丢尾）
 *   - int pcm_fill（已缓存样本数）
 *   - uint8_t dec_state（BFI/SID 跟踪状态，解码侧用）
 */
#include "media_codec.h"

#include <stdlib.h>
#include <string.h>
#include <limits.h>

/* ============================================================================
 * HAVE_BCG729 守卫
 *
 * 若构建系统链接了 bcg729（pkg-config bcg729 或 vendored src），
 *   make NSBC_WITH_BCG729=1 时 CPPFLAGS 里有 -DHAVE_BCG729
 * 否则走下方 stub 实现：codec_ops_t 注册成功但 init 返回 NSBC_NOTSUP，
 * relay_recv_one 遇 NOTSUP 会 log WARN 后原样转发，不丢包。
 * ==========================================================================*/
#ifdef HAVE_BCG729
#  include <bcg729/encoder.h>
#  include <bcg729/decoder.h>
#endif

/* bcg729 帧参数：固定 10ms / 8k / mono / 10 byte */
#define G729_FRAME_SAMPLES  80   /* 10ms @ 8kHz */
#define G729_FRAME_BYTES    10   /* 标准 G.729 码流帧大小 */
#define G729_SID_BYTES      2    /* Annex B SID 舒适噪声帧 */
#define G729_PCM_BUF_FRAMES 210  /* 跨包缓冲：210 帧 = 16800 样本（> 单包最大 PCM 8192 样本）*/

/* decode 写入 out->pcm 的安全上限 — 与 transcode_sess.pcm_buf[1500] 对齐，
 * 一次 RTP 包最多 15 帧 G.729 = 1200 样本，1500 足够 */
#define TRANSCODE_PCM_MAX   1500

/* ============================================================================
 * codec_sess 定义
 * ==========================================================================*/
struct codec_sess {
    codec_id_t  id;

#ifdef HAVE_BCG729
    /* bcg729 上下文 */
    void       *enc_ctx;
    void       *dec_ctx;

    /* 编码侧跨包帧缓冲：PCM 样本攒够 80 才出一帧
     * RTP 包可能不是 10ms 对齐的，这里缓存剩余样本等下一个包 */
    int16_t     pcm_buf[G729_FRAME_SAMPLES * G729_PCM_BUF_FRAMES];
    int         pcm_fill;
#endif
};

/* ============================================================================
 * HAVE_BCG729 路径：真实 bcg729 调用
 *
 * bcg729 v1.1.1 真实 API（来自 3rd/bcg729/include/bcg729/）：
 *
 *   encoder.h:
 *     initBcg729EncoderChannel(uint8_t enableVAD)           // 0=关闭 VAD/DTX（永远输出 10B）
 *     closeBcg729EncoderChannel(ctx)
 *     bcg729Encoder(ctx, inputFrame[80], bitStream[], bitStreamLength*) // 输出长度可变 0/2/10
 *     bcg729GetRFC3389Payload(ctx, payload[11])
 *
 *   decoder.h:
 *     initBcg729DecoderChannel(void)                         // 无参数！
 *     closeBcg729DecoderChannel(ctx)
 *     bcg729Decoder(ctx, bitStream[], bitStreamLen,
 *                   frameErasureFlag, SIDFrameFlag,
 *                   rfc3389PayloadFlag, signal[80])          // 7 参数！
 * ==========================================================================*/
#ifdef HAVE_BCG729

static int g729_init(const char *fmtp, codec_sess_t **out)
{
    (void)fmtp; /* P0 不解析 fmtp=annexb；VAD/DTX 默认关 */
    if (out == NULL) return NSBC_INVAL;
    codec_sess_t *s = (codec_sess_t *)calloc(1, sizeof(*s));
    if (s == NULL) return NSBC_NOMEM;
    s->id = CODEC_G729;
    s->pcm_fill = 0;

    /* 关闭 VAD/DTX → 编码器永远输出 10B，不产生 0/2B 帧（RTP payload 长度稳定） */
    s->enc_ctx = (void *)initBcg729EncoderChannel(0 /* enableVAD=0 */);
    s->dec_ctx = (void *)initBcg729DecoderChannel(/* void */);

    if (!s->enc_ctx || !s->dec_ctx) {
        if (s->enc_ctx) closeBcg729EncoderChannel((bcg729EncoderChannelContextStruct *)s->enc_ctx);
        if (s->dec_ctx) closeBcg729DecoderChannel((bcg729DecoderChannelContextStruct *)s->dec_ctx);
        free(s);
        return NSBC_NOMEM;
    }
    *out = s;
    return NSBC_OK;
}

static void g729_fini(codec_sess_t *s)
{
    if (s == NULL) return;
    if (s->enc_ctx) closeBcg729EncoderChannel((bcg729EncoderChannelContextStruct *)s->enc_ctx);
    if (s->dec_ctx) closeBcg729DecoderChannel((bcg729DecoderChannelContextStruct *)s->dec_ctx);
    free(s);
}

/* 从 RTP payload 解出多个 G.729 帧 → 16bit PCM 样本
 *
 * decoder API（7 参数）：
 *   bcg729Decoder(ctx, bitStream[], bitStreamLen,
 *                frameErasureFlag, SIDFrameFlag,
 *                rfc3389PayloadFlag, signal[80])
 *
 * bitStreamLen 正常帧 = 10B，Annex B SID 帧 = 2B。
 * frameErasureFlag=0（正常帧），SIDFrameFlag=0，rfc3389PayloadFlag=0
 */
static int g729_decode(codec_sess_t *s, const uint8_t *in, size_t in_len,
                        media_frame_t *out)
{
    if (s == NULL || in == NULL || out == NULL || out->pcm == NULL) return NSBC_INVAL;

    size_t consumed = 0;
    out->samples = 0;
    out->rate = 8000;
    out->channels = 1;

    /* 每轮处理一帧：先猜是 10B 正常帧；如果剩余 < 10B 则按 SID（2B）处理 */
    while (consumed < in_len) {
        uint8_t bitStream[10];
        uint8_t bitStreamLen;  /* 传给 bcg729Decoder 的实际输入长度 */
        uint8_t SIDFrameFlag = 0;

        if (in_len - consumed >= G729_FRAME_BYTES) {
            /* 正常语音帧：10B */
            memcpy(bitStream, in + consumed, G729_FRAME_BYTES);
            bitStreamLen = G729_FRAME_BYTES;
            consumed += G729_FRAME_BYTES;
        } else if (in_len - consumed >= G729_SID_BYTES) {
            /* Annex B SID 帧：2B，SIDFrameFlag=1 */
            memcpy(bitStream, in + consumed, G729_SID_BYTES);
            memset(bitStream + G729_SID_BYTES, 0, G729_FRAME_BYTES - G729_SID_BYTES);
            bitStreamLen = G729_SID_BYTES;
            SIDFrameFlag = 1;
            consumed += G729_SID_BYTES;
        } else {
            /* 剩余 0-1B：垃圾，丢弃 */
            break;
        }

        int16_t frame_out[G729_FRAME_SAMPLES];

        /* 真实 bcg729 v1.1.1 7 参数解码 API */
        bcg729Decoder(
            (bcg729DecoderChannelContextStruct *)s->dec_ctx,
            bitStream,              /* 码流字节 */
            bitStreamLen,           /* 实际长度（10 或 2） */
            0,                      /* frameErasureFlag：0=正常 */
            SIDFrameFlag,           /* 0=正常帧, 1=SID 帧 */
            0,                      /* rfc3389PayloadFlag：0=普通 G.729 SID */
            frame_out               /* 输出 80 样本 PCM */
        );

        /* 写入 out->pcm（尊重调用方 cap_samples，未提供时回退 TRANSCODE_PCM_MAX） */
        size_t max_cap = out->cap_samples ? out->cap_samples : TRANSCODE_PCM_MAX;
        size_t cap = max_cap > (size_t)out->samples ? max_cap - (size_t)out->samples : 0;
        size_t copy = (size_t)G729_FRAME_SAMPLES < cap ? (size_t)G729_FRAME_SAMPLES : cap;
        if (copy == 0) break;
        memcpy(out->pcm + out->samples, frame_out, copy * sizeof(int16_t));
        out->samples += (int)copy;
    }
    return NSBC_OK;
}

/* 把 media_frame_t 里的 PCM 样本编码成 G.729 码流
 *
 * encoder API（4 参数）：
 *   bcg729Encoder(ctx, inputFrame[80], bitStream[], bitStreamLength*)
 *
 * enableVAD=0（init 时设）→ 输出永远是 10B 正常帧，bitStreamLength 恒等于 10。
 * 所以 encode 比 decode 简单：攒够 80 样本 → 编 10B → 追加到 out。
 */
static int g729_encode(codec_sess_t *s, const media_frame_t *in,
                        uint8_t *out, size_t cap, size_t *out_len)
{
    if (s == NULL || in == NULL || in->pcm == NULL || out == NULL || out_len == NULL)
        return NSBC_INVAL;
    *out_len = 0;

    size_t in_samples = in->samples;
    if (in_samples > (size_t)INT_MAX) return NSBC_INVAL;

    /* 先把本次全部 PCM 样本追加到 sess 帧缓冲；容量不足时明确返回错误，
     * 绝不截断丢弃尾部样本后返回 NSBC_OK（保证 RTP 时间戳连续）。 */
    const size_t buf_cap = sizeof(s->pcm_buf) / sizeof(s->pcm_buf[0]);
    if (in_samples > buf_cap - (size_t)s->pcm_fill)
        return NSBC_NOSPC;
    if (in_samples > 0) {
        memcpy(s->pcm_buf + s->pcm_fill, in->pcm, in_samples * sizeof(int16_t));
        s->pcm_fill += (int)in_samples;
    }

    /* 只要缓冲里有 >= 80 样本且 out 放得下完整一帧，就编码出一帧 */
    size_t written = 0;
    while (s->pcm_fill >= G729_FRAME_SAMPLES && written + G729_FRAME_BYTES <= cap) {
        uint8_t frame[G729_FRAME_BYTES];
        uint8_t bitStreamLength = 0;
        bcg729Encoder(
            (bcg729EncoderChannelContextStruct *)s->enc_ctx,
            s->pcm_buf,               /* 输入 80 样本 PCM */
            frame,                    /* 输出码流（VAD=0 时永远写 10B） */
            &bitStreamLength          /* 实际输出长度（预期=10） */
        );
        size_t frame_len = (bitStreamLength > 0) ? (size_t)bitStreamLength
                                                 : (size_t)G729_FRAME_BYTES;
        if (frame_len > G729_FRAME_BYTES) frame_len = G729_FRAME_BYTES;
        if (frame_len == 0 || frame_len > cap - written) break; /* 不写半帧、不消费样本 */
        memcpy(out + written, frame, frame_len);
        written += frame_len;
        /* 完整一帧写出后才消费这 80 个样本 */
        s->pcm_fill -= G729_FRAME_SAMPLES;
        if (s->pcm_fill > 0)
            memmove(s->pcm_buf, s->pcm_buf + G729_FRAME_SAMPLES,
                    (size_t)s->pcm_fill * sizeof(int16_t));
    }

    /* 未编码完的样本保留在 pcm_buf 供下一包继续编码，零静默丢失 */
    *out_len = written;
    return NSBC_OK;
}

/* RTP 载荷 → 多帧视图（RFC 3551：一个 RTP payload 可级联 N 个 10B 帧；
 * Annex B 的 2B SID 帧标记 speech=0）。transcode 引擎据此逐帧解码。 */
static int g729_rtp_unpack(codec_sess_t *s, const uint8_t *payload, size_t len,
                           codec_frame_t *frames, int max_frames, int *n_frames)
{
    (void)s;
    if (payload == NULL || frames == NULL || n_frames == NULL || max_frames <= 0)
        return NSBC_INVAL;
    int n = 0;
    size_t off = 0;
    while (off < len && n < max_frames) {
        if (len - off >= G729_FRAME_BYTES) {
            frames[n].data    = payload + off;
            frames[n].len     = G729_FRAME_BYTES;
            frames[n].samples = G729_FRAME_SAMPLES;
            frames[n].speech  = 1;
            off += G729_FRAME_BYTES;
        } else if (len - off >= G729_SID_BYTES) {
            frames[n].data    = payload + off;
            frames[n].len     = G729_SID_BYTES;
            frames[n].samples = G729_FRAME_SAMPLES;
            frames[n].speech  = 0;
            off += G729_SID_BYTES;
        } else {
            break;   /* 尾部 1 字节残片，丢弃 */
        }
        n++;
    }
    *n_frames = n;
    return n > 0 ? NSBC_OK : NSBC_INVAL;
}

/* 多帧 → 单个 RTP payload（按 ptime 聚合）。G.729 帧可无损级联。 */
static int g729_rtp_pack(codec_sess_t *s, const codec_frame_t *frames,
                         int n_frames, uint8_t *out, size_t cap, size_t *out_len)
{
    (void)s;
    if (frames == NULL || out == NULL || out_len == NULL || n_frames < 0)
        return NSBC_INVAL;
    size_t w = 0;
    for (int i = 0; i < n_frames; ++i) {
        if (frames[i].data == NULL || frames[i].len == 0) continue;
        if (frames[i].len > cap - w) break;
        memcpy(out + w, frames[i].data, frames[i].len);
        w += frames[i].len;
    }
    *out_len = w;
    return NSBC_OK;
}

/* 丢包隐藏：bcg729 的 frameErasureFlag=1 产生 80 样本替代 PCM。 */
static int g729_plc(codec_sess_t *s, media_frame_t *out)
{
    if (s == NULL || out == NULL || out->pcm == NULL) return NSBC_INVAL;
    uint8_t bits[G729_FRAME_BYTES];
    int16_t frame_out[G729_FRAME_SAMPLES];

    memset(bits, 0, sizeof(bits));
    bcg729Decoder((bcg729DecoderChannelContextStruct *)s->dec_ctx,
                  bits, G729_FRAME_BYTES,
                  1,    /* frameErasureFlag：1=丢包，走 PLC */
                  0, 0, frame_out);
    memcpy(out->pcm, frame_out, sizeof(frame_out));
    out->samples  = G729_FRAME_SAMPLES;
    out->rate     = 8000;
    out->channels = 1;
    return NSBC_OK;
}

#endif /* HAVE_BCG729 */

/* ============================================================================
 * Stub 实现：HAVE_BCG729 未定义时编译路径
 *
 * codec_ops_t 能注册到 registry，但 init 返回 NSBC_NOTSUP，
 * bridge_confirm 里 transcode_open(CODEC_PCMU, CODEC_G729) 会失败，
 * 日志显示 "transcode_open(PCMU→G729) rc=-9"，relay 层不触发转码分支，
 * 原始 RTP 包直接透传，上层行为完全正常。
 * ==========================================================================*/
#ifndef HAVE_BCG729

static int g729_init(const char *fmtp, codec_sess_t **out)
{
    (void)fmtp;
    (void)out;
    return NSBC_NOTSUP; /* bcg729 未链接 */
}

static void g729_fini(codec_sess_t *s)
{
    (void)s;
}

static int g729_decode(codec_sess_t *s, const uint8_t *in, size_t in_len,
                        media_frame_t *out)
{
    (void)s; (void)in; (void)in_len; (void)out;
    return NSBC_NOTSUP;
}

static int g729_encode(codec_sess_t *s, const media_frame_t *in,
                        uint8_t *out, size_t cap, size_t *out_len)
{
    (void)s; (void)in; (void)out; (void)cap; (void)out_len;
    return NSBC_NOTSUP;
}

#endif /* !HAVE_BCG729 */

/* ============================================================================
 * codec_ops_t 描述符 + g729_register()
 * ==========================================================================*/
static const codec_ops_t G729_OPS = {
    .id          = CODEC_G729,
    .name        = "G729",
    .clock_rate  = 8000,
    .channels    = 1,
    .default_pt  = 18,       /* RFC 3551 静态 PT */
    .ptime_ms    = 10,       /* G.729 标准帧长 */
    .init        = g729_init,
    .fini        = g729_fini,
    .decode      = g729_decode,
    .encode      = g729_encode,
#ifdef HAVE_BCG729
    .rtp_unpack  = g729_rtp_unpack,
    .rtp_pack    = g729_rtp_pack,
    .plc         = g729_plc,
#endif
    /* Registry v2 元数据 */
    .api_version = NSBC_CODEC_API_VERSION,
    .sdp_name    = "G729",
    .aliases     = "G.729,G729,G729A",
    .kind        = CODEC_KIND_AUDIO,
    .payload     = RTP_PAYLOAD_SIMPLE,
    .priority    = 70,
    .caps        = CODEC_CAP_DEC | CODEC_CAP_ENC | CODEC_CAP_STATEFUL,
    .rtp_clock_rate  = 8000,
    .pcm_sample_rate = 8000,
    .frame_samples   = G729_FRAME_SAMPLES,
};

int g729_register(void)
{
    return codec_registry_register(&G729_OPS);
}

/* 自注册到 mod_codecs 的内置 codec 段 */
NSBC_CODEC_REGISTRAR(g729_register)

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
