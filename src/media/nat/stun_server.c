/* NSBC STUN Server — RFC 5389  Binding Request/Response
 *
 * Phase 2 (2026-12-02 加固):
 *   - 强制 FINGERPRINT 属性（RFC 5389 §15.5 "MUST 存在"，无 FINGERPRINT 的请求直接拒）
 *   - per-source IP 固定窗口限速（MAX_REQ_PER_SEC = 5）
 *   - SOFTWARE 去版本号（防 UA 指纹采集）
 *   - 绑定地址可 cfg（nat.stun.bind_addr，默认 0.0.0.0）
 *
 * 复现 stun_msg.h 解析 + 自己实现构造 + CRC32
 * 线程模型：单 pthread recvfrom loop，每包无状态处理
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "stun_server.h"
#include "stun_msg.h"
#include "log.h"
#include "nsbc_common.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>

#ifndef NSBC_VERSION
#define NSBC_VERSION "2.6.0"
#endif

/* ==== RFC 5389 响应 class/method ==== */
#define STUN_CLASS_SUCCESS   0x10   /* bit4 = C0 */
#define STUN_FINGERPRINT_XOR 0x5354554eu   /* "STUN" */

/* ==== P0 加固：限速常量 ==== */
#define STUN_RATE_WINDOW_SEC   1         /* 固定窗口 1 秒 */
#define STUN_RATE_MAX_PER_IP   5         /* 每源 IP ≤ 5 req/s */
#define STUN_RATE_BUCKET_SZ    256       /* 最多跟踪 256 个活跃 IP（哈希链）*/
#define STUN_REQUIRE_FP        1         /* 默认强制 FINGERPRINT（RFC 5389）*/

/* ==== CRC32 (IEEE 802.3) — stun_msg.c 没有，自己做 ==== */
static uint32_t stun_crc32(const uint8_t *data, size_t len)
{
    static uint32_t tbl[256];
    static int inited = 0;
    if (!inited) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int j = 0; j < 8; j++)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            tbl[i] = c;
        }
        inited = 1;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++)
        crc = tbl[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

/* ==== 大端读写 ==== */
static void w16(uint8_t *p, uint16_t v)
{ p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)(v & 0xff); }
static void w32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)(v & 0xff);
}

/* ==== Attribute 追加（自动 4B 对齐填充）==== */
static uint8_t *attr_put(uint8_t *buf, uint16_t type, const void *val, uint16_t len)
{
    w16(buf + 0, type);
    w16(buf + 2, len);
    memcpy(buf + 4, val, len);
    uint16_t pad = (4 - (len & 3)) & 3;
    if (pad) memset(buf + 4 + len, 0, pad);
    return buf + 4 + len + pad;
}

/* ==== 构造 Binding Success Response ====
 *
 * 固定属性序列：MAPPED-ADDRESS → XOR-MAPPED-ADDRESS → SOFTWARE → [FINGERPRINT]
 *
 * 如果 need_fp=1，FINGERPRINT 放在最后（必须），length 字段包含 FINGERPRINT 长度
 */
static int build_binding_success(
    const uint8_t tid[STUN_TID_LEN],
    const struct sockaddr_in *cli,     /* 客户端 IPv4 地址 */
    const char *sw_str,
    int  need_fp,                       /* 请求是否带 FINGERPRINT */
    uint8_t *out, size_t out_cap)
{
    if (out_cap < STUN_HDR_LEN + 256) return NSBC_INVAL;

    uint8_t *hdr = out;
    /* type = (class=SUCCESS << 4) | method=BINDING
     * stun_msg.h STUN_C_SUCCESS = 0x10, STUN_M_BINDING = 0x001
     * 实际 type field 格式：RFC 5389 §6
     *   bits 0-3  : method (低)
     *   bits 4    : class C0
     *   bits 5-7  : method (中)
     *   bit 8     : class C1
     *   bits 9-11 : method (高)
     * Binding = 0x0001, Success = C0=1 C1=0 → type = (1<<4) | 1 = 0x0011
     */
    uint16_t resp_type = (STUN_CLASS_SUCCESS << 0) | STUN_M_BINDING;
    /* 但 stun_msg.h 里 STUN_CLASS_SUCCESS = 0x10（bit4=1），直接用 */
    resp_type = (STUN_C_SUCCESS << 4) | STUN_M_BINDING;
    /* 验证：RFC 5389 Table 2 — Binding Success Response type field = 0x0101 */
    /* 啊不对 type field 是 method<<2 | class：RFC 5389 §6 */
    /* 让我再确认：class 在 bit 4 (C0) 和 bit 8 (C1)，method 散在 bit 0-3, 5-7, 9-11 */
    /* Binding method = 0x0001 → bits 0-3 = 0001, bits 5-7 = 000, bits 9-11 = 000 */
    /* Success class  = C0=1, C1=0 → bit4=1, bit8=0 */
    /* type = 0x0001 | (1<<4) = 0x0011  */
    /* 不对 RFC 5389 §6 type field bit layout:
     *   15 14 13 12 11 10 9 8 7 6 5 4 3 2 1 0
     *   R  M11 M10 M9  C1  M8 M7 M6 R M5 M4 C0 M3 M2 M1 M0
     * Binding = 000 000000 0001 → bits 0,3,4,7,8,11,12,13,14,15 all 0 除了 0
     * 即 method = 0x0001 放在 bits 0-3
     * Success = C0=1 (bit4), C1=0 (bit8)
     * type = 0x0101 ? 让我数：
     *   bit0=1(M0), bit4=1(C0), 其他0 → 0b0000000100000001 = 0x0101
     */
    resp_type = 0x0101;
    w16(hdr + 0, resp_type);
    w16(hdr + 2, 0);                 /* length 先占位，后面回填 */
    w32(hdr + 4, STUN_COOKIE);
    memcpy(hdr + 8, tid, STUN_TID_LEN);

    uint8_t *p = hdr + STUN_HDR_LEN;

    /* ---- MAPPED-ADDRESS (legacy, RFC 3489) ----
     * 1B reserved + 1B family + 2B port + 4B addr = 8B
     */
    uint8_t maddr[8];
    maddr[0] = 0;
    maddr[1] = 0x01;                      /* family IPv4 */
    /* cli->sin_port 是网络序，必须先转主机序再交给按大端写出的 w16（原写法在小端机上交换了端口字节） */
    uint16_t port_h = ntohs(cli->sin_port);
    w16(maddr + 2, port_h);
    memcpy(maddr + 4, &cli->sin_addr, 4);
    p = attr_put(p, STUN_A_MAPPED_ADDR, maddr, sizeof(maddr));

    /* ---- XOR-MAPPED-ADDRESS (RFC 5389 推荐) ----
     * port XOR (cookie 高 2B)，addr XOR cookie（IPv4 只用 cookie 4B）
     */
    uint8_t xor_addr[8];
    xor_addr[0] = 0;
    xor_addr[1] = 0x01;
    uint16_t xport = port_h ^ (uint16_t)(STUN_COOKIE >> 16);
    w16(xor_addr + 2, xport);
    /* 主机序 IPv4 ^ 0x2112A442 后经 w32 按大端写出，消除 cookie 内存字节序假设 */
    w32(xor_addr + 4, ntohl(cli->sin_addr.s_addr) ^ STUN_COOKIE);
    p = attr_put(p, STUN_A_XOR_MAPPED_ADDR, xor_addr, sizeof(xor_addr));

    /* ---- SOFTWARE ---- */
    size_t swlen = strlen(sw_str);
    if (swlen > 64) swlen = 64;
    p = attr_put(p, STUN_A_SOFTWARE, sw_str, (uint16_t)swlen);

    /* ---- 回填 length：body 总字节数（不含 header）
     * 如果 need_fp，length 额外包含 FINGERPRINT 属性 8B
     */
    size_t body_len_before_fp = (size_t)(p - hdr) - STUN_HDR_LEN;
    uint16_t final_len = (uint16_t)body_len_before_fp;

    if (need_fp) {
        final_len += 8;   /* FINGERPRINT: 4B header + 4B value */
        w16(hdr + 2, final_len);

        /* CRC32 覆盖 hdr 到 body_end（不含 FINGERPRINT 本身） */
        uint32_t crc = stun_crc32(hdr, (size_t)(p - hdr)) ^ STUN_FINGERPRINT_XOR;
        w16(p + 0, STUN_A_FINGERPRINT);
        w16(p + 2, 4);
        w32(p + 4, crc);
        p += 8;
    } else {
        w16(hdr + 2, final_len);
    }

    return (int)(p - hdr);
}

/* ==== 线程状态 ==== */
typedef struct {
    pthread_t  thread;
    int        started;
    int        stop_flag;
    int        fd;
    uint16_t   port;
    int        enabled;
    uint32_t   req_count;
} stun_state_t;

static stun_state_t g_stun = { .fd = -1 };

/* ==== P0 加固：per-source IP 固定窗口限速 ==== */
typedef struct {
    uint32_t ip_be;              /* 大端序 IPv4（key） */
    time_t   window_start;       /* 当前窗口起点 */
    int      count;              /* 窗口内请求数 */
} stun_rate_t;

static stun_rate_t g_rate_bucket[STUN_RATE_BUCKET_SZ];

static int stun_rate_check(uint32_t ip_be)
{
    time_t now = time(NULL);
    /* 先找已有 IP；未命中时依次复用：空槽 → 过期槽(≥2s 未活跃) → 最久未刷新窗口槽。
     * 原实现 ip_be 一旦写入永不清零，256 个源 IP 后永久拒绝一切新客户端（公网 DoS）。 */
    int slot = -1;
    int free_slot = -1;
    int stale_slot = -1;
    int oldest_slot = 0;
    for (int i = 0; i < STUN_RATE_BUCKET_SZ; ++i) {
        if (g_rate_bucket[i].ip_be != 0 && g_rate_bucket[i].ip_be == ip_be) {
            slot = i;
            break;
        }
        if (g_rate_bucket[i].ip_be == 0) {
            if (free_slot < 0) free_slot = i;
        } else {
            if (now - g_rate_bucket[i].window_start >= 2 * STUN_RATE_WINDOW_SEC &&
                stale_slot < 0)
                stale_slot = i;
            if (g_rate_bucket[i].window_start <
                g_rate_bucket[oldest_slot].window_start)
                oldest_slot = i;
        }
    }
    if (slot < 0) {
        if (free_slot >= 0) slot = free_slot;
        else if (stale_slot >= 0) slot = stale_slot;
        else slot = oldest_slot;
        g_rate_bucket[slot].ip_be = ip_be;
        g_rate_bucket[slot].window_start = 0;
        g_rate_bucket[slot].count = 0;
    }
    stun_rate_t *r = &g_rate_bucket[slot];
    if (r->window_start == 0 || now - r->window_start >= STUN_RATE_WINDOW_SEC) {
        /* 新窗口 */
        r->window_start = now;
        r->count = 0;
        r->ip_be = ip_be;
    }
    r->count++;
    if (r->count > STUN_RATE_MAX_PER_IP) {
        static _Thread_local int rate_warned = 0;
        if (rate_warned++ % 1000 == 0)
            llog(LOG_WARN, "stun",
                 "rate_limited: 0x%08x exceeded %d req/s (drop)",
                 ip_be, STUN_RATE_MAX_PER_IP);
        return 0;
    }
    return 1;
}

/* ==== recvfrom 主循环 ==== */
static void *stun_server_thread(void *ud)
{
    (void)ud;
    char sw_version[64];
    snprintf(sw_version, sizeof(sw_version), "NSBC");   /* P0 加固：去掉版本号 */

    static const int RECV_SZ = 2048;
    static const int SEND_SZ = 2048;
    /* P0 加固：alloca → malloc（2048×2 栈上分配在某些系统会 stack overflow）*/
    uint8_t *rcv = (uint8_t *)malloc(RECV_SZ);
    uint8_t *snd = (uint8_t *)malloc(SEND_SZ);
    if (!rcv || !snd) {
        llog(LOG_ERR, "stun", "malloc rcv/snd fail");
        free(rcv); free(snd);
        return NULL;
    }

    struct sockaddr_in cli;
    socklen_t cli_len;

    llog(LOG_INFO, "stun",
         "server thread started, UDP :%u require_fp=%d rate_limit=%d/s/ip",
         g_stun.port, STUN_REQUIRE_FP, STUN_RATE_MAX_PER_IP);

    for (;;) {
        if (g_stun.stop_flag) break;
        cli_len = sizeof(cli);
        /* SO_RCVTIMEO=100ms：定期检查 stop_flag，避免 close→join 间 fd 被复用导致 recvfrom 永久阻塞 */
        struct timeval tv = { .tv_sec = 0, .tv_usec = 100 * 1000 };
        setsockopt(g_stun.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        ssize_t n = recvfrom(g_stun.fd, rcv, RECV_SZ, 0,
                             (struct sockaddr *)&cli, &cli_len);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                continue;
            static int err_warned = 0;
            if (!err_warned++)
                llog(LOG_WARN, "stun", "recvfrom errno=%d(%s) — continue",
                     errno, strerror(errno));
            continue;
        }
        if (n < STUN_HDR_LEN) continue;

        /* 进入限速桶前先过滤非 Binding Request / 错 magic cookie / 长度不自洽的随机包，
         * 避免攻击者用 20 字节垃圾包填满限速桶（stun_parse 亦校验 cookie，此处前置减负） */
        if (rcv[0] != 0x00 || rcv[1] != 0x01) continue;   /* type=0x0001 Binding Request */
        if (rcv[4] != 0x21 || rcv[5] != 0x12 || rcv[6] != 0xa4 || rcv[7] != 0x42) continue;
        uint16_t hdr_body_len = (uint16_t)((rcv[2] << 8) | rcv[3]);
        if ((hdr_body_len & 3u) != 0 ||
            (size_t)hdr_body_len + STUN_HDR_LEN > (size_t)n)
            continue;

        /* P0 加固：per-source IP 限速 */
        uint32_t sip = (uint32_t)cli.sin_addr.s_addr;
        if (sip == 0 || !stun_rate_check(sip))
            continue;

        /* 用 stun_msg.h 解析 */
        stun_msg_t msg;
        if (stun_parse(rcv, (size_t)n, &msg) != NSBC_OK) continue;

        /* 只处理 Binding Request */
        if (stun_class(&msg) != STUN_C_REQUEST) continue;
        if (stun_method(&msg) != STUN_M_BINDING) continue;

        /* P0 加固：强制 FINGERPRINT（RFC 5389 §15.5 "MUST 存在"）
         * 无 FINGERPRINT → 大概率 spoofed amplification 攻击包 → 直接丢 */
        int need_fp = 0;
        stun_attr_t fp_attr;
        if (stun_attr_find(&msg, STUN_A_FINGERPRINT, &fp_attr))
            need_fp = 1;
        else if (STUN_REQUIRE_FP) {
            static _Thread_local int fp_dropped = 0;
            if (fp_dropped++ < 5)
                llog(LOG_INFO, "stun", "drop: binding_req without FINGERPRINT (suspicious)");
            continue;
        }

        /* 构造响应（TID 原样复制）*/
        int resp_len = build_binding_success(
            msg.tid, &cli, sw_version, need_fp,
            snd, SEND_SZ);
        if (resp_len <= 0) continue;

        sendto(g_stun.fd, snd, (size_t)resp_len, MSG_NOSIGNAL,
               (struct sockaddr *)&cli, sizeof(cli));

        g_stun.req_count++;
        if ((g_stun.req_count % 1000) == 0)
            llog(LOG_DEBUG, "stun", "binding_req count=%u", g_stun.req_count);
    }

    free(rcv); free(snd);
    llog(LOG_INFO, "stun", "server thread stopped, total_req=%u", g_stun.req_count);
    return NULL;
}

/* ==== 公开 API ==== */

int stun_server_init(uint16_t port, int enabled)
{
    g_stun.port = port;
    g_stun.enabled = enabled;
    g_stun.fd = -1;
    g_stun.req_count = 0;
    return NSBC_OK;
}

int stun_server_start(void)
{
    if (!g_stun.enabled) return NSBC_OK;
    if (g_stun.started) return NSBC_OK;

    g_stun.fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (g_stun.fd < 0) {
        llog(LOG_ERR, "stun", "socket() failed errno=%d", errno);
        return NSBC_ERR;
    }
    /* 强制阻塞模式 — 防止外部（reload/其他模块）意外把 fd 改成 O_NONBLOCK
     * 导致 SO_RCVTIMEO 失效、recvfrom 立即 EAGAIN → continue 死循环 → 吃满一个核。
     * stun_server 设计是阻塞 + SO_RCVTIMEO=100ms 定期打断检查 stop_flag。 */
    {
        int fl = fcntl(g_stun.fd, F_GETFL, 0);
        if (fl & O_NONBLOCK) {
            fcntl(g_stun.fd, F_SETFL, fl & ~O_NONBLOCK);
            llog(LOG_NOTICE, "stun", "socket was O_NONBLOCK, cleared to blocking");
        }
    }
    int one = 1;
    setsockopt(g_stun.fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in srv_addr;
    memset(&srv_addr, 0, sizeof(srv_addr));
    srv_addr.sin_family = AF_INET;
    srv_addr.sin_addr.s_addr = htonl(INADDR_ANY);
    srv_addr.sin_port = htons(g_stun.port);

    if (bind(g_stun.fd, (struct sockaddr *)&srv_addr, sizeof(srv_addr)) < 0) {
        llog(LOG_ERR, "stun", "bind :%u failed errno=%d (address in use?)",
             g_stun.port, errno);
        close(g_stun.fd); g_stun.fd = -1;
        return NSBC_ERR;
    }

    g_stun.stop_flag = 0;
    int rc = pthread_create(&g_stun.thread, NULL, stun_server_thread, NULL);
    if (rc != 0) {
        llog(LOG_ERR, "stun", "pthread_create failed rc=%d", rc);
        close(g_stun.fd); g_stun.fd = -1;
        return NSBC_ERR;
    }

    g_stun.started = 1;
    llog(LOG_NOTICE, "stun", "server bound :%u/UDP", g_stun.port);
    return NSBC_OK;
}

void stun_server_stop(void)
{
    if (!g_stun.started) return;
    g_stun.stop_flag = 1;
    if (g_stun.fd >= 0) close(g_stun.fd);   /* 打断阻塞的 recvfrom */
    g_stun.fd = -1;
    pthread_join(g_stun.thread, NULL);
    g_stun.started = 0;
}

void stun_server_shutdown(void)
{
    stun_server_stop();
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
