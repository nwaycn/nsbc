/* playback_engine.c — Phase 3 Advanced Playback Engine（2026-10-15 增量）
 *
 * 单侧/双侧媒体注入：WAV → PCM S16LE → G.711（PCMU/PCMA 按协商 PT）→ RTP
 * 封装 → sendto relay fd。ticker 时间轮驱动周期性 pull+send；EOF 自动
 * stop 或 loop 模式循环。
 *
 * 依赖：snd_file.c（WAV+PCM 源）+ media_bridge.c（relay 暴露 API）
 *       + g711.c（共享 G.711 编码）+ codec_registry（G.729 回铃音）
 * 并发与回收契约（D2 #3/#8）：
 *   - 所有 g_pb_list / g_pb_retired / active / in_list / in_retired / del_refs /
 *     cb_busy / cb_done_safe 读写均在 g_pb_lock 内完成；
 *   - 不变量：active==1 ⇔ 在 g_pb_list（in_list==1）且不在退役链；active==0 的
 *     会话必在 g_pb_retired（in_retired==1，直到被回收者认领置 2）；
 *   - 外部停止方在 g_pb_lock 内把会话转为 active=0、del_refs=1 并入退役链后才在
 *     锁外调 tw_del（期间回收者绝不释放它）；tw_del 返回 1 说明不会再有回调执行，
 *     置 cb_done_safe=1；返回 0 则由该次回调出口在 g_pb_lock 内置 cb_done_safe=1；
 *   - 回调一旦在 g_pb_lock 内写好 cb_done_safe=1 解锁后绝不再访问 pb；
 *   - pb_reap_retired 只回收 in_retired==1 && del_refs==0 && !cb_busy &&
 *     cb_done_safe 的会话（可从任意线程调用），所有释放统一走 pb_free_ctx。
 */

#include "playback_engine.h"
#include "snd_file.h"
#include "media_bridge.h"
#include "g711.h"
#include "media_codec.h"   /* G.729 回铃音编码器（bcg729）及引用计数 */
#include "app_ctx.h"
#include "nsbc_common.h"
#include "log.h"
#include "obs.h"          /* PLAYBACK_START/STOP 事件推 events 主题 */
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <stdint.h>
#include <errno.h>
#include <math.h>

/* ---------- RTP 封装 ---------- */

static inline void rtp_write_u16(uint8_t *p, uint16_t v)
{ p[0] = (v >> 8) & 0xFF; p[1] = v & 0xFF; }

static inline void rtp_write_u32(uint8_t *p, uint32_t v)
{
    p[0] = (v >> 24) & 0xFF; p[1] = (v >> 16) & 0xFF;
    p[2] = (v >> 8) & 0xFF; p[3] = v & 0xFF;
}

/* ---------- pb_ctx：每个播放会话 ---------- */

#define PB_MAX_PARALLEL 256
#define PB_RTP_PT 0 /* 默认 PCMU（PT=0）；pb_start 优先取 A 腿协商的 G.711 PT */
#define PB_WAV_PATH_MAX 256
#define PB_MAX_FRAMES 800 /* 100ms @ 8kHz → 适配 timer_wheel 100ms 粒度
                            * （tw_add 被 round 到 tick_ms 整数倍，
                            *  PB_PULL_INTERVAL_MS=20 实际 ≈ 100ms 触发一次） */
#define PB_CHAIN_MAX 8   /* 多文件 chain 上限 —— 工号播报场景足够 */

typedef struct pb_ctx {
    void *call_key;
    int side;                 /* 0=A, 1=B, -1=both */
    int loop;                 /* 0=once, 1=loop */
    uint8_t pt;               /* RTP payload type：0=PCMU, 8=PCMA, 18=G.729 */
    /* 非 G.711 放音编码器（当前仅 G.729 回铃音）——pt 为 0/8 时保持 NULL，
     * 走 g711.c 的快路径；pb 释放时统一 fini。 */
    const codec_ops_t *cops;
    codec_sess_t      *cenc;
    int                pt_slot;  /* G.729 find_inc 引用槽位（释放时 codec_registry_dec）*/
    int stop_on_answer;       /* 1=B 腿 LEG_CONFIRMED 时 pb_stop_by_flag(c,1) 停
                                 * (ringback 行为)，
                                 * 0=不受接通影响 (playback / endless_playback / MoH) */
    tw_node_t tn;             /* 时间轮节点 */
    snd_src_t *snd;           /* 当前音频文件句柄（8k/mono/S16LE 统一输出） */
    rtp_relay_t *relay;       /* relay 指针（弱引用，bridge 自己管理生命周期） */
    nsbc_sa_t peer[2];        /* 两侧 peer 地址 */
    uint32_t ssrc;            /* 随机 SSRC */
    uint16_t seq;             /* RTP seq */
    uint32_t ts;              /* RTP timestamp（8000 per second） */
    volatile int active;      /* 1=在播（在 g_pb_list），0=已退役（g_pb_retired）*/
    uint64_t lazy_start_ms;   /* lazy start 计时起点（relay 还没创建时等待） */
    uint64_t last_tick_ms;    /* ★ 上次 timer_cb 时刻，用于动态计算 pull 量 */
    int total_pulled;         /* ★ 累计 pull 帧数（诊断用） */
    int total_sent;           /* ★ 累计 sendto 次数（诊断用） */
    char wav_path[PB_WAV_PATH_MAX];
    struct pb_ctx *next;      /* g_pb_list 或 g_pb_retired 链接（同一时刻只属一条链） */

    /* 生命周期状态（全部只在 g_pb_lock 内访问） */
    int in_list;
    int in_retired;           /* 0=不在退役链 1=在退役链 2=已被回收者认领 */
    int del_refs;             /* 1=外部停止方即将/正在锁外执行 tw_del（禁止回收）*/
    int cb_busy;              /* 1=回调主体正在执行 */
    int cb_done_safe;         /* 1=回调已退出（或绝不再执行）且解锁后不再访问 pb */

    /* ---- 内置回铃音（无 WAV 源）---- */
    uint8_t is_ringback;
    uint32_t rb_samples;

    /* ---- chain 多文件串联（启动前全部预打开，ticker 内零 snd_file_open）---- */
    int chain_count;                        /* 有效 chain 文件总数（>=1） */
    int chain_idx;                          /* 当前正在播的文件下标 */
    char *chain_wavs[PB_CHAIN_MAX];         /* strdup 副本，统一由 pb_free_ctx 释放 */
    snd_src_t *chain_snd[PB_CHAIN_MAX];     /* 预打开的后续文件句柄（0 号由 pb->snd 持有） */
} pb_ctx_t;

static pthread_mutex_t g_pb_lock = PTHREAD_MUTEX_INITIALIZER;
static pb_ctx_t *g_pb_list = NULL;
static pb_ctx_t *g_pb_retired = NULL;
static int g_pb_started = 0;
static uint64_t g_pb_total = 0;

/* 统一释放：仅当会话已从两条链摘除、无在途回调且不会有新回调时调用（不持 g_pb_lock）。 */
static void pb_free_ctx(pb_ctx_t *pb)
{
    if (pb == NULL) return;
    if (pb->cenc && pb->cops && pb->cops->fini)
        pb->cops->fini(pb->cenc);
    pb->cenc = NULL;
    pb->cops = NULL;
    if (pb->pt_slot > CODEC_NONE) {
        codec_registry_dec(pb->pt_slot);
        pb->pt_slot = 0;
    }
    if (pb->snd) {
        snd_file_close(pb->snd);
        pb->snd = NULL;
    }
    for (int i = 0; i < PB_CHAIN_MAX; ++i) {
        if (pb->chain_snd[i]) {
            snd_file_close(pb->chain_snd[i]);
            pb->chain_snd[i] = NULL;
        }
        free(pb->chain_wavs[i]);
        pb->chain_wavs[i] = NULL;
    }
    free(pb);
}

/* 回收所有已完成最后一次回调且无锁外 tw_del 在途的退役会话（任意线程可调）。 */
static void pb_reap_retired(void)
{
    pb_ctx_t *list = NULL;
    pthread_mutex_lock(&g_pb_lock);
    pb_ctx_t **pp = &g_pb_retired;
    while (*pp) {
        pb_ctx_t *p = *pp;
        if (p->in_retired == 1 && p->del_refs == 0 &&
            !p->cb_busy && p->cb_done_safe) {
            *pp = p->next;
            p->in_retired = 2;
            p->next = list;
            list = p;
        } else {
            pp = &p->next;
        }
    }
    pthread_mutex_unlock(&g_pb_lock);

    while (list) {
        pb_ctx_t *nx = list->next;
        pb_free_ctx(list);
        list = nx;
    }
}

/* 以下两个链表辅助函数调用方须已持 g_pb_lock；先摘 g_pb_list 再挂退役链 */
static void pb_unlink_list_locked(pb_ctx_t *pb)
{
    if (!pb->in_list) return;
    pb_ctx_t **pp = &g_pb_list;
    while (*pp && *pp != pb) pp = &(*pp)->next;
    if (*pp == pb) *pp = pb->next;
    pb->in_list = 0;
}

static void pb_push_retired_locked(pb_ctx_t *pb)
{
    if (pb->in_retired) return;
    pb->in_retired = 1;
    pb->next = g_pb_retired;
    g_pb_retired = pb;
}

/* 外部停止第一步（持 g_pb_lock）：active 1→0、出活动链表、入退役链并标记 del_refs=1 */
static void pb_mark_stopping_locked(pb_ctx_t *pb)
{
    pb->active = 0;
    pb_unlink_list_locked(pb);
    pb_push_retired_locked(pb);
    pb->del_refs = 1;
}

static void pb_emit_stop_events(void *call_key, int side, const char *wav)
{
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    llog(LOG_INFO, "pb", "STOP call=%p side=%d", call_key, side);
    obs_event(6, "PLAYBACK_STOP", "call=%p side=%d wav=%s",
              call_key, side, wav ? wav : "");
    if (ctx && ctx->esl_event_fire && wav)
        ctx->esl_event_fire("PLAYBACK_STOP", wav, strlen(wav));
}

/* 外部停止第二步：锁外 tw_del，随后清 del_refs（tw_del==1 时同时标记 cb_done_safe），
 * 最后统一调 pb_reap_retired 回收可释放项。之后不再触碰 pb。 */
static int pb_finish_stop(nsbc_ctx_t *ctx, pb_ctx_t *pb, int emit_event)
{
    int dequeued = (ctx && ctx->tw) ? tw_del(ctx->tw, &pb->tn) : 0;
    /* del_refs==1 保护 pb 不被回收，下列字段自发布后不再修改 */
    void *ck = pb->call_key;
    int side = pb->side;
    char wav_copy[PB_WAV_PATH_MAX];
    memcpy(wav_copy, pb->wav_path, sizeof(wav_copy));
    wav_copy[sizeof(wav_copy) - 1] = '\0';

    pthread_mutex_lock(&g_pb_lock);
    pb->del_refs = 0;
    if (dequeued && !pb->cb_busy)
        pb->cb_done_safe = 1;
    pthread_mutex_unlock(&g_pb_lock);

    if (emit_event)
        pb_emit_stop_events(ck, side, wav_copy);
    pb_reap_retired();
    return NSBC_OK;
}

/* ---------- 全局 registry 初始化 ---------- */

int pb_engine_start(void)
{
    int first = 0;
    pthread_mutex_lock(&g_pb_lock);
    if (!__atomic_load_n(&g_pb_started, __ATOMIC_RELAXED)) {
        __atomic_store_n(&g_pb_started, 1, __ATOMIC_RELAXED);
        first = 1;
    }
    pthread_mutex_unlock(&g_pb_lock);
    if (first)
        llog(LOG_INFO, "pb", "playback engine started (snd_file + G.711 encode)");
    return NSBC_OK;
}

void pb_engine_stop(void)
{
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    pb_ctx_t *batch[PB_MAX_PARALLEL];
    int nb = 0;

    pthread_mutex_lock(&g_pb_lock);
    __atomic_store_n(&g_pb_started, 0, __ATOMIC_RELAXED);
    pb_ctx_t *p = g_pb_list;
    while (p && nb < PB_MAX_PARALLEL) {
        pb_ctx_t *nx = p->next;
        pb_mark_stopping_locked(p);
        batch[nb++] = p;
        p = nx;
    }
    pthread_mutex_unlock(&g_pb_lock);

    /* 锁外 tw_del；每个 batch[i] 在轮到自己前由 del_refs==1 保护不被回收 */
    for (int i = 0; i < nb; ++i)
        (void)pb_finish_stop(ctx, batch[i], 0);

    /* 已退役且回调已退出的会话（含此前退役遗留）一并回收 */
    pb_reap_retired();
    llog(LOG_INFO, "pb", "playback engine stopped");
}

/* ---------- 定时器回调：pull PCM → 编码 → sendto ---------- */

#define PB_FRAMES_PER_MS 8

#define PB_RTP_PTIME_MS 20
#define PB_RTP_FRAMES_PER_PACKET 160 /* 20ms × 8kHz */
#define PB_TICK_MS 100                /* timer_wheel tick_ms */
#define PB_PACKETS_PER_TICK 5         /* 100 / 20 = 5 个 RTP 包/次 tick */

/* ★ 内置标准回铃音合成：450Hz 正弦，1s 响 / 4s 停（5s 周期）。 */
#define RB_TONE_HZ     450
#define RB_TONE_AMP    5000
#define RB_ON_MS       1000
#define RB_PERIOD_MS   5000
#define RB_SR          8000

static int pb_ringback_pull(pb_ctx_t *pb, int16_t *buf, int frames)
{
    for (int i = 0; i < frames; ++i) {
        uint32_t n = pb->rb_samples++;
        uint32_t ms = n / (RB_SR / 1000);   /* 采样号 → 毫秒 */
        if ((ms % RB_PERIOD_MS) < RB_ON_MS) {
            double ph = 2.0 * 3.14159265358979323846 * RB_TONE_HZ *
                        (double)n / (double)RB_SR;
            buf[i] = (int16_t)(RB_TONE_AMP * sin(ph));
        } else {
            buf[i] = 0;
        }
    }
    return frames;
}

static void pb_timer_cb(uint64_t now_ms, void *arg)
{
    pb_ctx_t *pb = (pb_ctx_t *)arg;
    if (pb == NULL) return;

    /* 入口握手：外部停止已置 active=0 时本轮绝不再 re-arm，且解锁后立即返回 */
    pthread_mutex_lock(&g_pb_lock);
    if (!pb->active) {
        pb_unlink_list_locked(pb);
        pb_push_retired_locked(pb);
        pb->cb_busy = 0;
        pb->cb_done_safe = 1;
        pthread_mutex_unlock(&g_pb_lock);
        return;   /* 此后绝不访问 pb */
    }
    pb->cb_busy = 1;
    pb->cb_done_safe = 0;
    pthread_mutex_unlock(&g_pb_lock);

    /* 回收历史已安全退役会话（当前 pb 的 cb_done_safe=0，绝不会被回收） */
    pb_reap_retired();

    int rearm = 1;
    int self_stop_ev = 0;
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx || !ctx->tw) { rearm = 0; goto done; }

    /* lazy start：relay 还没创建时继续等 */
    if (!pb->relay) {
        if (!pb->lazy_start_ms) pb->lazy_start_ms = now_ms;
        if (now_ms - pb->lazy_start_ms > 5000) {
            llog(LOG_WARN, "pb", "lazy start TIMEOUT call=%p", pb->call_key);
            rearm = 0;
            self_stop_ev = 1;
            goto done;
        }
        rtp_relay_t *relay = NULL;
        nsbc_sa_t peer[2] = {{0}};
        if (ctx->bridge &&
            bridge_lookup_relay((bridge_mgr_t *)ctx->bridge, pb->call_key,
                                &relay, peer) == NSBC_OK && relay) {
            pb->relay = relay;
            pb->peer[0] = peer[0];
            pb->peer[1] = peer[1];
            pb->lazy_start_ms = 0;
            llog(LOG_INFO, "pb", "lazy start READY call=%p relay=%p",
                 pb->call_key, (void *)relay);
        } else {
            goto done;   /* rearm=1，在 done: 锁内统一重挂 */
        }
    }

    /* peer latch refresh：NAT 地址学到后切换 */
    if (ctx->bridge) {
        rtp_relay_t *relay2 = NULL;
        nsbc_sa_t peer2[2] = {{0}};
        if (bridge_lookup_relay((bridge_mgr_t *)ctx->bridge, pb->call_key,
                                &relay2, peer2) == NSBC_OK && relay2) {
            pb->relay = relay2;
            for (int sd = 0; sd < 2; ++sd) {
                if (peer2[sd].len == 0) continue;
                if (pb->peer[sd].len > 0 &&
                    nsbc_sa_eq(&pb->peer[sd], &peer2[sd])) continue;
                char ob[64] = "-", nb[64] = "-";
                if (pb->peer[sd].len > 0) nsbc_sa_fmt(&pb->peer[sd], ob, sizeof(ob));
                nsbc_sa_fmt(&peer2[sd], nb, sizeof(nb));
                llog(LOG_INFO, "pb", "peer[%d] RELATCH call=%p %s → %s",
                     sd, pb->call_key, ob, nb);
                pb->peer[sd] = peer2[sd];
            }
        }
    }

    /* ★ 先检查目标腿 peer/fd 就绪情况，再 pull WAV：未就绪时直接重挂 timer，
     * 绝不消费音频样本（D2 #8：修复未就绪丢 100ms 语音） */
    int fds[2] = {-1, -1};
    int rmask = 0;
    for (int sd = 0; sd < 2; ++sd) {
        if (pb->side != PB_SIDE_BOTH && pb->side != sd) continue; /* 已校验 side∈{-1,0,1} */
        if (pb->peer[sd].len == 0) continue;
        int f = rtp_relay_fd(pb->relay, sd);
        if (f < 0) continue;
        fds[sd] = f;
        rmask |= (1 << sd);
    }
    if (rmask == 0)
        goto done;   /* peer/fd 未就绪：不 pull，直接 re-arm 下一 tick */

    const int total_frames = PB_RTP_FRAMES_PER_PACKET * PB_PACKETS_PER_TICK;
    int16_t pcm_buf[PB_MAX_FRAMES];
    int pulled = pb->is_ringback
                     ? pb_ringback_pull(pb, pcm_buf, total_frames)
                     : snd_file_pull(pb->snd, pcm_buf, total_frames, pb->loop);
    if (pulled > 0)
        pb->total_pulled += pulled;

    if (pulled <= 0) {
        /* EOF —— chain 预打开了下一文件，切换句柄零 open 开销 */
        if (pb->chain_count > 1 && pb->chain_idx < pb->chain_count - 1) {
            int next_idx = pb->chain_idx + 1;
            snd_src_t *next_snd = pb->chain_snd[next_idx];
            const char *next_wav = pb->chain_wavs[next_idx];
            if (!next_snd) {
                llog(LOG_WARN, "pb",
                     "chain next snd missing idx=%d — stopping", next_idx);
                rearm = 0;
                self_stop_ev = 1;
                goto done;
            }
            llog(LOG_INFO, "pb", "chain EOF idx=%d → start idx=%d path=%s",
                 pb->chain_idx, next_idx, next_wav ? next_wav : "?");
            if (pb->snd) snd_file_close(pb->snd);
            pb->snd = next_snd;
            pb->chain_snd[next_idx] = NULL;
            pb->chain_idx = next_idx;
            goto done;   /* 下一 tick 从新文件拉取 */
        }
        llog(LOG_INFO, "pb", "EOF call=%p chain_idx=%d/%d → stop",
             pb->call_key, pb->chain_idx, pb->chain_count);
        rearm = 0;
        self_stop_ev = 1;
        goto done;
    }

    if (pb->total_sent < 3) {
        llog(LOG_INFO, "pb", "tick call=%p pulled=%d total_pulled=%d rmask=%d",
             pb->call_key, pulled, pb->total_pulled, rmask);
    }

    /* 拆包发送：每次 160 帧（20ms），双腿模式同一份 RTP 分别发给两侧，seq/ts 只推进一次 */
    int remaining = pulled;
    int offset = 0;
    int pkts = 0;
    int bad_fd = 0;
    while (remaining > 0) {
        if (!pb->active) { rearm = 0; break; } /* 外部停止中途生效则尽快退出 */
        int pkt_frames = remaining >= PB_RTP_FRAMES_PER_PACKET
                       ? PB_RTP_FRAMES_PER_PACKET : remaining;
        uint8_t payload[PB_RTP_FRAMES_PER_PACKET];
        size_t enc = 0;
        if (pb->pt == 0 || pb->pt == 8) {
            enc = (pb->pt == 8)
                ? g711_alaw_encode(pcm_buf + offset, pkt_frames, payload)
                : g711_ulaw_encode(pcm_buf + offset, pkt_frames, payload);
        } else if (pb->cenc && pb->cops && pb->cops->encode) {
            media_frame_t mf;
            memset(&mf, 0, sizeof(mf));
            mf.pcm = pcm_buf + offset;
            mf.samples = (size_t)pkt_frames;
            mf.rate = 8000;
            mf.channels = 1;
            mf.rtp_ts = pb->ts;
            if (pb->cops->encode(pb->cenc, &mf, payload, sizeof(payload),
                                 &enc) != NSBC_OK)
                enc = 0;
        }
        if (enc == 0 || enc > sizeof(payload)) break;

        uint8_t rtp_frame[12 + PB_RTP_FRAMES_PER_PACKET];
        memset(rtp_frame, 0, 12);
        rtp_frame[0] = 0x80;
        rtp_frame[1] = pb->pt;
        rtp_write_u16(&rtp_frame[2], pb->seq);
        rtp_write_u32(&rtp_frame[4], pb->ts);
        rtp_write_u32(&rtp_frame[8], pb->ssrc);
        memcpy(&rtp_frame[12], payload, enc);
        int rtp_len = 12 + (int)enc;

        for (int sd = 0; sd < 2; ++sd) {
            if (!(rmask & (1 << sd))) continue;
            ssize_t sret = sendto(fds[sd], rtp_frame, (size_t)rtp_len, MSG_NOSIGNAL,
                                  (const struct sockaddr *)&pb->peer[sd].ss,
                                  pb->peer[sd].len);
            pb->total_sent++;
            pkts++;
            if (sret != rtp_len) {
                llog(LOG_WARN, "pb",
                     "sendto FAIL side=%d ret=%zd expect=%d errno=%d",
                     sd, sret, rtp_len, errno);
                if (errno == ENOTSOCK || errno == EBADF) {
                    bad_fd = 1;
                    break;
                }
            }
        }
        pb->seq++;
        pb->ts += (uint32_t)pkt_frames;
        if (bad_fd) {
            llog(LOG_WARN, "pb", "fd invalid self-stop call=%p", pb->call_key);
            rearm = 0;
            self_stop_ev = 1;
            break;
        }

        offset += pkt_frames;
        remaining -= pkt_frames;
    }

    if (pb->total_sent > 0 && pb->total_sent <= 5) {
        llog(LOG_INFO, "pb", "sendto OK tick call=%p pkts=%d total=%d ts=%lu",
             pb->call_key, pkts, pb->total_sent, (unsigned long)pb->ts);
    }

done:
    if (self_stop_ev)
        pb_emit_stop_events(pb->call_key, pb->side, pb->wav_path);

    /* 唯一出口临界区：持 g_pb_lock 重挂 timer，或转 active=0 并转入退役链。
     * 解锁后绝不再访问 pb（退役节点可被任意线程的回收器立即释放）。 */
    pthread_mutex_lock(&g_pb_lock);
    if (!rearm || !ctx || !ctx->tw)
        pb->active = 0;
    if (pb->active) {
        if (tw_add(ctx->tw, &pb->tn, now_ms + 1, pb_timer_cb, pb) != NSBC_OK)
            pb->active = 0;
    }
    if (pb->active) {
        pb->cb_busy = 0;
        pb->cb_done_safe = 0;
    } else {
        pb_unlink_list_locked(pb);
        pb_push_retired_locked(pb);
        pb->cb_busy = 0;
        pb->cb_done_safe = 1;
    }
    pthread_mutex_unlock(&g_pb_lock);
}

/* ---------- pb_start ---------- */

static int pb_valid_side(int side)
{
    return side == PB_SIDE_BOTH || side == 0 || side == 1;
}

/* 默认 PT：从 A 腿协商结果取 G.711 PT（PCMU=0/PCMA=8），非 PCMA 默认 PCMU=0 */
static int pb_default_g711_pt(void *call_key)
{
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (ctx && ctx->bridge && call_key) {
        char cname[32] = {0};
        if (bridge_negotiated_codec_name((bridge_mgr_t *)ctx->bridge,
                                         call_key, 0, cname, sizeof(cname))) {
            if (strcasecmp(cname, "PCMA") == 0 || strcasecmp(cname, "G711A") == 0)
                return 8;
        }
    }
    return PB_RTP_PT;
}

/* 统一文件/chain 启动：全部参数校验与 chain 文件预打开都在挂 timer 之前完成 */
static int pb_start_files(void *call_key, const char **wavs, int n,
                          int side, int loop, int pt, int stop_on_answer,
                          pb_ctx_t **out)
{
    if (out) *out = NULL;
    if (!__atomic_load_n(&g_pb_started, __ATOMIC_ACQUIRE) || !call_key ||
        !wavs || n <= 0 || n > PB_CHAIN_MAX)
        return NSBC_INVAL;
    if (!pb_valid_side(side)) {
        llog(LOG_WARN, "pb", "pb_start: invalid side=%d", side);
        return NSBC_INVAL;
    }
    if (pt != 0 && pt != 8) {
        llog(LOG_WARN, "pb", "pb_start: unsupported pt=%d (PCMU=0/PCMA=8)", pt);
        return NSBC_NOTSUP;
    }

    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx || !ctx->tw || !ctx->bridge)
        return NSBC_ERR;

    /* 过滤空路径并校验长度（≥ PB_WAV_PATH_MAX 直接拒绝，不静默截断） */
    const char *valid[PB_CHAIN_MAX];
    int cnt = 0;
    for (int i = 0; i < n; ++i) {
        const char *w = wavs[i];
        if (!w || !w[0]) continue;
        if (strlen(w) >= PB_WAV_PATH_MAX) {
            llog(LOG_WARN, "pb", "pb_start: wav path too long (%zu >= %u)",
                 strlen(w), (unsigned)PB_WAV_PATH_MAX);
            return NSBC_INVAL;
        }
        valid[cnt++] = w;
    }
    if (cnt == 0)
        return NSBC_INVAL;

    /* 先停同 call_key 已有会话（防叠加“停不掉的放音”） */
    while (pb_stop(call_key) == NSBC_OK) { }

    /* lookup relay + peer（未就绪走 lazy start 重试） */
    rtp_relay_t *relay = NULL;
    nsbc_sa_t peer[2] = {{0}};
    int rc = bridge_lookup_relay((bridge_mgr_t *)ctx->bridge, call_key, &relay, peer);
    if (rc != NSBC_OK || !relay) {
        llog(LOG_INFO, "pb", "lookup_relay pending call=%p (lazy start)", call_key);
        relay = NULL;
    }

    pb_ctx_t *pb = calloc(1, sizeof(*pb));
    if (!pb) return NSBC_NOMEM;
    pb->call_key = call_key;
    pb->side = side;
    pb->loop = (cnt > 1) ? 0 : (loop ? 1 : 0);
    pb->pt = (uint8_t)pt;
    pb->stop_on_answer = stop_on_answer ? 1 : 0;
    pb->relay = relay;
    pb->peer[0] = peer[0];
    pb->peer[1] = peer[1];
    pb->ssrc = (uint32_t)rand();
    snprintf(pb->wav_path, sizeof(pb->wav_path), "%s", valid[0]);
    pb->chain_count = cnt;
    pb->chain_idx = 0;

    int backend = 0;
    rc = snd_file_open(valid[0], &pb->snd, 0 /* auto fallback */, &backend);
    if (rc != NSBC_OK || !pb->snd) {
        llog(LOG_WARN, "pb", "snd_file_open FAIL path=%s rc=%d", valid[0], rc);
        pb_free_ctx(pb);
        return NSBC_ERR;
    }
    llog(LOG_INFO, "pb", "snd_file_open OK path=%s backend=%d orig_rate=%d ch=%d",
         valid[0], backend, snd_file_rate(pb->snd), snd_file_channels(pb->snd));

    for (int i = 0; i < cnt; ++i) {
        pb->chain_wavs[i] = strdup(valid[i]);
        if (!pb->chain_wavs[i]) {
            pb_free_ctx(pb);
            return NSBC_NOMEM;
        }
    }
    /* chain 后续文件在调用线程预打开，ticker 回调内绝不执行 snd_file_open */
    for (int i = 1; i < cnt; ++i) {
        rc = snd_file_open(valid[i], &pb->chain_snd[i], 0, NULL);
        if (rc != NSBC_OK || !pb->chain_snd[i]) {
            llog(LOG_WARN, "pb", "chain pre-open FAIL path=%s rc=%d", valid[i], rc);
            pb_free_ctx(pb);
            return NSBC_ERR;
        }
    }

    tw_node_init(&pb->tn);

    /* 原子完成：活动数上限检查 + 入 g_pb_list + tw_add（锁序 g_pb_lock → tw lock） */
    pthread_mutex_lock(&g_pb_lock);
    int active_n = 0;
    for (pb_ctx_t *q = g_pb_list; q; q = q->next)
        if (q->active) active_n++;
    int started_now = __atomic_load_n(&g_pb_started, __ATOMIC_RELAXED);
    if (!started_now || active_n >= PB_MAX_PARALLEL) {
        pthread_mutex_unlock(&g_pb_lock);
        pb_free_ctx(pb);
        llog(LOG_WARN, "pb", "pb_start rejected: engine_stopped=%d active=%d cap=%d",
             !started_now, active_n, PB_MAX_PARALLEL);
        return NSBC_ERR;
    }
    pb->active = 1;
    pb->in_list = 1;
    pb->next = g_pb_list;
    g_pb_list = pb;
    {
        uint64_t expire = nsbc_now_ms() + 1;
        int trc = tw_add(ctx->tw, &pb->tn, expire, pb_timer_cb, pb);
        if (trc != NSBC_OK) {
            pb_unlink_list_locked(pb);
            pb->active = 0;
            pthread_mutex_unlock(&g_pb_lock);
            pb_free_ctx(pb);   /* tw_add 失败 ⇒ 定时器未入轮，无回调可触达 */
            return NSBC_ERR;
        }
    }
    __atomic_add_fetch(&g_pb_total, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_pb_lock);

    /* 发布后只使用本地副本记录/发事件（并发 pb_stop 可能已结束并释放会话） */
    char wav_copy[PB_WAV_PATH_MAX];
    snprintf(wav_copy, sizeof(wav_copy), "%s", valid[0]);
    int loop_eff = (cnt > 1) ? 0 : (loop ? 1 : 0);
    llog(LOG_INFO, "pb", "START call=%p side=%d loop=%d pt=%u wav=%s",
         call_key, side, loop_eff, (unsigned)pt, wav_copy);
    obs_event(6, "PLAYBACK_START", "call=%p side=%d wav=%s loop=%d",
              call_key, side, wav_copy, loop_eff);

    if (ctx->esl_event_fire) {
        char jbuf[512];
        int n = snprintf(jbuf, sizeof(jbuf),
                         "{\"call_key\":\"%p\",\"side\":%d,\"wav\":\"%s\",\"loop\":%d}",
                         call_key, side, wav_copy, loop_eff);
        if (n >= 0) {
            size_t len = ((size_t)n < sizeof(jbuf)) ? (size_t)n : strlen(jbuf);
            ctx->esl_event_fire("PLAYBACK_START", jbuf, len);
        }
    }

    if (out) *out = pb;
    return NSBC_OK;
}

int pb_start(void *call_key, const char *wav_path, int side, int loop,
             pb_ctx_t **out)
{
    return pb_start_ex(call_key, wav_path, side, loop, pb_default_g711_pt(call_key),
                       0, out);
}

int pb_start_ex(void *call_key, const char *wav_path, int side, int loop,
                 int pt, int stop_on_answer, pb_ctx_t **out)
{
    const char *one[1];
    one[0] = wav_path;
    return pb_start_files(call_key, one, 1, side, loop, pt, stop_on_answer, out);
}

/* ★ 内置回铃音启动（183 preanswer 自动放音用）：与 pb_start_ex 同一套
 * 注册/时间轮链路，音频源为实时合成（snd=NULL）。 */
int pb_start_ringback(void *call_key, int side, int pt)
{
    if (!__atomic_load_n(&g_pb_started, __ATOMIC_ACQUIRE) || !call_key)
        return NSBC_INVAL;
    if (!pb_valid_side(side)) {
        llog(LOG_WARN, "pb", "pb_start_ringback: invalid side=%d", side);
        return NSBC_INVAL;
    }
    if (pt != 0 && pt != 8 && pt != 18) {
        llog(LOG_WARN, "pb", "pb_start_ringback: unsupported pt=%d", pt);
        return NSBC_NOTSUP;
    }
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx || !ctx->tw || !ctx->bridge)
        return NSBC_ERR;

    rtp_relay_t *relay = NULL;
    nsbc_sa_t peer[2] = {{0}};
    if (bridge_lookup_relay((bridge_mgr_t *)ctx->bridge, call_key, &relay, peer)
            != NSBC_OK || !relay) {
        llog(LOG_WARN, "pb", "pb_start_ringback: relay not ready call=%p", call_key);
        return NSBC_NOENT;
    }

    while (pb_stop(call_key) == NSBC_OK) { }   /* 单 call 只保留一个播放 ctx */

    pb_ctx_t *pb = calloc(1, sizeof(*pb));
    if (!pb)
        return NSBC_NOMEM;
    pb->call_key = call_key;
    pb->side = side;
    pb->loop = 1;
    pb->pt = (uint8_t)pt;
    pb->stop_on_answer = 1;
    pb->is_ringback = 1;
    pb->relay = relay;
    pb->peer[0] = peer[0];
    pb->peer[1] = peer[1];
    pb->ssrc = (uint32_t)rand();
    snprintf(pb->wav_path, sizeof(pb->wav_path), "tone:ringback");

    /* G.729：find_inc 钉住模块引用直到 pb_free_ctx 释放，防编码器存活期间 dlclose */
    if (pt != 0 && pt != 8) {
        int cslot = 0;
        const codec_ops_t *ops = codec_registry_find_inc(CODEC_G729, &cslot);
        codec_sess_t *sess = NULL;
        int crc = NSBC_NOTSUP;
        if (ops && ops->encode) {
            if (ops->encoder_init)
                crc = ops->encoder_init(NULL, &sess);
            else if (ops->init)
                crc = ops->init(NULL, &sess);
            if (crc == NSBC_OK && sess == NULL)
                crc = NSBC_ERR;
        }
        if (crc != NSBC_OK) {
            llog(LOG_WARN, "pb",
                 "pb_start_ringback: g729 encoder init rc=%d call=%p — skip",
                 crc, call_key);
            if (sess && ops && ops->fini) ops->fini(sess);
            if (ops) codec_registry_dec(cslot);
            free(pb);
            return NSBC_NOTSUP;
        }
        pb->cops = ops;
        pb->cenc = sess;
        pb->pt_slot = cslot;
    }

    tw_node_init(&pb->tn);

    pthread_mutex_lock(&g_pb_lock);
    int active_n = 0;
    for (pb_ctx_t *q = g_pb_list; q; q = q->next)
        if (q->active) active_n++;
    if (!__atomic_load_n(&g_pb_started, __ATOMIC_RELAXED) ||
        active_n >= PB_MAX_PARALLEL) {
        pthread_mutex_unlock(&g_pb_lock);
        pb_free_ctx(pb);
        llog(LOG_WARN, "pb", "ringback rejected: active=%d cap=%d",
             active_n, PB_MAX_PARALLEL);
        return NSBC_ERR;
    }
    pb->active = 1;
    pb->in_list = 1;
    pb->next = g_pb_list;
    g_pb_list = pb;
    uint64_t expire = nsbc_now_ms() + 1;
    int trc = tw_add(ctx->tw, &pb->tn, expire, pb_timer_cb, pb);
    if (trc != NSBC_OK) {
        pb_unlink_list_locked(pb);
        pb->active = 0;
        pthread_mutex_unlock(&g_pb_lock);
        pb_free_ctx(pb);
        return NSBC_ERR;
    }
    __atomic_add_fetch(&g_pb_total, 1, __ATOMIC_RELAXED);
    pthread_mutex_unlock(&g_pb_lock);

    llog(LOG_INFO, "pb", "ringback tw_add expire=%lu call=%p pt=%d side=%d",
         (unsigned long)expire, call_key, pt, side);
    llog(LOG_NOTICE, "pb", "RINGBACK START call=%p side=%d pt=%d",
         call_key, side, pt);

    obs_event(6, "PLAYBACK_START",
              "call=%p side=%d wav=tone:ringback loop=1", call_key, side);

    if (ctx->esl_event_fire) {
        char jbuf[512];
        int n = snprintf(jbuf, sizeof(jbuf),
                         "{\"call_key\":\"%p\",\"side\":%d,\"wav\":\"tone:ringback\",\"loop\":1}",
                         call_key, side);
        if (n >= 0) {
            size_t len = ((size_t)n < sizeof(jbuf)) ? (size_t)n : strlen(jbuf);
            ctx->esl_event_fire("PLAYBACK_START", jbuf, len);
        }
    }
    return NSBC_OK;
}

/* ---------- pb_stop ---------- */

int pb_stop(void *call_key)
{
    if (!call_key) return NSBC_INVAL;
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx) return NSBC_ERR;

    pthread_mutex_lock(&g_pb_lock);
    pb_ctx_t *pb = g_pb_list;
    while (pb && (pb->call_key != call_key || !pb->active)) pb = pb->next;
    if (!pb) {
        pthread_mutex_unlock(&g_pb_lock);
        return NSBC_NOENT;
    }
    pb_mark_stopping_locked(pb);
    pthread_mutex_unlock(&g_pb_lock);

    /* tw_del 在 g_pb_lock 外执行；snd/chain_wavs/cenc 全部由 pb_free_ctx 统一释放 */
    return pb_finish_stop(ctx, pb, 1);
}

/* ---------- pb_status ---------- */

int pb_status(void *call_key, int *side_out, int *loop_out)
{
    if (!call_key) return 0;
    int s = 0, l = 0;
    int found = 0;
    pthread_mutex_lock(&g_pb_lock);
    pb_ctx_t *p = g_pb_list;
    while (p && (p->call_key != call_key || !p->active)) p = p->next;
    if (p) {
        s = p->side;
        l = p->loop;
        found = 1;
    }
    pthread_mutex_unlock(&g_pb_lock);
    if (!found) return 0;
    if (side_out) *side_out = s;
    if (loop_out) *loop_out = l;
    return 1;
}

int pb_stop_if_playing(void *call_key)
{
    if (!call_key) return 0;
    return pb_stop(call_key) == NSBC_OK ? 1 : 0;
}

/* 只停止 stop_on_answer == flag 的播放上下文（锁外统一 tw_del + 延迟安全回收） */
int pb_stop_by_flag(void *call_key, int stop_on_answer)
{
    if (!call_key) return 0;
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx) return 0;

    pb_ctx_t *batch[PB_MAX_PARALLEL];
    int nb = 0;
    pthread_mutex_lock(&g_pb_lock);
    pb_ctx_t **pp = &g_pb_list;
    while (*pp && nb < PB_MAX_PARALLEL) {
        pb_ctx_t *pb = *pp;
        if (pb->active && pb->call_key == call_key &&
            pb->stop_on_answer == (stop_on_answer ? 1 : 0)) {
            *pp = pb->next;         /* 先从链表摘掉（pb_unlink_list_locked 幂等）*/
            pb->in_list = 0;
            pb_mark_stopping_locked(pb);
            batch[nb++] = pb;
        } else {
            pp = &pb->next;
        }
    }
    pthread_mutex_unlock(&g_pb_lock);

    for (int i = 0; i < nb; ++i)
        (void)pb_finish_stop(ctx, batch[i], 0);
    return nb;
}

/* 多文件 chain 串联：启动前一次性预打开全部文件并初始化所有字段后再挂 timer */
int pb_start_chain(void *call_key, const char **wav_list, int n,
                  int side, pb_ctx_t **out)
{
    if (out) *out = NULL;
    if (!call_key || !wav_list || n <= 0) return NSBC_INVAL;
    if (n > PB_CHAIN_MAX) {
        llog(LOG_WARN, "pb", "pb_start_chain: n=%d clamped to %d", n, PB_CHAIN_MAX);
        n = PB_CHAIN_MAX;
    }
    if (!pb_valid_side(side)) {
        llog(LOG_WARN, "pb", "pb_start_chain: invalid side=%d", side);
        return NSBC_INVAL;
    }
    return pb_start_files(call_key, wav_list, n, side, 0 /* chain 不 loop */,
                          pb_default_g711_pt(call_key), 0, out);
}

/* ---------- pb_active_count / pb_total_players ---------- */
uint64_t pb_active_count(void)
{
    uint64_t n = 0;
    pthread_mutex_lock(&g_pb_lock);
    for (pb_ctx_t *p = g_pb_list; p; p = p->next)
        if (p->active) ++n;
    pthread_mutex_unlock(&g_pb_lock);
    return n;
}

uint64_t pb_total_players(void) { return __atomic_load_n(&g_pb_total, __ATOMIC_RELAXED); }

/* ---------- OAM/ESL 命令注册 ---------- */
int pb_register_commands(void) { return NSBC_OK; } /* 占位 */

/* ---------- §8 ctx 槽位绑定 ---------- */
#include "app_ctx.h"
void pb_bind_ctx_slots(nsbc_ctx_t *ctx)
{
    if (!ctx) return;
    ctx->pb_stop_if_playing = pb_stop_if_playing;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
