/* 心跳/主备仲裁（REQ-HA-001/002，P0）；状态复制与 Hitless 为 P1。
 *
 * 仲裁规则（v2，修复双 STANDBY 死锁）：
 *  - 无对端配置 → ACTIVE（单机模式）；
 *  - 对端不可见（从未收到：以本线程启动时刻为基准等满 failover_ms；
 *    或心跳中断超 failover_ms）→ ACTIVE（failover 接管）；
 *  - 对端活着 → priority 大者 ACTIVE；相等用 node_id（hostname）字典序
 *    tie-break（>=0 者胜），保证双机同时启动/重启后恰好一台 ACTIVE；
 *  - 健康门（ha_health）：本机 UNHEALTHY 连续 3 个仲裁周期 → 让位
 *    STANDBY（防病机抢主/带病接管）。单机模式绝不让位（无接管者）。
 *
 * 心跳协议 V1：NSBC-HB/1 seq role prio node\n
 * （sscanf 兼容旧 3 字段格式，旧包按 prio=100/node="" 处理）。
 * VIP 漂移由外部 keepalived/LB 执行（本进程只出角色状态 + 信令门控）。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "app_ctx.h"
#include "cfg.h"
#include "cmd_registry.h"   /* P2 命令注册 */
#include "ha.h"
#include "ha_bfd.h"
#include "ha_health.h"
#include "ha_repl_transport.h"
#include "log.h"
#include "module.h"
#include "net_sock.h"
#include "obs.h"             /* obs_control_get_cmd_reg() */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <arpa/inet.h>
#include <openssl/crypto.h> /* CRYPTO_memcmp 常量时间 MAC 比较 */
#include <openssl/hmac.h>   /* ★ P0-8 FIX: HMAC-SHA256 心跳鉴权 */

typedef struct {
    nsbc_ctx_t *ctx;
    pthread_t thr;
    int stop;
    int fd;
    nsbc_sa_t peer;
    int have_peer;
    uint32_t hb_ms;
    uint32_t failover_ms;
    ha_role_t role;      /* ha_role() 跨线程调用：原子读写 */
    int my_prio;
    char node_id[64];    /* hostname；priority 相同时的 tie-break */
    char secret[64];     /* ha.peer_secret：非空时心跳额外携带 keyed MAC，防伪造 */
    int peer_prio;
    char peer_node[64];
    nsbc_sa_t local_sa;  /* 本机去往对端的出口 IP（同 node_id 平局决胜用） */
    int have_local_sa;
    uint64_t last_tie_warn_ms;
    uint64_t start_ms;   /* 线程启动时刻（last_recv==0 时的等待基准） */
    int unhealthy_run;   /* 健康门防抖计数 */
    ha_hc_t *hc;         /* NULL = 健康门降级关闭（心跳仲裁照常） */
    /* 本地健康采样状态（1s 周期） */
    uint64_t last_sample_ms;
    long last_ticks;     /* /proc/self/stat utime+stime */
    uint64_t last_iter_ms;
    int loop_lag_ms;     /* 心跳线程调度滞后：系统压力粗粒度代理 */

    /* === P3 repl lag 报警状态机 ===
     * ACTIVE 才推（STANDBY lag 自然为 0）。obs_event 不 spam：
     * 只有 lag 跨阈值时才推一次（high→normal、normal→high），
     * 持续 high 期间每秒采样只累加不推送。 */
    uint64_t lag_warn;       /* 从 cfg 读 ha.replica.lag_warn */
    int lag_high_seen;       /* 0=当前 normal，1=当前 high */
} ha_t;

/* 前向声明（文件底部定义，Hitless Upgrade 部分先调用） */
static uint64_t mono_ms(void);

/* Hitless Upgrade 原子变量 — ha_status() 先于 Hitless 段定义，前向声明 */
static int g_hitless_in_progress;
static int g_hitless_yield_requested;

static ha_t *g_ha;
static ha_repl_trans_t *g_repl_trans;
static ha_bfd_t *g_bfd;

ha_role_t ha_role(void)
{
    ha_t *h = g_ha;
    if (!h)
        return HA_ROLE_ACTIVE; /* 未启用 HA：单机恒 ACTIVE */
    return (ha_role_t)__atomic_load_n(&h->role, __ATOMIC_ACQUIRE);
}

/* === HA P1 状态复制 wrapper ===
 * 业务线程（registrar/b2bua）调用 —— 传输层 ops.send 内部已 SPSC 入队，
 * 零阻塞。role 守卫 + transport 未就绪 → 静默跳过（不影响业务主路径）。 */
int64_t ha_repl_publish(repl_type_t type, uint16_t ver,
                        const void *payload, uint16_t len)
{
    /* role 守卫：只有 ACTIVE 才 publish（STANDBY 不生成话务/注册，防双写） */
    if (ha_role() != HA_ROLE_ACTIVE)
        return 0;
    if (!g_repl_trans)
        return 0; /* transport 未就绪（disabled / degraded / 单机） */
    ha_repl_t *r = ha_repl_trans_repl(g_repl_trans);
    if (!r)
        return 0;
    int64_t rc = repl_publish(r, type, ver, payload, len);
    if (rc == NSBC_NOSPC) {
        /* 环形缓冲满（备端 ACK 长期落后） —— 业务侧应该转全量/告警，
         * 这里只 WARN 日志，业务线程继续跑（P0-1 不阻塞热路径） */
        llog(LOG_WARN, "ha-repl",
             "repl_publish NOSPC type=%d ver=%d → business should trigger FULL",
             (int)type, (int)ver);
    }
    return rc;
}

/* === HA P1 备端 apply / role_switch 订阅链 ===
 * 线程安全模型（固定槽位 + 引用计数 + 条件变量）：
 *  - active=1 才参与新分发快照；unsubscribe 在锁内先把匹配槽 active=0（立即阻断新快照）；
 *  - 分发线程在锁内对每个 active 槽 refcnt++ 并把 (cb, ud, 槽下标) 快照到栈上，
 *    随后在锁外依次调用回调，再回锁按原槽下标 refcnt-- 并 cond_broadcast；
 *  - 槽位仅在 !active && refcnt==0 时才允许新订阅复用，保证在飞计数绝不串槽；
 *  - unsubscribe 用掩码记录本次匹配的槽下标，cond_wait 等待这些槽 refcnt 全归零后返回。
 * 注意：回调在锁外执行，且回调内部不会调用 HA subscribe/unsubscribe（不会自等待死锁）。 */

#define HA_REPL_APPLY_MAX 16
#define HA_ROLE_MAX       16

typedef struct {
    int  (*apply)(void *ud, const repl_rec_t *rec);
    void *ud;
    int   refcnt;
    int   active;
} ha_repl_sub_t;

typedef struct {
    ha_role_switch_fn cb;
    void *ud;
    int   refcnt;
    int   active;
} ha_role_sub_t;

static ha_repl_sub_t g_repl_subs[HA_REPL_APPLY_MAX];
static ha_role_sub_t g_role_subs[HA_ROLE_MAX];
static pthread_mutex_t g_sub_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_sub_cond = PTHREAD_COND_INITIALIZER;

int ha_repl_subscribe_apply(int (*apply)(void *ud, const repl_rec_t *rec),
                            void *ud)
{
    if (!apply) return NSBC_INVAL;
    int idx = -1;
    pthread_mutex_lock(&g_sub_lock);
    for (int i = 0; i < HA_REPL_APPLY_MAX; i++) {
        if (g_repl_subs[i].active && g_repl_subs[i].apply == apply &&
            g_repl_subs[i].ud == ud) {
            pthread_mutex_unlock(&g_sub_lock);
            return NSBC_OK;   /* 幂等：相同 apply+ud 不重复注册 */
        }
    }
    for (int i = 0; i < HA_REPL_APPLY_MAX; i++) {
        if (!g_repl_subs[i].active && g_repl_subs[i].refcnt == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&g_sub_lock);
        llog(LOG_WARN, "ha-repl",
             "apply subscriber FULL (max=%d) apply=%p", HA_REPL_APPLY_MAX, (void *)apply);
        return NSBC_NOSPC;
    }
    g_repl_subs[idx].apply  = apply;
    g_repl_subs[idx].ud     = ud;
    g_repl_subs[idx].active = 1;
    pthread_mutex_unlock(&g_sub_lock);
    llog(LOG_NOTICE, "ha-repl", "apply subscriber slot=%d apply=%p ud=%p",
         idx, (void *)apply, ud);
    return NSBC_OK;
}

int ha_repl_unsubscribe_apply(void *ud)
{
    unsigned mask = 0;
    pthread_mutex_lock(&g_sub_lock);
    for (int i = 0; i < HA_REPL_APPLY_MAX; i++) {
        if (g_repl_subs[i].active && g_repl_subs[i].ud == ud) {
            g_repl_subs[i].active = 0;
            mask |= (1u << i);
        }
    }
    for (;;) {
        int busy = 0;
        for (int i = 0; i < HA_REPL_APPLY_MAX; i++) {
            if ((mask & (1u << i)) && g_repl_subs[i].refcnt > 0) {
                busy = 1;
                break;
            }
        }
        if (!busy)
            break;
        pthread_cond_wait(&g_sub_cond, &g_sub_lock);
    }
    for (int i = 0; i < HA_REPL_APPLY_MAX; i++) {
        if (mask & (1u << i)) {
            g_repl_subs[i].apply = NULL;
            g_repl_subs[i].ud    = NULL;
        }
    }
    pthread_mutex_unlock(&g_sub_lock);
    return NSBC_OK;
}

int ha_repl_apply_proxy(void *ud, const repl_rec_t *rec)
{
    (void)ud;   /* proxy 层不感知具体业务模块 ud —— 各订阅者自带 ud */
    if (!rec) return NSBC_INVAL;

    struct {
        int idx;
        int (*apply)(void *, const repl_rec_t *);
        void *sub_ud;
    } snap[HA_REPL_APPLY_MAX];
    int n = 0;

    pthread_mutex_lock(&g_sub_lock);
    for (int i = 0; i < HA_REPL_APPLY_MAX; i++) {
        if (g_repl_subs[i].active && g_repl_subs[i].apply) {
            g_repl_subs[i].refcnt++;
            snap[n].idx    = i;
            snap[n].apply  = g_repl_subs[i].apply;
            snap[n].sub_ud = g_repl_subs[i].ud;
            n++;
        }
    }
    pthread_mutex_unlock(&g_sub_lock);

    int first_err = NSBC_OK;
    for (int k = 0; k < n; k++) {
        int rc = snap[k].apply(snap[k].sub_ud, rec);
        if (rc != NSBC_OK && first_err == NSBC_OK) {
            first_err = rc;
            llog(LOG_WARN, "ha-repl",
                 "apply_proxy slot[%d] rc=%d type=%d seq=%llu",
                 snap[k].idx, rc, (int)rec->type, (unsigned long long)rec->seq);
        }
    }

    if (n > 0) {
        pthread_mutex_lock(&g_sub_lock);
        for (int k = 0; k < n; k++) {
            int idx = snap[k].idx;
            if (g_repl_subs[idx].refcnt > 0)
                g_repl_subs[idx].refcnt--;
        }
        pthread_cond_broadcast(&g_sub_cond);
        pthread_mutex_unlock(&g_sub_lock);
    }
    return first_err;
}

int ha_repl_subscribe_role_switch(ha_role_switch_fn cb, void *ud)
{
    if (!cb) return NSBC_INVAL;
    int idx = -1;
    pthread_mutex_lock(&g_sub_lock);
    for (int i = 0; i < HA_ROLE_MAX; i++) {
        if (g_role_subs[i].active && g_role_subs[i].cb == cb && g_role_subs[i].ud == ud) {
            pthread_mutex_unlock(&g_sub_lock);
            return NSBC_OK;
        }
    }
    for (int i = 0; i < HA_ROLE_MAX; i++) {
        if (!g_role_subs[i].active && g_role_subs[i].refcnt == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&g_sub_lock);
        llog(LOG_WARN, "ha-repl",
             "role subscriber FULL (max=%d) cb=%p", HA_ROLE_MAX, (void *)cb);
        return NSBC_NOSPC;
    }
    g_role_subs[idx].cb     = cb;
    g_role_subs[idx].ud     = ud;
    g_role_subs[idx].active = 1;
    pthread_mutex_unlock(&g_sub_lock);
    llog(LOG_NOTICE, "ha-repl", "role subscriber slot=%d cb=%p ud=%p",
         idx, (void *)cb, ud);
    return NSBC_OK;
}

int ha_repl_unsubscribe_role_switch(void *ud)
{
    unsigned mask = 0;
    pthread_mutex_lock(&g_sub_lock);
    for (int i = 0; i < HA_ROLE_MAX; i++) {
        if (g_role_subs[i].active && g_role_subs[i].ud == ud) {
            g_role_subs[i].active = 0;
            mask |= (1u << i);
        }
    }
    for (;;) {
        int busy = 0;
        for (int i = 0; i < HA_ROLE_MAX; i++) {
            if ((mask & (1u << i)) && g_role_subs[i].refcnt > 0) {
                busy = 1;
                break;
            }
        }
        if (!busy)
            break;
        pthread_cond_wait(&g_sub_cond, &g_sub_lock);
    }
    for (int i = 0; i < HA_ROLE_MAX; i++) {
        if (mask & (1u << i)) {
            g_role_subs[i].cb = NULL;
            g_role_subs[i].ud = NULL;
        }
    }
    pthread_mutex_unlock(&g_sub_lock);
    return NSBC_OK;
}

void ha_repl_role_switch_proxy(ha_role_t new_role)
{
    struct {
        int idx;
        ha_role_switch_fn cb;
        void *sub_ud;
    } snap[HA_ROLE_MAX];
    int n = 0;

    pthread_mutex_lock(&g_sub_lock);
    for (int i = 0; i < HA_ROLE_MAX; i++) {
        if (g_role_subs[i].active && g_role_subs[i].cb) {
            g_role_subs[i].refcnt++;
            snap[n].idx    = i;
            snap[n].cb     = g_role_subs[i].cb;
            snap[n].sub_ud = g_role_subs[i].ud;
            n++;
        }
    }
    pthread_mutex_unlock(&g_sub_lock);

    for (int k = 0; k < n; k++) {
        llog(LOG_INFO, "ha-repl",
             "role_switch_proxy slot[%d] → %s",
             snap[k].idx, new_role == HA_ROLE_ACTIVE ? "ACTIVE" : "STANDBY");
        snap[k].cb(snap[k].sub_ud, new_role);
    }

    if (n > 0) {
        pthread_mutex_lock(&g_sub_lock);
        for (int k = 0; k < n; k++) {
            int idx = snap[k].idx;
            if (g_role_subs[idx].refcnt > 0)
                g_role_subs[idx].refcnt--;
        }
        pthread_cond_broadcast(&g_sub_cond);
        pthread_mutex_unlock(&g_sub_lock);
    }
}

int ha_repl_connected(void)
{
    return ha_repl_trans_connected(g_repl_trans);
}

uint64_t ha_repl_last_ack(void)
{
    return ha_repl_trans_last_ack(g_repl_trans);
}

/* === HA P2 OAM CLI: ha.status ===
 * 单函数一次性吐多行状态文本；命令处理侧只负责 io_printf。
 * 不暴露 g_ha / g_repl_trans / g_bfd 内部结构给外部 —— OAM 不需要知道细节。 */
int ha_status(char *buf, size_t bsz)
{
    if (!buf || bsz == 0) return -1;
    int off = 0;
#define APP(...) do { \
        if ((size_t)off < bsz) \
            off += snprintf(buf + off, bsz - off, __VA_ARGS__); \
    } while (0)

    ha_role_t role = ha_role();
    APP("=== HA Status ===\n");
    APP("role:           %s\n", role == HA_ROLE_ACTIVE ? "ACTIVE" : "STANDBY");

    if (g_ha) {
        APP("peer:           %s\n",
            g_ha->have_peer ? "present" : "(none / solo-mode)");
        APP("heartbeat_ms:   %u  (arbiter tick: %ums)\n",
            g_ha->hb_ms, g_ha->hb_ms / 4);
        APP("failover_ms:    %u\n", g_ha->failover_ms);
        APP("priority:       %d\n", g_ha->my_prio);
        APP("hostname:       %s\n", g_ha->node_id[0] ? g_ha->node_id : "-");
        APP("peer_prio:      %d\n", g_ha->peer_prio);
        APP("frozen:         %s\n", ha_is_frozen() ? "yes" : "no");

        /* 健康门 */
        if (g_ha->hc) {
            ha_hc_state_t hst = ha_hc_local(g_ha->hc);
            APP("health:         %s\n", ha_hc_state_name(hst));
            APP("  peer_visible: %s  rtt_ms: %d\n",
                ha_hc_peer_visible(g_ha->hc) ? "yes" : "no",
                ha_hc_peer_rtt_ms(g_ha->hc));
        } else {
            APP("health:         (disabled)\n");
        }
    } else {
        APP("(ha not enabled — solo-active)\n");
    }

    /* 状态复制 */
    APP("--- Replica ---\n");
    if (g_repl_trans) {
        int c = ha_repl_trans_connected(g_repl_trans);
        APP("connected:      %s\n", c ? "yes" : "no");
        ha_repl_t *r = ha_repl_trans_repl(g_repl_trans);
        if (r) {
            uint64_t pub = repl_published_seq(r);
            uint64_t ack = repl_applied_seq(r);
            uint64_t gap = repl_gap_count(r);
            APP("published_seq:  %llu\n", (unsigned long long)pub);
            APP("applied_seq:    %llu\n", (unsigned long long)ack);
            APP("lag:            %llu\n", (unsigned long long)(pub - ack));
            APP("gap_count:      %llu\n", (unsigned long long)gap);
        }
    } else {
        APP("(replica not enabled)\n");
    }

    /* BFD */
    APP("--- BFD ---\n");
    if (g_bfd) {
        APP("enabled:        yes\n");
        if (g_ha && g_ha->hc)
            APP("peer_rtt_ms:    %d (via health gate)\n",
                ha_hc_peer_rtt_ms(g_ha->hc));
    } else {
        APP("(not enabled)\n");
    }

    /* Hitless Upgrade 状态 */
    APP("--- Hitless Upgrade ---\n");
    APP("upgrade_in_prog: %s\n",
        __atomic_load_n(&g_hitless_in_progress, __ATOMIC_RELAXED) ? "yes" : "no");
    APP("yield_requested: %s\n",
        __atomic_load_n(&g_hitless_yield_requested, __ATOMIC_RELAXED) ? "yes" : "no");
#undef APP
    return off;
}

/* ==================================================================
 * P2 cmd_registry 命令处理函数
 * ==================================================================*/

/* ha status — L1 只读 */
static int cmd_ha_status(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    char out[4096];
    int n = ha_status(out, sizeof(out));
    if (n < 0) {
        c->io_printf(c->io_ud, "ERR ha_status failed\n");
        return NSBC_INVAL;
    }
    c->io_printf(c->io_ud, "%s", out);
    return NSBC_OK;
}

/* ha hitless_upgrade [force] — L2 写操作（触发滚动升级） */
static int cmd_ha_hitless_upgrade(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    int force = 0;
    if (argc >= 2 && strcmp(argv[1], "force") == 0)
        force = 1;
    log_audit("ha", "hitless_upgrade",
              "authed_level=%d force=%d uid=%p",
              c->authed_level, force, c->uid);
    int rc = ha_hitless_upgrade(force);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK hitless upgrade triggered\n");
    } else if (rc == NSBC_NOENT) {
        c->io_printf(c->io_ud, "ERR not ACTIVE — only ACTIVE node can trigger\n");
    } else if (rc == NSBC_NOSPC) {
        c->io_printf(c->io_ud, "ERR already in progress\n");
    } else if (rc == NSBC_PERM_DENIED) {
        c->io_printf(c->io_ud, "ERR ha.hitless.enabled=false — set enabled:true or pass 'force'\n");
    } else {
        c->io_printf(c->io_ud, "ERR failed rc=%d\n", rc);
    }
    return rc;
}

/* ha status-frozen — L1 只读（检查 FREEZE 状态） */
static int cmd_ha_freeze_status(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    c->io_printf(c->io_ud, "frozen: %s\n",
                 ha_is_frozen() ? "yes (new INVITE rejected)" : "no");
    return NSBC_OK;
}

/* === HA P1 Drain 活跃对话订阅链 ===
 * Hitless Upgrade DRAIN 阶段轮询 — 所有业务模块 drain count 都为 0 才能 yield。
 * 与上方 apply/role 共用 g_sub_lock / g_sub_cond 与槽位 refcnt 模型。 */
#define HA_DRAIN_MAX 16
typedef struct {
    ha_drain_count_fn cb;
    void *ud;
    int   refcnt;
    int   active;
} ha_drain_sub_t;

static ha_drain_sub_t g_drain_subs[HA_DRAIN_MAX];

int ha_drain_subscribe(ha_drain_count_fn cb, void *ud)
{
    if (!cb) return NSBC_INVAL;
    int idx = -1;
    pthread_mutex_lock(&g_sub_lock);
    for (int i = 0; i < HA_DRAIN_MAX; i++) {
        if (g_drain_subs[i].active && g_drain_subs[i].cb == cb &&
            g_drain_subs[i].ud == ud) {
            pthread_mutex_unlock(&g_sub_lock);
            return NSBC_OK;   /* 幂等 */
        }
    }
    for (int i = 0; i < HA_DRAIN_MAX; i++) {
        if (!g_drain_subs[i].active && g_drain_subs[i].refcnt == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        pthread_mutex_unlock(&g_sub_lock);
        llog(LOG_WARN, "ha", "drain subscriber FULL (max=%d)", HA_DRAIN_MAX);
        return NSBC_NOSPC;
    }
    g_drain_subs[idx].cb     = cb;
    g_drain_subs[idx].ud     = ud;
    g_drain_subs[idx].active = 1;
    pthread_mutex_unlock(&g_sub_lock);
    llog(LOG_INFO, "ha", "drain subscriber slot=%d cb=%p ud=%p",
         idx, (void *)cb, ud);
    return NSBC_OK;
}

int ha_drain_unsubscribe(void *ud)
{
    unsigned mask = 0;
    pthread_mutex_lock(&g_sub_lock);
    for (int i = 0; i < HA_DRAIN_MAX; i++) {
        if (g_drain_subs[i].active && g_drain_subs[i].ud == ud) {
            g_drain_subs[i].active = 0;
            mask |= (1u << i);
        }
    }
    for (;;) {
        int busy = 0;
        for (int i = 0; i < HA_DRAIN_MAX; i++) {
            if ((mask & (1u << i)) && g_drain_subs[i].refcnt > 0) {
                busy = 1;
                break;
            }
        }
        if (!busy)
            break;
        pthread_cond_wait(&g_sub_cond, &g_sub_lock);
    }
    for (int i = 0; i < HA_DRAIN_MAX; i++) {
        if (mask & (1u << i)) {
            g_drain_subs[i].cb = NULL;
            g_drain_subs[i].ud = NULL;
        }
    }
    pthread_mutex_unlock(&g_sub_lock);
    return NSBC_OK;
}

int64_t ha_drain_proxy(void)
{
    struct {
        int idx;
        ha_drain_count_fn cb;
        void *sub_ud;
    } snap[HA_DRAIN_MAX];
    int n = 0;

    pthread_mutex_lock(&g_sub_lock);
    for (int i = 0; i < HA_DRAIN_MAX; i++) {
        if (g_drain_subs[i].active && g_drain_subs[i].cb) {
            g_drain_subs[i].refcnt++;
            snap[n].idx    = i;
            snap[n].cb     = g_drain_subs[i].cb;
            snap[n].sub_ud = g_drain_subs[i].ud;
            n++;
        }
    }
    pthread_mutex_unlock(&g_sub_lock);

    int64_t max_cnt = 0;
    for (int k = 0; k < n; k++) {
        int64_t c = snap[k].cb(snap[k].sub_ud);
        if (c > max_cnt) max_cnt = c;
    }

    if (n > 0) {
        pthread_mutex_lock(&g_sub_lock);
        for (int k = 0; k < n; k++) {
            int idx = snap[k].idx;
            if (g_drain_subs[idx].refcnt > 0)
                g_drain_subs[idx].refcnt--;
        }
        pthread_cond_broadcast(&g_sub_cond);
        pthread_mutex_unlock(&g_sub_lock);
    }
    return max_cnt;   /* 无订阅时 max_cnt=0 → 安全退化立即 yield */
}

/* === HA P1 Hitless Upgrade ===
 * 完整时序: FREEZE → DRAIN (等 in-dialog BYE) → FULL push → YIELD → 进程退出
 *
 * 降级安全网:
 *   ① 非 ACTIVE 触发 upgrade → 直接返回（STANDBY 不占 VIP，已经是备）
 *   ② transport 未就绪 → 跳过 FULL push，直接 freeze → yield（丢状态但能切）
 *   ③ drain 超时 → 强制 yield（不等 BYE）
 *   ④ yield 后 keepalived track_process nsbcd → 摘 VIP → 新进程从 STANDBY 变 ACTIVE
 */
static int g_frozen;
static uint64_t g_frozen_until_ms;   /* auto-unfreeze 时间戳（mono_ms），>0 恒有效 */
#define HA_FREEZE_MAX_HOLD_MS 600000ULL   /* 最大安全冻结兜底：10 分钟 */
/* g_hitless_yield_requested / g_hitless_in_progress 已在文件顶部前向声明 */

void ha_freeze_input(int freeze_ms)
{
    uint64_t now = mono_ms();
    uint64_t max_hold = (freeze_ms > 0) ? (uint64_t)freeze_ms : HA_FREEZE_MAX_HOLD_MS;
    if (max_hold > HA_FREEZE_MAX_HOLD_MS)
        max_hold = HA_FREEZE_MAX_HOLD_MS;   /* 0 或超大值都兜底最多冻结 10 分钟，防永久拒新呼 */
    uint64_t until = now + max_hold;
    /* 先写 deadline 再置 frozen，避免读者看到 g_frozen=1 而 until 尚未更新 */
    __atomic_store_n(&g_frozen_until_ms, until, __ATOMIC_RELEASE);
    __atomic_store_n(&g_frozen, 1, __ATOMIC_RELEASE);
    llog(LOG_NOTICE, "ha", "hitless freeze input freeze_ms=%d auto_until=%llu (max_hold_ms=%llu)",
         freeze_ms, (unsigned long long)until, (unsigned long long)max_hold);
}

void ha_unfreeze_input(void)
{
    __atomic_store_n(&g_frozen, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_frozen_until_ms, 0ULL, __ATOMIC_RELEASE);
    llog(LOG_NOTICE, "ha", "hitless unfreeze input");
}

int ha_is_frozen(void)
{
    /* auto-unfreeze: 时间到了自动清 flag — 防止 upgrade 流程中断后永远 frozen */
    uint64_t until = __atomic_load_n(&g_frozen_until_ms, __ATOMIC_ACQUIRE);
    if (until > 0 && mono_ms() >= until) {
        __atomic_store_n(&g_frozen, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&g_frozen_until_ms, 0ULL, __ATOMIC_RELEASE);
        llog(LOG_WARN, "ha", "hitless auto-unfreeze (timeout)");
        return 0;
    }
    return __atomic_load_n(&g_frozen, __ATOMIC_ACQUIRE);
}

/* === 公共 API: Hitless Upgrade ===
 * 调用方: OAM CLI "nsbctl hitless_upgrade" / 外部 HTTP API
 * 流程: FREEZE → DRAIN (等 in-dialog BYE) → FULL push → YIELD → 返回
 * 返回值: NSBC_OK=已触发；NSBC_NOENT=非 ACTIVE；NSBC_NOSPC=重入
 * 注意: 本函数在调用方线程执行（可能是 API/CLI 线程），transport FULL push 是同步阻塞
 *   （但只几 ms — ring 有界，send 用 poll 非阻塞）。heartbeat 线程会在下个仲裁周期
 *   看到 g_hitless_yield_requested → role ACTIVE→STANDBY */
int ha_hitless_upgrade(int force)
{
    (void)force;
    /* test_and_set 只操作首字节（大端错误），改用 exchange_n 整个 int */
    if (__atomic_exchange_n(&g_hitless_in_progress, 1, __ATOMIC_ACQ_REL) != 0) {
        llog(LOG_WARN, "ha", "hitless upgrade already in progress");
        return NSBC_NOSPC;
    }

    if (ha_role() != HA_ROLE_ACTIVE) {
        llog(LOG_INFO, "ha", "hitless: not ACTIVE (role=%d), skip", ha_role());
        __atomic_store_n(&g_hitless_in_progress, 0, __ATOMIC_RELEASE);
        return NSBC_NOENT;
    }

    /* === P0 守卫: hitless.enabled 未显式开启 → 拒绝（force=1 跳过） === */
    {
        int hitless_en = 0;
        if (g_ha && g_ha->ctx && g_ha->ctx->cfg) {
            cfg_get_bool(g_ha->ctx->cfg, "ha.hitless.enabled", &hitless_en, NULL);
        }
        if (!hitless_en && !force) {
            llog(LOG_WARN, "ha",
                 "hitless upgrade disabled (ha.hitless.enabled=false; "
                 "set enabled:true or pass force=1 to override)");
            __atomic_store_n(&g_hitless_in_progress, 0, __ATOMIC_RELEASE);
            return NSBC_PERM_DENIED;
        }
        if (!hitless_en && force) {
            llog(LOG_WARN, "ha",
                 "hitless.enabled=false but force=1 — proceeding anyway");
        }
    }

    llog(LOG_WARN, "ha", "=== Hitless Upgrade BEGIN ===");

    /* Step 1: FREEZE input — b2bua INVITE gate 拒绝新呼（带 10 分钟兜底自动解冻，进程崩溃/未退出也不永久冻结） */
    ha_freeze_input(0);
    llog(LOG_NOTICE, "ha", "hitless: FREEZE done — new INVITE rejected");

    /* Step 2: DRAIN — 等 in-dialog BYE 让活跃对话降到 0
     * 超时 30s（降级安全网：超时后继续 FULL push + yield 不阻塞升级）
     * 订阅链由 b2bua init 时注册（返回 active 计数）
     * 无订阅 → 安全退化（proxy 返回 0），立即进入 FULL push */
#define HITLESS_DRAIN_TIMEOUT_MS 30000
#define HITLESS_DRAIN_POLL_MS    200
    {
        int64_t drain_start = mono_ms();
        int64_t last_cnt = -1;
        while (1) {
            int64_t cnt = ha_drain_proxy();
            if (cnt != last_cnt) {
                llog(LOG_INFO, "ha", "hitless DRAIN: active_calls=%lld", (long long)cnt);
                last_cnt = cnt;
            }
            if (cnt == 0) {
                llog(LOG_NOTICE, "ha",
                     "hitless DRAIN: all calls BYE'd (took %lldms)",
                     (long long)(mono_ms() - drain_start));
                break;
            }
            if (mono_ms() - drain_start > HITLESS_DRAIN_TIMEOUT_MS) {
                llog(LOG_WARN, "ha",
                     "hitless DRAIN TIMEOUT after %dms — force yield (active=%lld)",
                     HITLESS_DRAIN_TIMEOUT_MS, (long long)cnt);
                break;
            }
            struct timespec ts = {0, HITLESS_DRAIN_POLL_MS * 1000 * 1000};
            nanosleep(&ts, NULL);
        }
    }

    /* Step 3: FULL push — 把完整快照推给 STANDBY（不等 FULL_REQ） */
    if (g_repl_trans) {
        int rc = ha_repl_trans_force_full_push(g_repl_trans);
        if (rc == NSBC_OK) {
            llog(LOG_NOTICE, "ha", "hitless: FULL push OK");
        } else if (rc == NSBC_NOENT) {
            /* STANDBY 没连上 transport — 跳过 FULL，继续 yield
             * 降级: STANDBY loc_db 只有之前热备的数据，failover 后可能丢 in-flight
             * Hitless 目标不完美但能切 — keepalived track_process 会摘 VIP */
            llog(LOG_WARN, "ha", "hitless: STANDBY transport not connected — skip FULL push (degrade)");
        } else {
            llog(LOG_WARN, "ha", "hitless: FULL push skipped rc=%d", rc);
        }
    }

    /* Step 3: request yield — heartbeat 线程看到后 role ACTIVE→STANDBY */
    __atomic_store_n(&g_hitless_yield_requested, 1, __ATOMIC_RELEASE);
    llog(LOG_NOTICE, "ha", "hitless: yield requested → heartbeat thread will switch role");

    /* Step 4: 等 heartbeat 线程切换（最多 1.5s，仲裁周期 250ms × 6） */
    uint64_t deadline = mono_ms() + 1500;
    while (mono_ms() < deadline) {
        if (ha_role() == HA_ROLE_STANDBY) break;
        struct timespec ts = {0, 50 * 1000 * 1000};  /* 50ms */
        nanosleep(&ts, NULL);
    }

    /* Step 5: 收尾（进程未退出，必须显式解冻恢复新呼能力） */
    if (ha_role() == HA_ROLE_STANDBY) {
        llog(LOG_NOTICE, "ha", "=== Hitless Upgrade DONE (now STANDBY) ===");
    } else {
        llog(LOG_WARN, "ha", "=== Hitless Upgrade TIMEOUT (still ACTIVE after 1.5s) — unfreeze ===");
    }
    ha_unfreeze_input();
    __atomic_store_n(&g_hitless_yield_requested, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hitless_in_progress, 0, __ATOMIC_RELEASE);
    return NSBC_OK;
}

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* /proc/self/stat 的 utime+stime（时钟滴答）；失败返回 -1 */
static long proc_cpu_ticks(void)
{
    FILE *f = fopen("/proc/self/stat", "r");
    if (!f)
        return -1;
    char buf[1024];
    long ticks = -1;
    if (fgets(buf, sizeof(buf), f)) {
        char *p = strrchr(buf, ')'); /* comm 可含空格，从 ')' 后重定位 */
        if (p) {
            unsigned long ut = 0, st = 0;
            /* ') ' 之后：state ppid pgrp session tty tpgid flags
             * minflt cminflt majflt cmajflt | utime stime */
            if (sscanf(p + 2,
                       "%*s %*u %*u %*u %*u %*u %*u %*u %*u %*u %*u %lu %lu",
                       &ut, &st) == 2)
                ticks = (long)(ut + st);
        }
    }
    fclose(f);
    return ticks;
}

/* /proc/self/status 的 VmRSS（MB）；失败返回 0 */
static int proc_rss_mb(void)
{
    FILE *f = fopen("/proc/self/status", "r");
    if (!f)
        return 0;
    char line[128];
    long kb = 0;
    while (fgets(line, sizeof(line), f)) {
        if (!strncmp(line, "VmRSS:", 6)) {
            sscanf(line + 6, "%ld", &kb);
            break;
        }
    }
    fclose(f);
    return (int)(kb / 1024);
}

/* 1s 周期本地健康采样：CPU%（进程占全机核数比）、RSS、调度滞后 */
static void sample_local_health(ha_t *h)
{
    ha_hc_sample_t s;
    memset(&s, 0, sizeof(s));

    long ticks = proc_cpu_ticks();
    uint64_t now = mono_ms();

    if (h->last_sample_ms && ticks >= 0 && now > h->last_sample_ms) {
        long hz = sysconf(_SC_CLK_TCK);
        long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
        long dt = ticks - h->last_ticks;
        if (hz <= 0)
            hz = 100;
        if (ncpu < 1)
            ncpu = 1;
        if (dt >= 0) {
            double busy_s = (double)dt / (double)hz;
            double pct = busy_s /
                         ((double)(now - h->last_sample_ms) / 1000.0) *
                         100.0 / (double)ncpu;
            if (pct < 0)
                pct = 0;
            if (pct > 100)
                pct = 100;
            s.cpu_pct = (int)(pct + 0.5);
        }
    }
    s.rss_mb = proc_rss_mb();
    s.evloop_lag_ms = h->loop_lag_ms; /* ha 线程周期超期：调度压力代理 */
    s.overload_reject_rate_pct = 0;   /* OAM 过载拒绝率 P1 接入 */

    /* === HA P1: 状态复制水位差 ===
     * ACTIVE: repl_lag = published_seq - last_ack_seq（主端看备端落尾）
     * STANDBY: repl_lag = repl_apply_proxy 推进的 applied_seq vs 主端发的 published_seq
     *          简化：用 transport last_ack 本身（备端只负责 apply，没有 published）
     *          所以备端 lag=0 合理 — repl lag 只在 ACTIVE 有意义 */
    if (g_repl_trans) {
        ha_repl_t *r = ha_repl_trans_repl(g_repl_trans);
        if (r) {
            uint64_t pub = repl_published_seq(r);
            uint64_t ack = ha_repl_trans_last_ack(g_repl_trans);
            /* published_seq 和 ack_seq 都是单调增的 64-bit：
             * ACTIVE publish 后 published_seq 立刻++；STANDBY apply 后 repl_ack() 推 ack
             * 如果 pub < ack（wrap 或备端更超前）→ lag=0 */
            s.repl_lag = (pub > ack) ? (pub - ack) : 0;
        }
    }

    h->last_sample_ms = now;
    h->last_ticks = ticks;
    ha_hc_sample_local(h->hc, &s);
}

/* ★ P0-8 FIX: 心跳/发现鉴权从 keyed FNV-1a（非加密 MAC）升级到 HMAC-SHA256。
 * 旧实现易被构造伪造心跳 → 投毒 peer 优先级/节点名 → 仲裁结果被劫持。
 * 输出 hex 字符串（64 chars + \0），HMAC-SHA256 32 bytes → 64 hex。
 * secret 为空时 out_hex 清零（保持旧"无鉴权"行为）。 */
static void hb_mac_hex(const char *body, const char *secret, char out_hex[65])
{
    out_hex[0] = '\0';
    if (!secret || !secret[0]) return;
    unsigned char mac[32];
    unsigned int mac_len = 0;
    if (!HMAC(EVP_sha256(), secret, (int)strlen(secret),
              (const unsigned char *)body, strlen(body),
              mac, &mac_len) || mac_len != 32) {
        /* HMAC 失败（OpenSSL 未初始化？）——清零返回，调用方校验不过会丢包 */
        return;
    }
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) {
        out_hex[i * 2]     = hex[(mac[i] >> 4) & 0xf];
        out_hex[i * 2 + 1] = hex[mac[i] & 0xf];
    }
    out_hex[64] = '\0';
}

/* 统一校验 HA 报文 HMAC-SHA256（配置 ha.peer_secret 时必须携带且校验通过，成功后就地截断 " mac="） */
static int ha_verify_mac(const ha_t *h, char *in, const char *tag)
{
    if (!h->secret[0])
        return 1;
    char *mp = strstr(in, " mac=");
    if (!mp) {
        static unsigned int nomac_cnt = 0;
        if (nomac_cnt++ % 100 == 0)
            llog(LOG_WARN, "ha", "drop %s without MAC (ha.peer_secret set)", tag);
        return 0;
    }
    const char *got = mp + 5;
    size_t got_len = strcspn(got, "\r\n \t");
    *mp = '\0';
    char expect[65];
    hb_mac_hex(in, h->secret, expect);
    if (!expect[0] || got_len != 64 || CRYPTO_memcmp(got, expect, 64) != 0) {
        static unsigned int bad_cnt = 0;
        if (bad_cnt++ % 100 == 0)
            llog(LOG_WARN, "ha", "drop %s with bad MAC", tag);
        return 0;
    }
    return 1;
}

/* 统一发送 HA 文本报文（配置 ha.peer_secret 时自动附加 HMAC-SHA256，并校验缓冲边界） */
static ssize_t ha_send_signed(const ha_t *h, const char *body,
                              const struct sockaddr *dst, socklen_t dlen)
{
    char pkt[320];
    int n;
    if (h->secret[0]) {
        char mac_hex[65];
        hb_mac_hex(body, h->secret, mac_hex);
        if (!mac_hex[0]) {
            llog(LOG_WARN, "ha", "HMAC-SHA256 compute failed, drop send");
            errno = EIO;
            return -1;
        }
        n = snprintf(pkt, sizeof(pkt), "%s mac=%s\n", body, mac_hex);
    } else {
        n = snprintf(pkt, sizeof(pkt), "%s\n", body);
    }
    if (n <= 0 || (size_t)n >= sizeof(pkt)) {
        llog(LOG_WARN, "ha", "ha packet too long (%d bytes), drop send", n);
        errno = EMSGSIZE;
        return -1;
    }
    return sendto(h->fd, pkt, (size_t)n, MSG_NOSIGNAL, dst, dlen);
}

/* 通过 UDP connect 路由查询本机去往 peer 的出口 IP（不发送任何报文） */
static int ha_local_addr_for_peer(const nsbc_sa_t *peer, nsbc_sa_t *local_out)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return -1;
    int rc = -1;
    if (connect(fd, (const struct sockaddr *)&peer->ss, peer->len) == 0) {
        memset(local_out, 0, sizeof(*local_out));
        socklen_t sl = sizeof(local_out->ss);
        if (getsockname(fd, (struct sockaddr *)&local_out->ss, &sl) == 0) {
            local_out->len = sl;
            struct sockaddr_in *sin = (struct sockaddr_in *)&local_out->ss;
            if (sin->sin_family == AF_INET &&
                sin->sin_addr.s_addr != htonl(INADDR_ANY))
                rc = 0;
        }
    }
    close(fd);
    return rc;
}

static void *ha_main(void *arg)
{
    ha_t *h = (ha_t *)arg;
    uint64_t seq = 0;
    uint64_t last_send = 0;
    uint64_t last_recv = 0; /* 0=从未收到 */
    h->start_ms = mono_ms();
    h->role = HA_ROLE_STANDBY;
    char in[320];

    while (!__atomic_load_n(&h->stop, __ATOMIC_ACQUIRE)) {
        uint64_t now = mono_ms();

        /* 后台定时兜底解冻（只在 HA 心跳线程执行，绝不阻塞 SIP 收包） */
        if (__atomic_load_n(&g_frozen, __ATOMIC_ACQUIRE)) {
            uint64_t fu = __atomic_load_n(&g_frozen_until_ms, __ATOMIC_ACQUIRE);
            if (fu > 0 && now >= fu) {
                ha_unfreeze_input();
                llog(LOG_WARN, "ha", "hitless freeze max hold expired in ha tick → auto unfreeze");
            }
        }

        /* 循环周期超期 = 线程被调度延迟（系统压力粗粒度代理） */
        if (h->last_iter_ms) {
            int expect = (int)(h->hb_ms + h->hb_ms / 4);
            int lag = (int)(now - h->last_iter_ms) - expect;
            h->loop_lag_ms = lag > 0 ? lag : 0;
        }
        h->last_iter_ms = now;

        if (now - last_send >= h->hb_ms) {
            char body[160];
            snprintf(body, sizeof(body), "NSBC-HB/1 %llu %d %d %s",
                     (unsigned long long)++seq,
                     (int)__atomic_load_n(&h->role, __ATOMIC_RELAXED),
                     h->my_prio, h->node_id);
            if (h->have_peer) {
                ssize_t sent = ha_send_signed(
                    h, body, (struct sockaddr *)&h->peer.ss, h->peer.len);
                if (sent < 0) {
                    llog(LOG_WARN, "ha", "heartbeat sendto failed errno=%d peer=%s",
                         errno, h->node_id);
                } else {
                    last_send = now;
                }
            } else {
                last_send = now;
            }
        }
        struct timeval tv = {h->hb_ms / 1000,
                             (int)(h->hb_ms % 1000) * 1000};
        if (tv.tv_sec == 0 && tv.tv_usec == 0)
            tv.tv_usec = 10000;
        setsockopt(h->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        /* 仅接受已配置对端的心跳，防伪造保活把本机钉在 STANDBY */
        nsbc_sa_t src;
        socklen_t sl = sizeof(src.ss);
        ssize_t r = recvfrom(h->fd, in, sizeof(in) - 1, 0,
                             (struct sockaddr *)&src.ss, &sl);
        src.len = sl;
        int got_hb = 0;
        if (r > 0) {
            in[r] = '\0';
            /* === P2-9 被动 DISCOVER 与心跳互斥分流 ===
             * 先按报文前缀分流、再执行单次 HMAC-SHA256 校验，避免同一缓冲区被二次截断，
             * 同时防止 DISCOVER 包误置 got_hb=1。 */
            if (!h->have_peer && strncmp(in, "NSBC-DISCOVER/1", 15) == 0) {
                if (!ha_verify_mac(h, in, "DISCOVER"))
                    continue;
                char ack[24] = "", pnode[64] = "";
                int pprio = 0, pport = 0;
                if (sscanf(in, "%23s %63s %d %d", ack, pnode, &pprio, &pport) >= 3 &&
                    strcmp(ack, "NSBC-DISCOVER/1") == 0 &&
                    !(strcmp(pnode, h->node_id) == 0 && pprio == h->my_prio)) {
                    memcpy(&h->peer, &src, sizeof(src));
                    h->peer_prio = pprio;
                    snprintf(h->peer_node, sizeof(h->peer_node), "%s", pnode);
                    h->have_peer = 1;
                    h->have_local_sa =
                        (ha_local_addr_for_peer(&h->peer, &h->local_sa) == 0);
                    /* 回 DISCOVER-ACK — 对方 discover 窗口正在等这个 */
                    char abody[192];
                    snprintf(abody, sizeof(abody), "NSBC-DISCOVER-ACK/1 %s %d %d",
                             h->node_id, h->my_prio, 5070);
                    (void)ha_send_signed(h, abody,
                                         (struct sockaddr *)&src.ss, src.len);
                    llog(LOG_NOTICE, "ha",
                         "P2-9 passive discover: got DISCOVER from peer %s prio=%d node=%s",
                         pnode, pprio, pnode);
                }
            } else if (!h->have_peer || nsbc_sa_eq_addr(&src, &h->peer)) {
                if (!ha_verify_mac(h, in, "heartbeat"))
                    continue;
                unsigned long long pseq = 0;
                int prole = -1, pprio = 100;
                char pnode[64] = "";
                /* 必须完整解析出合法 NSBC-HB/1 四字段且 pnode 非空才认存活：
                 * 防截断/3 字段包把 peer_node 清成 "" 触发翻转，也防非心跳垃圾包刷新 last_recv */
                if (strncmp(in, "NSBC-HB/1 ", 10) == 0 &&
                    sscanf(in, "NSBC-HB/1 %llu %d %d %63s",
                           &pseq, &prole, &pprio, pnode) == 4 &&
                    pnode[0] != '\0' &&
                    (prole == (int)HA_ROLE_ACTIVE || prole == (int)HA_ROLE_STANDBY)) {
                    (void)pseq;
                    h->peer_prio = pprio;
                    snprintf(h->peer_node, sizeof(h->peer_node), "%s", pnode);
                    last_recv = mono_ms();
                    got_hb = 1;
                    if (!h->have_local_sa)
                        h->have_local_sa =
                            (ha_local_addr_for_peer(&h->peer, &h->local_sa) == 0);
                    /* 双主瞬间（如网络分区愈合）：留痕一拍，随仲裁收敛 */
                    if (prole == (int)HA_ROLE_ACTIVE &&
                        __atomic_load_n(&h->role, __ATOMIC_RELAXED) ==
                            HA_ROLE_ACTIVE)
                        llog(LOG_WARN, "ha",
                             "dual-ACTIVE seen (peer node=%s prio=%d); arbitrating",
                             h->peer_node, h->peer_prio);
                }
            }
        }

        /* 健康检查接线：对端探测（连续 3 次空手 → 不可见）+ 1s 本地采样 */
        if (h->hc) {
            ha_hc_peer_probe(h->hc, got_hb, got_hb ? 0 : -1);
            if (mono_ms() - h->last_sample_ms >= 1000)
                sample_local_health(h);
        }

        /* === P3 repl lag 报警（跨阈值单次推送，防 spam） ===
         * ACTIVE + lag_warn > 0 + replica 已连 → 每秒采样一次。
         * 状态机：lag > warn → push HA_REPL_LAG_HIGH（仅首次）
         *        lag ≤ warn → push HA_REPL_LAG_NORMAL（仅首次回落） */
        if (h->lag_warn > 0 && ha_role() == HA_ROLE_ACTIVE) {
            ha_repl_t *r = g_repl_trans ? ha_repl_trans_repl(g_repl_trans) : NULL;
            if (r && ha_repl_trans_connected(g_repl_trans)) {
                uint64_t pub = repl_published_seq(r);
                uint64_t ack = ha_repl_trans_last_ack(g_repl_trans);
                uint64_t lag = (pub > ack) ? (pub - ack) : 0;
                int cur_high = (lag > h->lag_warn) ? 1 : 0;
                if (cur_high != h->lag_high_seen) {
                    h->lag_high_seen = cur_high;
                    if (cur_high) {
                        llog(LOG_WARN, "ha-repl",
                             "P3 repl lag HIGH: lag=%llu > warn=%llu",
                             (unsigned long long)lag,
                             (unsigned long long)h->lag_warn);
                        obs_event(4 /*WARN*/, "HA_REPL_LAG_HIGH",
                                  "lag=%llu warn=%llu pub=%llu ack=%llu",
                                  (unsigned long long)lag,
                                  (unsigned long long)h->lag_warn,
                                  (unsigned long long)pub,
                                  (unsigned long long)ack);
                    } else {
                        llog(LOG_NOTICE, "ha-repl",
                             "P3 repl lag NORMAL: lag=%llu <= warn=%llu",
                             (unsigned long long)lag,
                             (unsigned long long)h->lag_warn);
                        obs_event(6 /*INFO*/, "HA_REPL_LAG_NORMAL",
                                  "lag=%llu warn=%llu",
                                  (unsigned long long)lag,
                                  (unsigned long long)h->lag_warn);
                    }
                }
            }
        }

        /* ---- 仲裁 ----
         * 1) 无对端 → ACTIVE（单机）
         * 2) 对端不可见 → failover 窗口后接管（修 v1 死锁：从未收到时
         *    以 start_ms 为基准，而非误用系统开机时间）
         * 3) 对端活着 → priority 大者主；相等 hostname 字典序 tie-break
         *    （v1 缺陷：双方互见即双双 STANDBY，集群无主）
         * 注意：recvfrom 可能阻塞一个心跳周期，必须重取时钟，否则
         * now(旧) - last_recv(新) 无符号下溢会误判对端死亡。 */
        now = mono_ms();
        int peer_alive = h->have_peer && last_recv != 0 &&
                         (now - last_recv) <= h->failover_ms;
        ha_role_t want;
        if (!h->have_peer) {
            want = HA_ROLE_ACTIVE;
        } else if (!peer_alive) {
            uint64_t base = (last_recv != 0) ? last_recv : h->start_ms;
            want = (now - base) > h->failover_ms ? HA_ROLE_ACTIVE
                                                 : HA_ROLE_STANDBY;
        } else if (h->my_prio != h->peer_prio) {
            want = h->my_prio > h->peer_prio ? HA_ROLE_ACTIVE
                                             : HA_ROLE_STANDBY;
        } else {
            int cmp = strcmp(h->node_id, h->peer_node);
            if (cmp > 0) {
                want = HA_ROLE_ACTIVE;
            } else if (cmp < 0) {
                want = HA_ROLE_STANDBY;
            } else if (h->peer_node[0] != '\0') {
                /* 优先级与 node_id 完全相同（如镜像克隆 hostname 相同）：
                 * 用电波可达的唯一 IP 维度严格 > 决胜，保证恰好一端 ACTIVE；
                 * 无法区分 IP 时宁可本端 STANDBY 告警，也不双 ACTIVE 脑裂双写 */
                uint32_t peer_ip = ntohl(((struct sockaddr_in *)&h->peer.ss)->sin_addr.s_addr);
                uint32_t my_ip = h->have_local_sa
                    ? ntohl(((struct sockaddr_in *)&h->local_sa.ss)->sin_addr.s_addr) : 0;
                if (h->have_local_sa && my_ip != peer_ip) {
                    want = (my_ip > peer_ip) ? HA_ROLE_ACTIVE : HA_ROLE_STANDBY;
                } else {
                    want = HA_ROLE_STANDBY;
                }
                if (now - h->last_tie_warn_ms > 10000) {
                    h->last_tie_warn_ms = now;
                    char ip1[INET_ADDRSTRLEN] = "?", ip2[INET_ADDRSTRLEN] = "?";
                    inet_ntop(AF_INET, &((struct sockaddr_in *)&h->local_sa.ss)->sin_addr, ip1, sizeof(ip1));
                    inet_ntop(AF_INET, &((struct sockaddr_in *)&h->peer.ss)->sin_addr, ip2, sizeof(ip2));
                    llog(LOG_WARN, "ha",
                         "HA config conflict: identical node_id='%s' and prio=%d; IP tie-break (me=%s peer=%s) → %s",
                         h->node_id, h->my_prio, ip1, ip2,
                         want == HA_ROLE_ACTIVE ? "ACTIVE" : "STANDBY");
                }
            } else {
                want = HA_ROLE_STANDBY;
            }
        }

        /* 健康门：集群模式下本机 UNHEALTHY 连续 3 个仲裁周期让位 */
        if (want == HA_ROLE_ACTIVE && h->have_peer && h->hc &&
            ha_hc_local(h->hc) == HA_HC_UNHEALTHY) {
            if (++h->unhealthy_run >= 3) {
                want = HA_ROLE_STANDBY;
                llog(LOG_WARN, "ha",
                     "local UNHEALTHY x%d (lag=%dms), yield ACTIVE to peer",
                     h->unhealthy_run, h->loop_lag_ms);
            }
        } else {
            h->unhealthy_run = 0;
        }

        /* === Hitless Upgrade 强制 yield ===
         * 由 ha_hitless_upgrade() 置 g_hitless_yield_requested=1
         * 仲裁周期内看到后立即 want=STANDBY（不等健康门防抖） */
        if (want == HA_ROLE_ACTIVE &&
            __atomic_load_n(&g_hitless_yield_requested, __ATOMIC_ACQUIRE)) {
            want = HA_ROLE_STANDBY;
            llog(LOG_WARN, "ha",
                 "Hitless Upgrade yield request → role ACTIVE→STANDBY");
        }

        if (want != h->role) {
            ha_role_t old = h->role;
            __atomic_store_n(&h->role, want, __ATOMIC_RELEASE);
            llog(LOG_NOTICE, "ha",
                 "role %s -> %s (peer %s, me prio=%d node=%s, peer prio=%d node=%s)",
                 old == HA_ROLE_ACTIVE ? "ACTIVE" : "STANDBY",
                 want == HA_ROLE_ACTIVE ? "ACTIVE" : "STANDBY",
                 peer_alive ? "alive" : "down/absent",
                 h->my_prio, h->node_id, h->peer_prio, h->peer_node);
            /* A4：经 ctx 事件槽上报，不横向 include oam/obs.h */
            if (h->ctx->event_fn)
                h->ctx->event_fn(want == HA_ROLE_ACTIVE ? 4 : 6,  /* FAILOVER=WARN, STANDBY=INFO */
                                 want == HA_ROLE_ACTIVE ? "HA_FAILOVER"
                                                        : "HA_STANDBY",
                                 "role transition (%s)",
                                 want == HA_ROLE_ACTIVE ? "peer lost"
                                                        : "peer seen");
            /* === P3-10 log_audit：完整上下文留痕 ===
             * 比 NOTICE 日志更结构化，独立 audit 通道不进普通日志环 ——
             * 事后审计、Prometheus/ELK 接入都依赖这条。 */
            {
                const char *reason = "unknown";
                if (old == HA_ROLE_ACTIVE && want == HA_ROLE_STANDBY) {
                    reason = peer_alive ? "peer_alive_yield" : "hitless_yield";
                    if (__atomic_load_n(&g_hitless_yield_requested, __ATOMIC_RELAXED))
                        reason = "hitless_upgrade_yield";
                } else if (old == HA_ROLE_STANDBY && want == HA_ROLE_ACTIVE) {
                    reason = peer_alive ? "tiebreak" : "peer_down_failover";
                }
                log_audit("ha", "role_transition",
                          "old=%s new=%s peer=%s reason=%s "
                          "me_prio=%d me_node=%s peer_prio=%d peer_node=%s",
                          old == HA_ROLE_ACTIVE ? "ACTIVE" : "STANDBY",
                          want == HA_ROLE_ACTIVE ? "ACTIVE" : "STANDBY",
                          peer_alive ? "alive" : "down/absent",
                          reason,
                          h->my_prio, h->node_id,
                          h->peer_prio, h->peer_node);
            }
            /* === HA P1 状态复制：角色切换通知 transport 重连方向 === */
            ha_repl_trans_notify_role(g_repl_trans, want);
            /* === HA P1 角色切换多路通知 — 业务模块重建内存状态 ===
             * b2bua: STANDBY→ACTIVE 时遍历 ha_dlg_buf 重建对话锚点
             * registrar: 预留（可选重建 loc_db 过期注销） */
            ha_repl_role_switch_proxy(want);
        }
        usleep((useconds_t)h->hb_ms * 1000 / 4);
    }
    return NULL;
}

/* ==================================================================
 * P2-9 UDP broadcast 自动发现 peer
 * ==================================================================
 *
 * 在 ha_init 线程里执行（心跳线程还没 start，不干扰）。
 *
 * 协议:
 *   DISCOVER:  "NSBC-DISCOVER/1 <hostname> <prio> <port>\n" → 255.255.255.255:hb_port
 *   DISCOVER-ACK: "NSBC-DISCOVER-ACK/1 <hostname> <prio> <port>\n" → 回给发现者
 *
 * 实现:
 *   - 设 SO_BROADCAST，发一次 DISCOVER 包
 *   - select 等 3 秒等对端 DISCOVER-ACK 回复
 *   - 收到就填 h->peer + have_peer=1 + peer_prio/peer_node + 回一个 ACK
 *   - timeout → have_peer 保持 0，心跳线程照跑，仲裁层自然 solo-active
 *
 * 零侵入: discover 失败完全不影响现有逻辑 — 心跳线程照跑，
 * 只是永远收不到对端心跳 → 仲裁层自然降级 solo-active。 */

static void ha_broadcast_discover(ha_t *h)
{
    /* SO_BROADCAST 允许发 UDP 广播包 */
    int broadcast = 1;
    if (setsockopt(h->fd, SOL_SOCKET, SO_BROADCAST,
                   &broadcast, sizeof(broadcast)) < 0) {
        llog(LOG_WARN, "ha", "P2-9 discover: SO_BROADCAST opt errno=%d — skip", errno);
        return;
    }

    /* 构造 broadcast 目标地址（255.255.255.255:ha_port） */
    struct sockaddr_in ba;
    memset(&ba, 0, sizeof(ba));
    ba.sin_family = AF_INET;
    ba.sin_port = htons(5070);   /* 固定端口，心跳线程后续会解析 ha.heartbeat_ms */
    if (inet_pton(AF_INET, "255.255.255.255",
                 &ba.sin_addr) <= 0) {
        llog(LOG_WARN, "ha", "P2-9 discover: inet_pton broadcast failed");
        return;
    }

    /* 发 DISCOVER 广播包（配置 ha.peer_secret 时附带 HMAC-SHA256，与接收端校验对称） */
    char body[192];
    snprintf(body, sizeof(body), "NSBC-DISCOVER/1 %s %d %d",
             h->node_id, h->my_prio, 5070);
    ssize_t sent = ha_send_signed(h, body,
                                  (struct sockaddr *)&ba, sizeof(ba));
    if (sent < 0) {
        llog(LOG_WARN, "ha", "P2-9 discover: sendto broadcast errno=%d", errno);
        return;
    }
    llog(LOG_INFO, "ha", "P2-9 broadcast discover sent — waiting up to 3s");

    /* select 等对端 DISCOVER-ACK 回复 — 总上限 3 秒（防垃圾包重置超时 DoS） */
    fd_set rfds;
    struct timeval tv;
    uint64_t deadline = mono_ms() + 3000;

    for (;;) {
        uint64_t now = mono_ms();
        if (now >= deadline) {
            llog(LOG_INFO, "ha",
                 "P2-9 broadcast discover: timeout (3s), no peer found");
            return;
        }
        uint64_t rem_ms = deadline - now;
        FD_ZERO(&rfds);
        FD_SET(h->fd, &rfds);
        tv.tv_sec = (time_t)(rem_ms / 1000);
        tv.tv_usec = (suseconds_t)((rem_ms % 1000) * 1000);
        int rc = select(h->fd + 1, &rfds, NULL, NULL, &tv);
        if (rc <= 0) {
            if (rc == 0)
                llog(LOG_INFO, "ha",
                     "P2-9 broadcast discover: timeout (3s), no peer found");
            else
                llog(LOG_WARN, "ha",
                     "P2-9 discover: select errno=%d", errno);
            return;   /* timeout 或 error — 降级 solo-active */
        }

        /* recvfrom — 可能是对端 DISCOVER-ACK / DISCOVER / HB，也可能是自身广播回声 */
        char in[320];
        nsbc_sa_t src;
        socklen_t sl = sizeof(src.ss);
        ssize_t r = recvfrom(h->fd, in, sizeof(in) - 1, 0,
                             (struct sockaddr *)&src.ss, &sl);
        src.len = sl;
        if (r <= 0) continue;
        in[r] = '\0';

        /* 安全修复（P0-8）：配置 ha.peer_secret 时，对端回复必须通过 HMAC-SHA256 校验 */
        if (!ha_verify_mac(h, in, "discover reply"))
            continue;

        /* 显式初始化缓冲，避免空包/全空白包触发未初始化栈读 UB */
        char ack[24] = "", pnode[64] = "";
        int pprio = 0, pport = 0;
        int matched = sscanf(in, "%23s %63s %d %d", ack, pnode, &pprio, &pport);
        if (matched < 1)
            continue;

        if (matched >= 4 && strcmp(ack, "NSBC-DISCOVER-ACK/1") == 0) {
            /* 对端在 discover 窗口或被动分支回的 ACK */
            goto accept_peer;
        }
        if (strcmp(ack, "NSBC-HB/1") == 0) {
            /* 兼容运行中对端发来的普通心跳包 */
            int pseq = 0, psrole = 0;
            char phost[64] = "";
            if (sscanf(in, "%23s %d %d %d %63s",
                       ack, &pseq, &psrole, &pprio, phost) >= 5) {
                snprintf(pnode, sizeof(pnode), "%s", phost);
                goto accept_peer;
            }
            continue;
        }
        if (matched >= 4 && strcmp(ack, "NSBC-DISCOVER/1") == 0) {
            /* 自身广播回声跳过；若来自对端（双端同时启动），直接认出并回 ACK */
            if (strcmp(pnode, h->node_id) == 0 && pprio == h->my_prio) {
                llog(LOG_INFO, "ha",
                     "P2-9 discover: got own broadcast echo, wait more...");
                continue;
            }
            goto accept_peer;
        }

        llog(LOG_WARN, "ha", "P2-9 discover: unexpected reply '%100s'", in);
        continue;

    accept_peer:
        /* 跳过自己的回复（受总 3s deadline 约束，不会死循环） */
        if (strcmp(pnode, h->node_id) == 0 && pprio == h->my_prio)
            continue;

        /* 存 peer — 用 src.recvfrom 地址（对端 bind 了 5070，端口正确） */
        memcpy(&h->peer, &src, sizeof(src));
        h->peer_prio = pprio;
        snprintf(h->peer_node, sizeof(h->peer_node), "%s", pnode);
        h->have_peer = 1;

        /* 也回一个 ACK — 对方那边可能也在 discover 窗口等我的回复（附带 HMAC-SHA256） */
        char abody[192];
        snprintf(abody, sizeof(abody), "NSBC-DISCOVER-ACK/1 %s %d %d",
                 h->node_id, h->my_prio, 5070);
        (void)ha_send_signed(h, abody, (struct sockaddr *)&src.ss, src.len);

        {
            char ip[INET_ADDRSTRLEN] = "?";
            struct sockaddr_in *sin = (struct sockaddr_in *)&src.ss;
            inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
            llog(LOG_NOTICE, "ha",
                 "P2-9 broadcast discover: found peer %s prio=%d node=%s "
                 "(ha.peer was not set)",
                 ip, pprio, pnode);
        }
        return;
    }
}

static int ha_init(struct nsbc_ctx *ctx)
{
    int enabled = 0;
    cfg_get_bool(ctx->cfg, "ha.enabled", &enabled, NULL);
    if (!enabled)
        return NSBC_OK;

    ha_t *h = calloc(1, sizeof(*h));
    if (!h)
        return NSBC_NOMEM;
    h->ctx = ctx;
    long hb = 500, fo = 3000;
    cfg_get_int(ctx->cfg, "ha.heartbeat_ms", &hb, NULL);
    cfg_get_int(ctx->cfg, "ha.failover_ms", &fo, NULL);
    if (hb < 50)
        hb = 500;
    if (fo < hb)
        fo = 3000;
    h->hb_ms = (uint32_t)hb;
    h->failover_ms = (uint32_t)fo;

    long prio = 100;
    cfg_get_int(ctx->cfg, "ha.priority", &prio, NULL);
    if (prio < 1)
        prio = 100; /* 未配置/非法 → 默认 */
    h->my_prio = (int)prio;
    if (gethostname(h->node_id, sizeof(h->node_id) - 1) != 0 ||
        !h->node_id[0])
        snprintf(h->node_id, sizeof(h->node_id), "node-%d", h->my_prio);
    h->node_id[sizeof(h->node_id) - 1] = '\0';
    /* 可选共享密钥：配置后心跳带 keyed MAC，避免任意主机伪造存活把本机钉在 STANDBY */
    {
        const char *sec = NULL;
        if (cfg_get_str(ctx->cfg, "ha.peer_secret", &sec, NULL) == NSBC_OK && sec)
            snprintf(h->secret, sizeof(h->secret), "%s", sec);
    }
    h->peer_prio = 100; /* 对端旧格式/未收到心跳时的默认 */

    /* === HA P1-4 健康门参数配置化 ===
     * ha_hc_create 支持传 cfg，用户覆盖的阈值填入；未覆盖的 ≤0 值走
     * ha_health.c apply_defaults（evlag 200/1000, cpu 80/95, rss 0=关）。
     * 之前一直传 NULL → 全部硬编码，现在真正读 cfg。 */
    {
        ha_hc_cfg_t hcc;
        memset(&hcc, 0, sizeof(hcc));
        long v = 0;
        cfg_get_int(ctx->cfg, "ha.health.evlag_warn_ms", &v, NULL);
        if (v > 0) hcc.evlag_warn_ms = (int)v;
        cfg_get_int(ctx->cfg, "ha.health.evlag_fail_ms", &v, NULL);
        if (v > 0) hcc.evlag_fail_ms = (int)v;
        cfg_get_int(ctx->cfg, "ha.health.cpu_warn_pct", &v, NULL);
        if (v > 0) hcc.cpu_warn_pct = (int)v;
        cfg_get_int(ctx->cfg, "ha.health.cpu_fail_pct", &v, NULL);
        if (v > 0) hcc.cpu_fail_pct = (int)v;
        cfg_get_int(ctx->cfg, "ha.health.rss_warn_mb", &v, NULL);
        if (v > 0) hcc.rss_warn_mb = (int)v;
        /* repl_lag_warn 已在 ha.replica.lag_warn 配置（replica transport 用） */
        if (ha_hc_create(&hcc, &h->hc) != NSBC_OK)
            h->hc = NULL; /* 健康门降级关闭，不影响心跳仲裁 */
        else if (h->hc) {
            llog(LOG_INFO, "ha",
                 "health gate cfg: cpu=%d/%d%% evlag=%d/%dms rss=%dMB repl_lag=%llu",
                 hcc.cpu_warn_pct, hcc.cpu_fail_pct,
                 hcc.evlag_warn_ms, hcc.evlag_fail_ms,
                 hcc.rss_warn_mb,
                 (unsigned long long)hcc.repl_lag_warn);
        }
    }

    h->role = HA_ROLE_STANDBY;

    h->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (h->fd < 0) {
        /* ha 已是 STATIC 模块：init 返回 NSBC_ERR 会走 main.c 致命路径
         * （shutdown_failed → 进程退出）。心跳链路是可用性增强而非
         * 必要条件——降级 solo-active（g_ha 保持 NULL，ha_role() 恒
         * ACTIVE），绝不因 HA 自身故障拖死整机。 */
        llog(LOG_WARN, "ha",
             "socket create failed errno=%d; degrade to solo-active", errno);
        if (h->hc)
            ha_hc_destroy(h->hc);
        free(h);
        return NSBC_OK;
    }
    long local_port = 5070;
    const char *peer = NULL;
    cfg_get_str(ctx->cfg, "ha.peer", &peer, NULL);

    /* === P2-9 UDP broadcast 自动发现 peer ===
     * 只有 ha.peer 未显式配置 + ha.enabled=true 才跑 discover。
     * 复用心跳 fd，SO_BROADCAST 开了发，select 等对端心跳回复。
     * 收到 → 自动填 h->peer + have_peer=1 + peer_prio/peer_node；
     * 超时没收到 → 继续下面的显式 peer 解析（如果用户没填就 have_peer=0 solo-active）。
     *
     * 零侵入设计: discover 失败完全不影响现有逻辑 — 心跳线程照跑，
     * 只是永远收不到对端心跳 → 仲裁层自然降级 solo-active。 */
    if (!peer || !*peer) {
        ha_broadcast_discover(h);
    }

    if (peer && *peer) {
        char host[128];
        snprintf(host, sizeof(host), "%s", peer);
        char *colon = strrchr(host, ':');
        long port = 5070;
        if (colon) {
            *colon = '\0';
            port = atol(colon + 1);
        }
        if (nsbc_sa_from(&h->peer, host, (uint16_t)port, AF_INET) ==
            NSBC_OK) {
            h->have_peer = 1;
            local_port = port; /* 对称心跳：双方同端口互发 */
        } else {
            llog(LOG_WARN, "ha", "bad ha.peer %s; running solo-active",
                 peer);
        }
    }
    if (h->have_peer)
        h->have_local_sa = (ha_local_addr_for_peer(&h->peer, &h->local_sa) == 0);
    /* 绑定固定本地端口，否则对端无法把心跳发到本 socket */
    struct sockaddr_in la;
    memset(&la, 0, sizeof(la));
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_ANY);
    la.sin_port = htons((uint16_t)local_port);
    if (bind(h->fd, (struct sockaddr *)&la, sizeof(la)) != 0) {
        /* 端口被占（常见：残留的旧 nsbcd 未退干净、或对端进程还在跑）。
         * 同上：降级 solo-active 而非致命退出——STANDBY 仲裁不可用时
         * 让本机无条件 ACTIVE，呼叫与 CDR 链路不受影响。 */
        llog(LOG_WARN, "ha",
             "bind udp/%ld failed errno=%d; degrade to solo-active",
             local_port, errno);
        close(h->fd);
        if (h->hc)
            ha_hc_destroy(h->hc);
        free(h);
        return NSBC_OK;
    }
    if (pthread_create(&h->thr, NULL, ha_main, h) != 0) {
        llog(LOG_WARN, "ha",
             "heartbeat thread create failed errno=%d; degrade to solo-active",
             errno);
        close(h->fd);
        if (h->hc)
            ha_hc_destroy(h->hc);
        free(h);
        return NSBC_OK;
    }
    g_ha = h;
    llog(LOG_NOTICE, "ha",
         "heartbeat enabled peer=%s hb=%ums failover=%ums prio=%d node=%s",
         h->have_peer ? peer : "-", h->hb_ms, h->failover_ms, h->my_prio,
         h->node_id);

    /* === HA P1 状态复制传输层 ===
     * 默认 ha.replica.enabled=false → transport 自己返回 NSBC_NOENT，不浪费资源。
     * 显式开启 + have_peer → 尝试创建。
     * 失败降级：transport 内部已兜底（listen/socket 失败→返回 NSBC_OK 让调用方继续）
     * 本层不再额外降级，保持心跳仲裁正常运行。
     *
     * P1-⑤ 自动联动：如果 ha.enabled=true + have_peer 但 replica.enabled 未显式配置
     * （cfg layer == CFG_L_DEFAULT），自动置 true —— HA 启了复制就默认也开，
     * 避免用户"启了 HA 但忘了开 replica 导致 failover 丢对话"的坑。 */
    {
        int rep_en = 0;
        cfg_layer_t rep_layer;
        cfg_get_bool(ctx->cfg, "ha.replica.enabled", &rep_en, &rep_layer);
        if (h->have_peer && rep_layer == CFG_L_DEFAULT && !rep_en) {
            rep_en = 1;
            llog(LOG_INFO, "ha",
                 "P1-5 auto-enable: ha.replica.enabled defaulted to true "
                 "(ha.enabled=true + have_peer, user not set)");
        }
        if (rep_en && h->have_peer) {
            long rep_port = 5071;
            long ring_cap = 8192;
            long payload_max = 4096;
            long lag_warn = 10000;
            long full_resync_interval = 0;
            cfg_get_int(ctx->cfg, "ha.replica.port", &rep_port, NULL);
            cfg_get_int(ctx->cfg, "ha.replica.ring_cap", &ring_cap, NULL);
            cfg_get_int(ctx->cfg, "ha.replica.payload_max", &payload_max, NULL);
            cfg_get_int(ctx->cfg, "ha.replica.lag_warn", &lag_warn, NULL);
            h->lag_warn = (uint64_t)(lag_warn > 0 ? lag_warn : 0); /* P3 OBS lag 报警阈值 */
            cfg_get_int(ctx->cfg, "ha.replica.full_resync_interval", &full_resync_interval, NULL);
            if (full_resync_interval < 0) full_resync_interval = 0;
            ha_repl_trans_cfg_t tcfg;
            memset(&tcfg, 0, sizeof(tcfg));
            tcfg.enabled = 1;
            tcfg.port = (uint16_t)rep_port;
            tcfg.ring_cap = (uint32_t)ring_cap;
            tcfg.payload_max = (uint32_t)payload_max;
            tcfg.lag_warn = (uint64_t)lag_warn;
            tcfg.full_resync_interval = (uint32_t)full_resync_interval;
            tcfg.is_active = (ha_role() == HA_ROLE_ACTIVE) ? 1 : 0;
            tcfg.have_peer = 1;
            tcfg.peer_addr = h->peer;
            int rc = ha_repl_trans_create(&tcfg, &g_repl_trans);
            if (rc == NSBC_OK && g_repl_trans) {
                /* transport 创建后立即同步当前真实仲裁角色（心跳线程可能已完成首轮仲裁为 ACTIVE），
                 * 保证 r->active 与发布/ingest 守卫一致 */
                ha_repl_trans_notify_role(g_repl_trans, ha_role());
            }
        }
    }

    /* === HA P1 BFD 亚秒探测（与 UDP 5070 心跳互补）===
     * 默认 ha.bfd.enabled=false → 跳过。显式开启 + have_peer → 创建独立 BFD Control socket。
     * ha_bfd 线程每收到 Control 调 ha_hc_peer_probe()，ha_health 仲裁层统一判定。
     *
     * P1-⑥ 自动联动：启用 BFD 但用户没显式配 failover_ms 时，自动调为
     *   bfd_window(=max(tx,rx)*detect_multiplier) + 500ms 兜底余量。
     *   否则 BFD 能在 600ms 判对端 Down 但 ha.c 仲裁层还要等 3s failover_ms ——
     *   BFD 白开。只在 failover_ms 是 schema 默认值时才覆盖（尊重用户显式配置）。 */
    {
        cfg_layer_t fo_layer;
        cfg_get_int(ctx->cfg, "ha.failover_ms", NULL, &fo_layer); /* 只拿 layer */

        int bfd_en = 0;
        cfg_get_bool(ctx->cfg, "ha.bfd.enabled", &bfd_en, NULL);
        if (bfd_en && h->have_peer) {
            long local_disc = 1;
            long tx_ms = 200, rx_ms = 200, mult = 3;
            cfg_get_int(ctx->cfg, "ha.bfd.local_discriminator", &local_disc, NULL);
            cfg_get_int(ctx->cfg, "ha.bfd.desired_min_tx_interval", &tx_ms, NULL);
            cfg_get_int(ctx->cfg, "ha.bfd.required_min_rx_interval", &rx_ms, NULL);
            cfg_get_int(ctx->cfg, "ha.bfd.detect_multiplier", &mult, NULL);
            /* 参数硬钳制：防 tx_ms=0/负数导致 CPU 忙转或 poll 负超时 join 死锁 */
            if (tx_ms < 50) tx_ms = 50;
            if (tx_ms > 3000) tx_ms = 3000;
            if (rx_ms < 50) rx_ms = 50;
            if (rx_ms > 3000) rx_ms = 3000;
            if (mult < 1) mult = 3;
            if (mult > 255) mult = 255;

            /* P1-⑥ 自动调 failover_ms（仅当用户没显式配） */
            if (fo_layer == CFG_L_DEFAULT) {
                long bfd_win = (tx_ms > rx_ms ? tx_ms : rx_ms) * mult;
                long new_fo = bfd_win + 500;   /* +500ms UDP 心跳兜底 */
                if (new_fo < 1000) new_fo = 1000;   /* 下限 1s，防 BFD 未建会话时误判 */
                if ((uint32_t)new_fo != h->failover_ms) {
                    llog(LOG_INFO, "ha",
                         "P1-6 auto-tune failover_ms: %ums → %ums "
                         "(BFD window=%lums + 500ms UDP safety; "
                         "user did not set ha.failover_ms)",
                         h->failover_ms, (uint32_t)new_fo,
                         (long)bfd_win);
                    h->failover_ms = (uint32_t)new_fo;
                }
            }

            ha_bfd_cfg_t bcfg;
            memset(&bcfg, 0, sizeof(bcfg));
            bcfg.enabled = 1;
            bcfg.local_discriminator = (uint32_t)local_disc;
            bcfg.desired_min_tx_interval = (uint32_t)tx_ms;
            bcfg.required_min_rx_interval = (uint32_t)rx_ms;
            bcfg.detect_multiplier = (uint8_t)mult;
            bcfg.have_peer = 1;
            bcfg.peer_addr = h->peer;
            /* BFD 走独立标准端口 3784，绝不复用 HA UDP 心跳端口（5070）互相污染 */
            if (bcfg.peer_addr.ss.ss_family == AF_INET)
                ((struct sockaddr_in *)&bcfg.peer_addr.ss)->sin_port = htons(3784);
            bcfg.hc = h->hc;     /* BFD 线程通过 ha_hc_peer_probe 更新健康门探测结果 */
            ha_bfd_create(&bcfg, &g_bfd);
        }
    }

    /* === P2 命令注册（MOD_L_FINAL 在 OAM L_NET_READY 之后，cmd_reg 已存在） === */
    {
        cmd_reg_t *reg = obs_control_get_cmd_reg();
        if (reg) {
            cmd_desc_t descs[] = {
                { "ha status",  "HA 综合状态（role/peer/replica/BFD/健康门/冻结）",
                  "ha", CMD_L1_MONITOR, cmd_ha_status, NULL },
                { "ha hitless_upgrade", "触发 Hitless Upgrade 滚动升级（ACTIVE→STANDBY，需 ha.hitless.enabled=true；加 'force' 绕过）",
                  "ha", CMD_L2_ADMIN, cmd_ha_hitless_upgrade, NULL },
                { "ha status-frozen", "HA FREEZE 状态（Hitless Upgrade 期间新呼是否被拒）",
                  "ha", CMD_L1_MONITOR, cmd_ha_freeze_status, NULL },
            };
            for (size_t i = 0; i < sizeof(descs)/sizeof(descs[0]); ++i) {
                int rc = cmd_register(reg, &descs[i]);
                if (rc != NSBC_OK)
                    llog(LOG_WARN, "ha", "cmd '%s' register rc=%d", descs[i].name, rc);
            }
            llog(LOG_NOTICE, "ha", "registered %zu ha commands",
                 sizeof(descs)/sizeof(descs[0]));
        }
    }

    return NSBC_OK;
}

static void ha_fini(struct nsbc_ctx *ctx)
{
    (void)ctx;
    ha_t *h = g_ha;
    if (h) {
        __atomic_store_n(&h->stop, 1, __ATOMIC_RELEASE);
        pthread_join(h->thr, NULL);
        close(h->fd);
        /* === HA P1 状态复制传输层 ===
         * 心跳线程已停（pthread_join 已返回），此时 destroy transport 安全 */
        if (g_repl_trans) {
            ha_repl_trans_destroy(g_repl_trans);
            g_repl_trans = NULL;
        }
        /* === HA P1 BFD === */
        if (g_bfd) {
            ha_bfd_destroy(g_bfd);
            g_bfd = NULL;
        }
        g_ha = NULL;
        if (h->hc)
            ha_hc_destroy(h->hc);
        free(h);
    }
    /* 清空订阅链与一次性状态，避免进程内二次初始化残留旧 ud */
    pthread_mutex_lock(&g_sub_lock);
    for (int i = 0; i < HA_REPL_APPLY_MAX; i++)
        g_repl_subs[i].active = 0;
    for (int i = 0; i < HA_ROLE_MAX; i++)
        g_role_subs[i].active = 0;
    for (int i = 0; i < HA_DRAIN_MAX; i++)
        g_drain_subs[i].active = 0;
    pthread_mutex_unlock(&g_sub_lock);
    __atomic_store_n(&g_frozen, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_frozen_until_ms, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hitless_in_progress, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_hitless_yield_requested, 0, __ATOMIC_RELEASE);
}

NSBC_MOD0_CAT(ha, 1, MOD_L_FINAL, 0, MOD_CAT_CORE, ha_init, ha_fini);

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
