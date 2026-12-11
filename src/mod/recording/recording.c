/* 通话录音接线（REQ-REC-001~004，P1）：rec_mgr 生命周期 + ctx 挂载
 *
 * 职责：
 *  - init 读 cfg → rec_mgr_create → ctx->rec_mgr 挂载；fini 销毁
 *  - 对外暴露 recording_apply_dp_action：callctrl 在 dp_execute
 *    命中 rule 后调用，根据 dp_result.rec_action 启停会话
 *  - 维护 per-callid sess 注册表（简单哈希表，P1 用固定桶数）：
 *    stop 时从表中摘除；录音 stop 输出 final_path 回填 cdr.rec_path
 */
#include "module.h"
#include "recorder.h"
#include "recording.h"
#include "app_ctx.h"   /* struct nsbc_ctx 完整定义 */
#include "cfg.h"
#include "chan_var.h"  /* per-rule rec_fmt：chan_var_get/set */
#include "log.h"

/* === Phase 0 自注册依赖 === */
#include "media_bridge.h"   /* bridge_add_rec_feed_hook */
#include "app_registry.h"   /* app_register / app_desc_t */
#include "dp_sleep.h"       /* dp_sleep_app_reg() 全局注册表 getter */
#include "b2bua.h"          /* b2b_call_t (bridge 回调 call_key) */

/* sig_bridge_instance() 定义在 signaling.c（core 层），无独立 header ——
 * extern 声明让 dlopen 模块能 link（主二进制 -export-dynamic 已加）*/
extern bridge_mgr_t *sig_bridge_instance(struct nsbc_ctx *ctx);

#include <pthread.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>   /* unlink() */
#include <limits.h>
#include <stddef.h>
#include <ctype.h>
#include <errno.h>      /* ffmpeg fork/waitpid 诊断 */
#include <sys/wait.h>   /* waitpid — ffmpeg 后处理 */
#define REC_BUCKET_BITS 10
#define REC_BUCKET_CNT  (1 << REC_BUCKET_BITS)

struct rec_bucket {
    char          callid[REC_CALLID_MAX + 8];  /* callid:leg 复合 key */
    rec_sess_t   *sess;
    char          tpl[128];                    /* start 时缓存的 rec_path_template */
    char          caller[64];                  /* start 时缓存的 caller */
    char          callee[64];                  /* start 时缓存的 callee */
    struct rec_bucket *next;
};

static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static struct rec_bucket *g_reg[REC_BUCKET_CNT]; /* 全局 per-callid:leg 注册表 */
static void *g_rec_bridge_hook = NULL;
static struct nsbc_ctx *g_ctx = NULL;

/* forward declarations（文件后半段定义，前半段要用）*/
static void reg_del(const char *callid, int leg);

/* === fmt → 文件后缀映射 === */
static const char *rec_fmt_ext(rec_fmt_t fmt)
{
    switch (fmt) {
        case REC_FMT_OGG_OPUS: return "opus";
        case REC_FMT_MP3:      return "mp3";
        case REC_FMT_MP4_AAC:  return "mp4";
        case REC_FMT_WAV_PCM:
        default:               return "wav";
    }
}

/* === ffmpeg 后处理：WAV → 目标格式 ===
 *
 * 仅在 recording.format != wav 时调。fork + exec ffmpeg，
 * 父进程阻塞 waitpid（录音 stop 走 callctrl 线程，不阻塞媒体快路径）。
 * 成功后删 WAV 源文件，out_path 指向新文件。
 *
 * 依赖：ffmpeg 必须在 PATH 里。Ubuntu/Debian 可 apt install ffmpeg。
 *      mp3 → libmp3lame，mp4_aac → aac（ffmpeg 内置，不用额外库）。
 * mp4 当前只 mux 音频轨（AAC）。视频轨需后续实时 hook 补：
 *   检测 bridge 里的 video_ssrc → 把收到的 H.264/H.265 帧也喂入 ffmpeg stdin
 *   → ffmpeg 同时编码 video + audio → 输出完整 mp4。 */
static int ffmpeg_convert(const char *wav_path, const char *out_path, rec_fmt_t fmt)
{
    if (!wav_path || !out_path) return NSBC_INVAL;

    const char *audio_codec;
    const char *extra_args = "";
    switch (fmt) {
        case REC_FMT_OGG_OPUS: audio_codec = "libopus"; extra_args = "-c:a libopus -b:a 64k"; break;
        case REC_FMT_MP3:      audio_codec = "libmp3lame"; extra_args = "-c:a libmp3lame -b:a 128k"; break;
        case REC_FMT_MP4_AAC:  audio_codec = "aac"; extra_args = "-c:a aac -b:a 128k -movflags +faststart"; break;
        case REC_FMT_WAV_PCM:
        default: return NSBC_OK;  /* 不需要转 */
    }
    (void)audio_codec;  /* extra_args 已包含 -c:a */

    /* fork + exec ffmpeg -y -i wav -c:a ... out_path */
    pid_t pid = fork();
    if (pid < 0) {
        llog(LOG_WARN, "rec", "ffmpeg_convert: fork failed errno=%d", errno);
        return NSBC_ERR;
    }
    if (pid == 0) {
        /* 子进程：exec ffmpeg。argv 全部 const char*，cast 到 char* 给 execv */
        char *argv[12]; int ai = 0;
        argv[ai++] = (char *)"ffmpeg";
        argv[ai++] = (char *)"-y";       /* 覆盖输出文件 */
        argv[ai++] = (char *)"-i";
        argv[ai++] = (char *)wav_path;
        /* extra_args 带 -c:a 和码率 */
        char extra_copy[256];
        snprintf(extra_copy, sizeof(extra_copy), "%s", extra_args);
        /* 按空格拆分 extra_args */
        char *tok = strtok(extra_copy, " ");
        while (tok && ai < 10) {
            argv[ai++] = tok;
            tok = strtok(NULL, " ");
        }
        argv[ai++] = (char *)out_path;
        argv[ai] = NULL;
        execvp("ffmpeg", argv);
        /* execvp 失败 → 子进程 exit(127) */
        _exit(127);
    }
    /* 父进程 wait */
    int status = 0;
    pid_t w = waitpid(pid, &status, 0);
    if (w < 0) {
        llog(LOG_WARN, "rec", "ffmpeg_convert: waitpid failed errno=%d", errno);
        return NSBC_ERR;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        llog(LOG_WARN, "rec",
             "ffmpeg_convert: ffmpeg failed exit=%d wav=%s → %s fmt=%d",
             WIFEXITED(status) ? WEXITSTATUS(status) : -1,
             wav_path, out_path, fmt);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
            llog(LOG_ERR, "rec",
                 "ffmpeg_convert: ffmpeg not found in PATH (exit 127) — install ffmpeg or check PATH");
        }
        return NSBC_ERR;
    }
    llog(LOG_INFO, "rec", "ffmpeg_convert OK wav=%s → %s (fmt=%d)", wav_path, out_path, fmt);
    return NSBC_OK;
}

/* M1+：音频 WAV + 一个或两个视频 H.264 → mp4
 *
 * 单视频 (h264_b==NULL)：
 *   ffmpeg -y -i wav -i h264_a -map 0:a -map 1:v -c:v copy -c:a aac -b:a 128k -movflags +faststart out
 *   零质量损失（H.264 copy 直存），性能最优。
 *
 * 双视频 (h264_a + h264_b) — 左右并排 hstack 完整合成：
 *   ffmpeg -y -i wav -i h264_a -i h264_b \
 *     -filter_complex "[1:v]scale=-2:720[a];[2:v]scale=-2:720[b];[a][b]hstack=inputs=2[vout]" \
 *     -map 0:a -map "[vout]" -c:v libx264 -preset veryfast -crf 23 \
 *     -c:a aac -b:a 128k -movflags +faststart out
 *   A 腿画面完整放左，B 腿画面完整放右；两路等比缩放到 720p 高度对齐。
 *   注意：双路不同分辨率 → libx264 重编码是唯一融合选项；crf=23 中等质量，
 *   preset=veryfast 降低 CPU 占用（通话结束才跑，非实时路径）。
 *
 * 同步 fork+wait —— 只在 rec_stop（callctrl 线程）调用，不在媒体路径。 */

/* ★ M2 修复"画面提前静止"：读 WAV 44B 头算音频时长（秒）。
 * raw .h264 裸流不带时间戳，ffmpeg 默认按 25fps demux —— 浏览器变速率流
 * （带宽自适应可低到 5fps）会被压成 1/N 时长 → 输入提前 EOF → hstack 重复
 * 最后一帧 = 左/右侧画面中途静止。用 帧数/音频时长 换算真实 fps 修正。 */
static double wav_duration_sec(const char *path)
{
    if (!path || !path[0]) return 0.0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0.0;
    uint8_t h[44];
    if (fread(h, 1, 44, f) != 44 ||
        memcmp(h, "RIFF", 4) != 0 || memcmp(h + 8, "WAVE", 4) != 0) {
        fclose(f);
        return 0.0;
    }
    int rate = (int)(h[24] | (h[25] << 8) | (h[26] << 16) | ((uint32_t)h[27] << 24));
    int ch   = (int)(h[22] | (h[23] << 8));
    uint32_t dsz = (uint32_t)(h[40] | (h[41] << 8) | (h[42] << 16) | ((uint32_t)h[43] << 24));
    fclose(f);
    if (rate <= 0 || ch <= 0 || dsz == 0) return 0.0;
    return (double)dsz / (double)(rate * ch * 2);
}

/* 帧数/时长 → 真实 fps（夹在 [1,60]，异常回落 25） */
static double rec_fps_clamp(uint64_t frames, double dur)
{
    if (frames == 0 || dur <= 0.0) return 25.0;
    double fps = (double)frames / dur;
    if (fps < 1.0)  fps = 1.0;    /* 帧比时长还少 → 慢放也别提前 EOF */
    if (fps > 60.0) fps = 60.0;
    return fps;
}

static int ffmpeg_convert_av(const char *wav_path,
                             const char *h264_a, const char *h264_b,
                             double fps_a, double fps_b,
                             const char *out_path)
{
    if (!wav_path || !out_path) return NSBC_INVAL;
    if (!h264_a && !h264_b) return NSBC_INVAL;

    int dual = (h264_a && h264_a[0] && h264_b && h264_b[0]) ? 1 : 0;
    /* 单视频时用对应那条腿的 fps（h264_a 优先） */
    double fps_v = (h264_a && h264_a[0]) ? fps_a : fps_b;

    pid_t pid = fork();
    if (pid < 0) {
        llog(LOG_WARN, "rec", "ffmpeg_convert_av: fork failed errno=%d", errno);
        return NSBC_ERR;
    }
    if (pid == 0) {
        if (dual) {
            /* ======== 双视频 hstack 左右并排（libx264 重编码）========
             * h264_a 输入 index=1（A leg 放左），h264_b 输入 index=2（B leg 放右）
             * filter_complex: 两路缩放到相同高度 720p，然后 hstack 左右拼接
             * scale=-2:720 — 宽度按比例缩放但对齐偶数（libx264 要求）
             * ★ P0 时间轴修复（2026-11-12 现场实验实锤）：
             *   raw .h264 的 demux 帧率由浏览器 SPS VUI 决定（实测 60fps），
             *   `-framerate` 输入选项会被它覆盖（实测无效）→ 1511 帧被压进
             *   25.2s，合成视频 25s 后两腿全冻结（音频 50.8s）。
             *   setpts=N/(fps*TB) 按帧序号重排 PTS：帧 i 的 PTS 恒为 i/fps，
             *   完全无视 SPS 标称帧率 —— 实验验证 1510 帧 → 60.4s ✓。
             *   fps = 帧数/音频时长（wav_duration_sec + rec_video_frames）。
             * ★ P0：argv 数组按实项数配额（原 [24] 实写 27 项 = 子进程栈溢出）。 */
            char filt[256];
            snprintf(filt, sizeof(filt),
                     "[1:v]setpts=N/(%.3f*TB),scale=-2:720[a];"
                     "[2:v]setpts=N/(%.3f*TB),scale=-2:720[b];"
                     "[a][b]hstack=inputs=2[vout]",
                     fps_a > 0 ? fps_a : 25.0,
                     fps_b > 0 ? fps_b : 25.0);
            /* ★ P0：Chrome SVC WebRTC 正常只发初始 IDR，后续依赖 RTCP PLI 请求
             *   新关键帧（nsbcd 未实现 PLI）→ sidecar 里只有 1 个 IDR 覆盖全程。
             *   任何 P 帧丢弃都会导致后续解码链断裂 → 花屏到底。
             *   解决：libx264 重编码时强制关键帧间隔 = 输出 fps
             *   （每秒一个关键帧），重编码层面兜底花屏恢复。
             *   取两路 fps 较大值作输出关键帧间隔，防止较低 fps 一侧
             *   关键帧间隔过长。 */
            int keyint_a = (int)(fps_a > 0 ? fps_a : 25.0);
            int keyint_b = (int)(fps_b > 0 ? fps_b : 25.0);
            int keyint = keyint_a > keyint_b ? keyint_a : keyint_b;
            char gstr[16], kstr[16];
            snprintf(gstr, sizeof(gstr), "%d", keyint);
            snprintf(kstr, sizeof(kstr), "%d", keyint);
            char *argv[36]; int ai = 0;
            argv[ai++] = (char *)"ffmpeg";
            argv[ai++] = (char *)"-y";
            argv[ai++] = (char *)"-i";
            argv[ai++] = (char *)wav_path;
            argv[ai++] = (char *)"-i";
            argv[ai++] = (char *)h264_a;
            argv[ai++] = (char *)"-i";
            argv[ai++] = (char *)h264_b;
            argv[ai++] = (char *)"-filter_complex";
            argv[ai++] = filt;
            argv[ai++] = (char *)"-map";
            argv[ai++] = (char *)"0:a";
            argv[ai++] = (char *)"-map";
            argv[ai++] = (char *)"[vout]";
            argv[ai++] = (char *)"-c:v";
            argv[ai++] = (char *)"libx264";
            argv[ai++] = (char *)"-preset";
            argv[ai++] = (char *)"veryfast";
            argv[ai++] = (char *)"-crf";
            argv[ai++] = (char *)"23";
            argv[ai++] = (char *)"-g";
            argv[ai++] = gstr;
            argv[ai++] = (char *)"-keyint_min";
            argv[ai++] = kstr;
            argv[ai++] = (char *)"-c:a";
            argv[ai++] = (char *)"aac";
            argv[ai++] = (char *)"-b:a";
            argv[ai++] = (char *)"128k";
            argv[ai++] = (char *)"-movflags";
            argv[ai++] = (char *)"+faststart";
            argv[ai++] = (char *)out_path;
            argv[ai] = NULL;
            execvp("ffmpeg", argv);
            _exit(127);
        } else {
            /* ======== 单视频路径（libx264 重编码）========
             * ★ 原 copy 直存有同样的 25s 冻结问题（SPS VUI demux 帧率压缩
             *   时间轴），copy 无法重排 PTS → 必须重编码走 setpts（与 dual 同方案）。 */
            const char *h264 = (h264_a && h264_a[0]) ? h264_a : h264_b;
            char filt[96];
            snprintf(filt, sizeof(filt), "setpts=N/(%.3f*TB)",
                     fps_v > 0 ? fps_v : 25.0);
            /* ★ 同 dual 路径强制关键帧（Chrome SVC 只发初始 IDR 兜底） */
            int keyint_s = (int)(fps_v > 0 ? fps_v : 25.0);
            char gstr[16], kstr[16];
            snprintf(gstr, sizeof(gstr), "%d", keyint_s);
            snprintf(kstr, sizeof(kstr), "%d", keyint_s);
            char *argv[32]; int ai = 0;
            argv[ai++] = (char *)"ffmpeg";
            argv[ai++] = (char *)"-y";
            argv[ai++] = (char *)"-i";
            argv[ai++] = (char *)wav_path;
            argv[ai++] = (char *)"-i";
            argv[ai++] = (char *)h264;
            argv[ai++] = (char *)"-map";
            argv[ai++] = (char *)"0:a";
            argv[ai++] = (char *)"-map";
            argv[ai++] = (char *)"1:v";
            argv[ai++] = (char *)"-vf";
            argv[ai++] = filt;
            argv[ai++] = (char *)"-c:v";
            argv[ai++] = (char *)"libx264";
            argv[ai++] = (char *)"-preset";
            argv[ai++] = (char *)"veryfast";
            argv[ai++] = (char *)"-crf";
            argv[ai++] = (char *)"23";
            argv[ai++] = (char *)"-g";
            argv[ai++] = gstr;
            argv[ai++] = (char *)"-keyint_min";
            argv[ai++] = kstr;
            argv[ai++] = (char *)"-c:a";
            argv[ai++] = (char *)"aac";
            argv[ai++] = (char *)"-b:a";
            argv[ai++] = (char *)"128k";
            argv[ai++] = (char *)"-movflags";
            argv[ai++] = (char *)"+faststart";
            argv[ai++] = (char *)out_path;
            argv[ai] = NULL;
            execvp("ffmpeg", argv);
            _exit(127);
        }
    }
    int status = 0;
    pid_t w = waitpid(pid, &status, 0);
    if (w < 0) {
        llog(LOG_WARN, "rec", "ffmpeg_convert_av: waitpid failed errno=%d", errno);
        return NSBC_ERR;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        llog(LOG_WARN, "rec", "ffmpeg_convert_av: ffmpeg failed exit=%d mode=%s fps_a=%.2f fps_b=%.2f wav=%s h264_a=%s h264_b=%s → %s",
             WIFEXITED(status) ? WEXITSTATUS(status) : -1,
             dual ? "dual_hstack" : "single_copy",
             fps_a, fps_b,
             wav_path, h264_a ? h264_a : "-", h264_b ? h264_b : "-", out_path);
        if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
            llog(LOG_ERR, "rec",
                 "ffmpeg_convert_av: ffmpeg not found in PATH (exit 127) — install ffmpeg or check PATH");
        }
        return NSBC_ERR;
    }
    llog(LOG_INFO, "rec", "ffmpeg_convert_av OK mode=%s fps_a=%.2f fps_b=%.2f wav=%s h264_a=%s h264_b=%s → %s",
         dual ? "dual_hstack" : "single_copy",
         fps_a, fps_b,
         wav_path, h264_a ? h264_a : "-", h264_b ? h264_b : "-", out_path);
    return NSBC_OK;
}

/* 复合 key：callid:leg（分腿独立录制，P0 之前单 key 会撞分腿 open） */
static void make_key(char *out, size_t outsz, const char *callid, int leg)
{
    snprintf(out, outsz, "%s:%d", callid, leg);
}

static inline uint32_t callid_hash(const char *s)
{
    uint32_t h = 5381;
    while (*s) h = ((h << 5) + h) + (uint8_t)*s++;
    return h & (REC_BUCKET_CNT - 1);
}

static void reg_put(const char *callid, int leg, rec_sess_t *s,
                    const char *tpl, const char *caller, const char *callee)
{
    char key[REC_CALLID_MAX + 8];
    make_key(key, sizeof(key), callid, leg);
    pthread_mutex_lock(&g_reg_lock);
    uint32_t b = callid_hash(key);
    struct rec_bucket *node = calloc(1, sizeof(*node));
    if (!node) { pthread_mutex_unlock(&g_reg_lock); return; }
    snprintf(node->callid, sizeof(node->callid), "%s", key);
    node->sess = s;
    if (tpl && tpl[0])     snprintf(node->tpl, sizeof(node->tpl), "%s", tpl);
    if (caller && caller[0]) snprintf(node->caller, sizeof(node->caller), "%s", caller);
    if (callee && callee[0]) snprintf(node->callee, sizeof(node->callee), "%s", callee);
    node->next = g_reg[b];
    g_reg[b] = node;
    pthread_mutex_unlock(&g_reg_lock);
}

/* 返回完整 bucket（含 sess + tpl/caller/callee），stop 路径用 */
static struct rec_bucket *reg_get_bucket(const char *callid, int leg)
{
    char key[REC_CALLID_MAX + 8];
    make_key(key, sizeof(key), callid, leg);
    uint32_t b = callid_hash(key);
    struct rec_bucket *n = g_reg[b];
    while (n) {
        if (strcmp(n->callid, key) == 0) return n;
        n = n->next;
    }
    return NULL;
}

static rec_sess_t *reg_get(const char *callid, int leg)
{
    pthread_mutex_lock(&g_reg_lock);
    struct rec_bucket *n = reg_get_bucket(callid, leg);
    pthread_mutex_unlock(&g_reg_lock);
    return n ? n->sess : NULL;
}

/* 公共 API：按 callid+leg 反查 rec_sess_t*（bridge.rec_feed_fn wrapper 用）。
 * 直接调内部 static reg_get；零编译风险：纯 wrapper，不改内部逻辑。 */
rec_sess_t *recording_find_by_callid(const char *callid, int leg)
{
    if (!callid || !callid[0]) return NULL;
    return reg_get(callid, leg);
}

/* Phase 0: bridge rec_feed 回调 —— 从 signaling.c rec_feed_wrapper 搬过来，
 * 内部查 recording 自己的 reg_put/reg_get 表（signaling 不再硬编码桥接 cfg.rec_feed_fn）。
 * bridge_add_rec_feed_hook 注册后，媒体线程每次 payload 自动调这里。
 *
 * ★ 性能关键：recording_open 时已经用 __atomic_store_n 把 sess 挂到 call->rec[leg]，
 * 这里直接 atomic_load 取 —— 零锁、零哈希表、零 strcmp。reg_get 仅在 callctrl 启动/停止路径用。 */
static void recording_rec_feed(void *ud, void *call_key, const void *payload,
                               size_t len, int leg, int pt)
{
    (void)ud;
    b2b_call_t *c = (b2b_call_t *)call_key;
    if (!c || !payload || len == 0) return;
    if (leg < 0 || leg > 1) return;
    /* ★ DIAG: 每次进来都打一条（前 3 次 + 每 500 次），看 sess 有没有 */
    static __thread int di_cnt = 0;
    rec_sess_t *sess = (rec_sess_t *)__atomic_load_n((void **)&c->rec[leg], __ATOMIC_ACQUIRE);
    if (di_cnt++ < 3 || di_cnt % 500 == 0)
        llog(LOG_INFO, "rec", "rec_feed ENTER call=%p leg=%d pt=%u len=%zu sess=%p",
             (void *)c, leg, (unsigned)pt, len, (void *)sess);
    if (!sess) return;
    rec_feed_raw(sess, leg, payload, len, pt);
}

/* Phase 0: dialplan app_record 实现 —— 从 app_registry.c stub 搬到 recording 模块。
 * app_ctx_t 里有 call_key（b2b_call_t*），leg，vars 等。data="start"/"stop"（默认 start）。
 * 直接调 rec_open → reg_put / rec_stop → reg_del，不走 dp_result.rec_action 路径（DP 路径
 * 是 resolve_cb 里按规则批量启停，这里是 app 显式触发单 leg 启停）。 */
static app_rc_t app_record_exec(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!c || !c->call_key) return APP_RC_FAILED;
    b2b_call_t *call = (b2b_call_t *)c->call_key;
    int leg = c->leg;
    if (leg < 0 || leg > 1) return APP_RC_FAILED;

    /* 解析 action："start"(默认) / "stop"
     * data 还可带 per-rule 录音格式："start format=mp4" / "stop format=mp4"。
     * format 覆盖全局 recording.format（仅本通通话生效），存 chan_var rec_fmt。 */
    int action = 1;
    char fmt_override[16] = {0};
    if (data) {
        while (*data == ' ' || *data == '\t') ++data;
        if (strncasecmp(data, "stop", 4) == 0) action = 2;
        else if (strncasecmp(data, "start", 5) == 0) action = 1;
        const char *f = strstr(data, "format=");
        if (f) {
            f += 7;
            size_t i = 0;
            while (f[i] && f[i] != ' ' && f[i] != '\t' && i < sizeof(fmt_override) - 1) {
                fmt_override[i] = (char)tolower((unsigned char)f[i]);
                ++i;
            }
            fmt_override[i] = '\0';
        }
    }
    /* per-rule format 合法值校验 */
    if (fmt_override[0] &&
        strcmp(fmt_override, "wav") != 0 && strcmp(fmt_override, "mp3") != 0 &&
        strcmp(fmt_override, "opus") != 0 && strcmp(fmt_override, "mp4") != 0) {
        llog(LOG_WARN, "rec", "app_record: bad format='%s' (wav|mp3|opus|mp4) — ignored",
             fmt_override);
        fmt_override[0] = '\0';
    }
    if (fmt_override[0] && c->vars)
        chan_var_set(c->vars, leg, "rec_fmt", fmt_override);

    if (action == 1) {
        rec_sess_t *sess = NULL;
        char caller[64], callee[64];
        snprintf(caller, sizeof(caller), "%s", call->leg[0].from[0] ? call->leg[0].from : "");
        snprintf(callee, sizeof(callee), "%s", call->leg[1].to[0]   ? call->leg[1].to   : "");

        /* 从 rec_mgr 拿 base_dir 构造 rec_open_t（新版 rec_open 签名）*/
        rec_mgr_t *mgr = g_ctx ? (rec_mgr_t *)g_ctx->rec_mgr : NULL;
        const rec_mgr_cfg_t *mcfg = mgr ? rec_mgr_get_cfg(mgr) : NULL;
        const char *base = mcfg ? mcfg->base_dir : "/tmp/nsbc/recordings";

        rec_open_t req;
        memset(&req, 0, sizeof(req));
        req.mode = REC_MODE_SINGLE;
        req.leg_mask = (1 << leg);
        req.video = 1;  /* M1+: 两条腿都挂 video sess，rec_stop 各自产出 .h264 */
        snprintf(req.callid, sizeof(req.callid), "%s", call->leg[0].callid);
        snprintf(req.reason, sizeof(req.reason), "app_record");
        snprintf(req.caller, sizeof(req.caller), "%s", caller);
        snprintf(req.callee, sizeof(req.callee), "%s", callee);
        snprintf(req.rec_path_template, sizeof(req.rec_path_template),
                 "{date}/{caller}-{callee}-{callid}.{ext}");
        /* 注意：resolve_rec_path_template 的 {ext} 默认返回 "wav"，
         * recording_apply_dp_action(stop) 里会根据 mgr->cfg.fmt 替换后缀 */

        int rc = rec_open(mgr, &req, &sess);
        if (rc != NSBC_OK || !sess) {
            llog(LOG_WARN, "rec", "app_record start failed callid=%s leg=%d rc=%d",
                 call->leg[0].callid, leg, rc);
            return APP_RC_FAILED;
        }
        reg_put(call->leg[0].callid, leg, sess, base, caller, callee);
        __atomic_store_n((void **)&call->rec[leg], sess, __ATOMIC_RELEASE);
        llog(LOG_INFO, "rec", "app_record START callid=%s leg=%d sess=%p",
             call->leg[0].callid, leg, (void *)sess);
        /* ★ late-start 录像补建视频转码节点（bridge_plan_video_recording 幂等）*/
        {
            bridge_mgr_t *bm = sig_bridge_instance(g_ctx);
            if (bm) {
                int rc = bridge_plan_video_recording(bm, call);
                if (rc != NSBC_OK) {
                    llog(LOG_WARN, "rec",
                         "app_record: video_plan callid=%s rc=%d",
                         call->leg[0].callid, rc);
                }
            }
        }
    } else {
        rec_sess_t *sess = recording_find_by_callid(call->leg[0].callid, leg);
        if (sess) {
            char final_path[512]; uint64_t bytes = 0;
            /* M1: rec_stop 会 free sess —— 视频路径必须先取出来 */
            char video_path[REC_PATH_MAX] = {0};
            uint64_t vframes = rec_video_frames(sess);
            const char *vp = rec_video_path(sess);
            if (vp && vp[0])
                snprintf(video_path, sizeof(video_path), "%s", vp);
            reg_del(call->leg[0].callid, leg);
            /* ★ R2 P0 fix: 先 atomic_exchange(NULL) 再 rec_stop(free)。
             * 如果 feed 还在跑，exchange 让 call->rec[leg] 立刻变 NULL，
             * 后续 feed 从 call->rec[leg] 取 sess 会拿到 NULL → 跳过。
             * 已经在跑的 feed 因 closing=1 快路径 skip，不会碰 sess。 */
            (void)__atomic_exchange_n((void **)&call->rec[leg], NULL, __ATOMIC_RELEASE);
            rec_stop(sess, final_path, sizeof(final_path), &bytes);
            llog(LOG_INFO, "rec", "app_record STOP callid=%s leg=%d path=%s bytes=%llu",
                 call->leg[0].callid, leg, final_path, (unsigned long long)bytes);

            /* ★ per-rule / global 录音格式：非 wav → ffmpeg 后处理转码。
             * 优先级：chan_var rec_fmt（per-rule "format=mp4"）> 全局 recording.format */
            rec_fmt_t fmt = REC_FMT_WAV_PCM;
            {
                char fv[16] = "";
                if (c->vars &&
                    chan_var_get(c->vars, leg, "rec_fmt", fv, sizeof(fv)) == NSBC_OK && fv[0]) {
                    if      (!strcmp(fv, "mp3"))  fmt = REC_FMT_MP3;
                    else if (!strcmp(fv, "mp4"))  fmt = REC_FMT_MP4_AAC;
                    else if (!strcmp(fv, "opus")) fmt = REC_FMT_OGG_OPUS;
                } else if (g_ctx && g_ctx->cfg) {
                    const char *fmt_s = NULL;
                    if (cfg_get_str(g_ctx->cfg, "recording.format", &fmt_s, NULL) == NSBC_OK && fmt_s) {
                        if      (!strcmp(fmt_s, "mp3"))  fmt = REC_FMT_MP3;
                        else if (!strcmp(fmt_s, "mp4"))  fmt = REC_FMT_MP4_AAC;
                        else if (!strcmp(fmt_s, "opus")) fmt = REC_FMT_OGG_OPUS;
                    }
                }
            }
            if (video_path[0] && final_path[0]) {
                /* M1: 有视频轨 → 无视 fmt 配置，直接 wav+h264 → mp4
                 * （-c:v copy -c:a aac — H.264 直存不转码，M2 再做 VP8 转码） */
                char out_path[512];
                snprintf(out_path, sizeof(out_path), "%s", final_path);
                char *dot = strrchr(out_path, '.');
                if (dot) snprintf(dot, sizeof(out_path) - (size_t)(dot - out_path), ".mp4");
                double dur = wav_duration_sec(final_path);
                double fps = rec_fps_clamp(vframes, dur);
                llog(LOG_INFO, "rec", "app_record AV-MUX leg=%d dur=%.1fs frames=%llu fps=%.2f",
                     leg, dur, (unsigned long long)vframes, fps);
                if (ffmpeg_convert_av(final_path, video_path, NULL, fps, fps, out_path) == NSBC_OK) {
                    /* 调试期保留中间文件（同 stop 路径说明） */
                    llog(LOG_INFO, "rec",
                         "app_record AV-MUX callid=%s leg=%d → mp4 (intermediates kept: %s, %s)",
                         call->leg[0].callid, leg, final_path, video_path);
                } else {
                    llog(LOG_WARN, "rec",
                         "app_record AV-MUX failed callid=%s leg=%d — keeping WAV+H264",
                         call->leg[0].callid, leg);
                }
            } else if (fmt != REC_FMT_WAV_PCM && final_path[0]) {
                const char *target_ext = rec_fmt_ext(fmt);
                char out_path[512];
                snprintf(out_path, sizeof(out_path), "%s", final_path);
                char *dot = strrchr(out_path, '.');
                if (dot) snprintf(dot, sizeof(out_path) - (size_t)(dot - out_path),
                                  ".%s", target_ext);
                if (ffmpeg_convert(final_path, out_path, fmt) == NSBC_OK) {
                    llog(LOG_INFO, "rec", "app_record CONVERT callid=%s leg=%d → .%s",
                         call->leg[0].callid, leg, target_ext);
                    unlink(final_path);  /* 删中间 WAV */
                } else {
                    llog(LOG_WARN, "rec", "app_record CONVERT failed callid=%s leg=%d — keeping WAV",
                         call->leg[0].callid, leg);
                }
            }
        }
    }
    return APP_RC_OK;
}

static app_rc_t app_record_session_exec(app_ctx_t *c, const char *data, void *ud)
{
    (void)data; (void)ud;
    if (!c || !c->call_key) return APP_RC_FAILED;
    b2b_call_t *call = (b2b_call_t *)c->call_key;
    app_ctx_t sub = *c;
    sub.leg = 0; app_record_exec(&sub, "start", NULL);
    sub.leg = 1; app_record_exec(&sub, "start", NULL);
    llog(LOG_INFO, "rec", "app_record_session callid=%s both legs", call->leg[0].callid);
    return APP_RC_OK;
}

/* bridge_add_rec_feed_hook 返回的 hook 节点指针（fini 时传 bridge_remove_rec_feed_hook）*/

static void reg_del(const char *callid, int leg)
{
    char key[REC_CALLID_MAX + 8];
    make_key(key, sizeof(key), callid, leg);
    pthread_mutex_lock(&g_reg_lock);
    uint32_t b = callid_hash(key);
    struct rec_bucket **pp = &g_reg[b];
    while (*pp) {
        if (strcmp((*pp)->callid, key) == 0) {
            struct rec_bucket *dead = *pp;
            *pp = dead->next;
            free(dead);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_reg_lock);
}

/* strip base_dir 前缀 → rec_path_out 永远是录音根下的相对路径
 * 不管 YAML 里 recording.path 写 "./recordings"、"../recordings" 还是绝对路径，
 * CDR 里存的 rec_path 都应该是 "20261011/caller-callee-callid.wav" 这种格式。
 * 这样前端拼 /recordings/ + rec_path → URL，后端 root.join(rec_path) → 文件，
 * 两端都不需要知道 base_dir 叫什么名字。 */
static const char *strip_base_dir(const char *path, const char *base_dir)
{
    if (!base_dir || !base_dir[0] || !path) return path;
    size_t bd_len = strlen(base_dir);
    if (strncmp(path, base_dir, bd_len) == 0) {
        const char *p = path + bd_len;
        if (*p == '/') p++;   /* 去掉 base_dir 后的那个 '/' */
        return p;
    }
    return path;
}

/* ---------- dp action handler ---------- */

/* dp_result.rec_action 取值：
 *   0 = 不动作（默认）
 *   1 = start recording（dialplan 触发开启）
 *   2 = stop recording（dialplan 触发停止，常见于 hangup_any 兜底） */
int recording_apply_dp_action(rec_mgr_t *mgr, uint8_t rec_action,
                              const char *callid, const char *reason,
                              const char *rec_path_template,
                              const char *rec_fmt,
                              const char *caller, const char *callee,
                              char *rec_path_out, size_t path_cap)
{
    if (rec_path_out && path_cap > 0) rec_path_out[0] = '\0';
    if (mgr == NULL || callid == NULL || callid[0] == '\0')
        return NSBC_INVAL;
    if (rec_action == 0) return NSBC_OK;

    if (rec_action == 1) { /* start — 分腿独立录制 + 透传路径模板 */
        for (int leg = 0; leg < 2; ++leg) {
            if (reg_get(callid, leg) != NULL) continue;
            rec_open_t req = { 0 };
            snprintf(req.callid, sizeof(req.callid), "%s", callid);
            snprintf(req.reason, sizeof(req.reason), "%s",
                     reason ? reason : "dialplan");
            req.mode = REC_MODE_SINGLE;
            req.leg_mask = (leg == 0) ? 1 : 2;
            req.video = 1;  /* M1+: 两条腿都挂 video sess */
            /* REQ-REC-007：路径模板变量透传 */
            if (rec_path_template && rec_path_template[0])
                snprintf(req.rec_path_template, sizeof(req.rec_path_template), "%s", rec_path_template);
            if (caller && caller[0])
                snprintf(req.caller, sizeof(req.caller), "%s", caller);
            if (callee && callee[0])
                snprintf(req.callee, sizeof(req.callee), "%s", callee);

            rec_sess_t *s = NULL;
            int rc = rec_open(mgr, &req, &s);
            if (rc != NSBC_OK) {
                llog(LOG_WARN, "rec", "recording_apply start leg=%d rc=%d callid=%s", leg, rc, callid);
            } else {
                reg_put(callid, leg, s, rec_path_template, caller, callee);
                llog(LOG_INFO, "rec", "recording START leg=%d (%s) callid=%s reason=%s",
                         leg, leg == 0 ? "A" : "B", callid, req.reason);
            }
        }
        return NSBC_OK;
    }

    if (rec_action == 2) { /* stop — 双腿停 → 合并成 stereo mix → 删 mono 中间文件 */
        int rc_all = NSBC_OK;
        char a_path[REC_PATH_MAX] = {0}, b_path[REC_PATH_MAX] = {0};
        const rec_mgr_cfg_t *mcfg = rec_mgr_get_cfg(mgr);
        const char *bd = mcfg ? mcfg->base_dir : "";

        /* ★ HOT-RELOAD: recording.format 是 CGF_HOT —— 每次 stop 从 YAML 重读，
         *   YAML reload 后下次录音自动用新格式，不用重启 nsbcd。 */
        rec_fmt_t live_fmt = mcfg ? mcfg->fmt : REC_FMT_WAV_PCM;
        if (g_ctx && g_ctx->cfg) {
            const char *fmt_s = NULL;
            if (cfg_get_str(g_ctx->cfg, "recording.format", &fmt_s, NULL) == NSBC_OK && fmt_s) {
                if (strcmp(fmt_s, "mp3") == 0)      live_fmt = REC_FMT_MP3;
                else if (strcmp(fmt_s, "mp4") == 0) live_fmt = REC_FMT_MP4_AAC;
                else if (strcmp(fmt_s, "opus") == 0) live_fmt = REC_FMT_OGG_OPUS;
                else                                 live_fmt = REC_FMT_WAV_PCM;
            }
        }
        /* §19 rec_fmt: 规则级格式覆盖全局 —— 优先级 rec_fmt > 全局 > wav */
        if (rec_fmt && rec_fmt[0]) {
            if      (!strcmp(rec_fmt, "mp3"))  live_fmt = REC_FMT_MP3;
            else if (!strcmp(rec_fmt, "mp4"))  live_fmt = REC_FMT_MP4_AAC;
            else if (!strcmp(rec_fmt, "opus")) live_fmt = REC_FMT_OGG_OPUS;
            else if (!strcmp(rec_fmt, "wav"))  live_fmt = REC_FMT_WAV_PCM;
        }
        llog(LOG_DEBUG, "rec", "recording STOP callid=%s live_fmt=%d (%s) rule_fmt=%s",
             callid, live_fmt, rec_fmt_ext(live_fmt),
             (rec_fmt && rec_fmt[0]) ? rec_fmt : "(global)");

        /* REQ-REC-007：先从 bucket 拿模板/caller/callee（rec_stop 会 free sess）
         * 入参可能为 NULL（hangup/call_destroy 兜底路径没传）—— fallback 用 bucket 缓存 */
        char sess_tpl[128] = {0}, sess_caller[64] = {0}, sess_callee[64] = {0};
        pthread_mutex_lock(&g_reg_lock);
        struct rec_bucket *b0 = reg_get_bucket(callid, 0);
        if (b0) {
            snprintf(sess_tpl, sizeof(sess_tpl), "%s", b0->tpl);
            snprintf(sess_caller, sizeof(sess_caller), "%s", b0->caller);
            snprintf(sess_callee, sizeof(sess_callee), "%s", b0->callee);
        }
        pthread_mutex_unlock(&g_reg_lock);

        /* M1+: 两条腿视频路径在 rec_stop(free) 前取出 */
        char video_paths[2][REC_PATH_MAX] = {{0}};
        uint64_t video_frames[2] = {0, 0};
        for (int leg = 0; leg < 2; ++leg) {
            rec_sess_t *s = reg_get(callid, leg);
            if (s == NULL) continue;
            const char *vp = rec_video_path(s);
            video_frames[leg] = rec_video_frames(s);
            if (vp && vp[0])
                snprintf(video_paths[leg], sizeof(video_paths[leg]), "%s", vp);
            char final_path[REC_PATH_MAX];
            uint64_t bytes = 0;
            int rc = rec_stop(s, final_path, sizeof(final_path), &bytes);
            reg_del(callid, leg);
            if (rc != NSBC_OK) rc_all = rc;
            if (final_path[0]) {
                if (leg == 0) snprintf(a_path, sizeof(a_path), "%s", final_path);
                else          snprintf(b_path, sizeof(b_path), "%s", final_path);
            }
            llog(LOG_INFO, "rec", "recording STOP leg=%d callid=%s rc=%d path=%s bytes=%llu",
                     leg, callid, rc, final_path, (unsigned long long)bytes);
        }

        /* 模板参数 fallback：入参有就用入参，没有就用 bucket 里 start 时缓存的 */
        const char *tpl = (rec_path_template && rec_path_template[0]) ? rec_path_template : sess_tpl;
        const char *cal = (caller && caller[0]) ? caller : sess_caller;
        const char *cl  = (callee && callee[0]) ? callee : sess_callee;
        llog(LOG_INFO, "rec", "recording MERGE tpl='%s' caller='%s' callee='%s'",
             tpl ? tpl : "", cal ? cal : "", cl ? cl : "");

        /* REQ-REC-008：合并两条 mono → stereo mix（A=左 B=右） */
        if (a_path[0] && b_path[0]) {
            /* 目录用 a_path 的目录（rec_open 已确保存在） */
            char mix_dir[REC_PATH_MAX];
            snprintf(mix_dir, sizeof(mix_dir), "%s", a_path);
            char *sl = strrchr(mix_dir, '/');
            if (sl) *sl = '\0';

            /* 模板只生成文件名部分（不传 base_dir，函数会自动加 date 前缀，
             * 但如果模板自己带了目录路径我们就只取最后一段文件名） */
            char mix_name[REC_PATH_MAX];
            resolve_rec_path_template(mix_name, sizeof(mix_name),
                                      tpl, cal, cl,
                                      callid, "");  // base_dir="" → 走默认 "./"
            /* 如果 mix_name 带了目录路径（模板里写了 path/name），提取最后的文件名 */
            char *last_sl = strrchr(mix_name, '/');
            if (last_sl) {
                /* 确保路径分隔符和系统一致，用最后一段作文件名 */
                char *fname = last_sl + 1;
                if (fname[0]) snprintf(mix_name, sizeof(mix_name), "%s", fname);
            }

            char mix_path[REC_PATH_MAX];
            snprintf(mix_path, sizeof(mix_path), "%s/%s", mix_dir, mix_name);

            if (merge_stereo_wav(a_path, b_path, mix_path) == NSBC_OK) {
                /* ★ 调试期保留 mono A/B WAV —— 音频问题定位需逐腿对照 */
                llog(LOG_INFO, "rec",
                     "recording MERGE callid=%s mix=%s (mono kept: %s, %s)",
                     callid, mix_path, a_path, b_path);

                /* ★ M1+ 视频轨优先：mix WAV + 一或两条 H.264 → mp4
                 * 无视 live_fmt —— 视频必须 mp4 容器；h264_b 存在则合成双 video track */
                if (video_paths[0][0] || video_paths[1][0]) {
                    char final_path[REC_PATH_MAX];
                    snprintf(final_path, sizeof(final_path), "%s", mix_path);
                    char *dot = strrchr(final_path, '.');
                    if (dot) snprintf(dot, sizeof(final_path) - (dot - final_path), ".mp4");
                    /* ★ 帧数/音频时长 → 真实 fps：raw .h264 无时间戳，
                     * 默认 25fps demux 会把变速率流压短 → 画面提前静止 */
                    double dur = wav_duration_sec(mix_path);
                    double fps_a = rec_fps_clamp(video_frames[0], dur);
                    double fps_b = rec_fps_clamp(video_frames[1], dur);
                    llog(LOG_INFO, "rec",
                         "recording AV-MUX callid=%s dur=%.1fs frames=%llu/%llu fps=%.2f/%.2f",
                         callid, dur,
                         (unsigned long long)video_frames[0],
                         (unsigned long long)video_frames[1], fps_a, fps_b);
                    int rc_av = ffmpeg_convert_av(mix_path,
                                                  video_paths[0][0] ? video_paths[0] : NULL,
                                                  video_paths[1][0] ? video_paths[1] : NULL,
                                                  fps_a, fps_b,
                                                  final_path);
                    if (rc_av == NSBC_OK) {
                        /* ★ 调试期保留中间文件（mix WAV + 两条腿 .h264）：
                         * 录音问题定位全靠中间产物对照（2026-11-12 两轮取证
                         * 均因中间文件被删而受阻）。功能调稳后恢复删除。 */
                        llog(LOG_INFO, "rec",
                             "recording AV-MUX callid=%s → mp4 (intermediates kept: %s, %s, %s)",
                             callid, mix_path,
                             video_paths[0][0] ? video_paths[0] : "-",
                             video_paths[1][0] ? video_paths[1] : "-");
                        if (rec_path_out && path_cap > 0)
                            snprintf(rec_path_out, path_cap, "%s", strip_base_dir(final_path, bd));
                    } else {
                        llog(LOG_WARN, "rec",
                             "recording AV-MUX failed callid=%s — keeping WAV+H264", callid);
                        if (rec_path_out && path_cap > 0)
                            snprintf(rec_path_out, path_cap, "%s", strip_base_dir(mix_path, bd));
                    }
                } else if (live_fmt != REC_FMT_WAV_PCM) {
                    const char *target_ext = rec_fmt_ext(live_fmt);
                    char final_path[REC_PATH_MAX];
                    /* 把 mix_path 最后的 .wav 替换成目标后缀 */
                    snprintf(final_path, sizeof(final_path), "%s", mix_path);
                    char *dot = strrchr(final_path, '.');
                    if (dot) snprintf(dot, sizeof(final_path) - (dot - final_path), ".%s", target_ext);

                    if (ffmpeg_convert(mix_path, final_path, live_fmt) == NSBC_OK) {
                        llog(LOG_INFO, "rec", "recording CONVERT callid=%s → .%s (mix kept)", callid, target_ext);
                        if (rec_path_out && path_cap > 0)
                            snprintf(rec_path_out, path_cap, "%s", strip_base_dir(final_path, bd));
                    } else {
                        llog(LOG_WARN, "rec", "recording CONVERT failed callid=%s — keeping WAV", callid);
                        if (rec_path_out && path_cap > 0)
                            snprintf(rec_path_out, path_cap, "%s", strip_base_dir(mix_path, bd));
                    }
                } else {
                    if (rec_path_out && path_cap > 0)
                        snprintf(rec_path_out, path_cap, "%s", strip_base_dir(mix_path, bd));
                }
            } else {
                llog(LOG_WARN, "rec", "recording MERGE failed callid=%s — mono files kept", callid);
                if (rec_path_out && b_path[0] && path_cap > 0)
                    snprintf(rec_path_out, path_cap, "%s", strip_base_dir(b_path, bd));
            }
        } else if (a_path[0] || b_path[0]) {
            /* 单 leg：只有一条 mono WAV —— M1+ 有视频轨则 wav+h264 → mp4
             * （双腿 mono 合并时已走上面 mix 路径）
             * 修复 Bug 1: 覆盖只有 B 腿音频存在的 case（之前只处理 a_path[0]）
             * 修复 Bug 2: 视频腿对齐音频腿 —— 有音频的那条腿的 h264 优先 */
            const char *audio = a_path[0] ? a_path : b_path;
            /* 视频腿对齐：优先选 audio 同腿的 h264；没有则退回另一条腿 */
            const char *h264_same = a_path[0]
                ? (video_paths[0][0] ? video_paths[0] : NULL)
                : (video_paths[1][0] ? video_paths[1] : NULL);
            const char *h264_other = a_path[0]
                ? (video_paths[1][0] ? video_paths[1] : NULL)
                : (video_paths[0][0] ? video_paths[0] : NULL);

            if (video_paths[0][0] || video_paths[1][0]) {
                char final_path[REC_PATH_MAX];
                snprintf(final_path, sizeof(final_path), "%s", audio);
                char *dot = strrchr(final_path, '.');
                if (dot) snprintf(dot, sizeof(final_path) - (dot - final_path), ".mp4");
                /* h264_a 放同腿视频，h264_b 放另一条（可能为 NULL）—— ffmpeg_convert_av
                 * 单视频分支优先 h264_a；双视频时走 hstack 左右并排。
                 * ★ 帧数/音频时长 → 真实 fps（同双腿 mix 路径）：
                 * h264_same 恒占 h264_a 槽位 → fps_a 恒用同腿帧率 */
                double dur_mono = wav_duration_sec(audio);
                double fps_same = rec_fps_clamp(
                    a_path[0] ? video_frames[0] : video_frames[1], dur_mono);
                double fps_other = rec_fps_clamp(
                    a_path[0] ? video_frames[1] : video_frames[0], dur_mono);
                int rc_av = ffmpeg_convert_av(audio, h264_same, h264_other,
                                              fps_same, fps_other,
                                              final_path);
                if (rc_av == NSBC_OK) {
                    /* 调试期保留中间文件（同上） */
                    llog(LOG_INFO, "rec",
                         "recording AV-MUX mono callid=%s → mp4 (intermediates kept)", callid);
                    if (rec_path_out && path_cap > 0)
                        snprintf(rec_path_out, path_cap, "%s", strip_base_dir(final_path, bd));
                } else {
                    llog(LOG_WARN, "rec",
                         "recording AV-MUX mono failed callid=%s — keeping WAV+H264", callid);
                    if (rec_path_out && path_cap > 0)
                        snprintf(rec_path_out, path_cap, "%s", strip_base_dir(audio, bd));
                }
            } else if (live_fmt != REC_FMT_WAV_PCM) {
                const char *target_ext = rec_fmt_ext(live_fmt);
                char final_path[REC_PATH_MAX];
                snprintf(final_path, sizeof(final_path), "%s", audio);
                char *dot = strrchr(final_path, '.');
                if (dot) snprintf(dot, sizeof(final_path) - (dot - final_path), ".%s", target_ext);

                if (ffmpeg_convert(audio, final_path, live_fmt) == NSBC_OK) {
                    llog(LOG_INFO, "rec", "recording CONVERT mono callid=%s → .%s", callid, target_ext);
                    unlink(audio);
                    if (rec_path_out && path_cap > 0)
                        snprintf(rec_path_out, path_cap, "%s", strip_base_dir(final_path, bd));
                } else {
                    llog(LOG_WARN, "rec", "recording CONVERT mono failed callid=%s — keeping WAV", callid);
                    if (rec_path_out && path_cap > 0)
                        snprintf(rec_path_out, path_cap, "%s", strip_base_dir(audio, bd));
                }
            } else {
                if (rec_path_out && path_cap > 0)
                    snprintf(rec_path_out, path_cap, "%s", strip_base_dir(audio, bd));
            }
        }

        /* ★ 路径链诊断日志 —— 帮助定位 Web 侧 404 */
        if (rec_path_out && path_cap > 0 && rec_path_out[0]) {
            llog(LOG_INFO, "rec",
                 "rec_path_chain: bd='%s' a='%s' b='%s' → strip='%s'",
                 bd,
                 a_path[0] ? a_path : "-",
                 b_path[0] ? b_path : "-",
                 rec_path_out);
        }

        return rc_all;
    }

    return NSBC_INVAL;
}

/* media 快路径喂帧 — callctrl/bridge 的 PCM 回调里调用。
 * leg=-1 表示上层已合并好双腿（MIXED 模式）。分腿独立录制后本函数保留兼容性，
 * 实际媒体桥 raw 路径用 rec_feed_raw + call->rec[leg] 直接分发。 */
int recording_feed_frame(const char *callid, int leg, const media_frame_t *frm)
{
    int l = (leg < 0) ? 0 : leg;
    rec_sess_t *s = reg_get(callid, l);
    if (s == NULL && leg < 0) s = reg_get(callid, 1); /* fallback */
    if (s == NULL) return NSBC_OK;
    return rec_feed(s, leg, frm);
}

/* ---------- module init / fini ---------- */

static int recording_init(struct nsbc_ctx *ctx)
{
    llog(LOG_ERR, "rec", "★★★ recording_init ENTER ctx=%p (DEBUG FOR REC FEED HOOK) ★★★", (void *)ctx);
    if (ctx == NULL) return NSBC_INVAL;

    rec_mgr_cfg_t mc = { 0 };
    snprintf(mc.base_dir, sizeof(mc.base_dir), "/var/lib/nsbc/recordings");
    mc.fmt = REC_FMT_WAV_PCM;
    mc.rate = 8000;
    mc.channels = 1;
    mc.max_concurrent = 128;
    mc.encrypt_rest = 0;
    mc.max_bytes = 512ULL * 1024 * 1024;

    if (ctx->cfg) {
        const char *s;
        int v;
        long lv;
        (void)cfg_get_str(ctx->cfg, "recording.path", &s, NULL);
        if (s && s[0]) {
            /* recording.path 相对 nsbcd 二进制所在目录解析（对齐 nsbc-web）
             * 绝对路径原样返回；相对路径拼 exe_dir。 */
            if (s[0] == '/') {
                snprintf(mc.base_dir, sizeof(mc.base_dir), "%s", s);
            } else {
                char exe_dir[PATH_MAX] = "";
                char resolved[PATH_MAX];
                ssize_t len = readlink("/proc/self/exe", exe_dir, sizeof(exe_dir) - 1);
                if (len > 0) {
                    exe_dir[len] = '\0';
                    char *sl = strrchr(exe_dir, '/');
                    if (sl) *sl = '\0';
                    if (exe_dir[0]) {
                        snprintf(resolved, sizeof(resolved), "%s/%s", exe_dir, s);
                        snprintf(mc.base_dir, sizeof(mc.base_dir), "%s", resolved);
                    } else {
                        snprintf(mc.base_dir, sizeof(mc.base_dir), "%s", s);
                    }
                } else {
                    snprintf(mc.base_dir, sizeof(mc.base_dir), "%s", s);
                }
            }
        }

        (void)cfg_get_bool(ctx->cfg, "recording.encrypt", &v, NULL);
        mc.encrypt_rest = v ? 1 : 0;

        (void)cfg_get_int(ctx->cfg, "recording.max_concurrent", &lv, NULL);
        if (lv > 0 && lv < 4096) mc.max_concurrent = (int)lv;

        (void)cfg_get_int(ctx->cfg, "recording.max_mb_per_file", &lv, NULL);
        if (lv > 0) mc.max_bytes = (uint64_t)lv * 1024 * 1024;

        (void)cfg_get_str(ctx->cfg, "recording.format", &s, NULL);
        if (s) {
            if (strcmp(s, "opus") == 0)      mc.fmt = REC_FMT_OGG_OPUS;
            else if (strcmp(s, "mp3") == 0)  mc.fmt = REC_FMT_MP3;
            else if (strcmp(s, "mp4") == 0)  mc.fmt = REC_FMT_MP4_AAC;
            else                              mc.fmt = REC_FMT_WAV_PCM;
        }
    }

    rec_mgr_t *mgr = NULL;
    int rc = rec_mgr_create(&mc, &mgr);
    if (rc != NSBC_OK) {
        llog(LOG_WARN, "rec", "recording_init rec_mgr_create failed rc=%d — recording disabled", rc);
        return NSBC_OK;
    }
    ctx->rec_mgr = mgr;

    /* M1: 启动全局 rec_writer 线程（视频 .h264 异步写盘；音频仍走同步 buffered fwrite） */
    rc = rec_video_writer_start();
    if (rc != NSBC_OK)
        llog(LOG_WARN, "rec", "rec_video_writer_start failed rc=%d — video recording disabled", rc);

    llog(LOG_INFO, "rec", "recording init OK base=%s fmt=%s concurrent=%d",
             mc.base_dir, mc.fmt == REC_FMT_WAV_PCM ? "wav" : "opus", mc.max_concurrent);

    /* Phase 0: 自注册 bridge rec_feed hook（替代 signaling.c cfg.rec_feed_fn 硬编码）*/
    g_ctx = ctx;
    bridge_mgr_t *br = sig_bridge_instance(ctx);
    if (br) {
        g_rec_bridge_hook = bridge_add_rec_feed_hook(br, recording_rec_feed, NULL);
        if (g_rec_bridge_hook)
            llog(LOG_INFO, "rec", "Phase 0: bridge rec_feed_hook registered bridge=%p", (void *)br);
        else
            llog(LOG_WARN, "rec", "Phase 0: bridge_add_rec_feed_hook returned NULL");
    } else {
        llog(LOG_WARN, "rec", "Phase 0: sig_bridge_instance() null — bridge hook skipped (OAM restart?)");
    }

    /* Phase 0: 自注册 dialplan apps — recording 模块自己实装 record/record_session，
     * app_registry.c builtin_apps[] 里移除 stub 占位 */
    app_reg_t *reg = dp_sleep_app_reg();
    if (reg) {
        app_desc_t rec_desc = {
            .name = "record",
            .help = "启动/停止当前 leg 录音（data=start|stop，默认 start）",
            .fn   = app_record_exec,
            .ud   = NULL,
        };
        app_desc_t rs_desc = {
            .name = "record_session",
            .help = "启动整条通话全生命周期录音（A+B 双 leg）",
            .fn   = app_record_session_exec,
            .ud   = NULL,
        };
        int arc1 = app_register(reg, &rec_desc);
        int arc2 = app_register(reg, &rs_desc);
        llog(LOG_INFO, "rec", "Phase 0: app_register record=%d record_session=%d", arc1, arc2);
    } else {
        llog(LOG_WARN, "rec", "Phase 0: dp_sleep_app_reg() null — apps not registered");
    }

    return NSBC_OK;
}

static void recording_fini(struct nsbc_ctx *ctx)
{
    /* Phase 0: 先清理自注册（rec_mgr_destroy 之前，因为 bridge hook 回调还需要 rec_mgr）*/
    if (g_rec_bridge_hook && ctx) {
        bridge_mgr_t *br = sig_bridge_instance(ctx);
        if (br) {
            bridge_remove_rec_feed_hook(br, g_rec_bridge_hook);
            llog(LOG_INFO, "rec", "Phase 0: bridge rec_feed_hook removed");
        }
        g_rec_bridge_hook = NULL;
    }
    app_reg_t *reg = dp_sleep_app_reg();
    if (reg) {
        app_unregister(reg, "record");
        app_unregister(reg, "record_session");
        llog(LOG_INFO, "rec", "Phase 0: apps unregistered");
    }

    /* 兜底：所有未 stop 的 sess 强制 stop（掉电恢复前 flush 落盘） */
    if (ctx) {
        for (size_t b = 0; b < REC_BUCKET_CNT; ++b) {
            struct rec_bucket *n = g_reg[b];
            while (n) {
                struct rec_bucket *next = n->next;
                rec_stop(n->sess, NULL, 0, NULL);
                free(n);
                n = next;
            }
            g_reg[b] = NULL;
        }
        /* M1: 所有 sess 已 rec_stop（pending drain 完）→ 现在才能停 writer 线程。
         * 顺序反了会导致 rec_stop 等 pending=0 永远等不到 → 卡死 fini。 */
        rec_video_writer_stop();

        if (ctx->rec_mgr) {
            rec_mgr_destroy((rec_mgr_t *)ctx->rec_mgr);
            ctx->rec_mgr = NULL;
        }
    }
    g_ctx = NULL;
}

/* ---------- dp_rule_t.rec_action 字符串解析 ----------
 *
 * 支持以下 dialplan 规则属性语法（trim 前后空白 + case-insensitive）：
 *   recording=start       → 1
 *   recording=stop        → 2
 *   recording             → 1（只有键名，没值默认 start）
 *   其他 / 空             → 0 */
uint8_t recording_parse_action(const char *s)
{
    if (s == NULL) return 0;
    /* 去前后空白 */
    while (*s == ' ' || *s == '\t') ++s;
    const char *end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t')) --end;
    size_t len = (size_t)(end - s);
    if (len == 0) return 0;

    /* 直接是 recording / recording=start / recording=stop 形式 */
    if ((len >= 9 && strncasecmp(s, "recording", 9) == 0)) {
        if (len == 9) return 1;                               /* recording → start */
        if (s[9] == '=' || s[9] == ':') {
            const char *v = s + 10;
            if (strncasecmp(v, "start", 5) == 0) return 1;
            if (strncasecmp(v, "stop", 4) == 0) return 2;
        }
        return 0;
    }
    return 0;
}

NSBC_MOD0_CAT(recording, 1, MOD_L_FINAL, 0, MOD_CAT_MEDIA_BUG, recording_init, recording_fini);

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
