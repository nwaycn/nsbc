//! 费率表、费率方案、计费账户账本与安全黑白名单/策略 CRUD（从 db/mod.rs 拆出）。

use super::dialect::{bool_i64, default_true, fix_ph, strip_returning};
use super::Db;

// ================ rate_tables structs ================

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct RateTable {
    pub id:               i64,
    pub prefix:           String,
    pub name:             String,
    /// 每计费周期（bill_inc_s 秒）单价 — 计费权威字段
    pub unit_price_uc:    i64,
    /// 仅展示 / 兼容；unit_price_uc=0 的历史行才回退分钟价
    pub price_per_min_uc: i64,
    pub rate_plan_id:     i64,
    pub connect_fee_uc:   i64,
    pub bill_inc_s:       i64,
    pub min_bill_s:       i64,
    pub initial_s:        i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:          i64,
    /// 适用方向：0=呼入呼出通用 / 1=仅呼出 / 2=仅呼入
    #[serde(default)]
    pub direction:        i64,
    pub description:      String,
    pub created_at:       String,
    pub updated_at:       String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RateTableCreate {
    pub prefix:           String,
    #[serde(default)]
    pub name:             String,
    #[serde(default)]
    pub unit_price_uc:    i64,
    #[serde(default)]
    pub price_per_min_uc: i64,
    #[serde(default)]
    pub rate_plan_id:     i64,
    #[serde(default)]
    pub connect_fee_uc:   i64,
    #[serde(default = "default_1i64")]
    pub bill_inc_s:       i64,
    #[serde(default)]
    pub min_bill_s:       i64,
    #[serde(default)]
    pub initial_s:        i64,
    #[serde(default = "default_true")]
    pub enabled:          bool,
    /// 适用方向：0=通用 / 1=仅呼出 / 2=仅呼入
    #[serde(default)]
    pub direction:        i64,
    #[serde(default)]
    pub description:      String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RateTableUpdate {
    pub prefix:           Option<String>,
    pub name:             Option<String>,
    pub unit_price_uc:    Option<i64>,
    pub price_per_min_uc: Option<i64>,
    pub rate_plan_id:     Option<i64>,
    pub connect_fee_uc:   Option<i64>,
    pub bill_inc_s:       Option<i64>,
    pub min_bill_s:       Option<i64>,
    pub initial_s:        Option<i64>,
    pub enabled:          Option<bool>,
    pub direction:        Option<i64>,
    pub description:      Option<String>,
}

fn default_1i64() -> i64 { 1 }

// ================ security_blacklist structs (NIP 3-layer fence + deny/allow dual mode) ================

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct SecurityBlacklist {
    pub id:         i64,
    pub kind:       String,   // 'deny' | 'allow'
    pub rule_type:  String,   // 'ip_cidr' | 'ua' | 'called_prefix' | 'caller_prefix'
    pub value:      String,
    pub comment:    String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:    i64,
    pub created_at: String,
    pub updated_at: String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SecurityBlacklistCreate {
    #[serde(default = "default_deny")]
    pub kind:       String,   // default deny
    /// Frontend submits "type", DB column is rule_type, dual-name compatibility
    #[serde(rename = "type", alias = "rule_type")]
    pub rule_type:  String,
    pub value:      String,
    #[serde(default)]
    pub comment:    String,
    #[serde(default = "default_true")]
    pub enabled:    bool,
}

fn default_deny() -> String { "deny".into() }

/// Only comments/enabled may be changed (changing value = delete + re-add, avoids unique constraint semantics)
#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SecurityBlacklistUpdate {
    pub comment: Option<String>,
    pub enabled: Option<bool>,
}

// ================ security_config structs (global fence configuration) ================

#[derive(Debug, Clone, Default, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct SecurityConfig {
    pub fence_mode:       i64,  // 1=security, 0=performance
    pub method_blocked:   i64,  // bitmap (1<<(method-1))
    // fail2ban 5-dimension config (aligns with C side security.c g_cfg)
    pub auto_ban:             i64, // 1=on (default), 0=off
    pub authfail_threshold:   i64, // auth failure count threshold within window, default 5
    pub authfail_window_s:    i64, // time window in seconds, default 60
    pub ban_duration_s:       i64, // base ban duration in seconds (progressive ban baseline), default 3600
    pub ratelimit_regs:       i64, // REGISTER pure frequency threshold, default 20/60s
    pub ratelimit_window_s:   i64, // ratelimit window seconds, default 60
    // INVITE 速率限制（可选, 默认 0=不限制, aligns with C side g_cfg）
    pub ratelimit_invites:         i64, // 全局 INVITE CPS 上限, 0=关闭
    pub ratelimit_invites_active:  i64, // 活动 INVITE 并发上限, 0=关闭
}

// ================ accounts structs ================

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct Account {
    pub id:              i64,
    pub tenant_id:       i64,
    pub account_key:     String,
    pub balance_uc:      i64,
    pub credit_limit_uc: i64,
    pub description:     String,
    pub created_at:       String,
    pub updated_at:       String,
    pub account_type:    String,
    pub rate_plan_id:    Option<i64>,
    pub low_threshold_uc: i64,
    /// 账户名称（仅展示用；计费与 C 侧匹配一律用 account_key）
    #[serde(default)]
    pub display_name:    String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct AccountCreate {
    #[serde(default = "default_one_i64")]
    pub tenant_id:       i64,
    pub account_key:     String,
    #[serde(default)]
    pub balance_uc:      i64,
    #[serde(default)]
    pub credit_limit_uc: i64,
    #[serde(default)]
    pub description:     String,
    #[serde(default = "default_account_type")]
    pub account_type:    String,
    #[serde(default)]
    pub rate_plan_id:    Option<i64>,
    #[serde(default)]
    pub low_threshold_uc: i64,
    /// 账户名称：拨号规则 / 中继选账户时显示，便于区分多个账户
    #[serde(default)]
    pub display_name:    String,
}
fn default_one_i64() -> i64 { 1 }
fn default_account_type() -> String { "extension".to_string() }

// ================ rate_plans / rate_plan_entries / trunk_rate_overrides / billing_transactions structs ================

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct RatePlan {
    pub id:          i64,
    pub tenant_id:   i64,
    pub name:        String,
    pub description: String,
    pub enabled:     i64,
    pub created_at:   String,
    pub updated_at:   String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
pub struct RatePlanCreate {
    #[serde(default = "default_one_i64")]
    pub tenant_id:   i64,
    pub name:        String,
    #[serde(default)]
    pub description: String,
    #[serde(default = "default_true")]
    pub enabled:     bool,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RatePlanUpdate {
    pub name:        Option<String>,
    pub description: Option<String>,
    pub enabled:     Option<bool>,
}

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct RatePlanEntry {
    pub id:              i64,
    pub plan_id:         i64,
    pub prefix:          String,
    pub trunk_id:        Option<i64>,
    pub enabled:         i64,
    pub time_from:       Option<String>,
    pub time_to:         Option<String>,
    pub weekdays:        Option<String>,
    pub tier_min_sec:    i64,
    pub tier_max_sec:    Option<i64>,
    /// 每计费周期（bill_inc_s 秒）单价 — 计费权威字段
    pub unit_price_uc:   i64,
    pub price_per_min_uc: i64,
    pub bill_inc_s:      i64,
    pub min_bill_s:      i64,
    pub connect_fee_uc:  i64,
    pub precedence:      i64,
    /// 适用方向：0=通用 / 1=仅呼出 / 2=仅呼入
    #[serde(default)]
    pub direction:       i64,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
pub struct RatePlanEntryCreate {
    pub plan_id:          i64,
    pub prefix:           String,
    #[serde(default)]
    pub trunk_id:         Option<i64>,
    #[serde(default = "default_true")]
    pub enabled:          bool,
    #[serde(default)]
    pub time_from:        Option<String>,
    #[serde(default)]
    pub time_to:          Option<String>,
    #[serde(default)]
    pub weekdays:         Option<String>,
    #[serde(default)]
    pub tier_min_sec:     i64,
    #[serde(default)]
    pub tier_max_sec:     Option<i64>,
    #[serde(default)]
    pub unit_price_uc:    i64,
    pub price_per_min_uc: i64,
    #[serde(default = "default_60i64")]
    pub bill_inc_s:       i64,
    #[serde(default = "default_60i64")]
    pub min_bill_s:       i64,
    #[serde(default)]
    pub connect_fee_uc:   i64,
    #[serde(default)]
    pub precedence:       i64,
    /// 适用方向：0=通用 / 1=仅呼出 / 2=仅呼入
    #[serde(default)]
    pub direction:        i64,
}

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct TrunkRateOverride {
    pub id:              i64,
    pub trunk_id:        i64,
    pub prefix:          String,
    pub price_per_min_uc: i64,
    pub bill_inc_s:      i64,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
pub struct TrunkRateOverrideCreate {
    pub trunk_id:         i64,
    pub prefix:           String,
    pub price_per_min_uc: i64,
    #[serde(default = "default_60i64")]
    pub bill_inc_s:       i64,
}

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct BillingTransaction {
    pub id:             i64,
    pub account_id:     i64,
    pub call_id:        Option<String>,
    pub tx_type:        String,
    pub amount_uc:      i64,
    pub balance_after_uc: i64,
    pub operator:       Option<String>,
    pub remark:         Option<String>,
    pub created_at:     String,
}

#[allow(dead_code)]
#[derive(Debug, Clone, Default, serde::Deserialize)]
pub struct BillingTransactionCreate {
    pub account_id:  i64,
    #[serde(default)]
    pub call_id:     Option<String>,
    pub tx_type:     String,
    pub amount_uc:   i64,
    #[serde(default)]
    pub operator:    Option<String>,
    #[serde(default)]
    pub remark:      Option<String>,
}

fn default_60i64() -> i64 { 60 }


impl Db {
// ===== Rate tables CRUD =====

pub async fn list_rates(
    &self, prefix: Option<&str>, enabled: Option<bool>,
    keyword: Option<&str>, limit: i64, offset: i64,
) -> Result<(Vec<RateTable>, i64), sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
    let backend = self.backend();
    let mut binds: Vec<String> = Vec::new();
    let mut where_parts: Vec<String> = Vec::new();
    if let Some(p) = prefix {
        where_parts.push(format!("prefix LIKE ${}", binds.len() + 1));
        binds.push(format!("%{}%", p));
    }
    if let Some(e) = enabled {
        where_parts.push(format!("enabled = ${}", binds.len() + 1));
        binds.push((if e { "1" } else { "0" }).to_string());
    }
    if let Some(kw) = keyword {
        let kw = kw.trim();
        if !kw.is_empty() {
            // 两个 LIKE 各占一个占位符，MySQL 下不能复用 $N
            let b1 = binds.len() + 1;
            binds.push(format!("%{}%", kw));
            let b2 = binds.len() + 1;
            binds.push(format!("%{}%", kw));
            where_parts.push(format!("(name LIKE ${b1} OR prefix LIKE ${b2})"));
        }
    }
    let where_sql = if where_parts.is_empty() { String::new() } else { format!("WHERE {}", where_parts.join(" AND ")) };
    let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM rate_tables {}", where_sql), backend);
    let rows_sql = fix_ph(&format!("SELECT * FROM rate_tables {} ORDER BY prefix LIMIT ${} OFFSET ${}",
        where_sql, binds.len() + 1, binds.len() + 2), backend);
    let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
    for b in &binds { cq = cq.bind(b.as_str()); }
    let total = cq.fetch_one(pool).await.unwrap_or(0);
    let mut q = sqlx::query_as::<_, RateTable>(&rows_sql);
    for b in &binds { q = q.bind(b.as_str()); }
    q = q.bind(limit).bind(offset);
    let rows = q.fetch_all(pool).await?;
    Ok((rows, total))
}

pub async fn get_rate(&self, id: i64) -> Result<Option<RateTable>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(None); };
    let backend = self.backend();
    sqlx::query_as::<_, RateTable>(&fix_ph("SELECT * FROM rate_tables WHERE id = $1", backend))
        .bind(id).fetch_optional(pool).await
}

pub async fn create_rate(&self, c: RateTableCreate) -> Result<RateTable, sqlx::Error> {
    let Some(pool) = self.pool() else {
        return Err(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()));
    };
    let backend = self.backend();
    let sql_with_ret = "INSERT INTO rate_tables (prefix, name, unit_price_uc, price_per_min_uc, rate_plan_id, connect_fee_uc, bill_inc_s, min_bill_s, initial_s, enabled, direction, description) VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12) RETURNING *";
    let is_mysql = backend == "mysql";
    if is_mysql {
        let plain_sql = strip_returning(sql_with_ret);
        let sql = fix_ph(&plain_sql, backend);
        sqlx::query(&sql)
            .bind(&c.prefix)
            .bind(&c.name)
            .bind(c.unit_price_uc)
            .bind(c.price_per_min_uc)
            .bind(c.rate_plan_id)
            .bind(c.connect_fee_uc)
            .bind(c.bill_inc_s)
            .bind(c.min_bill_s)
            .bind(c.initial_s)
            .bind(c.enabled as i64)
            .bind(c.direction)
            .bind(&c.description)
            .execute(pool).await?;
        let pick_sql = fix_ph("SELECT * FROM rate_tables WHERE id = LAST_INSERT_ID()", backend);
        return sqlx::query_as::<_, RateTable>(&pick_sql).fetch_one(pool).await;
    }
    sqlx::query_as::<_, RateTable>(&fix_ph(sql_with_ret, backend))
    .bind(&c.prefix)
    .bind(&c.name)
    .bind(c.unit_price_uc)
    .bind(c.price_per_min_uc)
    .bind(c.rate_plan_id)
    .bind(c.connect_fee_uc)
    .bind(c.bill_inc_s)
    .bind(c.min_bill_s)
    .bind(c.initial_s)
    .bind(c.enabled as i64)
    .bind(c.direction)
    .bind(&c.description)
    .fetch_one(pool).await
}

pub async fn update_rate(&self, id: i64, u: RateTableUpdate) -> Result<RateTable, sqlx::Error> {
    let Some(pool) = self.pool() else { return Err(sqlx::Error::RowNotFound); };
    let backend = self.backend();
    let mut binds: Vec<(&str, String)> = Vec::new();
    if let Some(ref v) = u.prefix { binds.push(("prefix", v.clone())); }
    if let Some(ref v) = u.name { binds.push(("name", v.clone())); }
    if let Some(v) = u.unit_price_uc { binds.push(("unit_price_uc", v.to_string())); }
    if let Some(v) = u.price_per_min_uc { binds.push(("price_per_min_uc", v.to_string())); }
    if let Some(v) = u.rate_plan_id { binds.push(("rate_plan_id", v.to_string())); }
    if let Some(v) = u.connect_fee_uc { binds.push(("connect_fee_uc", v.to_string())); }
    if let Some(v) = u.bill_inc_s { binds.push(("bill_inc_s", v.to_string())); }
    if let Some(v) = u.min_bill_s { binds.push(("min_bill_s", v.to_string())); }
    if let Some(v) = u.initial_s { binds.push(("initial_s", v.to_string())); }
    if let Some(v) = u.enabled { binds.push(("enabled", (v as i64).to_string())); }
    if let Some(v) = u.direction { binds.push(("direction", v.to_string())); }
    if let Some(ref v) = u.description { binds.push(("description", v.clone())); }
    if binds.is_empty() { return Err(sqlx::Error::RowNotFound); }
    // Distinguish by column type: integer columns need CAST (pg strict types do not accept text params for integer columns), text columns use $n directly
    let sets: Vec<String> = binds.iter().enumerate().map(|(i, (k, _))| {
        if matches!(*k, "enabled" | "price_per_min_uc" | "connect_fee_uc" | "bill_inc_s" | "min_bill_s" | "initial_s" | "direction") {
            format!("{} = CAST(${} AS INTEGER)", k, i + 1)
        } else if matches!(*k, "unit_price_uc" | "rate_plan_id") {
            format!("{} = CAST(${} AS BIGINT)", k, i + 1)
        } else {
            format!("{} = ${}", k, i + 1)
        }
    }).collect();
    let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
    let raw_sql = format!("UPDATE rate_tables SET {}, updated_at = {ts} WHERE id = ${} RETURNING *",
        sets.join(", "), binds.len() + 1);
    let is_mysql = backend == "mysql";
    if is_mysql {
        let plain_sql = fix_ph(&strip_returning(&raw_sql), backend);
        let mut q = sqlx::query(&plain_sql);
        for (_, v) in &binds { q = q.bind(v.as_str()); }
        q = q.bind(id);
        q.execute(pool).await?;
        let pick_sql = fix_ph("SELECT * FROM rate_tables WHERE id = $1", backend);
        return sqlx::query_as::<_, RateTable>(&pick_sql).bind(id).fetch_one(pool).await;
    }
    let sql = fix_ph(&raw_sql, backend);
    let mut q = sqlx::query_as::<_, RateTable>(&sql);
    for (_, v) in &binds { q = q.bind(v.as_str()); }
    q = q.bind(id);
    q.fetch_one(pool).await
}

pub async fn delete_rate(&self, id: i64) -> Result<bool, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(false); };
    let backend = self.backend();
    let res = sqlx::query(&fix_ph("DELETE FROM rate_tables WHERE id = $1", backend)).bind(id).execute(pool).await?;
    Ok(res.rows_affected() > 0)
}

pub async fn list_enabled_rates(&self) -> Result<Vec<RateTable>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(Vec::new()); };
    let backend = self.backend();
    sqlx::query_as::<_, RateTable>(&fix_ph("SELECT * FROM rate_tables WHERE enabled = 1 ORDER BY prefix", backend))
        .fetch_all(pool).await
}

// ================ rate_plans CRUD ================

pub async fn list_rate_plans(
    &self, tenant_id: Option<i64>, enabled: Option<bool>,
    limit: i64, offset: i64,
) -> Result<(Vec<RatePlan>, i64), sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
    let backend = self.backend();
    let limit = limit.clamp(1, 500);
    let offset = offset.max(0);
    let mut where_parts: Vec<String> = Vec::new();
    let mut binds: Vec<String> = Vec::new();
    if let Some(v) = tenant_id {
        let ph = format!("${}", binds.len() + 1);
        where_parts.push(format!("tenant_id = {ph}"));
        binds.push(v.to_string());
    }
    if let Some(v) = enabled {
        let ph = format!("${}", binds.len() + 1);
        where_parts.push(format!("enabled = {ph}"));
        binds.push((if v { "1" } else { "0" }).to_string());
    }
    let where_sql = if where_parts.is_empty() { String::new() } else { format!("WHERE {}", where_parts.join(" AND ")) };
    let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM rate_plans {where_sql}"), backend);
    let rows_sql = fix_ph(&format!("SELECT * FROM rate_plans {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
        binds.len() + 1, binds.len() + 2), backend);
    let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
    for b in &binds { cq = cq.bind(b.as_str()); }
    let total = cq.fetch_one(pool).await.unwrap_or(0);
    let mut q = sqlx::query_as::<_, RatePlan>(&rows_sql);
    for b in &binds { q = q.bind(b.as_str()); }
    q = q.bind(limit).bind(offset);
    let rows = q.fetch_all(pool).await?;
    Ok((rows, total))
}

pub async fn list_enabled_rate_plans(&self) -> Result<Vec<RatePlan>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(Vec::new()); };
    let backend = self.backend();
    sqlx::query_as::<_, RatePlan>(&fix_ph("SELECT * FROM rate_plans WHERE enabled = 1 ORDER BY name", backend))
        .fetch_all(pool).await
}

pub async fn get_rate_plan(&self, id: i64) -> Result<Option<RatePlan>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(None); };
    let backend = self.backend();
    sqlx::query_as::<_, RatePlan>(&fix_ph("SELECT * FROM rate_plans WHERE id = $1", backend))
        .bind(id).fetch_optional(pool).await
}

pub async fn create_rate_plan(&self, c: RatePlanCreate) -> Result<RatePlan, sqlx::Error> {
    let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
    let backend = self.backend();
    let is_mysql = backend == "mysql";
    let raw_sql = "INSERT INTO rate_plans (tenant_id, name, description, enabled) VALUES ($1, $2, $3, $4) RETURNING *";
    if is_mysql {
        let plain_sql = strip_returning(raw_sql);
        let sql = fix_ph(&plain_sql, backend);
        sqlx::query(&sql)
            .bind(c.tenant_id).bind(&c.name).bind(&c.description).bind(c.enabled as i64)
            .execute(pool).await?;
        let pick_sql = fix_ph("SELECT * FROM rate_plans WHERE id = LAST_INSERT_ID()", backend);
        return sqlx::query_as::<_, RatePlan>(&pick_sql).fetch_one(pool).await;
    }
    let sql = fix_ph(raw_sql, backend);
    sqlx::query_as::<_, RatePlan>(&sql)
        .bind(c.tenant_id).bind(&c.name).bind(&c.description).bind(c.enabled as i64)
        .fetch_one(pool).await
}

pub async fn update_rate_plan(&self, id: i64, name: Option<&str>, description: Option<&str>, enabled: Option<bool>) -> Result<Option<RatePlan>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(None); };
    let backend = self.backend();
    let mut sets: Vec<String> = Vec::new();
    let mut binds: Vec<String> = Vec::new();
    let mut idx: u32 = 0;
    if let Some(v) = name { idx += 1; sets.push(format!("name = ${idx}")); binds.push(v.to_string()); }
    if let Some(v) = description { idx += 1; sets.push(format!("description = ${idx}")); binds.push(v.to_string()); }
    if let Some(v) = enabled { idx += 1; sets.push(format!("enabled = CAST(${idx} AS INTEGER)")); binds.push((if v { "1" } else { "0" }).to_string()); }
    if sets.is_empty() { return self.get_rate_plan(id).await; }
    let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
    let raw_sql = format!("UPDATE rate_plans SET {}, updated_at = {ts} WHERE id = ${} RETURNING *",
        sets.join(", "), binds.len() + 1);
    let is_mysql = backend == "mysql";
    if is_mysql {
        let plain_sql = fix_ph(&strip_returning(&raw_sql), backend);
        let mut q = sqlx::query(&plain_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.execute(pool).await?;
        let pick_sql = fix_ph("SELECT * FROM rate_plans WHERE id = $1", backend);
        return sqlx::query_as::<_, RatePlan>(&pick_sql).bind(id).fetch_optional(pool).await;
    }
    let sql = fix_ph(&raw_sql, backend);
    let mut q = sqlx::query_as::<_, RatePlan>(&sql);
    for b in &binds { q = q.bind(b.as_str()); }
    q = q.bind(id);
    q.fetch_optional(pool).await
}

pub async fn delete_rate_plan(&self, id: i64) -> Result<bool, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(false); };
    let backend = self.backend();
    let res = sqlx::query(&fix_ph("DELETE FROM rate_plans WHERE id = $1", backend)).bind(id).execute(pool).await?;
    Ok(res.rows_affected() > 0)
}

pub async fn count_rate_plan_entries_for_plan(&self, plan_id: i64) -> Result<i64, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(0); };
    let backend = self.backend();
    sqlx::query_scalar::<_, i64>(&fix_ph("SELECT COUNT(*) FROM rate_plan_entries WHERE plan_id = $1", backend))
        .bind(plan_id)
        .fetch_one(pool)
        .await
}

// ================ rate_plan_entries CRUD ================

pub async fn list_rate_plan_entries(
    &self, plan_id: Option<i64>, prefix: Option<&str>, enabled: Option<bool>,
    limit: i64, offset: i64,
) -> Result<(Vec<RatePlanEntry>, i64), sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
    let backend = self.backend();
    let limit = limit.clamp(1, 500);
    let offset = offset.max(0);
    let mut where_parts: Vec<String> = Vec::new();
    let mut binds: Vec<String> = Vec::new();
    if let Some(v) = plan_id {
        let ph = format!("${}", binds.len() + 1);
        where_parts.push(format!("plan_id = {ph}"));
        binds.push(v.to_string());
    }
    if let Some(p) = prefix {
        let ph = format!("${}", binds.len() + 1);
        where_parts.push(format!("prefix LIKE {ph}"));
        binds.push(format!("%{}%", p));
    }
    if let Some(v) = enabled {
        let ph = format!("${}", binds.len() + 1);
        where_parts.push(format!("enabled = {ph}"));
        binds.push((if v { "1" } else { "0" }).to_string());
    }
    let where_sql = if where_parts.is_empty() { String::new() } else { format!("WHERE {}", where_parts.join(" AND ")) };
    let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM rate_plan_entries {where_sql}"), backend);
    let rows_sql = fix_ph(&format!("SELECT * FROM rate_plan_entries {where_sql} ORDER BY plan_id, precedence DESC, prefix LIMIT ${} OFFSET ${}",
        binds.len() + 1, binds.len() + 2), backend);
    let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
    for b in &binds { cq = cq.bind(b.as_str()); }
    let total = cq.fetch_one(pool).await.unwrap_or(0);
    let mut q = sqlx::query_as::<_, RatePlanEntry>(&rows_sql);
    for b in &binds { q = q.bind(b.as_str()); }
    q = q.bind(limit).bind(offset);
    let rows = q.fetch_all(pool).await?;
    Ok((rows, total))
}

pub async fn list_enabled_rate_plan_entries(&self) -> Result<Vec<RatePlanEntry>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(Vec::new()); };
    let backend = self.backend();
    sqlx::query_as::<_, RatePlanEntry>(&fix_ph("SELECT * FROM rate_plan_entries WHERE enabled = 1 ORDER BY plan_id, precedence DESC, prefix", backend))
        .fetch_all(pool).await
}

pub async fn get_rate_plan_entry(&self, id: i64) -> Result<Option<RatePlanEntry>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(None); };
    let backend = self.backend();
    sqlx::query_as::<_, RatePlanEntry>(&fix_ph("SELECT * FROM rate_plan_entries WHERE id = $1", backend))
        .bind(id).fetch_optional(pool).await
}

pub async fn create_rate_plan_entry(&self, c: RatePlanEntryCreate) -> Result<RatePlanEntry, sqlx::Error> {
    let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
    let backend = self.backend();
    let is_mysql = backend == "mysql";
    let raw_sql = "INSERT INTO rate_plan_entries
        (plan_id, prefix, trunk_id, enabled, time_from, time_to, weekdays,
         tier_min_sec, tier_max_sec, unit_price_uc, price_per_min_uc, bill_inc_s, min_bill_s,
         connect_fee_uc, precedence, direction)
        VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16)
        RETURNING *";
    if is_mysql {
        let plain_sql = strip_returning(raw_sql);
        let sql = fix_ph(&plain_sql, backend);
        sqlx::query(&sql)
            .bind(c.plan_id).bind(&c.prefix).bind(c.trunk_id)
            .bind(c.enabled as i64).bind(&c.time_from).bind(&c.time_to).bind(&c.weekdays)
            .bind(c.tier_min_sec).bind(c.tier_max_sec).bind(c.unit_price_uc).bind(c.price_per_min_uc)
            .bind(c.bill_inc_s).bind(c.min_bill_s).bind(c.connect_fee_uc).bind(c.precedence)
            .bind(c.direction)
            .execute(pool).await?;
        let pick_sql = fix_ph("SELECT * FROM rate_plan_entries WHERE id = LAST_INSERT_ID()", backend);
        return sqlx::query_as::<_, RatePlanEntry>(&pick_sql).fetch_one(pool).await;
    }
    let sql = fix_ph(raw_sql, backend);
    sqlx::query_as::<_, RatePlanEntry>(&sql)
        .bind(c.plan_id).bind(&c.prefix).bind(c.trunk_id)
        .bind(c.enabled as i64).bind(&c.time_from).bind(&c.time_to).bind(&c.weekdays)
        .bind(c.tier_min_sec).bind(c.tier_max_sec).bind(c.unit_price_uc).bind(c.price_per_min_uc)
        .bind(c.bill_inc_s).bind(c.min_bill_s).bind(c.connect_fee_uc).bind(c.precedence)
        .bind(c.direction)
        .fetch_one(pool).await
}

pub async fn delete_rate_plan_entry(&self, id: i64) -> Result<bool, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(false); };
    let backend = self.backend();
    let res = sqlx::query(&fix_ph("DELETE FROM rate_plan_entries WHERE id = $1", backend)).bind(id).execute(pool).await?;
    Ok(res.rows_affected() > 0)
}

// ================ trunk_rate_overrides CRUD ================

pub async fn list_trunk_rate_overrides(
    &self, trunk_id: Option<i64>, prefix: Option<&str>,
    limit: i64, offset: i64,
) -> Result<(Vec<TrunkRateOverride>, i64), sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
    let backend = self.backend();
    let limit = limit.clamp(1, 500);
    let offset = offset.max(0);
    let mut where_parts: Vec<String> = Vec::new();
    let mut binds: Vec<String> = Vec::new();
    if let Some(v) = trunk_id {
        let ph = format!("${}", binds.len() + 1);
        where_parts.push(format!("trunk_id = {ph}"));
        binds.push(v.to_string());
    }
    if let Some(p) = prefix {
        let ph = format!("${}", binds.len() + 1);
        where_parts.push(format!("prefix LIKE {ph}"));
        binds.push(format!("%{}%", p));
    }
    let where_sql = if where_parts.is_empty() { String::new() } else { format!("WHERE {}", where_parts.join(" AND ")) };
    let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM trunk_rate_overrides {where_sql}"), backend);
    let rows_sql = fix_ph(&format!("SELECT * FROM trunk_rate_overrides {where_sql} ORDER BY trunk_id, prefix LIMIT ${} OFFSET ${}",
        binds.len() + 1, binds.len() + 2), backend);
    let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
    for b in &binds { cq = cq.bind(b.as_str()); }
    let total = cq.fetch_one(pool).await.unwrap_or(0);
    let mut q = sqlx::query_as::<_, TrunkRateOverride>(&rows_sql);
    for b in &binds { q = q.bind(b.as_str()); }
    q = q.bind(limit).bind(offset);
    let rows = q.fetch_all(pool).await?;
    Ok((rows, total))
}

pub async fn create_trunk_rate_override(&self, c: TrunkRateOverrideCreate) -> Result<TrunkRateOverride, sqlx::Error> {
    let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
    let backend = self.backend();
    let is_mysql = backend == "mysql";
    let raw_sql = "INSERT INTO trunk_rate_overrides (trunk_id, prefix, price_per_min_uc, bill_inc_s) VALUES ($1, $2, $3, $4) RETURNING *";
    if is_mysql {
        let plain_sql = strip_returning(raw_sql);
        let sql = fix_ph(&plain_sql, backend);
        sqlx::query(&sql)
            .bind(c.trunk_id).bind(&c.prefix).bind(c.price_per_min_uc).bind(c.bill_inc_s)
            .execute(pool).await?;
        let pick_sql = fix_ph("SELECT * FROM trunk_rate_overrides WHERE id = LAST_INSERT_ID()", backend);
        return sqlx::query_as::<_, TrunkRateOverride>(&pick_sql).fetch_one(pool).await;
    }
    let sql = fix_ph(raw_sql, backend);
    sqlx::query_as::<_, TrunkRateOverride>(&sql)
        .bind(c.trunk_id).bind(&c.prefix).bind(c.price_per_min_uc).bind(c.bill_inc_s)
        .fetch_one(pool).await
}

pub async fn delete_trunk_rate_override(&self, id: i64) -> Result<bool, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(false); };
    let backend = self.backend();
    let res = sqlx::query(&fix_ph("DELETE FROM trunk_rate_overrides WHERE id = $1", backend)).bind(id).execute(pool).await?;
    Ok(res.rows_affected() > 0)
}

// ================ billing_transactions CRUD ================

pub async fn list_billing_transactions(
    &self, account_id: Option<i64>, call_id: Option<&str>, tx_type: Option<&str>,
    limit: i64, offset: i64,
) -> Result<(Vec<BillingTransaction>, i64), sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
    let backend = self.backend();
    let limit = limit.clamp(1, 500);
    let offset = offset.max(0);
    let mut where_parts: Vec<String> = Vec::new();
    let mut binds: Vec<String> = Vec::new();
    if let Some(v) = account_id {
        let ph = format!("${}", binds.len() + 1);
        where_parts.push(format!("account_id = {ph}"));
        binds.push(v.to_string());
    }
    if let Some(c) = call_id {
        let ph = format!("${}", binds.len() + 1);
        where_parts.push(format!("call_id LIKE {ph}"));
        binds.push(format!("%{}%", c));
    }
    if let Some(t) = tx_type {
        let ph = format!("${}", binds.len() + 1);
        where_parts.push(format!("tx_type = {ph}"));
        binds.push(t.to_string());
    }
    let where_sql = if where_parts.is_empty() { String::new() } else { format!("WHERE {}", where_parts.join(" AND ")) };
    let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM billing_transactions {where_sql}"), backend);
    let rows_sql = fix_ph(&format!("SELECT * FROM billing_transactions {where_sql} ORDER BY id DESC LIMIT ${} OFFSET ${}",
        binds.len() + 1, binds.len() + 2), backend);
    let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
    for b in &binds { cq = cq.bind(b.as_str()); }
    let total = cq.fetch_one(pool).await.unwrap_or(0);
    let mut q = sqlx::query_as::<_, BillingTransaction>(&rows_sql);
    for b in &binds { q = q.bind(b.as_str()); }
    q = q.bind(limit).bind(offset);
    let rows = q.fetch_all(pool).await?;
    Ok((rows, total))
}

// ================ billing ledger ops ================

/// Account topup: increment balance, write ledger entry atomically in one transaction.
pub async fn account_topup(&self, account_id: i64, delta_uc: i64, operator: Option<&str>, remark: Option<&str>) -> Result<Account, sqlx::Error> {
    let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
    let backend = self.backend();
    let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
    let mut tx = pool.begin().await?;

    // 在事务内直接原子更新账户余额并取真实更新后的余额写入流水
    let is_mysql = backend == "mysql";
    let update_sql_raw = format!(
        "UPDATE accounts SET balance_uc = balance_uc + $1, updated_at = {ts} WHERE id = $2 RETURNING *"
    );
    let account: Account = if is_mysql {
        let plain = fix_ph(&strip_returning(&update_sql_raw), backend);
        let res = sqlx::query(&plain).bind(delta_uc).bind(account_id).execute(&mut *tx).await?;
        if res.rows_affected() == 0 {
            return Err(sqlx::Error::RowNotFound);
        }
        let pick = fix_ph("SELECT * FROM accounts WHERE id = $1", backend);
        sqlx::query_as::<_, Account>(&pick).bind(account_id).fetch_one(&mut *tx).await?
    } else {
        let sql = fix_ph(&update_sql_raw, backend);
        sqlx::query_as::<_, Account>(&sql).bind(delta_uc).bind(account_id).fetch_one(&mut *tx).await?
    };

    let tx_type = if delta_uc >= 0 { "topup" } else { "credit_adjust" };
    let tx_sql = fix_ph(
        "INSERT INTO billing_transactions (account_id, call_id, tx_type, amount_uc, balance_after_uc, operator, remark) VALUES ($1, NULL, $2, $3, $4, $5, $6)",
        backend
    );
    sqlx::query(&tx_sql)
        .bind(account_id).bind(tx_type).bind(delta_uc).bind(account.balance_uc)
        .bind(operator).bind(remark)
        .execute(&mut *tx).await?;

    tx.commit().await?;
    Ok(account)
}

/// Settle call billing: deduct from balance, write ledger entry — atomically and idempotently.
/// 幂等键 = (account_id, call_id, call_start_ms)；call_start_ms=None 时退化为
/// (account_id, call_id) 旧口径（兼容旧 C 版本 / 历史推送）。
pub async fn settle_billing(&self, account_id: i64, call_id: &str, call_start_ms: Option<i64>, charge_uc: i64, remark: Option<&str>, request_id: Option<&str>) -> Result<(), sqlx::Error> {
    let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
    let backend = self.backend();
    let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
    let mut tx = pool.begin().await?;

    // 1) Lock the account row so concurrent settlements serialize.
    //    SQLite has no SELECT ... FOR UPDATE — it serializes writers itself (busy_timeout).
    let lock = if backend == "sqlite" { "" } else { " FOR UPDATE" };
    let sel_sql = fix_ph(
        &format!("SELECT balance_uc FROM accounts WHERE id = $1{lock}"),
        backend,
    );
    let balance: i64 = sqlx::query_scalar::<_, i64>(&sel_sql)
        .bind(account_id)
        .fetch_optional(&mut *tx)
        .await?
        .ok_or(sqlx::Error::RowNotFound)?;

    // 2) Idempotency: the same call must never be charged twice.
    let existing: i64 = match call_start_ms {
        Some(ms) => sqlx::query_scalar::<_, i64>(&fix_ph(
            "SELECT COUNT(*) FROM billing_transactions WHERE account_id = $1 AND call_id = $2 AND call_start_ms = $3",
            backend,
        ))
        .bind(account_id).bind(call_id).bind(ms)
        .fetch_one(&mut *tx).await?,
        None => sqlx::query_scalar::<_, i64>(&fix_ph(
            "SELECT COUNT(*) FROM billing_transactions WHERE account_id = $1 AND call_id = $2",
            backend,
        ))
        .bind(account_id).bind(call_id)
        .fetch_one(&mut *tx).await?,
    };
    if existing > 0 {
        tx.rollback().await?;
        return Ok(());
    }

    let new_balance = balance - charge_uc;

    // 3) Deduct (relative update — never clobber concurrent balance changes)
    let update_sql = fix_ph(
        &format!("UPDATE accounts SET balance_uc = balance_uc - $1, updated_at = {ts} WHERE id = $2"),
        backend,
    );
    let res = sqlx::query(&update_sql)
        .bind(charge_uc)
        .bind(account_id)
        .execute(&mut *tx)
        .await?;
    if res.rows_affected() == 0 {
        return Err(sqlx::Error::RowNotFound);
    }

    // 4) Insert ledger entry (negative amount = charge). ON CONFLICT DO NOTHING (target-less,
    //    so a missing unique index cannot turn this into a SQL error) + rows_affected check
    //    covers a concurrent writer that slipped past the check above; rollback undoes the
    //    deduction so no double charge can persist.
    let tx_sql = match backend {
        "mysql" => fix_ph(
            "INSERT IGNORE INTO billing_transactions (account_id, call_id, call_start_ms, request_id, tx_type, amount_uc, balance_after_uc, operator, remark) VALUES ($1, $2, $3, $4, 'call_charge', $5, $6, NULL, $7)",
            backend,
        ),
        _ => fix_ph(
            "INSERT INTO billing_transactions (account_id, call_id, call_start_ms, request_id, tx_type, amount_uc, balance_after_uc, operator, remark) VALUES ($1, $2, $3, $4, 'call_charge', $5, $6, NULL, $7) ON CONFLICT DO NOTHING",
            backend,
        ),
    };
    let ins = sqlx::query(&tx_sql)
        .bind(account_id).bind(call_id).bind(call_start_ms).bind(request_id)
        .bind(-charge_uc).bind(new_balance).bind(remark)
        .execute(&mut *tx).await?;
    if ins.rows_affected() == 0 {
        tx.rollback().await?;
        return Ok(());
    }

    tx.commit().await?;
    Ok(())
}

// ===== Security fence CRUD (NIP 3-layer + deny/allow dual mode) =====

pub async fn list_security_blacklist(
    &self, kind: Option<&str>, rule_type: Option<&str>, enabled: Option<bool>,
    keyword: Option<&str>, limit: i64, offset: i64,
) -> Result<(Vec<SecurityBlacklist>, i64), sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
    let backend = self.backend();
    let mut binds: Vec<String> = Vec::new();
    let mut where_parts: Vec<String> = Vec::new();
    if let Some(k) = kind {
        where_parts.push(format!("kind = ${}", binds.len() + 1));
        binds.push(k.to_string());
    }
    if let Some(t) = rule_type {
        where_parts.push(format!("rule_type = ${}", binds.len() + 1));
        binds.push(t.to_string());
    }
    if let Some(kw) = keyword {
        let kw = kw.trim();
        if !kw.is_empty() {
            // 两个 LIKE 各占一个占位符，MySQL 下不能复用 $N
            let b1 = binds.len() + 1;
            binds.push(format!("%{}%", kw));
            let b2 = binds.len() + 1;
            binds.push(format!("%{}%", kw));
            where_parts.push(format!("(value LIKE ${b1} OR comment LIKE ${b2})"));
        }
    }
    // enabled 是 INTEGER 列：必须以 i64 绑定，不能走 String（PostgreSQL 报 text vs integer）。
    // 追加在字符串条件之后，保证占位符顺序与绑定顺序一致。
    if enabled.is_some() {
        where_parts.push(format!("enabled = ${}", binds.len() + 1));
    }
    let int_binds = usize::from(enabled.is_some());
    let where_sql = if where_parts.is_empty() { String::new() } else { format!("WHERE {}", where_parts.join(" AND ")) };
    let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM security_blacklist {}", where_sql), backend);
    let rows_sql = fix_ph(&format!(
        "SELECT * FROM security_blacklist {} ORDER BY kind, rule_type, id LIMIT ${} OFFSET ${}",
        where_sql, binds.len() + int_binds + 1, binds.len() + int_binds + 2), backend);
    let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
    for b in &binds { cq = cq.bind(b.as_str()); }
    if let Some(e) = enabled { cq = cq.bind(if e { 1i64 } else { 0i64 }); }
    let total = cq.fetch_one(pool).await.unwrap_or(0);
    let mut q = sqlx::query_as::<_, SecurityBlacklist>(&rows_sql);
    for b in &binds { q = q.bind(b.as_str()); }
    if let Some(e) = enabled { q = q.bind(if e { 1i64 } else { 0i64 }); }
    q = q.bind(limit).bind(offset);
    let rows = q.fetch_all(pool).await?;
    Ok((rows, total))
}

pub async fn get_security_blacklist(&self, id: i64) -> Result<Option<SecurityBlacklist>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(None); };
    let backend = self.backend();
    sqlx::query_as::<_, SecurityBlacklist>(&fix_ph("SELECT * FROM security_blacklist WHERE id = $1", backend))
        .bind(id).fetch_optional(pool).await
}

pub async fn create_security_blacklist(&self, c: SecurityBlacklistCreate) -> Result<SecurityBlacklist, sqlx::Error> {
    let Some(pool) = self.pool() else {
        return Err(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()));
    };
    let backend = self.backend();
    let sql_with_ret = "INSERT INTO security_blacklist (kind, rule_type, value, comment, enabled) VALUES ($1, $2, $3, $4, $5) RETURNING *";
    let is_mysql = backend == "mysql";
    if is_mysql {
        let plain_sql = strip_returning(sql_with_ret);
        let sql = fix_ph(&plain_sql, backend);
        sqlx::query(&sql)
            .bind(&c.kind)
            .bind(&c.rule_type)
            .bind(&c.value)
            .bind(&c.comment)
            .bind(c.enabled as i64)
            .execute(pool).await?;
        let pick_sql = fix_ph("SELECT * FROM security_blacklist WHERE id = LAST_INSERT_ID()", backend);
        return sqlx::query_as::<_, SecurityBlacklist>(&pick_sql).fetch_one(pool).await;
    }
    sqlx::query_as::<_, SecurityBlacklist>(&fix_ph(sql_with_ret, backend))
        .bind(&c.kind)
        .bind(&c.rule_type)
        .bind(&c.value)
        .bind(&c.comment)
        .bind(c.enabled as i64)
        .fetch_one(pool).await
}

pub async fn update_security_blacklist(&self, id: i64, u: SecurityBlacklistUpdate) -> Result<SecurityBlacklist, sqlx::Error> {
    let Some(pool) = self.pool() else { return Err(sqlx::Error::RowNotFound); };
    let backend = self.backend();
    let mut binds: Vec<(&str, String)> = Vec::new();
    if let Some(ref v) = u.comment { binds.push(("comment", v.clone())); }
    if let Some(v) = u.enabled { binds.push(("enabled", (v as i64).to_string())); }
    if binds.is_empty() { return Err(sqlx::Error::RowNotFound); }
    let sets: Vec<String> = binds.iter().enumerate().map(|(i, (k, _))| {
        if *k == "enabled" {
            format!("{} = CAST(${} AS INTEGER)", k, i + 1)  // pg strict type
        } else {
            format!("{} = ${}", k, i + 1)
        }
    }).collect();
    let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
    let raw_sql = format!("UPDATE security_blacklist SET {}, updated_at = {ts} WHERE id = ${} RETURNING *",
        sets.join(", "), binds.len() + 1);
    let is_mysql = backend == "mysql";
    if is_mysql {
        let plain_sql = fix_ph(&strip_returning(&raw_sql), backend);
        let mut q = sqlx::query(&plain_sql);
        for (_, v) in &binds { q = q.bind(v.as_str()); }
        q = q.bind(id);
        q.execute(pool).await?;
        let pick_sql = fix_ph("SELECT * FROM security_blacklist WHERE id = $1", backend);
        return sqlx::query_as::<_, SecurityBlacklist>(&pick_sql).bind(id).fetch_one(pool).await;
    }
    let sql = fix_ph(&raw_sql, backend);
    let mut q = sqlx::query_as::<_, SecurityBlacklist>(&sql);
    for (_, v) in &binds { q = q.bind(v.as_str()); }
    q = q.bind(id);
    q.fetch_one(pool).await
}

pub async fn delete_security_blacklist(&self, id: i64) -> Result<bool, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(false); };
    let backend = self.backend();
    let res = sqlx::query(&fix_ph("DELETE FROM security_blacklist WHERE id = $1", backend)).bind(id).execute(pool).await?;
    Ok(res.rows_affected() > 0)
}

/// For sync push: all enabled rules (C side security.blacklist.reload full table replace)
pub async fn list_enabled_security_blacklist(&self) -> Result<Vec<SecurityBlacklist>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(Vec::new()); };
    let backend = self.backend();
    sqlx::query_as::<_, SecurityBlacklist>(&fix_ph(
        "SELECT * FROM security_blacklist WHERE enabled = 1 ORDER BY kind, rule_type, id", backend))
        .fetch_all(pool).await
}

// ===== security_config CRUD =====

/// Read global security config; return defaults if no row exists.
pub async fn get_security_config(&self) -> Result<SecurityConfig, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(SecurityConfig::default()); };
    let backend = self.backend();
    let row = sqlx::query_as::<_, SecurityConfig>(&fix_ph(
        "SELECT fence_mode, method_blocked, auto_ban, authfail_threshold, authfail_window_s, ban_duration_s, ratelimit_regs, ratelimit_window_s, ratelimit_invites, ratelimit_invites_active FROM security_config WHERE id = 1", backend))
        .fetch_optional(pool).await?;
    Ok(row.unwrap_or_default())
}

/// Upsert: update row id=1; INSERT if not exists.
pub async fn upsert_security_config(&self, cfg: &SecurityConfig) -> Result<SecurityConfig, sqlx::Error> {
    let Some(pool) = self.pool() else {
        return Err(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()));
    };
    let backend = self.backend();
    let is_mysql = backend == "mysql";
    let cols = "fence_mode, method_blocked, auto_ban, authfail_threshold, authfail_window_s, ban_duration_s, ratelimit_regs, ratelimit_window_s, ratelimit_invites, ratelimit_invites_active";
    let vals = "VALUES (1, $1, $2, $3, $4, $5, $6, $7, $8, $9, $10)";
    let upsert_sql = if is_mysql {
        format!("INSERT INTO security_config (id, {cols}) {vals} \
         ON DUPLICATE KEY UPDATE fence_mode=VALUES(fence_mode), method_blocked=VALUES(method_blocked), auto_ban=VALUES(auto_ban), authfail_threshold=VALUES(authfail_threshold), authfail_window_s=VALUES(authfail_window_s), ban_duration_s=VALUES(ban_duration_s), ratelimit_regs=VALUES(ratelimit_regs), ratelimit_window_s=VALUES(ratelimit_window_s), ratelimit_invites=VALUES(ratelimit_invites), ratelimit_invites_active=VALUES(ratelimit_invites_active)")
    } else if backend == "postgres" {
        format!("INSERT INTO security_config (id, {cols}) {vals} \
         ON CONFLICT (id) DO UPDATE SET fence_mode=EXCLUDED.fence_mode, method_blocked=EXCLUDED.method_blocked, auto_ban=EXCLUDED.auto_ban, authfail_threshold=EXCLUDED.authfail_threshold, authfail_window_s=EXCLUDED.authfail_window_s, ban_duration_s=EXCLUDED.ban_duration_s, ratelimit_regs=EXCLUDED.ratelimit_regs, ratelimit_window_s=EXCLUDED.ratelimit_window_s, ratelimit_invites=EXCLUDED.ratelimit_invites, ratelimit_invites_active=EXCLUDED.ratelimit_invites_active \
         RETURNING {cols}")
    } else {
        format!("INSERT OR REPLACE INTO security_config (id, {cols}) {vals}")
    };
    let ph = fix_ph(&upsert_sql, backend);
    let bind_all = || {
        let mut q = sqlx::query(&ph);
        q = q.bind(cfg.fence_mode).bind(cfg.method_blocked)
             .bind(cfg.auto_ban).bind(cfg.authfail_threshold).bind(cfg.authfail_window_s)
             .bind(cfg.ban_duration_s).bind(cfg.ratelimit_regs).bind(cfg.ratelimit_window_s)
             .bind(cfg.ratelimit_invites).bind(cfg.ratelimit_invites_active);
        q
    };
    if is_mysql {
        bind_all().execute(pool).await?;
        return self.get_security_config().await;
    }
    if backend == "postgres" {
        let mut q = sqlx::query_as::<_, SecurityConfig>(&ph);
        q = q.bind(cfg.fence_mode).bind(cfg.method_blocked)
             .bind(cfg.auto_ban).bind(cfg.authfail_threshold).bind(cfg.authfail_window_s)
             .bind(cfg.ban_duration_s).bind(cfg.ratelimit_regs).bind(cfg.ratelimit_window_s)
             .bind(cfg.ratelimit_invites).bind(cfg.ratelimit_invites_active);
        return q.fetch_one(pool).await;
    }
    bind_all().execute(pool).await?;
    self.get_security_config().await
}

// ===== Accounts CRUD =====

pub async fn list_accounts(
    &self, keyword: Option<&str>, limit: i64, offset: i64,
) -> Result<(Vec<Account>, i64), sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
    let backend = self.backend();
    let mut binds: Vec<String> = Vec::new();
    let mut where_sql = String::new();
    if let Some(k) = keyword {
        where_sql = String::from("WHERE account_key LIKE $1");
        binds.push(format!("%{}%", k));
    }
    let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM accounts {}", where_sql), backend);
    let rows_sql = fix_ph(&format!("SELECT * FROM accounts {} ORDER BY account_key LIMIT ${} OFFSET ${}",
        where_sql, binds.len() + 1, binds.len() + 2), backend);
    let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
    for b in &binds { cq = cq.bind(b.as_str()); }
    let total = cq.fetch_one(pool).await.unwrap_or(0);
    let mut q = sqlx::query_as::<_, Account>(&rows_sql);
    for b in &binds { q = q.bind(b.as_str()); }
    q = q.bind(limit).bind(offset);
    let rows = q.fetch_all(pool).await?;
    Ok((rows, total))
}

pub async fn get_account(&self, id: i64) -> Result<Option<Account>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(None); };
    let backend = self.backend();
    sqlx::query_as::<_, Account>(&fix_ph("SELECT * FROM accounts WHERE id = $1", backend))
        .bind(id).fetch_optional(pool).await
}

/// G1: 通过 account_key（如 "tenant:1:extension:1000"）查 account —— C 侧 END settle 推 billing_settle 时用
pub async fn get_account_by_key(&self, account_key: &str) -> Result<Option<Account>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(None); };
    let backend = self.backend();
    sqlx::query_as::<_, Account>(&fix_ph("SELECT * FROM accounts WHERE account_key = $1", backend))
        .bind(account_key).fetch_optional(pool).await
}

pub async fn open_account(&self, c: AccountCreate) -> Result<Account, sqlx::Error> {
    let Some(pool) = self.pool() else {
        return Err(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()));
    };
    let backend = self.backend();
    let mut tx = pool.begin().await?;

    let account = {
        let sql_with_ret = "INSERT INTO accounts (tenant_id, account_key, balance_uc, credit_limit_uc, description, account_type, rate_plan_id, low_threshold_uc, display_name) VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9) RETURNING *";
        let is_mysql = backend == "mysql";
        if is_mysql {
            // MySQL 不支持 RETURNING：先 execute INSERT，再 SELECT LAST_INSERT_ID，都在同一个 Transaction 里
            let plain_sql = fix_ph(&strip_returning(sql_with_ret), backend);
            sqlx::query(&plain_sql)
                .bind(c.tenant_id)
                .bind(&c.account_key)
                .bind(c.balance_uc)
                .bind(c.credit_limit_uc)
                .bind(&c.description)
                .bind(&c.account_type)
                .bind(c.rate_plan_id)
                .bind(c.low_threshold_uc)
                .bind(&c.display_name)
                .execute(&mut *tx).await?;
            let pick_sql = fix_ph("SELECT * FROM accounts WHERE id = LAST_INSERT_ID()", backend);
            sqlx::query_as::<_, Account>(&pick_sql).fetch_one(&mut *tx).await?
        } else {
            // PostgreSQL / SQLite：RETURNING * 一步到位
            let sql = fix_ph(sql_with_ret, backend);
            sqlx::query_as::<_, Account>(&sql)
                .bind(c.tenant_id)
                .bind(&c.account_key)
                .bind(c.balance_uc)
                .bind(c.credit_limit_uc)
                .bind(&c.description)
                .bind(&c.account_type)
                .bind(c.rate_plan_id)
                .bind(c.low_threshold_uc)
                .bind(&c.display_name)
                .fetch_one(&mut *tx).await?
        }
    };

    // G4: 开户 balance_uc > 0 → 写 tx_type="initial" 流水
    if account.balance_uc > 0 {
        let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
        let tx_sql = fix_ph(
            &format!(
                "INSERT INTO billing_transactions (account_id, call_id, tx_type, amount_uc, balance_after_uc, operator, remark, created_at) VALUES ($1, NULL, 'initial', $2, $3, NULL, $4, {ts})"
            ),
            backend
        );
        sqlx::query(&tx_sql)
            .bind(account.id)
            .bind(account.balance_uc)
            .bind(account.balance_uc)
            .bind("open account initial balance")
            .execute(&mut *tx).await?;
    }

    tx.commit().await?;
    Ok(account)
}

pub async fn topup_account(&self, id: i64, delta_uc: i64) -> Result<Account, sqlx::Error> {
    let Some(pool) = self.pool() else { return Err(sqlx::Error::RowNotFound); };
    let backend = self.backend();
    let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
    let mut tx = pool.begin().await?;

    // 1. UPDATE balance + RETURNING Account（MySQL 分支先 execute 再 SELECT）
    let account = {
        let raw_sql = format!("UPDATE accounts SET balance_uc = balance_uc + $1, updated_at = {ts} WHERE id = $2 RETURNING *");
        let is_mysql = backend == "mysql";
        if is_mysql {
            let plain_sql = fix_ph(&strip_returning(&raw_sql), backend);
            let res = sqlx::query(&plain_sql)
                .bind(delta_uc)
                .bind(id)
                .execute(&mut *tx).await?;
            if res.rows_affected() == 0 {
                return Err(sqlx::Error::RowNotFound);
            }
            let pick_sql = fix_ph("SELECT * FROM accounts WHERE id = $1", backend);
            sqlx::query_as::<_, Account>(&pick_sql).bind(id).fetch_one(&mut *tx).await?
        } else {
            let sql = fix_ph(&raw_sql, backend);
            sqlx::query_as::<_, Account>(&sql)
                .bind(delta_uc)
                .bind(id)
                .fetch_one(&mut *tx).await?
        }
    };

    // 2. G2: 写 billing_transactions(tx_type="topup") — 正 delta_uc 是充值，负是退款前也可以走这里
    let tx_sql = fix_ph(
        &format!(
            "INSERT INTO billing_transactions (account_id, call_id, tx_type, amount_uc, balance_after_uc, operator, remark, created_at) VALUES ($1, NULL, 'topup', $2, $3, NULL, $4, {ts})"
        ),
        backend
    );
    sqlx::query(&tx_sql)
        .bind(account.id)
        .bind(delta_uc)
        .bind(account.balance_uc)
        .bind(format!("topup {}", if delta_uc > 0 { "credit" } else { "debit" }))
        .execute(&mut *tx).await?;

    tx.commit().await?;
    Ok(account)
}

pub async fn delete_account(&self, id: i64) -> Result<bool, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(false); };
    let backend = self.backend();
    let res = sqlx::query(&fix_ph("DELETE FROM accounts WHERE id = $1", backend)).bind(id).execute(pool).await?;
    Ok(res.rows_affected() > 0)
}

pub async fn update_account(&self, id: i64, description: &str, credit_limit_uc: i64,
                            rate_plan_id: Option<i64>, display_name: &str) -> Result<Option<Account>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(None); };
    let backend = self.backend();
    let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
    // rate_plan_id：None = 不改；Some(0) = 解绑（改用全局费率）；Some(n) = 绑定该费率组
    let raw_sql = format!(
        "UPDATE accounts SET description = $1, credit_limit_uc = $2, \
         rate_plan_id = COALESCE($3, rate_plan_id), display_name = $4, updated_at = {ts} WHERE id = $5 RETURNING *"
    );
    if backend == "mysql" {
        // MySQL 不支持 UPDATE ... RETURNING：先执行再回读
        let sql = fix_ph(&strip_returning(&raw_sql), backend);
        sqlx::query(&sql)
            .bind(description)
            .bind(credit_limit_uc)
            .bind(rate_plan_id)
            .bind(display_name)
            .bind(id)
            .execute(pool).await?;
        return self.get_account(id).await;
    }
    sqlx::query_as::<_, Account>(&fix_ph(&raw_sql, backend))
        .bind(description)
        .bind(credit_limit_uc)
        .bind(rate_plan_id)
        .bind(display_name)
        .bind(id)
        .fetch_optional(pool).await
}

/// G3: 退款接口 — 本质是 topup_account 的反向包装（delta_uc 正数 = 增加余额 = 退款），
/// 但独立 tx_type="refund" + operator + remark，便于审计区分。
pub async fn refund_account(&self, id: i64, delta_uc: i64, operator: Option<&str>, remark: Option<&str>) -> Result<Account, sqlx::Error> {
    let Some(pool) = self.pool() else { return Err(sqlx::Error::RowNotFound); };
    let backend = self.backend();
    let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
    let mut tx = pool.begin().await?;

    // 1. UPDATE balance + RETURNING Account
    let account = {
        let raw_sql = format!("UPDATE accounts SET balance_uc = balance_uc + $1, updated_at = {ts} WHERE id = $2 RETURNING *");
        let is_mysql = backend == "mysql";
        if is_mysql {
            let plain_sql = fix_ph(&strip_returning(&raw_sql), backend);
            let res = sqlx::query(&plain_sql).bind(delta_uc).bind(id).execute(&mut *tx).await?;
            if res.rows_affected() == 0 { return Err(sqlx::Error::RowNotFound); }
            let pick_sql = fix_ph("SELECT * FROM accounts WHERE id = $1", backend);
            sqlx::query_as::<_, Account>(&pick_sql).bind(id).fetch_one(&mut *tx).await?
        } else {
            let sql = fix_ph(&raw_sql, backend);
            sqlx::query_as::<_, Account>(&sql).bind(delta_uc).bind(id).fetch_one(&mut *tx).await?
        }
    };

    // 2. 写 tx_type="refund" 流水 — operator/remark 可选
    let tx_sql = fix_ph(
        &format!(
            "INSERT INTO billing_transactions (account_id, call_id, tx_type, amount_uc, balance_after_uc, operator, remark, created_at) VALUES ($1, NULL, 'refund', $2, $3, $4, $5, {ts})"
        ),
        backend
    );
    sqlx::query(&tx_sql)
        .bind(account.id)
        .bind(delta_uc)
        .bind(account.balance_uc)
        .bind(operator)
        .bind(remark)
        .execute(&mut *tx).await?;

    tx.commit().await?;
    Ok(account)
}

} // <- close impl Db ④ (routes + accounts module)
