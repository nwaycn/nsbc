/* ai_backend_registry.c — Phase 2 新建：AI 后端自注册 + 安全卸载
 *
 * 设计来源：白皮书 §2.1 ai_backend_ops_t + §2.3 安全卸载模板
 * 原子风格：项目约定 __atomic 内置函数（非 C11 stdatomic.h）
 *
 * 与 endpoint_registry 的关键差异：register 同名已存在 → **覆盖**
 * （AI backend 场景：动态模块 reload 同 backend 版本时，新 ud 指针
 * 替换旧指针；调用方假设覆盖时无并发执行中，refcnt/unloading 保持原值）
 */
#include "ai_backend_registry.h"
#include "log.h"
#include <pthread.h>
#include <stddef.h>
#include <string.h>
#include <sched.h>
#include <time.h>

/* === 条目结构（白皮书安全卸载模板） === */
typedef struct {
    const ai_backend_ops_t *ops;   /* ops 指针（动态模块卸载后会悬空，必须先 unloading+wait） */
    volatile int refcnt;        /* 当前在执行的回调数（__atomic_fetch_add/sub） */
    volatile int unloading;     /* 卸载标记：1=阻止新调用进来 */
} ab_slot_t;

static ab_slot_t g_backends[AI_BACKEND_MAX];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* =========================================================================
 * REQ-AI-MEDIA-001 / REQ-AI-TRANSFER-001: Pass-through 函数指针注册表
 *
 * 为什么在 ai_backend_registry.c（主二进制）：
 *   ai_dialog 编译成 mod_ai_dialog.so —— 主二进制链接器看不到 .so 里的符号。
 *   所以 4 个 pass-through 公共 API 在主二进制里实现为 wrapper，
 *   内部通过这些函数指针转发。mod_ai_dialog.so 的 ai_init 里注册。
 * ========================================================================= */
static ai_passthrough_fns_t g_passthrough = { 0 };  /* 全 NULL = 模块未加载 */
static pthread_mutex_t g_passthrough_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_passthrough_cond = PTHREAD_COND_INITIALIZER;
static int g_passthrough_refcnt = 0;     /* 锁内统计在途 wrapper 调用数 */
static int g_passthrough_unloading = 0;  /* 1=unregister 中，拒绝新引用 */

/* 锁内取引用并整体快照函数表，锁外调用快照指针，用完释放引用：
 * 保证调用期间 .so 不会被 unregister+dlclose 卸载。 */
static int passthrough_acquire(ai_passthrough_fns_t *out)
{
    pthread_mutex_lock(&g_passthrough_lock);
    if (g_passthrough_unloading || !g_passthrough.set_producer) {
        pthread_mutex_unlock(&g_passthrough_lock);
        return 0;
    }
    *out = g_passthrough;
    g_passthrough_refcnt++;
    pthread_mutex_unlock(&g_passthrough_lock);
    return 1;
}

static void passthrough_release(void)
{
    pthread_mutex_lock(&g_passthrough_lock);
    if (--g_passthrough_refcnt == 0)
        pthread_cond_broadcast(&g_passthrough_cond);
    pthread_mutex_unlock(&g_passthrough_lock);
}

int ai_passthrough_register_fns(const ai_passthrough_fns_t *fns)
{
    if (!fns || !fns->set_producer || !fns->get_rx_audio ||
        !fns->send_tx_audio || !fns->request_transfer) {
        log_err("ai_backend", "passthrough register: fn pointer missing");
        return NSBC_INVAL;
    }
    if (!fns->attach)
        log_warn("ai_backend", "passthrough register: attach missing "
                               "(originate &ai 不可用)");
    pthread_mutex_lock(&g_passthrough_lock);
    if (g_passthrough_unloading) {
        pthread_mutex_unlock(&g_passthrough_lock);
        return NSBC_BUSY;
    }
    g_passthrough = *fns;
    pthread_mutex_unlock(&g_passthrough_lock);
    log_info("ai_backend", "passthrough fns registered (ai_dialog ready)");
    return NSBC_OK;
}

int ai_passthrough_unregister(void)
{
    pthread_mutex_lock(&g_passthrough_lock);
    g_passthrough_unloading = 1;
    /* wrapper 均非阻塞；必须等全部在途调用离开 .so 后才能清零并返回给 fini 做 dlclose。
     * 不超时强清，否则模块忽略返回值仍会 dlclose 导致执行中代码页被 unmap。 */
    while (g_passthrough_refcnt > 0)
        pthread_cond_wait(&g_passthrough_cond, &g_passthrough_lock);
    memset(&g_passthrough, 0, sizeof(g_passthrough));
    g_passthrough_unloading = 0;  /* 复位标志，允许后续模块重载再次注册 */
    pthread_mutex_unlock(&g_passthrough_lock);
    log_info("ai_backend", "passthrough fns unregistered (ai_dialog fini)");
    return NSBC_OK;
}

int ai_passthrough_available(void)
{
    pthread_mutex_lock(&g_passthrough_lock);
    int avail = (!g_passthrough_unloading && g_passthrough.set_producer) ? 1 : 0;
    pthread_mutex_unlock(&g_passthrough_lock);
    return avail;
}

/* --- 4 个 wrapper --- */

int ai_set_producer(void *call_key, int producer)
{
    ai_passthrough_fns_t fns;
    if (!passthrough_acquire(&fns)) return NSBC_NOENT;
    int rc = fns.set_producer(call_key, producer);
    passthrough_release();
    return rc;
}

size_t ai_get_rx_audio(void *call_key, uint8_t *out_buf, size_t out_max_len)
{
    ai_passthrough_fns_t fns;
    if (!passthrough_acquire(&fns)) return 0;
    size_t n = fns.get_rx_audio(call_key, out_buf, out_max_len);
    passthrough_release();
    return n;
}

int ai_send_tx_audio(void *call_key, const uint8_t *data, size_t len, int format)
{
    ai_passthrough_fns_t fns;
    if (!passthrough_acquire(&fns)) return NSBC_NOENT;
    int rc = fns.send_tx_audio(call_key, data, len, format);
    passthrough_release();
    return rc;
}

int ai_request_transfer(void *call_key, const char *dest)
{
    ai_passthrough_fns_t fns;
    if (!passthrough_acquire(&fns)) return NSBC_NOENT;
    int rc = fns.request_transfer(call_key, dest);
    passthrough_release();
    return rc;
}

int ai_attach_call(void *call_key, const char *backend)
{
    ai_passthrough_fns_t fns;
    if (!passthrough_acquire(&fns)) return NSBC_NOENT;
    int rc = NSBC_NOENT;
    if (fns.attach)
        rc = fns.attach(call_key, backend);
    passthrough_release();
    return rc;
}

/* === 注册（AI backend 允许同名覆盖，endpoint 不允许） === */
int ai_backend_registry_register(const ai_backend_ops_t *ops)
{
    if (!ops || !ops->name || !ops->name[0]) return NSBC_INVAL;

    pthread_mutex_lock(&g_lock);

    /* 同名已存在 → 覆盖（AI backend reload 场景）；正在卸载的槽位拒绝覆盖 */
    for (int i = 0; i < AI_BACKEND_MAX; ++i) {
        const ai_backend_ops_t *cur = __atomic_load_n(&g_backends[i].ops, __ATOMIC_ACQUIRE);
        if (cur && strcmp(cur->name, ops->name) == 0) {
            if (__atomic_load_n(&g_backends[i].unloading, __ATOMIC_ACQUIRE)) {
                pthread_mutex_unlock(&g_lock);
                return NSBC_BUSY;
            }
            __atomic_store_n(&g_backends[i].ops, ops, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&g_lock);
            log_info("ai_backend", "overwritten '%s' slot=%d (reload)", ops->name, i);
            return NSBC_OK;
        }
    }

    /* 找空槽 */
    for (int i = 0; i < AI_BACKEND_MAX; ++i) {
        if (__atomic_load_n(&g_backends[i].ops, __ATOMIC_ACQUIRE) == NULL &&
            __atomic_load_n(&g_backends[i].unloading, __ATOMIC_RELAXED) == 0) {
            __atomic_store_n(&g_backends[i].refcnt, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_backends[i].unloading, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_backends[i].ops, ops, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&g_lock);
            log_info("ai_backend", "registered '%s' slot=%d", ops->name, i);
            return NSBC_OK;
        }
    }
    pthread_mutex_unlock(&g_lock);
    log_err("ai_backend", "table full (%d)", AI_BACKEND_MAX);
    return NSBC_NOSPC;
}

/* === 查找 + INC === */
const ai_backend_ops_t *ai_backend_registry_find_inc(const char *name, int *out_slot)
{
    if (!name || !name[0]) return NULL;
    /* 持 g_lock 完成 unloading 检查与 refcnt 自增，与 unload_wait 置 unloading 互斥，
     * 消除“检查后未加引用前被 unload 放行并 dlclose”的 TOCTOU 窗口。 */
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < AI_BACKEND_MAX; ++i) {
        if (__atomic_load_n(&g_backends[i].unloading, __ATOMIC_ACQUIRE)) continue;
        const ai_backend_ops_t *op = __atomic_load_n(&g_backends[i].ops, __ATOMIC_ACQUIRE);
        if (op && strcmp(op->name, name) == 0) {
            __atomic_fetch_add(&g_backends[i].refcnt, 1, __ATOMIC_ACQ_REL);
            pthread_mutex_unlock(&g_lock);
            if (out_slot) *out_slot = i;
            return op;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* === 查找（不带 INC，只查） === */
const ai_backend_ops_t *ai_backend_registry_find(const char *name)
{
    if (!name || !name[0]) return NULL;
    for (int i = 0; i < AI_BACKEND_MAX; ++i) {
        if (__atomic_load_n(&g_backends[i].unloading, __ATOMIC_ACQUIRE)) continue;
        const ai_backend_ops_t *op = __atomic_load_n(&g_backends[i].ops, __ATOMIC_ACQUIRE);
        if (op && strcmp(op->name, name) == 0) return op;
    }
    return NULL;
}

/* === DEC === */
void ai_backend_registry_dec(int slot)
{
    if (slot < 0 || slot >= AI_BACKEND_MAX) return;
    __atomic_fetch_sub(&g_backends[slot].refcnt, 1, __ATOMIC_ACQ_REL);
}

/* === 卸载等待 === */
int ai_backend_registry_unload_wait(const char *name, int timeout_ms)
{
    if (!name || !name[0]) return NSBC_INVAL;

    pthread_mutex_lock(&g_lock);
    int slot = -1;
    for (int i = 0; i < AI_BACKEND_MAX; ++i) {
        const ai_backend_ops_t *cur = __atomic_load_n(&g_backends[i].ops, __ATOMIC_ACQUIRE);
        if (cur && strcmp(cur->name, name) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOENT;
    }

    /* 1. 持 g_lock 先置 unloading=true：此后 find_inc 无法在置位前漏过检查并后加 refcnt */
    __atomic_store_n(&g_backends[slot].unloading, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_lock);

    /* 2. 自旋等待 refcnt→0 */
    int spins = 0;
    int deadline_us = timeout_ms > 0 ? timeout_ms * 1000 : 0;
    while (__atomic_load_n(&g_backends[slot].refcnt, __ATOMIC_ACQUIRE) > 0) {
        if (deadline_us > 0 && spins > deadline_us / 1000) {
            log_err("ai_backend",
                    "unload '%s' timeout (refcnt=%d) — keeping slot but unloading=true",
                    name, __atomic_load_n(&g_backends[slot].refcnt, __ATOMIC_ACQUIRE));
            return NSBC_BUSY;
        }
        sched_yield();
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000 * 1000 }; /* 1ms */
        nanosleep(&ts, NULL);
        ++spins;
    }

    /* 3. 安全清空 ops 指针并复位 unloading（同一锁内完成，空槽可立即复用重注册） */
    pthread_mutex_lock(&g_lock);
    __atomic_store_n(&g_backends[slot].ops, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_backends[slot].unloading, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_lock);
    log_info("ai_backend", "unloaded '%s' slot=%d (clean)", name, slot);
    return NSBC_OK;
}

/* === 显式 unregister（等 refcnt→0 + 清空条目） === */
int ai_backend_registry_unregister(const char *name)
{
    return ai_backend_registry_unload_wait(name, 5000);  /* 默认 5s 超时 */
}

/* === 计数 === */
int ai_backend_registry_count(void)
{
    int n = 0;
    for (int i = 0; i < AI_BACKEND_MAX; ++i) {
        if (__atomic_load_n(&g_backends[i].ops, __ATOMIC_ACQUIRE) != NULL) ++n;
    }
    return n;
}

/* === 按 slot 查找（给 OAM show ai_backends 遍历用，不带 INC）=== */
const ai_backend_ops_t *ai_backend_registry_find_by_slot(int slot)
{
    if (slot < 0 || slot >= AI_BACKEND_MAX) return NULL;
    return __atomic_load_n(&g_backends[slot].ops, __ATOMIC_ACQUIRE);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
