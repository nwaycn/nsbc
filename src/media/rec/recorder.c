/* 通话录音（REQ-REC-001~004，P1 真实现）
 *
 * 文件命名：base_dir/yyyymmdd/<callid>_<mix|a|b>_<seq>.wav
 * 原子写：open → fseek → 44B WAV头 → 运行时 fwrite PCM → stop 时回填头 size 字段 → fsync
 * 线程模型：rec_feed 来自媒体快路径（bridge/mixer PCM 帧回调），rec_stop 来自
 * dialplan 动作（通常在呼叫控制线程）。rec_sess 用 pthread_mutex_t lock
 * 保护 FILE* + bytes。暂停时 frame 正常丢弃（state==PAUSED → return OK 不报错）。
 *
 * REQ-REC-006：rec_feed_raw 是媒体桥 raw G711 路径
 *   → 解码 G711 成 PCM → 同步喂 s->fp（WAV）+ raw_fp（原始）
 *   G711 解码用 src/media/codec/g711.c 查表（16-bit PCM mono 8kHz）。 */

#include "recorder.h"
#include "nsbc_common.h"
#include "log.h"
#include "mem.h"           /* mem_mpsc —— M1 rec_writer 全局队列 */
#include "g711.h"          /* G.711 A-law/μ-law 查表解码 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <alloca.h>       /* Linux/glibc alloca() — rec_feed_raw 栈上 PCM 解码缓冲区 */
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/stat.h>
#include <errno.h>
#include <math.h>          /* sqrt —— 录音通道响度对齐 */
#include <time.h>
#include <unistd.h>

/* §17 static 函数前向声明（文件内部使用） */
static void fill_wav_header(uint8_t *hdr, int rate, int channels);
static void patch_wav_sizes(uint8_t *hdr, uint64_t data_bytes);
static void rec_sanitize_component(char *dst, size_t cap, const char *src);
static void rec_quarantine_reap(void);

/* mkdir_p 已在 src/base/log.c 实现，include/log.h 已声明 —— 直接用 */

#define REC_SEQ_MAX   99999
#define REC_DATE_MAX  16

static const uint8_t WAV_HEADER_SKELETON[44] = {
    'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ',
    16,0,0,0,    /* fmt_size=16 */
    1,0,          /* format_tag=1 (PCM) */
    1,0,          /* channels=1 */
    0,0,0,0,      /* sample_rate placeholder */
    0,0,0,0,      /* byte_rate placeholder */
    2,0,          /* block_align placeholder */
    16,0,         /* bits_per_sample=16 */
    'd','a','t','a',
    0,0,0,0       /* data_size placeholder */
};

/* ---------- rec_mgr 完整定义（recorder.h 只有前向声明） ---------- */
struct rec_mgr {
    rec_mgr_cfg_t  cfg;     /* 配置：路径/格式/采样率/声道/并发上限 */
    rec_stat_t     st;      /* OAM 计数：active/total/failed/bytes */
};

/* ---------- M1 视频轨：全局 rec_writer 线程 + per-sess 双 slot ---------- */

#define REC_VIDEO_SLOTS      2
#define REC_VIDEO_FRAME_MAX  (512 * 1024)   /* 与 vid_reasm 帧上限一致 */

typedef struct rec_video_msg {
    struct rec_sess *s;
    int              slot;
} rec_video_msg_t;

typedef struct rec_video_slot {
    uint8_t         *buf;
    size_t           len;
    uint32_t         ts;
    _Atomic int      busy;   /* 0=free 1=在途（媒体线程填，writer 写完清零） */
    rec_video_msg_t  msg;    /* 挂在 slot 上，push 进全局 MPSC 队列 */
} rec_video_slot_t;

static mem_mpsc_t *g_video_q;
static pthread_t   g_video_thr;
static _Atomic int g_video_run;

/* ---------- rec_sess 扩展 ---------- */

struct rec_sess {
    rec_mgr_t       *mgr;
    rec_open_t       req;
    rec_state_t      state;
    _Atomic int      closing;     /* rec_stop 置 1，rec_feed/rec_feed_raw 快路径跳过 */
    _Atomic int      in_flight;   /* feed 在途计数：rec_stop 等 0 再销毁，防挂机瞬间 UAF */
    _Atomic int      segment_switching; /* segment close/open 进行中 —— 快路径 skip 这包 */
    uint64_t         bytes;      /* 当前 segment 已写 PCM 字节数（不含 WAV 头） */
    uint64_t         total_bytes;/* 本次录音总累计（所有 segment 合计）*/
    char             tmp_path[REC_PATH_MAX];
    char             final_path[REC_PATH_MAX];   /* 当前 segment final path */
    char             date_dir[REC_PATH_MAX];      /* 复用 segment_open_next */
    char             leg_sfx[8];                   /* "a" / "b" —— 每条 leg 独立 mono sess */
    int              rate;       /* 第一帧协商后锁定的采样率（G711=8000）*/
    int              channels;   /* ★ 永远=1 —— 录音架构是分腿 mono + stop 时离线 merge_stereo_wav */
    int              seq;        /* 当前 segment 序号 */
    int              rate_locked; /* 第一帧已适配 —— 不再改 */
    int              feed_mode;  /* 0=未定, 1=PCM(rec_feed), 2=G711_RAW(rec_feed_raw) —— 只允许一条路径写 fp */
    FILE            *fp;
    /* REQ-REC-006：原始 G.711 payload 直写（延迟 open，首帧 feed_raw 时创建）
     * 无 WAV 头，纯原始字节。raw_fp 独立于 fp（PCM 路径）。
     * raw_bytes 独立于 bytes（bytes 用于 WAV header data_size 计算）。*/
    FILE            *raw_fp;
    char             raw_ext[8];
    uint64_t         raw_bytes;   /* 原始 payload 累计字节（独立计数，不污染 WAV 头） */
    pthread_mutex_t  lock;        /* 仅保护 segment close/open 和 fclose/rewind 等非线程安全 FILE* 操作 */
    /* ---------- M1 视频轨（H.264 → mp4） ----------
     * 数据流：media_bridge vid_reasm 完整帧 → rec_feed_video（memcpy 进 slot，
     * 媒体线程零阻塞）→ 全局 rec_writer 线程 fwrite .h264 → stop 时 ffmpeg 合成。
     * slot 数 2：一个在写、一个在填；writer 慢则丢帧（video_drops 计数）。 */
    int              video_enabled;
    char             video_path[REC_PATH_MAX]; /* <date_dir>/<callid>_<leg>_<seq>.h264（防重录覆盖） */
    FILE            *video_fp;      /* 仅 rec_writer 线程 open/write，rec_stop pending==0 后 close */
    int              video_opened;  /* 首帧落盘后置 1（rec_video_path 依据） */
    uint64_t         video_bytes;
    uint64_t         video_frames;  /* ★ 落盘成功帧数（writer 线程独占写）—— ffmpeg 合成时按 帧数/音频时长 换算真实 fps */
    uint64_t         video_drops;   /* slot 满 / 队列满 / 帧超限 丢弃计数 */
    int              pt_warned;     /* 非 G.711 PT 只告警一次（视频 PT 已在 bridge 过滤，这里只剩音频） */
    _Atomic int      video_pending; /* 在途帧数（媒体线程 ++，writer --，stop 等 0） */
    struct rec_video_slot *video_slots;
    /* ★ 时间轴对齐（2026-12-23）：分腿 mono sess 不按"到达顺序追写"，而按
     * "相对 sess open 时刻的偏移"落盘，中间空档补静音。
     * 起因：转人工补 B 腿时 B 腿 sess 早就 open 了（dialplan 规则同时开两条腿），
     * 但第一包在转接时刻才到 —— 顺序追写把 17s 人工对话贴到 342s 录音的
     * 最前端，AI 阶段反而听到人工的声音。
     * 同一时间轴还让"AI 注入（系统侧）+ 人工座席"共用 B 腿轨而不互相污染。 */
    uint64_t         start_ms;      /* sess open 的单调时钟（时间轴 0 点） */
    uint64_t         write_slot;    /* 已推进到的样本位置（含补零） */
    struct rec_sess *live_next;     /* live-set / quarantine 链（仅 g_rec_gate 保护下读写） */
    uint64_t         retired_at_ms; /* 退休入隔离区时刻（延迟 free 防 ABA 地址复用） */
};

/* ---------- 活动会话登记表 + 入口闸（g_rec_gate） ----------
 * rec_feed/rec_feed_raw/rec_feed_video 的调用方可能裸持指针（如 call->rec[leg]）与
 * rec_stop 并发。所有 rec_enter 必须在 g_rec_gate 内先确认指针值仍在 live-set 中
 * 再解引用 s 和加 in_flight；rec_stop 在同一 gate 内置 closing=1 拒新入，
 * drain 完成后先从 live-set 摘除再销毁/入隔离区。 */
#define REC_LIVE_BUCKETS 1024
static rec_sess_t *g_live_buckets[REC_LIVE_BUCKETS];
static rec_sess_t *g_quarantine_head;
static pthread_mutex_t g_rec_gate = PTHREAD_MUTEX_INITIALIZER;

static inline uint32_t rec_live_bucket_of(const rec_sess_t *s)
{
    uintptr_t v = (uintptr_t)s;
    return (uint32_t)(((v >> 4) ^ (v >> 9)) & (REC_LIVE_BUCKETS - 1));
}

static int rec_live_add_locked(rec_sess_t *s)
{
    uint32_t b = rec_live_bucket_of(s);
    for (rec_sess_t *p = g_live_buckets[b]; p; p = p->live_next)
        if (p == s) return -1;
    s->live_next = g_live_buckets[b];
    g_live_buckets[b] = s;
    return 0;
}

/* 只比较指针值，不解引用 s（s 可能指向已释放地址） */
static int rec_live_has_locked(const rec_sess_t *s)
{
    uint32_t b = rec_live_bucket_of(s);
    for (rec_sess_t *p = g_live_buckets[b]; p; p = p->live_next)
        if (p == s) return 1;
    return 0;
}

static void rec_live_del_locked(rec_sess_t *s)
{
    uint32_t b = rec_live_bucket_of(s);
    rec_sess_t **pp = &g_live_buckets[b];
    while (*pp) {
        if (*pp == s) { *pp = s->live_next; s->live_next = NULL; return; }
        pp = &(*pp)->live_next;
    }
}

static void rec_quarantine_reap(void)
{
    rec_sess_t *free_head = NULL;
    uint64_t now = nsbc_now_ms();
    pthread_mutex_lock(&g_rec_gate);
    rec_sess_t **pp = &g_quarantine_head;
    while (*pp) {
        rec_sess_t *s = *pp;
        if (now >= s->retired_at_ms + 30000ULL) {
            *pp = s->live_next;
            s->live_next = free_head;
            free_head = s;
        } else {
            pp = &s->live_next;
        }
    }
    pthread_mutex_unlock(&g_rec_gate);
    while (free_head) {
        rec_sess_t *nx = free_head->live_next;
        free(free_head);
        free_head = nx;
    }
}

/* 用 O_CREAT|O_EXCL 原子占位分配新 segment，同时避开已存在的最终 .wav，绝不覆盖旧录音。
 * 成功返回已打开的 fd（>=0）并回填 tmp/fin/seq_out；失败返回 -1 并设置 errno。 */
static int rec_claim_segment_paths(const char *date_dir, const char *cid,
                                  const char *leg_sfx, int seq0,
                                  char *tmp_out, size_t tmp_cap,
                                  char *fin_out, size_t fin_cap, int *seq_out)
{
    int saved_errno = EEXIST;
    for (int seq = seq0; seq < REC_SEQ_MAX; ++seq) {
        int n = snprintf(tmp_out, tmp_cap, "%s/%s_%s_%d.wav.tmp",
                         date_dir, cid, leg_sfx, seq);
        if (n < 0 || (size_t)n >= tmp_cap) { errno = ENAMETOOLONG; return -1; }
        size_t tl = (size_t)n; /* 末 4 字节为 ".tmp" */
        if (tl < 5 || tl - 4 >= fin_cap) { errno = ENAMETOOLONG; return -1; }
        memcpy(fin_out, tmp_out, tl - 4);
        fin_out[tl - 4] = '\0';

        if (access(fin_out, F_OK) == 0) continue;  /* 上一轮最终 .wav 已存在 → 下一 seq */

        int fd = open(tmp_out, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd < 0) { saved_errno = errno; continue; }

        if (access(fin_out, F_OK) == 0) {  /* 占位期间被并发 rename 占用 → 换 seq */
            close(fd);
            unlink(tmp_out);
            continue;
        }
        *seq_out = seq;
        return fd;
    }
    errno = saved_errno;
    return -1;
}

/* ---------- segment helpers（在 lock 保护下调用） ---------- */

/* patch WAV �?+ fsync + close + rename tmp �?final；置 s->fp=NULL */
static int segment_close_locked(rec_sess_t *s)
{
    int rc = NSBC_OK;
    if (s->fp == NULL) return NSBC_OK;
    s->segment_switching = 1;  /* 进入 segment 切换（快路径检测到后 skip 本帧） */

    rewind(s->fp);
    uint8_t hdr[44];
    fill_wav_header(hdr, s->rate, s->channels);
    patch_wav_sizes(hdr, (uint32_t)s->bytes);
    if (fwrite(hdr, 1, 44, s->fp) != 44) rc = NSBC_ERR;
    fflush(s->fp);
    fsync(fileno(s->fp));
    fclose(s->fp);
    s->fp = NULL;

    if (rc == NSBC_OK && rename(s->tmp_path, s->final_path) != 0)
        rc = NSBC_ERR;
    return rc;
}

/* 开一个新 segment（seq 自动 +1）；写完�?s->tmp_path/final_path/s->fp/s->bytes/seq 都更�?*/
static int segment_open_next_locked(rec_sess_t *s)
{
    int next_seq = s->seq + 1;
    if (next_seq >= REC_SEQ_MAX) { s->segment_switching = 0; return NSBC_NOSPC; }

    char tmp_p[REC_PATH_MAX], fin_p[REC_PATH_MAX];
    int seq = next_seq;
    int fd = rec_claim_segment_paths(s->date_dir, s->req.callid, s->leg_sfx,
                                     next_seq, tmp_p, sizeof(tmp_p),
                                     fin_p, sizeof(fin_p), &seq);
    if (fd < 0) { s->segment_switching = 0; return NSBC_ERR; }

    FILE *fp = fdopen(fd, "wb");
    if (fp == NULL) {
        close(fd); unlink(tmp_p);
        s->segment_switching = 0;
        return NSBC_ERR;
    }
    (void)setvbuf(fp, NULL, _IOFBF, 65536);
    uint8_t hdr[44];
    fill_wav_header(hdr, s->rate, s->channels);
    if (fwrite(hdr, 1, 44, fp) != 44) {
        fclose(fp); unlink(tmp_p);
        s->segment_switching = 0;
        return NSBC_ERR;
    }
    snprintf(s->tmp_path, sizeof(s->tmp_path), "%.*s", (int)sizeof(s->tmp_path) - 1, tmp_p);
    snprintf(s->final_path, sizeof(s->final_path), "%.*s", (int)sizeof(s->final_path) - 1, fin_p);
    s->fp = fp;
    s->bytes = 0;
    s->seq = seq;
    s->segment_switching = 0;  /* segment 切换完成 */
    return NSBC_OK;
}

/* ---------- util ---------- */

static int ensure_date_dir(const char *base, char *out, size_t outsz)
{
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    char date[REC_DATE_MAX];
    snprintf(date, sizeof(date), "%04d%02d%02d",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);

    int n = snprintf(out, outsz, "%s/%s", base, date);
    if (n < 0 || (size_t)n >= outsz) return NSBC_ERR;
    for (char *p = out + 1; *p; ++p) {
        if (*p == '/') {
            *p = '\0';
            (void)mkdir(out, 0755);
            *p = '/';
        }
    }
    (void)mkdir(out, 0755);
    return NSBC_OK;
}

static void fill_wav_header(uint8_t *hdr, int rate, int channels)
{
    memcpy(hdr, WAV_HEADER_SKELETON, 44);
    int byte_rate   = rate * channels * 2;
    int block_align = channels * 2;
    /* channels 1�?1 00, 2�?2 00 ... (little-endian uint16) */
    hdr[22] = (uint8_t)(channels & 0xff);
    hdr[23] = (uint8_t)((channels >> 8) & 0xff);
    /* sample_rate uint32 little-endian */
    hdr[24] = (uint8_t)(rate & 0xff);
    hdr[25] = (uint8_t)((rate >> 8) & 0xff);
    hdr[26] = (uint8_t)((rate >> 16) & 0xff);
    hdr[27] = (uint8_t)((rate >> 24) & 0xff);
    /* byte_rate */
    hdr[28] = (uint8_t)(byte_rate & 0xff);
    hdr[29] = (uint8_t)((byte_rate >> 8) & 0xff);
    hdr[30] = (uint8_t)((byte_rate >> 16) & 0xff);
    hdr[31] = (uint8_t)((byte_rate >> 24) & 0xff);
    /* block_align uint16 */
    hdr[32] = (uint8_t)(block_align & 0xff);
    hdr[33] = (uint8_t)((block_align >> 8) & 0xff);
}

static void patch_wav_sizes(uint8_t *hdr, uint64_t data_bytes)
{
    /* riff_size = data_bytes + 36 (head total - 8) */
    uint32_t riff = (uint32_t)(data_bytes + 36);
    hdr[4]  = (uint8_t)(riff & 0xff);
    hdr[5]  = (uint8_t)((riff >> 8) & 0xff);
    hdr[6]  = (uint8_t)((riff >> 16) & 0xff);
    hdr[7]  = (uint8_t)((riff >> 24) & 0xff);

    hdr[40] = (uint8_t)(data_bytes & 0xff);
    hdr[41] = (uint8_t)((data_bytes >> 8) & 0xff);
    hdr[42] = (uint8_t)((data_bytes >> 16) & 0xff);
    hdr[43] = (uint8_t)((data_bytes >> 24) & 0xff);
}

/* ---------- mgr lifecycle ---------- */

int rec_mgr_create(const rec_mgr_cfg_t *cfg, rec_mgr_t **out)
{
    rec_mgr_t *m;
    if (cfg == NULL || out == NULL) return NSBC_INVAL;
    m = (rec_mgr_t *)calloc(1, sizeof(*m));
    if (m == NULL) return NSBC_NOMEM;
    m->cfg = *cfg;
    *out = m;
    return NSBC_OK;
}

void rec_mgr_destroy(rec_mgr_t *m)
{
    free(m);
}

const rec_mgr_cfg_t *rec_mgr_get_cfg(rec_mgr_t *m)
{
    return m ? &m->cfg : NULL;
}

/* ---------- M1 视频轨：全局 rec_writer 线程 ---------- */

static void *rec_video_writer_main(void *arg)
{
    (void)arg;
    while (__atomic_load_n(&g_video_run, __ATOMIC_RELAXED)) {
        rec_video_msg_t *m = NULL;
        if (mem_mpsc_pop(g_video_q, (void **)&m) == NSBC_OK && m != NULL) {
            rec_sess_t       *s    = m->s;
            rec_video_slot_t *slot = &s->video_slots[m->slot];

            /* 延迟 open .h264（首帧到达时；writer 线程独占，无需锁） */
            if (s->video_fp == NULL && s->video_path[0] != '\0') {
                s->video_fp = fopen(s->video_path, "wb");
                if (s->video_fp != NULL) {
                    (void)setvbuf(s->video_fp, NULL, _IOFBF, 256 * 1024);
                    s->video_opened = 1;
                    llog(LOG_INFO, "rec", "video_fp OPEN path=%s", s->video_path);
                } else {
                    llog(LOG_WARN, "rec",
                         "video fopen FAIL path=%s errno=%d — video track lost",
                         s->video_path, errno);
                }
            }
            if (s->video_fp != NULL) {
                if (fwrite(slot->buf, 1, slot->len, s->video_fp) == slot->len) {
                    s->video_bytes += slot->len;
                    ++s->video_frames;  /* raw .h264 无时间戳，ffmpeg demux 需真实帧率 */
                } else {
                    llog(LOG_WARN, "rec",
                         "video fwrite FAIL len=%zu errno=%d", slot->len, errno);
                }
            }
            /* slot 归还 + pending--（rec_stop 等 pending==0 后才 close video_fp） */
            __atomic_store_n(&slot->busy, 0, __ATOMIC_RELEASE);
            __atomic_fetch_sub(&s->video_pending, 1, __ATOMIC_RELEASE);
        } else {
            usleep(1000);  /* 空转 1ms —— 专用写盘线程，不占 reactor */
        }
    }
    return NULL;
}

int rec_video_writer_start(void)
{
    if (g_video_q != NULL) return NSBC_OK;  /* 幂等 */
    g_video_q = mem_mpsc_create(1024, NULL);
    if (g_video_q == NULL) return NSBC_NOMEM;
    __atomic_store_n(&g_video_run, 1, __ATOMIC_RELEASE);
    if (pthread_create(&g_video_thr, NULL, rec_video_writer_main, NULL) != 0) {
        mem_mpsc_destroy(g_video_q);
        g_video_q = NULL;
        __atomic_store_n(&g_video_run, 0, __ATOMIC_RELEASE);
        return NSBC_ERR;
    }
    llog(LOG_INFO, "rec", "rec_video_writer thread started (tid=%lu)",
         (unsigned long)g_video_thr);
    return NSBC_OK;
}

void rec_video_writer_stop(void)
{
    if (g_video_q == NULL) return;
    __atomic_store_n(&g_video_run, 0, __ATOMIC_RELEASE);
    pthread_join(g_video_thr, NULL);
    mem_mpsc_destroy(g_video_q);
    g_video_q = NULL;
    llog(LOG_INFO, "rec", "rec_video_writer thread stopped");
}

/* ---------- M1 视频轨：媒体线程快路径 ---------- */

/* feed 入口引用：先加计数再复查 closing，避免与 rec_stop 的 free 竞争。
 * rec_stop 置 closing 后等待 in_flight 归零再销毁。 */
static int rec_enter(rec_sess_t *s)
{
    if (s == NULL) return 0;
    /* 在 gate 内先查 live-set（仅比指针值），确认未释放后才解引用 s 加 in_flight，
     * 消除“裸 load call->rec → rec_enter 之间被 rec_stop free”的 TOCTOU UAF。 */
    pthread_mutex_lock(&g_rec_gate);
    int ok = 0;
    if (rec_live_has_locked(s) &&
        !__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE)) {
        __atomic_add_fetch(&s->in_flight, 1, __ATOMIC_ACQ_REL);
        ok = 1;
    }
    pthread_mutex_unlock(&g_rec_gate);
    return ok;
}

static void rec_leave(rec_sess_t *s)
{
    __atomic_sub_fetch(&s->in_flight, 1, __ATOMIC_ACQ_REL);
}

static int rec_feed_video_impl(rec_sess_t *s, const uint8_t *annexb, size_t len,
                               uint32_t rtp_ts)
{
    if (s == NULL || annexb == NULL || len == 0) return NSBC_INVAL;
    /* ★ 关闭中快路径 —— rec_stop 已置 closing=1，立即返回 */
    if (__atomic_load_n(&s->closing, __ATOMIC_RELAXED)) return NSBC_OK;
    if (!s->video_enabled || g_video_q == NULL) return NSBC_OK;
    if (s->state != REC_ST_RECORDING) return NSBC_OK;
    if (len > REC_VIDEO_FRAME_MAX) {
        ++s->video_drops;
        return NSBC_OK;
    }

    /* 首帧惰性分配双 slot：加锁防双腿并发 calloc 双重分配，发布用原子写。
     * 释放只在 rec_stop drain 完 in_flight/video_pending 之后，这里持有 in_flight 不会悬空。 */
    rec_video_slot_t *slots = __atomic_load_n(&s->video_slots, __ATOMIC_ACQUIRE);
    if (slots == NULL) {
        pthread_mutex_lock(&s->lock);
        slots = __atomic_load_n(&s->video_slots, __ATOMIC_RELAXED);
        if (slots == NULL && !s->closing) {
            rec_video_slot_t *ns =
                (rec_video_slot_t *)calloc(REC_VIDEO_SLOTS, sizeof(*ns));
            if (ns != NULL) {
                int ok = 1;
                for (int i = 0; i < REC_VIDEO_SLOTS; ++i) {
                    ns[i].buf = (uint8_t *)malloc(REC_VIDEO_FRAME_MAX);
                    if (ns[i].buf == NULL) { ok = 0; break; }
                    ns[i].msg.s    = s;
                    ns[i].msg.slot = i;
                }
                if (!ok) {
                    for (int i = 0; i < REC_VIDEO_SLOTS; ++i) free(ns[i].buf);
                    free(ns);
                } else {
                    __atomic_store_n(&s->video_slots, ns, __ATOMIC_RELEASE);
                    slots = ns;
                }
            }
        }
        pthread_mutex_unlock(&s->lock);
        if (slots == NULL) return NSBC_NOMEM;
    }

    /* 找空闲 slot（CAS 抢占；两 slot 全忙 → 丢帧，writer 落后于帧率时发生） */
    rec_video_slot_t *slot = NULL;
    for (int i = 0; i < REC_VIDEO_SLOTS; ++i) {
        int expected = 0;
        if (__atomic_compare_exchange_n(&slots[i].busy, &expected, 1,
                                        0, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED)) {
            slot = &slots[i];
            break;
        }
    }
    if (slot == NULL) {
        ++s->video_drops;
        return NSBC_OK;
    }

    memcpy(slot->buf, annexb, len);
    slot->len = len;
    slot->ts  = rtp_ts;

    __atomic_fetch_add(&s->video_pending, 1, __ATOMIC_RELAXED);
    if (mem_mpsc_push(g_video_q, &slot->msg) != NSBC_OK) {
        /* 队列满（1024 in-flight）—— 丢帧回滚 */
        __atomic_fetch_sub(&s->video_pending, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&slot->busy, 0, __ATOMIC_RELEASE);
        ++s->video_drops;
        return NSBC_OK;
    }
    return NSBC_OK;
}

int rec_feed_video(rec_sess_t *s, const uint8_t *annexb, size_t len,
                   uint32_t rtp_ts)
{
    if (s == NULL || annexb == NULL || len == 0) return NSBC_INVAL;
    if (!rec_enter(s)) return NSBC_OK;
    int rc = rec_feed_video_impl(s, annexb, len, rtp_ts);
    rec_leave(s);
    return rc;
}

const char *rec_video_path(const rec_sess_t *s)
{
    return (s != NULL && s->video_opened && s->video_path[0] != '\0')
               ? s->video_path : NULL;
}

uint64_t rec_video_frames(const rec_sess_t *s)
{
    return (s != NULL) ? s->video_frames : 0;
}

/* ---------- rec_open ---------- */

int rec_open(rec_mgr_t *m, const rec_open_t *req, rec_sess_t **out)
{
    rec_sess_t *s;
    if (m == NULL || req == NULL || out == NULL || req->callid[0] == '\0' ||
        m->cfg.base_dir[0] == '\0')
        return NSBC_INVAL;

    if (m->cfg.max_concurrent > 0 &&
        __atomic_load_n(&m->st.active, __ATOMIC_RELAXED) >=
            (uint64_t)m->cfg.max_concurrent)
        return NSBC_NOSPC;

    s = (rec_sess_t *)calloc(1, sizeof(*s));
    if (s == NULL) return NSBC_NOMEM;

    s->mgr = m;
    s->req = *req;
    /* SIP 标识清洗后再落盘：callid/主被叫用于文件名，含 ../ 会越出录音根目录 */
    rec_sanitize_component(s->req.callid, sizeof(s->req.callid), req->callid);
    rec_sanitize_component(s->req.caller, sizeof(s->req.caller), req->caller);
    rec_sanitize_component(s->req.callee, sizeof(s->req.callee), req->callee);
    s->state = REC_ST_RECORDING;
    s->rate = m->cfg.rate > 0 ? m->cfg.rate : 8000;
    s->channels = 1;  /* 架构硬约束：永远 mono sess —— 分腿独立录 + stop 时离线 merge_stereo_wav */
    s->seq = 0;
    s->segment_switching = 0;
    s->feed_mode = 0;  /* 未定 —— 第一帧进来时由 rec_feed/rec_feed_raw 锁定 */
    s->start_ms = nsbc_now_ms();   /* 时间轴 0 点（同一次 dp 规则里两条腿近乎同时 open） */
    s->write_slot = 0;
    pthread_mutex_init(&s->lock, NULL);

    if (ensure_date_dir(m->cfg.base_dir, s->date_dir, sizeof(s->date_dir)) != NSBC_OK) {
        pthread_mutex_destroy(&s->lock); free(s); return NSBC_ERR;
    }

    if (req->leg_mask & 1)      snprintf(s->leg_sfx, sizeof(s->leg_sfx), "a");
    else if (req->leg_mask & 2) snprintf(s->leg_sfx, sizeof(s->leg_sfx), "b");
    else                        snprintf(s->leg_sfx, sizeof(s->leg_sfx), "x");

    /* 用清洗后的 s->req.callid 拼路径（原代码误用未清洗的 req->callid 导致路径穿越）；
     * O_CREAT|O_EXCL 原子占位 + 同时检查最终 .wav 不存在，重录自动递增 seq 不覆盖旧文件 */
    int seq = 0;
    int fd = rec_claim_segment_paths(s->date_dir, s->req.callid, s->leg_sfx, 0,
                                     s->tmp_path, sizeof(s->tmp_path),
                                     s->final_path, sizeof(s->final_path), &seq);
    if (fd < 0) {
        int e = errno;
        pthread_mutex_destroy(&s->lock); free(s);
        return (e == ENOSPC) ? NSBC_NOSPC : NSBC_ERR;
    }
    s->seq = seq;

    if (req->video) {
        s->video_enabled = 1;
        int vn = snprintf(s->video_path, sizeof(s->video_path),
                          "%s/%s_%s_%d.h264",
                          s->date_dir, s->req.callid, s->leg_sfx, s->seq);
        if (vn < 0 || (size_t)vn >= sizeof(s->video_path)) {
            close(fd); unlink(s->tmp_path);
            pthread_mutex_destroy(&s->lock); free(s); return NSBC_ERR;
        }
    }

    s->fp = fdopen(fd, "wb");
    if (s->fp == NULL) {
        close(fd); unlink(s->tmp_path);
        pthread_mutex_destroy(&s->lock); free(s); return NSBC_ERR;
    }
    /* 64KB 全缓冲 —— 8kHz 16bit mono = 16000B/s，64KB 可缓存 ~4s，
     * 大幅减少隐式 fflush 触发的 syscall 次数 */
    (void)setvbuf(s->fp, NULL, _IOFBF, 65536);
    uint8_t hdr[44];
    fill_wav_header(hdr, s->rate, s->channels);
    if (fwrite(hdr, 1, 44, s->fp) != 44) {
        fclose(s->fp); unlink(s->tmp_path);
        pthread_mutex_destroy(&s->lock); free(s); return NSBC_ERR;
    }

    /* 初始化全部完成后再纳入 live-set，外部随后才能经 rec_enter 找到它 */
    pthread_mutex_lock(&g_rec_gate);
    if (rec_live_add_locked(s) != 0) {
        pthread_mutex_unlock(&g_rec_gate);
        fclose(s->fp); s->fp = NULL; unlink(s->tmp_path);
        pthread_mutex_destroy(&s->lock); free(s);
        return NSBC_NOSPC;
    }
    pthread_mutex_unlock(&g_rec_gate);

    __atomic_fetch_add(&m->st.active, 1, __ATOMIC_RELAXED);
    rec_quarantine_reap();
    *out = s;
    return NSBC_OK;
}

/* ---------- pause/resume ---------- */

int rec_pause(rec_sess_t *s)
{
    if (s == NULL) return NSBC_INVAL;
    pthread_mutex_lock(&s->lock);
    if (s->state != REC_ST_RECORDING) {
        pthread_mutex_unlock(&s->lock); return NSBC_INVAL;
    }
    s->state = REC_ST_PAUSED;
    pthread_mutex_unlock(&s->lock);
    return NSBC_OK;
}

int rec_resume(rec_sess_t *s)
{
    if (s == NULL) return NSBC_INVAL;
    pthread_mutex_lock(&s->lock);
    if (s->state != REC_ST_PAUSED) {
        pthread_mutex_unlock(&s->lock); return NSBC_INVAL;
    }
    s->state = REC_ST_RECORDING;
    pthread_mutex_unlock(&s->lock);
    return NSBC_OK;
}

/* ---------- rec_feed ---------- */

/*
 * 快路径（每 20ms 一帧 PCM —— 媒体线程调用，严格串行）：
 *   - 无 mutex，仅 2 个 atomic load + FILE* fwrite（libc 内部锁） + bytes++
 *   - segment 切换进行中（segment_switching=1）→ skip 这包（掉 1 帧可接受）
 *   - segment close/open、第一帧 WAV 头重写这些 FILE* 非线程安全操作 → 持 mutex
 */
/* ---------- 时间轴对齐写 PCM（补静音 + 追加） ----------
 * 每帧先按 (now - start_ms) 算出应落的样本位置：比已写位置靠后就补静音。
 * 目的：同一通呼叫的各条腿 mono 文件共享同一条时间轴，B 腿（人工座席）
 * 晚到时不再被贴在文件最前端 —— 历史现场 342s 录音里 0~17s 是人工对话，
 * AI 阶段反而听到人工的声音。
 * 调用方需持 s->lock（补零 + 追加是两步 FILE* 操作，不能被 segment 切换打断）。 */
static void rec_wav_write_timed_locked(rec_sess_t *s, const int16_t *pcm,
                                       size_t samples)
{
    if (s == NULL || s->fp == NULL || pcm == NULL || samples == 0) return;
    int rate = (s->rate > 0) ? s->rate : 8000;
    uint64_t now = nsbc_now_ms();
    uint64_t want = (now > s->start_ms)
                    ? (now - s->start_ms) * (uint64_t)rate / 1000u
                    : 0;
    if (want > s->write_slot) {
        uint64_t gap = want - s->write_slot;
        /* 上限 2 小时：防时钟跳变写出病态空洞文件 */
        uint64_t cap = (uint64_t)rate * 7200u;
        if (gap > cap) gap = cap;
        static const int16_t zeros[512] = {0};
        fseek(s->fp, 0, SEEK_END);
        for (uint64_t left = gap; left > 0; ) {
            size_t n = (left > 512) ? 512 : (size_t)left;
            if (fwrite(zeros, 2, n, s->fp) != n) break;
            left -= n;
        }
        uint64_t pb = gap * 2;
        s->bytes += pb;
        s->total_bytes += pb;
        s->write_slot += gap;
    }
    fseek(s->fp, 0, SEEK_END);
    if (fwrite(pcm, 2, samples, s->fp) == samples) {
        s->bytes += samples * 2;
        s->total_bytes += samples * 2;
        s->write_slot += samples;
    }
}

static int rec_feed_impl(rec_sess_t *s, int leg, const media_frame_t *frm)
{
    if (s == NULL || frm == NULL || frm->pcm == NULL) return NSBC_INVAL;
    /* ★ 关闭中快路径 —— rec_stop 已置 closing=1，立即返回避免进锁 */
    if (__atomic_load_n(&s->closing, __ATOMIC_RELAXED)) return NSBC_OK;
    /* ★ segment 切换中 —— skip 这一包（segment_close 进行中，rewind/fclose 中）*/
    if (__atomic_load_n(&s->segment_switching, __ATOMIC_RELAXED)) return NSBC_OK;

    /* state / rate_locked / fp 都是只读检查，无需锁
     * （rec_stop 先置 closing=1 再进锁，segment 切换先置 segment_switching=1）*/
    if (s->state != REC_ST_RECORDING || s->fp == NULL) return NSBC_OK;

    /* ★ feed_mode 锁：只允许一条路径（PCM 或 G711_RAW）写 fp
     * raw 路径先跑了 → feed 拒绝；feed 先跑了 → raw 拒绝 */
    if (__atomic_load_n((int *)&s->feed_mode, __ATOMIC_RELAXED) == 2) {
        llog(LOG_WARN, "rec", "rec_feed: feed_mode=2(G711_RAW) —— skipping (double-write guard)");
        return NSBC_OK;
    }
    __atomic_store_n((int *)&s->feed_mode, 1, __ATOMIC_RELAXED);

    /* 单腿模式过滤（无锁，mode/leg_mask 初始化后不变）*/
    if (s->req.mode == REC_MODE_SINGLE && leg >= 0) {
        if ((leg == 0 && !(s->req.leg_mask & 1)) ||
            (leg == 1 && !(s->req.leg_mask & 2)))
            return NSBC_OK;
    }

    /* ★ 架构硬约束：channels 永远=1 —— 不允许任何路径修改它 */
    if (frm->channels > 0 && frm->channels != 1) {
        llog(LOG_WARN, "rec", "rec_feed: frm->channels=%d != 1 (mono sess hard constraint)", frm->channels);
        /* 强制按 mono 算 nbytes（忽略 frm->channels）*/
    }

    size_t nbytes = frm->samples * 2;  /* 永远 mono: samples × 2 bytes (int16) */
    if (nbytes == 0) return NSBC_OK;

    /* 第一帧 rate 锁定 —— FILE* 非线程安全操作必须持锁
     * 仅第一帧进入一次，后续帧 rate_locked=1 跳过
     * ★ channels 不再改 —— 永远=1 */
    if (!s->rate_locked) {
        pthread_mutex_lock(&s->lock);
        if (s->closing || s->state != REC_ST_RECORDING || s->fp == NULL) {
            pthread_mutex_unlock(&s->lock); return NSBC_OK;
        }
        if (frm->rate > 0 && frm->rate != s->rate) {
            s->rate = frm->rate;
            rewind(s->fp);
            uint8_t hdr[44];
            fill_wav_header(hdr, s->rate, 1);  /* channels 永远=1 */
            if (fwrite(hdr, 1, 44, s->fp) == 44)
                fseek(s->fp, 44, SEEK_SET);
        }
        s->rate_locked = 1;
        pthread_mutex_unlock(&s->lock);
    }

    /* ★★★ 快路径：无锁 fwrite + bytes 更新 ★★★
     * fwrite 内部 libc FILE* 自带锁，安全。bytes/total_bytes 是普通 uint64_t，
     * 因为调用来自媒体线程（严格串行，一次只一个线程进来），不需要 atomic。 */
    uint64_t cap = s->mgr->cfg.max_bytes;
    if (cap > 0 && s->bytes + nbytes > cap) {
        /* 需要 segment 切换 —— CAS 抢 segment_switching flag，确保只有一个线程切换
         * 其他检测到 flag=1 的线程在下次调用时 skip */
        int expected = 0;
        if (__atomic_compare_exchange_n(&s->segment_switching, &expected, 1,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            pthread_mutex_lock(&s->lock);
            if (s->closing) { pthread_mutex_unlock(&s->lock); return NSBC_OK; }
            (void)segment_close_locked(s);    /* 内部也会置 segment_switching=1（幂等）*/
            if (segment_open_next_locked(s) != NSBC_OK) {
                s->state = REC_ST_FAILED;
                pthread_mutex_unlock(&s->lock); return NSBC_OK;
            }
            pthread_mutex_unlock(&s->lock);
            /* segment_open_next_locked 末尾已经重置 segment_switching=0 */
        } else {
            /* 另一个线程已经在切 segment，skip 本帧 */
            return NSBC_OK;
        }
    }

    /* ★ 时间轴对齐写（持锁：补静音 + 追加两步 FILE* 操作） */
    pthread_mutex_lock(&s->lock);
    if (!s->closing && s->state == REC_ST_RECORDING && s->fp != NULL)
        rec_wav_write_timed_locked(s, frm->pcm, frm->samples);
    pthread_mutex_unlock(&s->lock);
    return NSBC_OK;
}

int rec_feed(rec_sess_t *s, int leg, const media_frame_t *frm)
{
    if (s == NULL || frm == NULL) return NSBC_INVAL;
    if (!rec_enter(s)) return NSBC_OK;
    int rc = rec_feed_impl(s, leg, frm);
    rec_leave(s);
    return rc;
}

/* ---------- rec_stop ---------- */

/* 有界等待计数归零（sched_yield + 单调时钟 deadline，不用 usleep 长睡），超时返回 -1 */
static int rec_wait_zero(_Atomic int *cnt, uint64_t budget_ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t deadline = (uint64_t)ts.tv_sec * 1000ULL +
                        (uint64_t)ts.tv_nsec / 1000000ULL + budget_ms;
    while (__atomic_load_n(cnt, __ATOMIC_ACQUIRE) > 0) {
        sched_yield();
        clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = (uint64_t)ts.tv_sec * 1000ULL +
                       (uint64_t)ts.tv_nsec / 1000000ULL;
        if (now >= deadline) return -1;
    }
    return 0;
}

int rec_stop(rec_sess_t *s, char *path_out, size_t path_cap, uint64_t *bytes_out)
{
    if (s == NULL) return NSBC_INVAL;
    if (path_out != NULL && path_cap > 0) path_out[0] = '\0';
    if (bytes_out != NULL) *bytes_out = 0;

    /* gate 内原子认领 stop 所有权：closing 检查与置位在同一临界区完成，
     * 并发双 stop 只有一个执行者进入 drain/释放段，另一个返回 NSBC_NOENT 不再碰 s。 */
    pthread_mutex_lock(&g_rec_gate);
    if (!rec_live_has_locked(s) ||
        __atomic_load_n(&s->closing, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&g_rec_gate);
        return NSBC_NOENT;
    }
    __atomic_store_n(&s->closing, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_rec_gate);

    int drain_ok = 1;
    if (rec_wait_zero(&s->in_flight, 2000) != 0) drain_ok = 0;
    if (rec_wait_zero(&s->video_pending, 5000) != 0) drain_ok = 0;

    if (!drain_ok) {
        /* 超时绝不能 close 文件 / destroy mutex / free s 或 video_slots：
         * 未退出的 feed/writer 恢复后会继续访问它们。保持 closing=1 永久拒绝新 feed，
         * 本次内存与 fd 有意保留（宁漏不 UAF），仅归还并发额度并记一次 ERROR。 */
        llog(LOG_ERR, "rec",
             "rec_stop drain timeout in_flight=%d video_pending=%d — keep sess allocated (no UAF)",
             (int)__atomic_load_n(&s->in_flight, __ATOMIC_RELAXED),
             (int)__atomic_load_n(&s->video_pending, __ATOMIC_RELAXED));
        if (s->mgr) {
            __atomic_fetch_sub(&s->mgr->st.active, 1, __ATOMIC_RELAXED);
            __atomic_fetch_add(&s->mgr->st.failed, 1, __ATOMIC_RELAXED);
        }
        return NSBC_ERR;
    }

    pthread_mutex_lock(&s->lock);

    int rc = segment_close_locked(s);
    /* REQ-REC-006：关 raw_fp（G.711 原始路径）+ 清中间文件
     * raw 是纯原始码流，WAV 解码版才是 recording_stop_merge 消费的主文件 */
    if (s->raw_fp) {
        fflush(s->raw_fp);
        fsync(fileno(s->raw_fp));
        fclose(s->raw_fp);
        s->raw_fp = NULL;
        /* 拼路径删中间 raw 文件（与 rec_feed_raw 的延迟 open 路径模板一致） */
        if (s->raw_ext[0]) {
            char raw_path[REC_PATH_MAX];
            snprintf(raw_path, sizeof(raw_path), "%s/%s_%s_raw.%s",
                     s->date_dir, s->req.callid, s->leg_sfx, s->raw_ext);
            if (unlink(raw_path) != 0 && errno != ENOENT)
                llog(LOG_WARN, "rec", "unlink raw failed path=%s errno=%d", raw_path, errno);
        }
    }
    s->state = rc == NSBC_OK ? REC_ST_STOPPED : REC_ST_FAILED;

    /* path_out 输出当前最后一�?segment �?final_path —�?CDR 里显示的是主文件�?     * �?segment 场景�?seq>0 时我们把 base path（不�?_seq）返回给 caller�?     * 但实际落盘路径是�?seq 的。Web 层按 path glob 能找全所�?segment�?*/
    if (path_out != NULL && path_cap > 0) {
        if (rc == NSBC_OK)
            snprintf(path_out, path_cap, "%s", s->final_path);
        else
            path_out[0] = '\0';
    }
    if (bytes_out != NULL) *bytes_out = s->total_bytes;

    pthread_mutex_unlock(&s->lock);

    /* M1 视频轨收尾：pending 已 drain 到 0，writer 不再持有本 sess 的 slot/video_fp */
    if (s->video_fp != NULL) {
        fflush(s->video_fp);
        fsync(fileno(s->video_fp));
        fclose(s->video_fp);
        s->video_fp = NULL;
        llog(LOG_INFO, "rec",
             "video_fp CLOSE path=%s bytes=%llu drops=%llu",
             s->video_path, (unsigned long long)s->video_bytes,
             (unsigned long long)s->video_drops);
    }
    if (s->video_slots != NULL) {
        for (int i = 0; i < REC_VIDEO_SLOTS; ++i)
            free(s->video_slots[i].buf);
        free(s->video_slots);
        s->video_slots = NULL;
    }

    /* 先从 live-set 摘除，此后 rec_enter 不会再放行任何新访问者 */
    pthread_mutex_lock(&g_rec_gate);
    rec_live_del_locked(s);
    pthread_mutex_unlock(&g_rec_gate);

    pthread_mutex_destroy(&s->lock);

    if (s->mgr) {
        __atomic_fetch_sub(&s->mgr->st.active, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s->mgr->st.total, 1, __ATOMIC_RELAXED);
        if (rc != NSBC_OK)
            __atomic_fetch_add(&s->mgr->st.failed, 1, __ATOMIC_RELAXED);
        __atomic_fetch_add(&s->mgr->st.bytes_written, s->total_bytes, __ATOMIC_RELAXED);
    }

    /* 控制块外壳延迟 30s 隔离回收（不在此直接 free），防陈旧裸指针遭遇 ABA 地址复用 */
    pthread_mutex_lock(&g_rec_gate);
    s->retired_at_ms = nsbc_now_ms();
    s->live_next = g_quarantine_head;
    g_quarantine_head = s;
    pthread_mutex_unlock(&g_rec_gate);
    rec_quarantine_reap();
    return rc;
}

/* ---------- misc ---------- */

rec_state_t rec_state(const rec_sess_t *s)
{
    return s == NULL ? REC_ST_IDLE : s->state;
}

/* REQ-REC-006：喂原始 RTP payload（G.711a/u 直写 raw 文件 + 解码写 WAV）
 *
 * 无锁快路径（★ 每包 20ms，媒体线程严格串行）：
 *   - 仅 2 个 atomic load + FILE* fwrite（libc 内部锁） + bytes++
 *   - segment 切换 / raw_fp 延迟 open（第一包）才持 mutex
 *   - segment_switching=1 期间 skip（掉 1 帧可接受）*/
static int rec_feed_raw_impl(rec_sess_t *s, int leg, const void *payload,
                             size_t len, int payload_type)
{
    (void)leg;
    if (s == NULL || payload == NULL || len == 0) return NSBC_INVAL;
    /* ★ 关闭中快路径 —— rec_stop 已置 closing=1，立即返回避免进锁 */
    if (__atomic_load_n(&s->closing, __ATOMIC_RELAXED)) return NSBC_OK;
    /* ★ segment 切换中 —— skip 这一包（rewind/fclose/fopen 进行中）*/
    if (__atomic_load_n(&s->segment_switching, __ATOMIC_RELAXED)) return NSBC_OK;
    if (s->state != REC_ST_RECORDING) return NSBC_OK;

    /* ★ alloca 硬上限 —— SIP/RTP payload 不可能 >4KB */
    if (len > 4096) return NSBC_INVAL;

    /* G.711 → PCM 查表解码（栈缓冲 + 查表，零 malloc）*/
    int16_t *pcm_buf = (int16_t *)alloca(len * sizeof(int16_t));
    size_t pcm_samples = 0;
    switch (payload_type) {
        case 0:  pcm_samples = g711_ulaw_decode((const uint8_t *)payload, len, pcm_buf); break;
        case 8:  pcm_samples = g711_alaw_decode((const uint8_t *)payload, len, pcm_buf); break;
        default: pcm_samples = 0;  /* 非 G711 PT 暂不支持 PCM 解码 */
    }
    /* ★ 诊断（每 sess 一次）：音频 PT 解不了 → WAV 轨道是空的。
     * 这正是"合并后缺了某一边说话声"的第一嫌疑点 —— PT 链路不对马上能看到。 */
    if (pcm_samples == 0 && !s->pt_warned) {
        s->pt_warned = 1;
        llog(LOG_WARN, "rec",
             "rec_feed_raw: audio pt=%d not G.711 — PCM track empty for this leg (codec unsupported by recorder)",
             payload_type);
    }

    /* ★ feed_mode 锁：只允许一条路径（PCM 或 G711_RAW）写 fp
     * feed 路径先跑了 → raw 拒绝；raw 先跑了 → 锁定 mode=2 */
    int cur_mode = __atomic_load_n((int *)&s->feed_mode, __ATOMIC_RELAXED);
    if (cur_mode == 1) {
        llog(LOG_WARN, "rec", "rec_feed_raw: feed_mode=1(PCM) —— skipping (double-write guard)");
        return NSBC_OK;
    }
    __atomic_store_n((int *)&s->feed_mode, 2, __ATOMIC_RELAXED);

    /* ★ 架构硬约束：channels 永远=1 —— 禁止任何 stereo 转换 */
    if (s->channels >= 2) {
        llog(LOG_WARN, "rec", "rec_feed_raw: channels=%d (should be 1) —— FIXED", s->channels);
        s->channels = 1;
    }

    /* ---- raw_fp 延迟 open（持锁 —— FILE* 非线程安全 open） ----
     * 仅首帧触发一次，raw_fp 不为 NULL 时跳过锁 */
    if (s->raw_fp == NULL) {
        pthread_mutex_lock(&s->lock);
        if (s->raw_fp == NULL && !s->closing && s->state == REC_ST_RECORDING) {
            const char *ext;
            switch (payload_type) {
                case 0:  ext = "g711u"; break;
                case 8:  ext = "g711a"; break;
                default: ext = "raw";   break;
            }
            snprintf(s->raw_ext, sizeof(s->raw_ext), "%s", ext);
            char path[REC_PATH_MAX];
            snprintf(path, sizeof(path), "%s/%s_%s_raw.%s",
                     s->date_dir, s->req.callid, s->leg_sfx, ext);
            s->raw_fp = fopen(path, "ab");
            if (s->raw_fp != NULL) {
                (void)setvbuf(s->raw_fp, NULL, _IOFBF, 65536);
            }
        }
        pthread_mutex_unlock(&s->lock);
        if (s->raw_fp == NULL) return NSBC_ERR;
    }

    /* ★★★ 快路径：无锁 fwrite —— libc FILE* 内部锁保护 ★★★ */
    size_t w = fwrite(payload, 1, len, s->raw_fp);
    if (w != len) return NSBC_ERR;
    s->raw_bytes += len;

    /* ---- 写 PCM → WAV ----
     * ★ 永远 mono sess —— 不做 mono→stereo 复制（那是 MIXED 死路径的噪音根因）
     * stop 时 recording_apply_dp_action 会调 merge_stereo_wav 离线合并 a/b 两条 mono */
    if (pcm_samples > 0 && s->fp != NULL) {
        size_t pcm_bytes = pcm_samples * 2;  /* 永远 mono: samples × 2 bytes (int16) */

        /* max_bytes 切段保护 —— CAS 抢 segment_switching */
        uint64_t cap = s->mgr->cfg.max_bytes;
        if (cap > 0 && s->bytes + pcm_bytes > cap) {
            int expected = 0;
            if (__atomic_compare_exchange_n(&s->segment_switching, &expected, 1,
                                            0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
                pthread_mutex_lock(&s->lock);
                if (s->closing) { pthread_mutex_unlock(&s->lock); return NSBC_OK; }
                (void)segment_close_locked(s);
                if (segment_open_next_locked(s) != NSBC_OK) {
                    s->state = REC_ST_FAILED;
                    pthread_mutex_unlock(&s->lock); return NSBC_OK;
                }
                pthread_mutex_unlock(&s->lock);
            } else {
                return NSBC_OK;  /* 另一个线程在切 segment，skip */
            }
        }

        /* ★ 时间轴对齐写（持锁：补静音 + 追加两步 FILE* 操作） */
        pthread_mutex_lock(&s->lock);
        if (!s->closing && s->state == REC_ST_RECORDING && s->fp != NULL)
            rec_wav_write_timed_locked(s, pcm_buf, pcm_samples);
        pthread_mutex_unlock(&s->lock);
    }

    return NSBC_OK;
}

int rec_feed_raw(rec_sess_t *s, int leg, const void *payload,
                 size_t len, int payload_type)
{
    if (s == NULL || payload == NULL || len == 0) return NSBC_INVAL;
    if (!rec_enter(s)) return NSBC_OK;
    int rc = rec_feed_raw_impl(s, leg, payload, len, payload_type);
    rec_leave(s);
    return rc;
}

int rec_is_silence(const media_frame_t *frm, int threshold_dbov)
{
    size_t i; int64_t acc = 0;
    if (frm == NULL || frm->samples == 0) return 1;
    for (i = 0; i < frm->samples; ++i)
        acc += (int64_t)frm->pcm[i] * frm->pcm[i];
    (void)threshold_dbov;
    return acc == 0;
}

/* ---------- REQ-REC-007: path template 变量替换 ---------- */

/* 路径分量白名单清洗：caller/callee/callid 来自 SIP，含 ../ 可越出录音根目录 */
static void rec_sanitize_component(char *dst, size_t cap, const char *src)
{
    size_t i = 0;
    if (cap == 0) return;
    for (; src && *src && i + 1 < cap; ++src) {
        unsigned char c = (unsigned char)*src;
        int ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                 (c >= 'a' && c <= 'z') || c == '_' || c == '-' || c == '.' ||
                 c == '@' || c == '+';
        dst[i++] = ok ? (char)c : '_';
    }
    dst[i] = '\0';
    if (dst[0] == '\0' || !strcmp(dst, ".") || !strcmp(dst, ".."))
        snprintf(dst, cap, "_");
}

int rec_stop_extra_by_callid(rec_mgr_t *m, const char *callid,
                             char *first_path, size_t path_cap)
{
    if (m == NULL || callid == NULL || callid[0] == '\0') return 0;
    char scid[REC_CALLID_MAX];
    rec_sanitize_component(scid, sizeof(scid), callid);

    int stopped = 0;
    /* 每次只取一个 closing==0 的会话并在 gate 外 rec_stop，绝不持锁跑关闭流程 */
    for (int round = 0; round < 64; ++round) {
        rec_sess_t *found = NULL;
        pthread_mutex_lock(&g_rec_gate);
        for (uint32_t b = 0; b < REC_LIVE_BUCKETS && !found; ++b) {
            for (rec_sess_t *p = g_live_buckets[b]; p; p = p->live_next) {
                if (p->mgr == m && !p->closing && strcmp(p->req.callid, scid) == 0) {
                    found = p;
                    break;
                }
            }
        }
        pthread_mutex_unlock(&g_rec_gate);
        if (!found) break;

        char tmp[REC_PATH_MAX];
        int rc = rec_stop(found, tmp, sizeof(tmp), NULL);
        if (rc == NSBC_OK) {
            if (first_path && path_cap > 0 && first_path[0] == '\0')
                snprintf(first_path, path_cap, "%.*s", (int)path_cap - 1, tmp);
            stopped++;
        } else if (rc == NSBC_ERR) {
            /* drain 超时：closing 已置 1，下轮不会重复选中它 */
            continue;
        }
    }
    return stopped;
}

void rec_stop_all_for_mgr(rec_mgr_t *m)
{
    if (m == NULL) return;
    for (int round = 0; round < 256; ++round) {
        rec_sess_t *found = NULL;
        pthread_mutex_lock(&g_rec_gate);
        for (uint32_t b = 0; b < REC_LIVE_BUCKETS && !found; ++b) {
            for (rec_sess_t *p = g_live_buckets[b]; p; p = p->live_next) {
                if (p->mgr == m && !p->closing) { found = p; break; }
            }
        }
        pthread_mutex_unlock(&g_rec_gate);
        if (!found) break;
        rec_stop(found, NULL, 0, NULL);
    }
}

int resolve_rec_path_template(char *out, size_t out_cap,
                              const char *template,
                              const char *caller, const char *callee,
                              const char *callid, const char *base_dir)
{
    if (out == NULL || out_cap == 0 || callid == NULL || !callid[0])
        return NSBC_INVAL;
    if (base_dir == NULL || !base_dir[0])
        base_dir = "./recordings";

    /* SIP 标识一律清洗后再拼路径 */
    char scaller[128], scallee[128], scallid[128];
    rec_sanitize_component(scaller, sizeof(scaller),
                           (caller && caller[0]) ? caller : "anon");
    rec_sanitize_component(scallee, sizeof(scallee),
                           (callee && callee[0]) ? callee : "unknown");
    rec_sanitize_component(scallid, sizeof(scallid), callid);
    caller = scaller;
    callee = scallee;
    callid = scallid;

    /* 日期时间（UTC） */
    time_t now = time(NULL);
    struct tm tm;
    gmtime_r(&now, &tm);
    char date[16], time_str[16];
    snprintf(date, sizeof(date), "%04d%02d%02d",
             tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
    snprintf(time_str, sizeof(time_str), "%02d%02d%02d",
             tm.tm_hour, tm.tm_min, tm.tm_sec);
    char yyyy[8], mm[4], dd[4];
    snprintf(yyyy, sizeof(yyyy), "%04d", tm.tm_year + 1900);
    snprintf(mm,    sizeof(mm),    "%02d", tm.tm_mon + 1);
    snprintf(dd,    sizeof(dd),    "%02d", tm.tm_mday);

    /* 模板为空 → 默认：base_dir/date/{caller}-{callee}-{callid}.wav
     * REQ-REC-007：默认包含 caller/callee/callid，用户不配置也能直接按分机号检索 */
    if (template == NULL || !template[0]) {
        if (!caller || !caller[0]) caller = "anon";
        if (!callee || !callee[0]) callee = "unknown";
        return snprintf(out, out_cap, "%s/%s/%s-%s-%s.wav",
                        base_dir, date, caller, callee, callid);
    }

    /* 扫描模板字符串，替换 {var} */
    size_t pos = 0;
    for (const char *p = template; *p && pos + 1 < out_cap; ++p) {
        if (*p == '{' && *(p + 1)) {
            const char *end = strchr(p, '}');
            if (!end) { out[pos++] = *p; continue; }
            size_t varlen = (size_t)(end - p - 1);
            char var[32];
            if (varlen >= sizeof(var) - 1) varlen = sizeof(var) - 1;
            memcpy(var, p + 1, varlen); var[varlen] = '\0';

            const char *val = NULL;
            if (!strcmp(var, "caller"))      val = (caller && caller[0]) ? caller : "anon";
            else if (!strcmp(var, "callee")) val = (callee && callee[0]) ? callee : "unknown";
            else if (!strcmp(var, "callid")) val = callid;
            else if (!strcmp(var, "date"))   val = date;
            else if (!strcmp(var, "time"))   val = time_str;
            else if (!strcmp(var, "yyyy"))   val = yyyy;
            else if (!strcmp(var, "mm"))     val = mm;
            else if (!strcmp(var, "dd"))     val = dd;
            else if (!strcmp(var, "ext") || !strcmp(var, "suffix"))
                                              val = "wav";  /* 调用方覆盖——rec_open 时传 fmt 相关后缀 */
            else {
                /* 未知变量 → 原样输出 {xxx} */
                if (pos + varlen + 2 >= out_cap) break;
                out[pos++] = '{';
                memcpy(out + pos, var, varlen); pos += varlen;
                out[pos++] = '}';
                p = end;
                continue;
            }
            size_t vlen = strlen(val);
            if (pos + vlen >= out_cap) break;
            memcpy(out + pos, val, vlen); pos += vlen;
            p = end; /* 跳过 } */
        } else {
            out[pos++] = *p;
        }
    }
    out[pos] = '\0';

    /* 如果模板里没带目录前缀 → 自动加 date 子目录 */
    if (!strchr(out, '/') && !strchr(out, '\\')) {
        char with_dir[REC_PATH_MAX];
        snprintf(with_dir, sizeof(with_dir), "%s/%s/%s", base_dir, date, out);
        snprintf(out, out_cap, "%s", with_dir);
    } else if (out[0] != '/' && base_dir[0] == '/') {
        /* 绝对路径模板 → 直接用；否则拼 base_dir */
        char full[REC_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", base_dir, out);
        snprintf(out, out_cap, "%s", full);
    }
    return NSBC_OK;
}

/* ---------- REQ-REC-008: 两条 mono WAV → stereo 合并 ---------- */

/* 从 mono WAV 文件里解析出样本数 + PCM 数据（跳过 44B 头） */
static int read_mono_wav_pcm(const char *path, int *rate_out,
                              int16_t **pcm_out, size_t *samples_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NSBC_ERR;

    uint8_t hdr[44];
    if (fread(hdr, 1, 44, f) != 44) { fclose(f); return NSBC_ERR; }
    /* 验证 WAV magic */
    if (memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(f); return NSBC_ERR;
    }
    int rate = (int)(hdr[24] | (hdr[25] << 8) | (hdr[26] << 16) | (hdr[27] << 24));
    int channels = (int)(hdr[22] | (hdr[23] << 8));
    /* recorder.c 写的 WAV 是标准 44 字节头，data_size 在 offset 40-43 */
    uint32_t data_size = (uint32_t)(hdr[40] | (hdr[41] << 8) | (hdr[42] << 16) | (hdr[43] << 24));

    int16_t *pcm = (int16_t *)malloc(data_size > 0 ? data_size : 2);
    if (!pcm) { fclose(f); return NSBC_NOMEM; }
    size_t rd = fread(pcm, 1, data_size, f);
    fclose(f);
    (void)channels;
    *rate_out = rate;
    *pcm_out = pcm;
    *samples_out = rd / 2;
    return NSBC_OK;
}

/* 有声段 RMS（跳过静音帧，避免长静音把均值拉低）—— 通道响度对齐用 */
static double pcm_speech_rms(const int16_t *pcm, size_t n)
{
    if (pcm == NULL || n == 0) return 0.0;
    const size_t win = 160;   /* 20ms @ 8kHz */
    double acc = 0.0;
    size_t frames = 0;
    for (size_t i = 0; i + win <= n; i += win) {
        double s = 0.0;
        for (size_t j = 0; j < win; ++j)
            s += (double)pcm[i + j] * (double)pcm[i + j];
        if (s / (double)win > 300.0 * 300.0) { acc += s; ++frames; }
    }
    if (frames == 0) return 0.0;
    return sqrt(acc / (double)frames / (double)win);
}

/* 定点增益（带削顶保护），上限 +12dB —— 只用于录音后处理，不动在线通话 */
static void pcm_apply_gain(int16_t *pcm, size_t n, double gain)
{
    if (pcm == NULL || n == 0 || gain <= 1.001) return;
    if (gain > 4.0) gain = 4.0;
    for (size_t i = 0; i < n; ++i) {
        double v = (double)pcm[i] * gain;
        if (v > 32767.0) v = 32767.0;
        else if (v < -32768.0) v = -32768.0;
        pcm[i] = (int16_t)v;
    }
}

int merge_stereo_wav(const char *a_path, const char *b_path,
                     const char *out_path)
{
    if (!a_path || !b_path || !out_path) return NSBC_INVAL;

    int rate_a = 0, rate_b = 0;
    int16_t *pcm_a = NULL, *pcm_b = NULL;
    size_t samp_a = 0, samp_b = 0;

    if (read_mono_wav_pcm(a_path, &rate_a, &pcm_a, &samp_a) != NSBC_OK)
        return NSBC_ERR;
    if (read_mono_wav_pcm(b_path, &rate_b, &pcm_b, &samp_b) != NSBC_OK) {
        free(pcm_a); return NSBC_ERR;
    }
    int rate = rate_a > 0 ? rate_a : rate_b;

    /* ★ 通道响度对齐（2026-12-23）：AI 的 TTS 注入电平天然比主叫话机低
     * ~10dB（实测模型输出 rms≈2256 / peak≈14459，主叫 G.711 话务 rms≈7000+），
     * 混成立体声后听录音就是"AI 那边非常非常小"。
     * 按有声段 RMS 把明显偏弱的一路抬到强的一路水平（上限 +12dB，静音底噪
     * 不放大），只影响录音文件，不改变在线通话音量。 */
    {
        double rms_a = pcm_speech_rms(pcm_a, samp_a);
        double rms_b = pcm_speech_rms(pcm_b, samp_b);
        double loud = (rms_a > rms_b) ? rms_a : rms_b;
        if (loud > 500.0) {
            if (rms_a > 500.0 && rms_b > 500.0) {
                if (rms_b < rms_a * 0.7)
                    pcm_apply_gain(pcm_b, samp_b, rms_a / rms_b);
                else if (rms_a < rms_b * 0.7)
                    pcm_apply_gain(pcm_a, samp_a, rms_b / rms_a);
            }
        }
        llog(LOG_INFO, "rec",
             "MERGE loudness: rms_a=%.0f rms_b=%.0f (gain capped +12dB)", rms_a, rms_b);
    }

    size_t mix_samp = samp_a > samp_b ? samp_a : samp_b;
    size_t mix_bytes = mix_samp * 2 * 2; /* stereo 16bit = 4 bytes/sample */
    int16_t *stereo = (int16_t *)malloc(mix_bytes > 0 ? mix_bytes : 2);
    if (!stereo) { free(pcm_a); free(pcm_b); return NSBC_NOMEM; }

    for (size_t i = 0; i < mix_samp; ++i) {
        int16_t la = (i < samp_a) ? pcm_a[i] : 0;
        int16_t rb = (i < samp_b) ? pcm_b[i] : 0;
        stereo[i * 2]     = la;  /* A-leg → 左声道 */
        stereo[i * 2 + 1] = rb;  /* B-leg → 右声道 */
    }
    free(pcm_a); free(pcm_b);

    /* 写 stereo WAV —— 先确保目录存在（模板可能带多级子目录） */
    {
        char dir[REC_PATH_MAX];
        snprintf(dir, sizeof(dir), "%s", out_path);
        char *sl = strrchr(dir, '/');
        if (sl) { *sl = '\0'; mkdir_p(dir); }
    }
    FILE *fo = fopen(out_path, "wb");
    if (!fo) { free(stereo); return NSBC_ERR; }
    uint8_t hdr[44];
    memcpy(hdr, WAV_HEADER_SKELETON, 44);
    int byte_rate = rate * 2 * 2;
    hdr[22] = 2; hdr[23] = 0;  /* channels=2 */
    hdr[24] = (uint8_t)(rate & 0xff); hdr[25] = (uint8_t)((rate >> 8) & 0xff);
    hdr[26] = (uint8_t)((rate >> 16) & 0xff); hdr[27] = (uint8_t)((rate >> 24) & 0xff);
    hdr[28] = (uint8_t)(byte_rate & 0xff); hdr[29] = (uint8_t)((byte_rate >> 8) & 0xff);
    hdr[30] = (uint8_t)((byte_rate >> 16) & 0xff); hdr[31] = (uint8_t)((byte_rate >> 24) & 0xff);
    hdr[32] = 4; hdr[33] = 0;  /* block_align=4 */
    uint32_t data_sz = (uint32_t)mix_bytes;
    uint32_t riff_sz = data_sz + 36;
    hdr[4]  = (uint8_t)(riff_sz & 0xff); hdr[5]  = (uint8_t)((riff_sz >> 8) & 0xff);
    hdr[6]  = (uint8_t)((riff_sz >> 16) & 0xff); hdr[7]  = (uint8_t)((riff_sz >> 24) & 0xff);
    hdr[40] = (uint8_t)(data_sz & 0xff); hdr[41] = (uint8_t)((data_sz >> 8) & 0xff);
    hdr[42] = (uint8_t)((data_sz >> 16) & 0xff); hdr[43] = (uint8_t)((data_sz >> 24) & 0xff);

    int wok = (fwrite(hdr, 1, 44, fo) == 44 &&
               (mix_bytes == 0 || fwrite(stereo, 1, mix_bytes, fo) == mix_bytes) &&
               fflush(fo) == 0);
    if (wok) (void)fsync(fileno(fo));
    if (fclose(fo) != 0) wok = 0;
    free(stereo);
    if (!wok) { unlink(out_path); return NSBC_ERR; }
    return NSBC_OK;
}

void rec_mgr_stat(const rec_mgr_t *m, rec_stat_t *out)
{
    if (out == NULL) return;
    if (m != NULL) {
        out->total = __atomic_load_n(&m->st.total, __ATOMIC_RELAXED);
        out->active = __atomic_load_n(&m->st.active, __ATOMIC_RELAXED);
        out->failed = __atomic_load_n(&m->st.failed, __ATOMIC_RELAXED);
        out->bytes_written = __atomic_load_n(&m->st.bytes_written, __ATOMIC_RELAXED);
    } else {
        memset(out, 0, sizeof(*out));
    }
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
