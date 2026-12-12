/*
 * NSBC B2BUA — 全局多槽 Hook 注册表与分发原语（从 b2bua.c 拆出）
 *
 * 管理 7 条多槽 Hook 链：
 *   1. call_destroy（通话销毁通知）
 *   2. SDP（OFFER / ANSWER / 反向 re-INVITE）
 *   3. REGISTER（入站注册分发）
 *   4. IP guard（防暴力破解准入/上报）
 *   5. 无主响应（outreg 等模块订阅）
 *   6. CDR（计费/录音同步事件链）
 *   7. Media View（诊断媒体视图采集）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "b2b_internal.h"
#include "log.h"

/* ---- 1. call_destroy 多槽链 ---- */
static struct {
    b2b_call_destroy_cb fn;
    void *ud;
} g_end_hooks[B2B_END_HOOK_MAX];
static int g_end_hook_n = 0;
static pthread_mutex_t g_end_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- 2. SDP 多槽链 ---- */
static b2b_sdp_hook_slot_t g_sdp_hooks[B2B_SDP_HOOK_KINDS][B2B_SDP_HOOK_MAX];
static int g_sdp_hook_n[B2B_SDP_HOOK_KINDS] = {0};
static pthread_mutex_t g_sdp_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- 3. REGISTER 多槽链 ---- */
static struct {
    b2b_register_fn fn;
    void *ud;
} g_reg_hooks[B2B_REGISTER_HOOK_MAX];
static int g_reg_hook_n = 0;
static pthread_mutex_t g_reg_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- 4. IP guard 多槽链 ---- */
typedef struct {
    b2b_guard_fn fn;
    void *ud;
} guard_hook_t;
static pthread_mutex_t g_guard_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static guard_hook_t g_guard_hooks[B2B_GUARD_HOOK_MAX];
static int g_guard_hook_n = 0;

/* ---- 5. 无主响应多槽链 ---- */
static struct {
    b2b_resp_hook_fn fn;
    void *ud;
} g_resp_hooks[B2B_RESP_HOOK_MAX];
static int g_resp_hook_n = 0;
static pthread_mutex_t g_resp_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- 6. CDR 多槽链 ---- */
static struct {
    b2b_cdr_hook_fn fn;
    void *ud;
} g_cdr_hooks[B2B_CDR_HOOK_MAX];
static int g_cdr_hook_n = 0;
static pthread_mutex_t g_cdr_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* ---- 7. Media View 多槽链 ---- */
static struct {
    b2b_media_view_fn fn;
    void *ud;
} g_mv_hooks[B2B_REGISTER_HOOK_MAX];
static int g_mv_hook_n = 0;
static pthread_mutex_t g_mv_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* ================================================================
 * 公共注册/注销 API（声明于 b2bua.h）
 * ================================================================ */

int b2b_call_destroy_add(b2b_call_destroy_cb fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_end_hook_lock);
    for (int i = 0; i < g_end_hook_n; ++i)
        if (g_end_hooks[i].fn == fn && g_end_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_end_hook_lock);
            return NSBC_OK;
        }
    if (g_end_hook_n >= B2B_END_HOOK_MAX) {
        pthread_mutex_unlock(&g_end_hook_lock);
        return NSBC_NOSPC;
    }
    g_end_hooks[g_end_hook_n].fn = fn;
    g_end_hooks[g_end_hook_n].ud = ud;
    ++g_end_hook_n;
    pthread_mutex_unlock(&g_end_hook_lock);
    return NSBC_OK;
}

void b2b_call_destroy_rm(b2b_call_destroy_cb fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_end_hook_lock);
    int out = 0;
    for (int i = 0; i < g_end_hook_n; ++i) {
        if (g_end_hooks[i].fn == fn && g_end_hooks[i].ud == ud) continue;
        if (out != i) g_end_hooks[out] = g_end_hooks[i];
        ++out;
    }
    g_end_hook_n = out;
    pthread_mutex_unlock(&g_end_hook_lock);
}

void b2b_call_destroy_rm_all(void)
{
    pthread_mutex_lock(&g_end_hook_lock);
    g_end_hook_n = 0;
    pthread_mutex_unlock(&g_end_hook_lock);
}

int b2b_sdp_hook_add(b2b_sdp_hook_kind_t kind, b2b_sdp_hook_fn fn, void *ud)
{
    if (kind < 0 || kind >= B2B_SDP_HOOK_KINDS || !fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_sdp_hook_lock);
    for (int i = 0; i < g_sdp_hook_n[kind]; ++i)
        if (g_sdp_hooks[kind][i].fn == fn && g_sdp_hooks[kind][i].ud == ud) {
            pthread_mutex_unlock(&g_sdp_hook_lock);
            return NSBC_OK;
        }
    if (g_sdp_hook_n[kind] >= B2B_SDP_HOOK_MAX) {
        pthread_mutex_unlock(&g_sdp_hook_lock);
        return NSBC_NOSPC;
    }
    g_sdp_hooks[kind][g_sdp_hook_n[kind]].fn = fn;
    g_sdp_hooks[kind][g_sdp_hook_n[kind]].ud = ud;
    __atomic_store_n(&g_sdp_hook_n[kind], g_sdp_hook_n[kind] + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_sdp_hook_lock);
    return NSBC_OK;
}

void b2b_sdp_hook_rm(b2b_sdp_hook_kind_t kind, b2b_sdp_hook_fn fn, void *ud)
{
    if (kind < 0 || kind >= B2B_SDP_HOOK_KINDS || !fn) return;
    pthread_mutex_lock(&g_sdp_hook_lock);
    int out = 0;
    for (int i = 0; i < g_sdp_hook_n[kind]; ++i) {
        if (g_sdp_hooks[kind][i].fn == fn && g_sdp_hooks[kind][i].ud == ud) continue;
        if (out != i) g_sdp_hooks[kind][out] = g_sdp_hooks[kind][i];
        ++out;
    }
    __atomic_store_n(&g_sdp_hook_n[kind], out, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_sdp_hook_lock);
}

int b2b_register_hook_add(b2b_register_fn fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_reg_hook_lock);
    for (int i = 0; i < g_reg_hook_n; ++i)
        if (g_reg_hooks[i].fn == fn && g_reg_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_reg_hook_lock);
            return NSBC_OK;
        }
    if (g_reg_hook_n >= B2B_REGISTER_HOOK_MAX) {
        pthread_mutex_unlock(&g_reg_hook_lock);
        return NSBC_NOSPC;
    }
    g_reg_hooks[g_reg_hook_n].fn = fn;
    g_reg_hooks[g_reg_hook_n].ud = ud;
    __atomic_store_n(&g_reg_hook_n, g_reg_hook_n + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_reg_hook_lock);
    return NSBC_OK;
}

void b2b_register_hook_rm(b2b_register_fn fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_reg_hook_lock);
    int out = 0;
    for (int i = 0; i < g_reg_hook_n; ++i) {
        if (g_reg_hooks[i].fn == fn && g_reg_hooks[i].ud == ud) continue;
        if (out != i) g_reg_hooks[out] = g_reg_hooks[i];
        ++out;
    }
    __atomic_store_n(&g_reg_hook_n, out, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_reg_hook_lock);
}

int b2b_guard_hook_add(b2b_guard_fn fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_guard_hook_lock);
    for (int i = 0; i < g_guard_hook_n; ++i)
        if (g_guard_hooks[i].fn == fn && g_guard_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_guard_hook_lock);
            return NSBC_OK;
        }
    if (g_guard_hook_n >= B2B_GUARD_HOOK_MAX) {
        pthread_mutex_unlock(&g_guard_hook_lock);
        return NSBC_NOSPC;
    }
    g_guard_hooks[g_guard_hook_n].fn = fn;
    g_guard_hooks[g_guard_hook_n].ud = ud;
    ++g_guard_hook_n;
    pthread_mutex_unlock(&g_guard_hook_lock);
    return NSBC_OK;
}

void b2b_guard_hook_rm(b2b_guard_fn fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_guard_hook_lock);
    int out = 0;
    for (int i = 0; i < g_guard_hook_n; ++i) {
        if (g_guard_hooks[i].fn == fn && g_guard_hooks[i].ud == ud) continue;
        if (out != i) g_guard_hooks[out] = g_guard_hooks[i];
        ++out;
    }
    g_guard_hook_n = out;
    pthread_mutex_unlock(&g_guard_hook_lock);
}

int b2b_guard_check(const char *src_ip, b2b_guard_evt_t evt)
{
    if (!src_ip || !src_ip[0]) return NSBC_OK;
    b2b_guard_fn fns[B2B_GUARD_HOOK_MAX];
    void *uds[B2B_GUARD_HOOK_MAX];
    int n = 0;
    pthread_mutex_lock(&g_guard_hook_lock);
    for (int i = 0; i < g_guard_hook_n && n < B2B_GUARD_HOOK_MAX; ++i) {
        fns[n] = g_guard_hooks[i].fn;
        uds[n] = g_guard_hooks[i].ud;
        ++n;
    }
    pthread_mutex_unlock(&g_guard_hook_lock);
    for (int i = 0; i < n; ++i)
        if (fns[i](src_ip, evt, uds[i]) == NSBC_PERM_DENIED)
            return NSBC_PERM_DENIED;
    return NSBC_OK;
}

void b2b_guard_notify(const char *src_ip, b2b_guard_evt_t evt)
{
    if (!src_ip || !src_ip[0]) return;
    b2b_guard_fn fns[B2B_GUARD_HOOK_MAX];
    void *uds[B2B_GUARD_HOOK_MAX];
    int n = 0;
    pthread_mutex_lock(&g_guard_hook_lock);
    for (int i = 0; i < g_guard_hook_n && n < B2B_GUARD_HOOK_MAX; ++i) {
        fns[n] = g_guard_hooks[i].fn;
        uds[n] = g_guard_hooks[i].ud;
        ++n;
    }
    pthread_mutex_unlock(&g_guard_hook_lock);
    for (int i = 0; i < n; ++i)
        (void)fns[i](src_ip, evt, uds[i]);
}

int b2b_resp_hook_add(b2b_resp_hook_fn fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_resp_hook_lock);
    for (int i = 0; i < g_resp_hook_n; ++i)
        if (g_resp_hooks[i].fn == fn && g_resp_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_resp_hook_lock);
            return NSBC_OK;
        }
    if (g_resp_hook_n >= B2B_RESP_HOOK_MAX) {
        pthread_mutex_unlock(&g_resp_hook_lock);
        return NSBC_NOSPC;
    }
    g_resp_hooks[g_resp_hook_n].fn = fn;
    g_resp_hooks[g_resp_hook_n].ud = ud;
    __atomic_store_n(&g_resp_hook_n, g_resp_hook_n + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_resp_hook_lock);
    return NSBC_OK;
}

void b2b_resp_hook_rm(b2b_resp_hook_fn fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_resp_hook_lock);
    int out = 0;
    for (int i = 0; i < g_resp_hook_n; ++i) {
        if (g_resp_hooks[i].fn == fn && g_resp_hooks[i].ud == ud) continue;
        if (out != i) g_resp_hooks[out] = g_resp_hooks[i];
        ++out;
    }
    __atomic_store_n(&g_resp_hook_n, out, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_resp_hook_lock);
}

int b2b_cdr_hook_add(b2b_cdr_hook_fn fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_cdr_hook_lock);
    for (int i = 0; i < g_cdr_hook_n; ++i)
        if (g_cdr_hooks[i].fn == fn && g_cdr_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_cdr_hook_lock);
            return NSBC_OK;
        }
    if (g_cdr_hook_n >= B2B_CDR_HOOK_MAX) {
        pthread_mutex_unlock(&g_cdr_hook_lock);
        return NSBC_NOSPC;
    }
    g_cdr_hooks[g_cdr_hook_n].fn = fn;
    g_cdr_hooks[g_cdr_hook_n].ud = ud;
    __atomic_store_n(&g_cdr_hook_n, g_cdr_hook_n + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_cdr_hook_lock);
    return NSBC_OK;
}

void b2b_cdr_hook_rm(b2b_cdr_hook_fn fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_cdr_hook_lock);
    int out = 0;
    for (int i = 0; i < g_cdr_hook_n; ++i) {
        if (g_cdr_hooks[i].fn == fn && g_cdr_hooks[i].ud == ud) continue;
        if (out != i) g_cdr_hooks[out] = g_cdr_hooks[i];
        ++out;
    }
    __atomic_store_n(&g_cdr_hook_n, out, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_cdr_hook_lock);
}

int b2b_media_view_hook_add(b2b_media_view_fn fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_mv_hook_lock);
    for (int i = 0; i < g_mv_hook_n; ++i)
        if (g_mv_hooks[i].fn == fn && g_mv_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_mv_hook_lock);
            return NSBC_OK;
        }
    if (g_mv_hook_n >= B2B_REGISTER_HOOK_MAX) {
        pthread_mutex_unlock(&g_mv_hook_lock);
        return NSBC_NOSPC;
    }
    g_mv_hooks[g_mv_hook_n].fn = fn;
    g_mv_hooks[g_mv_hook_n].ud = ud;
    __atomic_store_n(&g_mv_hook_n, g_mv_hook_n + 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mv_hook_lock);
    return NSBC_OK;
}

void b2b_media_view_hook_rm(b2b_media_view_fn fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_mv_hook_lock);
    int out = 0;
    for (int i = 0; i < g_mv_hook_n; ++i) {
        if (g_mv_hooks[i].fn == fn && g_mv_hooks[i].ud == ud) continue;
        if (out != i) g_mv_hooks[out] = g_mv_hooks[i];
        ++out;
    }
    __atomic_store_n(&g_mv_hook_n, out, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_mv_hook_lock);
}

/* ================================================================
 * B2BUA 内部触发/快照原语（供 b2bua.c / b2b_diag.c 调用）
 * ================================================================ */

void b2b__run_end_hooks(b2b_call_t *c, int a_final)
{
    b2b_call_destroy_cb fns[B2B_END_HOOK_MAX];
    void *uds[B2B_END_HOOK_MAX];
    int n = 0;
    pthread_mutex_lock(&g_end_hook_lock);
    for (int i = 0; i < g_end_hook_n && n < B2B_END_HOOK_MAX; ++i) {
        fns[n] = g_end_hooks[i].fn;
        uds[n] = g_end_hooks[i].ud;
        ++n;
    }
    pthread_mutex_unlock(&g_end_hook_lock);
    for (int i = 0; i < n; ++i)
        fns[i](c, a_final, uds[i]);
}

int b2b__sdp_hook_count(b2b_sdp_hook_kind_t kind)
{
    if (kind < 0 || kind >= B2B_SDP_HOOK_KINDS) return 0;
    return __atomic_load_n(&g_sdp_hook_n[kind], __ATOMIC_ACQUIRE);
}

int b2b__sdp_hooks_snapshot(b2b_sdp_hook_kind_t kind,
                            b2b_sdp_hook_slot_t *out, int cap)
{
    if (kind < 0 || kind >= B2B_SDP_HOOK_KINDS || !out || cap <= 0) return 0;
    pthread_mutex_lock(&g_sdp_hook_lock);
    int hn = g_sdp_hook_n[kind];
    if (hn > cap) hn = cap;
    for (int i = 0; i < hn; ++i)
        out[i] = g_sdp_hooks[kind][i];
    pthread_mutex_unlock(&g_sdp_hook_lock);
    return hn;
}

int b2b__reg_hook_count(void)
{
    return __atomic_load_n(&g_reg_hook_n, __ATOMIC_ACQUIRE);
}

int b2b__run_reg_hooks(sip_tr_proto_t proto, const nsbc_sa_t *peer,
                       sip_msg_t *m, sip_txn_t *t)
{
    b2b_register_fn fns[B2B_REGISTER_HOOK_MAX];
    void *uds[B2B_REGISTER_HOOK_MAX];
    int n = 0;
    pthread_mutex_lock(&g_reg_hook_lock);
    for (int i = 0; i < g_reg_hook_n && n < B2B_REGISTER_HOOK_MAX; ++i) {
        fns[n] = g_reg_hooks[i].fn;
        uds[n] = g_reg_hooks[i].ud;
        ++n;
    }
    pthread_mutex_unlock(&g_reg_hook_lock);
    int handled = 0;
    for (int i = 0; i < n; ++i) {
        int rc = fns[i](proto, peer, m, NULL, 0, t, uds[i]);
        llog(LOG_DEBUG, "b2b", "REGISTER hook[%d] rc=%d", i, rc);
        if (rc == NSBC_PERM_DENIED) { handled = 1; break; }
        if (rc == NSBC_OK) handled = 1;
    }
    return handled;
}

int b2b__resp_hook_count(void)
{
    return __atomic_load_n(&g_resp_hook_n, __ATOMIC_ACQUIRE);
}

void b2b__run_resp_hooks(const char *callid, int status, const char *www_val)
{
    b2b_resp_hook_fn fns[B2B_RESP_HOOK_MAX];
    void *uds[B2B_RESP_HOOK_MAX];
    int n = 0;
    pthread_mutex_lock(&g_resp_hook_lock);
    for (int i = 0; i < g_resp_hook_n && n < B2B_RESP_HOOK_MAX; ++i) {
        fns[n] = g_resp_hooks[i].fn;
        uds[n] = g_resp_hooks[i].ud;
        ++n;
    }
    pthread_mutex_unlock(&g_resp_hook_lock);
    for (int i = 0; i < n; ++i)
        fns[i](callid, status, www_val, uds[i]);
}

int b2b__cdr_hook_count(void)
{
    return __atomic_load_n(&g_cdr_hook_n, __ATOMIC_ACQUIRE);
}

void b2b__run_cdr_hooks(const cdr_event_t *ev)
{
    b2b_cdr_hook_fn fns[B2B_CDR_HOOK_MAX];
    void *uds[B2B_CDR_HOOK_MAX];
    int n = 0;
    pthread_mutex_lock(&g_cdr_hook_lock);
    for (int i = 0; i < g_cdr_hook_n && n < B2B_CDR_HOOK_MAX; ++i) {
        fns[n] = g_cdr_hooks[i].fn;
        uds[n] = g_cdr_hooks[i].ud;
        ++n;
    }
    pthread_mutex_unlock(&g_cdr_hook_lock);
    for (int i = 0; i < n; ++i)
        fns[i](uds[i], ev);
}

int b2b__media_view_hook_count(void)
{
    return __atomic_load_n(&g_mv_hook_n, __ATOMIC_ACQUIRE);
}

int b2b__run_media_view_hooks(b2b_call_t *c, int leg, b2b_media_view_t *mv)
{
    b2b_media_view_fn fns[B2B_REGISTER_HOOK_MAX];
    void *uds[B2B_REGISTER_HOOK_MAX];
    int n = 0;
    pthread_mutex_lock(&g_mv_hook_lock);
    for (int k = 0; k < g_mv_hook_n && n < B2B_REGISTER_HOOK_MAX; ++k) {
        fns[n] = g_mv_hooks[k].fn;
        uds[n] = g_mv_hooks[k].ud;
        ++n;
    }
    pthread_mutex_unlock(&g_mv_hook_lock);
    int any_ok = 0;
    for (int k = 0; k < n; ++k) {
        if (fns[k](c, leg, mv, uds[k]) == NSBC_OK)
            any_ok = 1;
    }
    return any_ok;
}
