/* 实时控制接口（REQ-OAM-004/005/007，P0）
 *
 * UNIX 域 stream socket（oam.control_sock，文件权限 0600：仅本机特权
 * 运维身份接入；TLS/令牌分级鉴权随 TCP 口与 Web 边车在 P1 补齐）。
 * 文本行命令，回车结束：
 *   help / version / stats / events [N] / show calls / show channels
 *   show registrations / uuid_dump <call-id>
 *   config.get <key> / config.set <k> <v> / config.validate <k> <v>
 *   config.export / config.snapshots / config.reload（别名 reload）
 *   config.rollback [snapshot-id]
 *   hangup <call-id> / quit
 * 三入口（CLI/REST/实时）共用同一命令核心，P0 在此提供只读子集（含
 * REQ-OAM-007/010 的 uuid_dump 双侧 Leg 诊断，L0；config.get 生效值查询、
 * config.validate dry-run、config.export 脱敏全量、config.snapshots
 * 快照列举，L0，敏感键 **** 脱敏）、hangup（L1，REQ-OAM-004，全程审计）、
 * config.set（L1，REQ-CFG-011，仅白名单非敏感键，审计不记值）、
 * config.rollback（L1，REQ-CFG-008/011，无参=最新份）与 config.reload
 * （L1，REQ-CFG-011，事务化热加载；黑名单键 need-restart 不静默忽略）
 * 均成败审计；其余高危命令（L1/L2）在 P1 走统一命令注册表+二次授权。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "app_ctx.h"
#include "b2bua.h"
#include "cdr.h"
#include "cfg.h"
#include "cmd_registry.h"
#include "dp_sleep.h"     /* REQ-AI-001: dp_sleep_app_reg → show apps */

/* ext_http 运行时管理命令组（定义在 ext_http_commands.c） */
void ext_http_commands_register(cmd_reg_t *reg);
#include "app_registry.h" /* REQ-AI-001: app_help / app_count */
#include "location_db.h"
#include "log.h"
#include "media_bridge.h"
#include "metric_reg.h"
#include "module.h"       /* Phase 5: show modules / show event_bus */
#include "event_bus.h"    /* Phase 5: show event_bus 内核状态 */
#include "media_codec.h"  /* Phase 5: show codecs registry */
#include "conference.h"   /* show conferences：会议室摘要 */
#include "cdr_wal.h"      /* Phase 6: show cdr_wal */
#include "endpoint_registry.h" /* Phase 审计: show endpoints */
#include "ai_backend_registry.h" /* Phase R-14: show ai_backends */
#include "obs.h"
#include "obs_sub.h"
#include "oam_internal.h"
#include "rating.h"
#include "reactor.h"
#include "cfg_sync.h"     /* P0: cfg_sync_after_reload — plain reload 后拉 DB 同步 */

#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define NSBC_VERSION "2.6.0"
/* CTL_BUF_MAX：UDS 命令行接收缓冲（堆上 calloc，非栈）。
 *  - 原 8192 只够 ~40 条费率的 JSON reload payload（每条 ~200B），
 *    真实规模 200+ 条会触发 "超长无换行丢弃" 静默失败。
 *  - 原 1MB 只够 ~90KB extensions.reload 完整表（900 entries）；
 *    90000 entries × 140B ≈ 12.6MB —— 一次 reload 命令撑爆 recv buf！
 *  - 临时提至 32MB 是懒方案（commit 76db7bb），真正正解：reload 命令
 *    从 obs_control 行协议迁到 data_cmd.sock 二进制帧 + 分片。
 *  - 现在 reload 命令已全迁走（extensions/gateways/trunks/dprules/profiles/
 *    queues/ivr/security_blacklist/ha/route_groups/accounts/rates/rate_plans/
 *    rate_plan_entries），obs_control 只承载小命令（show/stats/hangup/
 *    config.* / uuid_dump / exec_cmd / security.ban.* / originate / status 等）。
 *  - 256KB 对这些命令绰绰有余；32MB 堆太重回退。 */
#define CTL_BUF_MAX (256 * 1024)
#define CTL_INIT_BUF_CAP 8192          /* P2-1：接收缓冲初始容量（按需翻倍至 CTL_BUF_MAX） */
#define CTL_MAX_CLIENTS 32             /* P2-1：控制连接并发数上限 */
#define CTL_OAM_WORKERS 4              /* P0-1：慢命令固定 worker 线程数 */
#define CTL_OAM_QCAP 128               /* P0-1：全局慢命令队列上限 */
#define CTL_PEND_MAX 32                /* P0-1：单连接排队命令上限 */
#define CTL_SLOW_OUT_CAP (1024 * 1024) /* 慢命令 worker 结果捕获缓冲（1MB） */
#define CTL_OUT_MAX (256 * 1024)
/* uuid_dump：两 Leg × (offer+answer)，WebRTC/视频 SDP 单段可达 8KB，
 * 满载 2×2×8KB=32KB，16KB 会在视频通话上触发 ERR dump failed。 */
#define CTL_DUMP_MAX (64 * 1024)

typedef struct ctl_pend {
    char *line;
    struct ctl_pend *next;
} ctl_pend_t;

typedef struct ctl_conn {
    int fd;
    char *buf;                 /* P2-1：按需分配的接收缓冲（accept 时 malloc 8KB） */
    size_t n;                  /* buf 中未消费字节数 */
    size_t cap;                /* buf 当前容量（<= CTL_BUF_MAX） */
    unsigned sub_topics;   /* 订阅的 topic 位图（1<<obs_topic_t）；0=无订阅 */

    /* oam_exec_line 捕获输出：capture=1 时 ctl_write 写 cap_buf 而不走 socket，
     * no_prompt=1 时 dispatch 末尾不追加 nsbc> 提示符（捕获模式绝不入 obs_sub_hub） */
    int capture;
    char *cap_buf;
    size_t cap_cap;
    size_t cap_used;
    int no_prompt;
    int exec_rc;               /* oam_exec_line 返回的执行 rc */

    /* 以下字段仅在 reactor owner（ctx->re 线程）访问（捕获态 TLS 连接除外） */
    int slow_busy;             /* 本连接有 1 个慢命令正在 OAM worker 执行 */
    ctl_pend_t *pend_head;     /* 慢命令期间到达的后续命令（严格 FIFO） */
    ctl_pend_t *pend_tail;
    int pend_count;
    struct ctl_conn *next;     /* g_active_conns 链表指针 */
    uint64_t conn_seq;         /* accept 时单调分配，配合 fd 防复用串响应 */
} ctl_conn_t;

static int g_lfd = -1;
static char g_path[108];
static nsbc_ctx_t *g_ctx;
static cmd_reg_t *g_cmd_reg;  /* CCMD 统一注册表 */
static obs_sub_hub_t *g_sub_hub;  /* 订阅推送 hub（events/cdr/log/metrics） */

/* P0-1 慢命令 worker 池与完成唤醒（worker 绝不持有或访问真实 ctl_conn_t *c） */
static int g_wake_fd = -1;                 /* eventfd，reactor_add 到 ctx->re 唤醒收结果 */
static int g_ctl_clients;                  /* 控制连接计数（仅 reactor owner 线程访问） */
static ctl_conn_t *g_active_conns;         /* 活跃控制连接链表（仅 reactor owner 增删） */
static uint64_t g_conn_seq;                /* 连接序号单调源（仅 reactor 线程递增） */

typedef struct ctl_done {
    int fd;                      /* 完成结果回写时与 conn_seq 双重校验，不 close */
    uint64_t conn_seq;
    char *text;                  /* oam_exec_line 产出的纯文本（不含 nsbc> 提示符） */
    char fallback[32];           /* text 内嵌应急缓冲：等于该数组地址时不可 free(text) */
    struct ctl_done *next;
} ctl_done_t;

typedef struct ctl_ojob {
    int fd;                      /* 整数标识用，worker 绝不 close 此 fd */
    uint64_t conn_seq;
    char *line;                  /* 命令行深拷贝（worker 负责 free） */
    ctl_done_t *done_pre;        /* 投递时预分配的完成节点，保证 worker 不再因 OOM 丢完成通知 */
    struct ctl_ojob *next;
} ctl_ojob_t;

static pthread_mutex_t g_owq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_owq_cv   = PTHREAD_COND_INITIALIZER;
static ctl_ojob_t     *g_owq_head = NULL;
static ctl_ojob_t     *g_owq_tail = NULL;
static int             g_owq_len  = 0;
static int             g_owq_stop = 0;
static pthread_t       g_ow_threads[CTL_OAM_WORKERS];
static int             g_ow_started[CTL_OAM_WORKERS];
static int             g_ow_pool_up;

static pthread_mutex_t g_done_lock = PTHREAD_MUTEX_INITIALIZER;
static ctl_done_t     *g_done_head = NULL;

/* OAM 配置/模块变更管理互斥锁（递归锁，防嵌套 reload / config 操作同线程自死锁）。
 * 仅在慢命令 worker / data_cmd worker 等非 reactor 上下文持有。 */
static pthread_mutex_t g_admin_mtx;
static pthread_once_t  g_admin_once = PTHREAD_ONCE_INIT;

static void init_admin_mtx(void)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&g_admin_mtx, &attr);
    pthread_mutexattr_destroy(&attr);
}

void obs_control_admin_lock(void)
{
    pthread_once(&g_admin_once, init_admin_mtx);
    pthread_mutex_lock(&g_admin_mtx);
}

void obs_control_admin_unlock(void)
{
    pthread_mutex_unlock(&g_admin_mtx);
}

/* obs_sub send 适配：conn = (ctl_conn_t*)，从 c->fd 非阻塞 send（MSG_DONTWAIT）。
 * 返回实际写入字节数（>=0，0=EAGAIN/EINTR 未写入，帧与偏移留在环里等下次续发）；
 * 返回 <0 表示连接硬错误，由 hub 自动摘除订阅者。部分写绝不重发已写前缀。 */
static ssize_t obs_control_sub_send(void *conn, const void *data, size_t len)
{
    ctl_conn_t *c = (ctl_conn_t *)conn;
    if (c == NULL || c->fd < 0) return -1;
    ssize_t w = send(c->fd, data, len, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (w < 0) {
        if (errno == EINTR)
            return 0;
        /* EAGAIN/EWOULDBLOCK: kernel buffer 满了 → 剩余字节留环 → 加 EPOLLOUT */
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (g_ctx && g_ctx->re)
                reactor_mod(g_ctx->re, c->fd, EPOLLIN | EPOLLOUT);
            return 0;
        }
        return -1; /* EPIPE / ECONNRESET 等硬错误 */
    }
    if ((size_t)w < len) {
        /* 部分写：已写 w 字节由 hub 推进偏移，剩余挂 EPOLLOUT 后续写 */
        if (g_ctx && g_ctx->re)
            reactor_mod(g_ctx->re, c->fd, EPOLLIN | EPOLLOUT);
    }
    return w;
}

/* 命令回复写入（RESPONSE，非订阅推送）：
 * - MSG_DONTWAIT：fd 本身是 SOCK_NONBLOCK 的，但显式加位防任何 block 路径
 * - ECONNRESET/EPIPE：客户端已 close（正常断连/超时取消），标记 fd=-1 让
 *   dispatch 末尾的 nsbc> prompt 也静默跳过，由 on_conn_event EPOLLIN 分支
 *   下次 recv EOF 时统一释放——不在这里 free，避免 dispatch 返回后 UAF
 * - EAGAIN：UDS kernel buffer 满（极罕见，UDS 默认 >=128KB），直接 return
 *   丢帧（命令回复场景不持久保留帧，不像订阅推送有 ring）
 * - 其他错误：打 WARN 日志方便排查 */
static void ctl_write(ctl_conn_t *c, const char *p, size_t n)
{
    /* 捕获模式：追加到调用方固定缓冲（clamp 到 cap_cap - 1），不走 socket */
    if (c && c->capture) {
        if (c->cap_buf && c->cap_cap > 0 && p && n > 0 &&
            c->cap_used < c->cap_cap - 1) {
            size_t avail = c->cap_cap - 1 - c->cap_used;
            size_t cp = (n < avail) ? n : avail;
            memcpy(c->cap_buf + c->cap_used, p, cp);
            c->cap_used += cp;
        }
        return;
    }
    if (!c || c->fd < 0) return;
    while (n) {
        ssize_t w = send(c->fd, p, n, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w > 0) {
            p += w;
            n -= (size_t)w;
            continue;
        }
        if (errno == ECONNRESET || errno == EPIPE) {
            /* 客户端已关闭（常见于 Rust 端 HTTP handler 超时主动 cancel）
             * 回复在 kernel buffer 还剩的部分也送不出去了，静默标记 fd=-1 */
            llog(LOG_INFO, "oam",
                 "ctl_write fd=%d peer closed (errno=%d) — reply dropped (client cancelled/timeout)",
                 c->fd, errno);
            c->fd = -1;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            /* 理论上 SOCK_NONBLOCK fd 不会走到这里；UDS EAGAIN 极罕见
             * 命令回复场景不像订阅推送有持久 ring，直接丢 */
            llog(LOG_DEBUG, "oam",
                 "ctl_write fd=%d EAGAIN — %zu bytes dropped", c->fd, n);
        } else {
            llog(LOG_WARN, "oam",
                 "ctl_write fd=%d send failed errno=%d (%s) — %zu bytes dropped",
                 c->fd, errno, strerror(errno), n);
        }
        return;
    }
}

/* ctl_vprintf — 命令回复统一格式化：小输出走栈缓冲，超长输出按需堆分配。
 *
 * 原实现固定 char out[4096] + vsnprintf，超过 4095 字节静默截断；命令侧却
 * 认为"已完整回复"。ai-get-rx 就是被这条截断路径坑掉：单次回复
 * "OK rx_bytes=4096 call=<id>\nb64:<5464字符>" 被截到 4095 → 客户端只收到
 * 3027 字节（少了 1069 字节，奇数）→ PCM16 采样边界整体错 1 字节 →
 * 送 ASR 的音频变噪声。此处改为按需堆分配，彻底消除静默截断。 */
static int ctl_vprintf(ctl_conn_t *c, const char *fmt, va_list ap)
{
    char out[4096];
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(out, sizeof(out), fmt, ap2);
    va_end(ap2);
    if (n < 0) return n;
    if ((size_t)n < sizeof(out)) {
        ctl_write(c, out, (size_t)n);
        return n;
    }
    char *big = (char *)malloc((size_t)n + 1);
    if (!big) {
        /* 堆分配失败才退化为截断，且必须留痕（不再静默） */
        llog(LOG_WARN, "oam",
             "ctl_vprintf nomem need=%d — reply truncated to %zu bytes",
             n, sizeof(out) - 1);
        ctl_write(c, out, sizeof(out) - 1);
        return (int)(sizeof(out) - 1);
    }
    int m = vsnprintf(big, (size_t)n + 1, fmt, ap);
    if (m > 0) ctl_write(c, big, (size_t)m);
    free(big);
    return m;
}

static void ctl_printf(ctl_conn_t *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    (void)ctl_vprintf(c, fmt, ap);
    va_end(ap);
}

/* 命令提示符统一输出点：no_prompt（oam_exec_line 捕获）时不输出 nsbc> */
static void ctl_prompt(ctl_conn_t *c)
{
    if (c && !c->no_prompt)
        ctl_printf(c, "nsbc> ");
}

/* cmd_ctx_t.io_printf 适配器（cmd_registry 要求 int 返回；ctl_printf 返回 void） */
static int ctl_io_printf(void *ud, const char *fmt, ...)
{
    ctl_conn_t *c = (ctl_conn_t *)ud;
    va_list ap;
    va_start(ap, fmt);
    int n = ctl_vprintf(c, fmt, ap);
    va_end(ap);
    return n;
}

static void ctl_help(ctl_conn_t *c)
{
    ctl_printf(c,
        "commands:\n"
        "  help                 this help\n"
        "  version              core version\n"
        "  stats                prometheus exposition snapshot\n"
        "  events [N]           last N events (default 20)\n"
        "  show calls           active/total/failed calls\n"
        "  show channels        per-call list (A/B leg Call-ID and state)\n"
        "  show registrations   current binding count\n"
        "  show apps            registered dialplan applications (answer/ai/bridge/...)\n"
        "  show rates           billing rate table (L0)\n"
        "  show balances        account balances (L0)\n"
        "  show resv            active reservations (L4v2 tick debug, L0)\n"
        "  show transcode       active media bridge sessions (L0)\n"
        "  show conferences     conference rooms and member counts (L0)\n"
        "  rate.reload <json>   full rate table swap from DB (L1, audited)\n"
        "  rate.upsert <json>   single rate entry upsert (L1, audited)\n"
        "  rate.delete <prefix> remove one rate entry (L1, audited)\n"
        "  account.open <key> <balance_uc> <credit_limit_uc> (L1, audited)\n"
        "  account.topup <key> <delta_uc>  top up balance (L1, audited)\n"
        "  accounts.reload <json>  DB accounts full upsert (L1, audited)\n"
        "  uuid_dump <call-id>  per-leg diagnostic dump (L0)\n"
        "  cdr.recent [N]       last N finished CDRs from in-memory ring (default 500, L0)\n"
        "  cdr.flush            flush pending CDR ring to persist/spool (L1, audited)\n"
        "  show codecs          registered audio/video codec table (L0)\n"
        "  show cdr             cdr sink aggregate counters (L0)\n"
        "  log dump [N]         last N log lines from ring buffer (default 200)\n"
        "  log stats            dropped/written counter (debug)\n"
        "  config.get <key>     effective config value (L0, secrets ****)\n"
        "  config.set <k> <v>   hot runtime key set (L1, audited)\n"
        "  config.validate <k> <v>  dry-run value check (L0)\n"
        "  config.export        full redacted effective snapshot (L0)\n"
        "  config.snapshots     list rollback snapshots, newest first (L0)\n"
        "  config.rollback [id] rollback to newest|given snapshot (L1, audited)\n"
        "  config.reload        transactional hot-reload (L1, audited)\n"
        "  hangup <call-id>     force-terminate a call by Call-ID (L1, audited)\n"
        "  reload               alias of config.reload\n"
        "  sub <topics>         订阅实时推送（events/cdr/log/metrics，逗号分隔；如 sub events,cdr）\n"
        "  unsub <topics>       取消订阅（无参取消全部）\n"
        "  sub.stat             查看本连接订阅状态\n"
        "  quit                 close session\n");
    /* 注册表命令（call_commands / reload_commands 启动装配）追加列出 */
    if (g_cmd_reg) {
        /* UDS 控制通道走 root-only socket (0600)，等价 L2 admin 信任边界 */
        cmd_ctx_t ctx = { NULL, 2, 1, ctl_io_printf, c };
        ctl_printf(c, "registry commands:\n");
        cmd_help(g_cmd_reg, &ctx, NULL);
    }
}

static void cmd_stats(ctl_conn_t *c)
{
    char *body = malloc(CTL_OUT_MAX);
    if (!body) {
        ctl_printf(c, "ERR oom\n");
        return;
    }
    int n = metric_render_all(body, CTL_OUT_MAX);
    ctl_write(c, body, (size_t)n);
    free(body);
}

static void cmd_events(ctl_conn_t *c, const char *arg)
{
    int max = 20;
    if (arg && *arg)
        max = atoi(arg);
    if (max <= 0 || max > 500)
        max = 500;
    char *body = malloc((size_t)max * 600 + 16);
    if (!body) {
        ctl_printf(c, "ERR oom\n");
        return;
    }
    int n = obs_events_tail(body, (size_t)max * 600 + 16, max);
    if (n > 0)
        ctl_write(c, body, (size_t)n);
    else
        ctl_printf(c, "(no events)\n");
    free(body);
}

/* Call-ID 白名单（REQ-OAM-004 入校）：非空、长度 1..DLG_CALLID_MAX-1、
 * 仅可见 ASCII（0x21-0x7e）。拒绝空格/控制字符——参数既进审计日志
 * 又拼进响应文本，必须杜绝注入与帧歧义。 */
static int valid_callid(const char *s)
{
    if (!s)
        return 0;
    size_t n = strlen(s);
    if (n == 0 || n >= DLG_CALLID_MAX)
        return 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < 0x21 || ch > 0x7e)
            return 0;
    }
    return 1;
}

/* hangup <call-id>（REQ-OAM-004，L1）：同步强制挂断，成败均审计
 * （REQ-OAM-007 参数快照）。命令行身份与细粒度鉴权在 P1 命令注册表补齐。 */
static void cmd_hangup(ctl_conn_t *c, const char *arg)
{
    if (!valid_callid(arg)) {
        ctl_printf(c, "ERR invalid call-id\n");
        log_audit("oam", "control-hangup",
                  "rejected: invalid call-id arg");
        return;
    }
    b2b_core_t *b = (b2b_core_t *)g_ctx->b2b;
    int rc = b ? b2b_terminate_callid(b, arg, strlen(arg), 487)
               : NSBC_NOENT;
    if (rc == NSBC_OK) {
        ctl_printf(c, "OK hungup %s\n", arg);
        log_audit("oam", "control-hangup", "call-id=%s result=ok", arg);
    } else if (rc == NSBC_NOENT) {
        ctl_printf(c, "ERR notfound\n");
        log_audit("oam", "control-hangup",
                  "call-id=%s result=notfound", arg);
    } else {
        ctl_printf(c, "ERR hangup failed\n");
        log_audit("oam", "control-hangup",
                  "call-id=%s result=err rc=%d", arg, rc);
    }
}

/* ---- show rates/balances/transcode 的迭代回调 ---- */

/* 极简 JSON 字符串查找：在 json[0..len) 中找 "key":"..." 的值，
 * 拷贝到 out（out[0]='\0' 表示未找到）。返回 1 找到，0 未找到/格式错。
 * 处理转义字符 \"。 */
static int json_str_get(const char *json, size_t len, const char *key,
                        char *out, size_t out_sz)
{
    size_t klen = strlen(key);
    const char *p = json;
    const char *end = json + len;

    /* 长度守卫：len < klen + 4 时 end-klen-3 会 wrap（size_t 无符号） */
    if (len < klen + 4) { out[0] = '\0'; return 0; }

    while (p < end - klen - 3) {
        if (*p == '"' && memcmp(p + 1, key, klen) == 0 && p[klen + 1] == '"') {
            /* 找冒号（允许空格） */
            p += klen + 2;
            while (p < end && (*p == ' ' || *p == ':')) ++p;
            if (*p != '"') return 0;
            ++p; /* 跳过值起始引号 */
            /* 收集值字符串 */
            size_t n = 0;
            while (p < end && *p != '"' && n < out_sz - 1) {
                if (*p == '\\' && p + 1 < end) {
                    char c = *(p + 1);
                    if (c == '"' || c == '\\' || c == '/') { out[n++] = c; p += 2; continue; }
                    if (c == 'n') { out[n++] = '\n'; p += 2; continue; }
                    if (c == 't') { out[n++] = '\t'; p += 2; continue; }
                    if (c == 'r') { out[n++] = '\r'; p += 2; continue; }
                    /* \uXXXX：简化跳过 */
                    if (c == 'u') { p += 6; continue; }
                }
                out[n++] = *p++;
            }
            out[n] = '\0';
            return 1;
        }
        ++p;
    }
    out[0] = '\0';
    return 0;
}

/* 极简 JSON 数字查找：返回 1 找到，0 未找到。 */
static int json_i64_get(const char *json, size_t len, const char *key, int64_t *out)
{
    size_t klen = strlen(key);
    const char *p = json;
    const char *end = json + len;

    if (len < klen + 4) { *out = 0; return 0; }

    while (p < end - klen - 3) {
        if (*p == '"' && memcmp(p + 1, key, klen) == 0 && p[klen + 1] == '"') {
            p += klen + 2;
            while (p < end && (*p == ' ' || *p == ':')) ++p;
            if (*p != '-' && (*p < '0' || *p > '9')) return 0;
            *out = strtoll(p, NULL, 10);
            return 1;
        }
        ++p;
    }
    *out = 0;
    return 0;
}

/* 极简 JSON bool 查找：返回 1 找到，0 未找到。 */
static int json_bool_get(const char *json, size_t len, const char *key, int *out)
{
    size_t klen = strlen(key);
    const char *p = json;
    const char *end = json + len;

    if (len < klen + 4) { *out = 0; return 0; }

    while (p < end - klen - 3) {
        if (*p == '"' && memcmp(p + 1, key, klen) == 0 && p[klen + 1] == '"') {
            p += klen + 2;
            while (p < end && (*p == ' ' || *p == ':')) ++p;
            if (end - p >= 4 && strncmp(p, "true", 4) == 0) { *out = 1; return 1; }
            if (end - p >= 5 && strncmp(p, "false", 5) == 0) { *out = 0; return 1; }
            return 0;
        }
        ++p;
    }
    *out = 0;
    return 0;
}

/* 解析单个 JSON 对象到 rate_entry_t。返回 0 成功，-1 格式错。 */
static int json_rate_entry(const char *json, size_t len, rate_entry_t *r)
{
    char buf[256];

    if (json_str_get(json, len, "prefix", buf, sizeof(buf)) != 1) return -1;
    if (strlen(buf) >= sizeof(r->prefix)) return -1;
    snprintf(r->prefix, sizeof(r->prefix), "%s", buf);

    if (json_str_get(json, len, "name", buf, sizeof(buf)) == 1)
        snprintf(r->name, sizeof(r->name), "%s", buf);

    json_i64_get(json, len, "unit_price_uc",    &r->unit_price_uc);
    json_i64_get(json, len, "price_per_min_uc", &r->price_per_min_uc);
    json_i64_get(json, len, "rate_plan_id",     &r->rate_plan_id);
    json_i64_get(json, len, "connect_fee_uc",   &r->connect_fee_uc);
    {
        /* int 字段经 int64_t 中转（json_i64_get 出参类型） */
        int64_t iv = 0;
        json_i64_get(json, len, "bill_inc_s", &iv);  r->bill_inc_s = (int)iv;
        iv = 0; json_i64_get(json, len, "min_bill_s", &iv);  r->min_bill_s = (int)iv;
        iv = 0; json_i64_get(json, len, "initial_s", &iv);  r->initial_s = (int)iv;
    }
    json_bool_get(json, len, "enabled",         &r->enabled);

    /* bill_inc_s 只允许 6 / 60（P0 步长口径）；历史值兜底不改 */
    if (r->bill_inc_s <= 0) r->bill_inc_s = 60;

    return 0;
}

static int rate_show_cb(const rate_entry_t *r, void *ud)
{
    ctl_conn_t *c = (ctl_conn_t *)ud;
    if (!c || !r) return NSBC_INVAL;
    ctl_printf(c,
        "rate prefix=%s plan_id=%lld trunk_id=%lld price_per_min_uc=%lld "
        "connect_fee_uc=%lld bill_inc_s=%d min_bill_s=%d tier=[%lld-%lld] "
        "time=%s~%s weekdays=%s prec=%d enabled=%d name=%s\n",
        r->prefix,
        (long long)r->rate_plan_id, (long long)r->trunk_id,
        (long long)r->price_per_min_uc, (long long)r->connect_fee_uc,
        r->bill_inc_s, r->min_bill_s,
        (long long)r->tier_min_sec, (long long)r->tier_max_sec,
        r->time_from, r->time_to, r->weekdays, r->precedence,
        r->enabled, r->name);
    return NSBC_OK;
}

static int acct_show_cb(const char *key, int64_t balance,
                        int64_t reserved, int64_t credit_limit, void *ud)
{
    ctl_conn_t *c = (ctl_conn_t *)ud;
    if (!c || !key) return NSBC_INVAL;
    ctl_printf(c,
        "account key=%s balance_uc=%lld reserved_uc=%lld credit_limit_uc=%lld\n",
        key, (long long)balance, (long long)reserved, (long long)credit_limit);
    return NSBC_OK;
}

/* show resv 回调 — 活跃 reservation 实时观察 */
static int resv_show_cb(int used, uint64_t resv_id,
                        const char *call_id, const char *account_key,
                        int64_t billsec, int64_t reserved_uc,
                        const char *called, int64_t trunk_id,
                        void *ud)
{
    ctl_conn_t *c = (ctl_conn_t *)ud;
    if (!c) return NSBC_INVAL;
    ctl_printf(c,
        "resv id=%llu call=%s acct=%s billsec=%lld reserved_uc=%lld (~%.2f yuan) called=%s trunk_id=%lld\n",
        (unsigned long long)resv_id,
        call_id ? call_id : "-",
        account_key ? account_key : "-",
        (long long)billsec, (long long)reserved_uc,
        (double)reserved_uc / 1000000.0,
        called ? called : "-",
        (long long)trunk_id);
    (void)used;
    return NSBC_OK;
}

static int bridge_show_cb(void *call_key, mb_mode_t mode,
                          uint16_t a_rtp, uint16_t b_rtp,
                          uint64_t pkts, uint64_t drops, void *ud)
{
    /* 结构体 ud：ctl_conn_t* + int idx */
    struct { ctl_conn_t *c; int idx; } *s = ud;
    const char *mode_s;
    if (!s || !s->c) return NSBC_INVAL;
    switch (mode) {
        case MB_BYPASS:    mode_s = "bypass"; break;
        case MB_RELAY:     mode_s = "relay"; break;
        case MB_TRANSCODE: mode_s = "transcode"; break;
        default:           mode_s = "?"; break;
    }
    ctl_printf(s->c,
        "bridge idx=%d call_key=%p mode=%s a_rtp=%u b_rtp=%u pkts=%llu drops=%llu\n",
        s->idx++, call_key, mode_s, a_rtp, b_rtp,
        (unsigned long long)pkts, (unsigned long long)drops);
    return NSBC_OK;
}

/* show registrations 每一行格式化回调：
 *   reg aor=1000@nsbc.local contact=sip:xxx.invalid... expires_sec=3580
 * expires_sec = expire_ms(绝对到期 monotonic) - now_ms(当前 monotonic)，剩余有效秒。 */
int cmd_reg_line_cb(const loc_binding_t *b, void *ud)
{
    typedef struct { char *out; size_t cap; size_t pos; } reg_ud_t;
    reg_ud_t *u = (reg_ud_t *)ud;
    char tmp[LOC_AOR_MAX]; /* 提前声明，避免 GCC 12 dangling-pointer 警告 */
    if (!u || !b) return 1; /* stop */
    if (u->pos + 256 >= u->cap) return 1; /* 缓冲满，截断 */
    /* 提取 AOR 里的纯号码（去掉 @domain） */
    const char *user = b->aor;
    const char *at = strchr(b->aor, '@');
    if (at) {
        size_t ul = at - b->aor;
        if (ul >= sizeof(tmp)) ul = sizeof(tmp) - 1;
        memcpy(tmp, b->aor, ul); tmp[ul] = '\0';
        user = tmp;
    }
    /* 剩余有效秒 */
    int64_t rem = b->expire_ms ? (int64_t)(b->expire_ms - nsbc_now_ms()) / 1000 : 0;
    int64_t alive = 3600 - rem; /* 默认 expires=3600s → 已注册时长 */
    if (alive < 0) alive = 0;
    int64_t q = b->q;
    if (u->pos >= u->cap) return 1;
    size_t rem_cap = u->cap - u->pos;
    int wn = snprintf(u->out + u->pos, rem_cap,
                      "reg aor=%s user=%s contact=%s expires_sec=%lld alive_sec=%lld q=%lld"
                      " nat=%d transport=%s received_ip=%s received_port=%u pub_contact=%s\n",
                      b->aor, user, b->contact,
                      (long long)rem, (long long)alive, (long long)q,
                      /* REQ-NAT-001：NAT 元数据，拆分 ip/port 独立 kv 便于 Rust split_whitespace 解析 */
                      b->nat_detected,
                      b->transport_proto == 4 ? "ws" :
                      b->transport_proto == 5 ? "wss" :
                      b->transport_proto == 3 ? "tls" :
                      b->transport_proto == 2 ? "tcp" : "udp",
                      b->received_ip[0] ? b->received_ip : "-",
                      (unsigned)b->received_port,
                      b->public_contact[0] ? b->public_contact : b->contact);
    if (wn < 0 || (size_t)wn >= rem_cap) {
        /* 截断时回退本行并停止迭代，防止 u->pos 超出容量引发后续下溢 */
        u->out[u->pos] = '\0';
        return 1;
    }
    u->pos += (size_t)wn;
    return 0; /* continue */
}

/* show channels（REQ-OAM-007，L0 只读）：每呼叫一行快照+尾行汇总。 */
static void cmd_show_channels(ctl_conn_t *c)
{
    char *body = malloc(CTL_OUT_MAX);
    if (!body) {
        ctl_printf(c, "ERR oom\n");
        return;
    }
    b2b_core_t *b = (b2b_core_t *)g_ctx->b2b;
    if (!b) {
        /* 核心装配未就绪：返回空清单而非错误（与 show calls 计数同口径） */
        ctl_printf(c, "channels=0 truncated=0\n");
        free(body);
        return;
    }
    int n = b2b_list_calls(b, body, CTL_OUT_MAX);
    if (n == NSBC_OK)
        ctl_write(c, body, strlen(body));
    else
        ctl_printf(c, "ERR channels failed\n");
    free(body);
}

/* cdr.recent [N]（REQ-OBS-006 P1，L0 只读）：拉取核心侧最近 N 条已完成 CDR。
 * mod/billing.c 在模块 init 时把 cdr_sink 接到 ctx->cdr_ud；此处强转拿到 sink，
 * 调 cdr_sink_recent() 从内存环（ring）倒序格式化成 Web 侧 parse_cdr_line
 * 能直接解析的帧。环头不挪动（只读），flush 另有独立命令/周期任务。 */
#define CDR_RECENT_MAX 500
static void cmd_cdr_recent(ctl_conn_t *c, char *arg)
{
    int limit = CDR_RECENT_MAX;
    if (arg && *arg) {
        int v = atoi(arg);
        if (v > 0 && v <= CDR_RECENT_MAX)
            limit = v;
    }

    char *body = malloc(CTL_OUT_MAX);
    if (!body) {
        ctl_printf(c, "ERR oom\n");
        return;
    }

    /* ctx->cdr_ud 是 billing 模块塞进来的 cdr_sink_t*；模块未加载则 NULL */
    cdr_sink_t *sink = (cdr_sink_t *)(g_ctx ? g_ctx->cdr_ud : NULL);
    cdr_sink_recent(sink, limit, body, CTL_OUT_MAX);
    ctl_write(c, body, strlen(body));
    free(body);
}

/* cdr.flush（REQ-PBX-CDR-001，L1，审计）：手动触发一次 cdr_sink_flush，
 * 把 ring 里的待持久化 CDR 推给 persist_batch / spool。ring_head 不变
 * 就是空（原子幂等）；flush 本身已加锁，与 emit 并发安全。 */
static void cmd_cdr_flush(ctl_conn_t *c)
{
    cdr_sink_t *sink = (cdr_sink_t *)(g_ctx ? g_ctx->cdr_ud : NULL);
    if (sink == NULL) {
        ctl_printf(c, "ERR cdr sink not initialized\n");
        log_audit("oam", "control-cdr-flush", "result=not-initialized");
        return;
    }
    int rc = cdr_sink_flush(sink);
    if (rc > 0) {
        ctl_printf(c, "OK flushed %d cdrs\n", rc);
        log_audit("oam", "control-cdr-flush", "result=ok n=%d", rc);
    } else if (rc == 0) {
        ctl_printf(c, "OK ring empty, nothing to flush\n");
        log_audit("oam", "control-cdr-flush", "result=empty");
    } else {
        ctl_printf(c, "ERR flush failed rc=%d\n", rc);
        log_audit("oam", "control-cdr-flush", "result=err rc=%d", rc);
    }
}

/* show cdr（REQ-PBX-CDR-001，L0 只读）：聚合统计。 */
static void cmd_show_cdr(ctl_conn_t *c)
{
    cdr_sink_t *sink = (cdr_sink_t *)(g_ctx ? g_ctx->cdr_ud : NULL);
    if (sink == NULL) {
        ctl_printf(c, "cdr=off\n");
        return;
    }
    ctl_printf(c,
        "cdr ring=%d open=%d emitted=%llu persisted=%llu spooled=%llu dropped=%llu\n",
        cdr_sink_pending_count(sink),  /* ring 内 recent 条数（flush 不清 ring，poller 兜底用）*/
        cdr_sink_open_count(sink),
        (unsigned long long)cdr_sink_total_emitted(sink),
        (unsigned long long)cdr_sink_total_persisted(sink),
        (unsigned long long)cdr_sink_total_spooled(sink),
        (unsigned long long)cdr_sink_total_dropped(sink));
}

/* uuid_dump <call-id>（REQ-OAM-007/010，L0 只读）：双侧 Leg 诊断视图。
 * 不审计（只读命令，与 show/stats 同口径）；参数仍走白名单防帧注入。 */
static void cmd_uuid_dump(ctl_conn_t *c, const char *arg)
{
    if (!valid_callid(arg)) {
        ctl_printf(c, "ERR invalid call-id\n");
        return;
    }
    char *body = malloc(CTL_DUMP_MAX);
    if (!body) {
        ctl_printf(c, "ERR oom\n");
        return;
    }
    b2b_core_t *b = (b2b_core_t *)g_ctx->b2b;
    int rc = b ? b2b_dump_call(b, arg, strlen(arg), body, CTL_DUMP_MAX)
               : NSBC_NOENT;
    if (rc == NSBC_OK) {
        ctl_write(c, body, strlen(body));
    } else if (rc == NSBC_NOENT) {
        ctl_printf(c, "ERR notfound\n");
    } else if (rc == NSBC_INVAL) {
        ctl_printf(c, "ERR invalid call-id\n");
    } else {
        ctl_printf(c, "ERR dump failed\n");
    }
    free(body);
}

/* 配置键白名单（REQ-CFG-011 入校）：长度 1..127，字符集 [A-Za-z0-9._-]，
 * 不以点起/止、不含 ".."。键既进响应帧又用于层查找，必须杜绝空白/控制
 * 字符造成的帧注入。 */
static int valid_cfg_key(const char *s)
{
    if (!s)
        return 0;
    size_t n = strlen(s);
    if (n == 0 || n >= 128 || s[0] == '.' || s[n - 1] == '.')
        return 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)s[i];
        int ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                 (ch >= '0' && ch <= '9') || ch == '.' || ch == '_' ||
                 ch == '-';
        if (!ok)
            return 0;
    }
    return strstr(s, "..") == NULL;
}

/* config.reload（REQ-CFG-011，L1）：同步事务化热加载，与 SIGHUP 同源
 * （cfg_reload_file 内部完成 解析→黑名单→原子发布，失败整体回滚）。
 * 黑名单键被拒时 cfg 发 CFG_RELOAD_FAILED 事件（detail 带具体键）并返回
 * PERM_DENIED；此处明确回 need-restart，不静默忽略（REQ-CFG-007）。 */
static void cmd_reload(ctl_conn_t *c)
{
    if (!g_ctx->cfg || !g_ctx->config_file) {
        ctl_printf(c, "ERR reload unavailable\n");
        log_audit("oam", "control-reload", "rejected: config source unavailable");
        return;
    }
    const char *bad = NULL;
    obs_control_admin_lock();
    int rc = cfg_reload_file(g_ctx->cfg, g_ctx->config_file, &bad);
    obs_control_admin_unlock();
    if (rc == NSBC_OK) {
        ctl_printf(c, "OK reload success %s\n", g_ctx->config_file);
        log_audit("oam", "control-reload", "result=ok file=%s",
                  g_ctx->config_file);

        /* P0: YAML reload 成功后，主动从 nsbc-web DB 拉全量配置同步。
         * 解决两套 reload 通道（YAML vs DB）互不关联的架构问题——
         * DBA 手工 INSERT 后 plain reload 也能同步 route_table/dialplan/sip_profiles。
         * 如果 web 侧 data.sock 还没 ready（超时 2s），这里只打 WARN 不中断。 */
        int sync_rc = cfg_sync_after_reload();
        if (sync_rc != NSBC_OK) {
            ctl_printf(c, "WARN YAML reloaded but DB sync failed (web not ready?)\n");
            log_audit("oam", "control-reload", "db_sync=fail");
        } else {
            ctl_printf(c, "OK DB config synced from web\n");
            log_audit("oam", "control-reload", "db_sync=ok");
        }
    } else if (rc == NSBC_PERM_DENIED) {
        ctl_printf(c, "ERR need-restart %s\n", bad ? bad : "E_NEED_RESTART");
        log_audit("oam", "control-reload",
                  "result=need-restart reason=%s", bad ? bad : "-");
    } else {
        ctl_printf(c, "ERR reload failed\n");
        log_audit("oam", "control-reload", "result=err rc=%d", rc);
    }
}

/* config.get <key>（REQ-CFG-011，L0 只读不审计）：取生效值+命中层；
 * reveal=0——敏感键恒 ****（揭示密文需 L2 授权+审计，P1 随命令注册表）。
 * 帧两行：`config key=.. layer=.. secret=0|1` + 值原文一行。 */
static void cmd_config_get(ctl_conn_t *c, const char *arg)
{
    if (!valid_cfg_key(arg)) {
        ctl_printf(c, "ERR invalid key\n");
        return;
    }
    if (!g_ctx->cfg) {
        ctl_printf(c, "ERR get unavailable\n");
        return;
    }
    /* cfg_get_str 标量拷贝窗 512B，加层注记 1024 足够 */
    char buf[1024];
    int rc = cfg_show(g_ctx->cfg, arg, buf, sizeof(buf), 0);
    if (rc == NSBC_NOENT) {
        ctl_printf(c, "ERR notfound\n");
        return;
    }
    if (rc != NSBC_OK) {
        ctl_printf(c, "ERR get failed\n");
        return;
    }
    /* cfg_show 渲染："<value>\t# layer=<name>"（敏感值 value=****） */
    char *tab = strchr(buf, '\t');
    const char *layer = "?";
    if (tab) {
        *tab = '\0';
        const char *p = strstr(tab + 1, "layer=");
        if (p)
            layer = p + 6;
    }
    int secret = strcmp(buf, "****") == 0;
    ctl_printf(c, "config key=%s layer=%s secret=%d\n%s\n",
               arg, layer, secret, buf);
}

/* 值白名单（与键同属入校）：1..511 字节（cfg_get_str 拷贝窗 512B），
 * 仅可见 ASCII（0x20..0x7e，含空格）；杜绝控制字符造成帧注入。 */
static int valid_cfg_value(const char *s)
{
    if (!s)
        return 0;
    size_t n = strlen(s);
    if (n == 0 || n > 511)
        return 0;
    for (size_t i = 0; i < n; ++i) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < 0x20 || ch > 0x7e)
            return 0;
    }
    return 1;
}

/* 就地拆分 "<key> <value>"：value 为首个空白后的原文（保留内部空格）。
 * 成功返回 1 并写出指针；无值/空值返回 0。 */
static int split_kv(char *arg, char **key, char **value)
{
    *key = NULL;
    *value = NULL;
    char *p = arg;
    while (*p && *p != ' ' && *p != '\t')
        ++p;
    if (!*p)
        return 0;
    *p++ = '\0';
    while (*p == ' ' || *p == '\t')
        ++p;
    if (!*p)
        return 0;
    *key = arg;
    *value = p;
    return 1;
}

/* config.set（apply=1，L1，审计）/ config.validate（apply=0，L0 dry-run，
 * 不审计）共用同一校验链（REQ-CFG-011 同源）。审计只记 key+结果，绝不记录
 * value 明文（防止敏感参数经审计通道泄漏）。 */
static void cmd_config_propose(ctl_conn_t *c, char *arg, int apply)
{
    char *key = NULL, *val = NULL;
    if (!split_kv(arg, &key, &val) || !valid_cfg_key(key) ||
        !valid_cfg_value(val)) {
        ctl_printf(c, "ERR invalid key\n");
        if (apply)
            log_audit("oam", "control-config-set", "result=invalid");
        return;
    }
    if (!g_ctx->cfg) {
        ctl_printf(c, "ERR %s unavailable\n", apply ? "set" : "validate");
        if (apply)
            log_audit("oam", "control-config-set",
                      "key=%s result=unavailable", key);
        return;
    }
    const char *reason = NULL;
    int changed = 0;
    if (apply) obs_control_admin_lock();
    int rc = cfg_runtime_propose(g_ctx->cfg, key, val, apply, &reason,
                                 &changed);
    if (apply) obs_control_admin_unlock();
    if (rc == NSBC_OK) {
        if (apply)
            ctl_printf(c, changed ? "OK set %s\n" : "OK unchanged %s\n", key);
        else
            ctl_printf(c, "OK valid %s\n", key);
        if (apply)
            log_audit("oam", "control-config-set", "key=%s result=%s", key,
                      changed ? "ok" : "unchanged");
        return;
    }
    if (rc == NSBC_NOENT)
        ctl_printf(c, "ERR notfound\n");
    else if (rc == NSBC_PERM_DENIED && reason &&
             strcmp(reason, "E_NEED_RESTART") == 0)
        ctl_printf(c, "ERR need-restart E_NEED_RESTART\n");
    else if (rc == NSBC_PERM_DENIED && reason && strcmp(reason, "secret") == 0)
        ctl_printf(c, "ERR rejected secret-not-settable\n");
    else if (rc == NSBC_INVAL)
        ctl_printf(c, "ERR invalid value\n");
    else
        ctl_printf(c, "ERR %s failed\n", apply ? "set" : "validate");
    if (apply)
        log_audit("oam", "control-config-set", "key=%s result=rejected reason=%s",
                  key, reason ? reason : "-");
}

/* config.export（REQ-CFG-013/011，L0 只读不审计）：脱敏全量生效视图。
 * 帧：首行 `config-export keys=N redact=1`，其后每键一行
 * `<dotted.key>: <value|****>`（引擎保证注释仅首行，值区自首个换行起）。 */
static void cmd_config_export(ctl_conn_t *c)
{
    if (!g_ctx->cfg) {
        ctl_printf(c, "ERR export unavailable\n");
        return;
    }
    char *body = malloc(CTL_OUT_MAX);
    if (!body) {
        ctl_printf(c, "ERR oom\n");
        return;
    }
    int rc = cfg_export_yaml(g_ctx->cfg, body, CTL_OUT_MAX, 1);
    if (rc != NSBC_OK) {
        ctl_printf(c, "ERR export failed\n");
        free(body);
        return;
    }
    char *vals = strchr(body, '\n');
    vals = vals ? vals + 1 : body;
    unsigned keys = 0;
    for (const char *q = vals; *q;) {
        const char *nl = strchr(q, '\n');
        ++keys;
        if (!nl)
            break;
        q = nl + 1;
    }
    ctl_printf(c, "config-export keys=%u redact=1\n", keys);
    ctl_write(c, vals, strlen(vals));
    free(body);
}

/* config.snapshots（L0 不审计）：首行 `config-snapshots count=N`，
 * 其后每行一个快照名（新→旧）；目录不存在按 count=0。 */
static void cmd_config_snapshots(ctl_conn_t *c)
{
    if (!g_ctx->cfg) {
        ctl_printf(c, "ERR snapshots unavailable\n");
        return;
    }
    char *body = malloc(CTL_OUT_MAX);
    if (!body) {
        ctl_printf(c, "ERR oom\n");
        return;
    }
    int count = 0;
    int rc = cfg_snapshot_list(g_ctx->cfg, body, CTL_OUT_MAX, &count);
    if (rc != NSBC_OK && rc != NSBC_NOENT) {
        ctl_printf(c, "ERR snapshots failed\n");
        free(body);
        return;
    }
    ctl_printf(c, "config-snapshots count=%d\n", count);
    if (rc == NSBC_OK && count > 0)
        ctl_write(c, body, strlen(body));
    free(body);
}

/* 快照 id 白名单（引擎 snap_name_ok 同口径）：键字符合集 + .yaml 后缀。 */
static int valid_snapshot_id(const char *s)
{
    if (!s || !valid_cfg_key(s))
        return 0;
    size_t n = strlen(s);
    return n >= 6 && strcmp(s + n - 5, ".yaml") == 0;
}

/* config.rollback [snapshot-id]（REQ-CFG-008/011，L1，全程审计）：
 * 无参=最新份，带 id=--to 指定快照；审计只记 id（文件名）+结果。 */
static void cmd_config_rollback(ctl_conn_t *c, const char *arg)
{
    const char *id = (*arg ? arg : NULL);
    if (id && !valid_snapshot_id(id)) {
        ctl_printf(c, "ERR invalid snapshot\n");
        log_audit("oam", "control-config-rollback", "result=invalid");
        return;
    }
    if (!g_ctx->cfg) {
        ctl_printf(c, "ERR rollback unavailable\n");
        log_audit("oam", "control-config-rollback",
                  "result=unavailable");
        return;
    }
    char name[128];
    obs_control_admin_lock();
    int rc = cfg_rollback(g_ctx->cfg, id, name, sizeof(name));
    obs_control_admin_unlock();
    if (rc == NSBC_OK) {
        ctl_printf(c, "OK rollback %s\n", name);
        log_audit("oam", "control-config-rollback", "result=ok id=%s", name);
        return;
    }
    if (rc == NSBC_INVAL) {
        ctl_printf(c, "ERR invalid snapshot\n");
        log_audit("oam", "control-config-rollback", "result=invalid");
    } else if (rc == NSBC_NOENT) {
        ctl_printf(c, "ERR no-snapshot\n");
        log_audit("oam", "control-config-rollback",
                  "result=no-snapshot id=%s", id ? id : "-");
    } else if (rc == NSBC_PERM_DENIED) {
        ctl_printf(c, "ERR need-restart E_NEED_RESTART\n");
        log_audit("oam", "control-config-rollback",
                  "result=need-restart id=%s", id ? id : "-");
    } else {
        ctl_printf(c, "ERR rollback failed\n");
        log_audit("oam", "control-config-rollback",
                  "result=err rc=%d id=%s", rc, id ? id : "-");
    }
}

static void dispatch(ctl_conn_t *c, char *line)
{
    while (*line == ' ' || *line == '\t')
        ++line;
    char *e = line + strlen(line);
    while (e > line && (e[-1] == '\r' || e[-1] == '\n' ||
                        e[-1] == ' ' || e[-1] == '\t'))
        *--e = '\0';
    if (*line == '\0')
        return;

    /* ---- 历史诊断代码：每条 UDS 命令打 INFO，Rust 周期 push 时刷屏 6588+/5w 行。
     * 已定位为正常周期行为，直接整块注释掉（保留代码备查）。排障时手动打开。---- */
#if 0
    {
        const char *arg_preview = strchr(line, ' ');
        int arg_len = arg_preview ? (int)(strlen(line) - (arg_preview - line) - 1) : 0;
        char preview[21] = {0};
        if (arg_len > 0) {
            int preview_len = arg_len < 20 ? arg_len : 20;
            memcpy(preview, arg_preview + 1, preview_len);
            preview[preview_len] = '\0';
        }
        llog(LOG_INFO, "oam", "dispatch raw: cmd='%s' arg_len=%d arg_head='%s...' g_cmd_reg=%p",
             line, arg_len, preview, (void*)g_cmd_reg);
    }
#endif

    char *arg = line;
    while (*arg && *arg != ' ')
        ++arg;
    if (*arg == ' ') {
        *arg++ = '\0';
        while (*arg == ' ')
            ++arg;
    }

    /* quit/exit：只置标记，由调用方 on_conn_event 统一释放——
     * dispatch 内 free(c) 会让调用方 L1217 读 c->fd 变成 UAF
     * （free 后 tcache 覆写首字段，垃圾值非负则 memmove 写已释放堆，
     *  实测远端 segfault @ obs_control.c:1217）。 */
    if (strcmp(line, "quit") == 0 || strcmp(line, "exit") == 0) {
        ctl_printf(c, "bye\n");
        c->fd = -1;
        return;
    }

    /* ---- 多 token 命令：show/log 家族保持硬编码 ----
     *
     * cmd_registry 命令均为单 token（"uuid_kill" / "status" /
     * "profiles.reload" 等）。多 token 的 "show calls"/"show channels"/
     * "show registrations"/"show cdr"/"sofia profile <name> rescan"
     * 在下面 if 链里处理。sofia 家族的 rescan 虽然在 cmd_registry
     * 里注册了 sofia 但它只收一个 cmd_line="sofia"，参数 rescan
     * 作为后续 token 由函数内部再切——简化处理：sofia 也让走
     * cmd_registry（内部再切 argv 数组）。 */

    /* ---- 单 token：注册表命令走 cmd_registry，其余走内建硬编码 ----
     * 预判（cmd_registered 只读查询）先行：下面 token 化会就地把空格
     * 改写为 '\0'，仅对确在注册表的命令做；内建命令的原始 arg（如
     * rate.reload 的整段 JSON）必须保持完整，否则 JSON 被切词截断。 */
    if (g_cmd_reg && cmd_registered(g_cmd_reg, line)) {
        /* 构造 argc/argv：argv[0]=line, argv[1]=arg 再切出后续 token
         *
         * ⚠️ .reload 命令的 argv[1] 是 JSON（含空格/引号/花括号），
         *    任何按空格切词都会把 JSON 截断导致 cJSON_Parse 报
         *    "invalid json: expected array"。
         *    → 检测命令名以 ".reload" 结尾时，把 arg 整段作为
         *    argv[1]、argc=2，不做空格切分。 */
        char *argv[16];     /* 最多 16 个 token */
        int argc = 0;
        argv[argc++] = line;
        int is_reload = (strlen(line) >= 7 &&
                         strcmp(line + strlen(line) - 7, ".reload") == 0);
        if (is_reload) {
            argv[argc++] = arg;  /* JSON 整段，不切 */
        } else {
            char *p = arg;
            while (argc < 16) {
                while (*p == ' ') ++p;
                if (*p == '\0') break;
                argv[argc++] = p;
                while (*p && *p != ' ') ++p;
                if (*p == ' ') *p++ = '\0';
            }
        }
        /* UDS 控制通道走 root-only socket (0600)，等价 L2 admin 信任边界 */
        cmd_ctx_t ctx = { NULL, 2, 1, ctl_io_printf, c };
        int rc = cmd_execute(g_cmd_reg, &ctx, argc, argv);
        if (rc == NSBC_PERM_DENIED) {
            /* L2 命令未二次授权（REQ-OAM-008 P1）：提示走重认证 */
            ctl_printf(c, "ERR permission denied (L2 re-auth required)\n");
            log_audit("oam", "control-cmd",
                      "cmd=%s result=perm-denied", line);
        } else if (rc != NSBC_OK) {
            ctl_printf(c, "ERR cmd failed rc=%d\n", rc);
        }
        /* rc == NSBC_OK：命令函数内已 ctl_printf 输出结果 */
        c->exec_rc = rc;
        ctl_prompt(c);
        return;
    }

    /* ---- 内建硬编码命令（注册表未注册的历史命令 + 多 token）---- */
    if (strcmp(line, "help") == 0 || strcmp(line, "?") == 0) {
        ctl_help(c);
    } else if (strcmp(line, "version") == 0) {
        ctl_printf(c, "nsbcd %s\n", NSBC_VERSION);
    } else if (strcmp(line, "stats") == 0) {
        cmd_stats(c);
    } else if (strcmp(line, "events") == 0) {
        cmd_events(c, arg);
    } else if (strcmp(line, "show") == 0 && strcmp(arg, "calls") == 0) {
        b2b_core_t *b = (b2b_core_t *)g_ctx->b2b;
        ctl_printf(c,
                   "active=%llu total=%llu failed=%llu\n",
                   (unsigned long long)(b ? b2b_active_calls(b) : 0),
                   (unsigned long long)(b ? b2b_total_calls(b) : 0),
                   (unsigned long long)(b ? b2b_failed_calls(b) : 0));
    } else if (strcmp(line, "show") == 0 && strcmp(arg, "channels") == 0) {
        cmd_show_channels(c);
    } else if (strcmp(line, "show") == 0 && strcmp(arg, "apps") == 0) {
        /* ---- show apps：dialplan app 注册表（REQ-DP-APP-001 + REQ-AI-001）----
         * ans = 2 表示应用级（不是 CCMD 命令级）；dp_sleep_app_reg() 返回
         * 全局 app_reg_t 实例；app_help 逐行输出 "name  help" */
        app_reg_t *reg = dp_sleep_app_reg();
        if (!reg) {
            ctl_printf(c, "(no app registry — dialplan module not loaded)\n");
        } else {
            ctl_printf(c, "apps=%d\n", app_count(reg));
            app_help(reg, NULL, ctl_io_printf, c);
        }
    } else if (strcmp(line, "show") == 0 &&
               strcmp(arg, "registrations") == 0) {
        /* ---- show registrations：列出所有有效 binding（REQ-OAM-011 P1）----
         * buffer 单独放大到 4MB（比全局 CTL_OUT_MAX 大 16x），
         * 因为注册数可能很多（测试 CPS=50 就有 ~2000+），每条 ~200 字节。
         * summary 行用 loc_db_count 真实总数，shown 只是输出的条数。 */
        loc_db_t *db = g_ctx->binding_count_ud
                       ? (loc_db_t *)g_ctx->binding_count_ud : NULL;
        enum { REG_OUT_MAX = 4 * 1024 * 1024 }; /* 4MB */
        char *body = malloc(REG_OUT_MAX);
        if (!body) {
            ctl_printf(c, "ERR oom\n");
        } else if (db) {
            struct { char *out; size_t cap; size_t pos; } ud;
            ud.out = body; ud.cap = REG_OUT_MAX; ud.pos = 0;
            uint64_t now = nsbc_now_ms();
            extern int cmd_reg_line_cb(const loc_binding_t *b, void *ud);
            int shown = loc_db_foreach(db, now, cmd_reg_line_cb, &ud);
            uint64_t total = loc_db_count(db);
            int truncated = (shown < (int)total) || (ud.pos + 256 >= REG_OUT_MAX);
            if (ud.pos < REG_OUT_MAX) {
                size_t rem_cap = REG_OUT_MAX - ud.pos;
                int tn = snprintf(ud.out + ud.pos, rem_cap,
                                  "registrations=%llu shown=%d truncated=%d\n",
                                  (unsigned long long)total, shown, truncated);
                if (tn > 0) {
                    ud.pos += (size_t)tn < rem_cap ? (size_t)tn : rem_cap - 1;
                }
            }
            ctl_write(c, body, ud.pos);
        } else {
            ctl_printf(c, "registrations=0\n");
        }
        free(body);
    } else if (strcmp(line, "show") == 0 &&
               strcmp(arg, "rates") == 0) {
        /* ---- show rates：列出所有费率条目（OAM L0 只读，REQ-OAM-009）---- */
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        if (!bil) {
            ctl_printf(c, "ERR billing not initialized\n");
        } else {
            int total = bill_rate_count(bil);
            ctl_printf(c, "rates=%d\n", total);
            if (total > 0) {
                /* 用迭代回调输出每一行：
                 * rate prefix=X name=Y price_per_min_uc=N connect_fee_uc=F
                 * bill_inc_s=I min_bill_s=M initial_s=S enabled=B */
                struct { ctl_conn_t *c; } ud = { c };
                bill_foreach_rate(bil, (rate_iter_cb)rate_show_cb, &ud);
            }
        }
    } else if (strcmp(line, "show") == 0 &&
               strcmp(arg, "balances") == 0) {
        /* ---- show balances：列出所有账户余额（OAM L0 只读，REQ-OAM-009）---- */
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        if (!bil) {
            ctl_printf(c, "ERR billing not initialized\n");
        } else {
            int total = bill_account_count(bil);
            ctl_printf(c, "accounts=%d\n", total);
            if (total > 0) {
                struct { ctl_conn_t *c; } ud = { c };
                bill_foreach_account(bil, (acct_iter_cb)acct_show_cb, &ud);
            }
        }
    } else if (strcmp(line, "show") == 0 &&
               strcmp(arg, "resv") == 0) {
        /* ---- show resv：活跃 reservation 实时观察（OAM L0 只读）----
         * 运维看 L4v2/L4v3 tick 行为：billsec 实时秒数、reserved_uc 当前预占、
         * called/trunk_id 精确费率查找输入、acct 账户归属。*/
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        if (!bil) {
            ctl_printf(c, "ERR billing not initialized\n");
        } else {
            int total = bill_reservation_count(bil);
            ctl_printf(c, "reservations=%d (active=%d)\n", total, total);
            if (total > 0) {
                struct { ctl_conn_t *c; } ud = { c };
                bill_foreach_reservation(bil, (resv_iter_cb)resv_show_cb, &ud);
            }
        }
    } else if (strcmp(line, "show") == 0 &&
               strcmp(arg, "transcode") == 0) {
        /* ---- show transcode：活跃媒体 bridge 会话（OAM L0 只读，REQ-OAM-010）---- */
        bridge_mgr_t *bm = g_ctx ? (bridge_mgr_t *)g_ctx->bridge : NULL;
        if (!bm) {
            ctl_printf(c, "ERR bridge not initialized\n");
        } else {
            int total = bridge_active_count(bm);
            ctl_printf(c, "sessions=%d\n", total);
            if (total > 0) {
                struct { ctl_conn_t *c; int idx; } ud = { c, 0 };
                bridge_foreach_call(bm, (bridge_iter_cb)bridge_show_cb, &ud);
            }
        }
    } else if (strcmp(line, "show") == 0 &&
               (strcmp(arg, "conferences") == 0 ||
                strcmp(arg, "conference") == 0)) {
        /* show conference <url> 等价 `conference <url> list`（文档 §7.4）；
         * show conferences / show conference（无参数）输出全局摘要。 */
        const char *curl = NULL;
        if (strcmp(arg, "conference") == 0) {
            const char *q = strstr(line, "conference");
            curl = q ? q + strlen("conference") : NULL;
            while (curl && (*curl == ' ' || *curl == '\t'))
                ++curl;
        }
        if (curl && *curl) {
            char urlbuf[CONF_NAME_MAX + 40];
            char lbuf[4096];
            char *argv[4];
            size_t ul = strlen(curl);
            while (ul && (curl[ul - 1] == ' ' || curl[ul - 1] == '\t' ||
                          curl[ul - 1] == '\r' || curl[ul - 1] == '\n'))
                --ul;
            if (ul >= sizeof(urlbuf))
                ul = sizeof(urlbuf) - 1;
            memcpy(urlbuf, curl, ul);
            urlbuf[ul] = '\0';
            argv[0] = (char *)"conference";
            argv[1] = urlbuf;
            argv[2] = (char *)"list";
            memset(lbuf, 0, sizeof(lbuf));
            if (conf_cmd_exec(conf_global(), 3, argv, lbuf, sizeof(lbuf)) ==
                NSBC_OK)
                ctl_write(c, lbuf, strlen(lbuf));
            else
                ctl_printf(c, "%s", lbuf);
        } else {
            char *body = malloc(8192);
            if (!body) {
                ctl_printf(c, "ERR oom\n");
            } else {
                if (conf_show_all(conf_global(), body, 8192) == NSBC_OK)
                    ctl_write(c, body, strlen(body));
                else
                    ctl_printf(c, "ERR conferences failed\n");
                free(body);
            }
        }
    } else if (strcmp(line, "show") == 0 && strcmp(arg, "modules") == 0) {        /* ---- show modules：按 category 分组列出全部模块 ---- */
        nsbc_modmgr_t *mm = modmgr_get_global();
        if (!mm) {
            ctl_printf(c, "ERR module manager not initialized\n");
        } else {
            unsigned total = modmgr_count(mm);
            ctl_printf(c, "modules=%u\n", total);

            /* 两轮遍历：先按 category 分组计数，再逐类输出。
             * 每个 category 单独 ctl_printf，无 buffer 拼接 bug。*/

            /* pass 1: 统计每个 category 的模块数 */
            int counts[MOD_CAT__COUNT] = {0};
            for (unsigned idx = 0; idx < total; idx++) {
                const nsbc_module_t *d = modmgr_get_nth(mm, idx);
                if (!d) continue;
                mod_category_t cat = d->category;
                if (cat >= MOD_CAT__COUNT) cat = MOD_CAT_UNKNOWN;
                counts[cat]++;
            }

            /* pass 2: 按 category 顺序输出。先打 category 标题行，
             * 再扫一遍找出该类的模块逐个打印 */
            for (int ci = 0; ci < MOD_CAT__COUNT; ci++) {
                if (counts[ci] == 0) continue;
                ctl_printf(c, "  [%s]\n", mod_category_name((mod_category_t)ci));
                for (unsigned idx = 0; idx < total; idx++) {
                    const nsbc_module_t *d = modmgr_get_nth(mm, idx);
                    if (!d) continue;
                    mod_category_t cat = d->category;
                    if (cat >= MOD_CAT__COUNT) cat = MOD_CAT_UNKNOWN;
                    if ((int)cat != ci) continue;
                    mod_state_t st = modmgr_get_state_at(mm, idx);
                    const char *st_name =
                        st == MOD_ST_STARTED  ? "STARTED"  :
                        st == MOD_ST_INITED   ? "INITED"   :
                        st == MOD_ST_DISABLED ? "DISABLED" : "REG";
                    unsigned flags = d->flags;
                    const char *fl =
                        (flags & MOD_F_CALL_PATH) ? " [CALL_PATH]" :
                        (flags & MOD_F_REQUIRED)  ? " [REQUIRED]"  : "";
                    ctl_printf(c, "    %-20s %-8s %s\n",
                               d->name, st_name, fl);
                }
            }
        }
    } else if (strcmp(line, "show") == 0 && strcmp(arg, "event_bus") == 0) {
        /* ---- show event_bus：每 core ring 状态（Phase 5）----
         *
         * 输出格式：
         *   cores=N
         *   core 0: write=1234 read=1200 size=34 dropped=0
         *   core 1: write=5678 read=5600 size=78 dropped=0
         */
        int cores = event_bus_core_count();
        if (cores <= 0) {
            ctl_printf(c, "ERR event_bus not initialized\n");
        } else {
            per_core_ring_stat_t *stats = malloc((size_t)cores * sizeof(*stats));
            if (!stats) {
                ctl_printf(c, "ERR oom\n");
            } else {
                ctl_printf(c, "cores=%d\n", cores);
                event_bus_collect_all_stats(stats, cores);
                for (int i = 0; i < cores; i++) {
                    ctl_printf(c,
                        "core %d: write=%llu read=%llu size=%llu dropped=%llu\n",
                        stats[i].core_id,
                        (unsigned long long)stats[i].write_pos,
                        (unsigned long long)stats[i].read_pos,
                        (unsigned long long)stats[i].current_size,
                        (unsigned long long)stats[i].dropped_count);
                }
                free(stats);
            }
        }
    } else if (strcmp(line, "show") == 0 && strcmp(arg, "codecs") == 0) {
        /* ---- show codecs：codec_registry 已注册条目（v0.5.0 升级）----
         *
         * 输出格式（分音频 / 视频，表格对齐）：
         *   codecs=N (audio=M, video=K)
         *   --- Audio Codecs ---
         *   NAME          PT   RATE   CH   PTIME   DEC   ENC   SOURCE
         *   g711a          8    8000    1    20ms    ✓     ✓     built-in
         *   g711u          0    8000    1    20ms    ✓     ✓     built-in
         *   g729          18    8000    1    20ms    ✓     ✓     bcg729
         *   g722           9   16000    1    20ms    ✓     ✓     FFmpeg
         *   opus          96   48000    1    20ms    ✓     ✓     FFmpeg
         *   --- Video Codecs ---
         *   NAME          PT   RATE   CH   PTIME   DEC   ENC   SOURCE
         *   h264          96   90000    0     0ms    ✓     ✓     FFmpeg
         */
        unsigned total = codec_registry_count();
        unsigned aud_n = 0, vid_n = 0;

        /* Pass 1: count audio vs video */
        for (int i = 1; i < CODEC__MAX; i++) {
            const codec_ops_t *ops = codec_registry_find((codec_id_t)i);
            if (!ops) continue;
            if (ops->id == CODEC_H264 || ops->id == CODEC_VP8 || ops->id == CODEC_VP9)
                vid_n++;
            else
                aud_n++;
        }

        ctl_printf(c, "codecs=%u (audio=%u, video=%u)\n", total, aud_n, vid_n);

        if (total == 0) {
            ctl_printf(c, "  (no codecs registered — mod_codecs/mod_av may not be loaded)\n");
        }

        /* Audio pass */
        if (aud_n > 0) {
            const char *src;
            ctl_printf(c, "\n--- Audio Codecs ---\n");
            ctl_printf(c, "%-16s %4s %7s %4s %7s %5s %5s %s\n",
                       "NAME", "PT", "RATE", "CH", "PTIME", "DEC", "ENC", "SOURCE");
            for (int i = 1; i < CODEC__MAX; i++) {
                const codec_ops_t *ops = codec_registry_find((codec_id_t)i);
                if (!ops) continue;
                if (ops->id == CODEC_H264 || ops->id == CODEC_VP8 || ops->id == CODEC_VP9)
                    continue;

                /* classify source by codec_id range */
                switch (ops->id) {
                case CODEC_PCMA:
                case CODEC_PCMU:
                case CODEC_TELEPHONE_EVENT:
                case CODEC_CN:
                    src = "built-in"; break;
                case CODEC_G729:
                case CODEC_AMR_NB:
                case CODEC_AMR_WB:
                    src = "bcg729/vendor"; break;
                default:
                    src = "FFmpeg (mod_av)"; break;
                }

                /* PT=-1 (dynamic) → "dyn"; channels=0 (video) → "-" */
                char pt_str[8], ch_str[8];
                if (ops->default_pt < 0)      snprintf(pt_str, sizeof(pt_str), "%-4s", "dyn");
                else                          snprintf(pt_str, sizeof(pt_str), "%-4d", ops->default_pt);
                if (ops->channels == 0)       snprintf(ch_str, sizeof(ch_str), "%-4s", "-");
                else                          snprintf(ch_str, sizeof(ch_str), "%-4d", ops->channels);

                ctl_printf(c, "%-16s %s %7d %s %5dms %5s %5s %s\n",
                    ops->name,
                    pt_str,
                    ops->clock_rate,
                    ch_str,
                    ops->ptime_ms,
                    ops->decode     ? "\xe2\x9c\x93" : "-",
                    ops->encode     ? "\xe2\x9c\x93" : "-",
                    src);
            }
        }

        /* Video pass */
        if (vid_n > 0) {
            ctl_printf(c, "\n--- Video Codecs ---\n");
            ctl_printf(c, "%-16s %4s %7s %4s %7s %5s %5s %s\n",
                       "NAME", "PT", "RATE", "CH", "PTIME", "DEC", "ENC", "SOURCE");
            for (int i = 1; i < CODEC__MAX; i++) {
                const codec_ops_t *ops = codec_registry_find((codec_id_t)i);
                if (!ops) continue;
                if (ops->id != CODEC_H264 && ops->id != CODEC_VP8 && ops->id != CODEC_VP9)
                    continue;

                char pt_str[8], ch_str[8];
                if (ops->default_pt < 0)      snprintf(pt_str, sizeof(pt_str), "%-4s", "dyn");
                else                          snprintf(pt_str, sizeof(pt_str), "%-4d", ops->default_pt);
                snprintf(ch_str, sizeof(ch_str), "%-4s", "-"); /* 视频 codec 无声道 */

                ctl_printf(c, "%-16s %s %7d %s %5dms %5s %5s %s\n",
                    ops->name,
                    pt_str,
                    ops->clock_rate,
                    ch_str,
                    ops->ptime_ms,
                    ops->decode     ? "\xe2\x9c\x93" : "-",
                    ops->encode     ? "\xe2\x9c\x93" : "-",
                    "FFmpeg (mod_av)");
            }
        }
    } else if (strcmp(line, "show") == 0 && strcmp(arg, "cdr_wal") == 0) {
        /* ---- show cdr_wal：WAL 文件未提交事件数（Phase 6）----
         *
         * 输出格式：
         *   enabled=1
         *   uncommitted=N
         */
        cdr_wal_t *w = cdr_wal_get_global();
        if (!w) {
            ctl_printf(c, "enabled=0\n");
        } else {
            int n = cdr_wal_uncommitted_count(w);
            ctl_printf(c, "enabled=1 uncommitted=%d\n", n);
        }
    } else if (strcmp(line, "show") == 0 && strcmp(arg, "endpoints") == 0) {
        /* ---- show endpoints：endpoint_registry 已注册条目（Phase 审计）----
         *
         * 输出格式：
         *   total=N
         *     sip(slot=0, accept=yes, handle_invite=yes, refcnt=0)
         */
        int total = endpoint_registry_count();
        ctl_printf(c, "endpoints=%d\n", total);
        for (int i = 0; i < ENDPOINT_MAX; ++i) {
            int unloading = 0, refcnt = 0;
            const endpoint_ops_t *ops = endpoint_registry_find_by_slot(i, &unloading, &refcnt);
            if (!ops) continue;
            ctl_printf(c,
                "  %s(slot=%d, accept=%s, handle_invite=%s, handle_destroy=%s, unloading=%d, refcnt=%d)\n",
                ops->name, i,
                ops->accept ? "yes" : "no",
                ops->handle_invite ? "yes" : "no",
                ops->handle_destroy ? "yes" : "no",
                unloading, refcnt);
        }
    } else if (strcmp(line, "show") == 0 && strcmp(arg, "ai_backends") == 0) {
        /* Phase R-14: show ai_backends —— ai_backend_registry 遍历 */
        int total = ai_backend_registry_count();
        ctl_printf(c, "ai_backends=%d\n", total);
        for (int i = 0; i < AI_BACKEND_MAX; ++i) {
            const ai_backend_ops_t *op = ai_backend_registry_find_by_slot(i);
            if (!op || !op->name) continue;
            ctl_printf(c, "  %s(tts=%s, asr=%s, llm=%s)\n",
                op->name, op->tts ? "yes" : "no",
                op->asr ? "yes" : "no", op->llm ? "yes" : "no");
        }
    } else if (strcmp(line, "rate.reload") == 0) {
        /* ---- rate.reload <json>：DB enabled 费率全量推入核心（REQ-OAM-009 L1）----
         *
         * 命令行 arg 是整个 JSON 数组：
         *   [{prefix, name, unit_price_uc, price_per_min_uc, connect_fee_uc,
         *     bill_inc_s, min_bill_s, initial_s, enabled, ...}, ...]
         *
         * ★ 就地替换（不再 RCU 重建 billing_t）：
         *   billing_t 同时承载 accounts[] / resv[] / trunk_map / preauth_cache，
         *   旧实现"建新表→销毁旧表"会把账户余额和活跃预占一起丢掉（账单丢失）。
         *   现改为 rate_clear_plan(0) + rate_upsert，账户与预占完全不动。 */
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        int n_loaded = 0;

        if (!arg || !*arg) {
            ctl_printf(c, "ERR missing json payload\n");
        } else if (!bil) {
            ctl_printf(c, "ERR billing not initialized\n");
        } else {
            /* 简易 JSON 数组解析：找 '{' 块 → 解析对象 → rate_upsert */
            const char *p = arg;
            const char *end = arg + strlen(arg);

            rate_clear_plan(bil, 0);

            while (p < end) {
                /* 找 '{' — JSON 对象起点 */
                const char *obj_start = NULL;
                int depth = 0;
                int in_str = 0;
                const char *cur;

                for (cur = p; cur < end; ++cur) {
                    if (*cur == '"' && (cur == arg || cur[-1] != '\\'))
                        in_str = !in_str;
                    if (in_str) continue;
                    if (*cur == '{') {
                        obj_start = cur;
                        depth = 1;
                        break;
                    }
                }
                if (!obj_start) break;

                /* 找匹配的 '}'（处理嵌套对象和字符串内的） */
                ++cur;
                in_str = 0;
                while (cur < end && depth > 0) {
                    if (*cur == '"' && *(cur - 1) != '\\')
                        in_str = !in_str;
                    if (in_str) { ++cur; continue; }
                    if (*cur == '{') ++depth;
                    else if (*cur == '}') --depth;
                    ++cur;
                }

                /* 现在 obj_start..cur-1 是完整 JSON 对象 */
                {
                    size_t obj_len = (size_t)(cur - obj_start);
                    rate_entry_t r;
                    memset(&r, 0, sizeof(r));

                    if (json_rate_entry(obj_start, obj_len, &r) == 0) {
                        if (rate_upsert(bil, &r) == NSBC_OK)
                            ++n_loaded;
                    }
                }
                p = cur;
            }

            ctl_printf(c, "OK loaded=%d\n", n_loaded);
            log_audit("oam", "rate.reload", "loaded=%d", n_loaded);
        }

    } else if (strcmp(line, "accounts.reload") == 0) {
        /* ---- accounts.reload <json>：DB 全量账户 upsert 推入核心（REQ-OAM-009 L1）----
         *
         * 与 rate.reload 不同：upsert-only，不删除 JSON 里没有的账户
         * （那些账户在 resv[] 里可能有活跃 reservation，bill_settle 还要找）。
         * 命令分发层已识别 ".reload" 后缀，argv[1] 是整段 JSON 数组不空格切分。*/
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        if (!arg || !*arg) { ctl_printf(c, "ERR missing json payload\n"); goto acc_done; }
        if (!bil) { ctl_printf(c, "ERR billing not initialized\n"); goto acc_done; }

        int rc = account_reload_json(bil, arg);
        if (rc == NSBC_OK) {
            ctl_printf(c, "OK accounts reloaded\n");
            log_audit("oam", "accounts.reload", "ok");
        } else {
            ctl_printf(c, "ERR reload failed\n");
        }
    acc_done:

    } else if (strcmp(line, "rate_plans.reload") == 0) {
        /* ---- rate_plans.reload <json>：DB 费率方案全量推入核心（REQ-PBX-BILL-006）----
         * C 侧暂时只记 plan 元数据（plan_entries 已经通过 rate_plan_id 关联到 plan_id）。
         * 命令分发层 ".reload" 后缀保留整段 JSON 不切词。*/
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        if (!arg || !*arg) { ctl_printf(c, "ERR missing json\n"); goto rp_done; }
        if (!bil) { ctl_printf(c, "ERR billing not initialized\n"); goto rp_done; }

        int rc = rate_plans_reload_json(bil, arg);
        if (rc == NSBC_OK) {
            ctl_printf(c, "OK rate_plans reloaded\n");
            log_audit("oam", "rate_plans.reload", "ok");
        } else {
            ctl_printf(c, "ERR reload rc=%d\n", rc);
        }
    rp_done:

    } else if (strcmp(line, "rate_plan_entries.reload") == 0) {
        /* ---- rate_plan_entries.reload <json>：DB 阶梯/时段/中继条目推入核心 ----
         * 与 rate.reload 不同：upsert-only（同前缀 + trunk + time 的条目覆盖更新，
         * 其它条目不动）。因为 rate_plan_entries 是多维展开，可能和老 rate_tables
         * 条目共存（同一个 prefix 多条 tier）。
         * 调用 rate_plan_entries_reload_json —— 内部复用 jarray_at 逐元素 upsert。*/
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        if (!arg || !*arg) { ctl_printf(c, "ERR missing json\n"); goto rpe_done; }
        if (!bil) { ctl_printf(c, "ERR billing not initialized\n"); goto rpe_done; }

        int n = rate_plan_entries_reload_json(bil, arg);
        if (n > 0) {
            ctl_printf(c, "OK rate_plan_entries upserted=%d\n", n);
            log_audit("oam", "rate_plan_entries.reload", "upserted=%d", n);
        } else {
            ctl_printf(c, "ERR no valid entries\n");
        }
    rpe_done:

    } else if (strcmp(line, "trunk_map.reload") == 0) {
        /* ---- trunk_map.reload <json>：trunk name → trunk_id 映射推入核心（Phase 1.5 L1）----
         * 格式: [{"name":"china_unicom","id":1},{"name":"telecom","id":2}]
         * CDR ev->trunk 是字符串，rate_lookup_stair 要 int64 trunk_id —— 这里推映射表 */
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        if (!arg || !*arg) { ctl_printf(c, "ERR missing json array\n"); goto tm_done; }
        if (!bil) { ctl_printf(c, "ERR billing not initialized\n"); goto tm_done; }
        if (trunk_map_reload_json(bil, arg) == NSBC_OK) {
            ctl_printf(c, "OK trunk_map.reload loaded\n");
            log_audit("oam", "trunk_map.reload", "ok");
        } else {
            ctl_printf(c, "ERR trunk_map.reload failed\n");
        }
    tm_done:

    } else if (strcmp(line, "rate.upsert") == 0) {
        /* ---- rate.upsert <json>：单条费率 upsert（REQ-OAM-009 L1）---- */
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        if (!bil) { ctl_printf(c, "ERR billing not initialized\n"); goto rate_upsert_end; }
        if (!arg || !*arg || *arg != '{') { ctl_printf(c, "ERR missing json object\n"); goto rate_upsert_end; }
        {
            rate_entry_t r;
            memset(&r, 0, sizeof(r));
            if (json_rate_entry(arg, strlen(arg), &r) != 0) {
                ctl_printf(c, "ERR bad json\n");
                goto rate_upsert_end;
            }
            int rc = rate_upsert(bil, &r);
            if (rc != NSBC_OK) {
                ctl_printf(c, "ERR rate_upsert rc=%d\n", rc);
            } else {
                ctl_printf(c, "OK prefix=%s\n", r.prefix);
                log_audit("oam", "rate.upsert", "prefix=%s", r.prefix);
            }
        }
    rate_upsert_end:
        ;

    } else if (strcmp(line, "rate.delete") == 0) {
        /* ---- rate.delete <prefix> [plan_id]：按 (prefix, plan_id) 删除费率 ---- */
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        if (!bil) { ctl_printf(c, "ERR billing not initialized\n"); }
        else if (!arg || !*arg) { ctl_printf(c, "ERR missing prefix\n"); }
        else {
            char prefix[64] = {0};
            int64_t plan_id = 0;
            char *sp = strchr(arg, ' ');
            if (sp) {
                size_t n = (size_t)(sp - arg);
                if (n >= sizeof(prefix)) n = sizeof(prefix) - 1;
                memcpy(prefix, arg, n);
                plan_id = strtoll(sp + 1, NULL, 10);
            } else {
                snprintf(prefix, sizeof(prefix), "%s", arg);
            }
            int rc = rate_delete(bil, prefix, plan_id);
            if (rc == NSBC_NOENT) ctl_printf(c, "ERR notfound\n");
            else if (rc != NSBC_OK) ctl_printf(c, "ERR rc=%d\n", rc);
            else { ctl_printf(c, "OK\n"); log_audit("oam", "rate.delete", "prefix=%s plan=%lld", prefix, (long long)plan_id); }
        }

    } else if (strcmp(line, "account.open") == 0) {
        /* ---- account.open <key> <balance_uc> <credit_limit_uc> ---- */
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        char *arg_copy;
        char *key, *bal_s, *cred_s;
        int64_t bal, cred;
        int rc;

        if (!bil) { ctl_printf(c, "ERR billing not initialized\n"); goto acc_open_end; }
        if (!arg || !*arg) { ctl_printf(c, "ERR usage: account.open <key> <balance_uc> <credit_limit_uc>\n"); goto acc_open_end; }

        arg_copy = strdup(arg);
        if (!arg_copy) { ctl_printf(c, "ERR oom\n"); goto acc_open_end; }

        key = arg_copy;
        bal_s = strchr(key, ' ');
        if (!bal_s) { free(arg_copy); ctl_printf(c, "ERR missing balance\n"); goto acc_open_end; }
        *bal_s++ = '\0';
        cred_s = strchr(bal_s, ' ');
        if (!cred_s) { free(arg_copy); ctl_printf(c, "ERR missing credit_limit\n"); goto acc_open_end; }
        *cred_s++ = '\0';
        /* 跳过 cred_s 后续空格 */
        while (*cred_s == ' ') ++cred_s;

        bal = strtoll(bal_s, NULL, 10);
        cred = strtoll(cred_s, NULL, 10);

        rc = account_open(bil, key, bal, cred);
        if (rc == NSBC_OK) { ctl_printf(c, "OK\n"); log_audit("oam", "account.open", "key=%s balance=%lld credit=%lld", key, (long long)bal, (long long)cred); }
        else if (rc == NSBC_NOSPC) ctl_printf(c, "ERR capacity full\n");
        else ctl_printf(c, "ERR rc=%d\n", rc);
        free(arg_copy); /* key 指向 arg_copy 内，必须在使用完后再 free */

    acc_open_end:
        ;

    } else if (strcmp(line, "account.topup") == 0) {
        /* ---- account.topup <key> <delta_uc> ---- */
        billing_t *bil = g_ctx ? (billing_t *)g_ctx->billing : NULL;
        char *arg_copy;
        char *key, *delta_s;
        int64_t delta;
        int rc;

        if (!bil) { ctl_printf(c, "ERR billing not initialized\n"); goto acc_topup_end; }
        if (!arg || !*arg) { ctl_printf(c, "ERR usage: account.topup <key> <delta_uc>\n"); goto acc_topup_end; }

        arg_copy = strdup(arg);
        if (!arg_copy) { ctl_printf(c, "ERR oom\n"); goto acc_topup_end; }

        key = arg_copy;
        delta_s = strchr(key, ' ');
        if (!delta_s) { free(arg_copy); ctl_printf(c, "ERR missing delta\n"); goto acc_topup_end; }
        *delta_s++ = '\0';
        while (*delta_s == ' ') ++delta_s;

        delta = strtoll(delta_s, NULL, 10);
        rc = account_topup(bil, key, delta);
        if (rc == NSBC_OK) { ctl_printf(c, "OK\n"); log_audit("oam", "account.topup", "key=%s delta=%lld", key, (long long)delta); }
        else if (rc == NSBC_NOENT) ctl_printf(c, "ERR notfound\n");
        else ctl_printf(c, "ERR rc=%d\n", rc);
        free(arg_copy); /* key 指向 arg_copy 内，必须在使用完后再 free */

    acc_topup_end:
        ;

    } else if (strcmp(line, "log") == 0) {
        if (strncmp(arg, "dump", 4) == 0 &&
            (arg[4] == '\0' || arg[4] == ' ')) {
            int max = 200;
            char *p = arg + 4;
            while (*p == ' ') ++p;
            if (*p) max = atoi(p);
            if (max <= 0 || max > 5000) max = 200;
            char *body = malloc(CTL_OUT_MAX);
            if (!body) { ctl_printf(c, "ERR oom\n"); }
            else {
                size_t n = log_ring_tail(body, CTL_OUT_MAX, max);
                if (n > 0) ctl_write(c, body, n);
                else ctl_printf(c, "(no pending log lines in ring)\n");
                free(body);
            }
        } else if (strncmp(arg, "stats", 5) == 0 && arg[5] == '\0') {
            ctl_printf(c, "log dropped=%llu written=%llu\n",
                       (unsigned long long)log_dropped(),
                       (unsigned long long)log_written());
        } else {
            ctl_printf(c, "ERR unknown log subcommand (try 'log dump [N]' or 'log stats')\n");
        }
    } else if (strcmp(line, "uuid_dump") == 0) {
        cmd_uuid_dump(c, arg);
    } else if (strcmp(line, "config.get") == 0) {
        cmd_config_get(c, arg);
    } else if (strcmp(line, "config.set") == 0) {
        cmd_config_propose(c, arg, 1);
    } else if (strcmp(line, "config.validate") == 0) {
        cmd_config_propose(c, arg, 0);
    } else if (strcmp(line, "config.export") == 0) {
        cmd_config_export(c);
    } else if (strcmp(line, "config.snapshots") == 0) {
        cmd_config_snapshots(c);
    } else if (strcmp(line, "config.rollback") == 0) {
        cmd_config_rollback(c, arg);
    } else if (strcmp(line, "config.reload") == 0 ||
               strcmp(line, "reload") == 0) {
        cmd_reload(c);
    } else if (strcmp(line, "cdr.recent") == 0) {
        cmd_cdr_recent(c, arg);
    } else if (strcmp(line, "cdr.flush") == 0) {
        cmd_cdr_flush(c);
    } else if (strcmp(line, "show") == 0 && arg && strcmp(arg, "cdr") == 0) {
        cmd_show_cdr(c);
    } else if (strcmp(line, "hangup") == 0) {
        cmd_hangup(c, arg);
    } else if (c->capture && (strcmp(line, "sub") == 0 ||
                              strcmp(line, "unsub") == 0 ||
                              strcmp(line, "sub.stat") == 0)) {
        /* 捕获模式（oam_exec_line / 慢命令 worker）禁止注册订阅：
         * 防 TLS 临时 ctl_conn_t 指针留在 obs_sub_hub 引发异步推送 UAF / 串客户端 */
        ctl_printf(c, "ERR sub not supported via exec_line (use ESL event subscribe)\n");
    } else if (strcmp(line, "sub") == 0) {
        /* sub <topics> — 订阅实时推送
         * topics 逗号分隔：events / cdr / log / metrics */
        if (!g_sub_hub) {
            ctl_printf(c, "ERR sub hub not initialized\n");
        } else if (!arg || !*arg) {
            ctl_printf(c, "ERR usage: sub events,cdr[,log,metrics]\n");
        } else {
            unsigned added = 0;
            char *dup = strdup(arg);
            if (dup) {
                char *save = NULL;
                for (char *tok = strtok_r(dup, ",", &save); tok;
                     tok = strtok_r(NULL, ",", &save)) {
                    while (*tok == ' ') ++tok;
                    char *end = tok + strlen(tok);
                    while (end > tok && *(end - 1) == ' ') *--end = '\0';
                    obs_topic_t t;
                    if (obs_topic_parse(tok, &t) == NSBC_OK) {
                        obs_sub_add(g_sub_hub, c, t);
                        c->sub_topics |= 1u << (unsigned)t;
                        ++added;
                    } else {
                        ctl_printf(c, "ERR unknown topic '%s'\n", tok);
                    }
                }
                free(dup);
            }
            ctl_printf(c, "OK sub added=%u total_topics=0x%x\n",
                       added, c->sub_topics);
        }
    } else if (strcmp(line, "unsub") == 0) {
        /* unsub [topics] — 取消订阅；无参取消全部 */
        if (!g_sub_hub) {
            ctl_printf(c, "ERR sub hub not initialized\n");
        } else if (!arg || !*arg) {
            for (unsigned t = 0; t < OBS_TOPIC_MAX; ++t)
                if (c->sub_topics & (1u << t))
                    obs_sub_del(g_sub_hub, c, (obs_topic_t)t);
            c->sub_topics = 0;
            ctl_printf(c, "OK unsubscribed all\n");
        } else {
            unsigned removed = 0;
            char *dup = strdup(arg);
            if (dup) {
                char *save = NULL;
                for (char *tok = strtok_r(dup, ",", &save); tok;
                     tok = strtok_r(NULL, ",", &save)) {
                    while (*tok == ' ') ++tok;
                    char *end = tok + strlen(tok);
                    while (end > tok && *(end - 1) == ' ') *--end = '\0';
                    obs_topic_t t;
                    if (obs_topic_parse(tok, &t) == NSBC_OK) {
                        obs_sub_del(g_sub_hub, c, t);
                        c->sub_topics &= ~(1u << (unsigned)t);
                        ++removed;
                    }
                }
                free(dup);
            }
            ctl_printf(c, "OK unsub removed=%u remaining_topics=0x%x\n",
                       removed, c->sub_topics);
        }
    } else if (strcmp(line, "sub.stat") == 0) {
        if (!c->sub_topics) {
            ctl_printf(c, "subscribed: (none)\n");
        } else {
            ctl_printf(c, "subscribed:");
            for (unsigned t = 0; t < OBS_TOPIC_MAX; ++t)
                if (c->sub_topics & (1u << t))
                    ctl_printf(c, " %s", obs_topic_name((obs_topic_t)t));
            ctl_printf(c, "\n");
        }
        if (g_sub_hub)
            ctl_printf(c, "drop_count=%llu\n",
                       (unsigned long long)obs_sub_drop_count(g_sub_hub));
    } else {
        ctl_printf(c, "ERR unknown command: %s (try 'help')\n", line);
        c->exec_rc = NSBC_NOENT;
        /* 未知命令可能是探测/暴力尝试 → fail2ban 可抓 */
        llog(LOG_WARN, "oam",
             "key=fail2ban reason=uds_unknown_cmd cmd=%s", line);
        log_audit("oam", "control-unknown-cmd", "cmd=%s", line);
    }
    ctl_prompt(c);
    /* dispatch 末尾 flush 订阅残留帧（obs_sub_publish 里 EAGAIN 未发完的） */
    if (g_sub_hub && !c->capture && c->sub_topics)
        obs_sub_flush(g_sub_hub, c);
}

/* 3 处释放路径共用的订阅者清理 */
static void ctl_detach_sub(ctl_conn_t *c)
{
    if (g_sub_hub && c)
        obs_sub_detach(g_sub_hub, c);
}

/* ============================================================================
 * 契约 2：oam_exec_line — 供 ESL worker 线程同步执行一条 OAM 命令并捕获纯文本结果
 * （ESL 侧用 extern 声明；不在 reactor 线程调用）
 * ==========================================================================*/
static __thread ctl_conn_t *tls_exec_conn = NULL;  /* 每线程懒分配复用，绝不 free */

int oam_exec_line(const char *line, char *out, size_t out_cap)
{
    if (!line || !out || out_cap == 0)
        return NSBC_INVAL;
    out[0] = '\0';

    /* siptrace 开关在 call_commands.c 内通过 cmd_ctx_t.io_ud（=c）调 obs_sub_add，
     * 捕获态 TLS 连接若被挂入 obs_sub_hub，后续异步推送会写到 TLS 缓冲或串到其它客户端，
     * 故 oam_exec_line 统一禁用 siptrace 切换（抓包请走 control.sock）。 */
    if (strcasestr(line, "siptrace")) {
        const char *msg = "ERR siptrace toggle via exec_line disabled; use control.sock\n";
        size_t ml = strlen(msg);
        size_t cp = (ml < out_cap - 1) ? ml : (out_cap - 1);
        if (cp > 0)
            memcpy(out, msg, cp);
        out[cp] = '\0';
        return NSBC_INVAL;
    }

    if (!tls_exec_conn)
        tls_exec_conn = (ctl_conn_t *)calloc(1, sizeof(*tls_exec_conn));
    if (!tls_exec_conn) {
        const char *msg = "ERR oom\n";
        size_t ml = strlen(msg);
        size_t cp = (ml < out_cap - 1) ? ml : (out_cap - 1);
        if (cp > 0)
            memcpy(out, msg, cp);
        out[cp] = '\0';
        return NSBC_NOMEM;
    }

    char *copy = strdup(line);   /* dispatch 就地切词，拷副本以免修改调用方字符串 */
    if (!copy) {
        const char *msg = "ERR oom\n";
        size_t ml = strlen(msg);
        size_t cp = (ml < out_cap - 1) ? ml : (out_cap - 1);
        if (cp > 0)
            memcpy(out, msg, cp);
        out[cp] = '\0';
        return NSBC_NOMEM;
    }

    ctl_conn_t *c = tls_exec_conn;
    /* TLS 捕获连接从不挂 epoll / obs_sub_hub，内部无锁与需释放的堆指针，可安全清零复用 */
    memset(c, 0, sizeof(*c));
    c->fd = -1;
    c->n = 0;
    c->sub_topics = 0;
    c->capture = 1;
    c->no_prompt = 1;
    c->cap_buf = out;
    c->cap_cap = out_cap;
    c->cap_used = 0;
    c->exec_rc = NSBC_OK;

    dispatch(c, copy);
    free(copy);

    size_t used = c->cap_used;
    if (used >= out_cap)
        used = out_cap - 1;
    out[used] = '\0';
    c->cap_buf = NULL;   /* 不残留指向上次调用方缓冲的指针 */
    c->cap_cap = 0;
    c->cap_used = 0;
    return c->exec_rc;
}

/* 提取命令首 token（用于慢命令分类，不修改原串） */
static void extract_cmd_name(const char *line, char *out, size_t cap)
{
    if (!out || cap == 0)
        return;
    out[0] = '\0';
    if (!line)
        return;
    while (*line == ' ' || *line == '\t' || *line == '\r' || *line == '\n')
        ++line;
    size_t n = 0;
    while (line[n] && line[n] != ' ' && line[n] != '\t' &&
           line[n] != '\r' && line[n] != '\n' && n + 1 < cap) {
        out[n] = line[n];
        ++n;
    }
    out[n] = '\0';
}

/* P0-1：慢命令元数据识别（originate/.reload/mod.load/uuid_wait_for_answer 等移出 reactor） */
static int is_slow_cmd(const char *cmd_name, const char *full_line)
{
    (void)full_line;   /* 预留按整行特征判定接口，核心按命令名精准分类 */
    if (!cmd_name || !*cmd_name)
        return 0;
    size_t n = strlen(cmd_name);
    if (n >= 7 && strcmp(cmd_name + n - 7, ".reload") == 0)
        return 1;
    if (strcmp(cmd_name, "originate") == 0 ||
        strcmp(cmd_name, "reload") == 0 ||
        strcmp(cmd_name, "config.reload") == 0 ||
        strcmp(cmd_name, "config.rollback") == 0 ||
        strcmp(cmd_name, "config.set") == 0 ||
        strcmp(cmd_name, "mod.load") == 0 ||
        strcmp(cmd_name, "mod.unload") == 0 ||
        strcmp(cmd_name, "mod.reload") == 0 ||
        strcmp(cmd_name, "uuid_wait_for_answer") == 0 ||
        strcmp(cmd_name, "security.geoip.load") == 0 ||
        strcmp(cmd_name, "security.geoip.load_deny") == 0 ||
        strcmp(cmd_name, "security.geoip.load_allow") == 0 ||
        strcmp(cmd_name, "codec_load") == 0)
        return 1;
    return 0;
}

/* 慢命令执行期间，把本连接后续命令压入 pend 队列（仅 reactor 线程调用，上限 32 防 OOM） */
static void ctl_pend_push(ctl_conn_t *c, const char *line_str)
{
    if (!c)
        return;
    if (c->pend_count >= CTL_PEND_MAX) {
        ctl_printf(c, "ERR control command queue full\r\nnsbc> ");
        return;
    }
    ctl_pend_t *pn = (ctl_pend_t *)malloc(sizeof(*pn));
    if (!pn) {
        ctl_printf(c, "ERR oom\r\nnsbc> ");
        return;
    }
    pn->line = strdup(line_str ? line_str : "");
    if (!pn->line) {
        free(pn);
        ctl_printf(c, "ERR oom\r\nnsbc> ");
        return;
    }
    pn->next = NULL;
    if (c->pend_tail)
        c->pend_tail->next = pn;
    else
        c->pend_head = pn;
    c->pend_tail = pn;
    c->pend_count++;
}

static void ctl_free_pend(ctl_conn_t *c)
{
    if (!c)
        return;
    ctl_pend_t *p = c->pend_head;
    while (p) {
        ctl_pend_t *nx = p->next;
        free(p->line);
        free(p);
        p = nx;
    }
    c->pend_head = NULL;
    c->pend_tail = NULL;
    c->pend_count = 0;
}

/* 统一释放控制连接（仅 reactor owner 线程调用，每次连接关闭只调用一次）。
 * fd 必须是 epoll 给的真实 fd（quit / 写失败把 c->fd 置 -1 后仍靠参数 fd 关闭 socket）；
 * 顺序：先 reactor_del 再 close，从 g_active_conns 摘除，释放 c->buf 与 pend，free(c)。 */
static void ctl_close_conn(int fd, ctl_conn_t *c)
{
    if (!c)
        return;
    if (g_ctx && g_ctx->re && fd >= 0)
        reactor_del(g_ctx->re, fd);
    ctl_detach_sub(c);
    for (ctl_conn_t **pp = &g_active_conns; *pp; pp = &(*pp)->next) {
        if (*pp == c) {
            *pp = c->next;
            break;
        }
    }
    if (fd >= 0)
        close(fd);
    c->fd = -1;
    free(c->buf);   /* P2-1：buf 堆分配随连接释放 */
    c->buf = NULL;
    ctl_free_pend(c);
    if (g_ctl_clients > 0)
        --g_ctl_clients;
    free(c);
}

/* 投递慢命令任务到全局 OAM worker 队列（仅 reactor 线程调用）。
 * 返回 0 表示成功并接管 line_copy 所有权；返回 -1 表示未入队（调用方负责 line_copy）。 */
static int oam_enqueue_slow_job(int fd, uint64_t seq, char *line_copy)
{
    if (!line_copy)
        return -1;
    ctl_ojob_t *j = (ctl_ojob_t *)calloc(1, sizeof(*j));
    if (!j)
        return -1;
    /* 投递时预分配完成节点：确保每个 slow_busy=1 的任务必定产生一次完成通知 */
    j->done_pre = (ctl_done_t *)calloc(1, sizeof(*j->done_pre));
    if (!j->done_pre) {
        free(j);
        return -1;
    }
    j->fd = fd;
    j->conn_seq = seq;
    j->line = line_copy;

    pthread_mutex_lock(&g_owq_lock);
    if (g_owq_stop || !g_ow_pool_up || g_owq_len >= CTL_OAM_QCAP) {
        pthread_mutex_unlock(&g_owq_lock);
        free(j->done_pre);
        free(j);
        return -1;
    }
    if (g_owq_tail)
        g_owq_tail->next = j;
    else
        g_owq_head = j;
    g_owq_tail = j;
    g_owq_len++;
    pthread_cond_signal(&g_owq_cv);
    pthread_mutex_unlock(&g_owq_lock);
    return 0;
}

/* 将一条慢命令交给 worker 执行：无论成败都接管 pline（失败释放并回 ERR server busy）。
 * 成功返回 0 且置 c->slow_busy = 1；失败返回 -1 且 c->slow_busy 保持 0。仅 reactor 线程调用。 */
static int ctl_submit_slow_for_conn(ctl_conn_t *c, char *pline)
{
    if (!pline) {
        ctl_printf(c, "ERR oom\nnsbc> ");
        return -1;
    }
    if (oam_enqueue_slow_job(c->fd, c->conn_seq, pline) != 0) {
        free(pline);
        ctl_printf(c, "ERR server busy\nnsbc> ");
        return -1;
    }
    c->slow_busy = 1;
    return 0;
}

/* P0-1 慢命令 worker 主循环：只拿 line 副本 + fd/conn_seq 整数，绝不解引用真实 c 指针。
 * 结果通过 oam_exec_line 在本 worker 线程 TLS 捕获连接里生成纯文本（不带 prompt），
 * 挂入完成链表后写 eventfd 唤醒 reactor 回写。 */
static void *oam_worker_main(void *arg)
{
    (void)arg;
    char *out_heap = (char *)malloc(CTL_SLOW_OUT_CAP);
    char fallback_out[256];
    char *out = out_heap ? out_heap : fallback_out;
    size_t out_cap = out_heap ? (size_t)CTL_SLOW_OUT_CAP : sizeof(fallback_out);

    for (;;) {
        pthread_mutex_lock(&g_owq_lock);
        while (g_owq_head == NULL && !g_owq_stop)
            pthread_cond_wait(&g_owq_cv, &g_owq_lock);
        if (g_owq_stop) {
            pthread_mutex_unlock(&g_owq_lock);
            break;
        }
        ctl_ojob_t *j = g_owq_head;
        g_owq_head = j->next;
        if (!g_owq_head)
            g_owq_tail = NULL;
        g_owq_len--;
        pthread_mutex_unlock(&g_owq_lock);

        /* 在 worker 本线程同步执行慢命令（不依赖 reactor 处理 g_wake_fd 才能完成） */
        (void)oam_exec_line(j->line, out, out_cap);

        /* R#13：使用投递时预分配的完成节点，任何情况下都必须挂入 g_done_head 并唤醒 eventfd，
         * 否则连接 c->slow_busy 永远为 1。strdup 失败时改用节点内嵌 fallback 串。 */
        ctl_done_t *done = j->done_pre;
        j->done_pre = NULL;
        done->fd = j->fd;
        done->conn_seq = j->conn_seq;
        done->text = strdup(out);
        if (!done->text) {
            snprintf(done->fallback, sizeof(done->fallback), "ERR out of memory\n");
            done->text = done->fallback;
        }
        pthread_mutex_lock(&g_done_lock);
        done->next = g_done_head;
        g_done_head = done;
        pthread_mutex_unlock(&g_done_lock);

        /* EFD_NONBLOCK：eventfd 计数满时 write 返回 EAGAIN 忽略即可 */
        int wfd = g_wake_fd;
        if (wfd >= 0) {
            uint64_t one = 1;
            ssize_t wr = write(wfd, &one, sizeof(one));
            (void)wr;
        }
        free(j->line);
        free(j);
    }

    free(out_heap);
    return NULL;
}

/* eventfd 完成唤醒回调（reactor owner 线程）：收集完成结果并按 conn_seq 找回原连接回写 */
static void on_wake_event(int fd, uint32_t ev, void *arg)
{
    (void)ev;
    (void)arg;
    uint64_t v;
    for (;;) {
        ssize_t r = read(fd, &v, sizeof(v));
        if (r == (ssize_t)sizeof(v))
            continue;
        if (r < 0 && errno == EINTR)
            continue;
        break;  /* EAGAIN = 已读空 */
    }

    pthread_mutex_lock(&g_done_lock);
    ctl_done_t *list = g_done_head;
    g_done_head = NULL;
    pthread_mutex_unlock(&g_done_lock);

    for (ctl_done_t *d = list; d; ) {
        ctl_done_t *next_d = d->next;  /* 先保存 next，后续 free(d) 后不再解引用 */
        int rfd = d->fd;
        uint64_t seq = d->conn_seq;
        char *text = d->text;
        if (text == d->fallback)
            text = NULL;           /* 内嵌应急缓冲随 d 释放，下面改用静态错误字面量输出 */
        free(d);                       /* d 用完即释放，下面只访问已取出的局部变量 */

        /* 在 reactor-only 活跃连接链表中按 fd + conn_seq 双重校验查找连接（防 fd 复用串消息） */
        ctl_conn_t *c = NULL;
        for (ctl_conn_t *it = g_active_conns; it; it = it->next) {
            if (it->fd == rfd && it->conn_seq == seq) {
                c = it;
                break;
            }
        }
        if (!c) {
            /* 客户端已断开（c 已被 reactor 释放），直接释放结果文本即可 */
            free(text);
            d = next_d;
            continue;
        }

        /* 回写纯文本结果并补 nsbc> 提示符 */
        if (c->fd >= 0) {
            const char *out_txt = text ? text : "ERR out of memory\n";
            size_t tl = strlen(out_txt);
            if (tl > 0)
                ctl_write(c, out_txt, tl);
            ctl_prompt(c);
        }
        free(text);

        if (c->fd < 0) {  /* 写失败（peer closed）已置 c->fd=-1：立即关闭释放并不再访问 c */
            ctl_close_conn(rfd, c);
            d = next_d;
            continue;
        }

        /* 串行消费本连接 pend 队列中的后续命令，保持严格 FIFO */
        c->slow_busy = 0;
        while (c->pend_head && !c->slow_busy) {
            ctl_pend_t *pn = c->pend_head;
            c->pend_head = pn->next;
            if (!c->pend_head)
                c->pend_tail = NULL;
            c->pend_count--;

            char *pline = pn->line;
            free(pn);

            char cname[64];
            extract_cmd_name(pline, cname, sizeof(cname));
            if (is_slow_cmd(cname, pline)) {
                /* ctl_submit_slow_for_conn 无论成败都接管并释放 pline；
                 * 入队成功 slow_busy=1 循环退出，入队失败继续尝试后续排队命令 */
                (void)ctl_submit_slow_for_conn(c, pline);
            } else {
                dispatch(c, pline);
                free(pline);
                if (c->fd < 0) {  /* 排队快命令里执行了 quit 或写失败：立即关闭并 break */
                    ctl_close_conn(rfd, c);
                    break;
                }
            }
        }
        d = next_d;
    }
}

/* ★ obs 连接 trace 开关：默认关闭（NSBC_OBS_TRACE=1 打开）。
 * 这些 fprintf(stderr) 与 llog 各持一个 fd、各自维护文件偏移，同时写
 * logs/nsbcd.log 会互相覆盖 —— 表现为"先写入的日志行后面凭空消失"。
 * 排查连接生命周期问题时才打开。 */
static int obs_trace_enabled(void)
{
    static int cached = -1;
    if (cached < 0) {
        const char *v = getenv("NSBC_OBS_TRACE");
        cached = (v && v[0] && v[0] != '0') ? 1 : 0;
    }
    return cached;
}
#define OBS_TRC(...) do { if (obs_trace_enabled()) fprintf(stderr, __VA_ARGS__); } while (0)

static void on_conn_event(int fd, uint32_t ev, void *arg)
{
    ctl_conn_t *c = (ctl_conn_t *)arg;
    /* ★ 参数 fd 是 epoll 给的真值，永远正确。
     * c->fd 可能被外部代码（dispatch 内的 quit 命令）改成 -1，
     * 导致 reactor_del(re, -1) → INVAL → slots 没清 → 下一个 reactor_wait
     * batch 继续 dispatch 到同一 fd，arg 已是已 free 的 c → UAF。
     * 所以：**所有 fd 操作统一用参数 fd，绝不信 c->fd**。 */
    OBS_TRC("[obs] ENTER fd=%d ev=0x%x c=%p c->fd=%d (epoll fd is truth)\n",
            fd, (unsigned)ev, (void*)c, c ? c->fd : -999);
    if (c && c->fd != fd) {
        OBS_TRC("[obs] ⚠ c->fd(%d) != epoll fd(%d) — c->fd 被外部代码改过！\n",
                c->fd, fd);
    }
    if (ev & (EPOLLHUP | EPOLLERR)) {
        OBS_TRC("[obs] HUP path fd=%d c=%p\n", fd, (void*)c);
        OBS_TRC("[obs] HUP calling reactor_del(%p, %d)\n", (void*)g_ctx->re, fd);
        /* 统一释放：reactor_del + detach sub + 摘 g_active_conns + close(fd) + free(buf/pool/c) */
        ctl_close_conn(fd, c);
        OBS_TRC("[obs] HUP close done\n");
        return;
    }

    /* ★ EPOLLOUT：订阅帧 EAGAIN 后 kernel buffer 变空，flush 积压帧。
     * flush 到环空 → 减 EPOLLOUT，避免 UDS 永久可写导致 reactor 空转。 */
    if (ev & EPOLLOUT) {
        if (g_sub_hub && c->sub_topics) {
            obs_sub_flush(g_sub_hub, c);
            if (obs_sub_ring_empty(g_sub_hub, c) && g_ctx && g_ctx->re)
                reactor_mod(g_ctx->re, fd, EPOLLIN);
        }
    }

    if (!(ev & EPOLLIN)) {
        OBS_TRC("[obs] return (no EPOLLIN)\n");
        return;
    }

    for (;;) {
        /* P2-1：接收缓冲按需翻倍增长（8KB → 256KB 上限），保持满且无 '\n' 时原超长丢弃语义。
         * 注意内层已消费所有含 '\n' 的完整行，走到外层 c->n == c->cap 时剩余必为半行。 */
        if (c->n == c->cap) {
            if (c->cap < CTL_BUF_MAX) {
                size_t new_cap = c->cap * 2;
                if (new_cap > CTL_BUF_MAX) new_cap = CTL_BUF_MAX;
                char *tmp = (char *)realloc(c->buf, new_cap);
                if (!tmp) {
                    /* realloc 失败：原 c->buf 仍有效，回 ERR 后统一关闭释放 */
                    ctl_printf(c, "ERR oom\r\nnsbc> ");
                    llog(LOG_WARN, "oam",
                         "ctl fd=%d realloc (%zu -> %zu) failed — close conn",
                         fd, c->cap, new_cap);
                    ctl_close_conn(fd, c);
                    return;
                }
                c->buf = tmp;
                c->cap = new_cap;
            } else {
                ctl_printf(c, "ERR oversized command frame (max %zu bytes)\n",
                           (size_t)c->cap);
                c->n = 0;
                llog(LOG_WARN, "oam",
                     "ctl fd=%d recv buf full (%zu) no \\n — command discarded",
                     fd, (size_t)c->cap);
            }
        }
        ssize_t n = recv(fd, c->buf + c->n, c->cap - c->n, 0);
        if (n <= 0) {
            if (n == 0) {
                OBS_TRC("[obs] EOF path fd=%d c=%p\n", fd, (void*)c);
                llog(LOG_NOTICE, "oam", "control client fd=%d closed (EOF)", fd);
                ctl_close_conn(fd, c);
            } else {
                OBS_TRC("[obs] recv EAGAIN n=%zd fd=%d\n", n, fd);
            }
            OBS_TRC("[obs] return (recv done)\n");
            return;
        }
        c->n += (size_t)n;
        /* 逐行分发（c->buf 消费长度与快慢路径一致：慢命令拷贝副本入队后原位 memmove） */
        for (;;) {
            char *lf = memchr(c->buf, '\n', c->n);
            if (!lf) {
                OBS_TRC("[obs] break (no \\n)\n");
                break;
            }
            size_t llen = (size_t)(lf - c->buf) + 1;
            *lf = '\0';
            /* P0-1：本连接已有慢命令在 worker 执行时，后续命令（无论快慢）统一入本连接
             * pend 队列，保证同一客户端的命令执行与回复严格 FIFO。 */
            if (c->slow_busy) {
                ctl_pend_push(c, c->buf);
                memmove(c->buf, c->buf + llen, c->n - llen);
                c->n -= llen;
                continue;
            }
            char cname[64];
            extract_cmd_name(c->buf, cname, sizeof(cname));
            if (is_slow_cmd(cname, c->buf)) {
                /* 慢命令投递 OAM worker 池异步执行，reactor 立即返回继续非阻塞收发；
                 * 入队后慢命令用字符串副本，此处原位 memmove 消费 c->buf 即可。 */
                (void)ctl_submit_slow_for_conn(c, strdup(c->buf));
            } else {
                /* 快命令保持原有 reactor 内联执行行为不变 */
                OBS_TRC("[obs] dispatch cmd=%s fd=%d c=%p\n", c->buf, fd, (void*)c);
                dispatch(c, c->buf);
                OBS_TRC("[obs] dispatch returned c->fd=%d (epoll fd=%d)\n", c->fd, fd);
            }
            if (c->fd < 0) { /* quit / 写失败：就地释放（统一用参数真 fd） */
                OBS_TRC("[obs] QUIT path fd=%d c=%p\n", fd, (void*)c);
                ctl_close_conn(fd, c);
                OBS_TRC("[obs] QUIT return\n");
                return;
            }
            memmove(c->buf, c->buf + llen, c->n - llen);
            c->n -= llen;
        }
    }
}

/* ============================================================================
 * cmd_registry 命令：模块管理（Phase 6 从 dispatch 硬编码 if 链迁到注册表）
 *
 * 迁移收益：
 *   1. help 自动列出 — cmd_help() 遍历注册表，不再手动同步 ctl_help 字符串
 *   2. 权限分级自动生效 — CMD_L2_ADMIN 需要 L2 二次授权
 *   3. 审计自动触发 — cmd_registry 有统一审计钩子
 *   4. 模块卸载可联动 — cmd_unregister 支持动态移除
 * ==========================================================================*/

static int cmd_mod_load(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    (void)argc;  /* cmd_registry 已按空格切词，但 mod.load 只需 argv[1] */
    (void)ud;    /* modmgr 全局可达 */
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        c->io_printf(c->io_ud,
                     "ERR usage: mod.load <modname> (e.g. mod.load av)\n");
        return NSBC_INVAL;
    }
    nsbc_modmgr_t *mm = modmgr_get_global();
    if (!mm) {
        c->io_printf(c->io_ud, "ERR modmgr not initialized\n");
        return NSBC_ERR;
    }
    obs_control_admin_lock();
    int rc = modmgr_load_by_name(mm, argv[1], g_ctx);
    obs_control_admin_unlock();
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK mod.load '%s' success\n", argv[1]);
        log_audit("oam", "control-mod-load",
                  "name=%s result=ok", argv[1]);
    } else {
        c->io_printf(c->io_ud, "ERR mod.load '%s' rc=%d\n", argv[1], rc);
        log_audit("oam", "control-mod-load",
                  "name=%s result=err rc=%d", argv[1], rc);
    }
    return rc == NSBC_OK ? NSBC_OK : NSBC_ERR;
}

static int cmd_mod_unload(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    (void)argc;
    (void)ud;
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        c->io_printf(c->io_ud,
                     "ERR usage: mod.unload <modname> (e.g. mod.unload av)\n");
        return NSBC_INVAL;
    }
    nsbc_modmgr_t *mm = modmgr_get_global();
    if (!mm) {
        c->io_printf(c->io_ud, "ERR modmgr not initialized\n");
        return NSBC_ERR;
    }
    obs_control_admin_lock();
    int rc = modmgr_unload(mm, argv[1], g_ctx);
    obs_control_admin_unlock();
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK mod.unload '%s' success\n", argv[1]);
        log_audit("oam", "control-mod-unload",
                  "name=%s result=ok", argv[1]);
    } else {
        c->io_printf(c->io_ud, "ERR mod.unload '%s' rc=%d\n", argv[1], rc);
        log_audit("oam", "control-mod-unload",
                  "name=%s result=err rc=%d", argv[1], rc);
    }
    return rc == NSBC_OK ? NSBC_OK : NSBC_ERR;
}

static int cmd_mod_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    if (!c || !c->io_printf) return NSBC_INVAL;
    (void)argc;
    (void)ud;
    if (argc < 2 || !argv[1] || !argv[1][0]) {
        c->io_printf(c->io_ud,
                     "ERR usage: mod.reload <modname> (e.g. mod.reload av)\n");
        return NSBC_INVAL;
    }
    nsbc_modmgr_t *mm = modmgr_get_global();
    if (!mm) {
        c->io_printf(c->io_ud, "ERR modmgr not initialized\n");
        return NSBC_ERR;
    }
    obs_control_admin_lock();
    int rc = modmgr_reload(mm, argv[1], g_ctx);
    obs_control_admin_unlock();
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK mod.reload '%s' success\n", argv[1]);
        log_audit("oam", "control-mod-reload",
                  "name=%s result=ok", argv[1]);
    } else {
        c->io_printf(c->io_ud, "ERR mod.reload '%s' rc=%d\n", argv[1], rc);
        log_audit("oam", "control-mod-reload",
                  "name=%s result=err rc=%d", argv[1], rc);
    }
    return rc == NSBC_OK ? NSBC_OK : NSBC_ERR;
}

/* obs_control 核心命令注册到 cmd_registry（init + start 各调用一次，
 * 均有幂等保护——obs_cmd_registry_init 先跑，obs_control_start 发现
 * g_cmd_reg != NULL 就跳过 create 但仍调本函数补注册） */
void obs_core_commands_register(cmd_reg_t *reg, nsbc_ctx_t *ctx)
{
    if (!reg) return;
    cmd_desc_t descs[] = {
        { "mod.load",   "动态加载 mod_<name>.so（L2，审计）",
          "mod", CMD_L2_ADMIN, cmd_mod_load, ctx },
        { "mod.unload", "stop + fini + dlclose 模块（L2，审计）",
          "mod", CMD_L2_ADMIN, cmd_mod_unload, ctx },
        { "mod.reload", "unload + load + init + start 一键热更（L2，审计）",
          "mod", CMD_L2_ADMIN, cmd_mod_reload, ctx },
    };
    for (size_t i = 0; i < sizeof(descs) / sizeof(descs[0]); ++i) {
        int rc = cmd_register(reg, &descs[i]);
        if (rc != NSBC_OK)
            llog(LOG_WARN, "oam", "cmd '%s' register rc=%d",
                 descs[i].name, rc);
    }
}

static void on_accept_event(int fd, uint32_t ev, void *arg)
{
    (void)ev;
    (void)arg;
    for (;;) {
        int cfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0)
            return;
        /* P2-1：控制连接并发上限 32（只在 reactor owner 线程访问 g_ctl_clients） */
        if (g_ctl_clients >= CTL_MAX_CLIENTS) {
            static const char msg[] = "ERR too many control connections\n";
            ssize_t sw = send(cfd, msg, sizeof(msg) - 1, MSG_NOSIGNAL | MSG_DONTWAIT);
            (void)sw;
            close(cfd);
            llog(LOG_WARN, "oam",
                 "control clients limit %d reached, reject fd=%d",
                 CTL_MAX_CLIENTS, cfd);
            continue;
        }
        ctl_conn_t *c = calloc(1, sizeof(*c));
        if (!c) {
            close(cfd);
            return;
        }
        /* P2-1：接收缓冲初始 8KB，malloc 失败干净回滚（尚未计入连接数） */
        c->buf = (char *)malloc(CTL_INIT_BUF_CAP);
        if (!c->buf) {
            free(c);
            close(cfd);
            return;
        }
        c->fd = cfd;
        c->cap = CTL_INIT_BUF_CAP;
        c->n = 0;
        /* ★ 只用 EPOLLIN——UDS 连接永久可写，EPOLLOUT 会让 reactor 空转。
         * 需要监听可写时由 obs_control_sub_send 的 EAGAIN/partial 路径
         * reactor_mod 动态加上，flush 到环空后由 EPOLLOUT 回调再减掉。 */
        if (reactor_add(g_ctx->re, cfd, EPOLLIN, on_conn_event, c) !=
            NSBC_OK) {
            close(cfd);
            free(c->buf);
            free(c);
            return;
        }
        /* 接入 g_active_conns 并分配单调 conn_seq（计数与 ctl_close_conn 严格配对） */
        c->conn_seq = ++g_conn_seq;
        if (c->conn_seq == 0)
            c->conn_seq = ++g_conn_seq;  /* 防 uint64 回绕到 0 */
        c->next = g_active_conns;
        g_active_conns = c;
        ++g_ctl_clients;
        /* 注册到订阅 hub（attach 不占 topic 位图；sub 命令才加 topic） */
        if (g_sub_hub)
            obs_sub_attach(g_sub_hub, c);
        log_audit("oam", "control-connect", "control client connected");
        ctl_printf(c, "NSBC %s control interface (try 'help')\nnsbc> ",
                   NSBC_VERSION);
    }
}

/* 启动 P0-1 慢命令 worker 池 + eventfd 完成唤醒（在 obs_control_start 内与 listener 同上下文调用） */
static int oam_slow_pool_start(nsbc_ctx_t *ctx)
{
    pthread_mutex_lock(&g_owq_lock);
    g_owq_stop = 0;
    g_owq_head = NULL;
    g_owq_tail = NULL;
    g_owq_len = 0;
    pthread_mutex_unlock(&g_owq_lock);

    g_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (g_wake_fd < 0) {
        llog(LOG_WARN, "oam", "control slow pool eventfd failed errno=%d", errno);
        return NSBC_ERR;
    }
    if (reactor_add(ctx->re, g_wake_fd, EPOLLIN, on_wake_event, NULL) != NSBC_OK) {
        llog(LOG_WARN, "oam", "control slow pool reactor_add wake_fd failed");
        close(g_wake_fd);
        g_wake_fd = -1;
        return NSBC_ERR;
    }

    g_ow_pool_up = 0;
    for (int i = 0; i < CTL_OAM_WORKERS; ++i) {
        g_ow_started[i] = 0;
        int rc = pthread_create(&g_ow_threads[i], NULL, oam_worker_main, NULL);
        if (rc != 0) {
            llog(LOG_WARN, "oam",
                 "control slow pool pthread_create[%d] failed rc=%d", i, rc);
            /* 停止并 join 已创建的 worker 线程后回滚 eventfd */
            pthread_mutex_lock(&g_owq_lock);
            g_owq_stop = 1;
            pthread_cond_broadcast(&g_owq_cv);
            pthread_mutex_unlock(&g_owq_lock);
            for (int j = 0; j < i; ++j) {
                if (g_ow_started[j]) {
                    pthread_join(g_ow_threads[j], NULL);
                    g_ow_started[j] = 0;
                }
            }
            reactor_del(ctx->re, g_wake_fd);
            close(g_wake_fd);
            g_wake_fd = -1;
            return NSBC_ERR;
        }
        g_ow_started[i] = 1;
    }
    g_ow_pool_up = 1;
    return NSBC_OK;
}

/* 停止慢命令 worker 池：先置 stop 唤醒并 join 所有 worker，再清理残留队列/完成节点，
 * 最后才 reactor_del 并 close g_wake_fd（防 worker 退出前写已 close 的 eventfd）。 */
static void oam_slow_pool_stop(nsbc_ctx_t *ctx)
{
    g_ow_pool_up = 0;
    pthread_mutex_lock(&g_owq_lock);
    g_owq_stop = 1;
    pthread_cond_broadcast(&g_owq_cv);
    pthread_mutex_unlock(&g_owq_lock);

    for (int i = 0; i < CTL_OAM_WORKERS; ++i) {
        if (g_ow_started[i]) {
            pthread_join(g_ow_threads[i], NULL);
            g_ow_started[i] = 0;
        }
    }

    /* worker 已全部退出，可安全释放未执行队列节点与未完成结果节点 */
    pthread_mutex_lock(&g_owq_lock);
    ctl_ojob_t *j = g_owq_head;
    while (j) {
        ctl_ojob_t *jn = j->next;
        free(j->done_pre);
        free(j->line);
        free(j);
        j = jn;
    }
    g_owq_head = NULL;
    g_owq_tail = NULL;
    g_owq_len = 0;
    pthread_mutex_unlock(&g_owq_lock);

    pthread_mutex_lock(&g_done_lock);
    ctl_done_t *d = g_done_head;
    while (d) {
        ctl_done_t *dn = d->next;
        if (d->text != d->fallback)
            free(d->text);
        free(d);
        d = dn;
    }
    g_done_head = NULL;
    pthread_mutex_unlock(&g_done_lock);

    if (g_wake_fd >= 0) {
        if (ctx && ctx->re)
            reactor_del(ctx->re, g_wake_fd);
        close(g_wake_fd);
        g_wake_fd = -1;
    }
}

int obs_control_start(nsbc_ctx_t *ctx)
{
    g_ctx = ctx;
    /* UDS 路径硬编码（不读配置）：C/Web/cli 统一 /var/run/nsbc/，
     * 避免配置文件两边不一致导致 Web poller 连不上 */
    static const char *spec = "unix:/var/run/nsbc/control.sock";
    const char *path = spec + 5;
    if (strlen(path) >= sizeof(g_path))
        return NSBC_INVAL;

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return NSBC_ERR;
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    snprintf(un.sun_path, sizeof(un.sun_path), "%s", path);
    unlink(path); /* 上一进程残留（启动单实例由 systemd 保证） */
    /* mkdir_p 为真正 mkdir -p：传 socket 文件的父目录而非文件路径 */
    char dir_path[108];
    snprintf(dir_path, sizeof(dir_path), "%s", path);
    char *dir_slash = strrchr(dir_path, '/');
    if (dir_slash && dir_slash != dir_path) {
        *dir_slash = '\0';
        mkdir_p(dir_path);
    }
    if (bind(fd, (struct sockaddr *)&un, sizeof(un)) != 0) {
        llog(LOG_WARN, "oam", "control bind %s failed errno=%d (%s)",
             path, errno, strerror(errno));
        close(fd);
        return NSBC_ERR;
    }
    chmod(path, 0600); /* REQ-OAM-005：仅本机特权用户 */
    if (listen(fd, 16) != 0) {
        close(fd);
        unlink(path);
        return NSBC_ERR;
    }
    g_lfd = fd;
    snprintf(g_path, sizeof(g_path), "%s", path);
    reactor_add(ctx->re, g_lfd, EPOLLIN, on_accept_event, NULL);
    /* CCMD 统一注册表：幂等——oam_init 已创建并注册过 reload + call 命令组
     * （其他模块如 security 的 init 阶段依赖它注册自己的命令）。
     * 若 g_cmd_reg 已由 init 创建，此处跳过 create/register，保持 security 等模块
     * 在 init 阶段注册的命令不丢失。 */
    if (!g_cmd_reg) {
        cmd_reg_create(&g_cmd_reg);
        reload_commands_register(g_cmd_reg);
        call_commands_register(g_cmd_reg, ctx);
        obs_core_commands_register(g_cmd_reg, ctx);
        ext_http_commands_register(g_cmd_reg);   /* ext_http stats|flush|url */
    }
    /* ---- 订阅推送 hub（REQ-OBS-005/006）----
     * send 函数让 obs_sub_publish_events 在调用线程（可能是 worker）
     * 能直接往订阅者帧环推帧，flush 在锁内非阻塞 send。 */
    if (obs_sub_global_init(obs_control_sub_send) == NSBC_OK)
        g_sub_hub = obs_sub_global();

    /* P0-1：启动慢命令固定 worker 池与 eventfd 唤醒（在 ctx->re 上注册 g_wake_fd） */
    if (oam_slow_pool_start(ctx) != NSBC_OK) {
        llog(LOG_WARN, "oam", "control slow worker pool start failed — rollback listener");
        if (g_lfd >= 0) {
            reactor_del(ctx->re, g_lfd);
            close(g_lfd);
            g_lfd = -1;
        }
        if (g_path[0]) {
            unlink(g_path);
            g_path[0] = '\0';
        }
        if (g_sub_hub) {
            obs_sub_global_destroy();
            g_sub_hub = NULL;
        }
        return NSBC_ERR;
    }

    llog(LOG_NOTICE, "oam", "control socket on %s (registered %d commands)",
         path, cmd_count(g_cmd_reg));
    return NSBC_OK;
}

void obs_control_stop(nsbc_ctx_t *ctx)
{
    (void)ctx;
    if (g_lfd >= 0) {
        reactor_del(g_ctx->re, g_lfd);
        close(g_lfd);
        g_lfd = -1;
    }
    if (g_path[0]) {
        unlink(g_path);
        g_path[0] = '\0';
    }

    /* 先关闭所有活跃控制连接（仅 reactor owner 线程调用，每连接只关一次）：
     * reactor_del、摘除 sub、摘除 g_active_conns、close、free(c->buf)、free(pend)、free(c) */
    while (g_active_conns) {
        ctl_conn_t *c = g_active_conns;
        ctl_close_conn(c->fd, c);
    }
    g_ctl_clients = 0;

    /* 停 worker 池并 join 完毕后才 close g_wake_fd，防止 worker 退出前写已关闭 fd */
    oam_slow_pool_stop(ctx);

    if (g_sub_hub) {
        /* 所有订阅者随 control 停止一起注销 */
        obs_sub_global_destroy();
        g_sub_hub = NULL;
    }
    if (g_cmd_reg) {
        cmd_reg_destroy(g_cmd_reg);
        g_cmd_reg = NULL;
    }
}

/* §8 / REQ-OAM-008：暴露 cmd_reg 给 ESL / playback 等模块 */
cmd_reg_t *obs_control_get_cmd_reg(void) { return g_cmd_reg; }

/* init 阶段创建 cmd_registry（security/billing 等模块 init 阶段依赖它注册命令）。
 * start 阶段 obs_control_start 里有幂等检查（g_cmd_reg != NULL 则跳过 create）。 */
int obs_cmd_registry_init(struct nsbc_ctx *ctx)
{
    if (g_cmd_reg)
        return NSBC_OK;  /* 已初始化 */
    cmd_reg_create(&g_cmd_reg);
    reload_commands_register(g_cmd_reg);
    call_commands_register(g_cmd_reg, ctx);
    obs_core_commands_register(g_cmd_reg, ctx);
    ext_http_commands_register(g_cmd_reg);   /* ext_http stats|flush|url */
    llog(LOG_INFO, "oam", "cmd_registry init ready (registered %d commands)",
         cmd_count(g_cmd_reg));
    return NSBC_OK;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
