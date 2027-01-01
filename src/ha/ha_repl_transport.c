/* HA 状态复制 TCP 传输层（P1，REQ-HA-002 / REQ-HA-004）
 *
 * 线程模型（稳定性 P0-1 硬约束：业务线程永不阻塞）：
 *   业务线程（registrar/b2bua）→ repl_publish() → ring_used++
 *       → ops.send = repl_ops_send() [本文件]
 *         → transport SPSC send_q 入队（memcpy 4KB + 2 次原子）
 *         → 立即返回（队列满 = NSBC_NOSPC → 业务转全量/告警）
 *   transport TCP 线程：独立 pthread，poll() 100ms 周期
 *     → drain send_q → HaReplV1 16B 头 + payload → TCP send
 *     → recv 对端帧 → decode → repl_ingest() → ops.apply
 *     → ACK 帧回推：payload_len 字段填 applied_seq
 *
 * socket 全部非阻塞，SO_RCVTIMEO/SO_SNDTIMEO 1s 兜底。
 * 连接建立：ACTIVE listen(port) + accept；STANDBY connect(peer) 指数退避。
 * 角色切换：ha.c 心跳线程 role 变更后调 ha_repl_trans_notify_role() 重连。
 */
#include "ha_repl_transport.h"
#include "cfg.h"
#include "ha.h"
#include "log.h"
#include "net_sock.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TRANS_POLL_MS          100
#define TRANS_CONNECT_RETRY_MAX_MS  5000

struct ha_repl_trans {
    int enabled;
    pthread_t thr;
    int stop;           /* __atomic_load/acquire, transport 线程检查 */

    int listen_fd;      /* ACTIVE: listen on port */
    int peer_fd;        /* connected peer fd (both roles, -1 表示未连) */

    ha_repl_t *repl;    /* transport owns */

    /* SPSC send queue: business thread push / transport thread pop */
    repl_rec_t send_q[REPL_RING_CAP];
    uint64_t send_head;
    uint64_t send_tail;

    uint64_t last_sent_seq;  /* 已 send 到 TCP 栈的最高 seq */
    uint64_t last_ack_seq;

    int connected;
    int is_active;
    nsbc_sa_t peer_addr;
    uint16_t port;
    int backoff_ms;      /* STANDBY connect 指数退避 */

    int have_peer;

    /* === TCP 流重组缓冲 ===
     * TCP 是字节流，一次 recv 可能是半帧或粘多帧；必须按帧头长度累积 */
    char   rxbuf[sizeof(ha_repl_frame_hdr_t) + REPL_PAYLOAD_MAX];
    size_t rxlen;

    /* === P1 FULL resync 兜底：gap 跟踪 ===
     * 同一个 [gap_start, gap_end) 对连续重复 GAP_MAX 次 → 发 FULL_REQ
     * 避免单次 UDP 抖动误触发全量快照 */
#define TRANS_GAP_MAX      3
#define TRANS_GAP_WINDOW_MS 1000
    uint64_t last_gap_start;
    uint64_t last_gap_end;
    int      same_gap_cnt;
    uint64_t last_gap_time_ms;
    int      full_resync_inflight;  /* 防 FULL_REQ 重复发 */

    /* === P1.5 NOSPC 主动 FULL ===
     * SPSC send_q 满（业务线程 repl_publish 返回 NOSPC）时累加计数器，
     * transport 线程 poll 时检测到 nospc_cnt≥TRANS_NOSPC_MAX → 自动 FULL push
     * （等价于业务侧 NOSPC 后"转全量快照"的温和降级，transport 线程内做不阻塞业务）
     * ★ 全部 __atomic：repl_ops_send 业务线程写 nospc_cnt/last_nospc_time_ms，
     *   ha_repl_trans_thread 读三者 + 写 nospc_cnt/full_on_nospc_pending ——
     *   跨线程共享必须原子，否则 32-bit 平台 uint64_t torn write、x86 store reorder
     *   都会导致漏/重触发。
     * ★ 和 gap 跟踪不同：same_gap_cnt/full_resync_inflight 只在 transport 线程内
     *   读写（repl_ops_on_gap 回调在同一线程），不需要 atomic。 */
#define TRANS_NOSPC_MAX       16    /* 连续 16 次 NOSPC 触发 FULL push */
#define TRANS_NOSPC_WINDOW_MS 5000  /* 5s 内的 NOSPC 才累计，超时清零 */
    int      nospc_cnt;                /* ★ atomic: 业务线程写 ++；transport 读写 */
    uint64_t last_nospc_time_ms;        /* ★ atomic: 业务线程写；transport 读 */
    int      full_on_nospc_pending;    /* ★ atomic: transport 线程内部读写，但 atomic 保证可见性 */

    /* === P1.6 周期性全量快照对齐 ===
     * ha.replica.full_resync_interval 秒一次 FULL push —— 防长期运行
     * NOSPC / gap 重传漏帧累积的缺口；0=关闭（默认） */
    uint32_t full_resync_interval_sec;
    uint64_t last_full_resync_ms;  /* 上次 FULL push 的 mono_ms（周期计算用） */

    /* Hitless force_full_push 异步请求标志：由 OAM/CLI 线程置 1，transport 线程取走后执行。
     * 保证 FULL push 也只在 transport 单写者线程里 send，绝不跨线程并发写 TCP 流 */
    int      force_full_pending;   /* __atomic 读写 */
};

/* === HaReplV1 帧编解码 === */

static int frame_encode(const repl_rec_t *r, char *out, uint32_t outsz)
{
    ha_repl_frame_hdr_t h;
    uint32_t hdr_sz = sizeof(h);
    uint32_t total = hdr_sz + r->len;
    if (total > outsz)
        return -1;
    memset(&h, 0, sizeof(h));
    h.magic       = htons(HA_REPL_FRAME_MAGIC);
    h.ver         = htons(HA_REPL_FRAME_VER);
    h.seq         = htobe64(r->seq);
    h.type        = (uint8_t)r->type;
    h.reserved    = 0;
    h.payload_ver = htons(r->ver);
    h.payload_len = htonl(r->len);
    memcpy(out, &h, hdr_sz);
    if (r->len > 0)
        memcpy(out + hdr_sz, r->payload, r->len);
    return (int)total;
}

static int frame_decode_hdr(const char *buf, ha_repl_frame_hdr_t *h)
{
    if (buf == NULL || h == NULL) return -1;
    memcpy(h, buf, sizeof(*h));
    h->magic       = ntohs(h->magic);
    h->ver         = ntohs(h->ver);
    h->seq         = be64toh(h->seq);
    h->payload_ver = ntohs(h->payload_ver);
    h->payload_len = ntohl(h->payload_len);
    if (h->magic != HA_REPL_FRAME_MAGIC) return -1;
    if (h->ver > HA_REPL_FRAME_VER) return -1; /* 版本不匹配 */
    if (h->payload_len > REPL_PAYLOAD_MAX) return -1;
    return 0;
}

/* 非阻塞 socket 全量发送：循环处理短写 + EAGAIN（poll 等待可写）。
 * 仅允许 transport IO 线程调用（单写者原则，保证帧字节不交错）；
 * 循环与等待处检查 t->stop，停机立即返回，防止 join 长时间卡住。 */
static int send_all(ha_repl_trans_t *t, const char *buf, size_t len)
{
    if (!t) return -1;
    int fd = t->peer_fd;
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) return -1;
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n > 0) { off += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd p = { fd, POLLOUT, 0 };
            int rc = poll(&p, 1, 500);
            if (rc < 0 && errno == EINTR) continue;
            if (rc <= 0) return -1;   /* 超时或错误：交给上层触发重连 */
            if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) return -1;
            continue;
        }
        return -1;
    }
    return 0;
}

/* === repl_ops 回调（ha_replica 调用） === */

static int repl_ops_send(void *ud, const repl_rec_t *r)
{
    ha_repl_trans_t *t = ud;
    if (t == NULL || r == NULL)
        return NSBC_INVAL;
    uint64_t head = __atomic_load_n(&t->send_head, __ATOMIC_ACQUIRE);
    uint64_t tail = __atomic_load_n(&t->send_tail, __ATOMIC_ACQUIRE);
    /* SPSC: 单生产者（business thread）+ 单消费者（transport thread），
     * 没有 ABA 问题 —— 槽位覆盖前消费者一定已经读完 */
    if (head - tail >= REPL_RING_CAP) {
        llog(LOG_WARN, "ha-repl",
             "transport SPSC ring FULL head=%llu tail=%llu seq=%llu → NOSPC",
             (unsigned long long)head, (unsigned long long)tail,
             (unsigned long long)r->seq);
        /* ★ P1.5 NOSPC 主动 FULL: 业务线程遇到 NOSPC 时累加计数器，
         * transport 线程 poll 时检测超限自动发 FULL push（不阻塞业务）
         * ★ R1 fix: __atomic 写 — 跨线程可见
         * ★ R3 fix: CLOCK_MONOTONIC — 避免系统时间跳变；和 gap 跟踪一致 */
        {
            struct timespec ts_ns;
            clock_gettime(CLOCK_MONOTONIC, &ts_ns);
            uint64_t now = (uint64_t)ts_ns.tv_sec * 1000 +
                           (uint64_t)ts_ns.tv_nsec / 1000000;
            uint64_t last = __atomic_load_n(&t->last_nospc_time_ms,
                                            __ATOMIC_ACQUIRE);
            int cnt = __atomic_load_n(&t->nospc_cnt, __ATOMIC_ACQUIRE);
            if (last == 0 || now - last > TRANS_NOSPC_WINDOW_MS) {
                cnt = 1;
            } else {
                cnt++;
            }
            __atomic_store_n(&t->nospc_cnt, cnt, __ATOMIC_RELEASE);
            __atomic_store_n(&t->last_nospc_time_ms, now, __ATOMIC_RELEASE);
        }
        return NSBC_NOSPC;
    }
    uint64_t slot = head % REPL_RING_CAP;
    memcpy(&t->send_q[slot], r, sizeof(*r));
    __atomic_store_n(&t->send_head, head + 1, __ATOMIC_RELEASE);
    return NSBC_OK;
}

/* 前向声明（repl_ops_on_gap 里先调用） */
static int transport_send_full_req(ha_repl_trans_t *t);

static int repl_ops_on_gap(void *ud, uint64_t expect, uint64_t got)
{
    /* P1: STANDBY 发现缺口 → 构造 GAP_REQ 帧 → 发回 ACTIVE 请求重发
     * expect = 期望 seq (applied_seq+1), got = 实际收到 seq (跳了)
     * ACTIVE 收到后重发 expect..got-1 (或 ring 里还有的部分) */
    ha_repl_trans_t *t = (ha_repl_trans_t *)ud;
    if (!t || t->peer_fd < 0) return NSBC_INVAL;

    /* === gap 重复计数 + FULL resync 兜底 === */
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
    if (expect == t->last_gap_start && got == t->last_gap_end &&
        (now - t->last_gap_time_ms) < TRANS_GAP_WINDOW_MS) {
        t->same_gap_cnt++;
    } else {
        t->same_gap_cnt = 1;
    }
    t->last_gap_start = expect;
    t->last_gap_end = got;
    t->last_gap_time_ms = now;

    /* FULL resync 兜底：同一个 gap 连续 GAP_MAX 次 → 直接发 FULL_REQ
     * 说明 ring 里 seq 已被 ack 淘汰 / 根本没 publish，重发 gap 没用了 */
    if (t->same_gap_cnt >= TRANS_GAP_MAX && !t->full_resync_inflight) {
        llog(LOG_WARN, "ha-repl",
             "gap [%llu..%llu) repeated %d× → send FULL_REQ resync",
             (unsigned long long)expect, (unsigned long long)got,
             t->same_gap_cnt);
        t->full_resync_inflight = 1;
        (void)transport_send_full_req(t);
        return NSBC_OK;
    }

    llog(LOG_WARN, "ha-repl", "gap detected expect=%llu got=%llu → send GAP_REQ (cnt=%d)",
         (unsigned long long)expect, (unsigned long long)got, t->same_gap_cnt);

    ha_repl_frame_hdr_t h; memset(&h, 0, sizeof(h));
    ha_repl_gap_req_t payload;
    payload.gap_start = expect;
    payload.gap_end   = got;
    /* HaReplV1 帧头 */
    h.magic       = htons(HA_REPL_FRAME_MAGIC);
    h.ver         = htons(HA_REPL_FRAME_VER);
    h.type        = HA_REPL_FRAME_GAP_REQ_TYPE;
    h.payload_len = htonl((uint32_t)sizeof(payload));

    char frame[sizeof(h) + sizeof(payload)];
    memcpy(frame, &h, sizeof(h));
    memcpy(frame + sizeof(h), &payload, sizeof(payload));
    (void)send_all(t, frame, sizeof(frame));
    return NSBC_OK;
}

/* === ACTIVE 重发缺口 ===
 * ring 里捞 gap_start..gap_end-1（闭开区间），逐条 frame_encode + send */
static void transport_resend_gap(ha_repl_trans_t *t,
                                 uint64_t gap_start, uint64_t gap_end)
{
    if (!t || !t->repl) return;
    if (gap_start == 0 || gap_end <= gap_start) return;
    /* 对端可伪造 gap_end：限制重发范围，避免 transport 线程近乎永久卡死 */
    {
        uint64_t pub = repl_published_seq(t->repl);
        if (gap_end > pub + 1) gap_end = pub + 1;
        if (gap_end <= gap_start) return;
        if (gap_end - gap_start > (uint64_t)REPL_RING_CAP)
            gap_start = gap_end - (uint64_t)REPL_RING_CAP;
    }

    llog(LOG_WARN, "ha-repl",
         "ACTIVE resend gap [%llu..%llu)",
         (unsigned long long)gap_start, (unsigned long long)gap_end);

    int sent = 0;
    for (uint64_t seq = gap_start; seq < gap_end; seq++) {
        if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) return;
        repl_rec_t rec;
        if (repl_copy_at(t->repl, seq, &rec) != NSBC_OK) {
            /* seq 不在 ring 范围（已被 ack 淘汰 / 没 publish）— 跳过 */
            continue;
        }
        char frame[sizeof(ha_repl_frame_hdr_t) + REPL_PAYLOAD_MAX];
        int n = frame_encode(&rec, frame, sizeof(frame));
        if (n < 0) continue;
        if (send_all(t, frame, (size_t)n) != 0) {
            llog(LOG_WARN, "ha-repl", "ACTIVE gap resend send failed errno=%d", errno);
            return;
        }
        sent++;
    }
    llog(LOG_NOTICE, "ha-repl",
         "ACTIVE gap resend done: sent=%d requested [%llu..%llu)",
         sent, (unsigned long long)gap_start, (unsigned long long)gap_end);
}

/* === STANDBY → ACTIVE FULL_REQ 帧（无 payload，头 type=FULL_REQ） === */
static int transport_send_full_req(ha_repl_trans_t *t)
{
    ha_repl_frame_hdr_t h; memset(&h, 0, sizeof(h));
    h.magic = htons(HA_REPL_FRAME_MAGIC);
    h.ver   = htons(HA_REPL_FRAME_VER);
    h.type  = HA_REPL_FRAME_FULL_REQ_TYPE;
    h.payload_len = 0;
    (void)send_all(t, (const char *)&h, sizeof(h));
    return NSBC_OK;
}

/* === ACTIVE FULL push：先发 REPL_FULL_CLEAR，再发 ring 全部条目 ===
 * CLEAR 帧 payload_len=0 表示全清命令；后续帧 type=原 type、seq 继续 */
static void transport_send_full_snapshot(ha_repl_trans_t *t)
{
    if (!t || !t->repl || t->peer_fd < 0) return;

    uint64_t snap_seq = repl_published_seq(t->repl);

    llog(LOG_WARN, "ha-repl",
         "ACTIVE FULL push start: snap_seq=%llu ring_used=%d",
         (unsigned long long)snap_seq, (int)(snap_seq - repl_applied_seq(t->repl)));

    /* 帧 1：REPL_FULL_CLEAR（type=REPL_FULL=3, payload_len=0, seq=pub_seq+1 或 pub_seq）
     * seq 用 pub_seq+1 给 CLEAR 一个唯一标记；备端 apply 不看 type 顺序
     * 只看 type=REPL_FULL 且 len==0 就清 — 幂等 */
    {
        ha_repl_frame_hdr_t h; memset(&h, 0, sizeof(h));
        h.magic       = htons(HA_REPL_FRAME_MAGIC);
        h.ver         = htons(HA_REPL_FRAME_VER);
        h.seq         = htobe64(snap_seq + 1);  /* CLEAR 给一个独占 seq */
        h.type        = REPL_FULL;
        h.payload_len = 0;
        if (send_all(t, (const char *)&h, sizeof(h)) != 0) {
            llog(LOG_WARN, "ha-repl", "FULL push CLEAR send failed errno=%d", errno);
            return;
        }
    }

    /* 帧 2..N：ring 所有条目从 ack_seq 之后逐条重发 */
    int sent = 0;
    uint64_t ring_min = repl_ack_seq(t->repl);
    if (ring_min == 0 && repl_published_seq(t->repl) > 0) {
        uint64_t from = snap_seq > REPL_RING_CAP
                        ? snap_seq - REPL_RING_CAP + 1
                        : 1;
        if (from <= ring_min) from = ring_min + 1;
        for (uint64_t seq = from; seq <= snap_seq; seq++) {
            if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) return;
            repl_rec_t rec;
            if (repl_copy_at(t->repl, seq, &rec) != NSBC_OK) continue;
            char frame[sizeof(ha_repl_frame_hdr_t) + REPL_PAYLOAD_MAX];
            int n = frame_encode(&rec, frame, sizeof(frame));
            if (n < 0) continue;
            if (send_all(t, frame, (size_t)n) != 0) {
                llog(LOG_WARN, "ha-repl", "FULL push send failed errno=%d", errno);
                return;
            }
            sent++;
        }
    } else {
        for (uint64_t seq = ring_min + 1; seq <= snap_seq; seq++) {
            if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) return;
            repl_rec_t rec;
            if (repl_copy_at(t->repl, seq, &rec) != NSBC_OK) continue;
            char frame[sizeof(ha_repl_frame_hdr_t) + REPL_PAYLOAD_MAX];
            int n = frame_encode(&rec, frame, sizeof(frame));
            if (n < 0) continue;
            if (send_all(t, frame, (size_t)n) != 0) {
                llog(LOG_WARN, "ha-repl", "FULL push send failed errno=%d", errno);
                return;
            }
            sent++;
        }
    }

    /* 最后一发 ACK 帧（seq=snap_seq，payload_len 恒为 0）告诉备端可以对齐 applied_seq */
    {
        ha_repl_frame_hdr_t ah; memset(&ah, 0, sizeof(ah));
        ah.magic = htons(HA_REPL_FRAME_MAGIC);
        ah.ver   = htons(HA_REPL_FRAME_VER);
        ah.seq   = htobe64(snap_seq);
        ah.type  = HA_REPL_FRAME_ACK_TYPE;
        ah.payload_len = htonl(0);
        (void)send_all(t, (const char *)&ah, sizeof(ah));
    }

    llog(LOG_NOTICE, "ha-repl",
         "ACTIVE FULL push done: sent=%d snap_seq=%llu",
         sent, (unsigned long long)snap_seq);
}

/* === TCP 辅助 === */

static int tcp_set_nonblock_cloexec(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return -1;
    flags = fcntl(fd, F_GETFD, 0);
    if (flags < 0) return -1;
    (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
    return 0;
}

static int tcp_connect_blocking(ha_repl_trans_t *t, const nsbc_sa_t *peer, int timeout_ms)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    tcp_set_nonblock_cloexec(fd);

    struct timeval tv;
    tv.tv_sec  = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    if (tv.tv_sec == 0 && tv.tv_usec == 0) { tv.tv_sec = 1; tv.tv_usec = 0; }
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    int rc = connect(fd, (const struct sockaddr *)&peer->ss, peer->len);
    if (rc < 0 && errno == EINPROGRESS) {
        int waited = 0, ok = 0;
        while (waited < timeout_ms) {
            if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) break;
            struct pollfd pfd = { fd, POLLOUT, 0 };
            int pr = poll(&pfd, 1, 100);
            if (pr > 0) { ok = 1; break; }
            if (pr < 0 && errno != EINTR) break;
            waited += 100;
        }
        if (!ok) { close(fd); return -1; }
        int sockerr = 0; socklen_t sl = sizeof(sockerr);
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &sockerr, &sl);
        if (sockerr != 0) { errno = sockerr; close(fd); return -1; }
    } else if (rc < 0) {
        close(fd); return -1;
    }
    /* 禁用 Nagle：复制帧要低延迟 */
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    return fd;
}

/* 处理一个完整帧（调用方已保证 frame 含完整 hdr + payload_len 字节） */
static void transport_handle_frame(ha_repl_trans_t *t, const char *frame)
{
    ha_repl_frame_hdr_t hdr;
    if (t == NULL || t->repl == NULL) return;
    if (frame_decode_hdr(frame, &hdr) != 0) return;
    int active = __atomic_load_n(&t->is_active, __ATOMIC_ACQUIRE);

    if (hdr.type == HA_REPL_FRAME_ACK_TYPE) {
        /* ACK 帧将 64 位 applied_seq 放在 hdr.seq，payload_len 恒为 0（避免重组帧长错位与 4096 断连） */
        uint64_t ack = hdr.seq;
        repl_ack(t->repl, ack);
        __atomic_store_n(&t->last_ack_seq, ack, __ATOMIC_RELEASE);
        /* FULL resync 收尾：主端快照发完后最后一个 ACK 携带 snap_seq */
        if (t->full_resync_inflight) {
            repl_set_accept_any_seq(t->repl, 0);
            repl_resync_done(t->repl, ack);
            t->full_resync_inflight = 0;
            t->same_gap_cnt = 0;
            t->last_gap_start = 0;
            t->last_gap_end = 0;
            llog(LOG_NOTICE, "ha-repl", "FULL resync done: snap_seq=%llu",
                 (unsigned long long)ack);
        }
        return;
    }

    if (hdr.type == HA_REPL_FRAME_GAP_REQ_TYPE) {
        /* GAP_REQ：备端请求主端重发 gap_start..gap_end-1 */
        if (hdr.payload_len >= sizeof(ha_repl_gap_req_t)) {
            ha_repl_gap_req_t gap;
            memcpy(&gap, frame + sizeof(hdr), sizeof(gap));
            if (active) {
                transport_resend_gap(t, gap.gap_start, gap.gap_end);
            } else {
                llog(LOG_DEBUG, "ha-repl", "STANDBY got GAP_REQ — ignore (not active)");
            }
        }
        return;
    }

    if (hdr.type == HA_REPL_FRAME_FULL_REQ_TYPE) {
        /* FULL_REQ：备端请求主端推全量快照（gap 连续超限兜底） */
        if (active) {
            transport_send_full_snapshot(t);
        } else {
            llog(LOG_DEBUG, "ha-repl", "STANDBY got FULL_REQ — ignore (not active)");
        }
        return;
    }

    /* REPL_FULL + len==0 = CLEAR 控制帧：必须清库，但绝不推进 applied_seq，
     * 否则随后 seq <= snap_seq 的快照帧会被幂等分支全部吞掉 */
    if (hdr.type == REPL_FULL && hdr.payload_len == 0) {
        if (!active) {
            repl_rec_t rec;
            memset(&rec, 0, sizeof(rec));
            rec.seq = hdr.seq;
            rec.type = REPL_FULL;
            rec.ver = hdr.payload_ver;
            rec.len = 0;
            repl_set_accept_any_seq(t->repl, 1);
            t->full_resync_inflight = 1;
            (void)repl_apply_control(t->repl, &rec);
            llog(LOG_NOTICE, "ha-repl",
                 "STANDBY REPL_FULL_CLEAR: cleared + accept_any_seq=1");
        }
        return;
    }

    /* 防双 ACTIVE 写冲突：本端处于 ACTIVE 角色时拒绝 ingest 对端推来的复制数据帧 */
    if (active) {
        static unsigned s_drop_active_ingest = 0;
        if (s_drop_active_ingest++ % 100 == 0)
            llog(LOG_WARN, "ha-repl",
                 "ACTIVE node dropping inbound repl data frame type=%u seq=%llu (refuse cross-active ingest)",
                 (unsigned)hdr.type, (unsigned long long)hdr.seq);
        return;
    }

    {
        repl_rec_t rec;
        memset(&rec, 0, sizeof(rec));
        rec.seq = hdr.seq;
        rec.type = (repl_type_t)hdr.type;
        rec.ver = hdr.payload_ver;
        rec.len = (uint16_t)hdr.payload_len;
        if (rec.len > 0)
            memcpy(rec.payload, frame + sizeof(hdr), rec.len);
        (void)repl_ingest(t->repl, &rec);
    }

    /* 每收一帧回推 ACK（seq = applied_seq，payload_len 恒为 0） */
    {
        ha_repl_frame_hdr_t ah;
        memset(&ah, 0, sizeof(ah));
        ah.magic = htons(HA_REPL_FRAME_MAGIC);
        ah.ver   = htons(HA_REPL_FRAME_VER);
        ah.seq   = htobe64(repl_applied_seq(t->repl));
        ah.type  = HA_REPL_FRAME_ACK_TYPE;
        ah.payload_len = htonl(0);
        (void)send_all(t, (const char *)&ah, sizeof(ah));
    }
}

/* === transport TCP 线程主循环 === */

static void *ha_repl_trans_thread(void *arg)
{
    ha_repl_trans_t *t = arg;
    int prev_active = -1;
    uint64_t next_listen_err_log_ms = 0;

    /* 唯一 socket 所有者线程：listen/accept/connect/send/close 全部只在本线程执行 */
    while (!__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) {
        int cur_active = __atomic_load_n(&t->is_active, __ATOMIC_ACQUIRE);

        /* 角色切换（含首轮同步 prev_active）：关闭旧方向连接与旧 listen，切到新角色数据通路 */
        if (cur_active != prev_active) {
            if (t->peer_fd >= 0) { close(t->peer_fd); t->peer_fd = -1; }
            if (t->listen_fd >= 0) { close(t->listen_fd); t->listen_fd = -1; }
            t->rxlen = 0;
            __atomic_store_n(&t->connected, 0, __ATOMIC_RELEASE);
            t->backoff_ms = 100;
            /* 旧角色遗留未发增量帧丢弃（FULL 快照已覆盖） */
            uint64_t h0 = __atomic_load_n(&t->send_head, __ATOMIC_ACQUIRE);
            __atomic_store_n(&t->send_tail, h0, __ATOMIC_RELEASE);
            prev_active = cur_active;
            llog(LOG_NOTICE, "ha-repl", "transport role switch → %s port=%u",
                 cur_active ? "ACTIVE(listen)" : "STANDBY(connect)", t->port);
        }

        /* ACTIVE 未连接且未监听 → 打开 listen_fd（仅 transport 线程操作） */
        if (cur_active && t->peer_fd < 0 && t->listen_fd < 0) {
            int lfd = net_tcp_listen(NULL, t->port, 16, 0);
            if (lfd >= 0) {
                tcp_set_nonblock_cloexec(lfd);
                t->listen_fd = lfd;
            } else {
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                uint64_t now_ms = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
                if (now_ms >= next_listen_err_log_ms) {
                    next_listen_err_log_ms = now_ms + 5000;
                    llog(LOG_WARN, "ha-repl",
                         "ACTIVE listen tcp/%u errno=%d failed, retry in %dms",
                         t->port, errno, TRANS_POLL_MS);
                }
                struct pollfd zfd = { -1, 0, 0 };
                (void)poll(&zfd, 1, TRANS_POLL_MS);   /* 防 bind 持续失败空转 */
                continue;
            }
        }

        if (cur_active && t->listen_fd >= 0 && t->peer_fd < 0) {
            /* ACTIVE: 等备端 connect（保持 listen_fd 常开，断链后无需重 bind 立即恢复 accept） */
            struct pollfd pfd = { t->listen_fd, POLLIN, 0 };
            int rc = poll(&pfd, 1, TRANS_POLL_MS);
            if (rc > 0 && (pfd.revents & POLLIN)) {
                nsbc_sa_t peer; memset(&peer, 0, sizeof(peer));
                int afd = net_tcp_accept(t->listen_fd, &peer);
                if (afd >= 0) {
                    /* 安全修复：若已配置对端地址，强制校验源 IP，拒绝非对端主机清库/窃听/抢占连接 */
                    if (t->have_peer && !nsbc_sa_eq_addr(&peer, &t->peer_addr)) {
                        llog(LOG_WARN, "ha-repl",
                             "ACTIVE rejected unauthorized repl tcp connection on port=%u",
                             t->port);
                        close(afd);
                        continue;
                    }
                    tcp_set_nonblock_cloexec(afd);
                    t->peer_fd = afd;
                    t->rxlen = 0;   /* 新连接：重组缓冲从空开始 */
                    __atomic_store_n(&t->connected, 1, __ATOMIC_RELEASE);
                    t->backoff_ms = 100;
                    llog(LOG_NOTICE, "ha-repl",
                         "ACTIVE accepted peer repl tcp port=%u", t->port);
                }
            }
        } else if (!cur_active && t->have_peer && t->peer_fd < 0) {
            /* STANDBY: 指数退避 connect 主端 */
            if (t->backoff_ms < TRANS_CONNECT_RETRY_MAX_MS) {
                t->backoff_ms = t->backoff_ms * 2;
                if (t->backoff_ms > TRANS_CONNECT_RETRY_MAX_MS)
                    t->backoff_ms = TRANS_CONNECT_RETRY_MAX_MS;
            }
            uint64_t wait = (uint64_t)t->backoff_ms;
            /* 用 poll 做 sleep，响应 stop */
            int waited = 0;
            while (waited < (int)wait &&
                   !__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) {
                struct pollfd pfd = { 0, 0, 0 };
                int rc = poll(&pfd, 1, 50);
                (void)rc; waited += 50;
            }
            if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE)) break;
            int fd = tcp_connect_blocking(t, &t->peer_addr, 1000);
            if (fd >= 0) {
                t->peer_fd = fd;
                t->rxlen = 0;   /* 新连接：重组缓冲从空开始 */
                __atomic_store_n(&t->connected, 1, __ATOMIC_RELEASE);
                t->backoff_ms = 100;
                llog(LOG_NOTICE, "ha-repl", "STANDBY repl tcp connected port=%u",
                     t->port);
            } else {
                llog(LOG_DEBUG, "ha-repl",
                     "STANDBY repl connect failed errno=%d → retry %dms",
                     errno, t->backoff_ms);
            }
        }

        /* 收发：peer_fd >= 0 时才有数据通路 */
        if (t->peer_fd >= 0) {
            /* ★ P1.5 NOSPC 主动 FULL */
            {
                int cnt = __atomic_load_n(&t->nospc_cnt, __ATOMIC_ACQUIRE);
                if (cnt > 0) {
                    struct timespec ts_th;
                    clock_gettime(CLOCK_MONOTONIC, &ts_th);
                    uint64_t now_t = (uint64_t)ts_th.tv_sec * 1000 +
                                     (uint64_t)ts_th.tv_nsec / 1000000;
                    uint64_t last_t = __atomic_load_n(&t->last_nospc_time_ms,
                                                      __ATOMIC_ACQUIRE);
                    if (last_t && now_t - last_t > TRANS_NOSPC_WINDOW_MS) {
                        __atomic_store_n(&t->nospc_cnt, 0, __ATOMIC_RELEASE);
                        cnt = 0;
                    }
                }
                if (cur_active &&
                    !__atomic_load_n(&t->full_on_nospc_pending, __ATOMIC_ACQUIRE) &&
                    cnt >= TRANS_NOSPC_MAX) {
                    llog(LOG_WARN, "ha-repl",
                         "NOSPC FULL: %d NOSPC in window → ACTIVE auto FULL push",
                         cnt);
                    __atomic_store_n(&t->full_on_nospc_pending, 1, __ATOMIC_RELEASE);
                    __atomic_store_n(&t->nospc_cnt, 0, __ATOMIC_RELEASE);
                    transport_send_full_snapshot(t);
                    __atomic_store_n(&t->full_on_nospc_pending, 0, __ATOMIC_RELEASE);
                }
            }

            /* === Hitless 手动异步 FULL push（在 transport 线程内执行，单写者不交错） === */
            if (__atomic_exchange_n(&t->force_full_pending, 0, __ATOMIC_ACQ_REL) != 0 &&
                cur_active) {
                llog(LOG_WARN, "ha-repl", "ACTIVE executing requested FULL push");
                transport_send_full_snapshot(t);
            }

            /* === P1.6 周期性全量快照对齐 === */
            if (cur_active && t->full_resync_interval_sec > 0 &&
                !__atomic_load_n(&t->full_on_nospc_pending, __ATOMIC_ACQUIRE)) {
                struct timespec ts_c;
                clock_gettime(CLOCK_MONOTONIC, &ts_c);
                uint64_t now_ms = (uint64_t)ts_c.tv_sec * 1000 +
                                  (uint64_t)ts_c.tv_nsec / 1000000;
                if (t->last_full_resync_ms == 0 ||
                    now_ms - t->last_full_resync_ms >=
                        (uint64_t)t->full_resync_interval_sec * 1000) {
                    llog(LOG_NOTICE, "ha-repl",
                         "periodic FULL resync (interval=%us)",
                         t->full_resync_interval_sec);
                    transport_send_full_snapshot(t);
                    t->last_full_resync_ms = now_ms;
                }
            }

            {
                struct pollfd pfd;
                pfd.fd = t->peer_fd;
                pfd.revents = 0;
                /* 仅当确有未发队列数据时才关注 POLLOUT，纯空闲只等 POLLIN，消除 100% CPU 忙转 */
                uint64_t head = __atomic_load_n(&t->send_head, __ATOMIC_ACQUIRE);
                uint64_t tail = __atomic_load_n(&t->send_tail, __ATOMIC_ACQUIRE);
                pfd.events = (short)(POLLIN | ((head != tail) ? POLLOUT : 0));
                int rc = poll(&pfd, 1, TRANS_POLL_MS);
                if (rc < 0) {
                    if (errno == EINTR) continue;
                    llog(LOG_WARN, "ha-repl", "poll errno=%d → reconnect", errno);
                    goto reconnect;
                }
                /* === 发 === */
                if (rc > 0 && (pfd.revents & POLLOUT)) {
                    uint64_t h2 = __atomic_load_n(&t->send_head, __ATOMIC_ACQUIRE);
                    uint64_t tl2 = __atomic_load_n(&t->send_tail, __ATOMIC_ACQUIRE);
                    while (tl2 < h2) {
                        uint64_t slot = tl2 % REPL_RING_CAP;
                        char frame[REPL_PAYLOAD_MAX + 128];
                        int flen = frame_encode(&t->send_q[slot], frame, sizeof(frame));
                        if (flen <= 0) break;
                        /* 非阻塞 socket 可能短写：必须发完整个帧再推进 tail */
                        if (send_all(t, frame, (size_t)flen) != 0) {
                            if (__atomic_load_n(&t->stop, __ATOMIC_ACQUIRE))
                                goto out_stop;
                            llog(LOG_WARN, "ha-repl", "repl send errno=%d → reconnect",
                                 errno);
                            goto reconnect;
                        }
                        tl2++;
                        __atomic_store_n(&t->send_tail, tl2, __ATOMIC_RELEASE);
                    }
                }
                /* === 收（TCP 字节流重组）=== */
                if (rc > 0 && (pfd.revents & POLLIN)) {
                    size_t space;
                    if (t->rxlen >= sizeof(t->rxbuf)) {
                        llog(LOG_WARN, "ha-repl", "repl rxbuf overflow → reconnect");
                        goto reconnect;
                    }
                    space = sizeof(t->rxbuf) - t->rxlen;
                    ssize_t r = recv(t->peer_fd, t->rxbuf + t->rxlen, space, 0);
                    if (r == 0) {
                        llog(LOG_WARN, "ha-repl", "peer closed repl tcp → reconnect");
                        goto reconnect;
                    }
                    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                        /* 继续检查 ERR/HUP */
                    } else if (r < 0 && errno == EINTR) {
                        /* EINTR 忽略本次读 */
                    } else if (r < 0) {
                        llog(LOG_WARN, "ha-repl", "repl recv errno=%d → reconnect", errno);
                        goto reconnect;
                    } else {
                        t->rxlen += (size_t)r;
                        while (t->rxlen >= sizeof(ha_repl_frame_hdr_t)) {
                            ha_repl_frame_hdr_t hdr;
                            size_t total;
                            if (frame_decode_hdr(t->rxbuf, &hdr) != 0) {
                                llog(LOG_WARN, "ha-repl",
                                     "bad repl frame hdr (magic/ver/len) → reconnect");
                                goto reconnect;
                            }
                            total = sizeof(ha_repl_frame_hdr_t) + hdr.payload_len;
                            if (t->rxlen < total) break;
                            transport_handle_frame(t, t->rxbuf);
                            if (t->rxlen > total)
                                memmove(t->rxbuf, t->rxbuf + total, t->rxlen - total);
                            t->rxlen -= total;
                        }
                    }
                }
                if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP))) {
                    llog(LOG_WARN, "ha-repl", "peer POLLERR/HUP → reconnect");
                    goto reconnect;
                }
            }
        }
        continue;

reconnect:
        /* 仅关闭本线程持有的 peer_fd；listen_fd 保持常开（角色切换时统一处理） */
        if (t->peer_fd >= 0) { close(t->peer_fd); t->peer_fd = -1; }
        t->rxlen = 0;
        __atomic_store_n(&t->connected, 0, __ATOMIC_RELEASE);
    }

out_stop:
    /* transport 线程退出前在本线程内 close socket（绝不跨线程 close 导致 fd 复用误关） */
    if (t->peer_fd >= 0) { close(t->peer_fd); t->peer_fd = -1; }
    if (t->listen_fd >= 0) { close(t->listen_fd); t->listen_fd = -1; }
    __atomic_store_n(&t->connected, 0, __ATOMIC_RELEASE);
    return NULL;
}

/* === 公共 API === */

int ha_repl_trans_create(const ha_repl_trans_cfg_t *cfg, ha_repl_trans_t **out)
{
    if (cfg == NULL || out == NULL)
        return NSBC_INVAL;
    if (!cfg->enabled || !cfg->have_peer) {
        /* 关闭或单机 —— transport 创建但 transport 线程不会连对端，
         * repl_publish 永远不被调（因为 ACTIVE 检查），开销只一个 pthread_create。
         * 更激进的降级：直接返回 NSBC_NOENT 让 ha.c 跳过集成。 */
        *out = NULL;
        return NSBC_NOENT;
    }
    ha_repl_trans_t *t = calloc(1, sizeof(*t));
    if (t == NULL)
        return NSBC_NOMEM;
    t->enabled = cfg->enabled;
    t->is_active = cfg->is_active;
    t->port = cfg->port;
    t->have_peer = cfg->have_peer;
    t->peer_addr = cfg->peer_addr;
    t->peer_fd = -1;
    t->listen_fd = -1;
    t->backoff_ms = 100;
    t->last_sent_seq = 0;
    t->last_ack_seq = 0;
    t->full_resync_interval_sec = cfg->full_resync_interval;
    t->last_full_resync_ms = 0;
    __atomic_store_n(&t->send_head, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&t->send_tail, 0, __ATOMIC_RELEASE);

    /* ha_replica ops 装配 —— send 入队 transport SPSC;
     * apply 走 ha_repl_apply_proxy 多路分发（registrar/b2bua 各自 subscribe_apply） */
    repl_ops_t ops = {
        .send   = repl_ops_send,
        .apply  = ha_repl_apply_proxy,   /* ha.h 内声明 — proxy 遍历订阅链 */
        .on_gap = repl_ops_on_gap,
        .ud     = t,
    };
    if (repl_create(&ops, cfg->is_active, &t->repl) != NSBC_OK) {
        free(t);
        return NSBC_NOMEM;
    }

    /* listen_fd 与 peer_fd 统一交由 transport 线程创建/关闭（单 fd 所有者原则） */
    __atomic_store_n(&t->force_full_pending, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&t->stop, 0, __ATOMIC_RELEASE);
    if (pthread_create(&t->thr, NULL, ha_repl_trans_thread, t) != 0) {
        llog(LOG_WARN, "ha-repl",
             "transport thread create errno=%d; degrade", errno);
        repl_destroy(t->repl);
        free(t);
        *out = NULL;
        return NSBC_OK;
    }
    llog(LOG_NOTICE, "ha-repl",
         "transport enabled role=%s port=%u",
         t->is_active ? "ACTIVE" : "STANDBY", t->port);
    *out = t;
    return NSBC_OK;
}

void ha_repl_trans_destroy(ha_repl_trans_t *t)
{
    if (t == NULL) return;
    __atomic_store_n(&t->stop, 1, __ATOMIC_RELEASE);
    pthread_join(t->thr, NULL);
    if (t->repl) repl_destroy(t->repl);
    free(t);
}

ha_repl_t *ha_repl_trans_repl(ha_repl_trans_t *t)
{
    return t ? t->repl : NULL;
}

void ha_repl_trans_set_apply_ops(ha_repl_trans_t *t,
                                 int (*apply)(void *ud, const repl_rec_t *r),
                                 int (*on_gap)(void *ud, uint64_t expect, uint64_t got),
                                 void *ud)
{
    if (t == NULL || t->repl == NULL) return;
    /* 通过 repl_set_ops 覆盖 ha_repl 内部 ops.apply/on_gap。
     * 不 race：apply/on_gap 只在 transport recv 线程调，本函数在业务模块 init 调
     * （此时 transport 线程尚未启动或尚未开始 recv）。 */
    repl_set_ops(t->repl, apply, on_gap, ud);
    llog(LOG_NOTICE, "ha-repl", "set apply ops apply=%p on_gap=%p",
         (void *)apply, (void *)on_gap);
}

int ha_repl_trans_connected(ha_repl_trans_t *t)
{
    return t ? __atomic_load_n(&t->connected, __ATOMIC_ACQUIRE) : 0;
}

uint64_t ha_repl_trans_last_ack(ha_repl_trans_t *t)
{
    return t ? __atomic_load_n(&t->last_ack_seq, __ATOMIC_ACQUIRE) : 0;
}

int ha_repl_trans_force_full_push(ha_repl_trans_t *t)
{
    if (!t || !t->repl || !__atomic_load_n(&t->is_active, __ATOMIC_ACQUIRE))
        return NSBC_NOENT;
    if (__atomic_load_n(&t->peer_fd, __ATOMIC_ACQUIRE) < 0)
        return NSBC_NOENT;  /* 未连上 STANDBY — FULL push 没用 */
    llog(LOG_WARN, "ha-repl", "Hitless Upgrade: queue async ACTIVE force FULL push");
    /* 只投递原子请求标志，由 transport 单写者线程发送并立即返回（符合头文件异步契约，
     * 避免 OAM 线程与 transport 线程并发 send 同一 TCP 流导致帧字节交错损坏） */
    __atomic_store_n(&t->force_full_pending, 1, __ATOMIC_RELEASE);
    return NSBC_OK;
}

void ha_repl_trans_notify_role(ha_repl_trans_t *t, ha_role_t role)
{
    if (t == NULL) return;
    int new_active = (role == HA_ROLE_ACTIVE) ? 1 : 0;
    int old_active = __atomic_load_n(&t->is_active, __ATOMIC_ACQUIRE);
    __atomic_store_n(&t->is_active, new_active, __ATOMIC_RELEASE);
    /* 同步底层 ha_repl_t.active 水位与守卫（即使数值未变也幂等对齐初始状态） */
    if (t->repl)
        repl_set_active(t->repl, new_active);
    if (new_active != old_active) {
        /* socket listen/close/reconnect 全部由 transport 线程在下个 ≤100ms 周期执行 */
        llog(LOG_NOTICE, "ha-repl",
             "notify_role → %s (transport thread will reconnect)",
             new_active ? "ACTIVE" : "STANDBY");
    }
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
