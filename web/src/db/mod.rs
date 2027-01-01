//! Database persistence layer (REQ-WEB-013).
//!
//! - Initializes sqlx connection pool from the `NSBC_DB_DSN` env var; supports three
//!   backends: sqlite / postgres / mysql.
//! - Automatically runs DDL at startup (`CREATE TABLE IF NOT EXISTS` + indexes), idempotent
//!   and safe to re-run.
//! - All writes are append-only (INSERT); CDR/audit_log are never UPDATE/DELETE.
//! - Connection pool failure does not block main business (core UDS control channel
//!   is independent of DB).
//!
//! sqlite DSN:  `sqlite://./nsbc-web.db` (or `sqlite::memory:` for tests)
//! pg DSN:      `postgres://user:pass@host:5432/nsbc`
//! mysql DSN:   `mysql://user:pass@host:3306/nsbc`

use std::env;
use std::sync::Arc;

use sqlx::{Any, Pool};
use tracing::{info, warn};

mod batch;
pub mod billing_report;
mod billing_sec;
pub(super) mod builder;
mod cdr;
mod dialect;
mod ext;
mod pbx_config;
mod schema;
mod sip_entities;

#[allow(unused_imports)]
pub use batch::{spawn_batch_consumer, DbBatch, DbBatchItem};
#[allow(unused_imports)]
pub use billing_sec::{
    Account, AccountCreate, BillingTransaction, BillingTransactionCreate, RatePlan,
    RatePlanCreate, RatePlanEntry, RatePlanEntryCreate, RatePlanUpdate, RateTable,
    RateTableCreate, RateTableUpdate, SecurityBlacklist, SecurityBlacklistCreate,
    SecurityBlacklistUpdate, SecurityConfig, TrunkRateOverride, TrunkRateOverrideCreate,
};
#[allow(unused_imports)]
pub use cdr::{CdrQuery, CdrRow, RecordingQuery, RecordingRow};
#[cfg(test)]
#[allow(unused_imports)]
pub use cdr::{query_cdrs, query_recordings};
#[cfg(test)]
#[allow(unused_imports)]
pub use dialect::{fix_ph, validate_db_name};
#[cfg(not(test))]
use dialect::fix_ph;
#[allow(unused_imports)]
pub use dialect::ha1_of;
#[allow(unused_imports)]
pub use ext::{ExtKeyRow, WebhookRow};
#[allow(unused_imports)]
pub use pbx_config::{
    AiBackend, AiBackendCreate, AiBackendUpdate, ConferenceRoom, ConferenceRoomCreate,
    ConferenceRoomUpdate, DialplanRule, DialplanRuleCreate, DialplanRuleUpdate, HaGroup,
    HaGroupCreate, HaGroupUpdate, IvrMenu, IvrMenuCreate, IvrMenuUpdate, Queue, QueueCreate,
    QueueUpdate, Route, RouteCreate, RouteUpdate, SipProfile, SipProfileCreate,
    SipProfileUpdate, Tenant, TenantCreate, TenantUpdate, TimeGroup, TimeGroupCreate,
    TimeGroupUpdate,
};
#[allow(unused_imports)]
pub use sip_entities::{
    Extension, ExtensionCreate, ExtensionUpdate, Gateway, GatewayCreate, GatewayUpdate, Trunk,
    TrunkCreate, TrunkUpdate,
};

use dialect::{
    auto_create_database, db_error_kind, db_missing, ms_to_iso, scheme, sqlite_file_path,
    sqlite_parent_dir,
};
use schema::run_migrations;

/// 当前 UTC 时间 → ISO 8601 文本，格式与 `dialect::ms_to_iso` 完全一致
/// （"YYYY-MM-DDTHH:MM:SS.mmmZ"），用于和 registrations.expires_at 做同格式比较。
fn iso_now_ms() -> String {
    let ms = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    ms_to_iso(ms).unwrap_or_else(|| "1970-01-01T00:00:00.000Z".to_string())
}

/// Web sidecar persistence pool; None means NSBC_DB_DSN was not configured
/// (CDR/audit degrade to 503).
#[derive(Clone)]
pub struct Db {
    pool: Option<Arc<Pool<Any>>>,
    backend: Option<String>,
    /// 批量异步写入器 — 所有 submit_* 方法写入 mpsc 后立即返回；后台 consumer task
    /// 按时间窗口 + 批量阈值聚合成单条多 VALUES SQL 执行。
    /// pool=None 时此为 None（不 spawn consumer，submit_* 直接 return）。
    batch: Option<Arc<DbBatch>>,
}

/// Row from the `registrations` table — one active SIP binding (user + instance).
/// Map via sqlx::FromRow in list_registrations(); column names match DDL exactly.
#[derive(Clone, Debug, Default, sqlx::FromRow)]
pub struct RegistrationRow {
    pub id:             i64,
    pub user_name:      String,
    pub contact:        Option<String>,
    pub instance_id:    String,
    pub agent:          Option<String>,
    pub expires_at:     Option<String>,
    pub registered_at:  String,
    pub updated_at:     Option<String>,
    pub received_ip:    String,
    pub received_port:  i64,
    pub nat_detected:   i64,
    pub public_contact: String,
    pub transport:      String,
}

impl Db {
    pub fn new() -> Self { Db { pool: None, backend: None, batch: None } }

    /// Initialize from env var. On failure returns `Db(None)` and logs, does not block main startup.
    pub async fn from_env() -> Self {
        let dsn = env::var("NSBC_DB_DSN").unwrap_or_default();
        Self::from_dsn(&dsn).await
    }

    /// Initialize from WebConfig::DbSection (both empty dsn and connection failure degrade).
    pub async fn from_config(cfg: &super::config::DbSection) -> Self {
        let dsn = if let Ok(v) = env::var("NSBC_DB_DSN") {
            tracing::info!("database DSN environment override active");
            v
        } else {
            tracing::info!(configured = !cfg.dsn.is_empty(), "using database DSN from config");
            cfg.dsn.clone()
        };
        Self::from_dsn(&dsn).await
    }

    pub async fn from_dsn(dsn: &str) -> Self {
        if dsn.is_empty() {
            info!("db dsn not set — persistence disabled");
            return Self { pool: None, backend: None, batch: None };
        }
        let backend = scheme(dsn).to_string();
        info!(backend = %backend, "initializing database connection pool");

        // SQLite: missing parent dir would give code 14 (unable to open database file);
        // sqlx auto-creates the DB file but does NOT auto-mkdir the parent directory.
        if backend == "sqlite" {
            if let Some(dir) = sqlite_parent_dir(dsn) {
                if !dir.as_os_str().is_empty() {
                    match std::fs::create_dir_all(&dir) {
                        Ok(()) => info!(dir = %dir.display(), "sqlite parent dir ensured"),
                        Err(e) => warn!(dir = %dir.display(), error = %e,
                                        "sqlite parent dir create failed"),
                    }
                }
            }

            // 🔍 Write probe: directly write the DB file once before connecting via sqlx
            // to surface the errno clearly. Besides path errors, the most common root
            // cause of code 14 is directory unwritable / SELinux intercept;
            // create_dir_all does NOT check write permissions when the dir already exists,
            // so "dir ensured" does not prove writable.
            if let Some(fp) = sqlite_file_path(dsn) {
                // Process context: uid + cwd (first-hand info for permission diagnosis)
                let uid_line = std::fs::read_to_string("/proc/self/status").ok()
                    .and_then(|s| s.lines().find(|l| l.starts_with("Uid:"))
                              .map(|l| l.trim().to_string()));
                let cwd = std::env::current_dir().ok();
                info!(uid = ?uid_line, cwd = ?cwd.as_ref().map(|c| c.display().to_string()),
                      "🔍 [probe] process context");

                // Current file state
                match std::fs::metadata(&fp) {
                    Ok(m) => info!(file = %fp.display(), exists = true,
                                   is_file = m.is_file(), len = m.len(),
                                   "🔍 [probe] db file metadata"),
                    Err(_) => info!(file = %fp.display(), exists = false,
                                    "🔍 [probe] db file metadata"),
                }

                // Actual write (create+append; creates file if missing, equivalent to SQLite DB creation)
                match std::fs::OpenOptions::new().create(true).append(true).open(&fp) {
                    Ok(_) => info!(file = %fp.display(),
                                   "🔍 [probe] db file WRITABLE — filesystem OK, code 14 came from the sqlx layer"),
                    Err(e) => warn!(file = %fp.display(), error = %e,
                                    os_error = e.raw_os_error().unwrap_or(-1),
                                    "🔍 [probe] db file NOT WRITABLE — permission / SELinux issue \
                                     (13=EACCES permission denied; 1=EPERM; 30=EROFS read-only fs)"),
                }
            }
        }

        // Try connecting once first; if it's a "database does not exist" error, auto-CREATE DATABASE
        // then retry
        let pool_opt: Option<Pool<Any>> = match connect_and_migrate(dsn).await {
            Ok(p) => Some(p),
            Err(e) => {
                // Only Postgres/MySQL need CREATE DATABASE (SQLite auto-creates missing files)
                let needs_create = matches!(backend.as_str(), "postgres" | "mysql")
                    && db_missing(&e);
                if needs_create {
                    match auto_create_database(dsn, &backend).await {
                        Ok(()) => {
                            info!("auto-created database, retrying connect...");
                            connect_and_migrate(dsn).await.ok()
                        }
                        Err(e2) => {
                            warn!(backend = %backend, error_kind = db_error_kind(&e2),
                                  "auto-create database failed");
                            None
                        }
                    }
                } else {
                    warn!(backend = %backend, error_kind = db_error_kind(&e),
                          "db pool init failed — continuing without persistence");
                    None
                }
            }
        };
        match pool_opt {
            Some(p) => {
                info!(scheme = backend.as_str(), "db pool initialized");
                let pool = Arc::new(p);
                // 将 backend String 转为 &'static str — 只有 3 种后端，直接 match 硬编码
                let backend_static: &'static str = match backend.as_str() {
                    "sqlite" => "sqlite",
                    "postgres" => "postgres",
                    "mysql" => "mysql",
                    _ => "none",
                };
                let (db_batch, rx) = DbBatch::new(pool.clone(), backend_static);
                spawn_batch_consumer(rx, pool.clone(), backend_static);
                info!("db batch writer spawned (max_batch={}, flush_interval={}ms)",
                      DbBatch::MAX_BATCH, DbBatch::FLUSH_INTERVAL_MS);
                Self { pool: Some(pool), backend: Some(backend), batch: Some(Arc::new(db_batch)) }
            }
            None => Self { pool: None, backend: None, batch: None },
        }
    }

    /// 判断数据库连接池是否可用（供上层路由/中间件做 503 降级判断，避免暴露原始连接池）。
    pub fn is_available(&self) -> bool {
        self.pool.is_some()
    }

    /// 供路由层做一行式 503 守卫：`st.db.require_available().ok_or(ApiError::DbUnavailable)?;`。
    pub fn require_available(&self) -> Option<()> {
        self.pool.as_ref().map(|_| ())
    }

    /// 获取底层连接池引用。非测试构建下仅限 `db` 模块内部使用，
    /// 由编译器阻止路由/中间件直接执行原始 SQL。
    #[cfg(not(test))]
    fn pool(&self) -> Option<&Pool<Any>> {
        self.pool.as_ref().map(|a| a.as_ref())
    }

    /// 获取底层连接池引用（测试环境开放供集成测试构造夹具）。
    #[cfg(test)]
    pub fn pool(&self) -> Option<&Pool<Any>> {
        self.pool.as_ref().map(|a| a.as_ref())
    }

    /// 查询话单分页列表（收口入口，内部委派至 `cdr::query_cdrs`）。
    pub async fn query_cdrs(&self, q: &CdrQuery) -> Result<(Vec<CdrRow>, i64), sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        cdr::query_cdrs(pool, q, self.backend()).await
    }

    /// 财务报表：收入汇总（total + today/yesterday/week/month，需求 V1.2 §7.1）。
    pub async fn report_summary(
        &self,
        f: &billing_report::ReportFilter,
    ) -> Result<billing_report::Summary, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let now_ms = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_millis() as i64)
            .unwrap_or(0);
        billing_report::summary(pool, self.backend(), f, now_ms).await
    }

    /// 财务报表：时间趋势（按日）。
    pub async fn report_trend(
        &self,
        f: &billing_report::ReportFilter,
    ) -> Result<Vec<billing_report::TrendPoint>, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        billing_report::trend(pool, self.backend(), f).await
    }

    /// 财务报表：中继排行（每方向 Top N，`trunk_dir` 必填）。
    pub async fn report_trunk_ranking(
        &self,
        f: &billing_report::ReportFilter,
        trunk_dir: &str,
        limit: i64,
        sort_by: &str,
        sort_dir: &str,
    ) -> Result<Vec<billing_report::TrunkRankRow>, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        billing_report::trunk_ranking(pool, self.backend(), f, trunk_dir, limit, sort_by, sort_dir)
            .await
    }

    /// 财务报表：规则排行。
    pub async fn report_rule_ranking(
        &self,
        f: &billing_report::ReportFilter,
        limit: i64,
    ) -> Result<Vec<billing_report::RuleRankRow>, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        billing_report::rule_ranking(pool, self.backend(), f, limit).await
    }

    /// 财务报表：账户排行（CDR 收入 + 账本充值/返还/调账 + 当前余额）。
    pub async fn report_account_ranking(
        &self,
        f: &billing_report::ReportFilter,
        limit: i64,
    ) -> Result<Vec<billing_report::AccountRankRow>, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        billing_report::account_ranking(pool, self.backend(), f, limit).await
    }

    /// 财务报表：费率组排行（P1）。
    pub async fn report_rate_plan_ranking(
        &self,
        f: &billing_report::ReportFilter,
        limit: i64,
    ) -> Result<Vec<billing_report::RatePlanRankRow>, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        billing_report::rate_plan_ranking(pool, self.backend(), f, limit).await
    }

    /// 财务报表：对账差异 + 数据质量计数。
    pub async fn report_reconcile(
        &self,
        f: &billing_report::ReportFilter,
    ) -> Result<billing_report::Reconcile, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        billing_report::reconcile(pool, self.backend(), f).await
    }

    /// 查询录音分页列表（收口入口，内部委派至 `cdr::query_recordings`）。
    pub async fn query_recordings(        &self,
        q: &RecordingQuery,
    ) -> Result<(Vec<RecordingRow>, i64), sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        cdr::query_recordings(pool, q, self.backend()).await
    }

    /// Backend type name: sqlite / postgres / mysql / none.
    pub fn backend(&self) -> &'static str {
        match self.backend.as_deref() {
            Some("sqlite") => "sqlite",
            Some("postgres") => "postgres",
            Some("mysql") => "mysql",
            _ => "none",
        }
    }

    /// Query a Web admin user from the web_users table.
    /// Returns None when DB is not configured (pool=None) or user not found.
    /// On DB query failure → logs a warn and returns None (does not block login;
    /// the caller handles fallback).
    pub async fn get_web_user(
        &self,
        username: &str,
    ) -> Result<Option<WebUser>, sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Ok(None);
        };
        // W-05 修复：MySQL 下 $1 不是合法占位符，必须 fix_ph 转成 ?
        // ★ P1-32: 加 tenant_id 列
        let sql = fix_ph(
            "SELECT id, username, role, password_phc, enabled, tenant_id FROM web_users WHERE username = $1 LIMIT 1",
            self.backend(),
        );
        sqlx::query_as::<_, WebUser>(&sql)
        .bind(username)
        .fetch_optional(pool)
        .await
    }

    /// Update web user password (argon2id PHC string). Returns true if any row affected.
    pub async fn update_web_user_password(&self, id: i64, new_phc: &str) -> bool {
        let Some(pool) = self.pool() else { return false };
        // W-05 修复：MySQL 占位符必须 fix_ph
        let sql = fix_ph("UPDATE web_users SET password_phc = $1 WHERE id = $2", self.backend());
        match sqlx::query(&sql)
            .bind(new_phc)
            .bind(id)
            .execute(pool)
            .await
        {
            Ok(r) => r.rows_affected() > 0,
            Err(e) => {
                tracing::warn!(user_id = id, error = %e,
                    "web_users: update password failed");
                false
            }
        }
    }

    /// Ensure at least one enabled admin user exists in the web_users table.
    /// Called at startup / by the first-run setup wizard: when an admin row already has a
    /// non-empty password_phc it is NEVER overwritten (the database is the authoritative
    /// credential source — a password changed through the UI survives restarts).
    /// Only an empty/missing PHC is seeded; ops emergency reset uses `NSBC_RESET_ADMIN=1`.
    /// Default password is read from the NSBC_DEFAULT_ADMIN_PW env var; "Admin123" if unset.
    /// PHC is pre-computed and passed in by the caller (Db does not depend on the auth module).
    pub async fn ensure_default_web_user(
        &self,
        username: &str,
        role: &str,
        password_phc: &str,
    ) {
        let pool = match self.pool() {
            Some(p) => p,
            None => return, // No DB, skip seed
        };

        // Check whether admin password needs force-reset (ops emergency)
        let force_reset = std::env::var("NSBC_RESET_ADMIN").ok()
            .map(|v| v == "1" || v.eq_ignore_ascii_case("true"))
            .unwrap_or(false);

        // W-05 修复：ensure_default_web_user 的查询也必须 fix_ph
        let check_sql = fix_ph(
            "SELECT id, password_phc FROM web_users WHERE username = $1 LIMIT 1",
            self.backend(),
        );
        // Query existing row (checks if phc is empty)
        let existing: Result<Option<(i64, String)>, _> = sqlx::query_as(&check_sql)
        .bind(username)
        .fetch_optional(pool)
        .await;

        match existing {
            Ok(Some((id, old_phc))) => {
                // Already exists: UPDATE when phc is empty OR force-reset requested explicitly
                let need_update = force_reset || old_phc.is_empty();
                if !need_update {
                    tracing::info!(user = %username,
                        "web_users: default admin already exists (phc set), skip seed; \
                         set NSBC_RESET_ADMIN=1 to force reset");
                    return;
                }
                let sql = fix_ph(
                    match self.backend() {
                        "postgres" =>
                            "UPDATE web_users SET role = $1, password_phc = $2, enabled = 1, \
                             updated_at = to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') \
                                || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z' \
                             WHERE id = $3",
                        _ =>
                            "UPDATE web_users SET role = $1, password_phc = $2, enabled = 1 \
                             WHERE id = $3",
                    },
                    self.backend(),
                );
                match sqlx::query(&sql)
                    .bind(role).bind(password_phc).bind(id)
                    .execute(pool).await
                {
                    Ok(r) => tracing::info!(user = %username, rows = r.rows_affected(),
                        "web_users: default admin password {}updated",
                        if force_reset { "force-re" } else { "" }),
                    Err(e) => tracing::warn!(error = %e, user = %username,
                        "web_users: {}default admin failed",
                        if force_reset { "force-reset " } else { "update " }),
                }
                return;
            }
            Ok(None) => {} // need INSERT
            Err(e) => {
                tracing::warn!(error = %e,
                    "web_users: check existing failed, skip seed");
                return;
            }
        }

        // INSERT OR IGNORE / ON CONFLICT DO NOTHING — idempotent insert
        let sql = match self.backend() {
            "postgres" =>
                "INSERT INTO web_users (username, role, password_phc, enabled, description) \
                 VALUES ($1, $2, $3, 1, 'Default admin — bootstrapped at startup') \
                 ON CONFLICT (username) DO NOTHING",
            "mysql" =>
                "INSERT IGNORE INTO web_users (username, role, password_phc, enabled, description) \
                 VALUES (?, ?, ?, 1, 'Default admin — bootstrapped at startup')",
            _ =>
                "INSERT OR IGNORE INTO web_users (username, role, password_phc, enabled, description) \
                 VALUES ($1, $2, $3, 1, 'Default admin — bootstrapped at startup')",
        };

        match sqlx::query(sql)
            .bind(username).bind(role).bind(password_phc)
            .execute(pool).await
        {
            Ok(r) => {
                if r.rows_affected() > 0 {
                    tracing::info!(user = %username,
                        "web_users: seeded default admin user");
                }
            }
            Err(e) => tracing::warn!(error = %e, user = %username,
                "web_users: seed default admin failed"),
        }
    }

    /// Append a config change history row (config_history table). DB not configured
    /// → silently skips and returns Ok(()); backend write failure → returns sqlx::Error
    /// upward (caller decides on degradation).
    /// `actor` is typically the Web-side API placeholder "api" (operator identity is
    /// independently audited by the rbac middleware); `action` e.g. "set" / "set-noop" /
    /// "reload"; `old_value` passes None when empty; `new_value` is required.
    /// Timestamp auto-filled by column DEFAULT (avoids cross-backend NOW()/datetime('now')
    /// differences).
    pub async fn insert_config_history(
        &self,
        actor: &str,
        action: &str,
        key: &str,
        old_value: Option<&str>,
        new_value: &str,
    ) -> Result<(), sqlx::Error> {
        let Some(pool) = self.pool.as_ref() else { return Ok(()); };
        // Note: config_history DDL column name is `key` (not cfg_key). `key` is a MySQL
        // reserved word, so the MySQL statement must backtick-quote it.
        // changed_at is auto-filled by column DEFAULT (SQLite datetime('now') / PG NOW() /
        // MySQL CURRENT_TIMESTAMP(3)); we do not pass it here.
        let sql = match self.backend() {
            "mysql" =>
                "INSERT INTO config_history (actor, action, `key`, old_value, new_value) \
                 VALUES (?, ?, ?, ?, ?)",
            _ =>
                "INSERT INTO config_history (actor, action, key, old_value, new_value) \
                 VALUES ($1, $2, $3, $4, $5)",
        };
        sqlx::query(&fix_ph(sql, self.backend()))
        .bind(actor)
        .bind(action)
        .bind(key)
        .bind(old_value)
        .bind(new_value)
        .execute(pool.as_ref())
        .await?;
        Ok(())
    }

    /// Append one CDR row to the cdr table. DB not configured → silently skip Ok;
    /// call_id unique-key conflict → ignore; other errors return sqlx::Error.
    ///
    /// Field mapping:
    ///   call_id → call_id (UNIQUE conflict = idempotent)
    ///   from_num → caller; to_num → callee
    ///   start_ms/end_ms → start_time/end_time (ISO millisecond string, all-backend TEXT/timestamp compatible)
    ///   duration_s → duration_sec; cause → cause_code; disposition → cause_text
    ///   Extension fields (tenant/trunk/rec_path/dir/phase/emergency/answer_ms/billsec)
    ///     packed into metadata JSON (TEXT/TEXT/JSON — all three backends accept JSON strings)
    ///   a_call_id/b_call_id/leg_a_final/leg_b_final → NULL (legacy B2B leg-diagnostic columns).
    ///
    /// Cross-backend conflict-ignore syntax: pg/sqlite use ON CONFLICT DO NOTHING,
    /// mysql uses INSERT IGNORE.
    pub async fn insert_cdr(
        &self,
        call_id: &str,
        tenant: Option<&str>,
        from_num: &str,
        to_num: &str,
        trunk: Option<&str>,
        rec_path: Option<&str>,
        dir: &str,
        phase: &str,
        disposition: &str,
        start_ms: u64,
        answer_ms: u64,
        end_ms: u64,
        billsec: u32,
        duration_s: u32,
        cause: i32,
        emergency: bool,
        from_ip: Option<&str>,
        codec_a: Option<&str>,
        codec_b: Option<&str>,
        a_peer_ip: Option<&str>,
        b_peer_ip: Option<&str>,
        /* REQ-SEC-005: 恶意攻击标记 — security_get_threat 在 CDR END emit 时判定，
         * 前端可以按 is_malicious Tab 分流（全部 / 正常 / 恶意） */
        is_malicious: u8,
        threat_reason: Option<&str>,
    ) -> Result<(), sqlx::Error> {
        let Some(pool) = self.pool.as_ref() else { return Ok(()); };

        // Timestamp (epoch ms → ISO 8601 string; all backend TEXT/timestamp columns store fine).
        let start_iso = ms_to_iso(start_ms);
        let answer_iso = if answer_ms > 0 { ms_to_iso(answer_ms) } else { None };
        let end_iso = if end_ms > 0 { ms_to_iso(end_ms) } else { None };
        let billsec_i64 = billsec as i64;

        // metadata JSON string (ingestible by all three backends). codec/IP extension fields
        // stuffed into metadata — do not touch cdr table schema (minimal intrusion),
        // front-end parses metadata JSON to display.
        let mut meta_obj = serde_json::json!({
            "tenant": tenant,
            "trunk": trunk,
            "rec_path": rec_path,
            "dir": dir,
            "phase": phase,
            "answer_ms": answer_ms,
            "billsec": billsec,
            "emergency": emergency,
            /* REQ-SEC-005: 恶意攻击标记 — security_get_threat 在 b2b END emit 时判定 */
            "is_malicious": is_malicious,
            "threat_reason": threat_reason,
            /* 源 IP — 前端 Source IP 列显示 + from_ip= 搜索 */
            "from_ip": from_ip,
        });
        // codec / IP fields (skip when empty — signaling.c END chain fills completely;
        // early START/ANSWER events may be empty)
        // Rust 1.65+ required for let-chains (if let ... if COND); use nested if instead
        if let Some(s) = from_ip   { if !s.is_empty() { meta_obj["from_ip"]   = serde_json::Value::String(s.into()); } }
        if let Some(s) = codec_a   { if !s.is_empty() { meta_obj["codec_a"]   = serde_json::Value::String(s.into()); } }
        if let Some(s) = codec_b   { if !s.is_empty() { meta_obj["codec_b"]   = serde_json::Value::String(s.into()); } }
        if let Some(s) = a_peer_ip { if !s.is_empty() { meta_obj["a_peer_ip"] = serde_json::Value::String(s.into()); } }
        if let Some(s) = b_peer_ip { if !s.is_empty() { meta_obj["b_peer_ip"] = serde_json::Value::String(s.into()); } }
        let metadata = meta_obj.to_string();

        let sql = match self.backend() {
            "mysql" =>
                "INSERT IGNORE INTO cdr \
                 (call_id, caller, callee, start_time, answer_time, end_time, \
                  duration_sec, billsec, cause_code, cause_text, metadata) \
                 VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11)",
            _ =>
                "INSERT INTO cdr \
                 (call_id, caller, callee, start_time, answer_time, end_time, \
                  duration_sec, billsec, cause_code, cause_text, metadata) \
                 VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11) \
                 ON CONFLICT DO NOTHING",
        };
        sqlx::query(&fix_ph(sql, self.backend()))
            .bind(call_id)
            .bind(from_num)
            .bind(to_num)
            .bind(start_iso)
            .bind(answer_iso)
            .bind(end_iso)
            .bind(duration_s as i64)
            .bind(billsec_i64)
            .bind(cause as i64)
            .bind(disposition)
            .bind(metadata)
            .execute(pool.as_ref())
            .await?;
        Ok(())
    }

    /// register.write: UPSERT registration snapshot (REQ-DATA-SVC-002 C→Web write-through).
    ///
    /// Unique key is user_name + instance_id (multi-terminal/GRUU scenarios distinguish devices);
    /// repeated pushes refresh contact/agent/expires_at/updated_at in place; expires_at is
    /// computed as ISO 8601 string from now + expires_sec (same pattern as cdr time columns).
    /// MySQL uses ON DUPLICATE KEY UPDATE; sqlite/pg use ON CONFLICT DO UPDATE.
    /// NAT metadata (REQ-NAT-001): received_ip/received_port/nat_detected/
    /// public_contact/transport — C-side registrar.c detects and fills, Web side stores as-is.
    pub async fn upsert_registration(
        &self,
        user_name: &str,
        contact: Option<&str>,
        instance_id: &str,
        agent: Option<&str>,
        expires_sec: u32,
        // NAT metadata (REQ-NAT-001)
        received_ip: Option<&str>,
        received_port: Option<i64>,
        nat_detected: Option<i64>,
        public_contact: Option<&str>,
        transport: Option<&str>,
    ) -> Result<(), sqlx::Error> {
        let Some(pool) = self.pool.as_ref() else { return Ok(()); };

        // expires_sec == 0 → terminal deregistration: DELETE instead of UPSERT.
        // C-side registrar.c pushes expires_sec=0 on un-REGISTER / contact expiry.
        if expires_sec == 0 {
            sqlx::query(&fix_ph(
                "DELETE FROM registrations WHERE user_name = $1 AND instance_id = $2",
                self.backend(),
            ))
            .bind(user_name)
            .bind(instance_id)
            .execute(pool.as_ref())
            .await?;
            return Ok(());
        }

        let now_ms = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_millis() as u64)
            .unwrap_or(0);
        let expires_at = ms_to_iso(now_ms + expires_sec as u64 * 1000);
        let updated_at = ms_to_iso(now_ms);

        // Empty-string option normalization (C-side pushed JSON empty string → Web None)
        let received_ip = received_ip.and_then(|s| if s.is_empty() { None } else { Some(s) });
        let public_contact = public_contact.and_then(|s| if s.is_empty() { None } else { Some(s) });
        let transport = transport.and_then(|s| if s.is_empty() { None } else { Some(s) });

        let sql = match self.backend() {
            "mysql" =>
                "INSERT INTO registrations \
                 (user_name, contact, instance_id, agent, expires_at, updated_at, \
                  received_ip, received_port, nat_detected, public_contact, transport) \
                 VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11) \
                 ON DUPLICATE KEY UPDATE \
                 contact = VALUES(contact), agent = VALUES(agent), \
                 expires_at = VALUES(expires_at), updated_at = VALUES(updated_at), \
                 received_ip = VALUES(received_ip), received_port = VALUES(received_port), \
                 nat_detected = VALUES(nat_detected), public_contact = VALUES(public_contact), \
                 transport = VALUES(transport)",
            _ =>
                "INSERT INTO registrations \
                 (user_name, contact, instance_id, agent, expires_at, updated_at, \
                  received_ip, received_port, nat_detected, public_contact, transport) \
                 VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11) \
                 ON CONFLICT (user_name, instance_id) DO UPDATE SET \
                 contact = excluded.contact, agent = excluded.agent, \
                 expires_at = excluded.expires_at, updated_at = excluded.updated_at, \
                 received_ip = excluded.received_ip, received_port = excluded.received_port, \
                 nat_detected = excluded.nat_detected, public_contact = excluded.public_contact, \
                 transport = excluded.transport",
        };
        sqlx::query(&fix_ph(sql, self.backend()))
            .bind(user_name)
            .bind(contact)
            .bind(instance_id)
            .bind(agent)
            .bind(expires_at)
            .bind(updated_at)
            .bind(received_ip)
            .bind(received_port)
            .bind(nat_detected)
            .bind(public_contact)
            .bind(transport)
            .execute(pool.as_ref())
            .await?;
        Ok(())
    }

    /// registrations.read: list active bindings with keyword + pagination.
    /// Active = expires_at > NOW() (defensive: expires_sec=0 DELETEs on dereg,
    /// but this catches stale rows from missed pushes / C restart).
    /// keyword matches user_name / contact / received_ip / public_contact.
    pub async fn list_registrations(
        &self, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<RegistrationRow>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        // expires_at 是 TEXT ISO 8601（ms_to_iso 写入："2026-12-19T03:04:05.123Z"）。
        // ★ 不能用数据库 now() 文本比较：sqlite 的 datetime('now') 产出
        //   "2026-12-19 10:00:00"，与写入格式在分隔符上不同（'T' vs ' '），
        //   导致「到期日与今天同一天」的行无条件判为活跃 → 过期/重启残留行
        //   继续显示在线，直到跨日（最长约 24h）。统一用同格式 ISO 参数比较。
        let now_iso = iso_now_ms();
        let mut clauses: Vec<String> = vec!["expires_at > $1".to_string()];
        let mut binds: Vec<String> = vec![now_iso];
        let mut idx: u32 = 1;

        if let Some(kw) = keyword {
            // 复用同一 ${idx} 在 MySQL(?)/PG 占位符展开后数量不一致，每个字段独立占位
            idx += 1; let p1 = idx;
            idx += 1; let p2 = idx;
            idx += 1; let p3 = idx;
            idx += 1; let p4 = idx;
            clauses.push(format!(
                "(user_name LIKE ${p1} OR contact LIKE ${p2} OR \
                 received_ip LIKE ${p3} OR public_contact LIKE ${p4})"
            ));
            for _ in 0..4 { binds.push(format!("%{}%", kw)); }
        }

        let where_sql = "WHERE ".to_string() + &clauses.join(" AND ");

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM registrations {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);

        let l = idx + 1;
        let o = idx + 2;
        let rows_sql = fix_ph(
            &format!("SELECT * FROM registrations {where_sql} ORDER BY updated_at DESC LIMIT ${l} OFFSET ${o}"),
            backend,
        );
        let mut q = sqlx::query_as::<_, RegistrationRow>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    /// registrations.count: fast total-active count (no keyword filter).
    pub async fn count_registrations(&self) -> Result<i64, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(0); };
        let backend = self.backend();
        // 同 list_registrations：必须用写入侧同格式的 ISO 文本比较，
        // 不能用 now()（'T' vs ' ' 会把同日过期的行算成在线）。
        let sql = fix_ph("SELECT COUNT(*) FROM registrations WHERE expires_at > $1", backend);
        sqlx::query_scalar::<_, i64>(&sql)
            .bind(iso_now_ms())
            .fetch_one(pool)
            .await
            .map_err(|e| e.into())
    }

    /// 回收历史注册快照：`expires_at` 已过期超过 `grace_secs` 的行直接删除。
    ///
    /// ★ 为什么需要：DB 行的正常删除路径只有 loc_sweep → reg_push(expires=0)，
    ///   即“内存里还有这条 binding 才能删”。nsbcd 重启后 loc_db 为空，
    ///   重启前写入的行永远等不到 DELETE，只能靠本兜底定期回收。
    ///   过期行何时删都安全，与 HA 角色无关（幂等）。
    pub async fn purge_expired_registrations(&self, grace_secs: i64) -> Result<u64, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(0); };
        let cutoff_ms = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_millis() as u64)
            .unwrap_or(0)
            .saturating_sub((grace_secs.max(0) as u64) * 1000);
        let Some(cutoff) = ms_to_iso(cutoff_ms) else { return Ok(0); };
        let sql = fix_ph("DELETE FROM registrations WHERE expires_at < $1", self.backend());
        let r = sqlx::query(&sql).bind(cutoff).execute(pool).await?;
        Ok(r.rows_affected())
    }

    /// C 侧 ACTIVE 启动兜底：删除 `before_iso` 之前写入的注册快照。
    ///
    /// 语义：nsbcd 以 ACTIVE 启动且 loc_db 为空时，DB 里 updated_at 早于本次
    /// 启动时间的行必然是已死进程留下的幽灵，需一次清空。用 `updated_at`
    /// 边界而不是无条件 DELETE，保证「清空指令到达前刚重注册的行」不被误删。
    pub async fn delete_registrations_before(&self, before_iso: &str) -> Result<u64, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(0); };
        let sql = fix_ph("DELETE FROM registrations WHERE updated_at < $1", self.backend());
        let r = sqlx::query(&sql).bind(before_iso).execute(pool).await?;
        Ok(r.rows_affected())
    }

    /// runtime.write: append a call state change trajectory row (runtime_state table, INSERT only).
    /// state: DIALING/EARLY/ANSWERED/HANGUP etc.; detail is optional JSON string.
    pub async fn insert_runtime_state(
        &self,
        call_id: &str,
        state: &str,
        detail: Option<&str>,
    ) -> Result<(), sqlx::Error> {
        let Some(pool) = self.pool.as_ref() else { return Ok(()); };
        sqlx::query(&fix_ph(
            "INSERT INTO runtime_state (call_id, state, detail) VALUES ($1, $2, $3)",
            self.backend(),
        ))
        .bind(call_id)
        .bind(state)
        .bind(detail)
        .execute(pool.as_ref())
        .await?;
        Ok(())
    }

    /// audit.write: C-side CLI/OAM operation audit (audit_log table, Web-side auth audit same table).
    /// Scenarios pushed by the C core over UDS have no source IP — pass None for ip.
    pub async fn insert_audit_event(
        &self,
        event: &str,
        actor: Option<&str>,
        ip: Option<&str>,
        target: Option<&str>,
        status: Option<&str>,
        detail: Option<&str>,
    ) -> Result<(), sqlx::Error> {
        let Some(pool) = self.pool.as_ref() else { return Ok(()); };
        sqlx::query(&fix_ph(
            "INSERT INTO audit_log (event, actor, ip, target, status, detail) \
             VALUES ($1, $2, $3, $4, $5, $6)",
            self.backend(),
        ))
        .bind(event)
        .bind(actor)
        .bind(ip)
        .bind(target)
        .bind(status)
        .bind(detail)
        .execute(pool.as_ref())
        .await?;
        Ok(())
    }

    /// session.write: UPSERT real-time call session snapshot (REQ-DATA-SVC-002 C→Web write-through).
    ///
    /// call_id is the unique key; called when the C side pushes SESSION events via data.sock.
    /// from_num / to_num are preserved as existing when empty (early session events may not yet
    /// have the numbers).
    /// Cross-backend upsert syntax differences: mysql ON DUPLICATE KEY UPDATE, pg/sqlite ON CONFLICT DO UPDATE.
    pub async fn upsert_call(
        &self,
        call_id: &str,
        from_num: &str,
        to_num: &str,
        dir: &str,
        state: &str,
        event: &str,
        cause: i32,
        from_ip: &str,
        codec_a: &str,
        codec_b: &str,
        a_peer_ip: &str,
        b_peer_ip: &str,
    ) -> Result<(), sqlx::Error> {
        let Some(pool) = self.pool.as_ref() else { return Ok(()); };

        let now_ms = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_millis() as u64)
            .unwrap_or(0);
        let last_seen = ms_to_iso(now_ms).unwrap_or_else(|| "1970-01-01T00:00:00.000Z".into());

        let sql = match self.backend() {
            "mysql" =>
                "INSERT INTO calls (call_id, from_num, to_num, dir, state, event, cause, \
                     from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip, last_seen) \
                 VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13) \
                 ON DUPLICATE KEY UPDATE \
                     state     = IF(VALUES(state) = '',     calls.state,     VALUES(state)), \
                     event     = IF(VALUES(event) = '',     calls.event,     VALUES(event)), \
                     cause     = VALUES(cause), \
                     last_seen = VALUES(last_seen), \
                     from_num  = IF(VALUES(from_num) = '',  calls.from_num,  VALUES(from_num)), \
                     to_num    = IF(VALUES(to_num)   = '',  calls.to_num,    VALUES(to_num)), \
                     dir       = IF(VALUES(dir)      = '',  calls.dir,       VALUES(dir)), \
                     from_ip   = IF(VALUES(from_ip)  = '',  calls.from_ip,   VALUES(from_ip)), \
                     codec_a   = IF(VALUES(codec_a)  = '',  calls.codec_a,   VALUES(codec_a)), \
                     codec_b   = IF(VALUES(codec_b)  = '',  calls.codec_b,   VALUES(codec_b)), \
                     a_peer_ip = IF(VALUES(a_peer_ip)= '',  calls.a_peer_ip, VALUES(a_peer_ip)), \
                     b_peer_ip = IF(VALUES(b_peer_ip)= '',  calls.b_peer_ip, VALUES(b_peer_ip))",
            _ =>
                "INSERT INTO calls (call_id, from_num, to_num, dir, state, event, cause, \
                     from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip, last_seen) \
                 VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13) \
                 ON CONFLICT(call_id) DO UPDATE SET \
                     state     = CASE WHEN excluded.state    = '' THEN calls.state     ELSE excluded.state     END, \
                     event     = CASE WHEN excluded.event    = '' THEN calls.event     ELSE excluded.event     END, \
                     cause     = excluded.cause, \
                     last_seen = excluded.last_seen, \
                     from_num  = CASE WHEN excluded.from_num = '' THEN calls.from_num  ELSE excluded.from_num  END, \
                     to_num    = CASE WHEN excluded.to_num   = '' THEN calls.to_num    ELSE excluded.to_num    END, \
                     dir       = CASE WHEN excluded.dir      = '' THEN calls.dir       ELSE excluded.dir       END, \
                     from_ip   = CASE WHEN excluded.from_ip   = '' THEN calls.from_ip   ELSE excluded.from_ip   END, \
                     codec_a   = CASE WHEN excluded.codec_a   = '' THEN calls.codec_a   ELSE excluded.codec_a   END, \
                     codec_b   = CASE WHEN excluded.codec_b   = '' THEN calls.codec_b   ELSE excluded.codec_b   END, \
                     a_peer_ip = CASE WHEN excluded.a_peer_ip = '' THEN calls.a_peer_ip ELSE excluded.a_peer_ip END, \
                     b_peer_ip = CASE WHEN excluded.b_peer_ip = '' THEN calls.b_peer_ip ELSE excluded.b_peer_ip END",
        };
        sqlx::query(&fix_ph(sql, self.backend()))
            .bind(call_id)
            .bind(from_num)
            .bind(to_num)
            .bind(dir)
            .bind(state)
            .bind(event)
            .bind(cause as i64)
            .bind(from_ip)
            .bind(codec_a)
            .bind(codec_b)
            .bind(a_peer_ip)
            .bind(b_peer_ip)
            .bind(&last_seen)
            .execute(pool.as_ref())
            .await?;
        Ok(())
    }

    // ---- Phase 1: 异步批量写入 submit_* 方法 ----
    // 所有方法立即返回 Ok(())，实际写入由后台 DbBatch consumer task 执行。
    // pool=None 或 channel 满降级：spawn 独立 task 同步 fallback 写。
    //
    // ⚠️ 关键修复（原 rt.block_on 在 tokio worker 内调 → panic abort → SIGABRT core dump）：
    //    fallback 不能 block_on，因为 submit_* 本身就在 tokio runtime worker 里被调（UDS handler）。
    //    改用 tokio::spawn 独立 task — 不阻塞当前 worker，不 panic，
    //    和 DbBatch consumer 并行执行（独立写 Pool，不抢 batch channel）。
    //
    // closure 必须先于 item 构造 — closure FnOnce 捕获参数的 owned 值（move），
    // 然后 item 用 clone() 的副本；这样 try_send Full 路径下 closure 有自己的 owned copy。

    pub fn submit_session(
        &self,
        call_id: String,
        from_num: String,
        to_num: String,
        dir: String,
        state: String,
        event: String,
        cause: i32,
        from_ip: String,
        codec_a: String,
        codec_b: String,
        a_peer_ip: String,
        b_peer_ip: String,
    ) {
        let Some(batch) = self.batch.as_ref() else { return; };
        // ★ 先 clone 一份给 move 闭包，再用原始参数构造 DbBatchItem
        let call_id_fb = call_id.clone();
        let from_num_fb = from_num.clone();
        let to_num_fb = to_num.clone();
        let dir_fb = dir.clone();
        let state_fb = state.clone();
        let event_fb = event.clone();
        let from_ip_fb = from_ip.clone();
        let codec_a_fb = codec_a.clone();
        let codec_b_fb = codec_b.clone();
        let a_peer_ip_fb = a_peer_ip.clone();
        let b_peer_ip_fb = b_peer_ip.clone();
        let pool_clone = self.pool.clone();
        let backend_owned = self.backend().to_string();
        /* ★ P1-35 FIX: fallback 从 FnOnce() 改成 FnOnce(Arc<Semaphore>) -> bool
         * 非阻塞 try_acquire_owned — OwnedSemaphorePermit 持有 Arc，不借用 sem 生命周期，
         * 可以安全 move 进 tokio::spawn（spawn 需要 'static）。
         * 拿不到 permit 直接 return false（真正丢弃这条 fallback）。
         * permit 被 spawn 的 task 持有，task 结束 drop 时归还 semaphore。 */
        let fallback = move |sem: Arc<tokio::sync::Semaphore>| {
            let Ok(permit) = sem.try_acquire_owned() else {
                warn!("batch channel full + fallback semaphore full — dropping session fallback");
                return false;
            };
            tokio::spawn(async move {
                let _permit = permit;
                if let Some(pool) = pool_clone.as_ref() {
                    // 队满兜底 = 单行版 flush_sessions：写 calls 表（不存在 sessions 表），
                    // 13 列含 last_seen，空值保护 UPSERT，语义必须与批量路径完全一致。
                    let now_ms = std::time::SystemTime::now()
                        .duration_since(std::time::UNIX_EPOCH)
                        .map(|d| d.as_millis() as u64)
                        .unwrap_or(0);
                    let last_seen = ms_to_iso(now_ms)
                        .unwrap_or_else(|| "1970-01-01T00:00:00.000Z".into());
                    let sql = match backend_owned.as_str() {
                        "mysql" =>
                            "INSERT INTO calls (call_id, from_num, to_num, dir, state, event, cause, \
                                 from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip, last_seen) \
                             VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13) \
                             ON DUPLICATE KEY UPDATE \
                                 state     = IF(VALUES(state) = '',     calls.state,     VALUES(state)), \
                                 event     = IF(VALUES(event) = '',     calls.event,     VALUES(event)), \
                                 cause     = VALUES(cause), \
                                 last_seen = VALUES(last_seen), \
                                 from_num  = IF(VALUES(from_num) = '',  calls.from_num,  VALUES(from_num)), \
                                 to_num    = IF(VALUES(to_num)   = '',  calls.to_num,    VALUES(to_num)), \
                                 dir       = IF(VALUES(dir)      = '',  calls.dir,       VALUES(dir)), \
                                 from_ip   = IF(VALUES(from_ip)  = '',  calls.from_ip,   VALUES(from_ip)), \
                                 codec_a   = IF(VALUES(codec_a)  = '',  calls.codec_a,   VALUES(codec_a)), \
                                 codec_b   = IF(VALUES(codec_b)  = '',  calls.codec_b,   VALUES(codec_b)), \
                                 a_peer_ip = IF(VALUES(a_peer_ip)= '',  calls.a_peer_ip, VALUES(a_peer_ip)), \
                                 b_peer_ip = IF(VALUES(b_peer_ip)= '',  calls.b_peer_ip, VALUES(b_peer_ip))",
                        _ =>
                            "INSERT INTO calls (call_id, from_num, to_num, dir, state, event, cause, \
                                 from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip, last_seen) \
                             VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13) \
                             ON CONFLICT(call_id) DO UPDATE SET \
                                 state     = CASE WHEN excluded.state    = '' THEN calls.state     ELSE excluded.state     END, \
                                 event     = CASE WHEN excluded.event    = '' THEN calls.event     ELSE excluded.event     END, \
                                 cause     = excluded.cause, \
                                 last_seen = excluded.last_seen, \
                                 from_num  = CASE WHEN excluded.from_num = '' THEN calls.from_num  ELSE excluded.from_num  END, \
                                 to_num    = CASE WHEN excluded.to_num   = '' THEN calls.to_num    ELSE excluded.to_num    END, \
                                 dir       = CASE WHEN excluded.dir      = '' THEN calls.dir       ELSE excluded.dir       END, \
                                 from_ip   = CASE WHEN excluded.from_ip   = '' THEN calls.from_ip   ELSE excluded.from_ip   END, \
                                 codec_a   = CASE WHEN excluded.codec_a   = '' THEN calls.codec_a   ELSE excluded.codec_a   END, \
                                 codec_b   = CASE WHEN excluded.codec_b   = '' THEN calls.codec_b   ELSE excluded.codec_b   END, \
                                 a_peer_ip = CASE WHEN excluded.a_peer_ip = '' THEN calls.a_peer_ip ELSE excluded.a_peer_ip END, \
                                 b_peer_ip = CASE WHEN excluded.b_peer_ip = '' THEN calls.b_peer_ip ELSE excluded.b_peer_ip END",
                    };
                    let sql = fix_ph(sql, &backend_owned);
                    if let Err(e) = sqlx::query(&sql)
                        .bind(&call_id_fb).bind(&from_num_fb).bind(&to_num_fb).bind(&dir_fb)
                        .bind(&state_fb).bind(&event_fb).bind(cause as i64)
                        .bind(&from_ip_fb).bind(&codec_a_fb).bind(&codec_b_fb)
                        .bind(&a_peer_ip_fb).bind(&b_peer_ip_fb)
                        .bind(&last_seen)
                        .execute(pool.as_ref())
                        .await
                    {
                        warn!(call_id = %call_id_fb, error = %e,
                              "session fallback write FAILED (batch channel full)");
                    }
                }
            });
            true  /* ★ P1-35: fallback spawn 成功拿到 sem */
        };
        let item = DbBatchItem::Session {
            call_id, from_num, to_num, dir, state, event, cause,
            from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip,
        };
        batch.try_send(item, fallback);
    }

    #[allow(clippy::too_many_arguments)]
    pub fn submit_register(
        &self,
        user_name: String,
        contact: Option<String>,
        instance_id: String,
        agent: Option<String>,
        expires_sec: u32,
        received_ip: Option<String>,
        received_port: Option<i64>,
        nat_detected: Option<i64>,
        public_contact: Option<String>,
        transport: Option<String>,
    ) {
        let Some(batch) = self.batch.as_ref() else { return; };
        // ★ clone 给 move 闭包一份，原始参数移交给 DbBatchItem
        let user_name_fb = user_name.clone();
        let contact_fb = contact.clone();
        let instance_id_fb = instance_id.clone();
        let agent_fb = agent.clone();
        let received_ip_fb = received_ip.clone();
        let public_contact_fb = public_contact.clone();
        let transport_fb = transport.clone();
        let pool_clone = self.pool.clone();
        let backend_clone = self.backend.clone();
        /* ★ P1-35 FIX: submit_register 第一个 fallback（DELETE expires=0 分支）*/
        let fallback = move |sem: Arc<tokio::sync::Semaphore>| {
            let Ok(permit) = sem.try_acquire_owned() else {
                warn!("batch channel full + fallback semaphore full — dropping register-delete fallback");
                return false;
            };
            tokio::spawn(async move {
                let _permit = permit;
                let Some(pool) = pool_clone.as_ref() else { return; };
                if expires_sec == 0 {
                    let r = sqlx::query(&fix_ph(
                        "DELETE FROM registrations WHERE user_name = $1 AND instance_id = $2",
                        backend_clone.as_deref().unwrap_or("sqlite"),
                    ))
                    .bind(&user_name_fb).bind(&instance_id_fb)
                    .execute(pool.as_ref()).await;
                    if let Err(e) = r {
                        warn!(user = %user_name_fb, instance = %instance_id_fb, error = %e,
                              "registration unregister fallback write FAILED (batch channel full)");
                    }
                    return;
                }
                let now_ms = std::time::SystemTime::now()
                    .duration_since(std::time::UNIX_EPOCH)
                    .map(|d| d.as_millis() as u64).unwrap_or(0);
                let expires_at = ms_to_iso(now_ms + expires_sec as u64 * 1000);
                let updated_at = ms_to_iso(now_ms);
                let received_ip  = received_ip_fb.as_deref().and_then(|s| if s.is_empty() { None } else { Some(s) });
                let public_contact = public_contact_fb.as_deref().and_then(|s| if s.is_empty() { None } else { Some(s) });
                let transport    = transport_fb.as_deref().and_then(|s| if s.is_empty() { None } else { Some(s) });
                let sql = match backend_clone.as_deref() {
                    Some("sqlite") | Some("postgres") => {
                        "INSERT INTO registrations \
                         (user_name, contact, instance_id, agent, expires_at, updated_at, \
                          received_ip, received_port, nat_detected, public_contact, transport) \
                         VALUES (?,?,?,?,?,?,?,?,?,?,?) \
                         ON CONFLICT(user_name, instance_id) DO UPDATE SET \
                         contact=excluded.contact, expires_at=excluded.expires_at, \
                         updated_at=excluded.updated_at, received_ip=excluded.received_ip, \
                         received_port=excluded.received_port, nat_detected=excluded.nat_detected, \
                         public_contact=excluded.public_contact, transport=excluded.transport"
                    }
                    Some("mysql") => {
                        "INSERT INTO registrations \
                         (user_name, contact, instance_id, agent, expires_at, updated_at, \
                          received_ip, received_port, nat_detected, public_contact, transport) \
                         VALUES (?,?,?,?,?,?,?,?,?,?,?) \
                         ON DUPLICATE KEY UPDATE \
                         contact=VALUES(contact), expires_at=VALUES(expires_at), \
                         updated_at=VALUES(updated_at), received_ip=VALUES(received_ip), \
                         received_port=VALUES(received_port), nat_detected=VALUES(nat_detected), \
                         public_contact=VALUES(public_contact), transport=VALUES(transport)"
                    }
                    _ => {
                        "INSERT OR REPLACE INTO registrations \
                         (user_name, contact, instance_id, agent, expires_at, updated_at, \
                          received_ip, received_port, nat_detected, public_contact, transport) \
                         VALUES (?,?,?,?,?,?,?,?,?,?,?)"
                    }
                };
                let received_port_i64 = received_port.unwrap_or(0);
                let nat_detected_i64  = nat_detected.unwrap_or(0);
                let r = sqlx::query(&fix_ph(sql, backend_clone.as_deref().unwrap_or("sqlite")))
                    .bind(&user_name_fb).bind(contact_fb.as_deref()).bind(&instance_id_fb)
                    .bind(agent_fb.as_deref()).bind(&expires_at).bind(&updated_at)
                    .bind(received_ip).bind(received_port_i64).bind(nat_detected_i64)
                    .bind(public_contact).bind(transport)
                    .execute(pool.as_ref()).await;
                if let Err(e) = r {
                    warn!(user = %user_name_fb, instance = %instance_id_fb, error = %e,
                          "registration upsert fallback write FAILED (batch channel full)");
                }
            });
            true  /* ★ P1-35 */
        };
        let item = DbBatchItem::Register {
            user_name, contact, instance_id, agent, expires_sec,
            received_ip, received_port, nat_detected,
            public_contact, transport,
        };
        batch.try_send(item, fallback);
    }

    #[allow(clippy::too_many_arguments)]
    pub fn submit_cdr(
        &self,
        call_id: String,
        tenant: Option<String>,
        from_num: String,
        to_num: String,
        trunk: Option<String>,
        rec_path: Option<String>,
        dir: String,
        phase: String,
        disposition: String,
        start_ms: u64,
        answer_ms: u64,
        end_ms: u64,
        billsec: u32,
        duration_s: u32,
        cause: i32,
        emergency: bool,
        from_ip: Option<String>,
        codec_a: Option<String>,
        codec_b: Option<String>,
        a_peer_ip: Option<String>,
        b_peer_ip: Option<String>,
        is_malicious: u8,
        threat_reason: Option<String>,
        /* ---- 需求 V1.2：中继分列 + 命中规则 + 计费归属腿（None = 旧 C 未发送） ----
         * 约定：rule_id=0 → None（落库 NULL）；bill_inbound=-1 → None。 */
        rule_id: Option<i64>,
        trunk_in: Option<String>,
        trunk_out: Option<String>,
        bill_inbound: Option<i64>,
        /* ---- billing snapshot (END only; None = 旧 C 未发送) ---- */
        account_key: Option<String>,
        matched_prefix: Option<String>,
        rate_plan_id: Option<i64>,
        billing_unit: Option<i64>,
        unit_price_uc: Option<i64>,
        cycles: Option<i64>,
        charge_uc: Option<i64>,
        /* ---- 双腿号码（桥接场景 A/B 腿对端号码；None = 旧 C 未发送） ---- */
        a_leg_number: Option<String>,
        b_leg_number: Option<String>,
    ) {
        let Some(batch) = self.batch.as_ref() else { return; };
        /* 0 → NULL（rule_id）、-1 → NULL（bill_inbound）：报表分组依赖这个收敛 */
        let rule_id = rule_id.filter(|v| *v != 0);
        let bill_inbound = bill_inbound.filter(|v| *v >= 0);
        // ★ clone 给 move 闭包一份，原始参数移交给 DbBatchItem
        let call_id_fb = call_id.clone();
        let tenant_fb = tenant.clone();
        let from_num_fb = from_num.clone();
        let to_num_fb = to_num.clone();
        let trunk_fb = trunk.clone();
        let rec_path_fb = rec_path.clone();
        let dir_fb = dir.clone();
        let phase_fb = phase.clone();
        let disposition_fb = disposition.clone();
        let from_ip_fb = from_ip.clone();
        let codec_a_fb = codec_a.clone();
        let codec_b_fb = codec_b.clone();
        let a_peer_ip_fb = a_peer_ip.clone();
        let b_peer_ip_fb = b_peer_ip.clone();
        let threat_reason_fb = threat_reason.clone();
        let a_leg_number_fb = a_leg_number.clone();
        let b_leg_number_fb = b_leg_number.clone();
        let trunk_in_fb = trunk_in.clone();
        let trunk_out_fb = trunk_out.clone();
        let account_key_fb = account_key.clone();
        let matched_prefix_fb = matched_prefix.clone();
        let pool_clone = self.pool.clone();
        let backend_owned = self.backend().to_string();
        /* ★ P1-35 FIX: fallback 从 FnOnce() 改成 FnOnce(Arc<Semaphore>) -> bool
         * 非阻塞 try_acquire_owned — OwnedSemaphorePermit 持有 Arc，不借用 sem 生命周期，
         * 可以安全 move 进 tokio::spawn（spawn 需要 'static）。
         * 拿不到 permit 直接 return false（真正丢弃这条 fallback）。
         * permit 被 spawn 的 task 持有，task 结束 drop 时归还 semaphore。 */
        let fallback = move |sem: Arc<tokio::sync::Semaphore>| {
            let Ok(permit) = sem.try_acquire_owned() else {
                warn!("batch channel full + fallback semaphore full — dropping session fallback");
                return false;
            };
            tokio::spawn(async move {
                let _permit = permit;
                if let Some(pool) = pool_clone.as_ref() {
                    // 队满兜底 = 单行版 flush_cdrs：写 cdr 表（11 列），
                    // tenant/trunk/dir/phase 等无独立列，统一塞进 metadata JSON。
                    // 注意：批量路径不写 runtime_state，兜底也不写，保持两条路径等价。
                    let start_iso = ms_to_iso(start_ms);
                    let answer_iso = if answer_ms > 0 { ms_to_iso(answer_ms) } else { None };
                    let end_iso = if end_ms > 0 { ms_to_iso(end_ms) } else { None };

                    let mut meta_obj = serde_json::json!({
                        "tenant": &tenant_fb,
                        "trunk": &trunk_fb,
                        "rec_path": &rec_path_fb,
                        "dir": &dir_fb,
                        "phase": &phase_fb,
                        "answer_ms": answer_ms,
                        "billsec": billsec,
                        "emergency": emergency,
                        "is_malicious": is_malicious,
                        "threat_reason": &threat_reason_fb,
                        "from_ip": &from_ip_fb,
                    });
                    if let Some(s) = from_ip_fb.as_deref()   { if !s.is_empty() { meta_obj["from_ip"]   = serde_json::Value::String(s.to_string()); } }
                    if let Some(s) = codec_a_fb.as_deref()   { if !s.is_empty() { meta_obj["codec_a"]   = serde_json::Value::String(s.to_string()); } }
                    if let Some(s) = codec_b_fb.as_deref()   { if !s.is_empty() { meta_obj["codec_b"]   = serde_json::Value::String(s.to_string()); } }
                    if let Some(s) = a_peer_ip_fb.as_deref() { if !s.is_empty() { meta_obj["a_peer_ip"] = serde_json::Value::String(s.to_string()); } }
                    if let Some(s) = b_peer_ip_fb.as_deref() { if !s.is_empty() { meta_obj["b_peer_ip"] = serde_json::Value::String(s.to_string()); } }
                    if let Some(s) = a_leg_number_fb.as_deref() { if !s.is_empty() { meta_obj["a_leg_number"] = serde_json::Value::String(s.to_string()); } }
                    if let Some(s) = b_leg_number_fb.as_deref() { if !s.is_empty() { meta_obj["b_leg_number"] = serde_json::Value::String(s.to_string()); } }
                    let metadata = meta_obj.to_string();

                    let sql = match backend_owned.as_str() {
                        "mysql" =>
                            "INSERT INTO cdr \
                             (call_id, caller, callee, start_time, answer_time, end_time, \
                              duration_sec, billsec, cause_code, cause_text, metadata, \
                              start_ms, dir, rule_id, trunk_in, trunk_out, bill_inbound, \
                              account_key, matched_prefix, rate_plan_id, billing_unit, \
                              unit_price_uc, cycles, charge_uc) \
                             VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,$20,$21,$22,$23,$24) \
                             ON DUPLICATE KEY UPDATE \
                             answer_time = COALESCE(VALUES(answer_time), cdr.answer_time), \
                             end_time    = COALESCE(VALUES(end_time),    cdr.end_time), \
                             duration_sec = VALUES(duration_sec), \
                             billsec     = VALUES(billsec), \
                             cause_code  = VALUES(cause_code), \
                             cause_text  = VALUES(cause_text), \
                             metadata    = VALUES(metadata), \
                             start_ms      = COALESCE(VALUES(start_ms),      cdr.start_ms), \
                             dir           = COALESCE(VALUES(dir),           cdr.dir), \
                             rule_id       = COALESCE(VALUES(rule_id),       cdr.rule_id), \
                             trunk_in      = COALESCE(VALUES(trunk_in),      cdr.trunk_in), \
                             trunk_out     = COALESCE(VALUES(trunk_out),     cdr.trunk_out), \
                             bill_inbound  = COALESCE(VALUES(bill_inbound),  cdr.bill_inbound), \
                             account_key   = COALESCE(VALUES(account_key),   cdr.account_key), \
                             matched_prefix= COALESCE(VALUES(matched_prefix),cdr.matched_prefix), \
                             rate_plan_id  = COALESCE(VALUES(rate_plan_id),  cdr.rate_plan_id), \
                             billing_unit  = COALESCE(VALUES(billing_unit),  cdr.billing_unit), \
                             unit_price_uc = COALESCE(VALUES(unit_price_uc), cdr.unit_price_uc), \
                             cycles        = COALESCE(VALUES(cycles),        cdr.cycles), \
                             charge_uc     = COALESCE(VALUES(charge_uc),     cdr.charge_uc)",
                        _ =>
                            "INSERT INTO cdr \
                             (call_id, caller, callee, start_time, answer_time, end_time, \
                              duration_sec, billsec, cause_code, cause_text, metadata, \
                              start_ms, dir, rule_id, trunk_in, trunk_out, bill_inbound, \
                              account_key, matched_prefix, rate_plan_id, billing_unit, \
                              unit_price_uc, cycles, charge_uc) \
                             VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,$20,$21,$22,$23,$24) \
                             ON CONFLICT(call_id, start_time) DO UPDATE SET \
                             answer_time = COALESCE(excluded.answer_time, cdr.answer_time), \
                             end_time    = COALESCE(excluded.end_time,    cdr.end_time), \
                             duration_sec = excluded.duration_sec, \
                             billsec     = excluded.billsec, \
                             cause_code  = excluded.cause_code, \
                             cause_text  = excluded.cause_text, \
                             metadata    = excluded.metadata, \
                             start_ms      = COALESCE(excluded.start_ms,      cdr.start_ms), \
                             dir           = COALESCE(excluded.dir,           cdr.dir), \
                             rule_id       = COALESCE(excluded.rule_id,       cdr.rule_id), \
                             trunk_in      = COALESCE(excluded.trunk_in,      cdr.trunk_in), \
                             trunk_out     = COALESCE(excluded.trunk_out,     cdr.trunk_out), \
                             bill_inbound  = COALESCE(excluded.bill_inbound,  cdr.bill_inbound), \
                             account_key   = COALESCE(excluded.account_key,   cdr.account_key), \
                             matched_prefix= COALESCE(excluded.matched_prefix,cdr.matched_prefix), \
                             rate_plan_id  = COALESCE(excluded.rate_plan_id,  cdr.rate_plan_id), \
                             billing_unit  = COALESCE(excluded.billing_unit,  cdr.billing_unit), \
                             unit_price_uc = COALESCE(excluded.unit_price_uc, cdr.unit_price_uc), \
                             cycles        = COALESCE(excluded.cycles,        cdr.cycles), \
                             charge_uc     = COALESCE(excluded.charge_uc,     cdr.charge_uc)",
                    };
                    // 兼容尚未升级的 C 侧：老事件只有 trunk + dir，没有 trunk_in/trunk_out，
                    // 按 dir 兜底映射，避免中继报表空白（同 batch.rs 的处理）。
                    let (ti_fb, to_fb): (Option<&str>, Option<&str>) =
                        if trunk_in_fb.is_some() || trunk_out_fb.is_some() {
                            (trunk_in_fb.as_deref(), trunk_out_fb.as_deref())
                        } else {
                            match (trunk_fb.as_deref().filter(|s| !s.is_empty()), dir_fb.as_str()) {
                                (Some(t), "inbound") => (Some(t), None),
                                (Some(t), "outbound") => (None, Some(t)),
                                _ => (None, None),
                            }
                        };
                    let sql = fix_ph(sql, &backend_owned);
                    if let Err(e) = sqlx::query(&sql)
                        .bind(&call_id_fb)
                        .bind(&from_num_fb)
                        .bind(&to_num_fb)
                        .bind(start_iso)
                        .bind(answer_iso)
                        .bind(end_iso)
                        .bind(duration_s as i64)
                        .bind(billsec as i64)
                        .bind(cause as i64)
                        .bind(&disposition_fb)
                        .bind(metadata)
                        .bind(if start_ms > 0 { Some(start_ms as i64) } else { None })
                        .bind(dir_fb.as_str())
                        .bind(rule_id)
                        .bind(ti_fb)
                        .bind(to_fb)
                        .bind(bill_inbound)
                        .bind(account_key_fb.as_deref())
                        .bind(matched_prefix_fb.as_deref())
                        .bind(rate_plan_id)
                        .bind(billing_unit)
                        .bind(unit_price_uc)
                        .bind(cycles)
                        .bind(charge_uc)
                        .execute(pool.as_ref())
                        .await
                    {
                        warn!(call_id = %call_id_fb, error = %e,
                              "cdr fallback write FAILED (batch channel full)");
                    }
                }
            });
            true  /* ★ P1-35 */
        };
        let item = DbBatchItem::Cdr {
            call_id, tenant, from_num, to_num, trunk, rec_path,
            dir, phase, disposition,
            start_ms, answer_ms, end_ms, billsec, duration_s, cause, emergency,
            from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip,
            is_malicious, threat_reason,
            rule_id, trunk_in, trunk_out, bill_inbound,
            account_key, matched_prefix, rate_plan_id, billing_unit,
            unit_price_uc, cycles, charge_uc,
            a_leg_number, b_leg_number,
        };
        batch.try_send(item, fallback);
    }

    pub fn submit_runtime(
        &self,
        call_id: String,
        state: String,
        detail: Option<String>,
    ) {
        let Some(batch) = self.batch.as_ref() else { return; };
        let call_id_fb = call_id.clone();
        let state_fb = state.clone();
        let detail_fb = detail.clone();
        let pool_clone = self.pool.clone();
        let backend_owned = self.backend().to_string();
        /* ★ P1-35 FIX: fallback 从 FnOnce() 改成 FnOnce(Arc<Semaphore>) -> bool
         * 非阻塞 try_acquire_owned — OwnedSemaphorePermit 持有 Arc，不借用 sem 生命周期，
         * 可以安全 move 进 tokio::spawn（spawn 需要 'static）。
         * 拿不到 permit 直接 return false（真正丢弃这条 fallback）。
         * permit 被 spawn 的 task 持有，task 结束 drop 时归还 semaphore。 */
        let fallback = move |sem: Arc<tokio::sync::Semaphore>| {
            let Ok(permit) = sem.try_acquire_owned() else {
                warn!("batch channel full + fallback semaphore full — dropping session fallback");
                return false;
            };
            tokio::spawn(async move {
                let _permit = permit;
                if let Some(pool) = pool_clone.as_ref() {
                    // 队满兜底 = 单行版 flush_runtimes：runtime_state 3 列纯 INSERT，
                    // 没有 phase_time 列，也没有 (call_id, state) 唯一约束，故不带冲突子句。
                    let sql = fix_ph(
                        "INSERT INTO runtime_state (call_id, state, detail) VALUES ($1, $2, $3)",
                        &backend_owned,
                    );
                    if let Err(e) = sqlx::query(&sql)
                        .bind(&call_id_fb).bind(&state_fb).bind(detail_fb.as_deref())
                        .execute(pool.as_ref())
                        .await
                    {
                        warn!(call_id = %call_id_fb, state = %state_fb, error = %e,
                              "runtime fallback write FAILED (batch channel full)");
                    }
                }
            });
            true  /* ★ P1-35 */
        };
        let item = DbBatchItem::Runtime {
            call_id: call_id.clone(), state: state.clone(), detail: detail.clone(),
        };
        batch.try_send(item, fallback);
    }
}

/// Web admin user (returned from web_users table queries).
#[derive(Clone, Debug, sqlx::FromRow)]
pub struct WebUser {
    pub id: i64,
    pub username: String,
    pub role: String,
    pub password_phc: String,
    pub enabled: i64,
    /// ★ P1-32: None=平台管理员（L0），Some(id)=租户内账号。
    /// 向后兼容：老用户 migration 前默认 None，需要显式 ALTER 补值。
    pub tenant_id: Option<i64>,
}

async fn connect_and_migrate(dsn: &str) -> Result<Pool<Any>, sqlx::Error> {
    use std::time::Duration;
    sqlx::any::install_default_drivers();
    let backend = scheme(dsn);

    use sqlx::pool::PoolOptions;
    let mut builder = PoolOptions::<Any>::new();

    if backend == "sqlite" {
        let max_conns = if dsn.contains(":memory:") { 1 } else { 4 };
        builder = builder
            .max_connections(max_conns)
            .acquire_timeout(Duration::from_secs(5))
            .idle_timeout(Duration::from_secs(300))
            .max_lifetime(Duration::from_secs(3600))
            .after_connect(|conn, _meta| {
            Box::pin(async move {
                let c = &mut *conn;
                let _ = sqlx::query("PRAGMA busy_timeout=5000").execute(&mut *c).await;
                if let Ok(r) = sqlx::query("PRAGMA journal_mode=WAL").execute(&mut *c).await {
                    let _ = r;
                    let _ = sqlx::query("PRAGMA synchronous=NORMAL").execute(&mut *c).await;
                }
                let _ = sqlx::query("PRAGMA wal_autocheckpoint=1000").execute(&mut *c).await;
                let _ = sqlx::query("PRAGMA auto_vacuum=INCREMENTAL").execute(&mut *c).await;
                let _ = sqlx::query("PRAGMA foreign_keys=ON").execute(&mut *c).await;
                Ok::<(), sqlx::Error>(())
            })
        });
    } else {
        if let Ok(v) = std::env::var("NSBC_DB_POOL_MAX") {
            if let Ok(n) = v.parse::<u32>() {
                if n > 0 {
                    builder = builder.max_connections(n);
                }
            }
        }
        builder = builder
            .acquire_timeout(Duration::from_secs(5))
            .idle_timeout(Duration::from_secs(300))
            .max_lifetime(Duration::from_secs(3600));
    }

    let pool = builder.connect(dsn).await?;
    run_migrations(&pool, backend).await?;
    Ok(pool)
}
