#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "module.h"
#include "log.h"
#include <pthread.h>

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <dlfcn.h>  /* REQ-ARCH-010：动态模块加载是一等公民（-ldl） */
#include <unistd.h> /* access / readlink */

/* category → 显示名 */
const char *mod_category_name(mod_category_t cat) {
    switch (cat) {
    case MOD_CAT_CORE:          return "core";
    case MOD_CAT_CODEC:         return "codec";
    case MOD_CAT_MEDIA_BUG:     return "media_bug";
    case MOD_CAT_ENDPOINT:      return "endpoint";
    case MOD_CAT_APPLICATION:   return "application";
    case MOD_CAT_BILLING:       return "billing";
    case MOD_CAT_SECURITY:      return "security";
    case MOD_CAT_OBSERVABILITY: return "observability";
    case MOD_CAT_CALL_CENTER:   return "call_center";
    case MOD_CAT_AI:            return "ai";
    case MOD_CAT_OUTBOUND:      return "outbound";
    case MOD_CAT_UTILITY:       return "utility";
    default:                    return "unknown";
    }
}

/* REQ-ARCH-010/011：描述符注册 + 分层拓扑初始化（fail-fast） */

typedef struct {
    const nsbc_module_t *d;
    mod_state_t st;
    void *handle; /* dlopen 句柄（可选） */
} ment_t;

struct nsbc_modmgr {
    ment_t *v;
    unsigned n;
    unsigned cap;
    /* 本次 init 的 DFS 临时状态 */
    unsigned char *color; /* 0 白 1 灰 2 黑 */
    ment_t **order;
    pthread_mutex_t lock;    /* 保护 v/n/cap/color 表项读写；绝不持此锁跨 init/fini/stop 回调 */
    pthread_mutex_t op_lock; /* 递归锁：串行化 load/unload/reload 整个生命周期 */
};

/* Phase 5 CLI：全局 modmgr 指针（OAM show modules 等命令访问）
 * main.c 在 modmgr_create 后调 modmgr_set_global()，nsbcd_shutdown 时置 NULL */
static nsbc_modmgr_t *g_modmgr_global = NULL;

void modmgr_set_global(nsbc_modmgr_t *m) { g_modmgr_global = m; }
nsbc_modmgr_t *modmgr_get_global(void)   { return g_modmgr_global; }

int modmgr_create(nsbc_modmgr_t **out)
{
    if (!out) return NSBC_INVAL;
    nsbc_modmgr_t *m = calloc(1, sizeof(*m));
    if (!m)
        return NSBC_NOMEM;
    pthread_mutex_init(&m->lock, NULL);
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&m->op_lock, &attr);
    pthread_mutexattr_destroy(&attr);

    m->cap = 32;
    m->v = calloc(m->cap, sizeof(ment_t));
    m->color = calloc(m->cap, 1);
    m->order = calloc(m->cap, sizeof(ment_t *));
    if (!m->v || !m->color || !m->order) {
        free(m->v);
        free(m->color);
        free(m->order);
        pthread_mutex_destroy(&m->op_lock);
        pthread_mutex_destroy(&m->lock);
        free(m);
        return NSBC_NOMEM;
    }
    *out = m;
    return NSBC_OK;
}

void modmgr_destroy(nsbc_modmgr_t *m)
{
    if (!m)
        return;
    for (unsigned i = 0; i < m->n; ++i) {
        if (m->v[i].handle)
            dlclose(m->v[i].handle);
    }
    free(m->v);
    free(m->color);
    free(m->order);
    pthread_mutex_destroy(&m->op_lock);
    pthread_mutex_destroy(&m->lock);
    free(m);
}

/* 内部不加锁查找：调用方须持 m->lock 或处于单线程启动期 */
static int find_idx(nsbc_modmgr_t *m, const char *name)
{
    for (unsigned i = 0; i < m->n; ++i)
        if (m->v[i].d && strcmp(m->v[i].d->name, name) == 0)
            return (int)i;
    return -1;
}

int modmgr_register(nsbc_modmgr_t *m, const nsbc_module_t *mod)
{
    if (!m || !mod || !mod->name || mod->abi != NSBC_MOD_ABI) {
        llog(LOG_ERR, "mod", "bad descriptor (abi=%u)", mod ? mod->abi : 0);
        return NSBC_INVAL;
    }
    pthread_mutex_lock(&m->lock);
    if (find_idx(m, mod->name) >= 0) {
        pthread_mutex_unlock(&m->lock);
        llog(LOG_ERR, "mod", "duplicate module: %s", mod->name);
        return NSBC_EXISTS;
    }
    if (m->n == m->cap) {
        unsigned cap = m->cap ? m->cap * 2 : 32;
        /* 不用连续 realloc：多路 realloc 部分成功后 free 会连带释放原指针
         * 造成 double free。改为先分配新块，全部成功后再释放旧块替换。 */
        ment_t *nv = calloc(cap, sizeof(ment_t));
        unsigned char *nc = calloc(cap, 1);
        ment_t **no = calloc(cap, sizeof(ment_t *));
        if (!nv || !nc || !no) {
            free(nv);
            free(nc);
            free(no);
            pthread_mutex_unlock(&m->lock);
            return NSBC_NOMEM;
        }
        memcpy(nv, m->v, m->n * sizeof(ment_t));
        memcpy(nc, m->color, m->n);
        free(m->v);
        free(m->color);
        free(m->order);
        m->v = nv;
        m->color = nc;
        m->order = no;
        m->cap = cap;
    }
    m->v[m->n].d = mod;
    m->v[m->n].st = MOD_ST_REG;
    m->v[m->n].handle = NULL;
    ++m->n;
    pthread_mutex_unlock(&m->lock);
    return NSBC_OK;
}

int modmgr_register_builtin(nsbc_modmgr_t *m,
                            const nsbc_module_t *const *list)
{
    int ok = 0;
    for (size_t i = 0; list[i] != NULL; ++i) {
        const char *name = list[i]->name ? list[i]->name : "(anonymous)";
        int rc = modmgr_register(m, list[i]);
        if (rc != NSBC_OK) {
            llog(LOG_CRIT, "mod", "register builtin %s failed rc=%d — REQUIRED module missing",
                 name, rc);
            return rc;
        }
        ++ok;
        llog(LOG_DEBUG, "mod", "  + registered STATIC %s", name);
    }
    llog(LOG_INFO, "mod", "register_builtin: %d STATIC modules", ok);
    return NSBC_OK;
}

int modmgr_disable(nsbc_modmgr_t *m, const char *name)
{
    if (!m || !name) return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    int idx = find_idx(m, name);
    if (idx < 0) {
        pthread_mutex_unlock(&m->lock);
        llog(LOG_WARN, "mod", "disable skip: unknown module '%s'", name);
        return NSBC_NOENT; /* 模块未注册（编译时没编）——忽略，不算错 */
    }
    ment_t *e = &m->v[idx];
    if (e->st == MOD_ST_DISABLED) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_OK; /* 幂等 */
    }
    if (e->d->flags & MOD_F_REQUIRED) {
        pthread_mutex_unlock(&m->lock);
        llog(LOG_ERR, "mod", "cannot disable REQUIRED module '%s'", name);
        return NSBC_PERM_DENIED;
    }
    e->st = MOD_ST_DISABLED;
    pthread_mutex_unlock(&m->lock);
    llog(LOG_INFO, "mod", "module '%s' disabled by config", name);
    return NSBC_OK;
}

const char *modmgr_state_of(nsbc_modmgr_t *m, const char *name)
{
    if (!m || !name) return "invalid";
    const char *ret = "registered";
    pthread_mutex_lock(&m->lock);
    int idx = find_idx(m, name);
    if (idx < 0) {
        pthread_mutex_unlock(&m->lock);
        return "missing";
    }
    ment_t *e = &m->v[idx];
    if (e->st == MOD_ST_DISABLED)
        ret = (e->d->flags & MOD_F_REQUIRED) ? "required-disabled" : "disabled";
    else if (e->st == MOD_ST_INITED || e->st == MOD_ST_STARTED)
        ret = "enabled";
    pthread_mutex_unlock(&m->lock);
    return ret;
}

/* REQ-ARCH-010：动态模块加载。
 * configure 把非 REQUIRED/CALL_PATH 模块编为 build/mod/mod_<name>.so，
 * 这里 dlopen 后 dlsym("nsbcm_<name>") 拿 NSBC_MOD/NSBC_MOD0 宏导出的描述符。
 * - configure 已保证 CALL_PATH 模块进 STATIC 组，不会编 .so → 这里不再拒绝
 * - ABI 不匹配立即 dlclose + 返回错（版本升级时最常见的 fail-fast）
 * - 注册成功后 dlopen 句柄保存在 ment_t.handle，modmgr_destroy 时 dlclose */
int modmgr_load(nsbc_modmgr_t *m, const char *so_path)
{
    if (!m || !so_path || !*so_path) return NSBC_INVAL;
    pthread_mutex_lock(&m->op_lock);

    /* 从 basename 提取模块名：build/mod/mod_billing.so → billing */
    const char *base = strrchr(so_path, '/');
    base = base ? base + 1 : so_path;
    const char *p = base;
    if (strncmp(p, "mod_", 4) == 0) p += 4;  /* 去掉 configure 加的前缀 */
    char modname[NSBC_MOD_NAMELEN];
    size_t pn = strlen(p);
    size_t dot = pn;
    for (size_t i = 0; i < pn; ++i) {
        if (p[i] == '.') { dot = i; break; }
    }
    if (dot >= sizeof(modname)) dot = sizeof(modname) - 1;
    memcpy(modname, p, dot);
    modname[dot] = '\0';
    if (!modname[0]) {
        llog(LOG_ERR, "mod", "dlopen %s: unable to extract module name", so_path);
        pthread_mutex_unlock(&m->op_lock);
        return NSBC_INVAL;
    }

    char sym[128];
    snprintf(sym, sizeof(sym), "nsbcm_%.*s", (int)sizeof(sym) - 7, modname);

    void *h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        llog(LOG_ERR, "mod", "dlopen %s: %s", so_path, dlerror());
        pthread_mutex_unlock(&m->op_lock);
        return NSBC_ERR;
    }

    const nsbc_module_t *d = (const nsbc_module_t *)dlsym(h, sym);
    if (!d) {
        llog(LOG_ERR, "mod", "dlopen %s: no symbol '%s' (%s)",
             so_path, sym, dlerror());
        dlclose(h);
        pthread_mutex_unlock(&m->op_lock);
        return NSBC_NOENT;
    }

    if (d->abi != NSBC_MOD_ABI) {
        llog(LOG_ERR, "mod", "dlopen %s: ABI mismatch (got %u, want %u)",
             so_path, d->abi, NSBC_MOD_ABI);
        dlclose(h);
        pthread_mutex_unlock(&m->op_lock);
        return NSBC_PROTO;
    }

    /* CALL_PATH 模块 configure 已保证进 STATIC 组——理论上不会走到这里。
     * 作为双保险还是拒绝 dlopen（呼叫面模块卸载不安全）。 */
    if (d->flags & MOD_F_CALL_PATH) {
        llog(LOG_ERR, "mod", "dlopen refuse CALL_PATH module: %s", d->name);
        dlclose(h);
        pthread_mutex_unlock(&m->op_lock);
        return NSBC_PERM_DENIED;
    }

    int rc = modmgr_register(m, d);
    if (rc != NSBC_OK) {
        llog(LOG_ERR, "mod", "dlopen %s: register rc=%d (dup name %s?)",
             so_path, rc, d->name);
        dlclose(h);
        pthread_mutex_unlock(&m->op_lock);
        return rc;
    }
    /* 注册成功：在表锁内按名字定位刚注册的槽位并挂 handle，
     * 修复旧代码锁外直接写 m->v[m->n - 1].handle 的并发错位。 */
    pthread_mutex_lock(&m->lock);
    int idx = find_idx(m, d->name);
    if (idx >= 0)
        m->v[idx].handle = h;
    pthread_mutex_unlock(&m->lock);

    llog(LOG_INFO, "mod", "dlopen %s → %s (level %d, %s)",
         so_path, d->name, d->level,
         (d->flags & MOD_F_REQUIRED) ? "REQUIRED" : "optional");
    pthread_mutex_unlock(&m->op_lock);
    return NSBC_OK;
}

/* 批量加载：读 configure 生成的 mod.load 文件（每行一个 .so 路径，# 开头注释跳过）。
 * 任何一个加载失败 → 返回该错误码，但已加载的 .so 不卸载（调用方决定是否 fail-fast）。 */
int modmgr_load_all(nsbc_modmgr_t *m, const char *list_path)
{
    if (!m || !list_path) return NSBC_INVAL;

    FILE *f = fopen(list_path, "r");
    if (!f) {
        llog(LOG_WARN, "mod", "mod.load not found: %s (0 dynamic modules)", list_path);
        return NSBC_NOENT; /* 不是错误——可以没有动态模块 */
    }

    char line[512];
    int last_err = NSBC_OK;
    int loaded = 0, failed = 0;

    /* P0-3: 从 list_path 里提取 base dir（dirname 语义），与每行拼绝对路径。
     * 这样 configure 写 mod.load 时只存文件名 mod_xxx.so，install 后
     * /etc/nsbc/mod/mod.load 每行是 mod_xxx.so → dlopen /etc/nsbc/mod/mod_xxx.so */
    const char *base = NULL;
    const char *slash = strrchr(list_path, '/');
    if (slash) {
        size_t base_len = (size_t)(slash - list_path);
        char *buf = alloca(base_len + 1);
        memcpy(buf, list_path, base_len); buf[base_len] = '\0';
        base = buf;
    }

    while (fgets(line, sizeof(line), f)) {
        /* trim 前后空白 */
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0') continue;
        size_t n = strlen(p);
        while (n > 0 && (p[n-1] == '\n' || p[n-1] == '\r' || p[n-1] == ' ')) p[--n] = '\0';

        /* 拼完整 .so 路径：base/line */
        char full[1024];
        if (base && base[0])
            snprintf(full, sizeof(full), "%s/%s", base, p);
        else
            snprintf(full, sizeof(full), "%s", p);

        int rc = modmgr_load(m, full);
        if (rc != NSBC_OK) {
            ++failed;
            last_err = rc;
        } else {
            ++loaded;
        }
    }
    fclose(f);
    llog(LOG_INFO, "mod", "mod.load done: %d loaded, %d failed (rc=%d)",
         loaded, failed, last_err);
    return failed ? last_err : NSBC_OK;
}

/* DFS 拓扑排序；只初始化 level <= upto 且未初始化的模块 */
struct dfs_ctx {
    nsbc_modmgr_t *m;
    mod_level_t upto;
    struct nsbc_ctx *app;
    int fail;
    char why[64];
};

static int dfs_visit(struct dfs_ctx *x, int idx)
{
    nsbc_modmgr_t *m = x->m;
    if (m->color[idx] == 2)
        return NSBC_OK; /* 已处理（INITED / DISABLED 都算处理完） */
    if (m->color[idx] == 1) {
        snprintf(x->why, sizeof(x->why), "dep cycle at %s",
                 m->v[idx].d->name);
        return NSBC_PROTO;
    }
    const nsbc_module_t *d = m->v[idx].d;
    if (d->level > x->upto)
        return NSBC_OK; /* 更高层稍后初始化 */
    if (m->v[idx].st == MOD_ST_DISABLED) {
        m->color[idx] = 2;
        return NSBC_OK; /* 配置里禁用 → 不 init，依赖链视为"已处理" */
    }
    m->color[idx] = 1;
    for (unsigned i = 0; i < d->ndeps; ++i) {
        if (!d->deps[i]) continue; /* P0 允许空 dep 数组元素 */
        int dep = find_idx(m, d->deps[i]);
        if (dep < 0) {
            snprintf(x->why, sizeof(x->why), "%s needs missing dep %s",
                     d->name, d->deps[i]);
            return NSBC_NOENT;
        }
        if (m->v[dep].st == MOD_ST_DISABLED) {
            snprintf(x->why, sizeof(x->why), "%s needs disabled %s",
                     d->name, d->deps[i]);
            return NSBC_ERR; /* 依赖被 disable → 这个模块也 init 不了 */
        }
        int rc = dfs_visit(x, dep);
        if (rc != NSBC_OK)
            return rc;
    }
    m->color[idx] = 2;
    if (m->v[idx].st == MOD_ST_REG) {
        int rc = d->init ? d->init(x->app) : NSBC_OK;
        if (rc != NSBC_OK) {
            snprintf(x->why, sizeof(x->why), "%s init rc=%d", d->name, rc);
            if (d->flags & MOD_F_REQUIRED)
                return rc; /* fail-fast */
            llog(LOG_WARN, "mod", "optional module %s disabled: %d",
                 d->name, rc);
            m->v[idx].st = MOD_ST_DISABLED;
            return NSBC_OK;
        }
        m->v[idx].st = MOD_ST_INITED;
        llog(LOG_INFO, "mod", "inited %s (level %d)", d->name, d->level);
    }
    return NSBC_OK;
}

int modmgr_init_level(nsbc_modmgr_t *m, mod_level_t upto,
                      struct nsbc_ctx *app)
{
    memset(m->color, 0, m->n);
    struct dfs_ctx x = {m, upto, app, 0, {0}};
    for (unsigned i = 0; i < m->n; ++i) {
        if (m->v[i].d->level > upto)
            continue;
        int rc = dfs_visit(&x, (int)i);
        if (rc != NSBC_OK) {
            llog(LOG_ERR, "mod", "init level %d failed: %s", upto, x.why);
            return rc;
        }
    }
    return NSBC_OK;
}

int modmgr_start_all(nsbc_modmgr_t *m, struct nsbc_ctx *app)
{
    for (unsigned i = 0; i < m->n; ++i) {
        ment_t *e = &m->v[i];
        if (e->st != MOD_ST_INITED || !e->d->start)
            continue;
        int rc = e->d->start(app);
        if (rc != NSBC_OK) {
            llog(LOG_ERR, "mod", "start %s: %d", e->d->name, rc);
            if (e->d->flags & MOD_F_REQUIRED)
                return rc;
            e->st = MOD_ST_DISABLED;
        } else {
            e->st = MOD_ST_STARTED;
        }
    }
    return NSBC_OK;
}

void modmgr_stop_all(nsbc_modmgr_t *m, struct nsbc_ctx *app)
{
    /* 反序 stop：后启动的先停（先摘流量再拆线） */
    for (int i = (int)m->n - 1; i >= 0; --i) {
        ment_t *e = &m->v[i];
        if (e->st == MOD_ST_STARTED && e->d->stop) {
            fprintf(stderr, "[shutdown] stopping module[%d]=%s... ", i, e->d->name);
            fflush(stderr);
            e->d->stop(app);
            fprintf(stderr, "done\n");
            fflush(stderr);
        }
    }
    fprintf(stderr, "[shutdown] modmgr_stop_all complete\n");
    fflush(stderr);
}

void modmgr_fini_all(nsbc_modmgr_t *m, struct nsbc_ctx *app)
{
    for (int i = (int)m->n - 1; i >= 0; --i) {
        ment_t *e = &m->v[i];
        if (e->st == MOD_ST_DISABLED || e->st == MOD_ST_REG)
            continue;
        if (e->d->fini)
            e->d->fini(app);
        e->st = MOD_ST_REG;
    }
}

const nsbc_module_t *modmgr_find(nsbc_modmgr_t *m, const char *name)
{
    if (!m || !name) return NULL;
    pthread_mutex_lock(&m->lock);
    int i = find_idx(m, name);
    const nsbc_module_t *d = i < 0 ? NULL : m->v[i].d;
    pthread_mutex_unlock(&m->lock);
    return d;
}

unsigned modmgr_count(nsbc_modmgr_t *m)
{
    if (!m) return 0;
    pthread_mutex_lock(&m->lock);
    unsigned n = m->n;
    pthread_mutex_unlock(&m->lock);
    return n;
}

const nsbc_module_t *modmgr_get_nth(nsbc_modmgr_t *m, unsigned idx)
{
    if (!m) return NULL;
    pthread_mutex_lock(&m->lock);
    const nsbc_module_t *d = idx < m->n ? m->v[idx].d : NULL;
    pthread_mutex_unlock(&m->lock);
    return d;
}

mod_state_t modmgr_get_state_at(nsbc_modmgr_t *m, unsigned idx)
{
    if (!m) return MOD_ST_REG;
    pthread_mutex_lock(&m->lock);
    mod_state_t st = idx < m->n ? m->v[idx].st : MOD_ST_REG;
    pthread_mutex_unlock(&m->lock);
    return st;
}

/* Phase 1 MOD1: 动态模块安全卸载
 *
 * 流程（白皮书 §2.3 SAFE1 + §十四 10.4 Fail-Safe）：
 *   1. 如果模块已 STARTED → 先调 stop（停流量，让新请求不再进）
 *   2. 如果模块已 INITED → 调 fini（模块自己负责 unregister 所有 Registry ops，
 *      每个 unregister 内部会置 unloading=true + 自旋 wait refcnt→0）
 *   3. dlclose handle（动态模块）—— 此时所有 registry 条目已 unloading 且 refcnt==0，
 *      没有线程再调用模块代码 → dlclose 安全
 *   4. 标记 st=MOD_ST_REG（保留描述符指针，但 .so 已卸载；后续 modmgr_load 可以重新 load 同名）
 *
 * Fail-Safe 原则：宁可泄漏 handle、宁可让 ops 条目留 unloading=true，绝不 crash。
 * 如果 fini 返回非 OK，仍然继续 dlclose 和状态标记——fini 不该失败，
 * 但万一失败了我们也不能让 unload 卡死。 */
int modmgr_unload(nsbc_modmgr_t *m, const char *name, struct nsbc_ctx *app)
{
    if (!m || !name || !name[0]) return NSBC_INVAL;

    char name_buf[NSBC_MOD_NAMELEN];
    snprintf(name_buf, sizeof(name_buf), "%.*s",
             (int)sizeof(name_buf) - 1, name);

    pthread_mutex_lock(&m->op_lock);
    pthread_mutex_lock(&m->lock);
    int idx = find_idx(m, name_buf);
    if (idx < 0) {
        pthread_mutex_unlock(&m->lock);
        pthread_mutex_unlock(&m->op_lock);
        llog(LOG_WARN, "mod", "unload: '%s' not found", name_buf);
        return NSBC_NOENT;
    }
    const nsbc_module_t *d = m->v[idx].d;
    void *handle = m->v[idx].handle;
    mod_state_t st = m->v[idx].st;
    unsigned flags = d->flags;
    mod_category_t cat = d->category;
    pthread_mutex_unlock(&m->lock);

    /* CALL_PATH 模块禁止卸载 —— 呼叫面模块卸载不安全（可能在呼叫热路径）*/
    if (flags & MOD_F_CALL_PATH) {
        pthread_mutex_unlock(&m->op_lock);
        llog(LOG_ERR, "mod", "unload refuse CALL_PATH module: %s", name_buf);
        return NSBC_PERM_DENIED;
    }

    /* REQUIRED 模块禁止卸载 —— 核心模块，卸载后进程可能功能不完整 */
    if (flags & MOD_F_REQUIRED) {
        pthread_mutex_unlock(&m->op_lock);
        llog(LOG_ERR, "mod", "unload refuse REQUIRED module: %s", name_buf);
        return NSBC_PERM_DENIED;
    }

    /* 静态内建模块（无 dlopen handle）代码在主程序中，拒绝按动态模块卸载，
     * 避免对其跑完 stop/fini 后又无法重新挂载而留下半残状态。 */
    if (!handle) {
        pthread_mutex_unlock(&m->op_lock);
        llog(LOG_ERR, "mod", "unload refuse static builtin module: %s", name_buf);
        return NSBC_PERM_DENIED;
    }

    llog(LOG_INFO, "mod", "unload '%s' handle=%p st=%d category=%s",
         name_buf, handle, st, mod_category_name(cat));

    /* 1. stop（如果已 STARTED）—— 不持 m->lock 跨回调，防回调查模块表自死锁 */
    if (st == MOD_ST_STARTED && d->stop) {
        llog(LOG_INFO, "mod", "unload '%s' → stop", name_buf);
        d->stop(app);
        st = MOD_ST_INITED;
    }

    /* 2. fini（如果已 INITED）—— 模块自己 unregister 所有 Registry ops */
    if (st == MOD_ST_INITED && d->fini) {
        llog(LOG_INFO, "mod", "unload '%s' → fini", name_buf);
        d->fini(app);
    }

    /* 3. 先从 m->v 压实摘除该槽位（此后任何持 m->lock 的查询都不会再碰到 d），
     * 解锁后再 dlclose —— 旧实现保留 e->d 指向已 unmap 的 .so，后续 find_idx
     * strcmp(m->v[i].d->name) 立即 UAF，且同名重新注册因重复名必失败。 */
    pthread_mutex_lock(&m->lock);
    idx = -1;
    for (unsigned i = 0; i < m->n; ++i) {
        if (m->v[i].d == d) {
            idx = (int)i;
            break;
        }
    }
    if (idx >= 0) {
        for (unsigned i = (unsigned)idx; i + 1 < m->n; ++i) {
            m->v[i] = m->v[i + 1];
            m->color[i] = m->color[i + 1];
        }
        --m->n;
        memset(&m->v[m->n], 0, sizeof(ment_t));
        m->color[m->n] = 0;
    }
    pthread_mutex_unlock(&m->lock);

    /* 4. dlclose（动态模块）；编解码提供模块按 Fail-Safe 驻留句柄不 dlclose：
     * 外部仍有大量直接 codec_registry_find 裸 ops 跨帧/跨会话缓存调用（不经 find_inc），
     * 即便模块 fini 注销了槽位、unload_wait 归零也无法感知这些裸指针持有者。
     * 保留 dlopen 引用使 .so 代码段持续映射（重载同路径 dlopen 复用同一句柄、无重复
     * 数据段分裂），宁可驻留代码页也绝不跳入已卸载代码。 */
    if (handle) {
        if (cat == MOD_CAT_CODEC) {
            llog(LOG_WARN, "mod",
                 "codec module '%s': keep dlopen handle %p resident (skip dlclose)",
                 name_buf, handle);
        } else {
            llog(LOG_INFO, "mod", "unload '%s' → dlclose(%p)", name_buf, handle);
            dlclose(handle);
        }
    }

    llog(LOG_INFO, "mod", "unload '%s' done (safe)", name_buf);
    pthread_mutex_unlock(&m->op_lock);
    return NSBC_OK;
}

/* CLI load/reload 查找 .so 的候选路径（与 main.c modmgr_load_all 候选一致）：
 *   1. exe_dir/mod/mod_<name>.so    — dlopen 同级目录的 mod/（最常见）
 *   2. ./mod/mod_<name>.so          — cwd = repo root 开发环境
 *   3. build/mod/mod_<name>.so      — configure 产出
 *   4. /etc/nsbc/mod/mod_<name>.so  — install 后 */
static int find_so_for_name(const char *name, char *out, size_t out_sz)
{
    /* 先拿 exe_dir — /proc/self/exe readlink → dirname */
    char exe[1024];
    int exe_len = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    exe[exe_len >= 0 ? exe_len : 0] = '\0';

    const char *candidates[8];
    int ncand = 0;
    char exe_dir[1024] = {0};

    if (exe_len > 0) {
        const char *slash = strrchr(exe, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - exe);
            /* exe 可达 1023B，钳制写入长度防 exe_dir 栈溢出 */
            if (dlen >= sizeof(exe_dir))
                dlen = sizeof(exe_dir) - 1;
            memcpy(exe_dir, exe, dlen);
            exe_dir[dlen] = '\0';
            /* 1. exe_dir/mod/mod_<name>.so */
            candidates[ncand++] = exe_dir;
        }
    }
    /* 2. cwd/mod */
    candidates[ncand++] = "./mod";
    /* 3. build/mod */
    candidates[ncand++] = "build/mod";
    /* 4. /etc/nsbc/mod */
    candidates[ncand++] = "/etc/nsbc/mod";

    for (int i = 0; i < ncand; ++i) {
        snprintf(out, out_sz, "%s/mod_%s.so", candidates[i], name);
        if (access(out, F_OK) == 0)
            return NSBC_OK;
    }
    return NSBC_NOENT;
}

/* 按模块名 load — 自动查 .so 路径、dlopen、register、init、start
 * 已存在同名模块先 unload（安全卸载） */
int modmgr_load_by_name(nsbc_modmgr_t *m, const char *name, struct nsbc_ctx *app)
{
    if (!m || !name || !name[0]) return NSBC_INVAL;

    char name_buf[NSBC_MOD_NAMELEN];
    snprintf(name_buf, sizeof(name_buf), "%.*s",
             (int)sizeof(name_buf) - 1, name);

    pthread_mutex_lock(&m->op_lock);

    /* 1. 如果同名模块已存在（上次没卸载干净或正在运行），先 unload */
    if (modmgr_find(m, name_buf)) {
        llog(LOG_INFO, "mod", "load '%s': already loaded → unload first", name_buf);
        int urc = modmgr_unload(m, name_buf, app);
        if (urc != NSBC_OK) {
            llog(LOG_ERR, "mod", "load '%s': unload failed rc=%d", name_buf, urc);
            pthread_mutex_unlock(&m->op_lock);
            return urc;
        }
    }

    /* 2. 找 .so 路径 */
    char so_path[1024];
    int frc = find_so_for_name(name_buf, so_path, sizeof(so_path));
    if (frc != NSBC_OK) {
        llog(LOG_ERR, "mod", "load '%s': .so not found (tried exe_dir/mod, ./mod, build/mod, /etc/nsbc/mod)", name_buf);
        pthread_mutex_unlock(&m->op_lock);
        return NSBC_NOENT;
    }

    /* 3. dlopen + register */
    int lrc = modmgr_load(m, so_path);
    if (lrc != NSBC_OK) {
        llog(LOG_ERR, "mod", "load '%s': modmgr_load rc=%d", name_buf, lrc);
        pthread_mutex_unlock(&m->op_lock);
        return lrc;
    }

    /* 4. init — 按模块自己的 level 拓扑初始化 */
    const nsbc_module_t *d = modmgr_find(m, name_buf);
    if (!d) {
        llog(LOG_ERR, "mod", "load '%s': register OK but find returned NULL (bug)", name_buf);
        pthread_mutex_unlock(&m->op_lock);
        return NSBC_ERR;
    }
    if (d->init) {
        llog(LOG_INFO, "mod", "load '%s': init (level %d)", name_buf, d->level);
        int irc = d->init(app);
        if (irc != NSBC_OK) {
            llog(LOG_ERR, "mod", "load '%s': init rc=%d → rollback", name_buf, irc);
            /* init 可能已部分注册 hook/命令后失败：先置 INITED 使 modmgr_unload 调用一次 fini 清理，
             * 避免跳过 fini 直接 dlclose 留下指向已卸载代码的悬垂回调 */
            pthread_mutex_lock(&m->lock);
            int ridx = find_idx(m, name_buf);
            if (ridx >= 0) m->v[ridx].st = MOD_ST_INITED;
            pthread_mutex_unlock(&m->lock);
            modmgr_unload(m, name_buf, app);
            pthread_mutex_unlock(&m->op_lock);
            return irc;
        }
        /* 更新状态为 INITED（modmgr_load 默认是 REG）*/
        pthread_mutex_lock(&m->lock);
        int idx = find_idx(m, name_buf);
        if (idx >= 0) m->v[idx].st = MOD_ST_INITED;
        pthread_mutex_unlock(&m->lock);
    }

    /* 5. start */
    if (d->start) {
        llog(LOG_INFO, "mod", "load '%s': start", name_buf);
        int src = d->start(app);
        if (src != NSBC_OK) {
            llog(LOG_WARN, "mod", "load '%s': start rc=%d (module marked INITED, not STARTED)", name_buf, src);
        } else {
            pthread_mutex_lock(&m->lock);
            int idx = find_idx(m, name_buf);
            if (idx >= 0) m->v[idx].st = MOD_ST_STARTED;
            pthread_mutex_unlock(&m->lock);
        }
    }

    llog(LOG_INFO, "mod", "load '%s': OK (dlopen %s)", name_buf, so_path);
    pthread_mutex_unlock(&m->op_lock);
    return NSBC_OK;
}

/* CLI reload — 强制 unload + load + init + start */
int modmgr_reload(nsbc_modmgr_t *m, const char *name, struct nsbc_ctx *app)
{
    if (!m || !name || !name[0]) return NSBC_INVAL;
    llog(LOG_INFO, "mod", "===== reload '%s' =====", name);
    return modmgr_load_by_name(m, name, app); /* load_by_name 内部会先 unload */
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
