/* 实时计费 + CDR 采集接线（REQ-PBX-BILL-001 / REQ-PBX-CDR-001）
 *
 * P0：模块启动时接线 cdr_sink 到 ctx（emit 回调 + ud），让 emit 路径真的有地方进。
 * P1：persist_batch 优先写 DBAL，失败降级 spool.bin 文件；启动时 replay 把遗留
 *     spool push 进 ring 先落 DBAL。
 *
 * Phase 0：从 ctx->cdr_emit 硬编码桥接 → b2b_cdr_hook_add 多槽自注册
 * Phase 6：接 cdr_wal 降级链 — DBAL（stub）失败 → cdr_wal（带 CRC + 文件头 + replay truncate）→ spool.bin
 *
 * 降级链：DBAL dbal_cdr_batch → cdr_wal_append → spool 文件
 * 启动时 replay 顺序：wal（优先，因为比 spool 新且可校验）→ spool（兜底）
 * cdr_wal replay 完会 truncate 文件（已落库不再需要）*/

#include "rating.h"        /* billing_t / bill_create / bill_destroy — 费率引擎 */
#include "app_ctx.h"       /* struct nsbc_ctx 完整定义 — billing_init/fini 访问 ctx->data_dir/billing */
#include "b2bua.h"         /* Phase 0: b2b_cdr_hook_add / b2b_cdr_hook_rm */
#include "cdr.h"           /* cdr_sink_t / cdr_sink_* — billing.c 全部 cdr_sink 声明都在这里 */
#include "cdr_wal.h"       /* Phase 6: cdr_wal 兜底 */
#include "cdr_event.h"
#include "log.h"
#include <time.h>
#include <string.h>
#include "metric_reg.h"
#include "module.h"
#include "nsbc_atomic.h"
#include "uDS_client.h"    /* G1: uds_push — END settle 后推 billing_settle 给 Rust 侧 */
#include <cjson/cJSON.h>   /* G1: cJSON 构建 billing_settle payload */
#include "cfg.h"           /* Phase 2: cfg_get_bool / cfg_event_fn 热重载回调 */

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#ifdef __cplusplus
}
#endif

/* ---- 模块全局（billing.c 私有） ---- */
static cdr_sink_t   *g_sink   = NULL;  /* CDR sink（emit + flush 入口）*/
static billing_t    *g_billing = NULL; /* 费率/余额引擎（init 时创建；reload 后是悬挂指针，勿直接读！）*/
static nsbc_ctx_t   *g_ctx    = NULL;  /* 对 nsbc_ctx 的弱引用（RCU reload 后 ctx->billing 才是真相）*/
static cdr_wal_t    *g_wal    = NULL;  /* Phase 6: WAL 兜底（比 spool 强：有 CRC + 文件头 + replay truncate）*/

/* CDR hook 在途计数与卸载门闩：供 billing_fini 注销后等待已分发 hook 退出 */
static pthread_mutex_t  g_cb_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_cb_cv = PTHREAD_COND_INITIALIZER;
static int              g_cb_inflight;
static int              g_unloading;

/* 异步拆线工作队列：b2b_cdr_hook 在 b2bua.c 持 call_lock(c) 内同步调用（非递归互斥锁），
 * hook 内直接 b2b_terminate_callid → b2b_terminate → call_lock(c) 会同线程自死锁。
 * 这里只做内存入队 + signal（不碰 call_lock、不做阻塞 I/O），由独立后台线程脱离 hook 栈后拆线。 */
#define BILL_KILLQ_CAP 2048u
static char             g_killq[BILL_KILLQ_CAP][CDR_CALLID_MAX];
static uint32_t         g_killq_head;
static uint32_t         g_killq_tail;
static pthread_mutex_t  g_kill_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_kill_cv = PTHREAD_COND_INITIALIZER;
static pthread_t        g_kill_thr;
static int              g_kill_started;
static int              g_kill_run;
static b2b_core_t      *g_kill_co;

static void billing_cb_leave(void)
{
    pthread_mutex_lock(&g_cb_mu);
    if (g_cb_inflight > 0) --g_cb_inflight;
    if (g_cb_inflight == 0) pthread_cond_signal(&g_cb_cv);
    pthread_mutex_unlock(&g_cb_mu);
}

static void *billing_kill_worker(void *arg)
{
    b2b_core_t *co = (b2b_core_t *)arg;
    for (;;) {
        char cid[CDR_CALLID_MAX];
        pthread_mutex_lock(&g_kill_mu);
        while (g_killq_head == g_killq_tail && g_kill_run)
            pthread_cond_wait(&g_kill_cv, &g_kill_mu);
        if (g_killq_head == g_killq_tail && !g_kill_run) {
            pthread_mutex_unlock(&g_kill_mu);
            break;
        }
        memcpy(cid, g_killq[g_killq_head], sizeof(cid));
        cid[CDR_CALLID_MAX - 1] = '\0';
        g_killq_head = (g_killq_head + 1u) % BILL_KILLQ_CAP;
        pthread_mutex_unlock(&g_kill_mu);

        if (co && cid[0]) {
            int krc = b2b_terminate_callid(co, cid, strlen(cid), 41);
            if (krc == NSBC_OK)
                log_info("billing", "async kill ok callid=%s", cid);
            else if (krc != NSBC_NOENT)
                log_warn("billing", "async terminate callid=%s rc=%d", cid, krc);
        }
    }
    return NULL;
}

static void billing_kill_worker_start(b2b_core_t *co)
{
    pthread_mutex_lock(&g_kill_mu);
    g_killq_head = g_killq_tail = 0;
    g_kill_co = co;
    g_kill_run = 1;
    g_kill_started = 0;
    if (pthread_create(&g_kill_thr, NULL, billing_kill_worker, (void *)co) == 0)
        g_kill_started = 1;
    else
        g_kill_run = 0;
    pthread_mutex_unlock(&g_kill_mu);
    if (!g_kill_started)
        log_err("billing", "failed to create billing kill worker thread");
}

static void billing_kill_worker_stop(void)
{
    int started;
    pthread_mutex_lock(&g_kill_mu);
    g_kill_run = 0;
    started = g_kill_started;
    pthread_cond_signal(&g_kill_cv);
    pthread_mutex_unlock(&g_kill_mu);
    if (started)
        pthread_join(g_kill_thr, NULL);
    pthread_mutex_lock(&g_kill_mu);
    g_kill_started = 0;
    pthread_mutex_unlock(&g_kill_mu);
}

static void billing_kill_enqueue(const char *call_id)
{
    if (!call_id || !call_id[0]) return;
    pthread_mutex_lock(&g_kill_mu);
    if (!g_kill_run || !g_kill_co) {
        pthread_mutex_unlock(&g_kill_mu);
        return;
    }
    /* 队列内去重：避免同一 call_id 重复堆积 */
    for (uint32_t idx = g_killq_head; idx != g_killq_tail;
         idx = (idx + 1u) % BILL_KILLQ_CAP) {
        if (strcmp(g_killq[idx], call_id) == 0) {
            pthread_mutex_unlock(&g_kill_mu);
            return;
        }
    }
    uint32_t next = (g_killq_tail + 1u) % BILL_KILLQ_CAP;
    if (next != g_killq_head) {
        snprintf(g_killq[g_killq_tail], sizeof(g_killq[g_killq_tail]),
                 "%s", call_id);
        g_killq_tail = next;
        pthread_cond_signal(&g_kill_cv);
    } else {
        log_warn("billing", "kill queue full, defer callid=%s to retry", call_id);
    }
    pthread_mutex_unlock(&g_kill_mu);
}

/* ★ 统一入口：所有读 g_billing 的地方必须调 B() —— RCU reload 后
 * ctx->billing 是唯一真相；g_billing 在 rate.reload 后指向已 destroy 的旧对象 */
static inline billing_t *B(void) { return g_ctx ? g_ctx->billing : g_billing; }

/* persist_batch 回调：先试 DBAL dbal_cdr_batch；失败降级 cdr_wal；再失败才 spool。
 *
 * Phase 6 降级链：
 *   1. DBAL dbal_cdr_batch（当前 stub，返回 NOTSUP）
 *   2. cdr_wal_append 循环（带 CRC + 文件头 + replay truncate，比 spool 安全）
 *   3. spool 文件（cdr_sink_flush 内部自动降级，persist_batch 返回错误即可）
 *
 * 返回 NSBC_OK = 本批全落 cdr_wal，NSBC_ERR/NSBC_NOTSUP = 让 sink 走 spool。*/
static int billing_persist_batch(void *ud, const cdr_event_t *ev, int n)
{
    (void)ud;

    /* Phase 6: DBAL 当前 stub — 直接降级 cdr_wal
     * （未来 DBAL 接好后：先 dbal_cdr_batch，失败才 cdr_wal）*/
    if (g_wal && ev && n > 0) {
        int wal_ok = 1;
        for (int i = 0; i < n; i++) {
            int rc = cdr_wal_append(g_wal, &ev[i]);
            if (rc != NSBC_OK) {
                log_warn("billing", "Phase 6: cdr_wal_append rc=%d at ev[%d]", rc, i);
                wal_ok = 0;
                break;
            }
        }
        if (wal_ok) {
            /* 本批全落 WAL → 一次性 fsync 后返回 OK（不再走 spool）。
             * 批内 N 条只付一次同步 IO：cdr_wal_append 只进内存批。*/
            int frc = cdr_wal_flush(g_wal);
            if (frc != NSBC_OK) {
                log_err("billing", "cdr_wal flush rc=%d after batch n=%d", frc, n);
                return NSBC_ERR;
            }
            return NSBC_OK;
        }
        /* 前 i 条可能已进 WAL 内存批，先尝试刷盘减少重复窗口；
         * 本批仍返回错误让 sink 降级 spool（落库侧按唯一键幂等去重）。 */
        (void)cdr_wal_flush(g_wal);
        log_err("billing", "Phase 6: cdr_wal batch failed, spooling %d events", n);
    }
    return NSBC_ERR;
}

/* WAL replay 回调：把持久化话单还原成事件后重新注入 sink。
 * sink 会走 UDS write-through + poller 兜底重新投递到 Web，但不会再次
 * 追加 WAL（见 cdr_sink_restore 的 replayed 标记），避免跨重启无限重复。*/
static int billing_wal_replay_cb(void *ud, const char *json, size_t len)
{
    cdr_event_t ev;
    (void)ud;
    (void)len;
    if (cdr_event_from_json(json, &ev) != NSBC_OK) {
        log_warn("billing", "WAL replay: unparsable CDR record skipped");
        return 0;   /* 坏记录无从投递，按已处理跳过，避免卡住整条队列 */
    }
    return cdr_sink_restore(g_sink, &ev) == NSBC_OK ? 0 : -1;
}

/* Phase 0: b2b_cdr_hook_add 回调 —— b2bua call_end 三阶段（START/ANSWER/END）
 * 多槽链里 billing 自己注册的入口。内部直接调 cdr_sink_emit(ud, ev)，
 * ud 就是 billing_init 时传的 g_sink。比旧 ctx->cdr_emit 路径更强：
 * 收到完整三阶段 CDR（START 记开始时间、ANSWER 记应答时间、END 记挂断原因）。
 *
 * Phase 1 新增：在 CDR 事件里接 reserve/settle 两阶段计费：
 *   ANSWER → rate_lookup_stair 拿到费率 → 算保守 reserve 金额 → bill_reserve
 *   END    → calc_stair_charge 算实际费用 → bill_settle（多退少补）
 *   账户 key 推导：出向=分机付费，入向=中继付费，域内=主叫付费。*/

/* ---- 计费账户与方向 ----
 * 账户不再按主被叫临时推导，而是配置驱动（正式上线口径）：
 *   呼出 → 命中 dialplan 规则的 billing_account + rate_plan_id（b2bua 已填进 ev）
 *   呼入 → 入中继的 billing_account + rate_plan_id（billing.dir_mode=inbound_too 时生效）
 *
 * 注意：CDR 的 dir 只是"originate/INVITE"来源标记，并不等价于计费方向；
 * 计费方向由 ev->bill_inbound 区分（1=入中继账户）。 */
static int billing_dir_billable(billing_t *bl, const cdr_event_t *ev, int *strict)
{
    /* 呼入计费默认关闭：outbound_only 下入中继账户不参与账单
     * （bill_inbound 三态：1=入中继、0=出中继、-1=未知/内部，只有 1 才是入向） */
    if (ev->bill_inbound == 1 && bl != NULL && !bill_is_inbound_enabled(bl)) {
        *strict = 0;
        return 0;
    }
    /* originate 外呼未配置计费 = 严格拒绝；INVITE 来源已在 pre-auth 阶段按配置拦截 */
    *strict = (ev->dir == CDR_DIR_OUTBOUND) ? 1 : 0;
    return 1;
}

/* ---- 当前时间 HH:MM ---- */
static void billing_now_hhmm(char *buf, size_t sz)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    snprintf(buf, sz, "%02d:%02d", tm.tm_hour, tm.tm_min);
}

/* CDR 计费快照填充（重算依据，固定为 unit_price_uc × ceil(billsec/billing_unit)） */
static void billing_fill_snapshot(cdr_event_t *out, const rate_quote_t *q)
{
    snprintf(out->matched_prefix, sizeof(out->matched_prefix), "%s", q->prefix);
    out->billing_unit  = q->bill_inc_s;
    out->unit_price_uc = q->unit_price_uc;
    out->cycles        = q->cycles;
    out->charge_uc     = q->charge_uc;
    /* 保留配置的费率组（匹配到全局兜底时 quote.rate_plan_id=0，不要覆盖审计值） */
    if (q->rate_plan_id != 0)
        out->rate_plan_id = q->rate_plan_id;
}

/* 未配置计费 / 费率未命中：严格口径拆线（呼出 ANSWER 阶段），记审计告警。
 * 非阻塞投递到后台 worker 拆线，不在持有 call_lock 的 CDR hook 内直接拆线。 */
static void billing_kill_unconfigured(const cdr_event_t *ev, const char *why)
{
    llog(LOG_ERR, "billing",
         "UNCONFIGURED BILLING (%s) call_id=%s dir=%d acct=%s → enqueue terminate",
         why, ev->call_id, (int)ev->dir,
         ev->account_key[0] ? ev->account_key : "-");
    billing_kill_enqueue(ev->call_id);
}

static void billing_cdr_cb(void *ud, const cdr_event_t *ev)
{
    cdr_sink_t *sink = (cdr_sink_t *)ud;
    billing_t *bl;
    cdr_event_t out;
    rate_quote_t quote;
    int enabled = 0;
    int strict = 0;
    int billable = 1;
    int settled = 0;
    int64_t tr_id = 0;
    uint32_t bill_sec_used = 0;   /* END 阶段重算的真实通话时长（CDR 与账本共用）*/

    if (!sink || !ev) return;

    pthread_mutex_lock(&g_cb_mu);
    if (g_unloading) {
        pthread_mutex_unlock(&g_cb_mu);
        return;
    }
    ++g_cb_inflight;
    pthread_mutex_unlock(&g_cb_mu);

    out = *ev;                 /* END 阶段补计费快照后再落库 */
    memset(&quote, 0, sizeof(quote));
    bl = B();
    if (bl != NULL) {
        enabled = bill_is_enabled(bl);
        billable = billing_dir_billable(bl, ev, &strict);
        /* START/ANSWER 阶段 ev->trunk 为空，真实中继名在 trunk_in / trunk_out 槽位 */
        const char *tname = (ev->bill_inbound == 1) ? ev->trunk_in : ev->trunk_out;
        if (!tname[0]) tname = ev->trunk;
        if (!tname[0]) tname = (ev->bill_inbound == 1) ? ev->trunk_out : ev->trunk_in;
        if (tname[0])
            tr_id = billing_lookup_trunk_id(bl, tname);
    }

    switch (ev->phase) {

    /* ---- ANSWER: 接通 → 原子预占（账户/费率组来自命中规则或入中继）---- */
    case CDR_PHASE_ANSWER: {
        rate_entry_t tiers[8];
        int n_tiers = 0;
        char hhmm[8];
        int rc;

        if (!bl || !billable) break;
        if (!ev->to[0]) break;
        if (!enabled) break;   /* 维护窗口：不预占，END 仍写 CDR 快照 */

        if (ev->account_key[0] == '\0') {
            /* 未配置计费账户：呼出严格拒绝（ANSWER 阶段拆线） */
            if (strict) billing_kill_unconfigured(ev, "no billing account");
            break;
        }

        billing_now_hhmm(hhmm, sizeof(hhmm));
        /* 费率组优先级：规则 / 中继上显式配置的 rate_plan_id 优先，
         * 未配置（0）才回落到账户绑定的费率组。这样同一账户可以按规则/中继
         * 用不同的费率组，冲突时以"规则优先、账户兜底"。 */
        int64_t plan = ev->rate_plan_id;
        if (plan <= 0) plan = bill_account_plan(bl, ev->account_key);
        /* 计费方向：1 = 呼出（分机/内部发起），2 = 呼入（入中继进来）；-1 按呼出处理 */
        int dir = (ev->bill_inbound == 1) ? 2 : 1;
        rc = rate_lookup_stair(bl, ev->to, tr_id, plan, hhmm, NULL,
                               tiers, &n_tiers, 8, dir);
        if (rc != NSBC_OK || n_tiers == 0) {
            log_warn("billing", "ANSWER %s no rate match plan=%lld — terminate",
                     ev->call_id, (long long)plan);
            if (strict) billing_kill_unconfigured(ev, "no rate matched");
            break;
        }

        /* 保守 reserve = max(min_bill_s, 120秒) 的费用 × 2 + 接通费 */
        uint32_t reserve_sec = (uint32_t)tiers[0].min_bill_s;
        if (reserve_sec < 120) reserve_sec = 120;
        int64_t reserve = calc_stair_charge(tiers, n_tiers, reserve_sec);
        if (reserve < 0) reserve = 0;
        reserve = reserve * 2;   /* calc_stair_charge 已含接通费，不重复累加 */
        if (reserve < 0) reserve = 0;

        uint64_t resv_id = 0;
        rc = bill_reserve(bl, ev->account_key, reserve, ev->call_id, &resv_id);
        if (rc == NSBC_OK) {
            /* 锁存费率快照：tick / END / CDR / billing_settle 全读这份 */
            (void)bill_resv_snapshot(bl, resv_id, ev->to, tr_id,
                                     ev->start_ms, tiers, n_tiers);
            log_debug("billing", "ANSWER %s reserved=%lld uc acct=%s plan=%lld resv_id=%llu",
                     ev->call_id, (long long)reserve, ev->account_key,
                     (long long)plan, (unsigned long long)resv_id);
        } else if (rc == NSBC_PERM_DENIED) {
            log_warn("billing", "ANSWER %s reserve DENIED (insufficient) acct=%s need=%lld",
                     ev->call_id, ev->account_key, (long long)reserve);
            if (strict) billing_kill_unconfigured(ev, "insufficient balance");
        } else {
            log_warn("billing", "ANSWER %s bill_reserve rc=%d reserve=%lld uc acct=%s",
                     ev->call_id, rc, (long long)reserve, ev->account_key);
            if (strict) billing_kill_unconfigured(ev, "reserve failed (noent/nospc)");
        }
        break;
    }

    /* ---- END: 挂断 → 快照结算（不重查费率）---- */
    case CDR_PHASE_END: {
        /* billsec 口径 = 接通(200 OK) → 挂断。
         * b2bua 在 ANSWER 阶段塞进 ev->billsec 的是"发起到接通"的秒数（通常为 0），
         * 直接用会让每通电话都按 0 秒结算（charge=0，账本不扣钱）。
         * 这里用 end_ms - answer_ms 重算真实通话时长。 */
        uint32_t billsec = ev->billsec;
        if (ev->answer_ms != 0 && ev->end_ms > ev->answer_ms)
            billsec = (uint32_t)((ev->end_ms - ev->answer_ms) / 1000);
        out.billsec = billsec;
        /* 账本 billing_settle 也必须用这个口径（见函数末尾 push），
         * 否则 CDR 记 4 秒、账本记 0 秒，对账时两边对不上。*/
        bill_sec_used = billsec;

        if (!bl || !billable) break;

        if (ev->account_key[0] == '\0') {
            if (strict && billsec > 0)
                log_warn("billing", "END %s no billing account configured — not charged",
                         ev->call_id);
            break;
        }

        /* 优先用接通时锁存的快照结算；结算成功即拿到计费快照 */
        if (enabled &&
            bill_settle_ex(bl, ev->account_key, ev->call_id, ev->start_ms,
                           billsec, &quote) == NSBC_OK) {
            settled = 1;
            log_debug("billing", "END %s billsec=%u charge=%lld uc acct=%s prefix=%s settle=OK",
                     ev->call_id, billsec, (long long)quote.charge_uc,
                     ev->account_key, quote.prefix);

            int64_t bal = 0, resv = 0;
            if (account_balance(bl, ev->account_key, &bal, &resv) == NSBC_OK && bal < 0) {
                log_warn("billing", "END %s account OVERDRAWN bal=%lld uc acct=%s",
                         ev->call_id, (long long)bal, ev->account_key);
            }
        } else {
            /* 无预占槽（重启 / 开关关闭 / 未接通）→ 只补 CDR 快照，不重算账 */
            rate_entry_t tiers[8];
            int n_tiers = 0;
            char hhmm[8];
            int64_t plan = ev->rate_plan_id;
            if (plan <= 0) plan = bill_account_plan(bl, ev->account_key);
            int dir = (ev->bill_inbound == 1) ? 2 : 1;
            billing_now_hhmm(hhmm, sizeof(hhmm));
            if (rate_lookup_stair(bl, ev->to, tr_id, plan, hhmm, NULL,
                                  tiers, &n_tiers, 8, dir) == NSBC_OK && n_tiers > 0)
                (void)rate_quote_stair(tiers, n_tiers, billsec, &quote);
            log_debug("billing", "END %s no reservation (settle skipped) charge_snapshot=%lld uc acct=%s",
                     ev->call_id, (long long)quote.charge_uc, ev->account_key);
        }

        /* CDR 计费快照（enabled=false 维护窗口同样写，供恢复后补结算） */
        billing_fill_snapshot(&out, &quote);
        /* 审计：CDR 记录"本单实际使用的费率组"。优先用接通时锁存的快照
         * （= 实际扣费依据）；只有快照里没有费率组（全局兜底 / 未锁存）时
         * 才回落账户当前绑定值，避免通话中改费率组导致话单与扣款不符。 */
        if (out.rate_plan_id == 0) {
            int64_t plan = bill_account_plan(bl, ev->account_key);
            if (plan > 0) out.rate_plan_id = plan;
        }
        break;
    }

    case CDR_PHASE_START:
        break;
    }

    /* CDR 落库（END 已带计费快照）+ ESL 事件 */
    cdr_sink_emit(sink, &out);

    /* 结算成功 → 推 billing_settle 给 Rust 落账本（幂等键 account+call_id+start_ms） */
    if (settled) {
        cJSON *p = cJSON_CreateObject();
        if (p) {
            cJSON_AddStringToObject(p, "account_key", ev->account_key);
            cJSON_AddStringToObject(p, "call_id",     ev->call_id);
            cJSON_AddNumberToObject(p, "start_ms",    (double)ev->start_ms);
            cJSON_AddNumberToObject(p, "charge_uc",   (double)(-quote.charge_uc)); /* 负数 = 扣费 */
            cJSON_AddNumberToObject(p, "billsec",     (double)bill_sec_used);
            cJSON_AddNumberToObject(p, "billing_unit",  (double)quote.bill_inc_s);
            cJSON_AddNumberToObject(p, "unit_price_uc", (double)quote.unit_price_uc);
            cJSON_AddNumberToObject(p, "cycles",         (double)quote.cycles);
            cJSON_AddNumberToObject(p, "rate_plan_id",   (double)quote.rate_plan_id);
            if (ev->tenant[0]) cJSON_AddStringToObject(p, "tenant", ev->tenant);
            if (ev->trunk[0])  cJSON_AddStringToObject(p, "trunk",  ev->trunk);
            char *json = cJSON_PrintUnformatted(p);
            cJSON_Delete(p);
            if (json) {
                int prc = uds_push("billing_settle", json);  /* 非阻塞 */
                if (prc != NSBC_OK)
                    log_err("billing", "billing_settle push failed rc=%d call=%s acct=%s charge=%lld — needs compensation",
                            prc, ev->call_id, ev->account_key, (long long)quote.charge_uc);
                free(json);
            }
        }
    }
    billing_cb_leave();
}

static int billing_init(struct nsbc_ctx *ctx)
{
    cdr_ops_t ops = { 0 };
    char spool_path[512];
    char wal_path[512];
    int rc;

    if (ctx == NULL) return NSBC_INVAL;
    g_ctx = ctx;  /* ★ 记住 ctx — RCU reload 后 ctx->billing 才是唯一真相 */

    pthread_mutex_lock(&g_cb_mu);
    g_unloading = 0;
    g_cb_inflight = 0;
    pthread_mutex_unlock(&g_cb_mu);
    billing_kill_worker_start((b2b_core_t *)ctx->b2b);

    /* Phase 6: 先构 WAL 路径（比 spool 新，replay 优先）*/
    if (ctx->data_dir && ctx->data_dir[0]) {
        snprintf(spool_path, sizeof(spool_path), "%s/nsbc-cdr-spool.bin", ctx->data_dir);
        snprintf(wal_path,   sizeof(wal_path),   "%s/nsbc-cdr-wal.bin",     ctx->data_dir);
    } else {
        snprintf(spool_path, sizeof(spool_path), "./nsbc-cdr-spool.bin");
        snprintf(wal_path,   sizeof(wal_path),   "./nsbc-cdr-wal.bin");
    }

    /* 先建 sink：WAL replay 需要把话单「重新注入」sink 的 ring，再经
     * UDS write-through / poller 兜底投递到 Web。旧顺序先 replay 后建 sink，
     * 导致没法重投递，只能计数后丢弃——崩溃/重启即永久丢话单。 */
    ops.persist_batch = billing_persist_batch;
    ops.ud = NULL;
    ops.workers = ctx->wpool;

    rc = cdr_sink_create(&ops, &g_sink);
    if (rc != NSBC_OK) return rc;

    cdr_sink_set_spool_path(g_sink, spool_path);

    /* Phase 6: 创建 cdr_wal，并把未交付话单真正重投递进 sink。
     * 只有全部投递成功才清空 WAL；任一失败保留，下次启动重试。*/
    rc = cdr_wal_create(wal_path, &g_wal);
    if (rc == NSBC_OK) {
        cdr_wal_set_global(g_wal);  /* Phase 6: 全局入口供 OAM show cdr_wal */
        int n = cdr_wal_replay_ex(g_wal, billing_wal_replay_cb, NULL, CDR_RING_CAP);
        if (n > 0) {
            log_info("billing", "Phase 6: WAL replay restored %d CDRs → re-delivering", n);
            /* replay 只把话单放回 ring，这里立即 drain 一次投递到 Web
             * （UDS write-through + 留在 ring 供 poller 兜底）。*/
            while (cdr_sink_flush(g_sink) > 0) { }
        } else {
            log_debug("billing", "Phase 6: WAL empty or already delivered");
        }
    } else {
        log_warn("billing", "Phase 6: cdr_wal_create rc=%d, falling back to spool only", rc);
    }

    /* Phase 6: replay spool 兜底（WAL 之后；持久化成功才删文件）*/
    cdr_sink_replay_spool(g_sink);

    /* OAM cdr.recent / cdr.flush / show cdr 从 ctx->cdr_ud 取 sink
     * （obs_control.c 强转）。Phase 0 多槽重构时该挂接丢失，导致
     * Web poller 的 cdr.recent 兜底拉取恒为空（cdrs=0）、write-through
     * 短暂断链期间 CDR 静默丢失且无日志可查。fini 中已有对应置 NULL。 */
    ctx->cdr_ud = g_sink;

    /* 创建费率/账户管理器并挂接（OAM show rates/balances 依赖） */
    rc = bill_create(&g_billing);
    if (rc != NSBC_OK) {
        log_warn("billing", "bill_create failed rc=%d (OAM show rates/balances unavailable)", rc);
    } else {
        ctx->billing = g_billing;

        /* Phase 2: 读 billing.enabled 全局开关（默认 false）*/
        int enabled = 0;
        if (ctx->cfg) {
            cfg_get_bool(ctx->cfg, "billing.enabled", &enabled, NULL);
        }
        bill_set_enabled(g_billing, enabled);

        /* 计费方向（默认 outbound_only）：inbound_too 时才给呼入计费 */
        {
            const char *dm = NULL;
            if (ctx->cfg &&
                cfg_get_str(ctx->cfg, "billing.dir_mode", &dm, NULL) == NSBC_OK && dm)
                bill_set_inbound_enabled(g_billing, strcmp(dm, "inbound_too") == 0);
        }
    }

    /* CDR hook 始终注册 —— 放在 bill_create / ctx->billing 就绪之后，
     * 保证 hook 一上线读到的账户/费率引擎已初始化。 */
    int arc = b2b_cdr_hook_add(billing_cdr_cb, g_sink);
    log_info("billing", "Phase 0: b2b_cdr_hook_add billing arc=%d", arc);
    log_info("billing", "init OK (cdr_sink=%p billing=%p enabled=%d cdr_arc=%d)",
             g_sink, g_billing, g_billing ? bill_is_enabled(g_billing) : 0, arc);
    return NSBC_OK;
}

static void billing_fini(struct nsbc_ctx *ctx)
{
    /* 1) 先关门并摘除 CDR hook，再等待已分发进 billing_cdr_cb 的在途调用全部退出。
     *    b2b_hooks 分发时不持锁，单靠 hook_rm 无法阻止已取出函数指针的线程随后进入回调。 */
    pthread_mutex_lock(&g_cb_mu);
    g_unloading = 1;
    pthread_mutex_unlock(&g_cb_mu);
    if (g_sink) {
        b2b_cdr_hook_rm(billing_cdr_cb, g_sink);
        log_info("billing", "Phase 0: b2b_cdr_hook_rm billing");
    }
    pthread_mutex_lock(&g_cb_mu);
    while (g_cb_inflight > 0)
        pthread_cond_wait(&g_cb_cv, &g_cb_mu);
    pthread_mutex_unlock(&g_cb_mu);

    /* 2) 停止并 join 后台拆线 worker（fini 在模块控制线程跑，允许 join，确保返回后不再动 billing 状态） */
    billing_kill_worker_stop();

    /* 3) 摘外部入口，flush sink 残余 ring（此时 g_wal 仍有效可落盘），再 flush+destroy WAL */
    if (ctx != NULL) {
        ctx->cdr_emit = NULL;
        ctx->cdr_ud = NULL;
    }
    cdr_wal_set_global(NULL);
    if (g_sink) {
        (void)cdr_sink_flush(g_sink);
        cdr_sink_destroy(g_sink);
        g_sink = NULL;
    }
    if (g_wal) {
        cdr_wal_t *w = g_wal;
        g_wal = NULL;
        (void)cdr_wal_flush(w);
        cdr_wal_destroy(w);
    }
    /* ctx->billing 是唯一真相 —— rate.reload RCU 换的就是它 */
    if (ctx != NULL && ctx->billing != NULL) {
        billing_t *b = ctx->billing;
        __atomic_store_n(&ctx->billing, NULL, __ATOMIC_RELEASE);
        bill_destroy(b);
    }
    g_billing = NULL;
    g_ctx = NULL;      /* ★ 清 ctx 弱引用 — 模块卸载后不再读 */
}

NSBC_MOD0_CAT(billing, 1, MOD_L_FINAL, 0, MOD_CAT_BILLING, billing_init, billing_fini);

/* =========================================================================
 * Phase 2 L4+L5: billing_tick — 供 main.c ticker_main 周期性调用
 *
 * 职责：
 *   1. 从 YAML 读 billing.enabled（每 ~3s，够快）→ 热重载生效
 *   2. 调 billing_tick_internal → 遍历 resv[] + accts[] → OVERDRAWN 门闩
 *   3. 释放 billing 锁后，对 kill_list 里的每个 call_id 调 b2b_terminate_callid
 *
 * 锁序安全：billing_tick_internal 返回时 billing 锁已释放；
 *           b2b_terminate_callid 内部自己管理 shard_lock + call_lock，不碰 billing 锁。
 * ========================================================================= */

/* tick 节流：上次 tick 时刻 —— 每 3s 真正跑一次 */
static uint64_t g_last_tick_ms = 0;
#define BILL_TICK_INTERVAL_MS 3000

int billing_tick(nsbc_ctx_t *ctx)
{
    if (!ctx || g_unloading) return NSBC_INVAL;

    /* 节流 */
    uint64_t now = nsbc_now_ms();
    if (g_last_tick_ms && (now - g_last_tick_ms) < BILL_TICK_INTERVAL_MS)
        return NSBC_OK;
    g_last_tick_ms = now;

    /* ★ 唯一真相：ctx->billing —— rate.reload RCU 换的就是这个
     * g_billing 在 reload 后指向已 destroy 的旧对象，严禁在此处读！*/
    billing_t *bl = ctx->billing;

    /* 从 cfg 同步 enabled —— 热重载（control reload / config.set billing.enabled=true）后自动生效
     * cfg_get_bool 只从内存 cfg 树读，极快，每 3s 一次零压力。 */
    if (ctx->cfg && bl) {
        int enabled = 0;
        if (cfg_get_bool(ctx->cfg, "billing.enabled", &enabled, NULL) == NSBC_OK)
            bill_set_enabled(bl, enabled);

        /* billing.dir_mode: outbound_only（默认）/ inbound_too */
        {
            const char *dm = NULL;
            if (cfg_get_str(ctx->cfg, "billing.dir_mode", &dm, NULL) == NSBC_OK && dm)
                bill_set_inbound_enabled(bl, strcmp(dm, "inbound_too") == 0);
        }
    }

    if (!bl || !bill_is_enabled(bl))
        return NSBC_OK;

    /* 1. 遍历 resv + acct → OVERDRAWN kill_list */
    char kill_list[256][CDR_CALLID_MAX];
    int kill_sz = 0;
    int rc = billing_tick_internal(bl, kill_list, &kill_sz);
    if (rc != NSBC_OK) return rc;
    if (kill_sz == 0) return NSBC_OK;

    /* 2. ticker 线程不直接等 call_lock/发 BYE：非阻塞投递后台拆线 worker 执行；
     *    未入队/拆线失败的通话由 30s 重试机制在后续 tick 补收。 */
    for (int i = 0; i < kill_sz; ++i) {
        billing_kill_enqueue(kill_list[i]);
        llog(LOG_DEBUG, "billing", "OVERDRAWN kill enqueue callid=%s", kill_list[i]);
    }
    return NSBC_OK;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
