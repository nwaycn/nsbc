/* 中继/中继组选路——粗骨架（REQ-PBX-ROUTE-002/003，P0）
 *
 * 接线：配置加载（P1 起从 dbal/配置）填充；signaling 出局分支在
 * dp_execute target 非分机/业务号时查 rt_select，取 trunk.host/proto
 * 交 b2b_originate（同时去除 originate 硬编码 UDP）。
 * 选路算法：priority 升序组内 weight 散列（主备语义靠 priority 分层，
 * 不引入额外依赖）；熔断状态走 __atomic 快读。
 */
#include "route_table.h"
#include "sip_profile.h"   /* sip_ip_in_cidr_list —— P2-14 层 2 CIDR 匹配 */

#include <arpa/inet.h>     /* inet_pton —— P2-14 层 3/4 host IP 比较 */
#include <pthread.h>
#include <strings.h>       /* strcasecmp */

#define RT_TRUNK_MAX 4096
#define RT_GROUP_CAP 1024

struct route_table {
    trunk_t        trunks[RT_TRUNK_MAX];
    int            n_trunks;
    trunk_group_t  groups[RT_GROUP_CAP];
    int            n_groups;
    int            fails[RT_TRUNK_MAX];      /* 全部经 __atomic_* 访问 */
    int            open[RT_TRUNK_MAX];       /* 全部经 __atomic_* 访问 */
    uint64_t       in_use[RT_TRUNK_MAX];     /* 全部经 __atomic_* 访问 */
    unsigned long  seq_num;                  /* 创建序号（reload 状态继承用） */
};

/* 存活路由表注册表（仅配置路径 rt_create/rt_destroy/rt_trunk_add 使用）：
 * 新表 rt_trunk_add 建槽时按 trunk 名从上一代旧表继承 in_use/fails/open，
 * 避免 reload 后 in_use 清零导致并发超卖、旧呼叫 release 减不到/减成负数。 */
typedef struct rt_live_node {
    route_table_t *t;
    unsigned long seq;
    struct rt_live_node *next;
} rt_live_node_t;

static pthread_mutex_t g_rt_live_lock = PTHREAD_MUTEX_INITIALIZER;
static rt_live_node_t *g_rt_live_head = NULL;
static unsigned long g_rt_live_seq = 0;

static int trunk_idx(const route_table_t *t, const char *name)
{
    int i;
    if (t == NULL || name == NULL)
        return -1;
    for (i = 0; i < t->n_trunks; ++i) {
        if (strcmp(t->trunks[i].name, name) == 0)
            return i;
    }
    return -1;
}

static int group_idx(const route_table_t *t, const char *name)
{
    int i;
    if (t == NULL || name == NULL)
        return -1;
    for (i = 0; i < t->n_groups; ++i) {
        if (strcmp(t->groups[i].name, name) == 0)
            return i;
    }
    return -1;
}

int rt_create(route_table_t **out)
{
    route_table_t *t;
    int i;
    if (out == NULL)
        return NSBC_INVAL;
    t = (route_table_t *)calloc(1, sizeof(*t));
    if (t == NULL)
        return NSBC_NOMEM;
    for (i = 0; i < RT_TRUNK_MAX; ++i)
        __atomic_store_n(&t->open[i], 1, __ATOMIC_RELAXED);
    *out = t;

    rt_live_node_t *rn = (rt_live_node_t *)malloc(sizeof(*rn));
    if (rn) {
        pthread_mutex_lock(&g_rt_live_lock);
        rn->t = t;
        rn->seq = ++g_rt_live_seq;
        t->seq_num = rn->seq;
        rn->next = g_rt_live_head;
        g_rt_live_head = rn;
        pthread_mutex_unlock(&g_rt_live_lock);
    }
    return NSBC_OK;
}

void rt_destroy(route_table_t *t)
{
    if (!t)
        return;
    /* 先从注册表摘除再 free(t)，保证 rt_inherit_prev_slot 锁内遍历不会拿到已释放的表 */
    pthread_mutex_lock(&g_rt_live_lock);
    rt_live_node_t **pp = &g_rt_live_head;
    while (*pp) {
        if ((*pp)->t == t) {
            rt_live_node_t *dead = *pp;
            *pp = dead->next;
            free(dead);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_rt_live_lock);
    free(t);
}

/* 从比 t 更早创建且最近的一张存活表中继承同名 trunk 的计数/熔断状态。
 * 找到返回 1，未找到返回 0（新 trunk 使用默认初值）。 */
static int rt_inherit_prev_slot(const route_table_t *t, const char *name,
                                uint64_t *in_use_out, int *fails_out, int *open_out)
{
    const route_table_t *best_t = NULL;
    unsigned long best_seq = 0;
    int found = 0;

    if (t->seq_num == 0)
        return 0;
    pthread_mutex_lock(&g_rt_live_lock);
    for (rt_live_node_t *n = g_rt_live_head; n; n = n->next) {
        if (n->t == t || n->seq >= t->seq_num)
            continue;
        int j = trunk_idx(n->t, name);
        if (j < 0)
            continue;
        if (best_t == NULL || n->seq > best_seq) {
            best_t = n->t;
            best_seq = n->seq;
        }
    }
    if (best_t) {
        int j = trunk_idx(best_t, name);
        *in_use_out = __atomic_load_n(&best_t->in_use[j], __ATOMIC_ACQUIRE);
        *fails_out  = __atomic_load_n(&best_t->fails[j], __ATOMIC_ACQUIRE);
        *open_out   = __atomic_load_n(&best_t->open[j], __ATOMIC_ACQUIRE);
        found = 1;
    }
    pthread_mutex_unlock(&g_rt_live_lock);
    return found;
}

int rt_trunk_add(route_table_t *t, const trunk_t *tr)
{
    int i;
    if (t == NULL || tr == NULL || tr->name[0] == '\0')
        return NSBC_INVAL;
    if (strnlen(tr->name, RT_NAME_MAX) >= RT_NAME_MAX ||
        strnlen(tr->host, sizeof(tr->host)) >= sizeof(tr->host))
        return NSBC_INVAL; /* 名字/地址未终止拒绝，防后续 strcmp/DNS 越界 */
    i = trunk_idx(t, tr->name);
    if (i >= 0) {
        /* 同表覆盖更新：保留现有 in_use/fails/open，避免刷新抖动清零并发计数 */
        t->trunks[i] = *tr;
        t->trunks[i].name[RT_NAME_MAX - 1] = '\0';
        t->trunks[i].host[sizeof(t->trunks[i].host) - 1] = '\0';
        goto resolve_dns;
    }
    if (t->n_trunks >= RT_TRUNK_MAX)
        return NSBC_NOSPC;
    i = t->n_trunks;
    t->trunks[i] = *tr;
    t->trunks[i].name[RT_NAME_MAX - 1] = '\0';
    t->trunks[i].host[sizeof(t->trunks[i].host) - 1] = '\0';

    uint64_t inh_use = 0;
    int inh_fails = 0, inh_open = 1;
    if (rt_inherit_prev_slot(t, tr->name, &inh_use, &inh_fails, &inh_open)) {
        __atomic_store_n(&t->in_use[i], inh_use, __ATOMIC_RELEASE);
        __atomic_store_n(&t->fails[i], inh_fails, __ATOMIC_RELEASE);
        __atomic_store_n(&t->open[i], inh_open, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&t->in_use[i], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&t->fails[i], 0, __ATOMIC_RELEASE);
        __atomic_store_n(&t->open[i], 1, __ATOMIC_RELEASE);
    }
    t->n_trunks = i + 1;

resolve_dns:
    /* Advisor 2026-10-01l：配置加载时预解析 DNS → 缓存 cached_sa。
     * resolve_cb OUT 路径直接 memcpy 用，跳过 SIP 信令线程阻塞 getaddrinfo。
     * 解析失败（动态 DNS）→ cached_sa.len==0，resolve_cb 会 fallback 阻塞解析。 */
    nsbc_sa_from(&t->trunks[i].cached_sa, tr->host, tr->port, AF_UNSPEC);
    return NSBC_OK;
}

int rt_trunk_remove(route_table_t *t, const char *name)
{
    if (!t || !name)
        return NSBC_INVAL;
    int i = trunk_idx(t, name);
    if (i < 0)
        return NSBC_NOENT;
    int last = t->n_trunks - 1;
    if (i != last) {
        t->trunks[i] = t->trunks[last];
        __atomic_store_n(&t->in_use[i],
                         __atomic_load_n(&t->in_use[last], __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        __atomic_store_n(&t->fails[i],
                         __atomic_load_n(&t->fails[last], __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
        __atomic_store_n(&t->open[i],
                         __atomic_load_n(&t->open[last], __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    }
    /* 清理尾部 vacated 槽位，并同步搬迁 in_use（原实现漏搬导致计数串到别的 trunk） */
    memset(&t->trunks[last], 0, sizeof(t->trunks[last]));
    __atomic_store_n(&t->in_use[last], 0, __ATOMIC_RELEASE);
    __atomic_store_n(&t->fails[last], 0, __ATOMIC_RELEASE);
    __atomic_store_n(&t->open[last], 1, __ATOMIC_RELEASE);
    t->n_trunks = last;
    return NSBC_OK;
}

const trunk_t *rt_trunk_get(route_table_t *t, const char *name)
{
    int i;
    if (t == NULL || name == NULL)
        return NULL;
    i = trunk_idx(t, name);
    return i < 0 ? NULL : &t->trunks[i];
}

/* ---------- 呼入 trunk 四层匹配 P2-14 层 2/3/4 ----------
 *
 * route_table 是 RCU 不可变（每次 reload 原子换指针），遍历只读无需锁。
 * src_ip 为空 → 无法按 IP 匹配 → 直接返回 NULL。 */
const trunk_t *rt_match_inbound_trunk(route_table_t *t, const char *src_ip)
{
    if (t == NULL || src_ip == NULL || !*src_ip) return NULL;

    const trunk_t *best = NULL;
    int best_prio = 0x7fffffff;

    /* IPv4 src_addr 转一次，复用于层 3/4 host IP 比较 */
    struct in_addr src_addr;
    int have_src_v4 = (inet_pton(AF_INET, src_ip, &src_addr) == 1);

    for (int i = 0; i < t->n_trunks; ++i) {
        const trunk_t *tr = &t->trunks[i];
        if (!tr->enabled) continue;

        /* 层 2：TRUNK_AUTH_OUT + peer_ip CIDR 匹配 */
        if (tr->kind == TRUNK_AUTH_OUT && tr->peer_ip[0]) {
            if (sip_ip_in_cidr_list(tr->peer_ip, src_ip) == 1) {
                if (!best || tr->priority < best_prio) {
                    best = tr;
                    best_prio = tr->priority;
                }
            }
            continue;  /* TRUNK_AUTH_OUT 只走层 2，不走层 3/4 */
        }

        /* 层 3：TRUNK_STATIC_PEER + host IP 匹配（端口忽略，专家 1.4：ITSP 源端口随机）
         * 层 4：回退——任意 trunk（非 REGISTER）host IP 匹配，多 trunk 取 priority 最小 */
        if ((tr->kind == TRUNK_STATIC_PEER || tr->kind == TRUNK_REGISTER)
            && tr->host[0] && have_src_v4) {
            struct in_addr host_addr;
            if (inet_pton(AF_INET, tr->host, &host_addr) == 1
                && host_addr.s_addr == src_addr.s_addr) {
                if (!best || tr->priority < best_prio) {
                    best = tr;
                    best_prio = tr->priority;
                }
            }
        }
    }

    return best;
}

int rt_group_add(route_table_t *t, const trunk_group_t *g)
{
    int i;
    if (t == NULL || g == NULL || g->name[0] == '\0' ||
        g->nmembers <= 0 || g->nmembers > RT_GROUP_MAX ||
        strnlen(g->name, RT_NAME_MAX) >= RT_NAME_MAX)
        return NSBC_INVAL;
    i = group_idx(t, g->name);
    if (i >= 0) {
        t->groups[i] = *g;
        t->groups[i].name[RT_NAME_MAX - 1] = '\0';
        return NSBC_OK;
    }
    if (t->n_groups >= RT_GROUP_CAP)
        return NSBC_NOSPC;
    t->groups[t->n_groups] = *g;
    t->groups[t->n_groups].name[RT_NAME_MAX - 1] = '\0';
    ++t->n_groups;
    return NSBC_OK;
}

const trunk_group_t *rt_group_get(route_table_t *t, const char *name)
{
    int i;
    if (t == NULL || name == NULL)
        return NULL;
    i = group_idx(t, name);
    return i < 0 ? NULL : &t->groups[i];
}

const trunk_t *rt_select(route_table_t *t, const char *group,
                         const char *caller, int fail_reason)
{
    const trunk_group_t *g;
    const trunk_t *best;
    int best_prio;
    int i;
    if (t == NULL || group == NULL)
        return NULL;
    g = rt_group_get(t, group);
    if (g == NULL)
        return NULL;
    (void)caller;
    (void)fail_reason; /* TODO：按应答码掩码跳过可重试性不同的成员 */
    best = NULL;
    best_prio = 1 << 30;
    for (i = 0; i < g->nmembers; ++i) {
        int ti = trunk_idx(t, g->members[i]);
        if (ti < 0 || !t->trunks[ti].enabled ||
            !__atomic_load_n(&t->open[ti], __ATOMIC_ACQUIRE))
            continue;
        uint64_t used = __atomic_load_n(&t->in_use[ti], __ATOMIC_RELAXED);
        if (t->trunks[ti].max_channels > 0 &&
            used >= (uint64_t)t->trunks[ti].max_channels)
            continue;
        /* 粗骨架：priority 最小者；同优先级按 weight（接线补散列） */
        if (best == NULL || t->trunks[ti].priority < best_prio) {
            best = &t->trunks[ti];
            best_prio = t->trunks[ti].priority;
        }
    }
    return best;
}

void rt_acquire(route_table_t *t, const char *name)
{
    int i;
    if (t == NULL || name == NULL)
        return;
    i = trunk_idx(t, name);
    if (i >= 0) {
        int maxch = t->trunks[i].max_channels;
        uint64_t cur = __atomic_load_n(&t->in_use[i], __ATOMIC_RELAXED);
        /* CAS 自增并封顶 max_channels，避免超卖计数无限抬升 */
        while (maxch <= 0 || cur < (uint64_t)maxch) {
            if (__atomic_compare_exchange_n(&t->in_use[i], &cur, cur + 1, 1,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                break;
        }
    }
}

void rt_release(route_table_t *t, const char *name)
{
    int i;
    if (t == NULL || name == NULL)
        return;
    i = trunk_idx(t, name);
    if (i >= 0) {
        /* CAS 在 cur>0 条件内递减：消除非原子判正与递减之间两线程并发把计数减成 UINT64_MAX 的竞态 */
        uint64_t cur = __atomic_load_n(&t->in_use[i], __ATOMIC_RELAXED);
        while (cur > 0) {
            if (__atomic_compare_exchange_n(&t->in_use[i], &cur, cur - 1, 1,
                                            __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
                break;
        }
    }
}

void rt_mark_fail(route_table_t *t, const char *name)
{
    int i;
    if (t == NULL || name == NULL)
        return;
    i = trunk_idx(t, name);
    if (i < 0)
        return;
    if (__atomic_add_fetch(&t->fails[i], 1, __ATOMIC_RELAXED) >= 3) { /* 粗骨架阈值 3 */
        __atomic_store_n(&t->open[i], 0, __ATOMIC_RELEASE);
    }
}

void rt_mark_ok(route_table_t *t, const char *name)
{
    int i;
    if (t == NULL || name == NULL)
        return;
    i = trunk_idx(t, name);
    if (i >= 0) {
        __atomic_store_n(&t->fails[i], 0, __ATOMIC_RELAXED);
        __atomic_store_n(&t->open[i], 1, __ATOMIC_RELEASE);
    }
}

int rt_is_open(route_table_t *t, const char *name)
{
    int i;
    if (t == NULL || name == NULL)
        return 0;
    i = trunk_idx(t, name);
    return i < 0 ? 0 : __atomic_load_n(&t->open[i], __ATOMIC_ACQUIRE);
}

/* ---- OAM 遍历接口 ---- */

int rt_trunk_count(const route_table_t *t)
{
    return t ? t->n_trunks : 0;
}

const trunk_t *rt_trunk_at(const route_table_t *t, int idx)
{
    if (!t || idx < 0 || idx >= t->n_trunks)
        return NULL;
    return &t->trunks[idx];
}

int rt_group_count(const route_table_t *t)
{
    return t ? t->n_groups : 0;
}

const trunk_group_t *rt_group_at(const route_table_t *t, int idx)
{
    if (!t || idx < 0 || idx >= t->n_groups)
        return NULL;
    return &t->groups[idx];
}

uint64_t rt_trunk_in_use(const route_table_t *t, int idx)
{
    if (!t || idx < 0 || idx >= t->n_trunks)
        return 0;
    return __atomic_load_n(&t->in_use[idx], __ATOMIC_RELAXED);
}

int rt_trunk_is_open(const route_table_t *t, int idx)
{
    if (!t || idx < 0 || idx >= t->n_trunks)
        return 0;
    return __atomic_load_n(&t->open[idx], __ATOMIC_ACQUIRE);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
