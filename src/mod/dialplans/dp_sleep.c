/* dp_sleep.c — Dialplan 非阻塞 Sleep（§7 2026-10-15）
 *
 * 设计：
 *   - 静态全局 app_reg_t（dp_sleep_init 时创建 + app_builtin_register）
 *   - dp_sleep_add：分配 state → 拷贝 rule（防 DP reload 失效）→ tw_add
 *   - tw 回调：dp_sleep_resume_cb → 手动继续执行 app_chain 从 resume_idx
 *   - dp_sleep_cancel：链表找 call_key → tw_del → 配对释放引用
 *   - 线程安全：g_sleep_lock 保护 g_sleep_head 链表与 on_list/cancelled 状态；
 *     状态引用计数（list ref + timer ref）保证 tw_del 与在途回调并发时无 double-free/UAF；
 *     持有 b2b_call_ref 并在恢复前校验 dead/magic，呼叫挂断（ivr_glue_call_cleanup 钩子）取消。
 */

#include "dp_sleep.h"
#include "app_ctx.h"
#include "app_registry.h"
#include "b2bua.h"
#include "log.h"
#include "nsbc_common.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* ================================================================
 * 静态全局：app_reg + 待恢复链表
 * ================================================================ */

static app_reg_t *g_app_reg = NULL;

typedef struct dp_sleep_state {
    nsbc_node_t link;
    void       *call_key;       /* b2b_call_t* — 不透明，唯一 key */
    tw_t       *tw;             /* 原 tw 指针，供 tw_del 用 */
    tw_node_t   node;           /* timer_wheel 节点 */
    int         ms;
    uint64_t    start_ms;
    size_t      resume_idx;     /* 恢复后从 app_chain[resume_idx] 继续 */
    uint32_t    rule_id;
    size_t      app_chain_n;
    dp_app_action_t *app_chain; /* malloc 深拷贝内联 app/data 数组 */
    int         refcnt;         /* 原子引用计数：list ref（1）+ timer ref（每次成功 tw_add 前 +1） */
    int         on_list;        /* 以下字段由 g_sleep_lock 保护 */
    int         cancelled;
    int         has_cref;       /* 是否持有 call_key 的 b2b_call_ref（释放配对） */
    char        call_id[DLG_CALLID_MAX];
} dp_sleep_state_t;

static dp_sleep_state_t *g_sleep_head = NULL;
static pthread_mutex_t g_sleep_lock = PTHREAD_MUTEX_INITIALIZER;

/* ================================================================
 * 引用计数与链表（持 g_sleep_lock 期间绝不 unref/free/put call）
 * ================================================================ */

static void sleep_state_ref(dp_sleep_state_t *s)
{
    __atomic_add_fetch(&s->refcnt, 1, __ATOMIC_ACQ_REL);
}

static void sleep_state_unref(dp_sleep_state_t *s)
{
    if (!s) return;
    if (__atomic_sub_fetch(&s->refcnt, 1, __ATOMIC_ACQ_REL) == 0) {
        if (s->app_chain) free(s->app_chain);
        if (s->has_cref && s->call_key)
            b2b_call_put((b2b_call_t *)s->call_key);
        free(s);
    }
}

/* 调用方持 g_sleep_lock */
static void sleep_state_push_locked(dp_sleep_state_t *s)
{
    s->link.next = (nsbc_node_t *)g_sleep_head;
    g_sleep_head = s;
    s->on_list = 1;
}

/* 调用方持 g_sleep_lock */
static void sleep_state_remove_locked(dp_sleep_state_t *s)
{
    dp_sleep_state_t **pp = &g_sleep_head;
    while (*pp && *pp != s) pp = (dp_sleep_state_t **)&(*pp)->link.next;
    if (*pp) *pp = (dp_sleep_state_t *)s->link.next;
}

static dp_sleep_state_t *sleep_state_find_locked(void *call_key)
{
    for (dp_sleep_state_t *s = g_sleep_head; s;
         s = (dp_sleep_state_t *)s->link.next) {
        if (s->on_list && !s->cancelled && s->call_key == call_key) return s;
    }
    return NULL;
}

/* 精确取消指定 state（不按 call_key 匹配，防止误取消同呼叫的新 sleep）。
 * 返回 1 表示本次摘下了链表引用。 */
static int sleep_state_cancel_specific(dp_sleep_state_t *s)
{
    int owned;
    int log_ms;
    uint64_t elapsed_ms;

    pthread_mutex_lock(&g_sleep_lock);
    owned = s->on_list;
    if (owned) {
        s->cancelled = 1;
        sleep_state_remove_locked(s);
        s->on_list = 0;
        log_ms = s->ms;
        elapsed_ms = nsbc_now_ms() - s->start_ms;
    } else {
        log_ms = 0;
        elapsed_ms = 0;
    }
    pthread_mutex_unlock(&g_sleep_lock);

    if (!owned)
        return 0;

    llog(LOG_DEBUG, "dp_sleep", "cancelled: call_key=%p (sl=%dms elapsed=%llums)",
         s->call_key, log_ms, (unsigned long long)elapsed_ms);
    /* tw_del 返回 1 表示节点已从时间轮真实摘除，回调不会执行，timer ref 归我们释放；
     * 返回 0 说明回调已被 tw_advance 摘出即将/正在执行，timer ref 由回调退出时释放。 */
    if (tw_del(s->tw, &s->node))
        sleep_state_unref(s);
    sleep_state_unref(s);   /* list ref（之后不再触碰 s） */
    return 1;
}

/* ================================================================
 * timer_wheel 回调 —— 从 resume_idx 继续执行 app_chain
 * ================================================================ */

static int dp_sleep_call_alive(const dp_sleep_state_t *s)
{
    if (!s->call_key)
        return 0;
    if (s->has_cref) {
        b2b_call_t *c = (b2b_call_t *)s->call_key;
        if (__atomic_load_n(&c->dead, __ATOMIC_ACQUIRE) || !b2b_call_is_alive(c))
            return 0;
    }
    return 1;
}

static void dp_sleep_resume_cb(uint64_t now_ms, void *arg)
{
    (void)now_ms;
    dp_sleep_state_t *s = (dp_sleep_state_t *)arg;
    if (!s) return;

    int own_list;
    int cancelled;
    pthread_mutex_lock(&g_sleep_lock);
    own_list = s->on_list;
    if (s->on_list) {
        sleep_state_remove_locked(s);
        s->on_list = 0;
    }
    cancelled = s->cancelled;
    pthread_mutex_unlock(&g_sleep_lock);

    if (!own_list) {
        /* 已被 cancel/add/fini 摘链并释放 list ref：本回调只持有 timer ref，
         * 释放 timer ref 后 s 可能立即释放，必须直接返回不再触碰。 */
        sleep_state_unref(s);
        return;
    }
    if (cancelled) {
        /* 防御路径（正常实现中 cancelled 与摘链在同一锁内完成，不会同时出现） */
        sleep_state_unref(s);   /* timer ref */
        sleep_state_unref(s);   /* list ref */
        return;
    }

    /* own_list=1：list ref 与 timer ref 均归本回调。先释放 timer ref，保留 list ref 保活 s。 */
    sleep_state_unref(s);

    llog(LOG_DEBUG, "dp_sleep", "resume: call_key=%p chain_n=%zu resume_idx=%zu",
         s->call_key, s->app_chain_n, s->resume_idx);

    /* 手动继续：从 resume_idx 开始逐个 app_execute（全部为已去阻塞的短平快内建 app）。
     * 若呼叫在 sleep 期间已挂断/销毁，立即停止，不对已终止或复用呼叫做跨呼叫操作。 */
    if (!dp_sleep_call_alive(s) || !g_app_reg || !s->app_chain) {
        sleep_state_unref(s);
        return;
    }

    app_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.call_key = s->call_key;
    /* leg / vars 等后续扩展 */

    for (size_t i = s->resume_idx; i < s->app_chain_n; ++i) {
        const dp_app_action_t *a = &s->app_chain[i];
        if (!dp_sleep_call_alive(s))
            break;
        app_rc_t rc = APP_RC_OK;
        int rc2 = app_execute(g_app_reg, a->app, &ctx, a->data, &rc);
        if (rc2 != NSBC_OK) {
            llog(LOG_WARN, "dp_sleep", "resume[%zu] unknown app '%s'", i, a->app);
            break;
        }
        if (rc == APP_RC_PENDING) {
            if (strcmp(a->app, "sleep") == 0) {
                /* 链中再次 sleep：按本次新请求的 ms 重新挂定时器（修复沿用旧 ms 的缺陷）。
                 * dp_sleep_add 内部深拷贝 app_chain 并自持新引用，s 随后安全释放。 */
                int nms = a->data[0] ? atoi(a->data) : 0;
                if (nms > 0) {
                    dp_rule_t rtmp;
                    memset(&rtmp, 0, sizeof(rtmp));
                    rtmp.id = s->rule_id;
                    rtmp.app_chain = s->app_chain;
                    rtmp.app_chain_n = s->app_chain_n;
                    int src_rc = dp_sleep_add(s->tw, s->call_key, &rtmp,
                                              i + 1, nms);
                    if (src_rc != NSBC_OK) {
                        llog(LOG_WARN, "dp_sleep", "re-arm sleep failed rc=%d", src_rc);
                        break;
                    }
                    sleep_state_unref(s);
                    return;
                }
                /* ms<=0 的 sleep 直接跳过继续后续 app */
                continue;
            }
            break;
        }
        if (rc == APP_RC_FAILED || rc == APP_RC_HANGUP ||
            rc == APP_RC_HANDOFF_SILENT)
            break;
    }
    sleep_state_unref(s);   /* 释放 list ref */
}

/* ================================================================
 * 公开 API
 * ================================================================ */

int dp_sleep_add(tw_t *tw, void *call_key, const dp_rule_t *rule,
                 size_t resume_idx, int ms)
{
    if (!tw || !call_key || !rule || ms <= 0) return NSBC_INVAL;
    if (ms > 600000) ms = 600000;  /* 封顶 10min */

    dp_sleep_state_t *s = (dp_sleep_state_t *)calloc(1, sizeof(*s));
    if (!s) return NSBC_NOMEM;

    s->refcnt = 1;              /* list ref */
    s->call_key = call_key;
    s->tw = tw;
    s->ms = ms;
    s->start_ms = nsbc_now_ms();
    s->resume_idx = resume_idx;
    s->rule_id = rule->id;
    s->app_chain_n = rule->app_chain_n;

    if (rule->app_chain_n > 0 && rule->app_chain) {
        s->app_chain = (dp_app_action_t *)malloc(rule->app_chain_n * sizeof(dp_app_action_t));
        if (!s->app_chain) { free(s); return NSBC_NOMEM; }
        memcpy(s->app_chain, rule->app_chain,
               rule->app_chain_n * sizeof(dp_app_action_t));
        for (size_t i = 0; i < s->app_chain_n; ++i) {
            s->app_chain[i].app[APP_NAME_MAX - 1] = '\0';
            s->app_chain[i].data[sizeof(s->app_chain[i].data) - 1] = '\0';
        }
    }

    /* 持有 call 引用：即使呼叫中途 call_destroy 归还 slab 前未完成，也能保证指针内存有效，
     * 配合回调中的 dead/magic 检查杜绝 UAF 与跨呼叫误操作。 */
    if (b2b_call_is_alive(call_key)) {
        b2b_call_t *c = (b2b_call_t *)call_key;
        b2b_call_ref(c);
        s->has_cref = 1;
        snprintf(s->call_id, sizeof(s->call_id), "%s", c->leg[0].callid);
    }

    tw_node_init(&s->node);

    /* 锁内原子替换同 call_key 的旧 sleep（锁外再 tw_del/unref 旧 state） */
    pthread_mutex_lock(&g_sleep_lock);
    dp_sleep_state_t *prev = sleep_state_find_locked(call_key);
    if (prev) {
        prev->cancelled = 1;
        sleep_state_remove_locked(prev);
        prev->on_list = 0;
    }
    sleep_state_push_locked(s);
    pthread_mutex_unlock(&g_sleep_lock);

    if (prev) {
        /* prev 已在锁内摘链标记取消：锁外完成 tw_del 与 timer/list 引用配对释放 */
        if (tw_del(prev->tw, &prev->node))
            sleep_state_unref(prev);    /* timer ref */
        sleep_state_unref(prev);        /* list ref */
    }

    /* 先持 timer ref 再 tw_add，消除 tw_add 成功后立即触发与加引用之间的竞态 */
    sleep_state_ref(s);
    int rc = tw_add(tw, &s->node, s->start_ms + (uint64_t)ms,
                    dp_sleep_resume_cb, s);
    if (rc != NSBC_OK) {
        sleep_state_unref(s);   /* tw_add 失败，归还预持的 timer ref */
        sleep_state_cancel_specific(s); /* 从链表摘除并释放 list ref（内含 timer tw_del=0 不重复减） */
        return rc;
    }

    llog(LOG_DEBUG, "dp_sleep", "armed: call_key=%p ms=%d resume_idx=%zu",
         call_key, ms, resume_idx);
    return NSBC_OK;
}

int dp_sleep_cancel(void *call_key)
{
    if (!call_key) return 0;
    /* 查找与摘链必须在同一次锁内完成：解锁后再用裸指针找 s 会被并发 cancel 释放 */
    int found;
    pthread_mutex_lock(&g_sleep_lock);
    dp_sleep_state_t *s = sleep_state_find_locked(call_key);
    if (s) {
        s->cancelled = 1;
        sleep_state_remove_locked(s);
        s->on_list = 0;
        found = 1;
    } else {
        found = 0;
    }
    pthread_mutex_unlock(&g_sleep_lock);
    if (!found) return 0;

    if (tw_del(s->tw, &s->node))
        sleep_state_unref(s);   /* timer ref（回调不会执行） */
    sleep_state_unref(s);       /* list ref */
    return 1;
}

int dp_sleep_active(void *call_key)
{
    if (!call_key) return 0;
    pthread_mutex_lock(&g_sleep_lock);
    int found = sleep_state_find_locked(call_key) != NULL;
    pthread_mutex_unlock(&g_sleep_lock);
    return found;
}

/* ================================================================
 * init / fini
 * ================================================================ */

void dp_sleep_init(void)
{
    if (g_app_reg) return;
    int rc = app_reg_create(&g_app_reg);
    if (rc != NSBC_OK) {
        llog(LOG_ERR, "dp_sleep", "app_reg_create rc=%d", rc);
        return;
    }
    app_builtin_register(g_app_reg);
    llog(LOG_NOTICE, "dp_sleep", "init: app_reg ready (apps=%d)",
         app_count(g_app_reg));

    /* §8: 绑定 ctx 槽位让 oam 层（call_commands / uuid_break）能调
     *      dp_sleep_cancel / dp_sleep_active 而不反向 include mod 层头。
     *      pb_stop_if_playing 在 media 模块初始化时绑定。 */
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (ctx) {
        ctx->dp_sleep_cancel = dp_sleep_cancel;
        ctx->dp_sleep_active = dp_sleep_active;
    }
}

void dp_sleep_fini(void)
{
    /* 在锁内摘出整条链表并标记取消，锁外统一 tw_del 与释放引用 */
    pthread_mutex_lock(&g_sleep_lock);
    dp_sleep_state_t *s = g_sleep_head;
    g_sleep_head = NULL;
    for (dp_sleep_state_t *p = s; p; p = (dp_sleep_state_t *)p->link.next) {
        p->on_list = 0;
        p->cancelled = 1;
    }
    pthread_mutex_unlock(&g_sleep_lock);

    while (s) {
        dp_sleep_state_t *next = (dp_sleep_state_t *)s->link.next;
        if (tw_del(s->tw, &s->node))
            sleep_state_unref(s);   /* timer ref */
        sleep_state_unref(s);       /* list ref */
        s = next;
    }
    if (g_app_reg) { app_reg_destroy(g_app_reg); g_app_reg = NULL; }
}

app_reg_t *dp_sleep_app_reg(void) { return g_app_reg; }

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
