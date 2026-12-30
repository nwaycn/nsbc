/* ============================================================================
 * Unit test: Billing/Rating module（计费内核）
 *
 * 覆盖（与当前 rating.h API 对齐）：
 *   1. rate_lookup：最长前缀匹配 / disabled 费率跳过
 *   2. rate_upsert：唯一键 (prefix, rate_plan_id) / rate_delete / rate_clear_plan
 *   3. rate_lookup_stair：费率组优先，无命中回退全局（plan_id=0）
 *   4. rate_quote / calc_stair_charge：charge = unit_price_uc × ceil(billsec/step)
 *      （6 秒 / 60 秒步长；unit_price_uc=0 历史行回退分钟价；min_bill_s 兜底）
 *   5. account_open / account_topup / account_balance：账户 CRUD
 *   6. bill_reserve → bill_resv_snapshot → bill_resv_quote → bill_settle_ex 全流程
 *   7. 结算幂等：按 (account, call_id, start_ms) 精确匹配；重复结算返回 NOENT
 *   8. account_reload_json：upsert-only；活跃预占下不覆盖 balance（不丢账）
 *   9. billing_pre_auth：未配置 / 费率未命中 / 余额不足 / 通过
 *  10. billing_lookup_trunk_id + bill_is_inbound_enabled：中继映射与方向开关
 *  11. 并发 rwlock：8 reader + 1 writer 不阻塞不 crash
 *
 * Build:  make check
 * ========================================================================== */

#include "rating.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <inttypes.h>

/* ---- 辅助：注册单条费率（prefix + 费率组 + 每周期单价 + 步长）---- */
static void add_rate(billing_t *b, const char *prefix, int64_t plan_id,
                     int64_t unit_price_uc, int bill_inc_s)
{
    rate_entry_t e;
    memset(&e, 0, sizeof(e));
    e.enabled = 1;
    e.unit_price_uc = unit_price_uc;
    e.bill_inc_s = bill_inc_s;
    e.rate_plan_id = plan_id;
    snprintf(e.prefix, sizeof(e.prefix), "%s", prefix);
    assert(rate_upsert(b, &e) == NSBC_OK);
}

/* ---- 测试 1: rate_lookup 最长前缀匹配 ----
 * 0.0.0.0/0 不允许做费率，这里验证 44 < 4420 < 44207 的层级命中。 */
static void test_rate_longest_prefix(void)
{
    billing_t *b = NULL;
    assert(bill_create(&b) == NSBC_OK);
    assert(b != NULL);

    add_rate(b, "44",    0, 1000000, 60);   /* 1.00 元/分钟 */
    add_rate(b, "4420",  0, 2000000, 60);   /* 2.00 元/分钟 */
    add_rate(b, "44207", 0, 5000000, 60);   /* 5.00 元/分钟 */

    rate_entry_t out;
    memset(&out, 0, sizeof(out));
    /* 44207123456 → 最长前缀 44207 → 5 元 */
    assert(rate_lookup(b, "44207123456", &out) == NSBC_OK);
    assert(out.unit_price_uc == 5000000);

    /* 44201234567 → 最长前缀 4420 → 2 元 */
    assert(rate_lookup(b, "44201234567", &out) == NSBC_OK);
    assert(out.unit_price_uc == 2000000);

    /* 44123456789 → 最长前缀 44 → 1 元 */
    assert(rate_lookup(b, "44123456789", &out) == NSBC_OK);
    assert(out.unit_price_uc == 1000000);

    /* 无前缀命中 → NOENT */
    assert(rate_lookup(b, "12345678901", &out) == NSBC_NOENT);

    bill_destroy(b);
    puts("  [PASS] rate_lookup 最长前缀匹配: 44207/4420/44 正确命中");
}

/* ---- 测试 2: disabled 费率被跳过，回落到下一个最长启用前缀 ---- */
static void test_rate_skip_disabled(void)
{
    billing_t *b = NULL;
    assert(bill_create(&b) == NSBC_OK);

    add_rate(b, "44", 0, 1000000, 60);

    rate_entry_t e;
    memset(&e, 0, sizeof(e));
    e.enabled = 0;                 /* 显式禁用：即使前缀更长也不能命中 */
    e.unit_price_uc = 2000000;
    e.bill_inc_s = 60;
    snprintf(e.prefix, sizeof(e.prefix), "%s", "4420");
    assert(rate_upsert(b, &e) == NSBC_OK);

    rate_entry_t out;
    memset(&out, 0, sizeof(out));
    assert(rate_lookup(b, "44201234567", &out) == NSBC_OK);
    assert(out.unit_price_uc == 1000000);   /* 回落到 44 / 1 元 */

    bill_destroy(b);
    puts("  [PASS] disabled 费率跳过，回落到下一个最长启用前缀");
}

/* ---- 测试 3: 唯一键 (prefix, rate_plan_id) / 删除 / 按维度清空 ---- */
static void test_rate_upsert_key_and_delete(void)
{
    billing_t *b = NULL;
    assert(bill_create(&b) == NSBC_OK);

    add_rate(b, "44", 0, 1000000, 60);
    add_rate(b, "44", 7, 3000000, 60);       /* 同前缀不同费率组：允许共存 */
    assert(bill_rate_count(b) == 2);

    /* 同 (prefix, plan) 二次 upsert = 覆盖更新，不新增条目 */
    add_rate(b, "44", 0, 9000000, 60);
    assert(bill_rate_count(b) == 2);
    /* 注意：rate_lookup 不看 plan 维度（等价"任一计划"），这里用 stair 精确查 plan=0 */
    {
        rate_entry_t tiers[8];
        int n = 0;
        assert(rate_lookup_stair(b, "44123456789", 0, 0, "12:00", NULL,
                                 tiers, &n, 8, 0) == NSBC_OK);
        assert(n >= 1 && tiers[0].unit_price_uc == 9000000);
        /* plan=7 的条目未被覆盖 */
        n = 0;
        assert(rate_lookup_stair(b, "44123456789", 0, 7, "12:00", NULL,
                                 tiers, &n, 8, 0) == NSBC_OK);
        assert(tiers[0].unit_price_uc == 3000000);
    }

    /* 非法条目：步长必须 > 0（0 表示未配置，拒绝）*/
    {
        rate_entry_t bad;
        memset(&bad, 0, sizeof(bad));
        bad.enabled = 1;
        bad.unit_price_uc = 1000000;
        bad.bill_inc_s = 0;
        snprintf(bad.prefix, sizeof(bad.prefix), "%s", "55");
        assert(rate_upsert(b, &bad) == NSBC_INVAL);
    }

    /* 按 (prefix, plan) 删除：只删 plan=7 的那条 */
    assert(rate_delete(b, "44", 7) == NSBC_OK);
    assert(bill_rate_count(b) == 1);
    assert(rate_delete(b, "44", 7) == NSBC_NOENT);

    /* 全量 reload 前清空：plan<0 只清费率组条目，全局条目保留 */
    add_rate(b, "4420", 7, 5000000, 60);
    rate_clear_plan(b, -1);
    assert(bill_rate_count(b) == 1);         /* 只剩全局 "44" */

    /* plan=0 只清全局条目 */
    rate_clear_plan(b, 0);
    assert(bill_rate_count(b) == 0);

    bill_destroy(b);
    puts("  [PASS] rate_upsert 唯一键(prefix,plan) / rate_delete / rate_clear_plan");
}

/* ---- 测试 4: rate_lookup_stair 费率组优先 + 全局兜底 ---- */
static void test_rate_lookup_stair_plan_priority(void)
{
    billing_t *b = NULL;
    assert(bill_create(&b) == NSBC_OK);

    add_rate(b, "44",    0, 1000000, 60);    /* 全局 */
    add_rate(b, "44",    7, 3000000, 60);    /* 费率组 7 的短前缀 */
    add_rate(b, "4420",  7, 5000000, 60);    /* 费率组 7 的长前缀 */

    rate_entry_t tiers[8];
    int n = 0;

    /* 组内最长前缀优先 */
    assert(rate_lookup_stair(b, "44201234567", 0, 7, "12:00", NULL,
                             tiers, &n, 8, 0) == NSBC_OK);
    assert(n >= 1 && tiers[0].unit_price_uc == 5000000);

    /* 组内命中 "44" 时优先于全局 "44"（组条目优先，不合并取最长） */
    assert(rate_lookup_stair(b, "44123456789", 0, 7, "12:00", NULL,
                             tiers, &n, 8, 0) == NSBC_OK);
    assert(tiers[0].unit_price_uc == 3000000);

    /* 该组无任何命中 → 回退全局 plan_id=0 */
    assert(rate_lookup_stair(b, "44123456789", 0, 9, "12:00", NULL,
                             tiers, &n, 8, 0) == NSBC_OK);
    assert(tiers[0].unit_price_uc == 1000000);

    /* 全局也无命中 → NOENT */
    assert(rate_lookup_stair(b, "999", 0, 7, "12:00", NULL,
                             tiers, &n, 8, 0) == NSBC_NOENT);

    bill_destroy(b);
    puts("  [PASS] rate_lookup_stair: 费率组优先 + 全局兜底");
}

/* ---- 测试 5: 计费公式 charge = unit_price_uc × ceil(billsec/step) ---- */
static void test_rate_quote_formula(void)
{
    rate_entry_t r;
    rate_quote_t q;

    /* 60 秒步长：90 秒 → 2 个周期 */
    memset(&r, 0, sizeof(r));
    r.enabled = 1;
    r.bill_inc_s = 60;
    r.unit_price_uc = 1000000;
    snprintf(r.prefix, sizeof(r.prefix), "%s", "44");
    assert(rate_quote(&r, 90, &q) == NSBC_OK);
    assert(q.billsec_charged == 120);
    assert(q.cycles == 2);
    assert(q.charge_uc == 2000000);
    assert(q.unit_price_uc == 1000000);
    assert(q.bill_inc_s == 60);
    assert(strcmp(q.prefix, "44") == 0);

    /* 6 秒步长：13 秒 → 18 秒 → 3 个周期 */
    r.bill_inc_s = 6;
    r.unit_price_uc = 100000;
    assert(rate_quote(&r, 13, &q) == NSBC_OK);
    assert(q.billsec_charged == 18);
    assert(q.cycles == 3);
    assert(q.charge_uc == 300000);

    /* min_bill_s 兜底：5 秒按 30 秒计（30/6 = 5 个周期）*/
    r.min_bill_s = 30;
    assert(rate_quote(&r, 5, &q) == NSBC_OK);
    assert(q.billsec_charged == 30);
    assert(q.cycles == 5);
    assert(q.charge_uc == 500000);

    /* 未接通（billsec=0）→ 0 元、0 周期 */
    assert(rate_quote(&r, 0, &q) == NSBC_OK);
    assert(q.charge_uc == 0);
    assert(q.cycles == 0);

    /* 历史行 unit_price_uc=0 → 回退分钟价（唯一允许除法路径）*/
    memset(&r, 0, sizeof(r));
    r.enabled = 1;
    r.bill_inc_s = 60;
    r.price_per_min_uc = 600000;
    snprintf(r.prefix, sizeof(r.prefix), "%s", "44");
    assert(rate_quote(&r, 90, &q) == NSBC_OK);
    assert(q.billsec_charged == 120);
    assert(q.charge_uc == 1200000);          /* 600000 × 120 / 60 */

    /* calc_stair_charge 与 rate_quote 单阶梯结果一致 */
    {
        rate_entry_t t = r;
        t.unit_price_uc = 1000000;
        assert(calc_stair_charge(&t, 1, 90) == 2000000);
    }

    puts("  [PASS] rate_quote: 周期×单价 / 6-60 秒步长 / min_bill / 分钟价回退");
}

/* ---- 测试 6: 账户 CRUD ---- */
static void test_account_crud(void)
{
    billing_t *b = NULL;
    assert(bill_create(&b) == NSBC_OK);

    /* 不存在的账户查余额 → NOENT */
    int64_t bal = -99, resv = -99;
    assert(account_balance(b, "alice", &bal, &resv) == NSBC_NOENT);

    /* 开户 10 元 */
    assert(account_open(b, "alice", 10000000, 0) == NSBC_OK);
    assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
    assert(bal == 10000000);
    assert(resv == 0);

    /* 充值 +5 元 */
    assert(account_topup(b, "alice", 5000000) == NSBC_OK);
    assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
    assert(bal == 15000000);

    /* 负 delta = 扣款 */
    assert(account_topup(b, "alice", -3000000) == NSBC_OK);
    assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
    assert(bal == 12000000);

    /* 重复开户 = 覆盖余额（accounts.reload / OAM open 语义）*/
    assert(account_open(b, "alice", 10000000, 0) == NSBC_OK);
    assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
    assert(bal == 10000000);

    /* 不存在的账户 topup → NOENT */
    assert(account_topup(b, "bob", 1000000) == NSBC_NOENT);

    /* 透支额度参与可用额度：credit_limit=1 元时可预占 10.5 元 */
    assert(account_open(b, "carol", 0, 1000000) == NSBC_OK);
    {
        uint64_t rid = 0;
        assert(bill_reserve(b, "carol", 500000, "c-1", &rid) == NSBC_OK);
        assert(bill_release(b, rid) == NSBC_OK);
    }

    bill_destroy(b);
    puts("  [PASS] account_open/topup/balance: CRUD 全流程");
}

/* ---- 测试 7: reserve → snapshot → quote → settle 全流程 ---- */
static void test_bill_reserve_settle(void)
{
    billing_t *b = NULL;
    assert(bill_create(&b) == NSBC_OK);

    assert(account_open(b, "alice", 10000000, 0) == NSBC_OK);   /* 10 元 */
    add_rate(b, "44", 0, 1000000, 60);                          /* 1 元/分钟 */

    rate_entry_t tiers[8];
    int n = 0;
    assert(rate_lookup_stair(b, "44123456789", 0, 0, "12:00", NULL,
                             tiers, &n, 8, 0) == NSBC_OK);
    assert(n >= 1);

    /* ANSWER：保守预占 4 元（2 分钟费用 × 2）*/
    uint64_t resv_id = 0;
    assert(bill_reserve(b, "alice", 4000000, "call-1", &resv_id) == NSBC_OK);
    assert(resv_id > 0);

    int64_t bal = 0, resv = 0;
    assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
    assert(bal == 10000000);
    assert(resv == 4000000);

    /* 锁存费率快照（start_ms 是账本幂等键的一部分）*/
    assert(bill_resv_snapshot(b, resv_id, "44123456789", 0, 12345,
                              tiers, n) == NSBC_OK);

    /* END 之前可读快照报价：90 秒 → 2 个周期 → 2 元 */
    rate_quote_t q;
    memset(&q, 0, sizeof(q));
    assert(bill_resv_quote(b, "alice", "call-1", 12345, 90, &q) == NSBC_OK);
    assert(q.charge_uc == 2000000);
    assert(q.cycles == 2);

    /* END 结算：预占转实收 */
    memset(&q, 0, sizeof(q));
    assert(bill_settle_ex(b, "alice", "call-1", 12345, 90, &q) == NSBC_OK);
    assert(q.charge_uc == 2000000);
    assert(q.cycles == 2);
    assert(q.bill_inc_s == 60);
    assert(q.unit_price_uc == 1000000);
    assert(strcmp(q.prefix, "44") == 0);

    assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
    assert(bal == 8000000);        /* 10 - 2 */
    assert(resv == 0);             /* 预占释放 */

    /* 重复结算（同一 call）→ 找不到预占槽，不重复扣费 */
    assert(bill_settle_ex(b, "alice", "call-1", 12345, 90, &q) == NSBC_NOENT);
    assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
    assert(bal == 8000000);

    /* 未配置快照的旧槽：settle 成功但按 0 计费（不重查费率）*/
    {
        uint64_t rid2 = 0;
        assert(bill_reserve(b, "alice", 1000000, "call-2", &rid2) == NSBC_OK);
        memset(&q, 0, sizeof(q));
        assert(bill_settle_ex(b, "alice", "call-2", 0, 60, &q) == NSBC_OK);
        assert(q.charge_uc == 0);
        assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
        assert(bal == 8000000);
        assert(resv == 0);
    }

    bill_destroy(b);
    puts("  [PASS] bill_reserve → snapshot → quote → settle: 预占→结算，多退少补");
}

/* ---- 测试 8: 结算幂等键 (call_id + start_ms) ---- */
static void test_settle_idempotency_key(void)
{
    billing_t *b = NULL;
    assert(bill_create(&b) == NSBC_OK);

    assert(account_open(b, "alice", 10000000, 0) == NSBC_OK);
    add_rate(b, "44", 0, 1000000, 60);

    rate_entry_t tiers[8];
    int n = 0;
    assert(rate_lookup_stair(b, "44123456789", 0, 0, "12:00", NULL,
                             tiers, &n, 8, 0) == NSBC_OK);

    /* 同一个 Call-ID 的两个实例：start_ms 不同 → 只结算匹配实例 */
    uint64_t rid_a = 0, rid_b = 0;
    assert(bill_reserve(b, "alice", 1000000, "same-callid", &rid_a) == NSBC_OK);
    assert(bill_resv_snapshot(b, rid_a, "44123456789", 0, 111, tiers, n) == NSBC_OK);
    assert(bill_reserve(b, "alice", 1000000, "same-callid", &rid_b) == NSBC_OK);
    assert(bill_resv_snapshot(b, rid_b, "44123456789", 0, 222, tiers, n) == NSBC_OK);

    rate_quote_t q;
    memset(&q, 0, sizeof(q));

    /* start_ms=333 不属于任何实例 → 不结算（防止 Call-ID 复用串单）*/
    assert(bill_settle_ex(b, "alice", "same-callid", 333, 60, &q) == NSBC_NOENT);

    /* 精确命中 111 → 60 秒 = 1 个周期 = 1 元 */
    assert(bill_settle_ex(b, "alice", "same-callid", 111, 60, &q) == NSBC_OK);
    assert(q.charge_uc == 1000000);

    /* 再结算 222 → 仍然能找到（两个预占槽独立）*/
    assert(bill_settle_ex(b, "alice", "same-callid", 222, 30, &q) == NSBC_OK);
    assert(q.charge_uc == 1000000);   /* 30 秒不足 1 周期，仍按 1 分钟计 */

    int64_t bal = 0, resv = 0;
    assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
    assert(bal == 8000000);
    assert(resv == 0);

    /* 释放：重复释放 NOENT */
    {
        uint64_t rid = 0;
        assert(bill_reserve(b, "alice", 500000, NULL, &rid) == NSBC_OK);
        assert(bill_release(b, rid) == NSBC_OK);
        assert(bill_release(b, rid) == NSBC_NOENT);
        assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
        assert(resv == 0);
    }

    bill_destroy(b);
    puts("  [PASS] 结算幂等键: call_id + start_ms 精确匹配，Call-ID 复用不串单");
}

/* ---- 测试 9: account_reload_json upsert-only + 活跃预占窗口保护 ----
 *
 * 关键：reload 只覆盖 balance，不动 reserved；且
 *   1) 有活跃预占（reserved>0）时不覆盖 balance（C 侧内存最新）
 *   2) 最近 5 秒内刚 settle 过也不覆盖（DB 写入可能还没落）
 *   3) JSON 里没有的账户不删除（upsert-only）
 */
static void test_account_reload_json(void)
{
    billing_t *b = NULL;
    assert(bill_create(&b) == NSBC_OK);

    /* 无预占：balance 正常被 DB 值覆盖 */
    assert(account_open(b, "alice", 100, 0) == NSBC_OK);
    const char *json_200 =
        "[{\"account_key\":\"alice\",\"balance_uc\":200,\"credit_limit_uc\":0}]";
    assert(account_reload_json(b, json_200) == NSBC_OK);
    int64_t bal = -99, resv = -99;
    assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
    assert(bal == 200);
    assert(resv == 0);

    /* upsert-only：JSON 没有 bob 也不删除 bob */
    assert(account_open(b, "bob", 50, 0) == NSBC_OK);
    assert(account_reload_json(b, json_200) == NSBC_OK);
    assert(account_balance(b, "bob", &bal, &resv) == NSBC_OK);
    assert(bal == 50);

    /* 活跃预占：balance 不被覆盖（避免 reload 把在途通话的扣费抹掉）*/
    assert(account_open(b, "dave", 10000000, 0) == NSBC_OK);
    uint64_t rid = 0;
    assert(bill_reserve(b, "dave", 1000000, "d-1", &rid) == NSBC_OK);
    const char *json_dave =
        "[{\"account_key\":\"dave\",\"balance_uc\":99999999,\"credit_limit_uc\":0}]";
    assert(account_reload_json(b, json_dave) == NSBC_OK);
    assert(account_balance(b, "dave", &bal, &resv) == NSBC_OK);
    assert(bal == 10000000);      /* 未被 DB 值覆盖 */
    assert(resv == 1000000);      /* 预占保留，settle 仍可结算 */
    assert(bill_settle_ex(b, "dave", "d-1", 0, 60, NULL) == NSBC_OK);
    assert(account_balance(b, "dave", &bal, &resv) == NSBC_OK);
    assert(resv == 0);

    /* 空数组 → no-op */
    assert(account_reload_json(b, "[]") == NSBC_OK);
    assert(account_balance(b, "alice", &bal, &resv) == NSBC_OK);
    assert(bal == 200);

    /* 坏条目（缺 key / 空 key）skip，好条目正常 upsert */
    {
        const char *mixed =
            "["
            "{\"balance_uc\":1,\"credit_limit_uc\":0},"
            "{\"account_key\":\"erin\",\"balance_uc\":300,\"credit_limit_uc\":0},"
            "{\"account_key\":\"\",\"balance_uc\":400,\"credit_limit_uc\":0}"
            "]";
        assert(account_reload_json(b, mixed) == NSBC_OK);
        assert(account_balance(b, "erin", &bal, NULL) == NSBC_OK);
        assert(bal == 300);
        assert(account_balance(b, "", &bal, NULL) == NSBC_NOENT);
    }

    /* 超长 account_key 截断不 crash */
    {
        char long_key[256];
        char json[512];
        memset(long_key, 'K', sizeof(long_key) - 1);
        long_key[sizeof(long_key) - 1] = '\0';
        snprintf(json, sizeof(json),
                 "[{\"account_key\":\"%s\",\"balance_uc\":1000,\"credit_limit_uc\":0}]",
                 long_key);
        assert(account_reload_json(b, json) == NSBC_OK);
        assert(bill_account_count(b) >= 1);
    }

    bill_destroy(b);
    puts("  [PASS] account_reload_json: upsert-only + 活跃预占下 balance 不被覆盖");
}

/* ---- 测试 10: billing_pre_auth（未配置 / 无费率 / 余额不足 / 通过）---- */
static void test_billing_pre_auth(void)
{
    billing_t *b = NULL;
    assert(bill_create(&b) == NSBC_OK);

    add_rate(b, "44", 0, 1000000, 60);    /* 1 元/分钟 */

    /* 未配置计费账户 → NOENT（调用方按严格口径拒绝）*/
    assert(billing_pre_auth(b, "", 0, "44100000001", 0, 1) == NSBC_NOENT);
    assert(billing_pre_auth(b, NULL, 0, "44100000001", 0, 1) == NSBC_NOENT);

    /* 账户存在但费率未命中 → NOENT */
    assert(account_open(b, "acct-norate", 10000000, 0) == NSBC_OK);
    assert(billing_pre_auth(b, "acct-norate", 0, "12345", 0, 1) == NSBC_NOENT);

    /* 余额不足：need = 2 分钟费用 2 元 × 2 = 4 元 > 0.1 元 */
    assert(account_open(b, "acct-poor", 100000, 0) == NSBC_OK);
    assert(billing_pre_auth(b, "acct-poor", 0, "44100000002", 0, 1) == NSBC_PERM_DENIED);

    /* 余额充足 → OK（10 元 >= 4 元）*/
    assert(account_open(b, "acct-ok", 10000000, 0) == NSBC_OK);
    assert(billing_pre_auth(b, "acct-ok", 1, "44100000003", 0, 1) == NSBC_OK);

    /* 通过结论会被缓存（30s）；拒绝结论不缓存 —— 充值后同组合应立即放行 */
    assert(account_open(b, "acct-late", 0, 0) == NSBC_OK);
    assert(billing_pre_auth(b, "acct-late", 0, "44100000004", 0, 1) == NSBC_PERM_DENIED);
    assert(account_topup(b, "acct-late", 10000000) == NSBC_OK);
    assert(billing_pre_auth(b, "acct-late", 0, "44100000004", 0, 1) == NSBC_OK);

    bill_destroy(b);
    puts("  [PASS] billing_pre_auth: 未配置/无费率/余额不足拒绝，充值后立即放行");
}

/* ---- 测试 11: 中继映射 + 计费方向开关 ---- */
static void test_trunk_map_and_dir_flag(void)
{
    billing_t *b = NULL;
    assert(bill_create(&b) == NSBC_OK);

    assert(billing_lookup_trunk_id(b, "china_unicom") == 0);

    const char *json =
        "[{\"name\":\"china_unicom\",\"id\":1},{\"name\":\"telecom\",\"id\":2}]";
    assert(trunk_map_reload_json(b, json) == NSBC_OK);
    assert(billing_lookup_trunk_id(b, "china_unicom") == 1);
    assert(billing_lookup_trunk_id(b, "telecom") == 2);
    assert(billing_lookup_trunk_id(b, "unknown") == 0);

    /* 方向开关：默认 outbound_only（0），可热切 inbound_too（1）*/
    assert(bill_is_inbound_enabled(b) == 0);
    bill_set_inbound_enabled(b, 1);
    assert(bill_is_inbound_enabled(b) == 1);
    bill_set_inbound_enabled(b, 0);
    assert(bill_is_inbound_enabled(b) == 0);

    /* billing.enabled 总闸默认关闭 */
    assert(bill_is_enabled(b) == 0);
    bill_set_enabled(b, 1);
    assert(bill_is_enabled(b) == 1);

    bill_destroy(b);
    puts("  [PASS] trunk_map / bill_is_inbound_enabled / bill_is_enabled");
}

/* ---- 测试 12: 并发 rate_lookup（rdlock）不阻塞 writer（wrlock）---- */
static volatile int g_readers_ok = 1;
static billing_t *g_bill = NULL;

static void *rate_reader(void *arg)
{
    (void)arg;
    for (int i = 0; i < 20000; ++i) {
        rate_entry_t out;
        memset(&out, 0, sizeof(out));
        if (rate_lookup(g_bill, "44123456789", &out) != NSBC_OK)
            g_readers_ok = 0;
    }
    return NULL;
}

static void *rate_writer(void *arg)
{
    (void)arg;
    for (int i = 0; i < 100; ++i) {
        rate_entry_t e;
        memset(&e, 0, sizeof(e));
        e.enabled = 1;
        e.unit_price_uc = 1000000 + i;
        e.bill_inc_s = 60;
        snprintf(e.prefix, sizeof(e.prefix), "%s", "44");
        rate_upsert(g_bill, &e);
    }
    return NULL;
}

static void test_concurrent_read_write(void)
{
    assert(bill_create(&g_bill) == NSBC_OK);
    add_rate(g_bill, "44", 0, 1000000, 60);

    pthread_t readers[8], writer;
    for (int i = 0; i < 8; ++i) pthread_create(&readers[i], NULL, rate_reader, NULL);
    pthread_create(&writer, NULL, rate_writer, NULL);
    for (int i = 0; i < 8; ++i) pthread_join(readers[i], NULL);
    pthread_join(writer, NULL);

    assert(g_readers_ok);
    assert(bill_rate_count(g_bill) == 1);   /* 同 (prefix,plan) 覆盖更新 */

    bill_destroy(g_bill);
    g_bill = NULL;
    puts("  [PASS] 并发 8 reader + 1 writer: rwlock 读零阻塞，无 crash");
}

int main(void)
{
    puts("=== Billing/Rating module unit tests ===");
    test_rate_longest_prefix();
    test_rate_skip_disabled();
    test_rate_upsert_key_and_delete();
    test_rate_lookup_stair_plan_priority();
    test_rate_quote_formula();
    test_account_crud();
    test_bill_reserve_settle();
    test_settle_idempotency_key();
    test_account_reload_json();
    test_billing_pre_auth();
    test_trunk_map_and_dir_flag();
    test_concurrent_read_write();
    puts("ALL billing tests PASSED\n");
    return 0;
}
