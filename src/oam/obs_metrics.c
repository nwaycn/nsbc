/* Prometheus C-Exporter（REQ-OBS-003，P0）
 *
 * 极简 HTTP/1.0：reactor 线程 accept + 单次请求应答后关连接；
 * 只支持 GET /metrics（与 /health），其余 404。
 * 鉴权/TLS/限流为 P1（REQ-OBS-008）；绑定地址默认 127.0.0.1，
 * oam.metrics_bind 是唯一"先开后关"热加载例外（CGF_PROM_MIGRATE）。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "app_ctx.h"
#include "cfg.h"
#include "log.h"
#include "metric_reg.h"
#include "net_sock.h"
#include "oam_internal.h"
#include "reactor.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <unistd.h>

#define METRICS_BODY_MAX (256 * 1024)
#define HTTP_REQ_MAX 8192
#define HTTP_MAX_CONNS 64              /* 并发 HTTP 连接硬上限，防 slowloris 耗尽进程 fd */
#define HTTP_CONN_TIMEOUT_MS 5000ULL   /* 请求头收取/响应发送总超时（ms），timerfd 周期扫描 */

typedef struct http_conn {
    int fd;
    char buf[HTTP_REQ_MAX];
    size_t n;
    uint64_t since_ms;             /* accept 时间戳（单调时钟） */
    char *out;                     /* 待发送完整响应缓冲（非阻塞半写续发） */
    size_t out_len;
    size_t out_off;
    struct http_conn *next;
} http_conn_t;

static int g_lfd = -1;
static int g_tmr_fd = -1;          /* 1s 周期 timerfd：回收空闲超时连接 */
static nsbc_ctx_t *g_ctx;
static http_conn_t *g_http_head = NULL;  /* 活动连接链表（仅 reactor owner 线程访问） */
static int g_http_count = 0;

/* ------------------------------------------------------------------ */
/* 指标 render（拉取时才执行，REQ-OBS-002 采集开销 <1%）                */
/* ------------------------------------------------------------------ */
static int r_up(char *b, size_t cap, void *ud)
{
    (void)ud;
    return snprintf(b, cap, "nsbc_up %d\n", g_ctx ? 1 : 0);
}

/* 业务指标源（calls/reg/txn/rtp_ports）自 A3 起由各属主模块 create 时
 * 经 metric_reg.h 自注册（REQ-OBS-001 代码内埋点）；exporter 只登记
 * 进程活性并负责 HTTP 拉取。 */
static void register_sources(void)
{
    metric_source_register("nsbc_up", "1 if the NSBC core process is up",
                           r_up, NULL);
}

/* ------------------------------------------------------------------ */
/* HTTP 连接处理                                                        */
/* ------------------------------------------------------------------ */
static void conn_close(http_conn_t *c)
{
    if (!c)
        return;
    for (http_conn_t **pp = &g_http_head; *pp; pp = &(*pp)->next) {
        if (*pp == c) {
            *pp = c->next;
            break;
        }
    }
    if (c->fd >= 0) {
        reactor_del(g_ctx->re, c->fd);
        close(c->fd);
        c->fd = -1;
    }
    free(c->out);
    c->out = NULL;
    free(c);
    if (g_http_count > 0)
        --g_http_count;
}

/* 非阻塞续发 c->out：全部发完返回 0（调用方负责 conn_close）；EAGAIN 返回 1 等 EPOLLOUT；硬错误返回 -1 */
static int flush_out(http_conn_t *c)
{
    while (c->out_off < c->out_len) {
        ssize_t w = send(c->fd, c->out + c->out_off, c->out_len - c->out_off,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
        if (w > 0) {
            c->out_off += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR)
            continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            reactor_mod(g_ctx->re, c->fd, EPOLLOUT);
            return 1;
        }
        return -1;
    }
    return 0;
}

static const char *http_reason(int status)
{
    if (status == 200)
        return "OK";
    if (status == 500)
        return "Internal Server Error";
    return "Not Found"; /* 404 及其他 */
}

/* 拼装完整响应并立即尝试发送：未发完部分挂 EPOLLOUT 续发（绝不截断 Content-Length 后发一半），
 * 本函数返回后无论关闭还是挂起都不再访问 c，调用方必须立即 return。 */
static void respond(http_conn_t *c, int status, const char *ctype,
                    const char *body, size_t blen)
{
    char hdr[256];
    int hn = snprintf(hdr, sizeof(hdr),
                      "HTTP/1.1 %d %s\r\n"
                      "Content-Type: %s\r\n"
                      "Content-Length: %zu\r\n"
                      "Connection: close\r\n\r\n",
                      status, http_reason(status), ctype, blen);
    if (hn < 0 || (size_t)hn >= sizeof(hdr) || blen > METRICS_BODY_MAX) {
        conn_close(c);
        return;
    }
    size_t hlen = (size_t)hn;
    char *buf = (char *)malloc(hlen + blen);
    if (!buf) {
        conn_close(c);
        return;
    }
    memcpy(buf, hdr, hlen);
    if (blen > 0 && body)
        memcpy(buf + hlen, body, blen);
    free(c->out);
    c->out = buf;
    c->out_len = hlen + blen;
    c->out_off = 0;

    int rc = flush_out(c);
    if (rc == 0 || rc < 0) {
        conn_close(c);
        return;
    }
    /* rc == 1：仍有剩余待 EPOLLOUT 发送，连接保留在 g_http_head 由定时器兜底超时 */
}

static void on_conn_event(int fd, uint32_t ev, void *arg)
{
    (void)fd;
    http_conn_t *c = (http_conn_t *)arg;
    if (ev & (EPOLLERR | EPOLLHUP)) {
        conn_close(c);
        return;
    }
    if (c->out != NULL) {
        /* 响应发送阶段：只关心 EPOLLOUT 续发 */
        int rc = flush_out(c);
        if (rc == 0 || rc < 0)
            conn_close(c);
        return;
    }
    if (!(ev & EPOLLIN))
        return;
    for (;;) {
        ssize_t n = recv(c->fd, c->buf + c->n, sizeof(c->buf) - c->n, MSG_DONTWAIT);
        if (n > 0) {
            c->n += (size_t)n;
            if (c->n >= sizeof(c->buf) && !memmem(c->buf, c->n, "\r\n\r\n", 4)) {
                respond(c, 404, "text/plain", "request too large\n", 18);
                return;
            }
            if (!memmem(c->buf, c->n, "\r\n\r\n", 4))
                continue;
        } else if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                return; /* EAGAIN：等更多数据 */
            conn_close(c);
            return;
        } else {
            /* EOF（n == 0）：客户端已关闭请求侧，无完整请求则直接回收 */
            if (c->n == 0 || !memmem(c->buf, c->n, "\r\n\r\n", 4)) {
                conn_close(c);
                return;
            }
        }
        /* 请求行：GET <path> HTTP/1.x */
        int is_metrics = (c->n > 18 &&
                          strncmp(c->buf, "GET /metrics", 12) == 0 &&
                          (c->buf[12] == ' ' || c->buf[12] == '?'));
        int is_health = (c->n > 15 &&
                         strncmp(c->buf, "GET /health", 11) == 0 &&
                         c->buf[11] == ' ');
        if (is_health) {
            respond(c, 200, "text/plain", "OK\n", 3);
        } else if (is_metrics) {
            char *body = malloc(METRICS_BODY_MAX);
            if (!body) {
                respond(c, 500, "text/plain", "oom\n", 4);
            } else {
                int bl = metric_render_all(body, METRICS_BODY_MAX);
                respond(c, 200,
                        "text/plain; version=0.0.4; charset=utf-8", body,
                        bl > 0 ? (size_t)bl : 0);
                free(body);
            }
        } else {
            respond(c, 404, "text/plain", "not found\n", 10);
        }
        return; /* respond 内部已关闭或接管为 EPOLLOUT 续发，绝不再触碰 c */
    }
}

static void on_timer_event(int fd, uint32_t ev, void *arg)
{
    (void)ev;
    (void)arg;
    uint64_t exp;
    while (read(fd, &exp, sizeof(exp)) == (ssize_t)sizeof(exp))
        ;
    (void)exp;

    uint64_t now = nsbc_now_ms();
    http_conn_t *c = g_http_head;
    while (c) {
        http_conn_t *next = c->next;
        if (now >= c->since_ms && now - c->since_ms > HTTP_CONN_TIMEOUT_MS)
            conn_close(c);
        c = next;
    }
}

static void on_accept_event(int fd, uint32_t ev, void *arg)
{
    (void)ev;
    (void)arg;
    for (;;) {
        nsbc_sa_t peer;
        int cfd = net_tcp_accept(fd, &peer);
        if (cfd < 0)
            return;
        if (g_http_count >= HTTP_MAX_CONNS) {
            close(cfd);
            continue;
        }
        http_conn_t *c = calloc(1, sizeof(*c));
        if (!c) {
            close(cfd);
            return;
        }
        c->fd = cfd;
        c->since_ms = nsbc_now_ms();
        if (reactor_add(g_ctx->re, cfd, EPOLLIN, on_conn_event, c) !=
            NSBC_OK) {
            close(cfd);
            free(c);
            return;
        }
        c->next = g_http_head;
        g_http_head = c;
        ++g_http_count;
    }
}

int obs_metrics_start(nsbc_ctx_t *ctx)
{
    g_ctx = ctx;
    register_sources();

    int enabled = 1;
    cfg_get_bool(ctx->cfg, "oam.metrics_enabled", &enabled, NULL);
    if (!enabled)
        return NSBC_OK;
    const char *bind = NULL;
    cfg_get_str(ctx->cfg, "oam.metrics_bind", &bind, NULL);
    if (!bind)
        return NSBC_OK;
    char host[128];
    snprintf(host, sizeof(host), "%s", bind);
    char *colon = strrchr(host, ':');
    if (!colon)
        return NSBC_INVAL;
    *colon = '\0';
    long port = atol(colon + 1);
    g_lfd = net_tcp_listen(host[0] ? host : NULL, (uint16_t)port, 64, 0);
    if (g_lfd < 0) {
        llog(LOG_WARN, "oam", "metrics bind %s failed", bind);
        return NSBC_ERR;
    }
    if (reactor_add(ctx->re, g_lfd, EPOLLIN, on_accept_event, NULL) !=
        NSBC_OK) {
        close(g_lfd);
        g_lfd = -1;
        return NSBC_ERR;
    }

    /* 周期定时器：回收 slowloris 空闲超时连接（在 reactor owner 线程非阻塞执行） */
    if (g_tmr_fd < 0) {
        int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (tfd >= 0) {
            struct itimerspec its;
            memset(&its, 0, sizeof(its));
            its.it_interval.tv_sec = 1;
            its.it_value.tv_sec = 1;
            if (timerfd_settime(tfd, 0, &its, NULL) == 0 &&
                reactor_add(ctx->re, tfd, EPOLLIN, on_timer_event, NULL) == NSBC_OK) {
                g_tmr_fd = tfd;
            } else {
                close(tfd);
                llog(LOG_WARN, "oam", "metrics timeout timer add failed");
            }
        }
    }

    llog(LOG_NOTICE, "oam", "prometheus exporter on http://%s/metrics",
         bind);
    return NSBC_OK;
}

void obs_metrics_stop(nsbc_ctx_t *ctx)
{
    if (g_tmr_fd >= 0) {
        if (g_ctx && g_ctx->re)
            reactor_del(g_ctx->re, g_tmr_fd);
        close(g_tmr_fd);
        g_tmr_fd = -1;
    }
    while (g_http_head)
        conn_close(g_http_head);
    g_http_count = 0;
    if (g_lfd >= 0) {
        reactor_del(ctx->re, g_lfd);
        close(g_lfd);
        g_lfd = -1;
    }
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
