#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "sip_transport.h"
#include "sip_build.h"
#include "net_mmsg.h"
#include "net_sock.h"
#include "tcp_framer.h"
#include "tls_io.h"
#include "log.h"
#include "nsbc_atomic.h"  /* sat_add / sat_sub — tr_conn_t refcount */
#include "obs_sub.h"       /* obs_sub_publish_log — siptrace 同时推送给 UDS 订阅者 */
#include "sip_profile.h"   /* sip_profile_at / sip_profile_count */
#include "ws_listener.h"
#include "security.h"     /* ban_is_banned / security_check_ip — reactor 层前置黑名单检查 */
#include <unistd.h>       /* write() */
#include <pthread.h>      /* pthread_mutex_lock/unlock */

/* reactor 线程内本地接收端口传递（b2bua.c 写入，sip_tr_send 读取，
 * 同一 epoll 线程内同步执行）。定义在此文件：sip_transport 是核心公共模块，
 * 保证其他模块（b2bua.c）可以 extern 引用。 */
__thread uint16_t g_rx_local_port = 0;
/* 配对线程变量：入向 INVITE 的 proto（UDP/TCP/TLS/WS/WSS）。
 * sig_ws_bridge_rx → b2b_on_rx 传入 proto=WSS，但 b2b_server_tu /
 * endpoint_registry 分发路径签名里没有 proto 参数，所以和 g_rx_local_port
 * 一样用 __thread 传递。sip_tr_proto_t 枚举定义在 sip_transport.h。 */
__thread sip_tr_proto_t g_rx_proto = SIP_TR_UDP;

/* ------------------------------------------------------------------ */
/* SIP trace 全局开关（类似 FreeSWITCH sofia global siptrace）
 *
 * volatile int — 读端只做一次缓存行读取，接近零开销；
 * 写端由 UDS 命令 "sofia global siptrace on/off" 触发。 */
static volatile int g_sip_trace = 0;

void sip_tr_set_trace(int on) { g_sip_trace = on ? 1 : 0; }
int  sip_tr_get_trace(void)   { return g_sip_trace; }

/* 前向声明 — sip_tr_rx_trace 在下面调用 sip_trace_dump */
static void sip_trace_dump(const char *tag, int dir,
                           const char *peer_ip, uint16_t peer_port,
                           const char *buf, size_t len);

/* WS/WSS RX trace hook — signaling.c:sig_ws_bridge_rx 调
 * proto = SIP_TR_WS 或 SIP_TR_WSS */
void sip_tr_rx_trace(int proto, const char *peer_ip, uint16_t peer_port,
                     const char *buf, size_t len)
{
    if (!g_sip_trace) return;
    const char *ptag = (proto == SIP_TR_WSS) ? "WSS" : "WS";
    sip_trace_dump(ptag, 0, peer_ip, peer_port, buf, len);
}

/* SIP trace — 原始文本 dump，双通道输出：
 *   1) llog(LOG_DEBUG "siptrace") → 日志文件（tail -f 看）
 *   2) obs_sub_publish_log         → UDS 订阅推送（client 发 "sub log" 即可实时收）
 * 长包截断到 4KB。关闭 g_sip_trace 后零开销。 */
static void sip_trace_dump(const char *tag, int dir,
                           const char *peer_ip, uint16_t peer_port,
                           const char *buf, size_t len)
{
    if (!g_sip_trace) return;
    const size_t MAX_SHOW = 4096;
    const size_t show = len > MAX_SHOW ? MAX_SHOW : len;
    const char *d = dir > 0 ? "TX->" : "<-RX";

    /* 双通道，互不影响：
     *   1) llog(LOG_DEBUG "siptrace") → 日志文件（默认 INFO 级别不显示）
     *   2) obs_sub_publish_trace       → 独立 topic "trace"
     *      （客户端需显式 sub trace，不污染 log topic） */
    llog(LOG_DEBUG, "siptrace",
         "%s %s %s:%u (%zuB%s)\n%.*s",
         d, tag, peer_ip ? peer_ip : "-", (unsigned)peer_port,
         len, len > show ? " truncated" : "",
         (int)show, buf);
    obs_sub_publish_trace(
         "siptrace %s %s %s:%u (%zuB%s)\n%.*s\n",
         d, tag, peer_ip ? peer_ip : "-", (unsigned)peer_port,
         len, len > show ? " truncated" : "",
         (int)show, buf);
}

/* 从 AF_UNSPEC nsbc_sa_t padding 提取 ws_conn* — signaling.c 定义 */
void *sig_ws_bridge_conn_from_sa(const nsbc_sa_t *sa);

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <alloca.h>
#include <sys/socket.h>
#include <arpa/inet.h>   /* inet_addr / INADDR_ANY */

/* ------------------------------------------------------------------ */
/* UDP CL 预筛（RFC3261 §18.3 / REQ-SIP-017）                          */
/* ------------------------------------------------------------------ */
udp_cl_rc_t sip_udp_cl_check(const char *buf, size_t len, size_t max_msg)
{
    if (len > max_msg)
        return UDP_CL_DROP;
    /* 定位头/体分隔 */
    const char *sep = NULL;
    for (size_t i = 0; i + 3 < len; ++i) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' &&
            buf[i + 3] == '\n') {
            sep = buf + i;
            break;
        }
        if (buf[i] == '\n' && buf[i + 1] == '\n') {
            sep = buf + i;
            break;
        }
    }
    if (!sep)
        return UDP_CL_OK; /* 无头体分隔：无 body 口径 */
    /* 头区大小写不敏感扫 Content-Length（仅一行，折叠不在此处理） */
    int cl_seen = 0;
    long cl = 0;
    const char *p = buf;
    while (p < sep) {
        const char *eol = memchr(p, '\n', (size_t)(sep - p));
        if (!eol)
            eol = sep;
        size_t ll = (size_t)(eol - p);
        /* 跳折叠行（以 SP/HT 开头） */
        if (ll > 0 && (p[0] == ' ' || p[0] == '\t')) {
            p = (eol < sep) ? eol + 1 : eol;
            continue;
        }
        size_t cl0 = sizeof("Content-Length") - 1;
        if (ll >= cl0 && !strncasecmp(p, "Content-Length", cl0)) {
            const char *q = p + cl0;
            while (q < eol && (*q == ' ' || *q == '\t'))
                ++q;
            if (q >= eol || *q != ':') {
                p = (eol < sep) ? eol + 1 : eol;
                continue;
            }
            ++q;
            while (q < eol && (*q == ' ' || *q == '\t'))
                ++q;
            if (cl_seen)
                return UDP_CL_DROP; /* 重复 CL */
            char tmp[16];
            size_t k = 0;
            while (q < eol && *q >= '0' && *q <= '9' && k < sizeof(tmp) - 1)
                tmp[k++] = *q++;
            while (q < eol && (*q == ' ' || *q == '\t' || *q == '\r'))
                ++q;
            if (k == 0 || q != eol)
                return UDP_CL_DROP; /* 非数字 */
            tmp[k] = '\0';
            cl = atol(tmp);
            cl_seen = 1;
        }
        p = (eol < sep) ? eol + 1 : eol;
    }
    if (!cl_seen)
        return UDP_CL_OK; /* 无 CL：数据报边界即消息边界（body 空口径） */
    /* body 起点：CRLFCRLF 之后 */
    size_t body_off;
    if (sep[0] == '\r')
        body_off = (size_t)(sep - buf) + 4;
    else
        body_off = (size_t)(sep - buf) + 2;
    if (body_off > len)
        return UDP_CL_DROP;
    size_t body_len = len - body_off;
    if (body_len > (size_t)cl)
        return UDP_CL_DROP;   /* CL 后有多余字节：MUST 丢弃 */
    if (body_len < (size_t)cl)
        return UDP_CL_BAD400; /* 截断：SHOULD 400 */
    return UDP_CL_OK;
}

/* ------------------------------------------------------------------ */
/* 连接表（TCP/TLS）                                                    */
/* ------------------------------------------------------------------ */
/* 发送队列初始 4KB，按需倍增，上限 256KB（超上限判定慢消费者并关闭连接） */
#define TCP_SBUF_INIT (4 * 1024)
#define TCP_SBUF_MAX  (256 * 1024)
/* 接收分帧缓冲初始 4KB、空闲回落上限 8KB，按需倍增至 max_msg*2+16 */
#define TCP_RBUF_INIT     (4 * 1024)
#define TCP_RBUF_IDLE_CAP (8 * 1024)

typedef struct tr_conn {
    int fd;
    int in_use;
    int dead;                  /* 置 1 = conn_close 已执行独占清理，禁止新路径访问 */
    int close_pending;         /* 慢消费者待关闭标记（仅用 __atomic_* 访问），置 1 后拒绝新入队 */
    int ev_added;              /* reactor_add 已在 owner 线程完成（__atomic_* 访问） */
    nsbc_atomic_t refcount;    /* 引用计数；free(c) 延迟到 refcount==0 */
    int is_tls;
    tls_conn_t *tls;
    int tls_ok;
    nsbc_sa_t peer;
    reactor_t *home_reactor;  /* P3: 路由归属的 reactor —— accept 时选定，所有 FD 操作必须经此 reactor */
    tcp_framer_t fr;
    /* 原柔性接收缓冲（柔性：实际分配 max_msg*2）不再内嵌在结构体尾部：
     * 改由 c->fr.buf / c->fr.cap 指向独立堆缓冲（初始 4KB，按需倍增至 max_msg*2+16，
     * 空闲回落 8KB），conn 结构体本身固定大小分配，c 指针绝不 realloc。 */
    /* ---- (proto, peer) → conn* 哈希表链 ----
     * 单桶链地址法，conn_index 锁保护整个 idx_next 链表操作。 */
    struct tr_conn *idx_next;
    /* ---- 发送缓冲（TCP/TLS 通用）---- */
    uint8_t *sbuf;
    size_t   sbuf_cap;
    size_t   sbuf_head;
    size_t   sbuf_tail;
    int      sbuf_want_epollout;
    int      tls_want_read;      /* tls_write 返回 WANT_READ：暂不挂 EPOLLOUT 防空转，等 EPOLLIN 重试（owner/sbuf_lock 内改） */
    pthread_mutex_t sbuf_lock;
} tr_conn_t;

static int sip_tcp_enqueue(sip_transport_t *t, tr_conn_t *c,
                           const uint8_t *data, size_t len);

/* ------------------------------------------------------------------ */
/* P5-2：sip_tr_reply_last（boundary reply，privacy 424 等 txn 未建立场景）
 * ========================================================================
 * reactor 线程内"最后一次 recvfrom"的上下文缓存。
 * sip_transport rx 回调调用链（UDP on_udp_event / TCP frame_cb → t->cfg.rx → b2b_on_rx）
 * 在同一个 epoll 线程内同步执行 —— 在 rx 回调入口存这些变量，
 * b2b_on_rx 里调 sip_tr_reply_last() 就能正确回包，不管对端走的是 UDP / TCP / TLS。
 *
 * 424 Failed Dependency（RFC 3323 critical 模式）场景下，
 * txn 还没建立（sip_parse_ex 刚过），无法用 txn_send_response 回 ——
 * 必须直接走 transport 层的 reply。
 *
 * __thread per reactor thread —— 零锁零竞争，同一 reactor 内同步执行。*/
__thread sip_transport_t *g_reply_tr_last = NULL;
__thread tr_conn_t       *g_reply_conn_last = NULL;    /* TCP/TLS 当前 conn（NULL=UDP）*/
__thread nsbc_sa_t        g_reply_peer_last;            /* UDP/TCP/TLS 对端 peer 地址 */
__thread int              g_reply_peer_set = 0;

/* 在 rx 回调入口调：存下 transport + conn + peer */
static void sip_tr_reply_ctx_set(sip_transport_t *t, tr_conn_t *c,
                                  const nsbc_sa_t *peer)
{
    g_reply_tr_last = t;
    g_reply_conn_last = c;
    if (peer) { g_reply_peer_last = *peer; g_reply_peer_set = 1; }
    else g_reply_peer_set = 0;
}

/* P5-2 公开 API：boundary reply。用 reactor 线程缓存的"最后一次 recvfrom"上下文
 * 直接回包。必须在 sip_transport rx 回调调用链内调用（同一 reactor 线程）。
 *
 * TCP/TLS → sip_tcp_enqueue 复用入向 conn 的 sbuf 队列回包（TLS 走 tls_write）
 * UDP     → sip_tr_send(g_reply_tr_last, UDP, buf, len, &peer)
 * WS/WSS  → NSBC_NOTSUP（WS 会话上下文不在 transport 层）
 *
 * 成功返回 NSBC_OK，失败返回 NSBC_NOMEM / NSBC_INVAL / NSBC_NOTSUP / NSBC_ERR */
int sip_tr_reply_last(const char *buf, size_t len)
{
    if (!buf || len == 0) return NSBC_INVAL;

    /* TCP/TLS：走 sbuf 发送队列复用入向 conn 回包（sip_tcp_flush 按 c->is_tls 选择
     * tls_write 或 send）。原裸 send(fd) 会在 TLS 上发明文、插队到 sbuf 未发完字节之前，
     * 且部分写/EAGAIN 无法可靠处理；入队后由 owner reactor 统一注册 EPOLLOUT flush。
     * 本函数在 owner reactor 收包回调链内同步执行，conn_close 不会并发释放该 conn。 */
    if (g_reply_tr_last && g_reply_conn_last && g_reply_conn_last->fd >= 0
        && !g_reply_conn_last->dead) {
        int rc = sip_tcp_enqueue(g_reply_tr_last, g_reply_conn_last,
                                 (const uint8_t *)buf, len);
        if (rc == 0) {
            char ip[INET6_ADDRSTRLEN] = {0};
            nsbc_sa_fmt(&g_reply_conn_last->peer, ip, sizeof(ip));
            llog(LOG_DEBUG, "tr", "reply_last TCP/TLS enqueue → %s:%d len=%zu",
                 ip, nsbc_sa_port(&g_reply_conn_last->peer), len);
            return NSBC_OK;
        }
        llog(LOG_WARN, "tr", "reply_last TCP/TLS enqueue fail fd=%d len=%zu",
             g_reply_conn_last->fd, len);
        return NSBC_ERR;
    }

    /* UDP：走 transport 层（正确绑定 local_port）*/
    if (g_reply_tr_last && g_reply_peer_set) {
        int rc = sip_tr_send(g_reply_tr_last, SIP_TR_UDP,
                             buf, len, &g_reply_peer_last);
        if (rc == NSBC_OK) {
            char ip[INET6_ADDRSTRLEN] = {0};
            nsbc_sa_fmt(&g_reply_peer_last, ip, sizeof(ip));
            llog(LOG_DEBUG, "tr", "reply_last UDP → %s:%d len=%zu",
                 ip, nsbc_sa_port(&g_reply_peer_last), len);
        }
        return rc;
    }

    /* WS/WSS 或无缓存 ctx —— transport 层没有 WS 会话上下文 */
    llog(LOG_WARN, "tr", "reply_last: no cached transport ctx (WS/WSS? or no peer?)");
    return NSBC_NOTSUP;
}

/* ------------------------------------------------------------------ */
/* (proto, peer) → conn* 哈希表（链地址法，64K 桶 — 取代 O(n) fd 空间扫描） */
/* ------------------------------------------------------------------ */
#define CONN_IDX_BITS 16          /* 65536 桶 */
#define CONN_IDX_CAP  (1 << CONN_IDX_BITS)

static inline uint64_t conn_key_hash(int is_tls, const nsbc_sa_t *peer)
{
    /* FNV-1a over 4-bit proto + family + port + 16B addr */
    uint64_t h = 14695981039346656037ULL;
    uint8_t proto_b = (uint8_t)(is_tls ? 2 : 1);
    const uint8_t *p = (const uint8_t *)&peer->ss;
    size_t n = (size_t)peer->len;
    h ^= proto_b; h *= 1099511628211ULL;
    for (size_t i = 0; i < n; ++i) {
        h ^= p[i]; h *= 1099511628211ULL;
    }
    return h;
}

typedef struct conn_index {
    pthread_mutex_t lock;
    tr_conn_t **slots;     // [CONN_IDX_CAP] 链头
    size_t n;
} conn_index_t;

/* 多 profile 多端口监听：数组上限。当前两个 profile（internal+external）
 * 各一对 UDP/TCP = 4；预留到 16 足够未来扩展 */
#define SIP_TR_FD_MAX 16

/* per-IP 精确 key 开放寻址表项：used 0=空槽（探测终止）/ 1=占用 / 2=墓碑（跳过不终止探测）。
 * key 为完整 IP 地址（IPv4 存 lo 低 32 位，IPv6 存 hi/lo 各 64 位）+ family，消除桶碰撞误判。 */
typedef struct {
    uint64_t key_hi;
    uint64_t key_lo;
    uint32_t count;
    uint8_t  used;
    uint8_t  family;
} ip_conn_slot_t;

#define IP_HT_CAP        65536u   /* 2^16 槽，2 的幂便于位掩码取模 */
#define IP_HT_MAX_PROBE  64u      /* 最大线性探测窗口：插入与查找/删除共用同一上界，保证不跨空槽漏找 */

struct sip_transport {
    sip_tr_cfg_t cfg;
    /* 多 fd 数组：启动时按 global cfg 创建第一组，reload profiles 后用
     * sip_tr_add_listeners() 追加。内部去重——同一端口不重复监听。 */
    int udp_fds[SIP_TR_FD_MAX];
    reactor_t *udp_fd_re[SIP_TR_FD_MAX]; /* 与 udp_fds 平行：fd 注册 epoll 所属的 reactor（sync 删除时定位 owner） */
    int udp_fd_count;
    /* P3-15：源端口 → fd 的惰性缓存。多 UDP listener 时，发送路径原需每个报文
     * 循环 getsockname 找匹配端口；改为 fd 集合变化时失效、首次发送时构建一次。 */
    uint16_t udp_fd_port[SIP_TR_FD_MAX];
    int      udp_port_cache_valid;
    int tcp_lfds[SIP_TR_FD_MAX];
    int tcp_count;
    int tls_lfds[SIP_TR_FD_MAX];
    int tls_count;
    /* ★ 延迟注册：reactor loop 启动前 add_listeners 的 fd。
     * 启动阶段 profile 由 UDS 线程推送 reload，此时 reactor[0] 的 task_started
     * 仍为 0，sip_tr_reactor_add→reactor_call 返回 NSBC_AGAIN；若忽略会让 fd
     * 「bind 成功能发包，但永不进 epoll → 入站静默丢失」。故先挂这里，由 main
     * 线程进入 loop 后调用 sip_tr_flush_pending() 以 owner 内联路径补注册。
     * udp 用 on_udp_event，tcp/tls 共用 on_tcp_accept（handler 内查 tls_lfds）。 */
    int pend_udp[SIP_TR_FD_MAX];
    int pend_udp_n;
    int pend_tcp[SIP_TR_FD_MAX];
    int pend_tcp_n;
    /* P3: per-reactor UDP 接收缓冲——原来 t->rx/t->dg 是 per-transport 共享字段，
     * 多 reactor UDP SO_REUSEPORT 后 N 个 reactor 线程同时跑 on_udp_event 并发写 → data race。
     * 修复：按 reactor 数量分配 N 组 rx + dg 数组；on_udp_event 里通过 fd 反查 reactor index
     * 找到对应的组使用。单 reactor（cfg->mgr==NULL）时 n_rx=1，退化成旧行为。 */
    int n_rx;  /* 数组维度（reactor 数量） */
    net_rx_t *per_reactor_rx;                 /* [n_rx] */
    net_dgram_t (*per_reactor_dg)[NET_BATCH]; /* [n_rx][NET_BATCH] */
    tr_conn_t **conns;
    int conns_cap;
    int conns_n;
    pthread_mutex_t conn_lock; /* P3: 保护 conns[]/conns_n/conns_cap —— conn_accept( reactor[0] )
                                * 与 conn_close（c->home_reactor 可能 != reactor[0]）在多 reactor 下并发访问 */
    pthread_mutex_t clock; /* 保护监听 fd 数组（udp_fds/udp_fd_re/tcp_lfds/tls_lfds/pend_*）跨线程增删读；
                            * 短临界区专用，持本锁期间严禁 reactor_call 或阻塞等待 */
    conn_index_t idx;      /* (proto, peer) → conn* 哈希表 */
    /* per-IP 连接计数 —— 防单 IP SYN flood 打满全局 conn_max。
     * 原 4096 桶 XOR 哈希存在不同 IP 碰撞互相挤占配额问题，改为精确 IP key 开放寻址表
     * （ip_conn_lock 保护；该锁同时复用于 udp_port_cache_valid 惰性构建短临界区）。 */
    ip_conn_slot_t *ip_slots;
    uint32_t ip_live;      /* 当前活跃（used==1）的不同 IP 数 */
    uint32_t ip_tombs;     /* 当前墓碑槽（used==2）数，供观测/调试 */
    pthread_mutex_t ip_conn_lock;
};

/* reactor 分帧回调上下文 —— __thread：多 reactor 线程各自独立，互不覆盖 */
static __thread tr_conn_t *s_cur_conn;

static int conn_idx(sip_transport_t *t, int fd)
{
    if (fd < 0 || fd >= t->conns_cap)
        return -1;
    tr_conn_t *c = t->conns[fd];
    return (c && c->in_use) ? fd : -1;
}

/* 从 nsbc_sa_t 提取不含端口的精确 IP key（用 memcpy 避免对齐/别名问题） */
static void ip_key_from_sa(const nsbc_sa_t *sa, uint8_t *family,
                          uint64_t *hi, uint64_t *lo)
{
    int fam = nsbc_sa_family(sa);
    *family = (uint8_t)fam;
    *hi = 0;
    *lo = 0;
    if (fam == AF_INET) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)&sa->ss;
        uint32_t v = 0;
        memcpy(&v, &sin->sin_addr, sizeof(v));
        *lo = (uint64_t)v;
    } else if (fam == AF_INET6) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)&sa->ss;
        memcpy(hi, sin6->sin6_addr.s6_addr, sizeof(*hi));
        memcpy(lo, sin6->sin6_addr.s6_addr + 8, sizeof(*lo));
    } else {
        /* 非 INET 族兜底：按原始地址族结构前 16 字节区分，family 已隔离不同族 */
        uint64_t a = 0, b = 0;
        size_t n = (size_t)sa->len > sizeof(sa->ss) ? sizeof(sa->ss) : (size_t)sa->len;
        if (n > 16) n = 16;
        if (n > 8) memcpy(&b, (const uint8_t *)&sa->ss + 8, n - 8);
        if (n > 0) memcpy(&a, &sa->ss, n > 8 ? 8 : n);
        *hi = a;
        *lo = b;
    }
}

static uint32_t ip_slot_hash(uint8_t family, uint64_t hi, uint64_t lo)
{
    /* splitmix64 预混 + MurmurHash3 32 位 finalizer，IPv4/IPv6 均均匀散布 */
    uint64_t h = lo ^ (hi * 0x9e3779b97f4a7c15ULL)
                 ^ ((uint64_t)family * 0xbf58476d1ce4e5b9ULL);
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ULL;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebULL;
    h ^= h >> 31;
    uint32_t x = (uint32_t)(h ^ (h >> 32));
    x ^= x >> 16;
    x *= 0x85ebca6bu;
    x ^= x >> 13;
    x *= 0xc2b2ae35u;
    x ^= x >> 16;
    return x;
}

/** 精确 key per-IP 计数 +1（调用前不持任何锁）。
 *  @return 1=已计数；0=该 IP 达 per_ip_max 上限； -1=哈希表满/64 探测窗口饱和（防 DoS 拒绝新 IP）。
 *  live_out（可 NULL）返回当前表内活跃 IP 总数。
 *  不变式：任何 key 插入槽距 home 的探测偏移恒 < IP_HT_MAX_PROBE，且插入路径不跨越
 *  used==0 空槽（只复用墓碑槽），故 dec 在同一探测窗口内必先遇到该 key 或永不到空槽误判。 */
static int ip_conn_try_inc(sip_transport_t *t, const nsbc_sa_t *sa,
                          uint32_t per_ip_max, uint32_t *live_out)
{
    uint8_t family = 0;
    uint64_t hi = 0, lo = 0;
    ip_key_from_sa(sa, &family, &hi, &lo);
    uint32_t home = ip_slot_hash(family, hi, lo) & (IP_HT_CAP - 1u);
    int rc = -1;

    pthread_mutex_lock(&t->ip_conn_lock);
    uint32_t first_tomb = IP_HT_CAP;
    for (uint32_t probe = 0; probe < IP_HT_MAX_PROBE; ++probe) {
        uint32_t idx = (home + probe) & (IP_HT_CAP - 1u);
        ip_conn_slot_t *s = &t->ip_slots[idx];
        if (s->used == 0) {
            uint32_t target = (first_tomb != IP_HT_CAP) ? first_tomb : idx;
            s = &t->ip_slots[target];
            s->key_hi = hi;
            s->key_lo = lo;
            s->family = family;
            s->count = 1;
            s->used = 1;
            ++t->ip_live;
            if (first_tomb != IP_HT_CAP)
                --t->ip_tombs;
            rc = 1;
            break;
        }
        if (s->used == 2) {
            if (first_tomb == IP_HT_CAP)
                first_tomb = idx;
            continue;
        }
        if (s->family == family && s->key_hi == hi && s->key_lo == lo) {
            if (s->count >= per_ip_max) {
                rc = 0;
            } else {
                ++s->count;
                rc = 1;
            }
            break;
        }
    }
    /* 整个 64 探测窗口全是其它 key 或墓碑：仍可复用窗口内首个墓碑，否则拒绝新 IP */
    if (rc == -1 && first_tomb != IP_HT_CAP) {
        ip_conn_slot_t *s = &t->ip_slots[first_tomb];
        s->key_hi = hi;
        s->key_lo = lo;
        s->family = family;
        s->count = 1;
        s->used = 1;
        ++t->ip_live;
        --t->ip_tombs;
        rc = 1;
    }
    if (live_out)
        *live_out = t->ip_live;
    pthread_mutex_unlock(&t->ip_conn_lock);
    return rc;
}

/** 精确 key per-IP 计数 -1（conn_close 及 accept 各失败回滚路径专用，不嵌套其它锁）。 */
static void ip_conn_dec(sip_transport_t *t, const nsbc_sa_t *sa)
{
    uint8_t family = 0;
    uint64_t hi = 0, lo = 0;
    ip_key_from_sa(sa, &family, &hi, &lo);
    uint32_t home = ip_slot_hash(family, hi, lo) & (IP_HT_CAP - 1u);

    pthread_mutex_lock(&t->ip_conn_lock);
    for (uint32_t probe = 0; probe < IP_HT_MAX_PROBE; ++probe) {
        uint32_t idx = (home + probe) & (IP_HT_CAP - 1u);
        ip_conn_slot_t *s = &t->ip_slots[idx];
        if (s->used == 0)
            break;   /* 空槽：key 不存在（不变式保证插入点之前无空槽） */
        if (s->used == 1 && s->family == family &&
            s->key_hi == hi && s->key_lo == lo) {
            if (s->count > 0)
                --s->count;
            if (s->count == 0) {
                /* 减到 0 置墓碑而非空槽，避免截断后续其它 key 的线性探测链 */
                s->used = 2;
                s->family = 0;
                s->key_hi = 0;
                s->key_lo = 0;
                ++t->ip_tombs;
                if (t->ip_live > 0)
                    --t->ip_live;
            }
            break;
        }
    }
    pthread_mutex_unlock(&t->ip_conn_lock);
}

/* ------------------------------------------------------------------ */
/* conn 生命周期管理 —— dead 标记 + refcount 延迟释放                    */
/*                                                                      */
/* conn_close() 在 home_reactor 线程被调用（EPOLLHUP / recv=0 /         */
/* feed_framer FRAME_OVERFLOW/PROTO），它执行独占清理：                  */
/*   dead=1 → conns[]=NULL → reactor_del → 摘 idx → close(fd)          */
/* 然后把 refcount 从 1 减到 0（若无并发持有者则立即 free）。           */
/*                                                                      */
/* 跨 reactor 的使用者（如 sip_tr_send TCP 路径）必须：                 */
/*   idx.lock 内 sat_add(c->refcount, 1) → 解锁 → 用完 → conn_release */
/* 确保 conn_close 的独占清理不会 free 还在被用的指针。                 */
/* ------------------------------------------------------------------ */

/** 释放一个 conn 引用 —— refcount--，归零时 free 所有资源 */
static void conn_release(tr_conn_t *c)
{
    if (!c) return;
    if (sat_sub(c->refcount, 1) == 0) {
        free(c->sbuf);
        free(c->fr.buf);
        pthread_mutex_destroy(&c->sbuf_lock);
        free(c);
    }
}

static void conn_close(sip_transport_t *t, int fd)
{
    /* P3: conn_lock 保护 conns[]/conns_n —— conn_accept(reactor[0]) 与
     * conn_close(c->home_reactor 可能 != reactor[0]) 多 reactor 并发访问。
     * 立即把 conns[i] = NULL —— 防止并发 on_conn_event 通过 conn_idx 再看到 */
    pthread_mutex_lock(&t->conn_lock);
    int i = conn_idx(t, fd);
    if (i < 0) { pthread_mutex_unlock(&t->conn_lock); return; }
    tr_conn_t *c = t->conns[i];
    t->conns[i] = NULL;
    --t->conns_n;
    pthread_mutex_unlock(&t->conn_lock);

    /* dead=1 先置 —— 任何跨 reactor 路径（sip_tr_send 查 idx 时）能看到，
     * 不再把这个 conn 当作有效目标 */
    c->dead = 1;

    /* reactor_del 必须在 conn_lock 外——reactor 回调里可能再调 conn_close → 死锁 */
    reactor_del(c->home_reactor, fd);
    /* ---- 从 (proto, peer) 哈希表摘除 —— 阻止后续 sip_tr_send 查到 ---- */
    if (t->idx.slots) {
        pthread_mutex_lock(&t->idx.lock);
        uint64_t h = conn_key_hash(c->is_tls, &c->peer);
        size_t bucket = h & (CONN_IDX_CAP - 1);
        tr_conn_t **pp = &t->idx.slots[bucket];
        while (*pp) {
            if (*pp == c) {
                *pp = (*pp)->idx_next;
                break;
            }
            pp = &(*pp)->idx_next;
        }
        --t->idx.n;
        pthread_mutex_unlock(&t->idx.lock);
    }
#ifdef NSBC_WITH_OPENSSL
    if (c->tls)
        tls_conn_free(c->tls);
#endif
    close(fd);
    c->in_use = 0;
    /* per-IP 计数减一（必须在 free(c) 之前，否则 use-after-free） */
    ip_conn_dec(t, &c->peer);
    /* 释放初始 refcount=1；如无人并发持有 → 立即 free */
    conn_release(c);
}

/* ------------------------------------------------------------------ */
/* TCP/TLS 发送队列（解决 EAGAIN 部分写入时的字节流损坏炸弹）           */
/*                                                                      */
/* 单生产者（sip_tr_send 线程）单消费者（reactor EPOLLOUT 线程）         */
/*                                                                      */
/* 队列为空时：生产者入队 → 注册 EPOLLOUT → reactor 收到 → flush 消费    */
/* 队列非空时：生产者入队 → 不重复注册 EPOLLOUT → reactor 继续 flush     */
/* ------------------------------------------------------------------ */

/* 慢消费者关闭任务：投递到 c->home_reactor 的 owner 线程执行 conn_close。
 * conn_close / reactor_del 只允许 owner 线程执行，严禁非 owner 直接调用。 */
typedef struct {
    sip_transport_t *t;
    tr_conn_t *expect;   /* 期望关闭的 conn（调用方持临时 ref，地址在任务执行期间不被复用） */
    int fd;
} tcp_close_task_t;

static int tcp_close_task_fn(void *arg)
{
    tcp_close_task_t *a = (tcp_close_task_t *)arg;
    int match = 0;
    pthread_mutex_lock(&a->t->conn_lock);
    if (a->fd >= 0 && a->fd < a->t->conns_cap &&
        a->t->conns[a->fd] == a->expect && a->expect->in_use &&
        __atomic_load_n(&a->expect->ev_added, __ATOMIC_ACQUIRE)) {
        match = 1;
    }
    pthread_mutex_unlock(&a->t->conn_lock);
    /* 校验 fd 槽仍指向原 conn（防 fd 关闭后被新连接复用误杀新连接）后再关 */
    if (match)
        conn_close(a->t, a->fd);
    return NSBC_OK;
}

/* 计算连接的基础 epoll 掩码：始终保留 EPOLLIN|EPOLLRDHUP；
 * 发送队列有待发数据且不处于 TLS 写等待读（避免 EPOLLOUT 空转）时合并 EPOLLOUT。
 * 所有对已入队连接的 reactor_mod 都须在 c->sbuf_lock 内调用本函数，
 * 使掩码计算与 epoll_ctl 相对并发生产者入队原子完成，杜绝“置位→MOD”丢失通知。 */
static uint32_t tcp_base_events(const tr_conn_t *c)
{
    uint32_t ev = EPOLLIN | EPOLLRDHUP;
    if (c->sbuf_want_epollout && !c->tls_want_read)
        ev |= EPOLLOUT;
    return ev;
}

/** 生产者入队 —— 把一段字节追加到 conn 的发送缓冲尾部
 *  @return 0=成功，-1=内存不足或 conn 已关闭，或发送缓冲超 TCP_SBUF_MAX（触发关闭慢连接） */
static int sip_tcp_enqueue(sip_transport_t *t, tr_conn_t *c,
                           const uint8_t *data, size_t len)
{
    /* dead=1 表示 conn_close 已执行独占清理（close fd / 清 sbuf 等），
     * 跨 reactor 路径持有的 conn 引用可能已经被清理，必须拒绝入队 */
    if (!c || c->dead || !data || len == 0 ||
        __atomic_load_n(&c->close_pending, __ATOMIC_RELAXED))
        return -1;

    int too_big = 0;
    size_t used_log = 0;
    int cfd = c->fd;

    pthread_mutex_lock(&c->sbuf_lock);
    size_t used = c->sbuf_tail - c->sbuf_head;
    if (c->dead || __atomic_load_n(&c->close_pending, __ATOMIC_RELAXED)) {
        pthread_mutex_unlock(&c->sbuf_lock);
        return -1;
    }
    used_log = used;

    /* 防加法溢出的容量判定：used + len 不得超过 TCP_SBUF_MAX */
    if (used > TCP_SBUF_MAX || len > TCP_SBUF_MAX - used) {
        too_big = 1;
    } else {
        size_t need = used + len;   /* 此处必有 need <= TCP_SBUF_MAX */
        size_t free_room = c->sbuf_cap - used;

        /* 空间不够 → 扩容（先压缩再判断，避免 realloc 无意义触发） */
        if (len > free_room) {
            if (c->sbuf_head > 0) {
                memmove(c->sbuf, c->sbuf + c->sbuf_head, used);
                c->sbuf_tail = used;
                c->sbuf_head = 0;
                free_room = c->sbuf_cap - used;
            }
            if (len > free_room) {
                size_t new_cap = c->sbuf_cap < TCP_SBUF_INIT ? TCP_SBUF_INIT : c->sbuf_cap;
                while (new_cap < need) {
                    if (new_cap > TCP_SBUF_MAX / 2) {
                        new_cap = TCP_SBUF_MAX;
                        break;
                    }
                    new_cap *= 2;
                }
                if (new_cap < need || new_cap > TCP_SBUF_MAX) {
                    too_big = 1;
                } else {
                    uint8_t *nb = realloc(c->sbuf, new_cap);
                    if (!nb) {
                        pthread_mutex_unlock(&c->sbuf_lock);
                        return -1;
                    }
                    c->sbuf = nb;
                    c->sbuf_cap = new_cap;
                }
            }
        }

        if (!too_big) {
            memcpy(c->sbuf + c->sbuf_tail, data, len);
            c->sbuf_tail += len;

            /* 队列先前为空 → 在 sbuf_lock 内同步置位并注册 EPOLLOUT（消费者关 EPOLLOUT 也在锁内） */
            if (!c->sbuf_want_epollout) {
                c->sbuf_want_epollout = 1;
                (void)reactor_mod(c->home_reactor, c->fd, tcp_base_events(c));
            }
        }
    }

    pthread_mutex_unlock(&c->sbuf_lock);
    if (!too_big)
        return 0;

    /* 超限慢消费者：限频 LOG_WARN，且只让首个发现者调度关闭（其余并发者靠 close_pending 快速拒绝） */
    static uint32_t s_sbuf_full_log = 0;
    uint32_t seq = __atomic_add_fetch(&s_sbuf_full_log, 1u, __ATOMIC_RELAXED);
    if (seq <= 16u || (seq % 1024u) == 0u) {
        llog(LOG_WARN, "sip",
             "tcp send buffer over limit, closing slow consumer: fd=%d used=%zu len=%zu max=%u (n=%u)",
             cfd, used_log, len, (unsigned)TCP_SBUF_MAX, seq);
    }
    if (t && !__atomic_exchange_n(&c->close_pending, 1, __ATOMIC_RELAXED)) {
        tcp_close_task_t ca;
        ca.t = t;
        ca.expect = c;
        ca.fd = cfd;
        /* 临时持引用：确保 reactor_call 同步等待/内联执行期间 c 内存不被释放复用。
         * 注意此处已释放 sbuf_lock 且不持 idx.lock / conn_lock，不会与 conn_close 死锁。 */
        sat_add(c->refcount, 1);
        int crc = reactor_call(c->home_reactor, tcp_close_task_fn, &ca);
        conn_release(c);
        if (crc != NSBC_OK) {
            /* reactor_call 未执行（reactor 未启动/队列满/已退出）：
             * 不跨线程调 reactor_del/conn_close；在 conn_lock 内确认 fd 未关闭复用后
             * shutdown 触发读侧事件，交由 owner 线程走正常 conn_close。 */
            pthread_mutex_lock(&t->conn_lock);
            if (cfd >= 0 && cfd < t->conns_cap && t->conns[cfd] == c) {
                (void)shutdown(cfd, SHUT_RDWR);
                (void)reactor_mod(c->home_reactor, cfd, EPOLLIN | EPOLLRDHUP);
            }
            pthread_mutex_unlock(&t->conn_lock);
        }
    }
    return -1;
}

/** 消费者 flush —— 仅在 home_reactor owner 线程执行（reactor EPOLLOUT/EPOLLIN 或 owner 收尾补调）
 *  @return 0=全部发完或留待下次唤醒 / EAGAIN，-1=致命错误（对端断开） */
static int sip_tcp_flush(sip_transport_t *t, tr_conn_t *c)
{
    (void)t;  /* 回调签名要求，实现只操作 conn */
    /* 并发优化：sbuf_lock 内只短拷贝 ≤16KB 到栈缓冲并推进 head，锁外做非阻塞 send/tls_write。
     * 此前整个 send/tls_write（含 TLS 加密切片与 syscall）都持 sbuf_lock，慢 socket 或大积压时会
     * 卡住其它 reactor/worker 线程的 sip_tcp_enqueue。发送期间 c->tls / c->fd 仅 owner 线程操作，
     * conn_close 也只在 owner 线程执行，故锁外发送无 SSL/fd 生命周期竞态。 */
    uint8_t flush_chunk[16 * 1024];
    /* TLS 握手中不走裸 send 发明文；留 EPOLLIN 等握手推进后重试（owner 线程独占字段，无锁读取安全） */
    if (c->is_tls && !c->tls_ok) {
        (void)reactor_mod(c->home_reactor, c->fd, EPOLLIN | EPOLLRDHUP);
        return 0;
    }
    for (int iter = 0; iter < 64; ++iter) { /* 单次调用最多 drain 1MB，避免饥饿同 reactor 其它 fd */
        pthread_mutex_lock(&c->sbuf_lock);
        if (c->dead || !c->in_use) {
            pthread_mutex_unlock(&c->sbuf_lock);
            return -1;
        }
        size_t used = c->sbuf_tail - c->sbuf_head;
        if (used == 0) {
            /* 队列空 → 在锁内清标志并关 EPOLLOUT（保留 EPOLLIN），防止解锁后生产者刚挂上又被删 */
            c->sbuf_want_epollout = 0;
            c->tls_want_read = 0;
            (void)reactor_mod(c->home_reactor, c->fd, tcp_base_events(c));
            pthread_mutex_unlock(&c->sbuf_lock);
            return 0;
        }
        size_t chunk = used < sizeof(flush_chunk) ? used : sizeof(flush_chunk);
        memcpy(flush_chunk, c->sbuf + c->sbuf_head, chunk);
        c->sbuf_head += chunk;
        if (c->sbuf_head == c->sbuf_tail)
            c->sbuf_head = c->sbuf_tail = 0;
        c->sbuf_want_epollout = 1; /* 发送完成确认前保持置位，防与生产者重复/漏挂 EPOLLOUT */
        pthread_mutex_unlock(&c->sbuf_lock);

        ssize_t n = -1;
        int again = 0;
        int fatal = 0;
        int tls_want_read = 0;

#ifdef NSBC_WITH_OPENSSL
        if (c->is_tls) {
            if (!c->tls) {
                return -1; /* TLS 会话对象缺失，绝不裸 send 明文，交由 conn_close */
            }
            if (!c->tls_ok) {
                /* TLS 握手中不走裸 send 发明文：本批未发字节退回队首，留 EPOLLIN 等握手推进 */
                tls_want_read = 1;
                again = 1;
            } else {
                int want = 0;
                n = tls_write(c->tls, flush_chunk, chunk, &want);
                if (n == NSBC_AGAIN) {
                    /* WANT_READ 暂摘 EPOLLOUT 防空转；WANT_WRITE 保留 EPOLLOUT */
                    tls_want_read = (want == TLS_WANT_READ) ? 1 : 0;
                    again = 1;
                } else if (n <= 0) {
                    fatal = 1;
                } else {
                    tls_want_read = 0;
                }
            }
        } else
#endif
        {
            n = send(c->fd, flush_chunk, chunk, MSG_NOSIGNAL);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                again = 1;
            } else if (n <= 0) {
                fatal = 1;
            }
        }

        if (fatal) {
            /* 致命写错误立即返回 -1 交调用方 conn_close，无需回填 */
            return -1;
        }

        /* 部分写出或 EAGAIN/WANT：未发出的 rem 字节退回 sbuf 头部。
         * 安全性：只有 owner flush 消费推进 head，生产者只在 tail 追加新字节，
         * 因此退回队首的 rem 字节仍在后续生产者新入队字节之前，字节序严格不乱；
         * 且退回操作与生产者的 realloc/memmove 均在 sbuf_lock 内串行完成，无 UAF。 */
        size_t sent = (n > 0) ? (size_t)n : 0;
        size_t rem = chunk - sent;
        pthread_mutex_lock(&c->sbuf_lock);
        if (rem > 0) {
            size_t cur_used = c->sbuf_tail - c->sbuf_head;
            if (c->sbuf_head < rem) {
                memmove(c->sbuf, c->sbuf + c->sbuf_head, cur_used);
                c->sbuf_head = 0;
                c->sbuf_tail = cur_used;
            }
            if (c->sbuf_cap - c->sbuf_head < rem) {
                pthread_mutex_unlock(&c->sbuf_lock);
                return -1;
            }
            c->sbuf_head -= rem;
            memcpy(c->sbuf + c->sbuf_head, flush_chunk + sent, rem);
        }
        c->tls_want_read = tls_want_read;
        size_t left = c->sbuf_tail - c->sbuf_head;
        if (left == 0 && !tls_want_read) {
            c->sbuf_want_epollout = 0;
        } else {
            c->sbuf_want_epollout = 1;
        }
        (void)reactor_mod(c->home_reactor, c->fd, tcp_base_events(c));
        pthread_mutex_unlock(&c->sbuf_lock);

        if (again || rem > 0)
            return 0; /* 留待下次 EPOLLOUT（或 TLS EPOLLIN 唤醒后补 flush） */
        /* 本批完整发完，若队列还有积压则继续下一批（每批均短持锁拷贝） */
    }
    return 0;
}

static int frame_cb(void *ud, const uint8_t *msg, size_t len)
{
    sip_transport_t *t = (sip_transport_t *)ud;
    if (!s_cur_conn)
        return 0;
    if (len > s_cur_conn->fr.max_msg)
        return 1;
    /* TCP/TLS reactor 层前置封禁检查（同 UDP） */
    if (security_is_blocked(&s_cur_conn->peer)) {
        static unsigned blk_tcp = 0;
        if (blk_tcp++ % 1024 == 0) {
            char dip[INET6_ADDRSTRLEN] = {0};
            nsbc_sa_fmt(&s_cur_conn->peer, dip, sizeof(dip));
            llog(LOG_NOTICE, "sip",
                 "TCP/TLS reactor silent-drop: blocked ip=%s (dropped=%u)",
                 dip, blk_tcp);
        }
        return 0;
    }
    /* siptrace RX — TCP/TLS（与 UDP on_udp_event 对称） */
    if (g_sip_trace) {
        char dip[INET6_ADDRSTRLEN] = {0};
        uint16_t dport = nsbc_sa_port(&s_cur_conn->peer);
        nsbc_sa_fmt(&s_cur_conn->peer, dip, sizeof(dip));
        sip_trace_dump(s_cur_conn->is_tls ? "TLS" : "TCP", 0, dip, dport,
                       (const char *)msg, len);
    }

    /* ---- P5-2：reply_last 缓存 ---- */
    sip_tr_reply_ctx_set(t, s_cur_conn, &s_cur_conn->peer);
    g_rx_proto = s_cur_conn->is_tls ? SIP_TR_TLS : SIP_TR_TCP;

    t->cfg.rx(t->cfg.rx_ud,
              s_cur_conn->is_tls ? SIP_TR_TLS : SIP_TR_TCP,
              &s_cur_conn->peer, NULL, (const char *)msg, len);
    return 0;
}

static int feed_framer(sip_transport_t *t, tr_conn_t *c)
{
    frame_rc_t frc = FRAME_NEED_MORE;
    int nm = 0;
    s_cur_conn = c;
    tcp_framer_feed(&c->fr, NULL, 0, frame_cb, t, &frc, &nm);
    s_cur_conn = NULL;
    if (frc == FRAME_OVERFLOW || frc == FRAME_PROTO) {
        conn_close(t, c->fd);
        return -1;
    }
    /* 空闲回落：分帧缓冲按需扩容后，未消费字节已不超出空闲上限则收缩回去，
     * 避免偶发大报文让长连接永久背负大缓冲（realloc 失败静默保留原缓冲不断连）。 */
    size_t max_cap = t->cfg.max_msg * 2 + 16;
    size_t idle_cap = max_cap < TCP_RBUF_IDLE_CAP ? max_cap : TCP_RBUF_IDLE_CAP;
    if (idle_cap < 1) idle_cap = 1;
    if (c->fr.cap > idle_cap && c->fr.end <= idle_cap) {
        uint8_t *nb = realloc(c->fr.buf, idle_cap);
        if (nb) {
            c->fr.buf = nb;
            c->fr.cap = idle_cap;
        }
    }
    return 0;
}

static void on_conn_event(int fd, uint32_t ev, void *arg)
{
    sip_transport_t *t = (sip_transport_t *)arg;
    if (ev & (EPOLLHUP | EPOLLERR)) {
        conn_close(t, fd);
        return;
    }
    int i = conn_idx(t, fd);
    if (i < 0)
        return;
    tr_conn_t *c = t->conns[i];

#ifdef NSBC_WITH_OPENSSL
    if (c->is_tls && c->tls && !c->tls_ok) {
        /* 非阻塞握手：WANT_READ/WRITE 切换 epoll 关注位（掩码修改统一在 sbuf_lock 内） */
        for (;;) {
            tls_hs_state_t hs = tls_handshake_step(c->tls);
            if (hs == TLS_HS_OK) {
                c->tls_ok = 1;
                pthread_mutex_lock(&c->sbuf_lock);
                (void)reactor_mod(c->home_reactor, fd, tcp_base_events(c));
                pthread_mutex_unlock(&c->sbuf_lock);
                break;
            }
            if (hs == TLS_HS_WANT_READ) {
                /* 握手 WANT_READ 不挂 EPOLLOUT 防空转；握手完成后恢复 tcp_base_events */
                pthread_mutex_lock(&c->sbuf_lock);
                (void)reactor_mod(c->home_reactor, fd, EPOLLIN | EPOLLRDHUP);
                pthread_mutex_unlock(&c->sbuf_lock);
                return;
            }
            if (hs == TLS_HS_WANT_WRITE) {
                pthread_mutex_lock(&c->sbuf_lock);
                (void)reactor_mod(c->home_reactor, fd,
                                  EPOLLIN | EPOLLOUT | EPOLLRDHUP);
                pthread_mutex_unlock(&c->sbuf_lock);
                return;
            }
            conn_close(t, fd);
            return;
        }
    }
#endif

    /* ---- 发送队列 flush（必须在 TLS 握手 OK 之后） ----
     * EPOLLOUT 常规触发；TLS 写曾因 WANT_READ 暂摘 EPOLLOUT 时，在 EPOLLIN 到达补一次 flush。 */
    if ((!c->is_tls || c->tls_ok) && c->sbuf_want_epollout &&
        ((ev & EPOLLOUT) || ((ev & EPOLLIN) && c->tls_want_read))) {
        int rc = sip_tcp_flush(t, c);
        if (rc < 0) {
            conn_close(t, fd);
            return;
        }
    }

    /* ---- EPOLLIN：数据接收 ---- */
    for (;;) {
        size_t off = c->fr.end;
        size_t room = off < c->fr.cap ? c->fr.cap - off : 0;
        if (room == 0) {
            if (feed_framer(t, c) < 0)
                return;
            off = c->fr.end;
            room = off < c->fr.cap ? c->fr.cap - off : 0;
            if (room == 0) {
                /* 喂给分帧器后仍无空间：按需倍增接收分帧缓冲（上限 max_msg*2+16）；
                 * 全程只用数值偏移 off，realloc 后从 c->fr.buf 重新取地址，不跨 realloc 用旧指针。 */
                size_t max_cap = t->cfg.max_msg * 2 + 16;
                size_t old_cap = c->fr.cap;
                size_t new_cap = (old_cap > max_cap / 2) ? max_cap : old_cap * 2;
                if (new_cap <= old_cap || new_cap > max_cap || off >= max_cap) {
                    static uint32_t s_rbuf_ovf_log = 0;
                    uint32_t seq = __atomic_add_fetch(&s_rbuf_ovf_log, 1u, __ATOMIC_RELAXED);
                    if (seq <= 16u || (seq % 1024u) == 0u) {
                        llog(LOG_WARN, "sip",
                             "tcp rbuf full over limit, close fd=%d cap=%zu max=%zu (n=%u)",
                             fd, old_cap, max_cap, seq);
                    }
                    conn_close(t, fd);
                    return;
                }
                uint8_t *nb = realloc(c->fr.buf, new_cap);
                if (!nb) {
                    static uint32_t s_rbuf_nomem_log = 0;
                    uint32_t seq = __atomic_add_fetch(&s_rbuf_nomem_log, 1u, __ATOMIC_RELAXED);
                    if (seq <= 16u || (seq % 1024u) == 0u) {
                        /* 日志在 conn_close 之前打印：conn_close 后 c 可能已 free，绝不再访问 c */
                        llog(LOG_WARN, "sip",
                             "tcp rbuf realloc OOM, close fd=%d old_cap=%zu new_cap=%zu (n=%u)",
                             fd, old_cap, new_cap, seq);
                    }
                    conn_close(t, fd);
                    return;
                }
                c->fr.buf = nb;
                c->fr.cap = new_cap;
                off = c->fr.end;
                room = c->fr.cap - off;
            }
        }
        ssize_t r;
#ifdef NSBC_WITH_OPENSSL
        if (c->is_tls && c->tls) {
            int want = 0;
            r = tls_read(c->tls, c->fr.buf + off, room, &want);
            if (r == NSBC_AGAIN) {
                /* 保留发送队列仍需的 EPOLLOUT（sbuf_want_epollout 且非写卡 WANT_READ） */
                pthread_mutex_lock(&c->sbuf_lock);
                uint32_t rd_ev = tcp_base_events(c);
                if (want == TLS_WANT_WRITE)
                    rd_ev |= EPOLLOUT;
                (void)reactor_mod(c->home_reactor, fd, rd_ev);
                pthread_mutex_unlock(&c->sbuf_lock);
                break;
            }
            if (r == 0) {
                conn_close(t, fd);
                return;
            }
            if (r < 0) {
                conn_close(t, fd);
                return;
            }
        } else
#endif
        {
            r = recv(fd, c->fr.buf + off, room, 0);
            if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                break;
            if (r == 0) {
                conn_close(t, fd);
                return;
            }
            if (r < 0) {
                conn_close(t, fd);
                return;
            }
        }
        c->fr.end = off + (size_t)r;
        if (feed_framer(t, c) < 0)
            return;
    }
    /* 上面 tls_read 可能已在 OpenSSL 内部消化了唤醒 tls_write 所需的控制记录（socket 上不再触发新 EPOLLIN），
     * 若发送仍卡在 tls_want_read 且有积压数据，收尾再补试一次 flush（仅此一次，不循环自旋）。
     * 能走到这里说明本轮未调用 conn_close，c 仍存活；仍判 dead/in_use 防御回调内关闭。 */
    if (!c->dead && c->in_use && c->is_tls && c->tls_ok &&
        c->tls_want_read && c->sbuf_want_epollout) {
        if (sip_tcp_flush(t, c) < 0 && !c->dead)
            conn_close(t, fd);
    }
}

/* F-04 修复：TCP accept 在 reactor[0] 线程，但新连接的 home_reactor
 * 可能是 [1..N]。reactor_add 跨 owner 线程不安全（并发读写 slot 表）。
 * 改为 reactor_call 在 owner 线程执行 reactor_add。 */
typedef struct {
    reactor_t *r;
    int fd;
    uint32_t events;
    reactor_cb_fn cb;
    void *ud;
    int result;
    tr_conn_t *c;    /* reactor_add 成功后在 owner 线程内置 ev_added=1 */
} tcp_accept_add_args_t;

static int tcp_accept_add_fn(void *arg)
{
    tcp_accept_add_args_t *a = (tcp_accept_add_args_t *)arg;
    a->result = reactor_add(a->r, a->fd, a->events, a->cb, a->ud);
    if (a->result == NSBC_OK && a->c) {
        __atomic_store_n(&a->c->ev_added, 1, __ATOMIC_RELEASE);
        /* reactor_add 前可能已有并发入队但因未入 epoll 导致 MOD 失败：补同步一次 EPOLLOUT */
        pthread_mutex_lock(&a->c->sbuf_lock);
        uint32_t m = tcp_base_events(a->c);
        if (a->c->is_tls && !a->c->tls_ok)
            m |= EPOLLOUT;
        (void)reactor_mod(a->r, a->fd, m);
        pthread_mutex_unlock(&a->c->sbuf_lock);
    }
    return NSBC_OK;  /* task 本身成功，结果在 a->result 中 */
}

static tr_conn_t *conn_accept(sip_transport_t *t, int lfd, int is_tls)
{
    nsbc_sa_t peer;
    int fd = net_tcp_accept(lfd, &peer);
    if (fd < 0)
        return NULL;
    if (t->conns_n >= t->cfg.tcp_conn_max) {
        close(fd);
        llog(LOG_WARN, "sip", "tcp conn limit %d, reject",
             t->cfg.tcp_conn_max);
        return NULL;
    }
    /* per-IP 连接计数（防单 IP SYN flood 打满全局 conn_max）
     * 精确 IP key 开放寻址表：不同 IP 不再因哈希碰撞互相挤占配额。
     * 成功后此计数必然 +1，后续所有失败回滚路径统一调 ip_conn_dec(t, &peer)。 */
    uint32_t ip_live = 0;
    int per_ip_max = t->cfg.tcp_conn_per_ip > 0 ? t->cfg.tcp_conn_per_ip : 50;
    int prc = ip_conn_try_inc(t, &peer, (uint32_t)per_ip_max, &ip_live);
    if (prc <= 0) {
        close(fd);
        static uint32_t s_ip_rej_log = 0;
        uint32_t seq = __atomic_add_fetch(&s_ip_rej_log, 1u, __ATOMIC_RELAXED);
        if (seq <= 16u || (seq % 256u) == 0u) {
            char pip[INET6_ADDRSTRLEN] = {0};
            nsbc_sa_fmt(&peer, pip, sizeof(pip));
            if (prc == 0) {
                llog(LOG_WARN, "sip",
                     "tcp per-IP conn limit %d exceeded, reject peer=%s (live_ips=%u n=%u)",
                     per_ip_max, pip, ip_live, seq);
            } else {
                llog(LOG_WARN, "sip",
                     "tcp per-IP table full/probe saturated, reject peer=%s (live_ips=%u cap=%u n=%u)",
                     pip, ip_live, (unsigned)IP_HT_CAP, seq);
            }
        }
        return NULL;
    }
    /* P3: conn_lock 保护 conns_cap realloc（与 conn_close 并发） */
    pthread_mutex_lock(&t->conn_lock);
    if (fd >= t->conns_cap) {
        int cap = t->conns_cap ? t->conns_cap * 2 : 256;
        while (cap <= fd)
            cap *= 2;
        tr_conn_t **nv = realloc(t->conns, (size_t)cap * sizeof(*nv));
        if (!nv) {
            pthread_mutex_unlock(&t->conn_lock);
            /* 回退 per-IP 连接计数，否则分配失败一次就永久占用该 IP 的配额 */
            ip_conn_dec(t, &peer);
            close(fd);
            return NULL;
        }
        memset(nv + t->conns_cap, 0,
               (size_t)(cap - t->conns_cap) * sizeof(*nv));
        t->conns = nv;
        t->conns_cap = cap;
    }
    pthread_mutex_unlock(&t->conn_lock);
    tr_conn_t *c = calloc(1, sizeof(*c));
    if (!c) {
        /* 回退 per-IP 连接计数，否则分配失败一次就永久占用该 IP 的配额 */
        ip_conn_dec(t, &peer);
        close(fd);
        return NULL;
    }
    c->fd = fd;
    c->in_use = 1;
    c->dead = 0;
    c->refcount = 1;          /* idx 表 + reactor 回调各持一份 — 接受即 1 */
    c->is_tls = is_tls;
    c->peer = peer;
    /* P3: TCP/TLS 连接按 (proto, peer) hash 路由到 reactor。
     * 保证同一 peer 的连接落到同一 reactor（减少跨 reactor 同步）。
     * cfg->mgr == NULL 时退回 reactor[0]（t->cfg.re）。 */
    if (t->cfg.mgr) {
        uint64_t h = conn_key_hash(is_tls, &peer);
        unsigned rid = reactor_mgr_route(t->cfg.mgr, h);
        c->home_reactor = reactor_mgr_get(t->cfg.mgr, rid);
    }
    if (!c->home_reactor)
        c->home_reactor = t->cfg.re;
    /* TCP socket 选项：防半开连接 / idle 占 fd
     *   SO_KEEPALIVE=1（保活探测，空闲 2h 后 OS 自动探测）
     *   TCP_USER_TIMEOUT=idle_timeout_ms（强制断链，默认 30s）
     * TCP_USER_TIMEOUT 是 Linux 专有，但内核 <2.6.37 时 setsockopt 失败
     * 会 silent ignore — 不影响功能。 */
    {
        int keep = 1;
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &keep, sizeof(keep));
    }
    {
        int uto = t->cfg.tcp_idle_timeout_ms > 0
                  ? t->cfg.tcp_idle_timeout_ms : 30000;
        /* 毫秒单位（Linux 4.x+）；老内核 silent ignore */
#if defined(TCP_USER_TIMEOUT)
        setsockopt(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &uto, sizeof(uto));
#else
        (void)uto;
#endif
    }
    /* 分帧接收缓冲独立堆分配：初始 4KB（若 max_msg 预算更小则按预算），
     * on_conn_event 按需倍增至 max_msg*2+16，feed_framer 空闲时回落。 */
    size_t max_fcap = t->cfg.max_msg * 2 + 16;
    size_t rinit_cap = max_fcap < TCP_RBUF_INIT ? max_fcap : TCP_RBUF_INIT;
    if (rinit_cap == 0) rinit_cap = 1;
    uint8_t *rbuf = malloc(rinit_cap);
    if (!rbuf) {
        ip_conn_dec(t, &peer);
        free(c);
        close(fd);
        llog(LOG_WARN, "sip",
             "conn_accept: rbuf alloc failed fd=%d, per-IP count rolled back", fd);
        return NULL;
    }
    tcp_framer_init(&c->fr, rbuf, rinit_cap, t->cfg.max_msg);
    /* 发送缓冲初始 32KB，最大单 SIP 消息 ~6KB × 多帧缓冲足够；
     * 不够时自动扩容（sip_tcp_enqueue 里 realloc）。
     * 更新：初始改为 4KB（TCP_SBUF_INIT）按需倍增，上限 256KB（TCP_SBUF_MAX）。 */
    c->sbuf_cap = TCP_SBUF_INIT;
    c->sbuf = malloc(c->sbuf_cap);
    if (!c->sbuf) {
        /* P2-12：回退 per-IP 连接计数。此时 conns_n 尚未 ++（在函数末尾），
         * 不能再 --，否则计数变负导致 conn limit 失效。
         * 此时 sbuf_lock 尚未 pthread_mutex_init，绝不能 destroy 它。 */
        ip_conn_dec(t, &peer);
        free(c->fr.buf);
        free(c);
        t->conns[fd] = NULL;
        close(fd);
        llog(LOG_WARN, "sip",
             "conn_accept: sbuf alloc failed fd=%d, per-IP count rolled back", fd);
        return NULL;
    }
    c->sbuf_head = c->sbuf_tail = 0;
    c->sbuf_want_epollout = 0;
    pthread_mutex_init(&c->sbuf_lock, NULL);
    /* ---- 插入 (proto, peer) 哈希表（延后到 c->tls 创建完成后，见下方 reactor_add 之前） ---- */
    c->idx_next = NULL;
    /* P3: conn_lock 保护 conns[] 写入（与 conn_close 并发） */
    pthread_mutex_lock(&t->conn_lock);
    t->conns[fd] = c;
    ++t->conns_n;
    pthread_mutex_unlock(&t->conn_lock);
#ifdef NSBC_WITH_OPENSSL
    if (is_tls) {
        void *tls_ctx = __atomic_load_n(&t->cfg.tls_ctx, __ATOMIC_ACQUIRE);
        if (tls_ctx) {
            c->tls = tls_conn_accept((tls_ctx_t *)tls_ctx, fd);
            if (!c->tls) {
                /* 从哈希表摘除（已在前面插入） */
                if (t->idx.slots) {
                    pthread_mutex_lock(&t->idx.lock);
                    uint64_t h = conn_key_hash(is_tls, &peer);
                    size_t b = h & (CONN_IDX_CAP - 1);
                    tr_conn_t **pp = &t->idx.slots[b];
                    while (*pp && *pp != c) pp = &(*pp)->idx_next;
                    if (*pp) { *pp = c->idx_next; --t->idx.n; }
                    pthread_mutex_unlock(&t->idx.lock);
                }
                free(c->sbuf); pthread_mutex_destroy(&c->sbuf_lock);
                free(c->fr.buf);
                pthread_mutex_lock(&t->conn_lock);
                t->conns[fd] = NULL;
                --t->conns_n;
                pthread_mutex_unlock(&t->conn_lock);
                /* 补回原路径遗漏的 per-IP 计数回滚（在 conn_lock 外、free(c) 前） */
                ip_conn_dec(t, &peer);
                free(c);
                close(fd);
                return NULL;
            }
        }
    }
#else
    if (is_tls) {
        llog(LOG_ERR, "sip", "TLS listener requires NSBC_WITH_OPENSSL");
        /* 从哈希表摘除 */
        if (t->idx.slots) {
            pthread_mutex_lock(&t->idx.lock);
            uint64_t h = conn_key_hash(is_tls, &peer);
            size_t b = h & (CONN_IDX_CAP - 1);
            tr_conn_t **pp = &t->idx.slots[b];
            while (*pp && *pp != c) pp = &(*pp)->idx_next;
            if (*pp) { *pp = c->idx_next; --t->idx.n; }
            pthread_mutex_unlock(&t->idx.lock);
        }
        pthread_mutex_lock(&t->conn_lock);
        t->conns[fd] = NULL;
        --t->conns_n;
        pthread_mutex_unlock(&t->conn_lock);
        free(c->sbuf); pthread_mutex_destroy(&c->sbuf_lock);
        free(c->fr.buf);
        /* 补回原路径遗漏的 per-IP 计数回滚，并给 conns[] 清理补 conn_lock */
        ip_conn_dec(t, &peer);
        free(c);
        close(fd);
        return NULL;
    }
#endif
    /* 在 c->tls 就绪后、reactor_add 前插入 (proto, peer) 哈希表：
     * - 保证 sip_tr_send 查到连接时 c->tls 已创建，不会误走裸 send；
     * - reactor_add 若稍后才完成，tcp_accept_add_fn 会补同步 sbuf 需要的 EPOLLOUT；
     * - 同时保持“先 idx 后 reactor_add”的原有次序，conn_close 摘除计数对称。 */
    if (t->idx.slots) {
        pthread_mutex_lock(&t->idx.lock);
        uint64_t h = conn_key_hash(is_tls, &peer);
        size_t bucket = h & (CONN_IDX_CAP - 1);
        c->idx_next = t->idx.slots[bucket];
        t->idx.slots[bucket] = c;
        ++t->idx.n;
        pthread_mutex_unlock(&t->idx.lock);
    }
    /* F-04 修复：通过 reactor_call 在 home_reactor owner 线程执行 reactor_add。
     * 跨线程直接调 reactor_add 会并发写 owner-only 的 callback slot 表。 */
    {
        tcp_accept_add_args_t aa;
        aa.r = c->home_reactor;
        aa.fd = fd;
        aa.events = is_tls ? (EPOLLIN | EPOLLOUT | EPOLLRDHUP)
                           : (EPOLLIN | EPOLLRDHUP);
        aa.cb = on_conn_event;
        aa.ud = t;
        aa.result = NSBC_OK;
        aa.c = c;
        int rc = reactor_call(c->home_reactor, tcp_accept_add_fn, &aa);
        if (rc != NSBC_OK || aa.result != NSBC_OK) {
            llog(LOG_ERR, "sip",
                 "conn_accept: reactor_add failed rc=%d add_rc=%d fd=%d",
                 rc, aa.result, fd);
            /* 回滚：从 conns[] 和哈希表摘除，关闭 fd，释放 conn */
            if (t->idx.slots) {
                pthread_mutex_lock(&t->idx.lock);
                uint64_t h = conn_key_hash(is_tls, &peer);
                size_t b = h & (CONN_IDX_CAP - 1);
                tr_conn_t **pp = &t->idx.slots[b];
                while (*pp && *pp != c) pp = &(*pp)->idx_next;
                if (*pp) { *pp = c->idx_next; --t->idx.n; }
                pthread_mutex_unlock(&t->idx.lock);
            }
#ifdef NSBC_WITH_OPENSSL
            if (c->tls) tls_conn_free(c->tls);
#endif
            pthread_mutex_lock(&t->conn_lock);
            t->conns[fd] = NULL;
            --t->conns_n;
            pthread_mutex_unlock(&t->conn_lock);
            free(c->sbuf); pthread_mutex_destroy(&c->sbuf_lock);
            free(c->fr.buf);
            /* 补回原路径遗漏的 per-IP 计数回滚（在 conn_lock 外、free(c) 前） */
            ip_conn_dec(t, &peer);
            free(c);
            close(fd);
            return NULL;
        }
    }
    return c;
}

/* P1-10 RACE-FIX：add_listeners 可能由 OAM/UDS 线程（profile reload）调用，
 * 而 reactor_add 会改写 owner-only 的 slots 表，必须投递到该 reactor 的
 * loop 线程执行。reactor_call 在 owner 线程内联、跨线程排队。 */
typedef struct {
    reactor_t *r;
    int fd;
    uint32_t events;
    reactor_cb_fn cb;
    void *arg;
    int rc;
} sip_reactor_add_arg_t;

static int sip_reactor_add_fn(void *p)
{
    sip_reactor_add_arg_t *a = (sip_reactor_add_arg_t *)p;
    a->rc = reactor_add(a->r, a->fd, a->events, a->cb, a->arg);
    return a->rc;
}

static int sip_tr_reactor_add(reactor_t *r, int fd, uint32_t events,
                              reactor_cb_fn cb, void *arg)
{
    if (!r) return NSBC_INVAL;
    sip_reactor_add_arg_t a = { r, fd, events, cb, arg, NSBC_OK };
    int rc = reactor_call(r, sip_reactor_add_fn, &a);
    return rc == NSBC_OK ? a.rc : rc;
}

/* P1-12 RACE-FIX：on_udp_event 的 zombie fd 清理只处理当前 reactor 自己的
 * slot（reactor_del 必须由 owner 线程执行）。不能再向其他 reactor 阻塞
 * reactor_call：多个 reactor 同时进入本分支时会互相 cond_wait → ABBA 死锁；
 * 且该 fd 号可能已被其他 reactor 复用为活跃连接，跨 reactor 删除会误杀。
 * 若某个 reactor 也残留同一个僵尸 fd，它会在自己的回调里自愈。 */

static void on_tcp_accept(int fd, uint32_t ev, void *arg)
{
    (void)ev;
    sip_transport_t *t = (sip_transport_t *)arg;
    /* 判断 fd 是否属于 TLS listener：遍历 tls_lfds 数组（clock 保护） */
    int is_tls = 0;
    pthread_mutex_lock(&t->clock);
    for (int i = 0; i < t->tls_count; ++i) {
        if (t->tls_lfds[i] == fd) { is_tls = 1; break; }
    }
    pthread_mutex_unlock(&t->clock);
    for (;;) {
        if (!conn_accept(t, fd, is_tls))
            break;
    }
}

/* ------------------------------------------------------------------ */
/* UDP 接收                                                             */
/* ------------------------------------------------------------------ */
static void on_udp_event(int fd, uint32_t ev, void *arg)
{
    (void)ev;
    sip_transport_t *t = (sip_transport_t *)arg;
    /* 校验 fd 是否为当前已知监听（clock 保护，与 add/sync 增删互斥） */
    int known_fd = 0;
    pthread_mutex_lock(&t->clock);
    for (int i = 0; i < t->udp_fd_count; ++i) {
        if (t->udp_fds[i] == fd) { known_fd = 1; break; }
    }
    pthread_mutex_unlock(&t->clock);
    if (!known_fd) {
        /* 真 ghost：udp_fds[] 完全找不到这个 fd
         * （不是 add_listeners 的问题，是 close race / fd 复用）
         *
         * 修复：降级 LOG_DEBUG + reactor_del 摘掉僵尸 fd
         * （注意：跨 reactor callback 里 reactor_del 会触发 reactor_mgr 遍历，
         *   在 reactor callback 上下文里调 reactor_del 对 owner reactor 安全） */
        static __thread uint64_t ghost_count = 0;
        ghost_count++;
        if (ghost_count % 500 == 1) {
            llog(LOG_DEBUG, "sip", "on_udp_event: ghost fd=%d (no udp_fds match) "
                 "reactor_del, total_ghost=%lu", fd, ghost_count);
        }
        if (t->cfg.mgr) {
            unsigned n = reactor_mgr_count(t->cfg.mgr);
            for (unsigned k = 0; k < n; ++k) {
                reactor_t *rk = reactor_mgr_get(t->cfg.mgr, k);
                if (rk && reactor_is_current(rk)) {
                    (void)reactor_del(rk, fd);
                    break;
                }
            }
        } else if (t->cfg.re) {
            (void)reactor_del(t->cfg.re, fd);
        }
        /* 注意：不 close(fd) —— 无法确认是不是合法 listener。reactor_del
         * 已经阻止 reactor 继续触发 EPOLLIN，不会再空转。close 可能杀掉
         * 合法 UDP listener（虽然 udp_fds[] 找不到） */
        return;
    }

    /* per_reactor_rx/dg 按 reactor 下标独占分配（0..n_rx-1），每个 reactor 线程只能用本 reactor 的组。
     * 不能再用 udp_fds 数组下标（% n_rx）：动态 add_listeners 的 fd 全挂在 reactor[0]、
     * sync_from_profiles 关闭旧 fd 又会左移压缩 udp_fds，都会使数组下标与所属 reactor 错位，
     * 导致两个 reactor 并发写同一 rx/dg 串包。这里按当前执行线程的 reactor_is_current 定位槽位，
     * 动态添加（全部在 reactor[0]）自然落到 0 号专属槽，与 reactor[k] 的槽位永不冲突。 */
    int effective_rx_idx = -1;
    if (t->cfg.mgr) {
        unsigned n = reactor_mgr_count(t->cfg.mgr);
        for (unsigned k = 0; k < n && k < (unsigned)t->n_rx; ++k) {
            reactor_t *rk = reactor_mgr_get(t->cfg.mgr, k);
            if (rk && reactor_is_current(rk)) {
                effective_rx_idx = (int)k;
                break;
            }
        }
    } else if (t->cfg.re && reactor_is_current(t->cfg.re)) {
        effective_rx_idx = 0;
    }
    if (effective_rx_idx < 0)
        effective_rx_idx = 0; /* 兜底（正常 epoll 回调必命中上面某个 reactor） */
    net_rx_t *rx = &t->per_reactor_rx[effective_rx_idx];
    net_dgram_t *dg = t->per_reactor_dg[effective_rx_idx];
    /* 先用 fd 拿监听端口，后面填到每个 dgram 的 local.port 上 */
    uint16_t bind_port = 0;
    {
        struct sockaddr_in sin; socklen_t sl = sizeof(sin);
        if (getsockname(fd, (struct sockaddr *)&sin, &sl) == 0)
            bind_port = ntohs(sin.sin_port);
    }
    for (;;) {
        net_rx_prepare(rx, dg);
        int n = net_rx_recv(fd, rx, dg);
        if (n <= 0)
            break;
        for (int i = 0; i < n; ++i) {
            net_dgram_t *d = &dg[i];
            /* 补上监听端口（IP 来自 IP_PKTINFO，端口来自 getsockname） */
            if (bind_port > 0 && d->local.len > 0 &&
                d->local.ss.ss_family == AF_INET) {
                ((struct sockaddr_in *)&d->local.ss)->sin_port = htons(bind_port);
            }
            udp_cl_rc_t cr = sip_udp_cl_check((const char *)d->buf, d->len,
                                              t->cfg.max_msg);
            if (cr == UDP_CL_DROP)
                continue;
            if (cr == UDP_CL_BAD400) {
                /* SHOULD 400：截断报文解析不可靠，P0 记录并丢弃 */
                llog(LOG_INFO, "sip", "truncated UDP datagram %zuB, drop",
                     d->len);
                continue;
            }
            /* reactor 层前置封禁检查：auto-ban 表 + 静态 CIDR 黑名单。
             * 只查 IP，不查 UA/号码前缀（需要 parse 后的头，放 b2bua 层）。
             * 省掉被封 IP 的 sip_parse_ex + b2b_on_rx 调用栈开销。 */
            if (security_is_blocked(&d->peer)) {
                if (g_sip_trace) {
                    char dip[INET6_ADDRSTRLEN] = {0};
                    uint16_t dport = nsbc_sa_port(&d->peer);
                    nsbc_sa_fmt(&d->peer, dip, sizeof(dip));
                    sip_trace_dump("UDP", 0, dip, dport,
                                   (const char *)d->buf, d->len);
                }
                static unsigned blk = 0;
                if (blk++ % 1024 == 0) {
                    char dip[INET6_ADDRSTRLEN] = {0};
                    nsbc_sa_fmt(&d->peer, dip, sizeof(dip));
                    llog(LOG_NOTICE, "sip",
                         "UDP reactor silent-drop: blocked ip=%s (dropped=%u)",
                         dip, blk);
                }
                continue;
            }
            /* SIP trace RX（开关 g_sip_trace=1 时才打；blocked 路径上面已打） */
            if (g_sip_trace) {
                char dip[INET6_ADDRSTRLEN] = {0};
                uint16_t dport = nsbc_sa_port(&d->peer);
                nsbc_sa_fmt(&d->peer, dip, sizeof(dip));
                sip_trace_dump("UDP", 0, dip, dport,
                               (const char *)d->buf, d->len);
            }
            /* ---- P5-2：reply_last 缓存 ---- */
            sip_tr_reply_ctx_set(t, NULL, &d->peer);
            g_rx_proto = SIP_TR_UDP;
            t->cfg.rx(t->cfg.rx_ud, SIP_TR_UDP, &d->peer, &d->local,
                      (const char *)d->buf, d->len);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 创建/销毁/发送                                                       */
/* ------------------------------------------------------------------ */
int sip_tr_create(const sip_tr_cfg_t *cfg, sip_transport_t **out)
{
    sip_transport_t *t = calloc(1, sizeof(*t));
    if (!t)
        return NSBC_NOMEM;
    t->cfg = *cfg;
    /* listen_ip 必须独立持有：cfg 来自调用者栈（signaling.c::sig_start 局部数组），
     * sig_start 返回后栈帧即释放；sync_from_profiles / add_listeners 在 reload 时
     * 用到 t->cfg.listen_ip，如果不 strdup 就是野指针 → bind 失败打印乱码地址。 */
    if (cfg->listen_ip && cfg->listen_ip[0]) {
        t->cfg.listen_ip = strdup(cfg->listen_ip);
        if (!t->cfg.listen_ip) {
            free(t);
            return NSBC_NOMEM;
        }
    }
    pthread_mutex_init(&t->conn_lock, NULL);
    pthread_mutex_init(&t->clock, NULL);
    /* per-IP 连接计数表：哈希槽数组在所有互斥锁 init 之后分配，
     * 以便失败时安全走 sip_tr_destroy 统一清理。 */
    pthread_mutex_init(&t->ip_conn_lock, NULL);
    /* ---- 初始化 (proto, peer) 哈希表 ---- */
    pthread_mutex_init(&t->idx.lock, NULL);
    t->idx.slots = calloc(CONN_IDX_CAP, sizeof(tr_conn_t *));
    t->ip_slots = calloc(IP_HT_CAP, sizeof(*t->ip_slots));
    t->ip_live = 0;
    t->ip_tombs = 0;
    if (!t->idx.slots || !t->ip_slots) {
        sip_tr_destroy(t);
        return NSBC_NOMEM;
    }
    t->idx.n = 0;

    /* P3: per-reactor UDP 接收缓冲分配——原来单组 t->rx/t->dg，多 reactor 并发写 race。
     * 按 reactor 数量分配 N 组 rx + 二维 dg 数组，每组独立 NET_BATCH 个 net_dgram_t。 */
    t->n_rx = cfg->mgr ? reactor_mgr_count(cfg->mgr) : 1;
    if (t->n_rx == 0) t->n_rx = 1;
    if (t->n_rx > SIP_TR_FD_MAX) {
        llog(LOG_WARN, "sip", "n_rx=%u exceeds SIP_TR_FD_MAX=%d, capping",
             t->n_rx, SIP_TR_FD_MAX);
        t->n_rx = SIP_TR_FD_MAX;
    }
    t->per_reactor_rx = calloc((size_t)t->n_rx, sizeof(net_rx_t));
    t->per_reactor_dg = calloc((size_t)t->n_rx, sizeof(net_dgram_t[NET_BATCH]));
    if (!t->per_reactor_rx || !t->per_reactor_dg) {
        sip_tr_destroy(t);
        return NSBC_NOMEM;
    }
    /* 初始化每组 dg[i].buf —— reactor 内部各线程独立使用自己的组 */
    for (int r = 0; r < t->n_rx; ++r) {
        for (int i = 0; i < NET_BATCH; ++i) {
            t->per_reactor_dg[r][i].cap = cfg->max_msg;
            t->per_reactor_dg[r][i].buf = malloc(cfg->max_msg);
            if (!t->per_reactor_dg[r][i].buf) {
                sip_tr_destroy(t);
                return NSBC_NOMEM;
            }
        }
    }
    llog(LOG_INFO, "sip", "per-reactor rx/dg allocated n_rx=%d", t->n_rx);

    /* 多 fd 数组初始化：全部 -1（sip_tr_destroy / add_listeners 用） */
    t->udp_fd_count = t->tcp_count = t->tls_count = 0;
    for (int i = 0; i < SIP_TR_FD_MAX; ++i) {
        t->udp_fds[i] = -1;
        t->udp_fd_re[i] = NULL;
        t->tcp_lfds[i] = -1;
        t->tls_lfds[i] = -1;
    }

    /* dualstack=1: SIP socket 保持 IPv6 通配监听双栈。
     * dualstack=0 时收到完整 SIP 包触发 libc segfault（sip parser 处理
     * 假设 sockaddr_in6 结构）。relay socket 单独用 dualstack=0。 */
    net_udp_cfg_t uc = {cfg->reuseport, cfg->rcvbuf_kb * 1024,
                        cfg->sndbuf_kb * 1024, 1, 1};
    if (cfg->enable_udp) {
        /* P3: 多 reactor 时 SO_REUSEPORT 必须强制开启（否则同端口绑多 socket 失败） */
        unsigned n_udp = 1;
        if (cfg->mgr) {
            n_udp = reactor_mgr_count(cfg->mgr);
            if (!cfg->reuseport) {
                llog(LOG_WARN, "sip",
                     "multi-reactor requires SO_REUSEPORT, forcing on");
                uc.reuseport = 1;
            }
            if (n_udp > (unsigned)SIP_TR_FD_MAX) {
                llog(LOG_WARN, "sip", "reactor count %u exceeds SIP_TR_FD_MAX=%d, capping",
                     n_udp, SIP_TR_FD_MAX);
                n_udp = SIP_TR_FD_MAX;
            }
        }

        for (unsigned i = 0; i < n_udp; ++i) {
            int fd = net_udp_open(cfg->listen_ip, cfg->udp_port, &uc);
            if (fd < 0) {
                llog(LOG_CRIT, "sip", "udp listen %s:%u [reactor %u] failed",
                     cfg->listen_ip, cfg->udp_port, i);
                /* rollback：已创建的 UDP fds 统一由 sip_tr_destroy 关闭（勿在此先 close 造成二次 close） */
                sip_tr_destroy(t);
                return NSBC_ERR;
            }
            reactor_t *r = cfg->mgr ? reactor_mgr_get(cfg->mgr, i) : cfg->re;
            t->udp_fds[t->udp_fd_count] = fd;
            t->udp_fd_re[t->udp_fd_count] = r;
            t->udp_fd_count++;
            __atomic_store_n(&t->udp_port_cache_valid, 0, __ATOMIC_RELEASE);
            reactor_add(r, fd, EPOLLIN, on_udp_event, t);
            llog(LOG_INFO, "sip", "udp fd=%d bound reactor[%u]", fd, i);
        }
    }
    if (cfg->enable_tcp) {
        int fd = net_tcp_listen(cfg->listen_ip, cfg->tcp_port, 4096,
                                 cfg->reuseport);
        if (fd < 0) {
            llog(LOG_CRIT, "sip", "tcp listen %s:%u failed",
                 cfg->listen_ip, cfg->tcp_port);
            sip_tr_destroy(t);
            return NSBC_ERR;
        }
        t->tcp_lfds[0] = fd;
        t->tcp_count = 1;
        reactor_add(t->cfg.re, fd, EPOLLIN, on_tcp_accept, t);
    }
    if (cfg->enable_tls) {
        int fd = net_tcp_listen(cfg->listen_ip, cfg->tls_port, 4096,
                                 cfg->reuseport);
        if (fd < 0) {
            llog(LOG_CRIT, "sip", "tls listen %s:%u failed",
                 cfg->listen_ip, cfg->tls_port);
            sip_tr_destroy(t);
            return NSBC_ERR;
        }
        t->tls_lfds[0] = fd;
        t->tls_count = 1;
        reactor_add(t->cfg.re, fd, EPOLLIN, on_tcp_accept, t);
    }
    *out = t;
    return NSBC_OK;
}

void sip_tr_set_rx_ud(sip_transport_t *t, void *ud)
{
    if (t)
        t->cfg.rx_ud = ud;
}

/* TLS ctx 热替换（SIGHUP reload 证书续期用）*/
void sip_tr_set_tls_ctx(sip_transport_t *t, void *ctx)
{
    if (t)
        __atomic_store_n(&t->cfg.tls_ctx, ctx, __ATOMIC_RELEASE);
}

void sip_tr_destroy(sip_transport_t *t)
{
    if (!t)
        return;
    /* 关闭所有多端口监听 fd */
    for (int i = 0; i < t->udp_fd_count; ++i) {
        if (t->udp_fds[i] >= 0) close(t->udp_fds[i]);
    }
    for (int i = 0; i < t->tcp_count; ++i) {
        if (t->tcp_lfds[i] >= 0) close(t->tcp_lfds[i]);
    }
    for (int i = 0; i < t->tls_count; ++i) {
        if (t->tls_lfds[i] >= 0) close(t->tls_lfds[i]);
    }
    t->udp_fd_count = t->tcp_count = t->tls_count = 0;
    if (t->conns) {
        for (int i = 0; i < t->conns_cap; ++i) {
            if (t->conns[i]) {
                tr_conn_t *c = t->conns[i];
#ifdef NSBC_WITH_OPENSSL
                if (c->tls) tls_conn_free(c->tls);
#endif
                close(c->fd);
                free(c->sbuf);
                free(c->fr.buf);
                pthread_mutex_destroy(&c->sbuf_lock);
                free(c);
            }
        }
        free(t->conns);
    }
    /* ---- 释放哈希表 ---- */
    free(t->idx.slots);
    free(t->ip_slots);
    pthread_mutex_destroy(&t->idx.lock);
    /* P3: per-reactor rx/dg 清理 */
    if (t->per_reactor_dg) {
        for (int r = 0; r < t->n_rx; ++r) {
            for (int i = 0; i < NET_BATCH; ++i)
                free(t->per_reactor_dg[r][i].buf);
        }
        free(t->per_reactor_dg);
    }
    free(t->per_reactor_rx);
    pthread_mutex_destroy(&t->conn_lock);
    pthread_mutex_destroy(&t->clock);
    pthread_mutex_destroy(&t->ip_conn_lock);
    free((void *)t->cfg.listen_ip);   /* strdup 来的，sip_tr_create 里分配 */
    free(t);
}

int sip_tr_send(sip_transport_t *t, sip_tr_proto_t proto,
                const char *buf, size_t len, const nsbc_sa_t *dst)
{
    if (!t || !buf || len == 0 || !dst)
        return NSBC_INVAL;
    /* SIP trace TX（开关 g_sip_trace=1 时才打） */
    if (g_sip_trace && dst) {
        char dip[INET6_ADDRSTRLEN] = {0};
        uint16_t dport = nsbc_sa_port(dst);
        nsbc_sa_fmt(dst, dip, sizeof(dip));
        const char *ptag = "?";
        if (proto == SIP_TR_UDP) ptag = "UDP";
        else if (proto == SIP_TR_TCP) ptag = "TCP";
        else if (proto == SIP_TR_TLS) ptag = "TLS";
        else if (proto == SIP_TR_WS) ptag = "WS";
        else if (proto == SIP_TR_WSS) ptag = "WSS";
        sip_trace_dump(ptag, 1, dip, dport, buf, len);
    }
    if (proto == SIP_TR_UDP) {
        int udp = -1;
        uint16_t use_port = g_rx_local_port;
        /* ★ P1-30 FIX: g_rx_local_port 为 0（未显式设置，如 registrar/options/UDS 外发
         * 路径）时，用 transport 自身主 fd 绑定的端口作兜底。之前残留上一通电话
         * 的端口 → Via/Contact 宣告与真实 src port 不一致 → 对端/NAT 丢包。 */
        if (use_port == 0 && t->udp_fd_count > 0) {
            struct sockaddr_in sin; socklen_t sl = sizeof(sin);
            if (getsockname(t->udp_fds[0], (struct sockaddr *)&sin, &sl) == 0)
                use_port = ntohs(sin.sin_port);
        }
        /* 诊断：仅在 DEBUG 级别下采集 fd 端口列表（避免热路径 getsockname/strncat 开销） */
        if (log_get_level() >= LOG_DEBUG) {
            char fdlist[256] = {0};
            for (int i = 0; i < t->udp_fd_count && i < 8; ++i) {
                struct sockaddr_in sin; socklen_t sl = sizeof(sin);
                uint16_t p = 0;
                if (t->udp_fds[i] >= 0 &&
                    getsockname(t->udp_fds[i], (struct sockaddr *)&sin, &sl) == 0)
                    p = ntohs(sin.sin_port);
                char tmp[32]; snprintf(tmp, sizeof(tmp), "[%d]fd=%d:port=%u ",
                                       i, t->udp_fds[i], p);
                strncat(fdlist, tmp, sizeof(fdlist) - strlen(fdlist) - 1);
            }
            llog(LOG_DEBUG, "sip-tr",
                 "UDP send: g_rx_local_port=%u fd_count=%d fds=%s",
                 use_port, t->udp_fd_count, fdlist);
        }
        if (use_port > 0 && t->udp_fd_count > 1) {
            /* P3-15：惰性构建 port→fd 缓存，逐包不再循环 getsockname。 */
            if (!__atomic_load_n(&t->udp_port_cache_valid, __ATOMIC_ACQUIRE)) {
                pthread_mutex_lock(&t->ip_conn_lock);
                if (!t->udp_port_cache_valid) {
                    for (int i = 0; i < t->udp_fd_count; ++i) {
                        struct sockaddr_in sin; socklen_t sl = sizeof(sin);
                        uint16_t p = 0;
                        if (t->udp_fds[i] >= 0 &&
                            getsockname(t->udp_fds[i], (struct sockaddr *)&sin, &sl) == 0)
                            p = ntohs(sin.sin_port);
                        t->udp_fd_port[i] = p;
                    }
                    __atomic_store_n(&t->udp_port_cache_valid, 1, __ATOMIC_RELEASE);
                }
                pthread_mutex_unlock(&t->ip_conn_lock);
            }
            for (int i = 0; i < t->udp_fd_count; ++i) {
                if (t->udp_fds[i] >= 0 && t->udp_fd_port[i] == use_port) {
                    udp = t->udp_fds[i];
                    break;
                }
            }
        }
        if (udp < 0 && t->udp_fd_count > 0) {
            udp = t->udp_fds[0];
            llog(LOG_DEBUG, "sip-tr", "UDP send fallback udp_fds[0] fd=%d", udp);
        }
        if (udp < 0) {
            llog(LOG_WARN, "sip-tr", "UDP send: no udp fds!");
            return NSBC_NOTSUP;
        }
        /* ★ 诊断：仅 DEBUG 级别下打印 dst 地址细节 + net_tx_batch 返回值 */
        if (log_get_level() >= LOG_DEBUG) {
            char d_ip[INET6_ADDRSTRLEN] = "-";
            uint16_t d_port = 0;
            if (dst->ss.ss_family == AF_INET) {
                struct sockaddr_in *sin = (struct sockaddr_in *)&dst->ss;
                inet_ntop(AF_INET, &sin->sin_addr, d_ip, sizeof(d_ip));
                d_port = ntohs(sin->sin_port);
            } else if (dst->ss.ss_family == AF_INET6) {
                struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&dst->ss;
                inet_ntop(AF_INET6, &sin6->sin6_addr, d_ip, sizeof(d_ip));
                d_port = ntohs(sin6->sin6_port);
            }
            llog(LOG_DEBUG, "sip-tr",
                 "★UDP_TX dst_fam=%d dst_len=%u dst=%s:%u buf_len=%zu → fd=%d",
                 dst->ss.ss_family, (unsigned)dst->len, d_ip, d_port, len, udp);
        }
        net_tx_dgram_t dg = {buf, len, *dst};
        int n = net_tx_batch(udp, &dg, 1);
        llog(LOG_DEBUG, "sip-tr", "★UDP_TX_RC n=%d (expect 1=ok, 0=EAGAIN, -1=err)", n);
        return n == 1 ? NSBC_OK : NSBC_AGAIN;
    }
    /* ---- SIP over WebSocket (RFC 7118) ---- */
    if (proto == SIP_TR_WS || proto == SIP_TR_WSS) {
        void *conn = sig_ws_bridge_conn_from_sa(dst);
        llog(LOG_DEBUG, "sip-tr", "WS send proto=%d conn=%p dst_fam=%d",
             (int)proto, conn, dst ? dst->ss.ss_family : -1);
        if (!conn) {
            llog(LOG_WARN, "ws", "send: no ws_conn in dst sa");
            return NSBC_NOTSUP;
        }
        /* ★ 根因修复：pong miss 会 close fd 并置 c->closed=1，但
         * leg[].dst 里存的 ws_conn 指针不会主动清理 → 后续 BYE/
         * CANCEL 转发时拿 dead conn 调用 ws_conn_send → 返回 -1 →
         * BYE 发不到对端。这里提前检查 alive，报更清晰的 WARN 日志。 */
        if (!ws_conn_alive(conn)) {
            llog(LOG_WARN, "sip-tr",
                 "WS send: conn=%p DEAD (pong miss/closed=1) — 对端已掉线，丢弃",
                 conn);
            return NSBC_ERR;
        }
        int rc = ws_conn_send(conn, buf, len);
        llog(LOG_DEBUG, "sip-tr", "WS send rc=%d", rc);
        if (rc < 0) {
            llog(LOG_WARN, "sip-tr",
                 "WS send FAIL conn=%p rc=%d (conn may have closed between alive check and send)",
                 conn, rc);
            return NSBC_ERR;
        }
        return NSBC_OK;
    }
    /* TCP/TLS：仅复用入向连接（P0；主动外呼连接管理 P1）。
     * 实际发送方式由连接自身 c->is_tls 决定（sip_tcp_flush 据此走 tls_write 或 send），
     * proto 只决定优先查找的连接池：
     * - SIP_TR_TLS：仅匹配 TLS 连接（不会把要求 TLS 的流量发进裸 TCP）；
     * - SIP_TR_TCP：先匹配普通 TCP，未命中再按同一 peer 匹配 TLS 连接——事务层
     *   cfg.send 只传 reliable 布尔，tr_send_cb 对 TLS 入向事务也传 SIP_TR_TCP，
     *   此处按实际连接 is_tls 兜底匹配后由 sip_tcp_flush 走 TLS 加密发出。 */
    int want_tls_first = (proto == SIP_TR_TLS) ? 1 : 0;
    pthread_mutex_lock(&t->idx.lock);
    tr_conn_t *found = NULL;
    for (int pass = 0; pass < 2 && !found; ++pass) {
        int want_tls = (pass == 0) ? want_tls_first : 1;
        if (pass == 1 && want_tls_first == 1)
            break; /* SIP_TR_TLS 不降级到裸 TCP */
        uint64_t h = conn_key_hash(want_tls, dst);
        size_t bucket = h & (CONN_IDX_CAP - 1);
        for (tr_conn_t *c = t->idx.slots[bucket]; c; c = c->idx_next) {
            /* dead=1 的 conn 可能还没从 idx 表摘掉（conn_close 先 dead=1 再摘链），
             * 必须跳过；同时 sat_add 持引用，保护解锁后 conn 不会被 free */
            if (!c->dead && c->in_use &&
                (c->is_tls == want_tls) && nsbc_sa_eq(&c->peer, dst)) {
                found = c;
                sat_add(c->refcount, 1);  /* 持有跨 reactor 引用 */
                break;
            }
        }
    }
    pthread_mutex_unlock(&t->idx.lock);
    if (!found)
        return NSBC_NOTSUP;
    /* 入队发送 —— 解决 EAGAIN 部分写入时的字节流损坏炸弹。
     * sip_tcp_enqueue 返回 0 表示数据已安全落发送缓冲，
     * 稍后 reactor EPOLLOUT 会驱动 flush。
     * conn_release 释放上面的引用；enqueue 内部还会再查 dead 做最后防线。 */
    int rc = sip_tcp_enqueue(t, found, (const uint8_t *)buf, len);
    conn_release(found);
    if (rc < 0)
        return NSBC_ERR;
    return NSBC_OK;
}

int sip_tr_udp_fd(const sip_transport_t *t)
{
    /* 向后兼容：返回第一个 UDP fd；多端口场景用 sip_tr_udp_fd_at(i) */
    return (t && t->udp_fd_count > 0) ? t->udp_fds[0] : -1;
}

int sip_tr_udp_fd_count(const sip_transport_t *t)
{
    return t ? t->udp_fd_count : 0;
}

int sip_tr_udp_fd_at(const sip_transport_t *t, int idx)
{
    if (!t || idx < 0 || idx >= t->udp_fd_count) return -1;
    return t->udp_fds[idx];
}

/* kind: 0=udp, 1=tcp, 2=tls。调用方须持有 t->clock。 */
static int lfd_is_dup_locked(sip_transport_t *t, int kind, const char *ip, uint16_t port)
{
    int cnt = (kind == 0) ? t->udp_fd_count
                         : (kind == 1) ? t->tcp_count : t->tls_count;
    for (int i = 0; i < cnt; ++i) {
        int fd = (kind == 0) ? t->udp_fds[i]
                            : (kind == 1) ? t->tcp_lfds[i] : t->tls_lfds[i];
        if (fd < 0) continue;
        struct sockaddr_in sin; socklen_t sl = sizeof(sin);
        if (getsockname(fd, (struct sockaddr *)&sin, &sl) == 0 &&
            ntohs(sin.sin_port) == port) {
            uint32_t bound_ip = sin.sin_addr.s_addr;
            if (strcmp(ip, "0.0.0.0") == 0 ||
                ntohl(bound_ip) == INADDR_ANY ||
                inet_addr(ip) == bound_ip)
                return 1;
        }
    }
    return 0;
}

/* 挂入 pend_udp/pend_tcp（loop 启动前延迟注册；TCP/TLS 共用 pend_tcp + on_tcp_accept），
 * 防重并确认 fd 仍在对应监听数组中。返回当前对应 pending 数量。调用方须持有 t->clock。 */
static int lfd_add_pending_locked(sip_transport_t *t, int kind, int fd)
{
    int is_udp = (kind == 0);
    int *pend = is_udp ? t->pend_udp : t->pend_tcp;
    int *pn = is_udp ? &t->pend_udp_n : &t->pend_tcp_n;
    int cnt = (kind == 0) ? t->udp_fd_count
                         : (kind == 1) ? t->tcp_count : t->tls_count;
    const int *lfds = (kind == 0) ? t->udp_fds
                                 : (kind == 1) ? t->tcp_lfds : t->tls_lfds;

    int in_list = 0, in_pend = 0;
    for (int i = 0; i < cnt; ++i)
        if (lfds[i] == fd) { in_list = 1; break; }
    for (int i = 0; i < *pn; ++i)
        if (pend[i] == fd) { in_pend = 1; break; }
    if (in_list && !in_pend && *pn < SIP_TR_FD_MAX)
        pend[(*pn)++] = fd;
    return *pn;
}

/* 在监听数组中追加新 fd（二次去重防 OAM worker 池并发 reload 重复 bind/越界）。
 * 成功返回新 count；未插入返回 -1（fd 未关闭，由调用方 close）。
 * 调用方不持 t->clock；本函数内部短暂加锁。 */
static int lfd_insert_new(sip_transport_t *t, int kind, const char *ip,
                          uint16_t port, int fd)
{
    pthread_mutex_lock(&t->clock);
    int cnt = (kind == 0) ? t->udp_fd_count
                         : (kind == 1) ? t->tcp_count : t->tls_count;
    if (lfd_is_dup_locked(t, kind, ip, port) || cnt >= SIP_TR_FD_MAX) {
        pthread_mutex_unlock(&t->clock);
        return -1;
    }
    if (kind == 0) {
        t->udp_fds[cnt] = fd;
        t->udp_fd_re[cnt] = t->cfg.re;
        t->udp_fd_count = cnt + 1;
        __atomic_store_n(&t->udp_port_cache_valid, 0, __ATOMIC_RELEASE);
    } else if (kind == 1) {
        t->tcp_lfds[cnt] = fd;
        t->tcp_count = cnt + 1;
    } else {
        t->tls_lfds[cnt] = fd;
        t->tls_count = cnt + 1;
    }
    pthread_mutex_unlock(&t->clock);
    return cnt + 1;
}

/* 动态添加一组 UDP/TCP 监听（profile reload 后追加端口用）。
 * 内部按 (ip, port) 组合去重——同一 IP:port 已存在直接跳过。 */
int sip_tr_add_listeners(sip_transport_t *t, const char *listen_ip,
                         uint16_t udp_port, uint16_t tcp_port, uint16_t tls_port)
{
    if (!t || !listen_ip || !listen_ip[0])
        return NSBC_INVAL;

    net_udp_cfg_t uc = {t->cfg.reuseport, t->cfg.rcvbuf_kb * 1024,
                        t->cfg.sndbuf_kb * 1024, 1, 1};

    int added = 0;
    int cur_udp = 0, cur_tcp = 0, cur_tls = 0;
    pthread_mutex_lock(&t->clock);
    cur_udp = t->udp_fd_count; cur_tcp = t->tcp_count; cur_tls = t->tls_count;
    pthread_mutex_unlock(&t->clock);

    /* ---- UDP：按 (ip, port) 去重（getsockname 查 bind 结果） ---- */
    if (udp_port > 0) {
        int dup = 0, cnt = 0;
        pthread_mutex_lock(&t->clock);
        dup = lfd_is_dup_locked(t, 0, listen_ip, udp_port);
        cnt = t->udp_fd_count;
        pthread_mutex_unlock(&t->clock);
        if (!dup && cnt < SIP_TR_FD_MAX) {
            int fd = net_udp_open(listen_ip, udp_port, &uc);
            if (fd < 0) {
                llog(LOG_WARN, "sip", "add udp listen %s:%u failed",
                     listen_ip, udp_port);
                return NSBC_ERR;
            }
            int new_cnt = lfd_insert_new(t, 0, listen_ip, udp_port, fd);
            if (new_cnt < 0) {
                close(fd);
            } else {
                cur_udp = new_cnt;
                int arc = sip_tr_reactor_add(t->cfg.re, fd, EPOLLIN, on_udp_event, t);
                if (arc != NSBC_OK) {
                    /* loop 未启动（reactor_call → NSBC_AGAIN）：fd 已 bind 能发包，
                     * 但不能丢——挂起等 main 线程补注册，否则入站永远收不到。 */
                    pthread_mutex_lock(&t->clock);
                    int pn = lfd_add_pending_locked(t, 0, fd);
                    pthread_mutex_unlock(&t->clock);
                    llog(LOG_WARN, "sip",
                         "udp %s:%u bind ok but reactor add deferred rc=%d (pending=%d)",
                         listen_ip, udp_port, arc, pn);
                } else {
                    llog(LOG_NOTICE, "sip", "added udp listener %s:%u (total=%d)",
                         listen_ip, udp_port, new_cnt);
                }
                added++;
            }
        }
    }

    /* ---- TCP：按 (ip, port) 去重 ---- */
    if (tcp_port > 0) {
        int dup = 0, cnt = 0;
        pthread_mutex_lock(&t->clock);
        dup = lfd_is_dup_locked(t, 1, listen_ip, tcp_port);
        cnt = t->tcp_count;
        pthread_mutex_unlock(&t->clock);
        if (!dup && cnt < SIP_TR_FD_MAX) {
            int fd = net_tcp_listen(listen_ip, tcp_port, 4096, t->cfg.reuseport);
            if (fd < 0) {
                llog(LOG_WARN, "sip", "add tcp listen %s:%u failed",
                     listen_ip, tcp_port);
                return NSBC_ERR;
            }
            int new_cnt = lfd_insert_new(t, 1, listen_ip, tcp_port, fd);
            if (new_cnt < 0) {
                close(fd);
            } else {
                cur_tcp = new_cnt;
                int arc = sip_tr_reactor_add(t->cfg.re, fd, EPOLLIN, on_tcp_accept, t);
                if (arc != NSBC_OK) {
                    pthread_mutex_lock(&t->clock);
                    int pn = lfd_add_pending_locked(t, 1, fd);
                    pthread_mutex_unlock(&t->clock);
                    llog(LOG_WARN, "sip",
                         "tcp %s:%u bind ok but reactor add deferred rc=%d (pending=%d)",
                         listen_ip, tcp_port, arc, pn);
                } else {
                    llog(LOG_NOTICE, "sip", "added tcp listener %s:%u (total=%d)",
                         listen_ip, tcp_port, new_cnt);
                }
                added++;
            }
        }
    }

    /* ---- TLS：按 (ip, port) 去重（复用 on_tcp_accept handler，
     * handler 内部遍历 tls_lfds[] 判断 is_tls） ---- */
    if (tls_port > 0) {
        int dup = 0, cnt = 0;
        pthread_mutex_lock(&t->clock);
        dup = lfd_is_dup_locked(t, 2, listen_ip, tls_port);
        cnt = t->tls_count;
        pthread_mutex_unlock(&t->clock);
        if (!dup && cnt < SIP_TR_FD_MAX) {
            int fd = net_tcp_listen(listen_ip, tls_port, 4096, t->cfg.reuseport);
            if (fd < 0) {
                llog(LOG_WARN, "sip", "add tls listen %s:%u failed",
                     listen_ip, tls_port);
                return NSBC_ERR;
            }
            int new_cnt = lfd_insert_new(t, 2, listen_ip, tls_port, fd);
            if (new_cnt < 0) {
                close(fd);
            } else {
                cur_tls = new_cnt;
                int arc = sip_tr_reactor_add(t->cfg.re, fd, EPOLLIN, on_tcp_accept, t);
                if (arc != NSBC_OK) {
                    pthread_mutex_lock(&t->clock);
                    /* TLS 与 TCP 共用 pend_tcp 延迟补注册列表（flush_pending 用 on_tcp_accept） */
                    int pn = lfd_add_pending_locked(t, 2, fd);
                    pthread_mutex_unlock(&t->clock);
                    llog(LOG_WARN, "sip",
                         "tls %s:%u bind ok but reactor add deferred rc=%d (pending=%d)",
                         listen_ip, tls_port, arc, pn);
                } else {
                    llog(LOG_NOTICE, "sip", "added tls listener %s:%u (total=%d)",
                         listen_ip, tls_port, new_cnt);
                }
                added++;
            }
        }
    }

    /* 每次 sip_tr_sync_from_profiles 会对每个 combo 调用本函数一次，
     * 连续打印 LOG_INFO 是噪音。只在确实新增了 fd 时打 NOTICE，否则 DEBUG 级。 */
    if (added > 0)
        llog(LOG_NOTICE, "sip",
             "add_listeners done: added=%d udp=%d tcp=%d tls=%d",
             added, cur_udp, cur_tcp, cur_tls);
    else
        llog(LOG_DEBUG, "sip",
             "add_listeners done (dup): added=0 udp=%d tcp=%d tls=%d",
             cur_udp, cur_tcp, cur_tls);
    return NSBC_OK;
}

/* ★ 补注册启动期挂起的监听 fd。
 * 必须在 reactor loop 已启动、且在 **owner 线程（main）** 上调用：
 * 此时 reactor_call 走 pthread_equal(owner) 内联路径，直接 reactor_add 成功。
 * 幂等：已成功注册的从挂起数组移除；失败的下次再试。 */
int sip_tr_flush_pending(sip_transport_t *t)
{
    if (!t) return NSBC_INVAL;
    int ok = 0;
    /* 数组摘取/移除在 clock 内，reactor_add 投递放锁外，避免与 OAM 增删监听互斥死锁 */
    for (int kind = 0; kind < 2; ++kind) {
        int i = 0;
        for (;;) {
            int fd = -1;
            int pn = 0;
            pthread_mutex_lock(&t->clock);
            int *pend = kind == 0 ? t->pend_udp : t->pend_tcp;
            pn = kind == 0 ? t->pend_udp_n : t->pend_tcp_n;
            if (i < pn)
                fd = pend[i];
            pthread_mutex_unlock(&t->clock);
            if (fd < 0)
                break;
            reactor_cb_fn cb = kind == 0 ? on_udp_event : on_tcp_accept;
            if (sip_tr_reactor_add(t->cfg.re, fd, EPOLLIN, cb, t) == NSBC_OK) {
                pthread_mutex_lock(&t->clock);
                int *pw = kind == 0 ? t->pend_udp : t->pend_tcp;
                int *pw_n = kind == 0 ? &t->pend_udp_n : &t->pend_tcp_n;
                for (int j = 0; j < *pw_n; ++j) {
                    if (pw[j] == fd) {
                        pw[j] = pw[--(*pw_n)];
                        break;
                    }
                }
                pthread_mutex_unlock(&t->clock);
                ++ok;
            } else {
                ++i;
            }
        }
    }
    int rem_u = 0, rem_t = 0;
    pthread_mutex_lock(&t->clock);
    rem_u = t->pend_udp_n; rem_t = t->pend_tcp_n;
    pthread_mutex_unlock(&t->clock);
    if (ok > 0 || rem_u || rem_t)
        llog(LOG_NOTICE, "sip",
             "flush pending listeners: registered=%d remain(udp=%d tcp=%d)",
             ok, rem_u, rem_t);
    return NSBC_OK;
}

/* sync_from_profiles 删除过期监听的任务参数（经 reactor_call 在 fd 所属 reactor owner 线程执行） */
typedef struct {
    sip_transport_t *t;
    reactor_t *r;      /* 该 fd 所属 epoll 的 reactor（reactor_del 必须在其 owner 线程做） */
    int fd;
    int kind;          /* 0=udp, 1=tcp, 2=tls */
    int closed;        /* 任务内实际完成关闭才置 1 */
} sync_close_lfd_t;

/* 在目标 reactor owner 线程执行：先从数组摘除并清出 pend 列表，再 reactor_del + close。
 * reactor_del 会先清 slots[fd].cb/arg 再做 epoll_ctl(DEL)：即使 fd 尚在 pend 未入 epoll
 * 导致 epoll_ctl 返回 ENOENT，cb/arg 也已清空且 close 后内核摘除 epoll 关注，不会误分发。
 * reactor_call 未执行本函数（未启动/队列满/停机拒绝）时调用方保留 fd 不 close。 */
static int sync_close_lfd_fn(void *arg)
{
    sync_close_lfd_t *a = (sync_close_lfd_t *)arg;
    sip_transport_t *t = a->t;
    int found = 0;

    pthread_mutex_lock(&t->clock);
    if (a->kind == 0) {
        for (int i = 0; i < t->udp_fd_count; ++i) {
            if (t->udp_fds[i] == a->fd) {
                for (int j = i; j < t->udp_fd_count - 1; ++j) {
                    t->udp_fds[j] = t->udp_fds[j + 1];
                    t->udp_fd_re[j] = t->udp_fd_re[j + 1];
                }
                t->udp_fd_count--;
                t->udp_fds[t->udp_fd_count] = -1;
                t->udp_fd_re[t->udp_fd_count] = NULL;
                __atomic_store_n(&t->udp_port_cache_valid, 0, __ATOMIC_RELEASE);
                found = 1;
                break;
            }
        }
        for (int i = 0; i < t->pend_udp_n; ) {
            if (t->pend_udp[i] == a->fd)
                t->pend_udp[i] = t->pend_udp[--t->pend_udp_n];
            else
                ++i;
        }
    } else if (a->kind == 1) {
        for (int i = 0; i < t->tcp_count; ++i) {
            if (t->tcp_lfds[i] == a->fd) {
                for (int j = i; j < t->tcp_count - 1; ++j)
                    t->tcp_lfds[j] = t->tcp_lfds[j + 1];
                t->tcp_count--;
                t->tcp_lfds[t->tcp_count] = -1;
                found = 1;
                break;
            }
        }
        for (int i = 0; i < t->pend_tcp_n; ) {
            if (t->pend_tcp[i] == a->fd)
                t->pend_tcp[i] = t->pend_tcp[--t->pend_tcp_n];
            else
                ++i;
        }
    } else {
        for (int i = 0; i < t->tls_count; ++i) {
            if (t->tls_lfds[i] == a->fd) {
                for (int j = i; j < t->tls_count - 1; ++j)
                    t->tls_lfds[j] = t->tls_lfds[j + 1];
                t->tls_count--;
                t->tls_lfds[t->tls_count] = -1;
                found = 1;
                break;
            }
        }
        for (int i = 0; i < t->pend_tcp_n; ) {
            if (t->pend_tcp[i] == a->fd)
                t->pend_tcp[i] = t->pend_tcp[--t->pend_tcp_n];
            else
                ++i;
        }
    }
    pthread_mutex_unlock(&t->clock);

    if (!found)
        return NSBC_OK; /* 已被并发同步删除，禁止重复 close（fd 号可能已被复用） */

    (void)reactor_del(a->r, a->fd);
    close(a->fd);
    a->closed = 1;
    return NSBC_OK;
}

/* 从所有 enabled+OK profile 收集不同的 (sip_ip, UDP/TCP port) 组合，
 * 按需追加到 transport 监听 fd 列表（内部 (ip,port) 去重）。
 * profiles.reload 成功后调用。
 *
 * ⚠️ 关键：每个 profile 有独立的 sip_ip 字段（DB 里存的绑定 IP），
 * 必须用 profile->sip_ip 来开 socket，不能统一用 t->cfg.listen_ip——
 * 那样 external profile 绑到 "10.0.0.163:5080" 会被错误地绑到 "0.0.0.0:5080"。 */
int sip_tr_sync_from_profiles(sip_transport_t *t)
{
    if (!t) return NSBC_INVAL;

    unsigned np = sip_profile_count();
    if (np == 0) {
        llog(LOG_INFO, "sip", "sync_from_profiles: no profiles loaded");
        return NSBC_OK;
    }

    /* 收集所有不同的 (sip_ip, port) 组合 —— 三种协议分开 */
    struct { char ip[64]; uint16_t port; } udp_combo[SIP_TR_FD_MAX * 2];
    struct { char ip[64]; uint16_t port; } tcp_combo[SIP_TR_FD_MAX * 2];
    struct { char ip[64]; uint16_t port; } tls_combo[SIP_TR_FD_MAX * 2];
    int udp_n = 0, tcp_n = 0, tls_n = 0;

    for (unsigned i = 0; i < np; ++i) {
        sip_profile_t *p = sip_profile_at(i);
        if (!p || !p->enabled || p->state != SIP_PROFILE_OK)
            continue;

        const char *lip = (p->sip_ip[0] && p->sip_ip[0] != '\0')
                          ? p->sip_ip : "0.0.0.0";

        if (p->enable_udp && p->sip_udp_port > 0) {
            int dup = 0;
            for (int k = 0; k < udp_n; ++k)
                if (udp_combo[k].port == p->sip_udp_port &&
                    strcmp(udp_combo[k].ip, lip) == 0) { dup = 1; break; }
            if (!dup && udp_n < SIP_TR_FD_MAX * 2) {
                snprintf(udp_combo[udp_n].ip, sizeof(udp_combo[udp_n].ip),
                         "%s", lip);
                udp_combo[udp_n].port = p->sip_udp_port;
                udp_n++;
            }
        }
        if (p->enable_tcp && p->sip_tcp_port > 0) {
            int dup = 0;
            for (int k = 0; k < tcp_n; ++k)
                if (tcp_combo[k].port == p->sip_tcp_port &&
                    strcmp(tcp_combo[k].ip, lip) == 0) { dup = 1; break; }
            if (!dup && tcp_n < SIP_TR_FD_MAX * 2) {
                snprintf(tcp_combo[tcp_n].ip, sizeof(tcp_combo[tcp_n].ip),
                         "%s", lip);
                tcp_combo[tcp_n].port = p->sip_tcp_port;
                tcp_n++;
            }
        }
        if (p->enable_tls && p->sip_tls_port > 0) {
            int dup = 0;
            for (int k = 0; k < tls_n; ++k)
                if (tls_combo[k].port == p->sip_tls_port &&
                    strcmp(tls_combo[k].ip, lip) == 0) { dup = 1; break; }
            if (!dup && tls_n < SIP_TR_FD_MAX * 2) {
                snprintf(tls_combo[tls_n].ip, sizeof(tls_combo[tls_n].ip),
                         "%s", lip);
                tls_combo[tls_n].port = p->sip_tls_port;
                tls_n++;
            }
        }
    }

    llog(LOG_INFO, "sip", "sync_from_profiles: target %d udp %d tcp %d tls unique (ip,port) combos",
         udp_n, tcp_n, tls_n);

    /* ---- 差集：关闭不在目标集合里的旧 fd ----
     * 本函数在 OAM worker（非 reactor owner）线程执行：绝不能直接 reactor_del + close。
     * 初始 UDP fd 绑定在各自 reactor[i]，动态 UDP/TCP/TLS 绑定在 t->cfg.re（reactor[0]）。
     * 先持 clock 收集待删 (fd, 所属 reactor, kind)，再逐个 reactor_call 投递到各自 owner
     * 线程原子完成摘表 + reactor_del + close；reactor_call 失败则保留不 close。 */
    int closed = 0;
    struct { int fd; reactor_t *r; int kind; } stale[SIP_TR_FD_MAX * 3];
    int nstale = 0;

    pthread_mutex_lock(&t->clock);
    for (int kind = 0; kind < 3 && nstale < SIP_TR_FD_MAX * 3; ++kind) {
        int cnt = (kind == 0) ? t->udp_fd_count
                             : (kind == 1) ? t->tcp_count : t->tls_count;
        for (int i = 0; i < cnt && nstale < SIP_TR_FD_MAX * 3; ++i) {
            int fd = (kind == 0) ? t->udp_fds[i]
                                : (kind == 1) ? t->tcp_lfds[i] : t->tls_lfds[i];
            if (fd < 0) continue;
            struct sockaddr_in sin; socklen_t sl = sizeof(sin);
            if (getsockname(fd, (struct sockaddr *)&sin, &sl) != 0) continue;
            uint16_t cur_port = ntohs(sin.sin_port);
            int keep = 0;
            for (int k = 0; k < (kind == 0 ? udp_n : (kind == 1 ? tcp_n : tls_n)); ++k) {
                uint16_t kp = (kind == 0) ? udp_combo[k].port
                                          : (kind == 1) ? tcp_combo[k].port
                                                        : tls_combo[k].port;
                if (kp == cur_port) { keep = 1; break; }
            }
            if (!keep) {
                stale[nstale].fd = fd;
                stale[nstale].r = (kind == 0 && t->udp_fd_re[i])
                                  ? t->udp_fd_re[i] : t->cfg.re;
                stale[nstale].kind = kind;
                nstale++;
            }
        }
    }
    pthread_mutex_unlock(&t->clock);

    for (int i = 0; i < nstale; ++i) {
        if (!stale[i].r) continue;
        sync_close_lfd_t ca;
        ca.t = t;
        ca.r = stale[i].r;
        ca.fd = stale[i].fd;
        ca.kind = stale[i].kind;
        ca.closed = 0;
        int crc = reactor_call(stale[i].r, sync_close_lfd_fn, &ca);
        if (crc == NSBC_OK && ca.closed) {
            closed++;
            llog(LOG_NOTICE, "sip", "sync_from_profiles: close stale lfd=%d kind=%d",
                 ca.fd, ca.kind);
        } else if (crc != NSBC_OK) {
            llog(LOG_WARN, "sip",
                 "sync_from_profiles: skip close fd=%d, reactor_call failed rc=%d",
                 ca.fd, crc);
        }
    }

    if (closed)
        llog(LOG_INFO, "sip", "sync_from_profiles: closed %d stale listeners", closed);

    /* ---- 追加目标里新增的 fd ---- */
    int rc = NSBC_OK;
    for (int i = 0; i < udp_n; ++i) {
        int sub = sip_tr_add_listeners(t, udp_combo[i].ip, udp_combo[i].port, 0, 0);
        if (sub != NSBC_OK) rc = sub;
    }
    for (int i = 0; i < tcp_n; ++i) {
        int sub = sip_tr_add_listeners(t, tcp_combo[i].ip, 0, tcp_combo[i].port, 0);
        if (sub != NSBC_OK) rc = sub;
    }
    for (int i = 0; i < tls_n; ++i) {
        int sub = sip_tr_add_listeners(t, tls_combo[i].ip, 0, 0, tls_combo[i].port);
        if (sub != NSBC_OK) rc = sub;
    }
    return rc;
}

/* ================================================================== */
/* UAC 出站请求（P1）                                                  */
/* ================================================================== */

/* 生成本地 From tag："nsbc-<callid_[:8]>-<seq>" */
void gen_from_tag(const char *call_id, long cseq, char *out, size_t outsz)
{
    if (call_id == NULL || call_id[0] == '\0') {
        snprintf(out, outsz, "nsbc-%ld", cseq);
        return;
    }
    /* 找 call_id @ 前半段（SIP Call-ID 通常 "<uuid>@host"） */
    const char *at = strchr(call_id, '@');
    size_t prefix = at ? (size_t)(at - call_id) : strlen(call_id);
    if (prefix > 8) prefix = 8;
    snprintf(out, outsz, "nsbc-%.*s-%ld", (int)prefix, call_id, cseq);
}

/* 生成本地 Via branch："z9hG4bK<callid[:8]><seq>m<monotonic>" */
void gen_branch(const char *call_id, long cseq, char *out, size_t outsz)
{
    static uint32_t g_branch_counter = 0;
    uint32_t n = __atomic_add_fetch(&g_branch_counter, 1, __ATOMIC_RELAXED);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint32_t monotonic = (uint32_t)(ts.tv_sec ^ ts.tv_nsec);
    if (call_id && call_id[0]) {
        const char *at = strchr(call_id, '@');
        size_t prefix = at ? (size_t)(at - call_id) : strlen(call_id);
        if (prefix > 8) prefix = 8;
        snprintf(out, outsz, "z9hG4bK%.*s%ldm%ux%u",
                 (int)prefix, call_id, cseq, monotonic, n);
    } else {
        snprintf(out, outsz, "z9hG4bK%ldm%ux%u", cseq, monotonic, n);
    }
}

/* 构造 Via 头值（不含头名，sip_build_request 会自己加 Via:）。
 * 这里我们只传 via_host/via_port，branch 在上层 gen_branch 后填入 */
void build_from_line(const char *sip_uri, const char *tag,
                     char *out, size_t outsz)
{
    if (tag && tag[0])
        snprintf(out, outsz, "<%s>;tag=%s", sip_uri, tag);
    else
        snprintf(out, outsz, "<%s>", sip_uri);
}

int sip_transport_send_uac(sip_transport_t *t,
                           const char *method, const char *uri,
                           const char *from, const char *from_tag,
                           const char *to, const char *call_id, long cseq,
                           const char *contact, long expires,
                           const char *auth_hdr,
                           const char *via_host, int via_port,
                           const char *dst_host, uint16_t dst_port,
                           const char *extra,
                           const char *body, size_t bodylen,
                           const char *content_type)
{
    /* 参数校验 */
    if (t == NULL || method == NULL || method[0] == '\0' ||
        uri == NULL || uri[0] == '\0' ||
        from == NULL || from[0] == '\0' ||
        to == NULL || to[0] == '\0' ||
        call_id == NULL || call_id[0] == '\0' ||
        via_host == NULL || via_host[0] == '\0' ||
        dst_host == NULL || dst_host[0] == '\0')
      if (!t) return NSBC_INVAL;
    if (t->udp_fd_count <= 0) return NSBC_NOTSUP; /* TCP/TLS 主动连接 P1 */

    /* 本地缓冲（栈上 16KB — 绝大多数 SIP 请求够） */
    char *buf = (char *)alloca(SIP_UAC_BUF_CAP);
    if (buf == NULL) return NSBC_NOMEM;

    /* 1. 本地 From tag */
    char tag[64] = {0};
    if (from_tag && from_tag[0]) {
        snprintf(tag, sizeof(tag), "%s", from_tag);
    } else {
        gen_from_tag(call_id, cseq, tag, sizeof(tag));
    }

    /* 2. From 完整行 "<sip:user@host>;tag=..." 供 sip_req_spec.from 使用 */
    char from_line[256] = {0};
    build_from_line(from, tag, from_line, sizeof(from_line));

    /* 3. Via branch */
    char branch[64] = {0};
    gen_branch(call_id, cseq, branch, sizeof(branch));

    /* 4. Via 整行（sip_build_request 会生成 "Via: SIP/2.0/UDP host:port;branch=...;rport"）
     *    —— sip_req_spec_t 里只需要 via_host/via_port/transport/branch */

    /* 5. 拼接 extra / auth_hdr / expires（这些都是额外头块，带 CRLF） */
    /*    sip_req_spec.extra 的语义是"已格式化好的附加头块（每个头自带 CRLF）"
     *    我们把 auth_hdr + expires + 用户 extra 串起来 */
    char extra_block[4096] = {0};
    size_t eo = 0;
    if (auth_hdr && auth_hdr[0]) {
        int w = snprintf(extra_block + eo, sizeof(extra_block) - eo,
                         "Authorization: %s\r\n", auth_hdr);
        if (w > 0) eo += (size_t)w;
    }
    if (expires > 0) {
        int w = snprintf(extra_block + eo, sizeof(extra_block) - eo,
                         "Expires: %ld\r\n", expires);
        if (w > 0) eo += (size_t)w;
    }
    if (extra && extra[0]) {
        size_t el = strlen(extra);
        if (eo + el < sizeof(extra_block)) {
            memcpy(extra_block + eo, extra, el);
            eo += el;
            /* 确保 extra 末尾有 CRLF */
            if (eo >= 2 && !(extra_block[eo - 2] == '\r' && extra_block[eo - 1] == '\n')) {
                if (eo + 2 < sizeof(extra_block)) {
                    extra_block[eo++] = '\r';
                    extra_block[eo++] = '\n';
                }
            }
        }
    }

    /* 6. 构造 sip_req_spec */
    sip_req_spec_t spec;
    memset(&spec, 0, sizeof(spec));
    spec.method       = method;
    spec.ruri         = uri;
    spec.from         = from_line;           /* 已带 <sip:...>;tag=... 格式 */
    spec.to           = to;                  /* 直接 "sip:user@host" 或 "<sip:...>" */
    spec.contact      = contact;
    spec.callid       = call_id;
    spec.cseq         = cseq;
    spec.via_host     = via_host;
    spec.via_port     = via_port;
    spec.transport    = "UDP";
    spec.branch       = branch;
    spec.max_forwards = 70;
    spec.extra        = eo > 0 ? extra_block : NULL;
    spec.body         = body;
    spec.bodylen      = bodylen;
    spec.content_type = content_type;

    /* 7. 构建报文（sip_build_request 成功返回正=报文长度，失败返回负 NSBC_*） */
    int rc = sip_build_request(buf, SIP_UAC_BUF_CAP, &spec);
    if (rc < 0) {
        log_warn("tr", "send_uac build failed rc=%d method=%s uri=%s", rc, method, uri);
        return rc;
    }

    /* 8. 目标地址（host:port → nsbc_sa_t，UDP 走 IPv4 优先） */
    nsbc_sa_t dst;
    nsbc_sa_clear(&dst);
    rc = nsbc_sa_from(&dst, dst_host, dst_port, 0); /* family=0 自动选 */
    if (rc != NSBC_OK) {
        log_warn("tr", "send_uac dst resolve failed host=%s port=%u", dst_host, dst_port);
        return rc;
    }

    /* 9. 发！（UDP；TCP/TLS 为 P1 NOTSUP） */
    size_t built = strlen(buf); /* sip_build_request 构建的 C 字符串（含 \r\n 结尾） */
    rc = sip_tr_send(t, SIP_TR_UDP, buf, built, &dst);
    if (rc != NSBC_OK) {
        log_warn("tr", "send_uac failed rc=%d method=%s uri=%s", rc, method, uri);
    } else {
        log_info("tr", "send_uac OK %s %s → %s:%u len=%zu",
                 method, uri, dst_host, dst_port, built);
    }
    return rc;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
