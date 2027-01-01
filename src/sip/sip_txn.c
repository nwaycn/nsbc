#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "sip_txn.h"
#include "metric_reg.h"
#include "nsbc_hash.h"
#include "nsbc_list.h"
#include "topo_hide.h"   /* REQ-SEC-004: topo_egress t_send 接线 */
#include "log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* RFC3261 §17 四事务状态机；定时器全部在分层时间轮上（每对象两个
 * 内嵌节点：重传节点 + 绝对超时节点）。 */

#define TXN_SHARDS 512  /* 2 的幂：分片掩码统一由 nsbc_hash_shard 取 (TXN_SHARDS - 1) */
#define TXN_BUCKETS 64
#define BRANCH_MAX 96
/* P1-2：事务对象存活魔数。b2bua 的 leg 里保存的是事务裸指针，
 * 事务回收后指针不会立刻失效（slab 槽位可能复用）；在释放前清零魔数，
 * 让 txn_force_terminate/txn_set_ud 能识别并忽略已回收的事务。 */
#define TXN_MAGIC 0x54584E42u /* 'TXNB' */

/* 外部 thread-local：sip_transport.c 定义，b2bua.c 写入，txn.c / sip_tr_send 读取 */
extern __thread uint16_t g_rx_local_port;

struct sip_txn {
    uint32_t magic; /* P1-2：TXN_MAGIC；释放前清零，detach_txn 据此识别失效指针 */
    nsbc_hnode_t link;
    txn_kind_t kind;
    txn_state_t state;
    char branch[BRANCH_MAX];
    size_t blen;
    sip_method_t method;
    nsbc_sa_t peer;
    int reliable;

    char *req;
    size_t req_len;
    char *resp;
    size_t resp_len;

    /* ★ P1-4 ZERO-MALLOC：topo strip 零额外分配
     * req_stripped / resp_stripped 在 txn 首发调用者那里预分配好
     * （各自独立 mem_arena_alloc 的块，与 req/resp 同一 pkt_arena 池但不同块），
     * topo_egress_strip_raw 内部零 malloc，重发直接复用 —— 整个 txn 生命周期
     * 对 topo strip 路径 0 malloc/free。strip_done 标记表示已做过且结果有效。*/
    char  *req_stripped;
    size_t req_stripped_len;
    size_t req_stripped_cap;
    char  *resp_stripped;
    size_t resp_stripped_len;
    size_t resp_stripped_cap;
    int    req_stripped_done;    /* 0=未做过；1=已 strip 且结果有效；-1=无 topo 改写 */
    int    resp_stripped_done;

    tw_node_t tm_retr; /* A/E/G */
    tw_node_t tm_dead; /* B/F/H 或 D/I/J/K */
    uint32_t interval;

    /* 本地 UDP 发送端口：创建事务时从 g_rx_local_port 捕获，
     * 确保事务重发时仍用同一 src_port（与 Via/Contact 宣告端口一致）
     * —— WS 入向场景下 g_rx_local_port 为 0，b2bua.c 会在调用
     * txn_client_new 前显式设为 c->prof->sip_udp_port */
    uint16_t local_port;

    txn_tu_fn tu;
    void *ud;
    txn_mgr_t *mgr;

    int dead;
    long refs; /* hash 1 + 在轮定时器 1 + 输入路径临持（__atomic） */
};

typedef struct {
    pthread_mutex_t lock;
    nsbc_hnode_t *buckets[TXN_BUCKETS];
} txn_shard_t;

struct txn_mgr {
    txn_mgr_cfg_t cfg;
    txn_shard_t sh[TXN_SHARDS];
    mem_slab_t *slab_own;
    /* OBS 计数 */
    unsigned long active;
    unsigned long rin, rout, tmo;
};

static uint64_t txn_hash(const char *b, size_t blen, sip_method_t meth,
                         txn_kind_t kind)
{
    uint64_t h = nsbc_hash2(b, blen, &meth, sizeof(meth));
    h ^= (uint64_t)kind * 0x9E3779B97F4A7C15ULL;
    return h;
}

static txn_shard_t *shard_for_hash(txn_mgr_t *m, uint64_t h)
{
    return &m->sh[nsbc_hash_shard(h, TXN_SHARDS)];
}

static nsbc_hnode_t **bucket_for_hash(txn_shard_t *s, uint64_t h)
{
    unsigned idx = (unsigned)((h >> 6) & (TXN_BUCKETS - 1));
    return &s->buckets[idx];
}

static txn_shard_t *shard_for(txn_mgr_t *m, const char *b, size_t blen,
                              sip_method_t meth, txn_kind_t kind)
{
    return shard_for_hash(m, txn_hash(b, blen, meth, kind));
}

static long t_ref(sip_txn_t *t)
{
    return __atomic_add_fetch(&t->refs, 1, __ATOMIC_ACQ_REL);
}
static long t_unref(sip_txn_t *t)
{
    long r = __atomic_sub_fetch(&t->refs, 1, __ATOMIC_RELEASE);
    if (r == 0) {
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        txn_mgr_t *m = t->mgr;
        if (t->req)
            mem_arena_free(m->cfg.pkt_arena, t->req);
        if (t->resp)
            mem_arena_free(m->cfg.pkt_arena, t->resp);
        /* req_stripped / resp_stripped 也是各自独立 mem_arena_alloc 的块，
         * mem_arena_free 只释放单块，必须分别释放否则每事务泄漏 len+512 字节 */
        if (t->req_stripped)
            mem_arena_free(m->cfg.pkt_arena, t->req_stripped);
        if (t->resp_stripped)
            mem_arena_free(m->cfg.pkt_arena, t->resp_stripped);
        t->req = t->resp = t->req_stripped = t->resp_stripped = NULL;
        t->magic = 0; /* P1-2：归还 slab 前失效，外部裸指针可据此跳过 */
        mem_obj_release(t);
        __atomic_sub_fetch(&m->active, 1, __ATOMIC_RELAXED);
    }
    return r;
}

/* 公开 ref 接口：让外部模块（b2bua）能在使用 txn 期间保证其生命周期。
 * 典型场景：cli_tu Timer F 回调用 srv_txn 发 408 时，call_destroy 可能并发
 * 释放 srv_txn —— t_ref() 让 refcount 不归零，obj 不释放。 */
void txn_ref(sip_txn_t *t)
{
    if (t && t->magic == TXN_MAGIC) t_ref(t);
}
void txn_unref(sip_txn_t *t)
{
    if (t && t->magic == TXN_MAGIC) t_unref(t);
}

static void t_send(sip_txn_t *t, const char *buf, size_t len)
{
    /* 恢复发送端口：确保重发时仍用 txn 创建时捕获的 local_port
     * （txn_client_new 首发会走本函数，此时 local_port 已设好） */
    if (t->local_port > 0)
        g_rx_local_port = t->local_port;

    /* ---- topo_egress：REQ-SEC-004 P0 拓扑隐藏（wire-format 行级剥离）----
     * ★ P1-4 ZERO-MALLOC：整个路径 0 malloc/free。
     *   txn 首发时 topo strip 进 txn 预分配好的 out buffer（和 req/resp 同 arena），
     *   cb_retr 重发直接命中 stripped_done 缓存跳过 strip，0 分配 0 扫描。
     *   topo_egress_strip_raw 内部也零 malloc（栈上 512B tmp_val）。
     *   兜底路径（指针不匹配 txn 字段）直接透传，不 strip 也零分配。*/
    const char *send_buf = buf;
    size_t send_len = len;

    if (topo_enabled()) {
        char **cache_out = NULL;
        size_t *cache_len_out = NULL;
        size_t *cache_cap_out = NULL;
        int    *done_out = NULL;

        if (buf == t->req) {
            cache_out = &t->req_stripped;
            cache_len_out = &t->req_stripped_len;
            cache_cap_out = &t->req_stripped_cap;
            done_out = &t->req_stripped_done;
        } else if (buf == t->resp) {
            cache_out = &t->resp_stripped;
            cache_len_out = &t->resp_stripped_len;
            cache_cap_out = &t->resp_stripped_cap;
            done_out = &t->resp_stripped_done;
        }

        if (cache_out && *done_out == 1) {
            /* 命中：首发已 strip 且结果有效 → 直接用，零开销 */
            send_buf = *cache_out;
            send_len = *cache_len_out;
        } else if (cache_out && *done_out == -1) {
            /* 命中：首发已 strip 过但无需改写（topo_egress_strip_raw 返回 NOMATCH）→ 直接透传 */
        } else if (cache_out && *cache_out && *cache_cap_out > len + 8) {
            /* 未 strip 过但预分配 out buffer 已就绪 → strip 进它，零 malloc */
            size_t out_len = 0;
            int rc = topo_egress_strip_raw(buf, len,
                                            *cache_out, *cache_cap_out, &out_len);
            if (rc == NSBC_OK) {
                *cache_len_out = out_len;
                *done_out = 1;
                send_buf = *cache_out;
                send_len = out_len;
            } else if (rc == NSBC_NOMATCH) {
                *done_out = -1;   /* 标记"无改写，下次不再 strip"*/
            } else {
                /* NOMEM / INVAL — 降级透传，不阻断发送 */
                llog(LOG_WARN, "txn", "t_send topo_strip rc=%d (cap=%zu len=%zu), fallthrough",
                     rc, *cache_cap_out, len);
            }
        }
        /* 兜底：cache_out 为 NULL（buf 不匹配 t->req/t->resp）→ 透传，零分配 */
    }

    if (t->mgr->cfg.send) {
        char ps[128]; nsbc_sa_fmt(&t->peer, ps, sizeof(ps));
        llog(LOG_DEBUG, "txn", "t_send: method=%d kind=%d len=%zu peer=%s reliable=%d%s",
             t->method, t->kind, send_len, ps, t->reliable,
             (send_buf != buf) ? " (topo stripped)" : "");
        t->mgr->cfg.send(t->mgr->cfg.send_ud, send_buf, send_len, &t->peer,
                         t->reliable);
    }
}

/* ---- 定时器回调（时间轮线程，锁外） ---- */
static void arm(sip_txn_t *t, tw_node_t *n, uint32_t ms, tw_cb_fn cb,
                uint64_t now);

/* 持分片锁调用：仅在本次把 dead 从 0 置 1 并摘出 hash 时返回 1，
 * hash 引用由调用方在解锁后 unref 一次。严禁用 t->dead 现值判 unref，
 * 否则并发 txn_force_terminate 已摘表时会对同一 hash 引用二次 unref。 */
static int t_unlink_locked(sip_txn_t *t, txn_shard_t *s, uint64_t hash)
{
    if (t->dead)
        return 0;
    t->dead = 1;
    nsbc_hnode_t **pp = bucket_for_hash(s, hash);
    while (*pp) {
        if (*pp == &t->link) {
            *pp = t->link.next;
            break;
        }
        pp = &(*pp)->next;
    }
    return 1;
}

static void t_remove_hash(sip_txn_t *t)
{
    txn_mgr_t *m = t->mgr;
    uint64_t hash = txn_hash(t->branch, t->blen, t->method, t->kind);
    txn_shard_t *s = shard_for_hash(m, hash);
    int unlinked;
    pthread_mutex_lock(&s->lock);
    unlinked = t_unlink_locked(t, s, hash);
    if (unlinked) {
        if (tw_del(m->cfg.tw, &t->tm_retr))
            t_unref(t);
        if (tw_del(m->cfg.tw, &t->tm_dead))
            t_unref(t);
    }
    pthread_mutex_unlock(&s->lock);
    if (unlinked)
        t_unref(t); /* hash 引用 */
}

static void cb_retr(uint64_t now, void *arg);
static void cb_dead(uint64_t now, void *arg);

static void arm(sip_txn_t *t, tw_node_t *n, uint32_t ms, tw_cb_fn cb,
                uint64_t now)
{
    /* 防御：call_destroy / detach_txn 可能在 Ticker 回调 arm 之前就把
     * t 置 TERMINATED 并释放了 mgr/tw。此 check 把 SIGSEGV 降级为
     * "静默丢失 timer arm"——竞态场景下的最小化损害。 */
    if (!t || !t->mgr || !t->mgr->cfg.tw)
        return;
    if (__atomic_load_n(&t->dead, __ATOMIC_RELAXED))
        return; /* 已摘表销毁的事务不再重挂新定时器 */
    /* 先 t_ref 再 tw_add：消除"节点已入轮但尚未加在轮引用"窗口；
     * tw_add 失败则对称 unref 刚加的引用，不制造悬空引用也不漏引用。 */
    t_ref(t); /* 在轮 = +1；cb 结束若未重挂则对应 unref */
    if (tw_add(t->mgr->cfg.tw, n, now + ms, cb, t) != NSBC_OK) {
        t_unref(t);
        llog(LOG_WARN, "txn",
             "arm: tw_add FAILED kind=%d state=%d ms=%u — timer lost",
             t->kind, t->state, ms);
        return;
    }
}

static void cb_retr(uint64_t now, void *arg)
{
    sip_txn_t *t = (sip_txn_t *)arg;
    txn_mgr_t *m;
    if (!t) return;
    m = t->mgr;
    uint64_t hash = txn_hash(t->branch, t->blen, t->method, t->kind);
    txn_shard_t *s = shard_for_hash(m, hash);
    uint32_t next = 0;
    /* 在轮引用（arm 时 +1）本身作为回调期间保活引用持有至函数末尾 out 释放，
     * 不再做无意义的 t_ref/t_unref 对消。读 t->resp / 重挂定时器均持 s->lock，
     * 防止与 txn_send_response 替换并 mem_arena_free 旧 resp 并发造成 UAF。 */
    pthread_mutex_lock(&s->lock);
    switch (t->state) {
    case TXN_ICT_CALLING:
        t_send(t, t->req, t->req_len);
        __atomic_add_fetch(&m->rout, 1, __ATOMIC_RELAXED);
        t->interval = t->interval * 2;
        if (t->interval > m->cfg.t2_ms)
            t->interval = m->cfg.t2_ms;
        next = t->interval;
        break;
    case TXN_NICT_TRYING:
        t_send(t, t->req, t->req_len);
        __atomic_add_fetch(&m->rout, 1, __ATOMIC_RELAXED);
        t->interval = t->interval * 2;
        if (t->interval > m->cfg.t2_ms)
            t->interval = m->cfg.t2_ms;
        next = t->interval;
        break;
    case TXN_IST_COMPLETED:
        if (t->resp) {
            t_send(t, t->resp, t->resp_len);
            __atomic_add_fetch(&m->rout, 1, __ATOMIC_RELAXED);
        }
        t->interval = t->interval * 2;
        if (t->interval > m->cfg.t2_ms)
            t->interval = m->cfg.t2_ms;
        next = t->interval;
        break;
    default:
        break;
    }
    if (next)
        arm(t, &t->tm_retr, next, cb_retr, now);
    pthread_mutex_unlock(&s->lock);
    t_unref(t);   /* 释放在轮引用 */
}

static void cb_dead(uint64_t now, void *arg)
{
    sip_txn_t *t = (sip_txn_t *)arg;
    txn_mgr_t *m;
    if (!t) return;
    m = t->mgr;
    (void)now;
    switch (t->state) {
    case TXN_ICT_CALLING:    /* Timer B */
    case TXN_ICT_PROCEEDING: /* Timer B：1xx 不停 B（RFC3261 §17.1.1.2 B 是事务
                              * 绝对期限），无 final 时 B 在 PROCEEDING 触发。
                              * 2026-11-14 生产事故：此 case 缺失导致落
                              * default 不摘 hash → refs=1 永久持有 →
                              * sip_txn slab 20 槽全部泄漏、进程假死。 */
    case TXN_NICT_TRYING:    /* Timer F */
    case TXN_NICT_PROCEEDING:
    case TXN_IST_COMPLETED:  /* Timer H */
        /* TU 的 TIMEOUT 处理可能 call_destroy → txn_force_terminate 提前
         * 摘 hash 并释放 leg 槽位引用，使 refs 归零；若不在这里额外持一个
         * 引用，回调返回后写 t->state / t_remove_hash 就是 UAF。
         * 临时引用保证 TU 期间及其后的收尾操作都落在合法对象上。 */
        t_ref(t);
        if (t->tu)
            t->tu(t, NULL, TXN_EV_TIMEOUT, t->ud);
        __atomic_add_fetch(&m->tmo, 1, __ATOMIC_RELAXED);
        t->state = (t->kind == TXN_ICT) ? TXN_ICT_TERMINATED
                 : (t->kind == TXN_IST) ? TXN_IST_TERMINATED
                 : TXN_NICT_TERMINATED;
        t_remove_hash(t);
        t_unref(t);
        break;
    case TXN_IST_PROCEEDING:  /* BUG-1 兜底 Timer P 触发：IST 从未收到过 2xx+ */
    case TXN_NIST_TRYING:     /* BUG-1 兜底 Timer F 触发：NIST 从未收到过 2xx+ */
    case TXN_NIST_PROCEEDING: /* 兜底 Timer F 触发：NIST 只发过 1xx 无 final
                               *（1xx 不取消兜底 Timer F，见 txn_send_response）*/
        /* early return 场景（ACL deny / profile deny / 号码不存在等）。
         * 没有 server_respond 被调，所以没人 arm Timer H/J，
         * 我们在 TXN_NEW 时 arm 的 Timer P/F 就是最后的兜底。 */
        llog(LOG_DEBUG, "txn",
             "cb_dead: terminating orphan txn state=%d kind=%d refs=%ld",
             t->state, t->kind, t->refs);
        __atomic_add_fetch(&m->tmo, 1, __ATOMIC_RELAXED);
        /* P1-13：移除哈希前通知 TU —— 对象此刻仍存活，TU 可安全清理
         * 指向本事务的裸指针；通知后不再访问 t。 */
        if (t->tu)
            t->tu(t, NULL, TXN_EV_TERMINATED, t->ud);
        t_remove_hash(t);
        break;
    case TXN_ICT_COMPLETED: /* Timer D */
    case TXN_IST_CONFIRMED: /* Timer I */
    case TXN_NIST_COMPLETED: /* Timer J */
    case TXN_NICT_COMPLETED: /* Timer K */
        /* P1-13：同上 —— 回收前先让 TU 清空悬空指针 */
        if (t->tu)
            t->tu(t, NULL, TXN_EV_TERMINATED, t->ud);
        t_remove_hash(t);
        break;
    default:
        break;
    }
    t_unref(t);   /* 释放在轮引用 */
}

/* OBS 自埋点（REQ-OBS-001）：事务计数器 render，ud=txn_mgr；
 * 2026-09-27 A3 自 oam/obs_metrics.c 原样迁入，指标名保持不变。 */
static int r_txn(char *b, size_t cap, void *ud)
{
    txn_mgr_t *t = (txn_mgr_t *)ud;
    if (!t)
        return snprintf(b, cap, "nsbc_txn_active 0\n");
    return snprintf(b, cap,
                    "nsbc_txn_active %llu\n"
                    "nsbc_txn_retrans_in_total %llu\n"
                    "nsbc_txn_retrans_out_total %llu\n"
                    "nsbc_txn_timeouts_total %llu\n",
                    (unsigned long long)txn_mgr_active(t),
                    (unsigned long long)txn_mgr_retrans_in(t),
                    (unsigned long long)txn_mgr_retrans_out(t),
                    (unsigned long long)txn_mgr_timeouts(t));
}

/* ---- 生命周期 ---- */
int txn_mgr_create(const txn_mgr_cfg_t *cfg, txn_mgr_t **out)
{
    txn_mgr_t *m = calloc(1, sizeof(*m));
    if (!m)
        return NSBC_NOMEM;
    m->cfg = *cfg;
    for (int i = 0; i < TXN_SHARDS; ++i)
        pthread_mutex_init(&m->sh[i].lock, NULL);
    if (!m->cfg.slab) {
        int sl_cap = cfg->capacity > 0 ? cfg->capacity : 50000;
        /* Cap slab to 20000 — each txn ~500 bytes, 20K × 500B = ~10MB, safe */
        if (sl_cap > 20000) sl_cap = 20000;
        mem_slab_cfg_t sc = {
            "sip_txn", sizeof(struct sip_txn),
            sl_cap, 8,
            cfg->sig_arena, NULL, NULL};
        fprintf(stderr, "[txn] creating slab name=%s obj_size=%zu capacity=%d arena=%p\n",
                sc.name, sc.obj_size, sc.capacity, (void *)sc.arena);
        if (mem_slab_create(&sc, &m->slab_own) != NSBC_OK) {
            fprintf(stderr, "[txn] mem_slab_create FAILED name=%s capacity=%d obj_size=%zu\n",
                    sc.name, sc.capacity, sc.obj_size);
            free(m);
            return NSBC_NOMEM;
        }
        fprintf(stderr, "[txn] slab created slab_own=%p\n", (void *)m->slab_own);
        m->cfg.slab = m->slab_own;
    }
    metric_source_register("nsbc_txn", "SIP transaction counters", r_txn, m);
    *out = m;
    return NSBC_OK;
}

void txn_mgr_destroy(txn_mgr_t *m)
{
    /* 停机路径：清空残留（worker/timer 已停） */
    for (int i = 0; i < TXN_SHARDS; ++i) {
        for (int b = 0; b < TXN_BUCKETS; ++b) {
            nsbc_hnode_t *h = m->sh[i].buckets[b];
            while (h) {
                sip_txn_t *t = NSBC_CONTAINER_OF(h, sip_txn_t, link);
                h = h->next;
                tw_del(m->cfg.tw, &t->tm_retr);
                tw_del(m->cfg.tw, &t->tm_dead);
                if (t->req)
                    mem_arena_free(m->cfg.pkt_arena, t->req);
                if (t->resp)
                    mem_arena_free(m->cfg.pkt_arena, t->resp);
                if (t->req_stripped)
                    mem_arena_free(m->cfg.pkt_arena, t->req_stripped);
                if (t->resp_stripped)
                    mem_arena_free(m->cfg.pkt_arena, t->resp_stripped);
                mem_obj_release(t);
            }
        }
        pthread_mutex_destroy(&m->sh[i].lock);
    }
    if (m->slab_own)
        mem_slab_destroy(m->slab_own);
    free(m);
}

/* 装配期后置绑定（b2b 与 txn 互相依赖：txn 在 init 建、b2b 在 start 建，
 * 必须在 reactor 收包前调用一次）。 */
void txn_mgr_set_server_tu(txn_mgr_t *m, txn_tu_fn tu, void *ud)
{
    m->cfg.server_tu = tu;
    m->cfg.server_ud = ud;
}

static sip_txn_t *t_alloc(txn_mgr_t *m, txn_kind_t kind,
                          sip_method_t meth)
{
    sip_txn_t *t = mem_slab_alloc_direct(m->cfg.slab);
    if (!t)
        return NULL;
    memset(t, 0, sizeof(*t));
    nsbc_hnode_init(&t->link);
    tw_node_init(&t->tm_retr);
    tw_node_init(&t->tm_dead);
    t->kind = kind;
    t->method = meth;
    t->mgr = m;
    t->refs = 0; /* 入 hash +1；每个在轮定时器 +1 */
    t->magic = TXN_MAGIC; /* P1-2 */
    __atomic_add_fetch(&m->active, 1, __ATOMIC_RELAXED);
    return t;
}

static char *copy_buf(txn_mgr_t *m, const char *buf, size_t len)
{
    char *p = mem_arena_alloc(m->cfg.pkt_arena, len + 1);
    if (!p)
        return NULL;
    memcpy(p, buf, len);
    p[len] = '\0';
    return p;
}

sip_txn_t *txn_client_new(txn_mgr_t *m, txn_kind_t kind,
                          const char *branch, size_t blen,
                          sip_method_t method, const nsbc_sa_t *dst,
                          int reliable, const char *buf, size_t len,
                          txn_tu_fn tu, void *ud, uint64_t now_ms)
{
    if (blen == 0 || blen >= BRANCH_MAX || (kind != TXN_ICT &&
        kind != TXN_NICT))
        return NULL;
    sip_txn_t *t = t_alloc(m, kind, method);
    if (!t)
        return NULL;
    memcpy(t->branch, branch, blen);
    t->blen = blen;
    if (dst)
        t->peer = *dst;
    t->reliable = reliable;
    t->local_port = g_rx_local_port; /* 捕获当前本地发送端口 */
    t->tu = tu;
    t->ud = ud;
    t->req = copy_buf(m, buf, len);
    if (!t->req) {
        t->magic = 0;
        __atomic_sub_fetch(&m->active, 1, __ATOMIC_RELAXED);
        mem_obj_release(t);
        return NULL;
    }
    t->req_len = len;

    /* ★ P1-4 ZERO-MALLOC：预分配 topo_strip 输出缓冲区（和 req 同 arena）。
     * ★ P1-10 FIX: cap 从 len + 8 升到 len + 512。
     *   注释原说"cap = len + 8 足够"——错：topo_egress_strip_raw 做
     *   rewrite_contact 时，edge_name（新 host）可能比原始 Contact host 长，
     *   导致输出比输入大。len+8 不够 → 返回 NSBC_NOMEM → t_send() 降级透传
     *   原始包 → Via/Contact 里的内部 IP 泄露给攻击者。
     *   len + 512 绝对够用（edge_name 最长 256B + Contact/RR 头每行最多扩 200B）。
     *   t_send() 降级日志仍保留，但在正确配置下不应再触发。 */
    t->req_stripped_cap = len + 512;
    t->req_stripped = (char *)mem_arena_alloc(m->cfg.pkt_arena, t->req_stripped_cap);
    /* stripped 分配失败不致命 —— topo strip 降级跳过，req 正常发送 */
    if (!t->req_stripped) { t->req_stripped_cap = 0; }

    t->interval = m->cfg.t1_ms;
    t->state = (kind == TXN_ICT) ? TXN_ICT_CALLING : TXN_NICT_TRYING;

    uint64_t hash = txn_hash(t->branch, t->blen, method, kind);
    txn_shard_t *s = shard_for_hash(m, hash);
    pthread_mutex_lock(&s->lock);
    nsbc_hnode_t **bucket = bucket_for_hash(s, hash);
    t->link.next = *bucket;
    *bucket = &t->link;
    t_ref(t); /* hash 引用 */
    pthread_mutex_unlock(&s->lock);

    /* 首发 — 用 t->req 指针（已在 L510 copy 到 arena），让 t_send 内部的
     * buf == t->req 匹配成立，首次 strip 后缓存，重发直接复用 */
    t_send(t, t->req, t->req_len);
    if (!reliable) {
        arm(t, &t->tm_retr, m->cfg.t1_ms, cb_retr, now_ms); /* A/E */
    } else {
        tw_node_init(&t->tm_retr); /* 可靠传输无重传 */
    }
    arm(t, &t->tm_dead, 64u * m->cfg.t1_ms, cb_dead, now_ms); /* B/F */
    return t;
}

/* 取 top Via branch；返回长度，0 表示无/非 cookie（*cookie 置 0） */
static size_t via_branch(const sip_msg_t *msg, int *cookie)
{
    sip_hdr_t *v = sip_hdr_get(msg, SIP_H_VIA);
    if (!v || sip_hdr_parse_via(v) != NSBC_OK) {
        /* 尝试从原始 buf 手动提取 branch — 绕过 sip_parse value.len bug */
        const char *p = msg->buf;
        const char *end = msg->buf + msg->buflen;
        while (p && end && p < end - 4) {
            if ((p[0] == 'V' || p[0] == 'v') &&
                (p[1] == 'I' || p[1] == 'i') &&
                (p[2] == 'A' || p[2] == 'a') &&
                (p[3] == ':' || p[3] == ' ' || p[3] == '\t')) {
                const char *q = p + 4;
                while (q < end - 7) {
                    if (strncasecmp(q, "branch=", 7) == 0) {
                        q += 7;
                        const char *bs = q;
                        while (q < end && *q != ';' && *q != '\r' && *q != '\n' && *q != ' ')
                            q++;
                        size_t bl = q - bs;
                        if (bl >= 7 && bl < BRANCH_MAX) {
                            *cookie = (strncmp(bs, "z9hG4bK", 7) == 0);
                            return bl;
                        }
                        return 0;
                    }
                    q++;
                }
                return 0;
            }
            p++;
        }
        return 0;
    }
    sip_tok_t b = v->u.via.branch;
    if (!b.p || b.len < 7) {
        *cookie = 0;
        return 0;
    }
    *cookie = (strncmp(b.p, "z9hG4bK", 7) == 0);
    return b.len < BRANCH_MAX ? b.len : BRANCH_MAX - 1;
}

static sip_txn_t *find_locked(txn_shard_t *s, uint64_t hash,
                              const char *branch, size_t blen,
                              sip_method_t meth, txn_kind_t kind)
{
    nsbc_hnode_t **bucket = bucket_for_hash(s, hash);
    for (nsbc_hnode_t *h = *bucket; h; h = h->next) {
        sip_txn_t *t = NSBC_CONTAINER_OF(h, sip_txn_t, link);
        if (t->kind == kind &&
            t->method == meth && t->blen == blen &&
            !memcmp(t->branch, branch, blen))
            return t;
    }
    return NULL;
}

static int status_of(const sip_msg_t *m)
{
    return m->status;
}

/* 客户端响应处理（调用方持有 t 的临持引用，但不持分片锁） */
static void client_on_response(txn_mgr_t *m, sip_txn_t *t,
                               const sip_msg_t *msg, uint64_t now)
{
    int st = status_of(msg);
    int provisional = (st >= 100 && st < 200);
    uint64_t hash = txn_hash(t->branch, t->blen, t->method, t->kind);
    txn_shard_t *s = shard_for_hash(m, hash);
    pthread_mutex_lock(&s->lock);
    switch (t->state) {
    case TXN_ICT_CALLING:
        if (provisional) {
            t->state = TXN_ICT_PROCEEDING;
            if (tw_del(m->cfg.tw, &t->tm_retr))
                t_unref(t);
            /* B 定时器在 PROCEEDING 仍保留（RFC 语义上 B 仅 CALLING，
             * 但保留不影响正确性：2xx/终态会摘除） */
            pthread_mutex_unlock(&s->lock);
            if (t->tu)
                t->tu(t, msg, TXN_EV_PROVISIONAL, t->ud);
            return;
        }
        goto ict_final;
    case TXN_ICT_PROCEEDING:
        if (provisional) {
            pthread_mutex_unlock(&s->lock);
            if (t->tu)
                t->tu(t, msg, TXN_EV_PROVISIONAL, t->ud);
            return;
        }
    ict_final:
        /* 2xx 的逐跳重传吸收交给 dialog/B2BUA；非 2xx ACK 由 TU 构造。
         * 事务进入 TERMINATED 留 Timer D 吸收迟到/重传响应。 */
        t->state = TXN_ICT_COMPLETED;
        if (tw_del(m->cfg.tw, &t->tm_retr))
            t_unref(t);
        if (tw_del(m->cfg.tw, &t->tm_dead))
            t_unref(t);
        pthread_mutex_unlock(&s->lock);
        if (t->tu)
            t->tu(t, msg, TXN_EV_FINAL, t->ud);
        pthread_mutex_lock(&s->lock);
        int ict_unlinked = 0;
        if (!t->reliable) {
            arm(t, &t->tm_dead,
                m->cfg.timer_d_ms ? m->cfg.timer_d_ms : 32000, cb_dead,
                now);
        } else {
            ict_unlinked = t_unlink_locked(t, s, hash); /* TCP 无 D：立即摘 hash */
        }
        pthread_mutex_unlock(&s->lock);
        if (ict_unlinked)
            t_unref(t); /* hash 引用（仅本次摘链成功时释放） */
        break;
    case TXN_NICT_TRYING:
        if (provisional) {
            t->state = TXN_NICT_PROCEEDING;
            if (tw_del(m->cfg.tw, &t->tm_retr))
                t_unref(t); /* E 停；F 保留 */
            pthread_mutex_unlock(&s->lock);
            if (t->tu)
                t->tu(t, msg, TXN_EV_PROVISIONAL, t->ud);
            return;
        }
        goto nict_final;
    case TXN_NICT_PROCEEDING:
        if (provisional) {
            pthread_mutex_unlock(&s->lock);
            if (t->tu)
                t->tu(t, msg, TXN_EV_PROVISIONAL, t->ud);
            return;
        }
    nict_final:
        t->state = TXN_NICT_COMPLETED;
        if (tw_del(m->cfg.tw, &t->tm_retr))
            t_unref(t);
        if (tw_del(m->cfg.tw, &t->tm_dead))
            t_unref(t);
        pthread_mutex_unlock(&s->lock);
        if (t->tu)
            t->tu(t, msg, TXN_EV_FINAL, t->ud);
        pthread_mutex_lock(&s->lock);
        int nict_unlinked = 0;
        if (!t->reliable) {
            arm(t, &t->tm_dead, m->cfg.t4_ms, cb_dead, now); /* K */
        } else {
            nict_unlinked = t_unlink_locked(t, s, hash);
        }
        pthread_mutex_unlock(&s->lock);
        if (nict_unlinked)
            t_unref(t); /* hash 引用 */
        break;
    default:
        /* COMPLETED/TERMINATED 后的重传。RFC 3261 §17.1.1.2 ICT Accepted 态
         * （= 首 2xx 已到、Timer D 未到）要求把后续 2xx 重传继续上送 TU
         * 以重发 ACK；NICT 由 Timer J 重传终响应，TU 侧自行处理。 */
        if (t->kind == TXN_ICT && t->state >= TXN_ICT_COMPLETED &&
            msg && msg->status >= 200 && msg->status < 300) {
            pthread_mutex_unlock(&s->lock);
            if (t->tu)
                t->tu(t, msg, TXN_EV_2XX_RETRANS, t->ud);
        } else {
            pthread_mutex_unlock(&s->lock);
        }
        break;
    }
    (void)now;
}

int txn_client_input(txn_mgr_t *m, sip_msg_t *msg, const nsbc_sa_t *src,
                     int reliable, uint64_t now_ms)
{
    (void)src;
    (void)reliable;
    int cookie = 0;
    size_t blen = via_branch(msg, &cookie);
    if (!blen)
        return TXN_DROP;
    sip_hdr_t *cs = sip_hdr_get(msg, SIP_H_CSEQ);
    if (!cs || sip_hdr_parse_cseq(cs) != NSBC_OK)
        return TXN_DROP;
    char branch[BRANCH_MAX];
    /* 先尝试从 sip_parse 的 Via 取，不行就从 buf 手动搜 */
    sip_hdr_t *vh = sip_hdr_get(msg, SIP_H_VIA);
    int via_rc = vh ? sip_hdr_parse_via(vh) : NSBC_ERR;
    if (via_rc == NSBC_OK && vh->u.via.branch.p && vh->u.via.branch.len >= blen) {
        memcpy(branch, vh->u.via.branch.p, blen);
    } else {
        /* fallback: 从 buf 手动拷贝 branch */
        memset(branch, 0, sizeof(branch));
        const char *p = msg->buf;
        const char *end = msg->buf + msg->buflen;
        while (p && end && p < end - 4) {
            if ((p[0] == 'V' || p[0] == 'v') &&
                (p[1] == 'I' || p[1] == 'i') &&
                (p[2] == 'A' || p[2] == 'a') &&
                (p[3] == ':' || p[3] == ' ' || p[3] == '\t')) {
                const char *q = p + 4;
                while (q < end - 7) {
                    if (strncasecmp(q, "branch=", 7) == 0) {
                        q += 7;
                        size_t i = 0;
                        while (q + i < end && q[i] && q[i] != ';' && q[i] != '\r' && q[i] != '\n' && q[i] != ' ' && i < blen) {
                            branch[i] = q[i];
                            i++;
                        }
                        break;
                    }
                    q++;
                }
                break;
            }
            p++;
        }
    }
    /* INVITE 响应 → 匹配 ICT；非 INVITE (REGISTER/OPTIONS) → 匹配 NICT */
    txn_kind_t client_kind =
        (cs->u.cseq.method == SIP_M_INVITE) ? TXN_ICT : TXN_NICT;
    uint64_t hash =
        txn_hash(branch, blen, cs->u.cseq.method, client_kind);
    txn_shard_t *s = shard_for_hash(m, hash);
    pthread_mutex_lock(&s->lock);
    sip_txn_t *t = find_locked(s, hash, branch, blen, cs->u.cseq.method,
                               client_kind);
    if (t)
        t_ref(t);
    pthread_mutex_unlock(&s->lock);
    if (!t)
        return TXN_DROP;
    client_on_response(m, t, msg, now_ms);
    t_unref(t);
    return NSBC_OK;
}

/* 服务端新事务创建（持分片锁调用，返回后已在表中） */
static sip_txn_t *server_create_locked(txn_mgr_t *m, sip_msg_t *msg,
                                       const char *branch, size_t blen,
                                       const nsbc_sa_t *src, int reliable,
                                       txn_kind_t kind, uint64_t hash)
{
    sip_txn_t *t = t_alloc(m, kind, msg->method);
    if (!t) {
        llog(LOG_WARN, "txn", "server_create: t_alloc FAILED slab=%p kind=%d method=%d",
             m->cfg.slab, kind, msg->method);
        return NULL;
    }
    memcpy(t->branch, branch, blen);
    t->blen = blen;
    t->peer = *src;
    t->reliable = reliable;
    t->state = (kind == TXN_IST) ? TXN_IST_PROCEEDING
                                 : TXN_NIST_TRYING;
    t->tu = NULL;
    t->req = copy_buf(m, msg->buf, msg->buflen);
    if (!t->req) {
        llog(LOG_WARN, "txn", "server_create: copy_buf FAILED pkt_arena=%p buflen=%zu",
             m->cfg.pkt_arena, msg->buflen);
        t->magic = 0;
        __atomic_sub_fetch(&m->active, 1, __ATOMIC_RELAXED);
        mem_obj_release(t);
        return NULL;
    }
    t->req_len = msg->buflen;
    txn_shard_t *s = shard_for_hash(m, hash);
    nsbc_hnode_t **bucket = bucket_for_hash(s, hash);
    t->link.next = *bucket;
    *bucket = &t->link;
    t_ref(t); /* hash */
    return t;
}

int txn_server_input(txn_mgr_t *m, sip_msg_t *msg, const nsbc_sa_t *src,
                     int reliable, uint64_t now_ms)
{
    (void)now_ms;
    int cookie = 0;
    size_t blen = via_branch(msg, &cookie);
    if (!blen || !cookie)
        return TXN_STATELESS;

    char branch[BRANCH_MAX];
    {
        sip_hdr_t *vh = sip_hdr_get(msg, SIP_H_VIA);
        sip_tok_t b = vh ? vh->u.via.branch : (sip_tok_t){0};
        /* 防御：sip_hdr_parse_via 可能失败（branch.p==NULL），via_branch 走了 buf 手动路径返回 blen */
        if (b.p && b.len >= blen) {
            memcpy(branch, b.p, blen);
        } else {
            /* fallback: 从 buf 手动拷贝 branch */
            memset(branch, 0, sizeof(branch));
            const char *p = msg->buf;
            const char *end = msg->buf + msg->buflen;
            while (p && end && p < end - 4) {
                if ((p[0] == 'V' || p[0] == 'v') &&
                    (p[1] == 'I' || p[1] == 'i') &&
                    (p[2] == 'A' || p[2] == 'a') &&
                    (p[3] == ':' || p[3] == ' ' || p[3] == '\t')) {
                    const char *q = p + 4;
                    while (q < end - 7) {
                        if (strncasecmp(q, "branch=", 7) == 0) {
                            q += 7;
                            size_t i = 0;
                            while (q + i < end && q[i] && q[i] != ';' && q[i] != '\r' &&
                                   q[i] != '\n' && q[i] != ' ' && i < blen) {
                                branch[i] = q[i];
                                i++;
                            }
                            break;
                        }
                        q++;
                    }
                    break;
                }
                p++;
            }
        }
    }
    /* ACK 按 RFC3261 §17.2.3 匹配到同 branch 的 IST（INVITE 键 + IST kind） */
    sip_method_t key_meth =
        (msg->method == SIP_M_ACK) ? SIP_M_INVITE : msg->method;
    /* server 侧 kind：INVITE/ACK→IST，非 INVITE→NIST */
    txn_kind_t server_kind =
        (key_meth == SIP_M_INVITE) ? TXN_IST : TXN_NIST;
    uint64_t hash = txn_hash(branch, blen, key_meth, server_kind);
    txn_shard_t *s = shard_for_hash(m, hash);
    pthread_mutex_lock(&s->lock);
    sip_txn_t *t = find_locked(s, hash, branch, blen, key_meth, server_kind);
    if (t)
        t_ref(t);
    if (!t) {
        if (msg->method == SIP_M_ACK) {
            /* 无对应 INVITE 事务：交由 TU 对话层（2xx 重传吸收在对话核心） */
            pthread_mutex_unlock(&s->lock);
            return TXN_STATELESS;
        }
        txn_kind_t kind =
            (msg->method == SIP_M_INVITE) ? TXN_IST : TXN_NIST;
        t = server_create_locked(m, msg, branch, blen, src, reliable, kind,
                                 hash);
        if (t) {
            t_ref(t); /* 临持给锁外 TU 回调 */
            /* 兜底 Timer：IST/NIST txn 创建后如果后续没走到 server_respond(status>=200)
             * （ACL drop / profile deny / 号码不存在 / b2bua early return 等），
             * tm_dead 永远不会被 arm，导致 refs=hash(1) 永不释放 → slab 泄漏！
             * 先 arm tm_dead 兜底：IST 用 Timer P (64*T2=256s)，NIST 用 Timer F (64*T1=32s)。
             * 后续 server_respond(status>=200) arm Timer H/I/J/K 之前先 tw_del 取消兜底。 */
            uint32_t dead_ms;
            if (kind == TXN_IST)
                dead_ms = 64u * m->cfg.t2_ms;     /* Timer P: 256s 默认 */
            else
                dead_ms = 64u * m->cfg.t1_ms;     /* Timer F: 32s 默认 */
            arm(t, &t->tm_dead, dead_ms, cb_dead, now_ms);
        }
        pthread_mutex_unlock(&s->lock);
        if (!t)
            return NSBC_NOMEM;
        if (m->cfg.server_tu)
            m->cfg.server_tu(t, msg, TXN_EV_NEW_REQUEST, m->cfg.server_ud);
        t_unref(t); /* 临持 */
        return TXN_NEW;
    }
    pthread_mutex_unlock(&s->lock);

    /* 命中既有事务：重传 / ACK 吸收 */
    pthread_mutex_lock(&s->lock);
    if (msg->method == SIP_M_ACK && t->kind == TXN_IST) {
        if (t->state == TXN_IST_COMPLETED) {
            t->state = TXN_IST_CONFIRMED;
            if (tw_del(m->cfg.tw, &t->tm_retr))
                t_unref(t); /* G */
            if (tw_del(m->cfg.tw, &t->tm_dead))
                t_unref(t); /* H */
            pthread_mutex_unlock(&s->lock);
            if (m->cfg.server_tu)
                m->cfg.server_tu(t, msg, TXN_EV_ACK, m->cfg.server_ud);
            pthread_mutex_lock(&s->lock);
            int ack_unlinked = 0;
            if (!t->reliable)
                arm(t, &t->tm_dead, m->cfg.t4_ms, cb_dead, now_ms); /* I */
            else
                ack_unlinked = t_unlink_locked(t, s, hash);
            __atomic_add_fetch(&m->rin, 1, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&s->lock);
            if (ack_unlinked)
                t_unref(t); /* hash 引用（仅本次摘链时释放） */
        } else {
            /* PROCEEDING 中收到 ACK（对非 2xx 的 ACK 不应到 IST） */
            pthread_mutex_unlock(&s->lock);
        }
    } else if (t->resp) {
        /* 请求重传：重发最近响应。
         * 对 REGISTER 不再放行 TU —— 以前 registrar 绕过 txn 直接 sip_tr_send
         * 导致 t->resp 永远 NULL，auth challenge retry 只能靠 branch 复用命中。
         * 现在 registrar 走 txn_send_response，401/200 都会让 NIST 进入 COMPLETED，
         * 后续同 branch 包一律视为重传，重放 resp。client 侧 outreg 每次 auth retry
         * 都新建 txn（新 branch），走正常 NEW 路径。
         *
         * NIST COMPLETED 后不再 replay：
         * sipp 收到 200 OK → 匹配 scenario → 进入 Pause。
         * UDP retrans timer 之前已触发 → retrans 包在路上 → 服务器 replay →
         * Paused call 收到第二个 200 OK → Unexpected-Msg 爆炸。
         * 根因是 sipp scenario 固定用 <recv response="200"/>，
         * 只接受一次 200 OK，replay 来的就是 Unexpected。
         *
         * 内网 UDP 压测几乎无丢包（InErrors=0），replay 无意义。
         * 生产如果真要应对丢包，应靠 UDS 应用层可靠性，不靠 txn 重放。
         * RFC 3261 §17.1.1 也没强制 NIST 重传响应。 */
        /* ★ P1-1 FIX: RFC 3261 §17.2.2 要求所有 NIST（含 BYE）在 COMPLETED 态
         * 收到同事务重传时均应重放终响应直到 Timer J 到期，避免 UDP 丢包导致呼叫挂不断。 */
        t_send(t, t->resp, t->resp_len);
        __atomic_add_fetch(&m->rin, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&m->rout, 1, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&s->lock);
    } else {
        /* 尚无响应可重发：说明 registrar 还在处理中，吸收重传，避免重复 TU */
        __atomic_add_fetch(&m->rin, 1, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&s->lock);
    }
    t_unref(t);
    return NSBC_OK;
}

int txn_ist_absorb_ack(sip_txn_t *t, uint64_t now_ms)
{
    if (!t || t->magic != TXN_MAGIC) return 0;
    txn_ref(t); /* 防调用方只持 leg 裸指针时并发摘表释放 */
    txn_mgr_t *m = t->mgr;
    txn_shard_t *s = shard_for(m, t->branch, t->blen, t->method, t->kind);
    uint64_t hash = txn_hash(t->branch, t->blen, t->method, t->kind);
    pthread_mutex_lock(&s->lock);
    if (t->dead || t->kind != TXN_IST || t->state != TXN_IST_COMPLETED) {
        int st = t->state;
        pthread_mutex_unlock(&s->lock);
        llog(LOG_WARN, "txn",
             "absorb_ack: skip (kind=%d want=IST state=%d want=COMPLETED)",
             t->kind, st);
        txn_unref(t);
        return 0;
    }
    t->state = TXN_IST_CONFIRMED;
    int g_del = tw_del(m->cfg.tw, &t->tm_retr);
    int h_del = tw_del(m->cfg.tw, &t->tm_dead);
    llog(LOG_DEBUG, "txn",
         "absorb_ack: OK, disarm Timer G=%d H=%d branch=%.*s",
         g_del, h_del, (int)t->blen, t->branch);
    int unlinked = t->reliable ? t_unlink_locked(t, s, hash) : 0;
    pthread_mutex_unlock(&s->lock);
    if (g_del)
        t_unref(t); /* G */
    if (h_del)
        t_unref(t); /* H */
    if (unlinked)
        t_unref(t); /* hash（可靠传输 Timer I=0 立即摘表） */
    if (!t->reliable)
        arm(t, &t->tm_dead, m->cfg.t4_ms, cb_dead, now_ms); /* I */
    txn_unref(t);
    return 1;
}

/* 公共 API：强制解除 IST 的 Timer H/G。
 * 场景：ACK 因 branch 不同（RFC 合规）被 txn_server_input 返回
 * TXN_STATELESS，对话层调用 txn_ist_absorb_ack 但可能因状态检查
 * 失败（竞态）返回 0 —— 调用方必须再调本函数确保 Timer H 被解除，
 * 否则 32 秒后 Timer H 触发 TXN_EV_TIMEOUT → 发送 BYE 挂断。 */
void txn_ist_force_disarm_h(sip_txn_t *t)
{
    if (!t || t->magic != TXN_MAGIC) return;
    txn_ref(t);
    txn_mgr_t *m = t->mgr;
    txn_shard_t *s = shard_for(m, t->branch, t->blen, t->method, t->kind);
    pthread_mutex_lock(&s->lock);
    int g_del = tw_del(m->cfg.tw, &t->tm_retr);
    int h_del = tw_del(m->cfg.tw, &t->tm_dead);
    if (t->kind == TXN_IST && t->state == TXN_IST_COMPLETED)
        t->state = TXN_IST_CONFIRMED;
    int st = t->state;
    /* 若已无定时器覆盖（CONFIRMED 态 G/H 均被摘，或原本就已摘）且事务
     * 还在 hash 中：可靠传输立即摘表，非可靠传输挂 Timer I 兜底回收，
     * 避免只删定时器不摘表也不挂 Timer I 导致 IST 永久滞留 slab。 */
    int need_remove = (!t->reliable && st == TXN_IST_CONFIRMED) ? 0 :
                      (t->reliable && !t->dead && st == TXN_IST_CONFIRMED);
    size_t bl = t->blen;
    char br[BRANCH_MAX];
    size_t cbl = bl < sizeof(br) - 1 ? bl : sizeof(br) - 1;
    memcpy(br, t->branch, cbl);
    br[cbl] = '\0';
    pthread_mutex_unlock(&s->lock);
    llog(LOG_DEBUG, "txn",
         "ist_force_disarm_h: disarm G=%d H=%d state=%d branch=%.*s",
         g_del, h_del, st, (int)cbl, br);
    if (g_del) t_unref(t);
    if (h_del) t_unref(t);
    if (need_remove)
        t_remove_hash(t);
    else if (st == TXN_IST_CONFIRMED && !t->reliable)
        arm(t, &t->tm_dead, m->cfg.t4_ms, cb_dead, nsbc_now_ms());
    txn_unref(t);
}

int txn_send_response(sip_txn_t *t, const char *buf, size_t len,
                      uint64_t now_ms)
{
    if (!t || !t->mgr || !buf || len == 0)
        return NSBC_INVAL;
    /* 服务端发响应接口只服务 IST（INVITE 服务端）与 NIST（非 INVITE 服务端，
     * 如 REGISTER）；客户端事务 ICT/NICT 混入会把响应错发给对端并破坏其状态机。 */
    if (t->kind != TXN_IST && t->kind != TXN_NIST)
        return NSBC_INVAL;
    txn_mgr_t *m = t->mgr;
    /* 解析状态码："SIP/2.0 NNN ..." */
    int status = 0;
    if (len > 12 && !strncmp(buf, "SIP/2.0 ", 8))
        status = atoi(buf + 8);
    if (status < 100)
        return NSBC_PROTO;

    uint64_t hash = txn_hash(t->branch, t->blen, t->method, t->kind);
    txn_shard_t *s = shard_for_hash(m, hash);
    pthread_mutex_lock(&s->lock);
    if (t->dead) {
        /* 已摘表事务不再回响应/重改状态机，防止重复释放 hash 引用 */
        pthread_mutex_unlock(&s->lock);
        return NSBC_ERR;
    }
    char *nb = copy_buf(m, buf, len);
    if (nb) {
        if (t->resp) {
            mem_arena_free(m->cfg.pkt_arena, t->resp);
            if (t->resp_stripped)
                mem_arena_free(m->cfg.pkt_arena, t->resp_stripped);
            t->resp_stripped = NULL;
            t->resp_stripped_len = 0;
            t->resp_stripped_cap = 0;
            t->resp_stripped_done = 0;
        }
        t->resp = nb;
        t->resp_len = len;

        /* ★ P1-4 ZERO-MALLOC: 给新 resp 预分配 topo_strip 输出 buffer
         * ★ P1-10 FIX: 同样升到 len + 512（理由同上） */
        t->resp_stripped_cap = len + 512;
        t->resp_stripped = (char *)mem_arena_alloc(m->cfg.pkt_arena, t->resp_stripped_cap);
        if (!t->resp_stripped) { t->resp_stripped_cap = 0; }
    }
    /* ★ P1-4: 用 t->resp 指针（已 copy 到 arena），让 t_send 内部匹配并缓存 strip 结果 */
    if (t->resp)
        t_send(t, t->resp, t->resp_len);
    else
        t_send(t, buf, len);  /* copy_buf 失败，兜底直接用原始 buf（不缓存）*/

    if (t->kind == TXN_IST) {
        if (status >= 200 && t->state == TXN_IST_PROCEEDING) {
            t->state = TXN_IST_COMPLETED;
            t->interval = m->cfg.t1_ms;
            /* 取消 TXN_NEW 时 arm 的兜底 Timer P，然后 arm 正常 Timer H */
            if (tw_del(m->cfg.tw, &t->tm_dead))
                t_unref(t); /* 抵消 arm 时的 ref */
            if (!t->reliable) {
                arm(t, &t->tm_retr, m->cfg.t1_ms, cb_retr, now_ms); /* G */
            }
            arm(t, &t->tm_dead, 64u * m->cfg.t1_ms, cb_dead, now_ms); /* H */
        }
        /* 1xx：留 PROCEEDING，兜底 Timer P 继续 tick；重传由请求重放触发 */
    } else { /* NIST */
        int nist_unlinked = 0;
        if (status < 200) {
            t->state = TXN_NIST_PROCEEDING;
        } else if (t->state != TXN_NIST_COMPLETED) {
            t->state = TXN_NIST_COMPLETED;
            /* 取消 TXN_NEW 时 arm 的兜底 Timer F，然后 arm 正常 Timer J */
            if (tw_del(m->cfg.tw, &t->tm_dead))
                t_unref(t); /* 抵消 arm 时的 ref */
            if (!t->reliable) {
                /* ★ P1-1 FIX: Timer J 改回 RFC3261 64×T1。之前硬编码 2s
                 * 是为了 REGISTER/SUBSCRIBE 等 NIST 快速释放 slab，但违反 RFC。
                 * NIST 无 INVITE 的 32s 长事务：若真有客户端因丢包没收到终响应，
                 * 2s Timer J 到期后事务就摘表了，客户端重传时匹配不到 branch。
                 * 用 cfg.t1_ms 让配置驱动——默认 t1=500ms → 32s，合理。 */
                arm(t, &t->tm_dead, 64u * m->cfg.t1_ms, cb_dead, now_ms); /* J: 64×T1 */
            } else {
                nist_unlinked = t_unlink_locked(t, s, hash);
            }
        }
        pthread_mutex_unlock(&s->lock);
        if (nist_unlinked)
            t_unref(t); /* TCP 终态摘表：hash 引用 */
        return NSBC_OK;
    }
    pthread_mutex_unlock(&s->lock);
    return NSBC_OK;
}

const char *txn_first_request(const sip_txn_t *t, size_t *len)
{
    if (len)
        *len = t->req_len;
    return t->req;
}
txn_state_t txn_state(const sip_txn_t *t) { return t->state; }
txn_kind_t txn_kind(const sip_txn_t *t) { return t->kind; }
sip_method_t txn_method(const sip_txn_t *t)
{
    return t ? t->method : SIP_M_UNKNOWN;
}
const nsbc_sa_t *txn_peer(const sip_txn_t *t) { return &t->peer; }
uint16_t txn_local_port(const sip_txn_t *t) { return t ? t->local_port : 0; }
void *txn_ud(const sip_txn_t *t) { return t ? t->ud : NULL; }
void txn_set_ud(sip_txn_t *t, void *ud)
{
    /* P1-2：已回收事务（magic 清零/复用中）不再接受写入，
     * 避免 call_destroy 的 detach_txn 清掉另一通呼叫的 ud。 */
    if (t && t->magic == TXN_MAGIC)
        t->ud = ud;
}
void txn_set_tu(sip_txn_t *t, txn_tu_fn tu) { t->tu = tu; }

const char *txn_state_name(txn_state_t s)
{
    switch (s) {
    case TXN_ICT_CALLING: return "ICT_CALLING";
    case TXN_ICT_PROCEEDING: return "ICT_PROCEEDING";
    case TXN_ICT_COMPLETED: return "ICT_COMPLETED";
    case TXN_ICT_TERMINATED: return "ICT_TERMINATED";
    case TXN_NICT_TRYING: return "NICT_TRYING";
    case TXN_NICT_PROCEEDING: return "NICT_PROCEEDING";
    case TXN_NICT_COMPLETED: return "NICT_COMPLETED";
    case TXN_NICT_TERMINATED: return "NICT_TERMINATED";
    case TXN_IST_PROCEEDING: return "IST_PROCEEDING";
    case TXN_IST_COMPLETED: return "IST_COMPLETED";
    case TXN_IST_CONFIRMED: return "IST_CONFIRMED";
    case TXN_IST_TERMINATED: return "IST_TERMINATED";
    case TXN_NIST_TRYING: return "NIST_TRYING";
    case TXN_NIST_PROCEEDING: return "NIST_PROCEEDING";
    case TXN_NIST_COMPLETED: return "NIST_COMPLETED";
    case TXN_NIST_TERMINATED: return "NIST_TERMINATED";
    default: return "NONE";
    }
}

/* BYE→200 OK 后主动 teardown txn，不等 Timer H/B/F 自然超时。
 * 幂等：t_remove_hash 内部已检查 t->dead，多次调用安全。 */
void txn_force_terminate(sip_txn_t *t)
{
    /* P1-2：magic 校验——调用方（detach_txn）可能持有已回收事务的裸指针 */
    if (!t || t->magic != TXN_MAGIC || t->dead)
        return;
    txn_ref(t);
    /* 跳过 cb_dead 的 TU 回调（call 已销毁，不需要再通知），
     * 在分片锁内原子完成置 TERMINATED + 摘表 + 定时器解除 + hash 引用释放，
     * 避免无锁写 t->state 与状态机并发交错。
     * NIST 发送最终响应后客户端不会发 ACK，立即释放 slab 槽避免高并发撑爆。 */
    txn_mgr_t *m = t->mgr;
    uint64_t hash = txn_hash(t->branch, t->blen, t->method, t->kind);
    txn_shard_t *s = shard_for_hash(m, hash);
    int unlinked = 0;
    pthread_mutex_lock(&s->lock);
    if (!t->dead) {
        switch (t->kind) {
        case TXN_ICT:  t->state = TXN_ICT_TERMINATED;  break;
        case TXN_IST:  t->state = TXN_IST_TERMINATED;  break;
        case TXN_NIST: t->state = TXN_NIST_TERMINATED; break;
        case TXN_NICT: t->state = TXN_NICT_TERMINATED; break;
        default: break;
        }
        unlinked = t_unlink_locked(t, s, hash);
        if (unlinked) {
            if (tw_del(m->cfg.tw, &t->tm_retr))
                t_unref(t);
            if (tw_del(m->cfg.tw, &t->tm_dead))
                t_unref(t);
        }
    }
    pthread_mutex_unlock(&s->lock);
    if (unlinked)
        t_unref(t); /* hash 引用 */
    txn_unref(t);
}

uint64_t txn_mgr_active(txn_mgr_t *m)
{
    return __atomic_load_n(&m->active, __ATOMIC_RELAXED);
}
uint64_t txn_mgr_retrans_in(txn_mgr_t *m)
{
    return __atomic_load_n(&m->rin, __ATOMIC_RELAXED);
}
uint64_t txn_mgr_retrans_out(txn_mgr_t *m)
{
    return __atomic_load_n(&m->rout, __ATOMIC_RELAXED);
}
uint64_t txn_mgr_timeouts(txn_mgr_t *m)
{
    return __atomic_load_n(&m->tmo, __ATOMIC_RELAXED);
}
uint64_t txn_mgr_capacity(txn_mgr_t *m)
{
    if (!m || !m->cfg.slab) return 0;
    return (uint64_t)mem_slab_capacity(m->cfg.slab);
}
double txn_mgr_usage(txn_mgr_t *m)
{
    uint64_t cap = txn_mgr_capacity(m);
    if (cap == 0) return 0.0;
    uint64_t active = __atomic_load_n(&m->active, __ATOMIC_RELAXED);
    return (double)active / (double)cap;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
