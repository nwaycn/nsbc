/* 信令面装配模块（REQ-ARCH-010/011，P0）
 *
 * 唯一的呼叫面接线点：transport → txn → b2bua → registrar/media bridge，
 * 全部在本文件按模块描述符装配；其他文件只实现各自单层，不横向互链。
 * 依赖（启动拓扑）：endpoints（HA1 凭证）→ signaling。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "app_ctx.h"
#include "b2bua.h"
#include "cdr_event.h"
#include "conference.h"     /* conference:<room> resolve 分支 */
/* 会议外呼入会回调（conf_set_dial_fn 注入；实现见文件末尾） */
static int conf_dial_originate_cb(void *ud, const char *tenant,
                                  const char *room, const char *uri,
                                  const char *role, char *err, size_t errsz);
#include "cfg.h"
#include "dialplan.h"
#include "app_registry.h"   /* dp_app_action_t + dp_rule_set_app_chain — fallback 默认规则挂 AI app */
#include "endpoint_registry.h"  /* Phase 5 XL: SIP endpoint ops 注册 */
#include "endpoints.h"
#include "location_db.h"
#include "log.h"
#include "media_bridge.h"
#include "obs.h"           /* CALL_END 事件经 obs_event 同时写 ring + 推订阅 */
#include "module.h"
#include "outbound_reg.h"
#include "port_table.h"
#include "recording.h"
#include "realtime.h"
#include "registrar.h"
#include "route_table.h"
#include "queue.h"       /* REQ-PBX-CC-002：ACD 队列查询（cq_get） */
#include "sip_dialog.h"
#include "sip_profile.h"
#include "sip_transport.h"
#include "sip_txn.h"
#include "sdp.h"          /* SDP parse for CDR codec + peer IP extraction */
#include "stun_server.h"
#include "tls_io.h"
#include "ws_listener.h"
#include "cdr_event.h"

#include <ctype.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdlib.h>
#include <string.h>

#define SWEEP_INTERVAL_MS 60000
/* core.max_calls 运行时统一默认值与 signal arena 硬上限：
 * 与 cfg_schema.c 默认 "20000" 对齐；更高配置允许声明，但启动时钳小并打 LOG_WARN。 */
#define SIG_MAX_CALLS_DEFAULT 20000L
#define SIG_MAX_CALLS_HARD_MAX 20000L
#define CC_TICK_INTERVAL_MS 1000   /* Phase 2：ACD/座席状态机周期（WRAP、溢出、派发） */
#define URI_MAX 512

/* 前向声明：定义在本文件尾部（sig_ws_bridge_conn_from_sa 旁），
 * resolve_cb（前部）用它把被叫路由到 WS 注册连接 */
static int sa_hide_ws_conn(nsbc_sa_t *sa, void *conn);

/* resolve_cb 重构辅助：统一 loc_binding → meta 填充（消除 3 处重复的 proto/reliable/nat_detected/ext_rtp_ip 赋值）。
 *   meta != NULL 时总是填（originate 模式 call=NULL 也要返回完整元数据）。
 *   call != NULL 时还顺便填 call->leg[1] 对应字段（向后兼容旧路径）。
 *   target_leg=NULL 时跳过直接 leg 赋值（meta 已由调用方消费）。 */
static void sig_fill_meta_from_binding(b2b_resolve_meta_t *meta,
                                       b2b_leg_t *target_leg,
                                       const loc_binding_t *b,
                                       b2b_call_t *call);

/* resolve_cb 重构辅助：统一 loc_binding → dst 路由决策（消除 3 处重复的 ws_conn_alive/sa_hide_ws_conn/uri_to_sa 判断）。
 * 返回 NSBC_OK=成功填了 dst（要么是 AF_UNSPEC+ws_conn，要么是 sockaddr_in），
 *        NSBC_NOENT=没有可用的 route（ws_conn 死了且 contact 解析失败）。 */
static int sig_deliver_via_binding(nsbc_sa_t *dst, const loc_binding_t *b);

/* CDR END 时从 answer SDP 提取 codec 名 + peer IP:port。
 * 返回 0=ok（两个 out 字段都填了），非 0 表示没找到/解析失败——调用方把 out 当空字符串。
 * 非 static：b2bua.c 通过 extern 声明跨文件调用，签名不入公共头。 */
int sig_sdp_extract_cdr(const char *sdp_buf, size_t sdp_len,
                        char *codec_out, size_t codec_sz,
                        char *peer_out,  size_t peer_sz);

typedef struct sig_runtime {
    nsbc_ctx_t *ctx;
    ptable_t *ptable;
    bridge_mgr_t *bridge;
    loc_db_t *loc;
    dlg_mgr_t *dlg;
    txn_mgr_t *txn;
    b2b_core_t *b2b;
    sip_transport_t *tr;
    reg_core_t *reg;
    tls_ctx_t *tls;
    char *digest_secret;
    dp_ctx_t dp_ctx; /* Dialplan 规则集（热加载） */
    tw_node_t sweep_node;
    tw_node_t boot_clear_node; /* 冷启动 DB 注册表清空：快速重试直到 UDS 链路就绪 */
    int boot_clear_tries;
    tw_node_t cc_tick_node;   /* Phase 2：1s ACD/座席状态机 tick */
    char local_host[128]; /* 监听/SDP 广告地址 */
    char realm[128];
    int force_register_ok; /* 调试开关拷贝：force_register_ok=1 时 INVITE 主叫验证跳过 ep_lookup+loc_query */
    int cc_cb_bound;       /* 3.3：cq 派发/溢出回调是否已绑定（queue 模块可能晚于 signaling 就绪） */
} sig_runtime_t;

/* ------------------------------------------------------------------ */
/* 事务层发送口 → transport                                            */
/* ------------------------------------------------------------------ */
static int tr_send_cb(void *ud, const char *buf, size_t len,
                      const nsbc_sa_t *dst, int reliable)
{
    sig_runtime_t *s = (sig_runtime_t *)ud;
    if (!s->tr)
        return NSBC_ERR;
    int fam = dst ? dst->ss.ss_family : -1;
    llog(LOG_DEBUG, "txn-send-cb", "len=%zu fam=%d reliable=%d dst_p=%p",
         len, fam, reliable, (const void *)dst);
    /* WS/WSS：dst.ss_family == AF_UNSPEC 是 ws bridge 约定（藏 ws_conn*）。
     * 不能走 TCP/UDP 分支 — 那些按 IP:port 匹配连接，AF_UNSPEC 匹配不上。
     * 用全局 g_ws_bridge_proto 判断（WS vs WSS 由配置决定）。 */
    if (fam == AF_UNSPEC) {
        extern sip_tr_proto_t g_ws_bridge_proto;  /* sig_ws_bridge_init 设 */
        llog(LOG_DEBUG, "txn-send-cb", "→ WS/WSS branch proto=%d", (int)g_ws_bridge_proto);
        return sip_tr_send(s->tr, g_ws_bridge_proto, buf, len, dst);
    }
    /* P0：TCP/TLS 仅复用入向连接（sip_tr_send 内部匹配），UDP 直发。
     * txn_send_fn 只带 reliable 布尔（TLS 入向事务 reliable=1 传 SIP_TR_TCP）；
     * sip_tr_send 在无普通 TCP 连接命中 dst 时会按实际连接 c->is_tls 匹配入向 TLS
     * 连接并由 sip_tcp_flush 走 tls_write 加密发出，入向 TLS 响应不会丢失。 */
    llog(LOG_DEBUG, "txn-send-cb", "→ TCP/UDP branch reliable=%d", reliable);
    return sip_tr_send(s->tr, reliable ? SIP_TR_TCP : SIP_TR_UDP, buf, len,
                       dst);
}

/* ------------------------------------------------------------------ */
/* 号码/目的解析（REQ-SIP 路由）：本域分机查 Location DB，域外按字面量  */
/* ------------------------------------------------------------------ */

/* 从 "sip:user@host:port;params"/"<...>" 中取 host/port；
 * 返回 host 起点，hlen 为主机长度，*port 为端口（缺省 5060）。 */
static const char *uri_hostport(const char *p, size_t len, size_t *hlen,
                                uint16_t *port, int *is_ip6)
{
    *is_ip6 = 0;
    *port = 5060;
    *hlen = 0;
    /* 去前导空白与 '<' */
    while (len && (*p == ' ' || *p == '\t' || *p == '<')) {
        ++p;
        --len;
    }
    while (len && (p[len - 1] == ' ' || p[len - 1] == '\t' ||
                   p[len - 1] == '>'))
        --len;
    /* 跳 scheme */
    if (len >= 4 && strncasecmp(p, "sip:", 4) == 0) {
        p += 4;
        len -= 4;
    } else if (len >= 5 && strncasecmp(p, "sips:", 5) == 0) {
        p += 5;
        len -= 5;
        *port = 5061;
    }
    /* 截到首个 ;/? 之前 */
    size_t seg = len;
    for (size_t i = 0; i < len; ++i) {
        if (p[i] == ';' || p[i] == '?') {
            seg = i;
            break;
        }
    }
    /* userinfo：最后一个 '@' 之前 */
    size_t hs = 0;
    for (size_t i = 0; i < seg; ++i) {
        if (p[i] == '@')
            hs = i + 1;
    }
    const char *h = p + hs;
    size_t hl = seg - hs;
    if (hl == 0)
        return NULL;
    if (*h == '[') {
        /* [ipv6] 或 [ipv6]:port */
        *is_ip6 = 1;
        ++h;
        --hl;
        size_t i;
        for (i = 0; i < hl && h[i] != ']'; ++i) {
        }
        if (i == hl)
            return NULL;
        *hlen = i;
        if (i + 1 < hl && h[i + 1] == ':')
            *port = (uint16_t)atoi(h + i + 2);
        return h;
    }
    size_t colon = hl;
    for (size_t i = 0; i < hl; ++i) {
        if (h[i] == ':') {
            colon = i;
            break;
        }
    }
    if (colon < hl)
        *port = (uint16_t)atoi(h + colon + 1);
    *hlen = colon;
    return h;
}

static int uri_to_sa(const char *uri, size_t len, nsbc_sa_t *dst)
{
    size_t hlen = 0;
    uint16_t port = 5060;
    int ip6 = 0;
    const char *h = uri_hostport(uri, len, &hlen, &port, &ip6);
    if (!h || hlen == 0)
        return NSBC_INVAL;
    char host[128];
    if (hlen >= sizeof(host))
        return NSBC_INVAL;
    memcpy(host, h, hlen);
    host[hlen] = '\0';
    return nsbc_sa_from(dst, host, port, ip6 ? AF_INET6 : AF_UNSPEC);
}

/* binding 的 name-addr contact（<sip:...>）→ 裸 R-URI：剥最外层尖括号。
 * Request-URI 语法（RFC 3261 §25.1 Request-Line）不允许 name-addr 的 <>，
 * 严格 UA（SIP.js Grammar）解析首行失败直接丢弃整条 INVITE。
 * URI 本体参数（;transport=ws 等）原样保留。
 *
 * ★ 2026-11-19 FIX：原版只检查 contact 开头是 '<' 的情况，漏掉了
 *   "\"display\" <sip:...>" 格式（MicroSIP/PJSIP 常见）。
 *   现在统一用 strrchr 找最后一对 <>，不管前面有没有 display name。 */
static void ruri_from_contact(const char *contact, char *out, size_t outsz)
{
    if (!out || outsz == 0)
        return;
    out[0] = '\0';
    if (!contact)
        return;
    const char *lt = strrchr(contact, '<');
    const char *gt = strrchr(contact, '>');
    if (lt && gt && gt > lt) {
        /* name-addr 格式："xxx" <sip:user@host> 或 <sip:user@host> */
        size_t n = (size_t)(gt - lt - 1);
        if (n >= outsz)
            n = outsz - 1;
        memcpy(out, lt + 1, n);
        out[n] = '\0';
    } else {
        /* 纯 URI 格式：sip:user@host  — 直接拷贝 */
        size_t n = strlen(contact);
        if (n >= outsz)
            n = outsz - 1;
        memcpy(out, contact, n);
        out[n] = '\0';
    }
}

/* Phase 0: rec_feed_wrapper 已删除 —— recording 模块 init 时通过
 * bridge_add_rec_feed_hook 自注册 recording_rec_feed 回调（src/mod/recording/recording.c），
 * 零跨模块依赖，模块间完全解耦。*/

/* REQ-SIP-PROFILE-001：per-call RTP 端口段——relay 建立前 media 层经此
 * 回调查询（组合根解引用 call_key；media 层只取值，ARCH-011）。
 * 呼叫归属 profile（handle_new_invite 按主叫源 IP 匹配，SIP 线程写、
 * 这里 SIP 线程读——offer_hook 同线程调用，无跨线程可见性问题）→
 * 返回该 profile 的 rtp_port_start/end；无归属 (0,0)=表默认段。 */
static void sig_call_port_range(void *ud, void *call_key,
                                uint16_t *lo, uint16_t *hi)
{
    (void)ud;
    *lo = 0;
    *hi = 0;
    b2b_call_t *c = (b2b_call_t *)call_key;
    if (c && c->prof) {
        *lo = c->prof->rtp_port_start;
        *hi = c->prof->rtp_port_end;
    }
}

/* REQ-DTLS-001：B 腿是否浏览器 WebRTC（WS/WSS 注册）。
 * offer_hook 同线程调用（SIP 线程读 leg[1]，同 sig_call_port_range 口径）。
 * MicrosIP→WebRTC 方向 offer 是纯 SDP，bridge_decide 判不出 WebRTC，
 * 只能靠 leg[1].proto（WS/WSS）或 ruri transport=ws 判定 → SRTP_RELAY。 */
static int sig_call_b_is_ws(void *ud, void *call_key)
{
    (void)ud;
    b2b_call_t *c = (b2b_call_t *)call_key;
    if (!c)
        return 0;
    if (c->leg[1].proto == SIP_TR_WS || c->leg[1].proto == SIP_TR_WSS)
        return 1;
    return c->leg[1].ruri[0] &&
           (strstr(c->leg[1].ruri, "transport=ws") != NULL ||
            strstr(c->leg[1].ruri, "transport=wss") != NULL);
}

/* REQ-MEDIA-DP-001：拨号规则级媒体模式 override 查询
 * 从 b2b_call_t.media_mode 透传（0=auto, 1=bypass, 2=relay）。
 * media_bridge 在 bridge_offer_hook 里调，WebRTC 场景会忽略 bypass。 */
static uint8_t sig_call_media_mode(void *ud, void *call_key)
{
    (void)ud;
    b2b_call_t *c = (b2b_call_t *)call_key;
    if (!c)
        return 0;
    return c->media_mode;
}

/* REQ-NAT-002：per-call NAT 公网 RTP IP — 从 b2b_call_t.prof 反查 sip_profile_t。
 * profile.reload 热更新后自动生效。profile 没配 external_rtp_ip（空串）→ 返回 NULL →
 * media_bridge 用 local_ip 做 SDP rewrite fallback（不做 NAT）。 */
static const char *sig_call_external_rtp_ip(void *ud, void *call_key)
{
    (void)ud;
    b2b_call_t *c = (b2b_call_t *)call_key;
    if (!c) {
        llog(LOG_INFO, "media", "EXT_RTP: call=NULL");
        return NULL;
    }
    if (!c->prof) {
        llog(LOG_INFO, "media", "EXT_RTP: call=%p prof=NULL", c);
        return NULL;
    }
    llog(LOG_INFO, "media", "EXT_RTP: call=%p prof=[%s] sip=[%s] rtp=[%s]",
         c, c->prof->name,
         c->prof->external_sip_ip, c->prof->external_rtp_ip);
    if (!c->prof->external_rtp_ip[0])
        return NULL;
    return c->prof->external_rtp_ip;
}

/* REQ-NAT-002：per-call NAT 公网 SIP IP（Via/Contact/Record-Route）——同理。 */
static __attribute__((unused)) const char *sig_call_external_sip_ip(void *ud, void *call_key)
{
    (void)ud;
    b2b_call_t *c = (b2b_call_t *)call_key;
    if (!c || !c->prof || !c->prof->external_sip_ip[0])
        return NULL;
    return c->prof->external_sip_ip;
}

/* ==================================================================
 * Phase 5 XL: SIP 协议 endpoint ops — endpoint_registry 分发入口
 *
 * b2b_server_tu INVITE 分支不再硬编码调 handle_new_invite，
 * 而是先 endpoint_registry_try_accept — 找到 accept OK 的 endpoint 就委托。
 * SIP endpoint 永远 accept，handle_invite 内部解包 sip_invite_ctx_t 然后调 handle_new_invite。
 *
 * 未来扩展：ai_endpoint 注册 accept RURI user="ai" 的 INVITE 给 AI 处理；
 * SIP endpoint accept 里可加分流逻辑跳过 ai 前缀。当前版本只 SIP 注册。 */

static int sip_ep_accept(sip_msg_t *m, void **ctx)
{
    if (!m) return NSBC_NOENT;
    *ctx = NULL;  /* 不造私有 ctx，b2b_server_tu 会自己塞 sip_invite_ctx_t */
    return NSBC_OK;  /* 所有 INVITE SIP endpoint 都处理 */
}

static int sip_ep_handle_invite(void *ctx, b2b_call_t *c)
{
    (void)c;  /* call 还没创建，handle_new_invite 内部会创建 */
    sip_invite_ctx_t *ictx = (sip_invite_ctx_t *)ctx;
    if (!ictx || !ictx->co || !ictx->t || !ictx->m) return NSBC_INVAL;

    llog(LOG_INFO, "sig", "Phase 5 XL: sip_endpoint handle_invite → handle_new_invite");
    handle_new_invite(ictx->co, ictx->t, ictx->m,
                      ictx->proto, ictx->src, ictx->local_port);
    return NSBC_OK;
}

static void sip_ep_handle_destroy(void *ctx, int reason)
{
    (void)ctx; (void)reason;
    /* SIP endpoint 不维护私有 ctx — call 的创建/销毁全在 b2b_core 内部 */
}

static const endpoint_ops_t sip_endpoint_ops = {
    .name          = "sip",
    .accept        = sip_ep_accept,
    .handle_invite = sip_ep_handle_invite,
    .handle_destroy = sip_ep_handle_destroy,
};

/* ================================================================== */
/* resolve_cb 统一辅助函数                                            */
/* ================================================================== */

/* loc_binding → meta + leg 字段填充
 * meta != NULL 总是填（out_meta 模式 / originate 模式）
 * target_leg != NULL 额外填 b2b_leg_t 对应字段（call 模式，向后兼容）
 * ext_rtp_ip 从 call 的 out_prof → prof 链取；call=NULL 时跳过（保持空串） */
static void sig_fill_meta_from_binding(b2b_resolve_meta_t *meta,
                                       b2b_leg_t *target_leg,
                                       const loc_binding_t *b,
                                       b2b_call_t *call)
{
    if (meta) {
        memset(meta, 0, sizeof(*meta));
        meta->proto = b->transport_proto;
        meta->reliable =
            (b->transport_proto == SIP_TR_TCP || b->transport_proto == SIP_TR_TLS
             || b->transport_proto == SIP_TR_WS || b->transport_proto == SIP_TR_WSS)
            ? 1 : 0;
        meta->nat_detected = b->nat_detected;
        if (b->service_route[0])
            snprintf(meta->service_route, sizeof(meta->service_route),
                     "%s", b->service_route);
    }

    /* 从 sip_profile 取 external_rtp_ip —— 需要 call 指针拿 prof 链 */
    const sip_profile_t *prof = NULL;
    if (call) {
        prof = call->out_prof ? call->out_prof : call->prof;
    }
    const char *ext_ip = (prof && prof->external_rtp_ip[0])
                         ? prof->external_rtp_ip : NULL;

    if (meta) {
        if (ext_ip)
            snprintf(meta->ext_rtp_ip, sizeof(meta->ext_rtp_ip), "%s", ext_ip);
    }

    /* legacy 直接填 leg（call 模式） —— 和 meta 字段 1:1 对齐 */
    if (target_leg) {
        target_leg->proto = b->transport_proto;
        target_leg->reliable = meta ? meta->reliable :
            (b->transport_proto == SIP_TR_TCP || b->transport_proto == SIP_TR_TLS
             || b->transport_proto == SIP_TR_WS || b->transport_proto == SIP_TR_WSS)
            ? 1 : 0;
        target_leg->nat_detected = b->nat_detected;
        if (ext_ip)
            snprintf(target_leg->ext_rtp_ip, sizeof(target_leg->ext_rtp_ip), "%s", ext_ip);
        else
            target_leg->ext_rtp_ip[0] = '\0';
        if (b->service_route[0])
            snprintf(target_leg->service_route, sizeof(target_leg->service_route),
                     "%s", b->service_route);
    }
}

/* loc_binding → dst 路由决策
 * 统一 WS vs 传统 SIP 发送路径（消除 3 处重复的 ws_conn_alive 判断）
 * 返回 NSBC_OK=dst 已填（WS: AF_UNSPEC+ws_conn; 传统: sockaddr_in），
 *        NSBC_NOENT=不可达（ws_conn 断开且 contact 解析失败） */
static int sig_deliver_via_binding(nsbc_sa_t *dst, const loc_binding_t *b)
{
    /* REQ-NAT-001：优先 NAT 改写后的 public_contact（可达）
     * NAT 场景 public_contact != b.contact；公网直连两者相同 */
    const char *route_contact =
        (b->nat_detected && b->public_contact[0])
        ? b->public_contact : b->contact;

    /* WS 注册（RFC 7118）：.invalid Contact 无法 sockaddr 路由 ——
     * binding 存有 ws_conn*，直接走 WS 通道；alive 校验防 UAF */
    if (b->ws_conn && ws_conn_alive(b->ws_conn)) {
        if (sa_hide_ws_conn(dst, b->ws_conn) == NSBC_OK) {
            return NSBC_OK;
        }
    }

    /* 传统 SIP（UDP/TCP/TLS）：contact → sockaddr */
    if (uri_to_sa(route_contact, strlen(route_contact), dst) == NSBC_OK) {
        if (b->nat_detected)
            llog(LOG_INFO, "sig", "resolve: NAT route contact=%s → %s",
                 b->contact, route_contact);
        return NSBC_OK;
    }

    llog(LOG_WARN, "sig", "resolve: no route — ws_conn dead and contact '%s' → sa fail",
         route_contact);
    return NSBC_NOENT;
}

/* ================================================================== */

/* Phase 1：队列成员“可振铃”判定 —— 供 cq_pick_member 选路时过滤。
 * 外部分机：ext 表存在且配了 trunk 即视为可路由；
 * 内部分机：必须当前有注册绑定，否则选中也会 404。
 * 忙线/置忙过滤在 cq_pick_member 内用队列自己的 tenant 做（与本回调解耦）。 */
static int q_member_avail_cb(const char *ext, void *ud)
{
    sig_runtime_t *s = (sig_runtime_t *)ud;
    const struct ep_ext *ep = NULL;
    loc_binding_t b;
    if (!s || !ext || !ext[0]) return 0;
    /* ★★ realm 查找对齐 dp_ext 路径：external profile 的 INVITE 进来时
     * s->realm 可能不是 internal profile 的 realm，而分机一律注册在 internal
     * profile。此处先找 internal profile 的 realm，miss 再用 s->realm 兜底。 */
    sip_profile_t *iprof = NULL;
    for (unsigned i = 0; i < sip_profile_count(); ++i) {
        sip_profile_t *p = sip_profile_at(i);
        if (p && p->enabled && strcasecmp(p->name, "internal") == 0) {
            iprof = p;
            break;
        }
    }
    const char *primary_realm = (iprof && iprof->realm[0]) ? iprof->realm : s->realm;
    ep = ep_lookup(ext, primary_realm);
    if (!ep && strcmp(primary_realm, s->realm) != 0)
        ep = ep_lookup(ext, s->realm);
    if (!ep) return 0;
    if (strcmp(ep->ext_type, "external") == 0 && ep->trunk_name[0])
        return 1;
    /* 内部分机：多 realm 顺序查注册 binding */
    const char *try_realms[2];
    int nt = 0;
    try_realms[nt++] = primary_realm;
    if (strcmp(primary_realm, s->realm) != 0)
        try_realms[nt++] = s->realm;
    for (int ri = 0; ri < nt; ++ri) {
        char aor[256];
        int al = snprintf(aor, sizeof(aor), "%s@%s", ext, try_realms[ri]);
        int n = (al > 0 && al < (int)sizeof(aor))
                ? (s->loc ? loc_query(s->loc, aor, &b, 1, nsbc_now_ms()) : 0)
                : 0;
        if (n > 0) return 1;
    }
    return 0;
}

/* A 腿主叫忙线登记：入站 INVITE 解析出主叫号后由 b2bua 回调。
 * 只跟踪本域已配置分机（外部号码/中继主叫忽略），避免撑爆分机状态表。
 * 用 slot=1（A 腿），与 B 腿被叫分机（slot=0）互不覆盖。 */
static void sig_on_caller_cb(void *call_key, const char *number, void *ud)
{
    sig_runtime_t *s = (sig_runtime_t *)ud;
    if (!s || !s->ctx || !s->ctx->cq_mgr || !number || !number[0])
        return;
    if (ep_lookup(number, s->realm) == NULL)
        return;
    (void)cq_ext_mark_busy_slot((cc_mgr_t *)s->ctx->cq_mgr, call_key,
                                s->realm, number, 1);
}

/* 3.3：队列成员地址解析（内部 loc_query / 外部 trunk）。
 * 同步 resolve 与 tick 异步派发共用，保证两条路径 target/ruri 完全一致。
 * ext_user 已由 cq_pick_member 原子占位，这里只做地址解析。 */
static int sig_route_queue_member(sig_runtime_t *s, b2b_call_t *call,
                                  const char *ext_user, const char *fallback_num,
                                  nsbc_sa_t *dst, char *out_ruri, size_t outsz,
                                  char *out_to, size_t out_to_sz,
                                  b2b_resolve_meta_t *out_meta,
                                  const char *qname)
{
    /* ★ ep_lookup 同样对齐多 realm 查找：internal profile 的分机 realm 可能
     * 与 s->realm（全局 sip.realm）不同。 */
    sip_profile_t *iprof = NULL;
    for (unsigned i = 0; i < sip_profile_count(); ++i) {
        sip_profile_t *p = sip_profile_at(i);
        if (p && p->enabled && strcasecmp(p->name, "internal") == 0) {
            iprof = p;
            break;
        }
    }
    const char *primary_realm = (iprof && iprof->realm[0]) ? iprof->realm : s->realm;
    const struct ep_ext *ep = ep_lookup(ext_user, primary_realm);
    if (!ep && strcmp(primary_realm, s->realm) != 0)
        ep = ep_lookup(ext_user, s->realm);
    if (!ep) {
        llog(LOG_WARN, "sig", "resolve: queue member '%s' not in ext table", ext_user);
        return NSBC_NOENT;
    }

    if (strcmp(ep->ext_type, "external") == 0 && ep->trunk_name[0]) {
        /* --- 外部分机：走 trunk 外呼 --- */
        route_table_t *rt = s->ctx ? __atomic_load_n(&s->ctx->rt, __ATOMIC_ACQUIRE) : NULL;
        const trunk_t *tr;
        const char *caller_display;
        const char *dst_num;
        if (!rt) return NSBC_NOENT;
        tr = rt_trunk_get(rt, ep->trunk_name);
        if (!tr || !tr->enabled) {
            llog(LOG_WARN, "sig", "resolve: external ext '%s' trunk '%s' not found",
                 ext_user, ep->trunk_name);
            return NSBC_NOENT;
        }
        caller_display = ep->display_number[0] ? ep->display_number
                       : (ep->clip[0] ? ep->clip : "");
        dst_num = ep->external_number[0] ? ep->external_number
                : (fallback_num ? fallback_num : ext_user);
        if (tr->cached_sa.len > 0) {
            *dst = tr->cached_sa;
        } else if (nsbc_sa_from(dst, tr->host, tr->port, AF_UNSPEC) != NSBC_OK) {
            llog(LOG_WARN, "sig", "resolve: external ext '%s' trunk '%s' resolve fail",
                 ext_user, ep->trunk_name);
            return NSBC_NOENT;
        }
        if (out_ruri && outsz)
            snprintf(out_ruri, outsz, "sip:%s@%s:%u", dst_num, tr->host, tr->port);
        if (out_to && out_to_sz) {
            const char *dom = tr->realm[0] ? tr->realm : tr->host;
            if (caller_display[0])
                snprintf(out_to, out_to_sz, "\"%s\" <sip:%s@%s>",
                         caller_display, dst_num, dom);
            else
                snprintf(out_to, out_to_sz, "<sip:%s@%s>", dst_num, dom);
        }
        rt_acquire(rt, tr->name);
        if (call) {
            snprintf(call->rt_name, sizeof(call->rt_name), "%s", tr->name);
            /* CDR 出中继分列 + 计费归属腿=0（外部分机经 trunk 外呼） */
            snprintf(call->cdr_trunk_out, sizeof(call->cdr_trunk_out), "%s", tr->name);
            if (call->bill_inbound != 1)
                call->bill_inbound = 0;
            if (caller_display[0])
                snprintf(call->effective_caller_id_num,
                         sizeof(call->effective_caller_id_num), "%s", caller_display);
        }
        llog(LOG_INFO, "sig", "resolve: queue '%s' member '%s' EXTERNAL → "
             "trunk '%s' dst=%s display='%s'",
             qname, ext_user, tr->name, dst_num, caller_display);
        return NSBC_OK;
    }

    /* --- 内部分机：loc_query 走注册地址 ---
     * ★★ 中继呼入→队列→内部分机 realm 自环修复（对齐 dp_ext 路径）：
     *   external profile 的 INVITE 进来时 s->realm 可能不是 internal 的 realm，
     *   用 s->realm 去 loc_query 内部分机必然 miss；随后 fall through 到
     *   external 出站 → 5080↔5080 自环 → 408。
     *   此处复用函数开头已查到的 iprof/primary_realm，loc_query 先用
     *   internal realm 查，miss 再用 s->realm 兜底；命中后强制 out_prof=internal。 */
    const char *ext_realm = primary_realm;
    b2b_leg_t *target_leg = call ? &call->leg[1] : NULL;
    const char *hit_realm = NULL;
    loc_binding_t b;
    int found = 0;
    const char *try_realms[2];
    int nt = 0;
    try_realms[nt++] = ext_realm;
    if (strcmp(ext_realm, s->realm) != 0)
        try_realms[nt++] = s->realm;
    for (int ri = 0; ri < nt; ++ri) {
        char aor[256];
        loc_binding_t tb;
        int al = snprintf(aor, sizeof(aor), "%s@%s", ext_user, try_realms[ri]);
        int n = (al > 0 && al < (int)sizeof(aor))
                ? (s->loc ? loc_query(s->loc, aor, &tb, 1, nsbc_now_ms()) : 0)
                : 0;
        llog(LOG_INFO, "sig",
             "resolve: queue member '%s' loc aor=%s n=%d realm=%s",
             ext_user, aor, n, try_realms[ri]);
        if (n > 0) {
            b = tb;
            hit_realm = try_realms[ri];
            found = 1;
            break;
        }
    }
    if (!found) {
        llog(LOG_WARN, "sig",
             "resolve: queue member '%s' (internal) not registered "
             "(tried internal_realm='%s', s->realm='%s')",
             ext_user, ext_realm, s->realm);
        return NSBC_NOENT;
    }
    sig_fill_meta_from_binding(out_meta, target_leg, &b, call);
    if (sig_deliver_via_binding(dst, &b) != NSBC_OK) {
        llog(LOG_WARN, "sig", "resolve: queue member '%s' contact → no route",
             ext_user);
        return NSBC_NOENT;
    }
    /* ★ 内部分机一律走 internal profile 出站（覆盖 call->out_prof=call->prof 的默认：
     * 中继入向时那会是 external，导致从 5080 发回自己） */
    if (call && iprof)
        call->out_prof = iprof;
    if (out_ruri && outsz)
        snprintf(out_ruri, outsz, "sip:%s@%s",
                 ext_user, hit_realm ? hit_realm : s->realm);
    if (out_to && out_to_sz)
        snprintf(out_to, out_to_sz, "<sip:%s@%s>",
                 ext_user, hit_realm ? hit_realm : s->realm);
    /* ★ queue 成员也是注册分机，originate 路径（call=NULL）需填 out_meta->b_key
     * 供 b2b_originate 做 per-key 忙线检查（REQ-ORIGINATE-BUSY-001） */
    if (out_meta) {
        snprintf(out_meta->b_key, sizeof(out_meta->b_key),
                 "%s@%s", ext_user, hit_realm ? hit_realm : s->realm);
    }
    llog(LOG_INFO, "sig", "resolve: queue '%s' member '%s' INTERNAL → resolved",
         qname, ext_user);
    return NSBC_OK;
}

static int resolve_cb(b2b_call_t *call, const char *ruri, size_t ruri_len,
                      nsbc_sa_t *dst, char *out_ruri, size_t outsz,
                      char *out_to, size_t out_to_sz,
                      b2b_resolve_meta_t *out_meta, void *ud)
{
    (void)call;
    sig_runtime_t *s = (sig_runtime_t *)ud;

    /* ---- 302 follow 清理：旧 OUT 层 trunk rt_release ----
     * resolve_cb 可能被多次调用（初始 INVITE + 302 follow）。
     * 如果 call->rt_name 已有值（旧 OUT 层 rt_acquire 占了槽），
     * 先 rt_release 再继续新 resolve 路径——否则旧 trunk in_use 泄漏。 */
    route_table_t *rt_rel_302 = s->ctx ? __atomic_load_n(&s->ctx->rt, __ATOMIC_ACQUIRE) : NULL;
    if (call && call->rt_name[0] && rt_rel_302) {
        rt_release(rt_rel_302, call->rt_name);
        call->rt_name[0] = '\0';
    }

    /* 解析 R-URI 的 user/host 段 */
    char buf[URI_MAX];
    if (ruri_len >= sizeof(buf))
        ruri_len = sizeof(buf) - 1;
    memcpy(buf, ruri, ruri_len);
    buf[ruri_len] = '\0';
    size_t hlen2 = 0;
    uint16_t ignore_port = 0;
    int ip6x = 0;
    const char *h = uri_hostport(buf, ruri_len, &hlen2, &ignore_port, &ip6x);
    if (!h) {
        llog(LOG_WARN, "sig", "resolve: no host in R-URI '%s' → 404", buf);
        return NSBC_NOENT;
    }
    /* 回推 user 起点：scheme 之后到 '@' */
    const char *p = buf;
    size_t plen = ruri_len;
    if (plen >= 4 && strncasecmp(p, "sip:", 4) == 0)
        p += 4;
    else if (plen >= 5 && strncasecmp(p, "sips:", 5) == 0)
        p += 5;
    const char *at = NULL;
    for (const char *q = p; q < h; ++q) {
        if (*q == '@')
            at = q;
    }
    if (!at) {
        /* ---- FS 风格 call-url fallback ----
         * originate 命令传 FreeSWITCH 格式 `user/1001`（/ 分隔，无 @）。
         * uri_hostport 会把整个字符串当 host 返回（因为没有 @ 分隔），
         * 所以走到这里"无 user part"。这里把它重写成 SIP URI 格式
         * `1001@local_host`，然后重走整个 resolve 路径。
         * 支持格式：
         *   user/<number>         → <number>@local_host   （内部注册分机）
         *   其他未知格式 → 原逻辑 NOENT */
        char *slash = strchr(buf, '/');
        if (slash && (slash - buf == 4) && !strncmp(buf, "user", 4)) {
            /* buf = "user/1001" → 重写为 "1001@local_host" */
            const char *fs_number = slash + 1;       /* "1001" */
            size_t fs_number_len = strlen(fs_number);
            const char *fs_host = (s && s->local_host[0]) ? s->local_host
                                 : (s && s->realm[0]) ? s->realm
                                                       : "127.0.0.1";
            size_t fs_host_len = strlen(fs_host);
            size_t new_len = fs_number_len + 1 /* @ */ + fs_host_len;
            if (new_len < sizeof(buf)) {
                char *dst = buf;
                memcpy(dst, fs_number, fs_number_len); dst += fs_number_len;
                *dst++ = '@';
                memcpy(dst, fs_host, fs_host_len); dst += fs_host_len;
                *dst = '\0';
                ruri_len = new_len;
                llog(LOG_INFO, "sig", "resolve: FS call-url rewritten → '%s' (local_host=%s)",
                     buf, fs_host);
                /* 重走：h / p / at 全部重新计算 */
                h = uri_hostport(buf, ruri_len, &hlen2, &ignore_port, &ip6x);
                if (!h) {
                    llog(LOG_WARN, "sig", "resolve: FS rewrite failed, still no host → 404");
                    return NSBC_NOENT;
                }
                p = buf;
                plen = ruri_len;
                if (plen >= 4 && strncasecmp(p, "sip:", 4) == 0)
                    p += 4;
                else if (plen >= 5 && strncasecmp(p, "sips:", 5) == 0)
                    p += 5;
                at = NULL;
                for (const char *q = p; q < h; ++q) {
                    if (*q == '@')
                        at = q;
                }
                if (!at) {
                    llog(LOG_WARN, "sig", "resolve: FS rewrite failed, still no @ → 404");
                    return NSBC_NOENT;
                }
                /* 继续走下面的 user/rhost/in_domain/DB 查询逻辑 */
            } else {
                llog(LOG_WARN, "sig", "resolve: FS rewrite buffer overflow → 404");
                return NSBC_NOENT;
            }
        } else {
            llog(LOG_WARN, "sig", "resolve: no user part in R-URI '%s' → 404", buf);
            return NSBC_NOENT;
        }
    }
    char user[128];
    size_t ulen = (size_t)(at - p);
    if (ulen >= sizeof(user))
        return NSBC_NOENT;
    memcpy(user, p, ulen);
    user[ulen] = '\0';
    char rhost[128];
    if (hlen2 >= sizeof(rhost))
        return NSBC_NOENT;
    memcpy(rhost, h, hlen2);
    rhost[hlen2] = '\0';

    /* ---- 座席特征码：*70 置忙（小休）/ *71 恢复 ----
     * 仅当主叫是本域已配置分机时生效，避免外部号码误触。
     * 命中后不建 B 腿：置 local_media 让 A 腿本地接通（听到本地媒体/静音），
     * 座席挂机即可完成操作。状态立即生效，后续队列派发跳过该分机。 */
    if ((strcmp(user, "*70") == 0 || strcmp(user, "*71") == 0) &&
        call != NULL && call->orig_number[0] &&
        s->ctx && s->ctx->cq_mgr) {
        const char *caller = call->orig_number;
        if (ep_lookup(caller, s->realm) != NULL) {
            int is_pause = (strcmp(user, "*70") == 0);
            int frc = is_pause
                ? cq_ext_pause((cc_mgr_t *)s->ctx->cq_mgr, s->realm, caller,
                               CQ_EXT_REASON_BREAK)
                : cq_ext_resume((cc_mgr_t *)s->ctx->cq_mgr, s->realm, caller);
            llog(LOG_INFO, "sig", "feature %s caller=%s rc=%d",
                 is_pause ? "*70(pause)" : "*71(resume)", caller, frc);
            /* *71 对“从未置忙”的分机是幂等成功，不向话机回 404 */
            if (!is_pause && frc == NSBC_NOENT)
                frc = NSBC_OK;
            call->local_media = 1;
            if (out_ruri && outsz)
                snprintf(out_ruri, outsz, "local:feature");
            if (out_to && out_to_sz)
                snprintf(out_to, out_to_sz, "<sip:%s@%s>", caller, s->realm);
            return frc == NSBC_OK ? NSBC_OK : NSBC_NOENT;
        }
    }

    /* 本域？ host 命中监听地址或 realm 时查 Location DB */
    int in_domain = (strcmp(rhost, s->realm) == 0 ||
                     strcmp(rhost, s->local_host) == 0 ||
                     strcmp(rhost, "localhost") == 0 ||
                     strcmp(rhost, "127.0.0.1") == 0);

    /* ---- 先过 Dialplan（P0 规则表）----
     * 命中 EXT 层：dst_number 为变换后号码，target 为分机号；
     * 命中 OUT/BIZ 层：暂不支持（返回 NOENT 让上层 404）；
     * 未命中：走原有 Location DB / 字面量路径。 */
    /* §15：dp_call_t 必须填来源 profile + 源 IP
     * profile_name 优先级链：
     *   1) call->prof 已有值（INVITE 入口 sip_profile_match_src 识别）→ prof->name
     *   2) NULL → fallback "internal"（无 ACL 配置时的安全默认）
     * src_ip：从 A-leg dst 拿 sockaddr → inet_ntop 转字符串 */
    char src_ip_buf[INET6_ADDRSTRLEN] = {0};
    const char *prof_name =
        (call && call->prof && call->prof->name[0]) ? call->prof->name : "internal";
    /* 从 sockaddr 提取 IP 字符串（仅 INVITE 入口有 call） */
    if (call) {
        const struct sockaddr *sa = (const struct sockaddr *)&call->leg[0].dst;
        if (sa->sa_family == AF_INET) {
            inet_ntop(AF_INET, &((const struct sockaddr_in *)sa)->sin_addr,
                      src_ip_buf, sizeof(src_ip_buf));
        } else if (sa->sa_family == AF_INET6) {
            inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)sa)->sin6_addr,
                      src_ip_buf, sizeof(src_ip_buf));
        }
        /* AF_UNSPEC（WS 桥）→ src_ip_buf 保持空串，跳过 CIDR 检查 */
    }

    dp_call_t dcall;
    memset(&dcall, 0, sizeof(dcall));
    dcall.called = user;
    /* REQ-REC-007：主叫号从 A-leg From 头提取（"sip:user@host" 里的 user part）。
     * resolve_cb 匹配的是 INVITE Request-URI → user 是被叫；
     * From 头是来话方主叫。模板变量 {caller} 全靠这个！ */
    char caller_buf[64] = {0};
    if (call && call->leg[0].from[0]) {
        const char *from = call->leg[0].from;
        const char *colon = strchr(from, ':');
        if (colon) {
            const char *at = strchr(colon + 1, '@');
            size_t ulen = at ? (size_t)(at - colon - 1) : strlen(colon + 1);
            if (ulen >= sizeof(caller_buf)) ulen = sizeof(caller_buf) - 1;
            memcpy(caller_buf, colon + 1, ulen);
            caller_buf[ulen] = '\0';
        }
    }
    dcall.caller = caller_buf[0] ? caller_buf : "";
    dcall.perm = 0;
    dcall.profile_name = prof_name;
    dcall.src_ip = src_ip_buf[0] ? src_ip_buf : NULL;
    dcall.call_key = call;    /* REQ-DP-APP-001：传 b2b_call_t* 给 app_chain 执行上下文 */

    dp_result_t dres;
    int dp_rc = dp_execute(&s->dp_ctx, &dcall, &dres);
    int dp_ok = dp_rc == NSBC_OK;
    int dp_layer = dp_ok ? (int)dres.layer : -1;

    /* REQ-SEC-006：dialplan 规则命中标记存进 b2b_call_t。
     * dp_ok=0 (NSBC_ERR) → 全规则走完无人认领 → 扫号/未知来源 → b2b_emit_cdr
     *   会把 is_malicious=1 + threat_reason="No matching dialplan rule"
     * dp_ok=1 (NSBC_OK) → 命中规则 → 合法业务。
     * PERM_DENIED 不走这里（直接 silent drop return 了，call 甚至没创建）。 */
    if (call) {
        call->dp_matched = dp_ok ? 1 : 0;
        call->dp_rule_name[0] = '\0';  /* rule_name 可事后从 rule_id 反查，先留空 */
        /* 命中规则 id 落进 call → CDR rule_id（0 = 未命中，落库转 NULL）。
         * 只在命中时覆盖：预匹配（b2bua.c dp_precheck）已经记过 rule_id，
         * 内部分机互拨的完整 resolve 可能不再走规则匹配，不能用 0 抹掉它。 */
        if (dp_ok) call->dp_rule_id = dres.rule_id;
    }

    /* ---- 第一优先级：rule 级 CIDR reject + dp ACL perm 不足 ----
     * dp_execute 内部遍历 rule 时先 profile 匹配、再 rule 内嵌 CIDR 白名单、
     * 再 pattern match；全部 rule 被 CIDR reject 或 perm 不足 → PERM_DENIED
     * 这里先 return —— 未知 IP 连 resolve 后续都不该进（caller 分机校验也不跑）。*/
    if (dp_rc == NSBC_PERM_DENIED) {
        llog(LOG_NOTICE, "sig",
             "dp PERM_DENIED user=%s rhost=%s perm=%d → silent drop",
             user, rhost, dcall.perm);
        return NSBC_PERM_DENIED;
    }

    /* ---- 第二优先级：internal profile 主叫分机合法性 ----
     * 只在 CIDR 放行之后（第一优先级）才跑。CIDR 已拦掉陌生源，剩下的
     * 内部分机必须是 endpoints 表里注册过的有效分机（防未注册分机盗用
     * trunk 出中继）。external profile 主叫由运营商保证，跳过。
     * 校验失败同样 PERM_DENIED → b2bua silent drop，与 CIDR 拦截保持一致。
     * caller 为空（From 头解析异常）也当作非法 → PERM_DENIED，防伪造主叫。
     *
     * ★ realm 用当前 INVITE R-URI 的 host（rhost）—— 这才是租户标识。
     * 1004 注册在 realm=a.com，INVITE To=1002@a.com → rhost=a.com
     * → ep_lookup(1001, "a.com") 命中。之前错误用 s->realm（全局 nsbc.local）→ miss。
     * 兜底：如果 rhost 是 IP / localhost 等非租户 host，回退 s->realm。 */
    const char *check_realm = rhost;
    if (!rhost[0] || strcmp(rhost, "localhost") == 0 ||
        strcmp(rhost, "127.0.0.1") == 0)
        check_realm = s->realm;
    if (strcmp(prof_name, "internal") == 0) {
        /* call==NULL 是 originate（OAM/API 发起）——caller 由大括号块显式指定，
         * 不依赖 SIP From 头，跳过 endpoints 合法性校验与活跃注册检查。 */
        if (call) {
            if (!caller_buf[0]) {
                llog(LOG_NOTICE, "sig",
                     "caller VALIDATION_FAIL caller=(empty) realm=%s profile=internal → PERM_DENIED (silent drop)",
                     check_realm);
                return NSBC_PERM_DENIED;
            }
            /* ★ REQ-FORCE-REG-001：force_register_ok=1 时跳过 ep_lookup + loc_query。
             * force_register_ok 是调试开关（YAML 一行跳过所有 REGISTER auth 检查），
             * 但之前只跳过注册路径——注册成功后 INVITE 进来 signaling 层的主叫验证
             * 还会查 Rust 侧 endpoints 表 + location 表。
             * force_register_ok 场景下 endpoints 表可能为空（分机只注册过、没在 Web 管理创建）→
             * ep_lookup 返回 NULL → PERM_DENIED → silent drop → 客户端"错误网关"。
             * loc_query 同理——虽然 force_register_ok 让 loc_add 成功了，但也跳过它保持语义一致。 */
            int force_ok = (s->force_register_ok != 0) ? 1 : 0;
            if (!force_ok) {
                const struct ep_ext *ep = ep_lookup(caller_buf, check_realm);
                if (!ep) {
                    llog(LOG_NOTICE, "sig",
                         "caller VALIDATION_FAIL caller=%s realm=%s profile=internal → PERM_DENIED (silent drop)",
                         caller_buf, check_realm);
                    return NSBC_PERM_DENIED;
                }
                /* ★ 2026-10-17：internal profile 主叫必须有活跃注册。
                 * nsbcd 重启后 location 表清空，但 endpoints 表还在 → 未注册分机
                 * 也能呼叫。loc_query 返回 0 条活跃绑定 = 未注册 → PERM_DENIED。
                 * external profile (auth_calls=0) 跳过——运营商保证合法性。 */
                if (s->loc) {
                    char caller_aor[LOC_AOR_MAX];
                    snprintf(caller_aor, sizeof(caller_aor), "%s@%s",
                             caller_buf, check_realm);
                    loc_binding_t dummy;
                    int n = loc_query(s->loc, caller_aor, &dummy, 1, nsbc_now_ms());
                    if (n == 0) {
                        llog(LOG_NOTICE, "sig",
                             "caller NOT_REGISTERED caller=%s realm=%s aor=%s profile=internal → PERM_DENIED (silent drop)",
                             caller_buf, check_realm, caller_aor);
                        return NSBC_PERM_DENIED;
                    }
                }
            } else {
                static unsigned skc_sig = 0;
                if (skc_sig++ % 256 == 0) {
                    llog(LOG_DEBUG, "sig",
                         "force_register_ok=1 → skip ep_lookup+loc_query caller=%s realm=%s",
                         caller_buf, check_realm);
                }
            }
        }
    }

    llog(LOG_INFO, "sig", "resolve: user=%s rhost=%s prof=%s src_ip=%s in_domain=%d dp_hit=%d layer=%d target=%s",
         user, rhost, prof_name,
         dcall.src_ip ? dcall.src_ip : "-",
         in_domain, dp_ok, dp_layer,
         dp_ok ? dres.target : "(none)");
    /* REQ-REC-003：dialplan 命中 recording action → 启停录音会话
     * 幂等：recording_apply_dp_action 内部对已 start / 已 stop 都是 no-op，
     * 所以 resolve_cb 被多次调用（初始 INVITE + 302 follow）也安全 */
    if (dp_ok && dres.rec_action != 0 && s->ctx->rec_mgr && call) {
        recording_apply_dp_action(s->ctx->rec_mgr, dres.rec_action,
                                  call->leg[0].callid, "dialplan",
                                  dres.rec_path_template,
                                  dres.rec_fmt,
                                  dcall.caller, dcall.called,
                                  NULL, 0);
        /* REQ-REC-006：start 成功后反查两个分腿 sess → 存 call->rec[0] 和 call->rec[1]
         * bridge.rec_feed_fn wrapper 从 call_key 拿 call->rec[leg] 喂对应 sess。
         * Advisor 2026-10-01l：__atomic_store_n(__ATOMIC_RELEASE) 配对
         * rec_feed_wrapper 的 __ATOMIC_ACQUIRE，保证跨线程可见。 */
        if (dres.rec_action == 1 && call->leg[0].callid[0]) {
            for (int leg = 0; leg < 2; ++leg) {
                rec_sess_t *sess = recording_find_by_callid(call->leg[0].callid, leg);
                if (sess) {
                    __atomic_store_n((void **)&call->rec[leg], sess, __ATOMIC_RELEASE);
                    llog(LOG_INFO, "sig", "rec bind leg=%d sess=%p callid=%s", leg, sess, call->leg[0].callid);
                }
            }
            /* ★ late-start / auto-start 录像统一在这里补建视频转码节点：
             * bridge_plan_video_recording 内部幂等（sig 签名查重），
             * bridge_confirm 早期已跑过一次，这里再调会跳过已建好的实例；
             * 但 late-start 场景下 call->rec[side] 刚 atomic_store，
             * 此时就能正确建 rec_xcode（之前 rs=NULL 导致规划块跳过）。
             * early-start 场景（dialplan 自动录像）：此时 neg_v_* 可能还未就绪，
             * bridge_confirm 之后会再次调到，幂等跳过已建节点。 */
            if (s->bridge) {
                int rc = bridge_plan_video_recording(s->bridge, call);
                if (rc != NSBC_OK) {
                    llog(LOG_WARN, "sig",
                         "rec_video_plan callid=%s rc=%d (may retry after bridge_confirm)",
                         call->leg[0].callid, rc);
                } else {
                    llog(LOG_INFO, "sig",
                         "rec_video_plan callid=%s done", call->leg[0].callid);
                }
            }
        }
    }
    /* REQ-PBX-DP-003：DP 层主叫 CLIP 改写 → 直接写 b2b_call_t.clip
     * （零编译风险：不改 b2b_resolve_fn 签名，走 call 字段通道） */
    if (dp_ok && dres.clip[0] && call) {
        snprintf(call->clip, sizeof(call->clip), "%s", dres.clip);
    }
    /* REQ-DP-SIP-001：整个 SIP 头重写容器全量透传（dp_result_t.hdr_rw → b2b_call_t.hdr_rw） */
    if (dp_ok && call) {
        call->hdr_rw = dres.hdr_rw;
        /* legacy：call.hdr_rw.sip_from_uri 为空但 clip 非空 → 用 clip 填 sip_from_uri
         * （b2b_apply_hdr_rewrite 内部优先级 sip_invite_from > sip_from_uri > clip_from > clip_from_clip，
         * 这里不抢优先级，只让 clip 也能被新框架消费） */
        if (dres.clip[0] && !call->hdr_rw.sip_from_uri[0])
            snprintf(call->hdr_rw.sip_from_uri, sizeof(call->hdr_rw.sip_from_uri),
                     "sip:%s", dres.clip);
        /* REQ-MEDIA-DP-001：拨号规则级媒体模式透传到 b2b_call → media_bridge */
        call->media_mode = dres.media_mode;
    }
    /* ★ 3GPP IMS 协议特性 dialplan route 级强制覆盖透传（三态 0/1/2） */
    if (dp_ok && call) {
        call->force_prack        = dres.force_prack;
        call->force_precondition = dres.force_precondition;
        call->force_timer        = dres.force_timer;
        call->force_gruu         = dres.force_gruu;
        /* REQ-DP-TIMEOUT-001：dialplan 规则级 timeout override → b2b_call */
        if (dres.sched_hangup_s > 0)
            call->sched_hangup_ms_override = (int)dres.sched_hangup_s * 1000;
        if (dres.originate_call_timeout_s > 0)
            call->originate_call_timeout_ms_override = (int)dres.originate_call_timeout_s * 1000;
    }
    /* 计费配置：命中规则的呼出账户 + 费率组 → b2b_call（CDR 事件透传给 billing）
     * 呼入通话（账户来自入中继）不被规则覆盖（一单单账）。 */
    if (dp_ok && call && call->bill_inbound != 1) {
        snprintf(call->bill_account, sizeof(call->bill_account), "%s",
                 dres.billing_account);
        call->bill_rate_plan_id = dres.rate_plan_id;
    }
    /* FreeSWITCH 风格精细化主叫覆盖：origination_caller_id_number/name 透传
     * orig_caller_id_num 只填 user part，host 在 b2bua.c From 构造时根据 trunk 自动补 */
    if (dp_ok && call) {
        if (dres.orig_caller_id_num[0])
            snprintf(call->orig_caller_id_num, sizeof(call->orig_caller_id_num), "%s", dres.orig_caller_id_num);
        if (dres.orig_caller_id_name[0])
            snprintf(call->orig_caller_id_name, sizeof(call->orig_caller_id_name), "%s", dres.orig_caller_id_name);
    }
    /* REQ-PBX-DP-003：号码变换追溯 → call.dst_number
     * （handle_new_invite b->to/b->ruri 用变换后的号码，但 CDR 需要原始号码追溯变换链）
     * ★ orig_number 在 b2bua.c handle_new_invite 里从 From header 提取（主叫），
     *   这里只设 dst_number（被叫）。之前错用 R-URI user 覆盖 orig_number →
     *   呼叫表显示 caller=1001 callee=1001，两个都是被叫。 */
    if (call) {
        if (dp_ok && dres.dst_number[0]) {
            snprintf(call->dst_number, sizeof(call->dst_number), "%s",
                     dres.dst_number);
        } else {
            /* 未命中 DP 号码变换：变换后号码 = 原始号码（R-URI user） */
            snprintf(call->dst_number, sizeof(call->dst_number), "%s", user);
        }
        /* B 腿出站 Profile：根据 dp_layer 决定
         *   EXT/BIZ/未命中 DP → call->prof（内部分机/队列，走 A 腿 profile 出站）
         *   OUT → external profile（中继/域外，走 external 出站）
         * 302 follow 会再次调 resolve，这里每次都重算覆盖 */
        call->out_prof = call->prof;  /* 默认走 A 腿 profile */
        if (dp_ok && dres.layer == DP_LAYER_OUT) {
            /* 找 external profile：先按名字 "external" 精确匹配，
             * 找不到就跳过 call->prof 取第一个 enabled 的。
             * 只有 internal/external 两个 profile 的场景下，跳过 internal 就是 external */
            sip_profile_t *found = NULL;
            sip_profile_t *first_other = NULL;
            for (unsigned i = 0; i < sip_profile_count(); ++i) {
                sip_profile_t *p = sip_profile_at(i);
                if (!p || !p->enabled) continue;
                if (p == call->prof) continue;
                if (strcasecmp(p->name, "external") == 0) {
                    found = p;
                    break;
                }
                if (!first_other) first_other = p;
            }
            call->out_prof = found ? found : (first_other ? first_other : call->prof);
            llog(LOG_INFO, "sig", "resolve: out_prof → %s (layer=OUT)",
                 call->out_prof ? call->out_prof->name : "(null)");
        }
        /* REQ-ARCH-015 per-key 并发跟踪：预填 call->b_key
         * EXT 层 → AoR "target@realm"（dp_result.target 就是分机 user，无组名歧义）；
         * OUT 层 → 延后到 rt_select 成功之后用 tr->name（dres.target 可能是组名）；
         * 未命中 DP → 空字符串（字面量直连，无 per-key 限制） */
        call->b_key[0] = '\0';
        if (dp_ok && dres.layer == DP_LAYER_EXT) {
            snprintf(call->b_key, sizeof(call->b_key), "%s@%s",
                     dres.target, s->realm);
        }
        /* OUT 层 b_key 在 OUT resolve 路径里 rt_select 成功后填 tr->name */
    }
    /* ★ 会议：dialplan target="conference:<room>[@<profile>]" 命中 →
     * 单腿本地媒体（无 B 腿），b2bua 在 bridge_local_start 成功后接入
     * conf_engine。房间必须在 Web 管理面创建并已下发（conference.reload）。
     * 锁定/满员在此直接拒绝，避免先 200 OK 再拆线。 */
    if (dp_ok && !strncmp(dres.target, "conference:", 11)) {
        char croom[CONF_NAME_MAX], cprof[16], cpin[CONF_PIN_MAX];
        const conf_room_t *cfg;
        /* 会议接入依赖 A 腿的 b2b_call_t（local_media + 成员表）。
         * OAM/API originate 走 call==NULL 的纯解析路径，当前不支持直接外呼
         * 到会议 target（外呼入会需要 conf_set_dial_fn 专用路径），明确拒绝
         * 而不是返回一个无法使用的 out_ruri。 */
        if (!call) {
            llog(LOG_WARN, "sig",
                 "resolve: conference target='%s' 需要呼入上下文（originate 暂不支持）",
                 dres.target);
            return NSBC_NOTSUP;
        }
        if (conf_url_parse(dres.target, croom, sizeof(croom), cprof,
                           sizeof(cprof), cpin, sizeof(cpin)) != NSBC_OK)
            return NSBC_PROTO;
        cfg = conf_room_get_by_name(conf_global(), croom);
        if (!cfg) {
            llog(LOG_WARN, "sig",
                 "resolve: conference room '%s' 未配置（Web 管理面未同步？）",
                 croom);
            return NSBC_NOENT;
        }
        if (cfg->locked)
            return NSBC_BUSY;
        if (call) {
            call->local_media = 1;
            snprintf(call->conf_room, sizeof(call->conf_room), "%s", croom);
            snprintf(call->conf_profile, sizeof(call->conf_profile), "%s",
                     cprof[0] ? cprof : "default");
            /* PIN 优先级：app_chain 的 conference data 已给出的 PIN 不被
             * target 里缺失的 PIN 覆盖（两种入口可混用）。 */
            if (cpin[0])
                snprintf(call->conf_pin, sizeof(call->conf_pin), "%s", cpin);
        }
        if (out_ruri && outsz)
            snprintf(out_ruri, outsz, "%s", dres.target);
        if (out_to && out_to_sz)
            snprintf(out_to, out_to_sz, "%s", dres.target);
        llog(LOG_INFO, "sig",
             "resolve: conference room=%s profile=%s → 单腿本地媒体",
             croom, cprof[0] ? cprof : "default");
        return NSBC_OK;
    }
    /* ★ 单腿本地媒体（AI 内循环）：dialplan target="local:..." 命中 →
     * 不查注册、不建 B 腿，A 腿本地接通；b2bua 见 call->local_media 走
     * "直接 200 OK + media_bridge 单腿 relay" 分支。
     * 典型：app_chain=[{"app":"ai"}]，target="local:ai"。 */
    if (dp_ok && !strncmp(dres.target, "local:", 6)) {
        if (call) call->local_media = 1;
        if (out_ruri && outsz)
            snprintf(out_ruri, outsz, "%s", dres.target);
        if (out_to && out_to_sz)
            snprintf(out_to, out_to_sz, "%s",
                     dres.dst_number[0] ? dres.dst_number : dres.target);
        llog(LOG_INFO, "sig",
             "resolve: local_media target=%s → A 腿本地接通（无 B 腿）",
             dres.target);
        return NSBC_OK;
    }
    if (dp_ok && dres.layer == DP_LAYER_EXT) {
        /* target 空 = 不改写被叫（Internal 分机对打场景，变换后号码直达）；
         * target 非空 = 显式指定目标分机/业务号（如 "extension:<n>"）。
         *
         * ★★ 中继呼入 → 本地分机 自环修复（根因）：
         *   中继是从 external 进来的，s->realm 是 external/中继域；而内部分机
         *   一律注册在 internal profile。用 s->realm 去查 1012 必然 miss，旧逻辑
         *   随后 fall through 到 external 出站，把 INVITE 发到本机 external 口
         *   （39.105.3.177:5080）→ 5080↔5080 自环、端到端 408。
         *   此处改为：剥离 "extension:" 前缀；固定用 internal profile 的 realm
         *   做 AoR 查询；命中后强制 out_prof=internal；显式目标未注册直接 404，
         *   绝不 fall through 到 external/自身。 */
        const char *ext_user = dres.target[0] ? dres.target : dres.dst_number;
        if (!strncmp(ext_user, "extension:", 10))
            ext_user += 10;
        /* ★ 产品把 target 存成字面量 "extension:"（号码在 dst_number 里），
         * 剥前缀后为空时回落到被叫号码（如 dst_number='1012'）。 */
        if (!ext_user[0])
            ext_user = dres.dst_number;
        /* 显式目标（EXT 规则里写了 target）未注册时直接 404；空 target 的分机
         * 对打保持旧的 fall through 行为。 */
        int explicit_ext = (dres.target[0] != '\0');
        /* 找 internal profile（内部分机的归属 profile） */
        sip_profile_t *iprof = NULL;
        for (unsigned i = 0; i < sip_profile_count(); ++i) {
            sip_profile_t *p = sip_profile_at(i);
            if (p && p->enabled && strcasecmp(p->name, "internal") == 0) {
                iprof = p;
                break;
            }
        }
        const char *ext_realm = (iprof && iprof->realm[0]) ? iprof->realm
                                                           : s->realm;
        if (ext_user[0]) {
            /* 先按 internal realm 查；若与入向 realm 不同再兜底查一次 */
            const char *try_realms[2];
            int nt = 0;
            try_realms[nt++] = ext_realm;
            if (strcmp(ext_realm, s->realm) != 0)
                try_realms[nt++] = s->realm;
            for (int ri = 0; ri < nt; ++ri) {
                char aor[256];
                int al = snprintf(aor, sizeof(aor), "%s@%s", ext_user,
                                  try_realms[ri]);
                loc_binding_t b;
                int n = (al > 0 && al < (int)sizeof(aor))
                        ? loc_query(s->loc, aor, &b, 1, nsbc_now_ms()) : 0;
                llog(LOG_INFO, "sig", "resolve: dp_ext target=%s aor=%s loc_n=%d contact=%s",
                     ext_user, aor, n, n > 0 ? b.contact : "(none)");
                if (n > 0) {
                    /* 统一 loc_binding → meta + leg 字段（含 IMS Service-Route）
                     * call != NULL → 直接填 call->leg[1]（向后兼容旧路径）
                     * out_meta != NULL → 同时填 resolve_meta（originate 模式必需） */
                    b2b_leg_t *target_leg = call ? &call->leg[1] : NULL;
                    sig_fill_meta_from_binding(out_meta, target_leg, &b, call);

                    /* 统一 loc_binding → dst 路由决策（消除 WS vs 传统 SIP 重复） */
                    if (sig_deliver_via_binding(dst, &b) == NSBC_OK) {
                        const char *route_contact =
                            (b.nat_detected && b.public_contact[0])
                            ? b.public_contact : b.contact;
                        ruri_from_contact(route_contact, out_ruri, outsz);
                        if (out_to && out_to_sz)
                            snprintf(out_to, out_to_sz, "<sip:%s@%s>",
                                     ext_user, try_realms[ri]);
                        /* ★ 内部分机一律走 internal profile 出站（覆盖
                         * call->out_prof=call->prof 的默认：中继入向时那会是
                         * external，导致从 5080 发回自己） */
                        if (call && iprof)
                            call->out_prof = iprof;
                        /* ★ REQ-ORIGINATE-BUSY-001：originate 路径（call=NULL）
                         * 也必须填 out_meta->b_key，否则 b2b_originate 里
                         * c->b_key 为空、perkey 检查不生效 → 目标分机已在通话
                         * 时仍会发新 INVITE 打断现有通话。
                         * 只对 loc_binding 命中的注册分机填 b_key，trunk/literal
                         * 路径不填（保持 trunk 多并发不受限）。 */
                        if (out_meta) {
                            snprintf(out_meta->b_key, sizeof(out_meta->b_key),
                                     "%s@%s", ext_user, try_realms[ri]);
                        }
                        /* 直呼分机：登记忙线，队列派发时跳过正在振铃/通话的分机 */
                        if (call && s->ctx && s->ctx->cq_mgr)
                            cq_ext_mark_busy((cc_mgr_t *)s->ctx->cq_mgr, call,
                                             try_realms[ri], ext_user);
                        return NSBC_OK;
                    }
                    /* deliver 失败 → 继续尝试下一个 realm / 最终 404 */
                }
            }
        }
        if (explicit_ext && !in_domain) {
            /* ★ 仅“外部/中继入向（in_domain=0）”才硬 404：
             * 防止中继呼入→未注册分机时 fall through 到 external/自身造成
             * 5080↔5080 自环。内部发起的对打（in_domain=1）必须保留 fall
             * through —— 分机可能只在 endpoints 表有效（loc_db 无 binding），
             * 由后续通用解析（ep_lookup / 原 user 查表）兜底。 */
            llog(LOG_WARN, "sig",
                 "resolve: extension '%s' 未在 internal(realm=%s) 注册 → 404",
                 ext_user, ext_realm);
            return NSBC_NOENT;
        }
        /* 非显式 target（如空 target 的分机对打）：保持原兜底逻辑 */
        llog(LOG_WARN, "sig", "resolve: dp_ext target %s@%s unregistered, "
             "fall through to location lookup", ext_user, ext_realm);
    }

    /* ---- DP_LAYER_BIZ queue:（REQ-PBX-CC-002 外部分机振铃）----
     * target="queue:xxx" → 剥前缀拿 queue name → 按策略选一个成员
     * → ep_lookup 判断 internal/external 分别路由。
     *
     * Phase 1：cq_pick_member 选路（leastrecent/roundrobin/fewestcalls），
     *   过滤未注册/忙线/置忙成员并在选中瞬间原子占位；全部不可用时回
     *   NSBC_BUSY（b2bua 回 486），不回退 members[0]。
     *   internal → loc_query → 注册地址
     *   external → rt_trunk_get → trunk 外呼
     * agent_pool / cc_mgr 可能未初始化（NULL）时返回 NOENT。 */
    if (dp_ok && dres.layer == DP_LAYER_BIZ &&
        !strncmp(dres.target, "queue:", 6)) {
        const char *qname = dres.target + 6;
        cc_mgr_t *mgr = s->ctx ? (cc_mgr_t *)s->ctx->cq_mgr : NULL;
        if (!mgr) {
            llog(LOG_WARN, "sig", "resolve: queue '%s' → cq_mgr not ready, skip", qname);
            return NSBC_NOENT;
        }
        /* Phase 2 多租户：cq_get 用呼入 SIP realm 作为 tenant 匹配 ----
         * s->realm 即租户名（tenant_name），来自 INVITE realm 字段；
         * queue_table_reload_json 从 Rust sync.rs 收到的 JSON 已用 tenant_name
         * 存 slot.q.tenant（如 "nsbc.local"、"acme.com"）。
         * slot_find 仍保留空串 wildcard fallback（Rust 未 reload 的过渡期）。 */
        const char *caller_tenant = (s && s->realm[0]) ? s->realm : "";
        /* ★ P1-23 FIX: 用 cq_get_copy 锁内值拷贝，避免持有内部指针期间被
         * reload swap-remove。q 在栈上，生命周期覆盖后续 ~70 行完整 resolve。 */
        cq_queue_t qcopy;
        memset(&qcopy, 0, sizeof(qcopy));
        int q_rc = cq_get_copy(mgr, caller_tenant, qname, &qcopy);
        const cq_queue_t *q = (q_rc == 0) ? &qcopy : NULL;
        if (!q || !q->enabled || q->n_members <= 0) {
            llog(LOG_WARN, "sig",
                 "resolve: queue '%s' (tenant='%s') not found/disabled/empty "
                 "[mgr=%s q=%s enabled=%d members=%d]",
                 qname, caller_tenant, mgr ? "ok" : "null",
                 q ? "found" : "missing",
                 q ? (int)q->enabled : -1, q ? q->n_members : -1);
            return NSBC_NOENT;
        }
        /* Phase 1：按队列策略选成员（leastrecent/roundrobin/fewestcalls），
         * 过滤未注册/忙线/置忙成员，并在选中瞬间原子占位（防止并发重复派发）。
         * 呼叫结束时在 sig_on_end_cb 结算统计并释放占用。 */
        char picked_ext[AGENT_EXT_MAX];
        memset(picked_ext, 0, sizeof(picked_ext));
        int prc = cq_pick_member(mgr, caller_tenant, qname,
                                 (uint32_t)(nsbc_now_ms() & 0xffffffffu),
                                 q_member_avail_cb, s, call,
                                 picked_ext, sizeof(picked_ext));
        if (prc != 0) {
            /* 3.3：全部成员忙线/置忙/未注册 → 入队等待，不再直接 486。
             * max_wait_s<=0 表示该队列关闭排队，保持原 486 语义。 */
            cq_waiter_t w;
            char moh[192];
            int erc;
            /* 无呼叫上下文（originate）或已入队（重复 resolve）不能入队：
             * waiter 以 call_key 定位，NULL/重复会产生无法派发的僵尸项。 */
            if (call == NULL) {
                llog(LOG_WARN, "sig",
                     "resolve: queue '%s' all busy, no call ctx → 486", qname);
                return NSBC_BUSY;
            }
            if (call->queue_wait)
                return NSBC_QUEUED;
            if (!mgr || !q || q->max_wait_s <= 0) {
                llog(LOG_WARN, "sig",
                     "resolve: queue '%s' (tenant='%s') no available member "
                     "(all busy/paused/unregistered) → 486",
                     qname, caller_tenant);
                return NSBC_BUSY;
            }
            memset(&w, 0, sizeof(w));
            w.call_key = call;
            w.priority = 0;
            w.enqueue_ms = nsbc_now_ms();
            if (call) {
                snprintf(w.cli, sizeof(w.cli), "%s",
                         call->effective_caller_id_num[0]
                             ? call->effective_caller_id_num : call->orig_number);
                /* 跨线程派发用 callid 重查呼叫（call_key 可能在 tick 间被释放） */
                snprintf(w.callid, sizeof(w.callid), "%s", call->leg[0].callid);
            }
            erc = cq_enqueue(mgr, caller_tenant, qname, w);
            if (erc != NSBC_OK) {
                llog(LOG_WARN, "sig",
                     "resolve: queue '%s' enqueue failed rc=%d → 486", qname, erc);
                return NSBC_BUSY;
            }
            snprintf(moh, sizeof(moh), "%s", q->moh_wav);
            if (call) {
                snprintf(call->queue_tenant, sizeof(call->queue_tenant), "%s",
                         caller_tenant);
                snprintf(call->queue_name, sizeof(call->queue_name), "%s", qname);
                snprintf(call->queue_moh, sizeof(call->queue_moh), "%s", moh);
                /* 注意：不要在这里置 queue_wait=1。b2b_queue_hold 以
                 * queue_wait==0 作为“首次进入”条件，提前置位会让它幂等返回，
                 * 183/MoH/relay 全部不会建立。由 b2b_queue_hold 内统一置位。 */
            }
            llog(LOG_INFO, "sig",
                 "resolve: queue '%s' (tenant='%s') no available member → QUEUED "
                 "(max_wait=%ds moh='%s')",
                 qname, caller_tenant, q ? q->max_wait_s : 0, moh);
            return NSBC_QUEUED;
        }
        {
            const char *ext_user = picked_ext;
            /* 忙线占位 + 归属登记已在 cq_pick_member 内原子完成（抢占失败会顺延），
             * 呼叫结束由 sig_on_end_cb → cq_settle_call 释放。 */
            llog(LOG_INFO, "sig", "resolve: queue '%s' → member '%s' "
                 "(strategy=%d rc=%d total=%d)",
                 qname, ext_user, q ? (int)q->strategy : -1, prc,
                 q ? q->n_members : 0);
            return sig_route_queue_member(s, call, ext_user,
                                          dres.dst_number, dst,
                                          out_ruri, outsz, out_to, out_to_sz,
                                          out_meta, qname);
        }
    }

    if (dp_ok && dres.layer == DP_LAYER_OUT) {
        /* ---- 先拦截 sip: / sips: 字面量直连（不依赖 route_table）----
         * 让测试/运维可以临时用 dialplan target='sip:10.0.0.25:5080' 直接出站，
         * 不用先在 Web UI 建 trunk。uri_to_sa 已在本文件定义，直接复用。 */
        if (!strncmp(dres.target, "sip:", 4) || !strncmp(dres.target, "sips:", 5)) {
            size_t tlen = strlen(dres.target);
            if (uri_to_sa(dres.target, tlen, dst) != NSBC_OK) {
                llog(LOG_WARN, "sig", "dp out literal: bad sip URI '%s'", dres.target);
                return NSBC_INVAL;
            }
            /* out_ruri：dp target 已经是完整 SIP URI（sip:user@host:port），
             * 直接拷贝即可。如果有 dst_number 变换，替换 user part */
            if (out_ruri && outsz) {
                /* 找 dres.target 里 scheme 之后的 @ 位置 */
                const char *body_start = dres.target;
                const char *scheme_end = NULL;
                if (!strncmp(body_start, "sip:", 4)) { scheme_end = body_start + 4; }
                else if (!strncmp(body_start, "sips:", 5)) { scheme_end = body_start + 5; }
                if (scheme_end) {
                    const char *at = strchr(scheme_end, '@');
                    /* ★ 2026-11-17 修复：dialplan 可能把完整 target URI 作为 dst_number，
                     * 此时 dst_number 包含 ':' 或 '@'，不是纯 user part —— 直接 memcpy target。 */
                    int dst_is_pure_user = dres.dst_number[0] &&
                        !strchr(dres.dst_number, ':') && !strchr(dres.dst_number, '@');
                    if (at && dst_is_pure_user) {
                        /* 有 dst_number 变换 → 替换 user part */
                        size_t user_len = strlen(dres.dst_number);
                        size_t rest_len = strlen(at);  /* @host:port */
                        size_t prefix_len = (size_t)(scheme_end - dres.target);
                        size_t total = prefix_len + user_len + rest_len;
                        if (total >= outsz) return NSBC_NOMEM;
                        memcpy(out_ruri, dres.target, prefix_len);
                        memcpy(out_ruri + prefix_len, dres.dst_number, user_len);
                        memcpy(out_ruri + prefix_len + user_len, at, rest_len + 1); /* +1 含 NUL */
                    } else {
                        /* 无有效 dst_number 变换 → 直接拷贝完整 target */
                        if (tlen >= outsz) return NSBC_NOMEM;
                        memcpy(out_ruri, dres.target, tlen + 1);
                    }
                } else {
                    if (tlen >= outsz) return NSBC_NOMEM;
                    memcpy(out_ruri, dres.target, tlen + 1);
                }
            }
            /* out_to：<sip:<变换后被叫>@<host>> */
            if (out_to && out_to_sz) {
                size_t hlen = 0; uint16_t port = 0; int ip6 = 0;
                const char *h = uri_hostport(dres.target, tlen, &hlen, &port, &ip6);
                if (h && hlen > 0) {
                    char host[128];
                    if (hlen >= sizeof(host)) return NSBC_INVAL;
                    memcpy(host, h, hlen); host[hlen] = '\0';
                    /* ★ 同样用纯 user 判断 */
                    const char *pure_user = dres.dst_number;
                    if (pure_user[0] && (strchr(pure_user, ':') || strchr(pure_user, '@')))
                        pure_user = user;  /* dst_number 是完整 URI 不是 user */
                    int n = snprintf(out_to, out_to_sz, "<sip:%s@%s>",
                                     pure_user[0] ? pure_user : user, host);
                    if (n < 0 || (size_t)n >= out_to_sz) return NSBC_NOMEM;
                }
            }
            if (call) snprintf(call->b_key, sizeof(call->b_key), "literal:%s", dres.target);
            llog(LOG_INFO, "sig", "dp out literal: %s → %s", user, dres.target);
            return NSBC_OK;
        }

        /* ---- DP_LAYER_OUT 中继选路（REQ-PBX-ROUTE-002）----
         * dres.target = trunk name（dialplan rule 配置的中继名，cfg 格式：
         *   "match_pattern:2:trunk_name[:strip][:add_prefix]"）。
         * rt_trunk_get → trunk_t → 构造 dst_sa + out_ruri + out_to。 */
        route_table_t *rt = s->ctx ? __atomic_load_n(&s->ctx->rt, __ATOMIC_ACQUIRE) : NULL;
        if (!rt) {
            llog(LOG_WARN, "sig", "dp out route: route_table NULL");
            return NSBC_NOENT;
        }
        const trunk_t *tr = NULL;
        /* ---- Advisor 2026-10-01k：dialplan target 可能是组名或单 trunk ----
         * 优先 rt_select（组选路，内置 max_channels 检查 + 熔断跳过），
         * rt_select 返回 NULL（target 不是组名）时 fallback rt_trunk_get。 */
        /* Advisor 2026-10-12m：剥 OUT 层前缀（gateway:/trunk:/route:）
         * dp_infer_layer_from_target 用前缀判断 layer，但 rt_select / rt_trunk_get
         * 按纯名字精确匹配——所以这里统一剥掉前缀后再查 */
        const char *lookup = dres.target;
        if (!strncmp(lookup, "gateway:", 8)) lookup += 8;
        else if (!strncmp(lookup, "trunk:", 6)) lookup += 6;
        else if (!strncmp(lookup, "route:", 6)) lookup += 6;

        if (call && call->leg[0].from[0]) {
            tr = rt_select(rt, lookup, call->leg[0].from, 0);
        } else {
            tr = rt_select(rt, lookup, NULL, 0);
        }
        if (!tr) tr = rt_trunk_get(rt, lookup);
        if (!tr) {
            llog(LOG_WARN, "sig", "dp out route: trunk '%s' (raw='%s') not found in route_table",
                 lookup, dres.target);
            return NSBC_NOENT;
        }
        if (!tr->enabled) {
            llog(LOG_WARN, "sig", "dp out route: trunk '%s' disabled", tr->name);
            return NSBC_NOENT;
        }
        if (!rt_is_open(rt, tr->name)) {
            llog(LOG_WARN, "sig", "dp out route: trunk '%s' circuit-broken", tr->name);
            return NSBC_NOENT;
        }
        /* Advisor 2026-10-01l：DNS 预解析加速 OUT 选路
         * trunk_t.cached_sa 在 rt_trunk_add 时预解析（配置加载线程）；
         * len>0 表示预解析成功 → 直接 memcpy 到 dst（零阻塞）；
         * len==0 表示预解析失败（动态 DNS）→ fallback 阻塞 getaddrinfo。 */
        if (tr->cached_sa.len > 0) {
            *dst = tr->cached_sa;
        } else if (nsbc_sa_from(dst, tr->host, tr->port, AF_UNSPEC) != NSBC_OK) {
            llog(LOG_WARN, "sig", "dp out route: trunk '%s' resolve %s:%u failed",
                 tr->name, tr->host, tr->port);
            return NSBC_NOENT;
        }
        /* out_ruri：sip:<变换后被叫>@<trunk host:port> */
        if (out_ruri && outsz) {
            int n = snprintf(out_ruri, outsz, "sip:%s@%s:%u",
                             dres.dst_number[0] ? dres.dst_number : user,
                             tr->host, tr->port);
            if (n < 0 || (size_t)n >= outsz)
                return NSBC_NOMEM;
        }
        /* out_to：<sip:<变换后被叫>@<trunk realm 或 host>> */
        if (out_to && out_to_sz) {
            const char *domain = tr->realm[0] ? tr->realm : tr->host;
            int n = snprintf(out_to, out_to_sz, "<sip:%s@%s>",
                             dres.dst_number[0] ? dres.dst_number : user,
                             domain);
            if (n < 0 || (size_t)n >= out_to_sz)
                return NSBC_NOMEM;
        }
        /* OUT 层 b_key 延后到 rt_select 后填（用选中的 tr->name 而非组名 dres.target） */
        if (call) snprintf(call->b_key, sizeof(call->b_key), "trunk:%s", tr->name);
        /* rt_acquire：中继 in_use++（rt_release 在 sig_on_end_cb 时） */
        rt_acquire(rt, tr->name);
        /* 存 trunk 名 → sig_on_end_cb rt_release 用（常量 32 对齐 RT_NAME_MAX）
         * 同时按方向存 CDR 出中继列（trunk_out）+ 计费归属腿=0（出中继计费） */
        if (call) {
            snprintf(call->rt_name, sizeof(call->rt_name), "%s", tr->name);
            snprintf(call->cdr_trunk_out, sizeof(call->cdr_trunk_out), "%s", tr->name);
            if (call->bill_inbound != 1)
                call->bill_inbound = 0;
        }
        llog(LOG_INFO, "sig", "dp out route: %s → trunk '%s' %s:%u",
             user, tr->name, tr->host, tr->port);
        return NSBC_OK;
    }

    /* ---- 原有 Location DB / 字面量路径 ----
     * §15 架构加固：如果拨号规则没命中（dp_ok=0），**不允许** fallback 绕过规则直接查 Location DB
     * —— 拨号规则是强制准入层，规则未命中 = 不允许此呼叫，直接 silent drop。
     * 合法 fallback 只有一种：dp_ok=1 但 target 分机未注册（行 476），那时仍可以 loc_query 原 user */
    if (!dp_ok) {
        llog(LOG_NOTICE, "sig",
             "resolve: dp_hit=0 user=%s prof=%s → silent drop (no rule matched, fallback forbidden)",
             user, prof_name);
        return NSBC_ERR;
    }

    loc_binding_t b;
    int n = -1;
    if (in_domain) {
        char aor[256];
        int al = snprintf(aor, sizeof(aor), "%s@%s", user, s->realm);
        if (al > 0 && al < (int)sizeof(aor)) {
            n = loc_query(s->loc, aor, &b, 1, nsbc_now_ms());
            llog(LOG_INFO, "sig", "resolve: loc_query aor=%s n=%d contact=%s expire_ms=%lu now_ms=%lu",
                 aor, n, n > 0 ? b.contact : "(none)",
                 n > 0 ? (unsigned long)b.expire_ms : 0,
                 (unsigned long)nsbc_now_ms());
        }
        if (n <= 0) {
            int al2 = snprintf(aor, sizeof(aor), "%s@%s", user, rhost);
            if (al2 > 0 && al2 < (int)sizeof(aor))
                n = loc_query(s->loc, aor, &b, 1, nsbc_now_ms());
        }
    }
    if (n > 0) {
        /* 统一 loc_binding → meta + leg 字段（含 IMS Service-Route） */
        {
            b2b_leg_t *target_leg = call ? &call->leg[1] : NULL;
            sig_fill_meta_from_binding(out_meta, target_leg, &b, call);
        }
        /* Loop detection（用原始 contact 看——NAT 改写后的 public_contact 不可能等于 local_host） */
        {
            size_t cl = strlen(b.contact);
            nsbc_sa_t contact_sa;
            if (uri_to_sa(b.contact, cl, &contact_sa) == NSBC_OK) {
                char contact_host[INET6_ADDRSTRLEN] = "";
                void *addrp = NULL;
                if (contact_sa.ss.ss_family == AF_INET6)
                    addrp = &((struct sockaddr_in6 *)&contact_sa.ss)->sin6_addr;
                else if (contact_sa.ss.ss_family == AF_INET)
                    addrp = &((struct sockaddr_in *)&contact_sa.ss)->sin_addr;
                if (addrp)
                    inet_ntop(contact_sa.ss.ss_family, addrp, contact_host,
                              sizeof(contact_host));
                uint16_t cport = nsbc_sa_port(&contact_sa);
                if ((strcmp(contact_host, s->local_host) == 0 ||
                     strcmp(contact_host, "127.0.0.1") == 0 ||
                     strcmp(contact_host, "localhost") == 0 ||
                     strcmp(contact_host, "::1") == 0) &&
                    cport == 5060) {
                    llog(LOG_WARN, "sig", "resolve: Contact %s:%u matches local SIP "
                         "listener — loop detected, treat as unavailable",
                         contact_host, cport);
                    n = 0; /* 强制走 NOENT → 404，避免 B2BUA 递归 */
                }
            }
        }
    }
    if (n > 0) {
        /* 统一 loc_binding → dst 路由决策（消除 WS vs 传统 SIP 重复） */
        if (sig_deliver_via_binding(dst, &b) == NSBC_OK) {
            const char *route_contact =
                (b.nat_detected && b.public_contact[0])
                ? b.public_contact : b.contact;
            ruri_from_contact(route_contact, out_ruri, outsz);
            if (out_to && out_to_sz)
                snprintf(out_to, out_to_sz, "<sip:%s@%s>", user, s->realm);
            /* 直呼已注册分机：登记忙线（呼叫结束 sig_on_end_cb → cq_settle_call 释放） */
            if (call && s->ctx && s->ctx->cq_mgr)
                cq_ext_mark_busy((cc_mgr_t *)s->ctx->cq_mgr, call,
                                 s->realm, user);
            return NSBC_OK;
        }
        /* deliver 失败 — 详细日志保留（sig_deliver 已打 WARN，但这里保留 resolve 上下文） */
        llog(LOG_WARN, "sig",
             "resolve: %s@%s route_contact unreachable (%s, %s) → 404",
             user, s->realm,
             b.nat_detected && b.public_contact[0] ? b.public_contact : b.contact,
             b.ws_conn ? "ws_conn dead" : "host unresolvable");
        return NSBC_NOENT;
    }
    /* 域外：字面量地址直连（主机名经 DNS 缓存为 P1） */
    if (in_domain) {
        llog(LOG_WARN, "sig", "resolve: %s@%s unregistered → 404",
             user, s->realm);
        return NSBC_NOENT; /* 本域未注册：404 */
    }
    if (uri_to_sa(buf, ruri_len, dst) != NSBC_OK)
        return NSBC_NOENT;
    if (out_ruri && outsz) {
        size_t copy = ruri_len < outsz - 1 ? ruri_len : outsz - 1;
        memcpy(out_ruri, ruri, copy);
        out_ruri[copy] = '\0';
    }
    if (out_to && out_to_sz)
        snprintf(out_to, out_to_sz, "<sip:%s@%s>", user, s->realm);
    return NSBC_OK;
}

/* ------------------------------------------------------------------ */
/* 媒体挂接：决策在 bridge 内部（offer/answer hook），结束释放          */
/* ------------------------------------------------------------------ */
static int media_confirm_cb(b2b_call_t *call, const char *a, size_t al,
                            const char *b, size_t bl, void *ud)
{
    /* 两侧 SDP 齐备后由 b2b 在 call 锁内调一次：bridge 复核最终模式
     * （已锚定 relay 不降级 bypass；transcode 仅落账，执行引擎 P1）。 */
    return bridge_confirm((bridge_mgr_t *)ud, call, a, al, b, bl);
}

/* OAM 只读视图翻译层（组合根）：bridge 侧下标按 relay 物理侧，
 * [0]=朝 A（fd_rtp[0] 收 A 报文）、[1]=朝 B；side 号与 b2b Leg 同号：
 * leg0(A)→[0]、leg1(B)→[1]（端口方向标准化后无需翻转）。
 * relay[0] 记录收 A 的入向学习 SSRC 与发往 A 的出向重写 SSRC，
 * 恰好是 leg0 视角的 ssrc_in/out。 */
static int media_view_cb(void *call_key, int b_leg, b2b_media_view_t *v,
                         void *ud)
{
    mb_view_t mv;
    int rc = bridge_call_view((bridge_mgr_t *)ud, call_key, &mv);
    if (rc != NSBC_OK)
        return rc;
    int side = b_leg;
    v->valid = mv.valid;
    v->mode = (b2b_media_mode_t)mv.mode; /* 0/1/2 两枚举同序 */
    v->gate_open = mv.gate_open[side];
    v->ssrc_in = mv.ssrc_in[side];
    v->have_ssrc_in = mv.have_ssrc_in[side];
    v->ssrc_out = mv.ssrc_out[side];
    v->have_ssrc_out = mv.have_ssrc_out[side];
    v->vq_fraction = mv.rr_fraction[side];
    v->vq_lost = mv.rr_lost[side];
    v->vq_jitter = mv.rr_jitter[side];
    v->have_vq = mv.have_rr[side];
    /* REQ-MEDIA-SEC-003⑤ P0：SSRC↔CNAME 绑定 + 安全计数 */
    v->have_cname = mv.have_cname[side];
    if (v->have_cname)
        memcpy(v->cname, mv.cname[side], sizeof(v->cname));
    v->ssrc_inject_drops = mv.ssrc_inject_drops[side];
    v->ssrc_collision_drops = mv.ssrc_collision_drops[side];
    return NSBC_OK;
}

static void __attribute__((unused)) media_end_cb(void *call_key, void *ud)
{
    /* call_key 为 b2b 层不透明呼叫键，bridge 侧仅以指针值查表（REQ-ARCH-011） */
    bridge_release_call((bridge_mgr_t *)ud, call_key);
}

/* REQ-REC-003 + REQ-PBX-CDR-001：呼叫结束时组合 cleanup。
 * 先清 bridge（media_end_cb），再兜底停录音（recording_apply_dp_action stop），
 * 最后发 cdr END 事件带 rec_path。
 *
 * REQ-ARCH-011 说明：call_key 声明为 void*（b2b_end_hook_fn 签名），
 * 但本函数为 signaling 层内部 hook，与 b2b_call_t 同属 core/sip 域（非 mod 层），
 * 解引用拿 call_id 合法；真正的"跨模块禁止解引用"适用于 sip→mod 回调。 */

static void sig_on_end_cb(void *call_key, void *ud)
{
    sig_runtime_t *s = ud;
    b2b_call_t *c = (b2b_call_t *)call_key;

    /* Phase 1：队列派发统计结算（未派发过的呼叫内部直接返回）。
     * answer_ms>0 视为接起，用于 leastrecent/fewestcalls 选路历史。 */
    if (s && s->ctx && s->ctx->cq_mgr && c)
        cq_settle_call((cc_mgr_t *)s->ctx->cq_mgr, c, nsbc_now_ms(),
                       c->answer_ms);

    /* 1) 采集媒体质量快照（必须在 bridge_release_call 之前！
     *    release 后 relay 被销毁，bridge_call_view 会找不到 call → mv 全零） */
    int32_t vq_loss_pct = -1;   /* -1=无数据 */
    uint32_t vq_jitter_ms = 0;
    int32_t vq_mos = -1;        /* MOS×1000，-1=无效 */
    if (s->bridge && c) {
        mb_view_t mv; memset(&mv, 0, sizeof(mv));
        int rc = bridge_call_view(s->bridge, c, &mv);
        llog(LOG_INFO, "sig", "on_end_vq_pre: rc=%d valid=%d gate0=%d mode=%d callid=%s",
             rc, mv.valid, mv.gate_open[0], mv.mode,
             c->leg[0].callid ? c->leg[0].callid : "?");
        if (rc == NSBC_OK && mv.valid && mv.gate_open[0]) {
            /* P1-17：丢包统计统一为单一来源，禁止 RTCP RR 与 RTP 序列缺口叠加。
             * 优先 RTP seq-gap（rtp_expected/rtp_lost）；仅当两侧 rtp_expected
             * 均为 0 时才回退 RR。RR 回退不再用区间 fraction 反推累计 expected
             *（旧实现 rr_lost*256/fraction 会把区间比当累计比，与 seq-gap 叠加
             * 后 loss_q 可 >1000），而是直接用 RR 区间丢包率，单源且天然有界。
             * ★ 交叉引用：b2bua.c call_refresh_vq 使用逐行一致的同一逻辑。 */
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
            if (loss_q >= 0) {
                if (loss_q > 1000)
                    loss_q = 1000; /* 钳制 0..1000 */
                vq_loss_pct = loss_q;
                /* ITU-T G.113/G.107 E-model（G.711：Ie=0, Bpl=25.1）：
                 *   Ie_eff = 95 * Ppl / (Ppl + 25.1)      Ppl=丢包百分比
                 *   R      = 93.2 - Ie_eff                (0..100)
                 *   MOS    = 1 + 0.035R + 7R(R-60)(100-R)×1e-6
                 * 0% 丢包 → R=93.2 → MOS≈4.41；10% → R≈66.1 → MOS≈3.06。
                 * 注意 R 必须用百分制：旧实现把千分制 R 直接代入，结果恒为
                 * 0.03 量级（通话正常却显示 0.03）。 */
                float ppl    = (float)vq_loss_pct / 10.0f; /* 千分比 → % */
                float ie_eff = 95.0f * ppl / (ppl + 25.1f);
                float r_val  = 93.2f - ie_eff;
                if (r_val < 0.0f)   r_val = 0.0f;
                if (r_val > 100.0f) r_val = 100.0f;
                float mos_val = 1.0f + 0.035f * r_val
                    + 7.0f * r_val * (r_val - 60.0f) * (100.0f - r_val) * 1e-6f;
                if (mos_val < 1.0f) mos_val = 1.0f;
                if (mos_val > 4.5f) mos_val = 4.5f;
                vq_mos = (int32_t)(mos_val * 1000.0f + 0.5f); /* MOS×1000 */
                /* RR jitter tick→ms：PCMU=8000Hz → 每个 tick=125us */
                if (have_rr && jitter_ticks > 0)
                    vq_jitter_ms = jitter_ticks / (mv.have_rr[0] + mv.have_rr[1]) * 125 / 1000;
            }
            llog(LOG_INFO, "sig",
                 "hangup vq call=%s loss_permille=%d loss_pkt=%u exp_pkt=%u jitter_ms=%u mos_x1000=%d rr=%d",
                 c->leg[0].callid, vq_loss_pct, lost, exp, vq_jitter_ms, vq_mos, have_rr);
            /* VQ 结果存回 b2b_call_t，供后续 b2b_list_calls 和 CDR emit 使用 */
            if (c) {
                c->mos_x1000 = vq_mos;
                if (vq_loss_pct >= 0 && vq_loss_pct <= 1000) /* 千分比→% */
                    c->rtp_loss_pct = (uint8_t)((vq_loss_pct + 5) / 10);
                else
                    c->rtp_loss_pct = 0;
                c->rtp_jitter_ms = (uint16_t)vq_jitter_ms;
            }
        }
    }

    /* 2) bridge 清理（VQ 已采集完，现在可以安全释放） */
    if (s->bridge)
        bridge_release_call(s->bridge, call_key);

    /* 3) 中继 rt_release（REQ-PBX-ROUTE-002：DP_LAYER_OUT rt_acquire 的配对释放）。
     * 注意：不能清空 c->rt_name——本回调现在先于 b2b_emit_cdr(END) 执行，
     * END ev 的 trunk 字段还要读它（rt_release 只减引用计数，字符串保留无碍）。
     * on_end 每通呼叫只在 call_destroy 里跑一次，无双重释放风险。 */
    route_table_t *rt_rel_end = s->ctx ? __atomic_load_n(&s->ctx->rt, __ATOMIC_ACQUIRE) : NULL;
    if (c && c->rt_name[0] && rt_rel_end)
        rt_release(rt_rel_end, c->rt_name);

    /* 4) 兜底停录音（dialplan 没发 stop 时的保险），拿 final_path */
    char rec_path[CDR_REC_MAX];
    rec_path[0] = '\0';
    if (s->ctx && s->ctx->rec_mgr && c) {
        const char *cid = c->leg[0].callid;
        if (cid && cid[0]) {
            recording_apply_dp_action((rec_mgr_t *)s->ctx->rec_mgr, 2,
                                      cid, "hangup",
                                      NULL, NULL, NULL, NULL,
                                      rec_path, sizeof(rec_path));
            /* 录音终态路径存进 call 对象（first-wins：call_destroy 的兜底
             * stop 在 on_end 之前先跑，通常已填过，这里只做补位），
             * b2b_emit_cdr(END) 会把它写进 CDR rec_path。 */
            if (rec_path[0] && c->rec_path[0] == '\0')
                snprintf(c->rec_path, sizeof(c->rec_path), "%s", rec_path);
        }
    }

    /* 5) CDR END 事件由 b2bua.c call_destroy 里的 b2b_emit_cdr(CDR_PHASE_END)
     *    统一发出（多槽链 billing_cdr_cb），本回调只发 CALL_END 实时事件。
     *    旧的 ctx->cdr_emit 单槽 fallback 从未被赋值（billing 已改走 hook 链），
     *    属死代码——若未来重新接线会造成 END 双发（billing 聚合按 call_id
     *    二次触发写库），已整体移除。 */
    if (s->ctx && c) {
        /* billing 模块未启用也要发 CALL_END 事件给订阅者；
         * duration/cause 直接从 b2b_call_t 取 */
        const char *call_id  = c->leg[0].callid;
        uint32_t  dur = 0;
        if (c->start_ms && c->start_ms <= nsbc_now_ms())
            dur = (uint32_t)((nsbc_now_ms() - c->start_ms) / 1000u);
        const char *prof    = (c->prof && c->prof->name[0])    ? c->prof->name    : "-";
        const char *oprof   = (c->out_prof && c->out_prof->name[0]) ? c->out_prof->name : prof;
        const char *dp_tag  = (c->out_prof) ? "OUT" : "LOCAL";
        /* 方向：originate（本机 UAC）或规则指定 caller-id 都算外呼 */
        const char *dir_tag = (c->orig_caller_id_num[0] != '\0' || c->originate_created)
                              ? "OUTBOUND" : "INBOUND";
        /* 主被叫号码：与 CDR / CHANNEL_* 事件同一口径（之前只有 orig 且常为空） */
        char nf[64] = {0}, nt[64] = {0};
        b2b_nums_compute(c, nf, nt, NULL, NULL);
        const char *term;
        if (c->hangup_by == 1)      term = "A_UA";
        else if (c->hangup_by == 2) term = "B_UA";
        else                        term = "LOCAL";
        obs_event(c->a_final >= 400 && c->a_final < 500 ? 4 : 6,
            "CALL_END",
            "call_id=%s from=%s to=%s orig=%s cause=%d duration_s=%u prof=%s oprof=%s dp=%s term=%s dir=%s",
            call_id, nf, nt,
            c->orig_number[0] ? c->orig_number : "",
            c->a_final, dur, prof, oprof, dp_tag, term, dir_tag);
    }
}

/* ------------------------------------------------------------------ */
/* 注册绑定过期扫描                                                     */
/* ------------------------------------------------------------------ */
static void sweep_cb(uint64_t now_ms, void *arg);

/* ------------------------------------------------------------------ */
/* Phase 2：ACD 内核周期驱动                                            */
/*   cq_tick 内部完成：逐队列超时溢出、有 waiter 且有可用座席时选路并   */
/*   回调组合根建 B 腿（A 腿此时已 183 + MoH 等待中）。                  */
/*   cq_tick 跑在时间轮线程，回调必须 reactor_call 投递到 SIP 线程再操作 */
/*   呼叫对象（call_lock / respond_a / call_destroy 都要求 reactor 线程）。*/
/* ------------------------------------------------------------------ */
typedef struct {
    sig_runtime_t *s;
    b2b_call_t *call;                 /* 仅 task 内经 callid 重查后填写（SIP 线程内有效） */
    char callid[CQ_CALLID_MAX];       /* 跨线程稳定标识：peek 时从 waiter 拷贝 */
    char name[CQ_NAME_MAX];
    char ext[AGENT_EXT_MAX];
} sig_cc_disp_arg_t;

/* SIP 线程内执行：resolve 成员地址 → 延迟建 B 腿。
 * 失败（成员刚掉线/trunk 关闭/呼叫已结束）→ 退回等待，下一 tick 重试。
 * 用 callid 重查而非直接解引用 call_key：ticker peek 到执行 task 之间
 * 呼叫可能已被 call_destroy 释放。 */
static int sig_cc_dispatch_task(void *arg)
{
    sig_cc_disp_arg_t *a = (sig_cc_disp_arg_t *)arg;
    nsbc_ctx_t *ctx = a->s->ctx;
    b2b_call_t *call;
    nsbc_sa_t dst;
    b2b_resolve_meta_t meta;
    char ruri[256] = "";
    char to[256] = "";
    int rc;

    /* P0-1：find_ref 契约 —— 守卫在任务返回时释放引用 */
    B2B_CALL_GUARD(_cg, (b2b_core_t *)ctx->b2b, a->callid, strlen(a->callid));
    call = _cg.c;
    if (call == NULL)
        return NSBC_OK;   /* 呼叫已结束：waiter 已由 cq_settle_call 清理 */
    a->call = call;
    memset(&dst, 0, sizeof(dst));
    memset(&meta, 0, sizeof(meta));
    /* 上一次派发若占了 trunk 槽（rt_acquire），重新选路前先归还，
     * 否则重试到内部分机时旧 trunk 的 in_use 会一直挂到呼叫结束。 */
    route_table_t *rt_rel_q = ctx ? __atomic_load_n(&ctx->rt, __ATOMIC_ACQUIRE) : NULL;
    if (call->rt_name[0] && rt_rel_q) {
        rt_release(rt_rel_q, call->rt_name);
        call->rt_name[0] = '\0';
    }
    rc = sig_route_queue_member(a->s, call, a->ext, NULL, &dst,
                                ruri, sizeof(ruri), to, sizeof(to),
                                &meta, a->name);
    if (rc == NSBC_OK &&
        b2b_queue_dispatch(call, &dst, ruri, to) == NSBC_OK)
        return NSBC_OK;

    if (call->queue_wait && !call->dead) {
        if (ctx->cq_mgr)
            cq_requeue((cc_mgr_t *)ctx->cq_mgr, call);
        llog(LOG_WARN, "sig",
             "cc dispatch failed rc=%d call=%p ext=%s → requeue",
             rc, (void *)call, a->ext);
    }
    return NSBC_ERR;
}

/* cq_tick 派发回调（时间轮线程）→ 投递到 SIP 线程 */
static int sig_cc_dispatch_cb(void *call_key, const char *callid,
                              const char *tenant, const char *name,
                              const char *ext, void *ud)
{
    sig_runtime_t *s = (sig_runtime_t *)ud;
    sig_cc_disp_arg_t a;
    (void)tenant;
    (void)call_key;
    if (!s || !s->ctx || !s->ctx->re || !s->ctx->b2b ||
        !callid || !callid[0] || !ext || !ext[0])
        return NSBC_INVAL;
    memset(&a, 0, sizeof(a));
    a.s = s;
    snprintf(a.callid, sizeof(a.callid), "%s", callid);
    snprintf(a.name, sizeof(a.name), "%s", name ? name : "");
    snprintf(a.ext, sizeof(a.ext), "%s", ext);
    /* reactor_call 同步等待 owner 线程执行完并返回 task 的返回值；
     * a 在栈上，仅在本函数返回前有效。 */
    int rc = reactor_call(s->ctx->re, sig_cc_dispatch_task, &a);
    if (rc != NSBC_OK)
        llog(LOG_WARN, "sig", "cc dispatch failed callid=%s rc=%d", callid, rc);
    return rc;
}

static int sig_cc_overflow_task(void *arg)
{
    sig_cc_disp_arg_t *a = (sig_cc_disp_arg_t *)arg;
    /* P0-1：find_ref 契约 —— 守卫在任务返回时释放引用 */
    B2B_CALL_GUARD(_cg, (b2b_core_t *)a->s->ctx->b2b,
                   a->callid, strlen(a->callid));
    b2b_call_t *call = _cg.c;
    if (call == NULL)
        return NSBC_OK;   /* 已结束 */
    b2b_queue_abort(call, 480);   /* max_wait 到期：A 腿回 480 并销毁 */
    return NSBC_OK;
}

/* 排队超时回调（时间轮线程）→ 投递到 SIP 线程回 480 */
static void sig_cc_overflow_cb(void *call_key, const char *callid,
                               const char *tenant, const char *name, void *ud)
{
    sig_runtime_t *s = (sig_runtime_t *)ud;
    sig_cc_disp_arg_t a;
    (void)call_key;
    (void)tenant;
    (void)name;
    if (!s || !s->ctx || !s->ctx->re || !s->ctx->b2b || !callid || !callid[0])
        return;
    memset(&a, 0, sizeof(a));
    a.s = s;
    snprintf(a.callid, sizeof(a.callid), "%s", callid);
    if (reactor_call(s->ctx->re, sig_cc_overflow_task, &a) != NSBC_OK)
        llog(LOG_WARN, "sig", "cc overflow failed callid=%s", callid);
}

static void cc_tick_cb(uint64_t now_ms, void *arg);

static void cc_tick_arm(sig_runtime_t *s)
{
    /* 注意：queue 模块可能晚于 signaling 初始化，此时 ctx->cq_mgr 仍为 NULL；
     * 因此这里只校验时间轮，cq_mgr 是否存在留到回调里判断并继续自续期。 */
    if (s == NULL || s->ctx == NULL || s->ctx->tw == NULL)
        return;
    tw_node_init(&s->cc_tick_node);
    int rc = tw_add(s->ctx->tw, &s->cc_tick_node,
                    nsbc_now_ms() + CC_TICK_INTERVAL_MS, cc_tick_cb, s);
    if (rc != NSBC_OK)
        llog(LOG_WARN, "sig", "cc tick arm failed rc=%d", rc);
}

static void cc_tick_cb(uint64_t now_ms, void *arg)
{
    sig_runtime_t *s = (sig_runtime_t *)arg;
    if (s != NULL && s->ctx != NULL && s->ctx->cq_mgr != NULL) {
        cc_mgr_t *m = (cc_mgr_t *)s->ctx->cq_mgr;
        if (!s->cc_cb_bound) {
            /* 3.3：tick 派发/注册过滤/超时溢出三个回调绑定（懒注册，
             * queue 模块晚于 signaling 就绪时也能在首次 tick 补上） */
            cq_set_dispatch_cb(m, sig_cc_dispatch_cb, s);
            cq_set_member_avail_cb(m, q_member_avail_cb, s);
            cq_set_overflow_cb(m, sig_cc_overflow_cb, s);
            s->cc_cb_bound = 1;
            llog(LOG_INFO, "sig", "cc dispatch/overflow callbacks bound");
        }
        int acts = cq_tick(m, now_ms);
        if (acts > 0)
            llog(LOG_DEBUG, "sig", "cc tick: %d action(s)", acts);
    }
    cc_tick_arm(s);
}

/* loc_sweep expunge 回调：每清一条过期 binding → 推 Rust 侧 DELETE
 * Rust 侧 upsert_registration 收到 expires_sec=0 → DELETE registrations */
static void sweep_expunge_notify(const loc_binding_t *b, void *ud)
{
    (void)ud;
    reg_push(b, 0);
}

static void sweep_arm(sig_runtime_t *s)
{
    tw_node_init(&s->sweep_node);
    int rc = tw_add(s->ctx->tw, &s->sweep_node, nsbc_now_ms() + SWEEP_INTERVAL_MS,
                    sweep_cb, s);
    if (rc != NSBC_OK)
        llog(LOG_WARN, "sig", "loc sweep arm failed rc=%d", rc);
}

static void sweep_cb(uint64_t now_ms, void *arg)
{
    sig_runtime_t *s = (sig_runtime_t *)arg;
    /* ★ 清过期绑定 + 同步 Rust 侧 DB DELETE（sweep_expunge_notify 每清一条调一次 reg_push(0)） */
    int removed = loc_sweep(s->loc, now_ms, sweep_expunge_notify, NULL);
    if (removed > 0)
        llog(LOG_DEBUG, "sig", "loc sweep removed %d expired bindings (Rust DELETE pushed)",
             removed);
    /* 冷启动 DB 注册表清空：本机 ACTIVE、loc_db 为空、UDS 链路就绪时推一次，
     * 清掉上一个进程遗留的幽灵在线行（STANDBY 自动跳过，切主 loc_db 非空也不清） */
    (void)reg_db_clear_tick(s->reg);
    sweep_arm(s);
}

/* ---- 冷启动 DB 注册表清空：启动后 3s 起每 3s 快速重试，直到 UDS 链路就绪 ----
 * push 是 fire-and-forget，nsbc-web 还没 HELLO_ACK 时发出去会被静默丢，
 * 所以不能只在 init 里发一次。超过重试上限后交给 60s sweep 继续兜底
 * （此时 db_clear_done 仍为 0，promote 成 ACTIVE 后仍有机会补发）。 */
#define BOOT_CLEAR_FIRST_MS   3000
#define BOOT_CLEAR_RETRY_MS   3000
#define BOOT_CLEAR_MAX_TRIES  40

static void boot_clear_cb(uint64_t now_ms, void *arg)
{
    sig_runtime_t *s = (sig_runtime_t *)arg;
    if (!s || !s->reg)
        return;
    if (reg_db_clear_tick(s->reg))
        return;   /* 已推送 / 无需推送（loc_db 非空） */
    if (++s->boot_clear_tries >= BOOT_CLEAR_MAX_TRIES) {
        llog(LOG_DEBUG, "sig",
             "boot clear: stop fast retry after %d tries (role!=ACTIVE or UDS link down); "
             "fallback to 60s sweep", s->boot_clear_tries);
        return;
    }
    tw_node_init(&s->boot_clear_node);
    int rc = tw_add(s->ctx->tw, &s->boot_clear_node, now_ms + BOOT_CLEAR_RETRY_MS,
                    boot_clear_cb, s);
    if (rc != NSBC_OK)
        llog(LOG_WARN, "sig", "boot clear re-arm failed rc=%d", rc);
}

static void boot_clear_arm(sig_runtime_t *s)
{
    tw_node_init(&s->boot_clear_node);
    int rc = tw_add(s->ctx->tw, &s->boot_clear_node,
                    nsbc_now_ms() + BOOT_CLEAR_FIRST_MS, boot_clear_cb, s);
    if (rc != NSBC_OK)
        llog(LOG_WARN, "sig", "boot clear arm failed rc=%d", rc);
}

/* Phase 0: outreg_on_register_response_via_b2b 已搬到 outreg.c，
 * outreg_init 自注册 b2b_resp_hook_add。signaling.c 不再硬编码桥接。 */

/* ------------------------------------------------------------------ */
/* 模块生命周期                                                         */
/* ------------------------------------------------------------------ */

/* WS Bridge 前向声明（定义在文件末尾） */
static void sig_ws_bridge_init(sip_transport_t *tr, sip_tr_proto_t proto);
static void sig_ws_bridge_shutdown(void);
static void sig_ws_bridge_rx(void *ud, const char *buf, size_t len, void *conn);
static void sig_ws_close_cb(void *ud, void *conn);
void *sig_ws_bridge_conn_from_sa(const nsbc_sa_t *sa);
int sig_ws_src_real_sa(const nsbc_sa_t *src, nsbc_sa_t *out);

static int sig_init(struct nsbc_ctx *ctx)
{
    sig_runtime_t *s = calloc(1, sizeof(*s));
    if (!s)
        return NSBC_NOMEM;
    s->ctx = ctx;

    /* cfg_get_str 共用单个 __thread 临时窗：多个字符串必须各自拷贝，
     * 不能同时持有多个返回指针（会全部别名到最后一次取值）。 */
    char listen_ip[64] = "0.0.0.0";
    char extern_ip[128] = "";
    char realm[128] = "nsbc.local";
    const char *sp = NULL;
    if (cfg_get_str(ctx->cfg, "net.sip_listen_ip", &sp, NULL) == NSBC_OK)
        snprintf(listen_ip, sizeof(listen_ip), "%s", sp);
    sp = NULL;
    if (cfg_get_str(ctx->cfg, "sip.extern_ip", &sp, NULL) == NSBC_OK)
        snprintf(extern_ip, sizeof(extern_ip), "%s", sp);
    sp = NULL;
    if (cfg_get_str(ctx->cfg, "sip.realm", &sp, NULL) == NSBC_OK)
        snprintf(realm, sizeof(realm), "%s", sp);
    snprintf(s->realm, sizeof(s->realm), "%s", realm);
    /* local_host：extern_ip 优先；listen_ip 为通配符时自动探测非 loopback IPv4 */
    if (extern_ip[0] != '\0') {
        snprintf(s->local_host, sizeof(s->local_host), "%s", extern_ip);
    } else if (strcmp(listen_ip, "0.0.0.0") == 0 || strcmp(listen_ip, "::") == 0) {
        char auto_ip[INET_ADDRSTRLEN] = "";
        struct ifaddrs *ifa = NULL;
        if (getifaddrs(&ifa) == 0) {
            for (struct ifaddrs *p = ifa; p; p = p->ifa_next) {
                if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET)
                    continue;
                struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
                uint32_t ip = ntohl(sin->sin_addr.s_addr);
                /* 排除 127.0.0.0/8 loopback 与 224.0.0.0/4 组播 */
                if ((ip & 0xff000000) == 0x7f000000)
                    continue;
                if ((ip & 0xf0000000) == 0xe0000000)
                    continue;
                inet_ntop(AF_INET, &sin->sin_addr, auto_ip,
                          sizeof(auto_ip));
                break;
            }
            freeifaddrs(ifa);
        }
        if (auto_ip[0]) {
            snprintf(s->local_host, sizeof(s->local_host), "%s", auto_ip);
            llog(LOG_INFO, "sig", "local_host auto-detected: %s", auto_ip);
        } else {
            snprintf(s->local_host, sizeof(s->local_host), "%s", listen_ip);
            llog(LOG_WARN, "sig", "local_host fallback to wildcard %s, "
                 "B 腿 Via/Contact 可能畸形", listen_ip);
        }
    } else {
        snprintf(s->local_host, sizeof(s->local_host), "%s", listen_ip);
    }

    /* P1-5 更正：上方 20 万 / 5-10 万为历史容量规划目标，现 schema 与运行时统一
     * 默认 20000，signal arena 硬上限 20000；显式超配启动时打 LOG_WARN 钳小，
     * 并提示本地 RTP 端口预算（纯音频双腿 relay 每通本地预留 4 端口）。 */
    long max_calls = SIG_MAX_CALLS_DEFAULT;  /* 默认支持 5-10 万活跃呼叫：
                               * txn_slab = max_calls 个事务（每呼叫 2 txn → 10 万呼叫）
                               * call_session/sdp 各 max_calls
                               * sip_msg = max_calls × 2；pktbuf = max_calls × 4
                               * 内存估算：~200MB slab + ~200MB pktbuf ≈ 400MB
                               * 机器 < 4GB 内存请下调，或设 core.max_calls 覆盖 */
    cfg_get_int(ctx->cfg, "core.max_calls", &max_calls, NULL);
    long port_lo = 10000, port_hi = 59999;
    cfg_get_int(ctx->cfg, "rtp.port_start", &port_lo, NULL);
    cfg_get_int(ctx->cfg, "rtp.port_end", &port_hi, NULL);
    /* Hard clamp: 20K × 500B/txn ≈ 10MB, safe for signal arena */
    if (max_calls > SIG_MAX_CALLS_HARD_MAX) {
        llog(LOG_WARN, "sig",
             "configured max_calls=%ld clamped to %ld (hard limit / signal arena budget; "
             "rtp port range %ld-%ld reserves 4 local ports per audio relay call)",
             max_calls, SIG_MAX_CALLS_HARD_MAX, port_lo, port_hi);
        max_calls = SIG_MAX_CALLS_HARD_MAX;
    }
    if (max_calls < 1) {
        llog(LOG_WARN, "sig", "configured max_calls=%ld clamped to 1 (min limit)", max_calls);
        max_calls = 1;
    }

    /* 端口表 + 媒体桥 */
    llog(LOG_INFO, "sig", "[step1] ptable_create port_lo=%ld port_hi=%ld", port_lo, port_hi);
    ptable_cfg_t pc = {(uint16_t)port_lo, (uint16_t)port_hi, 64};
    if (ptable_create(&pc, &s->ptable) != NSBC_OK) {
        llog(LOG_CRIT, "sig", "[step1] ptable_create FAILED");
        goto fail;
    }
    int allow_bypass = 0, trust_priv = 1;
    cfg_get_bool(ctx->cfg, "media.allow_bypass", &allow_bypass, NULL);
    cfg_get_bool(ctx->cfg, "media.trust_private", &trust_priv, NULL);
    mb_cfg_t mc = {
        .ptable = s->ptable,
        .re = ctx->re,
        .mgr = ctx->mgr,
        .local_ip = s->local_host,
        .allow_bypass = allow_bypass,
        .trust_private = trust_priv,
        .call_port_range = sig_call_port_range,
        .call_b_is_ws = sig_call_b_is_ws,
        .call_media_mode = sig_call_media_mode,
        .call_external_rtp_ip = sig_call_external_rtp_ip,
    };
    llog(LOG_INFO, "sig", "[step2] bridge_mgr_create");
    if (bridge_mgr_create(&mc, &s->bridge) != NSBC_OK) {
        llog(LOG_CRIT, "sig", "[step2] bridge_mgr_create FAILED");
        goto fail;
    }

    /* Location DB / 对话 / 事务 */
    llog(LOG_INFO, "sig", "[step3] loc_db_create capacity=%ld arena_size=512MB", max_calls);
    loc_db_cfg_t lc = {ctx->arena[MEM_DOMAIN_SIGNAL], (int)max_calls, 10};
    long max_contacts = 10;
    cfg_get_int(ctx->cfg, "registrar.max_contacts", &max_contacts, NULL);
    lc.max_contacts = (int)max_contacts;
    if (loc_db_create(&lc, &s->loc) != NSBC_OK) {
        llog(LOG_CRIT, "sig", "[step3] loc_db_create FAILED");
        goto fail;
    }

    llog(LOG_INFO, "sig", "[step4] dlg_mgr_create capacity=%ld", max_calls);
    dlg_mgr_cfg_t dc = {ctx->arena[MEM_DOMAIN_SIGNAL], NULL,
                        (int)max_calls};
    if (dlg_mgr_create(&dc, &s->dlg) != NSBC_OK) {
        llog(LOG_CRIT, "sig", "[step4] dlg_mgr_create FAILED");
        goto fail;
    }

    long t1 = 500, t2 = 4000, t4 = 5000, td = 32000;
    cfg_get_int(ctx->cfg, "sip.t1_ms", &t1, NULL);
    cfg_get_int(ctx->cfg, "sip.t2_ms", &t2, NULL);
    cfg_get_int(ctx->cfg, "sip.t4_ms", &t4, NULL);
    cfg_get_int(ctx->cfg, "sip.timer_d_ms", &td, NULL);
    llog(LOG_INFO, "sig", "[step5] txn_mgr_create capacity=%ld t1=%ld", max_calls, t1);
    txn_mgr_cfg_t tc = {ctx->arena[MEM_DOMAIN_SIGNAL],
                        ctx->arena[MEM_DOMAIN_PACKET], NULL,
                        (int)max_calls, ctx->tw,
                        (uint32_t)t1, (uint32_t)t2, (uint32_t)t4,
                        (uint32_t)td, tr_send_cb, s, NULL, NULL};
    if (txn_mgr_create(&tc, &s->txn) != NSBC_OK) {
        llog(LOG_CRIT, "sig", "[step5] txn_mgr_create FAILED");
        goto fail;
    }

    /* B2BUA 在 start 阶段创建（依赖 transport + registrar） */
    ctx->loc_db = s->loc;
    ctx->binding_count_fn = (uint64_t (*)(void *))loc_db_count;
    ctx->binding_count_ud = s->loc;
    ctx->bridge = s->bridge;
    ctx->txn_mgr = s->txn;
    ctx->ptable = s->ptable;
    ctx->sig_rt = s;
    dp_ctx_init(&s->dp_ctx);
    dp_oam_register_ctx(&s->dp_ctx);   /* OAM 诊断接口注册，供 dialplan.show 命令遍历 */
    return NSBC_OK;

fail:
    llog(LOG_CRIT, "sig", "signaling init failed");
    if (s->b2b)
        b2b_core_destroy(s->b2b);
    if (s->txn)
        txn_mgr_destroy(s->txn);
    if (s->dlg)
        dlg_mgr_destroy(s->dlg);
    if (s->loc)
        loc_db_destroy(s->loc);
    if (s->bridge)
        bridge_mgr_destroy(s->bridge);
    if (s->ptable)
        ptable_destroy(s->ptable);
    free(s);
    return NSBC_ERR;
}

/* TLS 证书热重载：nsbc-web 更新 ../tls/cert.pem + key.pem 后 kill SIGHUP 触发。
 * 读新 PEM → tls_ctx_server_new → 替换 s->tls → 更新 transport + WS listener。
 *
 * 安全保证（OpenSSL 1.1+ 引用计数）：
 *   - tls_conn_accept 内部 SSL_new(ctx) 会增加 ctx 的引用计数
 *   - 老连接持有的 SSL* 自己引用 ctx，ctx 引用计数不为 0 不会真正 free
 *   - 新连接从新 accept loop 拿到新 ctx（transport.cfg.tls_ctx 已替换）
 *   - tls_ctx_free(old_ctx) 安全：老连接引用它，内存延迟释放 */
int sig_reload_tls_certs(struct nsbc_ctx *ctx)
{
    sig_runtime_t *s = ctx ? (sig_runtime_t *)ctx->sig_rt : NULL;
    if (!s || !s->tls) {
        llog(LOG_WARN, "sig", "tls reload skipped: sig_runtime or tls not ready");
        return NSBC_NOTSUP;
    }
    cfg_t *cfg = ctx->cfg;

    /* 读 cert/key 路径（与 sig_start 同一段） */
    char cert[256] = {0}, key[256] = {0};
    const char *sp2 = NULL;
    cfg_get_str(cfg, "net.tls_cert", &sp2, NULL);
    if (sp2) cfg_resolve_path(cfg, sp2, cert, sizeof(cert));
    sp2 = NULL;
    cfg_get_str(cfg, "net.tls_key", &sp2, NULL);
    if (sp2) cfg_resolve_path(cfg, sp2, key, sizeof(key));

    if (!cert[0] || !key[0]) {
        llog(LOG_WARN, "sig", "tls reload skipped: cert/key path empty");
        return NSBC_ERR;
    }

    tls_cfg_t tlc = {cert, key, NULL, 0, 1};
    tls_ctx_t *new_tls = tls_ctx_server_new(&tlc);
    if (!new_tls) {
        llog(LOG_ERR, "sig", "tls reload failed: new ctx create failed (cert=%s)", cert);
        return NSBC_ERR;
    }

    /* 串行保护 s->tls 指针替换与旧 ctx 释放，避免 SIGHUP worker 与控制面并发 reload 触发 Double-Free */
    static pthread_mutex_t g_tls_reload_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&g_tls_reload_lock);
    tls_ctx_t *old = s->tls;
    s->tls = new_tls;
    sip_tr_set_tls_ctx(s->tr, new_tls);
    ws_listener_set_tls_ctx(new_tls);
    pthread_mutex_unlock(&g_tls_reload_lock);

    /* 释放旧 ctx（OpenSSL 1.1+ 引用计数：老连接还活着就延迟 free） */
    tls_ctx_free(old);

    llog(LOG_NOTICE, "sig", "✅ TLS cert hot-reloaded (cert=%s)", cert);
    return NSBC_OK;
}

static int sig_start(struct nsbc_ctx *ctx)
{
    sig_runtime_t *s = (sig_runtime_t *)ctx->sig_rt;
    cfg_t *cfg = ctx->cfg;

    long udp_port = 5060, tcp_port = 5060, tls_port = 5061;
    cfg_get_int(cfg, "net.sip_udp_port", &udp_port, NULL);
    cfg_get_int(cfg, "net.sip_tcp_port", &tcp_port, NULL);
    cfg_get_int(cfg, "net.sip_tls_port", &tls_port, NULL);
    int en_udp = 1, en_tcp = 1, en_tls = 0, reuseport = 1;
    cfg_get_bool(cfg, "sip.enable_udp", &en_udp, NULL);
    cfg_get_bool(cfg, "sip.enable_tcp", &en_tcp, NULL);
    cfg_get_bool(cfg, "net.tls_enabled", &en_tls, NULL);
    cfg_get_bool(cfg, "net.reuseport", &reuseport, NULL);
    long rcvbuf = 4096, sndbuf = 4096, maxmsg = 16384, connmax = 100000;
    cfg_get_int(cfg, "net.rcvbuf_kb", &rcvbuf, NULL);
    cfg_get_int(cfg, "net.sndbuf_kb", &sndbuf, NULL);
    cfg_get_int(cfg, "net.sip_max_msg", &maxmsg, NULL);
    cfg_get_int(cfg, "net.tcp_conn_max", &connmax, NULL);
    long per_ip_max = 0, idle_ms = 0;
    cfg_get_int(cfg, "net.tcp_conn_per_ip", &per_ip_max, NULL);
    cfg_get_int(cfg, "net.tcp_idle_timeout_ms", &idle_ms, NULL);
    char listen_ip_cpy[64] = "0.0.0.0";
    {
        const char *listen_ip = NULL;
        cfg_get_str(cfg, "net.sip_listen_ip", &listen_ip, NULL);
        if (listen_ip && listen_ip[0])
            snprintf(listen_ip_cpy, sizeof(listen_ip_cpy), "%s", listen_ip);
    }

    if (en_tls) {
        /* cert/key 同为 cfg 字符串：临时窗会互相覆盖，各自拷贝。 */
        char cert[256] = {0}, key[256] = {0};
        const char *sp2 = NULL;
        if (cfg_get_str(cfg, "net.tls_cert", &sp2, NULL) == NSBC_OK)
            cfg_resolve_path(cfg, sp2, cert, sizeof(cert));
        sp2 = NULL;
        if (cfg_get_str(cfg, "net.tls_key", &sp2, NULL) == NSBC_OK)
            cfg_resolve_path(cfg, sp2, key, sizeof(key));
        tls_cfg_t tlc = {cert, key, NULL, 0, 1};
        s->tls = tls_ctx_server_new(&tlc);
        if (!s->tls) {
            llog(LOG_CRIT, "sig", "TLS ctx create failed (cert=%s)", cert);
            return NSBC_ERR;
        }
    }

    sip_tr_cfg_t trc;
    memset(&trc, 0, sizeof(trc));
    trc.re = ctx->re;
    trc.mgr = ctx->mgr;  /* P3: 多 reactor 路由 */
    trc.listen_ip = listen_ip_cpy;
    trc.udp_port = (uint16_t)udp_port;
    trc.tcp_port = (uint16_t)tcp_port;
    trc.tls_port = (uint16_t)tls_port;
    trc.enable_udp = en_udp;
    trc.enable_tcp = en_tcp;
    trc.enable_tls = en_tls;
    trc.reuseport = reuseport;
    trc.rcvbuf_kb = (int)rcvbuf;
    trc.sndbuf_kb = (int)sndbuf;
    trc.max_msg = (size_t)maxmsg;
    trc.tcp_conn_max = (int)connmax;
    trc.tcp_conn_per_ip = (int)per_ip_max;
    trc.tcp_idle_timeout_ms = (int)idle_ms;
    trc.tls_ctx = s->tls;
    trc.rx = b2b_on_rx;
    trc.rx_ud = NULL; /* b2b 构造后用 sip_tr_set_rx_ud 回填 */
    if (sip_tr_create(&trc, &s->tr) != NSBC_OK) {
        llog(LOG_CRIT, "sig", "sip transport create failed");
        return NSBC_ERR;
    }
    ctx->sip_tr = s->tr; /* 挂载到 nsbc_ctx，供 outreg/b2b 等兄弟模块只读查询 */

    /* 启动时同步 profiles 端口到 transport：profiles 可能在 Web 端启动序列里
     * 先于 transport 创建被推送 reload（此时 ctx->sip_tr 还挂 NULL → 跳过）；
     * transport 创建好后这里补做一次，确保所有 profile 配置的端口都被监听。 */
    {
        int src = sip_tr_sync_from_profiles(s->tr);
        llog(LOG_INFO, "sig", "startup sip_tr_sync_from_profiles rc=%d", src);
    }

    /* registrar 需要 transport 发送应答，在 transport 就绪后创建 */
    const char *secret = NULL;
    cfg_get_str(cfg, "sip.digest_secret", &secret, NULL);
    /* cfg_get_str 用 __thread 临时 buffer，后续 cfg_get_int 会覆盖！必须立即 strdup */
    if (secret) {
        s->digest_secret = strdup(secret);
        if (!s->digest_secret) {
            llog(LOG_ERR, "sig", "failed to copy registrar digest secret");
            return NSBC_NOMEM;
        }
    }
    llog(LOG_INFO, "sig", "registrar cfg: digest_secret_configured=%d",
         s->digest_secret != NULL);
    long minexp = 60, defexp = 3600, maxexp = 3600;
    /* FS sip-force-expires: 0=不强制；>0=完全覆盖客户端 exp（公网部署推荐 1800） */
    long force_exp = 0, jitter = 0;
    /* FS multiple-registrations: 1=允许多 Contact；0=只保留最新 */
    long multi = 1, max_ext = 0, force_ok = 0;
    /* REGISTER 消耗极少资源 → 开源默认不限流（0）。
     * 核心并发限制只在 INVITE 侧 sip.max_concurrent_calls 做。
     * 生产环境如需防注册风暴，可显式设 registrar.rps_per_ip / rps_per_aor / rps_global。 */
    long ipcps = 0, aorcps = 0, gcps = 0;
    cfg_get_int(cfg, "registrar.min_expires", &minexp, NULL);
    cfg_get_int(cfg, "registrar.default_expires", &defexp, NULL);
    cfg_get_int(cfg, "registrar.max_expires", &maxexp, NULL);
    cfg_get_int(cfg, "registrar.force_expires", &force_exp, NULL);
    cfg_get_int(cfg, "registrar.expires_jitter_s", &jitter, NULL);
    cfg_get_int(cfg, "registrar.multiple_registrations", &multi, NULL);
    cfg_get_int(cfg, "registrar.max_registrations_per_ext", &max_ext, NULL);
    cfg_get_int(cfg, "registrar.force_register_ok", &force_ok, NULL);
    s->force_register_ok = (int)force_ok; /* ★ 缓存到 sig_runtime，避免 resolve_cb 访问不透明 reg_core_t 内部 */
    cfg_get_int(cfg, "registrar.rps_per_ip", &ipcps, NULL);
    cfg_get_int(cfg, "registrar.rps_per_aor", &aorcps, NULL);
    cfg_get_int(cfg, "registrar.rps_global", &gcps, NULL);
    reg_cfg_t rc;
    memset(&rc, 0, sizeof(rc));
    rc.db = s->loc;
    rc.tr = s->tr;
    rc.ha1_cb = ctx->ha1_cb;
    rc.ha1_ud = ctx->ha1_ud;
    rc.realm = s->realm;
    rc.digest_secret = s->digest_secret;
    rc.nonce_ttl_ms = 300000;
    rc.min_expires = (int)minexp;
    rc.max_expires = (int)maxexp;
    rc.default_expires = (int)defexp;
    rc.force_expires = (int)force_exp;
    rc.expires_jitter_s = (int)jitter;
    rc.multiple_registrations = (int)multi;
    rc.max_registrations_per_ext = (int)max_ext;
    rc.force_register_ok = (int)force_ok;  /* ★ 调试开关：一行 YAML 跳过 auth */
    rc.ip_cps = (int)ipcps;
    rc.aor_cps = (int)aorcps;
    rc.global_cps = (int)gcps;
    rc.retry_after_s = 30;
    {
        /* RFC 3608 Service-Route：空 = 不发（默认，见 registrar.h 注释） */
        const char *srh = NULL;
        cfg_get_str(cfg, "registrar.service_route_host", &srh, NULL);
        if (srh && *srh)
            snprintf(rc.service_route_host, sizeof(rc.service_route_host),
                     "%s", srh);
    }
    if (reg_core_create(&rc, &s->reg) != NSBC_OK)
        return NSBC_ERR;
    ctx->reg_core = s->reg;

    /* B2BUA：REGISTER 入口挂 registrar，SDP/end 回调挂 media bridge */
    b2b_cfg_t bc;
    memset(&bc, 0, sizeof(bc));
    bc.tr = s->tr;
    bc.dlg = s->dlg;
    bc.txn = s->txn;
    bc.tw = ctx->tw;
    bc.sig_arena = ctx->arena[MEM_DOMAIN_SIGNAL];
    bc.pkt_arena = ctx->arena[MEM_DOMAIN_PACKET];
    long cap = SIG_MAX_CALLS_DEFAULT;
    cfg_get_int(cfg, "core.max_calls", &cap, NULL);
    /* Cap b2b to 3000 — each call ~48KB, 3K × 48KB = 144MB, fits arena */
    if (cap > 3000) {
        llog(LOG_WARN, "sig",
             "configured max_calls=%ld clamped to %ld for b2b session slab (b2b arena budget)",
             cap, 3000L);
        cap = 3000;
    }
    if (cap < 1) cap = 1;
    bc.capacity = (int)cap;
    bc.local_host = s->local_host;
    bc.local_udp_port = (int)udp_port;
    /* REQ-NAT-001：出站 NAT 公网 IP（FreeSWITCH ext-sip-ip / ext-rtp-ip 等效）
     * 空字符串=关闭 NAT 改写，出站 Via/Contact/SDP 走 local_host。
     * cfg_get_str 返回 __thread 临时 buffer，立即 strdup 保证生命周期 */
    const char *ext_sip_ip = NULL;
    cfg_get_str(cfg, "sip.external_sip_ip", &ext_sip_ip, NULL);
    if (ext_sip_ip && ext_sip_ip[0]) bc.external_sip_ip = strdup(ext_sip_ip);
    const char *ext_rtp_ip = NULL;
    cfg_get_str(cfg, "sip.external_rtp_ip", &ext_rtp_ip, NULL);
    if (ext_rtp_ip && ext_rtp_ip[0]) bc.external_rtp_ip = strdup(ext_rtp_ip);
    bc.realm = s->realm;
    bc.resolve = resolve_cb;
    bc.resolve_ud = s;
    bc.media = media_confirm_cb;
    bc.media_ud = s->bridge;
    /* Phase 0: 以下六处 b2b_cfg_t 单槽字段（media_view/offer_hook/answer_hook/
     * on_register/on_unmatched_resp/cdr_emit）已全部移到 b2bua.c 全局多槽 hook 链：
     *   b2b_sdp_hook_add(B2B_SDP_OFFER/ANSWER, ...)    ← signaling init 里注册 bridge_offer/answer_hook
     *   b2b_register_hook_add(reg_on_register, ...)    ← signaling init 里注册
     *   b2b_media_view_hook_add(media_view_cb, ...)    ← signaling init 里注册
     *   b2b_resp_hook_add(..., outreg)                 ← outreg_init 自己注册
     *   b2b_cdr_hook_add(..., billing)                 ← billing_init 自己注册
     * b2bua.h L298-300 注释已声明这些字段移除，signaling 不再桥接它们。 */
    bc.on_end = sig_on_end_cb;
    bc.end_ud = s;  /* sig_on_end_cb 需要 s->bridge + s->ctx */
    bc.on_caller = sig_on_caller_cb;
    bc.caller_ud = s;
    /* Ring NoAnswer 超时（P0 PBX 基础）：配置单位秒，内部换算 ms；默认 60s */
    long rna_s = 60;
    cfg_get_int(cfg, "sip.ring_noanswer_timeout_s", &rna_s, NULL);
    bc.ring_noanswer_ms = (uint32_t)rna_s * 1000u;
    /* REQ-DP-TIMEOUT-001：originate B-leg 等待接通的默认超时（秒→ms；默认 50s）。
     * 0=回退 ring_noanswer_ms（后面 arm_noanswer_timer 决策链里处理）。 */
    long octo_s = 50;
    cfg_get_int(cfg, "sip.originate_call_timeout_s", &octo_s, NULL);
    bc.originate_call_timeout_ms = (uint32_t)((octo_s > 0) ? octo_s * 1000u : 0);
    /* REQ-ORIGINATE-005：originate 呼出通话时长上限（秒→ms；默认 0=不限） */
    long oct_s = 0;
    cfg_get_int(cfg, "sip.originate_caller_timeout_s", &oct_s, NULL);
    bc.originate_caller_timeout_ms = (uint32_t)((oct_s > 0) ? oct_s * 1000u : 0);
    /* REQ-SIP-DIV-001 P0：302/380 自动重定向 */
    int ar = 1;
    cfg_get_bool(cfg, "sip.auto_redirect_302", &ar, NULL);
    bc.auto_redirect_302 = ar;
    long max_redir = 5;
    cfg_get_int(cfg, "sip.max_redirects", &max_redir, NULL);
    bc.max_redirects = (int)max_redir;
    /* REQ-ARCH-015：全局并发硬限制（默认 0=不限，生产环境建议设值） */
    long max_cc = 0;
    cfg_get_int(cfg, "sip.max_concurrent_calls", &max_cc, NULL);
    bc.max_concurrent_calls = (uint32_t)(max_cc < 0 ? 0 : max_cc);
    /* REQ-ARCH-015：per-AoR 并发硬限制（默认 0=不限） */
    long max_per_aor = 0;
    cfg_get_int(cfg, "sip.max_inflight_per_aor", &max_per_aor, NULL);
    bc.max_inflight_per_aor = (uint32_t)(max_per_aor < 0 ? 0 : max_per_aor);
    /* REQ-SIP-016：早期媒体超时（默认 30s，0=不限制） */
    long early_max = 30;
    cfg_get_int(cfg, "sip.early_media_max_s", &early_max, NULL);
    bc.early_media_max_s = (uint32_t)(early_max < 0 ? 0 : early_max);
    /* P1-12: route_table -> b2bua.c cli_tu INVITE 401/407 challenge HA1 */
    bc.rt = __atomic_load_n(&ctx->rt, __ATOMIC_ACQUIRE);
    if (b2b_core_create(&bc, &s->b2b) != NSBC_OK) {
        llog(LOG_CRIT, "sig", "b2b core create failed");
        /* 创建失败时所有权仍在本地：strdup 的 ext IP 需释放，避免每次启动重试泄漏 */
        free((void *)bc.external_sip_ip);
        free((void *)bc.external_rtp_ip);
        return NSBC_ERR;
    }
    ctx->b2b = s->b2b;

    /* 会议外呼入会：`conference <url> dial uri <uri>` 走 originate 单腿接会议 */
    conf_set_dial_fn(conf_dial_originate_cb, s->b2b);

    /* Phase 0: 四组多槽自注册 —— 把旧硬编码桥接线换成模块自注册
     * （旧 bc.media_view/offer_hook/answer_hook/on_register 字段已从 b2b_cfg_t 删掉）*/
    {
        /* REGISTER 入口 → registrar */
        int arc1 = b2b_register_hook_add(reg_on_register, s->reg);
        llog(LOG_INFO, "sig", "Phase 0: b2b_register_hook_add registrar arc=%d", arc1);

        /* SDP offer/answer → media_bridge */
        int arc2 = b2b_sdp_hook_add(B2B_SDP_OFFER, bridge_offer_hook, s->bridge);
        llog(LOG_INFO, "sig", "Phase 0: b2b_sdp_hook_add OFFER arc=%d", arc2);
        int arc3 = b2b_sdp_hook_add(B2B_SDP_ANSWER, bridge_answer_hook, s->bridge);
        llog(LOG_INFO, "sig", "Phase 0: b2b_sdp_hook_add ANSWER arc=%d", arc3);
        /* B 发起 re-INVITE 的对称逐腿终结 */
        int arc3r = b2b_sdp_hook_add(B2B_SDP_OFFER_REV, bridge_offer_hook_rev, s->bridge);
        llog(LOG_INFO, "sig", "Phase 0: b2b_sdp_hook_add OFFER_REV arc=%d", arc3r);
        int arc3rr = b2b_sdp_hook_add(B2B_SDP_ANSWER_REV, bridge_answer_hook_rev, s->bridge);
        llog(LOG_INFO, "sig", "Phase 0: b2b_sdp_hook_add ANSWER_REV arc=%d", arc3rr);

        /* Media View → signaling 自己的 media_view_cb（bridge 内部查状态）*/
        int arc4 = b2b_media_view_hook_add(media_view_cb, s->bridge);
        llog(LOG_INFO, "sig", "Phase 0: b2b_media_view_hook_add arc=%d", arc4);
    }

    /* Phase 5 XL: SIP endpoint 注册到 endpoint_registry
     * b2b_server_tu INVITE 分支会先 try_accept，找到就委托 sip_ep_handle_invite
     * （内部解包 sip_invite_ctx_t 然后调 handle_new_invite）。
     * 未找到 endpoint → fallback 到原有 handle_new_invite 路径。 */
    {
        int rc = endpoint_registry_register(&sip_endpoint_ops);
        if (rc == NSBC_OK)
            llog(LOG_INFO, "sig", "Phase 5 XL: sip_endpoint_ops registered");
        else
            llog(LOG_WARN, "sig", "Phase 5 XL: sip_endpoint_ops register rc=%d (may already exist)", rc);
    }

    /* 至此 b2b 就绪，回填两个后置入口（reactor 尚未运行）：
     * 事务层新服务端事务上送口、transport 收包口 */
    txn_mgr_set_server_tu(s->txn, b2b_server_tu, s->b2b);
    sip_tr_set_rx_ud(s->tr, s->b2b);

    /* ---- 分机预填充（P0） ---- */
    const char *exts = NULL;
    cfg_get_str(ctx->cfg, "sip.extensions", &exts, NULL);
    if (exts && exts[0]) {
        ep_extensions_load(exts);
    }

    /* ---- Dialplan 规则加载（P0 + REQ-REC-003 扩展） ----
     * 格式："match_pattern:layer:target[:strip][:add_prefix][:recording=start|stop]" 多条 '|' 分隔
     * layer: 0=EXT, 1=BIZ, 2=OUT
     * 可选第 6 段：recording=start → 命中后自动开启录音；recording=stop → 命中后停止。
     *              也支持裸 recording（等价 start），大小写不敏感。
     * 例："40XX:0:ext-{called}:2::recording=start|90:2:trunk-mgw:0:recording=start" */
    const char *dp_cfg = NULL;
    cfg_get_str(ctx->cfg, "dialplan.rules", &dp_cfg, NULL);
    if (dp_cfg && dp_cfg[0]) {
        dp_table_t *tbl = calloc(1, sizeof(*tbl));
        if (tbl && dp_table_init(tbl, 64) == NSBC_OK) {
            char *dup = strdup(dp_cfg);
            if (dup) {
                uint32_t rid = 1;
                char *saveptr = NULL;
                for (char *rule = strtok_r(dup, "|", &saveptr); rule;
                     rule = strtok_r(NULL, "|", &saveptr)) {
                    while (*rule == ' ' || *rule == '\t') ++rule;
                    if (!*rule) continue;
                    /* 拆分 3-6 段（冒号分隔） */
                    char *f[6] = {0};
                    int fn = 0;
                    f[fn++] = rule;
                    for (char *p = rule; *p && fn < 6; ++p) {
                        if (*p == ':') {
                            *p = '\0';
                            f[fn++] = p + 1;
                        }
                    }
                    if (fn < 3) continue;
                    dp_rule_t r;
                    memset(&r, 0, sizeof(r));
                    r.id = rid++;
                    r.layer = (dp_layer_t)(f[1][0] - '0');
                    if (r.layer >= DP_LAYER_CNT) continue;
                    r.enabled = 1;
                    r.prio = 100;
                    r.perm = 0;
                    r.immediate = 0;
                    strncpy(r.match.pattern, f[0], sizeof(r.match.pattern) - 1);
                    r.match.type = PM_DIGIT;
                    strncpy(r.target, f[2], sizeof(r.target) - 1);
                    if (fn >= 4 && f[3][0])
                        r.strip = (uint8_t)atoi(f[3]);
                    if (fn >= 5 && f[4][0])
                        strncpy(r.add_prefix, f[4], sizeof(r.add_prefix) - 1);
                    /* 第 6 段可选：recording=start/stop 或裸 recording */
                    if (fn >= 6 && f[5][0])
                        r.rec_action = recording_parse_action(f[5]);
                    dp_rule_add(tbl, &r);
                }
                free(dup);
            }
            dp_table_sort(tbl);
            /* old 传 NULL：由 dialplan.c 内部 60s 退休链接管旧表，严禁立即 free 旧表 */
            dp_ctx_publish(&s->dp_ctx, tbl, NULL);
            llog(LOG_INFO, "sig", "dialplan loaded %zu rules (from cfg dialplan.rules)", tbl->count);
        }
    }

    dp_table_t *cur_dp = __atomic_load_n(&s->dp_ctx.active, __ATOMIC_ACQUIRE);
    llog(LOG_INFO, "sig", "dialplan pre-check: active=%p", (void*)cur_dp);

    /* §15 Fallback：两条路径都没加载（active 仍 NULL）→ 注入默认规则表。
     * ★ 2026-11-17：加入拨号计划 ai_dialog 触发 — 只有显式匹配
     * 9999 才挂 "answer+ai" app_chain，所有其他分机对打不再误进 AI 管道。 */
    if (cur_dp == NULL) {
        llog(LOG_NOTICE, "sig", "dialplan fallback: active was NULL, building default rules");
        dp_table_t *tbl = calloc(1, sizeof(*tbl));
        if (tbl && dp_table_init(tbl, 6) == NSBC_OK) {
            /* rule 1: 9999 → AI agent（最高优先级 prio=0）
             * target="local:ai" 触发单腿本地媒体（A 腿本地接通、无 B 腿），
             * app_chain 只有 "ai"（由 ai_dialog 内循环 + ai_agent 接管对话），
             * 其他任何分机对打都不会误进 ai_dialog。与 DB dialplan_rules 一致。*/
            dp_rule_t r_ai;
            memset(&r_ai, 0, sizeof(r_ai));
            r_ai.enabled = 1;
            r_ai.prio = 0;       /* 最高优先级 */
            r_ai.perm = 0;
            snprintf(r_ai.profile_name, sizeof(r_ai.profile_name), "internal");
            snprintf(r_ai.target, sizeof(r_ai.target), "local:ai");
            pm_init(&r_ai.match, PM_EXACT, "9999", 0, 0);
            /* app_chain: 仅 ai（local_media 分支自行回 200 OK） */
            static dp_app_action_t ai_chain[] = {
                { "ai", "" },
            };
            dp_rule_set_app_chain(&r_ai, ai_chain, sizeof(ai_chain)/sizeof(ai_chain[0]));
            dp_rule_add(tbl, &r_ai);

            /* rule 2: [123]XX → 内部分机（prio=100，常规分机号）
             * 挂 answer app（自动 200 OK） */
            dp_rule_t r_ext;
            memset(&r_ext, 0, sizeof(r_ext));
            r_ext.enabled = 1;
            r_ext.prio = 100;
            r_ext.perm = 0;
            snprintf(r_ext.profile_name, sizeof(r_ext.profile_name), "internal");
            snprintf(r_ext.target, sizeof(r_ext.target), "extension:${called}");
            pm_init(&r_ext.match, PM_DIGIT, "_[123]XX", 0, 0);
            static dp_app_action_t ext_chain[] = {
                { "answer", "" },
            };
            dp_rule_set_app_chain(&r_ext, ext_chain, 1);
            dp_rule_add(tbl, &r_ext);

            /* rule 3: external → SIPp UAS 直连 */
            dp_rule_t r_ext2;
            memset(&r_ext2, 0, sizeof(r_ext2));
            r_ext2.enabled = 1;
            r_ext2.prio = 100;
            r_ext2.perm = 0;
            snprintf(r_ext2.profile_name, sizeof(r_ext2.profile_name), "internal");
            snprintf(r_ext2.target, sizeof(r_ext2.target), "extension:${called}");
            pm_init(&r_ext2.match, PM_RANGE, "", 1, 32);
            dp_rule_add(tbl, &r_ext2);

            /* rule 4: external profile → SIPp UAS 直连 */
            dp_rule_t r_sipp;
            memset(&r_sipp, 0, sizeof(r_sipp));
            r_sipp.enabled = 1;
            r_sipp.prio = 100;
            r_sipp.perm = 0;
            snprintf(r_sipp.profile_name, sizeof(r_sipp.profile_name), "external");
            snprintf(r_sipp.target, sizeof(r_sipp.target), "sip:${called}@10.0.0.120:5090");
            pm_init(&r_sipp.match, PM_RANGE, "", 1, 32);
            dp_rule_add(tbl, &r_sipp);

            dp_table_sort(tbl);
            llog(LOG_INFO, "sig",
                 "dialplan fallback table: count=%zu "
                 "[9999→AI(prio=0), [123]XX→ext(prio=100), all→ext, external→sipp]",
                 tbl->count);
            /* old 传 NULL：由 dialplan.c 内部 60s 退休链接管旧表，严禁立即 free 旧表 */
            dp_ctx_publish(&s->dp_ctx, tbl, NULL);
            llog(LOG_NOTICE, "sig", "dialplan fallback: published active=%p (AI route ready)",
                 (void*)tbl);
        } else {
            llog(LOG_ERR, "sig", "dialplan fallback FAILED: tbl=%p init_rc=%d",
                 (void*)tbl, tbl ? dp_table_init(tbl, 6) : -999);
            if (tbl) dp_table_free(tbl);
        }
    } else {
        /* cur_dp 在旧表 60s 退休链保护下仍可安全读取 */
        llog(LOG_NOTICE, "sig", "dialplan pre-loaded: active=%p count=%zu first_profile='%s'",
             (void*)cur_dp, cur_dp->count,
             cur_dp->count > 0 ? cur_dp->rules[0].profile_name : "");
    }

    sweep_arm(s);
    boot_clear_arm(s);
    cc_tick_arm(s);
    llog(LOG_NOTICE, "sig",
         "signaling up udp=%s:%ld tcp=%ld tls=%d realm=%s media=%s",
         listen_ip_cpy, en_udp ? udp_port : 0, en_tcp ? tcp_port : 0,
         en_tls ? (int)tls_port : 0, s->realm, s->local_host);

    /* outreg 在此之后绑定 transport + local_host（outreg init 在 level 3，
     * 此时 ctx->sip_tr 还是 NULL；signaling 在 level 4 才创建 transport）。 */
    outreg_bind_transport(s->tr, s->local_host);

    /* ---- STUN Server（REQ-WEBRTC-001 Phase 1） ---- */
    {
        int stun_enabled = 1;
        long stun_port = 3478;
        cfg_get_bool(ctx->cfg, "nat.stun.enabled", &stun_enabled, NULL);
        cfg_get_int(ctx->cfg, "nat.stun.port", &stun_port, NULL);
        stun_server_init((uint16_t)stun_port, stun_enabled);
        stun_server_start();
    }

    /* ---- WebSocket Listener (RFC 7118) ----
     * WS rx 回调：sig_ws_rx → 把 ws_conn* 塞进 nsbc_sa_t padding，
     * proto 标记 SIP_TR_WS/WSS → sip_tr_send 走 WS 发送分支。 */
    {
        int ws_enabled = 1, ws_tls = 1;
        long ws_port = 5062;
        cfg_get_bool(ctx->cfg, "sip.ws.enabled", &ws_enabled, NULL);
        cfg_get_int(ctx->cfg, "sip.ws.port", &ws_port, NULL);
        cfg_get_bool(ctx->cfg, "sip.ws.tls", &ws_tls, NULL);
        void *ws_tls_ctx = ws_tls ? s->tls : NULL;   /* 复用 SIP TLS ctx */
        sig_ws_bridge_init(s->tr, ws_tls ? SIP_TR_WSS : SIP_TR_WS);
        ws_listener_init((uint16_t)ws_port, ws_tls, ws_enabled, ws_tls_ctx,
                         sig_ws_bridge_rx, ctx);
        /* REQ-CALL-HANGUP-001：WS/WSS 异常掉线（TCP RST、半开、pong 超时）时
         * 终止绑定在该 conn 上的呼叫，向 SIP 对端补发 BYE/CANCEL。 */
        ws_listener_set_close_cb(sig_ws_close_cb, ctx);
        ws_listener_start();
    }

    return NSBC_OK;
}

static void sig_stop(struct nsbc_ctx *ctx)
{
    sig_runtime_t *s = (sig_runtime_t *)ctx->sig_rt;
    if (!s)
        return;
    tw_del(ctx->tw, &s->sweep_node);
    tw_del(ctx->tw, &s->boot_clear_node);
    tw_del(ctx->tw, &s->cc_tick_node);

    /* Phase 0: 先卸载所有 hook（阻止新回调进来），再 destroy b2b/reg/bridge */
    {
        /* REQ-CALL-HANGUP-001：b2b 销毁前先注销 WS 关闭回调，避免 worker 线程
         * 在 b2b_destroy 期间拿着旧指针调用 b2b_terminate_ws_conn。 */
        ws_listener_set_close_cb(NULL, NULL);
        /* 先停 WS listener（join accept/worker）并摘除其 TLS ctx 引用，
         * 防止后续 tls_ctx_free(s->tls) 后 WSS accept 线程仍访问旧 ctx（UAF） */
        ws_listener_set_tls_ctx(NULL);
        ws_listener_stop();
        b2b_register_hook_rm(reg_on_register, s->reg);
        b2b_sdp_hook_rm(B2B_SDP_OFFER, bridge_offer_hook, s->bridge);
        b2b_sdp_hook_rm(B2B_SDP_ANSWER, bridge_answer_hook, s->bridge);
        b2b_sdp_hook_rm(B2B_SDP_OFFER_REV, bridge_offer_hook_rev, s->bridge);
        b2b_sdp_hook_rm(B2B_SDP_ANSWER_REV, bridge_answer_hook_rev, s->bridge);
        b2b_media_view_hook_rm(media_view_cb, s->bridge);
        llog(LOG_INFO, "sig", "Phase 0: all b2b hooks unregistered");
    }

    /* Phase 5 XL: 先 unregister SIP endpoint（阻止新 INVITE 进来），再 destroy b2b */
    {
        int rc = endpoint_registry_unregister("sip");
        if (rc == NSBC_OK)
            llog(LOG_INFO, "sig", "Phase 5 XL: sip_endpoint_ops unregistered");
        else
            llog(LOG_WARN, "sig", "Phase 5 XL: sip_endpoint_ops unregister rc=%d", rc);
    }

    if (s->b2b) {
        fprintf(stderr, "[sig_stop] b2b_core_destroy... "); fflush(stderr);
        b2b_core_destroy(s->b2b);
        s->b2b = NULL;
        ctx->b2b = NULL;
        fprintf(stderr, "done\n"); fflush(stderr);
    }
    if (s->reg) {
        fprintf(stderr, "[sig_stop] reg_core_destroy... "); fflush(stderr);
        reg_core_destroy(s->reg);
        s->reg = NULL;
        ctx->reg_core = NULL;
        fprintf(stderr, "done\n"); fflush(stderr);
    }
    if (s->tr) {
        fprintf(stderr, "[sig_stop] sip_tr_destroy... "); fflush(stderr);
        sip_tr_set_tls_ctx(s->tr, NULL);
        sip_tr_destroy(s->tr);
        s->tr = NULL;
        fprintf(stderr, "done\n"); fflush(stderr);
    }
    if (s->tls) {
        fprintf(stderr, "[sig_stop] tls_ctx_free... "); fflush(stderr);
        tls_ctx_free(s->tls);
        s->tls = NULL;
        fprintf(stderr, "done\n"); fflush(stderr);
    }
    /* ---- STUN Server 停在 transport 销毁之后 ---- */
    fprintf(stderr, "[sig_stop] stun_server_stop... "); fflush(stderr);
    stun_server_stop();
    fprintf(stderr, "done\n"); fflush(stderr);
    /* ---- WebSocket Listener 已在前面 b2b/reg/tls 释放前停止 ---- */
    sig_ws_bridge_shutdown();
}

static void sig_fini(struct nsbc_ctx *ctx)
{
    sig_runtime_t *s = (sig_runtime_t *)ctx->sig_rt;
    if (!s)
        return;
    /* start 失败路径下 stop 可能未被调用，此处幂等兜底 */
    if (s->tr || s->reg || s->b2b || s->tls)
        sig_stop(ctx);
    if (s->txn)
        txn_mgr_destroy(s->txn);
    if (s->dlg)
        dlg_mgr_destroy(s->dlg);
    if (s->loc)
        loc_db_destroy(s->loc);
    if (s->bridge)
        bridge_mgr_destroy(s->bridge);
    if (s->ptable)
        ptable_destroy(s->ptable);
    dp_ctx_fini(&s->dp_ctx);
    free(s->digest_secret);
    ctx->sig_rt = NULL;
    ctx->b2b = NULL;
    ctx->loc_db = NULL;
    ctx->bridge = NULL;
    ctx->txn_mgr = NULL;
    ctx->ptable = NULL;
    free(s);
}

/* =====================================================================
 * sig_sdp_extract_cdr —— 从 answer SDP 提取首个 audio media 的 codec 名 + peer addr:port
 *
 * 零拷贝、幂等、P0 降级友好：
 *   - sdp_parse 失败 → 全空，返回 -1
 *   - 无 audio media 但有 video → 取 video（fallback，极少数场景如 T.38）
 *   - 所有 media port=0（hold/rejected）→ peer 为空
 *   - codec build 失败 → codec 为空
 * 非 static：core 层内跨文件（b2bua.c b2b_emit_cdr END 复用，同 sig_dp_ctx
 * 先例），签名不入公共头，调用方 extern 声明。
 * ===================================================================== */
int sig_sdp_extract_cdr(const char *sdp_buf, size_t sdp_len,
                                char *codec_out, size_t codec_sz,
                                char *peer_out,  size_t peer_sz)
{
    sdp_t sdp;
    if (!sdp_buf || sdp_len == 0 || !codec_out || !peer_out)
        return -1;
    codec_out[0] = '\0';
    peer_out[0]  = '\0';

    nsbc_rc_t rc = sdp_parse(&sdp, sdp_buf, sdp_len);
    if (rc != NSBC_OK) return -1;

    /* 找首个 audio media（port>0 / !rejected），找不到 fallback video */
    const sdp_media_t *target = NULL;
    for (int i = 0; i < sdp.nmedia; i++) {
        const sdp_media_t *m = &sdp.media[i];
        if (m->port == 0 || m->rejected) continue;
        if (m->type == SDP_M_AUDIO) { target = m; break; }
    }
    if (!target) {
        for (int i = 0; i < sdp.nmedia; i++) {
            const sdp_media_t *m = &sdp.media[i];
            if (m->port == 0 || m->rejected) continue;
            if (m->type == SDP_M_VIDEO || m->type == SDP_M_TEXT) { target = m; break; }
        }
    }
    if (!target) return -1;

    /* codec：lazy build → 取首个 negotiated codec 的 enc name（rtpmap 原始令牌） */
    if (sdp_media_build_codecs(&sdp, (sdp_media_t *)target) == NSBC_OK && target->ncodecs > 0) {
        const sip_tok_t *enc = &target->codecs[0].enc;
        if (enc->p && enc->len > 0 && enc->len < codec_sz) {
            memcpy(codec_out, enc->p, enc->len);
            codec_out[enc->len] = '\0';
        }
    }

    /* peer IP:port —— 先查 media 级 conn（c=IN IP4 ...），缺则回落会话级 */
    const sdp_conn_t *conn = sdp_media_effective_conn(&sdp, (sdp_media_t *)target);
    if (conn && conn->addr.p && conn->addr.len > 0) {
        /* hold 状态：conn.addr 是 0.0.0.0 或 ::，跳过 */
        int is_hold = 0;
        if (conn->addrtype.p && conn->addrtype.len == 3 &&
            strncmp(conn->addrtype.p, "IP6", 3) == 0) {
            /* IPv6：:: */
            if (conn->addr.len == 2 && conn->addr.p[0] == ':' && conn->addr.p[1] == ':')
                is_hold = 1;
        } else {
            /* IPv4：0.0.0.0 */
            if (conn->addr.len == 7 && strncmp(conn->addr.p, "0.0.0.0", 7) == 0)
                is_hold = 1;
        }
        if (!is_hold && target->port > 0) {
            snprintf(peer_out, peer_sz, "%.*s:%d",
                     (int)conn->addr.len, conn->addr.p, target->port);
        }
    }
    return 0;
}

static const char *sig_deps[] = {NULL}; /* P0 去掉 endpoints 依赖（mod/ 未纳入构建） */

/* dp 上下文访问器（stub_mods.c 的 dp_rules_reload_json 经此换表；
 * 非 static：core 层内跨文件，签名不入公共头避免暴露 sig_runtime_t）。
 * sig_rt 未挂载（signaling init 前/fini 后）返回 NULL。 */
dp_ctx_t *sig_dp_ctx(void)
{
    nsbc_ctx_t *c = nsbc_get_ctx();
    sig_runtime_t *s = c ? (sig_runtime_t *)c->sig_rt : NULL;
    return s ? &s->dp_ctx : NULL;
}

/* ================================================================
 * WS Bridge: ws_rx_fn → b2b_on_rx(SIP_TR_WS/WSS, ...)
 *
 * conn 指针藏在 nsbc_sa_t 的 sockaddr_storage padding 里：
 *   ss_family = AF_UNSPEC (0)
 *   最后 8B (__ss_padding 或 __ss_align) 存 ws_conn*
 *
 * sip_tr_send 里看到 proto=SIP_TR_WS && family=AF_UNSPEC →
 * 取出 conn → ws_conn_send()。
 * ================================================================ */

static sip_transport_t *g_ws_bridge_tr = NULL;
sip_tr_proto_t   g_ws_bridge_proto = SIP_TR_WS;

static void sig_ws_bridge_init(sip_transport_t *tr, sip_tr_proto_t proto)
{
    g_ws_bridge_tr = tr;
    g_ws_bridge_proto = proto;
}

static void sig_ws_bridge_shutdown(void)
{
    g_ws_bridge_tr = NULL;
}

static void sig_ws_bridge_rx(void *ud, const char *buf, size_t len, void *conn)
{
    /* ud = ctx（ws_listener_init 传入）。直接用 ctx->b2b（L1447 已赋值），
     * 不绕 ctx->sig_rt→s→b2b（那条链理论上等价，但历史上出现过 b2b core not ready 的 drop）。
     * ctx->b2b 和 TCP SIP 入口用的是同一个 b2b_core_t*。 */
    struct nsbc_ctx *ctx = (struct nsbc_ctx *)ud;
    b2b_core_t *b2b = ctx ? (b2b_core_t *)ctx->b2b : NULL;
    if (!b2b) {
        llog(LOG_WARN, "ws", "rx drop: b2b core not ready (%zuB)", len);
        return;
    }

    /* 构造 src — 藏 ws_conn* */
    nsbc_sa_t src;
    nsbc_sa_clear(&src);
    struct sockaddr_storage *ss = &src.ss;
    ss->ss_family = AF_UNSPEC;
    /* 把 conn 指针塞进 padding 区（sockaddr_storage 至少 128B）
     * 注意：conn 是 void*，必须用 sizeof(conn)（指针本身大小），
     * 不能用 sizeof(*conn) — void* 解引用是 void，sizeof(void)==1！ */
    size_t sz = sizeof(conn);
    memcpy(((char *)ss) + sizeof(struct sockaddr_storage) - sz, &conn, sz);
    llog(LOG_DEBUG, "ws-bridge", "rx: conn=%p stored, family=%d, sizeof_ss=%zd",
         conn, ss->ss_family, sizeof(*ss));

    /* local 填占位 */
    nsbc_sa_t local;
    nsbc_sa_clear(&local);

    llog(LOG_DEBUG, "ws", "rx %zuB SIP msg via %s", len,
         g_ws_bridge_proto == SIP_TR_WSS ? "WSS" : "WS");

    /* siptrace RX — WS/WSS（与 UDP on_udp_event / TCP frame_cb 对称） */
    sip_tr_rx_trace(g_ws_bridge_proto, NULL, 0, buf, len);

    b2b_on_rx(b2b, g_ws_bridge_proto, &src, &local, buf, len);
}

/* REQ-CALL-HANGUP-001：WS 连接异常关闭 → 终止绑定其上的呼叫。
 * 由 ws_listener worker 线程在 conn 已从 epoll 摘除、发送队列清空后调用一次；
 * ud = ctx（注册时传入）。b2b 已销毁时直接忽略（teardown 竞态）。 */
static void sig_ws_close_cb(void *ud, void *conn)
{
    nsbc_ctx_t *ctx = (nsbc_ctx_t *)ud;
    if (!conn)
        return;
    b2b_core_t *b2b = ctx ? (b2b_core_t *)ctx->b2b : NULL;
    if (!b2b)
        return;
    int n = b2b_terminate_ws_conn(b2b, conn);
    if (n > 0)
        llog(LOG_WARN, "sig",
             "ws conn=%p closed → %d call(s) switched to reconnect grace"
             " (immediate terminate only if timer wheel is off)",
             conn, n);
    else
        llog(LOG_DEBUG, "sig", "ws conn=%p closed (no active call bound)", conn);
}

/* ws_conn* → AF_UNSPEC nsbc_sa_t（藏指针进 padding，与 sig_ws_bridge_rx 对称）。
 * resolve_cb 用它把被叫路由到 WS 注册连接（RFC 7118 .invalid Contact）。
 * 返回值同 uri_to_sa 口径：NSBC_OK / 失败码。 */
static int sa_hide_ws_conn(nsbc_sa_t *sa, void *conn)
{
    if (!sa || !conn)
        return NSBC_ERR;
    nsbc_sa_clear(sa);
    sa->ss.ss_family = AF_UNSPEC; /* sip_tr_send WS 分支的约定标志 */
    size_t sz = sizeof(conn);
    memcpy(((char *)&sa->ss) + sizeof(struct sockaddr_storage) - sz, &conn, sz);
    return NSBC_OK;
}

/* 供 sip_tr_send WS 分支调用：从 dst padding 取出 ws_conn* */
void *sig_ws_bridge_conn_from_sa(const nsbc_sa_t *sa)
{
    if (!sa) {
        llog(LOG_WARN, "ws-bridge", "conn_from_sa: sa=NULL");
        return NULL;
    }
    llog(LOG_INFO, "ws-bridge", "conn_from_sa: ss_family=%d sizeof_sa=%zd",
         sa->ss.ss_family, sizeof(*sa));
    if (sa->ss.ss_family != AF_UNSPEC) {
        llog(LOG_WARN, "ws-bridge", "conn_from_sa: family not AF_UNSPEC (%d), skip",
             sa->ss.ss_family);
        return NULL;
    }
    size_t sz = sizeof(void *);
    void *conn = NULL;
    memcpy(&conn, ((const char *)&sa->ss) + sizeof(struct sockaddr_storage) - sz, sz);
    llog(LOG_INFO, "ws-bridge", "conn_from_sa: extracted conn=%p", conn);
    return conn;
}

/* 供安全围栏/封禁调用：把 WS 桥的 AF_UNSPEC src（hidden ws_conn*）还原成真实
 * 对端 sockaddr。返回 1=out 已填；0=非 WS 源、conn 无效或无 peer 信息，
 * 调用方沿用原 src（保持旧行为）。
 * 背景：WS/WSS 入向的 src.ss_family 必须是 AF_UNSPEC（sip_tr_send 用 padding
 * 藏 ws_conn* 回发），围栏按 IP 的 allow/deny 维度对这个 src 永远"不可知"，
 * 配了 allow CIDR 时会 allowlist-miss 把 WebRTC 注册/呼叫全部静默丢弃。 */
int sig_ws_src_real_sa(const nsbc_sa_t *src, nsbc_sa_t *out)
{
    if (!src || !out || src->ss.ss_family != AF_UNSPEC)
        return 0;
    /* 直接按 sig_ws_bridge_rx 的 padding 约定取 conn —— 不调
     * sig_ws_bridge_conn_from_sa（那条路径每条消息打 3 行 INFO 日志，
     * 围栏是热路径不能带日志放大）。 */
    size_t sz = sizeof(void *);
    void *conn = NULL;
    memcpy(&conn, ((const char *)&src->ss) + sizeof(struct sockaddr_storage) - sz, sz);
    if (!conn)
        return 0;
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    if (!ws_conn_peer_sa(conn, &ss, &sl))
        return 0;
    nsbc_sa_clear(out);
    memcpy(&out->ss, &ss, sizeof(ss));
    out->len = sl;
    return 1;
}

/* REQ-AI-001：供 ai_dialog / 未来 audio-bridge 等可选模块拿到 bridge_mgr 实例。
 * signaling 是 REQUIRED STATIC 模块，bridge 在 sig_start 时已创建——ai_dialog 是
 * DYNAMIC 模块 dlopen 在此之后，所以桥已存在。模块 shutdown（进程退出）时
 * signaling 还在，ai_dialog 的 hook 回调不会到已释放的 bridge。 */
bridge_mgr_t *sig_bridge_instance(void)
{
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx || !ctx->sig_rt) return NULL;
    sig_runtime_t *s = (sig_runtime_t *)ctx->sig_rt;
    return s->bridge;
}

/* ---- 会议外呼入会（异步）----
 * OAM `conference <room> dial uri <sip-uri> [role=moderator]` 只做参数校验并
 * 起一个 detach 线程跑 b2b_originate；媒体接入/失败结果由
 * b2b_originate 的 B2B_APP_CONFERENCE 分支 → CONF_DIAL_RESULT 事件通知，
 * OAM 线程不会阻塞等待接通（文档 §4.6 要求）。 */
typedef struct {
    b2b_core_t *core;
    char        room[CONF_NAME_MAX];
    char        uri[256];
    int         role;
} conf_dial_job_t;

static void *conf_dial_job(void *arg)
{
    conf_dial_job_t *j = (conf_dial_job_t *)arg;
    b2b_orig_t o;
    b2b_call_t *call = NULL;

    memset(&o, 0, sizeof(o));
    o.to_uri = j->uri;
    o.post_app = B2B_APP_CONFERENCE;
    o.conf_room = j->room;
    o.conf_ext = j->uri;
    o.conf_role = j->role;
    o.timeout_ms = 30000;
    if (b2b_originate(j->core, &o, &call) != NSBC_OK) {
        llog(LOG_WARN, "sig", "conf dial failed room=%s uri=%s",
             j->room, j->uri);
    }
    /* 无论成功/失败都在这里释放并发计数，避免失败路径泄漏 */
    conf_dial_release(NULL, j->room);
    free(j);
    return NULL;
}

static int conf_dial_originate_cb(void *ud, const char *tenant,
                                  const char *room, const char *uri,
                                  const char *role, char *err, size_t errsz)
{
    b2b_core_t *core = (b2b_core_t *)ud;
    conf_dial_job_t *j;
    pthread_t th;
    pthread_attr_t at;

    (void)tenant;
    if (err && errsz)
        err[0] = '\0';
    if (!core || !room || !room[0] || !uri || !uri[0]) {
        if (err && errsz)
            snprintf(err, errsz, "invalid arguments");
        return NSBC_INVAL;
    }
    /* 安全：只接受 sip:/sips:，避免把会议外呼当成任意协议跳板 */
    if (strncmp(uri, "sip:", 4) != 0 && strncmp(uri, "sips:", 5) != 0) {
        if (err && errsz)
            snprintf(err, errsz, "only sip:/sips: URIs are allowed");
        return NSBC_INVAL;
    }
    j = (conf_dial_job_t *)calloc(1, sizeof(*j));
    if (!j) {
        if (err && errsz)
            snprintf(err, errsz, "out of memory");
        return NSBC_NOSPC;
    }
    j->core = core;
    snprintf(j->room, sizeof(j->room), "%s", room);
    snprintf(j->uri, sizeof(j->uri), "%s", uri);
    j->role = (role && (strcmp(role, "moderator") == 0 ||
                        strcmp(role, "host") == 0)) ? 1 : 0;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, conf_dial_job, j) != 0) {
        pthread_attr_destroy(&at);
        free(j);
        if (err && errsz)
            snprintf(err, errsz, "cannot start dial thread");
        return NSBC_ERR;
    }
    pthread_attr_destroy(&at);
    return NSBC_OK;
}

NSBC_MOD_CAT(signaling, 1, MOD_L_FINAL,
         MOD_F_CALL_PATH | MOD_F_REQUIRED, MOD_CAT_CORE, sig_deps, sig_init, sig_start,
         sig_stop, sig_fini);

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
