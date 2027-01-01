/* endpoint_registry.c — Phase 1 新建：协议端点自注册 + 安全卸载
 *
 * 设计来源：白皮书 §2.1 endpoint_ops_t + §2.3 安全卸载模板
 * 原子风格：项目约定 __atomic 内置函数（非 C11 stdatomic.h）
 *
 * 使用流程（模块 init）：
 *   endpoint_ops_t ops = { .name="sip", .accept=..., ... };
 *   endpoint_registry_register(&ops);
 *   // ... module fini:
 *   endpoint_registry_unregister("sip");  // 内部会先置 unloading + 自旋 wait
 *
 * 调用流程（signaling 入站处理）：
 *   int slot = -1;
 *   const endpoint_ops_t *ops = endpoint_registry_find_inc("sip", &slot);
 *   if (ops) { ops->handle_invite(ctx, call); endpoint_registry_dec(slot); }
 */
#include "endpoint_registry.h"
#include "log.h"
#include <pthread.h>
#include <stddef.h>
#include <string.h>
#include <sched.h>
#include <time.h>

/* === 条目结构（白皮书安全卸载模板） === */
typedef struct {
    const endpoint_ops_t *ops;   /* ops 指针（动态模块卸载后会悬空，必须先 unloading+wait） */
    volatile int refcnt;        /* 当前在执行的回调数（__atomic_fetch_add/sub） */
    volatile int unloading;     /* 卸载标记：1=阻止新调用进来 */
} ep_slot_t;

static ep_slot_t g_slots[ENDPOINT_MAX];
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

/* === 注册 === */
int endpoint_registry_register(const endpoint_ops_t *ops)
{
    if (!ops || !ops->name || !ops->name[0]) return NSBC_INVAL;

    pthread_mutex_lock(&g_lock);
    /* 同名已存在 → NSBC_EXISTS（endpoint 协议不应被覆盖） */
    for (int i = 0; i < ENDPOINT_MAX; ++i) {
        if (g_slots[i].ops && strcmp(g_slots[i].ops->name, ops->name) == 0) {
            pthread_mutex_unlock(&g_lock);
            log_warn("endpoint_reg", "'%s' already registered", ops->name);
            return NSBC_EXISTS;
        }
    }
    /* 找空槽 */
    for (int i = 0; i < ENDPOINT_MAX; ++i) {
        if (g_slots[i].ops == NULL && __atomic_load_n(&g_slots[i].unloading, __ATOMIC_RELAXED) == 0) {
            __atomic_store_n(&g_slots[i].ops, ops, __ATOMIC_RELEASE);
            __atomic_store_n(&g_slots[i].refcnt, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&g_slots[i].unloading, 0, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&g_lock);
            log_info("endpoint_reg", "registered '%s' slot=%d", ops->name, i);
            return NSBC_OK;
        }
    }
    pthread_mutex_unlock(&g_lock);
    log_err("endpoint_reg", "table full (%d)", ENDPOINT_MAX);
    return NSBC_NOSPC;
}

/* === 查找 + INC === */
const endpoint_ops_t *endpoint_registry_find_inc(const char *name, int *out_slot)
{
    if (!name || !name[0]) return NULL;
    /* 持 g_lock 完成「检查未卸载 + refcnt++」，与 unload_wait 置 unloading 互斥，
     * 消除先检查后加引用的 TOCTOU 窗口。 */
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < ENDPOINT_MAX; ++i) {
        ep_slot_t *s = &g_slots[i];
        if (s->unloading || !s->ops) continue;
        if (strcmp(s->ops->name, name) == 0) {
            const endpoint_ops_t *op = s->ops;
            __atomic_fetch_add(&s->refcnt, 1, __ATOMIC_ACQ_REL);
            pthread_mutex_unlock(&g_lock);
            if (out_slot) *out_slot = i;
            return op;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return NULL;
}

/* === 查找（不带 INC，只查） === */
const endpoint_ops_t *endpoint_registry_find(const char *name)
{
    if (!name || !name[0]) return NULL;
    for (int i = 0; i < ENDPOINT_MAX; ++i) {
        if (__atomic_load_n(&g_slots[i].unloading, __ATOMIC_ACQUIRE)) continue;
        const endpoint_ops_t *op = __atomic_load_n(&g_slots[i].ops, __ATOMIC_ACQUIRE);
        if (op && strcmp(op->name, name) == 0) return op;
    }
    return NULL;
}

/* === DEC === */
void endpoint_registry_dec(int slot)
{
    if (slot < 0 || slot >= ENDPOINT_MAX) return;
    __atomic_fetch_sub(&g_slots[slot].refcnt, 1, __ATOMIC_ACQ_REL);
}

/* === 卸载等待 === */
static uint64_t ep_mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)(ts.tv_nsec / 1000000);
}

int endpoint_registry_unload_wait(const char *name, int timeout_ms)
{
    if (!name || !name[0]) return NSBC_INVAL;

    pthread_mutex_lock(&g_lock);
    int slot = -1;
    for (int i = 0; i < ENDPOINT_MAX; ++i) {
        if (g_slots[i].ops && !g_slots[i].unloading &&
            strcmp(g_slots[i].ops->name, name) == 0) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_lock);
        return NSBC_NOENT;
    }

    /* 1. 持锁置 unloading=true：与 find_inc/try_accept 的锁内 refcnt++ 互斥 */
    __atomic_store_n(&g_slots[slot].unloading, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_lock);

    /* 2. 等待 refcnt→0（按单调时钟计算真实超时） */
    uint64_t start_ms = ep_mono_ms();
    while (__atomic_load_n(&g_slots[slot].refcnt, __ATOMIC_ACQUIRE) > 0) {
        if (timeout_ms > 0 && ep_mono_ms() - start_ms >= (uint64_t)timeout_ms) {
            /* 超时回滚 unloading=0，避免槽位永久卡死/污染复用 */
            pthread_mutex_lock(&g_lock);
            if (g_slots[slot].ops)
                __atomic_store_n(&g_slots[slot].unloading, 0, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&g_lock);
            log_err("endpoint_reg",
                    "unload '%s' timeout (refcnt=%d) — rollback unloading=false",
                    name, __atomic_load_n(&g_slots[slot].refcnt, __ATOMIC_ACQUIRE));
            return NSBC_BUSY;
        }
        struct timespec ts = { .tv_sec = 0, .tv_nsec = 1000 * 1000 }; /* 1ms */
        nanosleep(&ts, NULL);
    }

    /* 3. 持锁复核 refcnt 仍为 0 后清空 ops；复位 unloading 使空槽可复用 */
    pthread_mutex_lock(&g_lock);
    if (g_slots[slot].ops &&
        __atomic_load_n(&g_slots[slot].refcnt, __ATOMIC_ACQUIRE) == 0) {
        __atomic_store_n(&g_slots[slot].ops, NULL, __ATOMIC_RELEASE);
        __atomic_store_n(&g_slots[slot].unloading, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_lock);
        log_info("endpoint_reg", "unloaded '%s' slot=%d (clean)", name, slot);
        return NSBC_OK;
    }
    if (g_slots[slot].ops)
        __atomic_store_n(&g_slots[slot].unloading, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_lock);
    return NSBC_BUSY;
}

/* === 显式 unregister（等 refcnt→0 + 清空条目） === */
int endpoint_registry_unregister(const char *name)
{
    return endpoint_registry_unload_wait(name, 5000);  /* 默认 5s 超时 */
}

/* === 计数 === */
int endpoint_registry_count(void)
{
    int n = 0;
    for (int i = 0; i < ENDPOINT_MAX; ++i) {
        if (__atomic_load_n(&g_slots[i].ops, __ATOMIC_ACQUIRE) != NULL) ++n;
    }
    return n;
}

/* === 按槽位号查（OAM show endpoints 遍历用）===
 *
 * 返回 ops 指针（NULL=空槽），带 unloading 标记判断。
 * 运行期只读，零锁（同 try_accept 性能审计结论）。*/
const endpoint_ops_t *endpoint_registry_find_by_slot(int slot, int *out_unloading, int *out_refcnt)
{
    if (slot < 0 || slot >= ENDPOINT_MAX) return NULL;
    int unloading = __atomic_load_n(&g_slots[slot].unloading, __ATOMIC_ACQUIRE);
    const endpoint_ops_t *op = __atomic_load_n(&g_slots[slot].ops, __ATOMIC_ACQUIRE);
    if (out_unloading) *out_unloading = unloading;
    if (out_refcnt)    *out_refcnt    = unloading ? 0
                                    : (int)__atomic_load_n(&g_slots[slot].refcnt, __ATOMIC_RELAXED);
    return op;
}

/* === Phase 5 XL: try_accept — 遍历所有 endpoint ===
 *
 * 遍历所有 ENDPOINT_MAX 槽，跳过 unloading 条目，对每个已注册 endpoint 调 accept。
 * 第一个 accept 返回 NSBC_OK 或 NSBC_PERM_DENIED 的就接管。
 * 调用 accept 前先持槽位 refcnt，未接管则释放该临时引用，防止卸载在 accept 期间清空 ops。
 * accept 内部创建的 endpoint 私有 ctx 通过 out_ctx 返回（调用方后续传给 handle_invite）。 */
const endpoint_ops_t *endpoint_registry_try_accept(sip_msg_t *m, int *out_slot, void **out_ctx)
{
    if (!m) return NULL;

    for (int i = 0; i < ENDPOINT_MAX; ++i) {
        /* 空槽无锁快速跳过：纯原子读不修改 g_lock 缓存行、不触发跨核锁争抢，
         * 仅非空候选槽进锁内与 unload_wait 的 unloading 标记互斥完成 refcnt++。 */
        if (!__atomic_load_n(&g_slots[i].ops, __ATOMIC_ACQUIRE))
            continue;
        const endpoint_ops_t *op = NULL;
        pthread_mutex_lock(&g_lock);
        if (!g_slots[i].unloading && g_slots[i].ops && g_slots[i].ops->accept) {
            op = g_slots[i].ops;
            __atomic_fetch_add(&g_slots[i].refcnt, 1, __ATOMIC_ACQ_REL);
        }
        pthread_mutex_unlock(&g_lock);
        if (!op) continue;

        /* 在引用已持有时调外部 accept（锁外调用，避免 accept 重入注册表死锁） */
        void *ep_ctx = NULL;
        int rc = op->accept(m, &ep_ctx);
        if (rc == NSBC_OK || rc == NSBC_PERM_DENIED) {
            /* 命中 — 引用已持有，调用方负责 endpoint_registry_dec(i) */
            if (out_slot) *out_slot = i;
            if (out_ctx)  *out_ctx  = ep_ctx;
            return op;
        }
        endpoint_registry_dec(i);
    }

    return NULL;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
