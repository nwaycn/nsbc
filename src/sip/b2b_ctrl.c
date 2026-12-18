/*
 * NSBC B2BUA — 呼叫控制 API、早期媒体、队列保持、WS 断线宽限与通道变量（从 b2bua.c 拆出）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "b2b_internal.h"
#include "app_ctx.h"
#include "chan_var.h"
#include "location_db.h"
#include "log.h"
#include "media_bridge.h"
#include "playback_engine.h"
#include "queue.h"
#include "reactor.h"
#include "recording.h"
#include "sip_profile.h"
#include "ws_listener.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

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
     * 原顺序先发 B 腿 → B 腿 BYE 200 OK 快回 → b2b__cli_tu 触发 b2b__call_destroy → dialog 提前 close。
     * 虽然 b2b__send_bye_leg 已经同步发出 BYE 入 txn 队列，b2b__call_destroy 不会阻止已发消息到网络，
     * 但倒转顺序让慢腿先发，对端先收 BYE 结束通话，避免"bleg 挂断了 aleg 还在"的时序观感。 */

    int a_path = 0, b_path = 0;   /* 0=skip, 1=BYE, 2=CANCEL, 3=487 */
    if (c->leg[0].state == LEG_CONFIRMED) {
        b2b__send_bye_leg(c, 0);          a_path = 1;
    } else if (c->leg[0].state == LEG_CALLING ||
               c->leg[0].state == LEG_EARLY) {
        b2b__send_cancel_req(c, 0);       a_path = 2;
    } else if (c->leg[0].callid[0] && !c->a_final) {
        b2b__respond_a(c, 487, NULL, 0);  a_path = 3;
        c->a_final = 487;
    }

    if (c->leg[1].state == LEG_CONFIRMED) {
        b2b__send_bye_leg(c, 1);          b_path = 1;
    } else if (c->leg[1].state == LEG_CALLING ||
               c->leg[1].state == LEG_EARLY) {
        b2b__send_cancel_req(c, 1);       b_path = 2;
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
    /* P0-3：查找方持引用，避免 b2b_terminate 内 b2b__call_destroy 提前归还 slab */
    b2b_call_t *c = b2b__tbl_find_ref(co, callid, len, NULL);
    if (!c)
        return NSBC_NOENT;
    int rc = b2b_terminate(c, cause_code);
    b2b__call_put(c);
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
void b2b__call_aor_of(const b2b_call_t *c, int li, char *out, size_t outsz)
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

void b2b__disarm_ws_lost_timer(b2b_call_t *c)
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
    if (c->ws_lost_deadline > nsbc_now_ms() + 50) {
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
    b2b__call_aor_of(c, li, aor, sizeof(aor));
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    loc_db_t *db = ctx ? (loc_db_t *)ctx->loc_db : NULL;
    if (db && aor[0]) {
        loc_binding_t bs[4];
        int nb = loc_query(db, aor, bs, 4, nsbc_now_ms());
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
                uint64_t dl = nsbc_now_ms() + B2B_WS_GRACE_MS;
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
        return b2b__respond_txn(c->core, l->srv_txn, status, NULL, NULL, body,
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
 * b2b__tbl_find_ref 在 shard 锁内 +1，避免出锁后对象被 b2b__call_destroy 回收。 */
b2b_call_t *b2b_find_callid(b2b_core_t *co, const char *callid, size_t len)
{
    if (!co || !b2b_valid_callid(callid, len))
        return NULL;
    return b2b__tbl_find_ref(co, callid, len, NULL);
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
     * app_chain 早于 b2b__send_invite_b，此时 relay 可能还没建：先用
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
        if (b2b__send_preanswer_183(c) == 1) {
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
 * 时序（app_chain 在 resolve_cb 同步执行，早于 b2b__send_invite_b）：
 *   app_ringback/app_playback
 *     → b2b_request_early_media()   只登记 em_pending/em_wav/em_loop
 *   new_invite 继续：b2b__send_invite_b（内部 offer_hook 建 relay + 解析 A 侧 peer）
 *     → b2b__early_media_start()     ① bridge_lookup_relay 拿 A 侧端口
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
                   ? b2b__em_pick_play_pt(c->leg[0].answer) : -1;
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

int b2b__em_pick_play_pt(const char *sdp) { return em_pick_play_pt2(sdp, 0); }
/* 内置回铃音：G.729-only 的 offer 也要能出声 */
int b2b__em_pick_ring_pt(const char *sdp) { return em_pick_play_pt2(sdp, 1); }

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
int b2b__em_sdp_audio_single_pt(const char *in, int in_len, char *out,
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

/* new_invite 尾部调用（b2b__send_invite_b 已返回：offer_hook 已建 relay，
 * A 侧 peer 已从 SDP 解析）。同线程顺序保证 em 字段可见性，无需加锁读。 */
void b2b__early_media_start(b2b_call_t *c)
{
    if (!c || !c->em_pending || !c->em_wav[0]) return;
    c->em_pending = 0;

    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx || !ctx->bridge) {
        llog(LOG_WARN, "b2b", "early_media: no bridge ctx call=%p", (void *)c);
        return;
    }

    /* ① relay（b2b__send_invite_b 的 offer_hook 已建） */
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
    int play_pt = b2b__em_pick_play_pt(c->leg[0].offer);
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

    /* ③ 183 + answer（锁内：leg state / early_183_ms 与 b2b__cli_tu 并发路径一致）
     * ★ 用 b2b__respond_a 而非 b2b_respond_leg：新呼叫路径 A 腿 srv_txn 恒为
     *   NULL（log 实证：180 透传即 b2b__respond_a a.srv_txn=(nil) 走 inv_txn
     *   兜底），b2b_respond_leg 只认 srv_txn 会 NOENT；b2b__respond_a 走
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
        b2b__respond_a(c, 183, sdp, (size_t)sdp_len);
        c->leg[0].state = LEG_EARLY;
        c->early_183_ms = nsbc_now_ms();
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
        play_pt = b2b__em_pick_play_pt(c->leg[0].offer);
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
        b2b__respond_a(c, 183, a_sdp, a_sdp ? (size_t)sdp_len : 0);
        c->leg[0].state = LEG_EARLY;
        c->early_183_ms = nsbc_now_ms();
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
 * b2b__start_b_leg 里的 offer_hook 会复用 hold 期 relay。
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
    b2b__start_b_leg(c, t, bd, ruri, to);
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
        b2b__respond_a(c, status > 0 ? status : 480, NULL, 0);
        c->leg[0].state = LEG_TERMINATED;
    }
    call_unlock(c);
    if (!dead) {
        llog(LOG_NOTICE, "queue", "abort call=%p %s/%s status=%d (timeout/overflow)",
             (void *)c, c->queue_tenant, c->queue_name, status);
        b2b__call_destroy(c);
    }
    return NSBC_OK;
}

/* ==================================================================
 * IVR 单腿早期媒体（target=local:ivr）：A 腿 183+EARLY，
 * 提示音按 A offer 协商 PT 播放；选键转分机用 A 的 INVITE 事务建 B 腿，
 * 分机应答时走正常 200 OK 流程，早期媒体无缝转成通话。
 * ==================================================================*/

/* 向 A 腿放提示音（不改变腿状态；只碰 pb 引擎，可从时间轮/媒体线程调用） */
int b2b_play_to_a(b2b_call_t *call, const char *wav, int loop)
{
    if (!call || !wav || !wav[0]) return NSBC_INVAL;
    /* PT 选择与 early_media 完全一致：A offer 顺序第一个可编码 G.711 */
    int pt = b2b__em_pick_play_pt(call->leg[0].offer);
    if (pt < 0 && call->leg[0].answer_len > 0)
        pt = b2b__em_pick_play_pt(call->leg[0].answer);
    if (pt < 0) pt = 0;
    pb_stop_if_playing(call);
    int rc = pb_start_ex(call, wav, 0 /* side 0 = A 腿 */, loop ? 1 : 0,
                         pt, 0 /* stop_on_answer */, NULL);
    llog(LOG_INFO, "b2b", "play_to_a call=%p pt=%d loop=%d rc=%d wav=%s",
         (void *)call, pt, loop, rc, wav);
    return rc;
}

typedef struct {
    char callid[DLG_CALLID_MAX];
    char dest[256];
} ivr_xfer_arg_t;

/* SIP 线程内执行：callid 重查（跨线程期间呼叫可能已销毁）+ resolve + 建 B 腿 */
static int ivr_xfer_task(void *arg)
{
    ivr_xfer_arg_t *a = (ivr_xfer_arg_t *)arg;
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    nsbc_sa_t bd;
    char ruri[B2B_HDR_MAX] = "";
    char to[B2B_HDR_MAX] = "";
    b2b_call_t *c;

    if (!ctx || !ctx->b2b) { free(a); return NSBC_NOTSUP; }
    B2B_CALL_GUARD(_cg, (b2b_core_t *)ctx->b2b, a->callid, strlen(a->callid));
    c = _cg.c;
    if (!c) { free(a); return NSBC_NOENT; }

    memset(&bd, 0, sizeof(bd));
    int rc = b2b_resolve_dst((b2b_core_t *)ctx->b2b, a->dest, strlen(a->dest),
                             &bd, ruri, sizeof(ruri), to, sizeof(to), NULL);
    if (rc != NSBC_OK) {
        llog(LOG_WARN, "b2b", "ivr_transfer: resolve '%s' rc=%d", a->dest, rc);
        free(a);
        return rc;
    }
    sip_txn_t *t = NULL;
    call_lock(c);
    if (!c->dead) t = c->leg[0].inv_txn;
    call_unlock(c);
    if (!t) {
        llog(LOG_WARN, "b2b", "ivr_transfer: no A inv_txn call=%p dest=%s",
             (void *)c, a->dest);
        free(a);
        return NSBC_NOENT;
    }
    llog(LOG_NOTICE, "b2b", "ivr_transfer call=%p dest=%s ruri=%s → B leg",
         (void *)c, a->dest, ruri);
    b2b__start_b_leg(c, t, bd, ruri, to);
    free(a);
    return NSBC_OK;
}

/* IVR 选键转分机：可从时间轮/媒体线程调用（内部投递到 reactor 执行） */
int b2b_ivr_transfer(b2b_call_t *call, const char *dest)
{
    if (!call || !dest || !dest[0] || strlen(dest) > 255) return NSBC_INVAL;
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    if (!ctx || !ctx->b2b) return NSBC_NOTSUP;
    ivr_xfer_arg_t *a = (ivr_xfer_arg_t *)calloc(1, sizeof(*a));
    if (!a) return NSBC_NOMEM;
    snprintf(a->callid, sizeof(a->callid), "%s", call->leg[0].callid);
    snprintf(a->dest, sizeof(a->dest), "%s", dest);
    if (!ctx->re) return ivr_xfer_task(a);   /* 无 reactor（单测）：就地执行 */
    int rc = reactor_call(ctx->re, ivr_xfer_task, a);
    if (rc == NSBC_AGAIN || rc == NSBC_NOSPC || rc == NSBC_SHUTDOWN)
        free(a);   /* 任务未执行：回收参数（其他 rc 表示任务已执行并自行释放） */
    return rc;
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

sdp_dir_t b2b__sdp_get_direction(const char *sdp, size_t len)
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
int b2b__sdp_set_direction(char *buf, size_t *len, size_t cap, sdp_dir_t d)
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
sdp_dir_t b2b__sdp_answer_dir(sdp_dir_t offer)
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
 * B-腿直接 b2b__send_invite_b 镜像初始 INVITE 构造路径；A-腿没有对称的
 * send_invite_a，复用 b2b__build_dlg_req + txn_client_new 按 dialog 上下文拼。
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
        /* B-腿：直接 b2b__send_invite_b(c, body, len, reinv=1, NULL) */
        sip_txn_t *t = b2b__send_invite_b(c, 1, body, bodylen, 1, NULL);
        if (!t) return NSBC_ERR;
        b2b__leg_txn_store(&l->inv_txn, t);
        l->reinv = 1;
        l->reinv_from_peer = 0;   /* 本地 hold/resume 刷新，非对端请求 */
        return NSBC_OK;
    }

    /* A-腿：b2b__build_dlg_req + txn_client_new 镜像 b2b__send_invite_b 结构 */
    char branch[40];
    b2b__new_branch(branch, sizeof(branch));
    long cseq = ++l->cseq;
    char ruri[DLG_URI_MAX];
    snprintf(ruri, sizeof(ruri), "%s", l->ruri[0] ? l->ruri : l->target);
    char to_with_tag[DLG_URI_MAX + DLG_TAG_MAX + 16];
    snprintf(to_with_tag, sizeof(to_with_tag), "%s;tag=%s",
             l->to, l->rem_tag[0] ? l->rem_tag : "-");
    char out[SIP_MAX_MSG * 2];
    int n = b2b__build_dlg_req(co, l, SIP_M_INVITE, cseq, ruri, to_with_tag,
                          branch, NULL, body, bodylen,
                          bodylen ? "application/sdp" : NULL,
                          out, sizeof(out));
    if (n < 0) return NSBC_ERR;
    snprintf(l->last_branch, sizeof(l->last_branch), "%s", branch);
    sip_txn_t *t = txn_client_new(co->cfg.txn, TXN_ICT, branch, strlen(branch),
                                  SIP_M_INVITE, &l->dst, l->reliable,
                                  out, (size_t)n, b2b__cli_tu, c, nsbc_now_ms());
    if (!t) return NSBC_ERR;
    b2b__leg_txn_store(&l->inv_txn, t);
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
            b2b__send_cancel_req(call, lg);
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

    /* race guard：b2b__call_destroy 可能在别的线程跑（先 dead=1 再关对话），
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
        int changed = b2b__sdp_set_direction(new_sdp, &new_len, sizeof(new_sdp),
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
    if (!call || (body_len > 0 && !body)) return NSBC_INVAL;
    if (leg < -1 || leg > 1) return NSBC_INVAL;
    if (body_len > 4096) return NSBC_INVAL; /* 安全上限：MESSAGE body 不应过大 */

    b2b_core_t *co = call->core;
    if (!co || !co->cfg.txn) return NSBC_NOTSUP;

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
    b2b__new_branch(branch, sizeof(branch));
    long cs = ++dst->cseq;
    char to[B2B_HDR_MAX + DLG_TAG_MAX + 8];
    snprintf(to, sizeof(to), "%s;tag=%s", dst->to, dst->rem_tag);
    char ruri[DLG_URI_MAX + 8];
    snprintf(ruri, sizeof(ruri), "%s",
             dst->target[0] ? dst->target : dst->ruri);
    char out[SIP_MAX_MSG * 2];
    int n = b2b__build_dlg_req(co, dst, SIP_M_MESSAGE, cs,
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

    /* 客户端事务发起（NICT：MESSAGE 是非 INVITE）；b2b__cli_tu 到终态
     * 时自动释放双腿 guard（leg[1]/leg[0] 的 out_txn 分支都会命中
     * sip_upd_end，幂等）。此处无入站 srv_txn——API 发完立即返回。 */
    b2b__leg_txn_store(&dst->out_txn, txn_client_new(
        co->cfg.txn, TXN_NICT, branch, strlen(branch), SIP_M_MESSAGE,
        &dst->dst, dst->reliable, out, (size_t)n, b2b__cli_tu, call,
        nsbc_now_ms()));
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
    rec_sess_t *stopped = NULL;
    for (int i = 0; i < 2; ++i) {
        if (call->rec[i]) {
            rec_sess_t *s = (rec_sess_t *)call->rec[i];
            call->rec[i] = NULL;
            /* REC_MODE_SEPARATE 时 rec[0] 与 rec[1] 共享同一会话指针，去重防止 double-stop */
            if (s == stopped) continue;
            stopped = s;
            char p[REC_PATH_MAX];
            p[0] = '\0';
            uint64_t bytes = 0;
            int r = rec_stop(s, p, sizeof(p), &bytes);
            if (r != NSBC_OK && rc == NSBC_OK) rc = r;
            if (path_out && path_cap > 0 && p[0]) {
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
    if (!co || !callid_a || !callid_b ||
        !b2b_valid_callid(callid_a, strlen(callid_a)) ||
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
    b2b__buf_put(out, outsz, &pos,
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
