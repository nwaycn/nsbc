/* dp_ext_http.c — Dialplan 外置路由决策 app（骨架）
 *
 * 语义（只做裁决 + 变量落盘，执行交给链上后续 app）：
 *   外部服务 POST 返回：
 *     {"action":"allow","vars":{"route_group":"rg_promo","origination_caller_id_number":"021..."}}
 *     {"action":"deny","cause":"603"}
 *     {"action":"park"}
 *   本 app 把结果写成通道变量后返回 APP_RC_OK，app_chain 继续；
 *   deny 场景由链上后续 hangup app 执行（避免本模块反向依赖挂断原语）。
 *
 * 线程模型（关键约束）：
 *   - reactor 线程：只碰缓存、只调 app_execute/dp_sleep_add，绝不调 cURL；
 *   - worker 线程：只做 HTTP，结果写 done 链表，不碰 timer_wheel/呼叫对象；
 *   - drain：由 reactor 上的 20ms 周期定时器驱动，取 done 结果 → dp_sleep_add 续跑。
 *
 * 降级：
 *   on_miss=skip（默认）→ 未命中即走本地路由，异步预热缓存，绝不给呼叫加延迟；
 *   on_miss=wait        → 挂起等待（APP_RC_PENDING），超时按 skip 处理。
 */

#include "dp_ext_http.h"

#include "app_ctx.h"
#include "app_registry.h"
#include "b2bua.h"
#include "cfg.h"
#include "chan_var.h"
#include "dp_sleep.h"
#include "log.h"
#include "nsbc_common.h"
#include "timer_wheel.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>   /* setpriority */
#include <unistd.h>         /* sysconf */

#if defined(NSBC_WITH_CURL) && NSBC_WITH_CURL
#include <curl/curl.h>
#define EXT_HAVE_CURL 1
#else
#define EXT_HAVE_CURL 0
#endif

/* ================================================================
 * 常量与类型
 * ================================================================ */

#define EXT_KEY_MAX       96
#define EXT_URL_MAX       256
#define EXT_CAUSE_MAX     32
#define EXT_VAR_N         4
#define EXT_VAR_NAME_MAX  48
#define EXT_VAR_VAL_MAX   128
#define EXT_CACHE_N       128
#define EXT_RESP_MAX      4096
#define EXT_DRAIN_MS      20
#define EXT_WORKERS_MAX   16      /* worker 池上限 */
#define EXT_STACK_SIZE    (512 * 1024)   /* 小栈：worker 只做 curl + 解析 */
#define EXT_QUEUE_MAX     4096    /* 待处理队列封顶，满了直接降级走本地路由 */

typedef enum {
    EXT_ACT_ALLOW = 0,
    EXT_ACT_DENY  = 1,
    EXT_ACT_PARK  = 2
} ext_action_t;

typedef struct {
    char name[EXT_VAR_NAME_MAX];
    char val[EXT_VAR_VAL_MAX];
} ext_kv_t;

typedef struct {
    int          action;
    char         cause[EXT_CAUSE_MAX];
    /* 路由决策（仅 target=external: 同步咨询路径使用）：
     *   target = 外部决定的下一步路由（ivr:main_menu / queue:sales / gateway:xxx）
     *   dst    = 可选，外部指定的被叫号码（改写 dst_number） */
    char         target[192];
    char         dst[64];
    int          nvars;
    ext_kv_t     vars[EXT_VAR_N];
} ext_decision_t;

typedef struct {
    int             used;
    char            key[EXT_KEY_MAX];
    uint64_t        expire_ms;
    ext_decision_t  d;
} ext_cache_ent_t;

/* 一次待决/预热请求 */
typedef struct ext_job {
    struct ext_job *next;
    char            key[EXT_KEY_MAX];
    char            url[EXT_URL_MAX];
    char            call_id[64];
    char            caller[64];
    char            dest[64];
    char            target[128];
    char            layer[8];
    char            profile[64];
    int             prio;

    void           *call_key;
    int             has_cref;
    int             want_resume;   /* 1 = 完成后续跑 app_chain */
    size_t          resume_idx;
    size_t          chain_n;
    dp_app_action_t *chain;        /* 深拷贝，交 dp_sleep_add 后释放 */
    uint32_t        rule_id;

    int             done;
    int             timeout_ms;    /* 0 = 用 g_timeout_ms；同步路由咨询走短超时 */
    ext_decision_t  d;
} ext_job_t;

/* ================================================================
 * 全局状态
 * ================================================================ */

static app_reg_t *g_reg;
static int        g_registered;
static int        g_enabled;
static char       g_url[EXT_URL_MAX];
static int        g_timeout_ms = 600;
static int        g_ttl_ms = 60000;
static int        g_wait_mode;        /* on_miss = wait */
static int        g_on_fail_hangup;   /* on_fail = hangup（当前仅落变量，由链上 hangup 执行） */
static int        g_prefix_len = 6;
static int        g_resolve_timeout_ms = 200;  /* target=external 同步咨询超时 */

/* 运行时计数（MI: ext_http stats 可查；全部 __atomic 自增，无锁） */
static uint64_t   g_st_hit, g_st_miss, g_st_prefetch, g_st_wait;
static uint64_t   g_st_fail, g_st_resume, g_st_resume_gone, g_st_enq_drop;
static uint64_t   g_st_resolve, g_st_resolve_fail, g_st_resolve_hit;

static ext_cache_ent_t g_cache[EXT_CACHE_N];
static uint32_t        g_cache_rr;

static ext_job_t *g_pending;    /* 待 worker 处理（长度受 g_queue_cap 约束） */
static int        g_pending_n;
static int        g_queue_cap = 4096;
static ext_job_t *g_done;       /* worker 已完成，等 reactor drain */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cond = PTHREAD_COND_INITIALIZER;
static pthread_t       g_workers[EXT_WORKERS_MAX];
static int             g_worker_n;      /* 期望池大小（config workers） */
static int             g_worker_started;
static int             g_stop;
static tw_t      *g_tw;
static tw_node_t  g_drain_node;
static int        g_drain_armed;

/* ================================================================
 * 配置加载（esl/dialplan 同风格：CGF_RESTART，启动读一次）
 * ================================================================ */

static void ext_cfg_load(void)
{
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    cfg_t *c = ctx ? ctx->cfg : NULL;
    long v = 0;

    g_enabled = 0;
    g_url[0] = '\0';
    g_tw = ctx ? ctx->tw : NULL;
    if (!c) return;

    if (cfg_get_int(c, "dialplan.ext_http.enabled", &v, NULL) == NSBC_OK && v != 0)
        g_enabled = 1;
    const char *s = NULL;
    if (cfg_get_str(c, "dialplan.ext_http.url", &s, NULL) == NSBC_OK && s && s[0])
        snprintf(g_url, sizeof(g_url), "%s", s);
    if (!g_url[0]) g_enabled = 0;      /* 没配 URL 就等于关闭 */

    if (cfg_get_int(c, "dialplan.ext_http.timeout_ms", &v, NULL) == NSBC_OK)
        g_timeout_ms = (v > 0 && v <= 3000) ? (int)v : 600;
    if (cfg_get_int(c, "dialplan.ext_http.cache_ttl_s", &v, NULL) == NSBC_OK)
        g_ttl_ms = (v >= 0 && v <= 3600) ? (int)v * 1000 : 60000;
    if (cfg_get_int(c, "dialplan.ext_http.prefix_len", &v, NULL) == NSBC_OK)
        g_prefix_len = (v >= 0 && v <= 15) ? (int)v : 6;
    if (cfg_get_int(c, "dialplan.ext_http.workers", &v, NULL) == NSBC_OK)
        g_worker_n = (v >= 1 && v <= EXT_WORKERS_MAX) ? (int)v : 1;
    if (g_worker_n <= 0) g_worker_n = 1;   /* 默认 1：行为与单 worker 版一致 */
    if (cfg_get_int(c, "dialplan.ext_http.queue_max", &v, NULL) == NSBC_OK)
        g_queue_cap = (v >= 16 && v <= 65536) ? (int)v : EXT_QUEUE_MAX;
    if (cfg_get_str(c, "dialplan.ext_http.on_miss", &s, NULL) == NSBC_OK && s)
        g_wait_mode = (strcmp(s, "wait") == 0);
    if (cfg_get_int(c, "dialplan.ext_http.resolve_timeout_ms", &v, NULL) == NSBC_OK)
        g_resolve_timeout_ms = (v >= 20 && v <= 2000) ? (int)v : 200;
    if (cfg_get_str(c, "dialplan.ext_http.on_fail", &s, NULL) == NSBC_OK && s)
        g_on_fail_hangup = (strcmp(s, "hangup") == 0);

    llog(LOG_NOTICE, "ext_http", "cfg: enabled=%d url=%s timeout=%dms ttl=%ds "
         "on_miss=%s on_fail=%s prefix=%d workers=%d queue=%d resolve_to=%dms",
         g_enabled, g_url[0] ? g_url : "(none)", g_timeout_ms, g_ttl_ms / 1000,
         g_wait_mode ? "wait" : "skip",
         g_on_fail_hangup ? "hangup" : "continue", g_prefix_len,
         g_worker_n, g_queue_cap, g_resolve_timeout_ms);
}

/* ================================================================
 * 缓存（reactor 线程独享；worker 只写 done 链表，不碰缓存）
 * ================================================================ */

static int ext_cache_get(const char *key, ext_decision_t *out)
{
    uint64_t now = nsbc_now_ms();
    int hit = 0;
    pthread_mutex_lock(&g_lock);   /* worker 线程会写缓存，读侧同样加锁 */
    for (int i = 0; i < EXT_CACHE_N; ++i) {
        ext_cache_ent_t *e = &g_cache[i];
        if (!e->used) continue;
        if (e->expire_ms <= now) { e->used = 0; continue; }
        if (strcmp(e->key, key) == 0) {
            if (out) *out = e->d;
            hit = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return hit;
}

/* 调用方需持 g_lock */
static void ext_cache_put_locked(const char *key, const ext_decision_t *d)
{
    if (g_ttl_ms <= 0) return;
    ext_cache_ent_t *e = &g_cache[g_cache_rr++ % EXT_CACHE_N];
    memset(e, 0, sizeof(*e));
    e->used = 1;
    snprintf(e->key, sizeof(e->key), "%s", key);
    e->expire_ms = nsbc_now_ms() + (uint64_t)g_ttl_ms;
    e->d = *d;
}

/* ================================================================
 * 决策落盘：只写通道变量，不执行任何呼叫控制
 * ================================================================ */

static void ext_apply(chan_var_t *vars, const ext_decision_t *d)
{
    if (!vars) return;
    for (int i = 0; i < d->nvars; ++i) {
        if (!d->vars[i].name[0]) continue;
        (void)chan_var_set(vars, -1, d->vars[i].name, d->vars[i].val);
    }
    if (d->action == EXT_ACT_DENY) {
        (void)chan_var_set(vars, -1, "ext_http_action", "deny");
        (void)chan_var_set(vars, -1, "ext_http_cause",
                           d->cause[0] ? d->cause : "603");
        llog(LOG_INFO, "ext_http", "decision=deny cause=%s",
             d->cause[0] ? d->cause : "603");
    } else if (d->action == EXT_ACT_PARK) {
        (void)chan_var_set(vars, -1, "ext_http_action", "park");
    } else {
        (void)chan_var_set(vars, -1, "ext_http_action", "allow");
    }
}

/* ================================================================
 * 极简 JSON 取值（只认扁平结构，不引入第三方解析器）
 * 仅在编入 libcurl 时使用；无 curl 时整段不编译，避免 -Wunused-function
 * ================================================================ */

#if EXT_HAVE_CURL

/* 取 "key":"value" 的字符串值 */
static int j_get_str(const char *buf, const char *key, char *out, size_t cap)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(buf, pat);
    if (!p) return 0;
    p += strlen(pat);
    while (*p && *p != ':') ++p;
    if (*p == ':') ++p;
    while (*p == ' ' || *p == '\t') ++p;
    if (*p != '"') return 0;
    ++p;
    size_t n = 0;
    while (*p && *p != '"' && n + 1 < cap) {
        if (*p == '\\' && p[1]) ++p;   /* 转义按字面保留下一字符 */
        out[n++] = *p++;
    }
    out[n] = '\0';
    return 1;
}

/* 解析 "vars":{"k":"v",...}（最多 EXT_VAR_N 条） */
static void j_get_vars(const char *buf, ext_decision_t *d)
{
    const char *p = strstr(buf, "\"vars\"");
    if (!p) return;
    p = strchr(p, '{');
    if (!p) return;
    ++p;
    while (*p && *p != '}' && d->nvars < EXT_VAR_N) {
        while (*p == ' ' || *p == ',' || *p == '\t' || *p == '\n') ++p;
        if (*p != '"') break;
        ++p;
        char k[EXT_VAR_NAME_MAX];
        size_t kn = 0;
        while (*p && *p != '"' && kn + 1 < sizeof(k)) k[kn++] = *p++;
        k[kn] = '\0';
        while (*p && *p != ':') ++p;
        if (*p == ':') ++p;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p != '"') break;
        ++p;
        char v[EXT_VAR_VAL_MAX];
        size_t vn = 0;
        while (*p && *p != '"' && vn + 1 < sizeof(v)) v[vn++] = *p++;
        v[vn] = '\0';
        if (kn > 0) {
            snprintf(d->vars[d->nvars].name, sizeof(d->vars[d->nvars].name), "%s", k);
            snprintf(d->vars[d->nvars].val, sizeof(d->vars[d->nvars].val), "%s", v);
            d->nvars++;
        }
        while (*p && *p != ',' && *p != '}') ++p;
        if (*p == ',') ++p;
    }
}

static void ext_parse_resp(const char *buf, ext_decision_t *d)
{
    char act[16] = {0};
    memset(d, 0, sizeof(*d));
    if (!j_get_str(buf, "action", act, sizeof(act))) {
        d->action = EXT_ACT_ALLOW;      /* 缺省放行，避免误拦业务 */
        return;
    }
    if (strcmp(act, "deny") == 0)      d->action = EXT_ACT_DENY;
    else if (strcmp(act, "park") == 0) d->action = EXT_ACT_PARK;
    else                               d->action = EXT_ACT_ALLOW;
    (void)j_get_str(buf, "cause", d->cause, sizeof(d->cause));
    /* 路由决策字段：target=external 同步咨询路径靠这两个字段下发下一步 */
    (void)j_get_str(buf, "target", d->target, sizeof(d->target));
    (void)j_get_str(buf, "dst", d->dst, sizeof(d->dst));
    j_get_vars(buf, d);
}

#endif /* EXT_HAVE_CURL — JSON 解析段结束 */

/* ================================================================
 * HTTP（只在 worker 线程调用）
 * ================================================================ */

#if EXT_HAVE_CURL
static size_t ext_curl_write(char *ptr, size_t size, size_t nmemb, void *ud)
{
    size_t n = size * nmemb;
    struct { char *buf; size_t cap; size_t len; } *w = ud;
    if (w->len + n >= w->cap) n = w->cap - w->len - 1;
    memcpy(w->buf + w->len, ptr, n);
    w->len += n;
    w->buf[w->len] = '\0';
    return size * nmemb;
}
#endif

static int ext_http_post(ext_job_t *j, ext_decision_t *d)
{
#if EXT_HAVE_CURL
    char body[1024];
    char resp[EXT_RESP_MAX];
    size_t rlen = 0;

    snprintf(body, sizeof(body),
             "{\"call_id\":\"%s\",\"caller\":\"%s\",\"destination\":\"%s\","
             "\"target\":\"%s\",\"layer\":\"%s\",\"prio\":%d,\"profile\":\"%s\"}",
             j->call_id, j->caller, j->dest,
             j->target, j->layer, j->prio, j->profile);

    CURL *ch = curl_easy_init();
    if (!ch) return -1;
    struct { char *buf; size_t cap; size_t len; } w = { resp, sizeof(resp), 0 };
    resp[0] = '\0';

    struct curl_slist *hdrs = NULL;
    hdrs = curl_slist_append(hdrs, "Content-Type: application/json");
    /* TODO(安全)：配 dialplan.ext_http.secret 后在此追加
     *   X-Nsbc-Signature: HMAC-SHA256(secret, body)  —— 外部服务必须校验 */

    curl_easy_setopt(ch, CURLOPT_URL, j->url);
    curl_easy_setopt(ch, CURLOPT_POST, 1L);
    curl_easy_setopt(ch, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(ch, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
    curl_easy_setopt(ch, CURLOPT_HTTPHEADER, hdrs);
    curl_easy_setopt(ch, CURLOPT_CONNECTTIMEOUT_MS, 200L);
    curl_easy_setopt(ch, CURLOPT_TIMEOUT_MS,
                     (long)(j->timeout_ms > 0 ? j->timeout_ms : g_timeout_ms));
    curl_easy_setopt(ch, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(ch, CURLOPT_WRITEFUNCTION, ext_curl_write);
    curl_easy_setopt(ch, CURLOPT_WRITEDATA, &w);

    CURLcode rc = curl_easy_perform(ch);
    long code = 0;
    curl_easy_getinfo(ch, CURLINFO_RESPONSE_CODE, &code);
    curl_slist_free_all(hdrs);
    curl_easy_cleanup(ch);

    if (rc != CURLE_OK || code < 200 || code >= 300) {
        llog(LOG_WARN, "ext_http", "post fail rc=%d http=%ld key=%s",
             (int)rc, code, j->key);
        return -1;
    }
    rlen = w.len;
    (void)rlen;
    ext_parse_resp(resp, d);
    llog(LOG_DEBUG, "ext_http", "decision=%d vars=%d key=%s",
         d->action, d->nvars, j->key);
    return 0;
#else
    (void)j; (void)d;
    return -1;   /* 未编入 libcurl：等同 on_miss 降级，不影响呼叫 */
#endif
}

/* ================================================================
 * worker 线程
 * ================================================================ */

static void ext_job_free(ext_job_t *j)
{
    if (!j) return;
    if (j->chain) free(j->chain);
    if (j->has_cref && j->call_key)
        b2b_call_put((b2b_call_t *)j->call_key);
    free(j);
}

static void *ext_worker_main(void *arg)
{
    (void)arg;
    /* 让路 reactor：worker 是可让渡的旁路负载，SIP 热路径优先。
     * setpriority 失败（容器/权限限制）不影响功能，仅记录一次。 */
    if (setpriority(PRIO_PROCESS, 0, 5) != 0)
        llog(LOG_DEBUG, "ext_http", "setpriority(+5) not applied");

    for (;;) {
        pthread_mutex_lock(&g_lock);
        while (!g_stop && !g_pending)
            pthread_cond_wait(&g_cond, &g_lock);
        if (g_stop) { pthread_mutex_unlock(&g_lock); break; }
        ext_job_t *j = g_pending;
        g_pending = j->next;
        if (g_pending_n > 0) g_pending_n--;
        pthread_mutex_unlock(&g_lock);

        ext_decision_t d;
        memset(&d, 0, sizeof(d));
        if (ext_http_post(j, &d) != 0) {
            d.action = EXT_ACT_ALLOW;   /* 失败降级：不干预 */
            d.cause[0] = '\0';
            __atomic_add_fetch(&g_st_fail, 1, __ATOMIC_RELAXED);
        }
        j->d = d;
        j->done = 1;

        pthread_mutex_lock(&g_lock);
        ext_cache_put_locked(j->key, &d);   /* 结果立即入缓存（skip 模式靠它预热） */
        j->next = g_done;
        g_done = j;
        pthread_mutex_unlock(&g_lock);
    }
    /* curl_global_cleanup 由 dp_ext_http_stop 在所有 worker join 后统一调用 */
    return NULL;
}

/* ================================================================
 * 组 key / 入队
 * ================================================================ */

/* data 语法（web 端 DpAppChainEditor 里直接填）：
 *   ""                        → 用全局 dialplan.ext_http.url，key = 被叫号前缀
 *   "http://host/path"        → 本规则专用决策 URL（web 里按规则配不同服务）
 *   "key=abc"                 → 自定义缓存 key（用全局 URL）
 *   "http://h/p|key=abc"      → 两者组合
 */
static void ext_parse_data(const char *data, char *url_out, size_t url_cap,
                           char *key_out, size_t key_cap)
{
    url_out[0] = '\0';
    key_out[0] = '\0';
    if (!data || !data[0]) return;
    if (strncmp(data, "http://", 7) == 0 || strncmp(data, "https://", 8) == 0) {
        const char *bar = strchr(data, '|');
        size_t n = bar ? (size_t)(bar - data) : strlen(data);
        if (n >= url_cap) {
            n = url_cap - 1;
            llog(LOG_WARN, "ext_http", "data url 超长(%zu)，已截断", strlen(data));
        }
        memcpy(url_out, data, n);
        url_out[n] = '\0';
        if (bar && strncmp(bar + 1, "key=", 4) == 0)
            snprintf(key_out, key_cap, "%s", bar + 5);
        return;
    }
    if (strncmp(data, "key=", 4) == 0)
        snprintf(key_out, key_cap, "%s", data + 4);
}

static uint32_t ext_url_hash(const char *s)
{
    uint32_t h = 2166136261u;            /* FNV-1a：每条请求一次，nanos 级 */
    for (; s && *s; ++s) { h ^= (unsigned char)*s; h *= 16777619u; }
    return h;
}

/* 从被叫号取缓存前缀（app 路径与同步路由路径共用同一规则） */
static void ext_prefix_from_dest(const char *num, char *out, size_t cap)
{
    int n = g_prefix_len;
    size_t len = strlen(num ? num : "");
    if (n <= 0 || (size_t)n > len) n = (int)len;
    if (n <= 0) { snprintf(out, cap, "*"); return; }
    snprintf(out, cap, "%.*s", n, num);
}

/* 被叫号前缀：chan_var destination_number 优先，退化用 dp_target 的 user 部分 */
static void ext_prefix_of(app_ctx_t *c, char *out, size_t cap,
                          char *dest_out, size_t dest_cap)
{
    dest_out[0] = '\0';
    char num[64] = {0};
    if (c->vars && chan_var_get(c->vars, -1, "destination_number",
                                num, sizeof(num)) == NSBC_OK && num[0]) {
        /* ok */
    } else {
        const char *t = c->dp_target ? c->dp_target : "";
        const char *slash = strrchr(t, '/');
        snprintf(num, sizeof(num), "%s", slash ? slash + 1 : t);
    }
    snprintf(dest_out, dest_cap, "%s", num);
    ext_prefix_from_dest(num, out, cap);
}

/* 懒启动：只有真的要抓取时才建线程池。
 * enabled=0 / 纯缓存命中 / 规则未引用 ext_http 时，进程里零额外线程。
 * 池大小 = min(config workers, nproc-1)，小栈 512KB，线程内 nice(+5) 让路 reactor。 */
static void ext_workers_start(void)
{
    if (g_worker_started || g_stop) return;

    int want = g_worker_n > 0 ? g_worker_n : 1;
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    int cap = (ncpu > 1) ? (int)(ncpu - 1) : 1;
    if (cap > EXT_WORKERS_MAX) cap = EXT_WORKERS_MAX;
    if (want > cap) {
        llog(LOG_NOTICE, "ext_http", "workers %d → capped to %d (nproc=%ld)",
             want, cap, ncpu);
        want = cap;
    }
    if (want < 1) want = 1;

#if EXT_HAVE_CURL
    /* curl 全局初始化必须单线程先行（非线程安全），不能在 worker 内做 */
    curl_global_init(CURL_GLOBAL_DEFAULT);
#endif

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, EXT_STACK_SIZE);

    int n = 0;
    for (int i = 0; i < want; ++i) {
        if (pthread_create(&g_workers[n], &attr, ext_worker_main, NULL) == 0)
            n++;
        else
            llog(LOG_ERR, "ext_http", "worker[%d] create failed", i);
    }
    pthread_attr_destroy(&attr);

    if (n > 0) {
        g_worker_started = 1;
        g_worker_n = n;
        llog(LOG_NOTICE, "ext_http", "worker pool started: %d threads (stack=%dKB)",
             n, EXT_STACK_SIZE / 1024);
    }
}

static int ext_enqueue(app_ctx_t *c, const char *key, const char *url,
                       const char *caller, const char *dest,
                       int want_resume)
{
    ext_job_t *j = (ext_job_t *)calloc(1, sizeof(*j));
    if (!j) return 0;

    snprintf(j->key, sizeof(j->key), "%s", key);
    snprintf(j->url, sizeof(j->url), "%s", url ? url : g_url);
    snprintf(j->caller, sizeof(j->caller), "%s", caller ? caller : "");
    snprintf(j->dest, sizeof(j->dest), "%s", dest ? dest : "");
    snprintf(j->layer, sizeof(j->layer), "%s", c->dp_layer ? c->dp_layer : "");
    snprintf(j->profile, sizeof(j->profile), "%s",
             c->dp_profile ? c->dp_profile : "");
    snprintf(j->target, sizeof(j->target), "%s", c->dp_target ? c->dp_target : "");
    j->prio = c->dp_prio;
    j->call_key = c->call_key;

    if (want_resume && c->dp_rule && c->dp_rule->app_chain_n > 0) {
        j->chain_n = c->dp_rule->app_chain_n;
        j->chain = (dp_app_action_t *)calloc(j->chain_n, sizeof(dp_app_action_t));
        if (!j->chain) { free(j); return 0; }
        memcpy(j->chain, c->dp_rule->app_chain,
               j->chain_n * sizeof(dp_app_action_t));
        j->rule_id = c->dp_rule->id;
        j->resume_idx = c->dp_idx + 1;
        j->want_resume = 1;
    }

    if (j->call_key && b2b_call_is_alive(j->call_key)) {
        b2b_call_t *bc = (b2b_call_t *)j->call_key;
        b2b_call_ref(bc);
        j->has_cref = 1;
        snprintf(j->call_id, sizeof(j->call_id), "%s", bc->leg[0].callid);
    }

    ext_workers_start();   /* 懒启动：首个真实抓取时才建线程池 */

    pthread_mutex_lock(&g_lock);
    if (g_pending_n >= g_queue_cap) {
        pthread_mutex_unlock(&g_lock);
        llog(LOG_WARN, "ext_http", "queue full(%d) — drop key=%s，本通走本地路由",
             g_queue_cap, j->key);
        ext_job_free(j);   /* 配对 b2b_call_put，防呼叫引用泄漏 */
        return 0;
    }
    j->next = g_pending;
    g_pending = j;
    g_pending_n++;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_lock);
    return 1;
}

/* ================================================================
 * drain（reactor 线程）：应用决策 + 续跑 app_chain
 * ================================================================ */

static void ext_resume_job(ext_job_t *j)
{
    if (!j->want_resume || !j->call_key || !j->chain || !g_tw) return;

    b2b_call_t *bc = (b2b_call_t *)j->call_key;
    if (j->has_cref &&
        (__atomic_load_n(&bc->dead, __ATOMIC_ACQUIRE) || !b2b_call_is_alive(bc))) {
        llog(LOG_DEBUG, "ext_http", "call gone before resume key=%s", j->key);
        __atomic_add_fetch(&g_st_resume_gone, 1, __ATOMIC_RELAXED);
        return;
    }

    /* 决策变量落盘（bc->vars 即本呼叫的通道变量，reactor 线程内写安全） */
    ext_apply(bc->vars, &j->d);

    dp_rule_t rtmp;
    memset(&rtmp, 0, sizeof(rtmp));
    rtmp.id = j->rule_id;
    rtmp.app_chain = j->chain;
    rtmp.app_chain_n = j->chain_n;

    /* 复用 dp_sleep 的续跑路径：1ms 后从 resume_idx 继续执行剩余 app_chain */
    int rc = dp_sleep_add(g_tw, j->call_key, &rtmp, j->resume_idx, 1);
    if (rc == NSBC_OK)
        __atomic_add_fetch(&g_st_resume, 1, __ATOMIC_RELAXED);
    else
        llog(LOG_WARN, "ext_http", "resume arm failed rc=%d key=%s", rc, j->key);
}

static void ext_drain_once(void)
{
    ext_job_t *list;

    pthread_mutex_lock(&g_lock);
    list = g_done;
    g_done = NULL;
    pthread_mutex_unlock(&g_lock);

    while (list) {
        ext_job_t *j = list;
        list = j->next;
        j->next = NULL;
        llog(LOG_DEBUG, "ext_http", "drain key=%s action=%d resume=%d",
             j->key, j->d.action, j->want_resume);
        ext_resume_job(j);
        ext_job_free(j);
    }
}

/* 20ms 心跳：drain 一轮后重新挂自己（始终在 reactor 线程执行） */
static void ext_drain_cb(uint64_t now_ms, void *arg)
{
    (void)arg;
    ext_drain_once();
    if (g_tw && !g_stop) {
        tw_node_init(&g_drain_node);
        if (tw_add(g_tw, &g_drain_node, now_ms + EXT_DRAIN_MS,
                   ext_drain_cb, NULL) == NSBC_OK)
            g_drain_armed = 1;
    }
}

/* 供外部（reactor 主循环/测试）主动驱动一轮，便于无 tw 环境集成 */
void dp_ext_http_drain(void)
{
    ext_drain_once();
}

/* ================================================================
 * app 入口
 * ================================================================ */

static app_rc_t ext_http_exec(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!c || !g_enabled) return APP_RC_OK;

    char key[EXT_KEY_MAX];
    char dest[64];
    char caller[64] = {0};
    char rule_url[EXT_URL_MAX];
    char alias[EXT_KEY_MAX];
    char prefix[EXT_KEY_MAX];

    /* data 可带本规则专用 URL（web 端按规则配不同决策服务） */
    ext_parse_data(data, rule_url, sizeof(rule_url), alias, sizeof(alias));
    const char *url = rule_url[0] ? rule_url : g_url;
    if (!url[0]) return APP_RC_OK;

    ext_prefix_of(c, prefix, sizeof(prefix), dest, sizeof(dest));

    /* 缓存 key 带 URL 指纹：同一号段在不同规则指向不同服务时互不污染 */
    if (alias[0])
        snprintf(key, sizeof(key), "%08x:%s", ext_url_hash(url), alias);
    else
        snprintf(key, sizeof(key), "%08x:%s", ext_url_hash(url), prefix);

    if (c->vars)
        (void)chan_var_get(c->vars, -1, "caller_id_number", caller, sizeof(caller));

    ext_decision_t d;
    if (ext_cache_get(key, &d)) {
        __atomic_add_fetch(&g_st_hit, 1, __ATOMIC_RELAXED);
        ext_apply(c->vars, &d);
        return APP_RC_OK;
    }
    __atomic_add_fetch(&g_st_miss, 1, __ATOMIC_RELAXED);

    if (!g_wait_mode || !c->dp_rule || !g_tw) {
        /* skip 模式：不阻塞本通，异步预热缓存，下一通同 key 即可命中 */
        if (ext_enqueue(c, key, url, caller, dest, 0))
            __atomic_add_fetch(&g_st_prefetch, 1, __ATOMIC_RELAXED);
        else
            __atomic_add_fetch(&g_st_enq_drop, 1, __ATOMIC_RELAXED);
        llog(LOG_DEBUG, "ext_http", "cache miss key=%s → local route", key);
        return APP_RC_OK;
    }

    if (!ext_enqueue(c, key, url, caller, dest, 1)) {
        __atomic_add_fetch(&g_st_enq_drop, 1, __ATOMIC_RELAXED);
        llog(LOG_WARN, "ext_http", "enqueue failed key=%s → local route", key);
        return APP_RC_OK;
    }
    __atomic_add_fetch(&g_st_wait, 1, __ATOMIC_RELAXED);
    return APP_RC_PENDING;   /* worker 完成后由 drain 续跑 app_chain */
}

/* ================================================================
 * 生命周期
 * ================================================================ */

int dp_ext_http_register(app_reg_t *reg)
{
    if (!reg) return NSBC_INVAL;
    if (g_registered && g_reg == reg) return NSBC_OK;

    ext_cfg_load();
    /* 关闭时也注册（exec 内直接返回 OK）——避免 reload 里引用了 ext_http 时
     * 被当成 unknown app 导致整条 app_chain FAILED。 */
    if (!g_enabled)
        llog(LOG_INFO, "ext_http", "disabled (dialplan.ext_http.enabled=0) — app 空转");

    app_desc_t desc;
    memset(&desc, 0, sizeof(desc));
    snprintf(desc.name, sizeof(desc.name), "ext_http");
    snprintf(desc.help, sizeof(desc.help),
             "外置路由决策：POST 上下文到 URL，结果落通道变量");
    desc.fn = ext_http_exec;
    desc.ud = NULL;
    int rc = app_register(reg, &desc);
    if (rc != NSBC_OK) {
        llog(LOG_WARN, "ext_http", "app_register rc=%d", rc);
        return rc;
    }
    g_reg = reg;
    g_registered = 1;

    if (g_tw && !g_drain_armed) {
        tw_node_init(&g_drain_node);
        if (tw_add(g_tw, &g_drain_node, nsbc_now_ms() + EXT_DRAIN_MS,
                   ext_drain_cb, NULL) == NSBC_OK)
            g_drain_armed = 1;
        else
            llog(LOG_WARN, "ext_http", "drain timer arm failed — wait 模式不可用");
    }

    /* enabled=0 时零线程：不建 worker、不占 CPU/内存，也不打扰既有呼叫业务 */
    if (g_enabled)
        ext_workers_start();

    llog(LOG_NOTICE, "ext_http", "app registered (on_miss=%s worker=%d tw=%d)",
         g_wait_mode ? "wait" : "skip", g_worker_started, g_tw ? 1 : 0);
    return NSBC_OK;
}

void dp_ext_http_stop(void)
{
    if (g_worker_started) {
        pthread_mutex_lock(&g_lock);
        g_stop = 1;
        pthread_cond_broadcast(&g_cond);   /* 唤醒池内所有 worker */
        pthread_mutex_unlock(&g_lock);
        int n = g_worker_n;
        for (int i = 0; i < n; ++i)
            pthread_join(g_workers[i], NULL);
        g_worker_started = 0;
        g_worker_n = 0;
#if EXT_HAVE_CURL
        curl_global_cleanup();             /* 所有 worker 退出后再清理 */
#endif
    }
    ext_job_t *j = g_pending;
    while (j) { ext_job_t *n2 = j->next; ext_job_free(j); j = n2; }
    g_pending = NULL;
    g_pending_n = 0;
    j = g_done;
    while (j) { ext_job_t *n2 = j->next; ext_job_free(j); j = n2; }
    g_done = NULL;
}

/* ================================================================
 * 同步路由咨询：dialplan 规则 target = external:<url>
 *
 * 语义等价 FreeSWITCH mod_xml_curl —— 呼入命中规则后，把"下一步做什么"
 * 交给外部应用决定，再按返回的 target 继续走 NSBC 自己的路由。
 *
 * 在信令线程同步调用，因此三重保护：
 *   1) 短超时（resolve_timeout_ms，默认 200ms）
 *   2) 复用决策缓存（命中即 0 网络开销，与 app 路径共享 key）
 *   3) 失败/无 target 一律拒呼 —— 宁可拒绝也不误路由
 * ================================================================ */
int dp_ext_http_resolve(const char *url_in, const char *caller, const char *dest,
                        const char *profile,
                        char *target_out, size_t tcap,
                        char *dst_out, size_t dcap,
                        char *cause_out, size_t ccap)
{
    if (target_out && tcap) target_out[0] = '\0';
    if (dst_out && dcap)    dst_out[0] = '\0';
    if (cause_out && ccap)  cause_out[0] = '\0';

    const char *url = (url_in && url_in[0]) ? url_in : g_url;
    /* 规则通过 target=external:<url> 显式给出 URL → 视为该规则主动启用，
     * 不受 dialplan.ext_http.enabled 全局开关限制
     * （否则默认 enabled=0 时拨 4444 会被 fail-closed 拒呼）。
     * 未带 URL 时才要求全局 enabled=1 且已配置默认 url。 */
    int explicit_url = (url_in && url_in[0]);
    if (!url || !url[0] || (!explicit_url && !g_enabled)) {
        llog(LOG_WARN, "ext_http", "resolve: disabled or no url "
             "(dialplan.ext_http.enabled/url 未配) → 拒呼");
        return NSBC_ERR;
    }

    char prefix[EXT_KEY_MAX];
    char key[EXT_KEY_MAX];
    ext_prefix_from_dest(dest ? dest : "", prefix, sizeof(prefix));
    snprintf(key, sizeof(key), "%08x:%s", ext_url_hash(url), prefix);

    ext_decision_t d;
    if (ext_cache_get(key, &d)) {
        __atomic_add_fetch(&g_st_resolve_hit, 1, __ATOMIC_RELAXED);
    } else {
        ext_job_t j;
        memset(&j, 0, sizeof(j));
        snprintf(j.key, sizeof(j.key), "%s", key);
        snprintf(j.url, sizeof(j.url), "%s", url);
        snprintf(j.caller, sizeof(j.caller), "%s", caller ? caller : "");
        snprintf(j.dest, sizeof(j.dest), "%s", dest ? dest : "");
        snprintf(j.profile, sizeof(j.profile), "%s", profile ? profile : "");
        j.timeout_ms = g_resolve_timeout_ms;   /* 信令线程：短超时 */
        if (ext_http_post(&j, &d) != 0) {
            __atomic_add_fetch(&g_st_resolve_fail, 1, __ATOMIC_RELAXED);
            llog(LOG_WARN, "ext_http", "resolve FAIL url=%s dst=%s → 拒呼",
                 url, dest ? dest : "");
            return NSBC_ERR;
        }
        pthread_mutex_lock(&g_lock);
        ext_cache_put_locked(key, &d);
        pthread_mutex_unlock(&g_lock);
    }

    if (d.action == EXT_ACT_DENY) {
        if (cause_out && ccap)
            snprintf(cause_out, ccap, "%s", d.cause[0] ? d.cause : "603");
        __atomic_add_fetch(&g_st_resolve, 1, __ATOMIC_RELAXED);
        llog(LOG_NOTICE, "ext_http", "resolve: DENY cause=%s dst=%s",
             d.cause[0] ? d.cause : "603", dest ? dest : "");
        return NSBC_ERR;
    }
    if (target_out && tcap) snprintf(target_out, tcap, "%s", d.target);
    if (dst_out && dcap)    snprintf(dst_out, dcap, "%s", d.dst);
    __atomic_add_fetch(&g_st_resolve, 1, __ATOMIC_RELAXED);
    llog(LOG_NOTICE, "ext_http", "resolve: target='%s' dst='%s' key=%s",
         d.target, d.dst[0] ? d.dst : (dest ? dest : ""), key);
    return NSBC_OK;
}

/* ================================================================
 * 运行时管理 API（MI 风格：ESL `api ext_http stats|flush|url`）
 * ================================================================ */

void dp_ext_http_stats(dp_ext_http_stat_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->hit         = __atomic_load_n(&g_st_hit, __ATOMIC_RELAXED);
    out->miss        = __atomic_load_n(&g_st_miss, __ATOMIC_RELAXED);
    out->prefetch    = __atomic_load_n(&g_st_prefetch, __ATOMIC_RELAXED);
    out->wait        = __atomic_load_n(&g_st_wait, __ATOMIC_RELAXED);
    out->fail        = __atomic_load_n(&g_st_fail, __ATOMIC_RELAXED);
    out->resume      = __atomic_load_n(&g_st_resume, __ATOMIC_RELAXED);
    out->resume_gone = __atomic_load_n(&g_st_resume_gone, __ATOMIC_RELAXED);
    out->enq_drop    = __atomic_load_n(&g_st_enq_drop, __ATOMIC_RELAXED);
    out->resolve      = __atomic_load_n(&g_st_resolve, __ATOMIC_RELAXED);
    out->resolve_hit  = __atomic_load_n(&g_st_resolve_hit, __ATOMIC_RELAXED);
    out->resolve_fail = __atomic_load_n(&g_st_resolve_fail, __ATOMIC_RELAXED);
    out->cache_size  = EXT_CACHE_N;
    out->enabled     = g_enabled;
    out->wait_mode   = g_wait_mode;
    snprintf(out->url, sizeof(out->url), "%s", g_url);

    uint64_t now = nsbc_now_ms();
    int64_t used = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < EXT_CACHE_N; ++i) {
        if (g_cache[i].used && g_cache[i].expire_ms > now) ++used;
    }
    pthread_mutex_unlock(&g_lock);
    out->cache_used = used;
}

int dp_ext_http_flush(void)
{
    uint64_t now = nsbc_now_ms();
    int n = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < EXT_CACHE_N; ++i) {
        if (g_cache[i].used && g_cache[i].expire_ms > now) ++n;
        memset(&g_cache[i], 0, sizeof(g_cache[i]));
    }
    g_cache_rr = 0;
    pthread_mutex_unlock(&g_lock);
    llog(LOG_NOTICE, "ext_http", "cache flushed: %d entries", n);
    return n;
}

int dp_ext_http_override_url(const char *url)
{
    if (!url) return NSBC_INVAL;
    if (url[0] && strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0)
        return NSBC_INVAL;
    if (strlen(url) >= sizeof(g_url)) return NSBC_INVAL;
    snprintf(g_url, sizeof(g_url), "%s", url);
    g_enabled = url[0] ? 1 : 0;
    llog(LOG_NOTICE, "ext_http", "runtime url override: %s (enabled=%d)",
         url[0] ? url : "(empty)", g_enabled);
    return NSBC_OK;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
