/* Phase 3 mod_av: FFmpeg 商业 codec 统一注册器
 *
 * 分工（白皮书 §4.8）：
 *   mod_codecs — 内置轻量 codec，无 heavy 依赖（G.711/G.729 Annex B）
 *   mod_av     — 所有商业音视频 codec，依赖 FFmpeg
 *
 * 两者都注册到同一个 codec_registry，互不干扰。bridge_confirm 按 codec_id
 * 查 registry → 自动路由到对应的 transcode_open，bridge 层完全不关心
 * codec 实现来源。
 *
 * configure 自动检测 FFmpeg 存在性（本文件注释，不改 configure）：
 *   if pkg-config --exists libavcodec libavutil libswresample libswscale; then
 *     AV_CPPFLAGS += $(pkg-config --cflags libavcodec libavutil libswresample libswscale)
 *     AV_LDLIBS   += $(pkg-config --libs   libavcodec libavutil libswresample libswscale)
 *     CFLAGS      += -DHAVE_FFMPEG
 *   fi
 *
 * 无 HAVE_FFMPEG 时：所有 ops 仍注册，但 init/decode/encode 为 NULL
 * → transcode_open 检测到 ops->init==NULL 返回 NSBC_NOTSUP
 * → bridge 层原样透传 RTP 包，不触发转码。
 */
#include "module.h"
#include "media_codec.h"
#include "video_mixer.h"
#include "log.h"

/* av_codec.c 里提供：把全部 codec_ops_t 注册进 registry */
int av_register_all_codecs(void);
/* av_codec.c：恢复进程级 av_log 默认回调（不依赖 FFmpeg 头文件，stub 构建为空实现）*/
void av_codec_restore_log_default(void);

static int av_init(struct nsbc_ctx *ctx)
{
    (void)ctx;

    int rc = av_register_all_codecs();

#ifdef HAVE_FFMPEG
    /* 会议 MCU 合屏：把 video_mixer 实现注册进核心函数表（核心不链接 FFmpeg）。
     * stub 构建（无 FFmpeg）根本不编译 video_mixer.c，这里必须同等条件编译，
     * 否则 mod_av.so 会出现未定义符号。 */
    if (video_mixer_install() != NSBC_OK)
        llog(LOG_WARN, "av", "video mixer install failed: MCU disabled");
    else
        llog(LOG_INFO, "av", "video mixer registered: MCU enabled");
    if (rc == NSBC_OK)
        llog(LOG_INFO, "av",
             "HAVE_FFMPEG: 14 codecs registered (G722/AMR/G723.1/G726/Opus/H264/H265/VP8/VP9/MJPEG)");
    else
        llog(LOG_WARN, "av", "av_register_all_codecs failed rc=%d", rc);
#else
    if (rc == NSBC_OK)
        llog(LOG_INFO, "av",
             "stub mode: 14 codecs registered (no FFmpeg — build with -DHAVE_FFMPEG for real)");
    else
        llog(LOG_WARN, "av", "av_register_all_codecs failed rc=%d (stub path)", rc);
#endif

    return NSBC_OK; /* 模块级 OK；个别 codec 失败由 registry 返回，不阻断模块加载 */
}

static void av_fini(struct nsbc_ctx *ctx)
{
    static const codec_id_t ids[] = {
        CODEC_G722, CODEC_AMR_NB, CODEC_AMR_WB, CODEC_G723_1,
        CODEC_G726_16, CODEC_G726_24, CODEC_G726_32, CODEC_G726_40,
        CODEC_OPUS, CODEC_H264, CODEC_VP8, CODEC_VP9, CODEC_H265,
        CODEC_MJPEG
    };
    (void)ctx;

    /* 注销全部 14 个 codec（含原先漏掉的 AMR_NB/AMR_WB/MJPEG）。
     * 即使返回 NSBC_BUSY，槽位指针也已在 unload_wait 开头清空，不残留悬垂 ops。 */
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        int rc = codec_registry_unregister(ids[i]);
        if (rc != NSBC_OK)
            llog(LOG_WARN, "av", "unregister codec id=%d rc=%d (slot cleared)",
                 (int)ids[i], rc);
    }

    /* 撤销合屏函数表：核心后续的 MCU 切换会按不可用处理 */
    (void)video_mix_registry_register(NULL);

    /* 恢复 av_log 默认回调，防止进程级回调指针指向已卸载的 mod_av.so */
    av_codec_restore_log_default();

    llog(LOG_INFO, "av", "all 14 av codecs unregistered");
}

NSBC_MOD0_CAT(av, 1, MOD_L_FINAL, 0, MOD_CAT_CODEC, av_init, av_fini);

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
