/* 会议媒体引擎（P0 音频混音 / P2 视频 SFU）
 *
 * 线程模型：
 *   - relay 线程：rec_feed_hook 收到 RTP payload → 解码到 PCM16 → 推入
 *     每腿 SPSC 环（满则丢弃，计数）；视频整包推入房间视频环。
 *   - 引擎线程：20ms 周期，逐房间 mixer_process_master → 编码 → 
 *     bridge_send_raw 回送；视频环按 floor/说话人转发。
 *
 * 内存：
 *   - 所有 PCM 环、编码缓冲在 attach 时预分配；媒体路径零 malloc/free。
 *   - 房间对象首次使用时 calloc，永不释放（进程级静态生命周期）。
 *
 * 锁序（全局统一，反向即死锁）：
 *   g_lock（映射/房间表） → room->lock → room->vring.lock
 *   控制面（conf_room.c）**不得**持锁调用引擎；引擎可在 room->lock 内
 *   调用 conf_room_update_media（engine → control 单向）。
 */
#include "conf_engine.h"
#include "conference.h"
#include "mixer.h"
#include "media_bridge.h"
#include "media_codec.h"
#include "g711.h"
#include "sdp.h"
#include "b2bua.h"
#include "log.h"

#include <pthread.h>
#include <strings.h>
#include <time.h>

#define CE_ROOM_MAX       64
#define CE_LEG_PER_ROOM   MIX_MAX_MEMBERS
#define CE_RING_SAMPLES   1600      /* 200ms @8kHz PCM16（抗抖动） */
#define CE_FRAME_SAMPLES  160       /* 20ms */
#define CE_PMAP_CAP       16
#define CE_MAP_CAP        1024
#define CE_VSLOTS         48
#define CE_VPKT_MAX       1500
#define CE_VIDEO_TS_STEP  3000      /* 90kHz / 30fps */

typedef struct {
    uint16_t len;
    uint16_t pad;
    uint32_t src_id;
    uint8_t  data[CE_VPKT_MAX];
} ce_vpkt_t;

typedef struct {
    pthread_mutex_t lock;
    uint32_t head;
    uint32_t tail;
    uint64_t drops;
    ce_vpkt_t slot[CE_VSLOTS];
} ce_vring_t;

typedef struct {
    int       used;
    uint32_t  id;              /* 稳定 id（视频来源归属；slot 复用不影响） */
    void     *call_key;
    char      ext[CONF_EXT_MAX];
    int       role;
    volatile int dead;
    volatile int in_flight;

    int       muted;
    int       vmuted;
    int       deaf;

    /* 音频 codec：入向按 PT 解析，出向固定 tx_pt */
    leg_payload_t pmap[CE_PMAP_CAP];
    int           pmap_n;
    uint8_t       tx_pt;
    codec_id_t    tx_cid;
    codec_id_t    rx_cid;
    transcode_sess_t *rx_tc;
    transcode_sess_t *tx_tc;
    uint16_t      seq;
    uint32_t      ts;
    uint32_t      ssrc;
    uint32_t      ts_inc;
    int           tx_side;      /* 混音回送的 relay 侧：入站 0 / originate 1 */

    /* PCM SPSC 环 */
    int16_t       ring[CE_RING_SAMPLES];
    uint32_t      rh;          /* 写（relay 线程） */
    uint32_t      rt;          /* 读（引擎线程） */
    uint64_t      ring_drops;

    /* 视频 */
    int           has_video;
    uint8_t       vpt;
    codec_id_t    vcid;
    uint8_t       vpts[8];
    int           n_vpts;
    uint32_t      vssrc;
    uint16_t      vseq;
    uint32_t      vts_next;
    uint32_t      vsrc_id;
    int64_t       vts_off;
    uint64_t      vfwd;
    uint64_t      vin;

    int           star_pending;   /* DTMF '*' 已收到，等 *N 的 N */
    int           talking_now;    /* 引擎线程刷新，控制面查询 */
    int           floor_now;      /* 引擎线程刷新：是否持有视频 floor */
} conf_leg_t;

typedef struct {
    int             used;
    char            name[CONF_NAME_MAX];
    char            tenant[32];
    char            video_mode[8];
    int             video;
    int             mix_mode;
    conf_leg_t      legs[CE_LEG_PER_ROOM];
    mixer_t         mixer;
    int             n_legs;
    int             floor_slot;    /* -1=自动跟随说话人 */
    int             last_speaker;  /* 最近一次说话人（音频 talking 用） */
    uint32_t        cn_seed;       /* 舒适音 PRNG 状态（单人房下行底噪） */
    int             video_src_slot;/* 最近一个"有视频的说话人"（视频源） */
    uint64_t        next_leg_id;
    FILE           *rec;
    uint32_t        rec_bytes;
    ce_vring_t     *vring;
    /* 提示音（入会播报等）：控制面替换、tick 叠加；指针在 room lock 内换 */
    int16_t        *prompt;
    size_t          prompt_n;
    size_t          prompt_pos;
    pthread_mutex_t lock;
} ce_room_t;

typedef struct {
    int      used;
    void    *call_key;
    int      room;
    int      slot;
    uint32_t id;
} ce_map_t;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static ce_map_t        g_map[CE_MAP_CAP];
static ce_room_t      *g_rooms[CE_ROOM_MAX];
static int             g_nrooms;
static void           *g_mgr;
static void           *g_hook;
static pthread_t       g_thread;
static int             g_thread_started;
static volatile int    g_stop;

/* ------------------------------------------------------------------ */
/* 基础工具                                                            */
/* ------------------------------------------------------------------ */
static void ce_tok_copy(char *dst, size_t cap, sip_tok_t t)
{
    size_t n = t.p ? t.len : 0;
    if (!dst || cap == 0)
        return;
    if (n >= cap)
        n = cap - 1;
    if (n)
        memcpy(dst, t.p, n);
    dst[n] = '\0';
}

static ce_map_t *map_find_locked(const void *call_key)
{
    /* 全表扫描：表项最多 256，1024 槽线性扫描的常数远小于锁竞争成本；
     * 不依赖开放寻址链，删除时直接清 used 即可。 */
    for (int i = 0; i < CE_MAP_CAP; ++i) {
        if (g_map[i].used && g_map[i].call_key == call_key)
            return &g_map[i];
    }
    return NULL;
}

static int map_insert_locked(void *call_key, int room, int slot, uint32_t id)
{
    for (int i = 0; i < CE_MAP_CAP; ++i) {
        if (g_map[i].used && g_map[i].call_key == call_key)
            return NSBC_EXISTS;
    }
    for (int i = 0; i < CE_MAP_CAP; ++i) {
        if (!g_map[i].used) {
            g_map[i].used = 1;
            g_map[i].call_key = call_key;
            g_map[i].room = room;
            g_map[i].slot = slot;
            g_map[i].id = id;
            return NSBC_OK;
        }
    }
    return NSBC_NOSPC;
}

static int room_index_locked(const ce_room_t *r)
{
    for (int i = 0; i < g_nrooms; ++i)
        if (g_rooms[i] == r)
            return i;
    return -1;
}

/* 房间查找/创建（g_lock 内） */
static ce_room_t *room_get_locked(const char *tenant, const char *room,
                                  int create)
{
    for (int i = 0; i < g_nrooms; ++i) {
        ce_room_t *r = g_rooms[i];
        if (!r || !r->used)
            continue;
        if (strcmp(r->name, room) != 0)
            continue;
        if (!tenant || !tenant[0] || !r->tenant[0] ||
            strcasecmp(r->tenant, tenant) == 0)
            return r;
    }
    if (!create || g_nrooms >= CE_ROOM_MAX)
        return NULL;
    ce_room_t *r = (ce_room_t *)calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    snprintf(r->name, sizeof(r->name), "%s", room);
    snprintf(r->tenant, sizeof(r->tenant), "%s", tenant ? tenant : "");
    snprintf(r->video_mode, sizeof(r->video_mode), "sfu");
    r->floor_slot = -1;
    r->last_speaker = -1;
    r->video_src_slot = -1;
    mixer_init(&r->mixer, CE_LEG_PER_ROOM);
    pthread_mutex_init(&r->lock, NULL);
    r->used = 1;
    g_rooms[g_nrooms++] = r;
    return r;
}

/* ------------------------------------------------------------------ */
/* SDP：PT → codec 映射                                                */
/* ------------------------------------------------------------------ */
static void build_pmap(conf_leg_t *l, const char *sdp, size_t len)
{
    sdp_t s;
    int n = 0;

    l->pmap_n = 0;
    if (!sdp || !len)
        goto fallback;
    memset(&s, 0, sizeof(s));
    if (sdp_parse(&s, sdp, len) != NSBC_OK)
        goto fallback;

    for (int i = 0; i < s.nmedia; ++i) {
        sdp_media_t *m = &s.media[i];
        if (m->type != SDP_M_AUDIO || m->port == 0)
            continue;
        if (!m->codecs_built)
            sdp_media_build_codecs(&s, m);
        for (int j = 0; j < m->ncodecs && n < CE_PMAP_CAP; ++j) {
            const sdp_codec_t *c = &m->codecs[j];
            char chbuf[8] = {0}, fbuf[160] = {0};
            int rate = 0, ch = 0;
            if (c->rate.p && c->rate.len) {
                for (size_t k = 0; k < c->rate.len && k < 7 &&
                                   c->rate.p[k] >= '0' && c->rate.p[k] <= '9';
                     ++k)
                    rate = rate * 10 + (c->rate.p[k] - '0');
            }
            if (c->channels.p && c->channels.len) {
                ce_tok_copy(chbuf, sizeof(chbuf), c->channels);
                ch = atoi(chbuf);
            }
            ce_tok_copy(fbuf, sizeof(fbuf), c->fmtp);
            n = codec_payload_map_add(l->pmap, CE_PMAP_CAP, n, c->pt,
                                      c->enc.p, c->enc.len, rate, ch,
                                      fbuf[0] ? fbuf : NULL);
        }
        break; /* 只看第一个 audio m-line */
    }

    for (int i = 0; i < s.nmedia; ++i) {
        sdp_media_t *m = &s.media[i];
        if (m->type != SDP_M_VIDEO || m->port == 0)
            continue;
        if (!m->codecs_built)
            sdp_media_build_codecs(&s, m);
        for (int j = 0; j < m->ncodecs; ++j) {
            const sdp_codec_t *c = &m->codecs[j];
            const codec_ops_t *ops;
            if (c->pt < 0 || c->pt > 127 || c->telephone_event)
                continue;
            ops = codec_find_by_name_kind(c->enc.p, c->enc.len,
                                          CODEC_KIND_VIDEO);
            if (!ops)
                continue;
            if (l->n_vpts < (int)NSBC_ARRAY_SIZE(l->vpts))
                l->vpts[l->n_vpts++] = (uint8_t)c->pt;
            if (!l->vcid) {
                l->vcid = ops->id;
                l->vpt = (uint8_t)c->pt;
            }
        }
        break;
    }

fallback:
    /* 只有 SDP 完全不可解析/没有可用 audio codec 时才兜底静态 G.711；
     * 若客户端只 offer 了 Opus/G.722，绝不能凭空塞 PCMA（对端不认该 PT）。 */
    if (l->pmap_n == 0) {
        l->pmap_n = codec_payload_map_add(l->pmap, CE_PMAP_CAP, l->pmap_n,
                                          8, "PCMA", 4, 8000, 1, NULL);
        l->pmap_n = codec_payload_map_add(l->pmap, CE_PMAP_CAP, l->pmap_n,
                                          0, "PCMU", 4, 8000, 1, NULL);
    }
    l->has_video = (l->n_vpts > 0);

    /* 出向 PT：优先 PCMA，其次 PCMU，最后第一个非事件 codec */
    l->tx_pt = 8;
    l->tx_cid = CODEC_PCMA;
    {
        const leg_payload_t *p = codec_payload_map_find(l->pmap, l->pmap_n, 8);
        if (p && p->cid) {
            l->tx_pt = p->pt;
            l->tx_cid = p->cid;
        } else if ((p = codec_payload_map_find(l->pmap, l->pmap_n, 0)) != NULL
                   && p->cid) {
            l->tx_pt = p->pt;
            l->tx_cid = p->cid;
        } else {
            for (int i = 0; i < l->pmap_n; ++i) {
                if (l->pmap[i].is_event || !l->pmap[i].cid)
                    continue;
                l->tx_pt = l->pmap[i].pt;
                l->tx_cid = l->pmap[i].cid;
                break;
            }
        }
    }
    l->ts_inc = 160;
    {
        const codec_ops_t *ops = codec_registry_find(l->tx_cid);
        if (ops) {
            int rate = codec_rtp_clock_rate(ops);
            if (rate > 0)
                l->ts_inc = (uint32_t)(rate / 50); /* 20ms */
        }
    }
    if (l->tx_cid != CODEC_PCMA && l->tx_cid != CODEC_PCMU) {
        if (transcode_open(CODEC_PCMA, l->tx_cid, &l->tx_tc) != NSBC_OK) {
            l->tx_tc = NULL;
            llog(LOG_WARN, "conf",
                 "attach: 无 %u→PCMA 编码器，该腿将收不到混音（检查 codec 模块）",
                 (unsigned)l->tx_cid);
        }
    }
}

static codec_id_t audio_cid_for_pt(conf_leg_t *l, int pt)
{
    const leg_payload_t *p = codec_payload_map_find(l->pmap, l->pmap_n, pt);
    if (p && !p->is_event && p->cid)
        return p->cid;
    if (pt == 8)
        return CODEC_PCMA;
    if (pt == 0)
        return CODEC_PCMU;
    return CODEC_NONE;
}

/* ------------------------------------------------------------------ */
/* PCM 环（SPSC）                                                      */
/* ------------------------------------------------------------------ */
static void ring_push(conf_leg_t *l, const int16_t *pcm, size_t n)
{
    uint32_t head = __atomic_load_n(&l->rh, __ATOMIC_RELAXED);
    uint32_t tail = __atomic_load_n(&l->rt, __ATOMIC_ACQUIRE);
    uint32_t space = CE_RING_SAMPLES - (head - tail);
    if (n > space) {
        /* 文档 §5.1：环满时丢弃最旧帧（写者推进读指针），保证延迟有上界。
         * 读者用 relaxed 读 rt，最坏情况下多丢一帧，不影响正确性。 */
        uint32_t drop_old = (uint32_t)n - space;
        __atomic_store_n(&l->rt, tail + drop_old, __ATOMIC_RELEASE);
        l->ring_drops += drop_old;
        tail += drop_old;
        space = CE_RING_SAMPLES - (head - tail);
        if (n > space)
            n = space;
    }
    for (size_t i = 0; i < n; ++i) {
        l->ring[(head + (uint32_t)i) % CE_RING_SAMPLES] = pcm[i];
    }
    __atomic_store_n(&l->rh, head + (uint32_t)n, __ATOMIC_RELEASE);
}

static int ring_pop(conf_leg_t *l, int16_t *out, size_t n)
{
    uint32_t head = __atomic_load_n(&l->rh, __ATOMIC_ACQUIRE);
    uint32_t tail = __atomic_load_n(&l->rt, __ATOMIC_RELAXED);
    if (head - tail < n)
        return 0;
    for (size_t i = 0; i < n; ++i) {
        out[i] = l->ring[(tail + (uint32_t)i) % CE_RING_SAMPLES];
    }
    __atomic_store_n(&l->rt, tail + (uint32_t)n, __ATOMIC_RELEASE);
    return 1;
}

/* ------------------------------------------------------------------ */
/* 音频入向（relay 线程）                                              */
/* ------------------------------------------------------------------ */
static void leg_feed_audio(conf_leg_t *l, const uint8_t *payload, size_t len,
                           int pt)
{
    int16_t pcm[1024];
    size_t n = 0;
    codec_id_t cid;

    if (!l || !payload || len < 8 || l->muted)
        return;
    if (len > 1024)
        len = 1024;

    cid = audio_cid_for_pt(l, pt);
    if (cid == CODEC_NONE)
        return;

    if (cid == CODEC_PCMA) {
        n = g711_alaw_decode(payload, len, pcm);
    } else if (cid == CODEC_PCMU) {
        n = g711_ulaw_decode(payload, len, pcm);
    } else {
        uint8_t law[1024];
        size_t law_len = 0;
        if (!l->rx_tc || l->rx_cid != cid) {
            if (l->rx_tc) {
                transcode_close(l->rx_tc);
                l->rx_tc = NULL;
            }
            if (transcode_open(cid, CODEC_PCMA, &l->rx_tc) != NSBC_OK) {
                l->rx_tc = NULL;
                l->rx_cid = CODEC_NONE;
                return;
            }
            l->rx_cid = cid;
        }
        if (transcode_process(l->rx_tc, payload, len, law, sizeof(law),
                              &law_len) == NSBC_OK &&
            law_len > 0)
            n = g711_alaw_decode(law, law_len, pcm);
    }
    if (n > 0)
        ring_push(l, pcm, n);
}

/* rec_feed hook：所有腿、所有 payload；只处理会议腿的音频 */
static void ce_rec_feed(void *ud, void *call_key, const void *payload,
                        size_t len, int leg, int pt)
{
    ce_map_t *e;
    ce_room_t *r;
    conf_leg_t *l;
    (void)ud;
    (void)leg;
    if (!call_key || !payload || !len)
        return;

    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (!e) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    r = g_rooms[e->room];
    l = &r->legs[e->slot];
    __atomic_add_fetch(&l->in_flight, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_unlock(&g_lock);

    if (!__atomic_load_n(&l->dead, __ATOMIC_ACQUIRE))
        leg_feed_audio(l, (const uint8_t *)payload, len, pt);

    __atomic_sub_fetch(&l->in_flight, 1, __ATOMIC_ACQ_REL);
}

/* ------------------------------------------------------------------ */
/* 编码回送                                                            */
/* ------------------------------------------------------------------ */
static int leg_encode(conf_leg_t *l, const int16_t *pcm, uint8_t *out,
                      size_t cap, size_t *out_len)
{
    if (l->tx_cid == CODEC_PCMU) {
        *out_len = g711_ulaw_encode(pcm, CE_FRAME_SAMPLES, out);
        return NSBC_OK;
    }
    if (l->tx_cid == CODEC_PCMA || l->tx_cid == CODEC_NONE) {
        *out_len = g711_alaw_encode(pcm, CE_FRAME_SAMPLES, out);
        return NSBC_OK;
    }
    {
        uint8_t law[CE_FRAME_SAMPLES];
        g711_alaw_encode(pcm, CE_FRAME_SAMPLES, law);
        if (!l->tx_tc)
            return NSBC_NOTSUP;
        return transcode_process(l->tx_tc, law, sizeof(law), out, cap,
                                 out_len);
    }
}

/* ------------------------------------------------------------------ */
/* 视频环 + 转发                                                       */
/* ------------------------------------------------------------------ */
static void vring_push(ce_room_t *r, const conf_leg_t *src, const uint8_t *pkt,
                       size_t len)
{
    ce_vring_t *v = __atomic_load_n(&r->vring, __ATOMIC_ACQUIRE);
    if (!v || !pkt || len == 0 || len > CE_VPKT_MAX)
        return;
    pthread_mutex_lock(&v->lock);
    if (v->head - v->tail >= CE_VSLOTS) {
        ++v->drops;
        pthread_mutex_unlock(&v->lock);
        return;
    }
    ce_vpkt_t *s = &v->slot[v->head % CE_VSLOTS];
    s->len = (uint16_t)len;
    s->src_id = src->id;
    memcpy(s->data, pkt, len);
    ++v->head;
    pthread_mutex_unlock(&v->lock);
}

void conf_engine_video_in(void *call_key, int side, const uint8_t *rtp,
                          size_t len)
{
    ce_map_t *e;
    ce_room_t *r;
    conf_leg_t *l;
    int matched = 0;
    (void)side;
    if (!call_key || !rtp || len < 13)
        return;

    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (!e) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    r = g_rooms[e->room];
    l = &r->legs[e->slot];
    __atomic_add_fetch(&l->in_flight, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_unlock(&g_lock);

    if (!__atomic_load_n(&l->dead, __ATOMIC_ACQUIRE) && l->has_video) {
        int pt = rtp[1] & 0x7F;
        for (int i = 0; i < l->n_vpts; ++i) {
            if (l->vpts[i] == pt) {
                matched = 1;
                break;
            }
        }
        if (matched && !l->vmuted) {
            vring_push(r, l, rtp, len);
            /* 诊断：会议每腿收到的视频包计数（每 300 包一条），用于区分
             * "终端没发视频" 与 "发了但没转发/PT 不匹配"。 */
            if (++l->vin % 300 == 1)
                llog(LOG_INFO, "conf",
                     "video in leg=%s pt=%u n=%llu", l->ext, (unsigned)pt,
                     (unsigned long long)l->vin);
        }
    }
    __atomic_sub_fetch(&l->in_flight, 1, __ATOMIC_ACQ_REL);
}

static uint32_t rd32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void video_forward(ce_room_t *r, conf_leg_t *src, const uint8_t *pkt,
                          size_t len)
{
    uint32_t ts_in = rd32(pkt + 4);
    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
        conf_leg_t *t = &r->legs[i];
        uint8_t buf[CE_VPKT_MAX + 16];
        uint16_t seq;
        uint32_t ts;
        if (!t->used || t == src || !t->has_video || t->vmuted)
            continue;
        if (t->vcid != src->vcid)
            continue;
        if (len > sizeof(buf))
            continue;
        memcpy(buf, pkt, len);
        if (t->vsrc_id != src->id) {
            t->vsrc_id = src->id;
            t->vts_off = (int64_t)t->vts_next - (int64_t)ts_in;
            /* 换源：向源腿要关键帧，接收端才能立刻出图 */
            if (g_mgr)
                (void)media_bridge_request_keyframe(g_mgr, src->call_key,
                                                    src->tx_side);
        }
        seq = t->vseq++;
        ts = (uint32_t)((int64_t)ts_in + t->vts_off);
        t->vts_next = ts + CE_VIDEO_TS_STEP;
        /*  每腿视频 PT 可能不同（如 A=96 / B=99 但同为 H264）：转发时必须
         *  改写成目标腿自己协商的 PT，否则对端按 PT 查表失败直接丢包，
         *  表现为"媒体在流但对方永远是黑屏"。 */
        if (t->vpt > 0)
            buf[1] = (uint8_t)((buf[1] & 0x80) | (t->vpt & 0x7F));
        buf[2] = (uint8_t)(seq >> 8);
        buf[3] = (uint8_t)seq;
        buf[4] = (uint8_t)(ts >> 24);
        buf[5] = (uint8_t)(ts >> 16);
        buf[6] = (uint8_t)(ts >> 8);
        buf[7] = (uint8_t)ts;
        buf[8] = (uint8_t)(t->vssrc >> 24);
        buf[9] = (uint8_t)(t->vssrc >> 16);
        buf[10] = (uint8_t)(t->vssrc >> 8);
        buf[11] = (uint8_t)t->vssrc;
        if (g_mgr &&
            bridge_send_video(g_mgr, t->call_key, t->tx_side, buf, len) > 0) {
            ++t->vfwd;
            if (t->vfwd % 300 == 1)
                llog(LOG_INFO, "conf",
                     "video fwd %s→%s pt=%u n=%llu", src->ext, t->ext,
                     (unsigned)t->vpt, (unsigned long long)t->vfwd);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 录音                                                                */
/* ------------------------------------------------------------------ */
static void wav_header(uint8_t h[44], uint32_t data_bytes)
{
    uint32_t rate = 8000, byte_rate = 8000 * 2, riff, sz;
    memcpy(h, "RIFF", 4);
    riff = 36 + data_bytes;
    h[4] = (uint8_t)riff; h[5] = (uint8_t)(riff >> 8);
    h[6] = (uint8_t)(riff >> 16); h[7] = (uint8_t)(riff >> 24);
    memcpy(h + 8, "WAVEfmt ", 8);
    sz = 16;
    h[16] = (uint8_t)sz; h[17] = (uint8_t)(sz >> 8);
    h[18] = (uint8_t)(sz >> 16); h[19] = (uint8_t)(sz >> 24);
    h[20] = 1; h[21] = 0;              /* PCM */
    h[22] = 1; h[23] = 0;              /* mono */
    h[24] = (uint8_t)rate; h[25] = (uint8_t)(rate >> 8);
    h[26] = (uint8_t)(rate >> 16); h[27] = (uint8_t)(rate >> 24);
    h[28] = (uint8_t)byte_rate; h[29] = (uint8_t)(byte_rate >> 8);
    h[30] = (uint8_t)(byte_rate >> 16); h[31] = (uint8_t)(byte_rate >> 24);
    h[32] = 2; h[33] = 0;              /* block align */
    h[34] = 16; h[35] = 0;             /* bits */
    memcpy(h + 36, "data", 4);
    h[40] = (uint8_t)data_bytes; h[41] = (uint8_t)(data_bytes >> 8);
    h[42] = (uint8_t)(data_bytes >> 16); h[43] = (uint8_t)(data_bytes >> 24);
}

static int room_rec_start(ce_room_t *r, const char *path)
{
    char auto_path[256];
    uint8_t hdr[44];
    FILE *f;

    auto_path[0] = '\0';
    if (r->rec)
        return NSBC_OK;
    if (!path || !path[0]) {
        snprintf(auto_path, sizeof(auto_path),
                 "/var/lib/nsbc/recordings/conf_%s_%s_%llu.wav",
                 r->tenant[0] ? r->tenant : "default", r->name,
                 (unsigned long long)(nsbc_now_ms() / 1000));
        path = auto_path;
    }
    f = fopen(path, "wb");
    if (!f) {
        /* 目录不存在时退回 /tmp，避免因部署目录缺失导致录音静默失败 */
        if (!auto_path[0] || path == auto_path) {
            snprintf(auto_path, sizeof(auto_path), "/tmp/conf_%s_%s_%llu.wav",
                     r->tenant[0] ? r->tenant : "default", r->name,
                     (unsigned long long)(nsbc_now_ms() / 1000));
            f = fopen(auto_path, "wb");
        }
        if (!f) {
            llog(LOG_WARN, "conf", "record start failed: %s", path);
            return NSBC_ERR;
        }
        path = auto_path;
    }
    memset(hdr, 0, sizeof(hdr));
    wav_header(hdr, 0);
    if (fwrite(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fclose(f);
        return NSBC_ERR;
    }
    r->rec = f;
    r->rec_bytes = 0;
    llog(LOG_INFO, "conf", "record start room=%s path=%s", r->name, path);
    return NSBC_OK;
}

static void room_rec_stop(ce_room_t *r)
{
    if (!r->rec)
        return;
    {
        uint8_t hdr[44];
        wav_header(hdr, r->rec_bytes);
        if (fseek(r->rec, 0, SEEK_SET) == 0)
            (void)fwrite(hdr, 1, sizeof(hdr), r->rec);
    }
    fclose(r->rec);
    r->rec = NULL;
    llog(LOG_INFO, "conf", "record stop room=%s bytes=%u", r->name,
         r->rec_bytes);
}

/* ------------------------------------------------------------------ */
/* 引擎线程                                                            */
/* 舒适音：房间里只剩一个成员时，下行如果全是数字静音，终端侧容易判成
 * "断流/没接通"，听感也像掉线。这里注入 ≈-62dBFS 的白噪底噪；
 * 多人时保持真静音，避免噪声掩盖发言人、也避免混音底噪叠加。 */
static void ce_comfort_noise(ce_room_t *r, int16_t *buf, size_t n)
{
    uint32_t s = r->cn_seed ? r->cn_seed : 0x9e3779b9u;
    for (size_t i = 0; i < n; ++i) {
        s = s * 1103515245u + 12345u;
        buf[i] = (int16_t)((int32_t)((s >> 18) & 0x3f) - 32);
    }
    r->cn_seed = s;
}

/* ------------------------------------------------------------------ */
static void room_tick(ce_room_t *r)
{
    const int16_t *in[CE_LEG_PER_ROOM];
    int16_t *out[CE_LEG_PER_ROOM];
    int16_t ibuf[CE_LEG_PER_ROOM][CE_FRAME_SAMPLES];
    int16_t obuf[CE_LEG_PER_ROOM][CE_FRAME_SAMPLES];
    int16_t master[CE_FRAME_SAMPLES];
    int speaker;
    int any = 0;

    pthread_mutex_lock(&r->lock);
    if (r->n_legs == 0) {
        pthread_mutex_unlock(&r->lock);
        return;
    }

    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
        conf_leg_t *l = &r->legs[i];
        out[i] = obuf[i];
        in[i] = NULL;
        if (!l->used) {
            r->mixer.members[i].present = 0;
            r->mixer.members[i].muted = 0;
            continue;
        }
        any = 1;
        r->mixer.members[i].present = 1;
        r->mixer.members[i].muted = l->muted; /* vmuted 只影响视频 */
        if (!l->muted && ring_pop(l, ibuf[i], CE_FRAME_SAMPLES))
            in[i] = ibuf[i];
    }
    if (!any) {
        pthread_mutex_unlock(&r->lock);
        return;
    }

    /* 混音模式：0/1=单讲者（默认：谁声音大，全场听到的就是谁），
     * 2=全员混音（历史值 0 也按单讲者处理，避免老库回到"全员叠音"）。 */
    mixer_set_mode(&r->mixer, (r->mix_mode == 2) ? MIX_MODE_ALL
                                                 : MIX_MODE_SINGLE_TALKER);
    speaker = mixer_process_master(&r->mixer, in, out, CE_FRAME_SAMPLES,
                                   r->rec ? master : NULL);
    if (speaker >= 0) {
        r->last_speaker = speaker;
        if (r->legs[speaker].used && r->legs[speaker].has_video)
            r->video_src_slot = speaker;
    }

    /* 单人房：补舒适音（提示音稍后照常叠加） */
    if (r->n_legs <= 1) {
        for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
            if (r->legs[i].used)
                ce_comfort_noise(r, out[i], CE_FRAME_SAMPLES);
        }
    }

    /* 提示音叠加：先混进录音主混音，再混进每条腿的输出（不打断发言人） */
    if (r->prompt && r->prompt_pos < r->prompt_n) {
        size_t avail = r->prompt_n - r->prompt_pos;
        size_t take = avail < (size_t)CE_FRAME_SAMPLES ? avail
                                                       : (size_t)CE_FRAME_SAMPLES;
        for (size_t k = 0; k < take; ++k) {
            if (r->rec) {
                int32_t v = (int32_t)master[k] +
                            (int32_t)r->prompt[r->prompt_pos + k];
                if (v > 32767) v = 32767;
                else if (v < -32768) v = -32768;
                master[k] = (int16_t)v;
            }
            for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
                int32_t v;
                if (!r->legs[i].used || r->legs[i].deaf)
                    continue;
                v = (int32_t)out[i][k] + (int32_t)r->prompt[r->prompt_pos + k];
                if (v > 32767) v = 32767;
                else if (v < -32768) v = -32768;
                out[i][k] = (int16_t)v;
            }
        }
        r->prompt_pos += take;   /* 播完保留指针，下次替换时在锁内 free */
    }

    if (r->rec && fwrite(master, sizeof(int16_t), CE_FRAME_SAMPLES, r->rec) ==
                      (size_t)CE_FRAME_SAMPLES) {
        r->rec_bytes += (uint32_t)(CE_FRAME_SAMPLES * sizeof(int16_t));
    }

    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
        conf_leg_t *l = &r->legs[i];
        uint8_t payload[1024];
        size_t plen = 0;
        if (!l->used || l->deaf)
            continue;
        if (leg_encode(l, out[i], payload, sizeof(payload), &plen) == NSBC_OK &&
            plen > 0 && g_mgr) {
            ssize_t rc = bridge_send_raw(g_mgr, l->call_key, l->tx_side, payload,
                                         plen, l->tx_pt, l->ssrc, &l->seq,
                                         &l->ts, l->ts_inc);
            (void)rc; /* 未 latch 时 -ENODEV，下一 tick 再试 */
        }
        /* 说话人状态同步给控制面（只在变化时写，避免每 20ms 抢锁） */
        {
            int talking = (r->last_speaker == i) ? 1 : 0;
            int want_floor = (r->floor_slot == i) ? 1 : 0;
            if (l->talking_now != talking) {
                l->talking_now = talking;
                (void)conf_room_update_media(conf_global(), l->call_key,
                                             talking, -1, want_floor);
            } else if (l->floor_now != want_floor) {
                (void)conf_room_update_media(conf_global(), l->call_key,
                                             -1, -1, want_floor);
            }
            l->floor_now = want_floor;
        }
    }

    /* 视频：drain + 转发（同一房间只转发一个源：显式 floor 或当前说话人） */
    if (r->video && r->vring) {
        ce_vpkt_t batch[8];
        for (;;) {
            int n = 0;
            pthread_mutex_lock(&r->vring->lock);
            while (n < (int)NSBC_ARRAY_SIZE(batch) &&
                   r->vring->tail != r->vring->head) {
                batch[n++] = r->vring->slot[r->vring->tail % CE_VSLOTS];
                ++r->vring->tail;
            }
            pthread_mutex_unlock(&r->vring->lock);
            if (n == 0)
                break;
            for (int k = 0; k < n; ++k) {
                conf_leg_t *src = NULL;
                for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
                    if (r->legs[i].used && r->legs[i].id == batch[k].src_id) {
                        src = &r->legs[i];
                        break;
                    }
                }
                if (!src || !src->used)
                    continue;
                if (r->floor_slot >= 0) {
                    if (src != &r->legs[r->floor_slot])
                        continue;
                } else if (r->video_src_slot >= 0 &&
                           src != &r->legs[r->video_src_slot]) {
                    /* 同一目标腿只能接一路视频（SSRC 冲突）：默认只转发
                     * 最近一个"有视频的说话人"，换源时向源腿要关键帧。 */
                    continue;
                }
                video_forward(r, src, batch[k].data, batch[k].len);
            }
        }
    }
    pthread_mutex_unlock(&r->lock);
}

static void *ce_ticker(void *arg)
{
    uint64_t next = nsbc_now_ms();
    (void)arg;
    while (!g_stop) {
        ce_room_t *snap[CE_ROOM_MAX];
        int n = 0;
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < g_nrooms; ++i) {
            if (g_rooms[i] && g_rooms[i]->used)
                snap[n++] = g_rooms[i];
        }
        pthread_mutex_unlock(&g_lock);
        for (int i = 0; i < n; ++i)
            room_tick(snap[i]);

        next += 20;
        {
            uint64_t now = nsbc_now_ms();
            if (next > now) {
                struct timespec ts;
                uint64_t d = next - now;
                ts.tv_sec = (time_t)(d / 1000);
                ts.tv_nsec = (long)((d % 1000) * 1000000);
                nanosleep(&ts, NULL);
            } else if (now - next > 1000) {
                next = now; /* 落后超过 1s：重新对齐，避免追帧风暴 */
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 对外接口                                                            */
/* ------------------------------------------------------------------ */
static void ensure_ticker(void)
{
    if (g_thread_started)
        return;
    g_thread_started = 1;
    if (pthread_create(&g_thread, NULL, ce_ticker, NULL) != 0) {
        g_thread_started = 0;
        llog(LOG_ERR, "conf", "ticker pthread_create failed");
    }
}

int conf_engine_attach(void *bridge_mgr, void *call_key, const char *tenant,
                       const char *room, const char *ext, const char *pin,
                       const char *sdp, size_t sdp_len, int tx_side,
                       char *err, size_t errsz)
{
    ce_room_t *r = NULL;
    conf_leg_t *l = NULL;
    int slot = -1;
    int role = 0;
    int enable_video = 0;
    uint32_t id;
    int rc;

    if (err && errsz)
        err[0] = '\0';
    if (!bridge_mgr || !call_key || !room || !room[0]) {
        if (err && errsz)
            snprintf(err, errsz, "invalid argument");
        return NSBC_INVAL;
    }
    g_mgr = bridge_mgr;

    /* 1) 控制面入会（角色/PIN/锁定/满员都在这里判定） */
    rc = conf_room_join(conf_global(), tenant, room, ext, pin, call_key, &role);
    if (rc != NSBC_OK) {
        if (err && errsz)
            snprintf(err, errsz, "join denied rc=%d", rc);
        return rc;
    }

    /* 2) 引擎房间 + 腿槽 */
    pthread_mutex_lock(&g_lock);
    if (map_find_locked(call_key)) {
        pthread_mutex_unlock(&g_lock);
        conf_room_leave(conf_global(), call_key);
        return NSBC_EXISTS;
    }
    r = room_get_locked(tenant, room, 1);
    if (!r) {
        pthread_mutex_unlock(&g_lock);
        conf_room_leave(conf_global(), call_key);
        if (err && errsz)
            snprintf(err, errsz, "room capacity exhausted");
        return NSBC_NOSPC;
    }
    pthread_mutex_lock(&r->lock);
    if (r->n_legs >= CE_LEG_PER_ROOM) {
        pthread_mutex_unlock(&r->lock);
        pthread_mutex_unlock(&g_lock);
        conf_room_leave(conf_global(), call_key);
        if (err && errsz)
            snprintf(err, errsz, "room full");
        return NSBC_NOSPC;
    }
    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
        if (!r->legs[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&r->lock);
        pthread_mutex_unlock(&g_lock);
        conf_room_leave(conf_global(), call_key);
        return NSBC_NOSPC;
    }

    l = &r->legs[slot];
    memset(l, 0, sizeof(*l));
    l->used = 1;
    l->id = ++r->next_leg_id;
    l->call_key = call_key;
    l->role = role;
    snprintf(l->ext, sizeof(l->ext), "%s", ext ? ext : "");
    l->seq = (uint16_t)(nsbc_now_ms() & 0x7FFF);
    l->ts = (uint32_t)(nsbc_now_ms() * 8);
    l->ssrc = (uint32_t)(0x434F4E46u ^ (uint32_t)(uintptr_t)call_key);
    l->vssrc = l->ssrc ^ 0x56564F31u;
    l->vseq = (uint16_t)(nsbc_now_ms() & 0x7FFF);
    l->vts_next = 0;
    l->vsrc_id = 0;
    l->tx_side = tx_side ? 1 : 0;
    id = l->id;
    ++r->n_legs;

    build_pmap(l, sdp, sdp_len);
    {
        /* 房间参数以控制面为准（Web reload 可能刚改过），每次 attach 刷新 */
        const conf_room_t *cfg = conf_room_get_by_name(conf_global(), room);
        if (cfg) {
            r->video = cfg->video;
            r->mix_mode = cfg->mix_mode;
            snprintf(r->video_mode, sizeof(r->video_mode), "%s",
                     cfg->video_mode[0] ? cfg->video_mode : "sfu");
        }
    }
    if (r->video && l->has_video) {
        if (r->video_src_slot < 0)
            r->video_src_slot = slot;
        if (!r->vring) {
            r->vring = (ce_vring_t *)calloc(1, sizeof(*r->vring));
            if (r->vring)
                pthread_mutex_init(&r->vring->lock, NULL);
        }
        if (r->vring)
            enable_video = 1;
    }

    if (map_insert_locked(call_key, room_index_locked(r), slot, id) != NSBC_OK) {
        memset(l, 0, sizeof(*l));
        if (r->n_legs > 0)
            --r->n_legs;
        pthread_mutex_unlock(&r->lock);
        pthread_mutex_unlock(&g_lock);
        conf_room_leave(conf_global(), call_key);
        if (err && errsz)
            snprintf(err, errsz, "leg table full");
        return NSBC_NOSPC;
    }
    pthread_mutex_unlock(&r->lock);
    pthread_mutex_unlock(&g_lock);

    /* 3) rec_feed hook（每个 bridge_mgr 一次）+ 引擎线程 */
    if (enable_video)
        (void)bridge_enable_conf_video((bridge_mgr_t *)bridge_mgr, call_key, 1);
    if (!g_hook)
        g_hook = bridge_add_rec_feed_hook((bridge_mgr_t *)bridge_mgr, ce_rec_feed,
                                          NULL);
    ensure_ticker();

    (void)conf_room_update_media(conf_global(), call_key, 0, l->has_video, -1);
    /* 入会提示音：房间没配 welcome_sound 时播内置双音（配了的话
     * conf_room_join 已播 WAV，避免重复）；此时腿已挂上，新成员也听得到。 */
    {
        const conf_room_t *rc = conf_room_get_by_name(conf_global(), room);
        if (!rc || !rc->welcome_sound[0])
            (void)conf_engine_play_join_tone(tenant, room);
    }
    llog(LOG_INFO, "conf",
         "attach room=%s ext=%s role=%s codec_in=pt%d out=pt%u video=%d%s",
         room, ext ? ext : "-", role == CONF_ROLE_MODERATOR ? "moderator" : "guest",
         8, (unsigned)l->tx_pt, l->has_video, l->tx_tc ? " (transcode)" : "");
    return NSBC_OK;
}

void conf_engine_detach(void *call_key)
{
    ce_map_t *e;
    ce_room_t *r;
    conf_leg_t *l;
    int ri, slot;

    if (!call_key)
        return;
    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (!e) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    ri = e->room;
    slot = e->slot;
    r = (ri >= 0 && ri < g_nrooms) ? g_rooms[ri] : NULL;
    e->used = 0;
    if (!r) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    pthread_mutex_lock(&r->lock);
    l = &r->legs[slot];
    __atomic_store_n(&l->dead, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&r->lock);
    pthread_mutex_unlock(&g_lock);

    /* 等在途 feed/video 回调退出（relay 线程最多几十微秒） */
    for (int spin = 0; spin < 20000; ++spin) {
        if (__atomic_load_n(&l->in_flight, __ATOMIC_ACQUIRE) == 0)
            break;
        struct timespec ts = {0, 100000}; /* 0.1ms */
        nanosleep(&ts, NULL);
    }
    if (__atomic_load_n(&l->in_flight, __ATOMIC_ACQUIRE) != 0)
        llog(LOG_WARN, "conf", "detach: call=%p in_flight 未归零", call_key);

    pthread_mutex_lock(&r->lock);
    if (l->rx_tc) {
        transcode_close(l->rx_tc);
        l->rx_tc = NULL;
    }
    if (l->tx_tc) {
        transcode_close(l->tx_tc);
        l->tx_tc = NULL;
    }
    memset(l, 0, sizeof(*l));
    if (r->n_legs > 0)
        --r->n_legs;
    if (r->floor_slot == slot)
        r->floor_slot = -1;
    if (r->video_src_slot == slot)
        r->video_src_slot = -1;
    if (r->last_speaker == slot)
        r->last_speaker = -1;
    pthread_mutex_unlock(&r->lock);

    (void)conf_room_leave(conf_global(), call_key);
    llog(LOG_INFO, "conf", "detach room=%s call=%p members_left=%d",
         r->name, call_key, r->n_legs);
}

int conf_engine_is_conf(void *call_key)
{
    int found;
    if (!call_key)
        return 0;
    pthread_mutex_lock(&g_lock);
    found = map_find_locked(call_key) != NULL;
    pthread_mutex_unlock(&g_lock);
    return found;
}

int conf_engine_dtmf(void *call_key, char digit)
{
    ce_map_t *e;
    ce_room_t *r;
    conf_leg_t *l;
    char cmd[4] = {0, 0, 0, 0};
    int consumed = 0;

    if (!call_key || digit == '\0')
        return 0;
    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (!e) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    r = g_rooms[e->room];
    l = &r->legs[e->slot];
    if (digit == '*') {
        l->star_pending = 1;
        pthread_mutex_unlock(&g_lock);
        return 1;
    }
    if (l->star_pending) {
        l->star_pending = 0;
        if (digit >= '0' && digit <= '9') {
            cmd[0] = '*';
            cmd[1] = digit;
            consumed = 1;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (consumed)
        (void)conf_room_dtmf(conf_global(), call_key, cmd);
    return consumed;
}

void conf_engine_set_member_flags(void *call_key, int muted, int vmuted,
                                  int deaf)
{
    ce_map_t *e;
    conf_leg_t *l;
    if (!call_key)
        return;
    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (e) {
        l = &g_rooms[e->room]->legs[e->slot];
        __atomic_store_n(&l->muted, muted ? 1 : 0, __ATOMIC_RELEASE);
        __atomic_store_n(&l->vmuted, vmuted ? 1 : 0, __ATOMIC_RELEASE);
        __atomic_store_n(&l->deaf, deaf ? 1 : 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&g_lock);
}

int conf_engine_member_state(void *call_key, int *talking, int *video)
{
    ce_map_t *e;
    conf_leg_t *l;
    if (!call_key)
        return 0;
    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (!e) {
        pthread_mutex_unlock(&g_lock);
        return 0;
    }
    l = &g_rooms[e->room]->legs[e->slot];
    if (talking)
        *talking = l->talking_now;
    if (video)
        *video = l->has_video ? 1 : 0;
    pthread_mutex_unlock(&g_lock);
    return 1;
}

int conf_engine_set_floor(void *call_key)
{
    ce_map_t *e;
    ce_room_t *r;
    int slot = -1;
    int side = 0;
    if (!call_key) {
        /* 清除所有房间的显式 floor */
        pthread_mutex_lock(&g_lock);
        for (int i = 0; i < g_nrooms; ++i) {
            if (!g_rooms[i])
                continue;
            pthread_mutex_lock(&g_rooms[i]->lock);
            g_rooms[i]->floor_slot = -1;
            pthread_mutex_unlock(&g_rooms[i]->lock);
        }
        pthread_mutex_unlock(&g_lock);
        return NSBC_OK;
    }
    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (!e) {
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOENT;
    }
    r = g_rooms[e->room];
    slot = e->slot;
    pthread_mutex_lock(&r->lock);
    r->floor_slot = slot;
    side = r->legs[slot].tx_side;
    pthread_mutex_unlock(&r->lock);
    pthread_mutex_unlock(&g_lock);
    if (g_mgr)
        (void)media_bridge_request_keyframe(g_mgr, call_key, side);
    return NSBC_OK;
}

void conf_engine_set_mix_mode(const char *tenant, const char *room, int mode)
{
    (void)tenant;
    if (!room)
        return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nrooms; ++i) {
        ce_room_t *r = g_rooms[i];
        if (!r || strcmp(r->name, room) != 0)
            continue;
        pthread_mutex_lock(&r->lock);
        r->mix_mode = (mode == 2) ? 2 : 1;
        pthread_mutex_unlock(&r->lock);
    }
    pthread_mutex_unlock(&g_lock);
}

void conf_engine_set_video(const char *tenant, const char *room, int on,
                           const char *mode)
{
    ce_room_t *target = NULL;
    (void)tenant;
    if (!room)
        return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nrooms; ++i) {
        ce_room_t *r = g_rooms[i];
        if (r && strcmp(r->name, room) == 0) {
            target = r;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (!target)
        return;

    pthread_mutex_lock(&target->lock);
    target->video = on ? 1 : 0;
    snprintf(target->video_mode, sizeof(target->video_mode), "%s",
             (mode && mode[0]) ? mode : (on ? "sfu" : "none"));
    if (target->video) {
        if (!target->vring) {
            target->vring = (ce_vring_t *)calloc(1, sizeof(*target->vring));
            if (target->vring)
                pthread_mutex_init(&target->vring->lock, NULL);
        }
        /* 已在会且有视频的腿：补开 tap（新入会腿在 attach 里处理） */
        for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
            conf_leg_t *l = &target->legs[i];
            if (l->used && l->has_video && g_mgr)
                bridge_enable_conf_video((bridge_mgr_t *)g_mgr, l->call_key, 1);
            if (l->used && l->has_video && target->video_src_slot < 0)
                target->video_src_slot = i;
        }
    }
    pthread_mutex_unlock(&target->lock);
}

/* ------------------------------------------------------------------ */
/* 控制面扩展：提示音 / 换会议 / re-INVITE 刷新 PT                    */
/* ------------------------------------------------------------------ */

#define CE_TONE_FS       8000
#define CE_TONE_FREQ     880
#define CE_TONE_MS       120
#define CE_TONE_GAP_MS   60

/* 内置入会提示音：双短音（880Hz 120ms + 60ms 静音 + 880Hz 120ms）。
 * 8k/单声道/PCM16，和房间提示音缓冲同一格式，不需要外部 WAV 文件。 */
static size_t ce_build_join_tone(int16_t *out, size_t cap)
{
    size_t n1  = (size_t)CE_TONE_FS * CE_TONE_MS / 1000;
    size_t gap = (size_t)CE_TONE_FS * CE_TONE_GAP_MS / 1000;
    uint32_t step = (uint32_t)((uint64_t)CE_TONE_FREQ * 65536 / CE_TONE_FS);
    uint32_t ph = 0;
    size_t k = 0;

    for (int seg = 0; seg < 2; ++seg) {
        for (size_t i = 0; i < n1 && k < cap; ++i, ++k) {
            int amp = 5000;
            if (i < 40)                       /* 5ms 淡入，避免开播爆音 */
                amp = (int)((size_t)amp * i / 40);
            else if (n1 - i < 40)
                amp = (int)((size_t)amp * (n1 - i) / 40);
            ph += step;
            out[k] = (ph & 0x8000u) ? (int16_t)amp : (int16_t)-amp;
        }
        for (size_t i = 0; i < gap && k < cap; ++i, ++k)
            out[k] = 0;
    }
    return k;
}

int conf_engine_play_join_tone(const char *tenant, const char *room)
{
    int16_t tone[2 * CE_TONE_FS * CE_TONE_MS / 1000 +
                 2 * CE_TONE_FS * CE_TONE_GAP_MS / 1000];
    size_t n = ce_build_join_tone(tone, NSBC_ARRAY_SIZE(tone));

    if (n == 0)
        return NSBC_INVAL;
    return conf_engine_play_prompt(tenant, room, tone, n);
}

int conf_engine_play_prompt(const char *tenant, const char *room,
                            const int16_t *pcm, size_t samples)
{
    ce_room_t *target = NULL;
    int16_t *copy;
    (void)tenant;
    if (!room || !pcm || samples == 0)
        return NSBC_INVAL;
    /* 房间对象永不释放，可安全脱离 g_lock 后操作 */
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nrooms; ++i) {
        ce_room_t *r = g_rooms[i];
        if (r && r->used && strcmp(r->name, room) == 0) {
            target = r;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (!target)
        return NSBC_NOENT;
    copy = (int16_t *)malloc(samples * sizeof(int16_t));
    if (!copy)
        return NSBC_NOSPC;
    memcpy(copy, pcm, samples * sizeof(int16_t));
    pthread_mutex_lock(&target->lock);
    free(target->prompt);  /* tick 与替换持同一把锁，不会出现 UAF */
    target->prompt = copy;
    target->prompt_n = samples;
    target->prompt_pos = 0;
    pthread_mutex_unlock(&target->lock);
    return NSBC_OK;
}

int conf_engine_move_leg(void *call_key, const char *tenant,
                         const char *to_room)
{
    ce_map_t *e;
    ce_room_t *src = NULL, *dst = NULL;
    conf_leg_t *l;
    int slot = -1, old_slot;

    if (!call_key || !to_room || !to_room[0])
        return NSBC_INVAL;
    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (!e) {
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOENT;
    }
    src = (e->room >= 0 && e->room < g_nrooms) ? g_rooms[e->room] : NULL;
    if (!src) {
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOENT;
    }
    if (strcmp(src->name, to_room) == 0) {
        pthread_mutex_unlock(&g_lock);
        return NSBC_OK;
    }
    dst = room_get_locked(tenant, to_room, 1);
    if (!dst) {
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOSPC;
    }
    pthread_mutex_lock(&dst->lock);
    if (dst->n_legs >= CE_LEG_PER_ROOM) {
        pthread_mutex_unlock(&dst->lock);
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOSPC;
    }
    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
        if (!dst->legs[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&dst->lock);
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOSPC;
    }
    pthread_mutex_lock(&src->lock);
    old_slot = e->slot;
    l = &src->legs[old_slot];
    if (!l->used) {
        pthread_mutex_unlock(&src->lock);
        pthread_mutex_unlock(&dst->lock);
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOENT;
    }
    /* 整腿迁移：codec/SDP 映射、PCM 环、SSRC/seq、视频状态全部带走，
     * 只重置与房间相关的瞬时状态。 */
    dst->legs[slot] = *l;
    dst->legs[slot].floor_now = 0;
    dst->legs[slot].talking_now = 0;
    ++dst->n_legs;
    memset(l, 0, sizeof(*l));
    --src->n_legs;
    if (src->floor_slot == old_slot)
        src->floor_slot = -1;
    if (src->last_speaker == old_slot)
        src->last_speaker = -1;
    if (src->video_src_slot == old_slot)
        src->video_src_slot = -1;
    if (dst->video && dst->video_src_slot < 0 && dst->legs[slot].has_video)
        dst->video_src_slot = slot;
    e->room = room_index_locked(dst);
    e->slot = slot;
    e->id = dst->legs[slot].id;
    pthread_mutex_unlock(&src->lock);
    pthread_mutex_unlock(&dst->lock);
    pthread_mutex_unlock(&g_lock);

    if (g_mgr && dst->video)
        (void)bridge_enable_conf_video((bridge_mgr_t *)g_mgr, call_key, 1);
    llog(LOG_INFO, "conf", "move leg ext=%s -> room=%s slot=%d",
         dst->legs[slot].ext, dst->name, slot);
    return NSBC_OK;
}

int conf_engine_refresh_pt(void *call_key, const char *sdp, size_t len)
{
    ce_map_t *e;
    ce_room_t *r;
    conf_leg_t *l;

    if (!call_key || !sdp || len == 0)
        return NSBC_INVAL;
    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (!e) {
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOENT;
    }
    r = (e->room >= 0 && e->room < g_nrooms) ? g_rooms[e->room] : NULL;
    if (!r) {
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOENT;
    }
    pthread_mutex_lock(&r->lock);
    l = &r->legs[e->slot];
    if (!l->used) {
        pthread_mutex_unlock(&r->lock);
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOENT;
    }
    /* re-INVITE 改了 codec：先释放旧的转码会话，再按新 SDP 重建映射 */
    if (l->rx_tc) {
        transcode_close(l->rx_tc);
        l->rx_tc = NULL;
    }
    if (l->tx_tc) {
        transcode_close(l->tx_tc);
        l->tx_tc = NULL;
    }
    l->rx_cid = CODEC_NONE;
    l->n_vpts = 0;
    build_pmap(l, sdp, len);
    pthread_mutex_unlock(&r->lock);
    pthread_mutex_unlock(&g_lock);
    llog(LOG_INFO, "conf", "refresh pt call=%p tx_pt=%u video=%d%s",
         call_key, (unsigned)l->tx_pt, l->has_video,
         l->tx_tc ? " (transcode)" : "");
    return NSBC_OK;
}

int conf_engine_kick(void *call_key, int cause){
    if (!call_key)
        return NSBC_INVAL;
    return b2b_terminate((b2b_call_t *)call_key,
                         (cause >= 400 && cause <= 699) ? cause : 486);
}

int conf_engine_record(const char *tenant, const char *room, int on,
                       const char *path)
{
    int rc = NSBC_NOENT;
    ce_room_t *target = NULL;
    (void)tenant;
    if (!room)
        return NSBC_INVAL;
    /* 房间对象永不释放，可安全脱离 g_lock 后操作（避免 fopen 阻塞 feed） */
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < g_nrooms; ++i) {
        ce_room_t *r = g_rooms[i];
        if (r && strcmp(r->name, room) == 0) {
            target = r;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    if (!target)
        return NSBC_NOENT;

    pthread_mutex_lock(&target->lock);
    if (on)
        rc = room_rec_start(target, path);
    else {
        room_rec_stop(target);
        rc = NSBC_OK;
    }
    pthread_mutex_unlock(&target->lock);
    return rc;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
