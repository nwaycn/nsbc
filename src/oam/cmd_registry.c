/* 命令注册表（REQ-OAM-008）
 *
 * 装配：oam 模块 init 建 cmd_reg，内建命令（show registrations/
 * calls/counters、reload、stop 等）与各模块命令同表登记；obs_control
 * 控制连接把已认证级别写入 cmd_ctx_t 后调 cmd_execute。
 * L2 二次授权：P0 仅级别位判定（未过级拒绝并提示重认证）；TOTP/
 * 确认令牌在 P1 认证模块补（cmd_ctx_l2_grant 是其回填口）。
 */
#include "cmd_registry.h"
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* 池槽位固定地址、绝不中途搬运/释放，执行器持池槽指针做 refcnt 计数，
 * 即使 active[] 指针数组在并发 unregister 时压缩移动也不会串槽。 */
typedef struct cmd_entry {
    cmd_desc_t d;
    int used;
    int removed;
    int refcnt;      /* 正在执行 fn 的线程数（用 __atomic_* 原子增减，与 rdlock/wrlock 配合） */
} cmd_entry_t;

struct cmd_reg {
    pthread_rwlock_t lock; /* 命令表读写锁：execute/查询读锁并行，register/unregister 写锁互斥 */
    pthread_mutex_t done_lock; /* 仅在等待/通知在飞 refcnt 归零时使用（低频，不阻塞正常命令查找） */
    pthread_cond_t done_cond;
    cmd_entry_t pool[CMD_MAX];
    cmd_entry_t *active[CMD_MAX];
    int n;
};

int cmd_reg_create(cmd_reg_t **out)
{
    if (out == NULL)
        return NSBC_INVAL;
    cmd_reg_t *r = (cmd_reg_t *)calloc(1, sizeof(cmd_reg_t));
    if (r == NULL)
        return NSBC_NOMEM;
    pthread_rwlock_init(&r->lock, NULL);
    pthread_mutex_init(&r->done_lock, NULL);
    pthread_cond_init(&r->done_cond, NULL);
    *out = r;
    return NSBC_OK;
}

void cmd_reg_destroy(cmd_reg_t *r)
{
    if (r == NULL)
        return;
    pthread_cond_destroy(&r->done_cond);
    pthread_mutex_destroy(&r->done_lock);
    pthread_rwlock_destroy(&r->lock);
    free(r);
}

/* 调用方须持 r->lock */
static cmd_entry_t *find(cmd_reg_t *r, const char *name)
{
    for (int i = 0; i < r->n; ++i) {
        if (strcmp(r->active[i]->d.name, name) == 0)
            return r->active[i];
    }
    return NULL;
}

int cmd_register(cmd_reg_t *r, const cmd_desc_t *d)
{
    if (r == NULL || d == NULL || d->name[0] == '\0' || d->fn == NULL)
        return NSBC_INVAL;
    if (d->level != CMD_L1_MONITOR && d->level != CMD_L2_ADMIN)
        return NSBC_INVAL;

    pthread_rwlock_wrlock(&r->lock);
    cmd_entry_t *e = find(r, d->name);
    if (e != NULL) {
        /* 同名重登记（模块 reload）：在飞执行器用的是自己栈上的描述副本，
         * 覆写 e->d 只影响新进入的执行，不会改到在飞命令的 fn/ud。 */
        e->d = *d;
        pthread_rwlock_unlock(&r->lock);
        return NSBC_OK;
    }
    if (r->n >= CMD_MAX) {
        pthread_rwlock_unlock(&r->lock);
        return NSBC_NOSPC;
    }
    int slot = -1;
    for (int i = 0; i < CMD_MAX; ++i) {
        if (!r->pool[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        pthread_rwlock_unlock(&r->lock);
        return NSBC_NOSPC;
    }
    e = &r->pool[slot];
    e->d = *d;
    e->used = 1;
    e->removed = 0;
    __atomic_store_n(&e->refcnt, 0, __ATOMIC_RELAXED);
    r->active[r->n++] = e;
    pthread_rwlock_unlock(&r->lock);
    return NSBC_OK;
}

int cmd_unregister(cmd_reg_t *r, const char *name)
{
    if (r == NULL || name == NULL)
        return NSBC_INVAL;
    pthread_rwlock_wrlock(&r->lock);
    int idx = -1;
    for (int i = 0; i < r->n; ++i) {
        if (strcmp(r->active[i]->d.name, name) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        pthread_rwlock_unlock(&r->lock);
        return NSBC_NOENT;
    }
    cmd_entry_t *e = r->active[idx];
    /* 先从 active 摘除使新调用立即不可见，再等待在飞 fn 返回
     * （cmd_execute 执行 fn 时不持 r->lock，故等待不会死锁）。
     * 这样模块 fini 返回后 dlclose 时绝不还有线程在本模块命令代码里执行。 */
    for (int i = idx; i < r->n - 1; ++i)
        r->active[i] = r->active[i + 1];
    --r->n;
    e->removed = 1;
    pthread_rwlock_unlock(&r->lock);

    /* 在 r->lock 外用独立 done_lock/cond 等在飞归零：不持写锁阻塞无关命令的并发读锁查询。
     * 递减线程先将 refcnt 减到 0 再加 done_lock 广播，本端在 done_lock 内检查谓词后 cond_wait，
     * 不会发生丢唤醒。并发第二个同名 unregister 因 active 已摘除只会返回 NSBC_NOENT。 */
    pthread_mutex_lock(&r->done_lock);
    while (__atomic_load_n(&e->refcnt, __ATOMIC_ACQUIRE) > 0)
        pthread_cond_wait(&r->done_cond, &r->done_lock);
    pthread_mutex_unlock(&r->done_lock);

    pthread_rwlock_wrlock(&r->lock);
    e->used = 0;
    e->removed = 0;
    e->d.fn = NULL;
    e->d.ud = NULL;
    pthread_rwlock_unlock(&r->lock);
    return NSBC_OK;
}

int cmd_registered(cmd_reg_t *r, const char *name)
{
    if (r == NULL || name == NULL)
        return 0;
    pthread_rwlock_rdlock(&r->lock);
    int ok = find(r, name) != NULL;
    pthread_rwlock_unlock(&r->lock);
    return ok;
}

int cmd_execute(cmd_reg_t *r, cmd_ctx_t *c, int argc, char **argv)
{
    if (r == NULL || c == NULL || argc <= 0 || argv == NULL || argv[0] == NULL)
        return NSBC_INVAL;
    pthread_rwlock_rdlock(&r->lock);
    cmd_entry_t *e = find(r, argv[0]);
    if (e == NULL) {
        pthread_rwlock_unlock(&r->lock);
        return NSBC_NOENT;
    }
    if (c->authed_level < (int)e->d.level) {
        pthread_rwlock_unlock(&r->lock);
        return NSBC_PERM_DENIED;
    }
    if (e->d.level == CMD_L2_ADMIN && !c->l2_confirmed) {
        pthread_rwlock_unlock(&r->lock);
        return NSBC_PERM_DENIED; /* 控制连接据此发起二次授权 */
    }
    __atomic_add_fetch(&e->refcnt, 1, __ATOMIC_ACQ_REL);
    cmd_desc_t local = e->d;
    pthread_rwlock_unlock(&r->lock);

    /* 锁外执行命令回调，避免慢命令阻塞整个注册表查询/注册 */
    int rc = local.fn(c, argc, argv, local.ud);

    /* 原子减在飞计数：命中 0 时加 done_lock 唤醒可能在等待的 unregister（无 waiter 时开销极小） */
    if (__atomic_sub_fetch(&e->refcnt, 1, __ATOMIC_ACQ_REL) == 0) {
        pthread_mutex_lock(&r->done_lock);
        pthread_cond_broadcast(&r->done_cond);
        pthread_mutex_unlock(&r->done_lock);
    }
    return rc;
}

int cmd_help(cmd_reg_t *r, cmd_ctx_t *c, const char *prefix)
{
    if (r == NULL || c == NULL || c->io_printf == NULL)
        return NSBC_INVAL;

    /* ---- pass 1: 锁内快照匹配命令描述，锁外做 io_printf 网络输出 ---- */
    cmd_desc_t *snap = (cmd_desc_t *)malloc(CMD_MAX * sizeof(cmd_desc_t));
    if (snap == NULL)
        return NSBC_NOMEM;
    int n_shown = 0;
    size_t plen = prefix ? strlen(prefix) : 0;
    pthread_rwlock_rdlock(&r->lock);
    for (int i = 0; i < r->n; ++i) {
        cmd_desc_t *d = &r->active[i]->d;
        if (prefix != NULL && plen > 0 && strncmp(d->name, prefix, plen) != 0)
            continue;
        snap[n_shown++] = *d;
    }
    pthread_rwlock_unlock(&r->lock);
    if (n_shown == 0) {
        free(snap);
        return 0;
    }

    /* ---- pass 2: 按 group 分组打印（保持原输出格式与顺序） ---- */
    int total = 0;
    int used[CMD_MAX];
    memset(used, 0, sizeof(used));

    for (int pass = 0; pass < 2; ++pass) {  /* pass 0=有 group, pass 1=空 group */
        int any_in_group = 0;
        char cur_group[CMD_GROUP_MAX] = "";
        for (int i = 0; i < n_shown; ++i) {
            if (used[i]) continue;
            const char *g = snap[i].group;
            int has_group = (g && g[0] != '\0');
            if ((pass == 0 && !has_group) || (pass == 1 && has_group))
                continue;
            /* 打组标题 */
            if (g && g[0] != '\0') {
                if (strcmp(cur_group, g) != 0) {
                    snprintf(cur_group, sizeof(cur_group), "%s", g);
                    c->io_printf(c->io_ud, "\n  [%s]\r\n", g);
                    any_in_group = 1;
                }
            } else {
                if (!any_in_group) {
                    c->io_printf(c->io_ud, "\n  [misc]\r\n");
                    any_in_group = 1;
                }
            }
            c->io_printf(c->io_ud, "    %-22s [%c] %s\r\n", snap[i].name,
                         snap[i].level == CMD_L2_ADMIN ? '2' : '1', snap[i].help);
            used[i] = 1;
            ++total;
        }
    }
    free(snap);
    return total;
}

int cmd_count(cmd_reg_t *r)
{
    if (r == NULL)
        return 0;
    pthread_rwlock_rdlock(&r->lock);
    int n = r->n;
    pthread_rwlock_unlock(&r->lock);
    return n;
}

void cmd_ctx_l2_grant(cmd_ctx_t *c)
{
    if (c != NULL)
        c->l2_confirmed = 1;
}

void cmd_ctx_l2_revoke(cmd_ctx_t *c)
{
    if (c != NULL)
        c->l2_confirmed = 0;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
