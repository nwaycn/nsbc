//! 财务报表聚合查询（需求 V1.2 §4 / §7.1）。
//!
//! 口径（强制）：
//!   - CDR 收入 = `SUM(charge_uc) WHERE billsec > 0`
//!   - 账本收入 = `-SUM(amount_uc) WHERE tx_type='call_charge'`
//!   - 金额一律微元 `int64`，后端不做除法（前端按元 4 位展示）
//!   - 时间左闭右开 `[from_ms, to_ms)`，时区 `Asia/Shanghai`
//!   - 中继维度按「计费归属腿」聚合（§4.4 优先级 CASE 的 SQL 等价实现），
//!     一笔 `charge_uc` 只归一个分组，禁止入/出两侧各算一次
//!
//! 只在 `db` 模块内部使用；路由层通过 `Db::report_*` 收口调用。

use serde::Serialize;
use sqlx::{Any, Pool};

use super::builder::{bind_as_ex, bind_scalar_ex, SqlParam};
use super::dialect::fix_ph;

/// Asia/Shanghai 固定 +08:00（无夏令时）。
pub const TZ_OFFSET_MS: i64 = 8 * 3600 * 1000;
pub const TIMEZONE: &str = "Asia/Shanghai";

/// 报表筛选条件（时间窗以外的维度；时间范围由调用方按窗口拼）。
#[derive(Clone, Debug, Default)]
pub struct ReportFilter {
    pub from_ms: i64,
    pub to_ms: i64,
    pub account_keys: Vec<String>,
    /// 来源方向：只接受 inbound / outbound（§4.1）
    pub dir: Option<String>,
    /// 入/出中继（含历史回推行，实现为「新列段 OR 历史回推段」）
    pub trunk_ins: Vec<String>,
    pub trunk_outs: Vec<String>,
    /// 规则 id；0 = 未命中规则（COALESCE(rule_id,0)）
    pub rule_ids: Vec<i64>,
}

/// WHERE 片段收集器（只拼静态片段，值全部绑定）。
struct W {
    clauses: Vec<String>,
    params: Vec<SqlParam>,
}

impl W {
    fn new() -> Self {
        Self { clauses: Vec::new(), params: Vec::new() }
    }
    fn raw(&mut self, clause: &str) -> &mut Self {
        self.clauses.push(clause.to_string());
        self
    }
    fn eq_i64(&mut self, col: &str, v: i64) -> &mut Self {
        self.clauses.push(format!("{} = ?", col));
        self.params.push(SqlParam::I64(v));
        self
    }
    fn gte(&mut self, col: &str, v: i64) -> &mut Self {
        self.clauses.push(format!("{} >= ?", col));
        self.params.push(SqlParam::I64(v));
        self
    }
    fn lt(&mut self, col: &str, v: i64) -> &mut Self {
        self.clauses.push(format!("{} < ?", col));
        self.params.push(SqlParam::I64(v));
        self
    }
    fn in_text(&mut self, col: &str, vals: &[String]) -> &mut Self {
        if vals.is_empty() {
            return self;
        }
        let ph = vec!["?"; vals.len()].join(",");
        self.clauses.push(format!("{} IN ({})", col, ph));
        for v in vals {
            self.params.push(SqlParam::Text(v.clone()));
        }
        self
    }
    fn in_i64(&mut self, expr: &str, vals: &[i64]) -> &mut Self {
        if vals.is_empty() {
            return self;
        }
        let ph = vec!["?"; vals.len()].join(",");
        self.clauses.push(format!("{} IN ({})", expr, ph));
        for v in vals {
            self.params.push(SqlParam::I64(*v));
        }
        self
    }
    fn render(&self) -> String {
        if self.clauses.is_empty() {
            String::new()
        } else {
            format!(" WHERE {}", self.clauses.join(" AND "))
        }
    }
}

/// CDR 时间窗 + 维度筛选（不含 billsec 条件）。
fn cdr_where(f: &ReportFilter, from: i64, to: i64) -> W {
    let mut w = W::new();
    w.gte("start_ms", from).lt("start_ms", to);
    apply_cdr_filters(&mut w, f);
    w
}

/// 维度筛选（时间范围之外的部分，summary 的 5 个窗口共用）。
fn apply_cdr_filters(w: &mut W, f: &ReportFilter) {
    if !f.account_keys.is_empty() {
        w.in_text("account_key", &f.account_keys);
    }
    if let Some(d) = &f.dir {
        w.clauses.push("dir = ?".to_string());
        w.params.push(SqlParam::Text(d.clone()));
    }
    // 入中继：新列段 OR 历史回推段（dir 常量，走 idx_cdr_trunk_ms）
    push_trunk(w, &f.trunk_ins, true);
    push_trunk(w, &f.trunk_outs, false);
    if !f.rule_ids.is_empty() {
        w.in_i64("COALESCE(rule_id, 0)", &f.rule_ids);
    }
}

fn push_trunk(w: &mut W, vals: &[String], inbound: bool) {
    if vals.is_empty() {
        return;
    }
    let (col, other, hist_dir) = if inbound {
        ("trunk_in", "trunk_out", "inbound")
    } else {
        ("trunk_out", "trunk_in", "outbound")
    };
    let frag = format!(
        "(({col} = ? AND {other} IS NULL) OR ({col} IS NULL AND {other} IS NULL \
          AND trunk = ? AND dir = '{hist}'))",
        col = col,
        other = other,
        hist = hist_dir
    );
    let parts: Vec<String> = vals.iter().map(|_| frag.clone()).collect();
    w.clauses.push(format!("({})", parts.join(" OR ")));
    for v in vals {
        w.params.push(SqlParam::Text(v.clone()));
        w.params.push(SqlParam::Text(v.clone()));
    }
}

/// 跨后端 `SUM(int)` → i64（PG 的 SUM(bigint) 是 numeric，必须显式转 BIGINT）。
fn sum_i64(expr: &str, backend: &str) -> String {
    match backend {
        "postgres" => format!("CAST(COALESCE(SUM({}), 0) AS BIGINT)", expr),
        "mysql" => format!("CAST(COALESCE(SUM({}), 0) AS SIGNED)", expr),
        _ => format!("CAST(COALESCE(SUM({}), 0) AS INTEGER)", expr),
    }
}

/// `created_at`（TEXT，格式随后端不同）→ epoch 毫秒（D-22）。
fn created_ms(backend: &str) -> &'static str {
    match backend {
        "postgres" => "(EXTRACT(EPOCH FROM b.created_at::timestamptz) * 1000)",
        "mysql" => "(UNIX_TIMESTAMP(b.created_at) * 1000)",
        _ => "(CAST(strftime('%s', b.created_at) AS INTEGER) * 1000)",
    }
}

// ---------------------------------------------------------------------------
// 时间窗（绝对窗，基于当前时钟，与 from_ms/to_ms 无关 —— §4.1 / D-9）
// ---------------------------------------------------------------------------

#[derive(Clone, Copy, Debug, Default)]
pub struct Range {
    pub from_ms: i64,
    pub to_ms: i64,
}

#[derive(Clone, Copy, Debug, Default)]
pub struct Windows {
    pub today: Range,
    pub yesterday: Range,
    pub week: Range,
    pub month: Range,
}

fn days_from_civil(y: i64, m: i64, d: i64) -> i64 {
    let y = y - if m <= 2 { 1 } else { 0 };
    let era = if y >= 0 { y } else { y - 399 } / 400;
    let yoe = y - era * 400;
    let mp = (m + 9) % 12;
    let doy = (153 * mp + 2) / 5 + d - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    era * 146_097 + doe - 719_468
}

fn civil_from_days(z: i64) -> (i64, i64, i64) {
    let z = z + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = z - era * 146_097;
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    (y + if m <= 2 { 1 } else { 0 }, m, d)
}

/// 计算 today / yesterday / week（周一起始）/ month 的绝对毫秒窗。
pub fn windows(now_ms: i64) -> Windows {
    let local = now_ms + TZ_OFFSET_MS;
    let day_ms = 86_400_000i64;
    let days = local.div_euclid(day_ms);
    let day_start = |d: i64| Range { from_ms: d * day_ms - TZ_OFFSET_MS, to_ms: (d + 1) * day_ms - TZ_OFFSET_MS };
    // 1970-01-01 是周四 → (days + 3) % 7 = 0 表示周一
    let monday_offset = (days + 3).rem_euclid(7);
    let (y, mo, _) = civil_from_days(days);
    let month_first = days_from_civil(y, mo, 1);
    let (ny, nm) = if mo == 12 { (y + 1, 1) } else { (y, mo + 1) };
    let month_next = days_from_civil(ny, nm, 1);
    Windows {
        today: day_start(days),
        yesterday: day_start(days - 1),
        week: Range { from_ms: (days - monday_offset) * day_ms - TZ_OFFSET_MS,
                      to_ms: (days - monday_offset + 7) * day_ms - TZ_OFFSET_MS },
        month: Range { from_ms: month_first * day_ms - TZ_OFFSET_MS,
                       to_ms: month_next * day_ms - TZ_OFFSET_MS },
    }
}

// ---------------------------------------------------------------------------
// 输出结构
// ---------------------------------------------------------------------------

#[derive(Clone, Debug, Default, Serialize)]
pub struct WindowStat {
    pub from_ms: i64,
    pub to_ms: i64,
    pub revenue_uc: i64,
    pub answered_calls: i64,
    pub billsec_sum: i64,
}

#[derive(Debug, Serialize)]
pub struct Summary {
    pub timezone: &'static str,
    pub total: WindowStat,
    pub today: WindowStat,
    pub yesterday: WindowStat,
    pub week: WindowStat,
    pub month: WindowStat,
}

#[derive(Debug, Serialize)]
pub struct TrendPoint {
    pub date: String,
    pub revenue_uc: i64,
    pub answered_calls: i64,
    pub billsec_sum: i64,
}

#[derive(Debug, Serialize)]
pub struct TrunkRankRow {
    pub trunk_name: Option<String>,
    /// inbound / outbound / unknown（未知组只出现在入向 Tab 末行）
    pub trunk_dir: String,
    pub total_calls: i64,
    pub answered_calls: i64,
    pub billsec_sum: i64,
    pub revenue_uc: i64,
}

#[derive(Debug, Serialize)]
pub struct RuleRankRow {
    pub rule_id: i64,
    pub rule_name: Option<String>,
    pub match_expr: Option<String>,
    pub total_calls: i64,
    pub answered_calls: i64,
    pub billsec_sum: i64,
    pub revenue_uc: i64,
}

#[derive(Debug, Serialize)]
pub struct AccountRankRow {
    pub account_key: Option<String>,
    pub display_name: Option<String>,
    pub balance_current_uc: i64,
    pub revenue_uc: i64,
    /// 充值净额（P0 #14 修复前可能为负）
    pub topup_uc: i64,
    pub refund_uc: i64,
    /// 调账（当前恒为负：负=调减 / 正=调增）
    pub adjust_uc: i64,
}

#[derive(Debug, Serialize)]
pub struct RatePlanRankRow {
    pub rate_plan_id: i64,
    pub plan_name: Option<String>,
    pub matched_prefix: Option<String>,
    pub dir: Option<String>,
    pub cycles_sum: i64,
    pub revenue_uc: i64,
}

#[derive(Debug, Serialize)]
pub struct Reconcile {
    pub cdr_revenue_uc: i64,
    pub ledger_revenue_uc: i64,
    pub diff_uc: i64,
    pub time_basis: &'static str,
    /// 优先级 4/5：真正回推到具体中继的行数
    pub estimated_trunk_calls: i64,
    /// 优先级 1/6/7：方向不明/无中继名的行数
    pub unknown_trunk_calls: i64,
    /// 全表 start_ms 为 NULL 的行数（数据质量指标，不受时间范围限制）
    pub unparsed_time_rows: i64,
}

// ---------------------------------------------------------------------------
// 查询实现
// ---------------------------------------------------------------------------

async fn window_stat(
    pool: &Pool<Any>,
    backend: &str,
    f: &ReportFilter,
    r: Range,
) -> Result<WindowStat, sqlx::Error> {
    let mut w = cdr_where(f, r.from_ms, r.to_ms);
    w.raw("billsec > 0");
    let sql = fix_ph(
        &format!(
            "SELECT {rev}, COUNT(*), {bs} FROM cdr{w}",
            rev = sum_i64("charge_uc", backend),
            bs = sum_i64("billsec", backend),
            w = w.render()
        ),
        backend,
    );
    let (revenue_uc, answered_calls, billsec_sum): (i64, i64, i64) =
        bind_as_ex(&sql, &w.params).fetch_one(pool).await?;
    Ok(WindowStat { from_ms: r.from_ms, to_ms: r.to_ms, revenue_uc, answered_calls, billsec_sum })
}

/// 收入汇总：6 条各自带时间边界的查询（每条都命中 `cdr(start_ms)` 或维度索引，
/// 不做无 WHERE 的全表扫；允许的 (b) 方案见 §7.1）。
pub async fn summary(
    pool: &Pool<Any>,
    backend: &str,
    f: &ReportFilter,
    now_ms: i64,
) -> Result<Summary, sqlx::Error> {
    let w = windows(now_ms);
    Ok(Summary {
        timezone: TIMEZONE,
        total: window_stat(pool, backend, f, Range { from_ms: f.from_ms, to_ms: f.to_ms }).await?,
        today: window_stat(pool, backend, f, w.today).await?,
        yesterday: window_stat(pool, backend, f, w.yesterday).await?,
        week: window_stat(pool, backend, f, w.week).await?,
        month: window_stat(pool, backend, f, w.month).await?,
    })
}

pub async fn trend(
    pool: &Pool<Any>,
    backend: &str,
    f: &ReportFilter,
) -> Result<Vec<TrendPoint>, sqlx::Error> {
    let day_expr: &'static str = match backend {
        "postgres" => "to_char(to_timestamp(start_ms / 1000.0) + interval '8 hours', 'YYYY-MM-DD')",
        "mysql" => "DATE_FORMAT(FROM_UNIXTIME(start_ms / 1000) + INTERVAL 8 HOUR, '%Y-%m-%d')",
        _ => "strftime('%Y-%m-%d', start_ms / 1000, 'unixepoch', '+8 hours')",
    };
    let w = cdr_where(f, f.from_ms, f.to_ms);
    let sql = fix_ph(
        &format!(
            "SELECT {day} AS d, {rev} AS revenue_uc, \
                    {ans} AS answered_calls, {bs} AS billsec_sum \
             FROM cdr{w} GROUP BY {day} ORDER BY {day}",
            day = day_expr,
            rev = sum_i64("CASE WHEN billsec > 0 THEN charge_uc ELSE 0 END", backend),
            ans = sum_i64("CASE WHEN billsec > 0 THEN 1 ELSE 0 END", backend),
            bs = sum_i64("billsec", backend),
            w = w.render()
        ),
        backend,
    );
    let rows: Vec<(String, i64, i64, i64)> = bind_as_ex(&sql, &w.params).fetch_all(pool).await?;
    Ok(rows
        .into_iter()
        .map(|(date, revenue_uc, answered_calls, billsec_sum)| TrendPoint {
            date,
            revenue_uc,
            answered_calls,
            billsec_sum,
        })
        .collect())
}

/// 中继消费排行：每方向各 Top N（`trunk_dir` 必填，§7.1 / D-13）。
/// 新列段 + 历史回推段 `UNION ALL`；未知组只含优先级 7 且只在入向追加末行。
pub async fn trunk_ranking(
    pool: &Pool<Any>,
    backend: &str,
    f: &ReportFilter,
    trunk_dir: &str,
    limit: i64,
    sort_by: &str,
    sort_dir: &str,
) -> Result<Vec<TrunkRankRow>, sqlx::Error> {
    let inbound = trunk_dir == "inbound";
    let (col, other, hist_dir) = if inbound {
        ("trunk_in", "trunk_out", "inbound")
    } else {
        ("trunk_out", "trunk_in", "outbound")
    };
    let w = cdr_where(f, f.from_ms, f.to_ms);
    let base = w.render();
    let order_col = match sort_by {
        "answered_calls" => "answered_calls",
        "billsec_sum" => "billsec_sum",
        _ => "revenue_uc",
    };
    let dir_sql = if sort_dir.eq_ignore_ascii_case("asc") { "ASC" } else { "DESC" };
    let metrics = format!(
        "COUNT(*) AS total_calls, \
         {ans} AS answered_calls, {bs} AS billsec_sum, {rev} AS revenue_uc",
        ans = sum_i64("CASE WHEN billsec > 0 THEN 1 ELSE 0 END", backend),
        bs = sum_i64("billsec", backend),
        rev = sum_i64("CASE WHEN billsec > 0 THEN charge_uc ELSE 0 END", backend),
    );
    let sql = format!(
        "SELECT * FROM ( \
           SELECT {col} AS trunk_name, '{dir}' AS trunk_dir, {metrics} \
             FROM cdr {base} AND {col} IS NOT NULL AND {other} IS NULL \
            GROUP BY {col} \
           UNION ALL \
           SELECT trunk AS trunk_name, '{dir}' AS trunk_dir, {metrics} \
             FROM cdr {base} AND {col} IS NULL AND {other} IS NULL \
              AND trunk IS NOT NULL AND trunk <> '' AND dir = '{hist}' \
            GROUP BY trunk \
         ) t ORDER BY {order_col} {sd}, trunk_name ASC LIMIT ?",
        col = col,
        dir = trunk_dir,
        hist = hist_dir,
        metrics = metrics,
        base = base,
        order_col = order_col,
        sd = dir_sql,
    );
    let sql = fix_ph(&sql, backend);
    // ⚠ base（`WHERE ...`）在 UNION ALL 的两段里各出现一次，占位符也是两套，
    //   必须把同一组筛选参数绑两遍，否则参数个数与 `?` 不符（SQLite 直接报错）。
    let mut params: Vec<SqlParam> = Vec::with_capacity(w.params.len() * 2 + 1);
    params.extend_from_slice(&w.params);
    params.extend_from_slice(&w.params);
    params.push(SqlParam::I64(limit.max(1)));
    let rows: Vec<(Option<String>, String, i64, i64, i64, i64)> =
        bind_as_ex(&sql, &params).fetch_all(pool).await?;
    let mut out: Vec<TrunkRankRow> = rows
        .into_iter()
        .map(|(trunk_name, trunk_dir, total_calls, answered_calls, billsec_sum, revenue_uc)| {
            TrunkRankRow { trunk_name, trunk_dir, total_calls, answered_calls, billsec_sum, revenue_uc }
        })
        .collect();

    // 未知组（只含优先级 7：trunk_in/trunk_out/trunk 三空且 bill_inbound=1）→ 入向末行
    if inbound {
        let mut w7 = cdr_where(f, f.from_ms, f.to_ms);
        w7.raw("trunk_in IS NULL AND trunk_out IS NULL AND trunk IS NULL AND bill_inbound = 1");
        let sql7 = fix_ph(
            &format!(
                "SELECT COUNT(*), {ans}, {bs}, {rev} FROM cdr{w7}",
                ans = sum_i64("CASE WHEN billsec > 0 THEN 1 ELSE 0 END", backend),
                bs = sum_i64("billsec", backend),
                rev = sum_i64("CASE WHEN billsec > 0 THEN charge_uc ELSE 0 END", backend),
                w7 = w7.render()
            ),
            backend,
        );
        let (total_calls, answered_calls, billsec_sum, revenue_uc): (i64, i64, i64, i64) =
            bind_as_ex(&sql7, &w7.params).fetch_one(pool).await?;
        if total_calls > 0 {
            out.push(TrunkRankRow {
                trunk_name: None,
                trunk_dir: "unknown".into(),
                total_calls,
                answered_calls,
                billsec_sum,
                revenue_uc,
            });
        }
    }
    Ok(out)
}

pub async fn rule_ranking(
    pool: &Pool<Any>,
    backend: &str,
    f: &ReportFilter,
    limit: i64,
) -> Result<Vec<RuleRankRow>, sqlx::Error> {
    let w = cdr_where(f, f.from_ms, f.to_ms);
    let sql = fix_ph(
        &format!(
            "SELECT COALESCE(rule_id, 0) AS rid, COUNT(*), {ans}, {bs}, {rev} \
             FROM cdr{w} GROUP BY COALESCE(rule_id, 0) \
             ORDER BY {rev} DESC LIMIT ?",
            ans = sum_i64("CASE WHEN billsec > 0 THEN 1 ELSE 0 END", backend),
            bs = sum_i64("billsec", backend),
            rev = sum_i64("CASE WHEN billsec > 0 THEN charge_uc ELSE 0 END", backend),
            w = w.render()
        ),
        backend,
    );
    let mut params = w.params.clone();
    params.push(SqlParam::I64(limit.max(1)));
    let rows: Vec<(i64, i64, i64, i64, i64)> = bind_as_ex(&sql, &params).fetch_all(pool).await?;

    // 规则名 / 匹配式映射（配置小表，一次全量拉取；已删规则 → None → 前端显示 规则#id）
    let mut rules: std::collections::HashMap<i64, (String, Option<String>)> =
        std::collections::HashMap::new();
    if let Ok(list) = bind_as_ex::<(i64, String, Option<String>)>(
        &fix_ph("SELECT id, name, match_expr FROM dialplan_rules", backend),
        &[],
    )
    .fetch_all(pool)
    .await
    {
        for (id, name, expr) in list {
            rules.insert(id, (name, expr));
        }
    }

    Ok(rows
        .into_iter()
        .map(|(rid, total_calls, answered_calls, billsec_sum, revenue_uc)| {
            let (rule_name, match_expr) = if rid == 0 {
                (Some("未命中规则".to_string()), None)
            } else {
                match rules.get(&rid) {
                    Some((n, e)) => (Some(n.clone()), e.clone()),
                    None => (None, None),
                }
            };
            RuleRankRow { rule_id: rid, rule_name, match_expr, total_calls, answered_calls, billsec_sum, revenue_uc }
        })
        .collect())
}

pub async fn account_ranking(
    pool: &Pool<Any>,
    backend: &str,
    f: &ReportFilter,
    limit: i64,
) -> Result<Vec<AccountRankRow>, sqlx::Error> {
    // ① CDR 口径收入排行
    let mut w = cdr_where(f, f.from_ms, f.to_ms);
    w.raw("account_key IS NOT NULL");
    let sql = fix_ph(
        &format!(
            "SELECT account_key, {rev}, COUNT(*) FROM cdr{w} \
             GROUP BY account_key ORDER BY {rev} DESC LIMIT ?",
            rev = sum_i64("CASE WHEN billsec > 0 THEN charge_uc ELSE 0 END", backend),
            w = w.render()
        ),
        backend,
    );
    let mut params = w.params.clone();
    params.push(SqlParam::I64(limit.max(1)));
    let rows: Vec<(String, i64, i64)> = bind_as_ex(&sql, &params).fetch_all(pool).await?;

    // ② 账本三列（created_at 转 epoch 毫秒，D-22）
    let mut wl = W::new();
    wl.clauses.push(format!("{} >= ?", created_ms(backend)));
    wl.params.push(SqlParam::I64(f.from_ms));
    wl.clauses.push(format!("{} < ?", created_ms(backend)));
    wl.params.push(SqlParam::I64(f.to_ms));
    if !f.account_keys.is_empty() {
        wl.in_text("a.account_key", &f.account_keys);
    }
    let sql_ledger = fix_ph(
        &format!(
            "SELECT a.account_key, \
                    {topup} AS topup_uc, {refund} AS refund_uc, {adjust} AS adjust_uc \
             FROM billing_transactions b JOIN accounts a ON a.id = b.account_id \
             {w} GROUP BY a.account_key",
            topup = sum_i64("CASE WHEN b.tx_type = 'topup' THEN b.amount_uc ELSE 0 END", backend),
            refund = sum_i64("CASE WHEN b.tx_type = 'refund' THEN b.amount_uc ELSE 0 END", backend),
            adjust = sum_i64("CASE WHEN b.tx_type = 'credit_adjust' THEN b.amount_uc ELSE 0 END", backend),
            w = wl.render()
        ),
        backend,
    );
    let ledger: Vec<(String, i64, i64, i64)> =
        bind_as_ex(&sql_ledger, &wl.params).fetch_all(pool).await.unwrap_or_default();
    let mut ledger_map: std::collections::HashMap<String, (i64, i64, i64)> =
        std::collections::HashMap::new();
    for (k, t, r, a) in ledger {
        ledger_map.insert(k, (t, r, a));
    }

    // ③ 当前余额 + 账户名（accounts.display_name 由迁移补齐）
    let mut acct_map: std::collections::HashMap<String, (Option<String>, i64)> =
        std::collections::HashMap::new();
    if let Ok(list) = bind_as_ex::<(String, Option<String>, i64)>(
        &fix_ph("SELECT account_key, display_name, balance_uc FROM accounts", backend),
        &[],
    )
    .fetch_all(pool)
    .await
    {
        for (k, name, bal) in list {
            acct_map.insert(k, (name, bal));
        }
    }

    Ok(rows
        .into_iter()
        .map(|(key, revenue_uc, _calls)| {
            let (display_name, balance_current_uc) = acct_map
                .get(&key)
                .cloned()
                .unwrap_or((None, 0));
            let (topup_uc, refund_uc, adjust_uc) =
                ledger_map.get(&key).copied().unwrap_or((0, 0, 0));
            AccountRankRow {
                account_key: Some(key),
                display_name,
                balance_current_uc,
                revenue_uc,
                topup_uc,
                refund_uc,
                adjust_uc,
            }
        })
        .collect())
}

pub async fn rate_plan_ranking(
    pool: &Pool<Any>,
    backend: &str,
    f: &ReportFilter,
    limit: i64,
) -> Result<Vec<RatePlanRankRow>, sqlx::Error> {
    let mut w = cdr_where(f, f.from_ms, f.to_ms);
    w.raw("billsec > 0 AND rate_plan_id IS NOT NULL");
    let sql = fix_ph(
        &format!(
            "SELECT rate_plan_id, matched_prefix, dir, {cyc}, {rev} \
             FROM cdr{w} GROUP BY rate_plan_id, matched_prefix, dir \
             ORDER BY {rev} DESC LIMIT ?",
            cyc = sum_i64("cycles", backend),
            rev = sum_i64("charge_uc", backend),
            w = w.render()
        ),
        backend,
    );
    let mut params = w.params.clone();
    params.push(SqlParam::I64(limit.max(1)));
    let rows: Vec<(i64, Option<String>, Option<String>, i64, i64)> =
        bind_as_ex(&sql, &params).fetch_all(pool).await?;

    let mut plans: std::collections::HashMap<i64, String> = std::collections::HashMap::new();
    if let Ok(list) = bind_as_ex::<(i64, String)>(
        &fix_ph("SELECT id, name FROM rate_plans", backend),
        &[],
    )
    .fetch_all(pool)
    .await
    {
        for (id, name) in list {
            plans.insert(id, name);
        }
    }

    Ok(rows
        .into_iter()
        .map(|(rate_plan_id, matched_prefix, dir, cycles_sum, revenue_uc)| RatePlanRankRow {
            rate_plan_id,
            plan_name: plans.get(&rate_plan_id).cloned().or_else(|| {
                if rate_plan_id == 0 { None } else { Some(format!("费率组#{}", rate_plan_id)) }
            }),
            matched_prefix,
            dir,
            cycles_sum,
            revenue_uc,
        })
        .collect())
}

pub async fn reconcile(
    pool: &Pool<Any>,
    backend: &str,
    f: &ReportFilter,
) -> Result<Reconcile, sqlx::Error> {
    // ① CDR 收入
    let mut w = cdr_where(f, f.from_ms, f.to_ms);
    w.raw("billsec > 0");
    let sql_cdr = fix_ph(
        &format!("SELECT {} FROM cdr{}", sum_i64("charge_uc", backend), w.render()),
        backend,
    );
    let cdr_revenue_uc: i64 = bind_scalar_ex(&sql_cdr, &w.params).fetch_one(pool).await?;

    // ② 账本收入（call_charge 恒为负 → 取反）
    let sql_ledger = fix_ph(
        &format!(
            "SELECT {} FROM billing_transactions \
             WHERE tx_type = 'call_charge' AND call_start_ms >= ? AND call_start_ms < ?",
            sum_i64("amount_uc", backend)
        ),
        backend,
    );
    let ledger_sum: i64 = bind_scalar_ex(
        &sql_ledger,
        &[SqlParam::I64(f.from_ms), SqlParam::I64(f.to_ms)],
    )
    .fetch_one(pool)
    .await?;
    let ledger_revenue_uc = -ledger_sum;

    // ③ estimated（优先级 4/5：真正回推到具体中继）
    let mut we = cdr_where(f, f.from_ms, f.to_ms);
    we.raw("trunk_in IS NULL AND trunk_out IS NULL AND trunk <> '' \
            AND dir IN ('inbound','outbound')");
    let sql_e = fix_ph(&format!("SELECT COUNT(*) FROM cdr{}", we.render()), backend);
    let estimated_trunk_calls: i64 = bind_scalar_ex(&sql_e, &we.params).fetch_one(pool).await?;

    // ④ unknown（优先级 1/6/7，含 trunk=''）
    let mut wu = cdr_where(f, f.from_ms, f.to_ms);
    wu.raw(
        "((trunk_in IS NOT NULL AND trunk_out IS NOT NULL) \
          OR (trunk_in IS NULL AND trunk_out IS NULL \
              AND (trunk = '' OR (trunk IS NOT NULL \
                   AND (dir IS NULL OR dir NOT IN ('inbound','outbound'))))) \
          OR (trunk_in IS NULL AND trunk_out IS NULL AND trunk IS NULL AND bill_inbound = 1))",
    );
    let sql_u = fix_ph(&format!("SELECT COUNT(*) FROM cdr{}", wu.render()), backend);
    let unknown_trunk_calls: i64 = bind_scalar_ex(&sql_u, &wu.params).fetch_one(pool).await?;

    // ⑤ unparsed（全表，不加时间条件）
    let sql_p = fix_ph("SELECT COUNT(*) FROM cdr WHERE start_ms IS NULL", backend);
    let unparsed_time_rows: i64 = bind_scalar_ex::<i64>(&sql_p, &[]).fetch_one(pool).await?;

    Ok(Reconcile {
        cdr_revenue_uc,
        ledger_revenue_uc,
        diff_uc: cdr_revenue_uc - ledger_revenue_uc,
        time_basis: "call_start_ms",
        estimated_trunk_calls,
        unknown_trunk_calls,
        unparsed_time_rows,
    })
}
