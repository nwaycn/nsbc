/* ============================================================================
 * Unit test: B2BUA Phase 1 模块化拆分全覆盖与边界回归测试
 *
 * 覆盖模块：
 *   1. b2b_hooks.c     — 7 条多槽 Hook 链（去重/容量/保序/短路/回调重入不死锁）
 *   2. b2b_ha.c        — REPL_FULL 清空 / REPL_DIALOG 回绕 / failover 重建与去重 /
 *                        重建后 c->core 与 active 计数完整性（含安全销毁）
 *   3. b2b_diag.c      — b2b__buf_put 截断 / b2b_list_calls 去重与小缓冲 /
 *                        b2b_dump_call（UNAVAILABLE 与 media_view 真值）
 *   4. b2b_ctrl.c      — Call-ID 白名单 / PT 协商 / 单编码改写 / SDP 方向改写 /
 *                        AoR 提取 / 通道变量 / mute / status / bridge NULL 防御
 *   5. b2b_xfer.c      — b2b_transfer_call 参数与状态守卫 / 咨询转边界
 *   6. b2b_originate.c — NULL 防御 / 并发门控 / SDP_MAX 1 字节越界写回归
 *
 * 构建与运行（Linux）：
 *   make build/tests/unit/t_b2b_split && ./build/tests/unit/t_b2b_split
 *   make SANITIZE=debug BUILD=build-debug build-debug/tests/unit/t_b2b_split \
 *     && ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 ./build-debug/tests/unit/t_b2b_split
 * ========================================================================== */

#include "../../src/sip/b2b_internal.h"
#include "app_ctx.h"
#include "callctrl.h"
#include "mem.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 测试可执行文件不链接 main.o，提供最小全局上下文 stub */
nsbc_ctx_t *nsbc_get_ctx(void)
{
    return NULL;
}

/* ============================================================================
 * 1. b2b_hooks.c 测试
 * ========================================================================== */

static int g_end_hits = 0;
static int g_end_last_final = 0;

static void end_hook_a(void *call_key, int a_final, void *ud)
{
    (void)call_key;
    int *tag = (int *)ud;
    g_end_hits += *tag;
    g_end_last_final = a_final;
}

static void end_hook_reentrant(void *call_key, int a_final, void *ud)
{
    (void)call_key;
    (void)a_final;
    /* 回调内重入 rm 自身：验证解锁后执行不会自锁死锁 */
    b2b_call_destroy_rm(end_hook_reentrant, ud);
    g_end_hits += 100;
}

static int sdp_hook_dummy(void *call_key, const char *in, size_t inlen,
                          char *out, size_t outsz, void *ud)
{
    (void)call_key; (void)in; (void)inlen; (void)out; (void)outsz; (void)ud;
    return 0;
}

static int g_reg_order[4];
static int g_reg_n = 0;

static int reg_hook_deny(sip_tr_proto_t proto, const nsbc_sa_t *src,
                         sip_msg_t *msg, const char *raw, size_t rawlen,
                         sip_txn_t *txn, void *ud)
{
    (void)proto; (void)src; (void)msg; (void)raw; (void)rawlen; (void)txn;
    /* 回调内重入注销自身，验证快照后解锁无死锁 */
    b2b_register_hook_rm(reg_hook_deny, ud);
    g_reg_order[g_reg_n++] = 1;
    return NSBC_PERM_DENIED;
}

static int reg_hook_ok(sip_tr_proto_t proto, const nsbc_sa_t *src,
                       sip_msg_t *msg, const char *raw, size_t rawlen,
                       sip_txn_t *txn, void *ud)
{
    (void)proto; (void)src; (void)msg; (void)raw; (void)rawlen; (void)txn; (void)ud;
    g_reg_order[g_reg_n++] = 2;
    return NSBC_OK;
}

static int reg_hook_noent(sip_tr_proto_t proto, const nsbc_sa_t *src,
                          sip_msg_t *msg, const char *raw, size_t rawlen,
                          sip_txn_t *txn, void *ud)
{
    (void)proto; (void)src; (void)msg; (void)raw; (void)rawlen; (void)txn; (void)ud;
    g_reg_order[g_reg_n++] = 3;
    return NSBC_NOENT;
}

static int g_guard_hits = 0;
static int guard_hook_allow(const char *ip, b2b_guard_evt_t evt, void *ud)
{
    (void)ip; (void)evt; (void)ud;
    g_guard_hits++;
    return NSBC_OK;
}

static int guard_hook_block(const char *ip, b2b_guard_evt_t evt, void *ud)
{
    (void)evt; (void)ud;
    g_guard_hits += 10;
    return strcmp(ip, "192.0.2.99") == 0 ? NSBC_PERM_DENIED : NSBC_OK;
}

static int g_resp_hits = 0;
static void resp_hook_cb(const char *cid, int status, const char *www, void *ud)
{
    (void)cid; (void)www;
    g_resp_hits += status;
    b2b_resp_hook_rm(resp_hook_cb, ud);
}

static int g_cdr_hits = 0;
static void cdr_hook_cb(void *ud, const cdr_event_t *ev)
{
    (void)ev;
    g_cdr_hits++;
    b2b_cdr_hook_rm(cdr_hook_cb, ud);
}

static int g_mv_hits = 0;
static int mv_hook_cb(void *call_key, int b_leg, b2b_media_view_t *view, void *ud)
{
    (void)call_key; (void)ud;
    g_mv_hits++;
    memset(view, 0, sizeof(*view));
    view->valid = 1;
    view->mode = B2B_M_RELAY;
    view->gate_open = 1;
    view->have_ssrc_in = 1;
    view->ssrc_in = b_leg ? 0x22222222u : 0x11111111u;
    view->have_ssrc_out = 1;
    view->ssrc_out = b_leg ? 0x44444444u : 0x33333333u;
    view->have_cname = 1;
    snprintf(view->cname, sizeof(view->cname), "leg%d@nsbc.test", b_leg);
    view->have_vq = 1;
    view->vq_fraction = 5;
    view->vq_lost = 2;
    view->vq_jitter = 160;
    return NSBC_OK;
}

static void test_hooks(void)
{
    int tag1 = 1, tag2 = 2;
    int u_pool[B2B_END_HOOK_MAX + 2];

    /* 1. call_destroy 链：参数校验、去重、重入、清空 */
    b2b_call_destroy_rm_all();
    assert(b2b_call_destroy_add(NULL, NULL) == NSBC_INVAL);
    assert(b2b_call_destroy_add(end_hook_a, &tag1) == NSBC_OK);
    assert(b2b_call_destroy_add(end_hook_a, &tag1) == NSBC_OK); /* 幂等去重 */
    assert(b2b_call_destroy_add(end_hook_a, &tag2) == NSBC_OK);
    assert(b2b_call_destroy_add(end_hook_reentrant, &tag1) == NSBC_OK);

    g_end_hits = 0;
    b2b__run_end_hooks(NULL, 487);
    assert(g_end_hits == 103);
    assert(g_end_last_final == 487);

    /* 重入已移除 end_hook_reentrant，再次触发只剩 tag1 + tag2 */
    g_end_hits = 0;
    b2b__run_end_hooks(NULL, 200);
    assert(g_end_hits == 3);
    assert(g_end_last_final == 200);

    b2b_call_destroy_rm_all();
    for (int i = 0; i < B2B_END_HOOK_MAX; ++i) {
        u_pool[i] = i;
        assert(b2b_call_destroy_add(end_hook_a, &u_pool[i]) == NSBC_OK);
    }
    assert(b2b_call_destroy_add(end_hook_a, &u_pool[B2B_END_HOOK_MAX]) == NSBC_NOSPC);
    b2b_call_destroy_rm_all();

    /* 2. SDP 链：非法 kind / 快照 / 清理 */
    assert(b2b_sdp_hook_add((b2b_sdp_hook_kind_t)-1, sdp_hook_dummy, NULL) == NSBC_INVAL);
    assert(b2b_sdp_hook_add(B2B_SDP_HOOK_KINDS, sdp_hook_dummy, NULL) == NSBC_INVAL);
    assert(b2b_sdp_hook_add(B2B_SDP_OFFER, NULL, NULL) == NSBC_INVAL);
    assert(b2b_sdp_hook_add(B2B_SDP_OFFER, sdp_hook_dummy, &tag1) == NSBC_OK);
    assert(b2b_sdp_hook_add(B2B_SDP_OFFER, sdp_hook_dummy, &tag2) == NSBC_OK);
    assert(b2b__sdp_hook_count(B2B_SDP_OFFER) == 2);
    assert(b2b__sdp_hook_count(B2B_SDP_ANSWER) == 0);
    b2b_sdp_hook_slot_t snap[4];
    assert(b2b__sdp_hooks_snapshot(B2B_SDP_OFFER, snap, 1) == 1);
    assert(snap[0].ud == &tag1);
    assert(b2b__sdp_hooks_snapshot(B2B_SDP_OFFER, snap, 4) == 2);
    assert(snap[1].ud == &tag2);
    b2b_sdp_hook_rm(B2B_SDP_OFFER, sdp_hook_dummy, &tag1);
    assert(b2b__sdp_hook_count(B2B_SDP_OFFER) == 1);
    b2b_sdp_hook_rm(B2B_SDP_OFFER, sdp_hook_dummy, &tag2);
    assert(b2b__sdp_hook_count(B2B_SDP_OFFER) == 0);

    /* 3. REGISTER 链：PERM_DENIED 短路 + 重入卸载不死锁 */
    assert(b2b_register_hook_add(NULL, NULL) == NSBC_INVAL);
    assert(b2b_register_hook_add(reg_hook_deny, &tag1) == NSBC_OK);
    assert(b2b_register_hook_add(reg_hook_ok, &tag2) == NSBC_OK);
    assert(b2b__reg_hook_count() == 2);
    g_reg_n = 0;
    assert(b2b__run_reg_hooks(SIP_TR_UDP, NULL, NULL, NULL) == 1);
    assert(g_reg_n == 1 && g_reg_order[0] == 1); /* deny 短路了 ok，且重入移除了自己 */
    assert(b2b__reg_hook_count() == 1);
    g_reg_n = 0;
    assert(b2b__run_reg_hooks(SIP_TR_UDP, NULL, NULL, NULL) == 1);
    assert(g_reg_n == 1 && g_reg_order[0] == 2);
    b2b_register_hook_rm(reg_hook_ok, &tag2);
    assert(b2b_register_hook_add(reg_hook_noent, NULL) == NSBC_OK);
    assert(b2b__run_reg_hooks(SIP_TR_UDP, NULL, NULL, NULL) == 0);
    b2b_register_hook_rm(reg_hook_noent, NULL);
    assert(b2b__reg_hook_count() == 0);

    /* 4. Guard 链：空 IP 放行、拦截短路、notify 广播 */
    assert(b2b_guard_hook_add(NULL, NULL) == NSBC_INVAL);
    assert(b2b_guard_hook_add(guard_hook_block, NULL) == NSBC_OK);
    assert(b2b_guard_hook_add(guard_hook_allow, NULL) == NSBC_OK);
    assert(b2b_guard_check(NULL, B2B_GUARD_INVITE) == NSBC_OK);
    assert(b2b_guard_check("", B2B_GUARD_INVITE) == NSBC_OK);
    g_guard_hits = 0;
    assert(b2b_guard_check("192.0.2.99", B2B_GUARD_INVITE) == NSBC_PERM_DENIED);
    assert(g_guard_hits == 10); /* 短路，未走到 allow */
    g_guard_hits = 0;
    assert(b2b_guard_check("192.0.2.10", B2B_GUARD_INVITE) == NSBC_OK);
    assert(g_guard_hits == 11);
    g_guard_hits = 0;
    b2b_guard_notify("192.0.2.99", B2B_GUARD_AUTH_FAIL);
    assert(g_guard_hits == 11); /* notify 不短路 */
    b2b_guard_hook_rm(guard_hook_block, NULL);
    b2b_guard_hook_rm(guard_hook_allow, NULL);

    /* 5. Resp / CDR / MediaView 链：快照后解锁回调重入安全 */
    assert(b2b_resp_hook_add(resp_hook_cb, &tag1) == NSBC_OK);
    assert(b2b__resp_hook_count() == 1);
    g_resp_hits = 0;
    b2b__run_resp_hooks("cid-1", 401, "Digest realm=\"x\"");
    assert(g_resp_hits == 401);
    assert(b2b__resp_hook_count() == 0);

    assert(b2b_cdr_hook_add(cdr_hook_cb, &tag1) == NSBC_OK);
    assert(b2b__cdr_hook_count() == 1);
    g_cdr_hits = 0;
    cdr_event_t ev;
    memset(&ev, 0, sizeof(ev));
    b2b__run_cdr_hooks(&ev);
    assert(g_cdr_hits == 1);
    assert(b2b__cdr_hook_count() == 0);

    assert(b2b_media_view_hook_add(mv_hook_cb, NULL) == NSBC_OK);
    assert(b2b__media_view_hook_count() == 1);
    b2b_media_view_t mv;
    g_mv_hits = 0;
    assert(b2b__run_media_view_hooks(NULL, 0, &mv) == 1);
    assert(g_mv_hits == 1 && mv.valid == 1 && mv.ssrc_in == 0x11111111u);
    b2b_media_view_hook_rm(mv_hook_cb, NULL);
    assert(b2b__media_view_hook_count() == 0);

    puts("  [PASS] b2b_hooks: 7 条 Hook 链去重/容量/短路/回调重入");
}

/* ============================================================================
 * 2. 辅助：构造轻量级 b2b_core_t（测试完干净释放，无内存泄漏）
 * ========================================================================== */

static void create_test_core(mem_arena_t **arena_out, b2b_core_t **co_out)
{
    mem_arena_cfg_t acfg = { MEM_DOMAIN_SIGNAL, 8u * 1024u * 1024u, 0, 0 };
    assert(mem_arena_create(&acfg, arena_out) == NSBC_OK);

    b2b_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.sig_arena = *arena_out;
    cfg.capacity = 32;
    cfg.local_host = "127.0.0.1";
    cfg.local_udp_port = 5060;
    cfg.max_concurrent_calls = 4;

    assert(b2b_core_create(&cfg, co_out) == NSBC_OK);
    assert(*co_out != NULL);
}

static void destroy_test_core(mem_arena_t *arena, b2b_core_t *co)
{
    b2b_core_destroy(co);
    mem_arena_destroy(arena);
}

/* 构造一条 HA REPL_DIALOG CONFIRMED 复制记录并推入 b2b_core */
static void push_ha_dialog(b2b_core_t *co, uint8_t action,
                           const char *cid_a, const char *cid_b)
{
    repl_rec_t rec;
    memset(&rec, 0, sizeof(rec));
    rec.type = REPL_DIALOG;
    rec.ver = 6;
    rec.len = (uint16_t)sizeof(b2b_repl_dlg_confirm_t);

    b2b_repl_dlg_confirm_t dlg;
    memset(&dlg, 0, sizeof(dlg));
    dlg.action = action;
    if (cid_a) snprintf(dlg.callid_a, sizeof(dlg.callid_a), "%s", cid_a);
    if (cid_b) snprintf(dlg.callid_b, sizeof(dlg.callid_b), "%s", cid_b);
    snprintf(dlg.loc_tag_a, sizeof(dlg.loc_tag_a), "ltag-a");
    snprintf(dlg.rem_tag_a, sizeof(dlg.rem_tag_a), "rtag-a");
    snprintf(dlg.loc_tag_b, sizeof(dlg.loc_tag_b), "ltag-b");
    snprintf(dlg.rem_tag_b, sizeof(dlg.rem_tag_b), "rtag-b");
    dlg.cseq_a = 10;
    dlg.cseq_b = 20;
    dlg.leg0_state = LEG_CONFIRMED;
    dlg.leg1_state = LEG_CONFIRMED;
    dlg.a_final = 200;
    memcpy(rec.payload, &dlg, sizeof(dlg));
    assert(b2b__repl_apply(co, &rec) == NSBC_OK);
}

/* ============================================================================
 * 3. b2b_ha.c + b2b_diag.c + b2b_ctrl.c + b2b_xfer.c 集成与边界测试
 * ========================================================================== */

static void test_ha_diag_ctrl_xfer(void)
{
    mem_arena_t *arena = NULL;
    b2b_core_t *co = NULL;
    create_test_core(&arena, &co);

    /* --- 3.1 b2b_ha.c: REPL_APPLY / REPL_FULL / 重建 / 去重 / c->core 回归 --- */
    assert(b2b__repl_apply(NULL, NULL) == NSBC_INVAL);
    assert(b2b__repl_apply(co, NULL) == NSBC_INVAL);

    /* 非 DIALOG/FULL 忽略 */
    repl_rec_t other;
    memset(&other, 0, sizeof(other));
    other.type = REPL_REG;
    assert(b2b__repl_apply(co, &other) == NSBC_OK);
    assert(co->ha_dlg_head == 0);

    /* 推入 3 条：1 条有效 CONFIRMED、1 条重复 CONFIRMED、1 条 action=1 END */
    push_ha_dialog(co, 0, "call-ha-a-001@test", "call-ha-b-001@test");
    push_ha_dialog(co, 0, "call-ha-a-001@test", "call-ha-b-001@test");
    push_ha_dialog(co, 1, "call-ha-ended@test", "call-ha-ended-b@test");
    assert(co->ha_dlg_head == 3);

    /* STANDBY 角色切换不重建 */
    b2b__repl_on_role_switch(co, HA_ROLE_STANDBY);
    assert(b2b_active_calls(co) == 0);

    /* ACTIVE 角色切换：重建 1 条，去重 1 条，跳过 END 1 条 */
    b2b__repl_on_role_switch(co, HA_ROLE_ACTIVE);
    assert(b2b_active_calls(co) == 1);
    assert(b2b_total_calls(co) == 1);

    /* 两条腿的 Call-ID 均能查到同一个 b2b_call_t，且 refcnt 配对正常 */
    b2b_call_t *ca = b2b_find_callid(co, "call-ha-a-001@test", strlen("call-ha-a-001@test"));
    b2b_call_t *cb = b2b_find_callid(co, "call-ha-b-001@test", strlen("call-ha-b-001@test"));
    assert(ca != NULL && ca == cb);
    assert(ca->core == co);
    assert(b2b_call_is_alive(ca) == 1);
    assert(b2b_call_is_alive(NULL) == 0);
    assert(b2b_leg_state(ca, 0) == LEG_CONFIRMED);
    assert(b2b_leg_state(ca, 1) == LEG_CONFIRMED);
    assert(b2b_find_callid(co, "call-ha-ended@test", strlen("call-ha-ended@test")) == NULL);

    /* REPL_FULL len=0 清空环形缓冲 */
    repl_rec_t clear_rec;
    memset(&clear_rec, 0, sizeof(clear_rec));
    clear_rec.type = REPL_FULL;
    clear_rec.len = 0;
    assert(b2b__repl_apply(co, &clear_rec) == NSBC_OK);
    assert(co->ha_dlg_head == 0);

    /* --- 3.2 b2b_diag.c: b2b__buf_put / b2b_list_calls / b2b_dump_call --- */
    char small[8];
    size_t pos = 0;
    assert(b2b__buf_put(small, sizeof(small), &pos, "12345") == NSBC_OK);
    assert(pos == 5 && strcmp(small, "12345") == 0);
    assert(b2b__buf_put(small, sizeof(small), &pos, "678") == NSBC_NOSPC);
    assert(pos == sizeof(small));
    assert(b2b__buf_put(small, sizeof(small), &pos, "x") == NSBC_NOSPC);

    /* list 去重（双 leg 挂不同 shard，仅输出 1 行）+ 小缓冲边界 */
    char list_buf[2048];
    assert(b2b_list_calls(co, list_buf, sizeof(list_buf)) == NSBC_OK);
    assert(strstr(list_buf, "call-ha-a-001@test") != NULL);
    assert(strstr(list_buf, "channels=1 truncated=0") != NULL);
    char tiny[12];
    assert(b2b_list_calls(co, tiny, sizeof(tiny)) == NSBC_NOSPC);

    /* dump：参数校验 + 无 media_view 时 UNAVAILABLE + 有 media_view 时精确输出 */
    char dump_buf[4096];
    assert(b2b_dump_call(co, NULL, 0, dump_buf, sizeof(dump_buf)) == NSBC_INVAL);
    assert(b2b_dump_call(co, "not-found", 9, dump_buf, sizeof(dump_buf)) == NSBC_NOENT);
    assert(b2b_dump_call(co, "call-ha-a-001@test", strlen("call-ha-a-001@test"),
                         dump_buf, sizeof(dump_buf)) == NSBC_OK);
    assert(strstr(dump_buf, "mode=UNAVAILABLE") != NULL);

    assert(b2b_media_view_hook_add(mv_hook_cb, NULL) == NSBC_OK);
    assert(b2b_dump_call(co, "call-ha-b-001@test", strlen("call-ha-b-001@test"),
                         dump_buf, sizeof(dump_buf)) == NSBC_OK);
    assert(strstr(dump_buf, "ssrc_in=11111111") != NULL);
    assert(strstr(dump_buf, "cname=leg0@nsbc.test") != NULL);
    assert(strstr(dump_buf, "ssrc_out=44444444") != NULL);
    assert(strstr(dump_buf, "vq=fl=5/lost=2/jit=160") != NULL);
    b2b_media_view_hook_rm(mv_hook_cb, NULL);

    /* --- 3.3 b2b_ctrl.c: 通道变量 / mute / status / bridge NULL 防御 --- */
    char vbuf[64];
    assert(b2b_call_set_var(NULL, 0, "k", "v") == NSBC_INVAL);
    assert(b2b_call_set_var(ca, 2, "k", "v") == NSBC_INVAL);
    assert(b2b_call_get_var(ca, 0, "missing", vbuf, sizeof(vbuf)) == NSBC_NOENT);
    assert(b2b_call_set_var(ca, 0, "tenant", "acme") == NSBC_OK);
    assert(b2b_call_get_var(ca, 0, "tenant", vbuf, sizeof(vbuf)) == NSBC_OK);
    assert(strcmp(vbuf, "acme") == 0);
    /* chan_var_val_valid 拒绝空值 */
    assert(b2b_call_set_var(ca, 0, "empty", NULL) == NSBC_INVAL);

    /* mute */
    assert(b2b_mute_call(NULL, 0, 1) == NSBC_INVAL);
    assert(b2b_mute_call(ca, 5, 1) == NSBC_INVAL);
    assert(b2b_mute_call(ca, 0, 1) == NSBC_OK);
    assert(ca->muted[0] == 1 && ca->muted[1] == 0);
    assert(b2b_mute_call(ca, -1, 0) == NSBC_OK);
    assert(ca->muted[0] == 0 && ca->muted[1] == 0);

    /* status */
    char status_buf[512];
    assert(b2b_status(NULL, status_buf, sizeof(status_buf)) == NSBC_INVAL);
    assert(b2b_status(co, status_buf, 16) == NSBC_INVAL);
    assert(b2b_status(co, status_buf, sizeof(status_buf)) == NSBC_OK);
    assert(strstr(status_buf, "active_calls=1") != NULL);

    /* bridge NULL 防御回归（旧版会 strlen(NULL) 崩溃） */
    assert(b2b_bridge(co, NULL, "call-ha-a-001@test") == NSBC_INVAL);
    assert(b2b_bridge(co, "call-ha-a-001@test", NULL) == NSBC_INVAL);
    assert(b2b_bridge(co, "call-ha-a-001@test", "call-ha-a-001@test") == NSBC_INVAL);
    assert(b2b_bridge(co, "call-ha-a-001@test", "nonexistent@test") == NSBC_NOENT);

    /* dtmf / message / cancel 参数校验 */
    assert(b2b_send_dtmf(ca, 0, "", 0, 10, 160) == NSBC_INVAL);
    assert(b2b_send_dtmf(ca, 0, "12Z", 3, 10, 160) == NSBC_INVAL);
    assert(b2b_send_dtmf(ca, 0, "123#", 4, 99, 160) == NSBC_INVAL);
    assert(b2b_send_dtmf(ca, 0, "123#", 4, 10, 160) == NSBC_NOTSUP); /* 未装配 bridge_ctrl */
    assert(b2b_send_message(NULL, 0, "hi", 2) == NSBC_INVAL);
    assert(b2b_send_message(ca, 5, "hi", 2) == NSBC_INVAL);
    assert(b2b_send_message(ca, 0, NULL, 2) == NSBC_INVAL);
    assert(b2b_send_message(ca, 0, "hi", 2) == NSBC_NOTSUP); /* 未装配 txn 管理器 */
    assert(b2b_cancel_call(NULL, 0) == NSBC_INVAL);
    assert(b2b_cancel_call(ca, -1) == NSBC_NOENT); /* 已 CONFIRMED 不能 CANCEL */

    /* --- 3.4 b2b_xfer.c: 参数白名单与状态守卫 --- */
    assert(b2b_transfer_call(NULL, 0, "1002", CCF_XFER_BLIND, NULL, NULL) == NSBC_INVAL);
    assert(b2b_transfer_call(ca, 0, "1002 bad", CCF_XFER_BLIND, NULL, NULL) == NSBC_INVAL);
    assert(b2b_transfer_call(ca, 0, "1002\r\n", CCF_XFER_BLIND, NULL, NULL) == NSBC_INVAL);
    assert(b2b_transfer_call(ca, 0, "1002", 99, NULL, NULL) == NSBC_INVAL);
    assert(b2b_transfer_call(ca, 0, "1002", CCF_XFER_CONSULTED, NULL, NULL) == NSBC_INVAL);
    assert(b2b_transfer_call(ca, 0, "1002", CCF_XFER_CONSULTED, NULL, "bad-replaces") == NSBC_NOENT); /* 未建 dlg 先拦 */
    assert(b2b_transfer_call(ca, 0, "1002", CCF_XFER_BLIND, NULL, NULL) == NSBC_NOENT); /* 未建 dlg */

    /* xfer_active=1 防并发守卫 */
    call_lock(ca);
    ca->xfer_active = 1;
    call_unlock(ca);
    assert(b2b_transfer_call(ca, 0, "1002", CCF_XFER_BLIND, NULL, NULL) == NSBC_AGAIN);
    call_lock(ca);
    ca->xfer_active = 0;
    call_unlock(ca);

    /* 咨询转：无 replaces -> INVAL；目标不存在 -> NOENT；自转接 -> INVAL 且 refcnt 归还 */
    assert(b2b__attended_transfer(ca, 0) == NSBC_INVAL);
    ca->refer_has_replaces = 1;
    ca->xfer_norefersub = 1;
    snprintf(ca->refer_repl_cid, sizeof(ca->refer_repl_cid), "missing-consult@test");
    assert(b2b__attended_transfer(ca, 0) == NSBC_NOENT);
    ca->refer_has_replaces = 1;
    snprintf(ca->refer_repl_cid, sizeof(ca->refer_repl_cid), "call-ha-a-001@test");
    assert(b2b__attended_transfer(ca, 0) == NSBC_INVAL);

    /* --- 3.5 重建呼叫安全销毁回归：验证不因 c->core==NULL 崩溃且计数归 0 --- */
    b2b_call_put(cb);
    b2b__call_destroy(ca); /* 释放创建引用，此时我们仍持有 ca 的 find_ref 引用 */
    assert(ca->dead == 1);
    assert(b2b_call_is_alive(ca) == 0);
    assert(b2b_active_calls(co) == 0);
    assert(b2b_call_get_var(ca, 0, "tenant", vbuf, sizeof(vbuf)) == NSBC_NOENT);
    b2b_call_put(ca); /* 最后一个引用释放，归还 slab */
    assert(b2b_find_callid(co, "call-ha-a-001@test", strlen("call-ha-a-001@test")) == NULL);

    destroy_test_core(arena, co);
    puts("  [PASS] b2b_ha / b2b_diag / b2b_ctrl / b2b_xfer: 集成与高危回归");
}

/* ============================================================================
 * 4. b2b_ctrl.c 纯函数 SDP / PT / Call-ID / AoR 边界测试
 * ========================================================================== */

static void test_ctrl_pure_helpers(void)
{
    /* Call-ID 白名单 */
    assert(b2b_valid_callid("abc-123@host.example", 20) == 1);
    assert(b2b_valid_callid(NULL, 0) == 0);
    assert(b2b_valid_callid("", 0) == 0);
    assert(b2b_valid_callid("bad id", 6) == 0);
    assert(b2b_valid_callid("bad\r\nid", 7) == 0);
    assert(b2b_valid_callid("bad\x7f", 4) == 0);
    char over[DLG_CALLID_MAX + 4];
    memset(over, 'x', sizeof(over) - 1);
    over[sizeof(over) - 1] = '\0';
    assert(b2b_valid_callid(over, DLG_CALLID_MAX) == 0);

    /* Early media PT 挑选 */
    const char *sdp_pcma_first =
        "v=0\r\nm=audio 10000 RTP/AVP 101 8 0\r\na=rtpmap:8 PCMA/8000\r\n";
    const char *sdp_g729_only =
        "v=0\r\nm=audio 10000 RTP/AVP 18 101\r\na=rtpmap:18 G729/8000\r\n";
    const char *sdp_opus_only =
        "v=0\r\nm=audio 10000 RTP/AVP 111\r\na=rtpmap:111 opus/48000/2\r\n";
    assert(b2b__em_pick_play_pt(NULL) == -1);
    assert(b2b__em_pick_play_pt(sdp_pcma_first) == 8);
    assert(b2b__em_pick_play_pt(sdp_g729_only) == -1);
    assert(b2b__em_pick_ring_pt(sdp_g729_only) == 18);
    assert(b2b__em_pick_play_pt(sdp_opus_only) == -1);
    assert(b2b__em_pick_ring_pt(sdp_opus_only) == -1);

    /* preanswer 单音频 PT 改写（保留 video 行和 rtpmap） */
    const char *sdp_av =
        "v=0\r\n"
        "m=audio 20000 RTP/AVP 18 8 0\r\n"
        "a=rtpmap:8 PCMA/8000\r\n"
        "m=video 20002 RTP/AVP 96\r\n"
        "a=rtpmap:96 H264/90000\r\n";
    char out_sdp[512];
    int olen = b2b__em_sdp_audio_single_pt(sdp_av, (int)strlen(sdp_av),
                                           out_sdp, sizeof(out_sdp), 8);
    assert(olen > 0);
    assert(strstr(out_sdp, "m=audio 20000 RTP/AVP 8\r\n") != NULL);
    assert(strstr(out_sdp, "m=video 20002 RTP/AVP 96\r\n") != NULL);
    assert(strstr(out_sdp, "a=rtpmap:96 H264/90000\r\n") != NULL);
    assert(b2b__em_sdp_audio_single_pt(sdp_av, (int)strlen(sdp_av),
                                       out_sdp, 16, 8) < 0);

    /* RFC 3264 SDP 方向解析 / 改写 / 应答补方向 */
    assert(b2b__sdp_answer_dir(SDP_DIR_SENDONLY) == SDP_DIR_RECVONLY);
    assert(b2b__sdp_answer_dir(SDP_DIR_RECVONLY) == SDP_DIR_SENDONLY);
    assert(b2b__sdp_answer_dir(SDP_DIR_INACTIVE) == SDP_DIR_INACTIVE);
    assert(b2b__sdp_answer_dir(SDP_DIR_SENDRECV) == SDP_DIR_SENDRECV);
    assert(b2b__sdp_answer_dir(SDP_DIR_NONE) == SDP_DIR_NONE);

    char dir_sdp[256];
    snprintf(dir_sdp, sizeof(dir_sdp), "v=0\r\nm=audio 9000 RTP/AVP 0\r\n");
    size_t dlen = strlen(dir_sdp);
    assert(b2b__sdp_get_direction(dir_sdp, dlen) == SDP_DIR_NONE);
    assert(b2b__sdp_set_direction(dir_sdp, &dlen, sizeof(dir_sdp), SDP_DIR_SENDONLY) == 1);
    assert(b2b__sdp_get_direction(dir_sdp, dlen) == SDP_DIR_SENDONLY);
    assert(b2b__sdp_set_direction(dir_sdp, &dlen, sizeof(dir_sdp), SDP_DIR_INACTIVE) == 1);
    assert(b2b__sdp_get_direction(dir_sdp, dlen) == SDP_DIR_INACTIVE);
    /* 容量不足返回 0 */
    size_t tight_len = 24;
    char tight_buf[30] = "v=0\r\nm=audio 9000 RTP/AV";
    assert(b2b__sdp_set_direction(tight_buf, &tight_len, sizeof(tight_buf),
                                  SDP_DIR_SENDRECV) == 0);

    /* AoR 提取（静态零初始化栈对象仅测纯字符串提取） */
    b2b_call_t *dummy = calloc(1, sizeof(*dummy));
    assert(dummy != NULL);
    snprintf(dummy->leg[0].from, sizeof(dummy->leg[0].from),
             "\"Alice\" <sip:1001@nsbc.local:5060>;tag=xyz");
    snprintf(dummy->leg[1].ruri, sizeof(dummy->leg[1].ruri),
             "sips:1002@nsbc.local;transport=tls");
    char aor[64];
    b2b__call_aor_of(dummy, 0, aor, sizeof(aor));
    assert(strcmp(aor, "1001@nsbc.local:5060") == 0);
    b2b__call_aor_of(dummy, 1, aor, sizeof(aor));
    assert(strcmp(aor, "1002@nsbc.local") == 0);
    free(dummy);

    puts("  [PASS] b2b_ctrl: Call-ID / PT / SDP 方向 / AoR 纯函数边界");
}

/* ============================================================================
 * 5. b2b_originate.c 边界与 1 字节栈越界回归测试
 * ========================================================================== */

static void test_originate_guards(void)
{
    mem_arena_t *arena = NULL;
    b2b_core_t *co = NULL;
    create_test_core(&arena, &co);

    b2b_orig_t orig;
    memset(&orig, 0, sizeof(orig));

    /* NULL 与空目标防御 */
    assert(b2b_originate(NULL, &orig, NULL) == NSBC_INVAL);
    assert(b2b_originate(co, NULL, NULL) == NSBC_INVAL);
    assert(b2b_originate(co, &orig, NULL) == NSBC_INVAL); /* to_uri == NULL */
    orig.to_uri = "";
    assert(b2b_originate(co, &orig, NULL) == NSBC_INVAL);

    /* SDP_MAX 边界回归：== B2B_SDP_MAX 与 > B2B_SDP_MAX 均返回 NOSPC，不越界写，不漏并发槽 */
    static char big_sdp[B2B_SDP_MAX + 16];
    memset(big_sdp, 'a', sizeof(big_sdp) - 1);
    big_sdp[sizeof(big_sdp) - 1] = '\0';
    orig.from_user = "1000";
    orig.to_uri = "sip:1001@127.0.0.1:5060";
    orig.sdp = big_sdp;
    orig.sdp_len = B2B_SDP_MAX;
    assert(b2b_originate(co, &orig, NULL) == NSBC_NOSPC);
    assert(co->atomic_concurrent == 0);

    orig.sdp_len = B2B_SDP_MAX + 8;
    assert(b2b_originate(co, &orig, NULL) == NSBC_NOSPC);
    assert(co->atomic_concurrent == 0);

    /* 并发上限门控：占满 max_concurrent_calls(=4) 后拒绝新 originate */
    co->atomic_concurrent = co->cfg.max_concurrent_calls;
    orig.sdp = NULL;
    orig.sdp_len = 0;
    assert(b2b_originate(co, &orig, NULL) == NSBC_NOSPC);
    assert(co->atomic_concurrent == co->cfg.max_concurrent_calls);
    co->atomic_concurrent = 0;

    destroy_test_core(arena, co);
    puts("  [PASS] b2b_originate: NULL 防御 / 并发门控 / SDP_MAX 越界回归");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("=== t_b2b_split: B2BUA 拆分模块单元与回归测试 ===");
    test_hooks();
    test_ctrl_pure_helpers();
    test_ha_diag_ctrl_xfer();
    test_originate_guards();
    puts("=== ALL t_b2b_split TESTS PASSED ===");
    return 0;
}
