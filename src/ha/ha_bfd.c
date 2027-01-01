/* BFD Control 亚秒探测骨架（P1，REQ-HA-001 增强）
 *
 * RFC 5880 BFD Control 包 52 字节固定结构 —— 本实现简化：
 *   - 只跑 ASCII Control 模式，不实现 Echo（D bit 恒 0）
 *   - 两机同同时发 BFD Control（ACT/STANDBY 都发）
 *   - State 字段按 RFC 5881 状态机（AdminDown → Down → Init → Up）
 * ha_health 接线：每 recv 到有效 BFD Control → ha_hc_peer_probe(1, rtt_ms)
 *                 连续 miss ≥ multiplier → ha_hc_peer_probe(0, -1)
 * 与 UDP 5070 心跳互补：心跳仲裁角色，BFD 亚秒级精确探测。 */
#include "ha_bfd.h"
#include "cfg.h"
#include "ha.h"
#include "log.h"
#include "net_sock.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/udp.h>
#include <poll.h>
#include <pthread.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define BFD_CONTROL_MSG_LEN  52
#define BFD_VER             1
#define BFD_STATE_ADMINDOWN 0
#define BFD_STATE_DOWN      1
#define BFD_STATE_INIT      2
#define BFD_STATE_UP        3

/* RFC 5881 单跳 BFD 标准 UDP 端口：独立于 HA 心跳端口 5070，杜绝 BFD 垃圾包干扰心跳 */
#define HA_BFD_UDP_PORT     3784
#define HA_BFD_TX_MIN_MS    50
#define HA_BFD_TX_MAX_MS    3000

struct ha_bfd {
    int enabled;
    pthread_t thr;
    int stop;

    int fd;
    int wake_fd;        /* eventfd：停机立即唤醒 poll，保证 pthread_join 毫秒级返回 */
    int connected;

    uint32_t local_disc;
    uint32_t desired_tx_ms;
    uint32_t required_rx_ms;
    uint8_t  detect_mult;
    uint8_t  state;     /* RFC 5881: AdminDown/Down/Init/Up */

    int consecutive_misses;

    nsbc_sa_t peer_addr;
    int have_peer;

    ha_hc_t *hc;        /* ha_health 探测回调 —— ha.c 传 h->hc 进来 */
};

static uint64_t bfd_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* === BFD Control 包构建（RFC 5880 Section 4.1） === */

static void bfd_build_control(const ha_bfd_t *b, char *out,
                              uint32_t peer_disc, uint8_t state)
{
    memset(out, 0, BFD_CONTROL_MSG_LEN);
    out[0] = (char)((BFD_VER << 5) | (state & 0x7));   /* Ver | State */
    out[1] = 0;                                          /* Diag */
    out[2] = 0;                                          /* D=0,A=0,C=0,P=F=0 */
    out[3] = (char)(b->detect_mult ? b->detect_mult : 3);/* Detect Multiplier */
    uint32_t your = (state == BFD_STATE_ADMINDOWN) ? 0 : peer_disc;
    uint32_t my  = b->local_disc;
    uint32_t dtx = htonl(b->desired_tx_ms * 1000U);      /* ms → us，网络字节序 */
    uint32_t drx = htonl(b->required_rx_ms * 1000U);
    uint32_t echo = 0;
    your = htonl(your);
    my   = htonl(my);
    memcpy(out + 4,  &your, 4);
    memcpy(out + 8,  &my,   4);
    memcpy(out + 12, &dtx,  4);
    memcpy(out + 16, &drx,  4);
    memcpy(out + 20, &echo, 4);
}

/* === BFD 线程主循环 === */

static void *ha_bfd_thread(void *arg)
{
    ha_bfd_t *b = arg;
    char tx[BFD_CONTROL_MSG_LEN];
    char rx[256];
    uint32_t peer_disc = 0;
    uint64_t next_tx_ms = 0;
    uint64_t ticks = 0;
    int rx_since_tx = 0;

    while (!__atomic_load_n(&b->stop, __ATOMIC_ACQUIRE)) {
        uint64_t now = bfd_now_ms();
        /* 按固定 TX 周期发包（不随收到包频率放大，防洪泛放大） */
        if (now >= next_tx_ms) {
            /* 每个完整 TX 间隔统计一次 miss：避免垃圾包高频唤醒 poll 把 miss 计数瞬间打满 */
            if (ticks > 0 && !rx_since_tx && b->state != BFD_STATE_ADMINDOWN) {
                b->consecutive_misses++;
                if (b->consecutive_misses >= b->detect_mult) {
                    llog(LOG_WARN, "ha-bfd",
                         "session DOWN consecutive_misses=%d detect_mult=%u",
                         b->consecutive_misses, (unsigned)b->detect_mult);
                    b->state = BFD_STATE_DOWN;
                    b->connected = 0;
                    b->consecutive_misses = 0;
                    if (b->hc) ha_hc_peer_probe(b->hc, 0, -1);
                }
            }
            ticks++;
            rx_since_tx = 0;
            bfd_build_control(b, tx, peer_disc, b->state);
            (void)sendto(b->fd, tx, BFD_CONTROL_MSG_LEN, MSG_NOSIGNAL,
                         (const struct sockaddr *)&b->peer_addr.ss, b->peer_addr.len);
            next_tx_ms = now + b->desired_tx_ms;
        }

        uint64_t rem = (next_tx_ms > now) ? (next_tx_ms - now) : 1;
        int wait_ms = (rem > HA_BFD_TX_MAX_MS) ? HA_BFD_TX_MAX_MS : (int)rem;
        if (wait_ms < 1) wait_ms = 1;

        struct pollfd pfds[2];
        pfds[0].fd = b->fd;      pfds[0].events = POLLIN; pfds[0].revents = 0;
        pfds[1].fd = b->wake_fd; pfds[1].events = POLLIN; pfds[1].revents = 0;
        int rc = poll(pfds, 2, wait_ms);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[1].revents & POLLIN) {
            uint64_t v;
            while (read(b->wake_fd, &v, sizeof(v)) == (ssize_t)sizeof(v)) {}
            if (__atomic_load_n(&b->stop, __ATOMIC_ACQUIRE)) break;
        }

        /* 收包：仅接受来自对端 IP 的合法 BFD 包；非法来源绝不刷新状态/存活 */
        if (rc > 0 && (pfds[0].revents & POLLIN)) {
            for (;;) {
                nsbc_sa_t src;
                memset(&src, 0, sizeof(src));
                socklen_t sl = sizeof(src.ss);
                ssize_t n = recvfrom(b->fd, rx, sizeof(rx), 0,
                                     (struct sockaddr *)&src.ss, &sl);
                if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) break;
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                src.len = sl;
                if (src.ss.ss_family != b->peer_addr.ss.ss_family ||
                    !nsbc_sa_eq_addr(&src, &b->peer_addr)) {
                    continue;   /* 非对端来源：忽略 */
                }
                if (n < 24) continue;   /* RFC 5880 控制包固定头至少 24B */
                uint8_t ver_state = (uint8_t)rx[0];
                if ((ver_state >> 5) != BFD_VER) continue;
                uint8_t peer_state = ver_state & 0x7;
                uint32_t pdisc_be = 0;
                memcpy(&pdisc_be, rx + 8, 4);   /* 对端 My Discriminator（rx+4 是 Your Disc） */
                uint32_t peer_disc_recv = ntohl(pdisc_be);
                peer_disc = peer_disc_recv;
                rx_since_tx = 1;
                /* RFC 5881 简化状态机 */
                if (b->state == BFD_STATE_ADMINDOWN) {
                    b->state = BFD_STATE_DOWN;
                } else if (b->state == BFD_STATE_DOWN && peer_state == BFD_STATE_DOWN) {
                    b->state = BFD_STATE_INIT;
                } else if (b->state == BFD_STATE_INIT) {
                    b->state = BFD_STATE_UP;
                    llog(LOG_NOTICE, "ha-bfd", "session UP peer_disc=%u", peer_disc_recv);
                }
                b->consecutive_misses = 0;
                b->connected = 1;
                if (b->hc) ha_hc_peer_probe(b->hc, 1, 0);
            }
        }
    }
    return NULL;
}

/* === 公共 API === */

int ha_bfd_create(const ha_bfd_cfg_t *cfg, ha_bfd_t **out)
{
    if (cfg == NULL || out == NULL) return NSBC_INVAL;
    if (!cfg->enabled || !cfg->have_peer) {
        *out = NULL;
        return NSBC_NOENT;  /* 关闭或单机 —— 跳过 */
    }
    ha_bfd_t *b = calloc(1, sizeof(*b));
    if (b == NULL) return NSBC_NOMEM;
    b->enabled = 1;
    b->have_peer = 1;
    b->peer_addr = cfg->peer_addr;
    /* BFD 固定发往对端 BFD 标准端口 3784（不沿用上层心跳端口） */
    if (b->peer_addr.ss.ss_family == AF_INET)
        ((struct sockaddr_in *)&b->peer_addr.ss)->sin_port = htons(HA_BFD_UDP_PORT);
    b->local_disc = cfg->local_discriminator ? cfg->local_discriminator : 1;
    /* tx_ms 硬钳制 50~3000ms：防 0/负数忙转或超大值卡 poll 停机 */
    b->desired_tx_ms = cfg->desired_min_tx_interval;
    if (b->desired_tx_ms < HA_BFD_TX_MIN_MS) b->desired_tx_ms = HA_BFD_TX_MIN_MS;
    if (b->desired_tx_ms > HA_BFD_TX_MAX_MS) b->desired_tx_ms = HA_BFD_TX_MAX_MS;
    b->required_rx_ms = cfg->required_min_rx_interval;
    if (b->required_rx_ms < HA_BFD_TX_MIN_MS) b->required_rx_ms = HA_BFD_TX_MIN_MS;
    if (b->required_rx_ms > HA_BFD_TX_MAX_MS) b->required_rx_ms = HA_BFD_TX_MAX_MS;
    b->detect_mult = cfg->detect_multiplier ? cfg->detect_multiplier : 3;
    b->state = BFD_STATE_ADMINDOWN;   /* 未真正收到对端会话包前保持未建立，不注入假 DOWN */
    b->connected = 0;
    b->consecutive_misses = 0;
    b->hc = cfg->hc;   /* ha_health 回调 —— 允许为 NULL（ha_hc_create 失败时） */

    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) { free(b); return NSBC_NOMEM; }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    /* 显式 bind 到本地 BFD 端口 3784；端口被占则干净降级关闭 BFD，不跑在临时端口上空等 */
    struct sockaddr_in la;
    memset(&la, 0, sizeof(la));
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_ANY);
    la.sin_port = htons(HA_BFD_UDP_PORT);
    if (bind(fd, (struct sockaddr *)&la, sizeof(la)) != 0) {
        llog(LOG_WARN, "ha-bfd", "bind udp/%d errno=%d — BFD disabled", HA_BFD_UDP_PORT, errno);
        close(fd);
        free(b);
        *out = NULL;
        return NSBC_NOENT;
    }
    b->fd = fd;

    b->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (b->wake_fd < 0) {
        llog(LOG_WARN, "ha-bfd", "eventfd errno=%d — BFD disabled", errno);
        close(fd);
        free(b);
        *out = NULL;
        return NSBC_NOENT;
    }

    __atomic_store_n(&b->stop, 0, __ATOMIC_RELEASE);
    if (pthread_create(&b->thr, NULL, ha_bfd_thread, b) != 0) {
        llog(LOG_WARN, "ha-bfd", "thread create errno=%d; degrade", errno);
        close(b->wake_fd);
        close(fd);
        free(b);
        *out = NULL;
        return NSBC_OK;
    }
    llog(LOG_NOTICE, "ha-bfd",
         "enabled udp/%d disc=%u tx_ms=%u mult=%u",
         HA_BFD_UDP_PORT, b->local_disc, b->desired_tx_ms, (unsigned)b->detect_mult);
    *out = b;
    return NSBC_OK;
}

void ha_bfd_destroy(ha_bfd_t *b)
{
    if (b == NULL) return;
    __atomic_store_n(&b->stop, 1, __ATOMIC_RELEASE);
    if (b->wake_fd >= 0) {
        uint64_t one = 1;
        ssize_t w = write(b->wake_fd, &one, sizeof(one));
        (void)w;
    }
    pthread_join(b->thr, NULL);
    if (b->wake_fd >= 0) close(b->wake_fd);
    close(b->fd);
    free(b);
}

/*
    Author:       李浩 (Lihao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
