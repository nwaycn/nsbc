/*
 * NSBC B2BUA — 主动外呼 originate（单腿/桥接/媒体应用，从 b2bua.c 拆出）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "b2b_internal.h"
#include "ai_backend_registry.h"
#include "app_ctx.h"
#include "cfg.h"
#include "log.h"
#include "media_bridge.h"
#include "media_codec.h"
#include "conference.h"
#include "conf_engine.h"
#include "nsbc_id.h"
#include "sip_profile.h"
#include "uDS_client.h"
#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

/* ==================================================================
 * originate 后置 app —— 事件驱动执行（TimerThread）
 *
 * 为什么要异步：cmd_originate 在 SIP 收包 reactor 线程上同步执行，
 * 原实现在这里 while + usleep 忙等 B 腿 answer（最长 60s），把收包线程
 * 冻死 → INVITE 客户端事务 Timer B(32s) 超时 → 即使 B 腿早已回 200 OK
 * 也处理不了（现场：originate user/1004 &echo 一直"正在创建连接"）。
 *
 * 现在：B 腿 200 OK 在 b2bua.c cli_tu（持 call 锁）只挂 post_app_node，
 * 到期由 TimerThread 调 b2b__originate_post_app 执行实际动作。
 * b2b_hold_call / b2b_terminate 自身加锁，所以本函数不能在持 call 锁时调用。
 * ==================================================================*/
void b2b__originate_post_app(b2b_call_t *c)
{
    if (!c)
        return;
    b2b_core_t *co = c->core;
    b2b_leg_t *b = &c->leg[1];
    int app;

    pthread_mutex_lock(&c->lock);
    if (c->dead) {
        pthread_mutex_unlock(&c->lock);
        return;
    }
    app = c->post_app;
    c->post_app = B2B_APP_NONE;   /* 只执行一次 */
    pthread_mutex_unlock(&c->lock);
    if (app == B2B_APP_NONE)
        return;

    if (app == B2B_APP_PARK) {
        int hrc = b2b_hold_call(c, -1, 1, NULL, 0);
        llog(LOG_INFO, "b2b", "originate &park applied rc=%d callid=%s",
             hrc, b->callid);
    } else if (app == B2B_APP_HANGUP) {
        llog(LOG_INFO, "b2b", "originate &hangup terminating callid=%s", b->callid);
        b2b_terminate(c, 0);
    } else if (app == B2B_APP_CONFERENCE) {
        /* 外呼入会：等 relay 建好后把该腿直接接入会议（单腿，不桥接）。
         * 失败必须挂断这通外呼，并释放房间的 dial 并发计数。 */
        nsbc_ctx_t *ctx = nsbc_get_ctx();
        bridge_mgr_t *m = (ctx && ctx->bridge)
                          ? (bridge_mgr_t *)ctx->bridge : NULL;
        rtp_relay_t *relay = NULL;
        nsbc_sa_t peer_unused[2];
        char err[128] = "";
        int lrc = NSBC_NOENT, arc = NSBC_ERR;
        long wait_ms = 2000;

        if (ctx)
            cfg_get_int(ctx->cfg, "b2b.relay_wait_ms", &wait_ms, NULL);
        if (wait_ms < 100)
            wait_ms = 2000;
        for (long w = 0; m && !co->stopping && w < wait_ms; w += 50) {
            lrc = bridge_lookup_relay(m, c, &relay, peer_unused);
            if (lrc == NSBC_OK && relay)
                break;
            usleep(50000);
        }
        if (!m || lrc != NSBC_OK || !relay) {
            snprintf(err, sizeof(err), "relay not ready");
        } else if (!c->post_conf_room[0]) {
            snprintf(err, sizeof(err), "conf_room missing");
        } else {
            arc = conf_engine_attach(m, c, NULL, c->post_conf_room,
                                     c->post_conf_ext[0] ? c->post_conf_ext : NULL,
                                     NULL,
                                     b->answer, b->answer_len, 1,
                                     err, sizeof(err));
            if (arc == NSBC_OK && c->post_conf_role)
                (void)conf_room_set_moderator(conf_global(), NULL,
                                              c->post_conf_room, c);
        }
        if (arc != NSBC_OK) {
            char extra[256];
            snprintf(extra, sizeof(extra),
                     "\"ok\":false,\"cause\":\"%s\"",
                     err[0] ? err : "attach-failed");
            conf_event_emit("CONF_DIAL_RESULT", NULL, c->post_conf_room,
                            c->post_to_uri, extra);
            llog(LOG_WARN, "b2b",
                 "originate &conference attach failed: %s callid=%s",
                 err, b->callid);
            b2b_terminate(c, 0);
            return;
        }
        {
            char extra[192];
            snprintf(extra, sizeof(extra),
                     "\"ok\":true,\"role\":\"%s\"",
                     c->post_conf_role ? "moderator" : "guest");
            conf_event_emit("CONF_DIAL_RESULT", NULL, c->post_conf_room,
                            c->post_to_uri, extra);
        }
        llog(LOG_INFO, "b2b",
             "originate &conference attached room=%s ext=%s callid=%s",
             c->post_conf_room,
             c->post_conf_ext[0] ? c->post_conf_ext : "-", b->callid);
    } else if (app == B2B_APP_AI) {
        /* 外呼转 AI：被叫已接通（leg[1]），把 AI 会话挂到这通呼叫上。
         * ai_dialog 是动态模块，走 ai_backend_registry 的 wrapper 调用；
         * 单腿场景 AI 注入方向由 ai_dialog 内部按 tx_leg=0 处理。
         * attach 失败（模块未加载/会话创建失败）→ 挂断，避免被叫听到死寂。 */
        int arc = ai_attach_call(c, c->post_ai_backend[0] ? c->post_ai_backend : NULL);
        if (arc != NSBC_OK) {
            llog(LOG_WARN, "b2b",
                 "originate &ai attach failed rc=%d (mod_ai_dialog 未加载?) callid=%s",
                 arc, b->callid);
            b2b_terminate(c, 0);
            return;
        }
        llog(LOG_INFO, "b2b", "originate &ai applied backend='%s' callid=%s",
             c->post_ai_backend, b->callid);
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
                long relay_wait_ms = 2000, poll_us = 50000;
                if (ctx) cfg_get_int(ctx->cfg, "b2b.relay_wait_ms", &relay_wait_ms, NULL);
                if (relay_wait_ms < 100) relay_wait_ms = 2000;
                int max_retry = (int)(relay_wait_ms * 1000 / poll_us);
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

void b2b__originate_post_app_cb(uint64_t now_ms, void *arg)
{
    (void)now_ms;
    b2b__originate_post_app((b2b_call_t *)arg);
}

int b2b_originate(b2b_core_t *co, const b2b_orig_t *o, b2b_call_t **out)
{
    if (!co || !o || !o->to_uri || !o->to_uri[0])
        return NSBC_INVAL;
    /* HA 门控：备机拒绝控制面外呼（originate 统一入口，队列/CLI/ESL
     * 外呼都走这里）。保持单主语义——备机不产生呼叫/CDR/媒体，
     * 避免主备各自外呼导致话务分裂。 */
    if (ha_role() != HA_ROLE_ACTIVE) {
        llog(LOG_WARN, "b2b", "HA standby: originate refused");
        return NSBC_PERM_DENIED;
    }

    /* REQ-ARCH-015 并发硬限制：超限返回 NOSPC */
    if (!b2b__concurrent_try_inc(co)) {
        llog(LOG_WARN, "b2b", "concurrent_call_limit reached (%u), originate NOSPC",
             co->cfg.max_concurrent_calls);
        return NSBC_NOSPC;
    }

    /* b2b_call_t 预分配（bridge 模式用同一 call_t 承载双腿） */
    b2b_call_t *c = mem_slab_alloc_direct(co->slab);
    if (!c) {
        b2b__concurrent_dec(co);
        return NSBC_NOSPC;
    }
    memset(c, 0, sizeof(*c));
    pthread_mutex_init(&c->lock, NULL);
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
     *   随便哪个有 ext_rtp_ip 的都行——b2b__nat_sdp_rewrite 只改私网 IP，公网 IP 不会被误改。 */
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
     * 在 alloc 之后立即设，方便 bridge 模式两次 b2b__arm_noanswer_timer 复用 */
    c->noanswer_ms_override = o->timeout_ms;
    /* REQ-DP-TIMEOUT-001：OAM brace var 新支持的两个 per-call override */
    if (o->sched_hangup_s > 0)
        c->sched_hangup_ms_override = o->sched_hangup_s * 1000;
    if (o->originate_call_timeout_s > 0)
        c->originate_call_timeout_ms_override = o->originate_call_timeout_s * 1000;
    /* REQ-ORIGINATE-003 待补：携带尾随 app（&park/&hangup/&echo）到呼叫上下文 */
    c->post_app = o->post_app;
    /* ★ 事件驱动：o 里指向的字符串都在 cmd_originate 栈缓冲上，本函数返回后
     * 即失效 —— 后置 app 的载荷必须当场拷进 call，供 B 腿 200 OK 时的
     * TimerThread 回调使用。 */
    if (o->post_app != B2B_APP_NONE) {
        snprintf(c->post_conf_room, sizeof(c->post_conf_room), "%s",
                 (o->conf_room && o->conf_room[0]) ? o->conf_room : "");
        snprintf(c->post_conf_ext, sizeof(c->post_conf_ext), "%s",
                 (o->conf_ext && o->conf_ext[0]) ? o->conf_ext : "");
        c->post_conf_role = o->conf_role;
        snprintf(c->post_ai_backend, sizeof(c->post_ai_backend), "%s",
                 (o->ai_backend && o->ai_backend[0]) ? o->ai_backend : "");
        snprintf(c->post_to_uri, sizeof(c->post_to_uri), "%s",
                 o->to_uri ? o->to_uri : "");
    }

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
         *   proto      → b2b__send_invite_b Via transport / b2b__build_dlg_req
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
        /* ★ REQ-ORIGINATE-BUSY-001：b_key 必须无条件拷贝（不受 proto 条件限制）
         * 因为 UDP 分机的 transport_proto=0=SIP_TR_UDP，proto=0 是正常值而非
         * "未 resolve" 的标志。之前 if (proto != 0) 把 UDP 分机的 b_key 也跳过了。 */
        if (o->resolve_meta.b_key[0])
            snprintf(c->b_key, sizeof(c->b_key), "%s", o->resolve_meta.b_key);
        llog(LOG_INFO, "b2b", "originate: b_key='%s' (len=%zu)",
             c->b_key, strlen(c->b_key));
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
         *     正确做法：b2b__nat_sdp_rewrite 本身就是安全的（只改私网 IP，公网 IP 不动）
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
            if (o->sdp_len >= B2B_SDP_MAX) {
                b2b__call_destroy(c);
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
        b2b__tbl_link(co, c, 1);
        b2b__add_atomic(&co->total, 1);

        /* ★ REQ-ORIGINATE-ECHO-001：单腿外呼 offer_hook 链
         *
         * 之前模式 1 直接 b2b__send_invite_b，完全跳过 offer_hook → relay 永不创建 →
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
                    char *saveptr = NULL;
                    char *tok = strtok_r(tmp, ",", &saveptr);
                    while (tok && audio_n < 6) {
                        /* trim 前后空白 */
                        while (*tok == ' ') tok++;
                        char *end = tok + strlen(tok);
                        while (end > tok && *(end-1) == ' ') *(--end) = '\0';
                        /* 大小写规范化：转大写方便匹配 */
                        char up[24]; int ui = 0;
                        for (; tok[ui] && ui < 23; ui++) up[ui] = (char)toupper((unsigned char)tok[ui]);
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
                        tok = strtok_r(NULL, ",", &saveptr);
                    }
                }
                /* 默认：没指定 audio_codecs → PCMU 单 codec */
                if (audio_n == 0) {
                    snprintf(audio_list[0], sizeof(audio_list[0]), "PCMU");
                    audio_pt[0] = 0; audio_n = 1;
                }

                /* ---- video codecs ---- */
                if (o && o->video_codecs[0]) {
                    char tmp[256]; snprintf(tmp, sizeof(tmp), "%s", o->video_codecs);
                    char *saveptr = NULL;
                    char *tok = strtok_r(tmp, ",", &saveptr);
                    int dyn = 96;  /* video 动态 PT 起始 96 */
                    while (tok && video_n < 6) {
                        while (*tok == ' ') tok++;
                        char *end = tok + strlen(tok);
                        while (end > tok && *(end-1) == ' ') *(--end) = '\0';
                        char up[24]; int ui = 0;
                        for (; tok[ui] && ui < 23; ui++) up[ui] = (char)toupper((unsigned char)tok[ui]);
                        up[ui] = '\0';
                        strncpy(video_list[video_n], up, 23); video_list[video_n][23] = '\0';
                        if      (!strcasecmp(up, "H264")) video_pt[video_n] = 96;
                        else if (!strcasecmp(up, "VP8"))  video_pt[video_n] = 97;
                        else if (!strcasecmp(up, "VP9"))  video_pt[video_n] = 98;
                        else if (!strcasecmp(up, "H265")) video_pt[video_n] = 99;
                        else video_pt[video_n] = dyn++;
                        video_n++;
                        tok = strtok_r(NULL, ",", &saveptr);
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

                /* m=audio 行：codec PT 列表
                 * ★ REQ-AUDIO-PORT-001（与 REQ-VIDEO-PORT-001 对称）：
                 * port 硬编码 0 会导致 bridge_rewrite_sdp 里 orig_port==0 分支
                 * 判 "RFC 3264 rejected" → 保持 port=0 不替换为 relay 真实端口
                 * → B 腿收到 m=audio 0 RTP/AVP 0（port=0 = rejected）→ 不回
                 * 200 → noanswer timeout → originate post-app: B leg failed
                 * state=5（b2b_originate.c:564）。
                 * 这里用 port=1 作 placeholder（非零，表示"有 audio"但还没分配
                 * relay 端口），rewrite 看到 orig_port!=0 就走正常 relay 端口替换
                 * 分支，用 b_rtp 真实端口替换。BYPASS 早退路径不会走到 rewrite，
                 * 所以 1 不会泄漏给对端。 */
                {
                    left = snprintf(p, cap, "m=audio 1 RTP/AVP");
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
            if (b->offer_len && b2b__sdp_hook_count(B2B_SDP_OFFER) > 0) {
                b2b_sdp_hook_slot_t hsnap[B2B_SDP_HOOK_MAX];
                int hn;
                hn = b2b__sdp_hooks_snapshot(B2B_SDP_OFFER, hsnap, B2B_SDP_HOOK_MAX);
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
             *   b2b__nat_sdp_rewrite 本身是安全的——只改私网 IP，公网 IP 不动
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
                out_sdp_len = b2b__nat_sdp_rewrite(rewritten, out_sdp_len, sizeof(rewritten),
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

            /* ★ REQ-ORIGINATE-BUSY-001：originate 路径必须做 per-key 并发检查
             *
             * 之前入呼路径（b2bua.c:6465 b2b_start_b_leg）有 perkey_try_inc，
             * 但 originate 路径完全没有 → 目标分机已在通话时，originate 直接
             * 向该分机发新 INVITE，JsSIP 客户端收到第二个 INVITE 会打断当前通话。
             *
             * 修复：发 B 腿 INVITE 之前检查 b_key 是否已被占用（同 AoR 已有活跃
             * 通话）。超限 → 直接清理并返回 BUSY，不发 INVITE。
             * 成功占槽 → call_destroy 时由 key_held 路径释放（和入呼路径对称）。 */
            if (c->b_key[0]) {
                llog(LOG_INFO, "b2b", "originate: perkey check b_key='%s'", c->b_key);
                if (!b2b__perkey_try_inc(co, c->b_key)) {
                    llog(LOG_WARN, "b2b",
                         "originate: target %s already in call (perkey_limit), BUSY",
                         c->b_key);
                    b2b__call_destroy(c);
                    return NSBC_BUSY;
                }
                c->key_held = 1;
                llog(LOG_INFO, "b2b", "originate: perkey slot acquired for '%s'", c->b_key);
            }

            b2b__leg_txn_store(&b->inv_txn, b2b__send_invite_b(c, 1, out_sdp, out_sdp_len, 0, NULL));
        }
        if (!b->inv_txn) {
            b2b__call_destroy(c);
            return NSBC_ERR;
        }

        if (b2b__arm_noanswer_timer(c) != NSBC_OK) {
            /* P2-19：无 ring 超时保护不能继续，走既有建立失败清理路径 */
            b2b__call_destroy(c);
            return NSBC_ERR;
        }
        {
            char sess[512], j_from[192], j_to[192];
            b2b_json_sip_field(b->from, j_from, sizeof(j_from));
            b2b_json_sip_field(b->to[0] ? b->to : b->ruri, j_to, sizeof(j_to));
            snprintf(sess, sizeof(sess),
                     "{\"event\":\"create\",\"call_id\":\"%s\",\"from\":\"%s\",\"to\":\"%s\","
                     "\"dir\":\"outbound\",\"state\":\"calling\"}",
                     b->callid, j_from, j_to);
            uds_send_session(sess);
        }

        /* ★ REQ-ORIGINATE-003 后置 app 改成事件驱动：这里只发 INVITE 并返回。
         * B 腿 200 OK 到达时（b2bua.c cli_tu，持 call 锁）挂 post_app_node，
         * 由 TimerThread 调 b2b__originate_post_app 执行 park/hangup/echo/
         * conference/ai（内部自行加锁）。
         * 绝对禁止在此忙等 answer：cmd_originate 跑在 SIP 收包 reactor 线程，
         * 忙等会冻结收包 → INVITE 客户端事务 Timer B(32s) 超时 → B 腿早已
         * 200 OK 也处理不了（现场现象：originate &echo 永远"正在创建连接"）。 */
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
    b2b__tbl_link(co, c, 0);
    b2b__add_atomic(&co->total, 1);

    if (b2b__arm_noanswer_timer(c) != NSBC_OK) {
        b2b__call_destroy(c); /* P2-19：同 INVITE 发送失败清理路径 */
        return NSBC_ERR;
    }
    b2b__leg_txn_store(&a->inv_txn, b2b__send_invite_b(c, 0, a->offer, a->offer_len, 0, NULL));
    if (!a->inv_txn) {
        llog(LOG_WARN, "b2b", "bridge A leg INVITE send failed");
        b2b__call_destroy(c);
        return NSBC_ERR;
    }

    /* ---- 阻塞等 A 腿 answer（最长 timeout_ms，默认 60s） ----
     * 线程安全：b2b__cli_tu 回调在 SIP 线程里改 state，我们在 OAM 线程里轮询，
     * state 是 leg_state_t（整数），原子读写（x86）。
     * 停机：b2b_core_destroy 置 co->stopping，循环每 20ms 检测一次立即退出，
     * 避免 shutdown 时在此挂住最长 timeout_ms（默认 60s）。 */
    int wait_ms = (o->timeout_ms > 0) ? o->timeout_ms : 60000;
    int waited = 0;
    while (waited < wait_ms) {
        if (co->stopping) {
            llog(LOG_INFO, "b2b", "bridge A leg wait aborted: core stopping");
            b2b__call_destroy(c);
            return NSBC_ERR;
        }
        if (a->state == LEG_CONFIRMED) break;
        if (a->state == LEG_TERMINATED || a->state == LEG_TERMINATING) {
            llog(LOG_INFO, "b2b", "bridge A leg failed state=%d waited=%dms",
                 a->state, waited);
            b2b__call_destroy(c);
            return (a->state == LEG_TERMINATED) ? NSBC_ERR : NSBC_TIMEOUT;
        }
        usleep(20000); waited += 20;
    }
    if (a->state != LEG_CONFIRMED) {
        llog(LOG_WARN, "b2b", "bridge A leg timeout waited=%dms state=%d",
             waited, a->state);
        b2b__call_destroy(c);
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
    b2b__tbl_link(co, c, 1);

    /* ★★★ bridge 模式 SDP 关键修复（REQ-ORIGINATE-003）★★★
     *
     * bridge 模式里：
     *   1. A 腿（leg[0]）是 UAC 发 INVITE —— 没带 offer → leg[0].offer_len=0
     *      但 A 腿收到 200 OK answer → leg[0].answer 有 SDP
     *   2. B 腿（leg[1]）是我们再发起的 INVITE —— 必须带 SDP offer
     *      FreeSWITCH 语义：B 腿 offer = A 腿 answer（二次 offer/answer 交换）
     *   3. b2b__maybe_start_media 检查 leg[0].offer_len 和 leg[1].answer_len 非零才桥接
     *
     * 所以：把 leg[0].answer 同时填到 leg[0].offer 和 leg[1].offer
     *       → B 腿 INVITE 带 offer → leg[1] 收到 200 OK → leg[1].answer 有 SDP
     *       → b2b__maybe_start_media 触发 → 媒体桥接成功
     */
    if (a->answer_len && a->answer_len <= B2B_SDP_MAX) {
        /* B 腿 INVITE 必须带 SDP offer */
        memcpy(b->offer, a->answer, a->answer_len);
        b->offer_len = a->answer_len;
        /* A 腿 offer 也要有值（b2b__maybe_start_media 检查）—— 同一份 answer */
        if (a->offer_len == 0) {
            memcpy(a->offer, a->answer, a->answer_len);
            a->offer_len = a->answer_len;
        }
        llog(LOG_DEBUG, "b2b", "bridge SDP wired: B-offer len=%zu, A-offer len=%zu",
             b->offer_len, a->offer_len);
    } else {
        llog(LOG_WARN, "b2b", "bridge A leg has no SDP answer — B leg INVITE will lack offer");
    }

    /* B 腿重新 arm timer（bridge 模式下第二次外呼，用 timeout_ms 覆盖） */
    if (b2b__arm_noanswer_timer(c) != NSBC_OK) {
        b2b__call_destroy(c); /* P2-19：同 INVITE 发送失败清理路径 */
        return NSBC_ERR;
    }
    b2b__leg_txn_store(&b->inv_txn, b2b__send_invite_b(c, 1, b->offer, b->offer_len, 0, NULL));
    if (!b->inv_txn) {
        llog(LOG_WARN, "b2b", "bridge B leg INVITE send failed");
        b2b__call_destroy(c);
        return NSBC_ERR;
    }

    llog(LOG_INFO, "b2b", "bridge B leg INVITE sent callid=%s", b->callid);
    if (out)
        *out = c;
    return NSBC_OK;
}
