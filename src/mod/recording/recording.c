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

/* sig_bridge_instance() 定义在 signaling.c（0 参数），与定义保持严格 ABI 一致 */
extern bridge_mgr_t *sig_bridge_instance(void);

#include <pthread.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>   /* unlink() */
#include <limits.h>
#include <stddef.h>
#include <ctype.h>
#include <errno.h>      /* ffmpeg fork/waitpid 诊断 */
#include <sys/wait.h>   /* waitpid — ffmpeg 后处理 */
#include <fcntl.h>      /* open /dev/null（子进程） */
#include <signal.h>     /* kill/SIGKILL（超时收尸） */
#include <time.h>       /* clock_gettime / nanosleep */
extern char **environ;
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
static int g_rec_stopping = 0;   /* __atomic：fini 置 1 拒新启动/新投递 */

/* forward declarations（文件后半段定义，前半段要用）*/
static struct rec_bucket *reg_take(const char *callid, int leg);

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
static char g_ff_bin[PATH_MAX];  /* worker 线程内预解析一次，fork 后子进程不再查 PATH */
static volatile int g_ff_stop = 0;  /* __atomic：fini 置 1 立即中止在跑 ffmpeg */

static const char *ff_find_binary(void)
{
    if (g_ff_bin[0]) return g_ff_bin;
    const char *path = getenv("PATH");
    char cand[PATH_MAX];
    if (path) {
        const char *p = path;
        while (*p) {
            const char *colon = strchr(p, ':');
            size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
            if (dlen > 0 && dlen < sizeof(cand) - 10) {
                int n = snprintf(cand, sizeof(cand), "%.*s/ffmpeg",
                                 (int)dlen, p);
                if (n > 0 && (size_t)n < sizeof(cand) && access(cand, X_OK) == 0) {
                    snprintf(g_ff_bin, sizeof(g_ff_bin), "%.*s", (int)sizeof(g_ff_bin) - 1, cand);
                    return g_ff_bin;
                }
            }
            if (!colon) break;
            p = colon + 1;
        }
    }
    static const char *fallbacks[] = { "/usr/bin/ffmpeg", "/usr/local/bin/ffmpeg", "/bin/ffmpeg" };
    for (size_t i = 0; i < sizeof(fallbacks) / sizeof(fallbacks[0]); ++i) {
        if (access(fallbacks[i], X_OK) == 0) {
            snprintf(g_ff_bin, sizeof(g_ff_bin), "%.*s", (int)sizeof(g_ff_bin) - 1, fallbacks[i]);
            return g_ff_bin;
        }
    }
    return "ffmpeg";  /* execve 找不到即 _exit(127)，不阻塞 */
}

/* 有界等待子进程退出：只在 recording 专属后处理 worker 线程内调用（严禁在
 * reactor / ctx->tw ticker 线程调用本函数——后者任何等待都不行）。
 * 轮询 WNOHANG + 10ms 短 nanosleep；超 deadline 或收到停止信号则 SIGKILL 并无阻塞收尸。 */
static int ff_wait_child(pid_t pid, uint64_t budget_ms)
{
    struct timespec ts0;
    clock_gettime(CLOCK_MONOTONIC, &ts0);
    uint64_t deadline = (uint64_t)ts0.tv_sec * 1000ULL +
                        (uint64_t)ts0.tv_nsec / 1000000ULL + budget_ms;
    int killed = 0;
    for (;;) {
        int status = 0;
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            if (killed) return NSBC_ERR;
            if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return NSBC_OK;
            return WIFEXITED(status) && WEXITSTATUS(status) == 127 ? -127 : NSBC_ERR;
        }
        if (w < 0 && errno != EINTR) return NSBC_ERR;

        clock_gettime(CLOCK_MONOTONIC, &ts0);
        uint64_t now = (uint64_t)ts0.tv_sec * 1000ULL +
                       (uint64_t)ts0.tv_nsec / 1000000ULL;
        if (!killed) {
            if (now >= deadline || __atomic_load_n(&g_ff_stop, __ATOMIC_ACQUIRE)) {
                kill(pid, SIGKILL);  /* 超时/卸载：直接 SIGKILL */
                killed = 1;
                /* SIGKILL 后短预算内确认收尸防僵尸 */
                deadline = now + 3000ULL;
            }
        } else if (now >= deadline) {
            /* 极端 D 状态不可中断：不再卡死 fini/ worker，交由 init 兜底收尸 */
            llog(LOG_ERR, "rec", "ff_wait_child: child pid=%d unreapable after SIGKILL", (int)pid);
            return NSBC_ERR;
        }
        struct timespec req = { 0, 10 * 1000 * 1000 };
        nanosleep(&req, NULL);  /* 10ms 短睡，只在后处理 worker 线程 */
    }
}

/* 子进程段公共收尾：只做 async-signal-safe 系统调用（dup2/close/execve/_exit），
 * 不碰 snprintf/strtok/malloc/execvp（避免继承自其他线程 malloc 锁死锁）。 */
static void ff_child_exec(char *const argv[]) __attribute__((noreturn));
static void ff_child_exec(char *const argv[])
{
    int dn = open("/dev/null", O_RDONLY);
    if (dn >= 0) {
        if (dn != STDIN_FILENO) { dup2(dn, STDIN_FILENO); close(dn); }
    }
    for (int fd = 3; fd < 1024; ++fd) close(fd);
    execve(g_ff_bin, argv, environ);
    _exit(127);
}

/* 线程上下文：仅由下方专属后处理 worker 线程串行调用（调用方已全部改异步投递） */
static int ffmpeg_convert(const char *wav_path, const char *out_path, rec_fmt_t fmt)
{
    if (!wav_path || !out_path) return NSBC_INVAL;

    const char *extra_args = "";
    switch (fmt) {
        case REC_FMT_OGG_OPUS: extra_args = "-c:a libopus -b:a 64k"; break;
        case REC_FMT_MP3:      extra_args = "-c:a libmp3lame -b:a 128k"; break;
        case REC_FMT_MP4_AAC:  extra_args = "-c:a aac -b:a 128k -movflags +faststart"; break;
        case REC_FMT_WAV_PCM:
        default: return NSBC_OK;  /* 不需要转 */
    }

    /* fork 前在父（worker）线程内完成 argv 拼装、拆分与 ffmpeg 路径解析 */
    const char *bin = ff_find_binary();
    char extra_copy[256], argv0[PATH_MAX];
    snprintf(argv0, sizeof(argv0), "%.*s", (int)sizeof(argv0) - 1, bin);
    snprintf(extra_copy, sizeof(extra_copy), "%.*s", (int)sizeof(extra_copy) - 1, extra_args);

    char *argv[24]; int ai = 0;
    argv[ai++] = argv0;
    argv[ai++] = (char *)"-y";       /* 覆盖输出文件 */
    argv[ai++] = (char *)"-i";
    argv[ai++] = (char *)wav_path;
    char *tok = extra_copy;
    while (*tok && ai < 20) {
        while (*tok == ' ' || *tok == '\t') ++tok;
        if (!*tok) break;
        argv[ai++] = tok;
        while (*tok && *tok != ' ' && *tok != '\t') ++tok;
        if (*tok) { *tok = '\0'; ++tok; }
    }
    argv[ai++] = (char *)out_path;
    argv[ai] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        llog(LOG_WARN, "rec", "ffmpeg_convert: fork failed errno=%d", errno);
        return NSBC_ERR;
    }
    if (pid == 0) ff_child_exec(argv);

    int wrc = ff_wait_child(pid, 60000ULL);  /* 音频转码上限 60s */
    if (wrc != NSBC_OK) {
        llog(LOG_WARN, "rec",
             "ffmpeg_convert: failed/timeout wrc=%d wav=%s → %s fmt=%d",
             wrc, wav_path, out_path, fmt);
        if (wrc == -127) {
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

/* 线程上下文：仅由 recording 专属后处理 worker 线程串行调用（不在 reactor/ticker） */
static int ffmpeg_convert_av(const char *wav_path,
                             const char *h264_a, const char *h264_b,
                             double fps_a, double fps_b,
                             const char *out_path)
{
    if (!wav_path || !out_path) return NSBC_INVAL;
    if (!h264_a && !h264_b) return NSBC_INVAL;

    int dual = (h264_a && h264_a[0] && h264_b && h264_b[0]) ? 1 : 0;
    /* 单视频时用对应那条腿的 fps（h264_a 优先）；钳制防极端值格式化截断/强转溢出 */
    double fa = (fps_a >= 1.0 && fps_a <= 240.0) ? fps_a : 25.0;
    double fb = (fps_b >= 1.0 && fps_b <= 240.0) ? fps_b : 25.0;
    double fps_v = (h264_a && h264_a[0]) ? fa : fb;

    /* fork 前在父（worker）线程内拼好所有字符串和 argv，子进程零格式化/零 malloc */
    const char *bin = ff_find_binary();
    char argv0[PATH_MAX], filt[256], gstr[16], kstr[16];
    snprintf(argv0, sizeof(argv0), "%.*s", (int)sizeof(argv0) - 1, bin);
    char *argv[40]; int ai = 0;

    if (dual) {
        /* 双视频 hstack：setpts 按真实 fps 重排 PTS（修画面提前静止），强制每秒关键帧防 SVC 花屏 */
        snprintf(filt, sizeof(filt),
                 "[1:v]setpts=N/(%.3f*TB),scale=-2:720[a];"
                 "[2:v]setpts=N/(%.3f*TB),scale=-2:720[b];"
                 "[a][b]hstack=inputs=2[vout]",
                 fa,
                 fb);
        int keyint_a = (int)fa;
        int keyint_b = (int)fb;
        int keyint = keyint_a > keyint_b ? keyint_a : keyint_b;
        snprintf(gstr, sizeof(gstr), "%d", keyint);
        snprintf(kstr, sizeof(kstr), "%d", keyint);
        argv[ai++] = argv0;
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
    } else {
        /* 单视频路径（libx264 重编码）：copy 无法重排 PTS 会同样 25s 冻结 */
        const char *h264 = (h264_a && h264_a[0]) ? h264_a : h264_b;
        snprintf(filt, sizeof(filt), "setpts=N/(%.3f*TB)",
                 fps_v > 0 ? fps_v : 25.0);
        int keyint_s = (int)fps_v;
        snprintf(gstr, sizeof(gstr), "%d", keyint_s);
        snprintf(kstr, sizeof(kstr), "%d", keyint_s);
        argv[ai++] = argv0;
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
    }
    argv[ai++] = (char *)"-c:a";
    argv[ai++] = (char *)"aac";
    argv[ai++] = (char *)"-b:a";
    argv[ai++] = (char *)"128k";
    argv[ai++] = (char *)"-movflags";
    argv[ai++] = (char *)"+faststart";
    argv[ai++] = (char *)out_path;
    argv[ai] = NULL;

    pid_t pid = fork();
    if (pid < 0) {
        llog(LOG_WARN, "rec", "ffmpeg_convert_av: fork failed errno=%d", errno);
        return NSBC_ERR;
    }
    if (pid == 0) ff_child_exec(argv);

    int wrc = ff_wait_child(pid, 120000ULL);  /* AV 转码上限 120s */
    if (wrc != NSBC_OK) {
        llog(LOG_WARN, "rec", "ffmpeg_convert_av: failed/timeout wrc=%d mode=%s wav=%s out=%s",
             wrc, dual ? "dual_hstack" : "single_v", wav_path, out_path);
        if (wrc == -127) {
            llog(LOG_ERR, "rec",
                 "ffmpeg_convert_av: ffmpeg not found in PATH (exit 127) — install ffmpeg or check PATH");
        }
        return NSBC_ERR;
    }
    llog(LOG_INFO, "rec", "ffmpeg_convert_av OK mode=%s wav=%s → %s",
         dual ? "dual_hstack" : "single_v", wav_path, out_path);
    return NSBC_OK;
}

/* ---------- ffmpeg 后处理异步队列（有界、非阻塞投递、worker 线程执行） ----------
 * 通话结束路径（含 call_destroy / dp_action）可能运行在 SIP reactor 或 ctx->tw 全局
 * ticker 线程上，绝不能在这些线程 fork 后等 ffmpeg 数秒到永久。投递到专属 worker，
 * 队列满或卸载中直接失败保留 WAV，绝不丢录音。fini 先停 worker 再允许模块卸载，
 * 避免 dlclose 后线程仍在执行本 .so 代码。 */
#define FF_JOB_QUEUE_MAX 64

typedef struct rec_ff_job {
    int       is_av;
    int       unlink_wav;   /* 仅纯音频 app_record 转码成功才删中间 WAV */
    rec_fmt_t fmt;
    double    fps_a, fps_b;
    char      wav[512];
    char      out[512];
    char      h264_a[REC_PATH_MAX];
    char      h264_b[REC_PATH_MAX];
    struct rec_ff_job *next;
} rec_ff_job_t;

static pthread_mutex_t g_ff_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ff_cond = PTHREAD_COND_INITIALIZER;
static rec_ff_job_t   *g_ff_head = NULL, *g_ff_tail = NULL;
static int             g_ff_count = 0;
static int             g_ff_th_started = 0;
static pthread_t       g_ff_th;

static void *ff_worker_main(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_ff_lock);
        while (!g_ff_head && !__atomic_load_n(&g_ff_stop, __ATOMIC_ACQUIRE))
            pthread_cond_wait(&g_ff_cond, &g_ff_lock);
        rec_ff_job_t *j = g_ff_head;
        if (j) {
            g_ff_head = j->next;
            if (!g_ff_head) g_ff_tail = NULL;
            g_ff_count--;
        }
        pthread_mutex_unlock(&g_ff_lock);

        if (!j) {
            if (__atomic_load_n(&g_ff_stop, __ATOMIC_ACQUIRE)) break;
            continue;
        }
        if (!__atomic_load_n(&g_ff_stop, __ATOMIC_ACQUIRE)) {
            int r;
            if (j->is_av)
                r = ffmpeg_convert_av(j->wav,
                                      j->h264_a[0] ? j->h264_a : NULL,
                                      j->h264_b[0] ? j->h264_b : NULL,
                                      j->fps_a, j->fps_b, j->out);
            else
                r = ffmpeg_convert(j->wav, j->out, j->fmt);
            if (r == NSBC_OK && j->unlink_wav) unlink(j->wav);
        }
        free(j);
    }

    pthread_mutex_lock(&g_ff_lock);
    rec_ff_job_t *rest = g_ff_head;
    g_ff_head = g_ff_tail = NULL;
    g_ff_count = 0;
    pthread_mutex_unlock(&g_ff_lock);
    while (rest) { rec_ff_job_t *nx = rest->next; free(rest); rest = nx; }
    return NULL;
}

static int ff_queue_start(void)
{
    __atomic_store_n(&g_ff_stop, 0, __ATOMIC_RELEASE);
    if (pthread_create(&g_ff_th, NULL, ff_worker_main, NULL) != 0) {
        llog(LOG_WARN, "rec", "ffmpeg postprocess worker create failed — keep WAV only");
        return NSBC_ERR;
    }
    g_ff_th_started = 1;
    return NSBC_OK;
}

static void ff_queue_stop(void)
{
    __atomic_store_n(&g_ff_stop, 1, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_ff_lock);
    pthread_cond_broadcast(&g_ff_cond);
    pthread_mutex_unlock(&g_ff_lock);
    if (g_ff_th_started) {
        pthread_join(g_ff_th, NULL);
        g_ff_th_started = 0;
    }
}

static int ff_enqueue_job(rec_ff_job_t *j)
{
    if (!j) return NSBC_INVAL;
    pthread_mutex_lock(&g_ff_lock);
    if (!g_ff_th_started || __atomic_load_n(&g_ff_stop, __ATOMIC_ACQUIRE) ||
        g_ff_count >= FF_JOB_QUEUE_MAX) {
        pthread_mutex_unlock(&g_ff_lock);
        free(j);
        return NSBC_NOSPC;
    }
    j->next = NULL;
    if (g_ff_tail) g_ff_tail->next = j; else g_ff_head = j;
    g_ff_tail = j;
    g_ff_count++;
    pthread_cond_signal(&g_ff_cond);
    pthread_mutex_unlock(&g_ff_lock);
    return NSBC_OK;
}

static int ff_enqueue_convert(const char *wav_path, const char *out_path,
                              rec_fmt_t fmt, int unlink_wav)
{
    rec_ff_job_t *j = (rec_ff_job_t *)calloc(1, sizeof(*j));
    if (!j) return NSBC_NOMEM;
    j->is_av = 0; j->fmt = fmt; j->unlink_wav = unlink_wav;
    snprintf(j->wav, sizeof(j->wav), "%.*s", (int)sizeof(j->wav) - 1, wav_path);
    snprintf(j->out, sizeof(j->out), "%.*s", (int)sizeof(j->out) - 1, out_path);
    return ff_enqueue_job(j);
}

static int ff_enqueue_av(const char *wav_path, const char *h264_a, const char *h264_b,
                         double fps_a, double fps_b, const char *out_path)
{
    rec_ff_job_t *j = (rec_ff_job_t *)calloc(1, sizeof(*j));
    if (!j) return NSBC_NOMEM;
    j->is_av = 1; j->unlink_wav = 0;
    snprintf(j->wav, sizeof(j->wav), "%.*s", (int)sizeof(j->wav) - 1, wav_path);
    if (h264_a) snprintf(j->h264_a, sizeof(j->h264_a), "%.*s", (int)sizeof(j->h264_a) - 1, h264_a);
    if (h264_b) snprintf(j->h264_b, sizeof(j->h264_b), "%.*s", (int)sizeof(j->h264_b) - 1, h264_b);
    j->fps_a = fps_a; j->fps_b = fps_b;
    snprintf(j->out, sizeof(j->out), "%.*s", (int)sizeof(j->out) - 1, out_path);
    return ff_enqueue_job(j);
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

/* 注册到 g_reg：成功返回 NSBC_OK；同 key 已存在或分配失败返回错误（不插入重复节点、
 * 不静默失败），调用方据此决定回收 sess 与不写 call->rec，保证账实一致。 */
static int reg_put(const char *callid, int leg, rec_sess_t *s,
                   const char *tpl, const char *caller, const char *callee)
{
    char key[REC_CALLID_MAX + 8];
    make_key(key, sizeof(key), callid, leg);
    struct rec_bucket *node = calloc(1, sizeof(*node));
    if (!node) return NSBC_NOMEM;
    snprintf(node->callid, sizeof(node->callid), "%s", key);
    node->sess = s;
    if (tpl && tpl[0])     snprintf(node->tpl, sizeof(node->tpl), "%s", tpl);
    if (caller && caller[0]) snprintf(node->caller, sizeof(node->caller), "%s", caller);
    if (callee && callee[0]) snprintf(node->callee, sizeof(node->callee), "%s", callee);

    pthread_mutex_lock(&g_reg_lock);
    uint32_t b = callid_hash(key);
    for (struct rec_bucket *n = g_reg[b]; n; n = n->next) {
        if (strcmp(n->callid, key) == 0) {
            pthread_mutex_unlock(&g_reg_lock);
            free(node);
            return NSBC_ERR;  /* 同 key 已有会话 → 拒绝重复入表 */
        }
    }
    node->next = g_reg[b];
    g_reg[b] = node;
    pthread_mutex_unlock(&g_reg_lock);
    return NSBC_OK;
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
        if (__atomic_load_n(&g_rec_stopping, __ATOMIC_RELAXED)) return APP_RC_FAILED;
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
        if (reg_put(call->leg[0].callid, leg, sess, base, caller, callee) != NSBC_OK) {
            /* 入表失败（如同 leg 已在录）：关掉刚开的 sess，保持 g_reg 与 call->rec 一致 */
            rec_stop(sess, NULL, 0, NULL);
            llog(LOG_WARN, "rec", "app_record start rejected (already registered) callid=%s leg=%d",
                 call->leg[0].callid, leg);
            return APP_RC_FAILED;
        }
        __atomic_store_n((void **)&call->rec[leg], sess, __ATOMIC_RELEASE);
        llog(LOG_INFO, "rec", "app_record START callid=%s leg=%d sess=%p",
             call->leg[0].callid, leg, (void *)sess);
        /* ★ late-start 录像补建视频转码节点（bridge_plan_video_recording 幂等）*/
        {
            bridge_mgr_t *bm = sig_bridge_instance();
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
        /* reg_take 原子摘除：与并发 dp stop / fini 只有一个赢家能 rec_stop 这个 sess */
        struct rec_bucket *bn = reg_take(call->leg[0].callid, leg);
        if (bn != NULL) {
            rec_sess_t *sess = bn->sess;
            free(bn);
            char final_path[512] = {0}; uint64_t bytes = 0;
            /* rec_stop 前读取视频路径与帧数 */
            char video_path[REC_PATH_MAX] = {0};
            uint64_t vframes = rec_video_frames(sess);
            const char *vp = rec_video_path(sess);
            if (vp && vp[0])
                snprintf(video_path, sizeof(video_path), "%s", vp);
            /* CAS 清理：只清仍指向本 sess 的槽，不误清新会话刚写入的指针 */
            void *expected = (void *)sess;
            (void)__atomic_compare_exchange_n((void **)&call->rec[leg], &expected, NULL,
                                              0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
            rec_stop(sess, final_path, sizeof(final_path), &bytes);
            llog(LOG_INFO, "rec", "app_record STOP callid=%s leg=%d path=%s bytes=%llu",
                 call->leg[0].callid, leg, final_path, (unsigned long long)bytes);

            /* per-rule / global 录音格式：非 wav → 投递异步 ffmpeg 后处理 */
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
                char out_path[512];
                snprintf(out_path, sizeof(out_path), "%s", final_path);
                char *dot = strrchr(out_path, '.');
                if (dot) snprintf(dot, sizeof(out_path) - (size_t)(dot - out_path), ".mp4");
                double dur = wav_duration_sec(final_path);
                double fps = rec_fps_clamp(vframes, dur);
                if (ff_enqueue_av(final_path, video_path, NULL, fps, fps, out_path) == NSBC_OK) {
                    llog(LOG_INFO, "rec",
                         "app_record AV-MUX queued callid=%s leg=%d → %s (WAV kept)",
                         call->leg[0].callid, leg, out_path);
                } else {
                    llog(LOG_WARN, "rec",
                         "app_record AV-MUX enqueue failed callid=%s leg=%d — keeping WAV+H264",
                         call->leg[0].callid, leg);
                }
            } else if (fmt != REC_FMT_WAV_PCM && final_path[0]) {
                const char *target_ext = rec_fmt_ext(fmt);
                char out_path[512];
                snprintf(out_path, sizeof(out_path), "%s", final_path);
                char *dot = strrchr(out_path, '.');
                if (dot) snprintf(dot, sizeof(out_path) - (size_t)(dot - out_path),
                                  ".%s", target_ext);
                /* 转码成功后由 worker 删除中间 WAV；未成功/未入队则保留原 WAV */
                if (ff_enqueue_convert(final_path, out_path, fmt, 1) == NSBC_OK) {
                    llog(LOG_INFO, "rec", "app_record CONVERT queued callid=%s leg=%d → .%s",
                         call->leg[0].callid, leg, target_ext);
                } else {
                    llog(LOG_WARN, "rec", "app_record CONVERT enqueue failed callid=%s leg=%d — keeping WAV",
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

/* 原子摘除并返回 bucket（节点与 sess 都归调用方独占处置）。
 * 并发 stop 只有一个调用方能 take 到节点，杜绝双 rec_stop 双重释放。 */
static struct rec_bucket *reg_take(const char *callid, int leg)
{
    char key[REC_CALLID_MAX + 8];
    make_key(key, sizeof(key), callid, leg);
    uint32_t b = callid_hash(key);
    struct rec_bucket *ret = NULL;
    pthread_mutex_lock(&g_reg_lock);
    struct rec_bucket **pp = &g_reg[b];
    while (*pp) {
        if (strcmp((*pp)->callid, key) == 0) {
            ret = *pp;
            *pp = ret->next;
            ret->next = NULL;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_reg_lock);
    return ret;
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
        if (__atomic_load_n(&g_rec_stopping, __ATOMIC_RELAXED)) return NSBC_ERR;
        int started = 0, last_rc = NSBC_OK;
        for (int leg = 0; leg < 2; ++leg) {
            if (reg_get(callid, leg) != NULL) { started++; continue; }
            rec_open_t req = { 0 };
            snprintf(req.callid, sizeof(req.callid), "%.*s", (int)sizeof(req.callid) - 1, callid);
            snprintf(req.reason, sizeof(req.reason), "%.*s",
                     (int)sizeof(req.reason) - 1, reason ? reason : "dialplan");
            req.mode = REC_MODE_SINGLE;
            req.leg_mask = (leg == 0) ? 1 : 2;
            req.video = 1;  /* M1+: 两条腿都挂 video sess */
            /* REQ-REC-007：路径模板变量透传 */
            if (rec_path_template && rec_path_template[0])
                snprintf(req.rec_path_template, sizeof(req.rec_path_template), "%.*s",
                         (int)sizeof(req.rec_path_template) - 1, rec_path_template);
            if (caller && caller[0])
                snprintf(req.caller, sizeof(req.caller), "%.*s", (int)sizeof(req.caller) - 1, caller);
            if (callee && callee[0])
                snprintf(req.callee, sizeof(req.callee), "%.*s", (int)sizeof(req.callee) - 1, callee);

            rec_sess_t *s = NULL;
            int rc = rec_open(mgr, &req, &s);
            if (rc != NSBC_OK) {
                last_rc = rc;
                llog(LOG_WARN, "rec", "recording_apply start leg=%d rc=%d callid=%s", leg, rc, callid);
            } else if (reg_put(callid, leg, s, rec_path_template, caller, callee) != NSBC_OK) {
                /* 与并发 start 撞车：刚开的 sess 未入表，立即关掉，不写残废指针 */
                rec_stop(s, NULL, 0, NULL);
                last_rc = NSBC_ERR;
                llog(LOG_WARN, "rec", "recording_apply start dup rejected leg=%d callid=%s", leg, callid);
            } else {
                started++;
                llog(LOG_INFO, "rec", "recording START leg=%d (%s) callid=%s reason=%s",
                         leg, leg == 0 ? "A" : "B", callid, req.reason);
            }
        }
        return started > 0 ? NSBC_OK : last_rc;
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

        /* REQ-REC-007：模板/caller/callee 从本次 reg_take 独占拿到的 bucket 内取
         * （不再先无锁读后删节点：并发 stop 只有一个赢家能 take 到节点） */
        char sess_tpl[128] = {0}, sess_caller[64] = {0}, sess_callee[64] = {0};

        /* M1+: 两条腿视频路径在 rec_stop 前取出（此时本线程独占该 sess 的关闭权） */
        char video_paths[2][REC_PATH_MAX] = {{0}};
        uint64_t video_frames[2] = {0, 0};
        for (int leg = 0; leg < 2; ++leg) {
            struct rec_bucket *bn = reg_take(callid, leg);
            if (bn == NULL) continue;
            if (!sess_tpl[0] && bn->tpl[0])
                snprintf(sess_tpl, sizeof(sess_tpl), "%s", bn->tpl);
            if (!sess_caller[0] && bn->caller[0])
                snprintf(sess_caller, sizeof(sess_caller), "%s", bn->caller);
            if (!sess_callee[0] && bn->callee[0])
                snprintf(sess_callee, sizeof(sess_callee), "%s", bn->callee);
            rec_sess_t *s = bn->sess;
            free(bn);

            const char *vp = rec_video_path(s);
            video_frames[leg] = rec_video_frames(s);
            if (vp && vp[0])
                snprintf(video_paths[leg], sizeof(video_paths[leg]), "%s", vp);
            char final_path[REC_PATH_MAX] = {0};
            uint64_t bytes = 0;
            int rc = rec_stop(s, final_path, sizeof(final_path), &bytes);
            if (rc != NSBC_OK && rc != NSBC_NOENT) rc_all = rc;
            if (rc == NSBC_OK && final_path[0]) {
                if (leg == 0) snprintf(a_path, sizeof(a_path), "%s", final_path);
                else          snprintf(b_path, sizeof(b_path), "%s", final_path);
            }
            llog(LOG_INFO, "rec", "recording STOP leg=%d callid=%s rc=%d path=%s bytes=%llu",
                     leg, callid, rc, final_path, (unsigned long long)bytes);
        }

        /* 兜底手动 uuid_record（b2b_record_start 直写 call->rec、未入 g_reg）：
         * 这些会话此前挂断无人 rec_stop（漏停且 WAV 头长度不更新），统一关闭落盘 */
        {
            char extra_path[REC_PATH_MAX] = {0};
            int n_extra = rec_stop_extra_by_callid(mgr, callid,
                                                   extra_path, sizeof(extra_path));
            if (n_extra > 0 && extra_path[0]) {
                if (!a_path[0])
                    snprintf(a_path, sizeof(a_path), "%s", extra_path);
                else if (!b_path[0] && strcmp(a_path, extra_path) != 0)
                    snprintf(b_path, sizeof(b_path), "%s", extra_path);
            }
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
            /* 如果 mix_name 带了目录路径（模板里写了 path/name），提取最后的文件名（用 memmove 避免重叠 snprintf UB） */
            char *last_sl = strrchr(mix_name, '/');
            if (last_sl) {
                char *fname = last_sl + 1;
                if (fname[0]) {
                    size_t flen = strlen(fname);
                    memmove(mix_name, fname, flen + 1);
                }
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
                    /* 异步投递 AV-MUX（绝不阻塞 ticker/reactor 等 ffmpeg）；
                     * CDR rec_path 指向此刻已存在且可播的 mix WAV（中间产物保留） */
                    int erc = ff_enqueue_av(mix_path,
                                            video_paths[0][0] ? video_paths[0] : NULL,
                                            video_paths[1][0] ? video_paths[1] : NULL,
                                            fps_a, fps_b,
                                            final_path);
                    llog(LOG_INFO, "rec",
                         "recording AV-MUX %s callid=%s target=%s (rec_path uses WAV)",
                         erc == NSBC_OK ? "queued" : "dropped(queue full)", callid, final_path);
                    if (rec_path_out && path_cap > 0)
                        snprintf(rec_path_out, path_cap, "%s", strip_base_dir(mix_path, bd));
                } else if (live_fmt != REC_FMT_WAV_PCM) {
                    const char *target_ext = rec_fmt_ext(live_fmt);
                    char final_path[REC_PATH_MAX];
                    /* 把 mix_path 最后的 .wav 替换成目标后缀 */
                    snprintf(final_path, sizeof(final_path), "%s", mix_path);
                    char *dot = strrchr(final_path, '.');
                    if (dot) snprintf(dot, sizeof(final_path) - (dot - final_path), ".%s", target_ext);

                    int erc = ff_enqueue_convert(mix_path, final_path, live_fmt, 0);
                    llog(LOG_INFO, "rec", "recording CONVERT %s callid=%s → .%s (rec_path uses WAV)",
                         erc == NSBC_OK ? "queued" : "dropped(queue full)", callid, target_ext);
                    if (rec_path_out && path_cap > 0)
                        snprintf(rec_path_out, path_cap, "%s", strip_base_dir(mix_path, bd));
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
                int erc = ff_enqueue_av(audio, h264_same, h264_other,
                                        fps_same, fps_other,
                                        final_path);
                llog(LOG_INFO, "rec",
                     "recording AV-MUX mono %s callid=%s target=%s (rec_path uses WAV)",
                     erc == NSBC_OK ? "queued" : "dropped(queue full)", callid, final_path);
                if (rec_path_out && path_cap > 0)
                    snprintf(rec_path_out, path_cap, "%s", strip_base_dir(audio, bd));
            } else if (live_fmt != REC_FMT_WAV_PCM) {
                const char *target_ext = rec_fmt_ext(live_fmt);
                char final_path[REC_PATH_MAX];
                snprintf(final_path, sizeof(final_path), "%s", audio);
                char *dot = strrchr(final_path, '.');
                if (dot) snprintf(dot, sizeof(final_path) - (dot - final_path), ".%s", target_ext);

                /* 保留源 WAV 不删除：CDR rec_path 指向 WAV，后台转码只额外产出目标格式 */
                int erc = ff_enqueue_convert(audio, final_path, live_fmt, 0);
                llog(LOG_INFO, "rec", "recording CONVERT mono %s callid=%s → .%s (rec_path uses WAV)",
                     erc == NSBC_OK ? "queued" : "dropped(queue full)", callid, target_ext);
                if (rec_path_out && path_cap > 0)
                    snprintf(rec_path_out, path_cap, "%s", strip_base_dir(audio, bd));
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
    __atomic_store_n(&g_rec_stopping, 0, __ATOMIC_RELEASE);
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

    /* 启动 ffmpeg 后处理专属 worker（转码全部异步，不在 ticker/reactor 等待） */
    (void)ff_queue_start();

    /* M1: 启动全局 rec_writer 线程（视频 .h264 异步写盘；音频仍走同步 buffered fwrite） */
    rc = rec_video_writer_start();
    if (rc != NSBC_OK)
        llog(LOG_WARN, "rec", "rec_video_writer_start failed rc=%d — video recording disabled", rc);

    llog(LOG_INFO, "rec", "recording init OK base=%s fmt=%s concurrent=%d",
             mc.base_dir, mc.fmt == REC_FMT_WAV_PCM ? "wav" : "opus", mc.max_concurrent);

    /* Phase 0: 自注册 bridge rec_feed hook（替代 signaling.c cfg.rec_feed_fn 硬编码）*/
    g_ctx = ctx;
    bridge_mgr_t *br = sig_bridge_instance();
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
    /* 1. 先置拒新标志，再停生产来源（bridge hook 摘除会等在途回调退出）与 apps */
    __atomic_store_n(&g_rec_stopping, 1, __ATOMIC_RELEASE);
    if (g_rec_bridge_hook && ctx) {
        bridge_mgr_t *br = sig_bridge_instance();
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

    /* 2. 停并 join ffmpeg 后处理 worker（在模块 dlclose 前确保线程已退出） */
    ff_queue_stop();

    /* 3. 摘锁清理 g_reg：先在锁内逐桶摘链，再在锁外 rec_stop + free bucket
     *    —— 绝不持 g_reg_lock 调用会阻塞 drain 的 rec_stop（防锁重入/长锁） */
    if (ctx) {
        for (size_t b = 0; b < REC_BUCKET_CNT; ++b) {
            pthread_mutex_lock(&g_reg_lock);
            struct rec_bucket *list = g_reg[b];
            g_reg[b] = NULL;
            pthread_mutex_unlock(&g_reg_lock);
            while (list) {
                struct rec_bucket *next = list->next;
                rec_stop(list->sess, NULL, 0, NULL);
                free(list);
                list = next;
            }
        }

        /* 4. 再关掉未入 g_reg 的手工 uuid_record 会话，避免 mgr destroy 后悬空 s->mgr */
        if (ctx->rec_mgr)
            rec_stop_all_for_mgr((rec_mgr_t *)ctx->rec_mgr);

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
