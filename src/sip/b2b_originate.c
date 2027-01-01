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
#include "nsbc_common.h"
#include "reactor.h"
#include "sip_profile.h"
#include "sip_txn.h"
#include "uDS_client.h"
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

/* 防御性 extern 声明（b2bua.h 同步新增同签名声明，重复 extern 合法） */
extern void b2b_call_ref(b2b_call_t *c);

/* originate 超时与轮询默认常量（P2-8 集中管理，可通过 b2b.* 配置覆盖） */
#define B2B_ORIG_DEFAULT_TIMEOUT_MS      60000   /* bridge A 腿等 answer 默认超时 */
#define B2B_ORIG_RELAY_WAIT_DEFAULT_MS   2000    /* originate 后置媒体动作等 relay 默认毫秒 */
#define B2B_ORIG_RELAY_POLL_US           50000UL /* originate 等 relay 轮询间隔（微秒） */

/* ==================================================================
 * bridge 顺序外呼事件驱动协调器（bridge supervisor，P0-1）
 *
 * 原实现发完 A 腿 INVITE 后在 b2b_originate 里 while + usleep 忙等 A 腿
 * answer（最长 60s），既会冻死调用线程（reactor 上调用直接死锁超时），
 * 又全程裸指针引用 c 存在对端挂机/失败触发 call_destroy 后的 UAF。
 *
 * 现在：b2b_originate 发出 A 腿 INVITE 并 arm noanswer timer 成功后立即
 * 挂 bridge_wait_item（持有 1 个 b2b_call_ref）到协调链表并返回 NSBC_OK。
 * supervisor 是唯一 free(item) / 释放 item 引用（b2b_call_put）的线程；
 * 发现 A 腿接通后经 reactor_call 投递 bw_start_b_task 到 SIP 主 reactor
 * 串行执行 B 腿构造 + INVITE；A 腿失败/提前挂断/超时则销毁呼叫并释放协调项。
 * ==================================================================*/
typedef struct bridge_wait_item {
    struct bridge_wait_item *next;
    b2b_call_t *c;              /* 持有 1 个 call_ref（b2b_call_ref），只有 supervisor 线程释放 */
    b2b_core_t *co;
    char bridge_url[512];
    nsbc_sa_t bridge_dst;
    b2b_resolve_meta_t bridge_meta;
    int timeout_ms;
    uint64_t deadline_ms;       /* nsbc_now_ms() + timeout_ms，创建时算好 */
    uint64_t start_ms;
    uint64_t not_before_ms;     /* reactor 投递失败重挂重试的最早时间（退避防空转） */
    int b_start_retry;          /* B 腿启动任务投递 reactor 失败已重试次数 */
    char caller[128];           /* 深拷贝主叫号（orig_caller_id 或 from_user） */
    char cname[128];            /* 深拷贝显示名（orig_caller_id_name，可空串） */
} bridge_wait_item_t;

struct bw_step_arg {
    bridge_wait_item_t *it;
    int step_rc;
    int ran;
};

static pthread_mutex_t g_bw_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_bw_stop_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_bw_cond = PTHREAD_COND_INITIALIZER;
static bridge_wait_item_t *g_bw_head = NULL;
static pthread_t g_bw_th;
static int g_bw_started = 0;
static int g_bw_stop = 0;
static b2b_core_t *g_bw_co = NULL;

/* pthread_cond_timedwait 使用 CLOCK_REALTIME 绝对时间；nsbc_now_ms 为单调时钟，
 * 两者不混用，等待超时时以当前 realtime + 相对毫秒构造 abstime。 */
static void bw_timespec_after_ms(struct timespec *ts, long ms)
{
    clock_gettime(CLOCK_REALTIME, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec += 1;
        ts->tv_nsec -= 1000000000L;
    }
}

/* bridge supervisor 拆线清理：先按腿当前状态发 BYE/CANCEL（报文同步送入发送通道），
 * 再销毁本地呼叫释放资源。避免裸 call_destroy 不发信令造成对端鬼话单/空号；
 * 仅对 UAC 腿发 BYE/CANCEL，不对 UAC leg0 调 respond_a。 */
static void bw_teardown_call(b2b_call_t *c)
{
    if (!c) return;
    call_lock(c);
    if (c->dead) {
        call_unlock(c);
        return;
    }
    for (int i = 0; i < 2; ++i) {
        b2b_leg_t *l = &c->leg[i];
        if (l->state == LEG_CONFIRMED)
            b2b__send_bye_leg(c, i);
        else if ((l->state == LEG_CALLING || l->state == LEG_EARLY) &&
                 (l->inv_txn || (l->reinv && l->out_txn)))
            b2b__send_cancel_req(c, i);
    }
    call_unlock(c);
    b2b__call_destroy(c);
}

/* 原子取出事务槽并 detach + 释放槽位引用（force_terminate 不调 TU，无自死锁） */
static void bw_detach_txn_slot(sip_txn_t **slot)
{
    sip_txn_t *old = __atomic_exchange_n(slot, NULL, __ATOMIC_ACQ_REL);
    if (!old) return;
    txn_set_ud(old, NULL);
    txn_force_terminate(old);
    txn_unref(old);
}

/* 在 SIP 主 reactor 线程执行（reactor_call 同步投递）：
 * 构造 B 腿字段、SDP 接线、arm noanswer timer、发送 B 腿 INVITE。 */
static int bw_start_b_task(void *arg)
{
    struct bw_step_arg *t = (struct bw_step_arg *)arg;
    bridge_wait_item_t *it = t->it;
    b2b_call_t *c = it->c;
    b2b_core_t *co = it->co;
    b2b_leg_t *a = &c->leg[0];
    b2b_leg_t *b = &c->leg[1];

    t->ran = 1;
    t->step_rc = NSBC_ERR;

    call_lock(c);
    if (c->dead || a->state != LEG_CONFIRMED) {
        int already_dead = c->dead;
        call_unlock(c);
        t->step_rc = NSBC_NOENT;
        if (!already_dead)
            bw_teardown_call(c);
        return NSBC_OK;
    }

    /* ---- B 腿（bridge_url）—— 复用 A 腿 From 头 ---- */
    b->state = LEG_CALLING;

    /* ★ 优先用 bridge_resolve_meta（cmd_originate 已解析过），否则从 A 腿抄 */
    if (it->bridge_meta.proto != 0) {
        b->proto = it->bridge_meta.proto;
        b->reliable = it->bridge_meta.reliable;
        b->nat_detected = it->bridge_meta.nat_detected;
        if (it->bridge_meta.ext_rtp_ip[0])
            snprintf(b->ext_rtp_ip, sizeof(b->ext_rtp_ip), "%s",
                     it->bridge_meta.ext_rtp_ip);
        if (it->bridge_meta.service_route[0])
            snprintf(b->service_route, sizeof(b->service_route), "%s",
                     it->bridge_meta.service_route);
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

    b->dst = it->bridge_dst;
    if (nsbc_sa_port(&b->dst) == 0)
        nsbc_sa_set_port(&b->dst, 5060);
    nsbc_rand_token(b->loc_tag, sizeof(b->loc_tag), 16);
    /* B 腿 From 头复用 A 腿（相同主叫号/显示名，新 tag） */
    if (it->cname[0]) {
        snprintf(b->from, sizeof(b->from), "\"%s\" <sip:%s@%s>;tag=%s",
                 it->cname, it->caller, co->cfg.local_host, b->loc_tag);
    } else {
        snprintf(b->from, sizeof(b->from), "\"%s\" <sip:%s@%s>;tag=%s",
                 it->caller, it->caller, co->cfg.local_host, b->loc_tag);
    }
    snprintf(b->to, sizeof(b->to), "%s", it->bridge_url);
    snprintf(b->ruri, sizeof(b->ruri), "%s", it->bridge_url);
    snprintf(b->target, sizeof(b->target), "%s", it->bridge_url);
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
    call_unlock(c);

    /* 以下 I/O / 时间轮操作在锁外执行（与原代码一致不持 call_lock） */
    if (__atomic_load_n(&c->dead, __ATOMIC_ACQUIRE)) {
        t->step_rc = NSBC_NOENT;
        return NSBC_OK;
    }

    /* B 腿重新 arm timer（bridge 模式下第二次外呼，用 timeout_ms 覆盖） */
    if (b2b__arm_noanswer_timer(c) != NSBC_OK) {
        bw_teardown_call(c); /* 拆除已接通的 A 腿（发 BYE）再销毁，防鬼话单 */
        t->step_rc = NSBC_ERR;
        return NSBC_OK;
    }
    b2b__leg_txn_store(&b->inv_txn, b2b__send_invite_b(c, 1, b->offer, b->offer_len, 0, NULL));
    if (!b->inv_txn) {
        llog(LOG_WARN, "b2b", "bridge B leg INVITE send failed");
        bw_teardown_call(c);
        t->step_rc = NSBC_ERR;
        return NSBC_OK;
    }
    if (__atomic_load_n(&c->dead, __ATOMIC_ACQUIRE)) {
        /* 发送期间并发 call_destroy 已跑过：CANCEL 刚发出的 B INVITE 并立即 detach，
         * 防止遗留 ud=c 的游离事务/幽灵 B 腿（call_destroy 已完成不再重复拆）。 */
        b2b__send_cancel_req(c, 1);
        bw_detach_txn_slot(&b->inv_txn);
        t->step_rc = NSBC_NOENT;
        return NSBC_OK;
    }

    llog(LOG_INFO, "b2b", "bridge B leg INVITE sent callid=%s", b->callid);
    t->step_rc = NSBC_OK;
    return NSBC_OK;
}

/* supervisor 处理单个已摘链节点（节点已从 g_bw_head 摘下，只有本线程持有，
 * 函数结束时统一释放 item 及其持有的 call_ref） */
static void bridge_wait_process_one(bridge_wait_item_t *it)
{
    b2b_call_t *c = it->c;
    b2b_core_t *co = it->co;
    int dead;
    leg_state_t a_state;

    call_lock(c);
    dead = c->dead;
    a_state = c->leg[0].state;
    call_unlock(c);

    if (co->stopping || dead ||
        a_state == LEG_TERMINATED || a_state == LEG_TERMINATING) {
        if (!dead) {
            llog(LOG_INFO, "b2b",
                 "bridge A leg ended before B start state=%d stopping=%d callid=%s",
                 (int)a_state, co->stopping ? 1 : 0, c->leg[0].callid);
            bw_teardown_call(c);
        }
        b2b_call_put(c);
        free(it);
        return;
    }

    if (a_state == LEG_CONFIRMED) {
        struct bw_step_arg ta;
        nsbc_ctx_t *ctx = nsbc_get_ctx();
        reactor_t *re = (ctx && ctx->re) ? (reactor_t *)ctx->re : NULL;

        memset(&ta, 0, sizeof(ta));
        ta.it = it;
        ta.step_rc = NSBC_ERR;

        /* B 腿状态变更/发 INVITE 统一在 SIP 主 reactor 线程串行执行 */
        if (re && !co->stopping && !reactor_stopping(re))
            (void)reactor_call(re, bw_start_b_task, &ta);

        if (!ta.ran) {
            /* reactor 队列满/未启动（NSBC_NOSPC/AGAIN）：严禁在 supervisor 线程内联跑
             * 腿构造与发 INVITE（违背 reactor 串行约定），退避 50ms 后重新入链重试。 */
            if (!co->stopping && re && !reactor_stopping(re) &&
                it->b_start_retry < 100) {
                it->b_start_retry++;
                it->not_before_ms = nsbc_now_ms() + 50;
                pthread_mutex_lock(&g_bw_lock);
                if (g_bw_stop || co->stopping) {
                    pthread_mutex_unlock(&g_bw_lock);
                    bw_teardown_call(c);
                    b2b_call_put(c);
                    free(it);
                    return;
                }
                it->next = g_bw_head;
                g_bw_head = it;
                pthread_mutex_unlock(&g_bw_lock);
                return;   /* it 及其 call_ref 仍归协调链表所有 */
            }
            llog(LOG_WARN, "b2b",
                 "bridge B leg start aborted (reactor unavailable/stopping) callid=%s",
                 c->leg[0].callid);
            bw_teardown_call(c);
            b2b_call_put(c);
            free(it);
            return;
        }

        if (ta.step_rc == NSBC_OK) {
            llog(LOG_INFO, "b2b", "bridge A leg answered in %llums, callid=%s",
                 (unsigned long long)(nsbc_now_ms() - it->start_ms),
                 c->leg[0].callid);
        } else if (ta.step_rc != NSBC_NOENT) {
            llog(LOG_WARN, "b2b", "bridge B leg start failed rc=%d callid=%s",
                 ta.step_rc, c->leg[0].callid);
        }

        b2b_call_put(c);
        free(it);
        return;
    }

    /* 其余状态（LEG_CALLING / LEG_EARLY / LEG_IDLE）：A 腿还在响铃，检查超时 */
    if (nsbc_now_ms() >= it->deadline_ms) {
        llog(LOG_WARN, "b2b", "bridge A leg timeout waited=%llums state=%d callid=%s",
             (unsigned long long)(nsbc_now_ms() - it->start_ms),
             (int)a_state, c->leg[0].callid);
        /* 先对仍在振铃的 A 腿发 CANCEL 再销毁本地状态，避免对端后续接成空号 */
        bw_teardown_call(c);
        b2b_call_put(c);
        free(it);
        return;
    }

    /* 摘链后状态尚未推进（极端竞态）：挂回链表头部继续等待 */
    pthread_mutex_lock(&g_bw_lock);
    if (g_bw_stop) {
        pthread_mutex_unlock(&g_bw_lock);
        b2b_call_put(c);
        free(it);
        return;
    }
    it->next = g_bw_head;
    g_bw_head = it;
    pthread_mutex_unlock(&g_bw_lock);
}

static void *bridge_supervisor_main(void *arg)
{
    (void)arg;

    for (;;) {
        bridge_wait_item_t *picked = NULL;

        pthread_mutex_lock(&g_bw_lock);
        if (g_bw_stop) {
            bridge_wait_item_t *head = g_bw_head;
            g_bw_head = NULL;
            g_bw_started = 0;
            g_bw_co = NULL;
            pthread_cond_broadcast(&g_bw_cond);
            pthread_mutex_unlock(&g_bw_lock);

            while (head) {
                bridge_wait_item_t *nx = head->next;
                /* 先正常拆线（BYE/CANCEL + 清理定时器/哈希），再释放 item 引用，
                 * 避免 b2b_core_destroy 随后销毁 slab 时留下已 arm 定时器/哈希节点 */
                bw_teardown_call(head->c);
                b2b_call_put(head->c);
                free(head);
                head = nx;
            }
            return NULL;
        }

        /* 只挑满足「终态 / 已确认 / 超时 / 停机」条件的节点摘下处理；
         * 未满足条件的普通节点留在原链表不动，避免空转。
         * 此处只读 int 状态做粗筛（item->c 由 item 的 call_ref 保底存活），
         * 摘下解锁后 bridge_wait_process_one 会持 call_lock 重新确认。 */
        uint64_t now = nsbc_now_ms();
        for (bridge_wait_item_t **pp = &g_bw_head; *pp; pp = &(*pp)->next) {
            bridge_wait_item_t *it = *pp;
            if (it->not_before_ms && now < it->not_before_ms)
                continue;
            leg_state_t st = __atomic_load_n(&it->c->leg[0].state, __ATOMIC_ACQUIRE);
            int dead = __atomic_load_n(&it->c->dead, __ATOMIC_ACQUIRE);
            if (it->co->stopping || dead ||
                st == LEG_CONFIRMED || st == LEG_TERMINATED ||
                st == LEG_TERMINATING || now >= it->deadline_ms) {
                *pp = it->next;
                it->next = NULL;
                picked = it;
                break;
            }
        }

        if (!picked) {
            struct timespec abstime;
            /* 有在途协调项时每 20ms 轮询一次状态，空闲时 200ms 兜底检测停机 */
            bw_timespec_after_ms(&abstime, g_bw_head ? 20 : 200);
            (void)pthread_cond_timedwait(&g_bw_cond, &g_bw_lock, &abstime);
        }
        pthread_mutex_unlock(&g_bw_lock);

        if (picked)
            bridge_wait_process_one(picked);
    }
}

static int bridge_supervisor_ensure_started(b2b_core_t *co)
{
    int rc;

    pthread_mutex_lock(&g_bw_lock);
    if (g_bw_started) {
        if (g_bw_stop) {
            pthread_mutex_unlock(&g_bw_lock);
            return NSBC_SHUTDOWN;
        }
        if (g_bw_co != co)
            g_bw_co = co;   /* 单例复用；每个协调项自带 it->co */
        pthread_mutex_unlock(&g_bw_lock);
        return NSBC_OK;
    }

    g_bw_co = co;
    g_bw_stop = 0;
    rc = pthread_create(&g_bw_th, NULL, bridge_supervisor_main, NULL);
    if (rc != 0) {
        g_bw_co = NULL;
        memset(&g_bw_th, 0, sizeof(g_bw_th));
        pthread_mutex_unlock(&g_bw_lock);
        llog(LOG_WARN, "b2b", "bridge supervisor pthread_create failed rc=%d", rc);
        return NSBC_ERR;
    }
    g_bw_started = 1;
    pthread_mutex_unlock(&g_bw_lock);
    return NSBC_OK;
}

/* 停机入口（供 b2b_core_destroy 调用，必须先于 b2b slab 销毁执行）：
 * 置 g_bw_stop 并 broadcast 唤醒 supervisor，join 等待其清空链表并释放所有
 * call_ref 后返回。g_bw_stop_lock 串行化并发/重复调用，保证幂等不重复 join。 */
void b2b__originate_supervisor_stop(void)
{
    pthread_t th;
    int need_join = 0;

    pthread_mutex_lock(&g_bw_stop_lock);
    pthread_mutex_lock(&g_bw_lock);
    if (g_bw_started) {
        g_bw_stop = 1;
        th = g_bw_th;
        need_join = 1;
        pthread_cond_broadcast(&g_bw_cond);
    }
    pthread_mutex_unlock(&g_bw_lock);

    if (need_join)
        pthread_join(th, NULL);

    pthread_mutex_lock(&g_bw_lock);
    if (!g_bw_started)
        memset(&g_bw_th, 0, sizeof(g_bw_th));
    pthread_mutex_unlock(&g_bw_lock);
    pthread_mutex_unlock(&g_bw_stop_lock);
}

/* ==================================================================
 * originate 后置 app —— 事件驱动执行（TimerThread 非阻塞分步调度）
 *
 * B 腿 200 OK 在 b2bua.c cli_tu 挂 post_app_node，到期回调不在时间轮上睡眠：
 * relay 未就绪时改为每 50ms 重挂一次性定时器重试，彻底消除 TimerThread 上
 * 最长 2s 的 usleep 冻结全局事务时间轮（SIP 重传/Timer B/F 停摆）。
 *
 * 生命周期：入口用 tbl_find_ref 按 callid 取真实存活引用（不裸用入参指针）；
 * 任务持有 b2b_call_ref 直到动作完成或呼叫已 dead，呼叫中途销毁不会归还 slab。
 * b2b_hold_call / b2b_terminate 自身加锁，调用时不能持 call_lock。
 * ==================================================================*/
typedef struct post_app_task {
    tw_node_t node;
    b2b_call_t *c;          /* 持有 1 个 call ref，任务终结时释放 */
    int app;
    int allow_rearm;        /* 1=时间轮任务可重挂续试；0=同步单次执行不重挂 */
    long waited_ms;
    long wait_ms;
} post_app_task_t;

static void post_app_step_cb(uint64_t now_ms, void *arg);

/* 执行一步后置动作；返回 1=任务结束（调用方释放任务与 ref），0=已重挂定时器续试 */
static int post_app_step_run(post_app_task_t *pa, uint64_t now_ms)
{
    b2b_call_t *c = pa->c;
    b2b_core_t *co = c->core;
    b2b_leg_t *b = &c->leg[1];
    int app = pa->app;
    char room[sizeof(c->post_conf_room)];
    char ext[sizeof(c->post_conf_ext)];
    char backend[sizeof(c->post_ai_backend)];
    char to_uri[sizeof(c->post_to_uri)];
    char callid[DLG_CALLID_MAX];
    char ans[B2B_SDP_MAX];
    size_t ans_len = 0;
    ans[0] = '\0';
    int role;

    call_lock(c);
    if (c->dead) {
        call_unlock(c);
        return 1;
    }
    snprintf(room, sizeof(room), "%s", c->post_conf_room);
    snprintf(ext, sizeof(ext), "%s", c->post_conf_ext);
    snprintf(backend, sizeof(backend), "%s", c->post_ai_backend);
    snprintf(to_uri, sizeof(to_uri), "%s", c->post_to_uri);
    snprintf(callid, sizeof(callid), "%s", c->leg[1].callid);
    role = c->post_conf_role;
    if (app == B2B_APP_CONFERENCE) {
        ans_len = (b->answer_len <= sizeof(ans)) ? b->answer_len : 0;
        if (ans_len) memcpy(ans, b->answer, ans_len);
    }
    call_unlock(c);

    if (app == B2B_APP_PARK) {
        int hrc = b2b_hold_call(c, -1, 1, NULL, 0);
        llog(LOG_INFO, "b2b", "originate &park applied rc=%d callid=%s",
             hrc, callid);
    } else if (app == B2B_APP_HANGUP) {
        llog(LOG_INFO, "b2b", "originate &hangup terminating callid=%s", callid);
        b2b_terminate(c, 0);
    } else if (app == B2B_APP_CONFERENCE) {
        /* 外呼入会：relay 未就绪则按 50ms 步进重挂时间轮，绝不睡眠阻塞 TimerThread */
        nsbc_ctx_t *ctx = nsbc_get_ctx();
        bridge_mgr_t *m = (ctx && ctx->bridge)
                          ? (bridge_mgr_t *)ctx->bridge : NULL;
        rtp_relay_t *relay = NULL;
        nsbc_sa_t peer_unused[2];
        char err[128] = "";
        int lrc = m ? bridge_lookup_relay(m, c, &relay, peer_unused) : NSBC_NOENT;
        int arc = NSBC_ERR;

        if (m && (lrc != NSBC_OK || !relay) &&
            pa->allow_rearm && !co->stopping && pa->waited_ms < pa->wait_ms) {
            pa->waited_ms += 50;
            if (tw_add(co->cfg.tw, &pa->node, now_ms + 50,
                       post_app_step_cb, pa) == NSBC_OK)
                return 0;   /* pa 与 call ref 移交下一次时间轮回调 */
        }
        if (!m || lrc != NSBC_OK || !relay) {
            snprintf(err, sizeof(err), "relay not ready");
        } else if (!room[0]) {
            snprintf(err, sizeof(err), "conf_room missing");
        } else {
            arc = conf_engine_attach(m, c, NULL, room,
                                     ext[0] ? ext : NULL,
                                     NULL,
                                     ans, ans_len, 1,
                                     err, sizeof(err));
            if (arc == NSBC_OK && role)
                (void)conf_room_set_moderator(conf_global(), NULL, room, c);
        }
        if (arc != NSBC_OK) {
            char extra[256];
            snprintf(extra, sizeof(extra),
                     "\"ok\":false,\"cause\":\"%s\"",
                     err[0] ? err : "attach-failed");
            conf_event_emit("CONF_DIAL_RESULT", NULL, room, to_uri, extra);
            llog(LOG_WARN, "b2b",
                 "originate &conference attach failed: %s callid=%s",
                 err, callid);
            b2b_terminate(c, 0);
            return 1;
        }
        {
            char extra[192];
            snprintf(extra, sizeof(extra),
                     "\"ok\":true,\"role\":\"%s\"",
                     role ? "moderator" : "guest");
            conf_event_emit("CONF_DIAL_RESULT", NULL, room, to_uri, extra);
        }
        llog(LOG_INFO, "b2b",
             "originate &conference attached room=%s ext=%s callid=%s",
             room, ext[0] ? ext : "-", callid);
    } else if (app == B2B_APP_AI) {
        /* 外呼转 AI：失败挂断，避免被叫听到死寂 */
        int arc = ai_attach_call(c, backend[0] ? backend : NULL);
        if (arc != NSBC_OK) {
            llog(LOG_WARN, "b2b",
                 "originate &ai attach failed rc=%d (mod_ai_dialog 未加载?) callid=%s",
                 arc, callid);
            b2b_terminate(c, 0);
            return 1;
        }
        llog(LOG_INFO, "b2b", "originate &ai applied backend='%s' callid=%s",
             backend, callid);
    } else { /* B2B_APP_ECHO */
        nsbc_ctx_t *ctx = nsbc_get_ctx();
        if (ctx && ctx->bridge) {
            bridge_mgr_t *m = (bridge_mgr_t *)ctx->bridge;
            rtp_relay_t *relay = NULL;
            nsbc_sa_t peer_unused[2];
            /* relay 未就绪按 50ms 步进重挂时间轮（b2b.relay_wait_ms 预算内） */
            int lrc = bridge_lookup_relay(m, c, &relay, peer_unused);
            if ((lrc != NSBC_OK || !relay) &&
                pa->allow_rearm && !co->stopping && pa->waited_ms < pa->wait_ms) {
                pa->waited_ms += 50;
                if (tw_add(co->cfg.tw, &pa->node, now_ms + 50,
                           post_app_step_cb, pa) == NSBC_OK)
                    return 0;
            }
            if (lrc == NSBC_OK && relay) {
                rtp_relay_set_echo(relay, 1);
                llog(LOG_INFO, "b2b",
                     "originate &echo loopback ON callid=%s", callid);
            } else {
                llog(LOG_WARN, "b2b",
                     "originate &echo bridge_lookup_relay failed rc=%d "
                     "(relay not yet built or bypass mode), callid=%s",
                     lrc, callid);
            }
        } else {
            llog(LOG_WARN, "b2b",
                 "originate &echo no bridge_mgr (media bridge not loaded) callid=%s",
                 callid);
        }
        /* echo 模式：保持呼叫在线，不 park/hangup */
    }
    return 1;
}

static void post_app_step_cb(uint64_t now_ms, void *arg)
{
    post_app_task_t *pa = (post_app_task_t *)arg;
    if (!pa) return;
    if (post_app_step_run(pa, now_ms)) {
        b2b_call_put(pa->c);
        free(pa);
    }
}

/* 同步入口兼容（不在 tw 回调内使用）：非阻塞单次执行，不做 relay 轮询等待 */
void b2b__originate_post_app(b2b_call_t *c)
{
    if (!c)
        return;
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

    post_app_task_t pa;
    memset(&pa, 0, sizeof(pa));
    tw_node_init(&pa.node);
    pa.c = c;               /* 同步调用栈内借用，不增减 ref */
    pa.app = app;
    pa.allow_rearm = 0;
    pa.wait_ms = B2B_ORIG_RELAY_WAIT_DEFAULT_MS;
    (void)post_app_step_run(&pa, nsbc_now_ms());
}

void b2b__originate_post_app_cb(uint64_t now_ms, void *arg)
{
    b2b_call_t *hint = (b2b_call_t *)arg;
    if (!hint) return;

    /* post_app_node 由 b2bua.c 以裸 c 入轮且 call_destroy 只做 tw_del（无 call_ref）：
     * 节点一旦被 TimerThread 摘轮，tw_del 无法拦截回调。slab 内存运行期不 unmap，
     * 这里只定长拷出 callid/core 作键，再用 tbl_find_ref 在 shard 锁内找到存活 call
     * 并取得真实引用，杜绝直接对可能已释放/复用的 c 加锁或读写。 */
    b2b_core_t *co = hint->core;
    char cid1[DLG_CALLID_MAX], cid0[DLG_CALLID_MAX];
    memcpy(cid1, hint->leg[1].callid, sizeof(cid1));
    memcpy(cid0, hint->leg[0].callid, sizeof(cid0));
    cid1[sizeof(cid1) - 1] = '\0';
    cid0[sizeof(cid0) - 1] = '\0';
    size_t cid1_len = strnlen(cid1, sizeof(cid1));
    size_t cid0_len = strnlen(cid0, sizeof(cid0));
    if (!co || (cid1_len == 0 && cid0_len == 0))
        return;

    b2b_call_t *c = NULL;
    if (cid1_len > 0)
        c = b2b__tbl_find_ref(co, cid1, cid1_len, NULL);
    if (!c && cid0_len > 0)
        c = b2b__tbl_find_ref(co, cid0, cid0_len, NULL);
    if (!c || !co->cfg.tw) {
        if (c) b2b_call_put(c);
        return;
    }

    nsbc_ctx_t *ctx = nsbc_get_ctx();
    long wait_ms = B2B_ORIG_RELAY_WAIT_DEFAULT_MS;
    if (ctx)
        cfg_get_int(ctx->cfg, "b2b.relay_wait_ms", &wait_ms, NULL);
    if (wait_ms < 100)
        wait_ms = B2B_ORIG_RELAY_WAIT_DEFAULT_MS;

    call_lock(c);
    if (c->dead || c->post_app == B2B_APP_NONE) {
        call_unlock(c);
        b2b_call_put(c);
        return;
    }
    int app = c->post_app;
    c->post_app = B2B_APP_NONE;   /* 只消费一次，防止并发/重入重复执行 */
    call_unlock(c);

    post_app_task_t *pa = (post_app_task_t *)calloc(1, sizeof(*pa));
    if (!pa) {
        b2b_call_put(c);
        return;
    }
    tw_node_init(&pa->node);
    pa->c = c;   /* 接管 tbl_find_ref 的引用，任务结束时 b2b_call_put */
    pa->app = app;
    pa->allow_rearm = 1;
    pa->wait_ms = wait_ms;

    /* 立即做第一次非阻塞尝试（未就绪则由 post_app_step_cb 重挂 50ms 后续跑） */
    post_app_step_cb(now_ms, pa);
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
            /* B INVITE 已发出但 ring 定时器挂轮失败：先 CANCEL B 再销毁，防空号 */
            bw_teardown_call(c);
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
         * 到期由 b2b__originate_post_app_cb 非阻塞分步执行 park/hangup/echo/
         * conference/ai（不在时间轮回调内睡眠）。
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
    /* ★ P0-1 事件驱动改造：A 腿 INVITE 发出后立即返回 NSBC_OK（立即回客户端
     * A 腿 Call-ID），后续 B 腿 INVITE + SDP 接线交给后台 bridge supervisor，
     * 由 A 腿状态事件驱动（接通/失败/超时），绝不在本线程等待 answer。 */
    llog(LOG_INFO, "b2b", "originate bridge mode: dest=%s bridge=%s",
         o->to_uri, o->bridge_url);

    b2b_leg_t *a = &c->leg[0];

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

    /* ★ BUGFIX（bridge 模式媒体不通）：
     * P0-1 事件驱动改造时，bridge 分支只保留了"A 腿发 INVITE + 挂 supervisor"，
     * 丢掉了单腿模式里那套「生成 SDP offer → offer_hook 链 → NAT rewrite」。
     * 后果：
     *   1) A 腿 INVITE 不带 SDP，对端自己产生 offer，NSBC 从未分配 relay 端口；
     *   2) bridge_offer_hook 从未执行 → media bridge 没建 entry、没起 rtp_relay；
     *   3) 后续 bridge_confirm 里 entry_find() 返回 NULL → 直接 NSBC_NOENT 退出，
     *      于是没有 BRIDGE_B_SDP / relay_start / relay_arm，媒体彻底不通。
     * 日志特征：`BRIDGE_CONFIRM` 之后紧跟 `bridge_release_call: ... NOT FOUND in shard`。
     *
     * 修复：与单腿模式对称，先构造最小 offer（PCMU/PCMA + telephone-event），
     * 再走 offer_hook 链（bridge_offer_hook 会创建 relay 并把 c=/m= 改写成
     * relay 实际地址+端口），最后做 NAT rewrite 并回存 leg[0].offer，
     * 供 bridge_confirm 读取（bridge 模式 offer 在 leg[0]）。 */
    if (a->offer_len == 0) {
        char auto_offer[B2B_SDP_MAX];
        int an = snprintf(auto_offer, sizeof(auto_offer),
                 "v=0\r\n"
                 "o=- 0 0 IN IP4 0.0.0.0\r\n"
                 "s=-\r\n"
                 "c=IN IP4 0.0.0.0\r\n"
                 "t=0 0\r\n"
                 "m=audio 1 RTP/AVP 0 8 101\r\n"
                 "a=rtpmap:0 PCMU/8000\r\n"
                 "a=rtpmap:8 PCMA/8000\r\n"
                 "a=rtpmap:101 telephone-event/8000\r\n"
                 "a=fmtp:101 0-16\r\n"
                 "a=sendrecv\r\n");
        if (an > 0 && (size_t)an < sizeof(auto_offer)) {
            size_t auto_len = (size_t)an;
            const char *out_sdp = auto_offer;
            size_t out_sdp_len = auto_len;
            char rewritten[B2B_SDP_MAX];
            rewritten[0] = '\0';

            /* offer_hook 多槽链（bridge_offer_hook 在此创建 relay）
             * 锁只保护回调数组快照，快照后释放再调用（与单腿模式同一防死锁约定）。 */
            if (b2b__sdp_hook_count(B2B_SDP_OFFER) > 0) {
                b2b_sdp_hook_slot_t hsnap[B2B_SDP_HOOK_MAX];
                int hn = b2b__sdp_hooks_snapshot(B2B_SDP_OFFER, hsnap,
                                                 B2B_SDP_HOOK_MAX);
                for (int i = 0; i < hn; ++i) {
                    char buf[B2B_SDP_MAX];
                    buf[0] = '\0';
                    const char *in = rewritten[0] ? rewritten : out_sdp;
                    size_t inlen = rewritten[0] ? strlen(rewritten) : out_sdp_len;
                    int n = hsnap[i].fn(c, in, inlen, buf, sizeof(buf), hsnap[i].ud);
                    if (n >= 0) {
                        if ((size_t)n >= sizeof(rewritten))
                            n = (int)sizeof(rewritten) - 1;
                        memcpy(rewritten, buf, (size_t)n);
                        rewritten[n] = '\0';
                    }
                }
                if (rewritten[0]) {
                    out_sdp = rewritten;
                    out_sdp_len = strlen(rewritten);
                }
                llog(LOG_INFO, "b2b",
                     "bridge A leg offer_hook done out_len=%zu rewritten=%d",
                     out_sdp_len, rewritten[0] ? 1 : 0);
            } else {
                llog(LOG_WARN, "b2b",
                     "bridge A leg no offer_hook registered (media bridge not loaded?)");
            }

            /* NAT rewrite：relay SDP 里的 c= 改成对外 RTP IP（内网时通常不变） */
            const char *nat_rtp_ip =
                (a->ext_rtp_ip[0]) ? a->ext_rtp_ip
                : (c->prof && c->prof->external_rtp_ip[0]) ? c->prof->external_rtp_ip
                : (co->cfg.external_rtp_ip && co->cfg.external_rtp_ip[0]) ? co->cfg.external_rtp_ip
                : co->cfg.external_sip_ip;
            if (nat_rtp_ip && nat_rtp_ip[0] && out_sdp_len) {
                if (out_sdp != rewritten) {
                    memcpy(rewritten, out_sdp, out_sdp_len);
                    rewritten[out_sdp_len] = '\0';
                }
                out_sdp_len = b2b__nat_sdp_rewrite(rewritten, out_sdp_len,
                                                   sizeof(rewritten),
                                                   nat_rtp_ip, NULL);
                out_sdp = rewritten;
                llog(LOG_INFO, "b2b",
                     "bridge A leg NAT rewrite nat=[%s] out_len=%zu",
                     nat_rtp_ip, out_sdp_len);
            }

            if (out_sdp_len > 0 && out_sdp_len <= B2B_SDP_MAX) {
                memcpy(a->offer, out_sdp, out_sdp_len);
                a->offer_len = out_sdp_len;
                llog(LOG_INFO, "b2b", "bridge A leg offer built len=%zu",
                     a->offer_len);
            } else {
                a->offer_len = 0;
            }
        } else {
            llog(LOG_WARN, "b2b", "bridge A leg auto offer too long");
        }
    }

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
    /* ★ P0-1 事件驱动替代说明：上面原忙等循环与同步 B 腿构造已移除——忙等会冻死
     * 调用线程（SIP reactor 上调用时收不到 200 OK 直接死锁等超时），且等待期间
     * 裸指针 c/b 无 call_ref 存在对端挂机 UAF。现在 A 腿 INVITE 发送成功后立即
     * 创建 bridge_wait_item（持 b2b_call_ref）挂入 supervisor 链表并返回 NSBC_OK：
     *   - A 腿 LEG_CONFIRMED：supervisor 通过 reactor_call 在 SIP 主 reactor 执行
     *     bw_start_b_task（B 腿构造 + SDP 接线 + 二次 arm_noanswer_timer + INVITE）；
     *   - A 腿失败 / 被 CANCEL / BYE（TERMINATING/TERMINATED 或 dead）：supervisor
     *     调 b2b__call_destroy 释放呼叫与全局并发槽，不泄漏；
     *   - A 腿超过 timeout_ms（默认 B2B_ORIG_DEFAULT_TIMEOUT_MS）未接通：supervisor
     *     超时兜底调 b2b__call_destroy 清理；
     *   - 停机：b2b_core_destroy 调 b2b__originate_supervisor_stop() join 本线程，
     *     统一释放所有残留协调项的 call_ref。 */
    {
        bridge_wait_item_t *it = (bridge_wait_item_t *)calloc(1, sizeof(*it));
        if (!it) {
            llog(LOG_ERR, "b2b", "bridge wait item alloc failed callid=%s", a->callid);
            bw_teardown_call(c);
            return NSBC_NOSPC;
        }
        it->c = c;
        it->co = co;
        b2b_call_ref(c);   /* 引用由 supervisor 释放 */
        snprintf(it->bridge_url, sizeof(it->bridge_url), "%s",
                 o->bridge_url ? o->bridge_url : "");
        it->bridge_dst = o->bridge_dst;
        it->bridge_meta = o->bridge_resolve_meta;
        it->timeout_ms = (o->timeout_ms > 0) ? o->timeout_ms
                                             : B2B_ORIG_DEFAULT_TIMEOUT_MS;
        it->start_ms = nsbc_now_ms();
        it->deadline_ms = it->start_ms + (uint64_t)it->timeout_ms;
        snprintf(it->caller, sizeof(it->caller), "%s", caller ? caller : "");
        snprintf(it->cname, sizeof(it->cname), "%s", cname ? cname : "");

        if (bridge_supervisor_ensure_started(co) != NSBC_OK) {
            llog(LOG_WARN, "b2b", "bridge supervisor start failed callid=%s", a->callid);
            b2b_call_put(c);
            free(it);
            bw_teardown_call(c);
            return NSBC_ERR;
        }

        /* 入链前打印（入链后 it 的所有权归 supervisor，可能立即被摘走释放） */
        llog(LOG_INFO, "b2b",
             "bridge A leg INVITE dispatched (event-driven), callid=%s timeout_ms=%d",
             a->callid, it->timeout_ms);

        pthread_mutex_lock(&g_bw_lock);
        if (!g_bw_started || g_bw_stop || co->stopping) {
            pthread_mutex_unlock(&g_bw_lock);
            llog(LOG_WARN, "b2b",
                 "bridge supervisor not accepting items (stopping) callid=%s", a->callid);
            b2b_call_put(c);   /* 释放 it 刚持有的 ref（保留创建引用给 teardown 释放） */
            free(it);
            bw_teardown_call(c);
            return NSBC_ERR;
        }
        it->next = g_bw_head;
        g_bw_head = it;
        pthread_cond_signal(&g_bw_cond);
        pthread_mutex_unlock(&g_bw_lock);
    }

    /* CDR/ESL START：originate 是自建 call，没有入站 INVITE 的 START 入口，
     * 此前 start_ms 一直为 0 → 话单 duration 恒 0、ESL 收不到 CHANNEL_CREATE。
     * 两条腿号码（leg[0].to / leg[1].to）在此都已定好，补发一次。 */
    b2b_cdr_start(c);

    if (out)
        *out = c;
    return NSBC_OK;
}
