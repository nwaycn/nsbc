/* Dialplan Application 注册表 + 13 Application 骨架（REQ-DP-APP-001，P0）
 *
 * 本文件分三部分：
 *   Part A: app_registry 骨架（同 cmd_registry.h 模式）
 *   Part B: dp_rule_t.app_chain 辅助（dp_rule_set_app_chain +
 *           dp_execute_app_chain 执行器）
 *   Part C: 13 Application 函数 + 自动注册（模块 init 时一次性登记）
 *
 * P0 实装：answer（调 b2b_answer_call）、set（调 chan_var_set）、sleep（用
 * reactor 时间片释放）。其余 NOTSUP 占位，骨架已齐全、App 注册表可
 * 接线、dp_rule reload 的 JSON→C 转换与 app_chain 遍历逻辑独立可用。
 *  */
#include "app_registry.h"
#include "app_ctx.h"
#include "b2bua.h"
#include "callctrl.h"     /* REQ-AI-TRANSFER-001：CCF_XFER_BLIND 枚举 */
#include "conference.h"   /* app conference <room>@<profile>[:pin] */
#include "dialplan.h"
#include "dp_ext_http.h"  /* ext_http：外置路由决策 app（app_builtin_register 内注册） */
#include "dp_sleep.h"

#include <unistd.h>
#include "ivr.h"           /* ivr_session_start / ivr_profile_find */
#include "log.h"
#include "media_bridge.h"  /* REQ-ORIGINATE-003 &echo as dialplan app: bridge_lookup_relay + rtp_relay_set_echo */
#include "playback_engine.h"
#include "timer_wheel.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdint.h>
#include <sys/socket.h>

#ifdef NSBC_WITH_OPENSSL
#  include "openssl_compat.h"   /* 复用项目 OpenSSL 版本兼容层（1.0.2 ~ 3.5） */
#  include <openssl/tls1.h>     /* SSL_set_tlsext_host_name（SNI） */
#endif

/* ================================================================
 * Part A: app_registry 骨架
 * ================================================================*/

/* 固定槽位条目：槽位地址永不因删除而 swap 移动，槽位仅在 refcnt==0 时回收复用，
 * 因此 refcnt 始终绑定同一 app 条目对象，与表内位置/下标变化彻底解耦。 */
typedef struct app_entry {
    app_desc_t desc;
    int refcnt;
    int unloading;
    int used;
} app_entry_t;

struct app_reg {
    app_entry_t entries[APP_MAX];
    pthread_mutex_t lock;
};

int app_reg_create(app_reg_t **out)
{
    if (!out) return NSBC_INVAL;
    app_reg_t *r = (app_reg_t *)calloc(1, sizeof(*r));
    if (!r) return NSBC_NOMEM;
    pthread_mutex_init(&r->lock, NULL);
    *out = r;
    return NSBC_OK;
}

void app_reg_destroy(app_reg_t *r)
{
    if (!r) return;
    /* 拒绝新调用并有界等待在飞执行退出，避免销毁时线程仍在 fn 内运行 */
    pthread_mutex_lock(&r->lock);
    for (int i = 0; i < APP_MAX; ++i)
        if (r->entries[i].used)
            __atomic_store_n(&r->entries[i].unloading, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&r->lock);

    uint64_t deadline = nsbc_now_ms() + 1000;
    for (;;) {
        int busy = 0;
        for (int i = 0; i < APP_MAX; ++i) {
            if (r->entries[i].used &&
                __atomic_load_n(&r->entries[i].refcnt, __ATOMIC_ACQUIRE) > 0) {
                busy = 1;
                break;
            }
        }
        if (!busy || nsbc_now_ms() >= deadline)
            break;
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000 * 1000 };
        nanosleep(&ts, NULL);
    }

    pthread_mutex_destroy(&r->lock);
    free(r);
}

/* 调用方持 r->lock */
static int app_find_slot_locked(app_reg_t *r, const char *name)
{
    for (int i = 0; i < APP_MAX; ++i) {
        if (r->entries[i].used && r->entries[i].desc.name[0] &&
            strcmp(r->entries[i].desc.name, name) == 0)
            return i;
    }
    return -1;
}

/* 调用方持 r->lock：回收已无引用的退休墓碑槽位，返回可用空槽下标（无则 -1） */
static int app_alloc_slot_locked(app_reg_t *r)
{
    int free_idx = -1;
    for (int i = 0; i < APP_MAX; ++i) {
        if (!r->entries[i].used) {
            if (free_idx < 0) free_idx = i;
            continue;
        }
        if (!r->entries[i].desc.name[0] &&
            __atomic_load_n(&r->entries[i].refcnt, __ATOMIC_ACQUIRE) == 0) {
            r->entries[i].used = 0;
            __atomic_store_n(&r->entries[i].unloading, 0, __ATOMIC_RELEASE);
            if (free_idx < 0) free_idx = i;
        }
    }
    return free_idx;
}

int app_register(app_reg_t *r, const app_desc_t *d)
{
    if (!r || !d || d->name[0] == '\0' || !d->fn) return NSBC_INVAL;
    if (strnlen(d->name, APP_NAME_MAX) >= APP_NAME_MAX) return NSBC_INVAL;
    app_desc_t copy = *d;
    copy.name[APP_NAME_MAX - 1] = '\0';
    copy.help[APP_HELP_MAX - 1] = '\0';

    pthread_mutex_lock(&r->lock);
    int idx = app_find_slot_locked(r, d->name);
    if (idx >= 0) {
        app_entry_t *e = &r->entries[idx];
        if (__atomic_load_n(&e->refcnt, __ATOMIC_ACQUIRE) == 0) {
            /* 无在途执行且槽位不移动：直接原位覆盖安全 */
            e->desc = copy;
            __atomic_store_n(&e->unloading, 0, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&r->lock);
            return NSBC_OK;
        }
        /* 旧 fn 仍在执行：绝不重置其 refcnt。将旧槽转为退休墓碑（摘除名字查找），
         * 新 app 放入新槽位；旧槽等 refcnt 自然归零后由后续注册回收。 */
        int slot = app_alloc_slot_locked(r);
        if (slot < 0) {
            pthread_mutex_unlock(&r->lock);
            return NSBC_NOSPC;
        }
        e->desc.name[0] = '\0';
        __atomic_store_n(&e->unloading, 1, __ATOMIC_RELEASE);
        r->entries[slot].desc = copy;
        r->entries[slot].used = 1;
        __atomic_store_n(&r->entries[slot].refcnt, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&r->entries[slot].unloading, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&r->lock);
        return NSBC_OK;
    }

    int slot = app_alloc_slot_locked(r);
    if (slot < 0) {
        pthread_mutex_unlock(&r->lock);
        return NSBC_NOSPC;
    }
    r->entries[slot].desc = copy;
    r->entries[slot].used = 1;
    __atomic_store_n(&r->entries[slot].refcnt, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&r->entries[slot].unloading, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&r->lock);
    return NSBC_OK;
}

int app_unregister(app_reg_t *r, const char *name)
{
    if (!r || !name) return NSBC_INVAL;
    /* 复用 unload_wait 等待逻辑（5s 默认超时，超时会回滚 unloading=0） */
    return app_registry_unload_wait(r, name, 5000);
}

int app_execute(app_reg_t *r, const char *name, app_ctx_t *c,
                const char *data, app_rc_t *rc_out)
{
    if (!r || !name || !c) return NSBC_INVAL;
    pthread_mutex_lock(&r->lock);
    int idx = app_find_slot_locked(r, name);
    if (idx < 0) {
        pthread_mutex_unlock(&r->lock);
        return NSBC_NOENT;
    }
    if (__atomic_load_n(&r->entries[idx].unloading, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&r->lock);
        return NSBC_BUSY;
    }
    app_fn_t fn = r->entries[idx].desc.fn;
    void *ud = r->entries[idx].desc.ud;
    /* 槽位固定且 refcnt>0 期间绝不复用：解锁执行 fn 后仍对同一槽位递减 */
    __atomic_add_fetch(&r->entries[idx].refcnt, 1, __ATOMIC_ACQ_REL);
    pthread_mutex_unlock(&r->lock);

    app_rc_t rc = fn(c, data ? data : "", ud);

    __atomic_sub_fetch(&r->entries[idx].refcnt, 1, __ATOMIC_ACQ_REL);
    if (rc_out) *rc_out = rc;
    return NSBC_OK;
}

int app_help(app_reg_t *r, const char *prefix,
             int (*io_printf)(void *, const char *, ...), void *ud)
{
    if (!r || !io_printf) return NSBC_INVAL;
    app_desc_t *tmp = (app_desc_t *)malloc(sizeof(*tmp) * APP_MAX);
    if (!tmp) return NSBC_NOMEM;
    int n = 0;
    pthread_mutex_lock(&r->lock);
    for (int i = 0; i < APP_MAX; ++i) {
        if (!r->entries[i].used || !r->entries[i].desc.name[0])
            continue;
        if (prefix && prefix[0] &&
            strncmp(r->entries[i].desc.name, prefix, strlen(prefix)) != 0)
            continue;
        tmp[n++] = r->entries[i].desc;
    }
    pthread_mutex_unlock(&r->lock);

    for (int i = 0; i < n; ++i)
        io_printf(ud, "%-24s %s\n", tmp[i].name, tmp[i].help);
    free(tmp);
    return n;
}

int app_count(app_reg_t *r)
{
    if (!r) return 0;
    int n = 0;
    pthread_mutex_lock(&r->lock);
    for (int i = 0; i < APP_MAX; ++i)
        if (r->entries[i].used && r->entries[i].desc.name[0]) ++n;
    pthread_mutex_unlock(&r->lock);
    return n;
}

/* Phase 1 SAFE1: app_registry_find_inc —— 卸载安全 find + refcnt++
 * 返回稳定槽位索引（-1 表示未找到或正在 unloading），调用方用完调 app_registry_dec。 */
int app_registry_find_inc(app_reg_t *r, const char *name, int *out_slot)
{
    if (!r || !name || !out_slot) return -1;
    pthread_mutex_lock(&r->lock);
    int idx = app_find_slot_locked(r, name);
    if (idx < 0 ||
        __atomic_load_n(&r->entries[idx].unloading, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&r->lock);
        return -1;
    }
    __atomic_add_fetch(&r->entries[idx].refcnt, 1, __ATOMIC_ACQ_REL);
    *out_slot = idx;
    pthread_mutex_unlock(&r->lock);
    return idx;
}

/* Phase 1 SAFE1: app_registry_dec —— 配对 find_inc 使用（槽位在 refcnt>0 期间不复用） */
void app_registry_dec(app_reg_t *r, int slot)
{
    if (!r || slot < 0 || slot >= APP_MAX) return;
    __atomic_sub_fetch(&r->entries[slot].refcnt, 1, __ATOMIC_ACQ_REL);
}

/* Phase 1 SAFE1: app_registry_unload_wait —— 置 unloading=true → 等待 refcnt→0 → 摘槽删除。
 * 超时时必须回滚 unloading=0（按稳定槽位指针，绝不错改其它 app），避免永久拒绝新呼叫。 */
int app_registry_unload_wait(app_reg_t *r, const char *name, int timeout_ms)
{
    if (!r || !name) return NSBC_INVAL;

    int deadline_ms = timeout_ms > 0 ? timeout_ms : 5000;
    uint64_t start_ms = nsbc_now_ms();

    pthread_mutex_lock(&r->lock);
    int idx = app_find_slot_locked(r, name);
    if (idx < 0) {
        pthread_mutex_unlock(&r->lock);
        return NSBC_NOENT;
    }
    app_entry_t *target = &r->entries[idx];   /* 固定槽位地址，全程稳定 */
    app_fn_t orig_fn = target->desc.fn;
    __atomic_store_n(&target->unloading, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&r->lock);

    while (__atomic_load_n(&target->refcnt, __ATOMIC_ACQUIRE) > 0) {
        if (nsbc_now_ms() - start_ms >= (uint64_t)deadline_ms) {
            int rcnt;
            pthread_mutex_lock(&r->lock);
            rcnt = __atomic_load_n(&target->refcnt, __ATOMIC_ACQUIRE);
            /* 仅回滚仍是同一代 app 且仍处于卸载中的槽位，防误伤并发覆盖注册 */
            if (target->used &&
                __atomic_load_n(&target->unloading, __ATOMIC_ACQUIRE) &&
                target->desc.name[0] &&
                strcmp(target->desc.name, name) == 0 &&
                target->desc.fn == orig_fn) {
                __atomic_store_n(&target->unloading, 0, __ATOMIC_RELEASE);
            }
            pthread_mutex_unlock(&r->lock);
            llog(LOG_WARN, "app", "unload timeout '%s' refcnt=%d — rollback unloading=0",
                 name, rcnt);
            return NSBC_BUSY;
        }
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000 * 1000 };
        nanosleep(&ts, NULL);
    }

    pthread_mutex_lock(&r->lock);
    /* refcnt 已归零且槽位仍处卸载态（含被覆盖转为墓碑的情况）→ 安全回收槽位 */
    if (target->used &&
        __atomic_load_n(&target->unloading, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&target->refcnt, __ATOMIC_ACQUIRE) == 0) {
        target->used = 0;
        target->desc.name[0] = '\0';
        target->desc.fn = NULL;
        target->desc.ud = NULL;
        __atomic_store_n(&target->unloading, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&r->lock);
    return NSBC_OK;
}

/* ================================================================
 * Part B: dp_rule_t.app_chain 辅助
 * ================================================================*/

int dp_rule_set_app_chain(dp_rule_t *rule,
                          const dp_app_action_t *chain, size_t n)
{
    if (!rule) return NSBC_INVAL;
    if (rule->app_chain) {
        free(rule->app_chain);
        rule->app_chain = NULL;
        rule->app_chain_n = 0;
    }
    if (n == 0 || !chain)
        return NSBC_OK;
    /* ★ 统一所有权：calloc + memcpy，让 rule 永远持有自己的独立副本。
     * 调用侧的 chain 可以是 static 数组（signaling.c 默认规则）或 calloc（stub_mods.c reload），
     * 但 rule->app_chain 永远指向 calloc 内存 → dp_table_free 里 free() 不会崩。 */
    dp_app_action_t *copy = (dp_app_action_t *)calloc(n, sizeof(*copy));
    if (!copy) return NSBC_NOMEM;
    memcpy(copy, chain, n * sizeof(*copy));
    rule->app_chain = copy;
    rule->app_chain_n = n;
    return NSBC_OK;
}

/* 执行整条 app_chain：逐 app 调用，遇到 FAILED/HANGUP/HANDOFF_SILENT
 * 立即停并返回该 rc；stopped_at 输出停在 index；全部跑完返回 OK。 */
app_rc_t dp_execute_app_chain(app_reg_t *reg, app_ctx_t *ctx,
                              const dp_rule_t *rule, size_t *stopped_at)
{
    if (!reg || !ctx || !rule || rule->app_chain_n == 0)
        return APP_RC_OK;

    app_rc_t rc = APP_RC_OK;
    for (size_t i = 0; i < rule->app_chain_n; ++i) {
        const dp_app_action_t *a = &rule->app_chain[i];
        /* 链上下文：PENDING 类 app 靠这两个字段续跑剩余 app_chain */
        ctx->dp_rule = rule;
        ctx->dp_idx  = i;
        int rc2 = app_execute(reg, a->app, ctx, a->data, &rc);
        if (rc2 != NSBC_OK) {
            rc = APP_RC_FAILED;
            if (stopped_at) *stopped_at = i;
            llog(LOG_WARN, "app", "app_chain[%zu] unknown app '%s'",
                 i, a->app);
            return rc;
        }
        if (rc == APP_RC_PENDING) {
            /* ⏳ sleep / 非阻塞挂起：
             *   a->app 是 "sleep" → a->data 是毫秒字符串 "2000"
             *   这里统一挂 timer（dp_execute_app_chain 持有 rule 指针） */
            if (strcmp(a->app, "sleep") == 0) {
                int ms = a->data[0] ? atoi(a->data) : 0;
                if (ms > 0) {
                    nsbc_ctx_t *c = nsbc_get_ctx();
                    if (c && c->tw) {
                        int s_rc = dp_sleep_add(c->tw, ctx->call_key,
                                                rule, i + 1, ms);
                        if (s_rc != NSBC_OK) {
                            llog(LOG_WARN, "dp", "sleep add failed rc=%d", s_rc);
                            /* timer 挂不上 → 退化为 OK 继续跑下一 app */
                            rc = APP_RC_OK;
                            continue;
                        }
                    } else {
                        llog(LOG_WARN, "dp", "no timer_wheel — skip sleep");
                        rc = APP_RC_OK;
                        continue;
                    }
                } else {
                    /* ms=0 → 直接跳过 sleep，继续下一 app */
                    rc = APP_RC_OK;
                    continue;
                }
            }
            if (stopped_at) *stopped_at = i + 1;
            return APP_RC_PENDING;
        }
        if (rc == APP_RC_FAILED || rc == APP_RC_HANGUP ||
            rc == APP_RC_HANDOFF_SILENT) {
            if (stopped_at) *stopped_at = i;
            return rc;
        }
    }
    return APP_RC_OK;
}

/* ================================================================
 * Part C: 13 Application 骨架
 *
 * P0 实装：answer / set / sleep
 * 其余 NOTSUP 占位，提供函数签名 + 参数白名单校验 + 执行结果
 * APP_RC_FAILED（应用未就绪，Dialplan 执行器自然走下一 prio）。
 * ================================================================*/

/* ---- 公共：校验 call_key 存活 ---- */
static int cv_call_alive(const app_ctx_t *c)
{
    if (!c || !c->call_key) return 0;
    if (!b2b_call_is_alive(c->call_key)) return 0;
    /* call_key 是不透明 b2b_call_t*——我们调 b2b_leg_state 验证：
     * 已终止 leg 返回 LEG_TERMINATED/LEG_TERMINATING */
    leg_state_t la = b2b_leg_state((b2b_call_t *)c->call_key, 0);
    leg_state_t lb = b2b_leg_state((b2b_call_t *)c->call_key, 1);
    return !(la == LEG_TERMINATED || la == LEG_TERMINATING ||
             lb == LEG_TERMINATED || lb == LEG_TERMINATING);
}

/* ---- 1. answer（REQ-DP-APP-001，P0 实装）---- */
static app_rc_t app_answer(app_ctx_t *c, const char *data, void *ud)
{
    (void)data; (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;

    /* §8：若未 PRE_ANSWERED 也未 ANSWERED → 自动隐式 pre_answer */
    char pre_answered[16] = "";
    int pre_done = c->vars &&
                   chan_var_get(c->vars, c->leg, "pre_answered",
                                pre_answered, sizeof(pre_answered)) == NSBC_OK
                   && strcmp(pre_answered, "true") == 0;
    if (!pre_done) {
        b2b_pre_answer_call((b2b_call_t *)c->call_key, 0 /* 隐式：无 SDP */);
        if (c->vars) chan_var_set(c->vars, c->leg, "pre_answered", "true");
    }

    int rc = b2b_answer_call((b2b_call_t *)c->call_key, c->leg, NULL, 0);
    if (rc == NSBC_OK) return APP_RC_OK;
    if (rc == NSBC_NOENT) return APP_RC_OK;  /* 已接通 → answer 幂等 */
    return APP_RC_FAILED;
}

/* ---- 2. bridge（⚠️ DEPRECATED — 路由由 rule.target 字段决定）----
 *
 * ★ 2026-11-15 精简：bridge 在 app_chain 里是纯 no-op。完整路由流程：
 *     resolve_cb(dp_execute) 内部：
 *       ① 拨号规则匹配 → res->target = extension:1000 / gateway:trunk / ...
 *       ② dp_execute_app_chain（执行 app_chain，bridge 在这里是意图标记）
 *       ③ resolve_cb 用 res->target 走路由 → loc_query(ext) / rt_select(trunk)
 *       ④ handle_new_invite 拿到路由结果 → send_invite_b 发 B 腿 INVITE
 *   bridge.data 完全不被使用，target 字段是唯一路由入口。
 *   保留注册只为向后兼容（旧配置 reload 时 bridge app 不会 FAILED 阻塞 chain）。
 *   前端已从 appGroups 下拉中移除 bridge，用户不再能选到。 */
static app_rc_t app_bridge(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud; (void)data;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    /* DEPRECATED：bridge 是纯 no-op，data 完全不被使用。
     * 路由由 rule.target 字段决定，resolve_cb 在 dp_execute 返回后
     * 自动拿 dres.target → loc_query/rt_select → send_invite_b。
     * 放宽校验接受空 data，旧配置 reload 不会 FAILED 阻塞 chain。 */
    llog(LOG_INFO, "app", "app_bridge (DEPRECATED no-op) call=%p — routing handled by rule.target",
         c->call_key);
    return APP_RC_OK;
}

/* ---- §6 pre_answer（Early Media 原语）----
 * 向 A 腿发 183 Session Progress（带 hold SDP），不发 200 OK。
 * data 可为空；暂不支持自定义 hold SDP。 */
static app_rc_t app_pre_answer(app_ctx_t *c, const char *data, void *ud)
{
    (void)data; (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    int rc = b2b_pre_answer_call((b2b_call_t *)c->call_key, 1 /* 显式：183+SDP */);
    if (rc == NSBC_OK) {
        /* 标记通道变量供后续 early media 动作感知 */
        if (c->vars) chan_var_set(c->vars, c->leg, "pre_answered", "true");
        return APP_RC_OK;
    }
    if (rc == NSBC_NOENT) return APP_RC_OK;  /* 已经 pre_answered → 幂等 */
    return APP_RC_FAILED;
}

/* ---- 3. playback（P1 实装，接 pb_engine）----
 * data：WAV 文件路径，支持管道符拼接 "a.wav|b.wav|c.wav"
 * leg 参数：默认向当前执行腿（通常 A 腿）放音；可指定 both。
 * loop：0=播完 EOF 自动 stop，1=循环（MoH）
 *
 * ★ REQ-DP-APP-001 时序：app_chain 在 resolve_cb 同步执行，此刻 relay
 * 尚未建立（offer_hook 要到 send_invite_b 才建），A 腿也没收到 183+SDP。
 * 单文件走 b2b_request_early_media 登记意图，由 new_invite 在 relay ready
 * 后统一执行 183+SDP+pb_start；若 A 腿已 EARLY/CONFIRMED 则直接放音。 */
static app_rc_t app_playback(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    if (!data || data[0] == '\0' || strlen(data) > 256) return APP_RC_FAILED;

    /* 停掉可能在播的（同一个 call_key 只能有一个 pb_ctx） */
    pb_stop_if_playing(c->call_key);

    /* 管道符拼接（in-dialog 队列/MoH 语义，relay 已存在场景）→ 拆数组直接放 */
    if (strchr(data, '|')) {
        char buf[512];
        strncpy(buf, data, sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        const char *list[8];
        int n = 0;
        char *p = buf;
        while (p && n < 8) {
            list[n++] = p;
            p = strchr(p, '|');
            if (p) { *p = '\0'; p++; }
        }
        int rc = pb_start_chain(c->call_key, list, n, c->leg, NULL);
        return rc == NSBC_OK ? APP_RC_OK : APP_RC_FAILED;
    }

    /* 单文件：pre-answer 阶段登记 early media（183+SDP 先行），
     * in-dialog 阶段（A 腿已 EARLY/CONFIRMED）接口内部直接 pb_start
     * ★ stop_on_answer=0：playback 是提示音（工号等），B 腿接通不应打断 */
    int rc = b2b_request_early_media((b2b_call_t *)c->call_key, data,
                                     /*loop=*/0, /*stop_on_answer=*/0);
    if (rc != NSBC_OK) {
        llog(LOG_WARN, "app", "playback early_media rc=%d (call=%p wav=%s)",
             rc, c->call_key, data);
        return APP_RC_FAILED;
    }
    return APP_RC_OK;
}

/* ---- post_playback（接通后放音，与 playback 语义相同但意图不同）----
 * 区别：pre_playback 在 pre_answer 后执行（Early Media 阶段），
 * post_playback 在 answer 后执行（正式接通阶段）。底层调用相同 pb_start，
 * 但 Dialplan 可见性区分让状态机/CDR 能区分阶段。 */
static app_rc_t app_post_playback(app_ctx_t *c, const char *data, void *ud)
{
    /* 与 playback 完全相同——pb_start 不区分阶段 */
    return app_playback(c, data, ud);
}

/* ---- endless_playback（P1 循环播放，uuid_break 可打断）----
 * ★ REQ-DP-APP-001：同 playback 走 early media 登记时序（loop=1）。 */
static app_rc_t app_endless_playback(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    if (!data || data[0] == '\0' || strlen(data) > 256) return APP_RC_FAILED;
    pb_stop_if_playing(c->call_key);
    int rc = b2b_request_early_media((b2b_call_t *)c->call_key, data,
                                     /*loop=*/1, /*stop_on_answer=*/0);
    if (rc != NSBC_OK) {
        llog(LOG_WARN, "app", "endless_playback early_media rc=%d (call=%p wav=%s)",
             rc, c->call_key, data);
        return APP_RC_FAILED;
    }
    return APP_RC_OK;
}

/* ---- ringback（回铃音：接通自动停的循环放音）----
 *
 * 与 playback / endless_playback 的核心区别：
 *   ringback       —— 非阻塞 + 循环放音；B 腿接通（b2bua 收到 200 OK
 *                    LEG_CONFIRMED）时自动 pb_stop_if_playing 停止。
 *                    用于"转分机的同时放回铃音"场景：配在 bridge/transfer
 *                    之前，分机接起瞬间回铃音自动切断。
 *   playback       —— 播完 EOF 自然结束（不会被接通打断）。
 *   endless_playback —— 无限循环直到 uuid_break（MoH 场景）。
 *
 * 用法（dialplan app_chain）：
 *   [{"app":"ringback","data":"/var/sounds/ringback.wav"},
 *    {"app":"bridge","data":"user/1000"}]
 *
 * ★ REQ-DP-APP-001 时序修正（2026-11-13）：
 *   dp_execute 在 resolve_cb 同步执行，此刻 relay 尚未建立（offer_hook
 *   要到 send_invite_b 才建），A 腿也没收到 183+SDP —— 直接 pb_start
 *   的话 A 根本不知道往哪收 RTP。正确 SIP Early Media 时序：
 *     1) 本 app 只登记意图（b2b_request_early_media）
 *     2) new_invite 在 send_invite_b 完成后（relay ready）：
 *        183 Session Progress + SDP answer（A 侧 relay 地址）→ pb_start
 *     3) B 腿 200 OK → LEG_CONFIRMED 的 pb_stop_if_playing 停放音转桥接
 *     4) B 腿 1xx 带 SDP 不透传（A 已有我们的 answer）
 *   ringback 是辅助功能：early_media 登记失败不阻塞 chain（non-fatal）。
 * b2bua.c LEG_CONFIRMED 停放音见 app_ringback 旧注释（仍有效）。 */
static app_rc_t app_ringback(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    if (!data || data[0] == '\0' || strlen(data) > 256) return APP_RC_FAILED;

    /* 同一 call_key 只能有一个 pb_ctx：先停再放 */
    pb_stop_if_playing(c->call_key);

    int rc = b2b_request_early_media((b2b_call_t *)c->call_key, data,
                                     /*loop=*/1, /*stop_on_answer=*/1);
    if (rc != NSBC_OK) {
        llog(LOG_WARN, "app",
             "ringback early_media rc=%d (non-fatal, continuing)", rc);
    }
    return APP_RC_OK; /* 辅助功能，失败不阻塞 chain */
}

/* ---- §8 uuid_break（双模：Dialplan app + ESL api）----
 * 打断当前 Leg 的 playback / sleep / 非阻塞动作。
 * 底层：pb_stop_if_playing + dp_sleep_cancel + esl_event_fire(PAYBACK_STOP)
 * 返回 APP_RC_HANGUP → Dialplan 执行器终止 app_chain。 */
static app_rc_t app_uuid_break(app_ctx_t *c, const char *data, void *ud)
{
    (void)data; (void)ud;
    if (!c || !c->call_key) return APP_RC_FAILED;

    /* 1. 停 playback */
    int pb_rc = pb_stop_if_playing(c->call_key);

    /* 2. 取消 sleep */
    int sl_rc = dp_sleep_cancel(c->call_key);

    /* 3. fire ESL 事件（供外部感知打断） */
    if (c->call_key) {
        nsbc_ctx_t *ctx = nsbc_get_ctx();
        if (ctx && ctx->esl_event_fire) {
            ctx->esl_event_fire("PLAYBACK_STOP", "{\"reason\":\"uuid_break\"}",
                                strlen("{\"reason\":\"uuid_break\"}"));
        }
    }

    llog(LOG_INFO, "app", "uuid_break: call_key=%p pb=%d sleep=%d",
         c->call_key, pb_rc, sl_rc);

    /* uuid_break 本质是"终止整条 app_chain 执行"——返回 HANGUP 语义最贴切
     * （区别于 FAILED 让执行器走下一 prio）。但需求语义是"暂停放音继续通话"，
     * 所以返回 OK 让后续动作继续跑（可再 answer / bridge 等） */
    return APP_RC_OK;
}

/* ---- §8 read（DTMF 收号，P0 占位）----
 * data 格式简化："variable=agent_id,timeout=10000,digits=3"
 * P1 实装：挂 DTMF 事件钩子 + timer_wheel timeout → APP_RC_PENDING →
 *          digit 到达回调 resume → 写 chan_var。
 * P0：返回 FAILED 让执行器跳过（DTMF 检测钩子 P1 接） */
static app_rc_t app_read(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud; (void)data;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    /* P0 占位——DTMF 收号依赖 dtmf_rx_on_pcm 钩子（媒体层 RTP 回调喂入），
     * 需要 media_bridge → dtmf_rx 桥接 + event collector 回调 resume。
     * 当前返回 FAILED 让执行器跳过，P1 实装时改 APP_RC_PENDING。 */
    llog(LOG_WARN, "app", "read NOTSUP (P0 placeholder — DTMF collector P1)");
    return APP_RC_FAILED;
}

/* ---- §13 ivr（REQ-PBX-IVR-001~006 完整实现）----
 *
 * data = "<menu_name>" 或 "<menu_name>:<entry_node>"（菜单名 = ivr_menus.name）。
 *
 * 完整执行链路：
 *   1. ivr_profile_find(menu, tenant) — Web DB → sync reload 填的全局 profile 表
 *   2. ivr_session_start_pending() — 只建会话（此刻 app_chain 在 resolve 同步阶段，
 *      单腿 relay 还没建，直接放音必然失败）
 *   3. call->ivr_sess = sess — media_bridge 收到 RFC4733 时喂 DTMF
 *   4. 返回 HANDOFF_SILENT — 路由继续：rule.target="local:ivr" 命中 b2bua
 *      local_media 分支 → A 腿 200 OK 应答 + 建单腿 relay；IVR 在"已接通"后运行
 *   5. glue sweep（timer_wheel 200ms）：
 *        relay 就绪 + A 腿 CONFIRMED → ivr_session_begin 播入口提示音
 *        提示音播完（pb_status 1→0）→ ivr_on_prompt_end → arm 首位超时
 *        超时到 → ivr_compute_timeout → 执行 timeout_action
 *   6. 按键：media_bridge → ivr_glue_on_dtmf → 命中终态立即执行：
 *        transfer → b2b_refer_to_ua 向主叫发 REFER（RFC3515 盲转分机）；
 *                   话机回 405/501/4xx 或 REFER 发送失败 → 自动回退
 *                   服务端转接 b2b_transfer_attach_b（补 B 腿 + 媒体桥接）
 *        hangup   → b2b_terminate 发 BYE 挂断
 *   7. 呼叫结束：b2bua call_destroy → ivr_glue_call_cleanup 释放会话
 */

#define IVR_GLUE_MAX        128
#define IVR_SWEEP_MS        200
#define IVR_RELAY_WAIT_MS   8000   /* 媒体 relay 就绪等待上限，超时挂机 */

typedef struct {
    int         in_use;
    void       *call_key;          /* b2b_call_t*（表内持有 1 份 b2b_call_ref） */
    ivr_sess_t *sess;
    uint64_t    relay_deadline;    /* 等 relay 的截止时刻 */
    int         begun;             /* 已进入口节点（提示音已开始/已 arm） */
    int         was_playing;       /* 上一 tick 是否在放音（1→0 = 提示音播完） */
    int         in_begin;          /* ivr_session_begin 正在锁外执行，期间暂停处理该会话 DTMF */
} ivr_glue_t;

static ivr_glue_t      g_ivr_glue[IVR_GLUE_MAX];
static pthread_mutex_t g_ivr_glue_lock;
static pthread_once_t  g_ivr_glue_once = PTHREAD_ONCE_INIT;
static tw_node_t       g_ivr_sweep_node;
static int             g_ivr_sweep_running;

static void ivr_glue_lock_init(void)
{
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    /* 递归锁：终态动作（转接/挂机）可能同步触发 call_destroy →
     * ivr_glue_call_cleanup 在同一线程重入。 */
    pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_ivr_glue_lock, &a);
    pthread_mutexattr_destroy(&a);
}
static void ivr_glue_ensure_lock(void)
{
    pthread_once(&g_ivr_glue_once, ivr_glue_lock_init);
}

/* 从活跃表摘除并返回会话（调用方持锁）。
 * out_cref 接收表内原持有的 1 份 call 引用所有权，调用方须在解锁后 b2b_call_put。 */
static ivr_sess_t *ivr_glue_take_locked(void *call_key, b2b_call_t **out_cref)
{
    for (int i = 0; i < IVR_GLUE_MAX; ++i) {
        if (g_ivr_glue[i].in_use && g_ivr_glue[i].call_key == call_key) {
            ivr_sess_t *s = g_ivr_glue[i].sess;
            if (out_cref) *out_cref = (b2b_call_t *)g_ivr_glue[i].call_key;
            memset(&g_ivr_glue[i], 0, sizeof(g_ivr_glue[i]));
            return s;
        }
    }
    return NULL;
}

/* 相对路径提示音解析：/abs 原样；相对名优先 <data_dir>/prompts/，其次 ./prompts/ */
static void ivr_resolve_clip(const char *clip, char *out, size_t cap)
{
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!clip || !clip[0]) { if (cap) out[0] = '\0'; return; }
    if (clip[0] == '/') {
        snprintf(out, cap, "%s", clip);
        return;
    }
    if (ctx && ctx->data_dir && ctx->data_dir[0]) {
        snprintf(out, cap, "%s/prompts/%s", ctx->data_dir, clip);
        if (access(out, R_OK) == 0) return;
    }
    snprintf(out, cap, "prompts/%s", clip);
    if (access(out, R_OK) == 0) return;
    snprintf(out, cap, "%s", clip);   /* 原样（进程 cwd 相对） */
}

/* ---- ivr_ops_t 实装：放音 / 转接 / 挂机 ---- */
static int ivr_ops_play(void *ud, void *call_key, const char *clip, int loop)
{
    (void)ud;
    if (!clip || !call_key) return NSBC_INVAL;
    char path[512];
    ivr_resolve_clip(clip, path, sizeof(path));
    /* A 腿已 200 OK 接通：b2b_play_to_a 按协商出的 G.711 PT 直接放音
     * （不能用 pb_start 的默认 PCMU，PCMA-only 的呼叫会听到静音）。 */
    int rc = b2b_play_to_a((b2b_call_t *)call_key, path, loop ? 1 : 0);
    llog(LOG_INFO, "ivr", "play call=%p clip=%s loop=%d rc=%d",
         call_key, path, loop, rc);
    return rc;
}

static int ivr_ops_transfer(void *ud, void *call_key, const char *target,
                            int ringback)
{
    (void)ud;
    if (!call_key || !target || !target[0]) return NSBC_INVAL;
    pb_stop_if_playing(call_key);
    /* IVR 已接通且无 B 腿：向主叫 UA 发 REFER（Refer-To=分机），
     * 由话机自行发起新呼叫完成盲转；NSBC 只等原 dialog 的 BYE。
     * 用 b2b_transfer_call 会 BYE 主叫且没有可转移的对端，语义错误。 */
    int rc = b2b_refer_to_ua((b2b_call_t *)call_key, 0, target);
    if (rc != NSBC_OK) {
        /* REFER 连发都发不出去（无 dialog/构造失败）→ 直接服务端转接：
         * 给已 200 应答的 A 腿补 B 腿，由媒体桥接完成转接。
         * ringback=1 时服务端转接期间向主叫放内置回铃音（B 腿接通自动停）。 */
        int rc2 = b2b_transfer_attach_b((b2b_call_t *)call_key, target, ringback);
        llog(LOG_WARN, "ivr", "REFER send rc=%d → 服务端转接 rc=%d target=%s ringback=%d call=%p",
             rc, rc2, target, ringback, call_key);
        return rc2;
    }
    llog(LOG_INFO, "ivr", "transfer(REFER) call=%p target=%s (405/4xx 时自动回退服务端转接)",
         call_key, target);
    return rc;
}

static int ivr_ops_hangup(void *ud, void *call_key)
{
    (void)ud;
    if (!call_key) return NSBC_INVAL;
    pb_stop_if_playing(call_key);
    /* 已应答的单腿呼叫：直接 BYE 挂断。 */
    int rc = b2b_terminate((b2b_call_t *)call_key, 486);
    llog(LOG_INFO, "ivr", "hangup call=%p rc=%d", call_key, rc);
    return rc;
}

static ivr_ops_t g_ivr_ops = {
    .play     = ivr_ops_play,
    .transfer = ivr_ops_transfer,
    .hangup   = ivr_ops_hangup,
    .http_get = NULL,   /* 收号后的 HTTP 走异步 worker，不阻塞 RTP/信令线程 */
    .ud       = NULL,
};

/* ================================================================
 * IVR 收号后 HTTP 查询（异步）
 *
 * 为什么必须异步：ivr_glue_on_dtmf 由 media_bridge 的收包路径同步调用，
 * 阻塞式 HTTP（哪怕 1.5s）会卡住整条 RTP/信令线程，影响所有呼叫。
 * 这里用固定槽 + 单个 detached worker：
 *   submit（RTP 线程，仅拷贝参数）→ worker 阻塞做 HTTP → sweep（200ms）
 *   用 Call-ID 重新 b2b_find_callid 取引用后执行转接/挂断。
 * 只支持 http://（内网查询场景），无 libcurl 依赖。
 * ================================================================ */
#define IVR_HTTP_JOBS        8
#define IVR_HTTP_TIMEOUT_MS  1500
#define IVR_HTTP_URL_BUF     384   /* 展开 {digits} 后的 URL 缓冲（节点里限 192） */

typedef struct {
    int  in_use;
    int  busy;                        /* worker 已领取 */
    int  done;
    int  insecure;                    /* HTTPS 跳过证书校验 */
    char cid[DLG_CALLID_MAX];         /* 呼叫 Call-ID（sweep 侧安全取引用） */
    char fallback[IVR_TARGET_MAX];    /* 响应为空/失败时的兜底号码；空=挂断 */
    char url[IVR_HTTP_URL_BUF];
    char target[IVR_TARGET_MAX];      /* HTTP 响应体（目标号码） */
    ivr_sess_t *sess;                 /* 关联 IVR 会话（可选，持 +1 引用） */
} ivr_http_job_t;

static ivr_http_job_t  g_ivr_http_jobs[IVR_HTTP_JOBS];
static pthread_mutex_t g_ivr_http_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ivr_http_cv  = PTHREAD_COND_INITIALIZER;
static int             g_ivr_http_started;

/* ---- 连接后的读写封装：ssl=NULL 走明文，否则走 OpenSSL ----
 * 握手/发送/读取共用同一个 deadline（总超时 1.5s）。 */
static int ivr_io_wait(int fd, short ev, uint64_t deadline)
{
    for (;;) {
        int64_t left = (int64_t)(deadline - nsbc_now_ms());
        if (left <= 0) return -1;
        struct pollfd pf = { .fd = fd, .events = ev };
        int pr = poll(&pf, 1, (int)left);
        if (pr < 0 && errno == EINTR) continue;
        return pr > 0 ? 0 : -1;
    }
}

static int ivr_io_write(int fd, void *ssl, const char *buf, size_t len,
                        uint64_t deadline)
{
    (void)ssl;
    size_t off = 0;
    while (off < len) {
#ifdef NSBC_WITH_OPENSSL
        if (ssl) {
            int r = SSL_write((SSL *)ssl, buf + off, (int)(len - off));
            if (r > 0) { off += (size_t)r; continue; }
            int e = SSL_get_error((SSL *)ssl, r);
            if (e == SSL_ERROR_WANT_READ) {
                if (ivr_io_wait(fd, POLLIN, deadline) != 0) return -1;
                continue;
            }
            if (e == SSL_ERROR_WANT_WRITE) {
                if (ivr_io_wait(fd, POLLOUT, deadline) != 0) return -1;
                continue;
            }
            return -1;
        }
#endif
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                      errno == EINTR)) {
            if (ivr_io_wait(fd, POLLOUT, deadline) != 0) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

static ssize_t ivr_io_read(int fd, void *ssl, char *buf, size_t len,
                           uint64_t deadline)
{
    (void)ssl;
    for (;;) {
#ifdef NSBC_WITH_OPENSSL
        if (ssl) {
            int r = SSL_read((SSL *)ssl, buf, (int)len);
            if (r > 0) return r;
            int e = SSL_get_error((SSL *)ssl, r);
            if (e == SSL_ERROR_ZERO_RETURN) return 0;
            if (e == SSL_ERROR_SYSCALL && r == 0) return 0; /* 无 close_notify 的 EOF */
            if (e == SSL_ERROR_WANT_READ) {
                if (ivr_io_wait(fd, POLLIN, deadline) != 0) return -1;
                continue;
            }
            if (e == SSL_ERROR_WANT_WRITE) {
                if (ivr_io_wait(fd, POLLOUT, deadline) != 0) return -1;
                continue;
            }
            return -1;
        }
#endif
        ssize_t n = recv(fd, buf, len, 0);
        if (n >= 0) return n;
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            if (ivr_io_wait(fd, POLLIN, deadline) != 0) return -1;
            continue;
        }
        return -1;
    }
}

#ifdef NSBC_WITH_OPENSSL
/* TLS 客户端 ctx：只有 HTTP worker 一个线程访问，静态缓存无需加锁。
 * insecure=1 → 不校验证书（内网自签）；否则系统 CA + 主机名校验。 */
static SSL_CTX *ivr_tls_ctx_get(int insecure)
{
    static SSL_CTX *ctx_ok, *ctx_insec;
    SSL_CTX **slot = insecure ? &ctx_insec : &ctx_ok;
    if (*slot) return *slot;

    nsbc_openssl_init();
#if OPENSSL_VERSION_NUMBER < 0x10100000L
    SSL_CTX *c = SSL_CTX_new(SSLv23_client_method());
#else
    SSL_CTX *c = SSL_CTX_new(TLS_client_method());
#endif
    if (!c) {
        llog(LOG_ERR, "ivr", "https: SSL_CTX_new failed");
        return NULL;
    }
#ifdef TLS1_2_VERSION
    SSL_CTX_set_min_proto_version(c, TLS1_2_VERSION);
#endif
    if (insecure) {
        SSL_CTX_set_verify(c, SSL_VERIFY_NONE, NULL);
    } else {
        SSL_CTX_set_verify(c, SSL_VERIFY_PEER, NULL);
        if (SSL_CTX_set_default_verify_paths(c) != 1)
            llog(LOG_WARN, "ivr", "https: load system CA store failed");
    }
    *slot = c;
    return c;
}

static void *ivr_tls_handshake(int fd, const char *host, int insecure,
                               uint64_t deadline)
{
    SSL_CTX *ctx = ivr_tls_ctx_get(insecure);
    if (!ctx) return NULL;
    SSL *ssl = SSL_new(ctx);
    if (!ssl) return NULL;
    SSL_set_fd(ssl, fd);
    SSL_set_tlsext_host_name(ssl, host);              /* SNI */
    if (!insecure) {
        X509_VERIFY_PARAM *vp = SSL_get0_param(ssl);
        X509_VERIFY_PARAM_set_hostflags(vp, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (X509_VERIFY_PARAM_set1_host(vp, host, 0) != 1) {
            SSL_free(ssl);
            return NULL;
        }
    }
    for (;;) {
        int r = SSL_connect(ssl);
        if (r == 1) {
            if (!insecure && SSL_get_verify_result(ssl) != X509_V_OK) {
                llog(LOG_WARN, "ivr", "https: verify failed host=%s", host);
                SSL_free(ssl);
                return NULL;
            }
            return ssl;
        }
        int e = SSL_get_error(ssl, r);
        if (e == SSL_ERROR_WANT_READ) {
            if (ivr_io_wait(fd, POLLIN, deadline) != 0) break;
            continue;
        }
        if (e == SSL_ERROR_WANT_WRITE) {
            if (ivr_io_wait(fd, POLLOUT, deadline) != 0) break;
            continue;
        }
        break;
    }
    llog(LOG_WARN, "ivr", "https: handshake failed host=%s", host);
    SSL_free(ssl);
    return NULL;
}
#endif /* NSBC_WITH_OPENSSL */

/* 极简 HTTP/1.0 GET：http:// 明文 / https:// 走 OpenSSL。
 * HTTP/1.0 让服务端不启用 chunked，直接取到裸 body；总超时 1.5s。
 * 返回 NSBC_OK 表示 HTTP 2xx（body 可能为空 → 纯通知）。 */
static int ivr_http_get_raw(const char *url, int insecure, int timeout_ms,
                            char *body, size_t cap)
{
    (void)insecure;
    if (!url || !body || cap == 0) return NSBC_INVAL;
    body[0] = '\0';

    int tls = 0;
    if (strncmp(url, "https://", 8) == 0)      tls = 1;
    else if (strncmp(url, "http://", 7) != 0)  return NSBC_NOTSUP;

    const char *p     = url + (tls ? 8 : 7);
    const char *slash = strchr(p, '/');
    char hostport[256];
    size_t hp = slash ? (size_t)(slash - p) : strlen(p);
    if (hp == 0 || hp >= sizeof(hostport)) return NSBC_INVAL;
    memcpy(hostport, p, hp);
    hostport[hp] = '\0';
    const char *path = slash ? slash : "/";

    char host[256];
    int  port = tls ? 443 : 80;
    char *colon = NULL;
    if (hostport[0] == '[') {
        char *rb = strchr(hostport, ']');       /* IPv6 字面量 */
        if (rb && rb[1] == ':') colon = rb + 1;
    } else {
        colon = strrchr(hostport, ':');
    }
    if (colon) {
        *colon = '\0';
        port = atoi(colon + 1);
        if (port <= 0 || port > 65535) port = tls ? 443 : 80;
        snprintf(host, sizeof(host), "%s", hostport);
        *colon = ':';                  /* 还原，Host 头要带端口 */
    } else {
        snprintf(host, sizeof(host), "%s", hostport);
    }

    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%d", port);

    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || !res)
        return NSBC_ERR;

    uint64_t deadline = nsbc_now_ms() + (uint64_t)timeout_ms;
    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        int rc = connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (rc == 0) break;
        if (errno == EINPROGRESS) {
            if (ivr_io_wait(fd, POLLOUT, deadline) == 0) {
                int err = 0;
                socklen_t el = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el) == 0
                    && err == 0)
                    break;
            }
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) return NSBC_ERR;

    void *ssl = NULL;
    if (tls) {
#ifdef NSBC_WITH_OPENSSL
        ssl = ivr_tls_handshake(fd, host, insecure, deadline);
        if (!ssl) { close(fd); return NSBC_ERR; }
#else
        llog(LOG_WARN, "ivr", "https not supported (built without OpenSSL) url=%s", url);
        close(fd);
        return NSBC_NOTSUP;
#endif
    }

    char req[1024];
    int  rl = snprintf(req, sizeof(req),
                       "GET %s HTTP/1.0\r\nHost: %s\r\n"
                       "User-Agent: nsbc-ivr\r\nAccept: text/plain\r\n"
                       "Connection: close\r\n\r\n",
                       path, hostport);
    if (rl <= 0 || rl >= (int)sizeof(req) ||
        ivr_io_write(fd, ssl, req, (size_t)rl, deadline) != 0) {
#ifdef NSBC_WITH_OPENSSL
        if (ssl) SSL_free((SSL *)ssl);
#endif
        close(fd);
        return NSBC_ERR;
    }

    char   raw[2048];
    size_t rlen = 0;
    while (rlen < sizeof(raw) - 1) {
        ssize_t n = ivr_io_read(fd, ssl, raw + rlen,
                                sizeof(raw) - 1 - rlen, deadline);
        if (n <= 0) break;
        rlen += (size_t)n;
    }
    raw[rlen] = '\0';

#ifdef NSBC_WITH_OPENSSL
    if (ssl) { SSL_shutdown((SSL *)ssl); SSL_free((SSL *)ssl); }
#endif
    close(fd);

    char *sp   = strchr(raw, ' ');
    int   code = sp ? atoi(sp + 1) : 0;
    char *hend = strstr(raw, "\r\n\r\n");
    llog(LOG_INFO, "ivr", "http%s_get %s → status=%d len=%zu",
         tls ? "s" : "", url, code, rlen);
    if (code < 200 || code >= 300 || !hend) return NSBC_ERR;

    char *bp = hend + 4;
    while (*bp == ' ' || *bp == '\t' || *bp == '\r' || *bp == '\n') ++bp;
    size_t bl = strlen(bp);
    while (bl && (bp[bl - 1] == '\r' || bp[bl - 1] == '\n' ||
                  bp[bl - 1] == ' '  || bp[bl - 1] == '\t'))
        bp[--bl] = '\0';
    if (bl == 0) return NSBC_OK;             /* 纯通知：无 body 也成功 */
    snprintf(body, cap, "%s", bp);
    return NSBC_OK;
}

static void *ivr_http_worker(void *arg)
{
    (void)arg;
    for (;;) {
        ivr_http_job_t *j = NULL;
        pthread_mutex_lock(&g_ivr_http_mtx);
        for (;;) {
            for (int i = 0; i < IVR_HTTP_JOBS; ++i) {
                ivr_http_job_t *x = &g_ivr_http_jobs[i];
                if (x->in_use && !x->busy && !x->done) {
                    x->busy = 1;
                    j = x;
                    break;
                }
            }
            if (j) break;
            pthread_cond_wait(&g_ivr_http_cv, &g_ivr_http_mtx);
        }
        char url[IVR_HTTP_URL_BUF];
        snprintf(url, sizeof(url), "%s", j->url);
        int insecure = j->insecure;
        pthread_mutex_unlock(&g_ivr_http_mtx);

        char body[IVR_TARGET_MAX] = "";
        int  rc = ivr_http_get_raw(url, insecure, IVR_HTTP_TIMEOUT_MS,
                                   body, sizeof(body));

        pthread_mutex_lock(&g_ivr_http_mtx);
        if (j->in_use) {
            if (rc == NSBC_OK && body[0])
                snprintf(j->target, sizeof(j->target), "%s", body);
            j->done = 1;
        }
        pthread_mutex_unlock(&g_ivr_http_mtx);
    }
    return NULL;
}

static void ivr_http_ensure_worker(void)
{
    if (__atomic_load_n(&g_ivr_http_started, __ATOMIC_ACQUIRE)) return;
    static pthread_mutex_t init_mtx = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&init_mtx);
    if (!g_ivr_http_started) {
        pthread_t t;
        if (pthread_create(&t, NULL, ivr_http_worker, NULL) == 0) {
            pthread_detach(t);
            __atomic_store_n(&g_ivr_http_started, 1, __ATOMIC_RELEASE);
            llog(LOG_INFO, "ivr", "http worker started");
        }
    }
    pthread_mutex_unlock(&init_mtx);
}

/* URL 模板里的 {digits} → 实收号码（号码只有数字，无需转义） */
static void ivr_http_expand(const char *tpl, const char *digits,
                            char *out, size_t cap)
{
    const char *ph = strstr(tpl ? tpl : "", "{digits}");
    if (!ph) {
        snprintf(out, cap, "%s", tpl ? tpl : "");
        return;
    }
    size_t pre = (size_t)(ph - tpl);
    if (pre >= cap) pre = cap - 1;
    memcpy(out, tpl, pre);
    out[pre] = '\0';
    size_t used = pre;
    used += (size_t)snprintf(out + used, cap - used, "%s", digits ? digits : "");
    if (used < cap)
        snprintf(out + used, cap - used, "%s", ph + strlen("{digits}"));
}

/* RTP/信令线程调用：只做参数拷贝 + 唤醒 worker，永不阻塞做 HTTP。
 * 队列满时立即走兜底（转接 fallback 或挂断）。返回 1=已入队。
 * sess 非空时 +1 引用随任务走，结果回填后由 sweep 释放。 */
static int ivr_http_submit(b2b_call_t *c, const ivr_action_t *act,
                           const char *digits, ivr_sess_t *sess)
{
    ivr_http_ensure_worker();
    const char *cid = NULL;
    if (c) {
        if (c->leg[0].callid[0])      cid = c->leg[0].callid;
        else if (c->leg[1].callid[0]) cid = c->leg[1].callid;
    }

    ivr_http_job_t *j = NULL;
    pthread_mutex_lock(&g_ivr_http_mtx);
    for (int i = 0; i < IVR_HTTP_JOBS; ++i) {
        if (!g_ivr_http_jobs[i].in_use) { j = &g_ivr_http_jobs[i]; break; }
    }
    if (j) {
        memset(j, 0, sizeof(*j));
        j->in_use = 1;
        j->insecure = act->insecure ? 1 : 0;
        snprintf(j->cid, sizeof(j->cid), "%s", cid ? cid : "");
        snprintf(j->fallback, sizeof(j->fallback), "%s", act->arg);
        ivr_http_expand(act->url, digits, j->url, sizeof(j->url));
        j->sess = sess;
        if (sess) ivr_session_ref(sess);   /* 任务期间保活 */
        pthread_cond_signal(&g_ivr_http_cv);
    }
    pthread_mutex_unlock(&g_ivr_http_mtx);

    if (j) {
        llog(LOG_INFO, "ivr", "http submit call=%p cid=%s url=%s fallback=%s",
             (void *)c, cid ? cid : "-", act->url, act->arg);
        return 1;
    }
    llog(LOG_WARN, "ivr", "http queue full → 立即兜底 call=%p fallback=%s",
         (void *)c, act->arg);
    if (act->arg[0]) ivr_ops_transfer(NULL, c, act->arg,
                                      act->no_ringback ? 0 : 1);
    else             ivr_ops_hangup(NULL, c);
    return 0;
}

static void ivr_glue_finish(void *call_key, ivr_sess_t *s,
                            const ivr_action_t *act);
static int  ivr_glue_reattach(void *call_key, ivr_sess_t *s);

/* sweep（timer_wheel，200ms）调用：把已完成的请求落成转接/挂断。
 * 用 Call-ID 重新取引用，避免 worker 持有裸 call 指针造成 UAF。
 * 任务带 IVR 会话时（收号 HTTP），结果交回状态机决定：转接/挂断/进菜单。 */
static void ivr_http_poll(void)
{
    struct { char cid[DLG_CALLID_MAX]; char target[IVR_TARGET_MAX];
             char fallback[IVR_TARGET_MAX]; ivr_sess_t *sess; } done[IVR_HTTP_JOBS];
    int n = 0;

    pthread_mutex_lock(&g_ivr_http_mtx);
    for (int i = 0; i < IVR_HTTP_JOBS; ++i) {
        ivr_http_job_t *j = &g_ivr_http_jobs[i];
        if (!j->in_use || !j->done) continue;
        snprintf(done[n].cid, sizeof(done[n].cid), "%s", j->cid);
        snprintf(done[n].target, sizeof(done[n].target), "%s", j->target);
        snprintf(done[n].fallback, sizeof(done[n].fallback), "%s", j->fallback);
        done[n].sess = j->sess;
        ++n;
        memset(j, 0, sizeof(*j));
    }
    pthread_mutex_unlock(&g_ivr_http_mtx);
    if (!n) return;

    nsbc_ctx_t *ctx = nsbc_get_ctx();
    b2b_core_t *co  = ctx ? (b2b_core_t *)ctx->b2b : NULL;
    for (int i = 0; i < n; ++i) {
        ivr_sess_t *s = done[i].sess;
        b2b_call_t *c = NULL;
        if (co && done[i].cid[0])
            c = b2b_find_callid(co, done[i].cid, strlen(done[i].cid));
        if (!c) {
            if (done[i].cid[0])
                llog(LOG_INFO, "ivr", "http result: call gone cid=%s", done[i].cid);
            if (s) ivr_session_end(s);
            continue;
        }
        int keep = 0;   /* 1 = 会话已交回 glue 活跃表，不要在此释放 */
        if (b2b_call_is_alive(c)) {
            if (s) {
                ivr_action_t act;
                memset(&act, 0, sizeof(act));
                int r = ivr_on_http_result(s, done[i].target, &act);
                if (r == 1) {
                    /* 终态动作：转接失败处理在 ivr_glue_finish 内完成，
                     * 该函数自持有并消费会话引用。 */
                    keep = 1;
                    ivr_glue_finish(c, s, &act);
                } else if (r == 0) {
                    /* 进菜单：reattach 成功由表接管引用；失败内部已 end 该引用，
                     * 两种结果本函数都不再重复释放，避免失败路径 double session_end。 */
                    (void)ivr_glue_reattach(c, s);
                    keep = 1;
                } else {
                    llog(LOG_WARN, "ivr", "http result: state error → 挂机");
                    (void)ivr_ops_hangup(NULL, c);
                }
            } else if (done[i].target[0]) {
                llog(LOG_INFO, "ivr", "http result → transfer %s", done[i].target);
                (void)ivr_ops_transfer(NULL, c, done[i].target, 1);
            } else if (done[i].fallback[0]) {
                llog(LOG_INFO, "ivr", "http empty → fallback transfer %s",
                     done[i].fallback);
                (void)ivr_ops_transfer(NULL, c, done[i].fallback, 1);
            } else {
                llog(LOG_INFO, "ivr", "http notify done → hangup");
                (void)ivr_ops_hangup(NULL, c);
            }
        }
        b2b_call_put(c);
        if (s && !keep) ivr_session_end(s);   /* 释放任务持有的引用 */
    }
}

/* 把会话挂回活跃表（调用方持锁，表取得会话的 1 份引用所有权 + 1 份 call 引用） */
static int ivr_glue_attach_locked(void *call_key, ivr_sess_t *s,
                                  int begun, int was_playing)
{
    for (int i = 0; i < IVR_GLUE_MAX; ++i) {
        if (!g_ivr_glue[i].in_use) {
            g_ivr_glue[i].in_use         = 1;
            g_ivr_glue[i].call_key       = call_key;
            g_ivr_glue[i].sess           = s;
            g_ivr_glue[i].begun          = begun;
            g_ivr_glue[i].was_playing    = was_playing;
            g_ivr_glue[i].in_begin       = 0;
            g_ivr_glue[i].relay_deadline = nsbc_now_ms() + IVR_RELAY_WAIT_MS;
            b2b_call_ref((b2b_call_t *)call_key);
            return 1;
        }
    }
    return 0;
}

/* 把会话重新挂回活跃表（异步 HTTP 查询后进入菜单节点）。
 * 无论返回 1 或 0 均消费调用方传入的 1 份会话引用（1=转交表持有；0=内部已 end 释放）。 */
static int ivr_glue_reattach(void *call_key, ivr_sess_t *s)
{
    b2b_call_t *c = (b2b_call_t *)call_key;
    /* pb_status 取 pb 锁，放到 glue 锁外调用 */
    int playing = pb_status(call_key, NULL, NULL) ? 1 : 0;
    pthread_mutex_lock(&g_ivr_glue_lock);
    int dead = c ? __atomic_load_n(&c->dead, __ATOMIC_ACQUIRE) : 1;
    int ok = 0;
    if (!dead && ivr_glue_attach_locked(call_key, s, /*begun=*/1, playing)) {
        c->ivr_sess = s;
        ok = 1;
    }
    pthread_mutex_unlock(&g_ivr_glue_lock);
    if (!ok) {
        if (!dead) {
            llog(LOG_WARN, "ivr", "reattach failed (table full) call=%p → 挂机", call_key);
            (void)ivr_ops_hangup(NULL, call_key);
        }
        ivr_session_end(s);
        return 0;
    }
    return 1;
}

/* 终态动作执行 + 会话回收。
 * PLAY 终态例外：提示音还在放，会话保留到 sweep 检测播完 → 输出 HANGUP。
 * 转接失败例外：按节点配置放失败提示音 / 跳回菜单，会话保留。
 * 调用方须保证 call_key 在执行期间有引用保活（cref 或 b2b_find_callid）。 */
static void ivr_glue_finish(void *call_key, ivr_sess_t *s,
                            const ivr_action_t *act)
{
    b2b_call_t *c = (b2b_call_t *)call_key;
    if (!s) return;
    if (!act) { ivr_session_end(s); return; }
    /* 先摘 call->ivr_sess（持锁与 cleanup/on_dtmf 一致）：转接/挂机动作可能同步销毁呼叫 */
    pthread_mutex_lock(&g_ivr_glue_lock);
    if (c && c->ivr_sess == s) c->ivr_sess = NULL;
    pthread_mutex_unlock(&g_ivr_glue_lock);

    /* 呼叫已销毁/挂断中：不再发 REFER/BYE/放音/HTTP，只消费传入的 1 份会话引用 */
    if (!c || __atomic_load_n(&c->dead, __ATOMIC_ACQUIRE) || !b2b_call_is_alive(c)) {
        ivr_session_end(s);
        return;
    }

    /* 收号后的 HTTP 查询：入队给 worker，sweep 收到结果后再转接/挂断/进菜单。
     * 绝不能在这里同步调 HTTP —— 本函数跑在 media_bridge 收包路径上。
     * submit 成功时任务持有会话 +1 引用，这里释放表引用。 */
    if (act->act == IVR_ACT_HTTP_QUERY) {
        (void)ivr_http_submit(c, act, ivr_digits(s), s);
        ivr_session_end(s);
        return;
    }

    int rc = ivr_exec_action(s, act);
    if (rc == NSBC_OK && act->act == IVR_ACT_PLAY) {
        /* 放音中：挂回活跃表，播完由 ivr_on_prompt_end 输出 HANGUP */
        int attached = 0;
        pthread_mutex_lock(&g_ivr_glue_lock);
        if (!__atomic_load_n(&c->dead, __ATOMIC_ACQUIRE) &&
            ivr_glue_attach_locked(call_key, s, /*begun=*/1, /*was_playing=*/1)) {
            c->ivr_sess = s;
            attached = 1;
        }
        pthread_mutex_unlock(&g_ivr_glue_lock);
        if (!attached) ivr_session_end(s);   /* 未挂回表：释放本次会话引用防泄漏 */
        return;
    }
    if (rc != NSBC_OK && act->act == IVR_ACT_TRANSFER) {
        /* 转接失败：放失败提示音后挂机，或跳回指定菜单节点。
         * 注：REFER 已发出后的异步拒绝由 b2b 内部回退看门狗处理，这里收不到。 */
        ivr_action_t fail;
        memset(&fail, 0, sizeof(fail));
        int fr = __atomic_load_n(&c->dead, __ATOMIC_ACQUIRE) ? -1 : ivr_on_transfer_fail(s, &fail);
        llog(LOG_WARN, "ivr",
             "transfer '%s' rc=%d → fail ret=%d act=%d arg=%s call=%p",
             act->arg, rc, fr, (int)fail.act, fail.arg, call_key);
        if (fr == 0) {
            (void)ivr_glue_reattach(call_key, s);   /* 无论成败 reattach 均已消费表引用 */
            return;
        }
        if (fr == 1 && !__atomic_load_n(&c->dead, __ATOMIC_ACQUIRE))
            (void)ivr_exec_action(s, &fail);
        ivr_session_end(s);
        return;
    }
    if (rc != NSBC_OK && !__atomic_load_n(&c->dead, __ATOMIC_ACQUIRE)) {
        llog(LOG_WARN, "ivr", "action act=%d arg=%s rc=%d → 挂机兜底",
             (int)act->act, act->arg, rc);
        (void)ivr_ops_hangup(NULL, call_key);
    }
    ivr_session_end(s);
}

static void ivr_glue_tick(uint64_t now_ms);

static void ivr_sweep_cb(uint64_t now_ms, void *arg)
{
    (void)arg;
    ivr_glue_tick(now_ms);
    if (!g_ivr_sweep_running) return;
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (ctx && ctx->tw)
        (void)tw_add(ctx->tw, &g_ivr_sweep_node, now_ms + IVR_SWEEP_MS,
                     ivr_sweep_cb, NULL);
}

static void ivr_glue_start_sweep(void)
{
    if (g_ivr_sweep_running) return;
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx || !ctx->tw) {
        llog(LOG_WARN, "ivr", "no timer_wheel — sweep 无法启动（超时收号不可用）");
        return;
    }
    tw_node_init(&g_ivr_sweep_node);
    int rc = tw_add(ctx->tw, &g_ivr_sweep_node,
                    nsbc_now_ms() + IVR_SWEEP_MS, ivr_sweep_cb, NULL);
    if (rc != NSBC_OK) {
        llog(LOG_WARN, "ivr", "sweep tw_add rc=%d", rc);
        return;
    }
    g_ivr_sweep_running = 1;
    llog(LOG_INFO, "ivr", "glue sweep started (%dms)", IVR_SWEEP_MS);
}

/* 返回 1=已入活跃表；0=表满（调用方必须拒绝本次 IVR，否则 sweep 不接管 →
 * 既不播提示音也不触发超时，主叫只会听到静音直到自己挂断）。 */
static int ivr_glue_register(void *call_key, ivr_sess_t *s)
{
    b2b_call_t *c = (b2b_call_t *)call_key;
    ivr_glue_ensure_lock();
    pthread_mutex_lock(&g_ivr_glue_lock);
    int ok = 0;
    if (c && !__atomic_load_n(&c->dead, __ATOMIC_ACQUIRE)) {
        ok = ivr_glue_attach_locked(call_key, s, 0, 0);
        if (ok)
            c->ivr_sess = s;   /* 入表与发布 ivr_sess 同锁原子完成 */
    }
    pthread_mutex_unlock(&g_ivr_glue_lock);
    if (!ok)
        llog(LOG_WARN, "ivr", "glue table full or call dead (%d) call=%p", IVR_GLUE_MAX, call_key);
    return ok;
}

/* 从活跃表摘除 + 清 call->ivr_sess + 临时引用（调用方持锁）。
 * 摘表后所有权交给执行方：cleanup 再进来时既找不到表项也找不到 call 指针，
 * 不会并发释放；临时引用保证执行期间 sessions 存活。 */
static ivr_sess_t *ivr_glue_detach_locked(void *call_key, b2b_call_t **out_cref)
{
    b2b_call_t *cref = NULL;
    ivr_sess_t *s = ivr_glue_take_locked(call_key, &cref);
    if (!s) {
        if (out_cref) *out_cref = NULL;
        return NULL;
    }
    b2b_call_t *c = (b2b_call_t *)call_key;
    if (c->ivr_sess == s) c->ivr_sess = NULL;
    ivr_session_ref(s);
    if (out_cref) *out_cref = cref;
    return s;
}

/* 200ms sweep：relay 就绪启动 → 提示音结束检测 → 收号超时
 * ★ 状态推进持锁，动作执行在锁外：b2b_terminate / b2b_refer_to_ua 会取 call 锁，
 *   而 call_destroy（已持 call 锁）回调 ivr_glue_call_cleanup 要取 glue 锁，
 *   持 glue 锁执行动作会锁序反转死锁；ops.play / pb_status 等也一律放锁外。 */
typedef struct {
    void        *call_key;
    ivr_sess_t  *sess;
    b2b_call_t  *cref;          /* 本项独占 1 份 call 引用，处理完 b2b_call_put */
    ivr_action_t act;
    int          do_begin;      /* 1=锁外执行 ivr_session_begin（会话留表） */
} ivr_pend_t;

static void ivr_glue_tick(uint64_t now_ms)
{
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    ivr_pend_t pend[8];
    b2b_call_t *drop_c[IVR_GLUE_MAX];
    int ndrop = 0;
    int npend = 0;

    /* 先收割上一轮异步 HTTP 查询结果（转接/挂断） */
    ivr_http_poll();

    ivr_glue_ensure_lock();
    pthread_mutex_lock(&g_ivr_glue_lock);
    for (int i = 0; i < IVR_GLUE_MAX && npend < (int)(sizeof(pend)/sizeof(pend[0])); ++i) {
        if (!g_ivr_glue[i].in_use) continue;
        if (g_ivr_glue[i].in_begin) continue;   /* 锁外 begin 进行中 */
        void       *ck = g_ivr_glue[i].call_key;
        ivr_sess_t *s  = g_ivr_glue[i].sess;
        b2b_call_t *c  = (b2b_call_t *)ck;
        if (!s || !c) {
            if (c && ndrop < IVR_GLUE_MAX) drop_c[ndrop++] = c; /* 归还表内 call ref */
            memset(&g_ivr_glue[i], 0, sizeof(g_ivr_glue[i]));
            continue;
        }

        /* 呼叫已结束：call_destroy 会调 ivr_glue_call_cleanup 回收，这里不碰 */
        leg_state_t la = b2b_leg_state(c, 0);
        if (la == LEG_TERMINATED || la == LEG_TERMINATING ||
            __atomic_load_n(&c->dead, __ATOMIC_ACQUIRE))
            continue;

        if (!g_ivr_glue[i].begun) {
            rtp_relay_t *relay = NULL;
            nsbc_sa_t peer[2] = {{0}};
            int have_relay = ctx && ctx->bridge &&
                bridge_lookup_relay((bridge_mgr_t *)ctx->bridge, ck, &relay, peer) == NSBC_OK
                && relay != NULL;
            if (have_relay && (la == LEG_EARLY || la == LEG_CONFIRMED)) {
                /* ivr_session_begin → ops.play 移到锁外执行（避免 glue 锁 ↔ pb 锁 AB-BA） */
                g_ivr_glue[i].begun = 1;
                g_ivr_glue[i].in_begin = 1;
                ivr_session_ref(s);          /* 锁外 begin 临时保活 */
                b2b_call_ref(c);             /* pend[i].cref 独立引用 */
                pend[npend].do_begin = 1;
                pend[npend].call_key = ck;
                pend[npend].sess = s;
                pend[npend].cref = c;
                memset(&pend[npend].act, 0, sizeof(pend[npend].act));
                ++npend;
            } else if (now_ms >= g_ivr_glue[i].relay_deadline) {
                b2b_call_t *cref = NULL;
                (void)ivr_glue_detach_locked(ck, &cref);
                memset(&pend[npend].act, 0, sizeof(pend[npend].act));
                pend[npend].act.act = IVR_ACT_HANGUP;
                pend[npend].call_key = ck;
                pend[npend].sess = s;
                pend[npend].cref = cref;
                pend[npend].do_begin = 0;
                ++npend;
                llog(LOG_WARN, "ivr", "媒体 %dms 未就绪 → 挂机 call=%p",
                     IVR_RELAY_WAIT_MS, ck);
            }
            continue;
        }

        int playing = pb_status(ck, NULL, NULL);
        if (playing) { g_ivr_glue[i].was_playing = 1; continue; }
        if (g_ivr_glue[i].was_playing) {
            /* 提示音播完（1→0）：arm 首位超时 / PLAY 终态挂机 */
            g_ivr_glue[i].was_playing = 0;
            ivr_action_t act;
            memset(&act, 0, sizeof(act));
            if (ivr_on_prompt_end(s, &act) == 1) {
                b2b_call_t *cref = NULL;
                (void)ivr_glue_detach_locked(ck, &cref);
                pend[npend].call_key = ck;
                pend[npend].sess = s;
                pend[npend].cref = cref;
                pend[npend].act = act;
                pend[npend].do_begin = 0;
                ++npend;
            }
            continue;
        }

        ivr_action_t act;
        memset(&act, 0, sizeof(act));
        int trc = ivr_compute_timeout(s, now_ms, &act);
        if (trc > 0) {
            b2b_call_t *cref = NULL;
            (void)ivr_glue_detach_locked(ck, &cref);
            pend[npend].call_key = ck;
            pend[npend].sess = s;
            pend[npend].cref = cref;
            pend[npend].act = act;
            pend[npend].do_begin = 0;
            ++npend;
            llog(LOG_INFO, "ivr", "timeout → act=%d arg=%s call=%p",
                 (int)act.act, act.arg, ck);
        } else if (trc < 0) {
            b2b_call_t *cref = NULL;
            (void)ivr_glue_detach_locked(ck, &cref);
            memset(&pend[npend].act, 0, sizeof(pend[npend].act));
            pend[npend].act.act = IVR_ACT_HANGUP;
            pend[npend].call_key = ck;
            pend[npend].sess = s;
            pend[npend].cref = cref;
            pend[npend].do_begin = 0;
            ++npend;
            llog(LOG_WARN, "ivr", "timeout state error → 挂机 call=%p", ck);
        }
    }
    pthread_mutex_unlock(&g_ivr_glue_lock);

    for (int i = 0; i < ndrop; ++i)
        b2b_call_put(drop_c[i]);

    /* 锁外执行锁内收集的动作 */
    for (int i = 0; i < npend; ++i) {
        if (pend[i].do_begin) {
            b2b_call_t *c = pend[i].cref;
            ivr_sess_t *s = pend[i].sess;
            int playing = 0;
            int la_state = (int)b2b_leg_state(c, 0);
            if (!__atomic_load_n(&c->dead, __ATOMIC_ACQUIRE) && b2b_call_is_alive(c)) {
                (void)ivr_session_begin(s);
                playing = pb_status(c, NULL, NULL);
            }
            pthread_mutex_lock(&g_ivr_glue_lock);
            for (int j = 0; j < IVR_GLUE_MAX; ++j) {
                if (g_ivr_glue[j].in_use && g_ivr_glue[j].call_key == (void *)c &&
                    g_ivr_glue[j].sess == s) {
                    g_ivr_glue[j].in_begin = 0;
                    g_ivr_glue[j].was_playing = playing;
                    break;
                }
            }
            pthread_mutex_unlock(&g_ivr_glue_lock);
            llog(LOG_DEBUG, "ivr", "session begin call=%p leg_state=%d", (void *)c, la_state);
            ivr_session_end(s);              /* 释放 begin 临时引用 */
            b2b_call_put(c);                 /* 释放 pend[i].cref 引用 */
            continue;
        }
        ivr_glue_finish(pend[i].call_key, pend[i].sess, &pend[i].act);
        ivr_session_end(pend[i].sess);       /* 释放 detach 时的临时引用 */
        if (pend[i].cref) b2b_call_put(pend[i].cref);
    }
}

/* media_bridge 收到 RFC4733 按键 → 状态机 → 终态动作 */
int ivr_glue_on_dtmf(void *call_key, char digit)
{
    if (!call_key) return NSBC_INVAL;
    ivr_glue_ensure_lock();
    pthread_mutex_lock(&g_ivr_glue_lock);
    int slot = -1;
    for (int i = 0; i < IVR_GLUE_MAX; ++i) {
        if (g_ivr_glue[i].in_use && g_ivr_glue[i].call_key == call_key) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_ivr_glue_lock);
        return NSBC_NOENT;
    }
    b2b_call_t *c = (b2b_call_t *)call_key;
    ivr_sess_t *s = g_ivr_glue[slot].sess;
    if (!s || __atomic_load_n(&c->dead, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&g_ivr_glue_lock);
        return NSBC_NOENT;
    }
    if (g_ivr_glue[slot].in_begin) {
        /* 入口提示音正在锁外启动，忽略极短窗口内的早期按键（s 仍受表引用保护） */
        pthread_mutex_unlock(&g_ivr_glue_lock);
        return NSBC_BUSY;
    }
    ivr_action_t act;
    memset(&act, 0, sizeof(act));
    int rc = ivr_on_dtmf(s, digit, &act);
    if (rc == 1) {
        b2b_call_t *cref = NULL;
        (void)ivr_glue_detach_locked(call_key, &cref);
        pthread_mutex_unlock(&g_ivr_glue_lock);
        llog(LOG_INFO, "ivr", "DTMF '%c' → act=%d arg=%s call=%p",
             digit, (int)act.act, act.arg, call_key);
        ivr_glue_finish(call_key, s, &act);
        ivr_session_end(s);   /* 释放 detach 时的临时引用 */
        if (cref) b2b_call_put(cref);
        return 1;
    }
    char digits_buf[IVR_DIGITS_MAX];
    if (rc == 0) {
        /* 锁内先把 digits 拷到栈上：解锁后并发 cleanup/tick 可能释放 s，绝不再读 s */
        snprintf(digits_buf, sizeof(digits_buf), "%s", ivr_digits(s));
    } else {
        digits_buf[0] = '\0';
    }
    pthread_mutex_unlock(&g_ivr_glue_lock);
    if (rc == 0) {
        llog(LOG_DEBUG, "ivr", "DTMF '%c' buffered digits='%s' call=%p",
             digit, digits_buf, call_key);
    }
    return rc;
}

/* b2bua call_destroy：取消未完成 sleep 并释放 IVR 会话（防泄漏 / 防悬垂指针） */
void ivr_glue_call_cleanup(void *call_key)
{
    if (!call_key) return;
    /* 呼叫销毁钩子（b2bua.c call_destroy 在 dead=1 后调用）同步取消挂起的 dp_sleep，
     * 无需改 b2bua.c 即可保证挂断取消 sleep 定时器。调用时不持 glue 锁，锁序独立。 */
    (void)dp_sleep_cancel(call_key);

    ivr_glue_ensure_lock();
    pthread_mutex_lock(&g_ivr_glue_lock);
    b2b_call_t *cref = NULL;
    ivr_sess_t *s = ivr_glue_take_locked(call_key, &cref);
    b2b_call_t *c = (b2b_call_t *)call_key;
    if (c->ivr_sess == s) c->ivr_sess = NULL;
    pthread_mutex_unlock(&g_ivr_glue_lock);
    if (s)
        ivr_session_end(s);
    if (cref) {
        b2b_call_put(cref);
        llog(LOG_DEBUG, "ivr", "session cleanup call=%p", call_key);
    }
}

static app_rc_t app_ivr(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    if (!data || data[0] == '\0') {
        llog(LOG_WARN, "app", "ivr: data is empty (need menu name)");
        return APP_RC_FAILED;
    }

    /* data = "<menu>" | "<menu>:<entry_node>" */
    char menu[IVR_NAME_MAX * 2];
    snprintf(menu, sizeof(menu), "%s", data);
    char entry[IVR_NAME_MAX] = "";
    char *colon = strchr(menu, ':');
    if (colon) {
        *colon = '\0';
        snprintf(entry, sizeof(entry), "%s", colon + 1);
    }

    /* 1. 从全局 profile 注册表找菜单（tenant 默认 "1"） */
    const char *tenant = "1";
    if (c->vars) {
        char tbuf[32] = "";
        if (chan_var_get(c->vars, c->leg, "tenant_id", tbuf, sizeof(tbuf)) == NSBC_OK && tbuf[0])
            tenant = tbuf;
    }
    const ivr_profile_t *p = ivr_profile_find(menu, tenant);
    if (!p) {
        llog(LOG_WARN, "app", "ivr profile not found: name=%s tenant=%s", menu, tenant);
        return APP_RC_FAILED;
    }
    if (!entry[0])
        snprintf(entry, sizeof(entry), "%s", p->entry[0] ? p->entry : "main");

    /* 2. 创建待启动会话（此时 relay 未建立，放音在 sweep 里做） */
    b2b_call_t *call = (b2b_call_t *)c->call_key;
    ivr_glue_call_cleanup(call);   /* 幂等：清旧会话（含取消旧 sleep） */

    ivr_sess_t *sess = NULL;
    int rc = ivr_session_start_pending(p, entry, c->call_key, &g_ivr_ops, &sess);
    if (rc != NSBC_OK || !sess) {
        llog(LOG_WARN, "app", "ivr_session_start_pending FAIL rc=%d (entry='%s')",
             rc, entry);
        return APP_RC_FAILED;
    }

    /* 3. ★ 关键：ivr_glue_register 在同一把锁内完成入表 + 写 call->ivr_sess（喂 DTMF），
     * 避免先写指针后入表窗口与 call_destroy cleanup 并发释放会话。 */
    if (!ivr_glue_register(c->call_key, sess)) {
        /* 活跃表满或呼叫已死：拒绝本条 IVR 流程（上层回错误应答）。 */
        ivr_session_end(sess);
        llog(LOG_WARN, "ivr", "glue table full or call dead → reject menu=%s call=%p", menu, call);
        return APP_RC_FAILED;
    }
    ivr_glue_start_sweep();

    llog(LOG_INFO, "ivr", "★IVR START call=%p menu=%s entry=%s tenant=%s",
         call, menu, entry, tenant);

    /* 4. 挂起 dialplan app_chain —— IVR 状态机接管后续 DTMF/超时/转接 */
    return APP_RC_HANDOFF_SILENT;
}

/* ---- 4. record（P1 接 recording）---- */
static app_rc_t app_record(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    /* data: /path/to/file.wav 或无参（默认 path） */
    if (!data || strlen(data) > 256) return APP_RC_FAILED;
    return APP_RC_FAILED;
}

/* ---- 5. transfer（REQ-AI-TRANSFER-001 P0 实装：blind transfer via REFER）----
 *
 * data 格式："<dest>"（纯目标 SIP URI 或分机号）
 *   例：transfer 1001          → blind transfer 到分机 1001
 *       transfer sip:1001@10.0.0.1 → blind transfer 到完整 URI
 *
 * 语义：
 *   向双腿都发 REFER（b_leg=-1），REFER 里 Refer-To 指向 dest。
 *   B-腿收到 REFER 后会重新 INVITE dest，B2BUA 把 REFER 也转发给 A-腿。
 *   两个腿完成 REFER 握手后，原 dialog 自动 BYE 清场。
 *
 * 调用链：app_transfer → b2b_transfer_call(call, -1, dest, CCF_XFER_BLIND, NULL, NULL)
 * 复用 b2bua.c 里已经实现好的 blind transfer（含 dest 白名单校验、REFER 拼装）。
 *
 * AI 场景典型用法：
 *   dialplan.rules: "ai,transfer 1001" —— AI app 跑完后自动转人工座席 1001 */
static app_rc_t app_transfer(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    /* data: <dest>（纯目标，最长 256） */
    if (!data || data[0] == '\0') {
        llog(LOG_WARN, "app", "transfer: empty dest");
        return APP_RC_FAILED;
    }
    if (strlen(data) > 256) {
        llog(LOG_WARN, "app", "transfer: dest too long (%zu)", strlen(data));
        return APP_RC_FAILED;
    }

    /* blind transfer：双腿都发 REFER（b_leg=-1） */
    int rc = b2b_transfer_call((b2b_call_t *)c->call_key,
                               /*b_leg=*/-1,
                               data,
                               /*kind=*/CCF_XFER_BLIND,
                               /*consult_call=*/NULL,
                               /*replaces_hdr=*/NULL);
    if (rc == NSBC_OK) {
        llog(LOG_INFO, "app", "transfer OK call=%p dest=%s (blind)", c->call_key, data);
        return APP_RC_OK;
    }
    llog(LOG_WARN, "app", "transfer rc=%d call=%p dest=%s", rc, c->call_key, data);
    return APP_RC_FAILED;
}

/* ---- 6. set（REQ-DP-APP-001 + REQ-CHAN-VAR-001，P0 实装）----
 *
 * data 格式："var_name=value"（首个 '=' 切分；值可含 '=' 本身）；
 * 支持 export 变体："var_name" 不带值 → set 空串（或 unset 语义按约定）。
 * ${var} 替换先做（chan_var_substitute 已支持嵌套）。 */
static app_rc_t app_set(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c) || !c->vars) return APP_RC_FAILED;
    const char *d = data ? data : "";
    const char *eq = strchr(d, '=');
    char *key;
    const char *val;
    if (eq) {
        size_t klen = (size_t)(eq - d);
        if (klen == 0) return APP_RC_FAILED;
        key = (char *)alloca(klen + 1);
        memcpy(key, d, klen);
        key[klen] = '\0';
        val = eq + 1;
    } else {
        /* 纯 "var_name" → set 空串 */
        if (d[0] == '\0') return APP_RC_FAILED;
        key = (char *)alloca(strlen(d) + 1);
        strncpy(key, d, strlen(d)); key[strlen(d)] = '\0';
        val = "";
    }
    /* ${} 替换（值里的变量） */
    char vbuf[512];
    int rc = chan_var_substitute(c->vars, c->leg, val, vbuf, sizeof(vbuf));
    const char *final_val = (rc == NSBC_OK) ? vbuf : val;
    int s = chan_var_set(c->vars, c->leg, key, final_val);
    if (s == NSBC_OK) return APP_RC_OK;
    if (s == NSBC_PERM_DENIED) return APP_RC_OK;  /* nsbc_* 只读 → 静默忽略 */
    return APP_RC_FAILED;
}

/* ---- 7. conference（会议入会）----
 *
 * data: "<room>[@<profile>][:<pin>]"；为空时用规则 target
 * （target="conference:<room>" 的简写形态）。
 *
 * 本 app 只做"标记"：置 call->conf_room/conf_pin + local_media，真正的
 * 媒体接入在 b2bua 的 local_media 分支（bridge_local_start 之后）完成。
 * 原因：app_chain 在 dialplan 匹配阶段同步执行，此时 relay 尚未建立。 */
static app_rc_t app_conference(app_ctx_t *c, const char *data, void *ud)
{
    b2b_call_t *call;
    const char *d;
    char room[CONF_NAME_MAX], profile[16], pin[CONF_PIN_MAX];
    const conf_room_t *cfg;

    (void)ud;
    if (!cv_call_alive(c))
        return APP_RC_FAILED;
    call = (b2b_call_t *)c->call_key;
    if (!call)
        return APP_RC_FAILED;

    d = (data && data[0]) ? data : c->dp_target;
    if (!d || !d[0])
        return APP_RC_FAILED;
    if (conf_url_parse(d, room, sizeof(room), profile, sizeof(profile),
                       pin, sizeof(pin)) != NSBC_OK) {
        llog(LOG_WARN, "app", "conference: bad url '%s'", d);
        return APP_RC_FAILED;
    }
    cfg = conf_room_get_by_name(conf_global(), room);
    if (!cfg) {
        llog(LOG_WARN, "app", "conference: room '%s' not configured", room);
        return APP_RC_FAILED;
    }
    if (cfg->locked) {
        llog(LOG_WARN, "app", "conference: room '%s' locked", room);
        return APP_RC_FAILED;
    }
    snprintf(call->conf_room, sizeof(call->conf_room), "%s", room);
    snprintf(call->conf_profile, sizeof(call->conf_profile), "%s",
             profile[0] ? profile : "default");
    snprintf(call->conf_pin, sizeof(call->conf_pin), "%s", pin);
    call->local_media = 1;   /* 会议必须单腿本地媒体（无 B 腿） */
    llog(LOG_INFO, "app", "conference: call=%p room=%s profile=%s",
         c->call_key, room, profile[0] ? profile : "default");
    return APP_RC_OK;
}

/* ---- 8. play_and_get_digits（P1 接 IVR + DigitMap）---- */
static app_rc_t app_play_and_get_digits(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    if (!data || strlen(data) > 256) return APP_RC_FAILED;
    return APP_RC_FAILED;
}

/* ---- 9. sleep（REQ-DP-APP-001，P0 实装：时间片释放 + 定时器回调）----
 *
 * Dialplan 执行线程不能被阻塞（reactor 单线程循环）；sleep 语义 =
 * 挂起当前 rule 执行、登记 timer_wheel 条目，到时回调继续。
 * P0 简化：我们无法在同步返回中释放线程（返回 APP_RC_HANDOFF_SILENT
 * 让执行器停掉；定时器回调是 P1 框架接线）——暂按 NOTSUP 走
 * APP_RC_FAILED。
 * 实际 sleep 要真正实现需扩展 dp_execute 为 async state machine。 */
/* ---- §7 sleep（非阻塞！timer_wheel 异步定时）----
 * 严禁系统 sleep。返回 APP_RC_PENDING → dp_execute_app_chain 挂 timer →
 * 到期回调 dp_sleep_resume_cb 从 resume_idx 继续。 */
static app_rc_t app_sleep(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    const char *d = data ? data : "0";
    int ms = atoi(d);
    if (ms <= 0 || ms > 600000) return APP_RC_FAILED;  /* 10min 封顶 */
    /* timer 挂载由 dp_execute_app_chain 统一做——这里只返回 PENDING */
    llog(LOG_INFO, "app", "sleep pending: call_key=%p ms=%d", c->call_key, ms);
    return APP_RC_PENDING;
}

/* ---- 10. park（P1 接 ccf_park + 媒体 MoH）---- */
static app_rc_t app_park(app_ctx_t *c, const char *data, void *ud)
{
    (void)data; (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    /* park 后通话挂起、进入 hold 状态（REQ-SDP-002 inactive）、
     * 播放等待音（player）、分配 orbit 号 uuid_pickup 可取回。
     * P0 占位：返回 HANDOFF_SILENT 让执行器停（同 P1 park 停止语义），
     * 实际 hold + MoH 在 P1 接 media bridge。 */
    return APP_RC_HANDOFF_SILENT;
}

/* ---- 11. att_xfer（P1 接 ccf_transfer CONSULTED）---- */
static app_rc_t app_att_xfer(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    if (!data || strlen(data) > 256) return APP_RC_FAILED;
    return APP_RC_FAILED;
}

/* ---- 12. gentones（P2）---- */
static app_rc_t app_gentones(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;
    if (!data || strlen(data) > 256) return APP_RC_FAILED;
    return APP_RC_FAILED;
}

/* ---- 13. echo（REQ-ORIGINATE-003 作为 dialplan app）----
 *
 * 把 media bridge 的 relay 切到 RTP 环回模式：
 * relay_recv_one 收到 side=N 的包不再转发到 side=other，
 * 而是发回 side=N 自己（两侧各自 side→side），
 * 让通话方听到自己的回声。
 *
 * 调用时机：dialplan 在 A 腿 answer 后执行 app_chain 时。
 * 要求：两侧 leg 都是 CONFIRMED（relay 已建好）。
 *        单侧 inbound 还没 answer 时执行 → relay 不存在 → 返回 FAILED。
 * data 参数：可空；传入时长秒（如 "30"）会在 N 秒后自动关闭 echo 恢复正常转发。
 *           当前实现忽略 data（全程 echo 直到通话挂断），P1 实装 auto-timeout。 */
/* echo 非阻塞重试状态：reactor/ticker 严禁 usleep，改为 tw 50ms 定时异步重查 relay */
typedef struct echo_retry_state {
    tw_node_t    node;
    tw_t        *tw;
    b2b_call_t  *call;       /* 持有 b2b_call_ref，释放时配对 b2b_call_put */
    bridge_mgr_t *bmgr;
    int          retries_left;
} echo_retry_state_t;

static void echo_retry_free(echo_retry_state_t *st)
{
    if (!st) return;
    if (st->call) b2b_call_put(st->call);
    free(st);
}

static void echo_retry_cb(uint64_t now_ms, void *arg)
{
    (void)now_ms;
    echo_retry_state_t *st = (echo_retry_state_t *)arg;
    if (!st) return;

    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx || ctx_stopping(ctx) ||
        __atomic_load_n(&st->call->dead, __ATOMIC_ACQUIRE) ||
        !b2b_call_is_alive(st->call)) {
        echo_retry_free(st);
        return;
    }

    rtp_relay_t *relay = NULL;
    nsbc_sa_t peer[2];
    int lrc = bridge_lookup_relay(st->bmgr, st->call, &relay, peer);
    if (lrc == NSBC_OK && relay) {
        rtp_relay_set_echo(relay, 1);
        llog(LOG_INFO, "app", "echo: RTP loopback ON (async) call=%p", (void *)st->call);
        echo_retry_free(st);
        return;
    }

    if (st->retries_left > 0 && !ctx_stopping(ctx)) {
        st->retries_left--;
        tw_node_init(&st->node);
        uint64_t exp = nsbc_now_ms() + 50;
        if (exp <= now_ms) exp = now_ms + 100;
        if (tw_add(st->tw, &st->node, exp, echo_retry_cb, st) == NSBC_OK)
            return; /* 重挂成功：st 所有权继续归定时器 */
    }

    llog(LOG_DEBUG, "app",
         "echo: relay not ready after retry, give up call=%p", (void *)st->call);
    echo_retry_free(st);
}

static app_rc_t app_echo(app_ctx_t *c, const char *data, void *ud)
{
    (void)ud;
    if (!cv_call_alive(c)) return APP_RC_FAILED;

    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx || !ctx->bridge || ctx_stopping(ctx)) {
        llog(LOG_WARN, "app", "echo: no bridge_mgr or stopping (media bridge not loaded)");
        return APP_RC_FAILED;
    }

    bridge_mgr_t *m = (bridge_mgr_t *)ctx->bridge;
    rtp_relay_t *relay = NULL;
    nsbc_sa_t peer_unused[2];
    int lrc = bridge_lookup_relay(m, c->call_key, &relay, peer_unused);
    if (lrc == NSBC_OK && relay) {
        rtp_relay_set_echo(relay, 1);
        llog(LOG_INFO, "app", "echo: RTP loopback ON call_key=%p data=%s",
             c->call_key, data ? data : "(no auto-timeout)");
        return APP_RC_OK;
    }

    /* REQ-ORIGINATE-003 race 非阻塞修复：relay（如 WebRTC DTLS）尚未异步建好，
     * 挂 50ms 定时器在后台异步重试（上限约 2s），绝不在 reactor/ticker 上 usleep。 */
    if (!ctx->tw) {
        llog(LOG_WARN, "app",
             "echo: relay lookup rc=%d and no tw (bypass mode) call_key=%p",
             lrc, c->call_key);
        return APP_RC_FAILED;
    }
    echo_retry_state_t *st = (echo_retry_state_t *)calloc(1, sizeof(*st));
    if (!st) return APP_RC_FAILED;
    st->tw = ctx->tw;
    st->call = (b2b_call_t *)c->call_key;
    st->bmgr = m;
    st->retries_left = 40;
    b2b_call_ref(st->call);
    tw_node_init(&st->node);
    if (tw_add(ctx->tw, &st->node, nsbc_now_ms() + 50, echo_retry_cb, st) != NSBC_OK) {
        echo_retry_free(st);
        llog(LOG_WARN, "app", "echo: arm retry timer failed call_key=%p", c->call_key);
        return APP_RC_FAILED;
    }
    llog(LOG_DEBUG, "app", "echo: relay pending, async retry armed call_key=%p", c->call_key);
    return APP_RC_OK;
}

/* ================================================================
 * 模块 init：自动注册内建 Application
 *
 * 注册点在 Dialplan 模块 init（mod/dialplans/dialplan.c 或新
 * 模块）调用 app_builtin_register(reg)。本函数不暴露，内部
 * 仅在本文件。
 * ================================================================*/

static const app_desc_t builtin_apps[] = {
    { "answer",             "应答来电（发送 200 OK）",                          app_answer,             NULL },
    { "pre_answer",         "Early Media 预应答（发 183，不发 200 OK）",         app_pre_answer,         NULL },
    { "bridge",             "⚠️ DEPRECATED: routing handled by rule target (no-op)", app_bridge,   NULL },
    { "playback",           "播放单个音频文件（支持 a.wav|b.wav 管道符拼接）", app_playback,          NULL },
    { "post_playback",      "接通后放音（语义同 playback，阶段区分用）",        app_post_playback,     NULL },
    { "record",             "录制当前通话音频",                                 app_record,            NULL },
    { "transfer",           "转移当前通话（REFER 或 302）",                     app_transfer,          NULL },
    { "set",                "设置通道变量 var_name=value（支持 ${} 替换）",     app_set,               NULL },
    { "conference",         "将通话加入会议 <room>@<profile>",                  app_conference,        NULL },
    { "play_and_get_digits","播放提示音并收集 DTMF",                            app_play_and_get_digits,NULL },
    { "sleep",              "暂停 Dialplan 执行（毫秒）",                       app_sleep,             NULL },
    { "park",               "保持当前通话等待取回（hold + MoH）",               app_park,              NULL },
    { "att_xfer",           "出席/咨询转移",                                    app_att_xfer,          NULL },
    { "gentones",           "生成特定音调序列",                                 app_gentones,          NULL },
    { "endless_playback",   "循环播放音频（uuid_break 可中断）",                app_endless_playback,  NULL },
    { "ringback",           "回铃音（循环放音，B 腿接通时自动停止；配在 bridge/transfer 之前）", app_ringback, NULL },
    { "uuid_break",         "打断当前 call 的 playback/sleep（双模：DP app + ESL api）", app_uuid_break, NULL },
    { "read",               "DTMF 收号（P0 占位，P1 实装）",                     app_read,              NULL },
    { "ivr",                "启动 IVR 菜单 session；data=<menu_name>",          app_ivr,               NULL },
    { "echo",               "RTP 环回（两侧各自 self→self，听自己回声）",        app_echo,              NULL },
};

/* 对外暴露：Dialplan 模块 init 时调此函数一次性注册内建 apps。 */
void app_builtin_register(app_reg_t *reg)
{
    if (!reg) return;
    for (size_t i = 0; i < sizeof(builtin_apps)/sizeof(builtin_apps[0]); ++i) {
        int rc = app_register(reg, &builtin_apps[i]);
        if (rc != NSBC_OK)
            llog(LOG_WARN, "app", "builtin app '%s' register rc=%d",
                 builtin_apps[i].name, rc);
    }
    /* 外置路由决策（可选，dialplan.ext_http.enabled=1 才注册） */
    (void)dp_ext_http_register(reg);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
