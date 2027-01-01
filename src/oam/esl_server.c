/* esl_server.c — 统一 ESL/MI Socket（Phase 2 增量 2026-10-15；2026-12-31 启用 FreeSWITCH 标准协议）
 *
 * 设计：
 *   - 复用 obs_control 的 reactor_add 模式（非阻塞 accept + epoll 多路复用）
 *   - 双监听：UDS（本机特权） + TCP（网络；密码 + 源地址准入 allow_ips 双闸门）
 *   - 连接管理：单链表维护，每个连接存 fd + 订阅位图 + 接收缓冲 + 认证状态
 *   - 命令路由：api → cmd_registry（复用 obs_control 的注册表）
 *   - 事件推送：esl_event_fire 遍历连接链表，订阅位图 & 事件位 → 推送
 *   - 非阻塞写：一次 write 完不完继续下一个连接，不阻塞
 *
 * TODO：
 *   - TLS 加密（P1，TCP 口 mTLS）
 *   - 命令哈希优化（当前线性扫描 cmd_registry，256 条内够用）
 *
 * 2026-12-31 重构（保留上面原始设计说明作历史记录，以下为本版实际架构）：
 *   - 线协议：标准 FreeSWITCH ESL（连接即发 `Content-Type: auth/request\n\n`；`command/reply`
 *     带 `Reply-Text`；`api/response` 带 `Content-Length`；事件为 `text/event-plain` 或
 *     `text/event-json` 带 `Content-Length`），同时兼容老式单行命令（`auth xxx\n`/`api xxx\n`）。
 *   - 线程模型：
 *       1) 专用 ESL I/O reactor 线程：自建 reactor_t，独占 g_conns 链表、esl_conn_t 全部字段、
 *          所有 socket 读写与 reactor_add/del/mod，连接链表遍历零锁。
 *       2) 4 个固定 worker 线程：执行 oam_exec_line（与 control.sock dispatch 同一命令集），
 *          绝不持任何锁调用 OAM 命令；单连接本地 FIFO（c->q 上限 32）+ 每连接最多 1 个在飞
 *          job 保证同一连接命令严格按序执行、响应严格按序返回。
 *       3) 跨线程通信：事件队列 g_evt_q（上限 4096）与完成队列 g_done_q（上限 1024）均为
 *          MPSC 短锁链表 + 非阻塞 eventfd（g_wake_fd）唤醒。锁内只做链表指针操作与非阻塞
 *          eventfd 写，绝无 socket I/O、绝无锁嵌套。
 *       4) UAF 根除：跨线程只传 conn_seq（uint64 单调序号）绝不传 esl_conn_t*；worker 回包
 *          由 I/O 线程按 seq 查找当前存活连接。I/O 回调内绝不 free 连接（只置 broken/close
 *          标志），统一由 reactor_wait 返回后的 sweep_conns() 清理，根除 epoll 同 batch UAF。
 *       5) 半帧根除：所有响应/事件先在内存拼成完整帧（headers + body），一次 out_append
 *          追加到 c->out（初始 16KB，硬上限 1MB）；放不下整帧或写失败则标 c->broken 并关闭
 *          整个慢消费者连接，绝不写入半帧。
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "nsbc.h"               /* Tier 1+2 系统头 + nsbc_* 基础件 + log/module/b2bua */
#include <sys/un.h>             /* Tier 3: UNIX domain socket 专用 */
#include <sys/eventfd.h>        /* eventfd */
#include <sys/time.h>           /* gettimeofday */
#include <netinet/tcp.h>        /* TCP_NODELAY */
#include <strings.h>            /* strcasecmp / strncasecmp */
#include <cjson/cJSON.h>

#include "esl.h"
#include "cmd_registry.h"
#include "reactor.h"
#include "event_bus.h"
#include "obs.h"
#include "utils.h"

/* OAM 命令执行入口（定义在 src/oam/obs_control.c，与 control.sock dispatch 同一命令集）。
 * 只允许在 worker 线程调用，绝不在 ESL I/O reactor 线程调用。 */
extern int oam_exec_line(const char *line, char *out, size_t out_cap);

/* ================================================================
 * 常量
 * ================================================================ */

#define ESL_IN_INIT_CAP      (8 * 1024)           /* 输入缓冲初始容量 8KB */
#define ESL_IN_MAX_FRAME     (1024 * 1024)        /* 单帧最大上限 1MB（含头+体） */
#define ESL_OUT_INIT_CAP     (16 * 1024)          /* 输出缓冲初始容量 16KB */
#define ESL_OUT_MAX_BACKLOG  (1024 * 1024)        /* 单连接输出积压硬上限 1MB */
#define ESL_CMD_LINE_MAX     (64 * 1024)          /* 单行裸命令最大长度 64KB */
#define ESL_EVT_PAYLOAD_MAX  (1024 * 1024)        /* 单个事件 payload 上限 1MB */
#define ESL_MAX_CLIENTS      64                   /* 默认最大并发 */
#define ESL_SUB_NAMES_MAX    128                  /* 每连接具体订阅事件名上限 */
#define ESL_SUB_NAME_LEN     64                   /* 单个订阅事件名缓冲（含 NUL） */
#define ESL_WORKER_COUNT     4                    /* OAM 命令 worker 线程数 */
#define ESL_WQ_MAX           128                  /* worker 待执行队列上限 */
#define ESL_DONE_Q_MAX       1024                 /* worker 完成结果队列软参考上限（在飞数受 inflight/bgapi_inflight 严格封顶） */
#define ESL_BGAPI_PER_CONN_MAX 8                  /* 单连接 bgapi 最大并发在飞数（独立于 api 串行 inflight） */
#define ESL_AUTH_TIMEOUT_MS  15000ULL             /* 未认证 TCP 握手超时（ms），已认证连接绝不超时 */
#define ESL_UNAUTH_TCP_MAX   32                   /* 未认证 TCP 全局硬上限（与 max_clients/2 取小，防连坐 UDS） */
#define ESL_CONN_Q_MAX       32                   /* 单连接本地待执行 FIFO 上限 */
#define ESL_EVT_Q_MAX        4096                 /* 跨线程事件队列节点上限 */
#define ESL_API_OUT_CAP      (512 * 1024)         /* oam_exec_line 输出缓冲（<1MB 帧上限） */
#define ESL_JOB_UUID_LEN     40                   /* Job-UUID 缓冲（存 32 hex + NUL） */
#define ESL_ACL_MAX_RULES    64                   /* TCP 源地址准入规则上限（超出部分忽略并告警） */
#define ESL_ACL_SPEC_MAX     1024                 /* allow_ips 原始串最大长度（含 NUL） */

/* 事件来源标记 */
#define EVT_SRC_DIRECT 0    /* ctx->esl_event_fire 直接调用（cdr.c / playback_engine 等） */
#define EVT_SRC_SYNC   1    /* event_handler_trigger 同步链 */
#define EVT_SRC_ASYNC  2    /* nsbc_event_push 异步 ring 链 */
#define EVT_SRC_OBS    3    /* obs_event 旁听钩子 */

/* ================================================================
 * 连接对象与队列节点（esl_conn_t 仅在 ESL I/O 线程访问）
 * ================================================================ */

typedef struct cmd_q_node {
    char *line;                     /* OAM 命令行（不含 api/bgapi 前缀，strdup 分配） */
    int bgapi;                      /* 1=bgapi（完成后推 BACKGROUND_JOB，不发 api/response） */
    char job_uuid[ESL_JOB_UUID_LEN];
    struct cmd_q_node *next;
} cmd_q_node_t;

typedef struct esl_conn {
    int fd;
    reactor_t *re;                  /* 所属专用 ESL reactor（仅 I/O 线程操作） */
    uint64_t seq;                   /* 连接唯一序号（单调递增，跨线程只按 seq 匹配） */
    uint32_t ev_mask;               /* 当前 epoll 关注事件掩码（避免重复 epoll_ctl MOD） */
    int is_uds;                     /* 1=UDS 连接（0600 + SO_PEERCRED root/euid 校验） */
    int authed;                     /* 1=已认证 */
    int auth_fails;                 /* 认证失败累计次数（达到 3 发送响应后关闭） */
    int close_after_flush;          /* 1=把 c->out 剩余数据发完后优雅关闭 */
    int broken;                     /* 1=写入失败或积压超 1MB，待 sweep_conns 关闭释放 */

    /* 输入流式缓冲（仅 I/O 线程） */
    char *in_buf;
    size_t in_len;                  /* 当前有效字节数 */
    size_t in_cap;                  /* 当前分配容量 */
    int in_body_mode;               /* 1=头块已定位，正在等 Content-Length 字节体到齐后整帧消费 */
    size_t in_hdr_len;              /* in_body_mode=1 时头块字节数（含空行） */
    size_t in_body_len;             /* in_body_mode=1 时 body 字节数 */

    /* 输出缓冲（仅 I/O 线程；整帧一次追加） */
    char *out;
    size_t out_len;
    size_t out_cap;

    /* 订阅状态（仅 I/O 线程） */
    int sub_mode;                   /* 0=未订阅事件, 1=plain, 2=json（后一次 event 覆盖格式） */
    int sub_all;                    /* 订阅了 ALL */
    char sub_names[ESL_SUB_NAMES_MAX][ESL_SUB_NAME_LEN];
    int sub_n;

    /* 命令本地 FIFO（仅 I/O 线程，仅 api/裸命令串行队列） */
    cmd_q_node_t *q_head;
    cmd_q_node_t *q_tail;
    int q_count;
    int inflight;                   /* 1=已有一个 api 串行 job 在 worker 池执行 */
    int bgapi_inflight;             /* 当前在 worker/done 队列中的 bgapi 并发数（仅 I/O 线程增减） */
    uint64_t accept_ms;             /* accept 时间戳（ms），仅用于未认证 TCP 握手超时 */

    struct esl_conn *next;          /* g_conns 单链表（仅 I/O 线程增删） */
} esl_conn_t;

typedef struct evt_node {
    struct evt_node *next;
    size_t name_len;
    size_t plen;
    int src;
    char data[];                    /* 布局：name[N] '\0' payload[plen] '\0'，单块 malloc */
} evt_node_t;

typedef struct done_node {
    uint64_t conn_seq;
    char *output;                   /* NUL 结尾的执行结果文本 */
    char fallback[64];              /* 内嵌应急文本：output == fallback 时不可 free(output) */
    int bgapi;
    char job_uuid[ESL_JOB_UUID_LEN];
    struct done_node *next;
} done_node_t;

typedef struct job {
    uint64_t conn_seq;              /* 发起连接的 seq（绝不存 esl_conn_t* 裸指针） */
    char *cmd_line;                 /* malloc 拷贝的命令行 */
    int bgapi;
    char job_uuid[ESL_JOB_UUID_LEN];
    done_node_t *done_pre;          /* 投递时预分配的完成节点，防完成端 OOM 丢弃导致 inflight 卡死 */
    struct job *next;
} job_t;

/* ================================================================
 * 全局状态
 * ================================================================ */

/* 配置快照（esl_start 拷贝，绝不保存调用方 password 裸指针） */
static char g_uds_path[512] = "";
static char g_tcp_addr[128] = "";
static char g_pw_buf[256] = "";
static int  g_max_clients = ESL_MAX_CLIENTS;
static cmd_reg_t *g_cmd_reg = NULL; /* 仅用于裸命令快捷识别（可选参数传入，可 NULL） */

/* ----------------------------------------------------------------
 * TCP 源地址准入（esl.allow_ips）
 *
 * 默认仅放行本机回环 + RFC1918 私网 + IPv6 回环/ULA/链路本地：即使误把
 * tcp_addr 配成 0.0.0.0:8021，公网也连不进来（密码 + 源地址双闸门）。
 *
 * 规则在 esl_start（I/O 线程启动前）一次性编译成二进制前缀，accept 热路径
 * 只做 memcmp，无解析、无 strtok_r、无内存分配。
 * ---------------------------------------------------------------- */
#define ESL_DEFAULT_ALLOW_CIDRS \
    "127.0.0.0/8,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16,::1/128,fc00::/7,fe80::/10"

typedef struct {
    int family;                     /* AF_INET / AF_INET6 */
    int bits;                       /* 前缀长度 */
    unsigned char addr[16];         /* 网络号前缀字节（IPv4 只用前 4 字节，余者置 0） */
} esl_acl_rule_t;

static esl_acl_rule_t g_acl[ESL_ACL_MAX_RULES];
static int g_acl_n = 0;             /* 有效规则数（仅 esl_start 写，I/O 线程只读） */
static int g_acl_allow_all = 0;     /* 1=显式 "any"/"*"/"all" 放行全部源 */
static char g_allow_spec[ESL_ACL_SPEC_MAX] = ESL_DEFAULT_ALLOW_CIDRS;

/* 生命周期与线程句柄 */
static pthread_mutex_t g_lc_lock = PTHREAD_MUTEX_INITIALIZER;      /* 串行化 start/stop */
static pthread_mutex_t g_ready_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_ready_cond = PTHREAD_COND_INITIALIZER;
static int g_ready = 0;
static int g_ready_rc = NSBC_ERR;

static pthread_t g_io_th;
static volatile int g_io_started = 0;     /* I/O 线程已启动且未 join（原子访问） */
static volatile int g_io_stop = 0;        /* 通知 I/O 线程退出循环（原子访问） */
static volatile int g_evt_accept = 0;     /* esl_event_fire 入口闸门（原子访问） */
static volatile int g_bus_cb_enabled = 0; /* event bus / obs hook 回调闸门（原子访问） */

static reactor_t * volatile g_esl_re = NULL; /* I/O 线程创建，esl_stop 仅调 reactor_stop */
static volatile int g_wake_fd = -1;       /* I/O 线程拥有的 eventfd（非阻塞写） */

/* 连接链表与计数（增删与 free 仅在 I/O 线程；g_client_count 原子读写供外部查询） */
static esl_conn_t *g_conns = NULL;
static volatile int g_client_count = 0;
static int g_unauth_tcp_count = 0;  /* 未认证 TCP 连接数（仅 I/O 线程读写） */
static uint64_t g_client_seq_counter = 0; /* 仅 I/O 线程递增 */

/* 事件 MPSC 队列（g_evt_q_lock 只保护链表指针/计数与非阻塞 eventfd 写，绝无 socket I/O） */
static pthread_mutex_t g_evt_q_lock = PTHREAD_MUTEX_INITIALIZER;
static evt_node_t *g_evt_q_head = NULL;
static evt_node_t *g_evt_q_tail = NULL;
static int g_evt_q_count = 0;

/* 命令完成 MPSC 队列（g_done_lock 只保护链表指针/计数与非阻塞 eventfd 写） */
static pthread_mutex_t g_done_lock = PTHREAD_MUTEX_INITIALIZER;
static done_node_t *g_done_q_head = NULL;
static done_node_t *g_done_q_tail = NULL;
static int g_done_q_count = 0;

/* worker 池队列 */
static pthread_mutex_t g_wq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_wq_cond = PTHREAD_COND_INITIALIZER;
static job_t *g_wq_head = NULL;
static job_t *g_wq_tail = NULL;
static int g_wq_count = 0;
static volatile int g_wq_stop = 0;
static pthread_t g_workers[ESL_WORKER_COUNT];
static int g_workers_num = 0;             /* 成功创建并需 join 的 worker 数（g_lc_lock 保护） */
static volatile int g_workers_started = 0;

/* 事件总线/obs hook 绑定标记 */
static int g_esl_bound_evtbus = 0;
static int g_esl_bound_async = 0;
static int g_esl_bound_obs = 0;

/* 统计计数（原子读写） */
static uint64_t g_api_total = 0;
static uint64_t g_events_fired = 0;
static uint64_t g_events_dropped = 0;

/* CDR 去重环（仅 I/O 线程访问，按 call_id 10s 窗口去重） */
#define ESL_CDR_DEDUP_N 128
static struct {
    char cid[96];
    uint64_t ts_ms;
} g_cdr_ring[ESL_CDR_DEDUP_N];
static unsigned g_cdr_ring_pos = 0;

/* ================================================================
 * 前向声明（内部辅助函数）
 * ================================================================ */

static int send_command_reply(esl_conn_t *c, const char *msg);
static int send_api_response(esl_conn_t *c, const char *body, size_t blen);
static int deliver_job_result(esl_conn_t *c, int bgapi, const char *job_uuid,
                              const char *output);
static void pump_conn_queue(esl_conn_t *c);
static void conn_close(esl_conn_t *c);
static void free_job_node(job_t *j);
static void free_done_node(done_node_t *d);
static void esl_event_fire_src(const char *name, const char *payload,
                               size_t plen, int src);

/* ================================================================
 * 事件名到位图映射（保留公开接口兼容，投递不再依赖此 8 类枚举）
 * ================================================================ */

struct evt_map { const char *name; uint32_t bit; };
static const struct evt_map g_evt_map[] = {
    { "CDR",           ESL_EVT_CDR },
    { "CHANNEL_STATE", ESL_EVT_CHANNEL_STATE },
    { "SIP_REGISTERED", ESL_EVT_SIP_REGISTERED },
    { "SIP_UNREGISTERED", ESL_EVT_SIP_UNREGISTERED },
    { "CONFIG_CHANGED", ESL_EVT_CONFIG_CHANGED },
    { "PLAYBACK_START", ESL_EVT_PLAYBACK_START },
    { "PLAYBACK_STOP",  ESL_EVT_PLAYBACK_STOP },
    { "HANGUP",         ESL_EVT_HANGUP },
    { NULL, 0 }
};

uint32_t esl_event_class_from_name(const char *name)
{
    if (!name) return 0;
    for (const struct evt_map *m = g_evt_map; m->name; m++) {
        if (strcasecmp(name, m->name) == 0) return m->bit;
    }
    return 0;
}

const char *esl_event_class_to_name(uint32_t bit)
{
    if (!bit) return NULL;
    for (const struct evt_map *m = g_evt_map; m->name; m++) {
        if (m->bit == bit) return m->name;
    }
    return NULL;
}

/* ================================================================
 * 通用小工具
 * ================================================================ */

static const char *skip_ws(const char *p)
{
    if (!p) return "";
    while (*p == ' ' || *p == '\t') ++p;
    return p;
}

static char *trim_right(char *s)
{
    if (!s) return s;
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\r' || s[n - 1] == '\n' ||
                     s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
    return s;
}

static void replace_newlines_inplace(char *s)
{
    if (!s) return;
    for (; *s; ++s) {
        if (*s == '\r' || *s == '\n') *s = ' ';
    }
}

static int is_token_cmd(const char *line, const char *kw)
{
    size_t kl = strlen(kw);
    return strncmp(line, kw, kl) == 0 &&
           (line[kl] == '\0' || line[kl] == ' ' || line[kl] == '\t');
}

/* 生成 32 位小写 hex Job-UUID（nsbc_rand_token 走 getrandom/urandom，线程安全） */
static void gen_job_uuid(char out[ESL_JOB_UUID_LEN])
{
    if (nsbc_rand_token(out, ESL_JOB_UUID_LEN, 32) == NSBC_OK) {
        return;
    }
    /* 兜底（正常不会走到）：时间戳 + 原子计数混合 */
    static uint64_t fallback_ctr = 0;
    uint64_t c = __atomic_add_fetch(&fallback_ctr, 1, __ATOMIC_RELAXED);
    uint64_t v = nsbc_now_ms() ^ (c * 0x9e3779b97f4a7c15ULL);
    snprintf(out, ESL_JOB_UUID_LEN, "%08x%08x%08x%08x",
             (unsigned)((v >> 32) & 0xffffffffu),
             (unsigned)(v & 0xffffffffu),
             (unsigned)(((v >> 16) ^ 0x5a5a5a5aULL) & 0xffffffffu),
             (unsigned)((v ^ 0xa5a5a5a5ULL) & 0xffffffffu));
}

/* 唤醒 ESL I/O 线程（非阻塞 eventfd；EAGAIN 说明已有未读唤醒，忽略） */
static void wake_io_thread(void)
{
    int fd = __atomic_load_n(&g_wake_fd, __ATOMIC_ACQUIRE);
    if (fd < 0) return;
    uint64_t one = 1;
    ssize_t n;
    do {
        n = write(fd, &one, sizeof(one));
    } while (n < 0 && errno == EINTR);
}

/* ================================================================
 * 输出缓冲与连接关闭（全部只在 ESL I/O 线程执行，无任何互斥锁）
 * ================================================================ */

/* 非阻塞刷写 c->out；返回 0 正常（可能仍有剩余等 EPOLLOUT），-1 致命错误并标 c->broken。
 * 绝不释放 c。 */
static int conn_flush(esl_conn_t *c)
{
    if (!c) return -1;
    while (c->out_len > 0) {
        ssize_t n = send(c->fd, c->out, c->out_len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n > 0) {
            size_t wn = (size_t)n;
            if (wn < c->out_len) {
                memmove(c->out, c->out + wn, c->out_len - wn);
                c->out_len -= wn;
            } else {
                c->out_len = 0;
            }
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
        c->broken = 1;
        return -1;
    }
    return 0;
}

static void conn_update_events(esl_conn_t *c)
{
    if (!c || c->broken) return;
    uint32_t want = EPOLLIN | EPOLLRDHUP | (c->out_len > 0 ? (uint32_t)EPOLLOUT : 0u);
    if (want != c->ev_mask) {
        if (reactor_mod(c->re, c->fd, want) == 0) {
            c->ev_mask = want;
        }
    }
}

/* 整帧原子追加：空间不足容纳完整帧则标 broken（绝不只写半帧），成功后及时非阻塞 flush */
static int out_append(esl_conn_t *c, const char *data, size_t len)
{
    if (!c || c->broken) return -1;
    if (len == 0) return 0;
    if (!data || len > ESL_OUT_MAX_BACKLOG ||
        c->out_len > ESL_OUT_MAX_BACKLOG - len) {
        llog(LOG_WARN, "esl",
             "slow consumer: closing fd=%d out_backlog=%zu frame=%zu (limit %d)",
             c->fd, c->out_len, len, (int)ESL_OUT_MAX_BACKLOG);
        c->broken = 1;
        return -1;
    }
    size_t need = c->out_len + len;
    if (need > c->out_cap) {
        size_t ncap = c->out_cap ? c->out_cap : ESL_OUT_INIT_CAP;
        while (ncap < need) ncap *= 2;
        char *nb = (char *)realloc(c->out, ncap);
        if (!nb) {
            c->broken = 1;
            return -1;
        }
        c->out = nb;
        c->out_cap = ncap;
    }
    memcpy(c->out + c->out_len, data, len);
    c->out_len = need;

    if (conn_flush(c) != 0 || c->broken) return -1;
    conn_update_events(c);
    return 0;
}

static void free_conn_cmd_queue(esl_conn_t *c)
{
    cmd_q_node_t *q = c->q_head;
    while (q) {
        cmd_q_node_t *next = q->next;
        free(q->line);
        free(q);
        q = next;
    }
    c->q_head = NULL;
    c->q_tail = NULL;
    c->q_count = 0;
}

/* 释放尚未挂入 reactor / g_conns 的连接对象（仅 accept 失败分支使用） */
static void free_unpublished_conn(esl_conn_t *c)
{
    if (!c) return;
    free_conn_cmd_queue(c);
    free(c->in_buf);
    free(c->out);
    free(c);
}

/* 关闭并释放连接（仅由 sweep_conns / I/O 线程停机清理调用，绝不在 reactor 回调内调用） */
static void conn_close(esl_conn_t *c)
{
    if (!c) return;
    esl_conn_t **pp = &g_conns;
    while (*pp && *pp != c) pp = &(*pp)->next;
    if (*pp) {
        *pp = c->next;
        if (c->re) reactor_del(c->re, c->fd);
        close(c->fd);
        __atomic_sub_fetch(&g_client_count, 1, __ATOMIC_RELAXED);
    }
    if (!c->is_uds && !c->authed && g_unauth_tcp_count > 0)
        g_unauth_tcp_count--;
    free_conn_cmd_queue(c);
    free(c->in_buf);
    free(c->out);
    free(c);
}

/* I/O 线程安全清扫（reactor_wait 返回后调用）：关闭 broken / close_after_flush 已排空连接 */
static void sweep_conns(void)
{
    esl_conn_t *c = g_conns;
    uint64_t now_ms = nsbc_now_ms();
    while (c) {
        esl_conn_t *next = c->next;
        /* 未认证 TCP 握手超时立即回收；已认证连接与 UDS 绝不加空闲超时 */
        if (!c->is_uds && !c->authed &&
            now_ms >= c->accept_ms && now_ms - c->accept_ms > ESL_AUTH_TIMEOUT_MS)
            c->broken = 1;
        if (c->out_len > 0 && !c->broken) conn_flush(c);
        if (c->broken || (c->close_after_flush && c->out_len == 0)) {
            conn_close(c);
        } else {
            conn_update_events(c);
        }
        c = next;
    }
}

/* ================================================================
 * 服务端标准 FreeSWITCH 帧发送（全部整帧一次 out_append）
 * ================================================================ */

static int send_framed(esl_conn_t *c, const char *ctype, const char *body, size_t blen)
{
    char hdr[192];
    int hn = snprintf(hdr, sizeof(hdr),
                      "Content-Type: %s\nContent-Length: %zu\n\n", ctype, blen);
    if (hn < 0 || (size_t)hn >= sizeof(hdr)) return -1;
    size_t hlen = (size_t)hn;
    if (blen > ESL_OUT_MAX_BACKLOG - hlen) {
        c->broken = 1;
        return -1;
    }
    size_t total = hlen + blen;
    char *frame = (char *)malloc(total ? total : 1);
    if (!frame) {
        c->broken = 1;
        return -1;
    }
    memcpy(frame, hdr, hlen);
    if (blen > 0 && body) memcpy(frame + hlen, body, blen);
    int rc = out_append(c, frame, total);
    free(frame);
    return rc;
}

static int send_command_reply(esl_conn_t *c, const char *msg)
{
    char clean[512];
    snprintf(clean, sizeof(clean), "%s", msg ? msg : "-ERR unknown");
    replace_newlines_inplace(clean); /* 防 Reply-Text 帧注入 */

    char hdr[640];
    int n = snprintf(hdr, sizeof(hdr),
                     "Content-Type: command/reply\nReply-Text: %s\n\n", clean);
    if (n < 0 || (size_t)n >= sizeof(hdr)) return -1;
    return out_append(c, hdr, (size_t)n);
}

static int send_api_response(esl_conn_t *c, const char *body, size_t blen)
{
    if (!body || blen == 0) {
        body = "+OK\n";
        blen = 4;
    }
    return send_framed(c, "api/response", body, blen);
}

/* ================================================================
 * 动态字符串构造器与 payload 解析
 * ================================================================ */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} strbuf_t;

static int sb_reserve(strbuf_t *sb, size_t extra)
{
    if (sb->len >= ESL_OUT_MAX_BACKLOG ||
        extra > ESL_OUT_MAX_BACKLOG - sb->len - 1) {
        return -1;
    }
    size_t need = sb->len + extra + 1;
    if (need <= sb->cap) return 0;
    size_t ncap = sb->cap ? sb->cap : 4096;
    while (ncap < need) ncap *= 2;
    char *nd = (char *)realloc(sb->data, ncap);
    if (!nd) return -1;
    sb->data = nd;
    sb->cap = ncap;
    return 0;
}

static int sb_append_n(strbuf_t *sb, const char *s, size_t n)
{
    if (sb_reserve(sb, n) != 0) return -1;
    if (n > 0) memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
    return 0;
}

static int sb_append_str(strbuf_t *sb, const char *s)
{
    return sb_append_n(sb, s ? s : "", s ? strlen(s) : 0);
}

/* plain 头值清洗：换行替换为空格，防止破坏头行分帧 */
static int sb_append_val_clean(strbuf_t *sb, const char *s, size_t n)
{
    if (!s) return 0;
    for (size_t i = 0; i < n; ++i) {
        char ch = (s[i] == '\r' || s[i] == '\n') ? ' ' : s[i];
        if (sb_append_n(sb, &ch, 1) != 0) return -1;
    }
    return 0;
}

static void sanitize_plain_key(char *dst, size_t dst_cap, const char *src)
{
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 1 < dst_cap; ++i) {
        unsigned char ch = (unsigned char)src[i];
        int ok = (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                 (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
        dst[j++] = ok ? (char)ch : '_';
    }
    dst[j] = '\0';
}

static int sb_append_plain_kv(strbuf_t *sb, const char *key,
                              const char *val, size_t vlen)
{
    char kbuf[256];
    sanitize_plain_key(kbuf, sizeof(kbuf), key);
    if (!kbuf[0]) return 0;
    if (sb_append_str(sb, kbuf) != 0) return -1;
    if (sb_append_str(sb, ": ") != 0) return -1;
    if (sb_append_val_clean(sb, val, vlen) != 0) return -1;
    return sb_append_str(sb, "\n");
}

typedef void (*kv_cb_fn)(const char *key, const char *val, size_t vlen, void *ud);

static int kv_key_char_ok(unsigned char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
}

/* 解析 key=value（支持 key="v 2" 引号值），key 限 [A-Za-z0-9_.-] 避免把文件路径误判为 kv */
static int parse_kv_text(const char *s, size_t len, kv_cb_fn cb, void *ud)
{
    size_t i = 0;
    int pairs = 0;
    while (i < len) {
        while (i < len && (s[i] == ' ' || s[i] == '\t' ||
                           s[i] == '\r' || s[i] == '\n')) {
            ++i;
        }
        if (i >= len) break;

        size_t ks = i;
        while (i < len && kv_key_char_ok((unsigned char)s[i])) ++i;
        size_t klen = i - ks;
        if (klen == 0 || klen >= 256 || i >= len || s[i] != '=') {
            while (i < len && s[i] != ' ' && s[i] != '\t' &&
                   s[i] != '\r' && s[i] != '\n') {
                ++i;
            }
            continue;
        }
        ++i; /* '=' */

        const char *vs;
        size_t vlen;
        if (i < len && s[i] == '"') {
            ++i;
            size_t start = i;
            while (i < len && s[i] != '"') ++i;
            vs = s + start;
            vlen = (size_t)(s + i - vs);
            if (i < len && s[i] == '"') ++i;
        } else {
            size_t start = i;
            while (i < len && s[i] != ' ' && s[i] != '\t' &&
                   s[i] != '\r' && s[i] != '\n') {
                ++i;
            }
            vs = s + start;
            vlen = i - start;
        }

        char key[256];
        memcpy(key, s + ks, klen);
        key[klen] = '\0';
        if (cb) cb(key, vs, vlen, ud);
        ++pairs;
    }
    return pairs;
}

typedef struct {
    strbuf_t *sb;
    int emitted;
} plain_kv_ud_t;

static void plain_kv_cb(const char *key, const char *val, size_t vlen, void *ud)
{
    plain_kv_ud_t *u = (plain_kv_ud_t *)ud;
    if (sb_append_plain_kv(u->sb, key, val, vlen) == 0) u->emitted++;
}

typedef struct {
    cJSON *root;
    int added;
} json_kv_ud_t;

static void json_kv_cb(const char *key, const char *val, size_t vlen, void *ud)
{
    json_kv_ud_t *u = (json_kv_ud_t *)ud;
    if (cJSON_GetObjectItem(u->root, key) != NULL) return; /* 冲突跳过 */
    char *vstr = (char *)malloc(vlen + 1);
    if (!vstr) return;
    if (vlen > 0) memcpy(vstr, val, vlen);
    vstr[vlen] = '\0';
    if (cJSON_AddStringToObject(u->root, key, vstr) != NULL) u->added++;
    free(vstr);
}

/* payload 为合法 JSON 对象则返回 cJSON*（调用方 cJSON_Delete），否则 NULL */
static cJSON *try_parse_json_object(const char *payload, size_t plen)
{
    if (!payload || plen == 0) return NULL;
    size_t i = 0;
    while (i < plen && (payload[i] == ' ' || payload[i] == '\t' ||
                        payload[i] == '\r' || payload[i] == '\n')) {
        ++i;
    }
    if (i >= plen || payload[i] != '{') return NULL;
    cJSON *root = cJSON_Parse(payload);
    if (root && !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static uint64_t wall_time_us(void)
{
    struct timeval tv;
    if (gettimeofday(&tv, NULL) != 0) return 0;
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
}

/* text/event-plain <body>：Event-Name + Event-Date-Timestamp + 字段行 + 尾部空行(\n\n) */
static int build_plain_body(const char *name, const char *payload, size_t plen,
                            strbuf_t *out_sb)
{
    memset(out_sb, 0, sizeof(*out_sb));
    char tsbuf[64];
    snprintf(tsbuf, sizeof(tsbuf), "%llu", (unsigned long long)wall_time_us());

    if (sb_append_plain_kv(out_sb, "Event-Name", name, strlen(name)) != 0 ||
        sb_append_plain_kv(out_sb, "Event-Date-Timestamp",
                           tsbuf, strlen(tsbuf)) != 0) {
        goto fail;
    }

    const char *p = payload ? payload : "";
    if (!payload) plen = 0;

    cJSON *jobj = try_parse_json_object(p, plen);
    if (jobj) {
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, jobj) {
            if (!it->string || !it->string[0]) continue;
            if (cJSON_IsString(it)) {
                const char *vs = it->valuestring ? it->valuestring : "";
                if (sb_append_plain_kv(out_sb, it->string, vs, strlen(vs)) != 0) {
                    cJSON_Delete(jobj);
                    goto fail;
                }
            } else {
                /* number / bool / 嵌套对象 / 数组：紧凑单行文本（不含换行，字符串值不带引号） */
                char *sv = cJSON_PrintUnformatted(it);
                if (sv) {
                    int rc = sb_append_plain_kv(out_sb, it->string, sv, strlen(sv));
                    cJSON_free(sv);
                    if (rc != 0) {
                        cJSON_Delete(jobj);
                        goto fail;
                    }
                }
            }
        }
        cJSON_Delete(jobj);
    } else if (plen > 0) {
        plain_kv_ud_t u;
        u.sb = out_sb;
        u.emitted = 0;
        int pairs = parse_kv_text(p, plen, plain_kv_cb, &u);
        if (pairs > 0 && u.emitted > 0) {
            if (sb_append_plain_kv(out_sb, "Detail", p, plen) != 0) goto fail;
        } else {
            if (sb_append_plain_kv(out_sb, "Text", p, plen) != 0) goto fail;
        }
    }

    /* 追加一个空行使 <body> 尾部形成 \n\n */
    if (sb_append_str(out_sb, "\n") != 0) goto fail;
    return 0;

fail:
    free(out_sb->data);
    memset(out_sb, 0, sizeof(*out_sb));
    return -1;
}

/* text/event-json <body>：合法 JSON 对象字符串（cJSON_PrintUnformatted，调用方 cJSON_free） */
static char *build_json_body(const char *name, const char *payload, size_t plen)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;

    cJSON_AddStringToObject(root, "Event-Name", name);
    cJSON_AddStringToObject(root, "event", name); /* 兼容老客户端读 event 字段 */

    cJSON *jobj = try_parse_json_object(payload, plen);
    if (jobj) {
        cJSON *it = NULL;
        cJSON_ArrayForEach(it, jobj) {
            if (!it->string || !it->string[0]) continue;
            /* 键冲突跳过：不覆盖 Event-Name / event 等已有键 */
            if (cJSON_GetObjectItem(root, it->string) != NULL) continue;
            cJSON *dup = cJSON_Duplicate(it, 1);
            if (dup) cJSON_AddItemToObject(root, it->string, dup);
        }
        cJSON_Delete(jobj);
    } else if (payload && plen > 0) {
        json_kv_ud_t u;
        u.root = root;
        u.added = 0;
        int pairs = parse_kv_text(payload, plen, json_kv_cb, &u);
        if (pairs == 0 || u.added == 0) {
            cJSON_AddStringToObject(root, "text", payload);
        }
    } else {
        cJSON_AddStringToObject(root, "text", "");
    }

    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

/* CDR 去重：同一 call_id 在 10s 窗口内只推一次（防多来源重复；仅 I/O 线程调用） */
typedef struct {
    char *cid;
    size_t cap;
} cid_kv_ud_t;

static void cid_kv_cb(const char *key, const char *val, size_t vlen, void *ud)
{
    cid_kv_ud_t *u = (cid_kv_ud_t *)ud;
    if (u->cid[0] != '\0') return;
    if (strcasecmp(key, "call_id") != 0 && strcasecmp(key, "call-id") != 0) return;
    size_t n = vlen < u->cap - 1 ? vlen : u->cap - 1;
    memcpy(u->cid, val, n);
    u->cid[n] = '\0';
}

static int cdr_is_duplicate(const char *payload, size_t plen)
{
    char cid[96] = "";
    cJSON *j = try_parse_json_object(payload, plen);
    if (j) {
        const cJSON *ci = cJSON_GetObjectItemCaseSensitive(j, "call_id");
        if (ci && cJSON_IsString(ci) && ci->valuestring) {
            snprintf(cid, sizeof(cid), "%s", ci->valuestring);
        }
        cJSON_Delete(j);
    } else if (payload && plen > 0) {
        cid_kv_ud_t u;
        u.cid = cid;
        u.cap = sizeof(cid);
        (void)parse_kv_text(payload, plen, cid_kv_cb, &u);
    }

    if (!cid[0]) return 0;
    uint64_t now = nsbc_now_ms();
    for (int i = 0; i < ESL_CDR_DEDUP_N; ++i) {
        if (g_cdr_ring[i].cid[0] && strcmp(g_cdr_ring[i].cid, cid) == 0) {
            if (now >= g_cdr_ring[i].ts_ms &&
                now - g_cdr_ring[i].ts_ms < 10000ULL) {
                return 1;
            }
        }
    }
    snprintf(g_cdr_ring[g_cdr_ring_pos].cid, sizeof(g_cdr_ring[0].cid), "%s", cid);
    g_cdr_ring[g_cdr_ring_pos].ts_ms = now;
    g_cdr_ring_pos = (g_cdr_ring_pos + 1) % ESL_CDR_DEDUP_N;
    return 0;
}

/* ================================================================
 * 订阅管理（仅 I/O 线程访问）
 * ================================================================ */

static int sub_name_find(const esl_conn_t *c, const char *name)
{
    if (!c || !name || !name[0]) return -1;
    for (int i = 0; i < c->sub_n; ++i) {
        if (strcasecmp(c->sub_names[i], name) == 0) return i;
    }
    return -1;
}

static int sub_name_add(esl_conn_t *c, const char *name)
{
    if (sub_name_find(c, name) >= 0) return 0; /* 去重 */
    if (c->sub_n >= ESL_SUB_NAMES_MAX) return -1;
    snprintf(c->sub_names[c->sub_n], ESL_SUB_NAME_LEN, "%s", name);
    c->sub_n++;
    return 1;
}

static void sub_name_remove(esl_conn_t *c, const char *name)
{
    int idx = sub_name_find(c, name);
    if (idx < 0) return;
    if (idx != c->sub_n - 1) {
        memmove(c->sub_names[idx], c->sub_names[c->sub_n - 1], ESL_SUB_NAME_LEN);
    }
    c->sub_names[c->sub_n - 1][0] = '\0';
    c->sub_n--;
}

static int conn_matches_event(const esl_conn_t *c, const char *name)
{
    if (!c || !c->authed || c->sub_mode == 0 || c->broken) return 0;
    if (c->sub_all) return 1;
    return sub_name_find(c, name) >= 0;
}

static void handle_event_cmd(esl_conn_t *c, char *line)
{
    /* line 为本次循环私有可写副本：就地切词 */
    char *p = line + 5; /* 跳过 "event" */
    p = (char *)skip_ws(p);
    char *fmt_end = p;
    while (*fmt_end && *fmt_end != ' ' && *fmt_end != '\t') ++fmt_end;
    char fmt[16];
    size_t fl = (size_t)(fmt_end - p);
    if (fl >= sizeof(fmt)) fl = sizeof(fmt) - 1;
    memcpy(fmt, p, fl);
    fmt[fl] = '\0';

    int mode = 0;
    if (strcasecmp(fmt, "plain") == 0) mode = 1;
    else if (strcasecmp(fmt, "json") == 0) mode = 2;
    if (mode == 0) {
        send_command_reply(c, "-ERR unsupported event format, use plain or json");
        return;
    }

    char *args = *fmt_end ? fmt_end : p;
    char *save = NULL;
    int saw_all = 0;
    int saw_other = 0;
    for (char *tok = strtok_r(args, " \t", &save); tok;
         tok = strtok_r(NULL, " \t", &save)) {
        if (strcasecmp(tok, "ALL") == 0) {
            c->sub_all = 1;
            saw_all = 1;
            continue;
        }
        size_t tl = strlen(tok);
        if (tl == 0 || tl >= ESL_SUB_NAME_LEN) continue;
        if (sub_name_add(c, tok) < 0) {
            send_command_reply(c, "-ERR too many event names");
            return;
        }
        saw_other = 1;
    }

    if (!saw_all && !saw_other) {
        send_command_reply(c, "-ERR no event names given");
        return;
    }

    /* 事件名集合追加、后一次 event 覆盖当前输出格式 */
    c->sub_mode = mode;
    if (saw_all && !saw_other) {
        send_command_reply(c, mode == 1 ? "+OK event plain all" : "+OK event json all");
    } else {
        send_command_reply(c, "+OK");
    }
}

static void handle_nixevent_cmd(esl_conn_t *c, char *line)
{
    char *save = NULL;
    for (char *tok = strtok_r(line + 7, " \t", &save); tok;
         tok = strtok_r(NULL, " \t", &save)) {
        if (strcasecmp(tok, "ALL") == 0) {
            c->sub_all = 0;
        } else {
            sub_name_remove(c, tok);
        }
    }
    send_command_reply(c, "+OK");
}

/* ================================================================
 * 认证（常量时间比较；UDS 0600 + SO_PEERCRED 免认证）
 * ================================================================ */

static int const_time_eq(const char *a, const char *b)
{
    size_t al = strlen(a);
    size_t bl = strlen(b);
    size_t ml = al > bl ? al : bl;
    volatile unsigned char diff = (unsigned char)(al != bl ? 1 : 0);
    for (size_t i = 0; i < ml; ++i) {
        unsigned char ca = i < al ? (unsigned char)a[i] : 0;
        unsigned char cb = i < bl ? (unsigned char)b[i] : 0;
        diff |= (unsigned char)(ca ^ cb);
    }
    return diff == 0;
}

static void handle_auth(esl_conn_t *c, const char *line)
{
    if (c->is_uds) {
        /* 本机 0600 UDS + root/euid 已授权：收到 auth 也直接放行 */
        c->authed = 1;
        c->auth_fails = 0;
        send_command_reply(c, "+OK accepted");
        return;
    }

    const char *pw = skip_ws(line + 4);
    if (g_pw_buf[0] != '\0' && const_time_eq(pw, g_pw_buf)) {
        /* TCP 认证通过即移出未认证配额计数（conn_close 依 !authed 判断不重复减） */
        if (!c->authed && g_unauth_tcp_count > 0)
            g_unauth_tcp_count--;
        c->authed = 1;
        c->auth_fails = 0;
        send_command_reply(c, "+OK accepted");
    } else {
        c->auth_fails++;
        llog(LOG_WARN, "esl", "auth failed fd=%d fails=%d",
             c->fd, c->auth_fails);
        send_command_reply(c, "-ERR invalid password");
        if (c->auth_fails >= 3) {
            /* 发送完响应后再关闭连接（由 sweep_conns 排空后关闭） */
            c->close_after_flush = 1;
        }
    }
}

/* ================================================================
 * 命令投递与结果回送（I/O 线程管理队列，worker 执行 oam_exec_line）
 * ================================================================ */

/* bgapi 完成事件：仅推给订阅了 BACKGROUND_JOB 或 ALL 的该发起连接 */
static void deliver_bgjob_event(esl_conn_t *c, const char *job_uuid,
                                const char *output)
{
    if (!c || c->broken) return;
    if (!conn_matches_event(c, "BACKGROUND_JOB")) return;

    const char *ju = job_uuid ? job_uuid : "";
    const char *out = output ? output : "";

    if (c->sub_mode == 2) {
        cJSON *o = cJSON_CreateObject();
        if (!o) return;
        cJSON_AddStringToObject(o, "Event-Name", "BACKGROUND_JOB");
        cJSON_AddStringToObject(o, "event", "BACKGROUND_JOB");
        cJSON_AddStringToObject(o, "Job-UUID", ju);
        cJSON_AddStringToObject(o, "body", out);
        char *js = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (js) {
            send_framed(c, "text/event-json", js, strlen(js));
            cJSON_free(js);
        }
    } else {
        strbuf_t sb;
        memset(&sb, 0, sizeof(sb));
        char ts[64];
        snprintf(ts, sizeof(ts), "%llu", (unsigned long long)wall_time_us());
        if (sb_append_plain_kv(&sb, "Event-Name", "BACKGROUND_JOB",
                               strlen("BACKGROUND_JOB")) == 0 &&
            sb_append_plain_kv(&sb, "Event-Date-Timestamp", ts, strlen(ts)) == 0 &&
            sb_append_plain_kv(&sb, "Job-UUID", ju, strlen(ju)) == 0 &&
            sb_append_plain_kv(&sb, "Body", out, strlen(out)) == 0 &&
            sb_append_str(&sb, "\n") == 0) {
            send_framed(c, "text/event-plain", sb.data, sb.len);
        }
        free(sb.data);
    }
}

static int deliver_job_result(esl_conn_t *c, int bgapi, const char *job_uuid,
                              const char *output)
{
    if (!c || c->broken) return -1;
    if (!bgapi) {
        return send_api_response(c, output, output ? strlen(output) : 0);
    }
    deliver_bgjob_event(c, job_uuid, output);
    return 0;
}

/* 每连接最多 1 个 api job 在 worker 池执行（inflight），保证单连接 api FIFO 严格保序。
 * bgapi 不走本队列与 inflight（见 submit_bgapi_job），避免慢 bgapi 阻塞后续 api。 */
static void pump_conn_queue(esl_conn_t *c)
{
    while (!c->inflight && c->q_head && !c->broken) {
        cmd_q_node_t *n = c->q_head;
        c->q_head = n->next;
        if (!c->q_head) c->q_tail = NULL;
        c->q_count--;

        int bgapi = n->bgapi;
        char ju[ESL_JOB_UUID_LEN];
        snprintf(ju, sizeof(ju), "%s", n->job_uuid);
        char *line = n->line;
        free(n);

        job_t *j = (job_t *)calloc(1, sizeof(*j));
        if (j) j->done_pre = (done_node_t *)calloc(1, sizeof(*j->done_pre));
        if (!j || !j->done_pre) {
            if (j) free(j->done_pre);
            free(j);
            deliver_job_result(c, bgapi, ju, "ERR out of memory\n");
            free(line);
            continue;
        }
        j->conn_seq = c->seq;
        j->cmd_line = line; /* 所有权转移给 job */
        j->bgapi = bgapi;
        snprintf(j->job_uuid, sizeof(j->job_uuid), "%s", ju);
        j->next = NULL;

        j->done_pre->conn_seq = c->seq;
        j->done_pre->bgapi = bgapi;
        snprintf(j->done_pre->job_uuid, sizeof(j->done_pre->job_uuid), "%s", ju);

        pthread_mutex_lock(&g_wq_lock);
        if (__atomic_load_n(&g_wq_stop, __ATOMIC_ACQUIRE) || g_wq_count >= ESL_WQ_MAX) {
            pthread_mutex_unlock(&g_wq_lock);
            free_job_node(j);
            deliver_job_result(c, bgapi, ju, "ERR server busy, queue full\n");
            continue;
        }
        if (g_wq_tail) g_wq_tail->next = j;
        else g_wq_head = j;
        g_wq_tail = j;
        g_wq_count++;
        pthread_cond_signal(&g_wq_cond);
        pthread_mutex_unlock(&g_wq_lock);

        c->inflight = 1;
    }
}

/* bgapi 异步并发投递：不占 api 串行 inflight 槽、不进 c->q，受单连接 bgapi_inflight 上限约束。
 * 立即回包已由 handle_line 完成；结果经 done_pre 异步推 BACKGROUND_JOB。 */
static void submit_bgapi_job(esl_conn_t *c, const char *cmdline, const char *job_uuid)
{
    if (c->bgapi_inflight >= ESL_BGAPI_PER_CONN_MAX) {
        deliver_job_result(c, 1, job_uuid, "ERR server busy, too many bgapi jobs\n");
        return;
    }

    job_t *j = (job_t *)calloc(1, sizeof(*j));
    if (j) j->done_pre = (done_node_t *)calloc(1, sizeof(*j->done_pre));
    char *line = strdup(cmdline ? cmdline : "");
    if (!j || !j->done_pre || !line) {
        free(line);
        if (j) { free(j->done_pre); free(j); }
        deliver_job_result(c, 1, job_uuid, "ERR out of memory\n");
        return;
    }
    j->conn_seq = c->seq;
    j->cmd_line = line;
    j->bgapi = 1;
    snprintf(j->job_uuid, sizeof(j->job_uuid), "%s", job_uuid ? job_uuid : "");

    j->done_pre->conn_seq = c->seq;
    j->done_pre->bgapi = 1;
    snprintf(j->done_pre->job_uuid, sizeof(j->done_pre->job_uuid), "%s", job_uuid ? job_uuid : "");

    pthread_mutex_lock(&g_wq_lock);
    if (__atomic_load_n(&g_wq_stop, __ATOMIC_ACQUIRE) || g_wq_count >= ESL_WQ_MAX) {
        pthread_mutex_unlock(&g_wq_lock);
        free_job_node(j);
        deliver_job_result(c, 1, job_uuid, "ERR server busy, queue full\n");
        return;
    }
    if (g_wq_tail) g_wq_tail->next = j;
    else g_wq_head = j;
    g_wq_tail = j;
    g_wq_count++;
    pthread_cond_signal(&g_wq_cond);
    pthread_mutex_unlock(&g_wq_lock);

    c->bgapi_inflight++;
}

static void enqueue_api_cmd(esl_conn_t *c, const char *cmdline, int bgapi,
                            const char *job_uuid)
{
    __atomic_add_fetch(&g_api_total, 1, __ATOMIC_RELAXED);

    if (c->q_count >= ESL_CONN_Q_MAX) {
        deliver_job_result(c, bgapi, job_uuid, "ERR server busy, queue full\n");
        return;
    }

    cmd_q_node_t *n = (cmd_q_node_t *)calloc(1, sizeof(*n));
    if (!n) {
        deliver_job_result(c, bgapi, job_uuid, "ERR out of memory\n");
        return;
    }
    n->line = strdup(cmdline ? cmdline : "");
    if (!n->line) {
        free(n);
        deliver_job_result(c, bgapi, job_uuid, "ERR out of memory\n");
        return;
    }
    n->bgapi = bgapi;
    if (job_uuid) snprintf(n->job_uuid, sizeof(n->job_uuid), "%s", job_uuid);

    if (c->q_tail) c->q_tail->next = n;
    else c->q_head = n;
    c->q_tail = n;
    c->q_count++;

    pump_conn_queue(c);
}

/* 裸命令行快速识别：已知 OAM 动词 / cmd_registry 注册命令（支持 originate xxx 不带 api 前缀） */
static int is_known_oam_bare_verb(const char *line)
{
    static const char *const verbs[] = {
        "originate", "hangup", "show", "status", "help", "version",
        "stats", "events", "reload", "sofia", "exec_cmd", "config.get",
        "config.set", "config.validate", NULL
    };
    const char *sp = line;
    size_t wl = 0;
    while (sp[wl] && sp[wl] != ' ' && sp[wl] != '\t' &&
           sp[wl] != ':' && wl < 64) {
        ++wl;
    }
    if (wl == 0) return 0;
    if (wl >= 5 && strncasecmp(sp, "uuid_", 5) == 0) return 1;

    char tok[64];
    size_t c = wl < sizeof(tok) - 1 ? wl : sizeof(tok) - 1;
    memcpy(tok, sp, c);
    tok[c] = '\0';
    for (int i = 0; verbs[i]; ++i) {
        if (strcmp(tok, verbs[i]) == 0) return 1;
    }
    if (g_cmd_reg && cmd_registered(g_cmd_reg, tok)) return 1;
    return 0;
}

static int is_bare_cmd_line(const char *line)
{
    if (is_token_cmd(line, "auth") || is_token_cmd(line, "api") ||
        is_token_cmd(line, "bgapi") || is_token_cmd(line, "event") ||
        is_token_cmd(line, "nixevent") || is_token_cmd(line, "noevents") ||
        is_token_cmd(line, "quit") || is_token_cmd(line, "exit") ||
        is_token_cmd(line, "sendmsg")) {
        return 1;
    }
    if (is_known_oam_bare_verb(line)) return 1;
    /* 不含 ": " 的行视为裸命令行 */
    return strstr(line, ": ") == NULL;
}

static void handle_line(esl_conn_t *c, char *line)
{
    if (!line) return;
    char *s = (char *)skip_ws(line);
    trim_right(s);
    if (!s[0]) return;

    if (strcmp(s, "quit") == 0 || strcmp(s, "exit") == 0) {
        send_command_reply(c, "+OK bye");
        c->close_after_flush = 1;
        return;
    }

    if (is_token_cmd(s, "auth")) {
        handle_auth(c, s);
        return;
    }

    /* 未认证 TCP 连接收到非 auth/quit/exit 命令一律拒绝，不执行 */
    if (!c->authed) {
        send_command_reply(c, "-ERR authentication required");
        return;
    }

    if (is_token_cmd(s, "event")) {
        handle_event_cmd(c, s);
        return;
    }
    if (is_token_cmd(s, "nixevent")) {
        handle_nixevent_cmd(c, s);
        return;
    }
    if (is_token_cmd(s, "noevents")) {
        c->sub_all = 0;
        c->sub_n = 0;
        send_command_reply(c, "+OK noevents");
        return;
    }
    if (is_token_cmd(s, "sendmsg")) {
        send_command_reply(c, "-ERR sendmsg not supported, use api <cmd>");
        return;
    }
    if (is_token_cmd(s, "api")) {
        const char *cmd = skip_ws(s + 3);
        if (!*cmd) {
            send_api_response(c, "ERR empty command\n", strlen("ERR empty command\n"));
            return;
        }
        enqueue_api_cmd(c, cmd, 0, NULL);
        return;
    }
    if (is_token_cmd(s, "bgapi")) {
        char ju[ESL_JOB_UUID_LEN];
        gen_job_uuid(ju);
        char reply[96];
        snprintf(reply, sizeof(reply), "+OK Job-UUID: %s", ju);
        send_command_reply(c, reply); /* 立即回 +OK Job-UUID */

        const char *cmd = skip_ws(s + 5);
        if (!*cmd) {
            deliver_job_result(c, 1, ju, "ERR empty command\n");
            return;
        }
        submit_bgapi_job(c, cmd, ju);
        return;
    }

    /* 兼容不带 api 前缀的常用 OAM 命令（如 originate ... / hangup ...） */
    if (is_known_oam_bare_verb(s)) {
        enqueue_api_cmd(c, s, 0, NULL);
        return;
    }

    char err[320];
    snprintf(err, sizeof(err), "-ERR unknown command: %.200s", s);
    send_command_reply(c, err);
}

/* 从 c->in_buf 头部消费 n 字节（memmove 前移剩余字节） */
static void consume_in(esl_conn_t *c, size_t n)
{
    if (n >= c->in_len) {
        c->in_len = 0;
        return;
    }
    memmove(c->in_buf, c->in_buf + n, c->in_len - n);
    c->in_len -= n;
}

/* 在 [0, in_len) 中定位头块结束空行的末尾偏移（含 \n\n 或 \r\n\r\n）；未收齐返回 0 */
static size_t find_header_block_end(const char *buf, size_t len)
{
    size_t pos = 0;
    while (pos < len) {
        const char *nl = (const char *)memchr(buf + pos, '\n', len - pos);
        if (!nl) return 0;
        size_t llen = (size_t)(nl - (buf + pos));
        size_t next = (size_t)(nl - buf) + 1;
        if (llen > 0 && buf[pos + llen - 1] == '\r') --llen;
        if (llen == 0) return next; /* 空行结束 */
        pos = next;
    }
    return 0;
}

/* 解析头块中的 Content-Length；返回 1 合法（含未携带默认 0），0 非法/超 1MB */
static int parse_content_length_header(const char *hdr, size_t hlen, long long *out_cl)
{
    *out_cl = 0;
    char *copy = (char *)malloc(hlen + 1);
    if (!copy) return 0;
    memcpy(copy, hdr, hlen);
    copy[hlen] = '\0';

    int ok = 1;
    char *save = NULL;
    for (char *ln = strtok_r(copy, "\n", &save); ln;
         ln = strtok_r(NULL, "\n", &save)) {
        trim_right(ln);
        if (!ln[0]) continue;
        char *colon = strchr(ln, ':');
        if (!colon) continue;
        *colon = '\0';
        trim_right(ln);
        char *key = (char *)skip_ws(ln);
        if (strcasecmp(key, "Content-Length") != 0) continue;

        const char *v = skip_ws(colon + 1);
        if (!*v || *v == '-' || *v == '+') {
            ok = 0;
            break;
        }
        char *endp = NULL;
        long long cl = strtoll(v, &endp, 10);
        if (endp == v) {
            ok = 0;
            break;
        }
        while (endp && (*endp == ' ' || *endp == '\t')) ++endp;
        if (!endp || *endp != '\0' || cl < 0 || cl > ESL_IN_MAX_FRAME) {
            ok = 0;
            break;
        }
        *out_cl = cl;
    }
    free(copy);
    return ok;
}

/* 流式输入解析主循环（只在 ESL I/O 线程执行）
 *
 * 规则（同时兼容 FreeSWITCH SDK 与老行命令）：
 *   1) 空行自动消费跳过；
 *   2) 裸命令行（auth/api/bgapi/event/nixevent/noevents/quit/exit/sendmsg 以及常见 OAM 命令，
 *      或不含 ": " 的行）遇到 \n 即完整执行并消费这一行；紧随其后的空行在下一轮被自动跳过，
 *      因此 `api xxx\n` 与 `api xxx\n\n` 都能精确执行一次；
 *   3) 以 `key: value` 头行开头的块组帧到空行（\n\n 或 \r\n\r\n），解析 Content-Length: N
 *      （0..1MB）后等齐 N 字节 body 再整块消费；因无裸命令行可执行，头块按规则丢弃，
 *      但严格消费精确 N 字节 body 保证后续字节流绝不错位。
 */
static void process_input(esl_conn_t *c)
{
    for (;;) {
        if (c->broken || c->close_after_flush) return;

        if (c->in_body_mode) {
            size_t need = c->in_hdr_len + c->in_body_len;
            if (c->in_len < need) return; /* 等 body 字节到齐 */
            consume_in(c, need);
            c->in_body_mode = 0;
            c->in_hdr_len = 0;
            c->in_body_len = 0;
            continue;
        }

        char *nl = (char *)memchr(c->in_buf, '\n', c->in_len);
        if (!nl) {
            if (c->in_len >= ESL_IN_MAX_FRAME) {
                send_command_reply(c, "-ERR frame too large");
                c->close_after_flush = 1;
            }
            return; /* 行未收齐，等下一次 recv */
        }

        size_t line_raw = (size_t)(nl - c->in_buf);
        size_t llen = line_raw;
        if (llen > 0 && c->in_buf[llen - 1] == '\r') --llen;
        size_t line_consume = line_raw + 1;

        if (llen == 0) {
            consume_in(c, line_consume);
            continue; /* 跳过空行（含 \r\n） */
        }

        char *line = (char *)malloc(llen + 1);
        if (!line) {
            c->broken = 1;
            return;
        }
        memcpy(line, c->in_buf, llen);
        line[llen] = '\0';

        if (is_bare_cmd_line(line)) {
            if (llen > ESL_CMD_LINE_MAX) {
                free(line);
                send_command_reply(c, "-ERR command line too long");
                c->close_after_flush = 1;
                return;
            }
            consume_in(c, line_consume);
            handle_line(c, line);
            free(line);
            if (c->close_after_flush || c->broken) return;
            continue;
        }

        /* 首行形如 `key: value`：组帧到空行，再按 Content-Length 收齐 body */
        free(line);
        size_t hdr_end = find_header_block_end(c->in_buf, c->in_len);
        if (hdr_end == 0) {
            if (c->in_len >= ESL_IN_MAX_FRAME) {
                send_command_reply(c, "-ERR frame too large");
                c->close_after_flush = 1;
            }
            return; /* 头未收齐，等更多数据 */
        }

        long long cl = 0;
        if (!parse_content_length_header(c->in_buf, hdr_end, &cl) ||
            hdr_end + (size_t)cl > ESL_IN_MAX_FRAME) {
            send_command_reply(c, "-ERR invalid Content-Length or frame too large");
            c->close_after_flush = 1;
            return;
        }

        size_t total = hdr_end + (size_t)cl;
        if (c->in_len < total) {
            c->in_body_mode = 1;
            c->in_hdr_len = hdr_end;
            c->in_body_len = (size_t)cl;
            return; /* 等 body 剩余字节 */
        }
        consume_in(c, total); /* 无裸命令的纯头块：连同精确 body 一起丢弃 */
    }
}

/* ================================================================
 * worker 池（4 线程执行 oam_exec_line；不持任何锁执行命令）
 * ================================================================ */

static void free_done_node(done_node_t *d)
{
    if (!d) return;
    if (d->output && d->output != d->fallback)
        free(d->output);
    free(d);
}

static void free_job_node(job_t *j)
{
    if (!j) return;
    free_done_node(j->done_pre);
    free(j->cmd_line);
    free(j);
}

static void *worker_main(void *arg)
{
    (void)arg;
    log_thread_attach();

    for (;;) {
        pthread_mutex_lock(&g_wq_lock);
        while (!g_wq_head && !__atomic_load_n(&g_wq_stop, __ATOMIC_ACQUIRE)) {
            pthread_cond_wait(&g_wq_cond, &g_wq_lock);
        }
        /* 停机时不再取新 job，直接退出（手头正在执行的那一条已在锁外执行完） */
        if (g_wq_stop && !g_wq_head) {
            pthread_mutex_unlock(&g_wq_lock);
            break;
        }
        if (__atomic_load_n(&g_wq_stop, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(&g_wq_lock);
            break;
        }
        job_t *j = g_wq_head;
        if (j) {
            g_wq_head = j->next;
            if (!g_wq_head) g_wq_tail = NULL;
            g_wq_count--;
        }
        pthread_mutex_unlock(&g_wq_lock);

        if (!j) continue;
        if (__atomic_load_n(&g_wq_stop, __ATOMIC_ACQUIRE)) {
            free_job_node(j);
            break;
        }

        int stopping = __atomic_load_n(&g_wq_stop, __ATOMIC_ACQUIRE);
        /* 阻塞 OAM 命令只在 worker 线程执行，且不持任何锁 */
        char *out = (char *)calloc(1, ESL_API_OUT_CAP);
        if (out && !stopping) {
            int rc = oam_exec_line(j->cmd_line, out, ESL_API_OUT_CAP);
            out[ESL_API_OUT_CAP - 1] = '\0';
            if (out[0] == '\0' && rc != NSBC_OK) {
                snprintf(out, ESL_API_OUT_CAP, "ERR command failed rc=%d\n", rc);
            }
        }

        /* 若 I/O 线程正在退出，直接释放结果不再入队（I/O 线程负责销毁全部连接并 drain done 队列） */
        if (__atomic_load_n(&g_io_stop, __ATOMIC_ACQUIRE)) {
            free(out);
            free_job_node(j);
            break;
        }

        /* R#8：使用随 job 预分配的 done_pre 并直接接管 out 所有权（零额外堆分配/strdup），
         * 入 g_done_q 不再因瞬态上限丢弃——在飞节点数已被 inflight/bgapi_inflight 严格封顶，
         * 保证每个已领取 job 恰好产生一次 process_done_q 清理 inflight/bgapi_inflight。 */
        done_node_t *d = j->done_pre;
        j->done_pre = NULL;
        d->conn_seq = j->conn_seq;
        d->bgapi = j->bgapi;
        snprintf(d->job_uuid, sizeof(d->job_uuid), "%s", j->job_uuid);
        d->next = NULL;
        if (out && !stopping) {
            d->output = out; /* 所有权移交 d，由 free_done_node 释放 */
        } else {
            free(out);
            snprintf(d->fallback, sizeof(d->fallback), "%s",
                     stopping ? "ERR server stopping\n" : "ERR out of memory\n");
            d->output = d->fallback;
        }
        free_job_node(j);

        pthread_mutex_lock(&g_done_lock);
        if (g_done_q_tail) g_done_q_tail->next = d;
        else g_done_q_head = d;
        g_done_q_tail = d;
        g_done_q_count++;
        pthread_mutex_unlock(&g_done_lock);
        wake_io_thread(); /* 非阻塞 eventfd 写 */
    }

    log_thread_detach();
    return NULL;
}

static int start_workers(void)
{
    pthread_mutex_lock(&g_wq_lock);
    g_wq_head = NULL;
    g_wq_tail = NULL;
    g_wq_count = 0;
    __atomic_store_n(&g_wq_stop, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_wq_lock);

    g_workers_num = 0;
    for (int i = 0; i < ESL_WORKER_COUNT; ++i) {
        if (pthread_create(&g_workers[i], NULL, worker_main, NULL) != 0) {
            /* 回收已创建的 worker */
            __atomic_store_n(&g_wq_stop, 1, __ATOMIC_RELEASE);
            pthread_mutex_lock(&g_wq_lock);
            pthread_cond_broadcast(&g_wq_cond);
            pthread_mutex_unlock(&g_wq_lock);
            for (int k = 0; k < g_workers_num; ++k) {
                pthread_join(g_workers[k], NULL);
            }
            g_workers_num = 0;
            __atomic_store_n(&g_workers_started, 0, __ATOMIC_RELEASE);
            return -1;
        }
        g_workers_num = i + 1;
    }
    __atomic_store_n(&g_workers_started, 1, __ATOMIC_RELEASE);
    return 0;
}

static void stop_workers(void)
{
    if (g_workers_num <= 0) {
        __atomic_store_n(&g_workers_started, 0, __ATOMIC_RELEASE);
        return;
    }
    __atomic_store_n(&g_wq_stop, 1, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_wq_lock);
    pthread_cond_broadcast(&g_wq_cond);
    pthread_mutex_unlock(&g_wq_lock);

    for (int i = 0; i < g_workers_num; ++i) {
        pthread_join(g_workers[i], NULL);
    }

    /* 释放队列里未被 worker 取走的剩余 job */
    pthread_mutex_lock(&g_wq_lock);
    job_t *j = g_wq_head;
    while (j) {
        job_t *next = j->next;
        free_job_node(j);
        j = next;
    }
    g_wq_head = NULL;
    g_wq_tail = NULL;
    g_wq_count = 0;
    pthread_mutex_unlock(&g_wq_lock);

    g_workers_num = 0;
    __atomic_store_n(&g_workers_started, 0, __ATOMIC_RELEASE);
}

/* ================================================================
 * I/O 线程完成队列与事件队列消费（仅 I/O 线程）
 * ================================================================ */

static void process_done_q(void)
{
    pthread_mutex_lock(&g_done_lock);
    done_node_t *list = g_done_q_head;
    g_done_q_head = NULL;
    g_done_q_tail = NULL;
    g_done_q_count = 0;
    pthread_mutex_unlock(&g_done_lock);

    for (done_node_t *d = list; d; ) {
        done_node_t *next = d->next;
        esl_conn_t *found = NULL;
        /* 按 conn_seq 查找当前仍存活的连接（绝不解引用 worker 保存的指针） */
        for (esl_conn_t *c = g_conns; c; c = c->next) {
            if (c->seq == d->conn_seq) {
                found = c;
                break;
            }
        }
        if (found) {
            if (d->bgapi) {
                if (found->bgapi_inflight > 0)
                    found->bgapi_inflight--;
            } else {
                found->inflight = 0;
            }
            deliver_job_result(found, d->bgapi, d->job_uuid,
                               d->output ? d->output : "");
            /* 仅 api 串行队列需要继续投递下一条；bgapi 独立并发不触发 api FIFO */
            if (!d->bgapi)
                pump_conn_queue(found);
        }
        free_done_node(d);
        d = next;
    }

    /* 兜底推动所有无在飞 job 但仍有排队命令的连接（防全局队列瞬态满后遗漏触发） */
    for (esl_conn_t *c = g_conns; c; c = c->next) {
        if (!c->inflight && c->q_head) pump_conn_queue(c);
    }
}

static void deliver_event_to_matching_conns(const char *name,
                                            const char *payload, size_t plen)
{
    int need_plain = 0;
    int need_json = 0;
    for (esl_conn_t *c = g_conns; c; c = c->next) {
        if (!conn_matches_event(c, name)) continue;
        if (c->sub_mode == 1) need_plain = 1;
        else if (c->sub_mode == 2) need_json = 1;
    }
    if (!need_plain && !need_json) return; /* 无订阅者时不构造 body，零开销 */

    strbuf_t plain_sb;
    memset(&plain_sb, 0, sizeof(plain_sb));
    char *json_body = NULL;
    size_t json_len = 0;
    int have_plain = 0;

    if (need_plain) {
        have_plain = (build_plain_body(name, payload, plen, &plain_sb) == 0);
    }
    if (need_json) {
        json_body = build_json_body(name, payload, plen);
        if (json_body) json_len = strlen(json_body);
    }

    /* out_append 不释放 c（只置 broken 标志），遍历安全；循环末尾由 sweep_conns 统一关闭 */
    for (esl_conn_t *c = g_conns; c; c = c->next) {
        if (!conn_matches_event(c, name)) continue;
        if (c->sub_mode == 1 && have_plain) {
            send_framed(c, "text/event-plain", plain_sb.data, plain_sb.len);
        } else if (c->sub_mode == 2 && json_body) {
            send_framed(c, "text/event-json", json_body, json_len);
        }
    }

    free(plain_sb.data);
    if (json_body) cJSON_free(json_body);
}

static void process_evt_q(void)
{
    pthread_mutex_lock(&g_evt_q_lock);
    evt_node_t *list = g_evt_q_head;
    g_evt_q_head = NULL;
    g_evt_q_tail = NULL;
    g_evt_q_count = 0;
    pthread_mutex_unlock(&g_evt_q_lock);

    for (evt_node_t *n = list; n; ) {
        evt_node_t *next = n->next;
        const char *name = n->data;
        const char *payload = n->data + n->name_len + 1;

        int skip = 0;
        if (strcasecmp(name, "CDR") == 0) {
            skip = cdr_is_duplicate(payload, n->plen);
        }
        if (!skip) deliver_event_to_matching_conns(name, payload, n->plen);

        free(n);
        n = next;
    }
}

/* ================================================================
 * event_bus / obs_event 绑定（回调只做非阻塞入队）
 * ================================================================ */

static int esl_sync_bus_cb(const event_context_t *ev, void *ud)
{
    (void)ud;
    if (!__atomic_load_n(&g_bus_cb_enabled, __ATOMIC_ACQUIRE)) return NSBC_OK;
    if (!ev || !ev->event_name || !ev->event_name[0]) return NSBC_OK;
    const char *payload = ev->payload ? ev->payload : "";
    size_t plen = ev->payload ? strlen(ev->payload) : 0;
    esl_event_fire_src(ev->event_name, payload, plen, EVT_SRC_SYNC);
    return NSBC_OK; /* 永不返回 NSBC_PERM_DENIED（避免拦截呼叫建立） */
}

static int esl_async_bus_cb(const event_context_t *ev, void *ud)
{
    (void)ud;
    if (!__atomic_load_n(&g_bus_cb_enabled, __ATOMIC_ACQUIRE)) return NSBC_OK;
    if (!ev || !ev->event_name || !ev->event_name[0]) return NSBC_OK;

    /* CDR 去重：b2bua 向异步 ring 推的是 START/ANSWER/END 三次紧凑分阶段 JSON，
     * 而 cdr.c 在 END 通过 ctx->esl_event_fire("CDR") 推一次完整话单 JSON（字段最全）。
     * 因此异步链上的 CDR 不重复投递，CDR 统一取 ctx 直推的完整 END 话单。 */
    if (strcasecmp(ev->event_name, "CDR") == 0) return NSBC_OK;

    const char *payload = ev->payload ? ev->payload : "";
    size_t plen = ev->payload ? strlen(ev->payload) : 0;
    esl_event_fire_src(ev->event_name, payload, plen, EVT_SRC_ASYNC);
    return NSBC_OK;
}

static void esl_obs_event_hook(const char *domain_action,
                               const char *body, size_t body_len, void *ud)
{
    (void)ud;
    if (!__atomic_load_n(&g_bus_cb_enabled, __ATOMIC_ACQUIRE)) return;
    if (!domain_action || !domain_action[0]) return;

    /* PLAYBACK 去重：playback_engine 在发 obs_event("PLAYBACK_*") 的同一位置紧接着
     * 调用 ctx->esl_event_fire("PLAYBACK_*", json/文本)。obs_event 桥跳过 PLAYBACK_*，
     * 统一采用 ctx->esl_event_fire 的结构化版本，避免一事件两推。 */
    if (strcasecmp(domain_action, "PLAYBACK_START") == 0 ||
        strcasecmp(domain_action, "PLAYBACK_STOP") == 0) {
        return;
    }

    esl_event_fire_src(domain_action, body ? body : "", body ? body_len : 0, EVT_SRC_OBS);
}

int esl_bind_event_bus(void)
{
    if (__atomic_load_n(&g_bus_cb_enabled, __ATOMIC_ACQUIRE) &&
        (g_esl_bound_evtbus || g_esl_bound_async || g_esl_bound_obs)) {
        return NSBC_OK;
    }

    __atomic_store_n(&g_bus_cb_enabled, 1, __ATOMIC_RELEASE);

    if (!g_esl_bound_evtbus) {
        int rc = event_handler_register("*", esl_sync_bus_cb, NULL);
        if (rc == NSBC_OK || rc == NSBC_EXISTS) {
            g_esl_bound_evtbus = 1;
            llog(LOG_NOTICE, "esl", "bound event_handler '*' -> kernel sync events");
        } else {
            llog(LOG_WARN, "esl", "event_handler_register '*' failed rc=%d", rc);
        }
    }

    if (!g_esl_bound_async) {
        int rc2 = event_async_register("*", esl_async_bus_cb, NULL);
        if (rc2 == NSBC_OK || rc2 == NSBC_EXISTS) {
            g_esl_bound_async = 1;
            llog(LOG_NOTICE, "esl", "bound event_async '*' -> async bus events");
        } else if (rc2 != NSBC_EXISTS) {
            llog(LOG_WARN, "esl", "event_async_register '*' rc=%d", rc2);
        }
    }

    if (!g_esl_bound_obs) {
        int rc3 = obs_event_hook_register(esl_obs_event_hook, NULL);
        if (rc3 == NSBC_OK) {
            g_esl_bound_obs = 1;
            llog(LOG_NOTICE, "esl", "bound obs_event hook -> CALL_INCOMING/ANSWERED/END");
        } else {
            llog(LOG_WARN, "esl", "obs_event_hook_register failed rc=%d", rc3);
        }
    }

    return (g_esl_bound_evtbus || g_esl_bound_async || g_esl_bound_obs)
           ? NSBC_OK : NSBC_ERR;
}

void esl_unbind_event_bus(void)
{
    /* 先关回调闸门：即使 event_async_unregister 与 drain 快照存在短暂窗口，
     * 回调也立即早退不投递；event_handler_unregister 会等 refcnt 归零。 */
    __atomic_store_n(&g_bus_cb_enabled, 0, __ATOMIC_RELEASE);

    if (g_esl_bound_evtbus) {
        event_handler_unregister("*", esl_sync_bus_cb, NULL);
        g_esl_bound_evtbus = 0;
        llog(LOG_NOTICE, "esl", "unbound event_handler '*'");
    }
    if (g_esl_bound_async) {
        event_async_unregister("*", esl_async_bus_cb, NULL);
        g_esl_bound_async = 0;
        llog(LOG_NOTICE, "esl", "unbound event_async '*'");
    }
    if (g_esl_bound_obs) {
        obs_event_hook_unregister(esl_obs_event_hook, NULL);
        g_esl_bound_obs = 0;
        llog(LOG_NOTICE, "esl", "unbound obs_event hook");
    }
}

/* 跨线程事件投递入口（呼叫线程 / drain 线程 / 其他模块均可调用，绝不阻塞、绝不写 socket） */
static void esl_event_fire_src(const char *name, const char *payload,
                               size_t plen, int src)
{
    if (!__atomic_load_n(&g_evt_accept, __ATOMIC_ACQUIRE)) return; /* 入口早退 */
    if (!name || !name[0]) return;
    if (!payload) {
        payload = "";
        plen = 0;
    }
    if (plen > ESL_EVT_PAYLOAD_MAX) {
        __atomic_add_fetch(&g_events_dropped, 1, __ATOMIC_RELAXED);
        return;
    }

    size_t nlen = strlen(name);
    if (nlen >= ESL_SUB_NAME_LEN) nlen = ESL_SUB_NAME_LEN - 1;

    /* 单块分配：结构体 + 名字 + payload（含各自 NUL 结尾） */
    size_t alloc_sz = sizeof(evt_node_t) + nlen + 1 + plen + 1;
    evt_node_t *n = (evt_node_t *)malloc(alloc_sz);
    if (!n) {
        __atomic_add_fetch(&g_events_dropped, 1, __ATOMIC_RELAXED);
        return;
    }
    n->next = NULL;
    n->name_len = nlen;
    n->plen = plen;
    n->src = src;
    memcpy(n->data, name, nlen);
    n->data[nlen] = '\0';
    if (plen > 0) memcpy(n->data + nlen + 1, payload, plen);
    n->data[nlen + 1 + plen] = '\0';

    pthread_mutex_lock(&g_evt_q_lock);
    /* 锁内复查 g_evt_accept，确保 esl_stop 关闭 g_wake_fd 后不会有残留写 fd 竞争 */
    if (!__atomic_load_n(&g_evt_accept, __ATOMIC_ACQUIRE) ||
        g_evt_q_count >= ESL_EVT_Q_MAX) {
        pthread_mutex_unlock(&g_evt_q_lock);
        free(n);
        __atomic_add_fetch(&g_events_dropped, 1, __ATOMIC_RELAXED);
        return;
    }
    if (g_evt_q_tail) g_evt_q_tail->next = n;
    else g_evt_q_head = n;
    g_evt_q_tail = n;
    g_evt_q_count++;
    wake_io_thread(); /* 非阻塞 eventfd 写，持短锁内完成消除 fd 关闭竞态 */
    pthread_mutex_unlock(&g_evt_q_lock);

    __atomic_add_fetch(&g_events_fired, 1, __ATOMIC_RELAXED);
}

void esl_event_fire(const char *name, const char *json_body, size_t json_len)
{
    esl_event_fire_src(name, json_body, json_len, EVT_SRC_DIRECT);
}

/* ================================================================
 * 流式输入 / socket reactor 回调（全部只在 I/O 线程执行）
 * ================================================================ */

static void on_conn_event(int fd, uint32_t ev, void *arg)
{
    esl_conn_t *c = (esl_conn_t *)arg;
    (void)fd;
    if (!c || c->broken) return;

    if (ev & EPOLLERR) {
        c->broken = 1;
        return;
    }

    if (ev & EPOLLOUT) {
        if (conn_flush(c) != 0 || c->broken) return;
        if (c->close_after_flush && c->out_len == 0) {
            /* 已排空，交由 reactor_wait 后的 sweep_conns 关闭（不在回调内 free） */
            return;
        }
        conn_update_events(c);
    }

    if (!(ev & (EPOLLIN | EPOLLHUP | EPOLLRDHUP))) return;

    for (;;) {
        process_input(c);
        if (c->broken || c->close_after_flush) break;

        if (c->in_len == c->in_cap) {
            if (c->in_cap >= ESL_IN_MAX_FRAME) {
                send_command_reply(c, "-ERR frame too large");
                c->close_after_flush = 1;
                break;
            }
            size_t ncap = c->in_cap * 2;
            if (ncap > ESL_IN_MAX_FRAME) ncap = ESL_IN_MAX_FRAME;
            char *nb = (char *)realloc(c->in_buf, ncap); /* 临时指针接收 realloc */
            if (!nb) {
                c->broken = 1;
                break;
            }
            c->in_buf = nb;
            c->in_cap = ncap;
        }

        ssize_t n = recv(c->fd, c->in_buf + c->in_len, c->in_cap - c->in_len,
                         MSG_DONTWAIT);
        if (n > 0) {
            c->in_len += (size_t)n;
            continue;
        }
        if (n == 0) {
            /* 对端 EOF：剩余未发响应尽量发完再关 */
            conn_flush(c);
            if (c->out_len > 0 && !c->broken) c->close_after_flush = 1;
            else c->broken = 1;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        c->broken = 1;
        break;
    }

    if (!c->broken && c->out_len > 0) conn_flush(c);
    conn_update_events(c);
}

/* ================================================================
 * TCP 源地址准入（esl.allow_ips）
 * ================================================================ */

/* 解析单条 token 并追加到 g_acl[]。非法条目/超限只告警并跳过。 */
static void acl_add_token(const char *tok)
{
    if (!tok || !*tok) return;

    if (strcasecmp(tok, "any") == 0 || strcasecmp(tok, "all") == 0 ||
        strcmp(tok, "*") == 0) {
        g_acl_allow_all = 1;
        return;
    }

    char buf[128];
    if (snprintf(buf, sizeof(buf), "%s", tok) >= (int)sizeof(buf)) {
        llog(LOG_WARN, "esl", "esl.allow_ips entry too long, ignored: %.64s...", tok);
        return;
    }

    int bits = -1;
    char *slash = strchr(buf, '/');
    if (slash) {
        *slash = '\0';
        char *endp = NULL;
        long v = strtol(slash + 1, &endp, 10);
        if (!endp || endp == slash + 1 || *endp != '\0' || v < 0 || v > 128) {
            llog(LOG_WARN, "esl", "esl.allow_ips bad prefix length, ignored: %s/%s",
                 buf, slash + 1);
            return;
        }
        bits = (int)v;
    }

    unsigned char addr[16];
    memset(addr, 0, sizeof(addr));
    int family;
    if (inet_pton(AF_INET, buf, addr) == 1) {
        family = AF_INET;
    } else if (inet_pton(AF_INET6, buf, addr) == 1) {
        family = AF_INET6;
    } else {
        llog(LOG_WARN, "esl", "esl.allow_ips invalid IP/CIDR, ignored: %s", tok);
        return;
    }

    int maxbits = (family == AF_INET) ? 32 : 128;
    if (bits < 0) bits = maxbits;
    if (bits > maxbits) {
        llog(LOG_WARN, "esl", "esl.allow_ips prefix /%d exceeds /%d for %s, ignored",
             bits, maxbits, buf);
        return;
    }

    /* 网络号归零：容忍 10.1.2.3/8 这类非规范写法，避免匹配语义与直觉不符 */
    int full = bits / 8;
    int rem = bits % 8;
    if (rem) {
        addr[full] &= (unsigned char)(0xFFu << (8 - rem));
        full++;
    }
    for (int i = full; i < (family == AF_INET ? 4 : 16); ++i) addr[i] = 0;

    if (g_acl_n >= ESL_ACL_MAX_RULES) {
        llog(LOG_WARN, "esl", "esl.allow_ips rules exceed %d, ignored: %s",
             ESL_ACL_MAX_RULES, tok);
        return;
    }

    g_acl[g_acl_n].family = family;
    g_acl[g_acl_n].bits = bits;
    memcpy(g_acl[g_acl_n].addr, addr, sizeof(addr));
    g_acl_n++;
}

/* 逗号/分号/空白分隔编译整串，返回新增规则数 */
static int acl_parse_spec(const char *spec)
{
    char buf[ESL_ACL_SPEC_MAX];
    snprintf(buf, sizeof(buf), "%s", spec);
    int before = g_acl_n;
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",; \t\r\n", &save); tok;
         tok = strtok_r(NULL, ",; \t\r\n", &save)) {
        acl_add_token(tok);
    }
    return g_acl_n - before;
}

/* esl_start 调用（I/O 线程启动前，单线程写）；空配置回退内置局域网默认集 */
static void acl_init(const char *spec)
{
    g_acl_n = 0;
    g_acl_allow_all = 0;

    if (spec && *spec) {
        snprintf(g_allow_spec, sizeof(g_allow_spec), "%s", spec);
    } else {
        snprintf(g_allow_spec, sizeof(g_allow_spec), "%s", ESL_DEFAULT_ALLOW_CIDRS);
    }

    acl_parse_spec(g_allow_spec);

    if (!g_acl_allow_all && g_acl_n == 0) {
        llog(LOG_WARN, "esl",
             "esl.allow_ips '%s' contains no valid entry, fall back to default LAN ranges",
             g_allow_spec);
        snprintf(g_allow_spec, sizeof(g_allow_spec), "%s", ESL_DEFAULT_ALLOW_CIDRS);
        acl_parse_spec(g_allow_spec);
    }

    if (g_acl_allow_all) {
        llog(LOG_WARN, "esl",
             "esl.allow_ips allows ANY source address (password is the only gate) — "
             "not recommended for internet-facing deployments");
    }
}

/* TCP 源地址是否命中允许列表（仅 I/O 线程调用；纯 memcmp，无分配无解析） */
static int acl_peer_allowed(const struct sockaddr_storage *ss)
{
    if (g_acl_allow_all) return 1;
    if (!ss) return 0;

    int family;
    unsigned char ip[16];
    memset(ip, 0, sizeof(ip));

    if (ss->ss_family == AF_INET) {
        const struct sockaddr_in *a4 = (const struct sockaddr_in *)ss;
        family = AF_INET;
        memcpy(ip, &a4->sin_addr, 4);
    } else if (ss->ss_family == AF_INET6) {
        const struct sockaddr_in6 *a6 = (const struct sockaddr_in6 *)ss;
        /* 双栈监听：[::] 上 accept 的 IPv4 客户端是 ::ffff:a.b.c.d，归一为 IPv4 再匹配，
         * 否则 127.0.0.0/8、10.0.0.0/8 等 IPv4 规则对双栈监听全部失效。 */
        if (IN6_IS_ADDR_V4MAPPED(&a6->sin6_addr)) {
            family = AF_INET;
            memcpy(ip, a6->sin6_addr.s6_addr + 12, 4);
        } else {
            family = AF_INET6;
            memcpy(ip, &a6->sin6_addr, 16);
        }
    } else {
        return 0;   /* TCP 监听只可能出现 v4/v6，未知地址族一律拒绝 */
    }

    for (int i = 0; i < g_acl_n; ++i) {
        const esl_acl_rule_t *r = &g_acl[i];
        if (r->family != family) continue;
        int full = r->bits / 8;
        int rem = r->bits % 8;
        if (full > 0 && memcmp(r->addr, ip, (size_t)full) != 0) continue;
        if (rem) {
            unsigned char mask = (unsigned char)(0xFFu << (8 - rem));
            if ((r->addr[full] & mask) != (ip[full] & mask)) continue;
        }
        return 1;
    }
    return 0;
}

/* 源地址格式化（仅日志用，热路径不调用） */
static const char *acl_peer_str(const struct sockaddr_storage *ss, char *buf, size_t cap)
{
    const void *src = NULL;
    if (ss && ss->ss_family == AF_INET)
        src = &((const struct sockaddr_in *)ss)->sin_addr;
    else if (ss && ss->ss_family == AF_INET6)
        src = &((const struct sockaddr_in6 *)ss)->sin6_addr;
    if (!src || !inet_ntop(ss->ss_family, src, buf, (socklen_t)cap))
        snprintf(buf, cap, "?");
    return buf;
}

static void on_accept_event(int fd, uint32_t ev, void *arg)
{
    (void)ev;
    int is_uds = (int)(intptr_t)arg;

    for (;;) {
        struct sockaddr_storage peer;
        socklen_t peer_len = sizeof(peer);
        memset(&peer, 0, sizeof(peer));
        int cfd = accept4(fd, (struct sockaddr *)&peer, &peer_len,
                          SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            return; /* EAGAIN / ECONNABORTED 等本轮结束 */
        }

        /* F#11：TCP 源地址准入（esl.allow_ips，默认仅回环 + RFC1918 私网）。
         * 未命中直接 close：不发 auth/request，不给扫描器任何协议指纹；
         * 日志严格限速（5s 一条汇总），防被刷爆磁盘。 */
        if (!is_uds && !acl_peer_allowed(&peer)) {
            static uint64_t s_last_acl_rej_ms = 0;
            static unsigned long s_acl_rej_cnt = 0;
            s_acl_rej_cnt++;
            uint64_t now_ms = nsbc_now_ms();
            if (now_ms >= s_last_acl_rej_ms && now_ms - s_last_acl_rej_ms >= 5000) {
                char ipbuf[64];
                llog(LOG_WARN, "esl",
                     "tcp peer %s not in esl.allow_ips, reject fd=%d (rejected=%lu)",
                     acl_peer_str(&peer, ipbuf, sizeof(ipbuf)), cfd, s_acl_rej_cnt);
                s_last_acl_rej_ms = now_ms;
                s_acl_rej_cnt = 0;
            }
            close(cfd);
            continue;
        }

        /* F#10：未认证 TCP 独立配额隔离，防占满 g_max_clients 连坐本机 UDS 管理口 */
        if (!is_uds) {
            int unauth_cap = g_max_clients / 2;
            if (unauth_cap > ESL_UNAUTH_TCP_MAX) unauth_cap = ESL_UNAUTH_TCP_MAX;
            if (unauth_cap < 1) unauth_cap = 1;
            if (g_unauth_tcp_count >= unauth_cap) {
                static uint64_t s_last_rej_ms = 0;
                uint64_t now_ms = nsbc_now_ms();
                if (now_ms >= s_last_rej_ms && now_ms - s_last_rej_ms >= 5000) {
                    s_last_rej_ms = now_ms;
                    llog(LOG_WARN, "esl",
                         "unauth tcp limit (%d) reached, reject fd=%d",
                         unauth_cap, cfd);
                }
                close(cfd);
                continue;
            }
        }

        if (g_client_count >= g_max_clients) {
            llog(LOG_WARN, "esl", "max clients (%d) reached, reject fd=%d",
                 g_max_clients, cfd);
            close(cfd);
            continue;
        }

        esl_conn_t *c = (esl_conn_t *)calloc(1, sizeof(*c));
        if (!c) {
            close(cfd);
            return;
        }
        c->fd = cfd;
        c->re = __atomic_load_n(&g_esl_re, __ATOMIC_ACQUIRE);
        c->is_uds = is_uds ? 1 : 0;
        c->ev_mask = EPOLLIN | EPOLLRDHUP;
        c->in_cap = ESL_IN_INIT_CAP;
        c->in_buf = (char *)malloc(c->in_cap);
        c->out_cap = ESL_OUT_INIT_CAP;
        c->out = (char *)malloc(c->out_cap);
        if (!c->in_buf || !c->out || !c->re) {
            free_unpublished_conn(c);
            close(cfd);
            return;
        }

        c->seq = ++g_client_seq_counter;
        if (c->seq == 0) c->seq = ++g_client_seq_counter;

        if (is_uds) {
            /* UDS：0600 文件权限 + SO_PEERCRED uid==0 或 geteuid() 双重确认预认证 */
            struct ucred uc;
            socklen_t ulen = sizeof(uc);
            memset(&uc, 0, sizeof(uc));
            if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &uc, &ulen) == 0 &&
                (uc.uid == 0 || uc.uid == geteuid())) {
                c->authed = 1;
            } else {
                llog(LOG_WARN, "esl",
                     "UDS peer credential rejected uid=%u (close)", (unsigned)uc.uid);
                free_unpublished_conn(c);
                close(cfd);
                continue;
            }
        } else {
            int one = 1;
            setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        }

        if (reactor_add(c->re, cfd, EPOLLIN | EPOLLRDHUP,
                        on_conn_event, c) != NSBC_OK) {
            free_unpublished_conn(c);
            close(cfd);
            return;
        }

        c->next = g_conns;
        g_conns = c;
        c->accept_ms = nsbc_now_ms();
        if (!c->is_uds && !c->authed)
            g_unauth_tcp_count++;
        __atomic_add_fetch(&g_client_count, 1, __ATOMIC_RELAXED);

        /* 标准 FreeSWITCH ESL 问候（替代旧的非标准 +OK banner） */
        static const char greet[] = "Content-Type: auth/request\n\n";
        out_append(c, greet, sizeof(greet) - 1);

        llog(LOG_INFO, "esl", "client connected fd=%d uds=%d authed=%d total=%d",
             cfd, c->is_uds, c->authed, (int)g_client_count);
    }
}

static void on_wake_event(int fd, uint32_t ev, void *arg)
{
    (void)ev;
    (void)arg;

    /* 排空 eventfd 计数 */
    uint64_t val = 0;
    for (;;) {
        ssize_t n = read(fd, &val, sizeof(val));
        if (n == (ssize_t)sizeof(val)) continue;
        if (n < 0 && errno == EINTR) continue;
        break;
    }

    if (__atomic_load_n(&g_io_stop, __ATOMIC_ACQUIRE)) return;

    process_done_q();
    process_evt_q();
}

/* ================================================================
 * 监听器创建（仅 I/O 线程）
 * ================================================================ */

static int is_off_value(const char *s)
{
    return !s || !s[0] || strcasecmp(s, "off") == 0 || strcasecmp(s, "none") == 0;
}

static int make_listen_unix(const char *path, int *bound_out)
{
    if (bound_out) *bound_out = 0;
    if (is_off_value(path)) return -1;

    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    if (strlen(path) >= sizeof(sa.sun_path)) {
        llog(LOG_ERR, "esl", "UDS path too long: %s", path);
        return -1;
    }

    /* 自动创建父目录（如 /var/run/nsbc） */
    char dup[512];
    snprintf(dup, sizeof(dup), "%s", path);
    char *slash = strrchr(dup, '/');
    if (slash && slash != dup) {
        *slash = '\0';
        mkdir_p(dup);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    /* 清理残留 socket 文件，但绝不误删非 socket 文件 */
    struct stat st;
    if (lstat(path, &st) == 0) {
        if (!S_ISSOCK(st.st_mode)) {
            llog(LOG_WARN, "esl", "refuse to unlink non-socket file %s", path);
            close(fd);
            return -1;
        }
        unlink(path);
    }

    snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", path);
    sa.sun_family = AF_UNIX;
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        llog(LOG_ERR, "esl", "UDS bind failed %s errno=%d", path, errno);
        close(fd);
        return -1;
    }
    if (bound_out) *bound_out = 1;
    chmod(path, 0600);
    if (listen(fd, 128) != 0) {
        close(fd);
        unlink(path);
        if (bound_out) *bound_out = 0;
        return -1;
    }
    return fd;
}

/* 解析端口号字符串（1..65535，允许 0 供测试临时端口）；非法返回 -1 */
static int parse_port_num(const char *s)
{
    if (!s || !*s) return -1;
    for (const char *p = s; *p; ++p) {
        if (*p < '0' || *p > '9') return -1;
    }
    long v = strtol(s, NULL, 10);
    if (v < 0 || v > 65535) return -1;
    return (int)v;
}

static int make_listen_tcp(const char *addr)
{
    if (is_off_value(addr)) return -1;

    char host[128];
    host[0] = '\0';
    int port = 8021;

    if (addr[0] == '[') {
        /* IPv6 方括号格式 [addr]:port */
        const char *rb = strchr(addr, ']');
        if (!rb) return -1;
        size_t hl = (size_t)(rb - addr - 1);
        if (hl == 0 || hl >= sizeof(host)) return -1;
        memcpy(host, addr + 1, hl);
        host[hl] = '\0';
        if (rb[1] == ':') {
            port = parse_port_num(rb + 2);
            if (port < 0) return -1;
        }
    } else {
        const char *colon = strrchr(addr, ':');
        if (colon && strchr(addr, ':') == colon) {
            size_t hl = (size_t)(colon - addr);
            if (hl >= sizeof(host)) return -1;
            memcpy(host, addr, hl);
            host[hl] = '\0';
            port = parse_port_num(colon + 1);
            if (port < 0) return -1;
        } else {
            /* 无冒号 IPv4 / 纯主机名，或裸 IPv6（多冒号）使用默认端口 8021 */
            size_t hl = strlen(addr);
            if (hl >= sizeof(host)) return -1;
            memcpy(host, addr, hl + 1);
        }
    }

    if (strcasecmp(host, "localhost") == 0) {
        snprintf(host, sizeof(host), "127.0.0.1");
    }

    struct sockaddr_in sa4;
    struct sockaddr_in6 sa6;
    memset(&sa4, 0, sizeof(sa4));
    memset(&sa6, 0, sizeof(sa6));

    int is_v4 = 0;
    int is_v6 = 0;
    if (host[0] == '\0') {
        /* 空 host（如 ":8021"）绑定 0.0.0.0（TCP 仍强制密码） */
        sa4.sin_family = AF_INET;
        sa4.sin_addr.s_addr = htonl(INADDR_ANY);
        is_v4 = 1;
    } else if (inet_pton(AF_INET, host, &sa4.sin_addr) == 1) {
        sa4.sin_family = AF_INET;
        is_v4 = 1;
    } else if (inet_pton(AF_INET6, host, &sa6.sin6_addr) == 1) {
        sa6.sin6_family = AF_INET6;
        is_v6 = 1;
    } else {
        /* 只允许数字 IP 与 localhost，绝不用 getaddrinfo 阻塞 DNS */
        llog(LOG_ERR, "esl",
             "tcp_addr host '%s' not numeric IPv4/IPv6 (use ip:port or [v6]:port)", host);
        return -1;
    }

    int af = is_v4 ? AF_INET : AF_INET6;
    int fd = socket(af, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    int opt = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    int brc;
    if (is_v4) {
        sa4.sin_port = htons((uint16_t)port);
        brc = bind(fd, (struct sockaddr *)&sa4, sizeof(sa4));
    } else {
        (void)is_v6;
        sa6.sin6_port = htons((uint16_t)port);
        brc = bind(fd, (struct sockaddr *)&sa6, sizeof(sa6));
    }
    if (brc != 0) {
        llog(LOG_ERR, "esl", "TCP bind failed %s:%d errno=%d", host, port, errno);
        close(fd);
        return -1;
    }
    if (listen(fd, 128) != 0) {
        llog(LOG_ERR, "esl", "TCP listen failed %s:%d errno=%d", host, port, errno);
        close(fd);
        return -1;
    }
    return fd;
}

/* ================================================================
 * 专用 ESL I/O 线程
 * ================================================================ */

static void free_all_conns_io(void)
{
    esl_conn_t *c = g_conns;
    while (c) {
        esl_conn_t *next = c->next;
        /* c 尚未被 free：直接从链表摘下并释放（不重复调 conn_close 扫链表） */
        if (c->re) reactor_del(c->re, c->fd);
        close(c->fd);
        free_conn_cmd_queue(c);
        free(c->in_buf);
        free(c->out);
        free(c);
        c = next;
    }
    g_conns = NULL;
    g_unauth_tcp_count = 0;
    __atomic_store_n(&g_client_count, 0, __ATOMIC_RELEASE);
}

static void drain_event_queue_all(void)
{
    pthread_mutex_lock(&g_evt_q_lock);
    evt_node_t *n = g_evt_q_head;
    while (n) {
        evt_node_t *next = n->next;
        free(n);
        n = next;
    }
    g_evt_q_head = NULL;
    g_evt_q_tail = NULL;
    g_evt_q_count = 0;
    pthread_mutex_unlock(&g_evt_q_lock);
}

static void drain_done_queue_all(void)
{
    pthread_mutex_lock(&g_done_lock);
    done_node_t *d = g_done_q_head;
    while (d) {
        done_node_t *next = d->next;
        free_done_node(d);
        d = next;
    }
    g_done_q_head = NULL;
    g_done_q_tail = NULL;
    g_done_q_count = 0;
    pthread_mutex_unlock(&g_done_lock);
}

static void *io_thread_main(void *arg)
{
    (void)arg;
    reactor_t *re = NULL;
    int wfd = -1;
    int uds_fd = -1;
    int tcp_fd = -1;
    int uds_bound = 0;
    int rc = NSBC_ERR;

    log_thread_attach();

    /* 自建专用 reactor 并绑定当前线程为 owner；reactor_add/del/mod 只在本线程调用 */
    re = reactor_create(1024);
    if (!re) goto cleanup;
    reactor_bind_owner_current(re);
    __atomic_store_n(&g_esl_re, re, __ATOMIC_RELEASE);

    wfd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wfd < 0 || reactor_add(re, wfd, EPOLLIN, on_wake_event, NULL) != NSBC_OK) {
        goto cleanup;
    }
    __atomic_store_n(&g_wake_fd, wfd, __ATOMIC_RELEASE);

    /* UDS listener */
    if (!is_off_value(g_uds_path)) {
        int uds_fd_raw = make_listen_unix(g_uds_path, &uds_bound);
        if (uds_fd_raw >= 0) {
            if (reactor_add(re, uds_fd_raw, EPOLLIN, on_accept_event,
                            (void *)(intptr_t)1) == NSBC_OK) {
                uds_fd = uds_fd_raw;
                llog(LOG_NOTICE, "esl", "UDS listener ready on %s (0600)", g_uds_path);
            } else {
                close(uds_fd_raw);
                if (uds_bound) unlink(g_uds_path);
                uds_bound = 0;
                llog(LOG_WARN, "esl", "UDS reactor_add failed %s", g_uds_path);
            }
        } else {
            llog(LOG_WARN, "esl", "UDS listener create failed: %s", g_uds_path);
        }
    }

    /* TCP listener：安全红线——未配置密码绝不启动 TCP */
    if (!is_off_value(g_tcp_addr)) {
        if (g_pw_buf[0] == '\0') {
            llog(LOG_WARN, "esl", "TCP listener disabled: esl.password not configured");
        } else {
            int tcp_fd_raw = make_listen_tcp(g_tcp_addr);
            if (tcp_fd_raw >= 0) {
                if (reactor_add(re, tcp_fd_raw, EPOLLIN, on_accept_event,
                                (void *)(intptr_t)0) == NSBC_OK) {
                    tcp_fd = tcp_fd_raw;
                    llog(LOG_NOTICE, "esl", "TCP listener ready on %s", g_tcp_addr);
                } else {
                    close(tcp_fd_raw);
                    llog(LOG_WARN, "esl", "TCP reactor_add failed %s", g_tcp_addr);
                }
            } else {
                llog(LOG_WARN, "esl", "TCP listener create failed: %s", g_tcp_addr);
            }
        }
    }

    if (uds_fd < 0 && tcp_fd < 0) {
        llog(LOG_ERR, "esl", "no listener available (UDS & TCP both failed/disabled)");
        goto cleanup;
    }

    rc = NSBC_OK;
    pthread_mutex_lock(&g_ready_lock);
    g_ready = 1;
    g_ready_rc = NSBC_OK;
    pthread_cond_signal(&g_ready_cond);
    pthread_mutex_unlock(&g_ready_lock);

    while (!__atomic_load_n(&g_io_stop, __ATOMIC_ACQUIRE)) {
        reactor_wait(re, 200);
        sweep_conns(); /* 在回调外统一关闭 broken / close_after_flush 连接 */
    }

cleanup:
    /* 全部清理仍在 I/O 线程内、reactor_wait 未激活时执行 */
    free_all_conns_io();

    if (uds_fd >= 0) {
        reactor_del(re, uds_fd);
        close(uds_fd);
    }
    if (tcp_fd >= 0) {
        reactor_del(re, tcp_fd);
        close(tcp_fd);
    }
    if (uds_bound && g_uds_path[0]) {
        struct stat st;
        if (lstat(g_uds_path, &st) == 0 && S_ISSOCK(st.st_mode)) unlink(g_uds_path);
    }

    /* I/O 线程统一释放残留跨线程队列（此时 worker 已 join、g_evt_accept=0） */
    drain_event_queue_all();
    drain_done_queue_all();

    if (wfd >= 0) {
        reactor_del(re, wfd);
        close(wfd);
    }
    __atomic_store_n(&g_wake_fd, -1, __ATOMIC_RELEASE);

    if (re) {
        reactor_mark_loop_exited(re);
        reactor_destroy(re);
    }
    __atomic_store_n(&g_esl_re, NULL, __ATOMIC_RELEASE);

    if (rc != NSBC_OK) {
        pthread_mutex_lock(&g_ready_lock);
        g_ready = 1;
        g_ready_rc = NSBC_ERR;
        pthread_cond_signal(&g_ready_cond);
        pthread_mutex_unlock(&g_ready_lock);
    }

    log_thread_detach();
    return NULL;
}

/* ================================================================
 * 公开生命周期
 * ================================================================ */

nsbc_rc_t esl_start(void *reactor, const esl_cfg_t *cfg, cmd_reg_t *reg)
{
    /* reactor / reg 参数保留 ABI 兼容：内部自建 reactor，api 经 oam_exec_line 执行；
     * reg 若传入则仅用于裸命令快捷识别。 */
    (void)reactor;

    pthread_mutex_lock(&g_lc_lock);
    if (g_io_started || g_workers_started) {
        pthread_mutex_unlock(&g_lc_lock);
        return NSBC_OK; /* 幂等 */
    }

    if (cfg) {
        snprintf(g_uds_path, sizeof(g_uds_path), "%s",
                 cfg->uds_path ? cfg->uds_path : "/var/run/nsbc/esl.sock");
        snprintf(g_tcp_addr, sizeof(g_tcp_addr), "%s",
                 cfg->tcp_addr ? cfg->tcp_addr : "127.0.0.1:8021");
        snprintf(g_pw_buf, sizeof(g_pw_buf), "%s",
                 cfg->password ? cfg->password : "");
        g_max_clients = cfg->max_clients > 0 ? cfg->max_clients : ESL_MAX_CLIENTS;
    } else {
        snprintf(g_uds_path, sizeof(g_uds_path), "/var/run/nsbc/esl.sock");
        snprintf(g_tcp_addr, sizeof(g_tcp_addr), "127.0.0.1:8021");
        g_pw_buf[0] = '\0';
        g_max_clients = ESL_MAX_CLIENTS;
    }
    if (g_max_clients > 4096) g_max_clients = 4096;
    g_cmd_reg = reg;

    /* TCP 源地址准入表在 I/O 线程启动前一次性编译（此后 I/O 线程只读） */
    acl_init(cfg ? cfg->allow_ips : NULL);

    /* 复位运行期状态与残留队列（上次 stop 已清理，防御性保证重入干净） */
    drain_event_queue_all();
    drain_done_queue_all();
    g_cdr_ring_pos = 0;
    memset(g_cdr_ring, 0, sizeof(g_cdr_ring));
    __atomic_store_n(&g_io_stop, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_evt_accept, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_bus_cb_enabled, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wake_fd, -1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_esl_re, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_client_count, 0, __ATOMIC_RELEASE);
    g_unauth_tcp_count = 0;
    g_client_seq_counter = 0;
    g_ready = 0;
    g_ready_rc = NSBC_ERR;

    if (start_workers() != 0) {
        pthread_mutex_unlock(&g_lc_lock);
        llog(LOG_ERR, "esl", "failed to start worker pool");
        return NSBC_ERR;
    }

    if (pthread_create(&g_io_th, NULL, io_thread_main, NULL) != 0) {
        stop_workers();
        pthread_mutex_unlock(&g_lc_lock);
        llog(LOG_ERR, "esl", "pthread_create ESL I/O thread failed");
        return NSBC_ERR;
    }

    /* 用 pthread_cond_timedwait 等待 I/O 线程初始化结果，最多等 3 秒防卡死 oam_start */
    struct timespec abst;
    clock_gettime(CLOCK_REALTIME, &abst);
    abst.tv_sec += 3;

    pthread_mutex_lock(&g_ready_lock);
    while (!g_ready) {
        int wrc = pthread_cond_timedwait(&g_ready_cond, &g_ready_lock, &abst);
        if (wrc == ETIMEDOUT) break;
    }
    int ok = (g_ready && g_ready_rc == NSBC_OK);
    pthread_mutex_unlock(&g_ready_lock);

    if (!ok) {
        __atomic_store_n(&g_io_stop, 1, __ATOMIC_RELEASE);
        reactor_t *re = __atomic_load_n(&g_esl_re, __ATOMIC_ACQUIRE);
        if (re) reactor_stop(re);
        wake_io_thread();
        pthread_join(g_io_th, NULL);
        stop_workers();
        __atomic_store_n(&g_io_started, 0, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_lc_lock);
        llog(LOG_ERR, "esl", "ESL I/O thread init failed or timed out");
        return NSBC_ERR;
    }

    __atomic_store_n(&g_io_started, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&g_evt_accept, 1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_lc_lock);

    llog(LOG_NOTICE, "esl",
         "ESL started: uds=%s tcp=%s max_clients=%d password_set=%d",
         g_uds_path[0] ? g_uds_path : "(off)",
         (g_tcp_addr[0] && g_pw_buf[0]) ? g_tcp_addr : "(off/no-password)",
         g_max_clients, g_pw_buf[0] ? 1 : 0);
    llog(LOG_NOTICE, "esl", "ESL tcp allow_ips: %s (rules=%d allow_all=%d)",
         g_allow_spec, g_acl_n, g_acl_allow_all);
    return NSBC_OK;
}

void esl_stop(void)
{
    pthread_mutex_lock(&g_lc_lock);

    /* 1. 立即关闭事件与总线投递闸门并解绑 hook（防 UAF、防新事件入队） */
    __atomic_store_n(&g_bus_cb_enabled, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_evt_q_lock);
    __atomic_store_n(&g_evt_accept, 0, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_evt_q_lock);
    esl_unbind_event_bus();

    /* 2. 先停 worker 池并 join（worker 最多跑完手头当前这一条 oam_exec_line）。
     *    此间 I/O 线程仍在运行，g_wake_fd 尚未关闭，worker 若投递在飞结果也安全。 */
    stop_workers();

    /* 3. 再停 I/O 线程：由 I/O 线程自己关闭所有连接、listener、eventfd、残留队列和 reactor */
    if (g_io_started) {
        __atomic_store_n(&g_io_stop, 1, __ATOMIC_RELEASE);
        reactor_t *re = __atomic_load_n(&g_esl_re, __ATOMIC_ACQUIRE);
        if (re) reactor_stop(re); /* 线程安全，内部 eventfd 唤醒 reactor_wait */
        wake_io_thread();
        pthread_join(g_io_th, NULL);
        __atomic_store_n(&g_io_started, 0, __ATOMIC_RELEASE);
    }

    pthread_mutex_unlock(&g_lc_lock);

    llog(LOG_NOTICE, "esl", "stopped (events_fired=%llu api_calls=%llu dropped=%llu)",
         (unsigned long long)__atomic_load_n(&g_events_fired, __ATOMIC_RELAXED),
         (unsigned long long)__atomic_load_n(&g_api_total, __ATOMIC_RELAXED),
         (unsigned long long)__atomic_load_n(&g_events_dropped, __ATOMIC_RELAXED));
}

/* ================================================================
 * 查询接口与便捷命令注册
 * ================================================================ */

int esl_client_count(void)
{
    return __atomic_load_n(&g_client_count, __ATOMIC_RELAXED);
}

uint64_t esl_event_total_fired(void)
{
    return __atomic_load_n(&g_events_fired, __ATOMIC_RELAXED);
}

uint64_t esl_api_total_calls(void)
{
    return __atomic_load_n(&g_api_total, __ATOMIC_RELAXED);
}

int esl_register_cmd(cmd_reg_t *reg, const cmd_desc_t *desc)
{
    if (!reg || !desc) return NSBC_INVAL;
    return cmd_register(reg, desc);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
