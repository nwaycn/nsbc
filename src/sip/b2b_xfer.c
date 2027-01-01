/*
 * NSBC B2BUA — RFC 3515 REFER 盲转、xfer 临时腿与 RFC 3891 咨询转（从 b2bua.c 拆出）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "b2b_internal.h"
#include "callctrl.h"
#include "log.h"
#include "nsbc_id.h"
#include "sip_build.h"
#include "sip_profile.h"
#include <stdio.h>
#include <string.h>
#include <strings.h>

/* 清事务槽并 detach：原子换出槽位（保证唯一释放方）→ 清 ud 防悬垂 → 强制终止摘 hash
 * → 释放槽位引用。txn_force_terminate 跳过 TU 回调，持锁调用不会自死锁。 */
static void xfer_slot_detach(sip_txn_t **slot)
{
    sip_txn_t *old = __atomic_exchange_n(slot, NULL, __ATOMIC_ACQ_REL);
    if (!old) return;
    txn_set_ud(old, NULL);
    txn_force_terminate(old);
    txn_unref(old);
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
int b2b__send_refer_notify(b2b_call_t *c, int refer_leg,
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
    b2b__new_branch(branch, sizeof(branch));
    char out[SIP_MAX_MSG * 2];
    int n = 0;
    sip_txn_t *t = NULL;
    nsbc_sa_t dst_sa;
    memset(&dst_sa, 0, sizeof(dst_sa));
    int dst_reliable = 0;

    call_lock(c);
    if (c->dead) { call_unlock(c); return NSBC_NOENT; }

    if (c->refer_ua_callid[0] && c->refer_ua_uri[0]) {
        /* ★ 首选：用 REFER 接受时快照的 A dialog 标识构造 NOTIFY。
         * CSeq 分配/同步与字段快照在锁内完成，构造与发事务放锁外，避免并发 CSeq 重号。 */
        char ua_uri[B2B_HDR_MAX], ua_from[B2B_HDR_MAX], ua_to[B2B_HDR_MAX];
        char ua_callid[DLG_CALLID_MAX], adv_host[128], tr[8];
        struct sip_profile *op = c->out_prof ? c->out_prof : c->prof;
        int is_ext = (op && op->name[0] && strcasecmp(op->name, "external") == 0);
        const char *ah = co->cfg.local_host;
        if (is_ext) {
            const char *pe = (op->external_sip_ip[0]) ? op->external_sip_ip
                                                      : co->cfg.external_sip_ip;
            if (pe && pe[0]) ah = pe;
        }
        snprintf(adv_host, sizeof(adv_host), "%s", ah ? ah : "");
        snprintf(ua_uri, sizeof(ua_uri), "%s", c->refer_ua_uri);
        snprintf(ua_from, sizeof(ua_from), "%s", c->refer_ua_from);
        snprintf(ua_to, sizeof(ua_to), "%s", c->refer_ua_to);
        snprintf(ua_callid, sizeof(ua_callid), "%s", c->refer_ua_callid);
        snprintf(tr, sizeof(tr), "%s",
                 c->refer_ua_proto == SIP_TR_TCP ? "TCP"
                : c->refer_ua_proto == SIP_TR_TLS ? "TLS"
                : c->refer_ua_proto == SIP_TR_WSS ? "WSS"
                : c->refer_ua_proto == SIP_TR_WS  ? "WS" : "UDP");
        dst_sa = c->refer_ua_dst;
        dst_reliable = c->refer_ua_reliable;
        long cs = ++c->refer_ua_cseq;
        /* NOTIFY 与随后的 BYE A 在同一 dialog 内，CSeq 必须单调递增 */
        if (c->refer_ua_cseq > l->cseq) l->cseq = c->refer_ua_cseq;
        int adv_port = (c->prof && c->prof->sip_udp_port)
                       ? c->prof->sip_udp_port : co->cfg.local_udp_port;
        call_unlock(c);

        char contact_buf[160];
        snprintf(contact_buf, sizeof(contact_buf), "<sip:%s:%d>",
                 adv_host, adv_port);
        sip_req_spec_t s;
        memset(&s, 0, sizeof(s));
        s.method = "NOTIFY";
        s.ruri = ua_uri;
        s.from = ua_from;
        s.to = ua_to;
        s.contact = contact_buf;
        s.callid = ua_callid;
        s.cseq = cs;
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
                               SIP_M_NOTIFY, &dst_sa, dst_reliable,
                               out, (size_t)n, NULL, NULL, nsbc_now_ms());
        }
    } else {
        /* 无快照（异常路径）：退回当前 dialog 内构造 */
        if (!l->dlg) { call_unlock(c); return NSBC_NOENT; }
        long cs = ++l->cseq;
        char to_with_tag[DLG_URI_MAX + DLG_TAG_MAX + 16];
        snprintf(to_with_tag, sizeof(to_with_tag), "%s;tag=%s",
                 l->to, l->rem_tag[0] ? l->rem_tag : "-");
        char ruri[DLG_URI_MAX];
        snprintf(ruri, sizeof(ruri), "%s", l->target[0] ? l->target : l->ruri);
        n = b2b__build_dlg_req(co, l, SIP_M_NOTIFY, cs, ruri, to_with_tag,
                          branch, extra, sipfrag, (size_t)sf_len,
                          "application/sipfrag", out, sizeof(out));
        dst_sa = l->dst;
        dst_reliable = l->reliable;
        call_unlock(c);
        if (n > 0) {
            t = txn_client_new(co->cfg.txn, TXN_NICT, branch, strlen(branch),
                               SIP_M_NOTIFY, &dst_sa, dst_reliable,
                               out, (size_t)n, NULL, NULL, nsbc_now_ms());
        }
    }

    if (n <= 0 || !t) {
        llog(LOG_WARN, "b2b",
             "REFER NOTIFY build/send failed: leg=%d status=%d n=%d",
             refer_leg, sipfrag_status, n);
        return NSBC_ERR;
    }

    /* NOTIFY 不占 c->refer_txn（该槽由 cli_tu 按 REFER 响应处理，混存 NOTIFY 会误触发
     * 服务端补腿转接/重置 REFER 看门狗），也不放 out_txn（避免当成 BYE 终态拆话）。
     * NICT 以 tu=NULL/ud=NULL 创建：不引用 call、响应无需上送，靠自身 hash+定时器引用
     * 在收到响应或 Timer K/F 到期后自动回收，呼叫销毁时也不存在悬垂 ud。 */
    llog(LOG_INFO, "b2b",
         "REFER NOTIFY sent: sipfrag=%d substate='%s' leg=%d",
         sipfrag_status, subscription_state, refer_leg);
    return NSBC_OK;
}

/* IVR 转分机（RFC3515 盲转）：向主叫 UA 发送 REFER，Refer-To = 分机。
 * 适用场景：IVR 会话已 200 OK 应答（A 腿 CONFIRMED、无 B 腿），
 * 由主叫话机自行发起新呼叫完成转接；NSBC 只在原 dialog 内收 BYE。
 * NOTIFY 订阅不建立（norefersub 语义），事务存 refer_txn 槽（响应只丢弃，不拆话）。 */
int b2b_refer_to_ua(b2b_call_t *c, int leg, const char *dest)
{
    if (!c || !dest || !dest[0] || strlen(dest) > 255) return NSBC_INVAL;
    if (leg < 0 || leg > 1) leg = 0;
    b2b_core_t *co = c->core;
    if (!co) return NSBC_INVAL;

    /* Refer-To：dest 已是 URI 时原样；纯号码补本地域 */
    char refer_to[DLG_URI_MAX + 32];
    if (!strncasecmp(dest, "sip:", 4) || !strncasecmp(dest, "sips:", 5)) {
        snprintf(refer_to, sizeof(refer_to), "<%s>", dest);
    } else {
        const char *host = (co->cfg.local_host && co->cfg.local_host[0])
                           ? co->cfg.local_host : "localhost";
        snprintf(refer_to, sizeof(refer_to), "<sip:%s@%s>", dest, host);
    }
    char extra[DLG_URI_MAX + 96];
    snprintf(extra, sizeof(extra),
             "Refer-To: %s\r\nRefer-Sub: false\r\n", refer_to);

    b2b_leg_t *l = &c->leg[leg];
    pthread_mutex_lock(&c->lock);
    if (c->dead || !l->dlg || l->state != LEG_CONFIRMED) {
        int st = (int)l->state;
        pthread_mutex_unlock(&c->lock);
        llog(LOG_WARN, "b2b", "refer_to_ua: leg %d 未接通 state=%d cid=%s",
             leg, st, c->leg[0].callid);
        return NSBC_NOENT;
    }
    long cs = ++l->cseq;
    /* 记录转接目标：REFER 被话机拒绝（405/501）时回退服务端转接用 */
    snprintf(c->ivr_xfer_dest, sizeof(c->ivr_xfer_dest), "%s", dest);
    char to_with_tag[DLG_URI_MAX + DLG_TAG_MAX + 16];
    snprintf(to_with_tag, sizeof(to_with_tag), "%s;tag=%s",
             l->to, l->rem_tag[0] ? l->rem_tag : "-");
    char ruri[DLG_URI_MAX];
    snprintf(ruri, sizeof(ruri), "%s", l->target[0] ? l->target : l->ruri);
    char branch[40];
    b2b__new_branch(branch, sizeof(branch));
    char out[SIP_MAX_MSG * 2];
    int n = b2b__build_dlg_req(co, l, SIP_M_REFER, cs, ruri, to_with_tag,
                               branch, extra, NULL, 0, NULL, out, sizeof(out));
    sip_txn_t *t = NULL;
    if (n > 0)
        t = txn_client_new(co->cfg.txn, TXN_NICT, branch, strlen(branch),
                           SIP_M_REFER, &l->dst, l->reliable, out, (size_t)n,
                           b2b__cli_tu, c, nsbc_now_ms());
    if (n <= 0 || !t) {
        pthread_mutex_unlock(&c->lock);
        llog(LOG_WARN, "b2b", "refer_to_ua: build/send failed n=%d cid=%s",
             n, c->leg[0].callid);
        return NSBC_ERR;
    }
    b2b__leg_txn_store(&c->refer_txn, t);
    /* 话机可能对 REFER 完全不理（不回 405/202）→ 看门狗兜底：到点补 B 腿 */
    b2b_refer_fallback_arm(c, B2B_REFER_FALLBACK_MS);
    pthread_mutex_unlock(&c->lock);
    llog(LOG_NOTICE, "b2b", "REFER → UA: leg=%d Refer-To=%s cid=%s",
         leg, refer_to, c->leg[0].callid);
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
     * 无订阅方 → 按 RFC 4488 norefersub 语义，不发 NOTIFY。
     * b_leg == -1 表示“自动选腿”：普通入呼的 A 腿（leg[0]）有 dialog，
     * 而 originate 单腿外呼只建了被叫腿（leg[1]），leg[0] 为空。
     * 先按 leg[0] 判定，不可用再退到 leg[1]，避免外呼转接一律 rc=-6。 */
    int ua_leg = b_leg;
    if (ua_leg == -1) {
        ua_leg = 0;
        if (!call->leg[0].dlg ||
            (call->leg[0].state != LEG_CONFIRMED &&
             call->leg[0].state != LEG_EARLY)) {
            ua_leg = 1;
        }
    }
    b2b_leg_t *ul = &call->leg[ua_leg];
    if (!ul->dlg || (ul->state != LEG_CONFIRMED && ul->state != LEG_EARLY)) {
        int st = ul->state;
        pthread_mutex_unlock(&call->lock);
        llog(LOG_WARN, "b2b",
             "transfer API abort: ua_leg=%d no dlg state=%d", ua_leg, st);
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
            b2b__strip_tag_str(from_uri, sizeof(from_uri), ul->from);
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
           ? b2b__attended_transfer(call, ua_leg)
           : b2b__xfer_invite_c(call);
}

/* ====== RFC 3515 转接：xfer 临时腿（盲转 / 咨询转共用） ======
 *
 * 盲转：A 发 REFER → resolve C → 用 xfer 独立事务 INVITE C（A 的 dialog 保持存活）
 *       → C 200 → ACK → 媒体切 C↔B → NOTIFY 200 success → BYE A
 *       → BYE 终态 adopt（xfer dialog 迁移进 leg[ua]）。
 * 咨询转：Replaces 命中 consult call → 把其 C 腿 dialog 吸附进 xfer → 同盲转收尾。
 *
 * 为什么不复用 b2b__send_invite_b(c,0,...)：它会覆写 leg[0]，而 A 此时仍在 dialog 中，
 * 必须先完成 NOTIFY 才能 BYE A（RFC 3515 订阅 dialog 语义）。
 */
int b2b__xfer_invite_c(b2b_call_t *c)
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
        b2b__xfer_fail(c, 404, "terminated;reason=failed");
        return rc;
    }

    /* ★ 目标解析成 local:<app>（AI/IVR 等虚拟本地媒体目标）：
     * 这类目标没有真实 SIP 地址，B2BUA 自己 INVITE 无处可发。
     * 改为向对端 UA 发 REFER，让话机自行呼该号码；话机发起的新入呼
     * 命中 dialplan（如 ^9999$ → local:ai）后由 app 链接管。
     * 典型链路：originate 1004 → transfer 9999 → AI 话术。 */
    if (!strncmp(out_ruri, "local:", 6)) {
        int rleg = c->xfer_ua_leg;
        if (rleg < 0 || rleg > 1) rleg = 0;
        llog(LOG_INFO, "b2b",
             "REFER dest=%s 解析为本地 app '%s' → 改为向 UA 发 REFER",
             c->refer_dest, out_ruri);
        return b2b_refer_to_ua(c, rleg, c->refer_dest);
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

    /* 3) 构造 INVITE（sip_req_spec_t，与 b2b__send_invite_b/NOTIFY 同路径） */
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

        b2b__new_branch(branch, sizeof(branch));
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
                                 out, (size_t)n, b2b__cli_tu, c, nsbc_now_ms());
        }
    }
    if (itx) {
        b2b__leg_txn_store(&c->xfer_inv_txn, itx);
        c->xfer_active = 1;
        c->xfer_last_prov = 0;
    }
    pthread_mutex_unlock(&c->lock);

    if (!itx) {
        llog(LOG_WARN, "b2b",
             "REFER xfer INVITE build/send failed dest=%s", c->refer_dest);
        b2b__xfer_fail(c, 503, "terminated;reason=failed");
        return NSBC_ERR;
    }
    llog(LOG_INFO, "b2b",
         "REFER %s transfer → INVITE dest=%s ruri=%s ua_leg=%d",
         c->refer_has_replaces ? "attended" : "blind",
         c->refer_dest, out_ruri, ua);
    return NSBC_OK;
}

/* 对 C 的最终响应发 ACK：2xx 用新 branch，非 2xx 用原 INVITE branch。 */
void b2b__xfer_ack(b2b_call_t *c, int non2xx)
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
        b2b__new_branch(branch, sizeof(branch));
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
void b2b__xfer_adopt(b2b_call_t *c)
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
        /* 清掉 A dialog 关联的事务槽（REFER/BYE 的 srv/out txn 等）及 C 腿临时
         * xfer_inv_txn：detach + 清 ud，避免遗留 Timer D/终态事务持 c 指针游离在
         * call_destroy 清理范围之外（txn_force_terminate 不调 TU，不会自死锁）。 */
        xfer_slot_detach(&ul->out_txn);
        xfer_slot_detach(&ul->srv_txn);
        xfer_slot_detach(&ul->cancel_txn);
        xfer_slot_detach(&ul->refresh_txn);
        xfer_slot_detach(&c->xfer_inv_txn);
    }
    c->xfer_active = 0;
    c->xfer_bye_pending = 0;
    c->xfer_answer_ready = 0;
    c->refer_dest[0] = '\0';
    c->refer_has_replaces = 0;
    pthread_mutex_unlock(&c->lock);
    /* 此时 leg[ua] 已是 C（answer 在 2xx / 吸附时写入），另一侧是 B。 */
    b2b__maybe_restart_media(c, c->leg[0].answer, c->leg[0].answer_len,
                        c->leg[1].answer, c->leg[1].answer_len);
    llog(LOG_INFO, "b2b",
         "REFER transfer ADOPT: leg=%d callid=%s", ua, c->leg[0].callid);
}

/* 转接失败：清 xfer、NOTIFY terminated failed、保持 A↔B 原通话。 */
void b2b__xfer_fail(b2b_call_t *c, int status, const char *substate)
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
    xfer_slot_detach(&c->xfer_inv_txn);  /* detach + 清 ud，防 Timer D 游离引用 c */
    c->xfer_active = 0;
    c->xfer_bye_pending = 0;
    c->xfer_answer_ready = 0;
    c->refer_dest[0] = '\0';
    c->refer_has_replaces = 0;
    pthread_mutex_unlock(&c->lock);
    if (!norefersub)
        b2b__send_refer_notify(c, ua, status, substate);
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
 * 再在 call 锁内落地；consult 全程持引用（b2b__tbl_find_ref）避免并发释放。
 */
int b2b__attended_transfer(b2b_call_t *c, int ua_leg)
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

    consult = b2b__tbl_find_ref(co, c->refer_repl_cid,
                           strlen(c->refer_repl_cid), NULL);
    if (!consult) {
        llog(LOG_WARN, "b2b", "attended: consult call not found cid=%s",
             c->refer_repl_cid);
        b2b__xfer_fail(c, 481, "terminated;reason=failed");
        return NSBC_NOENT;
    }
    if (consult == c) {
        b2b__call_put(consult);
        b2b__xfer_fail(c, 400, "terminated;reason=failed");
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
                    xfer_slot_detach(&cl->inv_txn);
                    xfer_slot_detach(&cl->out_txn);
                    xfer_slot_detach(&cl->srv_txn);
                    xfer_slot_detach(&cl->cancel_txn);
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
        b2b__call_put(consult);
        b2b__xfer_fail(c, 486, "terminated;reason=failed");
        return NSBC_ERR;
    }

    /* 落地到当前 call 的 xfer 状态 */
    pthread_mutex_lock(&c->lock);
    if (c->dead) {
        pthread_mutex_unlock(&c->lock);
        if (c_dlg && co->cfg.dlg) dlg_close(co->cfg.dlg, c_dlg);
        b2b__call_put(consult);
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
        b2b__send_refer_notify(c, ua_leg, 200, "terminated;reason=success");

    /* 媒体重桥统一在 adopt（BYE A 完成后）执行，避免 A 的 RTP 干扰 C 的 peer。 */

    /* 当前 call：BYE A，终态后 adopt */
    pthread_mutex_lock(&c->lock);
    c->xfer_bye_pending = 1;
    pthread_mutex_unlock(&c->lock);
    b2b__send_bye_leg(c, ua_leg);
    pthread_mutex_lock(&c->lock);
    if (!c->leg[ua_leg].out_txn) {
        pthread_mutex_unlock(&c->lock);
        llog(LOG_WARN, "b2b",
             "attended: BYE A txn failed → adopt immediately");
        b2b__xfer_adopt(c);
    } else {
        pthread_mutex_unlock(&c->lock);
    }

    /* consult：BYE A 后整体销毁（C 腿已 detach，不会 double-close） */
    if (consult_a >= 0) {
        b2b__send_bye_leg(consult, consult_a);
        pthread_mutex_lock(&consult->lock);
        consult->leg[consult_a].state = LEG_TERMINATED;
        pthread_mutex_unlock(&consult->lock);
    }
    b2b__call_destroy(consult);
    b2b__call_put(consult);

    llog(LOG_INFO, "b2b",
         "REFER attended transfer done: B↔C adopted (ua_leg=%d consult_a=%d "
         "consult_c=%d)", ua_leg, consult_a, consult_c);
    return NSBC_OK;
}
