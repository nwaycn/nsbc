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
#include "video_mixer.h"
#include "rtp_video.h"
#include "g711.h"
#include "sdp.h"
#include "b2bua.h"
#include "log.h"

#include <dlfcn.h>
#include <pthread.h>
#include <sched.h>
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
    uint64_t in_ms;      /* 入环时刻（诊断转发时延用） */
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
    uint32_t      vts_next;      /* 该腿视频出向时间线（只增不减） */
    uint32_t      vsrc_ts;       /* 当前源最近一次的输入 RTP 时间戳 */
    uint64_t      vts_wall;      /* 上一帧转发时的墙上时钟（ms，A/V 对齐用） */
    uint32_t      vsrc_id;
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
    /* 视频能力（控制面 cfg 的快照，MCU 初始化用） */
    char            video_codec[8];
    char            layout[16];
    struct ce_mcu  *mcu;            /* non-NULL = MCU 合屏线程已启动 */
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
static pthread_mutex_t g_init_lock = PTHREAD_MUTEX_INITIALIZER;
static __thread int    g_ce_sending;   /* ce_ticker 调 bridge_send_raw 期间置 1，防自回灌 */

/* 每腿 feed 分条叶锁：保护 rx_tc/rx_cid 与生产者串行（conf_leg 会被 memset/memcpy，
 * 故锁外置不随结构拷贝；调用方在持此锁期间绝不获取 g_lock/r->lock）。 */
#define CE_FEED_STRIPES 64
static pthread_mutex_t g_feed_locks[CE_FEED_STRIPES] = {
    [0 ... (CE_FEED_STRIPES - 1)] = PTHREAD_MUTEX_INITIALIZER
};

static inline pthread_mutex_t *leg_feed_lock_of(const conf_leg_t *l)
{
    return &g_feed_locks[((uintptr_t)l >> 4) & (CE_FEED_STRIPES - 1)];
}

/* 呼叫映射 Bloom 预筛：非会议腿 RTP 无锁直接返回，不再每包抢 g_lock */
#define CE_BLOOM_BITS 4096u
#define CE_BLOOM_WORDS (CE_BLOOM_BITS / 64u)
static uint64_t g_bloom[CE_BLOOM_WORDS];

static void ce_bloom_bits_of(const void *key, uint32_t *b0, uint32_t *b1)
{
    uint64_t h = (uint64_t)(uintptr_t)key;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    *b0 = (uint32_t)(h & (CE_BLOOM_BITS - 1u));
    *b1 = (uint32_t)((h >> 21) & (CE_BLOOM_BITS - 1u));
}

static int ce_bloom_may_have(const void *key)
{
    uint32_t b0, b1;
    ce_bloom_bits_of(key, &b0, &b1);
    uint64_t w0 = __atomic_load_n(&g_bloom[b0 >> 6], __ATOMIC_ACQUIRE);
    uint64_t w1 = __atomic_load_n(&g_bloom[b1 >> 6], __ATOMIC_ACQUIRE);
    return ((w0 & (1ULL << (b0 & 63))) != 0 && (w1 & (1ULL << (b1 & 63))) != 0);
}

/* 调用方持 g_lock（attach/detach 控制路径调用） */
static void ce_bloom_rebuild_locked(void)
{
    uint64_t nb[CE_BLOOM_WORDS];
    memset(nb, 0, sizeof(nb));
    for (int i = 0; i < CE_MAP_CAP; ++i) {
        if (!g_map[i].used || !g_map[i].call_key) continue;
        uint32_t b0, b1;
        ce_bloom_bits_of(g_map[i].call_key, &b0, &b1);
        nb[b0 >> 6] |= (1ULL << (b0 & 63));
        nb[b1 >> 6] |= (1ULL << (b1 & 63));
    }
    for (uint32_t w = 0; w < CE_BLOOM_WORDS; ++w)
        __atomic_store_n(&g_bloom[w], nb[w], __ATOMIC_RELEASE);
}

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
            ce_bloom_rebuild_locked();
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
    snprintf(r->video_codec, sizeof(r->video_codec), "h264");
    snprintf(r->layout, sizeof(r->layout), "grid-2x2");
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
static int ce_transcode_open_ref(codec_id_t src, codec_id_t dst,
                                transcode_sess_t **out);
static void ce_transcode_close_ref(transcode_sess_t *tc);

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
        if (ce_transcode_open_ref(CODEC_PCMA, l->tx_cid, &l->tx_tc) != NSBC_OK) {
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
        /* 环满丢新到溢出样本：rt 只由消费者单写，彻底消除 rt 跨线程双写与
         * 覆盖消费者未读完槽位的竞争；rt 单调推进延迟仍有界。 */
        uint32_t drop = (uint32_t)n - space;
        __atomic_add_fetch(&l->ring_drops, drop, __ATOMIC_RELAXED);
        n = space;
        if (n == 0)
            return;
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
/* codec_ops 代码所属 .so 的 dlopen 引用：防止会议存续期间模块被 mod.unload 卸载
 * dlclose 后，已缓存的 dops/eops/mix_ops 函数指针跳到已 unmap 的代码页。
 * 仅在打开/关闭会话或入会/退会时获取与释放，绝不在每帧路径调用。 */
static void *ce_dso_ref(const codec_ops_t *ops)
{
    Dl_info info;
    void *h = NULL;
    if (!ops || !ops->fini)
        return NULL;
    if (dladdr((const void *)(uintptr_t)ops->fini, &info) == 0 || !info.dli_fname)
        return NULL;
    h = dlopen(info.dli_fname, RTLD_NOW | RTLD_LOCAL);
    if (!h)
        h = dlopen(NULL, RTLD_NOW);
    return h;
}

static void *ce_fn_dso_ref(const void *fn)
{
    Dl_info info;
    if (!fn)
        return NULL;
    if (dladdr(fn, &info) == 0 || !info.dli_fname)
        return NULL;
    return dlopen(info.dli_fname, RTLD_NOW | RTLD_LOCAL);
}

/* transcode_sess 内部同样裸缓存 dops/eops（media_codec.c 私有结构）：
 * 在 conf_engine 侧为每次 transcode_open 记录两方向所属 .so 句柄，
 * close 时先 transcode_close（内部调 codec fini）再对称 dlclose。 */
#define CE_TC_REF_MAX (CE_MAP_CAP * 2)
typedef struct ce_tc_ref_ent {
    transcode_sess_t *tc;
    void *ds_d;
    void *ds_e;
} ce_tc_ref_ent_t;
static ce_tc_ref_ent_t g_tc_refs[CE_TC_REF_MAX];
static pthread_mutex_t g_tc_ref_lock = PTHREAD_MUTEX_INITIALIZER;

static int ce_transcode_open_ref(codec_id_t src, codec_id_t dst,
                                transcode_sess_t **out)
{
    const codec_ops_t *dops = codec_registry_find(src);
    const codec_ops_t *eops = codec_registry_find(dst);
    void *ds_d = (src != CODEC_NONE && dops) ? ce_dso_ref(dops) : NULL;
    void *ds_e = (dst != CODEC_NONE && eops) ? ce_dso_ref(eops) : NULL;
    transcode_sess_t *tc = NULL;
    int rc = transcode_open(src, dst, &tc);
    if (rc != NSBC_OK || !tc) {
        if (ds_d) dlclose(ds_d);
        if (ds_e) dlclose(ds_e);
        *out = NULL;
        return rc != NSBC_OK ? rc : NSBC_ERR;
    }

    int inserted = 0;
    pthread_mutex_lock(&g_tc_ref_lock);
    for (int i = 0; i < CE_TC_REF_MAX; ++i) {
        if (!g_tc_refs[i].tc) {
            g_tc_refs[i].tc = tc;
            g_tc_refs[i].ds_d = ds_d;
            g_tc_refs[i].ds_e = ds_e;
            inserted = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_tc_ref_lock);
    if (!inserted) {
        transcode_close(tc);
        if (ds_d) dlclose(ds_d);
        if (ds_e) dlclose(ds_e);
        *out = NULL;
        return NSBC_NOSPC;
    }
    *out = tc;
    return NSBC_OK;
}

static void ce_transcode_close_ref(transcode_sess_t *tc)
{
    if (!tc)
        return;
    void *ds_d = NULL, *ds_e = NULL;
    pthread_mutex_lock(&g_tc_ref_lock);
    for (int i = 0; i < CE_TC_REF_MAX; ++i) {
        if (g_tc_refs[i].tc == tc) {
            ds_d = g_tc_refs[i].ds_d;
            ds_e = g_tc_refs[i].ds_e;
            memset(&g_tc_refs[i], 0, sizeof(g_tc_refs[i]));
            break;
        }
    }
    pthread_mutex_unlock(&g_tc_ref_lock);
    transcode_close(tc);   /* 先让 codec fini 执行完（代码仍映射） */
    if (ds_d) dlclose(ds_d);
    if (ds_e) dlclose(ds_e);
}

static void leg_feed_audio(conf_leg_t *l, const uint8_t *payload, size_t len,
                           int pt)
{
    int16_t pcm[1024];
    size_t n = 0;
    codec_id_t cid;
    pthread_mutex_t *fl;

    if (!l || !payload || len < 8 || __atomic_load_n(&l->muted, __ATOMIC_ACQUIRE))
        return;
    if (len > 1024)
        len = 1024;

    fl = leg_feed_lock_of(l);
    pthread_mutex_lock(fl);
    if (!l->used || __atomic_load_n(&l->dead, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&l->muted, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(fl);
        return;
    }

    cid = audio_cid_for_pt(l, pt);
    if (cid == CODEC_NONE) {
        pthread_mutex_unlock(fl);
        return;
    }

    if (cid == CODEC_PCMA) {
        if (l->rx_tc) { ce_transcode_close_ref(l->rx_tc); l->rx_tc = NULL; }
        l->rx_cid = cid;
        n = g711_alaw_decode(payload, len, pcm);
    } else if (cid == CODEC_PCMU) {
        if (l->rx_tc) { ce_transcode_close_ref(l->rx_tc); l->rx_tc = NULL; }
        l->rx_cid = cid;
        n = g711_ulaw_decode(payload, len, pcm);
    } else {
        uint8_t law[1024];
        size_t law_len = 0;
        if (!l->rx_tc || l->rx_cid != cid) {
            if (l->rx_tc) {
                ce_transcode_close_ref(l->rx_tc);
                l->rx_tc = NULL;
            }
            if (ce_transcode_open_ref(cid, CODEC_PCMA, &l->rx_tc) != NSBC_OK) {
                l->rx_tc = NULL;
                l->rx_cid = CODEC_NONE;
                pthread_mutex_unlock(fl);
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
    pthread_mutex_unlock(fl);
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
    /* 自混音回灌根治：conf_engine 自己经 bridge_send_raw 发出的混音包，
     * bridge 同步回调 rec_hooks 到这里——线程本地标志为 1 立即丢弃，
     * 绝不把发出去的混音当作成员输入再喂回自己的 RX 环（消除正反馈振荡）。 */
    if (g_ce_sending)
        return;
    if (!call_key || !payload || !len)
        return;
    /* 非会议呼叫无锁 Bloom 预筛直接返回，不再每包抢全局 g_lock */
    if (!ce_bloom_may_have(call_key))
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
    s->in_ms = nsbc_now_ms();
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
                          size_t len, uint64_t in_ms)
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
        /* 出向时间戳必须只增不减：同一目标的视频 SSRC 固定，客户端按 RTP TS
         * 做播放排队。旧实现每次换源都用 `vts_next - ts_in` 重新对齐，源静默
         * 一段时间后切回会让 TS 大幅回退，客户端抖动缓冲反复等待，表现为
         * "越看越延时"。这里改为在目标腿自己的时间线上推进：
         *   同帧多包 → TS 不变；新帧 → 按源帧间隔前进，源暂停/跳变时按
         *   墙上时钟前进，保证出向 TS 单调且与音频 A/V 同步。 */
        if (t->vsrc_id != src->id) {
            t->vsrc_id = src->id;
            t->vsrc_ts = ts_in;   /* 新源首包从当前 vts_next 继续 */
            t->vts_wall = nsbc_now_ms();
            /* 换源：向源腿要关键帧，接收端才能立刻出图 */
            if (g_mgr)
                (void)media_bridge_request_keyframe(g_mgr, src->call_key,
                                                    src->tx_side);
        } else if (ts_in != t->vsrc_ts) {
            uint64_t now = nsbc_now_ms();
            uint32_t src_d = ts_in - t->vsrc_ts;   /* 天然处理 32bit 回绕 */
            uint32_t wall_d = (uint32_t)((now - t->vts_wall) * 90u);
            uint32_t d;
            /* 正常帧间隔（1ms~1s）用源时间差，保持与源端 A/V 同步；
             * 源暂停/时钟跳变则按墙上时钟推进，避免"静默 60s 只进一帧"
             * 让视频时间线永久落后于音频。 */
            if (src_d >= 90u && src_d <= 90000u)
                d = src_d;
            else
                d = (wall_d >= 90u && wall_d <= 90000u) ? wall_d
                                                        : CE_VIDEO_TS_STEP;
            t->vts_next += d;
            t->vsrc_ts = ts_in;
            t->vts_wall = now;
        }
        seq = t->vseq++;
        ts = t->vts_next;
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
            if (t->vfwd % 300 == 1) {
                uint64_t now = nsbc_now_ms();
                llog(LOG_INFO, "conf",
                     "video fwd %s→%s pt=%u n=%llu age=%llums", src->ext,
                     t->ext, (unsigned)t->vpt, (unsigned long long)t->vfwd,
                     (unsigned long long)(now > in_ms ? now - in_ms : 0));
            }
        }
    }
}

/* ------------------------------------------------------------------ */
/* 视频 MCU 合屏（房间类型 layout）                                     */
/*                                                                      */
/* 独立性：MCU 用独立线程消费 vring，不在 20ms 音频 tick 里做解码/合屏/ */
/* 编码，避免 8 路 720p 把音频周期拖爆（见 docs/conference.md §10）。   */
/* 锁：线程只在每轮开头持 room->lock 拍腿快照，解码/合屏/编码/发包全在 */
/* 锁外执行；vring 由 relay 线程按自身锁写入。                          */
/* ------------------------------------------------------------------ */
#define CE_MCU_W         640
#define CE_MCU_H         360
#define CE_MCU_FPS       30
#define CE_MCU_ENC_CAP   (512 * 1024)
#define CE_MCU_IDLE_MS   3000
#define CE_MCU_PLI_MS    1000

/* 布局能同时显示的格子数（与 video_mixer 的 vmi_apply_layout 一致）：
 * speaker 只画一路（大房间首选，CPU 与 SFU 相当），1+5 六格，grid 4/9 格。
 * 房间里有视频的成员超过该值时 MCU 注定有人不上屏 → 自动降级 SFU。 */
static int ce_layout_cells(const char *lay)
{
    if (!lay)
        return 4;
    if (strcmp(lay, "speaker") == 0)
        return 1;
    if (strcmp(lay, "1+5") == 0)
        return 6;
    if (strcmp(lay, "grid-3x3") == 0)
        return 9;
    return 4;   /* grid-2x2 及未知布局 */
}

typedef struct {
    int   used;
    int   has_video;
    int   vmuted;
    int   tx_side;
    uint8_t vpt;
    codec_id_t vcid;
    uint32_t id;
    uint32_t vssrc;   /* 该腿出向视频 SSRC（与 answer SDP 的 a=ssrc 一致） */
    void *call_key;
} ce_leg_snap_t;

typedef struct {
    int            used;
    uint32_t       leg_id;
    int            kind;        /* 1=H264 2=VP9 3=VP8 4=H265 0=不支持 */
    codec_id_t     vcid;
    const codec_ops_t *dops;
    void          *dso_dec;     /* 解码器所属 .so 的 dlopen 句柄，防卸载后代码 unmap */
    codec_sess_t  *dec;
    union {
        rtp_h264_depack_t h264;
        rtp_h265_depack_t h265;
        rtp_vp8_depack_t  vp8;
        rtp_vp9_depack_t  vp9;
    } dep;
    video_frame_t  frame;
    int            have;
    uint64_t       dec_tick;
    uint64_t       last_ms;
} ce_mcu_src_t;

typedef struct ce_mcu {
    volatile int   run;
    int            started;
    ce_room_t     *room;
    pthread_t      th;

    int            out_w;
    int            out_h;
    char           layout[16];
    video_mix_t   *mix;
    const video_mix_ops_t *mix_ops;

    codec_id_t     enc_cid;
    const codec_ops_t *eops;
    void          *dso_enc;     /* eops 所属 .so dlopen 句柄 */
    void          *dso_mix;     /* mix_ops 所属 .so dlopen 句柄 */
    codec_sess_t  *enc;
    uint8_t       *enc_buf;
    size_t         enc_cap;
    uint8_t       *yuv;
    video_frame_t  out;

    uint32_t       out_ts;
    uint64_t       last_enc_ms;
    uint64_t       tick;
    int            force_key;

    /* 每腿发送状态：slot 复用，leg_id 变化时重置 */
    uint32_t       t_id[CE_LEG_PER_ROOM];
    uint8_t        t_pt[CE_LEG_PER_ROOM];
    uint16_t       t_seq[CE_LEG_PER_ROOM];
    uint32_t       t_ts[CE_LEG_PER_ROOM];
    uint32_t       t_ssrc[CE_LEG_PER_ROOM];
    uint64_t       t_vfwd[CE_LEG_PER_ROOM];
    uint64_t       pli_ms[CE_LEG_PER_ROOM];

    ce_mcu_src_t   src[CE_LEG_PER_ROOM];
} ce_mcu_t;

static int ce_vcid_kind(codec_id_t cid)
{
    switch (cid) {
    case CODEC_H264: return 1;
    case CODEC_VP9:  return 2;
    case CODEC_VP8:  return 3;
    case CODEC_H265: return 4;
    default:         return 0;
    }
}

static codec_id_t ce_codec_from_name(const char *name)
{
    if (!name)
        return CODEC_H264;
    if (strcasecmp(name, "h265") == 0) return CODEC_H265;
    if (strcasecmp(name, "vp8") == 0)  return CODEC_VP8;
    if (strcasecmp(name, "vp9") == 0)  return CODEC_VP9;
    return CODEC_H264;
}

static void mcu_src_reset(ce_mcu_src_t *s)
{
    if (!s)
        return;
    if (s->dec) {
        if (s->have && s->dops && s->dops->vid_frame_free)
            s->dops->vid_frame_free(s->dec, &s->frame);
        if (s->dops && s->dops->fini)
            s->dops->fini(s->dec);
    }
    if (s->kind == 1) rtp_h264_depack_free(&s->dep.h264);
    else if (s->kind == 2) rtp_vp9_depack_free(&s->dep.vp9);
    else if (s->kind == 3) rtp_vp8_depack_free(&s->dep.vp8);
    else if (s->kind == 4) rtp_h265_depack_free(&s->dep.h265);
    {
        void *dso = s->dso_dec;
        memset(s, 0, sizeof(*s));
        /* 所有解码器 fini/frame_free 已执行完，最后才放 .so 引用 */
        if (dso) dlclose(dso);
    }
}

/* 首次收到该腿视频包：建解包器 + 解码会话；不支持的编码返回 <0（该腿不进合屏） */
static int mcu_src_open(ce_mcu_src_t *s, const ce_leg_snap_t *snap)
{
    int k = ce_vcid_kind(snap->vcid);
    const codec_ops_t *ops = codec_registry_find(snap->vcid);
    void *dso;

    if (!k || !ops || !ops->vid_decode || !ops->vid_dec_init)
        return NSBC_NOTSUP;
    dso = ce_dso_ref(ops);
    if (ops->vid_dec_init(NULL, &s->dec) != NSBC_OK) {
        s->dec = NULL;
        if (dso) dlclose(dso);
        return NSBC_ERR;
    }
    s->dops = ops;
    s->dso_dec = dso;
    s->vcid = snap->vcid;
    s->leg_id = snap->id;
    s->kind = k;
    s->used = 1;
    if (k == 1) rtp_h264_depack_init(&s->dep.h264);
    else if (k == 2) rtp_vp9_depack_init(&s->dep.vp9);
    else if (k == 3) rtp_vp8_depack_init(&s->dep.vp8);
    else rtp_h265_depack_init(&s->dep.h265);
    return NSBC_OK;
}

/* RTP 视频包 → 载荷指针/长度/marker/seq/ts（支持 CSRC 与扩展头） */
static int ce_rtp_video_split(const uint8_t *pkt, size_t len,
                              const uint8_t **pay, size_t *plen,
                              int *marker, uint16_t *seq, uint32_t *ts)
{
    size_t h = 12;

    if (!pkt || len < 12 || (pkt[0] >> 6) != 2)
        return 0;
    h += (size_t)(pkt[0] & 0x0F) * 4u;
    if (len < h)
        return 0;
    if (pkt[0] & 0x10) {   /* extension */
        if (len < h + 4)
            return 0;
        h += 4 + 4u * (size_t)(((unsigned)pkt[h + 2] << 8) | pkt[h + 3]);
        if (len < h)
            return 0;
    }
    *pay = pkt + h;
    *plen = len - h;
    *marker = (pkt[1] & 0x80) ? 1 : 0;
    *seq = (uint16_t)(((uint16_t)pkt[2] << 8) | pkt[3]);
    *ts = ((uint32_t)pkt[4] << 24) | ((uint32_t)pkt[5] << 16) |
          ((uint32_t)pkt[6] << 8) | pkt[7];
    return 1;
}

/* 喂一个视频包：收齐 AU 即解码，最多每 tick 一帧（保证 frame 指针在合屏期间有效） */
static void mcu_input(ce_mcu_t *m, ce_mcu_src_t *s, const uint8_t *pkt,
                      size_t len)
{
    const uint8_t *pay = NULL;
    const uint8_t *au = NULL;
    size_t plen = 0;
    size_t aulen = 0;
    uint32_t ts = 0;
    uint32_t auts = 0;
    uint16_t seq = 0;
    int marker = 0;
    int key = 0;
    int got = 0;

    if (!s->dops || !s->dec || s->kind == 0)
        return;
    if (!ce_rtp_video_split(pkt, len, &pay, &plen, &marker, &seq, &ts) ||
        plen == 0)
        return;

    if (s->kind == 1)
        got = rtp_h264_depack_feed(&s->dep.h264, pay, plen, marker, seq, ts,
                                   &au, &aulen, &auts, &key);
    else if (s->kind == 2)
        got = rtp_vp9_depack_feed(&s->dep.vp9, pay, plen, marker, ts,
                                  &au, &aulen, &auts, &key);
    else if (s->kind == 3)
        got = rtp_vp8_depack_feed(&s->dep.vp8, pay, plen, marker, ts,
                                  &au, &aulen, &auts, &key);
    else
        got = rtp_h265_depack_feed(&s->dep.h265, pay, plen, marker, seq, ts,
                                   &au, &aulen, &auts, &key);
    if (got != 1 || !au || aulen == 0)
        return;
    if (s->dec_tick == m->tick)
        return;   /* 同一 tick 只解一帧：解码会复用内部 AVFrame */

    if (s->have && s->dops->vid_frame_free) {
        s->dops->vid_frame_free(s->dec, &s->frame);
        s->have = 0;
    }
    memset(&s->frame, 0, sizeof(s->frame));
    if (s->dops->vid_decode(s->dec, au, aulen, &s->frame) == NSBC_OK) {
        s->have = 1;
        s->dec_tick = m->tick;
        s->last_ms = nsbc_now_ms();
    }
    (void)auts;
    (void)key;
}

typedef struct {
    ce_mcu_t *m;
    int       slot;
    void     *call_key;
    int       tx_side;
    uint8_t   pt;
    uint32_t  ssrc;
} ce_mcu_pack_t;

static void mcu_emit_pkt(void *ud, const uint8_t *payload, size_t len,
                         int marker)
{
    ce_mcu_pack_t *c = (ce_mcu_pack_t *)ud;
    uint8_t pkt[12 + 1300];
    uint16_t seq;
    uint32_t ts;

    if (!c || !c->m || !c->call_key || !payload || len == 0 ||
        len + 12 > sizeof(pkt))
        return;
    if (c->pt == 0)
        return;
    seq = c->m->t_seq[c->slot]++;
    ts = c->m->t_ts[c->slot];

    pkt[0] = 0x80;
    pkt[1] = (uint8_t)((marker ? 0x80 : 0x00) | (c->pt & 0x7F));
    pkt[2] = (uint8_t)(seq >> 8);
    pkt[3] = (uint8_t)seq;
    pkt[4] = (uint8_t)(ts >> 24);
    pkt[5] = (uint8_t)(ts >> 16);
    pkt[6] = (uint8_t)(ts >> 8);
    pkt[7] = (uint8_t)ts;
    pkt[8]  = (uint8_t)(c->ssrc >> 24);
    pkt[9]  = (uint8_t)(c->ssrc >> 16);
    pkt[10] = (uint8_t)(c->ssrc >> 8);
    pkt[11] = (uint8_t)c->ssrc;
    memcpy(pkt + 12, payload, len);
    if (g_mgr &&
        bridge_send_video(g_mgr, c->call_key, c->tx_side, pkt, len + 12) > 0) {
        if (++c->m->t_vfwd[c->slot] % 300 == 1)
            llog(LOG_INFO, "conf", "mcu fwd slot=%d n=%llu pt=%u ssrc=%08x "
                 "(must match answer a=ssrc)",
                 c->slot, (unsigned long long)c->m->t_vfwd[c->slot],
                 (unsigned)c->pt, (unsigned)c->ssrc);
    }
}

/* 合屏一帧 → 编码一次 → 按腿打包发送（同编码目标腿） */
static void mcu_render(ce_mcu_t *m, const ce_leg_snap_t *snap, int floor_slot,
                       int speaker)
{
    const video_frame_t *in[VIDEO_MIX_MAX];
    int idx[VIDEO_MIX_MAX];
    uint64_t now = nsbc_now_ms();
    size_t aulen = 0;
    int key = 0;
    int n = 0;
    int floor_idx = -1;
    int need_idr = 0;
    uint32_t ts_step = CE_VIDEO_TS_STEP;

    if (!m->mix || !m->mix_ops || !m->enc || !m->eops || !m->eops->vid_encode)
        return;
    if (m->last_enc_ms && now - m->last_enc_ms < (uint64_t)(1000 / CE_MCU_FPS))
        return;
    /* 按真实经过时间推进 90kHz 时间戳，编码偶发变慢时不至于让时间线落后
     * 于墙上时钟（否则客户端会越积越多缓冲）。 */
    if (m->last_enc_ms && now > m->last_enc_ms) {
        uint64_t dt = now - m->last_enc_ms;
        if (dt > 200)
            dt = 200;
        ts_step = (uint32_t)(dt * 90u);
    }

    /*  主讲人优先入列。speaker 布局只有 1 格、grid 布局也只显示前
     *  VIDEO_MIX_MAX 路；若按 slot 序收集，主讲人 slot 较大时会被截断，
     *  大房间就变成"看不到正在说话的人"。先放 floor（否则最近发言人），
     *  再按 slot 序补其余输入。 */
    {
        int primary = (floor_slot >= 0) ? floor_slot : speaker;
        if (primary >= 0 && primary < CE_LEG_PER_ROOM) {
            ce_mcu_src_t *s = &m->src[primary];
            int stale = (now > s->last_ms &&
                         now - s->last_ms > CE_MCU_IDLE_MS);
            if (s->used && s->have && s->kind != 0 &&
                snap[primary].used && snap[primary].has_video &&
                snap[primary].id == s->leg_id && !snap[primary].vmuted &&
                !stale) {
                idx[n] = primary;
                in[n] = &s->frame;
                floor_idx = n;
                ++n;
            }
        }
    }
    for (int i = 0; i < CE_LEG_PER_ROOM && n < VIDEO_MIX_MAX; ++i) {
        ce_mcu_src_t *s = &m->src[i];
        if (floor_idx >= 0 && i == idx[floor_idx])
            continue;   /* 主讲人已在队首 */
        if (!s->used || !s->have || s->kind == 0)
            continue;
        if (!snap[i].used || !snap[i].has_video ||
            snap[i].id != s->leg_id || snap[i].vmuted)
            continue;
        if (now > s->last_ms && now - s->last_ms > CE_MCU_IDLE_MS)
            continue;
        idx[n] = i;
        in[n] = &s->frame;
        ++n;
    }
    if (n == 0)
        return;
    if (floor_idx < 0 && speaker >= 0) {
        for (int k = 0; k < n; ++k) {
            if (idx[k] == speaker) {
                floor_idx = k;
                break;
            }
        }
    }
    if (m->mix_ops->set_floor)
        m->mix_ops->set_floor(m->mix, floor_idx);

    m->out.width = m->out_w;
    m->out.height = m->out_h;
    m->out.format = 0;   /* AV_PIX_FMT_YUV420P */
    m->out.pts = m->out_ts;
    m->out.keyframe = m->force_key;
    if (m->mix_ops->frame(m->mix, in, n, &m->out) != NSBC_OK)
        return;
    if (m->eops->vid_encode(m->enc, &m->out, m->enc_buf, m->enc_cap,
                            &aulen, &key) != NSBC_OK || aulen == 0)
        return;

    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
        ce_mcu_pack_t c;
        if (!snap[i].used || !snap[i].has_video || snap[i].vmuted)
            continue;
        if (snap[i].vpt == 0 || snap[i].vcid != m->enc_cid)
            continue;
        if (m->t_id[i] != snap[i].id) {
            m->t_id[i] = snap[i].id;
            m->t_pt[i] = snap[i].vpt;
            m->t_seq[i] = (uint16_t)(nsbc_now_ms() & 0x7FFF);
            m->t_ts[i] = m->out_ts;
            m->t_ssrc[i] = snap[i].vssrc ? snap[i].vssrc
                                         : (0x4D435500u ^ snap[i].id);
            need_idr = 1;       /* 新目标腿：下一帧强制 IDR */
        }
        m->t_pt[i] = snap[i].vpt;
        c.m = m;
        c.slot = i;
        c.call_key = snap[i].call_key;
        c.tx_side = snap[i].tx_side;
        c.pt = snap[i].vpt;
        c.ssrc = m->t_ssrc[i];
        if (m->eops->payload == RTP_PAYLOAD_H265)
            rtp_h265_pack(m->enc_buf, aulen, RTP_VIDEO_MTU_DEFAULT,
                          mcu_emit_pkt, &c);
        else if (m->eops->payload == RTP_PAYLOAD_VP8)
            rtp_vp8_pack(m->enc_buf, aulen, RTP_VIDEO_MTU_DEFAULT,
                         mcu_emit_pkt, &c);
        else if (m->eops->payload == RTP_PAYLOAD_VP9)
            rtp_vp9_pack(m->enc_buf, aulen, RTP_VIDEO_MTU_DEFAULT,
                         mcu_emit_pkt, &c);
        else
            rtp_h264_pack(m->enc_buf, aulen, RTP_VIDEO_MTU_DEFAULT,
                          mcu_emit_pkt, &c);
        m->t_ts[i] += ts_step;
    }

    m->force_key = need_idr;
    m->last_enc_ms = now;
    m->out_ts += ts_step;
    if (key && m->t_vfwd[0] == 1)
        llog(LOG_INFO, "conf", "mcu first keyframe room=%s out=%zu",
             m->room ? m->room->name : "-", aulen);
}

/* 源腿缺帧时请求关键帧（每个腿最多 1s 一次，避免 PLI 风暴） */
static void mcu_request_keys(ce_mcu_t *m, const ce_leg_snap_t *snap,
                             uint64_t now)
{
    if (!g_mgr)
        return;
    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
        ce_mcu_src_t *s = &m->src[i];
        if (!snap[i].used || !snap[i].has_video || snap[i].vmuted)
            continue;
        if (s->used && s->leg_id == snap[i].id && s->have)
            continue;
        if (m->pli_ms[i] && now - m->pli_ms[i] < CE_MCU_PLI_MS)
            continue;
        m->pli_ms[i] = now;
        (void)media_bridge_request_keyframe(g_mgr, snap[i].call_key,
                                            snap[i].tx_side);
    }
}

static void *ce_mcu_thread(void *arg)
{
    ce_mcu_t *m = (ce_mcu_t *)arg;
    ce_room_t *r = m->room;

    while (__atomic_load_n(&m->run, __ATOMIC_ACQUIRE)) {
        ce_leg_snap_t snap[CE_LEG_PER_ROOM];
        ce_vring_t *vring;
        int floor_slot;
        int speaker;
        int active;
        uint64_t now;
        struct timespec nap = {0, 10 * 1000 * 1000};   /* 10ms */

        memset(snap, 0, sizeof(snap));
        pthread_mutex_lock(&r->lock);
        active = r->video && strcmp(r->video_mode, "layout") == 0;
        floor_slot = r->floor_slot;
        speaker = r->last_speaker;
        vring = r->vring;   /* 指针在房间生命周期内只创建不释放 */
        for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
            conf_leg_t *l = &r->legs[i];
            if (!l->used)
                continue;
            snap[i].used = 1;
            snap[i].has_video = l->has_video;
            snap[i].vmuted = l->vmuted;
            snap[i].tx_side = l->tx_side;
            snap[i].vpt = l->vpt;
            snap[i].vcid = l->vcid;
            snap[i].id = l->id;
            snap[i].vssrc = l->vssrc;
            snap[i].call_key = l->call_key;
        }
        ++m->tick;
        pthread_mutex_unlock(&r->lock);

        if (!active)
            break;   /* 房间已切走：线程自然退出，由切走方 join */

        /* 1) 消费入向视频包 */
        if (vring) {
            ce_vpkt_t batch[8];
            for (;;) {
                int bn = 0;
                pthread_mutex_lock(&vring->lock);
                while (bn < (int)NSBC_ARRAY_SIZE(batch) &&
                       vring->tail != vring->head) {
                    batch[bn++] = vring->slot[vring->tail % CE_VSLOTS];
                    ++vring->tail;
                }
                pthread_mutex_unlock(&vring->lock);
                if (bn == 0)
                    break;
                for (int k = 0; k < bn; ++k) {
                    int slot = -1;
                    ce_mcu_src_t *s;
                    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
                        if (snap[i].used && snap[i].id == batch[k].src_id) {
                            slot = i;
                            break;
                        }
                    }
                    if (slot < 0 || !snap[slot].has_video)
                        continue;
                    s = &m->src[slot];
                    if (!s->used || s->leg_id != snap[slot].id ||
                        s->vcid != snap[slot].vcid) {
                        mcu_src_reset(s);
                        s->used = 1;          /* 记录 leg_id，避免重复重试 */
                        s->leg_id = snap[slot].id;
                        s->vcid = snap[slot].vcid;
                        if (mcu_src_open(s, &snap[slot]) != NSBC_OK)
                            s->kind = 0;      /* 不支持的编码：该腿只出音频 */
                    }
                    if (s->kind == 0)
                        continue;
                    mcu_input(m, s, batch[k].data, batch[k].len);
                }
            }
        }

        /* 2) 合屏 + 编码 + 发送 */
        now = nsbc_now_ms();
        mcu_request_keys(m, snap, now);
        mcu_render(m, snap, floor_slot, speaker);

        nanosleep(&nap, NULL);
    }
    return NULL;
}

static void ce_mcu_destroy(ce_mcu_t *m)
{
    if (!m)
        return;
    __atomic_store_n(&m->run, 0, __ATOMIC_RELEASE);
    if (m->started)
        pthread_join(m->th, NULL);
    for (int i = 0; i < CE_LEG_PER_ROOM; ++i)
        mcu_src_reset(&m->src[i]);
    if (m->enc && m->eops && m->eops->fini)
        m->eops->fini(m->enc);
    if (m->mix && m->mix_ops)
        m->mix_ops->destroy(m->mix);
    /* 线程已 join、fini/destroy 已全部完成 → 此处才释放 .so 映射引用 */
    if (m->dso_enc) { dlclose(m->dso_enc); m->dso_enc = NULL; }
    if (m->dso_mix) { dlclose(m->dso_mix); m->dso_mix = NULL; }
    free(m->enc_buf);
    free(m->yuv);
    free(m);
}

static ce_mcu_t *ce_mcu_create(ce_room_t *r, const char *layout,
                               const char *codec)
{
    const video_mix_ops_t *ops = video_mix_registry_get();
    codec_id_t cid = ce_codec_from_name(codec);
    const codec_ops_t *eops = codec_registry_find(cid);
    ce_mcu_t *m;

    if (!ops || !eops || !eops->vid_enc_init || !eops->vid_encode)
        return NULL;

    m = (ce_mcu_t *)calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->room = r;
    m->mix_ops = ops;
    m->enc_cid = cid;
    m->eops = eops;
    /* 在首次调用 mix/encoder 接口前持有所属 .so 引用：模块被卸载时 .so 仅减引用计数
     * 不 unmap，正在进行的会议合屏/编码不会跳已释放代码；create 失败走 fail 对称释放。 */
    m->dso_mix = ce_fn_dso_ref((const void *)(uintptr_t)ops->frame);
    m->dso_enc = ce_dso_ref(eops);
    m->out_w = CE_MCU_W;
    m->out_h = CE_MCU_H;
    snprintf(m->layout, sizeof(m->layout), "%s",
             (layout && layout[0]) ? layout : "grid-2x2");
    m->mix = ops->create(m->layout, m->out_w, m->out_h);
    m->enc_cap = CE_MCU_ENC_CAP;
    m->enc_buf = (uint8_t *)malloc(m->enc_cap);
    m->yuv = (uint8_t *)calloc(1, (size_t)CE_MCU_W * CE_MCU_H * 3 / 2);
    if (!m->mix || !m->enc_buf || !m->yuv)
        goto fail;
    if (eops->vid_enc_init(NULL, &m->enc) != NSBC_OK) {
        m->enc = NULL;
        goto fail;
    }
    {
        const int ls0 = CE_MCU_W;
        const int ls1 = CE_MCU_W / 2;
        const size_t ysz = (size_t)ls0 * CE_MCU_H;
        const size_t usz = (size_t)ls1 * (CE_MCU_H / 2);
        m->out.data[0] = m->yuv;
        m->out.data[1] = m->yuv + ysz;
        m->out.data[2] = m->yuv + ysz + usz;
        m->out.data[3] = NULL;
        m->out.linesize[0] = ls0;
        m->out.linesize[1] = ls1;
        m->out.linesize[2] = ls1;
        m->out.linesize[3] = 0;
        m->out.width = CE_MCU_W;
        m->out.height = CE_MCU_H;
        m->out.format = 0;
    }
    m->out_ts = (uint32_t)((nsbc_now_ms() * 90u) & 0xFFFFFFFFu);
    m->force_key = 1;
    m->run = 1;
    if (pthread_create(&m->th, NULL, ce_mcu_thread, m) != 0) {
        m->run = 0;
        goto fail;
    }
    m->started = 1;
    llog(LOG_INFO, "conf", "mcu start room=%s layout=%s codec=%s out=%dx%d",
         r->name, m->layout,
         eops->sdp_name ? eops->sdp_name : eops->name, CE_MCU_W, CE_MCU_H);
    return m;

fail:
    ce_mcu_destroy(m);
    return NULL;
}

static void ce_vring_clear(ce_room_t *r)
{
    ce_vring_t *v = __atomic_load_n(&r->vring, __ATOMIC_ACQUIRE);
    if (!v)
        return;
    pthread_mutex_lock(&v->lock);
    v->tail = v->head;
    pthread_mutex_unlock(&v->lock);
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
    /* 锁内完成编码与状态快照，锁外再 sendto / 通知控制面（消除 r->lock 持锁
     * 经 bridge_send_raw → ce_rec_feed → g_lock 与 attach g_lock→r->lock 的 AB-BA） */
    uint8_t sbuf[CE_LEG_PER_ROOM][1024];
    size_t slen[CE_LEG_PER_ROOM];
    void *scall[CE_LEG_PER_ROOM];
    int sside[CE_LEG_PER_ROOM], spt[CE_LEG_PER_ROOM];
    uint32_t sssrc[CE_LEG_PER_ROOM], sts[CE_LEG_PER_ROOM], stinc[CE_LEG_PER_ROOM];
    uint16_t sseq[CE_LEG_PER_ROOM];
    int send_slots[CE_LEG_PER_ROOM], send_n = 0;
    int utalk[CE_LEG_PER_ROOM], uflr[CE_LEG_PER_ROOM];
    void *ucall[CE_LEG_PER_ROOM];
    int upd_n = 0;

    pthread_mutex_lock(&r->lock);
    if (r->n_legs == 0) {
        pthread_mutex_unlock(&r->lock);
        return;
    }

    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
        conf_leg_t *l = &r->legs[i];
        int m = __atomic_load_n(&l->muted, __ATOMIC_ACQUIRE);
        int dead = __atomic_load_n(&l->dead, __ATOMIC_ACQUIRE);
        out[i] = obuf[i];
        in[i] = NULL;
        if (!l->used || dead) {
            r->mixer.members[i].present = 0;
            r->mixer.members[i].muted = 0;
            continue;
        }
        any = 1;
        r->mixer.members[i].present = 1;
        r->mixer.members[i].muted = m; /* vmuted 只影响视频 */
        if (!m && ring_pop(l, ibuf[i], CE_FRAME_SAMPLES))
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

    send_n = 0;
    upd_n = 0;
    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
        conf_leg_t *l = &r->legs[i];
        size_t plen = 0;
        if (!l->used || l->deaf || __atomic_load_n(&l->dead, __ATOMIC_ACQUIRE)) {
            /* 说话人状态同步对死亡腿跳过 */
        } else {
            if (leg_encode(l, out[i], sbuf[i], sizeof(sbuf[i]), &plen) == NSBC_OK &&
                plen > 0 && plen <= sizeof(sbuf[i]) && g_mgr) {
                scall[send_n] = l->call_key;
                sside[send_n] = l->tx_side;
                spt[send_n] = (int)l->tx_pt;
                sssrc[send_n] = l->ssrc;
                sseq[send_n] = __atomic_load_n(&l->seq, __ATOMIC_RELAXED);
                sts[send_n] = __atomic_load_n(&l->ts, __ATOMIC_RELAXED);
                stinc[send_n] = l->ts_inc;
                slen[send_n] = plen;
                send_slots[send_n++] = i;
            }
            /* 说话人状态同步给控制面（只在变化时写，避免每 20ms 抢锁） */
            {
                int talking = (r->last_speaker == i) ? 1 : 0;
                int want_floor = (r->floor_slot == i) ? 1 : 0;
                if (l->talking_now != talking) {
                    l->talking_now = talking;
                    utalk[upd_n] = talking;
                    uflr[upd_n] = want_floor;
                    ucall[upd_n] = l->call_key;
                    ++upd_n;
                } else if (l->floor_now != want_floor) {
                    utalk[upd_n] = -1;
                    uflr[upd_n] = want_floor;
                    ucall[upd_n] = l->call_key;
                    ++upd_n;
                }
                l->floor_now = want_floor;
            }
        }
    }

    /* 视频：drain + 转发（同一房间只转发一个源：显式 floor 或当前说话人）。
     * layout（MCU）由独立线程消费 vring，音频 tick 不碰视频；MCU 未就绪时
     * 也直接丢弃，绝不能退回 SFU 单源转发（会把 N 路互相串流）。 */
    if (r->video && r->vring && !r->mcu &&
        strcmp(r->video_mode, "layout") != 0) {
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
                video_forward(r, src, batch[k].data, batch[k].len,
                              batch[k].in_ms);
            }
        }
    }
    pthread_mutex_unlock(&r->lock);

    /* 锁外发送混音（g_ce_sending 线程标志阻断 rec_hooks 自回灌），锁外同步控制面 */
    {
        void *bm = __atomic_load_n(&g_mgr, __ATOMIC_ACQUIRE);
        if (bm) {
            g_ce_sending = 1;
            for (int k = 0; k < send_n; ++k) {
                int i = send_slots[k];
                uint16_t seq = sseq[k];
                uint32_t ts = sts[k];
                ssize_t rc = bridge_send_raw(bm, scall[k], sside[k], sbuf[i],
                                             slen[k], (uint8_t)spt[k], sssrc[k],
                                             &seq, &ts, stinc[k]);
                (void)rc; /* 未 latch 时 -ENODEV，下一 tick 再试 */
                __atomic_store_n(&r->legs[i].seq, seq, __ATOMIC_RELAXED);
                __atomic_store_n(&r->legs[i].ts, ts, __ATOMIC_RELAXED);
            }
            g_ce_sending = 0;
        }
    }
    for (int k = 0; k < upd_n; ++k) {
        if (ucall[k])
            (void)conf_room_update_media(conf_global(), ucall[k],
                                         utalk[k], -1, uflr[k]);
    }
}

/* ---------- detach 延迟清理（in_flight 超时归零前绝不 close/memset l） ---------- */
typedef struct ce_defer_ent {
    ce_room_t *r;
    int slot;
    uint32_t id;
} ce_defer_ent_t;
#define CE_DEFER_MAX 256
static ce_defer_ent_t g_defer[CE_DEFER_MAX];
static int g_defer_n;
static pthread_mutex_t g_defer_lock = PTHREAD_MUTEX_INITIALIZER;

/* 关闭并复位单个腿槽（调用方不持任何锁）；in_flight 未归零或槽已复用则不动。
 * 返回需锁外销毁的空房间 MCU（可空），n_left_out 回填剩余人数。 */
static int ce_leg_cleanup_slot(ce_room_t *r, int slot, uint32_t expect_id,
                               ce_mcu_t **mcu_out, int *n_left_out)
{
    conf_leg_t *l;
    pthread_mutex_t *fl;
    ce_mcu_t *dead_mcu = NULL;
    int cleaned = 0;

    if (mcu_out) *mcu_out = NULL;
    if (n_left_out) *n_left_out = 0;
    if (!r || slot < 0 || slot >= CE_LEG_PER_ROOM)
        return 0;
    l = &r->legs[slot];
    fl = leg_feed_lock_of(l);
    pthread_mutex_lock(&r->lock);
    pthread_mutex_lock(fl);
    if (l->id != expect_id || !l->used ||
        __atomic_load_n(&l->in_flight, __ATOMIC_ACQUIRE) != 0) {
        pthread_mutex_unlock(fl);
        pthread_mutex_unlock(&r->lock);
        return 0;
    }
    if (l->rx_tc) { ce_transcode_close_ref(l->rx_tc); l->rx_tc = NULL; }
    if (l->tx_tc) { ce_transcode_close_ref(l->tx_tc); l->tx_tc = NULL; }
    memset(l, 0, sizeof(*l));
    if (r->n_legs > 0)
        --r->n_legs;
    if (r->floor_slot == slot)
        r->floor_slot = -1;
    if (r->video_src_slot == slot)
        r->video_src_slot = -1;
    if (r->last_speaker == slot)
        r->last_speaker = -1;
    if (n_left_out)
        *n_left_out = r->n_legs;
    if (r->n_legs == 0 && r->mcu) {
        dead_mcu = r->mcu;
        r->mcu = NULL;
    }
    cleaned = 1;
    pthread_mutex_unlock(fl);
    pthread_mutex_unlock(&r->lock);
    if (cleaned && mcu_out)
        *mcu_out = dead_mcu;
    return cleaned;
}

static void ce_defer_push(ce_room_t *r, int slot, uint32_t id)
{
    pthread_mutex_lock(&g_defer_lock);
    if (g_defer_n < CE_DEFER_MAX) {
        g_defer[g_defer_n].r = r;
        g_defer[g_defer_n].slot = slot;
        g_defer[g_defer_n].id = id;
        ++g_defer_n;
    }
    pthread_mutex_unlock(&g_defer_lock);
}

/* ticker/控制路径调用：快照当前队列，单趟非阻塞处理一遍；未归零项回挂队尾 */
static void drain_deferred_clean(void)
{
    ce_defer_ent_t batch[CE_DEFER_MAX];
    int n = 0;

    pthread_mutex_lock(&g_defer_lock);
    n = g_defer_n;
    if (n > 0) {
        memcpy(batch, g_defer, (size_t)n * sizeof(batch[0]));
        g_defer_n = 0;
    }
    pthread_mutex_unlock(&g_defer_lock);

    for (int i = 0; i < n; ++i) {
        int cleaned;
        int still_dead = 0;
        ce_mcu_t *dead_mcu = NULL;

        cleaned = ce_leg_cleanup_slot(batch[i].r, batch[i].slot, batch[i].id,
                                      &dead_mcu, NULL);
        if (dead_mcu)
            ce_mcu_destroy(dead_mcu);
        if (cleaned || !batch[i].r)
            continue;
        pthread_mutex_lock(&batch[i].r->lock);
        if (batch[i].slot >= 0 && batch[i].slot < CE_LEG_PER_ROOM) {
            conf_leg_t *l = &batch[i].r->legs[batch[i].slot];
            if (l->used && l->id == batch[i].id &&
                __atomic_load_n(&l->dead, __ATOMIC_ACQUIRE))
                still_dead = 1;
        }
        pthread_mutex_unlock(&batch[i].r->lock);
        if (still_dead)
            ce_defer_push(batch[i].r, batch[i].slot, batch[i].id);
    }
}

static void *ce_ticker(void *arg)
{
    uint64_t next = nsbc_now_ms();
    (void)arg;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        ce_room_t *snap[CE_ROOM_MAX];
        int n = 0;
        drain_deferred_clean();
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
/* 单实例守卫 + 锁内挂 rec_feed hook：防多线程并发入会重复创建 ticker / 重复挂 hook */
static void ensure_ticker(void *bridge_mgr)
{
    pthread_mutex_lock(&g_init_lock);
    if (bridge_mgr && !g_hook)
        g_hook = bridge_add_rec_feed_hook((bridge_mgr_t *)bridge_mgr, ce_rec_feed,
                                          NULL);
    if (!g_thread_started) {
        __atomic_store_n(&g_stop, 0, __ATOMIC_RELEASE);
        if (pthread_create(&g_thread, NULL, ce_ticker, NULL) != 0) {
            g_thread_started = 0;
            llog(LOG_ERR, "conf", "ticker pthread_create failed");
        } else {
            g_thread_started = 1;
        }
    }
    pthread_mutex_unlock(&g_init_lock);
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
    int video_on = 0;
    char vmode[8] = {0};
    char vcodec[8] = {0};
    char vlayout[16] = {0};
    uint32_t id;
    int rc;

    if (err && errsz)
        err[0] = '\0';
    if (!bridge_mgr || !call_key || !room || !room[0]) {
        if (err && errsz)
            snprintf(err, errsz, "invalid argument");
        return NSBC_INVAL;
    }
    __atomic_store_n(&g_mgr, bridge_mgr, __ATOMIC_RELEASE);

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
            snprintf(r->video_codec, sizeof(r->video_codec), "%s",
                     cfg->video_codec[0] ? cfg->video_codec : "h264");
            snprintf(r->layout, sizeof(r->layout), "%s",
                     cfg->layout[0] ? cfg->layout : "grid-2x2");
            video_on = r->video;
            snprintf(vmode, sizeof(vmode), "%s", r->video_mode);
            snprintf(vcodec, sizeof(vcodec), "%s", r->video_codec);
            snprintf(vlayout, sizeof(vlayout), "%s", r->layout);
        }
        /* 配置是 MCU，但本进程没有合屏能力（mod_av/FFmpeg 缺失）：降级为
         * SFU 并告警，避免"配置成功但从头到尾没有画面"。 */
        if (video_on && strcmp(vmode, "layout") == 0 &&
            !(conf_engine_video_caps() & CONF_VIDEO_CAP_MCU)) {
            snprintf(vmode, sizeof(vmode), "sfu");
            snprintf(r->video_mode, sizeof(r->video_mode), "sfu");
            llog(LOG_WARN, "conf",
                 "room=%s configured mcu but FFmpeg unavailable, fallback sfu",
                 room);
        }
        /* 容量降级：有视频的成员超过当前布局格子数（speaker=1 / 1+5=6 /
         * grid-2x2=4 / grid-3x3=9）时，MCU 注定有人永远不上屏，还要为每路
         * 解码吃满 CPU。大房间切 SFU 更合理：终端按需拉流，全员可被看到。
         * 之后若有人离会回到容量内，控制面重新切回 mcu 即可。 */
        if (video_on && strcmp(vmode, "layout") == 0) {
            int n_vid = 0;
            for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
                if (r->legs[i].used && r->legs[i].has_video &&
                    !r->legs[i].vmuted)
                    ++n_vid;
            }
            if (n_vid > ce_layout_cells(vlayout)) {
                snprintf(vmode, sizeof(vmode), "sfu");
                snprintf(r->video_mode, sizeof(r->video_mode), "sfu");
                llog(LOG_WARN, "conf",
                     "room=%s join ext=%s video_members=%d > layout '%s' "
                     "cells=%d → mcu auto downgraded to sfu",
                     room, ext ? ext : "-", n_vid, vlayout,
                     ce_layout_cells(vlayout));
            }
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
        if (l->tx_tc) { ce_transcode_close_ref(l->tx_tc); l->tx_tc = NULL; }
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
    /* 房间类型：layout（MCU）必须有独立合屏线程。set_video 幂等，
     * 已在运行时只补 tap，不会重启视频管线。 */
    if (video_on)
        (void)conf_engine_set_video(tenant, room, 1, vmode, vcodec, vlayout);
    ensure_ticker(bridge_mgr);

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
    ce_mcu_t *dead_mcu = NULL;
    uint32_t leg_id = 0;
    int ri, slot, n_left = 0, cleaned;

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
    ce_bloom_rebuild_locked();
    if (!r) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    pthread_mutex_lock(&r->lock);
    l = &r->legs[slot];
    leg_id = l->id;
    __atomic_store_n(&l->dead, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&r->lock);
    pthread_mutex_unlock(&g_lock);

    /* detach 可在 reactor / tw ticker 线程（call_destroy）：禁止 nanosleep/usleep，
     * 用 sched_yield 有界让出（预算 100ms，正常几十微秒即归零）。 */
    {
        uint64_t deadline = nsbc_now_ms() + 100ULL;
        while (__atomic_load_n(&l->in_flight, __ATOMIC_ACQUIRE) != 0) {
            if (nsbc_now_ms() >= deadline)
                break;
            sched_yield();
        }
    }

    cleaned = ce_leg_cleanup_slot(r, slot, leg_id, &dead_mcu, &n_left);
    if (!cleaned) {
        /* 超时仍未退出：绝不 close rx_tc/tx_tc 或 memset(l)（在途回调仍在写），
         * 挂入延迟清理链表，由 ticker/后续控制路径在归零后安全回收。 */
        llog(LOG_WARN, "conf",
             "detach: call=%p in_flight 未归零，挂延迟清理（不立即释放）", call_key);
        ce_defer_push(r, slot, leg_id);
        pthread_mutex_lock(&r->lock);
        n_left = r->n_legs;
        pthread_mutex_unlock(&r->lock);
    }

    if (dead_mcu)
        ce_mcu_destroy(dead_mcu);
    (void)conf_room_leave(conf_global(), call_key);
    llog(LOG_INFO, "conf", "detach room=%s call=%p members_left=%d",
         r->name, call_key, n_left);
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

/* 出向 SSRC 查询：WebRTC 腿的 answer SDP 必须声明这两个值（见
 * b2bua 在 conf_engine_attach 之后的 bridge_answer_add_media_ssrc 注入）。
 * 只在 attach 之后调用，此时 leg 已落 slot；detach 后返回 0。 */
uint32_t conf_engine_leg_audio_ssrc(void *call_key)
{
    ce_map_t *e;
    uint32_t s = 0;
    if (!call_key)
        return 0;
    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (e) {
        conf_leg_t *l = &g_rooms[e->room]->legs[e->slot];
        if (!__atomic_load_n(&l->dead, __ATOMIC_ACQUIRE))
            s = l->ssrc;
    }
    pthread_mutex_unlock(&g_lock);
    return s;
}

uint32_t conf_engine_leg_video_ssrc(void *call_key)
{
    ce_map_t *e;
    uint32_t s = 0;
    if (!call_key)
        return 0;
    pthread_mutex_lock(&g_lock);
    e = map_find_locked(call_key);
    if (e) {
        conf_leg_t *l = &g_rooms[e->room]->legs[e->slot];
        if (!__atomic_load_n(&l->dead, __ATOMIC_ACQUIRE) && l->has_video)
            s = l->vssrc;
    }
    pthread_mutex_unlock(&g_lock);
    return s;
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

int conf_engine_video_caps(void)
{
    int caps = 0;
    const codec_ops_t *v = codec_find_by_name_kind("H264", 4, CODEC_KIND_VIDEO);

    /* SFU 是整包转发，不依赖 FFmpeg 解码：只要注册了 H264 就算可用；
     * MCU 需要解码 + 编码 + 合屏函数表三者齐全。 */
    if (v)
        caps |= CONF_VIDEO_CAP_SFU;
    if (v && v->vid_decode && v->vid_enc_init && v->vid_encode &&
        video_mix_registry_get())
        caps |= CONF_VIDEO_CAP_MCU;
    return caps;
}

int conf_engine_mcu_capacity(void)
{
    return VIDEO_MIX_MAX;
}

/* 回传实际生效的房间类型（控制面据此同步配置） */
static void ce_eff_name(int on, const char *mode, char *eff, size_t effsz)
{
    if (!eff || !effsz)
        return;
    snprintf(eff, effsz, "%s",
             !on ? "voice"
                 : (strcmp(mode, "layout") == 0 ? "mcu" : "sfu"));
}

int conf_engine_set_video(const char *tenant, const char *room, int on,
                          const char *mode, const char *codec,
                          const char *layout)
{
    return conf_engine_set_video_ex(tenant, room, on, mode, codec, layout,
                                    NULL, 0);
}

int conf_engine_set_video_ex(const char *tenant, const char *room, int on,
                             const char *mode, const char *codec,
                             const char *layout, char *eff, size_t effsz)
{
    ce_room_t *target = NULL;
    ce_mcu_t *old = NULL;
    ce_mcu_t *fresh = NULL;
    char nmode[8];
    char ncodec[8];
    char nlayout[16];
    int n_on;
    int want_mcu;
    int same;
    int assigned = 0;
    int n_vid = 0;
    (void)tenant;

    if (eff && effsz)
        eff[0] = '\0';
    if (!room || !room[0])
        return NSBC_INVAL;

    /* 归一化：voice/off/none → 纯语音；mcu/layout → 合屏；其余 → SFU */
    snprintf(nmode, sizeof(nmode), "%s", (mode && mode[0]) ? mode : "sfu");
    if (!on || strcasecmp(nmode, "none") == 0 ||
        strcasecmp(nmode, "off") == 0 || strcmp(nmode, "0") == 0) {
        n_on = 0;
        snprintf(nmode, sizeof(nmode), "none");
    } else if (strcasecmp(nmode, "mcu") == 0 ||
               strcasecmp(nmode, "layout") == 0) {
        n_on = 1;
        snprintf(nmode, sizeof(nmode), "layout");
    } else {
        n_on = 1;
        snprintf(nmode, sizeof(nmode), "%s",
                 strcasecmp(nmode, "floor") == 0 ? "floor" : "sfu");
    }
    want_mcu = (n_on && strcmp(nmode, "layout") == 0);
    snprintf(ncodec, sizeof(ncodec), "%s",
             (codec && codec[0]) ? codec : "h264");
    snprintf(nlayout, sizeof(nlayout), "%s",
             (layout && layout[0]) ? layout : "grid-2x2");

    /* MCU 依赖 FFmpeg（mod_av + video_mixer 函数表）；不可用时明确拒绝，
     * 交由控制面回 ERR，绝不"配置成功但没画面"。 */
    if (want_mcu && !(conf_engine_video_caps() & CONF_VIDEO_CAP_MCU))
        return NSBC_NOTSUP;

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
    /*  MCU 容量闸门：video_mixer 单帧最多 VIDEO_MIX_MAX 格。房间里有视频的
     *  成员超过该上限时，继续开 MCU 只会让排在后面的人"永远不上屏"，却把
     *  单机 CPU 全吃在 32 路解码上。这里直接降级为 SFU —— 每个终端按需拉
     *  看 1~2 路，全员都能被看到，CPU 只有 MCU 的几分之一。
     *  与"无 FFmpeg 降级"同口径：明确 WARN，并回传实际生效模式。 */
    if (want_mcu) {
        for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
            conf_leg_t *l = &target->legs[i];
            if (l->used && l->has_video && !l->vmuted)
                ++n_vid;
        }
        if (n_vid > ce_layout_cells(nlayout)) {
            llog(LOG_WARN, "conf",
                 "room=%s video_members=%d > layout '%s' cells=%d → "
                 "auto downgrade mcu→sfu (use layout=speaker for big rooms)",
                 room, n_vid, nlayout, ce_layout_cells(nlayout));
            snprintf(nmode, sizeof(nmode), "sfu");
            want_mcu = 0;
        }
    }
    if (n_on && !target->vring) {
        target->vring = (ce_vring_t *)calloc(1, sizeof(*target->vring));
        if (target->vring)
            pthread_mutex_init(&target->vring->lock, NULL);
    }
    same = (target->video == n_on) &&
           strcmp(target->video_mode, nmode) == 0 &&
           strcmp(target->video_codec, ncodec) == 0 &&
           strcmp(target->layout, nlayout) == 0 &&
           (!want_mcu || target->mcu != NULL);

    /* 幂等：状态一致时只补 tap（新入会腿已在 attach 里开过，这里兜底） */
    if (same) {
        if (n_on) {
            for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
                conf_leg_t *l = &target->legs[i];
                if (!l->used || !l->has_video)
                    continue;
                if (g_mgr)
                    (void)bridge_enable_conf_video((bridge_mgr_t *)g_mgr,
                                                   l->call_key, 1);
                if (!want_mcu && target->video_src_slot < 0)
                    target->video_src_slot = i;
            }
        }
        pthread_mutex_unlock(&target->lock);
        ce_eff_name(n_on, nmode, eff, effsz);
        return NSBC_OK;
    }

    target->video = n_on;
    snprintf(target->video_mode, sizeof(target->video_mode), "%s", nmode);
    snprintf(target->video_codec, sizeof(target->video_codec), "%s", ncodec);
    snprintf(target->layout, sizeof(target->layout), "%s", nlayout);

    old = target->mcu;
    target->mcu = NULL;   /* 锁内摘指针，锁外 join/释放旧管线 */

    for (int i = 0; i < CE_LEG_PER_ROOM; ++i) {
        conf_leg_t *l = &target->legs[i];
        if (!l->used || !l->has_video)
            continue;
        if (n_on) {
            if (g_mgr)
                (void)bridge_enable_conf_video((bridge_mgr_t *)g_mgr,
                                               l->call_key, 1);
            if (!want_mcu && target->video_src_slot < 0)
                target->video_src_slot = i;
            if (g_mgr)
                (void)media_bridge_request_keyframe(g_mgr, l->call_key,
                                                    l->tx_side);
        } else {
            if (g_mgr)
                (void)bridge_enable_conf_video((bridge_mgr_t *)g_mgr,
                                               l->call_key, 0);
        }
    }
    if (!n_on)
        target->video_src_slot = -1;
    ce_vring_clear(target);   /* 切换瞬间清空旧包，避免混入新管线 */
    pthread_mutex_unlock(&target->lock);

    if (old)
        ce_mcu_destroy(old);

    if (!want_mcu) {
        ce_eff_name(n_on, nmode, eff, effsz);
        return NSBC_OK;
    }

    fresh = ce_mcu_create(target, nlayout, ncodec);
    if (!fresh)
        return NSBC_NOTSUP;

    pthread_mutex_lock(&target->lock);
    if (target->video && strcmp(target->video_mode, "layout") == 0 &&
        target->mcu == NULL) {
        target->mcu = fresh;
        fresh = NULL;
        assigned = 1;
    }
    pthread_mutex_unlock(&target->lock);

    if (fresh)
        ce_mcu_destroy(fresh);
    ce_eff_name(n_on, nmode, eff, effsz);
    return assigned ? NSBC_OK : NSBC_NOTSUP;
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
    if (!l->used || __atomic_load_n(&l->dead, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&r->lock);
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOENT;
    }
    /* re-INVITE 改了 codec：锁内串行化 rx_tc（叶锁 feed_fl 与 leg_feed_audio 同步，
     * tx_tc 由 r->lock 与 room_tick leg_encode 同步），杜绝跨线程关闭在用的 codec 句柄 */
    {
        pthread_mutex_t *fl = leg_feed_lock_of(l);
        uint32_t log_pt;
        int log_vid, log_tc;
        pthread_mutex_lock(fl);
        if (l->rx_tc) { ce_transcode_close_ref(l->rx_tc); l->rx_tc = NULL; }
        if (l->tx_tc) { ce_transcode_close_ref(l->tx_tc); l->tx_tc = NULL; }
        l->rx_cid = CODEC_NONE;
        l->n_vpts = 0;
        /* 视频 PT 必须一起失效：build_pmap 只在 vcid 为空时采信第一个视频
         * codec。若沿用旧 vcid/vpt，answer 裁剪后出向 PT 会按旧 PT 发包丢包。 */
        l->vcid = CODEC_NONE;
        l->vpt = 0;
        build_pmap(l, sdp, len);
        log_pt = l->tx_pt;
        log_vid = l->has_video;
        log_tc = l->tx_tc != NULL;
        pthread_mutex_unlock(fl);
        pthread_mutex_unlock(&r->lock);
        pthread_mutex_unlock(&g_lock);
        llog(LOG_INFO, "conf", "refresh pt call=%p tx_pt=%u video=%d%s",
             call_key, (unsigned)log_pt, log_vid, log_tc ? " (transcode)" : "");
        return NSBC_OK;
    }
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

/* 显式停止会议引擎后台线程与 rec_feed hook，并回收所有在会腿/MCU/录音资源。
 * 只能在进程停机或模块 stop 的普通线程调用（内部 join ticker，禁在 ticker/reactor 调）。
 * 可重复调用；停机后若有新 attach，ensure_ticker 会按需重新挂 hook/起线程。 */
void conf_engine_shutdown(void)
{
    void *cks[CE_MAP_CAP];
    ce_room_t *rs[CE_ROOM_MAX];
    int nck = 0, nr = 0;
    int started = 0;
    void *hk = NULL, *bm = NULL;

    pthread_mutex_lock(&g_init_lock);
    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    started = g_thread_started;
    pthread_mutex_unlock(&g_init_lock);
    if (started)
        pthread_join(g_thread, NULL);

    pthread_mutex_lock(&g_init_lock);
    g_thread_started = 0;
    hk = g_hook;
    g_hook = NULL;
    bm = g_mgr;
    pthread_mutex_unlock(&g_init_lock);
    if (hk && bm)
        bridge_remove_rec_feed_hook((bridge_mgr_t *)bm, hk);

    /* ticker 已停、hook 已摘（bridge_remove 等在途回调退出）→ in_flight 已停增 */
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < CE_MAP_CAP; ++i)
        if (g_map[i].used && g_map[i].call_key)
            cks[nck++] = g_map[i].call_key;
    nr = g_nrooms;
    if (nr > CE_ROOM_MAX) nr = CE_ROOM_MAX;
    for (int i = 0; i < nr; ++i)
        rs[i] = g_rooms[i];
    pthread_mutex_unlock(&g_lock);

    for (int i = 0; i < nck; ++i)
        conf_engine_detach(cks[i]);
    drain_deferred_clean();

    for (int i = 0; i < nr; ++i) {
        ce_mcu_t *m = NULL;
        if (!rs[i]) continue;
        pthread_mutex_lock(&rs[i]->lock);
        room_rec_stop(rs[i]);
        if (rs[i]->mcu) { m = rs[i]->mcu; rs[i]->mcu = NULL; }
        pthread_mutex_unlock(&rs[i]->lock);
        if (m)
            ce_mcu_destroy(m);
    }
    llog(LOG_INFO, "conf", "conf_engine shutdown complete");
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
