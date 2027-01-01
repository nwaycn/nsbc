/* 分机/中继对象与凭证库（第 5 章，P0 凭证回调；对象策略 P1 展开）
 *
 * P0 范围：
 * - 内存分机表（user → 预计算 HA1），作为 registrar Digest 校验的
 *   digest_ha1_fn 唯一数据源（明文密码不入事务层）；
 * - 中继对象（鉴权外呼/IP 白名单/CODEC 策略）P1 由配置/DB 加载。
 * 表用分片互斥；容量固定，关键注册路径不 malloc（HA1 为定长内联）。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "app_ctx.h"
#include "cfg.h"
#include "endpoints.h"
#include "location_db.h"
#include "log.h"
#include "module.h"
#include "nsbc_atomic.h"
#include "uDS_client.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <cjson/cJSON.h>

#define EP_SHARDS 64
/* EP_USER_MAX / EP_HA1_LEN / EP_CLIP_MAX / ep_ext_t 已在 endpoints.h 定义 */
#define EP_BUCKET_CAP 4096

typedef struct {
    pthread_mutex_t lock;
    ep_ext_t *head;
    int count;
} ep_shard_t;

typedef struct {
    ep_shard_t sh[EP_SHARDS];
} ep_store_t;

static ep_store_t *g_ep;

/* dbmode=0 标志：reload_extensions 至少成功过一次 → L1 热了 */
nsbc_atomic_t g_ep_loaded;

static unsigned hash_user(const char *s, size_t n)
{
    unsigned h = 2166136261u;
    for (size_t i = 0; i < n; ++i) {
        h ^= (unsigned char)s[i];
        h *= 16777619u;
    }
    return h;
}

/* === 退休隔离链表（copy-on-replace + 延迟释放） ===
 * ep_lookup 返回内部只读指针且调用方在锁外解引用；ep_ext_t 字段全部内联无堆指针，
 * 因此旧节点只要不被原地改写且 ≥60s 内不 free，旧读者读到的就始终是完整一致的旧版本。 */
#define EP_RETIRE_GRACE_MS 60000ULL

typedef struct ep_retired {
    ep_ext_t *node;
    uint64_t  retire_ms;
    struct ep_retired *next;
} ep_retired_t;

static ep_retired_t     *g_retire_head = NULL;
static pthread_mutex_t   g_retire_mu = PTHREAD_MUTEX_INITIALIZER;

/* 把链上的 ep_ext_t 节点（各节点 next 视为链指针）挂入退休表，并顺手清理已到期条目。
 * 若包装节点 malloc 失败，宁可暂留内存（O(n) 极小泄漏）也绝不立即 free 旧节点造成 UAF。 */
static void ep_retire_nodes(ep_ext_t *head)
{
    if (!head) return;

    uint64_t now = nsbc_now_ms();
    ep_retired_t *new_batch = NULL;
    for (ep_ext_t *x = head; x; ) {
        ep_ext_t *next = x->next;
        x->next = NULL;   /* 断开旧链，绝不随退休释放误伤在表新节点 */
        ep_retired_t *rn = (ep_retired_t *)malloc(sizeof(*rn));
        if (rn) {
            rn->node = x;
            rn->retire_ms = now;
            rn->next = new_batch;
            new_batch = rn;
        } else {
            /* OOM：把 x 放到一个永不被释放的单节点包装链之外不安全，尝试 malloc 一次再失败则泄漏保护 */
            llog(LOG_ERR, "ep", "retire wrapper OOM — keep node %s in memory (no free)", x->user);
        }
        x = next;
    }

    ep_retired_t *to_free = NULL;
    pthread_mutex_lock(&g_retire_mu);
    if (new_batch) {
        ep_retired_t *tail = new_batch;
        while (tail->next) tail = tail->next;
        tail->next = g_retire_head;
        g_retire_head = new_batch;
    }
    ep_retired_t **pp = &g_retire_head;
    while (*pp) {
        ep_retired_t *rn = *pp;
        if (now - rn->retire_ms >= EP_RETIRE_GRACE_MS) {
            *pp = rn->next;
            rn->next = to_free;
            to_free = rn;
        } else {
            pp = &rn->next;
        }
    }
    pthread_mutex_unlock(&g_retire_mu);

    while (to_free) {
        ep_retired_t *n = to_free->next;
        free(to_free->node);
        free(to_free);
        to_free = n;
    }
}

static void ep_retire_sweep_expired(void)
{
    uint64_t now = nsbc_now_ms();
    ep_retired_t *to_free = NULL;

    pthread_mutex_lock(&g_retire_mu);
    ep_retired_t **pp = &g_retire_head;
    while (*pp) {
        ep_retired_t *rn = *pp;
        if (now - rn->retire_ms >= EP_RETIRE_GRACE_MS) {
            *pp = rn->next;
            rn->next = to_free;
            to_free = rn;
        } else {
            pp = &rn->next;
        }
    }
    pthread_mutex_unlock(&g_retire_mu);

    while (to_free) {
        ep_retired_t *n = to_free->next;
        free(to_free->node);
        free(to_free);
        to_free = n;
    }
}

/* shard 内插入/更新一条完整分机记录（user+realm 双键相同则 COW 替换整条链节点） */
static int ep_ext_insert(ep_store_t *e, const ep_ext_t *ne)
{
    /* 先分配新节点：分配失败直接返回错误，旧表/旧节点完全不动 */
    ep_ext_t *nx = (ep_ext_t *)calloc(1, sizeof(*nx));
    if (!nx) return NSBC_NOMEM;
    *nx = *ne;
    nx->used = 1;
    nx->next = NULL;

    unsigned si = hash_user(ne->user, strlen(ne->user)) & (EP_SHARDS - 1);
    ep_shard_t *s = &e->sh[si];
    ep_ext_t *replaced = NULL;

    pthread_mutex_lock(&s->lock);
    ep_ext_t *prev = NULL;
    for (ep_ext_t *x = s->head; x; prev = x, x = x->next) {
        if (strcmp(x->user, ne->user) == 0 &&
            strcmp(x->realm, ne->realm) == 0) {
            /* 原子替换链指针；count 不变；旧节点 x 不释放，交退休表延迟回收 */
            nx->next = x->next;
            if (prev) prev->next = nx;
            else      s->head = nx;
            x->next = NULL;
            replaced = x;
            break;
        }
    }
    if (!replaced) {
        if (s->count >= EP_BUCKET_CAP) {
            pthread_mutex_unlock(&s->lock);
            free(nx);
            return NSBC_NOSPC;
        }
        nx->next = s->head;
        s->head = nx;
        ++s->count;
    }
    pthread_mutex_unlock(&s->lock);

    if (replaced) ep_retire_nodes(replaced);
    else          ep_retire_sweep_expired();
    return NSBC_OK;
}

/* === 外部分机查询（REQ-PBX-EXT-EXT-001） ===
 * signaling.c resolve_cb / queue 振铃时查 ext_type / trunk_name / external_number。
 * 返回内部内存对象指针（只读；reload 后旧指针悬空但调用方同步单次使用安全）。 */
const struct ep_ext *ep_lookup(const char *user, const char *realm)
{
    if (!g_ep || !user || !user[0]) return NULL;
    const char *rlm = (realm && realm[0]) ? realm : "nsbc.local";
    unsigned si = hash_user(user, strlen(user)) & (EP_SHARDS - 1);
    ep_shard_t *s = &g_ep->sh[si];
    pthread_mutex_lock(&s->lock);
    for (ep_ext_t *x = s->head; x; x = x->next) {
        if (x->neg) continue;
        if (strcmp(x->user, user) != 0) continue;
        /* Phase 2 多租户：realm 强制精确匹配，不再允许空串通配。
         * 以前 x->realm[0]=='\0' 时跳过匹配，导致任何 realm 的 SIP
         * 注册都能命中 DB 分机 → 跨租户认证绕过漏洞。
         * DB 中 realm 为空串的分机只能匹配 rlm 也为空串的请求
         * （registrar 会把空 realm 归一化到 cfg.realm）。 */
        if (strcmp(x->realm, rlm) != 0) continue;
        pthread_mutex_unlock(&s->lock);
        return x;
    }
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

/* 供配置/DB 层（P1）登记分机：ha1hex 为 32 字符 MD5 HEX */
int ep_extension_add(ep_store_t *e, const char *user, const char *ha1hex)
{
    if (strlen(user) == 0 || strlen(user) >= EP_USER_MAX ||
        strlen(ha1hex) != EP_HA1_LEN)
        return NSBC_INVAL;
    ep_ext_t ne;
    memset(&ne, 0, sizeof(ne));
    snprintf(ne.user, sizeof(ne.user), "%s", user);
    memcpy(ne.ha1, ha1hex, EP_HA1_LEN);
    ne.ha1[EP_HA1_LEN] = '\0';
    snprintf(ne.realm, sizeof(ne.realm), "nsbc.local"); /* 预加载归入默认域，不作空 realm 通配 */
    return ep_ext_insert(e, &ne);
}

/* Web 侧 bool_i64 序列化：enabled/clir 等布尔字段输出 1/0 数字
 * （也接受原生 true/false）；既非 bool 也非 number 时返回 def */
static int json_truthy(const cJSON *j, int def)
{
    if (!j)
        return def;
    if (cJSON_IsBool(j))
        return cJSON_IsTrue(j) ? 1 : 0;
    if (cJSON_IsNumber(j))
        return j->valueint != 0;
    return def;
}

/* digest_ha1_fn 实现（经 ctx 间接登记，见 sig_init）。
 * 返回 thread-local 拷贝而非节点内指针：锁内 memcpy，解锁后调用方
 * （digest_verify）使用的生命周期仅到本线程下一次 lookup——
 * reload 整链销毁后旧指针会悬空，必须值返回。
 *
 * 三级查找（REQ-DATA-SVC-003 混合式兜底）：
 *   L1 内存表（Web 全量推送 + 本回调回填；含负缓存 TTL 判断）
 *   L2 UDS 实时查询 Web DB（uds_request，g_ep_uds_timeout_ms 超时；
 *      uds 线程未起/断链立即失败，不阻塞注册路径）
 *   L3 结果回填内存表（正=完整条目；负=neg+TTL 抑制重复查询） */
static __thread char tls_ha1[EP_HA1_LEN + 1];

/* 默认值（cfg 未配置时用这些） */
#define EP_DEF_UDS_TIMEOUT_MS    50   /* L2 查询超时（阻塞 reactor 的容忍上限） */
#define EP_DEF_NEG_TTL_MS     10000   /* not_found/disabled 负缓存 TTL（仅业务确认不存在才写） */
#define EP_DEF_HA1_POS_TTL_MS 3600000  /* 正缓存 TTL = 1h（密码改了最多 1h 内生效；
                                          * 太短（旧 300s=5min）导致每 5min 必走一次 UDS 查询） */

/* 运行时值 — ep_init 从 cfg 读取后覆盖默认值 */
static int g_ep_uds_timeout_ms = EP_DEF_UDS_TIMEOUT_MS;
static int g_ep_neg_ttl_ms     = EP_DEF_NEG_TTL_MS;
/* L2 故障日志限频（每 5s 最多一条，避免每请求 WARN 刷爆日志） */
static uint64_t g_ep_err_log_ms = 0;

static void ep_log_l2_throttled(const char *u, const char *rlm, const char *why, int rc)
{
    uint64_t now = nsbc_now_ms();
    uint64_t last = __atomic_load_n(&g_ep_err_log_ms, __ATOMIC_RELAXED);
    if (now - last >= 5000ULL &&
        __atomic_compare_exchange_n(&g_ep_err_log_ms, &last, now, 1,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        llog(LOG_WARN, "ep", "ha1 L2 transient failure (%s) user=%s realm=%s rc=%d — pos cache kept",
             why, u, rlm, rc);
    } else {
        llog(LOG_DEBUG, "ep", "ha1 L2 transient failure (%s) user=%s realm=%s rc=%d",
             why, u, rlm, rc);
    }
}
static int g_ep_ha1_pos_ttl_ms = EP_DEF_HA1_POS_TTL_MS;

/* ★ REG-FIX: 认证后端（Web DB / UDS）健康标志。
 *
 * 之前 L2 UDS 失败与"用户确实不存在"都只返回 NULL，registrar 无法区分两者，
 * 统一走 silent drop（防用户枚举）——后端故障时所有合法用户都静默注册失败，
 * 客户端只能超时，运维也看不出是后端问题。
 *
 * 置 1：UDS 未连接/超时、响应解析失败、DB 报错；
 * 置 0：拿到有效 ha1，或后端明确回 not_found/disabled（后端是健康的）。
 *
 * registrar 在 ha1_cb 返回 NULL 时读这个标志：
 *   down → 503 Service Unavailable + Retry-After（RFC 3261 §21.5.4 临时故障）
 *   正常 → silent drop（保持防枚举语义） */
static nsbc_atomic_t g_ep_backend_down = 0;

int ep_auth_backend_down(void)
{
    return __atomic_load_n(&g_ep_backend_down, __ATOMIC_ACQUIRE);
}

static int64_t ep_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* realm 转安全 JSON 字符串体（截断+去引号/反斜杠/控制字符） */
static void ep_json_escape(const char *in, size_t in_len,
                           char *out, size_t out_sz)
{
    size_t o = 0;
    for (size_t i = 0; i < in_len && o + 1 < out_sz; ++i) {
        unsigned char c = (unsigned char)in[i];
        out[o++] = (c == '"' || c == '\\' || c < 0x20) ? '_' : (char)c;
    }
    out[o] = '\0';
}

/* L3：写负缓存条目（仅在 user+realm 被后端明确确认 not_found/disabled 时调用，覆盖同双键正缓存） */
static void ep_neg_cache_put(ep_store_t *e, const char *u, const char *rlm,
                             int64_t ttl_ms)
{
    ep_ext_t ne;
    memset(&ne, 0, sizeof(ne));
    snprintf(ne.user, sizeof(ne.user), "%s", u);
    snprintf(ne.realm, sizeof(ne.realm), "%s", rlm);
    ne.neg = 1;
    ne.neg_until_ms = ep_now_ms() + ttl_ms;
    ep_ext_insert(e, &ne);
}

static const char *ep_ha1_lookup(const char *realm, size_t rlen,
                                 const char *user, size_t ulen, void *ud)
{
    ep_store_t *e = (ep_store_t *)ud;
    if (!e || ulen == 0 || ulen >= EP_USER_MAX)
        return NULL;
    char u[EP_USER_MAX];
    memcpy(u, user, ulen);
    u[ulen] = '\0';

    /* realm 归一化（L1 键）：空 → 全局默认。registrar 传入的 realm 来自
     * sip_profile 匹配（多 profile realm）或全局 cfg.realm。 */
    char rlm[64];
    if (rlen >= sizeof(rlm))
        rlen = sizeof(rlm) - 1;
    if (rlen) {
        memcpy(rlm, realm, rlen);
        rlm[rlen] = '\0';
    } else {
        snprintf(rlm, sizeof(rlm), "nsbc.local");
    }

    int64_t now = ep_now_ms();

    /* L1：内存表（user+realm 双键精确匹配，绝不跨 realm 兜底/遮挡）。
     * 每 (user,realm) 在表中仅一项（ep_ext_insert 双键替换）：
     *   - 未过期 neg → 负缓存命中直接返回 NULL；过期 neg → L2 重查；
     *   - 正缓存未过 TTL → 命中返回 ha1；过期 → L2 重查。 */
    unsigned si = hash_user(u, ulen) & (EP_SHARDS - 1);
    ep_shard_t *s = &e->sh[si];
    pthread_mutex_lock(&s->lock);
    const char *found_ha1 = NULL;
    int neg_hit = 0;
    for (ep_ext_t *x = s->head; x; x = x->next) {
        if (strcmp(x->user, u) != 0 || strcmp(x->realm, rlm) != 0)
            continue;   /* 不同 realm 继续遍历后续节点，绝不提前 break */
        if (x->neg) {
            if (now < x->neg_until_ms) neg_hit = 1;
            break;
        }
        if (x->ha1_expire_ms > 0 && now > x->ha1_expire_ms)
            break;      /* 正缓存过期 → L2 重查 */
        memcpy(tls_ha1, x->ha1, EP_HA1_LEN + 1);
        found_ha1 = tls_ha1;
        break;
    }
    pthread_mutex_unlock(&s->lock);
    if (found_ha1) return found_ha1;
    if (neg_hit) {
        /* 明确业务负缓存命中：不查 UDS，也不报后端故障 */
        __atomic_store_n(&g_ep_backend_down, 0, __ATOMIC_RELEASE);
        return NULL;
    }
    llog(LOG_DEBUG, "ep", "ha1 lookup L1 MISS user=%s realm=%s → L2 UDS query", u, rlm);

    /* L2：UDS 实时查询 Web DB（锁外阻塞，最长 g_ep_uds_timeout_ms） */
    char u_esc[128];
    char rlm_esc[64];
    ep_json_escape(u, strlen(u), u_esc, sizeof(u_esc));
    ep_json_escape(rlm, strlen(rlm), rlm_esc, sizeof(rlm_esc));
    char req[384];
    snprintf(req, sizeof(req),
             "{\"cmd\":\"ext.ha1\",\"user\":\"%s\",\"realm\":\"%s\"}", u_esc, rlm_esc);

    char rsp[512];
    int rc = uds_request(req, g_ep_uds_timeout_ms, rsp, sizeof(rsp));
    if (rc != NSBC_OK) {
        /* 传输层瞬时错误（未连接/超时/ECONNRESET/EAGAIN 等）：
         * 绝不写负缓存、绝不清空已有正向缓存的 ha1/trunk_name/授权字段。 */
        ep_log_l2_throttled(u, rlm, "uds", rc);
        __atomic_store_n(&g_ep_backend_down, 1, __ATOMIC_RELEASE);
        return NULL;
    }
    /* 安全：严禁在日志打印含 HA1 的完整响应原文 */
    llog(LOG_DEBUG, "ep", "ha1 lookup L2 rsp received user=%s realm=%s len=%zu",
         u, rlm, strlen(rsp));

    cJSON *r = cJSON_Parse(rsp);
    if (!r) {
        /* 响应不可解析同属后端瞬时异常：不污染负缓存，保留正缓存 */
        ep_log_l2_throttled(u, rlm, "parse", 0);
        __atomic_store_n(&g_ep_backend_down, 1, __ATOMIC_RELEASE);
        return NULL;
    }
    cJSON *okj = cJSON_GetObjectItem(r, "ok");
    cJSON *h1 = cJSON_GetObjectItem(r, "ha1");
    if (okj && cJSON_IsTrue(okj) && h1 && cJSON_IsString(h1) &&
        strlen(h1->valuestring) == EP_HA1_LEN) {
        /* 正结果：完整条目回填内存表（含 clip/clir/max_contacts） */
        ep_ext_t ne;
        memset(&ne, 0, sizeof(ne));
        snprintf(ne.user, sizeof(ne.user), "%s", u);
        snprintf(ne.realm, sizeof(ne.realm), "%s", rlm);
        memcpy(ne.ha1, h1->valuestring, EP_HA1_LEN + 1);
        ne.ha1_expire_ms = ep_now_ms() + g_ep_ha1_pos_ttl_ms;  /* 正缓存 TTL */
        cJSON *j;
        j = cJSON_GetObjectItem(r, "clip");
        if (j && cJSON_IsString(j))
            snprintf(ne.clip, sizeof(ne.clip), "%s", j->valuestring);
        j = cJSON_GetObjectItem(r, "clir");
        if (j && json_truthy(j, 0))
            ne.clir = 1;
        j = cJSON_GetObjectItem(r, "max_contacts");
        if (j && cJSON_IsNumber(j) && j->valueint > 0)
            ne.max_contacts = j->valueint;
        cJSON_Delete(r);
        ep_ext_insert(e, &ne);
        memcpy(tls_ha1, ne.ha1, EP_HA1_LEN + 1);
        /* ★ REG-FIX: 后端健康（拿到有效 ha1）→ 清故障标志 */
        __atomic_store_n(&g_ep_backend_down, 0, __ATOMIC_RELEASE);
        return tls_ha1;
    }
    /* 负结果：仅 not_found/disabled 是明确业务结论（写负缓存并失效旧正缓存）；
     * db_error 等后端内部错误不碰缓存，保持 down 让 registrar 回 503。 */
    cJSON *rsn = cJSON_GetObjectItem(r, "reason");
    int long_neg = rsn && cJSON_IsString(rsn) &&
                   (strcmp(rsn->valuestring, "not_found") == 0 ||
                    strcmp(rsn->valuestring, "disabled") == 0);
    char reason_str[32];
    snprintf(reason_str, sizeof(reason_str), "%s",
             (rsn && cJSON_IsString(rsn) && rsn->valuestring) ? rsn->valuestring : "unknown");
    cJSON_Delete(r);
    if (long_neg) {
        __atomic_store_n(&g_ep_backend_down, 0, __ATOMIC_RELEASE);
        ep_neg_cache_put(e, u, rlm, g_ep_neg_ttl_ms);
    } else {
        __atomic_store_n(&g_ep_backend_down, 1, __ATOMIC_RELEASE);
        ep_log_l2_throttled(u, rlm, reason_str, rc);
    }
    return NULL;
}

static int ep_init(struct nsbc_ctx *ctx)
{
    ep_store_t *e = calloc(1, sizeof(*e));
    if (!e)
        return NSBC_NOMEM;
    for (int i = 0; i < EP_SHARDS; ++i)
        pthread_mutex_init(&e->sh[i].lock, NULL);
    g_ep = e;
    ctx->ha1_cb = ep_ha1_lookup;
    ctx->ha1_ud = e;

    /* 从 cfg 读取缓存参数覆盖默认值（P1-2 HA1 缓存 SLA 可调） */
    if (ctx && ctx->cfg) {
        long v = 0;
        if (cfg_get_int(ctx->cfg, "ep.cache_ttl_s", &v, NULL) == NSBC_OK && v > 0) {
            g_ep_ha1_pos_ttl_ms = (int)v * 1000;
            llog(LOG_INFO, "ep", "ep_init: ha1_pos_ttl = %lds (cfg override)", v);
        }
        if (cfg_get_int(ctx->cfg, "ep.uds_timeout_ms", &v, NULL) == NSBC_OK && v > 0) {
            g_ep_uds_timeout_ms = (int)v;
            llog(LOG_INFO, "ep", "ep_init: uds_timeout = %ldms (cfg override)", v);
        }
    }
    return NSBC_OK;
}

/* 解析 "user=ha1,user=ha1,..." 格式，填充全局分机表。
 * 在 signaling sig_start 里调用（ep_init 已完成）。 */
int ep_extensions_load(const char *cfg_str)
{
    if (!cfg_str || !g_ep)
        return NSBC_OK;
    size_t slen = strlen(cfg_str);
    if (slen == 0)
        return NSBC_OK;
    char *dup = strdup(cfg_str);
    if (!dup)
        return NSBC_NOMEM;
    int loaded = 0;
    char *saveptr = NULL;
    for (char *tok = strtok_r(dup, ",", &saveptr); tok;
         tok = strtok_r(NULL, ",", &saveptr)) {
        /* trim */
        while (*tok == ' ' || *tok == '\t')
            ++tok;
        char *eq = strchr(tok, '=');
        if (!eq)
            continue;
        *eq = '\0';
        char *user = tok;
        char *ha1 = eq + 1;
        /* trim ha1 */
        size_t hl = strlen(ha1);
        while (hl && (ha1[hl - 1] == ' ' || ha1[hl - 1] == '\t'))
            ha1[--hl] = '\0';
        /* trim user */
        size_t ul = strlen(user);
        while (ul && (user[ul - 1] == ' ' || user[ul - 1] == '\t'))
            user[--ul] = '\0';
        if (ul == 0 || hl != EP_HA1_LEN)
            continue;
        int rc = ep_extension_add(g_ep, user, ha1);
        if (rc == NSBC_OK)
            ++loaded;
        else
            llog(LOG_WARN, "ep", "extension add %s failed rc=%d", user, rc);
    }
    free(dup);
    llog(LOG_INFO, "ep", "loaded %d extensions from cfg", loaded);
    return NSBC_OK;
}

/* ------------------------------------------------------------------ */
/* Web DB 全量推送 → 整表替换（REQ-DATA-SVC-003）                      */
/* ------------------------------------------------------------------ */

/* 单条 JSON → ep_ext_t；失败返回 -1（err 已填） */
static int ep_json_parse_one(cJSON *obj, ep_ext_t *ne,
                             char *out_err, size_t err_sz, int idx)
{
    memset(ne, 0, sizeof(*ne));
    cJSON *j;

    j = cJSON_GetObjectItem(obj, "extension");
    if (!j || !cJSON_IsString(j) || !j->valuestring[0]) {
        snprintf(out_err, err_sz, "item[%d] missing extension", idx);
        return -1;
    }
    snprintf(ne->user, sizeof(ne->user), "%s", j->valuestring);

    /* 外部分机类型判断（先读，ha1 校验依赖它） */
    j = cJSON_GetObjectItem(obj, "ext_type");
    const char *is_ext = (j && cJSON_IsString(j) &&
                          strcmp(j->valuestring, "external") == 0) ? "external" : "internal";
    snprintf(ne->ext_type, sizeof(ne->ext_type), "%s", is_ext);

    j = cJSON_GetObjectItem(obj, "ha1");
    if (strcmp(is_ext, "external") == 0) {
        /* 外部分机不注册 → ha1 可为空（Digest 校验不会查它） */
        if (j && cJSON_IsString(j))
            snprintf(ne->ha1, sizeof(ne->ha1), "%s", j->valuestring);
    } else {
        if (!j || !cJSON_IsString(j) || strlen(j->valuestring) != EP_HA1_LEN) {
            snprintf(out_err, err_sz, "item[%d]=%s ha1 invalid (need 32 hex)",
                     idx, ne->user);
            return -1;
        }
        memcpy(ne->ha1, j->valuestring, EP_HA1_LEN + 1);
    }

    /* realm：强制精确匹配（Phase 2 多租户安全加固）
     * JSON 缺失/空值 → 安全默认 "nsbc.local"（以前留空 = 通配，是漏洞） */
    j = cJSON_GetObjectItem(obj, "realm");
    if (j && cJSON_IsString(j) && j->valuestring[0])
        snprintf(ne->realm, sizeof(ne->realm), "%s", j->valuestring);
    else
        snprintf(ne->realm, sizeof(ne->realm), "nsbc.local");

    j = cJSON_GetObjectItem(obj, "enabled");
    if (j && !json_truthy(j, 1))
        return 0; /* 停用分机：跳过（不入表） */
    ne->used = 1;

    j = cJSON_GetObjectItem(obj, "clip");
    if (j && cJSON_IsString(j))
        snprintf(ne->clip, sizeof(ne->clip), "%s", j->valuestring);

    j = cJSON_GetObjectItem(obj, "clir");
    if (j && json_truthy(j, 0))
        ne->clir = 1;

    j = cJSON_GetObjectItem(obj, "max_contacts");
    if (j && cJSON_IsNumber(j) && j->valueint > 0)
        ne->max_contacts = j->valueint;

    /* === 外部分机字段 === */
    if (strcmp(is_ext, "external") == 0) {
        j = cJSON_GetObjectItem(obj, "external_number");
        if (j && cJSON_IsString(j))
            snprintf(ne->external_number, sizeof(ne->external_number), "%s", j->valuestring);
        j = cJSON_GetObjectItem(obj, "trunk_name");
        if (j && cJSON_IsString(j))
            snprintf(ne->trunk_name, sizeof(ne->trunk_name), "%s", j->valuestring);
        j = cJSON_GetObjectItem(obj, "display_number");
        if (j && cJSON_IsString(j))
            snprintf(ne->display_number, sizeof(ne->display_number), "%s", j->valuestring);
        llog(LOG_INFO, "ep", "reload: external ext %s → trunk '%s' num=%s display=%s",
             ne->user, ne->trunk_name, ne->external_number, ne->display_number);
    }

    return 1;
}

static void ep_store_destroy(ep_store_t *e)
{
    for (int i = 0; i < EP_SHARDS; ++i) {
        ep_ext_t *x = e->sh[i].head;
        while (x) {
            ep_ext_t *nx = x->next;
            free(x);
            x = nx;
        }
        pthread_mutex_destroy(&e->sh[i].lock);
    }
    free(e);
}

int ext_table_reload_json(const char *json, char *out_err, size_t err_sz)
{
    if (!json || !*json) {
        if (out_err) snprintf(out_err, err_sz, "empty json");
        return NSBC_INVAL;
    }
    if (!g_ep) {
        if (out_err) snprintf(out_err, err_sz, "endpoints store not ready");
        return NSBC_ERR;
    }

    /* [1] 临时 store：完整建好才交换，失败不动线上表（事务性） */
    cJSON *root = cJSON_Parse(json);
    if (!root || !cJSON_IsArray(root)) {
        if (out_err) snprintf(out_err, err_sz, "invalid json: expected array");
        if (root) cJSON_Delete(root);
        return NSBC_INVAL;
    }
    ep_store_t *tmp = calloc(1, sizeof(*tmp));
    if (!tmp) {
        cJSON_Delete(root);
        if (out_err) snprintf(out_err, err_sz, "OOM");
        return NSBC_NOMEM;
    }
    for (int i = 0; i < EP_SHARDS; ++i)
        pthread_mutex_init(&tmp->sh[i].lock, NULL);

    int n = cJSON_GetArraySize(root);
    int loaded = 0;
    for (int i = 0; i < n; ++i) {
        cJSON *obj = cJSON_GetArrayItem(root, i);
        if (!obj || !cJSON_IsObject(obj)) {
            if (out_err) snprintf(out_err, err_sz, "item[%d] not object", i);
            goto rollback;
        }
        ep_ext_t ne;
        int r = ep_json_parse_one(obj, &ne, out_err, err_sz, i);
        if (r < 0)
            goto rollback;
        if (r == 0)
            continue; /* enabled=false 跳过 */
        int rc = ep_ext_insert(tmp, &ne);
        if (rc != NSBC_OK) {
            if (out_err) snprintf(out_err, err_sz,
                                 "item[%d]=%s insert failed rc=%d",
                                 i, ne.user, rc);
            goto rollback;
        }
        ++loaded;
    }
    cJSON_Delete(root);

    /* [2] 逐 shard 指针交接（容器地址不动：registrar 值拷贝的 ha1_ud
     *     仍指向 g_ep；锁序固定 tmp→g_ep，与并发 reload/查询无死锁） */
    for (int i = 0; i < EP_SHARDS; ++i) {
        pthread_mutex_lock(&tmp->sh[i].lock);
        pthread_mutex_lock(&g_ep->sh[i].lock);
        ep_ext_t *old_head = g_ep->sh[i].head;
        int old_count = g_ep->sh[i].count;
        g_ep->sh[i].head = tmp->sh[i].head;
        g_ep->sh[i].count = tmp->sh[i].count;
        tmp->sh[i].head = old_head;
        tmp->sh[i].count = old_count;
        pthread_mutex_unlock(&g_ep->sh[i].lock);
        pthread_mutex_unlock(&tmp->sh[i].lock);
    }

    /* [2.5] 差集扫描：旧表里有、新表里没有 → loc_remove 清 binding
     * 覆盖场景：Web 禁用分机 / Web 删除分机（reload 时新表不含它们）
     * 不覆盖改密码：改密码只影响下次 REGISTER 认证，已注册 UA 不受影响 */
    {
        nsbc_ctx_t *c = nsbc_get_ctx();
        loc_db_t *db = c ? (loc_db_t *)c->loc_db : NULL;
        int invalidated = 0;
        if (db) {
            for (int si = 0; si < EP_SHARDS; ++si) {
                ep_ext_t *old = tmp->sh[si].head;
                while (old) {
                    ep_ext_t *next = old->next;  /* 先取 next（旧节点随后进退休表，不立即 free） */
                    /* 去新表（g_ep）查 user+realm 是否仍存在 */
                    int sh = hash_user(old->user, strlen(old->user)) & (EP_SHARDS - 1);
                    int found = 0;
                    pthread_mutex_lock(&g_ep->sh[sh].lock);
                    for (ep_ext_t *x = g_ep->sh[sh].head; x; x = x->next) {
                        if (!x->neg && strcmp(x->user, old->user) == 0 &&
                            strcmp(x->realm, old->realm) == 0) {
                            found = 1;
                            break;
                        }
                    }
                    pthread_mutex_unlock(&g_ep->sh[sh].lock);
                    if (!found) {
                        char aor[LOC_AOR_MAX];
                        snprintf(aor, sizeof(aor), "%s@%s",
                                 old->user, old->realm[0] ? old->realm : "nsbc.local");
                        int n = loc_remove(db, aor, "*");
                        if (n > 0) {
                            invalidated += n;
                            llog(LOG_INFO, "ep",
                                 "reload invalidated %d binding(s) for disabled/deleted aor=%s",
                                 n, aor);
                        }
                    }
                    old = next;
                }
            }
            if (invalidated)
                llog(LOG_INFO, "ep",
                     "reload: invalidated %d disabled/deleted extension bindings total",
                     invalidated);
        }
    }

    /* [3] tmp 现持有全部旧链：挂入退休表延迟 ≥60s 释放（锁外读者仍持有旧指针，绝不立即 free） */
    for (int i = 0; i < EP_SHARDS; ++i) {
        pthread_mutex_lock(&tmp->sh[i].lock);
        ep_ext_t *old_head = tmp->sh[i].head;
        tmp->sh[i].head = NULL;
        pthread_mutex_unlock(&tmp->sh[i].lock);
        ep_retire_nodes(old_head);
        pthread_mutex_destroy(&tmp->sh[i].lock);
    }
    free(tmp);

    llog(LOG_NOTICE, "ep", "reload: %d extensions active (from %d pushed)",
         loaded, n);
    sat_write(g_ep_loaded, 1);  /* dbmode=0：标记 L1 已热，reactor 可以开始收 SIP 了 */
    return NSBC_OK;

rollback:
    ep_store_destroy(tmp);
    cJSON_Delete(root);
    return NSBC_ERR;
}

static void ep_fini(struct nsbc_ctx *ctx)
{
    ep_store_t *e = g_ep;
    if (!e)
        return;
    if (ctx->ha1_ud == e) {
        ctx->ha1_cb = NULL;
        ctx->ha1_ud = NULL;
    }
    for (int i = 0; i < EP_SHARDS; ++i) {
        ep_ext_t *old_head = e->sh[i].head;
        e->sh[i].head = NULL;
        ep_retire_nodes(old_head);
        pthread_mutex_destroy(&e->sh[i].lock);
    }
    free(e);
    g_ep = NULL;
}

/* signaling 依赖本模块：在 WORKER_READY 层初始化，早于 FINAL 的 signaling */
NSBC_MOD0_CAT(endpoints, 1, MOD_L_WORKER_READY, MOD_F_REQUIRED, MOD_CAT_ENDPOINT, ep_init,
          ep_fini);

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
