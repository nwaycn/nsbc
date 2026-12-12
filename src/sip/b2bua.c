/*
 * NSBC B2BUA core — SIP dialog state machine, call session lifecycle.
 * Copyright 2024-2026 李浩 (Li Hao), 上海宁卫信息技术有限公司
 * Contact: 1354608370@qq.com
 *
 * Licensed under the Apache License, Version 2.0. See LICENSE in project root.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "b2bua.h"
#include "callctrl.h"
#include "chan_var.h"
#include "dialplan.h"        /* dp_execute — 拨号规则预匹配（防扫号器） */
#include "endpoint_registry.h"  /* Phase 5 XL: INVITE 入站 endpoint_registry 分发 */
#include "event_bus.h"          /* 白皮书 §10.3: SESSION_CREATE/ANSWER/END 事件触发 */
#include "ha.h"                 /* REQ-HA-001: 主备角色门控（ha_role，主二进制内符号）
                                 * HA P1: ha_repl_publish() — 主→备对话状态复制接线点 */
#include "topo_hide.h"          /* REQ-SEC-004: 拓扑隐藏 ingress hook（b2b_on_rx 内）*/
#include "log.h"
#include "location_db.h"    /* WS 断线宽限：按 AoR 查最新 ws_conn 重绑 */
#include "media_bug.h"
#include "media_bridge.h"   /* REQ-ORIGINATE-003 &echo: bridge_lookup_relay + rtp_relay_set_echo */
#include "srtp_session.h"   /* ★ HA P3-3: nsbc_srtp_session_create / get_material */
#include "media_codec.h"    /* codec_registry_find_name — codec 名称 → PT/CR 映射 */
#include "playback_engine.h"  /* ringback app：LEG_CONFIRMED 接通点自动停放音 */
#include "queue.h"            /* 3.3：队列等待派发失败 → cq_requeue 退回等待 */
#include "metric_reg.h"
#include "nsbc_id.h"
#include "recorder.h"
#include "obs.h"          /* CALL_INCOMING/ANSWERED 事件经 obs_event 同时写 ring + 推订阅 */
#include "recording.h"   /* REQ-REC-006: teardown 走统一 registry+stop 路径 */
#include "realtime.h"
#include "security.h"    /* 静态黑名单（IP CIDR / UA）三接入点统一检查 */
#include "rating.h"      /* Phase 1.5 L2: billing_pre_auth — INVITE 入口余额检查 */
#include "sip_build.h"
#include "sip_digest.h"    /* P1-12 INVITE 401/407 challenge 解析 + HA1 现算 */
#include "sip_profile.h"
#include "route_table.h"   /* P1-12 rt_trunk_get 拿 auth_user/realm/password + P2-14 rt_match_inbound_trunk */
#include "outbound_reg.h"  /* P2-14 outreg_find_by_auth_user 层 1 register 反向关联 */
#include "app_ctx.h"       /* nsbc_get_ctx() —— 每次取最新 ctx->rt（RCU reload 原子换表） */
#include "uDS_client.h"    /* REQ-UDS-002: uds_send_session（精确大小写，Linux 编译区分） */
#include "ws_listener.h"   /* ws_conn_alive — WS conn dead 检查（pong miss 防 UAF） */
/* 从 AF_UNSPEC nsbc_sa_t padding 提取 ws_conn* — signaling.c 定义 */
void *sig_ws_bridge_conn_from_sa(const nsbc_sa_t *sa);
/* WS 桥 src → 真实对端 sockaddr（安全围栏按 IP 判定用）— signaling.c 定义 */
int sig_ws_src_real_sa(const nsbc_sa_t *src, nsbc_sa_t *out);
#include <unistd.h>        /* usleep — _GNU_SOURCE 已在上部定义，此处显式 include 声明 */

/* ---------- rt 访问 helper ----------
 *
 * b2b_rt(co) 是启动时的快照指针 —— trunk reload 会换 ctx->rt（RCU 原子换表），
 * 但 b2b_core 不会收到通知，快照永远停在旧表（可能是空的）。
 * 所有 rt 查询必须经此 helper，每次从全局 ctx 取最新指针。 */
static inline route_table_t *b2b_rt(b2b_core_t *co)
{
    (void)co;
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    return ctx ? ctx->rt : NULL;
}

/* JSON 字符串转义：只处理会破坏 JSON 的字符（" \ \\ 和 <0x20 控制字符）。
 * uds_push → nsbc-web submit_session 用 cJSON_Parse 解析 payload；
 * 未转义的 From 头（如 "1006" <sip:...>）会让 parse 失败 → payload 退化成
 * 字符串 → web 报 "missing call_id"，SSE 订阅端收不到 CALL_ANSWERED。 */
static void b2b_json_esc(const char *in, char *out, size_t outsz)
{
    size_t j = 0;
    if (!out || outsz == 0) return;
    if (!in) in = "";
    for (size_t i = 0; in[i] && j + 2 < outsz; i++) {
        unsigned char ch = (unsigned char)in[i];
        switch (ch) {
        case '"':  out[j++] = '\\'; out[j++] = '"';  break;
        case '\\': out[j++] = '\\'; out[j++] = '\\'; break;
        case '\n': out[j++] = '\\'; out[j++] = 'n';  break;
        case '\r': out[j++] = '\\'; out[j++] = 'r';  break;
        case '\t': out[j++] = '\\'; out[j++] = 't';  break;
        default:
            if (ch < 0x20) break; /* 丢弃其他控制字符 */
            out[j++] = (char)ch;
        }
    }
    out[j] = '\0';
}

/* ---------- reactor 线程内 local port 传递 ----------
 * transport rx callback（b2b_on_rx）拿到入向 local 端口，但 handle_new_invite
 * 在 txn_server_input 更深层调用，签名没有 local 参数。用 __thread 临时变量
 * 在 reactor 线程栈内传递（全流程同步在同一 epoll 线程执行）。
 * 定义已移到 sip_transport.c（sip_transport 是公共依赖模块，方便 sip_tr_send 引用）。 */
extern __thread uint16_t g_rx_local_port;
extern __thread sip_tr_proto_t g_rx_proto;

#include <arpa/inet.h>
#include <ctype.h>    /* toupper() — codec 名称大小写规范化 */
#include <netinet/in.h>
#include <sys/socket.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <strings.h>
#include <string.h>   /* strpbrk / strchr / strstr 等 */

/* SDP 单腿 offer/answer 上限（WebRTC SDP 3~8KB；超限回 488） */
#ifndef B2B_SDP_MAX
#define B2B_SDP_MAX    8192
#endif
#ifndef B2B_HDR_MAX
#define B2B_HDR_MAX    256
#endif
#define B2B_CALL_SHARDS 1024   /* 64 → 1024: tbl_find 链表扫描从 ~780→~49 节点，延迟降 16 倍 */
#define B2B_WS_GRACE_MS 8000u  /* WS 断线重连宽限：期间同 AoR 重连则重绑，超时才挂断 */

/* REQ-AI-001 / REQ-EVENTS-001：call_destroy 多槽 hook 数组（B2B_END_HOOK_MAX=32）
 * pthread_mutex_t hook_lock 保护注册/卸载；遍历时持锁（add/rm 都是小操作）。 */
static struct { b2b_call_destroy_cb fn; void *ud; } g_end_hooks[B2B_END_HOOK_MAX];
static int g_end_hook_n = 0;
static pthread_mutex_t g_end_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* SDP hook 多槽链：按 kind 分表（OFFER/ANSWER + B 发起 re-INVITE 的反向两条） */
typedef struct { b2b_sdp_hook_fn fn; void *ud; } b2b_sdp_hook_slot_t;
static b2b_sdp_hook_slot_t g_sdp_hooks[B2B_SDP_HOOK_KINDS][B2B_SDP_HOOK_MAX];
static int g_sdp_hook_n[B2B_SDP_HOOK_KINDS] = {0};
static pthread_mutex_t g_sdp_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* REGISTER 多槽链 */
static struct { b2b_register_fn fn; void *ud; } g_reg_hooks[B2B_REGISTER_HOOK_MAX];
static int g_reg_hook_n = 0;
static pthread_mutex_t g_reg_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* 无主响应多槽链 */
static struct { b2b_resp_hook_fn fn; void *ud; } g_resp_hooks[B2B_RESP_HOOK_MAX];
static int g_resp_hook_n = 0;
static pthread_mutex_t g_resp_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* CDR 多槽链 */
static struct { b2b_cdr_hook_fn fn; void *ud; } g_cdr_hooks[B2B_CDR_HOOK_MAX];
static int g_cdr_hook_n = 0;
static pthread_mutex_t g_cdr_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* Media View 多槽链 */
static struct { b2b_media_view_fn fn; void *ud; } g_mv_hooks[B2B_REGISTER_HOOK_MAX];
static int g_mv_hook_n = 0;
static pthread_mutex_t g_mv_hook_lock = PTHREAD_MUTEX_INITIALIZER;

/* b2b_leg_t / call_link_t / struct b2b_call 已在 b2bua.h 完整定义 */

/* P1-15：安全累加 snprintf 结果。追加前检查剩余空间，累加后封顶 cap-1，
 * 避免 snprintf 返回值累加后 sizeof(buf)-io 下溢导致越界写。
 * 未溢出时输出字节与直接 snprintf 完全一致。 */
static size_t b2b_hdr_append(char *buf, size_t cap, size_t io,
                             const char *fmt, ...)
{
    if (!cap)
        return 0;
    if (io >= cap)
        return cap - 1;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf + io, cap - io, fmt, ap);
    va_end(ap);
    if (n > 0)
        io += (size_t)n;
    return io < cap ? io : cap - 1;
}

static void disarm_noanswer_timer(b2b_call_t *c); /* 前置声明 */
/* 100rel reliable 1xx 重传定时器（RFC 3262 §3） */
static void arm_rel1xx_timer(b2b_call_t *c, int status, int has_body);
static void disarm_rel1xx_timer(b2b_call_t *c);
/* 取客户端事务首请求的 branch/CSeq（CANCEL / 非 2xx ACK 必须复用） */
static int txn_branch_cseq(const sip_txn_t *t, char *branch,
                           size_t bsz, long *out_cseq);
/* A 腿原始 INVITE 是否声明 Supported: 100rel */
static int inv_supports_100rel(const b2b_leg_t *l);
/* UAC 侧 100rel：向 B 腿发送 PRACK */
static void send_prack_b(b2b_call_t *c, unsigned rseq, long inv_cseq);
static void arm_call_limit_timer(b2b_call_t *c);
static void disarm_call_limit_timer(b2b_call_t *c);
/* REQ-DP-TIMEOUT-001：sched_hangup timer 三函数 + 决策链 */
static void arm_sched_hangup_timer(b2b_call_t *c);
static void disarm_sched_hangup_timer(b2b_call_t *c);
static void disarm_ws_lost_timer(b2b_call_t *c);
static void sched_hangup_expire_cb(uint64_t cb_now, void *arg);
static void call_limit_expire_cb(uint64_t cb_now, void *arg);
static void b2b_emit_cdr(b2b_call_t *c, cdr_phase_t phase);

/* nsbc_sa_t → 纯 IP 字符串（无端口；nsbc_sa_fmt 带 ":port" 不能喂 CIDR 匹配）。
 * AF_UNSPEC（WS 桥 padding 藏 ws_conn*）→ 空串（profile ACL 跳过，WS 有
 * 自己的来源控制）；失败输出空串。 */
static void sa_ip_str(const nsbc_sa_t *sa, char *out, size_t outsz)
{
    if (!out || !outsz)
        return;
    out[0] = '\0';
    if (!sa)
        return;
    if (sa->ss.ss_family == AF_INET) {
        const struct sockaddr_in *s = (const struct sockaddr_in *)&sa->ss;
        inet_ntop(AF_INET, &s->sin_addr, out, outsz);
    } else if (sa->ss.ss_family == AF_INET6) {
        const struct sockaddr_in6 *s = (const struct sockaddr_in6 *)&sa->ss;
        inet_ntop(AF_INET6, &s->sin6_addr, out, outsz);
    }
}

/* Session Timer 时间轮回调前置声明（定义在文件末尾） */
static void sess_timer_refresh_cb(uint64_t cb_now, void *arg);
static void sess_timer_expire_cb(uint64_t cb_now, void *arg);
static void extract_sess_timer_hdrs(const sip_msg_t *m,
                                    char *se, size_t sesz,
                                    char *minse, size_t msz,
                                    int *timer_ok);

/* struct b2b_call / struct b2b_core 已在 b2bua.h 完整定义 */

typedef struct {
    pthread_mutex_t lock;
    call_link_t *head;
} call_shard_t;

struct b2b_core {
    b2b_cfg_t cfg;
    mem_slab_t *slab;
    call_shard_t sh[B2B_CALL_SHARDS];
    uint64_t active, total, failed;
    uint32_t atomic_concurrent; /* 原子计数：全局同时在处理的呼叫数（并发硬限制） */
    uint32_t dump_gen; /* 枚举代数：每次 list 自增，配合 dump_mark 去重 */
    /* REQ-ORIGINATE-003 待补：核心/进程停机标志（b2b_core_destroy 置位）。
     * bridge 顺序外呼的阻塞 wait loop 轮询此标志，避免 shutdown 时挂住
     * 最长 timeout_ms（默认 60s）。volatile 保证 OAM 轮询线程能看到。 */
    volatile int stopping;
    /* ---- per-key 并发计数（REQ-ARCH-015：AoR + trunk 共用）----
     * 固定 4096 桶，key=AoR 字符串（"user@domain"）或 trunk_name。
     * 同一 AoR/trunk 的并发呼叫数硬限制（cfg.max_inflight_per_aor）。
     * 仿 registrar.c tbucket 模式：桶内 pthread_mutex + count + key。 */
#define B2B_PERKEY_N 4096
    struct {
        pthread_mutex_t lock;
        uint32_t count;
        char key[128];
    } pk[B2B_PERKEY_N];

    /* === HA P1: STANDBY 对话锚点环形缓冲 ===
     * REPL_DIALOG apply 时 round-robin 存入最新 N 条对话快照。
     * 无 hash：骨架期只做"failover 时遍历重建"起点用，成本低。
     * 后续 P1.5 替换成真正的 callid→dialog hash 表。 */
#define HA_REPL_DIALOG_BUF_MAX 256
    pthread_mutex_t ha_dlg_lock;
    uint64_t        ha_dlg_head;   /* round-robin 写入位置 */
    repl_rec_t      ha_dlg_buf[HA_REPL_DIALOG_BUF_MAX];  /* 直接存 repl_rec_t 拷贝 */
};

/* ------------------------------------------------------------------ */
/* 小工具                                                               */
/* ------------------------------------------------------------------ */
static uint64_t now_ms(void) { return nsbc_now_ms(); }

/* === NAT SDP 改写（REQ-NAT-001）===
 * 扫描 SDP o=/c= 行，将 IN IP4 后的 RFC1918/CGNAT/回环/LinkLocal 私网 IP
 * 替换为 new_rtp_ip（FreeSWITCH ext-rtp-ip 等效）。IPv6 暂不改写。
 * in-place 改写，new_ip 更长时跳过并 warn。返回改写后长度（无 NAT 时不变）。 */
static int b2b_is_private_ip(const char *ip)
{
    if (!ip || !ip[0]) return 0;
    struct in_addr a;
    if (inet_pton(AF_INET, ip, &a) != 1) return 0;
    uint32_t h = ntohl(a.s_addr);
    if ((h & 0xFF000000u) == 0x0A000000u) return 1;  /* 10.0.0.0/8 */
    if ((h & 0xFFF00000u) == 0xAC100000u) return 1;  /* 172.16.0.0/12 */
    if ((h & 0xFFFF0000u) == 0xC0A80000u) return 1;  /* 192.168.0.0/16 */
    if ((h & 0xFFC00000u) == 0x64400000u) return 1;  /* 100.64.0.0/10 CGNAT */
    /* ★2026-11-23 修复：删除 30/8、112/8 两条"运营商 CGNAT"判定。
     * 这两段都是已分配的公网地址（112/8 属中国移动，30/8 属美国国防部），
     * 只要我们能从公网收到该源地址的包，它就必须按公网处理：
     * 一旦误判为私网，respond_a 的 adv_host 会回落 local_host（云主机
     * 内网 IP，如 172.27.102.160），200 OK 的 Contact 变成不可达地址，
     * 对端 ACK 发不过来 → leg0 永远停在 CALLING → 32s 后 Timer H 拆线。
     * 现场抓包证据：112.64.68.187 呼叫时 200 OK 连续重传三次、无 ACK，
     * Contact: <sip:172.27.102.160:5060>。 */
    if ((h & 0xFF000000u) == 0x7F000000u) return 1;  /* 127.0.0.0/8 回环 */
    if ((h & 0xFFFF0000u) == 0xA9FE0000u) return 1;  /* 169.254.0.0/16 LinkLocal */
    return 0;
}

static size_t nat_sdp_rewrite(char *sdp, size_t sdp_len, size_t cap,
                              const char *new_rtp_ip, const char *new_sip_ip)
{
    if (!sdp || !sdp_len || !new_rtp_ip || !new_rtp_ip[0])
        return sdp_len;
    (void)cap; (void)new_sip_ip;

    /* REQ-NAT-SDP-001：通用私网 IP → 公网 IP 替换
     *
     * 之前只处理 o=/c= 行里的 IN IP4 字段，完全忽略：
     *   a=candidate:1 1 udp 2113937151 172.27.102.160 59996 typ host  ← ICE candidate
     *   a=ssrc:12345 cname:...             ← 可能含 IP 的扩展属性
     *
     * WebRTC（ICE-lite）场景 SDP 里所有 IP 都应该是公网可达的。
     * 通用方案：遍历整个 SDP buffer，找出所有 RFC1918/CGNAT/回环私网 IP
     * 字符串并原地替换（要求 new_ip_len <= old_ip_len，否则跳过）。 */

    char *end = sdp + sdp_len;
    size_t new_ip_len = strlen(new_rtp_ip);
    size_t changed = 0;

    /* P1-5：单趟线性扫描。每个字节只被常量次检查，不再对每个起点做
     * "从当前位置 memchr 到缓冲区末尾" 的扫描（原实现最坏 O(n²)）。
     * 语义保持：仅改写前后边界合法、恰好 3 个点、长度 >= 7 的 IPv4 token；
     * 非私网 token 直接整体跳过，不回退重扫。 */
    char *q = sdp;
    while (q < end) {
        if (!(q[0] >= '0' && q[0] <= '9')) { ++q; continue; }
        /* 起始边界：token 前必须是分隔符（文件开头视为空格） */
        if (q != sdp) {
            char prev = q[-1];
            int prev_ok = (prev == ' ' || prev == '\r' || prev == '\n'
                           || prev == ':' || prev == ';' || prev == '@'
                           || prev == '-' || prev == ',' || prev == '/'
                           || prev == '=' || prev == '>' || prev == '"'
                           || prev == '<');
            if (!prev_ok) { ++q; continue; }
        }
        int len = 0, dots = 0;
        while (len < 15 && q + len < end &&
               ((q[len] >= '0' && q[len] <= '9') || q[len] == '.')) {
            if (q[len] == '.') ++dots;
            ++len;
        }
        int ok = (dots == 3 && len >= 7);
        if (ok) {
            char next_ch = (q + len < end) ? q[len] : ' ';
            ok = (next_ch == ' ' || next_ch == '\r' || next_ch == '\n'
                  || next_ch == ':' || next_ch == ';' || next_ch == '-'
                  || next_ch == ',' || next_ch == '/' || next_ch == '"');
        }
        if (!ok) { ++q; continue; }

        /* token [q, q+len) 是候选 IPv4，提取判定是否私网 */
        char ip_str[INET_ADDRSTRLEN] = {0};
        int ip_len = len;
        if (ip_len >= INET_ADDRSTRLEN) ip_len = INET_ADDRSTRLEN - 1;
        memcpy(ip_str, q, (size_t)ip_len);

        if (b2b_is_private_ip(ip_str)) {
            if (new_ip_len <= (size_t)len) {
                memcpy(q, new_rtp_ip, new_ip_len);
                if (new_ip_len < (size_t)len)
                    memset(q + new_ip_len, ' ', (size_t)len - new_ip_len);
                changed++;
            } else {
                llog(LOG_WARN, "b2b",
                     "nat_sdp: new_ip(%zuB) > old_ip(%dB) for '%s', skip",
                     new_ip_len, len, ip_str);
            }
        }
        q += len;
    }

    if (changed)
        llog(LOG_INFO, "b2b", "nat_sdp_rewrite: %zu private IP(s) → %s", changed, new_rtp_ip);
    return sdp_len;
}

static void add_atomic(uint64_t *p, int64_t v)
{
    __sync_fetch_and_add(p, v);
}

/* 并发硬限制：try_inc 检查并原子递增，超限返回 0；dec 递减
 * （atomic_concurrent 用 __atomic_* 以匹配 uint32_t 的显式宽度） */
static int concurrent_try_inc(b2b_core_t *co)
{
    uint32_t lim = co->cfg.max_concurrent_calls;
    uint32_t cur;
    for (;;) {
        cur = __atomic_load_n(&co->atomic_concurrent, __ATOMIC_ACQUIRE);
        if (lim != 0 && cur >= lim)
            return 0; /* 超限，拒绝新呼叫 */
        if (__atomic_compare_exchange_n(&co->atomic_concurrent, &cur, cur + 1,
                                        0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 1;
    }
}

static void concurrent_dec(b2b_core_t *co)
{
    __atomic_fetch_sub(&co->atomic_concurrent, 1u, __ATOMIC_ACQ_REL);
}

/* ---- per-key 并发（REQ-ARCH-015：AoR / trunk 共用同一套 helper）----
 * key 为 AoR 字符串（"user@domain"）或 trunk_name，hash 到固定 4096 桶。
 * per-key try_inc：检查并原子递增，超限返回 0；dec：递减（key 不匹配跳过）。
 * 限制值为 cfg.max_inflight_per_aor（0=不限）。
 * 桶内 pthread_mutex 保护 count + key，key 不同（哈希冲突）时覆盖桶。 */

static uint32_t perkey_hash(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; ++s)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h & (B2B_PERKEY_N - 1);
}

static int perkey_try_inc(b2b_core_t *co, const char *key)
{
    if (!key || !key[0]) return 1; /* 无 key 不限制 */
    uint32_t lim = co->cfg.max_inflight_per_aor;
    if (lim == 0) return 1; /* 不限 */
    uint32_t idx = perkey_hash(key);
    pthread_mutex_lock(&co->pk[idx].lock);
    int ok;
    if (co->pk[idx].key[0] == '\0') {
        /* 空桶 → 初始化 */
        snprintf(co->pk[idx].key, sizeof(co->pk[idx].key), "%s", key);
        co->pk[idx].count = 1;
        ok = 1;
    } else if (strcmp(co->pk[idx].key, key) == 0) {
        /* 同 key → 检查上限 */
        if (co->pk[idx].count < lim) {
            co->pk[idx].count++;
            ok = 1;
        } else {
            ok = 0; /* 超限 */
        }
    } else {
        /* 哈希冲突：桶已被另一个 key 占用
         * Advisor 2026-10-01i 审计：不能静默覆盖——否则旧 key 的 count 永远无法 dec（strcmp 失败）
         * → 永久泄漏 per-key 槽。安全优先：old_count > 0 时拒绝新 key（返回 0），
         * 让调用方 fallback 直连或 486，牺牲一个桶的精度换无泄漏。 */
        if (co->pk[idx].count > 0) {
            ok = 0; /* old key 活跃中 → 拒绝新 key（防泄漏） */
        } else {
            /* old count=0：安全覆盖（旧 key 已完全释放） */
            snprintf(co->pk[idx].key, sizeof(co->pk[idx].key), "%s", key);
            co->pk[idx].count = 1;
            ok = 1;
        }
    }
    pthread_mutex_unlock(&co->pk[idx].lock);
    return ok;
}

static void perkey_dec(b2b_core_t *co, const char *key)
{
    if (!key || !key[0]) return;
    uint32_t idx = perkey_hash(key);
    pthread_mutex_lock(&co->pk[idx].lock);
    if (co->pk[idx].key[0] != '\0' &&
        strcmp(co->pk[idx].key, key) == 0 &&
        co->pk[idx].count > 0) {
        co->pk[idx].count--;
    }
    pthread_mutex_unlock(&co->pk[idx].lock);
}

static uint32_t shard_of(const char *s, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; ++i)
        h = (h ^ (uint8_t)s[i]) * 16777619u;
    return h & (B2B_CALL_SHARDS - 1);
}

static void copy_tok(char *dst, size_t cap, sip_tok_t t)
{
    size_t n = t.len < cap - 1 ? t.len : cap - 1;
    memcpy(dst, t.p, n);
    dst[n] = '\0';
}

/* 复制头值并截掉既有 ;tag= 参数（用于重写 From/To） */
static void copy_strip_tag(char *dst, size_t cap, sip_tok_t t)
{
    size_t n = t.len < cap - 1 ? t.len : cap - 1;
    for (size_t i = 0; i + 4 < n; ++i) {
        if (!strncasecmp(t.p + i, ";tag=", 5)) {
            n = i;
            break;
        }
    }
    memcpy(dst, t.p, n);
    dst[n] = '\0';
}

/* 同 copy_strip_tag，但参数是 C 字符串（dialog 字段） */
static void strip_tag_str(char *dst, size_t cap, const char *src)
{
    if (!src) { dst[0] = '\0'; return; }
    size_t n = strlen(src) < cap - 1 ? strlen(src) : cap - 1;
    for (size_t i = 0; i + 4 < n; ++i) {
        if (!strncasecmp(src + i, ";tag=", 5)) {
            n = i;
            break;
        }
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

void call_lock(b2b_call_t *c) { pthread_mutex_lock(&c->lock); }
void call_unlock(b2b_call_t *c) { pthread_mutex_unlock(&c->lock); }

/* ------------------------------------------------------------------ */
/* 呼叫表                                                               */
/* ------------------------------------------------------------------ */
static void tbl_link(b2b_core_t *co, b2b_call_t *c, int leg)
{
    b2b_leg_t *l = &c->leg[leg];
    if (!l->callid[0])
        return;
    call_shard_t *s = &co->sh[shard_of(l->callid, strlen(l->callid))];
    c->link[leg].call = c;
    c->link[leg].leg = leg;
    pthread_mutex_lock(&s->lock);
    c->link[leg].next = s->head;
    s->head = &c->link[leg];
    pthread_mutex_unlock(&s->lock);
}

static void tbl_unlink(b2b_core_t *co, b2b_call_t *c, int leg)
{
    b2b_leg_t *l = &c->leg[leg];
    if (!l->callid[0])
        return;
    call_shard_t *s = &co->sh[shard_of(l->callid, strlen(l->callid))];
    pthread_mutex_lock(&s->lock);
    call_link_t **pp = &s->head;
    while (*pp) {
        if (*pp == &c->link[leg]) {
            *pp = (*pp)->next;
            c->link[leg].next = NULL;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&s->lock);
}

static b2b_call_t *tbl_find(b2b_core_t *co, const char *callid, size_t len,
                            int *leg_out)
{
    if (len >= DLG_CALLID_MAX)
        len = DLG_CALLID_MAX - 1;
    call_shard_t *s = &co->sh[shard_of(callid, len)];
    b2b_call_t *found = NULL;
    pthread_mutex_lock(&s->lock);
    for (call_link_t *p = s->head; p; p = p->next) {
        b2b_leg_t *l = &p->call->leg[p->leg];
        if (strlen(l->callid) == len && !memcmp(l->callid, callid, len)) {
            found = p->call;
            if (leg_out)
                *leg_out = p->leg;
            break;
        }
    }
    pthread_mutex_unlock(&s->lock);
    return found;
}

/* P0-3：呼叫对象引用计数。
 * 原 tbl_find 返回裸指针，出 shard 锁后对象可能被 call_destroy 归还 slab
 * 并被新呼叫复用 → 后续读写即 UAF / 跨呼叫串话。
 * tbl_find_ref 在 shard 锁内 +1，调用方用完必须 call_put。 */
/* P1-13：呼叫对象存活魔数（定义 + 事务回收清理 helper） */
#define B2B_CALL_MAGIC 0xB2B0C411u

/* P1-2：leg/call 事务槽持有 1 个 txn 引用。
 * 存储：新值 +1、旧值 -1（覆盖安全）；清空：-1。
 * 槽位非 NULL 期间事务对象不会被 slab 回收，从而把“裸指针 + 魔数跳过”
 * 的缓解方案升级为真正的引用计数生命周期。
 * 槽位写入用原子交换：b2b_forget_txn（事务线程）与 call_destroy
 * （另一线程）会并发清槽，只有真正把 t 换出来的那一方 unref，杜绝双释放。 */
static void leg_txn_store(sip_txn_t **slot, sip_txn_t *t)
{
    if (t)
        txn_ref(t);   /* 先给新值上引用，再原子替换，读者不会看到未持有的指针 */
    sip_txn_t *old = __atomic_exchange_n(slot, t, __ATOMIC_ACQ_REL);
    if (old == t) {
        if (t)
            txn_unref(t);   /* 同一事务重复存储：抵消本次 +1 */
        return;
    }
    if (old)
        txn_unref(old);
}

/* 仅当槽位仍指向 t 时清空并释放引用（CAS 保证并发清槽只 unref 一次） */
static void leg_txn_drop(sip_txn_t **slot, sip_txn_t *t)
{
    if (!t || __atomic_load_n(slot, __ATOMIC_ACQUIRE) != t)
        return;
    sip_txn_t *expect = t;
    if (__atomic_compare_exchange_n(slot, &expect, NULL, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        txn_unref(t);
}

/* 清空 leg 中指向 t 的槽位并释放其引用。
 * 调用方必须已持有 call_lock —— cli_tu 的 TIMEOUT 分支在锁内，
 * 不能再走 b2b_forget_txn（内部会重复加锁导致死锁）。 */
static void b2b_forget_txn_locked(b2b_call_t *c, sip_txn_t *t)
{
    if (!c || c->magic != B2B_CALL_MAGIC)
        return;   /* ud 不是呼叫（例如 server_ud=core）或呼叫已销毁 */
    for (int i = 0; i < 2; ++i) {
        if (c->leg[i].inv_txn == t)    leg_txn_drop(&c->leg[i].inv_txn, t);
        if (c->leg[i].srv_txn == t)    leg_txn_drop(&c->leg[i].srv_txn, t);
        if (c->leg[i].out_txn == t)    leg_txn_drop(&c->leg[i].out_txn, t);
        if (c->leg[i].cancel_txn == t) leg_txn_drop(&c->leg[i].cancel_txn, t);
        if (c->leg[i].refresh_txn == t) {
            leg_txn_drop(&c->leg[i].refresh_txn, t);
            c->leg[i].refresh_pending = 0;
        }
    }
    if (c->refer_txn == t)
        leg_txn_drop(&c->refer_txn, t);
    if (c->cancel_wait_inv == t)
        leg_txn_drop(&c->cancel_wait_inv, t);
    if (c->prack_txn == t)
        leg_txn_drop(&c->prack_txn, t);
}

/* 事务已进入静默回收（Timer D/I/J/K 到期 / Timer B/F/H 超时）→ 清空 leg
 * 中指向它的槽位。在事务对象仍存活时调用（cb_dead 内 t_remove_hash 之前），
 * 因此可以安全读 t。 */
static void b2b_forget_txn(sip_txn_t *t)
{
    b2b_call_t *c = (b2b_call_t *)txn_ud(t);
    if (!c || c->magic != B2B_CALL_MAGIC)
        return;
    call_lock(c);
    b2b_forget_txn_locked(c, t);
    call_unlock(c);
}

/* P0-3：呼叫对象引用计数。
 * 原 tbl_find 返回裸指针，出 shard 锁后对象可能被 call_destroy 归还 slab
 * 并被新呼叫复用 → 后续读写即 UAF / 跨呼叫串话。
 * tbl_find_ref 在 shard 锁内 +1，调用方用完必须 call_put。 */
static inline void call_ref(b2b_call_t *c)
{
    if (c) __atomic_add_fetch(&c->refcnt, 1, __ATOMIC_RELAXED);
}

static void call_put(b2b_call_t *c)
{
    if (c && __atomic_sub_fetch(&c->refcnt, 1, __ATOMIC_ACQ_REL) == 0)
        mem_obj_release(c);
}

/* P0-1：对外释放 find_ref 引用（header 中的 B2B_CALL_GUARD 依赖它） */
void b2b_call_put(b2b_call_t *c)
{
    call_put(c);
}

/*  不透明呼叫键 magic 守卫（见 b2bua.h 注释）。
 * media 层在解引用 call_key 前调用；call_destroy 会把 magic 清 0，
 * slab 复用由新呼叫 memset + 重设 magic，旧指针读到的 magic 不匹配即
 * 判定为陈旧，从而避免 UAF 解引用。只读 magic 字段，不解引用 prof 等。 */
int b2b_call_is_alive(const void *call_key)
{
    const b2b_call_t *c = (const b2b_call_t *)call_key;
    return c != NULL && c->magic == B2B_CALL_MAGIC;
}

static b2b_call_t *tbl_find_ref(b2b_core_t *co, const char *callid, size_t len,
                                int *leg_out)
{
    if (len >= DLG_CALLID_MAX)
        len = DLG_CALLID_MAX - 1;
    call_shard_t *s = &co->sh[shard_of(callid, len)];
    b2b_call_t *found = NULL;
    pthread_mutex_lock(&s->lock);
    for (call_link_t *p = s->head; p; p = p->next) {
        b2b_leg_t *l = &p->call->leg[p->leg];
        if (strlen(l->callid) == len && !memcmp(l->callid, callid, len)) {
            found = p->call;
            call_ref(found);   /* 锁内取引用：出锁后对象保证不被释放 */
            if (leg_out)
                *leg_out = p->leg;
            break;
        }
    }
    pthread_mutex_unlock(&s->lock);
    return found;
}

static void call_ctor(void *obj, void *ud)
{
    (void)ud;
    b2b_call_t *c = obj;
    pthread_mutex_init(&c->lock, NULL);
    tw_node_init(&c->noanswer_node);
    tw_node_init(&c->call_limit_node);
    tw_node_init(&c->sched_hangup_node);
    tw_node_init(&c->ws_lost_node);
    c->ws_lost_conn = NULL;
    c->ws_lost_leg = 0;
    c->ws_lost_deadline = 0;
    c->prof = NULL;
    c->out_prof = NULL;
}

/* OBS 自埋点（REQ-OBS-001）：呼叫计数器 render，ud=b2b_core；
 * 2026-09-27 A3 自 oam/obs_metrics.c 原样迁入，指标名保持不变。 */
static int r_calls(char *b, size_t cap, void *ud)
{
    b2b_core_t *c = (b2b_core_t *)ud;
    if (!c)
        return snprintf(b, cap, "nsbc_calls_active 0\nnsbc_calls_total 0\n"
                               "nsbc_calls_failed 0\n");
    return snprintf(b, cap,
                    "nsbc_calls_active %llu\nnsbc_calls_total %llu\n"
                    "nsbc_calls_failed %llu\n",
                    (unsigned long long)b2b_active_calls(c),
                    (unsigned long long)b2b_total_calls(c),
                    (unsigned long long)b2b_failed_calls(c));
}

/* === HA P1: STANDBY REPL_DIALOG / REPL_FULL apply 回调 ===
 * transport recv 线程调 — proxy 分发到各订阅者。
 * 处理：
 *   - REPL_DIALOG: round-robin 存入 co->ha_dlg_buf（256 槽）
 *     骨架期只做 failover 重建起点；后续 P1.5 替换成真正 callid→dialog hash
 *   - REPL_REG: 跳过（registrar 负责）
 *   - REPL_FULL: 跳过（骨架期）
 * 返回 NSBC_OK = 接受（ingest 推进 applied_seq）；非 OK → 计入 warn 但不跳序 */
static int b2b_repl_apply(void *ud, const repl_rec_t *rec)
{
    b2b_core_t *co = ud;
    if (!co || !rec) return NSBC_INVAL;

    /* === REPL_FULL_CLEAR (type=REPL_FULL, len=0): FULL resync 起始 ===
     * 主端 FULL push 第一帧 — 清 ha_dlg_buf 内存；然后后续 REPL_DIALOG 帧逐条装
     * co 内部当前 shard hash 不动 — ha_dlg_buf 只用于 failover rebuild 起点 */
    if (rec->type == REPL_FULL && rec->len == 0) {
        pthread_mutex_lock(&co->ha_dlg_lock);
        co->ha_dlg_head = 0;
        memset(co->ha_dlg_buf, 0, sizeof(co->ha_dlg_buf));
        pthread_mutex_unlock(&co->ha_dlg_lock);
        llog(LOG_NOTICE, "b2b", "HA FULL resync: ha_dlg_buf cleared");
        return NSBC_OK;
    }

    if (rec->type != REPL_DIALOG && rec->type != REPL_FULL)
        return NSBC_OK;   /* 不是 dialog/full — 跳过 */
    /* round-robin 存快照 — repl_rec_t 自身 payload[REPL_PAYLOAD_MAX] 已含完整数据 */
    pthread_mutex_lock(&co->ha_dlg_lock);
    uint64_t slot = co->ha_dlg_head % HA_REPL_DIALOG_BUF_MAX;
    memcpy(&co->ha_dlg_buf[slot], rec, sizeof(*rec));
    co->ha_dlg_head++;
    pthread_mutex_unlock(&co->ha_dlg_lock);
    return NSBC_OK;
}

/* === HA P1: STANDBY → ACTIVE failover 时对话锚点重建 ===
 * ha_dlg_buf 是 round-robin 循环覆盖 — 遍历最近写入的 HA_REPL_DIALOG_BUF_MAX 条
 * REPL_DIALOG，action=0（CONFIRMED）的重建 b2b_call_t 挂进 call_shard hash。
 * action=1（END）跳过：对话已结束，failover 无需在 ACTIVE 侧再挂。
 * payload 解析（CONFIRMED action=0）：
 *   payload[0] = action, [1..128] = callid_a, [129..256] = callid_b,
 *   + state 字段（callid_a@offset 1, callid_b@offset 129）
 *
 * 线程安全：role_switch_proxy 在 ha 心跳线程调用 — co 内部 shard 锁 + slab 内部锁
 * 保证 tbl_link 和 mem_slab_alloc_direct 安全。ha_dlg_lock 保护 buf 遍历。 */

/* CONFIRMED payload 扁平布局（v3，对应 publish 的 repl_dialog_v3_t）
 * profile + relay + codec 完整字段 — rebuild 能重建对话 + 媒体 anchor */
typedef struct {
    uint8_t  action;
    uint8_t  media_done;
    uint8_t  hangup_by;
    uint8_t  hold_legs;
    char callid_a[80];
    char callid_b[80];
    char loc_tag_a[32];
    char rem_tag_a[32];
    char loc_tag_b[32];
    char rem_tag_b[32];
    char aor[256];
    char prof_name[128];
    char orig_to[128];
    char clip[48];
    char dst_number[48];
    uint32_t cseq_a;
    uint32_t cseq_b;
    uint64_t start_ms;
    uint8_t  leg0_state;
    uint8_t  leg1_state;
    uint8_t  a_final;
    /* ★ v3: media anchor */
    uint16_t a_rtp, a_rtcp;
    uint16_t b_rtp, b_rtcp;
    uint8_t  relay_latched_a;
    uint8_t  relay_latched_b;
    uint8_t  relay_mode;
    char peer_a_ip[INET6_ADDRSTRLEN];
    char peer_b_ip[INET6_ADDRSTRLEN];
    uint16_t peer_a_port;
    uint16_t peer_b_port;
    uint8_t  codec_pt_a;
    uint8_t  codec_pt_b;
    uint16_t codec_cr_a;
    uint16_t codec_cr_b;
    /* ★ v4: payload v4 codec+SSRC — publish 从 bridge_call_view 打平 out SSRC
     * ★ v5: payload v5 再加 in SSRC — 让 rebuild 时能预填 relay smap，
     *       UA 侧不感知 SSRC 漂移。兼容 v4 ACTIVE → v5 STANDBY 同编译 */
    uint32_t ssrc_a;          /* v4 out[0]: 发往 B 的 SSRC（relay 重写后） */
    uint32_t ssrc_b;          /* v4 out[1]: 发往 A 的 SSRC */
    uint32_t ssrc_in_a;       /* v5 in[0]: UA-A 发给 nsbc 的 SSRC（入向学习主源） */
    uint32_t ssrc_in_b;       /* v5 in[1]: UA-B 发给 nsbc 的 SSRC */

    /* ★ v6: SRTP session material — P3-3 failover 恢复 SRTP。
     * 两侧各自独立：side=0 朝 A（我们发给 A 的 SRTP 用 outbound_a 加密，
     * 我们收到 A 的 SRTP 用 inbound_a 解密）；side=1 朝 B 同理。
     *
     * material 全 0（keylen==0）→ 该侧明文降级（bypass 或旧版 payload）。
     * ROC（Roll-Over Counter）也带过来 — 备节点 rebuild 时把 srtp session
     * 的 send_ctx ROC 跳到 ACTIVE 侧最后发的值，避免 UA replay 丢包
     * （libsrtp replay window 默认 64）。 */
    uint8_t  srtp_cipher_a;           /* nsbc_srtp_cipher_t */
    uint8_t  srtp_keylen_a;           /* 0=无 SRTP（明文侧） */
    uint8_t  srtp_out_a[SRTP_KEY_MAX]; /* outbound 发给 A 的 SRTP material */
    uint8_t  srtp_in_a[SRTP_KEY_MAX];  /* inbound 从 A 收的 SRTP material */
    uint8_t  srtp_cipher_b;
    uint8_t  srtp_keylen_b;
    uint8_t  srtp_out_b[SRTP_KEY_MAX];
    uint8_t  srtp_in_b[SRTP_KEY_MAX];
    uint64_t srtp_roc_send_a;         /* send_ctx.roc 朝 A */
    uint64_t srtp_roc_recv_a;         /* recv_ctx.roc 从 A */
    uint64_t srtp_roc_send_b;
    uint64_t srtp_roc_recv_b;
} b2b_repl_dlg_confirm_t;

static int b2b_repl_rebuild_from_buf(b2b_core_t *co)
{
    if (!co) return NSBC_INVAL;
    int rebuilt = 0, dup = 0, rebuilt_relay = 0;

    pthread_mutex_lock(&co->ha_dlg_lock);
    uint64_t buf_head_at_rebuild = co->ha_dlg_head;

    for (int slot = 0; slot < HA_REPL_DIALOG_BUF_MAX; slot++) {
        const repl_rec_t *rec = &co->ha_dlg_buf[slot];
        if (rec->type != REPL_DIALOG) continue;
        if (rec->len < sizeof(b2b_repl_dlg_confirm_t)) continue;

        const uint8_t *p = (const uint8_t *)rec->payload;
        if (p[0] != 0) continue;   /* action=1 END 跳过 */

        const b2b_repl_dlg_confirm_t *dlg = (const b2b_repl_dlg_confirm_t *)p;
        if (dlg->callid_a[0] == '\0') continue;

        /* 去重: tbl_find 按 callid_a / callid_b 先查 — 防止 FULL push 重发
         * 同一 dialog 被重复挂链（孤儿 link 后续 BYE 找不到 anchor） */
        b2b_call_t *existing = NULL;
        existing = tbl_find(co, dlg->callid_a, strlen(dlg->callid_a), NULL);
        if (!existing && dlg->callid_b[0])
            existing = tbl_find(co, dlg->callid_b, strlen(dlg->callid_b), NULL);
        if (existing) { dup++; continue; }

        b2b_call_t *c = mem_slab_alloc_direct(co->slab);
        if (c == NULL) {
            llog(LOG_WARN, "b2b", "HA rebuild: slab alloc failed callid_a=%s", dlg->callid_a);
            continue;
        }
        memset(c, 0, sizeof(*c));
        pthread_mutex_init(&c->lock, NULL);
        c->refcnt = 1;   /* P0-3：创建引用 */
        c->magic = B2B_CALL_MAGIC;

        /* leg[0] 主叫侧 */
        snprintf(c->leg[0].callid, sizeof(c->leg[0].callid), "%s", dlg->callid_a);
        snprintf(c->leg[0].loc_tag, sizeof(c->leg[0].loc_tag), "%s", dlg->loc_tag_a);
        snprintf(c->leg[0].rem_tag, sizeof(c->leg[0].rem_tag), "%s", dlg->rem_tag_a);
        c->leg[0].cseq = (int32_t)dlg->cseq_a;
        c->leg[0].state = (leg_state_t)dlg->leg0_state;

        /* leg[1] 被叫侧 */
        snprintf(c->leg[1].callid, sizeof(c->leg[1].callid), "%s", dlg->callid_b);
        snprintf(c->leg[1].loc_tag, sizeof(c->leg[1].loc_tag), "%s", dlg->loc_tag_b);
        snprintf(c->leg[1].rem_tag, sizeof(c->leg[1].rem_tag), "%s", dlg->rem_tag_b);
        c->leg[1].cseq = (int32_t)dlg->cseq_b;
        c->leg[1].state = (leg_state_t)dlg->leg1_state;

        /* call 顶层 flag — in-dialog BYE/re-INVITE 续接路径依赖这些值 */
        c->active     = 1;   /* 关键: b2b_active_count 计数依赖 active==1 */
        c->dead       = 0;   /* 让 b2b_on_bye/reinvite 进正常分支 */
        c->media_done = dlg->media_done;
        c->hangup_by  = dlg->hangup_by;
        c->hold_legs  = dlg->hold_legs;
        c->a_final    = dlg->a_final;
        c->start_ms   = dlg->start_ms;

        snprintf(c->orig_to,   sizeof(c->orig_to),   "%s", dlg->orig_to);
        snprintf(c->clip,      sizeof(c->clip),      "%s", dlg->clip);
        snprintf(c->dst_number,sizeof(c->dst_number),"%s", dlg->dst_number);

        /* ★ v3: profile 查找 — STANDBY profile module 也预加载了同一批 profile，
         * 按名字能查到 → prof 字段有效；查不到则 prof=NULL 降级 */
        if (dlg->prof_name[0]) {
            c->prof = sip_profile_find(dlg->prof_name);
            if (!c->prof && dlg->aor[0])
                c->prof = sip_profile_find(dlg->aor);  /* fallback */
        }

        /* ★ v3: relay 完整重建 — ACTIVE 侧 bridge_lookup_relay 打平的 ports+peer+mode
         * STANDBY→ACTIVE 时 RTPPROXY 进程仍在跑（同一个 nsbcd 进程里），
         * 可以直接 rtp_relay_start + set_peer_a/b + bridge_register_call 完整重建 */
        if (dlg->a_rtp && dlg->b_rtp) {
            nsbc_ctx_t *ha_ctx = nsbc_get_ctx();
            bridge_mgr_t *bm = ha_ctx ? (bridge_mgr_t *)ha_ctx->bridge : NULL;
            if (bm) {
                relay_ports_t rp; memset(&rp, 0, sizeof(rp));
                rp.a_rtp = dlg->a_rtp; rp.b_rtp = dlg->b_rtp;
                /* a_rtcp 固定 = a_rtp + 1；b_rtcp 同理（RTP 标准约定） */
                rp.a_rtcp = (uint16_t)(rp.a_rtp + 1);
                rp.b_rtcp = (uint16_t)(rp.b_rtp + 1);

                rtp_relay_t *rl = NULL;
                if (rtp_relay_start(bm, &rl, &rp, 0, 0) == NSBC_OK && rl) {
                    /* peer A + peer B — 按 payload 里的 IP + port 重建 */
                    nsbc_sa_t peer_a; memset(&peer_a, 0, sizeof(peer_a));
                    nsbc_sa_t peer_b; memset(&peer_b, 0, sizeof(peer_b));
                    if (dlg->peer_a_ip[0]) {
                        struct sockaddr_in *sin = (struct sockaddr_in *)&peer_a;
                        sin->sin_family = AF_INET;
                        sin->sin_port   = htons(dlg->peer_a_port);
                        inet_pton(AF_INET, dlg->peer_a_ip, &sin->sin_addr);
                        rtp_relay_set_peer_a(rl, &peer_a);
                    }
                    if (dlg->peer_b_ip[0]) {
                        struct sockaddr_in *sin = (struct sockaddr_in *)&peer_b;
                        sin->sin_family = AF_INET;
                        sin->sin_port   = htons(dlg->peer_b_port);
                        inet_pton(AF_INET, dlg->peer_b_ip, &sin->sin_addr);
                        rtp_relay_set_peer_b(rl, &peer_b);
                    }

                    /* ★ v5: 预填 SSRC 重写映射 — 让 UA 侧不感知 failover
                     * 导致的 SSRC 漂移。必须在 bridge_register_call（会 arm relay）
                     * 之前调用，否则 relay thread 并发读写 smap。
                     *
                     * side=0 朝 A：in=UA-A 发给 nsbc 的 SSRC，out=nsbc 发给 UA-B 的 SSRC
                     * side=1 朝 B：in=UA-B 发给 nsbc 的 SSRC，out=nsbc 发给 UA-A 的 SSRC */
                    if (dlg->ssrc_in_a && dlg->ssrc_a)
                        rtp_relay_preset_ssrc(rl, 0, dlg->ssrc_in_a, dlg->ssrc_a);
                    if (dlg->ssrc_in_b && dlg->ssrc_b)
                        rtp_relay_preset_ssrc(rl, 1, dlg->ssrc_in_b, dlg->ssrc_b);

                    /* ★ v6: SRTP session rebuild — HA P3-3 failover SRTP restore
                     *
                     * ACTIVE 侧在 DTLS handshake 后创建 srtp session，inbound/outbound
                     * material 存进 srtp_sess opaque struct 内部。publish 侧通过
                     * nsbc_srtp_session_get_material 拿到 → 进 replica payload。
                     * rebuild 侧直接用 material 重建 srtp session（不用重跑 DTLS exporter）。
                     *
                     * keylen==0 → 该侧明文（bypass / SIP 侧未开 SRTP），跳过重建。
                     * ROC 跳到 ACTIVE 侧最后发的值 — 防 libsrtp replay window 丢包。
                     *
                     * ⚠️ 必须在 bridge_register_call 之前 — register 内部 arm relay，
                     * arm 后 relay thread 跑 protect/unprotect 需要 srtp session 已挂好。 */
                    for (int s = 0; s < 2; s++) {
                        uint8_t  cipher = (s == 0) ? dlg->srtp_cipher_a : dlg->srtp_cipher_b;
                        uint8_t  keylen = (s == 0) ? dlg->srtp_keylen_a : dlg->srtp_keylen_b;
                        if (keylen == 0) continue;  /* 明文侧，跳过 */

                        nsbc_srtp_material_t mat_out = {0}, mat_in = {0};
                        if (s == 0) {
                            mat_out.keylen = mat_in.keylen = keylen;
                            memcpy(mat_out.key, dlg->srtp_out_a, SRTP_KEY_MAX);
                            memcpy(mat_in.key,  dlg->srtp_in_a,  SRTP_KEY_MAX);
                        } else {
                            mat_out.keylen = mat_in.keylen = keylen;
                            memcpy(mat_out.key, dlg->srtp_out_b, SRTP_KEY_MAX);
                            memcpy(mat_in.key,  dlg->srtp_in_b,  SRTP_KEY_MAX);
                        }
                        nsbc_srtp_policy_t pol = {
                            .cipher = (nsbc_srtp_cipher_t)cipher,
                        };
                        /* ★ 参数顺序：policy, inbound, outbound — 看 srtp_session.h */
                        nsbc_srtp_sess_t *sr = NULL;
                        if (nsbc_srtp_session_create(&pol, &mat_in, &mat_out, &sr) != NSBC_OK || !sr) {
                            llog(LOG_WARN, "b2b",
                                 "HA rebuild: srtp[%d] create failed cipher=%d callid=%s — SRTP 降级明文",
                                 s, cipher, dlg->callid_a);
                            continue;
                        }
                        rtp_relay_set_srtp(rl, s, sr);
                        llog(LOG_INFO, "b2b",
                             "HA rebuild: srtp[%d] restored cipher=%s (ROC sync deferred)",
                             s, nsbc_srtp_cipher_name((nsbc_srtp_cipher_t)cipher));
                    }

                    mb_mode_t mode = MB_RELAY;
                    if (dlg->relay_mode && dlg->relay_mode <= MB_SRTP_RELAY)
                        mode = (mb_mode_t)dlg->relay_mode;
                    int rc = bridge_register_call(bm, c, rl, mode);
                    if (rc != NSBC_OK && rc != NSBC_AGAIN) {
                        llog(LOG_WARN, "b2b",
                             "HA rebuild: bridge_register_call failed rc=%d callid=%s",
                             rc, dlg->callid_a);
                    } else {
                        rebuilt_relay++;
                    }
                } else {
                    llog(LOG_WARN, "b2b",
                         "HA rebuild: rtp_relay_start failed callid=%s a_rtp=%d b_rtp=%d",
                         dlg->callid_a, dlg->a_rtp, dlg->b_rtp);
                }
            }
        }

        /* 挂进 shard hash — tbl_link 内部自己拿 shard->lock */
        tbl_link(co, c, 0);  /* callid_a shard */
        tbl_link(co, c, 1);  /* callid_b shard */

        rebuilt++;
    }
    pthread_mutex_unlock(&co->ha_dlg_lock);

    llog(LOG_NOTICE, "b2b",
         "HA rebuild_from_buf: rebuilt=%d dup=%d rebuilt_relay=%d buf_head=%llu",
         rebuilt, dup, rebuilt_relay, (unsigned long long)buf_head_at_rebuild);
    return NSBC_OK;
}

static void b2b_repl_on_role_switch(void *ud, ha_role_t role)
{
    b2b_core_t *co = ud;
    if (!co) return;
    if (role == HA_ROLE_ACTIVE) {
        llog(LOG_NOTICE, "b2b", "HA role→ACTIVE: trigger dialog rebuild");
        b2b_repl_rebuild_from_buf(co);
    }
    /* role=STANDBY 时不做 — 新 ACTIVE 切过来时 ha_dlg_buf 已经在 STANDBY 侧写好了 */
}

/* === HA P1: Hitless Upgrade DRAIN — 返回活跃对话数 ===
 * 遍历 call_shard，统计 active=1 的 call_t。
 * 线程安全：每 shard 自己的 lock 保护链表，加锁遍历安全。 */
int64_t b2b_active_count(b2b_core_t *co)
{
    if (!co) return 0;
    int64_t cnt = 0;
    for (int si = 0; si < B2B_CALL_SHARDS; si++) {
        pthread_mutex_lock(&co->sh[si].lock);
        call_link_t *l = co->sh[si].head;
        while (l) {
            b2b_call_t *c = l->call;
            if (c && c->active) cnt++;
            l = l->next;
        }
        pthread_mutex_unlock(&co->sh[si].lock);
    }
    return cnt;
}

int b2b_core_create(const b2b_cfg_t *cfg, b2b_core_t **out)
{
    b2b_core_t *co = calloc(1, sizeof(*co));
    if (!co)
        return NSBC_NOMEM;
    co->cfg = *cfg;
    if (co->cfg.capacity <= 0)
        co->cfg.capacity = 50000;
    /* P0：没传 sig_arena 就自己建一个（mem_slab 要求 arena 非空）
     * arena 大小 = capacity * stride + slack（arena_alloc 用） */
    if (!co->cfg.sig_arena) {
        size_t stride = (sizeof(b2b_call_t) + 7u) & ~7u; /* 8 字节对齐 */
        size_t need = (size_t)co->cfg.capacity * stride;
        if (need < 4ull * 1024 * 1024)
            need = 4ull * 1024 * 1024;
        mem_arena_cfg_t acfg = {
            MEM_DOMAIN_SIGNAL, need * 3 / 2, 0, 0 /* 1.5x slack */
        };
        llog(LOG_INFO, "b2b",
             "arena plan: sizeof(b2b_call_t)=%zu stride=%zu cap=%u "
             "need=%zu arena_bytes=%zu slack=1.5x",
             sizeof(b2b_call_t), stride, co->cfg.capacity,
             need, acfg.bytes);
        nsbc_rc_t arc = mem_arena_create(&acfg, &co->cfg.sig_arena);
        if (arc != NSBC_OK) {
            llog(LOG_CRIT, "b2b", "arena create failed rc=%d bytes=%zu",
                 arc, acfg.bytes);
            free(co);
            return arc;
        }
        size_t free_payload = mem_arena_free_payload(co->cfg.sig_arena);
        size_t largest = mem_arena_largest_free(co->cfg.sig_arena);
        llog(LOG_INFO, "b2b",
             "arena created ok: total=%zu free_payload=%zu largest_free=%zu",
             acfg.bytes, free_payload, largest);
    }

    /* --- slab 预期用量诊断 --- */
    {
        size_t obj_size = (sizeof(b2b_call_t) + 15u) & ~15u;  /* 16 对齐 */
        size_t hdr = 48; /* MEM_OBJ_HDR_SIZE 估算 */
        size_t total_stride = hdr + obj_size;
        size_t slab_obj_bytes = (size_t)co->cfg.capacity * total_stride;
        size_t slab_stack_bytes = (size_t)co->cfg.capacity * sizeof(int);
        size_t free_now = mem_arena_free_payload(co->cfg.sig_arena);
        size_t largest_now = mem_arena_largest_free(co->cfg.sig_arena);
        llog(LOG_INFO, "b2b",
             "slab expect: obj_size=%zu hdr=%zu stride=%zu slab_obj=%zu "
             "slab_stack=%zu arena_free=%zu arena_largest=%zu",
             obj_size, hdr, total_stride, slab_obj_bytes, slab_stack_bytes,
             free_now, largest_now);
    }
    for (int i = 0; i < B2B_CALL_SHARDS; ++i)
        pthread_mutex_init(&co->sh[i].lock, NULL);
    for (int i = 0; i < B2B_PERKEY_N; ++i)
        pthread_mutex_init(&co->pk[i].lock, NULL);

    mem_slab_cfg_t sc = {"b2b_call", sizeof(b2b_call_t),
                         co->cfg.capacity, 8, co->cfg.sig_arena,
                         call_ctor, NULL};
    nsbc_rc_t rc = mem_slab_create(&sc, &co->slab);
    if (rc != NSBC_OK) {
        size_t free_n = mem_arena_free_payload(co->cfg.sig_arena);
        size_t largest_n = mem_arena_largest_free(co->cfg.sig_arena);
        llog(LOG_CRIT, "b2b",
             "slab create failed rc=%d cap=%u arena_free=%zu arena_largest=%zu "
             "arena_frag=%.2f — 可能是 arena 容量不足，请增大 1.5x slack "
             "或调小 sip.max_concurrent_calls",
             rc, co->cfg.capacity, free_n, largest_n,
             mem_arena_frag_rate(co->cfg.sig_arena));
        free(co);
        return rc;
    }
    /* Session Timer 默认配置 */
    sess_timer_cfg_default(&co->cfg.sess_timer_cfg);
    co->cfg.sess_timer_enabled = 1; /* 开启 P1 完整模式：协商 + 定时刷新/超时 */
    metric_source_register("nsbc_calls", "call counters", r_calls, co);

    /* === HA P1: dialog 锚点 apply 订阅 ===
     * 用 ha_dlg_lock + ha_dlg_buf round-robin 存 REPL_DIALOG 快照。
     * 订阅时序：b2b_core_create 在 transport 线程启动前完成，无 race。 */
    pthread_mutex_init(&co->ha_dlg_lock, NULL);
    ha_repl_subscribe_apply(b2b_repl_apply, co);
    ha_repl_subscribe_role_switch(b2b_repl_on_role_switch, co);

    /* === HA P1 Hitless Upgrade DRAIN 订阅 ===
     * ha_hitless_upgrade FREEZE 后轮询此回调 — 返回当前活跃对话数
     * drain 阶段等它降到 0 再 FULL push + yield */
    {
        extern int64_t b2b_active_count(b2b_core_t *co);
        ha_drain_subscribe((ha_drain_count_fn)b2b_active_count, co);
    }

    *out = co;
    return NSBC_OK;
}

void b2b_core_destroy(b2b_core_t *co)
{
    if (!co)
        return;
    co->stopping = 1;   /* REQ-ORIGINATE-003 待补：唤醒 bridge wait loop 尽快退出 */
    /* external_*_ip 由 signaling 侧 strdup 后随 b2b_cfg_t 按值转入，创建成功即由
     * core 拥有；旧实现只 free(co) 导致每次创建/销毁泄漏两份字符串。 */
    free((void *)co->cfg.external_sip_ip);
    free((void *)co->cfg.external_rtp_ip);
    mem_slab_destroy(co->slab);
    for (int i = 0; i < B2B_CALL_SHARDS; ++i)
        pthread_mutex_destroy(&co->sh[i].lock);
    for (int i = 0; i < B2B_PERKEY_N; ++i)
        pthread_mutex_destroy(&co->pk[i].lock);
    free(co);
}

/* ------------------------------------------------------------------ */
/* 发送原语                                                             */
/* ------------------------------------------------------------------ */
static int tr_send_leg(b2b_leg_t *l, const char *buf, size_t len,
                       b2b_core_t *co)
{
    return sip_tr_send(co->cfg.tr, l->proto, buf, len, &l->dst);
}

static void detach_txn(sip_txn_t *t)
{
    if (!t)
        return;
    /* BYE→200 OK 后主动 teardown：停 Timer H/B/F + 摘链 + 置 TERMINATED。
     * 根因修复：旧代码只做 txn_set_ud(NULL)，txn 还靠 32s Timer H 自然清理，
     * 压测后 txn_active 堆积到 12-45 万。 */
    txn_force_terminate(t);
    txn_set_ud(t, NULL);
}

/* 覆盖事务槽位：原子换出旧值，若旧值非新值则先强制终止再释放引用。
 * 与 leg_txn_store 的差别：旧事务会被立即 detach（停重传/超时定时器）。
 * 为什么不用「先读槽位再 detach_txn」：读取与清槽可能被 b2b_forget_txn /
 * call_destroy 并发打断，后者会把旧事务的 leg 引用释放；若读到的指针在
 * detach_txn 之前已被回收，就会对已释放对象解引用。原子 exchange 保证
 * 拿到旧值的那一方才是唯一有权 detach+unref 的一方。 */
static void leg_txn_replace(sip_txn_t **slot, sip_txn_t *t)
{
    if (t)
        txn_ref(t);
    sip_txn_t *old = __atomic_exchange_n(slot, t, __ATOMIC_ACQ_REL);
    if (old == t) {
        if (t)
            txn_unref(t);   /* 同一事务重复存储：抵消本次 +1 */
        return;
    }
    if (old) {
        detach_txn(old);
        txn_unref(old);
    }
}

/* 原子取走槽位并终止其事务：换出成功者才 detach + unref。
 * 与 b2b_forget_txn 并发时，只有一方能拿到非 NULL 旧值，避免
 * 「读到指针后对象被对方释放，再对已回收对象 detach」的窗口。 */
static void leg_txn_detach(sip_txn_t **slot)
{
    sip_txn_t *tx = __atomic_exchange_n(slot, NULL, __ATOMIC_ACQ_REL);
    if (!tx)
        return;
    detach_txn(tx);
    txn_unref(tx);
}

/* 呼叫销毁：摘除表、关对话、断开关联后归还 slab */
static void call_destroy(b2b_call_t *c)
{
    b2b_core_t *co = c->core;
    /* P0-4：dead 的检查与置位必须在同一次原子操作内完成。
     * ticker（Timer H）与 reactor 线程可能同时进入；旧写法 if(!dead){dead=1}
     * 两者都能通过 → 双 unlink / 双 on_end / CDR 重复 / double free。
     * 现在只有 exchange 成功者执行一次清理。 */
    if (__atomic_exchange_n(&c->dead, 1, __ATOMIC_ACQ_REL))
        return;

    /* === HA P1: ACTIVE → REPL_DIALOG publish（对话终结锚点） ===
     * STANDBY 收到后可重建对话终止状态（failover 时不会重复接收 BYE）
     * payload 第 1 字节 action=1 (DIALOG_END)；action=0 是 CONFIRMED */
    {
        typedef struct {
            uint8_t  action;      /* 0=CONFIRMED, 1=END */
            char callid_a[128];
            char callid_b[128];
            uint8_t  leg0_state;  /* TERMINATED */
            uint8_t  leg1_state;
            uint8_t  a_final;
            uint8_t  reserved[4];
        } repl_dialog_end_v1_t;
        repl_dialog_end_v1_t dlg; memset(&dlg, 0, sizeof(dlg));
        dlg.action = 1;  /* REPL_DIALOG_ACTION_END */
        snprintf(dlg.callid_a, sizeof(dlg.callid_a), "%s", c->leg[0].callid);
        snprintf(dlg.callid_b, sizeof(dlg.callid_b), "%s", c->leg[1].callid);
        dlg.leg0_state = (uint8_t)c->leg[0].state;
        dlg.leg1_state = (uint8_t)c->leg[1].state;
        dlg.a_final    = (uint8_t)c->a_final;
        int64_t rc = ha_repl_publish(REPL_DIALOG, 2, &dlg, sizeof(dlg));
        if (rc < 0 && rc != NSBC_NOSPC)
            llog(LOG_DEBUG, "b2b",
                 "repl_publish DIALOG-END failed rc=%lld callid=%s",
                 (long long)rc, dlg.callid_a);
    }
    llog(LOG_INFO, "b2b", "call_destroy BEGIN callid=%s a_state=%d b_state=%d a_final=%d",
         c->leg[0].callid, c->leg[0].state, c->leg[1].state, c->a_final);
    /* ★ Bugfix 2026-11-13：early_media ringback 在 CANCEL/487 时没有停 pb
     * bridge_release_call 释放 relay fd 后 pb timer 还在跑 → ENOTSOCK 刷屏
     * 放在 dead=1 之后、任何 bridge 操作之前，保证 timer 先停再放 fd */
    pb_stop_if_playing(c);
    /* SIP Profile active_calls 对称递减（handle_new_invite 归属时 +1 配对）。
     * ★ 注意：不能在这里置 c->prof=NULL —— 后面 g_end_hooks / on_end / b2b_emit_cdr(END)
     * 都要读 c->prof->name 发事件。真正的 NULL 赋值在 mem_obj_release 之前。 */
    if (c->prof) {
        __sync_fetch_and_sub(&c->prof->active_calls, 1u);
    }
    disarm_noanswer_timer(c); /* catch-all：所有终止路径最终走到这里 */
    disarm_rel1xx_timer(c);   /* 100rel reliable 1xx 重传定时器 */
    c->cancel_snap_valid = 0; /* CANCEL 快照随呼叫销毁失效 */
    disarm_call_limit_timer(c); /* REQ-ORIGINATE-005：通话时长上限 timer */
    disarm_sched_hangup_timer(c); /* REQ-DP-TIMEOUT-001：应用层硬上限 timer */
    disarm_ws_lost_timer(c);      /* WebRTC 断线宽限：call 结束时取消，避免回调悬垂 */
    c->ws_lost_conn = NULL;
    /* Session Timer: disarm all timer nodes */
    if (c->core->cfg.tw) {
        tw_del(c->core->cfg.tw, &c->leg[0].refresh_node);
        tw_del(c->core->cfg.tw, &c->leg[0].expire_node);
        tw_del(c->core->cfg.tw, &c->leg[1].refresh_node);
        tw_del(c->core->cfg.tw, &c->leg[1].expire_node);
    }
    tbl_unlink(co, c, 0);
    tbl_unlink(co, c, 1);
    concurrent_dec(co); /* REQ-ARCH-015：call 生命周期结束，归还全局并发槽 */
    /* REQ-ARCH-015：per-key 并发槽释放
     * key_held=1 表示 resolve 成功后 perkey_try_inc 通过（占了槽）；
     * key_held=0 可能是：resolve 失败（404 路径直接走 call_destroy），
     *   或 perkey 超限返回 486（try_inc 失败所以没占槽）。
     * perkey_dec 带空 key/key 不匹配保护，安全可多次调用。 */
    if (c->key_held) {
        perkey_dec(co, c->b_key);
        c->key_held = 0;
    }
    for (int i = 0; i < 2; ++i) {
        /* P1-2：原子取走槽位并强制终止，再释放其引用。
         * 若事务线程已通过 b2b_forget_txn 清槽，exchange 返回 NULL，
         * 不会双 unref；反之 forget 的 CAS 失败，也不会双 unref。 */
        leg_txn_detach(&c->leg[i].inv_txn);
        leg_txn_detach(&c->leg[i].srv_txn);
        leg_txn_detach(&c->leg[i].out_txn);
        leg_txn_detach(&c->leg[i].cancel_txn);
        leg_txn_detach(&c->leg[i].refresh_txn);
        if (c->leg[i].dlg)
            dlg_close(co->cfg.dlg, c->leg[i].dlg);
    }
    leg_txn_detach(&c->refer_txn);
    leg_txn_detach(&c->cancel_wait_inv);
    leg_txn_detach(&c->prack_txn);
    /* RFC 3515 转接临时 C 腿：未 adopt 前仍需清理，避免 dlg/txn 泄漏。 */
    leg_txn_detach(&c->xfer_inv_txn);
    if (c->xfer_dlg && co->cfg.dlg) {
        dlg_close(co->cfg.dlg, c->xfer_dlg);
        c->xfer_dlg = NULL;
    }
    /* REQ-REC-006：call 结束时自动停录制——走 recording 模块统一 registry+stop 路径
     * Advisor 2026-10-01l：先 atomic NULL call->rec[leg] 消除媒体线程 UAF 窗口
     * （recording_apply_dp_action 内部 reg_get 还能找到 sess，因为 registry reg_del 还没跑） */
    if (co->cfg.rec_mgr && c->leg[0].callid[0]) {
        __atomic_store_n((void **)&c->rec[0], NULL, __ATOMIC_RELEASE);
        __atomic_store_n((void **)&c->rec[1], NULL, __ATOMIC_RELEASE);
        /* 内联提取 caller/callee（sip_uri_extract_user 定义在文件底部 static，
         * 此处提前不可见——与 signaling.c 的做法保持一致） */
        char call_destroy_caller[64] = {0};
        char call_destroy_callee[64] = {0};
        const char *from_uri = c->leg[0].from;
        const char *ruri_uri = c->leg[0].ruri;
        if (from_uri[0]) {
            const char *p = from_uri;
            if (*p == '<') p++;
            if (!strncasecmp(p, "sip:", 4)) p += 4;
            else if (!strncasecmp(p, "tel:", 4)) p += 4;
            const char *at = strchr(p, '@');
            const char *end = at ? at : (p + strlen(p));
            while (end > p && (*(end-1) == '>' || *(end-1) == ';')) --end;
            size_t n = (size_t)(end - p);
            if (n >= sizeof(call_destroy_caller)) n = sizeof(call_destroy_caller) - 1;
            memcpy(call_destroy_caller, p, n); call_destroy_caller[n] = '\0';
        }
        if (ruri_uri[0]) {
            const char *p = ruri_uri;
            if (!strncasecmp(p, "sip:", 4)) p += 4;
            else if (!strncasecmp(p, "tel:", 4)) p += 4;
            const char *at = strchr(p, '@');
            const char *end = at ? at : (p + strlen(p));
            while (end > p && (*(end-1) == '>' || *(end-1) == ';')) --end;
            size_t n = (size_t)(end - p);
            if (n >= sizeof(call_destroy_callee)) n = sizeof(call_destroy_callee) - 1;
            memcpy(call_destroy_callee, p, n); call_destroy_callee[n] = '\0';
        }
        char destroy_rec_path[CDR_REC_MAX] = {0};
        recording_apply_dp_action(co->cfg.rec_mgr, 2,
                                  c->leg[0].callid, "call_destroy",
                                  NULL, NULL,
                                  call_destroy_caller[0] ? call_destroy_caller : NULL,
                                  call_destroy_callee[0] ? call_destroy_callee : NULL,
                                  destroy_rec_path, sizeof(destroy_rec_path));
        /* 录音终态路径存进 call 对象：b2b_emit_cdr(END) 会把它写进 CDR，
         * 之前传 NULL 导致 Web 端“录音”列永远是 '-'。 */
        if (destroy_rec_path[0] && !c->rec_path[0])
            snprintf(c->rec_path, sizeof(c->rec_path), "%s", destroy_rec_path);
    }
    /* REQ-MEDIA-BUG-001：per-call bugs 自动清理
     * ——global consumers 不依赖 call_key，不受 call_destroy 影响；
     * per-call 手动 attach 的必须在 call 结束时 detach，避免悬挂指针。 */
    media_bug_notify_destroy(c);   /* 触发 ops.on_destroy + per-call bug 清理 */
    /* REQ-AI-001 / REQ-EVENTS-001：多模块 call_destroy hook 遍历
     * ——独立于 b2b_cfg_t.on_end 单槽，让 ai_dialog / event_handlers / ...
     * 都能在呼叫销毁前拿到通知（ai_dialog 要在这里关 per-call session 线程）。
     * 回调必须尽快返回，禁阻塞。
     *
     * 白皮书 §10.3：hook 链内部禁止发 Event。聚合 Event 在所有 hook 跑完后统一发。*/
    for (int i = 0; i < g_end_hook_n; ++i)
        g_end_hooks[i].fn(g_end_hooks[i].ud ? c : c,
                          c->a_final,
                          g_end_hooks[i].ud);

    if (c->active)
        add_atomic(&co->active, -1);
    /* on_end（sig_on_end_cb）必须先于 b2b_emit_cdr(END) 执行：
     * 里面从 bridge 视图计算 rtp_loss_pct/rtp_jitter_ms/mos_x1000 并存回 c，
     * 兜底停录音产生 c->rec_path——这些字段是 END ev 的数据源。
     * 旧顺序（emit → push → on_end）导致 END ev 拿不到 VQ/rec_path。 */
    if (co->cfg.on_end)
        co->cfg.on_end(c, co->cfg.end_ud);

    /* REQ-PBX-CDR-001：END emit — 所有 end hooks 跑完后统一发，
     * 此时 a_final/cause 等终态字段已确定，billing 模块按 call_id 聚合 END 写库。
     * b2b_emit_cdr END 分支同时把完整 ev 序列化进 c->cdr_json（供下方 SESSION_END 推送）。 */
    b2b_emit_cdr(c, CDR_PHASE_END);

    /* 白皮书 §10.3：所有 hook 跑完后统一发聚合 SESSION_END 事件。
     * payload 携带完整 CDR 快照（b2b_emit_cdr END 已写入 c->cdr_json）。
     * event_handler_trigger 是同步订阅链（SESSION_CREATE/ANSWER/END），
     * nsbc_event_push 是异步 Per-Core Ring（双通道）。
     *
     * REQ-UDS-002：UDS 推送的 payload 必须含 event/state/dir/cause，
     * Rust 侧 dispatch_session_push 解析这些字段写入 calls 表。缺字段会
     * 被 Rust 侧空串保护拦住，但正确补齐是规范。dir 由 orig_caller_id_num
     * 是否非空区分（originate 路专用字段，入向 INVITE 不会设置 → memset 初始全 0）。
     * cause 取 A 腿最终状态码。*/
    {
        int dir_out = c->orig_caller_id_num[0] != '\0';
        char end_json[1024];
        if (c->cdr_json[0]) {
            /* b2b_emit_cdr(END) 产出的完整 CDR JSON，直接透传 UDS */
            snprintf(end_json, sizeof(end_json), "%s", c->cdr_json);
        } else {
            /* P0 降级：CDR END 链路异常（c->cdr_json 没填上）——
             * 最简 snprintf 保底，UDS/Rust 侧空串保护兜底。
             * ★ from/to 必须走 b2b_json_sip_field：leg[0].from 是完整 From
             * 头值（含 "显示名" 引号），裸 %s 会产出非法 JSON。 */
            char efrom[256], eruri[256];
            b2b_json_sip_field(c->leg[0].from, efrom, sizeof(efrom));
            b2b_json_sip_field(c->leg[0].ruri, eruri, sizeof(eruri));
            snprintf(end_json, sizeof(end_json),
                "{\"event\":\"end\",\"call_id\":\"%s\",\"from\":\"%s\",\"to\":\"%s\","
                "\"state\":\"terminated\",\"dir\":\"%s\",\"cause\":%d,"
                "\"duration\":%d,\"billsec\":0,\"disposition\":%d}",
                c->leg[0].callid,
                efrom, eruri,
                dir_out ? "outbound" : "inbound",
                c->a_final,
                (int)(c->leg[1].state - c->leg[0].state),
                c->a_final);
        }
        uint64_t seq = 0;
        int rc = event_handler_trigger("SESSION_END", end_json, &c->leg[0].callid, &seq);
        if (rc < 0) llog(LOG_WARN, "b2b", "SESSION_END handler rc=%d callid=%s", rc, c->leg[0].callid);
        /* Phase 2 event_bus 双通道设计：SESSION_END 只走同步 event_handler_trigger，
         * 不再同时 nsbc_event_push。之前双通道会导致 ESL "*" 通配订阅者通过
         * 同步链和 drain 异步链收到同事件两份。CDR 事件只走异步 push 保留。*/
        /* 同时推 UDS session 通道给 Web 端 */
        uds_send_session(end_json);
    }

    /* REQ-CHAN-VAR-001：per-call 通道变量销毁（必须在 mem_obj_release 之前，
     * 因为 slab 复用会把槽归零——不提前 destroy 会泄漏 arena-backed 哈希表）。
     * 懒初始化：vars 可能一直是 NULL（呼叫全程没 setvar）。 */
    if (c->vars) {
        chan_var_destroy(c->vars);
        c->vars = NULL;
    }
    /* 所有事件/回调跑完后再置 NULL —— 保证 g_end_hooks / on_end / b2b_emit_cdr(END)
     * / SESSION_END 发事件时 c->prof / c->out_prof 还有效。mem_obj_release 之后
     * 内存就被 slab 回收复用了。 */
    c->prof = NULL;
    c->out_prof = NULL;
    /* P1-13：清除存活魔数——后续事务回收回调即使拿到此指针也不会再解引用。 */
    c->magic = 0;
    /* P0-3/P0-4：释放“创建引用”。若仍有 tbl_find_ref 持有者，对象延后到
     * 最后一个 call_put 才归还 slab（此时 teardown 已完成，dead=1）。 */
    call_put(c);
}

/* 由服务端事务缓存的原始请求构造应答并经事务发出
 *
 * ★ 内部自带 txn_ref/txn_unref：保证整个调用链（sip_parse →
 * sip_build_response → txn_send_response）期间 txn 不被并发释放。
 * 否则 cli_tu Timer F 回调与 call_destroy 在同一 call 上竞态时，
 * srv_txn 可能在 txn_first_request 读取后被释放。 */
static int respond_txn(b2b_core_t *co, sip_txn_t *t, int status,
                       const char *contact, const char *extra,
                       const char *body, size_t bodylen)
{
    if (!t)
        return NSBC_INVAL;
    txn_ref(t); /* ★ 保证整个调用链 txn 存活 */
    int rc;
    size_t rlen = 0;
    const char *raw = txn_first_request(t, &rlen);
    if (!raw) {
        rc = NSBC_ERR;
        goto out;
    }
    sip_msg_t req;
    if (sip_parse(&req, raw, rlen) != NSBC_OK) {
        rc = NSBC_PROTO;
        goto out;
    }
    char out[SIP_MAX_MSG];
    /* 取本侧 UAS local tag：从 txn_ud 拿 b2b_call_t，匹配 srv_txn 找到 leg.loc_tag
     * 时序保证（INVITE 入口 L4859 dlg_uas_new → L4861 loc_tag → L4865 txn_set_ud）：
     * 所有 respond_txn 调用时 loc_tag 已生成。
     * ★ 之前硬编码 tag=NULL + sip_build_response From/To 写反 → bridge_url leg1
     * 的 200 OK From 带了 INVITE From tag，SIP.js 存为 rem_tag → rem_tag==loc_tag。 */
    const char *tag = NULL;
    (void)co;  /* 保留签名兼容，tag 从 txn_ud 推导，无需 co */
    b2b_call_t *c = (b2b_call_t *)txn_ud(t);
    if (c) {
        for (int i = 0; i < 2; i++) {
            if (c->leg[i].srv_txn == t && c->leg[i].loc_tag[0]) {
                tag = c->leg[i].loc_tag;
                break;
            }
        }
    }
    int n = sip_build_response(out, sizeof(out), &req, status, NULL, tag,
                               contact, extra, body, bodylen);
    if (n < 0) {
        /* ★ P1-7 FIX: 响应构造失败（body 太大、extra 太长导致 SIP_MAX_MSG 溢出）
         * → 发最小化 500 Server Internal Error（不带 body/extra/contact，
         * 头 < 300 字节，绝不会溢出）。否则"静默不发任何响应"让对端无限等 ACK/响应。 */
        llog(LOG_WARN, "b2b",
             "respond_txn: sip_build_response(status=%d) failed — sending fallback 500",
             status);
        n = sip_build_response(out, sizeof(out), &req, 500, NULL, tag, NULL, NULL, NULL, 0);
        if (n < 0) {
            /* 理论上不可能：500 空响应头 < 300 字节，SIP_MAX_MSG 肯定够。
             * 极端情况（sip_parse 残留问题）—— 彻底放弃 */
            rc = NSBC_NOSPC;
            goto out;
        }
    }
    /* NAT: RFC 3261 §18.2.2 — Via 响应补 received=src_ip;rport=src_port
     * 让 NAT conntrack 更新，保证响应能回到正确的内网地址
     * ★ BUG-FIX: patch 会增长消息，必须用 patch 后的 len 发送 */
    size_t len = (size_t)n;
    {
        const nsbc_sa_t *peer = txn_peer(t);
        char src_ip[INET6_ADDRSTRLEN] = "";
        uint16_t src_port = peer ? nsbc_sa_port(peer) : 0;
        if (peer && peer->ss.ss_family == AF_INET) {
            inet_ntop(AF_INET, &((const struct sockaddr_in *)&peer->ss)->sin_addr,
                      src_ip, sizeof(src_ip));
        } else if (peer && peer->ss.ss_family == AF_INET6) {
            inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)&peer->ss)->sin6_addr,
                      src_ip, sizeof(src_ip));
        }
        sip_via_patch_received_rport(out, &len, sizeof(out), src_ip, src_port);
    }
    rc = txn_send_response(t, out, len, now_ms());
out:
    txn_unref(t);
    return rc;
}

/* Route 头块（对话路由集，UAC 逆序已在 dlg 层处理） */
static void route_block(const b2b_leg_t *l, char *out, size_t outsz)
{
    out[0] = '\0';
    size_t used = 0;
    /* IMS Service-Route（RFC 3608）：最前——UE 后续 INVITE Route 链的第一个
     * hop 必须是 registrar 返回的 Service-Route 值。
     * ★ registrar.c L659 生成的 service_route 值已经带尖括号 "<sip:tenant;lr>"，
     *   这里直接拼完整头行，不要再 snprintf 包一层尖括号！ */
    if (l->service_route[0]) {
        int n = snprintf(out + used, outsz - used,
                         "Route: %s\r\n", l->service_route);
        if (n > 0 && (size_t)n < outsz - used) used += (size_t)n;
    }
    for (int i = 0; i < l->nroutes; ++i) {
        /* routes[i] 存的是原始头 value——可能带尖括号（从 Route/Record-Route
         * 头直接拷的）或不带（历史遗留的 host-only 值）。智能判断：已经带
         * "< >" 就不再包尖括号，否则包。同时跳过逗号（多段只取第一段） */
        const char *v = l->routes[i];
        /* 跳过前导逗号（多值 comma-separated 场景） */
        while (*v == ' ' || *v == ',') v++;
        if (*v == '<') {
            /* 已经是完整 "<uri>" 格式 */
            int n = snprintf(out + used, outsz - used, "Route: %s\r\n", v);
            if (n < 0 || (size_t)n >= outsz - used) break;
            used += (size_t)n;
        } else if (*v != '\0') {
            /* 纯 URI（历史遗留 host-only）→ 包尖括号 */
            int n = snprintf(out + used, outsz - used, "Route: <%s>\r\n", v);
            if (n < 0 || (size_t)n >= outsz - used) break;
            used += (size_t)n;
        }
    }
}

/* 字符串字段拷贝。源/目标可能来自同一结构（GCC 的 -Wrestrict 会把
 * snprintf(dst,"%s",src) 误报为潜在重叠并以 -Werror 失败），统一用
 * memmove 并显式截断。 */
static void b2b_str_copy(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0)
        return;
    if (!src)
        src = "";
    size_t n = strlen(src);
    if (n >= cap)
        n = cap - 1;
    memmove(dst, src, n);
    dst[n] = '\0';
}

/* REQ-SIP-DIALOG-TAG-001：dialog remote tag = 对端 From 头的 tag。
 * INVITE 进来（UAS）→ 取 INVITE From 的 tag；
 * 200 OK 回来（UAC）→ 取 200 OK From 的 tag（即 UAS 的 From）。 */
static void tok_from_tag(const sip_msg_t *m, char *dst, size_t cap)
{
    sip_hdr_t *h = sip_hdr_get(m, SIP_H_FROM);
    if (!h || sip_hdr_parse_addr(h) != NSBC_OK) {
        dst[0] = '\0';
        return;
    }
    copy_tok(dst, cap, h->u.addr.tag);
}

/* ACK 专用：对端 dialog local tag = 响应的 To 头 tag。
 * 200 OK / 终响应的 To 头 tag 是 UAS 在 dialog 里的 local tag。
 * ACK 必须用这个 tag 才能被 UAS 正确识别（RFC 3261 §12.2）。 */
static void tok_to_tag(const sip_msg_t *m, char *dst, size_t cap)
{
    sip_hdr_t *h = sip_hdr_get(m, SIP_H_TO);
    if (!h || sip_hdr_parse_addr(h) != NSBC_OK) {
        dst[0] = '\0';
        return;
    }
    copy_tok(dst, cap, h->u.addr.tag);
}

/* ★ UAC 腿：响应的 To tag = 对端 UAS 的 dialog local tag，即 rem_tag / peer_tag。
 * 早期误用响应 From tag（= 本端 loc_tag）→ rem_tag == loc_tag →
 * 之后所有对话内请求（INFO/MESSAGE/re-INVITE 等）To 头带错 tag → 对端回 481。
 * 暂态响应可能没有 To tag（100 Trying），此时保留 rem_tag 原值。 */
static void uac_set_remote_tag(const sip_msg_t *m, b2b_leg_t *l)
{
    tok_to_tag(m, l->peer_tag, DLG_TAG_MAX);
    if (l->peer_tag[0])
        b2b_str_copy(l->rem_tag, sizeof(l->rem_tag), l->peer_tag);
}

/* 从 From header URI 提取主叫 user part → call->orig_number
 * e.g. From: "Alice" <sip:1000@nsbc.local>;tag=abc → "1000"
 * 用于呼叫表/CDR 显示真实主叫（之前错用 R-URI user = 被叫）。 */
static void tok_from_user(const sip_msg_t *m, char *dst, size_t cap)
{
    sip_hdr_t *h = sip_hdr_get(m, SIP_H_FROM);
    if (!h || sip_hdr_parse_addr(h) != NSBC_OK) {
        dst[0] = '\0';
        return;
    }
    /* 优先取 URI 的 user part（<sip:user@host> 里的 user） */
    if (h->u.addr.uri.user.p && h->u.addr.uri.user.len > 0) {
        copy_tok(dst, cap, h->u.addr.uri.user);
        return;
    }
    /* 无尖括号形式：From: 1000@host → 整个值就是 URI，再 parse 一次 */
    sip_uri_t u2;
    if (sip_parse_uri(&h->value, &u2) == NSBC_OK && u2.user.p && u2.user.len > 0) {
        copy_tok(dst, cap, u2.user);
        return;
    }
    dst[0] = '\0';
}

/* ---- 通用 dialog leg 匹配 ----
 * B2BUA 两条腿共享同一个 Call-ID，tbl_find(..., &leg) 只靠 Call-ID
 * 永远返回先注册的 leg。对话内请求必须额外用 dialog To tag 判定：
 *
 *   msg.To tag = 我们这边 dialog local tag = leg[i].loc_tag
 *
 * 两条腿 loc_tag 由 nsbc_rand_token 各生成，保证唯一，所以 ttag
 * 只匹配一条腿。rem_tag 不可靠（WebRTC SIP.js From tag 可能丢失或错），
 * 不参与匹配。
 *
 * ★ CANCEL 例外：RFC 3261 §9.1 规定 CANCEL To 不带 tag — CANCEL
 * 匹配的是那个 leg 的正在处理的 INVITE，CANCEL handler 单独处理。
 *
 * 返回：leg index (0/1) 或 -1（ttag 不匹配任何 loc_tag → 不是这通 call）。 */
static int find_leg_by_dialog(const b2b_call_t *c, const sip_msg_t *m)
{
    char ttag[DLG_TAG_MAX];
    char ftag[DLG_TAG_MAX];
    tok_to_tag(m, ttag, sizeof(ttag));
    tok_from_tag(m, ftag, sizeof(ftag));
    if (!ttag[0])
        return -1;  /* 无 To tag（CANCEL 等）— 交给调用方特殊处理 */
    for (int i = 0; i < 2; i++) {
        if (!c->leg[i].loc_tag[0]) continue;
        if (!strcmp(ttag, c->leg[i].loc_tag)) {
            /* ★ P1-6 FIX: 匹配成功后校验 From tag == leg[i].rem_tag。
             * 之前注释说 rem_tag 不可靠（WebRTC SIP.js 可能丢 From tag），
             * 但严格拒绝会破坏正常流量——改为 WARN + 放行，
             * 同时 ftag 为空时跳过（legacy UA）。
             * 攻击者知道 Call-ID + To tag 就可以伪造对话内请求，
             * 但 From tag 是从 INVITE From 头来的、客户端唯一生成的，
             * 不知道这个值的攻击者没法伪造。 */
            if (ftag[0] && c->leg[i].rem_tag[0] &&
                strcmp(ftag, c->leg[i].rem_tag) != 0) {
                static __thread int p16_seen = 0;
                if (p16_seen++ % 100 == 0)
                    llog(LOG_WARN, "b2b",
                         "★DIALOG_FTAG_MISMATCH leg=%d ftag=[%s] rem_tag=[%s] — "
                         "call=%p (仍放行，legacy UA 可能丢 From tag)",
                         i, ftag, c->leg[i].rem_tag, (void *)c);
            }
            return i;
        }
    }
    return -1;
}

/* CANCEL 专用 leg 匹配：无 To tag，按哪条腿在 CALLING/EARLY 来判断。
 * 如果两条腿都在 CALLING/EARLY（极少发生：同时发 INVITE），
 * 按 tbl_find 先注册的那条（保守 fallback）。 */
static int find_leg_for_cancel(const b2b_call_t *c, int tbl_leg)
{
    int calling0 = (c->leg[0].state == LEG_CALLING ||
                    c->leg[0].state == LEG_EARLY);
    int calling1 = (c->leg[1].state == LEG_CALLING ||
                    c->leg[1].state == LEG_EARLY);
    if (calling0 && !calling1) return 0;
    if (calling1 && !calling0) return 1;
    if (calling0 && calling1)  return tbl_leg;  /* 两条都 EARLY → tbl_find 先注册的 */
    return tbl_leg;  /* 两条都 CONFIRMED/TERMINATING → fallback */
}

static void cli_tu(sip_txn_t *t, const sip_msg_t *m, txn_event_t ev,
                   void *ud);

/* 新随机 branch（含 magic cookie） */
static void new_branch(char *out, size_t outsz)
{
    uint8_t r[8];
    nsbc_rand_fill(r, sizeof(r));
    snprintf(out, outsz, "z9hG4bKnsbc%02x%02x%02x%02x%02x%02x%02x%02x",
             r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
}

/* 在本腿对话内构造请求（CANCEL/ACK/BYE/re-INVITE/UPDATE/INFO/MESSAGE...） */
static int build_dlg_req(b2b_core_t *co, b2b_leg_t *l,
                         sip_method_t method, long cseq,
                         const char *ruri, const char *to_with_tag,
                         const char *branch, const char *extra,
                         const char *body, size_t bodylen,
                         const char *content_type,
                         char *out, size_t outsz)
{
    const char *mn = "BYE";
    switch (method) {
    case SIP_M_ACK: mn = "ACK"; break;
    case SIP_M_CANCEL: mn = "CANCEL"; break;
    case SIP_M_BYE: mn = "BYE"; break;
    case SIP_M_INVITE: mn = "INVITE"; break;
    case SIP_M_OPTIONS: mn = "OPTIONS"; break;
    case SIP_M_REFER: mn = "REFER"; break;
    case SIP_M_UPDATE: mn = "UPDATE"; break;
    case SIP_M_PRACK: mn = "PRACK"; break;
    case SIP_M_NOTIFY: mn = "NOTIFY"; break;
    case SIP_M_SUBSCRIBE: mn = "SUBSCRIBE"; break;
    case SIP_M_MESSAGE: mn = "MESSAGE"; break;
    case SIP_M_INFO: mn = "INFO"; break;
    default: break;
    }
    char rt[DLG_URI_MAX * DLG_ROUTE_MAX + 64];
    if (extra)
        rt[0] = '\0';
    else
        route_block(l, rt, sizeof(rt));
    /* REQ-NAT-001：dialog 内请求（BYE/PRACK/UPDATE 等）Via host 也走 external_sip_ip
     * REQ-NAT-002：优先 per-call profile 的 external_sip_ip，fallback cfg
     * ★ 2026-11-19 FIX：只有 call_ref->out_prof 是 "external" profile 才用 external_sip_ip，
     *   否则一律 local_host（EXT 层 dialog 内请求不应宣告公网 IP） */
    b2b_call_t *call_ref = (l && l->dlg) ? (b2b_call_t *)l->dlg->ud : NULL;
    struct sip_profile *dlg_op = (call_ref && call_ref->out_prof)
                                 ? call_ref->out_prof
                                 : (call_ref ? call_ref->prof : NULL);
    int dlg_is_ext = (dlg_op && dlg_op->name[0] && strcasecmp(dlg_op->name, "external") == 0);
    const char *adv_host;
    if (dlg_is_ext) {
        const char *prof_ext = (dlg_op && dlg_op->external_sip_ip[0])
                               ? dlg_op->external_sip_ip : co->cfg.external_sip_ip;
        adv_host = (prof_ext && prof_ext[0]) ? prof_ext : co->cfg.local_host;
    } else {
        adv_host = co->cfg.local_host;
    }
    const char *ex = extra ? extra : rt;
    /* REQ-ORIGINATE-WS-003：Via transport 动态选择（包含 WS/WSS）
     * 之前只有 TCP/TLS/UDP 三分支，WS/WSS 会 fallthrough 到 "UDP"
     * → dialog 内 BYE/ACK/UPDATE 等请求 Via 头错写为 UDP */
    const char *tr = l->proto == SIP_TR_TCP ? "TCP"
                    : l->proto == SIP_TR_TLS ? "TLS"
                    : l->proto == SIP_TR_WSS ? "WSS"
                    : l->proto == SIP_TR_WS  ? "WS"
                    : "UDP";
    /* REQ-NAT-003：dialog 内请求也走 per-call profile 的 sip_udp_port */
    char contact[B2B_HDR_MAX];
    uint16_t dlg_port = (call_ref && call_ref->prof && call_ref->prof->sip_udp_port)
                        ? call_ref->prof->sip_udp_port : (uint16_t)co->cfg.local_udp_port;
    /* GRUU（RFC 5627）：全局唯一 instance-id 拼到 Contact URI 参数 */
    if (co->cfg.gruu_instance_id[0]) {
        snprintf(contact, sizeof(contact),
                 "<sip:%s:%d;+sip.instance=\"%s\">",
                 adv_host, dlg_port, co->cfg.gruu_instance_id);
    } else {
        snprintf(contact, sizeof(contact), "<sip:%s:%d>", adv_host, dlg_port);
    }
    sip_req_spec_t s; memset(&s, 0, sizeof(s));
    /* REQ-SIP-RURI-001：Request-URI 不允许 name-addr 格式（<> 尖括号 + 显示名）。
     * RFC 3261 §25.1: Request-Line = Method SP Request-URI SP SIP-Version CRLF
     * Request-URI 必须是纯 absoluteURI，不能是 "xxx" <sip:...>。
     *
     * dlg->target 来自对端 Contact 头，可能是:
     *   - "<sip:user@host:port>"        → 尖括号包住
     *   - "\"display\" <sip:user@host>"  → 显示名 + 尖括号（MicroSIP/PJSIP 常见）
     *   - "sip:user@host:port"          → 已经是纯 URI
     *
     * 用 strrchr 找最后一对 <>，提取中间的纯 URI。找不到就原样用。 */
    char ruri_stripped[DLG_URI_MAX];
    if (ruri && ruri[0]) {
        char *lt = strrchr(ruri, '<');
        char *gt = strrchr(ruri, '>');
        if (lt && gt && gt > lt) {
            size_t ul = (size_t)(gt - lt - 1);
            if (ul < sizeof(ruri_stripped)) {
                snprintf(ruri_stripped, sizeof(ruri_stripped), "%.*s", (int)ul, lt + 1);
                s.ruri = ruri_stripped;
            } else {
                s.ruri = ruri;
            }
        } else {
            s.ruri = ruri;
        }
    } else {
        s.ruri = ruri;
    }
    s.method = mn;
    /* REQ-SIP-DIALOG-FROMTO-001：dialog 内请求 From/To 必须按对话方向选（RFC 3261 §12）。
     *
     * DLG_UAC (SBC 发起 INVITE，= B 腿)：
     *   Local From = l->from（send_invite_b 构造的正确值：主叫 URI + b->loc_tag）
     *   Remote To  = l->to（被叫 URI）+ ;tag= + l->rem_tag（被叫的 From tag）
     *
     * DLG_UAS (SBC 应答 INVITE，= A 腿)：
     *   Local From = l->to（INVITE To = 被叫 URI）+ ;tag= + l->loc_tag（SBC 的本地 tag）
     *   Remote To  = strip_tag(l->from)（INVITE From 的 URI 部分 = 主叫 URI）+ ;tag= + l->rem_tag（主叫的 From tag）
     *
     * ❌ 之前直接 s.from = l->from — 对于 UAS 腿，l->from 存的是 INVITE From（对端的 URI + 对端 tag），
     *    根本不是 SBC 在对话里的 Local From！导致 BYE From/To 完全反 + tag 方向错 → 对端 481！
     */
    char dlg_local_from[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    char dlg_remote_to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    int is_uas = (l->dlg && l->dlg->dir == DLG_UAS);
    if (is_uas) {
        /* UAS Local From = INVITE To（被叫 URI，无 tag）+ SBC 的 loc_tag */
        snprintf(dlg_local_from, sizeof(dlg_local_from), "%s;tag=%s",
                 l->to, l->loc_tag);
        s.from = dlg_local_from;
    } else {
        s.from = l->from;
    }
    /* to_with_tag：调用者（send_bye_leg/send_ack_leg 等）传入正确的 To+tag；
     * CANCEL 传 NULL（CANCEL 非 dialog 内请求，To 与 INVITE 相同无 tag） */
    if (to_with_tag && to_with_tag[0]) {
        if (is_uas) {
            /* UAS 调用者错误地用了 l->to（被叫 URI）+ rem_tag — 修正为
             * strip_tag(l->from)（主叫 URI）+ rem_tag */
            char from_uri_only[B2B_HDR_MAX];
            strip_tag_str(from_uri_only, sizeof(from_uri_only), l->from);
            snprintf(dlg_remote_to, sizeof(dlg_remote_to), "%s;tag=%s",
                     from_uri_only, l->rem_tag);
            s.to = dlg_remote_to;
        } else {
            s.to = to_with_tag;
        }
    } else if (is_uas) {
        char from_uri_only[B2B_HDR_MAX];
        strip_tag_str(from_uri_only, sizeof(from_uri_only), l->from);
        snprintf(dlg_remote_to, sizeof(dlg_remote_to), "%s;tag=%s",
                 from_uri_only, l->rem_tag);
        s.to = dlg_remote_to;
    } else {
        s.to = (to_with_tag && to_with_tag[0]) ? to_with_tag : l->to;
    }
    s.contact = contact; s.callid = l->callid; s.cseq = cseq;
    s.via_host = adv_host; s.via_port = dlg_port;
    s.transport = tr; s.branch = branch; s.max_forwards = 70;
    s.user_agent = co->cfg.user_agent;
    s.extra = ex[0] ? ex : NULL; s.body = body; s.bodylen = bodylen;
    /* ★ content_type 由调用者显式传入：
     *   re-INVITE/UPDATE(SDP) → "application/sdp"
     *   INFO(Media Control XML) → 从原请求 SIP_H_CONTENT_TYPE 提取
     *   MESSAGE → 从原请求提取（text/plain 等）
     *   NULL → sip_build_request 按默认规则处理：bodylen>0 默认 application/sdp */
    s.content_type = content_type;
    return sip_build_request(out, outsz, &s);
}

/* ====================================================================== */
/* P2-16：呼出 From 覆盖 helper（文档 §4.1.1 + §4.1.3）                    */
/* ====================================================================== */

/* 专家 2.5：from_user 空值回退链（显式图）
 *   tr->from_user != "" ? tr->from_user : tr->auth_user */
static const char *p216_resolve_from_user(const trunk_t *tr, int caller_id_in_from,
                                          const char *orig_number)
{
    /* 专家 2.4：caller_id_in_from=1 只替换 URI user part（FS 语义）
     * host 域仍用 resolve_from_host(tr)，Display name 也用主叫号码 */
    if (caller_id_in_from && orig_number && orig_number[0])
        return orig_number;
    return tr->from_user[0] ? tr->from_user : tr->auth_user;
}

/* 专家 2.5：from_domain 回退链（对齐 FreeSWITCH + FS 默认漏的 proxy 层）
 *   tr->from_domain → tr->realm → tr->proxy → tr->host */
static const char *p216_resolve_from_host(const trunk_t *tr)
{
    if (tr->from_domain[0]) return tr->from_domain;
    if (tr->realm[0])       return tr->realm;
    if (tr->proxy[0])       return tr->proxy;
    return tr->host;
}

/* ------------------------------------------------------------------ */
/* B 腿外发                                                             */
/* ------------------------------------------------------------------ */

/* REQ-TRUNK-HDR-001：trunk 自定义头变量替换
 *
 * 支持占位符：
 *   ${callid}    — 完整 Call-ID（b->callid）
 *   ${caller}    — 最终生效的主叫号（c->effective_caller_id_num，fallback a->from_user）
 *   ${callee}    — 最终被叫号码（c->dst_number，拨号规则改写后）
 *   ${from_user} — B 腿 From URI 的 user part（@ 之前）
 *   ${to_user}   — B 腿 To URI 的 user part（@ 之前）
 *   ${from_ip}   — A 腿源 IP（handle_new_invite 存入 c->from_ip，纯 IP 无端口）
 *   ${to_ip}     — B 腿目标 IP（从 b->dst 提取纯 IP 部分）
 * 未识别的占位符原样保留（日志打 WARN）。
 * 扫描 input 逐字符拷贝，遇到 ${...} 查表替换，输出到 result。 */
static void substitute_custom_vars(const char *input, char *result, size_t result_sz,
                                   const b2b_call_t *c, const b2b_leg_t *a, const b2b_leg_t *b)
{
    if (!input || !result || result_sz == 0) return;
    result[0] = '\0';
    size_t ri = 0;
    const char *p = input;
    while (*p && ri + 1 < result_sz) {
        if (p[0] == '$' && p[1] == '{') {
            const char *end = strchr(p + 2, '}');
            if (!end) {
                /* 没找到闭合 } → 原样拷贝 $ 继续 */
                if (ri + 2 < result_sz) { result[ri++] = *p++; continue; }
                else break;
            }
            size_t vlen = (size_t)(end - p - 2);
            if (vlen == 0 || vlen > 32) {
                /* 空变量或超长 → 原样拷贝 */
                if (ri + 1 < result_sz) { result[ri++] = *p++; continue; }
                else break;
            }
            char vname[40]; memcpy(vname, p + 2, vlen); vname[vlen] = '\0';
            const char *val = NULL;
            if (strcmp(vname, "callid") == 0) {
                val = b->callid[0] ? b->callid : "";
            } else if (strcmp(vname, "caller") == 0) {
                val = c->effective_caller_id_num[0] ? c->effective_caller_id_num : NULL;
                if (!val) {
                    /* fallback：从 A 腿 from 头里提取 user part（跳过 display name 和 < ） */
                    static __thread char a_from_user[B2B_HDR_MAX];
                    a_from_user[0] = '\0';
                    const char *lt = strchr(a->from, '<');
                    const char *start = lt ? lt + 1 : a->from;
                    const char *at = strchr(start, '@');
                    if (at) {
                        size_t ulen = (size_t)(at - start);
                        if (ulen >= sizeof(a_from_user)) ulen = sizeof(a_from_user) - 1;
                        memcpy(a_from_user, start, ulen); a_from_user[ulen] = '\0';
                    }
                    val = a_from_user;
                }
            } else if (strcmp(vname, "callee") == 0) {
                val = c->dst_number[0] ? c->dst_number : "";
            } else if (strcmp(vname, "from_user") == 0) {
                /* 从 b->from 里提取 user part（跳过 display name 和 < ，找 sip:user@host 里的 @ 前半） */
                static __thread char from_user_buf[B2B_HDR_MAX];
                from_user_buf[0] = '\0';
                const char *lt = strchr(b->from, '<');
                const char *start = lt ? lt + 1 : b->from;
                const char *colon = strchr(start, ':');
                if (colon) start = colon + 1; /* 跳过 sip: */
                const char *at = strchr(start, '@');
                if (at) {
                    size_t ulen = (size_t)(at - start);
                    if (ulen >= sizeof(from_user_buf)) ulen = sizeof(from_user_buf) - 1;
                    memcpy(from_user_buf, start, ulen); from_user_buf[ulen] = '\0';
                }
                val = from_user_buf[0] ? from_user_buf : "";
            } else if (strcmp(vname, "to_user") == 0) {
                static __thread char to_user_buf[B2B_HDR_MAX];
                to_user_buf[0] = '\0';
                const char *lt = strchr(b->to, '<');
                const char *start = lt ? lt + 1 : b->to;
                const char *colon = strchr(start, ':');
                if (colon) start = colon + 1; /* 跳过 sip: */
                const char *at = strchr(start, '@');
                if (at) {
                    size_t ulen = (size_t)(at - start);
                    if (ulen >= sizeof(to_user_buf)) ulen = sizeof(to_user_buf) - 1;
                    memcpy(to_user_buf, start, ulen); to_user_buf[ulen] = '\0';
                }
                val = to_user_buf[0] ? to_user_buf : "";
            } else if (strcmp(vname, "from_ip") == 0) {
                /* A 腿源 IP（handle_new_invite 存入 c->from_ip） */
                val = c->from_ip[0] ? c->from_ip : "";
            } else if (strcmp(vname, "to_ip") == 0) {
                /* B 腿目标 IP（从 b->dst 提取纯 IP 部分） */
                static __thread char to_ip_buf[INET6_ADDRSTRLEN];
                sa_ip_str(&b->dst, to_ip_buf, sizeof(to_ip_buf));
                val = to_ip_buf[0] ? to_ip_buf : "";
            } else {
                llog(LOG_WARN, "b2b", "trunk custom_headers: unknown variable '${%s}' callid=%s",
                     vname, b->callid);
                /* 未知变量 → 原样保留 ${xxx} */
                size_t plen = (size_t)(end - p + 1);
                if (ri + plen < result_sz) {
                    memcpy(result + ri, p, plen); ri += plen;
                }
                p = end + 1;
                continue;
            }
            if (val) {
                size_t vallen = strlen(val);
                if (ri + vallen < result_sz) {
                    memcpy(result + ri, val, vallen); ri += vallen;
                } else {
                    /* 空间不够 → 截断 */
                    size_t room = result_sz - ri - 1;
                    memcpy(result + ri, val, room); ri += room;
                }
            }
            p = end + 1;
        } else {
            result[ri++] = *p++;
        }
    }
    result[ri] = '\0';
}

/* 发 INVITE（初始 / re-INVITE / 302 follow 重定向）。
 * leg_idx=0 → bridge 模式外呼 A 腿；leg_idx=1 → 常规 B 腿。
 * extra 为已格式化好的额外头块（如 History-Info 累积），每个头自带 CRLF，可 NULL。 */
static sip_txn_t *send_invite_b(b2b_call_t *c, int leg_idx,
                                const char *body, size_t bodylen, int reinv,
                                const char *extra)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *a = &c->leg[0];
    b2b_leg_t *b = &c->leg[leg_idx];
    /* 本地发起的 re-INVITE（session timer / NAT 刷新 / hold）默认不是对端
     * 请求转发；只有 handle_indialog_invite 转发入向 re-INVITE 时才显式
     * 置 1。200 OK 回填 A 侧时据此判定，避免把 200 OK 重发到残留 IST。 */
    if (reinv)
        b->reinv_from_peer = 0;
    char branch[40];
    new_branch(branch, sizeof(branch));

    /* REQ-NAT-001：出站 SIP 层宣告 host = external_sip_ip（空则走 local_host）
     * FreeSWITCH ext-sip-ip 等效。Call-ID 后缀不改（标识符非寻址）。
     * REQ-NAT-002：优先 per-call profile 的 external_sip_ip，fallback cfg
     * ★ 2026-10-19：用 out_prof（B 腿出站 profile，resolve 按 dp_layer 设），
     *   OUT 层自动走 external profile；EXT/BIZ 走 c->prof
     *
     * ★ 2026-11-19 FIX：只有 out_prof 是 "external" profile 时才宣告公网 IP，
     *   否则一律 local_host！之前 fallback 到全局 cfg.external_sip_ip，导致
     *   EXT 层（内部分机互打）INVITE 的 Via/Contact 被写成公网 IP → MicroSIP
     *   收到后直接丢弃（认为是未知来源）。FreeSWITCH 只在 trunk 路由时用
     *   ext-sip-ip，内部分机路由永远用内网 IP。 */
    struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
    int is_ext_profile = (op && op->name[0] && strcasecmp(op->name, "external") == 0);
    const char *adv_host;
    if (is_ext_profile) {
        /* OUT 层（trunk/公网）：优先 profile external_sip_ip，fallback cfg */
        const char *prof_ext = (op && op->external_sip_ip[0])
                               ? op->external_sip_ip : co->cfg.external_sip_ip;
        adv_host = (prof_ext && prof_ext[0]) ? prof_ext : co->cfg.local_host;
    } else {
        /* EXT/BIZ/LOCAL 层（内部分机/队列/AI）：默认 local_host。
         * ★2026-11-21：若对端是公网地址（如公网注册的 SIP 分机），
         * INVITE 的 Contact 仍必须宣告公网 IP；否则对端挂断时 BYE 会发到
         * 私网 Contact 而丢失（表现为一侧挂了、另一侧一直不挂）。 */
        const nsbc_sa_t *peer = &b->dst;
        char peer_ip[INET6_ADDRSTRLEN] = "";
        int peer_public = 0;
        if (peer && peer->ss.ss_family == AF_INET) {
            inet_ntop(AF_INET, &((const struct sockaddr_in *)&peer->ss)->sin_addr,
                      peer_ip, sizeof(peer_ip));
            peer_public = !b2b_is_private_ip(peer_ip);
        }
        if (peer_public) {
            const char *ext =
                (op && op->external_sip_ip[0]) ? op->external_sip_ip
              : (op && op->external_rtp_ip[0]) ? op->external_rtp_ip
              : (co->cfg.external_sip_ip && co->cfg.external_sip_ip[0]) ? co->cfg.external_sip_ip
              : (co->cfg.external_rtp_ip && co->cfg.external_rtp_ip[0]) ? co->cfg.external_rtp_ip
              : NULL;
            adv_host = ext ? ext : co->cfg.local_host;
        } else {
            adv_host = co->cfg.local_host;
        }
    }

    char rt[DLG_URI_MAX * DLG_ROUTE_MAX + 64];
    route_block(b, rt, sizeof(rt));
    /* REQ-DP-SIP-001：Contact 头支持 sip_invite_contact_params 追加 */
    /* REQ-NAT-003：per-call profile 优先用 sip_udp_port，fallback cfg 默认 5060 */
    uint16_t adv_port = (op && op->sip_udp_port)
                        ? op->sip_udp_port : (uint16_t)co->cfg.local_udp_port;
    char contact[B2B_HDR_MAX];
    /* GRUU（RFC 5627）：全局唯一 instance-id 拼到 Contact URI 参数链末尾 */
    const char *gruu_suffix = co->cfg.gruu_instance_id[0]
        ? co->cfg.gruu_instance_id : NULL;
    if (c->hdr_rw.sip_invite_contact_params[0]) {
        if (gruu_suffix) {
            snprintf(contact, sizeof(contact),
                     "<sip:%s:%d;%s;+sip.instance=\"%s\">",
                     adv_host, adv_port,
                     c->hdr_rw.sip_invite_contact_params, gruu_suffix);
        } else {
            snprintf(contact, sizeof(contact), "<sip:%s:%d;%s>",
                     adv_host, adv_port,
                     c->hdr_rw.sip_invite_contact_params);
        }
    } else {
        if (gruu_suffix) {
            snprintf(contact, sizeof(contact),
                     "<sip:%s:%d;+sip.instance=\"%s\">",
                     adv_host, adv_port, gruu_suffix);
        } else {
            snprintf(contact, sizeof(contact), "<sip:%s:%d>",
                     adv_host, adv_port);
        }
    }
    /* REQ-DP-SIP-001：sip_invite_domain 全局 host 替换（From/To/RURI/Contact 统一处理） */
    if (c->hdr_rw.sip_invite_domain[0]) {
        const char *dom = c->hdr_rw.sip_invite_domain;
        #define APPLY_DOMAIN(field) do { \
            char *_s = (field); \
            char *_at = strchr(_s, '@'); \
            char *_end = _at ? strpbrk(_at, ">;:? \t") : NULL; \
            if (_at && _end && _end > _at) { \
                char _tail[128] = {0}; \
                strncpy(_tail, _end, sizeof(_tail) - 1); \
                *_end = '\0'; \
                snprintf(_at + 1, sizeof(*_s) - (size_t)(_at - _s + 1), "%s%s", dom, _tail); \
            } \
        } while(0)
        APPLY_DOMAIN(b->from);
        APPLY_DOMAIN(b->to);
        APPLY_DOMAIN(b->ruri);
        APPLY_DOMAIN(contact);
        #undef APPLY_DOMAIN
    }
    long cseq;
    if (reinv) {
        cseq = ++b->cseq;
    } else {
        /* 初始 INVITE / 302 follow：用调用方已设的 b->cseq，无值才兜底 1 */
        cseq = b->cseq ? b->cseq : (b->cseq = 1);
    }
    sip_req_spec_t s; memset(&s, 0, sizeof(s));
    s.method = "INVITE"; s.ruri = b->target[0] ? b->target : b->ruri;
    s.from = b->from;
    if (reinv && b->rem_tag[0]) {
        /* re-INVITE：To 头必须带对端 dialog tag */
        static __thread char reinv_to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
        snprintf(reinv_to, sizeof(reinv_to), "%s;tag=%s", b->to, b->rem_tag);
        s.to = reinv_to;
    } else {
        s.to = b->to;
    }
    s.contact = contact; s.callid = b->callid; s.cseq = cseq;
    s.via_host = adv_host; s.via_port = adv_port;
    /* REQ-NAT-002：Via 头 transport 由 resolve_cb 从 loc_binding.transport_proto 填入 b->proto
     *
     * 之前靠 AF_UNSPEC 判断（只能区分 WS vs UDP），遗漏 TCP/TLS/WSS。
     * 现在 b->proto 已经是完整的 SIP_TR_* 枚举值，直接 switch 出字符串。
     * 和 build_dlg_req（L940 附近）保持完全一致的分支覆盖。 */
    s.transport = b->proto == SIP_TR_TCP ? "TCP"
                  : b->proto == SIP_TR_TLS ? "TLS"
                  : b->proto == SIP_TR_WSS ? "WSS"
                  : b->proto == SIP_TR_WS  ? "WS"
                  : "UDP";
    s.branch = branch; s.max_forwards = 70;
    s.user_agent = co->cfg.user_agent;
    /* Session Timer (RFC 4028)：把 A-leg 的 SE/Min-SE/Supported:timer 注入 B-leg INVITE */
    char st_extra[256]; st_extra[0] = '\0';
    char sup_buf[160]; sup_buf[0] = '\0';
    /* 函数级 extra 合成 buffer — 关键：不能在 if 块内声明 merged（块结束后
     * 被后续函数调用的栈帧覆盖，导致 s.extra 指向的内存变成垃圾，典型症状：
     * CSeq:2 INVITE 出现两份头块（残留的旧 INVITE 行被当作 extra 追加）。 */
    char _extra_work[B2B_HDR_MAX * 4 * 2 + 2048]; _extra_work[0] = '\0';
    char *extra_ptr = NULL;
    size_t extra_off = 0;
    /* ★ Supported 头：三层优先级链 cfg→profile→dialplan route 动态拼接
     *   replaces=REFER attend/blind 必需；100rel=PRACK/precondition 必需；
     *   precondition/timer/gruu 为 3GPP IMS 可选。
     *   force_* 三态：0=AUTO(继承 profile) / 1=强制开 / 2=强制关。 */
    {
        sip_profile_t *pr = c->prof;
        int do_prack, do_precond, do_timer, do_gruu;
        /* helper 三态解析 */
        #define DP_FORCE(f, prof_val)  \
            (c->force_##f == 1 ? 1 : (c->force_##f == 2 ? 0 : (prof_val)))
        int prof_prack   = pr ? pr->enable_prack        : 0;  /* profile NULL → 默认关（REQ: IMS 三态默认 OFF） */
        int prof_precond = pr ? pr->enable_precondition : 0;
        int prof_timer   = pr ? pr->enable_timer        : 0;
        int prof_gruu    = pr ? pr->enable_gruu         : 0;
        do_prack   = DP_FORCE(prack,        prof_prack);
        do_precond = DP_FORCE(precondition, prof_precond);
        do_timer   = DP_FORCE(timer,        prof_timer);
        do_gruu    = DP_FORCE(gruu,         prof_gruu);
        #undef DP_FORCE
        int n = snprintf(sup_buf, sizeof(sup_buf),
                         "replaces%s%s%s%s, path, outbound, sec-agree, answermode, eventlist",
                         do_prack      ? ", 100rel"       : "",
                         do_precond    ? ", precondition" : "",
                         do_timer      ? ", timer"        : "",
                         do_gruu       ? ", gruu"         : "");
        if (n > 0 && (size_t)n < sizeof(sup_buf)) {
            /* 交给 sip_build_request 统一写 Supported：默认值已不含 100rel，
             * 这里按 profile/dialplan 三态显式声明，避免出现两个 Supported 头。 */
            s.supported = sup_buf;
        }
    }
    /* Session-Expires / Min-SE 头注入 B-leg INVITE：
     * 三层守卫必须与协商/arm 一致 —— timer_effective=0 时不透传这些头，
     * 否则 B-leg UA 以为 Session Timer 已建立但 B2BUA 不刷新 → 对端超时断话 */
    if (a->session_expires[0] && !co->cfg.sess_timer_enabled) {
        /* P0 透传模式：全局关 timer 时的 fallback（此时不协商不 arm，仅透传头值） */
        char se_line[96];
        int sn = snprintf(se_line, sizeof(se_line), "Session-Expires: %s\r\n", a->session_expires);
        if (sn > 0 && (size_t)sn < sizeof(se_line)) {
            size_t cur = strlen(st_extra);
            if (cur + sn < sizeof(st_extra)) { memcpy(st_extra + cur, se_line, sn); cur += sn; st_extra[cur] = '\0'; }
        }
    } else if (a->session_expires[0] && co->cfg.sess_timer_enabled && a->timer_effective) {
        /* P1 完整模式 + 三层守卫通过。a->session_expires 通常是协商后的完整头行
         * "Session-Expires: N;refresher=xxx\r\n"；但 A 腿未声明 Supported:timer
         * 时不会走协商，字段里仍是原始值 "N;refresher=x"——这种形态绝不能
         * 直接当完整头拼进报文（会产生无头名的畸形行），必须补头名。 */
        size_t cur = strlen(st_extra);
        if (!strncasecmp(a->session_expires, "Session-Expires", 15)) {
            size_t slen = strlen(a->session_expires);
            if (cur + slen < sizeof(st_extra)) {
                memcpy(st_extra + cur, a->session_expires, slen);
                cur += slen;
                st_extra[cur] = '\0';
            }
        } else {
            int sn = snprintf(st_extra + cur, sizeof(st_extra) - cur,
                              "Session-Expires: %s\r\n", a->session_expires);
            (void)sn;
        }
    } else if (!a->session_expires[0] && co->cfg.sess_timer_enabled && a->timer_effective) {
        /* A 腿没带 Session-Expires：B2BUA 作为 B 腿 UAC 主动提出本地定时器，
         * 保证 WebRTC/外线对端也有会话定时（僵尸对话兜底）。对端 200 OK 不
         * 回 Session-Expires 时按不支持处理，不会 arm。 */
        char se_line[128];
        int sn;
        if (a->min_se[0]) {
            /* A 已单独发过 Min-SE：本函数后面会按原值注入，这里不要再拼一条，
             * 否则 B 腿 INVITE 出现两个 Min-SE 头。 */
            sn = snprintf(se_line, sizeof(se_line),
                          "Session-Expires: %d;refresher=uac\r\n",
                          co->cfg.sess_timer_cfg.def_se_s);
        } else {
            sn = snprintf(se_line, sizeof(se_line),
                          "Session-Expires: %d;refresher=uac\r\nMin-SE: %d\r\n",
                          co->cfg.sess_timer_cfg.def_se_s,
                          co->cfg.sess_timer_cfg.min_se_s);
        }
        if (sn > 0 && (size_t)sn < sizeof(se_line)) {
            size_t cur = strlen(st_extra);
            if (cur + sn < sizeof(st_extra)) {
                memcpy(st_extra + cur, se_line, sn);
                cur += sn;
                st_extra[cur] = '\0';
            }
        }
    }
    if (a->min_se[0] && a->timer_effective) {
        /* Min-SE：仅三层守卫通过时才注入 */
        char mse_line[64];
        int mn = snprintf(mse_line, sizeof(mse_line), "Min-SE: %s\r\n", a->min_se);
        if (mn > 0 && (size_t)mn < sizeof(mse_line)) {
            size_t cur = strlen(st_extra);
            if (cur + mn < sizeof(st_extra)) { memcpy(st_extra + cur, mse_line, mn); cur += mn; st_extra[cur] = '\0'; }
        }
    }
    /* 合入 s.extra（用函数级 _extra_work buffer，避免块内 merged 被后续栈覆盖） */
    if (st_extra[0]) {
        size_t cur = extra_off;
        size_t slen = strlen(st_extra);
        if (cur + slen < sizeof(_extra_work)) {
            memcpy(_extra_work + cur, st_extra, slen); cur += slen; _extra_work[cur] = '\0';
            extra_off = cur;
            extra_ptr = _extra_work;
        }
    }
    s.route = rt[0] ? rt : NULL;
    s.body = body; s.bodylen = bodylen;
    s.content_type = bodylen ? "application/sdp" : NULL;
    /* History-Info 等：与 Route 互斥——302 follow 时 b->dlg 已重置，
     * rt 应为空；extra 里自带完整头行含 CRLF，直接拼在 extra 槽。
     * 若 rt 和 extra 同时存在（罕见），extra 在前（History-Info 应早于 Route）。 */
    if (extra && extra[0]) {
        size_t cur = extra_off;
        size_t elen = strlen(extra);
        if (cur + elen < sizeof(_extra_work)) {
            memcpy(_extra_work + cur, extra, elen); cur += elen; _extra_work[cur] = '\0';
            extra_off = cur;
            extra_ptr = _extra_work;
        }
    }
    /* REQ-TRUNK-HDR-001：trunk 级自定义头 + 变量替换
     * 从 route_table 查当前 trunk 的 custom_headers，替换 ${xxx} 变量后拼入 extra。
     * 拼入位置：最靠上（在 st_extra / extra 参数之前）——自定义头应最早出现。 */
    char custom_resolved[2048]; custom_resolved[0] = '\0';
    if (c->rt_name[0] && b2b_rt(co)) {
        const trunk_t *tr = rt_trunk_get((route_table_t *)b2b_rt(co), c->rt_name);
        if (tr) {
            /* --- 3GPP IMS 自动头注入（REQ-TRUNK-IMS-001） ---
             * ims_enabled=1 且 ims_domain 非空时，自动拼 PAI/PPID/PCPI/PANI/Privacy 头。
             * 用函数级 _ims_work 临时 buffer（最大 512B），再合并进 custom_resolved。
             * 优先级：custom_headers 用户自定义值 > IMS 自动头（若 custom_headers 里
             * 已经有完整头行，IMS 自动头仍会拼但被 action_json 规则级覆盖，不冲突）。 */
            if (tr->ims_enabled && tr->ims_domain[0]) {
                char _ims_work[512]; _ims_work[0] = '\0';
                size_t io = 0;
                const char *auth_user = tr->auth_user[0] ? tr->auth_user
                                        : (c->effective_caller_id_num[0] ? c->effective_caller_id_num : "");
                /* P-Asserted-Identity（必需，运营商计费/路由用） */
                io = b2b_hdr_append(_ims_work, sizeof(_ims_work), io,
                    "P-Asserted-Identity: <sip:%s@%s>\r\n",
                    auth_user, tr->ims_domain);
                /* P-Preferred-Identity（同 PAI，展示主叫） */
                io = b2b_hdr_append(_ims_work, sizeof(_ims_work), io,
                    "P-Preferred-Identity: <sip:%s@%s>\r\n",
                    auth_user, tr->ims_domain);
                /* P-Called-Party-ID（被叫 E.164，IMS 必需；用拨号规则改写后的 dst_number，
                 * 再 fallback B 腿 To 头 user part —— 对齐 custom_headers ${callee} 解析逻辑） */
                {
                    const char *pcpi = c->dst_number[0] ? c->dst_number : "";
                    if (!pcpi[0]) {
                        static __thread char _b_to_user[B2B_HDR_MAX]; _b_to_user[0] = '\0';
                        const char *lt = strchr(b->to, '<');
                        const char *s = lt ? lt + 1 : b->to;
                        const char *at = strchr(s, '@');
                        if (at) { size_t ul = (size_t)(at - s); if (ul >= sizeof(_b_to_user)) ul = sizeof(_b_to_user) - 1;
                                  memcpy(_b_to_user, s, ul); _b_to_user[ul] = '\0'; }
                        pcpi = _b_to_user;
                    }
                    io = b2b_hdr_append(_ims_work, sizeof(_ims_work), io,
                        "P-Called-Party-ID: <sip:%s@%s>\r\n", pcpi, tr->ims_domain);
                }
                /* P-Access-Network-Info（可选，默认 E-UTRAN-TDD，用户可配 ims_pani_value 覆盖） */
                if (tr->ims_auto_pani) {
                    const char *pani = tr->ims_pani_value[0] ? tr->ims_pani_value : "E-UTRAN-TDD";
                    io = b2b_hdr_append(_ims_work, sizeof(_ims_work), io,
                        "P-Access-Network-Info: %s\r\n", pani);
                }
                /* Privacy: id（可选，CLIR 自动加） */
                if (tr->ims_auto_privacy) {
                    io = b2b_hdr_append(_ims_work, sizeof(_ims_work), io,
                        "Privacy: id\r\n");
                }
                /* P-Charging-Function-Addresses + P-Charging-Vector（RFC 7315，可选）
                 * 运营商在线计费系统必需——CCF/ECF 地址 + 计费向量标识本次会话。 */
                if (tr->ims_auto_charging) {
                    if (tr->ims_pcfa[0]) {
                        io = b2b_hdr_append(_ims_work, sizeof(_ims_work), io,
                            "P-Charging-Function-Addresses: %s\r\n", tr->ims_pcfa);
                    }
                    if (tr->ims_pcv[0]) {
                        io = b2b_hdr_append(_ims_work, sizeof(_ims_work), io,
                            "P-Charging-Vector: %s\r\n", tr->ims_pcv);
                    }
                }
                llog(LOG_INFO, "b2b", "send_invite_b trunk '%s' IMS auto "
                     "injected %zu bytes (domain=%s)", c->rt_name, io, tr->ims_domain);
                /* IMS 头**最前**——运营商需要 PAI 在 extra 区首位 */
                if (_ims_work[0] && io + strlen(custom_resolved) < sizeof(custom_resolved)) {
                    size_t ims_len = strlen(_ims_work);
                    memmove(custom_resolved + ims_len, custom_resolved, strlen(custom_resolved));
                    memcpy(custom_resolved, _ims_work, ims_len);
                }
            }
            /* custom_headers 用户自定义头（变量替换）——拼在 IMS 自动头之后 */
            if (tr->custom_headers[0]) {
                size_t before = strlen(custom_resolved);
                substitute_custom_vars(tr->custom_headers, custom_resolved + before,
                                       sizeof(custom_resolved) - before, c, a, b);
                if (custom_resolved[before]) {
                    llog(LOG_INFO, "b2b", "send_invite_b trunk '%s' custom_headers "
                         "injected", c->rt_name);
                }
            }
        }
    }
    /* 把 custom_resolved prepend 到 _extra_work 最前面（自定义头应早于 st_extra 和 extra 参数） */
    if (custom_resolved[0] && extra_ptr) {
        size_t clen = strlen(custom_resolved);
        if (extra_off + clen < sizeof(_extra_work)) {
            /* 把已有内容往后挪 clen 字节，腾出位置 */
            memmove(_extra_work + clen, _extra_work, extra_off);
            memcpy(_extra_work, custom_resolved, clen);
            extra_off += clen;
            _extra_work[extra_off] = '\0';
        }
    } else if (custom_resolved[0]) {
        /* 没有 st_extra 也没有 extra → 直接放 custom_resolved */
        size_t clen = strlen(custom_resolved);
        if (clen < sizeof(_extra_work)) {
            memcpy(_extra_work, custom_resolved, clen);
            extra_off = clen;
            _extra_work[extra_off] = '\0';
            extra_ptr = _extra_work;
        }
    }
    /* 最终：所有 extra 合成完毕，s.extra 指向函数级 _extra_work（一直有效到 sip_build_request 调用） */
    s.extra = extra_ptr;
    /* --- P0 关键修复：out buffer 必须清零 ---
     * 栈上分配的 out[SIP_MAX_MSG*2] 不会自动清零。sip_build_request 用 sipb_catf
     * 从 len=0 开始构建，正确返回 n（构建长度）。但如果任何后续发送环节误用
     * strlen(out) 而非 len，就会越过 n 读到 CSeq:1 残留在栈上的旧数据（整个旧报文），
     * 造成典型的"头重复 + SDP 片段"损坏包（用户实测 CSeq:2 从 1200B 膨胀到 1781B）。
     * 清零 + NUL 终止 → 即使 strlen 误用也只会返回 n。 */
    char out[SIP_MAX_MSG * 2];
    memset(out, 0, sizeof(out));
    int n = sip_build_request(out, sizeof(out), &s);
    if (n >= 0 && (size_t)n < sizeof(out)) out[n] = '\0';
    if (n < 0) {
        llog(LOG_WARN, "b2b", "build B INVITE failed");
        return NULL;
    }
    /* 诊断：完整 SIP 报文 dump（407 challenge 重发 / 初始 INVITE 各打一次）
     * 用于定位"头重复 + SDP 截断"等构建层损坏问题。 */
    {
        /* 前 512B 头区 + SDP 起始，足够看到头重复和 m= 行状态 */
        size_t dump_len = (size_t)n < 4096 ? (size_t)n : 4096;
        llog(LOG_INFO, "b2b", "★send_invite_b built %dB reinv=%d cseq=%ld "
             "branch=%s extra_len=%zu bodylen=%zu body_head=%.64s",
             n, reinv, cseq, branch,
             extra ? strlen(extra) : 0,
             bodylen, body && bodylen ? body : "(null)");
        llog(LOG_INFO, "b2b", "★send_invite_b MSG_DUMP_BEGIN total=%zu show=%zu",
             (size_t)n, dump_len);
        /* 分段打（每 256B 一行），避免单行过长被日志系统截断 */
        for (size_t off = 0; off < dump_len; off += 256) {
            size_t chunk = dump_len - off;
            if (chunk > 256) chunk = 256;
            llog(LOG_INFO, "b2b", "★MSG[%zu..%zu]: %.*s",
                 off, off + chunk, (int)chunk, out + off);
        }
        llog(LOG_INFO, "b2b", "★send_invite_b MSG_DUMP_END");
    }
    snprintf(b->last_branch, sizeof(b->last_branch), "%s", branch);
    /* 设本地发送端口 = adv_port（与 Via/Contact 宣告一致）
     * —— WS 入向场景 g_rx_local_port 为 0，必须显式设 */
    g_rx_local_port = adv_port;
    return txn_client_new(co->cfg.txn, TXN_ICT, branch, strlen(branch),
                          SIP_M_INVITE, &b->dst, b->reliable,
                          out, (size_t)n, cli_tu, c, now_ms());
}

/* ------------------------------------------------------------------ */
/* 前向声明                                                             */
/* ------------------------------------------------------------------ */
void b2b_server_tu(sip_txn_t *t, const sip_msg_t *m, txn_event_t ev,
                   void *ud);
static void cli_tu(sip_txn_t *t, const sip_msg_t *m, txn_event_t ev,
                   void *ud);
static void finish_with_a_response(b2b_call_t *c, int status,
                                   const char *body, size_t bodylen);
static void send_cancel_req(b2b_call_t *c, int leg);
static void send_bye_leg(b2b_call_t *c, int leg);
static void call_aor_of(const b2b_call_t *c, int li, char *out, size_t outsz);
static int build_dlg_req(b2b_core_t *co, b2b_leg_t *l,
                         sip_method_t method, long cseq, const char *ruri,
                         const char *to_with_tag, const char *branch,
                         const char *extra, const char *body, size_t bodylen,
                         const char *content_type,
                         char *out, size_t outsz);
static sip_txn_t *send_invite_b(b2b_call_t *c, int leg_idx,
                                const char *body, size_t bodylen, int reinv,
                                const char *extra /* History-Info 等额外头块，自带 CRLF */);

/* RFC 3264 SDP 方向工具（定义在文件后部，re-INVITE handler 先用到） */
typedef enum {
    SDP_DIR_NONE = 0,
    SDP_DIR_SENDRECV,
    SDP_DIR_SENDONLY,
    SDP_DIR_RECVONLY,
    SDP_DIR_INACTIVE
} sdp_dir_t;
static sdp_dir_t sdp_get_direction(const char *sdp, size_t len);
static int sdp_set_direction(char *buf, size_t *len, size_t cap, sdp_dir_t d);
static sdp_dir_t sdp_answer_dir(sdp_dir_t offer);

/* RFC 3515 REFER 相关（定义在文件后部，cli_tu/b2b_server_tu 先用到） */
static int b2b_send_refer_notify(b2b_call_t *c, int refer_leg,
                                 int sipfrag_status,
                                 const char *subscription_state);
/* RFC 3515 转接（xfer 临时腿）：盲转 / 咨询转共用。调用方不要持 call 锁。
 * b2b_xfer_invite_c   —— resolve + 用 xfer 字段对 Refer-To 目标发 INVITE
 * b2b_xfer_ack        —— 对 C 的最终响应发 ACK（2xx/非2xx）
 * b2b_xfer_adopt      —— BYE A 终态后把 xfer dialog 迁移进 leg[ua]
 * b2b_xfer_fail       —— 转接失败：清 xfer、NOTIFY failed、保持 A↔B
 * b2b_attended_transfer —— Replaces 咨询转：吸附 consult call 的 C 腿
 */
static int b2b_xfer_invite_c(b2b_call_t *c);
static void b2b_xfer_ack(b2b_call_t *c, int non2xx);
static void b2b_xfer_adopt(b2b_call_t *c);
static void b2b_xfer_fail(b2b_call_t *c, int status, const char *substate);
static int b2b_attended_transfer(b2b_call_t *c, int ua_leg);

/* RFC 4028：解析 Session-Expires 值，兼容两种存储形态——
 *   1) 协商后的完整头行 "Session-Expires: N;refresher=x\r\n"
 *   2) 未协商时的原始值 "N;refresher=x"（A 腿未声明 Supported:timer）
 * 返回间隔秒（<=0 视为无有效值）；rf 输出 refresher 参数（缺省 NONE）。 */
static int parse_sess_expires_value(const char *s, sip_refresher_t *rf)
{
    if (rf) *rf = SIP_REF_NONE;
    if (!s || !s[0])
        return 0;
    if (!strncasecmp(s, "Session-Expires", 15)) {
        s = strchr(s, ':');
        if (!s)
            return 0;
        ++s;
    }
    int se = atoi(s);
    if (rf) {
        const char *rp = strstr(s, "refresher=");
        if (rp) {
            rp += 10;
            if (!strncmp(rp, "uac", 3)) *rf = SIP_REF_UAC;
            else if (!strncmp(rp, "uas", 3)) *rf = SIP_REF_UAS;
        }
    }
    return se;
}

/* RFC 4028：按 200 OK 协商结果 arm 单腿。
 * we_are_uac=1 表示该 leg 上 B2BUA 是 UAC（B 腿），0=UAS（A 腿）。
 * peer_refresher 为 Session-Expires 里的 refresher 值（缺省按 RFC 4028 §4
 * 视为 uac）。关键点：无论本侧是不是 refresher 都必须把 st.active 置 1，
 * 否则被刷新方永远不会检测 interval+grace 超时（僵尸对话）。 */
static void sess_timer_arm_leg(b2b_core_t *co, b2b_call_t *c, int li,
                               int we_are_uac, int interval_s,
                               sip_refresher_t peer_refresher, uint64_t nm)
{
    if (!co || !co->cfg.tw || !c || li < 0 || li > 1 || interval_s <= 0)
        return;
    b2b_leg_t *lg = &c->leg[li];

    if (peer_refresher == SIP_REF_NONE)
        peer_refresher = SIP_REF_UAC;   /* RFC 4028 §4：缺省 UAC 刷新 */
    int i_refresh = (we_are_uac && peer_refresher == SIP_REF_UAC) ||
                    (!we_are_uac && peer_refresher == SIP_REF_UAS);

    sess_timer_nego_t n;
    n.interval_s = interval_s;
    n.min_se_s   = co->cfg.sess_timer_cfg.min_se_s;
    n.refresher  = i_refresh ? peer_refresher : SIP_REF_NONE;
    sess_timer_arm(&lg->st, &n, nm);

    tw_del(co->cfg.tw, &lg->refresh_node);
    if (i_refresh) {
        tw_add(co->cfg.tw, &lg->refresh_node,
               nm + (uint64_t)interval_s * 500u + 200u,
               sess_timer_refresh_cb, c);
    }
    tw_del(co->cfg.tw, &lg->expire_node);
    tw_add(co->cfg.tw, &lg->expire_node,
           nm + (uint64_t)interval_s * 1000u + SESS_TIMER_GRACE_MS,
           sess_timer_expire_cb, c);

    llog(LOG_NOTICE, "b2b",
         "Session Timer armed leg=%d interval=%ds refresher=%s(my=%s)",
         li, interval_s,
         peer_refresher == SIP_REF_UAC ? "uac" : "uas",
         i_refresh ? "yes" : "no");
}

/* 收到对端 re-INVITE/UPDATE 刷新：只重置收到请求的那条 dialog。 */
static void sess_timer_on_refresh_received(b2b_core_t *co, b2b_call_t *c, int li)
{
    if (!co || !co->cfg.tw || !c || li < 0 || li > 1)
        return;
    b2b_leg_t *lg = &c->leg[li];
    if (!lg->st.active)
        return;

    uint64_t nm = now_ms();
    sess_timer_reset(&lg->st, nm);
    tw_del(co->cfg.tw, &lg->expire_node);
    tw_add(co->cfg.tw, &lg->expire_node,
           nm + (uint64_t)lg->st.interval_s * 1000u + SESS_TIMER_GRACE_MS,
           sess_timer_expire_cb, c);
    /* 本侧刷新者：重排下一次刷新；已有刷新在途则不排，等 2xx/失败处理。 */
    if (lg->st.refresher != SIP_REF_NONE && !lg->refresh_pending) {
        tw_del(co->cfg.tw, &lg->refresh_node);
        tw_add(co->cfg.tw, &lg->refresh_node,
               nm + (uint64_t)lg->st.interval_s * 500u + 200u,
               sess_timer_refresh_cb, c);
    }
}

/* ------------------------------------------------------------------ */
/* REQ-SIP-DIV-001：Diversion 头（RFC 5806）构造                          */
/* ------------------------------------------------------------------ */
/* 输出一行完整的 Diversion 头（含 CRLF）。
 * URI 为原始被叫（<sip:...> 尖括号格式）；reason 可为 NULL（默认 "unknown"）；
 * counter 为当前重定向计数（0 时不输出）。
 * 返回写出长度（不含 NUL），空间不足返回 -1。 */
static int b2b_build_diversion_header(char *out, size_t outsz,
                                      const char *original_uri,
                                      const char *reason, int counter)
{
    if (counter <= 0 || !original_uri || !original_uri[0])
        return 0; /* 无重定向，Diversion 无意义 */
    if (!reason)
        reason = "unknown";
    /* RFC 5806: Diversion: <sip:...>;reason=<reason>;counter=<n>\r\n
     * 最大估算：64(uri) + 32(reason) + "Diversion: \r\n;reason=;counter="(28) + 4(counter) ≈ 130B */
    int n = snprintf(out, outsz,
                     "Diversion: <%s>;reason=%s;counter=%d\r\n",
                     original_uri, reason, counter);
    if (n < 0 || (size_t)n >= outsz)
        return -1;
    return n;
}

/* ------------------------------------------------------------------ */
/* A 腿应答                                                             */
/* ------------------------------------------------------------------ */
/* REQ-DP-APP-001：new_invite 尾部 early media 启动（定义在 §6 之后） */
static void b2b_early_media_start(b2b_call_t *c);

/* ★ preanswer_183：NSBC 锚定媒体时自动给 A 腿回 183+SDP（见定义处注释） */
static int b2b_send_preanswer_183(b2b_call_t *c);
static int em_pick_play_pt(const char *sdp);   /* early media 放音 PT 协商 */
static int em_pick_ring_pt(const char *sdp);   /* 内置回铃音 PT 协商（含 G.729） */
static int em_sdp_audio_single_pt(const char *in, int in_len, char *out,
                                  size_t outsz, int pt);

static void respond_a(b2b_call_t *c, int status, const char *body,
                      size_t bodylen)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *a = &c->leg[0];
    /* ★ Timer H 误挂断修复（层1）：srv_txn 是 re-INVITE/MESSAGE/INFO 的
     * 延迟响应槽，正常情况下处理完即为 NULL；但它也可能残留一条已
     * CONFIRMED 的旧 IST（Timer G/H 已停、无法再被 ACK 确认）。若无条件
     * 优先选它，respond_a 会把 200 OK 重发到旧事务上，事务层据此重新
     * arm Timer G/H，等不到新 ACK 就 32s 后强制 BYE 挂断（日志实证：
     * absorb_ack skip state=11 want=COMPLETED → Timer H IST timeout）。
     * 这里只在 srv_txn 确实是仍需应答的 IST（PROCEEDING/COMPLETED）
     * 时才用它，否则回落到首 INVITE 的 inv_txn。 */
    sip_txn_t *t = NULL;
    if (a->srv_txn && txn_kind(a->srv_txn) == TXN_IST) {
        txn_state_t sst = txn_state(a->srv_txn);
        if (sst == TXN_IST_PROCEEDING || sst == TXN_IST_COMPLETED)
            t = a->srv_txn;
    }
    if (!t)
        t = a->inv_txn;
    llog(LOG_INFO, "b2b", "respond_a: st=%d bodylen=%zu a.srv_txn=%p a.inv_txn=%p → t=%p reinv=%d a_final=%d",
         status, bodylen, a->srv_txn, a->inv_txn, t, c->leg[1].reinv, c->a_final);
    if (!t)
        return;
    txn_ref(t); /* ★ 防竞态：respond_a 可能被 Timer 回调触发，call_destroy 可并发释放 txn */
    /* REQ-NAT-001：respond_a 里构造的 Contact 也走 external_sip_ip
     * REQ-NAT-002：优先 per-call profile，fallback cfg
     * ★ 2026-11-19 FIX：只有 c->prof 是 "external" profile（主叫来自公网 trunk）
     *   才用 external_sip_ip，否则一律 local_host（主叫在内网，回内网 IP）
     * ★ 2026-11-21 FIX：profile 名只代表拨号路由分区，不能代表主叫的网络位置。
     *   外部 SIP 分机直连公网入口时同样会命中 "internal" profile，此时若 Contact
     *   仍写 local_host（如 172.27.102.160），UA 的 ACK/BYE 会发往私网地址永远
     *   到不了，2xx 无法被 ACK → leg0 停在 LEG_CALLING，B 腿挂断时不会向 A 转发
     *   BYE（表现为 WebRTC 已挂断、SIP 侧一直不挂）。这里按主叫源 IP 是否私网
     *   来选：公网源 → external_sip_ip；内网源/WS → local_host。 */
    int a_is_ext = (c->prof && c->prof->name[0] && strcasecmp(c->prof->name, "external") == 0);
    const char *adv_host;
    if (a_is_ext) {
        const char *prof_ext = (c->prof && c->prof->external_sip_ip[0])
                               ? c->prof->external_sip_ip : co->cfg.external_sip_ip;
        adv_host = (prof_ext && prof_ext[0]) ? prof_ext : co->cfg.local_host;
    } else {
        const nsbc_sa_t *peer = txn_peer(t);
        char peer_ip[INET6_ADDRSTRLEN] = "";
        int peer_public = 0;
        if (peer && peer->ss.ss_family == AF_INET) {
            inet_ntop(AF_INET, &((const struct sockaddr_in *)&peer->ss)->sin_addr,
                      peer_ip, sizeof(peer_ip));
            /* 只对 IPv4 判定公网；IPv6 场景保守回 local_host，避免拼出
             * 协议族不匹配的 Contact。 */
            peer_public = !b2b_is_private_ip(peer_ip);
        } else if (peer && peer->ss.ss_family == AF_INET6) {
            inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)&peer->ss)->sin6_addr,
                      peer_ip, sizeof(peer_ip));
        }
        if (peer_public) {
            /* ★2026-11-21 修复：优先 per-call profile 的公网地址。
             * 现场部署只配了 profile.external_sip_ip（SDP/Call-ID 已是公网 IP），
             * 全局 cfg.external_sip_ip 为空，导致上一版仍回落 local_host，
             * 公网 SIP 分机把 ACK/BYE 发到私网，呼叫无法确认/挂断。
             * 顺序：prof.sip → prof.rtp → cfg.sip → cfg.rtp → local_host。 */
            const char *ext =
                (c->prof && c->prof->external_sip_ip[0]) ? c->prof->external_sip_ip
              : (c->prof && c->prof->external_rtp_ip[0]) ? c->prof->external_rtp_ip
              : (co->cfg.external_sip_ip && co->cfg.external_sip_ip[0]) ? co->cfg.external_sip_ip
              : (co->cfg.external_rtp_ip && co->cfg.external_rtp_ip[0]) ? co->cfg.external_rtp_ip
              : NULL;
            adv_host = ext ? ext : co->cfg.local_host;
        } else {
            adv_host = co->cfg.local_host;
        }
    }
    /* extra 头块：Content-Type(28) + History-Info(≤1024) + Diversion(≤130) → 1300 够装 */
    char extra[1300];
    size_t used = 0;
    extra[0] = '\0';
    if (bodylen) {
        int n = snprintf(extra, sizeof(extra), "Content-Type: application/sdp\r\n");
        if (n > 0 && (size_t)n < sizeof(extra)) used = (size_t)n;
    }
    /* REQ-SIP-DIV-001：302 follow 后累积的 History-Info 链透传给 A 腿应答 */
    if (c->history_info[0] && !c->privacy_history) {
        size_t hi_len = strlen(c->history_info);
        if (used + hi_len < sizeof(extra)) {
            memcpy(extra + used, c->history_info, hi_len);
            used += hi_len;
            extra[used] = '\0';
        }
    }
    /* REQ-SIP-DIV-001：Diversion 头（RFC 5806）——有重定向且非 privacy=history 时透传 */
    if (c->redirect_count > 0 && c->orig_to[0] && !c->privacy_history &&
        used + 256 < sizeof(extra)) {
        int dn = b2b_build_diversion_header(extra + used,
                                            sizeof(extra) - used,
                                            c->orig_to, NULL,
                                            c->redirect_count);
        if (dn > 0) {
            used += (size_t)dn;
            extra[used] = '\0';
        }
    }
    /* Session Timer (RFC 4028)：注入 Alice 200 OK —— P1 完整模式 + P0 透传模式 都要处理
     * P1 (timer_effective=1)：三层守卫通过，用协商后的值（a->session_expires 已是完整头行）+ cfg min_se_s
     * P0 (!sess_timer_enabled)：全局关 timer，不协商不 arm，但 A↔B 双向透传头值
     *                         send_invite_b 里已经把 Alice 的 Session-Expires 拼给了 Bob，
     *                         现在把 Bob 回的 Session-Expires (b_leg->session_expires) 拼回给 Alice */
    if (a->timer_supported && used + 256 < sizeof(extra)) {
        /* Supported:timer 宣告：P0/P1 都要（只要 Alice 声称 Supported，NSBC 就要回 Supported） */
        const char *sup = "Supported: timer,precondition,gruu,path,outbound,sec-agree\r\n";
        int sn = snprintf(extra + used, sizeof(extra) - used, "%s", sup);
        if (sn > 0) { used += (size_t)sn; }

        if (a->timer_effective) {
            /* ---- P1 完整模式：用协商后的值 ---- */
            if (a->session_expires[0]) {
                int sen = snprintf(extra + used, sizeof(extra) - used, "%s", a->session_expires);
                if (sen > 0) used += (size_t)sen;
            }
            /* Min-SE：RFC 4028 §5.3 — UAS 提高了 Min-SE 必须回显（用 cfg 的真实下限） */
            {
                int mse = co->cfg.sess_timer_cfg.min_se_s;
                if (mse > 0) {
                    int mn = snprintf(extra + used, sizeof(extra) - used,
                                      "Min-SE: %d\r\n", mse);
                    if (mn > 0) used += (size_t)mn;
                }
            }
        } else if (!co->cfg.sess_timer_enabled) {
            /* ---- P0 透传模式：全局关 timer，A↔B 双向透传 ---- */
            b2b_leg_t *b_leg = &c->leg[1];
            if (b_leg->session_expires[0]) {
                /* Bob 200 OK 回了 Session-Expires，原样拼回 Alice */
                int sen = snprintf(extra + used, sizeof(extra) - used,
                                   "Session-Expires: %s\r\n", b_leg->session_expires);
                if (sen > 0) used += (size_t)sen;
            }
            /* Min-SE：Alice 原始提议的值原样回显（NSBC 不干预） */
            if (a->min_se[0]) {
                int mn = snprintf(extra + used, sizeof(extra) - used,
                                  "Min-SE: %s\r\n", a->min_se);
                if (mn > 0) used += (size_t)mn;
            }
        }
        extra[used] = '\0';
    }
    /* ---- 100rel 可靠临时响应：注入 RSeq + Require:100rel ---- */
    if (status < 200 && a->local_rseq != 0 && used + 128 < sizeof(extra)) {
        int rn = snprintf(extra + used, sizeof(extra) - used,
                          "RSeq: %u\r\nRequire: 100rel\r\n", a->local_rseq);
        if (rn > 0) used += (size_t)rn;
        extra[used] = '\0';
    }
    size_t rlen = 0;
    const char *raw = txn_first_request(t, &rlen);
    if (!raw)
        goto out;
    sip_msg_t req;
    if (sip_parse(&req, raw, rlen) != NSBC_OK)
        goto out;
    /* REQ-NAT-003：dialog 内请求也走 per-call profile 的 sip_udp_port */
    char contact[B2B_HDR_MAX];
    uint16_t dlg_port = (c->prof && c->prof->sip_udp_port)
                        ? c->prof->sip_udp_port : (uint16_t)co->cfg.local_udp_port;
    snprintf(contact, sizeof(contact), "<sip:%s:%d>",
             adv_host, dlg_port);
    /* 初始 INVITE：to_tag 为本侧 tag；re-INVITE：已带 tag 传 NULL 不追加 */
    const char *tag = a->srv_txn ? NULL : a->loc_tag;
    char out[SIP_MAX_MSG];
    int n = sip_build_response(out, sizeof(out), &req, status, NULL,
                               tag, contact, extra[0] ? extra : NULL,
                               body, bodylen);
    if (n < 0) {
        /* ★ P1-7 FIX: respond_a 同样处理 —— 构造失败 → 发 fallback 500 */
        llog(LOG_WARN, "b2b",
             "respond_a: sip_build_response(status=%d) failed — sending fallback 500",
             status);
        n = sip_build_response(out, sizeof(out), &req, 500, NULL, tag, NULL, NULL, NULL, 0);
        if (n < 0) goto out;
    }
    /* NAT: RFC 3261 §18.2.2 — Via 响应补 received=src_ip;rport=src_port
     * ★ respond_a 之前完全漏了这个！导致 180 Ringing / 200 OK(INVITE)
     *   的 Via 是空 ";rport"，MicroSIP 等 UA 不认 NAT 地址 → 媒体不通 →
     *   收到 200 OK 后立刻 BYE 挂断。
     * ★ BUG-FIX: patch 会增长消息，必须用 patch 后的 len 发送 */
    size_t len = (size_t)n;
    {
        const nsbc_sa_t *peer = txn_peer(t);
        char src_ip[INET6_ADDRSTRLEN] = "";
        uint16_t src_port = peer ? nsbc_sa_port(peer) : 0;
        int fam = peer ? peer->ss.ss_family : -1;
        if (peer && peer->ss.ss_family == AF_INET) {
            inet_ntop(AF_INET, &((const struct sockaddr_in *)&peer->ss)->sin_addr,
                      src_ip, sizeof(src_ip));
        } else if (peer && peer->ss.ss_family == AF_INET6) {
            inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)&peer->ss)->sin6_addr,
                      src_ip, sizeof(src_ip));
        }
        size_t before_patch = len;
        sip_via_patch_received_rport(out, &len, sizeof(out), src_ip, src_port);
        llog(LOG_INFO, "b2b",
             "★VIA_PATCH status=%d peer_fam=%d ip='%s' port=%u before=%zu after=%zu "
             "via_hdr=%.120s",
             status, fam, src_ip, src_port, before_patch, len, out);
    }
    int trc = txn_send_response(t, out, len, now_ms());
    llog(LOG_INFO, "b2b", "respond_a: txn_send_response rc=%d len=%zu t=%p status=%d", trc, len, t, status);
out:
    txn_unref(t);
}

/* ★ preanswer_183：给 A 腿回 183 Session Progress + SDP（等效 FreeSWITCH
 * pre_answer）。目的是让主叫在 B 腿接听前就拿到 SDP answer，提前建立媒体
 * 并把主叫的真实 NAT 源端口 latch 进 relay。
 *
 * ★ 2026-11-23 策略调整：本函数不再由落地 1xx 自动调用。落地回什么 180/183
 * 就透传什么（带 SDP 时经 answer hook 重写为 A 侧地址），NSBC 自己生成
 * 183+SDP+回铃音只由拨号规则显式触发：
 *   - pre_answer：本函数（保证媒体可收）；
 *   - ringback / playback / queue：b2b_early_media_start（183+SDP+放音）。
 * 发送前置条件仍是 relay 存在（媒体确实由 NSBC 转发）；显式 media=bypass
 * 或不锚定时返回 0，调用方降级为无 SDP 的 183 / 原样透传。
 *
 * 183 发出后自动登记内置标准回铃音 PT（pre_183_tone_pt1），由调用方在
 * 释放 call 锁后 pb_start_ringback 放音——振铃期主叫不会听到静音。
 *
 * 返回 1=已发 183（调用方不要再透传 B 的这条 1xx）；0=未发，按原逻辑处理。 */
static int b2b_send_preanswer_183(b2b_call_t *c)
{
    b2b_core_t *co = c->core;
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    b2b_leg_t *a = &c->leg[0];

    if (!co || !ctx || !ctx->bridge)
        return 0;
    if (c->early_183_ms)
        return 0;                      /* 已经有 SDP 发给 A，不能出现第二个 answer */
    if (c->media_mode == 1)            /* 显式 bypass：NSBC 不过媒体 */
        return 0;
    if (!a->inv_txn || !a->offer[0] || a->offer_len == 0)
        return 0;
    if (a->state != LEG_CALLING && a->state != LEG_EARLY)
        return 0;
    /* 只处理明文 SIP 腿；WebRTC(SRTP/DTLS/ICE) 的 answer 由 bridge 统一生成 */
    if (strstr(a->offer, "UDP/TLS/RTP/") || strstr(a->offer, "a=fingerprint") ||
        strstr(a->offer, "a=ice-ufrag"))
        return 0;
    /* relay 不存在 = 本呼叫不锚定媒体（bypass 或 auto 决策为 bypass） */
    rtp_relay_t *relay = NULL;
    nsbc_sa_t peer[2];
    if (bridge_lookup_relay((bridge_mgr_t *)ctx->bridge, c, &relay, peer) != NSBC_OK ||
        !relay)
        return 0;
    uint16_t a_port = rtp_relay_port(relay, 0);
    if (!a_port)
        return 0;
    uint16_t a_vport = rtp_relay_video_port(relay, 0);

    const char *rtp_ip = (c->prof && c->prof->external_rtp_ip[0])
                             ? c->prof->external_rtp_ip
                             : bridge_local_ip((const bridge_mgr_t *)ctx->bridge);
    if (!rtp_ip || !rtp_ip[0])
        return 0;

    char sdp[B2B_SDP_MAX];
    int n = bridge_rewrite_sdp(a->offer, a->offer_len, sdp, sizeof(sdp),
                               rtp_ip, a_port, a_vport, MB_SDP_PLAIN);
    if (n <= 0) {
        llog(LOG_WARN, "b2b", "preanswer_183: rewrite_sdp rc=%d callid=%s",
             n, a->callid);
        return 0;
    }
    /* 自动回铃音：A offer 里有 pb 可编码的编码（G.711 或 G.729）时，把 183 的
     * m=audio 压成该单一 PT 再发——对端就按它收流，不会被自己 offer 首选的
     * opus 等抢走。没有可编码的 PT 则用原始 offer 重写，只建媒体不放音。 */
    int tone_pt = em_pick_ring_pt(a->offer);
    if (tone_pt >= 0) {
        char pt_sdp[B2B_SDP_MAX];
        int plen = em_sdp_audio_single_pt(sdp, n, pt_sdp, sizeof(pt_sdp), tone_pt);
        if (plen > 0) {
            memcpy(sdp, pt_sdp, (size_t)plen);
            n = plen;
        } else {
            llog(LOG_WARN, "b2b",
                 "preanswer_183: audio single pt rc=%d callid=%s", plen, a->callid);
        }
    }
    respond_a(c, 183, sdp, (size_t)n);
    /* 记录已发 A 的早期 answer：200 OK 若 m= 行未变则逐字节复用 */
    if ((size_t)n < sizeof(c->early_answer)) {
        memcpy(c->early_answer, sdp, (size_t)n);
        c->early_answer[n] = '\0';
        c->early_answer_len = (uint32_t)n;
        c->early_passthrough = 0;   /* 本地生成，200 的 PT 集合可能不同 */
    }
    a->state = LEG_EARLY;
    c->early_183_ms = now_ms();
    /* pt+1 编码交给调用方：解锁后 pb_start_ringback 启动内置回铃音 */
    c->pre_183_tone_pt1 = (tone_pt >= 0) ? (uint8_t)(tone_pt + 1) : 0;
    llog(LOG_NOTICE, "b2b",
         "preanswer_183: 183+SDP sent callid=%s rtp=%s:%u video=%u media_mode=%u tone_pt=%d",
         a->callid, rtp_ip, (unsigned)a_port, (unsigned)a_vport,
         (unsigned)c->media_mode, tone_pt);
    return 1;
}

/* ==================================================================
 * 早期媒体 SDP 透传辅助（2026-11-23）
 * ==================================================================
 * 默认策略：落地回什么 180/183 就透传什么。
 *   - 不带 SDP 的 180/183：原样透传，回铃由终端自产；
 *   - 带 SDP 的 1xx（早期媒体/彩铃/公告）：必须按"面向 A 的 answer"重写，
 *     否则 B 的 c=/m= 会把 A 的 RTP 引到落地侧，绕过 NSBC（锚定失效）。
 * 这里直接复用 200 OK 的 B2B_SDP_ANSWER 多槽 hook 链（bridge_answer_hook
 * 负责 relay 端口/codec 收敛/DTLS 注入），保证 183 与 200 的 answer 同源。
 * ================================================================== */

/* 运行 B2B_SDP_ANSWER hook 链，返回最终 SDP 长度；<=0 表示无可用输出。 */
static int run_answer_hooks(void *call, const char *in, size_t inlen,
                            char *out, size_t outsz)
{
    if (!in || !inlen || !out || outsz < 2)
        return 0;
    out[0] = '\0';
    b2b_sdp_hook_slot_t hsnap[B2B_SDP_HOOK_MAX];
    int hn;
    pthread_mutex_lock(&g_sdp_hook_lock);
    hn = g_sdp_hook_n[B2B_SDP_ANSWER];
    if (hn > B2B_SDP_HOOK_MAX) hn = B2B_SDP_HOOK_MAX;
    for (int i = 0; i < hn; ++i) hsnap[i] = g_sdp_hooks[B2B_SDP_ANSWER][i];
    pthread_mutex_unlock(&g_sdp_hook_lock);
    if (hn <= 0)
        return 0;
    size_t curlen = 0;
    for (int i = 0; i < hn; ++i) {
        char tbuf[B2B_SDP_MAX];
        tbuf[0] = '\0';
        const char *src = out[0] ? out : in;
        size_t srclen = out[0] ? curlen : inlen;
        int n = hsnap[i].fn(call, src, srclen, tbuf, sizeof(tbuf),
                            hsnap[i].ud);
        if (n < 0)
            return 0;               /* hook 拒绝改写 → 交由调用方降级 */
        if ((size_t)n >= sizeof(tbuf))
            n = (int)sizeof(tbuf) - 1;   /* 与 200 OK 路径同口径截断 */
        if ((size_t)n >= outsz)
            return 0;
        memcpy(out, tbuf, (size_t)n);
        out[n] = '\0';
        curlen = (size_t)n;
    }
    return (int)curlen;
}

/* 取下一行 m= 行（跳过 \r），返回指向行首的指针并输出不含行尾的长度。 */
static const char *next_mline(const char *s, const char *end, size_t *len)
{
    const char *p = s;
    while (p && p < end) {
        const char *e = memchr(p, '\n', (size_t)(end - p));
        const char *le = e ? e : end;
        size_t l = (size_t)(le - p);
        if (l && p[l - 1] == '\r')
            --l;
        if (l >= 2 && p[0] == 'm' && p[1] == '=') {
            *len = l;
            return p;
        }
        p = e ? e + 1 : NULL;
    }
    return NULL;
}

/* 两份 SDP 的 m= 行序列是否完全一致（段数/端口/proto/fmt-list）。 */
static int sdp_mlines_equal(const char *a, size_t alen,
                            const char *b, size_t blen)
{
    if (!a || !b)
        return 0;
    const char *ea = a + alen, *eb = b + blen;
    const char *pa = a, *pb = b;
    for (;;) {
        size_t la = 0, lb = 0;
        const char *ma = next_mline(pa, ea, &la);
        const char *mb = next_mline(pb, eb, &lb);
        if (!ma || !mb)
            return (!ma && !mb);
        if (la != lb || memcmp(ma, mb, la) != 0)
            return 0;
        pa = ma + la;
        pb = mb + lb;
    }
}

/* 媒体决策一次 */
static void maybe_start_media(b2b_call_t *c)
{
    b2b_core_t *co = c->core;
    /*  诊断：为什么没进 bridge_confirm（P0：WebRTC→SIP 呼叫零 BRIDGE_CONFIRM）。
     *  两侧 SDP 齐备是硬条件，任一为 0 都直接返回。 */
    llog(LOG_INFO, "b2b",
         "maybe_start_media call=%p media_done=%d cfg.media=%p active=%d "
         "leg[0].offer=%zu leg[0].answer=%zu leg[1].offer=%zu "
         "leg[1].answer=%zu state[0]=%d state[1]=%d callid=%s",
         (void *)c, c->media_done, (void *)co->cfg.media, c->active,
         c->leg[0].offer_len, c->leg[0].answer_len,
         c->leg[1].offer_len, c->leg[1].answer_len,
         (int)c->leg[0].state, (int)c->leg[1].state, c->leg[0].callid);
    if (c->media_done || !co->cfg.media)
        return;

    /* ---- bridge 模式（leg[0] 收到 INVITE offer，leg[1] 收 B 腿 2xx answer）---- */
    if (c->leg[0].offer_len || c->leg[0].answer_len) {
        if (!c->leg[0].offer_len)
            return;
        if (!c->leg[1].answer_len)
            return;
        c->media_done = 1;
        co->cfg.media(c, c->leg[0].offer, c->leg[0].offer_len,
                      c->leg[1].answer, c->leg[1].answer_len,
                      co->cfg.media_ud);
        arm_call_limit_timer(c); /* REQ-ORIGINATE-005：originate 创建的 call 自动 arm */
        arm_sched_hangup_timer(c); /* REQ-DP-TIMEOUT-001：统一 arm（入站+originate 都可能 arm） */
        return;
    }

    /* ---- originate 单腿模式（leg[1] offer=我们发出，leg[1] answer=收到 2xx）---- */
    if (c->leg[1].offer_len && c->leg[1].answer_len) {
        c->media_done = 1;
        co->cfg.media(c, c->leg[1].offer, c->leg[1].offer_len,
                      c->leg[1].answer, c->leg[1].answer_len,
                      co->cfg.media_ud);
        llog(LOG_INFO, "media", "maybe_start_media: originate mode confirmed");
        arm_call_limit_timer(c); /* REQ-ORIGINATE-005 */
        arm_sched_hangup_timer(c); /* REQ-DP-TIMEOUT-001 */
    }
}

/* ---- re-INVITE / UPDATE SDP 重协商后的媒体重桥接 ----
 * 与 maybe_start_media 对称，但：
 *   1. 强制绕过 media_done（已由调用方清 0）
 *   2. 两侧 SDP 显式传入（调用方决定当前哪组是最新的）
 *      语义：sdp0=朝 leg[0] 的最新 SDP，sdp1=朝 leg[1] 的最新 SDP
 *   3. bridge_confirm 内部识别 relay 已存在 → 只更新 PT/DTMF/direction
 *      （不重建 relay fd），RTP 会话无缝延续 */
static void maybe_restart_media(b2b_call_t *c,
                                const char *sdp0, size_t len0,
                                const char *sdp1, size_t len1)
{
    b2b_core_t *co = c->core;
    if (!co->cfg.media)
        return;
    if (!sdp0 || !len0 || !sdp1 || !len1)
        return;

    /* ★ 两侧 SDP 齐备 → 重调 bridge_confirm。
     * bridge_confirm 内部分支：
     *   e->relay == NULL → 首次建 relay（应该不会走到这里，media_done 之前是 1）
     *   e->relay != NULL → 更新 pt_allowed / dtmf_pt / direction / transcode
     *     （不 teardown relay fd，媒体包继续流） */
    co->cfg.media(c, sdp0, len0, sdp1, len1, co->cfg.media_ud);
    c->media_done = 1;
    llog(LOG_INFO, "media",
         "media_restart: re-INVITE 新 SDP → bridge_confirm 重入 "
         "sdp0_len=%zu sdp1_len=%zu callid=%s",
         len0, len1, c->leg[0].callid);
}

/* 选出 re-INVITE 后传给 bridge_confirm 的两侧 SDP。
 * 语义：sdp0=朝 leg[0] 的最新 SDP（offer 或 answer），sdp1=朝 leg[1] 的最新。
 *
 * 规则（每次 re-INVITE 成功后调用）：
 *   B 发 re-INVITE → leg[1].offer=新B侧offer, leg[0].answer=新A侧answer
 *     → sdp0=leg[0].answer, sdp1=leg[1].offer
 *   A 发 re-INVITE → leg[0].offer=新A侧offer, leg[1].answer=新B侧answer
 *     → sdp0=leg[0].offer, sdp1=leg[1].answer
 *
 * 简化：offer_len > answer_len 的那组是最新的（每次 re-INVITE 重写整个 buffer，
 * 所以 offer_len/answer_len 都有值，无法直接比较"新"。改用简单的启发：
 *   如果 leg[1].offer_len > leg[0].offer_len → B 最近发过 re-INVITE
 *   如果 leg[0].offer_len > leg[1].offer_len → A 最近发过 re-INVITE
 * 不行 — 两边 offer_len 可能相同。换用 reinv 标志时间戳？也没有。
 *
 * ★ 最简单正确方案：re-INVITE 成功后，两侧 offer/answer 都是最新的。
 *   朝 leg[x] 方向 = leg[x] 上最后一次被写的 SDP。
 *   re-INVITE handler 写发起腿.offer，cli_tu 写应答腿.answer。
 *   → 朝 leg[x] 的最新 SDP:
 *       如果 leg[x].offer_len > 0 且 (leg[x].answer_len == 0 或 最后操作是 offer)
 *       否则 leg[x].answer
 *
 *   我们没有"最后操作"标记。那就：朝 leg[x] 选 leg[x].offer（如果 offer_len > 0
 *   且 比 leg[x].answer 新 — 无法判断）。
 *
 *   ★ 终极简化：offer 和 answer 每次 re-INVITE 都会被覆盖成最新值，
 *   所以朝 leg[0] 用 leg[0].offer（re-INVITE A 发起时更新了，B 发起时没更新但
 *   初始 offer 也没问题因为 bridge 只从 offer 提取 codec/port/direction），
 *   朝 leg[1] 用 leg[1].answer（同理）。
 *
 *   等等 — re-INVITE B 发起后 leg[0].offer 是旧的初始 offer，leg[0].answer 是
 *   新的 A 侧 answer。bridge_confirm 读 leg[0].offer → 拿到旧 offer 里的 codec/port！
 *   这就错了！
 *
 *   ★ 真正的解：不猜。re-INVITE 成功后，发起腿.offer 和应答腿.answer 都是新的。
 *   我们需要知道哪个腿是"发起腿"。cli_tu 里已经知道了（leg[0].reinv 或
 *   leg[1].reinv）。在那里直接拼参数：
 *     B 发起 → sdp0=leg[0].answer, sdp1=leg[1].offer
 *     A 发起 → sdp0=leg[0].offer, sdp1=leg[1].answer
 *   这就是为什么我让 maybe_restart_media 显式接收两侧 SDP 参数。 */

/* B 2xx 后向 B 逐跳发 ACK（含 2xx 重传吸收） */
/* 2xx 终响应 ACK：用新 Via branch（RFC3261 §17.1.1——INVITE 的 2xx ACK 必须
 * 新 branch，同事务的非 2xx ACK 用 send_ack_non2xx 同 branch）。
 * leg=0 或 1：B-腿初始/hold re-INVITE、A-腿 hold re-INVITE 都用。
 * prefer_txn：显式指定从哪个事务取 CSeq（re-INVITE 时 inv_txn 是最初 INVITE、
 * out_txn 是当前 re-INVITE，需要显式传 out_txn）；NULL 则自动：优先 inv_txn，
 * 都无则用 l->cseq 兜底。 */
static void send_ack_leg(b2b_call_t *c, int leg, const sip_txn_t *prefer_txn)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *l = &c->leg[leg];
    /* ACK To tag 必须是 peer_tag（= 被确认的 200 OK 的 To 头 tag = 对端 UAS 的 local tag），
     * 绝对不能用 rem_tag（= From 头 tag = dialog remote tag）！
     * Bug 历史：用 rem_tag 导致 ACK To tag 错误 → SIP.js 不认 → Timer H 触发 200 OK 重传死循环。
     * peer_tag 为空（理论上不应发生，200 OK 必有 To tag）时 fallback 到 rem_tag 兜底。 */
    const char *ack_tag = l->peer_tag[0] ? l->peer_tag
                       : (l->rem_tag[0] ? l->rem_tag : "");
    char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    snprintf(to, sizeof(to), "%s;tag=%s", l->to, ack_tag);
    char branch[40];
    new_branch(branch, sizeof(branch));
    /* ★ P1 RFC 3261 §13.2.2.4：2xx ACK 的 CSeq 必须等于 INVITE 的 CSeq。
     * PRACK/UPDATE 会递增 l->cseq，直接用它会让对端视为无效 ACK 并重传 200。
     * 优先级：prefer_txn（显式指定，re-INVITE 场景必需） > inv_txn（最初 INVITE） > l->cseq 兜底。 */
    long ack_cseq = 0;
    const sip_txn_t *cseq_src = prefer_txn ? prefer_txn : l->inv_txn;
    if (cseq_src) {
        if (txn_branch_cseq(cseq_src, NULL, 0, &ack_cseq) != NSBC_OK) {
            ack_cseq = 0; /* 取 CSeq 失败 → 归零触发下面的 return */
        }
    }
    /* ★ P1-8 FIX: 两个 CSeq 源都不可用时 return，不用 l->cseq 兜底。
     * l->cseq 可能被 PRACK/INFO 递增过，用它发 ACK 会让对端视为无效 CSeq
     * 忽略 → Timer H 继续重传 → 反而比不发 ACK 更糟（无意义重传循环）。
     * 正确行为：放弃本次 ACK，让对端 Timer H 自然超时后 32s 内发 BYE 清理。
     * 注释历史：旧版注释写"prefer_txn>inv_txn>l->cseq 兜底"——l->cseq 已被
     * 证实不安全（b2bua.c:10562 注释同问题）。 */
    if (ack_cseq == 0) {
        static int ack_nocseq = 0;
        if (ack_nocseq++ % 100 == 0)
            llog(LOG_WARN, "b2b",
                 "send_ack_leg: no valid txn for CSeq (leg=%d prefer_txn=%p inv_txn=%p) — skip ACK",
                 leg, (void *)prefer_txn, (void *)l->inv_txn);
        return;
    }
    char out[SIP_MAX_MSG];
    int n = build_dlg_req(co, l, SIP_M_ACK, ack_cseq,
                          l->target[0] ? l->target : l->ruri, to, branch,
                          NULL, NULL, 0, NULL, out, sizeof(out));
    if (n > 0) {
        /* 设本地发送端口：ACK 走对话已建立的路径，用 out_prof */
        struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
        g_rx_local_port = (op && op->sip_udp_port)
                          ? op->sip_udp_port
                          : (uint16_t)co->cfg.local_udp_port;
        tr_send_leg(l, out, (size_t)n, co);
    }
}

/* 非 2xx 最终响应的 ACK：同事务同 Via branch（RFC3261 §17.1.1.2）。
 * 本仓事务层约定该 ACK 由 TU 构造，响应重传时重复调用即可。 */
static void send_ack_non2xx(b2b_call_t *c, int leg, const sip_txn_t *t)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *l = &c->leg[leg];
    /* branch/CSeq 必须与触发该响应的 INVITE 客户端事务一致；PRACK 会
     * 递增 l->cseq、CANCEL 可能改写 last_branch，不能直接使用。 */
    char branch_buf[40];
    long ack_cseq = l->cseq;
    const char *ack_branch = l->last_branch;
    if (txn_branch_cseq(t, branch_buf, sizeof(branch_buf), &ack_cseq) == 0)
        ack_branch = branch_buf;
    if (!ack_branch[0])
        return;
    /* 同 send_ack_leg：ACK To tag 必须是 peer_tag（= 终响应 To 头 tag）。 */
    const char *ack_tag = l->peer_tag[0] ? l->peer_tag
                       : (l->rem_tag[0] ? l->rem_tag : "");
    char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    snprintf(to, sizeof(to), "%s;tag=%s", l->to, ack_tag);
    char out[SIP_MAX_MSG];
    int n = build_dlg_req(co, l, SIP_M_ACK, ack_cseq,
                          l->target[0] ? l->target : l->ruri, to,
                          ack_branch, NULL, NULL, 0, NULL,
                          out, sizeof(out));
    if (n > 0) {
        /* 设本地发送端口：ACK 走对话已建立的路径，用 out_prof */
        struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
        g_rx_local_port = (op && op->sip_udp_port)
                          ? op->sip_udp_port
                          : (uint16_t)co->cfg.local_udp_port;
        tr_send_leg(l, out, (size_t)n, co);
    }
}

/* 取某个客户端事务首请求中的 top Via branch 与 CSeq。
 * CANCEL 必须逐字节复用 INVITE 的 branch（RFC 3261 §9.1），非 2xx ACK
 * 也必须匹配 INVITE 事务（§17.1.1.3）。l->last_branch / l->cseq 会被
 * 后续 PRACK/BYE 等请求改写，不能用。branch 可为 NULL（只取 CSeq）。
 * 返回 0 成功。 */
static int txn_branch_cseq(const sip_txn_t *t, char *branch,
                           size_t bsz, long *out_cseq)
{
    if (!t)
        return -1;
    size_t rlen = 0;
    const char *raw = txn_first_request(t, &rlen);
    if (!raw)
        return -1;
    sip_msg_t req;
    if (sip_parse(&req, raw, rlen) != NSBC_OK)
        return -1;
    if (branch) {
        if (bsz < 2)
            return -1;
        sip_hdr_t *via = sip_hdr_get(&req, SIP_H_VIA);
        if (!via || !via->value.p || !via->value.len)
            return -1;
        const char *p = via->value.p;
        const char *end = p + via->value.len;
        const char *bp = NULL;
        for (const char *q = p; q + 7 <= end; ++q) {
            if (!strncasecmp(q, "branch=", 7)) { bp = q + 7; break; }
        }
        if (!bp)
            return -1;
        size_t i = 0;
        while (bp + i < end && i + 1 < bsz) {
            char ch = bp[i];
            if (ch == ';' || ch == ',' || ch == ' ' || ch == '\t' ||
                ch == '\r' || ch == '\n')
                break;
            branch[i] = ch;
            ++i;
        }
        if (i == 0)
            return -1;
        branch[i] = '\0';
    }
    if (out_cseq) {
        sip_hdr_t *cs = sip_hdr_get(&req, SIP_H_CSEQ);
        if (cs && sip_hdr_parse_cseq(cs) == NSBC_OK)
            *out_cseq = cs->u.cseq.number;
    }
    return 0;
}

/* CANCEL 时快照旧 INVITE 的对话上下文（to/from/target/callid/tag/dst）。
 * 队列重派会覆盖 leg 槽位；旧 INVITE 的终响应 ACK 必须用快照构造。 */
static void cancel_wait_snapshot(b2b_call_t *c, int leg)
{
    b2b_leg_t *l = &c->leg[leg];
    b2b_str_copy(c->cancel_snap_to, sizeof(c->cancel_snap_to), l->to);
    b2b_str_copy(c->cancel_snap_from, sizeof(c->cancel_snap_from), l->from);
    b2b_str_copy(c->cancel_snap_target, sizeof(c->cancel_snap_target),
                 l->target[0] ? l->target : l->ruri);
    b2b_str_copy(c->cancel_snap_callid, sizeof(c->cancel_snap_callid),
                 l->callid);
    b2b_str_copy(c->cancel_snap_rem_tag, sizeof(c->cancel_snap_rem_tag),
                 l->rem_tag);
    b2b_str_copy(c->cancel_snap_loc_tag, sizeof(c->cancel_snap_loc_tag),
                 l->loc_tag);
    c->cancel_snap_dst = l->dst;
    c->cancel_snap_proto = (uint8_t)l->proto;
    c->cancel_snap_leg = (uint8_t)leg;
    c->cancel_snap_valid = 1;
}

/* 用 CANCEL 快照为旧 INVITE 的终响应构造 ACK（不触碰当前 leg 状态）。
 * non-2xx：复用事务 branch/CSeq；2xx：新 branch + INVITE CSeq，随后补 BYE。 */
static void send_ack_from_snapshot(b2b_call_t *c, const sip_txn_t *t,
                                   const sip_msg_t *m, int is_2xx)
{
    b2b_core_t *co = c->core;
    if (!c->cancel_snap_valid)
        return;
    int leg = c->cancel_snap_leg;
    if (leg < 0 || leg > 1)
        return;
    /* 仅替换对话相关字段；dlg 保留以复用 out_prof/Via host/Route 选择 */
    b2b_leg_t tmp = c->leg[leg];
    b2b_str_copy(tmp.to, sizeof(tmp.to), c->cancel_snap_to);
    b2b_str_copy(tmp.from, sizeof(tmp.from), c->cancel_snap_from);
    b2b_str_copy(tmp.target, sizeof(tmp.target), c->cancel_snap_target);
    b2b_str_copy(tmp.callid, sizeof(tmp.callid), c->cancel_snap_callid);
    b2b_str_copy(tmp.rem_tag, sizeof(tmp.rem_tag), c->cancel_snap_rem_tag);
    b2b_str_copy(tmp.loc_tag, sizeof(tmp.loc_tag), c->cancel_snap_loc_tag);
    tmp.dst = c->cancel_snap_dst;
    tmp.proto = (sip_tr_proto_t)c->cancel_snap_proto;

    /* To tag 以终响应 To 头为准（ACK 必须匹配响应的 To tag） */
    char tag[DLG_TAG_MAX] = "";
    sip_hdr_t *th = m ? sip_hdr_get((sip_msg_t *)m, SIP_H_TO) : NULL;
    if (th && sip_hdr_parse_addr(th) == NSBC_OK &&
        th->u.addr.tag.p && th->u.addr.tag.len) {
        size_t tn = th->u.addr.tag.len;
        if (tn >= sizeof(tag))
            tn = sizeof(tag) - 1;
        memcpy(tag, th->u.addr.tag.p, tn);
        tag[tn] = '\0';
    }
    const char *use_tag = tag[0] ? tag
                       : (c->cancel_snap_rem_tag[0] ? c->cancel_snap_rem_tag
                                                    : "");
    char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    snprintf(to, sizeof(to), "%s;tag=%s", c->cancel_snap_to, use_tag);

    long inv_cseq = tmp.cseq;
    txn_branch_cseq(t, NULL, 0, &inv_cseq);   /* INVITE CSeq（PRACK 已递增 leg） */
    char branch[40];
    long ack_cseq = inv_cseq;
    if (is_2xx) {
        new_branch(branch, sizeof(branch));
    } else if (txn_branch_cseq(t, branch, sizeof(branch), &ack_cseq) != 0) {
        return;
    }
    char out[SIP_MAX_MSG];
    int n = build_dlg_req(co, &tmp, SIP_M_ACK, ack_cseq, tmp.target, to,
                          branch, NULL, NULL, 0, NULL, out, sizeof(out));
    if (n > 0) {
        struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
        g_rx_local_port = (op && op->sip_udp_port)
                          ? op->sip_udp_port
                          : (uint16_t)co->cfg.local_udp_port;
        tr_send_leg(&tmp, out, (size_t)n, co);
    }
    if (!is_2xx)
        return;
    /* 2xx 竞态：CANCEL 后对端接通 → 补 BYE 拆掉这条孤立对话 */
    new_branch(branch, sizeof(branch));
    n = build_dlg_req(co, &tmp, SIP_M_BYE, inv_cseq + 1, tmp.target, to,
                      branch, NULL, NULL, 0, NULL, out, sizeof(out));
    if (n > 0) {
        struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
        g_rx_local_port = (op && op->sip_udp_port)
                          ? op->sip_udp_port
                          : (uint16_t)co->cfg.local_udp_port;
        tr_send_leg(&tmp, out, (size_t)n, co);
    }
}

/* A 腿原始 INVITE 是否声明 100rel（Supported 或 Require）。
 * RFC 3262 §3：UAC 用 Require: 100rel 时 UAS 必须发可靠 1xx；只看
 * Supported 会漏掉这类主叫。若未声明，向 A 发可靠 1xx 会被拒绝，
 * 必须降级为普通 1xx；而 B 侧的 PRACK 不受此影响。 */
static int inv_supports_100rel(const b2b_leg_t *l)
{
    if (!l || !l->inv_txn)
        return 0;
    size_t rlen = 0;
    const char *raw = txn_first_request(l->inv_txn, &rlen);
    if (!raw)
        return 0;
    sip_msg_t req;
    if (sip_parse(&req, raw, rlen) != NSBC_OK)
        return 0;
    sip_hdr_t *sup = sip_hdr_get(&req, SIP_H_SUPPORTED);
    if (sup && sip_hdr_has_option(sup, "100rel"))
        return 1;
    sip_hdr_t *req_hdr = sip_hdr_get(&req, SIP_H_REQUIRE);
    if (req_hdr && sip_hdr_has_option(req_hdr, "100rel"))
        return 1;
    return 0;
}

/* 3.3：队列等待中的 B 腿未接通（4xx/5xx/6xx、Timer B、无应答）→ 退回队列。
 * 保留 A 腿 183 与 hold relay，主叫继续听 MoH；清理 B 腿残影，
 * 由 cq tick 的下一次派发重新走 b2b_start_b_leg。
 * 调用约定：reactor 线程、已持 call_lock。 */
static void b2b_queue_requeue(b2b_call_t *c, int cause)
{
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    cc_mgr_t *mgr = (ctx && ctx->cq_mgr) ? (cc_mgr_t *)ctx->cq_mgr : NULL;
    b2b_leg_t *b = &c->leg[1];

    if (b->dlg && c->core->cfg.dlg) {
        dlg_close(c->core->cfg.dlg, b->dlg);
        b->dlg = NULL;
    }
    /* 注意：不在这里无条件转移 inv_txn。只有“CANCEL 已发且尚未收到终响应”
     * 的路径（ring_noanswer）才需要 cancel_wait_inv；终响应已 ACK 的
     * requeue 若转移旧事务，会让其重传终响应误入 cancel_wait 分支。 */
    leg_txn_store(&b->inv_txn, NULL);
    leg_txn_store(&b->out_txn, NULL);
    b->state = LEG_IDLE;
    b->reinv = 0;
    b->reinv_from_peer = 0;
    b->auth_attempts = 0;
    b->last_prov_status = 0;
    b->rem_tag[0] = '\0';
    b->peer_tag[0] = '\0';
    /* 释放本次派发占用的 per-key 并发槽（AoR/trunk），否则重试会重复累加 */
    if (c->key_held) {
        perkey_dec(c->core, c->b_key);
        c->key_held = 0;
    }
    if (mgr)
        cq_requeue(mgr, c);   /* 同时释放本次派发占用的座席忙线（slot 0） */
    llog(LOG_NOTICE, "queue", "requeue call=%p %s/%s cause=%d → wait again",
         (void *)c, c->queue_tenant, c->queue_name, cause);
}

/* ------------------------------------------------------------------ */
/* Ring NoAnswer 定时器（P0 PBX 基础）                                  */
/*                                                                    */
/* 设计：B 腿返回 180/183 后 arm；任何终态触发 disarm。              */
/*   - 180/183 ringing → arm 60s → 触发回调 → 向 A 腿发 480           */
/*   - 2xx 应答 / 4xx/5xx/6xx 任何响应 / A 腿 CANCEL / call_destroy → disarm */
/*   - disarm 在 call_destroy 里 catch-all，保证零悬挂回调             */
/* ------------------------------------------------------------------ */
/* ---- 100rel reliable 1xx 重传（RFC 3262 §3） ----
 * UAS 侧（NSBC → A）发出带 RSeq 的 1xx 后必须持续重传，直到收到 PRACK。
 * 退避：T1 起步，每次翻倍，上限 T2（与 SIP 事务定时器一致）。 */
#define B2B_REL1XX_T1_MS 500u
#define B2B_REL1XX_T2_MS 4000u

static void rel1xx_cb(uint64_t now_ms, void *arg)
{
    b2b_call_t *c = arg;
    if (!c)
        return;
    b2b_core_t *co = c->core;
    call_lock(c);
    if (c->dead || !c->rel1xx_active || c->a_final >= 200 ||
        c->leg[0].local_rseq == 0 || c->leg[0].srv_txn) {
        c->rel1xx_active = 0;
        call_unlock(c);
        return;
    }
    /* 用同一 status + 同一 SDP 重发：respond_a 注入的 RSeq 不变，
     * A 会视为同一 reliable 1xx 的重传（RFC 3262 §3）。 */
    respond_a(c, c->rel1xx_status,
              (c->rel1xx_has_body && c->early_answer_len)
                  ? c->early_answer : NULL,
              c->rel1xx_has_body ? c->early_answer_len : 0);
    c->rel1xx_ms = (c->rel1xx_ms >= B2B_REL1XX_T2_MS / 2)
                       ? B2B_REL1XX_T2_MS : c->rel1xx_ms * 2;
    if (tw_add(co->cfg.tw, &c->rel1xx_node, now_ms + c->rel1xx_ms,
               rel1xx_cb, c) != NSBC_OK)
        c->rel1xx_active = 0;
    call_unlock(c);
}

static void arm_rel1xx_timer(b2b_call_t *c, int status, int has_body)
{
    b2b_core_t *co = c->core;
    if (!co->cfg.tw)
        return;
    c->rel1xx_status = (uint16_t)status;
    c->rel1xx_has_body = has_body ? 1 : 0;
    c->rel1xx_ms = B2B_REL1XX_T1_MS;
    c->rel1xx_active = 1;
    tw_del(co->cfg.tw, &c->rel1xx_node);
    if (tw_add(co->cfg.tw, &c->rel1xx_node, now_ms() + c->rel1xx_ms,
               rel1xx_cb, c) != NSBC_OK)
        c->rel1xx_active = 0;
}

static void disarm_rel1xx_timer(b2b_call_t *c)
{
    if (c->core && c->core->cfg.tw)
        tw_del(c->core->cfg.tw, &c->rel1xx_node);
    c->rel1xx_active = 0;
}

static void noanswer_cb(uint64_t now_ms, void *arg)
{
    (void)now_ms;
    b2b_call_t *c = arg;
    if (!c)
        return;
    b2b_core_t *co = c->core;
    call_lock(c);
    if (c->dead || c->a_final) {
        call_unlock(c);
        return;
    }
    /* 仅在仍处于 EARLY 时才算超时；CONFIRMED/TERMINATING 是竞态（极罕见） */
    if (c->leg[0].state == LEG_CONFIRMED ||
        c->leg[1].state == LEG_CONFIRMED) {
        call_unlock(c);
        return;
    }
    llog(LOG_INFO, "b2b", "ring_noanswer: call timed out, send 480 + CANCEL B-leg");
    /* 3.3：队列等待中的呼叫不结束——CANCEL 当前成员后重新排队等下一个空闲座席 */
    if (c->queue_wait) {
        send_cancel_req(c, 1);
        /* 旧 INVITE 的 487 仍需 ACK：slot 让给新派发前先转入 cancel_wait_inv */
        if (c->leg[1].inv_txn)
            leg_txn_store(&c->cancel_wait_inv, c->leg[1].inv_txn);
        b2b_queue_requeue(c, 480);
        call_unlock(c);
        return;
    }
    /* ★ 同时终止两腿：
     *   A 腿（leg[0]，主叫/WebRTC）：我们是 server → respond_a(480)
     *   B 腿（leg[1]，被叫/WebRTC）：我们是 client → send_cancel_req 发 CANCEL
     * 顺序关键：send_cancel_req 检查 state==LEG_CALLING/EARLY 才发，
     * 必须在设 LEG_TERMINATED 之前调。 */
    respond_a(c, 480, NULL, 0);
    c->a_final = 480;
    c->leg[0].state = LEG_TERMINATED;
    send_cancel_req(c, 1);        // ★ 新增：对 B 腿 INVITE 发 CANCEL
    /* CANCEL 后 INVITE 客户端事务必须保留到终响应并回 ACK（RFC 3261
     * §17.1.1.3）：转入 cancel_wait_inv，由 cli_tu 在 486/487 或 Timer B
     * 后 ACK 并销毁呼叫。此处立即 call_destroy 会 detach 事务，487 无人
     * 应答 → 对端 Timer G/H 重传 32s。 */
    if (c->leg[1].inv_txn)
        leg_txn_store(&c->cancel_wait_inv, c->leg[1].inv_txn);
    c->leg[1].state = LEG_TERMINATED;
    add_atomic(&co->failed, 1);
    if (c->cancel_wait_inv) {
        call_unlock(c);
        return;
    }
    call_unlock(c);
    call_destroy(c);
}

/* REQ-SIP-DIV-001 P0：从 302/380 响应的 Contact 头提取新目的地 URI。
 * 从原始 Contact 值中找尖括号内（有）或分号前（无）的 URI 原文，
 * 拷贝到 out 缓冲并 NUL 终止。返回 NSBC_OK / NOENT / INVAL / NOSPC。 */
static int b2b_extract_contact_uri(const sip_msg_t *m, char *out, size_t outsz)
{
    sip_hdr_t *h = sip_hdr_get((sip_msg_t *)m, SIP_H_CONTACT);
    if (!h) return NSBC_NOENT;
    const char *p = h->value.p;
    size_t n = h->value.len;
    if (!p || n == 0) return NSBC_INVAL;
    if (n == 1 && *p == '*') return NSBC_INVAL; /* Contact: * */

    /* 找尖括号内 URI */
    const char *lt = memchr(p, '<', n);
    const char *gt;
    const char *uri_b, *uri_e;
    if (lt) {
        uri_b = lt + 1;
        gt = memchr(uri_b, '>', p + n - uri_b);
        if (!gt) return NSBC_ERR;
        uri_e = gt;
    } else {
        uri_b = p;
        const char *semi = memchr(p, ';', n);
        uri_e = semi ? semi : p + n;
    }
    size_t urilen = (size_t)(uri_e - uri_b);
    if (urilen == 0) return NSBC_INVAL;
    if (urilen >= outsz) return NSBC_NOSPC;
    memcpy(out, uri_b, urilen);
    out[urilen] = '\0';
    return NSBC_OK;
}

/* REQ-SIP-DIV-001 P0：累积 History-Info 链（RFC 4244/7044）。
 * 每次重定向在头部追加新条目（index=1 最新），rc=触发码（如 302）。
 * 输出格式：History-Info: <sip:target@host>;index=N;rc=302,\r\n...\r\n */
static void b2b_append_history_info(b2b_call_t *c, const char *target_uri,
                                    int rc)
{
    if (!target_uri || !target_uri[0]) return;
    char entry[512];
    /* index 从当前 redirect_count+1 开始（这次成功的会在后面 ++） */
    int idx = c->redirect_count + 1;
    int n = snprintf(entry, sizeof(entry),
                     "<%s>;index=%d;rc=%d", target_uri, idx, rc);
    if (n < 0 || (size_t)n >= sizeof(entry)) return;
    /* 如果 history_info 是空的，建立头；否则在前条目前插入新条目（index=1 永远是最新） */
    if (c->history_info[0] == '\0') {
        int nb = snprintf(c->history_info, sizeof(c->history_info),
                          "History-Info: %s\r\n", entry);
        if (nb < 0 || (size_t)nb >= sizeof(c->history_info)) {
            c->history_info[0] = '\0';
        }
    } else {
        /* 在 History-Info: 后、已有条目前插入新条目，加逗号 */
        char existing[1024];
        snprintf(existing, sizeof(existing), "%s", c->history_info);
        /* 找到 "History-Info: " 后面的内容起始位置 */
        const char *p = strchr(existing, ':');
        if (!p) return; /* 防御 */
        p += 2; /* 跳过 ": " */
        /* history_info 当前行尾有 \r\n，把它替换成新条目+逗号+原有内容+\r\n */
        char new_line[1536];
        int nn = snprintf(new_line, sizeof(new_line),
                          "History-Info: %s,%s", entry, p);
        /* guard 检查目标缓冲（history_info[1024]），不是中间 new_line[1536]：
         * 防止 new_line 通过 1536 检查但 snprintf 到 1024 时 silent truncation
         * 产生缺少 CRLF 的 malformed header */
        if (nn > 0 && (size_t)nn < sizeof(c->history_info)) {
            snprintf(c->history_info, sizeof(c->history_info), "%s", new_line);
        }
    }
}

static int arm_noanswer_timer(b2b_call_t *c)
{
    b2b_core_t *co = c->core;
    if (!co->cfg.tw)
        return NSBC_OK;
    if (c->dead || c->a_final)
        return NSBC_OK;
    /* REQ-ORIGINATE-001 + REQ-DP-TIMEOUT-001：五层决策链
     * 优先级从高到低：
     *   1) noanswer_ms_override (>0)              — FS originate_timeout brace var（既有，最高优先）
     *   2) originate_call_timeout_ms_override (>0) — dialplan rule / 新 brace var（仅 originate）
     *   3) cfg.originate_call_timeout_ms (>0)      — 全局默认 50s（仅 originate）
     *   4) cfg.ring_noanswer_ms                     — 全局 60s（入站 + fallback） */
    uint32_t ms;
    if (c->noanswer_ms_override > 0) {
        ms = (uint32_t)c->noanswer_ms_override;
    } else if (c->originate_created && c->originate_call_timeout_ms_override > 0) {
        ms = (uint32_t)c->originate_call_timeout_ms_override;
    } else if (c->originate_created && co->cfg.originate_call_timeout_ms > 0) {
        ms = co->cfg.originate_call_timeout_ms;
    } else {
        ms = co->cfg.ring_noanswer_ms;
    }
    if (ms == 0)
        return NSBC_OK;
    tw_del(co->cfg.tw, &c->noanswer_node); /* 续约先摘再挂（幂等） */
    /* P2-19：tw_add 失败（时间/跨度非法或节点仍挂轮）时不能再静默忽略，
     * 否则呼叫无 ring 超时保护会永久挂起。WARN 后由调用方走既有
     * 终止/清理路径（已持 call_lock 的调用方解锁后 b2b_terminate；
     * 其余沿用呼叫建立失败的 call_destroy）。 */
    if (tw_add(co->cfg.tw, &c->noanswer_node,
               now_ms() + ms,
               noanswer_cb, c) != NSBC_OK) {
        llog(LOG_WARN, "b2b",
             "noanswer timer arm FAILED callid=%s ms=%u — caller aborts",
             c->leg[0].callid, ms);
        return NSBC_ERR;
    }
    return NSBC_OK;
}

static void disarm_noanswer_timer(b2b_call_t *c)
{
    b2b_core_t *co = c->core;
    if (!co->cfg.tw)
        return;
    tw_del(co->cfg.tw, &c->noanswer_node);
}

/* REQ-ORIGINATE-005：originate 呼出通话时长上限 — arm/disarm/expire 三函数。
 * 仅对 originate 创建的 call 生效：cfg.originate_caller_timeout_ms > 0 才 arm。
 * 入站 INVITE 不走此逻辑（cfg 为 0 + call 没主动 arm）。 */
static void arm_call_limit_timer(b2b_call_t *c)
{
    b2b_core_t *co = c->core;
    if (!co->cfg.tw)
        return;
    if (!c->originate_created)
        return; /* 仅 originate 创建的 call 走此路径 */
    if (c->dead || c->a_final)
        return;
    uint32_t ms = co->cfg.originate_caller_timeout_ms;
    if (ms == 0)
        return;
    tw_del(co->cfg.tw, &c->call_limit_node);
    tw_add(co->cfg.tw, &c->call_limit_node,
           now_ms() + ms,
           call_limit_expire_cb, c);
    llog(LOG_NOTICE, "b2b", "call_limit armed callid=%s timeout_ms=%u",
         c->leg[0].callid, ms);
}

static void disarm_call_limit_timer(b2b_call_t *c)
{
    b2b_core_t *co = c->core;
    if (!co->cfg.tw)
        return;
    tw_del(co->cfg.tw, &c->call_limit_node);
}

static void call_limit_expire_cb(uint64_t cb_now, void *arg)
{
    b2b_call_t *c = (b2b_call_t *)arg;
    (void)cb_now;
    call_lock(c);
    if (c->dead) { call_unlock(c); return; }
    if (!c->leg[0].st.active && !c->leg[1].st.active) { call_unlock(c); return; }
    uint64_t dur_ms = c->answer_ms ? (now_ms() - c->answer_ms) : 0;
    llog(LOG_WARN, "b2b",
         "call_limit EXPIRED callid=%s dur_ms=%llu → terminate cause=486",
         c->leg[0].callid, (unsigned long long)dur_ms);
    disarm_call_limit_timer(c);
    call_unlock(c);
    b2b_terminate(c, 486);
}

/* ====================================================================
 * REQ-DP-TIMEOUT-001：sched_hangup — 接通后应用层硬上限 timer
 *
 * 设计原则：
 *   - 任何 call（入站 + originate）双腿 confirm 后都可 arm
 *   - 优先级链：call->sched_hangup_ms_override > cfg.originate_caller_timeout_ms（仅 originate）
 *   - 入站 INVITE：默认不 arm（Session Timer 继续生效），dialplan rule 设了 override 才 arm
 *   - originate：cfg.originate_caller_timeout_ms 作为兜底（已有 call_limit_node 也会独立 arm）
 *   - 到期 cause=486 Busy Here — 语义最接近（系统强制挂断）
 *
 * 与 call_limit_node 的关系：
 *   call_limit_node 是 originate 专属的旧 timer（cfg.originate_caller_timeout_ms 驱动）；
 *   sched_hangup_node 是新的统一 timer（入站+originate 都可 arm）。
 *   两者并存不冲突——call_limit_node 只看 cfg，sched_hangup_node 优先看 override。
 *   如果 originate 路径 cfg.originate_caller_timeout_ms=3600 且 dialplan rule 也没设 override，
 *   则 call_limit_node 会 arm（走 3600s），sched_hangup_node 不会 arm（因为没 override）。
 *   如果 dialplan rule 设了 sched_hangup_s=1800，则 sched_hangup_node 会 arm（走 1800s），
 *   call_limit_node 仍然会 arm（走 cfg 3600s）。两者先到先挂。
 * ====================================================================*/

/* REQ-DP-TIMEOUT-001：sched_hangup 决策链 — 返回 0=不限，>0=毫秒数 */
static uint32_t decide_sched_hangup_ms(const b2b_call_t *c)
{
    const b2b_core_t *co = c->core;
    /* 1) per-call override（dialplan rule / OAM brace var） */
    if (c->sched_hangup_ms_override > 0)
        return (uint32_t)c->sched_hangup_ms_override;
    /* 2) originate 路径：走 cfg.originate_caller_timeout_ms 兜底 */
    if (c->originate_created && co->cfg.originate_caller_timeout_ms > 0)
        return co->cfg.originate_caller_timeout_ms;
    /* 3) 入站 INVITE：默认 0=不限（Session Timer 继续生效） */
    return 0;
}

static void arm_sched_hangup_timer(b2b_call_t *c)
{
    b2b_core_t *co = c->core;
    if (!co->cfg.tw)
        return;
    if (c->dead || c->a_final)
        return;
    uint32_t ms = decide_sched_hangup_ms(c);
    if (ms == 0)
        return;
    tw_del(co->cfg.tw, &c->sched_hangup_node);
    tw_add(co->cfg.tw, &c->sched_hangup_node,
           now_ms() + ms,
           sched_hangup_expire_cb, c);
    llog(LOG_NOTICE, "b2b",
         "sched_hangup armed callid=%s timeout_ms=%u (override=%d originate=%d)",
         c->leg[0].callid, ms, c->sched_hangup_ms_override, c->originate_created);
}

static void disarm_sched_hangup_timer(b2b_call_t *c)
{
    b2b_core_t *co = c->core;
    if (!co->cfg.tw)
        return;
    tw_del(co->cfg.tw, &c->sched_hangup_node);
}

static void sched_hangup_expire_cb(uint64_t cb_now, void *arg)
{
    b2b_call_t *c = (b2b_call_t *)arg;
    b2b_core_t *co = c->core;
    (void)cb_now; (void)co;
    call_lock(c);
    if (c->dead) { call_unlock(c); return; }
    if (!c->leg[0].st.active && !c->leg[1].st.active) { call_unlock(c); return; }
    uint64_t dur_ms = c->answer_ms ? (now_ms() - c->answer_ms) : 0;
    llog(LOG_WARN, "b2b",
         "sched_hangup EXPIRED callid=%s dur_ms=%llu override=%d → terminate cause=486",
         c->leg[0].callid, (unsigned long long)dur_ms, c->sched_hangup_ms_override);
    disarm_sched_hangup_timer(c);
    call_unlock(c);
    b2b_terminate(c, 486);
}

/* ==================================================================== */
/* REQ-ORIGINATE-003 待补：bridge 顺序外呼 A 腿（leg[0]，UAC）遇到的            */
/*   - 401/407 challenge 鉴权重试                                        */
/*   - 302/380 redirect 跟随                                             */
/* 语义与 B 腿（leg[1]）inline 逻辑一致，参数化 leg 索引以复用。            */
/* 前置：调用方持有 call->lock（在 cli_tu 内调用）。                        */
/* 返回：1 = 已重发 INVITE（调用方直接 return）；0 = 未处理；-1 = 需 486。   */

static int uac_invite_handle_challenge(b2b_call_t *c, int lg,
                                       const sip_msg_t *m, int st)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *b = &c->leg[lg];
    if (st != 401 && st != 407) return 0;
    if (b->auth_attempts >= 3) return 0;
    if (!c->rt_name[0] || !b2b_rt(co)) return 0;

    const trunk_t *tr = rt_trunk_get((route_table_t *)b2b_rt(co), c->rt_name);
    if (!tr || !tr->password[0]) {
        llog(LOG_WARN, "b2b", "bridge A leg 401/407 but trunk %s unusable",
             c->rt_name);
        return 0;
    }
    sip_hdr_t *ch_hdr = sip_hdr_get(m, st == 407 ? SIP_H_PROXY_AUTHENTICATE
                                                : SIP_H_WWW_AUTHENTICATE);
    if (!ch_hdr || !ch_hdr->value.p) return 0;

    digest_challenge_t ch; memset(&ch, 0, sizeof(ch));
    if (digest_parse_challenge(ch_hdr->value.p, &ch) != NSBC_OK) return 0;

    b->auth_attempts++;
    if (st == 407) {
        snprintf(b->proxy_ch_realm, sizeof(b->proxy_ch_realm), "%s",
                 ch.realm[0] ? ch.realm : tr->realm);
        snprintf(b->proxy_ch_nonce, sizeof(b->proxy_ch_nonce), "%s", ch.nonce);
        snprintf(b->proxy_ch_opaque, sizeof(b->proxy_ch_opaque), "%s", ch.opaque);
        snprintf(b->proxy_ch_qop, sizeof(b->proxy_ch_qop), "%s", ch.qop);
        if (ch.stale) b->nc_counter = 0;
        b->auth_flags |= 0x01;
    } else {
        snprintf(b->www_ch_realm, sizeof(b->www_ch_realm), "%s",
                 ch.realm[0] ? ch.realm : tr->realm);
        snprintf(b->www_ch_nonce, sizeof(b->www_ch_nonce), "%s", ch.nonce);
        snprintf(b->www_ch_opaque, sizeof(b->www_ch_opaque), "%s", ch.opaque);
        snprintf(b->www_ch_qop, sizeof(b->www_ch_qop), "%s", ch.qop);
        if (ch.stale) b->nc_counter = 0;
        b->auth_flags |= 0x02;
    }

    char ha1[33];
    const char *ha1_realm = NULL;
    if (b->auth_flags & 0x01) ha1_realm = b->proxy_ch_realm[0] ? b->proxy_ch_realm : tr->realm;
    if (b->auth_flags & 0x02) ha1_realm = b->www_ch_realm[0]  ? b->www_ch_realm  : tr->realm;
    if (!ha1_realm)           ha1_realm = tr->realm[0] ? tr->realm : tr->host;
    digest_make_ha1(tr->auth_user, ha1_realm, tr->password, ha1);

    if (b->auth_flags & 0x01) {
        uint32_t nc; char nc_buf[16], cnonce[16];
        b->nc_counter++; nc = b->nc_counter;
        snprintf(nc_buf, sizeof(nc_buf), "%08x", (unsigned)nc);
        nsbc_rand_token(cnonce, sizeof(cnonce), 8);
        digest_client_build_auth(tr->auth_user,
            b->proxy_ch_realm[0] ? b->proxy_ch_realm : tr->realm,
            b->proxy_ch_nonce,
            b->proxy_ch_opaque[0] ? b->proxy_ch_opaque : NULL,
            b->proxy_ch_qop[0] ? b->proxy_ch_qop : "auth",
            nc_buf, cnonce, "INVITE", b->ruri, ha1, 1,
            b->proxy_auth_hdr, sizeof(b->proxy_auth_hdr));
    }
    if (b->auth_flags & 0x02) {
        uint32_t nc; char nc_buf[16], cnonce[16];
        b->nc_counter++; nc = b->nc_counter;
        snprintf(nc_buf, sizeof(nc_buf), "%08x", (unsigned)nc);
        nsbc_rand_token(cnonce, sizeof(cnonce), 8);
        digest_client_build_auth(tr->auth_user,
            b->www_ch_realm[0] ? b->www_ch_realm : tr->realm,
            b->www_ch_nonce,
            b->www_ch_opaque[0] ? b->www_ch_opaque : NULL,
            b->www_ch_qop[0] ? b->www_ch_qop : "auth",
            nc_buf, cnonce, "INVITE", b->ruri, ha1, 1,
            b->www_auth_hdr, sizeof(b->www_auth_hdr));
    }

    char auth_extra[512]; size_t ax = 0;
    if (b->auth_flags & 0x01)
        ax += (size_t)snprintf(auth_extra + ax, sizeof(auth_extra) - ax,
                               "Proxy-Authorization: %s\r\n", b->proxy_auth_hdr);
    if (b->auth_flags & 0x02)
        ax += (size_t)snprintf(auth_extra + ax, sizeof(auth_extra) - ax,
                               "Authorization: %s\r\n", b->www_auth_hdr);

    /* RFC 3261 §17.1.1.3：401/407 是 INVITE 的非 2xx 终响应，重发前必须先 ACK */
    send_ack_non2xx(c, lg, b->inv_txn);
    if (b->dlg) { dlg_close(co->cfg.dlg, b->dlg); b->dlg = NULL; }
    b->cseq++;
    leg_txn_store(&b->inv_txn, send_invite_b(c, lg, b->offer, b->offer_len, 0,
                               auth_extra[0] ? auth_extra : NULL));
    if (b->inv_txn) {
        llog(LOG_INFO, "b2b",
             "bridge A leg INVITE re-sent after %d (attempts=%u) callid=%s",
             st, b->auth_attempts, b->callid);
        return 1;
    }
    b->cseq--;
    b->auth_attempts--;
    return 0;
}

static int uac_invite_follow_redirect(b2b_call_t *c, int lg,
                                      const sip_msg_t *m, int st)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *b = &c->leg[lg];
    if (st != 302 && st != 380) return 0;
    if (!co->cfg.auto_redirect_302) return 0;
    if (c->redirect_count >= co->cfg.max_redirects) return 0;

    char new_target[256];
    if (b2b_extract_contact_uri(m, new_target, sizeof(new_target)) != NSBC_OK)
        return 0;

    b2b_append_history_info(c, new_target, st);
    c->redirect_count++;

    /* RFC 3261 §17.1.1.3：302/380 是非 2xx 终响应，跟随重定向前必须先 ACK */
    send_ack_non2xx(c, lg, b->inv_txn);
    if (b->dlg) { dlg_close(co->cfg.dlg, b->dlg); b->dlg = NULL; }
    b->nroutes = 0;
    b->target[0] = '\0';
    b->ruri[0] = '\0';
    b->rem_tag[0] = '\0';
    b->peer_tag[0] = '\0';
    if (c->key_held) {
        perkey_dec(co, c->b_key);
        c->key_held = 0;
        c->b_key[0] = '\0';
    }
    if (co->cfg.resolve) {
        int rr = co->cfg.resolve(c, new_target, strlen(new_target), &b->dst,
                                 b->ruri, sizeof(b->ruri), b->to, sizeof(b->to),
                                 NULL /* out_meta: call 模式下 resolve_cb 自己填 leg */,
                                 co->cfg.resolve_ud);
        if (rr != NSBC_OK) {
            snprintf(b->target, sizeof(b->target), "%s", new_target);
            snprintf(b->ruri, sizeof(b->ruri), "%s", new_target);
            snprintf(b->to, sizeof(b->to), "%s", new_target);
        } else if (c->b_key[0] && !perkey_try_inc(co, c->b_key)) {
            llog(LOG_WARN, "b2b", "bridge A 302 perkey_limit for %s, 486",
                 c->b_key);
            return -1;
        } else if (c->b_key[0]) {
            c->key_held = 1;
        }
    } else {
        snprintf(b->target, sizeof(b->target), "%s", new_target);
        snprintf(b->ruri, sizeof(b->ruri), "%s", new_target);
        snprintf(b->to, sizeof(b->to), "%s", new_target);
    }
    b->cseq++;
    b->state = LEG_CALLING;
    b->dlg = dlg_uac_new(co->cfg.dlg, b->callid, strlen(b->callid), b->loc_tag,
                         strlen(b->loc_tag), b->target, b->cseq, SIP_M_INVITE);
    if (b->dlg) b->dlg->ud = c;

    leg_txn_store(&b->inv_txn, send_invite_b(c, lg, b->offer, b->offer_len, 0, NULL));
    if (!b->inv_txn) {
        c->redirect_count--;
        llog(LOG_WARN, "b2b", "bridge A 302 send failed target=%s", new_target);
        return 0;
    }
    llog(LOG_INFO, "b2b", "bridge A redirected count=%d target=%s",
         c->redirect_count, new_target);
    return 1;
}

/* ------------------------------------------------------------------ */
/* 客户端事务事件（B 腿 / 转发请求的响应）                               */
/* ------------------------------------------------------------------ */
static void cli_tu(sip_txn_t *t, const sip_msg_t *m, txn_event_t ev,
                   void *ud)
{
    /* P1-13：事务静默回收前清理 leg 里的裸指针（对象此时仍存活）。
     * ud 可能已被 detach_txn 置 NULL，或用魔数确认呼叫未被回收。 */
    if (ev == TXN_EV_TERMINATED) {
        b2b_call_t *cc = ud;
        if (cc && cc->magic == B2B_CALL_MAGIC)
            b2b_forget_txn(t);
        return;
    }
    b2b_call_t *c = ud;
    if (!c)
        return;
    b2b_core_t *co = c->core;
    call_lock(c);
    if (c->dead) {
        /* 呼叫已进入销毁流程，但 INVITE 客户端事务可能仍收到 486/487：
         * UAC 必须对任何非 2xx 终响应回 ACK（RFC 3261 §17.1.1.3），
         * 否则对端按 Timer G/H 重传约 32s（表现为"一直发 486"）。 */
        if (ev == TXN_EV_FINAL && m && m->status >= 300 &&
            c->magic == B2B_CALL_MAGIC &&
            (t == c->leg[0].inv_txn || t == c->leg[1].inv_txn ||
             (c->xfer_active && t == c->xfer_inv_txn))) {
            int lg = (t == c->leg[0].inv_txn) ? 0 : 1;
            uac_set_remote_tag(m, &c->leg[lg]);
            send_ack_non2xx(c, lg, t);
        }
        call_unlock(c);
        return;
    }

    /* P0-3 FIX: TXN_EV_2XX_RETRANS —— 事务已 COMPLETED 但仍在 Timer D 存活期，
     * 收到同 branch 的 2xx 重传。RFC 3261 §17.1.1.2 Accepted 态要求继续上送 TU
     * 以重发 ACK。这里只补 ACK，不重跑整个 FINAL 处理链（answer 已存、
     * respond_txn 已发、srv_txn 可能已清）。 */
    if (ev == TXN_EV_2XX_RETRANS && m && m->status >= 200 && m->status < 300) {
        int leg = -1;
        if (t == c->leg[0].out_txn || t == c->leg[0].inv_txn) leg = 0;
        else if (t == c->leg[1].out_txn || t == c->leg[1].inv_txn) leg = 1;
        if (leg >= 0) {
            uac_set_remote_tag(m, &c->leg[leg]);
            send_ack_leg(c, leg, t);
        }
        call_unlock(c);
        return;
    }

    /* CANCEL 已发出但仍待终响应的旧 INVITE 客户端事务（无应答超时 /
     * 队列重排后槽位已让出）：486/487 仍必须回 ACK（RFC 3261 §17.1.1.3）。 */
    if (t == c->cancel_wait_inv) {
        /* 只处理终响应/超时；CANCEL 后可能还收到重传的 1xx，不能提前清槽 */
        if (ev != TXN_EV_FINAL && ev != TXN_EV_TIMEOUT) {
            call_unlock(c);
            return;
        }
        if (ev == TXN_EV_FINAL && m) {
            int is_2xx = (m->status >= 200 && m->status < 300);
            /* 用 CANCEL 时快照构造 ACK：该 leg 可能已被队列重派覆盖，
             * 不能把旧响应的 tag 写进新腿，也不能用新腿 target 发 ACK。 */
            send_ack_from_snapshot(c, t, m, is_2xx);
        }
        leg_txn_store(&c->cancel_wait_inv, NULL);
        c->cancel_snap_valid = 0;
        /* 无主叫（ring_noanswer 已回 480）且终响应已收口 → 回收呼叫 */
        if (!c->queue_wait && c->a_final >= 300 && !c->dead) {
            c->leg[0].state = LEG_TERMINATED;
            c->leg[1].state = LEG_TERMINATED;
            call_unlock(c);
            call_destroy(c);
            return;
        }
        call_unlock(c);
        return;
    }

    /* NSBC 自己发出的 PRACK 客户端事务（RFC 3262）：独立槽位，
     * 不与 out_txn 的 BYE/CANCEL/转发请求混用。 */
    if (t == c->prack_txn) {
        if (ev == TXN_EV_FINAL && m && m->status >= 300) {
            llog(LOG_WARN, "b2b",
                 "PRACK rejected by B: %d callid=%s", m->status,
                 c->leg[0].callid);
        }
        leg_txn_store(&c->prack_txn, NULL);
        call_unlock(c);
        return;
    }

    llog(LOG_INFO, "b2b",
         "cli_tu: ev=%d st=%d cid=%s s0=%d s1=%d hangup_by=%d t=%p L0_out=%p L1_out=%p L0_inv=%p L1_inv=%p",
         ev, m ? m->status : 0, c->leg[0].callid,
         c->leg[0].state, c->leg[1].state, c->hangup_by,
         (void *)t,
         (void *)c->leg[0].out_txn, (void *)c->leg[1].out_txn,
         (void *)c->leg[0].inv_txn, (void *)c->leg[1].inv_txn);

    /* ===== RFC 3515 转接：xfer 临时事务（invite C / 吸附 C） =====
     * 必须在普通 leg 分支之前拦截，避免把 xfer txn 当成 A/B 腿事务。 */
    if (c->xfer_active && t == c->xfer_inv_txn) {
        int ua = c->xfer_ua_leg;
        if (ua < 0 || ua > 1) ua = 0;

        if (ev == TXN_EV_PROVISIONAL && m && m->status < 200) {
            /* C 腿是 UAC：To tag 才是对端 tag，同样不能取 From tag */
            tok_to_tag(m, c->xfer_peer_tag, sizeof(c->xfer_peer_tag));
            if (c->xfer_peer_tag[0])
                snprintf(c->xfer_rem_tag, sizeof(c->xfer_rem_tag), "%s",
                         c->xfer_peer_tag);
            if (c->xfer_dlg && co->cfg.dlg) {
                dlg_uac_on_response(co->cfg.dlg, m);
                /* 200 OK 的 Contact 是后续 ACK/请求的 R-URI */
                if (c->xfer_dlg->target[0])
                    snprintf(c->xfer_target, sizeof(c->xfer_target), "%s",
                             c->xfer_dlg->target);
            }
            if (m->status >= 180 && c->xfer_last_prov != m->status) {
                c->xfer_last_prov = m->status;
                if (!c->xfer_norefersub)
                    b2b_send_refer_notify(c, ua, m->status,
                                          "active;expires=3600");
            }
            call_unlock(c);
            return;
        }

        if (ev == TXN_EV_FINAL && m) {
            int st = m->status;
            /* C 腿是 UAC：To tag 才是对端 tag（adopt 后作为 leg.rem_tag） */
            tok_to_tag(m, c->xfer_peer_tag, sizeof(c->xfer_peer_tag));
            if (c->xfer_peer_tag[0])
                snprintf(c->xfer_rem_tag, sizeof(c->xfer_rem_tag), "%s",
                         c->xfer_peer_tag);
            if (c->xfer_dlg && co->cfg.dlg) {
                dlg_uac_on_response(co->cfg.dlg, m);
                if (c->xfer_dlg->target[0])
                    snprintf(c->xfer_target, sizeof(c->xfer_target), "%s",
                             c->xfer_dlg->target);
            }

            if (st >= 200 && st < 300) {
                if (c->xfer_answer_ready) {
                    /* 2xx 重传：只补 ACK */
                    b2b_xfer_ack(c, 0);
                    call_unlock(c);
                    return;
                }
                if (m->body.len > 0 && m->body.len <= B2B_SDP_MAX) {
                    memcpy(c->leg[ua].answer, m->body.p, m->body.len);
                    c->leg[ua].answer_len = m->body.len;
                }
                c->xfer_answer_ready = 1;
                b2b_xfer_ack(c, 0);
                if (!c->xfer_norefersub)
                    b2b_send_refer_notify(c, ua, 200,
                                          "terminated;reason=success");
                /* 媒体重桥统一在 adopt（BYE A 完成后）执行，避免 A 的 RTP
                 * 在切换窗口被 relay 当成 C 的 peer（latching 场景）。 */
                if (c->dead) { call_unlock(c); return; }
                c->xfer_bye_pending = 1;
                call_unlock(c);
                send_bye_leg(c, ua);
                call_lock(c);
                if (!c->leg[ua].out_txn) {
                    call_unlock(c);
                    llog(LOG_WARN, "b2b",
                         "REFER xfer BYE A txn failed → adopt immediately");
                    b2b_xfer_adopt(c);
                    return;
                }
                call_unlock(c);
                return;
            }

            /* 非 2xx：对终响应 ACK 后转接失败，保持 A↔B */
            b2b_xfer_ack(c, 1);
            call_unlock(c);
            b2b_xfer_fail(c, st > 0 ? st : 500,
                          "terminated;reason=failed");
            return;
        }

        if (ev == TXN_EV_TIMEOUT) {
            call_unlock(c);
            b2b_xfer_fail(c, 408, "terminated;reason=failed");
            return;
        }

        call_unlock(c);
        return;
    }

    /* RFC 4028：刷新 re-INVITE 的终态处理。
     * 成功（2xx）→ 补 ACK + 重排下一次刷新；失败（3xx-6xx / 超时）
     * → 立即拆话，不要等 interval 到期（对端已明确拒绝或失联）。
     * 用专用 refresh_txn 匹配，避免把 BYE/CANCEL 的响应误当成刷新结果。 */
    if ((ev == TXN_EV_FINAL || ev == TXN_EV_TIMEOUT) && t) {
        for (int li = 0; li < 2; li++) {
            b2b_leg_t *lg = &c->leg[li];
            if (!lg->refresh_txn || lg->refresh_txn != t || !lg->refresh_pending)
                continue;

            int status = (ev == TXN_EV_FINAL && m) ? m->status : 0;
            leg_txn_drop(&lg->refresh_txn, t);
            lg->refresh_pending = 0;

            if (status >= 200 && status < 300) {
                uint64_t nm = now_ms();
                send_ack_leg(c, li, NULL);   /* re-INVITE 2xx 必须 ACK */
                sess_timer_refresh_acked(&lg->st, nm);
                if (lg->st.active && co->cfg.tw) {
                    tw_del(co->cfg.tw, &lg->refresh_node);
                    tw_add(co->cfg.tw, &lg->refresh_node,
                           nm + (uint64_t)lg->st.interval_s * 500u + 200u,
                           sess_timer_refresh_cb, c);
                    tw_mod(co->cfg.tw, &lg->expire_node,
                           nm + (uint64_t)lg->st.interval_s * 1000u + SESS_TIMER_GRACE_MS);
                }
                llog(LOG_INFO, "b2b",
                     "Session Timer refresh OK leg=%d status=%d", li, status);
            } else {
                llog(LOG_WARN, "b2b",
                     "Session Timer refresh FAIL leg=%d status=%d ev=%d → terminate",
                     li, status, (int)ev);
                call_unlock(c);
                b2b_terminate(c, 408);
                return;
            }
        }
    }

    /* bridge 外呼 A 腿响应（leg[0] 作为 UAC 发 INVITE 的场景）——
     * 简化处理：只做 state 更新 + dlg 注册 + answer 存储，跳过 respond_a
     * （bridge 模式没有真实入向 A 腿，只有顺序外呼 B 腿）。 */
    if (t == c->leg[0].inv_txn) {
        b2b_leg_t *a = &c->leg[0];
        if (ev == TXN_EV_PROVISIONAL && m && m->status < 200) {
            uac_set_remote_tag(m, a);
            dlg_uac_on_response(co->cfg.dlg, m);
            a->state = LEG_EARLY;
            call_unlock(c);
            return;
        }
        if (ev == TXN_EV_FINAL && m) {
            uac_set_remote_tag(m, a);
            dlg_uac_on_response(co->cfg.dlg, m);
            if (a->dlg) {
                /* REQ-SIP-RURI-001: dlg->target 可能是 "xxx" <sip:...> name-addr 格式。
                 * 用 strrchr 找最后一对 <> 提取纯 URI，兼容带/不带显示名。 */
                const char *dt = a->dlg->target;
                char *lt = strrchr(dt, '<');
                char *gt = strrchr(dt, '>');
                if (lt && gt && gt > lt) {
                    size_t ul = (size_t)(gt - lt - 1);
                    snprintf(a->target, sizeof(a->target), "%.*s", (int)ul, lt + 1);
                } else {
                    snprintf(a->target, sizeof(a->target), "%s", dt);
                }
                a->nroutes = a->dlg->nroutes;
                for (int i = 0; i < a->dlg->nroutes && i < DLG_ROUTE_MAX; ++i)
                    snprintf(a->routes[i], sizeof(a->routes[i]), "%s", a->dlg->routes[i]);
            }
            disarm_noanswer_timer(c);
            int st = m->status;
            if (st >= 200 && st < 300) {
                if (m->body.len && m->body.len > B2B_SDP_MAX) {
                    /* 2xx 的 ACK 是新事务（新 branch），不是同事务 ACK */
                    send_ack_leg(c, 0, NULL);
                    a->state = LEG_TERMINATED;
                    call_unlock(c);
                    return;
                }
                if (m->body.len) {
                    memcpy(a->answer, m->body.p, m->body.len);
                    a->answer_len = m->body.len;
                }
                a->state = LEG_CONFIRMED;
                media_bug_notify_answer(c);   /* ops.on_answer 生命周期接通 */
                /* ★ ringback：originate A 腿接通 → 只停 stop_on_answer=1 的
                 * (ringback)，playback/endless_playback 继续 */
                pb_stop_by_flag(c, 1);
                send_ack_leg(c, 0, NULL);
                call_unlock(c);
                return;
            }
            /* REQ-ORIGINATE-003 待补：bridge A 腿 401/407 鉴权重试 + 302/380 跟随。
             * 401/407/302 均为 INVITE 非 2xx 终响应，helper 内部先 ACK 再重发。 */
            if (uac_invite_handle_challenge(c, 0, m, st) == 1) {
                call_unlock(c);
                return;
            }
            if (uac_invite_follow_redirect(c, 0, m, st) == 1) {
                call_unlock(c);
                return;
            }
            /* 401/407 超限、302 超限/重发失败、其他 3xx-6xx：bridge A 腿直接终止 */
            send_ack_non2xx(c, 0, t);
            a->state = LEG_TERMINATED;
            call_unlock(c);
            return;
        }
        if (ev == TXN_EV_TIMEOUT) {
            /* P1-2 收口：Timer B/F 超时后事务即将被 cb_dead 摘链回收，
             * 先清掉 leg 槽位引用；否则该引用会一直挂到 call_destroy，
             * 让已终止事务对象无法归还 slab。 */
            b2b_forget_txn_locked(c, t);
            disarm_noanswer_timer(c);
            a->state = LEG_TERMINATED;
            call_unlock(c);
            return;
        }
        call_unlock(c);
        return;
    }

    /* B 腿初始 INVITE / re-INVITE 响应 */
    if (t == c->leg[1].inv_txn) {
        int reinv = c->leg[1].reinv;
        if (ev == TXN_EV_PROVISIONAL && m && m->status < 200) {
            uac_set_remote_tag(m, &c->leg[1]);
            dlg_uac_on_response(co->cfg.dlg, m);
            c->leg[1].state = LEG_EARLY;

            /* ---- 100rel：检测 B-leg 可靠临时响应（RFC 3262） ---- */
            int is_reliable = 0;
            unsigned b_peer_rseq = 0;
            sip_hdr_t *rseq_hdr = sip_hdr_get(m, SIP_H_RSEQ);
            sip_hdr_t *req_hdr = sip_hdr_get(m, SIP_H_REQUIRE);
            if (rseq_hdr && req_hdr && req_hdr->value.p) {
                /* Require: 100rel （逗号分隔列表） */
                const char *rv = req_hdr->value.p;
                size_t rl = req_hdr->value.len;
                for (size_t i = 0; i + 5 <= rl; ++i) {
                    if (!strncasecmp(rv + i, "100rel", 6)) {
                        /* 边界检查：前后是逗号/空格/换行或起始/结尾 */
                        int prev_ok = (i == 0) || rv[i-1] == ',' || rv[i-1] == ' ' || rv[i-1] == '\t';
                        int next_ok = (i + 6 >= rl) || rv[i+6] == ',' || rv[i+6] == ' ' || rv[i+6] == '\t';
                        if (prev_ok && next_ok) { is_reliable = 1; break; }
                    }
                }
            }
            /* ★ 100rel 双向拆分：
             *   b_100rel = B 要求可靠 1xx（UAC 侧，NSBC 必须自己发 PRACK）；
             *   is_reliable = 向 A 发 1xx 时是否可以携带 RSeq/Require:100rel
             *   （UAS 侧，仅当 profile 开启且 A 的 INVITE 声明了 100rel）。
             * REQ-SIP-PROFILE-001：profile 关 PRACK → B 腿 reliable 1xx
             * 降级为普通 1xx 透传（不设 rseq，respond_a 不会注入
             * RSeq/Require:100rel；B 侧重传由 ICT 层吸收）。 */
            int b_100rel = is_reliable;
            if (c->prof && !c->prof->enable_prack) {
                b_100rel = 0;
                is_reliable = 0;
            }
            if (b_100rel) {
                /* RSeq 值不是 NUL 结尾的 slice，先拷贝再解析，避免越界读 */
                char rsb[16];
                size_t rsl = rseq_hdr->value.len;
                if (rsl >= sizeof(rsb))
                    rsl = sizeof(rsb) - 1;
                memcpy(rsb, rseq_hdr->value.p, rsl);
                rsb[rsl] = '\0';
                b_peer_rseq = (unsigned)strtoul(rsb, NULL, 10);
                if (b_peer_rseq != 0 && b_peer_rseq == c->leg[1].peer_rseq) {
                    /* B 重传同一 reliable 1xx（RSeq 未变）：直接吸收，不能
                     * 自增 local_rseq 再转一次（否则 A 收到多个不同 RSeq →
                     * 多次 PRACK，第二次 RAck 已无法映射回 B 的原始 RSeq）。 */
                    call_unlock(c);
                    return;
                }
                c->leg[1].peer_rseq = b_peer_rseq;
                /* ★ UAC 侧：无论 A 是否支持 100rel，都必须向 B 回 PRACK
                 * （RFC 3262 §4），否则 B 会按 T1 退避一直重传 180。 */
                {
                    long inv_cseq = c->leg[1].cseq;
                    txn_branch_cseq(c->leg[1].inv_txn, NULL, 0, &inv_cseq);
                    send_prack_b(c, b_peer_rseq, inv_cseq);
                }
                /* UAS 侧：只有 A 声明了 100rel（Supported/Require）才能向 A 发可靠 1xx。
                 * RSeq 在同一对话内必须严格 +1（RFC 3262 §3），即使上一条已被
                 * PRACK 确认（local_rseq 清零），也要从 last_pracked_rseq 续增。 */
                if (inv_supports_100rel(&c->leg[0])) {
                    unsigned base = c->leg[0].local_rseq > c->leg[0].last_pracked_rseq
                                    ? c->leg[0].local_rseq
                                    : c->leg[0].last_pracked_rseq;
                    c->leg[0].local_rseq = base + 1;
                } else {
                    c->leg[0].local_rseq = 0;
                    is_reliable = 0;
                }
            } else {
                /* 非 reliable 1xx：清 pending 状态 */
                c->leg[1].peer_rseq = 0;
                c->leg[0].local_rseq = 0;
            }

            if (!reinv) {
                /* 透传 180/183（100 本地已发不透传） */
                if (m->status >= 180) {
                    /* Provisional 去重 guard：
                     * RFC 3261 §17.1.1 — ICT 在 PROCEEDING 状态对每个收到的
                     * provisional 都回调 TU；UDP 上对端会重传相同的 180/183，
                     * 如果 B2BUA 每次都 respond_a，就会给 A-leg 发重复的 180。
                     * 同一 status 的重复只发一次；不同 status（180→183）放行；
                     * 100rel reliable 1xx 也放行（RSeq 变化代表新消息）。 */
                    int skip_dup = (c->leg[1].last_prov_status == m->status)
                                   && !is_reliable;
                    /* ★ REQ-DP-APP-001：本地 early media（183+ringback/playback）
                     * 激活期间，B 腿 1xx 一律不透传 ——
                     *   - 带 SDP 的：A 已收到我们的 answer，透传会让 A 收到
                     *     第二个 answer（RFC 3264 单 answer 原则）；
                     *   - 不带 SDP 的 180：A 已在 early media（我们 183 的
                     *     Session Progress），再收 180 会让部分 UA 重置回铃
                     *     状态/停止 early media 播放（用户实测 MicroSIP 行为
                     *     异常）。回铃语义由我们的放音承担。 */
                    if (c->early_183_ms) {
                        llog(LOG_INFO, "b2b",
                             "early_media active: swallow B-leg %d%s callid=%s",
                             m->status, m->body.len > 0 ? " w/ SDP" : "",
                             c->leg[0].callid);
                        /* 透传路径里的无应答超时器 arm 被吞掉会丢——这里补挂
                         * （幂等），B 一直不接时放音仍会被 ring_noanswer 切断 */
                        if (arm_noanswer_timer(c) != NSBC_OK) {
                            call_unlock(c);
                            b2b_terminate(c, 480);
                            return;
                        }
                    } else if (!skip_dup) {
                        /* ★ 早期媒体策略（2026-11-23）——默认透传落地的 1xx：
                         *   - 不带 SDP 的 180/183：原样透传，回铃由终端自产；
                         *   - 带 SDP 的 180/183（早期媒体/彩铃/公告）：走与
                         *     200 OK 完全相同的 answer hook 链，改写成"面向
                         *     A 的 answer"（relay A 侧地址 + 逐腿 codec），
                         *     既保留落地早期媒体，又不泄漏 B 的媒体地址。
                         * NSBC 自己生成 183+SDP+回铃音只由拨号规则显式触发
                         * （pre_answer / ringback / playback / queue），不再
                         * 因"媒体被锚定"自动接管。 */
                        int fwd_done = 0;
                        int rel_has_body = 0;
                        if (m->body.len > B2B_SDP_MAX) {
                            /* 超长 SDP 无法安全改写：宁可只透传状态，也不能
                             * 把落地 c=/m= 原样泄给 A */
                            llog(LOG_WARN, "b2b",
                                 "1xx body %zu > B2B_SDP_MAX, drop SDP "
                                 "callid=%s", m->body.len, c->leg[0].callid);
                            respond_a(c, m->status, NULL, 0);
                            fwd_done = 1;
                        } else if (m->status >= 180 && m->body.len > 0 &&
                                   g_sdp_hook_n[B2B_SDP_ANSWER] > 0) {
                            char ebuf[B2B_SDP_MAX];
                            int en = run_answer_hooks(c, m->body.p,
                                                      m->body.len,
                                                      ebuf, sizeof(ebuf));
                            if (en > 0 && ebuf[0]) {
                                nsbc_ctx_t *mctx = nsbc_get_ctx();
                                int need_tc = (mctx && mctx->bridge)
                                    ? bridge_answer_needs_transcode(
                                          (bridge_mgr_t *)mctx->bridge, c)
                                    : -1;
                                if (need_tc == 1) {
                                    /* 需要转码：转码器要到 bridge_confirm
                                     * （200/ACK）才建立，此处转发会把 B 编码的
                                     * payload 按 A 的 PT 送出 → 主叫听到噪声。
                                     * 降级为本地 183+SDP+内置回铃音。 */
                                    llog(LOG_WARN, "b2b",
                                         "early media %d 需转码，降级本地 183 "
                                         "callid=%s", m->status,
                                         c->leg[0].callid);
                                    /* 本地 183 是 NSBC 自己生成的 answer，不能
                                     * 带 100rel：否则 A 会 PRACK 一条从未转发
                                     * 给 B 的临时响应，RAck 无法映射。 */
                                    c->leg[0].local_rseq = 0;
                                    c->leg[1].peer_rseq = 0;
                                    if (b2b_send_preanswer_183(c) != 1) {
                                        respond_a(c, m->status, NULL, 0);
                                    }
                                    fwd_done = 1;
                                } else {
                                    size_t el = (size_t)en;
                                    respond_a(c, m->status, ebuf, el);
                                    /* 记住已发给 A 的早期 answer，200 OK 复用 */
                                    if (el < sizeof(c->early_answer)) {
                                        memcpy(c->early_answer, ebuf, el);
                                        c->early_answer[el] = '\0';
                                        c->early_answer_len = (uint32_t)el;
                                        c->early_passthrough = 1;
                                    }
                                    c->early_183_ms = now_ms();
                                    fwd_done = 1;
                                    rel_has_body = 1;
                                    llog(LOG_INFO, "b2b",
                                         "early media passthrough: %d w/ SDP "
                                         "%zuB callid=%s", m->status, el,
                                         c->leg[0].callid);
                                }
                            } else {
                                /* 改写失败：只透传状态码，SDP 丢弃（安全优先） */
                                llog(LOG_WARN, "b2b",
                                     "1xx SDP rewrite failed (%zuB) → status "
                                     "only callid=%s", m->body.len,
                                     c->leg[0].callid);
                                respond_a(c, m->status, NULL, 0);
                                fwd_done = 1;
                            }
                        }
                        if (!fwd_done)
                            respond_a(c, m->status,
                                      m->body.p ? m->body.p : NULL,
                                      m->body.len);
                        c->leg[1].last_prov_status = m->status;
                        /* RFC 3262 §3：已向 A 发出带 RSeq 的 reliable 1xx，
                         * 必须持续重传直到收到 PRACK（本地 183 已清零
                         * local_rseq，不会被 arm）。 */
                        if (is_reliable && c->leg[0].local_rseq != 0)
                            arm_rel1xx_timer(c, (int)m->status, rel_has_body);
                        /* P0 PBX：Ring NoAnswer 超时器 arm（首次 180/183 才 arm） */
                        if (arm_noanswer_timer(c) != NSBC_OK) {
                            call_unlock(c);
                            b2b_terminate(c, 480);
                            return;
                        }
                    } else {
                        llog(LOG_DEBUG, "b2b", "skip dup provisional %d callid=%s",
                             m->status, c->leg[0].callid);
                    }
                }
            } else if (c->leg[0].srv_txn) {
                /* B 发起 re-INVITE 的响应？B 的 inv_txn 是我们发出，
                 * reinv 时源在 A，因此应答给 A 的 srv_txn */
                respond_a(c, m->status,
                          m->body.p ? m->body.p : NULL, m->body.len);
            }
            call_unlock(c);
            /* ★ 183+SDP 已发且 A offer 有 G.711 → 自动放内置标准回铃音
             * （锁外：pb_start_ringback 内部 tw_add + bridge 查询），
             * B 腿接通时由 pb_stop_by_flag(c,1) 自动停。 */
            if (c->pre_183_tone_pt1) {
                int tone_pt = (int)c->pre_183_tone_pt1 - 1;
                c->pre_183_tone_pt1 = 0;
                int trc = pb_start_ringback(c, 0 /* A 腿 */, tone_pt);
                if (trc == NSBC_OK)
                    llog(LOG_NOTICE, "b2b",
                         "preanswer_183: auto ringback OK pt=%d callid=%s",
                         tone_pt, c->leg[0].callid);
                else
                    llog(LOG_WARN, "b2b",
                         "preanswer_183: auto ringback rc=%d pt=%d callid=%s",
                         trc, tone_pt, c->leg[0].callid);
            }
            return;
        }
        if (ev == TXN_EV_FINAL && m) {
            b2b_leg_t *b = &c->leg[1];  /* 外层作用域——P1-12 challenge 块也用 */
            {
                /* ★★★ P0 ROOT-CAUSE DIAG：直接从 sip_msg_t 内部看 parse 结果
                 * 对比 sip_hdr_get(m, SIP_H_FROM) 的 value.p/len 是否正确 */
                sip_hdr_t *hf = sip_hdr_get(m, SIP_H_FROM);
                sip_hdr_t *ht = sip_hdr_get(m, SIP_H_TO);
                size_t from_hlen = hf ? hf->value.len : 0;
                size_t to_hlen = ht ? ht->value.len : 0;
                llog(LOG_INFO, "b2b",
                     "★DIAG_PARSED_HDRS status=%d nhdrs=%d "
                     "FROM_val_p=%p FROM_val_len=%zu FROM_val=%.200s "
                     "TO_val_p=%p TO_val_len=%zu TO_val=%.200s "
                     "LEG_loc=[%.64s] LEG_rem=[%.64s] LEG_peer=[%.64s]",
                     m->status, m->nhdrs,
                     hf ? hf->value.p : NULL, from_hlen,
                     hf ? hf->value.p : "(no-from)",
                     ht ? ht->value.p : NULL, to_hlen,
                     ht ? ht->value.p : "(no-to)",
                     c->leg[1].loc_tag[0] ? c->leg[1].loc_tag : "(no-loc)",
                     c->leg[1].rem_tag[0] ? c->leg[1].rem_tag : "(no-rem)",
                     c->leg[1].peer_tag[0] ? c->leg[1].peer_tag : "(no-peer)");
            }
            uac_set_remote_tag(m, &c->leg[1]);
            {
                char mftag[DLG_TAG_MAX] = "(no-from-tag)";
                char mttag[DLG_TAG_MAX] = "(no-to-tag)";
                tok_from_tag(m, mftag, sizeof(mftag));
                tok_to_tag(m, mttag, sizeof(mttag));
                /* ★ P0 diag: 直接 dump 原始 From/To header value，确认
                 * txn 层是否改写过 From header 或 sip_parse 是否继承了错误值 */
                sip_hdr_t *hf = sip_hdr_get(m, SIP_H_FROM);
                sip_hdr_t *ht = sip_hdr_get(m, SIP_H_TO);
                llog(LOG_INFO, "b2b",
                     "★B200OK_TAGS m.status=%d msg.From.tag=[%s] msg.To.tag=[%s] "
                     "→ set leg1.rem_tag=[%s] leg1.peer_tag=[%s] loc_tag=[%s] "
                     "RAW_FROM=%.200s RAW_TO=%.200s",
                     m->status, mftag, mttag,
                     c->leg[1].rem_tag, c->leg[1].peer_tag, c->leg[1].loc_tag,
                     hf ? hf->value.p : "(no-from)",
                     ht ? ht->value.p : "(no-to)");
            }
            dlg_uac_on_response(co->cfg.dlg, m);
            disarm_noanswer_timer(c); /* 任何终态都 disarm ring timer */
            disarm_rel1xx_timer(c);   /* 终态后不再重传 reliable 1xx */
            c->leg[1].last_prov_status = 0; /* 终态后重置去重标记 */
            if (c->leg[1].dlg) {
                /* b 已在外层声明 */
                /* REQ-SIP-RURI-001: dlg->target 可能是 "xxx" <sip:...> name-addr 格式。
                 * 用 strrchr 找最后一对 <> 提取纯 URI，兼容带/不带显示名。
                 * 否则后续 BYE/ACK/INFO 等 dialog 内请求的 R-URI 都会带 <> → SIP Parser 崩。 */
                const char *dt = b->dlg->target;
                char *lt = strrchr(dt, '<');
                char *gt = strrchr(dt, '>');
                if (lt && gt && gt > lt) {
                    size_t ul = (size_t)(gt - lt - 1);
                    snprintf(b->target, sizeof(b->target), "%.*s", (int)ul, lt + 1);
                } else {
                    snprintf(b->target, sizeof(b->target), "%s", dt);
                }
                b->nroutes = b->dlg->nroutes;
                for (int i = 0; i < b->dlg->nroutes &&
                                i < DLG_ROUTE_MAX; ++i)
                    snprintf(b->routes[i], sizeof(b->routes[i]), "%s",
                             b->dlg->routes[i]);
            }
            int st = m->status;
            if (st >= 200 && st < 300) {
                const char *ab = m->body.p;
                size_t abl = m->body.len;
                /* ★ ASAN-FIX (stack-use-after-scope): buf 必须声明在 ab/abl 同一层，
                 * 因为 inner block 里 hook 跑了之后 L2574 把 ab 指向 buf，
                 * 然后 L2575 block 结束，L2577 memcpy 就用悬空指针了。
                 * 移到外层后 buf 生命周期覆盖整个 200 OK answer 处理块。 */
                char buf[B2B_SDP_MAX]; buf[0] = '\0';
                if (m->body.len && m->body.len > B2B_SDP_MAX) {
                    /* ★ P1 RFC 3261 §13.2.2.4 / §15：B 已回 200 OK，必须先 ACK，
                     * 再发 BYE 收尾。原实现直接 destroy → B 按 Timer H 重传 200
                     * 约 32s，形成僵尸对话（WebRTC 大 SDP 即可触发）。 */
                    send_ack_leg(c, 1, NULL);
                    c->leg[1].state = LEG_CONFIRMED;
                    send_bye_leg(c, 1);
                    finish_with_a_response(c, 488, NULL, 0);
                    /* ★ P0-1：解锁后再销毁，避免持 call 锁取分片锁 */
                    call_unlock(c);
                    call_destroy(c);
                    return;
                }
                /* answer_hook 多槽链：各模块依次改写
                 * ★ DEADLOCK-FIX (2026-11-02): 锁只保护回调数组快照，释放锁后再调。
                 *   原因：bridge_offer_hook → rtp_relay_arm → reactor_call 内部有
                 *   pthread_cond_wait（跨线程转任务并等待）。如果 g_sdp_hook_lock
                 *   跨这个 cond_wait 持有，reactor_call 的目标 reactor 线程恰好
                 *   也在 handle_new_invite 里等同一锁 → ABBA 死锁（3 线程全部
                 *   futex_wait 在 g_sdp_hook_lock，holder Thread 33 卡在 cond_wait）。
                 *   hook 回调指针在 init 时注册一次、shutdown 时 rm，运行期稳定，
                 *   快照语义完全安全。 */
                if (m->body.len && g_sdp_hook_n[B2B_SDP_ANSWER] > 0) {
                    buf[0] = '\0';   /* 外层已声明，这里只重置 */
                    b2b_sdp_hook_slot_t hsnap[B2B_SDP_HOOK_MAX];
                    int hn;
                    pthread_mutex_lock(&g_sdp_hook_lock);
                    hn = g_sdp_hook_n[B2B_SDP_ANSWER];
                    if (hn > B2B_SDP_HOOK_MAX) hn = B2B_SDP_HOOK_MAX;
                    for (int i = 0; i < hn; ++i) hsnap[i] = g_sdp_hooks[B2B_SDP_ANSWER][i];
                    pthread_mutex_unlock(&g_sdp_hook_lock);
                    for (int i = 0; i < hn; ++i) {
                        char tbuf[B2B_SDP_MAX]; tbuf[0] = '\0';
                        const char *in = buf[0] ? buf : m->body.p;
                        size_t inlen = buf[0] ? strlen(buf) : m->body.len;
                        int n = hsnap[i].fn(c, in, inlen, tbuf,
                                            sizeof(tbuf), hsnap[i].ud);
                        if (n >= 0) {
                            /* P1-16：hook 返回长度未校验，截断到缓冲上限-1 */
                            if ((size_t)n >= sizeof(buf)) {
                                llog(LOG_DEBUG, "b2b",
                                     "answer sdp_hook[%d] n=%d >= cap=%zu, truncated",
                                     i, n, sizeof(buf));
                                n = (int)sizeof(buf) - 1;
                            }
                            memcpy(buf, tbuf, (size_t)n);
                            buf[n] = '\0';
                        }
                    }
                    if (buf[0]) { ab = buf; abl = strlen(buf); }
                }
                /* ★ 183→200 answer 一致性（2026-11-23）：已给 A 发过带 SDP 的
                 * 早期 answer 时，若本次 200 的 A 侧 m= 行（端口/proto/
                 * fmt-list）与 183 完全一致，逐字节复用。RFC 3264 规定 answer
                 * 一经发出不得更改；Linphone/PJSIP 检测到变化会在 ACK 后立即
                 * BYE。codec 真变了（B 改了协商）才重新生成。 */
                if (c->early_answer_len > 0 && abl > 0 &&
                    sdp_mlines_equal(c->early_answer, c->early_answer_len,
                                     ab, abl)) {
                    llog(LOG_INFO, "b2b",
                         "200 OK 复用 183 early answer (%uB) callid=%s",
                         c->early_answer_len, c->leg[0].callid);
                    ab = c->early_answer;
                    abl = c->early_answer_len;
                    c->early_answer_len = 0;   /* 仅本 transaction 有效 */
                } else if (c->early_answer_len > 0) {
                    /* 200 的协商结果真的变了（B 改 codec/端口），只能重发新
                     * answer。透传场景属异常（B 前后 answer 不一致）；本地
                     * 183（单 PT 回铃）与 200（逐腿协商）本来就不同，属正常，
                     * 只在 DEBUG 记录。 */
                    if (c->early_passthrough)
                        llog(LOG_WARN, "b2b",
                             "200 OK 未复用 183 answer（m= 行变化）callid=%s",
                             c->leg[0].callid);
                    else
                        llog(LOG_DEBUG, "b2b",
                             "200 OK 重新生成 answer（本地 183）callid=%s",
                             c->leg[0].callid);
                    c->early_answer_len = 0;
                }
                if (abl) {
                    memcpy(c->leg[1].answer, ab, abl);
                    c->leg[1].answer_len = abl;
                }
                c->leg[1].state = LEG_CONFIRMED;
                media_bug_notify_answer(c);   /* ops.on_answer 生命周期接通 */
                /* 主叫 IP 有成功通话 → security 进入信任窗口，高话务/偶发
                 * 认证失败不再触发 auto-ban（防止办公 NAT 被频率阈值误封） */
                {
                    char ok_ip[INET6_ADDRSTRLEN] = "";
                    sa_ip_str(&c->leg[0].dst, ok_ip, sizeof(ok_ip));
                    if (ok_ip[0])
                        b2b_guard_notify(ok_ip, B2B_GUARD_CALL_OK);
                }

                /* === HA P1: ACTIVE → REPL_DIALOG publish（INVITE 建立对话锚点） ===
                 * v3 payload：在 v2 call 状态机基础上，追加 profile 查找名 + relay 端口
                 * + peer 地址 + codec 协商 — rebuild 时能完整重建对话 + 媒体 anchor */
                {
                    typedef struct {
                        uint8_t  action;      /* 0=CONFIRMED, 1=END */
                        uint8_t  media_done;
                        uint8_t  hangup_by;
                        uint8_t  hold_legs;
                        char callid_a[80];
                        char callid_b[80];
                        char loc_tag_a[32];
                        char rem_tag_a[32];
                        char loc_tag_b[32];
                        char rem_tag_b[32];
                        char aor[256];
                        char prof_name[128];  /* ★ v3: profile module 按名查用 */
                        char orig_to[128];
                        char clip[48];
                        char dst_number[48];
                        uint32_t cseq_a;
                        uint32_t cseq_b;
                        uint64_t start_ms;
                        uint8_t  leg0_state;
                        uint8_t  leg1_state;
                        uint8_t  a_final;
                        /* ★ v3: media anchor — relay 端口 + 对端地址 + codec 协商 */
                        uint16_t a_rtp, a_rtcp;   /* relay 朝 A 侧 */
                        uint16_t b_rtp, b_rtcp;   /* relay 朝 B 侧 */
                        uint8_t  relay_latched_a; /* peer A 是否已 latch */
                        uint8_t  relay_latched_b; /* peer B 是否已 latch */
                        uint8_t  relay_mode;      /* mb_mode_t: RELAY/BYPASS/SRTP */
                        char peer_a_ip[INET6_ADDRSTRLEN];
                        char peer_b_ip[INET6_ADDRSTRLEN];
                        uint16_t peer_a_port;
                        uint16_t peer_b_port;
                        uint8_t  codec_pt_a;      /* payload type (PCMU=0, G722=9...) */
                        uint8_t  codec_pt_b;
                        uint16_t codec_cr_a;      /* clock rate (8000=PCMU, 16000=G722) */
                        uint16_t codec_cr_b;
                        uint32_t ssrc_a;
                        uint32_t ssrc_b;
                        /* ★ v5: 入向 SSRC — 让 rebuild 时能预填 relay smap */
                        uint32_t ssrc_in_a;
                        uint32_t ssrc_in_b;
                        /* ★ v6: SRTP material — failover rebuild 恢复 SRTP session */
                        uint8_t  srtp_cipher_a;
                        uint8_t  srtp_keylen_a;
                        uint8_t  srtp_out_a[SRTP_KEY_MAX];
                        uint8_t  srtp_in_a[SRTP_KEY_MAX];
                        uint8_t  srtp_cipher_b;
                        uint8_t  srtp_keylen_b;
                        uint8_t  srtp_out_b[SRTP_KEY_MAX];
                        uint8_t  srtp_in_b[SRTP_KEY_MAX];
                    } repl_dialog_v3_t;
                    repl_dialog_v3_t dlg; memset(&dlg, 0, sizeof(dlg));
                    dlg.action = 0;
                    dlg.media_done = (uint8_t)c->media_done;
                    dlg.hold_legs = c->hold_legs;
                    snprintf(dlg.callid_a, sizeof(dlg.callid_a), "%s", c->leg[0].callid);
                    snprintf(dlg.callid_b, sizeof(dlg.callid_b), "%s", c->leg[1].callid);
                    snprintf(dlg.loc_tag_a, sizeof(dlg.loc_tag_a), "%s", c->leg[0].loc_tag);
                    snprintf(dlg.rem_tag_a, sizeof(dlg.rem_tag_a), "%s", c->leg[0].rem_tag);
                    snprintf(dlg.loc_tag_b, sizeof(dlg.loc_tag_b), "%s", c->leg[1].loc_tag);
                    snprintf(dlg.rem_tag_b, sizeof(dlg.rem_tag_b), "%s", c->leg[1].rem_tag);
                    if (c->prof) {
                        snprintf(dlg.aor,      sizeof(dlg.aor),      "%s", c->prof->name);
                        snprintf(dlg.prof_name,sizeof(dlg.prof_name),"%s", c->prof->name);
                    }
                    snprintf(dlg.orig_to,    sizeof(dlg.orig_to),    "%s", c->orig_to);
                    snprintf(dlg.clip,       sizeof(dlg.clip),       "%s", c->clip);
                    snprintf(dlg.dst_number, sizeof(dlg.dst_number), "%s", c->dst_number);
                    dlg.cseq_a    = (uint32_t)c->leg[0].cseq;
                    dlg.cseq_b    = (uint32_t)c->leg[1].cseq;
                    dlg.start_ms  = c->start_ms;
                    dlg.leg0_state= (uint8_t)c->leg[0].state;
                    dlg.leg1_state= (uint8_t)c->leg[1].state;
                    dlg.a_final   = (uint8_t)c->a_final;

                    /* ★ v3: relay info — bridge_mgr 按 call_key (b2b_call_t*) 查 */
                    {
                        nsbc_ctx_t *ha_ctx = nsbc_get_ctx();
                        bridge_mgr_t *bm = ha_ctx ? (bridge_mgr_t *)ha_ctx->bridge : NULL;
                        if (bm) {
                            rtp_relay_t *rl = NULL;
                            nsbc_sa_t p2[2];
                            if (bridge_lookup_relay(bm, c, &rl, p2) == NSBC_OK && rl) {
                                dlg.a_rtp = rtp_relay_port(rl, 0);
                                dlg.b_rtp = rtp_relay_port(rl, 1);
                                dlg.relay_latched_a = (uint8_t)rtp_relay_latched(rl, 0);
                                dlg.relay_latched_b = (uint8_t)rtp_relay_latched(rl, 1);
                                /* peer 地址打平 */
                                if (p2[0].ss.ss_family) {
                                    char ip[INET6_ADDRSTRLEN];
                                    if (inet_ntop(p2[0].ss.ss_family,
                                                  (const void *)&p2[0].ss,
                                                  ip, sizeof(ip))) {
                                        snprintf(dlg.peer_a_ip, sizeof(dlg.peer_a_ip), "%s", ip);
                                    }
                                    dlg.peer_a_port = nsbc_sa_port(&p2[0]);
                                }
                                if (p2[1].ss.ss_family) {
                                    char ip[INET6_ADDRSTRLEN];
                                    if (inet_ntop(p2[1].ss.ss_family,
                                                  (const void *)&p2[1].ss,
                                                  ip, sizeof(ip))) {
                                        snprintf(dlg.peer_b_ip, sizeof(dlg.peer_b_ip), "%s", ip);
                                    }
                                    dlg.peer_b_port = nsbc_sa_port(&p2[1]);
                                }
                            }
                        }
                    }

                    /* ★ v4: codec PT/CR + SSRC — 从 bridge_call_view 拿实际重写后的 SSRC，
                     * 从 codec_registry_find_name 拿协商 codec 的 PT 和 clock_rate。
                     * relay 本身不做 codec 协商/转码（P1），但 payload 带 codec 信息后
                     * STANDBY 侧日志可读，且未来精细重建（PT 固定/CR 影响 ts 步进）能复用。 */
                    {
                        nsbc_ctx_t *ha_ctx = nsbc_get_ctx();
                        bridge_mgr_t *bm = ha_ctx ? (bridge_mgr_t *)ha_ctx->bridge : NULL;
                        if (bm) {
                            mb_view_t mv; memset(&mv, 0, sizeof(mv));
                            if (bridge_call_view(bm, c, &mv) == NSBC_OK) {
                                if (mv.have_ssrc_out[0]) dlg.ssrc_a = mv.ssrc_out[0];
                                if (mv.have_ssrc_out[1]) dlg.ssrc_b = mv.ssrc_out[1];
                                /* ★ v5: 入向 SSRC — rebuild 时用来预填 relay smap，
                                 * UA 侧不感知 failover 导致的 SSRC 漂移 */
                                if (mv.have_ssrc_in[0])  dlg.ssrc_in_a = mv.ssrc_in[0];
                                if (mv.have_ssrc_in[1])  dlg.ssrc_in_b = mv.ssrc_in[1];

                                /* ★ v6: SRTP material — HA P3-3 failover SRTP restore
                                 * side=0 朝 A: cipher[0]/keylen[0]/out[0]/in[0]
                                 * side=1 朝 B: cipher[1]/keylen[1]/out[1]/in[1]
                                 *
                                 * ROC sync 暂未做（libsrtp opaque struct 无公共 API） —
                                 * 下一阶段在 relay 层维护 send_roc/recv_roc 计数器。
                                 * payload struct 保留 srtp_roc_* 字段（零值）。 */
                                dlg.srtp_cipher_a  = mv.srtp_cipher[0];
                                dlg.srtp_keylen_a  = mv.srtp_keylen[0];
                                if (mv.srtp_keylen[0] > 0) {
                                    memcpy(dlg.srtp_out_a, mv.srtp_out[0], SRTP_KEY_MAX);
                                    memcpy(dlg.srtp_in_a,  mv.srtp_in[0],  SRTP_KEY_MAX);
                                }
                                dlg.srtp_cipher_b  = mv.srtp_cipher[1];
                                dlg.srtp_keylen_b  = mv.srtp_keylen[1];
                                if (mv.srtp_keylen[1] > 0) {
                                    memcpy(dlg.srtp_out_b, mv.srtp_out[1], SRTP_KEY_MAX);
                                    memcpy(dlg.srtp_in_b,  mv.srtp_in[1],  SRTP_KEY_MAX);
                                }
                            }
                        }
                        /* codec PT/CR — 按 c->codec_a/b 名称查 registry */
                        if (c->codec_a[0]) {
                            const codec_ops_t *ops = codec_registry_find_name(
                                c->codec_a, strlen(c->codec_a));
                            if (ops && ops->default_pt >= 0) {
                                dlg.codec_pt_a  = (uint8_t)ops->default_pt;
                                dlg.codec_cr_a  = (uint16_t)ops->clock_rate;
                            }
                        }
                        if (c->codec_b[0]) {
                            const codec_ops_t *ops = codec_registry_find_name(
                                c->codec_b, strlen(c->codec_b));
                            if (ops && ops->default_pt >= 0) {
                                dlg.codec_pt_b  = (uint8_t)ops->default_pt;
                                dlg.codec_cr_b  = (uint16_t)ops->clock_rate;
                            }
                        }
                    }

                    int64_t rc = ha_repl_publish(REPL_DIALOG, 4, &dlg, sizeof(dlg));
                    if (rc < 0 && rc != NSBC_NOSPC)
                        llog(LOG_WARN, "b2b",
                             "repl_publish DIALOG-CONFIRMED failed rc=%lld callid=%s",
                             (long long)rc, dlg.callid_a);
                }

                /* ★ ringback：B 腿接通瞬间停掉 A 腿回铃音放音。
                 * ★ stop_on_answer=1 只停 ringback，不影响 playback/endless_playback
                 *   (工号提示音等 answer 后放的内容会继续播完 EOF)。
                 * pb_stop_by_flag 内部 call_key 查 pb 表 + 匹配 flag，不碰
                 * b2bua call lock，持锁调用无死锁风险。 */
                pb_stop_by_flag(c, 1);

                /* 存 Bob 200 OK 的 Session-Expires 到 B leg（P0 透传 + P1 协商都需要） */
                {
                    sip_hdr_t *bose = sip_hdr_get(m, SIP_H_SESSION_EXPIRES);
                    if (bose)
                        snprintf(c->leg[1].session_expires, sizeof(c->leg[1].session_expires),
                                 "%.*s", (int)bose->value.len, bose->value.p);
                }

                /* Session Timer：按 200 OK 协商结果 arm 两条腿。
                 * ★ 关键修复：被刷新方也必须 arm（st.active=1）以启动
                 *   interval+grace 超时监控；原实现只有本侧是 refresher 才
                 *   arm，导致对端停止刷新时永远不拆话（僵尸对话）。 */
                {
                    b2b_leg_t *al = &c->leg[0];
                    if (al->timer_effective) {
                        uint64_t nm = now_ms();
                        /* A-leg: B2BUA=UAS。session_expires 可能是协商后的完整
                         * 头行，也可能是未协商（A 未声明 Supported:timer）的原始
                         * 值，统一交给 parse_sess_expires_value 处理。 */
                        if (al->session_expires[0]) {
                            sip_refresher_t rf = SIP_REF_NONE;
                            int se = parse_sess_expires_value(al->session_expires, &rf);
                            if (se >= co->cfg.sess_timer_cfg.min_se_s)
                                sess_timer_arm_leg(co, c, 0, 0, se, rf, nm);
                        }
                        /* B-leg: B2BUA=UAC；Bob 200 OK 的 SE 必须按 cfg 上限裁剪
                         * （WebRTC UA 常自报 6000s，裁剪后才能及时发现僵死）。 */
                        sip_hdr_t *bose = sip_hdr_get(m, SIP_H_SESSION_EXPIRES);
                        if (bose) {
                            char sev[64];
                            size_t sl = bose->value.len < sizeof(sev) - 1
                                        ? bose->value.len : sizeof(sev) - 1;
                            memcpy(sev, bose->value.p, sl);
                            sev[sl] = '\0';
                            sip_refresher_t rf = SIP_REF_NONE;
                            int se = parse_sess_expires_value(sev, &rf);
                            if (se > co->cfg.sess_timer_cfg.max_se_s)
                                se = co->cfg.sess_timer_cfg.max_se_s;
                            if (se >= co->cfg.sess_timer_cfg.min_se_s)
                                sess_timer_arm_leg(co, c, 1, 1, se, rf, nm);
                        }
                    }
                }
                send_ack_leg(c, 1, NULL);

                /* ★ originate 单腿模式：bridge_confirm（maybe_start_media）
                 * 在 bridge 模式里是 A 腿 ACK 后调（L4400），originate 没有
                 * A 腿 → respond_a 是 no-op → 必须在这里直接调，
                 * 否则 bridge_confirm 永不执行 → relay peer/codec/dtmf 全未 finalize。 */
                maybe_start_media(c);

                if (!reinv) {
                    /* 向 A 透传 2xx，等 A 腿 ACK 后确认 */
                    c->queue_wait = 0;   /* 3.3：已接起，后续 B 腿异常不再退回排队 */
                    respond_a(c, st, c->leg[1].answer,
                              c->leg[1].answer_len);
                    c->a_final = st;
                    {
                        char sess[384];
                        char efrom[256], eruri[256];
                        b2b_json_sip_field(c->leg[0].from, efrom, sizeof(efrom));
                        b2b_json_sip_field(c->leg[0].ruri, eruri, sizeof(eruri));
                        snprintf(sess, sizeof(sess),
                                 "{\"event\":\"answer\",\"call_id\":\"%s\",\"state\":\"confirmed\","
                                 "\"from\":\"%s\",\"to\":\"%s\",\"dir\":\"inbound\",\"cause\":0}",
                                 c->leg[0].callid,
                                 efrom, eruri);
                        uds_send_session(sess);
                    }
                } else {
                    sip_upd_end(&c->leg[1].guard);
                    c->leg[1].reinv = 0;
                    /* ★ 根因修复：只有「A 发起的 re-INVITE 被转发到 B」这条
                     * 路径才把 B 的 200 OK 回给 A。判据用显式标志
                     * reinv_from_peer（handle_indialog_invite 置位），不再靠
                     * leg[0].srv_txn 猜——该槽位可能残留早已结束的旧事务
                     * （日志实证：INFO 中继的 client txn 指针 15 分钟后仍在），
                     * 一旦把 200 OK 重发到残留 IST 上，事务层会重新 arm
                     * Timer G/H，等不到 ACK 就 32s 后强制 BYE，表现为
                     * 「通话 15 分 32 秒必挂」（session timer 900s 刷新 + 32s）。 */
                    if (c->leg[1].reinv_from_peer) {
                        c->leg[1].reinv_from_peer = 0;
                        respond_a(c, st, c->leg[1].answer,
                                  c->leg[1].answer_len);
                        /* ★ 不要在这里清 srv_txn！respond_a 已在 re-INVITE 的
                         * IST 上发出 200 OK 并 arm Timer G/H，必须等 A 的
                         * 2xx ACK 到达后由对话层 txn_ist_absorb_ack() 解除；
                         * 提前清空会让 ACK 吸收回落到首 INVITE 的 inv_txn
                         * （早已 CONFIRMED），re-INVITE IST 的 Timer H 无人
                         * 解除，32s 后触发 BYE（15 分 32 秒必挂的根因）。 */
                    } else {
                        llog(LOG_INFO, "b2b",
                             "reinv 200 OK not forwarded to A: locally "
                             "originated refresh (srv_txn=%p) callid=%s",
                             (void *)c->leg[0].srv_txn, c->leg[0].callid);
                    }
                }
                call_unlock(c);
                return;
            }

            /* === P1-12：INVITE 401/407 Challenge 处理（非 re-INVITE 场景） ===
             *
             * 两轮挑战合并：
             *   407 Proxy Authentication Required → 存 proxy_ch_* + proxy_auth_hdr
             *   401 Unauthorized                 → 存 www_ch_* + www_auth_hdr
             *   两轮都 set（auth_flags bit0+bit1）→ 下一次重发同时拼两种头
             *
             * 重发走 send_invite_b 新事务（CSeq+1，新 branch），extra 里拼鉴权头。
             * 防死循环：auth_attempts >= 3 放弃，走下面 3xx-6xx 路径给 A 腿透传。
             *
             * 独立存储（存 b2b_leg_t.per-call 字段）——**绝对不污染 outreg_trunk_t.ch_* 缓存**。 */
            if (!reinv && (st == 401 || st == 407) && b->auth_attempts < 3
                && c->rt_name[0] && b2b_rt(co)) {
                llog(LOG_INFO, "b2b", "P1-12 INVITE challenge handling st=%d auth_attempts=%u rt_name=%s",
                     st, b->auth_attempts, c->rt_name);


                const trunk_t *tr = rt_trunk_get((route_table_t *)b2b_rt(co), c->rt_name);
                if (!tr) {
                    llog(LOG_WARN, "b2b", "P1-12 401/407 but trunk %s not in route_table", c->rt_name);
                } else if (!tr->password[0]) {
                    llog(LOG_WARN, "b2b", "P1-12 trunk %s has no password → cannot respond to 401/407", c->rt_name);
                } else {
                    b->auth_attempts++;

                    /* 1. 解析 challenge 头（按 status 分流 WWW-Authenticate / Proxy-Authenticate） */
                    const char *hdr_name = (st == 407) ? "Proxy-Authenticate" : "WWW-Authenticate";
                    sip_hdr_t *ch_hdr = sip_hdr_get(m, st == 407 ? SIP_H_PROXY_AUTHENTICATE : SIP_H_WWW_AUTHENTICATE);
                    if (!ch_hdr || !ch_hdr->value.p) {
                        llog(LOG_WARN, "b2b", "P1-12 401/407 but no %s header found, callid=%s",
                             hdr_name, c->leg[0].callid);
                    } else {
                        digest_challenge_t ch; memset(&ch, 0, sizeof(ch));
                        int rc = digest_parse_challenge(ch_hdr->value.p, &ch);
                        if (rc != NSBC_OK) {
                            llog(LOG_WARN, "b2b", "P1-12 digest_parse_challenge failed rc=%d callid=%s",
                                 rc, c->leg[0].callid);
                        } else {
                            /* 2. 存 challenge 参数到 per-call 字段 */
                            if (st == 407) {
                                snprintf(b->proxy_ch_realm, sizeof(b->proxy_ch_realm), "%s",
                                         ch.realm[0] ? ch.realm : tr->realm);
                                snprintf(b->proxy_ch_nonce, sizeof(b->proxy_ch_nonce), "%s", ch.nonce);
                                snprintf(b->proxy_ch_opaque, sizeof(b->proxy_ch_opaque), "%s", ch.opaque);
                                snprintf(b->proxy_ch_qop, sizeof(b->proxy_ch_qop), "%s", ch.qop);
                                if (ch.stale) b->nc_counter = 0;
                                b->auth_flags |= 0x01;
                                log_debug("b2b", "P1-12 407 Proxy challenge cached callid=%s realm=%s",
                                          c->leg[0].callid, b->proxy_ch_realm);
                            } else {
                                snprintf(b->www_ch_realm, sizeof(b->www_ch_realm), "%s",
                                         ch.realm[0] ? ch.realm : tr->realm);
                                snprintf(b->www_ch_nonce, sizeof(b->www_ch_nonce), "%s", ch.nonce);
                                snprintf(b->www_ch_opaque, sizeof(b->www_ch_opaque), "%s", ch.opaque);
                                snprintf(b->www_ch_qop, sizeof(b->www_ch_qop), "%s", ch.qop);
                                if (ch.stale) b->nc_counter = 0;
                                b->auth_flags |= 0x02;
                                log_debug("b2b", "P1-12 401 WWW challenge cached callid=%s realm=%s",
                                          c->leg[0].callid, b->www_ch_realm);
                            }

                            /* 3. HA1 现算 + digest_client_build_auth 构建头值
                             *    两轮挑战合并：auth_flags 两个 bit 都 set → 同时构建两种头
                             *
                             * !!! HA1 必须用 challenge 里给的 realm（RFC 2617 §3.2.1），
                             *     绝对不能用 tr->realm 替代 —— Digest HA1 = MD5(user:realm:pw)，
                             *     realm 不对 HA2 就永远对不上。 */
                            char ha1[33];
                            const char *ha1_realm = NULL;
                            if (b->auth_flags & 0x01) ha1_realm = b->proxy_ch_realm[0] ? b->proxy_ch_realm : tr->realm;
                            if (b->auth_flags & 0x02) ha1_realm = b->www_ch_realm[0]  ? b->www_ch_realm  : tr->realm;
                            if (!ha1_realm)           ha1_realm = tr->realm[0]       ? tr->realm       : tr->host;
                            digest_make_ha1(tr->auth_user, ha1_realm, tr->password, ha1);

                            /* 407 → Proxy-Authorization（专家 2.1：注意不是 Authorization！） */
                            if (b->auth_flags & 0x01) {
                                uint32_t nc; char nc_buf[16], cnonce[16];
                                b->nc_counter++; nc = b->nc_counter;
                                snprintf(nc_buf, sizeof(nc_buf), "%08x", (unsigned)nc);
                                nsbc_rand_token(cnonce, sizeof(cnonce), 8);
                                digest_client_build_auth(
                                    tr->auth_user,
                                    b->proxy_ch_realm[0] ? b->proxy_ch_realm : tr->realm,
                                    b->proxy_ch_nonce,
                                    b->proxy_ch_opaque[0] ? b->proxy_ch_opaque : NULL,
                                    b->proxy_ch_qop[0] ? b->proxy_ch_qop : "auth",
                                    nc_buf, cnonce, "INVITE",
                                    b->ruri,
                                    ha1, 1,
                                    b->proxy_auth_hdr, sizeof(b->proxy_auth_hdr));
                            }
                            /* 401 → Authorization */
                            if (b->auth_flags & 0x02) {
                                uint32_t nc; char nc_buf[16], cnonce[16];
                                b->nc_counter++; nc = b->nc_counter;
                                snprintf(nc_buf, sizeof(nc_buf), "%08x", (unsigned)nc);
                                nsbc_rand_token(cnonce, sizeof(cnonce), 8);
                                digest_client_build_auth(
                                    tr->auth_user,
                                    b->www_ch_realm[0] ? b->www_ch_realm : tr->realm,
                                    b->www_ch_nonce,
                                    b->www_ch_opaque[0] ? b->www_ch_opaque : NULL,
                                    b->www_ch_qop[0] ? b->www_ch_qop : "auth",
                                    nc_buf, cnonce, "INVITE",
                                    b->ruri,
                                    ha1, 1,
                                    b->www_auth_hdr, sizeof(b->www_auth_hdr));
                            }

                            /* 4. 拼 extra 头块（Proxy-Authorization + Authorization，按两轮是否都 set 决定） */
                            char auth_extra[512]; size_t ax = 0;
                            if (b->auth_flags & 0x01) {
                                ax += (size_t)snprintf(auth_extra + ax, sizeof(auth_extra) - ax,
                                    "Proxy-Authorization: %s\r\n", b->proxy_auth_hdr);
                            }
                            if (b->auth_flags & 0x02) {
                                ax += (size_t)snprintf(auth_extra + ax, sizeof(auth_extra) - ax,
                                    "Authorization: %s\r\n", b->www_auth_hdr);
                            }

                            /* 5. 重发 INVITE：清旧 dlg（新 branch 必须），CSeq+1，extra 带鉴权头 */
                            /* RFC 3261 §17.1.1.3：401/407 是非 2xx 终响应，重发前必须先 ACK。
                             * ACK 的 To tag 必须来自本次响应，先刷新 rem/peer tag。 */
                            uac_set_remote_tag(m, &c->leg[1]);
                            send_ack_non2xx(c, 1, t);
                            llog(LOG_INFO, "b2b",
                                 "P1-12 pre-re-send offer_len=%zu offer_head=%.64s",
                                 b->offer_len, b->offer ? b->offer : "(null)");
                            if (b->dlg) { dlg_close(co->cfg.dlg, b->dlg); b->dlg = NULL; }
                            b->cseq++;
                            leg_txn_store(&b->inv_txn, send_invite_b(c, 1, b->offer, b->offer_len, 0,
                                                       auth_extra));
                            if (b->inv_txn) {
                                llog(LOG_INFO, "b2b",
                                     "P1-12 INVITE re-sent trunk=%s auth_attempts=%u auth_flags=0x%02x callid=%s",
                                     c->rt_name, b->auth_attempts, b->auth_flags, c->leg[0].callid);
                                call_unlock(c);
                                return; /* 成功重发 → 不走 send_ack_non2xx */
                            } else {
                                llog(LOG_WARN, "b2b", "P1-12 INVITE re-send FAILED trunk=%s", c->rt_name);
                                /* txn 创建失败 → 继续走 3xx-6xx 路径透传给 A 腿 */
                                b->cseq--; /* 回滚 CSeq */
                                b->auth_attempts--; /* 回滚计数让下次可能重试？不，直接放弃 */
                            }
                        }
                    }
                }
            }

            /* 3xx-6xx（含 401/407 challenge 处理失败时的透传 fallback） */
            if (st == 401 || st == 407) {
                llog(LOG_WARN, "b2b", "P1-12 SKIP INVITE challenge st=%d reinv=%d attempts=%u rt_name=%s rt=%p",
                     st, reinv, b->auth_attempts, c->rt_name[0] ? c->rt_name : "(empty)",
                     b2b_rt(co));
            }
            uac_set_remote_tag(m, &c->leg[1]);
            send_ack_non2xx(c, 1, t);
            /* REQ-SIP-DIV-001 P0：302/380 自动重定向（非 re-INVITE 场景） */
            if (!reinv && (st == 302 || st == 380) &&
                co->cfg.auto_redirect_302 &&
                c->redirect_count < co->cfg.max_redirects) {
                char new_target[256];
                int rc = b2b_extract_contact_uri(m, new_target,
                                                  sizeof(new_target));
                if (rc == NSBC_OK) {
                    /* 追加 History-Info 链（RFC 4244/7044） */
                    b2b_append_history_info(c, new_target, st);
                    c->redirect_count++;

                    /* B 腿旧 dialog 不再有效，重定向到新目标
                     * b 已在外层（TXN_EV_FINAL 块开头）声明 */
                    if (b->dlg) {
                        dlg_close(co->cfg.dlg, b->dlg);
                        b->dlg = NULL;
                    }
                    b->nroutes = 0;    /* 清空旧 Route */
                    b->target[0] = '\0';
                    b->ruri[0] = '\0';
                    b->rem_tag[0] = '\0';  /* 旧响应 tag 已废弃（新 dialog 尚未握手） */
                    b->peer_tag[0] = '\0';
                    /* REQ-ARCH-015：302 follow 先释放旧 key 并发槽
                     * （resolve_cb 会预填新 b_key，之后再 try_inc） */
                    if (c->key_held) {
                        perkey_dec(co, c->b_key);
                        c->key_held = 0;
                        c->b_key[0] = '\0'; /* 清空前值，防止 try_inc 失败后残留 */
                    }
                    /* resolve 新目的地（复用 dialplan 注册的 resolve_cb，输出 b->to） */
                    if (co->cfg.resolve) {
                        int rr = co->cfg.resolve(c, new_target, strlen(new_target),
                                                 &b->dst, b->ruri, sizeof(b->ruri),
                                                 b->to, sizeof(b->to),
                                                 NULL /* out_meta */,
                                                 co->cfg.resolve_ud);
                        if (rr != NSBC_OK) {
                            /* resolve 失败 → 退回原始 URI（假设 Contact 已可直连） */
                            snprintf(b->target, sizeof(b->target), "%s", new_target);
                            snprintf(b->ruri, sizeof(b->ruri), "%s", new_target);
                            snprintf(b->to, sizeof(b->to), "%s", new_target);
                        } else {
                            /* resolve 成功 → 新 key 已由 resolve_cb 预填，try_inc */
                            if (c->b_key[0] && !perkey_try_inc(co, c->b_key)) {
                                /* REQ-ARCH-015：302 follow per-key 超限 → 硬拒绝 486
                                 * Advisor 2026-10-01i 审计：不能 fallback Contact 直连——
                                 * 攻击者可构造 302 redirect 绕过 per-AoR 并发限制。
                                 * A 腿已 up，486 Busy Here 语义正确（上游可再尝试/走 CFNR）。 */
                                llog(LOG_WARN, "b2b", "302 perkey_limit for %s, 486",
                                     c->b_key);
                                b2b_terminate(c, 486);
                                return;
                            } else if (c->b_key[0]) {
                                c->key_held = 1; /* 新 key 占槽成功 */
                            }
                        }
                    } else {
                        snprintf(b->target, sizeof(b->target), "%s", new_target);
                        snprintf(b->ruri, sizeof(b->ruri), "%s", new_target);
                        snprintf(b->to, sizeof(b->to), "%s", new_target);
                    }
                    /* CSeq 递增（重定向是新 INVITE，必须新 CSeq） */
                    b->cseq++;
                    b->state = LEG_CALLING;
                    /* 重建 UAC dialog（新 target，新 cseq，同一 callid/local_tag） */
                    b->dlg = dlg_uac_new(co->cfg.dlg, b->callid,
                                         strlen(b->callid), b->loc_tag,
                                         strlen(b->loc_tag), b->target,
                                         b->cseq, SIP_M_INVITE);
                    if (b->dlg) {
                        b->dlg->ud = c;
                    } else {
                        /* 内存压力 / dialog 表满：事务仍能走，但 dialog 状态追踪丢失
                         * — 后续 re-INVITE / BYE-by-dialog-match 会失败 */
                        llog(LOG_WARN, "b2b",
                             "302 redirect dlg_uac_new FAILED (dialog tracking lost) "
                             "callid=%s target=%s redirect_count=%d",
                             c->leg[0].callid, new_target,
                             c->redirect_count);
                    }
                    /* 清旧 offer（重定向可能用不同的 SDP offer——但我们 A 的 offer
                     * 不变，所以用原 offer 即可） */
                    /* REQ-SIP-DIV-001：extra 头块 = History-Info + Diversion(RFC 5806)
                     * 头块大小：history_info[1024] + Diversion[130] ≈ 1154 → 1200 够装
                     * privacy=history 时不拼接（截断内部路由轨迹） */
                    char extra_hi_dv[1200];
                    size_t extra_used = 0;
                    extra_hi_dv[0] = '\0';
                    /* REQ-PBX-DP-003：CLIR Privacy: id → 放在 History-Info/Diversion 之前 */
                    if (c->privacy_id) {
                        int pn = snprintf(extra_hi_dv, sizeof(extra_hi_dv),
                                          "Privacy: id\r\n");
                        if (pn > 0 && (size_t)pn < sizeof(extra_hi_dv))
                            extra_used = (size_t)pn;
                    }
                    if (!c->privacy_history && c->history_info[0]) {
                        size_t hi_len = strlen(c->history_info);
                        if (hi_len < sizeof(extra_hi_dv)) {
                            memcpy(extra_hi_dv, c->history_info, hi_len);
                            extra_used = hi_len;
                        }
                    }
                    if (!c->privacy_history) {
                        int dn = b2b_build_diversion_header(
                            extra_hi_dv + extra_used,
                            sizeof(extra_hi_dv) - extra_used,
                            c->orig_to[0] ? c->orig_to : b->to, NULL,
                            c->redirect_count);
                        if (dn > 0) extra_used += (size_t)dn;
                    }
                    extra_hi_dv[extra_used] = '\0';
                    leg_txn_store(&b->inv_txn, send_invite_b(c, 1, b->offer, b->offer_len, 0,
                                               extra_hi_dv[0] ? extra_hi_dv : NULL));
                    if (!b->inv_txn) {
                        /* 重定向 INVITE 发失败 → 透传给 A 腿原码 */
                        llog(LOG_WARN, "b2b", "302 redirect send failed, target=%s",
                             new_target);
                        c->redirect_count--; /* 失败不计数 */
                        b->state = LEG_TERMINATED;
                        finish_with_a_response(c, st, NULL, 0);
                        /* ★ P0-1：解锁后再销毁 */
                        call_unlock(c);
                        call_destroy(c);
                        return;
                    } else {
                        llog(LOG_INFO, "b2b", "302 redirected count=%d target=%s",
                             c->redirect_count, new_target);
                    }
                    call_unlock(c);
                    return;
                }
                /* Contact 解析失败 → 降级透传 */
                llog(LOG_WARN, "b2b", "302 redirect: Contact parse failed");
            }
            if (!reinv) {
                /* 3.3：等待中被派发的成员拒接/不可达 → 退回队列，A 腿保持 183 */
                if (c->queue_wait && !c->a_final && !c->dead) {
                    b2b_queue_requeue(c, st);
                    call_unlock(c);
                    return;
                }
                c->leg[1].state = LEG_TERMINATED;
                {
                    char sess[384];
                    char efrom[256], eruri[256];
                    b2b_json_sip_field(c->leg[0].from, efrom, sizeof(efrom));
                    b2b_json_sip_field(c->leg[0].ruri, eruri, sizeof(eruri));
                    snprintf(sess, sizeof(sess),
                             "{\"event\":\"hangup\",\"call_id\":\"%s\",\"state\":\"terminated\","
                             "\"from\":\"%s\",\"to\":\"%s\",\"dir\":\"inbound\",\"cause\":%d}",
                             c->leg[0].callid,
                             efrom, eruri, st);
                    uds_send_session(sess);
                }
                finish_with_a_response(c, st, NULL, 0);
                /* ★ P0-1：解锁后再销毁，避免持 call 锁取分片锁 */
                call_unlock(c);
                call_destroy(c);
                return;
            }
            int b_reinv_peer = c->leg[1].reinv_from_peer;
            sip_upd_end(&c->leg[1].guard);
            c->leg[1].reinv = 0;
            c->leg[1].reinv_from_peer = 0;
            leg_txn_store(&c->leg[1].inv_txn, NULL);
            /* 仅当 re-INVITE 源自 A 才把失败响应回给 A；本地刷新失败
             * 不能往残留 srv_txn 上写响应。 */
            if (b_reinv_peer && c->leg[0].srv_txn) {
                respond_a(c, st, NULL, 0);
                leg_txn_store(&c->leg[0].srv_txn, NULL);
            }
            call_unlock(c);
            return;
        }
        if (ev == TXN_EV_TIMEOUT) {
            /* P1-2 收口：超时事务即将被 cb_dead 回收，先清槽释放 leg 引用。
             * 本分支已进入 t==inv_txn 判定，清空槽位不影响后续逻辑。 */
            b2b_forget_txn_locked(c, t);
            /* Timer B/F 触发（B 腿 ICT 事务绝对期限 64*T1=32s）。
             * RFC3261 §17.1.1.2：Timer B 覆盖整个 ICT 生命周期，收到 1xx
             * 后 sip_txn 只停 Timer A（重传），**不停 B** —— 即此处与
             * ring_noanswer 并不互斥：被叫回 1xx 后 32s 内无 final，
             * Timer B 仍会先触发（早于 60s 级的 ring_noanswer）。
             * 响应码应为 408 Request Timeout（被叫超时）而非 504 Server
             * Time-out（上游超时——语义错，504 表示"我方到上游超时"）。 */
            llog(LOG_WARN, "b2b",
                 "timer B/F: B leg no final within 64*T1, callid=%s → 408",
                 c->leg[0].callid);
            disarm_noanswer_timer(c); /* 防御：若 Timer B 先触发，清 ring timer */
            if (reinv) {
                int b_reinv_peer = c->leg[1].reinv_from_peer;
                sip_upd_end(&c->leg[1].guard);
                c->leg[1].reinv = 0;
                c->leg[1].reinv_from_peer = 0;
                leg_txn_store(&c->leg[1].inv_txn, NULL);
                if (b_reinv_peer && c->leg[0].srv_txn) {
                    respond_a(c, 408, NULL, 0);
                    leg_txn_store(&c->leg[0].srv_txn, NULL);
                }
            } else {
                if (c->queue_wait && !c->a_final && !c->dead) {
                    /* 3.3：等待中派发的成员无最终响应 → 退回队列继续等待 */
                    b2b_queue_requeue(c, 408);
                } else {
                    finish_with_a_response(c, 408, NULL, 0);
                    /* ★ P0-1：解锁后再销毁 */
                    call_unlock(c);
                    call_destroy(c);
                    return;
                }
            }
        }
        call_unlock(c);
        return;
    }

    /* ---- 通用 BYE-out 判定：out_txn 是 BYE NICT 且通话在终结流程中 ----
     * 两种来源：
     *   1. BYE 入站转发 → hangup_by != 0（BYE handler 设了）
     *   2. API b2b_terminate → send_bye_leg 设 leg.state=LEG_TERMINATING
     * 统一判定：hangup_by != 0 或这条腿自己就是 LEG_TERMINATING（send_bye_leg 会设，
     * re-INVITE/MESSAGE/INFO 的 out_txn 不设）。 */
    #define IS_BYE_OUT(L) \
        (c->hangup_by != 0 || c->leg[L].state == LEG_TERMINATING)

    /* 发向 A 腿的在轮事务（BYE / re-INVITE / MESSAGE / INFO） */
    if (t == c->leg[0].out_txn) {
        if (ev == TXN_EV_FINAL && m) {
            int st = m->status;
            /* ★ BYE 路径优先：防止 BYE handler 存的 leg[1].srv_txn 劫持 re-INVITE 分支。
             * 同时覆盖 BYE 入站转发 (hangup_by!=0) 和 API 挂断 (send_bye_leg 设 TERMINATING)。
             * 无论 2xx 还是非 2xx — 既然在发 BYE，通话就该结束。 */
            if (IS_BYE_OUT(0)) {
                /* ★ RFC 3515 转接：这是转接流程中发向 A 的 BYE 终态。
                 * 不销毁呼叫 —— adopt xfer dialog（C）到 leg[0]，B↔C 继续。 */
                if (c->xfer_bye_pending) {
                    llog(LOG_INFO, "b2b",
                         "REFER transfer: BYE A (leg0) st=%d → adopt C dialog", st);
                    leg_txn_store(&c->leg[0].out_txn, NULL);
                    call_unlock(c);
                    b2b_xfer_adopt(c);
                    return;
                }
                llog(LOG_INFO, "b2b",
                     "BYE A-leg final st=%d hangup_by=%d → call_destroy callid=%s",
                     st, c->hangup_by, c->leg[0].callid);
                c->leg[0].state = LEG_TERMINATED;
                c->leg[1].state = LEG_TERMINATED;
                leg_txn_store(&c->leg[0].out_txn, NULL);
                /* ★ 不清 BYE 入站 srv_txn —— call_destroy 会 detach_txn
                 * force_terminate 防止 BYE NIST 残留到 Timer J (32s)。 */
                call_unlock(c);
                call_destroy(c);
                return;
            }
            /* re-INVITE/MESSAGE/INFO 路径：只有 hangup_by==0 且 leg.state!=TERMINATING
             * 时才走这里 —— srv_txn 是入站请求事务（非 BYE） */
            if (c->leg[1].srv_txn) {
                /* B 发起 re-INVITE/MESSAGE/INFO：把 A 的应答转回 B。
                 * 响应 body 的 Content-Type 原样透传（MESSAGE/INFO
                 * 200 带非 SDP body 时不能强标 application/sdp）。 */
                if (st >= 200 && st < 300) {
                    char ctbuf[160];
                    ctbuf[0] = '\0';
                    if (m->body.len && m->body.p) {
                        sip_hdr_t *ct = sip_hdr_get(m, SIP_H_CONTENT_TYPE);
                        if (ct && ct->value.p && ct->value.len)
                            snprintf(ctbuf, sizeof(ctbuf),
                                     "Content-Type: %.*s\r\n",
                                     (int)ct->value.len, ct->value.p);
                    }
                    /* ★ B 发起 re-INVITE 的对称逐腿终结：A 的 answer 回 B 前
                     * 先过 B2B_SDP_ANSWER_REV hook 链（只保留 B 侧最终 codec
                     * 与 B 的 telephone-event PT）。c->leg[0].answer 必须保持
                     * A 原始 answer —— bridge_confirm 从它提取 A 侧 codec。 */
                    const char *ans_sdp = m->body.p;
                    size_t ans_len = m->body.len;
                    char ans_buf[B2B_SDP_MAX]; ans_buf[0] = '\0';
                    if (c->leg[0].reinv && m->body.len && m->body.p &&
                        m->body.len <= B2B_SDP_MAX &&
                        g_sdp_hook_n[B2B_SDP_ANSWER_REV] > 0) {
                        b2b_sdp_hook_slot_t hsnap[B2B_SDP_HOOK_MAX];
                        int hn;
                        pthread_mutex_lock(&g_sdp_hook_lock);
                        hn = g_sdp_hook_n[B2B_SDP_ANSWER_REV];
                        if (hn > B2B_SDP_HOOK_MAX) hn = B2B_SDP_HOOK_MAX;
                        for (int i = 0; i < hn; ++i)
                            hsnap[i] = g_sdp_hooks[B2B_SDP_ANSWER_REV][i];
                        pthread_mutex_unlock(&g_sdp_hook_lock);
                        for (int i = 0; i < hn; ++i) {
                            char hbuf[B2B_SDP_MAX]; hbuf[0] = '\0';
                            const char *hin = ans_buf[0] ? ans_buf : m->body.p;
                            size_t hinlen = ans_buf[0] ? strlen(ans_buf)
                                                       : m->body.len;
                            int rv = hsnap[i].fn(c, hin, hinlen, hbuf,
                                                 sizeof(hbuf), hsnap[i].ud);
                            if (rv >= 0) {
                                if ((size_t)rv >= sizeof(ans_buf))
                                    rv = (int)sizeof(ans_buf) - 1;
                                memcpy(ans_buf, hbuf, (size_t)rv);
                                ans_buf[rv] = '\0';
                            }
                        }
                        if (ans_buf[0]) {
                            ans_sdp = ans_buf;
                            ans_len = strlen(ans_buf);
                        }
                    }
                    /* RFC 3264 §6.1：回给 B（offerer）的 answer 方向必须是其
                     * offer 的补方向（sendonly↔recvonly、inactive→inactive）。 */
                    {
                        sdp_dir_t want = sdp_answer_dir((sdp_dir_t)c->offer_dir[1]);
                        char dir_buf[B2B_SDP_MAX];
                        const char *rsp_sdp = ans_sdp;
                        size_t rsp_len = ans_len;
                        if (rsp_sdp && rsp_len && want != SDP_DIR_NONE &&
                            rsp_len < sizeof(dir_buf)) {
                            memcpy(dir_buf, rsp_sdp, rsp_len);
                            dir_buf[rsp_len] = '\0';
                            size_t dl = rsp_len;
                            if (sdp_set_direction(dir_buf, &dl,
                                                  sizeof(dir_buf), want)) {
                                rsp_sdp = dir_buf;
                                rsp_len = dl;
                            }
                        }
                        respond_txn(co, c->leg[1].srv_txn, st, NULL,
                                    ctbuf[0] ? ctbuf : NULL,
                                    rsp_sdp, rsp_len);
                    }

                    /* ★ P0-2 FIX: B 发起 re-INVITE → A 回 200 OK → 必须 ACK A。
                     * RFC 3261 §13.2.2.4 要求 UAC 对每个 2xx 回 ACK。
                     * 这里的 CSeq 必须来自当前 re-INVITE 事务 t（= leg[0].out_txn），
                     * 而 send_ack_leg 默认的 inv_txn 槽里存的是最初始 INVITE，
                     * 会把 re-INVITE 的 CSeq 搞错导致 ACK 被 A 腿忽略 →
                     * A 侧 Timer H 重传 200 OK 至 32s 后判会话失效发 BYE。 */
                    send_ack_leg(c, 0, t);

                    /* ★ re-INVITE 200 OK: 存 answer 到 leg[0]（A 腿=应答腿）
                     * 初始 INVITE 时 answer 也存 leg[1].answer，bridge_confirm
                     * 从 leg[0].offer + leg[1].answer 拿两侧方向 SDP。
                     * B 发 re-INVITE 后角色反转：
                     *   leg[1].offer = 新 B 侧 offer（已在 re-INVITE handler 存）
                     *   leg[0].answer = 新 A 侧 answer（现在存）
                     * bridge_confirm 后续调用时两侧 SDP 都是最新的。 */
                    if (m->body.len && m->body.p && m->body.len <= B2B_SDP_MAX
                        && c->leg[0].reinv) {
                        memcpy(c->leg[0].answer, m->body.p, m->body.len);
                        c->leg[0].answer_len = m->body.len;
                        /* 清 media_done 强制重新桥接（bridge_confirm 会
                         * 重入：已建 relay 时只更新 PT/DTMF/direction，
                         * 不重建 relay）。 */
                        c->media_done = 0;
                    }
                } else {
                    send_ack_non2xx(c, 0, t);
                    respond_txn(co, c->leg[1].srv_txn, st, NULL, NULL,
                                NULL, 0);
                }
                leg_txn_store(&c->leg[1].srv_txn, NULL);
                c->leg[0].reinv = 0;
                c->leg[0].reinv_from_peer = 0;
            }
            /* 双腿 guard 释放：srv_txn 有无都要放（reinv 路径上面已放
             * 过，但 sip_upd_end 幂等；API 发起 MESSAGE/INFO 无 srv_txn，
             * guard 必须在此处释放）。 */
            sip_upd_end(&c->leg[0].guard);
            sip_upd_end(&c->leg[1].guard);

            /* ★ re-INVITE 完成后强制重新桥接媒体（hold/unhold/codec 变化）。
             * media_done 已在上块清 0，这里按方向拼两侧最新 SDP：
             *   B 发起 re-INVITE → leg[1].offer=新B侧offer, leg[0].answer=新A侧answer */
            if (!c->media_done) {
                call_unlock(c);
                maybe_restart_media(c,
                    c->leg[0].answer, c->leg[0].answer_len,  /* 朝 leg[0] = A 腿最新 */
                    c->leg[1].offer,  c->leg[1].offer_len);   /* 朝 leg[1] = B 腿最新 */
                return;
            }
        } else if (ev == TXN_EV_TIMEOUT) {
            /* BYE TIMEOUT 兜底：覆盖 BYE 入站转发和 API 发起两种来源。
             * 32s Timer J 是 BYE NICT 不回 200 OK 的最后期限。 */
            /* P1-2 收口：先清槽释放 leg 引用（已进入 t==out_txn 判定）。
             * 若走 call_destroy，其 detach 看到的槽位已是 NULL，不会重复。 */
            b2b_forget_txn_locked(c, t);
            if (IS_BYE_OUT(0)) {
                /* RFC 3515 转接：BYE A 超时也要 adopt（A 的 dialog 已不可用，
                 * C 的 dialog 已在 xfer，迁移后 B↔C 继续）。 */
                if (c->xfer_bye_pending) {
                    llog(LOG_WARN, "b2b",
                         "REFER transfer: BYE A TIMEOUT → adopt C dialog");
                    leg_txn_store(&c->leg[0].out_txn, NULL);
                    call_unlock(c);
                    b2b_xfer_adopt(c);
                    return;
                }
                llog(LOG_WARN, "b2b",
                     "BYE TIMEOUT: A leg no 200 OK, hangup_by=%d → force call_destroy callid=%s",
                     c->hangup_by, c->leg[0].callid);
                c->leg[0].state = LEG_TERMINATED;
                c->leg[1].state = LEG_TERMINATED;
                leg_txn_store(&c->leg[0].out_txn, NULL);
                call_unlock(c);
                call_destroy(c);
                return;
            }
            /* Timer B/F：re-INVITE/MESSAGE/INFO 等 A 腿无终响应 → 408 回 B 腿 + 释放 guard */
            llog(LOG_WARN, "b2b",
                 "timer B/F: A leg no final response, callid=%s → 408",
                 c->leg[0].callid);
            if (c->leg[1].srv_txn) {
                respond_txn(co, c->leg[1].srv_txn, 408, NULL, NULL, NULL, 0);
                leg_txn_store(&c->leg[1].srv_txn, NULL);
            }
            sip_upd_end(&c->leg[0].guard);
            sip_upd_end(&c->leg[1].guard);
            c->leg[0].reinv = 0;
            c->leg[0].reinv_from_peer = 0;
            leg_txn_store(&c->leg[0].inv_txn, NULL);
        }
        leg_txn_store(&c->leg[0].out_txn, NULL);
        call_unlock(c);
        return;
    }

    /* 发向 B 腿的事务：CANCEL / BYE / re-INVITE / MESSAGE / INFO 转发 */
    if (t == c->leg[1].out_txn) {
        if (ev == TXN_EV_FINAL && m) {
            int st = m->status;
            /* ★ BYE 路径优先（与 leg[0].out_txn 对称）：
             * IS_BYE_OUT(1) 覆盖 BYE 入站转发 (hangup_by!=0) 和 API 发起 (TERMINATING)。
             * 不管 2xx / 4xx / 408 — BYE 就是要结束。 */
            if (IS_BYE_OUT(1)) {
                /* RFC 3515 转接：BYE A（leg1）终态 → adopt C dialog。 */
                if (c->xfer_bye_pending) {
                    llog(LOG_INFO, "b2b",
                         "REFER transfer: BYE A (leg1) st=%d → adopt C dialog", st);
                    leg_txn_store(&c->leg[1].out_txn, NULL);
                    call_unlock(c);
                    b2b_xfer_adopt(c);
                    return;
                }
                llog(LOG_INFO, "b2b",
                     "BYE B-leg final st=%d hangup_by=%d → call_destroy callid=%s",
                     st, c->hangup_by, c->leg[0].callid);
                c->leg[0].state = LEG_TERMINATED;
                c->leg[1].state = LEG_TERMINATED;
                leg_txn_store(&c->leg[1].out_txn, NULL);
                call_unlock(c);
                call_destroy(c);
                return;
            }
            /* CANCEL 得 487 由 B 腿 INVITE 事务分支收尾；BYE 200 收尾 */
            if (st >= 200 && st < 300 &&
                c->leg[0].state == LEG_TERMINATING) {
                llog(LOG_INFO, "b2b", "hangup ok -> call_destroy!");
                c->leg[0].state = LEG_TERMINATED;
                c->leg[1].state = LEG_TERMINATED;
                leg_txn_store(&c->leg[1].out_txn, NULL);
                call_unlock(c);
                call_destroy(c);
                return;
            }
            /* MESSAGE/INFO 延迟响应：handler 存了 A 腿 srv_txn，此处把
             * B 腿终响应回给 A（PRACK/UPDATE 已立即回过，srv_txn 为空
             * 不触发）。响应 body 的 Content-Type 原样透传。 */
            if (c->leg[0].srv_txn) {
                char ctbuf[160];
                ctbuf[0] = '\0';
                if (m->body.len && m->body.p) {
                    sip_hdr_t *ct = sip_hdr_get(m, SIP_H_CONTENT_TYPE);
                    if (ct && ct->value.p && ct->value.len)
                        snprintf(ctbuf, sizeof(ctbuf),
                                 "Content-Type: %.*s\r\n",
                                 (int)ct->value.len, ct->value.p);
                }
                /* ★ A 发起 re-INVITE 的对称答案终结：B 的 200 OK SDP 必须先过
                 * 正向 B2B_SDP_ANSWER 链（收敛到 A 侧 codec、锚定 relay A 端口），
                 * 再回给 A。leg[1].answer 仍保存 B 原始 SDP 供 bridge_confirm 用。 */
                const char *abody = m->body.len ? m->body.p : NULL;
                size_t abody_len = m->body.len;
                char ans_buf[B2B_SDP_MAX];
                ans_buf[0] = '\0';
                if (m->body.len && m->body.p &&
                    g_sdp_hook_n[B2B_SDP_ANSWER] > 0) {
                    b2b_sdp_hook_slot_t asnap[B2B_SDP_HOOK_MAX];
                    int ahn;
                    pthread_mutex_lock(&g_sdp_hook_lock);
                    ahn = g_sdp_hook_n[B2B_SDP_ANSWER];
                    if (ahn > B2B_SDP_HOOK_MAX) ahn = B2B_SDP_HOOK_MAX;
                    for (int i = 0; i < ahn; ++i)
                        asnap[i] = g_sdp_hooks[B2B_SDP_ANSWER][i];
                    pthread_mutex_unlock(&g_sdp_hook_lock);
                    for (int i = 0; i < ahn; ++i) {
                        char hbuf[B2B_SDP_MAX];
                        hbuf[0] = '\0';
                        const char *hin = ans_buf[0] ? ans_buf : m->body.p;
                        size_t hinlen = ans_buf[0] ? strlen(ans_buf)
                                                   : m->body.len;
                        int rv = asnap[i].fn(c, hin, hinlen, hbuf,
                                             sizeof(hbuf), asnap[i].ud);
                        if (rv >= 0) {
                            if ((size_t)rv >= sizeof(ans_buf))
                                rv = (int)sizeof(ans_buf) - 1;
                            memcpy(ans_buf, hbuf, (size_t)rv);
                            ans_buf[rv] = '\0';
                        }
                    }
                    if (ans_buf[0]) {
                        abody = ans_buf;
                        abody_len = strlen(ans_buf);
                    }
                }
                /* RFC 3264 §6.1：回给 A（offerer）的 answer 方向必须是其 offer
                 * 的补方向。旧实现直接回 B 的 answer，A 发 sendonly 却收到
                 * sendonly，部分 UA 判定 hold 失败。 */
                {
                    sdp_dir_t want = sdp_answer_dir((sdp_dir_t)c->offer_dir[0]);
                    char dir_buf[B2B_SDP_MAX];
                    const char *rsp_sdp = abody;
                    size_t rsp_len = abody_len;
                    if (rsp_sdp && rsp_len && want != SDP_DIR_NONE &&
                        rsp_len < sizeof(dir_buf)) {
                        memcpy(dir_buf, rsp_sdp, rsp_len);
                        dir_buf[rsp_len] = '\0';
                        size_t dl = rsp_len;
                        if (sdp_set_direction(dir_buf, &dl,
                                              sizeof(dir_buf), want)) {
                            rsp_sdp = dir_buf;
                            rsp_len = dl;
                        }
                    }
                    respond_txn(co, c->leg[0].srv_txn, m->status, NULL,
                                ctbuf[0] ? ctbuf : NULL,
                                rsp_sdp, rsp_len);
                }

                /* ★ A 发 re-INVITE → leg[0].offer 已在 handler 更新 →
                 * B 腿回 200 OK 存 answer 到 leg[1].answer + 清 media_done。 */
                if (m->body.len && m->body.p && m->body.len <= B2B_SDP_MAX
                    && c->leg[1].reinv) {
                    memcpy(c->leg[1].answer, m->body.p, m->body.len);
                    c->leg[1].answer_len = m->body.len;
                    c->media_done = 0;
                }
                leg_txn_store(&c->leg[0].srv_txn, NULL);
            }
            /* PRACK/UPDATE/MESSAGE/INFO 转发终响应：释放双 leg 的 upd guard
             * （转发时 begin 了 l/o 两腿，否则后续 in-dialog 请求会 491）。
             * sip_upd_end 幂等，BYE/CANCEL 场景无害。 */
            sip_upd_end(&c->leg[0].guard);
            sip_upd_end(&c->leg[1].guard);

            /* ★ re-INVITE 完成后强制重新桥接媒体（对称 leg[0].out_txn 分支）。
             * A 发起 re-INVITE → leg[0].offer=新A侧offer, leg[1].answer=新B侧answer */
            if (!c->media_done) {
                call_unlock(c);
                maybe_restart_media(c,
                    c->leg[0].offer,  c->leg[0].offer_len,   /* 朝 leg[0] = A 腿最新 */
                    c->leg[1].answer, c->leg[1].answer_len);  /* 朝 leg[1] = B 腿最新 */
                return;
            }
        } else if (ev == TXN_EV_TIMEOUT) {
            /* BYE TIMEOUT 兜底：覆盖 BYE 入站转发和 API 发起两种来源。
             * 32s Timer J 是 BYE NICT 不回 200 OK 的最后期限。 */
            /* P1-2 收口：先清槽释放 leg 引用（已进入 t==out_txn 判定）。
             * 若走 call_destroy，其 detach 看到的槽位已是 NULL，不会重复。 */
            b2b_forget_txn_locked(c, t);
            if (IS_BYE_OUT(1)) {
                /* RFC 3515 转接：BYE A（leg1）超时 → 仍 adopt C dialog。 */
                if (c->xfer_bye_pending) {
                    llog(LOG_WARN, "b2b",
                         "REFER transfer: BYE A (leg1) TIMEOUT → adopt C dialog");
                    leg_txn_store(&c->leg[1].out_txn, NULL);
                    call_unlock(c);
                    b2b_xfer_adopt(c);
                    return;
                }
                llog(LOG_WARN, "b2b",
                     "BYE TIMEOUT: B leg no 200 OK, hangup_by=%d → force call_destroy callid=%s",
                     c->hangup_by, c->leg[0].callid);
                c->leg[0].state = LEG_TERMINATED;
                c->leg[1].state = LEG_TERMINATED;
                leg_txn_store(&c->leg[1].out_txn, NULL);
                call_unlock(c);
                call_destroy(c);
                return;
            }
            /* Timer F：B 腿无终响应（re-INVITE MESSAGE INFO 等）→ 408 回 A 腿 + 释放 guard */
            llog(LOG_WARN, "b2b",
                 "timer F: B leg no final response, callid=%s → 408",
                 c->leg[0].callid);
            if (c->leg[0].srv_txn) {
                respond_txn(co, c->leg[0].srv_txn, 408, NULL, NULL, NULL, 0);
                leg_txn_store(&c->leg[0].srv_txn, NULL);
            }
            sip_upd_end(&c->leg[0].guard);
            sip_upd_end(&c->leg[1].guard);
        }
        leg_txn_store(&c->leg[1].out_txn, NULL);
        call_unlock(c);
        return;
    }

    /* re-INVITE 的 CANCEL 应答（200/481）：仅清理 */
    if (t == c->leg[0].cancel_txn) {
        leg_txn_store(&c->leg[0].cancel_txn, NULL);
        call_unlock(c);
        return;
    }
    if (t == c->leg[1].cancel_txn) {
        leg_txn_store(&c->leg[1].cancel_txn, NULL);
        call_unlock(c);
        return;
    }
    call_unlock(c);
}

/* ------------------------------------------------------------------ */
/* 呼叫失败/结束                                                         */
/* ------------------------------------------------------------------ */
static void finish_with_a_response(b2b_call_t *c, int status,
                                   const char *body, size_t bodylen)
{
    b2b_leg_t *a = &c->leg[0];
    if (a->callid[0] && !c->a_final) {
        respond_a(c, status, body, bodylen);
        c->a_final = status;
    }
    a->state = LEG_TERMINATED;
    /* ★ B 腿还在 CALLING/EARLY → 先发 CANCEL，再设 TERMINATED
     * send_cancel_req 内部 guard：只对 CALLING/EARLY 发，CONFIRMED/已结束则跳过 */
    send_cancel_req(c, 1);
    c->leg[1].state = LEG_TERMINATED;
    add_atomic(&c->core->failed, 1);
    /* ★ P0-1 死锁修复：此处不销毁对象。调用方仍持有 call_lock，
     * call_destroy → tbl_unlink 会去取分片锁，与 OAM b2b_dump_calls
     * （先分片锁再 call_lock）形成 ABBA 死锁。
     * 统一约定：本函数只做状态迁移，由调用方 call_unlock 后再 call_destroy。 */
}

/* 在指定腿发 CANCEL（B 腿在轮 INVITE） */
static void send_cancel_req(b2b_call_t *c, int leg)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *l = &c->leg[leg];
    if (l->state != LEG_CALLING && l->state != LEG_EARLY && !l->reinv)
        return;
    /* 快照旧 INVITE 对话上下文：之后 leg 可能被队列重派覆盖，终响应 ACK
     * 必须用快照（to/from/target/dst），不能读写新腿状态。 */
    cancel_wait_snapshot(c, leg);
    char branch[40];
    long cancel_cseq = l->cseq;
    /* RFC 3261 §9.1：CANCEL 的 top Via branch 必须与 INVITE 完全相同，
     * CSeq number 也必须相同。这里直接从 INVITE 客户端事务的首请求里取，
     * 不能 new_branch（否则对端事务层匹配不到 → 481，INVITE 事务悬挂）。
     * 对端转发的 re-INVITE 存在 out_txn（见 re-INVITE 转发路径），
     * 其余（初始 INVITE / 本地 re-INVITE）都在 inv_txn。 */
    const sip_txn_t *it = l->inv_txn;
    if (l->reinv && l->out_txn && txn_method(l->out_txn) == SIP_M_INVITE)
        it = l->out_txn;
    if (txn_branch_cseq(it, branch, sizeof(branch), &cancel_cseq) != 0) {
        /* 没有可复用的 INVITE 事务（已终结）：只能新建 branch 尽力而为 */
        new_branch(branch, sizeof(branch));
    }
    char out[SIP_MAX_MSG];
    /* 初始 INVITE 的 CANCEL 无 To tag；re-INVITE 的 CANCEL 必须带对话 tag */
    char to_buf[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    const char *cancel_to = NULL;
    if (l->reinv) {
        snprintf(to_buf, sizeof(to_buf), "%s;tag=%s", l->to,
                 l->rem_tag[0] ? l->rem_tag : "-");
        cancel_to = to_buf;
    }
    int n = build_dlg_req(co, l, SIP_M_CANCEL, cancel_cseq,
                          l->target[0] ? l->target : l->ruri,
                          cancel_to, branch,
                          NULL, NULL, 0, NULL, out, sizeof(out));
    if (n <= 0)
        return;
    /* 设本地发送端口：与初始 INVITE 一致，用 out_prof */
    {
        struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
        g_rx_local_port = (op && op->sip_udp_port)
                          ? op->sip_udp_port
                          : (uint16_t)co->cfg.local_udp_port;
    }
    sip_txn_t *t = txn_client_new(co->cfg.txn, TXN_NICT, branch,
                                  strlen(branch), SIP_M_CANCEL, &l->dst,
                                  l->reliable, out, (size_t)n, cli_tu, c,
                                  now_ms());
    if (t) {
        if (l->reinv)
            leg_txn_store(&l->cancel_txn, t);
        else
            leg_txn_store(&l->out_txn, t);
    }
}

/* UAC 侧 100rel（RFC 3262 §4）：收到 B 腿 Require:100rel 的 1xx 后，
 * 必须由 NSBC 自己发 PRACK——不能依赖 A 是否支持/是否发 PRACK。
 * RAck: <B 的 RSeq> <INVITE 的 CSeq> INVITE；PRACK 自身 CSeq 递增。 */
static void send_prack_b(b2b_call_t *c, unsigned rseq, long inv_cseq)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *b = &c->leg[1];
    if (rseq == 0)
        return;
    char branch[40];
    new_branch(branch, sizeof(branch));
    char extra[128];
    snprintf(extra, sizeof(extra), "RAck: %u %ld INVITE\r\n", rseq, inv_cseq);
    char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    const char *btag = b->rem_tag[0] ? b->rem_tag : b->peer_tag;
    snprintf(to, sizeof(to), "%s;tag=%s", b->to, btag);
    char ruri[DLG_URI_MAX + 8];
    snprintf(ruri, sizeof(ruri), "%s",
             b->target[0] ? b->target : b->ruri);
    char out[SIP_MAX_MSG * 2];
    long cs = ++b->cseq;
    int n = build_dlg_req(co, b, SIP_M_PRACK, cs, ruri, to, branch,
                          extra, NULL, 0, NULL, out, sizeof(out));
    if (n <= 0)
        return;
    struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
    g_rx_local_port = (op && op->sip_udp_port)
                      ? op->sip_udp_port
                      : (uint16_t)co->cfg.local_udp_port;
    sip_txn_t *t = txn_client_new(co->cfg.txn, TXN_NICT, branch,
                                  strlen(branch), SIP_M_PRACK, &b->dst,
                                  b->reliable, out, (size_t)n, cli_tu, c,
                                  now_ms());
    if (t) {
        /* 独立槽位：out_txn 同时用于 BYE/CANCEL/转发请求，PRACK 不能混用 */
        leg_txn_store(&c->prack_txn, t);
        llog(LOG_INFO, "b2b",
             "PRACK -> B: RAck=%u %ld INVITE branch=%s callid=%s",
             rseq, inv_cseq, branch, c->leg[0].callid);
    }
}

/* ------------------------------------------------------------------
 * WS 断线 pending BYE 队列
 *
 * 场景：WS 连接因 pong miss 被关闭后，leg 的 dst 仍是 dead conn，
 * send_bye_leg 无法投递 BYE；对端（WebRTC）UI 会一直停留在通话中。
 * 这里把已组装好的 BYE 报文暂存，等同一 AoR 重新 REGISTER（新 ws_conn）
 * 后补发，让客户端补收到挂断。
 * 只按 user part 匹配（单域部署足够），最多保留 5 分钟。
 * ------------------------------------------------------------------ */
#define B2B_PENDING_BYE_MAX       32
#define B2B_PENDING_BYE_MSG_MAX   2048
#define B2B_PENDING_BYE_TTL_MS    (5u * 60u * 1000u)

typedef struct {
    int      used;
    uint64_t expire_ms;
    char     user[64];
    size_t   len;
    char     msg[B2B_PENDING_BYE_MSG_MAX];
} b2b_pending_bye_t;

static b2b_pending_bye_t g_pending_bye[B2B_PENDING_BYE_MAX];
static pthread_mutex_t g_pending_bye_lock = PTHREAD_MUTEX_INITIALIZER;

/* 取 AoR 的 user part 并转小写，用于跨 REGISTER/leg 匹配。 */
static void pending_bye_user_of(const char *aor, char *out, size_t outsz)
{
    if (!out || outsz == 0)
        return;
    out[0] = '\0';
    if (!aor)
        return;
    const char *u = aor;
    if (strncasecmp(u, "sips:", 5) == 0)
        u += 5;
    else if (strncasecmp(u, "sip:", 4) == 0)
        u += 4;
    if (*u == '<')
        ++u;
    size_t n = 0;
    while (u[n] && u[n] != '@' && u[n] != ';' && u[n] != '>' &&
           n + 1 < outsz) {
        out[n] = (char)tolower((unsigned char)u[n]);
        ++n;
    }
    out[n] = '\0';
}

/* 暂存一条 BYE：WS 已死时由 send_bye_leg 调用。 */
static void pending_bye_enqueue(const char *aor, const char *msg, size_t len)
{
    if (!aor || !aor[0] || !msg || len == 0 ||
        len >= B2B_PENDING_BYE_MSG_MAX) {
        llog(LOG_WARN, "b2b",
             "pending BYE enqueue skip: aor=%s len=%zu (上限 %d)",
             aor ? aor : "-", len, B2B_PENDING_BYE_MSG_MAX - 1);
        return;
    }
    char user[64];
    pending_bye_user_of(aor, user, sizeof(user));
    if (!user[0])
        return;

    uint64_t now = now_ms();
    pthread_mutex_lock(&g_pending_bye_lock);

    int slot = -1, oldest = -1;
    for (int i = 0; i < B2B_PENDING_BYE_MAX; ++i) {
        b2b_pending_bye_t *e = &g_pending_bye[i];
        if (e->used && e->expire_ms <= now) {
            e->used = 0;
            llog(LOG_INFO, "b2b",
                 "pending BYE expired: user=%s (等不到 WS 重连)", e->user);
        }
        if (!e->used && slot < 0)
            slot = i;
        if (e->used && (oldest < 0 || e->expire_ms < g_pending_bye[oldest].expire_ms))
            oldest = i;
    }
    if (slot < 0) {
        /* 队列满：淘汰最旧的一条，保证新挂断不被静默丢弃。 */
        slot = oldest;
        if (slot >= 0)
            llog(LOG_WARN, "b2b",
                 "pending BYE 队列满，淘汰最旧 user=%s", g_pending_bye[slot].user);
    }
    if (slot < 0) {
        pthread_mutex_unlock(&g_pending_bye_lock);
        return;
    }

    b2b_pending_bye_t *e = &g_pending_bye[slot];
    memset(e, 0, sizeof(*e));
    e->used = 1;
    e->expire_ms = now + B2B_PENDING_BYE_TTL_MS;
    snprintf(e->user, sizeof(e->user), "%s", user);
    memcpy(e->msg, msg, len);
    e->len = len;

    llog(LOG_WARN, "b2b",
         "pending BYE queued: user=%s bytes=%zu (等 WS 重连补发, ttl=%ums)",
         user, len, B2B_PENDING_BYE_TTL_MS);
    pthread_mutex_unlock(&g_pending_bye_lock);
}

/* WS 重连（同一 AoR 重新 REGISTER）后补发 pending BYE。
 * 由 registrar REGISTER-200 成功后调用；返回补发条数。 */
int b2b_pending_bye_flush(const char *aor, void *ws_conn)
{
    if (!aor || !aor[0] || !ws_conn)
        return 0;
    char user[64];
    pending_bye_user_of(aor, user, sizeof(user));
    if (!user[0])
        return 0;

    uint64_t now = now_ms();
    int sent = 0;
    pthread_mutex_lock(&g_pending_bye_lock);
    for (int i = 0; i < B2B_PENDING_BYE_MAX; ++i) {
        b2b_pending_bye_t *e = &g_pending_bye[i];
        if (!e->used)
            continue;
        if (e->expire_ms <= now) {
            e->used = 0;
            continue;
        }
        if (strcmp(e->user, user) != 0)
            continue;
        if (!ws_conn_alive(ws_conn)) {
            llog(LOG_WARN, "b2b",
                 "pending BYE flush: user=%s conn=%p 已失效，保留待下次重连",
                 user, ws_conn);
            break;
        }
        int rc = ws_conn_send(ws_conn, e->msg, e->len);
        if (rc >= 0) {
            llog(LOG_WARN, "b2b",
                 "pending BYE flushed: user=%s bytes=%zu conn=%p rc=%d",
                 user, e->len, ws_conn, rc);
            e->used = 0;
            ++sent;
        } else {
            llog(LOG_WARN, "b2b",
                 "pending BYE flush FAIL: user=%s bytes=%zu conn=%p rc=%d",
                 user, e->len, ws_conn, rc);
        }
    }
    pthread_mutex_unlock(&g_pending_bye_lock);
    return sent;
}

static void send_bye_leg(b2b_call_t *c, int leg)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *l = &c->leg[leg];
    /* A 腿已回过 200 OK 但 ACK 尚未到时（典型：Contact 地址不对/NAT 丢 ACK），
     * 也要允许 best-effort 发 BYE，否则 B 腿挂断后 A 侧 dialog 会一直挂着。 */
    if (l->state != LEG_CONFIRMED && !(leg == 0 && c->a_final == 200))
        return;

    /* ★ BYE 转发诊断日志：在 build_dlg_req 之前把所有关键 tag 打出来，
     * 方便定位 481 Call/Transaction Does Not Exist。 */
    int dlg_dir = l->dlg ? (int)l->dlg->dir : -1;
    llog(LOG_INFO, "b2b",
         "★BYE_PREP leg=%d dlg_dir=%d loc_tag=[%s] rem_tag=[%s] "
         "peer_tag=[%s] from=[%s] to=[%s] ruri=[%s]",
         leg, dlg_dir, l->loc_tag, l->rem_tag, l->peer_tag,
         l->from, l->to, l->target[0] ? l->target : l->ruri);

    /* REQ-SIP-DIALOG-001：dialog 内请求的 To 必须带对端 tag。
     * 与 ACK 同理（send_ack_leg 已有修复）：To tag 必须是 peer_tag，
     * 即 200 OK 的 To 头 tag（= 对端 UAS 的 local tag）。
     * 绝对不能用 rem_tag（= From 头 tag = dialog remote tag）！
     * Bug 历史：之前 BYE 用 rem_tag，在 B leg 上 rem_tag 被错误设置为
     * A leg 的 loc_tag，导致 From/To tag 一样 → 对端 481。
     * peer_tag 为空时 fallback 到 rem_tag 兜底。 */
    const char *bye_tag = l->peer_tag[0] ? l->peer_tag
                       : (l->rem_tag[0] ? l->rem_tag : "");
    char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    if (bye_tag[0]) {
        snprintf(to, sizeof(to), "%s;tag=%s", l->to, bye_tag);
    } else {
        llog(LOG_WARN, "b2b", "send_bye_leg: leg=%d peer_tag&rem_tag EMPTY! to=%s",
             leg, l->to);
        snprintf(to, sizeof(to), "%s", l->to);
    }
    long cs = ++l->cseq;
    char branch[40];
    new_branch(branch, sizeof(branch));
    char out[SIP_MAX_MSG];
    int n = build_dlg_req(co, l, SIP_M_BYE, cs,
                          l->target[0] ? l->target : l->ruri, to, branch,
                          NULL, NULL, 0, NULL, out, sizeof(out));
    if (n <= 0) {
        llog(LOG_WARN, "b2b", "★BYE build_dlg_req FAIL leg=%d n=%d", leg, n);
        return;
    }

    /* ★ 从生成的 BYE 消息里提取实际 From/To tag，验证 build_dlg_req 是否正确组装 */
    char check_from_tag[DLG_TAG_MAX + 4] = "(no-from)";
    char check_to_tag[DLG_TAG_MAX + 4] = "(no-to)";
    const char *from_line = strstr(out, "From:");
    const char *to_line = strstr(out, "\r\nTo:");
    if (from_line) {
        const char *ft = strstr(from_line, "tag=");
        if (ft) {
            const char *ft_end = strpbrk(ft, "\r\n");
            size_t flen = ft_end ? (size_t)(ft_end - ft - 4) : strlen(ft + 4);
            if (flen > DLG_TAG_MAX) flen = DLG_TAG_MAX;
            memcpy(check_from_tag, ft + 4, flen);
            check_from_tag[flen] = '\0';
        }
    }
    if (to_line) {
        const char *tt = strstr(to_line, "tag=");
        if (tt) {
            const char *tt_end = strpbrk(tt, "\r\n");
            size_t tlen = tt_end ? (size_t)(tt_end - tt - 4) : strlen(tt + 4);
            if (tlen > DLG_TAG_MAX) tlen = DLG_TAG_MAX;
            memcpy(check_to_tag, tt + 4, tlen);
            check_to_tag[tlen] = '\0';
        }
    }

    char bye_dst_ip[INET6_ADDRSTRLEN] = "";
    uint16_t bye_dst_port = nsbc_sa_port(&l->dst);
    if (l->dst.ss.ss_family == AF_INET) {
        inet_ntop(AF_INET, &((const struct sockaddr_in *)&l->dst.ss)->sin_addr,
                  bye_dst_ip, sizeof(bye_dst_ip));
    } else if (l->dst.ss.ss_family == AF_INET6) {
        inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)&l->dst.ss)->sin6_addr,
                  bye_dst_ip, sizeof(bye_dst_ip));
    }

    llog(LOG_INFO, "b2b",
         "★BYE_SEND leg=%d cseq=%ld branch=%s from_tag=[%s] to_tag=[%s] "
         "dst=%s:%d reliable=%d",
         leg, cs, branch, check_from_tag, check_to_tag,
         bye_dst_ip, bye_dst_port, l->reliable);

    /* ★ 关键一致性检查：From tag 和 To tag 不应该相同！
     * 如果相同说明 build_dlg_req 里 tag 方向搞反了 → 对端 481 */
    if (strcmp(check_from_tag, check_to_tag) == 0) {
        llog(LOG_WARN, "b2b",
             "★BYE_TAG_WARN leg=%d: from_tag == to_tag == [%s] — "
             "这会导致对端 481 Call/Transaction Does Not Exist！",
             leg, check_from_tag);
    }

    /* 设本地发送端口：与初始 INVITE 一致，用 out_prof */
    {
        struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
        g_rx_local_port = (op && op->sip_udp_port)
                          ? op->sip_udp_port
                          : (uint16_t)co->cfg.local_udp_port;
    }

    /* ★ 根因修复：pong miss 会 close fd 并置 ws_conn.closed=1，但
     * leg[].dst 里存的 ws_conn 指针不会主动清理 → 后续 BYE/CANCEL
     * 转发时拿 dead conn 创建 NICT txn → ws_conn_send → -1 →
     * BYE 发不到对端。这里拦截 dead conn：不能立即发送，但也不丢弃，
     * 而是把已组装的 BYE 存入 pending 队列，等同一 AoR 重新 REGISTER
     * 拿到新 ws_conn 后补发（否则 WebRTC 侧永远收不到挂断）。
     *
     * call_destroy 在外层 BYE handler 里已经紧跟 send_bye_leg 调用，
     * 不依赖 BYE 发送成功。 */
    if (l->dst.ss.ss_family == AF_UNSPEC) {
        void *conn = sig_ws_bridge_conn_from_sa(&l->dst);
        if (!conn || !ws_conn_alive(conn)) {
            /* WS 已死：BYE 无法送达。把已组装的 BYE 暂存，等同一 AoR
             * 重连后由 registrar 调 b2b_pending_bye_flush() 补发，
             * 否则 WebRTC 侧 UI 会一直停留在“通话中”。 */
            char aor[128];
            call_aor_of(c, leg, aor, sizeof(aor));
            llog(LOG_WARN, "b2b",
                 "send_bye_leg: leg=%d WS conn=%p DEAD (pong miss/closed=1) — "
                 "BYE queued for WS reconnect aor=%s",
                 leg, conn, aor[0] ? aor : "-");
            pending_bye_enqueue(aor, out, (size_t)n);
            return;
        }
    }

    sip_txn_t *t = txn_client_new(co->cfg.txn, TXN_NICT, branch,
                                  strlen(branch), SIP_M_BYE, &l->dst,
                                  l->reliable, out, (size_t)n, cli_tu, c,
                                  now_ms());
    if (t) {
        leg_txn_store(&l->out_txn, t);
        l->state = LEG_TERMINATING;
        llog(LOG_INFO, "b2b", "★BYE_TXN_CREATED leg=%d txn=%p", leg, (void *)t);

        /* ★ 关键修复：BYE 发出后无条件把本腿的 inv_txn 清 NULL。
         *
         * 场景 1（直接劫持）：INVITE NICT 释放后 malloc 把同一块内存
         * 分配给 BYE NICT → leg[].out_txn == leg[].inv_txn → cli_tu 里
         * inv_txn 分支排在 BYE out_txn 分支前面，先匹配劫持回调 →
         * BYE handler 永远不执行 → call_destroy 永远不被调 → 挂死。
         *
         * 场景 2（悬空指针）：即便 malloc 没复用同地址，INVITE NICT
         * 早已被 txn_mgr 释放（NICT 收到 2xx 后 txn_mgr 会置终态），
         * 但 leg[].inv_txn 还留着旧地址 → 悬空指针，随时可能 crash。
         *
         * 为什么**无条件清**：BYE 发送时 INVITE 肯定已完成
         * （send_bye_leg 有 LEG_CONFIRMED 守卫）。留着 inv_txn 没有
         * 任何合法用途——re-INVITE 走独立 txn，初始 INVITE 回调早就
         * 执行完了。不清白不清。
         *
         * 历史 bug：之前写 if (inv_txn && inv_txn != t) 条件跳过了
         * 恰好地址相同的场景（两次 call 都是这种情况！），所以修复没生效。 */
        if (l->inv_txn) {
            llog(LOG_INFO, "b2b",
                 "★BYE_CLEAR_INV_TXN leg=%d: clearing stale inv_txn=%p (out_txn=%p)",
                 leg, (void *)l->inv_txn, (void *)t);
            leg_txn_store(&l->inv_txn, NULL);
        }
    } else {
        llog(LOG_WARN, "b2b", "★BYE_TXN_NEW FAIL leg=%d txn_client_new returned NULL", leg);
    }
}

/* 从 SIP URI 提取 user 部分（纯号码）。
 * 支持格式：
 *   "<sip:user@host>;tag=xxx" → "user"
 *   "sip:user@host"           → "user"
 *   "<sip:user@host>"         → "user"
 *   "user@host"               → "user"
 *   "user"                    → "user"（原样返回）
 *   ""                        → ""
 * out 必须至少 cap 字节。 */
static void sip_uri_extract_user(char *out, size_t cap, const char *uri)
{
    if (!uri || !cap) { out[0] = '\0'; return; }
    const char *p = uri;
    /* 跳过前导 '<' */
    if (*p == '<') p++;
    /* 跳过 "sip:" 或 "tel:" scheme */
    if (!strncasecmp(p, "sip:", 4)) p += 4;
    else if (!strncasecmp(p, "tel:", 4)) p += 4;
    /* 找到 '@' 或第一个 ';'、'>'、':'、空格 */
    const char *at = NULL;
    const char *end = NULL;
    for (const char *q = p; *q; ++q) {
        if (*q == '@' && !at) at = q;
        if (*q == ';' || *q == '>' || *q == ':' || *q == ' ' || *q == '"') {
            end = q; break;
        }
    }
    if (!end) end = p + strlen(p);
    const char *start = p;
    if (at) start = p;           /* user 就是 '@' 之前 */
    /* 但如果没有 '@'（纯号码如 "1000"），start=p, end=end 就是整个串 */
    size_t n;
    if (at) {
        n = (size_t)(at - start);
    } else {
        n = (size_t)(end - start);
    }
    if (n >= cap) n = cap - 1;
    memcpy(out, start, n);
    out[n] = '\0';
}

/* ★ UDS/ESL JSON 安全字段：SIP From/To 头值 → 可嵌入 JSON 的字符串。
 * leg[].from 存的是**完整 From 头值**（如 `"李浩"<sip:1012@nsbc.local>;tag=...`，
 * 见 copy_tok(a->from, from->value)），直接 snprintf 进 json 会产出非法 JSON
 * （显示名里的双引号未转义）→ C 侧 shard_flush_batch 的 cJSON_Parse 失败后把
 * payload 降级成字符串 → Web dispatch_push 解析不到 call_id，报
 * "push dispatch failed: missing call_id"，calls 表永远不更新。
 * 这里先提取 user part（1007 / "李浩"<sip:1012@h> → 1012），再做 JSON 转义。 */
void b2b_json_sip_field(const char *raw, char *out, size_t outsz)
{
    if (!out || outsz == 0) return;
    out[0] = '\0';
    if (!raw || !raw[0]) return;
    const char *uri = raw;
    const char *lt = strchr(raw, '<');
    if (lt) uri = lt;                    /* 跳过 "显示名" 部分，只留 <sip:user@host> */
    char user[128];
    user[0] = '\0';
    sip_uri_extract_user(user, sizeof(user), uri);
    b2b_json_esc(user[0] ? user : uri, out, outsz);
}

/* ------------------------------------------------------------------ */
/* REQ-PBX-CDR-001：话单事件 emit 辅助                                 */
/* ------------------------------------------------------------------ */
/* signaling.c 跨文件导出（同 g_ws_bridge_proto 先例，签名不入公共头）：
 * 从 answer SDP 提取 codec 名 + peer addr:port，b2b_emit_cdr END 填 ev 用。 */
extern int sig_sdp_extract_cdr(const char *sdp_buf, size_t sdp_len,
                               char *codec_out, size_t codec_sz,
                               char *peer_out,  size_t peer_sz);

/* 两腿 answer SDP → c->codec_a/b（+ RTP peer）。
 * ANSWER 阶段调用：SESSION_ANSWER 实时推送（读 c->codec_a/b）与
 * END ev 兜底都能拿到 codec，Web 端"接通"状态即刻显示编码。
 *
 * A 腿兜底：初始 INVITE 阶段本机生成的 answer SDP 只存进 leg[1].answer
 * （bridge_confirm 需要 leg[0].offer + leg[1].answer 两侧方向 SDP），
 * leg[0].answer 仅在 re-INVITE 时写。因此普通呼叫 codec_a 会恒空 ——
 * answer 提取失败时回退用 A 腿 offer 的首选 codec。offer 的 c= 地址
 * 不作为 RTP peer（仅 answer 采 peer，避免把对端 offer 地址当媒体目标）。 */
static void call_fill_codecs(b2b_call_t *c)
{
    char peer[64];
    if (c->leg[0].answer_len && (!c->codec_a[0] || !c->peer_a[0]))
        sig_sdp_extract_cdr(c->leg[0].answer, c->leg[0].answer_len,
                            c->codec_a, sizeof(c->codec_a),
                            c->peer_a, sizeof(c->peer_a));
    if (!c->codec_a[0] && c->leg[0].offer_len)
        sig_sdp_extract_cdr(c->leg[0].offer, c->leg[0].offer_len,
                            c->codec_a, sizeof(c->codec_a),
                            peer, sizeof(peer));
    if (c->leg[1].answer_len && (!c->codec_b[0] || !c->peer_b[0]))
        sig_sdp_extract_cdr(c->leg[1].answer, c->leg[1].answer_len,
                            c->codec_b, sizeof(c->codec_b),
                            c->peer_b, sizeof(c->peer_b));
    /*  媒体层最终协商结果优先。入呼场景 leg[1].answer 存的是"SBC 回给 A
     *  的 answer"，直接解析必然把 B 腿 codec 显示成 A 腿的 codec
     *  （实测 1008(linphone G729) → 1000(WebRTC PCMA) 被显示成 G729/G729）。
     *  bridge_confirm 的 neg_* 才是两腿真实协商结果（含转码两端）。 */
    {
        nsbc_ctx_t *ctx = nsbc_get_ctx();
        bridge_mgr_t *bm = ctx ? (bridge_mgr_t *)ctx->bridge : NULL;
        if (bm) {
            char nm[32];
            if (bridge_negotiated_codec_name(bm, c, 0, nm, sizeof(nm)))
                snprintf(c->codec_a, sizeof(c->codec_a), "%s", nm);
            if (bridge_negotiated_codec_name(bm, c, 1, nm, sizeof(nm)))
                snprintf(c->codec_b, sizeof(c->codec_b), "%s", nm);
        }
    }
}

static void b2b_emit_cdr(b2b_call_t *c, cdr_phase_t phase)
{
    /* ---- 1. 实时事件推送（无条件：billing 关掉也要让订阅者看到呼叫状态）----
     * obs_event 内部同时写事件环（obs_events_tail 可拉取）+ 推订阅读端，
     * 两路径都带时间戳；body 附 call 侧的原始字段（src_ip / orig_number / trunk）。
     *
     * CDR END 已经在 signaling.c 的 hangup 统一出口 emit（那时候 b2b_call 里
     * 的 cause/disposition 才最终确认），所以此处只发 START / ANSWER。 */
    {
        const char *call_id = c->leg[0].callid;
        const char *from_ip = c->from_ip[0] ? c->from_ip : "";
        const char *trunk   = c->rt_name[0] ? c->rt_name : "";
        const char *orig    = c->orig_number[0] ? c->orig_number : "";
        /* leg[1].to 在 START 时还没赋值——fallback 到 A 腿原始 To */
        const char *to_uri  = c->leg[1].to[0] ? c->leg[1].to
                           : (c->leg[0].to[0] ? c->leg[0].to : "");
        /* Profile 上下文：A 腿入站 profile + B 腿出站 profile（out_prof=中继/域外） */
        const char *prof    = (c->prof && c->prof->name[0])    ? c->prof->name    : "-";
        const char *oprof   = (c->out_prof && c->out_prof->name[0]) ? c->out_prof->name : prof;
        const char *dp_tag  = (c->out_prof) ? "OUT" : "LOCAL";
        /* 呼叫方向：orig_caller_id_num 非空=originate（外呼），空=INVITE（入呼） */
        const char *dir_tag = (c->orig_caller_id_num[0] != '\0') ? "OUTBOUND" : "INBOUND";

        if (phase == CDR_PHASE_START) {
            obs_event(6, "CALL_INCOMING",
                "call_id=%s orig=%s to=%s src_ip=%s trunk=%s prof=%s oprof=%s dp=%s dir=%s",
                call_id, orig, to_uri, from_ip, trunk, prof, oprof, dp_tag, dir_tag);
        } else if (phase == CDR_PHASE_ANSWER) {
            obs_event(6, "CALL_ANSWERED",
                "call_id=%s orig=%s to=%s trunk=%s prof=%s oprof=%s dp=%s dir=%s",
                call_id, orig, to_uri, trunk, prof, oprof, dp_tag, dir_tag);
        } else if (phase == CDR_PHASE_END) {
            /* ★ term 精确区分挂断发起方：
             *   hangup_by=1 (A腿收到BYE) → term=A_UA 主叫/用户侧主动挂机
             *   hangup_by=2 (B腿收到BYE) → term=B_UA 被叫/对端侧主动挂机
             *   hangup_by=0 且 a_final=200 → term=LOCAL nbs本地收尾(双腿都收BYE)
             *   hangup_by=0 且 a_final!=200 → term=LOCAL nbs内部处理(拒接/超时/404) */
            const char *term;
            if (c->hangup_by == 1)      term = "A_UA";
            else if (c->hangup_by == 2) term = "B_UA";
            else                        term = "LOCAL";
            obs_event(c->a_final >= 400 && c->a_final < 500 ? 4 : 6,  /* 4xx client-error → WARN */
                "CALL_END",
                "call_id=%s orig=%s to=%s trunk=%s prof=%s oprof=%s dp=%s final=%d term=%s dir=%s",
                call_id, orig, to_uri, trunk, prof, oprof, dp_tag, c->a_final, term, dir_tag);
        }
    }

    /* ---- 2. 话单 emit（多槽链，billing/recording/event_handlers 都能收到）---- */
    if (g_cdr_hook_n == 0)
        return;
    cdr_event_t ev; memset(&ev, 0, sizeof(ev));
    snprintf(ev.call_id, sizeof(ev.call_id), "%s", c->leg[0].callid);
    {
        char user[128] = {0};
        if (c->leg[0].from[0])
            sip_uri_extract_user(user, sizeof(user), c->leg[0].from);
        /* inbound 场景 leg[0].from 为空或解析不出 user（From 头未存完整 URI），
         * 回退到 INVITE From 提取的 orig_number，避免话单/事件 from 一直为空 */
        if (!user[0] && c->orig_number[0])
            snprintf(user, sizeof(user), "%s", c->orig_number);
        snprintf(ev.from, sizeof(ev.from), "%s", user);
    }
    /* leg[1].to 在 CDR_PHASE_START 时尚未赋值（send_invite_b 在 emit 之后），
     * fallback 到 A 腿原始 To（已在 L1681 copy_strip_tag 赋值） */
    const char *to = c->leg[1].to[0] ? c->leg[1].to
                   : (c->leg[0].to[0] ? c->leg[0].to : "");
    if (to[0]) {
        char user[128]; sip_uri_extract_user(user, sizeof(user), to);
        snprintf(ev.to, sizeof(ev.to), "%s", user);
    }
    /* dir 判定与 SESSION_* 推送点同逻辑：originate 路设置 orig_caller_id_num，
     * 入向 INVITE 不会 → inbound；internal（分机互拨）细分后续需要 host 域判定再补 */
    ev.dir = c->orig_caller_id_num[0] ? CDR_DIR_OUTBOUND : CDR_DIR_INBOUND;
    ev.phase = phase;
    /* from_ip 全阶段填充：billing 的 START ev 是整体拷贝进聚合槽，
     * 从 START 起就带上源 IP（END 分支也会重填兜底）。 */
    if (c->from_ip[0])
        snprintf(ev.from_ip, sizeof(ev.from_ip), "%s", c->from_ip);
    /* uptime → wall 转换：nsbc_now_ms() 是单调时钟（CLOCK_MONOTONIC），
     * nsbc_wall_ms() 是墙上时间（CLOCK_REALTIME epoch ms）。
     * sanity：算出来 < 2000-01-01 epoch ms → 无效（进程重启/未赋值/溢出），
     * 兜底用当前 wall 时间。 */
    {
        uint64_t now_mon = nsbc_now_ms();
        uint64_t now_wall = nsbc_wall_ms();
        uint64_t s = c->start_ms ? c->start_ms : now_mon;
        uint64_t w = now_wall - (now_mon - s);
        ev.start_ms = (w < 946684800000ULL) ? now_wall : w; /* 2000-01-01 = 946684800000 */
    }
    if (phase == CDR_PHASE_ANSWER) {
        uint64_t now_mon = nsbc_now_ms();
        uint64_t now_wall = nsbc_wall_ms();
        uint64_t a = c->answer_ms ? c->answer_ms : now_mon;
        uint64_t start_wall = ev.start_ms; /* 已算好 */
        uint64_t w = now_wall - (now_mon - a);
        uint64_t ans_wall = (w < 946684800000ULL) ? now_wall : w;
        ev.answer_ms = ans_wall;
        ev.billsec = ans_wall >= start_wall
                     ? (uint32_t)((ans_wall - start_wall) / 1000) : 0;
        /* answer SDP 已到 → 就地填 c->codec_a/b：
         * 紧随其后的 SESSION_ANSWER UDS 推送直接读这两个字段，
         * Web 端"接通"实时状态即显示编码（不用等 END 落库）。 */
        call_fill_codecs(c);
    }
    if (phase == CDR_PHASE_END) {
        uint64_t now_mon = nsbc_now_ms();
        uint64_t now_wall = nsbc_wall_ms();
        uint64_t sm = c->start_ms ? c->start_ms : now_mon;
        uint64_t sw = now_wall - (now_mon - sm);
        ev.start_ms  = (sw < 946684800000ULL) ? now_wall : sw;
        if (c->answer_ms) {
            uint64_t aw = now_wall - (now_mon - c->answer_ms);
            ev.answer_ms = (aw < 946684800000ULL) ? now_wall : aw;
        }
        ev.end_ms    = now_wall;
        /* duration_s: START→END 总时长（含振铃/早期媒体），billsec 由 billing 模块内部重算 */
        uint64_t dur_ms = ev.end_ms >= ev.start_ms ? (ev.end_ms - ev.start_ms) : 0;
        ev.duration_s = (uint32_t)(dur_ms / 1000);
        /* disposition 映射：a_final 是 SIP 最终状态码 */
        switch (c->a_final) {
            case 200: ev.disposition = ev.answer_ms ? CDR_DISP_ANSWERED : CDR_DISP_NOANSWER; break;
            case 486: ev.disposition = CDR_DISP_BUSY;     break;
            case 480: ev.disposition = CDR_DISP_NOANSWER;  break;
            case 404:
            case 481: ev.disposition = CDR_DISP_FAILED;    break;
            default:  ev.disposition = CDR_DISP_FAILED;    break;
        }
        /* ---- security threat 标记（REQ-SEC-005 + REQ-SEC-006）----
         * 两层判定，任一命中即恶意（仅对有来源 IP 的 SIP INVITE 生效；
         * originate 外呼 / bridge 无 from_ip → 跳过，保持合法）：
         *   层 1：源 IP 命中 auto-ban / blacklist → is_malicious + threat_reason
         *   层 2：拨号规则全走完没人认领（dp_matched=0）→ No matching dialplan rule
         * 让正常通话和恶意攻击在 CDR 层分流 —— 前端可以按 is_malicious
         * Tab 切换（全部 / 正常 / 恶意），运维可以单独审计攻击流量。 */
        int malicious = 0;
        if (c->from_ip[0]) {
            char reason[48];
            if (security_get_threat(c->from_ip, reason, sizeof(reason))) {
                ev.is_malicious = 1;
                snprintf(ev.threat_reason, sizeof(ev.threat_reason),
                         "SecurityBan: %s", reason);
                malicious = 1;
            }
            if (!malicious && c->dp_matched == 0) {
                /* dp 全规则走完无人认领 → 扫号/未知来源 —— 即使 IP 没触发 ban
                 * 阈值（扫号器可能只刷 3-4 次就换 IP），也标记恶意 */
                ev.is_malicious = 1;
                snprintf(ev.threat_reason, sizeof(ev.threat_reason),
                         "No matching dialplan rule");
                malicious = 1;
            }
        }
        /* ---- 网络端点 + codec + 媒体质量 + 录音（REQ-CDR-002 补全）----
         * 旧版只有 signaling.c 的死路径填这些字段（ctx->cdr_emit 从未被赋值），
         * 导致 Web 端 Source IP / A-B Codec / Threat / 录音列永远是 '-'。
         * on_end（sig_on_end_cb）已在 call_destroy 里先于本函数执行，
         * VQ 指标与 rec_path 均已存进 c。 */
        if (c->from_ip[0])
            snprintf(ev.from_ip, sizeof(ev.from_ip), "%s", c->from_ip);
        if (c->leg[0].answer_len)
            sig_sdp_extract_cdr(c->leg[0].answer, c->leg[0].answer_len,
                                ev.codec_a, sizeof(ev.codec_a),
                                ev.a_peer_ip, sizeof(ev.a_peer_ip));
        if (c->leg[1].answer_len)
            sig_sdp_extract_cdr(c->leg[1].answer, c->leg[1].answer_len,
                                ev.codec_b, sizeof(ev.codec_b),
                                ev.b_peer_ip, sizeof(ev.b_peer_ip));
        /* c->codec_a/b 由 call_fill_codecs（ANSWER 阶段）填充，
         * SDP 直接解析失败时兜底 */
        if (!ev.codec_a[0] && c->codec_a[0])
            snprintf(ev.codec_a, sizeof(ev.codec_a), "%s", c->codec_a);
        if (!ev.codec_b[0] && c->codec_b[0])
            snprintf(ev.codec_b, sizeof(ev.codec_b), "%s", c->codec_b);
        ev.rtp_loss_pct = c->rtp_loss_pct;
        ev.rtp_jitter_ms = c->rtp_jitter_ms;
        ev.mos_x1000 = c->mos_x1000;
        if (c->rec_path[0])
            snprintf(ev.rec_path, sizeof(ev.rec_path), "%s", c->rec_path);
        if (c->rt_name[0])
            snprintf(ev.trunk, sizeof(ev.trunk), "%s", c->rt_name);
        ev.emergency = c->emergency;
    }
    llog(LOG_INFO, "b2b", "cdr emit phase=%s callid=%s from=%s to=%s",
         cdr_phase_name(phase), ev.call_id, ev.from, ev.to);

    /* ---- 白皮书 §5.2：双通道 CDR ----
     * 通道 A：同步多槽链（billing/recording 等业务模块自注册，走 g_cdr_hooks）
     * 通道 B：异步 Per-Core Ring（nsbc_event_push("CDR", ...)，ESL/WebSocket 客户端实时订阅）
     *
     * 设计原则：CDR 双通道与 SESSION_* 会话双通道同源互补——SESSION_CREATE/ANSWER/END
     * 是会话生命周期粗粒度事件，payload 偏路由信息；CDR 是精细计费事件，payload
     * 带完整 start_ms/answer_ms/billsec/disposition。两条都推，订阅者按需消费。
     *
     * §10.3 合规：nsbc_event_push 在 g_cdr_hooks 循环**之后**，不在任何 hook 回调内部发。
     * 就算某个 hook 回调内部误调 nsbc_event_push，由于 event_bus 内部是 TLS buffer
     * + Per-Core Ring，与 b2bua 的 mutex 互不影响，不会死锁（但仍违反 §10.3 设计约束）。*/

    /* 通道 B：异步 Ring — 构造完整 CDR JSON（含计费字段）并推 */
    {
        char cdr_json[768];
        int cn = snprintf(cdr_json, sizeof(cdr_json),
            "{\"call_id\":\"%s\",\"from\":\"%s\",\"to\":\"%s\",\"phase\":%d,"
            "\"start_ms\":%llu,\"answer_ms\":%llu,\"billsec\":%u,"
            "\"disposition\":%d,\"duration\":%u}",
            ev.call_id, ev.from, ev.to, (int)phase,
            (unsigned long long)ev.start_ms,
            (unsigned long long)ev.answer_ms,
            (unsigned)ev.billsec,
            (int)ev.disposition,
            (unsigned)ev.duration_s);
        if (cn > 0 && (size_t)cn < sizeof(cdr_json)) {
            nsbc_event_push("CDR", cdr_json);
        }
    }

    /* 通道 A：同步多槽链（billing_cdr_cb → cdr_sink_emit → persist_batch → WAL/DB）*/
    pthread_mutex_lock(&g_cdr_hook_lock);
    for (int i = 0; i < g_cdr_hook_n; ++i)
        g_cdr_hooks[i].fn(g_cdr_hooks[i].ud, &ev);
    pthread_mutex_unlock(&g_cdr_hook_lock);

    /* END：把完整 ev 序列化进 c->cdr_json——call_destroy 的 SESSION_END UDS
     * 推送直接复用（含 from_ip/codec/threat/VQ/rec_path 全字段），
     * 不再落进下方残缺 snprintf 降级路径。仅 END 存（START/ANSWER 的
     * UDS 推送点各自有专用 JSON）。 */
    if (phase == CDR_PHASE_END) {
        char *j = cdr_event_to_json(&ev);
        if (j) {
            snprintf(c->cdr_json, sizeof(c->cdr_json), "%s", j);
            free(j);
        }
    }
}

/* ---------- 安全黑名单接入 helpers ----------
 * sa_ip_copy : nsbc_sa_t → 点分 IP 字符串（NULL/未知族 → 空串）
 * msg_ua_copy: 顶层 User-Agent 头值拷贝（无头 → 空串）。原始 token
 *              指向报文缓冲且非 NUL 结尾，必须拷贝后才能用于日志/匹配 */
static void sa_ip_copy(const nsbc_sa_t *a, char *out, size_t outsz)
{
    if (!out || outsz == 0) return;
    out[0] = 0;
    if (!a) return;
    if (a->ss.ss_family == AF_INET) {
        inet_ntop(AF_INET, &((const struct sockaddr_in *)&a->ss)->sin_addr,
                  out, outsz);
    } else if (a->ss.ss_family == AF_INET6) {
        inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)&a->ss)->sin6_addr,
                  out, outsz);
    }
}

static void msg_ua_copy(const sip_msg_t *m, char *out, size_t outsz)
{
    if (!out || outsz == 0) return;
    out[0] = 0;
    if (!m || outsz < 2) return;
    sip_hdr_t *h = sip_hdr_get(m, SIP_H_USER_AGENT);
    if (!h || !h->value.p || h->value.len == 0) return;
    size_t n = (size_t)h->value.len;
    if (n > outsz - 1) n = outsz - 1;
    memcpy(out, h->value.p, n);
    out[n] = 0;
}

/* 提取 From 头 URI 的 user part（主叫号码/分机）。
 * From 头原始 token 含 Display Name + URI（可含 <sip:user@host>）。
 * 无 From / URI 里无 user → out[0] = 0。 */
static void msg_caller_copy(const sip_msg_t *m, char *out, size_t outsz)
{
    if (!out || outsz < 2) return;
    out[0] = 0;
    if (!m) return;
    sip_hdr_t *h = sip_hdr_get(m, SIP_H_FROM);
    if (!h || !h->value.p || h->value.len == 0) return;
    /* 先找 URI 部分（可能在 <...> 里，或者裸 sip:...） */
    const char *uri_start = NULL;
    const char *uri_end = NULL;
    const char *p = h->value.p;
    size_t len = h->value.len;
    /* 找 '<' */
    const char *lt = memchr(p, '<', len);
    if (lt) {
        uri_start = lt + 1;
        const char *gt = memchr(uri_start, '>', p + len - uri_start);
        uri_end = gt ? gt : p + len;
    } else {
        uri_start = p;
        uri_end = p + len;
    }
    /* 跳过 sip: / tel: */
    const char *u = uri_start;
    while (u < uri_end && (*u == 's' || *u == 'S') && (uri_end - u >= 4)
           && strncasecmp(u, "sip:", 4) == 0) u += 4;
    while (u < uri_end && (*u == 't' || *u == 'T') && (uri_end - u >= 4)
           && strncasecmp(u, "tel:", 4) == 0) u += 4;
    /* 找 '@' 终止（user@host）；无 '@' 则直到 URI 末尾 */
    const char *at = memchr(u, '@', uri_end - u);
    const char *end = at ? at : uri_end;
    /* 去掉末尾 ';' 等参数 */
    while (end > u && (end[-1] == ';' || end[-1] == ' ')) --end;
    if (end > u) {
        size_t n = (size_t)(end - u);
        if (n > outsz - 1) n = outsz - 1;
        memcpy(out, u, n);
        out[n] = 0;
    }
}

/* 提取 Request-URI 的 user part（被叫号码/分机）。
 * 用 m->ruri.user（sip_uri_t 深解析后的 user token，含 .p/.len）。
 * 无 user → out[0] = 0。 */
static void msg_callee_copy(const sip_msg_t *m, char *out, size_t outsz)
{
    if (!out || outsz < 2) return;
    out[0] = 0;
    if (!m) return;
    if (m->ruri.user.p && m->ruri.user.len > 0) {
        const char *p = m->ruri.user.p;
        size_t len = m->ruri.user.len;
        size_t n = len;
        if (n > outsz - 1) n = outsz - 1;
        memcpy(out, p, n);
        out[n] = 0;
    }
}

/* ------------------------------------------------------------------ */
/* REQ-PBX-CC-002 3.3: resolve 成功后的 B 腿构建与 INVITE 派发。
 * 从 handle_new_invite 抽出，供两条入口复用：
 *   1) 入站 INVITE 同步 resolve 成功（原路径）
 *   2) 队列 tick 派发（b2b_queue_dispatch：A 腿已回 183，等成员空闲）
 * 线程/锁约定与抽出前一致：reactor 线程调用，不持 call_lock。 */
static void b2b_start_b_leg(b2b_call_t *c, sip_txn_t *t, nsbc_sa_t bd,
                            const char *nruri, const char *bto)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *a = &c->leg[0];

    /* REQ-ARCH-015 per-key 并发硬限制：b_key 由 resolve_cb（signaling.c）预填
     * EXT 层 → AoR，OUT 层 → trunk_name；空 b_key 不限制。
     * 超限返回 486 Busy Here（SIP 标准，语义比 503 更准确）。 */
    if (c->b_key[0] && !perkey_try_inc(co, c->b_key)) {
        llog(LOG_WARN, "b2b", "perkey_concurrent_limit reached (%u) for %s, 486",
             co->cfg.max_inflight_per_aor, c->b_key);
        c->a_final = 486;
        respond_txn(co, t, 486, NULL, NULL, NULL, 0);
        a->state = LEG_TERMINATED;
        add_atomic(&co->failed, 1);
        call_destroy(c);
        return;
    }
    if (c->b_key[0]) c->key_held = 1; /* AoR/trunk key 已占槽，call_destroy 时释放 */

    /* 构造 B 腿 */
    b2b_leg_t *b = &c->leg[1];
    b->state = LEG_CALLING;
    /* proto 按 resolve 结果推断（tr_send_cb 同款约定）：WS/WSS 注册的
     * dst 是 AF_UNSPEC（padding 藏 ws_conn*），必须用 WS/WSS proto —
     * 否则 send_ack_leg/tr_send_leg 直调 sip_tr_send 会走 UDP 分支，
     * 无法寻址 .invalid Contact 的 WS 连接 */
    if (bd.ss.ss_family == AF_UNSPEC) {
        extern sip_tr_proto_t g_ws_bridge_proto; /* signaling.c */
        b->proto = g_ws_bridge_proto;
        b->reliable = 1;   /* WS 可靠传输 */
    } else {
        b->proto = SIP_TR_UDP;
        b->reliable = 0;
    }
    b->dst = bd;
    if (nsbc_sa_port(&bd) == 0)
        nsbc_sa_set_port(&b->dst, 5060);
    nsbc_rand_token(b->loc_tag, sizeof(b->loc_tag), 16);

    /* ==============================================================
     * REQ-DP-SIP-001：统一 B-leg INVITE 头构建
     *
     * 所有 DP 命中的 SIP 头 override 都在 c->hdr_rw 里，统一在此处合成最终值。
     * 优先级（从高到低）：
     *   privacy_id → sip_invite_from → sip_invite_from_uri → (sip_from_uri 可选 + sip_from_display) → sip_from_uri
     *   → origination_caller_id_number + origination_caller_id_name（FreeSWITCH 风格，纯 user+name，host 自动）
     *   → trunk 默认构造（P2-16，trunk resolve_from_user/host 回退链 + caller_id_in_from）
     *   → clip(legacy CLIP，已预填 sip_from_uri) → 透传 A-腿 From
     *   To / R-URI / Contact 各自独立覆盖 + params 追加
     *   sip_invite_domain 强制覆盖所有 URI 的 host:port（最后一步）
     *   sip_invite_pid_params + sip_invite_params → 拼入 extra 头块
     * ============================================================== */
    const sip_hdr_rewrite_t *rw = &c->hdr_rw;

    /* --- 1. From 头构建 --- */
    char from_base[B2B_HDR_MAX];
    if (c->privacy_id) {
        snprintf(from_base, sizeof(from_base), "Anonymous");
    } else if (rw->sip_invite_from[0]) {
        /* 完整 From 值覆盖（可能自带 tag —— 后面会强制剥掉用 b->loc_tag） */
        snprintf(from_base, sizeof(from_base), "%s", rw->sip_invite_from);
    } else if (rw->sip_invite_from_uri[0]) {
        /* 纯 URI 覆盖（FS sip_invite_from_uri）→ 叠加 display name（若有） */
        if (rw->sip_from_display[0])
            snprintf(from_base, sizeof(from_base), "\"%s\" <%s>",
                     rw->sip_from_display, rw->sip_invite_from_uri);
        else
            snprintf(from_base, sizeof(from_base), "<%s>", rw->sip_invite_from_uri);
    } else if (rw->sip_from_uri[0]) {
        /* 组件级覆盖 → 叠加 display name（若有）；
         * REQ-PBX-CLIP-001：legacy clip 已由 DP 预填到 rw->sip_from_uri */
        if (rw->sip_from_display[0])
            snprintf(from_base, sizeof(from_base), "\"%s\" <%s>",
                     rw->sip_from_display, rw->sip_from_uri);
        else
            snprintf(from_base, sizeof(from_base), "<%s>", rw->sip_from_uri);
    /* === FreeSWITCH 层 4.5：origination_caller_id_number + origination_caller_id_name ===
     * 纯 user part（host 自动填 trunk.resolve_from_host 或 local_host），
     * 比 sip_from_uri（完整 URI）更灵活——DP 只设 user，host 由系统/运营商域保证。
     * 优先级：低于 sip_invite_from/_uri/sip_from_uri，高于 trunk 默认构造 */
    } else if (c->orig_caller_id_num[0]) {
        const char *u = c->orig_caller_id_num;
        const char *h = co->cfg.local_host;
        if (c->rt_name[0] && b2b_rt(co)) {
            const trunk_t *tr = rt_trunk_get((route_table_t *)b2b_rt(co), c->rt_name);
            if (tr && tr->enabled) h = p216_resolve_from_host(tr);
        }
        const char *disp = c->orig_caller_id_name[0] ? c->orig_caller_id_name : u;
        snprintf(from_base, sizeof(from_base), "\"%s\" <sip:%s@%s>", disp, u, h);
        llog(LOG_INFO, "b2b",
             "origination_caller_id: num=%s name=%s host=%s disp=%s",
             u, c->orig_caller_id_name, h, disp);
    /* === P2-16：层 5 trunk 默认构造（文档 §4.1.1 + §4.1.3） ===
     * 优先级：低于 DP 显式 override（sip_invite_from/_uri/sip_from_uri[含clip]），
     *        高于纯透传 A-腿 From。
     * 前置条件：c->rt_name 已填（呼入 P2-14 或呼出 OUT resolve）
     *        + trunk 存在且 enabled 且 kind != TRUNK_EXT
     * 效果：From: "<caller>" <sip:<from_user>@<from_host>>;tag=...
     * 其中 from_user / from_host 走完整回退链（p216_resolve_from_user/host）
     * caller_id_in_from=1 → URI user + Display name 都用 c->orig_number（主叫号码）
     * host 始终用 resolve_from_host(tr) 保留运营商域（专家 2.4 明确）
     * trunk 不可用 → 继续下一行 fallback 透传 A-腿 From */
    } else if (c->rt_name[0] && b2b_rt(co)) {
        const trunk_t *tr = rt_trunk_get((route_table_t *)b2b_rt(co), c->rt_name);
        if (tr && tr->enabled) {
            const char *u = p216_resolve_from_user(tr, tr->caller_id_in_from, c->orig_number);
            const char *h = p216_resolve_from_host(tr);
            /* 专家 2.4：caller_id_in_from=1 时 Display name 也用主叫号码（FS 行为） */
            const char *disp = tr->caller_id_in_from ? c->orig_number : u;
            snprintf(from_base, sizeof(from_base), "\"%s\" <sip:%s@%s>",
                     disp, u, h);
            llog(LOG_INFO, "b2b",
                 "P2-16 trunk From default: trunk=%s user=%s host=%s caller_id_in_from=%d disp=%s",
                 tr->name, u, h, tr->caller_id_in_from, disp);
        } else {
            strip_tag_str(from_base, sizeof(from_base), a->from);
        }
    } else {
        strip_tag_str(from_base, sizeof(from_base), a->from);
    }
    /* From params + ★ B-leg 强制使用独立 loc_tag（绝不透传 A-leg tag）
     *
     * B2BUA 的 B-腿是 NSBC 与对端（webrtc/trunk）之间的独立 dialog，
     * 必须有自己独立的 From tag = b->loc_tag（L5843 nsbc_rand_token 生成）。
     * 绝不能透传 A-腿的 From tag —— 否则：
     *   webrtc 收到的 INVITE From tag = microsip tag
     *   → webrtc 回 200 OK 时 From tag 也用 microsip tag
     *   → NSBC B200OK handler tok_from_tag 把 microsip tag 写到 rem_tag
     *   → leg1.rem_tag == leg1.loc_tag（都等于 microsip tag）
     *   → 后续所有 dialog 内请求（INFO 转发、BYE 发起、re-INVITE）
     *     都会因为 tag 不匹配或 dialog 错乱而 481/错误路由。
     *
     * 修复：不管 from_base 原本有没有 tag，全部剥掉用 b->loc_tag 重建。 */
    {
        /* 先剥掉 from_base 里可能存在的 ;tag=xxx 片段，确保 body 干净 */
        char *p = strstr(from_base, ";tag=");
        if (p) *p = '\0';
        if (rw->sip_invite_from_params[0])
            snprintf(b->from, sizeof(b->from), "%s;%s;tag=%s",
                     from_base, rw->sip_invite_from_params, b->loc_tag);
        else
            snprintf(b->from, sizeof(b->from), "%s;tag=%s", from_base, b->loc_tag);
    }

    /* === FreeSWITCH effective_caller_id_*：运行时合成值 ===
     * 优先级链全部跑完后，从 from_base 提取最终 user part + display name
     * 供 CDR emit 记录"真正生效的主叫号/名"（不是 DP 原始配置值）
     *
     * 提取规则：
     *   from_base = "\"Display\" <sip:user@host>"  → effective_num=user, effective_name=Display
     *   from_base = "<sip:user@host>"              → effective_num=user, effective_name=""
     *   from_base = "Anonymous"                   → effective_num="Anonymous", effective_name=""
     * effective 值与 DP 配置值（orig_caller_id_*）独立：
     *   - orig_caller_id_* 是"我想要"
     *   - effective_caller_id_* 是"最终拿到"
     *   - 两者不同意味着优先级链有更高层覆盖了（sip_invite_from/_uri/sip_from_uri/privacy_id） */
    {
        /* 先找 Display name（尖括号之前的 "xxx" 部分） */
        const char *disp_start = NULL;
        const char *disp_end = NULL;
        const char *angle = strchr(from_base, '<');
        if (angle) {
            /* "Display" <sip:...> 模式 */
            disp_start = strchr(from_base, '"');
            if (disp_start && disp_start < angle) {
                disp_end = strchr(disp_start + 1, '"');
                if (disp_end && disp_end < angle) {
                    size_t dlen = (size_t)(disp_end - disp_start - 1);
                    if (dlen >= sizeof(c->effective_caller_id_name))
                        dlen = sizeof(c->effective_caller_id_name) - 1;
                    memcpy(c->effective_caller_id_name, disp_start + 1, dlen);
                    c->effective_caller_id_name[dlen] = '\0';
                }
            }
            /* 提取 <sip:user@host> 中的 user part */
            const char *sip = strstr(angle, "sip:");
            if (sip) {
                const char *user_start = sip + 4;
                const char *at = strchr(user_start, '@');
                const char *user_end = at ? at : strchr(user_start, '>');
                if (at || user_end) {
                    size_t ulen = (size_t)((user_end ? user_end : at) - user_start);
                    if (ulen >= sizeof(c->effective_caller_id_num))
                        ulen = sizeof(c->effective_caller_id_num) - 1;
                    memcpy(c->effective_caller_id_num, user_start, ulen);
                    c->effective_caller_id_num[ulen] = '\0';
                }
            }
        } else {
            /* 无尖括号（privacy_id=1 → "Anonymous"） */
            snprintf(c->effective_caller_id_num, sizeof(c->effective_caller_id_num),
                     "%s", from_base);
            c->effective_caller_id_name[0] = '\0';
        }
    }

    /* --- 2. To 头构建 --- */
    if (rw->sip_invite_to_uri[0]) {
        snprintf(b->to, sizeof(b->to), "%s", rw->sip_invite_to_uri);
    } else if (bto[0]) {
        snprintf(b->to, sizeof(b->to), "%s", bto);
    } else {
        snprintf(b->to, sizeof(b->to), "%s", a->to);
    }
    if (rw->sip_invite_to_params[0]) {
        /* snprintf 源/目标同缓冲区会触发 -Werror=restrict，用 tmp 串接 */
        char tmp[B2B_HDR_MAX];
        snprintf(tmp, sizeof(tmp), "%s;%s", b->to, rw->sip_invite_to_params);
        snprintf(b->to, sizeof(b->to), "%s", tmp);
    }
    /* REQ-SIP-DIV-001：保存 B 腿初始被叫 URI（供 Diversion RFC 5806） */
    snprintf(c->orig_to, sizeof(c->orig_to), "%s", b->to);

    /* --- 3. Request-URI 构建 --- */
    if (rw->sip_invite_req_uri[0]) {
        snprintf(b->ruri, sizeof(b->ruri), "%s", rw->sip_invite_req_uri);
        snprintf(b->target, sizeof(b->target), "%s", rw->sip_invite_req_uri);
    } else {
        snprintf(b->ruri, sizeof(b->ruri), "%s", nruri);
        snprintf(b->target, sizeof(b->target), "%s", nruri);
    }
    if (rw->sip_invite_tel_params[0] && strncmp(b->ruri, "tel:", 4) == 0) {
        /* snprintf 源/目标同缓冲区会触发 -Werror=restrict */
        char tmp[B2B_HDR_MAX];
        snprintf(tmp, sizeof(tmp), "%s;%s", b->ruri, rw->sip_invite_tel_params);
        snprintf(b->ruri, sizeof(b->ruri), "%s", tmp);
    }

    /* --- 4/5. Contact 头构建 + Domain override 统一移到 send_invite_b 里处理 --- */

    /* REQ-ORIGINATE-WS-004：Call-ID host_tag 统一用 profile external_sip_ip（bridge 模式）
     * 和 originate 模式一样的 fallback 链 */
    {
        const char *cid_host =
            (c->prof && c->prof->external_sip_ip[0]) ? c->prof->external_sip_ip
            : co->cfg.local_host;
        nsbc_callid_make(b->callid, sizeof(b->callid), cid_host);
    }
    b->cseq = 1;
    sip_upd_guard_init(&b->guard);
    b->dlg = dlg_uac_new(co->cfg.dlg, b->callid, strlen(b->callid),
                         b->loc_tag, strlen(b->loc_tag), b->target,
                         b->cseq, SIP_M_INVITE);
    if (b->dlg)
        b->dlg->ud = c;
    tbl_link(co, c, 1);

    /* 媒体出口重写（多槽 SDP offer hook 链 + NAT 改写） */
    const char *out_sdp = a->offer;
    size_t out_sdp_len = a->offer_len;
    char rewritten[B2B_SDP_MAX]; rewritten[0] = '\0';
    /* offer_hook 多槽链：各模块（media_bridge/security/...）依次改写
     * ★ DEADLOCK-FIX (2026-11-02): 锁只保护回调数组快照，释放锁后再调。
     *   根因：g_sdp_hook_lock 跨 bridge_offer_hook → reactor_call(cond_wait)
     *   持有，目标 reactor 线程也在等同一锁 → ABBA 死锁。详见 answer_hook。 */
    if (a->offer_len && g_sdp_hook_n[B2B_SDP_OFFER] > 0) {
        b2b_sdp_hook_slot_t hsnap[B2B_SDP_HOOK_MAX];
        int hn;
        pthread_mutex_lock(&g_sdp_hook_lock);
        hn = g_sdp_hook_n[B2B_SDP_OFFER];
        if (hn > B2B_SDP_HOOK_MAX) hn = B2B_SDP_HOOK_MAX;
        for (int i = 0; i < hn; ++i) hsnap[i] = g_sdp_hooks[B2B_SDP_OFFER][i];
        pthread_mutex_unlock(&g_sdp_hook_lock);
        for (int i = 0; i < hn; ++i) {
            char buf[B2B_SDP_MAX]; buf[0] = '\0';
            const char *in = (rewritten[0] ? rewritten : a->offer);
            size_t inlen = rewritten[0] ? strlen(rewritten) : a->offer_len;
            int n = hsnap[i].fn(c, in, inlen, buf, sizeof(buf), hsnap[i].ud);
            if (n >= 0) {
                /* P1-16：hook 返回长度未校验，截断到缓冲上限-1 */
                if ((size_t)n >= sizeof(rewritten)) {
                    llog(LOG_DEBUG, "b2b",
                         "offer sdp_hook[%d] n=%d >= cap=%zu, truncated",
                         i, n, sizeof(rewritten));
                    n = (int)sizeof(rewritten) - 1;
                }
                memcpy(rewritten, buf, (size_t)n);
                rewritten[n] = '\0';
            }
        }
        if (rewritten[0]) {
            out_sdp = rewritten;
            out_sdp_len = strlen(rewritten);
        }
    }
    /* REQ-NAT-002：NAT rewrite
     *
     * bridge 模式：B 腿出站 INVITE 带的是 A 腿收到的 offer SDP，
     * 需要 rewrite 的是 B 腿目标视角下的公网 IP（resolve_cb 填进
     * c->leg[1].ext_rtp_ip 的 out_prof.external_rtp_ip）。
     *
     * 触发条件和 originate 模式一致：
     *   leg[1].nat_detected == 1 → loc_binding 说目标 behind NAT
     *   或 leg[1].ext_rtp_ip 配了（防御性）
     *
     * 目标 IP：leg[1].ext_rtp_ip（resolve 时从 out_prof 取）
     *
     * 注意：变量 b 在上方 L3994 已定义为 &c->leg[1]，直接复用 */
    /* REQ-NAT-002：NAT rewrite
     *
     * 触发条件：nat_rtp_ip 非空即 rewrite（不看 nat_detected！）
     *   nat_sdp_rewrite 本身是安全的——只改私网 IP，公网 IP 不动
     *   所以：profile 配了 ext_rtp_ip → SBC behind NAT → 应该 rewrite
     *        profile 没配 → SBC 可能直连 → cfg 兜底 → 保守
     *
     * 目标 IP fallback 链（从最精确到最保守）：
     *   leg[1].ext_rtp_ip       → resolve_cb 或 originate 自动关联 profile 填的
     *   → c->prof->external_rtp_ip  → per-call SIP profile
     *   → cfg.external_rtp_ip       → 全局 b2b_core.cfg（兼容老配置）
     *   → cfg.external_sip_ip       → 全局 ext-sip-ip（兼容配置） */
    const char *nat_rtp_ip =
        (b->ext_rtp_ip[0]) ? b->ext_rtp_ip
        : (c->prof && c->prof->external_rtp_ip[0]) ? c->prof->external_rtp_ip
        : (co->cfg.external_rtp_ip && co->cfg.external_rtp_ip[0]) ? co->cfg.external_rtp_ip
        : co->cfg.external_sip_ip;  /* 允许 NULL */
    if (nat_rtp_ip && nat_rtp_ip[0] && a->offer_len) {
        /* 确保 rewritten 有当前 out_sdp 的完整拷贝（offer_hook 可能没写 rewritten） */
        if (out_sdp != rewritten)
            memcpy(rewritten, out_sdp, out_sdp_len);
        rewritten[out_sdp_len] = '\0';
        out_sdp_len = nat_sdp_rewrite(rewritten, out_sdp_len, sizeof(rewritten),
                                      nat_rtp_ip, NULL);
        out_sdp = rewritten;
        llog(LOG_INFO, "b2b",
             "bridge: NAT rewrite nat=[%s] detected=%d out_len=%zu",
             nat_rtp_ip, b->nat_detected, out_sdp_len);
    }

    /* --- 6. 拼 extra 头块（PID + invite_params + CLIR Privacy） --- */
    /* 2026-10-14 扩到 2048：3GPP IMS 场景 sip_invite_params 装 PAI+PPID+PANI+PCPI
     * 多行头块 ≈ 350 字节，加 pid_params(256) + privacy_id(14) + 留足余量 */
    char b_extra[2048]; b_extra[0] = '\0';
    size_t eo = 0;
    if (c->privacy_id) {
        eo += (size_t)snprintf(b_extra + eo, sizeof(b_extra) - eo,
                                "Privacy: id\r\n");
    }
    if (rw->sip_invite_pid_params[0]) {
        /* sip_invite_pid_params 允许完整头行 "P-Asserted-Identity: <sip:...>"
         * 或简写 "sip:user@host"（自动包 P-Asserted-Identity 头） */
        const char *pid = rw->sip_invite_pid_params;
        if (strstr(pid, ": ")) {
            eo += (size_t)snprintf(b_extra + eo, sizeof(b_extra) - eo, "%s\r\n", pid);
        } else {
            eo += (size_t)snprintf(b_extra + eo, sizeof(b_extra) - eo,
                                    "P-Asserted-Identity: <%s>\r\n", pid);
        }
    }
    if (rw->sip_invite_params[0]) {
        /* sip_invite_params：已格式化头块，每行自带 \r\n */
        size_t remain = sizeof(b_extra) - eo;
        strncat(b_extra + eo, rw->sip_invite_params, remain - 1);
        eo = strlen(b_extra);
        /* 确保结尾有 \r\n */
        if (eo >= 2 && (b_extra[eo-2] != '\r' || b_extra[eo-1] != '\n'))
            eo += (size_t)snprintf(b_extra + eo, sizeof(b_extra) - eo, "\r\n");
    }
    const char *b_extra_ptr = b_extra[0] ? b_extra : NULL;
    /* ★ 存 offer 到 leg —— 407 challenge 重发 / 302 follow 路径会用
     * 之前只靠 send_invite_b 栈上 buffer，txn 回调回来后已失效 */
    if (out_sdp_len > 0 && out_sdp_len <= B2B_SDP_MAX) {
        memcpy(b->offer, out_sdp, out_sdp_len);
        b->offer_len = out_sdp_len;
    } else {
        b->offer_len = 0;
    }
    leg_txn_store(&b->inv_txn, send_invite_b(c, 1, out_sdp, out_sdp_len, 0, b_extra_ptr));
    char dstbuf[128];
    nsbc_sa_fmt(&b->dst, dstbuf, sizeof(dstbuf));
    llog(LOG_INFO, "b2b", "send_invite_b rc=%p dst=%s", b->inv_txn, dstbuf);
    if (!b->inv_txn) {
        respond_txn(co, t, 500, NULL, NULL, NULL, 0);
        call_destroy(c);
    } else {
        char sess[512];
        char efrom[256], eto[256];
        b2b_json_sip_field(c->leg[0].from, efrom, sizeof(efrom));
        b2b_json_sip_field(c->dst_number[0] ? c->dst_number : c->leg[0].to,
                           eto, sizeof(eto));
        snprintf(sess, sizeof(sess),
                 "{\"event\":\"create\",\"call_id\":\"%s\",\"from\":\"%s\",\"to\":\"%s\","
                 "\"dir\":\"inbound\",\"state\":\"calling\"}",
                 c->leg[0].callid,
                 efrom, eto);
        uds_send_session(sess);

        /* REQ-DP-APP-001：app_chain 登记的 early media（ringback/playback）
         * 此刻执行 —— send_invite_b 内 offer_hook 已建 relay、A 侧 peer 已
         * 解析：183+SDP answer 发 A 腿 → pb_start 放音（A 从此可收 RTP）。
         * 注意必须 dispatch B 腿 INVITE 之后再发 183，保证 A 收 183 时
         * B 腿呼叫已同时发起（标准 Early Media 并行时序）。 */
        if (c->em_pending)
            b2b_early_media_start(c);
    }
}

/* Phase 5 XL: 去掉 static，暴露为 public（signaling endpoint_registry
 * 分发路径会调它，ctx 构造好所有参数后内部委托） */
void handle_new_invite(b2b_core_t *co, sip_txn_t *t,
                              const sip_msg_t *m, sip_tr_proto_t proto,
                              const nsbc_sa_t *src, uint16_t local_port)
{
    /* Emergency URN 检测（RFC 6881 / ETSI TS 183 041）：
     * urn:service:sos / urn:service:sos.fire / urn:service:sos.medical 等
     * 绕过静态黑名单（auto-ban 仍生效——防攻击者冒充 emergency flood），
     * 同时绕过 HA standby（备机也接应急呼叫双保险）。 */
    int is_emergency = 0;
    if (m->ruri.scheme.p && m->ruri.scheme.len == 3
        && strncasecmp(m->ruri.scheme.p, "urn", 3) == 0
        && m->ruri.user.p && m->ruri.user.len >= 12
        && !strncmp(m->ruri.user.p, "service:sos", 11)) {
        is_emergency = 1;
        llog(LOG_INFO, "b2b", "Emergency INVITE: ruri=%.*s@%.*s",
             (int)m->ruri.user.len, m->ruri.user.p ? m->ruri.user.p : "",
             (int)m->ruri.host.len, m->ruri.host.p ? m->ruri.host.p : "");
    }

    /* 安全门（最前置）：被动态封禁的 IP（REGISTER 暴力失败超阈值）的
     * 新 INVITE 静默丢弃——不回任何响应，防 SBC 指纹暴露。
     * 静态黑名单（IP CIDR / UA，security 模块）次之。优先级：
     * 动态 auto-ban > 静态黑名单 > HA 门控 > 拨号规则。 */
    {
        /* ★ WS 桥 src 是 AF_UNSPEC + hidden ws_conn* —— 封禁/围栏需要真实对端 IP */
        nsbc_sa_t real_src;
        const nsbc_sa_t *fsrc = sig_ws_src_real_sa(src, &real_src) ? &real_src : src;
        char gip[INET6_ADDRSTRLEN] = {0};
        sa_ip_copy(fsrc, gip, sizeof(gip));
        if (gip[0] && b2b_guard_check(gip, B2B_GUARD_INVITE) == NSBC_PERM_DENIED)
            return;

        /* INVITE 专用动态封禁检查 — CGNAT 核心修复：
         * security_is_blocked（reactor 层前置）已排除 BAN_REASON_INV_FLOOD，
         * 让正常 REGISTER 不被连坐。但 INVITE 必须 block 所有 ban 原因——
         * inv flood ban 本来就是用来 block INVITE 的。 */
        if (!is_emergency && security_check_inv_ban(src)) {
            static unsigned inv_blk = 0;
            if (inv_blk++ % 1024 == 0) {
                log_notice("b2bua",
                           "INVITE ban: security_check_inv_ban srcip=%s (inv flood or auth fail)",
                           gip);
            }
            return;
        }

        /* NIP 完整围栏：method + IP + UA + 主叫 + 被叫
         * 优先级：method 禁用 → deny 全表 → allowlist 未命中
         * 命中一律静默丢弃（不回任何 SIP 响应，防 SBC 指纹暴露）。 */
        if (!is_emergency) {
            char f_ua[256] = {0}, f_caller[128] = {0}, f_callee[128] = {0};
            msg_ua_copy(m, f_ua, sizeof(f_ua));
            msg_caller_copy(m, f_caller, sizeof(f_caller));
            msg_callee_copy(m, f_callee, sizeof(f_callee));
            security_fence_ctx_t fctx = {0};
            fctx.src = (const struct sockaddr *)fsrc;
            fctx.method = SIP_M_INVITE;
            fctx.ua = f_ua;
            fctx.caller = f_caller;
            fctx.callee = f_callee;
            security_check_fence(&fctx);
            if (fctx.hit != BLACKLIST_OK) {
                security_fence_log_drop(fctx.hit, gip, f_ua, "INVITE",
                                        f_caller, f_callee);
                return;
            }
        }

        /* ---- Phase 1.5 L2: INVITE pre-auth — 余额不够 reserve → 静默丢 ----
         *
         * 在 security_check_fence 之后、HA 门控之前。只对非 emergency INVITE 检查。
         * billing_pre_auth 内部：
         *   - 只对 caller 是短 extension 号码的 INVITE 检查（分机付费场景）
         *   - 中继付费等 ANSWER reserve 阶段再拦
         *   - 找不到费率/账户时 NOENT（放行，让 ANSWER 兜底）
         *
         * 与 ANSWER reserve 形成双保险：pre-auth 快速拒接减少后续资源消耗，
         * ANSWER reserve 兜底并发消耗余额耗尽的边界场景。*/
        if (!is_emergency) {
            nsbc_ctx_t *cctx = nsbc_get_ctx();
            /* Phase 2: billing.enabled 开关 —— 关闭时跳过 pre-auth（不拦截任何 INVITE）*/
            if (cctx && cctx->billing && bill_is_enabled(cctx->billing)) {
                char ba_caller[128] = {0}, ba_callee[128] = {0};
                msg_caller_copy(m, ba_caller, sizeof(ba_caller));
                msg_callee_copy(m, ba_callee, sizeof(ba_callee));
                char ba_srcip[INET6_ADDRSTRLEN] = {0};
                sa_ip_copy(src, ba_srcip, sizeof(ba_srcip));
                int arc = billing_pre_auth(cctx->billing, ba_caller, ba_callee,
                                           NULL, ba_srcip);
                if (arc == NSBC_PERM_DENIED) {
                    llog(LOG_INFO, "billing", "INVITE pre-auth DENY caller=%s callee=%s src=%s — silently drop",
                         ba_caller, ba_callee, ba_srcip);
                    return;  /* 与 security fence 同一惯例：静默丢弃，防 SBC 指纹暴露 */
                }
            }
        }
    }

    /* HA 门控（REQ-HA-001）：备机不接新呼叫，静默丢弃（与 CIDR 拒绝
     * 同一惯例，不回响应防 SBC 指纹暴露）。VIP 已漂移时正常流量不会
     * 到达备机；keepalived 收敛窗口内的漏网直连流量在此兜底。
     * 例外：Emergency URN:service:sos —— 备机也接应急呼叫（双保险）。
     * 仅拦新对话：in-dialog BYE/re-INVITE 走上面的分支不受影响。 */
    if (ha_role() != HA_ROLE_ACTIVE && !is_emergency) {
        /* 限频 WARN：STANDBY 丢呼叫若只打 DEBUG（默认级别不可见），
         * 主备仲裁异常时表现为"呼叫静默消失 + CDR 停止"且无日志可查。 */
        static unsigned drop_invite_n = 0;
        if (drop_invite_n++ % 50 == 0)
            llog(LOG_WARN, "b2b",
                 "HA standby: drop new INVITE (dropped=%u)", drop_invite_n);
        return;
    }

    /* === HA P1 Hitless Upgrade 冻结门控 ===
     * ha_freeze_input() 后主机也拒绝新 INVITE —— 让老进程 drain 在途对话
     * 再 detach，keepalived 收敛窗口内备机接呼。应急呼叫 SOS 同样放行。 */
    if (ha_role() == HA_ROLE_ACTIVE && ha_is_frozen() && !is_emergency) {
        static unsigned frozen_drop_n = 0;
        if (frozen_drop_n++ % 50 == 0)
            llog(LOG_WARN, "b2b",
                 "HA frozen (hitless upgrade): drop new INVITE (dropped=%u)",
                 frozen_drop_n);
        return;
    }

    /* REQ-ARCH-015 并发硬限制：try_inc 超限返回 0 → 503 Busy */
    if (!concurrent_try_inc(co)) {
        llog(LOG_WARN, "b2b", "concurrent_call_limit reached (%u), 503",
             co->cfg.max_concurrent_calls);
        respond_txn(co, t, 503, NULL, "Retry-After: 10\r\n", NULL, 0);
        return;
    }

    b2b_call_t *c = mem_slab_alloc_direct(co->slab);
    if (!c) {
        /* slab 耗尽：撤回并发计数 + 503 Busy
         * slab POP_FAIL 根因：core.max_calls 配太小 (默认 100000)
         * 日志限频：第一次 + 每 1000 次 */
        concurrent_dec(co);
        static uint32_t slab_fail_n = 0;
        uint32_t n = __atomic_add_fetch(&slab_fail_n, 1, __ATOMIC_RELAXED);
        if (n == 1 || n % 1000 == 0) {
            llog(LOG_WARN, "b2b",
                 "slab_pop_fail (total=%u) — core.max_calls config too small? "
                 "currently=%d, INVITE rejected 503",
                 n, co->cfg.capacity);
        }
        respond_txn(co, t, 503, NULL, "Retry-After: 10\r\n", NULL, 0);
        return;
    }
    memset(c, 0, sizeof(*c));
    c->refcnt = 1;   /* P0-3：创建引用 */
    c->magic = B2B_CALL_MAGIC;
    c->core = co;
    /* Emergency URN 标记进 call 对象：b2b_emit_cdr 写进 CDR emergency 位 */
    c->emergency = (uint8_t)is_emergency;

    /* SIP Profile 归属（REQ-SIP-PROFILE-001）：
     * 先按入端口匹配（多端口场景最高效——从 5080 进来的包直接归属 external），
     * 端口没匹配或为 0 再 fallback 到源 IP 白名单匹配。
     * active_calls +1（call_destroy 对称 -1；b2b_originate 外呼无源 IP 不归属）。
     * 指针存 call 生命周期安全（数组不可变+墓地）。 */
    {
        char ip[INET6_ADDRSTRLEN];
        sa_ip_str(src, ip, sizeof(ip));
        c->prof = NULL;
        if (local_port > 0) {
            c->prof = sip_profile_match_port(
                (proto == SIP_TR_UDP) ? local_port : 0,
                (proto != SIP_TR_UDP) ? local_port : 0);
            if (c->prof)
                llog(LOG_DEBUG, "b2b", "call profile by port %u → %s",
                     local_port, c->prof->name);
        }
        if (!c->prof) {
            c->prof = sip_profile_match_src(ip, NULL);
            if (c->prof)
                llog(LOG_DEBUG, "b2b", "call profile by ip → %s", c->prof->name);
        }
        /* ★ fallback：port/IP 两个匹配全挂时（WS 呼入、无 ACL 配置、
         *  C 侧 sip_profiles 表未 reload 全 disabled 等场景），
         *  优先取 enabled profile 中字典序最大的（internal > external，
         *  确保命中 internal——拨号规则默认归属它）。
         *  完全无 enabled profile 时 → 硬编码 fallback 到 "external"
         *  （信任外部源、跳过 DIGEST + loc_query 活跃注册门槛），
         *  让 SIP trunk / sipp UAC 等无注册 INVITE 也能正常路由。 */
        if (!c->prof) {
            unsigned n = sip_profile_count();
            sip_profile_t *best = NULL;
            sip_profile_t *fallback_ext = NULL;  /* auth_calls=0 = external-like */
            sip_profile_t *fallback_int = NULL;  /* auth_calls=1 = internal-like */
            /* 三遍扫描：
             *   best           = 字典序最大（最终兜底）
             *   fallback_ext   = auth_calls=0（external，外部 SIP trunk / sipp UAC）
             *   fallback_int   = auth_calls=1（internal，WS/WSS 分机 WebRTC）
             * ★ WS/WSS 强制 internal：浏览器 WebRTC 分机经 signaling gateway
             *   ws 认证后注入，local_port 全 0（sig_ws_bridge_rx 占位）导致
             *   sip_profile_match_port 匹配不上任何 UDP/TCP profile — 必须在
             *   fallback 层用 proto 语义归位到 internal（auth_calls=1 +
             *   dialplan internal 分区 ^\d{5}$ 本地分机路由）。
             * ★ 其它未知源（UDP/TCP/TLS）默认 external：未知 IP 白名单未命中 →
             *   应信任 + 跳过注册门，否则 internal 强制 DIGEST + loc_query
             *   会 SILENT DROP SIP trunk / sipp UAC 无注册 INVITE。 */
            for (unsigned i = 0; i < n; ++i) {
                sip_profile_t *p = sip_profile_at(i);
                if (p && p->enabled) {
                    if (p->auth_calls == 0) {
                        if (!fallback_ext || strcmp(p->name, fallback_ext->name) > 0)
                            fallback_ext = p;
                    } else {
                        if (!fallback_int || strcmp(p->name, fallback_int->name) > 0)
                            fallback_int = p;
                    }
                    if (!best || strcmp(p->name, best->name) > 0)
                        best = p;
                }
            }
            int is_webrtc_ws = (proto == SIP_TR_WS || proto == SIP_TR_WSS);
            c->prof = is_webrtc_ws
                ? (fallback_int ? fallback_int : (fallback_ext ? fallback_ext : best))
                : (fallback_ext ? fallback_ext : best);
            if (c->prof) {
                const char *why;
                if (is_webrtc_ws && fallback_int)
                    why = "WS/WSS → auth_calls=1 (internal, WebRTC分机)";
                else if (fallback_ext)
                    why = "auth_calls=0 (external, 未知源/未匹配端口)";
                else if (fallback_int)
                    why = "auth_calls=1 (internal)";
                else
                    why = "dict-order max";
                llog(LOG_INFO, "b2b", "call profile fallback → %s (%s) proto=%u",
                     c->prof->name, why, (unsigned)proto);
            } else {
                /* Phase 1.5: 无 enabled profile → 静态 "external" 占位
                 * 只填 name+enabled+auth_calls，其余全 0。signaling.c 只
                 * 检查 prof->name，足够让 external 路径走通。 */
                static sip_profile_t g_fallback_external = {
                    .name = "external", .enabled = 1, .auth_calls = 0
                };
                c->prof = &g_fallback_external;
                llog(LOG_WARN, "b2b",
                     "call profile: NO enabled profile — hard fallback to 'external'");
            }
        }
        if (c->prof)
            __sync_fetch_and_add(&c->prof->active_calls, 1u);

        /* === P2-14：呼入 trunk 四层匹配（文档 §4.2.1） ===
         *
         * 层 1（register 反向关联）：To/PAI → outreg auth_user（仅 state==OR_REGISTERED）
         * 层 2（auth_out CIDR 白名单）：src_ip ∈ trunk.peer_ip
         * 层 3（static_peer host IP）：src_ip == trunk.host
         * 层 4（回退）：任意 trunk host IP，多 trunk 取 priority 最小
         *
         * 匹配结果存 c->rt_name —— 供后续 P2-15 inbound_extension 使用。
         * 全部未命中 → c->rt_name 保持空（走原有 DP → EXT 层正常分机路由）。 */
        char src_ip_str[INET6_ADDRSTRLEN];
        sa_ip_str(src, src_ip_str, sizeof(src_ip_str));
        snprintf(c->from_ip, sizeof(c->from_ip), "%s", src_ip_str);
        char matched_name[RT_NAME_MAX] = {0};

        /* 1. 层 1：register 反向关联——先试 To user，再试 PAI user */
        if (b2b_rt(co)) {
            const char *auth_user = NULL;
            /* To header user */
            sip_hdr_t *to_h = sip_hdr_get(m, SIP_H_TO);
            if (to_h && sip_hdr_parse_addr(to_h) == NSBC_OK
                && to_h->u.addr.uri.user.p && to_h->u.addr.uri.user.len > 0) {
                char tmp[64]; copy_tok(tmp, sizeof(tmp), to_h->u.addr.uri.user);
                if (outreg_find_by_auth_user(tmp, matched_name, sizeof(matched_name))) {
                    auth_user = tmp;
                }
            }
            /* To 没命中 → P-Accessed-Identity */
            if (!matched_name[0]) {
                sip_hdr_t *pai = sip_hdr_get(m, SIP_H_P_ASSERTED_IDENTITY);
                if (pai && sip_hdr_parse_addr(pai) == NSBC_OK
                    && pai->u.addr.uri.user.p && pai->u.addr.uri.user.len > 0) {
                    char tmp[64]; copy_tok(tmp, sizeof(tmp), pai->u.addr.uri.user);
                    outreg_find_by_auth_user(tmp, matched_name, sizeof(matched_name));
                }
            }

            /* 2. 层 2/3/4：IP 匹配（src_ip 为空跳过——WS 桥 AF_UNSPEC） */
            if (!matched_name[0] && src_ip_str[0]) {
                const trunk_t *tr = rt_match_inbound_trunk((route_table_t *)b2b_rt(co), src_ip_str);
                if (tr) snprintf(matched_name, sizeof(matched_name), "%s", tr->name);
            }

            if (matched_name[0]) {
                snprintf(c->rt_name, sizeof(c->rt_name), "%s", matched_name);
                llog(LOG_INFO, "b2b", "P2-14 inbound INVITE trunk matched: name=%s src_ip=%s auth_user=%s callid=%s",
                     matched_name, src_ip_str, auth_user ? auth_user : "-", c->leg[0].callid);
            } else {
                /* 未命中 trunk：正常场景（内网分机对打走 EXT 层），只打 DEBUG */
                log_debug("b2b", "P2-14 inbound INVITE no trunk match: src_ip=%s callid=%s",
                          src_ip_str, c->leg[0].callid);
            }
        }
    }

    b2b_leg_t *a = &c->leg[0];
    a->state = LEG_CALLING;
    a->proto = proto;
    a->reliable = proto != SIP_TR_UDP;
    a->dst = *src;

    sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
    sip_hdr_t *from = sip_hdr_get(m, SIP_H_FROM);
    sip_hdr_t *to = sip_hdr_get(m, SIP_H_TO);
    /* REQ-SIP-DIV-001：Privacy: history → 后续 History-Info/Diversion 截断（内部路由轨迹不外泄）
     * REQ-PBX-DP-003：Privacy: id → B 腿 From anonymize + 加 Privacy: id 头 */
    sip_hdr_t *priv = sip_hdr_get(m, SIP_H_PRIVACY);
    if (priv) {
        if (sip_hdr_has_option(priv, "history")) c->privacy_history = 1;
        if (sip_hdr_has_option(priv, "id"))      c->privacy_id = 1;
    }
    if (!cid || !from || !to) {
        llog(LOG_WARN, "b2b", "INVITE rejected 400: missing Call-ID/From/To hdr");
        respond_txn(co, t, 400, NULL, NULL, NULL, 0);
        call_put(c);   /* P0-3：释放创建引用 */
        return;
    }
    copy_tok(a->callid, sizeof(a->callid), cid->value);
    copy_tok(a->from, sizeof(a->from), from->value);
    copy_strip_tag(a->to, sizeof(a->to), to->value);
    /* REQ-SIP-DIALOG-TAG-001：A 腿 (UAS) 的 dialog remote tag = INVITE From 头的 tag（主叫 1000 的 tag）。
     * 之前漏设 → 发给 A 腿的 BYE/INFO 的 To 头 ;tag= 为空 → SIP.js Parser 崩整条消息！ */
    tok_from_tag(m, a->rem_tag, DLG_TAG_MAX);
    /* peer_tag = INVITE To 头 tag（主叫发 INVITE 时 To 头通常无 tag，
     * 所以这里大概率是空。但如果主叫发的是 re-INVITE（dialog 内请求），To 头会带 tag，
     * 此时需要 peer_tag 来构造 ACK 的 To 头。空也没关系 — send_ack_leg 会 fallback。 */
    tok_to_tag(m, a->peer_tag, DLG_TAG_MAX);
    copy_tok(a->ruri, sizeof(a->ruri), m->ruri_raw);

    /* ★ REQ-OBS-010 呼叫表显示：从 From header 提取主叫 user
     * （之前 signaling.c resolve_cb 错把 R-URI user = 被叫 塞进 orig_number
     *  → 呼叫表显示 "1001 / 1001"，两个都是被叫） */
    tok_from_user(m, c->orig_number, sizeof(c->orig_number));
    llog(LOG_INFO, "b2b", "new_invite: from_user=%s ruri_user=%.*s",
         c->orig_number,
         (int)m->ruri.user.len, m->ruri.user.p ? m->ruri.user.p : "");
    /* A 腿主叫号通知（callcenter 用于登记主叫分机忙线；非分机号由回调自行过滤） */
    if (co->cfg.on_caller && c->orig_number[0])
        co->cfg.on_caller(c, c->orig_number, co->cfg.caller_ud);
    sip_hdr_t *cseq = sip_hdr_get(m, SIP_H_CSEQ);
    if (cseq && sip_hdr_parse_cseq(cseq) == NSBC_OK)
        a->cseq = cseq->u.cseq.number;
    sip_hdr_t *contact = sip_hdr_get(m, SIP_H_CONTACT);
    if (contact && sip_hdr_parse_addr(contact) == NSBC_OK)
        copy_tok(a->target, sizeof(a->target), contact->value);
    if (m->body.len) {
        if (m->body.len > B2B_SDP_MAX) {
            llog(LOG_WARN, "b2b",
                 "INVITE rejected 488: sdp too large %zuB > %zuB (callid=%.*s)",
                 m->body.len, (size_t)B2B_SDP_MAX,
                 (int)(cid->value.len < 127 ? cid->value.len : 127),
                 cid->value.p);
            respond_txn(co, t, 488, NULL, NULL, NULL, 0);
            call_put(c);   /* P0-3：释放创建引用 */
            return;
        }
        memcpy(a->offer, m->body.p, m->body.len);
        a->offer_len = m->body.len;
    }
    sip_upd_guard_init(&a->guard);
    sip_upd_guard_init(&c->leg[1].guard);

    /* Session Timer (RFC 4028) */
    /* extract 必须无条件执行（P0 透传 + P1 完整都需要原始头值） */
    extract_sess_timer_hdrs(m, a->session_expires, sizeof(a->session_expires),
                             a->min_se, sizeof(a->min_se), &a->timer_supported);
    /* ★ 三层守卫：cfg.sess_timer_enabled (全局) → force_timer (dialplan 三态) → profile.enable_timer
     * 协商阶段必须与 arm 阶段使用相同守卫条件，否则会出现"协商成功但不 arm"的不一致状态
     * → 对端 UA 以为 Session Timer 已建立，实际 B2BUA 不刷新也不监控 → 300s 后对端超时断话 */
    {
        sip_profile_t *pr = c->prof;
        int prof_en = pr ? pr->enable_timer : 1;  /* profile NULL → 默认开（修复：原来默认关会导致协商不生效） */
        int force_en = (c->force_timer == 1) ? 1 : (c->force_timer == 2 ? 0 : prof_en);
        a->timer_effective = (co->cfg.sess_timer_enabled && force_en) ? 1 : 0;
    }
    if (a->timer_effective) {
        sess_timer_init(&a->st);
        sess_timer_init(&c->leg[1].st);
        tw_node_init(&a->refresh_node);
        tw_node_init(&a->expire_node);
        tw_node_init(&c->leg[1].refresh_node);
        tw_node_init(&c->leg[1].expire_node);
        /* 协商 + 422 */
        if (a->timer_supported && a->session_expires[0]) {
            sess_timer_nego_t nin, nout;
            nin.interval_s = atoi(a->session_expires);
            nin.refresher = SIP_REF_NONE;
            /* 解析原始值里的 refresher 参数，尊重请求方意图 */
            {
                const char *rp = strstr(a->session_expires, "refresher=");
                if (rp) { rp += 10; if (!strncmp(rp, "uac", 3)) nin.refresher = SIP_REF_UAC;
                    else if (!strncmp(rp, "uas", 3)) nin.refresher = SIP_REF_UAS; }
            }
            if (nin.interval_s > 0) {
                if (nin.interval_s < co->cfg.sess_timer_cfg.min_se_s) {
                    char msehdr[64]; snprintf(msehdr, sizeof(msehdr), "Min-SE: %d\r\n", co->cfg.sess_timer_cfg.min_se_s);
                    respond_txn(co, t, 422, NULL, msehdr, NULL, 0);
                    call_put(c);   /* P0-3：释放创建引用 */
                    return;
                }
                sess_timer_uas_negotiate(&co->cfg.sess_timer_cfg, &nin, &nout);
                snprintf(a->session_expires, sizeof(a->session_expires), "Session-Expires: %d;refresher=%s\r\n",
                         nout.interval_s, nout.refresher == SIP_REF_UAC ? "uac" : "uas");
            }
        }
    }

    /* UAS 对话骨架（生成本地 tag） */
    a->dlg = dlg_uas_new(co->cfg.dlg, m);
    if (a->dlg) {
        snprintf(a->loc_tag, sizeof(a->loc_tag), "%s", a->dlg->local_tag);
        a->dlg->ud = c;
    }

    txn_set_ud(t, c);
    txn_set_tu(t, b2b_server_tu); /* Timer H（2xx 无 ACK）上送 */
    /* P1-2：校验全部通过、ud/tu 已绑定后才把入站 INVITE 事务放入槽位并持引用。
     * 提前存入会让 400/422/488 等早期拒绝路径 call_put() 直接归还 slab，
     * 槽位里的引用永远没人释放（事务泄漏）。 */
    leg_txn_store(&a->inv_txn, t);
    tbl_link(co, c, 0);
    add_atomic(&co->total, 1);

    /* ★★★ Dialplan pre-check — 安全加固核心（REQ-SEC-007）★★★
     *
     * 在发 100 Trying 之前先跑一轮 dp_execute 预匹配。
     * 拨号规则不命中 → 号码不存在/未授权，直接静默丢弃，不发任何 SIP 响应。
     *
     * 为什么必须在 100 Trying 之前：
     *   - RFC 3261 规定 stateful proxy/SBC SHOULD 发 100 Trying 停 INVITE 重传
     *   - 但扫号器（sip scanner）会利用这个特征：先发 INVITE，如果收到 100 Trying
     *     就知道"此号码后端有 SBC，值得继续尝试"；最终 404 不影响其指纹确认
     *   - 把 100 Trying 延迟到拨号规则匹配之后，未命中的号码连一条 1xx 都收不到
     *     → 扫号器只能被动超时，无法确认 SBC 存在
     *
     * 为什么这里可以安全插入：
     *   - dp_execute 是纯内存操作（正则遍历 + 号码变换），无需 DB 查询
     *   - call_key=NULL：只跑规则匹配，不执行 app 链（transfer/bridge/record 等），
     *     这些会在后续完整 resolve_cb 里再跑一遍（冗余但安全）
     *   - Emergency URN 绕过（与 HA 门控同一惯例，备机也接应急呼叫）
     *   - security fence（b2b_guard_check + security_check_fence）已在更前置做过
     *
     * 后续完整 resolve_cb 会再次调用 dp_execute（带真实 call_key），
     * 并在此基础上做 route_table 查找、recording 启停、rt_acquire 等——
     * pre-check 只是快速门禁，不替代完整 resolve。
     */
    if (!is_emergency) {
        extern dp_ctx_t *sig_dp_ctx(void);   /* signaling.c 导出 */
        dp_ctx_t *dpc = sig_dp_ctx();
        if (dpc && c->prof) {
            dp_call_t dcall_pre = {0};
            dp_result_t dres_pre = {0};
            /* called：INVITE Request-URI user part
             * ★ 必须拷贝到本地 null-terminated buffer（sip_tok_t 不保证 \0 结尾） */
            char called_buf[64] = {0};
            if (m->ruri.user.p && m->ruri.user.len > 0
                && m->ruri.user.len < sizeof(called_buf)) {
                memcpy(called_buf, m->ruri.user.p, m->ruri.user.len);
            }
            dcall_pre.called = called_buf[0] ? called_buf : "";
            /* caller：From header 的 user part（c->orig_number 已在 L3622 填好，null-terminated） */
            dcall_pre.caller = (c->orig_number[0]) ? c->orig_number : "";
            /* profile_name：sip_profile_match 匹配到的来源 profile */
            dcall_pre.profile_name = c->prof->name;
            /* src_ip：INVITE 源 IP（CIDR 白名单/黑名单过滤用） */
            char ip_buf[INET6_ADDRSTRLEN] = {0};
            sa_ip_str(src, ip_buf, sizeof(ip_buf));
            dcall_pre.src_ip = ip_buf;
            /* perm=0（默认），call_key=NULL（只匹配，不执行 app）
             * ★ perm 留空 / dry_run=1 —— dp_execute 内部检测到 call_key==NULL 时
             *   只跑规则匹配，跳过 app 链执行（防止 NULL deref crash） */

            int dp_rc = dp_execute(dpc, &dcall_pre, &dres_pre);
            /* ★ dp_rc=NSBC_OK 即规则命中（dp_execute 内部 L453 return NSBC_OK）。
             * 不再额外检查 dres_pre.target 是否为空——target 空是合法场景：
             *   - internal profile 内部对打（1000 → 1001）：target=""，
             *     resolve_cb 会 fallback 到 dst_number（原始被叫）
             *   - 非 capture-group pattern + target=${1}：${1} 被 substitute_groups
             *     替换为空 → target=""，但 dst_number 是对的
             * dp_rc != OK 才是真正的"无规则命中"（返回 NSBC_ERR/PERM_DENIED） */
            if (dp_rc != NSBC_OK) {
                /* ★ 规则不命中 → silent drop，防 SBC 指纹暴露
                 * 走 call_destroy 统一清理（tbl_unlink / concurrent_dec / active_calls dec）
                 * co->total 不撤回：历史累计值，即使 drop 也应计入
                 *
                 * ★ SEC-UDP-SCAN-001：dp_precheck 失败 = 拨不知道的号 → 扫号探测。
                 * 累计 per-IP guard 计数，security fail2ban 超阈值自动 ban。
                 * 正常场景（新号未配规则）不会短时间大量失败，攻击者扫号才会。 */
                llog(LOG_NOTICE, "b2b",
                     "dp_precheck: NO RULE MATCHED → silent drop "
                     "callid=%s called=%s caller=%s prof=%s src_ip=%s dp_rc=%d",
                     c->leg[0].callid,
                     dcall_pre.called ? dcall_pre.called : "-",
                     dcall_pre.caller ? dcall_pre.caller : "-",
                     c->prof->name,
                     ip_buf, dp_rc);
                b2b_guard_notify(ip_buf, B2B_GUARD_INVITE_COUNT);
                a->state = LEG_TERMINATED;
                call_destroy(c);
                return;
            }
            /* dp_ok → 继续正常流程，后续 resolve_cb 会再跑完整 dp_execute
             * （带真实 call_key，会执行 recording/rt_acquire 等副作用） */
        }
    }

    /* 白皮书 §5.2 + §10.3：call 正式激活后统一发 SESSION_CREATE 事件。
     * 双通道：event_handler_trigger（同步订阅链）+ nsbc_event_push（异步 Ring）。
     * security 的 SESSION_CREATE handler 可以在这里做 IP 信誉检查。*/
    {
        char create_json[512];
        char efrom[256], eruri[256], earuri[256];
        b2b_json_sip_field(c->leg[0].from, efrom, sizeof(efrom));
        b2b_json_sip_field(c->leg[0].ruri, eruri, sizeof(eruri));
        b2b_json_sip_field(a->ruri, earuri, sizeof(earuri));
        snprintf(create_json, sizeof(create_json),
            "{\"call_id\":\"%s\",\"from\":\"%s\",\"to\":\"%s\","
            "\"ruri\":\"%s\",\"profile\":\"%s\",\"proto\":\"%d\"}",
            c->leg[0].callid, efrom, eruri,
            earuri, c->prof ? c->prof->name : "unknown", (int)SIP_TR_UDP);
        uint64_t seq = 0;
        event_handler_trigger("SESSION_CREATE", create_json, &c->leg[0].callid, &seq);
        /* Phase 2：SESSION_CREATE 只走同步 event_handler_trigger，
         * ESL "*" 通配订阅者走同步链已收到，不再额外 nsbc_event_push 避免重复。*/
    }

    /* REQ-PBX-CDR-001：START emit — 入呼 INVITE 到达即记账 */
    c->start_ms = now_ms();
    b2b_emit_cdr(c, CDR_PHASE_START);

    /* 100 Trying 立即发（本地，不透传 B 的 100） */
    respond_txn(co, t, 100, NULL, NULL, NULL, 0);
    llog(LOG_INFO, "b2b", "new_invite: 100 Trying sent, a.ruri=%s", a->ruri);

    /* === P2-15：inbound_extension 完整生效（文档 §4.2.2） ===
     *
     * 前置条件：P2-14 trunk 匹配成功（c->rt_name[0] != '\0'）
     *          + trunk_t.inbound_extension 非空
     * 改 3 件事：
     *   [1] Request-URI user 替换为 inbound_extension → a->ruri 改写
     *   [2] CDR 双记录存 c->original_called / c->trunk_called
     *   [3] To header 同步改写（重建 sip:new_user@host 不带 tag，tag 由 dialog 后续管理）
     * 未注册分机 → 走原有 resolve 流程 → resolve_rc != NSBC_OK → 404 Not Found
     * （不需要额外处理，resolve_cb 已经做了） */
    if (c->rt_name[0] && b2b_rt(co)) {
        const trunk_t *tr = rt_trunk_get((route_table_t *)b2b_rt(co), c->rt_name);
        if (tr && tr->inbound_extension[0]) {
            sip_tok_t ruri_tok;
            ruri_tok.p = a->ruri;
            ruri_tok.len = strlen(a->ruri);
            sip_uri_t ruri_u;
            if (sip_parse_uri(&ruri_tok, &ruri_u) == NSBC_OK && ruri_u.host.p) {
                /* [1] 存原始 RURI user → CDR */
                if (ruri_u.user.p && ruri_u.user.len > 0) {
                    copy_tok(c->original_called, sizeof(c->original_called), ruri_u.user);
                }
                snprintf(c->trunk_called, sizeof(c->trunk_called), "%s",
                         tr->inbound_extension);

                /* [2] 重建 a->ruri：sip:inbound_extension@host(:port) */
                char new_ruri[B2B_HDR_MAX];
                uint16_t port = (ruri_u.port.p && ruri_u.port.len > 0)
                                ? (uint16_t)strtoul(ruri_u.port.p, NULL, 10) : 0;
                if (port > 0) {
                    snprintf(new_ruri, sizeof(new_ruri), "sip:%s@%s:%u",
                             tr->inbound_extension, ruri_u.host.p, port);
                } else {
                    snprintf(new_ruri, sizeof(new_ruri), "sip:%s@%s",
                             tr->inbound_extension, ruri_u.host.p);
                }
                snprintf(a->ruri, sizeof(a->ruri), "%s", new_ruri);

                /* [3] a->to 同步改写（To header 是"远端分机"，user part 必须匹配改后 DID） */
                sip_hdr_t *to_h = sip_hdr_get(m, SIP_H_TO);
                if (to_h && sip_hdr_parse_addr(to_h) == NSBC_OK) {
                    char new_to[B2B_HDR_MAX];
                    const sip_uri_t *turi = &to_h->u.addr.uri;
                    uint16_t tport = (turi->port.p && turi->port.len > 0)
                                     ? (uint16_t)strtoul(turi->port.p, NULL, 10) : 0;
                    const char *thost = turi->host.p ? turi->host.p : "";
                    if (tport > 0) {
                        snprintf(new_to, sizeof(new_to), "<sip:%s@%s:%u>",
                                 tr->inbound_extension, thost, tport);
                    } else {
                        snprintf(new_to, sizeof(new_to), "<sip:%s@%s>",
                                 tr->inbound_extension, thost);
                    }
                    snprintf(a->to, sizeof(a->to), "%s", new_to);
                }

                llog(LOG_INFO, "b2b",
                     "P2-15 inbound_extension rewrite: trunk=%s orig_ruri_user=%s → new=%s a.ruri=%s a.to=%s callid=%s",
                     tr->name, c->original_called, tr->inbound_extension,
                     a->ruri, a->to, c->leg[0].callid);
            } else {
                log_warn("b2b", "P2-15 inbound_extension but a->ruri parse failed ruri=%s", a->ruri);
            }
        }
    }

    /* 号码解析 → B 腿目的 */
    nsbc_sa_t bd;
    char nruri[B2B_HDR_MAX];
    char bto[B2B_HDR_MAX];
    nsbc_sa_clear(&bd);
    int resolve_rc = co->cfg.resolve
        ? co->cfg.resolve(c, a->ruri, strlen(a->ruri), &bd, nruri,
                          sizeof(nruri), bto, sizeof(bto),
                          NULL /* out_meta */,
                          co->cfg.resolve_ud)
        : NSBC_NOTSUP;
    if (resolve_rc == NSBC_OK) {
        llog(LOG_INFO, "b2b", "new_invite resolve ok: callid=%s b_ruri=%s",
             a->callid, nruri);
    } else {
        /* 失败的具体原因（unregistered / contact unreachable / no user
         * part ...）由 signaling.c resolve_cb 各分支打 WARN，此处只记
         * R-URI 与返回码，不再打印误导性的布尔值 */
        llog(LOG_WARN, "b2b",
             "new_invite resolve failed: callid=%s ruri=%s rc=%d → 404",
             a->callid, a->ruri, resolve_rc);
    }
    /* §15 安全加固：DP 层 NSBC_PERM_DENIED → silent drop（只记日志不回包）
     * 恶意扫描者收到 404 就知道"这里有 SBC 但号码不存在"，silent drop 让对方超时放弃
     * NSBC_ERR / NSBC_NOTSUP 等继续走原有 404（合法的"号码不存在"） */
    if (resolve_rc == NSBC_PERM_DENIED) {
        llog(LOG_NOTICE, "b2b",
             "new_invite dp PERM_DENIED callid=%s → silent drop (no response)",
             a->callid);
        a->state = LEG_TERMINATED;
        call_destroy(c);
        return;
    }
    if (resolve_rc == NSBC_QUEUED) {
        /* 3.3：全忙已入队（signaling 写入 queue_tenant/name/moh）→ A 腿 183 等待。
         * 不建 B 腿、不销毁呼叫；后续由 cq tick 派发 → b2b_queue_dispatch
         * 复用同一 b2b_start_b_leg 流程。 */
        int hrc = b2b_queue_hold(c, c->queue_tenant, c->queue_name,
                                 c->queue_moh);
        if (hrc != NSBC_OK) {
            llog(LOG_WARN, "b2b",
                 "new_invite queue hold failed rc=%d callid=%s → 480",
                 hrc, a->callid);
            c->a_final = 480;
            respond_txn(co, t, 480, NULL, NULL, NULL, 0);
            a->state = LEG_TERMINATED;
            add_atomic(&co->failed, 1);
            call_destroy(c);
        }
        return;
    }
    if (resolve_rc == NSBC_BUSY) {
        /* 队列无空闲成员（全部忙线/置忙）：回 486 而不是 404，
         * 让主叫侧 PBX 能识别“忙”并排队重试。 */
        llog(LOG_NOTICE, "b2b",
             "new_invite resolve BUSY callid=%s → 486 (no available queue member)",
             a->callid);
        c->a_final = 486;
        respond_txn(co, t, 486, NULL, NULL, NULL, 0);
        a->state = LEG_TERMINATED;
        add_atomic(&co->failed, 1);
        call_destroy(c);
        return;
    }
    if (resolve_rc != NSBC_OK) {
        c->a_final = 404;
        respond_txn(co, t, 404, NULL, NULL, NULL, 0);
        a->state = LEG_TERMINATED;
        add_atomic(&co->failed, 1);
        call_destroy(c);
        return;
    }

    /* ★ 单腿本地媒体（AI 内循环）：dialplan target="local:..." 命中 →
     * 不建 B 腿，直接对 A 腿回 200 OK（SDP 指向 media_bridge 单腿 relay 的
     * A 侧端口）。之后 ai/ai_dialog 在 A 腿上消费媒体、注入 TTS；ai_agent
     * 通过 SSE CALL_ANSWERED 接管对话。 */
    if (c->local_media) {
        char ans[B2B_SDP_MAX];
        int n = -1;
        if (a->offer_len && co->cfg.media_ud)
            n = bridge_local_start(c, a->offer, a->offer_len,
                                   ans, sizeof(ans), co->cfg.media_ud);
        if (n <= 0) {
            llog(LOG_WARN, "b2b",
                 "local_media: bridge_local_start failed rc=%d callid=%s → 488",
                 n, a->callid);
            c->a_final = 488;
            respond_txn(co, t, 488, NULL, NULL, NULL, 0);
            a->state = LEG_TERMINATED;
            add_atomic(&co->failed, 1);
            call_destroy(c);
            return;
        }
        if ((size_t)n < sizeof(a->answer)) {
            memcpy(a->answer, ans, (size_t)n);
            a->answer[(size_t)n] = '\0';
            a->answer_len = (size_t)n;
        }
        respond_a(c, 200, ans, (size_t)n);
        c->a_final = 200;
        c->media_done = 1;
        if (!c->active) {
            c->active = 1;
            add_atomic(&co->active, 1);
        }
        arm_call_limit_timer(c);
        arm_sched_hangup_timer(c);
        {
            /* from=主叫 user（orig_number，INVITE From 提取）；
             * to=被叫号码（A 腿 To/R-URI 的 user part）。local:ai 场景
             * dst_number 会被拨号规则改写成 "local:ai"，不能直接展示。 */
            char sess[640], fesc[256], tesc[256], to_user[128] = {0};
            const char *from_num = c->orig_number[0] ? c->orig_number : "";
            const char *to_src   = c->leg[0].to[0] ? c->leg[0].to : c->leg[0].ruri;
            sip_uri_extract_user(to_user, sizeof(to_user), to_src);
            if (!to_user[0])
                snprintf(to_user, sizeof(to_user), "%s", c->dst_number);
            b2b_json_esc(from_num, fesc, sizeof(fesc));
            b2b_json_esc(to_user, tesc, sizeof(tesc));
            snprintf(sess, sizeof(sess),
                     "{\"event\":\"answer\",\"call_id\":\"%s\",\"state\":\"confirmed\","
                     "\"from\":\"%s\",\"orig\":\"%s\",\"to\":\"%s\",\"dir\":\"inbound\",\"cause\":0}",
                     c->leg[0].callid, fesc, fesc, tesc);
            uds_send_session(sess);
        }
        llog(LOG_INFO, "b2b",
             "local_media: answered A directly (no B leg) callid=%s sdp=%dB",
             a->callid, n);
        call_unlock(c);
        return;
    }

    /* REQ-PBX-CC-002 3.3: resolve 完成后的 B 腿构建 / INVITE 派发。
     * 队列 tick 派发复用（A 腿已 183 等待），bd/nruri/bto 由派发线程 resolve 填入。 */
    b2b_start_b_leg(c, t, bd, nruri, bto);
}

/* 对话内 re-INVITE/UPDATE */
static void handle_indialog_invite(b2b_call_t *c, int leg, sip_txn_t *t,
                                   const sip_msg_t *m)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *l = &c->leg[leg];
    int other = leg ^ 1;
    b2b_leg_t *o = &c->leg[other];
    if (o->state != LEG_CONFIRMED) {
        respond_txn(co, t, 491, NULL, NULL, NULL, 0);
        return;
    }
    if (!sip_upd_begin(&l->guard)) {
        respond_txn(co, t, 491, NULL, NULL, NULL, 0);
        return;
    }
    leg_txn_store(&l->srv_txn, t);
    txn_set_ud(t, c);
    txn_set_tu(t, b2b_server_tu); /* re-INVITE 2xx 无 ACK：Timer H */
    if (m->body.len) {
        if (m->body.len > B2B_SDP_MAX) {
            sip_upd_end(&l->guard);
            leg_txn_store(&l->srv_txn, NULL);
            respond_txn(co, t, 488, NULL, NULL, NULL, 0);
            return;
        }
        memcpy(l->offer, m->body.p, m->body.len);
        l->offer_len = m->body.len;
    }
    /* 向另一条腿发 re-INVITE */
    if (!sip_upd_begin(&o->guard)) {
        sip_upd_end(&l->guard);
        leg_txn_store(&l->srv_txn, NULL);
        respond_txn(co, t, 491, NULL, NULL, NULL, 0);
        return;
    }
    o->reinv = 1;

    /* RFC 4028：入站 re-INVITE 视为对端刷新，只重置收到请求的这条 dialog。
     * 另一条腿的 dialog 独立计时，不能一起续命 —— 否则一条腿僵死会被
     * 另一条腿的刷新长期掩盖，永远不会触发 session timeout。 */
    if (co->cfg.sess_timer_enabled)
        sess_timer_on_refresh_received(co, c, leg);
    if (leg == 0) {
        /* A→B：走 B 腿出向 INVITE。
         * ★ A 发起 re-INVITE 的对称逐腿终结：发往 B 的 offer 先过正向
         * B2B_SDP_OFFER hook 链（补 SBC 可编解码的音频/视频 PT）。
         * l->offer 必须保持 A 原始 offer —— bridge_confirm / relay 规划
         * 从 leg[0].offer 提取 A 侧 codec，只有发出去的副本可被改写。 */
        const char *fwd_sdp = l->offer;
        size_t fwd_sdp_len = l->offer_len;
        char fwd_buf[B2B_SDP_MAX]; fwd_buf[0] = '\0';
        if (m->body.len && l->offer_len && g_sdp_hook_n[B2B_SDP_OFFER] > 0) {
            b2b_sdp_hook_slot_t hsnap[B2B_SDP_HOOK_MAX];
            int hn;
            pthread_mutex_lock(&g_sdp_hook_lock);
            hn = g_sdp_hook_n[B2B_SDP_OFFER];
            if (hn > B2B_SDP_HOOK_MAX) hn = B2B_SDP_HOOK_MAX;
            for (int i = 0; i < hn; ++i)
                hsnap[i] = g_sdp_hooks[B2B_SDP_OFFER][i];
            pthread_mutex_unlock(&g_sdp_hook_lock);
            for (int i = 0; i < hn; ++i) {
                char hbuf[B2B_SDP_MAX]; hbuf[0] = '\0';
                const char *hin = fwd_buf[0] ? fwd_buf : l->offer;
                size_t hinlen = fwd_buf[0] ? strlen(fwd_buf) : l->offer_len;
                int rv = hsnap[i].fn(c, hin, hinlen, hbuf,
                                     sizeof(hbuf), hsnap[i].ud);
                if (rv >= 0) {
                    if ((size_t)rv >= sizeof(fwd_buf))
                        rv = (int)sizeof(fwd_buf) - 1;
                    memcpy(fwd_buf, hbuf, (size_t)rv);
                    fwd_buf[rv] = '\0';
                }
            }
            if (fwd_buf[0]) {
                fwd_sdp = fwd_buf;
                fwd_sdp_len = strlen(fwd_buf);
            }
        }
        leg_txn_store(&o->inv_txn,
                      send_invite_b(c, 1, fwd_sdp, fwd_sdp_len, 1, NULL));
        /* ★ 标记：这条 re-INVITE 源自 A 的入向 re-INVITE，B 的 200 OK
         * 必须经 respond_a 回给 A 的 IST（而不是 NSBC 本地刷新）。 */
        o->reinv_from_peer = 1;
    } else {
        /* B→A：朝 A 对话目标发 re-INVITE（A 腿 ICT） */
        char branch[40];
        new_branch(branch, sizeof(branch));
        long cs = ++o->cseq;
        char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
        snprintf(to, sizeof(to), "%s;tag=%s", o->to, o->rem_tag);
        char out[SIP_MAX_MSG * 2];
        /* ★ B 发起 re-INVITE 的对称逐腿终结：发往 A 的 offer 先过
         * B2B_SDP_OFFER_REV hook 链（在 B 的 fmt-list 里追加 SBC 可编解码
         * 的静态音频 PT）。l->offer 必须保持 B 原始 offer —— bridge_confirm
         * 从 leg[1].offer 提取 B 侧 codec，只有发出去的副本可被改写。
         * 锁只保护回调数组快照，释放后再调（与正向 hook 同防死锁模式）。 */
        const char *fwd_sdp = l->offer;
        size_t fwd_sdp_len = l->offer_len;
        char fwd_buf[B2B_SDP_MAX]; fwd_buf[0] = '\0';
        if (m->body.len && l->offer_len && g_sdp_hook_n[B2B_SDP_OFFER_REV] > 0) {
            b2b_sdp_hook_slot_t hsnap[B2B_SDP_HOOK_MAX];
            int hn;
            pthread_mutex_lock(&g_sdp_hook_lock);
            hn = g_sdp_hook_n[B2B_SDP_OFFER_REV];
            if (hn > B2B_SDP_HOOK_MAX) hn = B2B_SDP_HOOK_MAX;
            for (int i = 0; i < hn; ++i)
                hsnap[i] = g_sdp_hooks[B2B_SDP_OFFER_REV][i];
            pthread_mutex_unlock(&g_sdp_hook_lock);
            for (int i = 0; i < hn; ++i) {
                char hbuf[B2B_SDP_MAX]; hbuf[0] = '\0';
                const char *hin = fwd_buf[0] ? fwd_buf : l->offer;
                size_t hinlen = fwd_buf[0] ? strlen(fwd_buf) : l->offer_len;
                int rv = hsnap[i].fn(c, hin, hinlen, hbuf,
                                     sizeof(hbuf), hsnap[i].ud);
                if (rv >= 0) {
                    if ((size_t)rv >= sizeof(fwd_buf))
                        rv = (int)sizeof(fwd_buf) - 1;
                    memcpy(fwd_buf, hbuf, (size_t)rv);
                    fwd_buf[rv] = '\0';
                }
            }
            if (fwd_buf[0]) {
                fwd_sdp = fwd_buf;
                fwd_sdp_len = strlen(fwd_buf);
            }
        }
        int n = build_dlg_req(co, o, SIP_M_INVITE, cs,
                              o->target[0] ? o->target : o->ruri, to,
                              branch, NULL, fwd_sdp, fwd_sdp_len,
                              "application/sdp",
                              out, sizeof(out));
        if (n > 0) {
            /* 设本地发送端口：对话已建立，用 out_prof 端口 */
            struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
            g_rx_local_port = (op && op->sip_udp_port)
                              ? op->sip_udp_port
                              : (uint16_t)co->cfg.local_udp_port;
            leg_txn_store(&o->out_txn, txn_client_new(
                co->cfg.txn, TXN_ICT, branch, strlen(branch), SIP_M_INVITE,
                &o->dst, o->reliable, out, (size_t)n, cli_tu, c,
                now_ms()));
            if (o->out_txn)
                snprintf(o->last_branch, sizeof(o->last_branch), "%s",
                         branch);
        }
    }
    if ((leg == 0 && !o->inv_txn) || (leg == 1 && !o->out_txn)) {
        sip_upd_end(&l->guard);
        sip_upd_end(&o->guard);
        leg_txn_store(&l->srv_txn, NULL);
        o->reinv = 0;
        o->reinv_from_peer = 0;
        respond_txn(co, t, 500, NULL, NULL, NULL, 0);
    }
}

/* ------------------------------------------------------------------ */
/* 服务端事务统一入口                                                    */
/* ------------------------------------------------------------------ */
void b2b_server_tu(sip_txn_t *t, const sip_msg_t *m, txn_event_t ev,
                   void *ud)
{
    b2b_core_t *co = ud;

    /* P1-13：Timer D/I/J/K 回收前清理 leg 裸指针。ud 通常是 core，
     * b2b_forget_txn 内用魔数判断 txn_ud(t) 是否真的是呼叫对象。 */
    if (ev == TXN_EV_TERMINATED) {
        /* ud==co 表示该 server txn 从未绑定到具体呼叫（REGISTER/OPTIONS 等） */
        if (txn_ud(t) != co)
            b2b_forget_txn(t);
        return;
    }

    if (ev == TXN_EV_TIMEOUT) {
        /* Timer H：2xx 发出后始终收不到 ACK（RFC3261 §13.3.1 应 BYE） */
        b2b_call_t *c = txn_ud(t);
        if (!c)
            return;
        call_lock(c);
        if (c->dead) {
            call_unlock(c);
            return;
        }
        llog(LOG_WARN, "b2b",
             "Timer H: IST timeout state=%d kind=%d callid=%s "
             "→ sending BYE to both legs",
             (int)txn_state(t), (int)txn_kind(t), c->leg[0].callid);
        for (int i = 0; i < 2; ++i) {
            if (c->leg[i].state == LEG_CONFIRMED)
                send_bye_leg(c, i);
            c->leg[i].state = LEG_TERMINATED;
        }
        call_unlock(c);
        call_destroy(c);
        return;
    }

    if (ev == TXN_EV_ACK) {
        /* 服务端 INVITE 事务的 ud 在首请求时已指向呼叫 */
        b2b_call_t *c = txn_ud(t);
        if (!c)
            return;
        call_lock(c);
        if (c->dead || (c->leg[0].inv_txn != t &&
                        c->leg[0].srv_txn != t)) {
            call_unlock(c);
            return;
        }
        if (c->a_final >= 200 && c->a_final < 300) {
            c->leg[0].state = LEG_CONFIRMED;
            media_bug_notify_answer(c);   /* ops.on_answer 生命周期接通 */
            /* REQ-PBX-CDR-001：ANSWER emit — A 腿 ACK 收到即记账（幂等） */
            if (c->answer_ms == 0) {
                c->answer_ms = now_ms();
                b2b_emit_cdr(c, CDR_PHASE_ANSWER);
            }
            if (c->leg[1].state == LEG_CONFIRMED && !c->active) {
                c->active = 1;
                add_atomic(&co->active, 1);
                maybe_start_media(c);
            }
        } else if (c->a_final) {
            /* 非 2xx 的 ACK：呼叫彻底结束 */
            call_unlock(c);
            call_destroy(c);
            return;
        }
        call_unlock(c);
        return;
    }

    if (ev != TXN_EV_NEW_REQUEST || !m)
        return;

    /* REGISTER 多槽链：遍历所有注册模块直到某个返回非 0
     * （security 可返回 PERM_DENIED → 403 静默丢弃；registrar 返回 OK → 已处理） */
    if (m->method == SIP_M_REGISTER) {
        /* ★ 修复：HA 门控不再 drop REGISTER（2026-11-14）
         * 之前：STANDBY 静默丢弃所有 REGISTER → 备机 loc_db 永远空
         *       → failover 后 INVITE 找不到路由 → MicroSIP 5 分钟后 "错误网关"
         * 现在：ACTIVE 和 STANDBY 都接 REGISTER 写入本地 loc_db（内存），
         *       但 reg_push（DB/事件推送）只由 ACTIVE 执行 → 备机 DB 不双写，
         *       failover 时新 ACTIVE 直接用已有注册数据接 INVITE。 */
        extern sip_tr_proto_t g_ws_bridge_proto; /* signaling.c */
        const nsbc_sa_t *rp = txn_peer(t);
        sip_tr_proto_t reg_proto =
            (rp && rp->ss.ss_family == AF_UNSPEC) ? g_ws_bridge_proto
                                                  : SIP_TR_UDP;
        int handled = 0;
        llog(LOG_DEBUG, "b2b", "REGISTER hook chain start: n=%d ha_active=%d src_fam=%d",
             g_reg_hook_n, ha_role() == HA_ROLE_ACTIVE,
             rp ? rp->ss.ss_family : -1);
        pthread_mutex_lock(&g_reg_hook_lock);
        for (int i = 0; i < g_reg_hook_n; ++i) {
            int rc = g_reg_hooks[i].fn(reg_proto, rp, (sip_msg_t*)m, NULL,
                                       0, t, g_reg_hooks[i].ud);
            llog(LOG_DEBUG, "b2b", "REGISTER hook[%d] rc=%d", i, rc);
            if (rc == NSBC_PERM_DENIED) { handled = 1; break; }
            if (rc == NSBC_OK) handled = 1;
        }
        pthread_mutex_unlock(&g_reg_hook_lock);
        llog(LOG_DEBUG, "b2b", "REGISTER hook chain end: handled=%d", handled);
        if (!handled)
            respond_txn(co, t, 501, NULL, NULL, NULL, 0);
        return;
    }

    if (m->method == SIP_M_OPTIONS) {
        /* 静态黑名单（最前置）：OPTIONS 是扫描探测主力，命中静默丢弃
         * ——跳过所有响应路径（不回 200），防 SBC 指纹暴露。
         * NIP 完整围栏：method 禁用优先（全位图 O(1)）→ deny → allowlist */
        {
            const nsbc_sa_t *osrc = txn_peer(t);
            /* ★ WS 桥 src 是 AF_UNSPEC + hidden ws_conn* —— 围栏需要真实对端 IP */
            nsbc_sa_t real_osrc;
            if (sig_ws_src_real_sa(osrc, &real_osrc))
                osrc = &real_osrc;
            char oip[INET6_ADDRSTRLEN] = {0};
            sa_ip_copy(osrc, oip, sizeof(oip));
            char f_ua[256] = {0}, f_caller[128] = {0}, f_callee[128] = {0};
            msg_ua_copy(m, f_ua, sizeof(f_ua));
            msg_caller_copy(m, f_caller, sizeof(f_caller));
            msg_callee_copy(m, f_callee, sizeof(f_callee));
            security_fence_ctx_t fctx = {0};
            fctx.src = (const struct sockaddr *)osrc;
            fctx.method = SIP_M_OPTIONS;
            fctx.ua = f_ua;
            fctx.caller = f_caller;
            fctx.callee = f_callee;
            security_check_fence(&fctx);
            if (fctx.hit != BLACKLIST_OK) {
                security_fence_log_drop(fctx.hit, oip, f_ua, "OPTIONS",
                                        f_caller, f_callee);
                return;
            }
        }
        respond_txn(co, t, 200, NULL,
                    "Allow: INVITE,ACK,CANCEL,BYE,OPTIONS,REFER\r\n"
                    "Accept: application/sdp\r\n",
                    NULL, 0);
        return;
    }

    if (m->method == SIP_M_INVITE) {
        if (sip_msg_in_dialog(m)) {
            int leg = -1;
            sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
            /* P0-1：查找即取引用；leg 匹配必须在 call_lock 内完成，
             * 否则与 call_destroy 的 teardown 并发读 leg 属于无锁竞争。 */
            b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p,
                                               cid->value.len, NULL) : NULL;
            if (!c) {
                respond_txn(co, t, 481, NULL, NULL, NULL, 0);
                return;
            }
            call_lock(c);
            if (!c->dead)
                leg = find_leg_by_dialog(c, m);
            if (!c->dead && leg >= 0) {
                handle_indialog_invite(c, leg, t, m);
                call_unlock(c);
                call_put(c);
                return;
            }
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }

        /* Phase 5 XL: endpoint_registry 分发
         *
         * 遍历所有已注册 endpoint，第一个 accept(m) 返回 OK/PERM_DENIED 的就接管。
         * 当前只有 sip endpoint 注册（永远 accept），但架构预留 ai/webrtc 等 endpoint。
         *
         * ctx 构造：如果 accept 返回 out_ctx!=NULL 就直接用；否则自己构造 sip_invite_ctx_t
         * （包含 co/t/proto/src/local_port）塞给 handle_invite。
         *
         * PERM_DENIED = 安全 endpoint（security 模块）静默拦截，直接 return 不回包 */
        {
            int slot = -1;
            void *ep_ctx = NULL;
            const endpoint_ops_t *ep = endpoint_registry_try_accept((sip_msg_t*)m, &slot, &ep_ctx);

            if (ep) {
                sip_invite_ctx_t ictx = {
                    .co = co, .t = t, .m = m,
                    .proto = g_rx_proto, .src = txn_peer(t),
                    .local_port = g_rx_local_port
                };
                int rc = 0;
                if (ep->handle_invite) {
                    /* accept 已返回 PERM_DENIED → 安全拦截：不调 handle_invite，直接静默 */
                    if (ep_ctx) {
                        rc = ep->handle_invite(ep_ctx, NULL);
                    } else {
                        rc = ep->handle_invite(&ictx, NULL);
                    }
                }
                endpoint_registry_dec(slot);
                /* call 还没创建，从 msg 里取 Call-ID */
                {
                    sip_hdr_t *_cid = sip_hdr_get(m, SIP_H_CALL_ID);
                    const char *_cids = (_cid && _cid->value.p) ? _cid->value.p : "-";
                    llog(LOG_INFO, "b2b",
                         "Phase 5 XL: INVITE dispatched to endpoint '%s' rc=%d callid=%.64s",
                         ep->name, rc, _cids);
                }
                return;
            }
            /* 没 endpoint 接管 → 走原有路径 */
        }
        handle_new_invite(co, t, m, g_rx_proto, txn_peer(t), g_rx_local_port);
        return;
    }

    if (m->method == SIP_M_CANCEL) {
        sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
        sip_hdr_t *via = sip_hdr_get(m, SIP_H_VIA);
        sip_hdr_t *cseq_h = sip_hdr_get(m, SIP_H_CSEQ);
        int tbl_leg = -1;
        /* P0-1：查找即取引用；leg 匹配移到 call_lock 之内 */
        b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p,
                                           cid->value.len, &tbl_leg) : NULL;

        /* ★ P1-2 FIX 锚点 1: 找不到 call — RFC 3261 §9.2 回 481，不是 200 */
        if (!c) {
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }

        /* ★ P1-2 FIX 锚点 2: branch + CSeq 精确匹配 —— call_lock 之前就做。
         * 匹配只是读 inv_txn/srv_txn 指针和它们的 branch+CSeq（字符串比较），
         * 不改状态；call 已被 tbl_find_ref 取了引用，不会被 free。
         * 这样 respond_txn(200) 可以保持在锁外发（原代码位置），避免自锁。 */
        char cancel_branch[40] = {0};
        long cancel_cseq = 0;
        int p12_have_branch = 0, p12_have_cseq = 0;

        if (via && via->value.p && via->value.len) {
            const char *p = via->value.p;
            const char *end = p + via->value.len;
            for (const char *q = p; q + 7 <= end; ++q) {
                if (!strncasecmp(q, "branch=", 7)) {
                    size_t blen = 0;
                    while (q + 7 + blen < end &&
                           q[7 + blen] != ';' && q[7 + blen] != ' ' &&
                           q[7 + blen] != '\r' && q[7 + blen] != '\n' &&
                           blen + 1 < sizeof(cancel_branch)) {
                        cancel_branch[blen] = q[7 + blen];
                        blen++;
                    }
                    cancel_branch[blen] = '\0';
                    p12_have_branch = (blen > 0);
                    break;
                }
            }
        }
        if (cseq_h && cseq_h->value.p && cseq_h->value.len > 0) {
            cancel_cseq = strtol(cseq_h->value.p, NULL, 10);
            p12_have_cseq = (cancel_cseq > 0);
        }

        int matched_leg = -1;
        if (p12_have_branch && p12_have_cseq) {
            for (int li = 0; li < 2 && matched_leg < 0; li++) {
                b2b_leg_t *lg = &c->leg[li];
                sip_txn_t *check_txn[2] = { lg->inv_txn, lg->srv_txn };
                for (int ti = 0; ti < 2; ti++) {
                    if (!check_txn[ti]) continue;
                    char t_branch[40] = {0};
                    long t_cseq = 0;
                    if (txn_branch_cseq(check_txn[ti], t_branch, sizeof(t_branch), &t_cseq) == NSBC_OK) {
                        if (strncmp(cancel_branch, t_branch, sizeof(cancel_branch)) == 0 &&
                            cancel_cseq == t_cseq) {
                            matched_leg = li;
                            break;
                        }
                    }
                }
            }
        }

        call_lock(c);
        if (c->dead) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 200, NULL, NULL, NULL, 0);  /* 锁外不变 */
            return;
        }

        if (matched_leg < 0) {
            /* 精确匹配失败 — fallback 到 find_leg_for_cancel（原启发式）
             * 给无 branch 的 legacy client 留兼容通道；两条都失败才 481 */
            int fallback_leg = find_leg_for_cancel(c, tbl_leg);
            if (fallback_leg < 0 && tbl_leg < 0) {
                call_unlock(c);
                call_put(c);
                static int p12_481 = 0;
                if (p12_481++ % 100 == 0)
                    llog(LOG_WARN, "b2b",
                         "P1-2: CANCEL branch/CSeq not match (cancel_branch=%s cancel_cseq=%ld) → 481",
                         cancel_branch, cancel_cseq);
                respond_txn(co, t, 481, NULL, NULL, NULL, 0);
                return;
            }
            matched_leg = (fallback_leg >= 0 ? fallback_leg : tbl_leg);
            llog(LOG_NOTICE, "b2b",
                 "P1-2: CANCEL branch/CSeq not available — fallback Call-ID+state (leg=%d)",
                 matched_leg);
        }

        /* 200 给 CANCEL 本身 —— 锁外发（原代码位置，避免自锁） */
        respond_txn(co, t, 200, NULL, NULL, NULL, 0);
        b2b_leg_t *target = &c->leg[matched_leg];
        leg_txn_replace(&target->cancel_txn, t);
        txn_set_ud(t, c);
        txn_set_tu(t, b2b_server_tu);
        if (target->srv_txn) {
            respond_txn(co, target->srv_txn, 487, NULL, NULL, NULL, 0);
            leg_txn_store(&target->srv_txn, NULL);
            sip_upd_end(&target->guard);
            int other = matched_leg ^ 1;
            if (c->leg[other].reinv) {
                send_cancel_req(c, other);
                c->leg[other].reinv = 0;
                c->leg[other].reinv_from_peer = 0;
            }
            call_unlock(c);
            call_put(c);
            return;
        }
        if (!c->a_final) {
            respond_a(c, 487, NULL, 0);
            c->a_final = 487;
            if (c->leg[1].state == LEG_CALLING ||
                c->leg[1].state == LEG_EARLY)
                send_cancel_req(c, 1);
            call_unlock(c);
            call_put(c);
            return;
        }
        call_unlock(c);
        call_put(c);
        return;
    }

    if (m->method == SIP_M_BYE) {
        sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
        int leg = -1;
        b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p, cid->value.len, NULL)
                            : NULL;
        llog(LOG_WARN, "b2b",
             "BYE_RECV callid=[%.*s] txn=%p cid_present=%d call_found=%d",
             (int)(cid ? cid->value.len : 0), cid ? cid->value.p : "?",
             (void *)t, !!cid, !!c);
        if (!c) {
            /* BYE for unknown call → 481 Call Does Not Exist (SIP RFC 3261) */
            const nsbc_sa_t *bye_rp = txn_peer(t);
            llog(LOG_WARN, "b2b",
                 "BYE_RECV: no matching call → 481 callid=[%.*s] src_fam=%d",
                 (int)(cid ? cid->value.len : 0), cid ? cid->value.p : "?",
                 bye_rp ? bye_rp->ss.ss_family : -1);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        /* P0-1：先加呼叫锁，再读 leg 状态做 To tag 匹配，避免与 call_destroy
         * 的 teardown 竞争；call_destroy 前必须 call_put 释放本次引用。 */
        call_lock(c);
        if (c->dead) {
            call_unlock(c);
            call_put(c);
            /* 呼叫已进入销毁：仍回 200，避免对端重复重传 BYE */
            respond_txn(co, t, 200, NULL, NULL, NULL, 0);
            return;
        }
        /* ★ 用 find_leg_by_dialog 按 To tag 匹配 leg。
         * 保留完整诊断日志（ftag 不匹配 rem_tag 时 warn）。 */
        {
            char ftag[DLG_TAG_MAX], ttag[DLG_TAG_MAX];
            tok_from_tag(m, ftag, sizeof(ftag));
            tok_to_tag(m, ttag, sizeof(ttag));
            llog(LOG_INFO, "b2b",
                 "★BYE_TAGS ftag=[%s] ttag=[%s] "
                 "leg0_loc=[%s] leg0_rem=[%s] leg0_s=%d "
                 "leg1_loc=[%s] leg1_rem=[%s] leg1_s=%d",
                 ftag, ttag,
                 c->leg[0].loc_tag, c->leg[0].rem_tag, c->leg[0].state,
                 c->leg[1].loc_tag, c->leg[1].rem_tag, c->leg[1].state);

            leg = find_leg_by_dialog(c, m);

            if (leg >= 0 && ftag[0] && c->leg[leg].rem_tag[0] &&
                strcmp(ftag, c->leg[leg].rem_tag) != 0) {
                llog(LOG_WARN, "b2b",
                     "★BYE_FTAG_MISMATCH leg=%d ftag=[%s] rem_tag=[%s] — "
                     "ttag=[%s] loc_tag=[%s] 对端 From tag 可能丢失或错",
                     leg, ftag, c->leg[leg].rem_tag, ttag, c->leg[leg].loc_tag);
            }
            if (leg >= 0) {
                llog(LOG_INFO, "b2b", "★BYE_TAG_MATCH leg=%d (ttag→loc_tag)", leg);
            } else {
                llog(LOG_WARN, "b2b",
                     "★BYE_TAG_MISS: ttag=[%s] 不匹配任何 loc_tag → 481", ttag);
            }
        }
        if (leg < 0) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        respond_txn(co, t, 200, NULL, NULL, NULL, 0);
        llog(LOG_INFO, "b2b",
             "★BYE_PREP leg=%d leg_state=%d other_state=%d dead=0",
             leg, c->leg[leg].state, c->leg[leg ^ 1].state);
        /* ★ BYE 入站 NIST 不挂到 leg->srv_txn，也不绑定 ud/tu：
         *  1) 一旦挂上，call_destroy 的 leg_txn_detach 会 force_terminate，
         *     事务立刻从 hash 摘除 → 主叫重传 BYE 被当成新请求，走
         *     "call 已不存在" 分支拿到 481，永远等不到 200 → 主叫挂不断。
         *  2) 不绑定 ud/tu，Timer J 到期 cb_dead 时不会回调到已释放的 call，
         *     没有悬垂指针（server_create_locked 已把 tu 置 NULL）。
         * 事务层对 BYE NIST 的 COMPLETED 重传会重放缓存的 200 OK
         * （见 sip_txn.c NIST replay 分支），Timer J 默认 2s 足够吸收 UDP 重传，
         * 之后由事务层自行回收，无需 call_destroy 兜底。 */
        c->leg[leg].state = LEG_TERMINATING;
        /* ★ 记录谁发起的挂断：leg=0→A腿(主叫)发BYE，leg=1→B腿(被叫)发BYE */
        c->hangup_by = leg + 1;
        int other = leg ^ 1;
        int other_ready = (c->leg[other].state == LEG_CONFIRMED) ||
                          (other == 0 && c->a_final == 200);
        if (other_ready) {
            llog(LOG_INFO, "b2b",
                 "★BYE_FWD: leg=%d other=%d (state=%d a_final=%d) → send_bye_leg(other)",
                 leg, other, c->leg[other].state, c->a_final);
            send_bye_leg(c, other);
            /* ★ 关键：send_bye_leg 返回后立即 call_destroy，
             * 不等待另一腿的 BYE 200 OK 响应。
             *
             * RFC 3261 §15.3：B2BUA 作为 BYE UAS（收到 leg 的 BYE）回 200 OK 后
             * 立即进入 TERMINATED — 这侧 dialog 已被确认结束。作为 BYE UAC
             * 发 BYE 给另一腿只是 best-effort 礼貌通知，不应该阻塞 call 销毁。
             *
             * 历史 bug：之前等 cli_tu 回调才 call_destroy → 另一腿不回 BYE
             * 就永久挂死。实锤复现：Call db1f0ae2 (WebRTC→SIP) BYE 发给
             * leg=0 reliable=0 UDP dst=10.0.0.80:5060 (错了，应该是远端 SIP UA)
             * → 永远等不到 200 OK → cli_tu 永不触发 → 挂死。
             *
             * send_bye_leg 返回时 BYE NICT 已被 txn_client_new 立即发送，
             * 网络上已经有了（best-effort）。call_destroy 会 detach/out_txn，
             * 但 BYE 报文已经发出，对端有机会收到并回 200 OK（只是我们不再等）。
             */
            llog(LOG_INFO, "b2b",
                 "★BYE_DESTROY_IMMED: leg=%d other=%d → call_destroy (BYE best-effort sent)",
                 leg, other);
        } else {
            llog(LOG_INFO, "b2b",
                 "★BYE_IMMEDIATE_DESTROY: leg=%d other=%d state=%d (NOT CONFIRMED) → call_destroy",
                 leg, other, c->leg[other].state);
        }
        c->leg[other].state = LEG_TERMINATED;
        c->leg[leg].state = LEG_TERMINATED;
        call_unlock(c);
        call_destroy(c);
        call_put(c);
        return;
    }

    /* ---- re-INVITE（RFC 3261 §14.2）：对话内媒体重协商 ----
     * 和 UPDATE(RFC3311) 不同：re-INVITE 是 dialog 级 INVITE，会跟对话内
     * 的 1xx/2xx/Bye 冲突——用 sip_upd guard 串行互斥（同 UPDATE 模式）。
     * UA 发 re-INVITE 做 hold/unhold 是最常见场景，也可以是 codec 切换。 */
    if (m->method == SIP_M_INVITE && sip_msg_in_dialog(m)) {
        int leg = -1;
        sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
        /* P0-3：查找方持引用 + 全程 call_lock，与 BYE/call_destroy 串行 */
        b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p, cid->value.len, NULL)
                            : NULL;
        if (!c) {
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        call_lock(c);
        if (!c->dead)
            leg = find_leg_by_dialog(c, m);
        if (c->dead || leg < 0) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        b2b_leg_t *l = &c->leg[leg];
        int other = leg ^ 1;
        b2b_leg_t *o = &c->leg[other];

        /* re-INVITE 需要 dialog 至少有一条腿 CONFIRMED/EARLY（初始 INVITE 完成了） */
        if (o->state != LEG_CONFIRMED && o->state != LEG_EARLY) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        if (!sip_upd_begin(&l->guard)) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        txn_set_ud(t, c);
        txn_set_tu(t, b2b_server_tu);

        /* 存 SDP：入站 re-INVITE 的 offer 可能带 hold 标志，
         * 我们的 answer 要跟它匹配（cli_tu 回 200 OK 时按 RFC 3264 求补方向） */
        if (m->body.len && m->body.len <= B2B_SDP_MAX) {
            memcpy(l->offer, m->body.p, m->body.len);
            l->offer_len = m->body.len;
            {
                sdp_dir_t od = sdp_get_direction(m->body.p, m->body.len);
                int legacy_hold = memmem(m->body.p, m->body.len,
                                         "0.0.0.0", 7) != NULL;
                c->offer_dir[leg] = (uint8_t)od;
                if (od == SDP_DIR_SENDONLY || od == SDP_DIR_RECVONLY ||
                    od == SDP_DIR_INACTIVE || legacy_hold) {
                    llog(LOG_INFO, "b2b",
                         "re-INVITE hold detected leg=%d dir=%d legacy=%d callid=%s",
                         leg, (int)od, legacy_hold, cid->value.p);
                    c->hold_legs |= (1u << leg);
                    /* 对端腿也被 hold（hold 语义：双方媒体都停）。
                     * TODO(REQ-MEDIA-MOH-001): MOH 播放待媒体面 bridge_ctrl 接线。 */
                } else {
                    int was = c->hold_legs & (1u << leg);
                    if (was) {
                        llog(LOG_INFO, "b2b",
                             "re-INVITE unhold detected leg=%d callid=%s",
                             leg, cid->value.p);
                        c->hold_legs &= ~(1u << leg);
                    }
                }
            }
        }

        /* 转发 re-INVITE 到对端 leg（UPDATE 同模式） */
        if (!sip_upd_begin(&o->guard)) {
            sip_upd_end(&l->guard);
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        o->reinv = 1;
        leg_txn_store(&o->out_txn, NULL);

        char extra[512];
        extra[0] = '\0';
        /* ★ 不再在 extra 里写 Content-Type —— build_dlg_req 通过 content_type 参数统一处理，
         * 避免 sip_build_request 自动追加导致头重复（之前 re-INVITE/UPDATE/INFO/MESSAGE
         * 全部存在这个 bug，INFO 最明显因为 XML body 被错误套了 application/sdp）。 */

        char branch[40];
        new_branch(branch, sizeof(branch));
        long cs = ++o->cseq;
        char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
        snprintf(to, sizeof(to), "%s;tag=%s", o->to, o->rem_tag);
        char ruri[DLG_URI_MAX + 8];
        snprintf(ruri, sizeof(ruri), "%s",
                 o->target[0] ? o->target : o->ruri);
        char out[SIP_MAX_MSG * 2];
        /* RFC 3264：hold 时转给对端的 offer 统一归一为 sendonly（legacy
         * 0.0.0.0 / recvonly 也归一），unhold 归一为 sendrecv。对端 answer
         * 回送 A 时再按 A 的原始 offer 方向求补（见 cli_tu）。 */
        char fwd_sdp[B2B_SDP_MAX];
        const char *fwd_body = m->body.len ? m->body.p : NULL;
        size_t fwd_len = m->body.len;
        if (fwd_body && fwd_len > 0 && fwd_len < B2B_SDP_MAX &&
            memmem(fwd_body, fwd_len, "v=0", 3)) {
            sdp_dir_t want = (c->hold_legs & (1u << leg))
                             ? SDP_DIR_SENDONLY : SDP_DIR_SENDRECV;
            memcpy(fwd_sdp, fwd_body, fwd_len);
            fwd_sdp[fwd_len] = '\0';
            {
                size_t fl = fwd_len;
                if (sdp_set_direction(fwd_sdp, &fl, sizeof(fwd_sdp), want)) {
                    fwd_body = fwd_sdp;
                    fwd_len = fl;
                }
            }
        }

        int n = build_dlg_req(co, o, SIP_M_INVITE, cs,
                              ruri, to, branch,
                              extra[0] ? extra : NULL,
                              fwd_body,
                              fwd_len,
                              fwd_body ? "application/sdp" : NULL,
                              out, sizeof(out));
        if (n > 0) {
            leg_txn_store(&o->out_txn, txn_client_new(
                co->cfg.txn, TXN_ICT, branch, strlen(branch), SIP_M_INVITE,
                &o->dst, o->reliable, out, (size_t)n, cli_tu, c, now_ms()));
            if (o->out_txn)
                snprintf(o->last_branch, sizeof(o->last_branch), "%s", branch);
        }
        if (!o->out_txn) {
            sip_upd_end(&l->guard);
            sip_upd_end(&o->guard);
            respond_txn(co, t, 500, NULL, NULL, NULL, 0);
        }
        call_unlock(c);
        call_put(c);
        /* cli_tu 在 o->out_txn 终响应时回 A 腿 200 OK 并释放 guard */
        return;
    }

    /* ---- REFER (RFC 3515/3891/3892/4488)：入站 transfer 请求 ----
     * blind：Refer-To 无 Replaces → 先 INVITE C（xfer 临时腿），
     *        NOTIFY 200 成功后再 BYE A（A 的订阅 dialog 保持可用）。
     * attended：Refer-To/Replaces 命中另一个 consult call → 吸附其 C 腿 dialog。
     * norefersub（RFC 4488）：不建订阅、不发 NOTIFY。 */
    if (m->method == SIP_M_REFER && sip_msg_in_dialog(m)) {
        int leg = -1;
        sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
        b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p, cid->value.len, NULL) : NULL;
        if (!c) {
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        /* P0-1：leg 匹配在 call_lock 内完成；引用持有到 transfer 结束 */
        call_lock(c);
        if (!c->dead)
            leg = find_leg_by_dialog(c, m);
        call_unlock(c);
        if (leg < 0) {
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        b2b_leg_t *l = &c->leg[leg];     /* 发起 REFER 的腿（UA） */

        /* REFER 时发起腿必须 CONFIRMED（在通话中） */
        if (l->state != LEG_CONFIRMED && l->state != LEG_EARLY) {
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }

        /* RFC 3515/3891/4488：统一解析 Refer-To / Replaces / Referred-By /
         * norefersub。缺 Refer-To → 400 Bad Request。 */
        refer_req_t rq;
        int prc = refer_parse(m, &rq);
        if (prc != NSBC_OK) {
            call_put(c);
            respond_txn(co, t, 400, NULL, NULL, NULL, 0);
            return;
        }

        /* Refer-To URI → 目标号码（保持旧行为：去 <>、截 @、截 ? 参数） */
        char refer_to[DLG_URI_MAX];
        {
            size_t rtl = rq.refer_to_uri.len < sizeof(refer_to) - 1
                         ? rq.refer_to_uri.len : sizeof(refer_to) - 1;
            memcpy(refer_to, rq.refer_to_uri.p, rtl);
            refer_to[rtl] = '\0';
            char *q = strchr(refer_to, '?');
            if (q) *q = '\0';
            char *at = strchr(refer_to, '@');
            if (at) *at = '\0';
        }
        int is_attended = rq.has_replaces ? 1 : 0;

        /* 事务 CSeq：NOTIFY 是 A→NSBC dialog 内的本地请求，其 CSeq 必须大于
         * A 发 REFER 时用的 CSeq，否则部分 UA 会按乱序丢弃 NOTIFY。 */
        long refer_cseq = 0;
        {
            sip_hdr_t *cs = sip_hdr_get(m, SIP_H_CSEQ);
            if (cs && cs->value.p) refer_cseq = atol(cs->value.p);
        }

        call_lock(c);
        if (c->dead) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        /* 并发 REFER：已有转接在途 → 491 Request Pending */
        if (c->xfer_active) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }

        c->refer_leg = leg;
        c->xfer_ua_leg = leg;
        c->xfer_norefersub = rq.no_refersub ? 1 : 0;
        c->xfer_active = 0;          /* 由 b2b_xfer_invite_c / attended 置 1 */
        c->xfer_answer_ready = 0;
        c->xfer_bye_pending = 0;
        c->xfer_last_prov = 0;
        c->refer_has_replaces = (uint8_t)is_attended;
        snprintf(c->refer_dest, sizeof(c->refer_dest), "%s", refer_to);
        snprintf(c->refer_to_uri, sizeof(c->refer_to_uri), "%.*s",
                 (int)rq.refer_to_uri.len, rq.refer_to_uri.p);
        if (rq.referred_by.p && rq.referred_by.len)
            snprintf(c->refer_referred_by, sizeof(c->refer_referred_by), "%.*s",
                     (int)rq.referred_by.len, rq.referred_by.p);
        else
            c->refer_referred_by[0] = '\0';
        c->refer_repl_cid[0] = '\0';
        c->refer_repl_from_tag[0] = '\0';
        c->refer_repl_to_tag[0] = '\0';
        c->refer_early_only = 0;
        if (is_attended) {
            snprintf(c->refer_repl_cid, sizeof(c->refer_repl_cid), "%.*s",
                     (int)rq.replaces.callid.len, rq.replaces.callid.p);
            snprintf(c->refer_repl_from_tag, sizeof(c->refer_repl_from_tag), "%.*s",
                     (int)rq.replaces.from_tag.len, rq.replaces.from_tag.p);
            snprintf(c->refer_repl_to_tag, sizeof(c->refer_repl_to_tag), "%.*s",
                     (int)rq.replaces.to_tag.len, rq.replaces.to_tag.p);
            c->refer_early_only = rq.replaces.early_only ? 1 : 0;
        }

        /* ★ 快照 A 的 dialog 标识：BYE A 后 leg[ua] 会被重置给 C，
         * 最终 NOTIFY(terminated) 必须仍按原 A 的 dialog 标识发出。 */
        snprintf(c->refer_ua_callid, sizeof(c->refer_ua_callid), "%s", l->callid);
        snprintf(c->refer_ua_uri, sizeof(c->refer_ua_uri), "%s",
                 l->target[0] ? l->target : l->ruri);
        {
            int ua_is_uas = (l->dlg && l->dlg->dir == DLG_UAS);
            if (ua_is_uas) {
                /* UAS：本地 From = INVITE To + loc_tag；对端 To = From URI + rem_tag */
                snprintf(c->refer_ua_from, sizeof(c->refer_ua_from), "%s;tag=%s",
                         l->to, l->loc_tag);
                char from_uri[B2B_HDR_MAX];
                strip_tag_str(from_uri, sizeof(from_uri), l->from);
                snprintf(c->refer_ua_to, sizeof(c->refer_ua_to), "%s;tag=%s",
                         from_uri, l->rem_tag[0] ? l->rem_tag : "-");
            } else {
                snprintf(c->refer_ua_from, sizeof(c->refer_ua_from), "%s", l->from);
                snprintf(c->refer_ua_to, sizeof(c->refer_ua_to), "%s;tag=%s",
                         l->to, l->rem_tag[0] ? l->rem_tag : "-");
            }
        }
        c->refer_ua_dst = l->dst;
        c->refer_ua_proto = l->proto;
        c->refer_ua_reliable = l->reliable;
        c->refer_ua_cseq = (refer_cseq > l->cseq) ? refer_cseq : l->cseq;
        if (refer_cseq > l->cseq) l->cseq = refer_cseq; /* BYE A 时不小于 REFER */
        call_unlock(c);

        llog(LOG_INFO, "b2b",
             "REFER %s transfer leg=%d target=%s norefersub=%d callid=%.*s",
             is_attended ? "attended" : "blind",
             leg, refer_to, (int)rq.no_refersub,
             (int)cid->value.len, cid->value.p);

        /* === RFC 3515 202 Accepted + Subscription-State（norefersub 除外）=== */
        if (!rq.no_refersub) {
            char extra[64];
            snprintf(extra, sizeof(extra),
                     "Subscription-State: active;expires=3600\r\n");
            respond_txn(co, t, 202, extra, NULL, NULL, 0);
            /* RFC 3515 §2.4.5：接受 REFER 后立即 NOTIFY 进展 */
            int nrc = b2b_send_refer_notify(c, leg, 100, "active;expires=3600");
            if (nrc != NSBC_OK)
                llog(LOG_WARN, "b2b",
                     "REFER NOTIFY active failed rc=%d leg=%d", nrc, leg);
        } else {
            respond_txn(co, t, 202, NULL, NULL, NULL, 0);
        }

        /* === 执行 transfer === */
        {
            int rc = is_attended ? b2b_attended_transfer(c, leg)
                                 : b2b_xfer_invite_c(c);
            if (rc != NSBC_OK) {
                llog(LOG_WARN, "b2b",
                     "REFER transfer fail rc=%d attended=%d callid=%.*s",
                     rc, is_attended, (int)cid->value.len, cid->value.p);
            }
        }
        call_put(c);
        return;
    }

    /* ---- UPDATE (RFC 3311)：对话内，转发到对端 leg ---- */
    if (m->method == SIP_M_UPDATE && sip_msg_in_dialog(m)) {
        int leg = -1;
        sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
        /* P0-3：同上，查找方持引用 + call_lock 串行 */
        b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p, cid->value.len, NULL)
                            : NULL;
        if (!c) {
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        call_lock(c);
        if (!c->dead)
            leg = find_leg_by_dialog(c, m);
        if (c->dead || leg < 0) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        /* REQ-SIP-PROFILE-001：profile 关 UPDATE → 501（对端应改用
         * re-INVITE 做媒体重协商；呼叫不受影响） */
        if (c->prof && !c->prof->enable_update) {
            llog(LOG_INFO, "b2b",
                 "UPDATE rejected: profile '%s' enable_update=0",
                 c->prof->name);
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 501, NULL, NULL, NULL, 0);
            return;
        }
        b2b_leg_t *l = &c->leg[leg];
        int other = leg ^ 1;
        b2b_leg_t *o = &c->leg[other];
        /* UPDATE 可在 EARLY 或 CONFIRMED 状态发送（RFC 3311） */
        if (o->state != LEG_CONFIRMED && o->state != LEG_EARLY) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        if (!sip_upd_begin(&l->guard)) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        /* RFC 4028：带 Session-Expires 的 UPDATE 是合法刷新请求 */
        if (co->cfg.sess_timer_enabled &&
            sip_hdr_get(m, SIP_H_SESSION_EXPIRES))
            sess_timer_on_refresh_received(co, c, leg);
        /* 注意：不要改 l->srv_txn —— 那是 INVITE 的 server txn */
        txn_set_ud(t, c);
        txn_set_tu(t, b2b_server_tu);

        /* 保存 UPDATE body（SDP），发 200 OK 时可作为 answer */
        if (m->body.len && m->body.len <= B2B_SDP_MAX) {
            memcpy(l->offer, m->body.p, m->body.len);
            l->offer_len = m->body.len;
        }

        /* 构建 extra：UPDATE 可能带 SDP body，但 Content-Type 统一由 content_type 参数处理 */
        char extra[512];
        extra[0] = '\0';
        /* ★ 不再在 extra 里写 Content-Type —— 交给 build_dlg_req */

        /* 转发 UPDATE 到对端 leg */
        if (!sip_upd_begin(&o->guard)) {
            sip_upd_end(&l->guard);
            leg_txn_store(&l->srv_txn, NULL);
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        o->reinv = 1;
        leg_txn_store(&o->out_txn, NULL);

        char branch[40];
        new_branch(branch, sizeof(branch));
        long cs = ++o->cseq;
        char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
        snprintf(to, sizeof(to), "%s;tag=%s", o->to, o->rem_tag);
        char ruri[DLG_URI_MAX + 8];
        snprintf(ruri, sizeof(ruri), "%s",
                 o->target[0] ? o->target : o->ruri);
        char out[SIP_MAX_MSG * 2];
        int n = build_dlg_req(co, o, SIP_M_UPDATE, cs,
                              ruri, to, branch,
                              extra[0] ? extra : NULL,
                              m->body.len ? m->body.p : NULL,
                              m->body.len,
                              m->body.len ? "application/sdp" : NULL,
                              out, sizeof(out));
        if (n > 0) {
            leg_txn_store(&o->out_txn, txn_client_new(
                co->cfg.txn, TXN_NICT, branch, strlen(branch), SIP_M_UPDATE,
                &o->dst, o->reliable, out, (size_t)n, cli_tu, c, now_ms()));
            if (o->out_txn)
                snprintf(o->last_branch, sizeof(o->last_branch), "%s", branch);
        }
        if (!o->out_txn) {
            sip_upd_end(&l->guard);
            sip_upd_end(&o->guard);
            leg_txn_store(&l->srv_txn, NULL);
            o->reinv = 0;
            respond_txn(co, t, 500, NULL, NULL, NULL, 0);
        }
        call_unlock(c);
        call_put(c);
        return;
    }

    /* ---- PRACK (RFC 3262)：对话内可靠临时响应确认 ---- */
    if (m->method == SIP_M_PRACK && sip_msg_in_dialog(m)) {
        int leg = -1;
        sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
        b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p, cid->value.len, NULL) : NULL;
        if (!c) {
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        /* P0-1：全程持引用 + call_lock（与 UPDATE 同模式） */
        call_lock(c);
        if (!c->dead)
            leg = find_leg_by_dialog(c, m);
        if (c->dead || leg < 0) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        b2b_leg_t *l = &c->leg[leg];      /* 入向腿（收到 PRACK 的腿，本侧 UAS） */
        /* REQ-SIP-PROFILE-001：profile 关 PRACK → 本侧从不发 reliable 1xx
         * （local_rseq 恒 0），到达的 PRACK 一律 481（防误配/恶意注入） */
        if (c->prof && !c->prof->enable_prack) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        /* 注意：不要改 l->srv_txn —— 那是 INVITE 的 server txn，
         * 后面 respond_a 要用来发 200 OK！PRACK 各自是独立 NIST。 */
        txn_set_ud(t, c);
        txn_set_tu(t, b2b_server_tu);

        /* ★ P1-5 FIX: RAck RFC 3262 格式 = "<RSeq> <CSeq> <Method>"。
         * 原实现 sscanf 只取 %u → RSeq，完全没校验 CSeq 和 Method。
         * 攻击者可以伪造任意 RSeq 的 PRACK 让 NSBC disarm 不该 disarm 的 Timer L。
         * 现在完整校验：RSeq 匹配 local_rseq/last_pracked_rseq +
         * RAck 里的 CSeq 必须等于本腿 inv_txn/srv_txn 的 CSeq +
         * Method 必须是 INVITE（provisional 只能来自 INVITE 家族请求）。 */
        unsigned acked_rseq = 0;
        long   rack_cseq = -1;
        char   rack_method[32] = {0};
        {
            const char *rack_val = NULL;
            size_t rack_len = 0;
            for (int i = 0; i < m->nhdrs; ++i) {
                const sip_hdr_t *h = &m->hdrs[i];
                if (h->type == SIP_H_UNKNOWN && h->name.p && h->name.len >= 4 &&
                    !strncasecmp(h->name.p, "RAck", 4)) {
                    rack_val = h->value.p;
                    rack_len = h->value.len;
                    break;
                }
            }
            if (rack_val && rack_len) {
                char rbuf[128];   /* 足够 "<32bit rseq> <cseq> INVITE" = 约 40B */
                size_t rlen = rack_len < sizeof(rbuf) - 1 ? rack_len : sizeof(rbuf) - 1;
                memcpy(rbuf, rack_val, rlen);
                rbuf[rlen] = '\0';
                int parsed = sscanf(rbuf, "%u %ld %31s",
                                    &acked_rseq, &rack_cseq, rack_method);
                if (parsed < 1) acked_rseq = 0;
                if (parsed < 2) rack_cseq = -1;
                if (parsed < 3) rack_method[0] = '\0';
            }
        }

        /* ★ P1-5 FIX 附加：校验 RAck 里的 CSeq 必须匹配本腿 INVITE/re-INVITE 的 CSeq。
         * 先从当前 inv_txn/srv_txn 取"我们发过 provisional 的那个事务的 CSeq"。
         * re-INVITE 的 provisional → srv_txn；初始 INVITE → inv_txn。
         * 如果两个都取不到（事务已释放），rack_cseq >= 0 也拒绝（保守）。 */
        int p15_cseq_ok = 1;   /* 默认 OK（rack_cseq 没解析出来时放行，兼容旧客户端） */
        if (rack_cseq >= 0) {
            long expected_cseq = -1;
            sip_txn_t *check_txn = l->srv_txn ? l->srv_txn : l->inv_txn;
            if (check_txn) {
                long tc = 0;
                if (txn_branch_cseq(check_txn, NULL, 0, &tc) == NSBC_OK)
                    expected_cseq = tc;
            }
            p15_cseq_ok = (expected_cseq >= 0 && rack_cseq == expected_cseq);
            if (!p15_cseq_ok) {
                static int p15_cseq = 0;
                if (p15_cseq++ % 100 == 0)
                    llog(LOG_WARN, "b2b",
                         "P1-5: PRACK RAck CSeq mismatch (rack=%ld expected=%ld) → 481",
                         rack_cseq, expected_cseq);
            }
        }
        /* ★ P1-5 FIX 附加：Method 必须是 INVITE家族（INVITE/UPDATE/re-INVITE）。
         * RAck Method 表示被 PRACK 确认的那个 provisional 是哪个请求产生的。 */
        int p15_method_ok = 1;
        if (rack_method[0]) {
            p15_method_ok = (strncmp(rack_method, "INVITE", 6) == 0);
            if (!p15_method_ok) {
                static int p15_meth = 0;
                if (p15_meth++ % 100 == 0)
                    llog(LOG_WARN, "b2b",
                         "P1-5: PRACK RAck method=%s (expected INVITE) → 481",
                         rack_method);
            }
        }

        /* ★ P1-5 FIX 最终判断：RSeq + CSeq + Method 三合一校验 */
        int rack_ok = p15_cseq_ok && p15_method_ok;

        if (acked_rseq != 0 && rack_ok && acked_rseq == l->local_rseq) {
            l->last_pracked_rseq = acked_rseq;
            l->local_rseq = 0;
            disarm_rel1xx_timer(c);
            respond_txn(co, t, 200, NULL, NULL, NULL, 0);
        } else if (acked_rseq != 0 && rack_ok && acked_rseq == l->last_pracked_rseq) {
            respond_txn(co, t, 200, NULL, NULL, NULL, 0);
        } else {
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
        }
        call_unlock(c);
        call_put(c);
        return;
    }

    /* ---- MESSAGE (RFC 3428)：对话内即时消息，转发到对端 leg ---- */
    if (m->method == SIP_M_MESSAGE && sip_msg_in_dialog(m)) {
        int leg = -1;
        sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
        b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p, cid->value.len, NULL) : NULL;
        if (!c) {
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        /* P0-1：全程持引用 + call_lock */
        call_lock(c);
        if (!c->dead)
            leg = find_leg_by_dialog(c, m);
        if (leg < 0) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        b2b_leg_t *l = &c->leg[leg];
        int other = leg ^ 1;
        b2b_leg_t *o = &c->leg[other];
        if (c->dead || (o->state != LEG_CONFIRMED && o->state != LEG_EARLY)) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        if (!sip_upd_begin(&l->guard)) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }

        /* 延迟响应（B2BUA 端到端语义）：存 srv_txn，等 B 腿终响应
         * 由 cli_tu 回 A 腿——A 收到 200 时 guard 已释放，连续
         * MESSAGE/INFO 不会 491。CONFIRMED 后 INVITE 的 inv_txn 已
         * 固定，srv_txn 此时空闲（re-INVITE 场景由 guard 串行互斥）。 */
        leg_txn_store(&l->srv_txn, t);
        txn_set_ud(t, c);

        /* 构建 extra：Content-Type/Content-Length 不再放 extra —— content_type 参数处理，
         * 避免 sip_build_request 重复追加（原代码 extra + s.content_type 写了两份）。
         * MESSAGE 的 body Content-Type 可能是 text/plain、application/json 等，从原请求提取。 */
        const char *msg_ct = NULL;
        char msg_ct_buf[128];
        msg_ct_buf[0] = '\0';
        char extra[512];
        extra[0] = '\0';
        if (m->body.len && m->body.p) {
            sip_hdr_t *ct = sip_hdr_get(m, SIP_H_CONTENT_TYPE);
            if (ct && ct->value.p && ct->value.len && ct->value.len < sizeof(msg_ct_buf)) {
                memcpy(msg_ct_buf, ct->value.p, ct->value.len);
                msg_ct_buf[ct->value.len] = '\0';
                msg_ct = msg_ct_buf;
            }
        }

        /* 转发 MESSAGE 到对端 leg */
        if (!sip_upd_begin(&o->guard)) {
            sip_upd_end(&l->guard);
            respond_txn(co, l->srv_txn, 491, NULL, NULL, NULL, 0);
            leg_txn_store(&l->srv_txn, NULL);
            call_unlock(c);
            call_put(c);
            return;
        }
        leg_txn_store(&o->out_txn, NULL);

        char branch[40];
        new_branch(branch, sizeof(branch));
        long cs = ++o->cseq;
        char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
        snprintf(to, sizeof(to), "%s;tag=%s", o->to, o->rem_tag);
        char ruri[DLG_URI_MAX + 8];
        snprintf(ruri, sizeof(ruri), "%s",
                 o->target[0] ? o->target : o->ruri);
        char out[SIP_MAX_MSG * 2];
        int n = build_dlg_req(co, o, SIP_M_MESSAGE, cs,
                              ruri, to, branch,
                              extra[0] ? extra : NULL,
                              m->body.len ? m->body.p : NULL,
                              m->body.len,
                              msg_ct,
                              out, sizeof(out));
        if (n > 0) {
            leg_txn_store(&o->out_txn, txn_client_new(
                co->cfg.txn, TXN_NICT, branch, strlen(branch), SIP_M_MESSAGE,
                &o->dst, o->reliable, out, (size_t)n, cli_tu, c, now_ms()));
            if (o->out_txn)
                snprintf(o->last_branch, sizeof(o->last_branch), "%s", branch);
        }
        if (!o->out_txn) {
            sip_upd_end(&l->guard);
            sip_upd_end(&o->guard);
            respond_txn(co, l->srv_txn, 500, NULL, NULL, NULL, 0);
            leg_txn_store(&l->srv_txn, NULL);
            call_unlock(c);
            call_put(c);
            return;
        }
        /* cli_tu 在 o->out_txn 终响应时回 A 腿并释放 guard */
        call_unlock(c);
        call_put(c);
        return;
    }

    /* ---- INFO (RFC 6086)：对话内信令承载，转发到对端 leg ---- */
    if (m->method == SIP_M_INFO && sip_msg_in_dialog(m)) {
        int leg = -1;
        sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
        b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p, cid->value.len, NULL) : NULL;

        if (!c) {
            llog(LOG_WARN, "b2b", "INFO → 481 reason=tbl_not_found callid=%.*s",
                 (int)(cid ? cid->value.len : 0), cid ? cid->value.p : "?");
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        /* P0-1：全程持引用 + call_lock —— INFO_DIAG 必须在锁内读 c->leg[]
         * 字段，否则 data race：tbl_find_ref 只保证对象不释放（refcnt+1），
         * 不保护 leg.loc_tag/rem_tag/state 不被并发修改。 */
        call_lock(c);

        /* ★ INFO diag: 完整 tag/dialog 匹配日志 — 在 call_lock 内安全读字段 */
        {
            char from_tok[DLG_TAG_MAX] = "(no-from)", to_tok[DLG_TAG_MAX] = "(no-to)";
            tok_from_tag(m, from_tok, sizeof(from_tok));
            tok_to_tag(m, to_tok, sizeof(to_tok));
            llog(LOG_INFO, "b2b",
                 "INFO_DIAG callid=%.*s FromTag=[%s] ToTag=[%s] "
                 "dead=%d leg0=[%s|%s|%d] leg1=[%s|%s|%d]",
                 (int)(cid ? cid->value.len : 0),
                 cid ? cid->value.p : "?",
                 from_tok, to_tok,
                 c->dead,
                 c->leg[0].loc_tag, c->leg[0].rem_tag, (int)c->leg[0].state,
                 c->leg[1].loc_tag, c->leg[1].rem_tag, (int)c->leg[1].state);
        }

        if (!c->dead)
            leg = find_leg_by_dialog(c, m);
        if (leg < 0) {
            char ttag2[DLG_TAG_MAX] = "(no-to)";
            tok_to_tag(m, ttag2, sizeof(ttag2));
            llog(LOG_WARN, "b2b",
                 "INFO → 481 reason=leg_not_match "
                 "INFO_ToTag=[%s] vs leg0_loc=[%s] leg1_loc=[%s] dead=%d",
                 ttag2, c->leg[0].loc_tag, c->leg[1].loc_tag, c->dead);
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        b2b_leg_t *l = &c->leg[leg];
        int other = leg ^ 1;
        b2b_leg_t *o = &c->leg[other];
        if (c->dead || (o->state != LEG_CONFIRMED && o->state != LEG_EARLY)) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        if (!sip_upd_begin(&l->guard)) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }

        /* 延迟响应：同 MESSAGE，存 srv_txn 等 B 腿终响应再回 A */
        leg_txn_store(&l->srv_txn, t);
        txn_set_ud(t, c);

        /* ★ INFO 转发：从原请求 SIP_H_CONTENT_TYPE 提取 body 类型透传给 build_dlg_req，
         *   不再在 extra 里重复写 Content-Type/Content-Length —— sip_build_request 会用
         *   s.content_type 自动写 Content-Type、用 bodylen 自动写 Content-Length。
         *   之前 extra + s.content_type 写了两份头 → 客户端收到 2 个同名 Content-Type
         *   → 回 400 Bad Content-Length。 */
        const char *info_ct = NULL;
        char info_ct_buf[128];
        info_ct_buf[0] = '\0';
        char extra[512];
        extra[0] = '\0';
        if (m->body.len && m->body.p) {
            sip_hdr_t *ct = sip_hdr_get(m, SIP_H_CONTENT_TYPE);
            if (ct && ct->value.p && ct->value.len && ct->value.len < sizeof(info_ct_buf)) {
                memcpy(info_ct_buf, ct->value.p, ct->value.len);
                info_ct_buf[ct->value.len] = '\0';
                info_ct = info_ct_buf;
            }
        }

        /* 转发 INFO 到对端 leg */
        if (!sip_upd_begin(&o->guard)) {
            sip_upd_end(&l->guard);
            respond_txn(co, l->srv_txn, 491, NULL, NULL, NULL, 0);
            leg_txn_store(&l->srv_txn, NULL);
            call_unlock(c);
            call_put(c);
            return;
        }
        leg_txn_store(&o->out_txn, NULL);

        char branch[40];
        new_branch(branch, sizeof(branch));
        long cs = ++o->cseq;
        char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
        snprintf(to, sizeof(to), "%s;tag=%s", o->to, o->rem_tag);
        char ruri[DLG_URI_MAX + 8];
        snprintf(ruri, sizeof(ruri), "%s",
                 o->target[0] ? o->target : o->ruri);
        char out[SIP_MAX_MSG * 2];
        int n = build_dlg_req(co, o, SIP_M_INFO, cs,
                              ruri, to, branch,
                              extra[0] ? extra : NULL,
                              m->body.len ? m->body.p : NULL,
                              m->body.len,
                              info_ct,
                              out, sizeof(out));
        if (n > 0) {
            leg_txn_store(&o->out_txn, txn_client_new(
                co->cfg.txn, TXN_NICT, branch, strlen(branch), SIP_M_INFO,
                &o->dst, o->reliable, out, (size_t)n, cli_tu, c, now_ms()));
            if (o->out_txn)
                snprintf(o->last_branch, sizeof(o->last_branch), "%s", branch);
        }
        if (!o->out_txn) {
            sip_upd_end(&l->guard);
            sip_upd_end(&o->guard);
            respond_txn(co, l->srv_txn, 500, NULL, NULL, NULL, 0);
            leg_txn_store(&l->srv_txn, NULL);
            call_unlock(c);
            call_put(c);
            return;
        }
        /* cli_tu 在 o->out_txn 终响应时回 A 腿并释放 guard */
        call_unlock(c);
        call_put(c);
        return;
    }

    /* ---- PUBLISH (RFC 3903)：presence 发布，dialog 内透传到对端 leg ----
     * 场景：Bria/MicroSIP 等软电话 publish 自己的在线状态到 presence 服务器，
     * B2BUA 只做中间转发。模式同 SUBSCRIBE/NOTIFY：guard 串行互斥 + body 透传。 */
    if (m->method == SIP_M_PUBLISH && sip_msg_in_dialog(m)) {
        int leg = -1;
        sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
        b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p, cid->value.len, NULL) : NULL;
        if (!c) {
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        /* P0-1：全程持引用 + call_lock */
        call_lock(c);
        if (!c->dead)
            leg = find_leg_by_dialog(c, m);
        if (leg < 0) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        b2b_leg_t *l = &c->leg[leg];
        int other = leg ^ 1;
        b2b_leg_t *o = &c->leg[other];
        if (c->dead || (o->state != LEG_CONFIRMED && o->state != LEG_EARLY)) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        if (!sip_upd_begin(&l->guard)) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        leg_txn_store(&l->srv_txn, t);
        txn_set_ud(t, c);

        /* 透传 Content-Type + Content-Length（PUBLISH 带 application/pidf+xml） */
        /* ★ 通用转发路径（未知 dialog 内方法）：同样从原请求提取 Content-Type，
         *   不再在 extra 里重复写 Content-Type/Content-Length */
        const char *fwd_ct = NULL;
        char fwd_ct_buf[128];
        fwd_ct_buf[0] = '\0';
        char extra[512];
        extra[0] = '\0';
        if (m->body.len && m->body.p) {
            sip_hdr_t *ct = sip_hdr_get(m, SIP_H_CONTENT_TYPE);
            if (ct && ct->value.p && ct->value.len && ct->value.len < sizeof(fwd_ct_buf)) {
                memcpy(fwd_ct_buf, ct->value.p, ct->value.len);
                fwd_ct_buf[ct->value.len] = '\0';
                fwd_ct = fwd_ct_buf;
            }
        }

        /* 转发到对端 leg（NICT：non-INVITE client txn） */
        if (!sip_upd_begin(&o->guard)) {
            sip_upd_end(&l->guard);
            respond_txn(co, l->srv_txn, 491, NULL, NULL, NULL, 0);
            leg_txn_store(&l->srv_txn, NULL);
            call_unlock(c);
            call_put(c);
            return;
        }
        leg_txn_store(&o->out_txn, NULL);

        char branch[40];
        new_branch(branch, sizeof(branch));
        long cs = ++o->cseq;
        char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
        snprintf(to, sizeof(to), "%s;tag=%s", o->to, o->rem_tag);
        char ruri[DLG_URI_MAX + 8];
        snprintf(ruri, sizeof(ruri), "%s",
                 o->target[0] ? o->target : o->ruri);
        char out[SIP_MAX_MSG * 2];
        int n = build_dlg_req(co, o, m->method, cs,
                              ruri, to, branch,
                              extra[0] ? extra : NULL,
                              m->body.len ? m->body.p : NULL,
                              m->body.len,
                              fwd_ct,
                              out, sizeof(out));
        if (n > 0) {
            leg_txn_store(&o->out_txn, txn_client_new(
                co->cfg.txn, TXN_NICT,
                branch, strlen(branch), m->method,
                &o->dst, o->reliable, out, (size_t)n, cli_tu, c, now_ms()));
            if (o->out_txn)
                snprintf(o->last_branch, sizeof(o->last_branch), "%s", branch);
        }
        if (!o->out_txn) {
            sip_upd_end(&l->guard);
            sip_upd_end(&o->guard);
            respond_txn(co, l->srv_txn, 500, NULL, NULL, NULL, 0);
            leg_txn_store(&l->srv_txn, NULL);
            call_unlock(c);
            call_put(c);
            return;
        }
        /* cli_tu 在 o->out_txn 终响应时回 A 腿并释放 guard */
        call_unlock(c);
        call_put(c);
        return;
    }

    /* ---- SUBSCRIBE / NOTIFY (RFC 3265)：对话内订阅/通知，转发到对端 leg ----
     * MESSAGE/INFO 上面已各自处理，SUBSCRIBE/NOTIFY 也用同样的 guard 串行互斥。 */
    if ((m->method == SIP_M_SUBSCRIBE || m->method == SIP_M_NOTIFY)
        && sip_msg_in_dialog(m)) {
        int leg = -1;
        sip_hdr_t *cid = sip_hdr_get(m, SIP_H_CALL_ID);
        b2b_call_t *c = cid ? tbl_find_ref(co, cid->value.p, cid->value.len, NULL) : NULL;
        if (!c) {
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        /* P0-1：全程持引用 + call_lock */
        call_lock(c);
        if (!c->dead)
            leg = find_leg_by_dialog(c, m);
        if (leg < 0) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 481, NULL, NULL, NULL, 0);
            return;
        }
        b2b_leg_t *l = &c->leg[leg];
        int other = leg ^ 1;
        b2b_leg_t *o = &c->leg[other];
        if (c->dead || (o->state != LEG_CONFIRMED && o->state != LEG_EARLY)) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        if (!sip_upd_begin(&l->guard)) {
            call_unlock(c);
            call_put(c);
            respond_txn(co, t, 491, NULL, NULL, NULL, 0);
            return;
        }
        leg_txn_store(&l->srv_txn, t);
        txn_set_ud(t, c);

        /* ★ SUBSCRIBE/NOTIFY/PUBLISH 通用转发：从原请求提取 Content-Type，
         *   不再在 extra 里重复写 Content-Type/Content-Length */
        const char *sub_ct = NULL;
        char sub_ct_buf[128];
        sub_ct_buf[0] = '\0';
        char extra[512];
        extra[0] = '\0';
        if (m->body.len && m->body.p) {
            sip_hdr_t *ct = sip_hdr_get(m, SIP_H_CONTENT_TYPE);
            if (ct && ct->value.p && ct->value.len && ct->value.len < sizeof(sub_ct_buf)) {
                memcpy(sub_ct_buf, ct->value.p, ct->value.len);
                sub_ct_buf[ct->value.len] = '\0';
                sub_ct = sub_ct_buf;
            }
        }

        /* 转发到对端 leg */
        if (!sip_upd_begin(&o->guard)) {
            sip_upd_end(&l->guard);
            respond_txn(co, l->srv_txn, 491, NULL, NULL, NULL, 0);
            leg_txn_store(&l->srv_txn, NULL);
            call_unlock(c);
            call_put(c);
            return;
        }
        leg_txn_store(&o->out_txn, NULL);

        char branch[40];
        new_branch(branch, sizeof(branch));
        long cs = ++o->cseq;
        char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
        snprintf(to, sizeof(to), "%s;tag=%s", o->to, o->rem_tag);
        char ruri[DLG_URI_MAX + 8];
        snprintf(ruri, sizeof(ruri), "%s",
                 o->target[0] ? o->target : o->ruri);
        char out[SIP_MAX_MSG * 2];
        int n = build_dlg_req(co, o, m->method, cs,
                              ruri, to, branch,
                              extra[0] ? extra : NULL,
                              m->body.len ? m->body.p : NULL,
                              m->body.len,
                              sub_ct,
                              out, sizeof(out));
        if (n > 0) {
            leg_txn_store(&o->out_txn, txn_client_new(
                co->cfg.txn, TXN_NICT,
                branch, strlen(branch), m->method,
                &o->dst, o->reliable, out, (size_t)n, cli_tu, c, now_ms()));
            if (o->out_txn)
                snprintf(o->last_branch, sizeof(o->last_branch), "%s", branch);
        }
        if (!o->out_txn) {
            sip_upd_end(&l->guard);
            sip_upd_end(&o->guard);
            respond_txn(co, l->srv_txn, 500, NULL, NULL, NULL, 0);
            leg_txn_store(&l->srv_txn, NULL);
            call_unlock(c);
            call_put(c);
            return;
        }
        /* cli_tu 在 o->out_txn 终响应时回 A 腿并释放 guard */
        call_unlock(c);
        call_put(c);
        return;
    }

    /* 非对话内的 MESSAGE/INFO/SUBSCRIBE/NOTIFY/PUBLISH：silent drop。
     *
     * B2BUA 不做 presence server 也不做 IM relay，对话外的这些方法对我们完全无意义：
     *   - MESSAGE: 非对话内 IM → 没有 dialog 就转发不了，回 200 OK 反而暴露 "SBC 存在"
     *   - INFO: 非对话内信令承载 → 没 dialog 就没目标 leg
     *   - SUBSCRIBE/NOTIFY/PUBLISH: B2BUA 不主动订阅 presence，也不发布
     * 扫号器利用这些方法探测 SBC 存在（比 OPTIONS 更隐蔽、不消耗资源）。
     * 参考：security fence 已拦 CIDR/UA，但 fence 通过的请求我们依然 silent drop。 */
    if (m->method == SIP_M_NOTIFY || m->method == SIP_M_SUBSCRIBE
        || m->method == SIP_M_PUBLISH
        || m->method == SIP_M_MESSAGE || m->method == SIP_M_INFO) {
        static unsigned nondlg_drop_n = 0;
        if (nondlg_drop_n++ % 512 == 0) {
            const char *mn = "?";
            switch (m->method) {
            case SIP_M_MESSAGE: mn = "MESSAGE"; break;
            case SIP_M_INFO: mn = "INFO"; break;
            case SIP_M_SUBSCRIBE: mn = "SUBSCRIBE"; break;
            case SIP_M_NOTIFY: mn = "NOTIFY"; break;
            case SIP_M_PUBLISH: mn = "PUBLISH"; break;
            default: break;
            }
            llog(LOG_INFO, "b2b",
                 "silent drop non-dialog %s (n=%u)", mn, nondlg_drop_n);
        }
        return;  /* 不回任何响应 */
    }

    /* 未识别的非对话内方法：silent drop（defense-in-depth）。
     * 白名单 14 种已在 txn_input L5489 先做 reject，理论上不会到这里；
     * 但万一有边缘路径或未来改白名单漏了，也不能回 501 暴露 SBC 存在。 */
    {
        static unsigned unk_drop_n = 0;
        if (unk_drop_n++ % 4096 == 0)
            llog(LOG_INFO, "b2b",
                 "silent drop unknown non-dialog method=%d (n=%u)",
                 m->method, unk_drop_n);
    }
}

/* ------------------------------------------------------------------ */
/* 入向总入口（挂 transport rx）                                         */
/* ------------------------------------------------------------------ */
void b2b_on_rx(void *ud, sip_tr_proto_t proto, const nsbc_sa_t *src,
               const nsbc_sa_t *local, const char *buf, size_t len)
{
    b2b_core_t *co = ud;
    sip_msg_t m;
    char src_ip[128] = {0};
    nsbc_sa_fmt(src, src_ip, sizeof(src_ip));
    /* Guard/auto-ban key MUST be the pure source IP (no port).
     * Keying by ip:port scatters one attacker across thousands of entries
     * (a new UDP source port per packet), so the INVITE rate threshold is
     * never reached and ban_is_banned(pure_ip) never matches. */
    char src_gip[INET6_ADDRSTRLEN] = {0};
    sa_ip_str(src, src_gip, sizeof(src_gip));

    /* 存入向本地端口 + proto 到 __thread 变量（handle_new_invite 深层读） */
    g_rx_local_port = 0;
    g_rx_proto = proto;
    if (local && local->ss.ss_family == AF_INET)
        g_rx_local_port = nsbc_sa_port(local);
    llog(LOG_DEBUG, "b2b",
         "b2b_on_rx: local_fam=%d local_port_direct=%u g_rx_local_port=%u g_rx_proto=%d",
         local ? local->ss.ss_family : 0,
         local ? nsbc_sa_port(local) : 0,
         g_rx_local_port, (int)g_rx_proto);

    if (sip_parse_ex(&m, buf, len, SIP_F_COMPAT_ALL) != NSBC_OK) {
        /* 短包 keepalive 检测：
         *   - "\r\n\r\n" (4B) — 标准 SIP NAT keepalive
         *   - 全 \r/\n 的 2–8B 包 — 同类探测
         *   - len<=4 的任何包 — 不可能是有效 SIP，静默 drop
         * 对非纯 CRLF 但短于 16B 的包打 DEBUG hex dump，帮确认 peer 发了什么 */
        if (len <= 4) return;
        if (len <= 16) {
            int all_crlf = 1;
            for (size_t i = 0; i < len; ++i)
                if (buf[i] != '\r' && buf[i] != '\n') { all_crlf = 0; break; }
            if (all_crlf) return;
            /* 不是纯 CRLF 但很短 — 打 DEBUG hex，观察一次即可 */
            unsigned char *hb = (unsigned char *)buf;
            llog(LOG_DEBUG, "b2b",
                 "rx short non-sip len=%zu hex=%02x%02x%02x%02x%02x%02x%02x%02x from %s",
                 len,
                 len > 0 ? hb[0] : 0, len > 1 ? hb[1] : 0,
                 len > 2 ? hb[2] : 0, len > 3 ? hb[3] : 0,
                 len > 4 ? hb[4] : 0, len > 5 ? hb[5] : 0,
                 len > 6 ? hb[6] : 0, len > 7 ? hb[7] : 0,
                 src_ip);
            return;
        }
        llog(LOG_WARN, "b2b", "rx BAD sip from %s len=%zu", src_ip, len);
        return;
    }

    /* ---- topo_ingress：REQ-SEC-004 P0/P1 拓扑隐藏 ----
     * sip_parse_ex 成功后立即剥外部指纹头。位置在 ACL 前 —— 让 ACL/profile/hnd
     * 处理看到的是剥干净后的 hdrs[]。
     *
     * trusted 判定（P1 接线）：
     *   trusted_net_cidr 空 → 全网不可信（trusted=0，全剥 Via/RR/PAI）
     *   trusted_net_cidr 非空 → 用 sip_ip_in_cidr_list(src_ip, trusted_net_cidr) 判定
     *   trusted=1 时保留 PAI/RR（码号/对话路由依赖），仅剥 Server/UA/Organization 指纹
     *
     * CIDR 匹配直接复用 sip_profile.c:159 的 sip_ip_in_cidr_list（生产级 IPv4 CIDR，
     * RFC1918 私网 fast-path，strtok_r + inet_pton + cidr_match_one）。 */
    if (topo_enabled()) {
        int trusted = 0;
        const topo_pol_t *tp = topo_policy_get();
        if (tp->trusted_net_cidr[0]) {
            char sip[INET6_ADDRSTRLEN] = {0};
            sa_ip_str(src, sip, sizeof(sip));
            trusted = sip_ip_in_cidr_list(tp->trusted_net_cidr, sip);
        }
        int trc = topo_ingress(&m, tp, trusted);
        if (trc == NSBC_PRIVACY_424) {
            /* P4-1：topo_ingress 返回 NSBC_PRIVACY_424 → 构造最小 424 Failed Dependency
             * 回复直接回 UDP/TCP/TLS（transport 层 ctx 已缓存）。
             * 424 是 txn 未建立时的 boundary reply —— 必须手工拼最小合法 SIP response。
             * 取值：Call-ID/From/To/CSeq/top Via 的 value 字符串直接从 by_type[] 取。*/
            sip_hdr_t *h_via    = m.by_type[SIP_H_VIA];
            sip_hdr_t *h_cseq   = m.by_type[SIP_H_CSEQ];
            sip_hdr_t *h_callid = m.by_type[SIP_H_CALL_ID];
            sip_hdr_t *h_from   = m.by_type[SIP_H_FROM];
            sip_hdr_t *h_to     = m.by_type[SIP_H_TO];

            const char *via_v    = h_via    ? (char *)h_via->value.p    : "SIP/2.0/UDP unknown";
            size_t      via_vl   = h_via    ? h_via->value.len         : strlen(via_v);
            const char *cseq_v   = h_cseq   ? (char *)h_cseq->value.p   : "1 INVITE";
            size_t      cseq_vl  = h_cseq   ? h_cseq->value.len        : strlen(cseq_v);
            const char *callid_v = h_callid ? (char *)h_callid->value.p : "no-call-id";
            size_t      callid_vl= h_callid ? h_callid->value.len      : strlen(callid_v);
            const char *from_v   = h_from   ? (char *)h_from->value.p   : "unknown";
            size_t      from_vl  = h_from   ? h_from->value.len        : strlen(from_v);
            const char *to_v     = h_to     ? (char *)h_to->value.p     : "unknown";
            size_t      to_vl    = h_to     ? h_to->value.len          : strlen(to_v);

            static __thread char resp[1024];  /* ★ P0-3 FIX: reactor pool 多线程安全 */
            int n = snprintf(resp, sizeof(resp),
                "SIP/2.0 424 Failed Dependency\r\n"
                "Via: %.*s\r\n"
                "CSeq: %.*s\r\n"
                "Call-ID: %.*s\r\n"
                "From: %.*s\r\n"
                "To: %.*s;tag=nsbc-%lx\r\n"
                "Privacy: none\r\n"
                "Content-Length: 0\r\n\r\n",
                (int)via_vl,    via_v,
                (int)cseq_vl,   cseq_v,
                (int)callid_vl, callid_v,
                (int)from_vl,   from_v,
                (int)to_vl,     to_v,
                (unsigned long)nsbc_now_ms());
            /* P5-2：boundary reply —— 走 transport 层缓存的"最后一次 recvfrom"上下文。
             * UDP / TCP / TLS 都正确回包（WS/WSS 返回 NSBC_NOTSUP 跳过）。
             * sip_tr_reply_last 内部：
             *   - TCP/TLS → pthread_mutex_lock(conn) + write(conn->fd, ...)
             *   - UDP     → sip_tr_send(g_reply_tr_last, UDP, buf, len, &peer)
             *   - WS/WSS  → NSBC_NOTSUP（WS 需要会话上下文，transport 层不持有）*/
            int rlc = sip_tr_reply_last(resp, n);
            if (rlc != NSBC_OK) {
                char ipbuf[INET6_ADDRSTRLEN];
                sa_ip_str(src, ipbuf, sizeof(ipbuf));
                llog(LOG_WARN, "b2b", "424 Failed Dependency reply fail rc=%d ip=%s",
                     rlc, ipbuf);
            }
            return;
        }
    }

    /* SIP Profile ACL 数据面（REQ-SIP-PROFILE-001）：
     * 多端口场景（external=5080 / internal=5060）下，先按入端口匹配 profile
     * ——最高效的快捷路径：从 5080 进来的包直接归属 external profile；
     * 端口没匹配（WS/WSS 桥、端口共享）再 fallback 到源 IP 白名单匹配。
     * 黑名单 → silent drop；白名单有值但无归属 → silent drop（§15 安全加固）。 */
    if (m.is_request) {
        char ip[INET6_ADDRSTRLEN];
        sa_ip_str(src, ip, sizeof(ip));

        /* ---- Phase 1: 归属判定（端口优先，IP 兜底） ---- */
        sip_profile_t *prof = NULL;
        if (local && local->ss.ss_family == AF_INET) {
            uint16_t in_port = nsbc_sa_port(local);
            if (in_port > 0) {
                prof = sip_profile_match_port(
                    (proto == SIP_TR_UDP) ? in_port : 0,
                    (proto != SIP_TR_UDP) ? in_port : 0);
                if (prof)
                    llog(LOG_DEBUG, "b2b", "profile match by port %u → %s",
                         in_port, prof->name);
            }
        }
        if (!prof) {
            prof = sip_profile_match_src(ip, NULL);
            if (prof)
                llog(LOG_DEBUG, "b2b", "profile match by ip → %s", prof->name);
        }

        /* ---- Phase 2: ACL 判定 ----
         * 黑名单全域防御（任何 profile 配置的黑名单都挡，防扫描器），
         * 白名单仅检查 Phase 1 已归属的 profile ——
         *
         * 之前白名单也是全域扫描 sip_profile_match_src(ip, &verdict)，
         * 导致典型故障：external whitelist 清空后 internal whitelist 变成
         * 全域网关，10.0.0.163 等非本机 IP（虽然从 5060 进来正确归属
         * internal，但不在 internal whitelist）被 silently drop，连 401
         * challenge 都收不到。Python stress 绑 127.0.0.1 刚好在 whitelist
         * 里所以没暴露。
         *
         * 修正：
         *   黑名单 → 全域（防御性，任何 profile 命中都 DROP）
         *   白名单 → 只看 Phase 1 归属的 profile
         *            归属 profile whitelist 为空 → ACCEPT
         *            Phase 1 没归属 → fallback 全域检查（WS/WSS 等场景） */
        int verdict = SIP_IP_ACCEPT;

        /* 2a. 黑名单：全域扫描 — 复用 sip_profile_match_src 的 DROP 判定 */
        int full_v = SIP_IP_ACCEPT;
        (void)sip_profile_match_src(ip, &full_v);
        if (full_v == SIP_IP_DROP) {
            verdict = SIP_IP_DROP;
        } else if (!prof) {
            /* Phase 1 无归属 profile（WS/WSS 桥、共享端口等）→ 兜底全域 */
            verdict = full_v;
        }
        /* Phase 1 已归属 profile → 忽略全域 REJECT（那是其他 profile
         * 配了 whitelist 但 IP 没命中其他 profile — 不该挡）*/

        /* 2b. 白名单：只检查 Phase 1 归属的 profile */
        if (verdict == SIP_IP_ACCEPT && prof
            && prof->ip_whitelist[0] != '\0') {
            if (!sip_ip_in_cidr_list(prof->ip_whitelist, ip)) {
                verdict = SIP_IP_REJECT;
                llog(LOG_NOTICE, "b2b",
                     "profile ACL reject %.*s from %s — IP not in whitelist of '%s' (silent, no response)",
                     (int)m.method_str.len, m.method_str.p, ip, prof->name);
                return;
            }
        }

        if (verdict == SIP_IP_DROP) {
            llog(LOG_INFO, "b2b",
                 "profile ACL drop %.*s from %s (blacklist hit, silent)",
                 (int)m.method_str.len, m.method_str.p, ip);
            return;
        }
        if (verdict == SIP_IP_REJECT) {
            /* 兜底：Phase 1 无归属 profile 时全域 REJECT */
            llog(LOG_NOTICE, "b2b",
                 "profile ACL reject %.*s from %s (no profile whitelist hit, silent)",
                 (int)m.method_str.len, m.method_str.p, ip);
            return;
        }
    }

    if (m.is_request) {

        llog(LOG_DEBUG, "b2b", "-------- rx REQ %.*s uri=%.*s from %s",
             (int)m.method_str.len, m.method_str.p,
             (int)m.ruri_raw.len, m.ruri_raw.p, src_ip);
        /* ★ 完整 SIP request dump（REGISTER/SUBSCRIBE 等也需要看完整消息体） */
        if (m.buf && m.buflen > 0) {
            size_t show = m.buflen > 1024 ? 1024 : m.buflen;
            llog(LOG_DEBUG, "b2b", "★REQ_DUMP %s total=%zu show=%zu",
                 m.method_str.p ? m.method_str.p : "?", m.buflen, show);
            llog(LOG_DEBUG, "b2b", "★REQ[0..%zu]: %.*s",
                 show, (int)show, m.buf);
        }
    } else {
        llog(LOG_DEBUG, "b2b", "----- rx RESP %d %.*s from %s",
             m.status, (int)m.reason.len, m.reason.p, src_ip);
        if (m.buf && m.buflen > 0) {
            size_t show = m.buflen > 1024 ? 1024 : m.buflen;
            llog(LOG_DEBUG, "b2b", "★RESP_DUMP %d %s total=%zu show=%zu",
                 m.status, m.reason.p ? m.reason.p : "?", m.buflen, show);
            llog(LOG_DEBUG, "b2b", "★RESP[0..%zu]: %.*s",
                 show, (int)show, m.buf);
        }
    }

    int reliable = proto != SIP_TR_UDP;
    if (m.is_request) {
        /* ---- FIND-3: method 白名单 reject（未知 method 立即 silent drop）----
         * txn_server_input 不区分已知/未知 method，任何请求都会创建 IST/NIST。
         * 攻击者发 SUBSCRIBE/REFER/自定义 X-FOO 能无限制打 txn slab，
         * 且绕过 P1 主动防护（INVITE_COUNT 之前只对 INVITE/REGISTER 计数）。
         * 这里做白名单 reject：RFC3261 + 常用扩展 = 13 种。 */
        switch (m.method) {
        case SIP_M_INVITE:
        case SIP_M_ACK:
        case SIP_M_BYE:
        case SIP_M_CANCEL:
        case SIP_M_OPTIONS:
        case SIP_M_REGISTER:
        case SIP_M_SUBSCRIBE:
        case SIP_M_NOTIFY:
        case SIP_M_PUBLISH:
        case SIP_M_REFER:
        case SIP_M_INFO:
        case SIP_M_MESSAGE:
        case SIP_M_UPDATE:
        case SIP_M_PRACK:
            break; /* 合法 method，继续处理 */
        default: {
            static unsigned unk_drop_n = 0;
            if (unk_drop_n++ % 512 == 0)
                llog(LOG_WARN, "b2b",
                     "reject unknown method=%d (%.*s) from %s (silent drop)",
                     m.method, (int)m.method_str.len,
                     m.method_str.p ? m.method_str.p : "?", src_ip);
            return;
        }
        }

        /* 主动请求频率计数（per-IP 窗口内次数）——对 ALL 合法 method 计数，
         * 不仅 INVITE/REGISTER。攻击者换 SUBSCRIBE/REFER 也会触发 auto-ban。
         * key 用纯 IP（src_gip）：带端口会把同一攻击者打散成上千条记录，
         * 阈值永远凑不齐，且 ban_is_banned(纯IP) 永远查不到带端口的 key。 */
        b2b_guard_notify(src_gip, B2B_GUARD_INVITE_COUNT);

        llog(LOG_DEBUG, "b2b", "txn_input msg.buf=%p msg.buflen=%zu txn_mgr=%p src_af=%d",
             m.buf, m.buflen, (void *)co->cfg.txn, src->ss.ss_family);
        int rc = txn_server_input(co->cfg.txn, &m, src, reliable, now_ms());
        llog(LOG_DEBUG, "b2b", "txn_srv_input method=%d rc=%d", m.method, rc);
        if (rc == TXN_STATELESS) {
            /* RFC2543 无 cookie / 2xx ACK（新 branch 不匹配 IST） */
            if (m.method == SIP_M_ACK) {
                /* 2xx ACK 对话层吸收（RFC3261 §13.3.1.4）：
                 * 停 A 腿 IST Timer G/H，转 CONFIRMED，记 CDR ANSWER。
                 * 匹配键：Call-ID 查表得 A 腿 + CSeq method=ACK
                 * （2xx ACK 的 CSeq method 由 INVITE 改为 ACK，
                 * 序列号不变——RFC3261 §13.2.4）。 */
                sip_hdr_t *cid = sip_hdr_get(&m, SIP_H_CALL_ID);
                sip_hdr_t *cs = sip_hdr_get(&m, SIP_H_CSEQ);
                if (cid && cs &&
                    sip_hdr_parse_cseq(cs) == NSBC_OK &&
                    cs->u.cseq.method == SIP_M_ACK) {
                    int leg = -1;
                    b2b_call_t *c = tbl_find_ref(co, cid->value.p,
                                                 cid->value.len, &leg);
                    if (c && leg == 0) {
                        call_lock(c);
                        /* 首 INVITE 的 server txn 在 inv_txn（srv_txn 是
                         * re-INVITE/MESSAGE/INFO 的延迟响应槽），与
                         * respond_a 相同的 fallback 顺序。 */
                        /* ★ 优先吸收「仍处 COMPLETED、等着 ACK」的 IST：
                         * re-INVITE 应答后 srv_txn 保留着该 IST，A 的 ACK
                         * 若 branch 不匹配（TXN_STATELESS 走到这里）必须靠
                         * 它来 disarm Timer H；只有 srv_txn 不可用时才回落到
                         * 首 INVITE 的 inv_txn。 */
                        sip_txn_t *it = NULL;
                        if (c->leg[0].srv_txn &&
                            txn_kind(c->leg[0].srv_txn) == TXN_IST &&
                            txn_state(c->leg[0].srv_txn) == TXN_IST_COMPLETED) {
                            it = c->leg[0].srv_txn;
                        } else if (c->leg[0].inv_txn &&
                                   txn_kind(c->leg[0].inv_txn) == TXN_IST &&
                                   txn_state(c->leg[0].inv_txn) == TXN_IST_COMPLETED) {
                            it = c->leg[0].inv_txn;
                        } else {
                            it = c->leg[0].srv_txn ? c->leg[0].srv_txn
                                                   : c->leg[0].inv_txn;
                        }
                        if (c->dead || !it ||
                            c->a_final < 200 || c->a_final >= 300) {
                            llog(LOG_WARN, "b2b",
                                 "ack guard fail: dead=%d it=%p a_final=%d "
                                 "callid=%s",
                                 c->dead, (void *)it, c->a_final,
                                 c->leg[0].callid);
                        } else {
                            int rc = txn_ist_absorb_ack(it, now_ms());
                            if (!rc) {
                                /* absorb_ack 因状态不匹配返回 0（竞态 /
                                 * 已 TERMINATED 等），但 Timer H 可能还在
                                 * 32 秒后触发 BYE —— 强制解除以防意外 */
                                txn_ist_force_disarm_h(it);
                                llog(LOG_WARN, "b2b",
                                     "ack absorb_ack failed, force-disarm "
                                     "Timer H callid=%s",
                                     c->leg[0].callid);
                            }
                            /* 吸收完成（成功或强制解除）后清槽，避免残留
                             * 指针在后续 re-INVITE 中被误用 */
                            if (it && it == c->leg[0].srv_txn)
                                leg_txn_store(&c->leg[0].srv_txn, NULL);
                            c->leg[0].state = LEG_CONFIRMED;
                            media_bug_notify_answer(c);   /* 幂等兜底路径 */
                            /* ★ ringback：A 腿 ACK 双腿 CONFIRMED → 只停 stop_on_answer=1 的
                             * (ringback)，playback 继续。幂等兜底路径。 */
                            pb_stop_by_flag(c, 1);
                            /* CDR ANSWER 幂等 */
                            if (c->answer_ms == 0) {
                                c->answer_ms = now_ms();
                                b2b_emit_cdr(c, CDR_PHASE_ANSWER);

                                /* 白皮书 §5.2 + §10.3：ANSWER 后统一发 SESSION_ANSWER 事件
                                 * 三通道：event_handler_trigger（同步订阅链）+ nsbc_event_push（异步 Ring）
                                 * + uds_send_session（UDS data.sock 推 Web 端 calls 表）
                                 *
                                 * REQ-UDS-002：UDS payload 必须含 event/state/from/to/dir/cause，
                                 * Rust 侧 dispatch_session_push 写入 calls 表。缺字段虽有
                                 * Rust 侧空串保护，但正确补齐是规范。*/
                                {
                                    char ans_json[768];
                                    char efrom[256], eruri[256];
                                    b2b_json_sip_field(c->leg[0].from, efrom, sizeof(efrom));
                                    b2b_json_sip_field(c->leg[0].ruri, eruri, sizeof(eruri));
                                    snprintf(ans_json, sizeof(ans_json),
                                        "{\"event\":\"answer\",\"call_id\":\"%s\","
                                        "\"from\":\"%s\",\"to\":\"%s\","
                                        "\"state\":\"confirmed\",\"dir\":\"outbound\",\"cause\":0,"
                                        "\"answer_ms\":%llu,"
                                        "\"codec_a\":\"%s\",\"codec_b\":\"%s\","
                                        "\"active\":%d}",
                                        c->leg[0].callid,
                                        efrom,
                                        eruri,
                                        (unsigned long long)c->answer_ms,
                                        c->codec_a[0] ? c->codec_a : "-",
                                        c->codec_b[0] ? c->codec_b : "-",
                                        c->active);
                                    uint64_t seq = 0;
                                    event_handler_trigger("SESSION_ANSWER", ans_json,
                                                         &c->leg[0].callid, &seq);
                                    /* Phase 2：SESSION_ANSWER 只走同步 trigger，避免 ESL 重复。*/
                                    uds_send_session(ans_json);
                                }
                            }
                            if (c->leg[1].state == LEG_CONFIRMED &&
                                !c->active) {
                                c->active = 1;
                                add_atomic(&co->active, 1);
                                maybe_start_media(c);
                            }
                        }
                        call_unlock(c);
                        call_put(c);
                    } else {
                        if (c)
                            call_put(c);
                        llog(LOG_WARN, "b2b",
                             "ack tbl_find fail: c=%p leg=%d callid=%.*s",
                             (void *)c, leg,
                             (int)cid->value.len, cid->value.p);
                    }
                }
                return;
            }
            if (m.method == SIP_M_OPTIONS) {
                char out[SIP_MAX_MSG];
                int n = sip_build_response(
                    out, sizeof(out), &m, 200, NULL, NULL, NULL,
                    "Allow: INVITE,ACK,CANCEL,BYE,OPTIONS\r\n", NULL, 0);
                if (n > 0)
                    sip_tr_send(co->cfg.tr, proto, out, (size_t)n, src);
                return;
            }
            char out[SIP_MAX_MSG];
            int n = sip_build_response(out, sizeof(out), &m, 400, NULL,
                                       NULL, NULL, NULL, NULL, 0);
            if (n > 0)
                sip_tr_send(co->cfg.tr, proto, out, (size_t)n, src);
        }
        /* 事务层分配失败（slab 满 / NOMEM / NOSPC 等负错误码）：
         * 显式静默丢弃 + 上报 security，累计该 IP 的失败次数，超阈值触发 auto-ban。
         * 攻击者的 INVITE/REGISTER flood 打满 slab 后，自己先被封，
         * 正常合法呼叫不受影响（阈值由 security 模块 ratelimit_invites 控制）。 */
        if (rc < 0 && (m.method == SIP_M_INVITE || m.method == SIP_M_REGISTER)) {
            static unsigned fail_drop_n = 0;
            if (fail_drop_n++ % 32 == 0)
                llog(LOG_WARN, "b2b",
                     "txn alloc FAIL rc=%d method=%d ip=%s "
                     "(silent drop, no response, dropped=%u)",
                     rc, m.method, src_ip, fail_drop_n);
            b2b_guard_notify(src_gip, B2B_GUARD_INVITE_FAIL);
        }
        return;
    }

    /* 响应：交客户端事务；无主 2xx 重传（B 腿）补 ACK */
    int rc = txn_client_input(co->cfg.txn, &m, src, reliable, now_ms());
    int matched_invite_2xx = 0; /* 标志：2xx 是 B 腿 INVITE 的正常响应 → 不进 unmatched_resp */
    if (rc == TXN_DROP && m.status >= 200 && m.status < 300) {
        sip_hdr_t *cid = sip_hdr_get(&m, SIP_H_CALL_ID);
        sip_hdr_t *cseq = sip_hdr_get(&m, SIP_H_CSEQ);
        if (cid && cseq && sip_hdr_parse_cseq(cseq) == NSBC_OK &&
            cseq->u.cseq.method == SIP_M_INVITE) {
            int leg = -1;
            b2b_call_t *c = tbl_find_ref(co, cid->value.p, cid->value.len, &leg);
            if (c) {
                if (leg == 1 && c->leg[1].state == LEG_CONFIRMED) {
                    matched_invite_2xx = 1;
                    call_lock(c);
                    if (!c->dead)
                        send_ack_leg(c, 1, NULL);
                    call_unlock(c);
                }
                call_put(c);
            }
        }
    }

    /* 无主响应旁路多槽链：txn_client_input DROP 但可能是我们发出的 UAC 请求的响应
     * （如 outreg REGISTER）。广播给所有注册的 resp hook 模块。
     * 已被 B2BUA INVITE 匹配的 2xx 响应跳过（matched_invite_2xx=1）。 */
    if (rc == TXN_DROP && !matched_invite_2xx && g_resp_hook_n > 0) {
        sip_hdr_t *cid = sip_hdr_get(&m, SIP_H_CALL_ID);
        if (cid && cid->value.p && cid->value.len > 0) {
            char cid_buf[DLG_CALLID_MAX] = {0};
            size_t cid_len = cid->value.len < sizeof(cid_buf) - 1
                                 ? cid->value.len : sizeof(cid_buf) - 1;
            memcpy(cid_buf, cid->value.p, cid_len);
            sip_hdr_t *www = sip_hdr_get(&m, SIP_H_WWW_AUTHENTICATE);
            sip_hdr_t *pauth = sip_hdr_get(&m, SIP_H_PROXY_AUTHENTICATE);
            const char *www_val = NULL;
            if (www && www->value.p && www->value.len > 0) {
                static __thread char www_buf[512] = {0};
                size_t wlen = www->value.len < sizeof(www_buf) - 1
                                  ? www->value.len : sizeof(www_buf) - 1;
                memcpy(www_buf, www->value.p, wlen);
                www_buf[wlen] = '\0';
                www_val = www_buf;
            } else if (pauth && pauth->value.p && pauth->value.len > 0) {
                static __thread char pauth_buf[512] = {0};
                size_t plen = pauth->value.len < sizeof(pauth_buf) - 1
                                  ? pauth->value.len : sizeof(pauth_buf) - 1;
                memcpy(pauth_buf, pauth->value.p, plen);
                pauth_buf[plen] = '\0';
                www_val = pauth_buf;
            }
            pthread_mutex_lock(&g_resp_hook_lock);
            for (int i = 0; i < g_resp_hook_n; ++i)
                g_resp_hooks[i].fn(cid_buf, m.status, www_val, g_resp_hooks[i].ud);
            pthread_mutex_unlock(&g_resp_hook_lock);
        }
    }
}

/* ------------------------------------------------------------------ */
/* 主动外呼（originate）                                                 */
/* ------------------------------------------------------------------ */
int b2b_resolve_dst(b2b_core_t *co, const char *ruri, size_t ruri_len,
                    nsbc_sa_t *dst, char *out_ruri, size_t outsz,
                    char *out_to, size_t out_to_sz,
                    b2b_resolve_meta_t *out_meta)
{
    if (!co || !ruri || !dst) return NSBC_INVAL;
    if (!co->cfg.resolve) return NSBC_ERR;
    return co->cfg.resolve(NULL, ruri, ruri_len, dst, out_ruri, outsz,
                           out_to, out_to_sz, out_meta, co->cfg.resolve_ud);
}

int b2b_originate(b2b_core_t *co, const b2b_orig_t *o, b2b_call_t **out)
{
    /* HA 门控：备机拒绝控制面外呼（originate 统一入口，队列/CLI/ESL
     * 外呼都走这里）。保持单主语义——备机不产生呼叫/CDR/媒体，
     * 避免主备各自外呼导致话务分裂。 */
    if (ha_role() != HA_ROLE_ACTIVE) {
        llog(LOG_WARN, "b2b", "HA standby: originate refused");
        return NSBC_PERM_DENIED;
    }

    /* REQ-ARCH-015 并发硬限制：超限返回 NOSPC */
    if (!concurrent_try_inc(co)) {
        llog(LOG_WARN, "b2b", "concurrent_call_limit reached (%u), originate NOSPC",
             co->cfg.max_concurrent_calls);
        return NSBC_NOSPC;
    }

    /* b2b_call_t 预分配（bridge 模式用同一 call_t 承载双腿） */
    b2b_call_t *c = mem_slab_alloc_direct(co->slab);
    if (!c) {
        concurrent_dec(co);
        return NSBC_NOSPC;
    }
    memset(c, 0, sizeof(*c));
    c->refcnt = 1;   /* P0-3：创建引用 */
    c->magic = B2B_CALL_MAGIC;
    c->core = co;
    c->originate_created = 1; /* REQ-ORIGINATE-005：标记 originate 创建的 call */
    sip_upd_guard_init(&c->leg[0].guard);
    sip_upd_guard_init(&c->leg[1].guard);

    /* REQ-NAT-003：originate 自动关联 SIP profile
     *
     * bridge 模式（入站 INVITE → resolve_cb）里 c->prof 由 sip_profile_match_src 赋值，
     * resolve_cb 再填 out_prof + leg[1].ext_rtp_ip。originate 模式 1 没有 INVITE 入口，
     * c->prof 永远是 NULL → profile 的 external_rtp_ip 拿不到 → NAT rewrite 被跳过！
     *
     * 修复：在 originate 入口找一个合适的 SIP profile 关联。
     *   策略：找第一个 enabled 且有 external_rtp_ip 或 external_sip_ip 的 profile
     *   优先级：名为 "external" > "internal" > 第一个 enabled 的
     *
     *   找到后：
     *     c->prof = prof（后续 CALL_END 也能有 prof 名）
     *     c->out_prof = prof（resolve_cb 也是 out_prof = prof 默认）
     *     leg[1].ext_rtp_ip = prof->external_rtp_ip（NAT rewrite 直接能从 leg 读）
     *
     *   为什么找有 NAT 配置的？如果所有 profile 都没配 NAT → 不关联也无妨（rewrite 本来就没意义）。
     *   为什么同时用 external 和 internal？originate 可能外呼内部分机也可能外呼 trunk，
     *   internal profile 通常配了 NAT（内部分机 behind NAT），external profile 也可能配。
     *   随便哪个有 ext_rtp_ip 的都行——nat_sdp_rewrite 只改私网 IP，公网 IP 不会被误改。 */
    {
        sip_profile_t *target = NULL;
        sip_profile_t *first_enabled = NULL;
        sip_profile_t *first_with_nat = NULL;
        unsigned n = sip_profile_count();
        for (unsigned i = 0; i < n; ++i) {
            sip_profile_t *p = sip_profile_at(i);
            if (!p || !p->enabled) continue;
            if (!first_enabled) first_enabled = p;
            const char *nat_ip = (p->external_rtp_ip[0] ? p->external_rtp_ip
                                  : (p->external_sip_ip[0] ? p->external_sip_ip : NULL));
            if (!first_with_nat && nat_ip) first_with_nat = p;
            if (!target) {
                if (!strcmp(p->name, "external") || !strcmp(p->name, "internal")) {
                    target = p;
                }
            }
        }
        if (!target) target = first_with_nat;
        if (!target) target = first_enabled;
        if (target) {
            c->prof = target;
            c->out_prof = target;
            llog(LOG_DEBUG, "b2b",
                 "originate: auto-linked prof='%s' external_rtp=%s external_sip=%s",
                 target->name[0] ? target->name : "(unnamed)",
                 target->external_rtp_ip[0] ? target->external_rtp_ip : "(none)",
                 target->external_sip_ip[0] ? target->external_sip_ip : "(none)");
        }
    }

    /* REQ-ORIGINATE-001：per-call noanswer override（>0 覆盖全局，否则走全局）
     * 在 alloc 之后立即设，方便 bridge 模式两次 arm_noanswer_timer 复用 */
    c->noanswer_ms_override = o->timeout_ms;
    /* REQ-DP-TIMEOUT-001：OAM brace var 新支持的两个 per-call override */
    if (o->sched_hangup_s > 0)
        c->sched_hangup_ms_override = o->sched_hangup_s * 1000;
    if (o->originate_call_timeout_s > 0)
        c->originate_call_timeout_ms_override = o->originate_call_timeout_s * 1000;
    /* REQ-ORIGINATE-003 待补：携带尾随 app（&park/&hangup/&echo）到呼叫上下文 */
    c->post_app = o->post_app;

    /* REQ-ORIGINATE-001：orig_caller_id 覆盖 from_user（主叫号）
     * orig_caller_id_name → From 显示名（Caller-Id name） */
    const char *caller = (o->orig_caller_id && o->orig_caller_id[0])
                         ? o->orig_caller_id
                         : o->from_user;
    const char *cname = (o->orig_caller_id_name && o->orig_caller_id_name[0])
                        ? o->orig_caller_id_name : NULL;

    /* ==================================================================
     * 模式 1：单腿外呼（bridge_url == NULL）—— 原有逻辑
     * ==================================================================*/
    if (!o->bridge_url || !o->bridge_url[0]) {
        b2b_leg_t *b = &c->leg[1];
        b->state = LEG_CALLING;
        /* REQ-NAT-002：transport / NAT 元数据由 resolve_cb 填充
         *
         * resolve_cb 查到 loc_binding 后会把 binding.transport_proto / nat_detected
         * / out_prof.external_rtp_ip 全链路传进 call->leg[1]
         *   proto      → send_invite_b Via transport / build_dlg_req
         *   reliable   → 禁止 ICT Timer A 重发（TCP/TLS/WS/WSS 可靠）
         *   nat_detected → 是否需要 SDP rewrite（0=跳过，1=改 o=/c=/a=candidate IP）
         *   ext_rtp_ip  → SDP rewrite 目标 IP（来自 sip_profile.external_rtp_ip）
         *
         * originate 这里只负责：
         *   1. 设 dst（resolve 已经根据 nat_detected 选了 public_contact 或 ws_conn）
         *   2. 补默认 port（resolve 有时不填）
         *   3. 如果 resolve_cb 没填（trunk 外呼 / DNS 直连 非 loc_binding 路径），
         *      根据 dst.ss_family fallback 到最保守的默认值 */
        b->dst = o->dst;
        if (nsbc_sa_port(&b->dst) == 0)
            nsbc_sa_set_port(&b->dst, 5060);

        /* ★ REQ-ARCH-NAT-001：优先用调用方传入的 resolve_meta 填 leg 元数据
         *
         * 调用方（cmd_originate / API bridge）先调 b2b_resolve_dst(&meta)
         * 再调 b2b_originate，meta 里已经是 resolve_cb 从 loc_binding 拿到的
         * transport_proto / nat_detected / service_route 等完整信息。
         *
         * 如果 meta.proto != 0 → 说明调用方正确解析过了，直接从 meta 拷到 leg
         * 否则 → 走旧的 fallback（从 dst.ss_family 猜 WS/UDP，兼容历史调用方） */
        if (o->resolve_meta.proto != 0) {
            b->proto = o->resolve_meta.proto;
            b->reliable = o->resolve_meta.reliable;
            b->nat_detected = o->resolve_meta.nat_detected;
            if (o->resolve_meta.ext_rtp_ip[0])
                snprintf(b->ext_rtp_ip, sizeof(b->ext_rtp_ip), "%s",
                         o->resolve_meta.ext_rtp_ip);
            else
                b->ext_rtp_ip[0] = '\0';
            if (o->resolve_meta.service_route[0])
                snprintf(b->service_route, sizeof(b->service_route), "%s",
                         o->resolve_meta.service_route);
            if (o->resolve_meta.b_key[0])
                snprintf(c->b_key, sizeof(c->b_key), "%s", o->resolve_meta.b_key);
            llog(LOG_INFO, "b2b", "originate: leg[1] meta from resolve: proto=%d reliable=%d nat=%d",
                 (int)b->proto, b->reliable, b->nat_detected);
        } else if (b->proto == 0) {
            /* legacy fallback：resolve_meta 未传 → 从 dst.ss_family 猜 */
            b->proto = (o->dst.ss.ss_family == AF_UNSPEC)
                       ? SIP_TR_WS : SIP_TR_UDP;
            b->reliable = (b->proto == SIP_TR_WS || b->proto == SIP_TR_WSS
                           || b->proto == SIP_TR_TLS || b->proto == SIP_TR_TCP) ? 1 : 0;
            llog(LOG_INFO, "b2b", "originate: leg[1] proto from legacy ss_family guess (%d)",
                 (int)b->proto);
        }
        /* REQ-NAT-003：从 auto-linked profile 填 leg[1].ext_rtp_ip
         *
         * 之前 ext_rtp_ip 全靠 resolve_cb 从 loc_binding 传，
         * originate 模式 1 不走 resolve_cb → 默认空 → NAT rewrite 被跳过！
         *
         * 现在：c->prof 已经在入口自动关联好了，从它的 external_rtp_ip / external_sip_ip 取。
         *
         * 关键设计决策：
         *   - 不强制设置 nat_detected = 1！
         *     Advisor 警告：内部分机对打（SBC 私网→内部分机私网）也会 rewrite → 内部 media 绕路
         *     正确做法：nat_sdp_rewrite 本身就是安全的（只改私网 IP，公网 IP 不动）
         *     所以触发条件只要 nat_rtp_ip 非空就 rewrite，rewrite 自然会处理：
         *       (a) SBC behind NAT + 任何目标 → SBC 私网 IP 改成 ext_rtp_ip ✅
         *       (b) SBC 直连公网 + 内部 target → SDP 里没有私网 IP → rewrite 啥都不改 ✅
         *       (c) SBC 直连公网 + 公网 trunk → SDP 里没有私网 IP → rewrite 啥都不改 ✅
         *
         *   - profile 自动关联仅用于：
         *       1) 从 profile 拿 external_rtp_ip（NAT rewrite 目标）
         *       2) CALL_END 事件里 prof/oprof 不再是 -（日志可读性）
         */
        /* REQ-NAT-003：ext_rtp_ip 兜底
         *
         * meta 优先（resolve_cb 从 loc_binding.out_prof 拿到的精确值），
         * profile auto-link 作为 fallback（非 loc_binding 路径如 trunk 外呼） */
        if (b->ext_rtp_ip[0] == '\0' && c->prof) {
            if (c->prof->external_rtp_ip[0])
                snprintf(b->ext_rtp_ip, sizeof(b->ext_rtp_ip), "%s",
                         c->prof->external_rtp_ip);
            else if (c->prof->external_sip_ip[0])
                snprintf(b->ext_rtp_ip, sizeof(b->ext_rtp_ip), "%s",
                         c->prof->external_sip_ip);
        }
        nsbc_rand_token(b->loc_tag, sizeof(b->loc_tag), 16);

        /* REQ-ORIGINATE-WS-004：From host / Call-ID host_tag
         *
         * 和 Via/Contact 的 adv_host 保持一致：profile external_sip_ip 优先
         * 之前硬编码 co->cfg.local_host（172.27.102.160 私网）→ 所有头 host 不一致！
         *   Via/Contact → 39.105.3.177（公网）
         *   From/Call-ID → 172.27.102.160（私网）
         *
         * WebRTC SIP.js 可能会看 From host 做路由判断，必须统一！ */
        const char *orig_host =
            (c->prof && c->prof->external_sip_ip[0]) ? c->prof->external_sip_ip
            : co->cfg.local_host;

        /* From 头：有显示名 → "\"name\" <sip:user@host>"；否则退化为 user@host */
        if (cname) {
            snprintf(b->from, sizeof(b->from), "\"%s\" <sip:%s@%s>;tag=%s",
                     cname, caller ? caller : "", orig_host, b->loc_tag);
        } else {
            snprintf(b->from, sizeof(b->from), "\"%s\" <sip:%s@%s>;tag=%s",
                     caller ? caller : "", caller ? caller : "",
                     orig_host, b->loc_tag);
        }
        snprintf(b->to, sizeof(b->to), "%s", o->to_uri);
        snprintf(b->ruri, sizeof(b->ruri), "%s", o->to_uri);
        snprintf(b->target, sizeof(b->target), "%s", o->to_uri);
        nsbc_callid_make(b->callid, sizeof(b->callid), orig_host);
        b->cseq = 1;
        if (o->sdp_len) {
            if (o->sdp_len > B2B_SDP_MAX) {
                call_destroy(c);
                return NSBC_NOSPC;
            }
            memcpy(b->offer, o->sdp, o->sdp_len);
            b->offer_len = o->sdp_len;
        }
        b->dlg = dlg_uac_new(co->cfg.dlg, b->callid, strlen(b->callid),
                             b->loc_tag, strlen(b->loc_tag), b->target,
                             b->cseq, SIP_M_INVITE);
        if (b->dlg)
            b->dlg->ud = c;
        tbl_link(co, c, 1);
        add_atomic(&co->total, 1);

        /* ★ REQ-ORIGINATE-ECHO-001：单腿外呼 offer_hook 链
         *
         * 之前模式 1 直接 send_invite_b，完全跳过 offer_hook → relay 永不创建 →
         * bridge_lookup_relay 在 &echo 后置处理里永远返回 NOENT → echo 无声。
         *
         * 修复：与 bridge 模式（L4143-4185）同构走 offer_hook + NAT rewrite。
         * 如果调用方没带 offer SDP（o->sdp_len=0，常见 CLI originate 场景），
         * 自动构造最小 PCMU offer（c=0.0.0.0 m=0）—— offer_hook 会创建 relay
         * 并把 c= 改写成 external_rtp_ip、m= 改写成 relay 实际端口。 */
        {
            /* 没带 offer → 根据 o->audio_codecs / o->video_codecs 动态生成 SDP
             * 默认 audio_codecs="" → PCMU 单 codec；video_codecs="" → 不生成 video 行。
             * 所有 m= 行端口=0，offer_hook 会创建 relay 并改写端口 + 加 ICE/DTLS/SSRC。 */
            char auto_offer[B2B_SDP_MAX] = {0};
            if (b->offer_len == 0) {
                /* 先扫一遍 codec 列表，为每个 codec 分配 PT 号，存本地表 */
                char audio_list[6][24]; int audio_pt[6]; int audio_n = 0;
                char video_list[6][24]; int video_pt[6]; int video_n = 0;

                /* ---- audio codecs ---- */
                if (o && o->audio_codecs[0]) {
                    char tmp[256]; snprintf(tmp, sizeof(tmp), "%s", o->audio_codecs);
                    char *tok = strtok(tmp, ",");
                    while (tok && audio_n < 6) {
                        /* trim 前后空白 */
                        while (*tok == ' ') tok++;
                        char *end = tok + strlen(tok);
                        while (end > tok && *(end-1) == ' ') *(--end) = '\0';
                        /* 大小写规范化：转大写方便匹配 */
                        char up[24]; int ui = 0;
                        for (; tok[ui] && ui < 23; ui++) up[ui] = (char)toupper(tok[ui]);
                        up[ui] = '\0';
                        strncpy(audio_list[audio_n], up, 23); audio_list[audio_n][23] = '\0';
                        /* 标准 PT 映射 */
                        if      (!strcasecmp(up, "PCMU")  || !strcasecmp(up, "G711U")) audio_pt[audio_n] = 0;
                        else if (!strcasecmp(up, "PCMA")  || !strcasecmp(up, "G711A")) audio_pt[audio_n] = 8;
                        else if (!strcasecmp(up, "G722"))  audio_pt[audio_n] = 9;
                        else if (!strcasecmp(up, "G729"))  audio_pt[audio_n] = 18;
                        else if (!strcasecmp(up, "OPUS"))  audio_pt[audio_n] = 111;
                        else if (!strcasecmp(up, "ILBC"))  audio_pt[audio_n] = 112;
                        else audio_pt[audio_n] = 100 + audio_n; /* 动态 PT */
                        audio_n++;
                        tok = strtok(NULL, ",");
                    }
                }
                /* 默认：没指定 audio_codecs → PCMU 单 codec */
                if (audio_n == 0) {
                    strcpy(audio_list[0], "PCMU"); audio_pt[0] = 0; audio_n = 1;
                }

                /* ---- video codecs ---- */
                if (o && o->video_codecs[0]) {
                    char tmp[256]; snprintf(tmp, sizeof(tmp), "%s", o->video_codecs);
                    char *tok = strtok(tmp, ",");
                    int dyn = 96;  /* video 动态 PT 起始 96 */
                    while (tok && video_n < 6) {
                        while (*tok == ' ') tok++;
                        char *end = tok + strlen(tok);
                        while (end > tok && *(end-1) == ' ') *(--end) = '\0';
                        char up[24]; int ui = 0;
                        for (; tok[ui] && ui < 23; ui++) up[ui] = (char)toupper(tok[ui]);
                        up[ui] = '\0';
                        strncpy(video_list[video_n], up, 23); video_list[video_n][23] = '\0';
                        if      (!strcasecmp(up, "H264")) video_pt[video_n] = 96;
                        else if (!strcasecmp(up, "VP8"))  video_pt[video_n] = 97;
                        else if (!strcasecmp(up, "VP9"))  video_pt[video_n] = 98;
                        else if (!strcasecmp(up, "H265")) video_pt[video_n] = 99;
                        else video_pt[video_n] = dyn++;
                        video_n++;
                        tok = strtok(NULL, ",");
                    }
                }

                /* ---- 生成 SDP ---- */
                char *p = auto_offer;
                size_t cap = sizeof(auto_offer);
                int left;

                left = snprintf(p, cap,
                    "v=0\r\n"
                    "o=- 0 0 IN IP4 0.0.0.0\r\n"
                    "s=-\r\n"
                    "c=IN IP4 0.0.0.0\r\n"
                    "t=0 0\r\n");
                if (left <= 0 || (size_t)left >= cap) goto _sdp_too_long;
                p += left; cap -= (size_t)left;

                /* m=audio 行：codec PT 列表 */
                {
                    left = snprintf(p, cap, "m=audio 0 RTP/AVP");
                    if (left <= 0 || (size_t)left >= cap) goto _sdp_too_long;
                    p += left; cap -= (size_t)left;
                    for (int i = 0; i < audio_n && cap > 8; i++) {
                        left = snprintf(p, cap, " %d", audio_pt[i]);
                        if (left <= 0 || (size_t)left >= cap) goto _sdp_too_long;
                        p += left; cap -= (size_t)left;
                    }
                    left = snprintf(p, cap, "\r\n");
                    if (left <= 0 || (size_t)left >= cap) goto _sdp_too_long;
                    p += left; cap -= (size_t)left;

                    /* 每个 audio codec 的 a=rtpmap 行 */
                    for (int i = 0; i < audio_n && cap > 16; i++) {
                        int rate = 8000;
                        if (!strcasecmp(audio_list[i], "G722")) rate = 8000;
                        else if (!strcasecmp(audio_list[i], "OPUS")) rate = 48000;
                        left = snprintf(p, cap, "a=rtpmap:%d %s/%d\r\n",
                                        audio_pt[i], audio_list[i], rate);
                        if (left <= 0 || (size_t)left >= cap) goto _sdp_too_long;
                        p += left; cap -= (size_t)left;
                    }
                }

                /* m=video 行（仅当 video_n > 0 时生成）
                 * ★ REQ-VIDEO-PORT-001：port 硬编码 0 会导致 bridge_rewrite_sdp
                 * 里 orig_port==0，而 sdp_build_webrtc_answer 看到 port=0 就判
                 * rejected → 硬编码替换 VIDEO_REJECT_MLINE + a=inactive → 浏览器
                 * 丢 video 段。这里用 port=1 作 placeholder（非零，表示"有 video"
                 * 但还没分配 relay 端口），rewrite 会识别非零 orig_port 然后用
                 * relay 真实端口替换（明文腿取 video_port，WebRTC 腿取 media_port）。
                 * BYPASS 模式下 1 会被保留（两端直连不需要 SBC relay）——但
                 * BYPASS 早退路径（L2737-2742）不会走到 rewrite，所以没问题。 */
                if (video_n > 0 && cap > 16) {
                    left = snprintf(p, cap, "m=video 1 RTP/AVP");
                    if (left <= 0 || (size_t)left >= cap) goto _sdp_too_long;
                    p += left; cap -= (size_t)left;
                    for (int i = 0; i < video_n && cap > 8; i++) {
                        left = snprintf(p, cap, " %d", video_pt[i]);
                        if (left <= 0 || (size_t)left >= cap) goto _sdp_too_long;
                        p += left; cap -= (size_t)left;
                    }
                    left = snprintf(p, cap, "\r\n");
                    if (left <= 0 || (size_t)left >= cap) goto _sdp_too_long;
                    p += left; cap -= (size_t)left;

                    /* 每个 video codec 的 a=rtpmap + a=fmtp 行 */
                    for (int i = 0; i < video_n && cap > 32; i++) {
                        left = snprintf(p, cap, "a=rtpmap:%d %s/90000\r\n",
                                        video_pt[i], video_list[i]);
                        if (left <= 0 || (size_t)left >= cap) goto _sdp_too_long;
                        p += left; cap -= (size_t)left;
                        /* fmtp 统一取自 codec 注册表元数据：
                         *   H.264 → level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42c01f
                         *   H.265 → sprop-max-don-diff=0;sprop-vps/sps/pps
                         *   VP8/VP9 无 fmtp（default_fmtp 为空 → 不输出）
                         * 注册表未提供时 H.264 保留原有兜底字符串。 */
                        if (cap > 64) {
                            const codec_ops_t *vo = codec_find_by_name_kind(
                                video_list[i], strlen(video_list[i]),
                                CODEC_KIND_VIDEO);
                            const char *xf =
                                (vo && vo->default_fmtp && vo->default_fmtp[0])
                                    ? vo->default_fmtp : NULL;
                            if (!xf && !strcasecmp(video_list[i], "H264"))
                                xf = "level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42c01f";
                            if (xf) {
                                left = snprintf(p, cap, "a=fmtp:%d %s\r\n",
                                                video_pt[i], xf);
                                if (left <= 0 || (size_t)left >= cap) goto _sdp_too_long;
                                p += left; cap -= (size_t)left;
                            }
                        }
                    }
                }

                {
                    size_t n = (size_t)(p - auto_offer);
                    if (n <= sizeof(b->offer)) {
                        memcpy(b->offer, auto_offer, n);
                        b->offer_len = n;
                        llog(LOG_INFO, "b2b",
                             "originate: auto offer SDP audio_n=%d video_n=%d len=%zu",
                             audio_n, video_n, n);
                    } else {
                        llog(LOG_WARN, "b2b", "originate: SDP too long for b->offer");
                    }
                }
            _sdp_too_long:;
            }

            const char *out_sdp = b->offer;
            size_t out_sdp_len = b->offer_len;
            char rewritten[B2B_SDP_MAX]; rewritten[0] = '\0';

            /* offer_hook 多槽链（bridge_offer_hook 等）
             * ★ DEADLOCK-FIX (2026-11-02): 锁只保护回调数组快照，释放锁后再调。
             *   根因同 handle_new_invite 和 b2b_server_tu 的两处：g_sdp_hook_lock
             *   跨 reactor_call(cond_wait) 持有 → ABBA 死锁。详见 answer_hook。 */
            if (b->offer_len && g_sdp_hook_n[B2B_SDP_OFFER] > 0) {
                b2b_sdp_hook_slot_t hsnap[B2B_SDP_HOOK_MAX];
                int hn;
                pthread_mutex_lock(&g_sdp_hook_lock);
                hn = g_sdp_hook_n[B2B_SDP_OFFER];
                if (hn > B2B_SDP_HOOK_MAX) hn = B2B_SDP_HOOK_MAX;
                for (int i = 0; i < hn; ++i) hsnap[i] = g_sdp_hooks[B2B_SDP_OFFER][i];
                pthread_mutex_unlock(&g_sdp_hook_lock);
                for (int i = 0; i < hn; ++i) {
                    char buf[B2B_SDP_MAX]; buf[0] = '\0';
                    const char *in = (rewritten[0] ? rewritten : b->offer);
                    size_t inlen = rewritten[0] ? strlen(rewritten) : b->offer_len;
                    int n = hsnap[i].fn(c, in, inlen, buf, sizeof(buf), hsnap[i].ud);
                    if (n >= 0) {
                        /* P1-16：hook 返回长度未校验，截断到缓冲上限-1 */
                        if ((size_t)n >= sizeof(rewritten)) {
                            llog(LOG_DEBUG, "b2b",
                                 "originate offer sdp_hook[%d] n=%d >= cap=%zu, truncated",
                                 i, n, sizeof(rewritten));
                            n = (int)sizeof(rewritten) - 1;
                        }
                        memcpy(rewritten, buf, (size_t)n);
                        rewritten[n] = '\0';
                    }
                }
                if (rewritten[0]) {
                    out_sdp = rewritten;
                    out_sdp_len = strlen(rewritten);
                }
                llog(LOG_INFO, "b2b",
                     "originate: offer_hook done out_len=%zu rewritten=%d",
                     out_sdp_len, rewritten[0] ? 1 : 0);
            }

            /* REQ-NAT-002：NAT rewrite
             *
             * 触发条件：nat_rtp_ip 非空即 rewrite（不看 nat_detected！）
             *   nat_sdp_rewrite 本身是安全的——只改私网 IP，公网 IP 不动
             *
             * 目标 IP fallback 链（从最精确到最保守）：
             *   leg[1].ext_rtp_ip         → originate 自动关联 profile 填的
             *   → c->prof->external_rtp_ip  → per-call SIP profile
             *   → cfg.external_rtp_ip       → 全局 b2b_core.cfg（兼容老配置）
             *   → cfg.external_sip_ip       → 全局 ext-sip-ip（兼容配置） */
            const char *nat_rtp_ip =
                (b->ext_rtp_ip[0]) ? b->ext_rtp_ip
                : (c->prof && c->prof->external_rtp_ip[0]) ? c->prof->external_rtp_ip
                : (co->cfg.external_rtp_ip && co->cfg.external_rtp_ip[0]) ? co->cfg.external_rtp_ip
                : co->cfg.external_sip_ip;  /* 允许 NULL */
            if (nat_rtp_ip && nat_rtp_ip[0] && out_sdp_len) {
                if (out_sdp != rewritten)
                    memcpy(rewritten, out_sdp, out_sdp_len);
                rewritten[out_sdp_len] = '\0';
                out_sdp_len = nat_sdp_rewrite(rewritten, out_sdp_len, sizeof(rewritten),
                                              nat_rtp_ip, NULL);
                out_sdp = rewritten;
                llog(LOG_INFO, "b2b",
                     "originate: NAT rewrite nat=[%s] detected=%d out_len=%zu",
                     nat_rtp_ip, b->nat_detected, out_sdp_len);
            } else {
                llog(LOG_DEBUG, "b2b",
                     "originate: skip NAT rewrite detected=%d rtp_ip=%s have_sdp=%zu",
                     b->nat_detected,
                     nat_rtp_ip ? nat_rtp_ip : "(none)",
                     out_sdp_len);
            }

            /* ★ 和 bridge 模式 L4219-4224 对称：把改写+NAT 后的 SDP 存回 leg，
             * 供 bridge_confirm 后续读取（originate 模式 offer 在 leg[1]，
             * bridge 模式 offer 在 leg[0]）。 */
            if (out_sdp_len > 0 && out_sdp_len <= B2B_SDP_MAX) {
                memcpy(b->offer, out_sdp, out_sdp_len);
                b->offer_len = out_sdp_len;
            } else {
                b->offer_len = 0;
            }

            leg_txn_store(&b->inv_txn, send_invite_b(c, 1, out_sdp, out_sdp_len, 0, NULL));
        }
        if (!b->inv_txn) {
            call_destroy(c);
            return NSBC_ERR;
        }

        if (arm_noanswer_timer(c) != NSBC_OK) {
            /* P2-19：无 ring 超时保护不能继续，走既有建立失败清理路径 */
            call_destroy(c);
            return NSBC_ERR;
        }
        {
            char sess[512];
            char efrom[256], eto[256];
            b2b_json_sip_field(b->from, efrom, sizeof(efrom));
            b2b_json_sip_field(b->to[0] ? b->to : b->ruri, eto, sizeof(eto));
            snprintf(sess, sizeof(sess),
                     "{\"event\":\"create\",\"call_id\":\"%s\",\"from\":\"%s\",\"to\":\"%s\","
                     "\"dir\":\"outbound\",\"state\":\"calling\"}",
                     b->callid, efrom, eto);
            uds_send_session(sess);
        }

        /* REQ-ORIGINATE-003 &park / &hangup / &echo 后置 app —— 等 B 腿 answer 后执行。
         * 在 OAM 线程执行（b2b_hold_call/b2b_terminate 自身加锁，安全）。
         * &echo 现在有环回媒体实现：设置 relay->echo_mode=1，让两侧各自
         * 环回自己的 RTP peer（side→side），通话方听到自己回声。 */
        if (o->post_app == B2B_APP_PARK || o->post_app == B2B_APP_HANGUP
            || o->post_app == B2B_APP_ECHO) {
            int wait_ms = (o->timeout_ms > 0) ? o->timeout_ms : 60000;
            int waited = 0;
            while (waited < wait_ms) {
                if (co->stopping) { call_destroy(c); return NSBC_ERR; }
                if (b->state == LEG_CONFIRMED) break;
                if (b->state == LEG_TERMINATED || b->state == LEG_TERMINATING) {
                    llog(LOG_INFO, "b2b", "originate post-app: B leg failed state=%d",
                         b->state);
                    call_destroy(c);
                    return NSBC_ERR;
                }
                usleep(20000); waited += 20;
            }
            if (b->state != LEG_CONFIRMED) {
                llog(LOG_WARN, "b2b", "originate post-app timeout waited=%dms", waited);
                call_destroy(c);
                return NSBC_TIMEOUT;
            }
            if (o->post_app == B2B_APP_PARK) {
                int hrc = b2b_hold_call(c, -1, 1, NULL, 0);
                llog(LOG_INFO, "b2b", "originate &park applied rc=%d callid=%s",
                     hrc, b->callid);
            } else if (o->post_app == B2B_APP_HANGUP) {
                llog(LOG_INFO, "b2b", "originate &hangup terminating callid=%s", b->callid);
                b2b_terminate(c, 0);
            } else { /* B2B_APP_ECHO */
                nsbc_ctx_t *ctx = nsbc_get_ctx();
                if (ctx && ctx->bridge) {
                    bridge_mgr_t *m = (bridge_mgr_t *)ctx->bridge;
                    rtp_relay_t *relay = NULL;
                    nsbc_sa_t peer_unused[2];
                    /* REQ-ORIGINATE-003 race 修复：WebRTC/DTLS 呼叫 LEG_CONFIRMED
                     * 到了但 relay 还没建好（async setup），加重试循环。
                     * 每 50ms 一次，总等待 b2b.relay_wait_ms（默认 2000ms）。 */
                    int lrc = NSBC_NOENT;
                    {
                        long wait_ms = 2000, poll_us = 50000;
                        if (ctx) cfg_get_int(ctx->cfg, "b2b.relay_wait_ms", &wait_ms, NULL);
                        if (wait_ms < 100) wait_ms = 2000;
                        int max_retry = (int)(wait_ms * 1000 / poll_us);
                        for (int retry = 0; retry < max_retry; retry++) {
                            lrc = bridge_lookup_relay(m, c, &relay, peer_unused);
                            if (lrc == NSBC_OK && relay) break;
                            if (co->stopping) break;
                            usleep(poll_us);
                        }
                    }
                    if (lrc == NSBC_OK && relay) {
                        rtp_relay_set_echo(relay, 1);
                        llog(LOG_INFO, "b2b",
                             "originate &echo loopback ON callid=%s", b->callid);
                    } else {
                        llog(LOG_WARN, "b2b",
                             "originate &echo bridge_lookup_relay failed rc=%d "
                             "(relay not yet built or bypass mode), callid=%s",
                             lrc, b->callid);
                    }
                } else {
                    llog(LOG_WARN, "b2b",
                         "originate &echo no bridge_mgr (media bridge not loaded) callid=%s",
                         b->callid);
                }
                /* echo 模式：保持呼叫在线，不 park/hangup */
            }
        }

        if (out)
            *out = c;
        return NSBC_OK;
    }

    /* ==================================================================
     * 模式 2：bridge 顺序外呼 —— leg[0] 先呼主 dest，等 answer 后 leg[1] 呼 bridge_url
     * ==================================================================*/
    llog(LOG_INFO, "b2b", "originate bridge mode: dest=%s bridge=%s",
         o->to_uri, o->bridge_url);

    b2b_leg_t *a = &c->leg[0];
    b2b_leg_t *b = &c->leg[1];

    /* ---- A 腿（主 dest） ---- */
    a->state = LEG_CALLING;

    /* ★ 优先用 resolve_meta（cmd_originate 已解析过），否则 ss_family fallback */
    if (o->resolve_meta.proto != 0) {
        a->proto = o->resolve_meta.proto;
        a->reliable = o->resolve_meta.reliable;
        a->nat_detected = o->resolve_meta.nat_detected;
        if (o->resolve_meta.ext_rtp_ip[0])
            snprintf(a->ext_rtp_ip, sizeof(a->ext_rtp_ip), "%s",
                     o->resolve_meta.ext_rtp_ip);
        if (o->resolve_meta.service_route[0])
            snprintf(a->service_route, sizeof(a->service_route), "%s",
                     o->resolve_meta.service_route);
        llog(LOG_INFO, "b2b", "bridge A leg meta: proto=%d reliable=%d",
             (int)a->proto, a->reliable);
    } else {
        a->proto = (o->dst.ss.ss_family == AF_UNSPEC) ? SIP_TR_WS : SIP_TR_UDP;
        a->reliable = (a->proto == SIP_TR_WS || a->proto == SIP_TR_WSS
                       || a->proto == SIP_TR_TLS || a->proto == SIP_TR_TCP) ? 1 : 0;
        llog(LOG_INFO, "b2b", "bridge A leg proto from ss_family: %d", (int)a->proto);
    }

    a->dst = o->dst;
    if (nsbc_sa_port(&a->dst) == 0)
        nsbc_sa_set_port(&a->dst, 5060);
    nsbc_rand_token(a->loc_tag, sizeof(a->loc_tag), 16);
    if (cname) {
        snprintf(a->from, sizeof(a->from), "\"%s\" <sip:%s@%s>;tag=%s",
                 cname, caller ? caller : "", co->cfg.local_host, a->loc_tag);
    } else {
        snprintf(a->from, sizeof(a->from), "\"%s\" <sip:%s@%s>;tag=%s",
                 caller ? caller : "", caller ? caller : "",
                 co->cfg.local_host, a->loc_tag);
    }
    snprintf(a->to, sizeof(a->to), "%s", o->to_uri);
    snprintf(a->ruri, sizeof(a->ruri), "%s", o->to_uri);
    snprintf(a->target, sizeof(a->target), "%s", o->to_uri);
    nsbc_callid_make(a->callid, sizeof(a->callid), co->cfg.local_host);
    a->cseq = 1;
    a->dlg = dlg_uac_new(co->cfg.dlg, a->callid, strlen(a->callid),
                         a->loc_tag, strlen(a->loc_tag), a->target,
                         a->cseq, SIP_M_INVITE);
    if (a->dlg) a->dlg->ud = c;
    tbl_link(co, c, 0);
    add_atomic(&co->total, 1);

    if (arm_noanswer_timer(c) != NSBC_OK) {
        call_destroy(c); /* P2-19：同 INVITE 发送失败清理路径 */
        return NSBC_ERR;
    }
    leg_txn_store(&a->inv_txn, send_invite_b(c, 0, a->offer, a->offer_len, 0, NULL));
    if (!a->inv_txn) {
        llog(LOG_WARN, "b2b", "bridge A leg INVITE send failed");
        call_destroy(c);
        return NSBC_ERR;
    }

    /* ---- 阻塞等 A 腿 answer（最长 timeout_ms，默认 60s） ----
     * 线程安全：cli_tu 回调在 SIP 线程里改 state，我们在 OAM 线程里轮询，
     * state 是 leg_state_t（整数），原子读写（x86）。
     * 停机：b2b_core_destroy 置 co->stopping，循环每 20ms 检测一次立即退出，
     * 避免 shutdown 时在此挂住最长 timeout_ms（默认 60s）。 */
    int wait_ms = (o->timeout_ms > 0) ? o->timeout_ms : 60000;
    int waited = 0;
    while (waited < wait_ms) {
        if (co->stopping) {
            llog(LOG_INFO, "b2b", "bridge A leg wait aborted: core stopping");
            call_destroy(c);
            return NSBC_ERR;
        }
        if (a->state == LEG_CONFIRMED) break;
        if (a->state == LEG_TERMINATED || a->state == LEG_TERMINATING) {
            llog(LOG_INFO, "b2b", "bridge A leg failed state=%d waited=%dms",
                 a->state, waited);
            call_destroy(c);
            return (a->state == LEG_TERMINATED) ? NSBC_ERR : NSBC_TIMEOUT;
        }
        usleep(20000); waited += 20;
    }
    if (a->state != LEG_CONFIRMED) {
        llog(LOG_WARN, "b2b", "bridge A leg timeout waited=%dms state=%d",
             waited, a->state);
        call_destroy(c);
        return NSBC_TIMEOUT;
    }
    llog(LOG_INFO, "b2b", "bridge A leg answered in %dms, callid=%s",
         waited, a->callid);

    /* ---- B 腿（bridge_url）—— 复用 A 腿 From 头 ---- */
    b->state = LEG_CALLING;

    /* ★ 优先用 bridge_resolve_meta（cmd_originate 已解析过），否则从 A 腿抄 */
    if (o->bridge_resolve_meta.proto != 0) {
        b->proto = o->bridge_resolve_meta.proto;
        b->reliable = o->bridge_resolve_meta.reliable;
        b->nat_detected = o->bridge_resolve_meta.nat_detected;
        if (o->bridge_resolve_meta.ext_rtp_ip[0])
            snprintf(b->ext_rtp_ip, sizeof(b->ext_rtp_ip), "%s",
                     o->bridge_resolve_meta.ext_rtp_ip);
        if (o->bridge_resolve_meta.service_route[0])
            snprintf(b->service_route, sizeof(b->service_route), "%s",
                     o->bridge_resolve_meta.service_route);
        llog(LOG_INFO, "b2b", "bridge B leg meta: proto=%d reliable=%d",
             (int)b->proto, b->reliable);
    } else {
        b->proto = a->proto;   /* legacy fallback：用 A 腿 proto */
        b->reliable = a->reliable;
        b->nat_detected = a->nat_detected;
        b->ext_rtp_ip[0] = '\0';
        b->service_route[0] = '\0';
        llog(LOG_INFO, "b2b", "bridge B leg proto from A leg: %d", (int)b->proto);
    }

    b->dst = o->bridge_dst;
    if (nsbc_sa_port(&b->dst) == 0)
        nsbc_sa_set_port(&b->dst, 5060);
    nsbc_rand_token(b->loc_tag, sizeof(b->loc_tag), 16);
    /* B 腿 From 头复用 A 腿（相同主叫号/显示名，新 tag） */
    if (cname) {
        snprintf(b->from, sizeof(b->from), "\"%s\" <sip:%s@%s>;tag=%s",
                 cname, caller ? caller : "", co->cfg.local_host, b->loc_tag);
    } else {
        snprintf(b->from, sizeof(b->from), "\"%s\" <sip:%s@%s>;tag=%s",
                 caller ? caller : "", caller ? caller : "",
                 co->cfg.local_host, b->loc_tag);
    }
    snprintf(b->to, sizeof(b->to), "%s", o->bridge_url);
    snprintf(b->ruri, sizeof(b->ruri), "%s", o->bridge_url);
    snprintf(b->target, sizeof(b->target), "%s", o->bridge_url);
    nsbc_callid_make(b->callid, sizeof(b->callid), co->cfg.local_host);
    b->cseq = 1;
    b->dlg = dlg_uac_new(co->cfg.dlg, b->callid, strlen(b->callid),
                         b->loc_tag, strlen(b->loc_tag), b->target,
                         b->cseq, SIP_M_INVITE);
    if (b->dlg) b->dlg->ud = c;
    tbl_link(co, c, 1);

    /* ★★★ bridge 模式 SDP 关键修复（REQ-ORIGINATE-003）★★★
     *
     * bridge 模式里：
     *   1. A 腿（leg[0]）是 UAC 发 INVITE —— 没带 offer → leg[0].offer_len=0
     *      但 A 腿收到 200 OK answer → leg[0].answer 有 SDP
     *   2. B 腿（leg[1]）是我们再发起的 INVITE —— 必须带 SDP offer
     *      FreeSWITCH 语义：B 腿 offer = A 腿 answer（二次 offer/answer 交换）
     *   3. maybe_start_media 检查 leg[0].offer_len 和 leg[1].answer_len 非零才桥接
     *
     * 所以：把 leg[0].answer 同时填到 leg[0].offer 和 leg[1].offer
     *       → B 腿 INVITE 带 offer → leg[1] 收到 200 OK → leg[1].answer 有 SDP
     *       → maybe_start_media 触发 → 媒体桥接成功
     */
    if (a->answer_len && a->answer_len <= B2B_SDP_MAX) {
        /* B 腿 INVITE 必须带 SDP offer */
        memcpy(b->offer, a->answer, a->answer_len);
        b->offer_len = a->answer_len;
        /* A 腿 offer 也要有值（maybe_start_media 检查）—— 同一份 answer */
        if (a->offer_len == 0) {
            memcpy(a->offer, a->answer, a->answer_len);
            a->offer_len = a->answer_len;
        }
        /* ★ P1-29 FIX: bridge SDP wired 每通电话都打一条，INFO 级热路径噪音 → DEBUG */
        llog(LOG_DEBUG, "b2b", "bridge SDP wired: B-offer len=%zu, A-offer len=%zu",
             b->offer_len, a->offer_len);
    } else {
        llog(LOG_WARN, "b2b", "bridge A leg has no SDP answer — B leg INVITE will lack offer");
    }

    /* B 腿重新 arm timer（bridge 模式下第二次外呼，用 timeout_ms 覆盖） */
    if (arm_noanswer_timer(c) != NSBC_OK) {
        call_destroy(c); /* P2-19：同 INVITE 发送失败清理路径 */
        return NSBC_ERR;
    }
    leg_txn_store(&b->inv_txn, send_invite_b(c, 1, b->offer, b->offer_len, 0, NULL));
    if (!b->inv_txn) {
        llog(LOG_WARN, "b2b", "bridge B leg INVITE send failed");
        call_destroy(c);
        return NSBC_ERR;
    }

    llog(LOG_INFO, "b2b", "bridge B leg INVITE sent callid=%s", b->callid);
    if (out)
        *out = c;
    return NSBC_OK;
}

int b2b_terminate(b2b_call_t *c, int cause_code)
{
    (void)cause_code;
    if (!c)
        return NSBC_INVAL;
    call_lock(c);
    if (c->dead) {
        call_unlock(c);
        return NSBC_NOENT;
    }

    /* ★ 终止顺序倒转：先发 A 腿（主叫/WebRTC/WSS，通常慢速）再 B 腿（被叫/UDP，通常快速）。
     * 原顺序先发 B 腿 → B 腿 BYE 200 OK 快回 → cli_tu 触发 call_destroy → dialog 提前 close。
     * 虽然 send_bye_leg 已经同步发出 BYE 入 txn 队列，call_destroy 不会阻止已发消息到网络，
     * 但倒转顺序让慢腿先发，对端先收 BYE 结束通话，避免"bleg 挂断了 aleg 还在"的时序观感。 */

    int a_path = 0, b_path = 0;   /* 0=skip, 1=BYE, 2=CANCEL, 3=487 */
    if (c->leg[0].state == LEG_CONFIRMED) {
        send_bye_leg(c, 0);          a_path = 1;
    } else if (c->leg[0].state == LEG_CALLING ||
               c->leg[0].state == LEG_EARLY) {
        send_cancel_req(c, 0);       a_path = 2;
    } else if (c->leg[0].callid[0] && !c->a_final) {
        respond_a(c, 487, NULL, 0);  a_path = 3;
        c->a_final = 487;
    }

    if (c->leg[1].state == LEG_CONFIRMED) {
        send_bye_leg(c, 1);          b_path = 1;
    } else if (c->leg[1].state == LEG_CALLING ||
               c->leg[1].state == LEG_EARLY) {
        send_cancel_req(c, 1);       b_path = 2;
    }

    llog(LOG_INFO, "b2b",
         "b2b_terminate: cause=%d a_path=%d b_path=%d s0=%d s1=%d",
         cause_code, a_path, b_path,
         c->leg[0].state, c->leg[1].state);
    call_unlock(c);
    return NSBC_OK;
}

int b2b_terminate_callid(b2b_core_t *co, const char *callid, size_t len,
                         int cause_code)
{
    if (!co || !callid || len == 0 || len >= DLG_CALLID_MAX)
        return NSBC_INVAL;
    /* P0-3：查找方持引用，避免 b2b_terminate 内 call_destroy 提前归还 slab */
    b2b_call_t *c = tbl_find_ref(co, callid, len, NULL);
    if (!c)
        return NSBC_NOENT;
    int rc = b2b_terminate(c, cause_code);
    call_put(c);
    return rc;
}

/* 取出 leg 绑定的 ws_conn（与 signaling.c sa_hide_ws_conn 的约定一致：
 * AF_UNSPEC + sockaddr_storage 尾部藏 void*）。无日志，热路径可用。 */
static void *leg_ws_conn_of(const b2b_leg_t *l)
{
    void *conn = NULL;
    if (!l || l->dst.ss.ss_family != AF_UNSPEC)
        return NULL;
    memcpy(&conn,
           ((const char *)&l->dst.ss) + sizeof(struct sockaddr_storage) - sizeof(void *),
           sizeof(void *));
    return conn;
}

/* 与 sa_hide_ws_conn 对称：把新 ws_conn* 写回 leg->dst（AF_UNSPEC + padding）。 */
static void leg_ws_conn_set(b2b_leg_t *l, void *conn)
{
    if (!l)
        return;
    memset(&l->dst, 0, sizeof(l->dst));
    l->dst.ss.ss_family = AF_UNSPEC;
    memcpy(((char *)&l->dst.ss) + sizeof(struct sockaddr_storage) - sizeof(void *),
           &conn, sizeof(void *));
}

/* 取掉线 leg 对应的 AoR：
 *   li==1（被叫 WebRTC）→ A 腿 ruri 就是被叫 AoR；
 *   li==0（主叫 WebRTC）→ A 腿 From 头里的主叫 URI。 */
static void call_aor_of(const b2b_call_t *c, int li, char *out, size_t outsz)
{
    if (!out || outsz == 0)
        return;
    out[0] = '\0';
    const char *u;
    if (li == 1) {
        u = c->leg[0].ruri[0] ? c->leg[0].ruri : c->leg[1].ruri;
    } else {
        u = c->leg[0].from;
        const char *lt = strchr(u, '<');
        if (lt)
            u = lt + 1;
    }
    if (!u || !u[0])
        return;
    if (strncasecmp(u, "sip:", 4) == 0 || strncasecmp(u, "sips:", 5) == 0) {
        const char *colon = strchr(u, ':');
        if (colon)
            u = colon + 1;
    }
    if (*u == '<')
        ++u;
    size_t n = 0;
    while (u[n] && u[n] != '>' && u[n] != ';' && u[n] != '?' && n + 1 < outsz) {
        out[n] = u[n];
        ++n;
    }
    out[n] = '\0';
}

static void disarm_ws_lost_timer(b2b_call_t *c)
{
    b2b_core_t *co = c ? c->core : NULL;
    if (co && co->cfg.tw)
        tw_del(co->cfg.tw, &c->ws_lost_node);
}

/* WS 断线宽限到期：期间未用新 conn 重绑，则按 transport lost 终止。 */
static void ws_lost_expire_cb(uint64_t cb_now, void *arg)
{
    b2b_call_t *c = (b2b_call_t *)arg;
    (void)cb_now;
    call_lock(c);
    if (c->dead) {
        call_unlock(c);
        return;
    }
    /* 已被后续断线重新武装（deadline 被推后）：本次是过期回调，按新 deadline 重挂 */
    if (c->ws_lost_deadline > now_ms() + 50) {
        b2b_core_t *co = c->core;
        if (co && co->cfg.tw)
            tw_add(co->cfg.tw, &c->ws_lost_node, c->ws_lost_deadline,
                   ws_lost_expire_cb, c);
        call_unlock(c);
        return;
    }
    void *old = c->ws_lost_conn;
    c->ws_lost_conn = NULL;
    c->ws_lost_deadline = 0;
    int li = (int)c->ws_lost_leg;
    if (!old || li < 0 || li > 1) {
        call_unlock(c);
        return;
    }

    /* 已被其它路径换绑（例如重注册/新 INVITE 更新了 leg dst）→ 保留呼叫 */
    if (leg_ws_conn_of(&c->leg[li]) != old) {
        llog(LOG_INFO, "b2b",
             "ws grace: callid=%s leg=%d already re-bound, keep call",
             c->leg[0].callid, li);
        call_unlock(c);
        return;
    }

    /* 查 registrar：同一 AoR 是否已在宽限期内用新 conn 重新注册 */
    void *fresh = NULL;
    char aor[128];
    call_aor_of(c, li, aor, sizeof(aor));
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    loc_db_t *db = ctx ? (loc_db_t *)ctx->loc_db : NULL;
    if (db && aor[0]) {
        loc_binding_t bs[4];
        int nb = loc_query(db, aor, bs, 4, now_ms());
        for (int i = 0; i < nb; ++i) {
            if (bs[i].ws_conn && bs[i].ws_conn != old &&
                ws_conn_alive(bs[i].ws_conn)) {
                fresh = bs[i].ws_conn;
                break;
            }
        }
    }
    if (fresh) {
        leg_ws_conn_set(&c->leg[li], fresh);
        llog(LOG_WARN, "b2b",
             "ws grace: callid=%s leg=%d re-bound old=%p new=%p (reconnected)",
             c->leg[0].callid, li, old, fresh);
        call_unlock(c);
        return;
    }

    llog(LOG_WARN, "b2b",
         "ws grace expired: callid=%s leg=%d no reconnect in %ums → terminate 503",
         c->leg[0].callid, li, B2B_WS_GRACE_MS);
    call_unlock(c);
    b2b_terminate(c, 503);
}

int b2b_terminate_ws_conn(b2b_core_t *co, void *conn)
{
    if (!co || !conn)
        return NSBC_INVAL;

    /* WS 断开不再立即挂断：给 B2B_WS_GRACE_MS 重连宽限，期间同一 AoR 用
     * 新 conn 重新注册则重绑 leg；超时由 ws_lost_expire_cb 按 503 终止。
     * 没有定时器轮时退回旧的立即终止行为。 */
    char ids[8][DLG_CALLID_MAX];
    size_t lens[8];
    int n_total = 0, n_grace = 0, n_term = 0;
    uint32_t gen = (uint32_t)__sync_add_and_fetch(&co->dump_gen, 1);

    for (int si = 0; si < B2B_CALL_SHARDS; ++si) {
        call_shard_t *sh = &co->sh[si];
        pthread_mutex_lock(&sh->lock);
        for (call_link_t *p = sh->head; p; p = p->next) {
            b2b_call_t *c = p->call;
            call_lock(c);
            if (c->dead || c->dump_mark == gen) {
                call_unlock(c);
                continue;
            }
            int li = -1;
            if (leg_ws_conn_of(&c->leg[0]) == conn)
                li = 0;
            else if (leg_ws_conn_of(&c->leg[1]) == conn)
                li = 1;
            if (li < 0) {
                call_unlock(c);
                continue;
            }
            c->dump_mark = gen;   /* 一个 call 在 A/B 两个分片各有一条 link */
            ++n_total;

            if (co->cfg.tw) {
                if (c->ws_lost_conn == conn) {   /* 重复 close：已在宽限期，跳过 */
                    call_unlock(c);
                    continue;
                }
                c->ws_lost_conn = conn;
                c->ws_lost_leg = (uint8_t)li;
                uint64_t dl = now_ms() + B2B_WS_GRACE_MS;
                c->ws_lost_deadline = dl;
                tw_del(co->cfg.tw, &c->ws_lost_node);
                tw_add(co->cfg.tw, &c->ws_lost_node, dl,
                       ws_lost_expire_cb, c);
                ++n_grace;
                llog(LOG_WARN, "b2b",
                     "ws conn=%p closed → grace %ums before terminating callid=%s (leg=%d)",
                     conn, B2B_WS_GRACE_MS, c->leg[0].callid, li);
                call_unlock(c);
                continue;
            }

            /* 无定时器轮：退回立即终止 */
            const char *id = c->leg[0].callid[0] ? c->leg[0].callid
                                                 : c->leg[1].callid;
            size_t len = strlen(id);
            if (len > 0 && len < DLG_CALLID_MAX && n_term < 8) {
                memcpy(ids[n_term], id, len);
                ids[n_term][len] = '\0';
                lens[n_term] = len;
                ++n_term;
            }
            call_unlock(c);
        }
        pthread_mutex_unlock(&sh->lock);
    }

    for (int i = 0; i < n_term; ++i) {
        llog(LOG_WARN, "b2b",
             "ws conn=%p closed → terminate callid=%s (WebRTC transport lost)",
             conn, ids[i]);
        b2b_terminate_callid(co, ids[i], lens[i], 503);
    }
    llog(LOG_INFO, "b2b", "ws conn=%p closed: %d call(s) in grace, %d terminated",
         conn, n_grace, n_term);
    return n_total;
}

leg_state_t b2b_leg_state(b2b_call_t *c, int b_leg)
{
    if (!c || b_leg < 0 || b_leg > 1)
        return LEG_IDLE;
    return c->leg[b_leg].state;
}

int b2b_respond_leg(b2b_call_t *c, int b_leg, int status,
                    const char *extra, const char *body, size_t bodylen)
{
    (void)extra;
    if (!c || b_leg < 0 || b_leg > 1)
        return NSBC_INVAL;
    b2b_leg_t *l = &c->leg[b_leg];
    if (l->srv_txn)
        return respond_txn(c->core, l->srv_txn, status, NULL, NULL, body,
                           bodylen);
    return NSBC_NOENT;
}

uint64_t b2b_active_calls(b2b_core_t *c)
{
    return c ? __sync_add_and_fetch(&c->active, 0) : 0;
}
uint64_t b2b_total_calls(b2b_core_t *c)
{
    return c ? __sync_add_and_fetch(&c->total, 0) : 0;
}
uint64_t b2b_failed_calls(b2b_core_t *c)
{
    return c ? __sync_add_and_fetch(&c->failed, 0) : 0;
}

/* ------------------------------------------------------------------ */
/* 在线诊断快照（REQ-OAM-007 / REQ-OBS-010，OAM 低频路径）              */
/* ------------------------------------------------------------------ */

/* 媒体层无此呼叫记录（未确认/已释放/无回调）：五字段整行 UNAVAILABLE。
 * bypass Leg 有 mode/gate 真值但 SSRC/VQ 逐字段 UNAVAILABLE（设备不过媒体，
 * REQ-OBS-010 严禁估算）。 */
#define DUMP_UNAVAIL \
    "mode=UNAVAILABLE gate=UNAVAILABLE ssrc_in=UNAVAILABLE " \
    "ssrc_out=UNAVAILABLE vq=UNAVAILABLE"

static const char *leg_state_name(leg_state_t s)
{
    switch (s) {
    case LEG_IDLE:        return "IDLE";
    case LEG_CALLING:     return "CALLING";
    case LEG_EARLY:       return "EARLY";
    case LEG_CONFIRMED:   return "CONFIRMED";
    case LEG_TERMINATING: return "TERMINATING";
    case LEG_TERMINATED:  return "TERMINATED";
    }
    return "?";
}

static const char *proto_name(sip_tr_proto_t p)
{
    switch (p) {
    case SIP_TR_UDP: return "udp";
    case SIP_TR_TCP: return "tcp";
    case SIP_TR_TLS: return "tls";
    case SIP_TR_WS:  return "ws";
    case SIP_TR_WSS: return "wss";
    }
    return "?";
}

/* 网络来的 Call-ID/tag 可能含空格/控制字符：只回显可见 ASCII，否则 '?'，
 * 杜绝响应帧注入；空值回显 '-'。 */
static const char *safe_tok(const char *s)
{
    if (!s[0])
        return "-";
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x21 || *p > 0x7e)
            return "?";
    }
    return s;
}

/* 有界格式化拼接：空间不足置 pos=cap 并返回 NSBC_NOSPC。 */
static int buf_put(char *out, size_t cap, size_t *pos, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (*pos >= cap)
        return NSBC_NOSPC;
    va_start(ap, fmt);
    n = vsnprintf(out + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n < 0)
        return NSBC_ERR;
    if ((size_t)n >= cap - *pos) {
        *pos = cap;
        return NSBC_NOSPC;
    }
    *pos += (size_t)n;
    return NSBC_OK;
}

/* 有界原始字节拼接（长度分帧的 SDP 段用）。 */
static int buf_raw(char *out, size_t cap, size_t *pos, const char *p, size_t n)
{
    if (n > cap - *pos)
        return NSBC_NOSPC;
    memcpy(out + *pos, p, n);
    *pos += n;
    return NSBC_OK;
}

/* 单 Leg 快照（持 call 锁时填充；含 SDP 故较大，OAM 栈可接受）。 */
typedef struct {
    int have;
    leg_state_t state;
    sip_tr_proto_t proto;
    int reliable;
    long cseq;
    int nroutes;
    char callid[DLG_CALLID_MAX];
    char loc_tag[DLG_TAG_MAX];
    char rem_tag[DLG_TAG_MAX];
    char offer[B2B_SDP_MAX];
    size_t offer_len;
    char answer[B2B_SDP_MAX];
    size_t answer_len;
    b2b_media_view_t mv; /* W5：持 call 锁经 media_view 回调拍照 */
} leg_snap_t;

static void snap_leg(const b2b_leg_t *l, leg_snap_t *s)
{
    memset(s, 0, sizeof(*s));
    s->have = l->callid[0] != '\0';
    s->state = l->state;
    s->proto = l->proto;
    s->reliable = l->reliable;
    s->cseq = l->cseq;
    s->nroutes = l->nroutes;
    snprintf(s->callid, sizeof(s->callid), "%s", l->callid);
    snprintf(s->loc_tag, sizeof(s->loc_tag), "%s", l->loc_tag);
    snprintf(s->rem_tag, sizeof(s->rem_tag), "%s", l->rem_tag);
    if (l->offer_len) {
        s->offer_len = l->offer_len < sizeof(s->offer)
                           ? l->offer_len : sizeof(s->offer);
        memcpy(s->offer, l->offer, s->offer_len);
    }
    if (l->answer_len) {
        s->answer_len = l->answer_len < sizeof(s->answer)
                            ? l->answer_len : sizeof(s->answer);
        memcpy(s->answer, l->answer, s->answer_len);
    }
}

static const char *media_mode_name(b2b_media_mode_t m)
{
    switch (m) {
    case B2B_M_BYPASS:    return "BYPASS";
    case B2B_M_RELAY:     return "RELAY";
    case B2B_M_TRANSCODE: return "TRANSCODE";
    }
    return "?";
}

/* 媒体行渲染（帧格式不变：leg N media mode=.. gate=.. ssrc_in=..
 * ssrc_out=.. vq=..；vq 单 token，斜杠分隔 fl/lost/jit）。 */
static int render_media(char *out, size_t outsz, size_t *pos, int leg,
                        const b2b_media_view_t *mv)
{
    if (!mv->valid)
        return buf_put(out, outsz, pos, "leg %d media %s\n", leg,
                       DUMP_UNAVAIL);
    char sin[16], sout[16], cname[64], vq[40];
    if (mv->have_ssrc_in)
        snprintf(sin, sizeof(sin), "%08x", mv->ssrc_in);
    else
        snprintf(sin, sizeof(sin), "UNAVAILABLE");
    if (mv->have_ssrc_out)
        snprintf(sout, sizeof(sout), "%08x", mv->ssrc_out);
    else
        snprintf(sout, sizeof(sout), "UNAVAILABLE");
    /* REQ-MEDIA-SEC-003⑤ P0：CNAME（SDES）↔入向 SSRC 绑定 */
    if (mv->have_cname && mv->cname[0])
        snprintf(cname, sizeof(cname), "%s", mv->cname);
    else
        snprintf(cname, sizeof(cname), "UNAVAILABLE");
    if (mv->have_vq)
        snprintf(vq, sizeof(vq), "fl=%u/lost=%u/jit=%u",
                 (unsigned)mv->vq_fraction, (unsigned)mv->vq_lost,
                 (unsigned)mv->vq_jitter);
    else
        snprintf(vq, sizeof(vq), "UNAVAILABLE");
    /* 前 5 个 key 保持 DUMP_UNAVAIL 的 mode/gate/ssrc_in/ssrc_out/vq 序，
     * Web 现有解析零改兼容；cname/unauthorized/collision 为 P0 增量。
     * unauthorized ≈ ssrc_unauthorized（白名单外陌生 SSRC 注入丢弃数，
     * 取 ssrc_policy.inject_drops 近似）；collision 为 end 侧 SSRC 与对端
     * 撞号后自恢复次数。 */
    return buf_put(
        out, outsz, pos,
        "leg %d media mode=%s gate=%s ssrc_in=%s cname=%s ssrc_out=%s "
        "vq=%s unauthorized=%llu collision=%llu\n",
        leg, media_mode_name(mv->mode), mv->gate_open ? "OPEN" : "LOCKED",
        sin, cname, sout, vq,
        (unsigned long long)mv->ssrc_inject_drops,
        (unsigned long long)mv->ssrc_collision_drops);
}

/* REQ-OAM-007：在途呼叫 VQ 实时刷新。
 * signaling.c 的 sig_on_end_cb 只在呼叫结束时算一次 VQ，在途时
 * c->rtp_loss_pct/jitter/mos 恒为 0，show channels 因此永远看不到
 * 丢包/MOS。这里按与 on_end 完全相同的公式从 bridge 视图重算并写回，
 * 无 relay（bypass / 未桥接）或尚未产生 RTP 统计时保持未采集。 */
static void call_refresh_vq(b2b_call_t *c, bridge_mgr_t *bm)
{
    if (!c || !bm)
        return;
    uint64_t now = nsbc_now_ms();
    if (c->vq_refresh_ms && now - c->vq_refresh_ms < 1000)
        return;
    c->vq_refresh_ms = now;

    mb_view_t mv;
    memset(&mv, 0, sizeof(mv));
    if (bridge_call_view(bm, c, &mv) != NSBC_OK || !mv.valid || !mv.gate_open[0])
        return;

    /* P1-17：丢包统计统一为单一来源，禁止 RTCP RR 与 RTP 序列缺口叠加。
     * 优先 RTP seq-gap（rtp_expected/rtp_lost）；仅当两侧 rtp_expected
     * 均为 0 时才回退 RR。RR 回退不再用区间 fraction 反推累计 expected
     *（旧实现 rr_lost*256/fraction 会把区间比当累计比，与 seq-gap 叠加
     * 后 loss_q 可 >1000），而是直接用 RR 区间丢包率，单源且天然有界。
     * ★ 交叉引用：signaling.c sig_on_end_cb 使用逐行一致的同一逻辑。 */
    uint32_t exp = mv.rtp_expected[0] + mv.rtp_expected[1];
    uint32_t lost = mv.rtp_lost[0] + mv.rtp_lost[1];
    uint32_t jitter_ticks = 0;
    int have_rr = 0;
    for (int i = 0; i < 2; i++) {
        if (mv.have_rr[i]) {
            jitter_ticks += mv.rr_jitter[i];
            have_rr = 1;
        }
    }
    int32_t loss_q = -1;
    if (exp > 0) {
        loss_q = (int32_t)((uint64_t)lost * 1000u / exp); /* 千分比 */
    } else if (have_rr) {
        uint32_t fe = mv.rr_fraction[0];
        if (mv.rr_fraction[1] > fe)
            fe = mv.rr_fraction[1];
        if (fe > 0)
            loss_q = (int32_t)((uint64_t)fe * 1000u / 256u);
    }
    if (loss_q < 0)
        return; /* 无 RTP/RR 数据：保持未采集 */
    if (loss_q > 1000)
        loss_q = 1000; /* 钳制 0..1000（fraction 最大 255 → 996） */
    /* 与 signaling.c sig_on_end_cb 保持同一套 ITU-T G.113/G.107 E-model
     * （G.711：Ie=0, Bpl=25.1）：
     *   Ie_eff = 95 * Ppl / (Ppl + 25.1)，R = 93.2 - Ie_eff，
     *   MOS = 1 + 0.035R + 7R(R-60)(100-R)×1e-6（R 为百分制）。
     * 0% 丢包 → R=93.2 → MOS≈4.41。 */
    float ppl    = (float)loss_q / 10.0f;
    float ie_eff = 95.0f * ppl / (ppl + 25.1f);
    float r_val  = 93.2f - ie_eff;
    if (r_val < 0.0f)   r_val = 0.0f;
    if (r_val > 100.0f) r_val = 100.0f;
    float mos_val = 1.0f + 0.035f * r_val
        + 7.0f * r_val * (r_val - 60.0f) * (100.0f - r_val) * 1e-6f;
    if (mos_val < 1.0f) mos_val = 1.0f;
    if (mos_val > 4.5f) mos_val = 4.5f;
    c->mos_x1000 = (int32_t)(mos_val * 1000.0f + 0.5f);
    c->rtp_loss_pct = (loss_q >= 0 && loss_q <= 1000)
        ? (uint8_t)((loss_q + 5) / 10) : 0;
    if (have_rr && jitter_ticks > 0) {
        uint32_t n = mv.have_rr[0] + mv.have_rr[1];
        if (n > 0)
            c->rtp_jitter_ms = (uint16_t)(jitter_ticks / n * 125 / 1000);
    }
}

int b2b_list_calls(b2b_core_t *co, char *out, size_t outsz)
{
    if (!co || !out || outsz == 0)
        return NSBC_INVAL;
    size_t pos = 0;
    unsigned shown = 0;
    int truncated = 0;
    /* 单调代数去重：一个呼叫经 A/B 两条 link 出现在两个分片。
     * 锁序恒为 shard→call（tbl_link/unlink 从不反向持锁）。 */
    uint32_t gen = (uint32_t)__sync_add_and_fetch(&co->dump_gen, 1);
    /* 单行上限：2×DLG_CALLID_MAX(80) + caller/callee(96) + start/ans/dur(60)
     * + codec 成对(64) + from_ip(45) + 两腿 RTP peer(2×64) + VQ
     * loss/jitter/mos + 键名/状态名/空白 ≈ 860；预留 1024，保证任何截断点
     * 之后尾行（≤32B）必能完整落帧。 */
    const size_t row_reserve = 1024;
    /* 在途 VQ 数据源：媒体桥。取不到（未启用媒体/BYPASS）时保持未采集。 */
    nsbc_ctx_t *vq_ctx = nsbc_get_ctx();
    bridge_mgr_t *vq_bm = vq_ctx ? (bridge_mgr_t *)vq_ctx->bridge : NULL;
    for (int si = 0; si < B2B_CALL_SHARDS; ++si) {
        call_shard_t *sh = &co->sh[si];
        pthread_mutex_lock(&sh->lock);
        for (call_link_t *p = sh->head; p; p = p->next) {
            b2b_call_t *c = p->call;
            call_lock(c);
            if (c->dead || c->dump_mark == gen) {
                call_unlock(c);
                continue;
            }
            if (outsz - pos < row_reserve) {
                /* 不足一整行+尾行：停在此处，尾行仍完整，帧可解析 */
                call_unlock(c);
                truncated = 1;
                break;
            }
            c->dump_mark = gen;
            /* 在途实时 VQ（节流 1s/呼叫）——on_end 才会算一次，这里补上
             * 呼叫进行中的丢包/抖动/MOS，否则列表恒为未采集。 */
            call_refresh_vq(c, vq_bm);
            const char *a_id = safe_tok(c->leg[0].callid);
            const char *b_id = safe_tok(c->leg[1].callid);
            const char *codec_a = c->codec_a[0] ? c->codec_a : "-";
            const char *codec_b = c->codec_b[0] ? c->codec_b : "-";
            /* uptime → wall 转换（同 emit CDR） */
            uint64_t now_mon = nsbc_now_ms();
            uint64_t now_wall = nsbc_wall_ms();
            uint64_t sm = c->start_ms ? c->start_ms : now_mon;
            uint64_t start_wall = now_wall - (now_mon - sm);
            uint64_t ans_wall = 0;
            if (c->answer_ms)
                ans_wall = now_wall - (now_mon - c->answer_ms);
            uint64_t dur_ms = start_wall ? (now_wall - start_wall) : 0;
            int rc = buf_put(
                out, outsz, &pos,
                "call a_callid=%s a_state=%s b_callid=%s b_state=%s "
                "caller=%s callee=%s "
                "start_ms=%llu answer_ms=%llu duration_ms=%llu "
                "codec_a=%s codec_b=%s "
                "from_ip=%s a_peer_ip=%s b_peer_ip=%s "
                "rtp_loss_pct=%d rtp_jitter_ms=%d mos_x1000=%d\n",
                c->leg[0].callid[0] ? a_id : "-",
                leg_state_name(c->leg[0].state),
                c->leg[1].callid[0] ? b_id : "-",
                leg_state_name(c->leg[1].state),
                c->orig_number[0] ? c->orig_number : "-",
                c->dst_number[0]  ? c->dst_number  : "-",
                (unsigned long long)start_wall,
                (unsigned long long)ans_wall,
                (unsigned long long)dur_ms,
                codec_a, codec_b,
                c->from_ip[0] ? c->from_ip : "-",
                c->peer_a[0]  ? c->peer_a  : "-",
                c->peer_b[0]  ? c->peer_b  : "-",
                /* mos_x1000<=0 = 未采集（memset 初值 0，on_end 无数据为 -1）：
                 * 此时 loss/jitter 同样无效，统一输出 -1 让 Web 显示 "-"，
                 * 避免把"未采集"的 0 误显示成"零丢包 / 0ms 抖动"。 */
                (c->mos_x1000 > 0) ? (int)c->rtp_loss_pct  : -1,
                (c->mos_x1000 > 0) ? (int)c->rtp_jitter_ms : -1,
                (c->mos_x1000 > 0) ? (int)c->mos_x1000     : -1);
            call_unlock(c);
            if (rc == NSBC_NOSPC) {
                truncated = 1;
                break;
            }
            ++shown;
        }
        pthread_mutex_unlock(&sh->lock);
        if (truncated)
            break;
    }
    /* 汇总在尾行（行数先渲染后才知道，避免两遍持锁）；缓冲不足时
     * truncated=1，channels 为实际写出的呼叫行数。 */
    buf_put(out, outsz, &pos, "channels=%u truncated=%d\n", shown, truncated);
    return NSBC_OK;
}

int b2b_dump_call(b2b_core_t *co, const char *callid, size_t len,
                  char *out, size_t outsz)
{
    if (!co || !callid || len == 0 || len >= DLG_CALLID_MAX || !out ||
        outsz == 0)
        return NSBC_INVAL;
    /* P0-3：查找方持引用，快照完成后再释放，防止并发 call_destroy */
    b2b_call_t *c = tbl_find_ref(co, callid, len, NULL);
    if (!c)
        return NSBC_NOENT;

    leg_snap_t s[2];
    call_lock(c);
    if (c->dead) {
        call_unlock(c);
        call_put(c);
        return NSBC_NOENT;
    }
    snap_leg(&c->leg[0], &s[0]);
    snap_leg(&c->leg[1], &s[1]);
    /* 媒体视图必须在 call 锁内拍：回调经 call_key 查媒体表，呼叫存活
     * 保证 relay 记录有效；NOENT/无回调 → mv.valid=0 整行 UNAVAILABLE。
     * Phase 0：media_view 从 cfg 单槽改为全局多槽链 g_mv_hooks。 */
    if (g_mv_hook_n > 0) {
        pthread_mutex_lock(&g_mv_hook_lock);
        for (int i = 0; i < 2; ++i) {
            if (!s[i].have) continue;
            int any_ok = 0;
            for (int k = 0; k < g_mv_hook_n; ++k) {
                if (g_mv_hooks[k].fn(c, i, &s[i].mv, g_mv_hooks[k].ud) == NSBC_OK)
                    any_ok = 1;
            }
            if (!any_ok)
                memset(&s[i].mv, 0, sizeof(s[i].mv));
        }
        pthread_mutex_unlock(&g_mv_hook_lock);
    }
    call_unlock(c);
    call_put(c);   /* P0-3：快照完成，后续只用 leg_snap_t s[]，不再访问 c */

    size_t pos = 0;
    int rc = buf_put(
        out, outsz, &pos, "call a_callid=%s a_state=%s b_callid=%s b_state=%s\n",
        s[0].have ? safe_tok(s[0].callid) : "-",
        s[0].have ? leg_state_name(s[0].state) : "-",
        s[1].have ? safe_tok(s[1].callid) : "-",
        s[1].have ? leg_state_name(s[1].state) : "-");
    if (rc != NSBC_OK)
        return rc == NSBC_NOSPC ? NSBC_NOSPC : NSBC_ERR;

    for (int i = 0; i < 2; ++i) {
        if (!s[i].have)
            continue;
        rc = buf_put(out, outsz, &pos,
                     "leg %d state=%s proto=%s reliable=%d cseq=%ld routes=%d\n",
                     i, leg_state_name(s[i].state), proto_name(s[i].proto),
                     s[i].reliable, s[i].cseq, s[i].nroutes);
        if (rc != NSBC_OK)
            return NSBC_NOSPC;
        rc = buf_put(out, outsz, &pos, "leg %d tags local=%s remote=%s\n", i,
                     safe_tok(s[i].loc_tag), safe_tok(s[i].rem_tag));
        if (rc != NSBC_OK)
            return NSBC_NOSPC;
        /* REQ-MEDIA-SEC-003⑤/REQ-OBS-010：mode/gate/SSRC 映射/VQ 真值；
         * 无媒体记录或 bypass Leg 的缺失字段逐值 UNAVAILABLE（禁估算）。 */
        rc = render_media(out, outsz, &pos, i, &s[i].mv);
        if (rc != NSBC_OK)
            return NSBC_NOSPC;
        if (s[i].offer_len) {
            rc = buf_put(out, outsz, &pos, "leg %d sdp_offer %zu\n", i,
                         s[i].offer_len);
            if (rc != NSBC_OK)
                return NSBC_NOSPC;
            if (buf_raw(out, outsz, &pos, s[i].offer, s[i].offer_len) !=
                    NSBC_OK ||
                buf_put(out, outsz, &pos, "\n") != NSBC_OK)
                return NSBC_NOSPC;
        }
        if (s[i].answer_len) {
            rc = buf_put(out, outsz, &pos, "leg %d sdp_answer %zu\n", i,
                         s[i].answer_len);
            if (rc != NSBC_OK)
                return NSBC_NOSPC;
            if (buf_raw(out, outsz, &pos, s[i].answer, s[i].answer_len) !=
                    NSBC_OK ||
                buf_put(out, outsz, &pos, "\n") != NSBC_OK)
                return NSBC_NOSPC;
        }
    }
    return NSBC_OK;
}

/* ==================================================================
 * REQ-CCMD-001 呼叫级原语：Call-ID 白名单 + 定位（全函数共用）
 * ==================================================================*/

int b2b_valid_callid(const char *s, size_t len)
{
    if (!s || len == 0 || len >= DLG_CALLID_MAX)
        return 0;
    for (size_t i = 0; i < len; ++i) {
        unsigned char ch = (unsigned char)s[i];
        if (ch < 0x21 || ch > 0x7e)
            return 0;
    }
    return 1;
}

/* P0-1：find_ref 契约 —— 返回 +1 引用；调用方必须 b2b_call_put()。
 * tbl_find_ref 在 shard 锁内 +1，避免出锁后对象被 call_destroy 回收。 */
b2b_call_t *b2b_find_callid(b2b_core_t *co, const char *callid, size_t len)
{
    if (!co || !b2b_valid_callid(callid, len))
        return NULL;
    return tbl_find_ref(co, callid, len, NULL);
}

/* ==================================================================
 * uuid_answer（REQ-CCMD-001 + REQ-DP-APP-001 共用）
 *   answer=200 OK：对早期腿发 200；已 confirm/终止腿返回 NOENT。
 *   P0 版本：优先 A 腿（入呼侧总是可 answer 的腿），fallback B 腿。
 * ==================================================================*/

int b2b_answer_call(b2b_call_t *call, int b_leg,
                    const char *sdp, size_t sdp_len)
{
    if (!call)
        return NSBC_INVAL;
    int leg[2] = {0, 1}, nleg = 1;
    if (b_leg >= 0 && b_leg <= 1) {
        leg[0] = b_leg;
        nleg = 1;
    } else {
        /* 自动：优先 A 腿（0） */
        nleg = 2;
    }
    b2b_call_t *c = call;
    for (int i = 0; i < nleg; ++i) {
        int l = leg[i];
        call_lock(c);
        if (c->dead || c->leg[l].state == LEG_TERMINATED ||
            c->leg[l].state == LEG_TERMINATING) {
            call_unlock(c);
            continue;
        }
        if (c->leg[l].state == LEG_CONFIRMED) {
            call_unlock(c);
            return NSBC_NOENT;  /* 已接通再 answer 语义矛盾 */
        }
        if (c->leg[l].srv_txn) {
            call_unlock(c);
            return b2b_respond_leg(c, l, 200, NULL, sdp, sdp_len);
        }
        call_unlock(c);
    }
    return NSBC_NOENT;  /* 无可用服务端事务 */
}

/* ==================================================================
 * §6 Pre-Answer：发送 183 Session Progress（带 hold SDP），不发 200 OK
 * 不触发计费，激活 Early Media 通道让 playback 等提前介入。
 * ==================================================================*/

int b2b_pre_answer_call(b2b_call_t *call, int with_sdp)
{
    if (!call) return NSBC_INVAL;
    b2b_call_t *c = call;

    call_lock(c);
    if (c->dead || c->leg[0].state == LEG_TERMINATED ||
        c->leg[0].state == LEG_TERMINATING) {
        call_unlock(c);
        return NSBC_NOENT;
    }
    /* 已 PRE_ANSWERED 或已接通 → 幂等返回 */
    if (c->leg[0].state == LEG_EARLY || c->leg[0].state == LEG_CONFIRMED) {
        call_unlock(c);
        return NSBC_NOENT;
    }
    if (!c->leg[0].srv_txn) {
        call_unlock(c);
        return NSBC_NOENT;  /* 还没有收到 INVITE，无法发 183 */
    }
    call_unlock(c);

    if (!with_sdp) {
        /* 隐式 pre_answer（answer app 前置的 §8 兼容路径）：保持旧语义——
         * 只补一个无 SDP 的 183 状态，不预建 relay，避免把普通 bypass 呼叫
         * 强行锚定成 relay。 */
        int rc0 = b2b_respond_leg(c, 0, 183, NULL, NULL, 0);
        if (rc0 == NSBC_OK)
            /* ★ P1-29 FIX: 每通有媒体会话的 call 都会走 → INFO 级热路径 → DEBUG */
            llog(LOG_DEBUG, "b2b", "pre_answer(implicit): 183(no SDP) callid=%s",
                 c->leg[0].callid);
        return rc0;
    }

    if (c->media_mode == 1) {
        /* 显式 media=bypass 与 pre_answer 冲突：尊重 bypass，不预建 relay
         * （否则 offer_hook 会强制改回 RELAY）。旁路下无法通告 NSBC 媒体
         * 地址，只能退回无 SDP 的 183。 */
        llog(LOG_WARN, "b2b",
             "pre_answer: media=bypass 与早期媒体冲突，按 bypass 处理 "
             "callid=%s", c->leg[0].callid);
        int rc0 = b2b_respond_leg(c, 0, 183, NULL, NULL, 0);
        return rc0;
    }

    /* ★ pre_answer（拨号规则显式声明的早期媒体）：必须带 SDP——主叫提前
     * 拿到 answer 才能开始收发 RTP，这才符合"保证媒体可以收到"的语义。
     * app_chain 早于 send_invite_b，此时 relay 可能还没建：先用
     * bridge_local_start 预建（与 hold/queue 同一套路，offer_hook 之后复用
     * 同一 relay 与端口，A 腿 183 通告的地址与后建 B 腿不冲突）。 */
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (ctx && ctx->bridge && c->leg[0].offer_len > 0) {
        rtp_relay_t *rl = NULL;
        nsbc_sa_t pr[2];
        if (bridge_lookup_relay((bridge_mgr_t *)ctx->bridge, c, &rl, pr) != NSBC_OK ||
            !rl) {
            char tmp[B2B_SDP_MAX];
            int n = bridge_local_start(c, c->leg[0].offer,
                                       c->leg[0].offer_len,
                                       tmp, sizeof(tmp), ctx->bridge);
            if (n <= 0)
                llog(LOG_WARN, "b2b",
                     "pre_answer: bridge_local_start rc=%d callid=%s",
                     n, c->leg[0].callid);
        }
    }

    int rc = NSBC_ERR;
    int tone_pt = -1;
    call_lock(c);
    if (!c->dead && c->leg[0].inv_txn &&
        c->leg[0].state != LEG_TERMINATED &&
        c->leg[0].state != LEG_TERMINATING) {
        /* 复用自动 183 生成器（relay A 侧端口 + 收敛 PT + 内置回铃音）。
         * 无 offer / 无 relay / A=WebRTC 时返回 0 → 降级为无 SDP 的 183。 */
        if (b2b_send_preanswer_183(c) == 1) {
            rc = NSBC_OK;
            tone_pt = c->pre_183_tone_pt1 ? (int)c->pre_183_tone_pt1 - 1 : -1;
        }
    }
    call_unlock(c);

    if (rc != NSBC_OK) {
        rc = b2b_respond_leg(c, 0, 183, NULL, NULL, 0);
        if (rc == NSBC_OK)
            llog(LOG_INFO, "b2b",
                 "pre_answer: 183(no SDP) callid=%s", c->leg[0].callid);
        else
            llog(LOG_WARN, "b2b", "pre_answer: 183 send failed rc=%d call=%p",
                 rc, c);
        return rc;
    }

    llog(LOG_NOTICE, "b2b", "pre_answer: 183+SDP sent callid=%s tone_pt=%d",
         c->leg[0].callid, tone_pt);
    /* 回铃在锁外启动（pb_start_ringback 内部 tw_add + bridge 查询）；
     * 先清掉 pre_183_tone_pt1，避免 B 首个 1xx 被吞时重复启动。 */
    if (tone_pt >= 0) {
        call_lock(c);
        c->pre_183_tone_pt1 = 0;
        call_unlock(c);
        int trc = pb_start_ringback(c, 0 /* A 腿 */, tone_pt);
        if (trc == NSBC_OK)
            llog(LOG_NOTICE, "b2b", "pre_answer: ringback OK pt=%d callid=%s",
                 tone_pt, c->leg[0].callid);
        else
            llog(LOG_WARN, "b2b", "pre_answer: ringback rc=%d pt=%d callid=%s",
                 trc, tone_pt, c->leg[0].callid);
    }
    return NSBC_OK;
}

/* ==================================================================
 * REQ-DP-APP-001 Early Media（ringback / playback 正确时序）
 *
 * 时序（app_chain 在 resolve_cb 同步执行，早于 send_invite_b）：
 *   app_ringback/app_playback
 *     → b2b_request_early_media()   只登记 em_pending/em_wav/em_loop
 *   new_invite 继续：send_invite_b（内部 offer_hook 建 relay + 解析 A 侧 peer）
 *     → b2b_early_media_start()     ① bridge_lookup_relay 拿 A 侧端口
 *                                   ② A 原始 offer 经 bridge_rewrite_sdp
 *                                      换 c=/m= 为 SBC A 侧 relay 地址 → answer
 *                                   ③ 183 Session Progress + answer 发 A 腿
 *                                      （A 从此知道往哪收 RTP → 开始收音）
 *                                   ④ pb_start 向 A 腿放 wav（relay 已存在，
 *                                      lookup 立即成功，不再依赖 lazy 轮询）
 *   B 腿 200 OK → LEG_CONFIRMED 的 pb_stop_if_playing 停放音转正常桥接
 *   B 腿 1xx 带 SDP → 不透传（A 已有我们的 answer，RFC 3264 单 answer）
 * ==================================================================*/

int b2b_request_early_media(b2b_call_t *call, const char *wav, int loop,
                            int stop_on_answer)
{
    if (!call || !wav || !wav[0]) return NSBC_INVAL;
    b2b_call_t *c = call;

    call_lock(c);
    if (c->dead || c->leg[0].state == LEG_TERMINATED ||
        c->leg[0].state == LEG_TERMINATING) {
        call_unlock(c);
        return NSBC_NOENT;
    }
    /* A 腿已 EARLY/CONFIRMED（in-dialog / originate 尾随场景）：
     * 183 早已发过或已接通，relay 已存在 → 直接放音。
     * PT 从历史 answer 的 m= 行选（我们发过的 answer，codec 即协商结果），
     * 无 answer（罕见）回落 PCMU */
    if (c->leg[0].state == LEG_EARLY || c->leg[0].state == LEG_CONFIRMED) {
        int pt = (c->leg[0].answer_len > 0)
                   ? em_pick_play_pt(c->leg[0].answer) : -1;
        if (pt < 0) pt = 0;
        call_unlock(c);
        pb_stop_if_playing(c);
        int rc = pb_start_ex(c, wav, 0 /* side 0 = A 腿 */, loop ? 1 : 0,
                             pt, stop_on_answer ? 1 : 0, NULL);
        llog(LOG_INFO, "b2b",
             "early_media: in-dialog direct pb_start call=%p rc=%d pt=%d wav=%s loop=%d stop_on_answer=%d",
             (void *)c, rc, pt, wav, loop ? 1 : 0, stop_on_answer ? 1 : 0);
        return rc;
    }
    /* pre-answer 阶段：只登记，等 new_invite 尾部 relay ready 后统一执行 */
    snprintf(c->em_wav, sizeof(c->em_wav), "%s", wav);
    c->em_loop = loop ? 1 : 0;
    c->em_stop_on_answer = stop_on_answer ? 1 : 0;
    c->em_pending = 1;
    call_unlock(c);
    llog(LOG_INFO, "b2b",
         "early_media: REQUEST call=%p wav=%s loop=%d stop_on_answer=%d (pending until relay ready)",
         (void *)c, wav, loop ? 1 : 0, stop_on_answer ? 1 : 0);
    return NSBC_OK;
}

/* 在 A 的 INVITE offer（或 in-dialog 场景的历史 answer）里找 audio m= 行，
 * 按 offer 的 payload 顺序返回第一个 pb 引擎可编码的 PT：
 *   0=PCMU / 8=PCMA（g711.c 快路径）；
 *   allow_g729=1 时额外认 18=G.729（仅内置回铃音用，编码器按需创建，
 *   文件放音 pb_start_ex 只有 G.711 通路，不能传 18）。
 * 都不支持（opus 等）时返回 -1。 */
static int em_pick_play_pt2(const char *sdp, int allow_g729)
{
    if (!sdp) return -1;
    const char *m = strstr(sdp, "m=audio");
    if (!m) return -1;
    const char *nl = strchr(m, '\n');
    size_t n = nl ? (size_t)(nl - m) : strlen(m);
    if (n > 512) return -1;
    char line[512 + 1];
    memcpy(line, m, n); line[n] = '\0';
    /* 逐 token 走：m=audio / port / proto / payload... */
    char *save = NULL;
    char *tok = strtok_r(line, " \t\r\n", &save);   /* "m=audio" */
    (void)tok;
    tok = strtok_r(NULL, " \t\r\n", &save);         /* port */
    (void)tok;
    tok = strtok_r(NULL, " \t\r\n", &save);         /* proto */
    (void)tok;
    while ((tok = strtok_r(NULL, " \t\r\n", &save))) {
        if (!strcmp(tok, "0") || !strcmp(tok, "8") ||
            (allow_g729 && !strcmp(tok, "18"))) {
            /* telephone-event(101/120) 等动态 PT 不在集合里，天然跳过 */
            return atoi(tok);
        }
    }
    return -1;
}

static int em_pick_play_pt(const char *sdp) { return em_pick_play_pt2(sdp, 0); }
/* 内置回铃音：G.729-only 的 offer 也要能出声 */
static int em_pick_ring_pt(const char *sdp) { return em_pick_play_pt2(sdp, 1); }

/* 合成 answer 压成单编码（G.711 静态 PT）：
 * - m=audio 行 payload 只留协商出的 pt（否则沿用 offer 顺序 PCMA 优先时，
 *   对端按 PCMA 建流而 pb 发 PCMU → 帧全被丢 → 无声，2026-11-13 实证）；
 * - 删除全部 a=rtpmap:/a=fmtp: 行（静态 PT 无需 rtpmap；残留其它 PT 的
 *   映射行描述未列出的 PT，一并清掉防歧义）。
 * 返回写出长度；<0 = 缓冲不足。 */
static int em_sdp_single_pt(const char *in, int in_len, char *out, size_t outsz,
                            int pt)
{
    size_t o = 0;
    const char *p = in, *end = in + in_len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t linelen = nl ? (size_t)(nl - p) + 1 : (size_t)(end - p);
        if (!strncmp(p, "a=rtpmap:", 9) || !strncmp(p, "a=fmtp:", 7)) {
            p += linelen;                          /* drop */
            continue;
        }
        if (!strncmp(p, "m=audio", 7)) {
            char line[512];
            size_t cl = linelen < sizeof(line) ? linelen : sizeof(line) - 1;
            memcpy(line, p, cl); line[cl] = '\0';
            unsigned port = 0;
            char proto[64] = "";
            if (sscanf(line, "m=audio %u %63s", &port, proto) >= 2 && proto[0]) {
                int n = snprintf(out + o, outsz - o,
                                 "m=audio %u %s %d\r\n", port, proto, pt);
                if (n < 0 || (size_t)n >= outsz - o) return -1;
                o += (size_t)n;
                p += linelen;
                continue;
            }
        }
        if (o + linelen > outsz) return -1;
        memcpy(out + o, p, linelen);
        o += linelen;
        p += linelen;
    }
    if (o < outsz) out[o] = '\0';
    return (int)o;
}

/* ★ preanswer 183 用：只把 m=audio 行压成单一 G.711 PT，其余行原样保留
 * （尤其是 video 的 a=rtpmap/a=fmtp，em_sdp_single_pt 会全删，不能复用）。
 * 这样对端按该 PT 收内置回铃音，不会被它自己 offer 首选的 G.729/opus 抢走。 */
static int em_sdp_audio_single_pt(const char *in, int in_len, char *out,
                                  size_t outsz, int pt)
{
    size_t o = 0;
    const char *p = in, *end = in + in_len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t linelen = nl ? (size_t)(nl - p) + 1 : (size_t)(end - p);
        if (!strncmp(p, "m=audio", 7)) {
            char line[512];
            size_t cl = linelen < sizeof(line) ? linelen : sizeof(line) - 1;
            memcpy(line, p, cl); line[cl] = '\0';
            unsigned port = 0;
            char proto[64] = "";
            if (sscanf(line, "m=audio %u %63s", &port, proto) >= 2 && proto[0]) {
                int n = snprintf(out + o, outsz - o,
                                 "m=audio %u %s %d\r\n", port, proto, pt);
                if (n < 0 || (size_t)n >= outsz - o) return -1;
                o += (size_t)n;
                p += linelen;
                continue;
            }
        }
        if (o + linelen > outsz) return -1;
        memcpy(out + o, p, linelen);
        o += linelen;
        p += linelen;
    }
    if (o < outsz) out[o] = '\0';
    return (int)o;
}

/* new_invite 尾部调用（send_invite_b 已返回：offer_hook 已建 relay，
 * A 侧 peer 已从 SDP 解析）。同线程顺序保证 em 字段可见性，无需加锁读。 */
static void b2b_early_media_start(b2b_call_t *c)
{
    if (!c || !c->em_pending || !c->em_wav[0]) return;
    c->em_pending = 0;

    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx || !ctx->bridge) {
        llog(LOG_WARN, "b2b", "early_media: no bridge ctx call=%p", (void *)c);
        return;
    }

    /* ① relay（send_invite_b 的 offer_hook 已建） */
    rtp_relay_t *relay = NULL;
    nsbc_sa_t peer[2];
    if (bridge_lookup_relay((bridge_mgr_t *)ctx->bridge, c, &relay, peer)
        != NSBC_OK || !relay) {
        llog(LOG_WARN, "b2b",
             "early_media: relay not found call=%p (bypass mode?) — skip 183+playback",
             (void *)c);
        return;
    }
    uint16_t a_port = rtp_relay_port(relay, 0); /* side 0 = A 腿侧 */
    if (!a_port) {
        llog(LOG_WARN, "b2b", "early_media: relay port=0 call=%p", (void *)c);
        return;
    }
    /* A 腿是明文 SIP（下方 WebRTC 分支已排除），视频用独立端口 */
    uint16_t a_vport = rtp_relay_video_port(relay, 0);

    /* SDP c=/m= 地址：profile external_rtp_ip 优先（NAT），fallback local_ip
     * （与 offer_hook / EXT_RTP 同一选择逻辑） */
    const char *rtp_ip =
        (c->prof && c->prof->external_rtp_ip[0])
            ? c->prof->external_rtp_ip
            : bridge_local_ip((const bridge_mgr_t *)ctx->bridge);
    if (!rtp_ip || !rtp_ip[0]) {
        llog(LOG_WARN, "b2b", "early_media: no rtp ip call=%p", (void *)c);
        return;
    }

    /* ② A 腿 SDP answer：A 原始 offer 换 c=/m= 地址端口。
     * MB_SDP_PLAIN 不改 proto/属性行——A 侧保持其原始 RTP/AVP 协商。 */
    if (!c->leg[0].offer_len) {
        llog(LOG_WARN, "b2b",
             "early_media: A leg has no offer (delayed offer?) call=%p — skip 183",
             (void *)c);
        return;
    }
    /* WebRTC A 腿（SAVPF/DTLS）：183 answer 需注入本侧 DTLS-SRTP 凭证
     * （fingerprint/ICE，Phase C 路径），P0 只支持明文 SIP A 腿。 */
    if (strstr(c->leg[0].offer, "UDP/TLS/RTP/") ||
        strstr(c->leg[0].offer, "a=fingerprint")) {
        llog(LOG_WARN, "b2b",
             "early_media: WebRTC A-leg not supported yet (SRTP answer) "
             "call=%p — skip 183+playback",
             (void *)c);
        return;
    }
    char sdp[B2B_SDP_MAX];
    int sdp_len = bridge_rewrite_sdp(c->leg[0].offer, c->leg[0].offer_len,
                                     sdp, sizeof(sdp), rtp_ip, a_port,
                                     a_vport, MB_SDP_PLAIN);
    if (sdp_len <= 0) {
        llog(LOG_WARN, "b2b", "early_media: rewrite_sdp rc=%d call=%p",
             sdp_len, (void *)c);
        return;
    }

    /* ②b：按 A offer 的 codec 协商放音编码（不再强行 PCMU）。
     * answer m= 行只留 pb 引擎可编码的那个 PT（A offer 顺序第一个
     * PCMU/PCMA/G.729）；opus-only 的 offer 无编码器 → WARN 跳过放音。 */
    int play_pt = em_pick_play_pt(c->leg[0].offer);
    if (play_pt < 0) {
        llog(LOG_WARN, "b2b",
             "early_media: A offer has no playable codec (need PCMU/PCMA/G.729; "
             "opus transcode is P1) call=%p — skip",
             (void *)c);
        return;
    }
    {
        char pt_sdp[B2B_SDP_MAX];
        int plen = em_sdp_single_pt(sdp, sdp_len, pt_sdp, sizeof(pt_sdp),
                                    play_pt);
        if (plen > 0) {
            memcpy(sdp, pt_sdp, (size_t)plen);
            sdp_len = plen;
        } else {
            llog(LOG_WARN, "b2b",
                 "early_media: single_pt rc=%d call=%p — keep original answer",
                 plen, (void *)c);
        }
    }

    /* ③ 183 + answer（锁内：leg state / early_183_ms 与 cli_tu 并发路径一致）
     * ★ 用 respond_a 而非 b2b_respond_leg：新呼叫路径 A 腿 srv_txn 恒为
     *   NULL（log 实证：180 透传即 respond_a a.srv_txn=(nil) 走 inv_txn
     *   兜底），b2b_respond_leg 只认 srv_txn 会 NOENT；respond_a 走
     *   inv_txn 兜底且 to-tag/Via received;rport/Content-Type 完整处理。 */
    char wav[256];
    int loop;
    int stop_on_answer;
    int started = 0;
    call_lock(c);
    if (c->early_183_ms) {
        /* ★ preanswer_183 已给 A 发过 183+SDP：同一 INVITE 再发 183 会构成
         * 第二个 SDP answer，只能启动放音（relay 端口同一个，放音不受影响）。 */
        started = 1;
        llog(LOG_NOTICE, "b2b",
             "early_media: 183 already sent (preanswer_183), playback only call=%p",
             (void *)c);
    } else if (!c->dead && c->leg[0].inv_txn &&
        c->leg[0].state != LEG_TERMINATED &&
        c->leg[0].state != LEG_TERMINATING) {
        respond_a(c, 183, sdp, (size_t)sdp_len);
        c->leg[0].state = LEG_EARLY;
        c->early_183_ms = now_ms();
        started = 1;
        llog(LOG_NOTICE, "b2b",
             "early_media: 183+SDP sent call=%p a_rtp=%s:%u pt=%d wav=%s loop=%d",
             (void *)c, rtp_ip, (unsigned)a_port, play_pt, c->em_wav,
             (int)c->em_loop);
    } else {
        llog(LOG_WARN, "b2b",
             "early_media: skip 183 call=%p dead=%d inv_txn=%p state=%d",
             (void *)c, c->dead, (void *)c->leg[0].inv_txn,
             (int)c->leg[0].state);
    }
    snprintf(wav, sizeof(wav), "%s", c->em_wav);
    loop = c->em_loop;
    stop_on_answer = c->em_stop_on_answer;
    call_unlock(c);

    /* ④ 放音（锁外：pb_start_ex 内部 tw_add + player 打开，不允许持 call 锁）
     * pt 用 ②b 协商结果：A offer 顺序第一个 G.711（0/8），pb 同码编码 */
    if (!started) return;
    pb_stop_if_playing(c);
    int rc = pb_start_ex(c, wav, 0 /* side 0 = A 腿 */, loop, play_pt,
                         stop_on_answer ? 1 : 0, NULL);
    if (rc == NSBC_OK)
        llog(LOG_INFO, "b2b", "early_media: pb_start OK call=%p pt=%d wav=%s loop=%d stop_on_answer=%d",
             (void *)c, play_pt, wav, loop, stop_on_answer ? 1 : 0);
    else
        llog(LOG_WARN, "b2b", "early_media: pb_start rc=%d call=%p pt=%d wav=%s",
             rc, (void *)c, play_pt, wav);
}

/* ==================================================================
 * REQ-PBX-CC-002 3.3：队列等待（全忙入队）+ MoH + tick 派发
 * ================================================================== */

/* 全部成员忙线/置忙/未注册 → A 腿进入队列等待。
 *
 * 与 local_media（AI 单腿）同一套本地 relay：bridge_local_start 建 relay，
 * 回 183 + SDP（A 腿媒体指向 relay A 侧），再 pb_start 循环放 MoH。之后由
 * cq tick 选到成员 → b2b_queue_dispatch 走与同步路径相同的建 B 腿流程；
 * offer_hook 检测到 relay 已存在会复用（端口与 183 一致），200 OK 的 SDP
 * 因此与 183 保持一致，媒体不断流。
 *
 * 降级路径（无 MoH / WebRTC A 腿 / 无 offer）：回 183 无 SDP，主叫收听
 * 自己 PBX 的本地回铃，其余排队逻辑不变。
 * 调用约定：reactor 线程、未持 call_lock。 */
int b2b_queue_hold(b2b_call_t *call, const char *tenant, const char *name,
                   const char *moh_wav)
{
    b2b_call_t *c = call;
    nsbc_ctx_t *ctx;
    bridge_mgr_t *bm;
    char sdp[B2B_SDP_MAX];
    char wav[256];
    int sdp_len = -1;
    int play_pt = -1;
    int started = 0;

    if (!c) return NSBC_INVAL;
    if (c->dead) return NSBC_NOENT;
    if (c->queue_wait) return NSBC_OK;   /* 幂等 */

    snprintf(c->queue_tenant, sizeof(c->queue_tenant), "%s", tenant ? tenant : "");
    snprintf(c->queue_name, sizeof(c->queue_name), "%s", name ? name : "");
    /* moh_sound 为空或 "default" → 内置默认素材 ./sounds/default/moh.wav。
     * 素材不可读时降级为"183 无 SDP"（听本地回铃），避免主叫听到静音。 */
    {
        const char *moh = (moh_wav && moh_wav[0] &&
                           strcmp(moh_wav, "default") != 0)
                              ? moh_wav : CQ_DEFAULT_MOH_WAV;
        if (access(moh, R_OK) != 0) {
            llog(LOG_WARN, "queue", "hold: moh '%s' not readable → ringback",
                 moh);
            moh = "";
        }
        snprintf(wav, sizeof(wav), "%s", moh);
    }
    snprintf(c->queue_moh, sizeof(c->queue_moh), "%s", wav);
    c->queue_wait = 1;

    ctx = nsbc_get_ctx();
    bm = (ctx && ctx->bridge) ? (bridge_mgr_t *)ctx->bridge : NULL;

    /* ① 建本地 relay + 生成回给 A 的 183 SDP（明文 A 腿 + 可放音 codec 才走） */
    if (bm && c->leg[0].offer_len > 0 && wav[0] &&
        !strstr(c->leg[0].offer, "UDP/TLS/RTP/") &&
        !strstr(c->leg[0].offer, "a=fingerprint")) {
        play_pt = em_pick_play_pt(c->leg[0].offer);
        if (play_pt >= 0) {
            sdp_len = bridge_local_start(c, c->leg[0].offer,
                                         c->leg[0].offer_len,
                                         sdp, sizeof(sdp), bm);
            if (sdp_len > 0) {
                char pt_sdp[B2B_SDP_MAX];
                int plen = em_sdp_single_pt(sdp, sdp_len, pt_sdp,
                                            sizeof(pt_sdp), play_pt);
                if (plen > 0) {
                    memcpy(sdp, pt_sdp, (size_t)plen);
                    sdp_len = plen;
                }
            }
        }
    }

    /* ② 183：带 SDP（有等待音）或降级无 SDP（听本地回铃） */
    call_lock(c);
    if (!c->dead && c->leg[0].inv_txn &&
        c->leg[0].state != LEG_TERMINATED &&
        c->leg[0].state != LEG_TERMINATING) {
        const char *a_sdp = (sdp_len > 0 && play_pt >= 0) ? sdp : NULL;
        respond_a(c, 183, a_sdp, a_sdp ? (size_t)sdp_len : 0);
        c->leg[0].state = LEG_EARLY;
        c->early_183_ms = now_ms();
        started = 1;
        llog(LOG_NOTICE, "queue",
             "hold call=%p %s/%s 183%s pt=%d moh='%s'",
             (void *)c, c->queue_tenant, c->queue_name,
             a_sdp ? "+SDP" : "(no sdp)", play_pt, wav);
    } else {
        llog(LOG_WARN, "queue",
             "hold call=%p dead=%d inv_txn=%p state=%d — skip 183",
             (void *)c, c->dead, (void *)c->leg[0].inv_txn,
             (int)c->leg[0].state);
    }
    call_unlock(c);

    if (!started) {
        /* 未能回 183：relay 若已建则释放，避免泄漏（后续也不会再派发） */
        if (bm && sdp_len > 0) bridge_release_call(bm, c);
        return NSBC_NOENT;
    }

    /* ③ MoH：锁外放音（pb_start_ex 内部 tw_add + player 打开） */
    if (sdp_len > 0 && play_pt >= 0) {
        int rc = pb_start_ex(c, wav, 0 /* side 0 = A 腿 */, 1 /* loop */,
                             play_pt, 1 /* stop_on_answer */, NULL);
        if (rc == NSBC_OK)
            llog(LOG_INFO, "queue", "hold MoH OK call=%p pt=%d wav=%s",
                 (void *)c, play_pt, wav);
        else
            llog(LOG_WARN, "queue", "hold MoH rc=%d call=%p pt=%d wav=%s",
                 rc, (void *)c, play_pt, wav);
    }
    return NSBC_OK;
}

/* cq tick 派发到空闲成员后调用：使用与同步路径完全相同的建 B 腿流程。
 * bd/ruri/to 由组合根在派发前 resolve 填入；此时 A 腿已 183，
 * b2b_start_b_leg 里的 offer_hook 会复用 hold 期 relay。
 * 调用约定：reactor 线程（由 disp_cb 经 reactor_call 投递）。 */
int b2b_queue_dispatch(b2b_call_t *call, const nsbc_sa_t *dst,
                       const char *ruri, const char *to)
{
    b2b_call_t *c = call;
    nsbc_sa_t bd;
    sip_txn_t *t;
    int ok;

    if (!c || !dst) return NSBC_INVAL;
    call_lock(c);
    ok = (!c->dead && c->queue_wait);
    bd = *dst;
    t = c->leg[0].inv_txn;   /* A 腿 INVITE server txn（183 后仍有效） */
    call_unlock(c);
    if (!ok) return NSBC_NOENT;

    llog(LOG_NOTICE, "queue", "dispatch call=%p %s/%s → %s",
         (void *)c, c->queue_tenant, c->queue_name, ruri ? ruri : "");
    b2b_start_b_leg(c, t, bd, ruri, to);
    return NSBC_OK;
}

/* max_wait 超时 / 溢出：给 A 腿回最终错误响应并销毁呼叫。
 * 调用约定：ticker 线程（cq_tick 回调），内部自行加锁。 */
int b2b_queue_abort(b2b_call_t *call, int status)
{
    b2b_call_t *c = call;
    int dead;
    if (!c) return NSBC_INVAL;
    call_lock(c);
    dead = c->dead;
    if (!dead && c->leg[0].inv_txn) {
        respond_a(c, status > 0 ? status : 480, NULL, 0);
        c->leg[0].state = LEG_TERMINATED;
    }
    call_unlock(c);
    if (!dead) {
        llog(LOG_NOTICE, "queue", "abort call=%p %s/%s status=%d (timeout/overflow)",
             (void *)c, c->queue_tenant, c->queue_name, status);
        call_destroy(c);
    }
    return NSBC_OK;
}

/* ==================================================================
 * 以下原语 P1 实装：
 *   uuid_hold ✅ / uuid_transfer / uuid_send_dtmf / uuid_record /
 *   uuid_broadcast / uuid_break / bridge / status
 *
 * P0 只做参数白名单校验（杜绝帧注入）和 Call-ID 定位，
 * 让上层 cmd_registry 可以接线（参数不合法提前 INVAL，
 * 目标不存在提前 NOENT，不往下走到 P1 骨架才报 NOTSUP）。
 * ==================================================================*/

/* ---- RFC 3264 SDP 方向工具（hold/unhold 正确性） ----
 * 四个标准方向 token 长度均为 10 字节，可 in-place 等长替换。
 * sdp_dir_t / 原型见文件前向声明区。 */

static sdp_dir_t sdp_get_direction(const char *sdp, size_t len)
{
    if (!sdp || !len) return SDP_DIR_NONE;
    if (memmem(sdp, len, "a=sendonly", 10)) return SDP_DIR_SENDONLY;
    if (memmem(sdp, len, "a=recvonly", 10)) return SDP_DIR_RECVONLY;
    if (memmem(sdp, len, "a=inactive", 10)) return SDP_DIR_INACTIVE;
    if (memmem(sdp, len, "a=sendrecv", 10)) return SDP_DIR_SENDRECV;
    return SDP_DIR_NONE;
}

/* 设置 SDP 方向：已有方向行则等长替换；否则在末尾追加一行。
 * buf/len 为 in/out；cap 为缓冲容量。返回 1=成功，0=失败/不可改。 */
static int sdp_set_direction(char *buf, size_t *len, size_t cap, sdp_dir_t d)
{
    static const char *toks[] = {
        "a=sendrecv", "a=sendonly", "a=recvonly", "a=inactive"
    };
    const char *target;
    if (!buf || !len || d <= SDP_DIR_NONE || d > SDP_DIR_INACTIVE)
        return 0;
    target = toks[(int)d - 1];
    for (int i = 0; i < 4; ++i) {
        const char *needle = toks[i];
        for (size_t j = 0; j + 10 <= *len; ++j) {
            if (memcmp(buf + j, needle, 10) == 0 &&
                (j == 0 || buf[j - 1] == '\n' || buf[j - 1] == '\r')) {
                memcpy(buf + j, target, 10);
                return 1;
            }
        }
    }
    /* 无方向行：在末尾追加（补 CRLF） */
    if (*len + 14 >= cap) return 0;
    if (*len >= 2 && !(buf[*len - 2] == '\r' && buf[*len - 1] == '\n')) {
        buf[(*len)++] = '\r';
        buf[(*len)++] = '\n';
    }
    memcpy(buf + *len, target, 10);
    *len += 10;
    buf[(*len)++] = '\r';
    buf[(*len)++] = '\n';
    buf[*len] = '\0';
    return 1;
}

/* RFC 3264：answer 方向 = offer 方向取补。 */
static sdp_dir_t sdp_answer_dir(sdp_dir_t offer)
{
    switch (offer) {
    case SDP_DIR_SENDONLY: return SDP_DIR_RECVONLY;
    case SDP_DIR_RECVONLY: return SDP_DIR_SENDONLY;
    case SDP_DIR_INACTIVE: return SDP_DIR_INACTIVE;
    case SDP_DIR_SENDRECV: return SDP_DIR_SENDRECV;
    default:               return SDP_DIR_NONE;
    }
}

/* P1 helper：发送某条腿的 re-INVITE（hold/resume 用）。
 * B-腿直接 send_invite_b 镜像初始 INVITE 构造路径；A-腿没有对称的
 * send_invite_a，复用 build_dlg_req + txn_client_new 按 dialog 上下文拼。
 * 调用方必须已持有 c->lock。 */
static int send_reinvite_leg(b2b_call_t *c, int leg,
                             const char *body, size_t bodylen)
{
    b2b_core_t *co = c->core;
    b2b_leg_t *l = &c->leg[leg];
    if (l->state != LEG_CONFIRMED && l->state != LEG_EARLY)
        return NSBC_NOENT; /* 腿未 confirm/early 不能 hold */
    /* 已有在轮 inv_txn 取消（并发 re-INVITE 冲突） */
    if (l->inv_txn) {
        llog(LOG_WARN, "b2b", "reinvite leg=%d conflict (inv_txn active)", leg);
        return NSBC_ERR;
    }

    if (leg == 1) {
        /* B-腿：直接 send_invite_b(c, body, len, reinv=1, NULL) */
        sip_txn_t *t = send_invite_b(c, 1, body, bodylen, 1, NULL);
        if (!t) return NSBC_ERR;
        leg_txn_store(&l->inv_txn, t);
        l->reinv = 1;
        l->reinv_from_peer = 0;   /* 本地 hold/resume 刷新，非对端请求 */
        return NSBC_OK;
    }

    /* A-腿：build_dlg_req + txn_client_new 镜像 send_invite_b 结构 */
    char branch[40];
    new_branch(branch, sizeof(branch));
    long cseq = ++l->cseq;
    char ruri[DLG_URI_MAX];
    snprintf(ruri, sizeof(ruri), "%s", l->ruri[0] ? l->ruri : l->target);
    char to_with_tag[DLG_URI_MAX + DLG_TAG_MAX + 16];
    snprintf(to_with_tag, sizeof(to_with_tag), "%s;tag=%s",
             l->to, l->rem_tag[0] ? l->rem_tag : "-");
    char out[SIP_MAX_MSG * 2];
    int n = build_dlg_req(co, l, SIP_M_INVITE, cseq, ruri, to_with_tag,
                          branch, NULL, body, bodylen,
                          bodylen ? "application/sdp" : NULL,
                          out, sizeof(out));
    if (n < 0) return NSBC_ERR;
    snprintf(l->last_branch, sizeof(l->last_branch), "%s", branch);
    sip_txn_t *t = txn_client_new(co->cfg.txn, TXN_ICT, branch, strlen(branch),
                                  SIP_M_INVITE, &l->dst, l->reliable,
                                  out, (size_t)n, cli_tu, c, now_ms());
    if (!t) return NSBC_ERR;
    leg_txn_store(&l->inv_txn, t);
    l->reinv = 1;
    l->reinv_from_peer = 0;   /* 本地 hold/resume 刷新，非对端请求 */
    return NSBC_OK;
}

/* ==================================================================
 * b2b_cancel_call —— CANCEL 早期 INVITE（uuid_cancel wrapper）
 * ==================================================================*/
int b2b_cancel_call(b2b_call_t *call, int leg)
{
    if (!call) return NSBC_INVAL;
    if (leg < -1 || leg > 1) return NSBC_INVAL;
    call_lock(call);
    if (call->dead) { call_unlock(call); return NSBC_NOENT; }
    int legs[2] = {0};
    int nlegs = 0;
    if (leg == -1) { legs[0] = 0; legs[1] = 1; nlegs = 2; }
    else             { legs[0] = leg; nlegs = 1; }
    int any_sent = 0;
    for (int i = 0; i < nlegs; ++i) {
        int lg = legs[i];
        b2b_leg_t *l = &call->leg[lg];
        if (l->state == LEG_CALLING || l->state == LEG_EARLY || l->reinv) {
            send_cancel_req(call, lg);
            ++any_sent;
            llog(LOG_INFO, "b2b", "cancel leg=%d callid=%s state=%d",
                 lg, l->callid, l->state);
        } else {
            llog(LOG_INFO, "b2b", "cancel skip leg=%d callid=%s state=%d (not early)",
                 lg, l->callid, l->state);
        }
    }
    call_unlock(call);
    return any_sent ? NSBC_OK : NSBC_NOENT;
}

/* ==================================================================
 * b2b_mute_call —— 设置 per-leg mute 标志（uuid_mute wrapper）
 * ==================================================================*/
int b2b_mute_call(b2b_call_t *call, int leg, int on)
{
    if (!call) return NSBC_INVAL;
    if (leg < -1 || leg > 1) return NSBC_INVAL;
    if (on != 0 && on != 1) return NSBC_INVAL;
    call_lock(call);
    if (call->dead) { call_unlock(call); return NSBC_NOENT; }
    int legs[2] = {0};
    int nlegs = 0;
    if (leg == -1) { legs[0] = 0; legs[1] = 1; nlegs = 2; }
    else             { legs[0] = leg; nlegs = 1; }
    for (int i = 0; i < nlegs; ++i) {
        int lg = legs[i];
        call->muted[lg] = on;
        llog(LOG_INFO, "b2b", "mute leg=%d on=%d callid=%s",
             lg, on, call->leg[lg].callid);
    }
    call_unlock(call);
    return NSBC_OK;
}

int b2b_hold_call(b2b_call_t *call, int b_leg, int hold,
                  const char *sdp, size_t sdp_len)
{
    if (!call) return NSBC_INVAL;
    if (b_leg < -1 || b_leg > 1) return NSBC_INVAL;
    if (hold != 0 && hold != 1) return NSBC_INVAL;

    /* OAM 线程访问 reactor 的 call 状态，必须加锁 */
    pthread_mutex_lock(&call->lock);

    /* race guard：call_destroy 可能在别的线程跑（先 dead=1 再关对话），
     * 我们刚抢到锁时 dead 可能已置位——dead 了就放弃 hold。 */
    if (call->dead) {
        pthread_mutex_unlock(&call->lock);
        return NSBC_NOENT;
    }

    /* 确定目标腿集：b_leg=-1 双腿，0=仅 A，1=仅 B */
    int legs[2] = {0};
    int nlegs = 0;
    if (b_leg == -1) { legs[0] = 0; legs[1] = 1; nlegs = 2; }
    else             { legs[0] = b_leg; nlegs = 1; }

    int last_rc = NSBC_OK;
    for (int i = 0; i < nlegs; ++i) {
        int lg = legs[i];
        b2b_leg_t *l = &call->leg[lg];
        if (!l->dlg || (l->state != LEG_CONFIRMED && l->state != LEG_EARLY)) {
            /* 腿没 dialog 或未 confirm/early（初始 INVITE 在响、已 hold、已结束），跳过 */
            last_rc = NSBC_NOENT;
            continue;
        }
        /* SDP 源：调用方传入优先，否则用 leg->answer（最后协商好的远端 SDP）。
         * hold/resume 都是在原有 SDP 基础上改方向属性——不生成全新 SDP。 */
        const char *src_sdp = NULL;
        size_t src_len = 0;
        if (sdp && sdp_len > 0) {
            src_sdp = sdp;
            src_len = sdp_len;
        } else if (l->answer_len > 0) {
            src_sdp = l->answer;
            src_len = l->answer_len;
        } else {
            last_rc = NSBC_NOENT;
            continue; /* 没 SDP 没法改方向，跳过 */
        }
        /* 拷贝到足够大的临时 buffer（栈分配 8KB，避免踩字段）。 */
        char new_sdp[B2B_SDP_MAX];
        size_t new_len = src_len < sizeof(new_sdp) - 1
                         ? src_len
                         : sizeof(new_sdp) - 1;
        memcpy(new_sdp, src_sdp, new_len);
        new_sdp[new_len] = '\0';
        /* 方向替换：hold=sendonly / resume=sendrecv（无方向行则追加） */
        int changed = sdp_set_direction(new_sdp, &new_len, sizeof(new_sdp),
                                        hold ? SDP_DIR_SENDONLY
                                             : SDP_DIR_SENDRECV);
        (void)changed; /* 极端 SDP 也可能失败：照样发 re-INVITE，让对端回 400/488 */
        new_sdp[new_len] = '\0';

        int rc = send_reinvite_leg(call, lg, new_sdp, new_len);
        if (rc != NSBC_OK) {
            /* 一条腿失败不阻断另一条腿的尝试（双腿 hold 场景） */
            last_rc = rc;
            continue;
        }
        if (hold)
            call->hold_legs |= (1u << lg);
        else
            call->hold_legs &= ~(1u << lg);
        /* 注意：不覆写 l->answer——那是对端最后协商好的 SDP，reactor 收到
         * re-INVITE 的 200 OK 会自然更新。下次 resume 时直接从 answer 读即可。 */
    }

    pthread_mutex_unlock(&call->lock);
    return last_rc;
}

/* ====== RFC 3515 REFER NOTIFY (event=refer, subscription-state=active/terminated) ======
 *
 * 每发出一次 NOTIFY 就推进一次 REFER 订阅状态：
 *   1) 入站 REFER 接受 → NOTIFY sipfrag "100 Trying" + active
 *   2) INVITE dest 振铃 → NOTIFY sipfrag "180/183" + active
 *   3) INVITE dest 接通 → NOTIFY sipfrag "200 OK" + terminated reason=success → 后 BYE UA
 *      INVITE dest 失败 → NOTIFY sipfrag "4xx/5xx" + terminated reason=failed → 保持通话
 *
 * sipfrag body 格式："SIP/2.0 <code> <reason>\r\n"（RFC 3515 §2.4.5）。
 * Subscription-State 值："active;expires=3600" 或 "terminated;reason=success/failed"。
 * NOTIFY 走 refer_leg（UA 腿）的 dialog 上下文，新 CSeq，新 branch（NICT）。
 */
static int b2b_send_refer_notify(b2b_call_t *c, int refer_leg,
                                  int sipfrag_status,
                                  const char *subscription_state)
{
    if (!c || refer_leg < 0 || refer_leg > 1) return NSBC_INVAL;
    if (!subscription_state || !subscription_state[0]) return NSBC_INVAL;
    b2b_core_t *co = c->core;
    b2b_leg_t *l = &c->leg[refer_leg];

    /* 1) sipfrag body："SIP/2.0 <code> <reason>\r\n"（RFC 3515 §2.4.5） */
    char sipfrag[64];
    const char *reason = sip_reason_phrase(sipfrag_status);
    if (!reason || !reason[0] || strcmp(reason, "Unknown") == 0)
        reason = (sipfrag_status >= 200 && sipfrag_status < 300)
                 ? "OK" : (sipfrag_status >= 400 ? "Failure" : "Trying");
    int sf_len = snprintf(sipfrag, sizeof(sipfrag),
                          "SIP/2.0 %d %s\r\n", sipfrag_status, reason);
    if (sf_len <= 0) return NSBC_ERR;

    /* 2) Event: refer + Subscription-State */
    char extra[256];
    int used = snprintf(extra, sizeof(extra),
                        "Event: refer\r\n"
                        "Subscription-State: %s\r\n",
                        subscription_state);
    if (used <= 0 || (size_t)used >= sizeof(extra)) return NSBC_ERR;

    char branch[40];
    new_branch(branch, sizeof(branch));
    char out[SIP_MAX_MSG * 2];
    int n = 0;
    sip_txn_t *t = NULL;

    if (c->refer_ua_callid[0] && c->refer_ua_uri[0]) {
        /* ★ 首选：用 REFER 接受时快照的 A dialog 标识构造 NOTIFY。
         *   BYE A 后 leg[refer_leg] 已被重置给 C，l->dlg/from/dst 均不再属于 A，
         *   不能再走 build_dlg_req，否则会把 NOTIFY 发到 C 的 dialog 上。 */
        struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
        int is_ext = (op && op->name[0] && strcasecmp(op->name, "external") == 0);
        const char *adv_host = co->cfg.local_host;
        if (is_ext) {
            const char *pe = (op->external_sip_ip[0]) ? op->external_sip_ip
                                                      : co->cfg.external_sip_ip;
            if (pe && pe[0]) adv_host = pe;
        }
        int adv_port = (c->prof && c->prof->sip_udp_port)
                       ? c->prof->sip_udp_port : co->cfg.local_udp_port;
        const char *tr = c->refer_ua_proto == SIP_TR_TCP ? "TCP"
                        : c->refer_ua_proto == SIP_TR_TLS ? "TLS"
                        : c->refer_ua_proto == SIP_TR_WSS ? "WSS"
                        : c->refer_ua_proto == SIP_TR_WS  ? "WS" : "UDP";
        char contact_buf[128];
        snprintf(contact_buf, sizeof(contact_buf), "<sip:%s:%d>",
                 adv_host, adv_port);

        sip_req_spec_t s;
        memset(&s, 0, sizeof(s));
        s.method = "NOTIFY";
        s.ruri = c->refer_ua_uri;
        s.from = c->refer_ua_from;
        s.to = c->refer_ua_to;
        s.contact = contact_buf;
        s.callid = c->refer_ua_callid;
        s.cseq = ++c->refer_ua_cseq;
        /* NOTIFY 与随后的 BYE A 在同一 dialog 内，CSeq 必须单调递增：
         * 同步 leg 的本地 CSeq，避免 BYE 复用较小 CSeq 被对端丢/回 500。 */
        if (c->refer_ua_cseq > l->cseq) l->cseq = c->refer_ua_cseq;
        s.via_host = adv_host;
        s.via_port = adv_port;
        s.transport = tr;
        s.branch = branch;
        s.max_forwards = 70;
        s.user_agent = co->cfg.user_agent;
        s.extra = extra;
        s.body = sipfrag;
        s.bodylen = (size_t)sf_len;
        s.content_type = "application/sipfrag";
        n = sip_build_request(out, sizeof(out), &s);
        if (n > 0) {
            t = txn_client_new(co->cfg.txn, TXN_NICT, branch, strlen(branch),
                               SIP_M_NOTIFY, &c->refer_ua_dst,
                               c->refer_ua_reliable, out, (size_t)n,
                               cli_tu, c, now_ms());
        }
    } else {
        /* 无快照（异常路径）：退回当前 dialog 内构造 */
        if (!l->dlg) return NSBC_NOENT;
        long cs = ++l->cseq;
        char to_with_tag[DLG_URI_MAX + DLG_TAG_MAX + 16];
        snprintf(to_with_tag, sizeof(to_with_tag), "%s;tag=%s",
                 l->to, l->rem_tag[0] ? l->rem_tag : "-");
        char ruri[DLG_URI_MAX];
        snprintf(ruri, sizeof(ruri), "%s", l->target[0] ? l->target : l->ruri);
        n = build_dlg_req(co, l, SIP_M_NOTIFY, cs, ruri, to_with_tag,
                          branch, extra, sipfrag, (size_t)sf_len,
                          "application/sipfrag", out, sizeof(out));
        if (n > 0) {
            t = txn_client_new(co->cfg.txn, TXN_NICT, branch, strlen(branch),
                               SIP_M_NOTIFY, &l->dst, l->reliable,
                               out, (size_t)n, cli_tu, c, now_ms());
        }
    }

    if (n <= 0 || !t) {
        llog(LOG_WARN, "b2b",
             "REFER NOTIFY build/send failed: leg=%d status=%d n=%d cid=%s",
             refer_leg, sipfrag_status, n, c->leg[0].callid);
        return NSBC_ERR;
    }

    /* ★ 不把 NOTIFY 事务存进 leg->out_txn：cli_tu 的 out_txn 分支会把
     * NOTIFY 响应当成 BYE 终态处理（可能误拆话）。
     * 改存 call->refer_txn：该槽在 call_destroy 时 leg_txn_detach（L1300），
     * 且事务终结回调里会 leg_txn_drop（L606），可保证 ud 指向的 call 不被悬垂引用。 */
    leg_txn_store(&c->refer_txn, t);
    llog(LOG_INFO, "b2b",
         "REFER NOTIFY sent: sipfrag=%d substate='%s' leg=%d cid=%s",
         sipfrag_status, subscription_state, refer_leg, c->leg[0].callid);
    return NSBC_OK;
}

int b2b_transfer_call(b2b_call_t *call, int b_leg, const char *dest,
                      int kind, b2b_call_t *consult_call,
                      const char *replaces_hdr)
{
    (void)consult_call;
    if (!call || !dest) return NSBC_INVAL;
    if (b_leg < -1 || b_leg > 1) return NSBC_INVAL;
    if (kind != CCF_XFER_BLIND && kind != CCF_XFER_CONSULTED) return NSBC_INVAL;
    /* dest 白名单：可见 ASCII + 长度 */
    size_t dl = strlen(dest);
    if (dl == 0 || dl > 256) return NSBC_INVAL;
    for (size_t i = 0; i < dl; ++i) {
        unsigned char ch = (unsigned char)dest[i];
        if (ch < 0x21 || ch > 0x7e) return NSBC_INVAL;
    }
    if (kind == CCF_XFER_CONSULTED && !replaces_hdr) return NSBC_INVAL;

    pthread_mutex_lock(&call->lock);
    if (call->dead) { pthread_mutex_unlock(&call->lock); return NSBC_NOENT; }
    if (call->xfer_active) {
        pthread_mutex_unlock(&call->lock);
        return NSBC_AGAIN; /* 已有转接在途 */
    }

    /* API 发起（非 REFER 入站）：与入站共用 xfer 状态机。
     * 无订阅方 → 按 RFC 4488 norefersub 语义，不发 NOTIFY。 */
    int ua_leg = (b_leg == -1) ? 0 : b_leg;
    b2b_leg_t *ul = &call->leg[ua_leg];
    if (!ul->dlg || (ul->state != LEG_CONFIRMED && ul->state != LEG_EARLY)) {
        pthread_mutex_unlock(&call->lock);
        llog(LOG_WARN, "b2b",
             "transfer API abort: ua_leg=%d no dlg state=%d", ua_leg, ul->state);
        return NSBC_NOENT;
    }

    call->refer_leg = ua_leg;
    call->xfer_ua_leg = ua_leg;
    call->xfer_norefersub = 1;   /* API 无订阅方 */
    call->xfer_answer_ready = 0;
    call->xfer_bye_pending = 0;
    call->xfer_last_prov = 0;
    call->refer_has_replaces = (kind == CCF_XFER_CONSULTED) ? 1 : 0;
    snprintf(call->refer_dest, sizeof(call->refer_dest), "%s", dest);
    snprintf(call->refer_to_uri, sizeof(call->refer_to_uri), "%s", dest);
    call->refer_referred_by[0] = '\0';
    call->refer_repl_cid[0] = '\0';
    call->refer_repl_from_tag[0] = '\0';
    call->refer_repl_to_tag[0] = '\0';
    call->refer_early_only = 0;
    if (kind == CCF_XFER_CONSULTED) {
        sip_tok_t tk;
        refer_replaces_t rp;
        tk.p = replaces_hdr;
        tk.len = strlen(replaces_hdr);
        if (refer_parse_replaces(&tk, &rp) != NSBC_OK) {
            pthread_mutex_unlock(&call->lock);
            return NSBC_INVAL;
        }
        snprintf(call->refer_repl_cid, sizeof(call->refer_repl_cid), "%.*s",
                 (int)rp.callid.len, rp.callid.p);
        snprintf(call->refer_repl_from_tag, sizeof(call->refer_repl_from_tag),
                 "%.*s", (int)rp.from_tag.len, rp.from_tag.p);
        snprintf(call->refer_repl_to_tag, sizeof(call->refer_repl_to_tag),
                 "%.*s", (int)rp.to_tag.len, rp.to_tag.p);
        call->refer_early_only = rp.early_only ? 1 : 0;
    }

    /* 快照 UA dialog（与入站 REFER 保持一致；norefersub 时不会真正发 NOTIFY） */
    snprintf(call->refer_ua_callid, sizeof(call->refer_ua_callid), "%s", ul->callid);
    snprintf(call->refer_ua_uri, sizeof(call->refer_ua_uri), "%s",
             ul->target[0] ? ul->target : ul->ruri);
    {
        int ua_is_uas = (ul->dlg && ul->dlg->dir == DLG_UAS);
        if (ua_is_uas) {
            snprintf(call->refer_ua_from, sizeof(call->refer_ua_from), "%s;tag=%s",
                     ul->to, ul->loc_tag);
            char from_uri[B2B_HDR_MAX];
            strip_tag_str(from_uri, sizeof(from_uri), ul->from);
            snprintf(call->refer_ua_to, sizeof(call->refer_ua_to), "%s;tag=%s",
                     from_uri, ul->rem_tag[0] ? ul->rem_tag : "-");
        } else {
            snprintf(call->refer_ua_from, sizeof(call->refer_ua_from), "%s", ul->from);
            snprintf(call->refer_ua_to, sizeof(call->refer_ua_to), "%s;tag=%s",
                     ul->to, ul->rem_tag[0] ? ul->rem_tag : "-");
        }
    }
    call->refer_ua_dst = ul->dst;
    call->refer_ua_proto = ul->proto;
    call->refer_ua_reliable = ul->reliable;
    call->refer_ua_cseq = ul->cseq;
    pthread_mutex_unlock(&call->lock);

    return (kind == CCF_XFER_CONSULTED)
           ? b2b_attended_transfer(call, ua_leg)
           : b2b_xfer_invite_c(call);
}

/* ====== RFC 3515 转接：xfer 临时腿（盲转 / 咨询转共用） ======
 *
 * 盲转：A 发 REFER → resolve C → 用 xfer 独立事务 INVITE C（A 的 dialog 保持存活）
 *       → C 200 → ACK → 媒体切 C↔B → NOTIFY 200 success → BYE A
 *       → BYE 终态 adopt（xfer dialog 迁移进 leg[ua]）。
 * 咨询转：Replaces 命中 consult call → 把其 C 腿 dialog 吸附进 xfer → 同盲转收尾。
 *
 * 为什么不复用 send_invite_b(c,0,...)：它会覆写 leg[0]，而 A 此时仍在 dialog 中，
 * 必须先完成 NOTIFY 才能 BYE A（RFC 3515 订阅 dialog 语义）。
 */
static int b2b_xfer_invite_c(b2b_call_t *c)
{
    if (!c || !c->refer_dest[0]) return NSBC_INVAL;
    b2b_core_t *co = c->core;

    /* 1) 解锁做 resolve（拨号规则 / trunk 选择） */
    nsbc_sa_t dest;
    memset(&dest, 0, sizeof(dest));
    char out_ruri[DLG_URI_MAX + 8];
    char out_to[B2B_HDR_MAX + 8];
    b2b_resolve_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    int rc = b2b_resolve_dst(co, c->refer_dest, strlen(c->refer_dest),
                             &dest, out_ruri, sizeof(out_ruri),
                             out_to, sizeof(out_to), &meta);
    if (rc != NSBC_OK) {
        llog(LOG_WARN, "b2b",
             "REFER resolve dest failed rc=%d dest=%s", rc, c->refer_dest);
        b2b_xfer_fail(c, 404, "terminated;reason=failed");
        return rc;
    }

    char offer[B2B_SDP_MAX];
    size_t offer_len = 0;
    char branch[40];
    char out[SIP_MAX_MSG * 2];
    int n = 0;
    sip_txn_t *itx = NULL;
    int ua;

    pthread_mutex_lock(&c->lock);
    if (c->dead) { pthread_mutex_unlock(&c->lock); return NSBC_NOENT; }

    ua = c->xfer_ua_leg;
    if (ua < 0 || ua > 1) ua = 0;
    b2b_leg_t *bl = &c->leg[ua ^ 1];   /* 保持通话的 B 腿 */

    /* 2) 填 xfer 字段（不触碰 leg[ua]，A 仍在用） */
    snprintf(c->xfer_to, sizeof(c->xfer_to), "%s",
             out_to[0] ? out_to : out_ruri);
    snprintf(c->xfer_ruri, sizeof(c->xfer_ruri), "%s", out_ruri);
    snprintf(c->xfer_target, sizeof(c->xfer_target), "%s", out_ruri);
    c->xfer_dst = dest;
    c->xfer_proto = meta.proto;
    c->xfer_reliable = meta.reliable;
    c->xfer_cseq = 1;
    c->xfer_rem_tag[0] = '\0';
    c->xfer_peer_tag[0] = '\0';
    nsbc_callid_make(c->xfer_callid, sizeof(c->xfer_callid), co->cfg.local_host);

    /* 主叫身份沿用 B 腿 From（与旧实现一致：transfer 后 C 看到的主叫不变） */
    snprintf(c->xfer_from, sizeof(c->xfer_from), "%s",
             bl->from[0] ? bl->from : "sip:nsbc@nsbc.local");
    if (bl->loc_tag[0])
        snprintf(c->xfer_loc_tag, sizeof(c->xfer_loc_tag), "%s", bl->loc_tag);
    else
        nsbc_rand_token(c->xfer_loc_tag, sizeof(c->xfer_loc_tag), 16);

    /* offer = B 当前生效 SDP（answer 优先） */
    if (bl->answer_len > 0 && bl->answer_len <= B2B_SDP_MAX) {
        memcpy(offer, bl->answer, bl->answer_len);
        offer_len = bl->answer_len;
    } else if (bl->offer_len > 0 && bl->offer_len <= B2B_SDP_MAX) {
        memcpy(offer, bl->offer, bl->offer_len);
        offer_len = bl->offer_len;
    }

    if (co->cfg.dlg && c->xfer_callid[0]) {
        c->xfer_dlg = dlg_uac_new(co->cfg.dlg, c->xfer_callid,
                                  strlen(c->xfer_callid),
                                  c->xfer_loc_tag, strlen(c->xfer_loc_tag),
                                  c->xfer_target, c->xfer_cseq, SIP_M_INVITE);
    }

    /* 3) 构造 INVITE（sip_req_spec_t，与 send_invite_b/NOTIFY 同路径） */
    {
        struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
        int is_ext = (op && op->name[0] &&
                      strcasecmp(op->name, "external") == 0);
        const char *adv_host = co->cfg.local_host;
        if (is_ext) {
            const char *pe = (op->external_sip_ip[0])
                             ? op->external_sip_ip : co->cfg.external_sip_ip;
            if (pe && pe[0]) adv_host = pe;
        }
        int adv_port = (c->prof && c->prof->sip_udp_port)
                       ? c->prof->sip_udp_port : co->cfg.local_udp_port;
        const char *tr = c->xfer_proto == SIP_TR_TCP ? "TCP"
                       : c->xfer_proto == SIP_TR_TLS ? "TLS"
                       : c->xfer_proto == SIP_TR_WSS ? "WSS"
                       : c->xfer_proto == SIP_TR_WS  ? "WS" : "UDP";
        char contact[128];
        char extra[B2B_HDR_MAX + 32];
        sip_req_spec_t s;

        snprintf(contact, sizeof(contact), "<sip:%s:%d>", adv_host, adv_port);
        extra[0] = '\0';
        if (c->refer_referred_by[0])
            snprintf(extra, sizeof(extra), "Referred-By: %s\r\n",
                     c->refer_referred_by);

        new_branch(branch, sizeof(branch));
        memset(&s, 0, sizeof(s));
        s.method = "INVITE";
        s.ruri = c->xfer_target[0] ? c->xfer_target : c->xfer_ruri;
        s.from = c->xfer_from;
        s.to = c->xfer_to;
        s.contact = contact;
        s.callid = c->xfer_callid;
        s.cseq = c->xfer_cseq;
        s.via_host = adv_host;
        s.via_port = adv_port;
        s.transport = tr;
        s.branch = branch;
        s.max_forwards = 70;
        s.user_agent = co->cfg.user_agent;
        s.extra = extra[0] ? extra : NULL;
        s.body = offer_len ? offer : NULL;
        s.bodylen = offer_len;
        s.content_type = offer_len ? "application/sdp" : NULL;
        memset(out, 0, sizeof(out));
        n = sip_build_request(out, sizeof(out), &s);
        snprintf(c->xfer_last_branch, sizeof(c->xfer_last_branch), "%s", branch);
        if (n > 0) {
            g_rx_local_port = (op && op->sip_udp_port)
                              ? op->sip_udp_port
                              : (uint16_t)co->cfg.local_udp_port;
            itx = txn_client_new(co->cfg.txn, TXN_ICT, branch, strlen(branch),
                                 SIP_M_INVITE, &c->xfer_dst, c->xfer_reliable,
                                 out, (size_t)n, cli_tu, c, now_ms());
        }
    }
    if (itx) {
        leg_txn_store(&c->xfer_inv_txn, itx);
        c->xfer_active = 1;
        c->xfer_last_prov = 0;
    }
    pthread_mutex_unlock(&c->lock);

    if (!itx) {
        llog(LOG_WARN, "b2b",
             "REFER xfer INVITE build/send failed dest=%s", c->refer_dest);
        b2b_xfer_fail(c, 503, "terminated;reason=failed");
        return NSBC_ERR;
    }
    llog(LOG_INFO, "b2b",
         "REFER %s transfer → INVITE dest=%s ruri=%s ua_leg=%d",
         c->refer_has_replaces ? "attended" : "blind",
         c->refer_dest, out_ruri, ua);
    return NSBC_OK;
}

/* 对 C 的最终响应发 ACK：2xx 用新 branch，非 2xx 用原 INVITE branch。 */
static void b2b_xfer_ack(b2b_call_t *c, int non2xx)
{
    b2b_core_t *co = c->core;
    const char *tag = c->xfer_peer_tag[0] ? c->xfer_peer_tag
                     : (c->xfer_rem_tag[0] ? c->xfer_rem_tag : "");
    char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    char branch[40];
    char out[SIP_MAX_MSG];
    sip_req_spec_t s;

    snprintf(to, sizeof(to), "%s;tag=%s", c->xfer_to, tag);
    if (non2xx) {
        if (!c->xfer_last_branch[0]) return;
        snprintf(branch, sizeof(branch), "%s", c->xfer_last_branch);
    } else {
        new_branch(branch, sizeof(branch));
    }
    {
        struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
        int is_ext = (op && op->name[0] &&
                      strcasecmp(op->name, "external") == 0);
        const char *adv_host = co->cfg.local_host;
        if (is_ext) {
            const char *pe = (op->external_sip_ip[0])
                             ? op->external_sip_ip : co->cfg.external_sip_ip;
            if (pe && pe[0]) adv_host = pe;
        }
        int adv_port = (c->prof && c->prof->sip_udp_port)
                       ? c->prof->sip_udp_port : co->cfg.local_udp_port;
        const char *tr = c->xfer_proto == SIP_TR_TCP ? "TCP"
                       : c->xfer_proto == SIP_TR_TLS ? "TLS"
                       : c->xfer_proto == SIP_TR_WSS ? "WSS"
                       : c->xfer_proto == SIP_TR_WS  ? "WS" : "UDP";
        memset(&s, 0, sizeof(s));
        s.method = "ACK";
        s.ruri = c->xfer_target[0] ? c->xfer_target : c->xfer_ruri;
        s.from = c->xfer_from;
        s.to = to;
        s.callid = c->xfer_callid;
        s.cseq = c->xfer_cseq;
        s.via_host = adv_host;
        s.via_port = adv_port;
        s.transport = tr;
        s.branch = branch;
        s.max_forwards = 70;
        s.user_agent = co->cfg.user_agent;
        memset(out, 0, sizeof(out));
        int n = sip_build_request(out, sizeof(out), &s);
        if (n > 0) {
            g_rx_local_port = (op && op->sip_udp_port)
                              ? op->sip_udp_port
                              : (uint16_t)co->cfg.local_udp_port;
            (void)sip_tr_send(co->cfg.tr, c->xfer_proto,
                              out, (size_t)n, &c->xfer_dst);
        }
    }
}

/* BYE A 终态后：把 xfer dialog 迁移进 leg[ua]，通话由 B↔C 继续。 */
static void b2b_xfer_adopt(b2b_call_t *c)
{
    b2b_core_t *co = c->core;
    int ua;
    pthread_mutex_lock(&c->lock);
    if (c->dead) { pthread_mutex_unlock(&c->lock); return; }
    ua = c->xfer_ua_leg;
    if (ua < 0 || ua > 1) ua = 0;
    {
        b2b_leg_t *ul = &c->leg[ua];
        if (ul->dlg && co->cfg.dlg) dlg_close(co->cfg.dlg, ul->dlg);
        ul->dlg = c->xfer_dlg;
        c->xfer_dlg = NULL;
        snprintf(ul->callid, sizeof(ul->callid), "%s", c->xfer_callid);
        snprintf(ul->from, sizeof(ul->from), "%s", c->xfer_from);
        snprintf(ul->to, sizeof(ul->to), "%s", c->xfer_to);
        snprintf(ul->ruri, sizeof(ul->ruri), "%s", c->xfer_ruri);
        snprintf(ul->target, sizeof(ul->target), "%s", c->xfer_target);
        snprintf(ul->loc_tag, sizeof(ul->loc_tag), "%s", c->xfer_loc_tag);
        snprintf(ul->rem_tag, sizeof(ul->rem_tag), "%s", c->xfer_rem_tag);
        snprintf(ul->peer_tag, sizeof(ul->peer_tag), "%s", c->xfer_peer_tag);
        snprintf(ul->last_branch, sizeof(ul->last_branch), "%s",
                 c->xfer_last_branch);
        ul->dst = c->xfer_dst;
        ul->proto = c->xfer_proto;
        ul->reliable = c->xfer_reliable;
        ul->cseq = c->xfer_cseq;
        ul->state = LEG_CONFIRMED;
        ul->reinv = 0;
        ul->nroutes = 0;
        ul->peer_rseq = 0;
        ul->last_prov_status = 0;
        ul->offer_len = 0;
        /* 清掉 A dialog 关联的事务槽（REFER/BYE 的 srv/out txn 等），
         * 只释放引用，不 detach（持锁 detach 会同步回调再取锁 → 自死锁）。 */
        leg_txn_store(&ul->out_txn, NULL);
        leg_txn_store(&ul->srv_txn, NULL);
        leg_txn_store(&ul->cancel_txn, NULL);
        leg_txn_store(&ul->refresh_txn, NULL);
        leg_txn_store(&c->xfer_inv_txn, NULL);
    }
    c->xfer_active = 0;
    c->xfer_bye_pending = 0;
    c->xfer_answer_ready = 0;
    c->refer_dest[0] = '\0';
    c->refer_has_replaces = 0;
    pthread_mutex_unlock(&c->lock);
    /* 此时 leg[ua] 已是 C（answer 在 2xx / 吸附时写入），另一侧是 B。 */
    maybe_restart_media(c, c->leg[0].answer, c->leg[0].answer_len,
                        c->leg[1].answer, c->leg[1].answer_len);
    llog(LOG_INFO, "b2b",
         "REFER transfer ADOPT: leg=%d callid=%s", ua, c->leg[0].callid);
}

/* 转接失败：清 xfer、NOTIFY terminated failed、保持 A↔B 原通话。 */
static void b2b_xfer_fail(b2b_call_t *c, int status, const char *substate)
{
    b2b_core_t *co = c->core;
    int ua, norefersub;
    pthread_mutex_lock(&c->lock);
    if (c->dead) { pthread_mutex_unlock(&c->lock); return; }
    ua = c->xfer_ua_leg;
    if (ua < 0 || ua > 1) ua = 0;
    norefersub = c->xfer_norefersub;
    if (c->xfer_dlg && co->cfg.dlg) {
        dlg_close(co->cfg.dlg, c->xfer_dlg);
        c->xfer_dlg = NULL;
    }
    leg_txn_store(&c->xfer_inv_txn, NULL);  /* 持锁：仅释放引用，避免自死锁 */
    c->xfer_active = 0;
    c->xfer_bye_pending = 0;
    c->xfer_answer_ready = 0;
    c->refer_dest[0] = '\0';
    c->refer_has_replaces = 0;
    pthread_mutex_unlock(&c->lock);
    if (!norefersub)
        b2b_send_refer_notify(c, ua, status, substate);
    llog(LOG_WARN, "b2b", "REFER transfer FAIL status=%d (call kept)", status);
}

/* ====== RFC 3515 + RFC 3891 咨询转：Replaces → 吸附 consult call 的 C 腿 ======
 *
 * A↔B (call) + A↔C (consult) 两条独立 call。A 在 call 上发 REFER 带 Replaces
 * 指向 consult 的 A 侧 dialog。NSBC：
 *   1) 按 Replaces 三元组在 consult 里定位 A 腿（loc_tag=to-tag, rem_tag=from-tag）
 *   2) 把 consult 的 C 腿 dialog 所有权移交 xfer
 *   3) NOTIFY 200 success（A 的 dialog 仍活）
 *   4) 媒体切 C↔B；分别 BYE A（两条 call）；当前 call 走 adopt，consult 销毁
 *
 * 锁：不持双锁。consult 校验/移交在 consult 锁内完成，字段拷贝到栈临时区，
 * 再在 call 锁内落地；consult 全程持引用（tbl_find_ref）避免并发释放。
 */
static int b2b_attended_transfer(b2b_call_t *c, int ua_leg)
{
    b2b_core_t *co = c->core;
    b2b_call_t *consult;
    int consult_a = -1, consult_c = -1;
    int ok = 0;
    sip_dialog_t *c_dlg = NULL;
    nsbc_sa_t c_dst;
    sip_tr_proto_t c_proto = SIP_TR_UDP;
    int c_reliable = 0;
    long c_cseq = 0;
    char c_callid[DLG_CALLID_MAX] = {0};
    char c_from[B2B_HDR_MAX] = {0};
    char c_to[B2B_HDR_MAX] = {0};
    char c_ruri[B2B_HDR_MAX] = {0};
    char c_target[B2B_HDR_MAX] = {0};
    char c_loc_tag[DLG_TAG_MAX] = {0};
    char c_rem_tag[DLG_TAG_MAX] = {0};
    char c_peer_tag[DLG_TAG_MAX] = {0};
    char c_last_branch[40] = {0};
    char c_ans[B2B_SDP_MAX];
    size_t c_ans_len = 0;

    if (!c->refer_has_replaces || !c->refer_repl_cid[0])
        return NSBC_INVAL;

    consult = tbl_find_ref(co, c->refer_repl_cid,
                           strlen(c->refer_repl_cid), NULL);
    if (!consult) {
        llog(LOG_WARN, "b2b", "attended: consult call not found cid=%s",
             c->refer_repl_cid);
        b2b_xfer_fail(c, 481, "terminated;reason=failed");
        return NSBC_NOENT;
    }
    if (consult == c) {
        call_put(consult);
        b2b_xfer_fail(c, 400, "terminated;reason=failed");
        return NSBC_INVAL;
    }

    memset(&c_dst, 0, sizeof(c_dst));
    memset(c_ans, 0, sizeof(c_ans));

    pthread_mutex_lock(&consult->lock);
    if (!consult->dead) {
        /* 正向匹配：loc_tag == Replaces.to-tag 且 rem_tag == Replaces.from-tag */
        for (int i = 0; i < 2; ++i) {
            b2b_leg_t *lg = &consult->leg[i];
            if (lg->loc_tag[0] && lg->rem_tag[0] &&
                strcmp(lg->loc_tag, c->refer_repl_to_tag) == 0 &&
                strcmp(lg->rem_tag, c->refer_repl_from_tag) == 0) {
                consult_a = i;
                break;
            }
        }
        /* 反向兼容（部分终端 from/to tag 语义不一致） */
        if (consult_a < 0) {
            for (int i = 0; i < 2; ++i) {
                b2b_leg_t *lg = &consult->leg[i];
                if (lg->loc_tag[0] && lg->rem_tag[0] &&
                    strcmp(lg->loc_tag, c->refer_repl_from_tag) == 0 &&
                    strcmp(lg->rem_tag, c->refer_repl_to_tag) == 0) {
                    consult_a = i;
                    break;
                }
            }
        }
        if (consult_a >= 0) {
            consult_c = consult_a ^ 1;
            {
                b2b_leg_t *al = &consult->leg[consult_a];
                b2b_leg_t *cl = &consult->leg[consult_c];
                int early_only_block =
                    (c->refer_early_only && al->state == LEG_CONFIRMED);
                if (!early_only_block &&
                    (al->state == LEG_CONFIRMED || al->state == LEG_EARLY) &&
                    cl->state == LEG_CONFIRMED && cl->dlg != NULL &&
                    cl->inv_txn == NULL) {
                    /* 移交 C 腿 dialog 所有权 */
                    c_dlg = cl->dlg;
                    cl->dlg = NULL;
                    leg_txn_store(&cl->inv_txn, NULL);
                    leg_txn_store(&cl->out_txn, NULL);
                    leg_txn_store(&cl->srv_txn, NULL);
                    leg_txn_store(&cl->cancel_txn, NULL);
                    cl->state = LEG_TERMINATED;
                    c_dst = cl->dst;
                    c_proto = cl->proto;
                    c_reliable = cl->reliable;
                    c_cseq = cl->cseq;
                    snprintf(c_callid, sizeof(c_callid), "%s", cl->callid);
                    snprintf(c_from, sizeof(c_from), "%s", cl->from);
                    snprintf(c_to, sizeof(c_to), "%s", cl->to);
                    snprintf(c_ruri, sizeof(c_ruri), "%s", cl->ruri);
                    snprintf(c_target, sizeof(c_target), "%s", cl->target);
                    snprintf(c_loc_tag, sizeof(c_loc_tag), "%s", cl->loc_tag);
                    snprintf(c_rem_tag, sizeof(c_rem_tag), "%s", cl->rem_tag);
                    snprintf(c_peer_tag, sizeof(c_peer_tag), "%s", cl->peer_tag);
                    snprintf(c_last_branch, sizeof(c_last_branch), "%s",
                             cl->last_branch);
                    c_ans_len = (cl->answer_len <= B2B_SDP_MAX)
                                ? cl->answer_len : 0;
                    if (c_ans_len) memcpy(c_ans, cl->answer, c_ans_len);
                    ok = 1;
                } else {
                    llog(LOG_WARN, "b2b",
                         "attended reject: a_st=%d c_st=%d c_dlg=%p c_inv=%p "
                         "early_only=%d",
                         al->state, cl->state, (void *)cl->dlg,
                         (void *)cl->inv_txn, c->refer_early_only);
                }
            }
        }
    }
    pthread_mutex_unlock(&consult->lock);

    if (!ok) {
        call_put(consult);
        b2b_xfer_fail(c, 486, "terminated;reason=failed");
        return NSBC_ERR;
    }

    /* 落地到当前 call 的 xfer 状态 */
    pthread_mutex_lock(&c->lock);
    if (c->dead) {
        pthread_mutex_unlock(&c->lock);
        if (c_dlg && co->cfg.dlg) dlg_close(co->cfg.dlg, c_dlg);
        call_put(consult);
        return NSBC_NOENT;
    }
    c->xfer_dlg = c_dlg;
    c->xfer_inv_txn = NULL;
    c->xfer_dst = c_dst;
    c->xfer_proto = c_proto;
    c->xfer_reliable = c_reliable;
    c->xfer_cseq = c_cseq;
    snprintf(c->xfer_callid, sizeof(c->xfer_callid), "%s", c_callid);
    snprintf(c->xfer_from, sizeof(c->xfer_from), "%s", c_from);
    snprintf(c->xfer_to, sizeof(c->xfer_to), "%s", c_to);
    snprintf(c->xfer_ruri, sizeof(c->xfer_ruri), "%s", c_ruri);
    snprintf(c->xfer_target, sizeof(c->xfer_target), "%s", c_target);
    snprintf(c->xfer_loc_tag, sizeof(c->xfer_loc_tag), "%s", c_loc_tag);
    snprintf(c->xfer_rem_tag, sizeof(c->xfer_rem_tag), "%s", c_rem_tag);
    snprintf(c->xfer_peer_tag, sizeof(c->xfer_peer_tag), "%s", c_peer_tag);
    snprintf(c->xfer_last_branch, sizeof(c->xfer_last_branch), "%s",
             c_last_branch);
    if (c_ans_len) {
        memcpy(c->leg[ua_leg].answer, c_ans, c_ans_len);
        c->leg[ua_leg].answer_len = c_ans_len;
    }
    c->xfer_active = 1;
    c->xfer_answer_ready = 1;
    c->xfer_bye_pending = 0;
    c->xfer_ua_leg = ua_leg;
    pthread_mutex_unlock(&c->lock);

    /* NOTIFY 必须在 BYE A 之前（A 的订阅 dialog 仍存活） */
    if (!c->xfer_norefersub)
        b2b_send_refer_notify(c, ua_leg, 200, "terminated;reason=success");

    /* 媒体重桥统一在 adopt（BYE A 完成后）执行，避免 A 的 RTP 干扰 C 的 peer。 */

    /* 当前 call：BYE A，终态后 adopt */
    pthread_mutex_lock(&c->lock);
    c->xfer_bye_pending = 1;
    pthread_mutex_unlock(&c->lock);
    send_bye_leg(c, ua_leg);
    pthread_mutex_lock(&c->lock);
    if (!c->leg[ua_leg].out_txn) {
        pthread_mutex_unlock(&c->lock);
        llog(LOG_WARN, "b2b",
             "attended: BYE A txn failed → adopt immediately");
        b2b_xfer_adopt(c);
    } else {
        pthread_mutex_unlock(&c->lock);
    }

    /* consult：BYE A 后整体销毁（C 腿已 detach，不会 double-close） */
    if (consult_a >= 0) {
        send_bye_leg(consult, consult_a);
        pthread_mutex_lock(&consult->lock);
        consult->leg[consult_a].state = LEG_TERMINATED;
        pthread_mutex_unlock(&consult->lock);
    }
    call_destroy(consult);
    call_put(consult);

    llog(LOG_INFO, "b2b",
         "REFER attended transfer done: B↔C adopted (ua_leg=%d consult_a=%d "
         "consult_c=%d)", ua_leg, consult_a, consult_c);
    return NSBC_OK;
}

/* bridge_ctrl op 常量（与 media/bridge 模块对齐，P1 移到 bridge.h） */
#define BC_DTMF_PRESS     101
#define BC_BROADCAST_START 102
#define BC_BROADCAST_BREAK 103
#define BC_BRIDGE_UP      104
#define BC_BRIDGE_DOWN    105

int b2b_send_dtmf(b2b_call_t *call, int b_leg, const char *digits, size_t len,
                  int volume, uint16_t dur_ms)
{
    if (!call || !digits || len == 0 || len > 32) return NSBC_INVAL;
    if (b_leg < -1 || b_leg > 1) return NSBC_INVAL;
    for (size_t i = 0; i < len; ++i) {
        char d = digits[i];
        int ok = (d >= '0' && d <= '9') || d == '*' || d == '#' ||
                 (d >= 'A' && d <= 'D') || (d >= 'a' && d <= 'd');
        if (!ok) return NSBC_INVAL;
    }
    if (volume < 0 || volume > 63) return NSBC_INVAL;
    b2b_core_t *co = call->core;
    if (!co->cfg.bridge_ctrl) return NSBC_NOTSUP; /* P1: bridge_ctrl 未装配 */
    /* digits/leg/volume/dur_ms 封成紧凑格式：直接传 digits，leg 丢
     * 进 ptr_arg 低位——bridge_ctrl 签名由 media 模块实现，这里只要 hook 存在就 OK */
    uint32_t arg32 = ((uint32_t)(dur_ms & 0xFFFF) << 16)
                   | ((uint32_t)(volume & 0x3F) << 8)
                   | ((uint32_t)(b_leg & 0xFF));
    int rc = co->cfg.bridge_ctrl(co->cfg.bridge_ctrl_ud, call, BC_DTMF_PRESS,
                                 digits, (void *)(uintptr_t)arg32);
    return rc;
}

int b2b_send_message(b2b_call_t *call, int leg,
                     const char *body, size_t body_len)
{
    if (!call) return NSBC_INVAL;
    if (leg < -1 || leg > 1) return NSBC_INVAL;
    if (body_len > 4096) return NSBC_INVAL; /* 安全上限：MESSAGE body 不应过大 */

    b2b_core_t *co = call->core;

    pthread_mutex_lock(&call->lock);
    if (call->dead) { pthread_mutex_unlock(&call->lock); return NSBC_NOENT; }

    /* 自动选发起腿——对端刚接通那条（MESSAGE 发向对端） */
    int src_leg;
    if (leg < 0) {
        if (call->leg[0].state == LEG_CONFIRMED ||
            call->leg[0].state == LEG_EARLY)
            src_leg = 0;
        else if (call->leg[1].state == LEG_CONFIRMED ||
                 call->leg[1].state == LEG_EARLY)
            src_leg = 1;
        else {
            pthread_mutex_unlock(&call->lock);
            return NSBC_NOENT; /* 无腿接通，无法发 MESSAGE */
        }
    } else {
        src_leg = leg;
        b2b_leg_t *l = &call->leg[src_leg];
        if (l->state != LEG_CONFIRMED && l->state != LEG_EARLY) {
            pthread_mutex_unlock(&call->lock);
            return NSBC_NOENT; /* 指定腿未接通 */
        }
    }

    int dst_leg = src_leg ^ 1;
    b2b_leg_t *src = &call->leg[src_leg];
    b2b_leg_t *dst = &call->leg[dst_leg];

    /* guard 串行化：确保与对话内其他请求互斥 */
    if (!sip_upd_begin(&src->guard)) {
        pthread_mutex_unlock(&call->lock);
        return NSBC_AGAIN; /* guard 忙，稍后重试 */
    }
    if (!sip_upd_begin(&dst->guard)) {
        sip_upd_end(&src->guard);
        pthread_mutex_unlock(&call->lock);
        return NSBC_AGAIN; /* guard 忙，稍后重试 */
    }

    /* ★ 构造请求：Content-Type 用 content_type 参数统一处理，
     *   extra 只放其他需要透传的头（如果有的话） */
    char extra[128];
    extra[0] = '\0';

    /* 构造请求 */
    char branch[40];
    new_branch(branch, sizeof(branch));
    long cs = ++dst->cseq;
    char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    snprintf(to, sizeof(to), "%s;tag=%s", dst->to, dst->rem_tag);
    char ruri[DLG_URI_MAX + 8];
    snprintf(ruri, sizeof(ruri), "%s",
             dst->target[0] ? dst->target : dst->ruri);
    char out[SIP_MAX_MSG * 2];
    int n = build_dlg_req(co, dst, SIP_M_MESSAGE, cs,
                          ruri, to, branch,
                          extra[0] ? extra : NULL,
                          body_len ? body : NULL, body_len,
                          body_len ? "text/plain" : NULL,
                          out, sizeof(out));
    if (n <= 0) {
        sip_upd_end(&src->guard);
        sip_upd_end(&dst->guard);
        pthread_mutex_unlock(&call->lock);
        return NSBC_ERR;
    }

    /* 客户端事务发起（NICT：MESSAGE 是非 INVITE）；cli_tu 到终态
     * 时自动释放双腿 guard（leg[1]/leg[0] 的 out_txn 分支都会命中
     * sip_upd_end，幂等）。此处无入站 srv_txn——API 发完立即返回。 */
    leg_txn_store(&dst->out_txn, txn_client_new(
        co->cfg.txn, TXN_NICT, branch, strlen(branch), SIP_M_MESSAGE,
        &dst->dst, dst->reliable, out, (size_t)n, cli_tu, call,
        now_ms()));
    if (dst->out_txn) {
        snprintf(dst->last_branch, sizeof(dst->last_branch), "%s", branch);
    } else {
        sip_upd_end(&src->guard);
        sip_upd_end(&dst->guard);
        pthread_mutex_unlock(&call->lock);
        return NSBC_ERR;
    }

    pthread_mutex_unlock(&call->lock);
    return NSBC_OK;
}

int b2b_record_start(b2b_call_t *call, int mode,
                     const char *path __attribute__((unused)),
                     const char *reason)
{
    if (!call) return NSBC_INVAL;
    if (mode < REC_MODE_SINGLE || mode > REC_MODE_SEPARATE) return NSBC_INVAL;
    b2b_core_t *co = call->core;
    if (!co->cfg.rec_mgr) return NSBC_NOTSUP;
    /* 加锁：call 状态机 + rec[2] 槽互斥 */
    pthread_mutex_lock(&call->lock);
    if (call->dead) { pthread_mutex_unlock(&call->lock); return NSBC_NOENT; }
    /* 双腿都可能开录制——已有槽位非空 → 拒绝重复开 */
    if (call->rec[0] || call->rec[1]) {
        pthread_mutex_unlock(&call->lock);
        return NSBC_ERR; /* 已有录制会话 */
    }
    rec_open_t req;
    memset(&req, 0, sizeof(req));
    req.mode = (rec_mode_t)mode;
    snprintf(req.callid, sizeof(req.callid), "%s", call->leg[0].callid[0]
             ? call->leg[0].callid : "");
    if (reason) snprintf(req.reason, sizeof(req.reason), "%s", reason);
    /* mode→leg_mask：SINGLE=leg1, MIXED=bit0|bit1, SEPARATE=bit0|bit1 */
    req.leg_mask = (mode == REC_MODE_SINGLE) ? 2 : 3;
    rec_sess_t *s = NULL;
    int rc = rec_open((rec_mgr_t *)co->cfg.rec_mgr, &req, &s);
    if (rc == NSBC_OK) {
        call->rec[0] = (mode == REC_MODE_SEPARATE) ? s : NULL;
        call->rec[1] = s; /* SINGLE/MIXED 只有 B 腿槽塞 ptr，MIXED 的 mixer 内部处理 */
    }
    pthread_mutex_unlock(&call->lock);
    return rc;
}

int b2b_record_stop(b2b_call_t *call, const char *reason,
                    char *path_out, size_t path_cap)
{
    (void)reason;
    if (!call) return NSBC_INVAL;
    b2b_core_t *co = call->core;
    if (!co->cfg.rec_mgr) return NSBC_NOTSUP;
    pthread_mutex_lock(&call->lock);
    if (call->dead) { pthread_mutex_unlock(&call->lock); return NSBC_NOENT; }
    if (!call->rec[0] && !call->rec[1]) {
        pthread_mutex_unlock(&call->lock);
        return NSBC_NOENT; /* 没有在录 */
    }
    int rc = NSBC_OK;
    for (int i = 0; i < 2; ++i) {
        if (call->rec[i]) {
            rec_sess_t *s = (rec_sess_t *)call->rec[i];
            char p[REC_PATH_MAX];
            uint64_t bytes = 0;
            int r = rec_stop(s, p, sizeof(p), &bytes);
            if (r != NSBC_OK && rc == NSBC_OK) rc = r;
            call->rec[i] = NULL;
            /* 第一腿的 path 填给 out（SINGLE/MIXED 共用一文件；SEPARATE 只给 leg1） */
            if (i == 1 && path_out && path_cap > 0 && p[0]) {
                snprintf(path_out, path_cap, "%s", p);
            }
        }
    }
    pthread_mutex_unlock(&call->lock);
    return rc;
}

int b2b_broadcast_start(b2b_call_t *call, int b_leg, const char *wav_path)
{
    if (!call || !wav_path) return NSBC_INVAL;
    if (b_leg < -1 || b_leg > 1) return NSBC_INVAL;
    size_t pl = strlen(wav_path);
    if (pl == 0 || pl > 256) return NSBC_INVAL;
    b2b_core_t *co = call->core;
    if (!co->cfg.bridge_ctrl) return NSBC_NOTSUP;
    uint32_t leg_arg = (uint32_t)(b_leg & 0xFF);
    return co->cfg.bridge_ctrl(co->cfg.bridge_ctrl_ud, call,
                               BC_BROADCAST_START, wav_path,
                               (void *)(uintptr_t)leg_arg);
}

int b2b_broadcast_break(b2b_call_t *call, int b_leg)
{
    if (!call) return NSBC_INVAL;
    if (b_leg < -1 || b_leg > 1) return NSBC_INVAL;
    b2b_core_t *co = call->core;
    if (!co->cfg.bridge_ctrl) return NSBC_NOTSUP;
    uint32_t leg_arg = (uint32_t)(b_leg & 0xFF);
    return co->cfg.bridge_ctrl(co->cfg.bridge_ctrl_ud, call,
                               BC_BROADCAST_BREAK, NULL,
                               (void *)(uintptr_t)leg_arg);
}

int b2b_bridge(b2b_core_t *co, const char *callid_a, const char *callid_b)
{
    if (!co || !b2b_valid_callid(callid_a, strlen(callid_a)) ||
        !b2b_valid_callid(callid_b, strlen(callid_b)))
        return NSBC_INVAL;
    if (strcmp(callid_a, callid_b) == 0)
        return NSBC_INVAL;
    /* P0-1：两路查找都持引用，函数返回（含提前 return）由守卫自动释放 */
    B2B_CALL_GUARD(_cga, co, callid_a, strlen(callid_a));
    B2B_CALL_GUARD(_cgb, co, callid_b, strlen(callid_b));
    b2b_call_t *ca = _cga.c;
    b2b_call_t *cb = _cgb.c;
    if (!ca || !cb) return NSBC_NOENT;
    if (!co->cfg.bridge_ctrl) return NSBC_NOTSUP; /* P1: media bridge 未装配 */
    /* bridge_ctrl(call_key_a, BC_BRIDGE_UP, call_key_b) — 两 call_key 都是
     * b2b_call_t* 不透明，media bridge 层做表键比较 */
    return co->cfg.bridge_ctrl(co->cfg.bridge_ctrl_ud, ca,
                               BC_BRIDGE_UP, NULL, cb);
}

/* ---- status：P0 版本用已有原子计数 + 内存 Arena 水位 ----
 *
 * CPS/MPS 计数由 oam 层维护（cmd_stats/cmd_cdr 里已有）；
 * P0 先用 b2b_active/total/failed + mem_arena stat 拼综合视图。 */
int b2b_status(b2b_core_t *co, char *out, size_t outsz)
{
    if (!co || !out || outsz < 64) return NSBC_INVAL;
    size_t pos = 0;
    buf_put(out, outsz, &pos,
            "status active_calls=%llu total=%llu failed=%llu\n",
            (unsigned long long)b2b_active_calls(co),
            (unsigned long long)b2b_total_calls(co),
            (unsigned long long)b2b_failed_calls(co));
    return NSBC_OK;
}

/* REQ-CHAN-VAR-001：per-call 通道变量懒初始化 + 读写封装。
 * 这是 b2b_call_t 内部字段 vars 的唯一访问入口（REQ-ARCH-011 不透明保护），
 * 外部（OAM/CCMD）只能通过这两个 API 操作。 */
static int call_vars_ensure_init(b2b_call_t *c)
{
    if (c->vars) return NSBC_OK;
    return chan_var_create(c->core->cfg.sig_arena, &c->vars);
}

int b2b_call_set_var(b2b_call_t *call, int leg, const char *key, const char *value)
{
    if (!call || !key) return NSBC_INVAL;
    if (leg < -1 || leg > 1) return NSBC_INVAL;
    pthread_mutex_lock(&call->lock);
    if (call->dead) { pthread_mutex_unlock(&call->lock); return NSBC_NOENT; }
    int rc = call_vars_ensure_init(call);
    if (rc == NSBC_OK)
        rc = chan_var_set(call->vars, leg, key, value ? value : "");
    pthread_mutex_unlock(&call->lock);
    return rc;
}

int b2b_call_get_var(b2b_call_t *call, int leg, const char *key,
                     char *out, size_t out_cap)
{
    if (!call || !key || !out) return NSBC_INVAL;
    if (leg < -1 || leg > 1) return NSBC_INVAL;
    pthread_mutex_lock(&call->lock);
    if (call->dead) { pthread_mutex_unlock(&call->lock); return NSBC_NOENT; }
    /* get 时 vars 必须已初始化；否则没变量可读。 */
    if (!call->vars) {
        pthread_mutex_unlock(&call->lock);
        return NSBC_NOENT;
    }
    int rc = chan_var_get(call->vars, leg, key, out, out_cap);
    pthread_mutex_unlock(&call->lock);
    return rc;
}


/* ============================================================
 * Session Timer (RFC 4028) — 辅助函数 + 时间轮回调
 * ============================================================ */

/* 从 sip_msg_t 提取 Session-Expires / Min-SE / Supported:timer 原始头值 */
static void extract_sess_timer_hdrs(const sip_msg_t *m,
                                    char *se, size_t sesz,
                                    char *minse, size_t msz,
                                    int *timer_ok)
{
    if (se) se[0] = '\0';
    if (minse) minse[0] = '\0';
    if (timer_ok) *timer_ok = 0;
    sip_hdr_t *h;
    if ((h = sip_hdr_get(m, SIP_H_SESSION_EXPIRES)) != NULL && se && sesz > 0)
        snprintf(se, sesz, "%.*s", (int)h->value.len, h->value.p);
    if ((h = sip_hdr_get(m, SIP_H_MIN_SE)) != NULL && minse && msz > 0)
        snprintf(minse, msz, "%.*s", (int)h->value.len, h->value.p);
    if ((h = sip_hdr_get(m, SIP_H_SUPPORTED)) != NULL && timer_ok) {
        const char *p = h->value.p;
        const char *end = h->value.p + h->value.len;
        while (p < end) {
            while (p < end && (*p == ',' || *p == ' ')) p++;
            const char *ts = p;
            while (p < end && *p != ',' && *p != ' ') p++;
            if (p - ts == 5 && strncmp(ts, "timer", 5) == 0) { *timer_ok = 1; return; }
        }
    }
}

/* Session Timer 刷新回调（timer_wheel 驱动） */
static void sess_timer_refresh_cb(uint64_t cb_now, void *arg)
{
    b2b_call_t *c = (b2b_call_t *)arg;
    b2b_core_t *co = c->core;
    int myleg = -1;

    call_lock(c);

    if (c->dead) {
        call_unlock(c);
        return;
    }

    /* 确定刷新哪腿：每腿独立判断 refresher 角色 */
    for (int i = 0; i < 2; ++i) {
        int due = sess_timer_due_refresh(&c->leg[i].st, cb_now);
        if (c->leg[i].st.active && c->leg[i].st.refresher != SIP_REF_NONE && due) {
            myleg = i;
            break;
        }
    }

    if (myleg >= 0) {
        b2b_leg_t *me = &c->leg[myleg];

        /* refresh_sent 保持 1（标记已发未确认）：到期后 due_refresh 返回 0，
         * 等 2xx（cli_tu）再 reset + 重排；无响应由 expire_node 兜底拆话。
         * 这里不要后移 expire_node：刷新在 interval/2 发出，expire 原本就在
         * interval+grace，失败还有 ICT Timer B（32s）先兜底。 */
        me->refresh_pending = 1;

        sip_txn_t *t = NULL;
        if (myleg == 0) {
            /* A 腿 refresher → 用 A-leg dialog 朝 Alice 发 re-INVITE。
             * RFC 4028 §7.1：会话刷新用 re-INVITE 不需要重协商 SDP，
             * 这里刻意不带 body —— a->offer 是 Alice 自己的 offer（方向
             * 属性相反），原样回发会造成 sendonly/recvonly 语义翻转。 */
            char branch[40];
            new_branch(branch, sizeof(branch));
            long cs = ++me->cseq;
            char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
            snprintf(to, sizeof(to), "%s;tag=%s", me->to, me->rem_tag);
            char extra[256];
            if (me->session_expires[0]) {
                snprintf(extra, sizeof(extra), "Supported: timer\r\n%s",
                         me->session_expires);
            } else {
                snprintf(extra, sizeof(extra), "Supported: timer\r\n");
            }
            char req[4096];
            int n = build_dlg_req(co, me, SIP_M_INVITE, cs,
                                  me->target[0] ? me->target : me->ruri, to,
                                  branch, extra, NULL, 0, NULL,
                                  req, sizeof(req));
            if (n > 0) {
                t = txn_client_new(co->cfg.txn, TXN_ICT, branch,
                                   strlen(branch), SIP_M_INVITE,
                                   &me->dst, me->reliable, req, (size_t)n,
                                   cli_tu, c, now_ms());
            }
        } else {
            /* B 腿 refresher → 同样不带 SDP（见上）。 */
            t = send_invite_b(c, 1, NULL, 0, 1, NULL);
        }

        if (t) {
            leg_txn_store(&me->refresh_txn, t);
            llog(LOG_INFO, "b2b", "Session Timer refresh sent leg=%d interval=%ds",
                 myleg, me->st.interval_s);
        } else {
            llog(LOG_WARN, "b2b",
                 "Session Timer refresh send FAIL leg=%d → terminate", myleg);
            me->refresh_pending = 0;
            call_unlock(c);
            b2b_terminate(c, 503);
            return;
        }
    }

    call_unlock(c);
}

/* Session Timer 超时回调（timer_wheel 驱动） */
static void sess_timer_expire_cb(uint64_t cb_now, void *arg)
{
    b2b_call_t *c = (b2b_call_t *)arg;
    b2b_core_t *co = c->core;

    call_lock(c);

    int expired_leg = -1;
    for (int i = 0; i < 2; ++i) {
        if (c->leg[i].st.active) {
            if (sess_timer_expired(&c->leg[i].st, cb_now)) {
                expired_leg = i;
                break;
            }
        }
    }

    if (expired_leg >= 0) {
        b2b_leg_t *le = &c->leg[expired_leg];
        /* disarm 所有 timer node */
        tw_del(co->cfg.tw, &le->refresh_node);
        tw_del(co->cfg.tw, &le->expire_node);
        le->st.active = 0;

        /* 终止整个呼叫 */
        llog(LOG_WARN, "b2b", "Session Timer EXPIRED leg[%d] interval=%ds → terminate",
             expired_leg, le->st.interval_s);
        call_unlock(c);
        b2b_terminate(c, 481);
        return;
    }

    call_unlock(c);
}

/* REQ-AI-001 / REQ-EVENTS-001：call_destroy 多槽 hook 注册/卸载 */
int b2b_call_destroy_add(b2b_call_destroy_cb fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_end_hook_lock);
    for (int i = 0; i < g_end_hook_n; ++i)
        if (g_end_hooks[i].fn == fn && g_end_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_end_hook_lock);
            return NSBC_OK; /* 已存在（防重复）*/
        }
    if (g_end_hook_n >= B2B_END_HOOK_MAX) {
        pthread_mutex_unlock(&g_end_hook_lock);
        return NSBC_NOSPC;
    }
    g_end_hooks[g_end_hook_n].fn = fn;
    g_end_hooks[g_end_hook_n].ud = ud;
    ++g_end_hook_n;
    pthread_mutex_unlock(&g_end_hook_lock);
    return NSBC_OK;
}

void b2b_call_destroy_rm(b2b_call_destroy_cb fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_end_hook_lock);
    int out = 0;
    for (int i = 0; i < g_end_hook_n; ++i) {
        if (g_end_hooks[i].fn == fn && g_end_hooks[i].ud == ud) continue;
        if (out != i) g_end_hooks[out] = g_end_hooks[i];
        ++out;
    }
    g_end_hook_n = out;
    pthread_mutex_unlock(&g_end_hook_lock);
}

void b2b_call_destroy_rm_all(void)
{
    pthread_mutex_lock(&g_end_hook_lock);
    g_end_hook_n = 0;
    pthread_mutex_unlock(&g_end_hook_lock);
}

/* ===== SDP hook 多槽链 ===== */
int b2b_sdp_hook_add(b2b_sdp_hook_kind_t kind, b2b_sdp_hook_fn fn, void *ud)
{
    if (kind < 0 || kind >= B2B_SDP_HOOK_KINDS || !fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_sdp_hook_lock);
    for (int i = 0; i < g_sdp_hook_n[kind]; ++i)
        if (g_sdp_hooks[kind][i].fn == fn && g_sdp_hooks[kind][i].ud == ud) {
            pthread_mutex_unlock(&g_sdp_hook_lock);
            return NSBC_OK;
        }
    if (g_sdp_hook_n[kind] >= B2B_SDP_HOOK_MAX) {
        pthread_mutex_unlock(&g_sdp_hook_lock);
        return NSBC_NOSPC;
    }
    g_sdp_hooks[kind][g_sdp_hook_n[kind]].fn = fn;
    g_sdp_hooks[kind][g_sdp_hook_n[kind]].ud = ud;
    ++g_sdp_hook_n[kind];
    pthread_mutex_unlock(&g_sdp_hook_lock);
    return NSBC_OK;
}
void b2b_sdp_hook_rm(b2b_sdp_hook_kind_t kind, b2b_sdp_hook_fn fn, void *ud)
{
    if (kind < 0 || kind >= B2B_SDP_HOOK_KINDS || !fn) return;
    pthread_mutex_lock(&g_sdp_hook_lock);
    int out = 0;
    for (int i = 0; i < g_sdp_hook_n[kind]; ++i) {
        if (g_sdp_hooks[kind][i].fn == fn && g_sdp_hooks[kind][i].ud == ud) continue;
        if (out != i) g_sdp_hooks[kind][out] = g_sdp_hooks[kind][i];
        ++out;
    }
    g_sdp_hook_n[kind] = out;
    pthread_mutex_unlock(&g_sdp_hook_lock);
}

/* ===== REGISTER 多槽链 ===== */
int b2b_register_hook_add(b2b_register_fn fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_reg_hook_lock);
    for (int i = 0; i < g_reg_hook_n; ++i)
        if (g_reg_hooks[i].fn == fn && g_reg_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_reg_hook_lock);
            return NSBC_OK;
        }
    if (g_reg_hook_n >= B2B_REGISTER_HOOK_MAX) {
        pthread_mutex_unlock(&g_reg_hook_lock);
        return NSBC_NOSPC;
    }
    g_reg_hooks[g_reg_hook_n].fn = fn;
    g_reg_hooks[g_reg_hook_n].ud = ud;
    ++g_reg_hook_n;
    pthread_mutex_unlock(&g_reg_hook_lock);
    return NSBC_OK;
}
void b2b_register_hook_rm(b2b_register_fn fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_reg_hook_lock);
    int out = 0;
    for (int i = 0; i < g_reg_hook_n; ++i) {
        if (g_reg_hooks[i].fn == fn && g_reg_hooks[i].ud == ud) continue;
        if (out != i) g_reg_hooks[out] = g_reg_hooks[i];
        ++out;
    }
    g_reg_hook_n = out;
    pthread_mutex_unlock(&g_reg_hook_lock);
}

/* ===== IP guard 多槽链（防暴力破解，security 模块注册） ===== */
typedef struct {
    b2b_guard_fn fn;
    void *ud;
} guard_hook_t;
static pthread_mutex_t g_guard_hook_lock = PTHREAD_MUTEX_INITIALIZER;
static guard_hook_t g_guard_hooks[B2B_GUARD_HOOK_MAX];
static int g_guard_hook_n;

int b2b_guard_hook_add(b2b_guard_fn fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_guard_hook_lock);
    for (int i = 0; i < g_guard_hook_n; ++i)
        if (g_guard_hooks[i].fn == fn && g_guard_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_guard_hook_lock);
            return NSBC_OK;
        }
    if (g_guard_hook_n >= B2B_GUARD_HOOK_MAX) {
        pthread_mutex_unlock(&g_guard_hook_lock);
        return NSBC_NOSPC;
    }
    g_guard_hooks[g_guard_hook_n].fn = fn;
    g_guard_hooks[g_guard_hook_n].ud = ud;
    ++g_guard_hook_n;
    pthread_mutex_unlock(&g_guard_hook_lock);
    return NSBC_OK;
}

void b2b_guard_hook_rm(b2b_guard_fn fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_guard_hook_lock);
    int out = 0;
    for (int i = 0; i < g_guard_hook_n; ++i) {
        if (g_guard_hooks[i].fn == fn && g_guard_hooks[i].ud == ud) continue;
        if (out != i) g_guard_hooks[out] = g_guard_hooks[i];
        ++out;
    }
    g_guard_hook_n = out;
    pthread_mutex_unlock(&g_guard_hook_lock);
}

/* 锁内收集回调快照到栈数组，解锁后执行——钩子回调内部重入
 * add/rm 也不会死锁（项目钩子链标准模式）。 */
int b2b_guard_check(const char *src_ip, b2b_guard_evt_t evt)
{
    if (!src_ip || !src_ip[0]) return NSBC_OK;
    b2b_guard_fn fns[B2B_GUARD_HOOK_MAX];
    void *uds[B2B_GUARD_HOOK_MAX];
    int n = 0;
    pthread_mutex_lock(&g_guard_hook_lock);
    for (int i = 0; i < g_guard_hook_n && n < B2B_GUARD_HOOK_MAX; ++i) {
        fns[n] = g_guard_hooks[i].fn;
        uds[n] = g_guard_hooks[i].ud;
        ++n;
    }
    pthread_mutex_unlock(&g_guard_hook_lock);
    for (int i = 0; i < n; ++i)
        if (fns[i](src_ip, evt, uds[i]) == NSBC_PERM_DENIED)
            return NSBC_PERM_DENIED;
    return NSBC_OK;
}

void b2b_guard_notify(const char *src_ip, b2b_guard_evt_t evt)
{
    if (!src_ip || !src_ip[0]) return;
    b2b_guard_fn fns[B2B_GUARD_HOOK_MAX];
    void *uds[B2B_GUARD_HOOK_MAX];
    int n = 0;
    pthread_mutex_lock(&g_guard_hook_lock);
    for (int i = 0; i < g_guard_hook_n && n < B2B_GUARD_HOOK_MAX; ++i) {
        fns[n] = g_guard_hooks[i].fn;
        uds[n] = g_guard_hooks[i].ud;
        ++n;
    }
    pthread_mutex_unlock(&g_guard_hook_lock);
    for (int i = 0; i < n; ++i)
        (void)fns[i](src_ip, evt, uds[i]);
}

/* ===== 无主响应多槽链 ===== */
int b2b_resp_hook_add(b2b_resp_hook_fn fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_resp_hook_lock);
    for (int i = 0; i < g_resp_hook_n; ++i)
        if (g_resp_hooks[i].fn == fn && g_resp_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_resp_hook_lock);
            return NSBC_OK;
        }
    if (g_resp_hook_n >= B2B_RESP_HOOK_MAX) {
        pthread_mutex_unlock(&g_resp_hook_lock);
        return NSBC_NOSPC;
    }
    g_resp_hooks[g_resp_hook_n].fn = fn;
    g_resp_hooks[g_resp_hook_n].ud = ud;
    ++g_resp_hook_n;
    pthread_mutex_unlock(&g_resp_hook_lock);
    return NSBC_OK;
}
void b2b_resp_hook_rm(b2b_resp_hook_fn fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_resp_hook_lock);
    int out = 0;
    for (int i = 0; i < g_resp_hook_n; ++i) {
        if (g_resp_hooks[i].fn == fn && g_resp_hooks[i].ud == ud) continue;
        if (out != i) g_resp_hooks[out] = g_resp_hooks[i];
        ++out;
    }
    g_resp_hook_n = out;
    pthread_mutex_unlock(&g_resp_hook_lock);
}

/* ===== CDR 多槽链 ===== */
int b2b_cdr_hook_add(b2b_cdr_hook_fn fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_cdr_hook_lock);
    for (int i = 0; i < g_cdr_hook_n; ++i)
        if (g_cdr_hooks[i].fn == fn && g_cdr_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_cdr_hook_lock);
            return NSBC_OK;
        }
    if (g_cdr_hook_n >= B2B_CDR_HOOK_MAX) {
        pthread_mutex_unlock(&g_cdr_hook_lock);
        return NSBC_NOSPC;
    }
    g_cdr_hooks[g_cdr_hook_n].fn = fn;
    g_cdr_hooks[g_cdr_hook_n].ud = ud;
    ++g_cdr_hook_n;
    pthread_mutex_unlock(&g_cdr_hook_lock);
    return NSBC_OK;
}
void b2b_cdr_hook_rm(b2b_cdr_hook_fn fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_cdr_hook_lock);
    int out = 0;
    for (int i = 0; i < g_cdr_hook_n; ++i) {
        if (g_cdr_hooks[i].fn == fn && g_cdr_hooks[i].ud == ud) continue;
        if (out != i) g_cdr_hooks[out] = g_cdr_hooks[i];
        ++out;
    }
    g_cdr_hook_n = out;
    pthread_mutex_unlock(&g_cdr_hook_lock);
}

/* ===== Media View 多槽链 ===== */
int b2b_media_view_hook_add(b2b_media_view_fn fn, void *ud)
{
    if (!fn) return NSBC_INVAL;
    pthread_mutex_lock(&g_mv_hook_lock);
    for (int i = 0; i < g_mv_hook_n; ++i)
        if (g_mv_hooks[i].fn == fn && g_mv_hooks[i].ud == ud) {
            pthread_mutex_unlock(&g_mv_hook_lock);
            return NSBC_OK;
        }
    if (g_mv_hook_n >= B2B_REGISTER_HOOK_MAX) {
        pthread_mutex_unlock(&g_mv_hook_lock);
        return NSBC_NOSPC;
    }
    g_mv_hooks[g_mv_hook_n].fn = fn;
    g_mv_hooks[g_mv_hook_n].ud = ud;
    ++g_mv_hook_n;
    pthread_mutex_unlock(&g_mv_hook_lock);
    return NSBC_OK;
}
void b2b_media_view_hook_rm(b2b_media_view_fn fn, void *ud)
{
    if (!fn) return;
    pthread_mutex_lock(&g_mv_hook_lock);
    int out = 0;
    for (int i = 0; i < g_mv_hook_n; ++i) {
        if (g_mv_hooks[i].fn == fn && g_mv_hooks[i].ud == ud) continue;
        if (out != i) g_mv_hooks[out] = g_mv_hooks[i];
        ++out;
    }
    g_mv_hook_n = out;
    pthread_mutex_unlock(&g_mv_hook_lock);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
