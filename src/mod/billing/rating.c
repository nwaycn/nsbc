/* 璐圭巼/瀹炴椂璁¤垂鈥斺€旂矖楠ㄦ灦锛圧EQ-PBX-BILL-001~005锛孭1锛? *
 * 绮楅鏋剁害瀹氾細
 *  - 璐圭巼琛?璐︽埛涓哄畾妲芥暟缁勶紙鎺ョ嚎鎵规崲鍒嗙墖鍝堝笇 + DBAL 浣欓琛岋紝
 *    浣欓鎵ｅ噺璧板崟琛屽師瀛?UPDATE ... WHERE balance>=x 闃查€忔敮绔炰簤锛夛紱
 *  - 棰勫崰璁板綍瀹氭Ы锛涘懆鏈熸墸璐癸紙P1 姣忚璐瑰潡锛夊湪鎺ョ嚎鎵圭敱鏃堕棿杞┍鍔紝
 *    灞婃椂澶嶇敤 settle锛堟棫棰勫崰锛? reserve锛堜笅涓€鍧楋級涓ゆ寮忋€? * 閲戦涓€寰?int64 寰厓锛屼笉鍋氭诞鐐归櫎娉曘€? */
#include "rating.h"
#include "ivr.h"   /* jstr / jint / jarray_at — Round 1 公开的手写 JSON 工具 */
#include "log.h"
#include <ctype.h>   /* isdigit */
#include <string.h>  /* memset, strcmp, strlen, snprintf */
#include <time.h>    /* time, localtime_r */
#include <stdlib.h>  /* calloc / malloc / free */
/* 账户：同时承载 accounts 表 + billing_transactions 关联。
 * 新增字段向后兼容（旧 accounts.reload JSON 不含这些字段，jint 默认 0 / jstr 默认 ""）。*/
typedef struct {
    int      used;
    char     key[BILL_ACCT_KEY];
    int64_t  balance;
    int64_t  reserved;
    int64_t  credit_limit;

    /* === Phase 1 新增 === */
    int64_t  tenant_id;          /* 多租户隔离 */
    char     account_type[16];   /* "extension" / "trunk" / "tenant" / "reseller" */
    int64_t  rate_plan_id;       /* 关联 rate_plans.id（0 = 走 rate_tables 旧费率）*/
    int64_t  low_threshold_uc;   /* 低于此值触发告警回调（0 = 不告警）*/

    /* === Phase 2 L5: OVERDRAWN kill 门闩（边沿检测）===
     * balance < -(credit_limit + low_threshold_uc) 时置 1 → 触发 kill 同账户其他通话。
     * 余额恢复 >= -(credit_limit + low_threshold_uc) * 0.8 时复位 0（滞回防抖动）。*/
    uint8_t  overdrawn_gate;

    /* last_settle_ms: wall-clock ms of the most recent settle on this account.
     * accounts.reload skips balance overwrite while now-last_settle_ms < 5000,
     * closing the "reserved released, DB write not done yet" window (FR-LEDGER-05). */
    uint64_t last_settle_ms;

    /* === 查找/遍历索引（性能）===
     * accts[] 容量 20 万（约 30MB），一次线性扫描要踏遍 30MB 缓存行（≈3ms）。
     *   hnext      : 同一 key 哈希桶内的下一槽（-1 = 链尾）
     *   active_pos : acct_active[] 内的位置（O(1) 遍历活跃账户，跳过空槽）*/
    int32_t  hnext;
    int32_t  active_pos;
} acct_t;

typedef struct {
    int      used;
    uint64_t id;
    size_t   ai;                  /* acct index into b->accts[] */
    int64_t  amount;              /* reserved amount in uc */
    char     call_id[CDR_CALLID_MAX]; /* SIP Call-ID — bind to a single call so settle by call_id is precise */
    uint64_t kill_sent_ms;        /* 最近一次下发 OVERDRAWN 强杀的单调时间（0=未下发） */

    /* === Phase 2 L4: 实时扣费 tick 所需 ===
     * answer_ms: ANSWER 时刻（CLOCK_MONOTONIC ms）— tick 算实时 billsec
     * last_bill_sec: 上次 tick 已确认的 billsec（防重复 reserve bump）
     * called/trunk_id: 精确费率查找（resv 里没存的话 tick 只能走保守模式）
     * called_len: bill_resv_fill 时一次性存 strlen(called) — tick 热路径零 strlen 开销 */
    uint64_t answer_ms;
    int64_t  last_bill_sec;
    char     called[48];
    uint8_t  called_len;
    int64_t  trunk_id;

    /* === rate snapshot locked at ANSWER (FR-RATE-09 / P0 item 7) ===
     * All later stages (tick / END settle / CDR snapshot / billing_settle payload)
     * read this snapshot, never re-match the rate table mid-call. */
    uint8_t      has_rate;
    uint64_t     start_ms;       /* CDR START epoch ms - part of settle idempotency key */
    rate_entry_t rate;           /* tiers[0] 主快照（兼容旧读取） */
    rate_entry_t tiers[8];       /* ANSWER 锁存的完整阶梯费率 */
    int          n_tiers;

    /* === 索引（性能）===
     * next_free  : 空闲槽链表下一项（-1 = 链尾）
     * active_pos : resv_active[] 内的位置 —— 查找/结算/tick 只遍历活跃槽，
     *              不再踏遍 4096 × sizeof(resv_t) ≈ 1.7MB 缓存行。*/
    int32_t      next_free;
    int32_t      active_pos;
} resv_t;

/* trunk_name → trunk_id 映射（Phase 1.5 L1）
 * CDR trunk 是字符串（如 "china_unicom"），rate_lookup_stair 要 int64 trunk_id。
 * 这个映射表由 OAM trunk_map.reload 命令推（或 trunks.reload 同步推）。
 * lookup 时 name 不存在返回 0 → 走 trunk_id=0 "不限" 兜底。 */
#define BILL_TRUNK_MAP_MAX 64
typedef struct {
    char    name[64];     /* trunk name (CDR 里 ev->trunk 字符串) */
    int64_t id;           /* trunk_id (rate_plan_entries.trunk_id) */
    int     used;
} trunk_map_entry_t;

/* 预占槽容量（在途通话上限）*/
#define BILL_RESV_MAX       4096
/* 悬挂预占回收阈值（毫秒）：在线时长超过它的预占槽视为"END 丢失"，
 * 由 billing_tick 兜底释放，防止 a->reserved 永久漂移。正常通话远达不到。*/
#define BILL_RESV_STALE_MS  (6ULL * 3600ULL * 1000ULL)
/* 账户 key 哈希桶数（2 的幂，必须 > BILL_ACCT_MAX 才不退化）*/
#define BILL_ACCT_HASH_BITS 18
#define BILL_ACCT_NBUCKETS  (1 << BILL_ACCT_HASH_BITS)

struct billing {
    pthread_rwlock_t lock;
    rate_entry_t rates[RATE_PLAN_MAX];
    int          n_rates;
    acct_t       accts[BILL_ACCT_MAX];
    resv_t       resv[BILL_RESV_MAX];
    uint64_t     next_resv;
    int64_t      low_threshold;
    bill_low_cb  low_cb;
    void        *low_ud;

    /* === 账户查找/遍历索引 ===
     * 账户 key 哈希（链式，桶内偏移走 acct_t.hnext）+ 活跃槽压缩数组。
     * 计费热路径（ANSWER/END/pre-auth/tick）每次呼叫要查 4~6 次账户，
     * 线性扫描 20 万槽 = 每次数毫秒；改成哈希后 O(1)。
     * 账户只增不删（accounts.reload 是 upsert-only），故无需摘链，
     * acct_next_free 单调递增即为"首个空闲槽"。*/
    int32_t      acct_buckets[BILL_ACCT_NBUCKETS];
    int32_t      acct_active[BILL_ACCT_MAX];
    int32_t      acct_count;
    int32_t      acct_next_free;

    /* === 预占槽索引 ===
     * 空闲槽链表（O(1) 分配/归还）+ 活跃槽压缩数组（O(active) 遍历）。*/
    int32_t      resv_free_head;
    int32_t      resv_active[BILL_RESV_MAX];
    int32_t      resv_count;

    /* Phase 1.5 L1: trunk name → id 映射 */
    trunk_map_entry_t trunk_map[BILL_TRUNK_MAP_MAX];

    /* Phase 2: billing.enabled 开关副本
     * cfg_get_bool 读入，运行期唯一可信的计费总闸。
     * false → billing_cdr_cb / billing_pre_auth / billing_tick 全部旁路。
     * 热更新通过 bill_set_enabled() 在锁外设置（单字段 int 自然原子）。 */
    int enabled;

    /* Phase 2 L4v4: 每账户 delta 汇总 scratch buffer
     * 大小 = BILL_ACCT_MAX * sizeof(int64_t)，bill_create 时 malloc，
     * bill_destroy 时 free。生命周期和 billing_t 对齐，tick 零 malloc。
     * Pass 1 累加 → Pass 2 批量应用 → 下次 tick 前 memset 清零。*/
    int64_t *per_acct_delta;
    int      kill_rr_cursor; /* OVERDRAWN 收集轮转游标（跨 tick 公平覆盖 >256 并发） */

    /* Phase 2.1: billing_pre_auth 结果缓存
     * 128 桶，每桶 1 条，TTL 30s。reactor 单线程无锁。
     * 防止同一 caller+callee 组合 INVITE 风暴时
     * 反复查 account_balance + rate_lookup_stair + acct_find。*/
#define PREAUTH_CACHE_MAX 128
    struct {
        char     key[192];
        int      result;
        uint64_t expires_ms;
    } preauth_cache[PREAUTH_CACHE_MAX];
    int preauth_cache_count;

    /* billing.dir_mode: 0=outbound_only (default), 1=inbound_too.
     * Single naturally-atomic int, synced from cfg by billing_tick. */
    int inbound_enabled;
};

int bill_create(billing_t **out)
{
    billing_t *b;
    if (out == NULL)
        return NSBC_INVAL;
    b = (billing_t *)calloc(1, sizeof(billing_t));
    if (b == NULL)
        return NSBC_NOMEM;
    pthread_rwlock_init(&b->lock, NULL);

    /* L4v4 scratch buffer — 和 accts[] 同生命周期，tick 零 malloc */
    size_t pad_bytes = sizeof(b->accts) / sizeof(b->accts[0]) * sizeof(int64_t);
    b->per_acct_delta = (int64_t *)calloc(1, pad_bytes);
    if (!b->per_acct_delta) {
        pthread_rwlock_destroy(&b->lock);
        free(b);
        return NSBC_NOMEM;
    }

    /* 索引初始化：哈希桶全置 -1（空链），预占槽串成空闲链表。
     * 账户只增不删 → 槽不会回收到 acct 空闲链，next_free 单调前进即可。*/
    memset(b->acct_buckets, 0xFF, sizeof(b->acct_buckets));
    b->acct_count = 0;
    b->acct_next_free = 0;
    b->resv_free_head = -1;
    b->resv_count = 0;
    for (int i = BILL_RESV_MAX - 1; i >= 0; --i) {
        b->resv[i].next_free = b->resv_free_head;
        b->resv[i].active_pos = -1;
        b->resv_free_head = i;
    }

    *out = b;
    return NSBC_OK;
}

void bill_destroy(billing_t *b)
{
    if (b == NULL) return;
    free(b->per_acct_delta);
    pthread_rwlock_destroy(&b->lock);
    free(b);
}

/* Phase 2: billing.enabled 开关 API
 * 单一字段 int，单字对齐自然原子，读写无需额外锁保护。
 * bill_is_enabled — 业务侧所有计费入口统一查询此 API，不直接读 b->enabled。
 * bill_set_enabled — 热更新（cfg reload / config.set）唯一写入点。 */
int bill_is_enabled(billing_t *b)
{
    return b ? b->enabled : 0;
}

void bill_set_enabled(billing_t *b, int enabled)
{
    if (!b) return;
    int old = b->enabled;
    b->enabled = enabled ? 1 : 0;
    if (old != b->enabled)
        llog(LOG_INFO, "billing", "enabled flag changed: %d → %d",
             old, b->enabled);
}

/* 已持写锁版本：唯一键 (prefix, rate_plan_id, direction, trunk_id, tier_min_sec, time_from, time_to)
 * 避免多阶梯 / 分中继 / 多时段条目互相覆盖。 */
static int rate_upsert_locked(billing_t *b, const rate_entry_t *r)
{
    int i;
    for (i = 0; i < b->n_rates; ++i) {
        if (strcmp(b->rates[i].prefix, r->prefix) == 0 &&
            b->rates[i].rate_plan_id == r->rate_plan_id &&
            b->rates[i].direction == r->direction &&
            b->rates[i].trunk_id == r->trunk_id &&
            b->rates[i].tier_min_sec == r->tier_min_sec &&
            strcmp(b->rates[i].time_from, r->time_from) == 0 &&
            strcmp(b->rates[i].time_to, r->time_to) == 0) {
            b->rates[i] = *r;
            return NSBC_OK;
        }
    }
    if (b->n_rates >= RATE_PLAN_MAX)
        return NSBC_NOSPC;
    b->rates[b->n_rates++] = *r;
    return NSBC_OK;
}

int rate_upsert(billing_t *b, const rate_entry_t *r)
{
    int rc;
    if (b == NULL || r == NULL || r->prefix[0] == '\0' ||
        r->unit_price_uc < 0 || r->price_per_min_uc < 0 || r->bill_inc_s <= 0 ||
        r->tier_min_sec < 0 ||
        (r->tier_max_sec > 0 && r->tier_max_sec <= r->tier_min_sec))
        return NSBC_INVAL;
    pthread_rwlock_wrlock(&b->lock);
    rc = rate_upsert_locked(b, r);
    pthread_rwlock_unlock(&b->lock);
    return rc;
}

int rate_delete(billing_t *b, const char *prefix, int64_t rate_plan_id)
{
    int i = 0, removed = 0;
    if (b == NULL || prefix == NULL)
        return NSBC_INVAL;
    pthread_rwlock_wrlock(&b->lock);
    while (i < b->n_rates) {
        if (strcmp(b->rates[i].prefix, prefix) == 0 &&
            b->rates[i].rate_plan_id == rate_plan_id) {
            /* 鍓嶇Щ濉ˉ绌烘礊 */
            memmove(&b->rates[i], &b->rates[i + 1],
                    sizeof(rate_entry_t) * (size_t)(b->n_rates - i - 1));
            --b->n_rates;
            removed = 1;
        } else {
            ++i;
        }
    }
    pthread_rwlock_unlock(&b->lock);
    return removed ? NSBC_OK : NSBC_NOENT;
}

int rate_lookup(billing_t *b, const char *called, rate_entry_t *out)
{
    size_t best = 0;
    int bi = -1;
    size_t clen;
    int i;
    if (b == NULL || called == NULL || out == NULL)
        return NSBC_INVAL;
    clen = strlen(called);
    pthread_rwlock_rdlock(&b->lock);
    for (i = 0; i < b->n_rates; ++i) {
        size_t plen = strlen(b->rates[i].prefix);
        if (!b->rates[i].enabled || plen > clen || plen < best)
            continue;
        if (memcmp(b->rates[i].prefix, called, plen) == 0) {
            best = plen;
            bi = i;
        }
    }
    if (bi < 0) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOENT;
    }
    *out = b->rates[bi];
    pthread_rwlock_unlock(&b->lock);
    return NSBC_OK;
}

static uint32_t charge_seconds(const rate_entry_t *r, uint32_t billsec)
{
    uint32_t charged;
    uint32_t inc;
    if (billsec == 0)
        return 0;
    charged = billsec < (uint32_t)r->min_bill_s
                  ? (uint32_t)r->min_bill_s : billsec;
    inc = (uint32_t)r->bill_inc_s;
    /* 鍚戜笂鍙栨暣鍒拌璐瑰潡锛沬nitial 棣栧潡鍗曠嫭澶勭悊锛堢矖楠ㄦ灦骞跺叆 min锛?*/
    if (inc > 1 && charged % inc != 0)
        charged = (charged / inc + 1) * inc;
    return charged;
}

int rate_quote(const rate_entry_t *r, uint32_t billsec, rate_quote_t *q)
{
    uint32_t secs;
    if (r == NULL || q == NULL)
        return NSBC_INVAL;
    memset(q, 0, sizeof(*q));
    snprintf(q->prefix, sizeof(q->prefix), "%s", r->prefix);
    q->connect_fee_uc = billsec > 0 ? r->connect_fee_uc : 0;
    secs = charge_seconds(r, billsec);
    q->billsec_charged = secs;
    /* 寰厓/鍒嗛挓 脳 绉?/ 60锛氬厛涔樺悗闄や繚绮惧害锛坕nt64 瀹归噺鍐咃級 */
    q->rate_plan_id = r->rate_plan_id;
    q->unit_price_uc = r->unit_price_uc;
    q->bill_inc_s = r->bill_inc_s;
    q->cycles = r->bill_inc_s > 0 ? (int)(secs / (uint32_t)r->bill_inc_s) : 0;
    if (r->unit_price_uc > 0) {
        /* authoritative formula: charge = cycles x unit_price_uc (no division) */
        q->charge_uc = r->unit_price_uc * (int64_t)q->cycles;
    } else {
        /* legacy fallback for historical rows (unit_price_uc = 0/NULL) only */
        q->charge_uc = r->price_per_min_uc * (int64_t)secs / 60;
    }
    /* 接通费计入实收（billsec>0 时已写入 q->connect_fee_uc），结算与预占口径一致 */
    q->charge_uc += q->connect_fee_uc;
    return NSBC_OK;
}

/* ---- 账户查找索引（调用方必须已持锁）----
 *
 * 历史实现是"遍历 20 万槽 + strcmp"，而计费热路径每次呼叫要查账户 4~6 次
 * （pre-auth / ANSWER 取费率组 / reserve / settle / END 审计），
 * 单次扫描 30MB 缓存行 ≈ 数毫秒 —— 这是计费路径最大的开销来源。
 * 这里改成 key 哈希 + 链式冲突（桶内冲突走 acct_t.hnext）。*/

static inline uint32_t acct_key_hash(const char *key)
{
    /* FNV-1a 32bit：账户 key 通常是分机号/中继名，几个字节 */
    uint32_t h = 2166136261u;
    while (*key) {
        h ^= (uint8_t)*key++;
        h *= 16777619u;
    }
    return h;
}

/* 返回账户槽下标；-1 = 不存在 */
static int32_t acct_slot_locked(billing_t *b, const char *key)
{
    int32_t s;
    if (b == NULL || key == NULL) return -1;
    s = b->acct_buckets[acct_key_hash(key) & (BILL_ACCT_NBUCKETS - 1)];
    while (s >= 0 && s < BILL_ACCT_MAX) {
        const acct_t *a = &b->accts[s];
        if (a->used && strcmp(a->key, key) == 0)
            return s;
        s = a->hnext;
    }
    return -1;
}

static acct_t *acct_find_locked(billing_t *b, const char *key)
{
    int32_t s = acct_slot_locked(b, key);
    return (s < 0) ? NULL : &b->accts[s];
}

/* 新账户入索引：挂哈希链 + 追加到活跃数组末尾 */
static void acct_index_add_locked(billing_t *b, int32_t slot)
{
    acct_t *a = &b->accts[slot];
    uint32_t bk = acct_key_hash(a->key) & (BILL_ACCT_NBUCKETS - 1);
    a->hnext = b->acct_buckets[bk];
    b->acct_buckets[bk] = slot;
    a->active_pos = b->acct_count;
    b->acct_active[b->acct_count++] = slot;
}

/* 取一个未用槽（摊销 O(1)）。账户只增不删，next_free 单调前进即为首个空槽 */
static int32_t acct_alloc_slot_locked(billing_t *b)
{
    int32_t i;
    for (i = b->acct_next_free; i < BILL_ACCT_MAX; ++i) {
        if (!b->accts[i].used) {
            b->acct_next_free = i + 1;
            return i;
        }
    }
    return -1;
}

int account_open(billing_t *b, const char *key, int64_t balance_uc,
                 int64_t credit_limit_uc)
{
    acct_t *a;
    if (b == NULL || key == NULL)
        return NSBC_INVAL;
    pthread_rwlock_wrlock(&b->lock);
    /* 已持写锁，必须用 *_locked 版本，避免同线程二次加锁自死锁 */
    a = acct_find_locked(b, key);
    if (a != NULL) {
        a->balance = balance_uc;
        a->credit_limit = credit_limit_uc;
        /* Phase 1: 旧 account.open 命令默认租户 1 / extension / 无费率方案 / 不告警 */
        if (a->tenant_id == 0) a->tenant_id = 1;
        if (!a->account_type[0]) snprintf(a->account_type, sizeof(a->account_type), "extension");
        pthread_rwlock_unlock(&b->lock);
        return NSBC_OK;
    }
    {
        int32_t slot = acct_alloc_slot_locked(b);
        if (slot < 0) {
            pthread_rwlock_unlock(&b->lock);
            return NSBC_NOSPC;
        }
        a = &b->accts[slot];
        memset(a, 0, sizeof(*a));
        a->used = 1;
        snprintf(a->key, sizeof(a->key), "%s", key);
        a->balance = balance_uc;
        a->credit_limit = credit_limit_uc;
        a->tenant_id = 1;
        snprintf(a->account_type, sizeof(a->account_type), "extension");
        acct_index_add_locked(b, slot);
    }
    pthread_rwlock_unlock(&b->lock);
    return NSBC_OK;
}

int account_balance(billing_t *b, const char *key,
                    int64_t *balance, int64_t *reserved)
{
    const acct_t *a;
    if (b == NULL || key == NULL)
        return NSBC_INVAL;
    pthread_rwlock_rdlock(&b->lock);
    /* 已持读锁，直接用 *_locked 版本，避免读锁递归 */
    a = acct_find_locked(b, key);
    if (a == NULL) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOENT;
    }
    if (balance != NULL)
        *balance = a->balance;
    if (reserved != NULL)
        *reserved = a->reserved;
    pthread_rwlock_unlock(&b->lock);
    return NSBC_OK;
}

int64_t bill_account_plan(billing_t *b, const char *key)
{
    const acct_t *a;
    int64_t plan = 0;
    if (b == NULL || key == NULL || key[0] == '\0')
        return 0;
    pthread_rwlock_rdlock(&b->lock);
    a = acct_find_locked(b, key);
    if (a != NULL && a->rate_plan_id > 0)
        plan = a->rate_plan_id;
    pthread_rwlock_unlock(&b->lock);
    return plan;
}

int account_topup(billing_t *b, const char *key, int64_t delta_uc)
{
    acct_t *a;
    int rc;
    if (b == NULL || key == NULL)
        return NSBC_INVAL;
    pthread_rwlock_wrlock(&b->lock);
    a = acct_find_locked(b, key);
    if (a == NULL) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOENT;
    }
    a->balance += delta_uc;
    pthread_rwlock_unlock(&b->lock);
    rc = NSBC_OK;
    return rc;
}

int bill_reserve(billing_t *b, const char *key, int64_t amount_uc,
                 const char *call_id, uint64_t *resv_id)
{
    acct_t *a;
    if (b == NULL || key == NULL || amount_uc <= 0)
        return NSBC_INVAL;
    pthread_rwlock_wrlock(&b->lock);
    a = acct_find_locked(b, key);
    if (a == NULL) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOENT;
    }
    /* 可用=余额+透支-已预占；后续靠 DB 行锁/CAS 保证并发正确 */
    if (a->balance + a->credit_limit - a->reserved < amount_uc) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_PERM_DENIED;
    }
    /* 空闲槽链表取槽：O(1)（原实现每次遍历 4096 槽 ≈ 1.7MB 缓存行）。
     * 同时把槽登记进 resv_active[]，后续 find/settle/tick 只遍历活跃槽。*/
    if (b->resv_free_head < 0) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOSPC;
    }
    {
        int32_t i = b->resv_free_head;
        resv_t *r = &b->resv[i];
        b->resv_free_head = r->next_free;
        r->next_free = -1;
        r->used = 1;
        r->id = ++b->next_resv;
        r->ai = (size_t)(a - b->accts);
        r->amount = amount_uc;
        if (call_id && call_id[0])
            strncpy(r->call_id, call_id, sizeof(r->call_id) - 1);
        else
            r->call_id[0] = '\0';
        r->call_id[sizeof(r->call_id) - 1] = '\0';
        r->kill_sent_ms = 0;
        /* Phase 2 L4: ANSWER 时刻（单调时钟 ms），tick 用它算实时 billsec */
        r->answer_ms = nsbc_now_ms();
        r->last_bill_sec = 0;
        r->called[0] = '\0';   /* 等调用方补填 */
        r->called_len = 0;
        r->trunk_id = 0;       /* 0=不限兜底 */
        r->start_ms = 0;
        r->has_rate = 0;
        r->n_tiers = 0;
        memset(&r->rate, 0, sizeof(r->rate));
        r->active_pos = b->resv_count;
        b->resv_active[b->resv_count++] = i;
        a->reserved += amount_uc;
        if (resv_id != NULL)
            *resv_id = r->id;
    }
    pthread_rwlock_unlock(&b->lock);
    return NSBC_OK;
}

/* Phase 2 L4: bill_reserve 成功后补填 called / trunk_id
 * —— tick 算 reserve bump 时需要精确查费率。
 * Phase 1.6 billing.c CDR ANSWER 调用点：ev->to + billing_lookup_trunk_id(ev->trunk) */
static resv_t *resv_find(billing_t *b, uint64_t id);  /* 前向声明：L391 定义 */
static resv_t *resv_find_call_id(billing_t *b, const char *key, const char *call_id,
                                 uint64_t start_ms);   /* 前向声明（bill_resv_quote 用） */

int bill_resv_fill(billing_t *b, uint64_t resv_id,
                   const char *called, int64_t trunk_id)
{
    resv_t *r;
    if (b == NULL || resv_id == 0) return NSBC_INVAL;
    pthread_rwlock_wrlock(&b->lock);
    r = resv_find(b, resv_id);
    if (r == NULL) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOENT;
    }
    if (called && called[0]) {
        r->called_len = (uint8_t)strlen(called);
        strncpy(r->called, called, sizeof(r->called) - 1);
        r->called[r->called_len] = '\0';
    }
    r->trunk_id = trunk_id;
    pthread_rwlock_unlock(&b->lock);
    return NSBC_OK;
}

/* === 预占槽锁定费率快照（FR-RATE-09 / P0 第 7 项）===
 * ANSWER 预占成功后一次性锁存，此后 tick / END / CDR / billing_settle 全部读快照。 */
int bill_resv_snapshot(billing_t *b, uint64_t resv_id, const char *called,
                       int64_t trunk_id, uint64_t start_ms,
                       const rate_entry_t *tiers, int n_tiers)
{
    resv_t *r;
    if (b == NULL || resv_id == 0) return NSBC_INVAL;
    if (tiers == NULL || n_tiers <= 0) return NSBC_INVAL;
    pthread_rwlock_wrlock(&b->lock);
    r = resv_find(b, resv_id);
    if (r == NULL) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOENT;
    }
    if (called && called[0]) {
        r->called_len = (uint8_t)strlen(called);
        if (r->called_len >= sizeof(r->called))
            r->called_len = (uint8_t)(sizeof(r->called) - 1);
        memcpy(r->called, called, r->called_len);
        r->called[r->called_len] = '\0';
    }
    r->trunk_id = trunk_id;
    r->start_ms = start_ms;
    int nt = n_tiers > 8 ? 8 : n_tiers;
    memcpy(r->tiers, tiers, (size_t)nt * sizeof(rate_entry_t));
    r->n_tiers = nt;
    r->rate = tiers[0];
    r->has_rate = 1;
    pthread_rwlock_unlock(&b->lock);
    return NSBC_OK;
}

/* === 读取预占槽快照（END 阶段 settle 之前取，供 CDR 落库）=== */
int bill_resv_quote(billing_t *b, const char *key, const char *call_id,
                    uint64_t start_ms, uint32_t billsec,
                    rate_quote_t *quote_out)
{
    resv_t *r;
    rate_quote_t q;
    if (b == NULL || key == NULL || quote_out == NULL) return NSBC_INVAL;
    pthread_rwlock_rdlock(&b->lock);
    r = resv_find_call_id(b, key, call_id, start_ms);
    if (r == NULL || !r->has_rate) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOENT;
    }
    if (r->n_tiers > 0)
        (void)rate_quote_stair(r->tiers, r->n_tiers, billsec, &q);
    else
        (void)rate_quote(&r->rate, billsec, &q);
    pthread_rwlock_unlock(&b->lock);
    *quote_out = q;
    return NSBC_OK;
}

/* 归还预占槽：从活跃数组 O(1) 摘除（与末尾交换），再挂回空闲链表。
 * 调用方必须已持写锁。*/
static void resv_free_locked(billing_t *b, resv_t *r)
{
    int32_t i = (int32_t)(r - b->resv);
    int32_t pos = r->active_pos;

    if (pos >= 0 && pos < b->resv_count) {
        int32_t last = b->resv_active[--b->resv_count];
        if (last != i) {
            b->resv_active[pos] = last;
            b->resv[last].active_pos = pos;
        }
    }
    r->active_pos = -1;
    r->used = 0;
    r->next_free = b->resv_free_head;
    b->resv_free_head = i;
}

static resv_t *resv_find(billing_t *b, uint64_t id)
{
    /* 只遍历活跃槽（通常几十~几百个），不再踏遍 4096 × sizeof(resv_t) */
    for (int32_t k = 0; k < b->resv_count; ++k) {
        resv_t *r = &b->resv[b->resv_active[k]];
        if (r->id == id)
            return r;
    }
    return NULL;
}

/* 按 account key + call_id + start_ms 找 reservation —— END 结算精确匹配
 * （避免同账户多通话并发 / Call-ID 复用时互相多退少补错乱）。
 * start_ms 非 0 时必须精确匹配（预占槽未锁存 start_ms 的旧槽按 0 兜底）；
 * call_id 为 NULL 或 "" 时退化为按 key 找第一个未绑定 call_id 的 reservation。
 * 返回 NULL 表示找不到。*/
static resv_t *resv_find_call_id(billing_t *b, const char *key, const char *call_id,
                                 uint64_t start_ms)
{
    if (b == NULL || key == NULL) return NULL;
    /* 仅在调用方已持锁时使用（bill_settle_ex 持写锁） */
    acct_t *a = acct_find_locked(b, key);
    if (a == NULL) return NULL;
    size_t ai = (size_t)(a - b->accts);

    /* 第一遍：key + 完整 call_id + start_ms 精确匹配（非 0 时相等；任一为 0 视为未锁存通配）。
     * 这样同 call_id 多实例（不同 start_ms）严格区分，Call-ID 复用不串单。 */
    if (call_id && call_id[0]) {
        for (int32_t k = 0; k < b->resv_count; ++k) {
            resv_t *r = &b->resv[b->resv_active[k]];
            if (r->ai == ai && r->call_id[0]
                && strcmp(r->call_id, call_id) == 0
                && (start_ms == 0 || r->start_ms == 0 || r->start_ms == start_ms))
                return r;
        }
        /* 第二遍（仅真实 epoch 墙钟毫秒）：b2bua 每次按 now_wall-(now_mon-start_mon) 重算 start_ms，
         * NTP 大步进或宿主机休眠唤醒会使其漂移数秒~数小时。此时按全局唯一的完整 call_id 匹配，
         * 取 start_ms 最接近本呼叫的一条，避免整批通话因时钟跳变 settle 漏扣、预占悬挂。 */
        if (start_ms >= 946684800000ULL) {
            resv_t *best = NULL;
            uint64_t best_diff = 0;
            for (int32_t k = 0; k < b->resv_count; ++k) {
                resv_t *r = &b->resv[b->resv_active[k]];
                if (r->ai != ai || !r->call_id[0] || r->start_ms < 946684800000ULL
                    || strcmp(r->call_id, call_id) != 0)
                    continue;
                uint64_t diff = r->start_ms > start_ms
                              ? r->start_ms - start_ms : start_ms - r->start_ms;
                if (!best || diff < best_diff) { best = r; best_diff = diff; }
            }
            if (best) return best;
        }
    }
    /* 次选：该账户下找第一个没有 call_id 的 reservation（向后兼容） */
    for (int32_t k = 0; k < b->resv_count; ++k) {
        resv_t *r = &b->resv[b->resv_active[k]];
        if (r->ai == ai && r->call_id[0] == '\0') {
            if (start_ms != 0 && r->start_ms != 0 && r->start_ms != start_ms)
                continue;
            return r;
        }
    }
    return NULL;
}

int bill_release(billing_t *b, uint64_t resv_id)
{
    resv_t *r;
    acct_t *a;
    if (b == NULL) return NSBC_INVAL;
    pthread_rwlock_wrlock(&b->lock);
    r = resv_find(b, resv_id);
    if (r == NULL) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOENT;
    }
    a = &b->accts[r->ai];
    a->reserved -= r->amount;
    resv_free_locked(b, r);
    pthread_rwlock_unlock(&b->lock);
    return NSBC_OK;
}

/* 用接通时锁存的费率快照结算（billsec 由 CDR END 提供）。
 * 匹配键 (key, call_id, start_ms)；找不到预占槽返回 NSBC_NOENT（不扣费、不写账本）。 */
int bill_settle_ex(billing_t *b, const char *key, const char *call_id,
                   uint64_t start_ms, uint32_t billsec,
                   rate_quote_t *quote_out)
{
    resv_t *r;
    acct_t *a;
    rate_quote_t q;
    int64_t actual_uc;
    if (b == NULL || key == NULL) return NSBC_INVAL;

    pthread_rwlock_wrlock(&b->lock);
    a = acct_find_locked(b, key);
    if (a == NULL) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOENT;
    }

    /* 按 (call_id, start_ms) 精确匹配 reservation（同账户并发通话不会错乱）*/
    r = resv_find_call_id(b, key, call_id, start_ms);
    if (r == NULL) {
        pthread_rwlock_unlock(&b->lock);
        return NSBC_NOENT;
    }

    /* 有快照按快照算；没快照（旧槽）按 0 计费，不重查费率表 */
    memset(&q, 0, sizeof(q));
    if (r->has_rate) {
        if (r->n_tiers > 0)
            (void)rate_quote_stair(r->tiers, r->n_tiers, billsec, &q);
        else
            (void)rate_quote(&r->rate, billsec, &q);
    } else {
        q.billsec_charged = billsec;
    }
    actual_uc = q.charge_uc;
    if (actual_uc < 0) actual_uc = 0;

    /* 多退少补：先扣 reserved（预占），再扣 balance（实际费用）。
     * 如果 actual_uc < reservation.amount → 多的退回可用额度；
     * 如果 actual_uc > reservation.amount → 余额变负（受 credit_limit 约束）*/
    a->reserved -= r->amount;
    a->balance -= actual_uc;
    a->last_settle_ms = nsbc_wall_ms();

    /* 归还 reservation 槽（同时从活跃索引摘除） */
    resv_free_locked(b, r);

    /* 低额告警 */
    if (b->low_cb != NULL && b->low_threshold > 0 && a->balance <= b->low_threshold) {
        pthread_rwlock_unlock(&b->lock);
        b->low_cb(b->low_ud, a->key, a->balance);
        pthread_rwlock_wrlock(&b->lock);
    }
    pthread_rwlock_unlock(&b->lock);
    if (quote_out != NULL) *quote_out = q;
    return NSBC_OK;
}

void bill_set_low_water(billing_t *b, int64_t threshold_uc,
                        bill_low_cb cb, void *ud)
{
    if (b == NULL)
        return;
    b->low_threshold = threshold_uc;
    b->low_cb = cb;
    b->low_ud = ud;
}

/* ---- OAM 鍙杩唬 ---- */

int bill_foreach_rate(billing_t *b, rate_iter_cb cb, void *ud)
{
    int i;
    int rc;
    if (b == NULL || cb == NULL)
        return NSBC_INVAL;
    pthread_rwlock_rdlock(&b->lock);
    for (i = 0; i < b->n_rates; ++i) {
        rc = cb(&b->rates[i], ud);
        if (rc != NSBC_OK) {
            pthread_rwlock_unlock(&b->lock);
            return rc;
        }
    }
    pthread_rwlock_unlock(&b->lock);
    return NSBC_OK;
}

int bill_foreach_account(billing_t *b, acct_iter_cb cb, void *ud)
{
    int rc;
    if (b == NULL || cb == NULL)
        return NSBC_INVAL;
    pthread_rwlock_rdlock(&b->lock);
    /* 只遍历活跃槽（acct_active）—— 20 万槽全遍历会踏遍 30MB 缓存行 */
    for (int32_t k = 0; k < b->acct_count; ++k) {
        const acct_t *a = &b->accts[b->acct_active[k]];
        rc = cb(a->key, a->balance, a->reserved, a->credit_limit, ud);
        if (rc != NSBC_OK) {
            pthread_rwlock_unlock(&b->lock);
            return rc;
        }
    }
    pthread_rwlock_unlock(&b->lock);
    return NSBC_OK;
}

int bill_rate_count(billing_t *b)
{
    int n;
    if (!b) return 0;
    pthread_rwlock_rdlock(&b->lock);
    n = b->n_rates;
    pthread_rwlock_unlock(&b->lock);
    return n;
}

int bill_account_count(billing_t *b)
{
    int n;
    if (!b) return 0;
    pthread_rwlock_rdlock(&b->lock);
    n = b->acct_count;
    pthread_rwlock_unlock(&b->lock);
    return n;
}

/* ---- OAM show resv 迭代 ---- */
int bill_foreach_reservation(billing_t *b, resv_iter_cb cb, void *ud)
{
    if (!b || !cb) return NSBC_INVAL;
    int rc = NSBC_OK;
    uint64_t now = nsbc_now_ms();

    pthread_rwlock_rdlock(&b->lock);
    /* 只遍历活跃槽（resv_active）*/
    for (int32_t k = 0; k < b->resv_count; ++k) {
        const resv_t *r = &b->resv[b->resv_active[k]];

        /* 实时 billsec（OAM show resv 时算一次）*/
        int64_t billsec = 0;
        if (r->answer_ms) {
            uint64_t alive_ms = now - r->answer_ms;
            billsec = (int64_t)(alive_ms / 1000);
        }

        /* account_key 从 resv->ai 映射 */
        const char *acct_key = "-";
        if (r->ai < sizeof(b->accts) / sizeof(b->accts[0]) && b->accts[r->ai].used)
            acct_key = b->accts[r->ai].key;

        const char *called = r->called[0] ? r->called : "-";

        rc = cb(1, r->id,
                r->call_id[0] ? r->call_id : "-",
                acct_key, billsec, r->amount,
                called, r->trunk_id, ud);
        if (rc != NSBC_OK) break;
    }
    pthread_rwlock_unlock(&b->lock);
    return rc;
}

int bill_reservation_count(billing_t *b)
{
    int n;
    if (!b) return 0;
    pthread_rwlock_rdlock(&b->lock);
    n = b->resv_count;
    pthread_rwlock_unlock(&b->lock);
    return n;
}

/* ----------------------------------------------------------------------------
 * accounts.reload <json> — 全量账户从 DB 推入核心（REQ-OAM-009 L1）
 *
 * 语义与 rate.reload 不同：upsert-only，不删除不在 JSON 数组里的账户。
 * 原因：accts[] 里的账户可能在 resv[] 里有活跃 reservation（bill_settle
 * 还要找），删除会导致 settle 时 account_find 返回 NULL 丢账。
 *
 * 执行流程：
 *   1. 用 jarray_at 切 JSON 数组元素（复用 Round 1 公开的工具函数）
 *   2. 每条解析 account_key / balance_uc / credit_limit_uc
 *   3. 调 account_open（upsert）——已存在则覆盖 balance，不存在则新建
 *   4. resv[] 完全不动
 * -------------------------------------------------------------------------- */

/* money 字段（微元）可能超出 int 范围（>2147 元即溢出），用 64 位解析。
 * 注意：必须同时支持 JSON 数字（Rust serde 推送的 "balance_uc":200）和
 * 字符串数字（旧格式 "balance_uc":"200"）。早期实现只走 jstr，
 * 导致 accounts.reload / rate_plan_entries.reload 的金额全部解析成 0（丢账）。 */
static int64_t jint64(const char *json, const char *key, int64_t dflt)
{
    char pat[96];
    const char *p;
    char *end = NULL;
    long long v;

    if (!json || !key) return dflt;
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(json, pat);
    if (!p) return dflt;
    p += strlen(pat);
    while (*p && *p != ':') ++p;
    if (*p != ':') return dflt;
    ++p;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') ++p;
    if (*p == '"') ++p;              /* 兼容旧格式的字符串数字 */
    v = strtoll(p, &end, 10);
    if (end == p) return dflt;
    return (int64_t)v;
}

int account_reload_json(billing_t *b, const char *json)
{
    int i, n_ok = 0, n_fail = 0;
    if (!b || !json) return NSBC_INVAL;

    pthread_rwlock_wrlock(&b->lock);

    for (i = 0; ; ++i) {
        size_t len = 0;
        const char *elem = jarray_at(json, i, &len);
        if (!elem || len == 0) break;
        if (len > 4096) len = 4095;
        char buf[4096];
        memcpy(buf, elem, len); buf[len] = '\0';

        char key[BILL_ACCT_KEY] = {0};
        int64_t balance = 0, credit = 0;
        if (jstr(buf, "account_key", key, sizeof(key)) != 0 &&
            jstr(buf, "key", key, sizeof(key)) != 0) {
            ++n_fail;
            continue;
        }
        if (key[0] == '\0') { ++n_fail; continue; }

        balance = jint64(buf, "balance_uc", -1);
        if (balance < 0) balance = jint64(buf, "balance", 0);
        credit  = jint64(buf, "credit_limit_uc", 0);
        if (credit == 0) credit = jint64(buf, "credit_limit", 0);

        /* Phase 1 新增字段 */
        int64_t tenant_id       = jint64(buf, "tenant_id", 1);
        int64_t rate_plan_id    = jint64(buf, "rate_plan_id", 0);
        int64_t low_threshold   = jint64(buf, "low_threshold_uc", 0);
        char    account_type[16] = {0};
        jstr(buf, "account_type", account_type, sizeof(account_type));
        if (!account_type[0]) snprintf(account_type, sizeof(account_type), "extension");

        /* upsert: 找现有账户或新开。
         * 全量 reload 常见 N = 数千~数万账户：哈希查找 + 单调空槽提示，
         * 整体 O(N)；原实现"每账户都遍历 20 万槽"是 O(N × 20万)。*/
        acct_t *a = acct_find_locked(b, key);
        if (a == NULL) {
            int32_t slot = acct_alloc_slot_locked(b);
            if (slot < 0) { ++n_fail; continue; }
            a = &b->accts[slot];
            memset(a, 0, sizeof(*a));
            a->used = 1;
            snprintf(a->key, sizeof(a->key), "%s", key);
            acct_index_add_locked(b, slot);
        }
        /* Balance dual-authority windows (FR-LEDGER-05):
         *   A) reserved > 0  -> in-call, C memory is the freshest
         *   B) last settle < 5s ago -> settle already changed memory but the
         *      billing_settle push may not be committed in DB yet
         * Skip the overwrite in both cases; credit_limit / plan / type still sync. */
        int skip_balance = 0;
        if (a->reserved > 0) skip_balance = 1;
        else if (a->last_settle_ms != 0 &&
                 nsbc_wall_ms() - a->last_settle_ms < 5000) skip_balance = 1;
        if (!skip_balance)
            a->balance = balance;
        a->credit_limit   = credit;
        a->tenant_id      = tenant_id;
        a->rate_plan_id   = rate_plan_id;
        a->low_threshold_uc = low_threshold;
        snprintf(a->account_type, sizeof(a->account_type), "%s", account_type);
        ++n_ok;
    }

    pthread_rwlock_unlock(&b->lock);
    llog(LOG_INFO, "billing", "accounts.reload: upserted=%d fail=%d total_seen=%d",
         n_ok, n_fail, i);
    return NSBC_OK;
}

/* =========================================================================
 * 阶梯计费 + 多维费率（REQ-PBX-BILL-006 P0）
 *
 *  - time_slot_match: "1,2,3,4,5" 或 "mon-fri" 风格 weekdays 匹配
 *  - rate_lookup_stair: 按 called + trunk_id + now() 取匹配的所有阶梯条目
 *    同 prefix 多条，按 tier_min_sec 升序
 *  - calc_stair_charge: 分段计算 — 每条阶梯覆盖区间 [tier_min, tier_max) 秒，
 *    段内按 price_per_min_uc/60 * bill_inc_s 取整。首段若 billsec < min_bill
 *    直接用 min_bill 兜底。
 *  - rate_plan_entries_reload_json / rate_plans_reload_json:
 *    C 侧直接从 JSON 数组 upsert 到内部 rates[] 表（字段全兼容 rate_entry_t）
 * ========================================================================= */

/* ---- weekdays 匹配 ----
 * 输入 "1,2,3,4,5"（周一至周五）、"1-5"、"mon-fri"、"all"、"" 都支持。
 * now_wd: 0=周日, 1=周一, ..., 6=周六（time_t localtime tm_wday）*/
static int wd_matches(int mask, const char *wd_str)
{
    (void)mask;  /* 实际不做 weekday mask 运算，wd_str=""/"all"/NULL 全放行 */
    if (!wd_str || !*wd_str || strcmp(wd_str, "all") == 0) return 1;
    /* 不支持 weekday 配置 — 全部放行 */
    return 1;
}

/* HH:MM 转分钟数 — 返回 -1 非法 */
static int hhmm_to_min(const char *s)
{
    if (!s || !*s) return -1;
    int h = 0, m = 0;
    if (sscanf(s, "%d:%d", &h, &m) != 2) return -1;
    if (h < 0 || h > 23 || m < 0 || m > 59) return -1;
    return h * 60 + m;
}

/* 时间范围判定（支持跨天：22:00 → 06:00）*/
static int time_in_range(const char *from, const char *to, int now_min)
{
    int f = hhmm_to_min(from);
    int t = hhmm_to_min(to);
    if (f < 0 || t < 0) return 1;  /* 无时段=全天 */
    if (f <= t)
        return now_min >= f && now_min < t;
    else
        return now_min >= f || now_min < t;  /* 跨天 */
}

int time_slot_match(const char *time_from, const char *time_to,
                    const char *weekdays, const char *now_hhmm, int now_wd)
{
    (void)now_wd;
    if (!wd_matches(0, weekdays)) return 0;
    if (!now_hhmm || !*now_hhmm) return 1;  /* 无当前时间上下文时放行 */
    int now_min = hhmm_to_min(now_hhmm);
    if (now_min < 0) return 1;
    return time_in_range(time_from, time_to, now_min);
}

/* ---- 解析 JSON 条目（rate_plan_entries / rate_tables 通用）----
 * 复用 ivr.h 公开的 jstr / jint 手写 JSON 工具。
 * 输入 json 是单个 JSON 对象字符串（不含外层 [ ]）。*/
static int json_parse_entry(const char *json, rate_entry_t *r)
{
    memset(r, 0, sizeof(*r));

    /* prefix 必填 */
    if (jstr(json, "prefix", r->prefix, sizeof(r->prefix)) != 0 ||
        !r->prefix[0]) return -1;

    jstr(json, "name", r->name, sizeof(r->name));

    r->unit_price_uc    = jint64(json, "unit_price_uc", 0);
    r->price_per_min_uc = jint64(json, "price_per_min_uc", 0);
    /* derive display-only minute price when only unit price is given */
    if (r->price_per_min_uc == 0 && r->unit_price_uc > 0) {
        int inc = jint(json, "bill_inc_s", 60);
        if (inc == 6) r->price_per_min_uc = r->unit_price_uc * 10;
        else r->price_per_min_uc = r->unit_price_uc * (int64_t)(60 / (inc > 0 ? inc : 60));
    }
    r->connect_fee_uc   = jint64(json, "connect_fee_uc", 0);
    r->bill_inc_s       = jint(json, "bill_inc_s", 1);
    r->min_bill_s       = jint(json, "min_bill_s", 0);
    r->initial_s        = jint(json, "initial_s", 0);
    r->enabled          = jint(json, "enabled", 1);

    /* 新增阶梯字段 */
    r->tier_min_sec = (int64_t)jint(json, "tier_min_sec", 0);
    r->tier_max_sec = (int64_t)jint(json, "tier_max_sec", 0);
    r->trunk_id     = (int64_t)jint(json, "trunk_id", 0);
    /* rate_plan_entries.reload 的 JSON 键是 plan_id（Rust RatePlanEntry 字段名）；
     * rate_tables.reload 用 rate_plan_id。两个键都认，保证同一份数据都能落对 plan。 */
    r->rate_plan_id = (int64_t)jint(json, "rate_plan_id", 0);
    if (r->rate_plan_id == 0)
        r->rate_plan_id = (int64_t)jint(json, "plan_id", 0);
    r->precedence   = jint(json, "precedence", 0);

    /* 时段字段 — jstr 有值就填，没有保持零（空字符串 = 不限时）*/
    jstr(json, "time_from", r->time_from, sizeof(r->time_from));
    jstr(json, "time_to",   r->time_to,   sizeof(r->time_to));
    jstr(json, "weekdays",  r->weekdays,  sizeof(r->weekdays));

    if (r->bill_inc_s <= 0) r->bill_inc_s = 1;
    return 0;
}

/* ---- 通用 JSON 数组遍历 ----
 * 用 jarray_at 逐元素切分 — 与 account_reload_json 同样模式。*/
static int json_walk_objects(const char *json,
                             int (*cb)(const char *, void *),
                             void *ud)
{
    int n = 0;
    for (int i = 0; ; ++i) {
        size_t len = 0;
        const char *elem = jarray_at(json, i, &len);
        if (!elem || len == 0) break;
        if (len > 8192) len = 8191;
        char buf[8192];
        memcpy(buf, elem, len); buf[len] = '\0';
        if (cb(buf, ud) == NSBC_OK) ++n;
    }
    return n;
}

/* ---- 收集单条 entry 的 walk 回调（锁外解析到临时数组） ---- */
typedef struct {
    rate_entry_t *arr;
    int n;
    int cap;
} rate_collect_ctx_t;

static int walk_collect_entry(const char *json, void *ud)
{
    rate_collect_ctx_t *c = (rate_collect_ctx_t *)ud;
    rate_entry_t r;
    if (c->n >= c->cap) return NSBC_NOSPC;
    if (json_parse_entry(json, &r) != 0) return NSBC_ERR;
    if (r.prefix[0] == '\0' || r.unit_price_uc < 0 || r.price_per_min_uc < 0 ||
        r.bill_inc_s <= 0 || r.tier_min_sec < 0 ||
        (r.tier_max_sec > 0 && r.tier_max_sec <= r.tier_min_sec))
        return NSBC_INVAL;
    c->arr[c->n++] = r;
    return NSBC_OK;
}

/* 清空指定维度费率（reload 全量替换用）：
 *   plan_id == 0  → 删所有全局条目（rate_plan_id==0，rate_tables 来源）
 *   plan_id <  0  → 删所有费率组条目（rate_plan_id!=0，rate_plan_entries 来源）
 *   plan_id >  0  → 删该费率组条目
 * 就地修改，不重建 billing_t —— 账户/预占/trunk_map 全部保留（账单不可丢）。*/
void rate_clear_plan(billing_t *b, int64_t plan_id)
{
    int i = 0;
    if (b == NULL) return;
    pthread_rwlock_wrlock(&b->lock);
    while (i < b->n_rates) {
        int hit;
        if (plan_id < 0)         hit = (b->rates[i].rate_plan_id != 0);
        else                     hit = (b->rates[i].rate_plan_id == plan_id);
        if (hit) {
            memmove(&b->rates[i], &b->rates[i + 1],
                    sizeof(rate_entry_t) * (size_t)(b->n_rates - i - 1));
            --b->n_rates;
        } else {
            ++i;
        }
    }
    pthread_rwlock_unlock(&b->lock);
}

/* rate_plan_entries.reload <json> */
int rate_plan_entries_reload_json(billing_t *b, const char *json)
{
    if (!b || !json) return NSBC_INVAL;

    /* 1) 锁外解析到临时数组：避免持写锁做字符串解析，也避免先清后插的半表窗口 */
    rate_collect_ctx_t cc;
    cc.arr = (rate_entry_t *)calloc(RATE_PLAN_MAX, sizeof(rate_entry_t));
    cc.n = 0;
    cc.cap = RATE_PLAN_MAX;
    if (!cc.arr) return NSBC_NOMEM;
    (void)json_walk_objects(json, walk_collect_entry, &cc);

    /* 2) 单次写锁内原子替换全部费率组条目（保留全局 plan=0 条目、账户与预占），
     *    其它 reactor 在 rdlock 下要么看到完整旧表、要么看到完整新表，绝不看到空表。 */
    pthread_rwlock_wrlock(&b->lock);
    int i = 0;
    while (i < b->n_rates) {
        if (b->rates[i].rate_plan_id != 0) {
            memmove(&b->rates[i], &b->rates[i + 1],
                    sizeof(rate_entry_t) * (size_t)(b->n_rates - i - 1));
            --b->n_rates;
        } else {
            ++i;
        }
    }
    int applied = 0;
    for (int k = 0; k < cc.n; ++k) {
        if (rate_upsert_locked(b, &cc.arr[k]) == NSBC_OK) ++applied;
    }
    pthread_rwlock_unlock(&b->lock);

    free(cc.arr);
    return applied;
}

/* rate_plans.reload — C 侧暂时只做简单 upsert（plan_id / name 存入 name 字段）*/
int rate_plans_reload_json(billing_t *b, const char *json)
{
    if (!b || !json) return NSBC_INVAL;
    /* 目前 plan 元数据不需要在 C 侧独立结构，plan_entries 条目已经通过 rate_plan_id 关联 */
    return NSBC_OK;
}

/* ---- 阶梯查找 ----
 *
 * 在 billing_t->rates[] 里过滤:
 *   1. 前缀最长匹配（rate_lookup 已有此逻辑，rate_upsert 按 prefix 有序）
 *   2. trunk_id 匹配（0 或相等）
 *   3. precedence 高的优先
 *   4. 时段匹配（time_slot_match）
 * 输出按 tier_min_sec 升序排序。
 *
 * rate_plan_id 过滤（FR-RATE-01 / plan B）：
 *   1) 先在 rate_plan_id == plan_id 的条目内做最长前缀匹配；
 *   2) 该 plan 内无命中 → 再在 rate_plan_id == 0 的全局条目内做最长前缀匹配；
 *   3) plan 条目优先，不与全局条目合并后取最长（避免 plan 短前缀被全局长前缀压掉）。*/
static int stair_match_plan_locked(billing_t *b, const char *called, size_t clen,
                                   int64_t trunk_id, int64_t plan_id,
                                   const char *now_hhmm,
                                   rate_entry_t *tiers_out, int max_tiers,
                                   int direction)
{
    size_t best_prefix = 0;
    int n_out = 0;

    /* 单趟完成"定最长前缀 + 维度过滤 + 收集"。
     * 原实现跑两趟（先定前缀长度、再收集），每趟都要把 4096 条费率
     * 的 prefix 做一次 strlen + memcmp —— 呼叫建立时白跑一倍。
     * 语义与原两趟完全一致：best_prefix 由"前缀匹配"推进（不受 trunk/时段过滤影响），
     * 若最长前缀的条目全被过滤掉则返回 0，调用方照旧回落到全局费率组。*/
    for (int i = 0; i < b->n_rates; ++i) {
        const rate_entry_t *e = &b->rates[i];
        size_t plen;

        if (!e->enabled || e->rate_plan_id != plan_id) continue;
        /* 方向过滤：0=双向通用；其它只匹配同方向（1=呼出 / 2=呼入） */
        if (e->direction != 0 && e->direction != direction) continue;

        plen = strlen(e->prefix);
        if (plen > clen || plen < best_prefix) continue;
        if (memcmp(e->prefix, called, plen) != 0) continue;

        if (plen > best_prefix) {   /* 更长的前缀 → 丢弃之前收集的短前缀条目 */
            best_prefix = plen;
            n_out = 0;
        }

        /* trunk_id 过滤：0 = 不限 */
        if (e->trunk_id != 0 && e->trunk_id != trunk_id) continue;
        /* 时段过滤 */
        if (!time_slot_match(e->time_from, e->time_to, e->weekdays, now_hhmm, -1))
            continue;

        if (n_out < max_tiers) tiers_out[n_out++] = *e;
    }
    return n_out;
}

/* 阶梯数组排序：tier_min_sec 升序 + precedence 降序（插入排序，最多 8 条）。
 * rate_lookup_stair / tick_lookup_tiers_locked / billing_pre_auth 三处共用，
 * 避免三份重复实现各自漂移。*/
static void stair_sort_tiers(rate_entry_t *tiers, int n)
{
    for (int i = 1; i < n; ++i) {
        rate_entry_t key = tiers[i];
        int j = i - 1;
        while (j >= 0 &&
               (tiers[j].tier_min_sec > key.tier_min_sec ||
                (tiers[j].tier_min_sec == key.tier_min_sec &&
                 tiers[j].precedence < key.precedence))) {
            tiers[j + 1] = tiers[j];
            --j;
        }
        tiers[j + 1] = key;
    }
}

int rate_lookup_stair(billing_t *b, const char *called, int64_t trunk_id,
                      int64_t plan_id,
                      const char *now_hhmm, const char *weekdays_cache,
                      rate_entry_t *tiers_out, int *n_tiers_out,
                      int max_tiers, int direction)
{
    if (!b || !called || !tiers_out || !n_tiers_out) return NSBC_INVAL;
    if (max_tiers <= 0) return NSBC_INVAL;
    (void)weekdays_cache;  /* 实际没做 weekday 缓存优化，wd_matches 内全放行 */
    size_t clen = strlen(called);
    int n_out = 0;

    pthread_rwlock_rdlock(&b->lock);

    /* step 1: account's own rate plan (plan entries win over global) */
    if (plan_id != 0)
        n_out = stair_match_plan_locked(b, called, clen, trunk_id, plan_id,
                                        now_hhmm, tiers_out, max_tiers, direction);
    /* step 2: global fallback (rate_plan_id == 0) */
    if (n_out == 0)
        n_out = stair_match_plan_locked(b, called, clen, trunk_id, 0,
                                        now_hhmm, tiers_out, max_tiers, direction);

    pthread_rwlock_unlock(&b->lock);

    if (n_out == 0) return NSBC_NOENT;

    stair_sort_tiers(tiers_out, n_out);

    *n_tiers_out = n_out;
    return NSBC_OK;
}

/* ---- 阶梯计费（跨档绝对区间分段累计） ---- */

/* 单段计费：raw_sec 为本档区间内的原始秒数（未取整），按该档 bill_inc_s 进位、
 * 首段用 min_bill_s 兜底。返回本段费用（不含接通费）。 */
static int64_t stair_seg_cost(const rate_entry_t *t, uint32_t raw_sec,
                              int apply_min, uint32_t *charged_out,
                              uint32_t *cycles_out)
{
    uint32_t inc = t->bill_inc_s > 0 ? (uint32_t)t->bill_inc_s : 1;
    uint64_t c = raw_sec;
    uint64_t cyc;

    if (raw_sec == 0) { *charged_out = 0; *cycles_out = 0; return 0; }
    if (apply_min && c < (uint64_t)t->min_bill_s) c = (uint64_t)t->min_bill_s;
    c = ((c + inc - 1) / inc) * inc;
    cyc = c / inc;
    *charged_out = c > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)c;
    *cycles_out  = cyc > 0x7FFFFFFFULL ? 0x7FFFFFFFu : (uint32_t)cyc;

    if (t->unit_price_uc > 0)
        return t->unit_price_uc * (int64_t)cyc;
    if (t->price_per_min_uc > 0)
        return t->price_per_min_uc * (int64_t)c / 60;
    return 0;
}

int rate_quote_stair(const rate_entry_t *tiers, int n_tiers, uint32_t billsec,
                     rate_quote_t *q)
{
    if (!tiers || n_tiers <= 0 || !q) return NSBC_INVAL;
    memset(q, 0, sizeof(*q));
    snprintf(q->prefix, sizeof(q->prefix), "%s", tiers[0].prefix);
    q->rate_plan_id  = tiers[0].rate_plan_id;
    q->unit_price_uc = tiers[0].unit_price_uc;
    q->bill_inc_s    = tiers[0].bill_inc_s;
    if (billsec == 0) return NSBC_OK;

    int64_t total_cost = 0;
    uint64_t total_secs = 0;
    int total_cycles = 0;
    int min_applied = 0;

    for (int i = 0; i < n_tiers; ++i) {
        const rate_entry_t *t = &tiers[i];
        uint64_t lo = t->tier_min_sec > 0 ? (uint64_t)t->tier_min_sec : 0;
        uint64_t hi = 0xFFFFFFFFFFFFFFFFULL;

        /* 按绝对区间 [tier_min_sec, tier_max_sec) ∩ [0, billsec) 取原始秒数，
         * 不再用取整后的秒数扣减 remaining（防止首档进位吞噬后续档位时长）。
         * 同起点多条目只计一次（跳过前项，保留后项），下一起点/终点裁剪重叠。 */
        if (i + 1 < n_tiers) {
            uint64_t nlo = tiers[i + 1].tier_min_sec > 0
                         ? (uint64_t)tiers[i + 1].tier_min_sec : 0;
            if (nlo <= lo) continue;
            hi = nlo;
        }
        if (t->tier_max_sec > 0 && (uint64_t)t->tier_max_sec > lo &&
            (uint64_t)t->tier_max_sec < hi)
            hi = (uint64_t)t->tier_max_sec;

        uint64_t seg_hi = (uint64_t)billsec < hi ? (uint64_t)billsec : hi;
        uint32_t raw_sec = seg_hi > lo ? (uint32_t)(seg_hi - lo) : 0;

        uint32_t charged = 0, cycles = 0;
        int64_t cost = stair_seg_cost(t, raw_sec, !min_applied, &charged, &cycles);
        if (charged > 0) {
            total_cost += cost;
            total_secs += charged;
            total_cycles += (int)cycles;
            min_applied = 1;
        }
    }

    q->connect_fee_uc = tiers[0].connect_fee_uc;   /* 接通费全程只加一次 */
    q->charge_uc = total_cost + q->connect_fee_uc;
    q->billsec_charged = total_secs > 0xFFFFFFFFULL ? 0xFFFFFFFFu : (uint32_t)total_secs;
    q->cycles = total_cycles;
    return NSBC_OK;
}

/* 返回值 = 接通费(仅首次) + 各档分段费用之和（与 rate_quote_stair 完全一致） */
int64_t calc_stair_charge(rate_entry_t *tiers, int n_tiers, uint32_t billsec)
{
    rate_quote_t q;
    if (rate_quote_stair(tiers, n_tiers, billsec, &q) != NSBC_OK) return 0;
    return q.charge_uc;
}

/* =========================================================================
 * INVITE pre-auth — 呼叫前余额检查
 *
 * 由 b2bua.c 在 dialplan 预匹配之后调用（计费账户/费率组来自命中规则）。
 * 逻辑：
 *   1. account_key 为空 → NSBC_NOENT（未配置计费，调用方按严格口径拒绝）
 *   2. rate_lookup_stair(called, plan_id) 查费率 → 算保守 reserve 金额
 *   3. balance + credit_limit - reserved >= reserve → NSBC_OK / NSBC_PERM_DENIED
 *
 * 不做实际 reserve（避免 INVITE→CANCEL 泄漏 reservation），ANSWER 阶段才真 reserve。
 * 缓存只写 NSBC_OK（拒绝/未命中不缓存，避免充值后 30s 内仍被拒，FR-BILL-10）。
 * ========================================================================= */
int billing_pre_auth(billing_t *b, const char *account_key, int64_t plan_id,
                     const char *called, int64_t trunk_id, int direction)
{
    if (!b) return NSBC_INVAL;
    if (!account_key || !account_key[0]) return NSBC_NOENT;
    if (!called || !called[0]) return NSBC_NOENT;

    /* 费率组优先级与 ANSWER 预占统一：规则/中继显式传入 plan_id 优先，
     * 仅在未指定（<=0）时回落到 accounts.rate_plan_id。 */
    if (plan_id <= 0) {
        int64_t acct_plan = bill_account_plan(b, account_key);
        if (acct_plan > 0) plan_id = acct_plan;
    }

    /* ---- pre-auth 结果缓存查（30s TTL，仅 OK 结论入库）---- */
    {
        char cache_key[192];
        /* 键必须带方向：同一前缀的呼入 / 呼出 是两条独立费率，
         * 不带方向会把"呼入有费率"的 OK 结论复用给呼出 → pre-auth 放行、
         * 到 ANSWER 才发现无费率再拆线（先接通再掐断）。*/
        snprintf(cache_key, sizeof(cache_key), "%zu:%s|%s|%d|%lld|%lld",
                 strlen(account_key), account_key, called, direction, (long long)plan_id, (long long)trunk_id);
        uint64_t now = nsbc_now_ms();
        int hit = 0, hit_rc = NSBC_NOENT;
        /* 缓存读加锁：pre-auth 会被多个 reactor 线程并发调用，
         * 原来裸读 key/result 存在数据竞争（可能把别的账户的结论返回给本通话）。*/
        pthread_rwlock_rdlock(&b->lock);
        for (int i = 0; i < b->preauth_cache_count; ++i) {
            if (strcmp(b->preauth_cache[i].key, cache_key) == 0) {
                if (b->preauth_cache[i].expires_ms > now) {
                    hit = 1;
                    hit_rc = b->preauth_cache[i].result;
                }
                break;   /* 过期条目留给写锁路径覆盖，读锁内不改缓存 */
            }
        }
        pthread_rwlock_unlock(&b->lock);
        if (hit) {
            llog(LOG_DEBUG, "billing", "pre-auth cache HIT acct=%s callee=%s",
                 account_key, called);
            return hit_rc;
        }
    }

    /* 先查账户存不存在 + 余额 + 预占 */
    int64_t bal = 0, resv = 0;
    int rc = account_balance(b, account_key, &bal, &resv);
    if (rc != NSBC_OK) return NSBC_NOENT;

    /* 取当前时间 HH:MM */
    char hhmm[8];
    {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        snprintf(hhmm, sizeof(hhmm), "%02d:%02d", tm.tm_hour, tm.tm_min);
    }

    rate_entry_t tiers[8];
    int n_tiers = 0;
    rc = rate_lookup_stair(b, called, trunk_id, plan_id, hhmm, NULL, tiers, &n_tiers, 8,
                           direction);
    if (rc != NSBC_OK || n_tiers == 0) return NSBC_NOENT;

    /* 保守 reserve = max(min_bill_s, 120s) 的费用 × 2 + connect_fee */
    uint32_t reserve_sec = (uint32_t)tiers[0].min_bill_s;
    if (reserve_sec < 120) reserve_sec = 120;
    int64_t reserve = calc_stair_charge(tiers, n_tiers, reserve_sec);
    if (reserve < 0) reserve = 0;
    reserve = reserve * 2;   /* calc_stair_charge 已含一次接通费，不再重复累加 */
    if (reserve < 0) reserve = 0;

    /* balance + credit_limit - reserved >= reserve */
    int64_t credit = 0;
    {
        pthread_rwlock_rdlock(&b->lock);
        acct_t *a = acct_find_locked(b, account_key);
        if (a != NULL) credit = a->credit_limit;
        bal = (a != NULL) ? a->balance : bal;
        resv = (a != NULL) ? a->reserved : resv;
        pthread_rwlock_unlock(&b->lock);
    }

    if (bal + credit - resv >= reserve) {
        llog(LOG_DEBUG, "billing", "pre-auth OK acct=%s callee=%s plan=%lld bal=%lld credit=%lld reserved=%lld need=%lld",
             account_key, called, (long long)plan_id,
             (long long)bal, (long long)credit, (long long)resv, (long long)reserve);
        rc = NSBC_OK;
    } else {
        llog(LOG_WARN, "billing", "pre-auth DENY acct=%s callee=%s plan=%lld bal=%lld credit=%lld reserved=%lld need=%lld",
             account_key, called, (long long)plan_id,
             (long long)bal, (long long)credit, (long long)resv, (long long)reserve);
        rc = NSBC_PERM_DENIED;
    }

    /* 只缓存 NSBC_OK（FR-BILL-10：拒绝结论不缓存，充值后首呼立即放行） */
    if (rc == NSBC_OK) {
        char cache_key[192];
        snprintf(cache_key, sizeof(cache_key), "%zu:%s|%s|%d|%lld|%lld",
                 strlen(account_key), account_key, called, direction, (long long)plan_id, (long long)trunk_id);
        int i;
        /* 缓存写加锁；已存在的同 key 条目（含刚过期的）原地覆盖，避免重复堆积 */
        pthread_rwlock_wrlock(&b->lock);
        for (i = 0; i < b->preauth_cache_count; ++i)
            if (strcmp(b->preauth_cache[i].key, cache_key) == 0) break;
        if (i == b->preauth_cache_count) {
            if (b->preauth_cache_count >= PREAUTH_CACHE_MAX) {
                memmove(&b->preauth_cache[0], &b->preauth_cache[1],
                        (PREAUTH_CACHE_MAX - 1) * sizeof(b->preauth_cache[0]));
                b->preauth_cache_count = PREAUTH_CACHE_MAX - 1;
            }
            i = b->preauth_cache_count++;
        }
        strncpy(b->preauth_cache[i].key, cache_key, 127);
        b->preauth_cache[i].key[127] = '\0';
        b->preauth_cache[i].result = rc;
        b->preauth_cache[i].expires_ms = nsbc_now_ms() + 30000;
        pthread_rwlock_unlock(&b->lock);
    }
    return rc;
}

/* === 计费方向开关（billing.dir_mode）=== */
int bill_is_inbound_enabled(billing_t *b)
{
    return b ? b->inbound_enabled : 0;
}

void bill_set_inbound_enabled(billing_t *b, int on)
{
    if (!b) return;
    b->inbound_enabled = on ? 1 : 0;
}

/* =========================================================================
 * trunk_name → trunk_id 映射（Phase 1.5 L1）
 *
 * CDR 里 ev->trunk 是字符串，rate_plan_entries.trunk_id 是 int64。
 * billing_lookup_trunk_id 在 ANSWER/END 阶段调用，把 trunk name 转成 trunk_id
 * 让 rate_lookup_stair 匹配到 trunk 维度的费率条目。
 *
 * trunk_map_reload_json 接收 JSON 数组，格式：
 *   [{"name":"china_unicom","id":1},{"name":"telecom","id":2}]
 * 由 OAM trunk_map.reload 命令推，或 trunks.reload 自动同步。
 * ========================================================================= */
int64_t billing_lookup_trunk_id(billing_t *b, const char *trunk_name)
{
    if (!b || !trunk_name || !trunk_name[0]) return 0;
    pthread_rwlock_rdlock(&b->lock);
    for (int i = 0; i < BILL_TRUNK_MAP_MAX; ++i) {
        if (b->trunk_map[i].used && b->trunk_map[i].name[0]
            && strcmp(b->trunk_map[i].name, trunk_name) == 0) {
            int64_t id = b->trunk_map[i].id;
            pthread_rwlock_unlock(&b->lock);
            return id;
        }
    }
    pthread_rwlock_unlock(&b->lock);
    return 0;  /* 没找到 → trunk_id=0 "不限" 兜底 */
}

int trunk_map_reload_json(billing_t *b, const char *json)
{
    if (!b || !json) return NSBC_INVAL;

    pthread_rwlock_wrlock(&b->lock);

    /* 清空现有映射 */
    memset(b->trunk_map, 0, sizeof(b->trunk_map));

    /* 解析 JSON 数组：复用 ivr.h 公开的手写 JSON 工具
     * jarray_at(json, idx, &out_len) → 返回第 idx 个元素起始指针（数组越界返回 NULL）
     * 对每个 object 元素：jstr 取 name，jint 取 id */
    extern int jstr(const char *json, const char *key, char *dst, size_t cap);
    extern int jint(const char *json, const char *key, int dflt);
    extern const char *jarray_at(const char *json, int idx, size_t *out_len);

    int n = 0;
    for (int i = 0; i < BILL_TRUNK_MAP_MAX; ++i) {
        size_t elen = 0;
        const char *elem = jarray_at(json, i, &elen);
        if (!elem) break;  /* 数组越界或格式错 */

        /* 提取 name + id */
        char tname[64] = {0};
        jstr(elem, "name", tname, sizeof(tname));
        int tid = jint(elem, "id", 0);
        if (!tname[0] || tid <= 0) continue;

        b->trunk_map[n].used = 1;
        snprintf(b->trunk_map[n].name, sizeof(b->trunk_map[n].name), "%s", tname);
        b->trunk_map[n].id = (int64_t)tid;
        ++n;
    }

    pthread_rwlock_unlock(&b->lock);
    llog(LOG_INFO, "billing", "trunk_map.reload: loaded=%d entries", n);
    return NSBC_OK;
}

/* =========================================================================
 * Phase 2 L4v2+L4v3: 精确费率 reserve 双向维护 + L5: OVERDRAWN kill 门闩
 *
 * 由 main.c ticker_main 每 ~3s 调一次。
 *
 * L4v2 reserve 追加（normal case）：
 *   tick_lookup_tiers_locked → calc_stair_charge(billsec) → cumulative > resv->amount
 *   → a->reserved += delta; resv->amount = cumulative
 *
 * L4v3 reserve 收缩（费率变化时）：
 *   cumulative < resv->amount 且差值 > 安全 guard
 *   → a->reserved -= refund; resv->amount = cumulative
 *   guard = connect_fee + price_per_min_uc × BILL_RESERVE_WINDOW_SEC / 60
 *   安全窗口内不收缩（防 bill_inc_s 取整节奏抖动）。
 *   费率不变时 cumulative 单调递增 → 永远只追加不收缩。
 *
 * 保守模式（resv 无 called/trunk_id）：跳过 reserve 维护，只做 L5 检查。
 *
 * L5 OVERDRAWN 门闩：边沿检测 + 0.8 滞回防抖动。
 *   L4v3 收缩减小 reserved → available 增大 → 门闩复位自动生效。
 *
 * 锁序：内部只持 b->rwlock（wrlock），kill_list 释放锁后由外层处理。
 *       不碰 b2bua 任何锁——外层调 b2b_terminate_callid 时 billing 锁早已释放。
 *       已持 wrlock → 费率查找必须内联（tick_lookup_tiers_locked），
 *       不能调 rate_lookup_stair（后者内部自己拿 rdlock → 死锁）。
 *
 * 不变式：balance 永远只在 reserve/settle 里变。L4v2+L4v3 只动 reserved。
 * ========================================================================= */

/* 单次 tick 最多 kill 的 call_id 数（防御性上限）*/
#define BILL_KILL_LIST_MAX 256
#define BILL_KILL_RETRY_MS 30000ULL  /* OVERDRAWN 强杀重试间隔（通话未拆除前持续补发） */

/* L4v3 reserve 收缩安全窗口（秒）
 * 收缩 guard = connect_fee + 当前费率第一阶梯 × 本窗口。
 * 差值没超过 guard → 不收缩（费率没变，就是累积节奏问题）。*/
#define BILL_RESERVE_WINDOW_SEC  120

/* ---- 锁内费率查找（L4v2 tick 专用）----
 * 已持有 b->lock（wrlock），直接遍历 b->rates[]，**不嵌套 rate_lookup_stair**
 * （后者内部自己拿 rdlock → 死锁）。
 * 仅在预占槽没有锁定快照（旧槽）时兜底使用。
 * 过滤逻辑与 rate_lookup_stair 一致：
 *   1. 最长前缀匹配
 *   2. trunk_id 匹配（0 = 不限）
 *   3. 时段匹配（time_slot_match）
 * 输出按 tier_min_sec 升序 + precedence 降序排序。
 * 返回 n_tiers（0 = 没匹配，保守模式跳过 reserve 追加）。*/
static int tick_lookup_tiers_locked(billing_t *b, const char *called, size_t clen,
                                    int64_t trunk_id,
                                    const char *now_hhmm,
                                    rate_entry_t *tiers_out, int max_tiers)
{
    if (!b || !called || !tiers_out) return 0;
    if (max_tiers <= 0) return 0;
    /* clen 由调用方传入（resv->called_len — bill_resv_fill 时一次性算好，tick 零 strlen）*/

    /* 单趟：最长前缀 + 收集（与 stair_match_plan_locked 同构，历史槽兜底用）*/
    size_t best_prefix = 0;
    int n_out = 0;
    for (int i = 0; i < b->n_rates; ++i) {
        const rate_entry_t *e = &b->rates[i];
        size_t plen;

        if (!e->enabled) continue;
        plen = strlen(e->prefix);
        if (plen > clen || plen < best_prefix) continue;
        if (memcmp(e->prefix, called, plen) != 0) continue;
        if (plen > best_prefix) {
            best_prefix = plen;
            n_out = 0;
        }

        /* trunk_id 过滤：0 = 不限 */
        if (e->trunk_id != 0 && e->trunk_id != trunk_id) continue;
        /* 时段过滤 */
        if (!time_slot_match(e->time_from, e->time_to, e->weekdays, now_hhmm, -1))
            continue;

        if (n_out < max_tiers) tiers_out[n_out++] = *e;
    }

    /* 排序：tier_min_sec 升序 + precedence 降序 */
    stair_sort_tiers(tiers_out, n_out);

    return n_out;
}

/* billing_tick_internal — 遍历 resv + acct
 * kill_list_out: 输出 call_id 数组（由调用者分配）
 * kill_list_sz:  输出 kill 条目数
 * 返回值: NSBC_OK 正常；NSBC_INVAL b=NULL */
int billing_tick_internal(billing_t *b,
                          char kill_list_out[][CDR_CALLID_MAX], int *kill_list_sz)
{
    if (!b || !kill_list_out || !kill_list_sz) return NSBC_INVAL;
    *kill_list_sz = 0;

    if (!b->enabled) return NSBC_OK;  /* 开关关闭 → 空跑 */

    uint64_t now = nsbc_now_ms();
    pthread_rwlock_wrlock(&b->lock);

    /* --- L4v2+L4v3+L4v4: 精确费率 reserve 双向维护（批量模式）---
     *
     * L4v2 reserve 追加：cumulative > resv->amount → 追加差额
     * L4v3 reserve 收缩：cumulative < resv->amount 且差值 > 安全 guard → 释放差额
     * L4v4 批量优化：Pass 1 汇总 delta 到 per_acct_delta[acct_idx]，
     *               Pass 2 一次性更新 acct.reserved
     *               → acct.reserved 操作从 O(N_resv) 降到 O(N_acct)
     *
     * 不变式：balance 永远只在 reserve/settle 里变。L4 只动 reserved。
     * 保守模式兜底：resv 无 called/trunk_id → 跳过，仅做 L5 OVERDRAWN 检查 */
    char hhmm[8];
    {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        snprintf(hhmm, sizeof(hhmm), "%02d:%02d", tm.tm_hour, tm.tm_min);
    }

    int reserve_bumps = 0;
    int64_t total_bumped_uc = 0;
    int reserve_refunds = 0;
    int64_t total_refunded_uc = 0;
    int conservative_skipped = 0;  /* L4 保守模式跳过数（called 缺失或费率表没匹配）*/
    size_t n_acct = sizeof(b->accts) / sizeof(b->accts[0]);

    /* L4v4: per-account 汇总 delta —— 用 billing_t 预分配的 scratch 缓冲区，
     * 大小 = BILL_ACCT_MAX * 8，和 accts[] 同生命周期，tick 零 malloc。
     * 清零成本 O(N_acct)：20w × 8 = 1.6MB memset ≈ 40μs（CPU cache 友好，和锁持有开销持平）。
     * 绝大多数账户 delta=0，Pass 2 只遍历非零 ai。*/
    if (b->per_acct_delta)
        memset(b->per_acct_delta, 0, n_acct * sizeof(int64_t));
    else {
        pthread_rwlock_unlock(&b->lock);
        log_err("billing", "L4v4 tick: per_acct_delta scratch is NULL (init bug)");
        return NSBC_INVAL;
    }

    /* Pass 1: 遍历活跃预占槽，算 delta + 更新 resv->amount，汇总到 per_acct_delta */
    for (int32_t k = 0; k < b->resv_count; ++k) {
        resv_t *r = &b->resv[b->resv_active[k]];
        if (!r->answer_ms) continue;

        uint64_t alive_ms = now - r->answer_ms;
        int64_t billsec = (int64_t)(alive_ms / 1000);
        if (billsec <= r->last_bill_sec) continue;   // 没跨过 1s，跳过
        if (billsec < 0) billsec = 0;                // 防御性：单调时钟不该倒退
        r->last_bill_sec = billsec;

        /* Prefer the rate snapshot locked at ANSWER (FR-RATE-09). Only legacy
         * slots without a snapshot fall back to an inline lookup. */
        rate_entry_t tiers[8];
        int n_tiers = 0;
        if (r->has_rate) {
            if (r->n_tiers > 0) {
                memcpy(tiers, r->tiers, (size_t)r->n_tiers * sizeof(rate_entry_t));
                n_tiers = r->n_tiers;
            } else {
                tiers[0] = r->rate;
                n_tiers = 1;
            }
        } else {
            if (!r->called_len) { ++conservative_skipped; continue; }
            n_tiers = tick_lookup_tiers_locked(b, r->called, r->called_len,
                                               r->trunk_id, hhmm, tiers, 8);
            if (n_tiers <= 0) { ++conservative_skipped; continue; }
        }

        /* 累计应收 = calc_stair_charge(billsec) — 含 connect_fee（billsec > 0 时）*/
        int64_t cumulative = calc_stair_charge(tiers, n_tiers, (uint32_t)billsec);

        size_t ai = r->ai;
        if (ai >= n_acct) continue;

        if (cumulative > r->amount) {
            /* --- L4v2: reserve 追加（normal case）--- */
            int64_t delta = cumulative - r->amount;
            b->per_acct_delta[ai] += delta;
            r->amount = cumulative;
            ++reserve_bumps;
            total_bumped_uc += delta;

            llog(LOG_DEBUG, "billing",
                 "L4v2+ tick resv=%llu call=%s billsec=%lld cumul=%lld bump=%lld acct_idx=%zu",
                 (unsigned long long)r->id,
                 r->call_id[0] ? r->call_id : "-",
                 (long long)billsec, (long long)cumulative, (long long)delta, ai);

        } else if (cumulative < r->amount) {
            /* --- L4v3: reserve 收缩（仅费率变化时触发）---
             * 安全 guard = connect_fee + 当前费率第一阶梯 × BILL_RESERVE_WINDOW_SEC。*/
            int64_t guard = tiers[0].connect_fee_uc;
            if (tiers[0].unit_price_uc > 0) {
                int inc = tiers[0].bill_inc_s > 0 ? tiers[0].bill_inc_s : 60;
                int64_t cycles = (BILL_RESERVE_WINDOW_SEC + inc - 1) / inc;
                guard += tiers[0].unit_price_uc * cycles;
            } else {
                guard += tiers[0].price_per_min_uc * BILL_RESERVE_WINDOW_SEC / 60;
            }
            if (guard <= 0) guard = 1200000;  /* 兜底：1 元 / 2min */

            int64_t refund = r->amount - cumulative;
            if (refund <= guard) continue;  /* 没超出安全窗口，不动 */

            b->per_acct_delta[ai] -= refund;
            r->amount = cumulative;
            ++reserve_refunds;
            total_refunded_uc += refund;

            llog(LOG_DEBUG, "billing",
                 "L4v3- tick resv=%llu call=%s billsec=%lld cumul=%lld refund=%lld guard=%lld acct_idx=%zu",
                 (unsigned long long)r->id,
                 r->call_id[0] ? r->call_id : "-",
                 (long long)billsec, (long long)cumulative, (long long)refund,
                 (long long)guard, ai);
        }
        /* cumulative == resv->amount → 什么都不做 */
    }

    /* Pass 2: L4v4 批量更新 acct.reserved（一次性 per-account）
     * 只遍历活跃账户——原实现每次 tick 扫 20 万槽（30MB 缓存行），且全程持写锁。*/
    for (int32_t k = 0; k < b->acct_count; ++k) {
        int32_t ai = b->acct_active[k];
        int64_t d = b->per_acct_delta[ai];
        if (d == 0) continue;
        b->accts[ai].reserved += d;
    }

    /* --- L6: 悬挂预占兜底回收 ---
     * 预占槽只在 END 结算里释放。若 END 的 account_key/call_id 与 ANSWER 对不上
     * （中途改配置、话单丢失），槽和 a->reserved 会永久悬挂：账户余额看起来被
     * "锁死"，累积到 reserve 门槛后所有新呼叫 pre-auth DENY，且 4096 个槽耗尽后
     * ANSWER 再也预占不上。这里按 answer_ms 存活时长兜底回收（正常通话远达不到）。*/
    for (int32_t k = 0; k < b->resv_count; ) {
        resv_t *r = &b->resv[b->resv_active[k]];
        if (r->answer_ms == 0 || now - r->answer_ms <= BILL_RESV_STALE_MS) {
            ++k;
            continue;
        }
        {
            acct_t *a = &b->accts[r->ai];
            a->reserved -= r->amount;
        }
        llog(LOG_WARN, "billing",
             "stale reservation released resv=%llu call=%s acct=%s amount=%lld alive_ms=%llu",
             (unsigned long long)r->id,
             r->call_id[0] ? r->call_id : "-",
             b->accts[r->ai].key, (long long)r->amount,
             (unsigned long long)(now - r->answer_ms));
        resv_free_locked(b, r);
        /* resv_free_locked 与末尾交换 → 本位置已被新元素填充，k 不递增 */
    }

    if (reserve_bumps > 0 || reserve_refunds > 0 || conservative_skipped > 0) {
        llog(LOG_DEBUG, "billing",
             "L4v4 tick done bumps=%d(+%lld uc) refunds=%d(-%lld uc) conservative_skipped=%d active_accts=%d",
             reserve_bumps, (long long)total_bumped_uc,
             reserve_refunds, (long long)total_refunded_uc,
             conservative_skipped, (int)b->acct_count);
    }

    /* --- L5: OVERDRAWN kill 门闩（边沿检测 + 滞回防抖动）---
     * 遍历 accts[]，对每个账户：
     *   cond = balance - reserved < -(credit_limit + low_threshold_uc)
     *   触发：cond && !overdrawn_gate → gate=1 + 收集同账户所有活跃 call_id
     *   复位：balance - reserved >= -(credit + low) * 0.8 && gate → gate=0
     * 收集策略：不因 overdrawn_gate 或 256 容量上限而永久漏杀——
     *   - 已下发强杀的预占记录 kill_sent_ms，冷却 BILL_KILL_RETRY_MS 内不重复收集；
     *   - 名单满时剩余通话保持原状态，由下一 tick 优先收集未下发的（kill_sent_ms==0）；
     *   - 账户遍历起点按 kill_rr_cursor 轮转，避免排前的大账户长期挤占小账户名额。 */
    int n_acc = b->acct_count;
    int start_k = (n_acc > 0 && b->kill_rr_cursor >= 0 && b->kill_rr_cursor < n_acc)
                ? b->kill_rr_cursor : 0;
    for (int idx = 0; idx < n_acc; ++idx) {
        int32_t k = (int32_t)((start_k + idx) % n_acc);
        int32_t ai = b->acct_active[k];
        acct_t *a = &b->accts[ai];

        int64_t available = a->balance - a->reserved;
        /* kill threshold uses credit_limit ONLY; low_threshold_uc is an alert
         * threshold and must not extend overdraft (FR-BILL-05 / D-03). */
        int64_t overdraft_limit = -(a->credit_limit);

        if (available < overdraft_limit) {
            int was_gated = a->overdrawn_gate;
            a->overdrawn_gate = 1;
            int added = 0;

            if (*kill_list_sz < BILL_KILL_LIST_MAX) {
                for (int pass = 0; pass < 2; ++pass) {
                    for (int32_t rk = 0; rk < b->resv_count; ++rk) {
                        if (*kill_list_sz >= BILL_KILL_LIST_MAX) break;
                        resv_t *r = &b->resv[b->resv_active[rk]];
                        if (r->ai != (size_t)ai || !r->call_id[0]) continue;
                        /* pass 0 只收从未下发过的；pass 1 收超过重试冷却期的 */
                        if (pass == 0 && r->kill_sent_ms != 0) continue;
                        if (pass == 1 && (r->kill_sent_ms == 0 ||
                            now - r->kill_sent_ms < BILL_KILL_RETRY_MS)) continue;

                        int dup = 0;
                        for (int dk = 0; dk < *kill_list_sz; ++dk) {
                            if (strcmp(kill_list_out[dk], r->call_id) == 0) { dup = 1; break; }
                        }
                        if (dup) continue;

                        strncpy(kill_list_out[*kill_list_sz], r->call_id,
                                CDR_CALLID_MAX - 1);
                        kill_list_out[*kill_list_sz][CDR_CALLID_MAX - 1] = '\0';
                        ++*kill_list_sz;
                        r->kill_sent_ms = now;
                        ++added;
                    }
                }
            }

            if (!was_gated || added > 0) {
                llog(was_gated ? LOG_DEBUG : LOG_WARN, "billing",
                     "OVERDRAWN gate=ON acct=%s avail=%lld limit=%lld → kill %d calls",
                     a->key, (long long)available, (long long)overdraft_limit, added);
            }
        } else if (a->overdrawn_gate) {
            /* 余额恢复 —— 滞回：avail >= limit * 0.8 时复位门闩 */
            int64_t reset_bar = (int64_t)(overdraft_limit * 0.8);
            if (available >= reset_bar) {
                a->overdrawn_gate = 0;
                llog(LOG_INFO, "billing",
                     "OVERDRAWN gate=OFF acct=%s avail=%lld reset_bar=%lld",
                     a->key, (long long)available, (long long)reset_bar);
            }
        }
    }
    if (n_acc > 0) b->kill_rr_cursor = (start_k + 1) % n_acc;

    pthread_rwlock_unlock(&b->lock);
    return NSBC_OK;
}

/*
    Author:       鏉庢旦 (Li Hao)
    Company:      涓婃捣瀹佸崼淇℃伅鎶€鏈湁闄愬叕鍙?(Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
