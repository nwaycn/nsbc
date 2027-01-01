/*
 * NSBC B2BUA — HA 对话锚点复制与故障切换重建（从 b2bua.c 拆出）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "b2b_internal.h"
#include "app_ctx.h"
#include "log.h"
#include "media_bridge.h"
#include "sip_profile.h"
#include "nsbc_common.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* === HA P1: STANDBY REPL_DIALOG / REPL_FULL apply 回调 ===
 * transport recv 线程调 — proxy 分发到各订阅者。
 * 处理：
 *   - REPL_DIALOG: round-robin 存入 co->ha_dlg_buf（256 槽）
 *     骨架期只做 failover 重建起点；后续 P1.5 替换成真正 callid→dialog hash
 *   - REPL_REG: 跳过（registrar 负责）
 *   - REPL_FULL: 跳过（骨架期）
 * 返回 NSBC_OK = 接受（ingest 推进 applied_seq）；非 OK → 计入 warn 但不跳序 */
int b2b__repl_apply(void *ud, const repl_rec_t *rec)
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
 * 保证 b2b__tbl_link 和 mem_slab_alloc_direct 安全。ha_dlg_lock 保护 buf 遍历。 */

/* CONFIRMED payload 扁平布局 b2b_repl_dlg_confirm_t 定义于 b2b_internal.h */

/* END 墓碑布局与 b2bua.c call_destroy 发布的 repl_dialog_end_v1_t 完全一致 */
typedef struct {
    uint8_t  action;      /* 1=END */
    char     callid_a[128];
    char     callid_b[128];
    uint8_t  leg0_state;
    uint8_t  leg1_state;
    uint8_t  a_final;
    uint8_t  reserved[4];
} b2b_repl_dlg_end_t;

static int ha_rec_is_end_tomb(const repl_rec_t *rec)
{
    if (rec->type != REPL_DIALOG || rec->len < sizeof(b2b_repl_dlg_end_t))
        return 0;
    return rec->payload[0] == 1;
}

/* 判断 tomb 是否终结了 callid_a/callid_b 对应对话（长度上限按各自数组容量有界比较） */
static int ha_end_matches_dlg(const repl_rec_t *rec, const char *cid_a,
                              const char *cid_b)
{
    b2b_repl_dlg_end_t end;
    memset(&end, 0, sizeof(end));
    memcpy(&end, rec->payload, sizeof(end));
    if (cid_a && cid_a[0] && end.callid_a[0] &&
        strncmp(end.callid_a, cid_a, 80) == 0 && end.callid_a[79] == '\0')
        return 1;
    if (cid_b && cid_b[0] && end.callid_b[0] &&
        strncmp(end.callid_b, cid_b, 80) == 0 && end.callid_b[79] == '\0')
        return 1;
    return 0;
}

static int b2b_repl_rebuild_from_buf(b2b_core_t *co)
{
    if (!co) return NSBC_INVAL;
    int rebuilt = 0, dup = 0, rebuilt_relay = 0, skipped_lim = 0;

    pthread_mutex_lock(&co->ha_dlg_lock);
    uint64_t buf_head_at_rebuild = co->ha_dlg_head;
    /* 循环缓冲必须按逻辑写入先后（旧→新）重放，不能按物理 slot 0..255 */
    uint64_t count = buf_head_at_rebuild < (uint64_t)HA_REPL_DIALOG_BUF_MAX
                   ? buf_head_at_rebuild : (uint64_t)HA_REPL_DIALOG_BUF_MAX;
    uint64_t base = buf_head_at_rebuild - count;

    /* 预留：CONFIRMED 与 END 最小有效长度 */
    const uint16_t conf_min_len =
        (uint16_t)offsetof(b2b_repl_dlg_confirm_t, srtp_roc_send_a);
    const uint16_t conf_elapsed_off =
        (uint16_t)offsetof(b2b_repl_dlg_confirm_t, elapsed_ms);

    for (uint64_t k = 0; k < count; k++) {
        uint64_t slot = (base + k) % (uint64_t)HA_REPL_DIALOG_BUF_MAX;
        const repl_rec_t *rec = &co->ha_dlg_buf[slot];
        if (rec->type != REPL_DIALOG || rec->len < conf_min_len) continue;

        const uint8_t *p = (const uint8_t *)rec->payload;
        if (p[0] != 0) continue;   /* 非 CONFIRMED（END 只作后续墓碑，不在此重建） */

        /* 拷贝到本地完整结构（对旧版本不含 roc/elapsed 尾部的载荷保持尾部为 0） */
        b2b_repl_dlg_confirm_t dl;
        memset(&dl, 0, sizeof(dl));
        size_t cpy = rec->len < sizeof(dl) ? (size_t)rec->len : sizeof(dl);
        memcpy(&dl, p, cpy);
        const b2b_repl_dlg_confirm_t *dlg = &dl;
        if (dlg->callid_a[0] == '\0') continue;

        /* A#4：若本 CONFIRMED 之后存在匹配 callid 的 END 墓碑，说明对话已终结，
         * 跳过重建，杜绝 failover 复活幽灵呼叫（END 之后重新发布的 CONFIRMED 不受影响）。 */
        int ended = 0;
        for (uint64_t q = k + 1; q < count && !ended; q++) {
            uint64_t sq = (base + q) % (uint64_t)HA_REPL_DIALOG_BUF_MAX;
            const repl_rec_t *r2 = &co->ha_dlg_buf[sq];
            if (!ha_rec_is_end_tomb(r2))
                continue;
            if (ha_end_matches_dlg(r2, dlg->callid_a, dlg->callid_b))
                ended = 1;
        }
        if (ended) { dup++; continue; }

        /* 去重: b2b__tbl_find 按 callid_a / callid_b 先查 — 防止 FULL push 重发
         * 同一 dialog 被重复挂链（孤儿 link 后续 BYE 找不到 anchor） */
        b2b_call_t *existing = NULL;
        existing = b2b__tbl_find(co, dlg->callid_a, strlen(dlg->callid_a), NULL);
        if (!existing && dlg->callid_b[0])
            existing = b2b__tbl_find(co, dlg->callid_b, strlen(dlg->callid_b), NULL);
        if (existing) { dup++; continue; }

        /* A#5：HA 重建呼叫同样占用全局并发槽（call_destroy 会对称 concurrent_dec） */
        if (!b2b__concurrent_try_inc(co)) {
            skipped_lim++;
            continue;
        }
        b2b_call_t *c = mem_slab_alloc_direct(co->slab);
        if (c == NULL) {
            b2b__concurrent_dec(co);
            llog(LOG_WARN, "b2b", "HA rebuild: slab alloc failed callid_a=%s", dlg->callid_a);
            continue;
        }
        memset(c, 0, sizeof(*c));
        pthread_mutex_init(&c->lock, NULL);
        pthread_mutex_init(&c->tmr_lock, NULL);
        c->refcnt = 1;   /* P0-3：创建引用 */
        c->magic = B2B_CALL_MAGIC;
        c->core = co;    /* 归属核心，销毁/挂断路径必需 */
        sip_upd_guard_init(&c->leg[0].guard);
        sip_upd_guard_init(&c->leg[1].guard);
        tw_node_init(&c->noanswer_node);
        tw_node_init(&c->rel1xx_node);
        tw_node_init(&c->call_limit_node);
        tw_node_init(&c->sched_hangup_node);
        tw_node_init(&c->ws_lost_node);
        tw_node_init(&c->leg[0].refresh_node);
        tw_node_init(&c->leg[0].expire_node);
        tw_node_init(&c->leg[1].refresh_node);
        tw_node_init(&c->leg[1].expire_node);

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
        /* CLOCK_MONOTONIC 为主机各自启动时钟，不可跨机直拷：
         * 用发布端记录的已流逝毫秒 elapsed_ms 折算成本机单调时钟起点（兼容无该字段旧帧）。 */
        uint64_t now_mono = nsbc_now_ms();
        if (rec->len >= conf_elapsed_off && dlg->elapsed_ms <= now_mono)
            c->start_ms = now_mono - dlg->elapsed_ms;
        else
            c->start_ms = now_mono;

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
        if (c->prof) {
            __sync_add_and_fetch(&c->prof->active_calls, 1u);
            c->prof_cnt_held = 1;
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

        /* 挂进 shard hash — b2b__tbl_link 内部自己拿 shard->lock */
        b2b__tbl_link(co, c, 0);  /* callid_a shard */
        b2b__tbl_link(co, c, 1);  /* callid_b shard */
        b2b__add_atomic(&co->active, 1);
        b2b__add_atomic(&co->total, 1);

        rebuilt++;
    }
    pthread_mutex_unlock(&co->ha_dlg_lock);

    llog(LOG_NOTICE, "b2b",
         "HA rebuild_from_buf: rebuilt=%d dup=%d skipped_lim=%d rebuilt_relay=%d buf_head=%llu",
         rebuilt, dup, skipped_lim, rebuilt_relay, (unsigned long long)buf_head_at_rebuild);
    return NSBC_OK;
}

void b2b__repl_on_role_switch(void *ud, ha_role_t role)
{
    b2b_core_t *co = ud;
    if (!co) return;
    if (role == HA_ROLE_ACTIVE) {
        llog(LOG_NOTICE, "b2b", "HA role→ACTIVE: trigger dialog rebuild");
        b2b_repl_rebuild_from_buf(co);
    }
    /* role=STANDBY 时不做 — 新 ACTIVE 切过来时 ha_dlg_buf 已经在 STANDBY 侧写好了 */
}
