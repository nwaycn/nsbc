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
use std::time::Duration;

use md5::{Md5, Digest};
use sqlx::{Any, Pool, Row};
use tokio::sync::mpsc;
use tracing::{info, warn, error};

// sqlx Any driver reads SQLite INTEGER as i64, but the business layer needs bool.
// Solution: the FromRow struct stores as i64; serde output auto-converts to bool.
mod bool_i64 {
    use serde::ser::Serializer;
    pub fn serialize<S: Serializer>(v: &i64, s: S) -> Result<S::Ok, S::Error> {
        s.serialize_bool(*v != 0)
    }
}

/// 把 DB 里存的 JSON 文本（String）在 serde 序列化/反序列化时还原成
/// 真正的 `serde_json::Value` 节点。这样推给 C 端的 JSON 里 `app_chain`
/// 字段就是裸数组 `[{...}]`，而不是带转义的字符串 `"[{...}]"`。
///
/// 双向契约：
///  serialize (DB → 前端): String → parse 成 Value → 序列化成真正 JSON object/array
///  deserialize (前端 → DB):
///    - 前端发 JSON string "{"a":1}" → serde 解成 Value::String → 再 parse 取裸 JSON text
///    - 前端发 JSON object {"a":1} → Value::Object → 直接 to_string 存 DB
mod json_text_as_value {
    use serde::{Deserialize, Deserializer, Serialize, Serializer};
    pub fn serialize<S: Serializer>(v: &String, s: S) -> Result<S::Ok, S::Error> {
        let trimmed = v.trim();
        if trimmed.is_empty() || trimmed == "null" {
            return serde_json::Value::Array(vec![]).serialize(s);
        }
        match serde_json::from_str::<serde_json::Value>(trimmed) {
            Ok(val) => val.serialize(s),
            Err(_) => s.serialize_str(v),
        }
    }
    pub fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<String, D::Error> {
        let val = serde_json::Value::deserialize(d)?;
        match val {
            // 前端发 JSON 字符串 "{"a":1}" → 再 parse 一次取裸 JSON text
            serde_json::Value::String(s) => {
                match serde_json::from_str::<serde_json::Value>(&s) {
                    Ok(v) => Ok(v.to_string()),
                    Err(_) => Ok(s),
                }
            }
            // 前端直接发 JSON object/array/number → 直接 to_string（就是合法 JSON）
            other => Ok(other.to_string()),
        }
    }
}


fn scheme(dsn: &str) -> &str {
    if let Some((s, _)) = dsn.split_once("://") { s }
    else if let Some((s, _)) = dsn.split_once(':') { s }
    else { "?" }
}

fn db_error_kind(error: &sqlx::Error) -> &'static str {
    match error {
        sqlx::Error::Configuration(_) => "configuration",
        sqlx::Error::Database(_) => "database",
        sqlx::Error::Io(_) => "io",
        _ => "other",
    }
}

/// Extract the full DB file path from a sqlite DSN (absolute or relative).
/// Rules (aligned with resolve_dsn_path):
///   total slashes after "sqlite:" >= 3 → absolute path (re-prepend leading /)
///   total slashes after "sqlite:" < 3 → relative path
fn sqlite_file_path(dsn: &str) -> Option<std::path::PathBuf> {
    if dsn.contains(":memory:") { return None; }

    let rest = dsn.strip_prefix("sqlite:")?;
    let leading_slashes = rest.chars().take_while(|c| *c == '/').count();
    let path_part = rest.trim_start_matches('/');
    if path_part.is_empty() { return None; }

    // total slashes >= 3 → absolute path (prepend leading /)
    let file_path = if leading_slashes >= 3 {
        format!("/{}", path_part)
    } else {
        path_part.to_string()
    };
    Some(std::path::PathBuf::from(file_path))
}

fn sqlite_parent_dir(dsn: &str) -> Option<std::path::PathBuf> {
    let fp = sqlite_file_path(dsn)?;
    fp.parent().map(|d| d.to_path_buf())
}

/// SIP Digest HA1 = md5(username:realm:password) — used throughout the module
pub fn ha1_of(username: &str, realm: &str, password: &str) -> String {
    let h = Md5::digest(format!("{username}:{realm}:{password}").as_bytes());
    h.iter().map(|b| format!("{b:02x}")).collect()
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

    /// Get the underlying pool reference. Returns None when not configured.
    pub fn pool(&self) -> Option<&Pool<Any>> { self.pool.as_ref().map(|a| a.as_ref()) }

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
    /// Called at startup: checks whether an enabled=1 user already exists; injects
    /// the default admin if not.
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
                let sql = match self.backend() {
                    "postgres" =>
                        "UPDATE web_users SET role = $1, password_phc = $2, enabled = 1, \
                         updated_at = to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') \
                            || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z' \
                         WHERE id = $3",
                    _ =>
                        "UPDATE web_users SET role = $1, password_phc = $2, enabled = 1 \
                         WHERE id = $3",
                };
                match sqlx::query(sql)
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

        // expires_at is TEXT (ISO 8601) on all 3 backends; current-time literal
        // must match backend's NOW()-as-text function.
        let now_sql = match backend {
            "sqlite"   => "datetime('now')",
            "postgres" => "NOW()::text",
            _          => "CAST(CURRENT_TIMESTAMP AS CHAR)", // mysql
        };

        let mut clauses: Vec<String> = vec![format!("expires_at > {now_sql}")];
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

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
        let now_sql = match backend {
            "sqlite"   => "datetime('now')",
            "postgres" => "NOW()::text",
            _          => "CAST(CURRENT_TIMESTAMP AS CHAR)",
        };
        let sql = fix_ph(
            &format!("SELECT COUNT(*) FROM registrations WHERE expires_at > {now_sql}"),
            backend,
        );
        sqlx::query_scalar::<_, i64>(&sql).fetch_one(pool).await
            .map_err(|e| e.into())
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
    ) {
        let Some(batch) = self.batch.as_ref() else { return; };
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
                    let metadata = meta_obj.to_string();

                    let sql = match backend_owned.as_str() {
                        "mysql" =>
                            "INSERT INTO cdr \
                             (call_id, caller, callee, start_time, answer_time, end_time, \
                              duration_sec, billsec, cause_code, cause_text, metadata) \
                             VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11) \
                             ON DUPLICATE KEY UPDATE \
                             answer_time = COALESCE(VALUES(answer_time), cdr.answer_time), \
                             end_time    = COALESCE(VALUES(end_time),    cdr.end_time), \
                             duration_sec = VALUES(duration_sec), \
                             billsec     = VALUES(billsec), \
                             cause_code  = VALUES(cause_code), \
                             cause_text  = VALUES(cause_text), \
                             metadata    = VALUES(metadata)",
                        _ =>
                            "INSERT INTO cdr \
                             (call_id, caller, callee, start_time, answer_time, end_time, \
                              duration_sec, billsec, cause_code, cause_text, metadata) \
                             VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11) \
                             ON CONFLICT(call_id) DO UPDATE SET \
                             answer_time = COALESCE(excluded.answer_time, cdr.answer_time), \
                             end_time    = COALESCE(excluded.end_time,    cdr.end_time), \
                             duration_sec = excluded.duration_sec, \
                             billsec     = excluded.billsec, \
                             cause_code  = excluded.cause_code, \
                             cause_text  = excluded.cause_text, \
                             metadata    = excluded.metadata",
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

// ============================================================================
// Phase 1: 异步批量写入 — DbBatchItem / DbBatch / batch consumer
// ============================================================================

/// 批量写入项 — 4 种 C→Web 高频写路径
#[derive(Debug, Clone)]
pub enum DbBatchItem {
    Session {
        call_id: String, from_num: String, to_num: String, dir: String,
        state: String, event: String, cause: i32,
        from_ip: String, codec_a: String, codec_b: String,
        a_peer_ip: String, b_peer_ip: String,
    },
    Register {
        user_name: String, contact: Option<String>, instance_id: String,
        agent: Option<String>, expires_sec: u32,
        received_ip: Option<String>, received_port: Option<i64>,
        nat_detected: Option<i64>, public_contact: Option<String>, transport: Option<String>,
    },
    Cdr {
        call_id: String, tenant: Option<String>, from_num: String, to_num: String,
        trunk: Option<String>, rec_path: Option<String>, dir: String, phase: String,
        disposition: String, start_ms: u64, answer_ms: u64, end_ms: u64,
        billsec: u32, duration_s: u32, cause: i32, emergency: bool,
        from_ip: Option<String>, codec_a: Option<String>, codec_b: Option<String>,
        a_peer_ip: Option<String>, b_peer_ip: Option<String>,
        is_malicious: u8, threat_reason: Option<String>,
    },
    Runtime {
        call_id: String, state: String, detail: Option<String>,
    },
}

/// 批量写入协调器 — 单 mpsc 通道收 4 类 item，分桶聚合后 flush。
///
/// 设计要点：
///   - 单 channel + consumer task（不是 4 个 channel），简化生命周期
///   - 分桶：sessions / registers / cdrs / runtimes 各自独立 Vec
///   - 双触发：MAX_BATCH 满立即 flush 该桶；FLUSH_INTERVAL 到时 flush 全部非空桶
///   - pool=None 时 DbBatch 不 spawn，Db submit_* 直接 return（见 Db::from_dsn）
///   - 队满：submit 侧 try_send → spawn fallback task（⚠️ P1-35 已加 Semaphore 限流）
///
/// ★ P1-35: fallback 限流
///   - fallback_sem = Semaphore(16) 限制同时最多 16 个 fallback spawn
///   - channel_full_count = AtomicU64 累计队满次数（暴露到 /metrics）
///   - 防止 4096 条 spawn 同时抢 pool → SQLite 单写者正反馈雪崩
pub struct DbBatch {
    tx: mpsc::Sender<DbBatchItem>,
    #[allow(dead_code)]
    pool: Arc<Pool<Any>>,
    #[allow(dead_code)]
    backend: &'static str,
    /* ★ P1-35: fallback spawn 限流 */
    fallback_sem: Arc<tokio::sync::Semaphore>,
    /* ★ P1-35: channel_full 累计计数（metrics 用） */
    pub channel_full_count: Arc<std::sync::atomic::AtomicU64>,
}

impl DbBatch {
    /// 单通道容量 — 给 Web 端缓冲，约为 C 端 UDS ring(1024) 的 4 倍
    pub const CHANNEL_CAP: usize = 4096;
    /// 每桶最大批量 — 超过立即 flush
    pub const MAX_BATCH: usize = 100;
    /// 时间窗口 flush 间隔（毫秒）
    pub const FLUSH_INTERVAL_MS: u64 = 100;
    /* ★ P1-35: fallback spawn 并发上限 */
    pub const FALLBACK_MAX_CONCURRENT: usize = 16;

    /// 创建 DbBatch + 返回 rx 给调用方 spawn consumer。
    /// 这样 DbBatch 本身不持有 rx（避免 `&self` 限制），consumer 在 from_dsn 里直接 spawn。
    pub fn new(pool: Arc<Pool<Any>>, backend: &str) -> (Self, mpsc::Receiver<DbBatchItem>) {
        let backend = match backend {
            "sqlite" => "sqlite",
            "postgres" => "postgres",
            "mysql" => "mysql",
            _ => "none",
        };
        let (tx, rx) = mpsc::channel::<DbBatchItem>(Self::CHANNEL_CAP);
        (Self {
            tx, pool, backend,
            fallback_sem: Arc::new(tokio::sync::Semaphore::new(Self::FALLBACK_MAX_CONCURRENT)),
            channel_full_count: Arc::new(std::sync::atomic::AtomicU64::new(0)),
        }, rx)
    }

    /// try_send — 队满时调用 fallback closure。
    /// ★ P1-35: fallback closure 内部 spawn 必须先 `sem.acquire().await`，
    /// 超出并发上限则 **丢弃该条 fallback + 记 warn 日志**（channel_full_count 继续递增）。
    /// 不再 spawn 爆炸 → 防止 DB 抖动正反馈。
    ///
    /// 返回值：
    ///   Ok(()) — channel 未满，item 已入队
    ///   Err(fallback_executed) — 队满，fallback 已被调用（返回 true 表示 spawn 成功拿到 sem，
    ///     false 表示 sem 也满了 → 真正丢弃一条 fallback）
    #[inline]
    pub fn try_send<F: FnOnce(Arc<tokio::sync::Semaphore>) -> bool>(
        &self,
        item: DbBatchItem,
        fallback: F,
    ) -> bool {
        match self.tx.try_send(item) {
            Ok(()) => true,
            Err(mpsc::error::TrySendError::Full(_item)) => {
                /* ★ P1-35: 队满计数（metrics 暴露） */
                self.channel_full_count.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                fallback(self.fallback_sem.clone())
            }
            Err(mpsc::error::TrySendError::Closed(_)) => {
                error!("db batch channel closed — consumer task terminated? item dropped");
                false
            }
        }
    }
}

/// Spawn the batch consumer task — 消费 rx，分桶聚合，按 MAX_BATCH + FLUSH_INTERVAL flush。
/// 这个函数在 Db::from_dsn 拿到 pool 后立即调用。
pub fn spawn_batch_consumer(
    mut rx: mpsc::Receiver<DbBatchItem>,
    pool: Arc<Pool<Any>>,
    backend: &'static str,
) -> tokio::task::JoinHandle<()> {
    tokio::spawn(async move {
        let mut sessions: Vec<DbBatchItem> = Vec::with_capacity(DbBatch::MAX_BATCH);
        let mut registers: Vec<DbBatchItem> = Vec::with_capacity(DbBatch::MAX_BATCH);
        let mut cdrs: Vec<DbBatchItem> = Vec::with_capacity(DbBatch::MAX_BATCH);
        let mut runtimes: Vec<DbBatchItem> = Vec::with_capacity(DbBatch::MAX_BATCH);

        let mut ticker = tokio::time::interval(Duration::from_millis(DbBatch::FLUSH_INTERVAL_MS));
        ticker.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);

        loop {
            tokio::select! {
                biased;

                // 1) 先看有没有 batch 已满的桶 — 立即 flush（避免等到 tick）
                //    用 biased select + try_recv 一次性 drain 所有立即可用的 item
                Some(item) = rx.recv() => {
                    // 分类入桶
                    match &item {
                        DbBatchItem::Session { .. } => sessions.push(item),
                        DbBatchItem::Register { .. } => registers.push(item),
                        DbBatchItem::Cdr { .. } => cdrs.push(item),
                        DbBatchItem::Runtime { .. } => runtimes.push(item),
                    }

                    // Drain remaining (try_recv 非阻塞，一次尽可能多拿)
                    loop {
                        match rx.try_recv() {
                            Ok(it) => match &it {
                                DbBatchItem::Session { .. } => sessions.push(it),
                                DbBatchItem::Register { .. } => registers.push(it),
                                DbBatchItem::Cdr { .. } => cdrs.push(it),
                                DbBatchItem::Runtime { .. } => runtimes.push(it),
                            },
                            Err(mpsc::error::TryRecvError::Empty) => break,
                            Err(mpsc::error::TryRecvError::Disconnected) => break,
                        }
                    }

                    // 任何桶满 MAX_BATCH 立即 flush
                    if sessions.len() >= DbBatch::MAX_BATCH {
                        flush_sessions(&pool, backend, &mut sessions).await;
                    }
                    if registers.len() >= DbBatch::MAX_BATCH {
                        flush_registers(&pool, backend, &mut registers).await;
                    }
                    if cdrs.len() >= DbBatch::MAX_BATCH {
                        flush_cdrs(&pool, backend, &mut cdrs).await;
                    }
                    if runtimes.len() >= DbBatch::MAX_BATCH {
                        flush_runtimes(&pool, backend, &mut runtimes).await;
                    }
                }

                // 2) 时间窗口到了 — flush 所有非空桶
                _ = ticker.tick() => {
                    if !sessions.is_empty() {
                        flush_sessions(&pool, backend, &mut sessions).await;
                    }
                    if !registers.is_empty() {
                        flush_registers(&pool, backend, &mut registers).await;
                    }
                    if !cdrs.is_empty() {
                        flush_cdrs(&pool, backend, &mut cdrs).await;
                    }
                    if !runtimes.is_empty() {
                        flush_runtimes(&pool, backend, &mut runtimes).await;
                    }
                }

                // 3) channel 关闭 — 退出前 flush 所有残留
                else => {
                    info!("db batch channel closed — draining remaining items");
                    while let Ok(item) = rx.try_recv() {
                        match item {
                            DbBatchItem::Session { .. } => sessions.push(item),
                            DbBatchItem::Register { .. } => registers.push(item),
                            DbBatchItem::Cdr { .. } => cdrs.push(item),
                            DbBatchItem::Runtime { .. } => runtimes.push(item),
                        }
                    }
                    if !sessions.is_empty()   { flush_sessions(&pool, backend, &mut sessions).await; }
                    if !registers.is_empty()  { flush_registers(&pool, backend, &mut registers).await; }
                    if !cdrs.is_empty()       { flush_cdrs(&pool, backend, &mut cdrs).await; }
                    if !runtimes.is_empty()   { flush_runtimes(&pool, backend, &mut runtimes).await; }
                    info!("db batch consumer exited");
                    break;
                }
            }
        }
    })
}

// ============================================================================
// 4 类 flush 实现 — 分桶聚合 + 多 VALUES SQL 批量执行
// ============================================================================

/// flush 失败时的兜底（P1-4）：保留本批数据到下一轮重试，不再静默丢弃。
/// DB 长时间不可用时按 4×MAX_BATCH 封顶，只淘汰最旧的条目并告警，
/// 避免内存无限增长；成功时由调用方 bucket.clear()。
fn retain_on_failure<T>(bucket: &mut Vec<T>, what: &'static str,
                        error: &dyn std::fmt::Display) {
    let cap = DbBatch::MAX_BATCH * 4;
    if bucket.len() > cap {
        let drop_n = bucket.len() - cap;
        bucket.drain(0..drop_n);
        warn!(count = bucket.len(), dropped = drop_n, error = %error,
              "batch {} flush FAILED — oldest rows dropped (cap reached)", what);
    } else {
        warn!(count = bucket.len(), error = %error,
              "batch {} flush FAILED — retained for retry", what);
    }
}

/// Deduplicate by primary key within one multi-VALUES statement (keep the last item).
/// PostgreSQL rejects `ON CONFLICT DO UPDATE` when the same statement targets the same
/// row twice ("cannot affect row a second time"), which would drop the whole batch.
fn dedupe_last_by<'a, F>(bucket: &'a [DbBatchItem], key: F) -> Vec<&'a DbBatchItem>
where
    F: Fn(&'a DbBatchItem) -> Option<&'a str>,
{
    let mut seen = std::collections::HashSet::new();
    let mut keep: Vec<&DbBatchItem> = Vec::with_capacity(bucket.len());
    for item in bucket.iter().rev() {
        match key(item) {
            Some(k) => {
                if seen.insert(k) {
                    keep.push(item);
                }
            }
            None => keep.push(item),
        }
    }
    keep.reverse();
    keep
}

/// 同一批内同一 call_id 的 start/answer/end 合并为一条。
///
/// 以最后一条为基（END payload 最全），但把更早条目里的非零
/// `start_ms` / `answer_ms` / `end_ms` 补进来 —— 避免 END 行本身不带
/// answer 时间时，首次插入就把 `answer_time` 写成 NULL（跨批 COALESCE 兜不住）。
fn merge_cdr_entries(bucket: &mut Vec<DbBatchItem>) {
    use std::collections::HashMap;
    let mut index: HashMap<String, usize> = HashMap::new();
    let mut out: Vec<DbBatchItem> = Vec::with_capacity(bucket.len());

    for item in bucket.drain(..) {
        let call_id = match &item {
            DbBatchItem::Cdr { call_id, .. } => call_id.clone(),
            _ => {
                out.push(item);
                continue;
            }
        };
        if let Some(&idx) = index.get(&call_id) {
            let (old_start, old_ans, old_end) = match &out[idx] {
                DbBatchItem::Cdr { start_ms, answer_ms, end_ms, .. } =>
                    (*start_ms, *answer_ms, *end_ms),
                _ => (0, 0, 0),
            };
            out[idx] = item;
            if let DbBatchItem::Cdr { start_ms, answer_ms, end_ms, .. } = &mut out[idx] {
                if *start_ms == 0  { *start_ms = old_start; }
                if *answer_ms == 0 { *answer_ms = old_ans; }
                if *end_ms == 0    { *end_ms = old_end; }
            }
        } else {
            index.insert(call_id, out.len());
            out.push(item);
        }
    }
    *bucket = out;
}

async fn flush_sessions(
    pool: &Arc<Pool<Any>>,
    backend: &'static str,
    bucket: &mut Vec<DbBatchItem>,
) {
    let n = bucket.len();
    if n == 0 { return; }
    let elapsed = std::time::Instant::now();

    // 同一批内可能多次上报同一 call_id（call_id 是主键）——保留最后一条快照。
    let items = dedupe_last_by(bucket, |it| match it {
        DbBatchItem::Session { call_id, .. } => Some(call_id.as_str()),
        _ => None,
    });
    let n_rows = items.len();

    // 当前时间戳（所有 batch item 共享同一个 last_seen，简化时间字段）
    let now_ms = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    let last_seen = ms_to_iso(now_ms).unwrap_or_else(|| "1970-01-01T00:00:00.000Z".into());

    // 构造多 VALUES SQL — 13 列，N 行
    let placeholders: Vec<String> = (0..n_rows)
        .map(|i| (1..=13).map(|c| format!("${}", i * 13 + c)).collect::<Vec<_>>().join(","))
        .collect();
    let values_sql = placeholders.join("), (");

    let sql = match backend {
        "mysql" => format!(
            "INSERT INTO calls (call_id, from_num, to_num, dir, state, event, cause, \
                 from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip, last_seen) \
             VALUES ({}) \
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
            values_sql
        ),
        _ => format!(
            "INSERT INTO calls (call_id, from_num, to_num, dir, state, event, cause, \
                 from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip, last_seen) \
             VALUES ({}) \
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
            values_sql
        ),
    };

    // 绑定参数 — 占位符先按后端方言归一化（必须落到具名变量，query 会借用它）
    let sql = fix_ph(&sql, backend);
    let mut q = sqlx::query(&sql);
    for &item in items.iter() {
        if let DbBatchItem::Session {
            call_id, from_num, to_num, dir, state, event, cause,
            from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip,
        } = item {
            q = q.bind(call_id)
                 .bind(from_num)
                 .bind(to_num)
                 .bind(dir)
                 .bind(state)
                 .bind(event)
                 .bind(*cause as i64)
                 .bind(from_ip)
                 .bind(codec_a)
                 .bind(codec_b)
                 .bind(a_peer_ip)
                 .bind(b_peer_ip)
                 .bind(&last_seen);
        }
    }

    match q.execute(pool.as_ref()).await {
        Ok(_) => {
            info!(count = n_rows, received = n,
                  elapsed_ms = elapsed.elapsed().as_millis(), "batch sessions flush OK");
            bucket.clear();
        }
        Err(e) => retain_on_failure(bucket, "sessions", &e),
    }
}

async fn flush_registers(
    pool: &Arc<Pool<Any>>,
    backend: &'static str,
    bucket: &mut Vec<DbBatchItem>,
) {
    let n = bucket.len();
    if n == 0 { return; }
    let elapsed = std::time::Instant::now();

    let now_ms = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    let updated_at = ms_to_iso(now_ms).unwrap_or_else(|| "1970-01-01T00:00:00.000Z".into());

    // 注册 UPSERT 的 expires_at 每条各自算（不同 expires_sec）
    // 但 updated_at 统一用 flush 时刻 — 每条 item 在构造时可以自己算 expires_at
    // 简化：在 DbBatchItem::Register 里直接存 expires_at/updated_at String
    // 当前设计 DbBatchItem::Register 只存 expires_sec — 在这里为每条算 expires_at
    let mut expires_ats: Vec<String> = Vec::with_capacity(n);
    for item in bucket.iter() {
        if let DbBatchItem::Register { expires_sec, .. } = item {
            let exp = now_ms + *expires_sec as u64 * 1000;
            expires_ats.push(ms_to_iso(exp).unwrap_or_else(|| "1970-01-01T00:00:00.000Z".into()));
        } else {
            expires_ats.push(String::new());
        }
    }

    // 11 列
    let placeholders: Vec<String> = (0..n)
        .map(|i| (1..=11).map(|c| format!("${}", i * 11 + c)).collect::<Vec<_>>().join(","))
        .collect();
    let values_sql = placeholders.join("), (");

    let sql = match backend {
        "mysql" => format!(
            "INSERT INTO registrations \
             (user_name, contact, instance_id, agent, expires_at, updated_at, \
              received_ip, received_port, nat_detected, public_contact, transport) \
             VALUES ({}) \
             ON DUPLICATE KEY UPDATE \
             contact = VALUES(contact), agent = VALUES(agent), \
             expires_at = VALUES(expires_at), updated_at = VALUES(updated_at), \
             received_ip = VALUES(received_ip), received_port = VALUES(received_port), \
             nat_detected = VALUES(nat_detected), public_contact = VALUES(public_contact), \
             transport = VALUES(transport)",
            values_sql
        ),
        _ => format!(
            "INSERT INTO registrations \
             (user_name, contact, instance_id, agent, expires_at, updated_at, \
              received_ip, received_port, nat_detected, public_contact, transport) \
             VALUES ({}) \
             ON CONFLICT (user_name, instance_id) DO UPDATE SET \
             contact = excluded.contact, agent = excluded.agent, \
             expires_at = excluded.expires_at, updated_at = excluded.updated_at, \
             received_ip = excluded.received_ip, received_port = excluded.received_port, \
             nat_detected = excluded.nat_detected, public_contact = excluded.public_contact, \
             transport = excluded.transport",
            values_sql
        ),
    };

    let sql = fix_ph(&sql, backend);
    let mut q = sqlx::query(&sql);
    for (idx, item) in bucket.iter().enumerate() {
        if let DbBatchItem::Register {
            user_name, contact, instance_id, agent,
            received_ip, received_port, nat_detected, public_contact, transport,
            ..
        } = item {
            // 空字符串 → None（C 端可能传 ""，但我们在 upsert_registration 里有 normalize
            // batch 路径这里直接用 Option<String>，to_string 后 None 正确）
            let contact = contact.as_deref().filter(|s| !s.is_empty());
            let agent = agent.as_deref().filter(|s| !s.is_empty());
            let received_ip = received_ip.as_deref()
                .filter(|s| !s.is_empty())
                .unwrap_or("");
            let public_contact = public_contact.as_deref()
                .filter(|s| !s.is_empty())
                .unwrap_or("");
            let transport = transport.as_deref()
                .filter(|s| !s.is_empty())
                .unwrap_or("");

            q = q.bind(user_name)
                 .bind(contact)
                 .bind(instance_id)
                 .bind(agent)
                 .bind(&expires_ats[idx])
                 .bind(&updated_at)
                 .bind(received_ip)
                 .bind(received_port)
                 .bind(nat_detected)
                 .bind(public_contact)
                 .bind(transport);
        }
    }

    match q.execute(pool.as_ref()).await {
        Ok(_) => {
            info!(count = n, elapsed_ms = elapsed.elapsed().as_millis(), "batch registers flush OK");
            bucket.clear();
        }
        Err(e) => retain_on_failure(bucket, "registers", &e),
    }
}

async fn flush_cdrs(
    pool: &Arc<Pool<Any>>,
    backend: &'static str,
    bucket: &mut Vec<DbBatchItem>,
) {
    let n = bucket.len();
    if n == 0 { return; }
    let elapsed = std::time::Instant::now();

    // 同一批内可能含同 call_id 的 start/answer/end 三条 —— ON CONFLICT 不能命中同一行两次，
    // 以 END 为基合并，并保留更早条目的 start/answer/end 时间（见 merge_cdr_entries）。
    merge_cdr_entries(bucket);
    let items: Vec<&DbBatchItem> = bucket.iter().collect();
    let n_rows = items.len();

    // 11 列 (同单条 insert_cdr 的简化 schema — start_time/answer_time/end_time/duration_sec/billsec/cause_code/cause_text/metadata)
    let placeholders: Vec<String> = (0..n_rows)
        .map(|i| (1..=11).map(|c| format!("${}", i * 11 + c)).collect::<Vec<_>>().join(","))
        .collect();
    let values_sql = placeholders.join("), (");

    // 去重后每个 call_id 只剩最后一条（phase=end，payload 最全），因此不会再出现
    // 同一语句命中同一行两次。COALESCE 仍保留：跨 batch 的 START/ANSWER 已落库时，
    // 后续 END 的 NULL 列不覆盖已有值。
    let sql = match backend {
        "mysql" => format!(
            "INSERT INTO cdr \
             (call_id, caller, callee, start_time, answer_time, end_time, \
              duration_sec, billsec, cause_code, cause_text, metadata) \
             VALUES ({}) \
             ON DUPLICATE KEY UPDATE \
             answer_time = COALESCE(VALUES(answer_time), cdr.answer_time), \
             end_time    = COALESCE(VALUES(end_time),    cdr.end_time), \
             duration_sec = VALUES(duration_sec), \
             billsec     = VALUES(billsec), \
             cause_code  = VALUES(cause_code), \
             cause_text  = VALUES(cause_text), \
             metadata    = VALUES(metadata)",
            values_sql
        ),
        _ => format!(
            "INSERT INTO cdr \
             (call_id, caller, callee, start_time, answer_time, end_time, \
              duration_sec, billsec, cause_code, cause_text, metadata) \
             VALUES ({}) \
             ON CONFLICT(call_id) DO UPDATE SET \
             answer_time = COALESCE(excluded.answer_time, cdr.answer_time), \
             end_time    = COALESCE(excluded.end_time,    cdr.end_time), \
             duration_sec = excluded.duration_sec, \
             billsec     = excluded.billsec, \
             cause_code  = excluded.cause_code, \
             cause_text  = excluded.cause_text, \
             metadata    = excluded.metadata",
            values_sql
        ),
    };

    let sql = fix_ph(&sql, backend);
    let mut q = sqlx::query(&sql);
    for &item in items.iter() {
        if let DbBatchItem::Cdr {
            call_id, tenant, from_num, to_num, trunk, rec_path, dir, phase, disposition,
            start_ms, answer_ms, end_ms, billsec, duration_s, cause, emergency,
            from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip, is_malicious, threat_reason,
        } = item {
            let start_iso = ms_to_iso(*start_ms);
            let answer_iso = if *answer_ms > 0 { ms_to_iso(*answer_ms) } else { None };
            let end_iso = if *end_ms > 0 { ms_to_iso(*end_ms) } else { None };

            let mut meta_obj = serde_json::json!({
                "tenant": tenant,
                "trunk": trunk,
                "rec_path": rec_path,
                "dir": dir,
                "phase": phase,
                "answer_ms": answer_ms,
                "billsec": billsec,
                "emergency": emergency,
                "is_malicious": is_malicious,
                "threat_reason": threat_reason,
                "from_ip": from_ip,
            });
            if let Some(s) = from_ip   { if !s.is_empty() { meta_obj["from_ip"]   = serde_json::Value::String(s.clone()); } }
            if let Some(s) = codec_a   { if !s.is_empty() { meta_obj["codec_a"]   = serde_json::Value::String(s.clone()); } }
            if let Some(s) = codec_b   { if !s.is_empty() { meta_obj["codec_b"]   = serde_json::Value::String(s.clone()); } }
            if let Some(s) = a_peer_ip { if !s.is_empty() { meta_obj["a_peer_ip"] = serde_json::Value::String(s.clone()); } }
            if let Some(s) = b_peer_ip { if !s.is_empty() { meta_obj["b_peer_ip"] = serde_json::Value::String(s.clone()); } }
            let metadata = meta_obj.to_string();

            q = q.bind(call_id)
                 .bind(from_num)
                 .bind(to_num)
                 .bind(start_iso)
                 .bind(answer_iso)
                 .bind(end_iso)
                 .bind(*duration_s as i64)
                 .bind(*billsec as i64)
                 .bind(*cause as i64)
                 .bind(disposition)
                 .bind(metadata);
        }
    }

    match q.execute(pool.as_ref()).await {
        Ok(_) => {
            info!(count = n_rows, received = n, elapsed_ms = elapsed.elapsed().as_millis(),
                  "batch cdrs flush OK");
            bucket.clear();
        }
        Err(e) => retain_on_failure(bucket, "cdrs", &e),
    }
}

async fn flush_runtimes(
    pool: &Arc<Pool<Any>>,
    backend: &'static str,
    bucket: &mut Vec<DbBatchItem>,
) {
    let n = bucket.len();
    if n == 0 { return; }
    let elapsed = std::time::Instant::now();

    // 3 列
    let placeholders: Vec<String> = (0..n)
        .map(|i| (1..=3).map(|c| format!("${}", i * 3 + c)).collect::<Vec<_>>().join(","))
        .collect();
    let values_sql = placeholders.join("), (");

    let sql = format!(
        "INSERT INTO runtime_state (call_id, state, detail) \
         VALUES ({})",
        values_sql
    );

    let sql = fix_ph(&sql, backend);
    let mut q = sqlx::query(&sql);
    for item in bucket.iter() {
        if let DbBatchItem::Runtime { call_id, state, detail } = item {
            q = q.bind(call_id).bind(state).bind(detail);
        }
    }

    match q.execute(pool.as_ref()).await {
        Ok(_) => {
            info!(count = n, elapsed_ms = elapsed.elapsed().as_millis(), "batch runtimes flush OK");
            bucket.clear();
        }
        Err(e) => retain_on_failure(bucket, "runtimes", &e),
    }
}

fn ms_to_iso(ms: u64) -> Option<String> {
    if ms == 0 { return None; }
    let secs = (ms / 1000) as u64;
    let ms_rem = ms % 1000;

    // Unix epoch → UTC year/month/day/hour/min/sec.
    // Use simplified Zeller derivation: epoch starts at 1970-01-01.
    let days = secs / 86_400;
    let rem_sec = secs % 86_400;
    let h = rem_sec / 3_600;
    let m = (rem_sec % 3_600) / 60;
    let s = rem_sec % 60;

    // 1970-01-01 is Thursday (day_of_week=4, Sunday=0), day 0 = Thu.
    // Simplified version: accumulate year/month days, handle leap years.
    let mut y: u32 = 1970;
    let mut d_rem = days as u32;
    loop {
        let year_days = if (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0) { 366 } else { 365 };
        if d_rem < year_days { break; }
        d_rem -= year_days;
        y += 1;
    }
    let leap = (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
    let months_days: [u32; 12] = if leap {
        [31,29,31,30,31,30,31,31,30,31,30,31]
    } else {
        [31,28,31,30,31,30,31,31,30,31,30,31]
    };
    let mut mo: u32 = 1;
    for d in months_days {
        if d_rem < d { break; }
        d_rem -= d;
        mo += 1;
    }
    let day = d_rem + 1;

    Some(format!(
        "{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z",
        y, mo, day, h, m, s, ms_rem
    ))
}

/// Determine whether a sqlx error is "database does not exist".
/// Three backends differ: pg "does not exist", mysql "Unknown database"
fn db_missing(e: &sqlx::Error) -> bool {
    let msg = format!("{}", e).to_ascii_lowercase();
    msg.contains("does not exist")        // PostgreSQL 42P01
        || msg.contains("unknown database") // MySQL 1049
        || msg.contains("no such database")
}

/// Unified placeholder conversion — every SQL statement must pass through this before sqlx.
/// Accepts both input styles and outputs the backend-required format:
///   postgres:  `?` → `$1, $2...`   `$N` kept as-is
///   sqlite:    `?` kept as-is       `$N` → `?`（SQLite 两种都收，统一成 ?）
///   mysql:     `?` kept as-is       `$N` → `?`
/// Quoted literals and comments are skipped, so `LIKE '%?%'` / `'$1'` are never rewritten.
pub fn fix_ph(sql: &str, backend: &str) -> String {
    // 单次扫描，跳过字符串字面量（'...' / "..." / `...`）与注释（-- / /* */），
    // 只改写真正的占位符。这样 LIKE '%?%' 之类的内容不会被误改。
    //   sqlite / mysql: `$N` → `?`（`?` 原样保留）
    //   postgres:       `?`  → `$N`（已有 `$N` 原样保留并延续编号）
    let chars: Vec<char> = sql.chars().collect();
    let mut out = String::with_capacity(sql.len());
    let mut i = 0usize;
    let mut next_n = 0u32;
    // 0=normal 1='...' 2="..." 3=`...` 4=-- 5=/* */
    let mut state = 0u8;
    while i < chars.len() {
        let c = chars[i];
        match state {
            0 => match c {
                '\'' => { state = 1; out.push(c); i += 1; }
                '"'  => { state = 2; out.push(c); i += 1; }
                '`'  => { state = 3; out.push(c); i += 1; }
                '-' if i + 1 < chars.len() && chars[i + 1] == '-' => {
                    state = 4; out.push('-'); out.push('-'); i += 2;
                }
                '/' if i + 1 < chars.len() && chars[i + 1] == '*' => {
                    state = 5; out.push('/'); out.push('*'); i += 2;
                }
                '$' if i + 1 < chars.len() && chars[i + 1].is_ascii_digit() => {
                    let mut j = i + 1;
                    let mut num = String::new();
                    while j < chars.len() && chars[j].is_ascii_digit() {
                        num.push(chars[j]);
                        j += 1;
                    }
                    if backend == "mysql" || backend == "sqlite" {
                        out.push('?');
                    } else {
                        if let Ok(v) = num.parse::<u32>() {
                            if v > next_n { next_n = v; }
                        }
                        out.push('$');
                        out.push_str(&num);
                    }
                    i = j;
                }
                '?' => {
                    if backend == "mysql" || backend == "sqlite" {
                        out.push('?');
                    } else {
                        next_n += 1;
                        out.push('$');
                        out.push_str(&next_n.to_string());
                    }
                    i += 1;
                }
                _ => { out.push(c); i += 1; }
            },
            1 => {
                out.push(c);
                i += 1;
                if c == '\'' {
                    // SQL 标准的 '' 转义
                    if i < chars.len() && chars[i] == '\'' { out.push('\''); i += 1; }
                    else { state = 0; }
                }
            }
            2 => { out.push(c); i += 1; if c == '"' { state = 0; } }
            3 => { out.push(c); i += 1; if c == '`' { state = 0; } }
            4 => { out.push(c); i += 1; if c == '\n' { state = 0; } }
            _ => {
                out.push(c);
                if c == '*' && i + 1 < chars.len() && chars[i + 1] == '/' {
                    out.push('/');
                    i += 2;
                    state = 0;
                } else {
                    i += 1;
                }
            }
        }
    }
    out
}

/// 跨三库的幂等建索引。
/// MySQL 不支持 `CREATE INDEX IF NOT EXISTS`，改用 information_schema.statistics
/// （限定当前库，避免同名库/多 schema 误判）。
async fn ensure_index(pool: &Pool<Any>, backend: &str, name: &str, table: &str, cols: &str) {
    ensure_index_ex(pool, backend, name, table, cols, false).await;
}

/// Unique-index variant — needed for idempotency keys such as billing_transactions
/// (account_id, call_id). Existing duplicate rows make creation fail; caller only warns,
/// settlement still guards duplicates inside its transaction.
async fn ensure_unique_index(pool: &Pool<Any>, backend: &str, name: &str, table: &str, cols: &str) {
    ensure_index_ex(pool, backend, name, table, cols, true).await;
}

async fn ensure_index_ex(
    pool: &Pool<Any>,
    backend: &str,
    name: &str,
    table: &str,
    cols: &str,
    unique: bool,
) {
    let kind = if unique { "UNIQUE INDEX" } else { "INDEX" };
    let sql = if backend == "mysql" {
        let exists: i64 = sqlx::query_scalar(
            "SELECT COUNT(*) FROM information_schema.statistics \
             WHERE table_schema = DATABASE() AND table_name = ? AND index_name = ?",
        )
        .bind(table)
        .bind(name)
        .fetch_one(pool)
        .await
        .unwrap_or(0);
        if exists > 0 {
            return;
        }
        format!("CREATE {} {} ON {}({})", kind, name, table, cols)
    } else {
        format!("CREATE {} IF NOT EXISTS {} ON {}({})", kind, name, table, cols)
    };
    if let Err(e) = sqlx::query(&sql).execute(pool).await {
        warn!("create {} {} on {} failed: {}", kind, name, table, e);
    }
}

/// 跨三库的幂等加列。
/// MySQL 不支持 `ALTER TABLE ... ADD COLUMN IF NOT EXISTS`（那是 MariaDB 语法）。
async fn ensure_column(
    pool: &Pool<Any>,
    backend: &str,
    table: &str,
    name: &str,
    sqlite_def: &str,
    pg_def: &str,
    mysql_def: &str,
) {
    let sql = if backend == "mysql" {
        let exists: i64 = sqlx::query_scalar(
            "SELECT COUNT(*) FROM information_schema.columns \
             WHERE table_schema = DATABASE() AND table_name = ? AND column_name = ?",
        )
        .bind(table)
        .bind(name)
        .fetch_one(pool)
        .await
        .unwrap_or(0);
        if exists > 0 {
            return;
        }
        format!("ALTER TABLE {} ADD COLUMN {} {}", table, name, mysql_def)
    } else if backend == "postgres" {
        format!("ALTER TABLE {} ADD COLUMN IF NOT EXISTS {} {}", table, name, pg_def)
    } else {
        let cols: Vec<(i64, String)> =
            sqlx::query_as(&format!("PRAGMA table_info({})", table))
                .fetch_all(pool)
                .await
                .unwrap_or_default();
        if cols.iter().any(|(_, c)| c == name) {
            return;
        }
        format!("ALTER TABLE {} ADD COLUMN {} {}", table, name, sqlite_def)
    };
    if let Err(e) = sqlx::query(&sql).execute(pool).await {
        warn!("ensure_column {}.{} failed: {}", table, name, e);
    }
}

/// Strip RETURNING clause (MySQL does not support RETURNING).
/// Only handles trailing `RETURNING *` or `RETURNING col1, col2...`, case-insensitive.
fn strip_returning(sql: &str) -> String {
    let lower = sql.to_ascii_lowercase();
    if let Some(idx) = lower.rfind(" returning ") {
        // Find 'returning ' (preceded by space to avoid false matches), cut it off
        let trimmed = sql[..idx].trim_end();
        trimmed.to_string()
    } else if let Some(idx) = lower.rfind("returning ") {
        // Leading line or no preceding space
        let trimmed = sql[..idx].trim_end();
        trimmed.to_string()
    } else {
        sql.to_string()
    }
}

/// Extract the database name from a DSN, replace it with the admin DB (postgres/mysql),
/// connect and run CREATE DATABASE. Success returns Ok(()).
///   postgres://user:pass@host:5432/nsbcdb  → first connect to postgres → CREATE DATABASE nsbcdb
///   mysql://user:pass@host:3306/nsbcdb     → first connect to mysql    → CREATE DATABASE nsbcdb
async fn auto_create_database(dsn: &str, backend: &str) -> Result<(), sqlx::Error> {
    // Parse the target DB name from the DSN first (clone it out so that the borrowed parsed
    // struct does not block later moves)
    let parsed = parse_dsn(dsn);
    let db_name: String = parsed
        .as_ref()
        .and_then(|d| d.path.strip_prefix('/').map(|s| s.to_string()))
        .ok_or_else(|| sqlx::Error::Configuration("cannot parse database name from DSN".into()))?;

    // Replace the path with the default admin DB, build a temporary connection
    let admin_default = match backend {
        "postgres" => "postgres",
        "mysql"    => "mysql",
        _ => return Err(sqlx::Error::Configuration(format!("unsupported backend: {backend}").into())),
    };
    let admin_dsn = match parsed {
        Some(mut p) => {
            p.path = format!("/{admin_default}");
            rebuild_dsn(&p, backend)
        }
        None => {
            // Parse-failure fallback: hand-build (only covers the simplest host:port, no query)
            let scheme_end = dsn.find("://").unwrap_or(0);
            let path_start = dsn[scheme_end + 3..].find('/').map(|i| scheme_end + 3 + i).unwrap_or(dsn.len());
            let before_path = dsn[..path_start].to_string();
            format!("{before_path}/{admin_default}")
        }
    };

    info!(backend = %backend, database = %db_name, "connecting admin database to create database");
    let admin_pool = Pool::<Any>::connect(&admin_dsn).await?;
    // CREATE DATABASE cannot use prepared statements (most backends don't support it)
    let escaped = db_name.replace('`', "").replace('"', "").replace('\'', "");
    if escaped.is_empty() || escaped.len() > 64 {
        return Err(sqlx::Error::Configuration(format!("invalid database name: {db_name}").into()));
    }
    let sql = match backend {
        "postgres" => format!("CREATE DATABASE \"{escaped}\" WITH ENCODING 'UTF8'"),
        "mysql"    => format!("CREATE DATABASE `{escaped}` DEFAULT CHARSET utf8mb4"),
        _ => unreachable!(),
    };
    sqlx::query(&sql).execute(&admin_pool).await?;
    Ok(())
}

// ---------- Minimal DSN parser (only covers the fields we need) ----------
#[derive(Default)]
struct DsnParts {
    scheme: String,
    userinfo: String,   // "user:pass" or empty
    host: String,
    port: String,       // ":5432" with colon, or empty
    path: String,     // "/dbname"
    query: String,      // "?a=b" or empty
}

fn parse_dsn(dsn: &str) -> Option<DsnParts> {
    // scheme
    let s_end = dsn.find("://")?;
    let scheme = dsn[..s_end].to_string();
    let rest = &dsn[s_end + 3..];
    // userinfo@host[:port]/path[?query]
    let (authority, tail) = match rest.find('/') {
        Some(i) => (&rest[..i], &rest[i..]),
        None => (rest, ""),
    };
    let (path, query) = match tail.find('?') {
        Some(i) => (tail[..i].to_string(), tail[i..].to_string()),
        None => (tail.to_string(), String::new()),
    };

    let (userinfo, host_port) = match authority.find('@') {
        Some(i) => (authority[..i].to_string(), authority[i + 1..].to_string()),
        None => (String::new(), authority.to_string()),
    };
    let (host, port) = match host_port.rfind(':') {
        Some(i) => (host_port[..i].to_string(), format!(":{}", &host_port[i + 1..])),
        None => (host_port.to_string(), String::new()),
    };

    Some(DsnParts { scheme, userinfo, host, port, path, query })
}

fn rebuild_dsn(p: &DsnParts, backend: &str) -> String {
    let auth = if p.userinfo.is_empty() { String::new() } else { format!("{}@", p.userinfo) };
    let path: String = if p.path.is_empty() {
        match backend {
            "postgres" => "/postgres".to_string(),
            "mysql"    => "/mysql".to_string(),
            _ => "/".to_string(),
        }
    } else { p.path.clone() };
    format!("{}://{}{}{}{}{}", p.scheme, auth, p.host, p.port, path, p.query)
}

async fn connect_and_migrate(dsn: &str) -> Result<Pool<Any>, sqlx::Error> {
    use std::time::Duration;
    sqlx::any::install_default_drivers();
    let backend = scheme(dsn);

    use sqlx::pool::PoolOptions;
    let mut builder = PoolOptions::<Any>::new();

    // SQLite: in-memory databases are per-connection independent → must stay at 1;
    // file databases use a small pool (4) so API reads and batch flush stop queueing
    // behind a single connection. WAL + busy_timeout below make concurrent access safe.
    // acquire_timeout is intentionally left at the sqlx default (not lowered).
    if backend == "sqlite" {
        let max_conns = if dsn.contains(":memory:") { 1 } else { 4 };
        builder = builder.max_connections(max_conns)
            /* ★ P1-35 FIX: SQLite 也设 acquire_timeout(5s) —— 与 PG/MySQL 统一。
             * 之前注释说"intentionally left at sqlx default"（30s），但 SQLite WAL 模式
             * 写路径单写者，4 个 reader 连接会排队等写锁；30s acquire_timeout 会让
             * 所有 fallback spawn 挂 30s → 正反馈雪崩。5s 快速失败 → API 500 比挂死好。 */
            .acquire_timeout(Duration::from_secs(5))
            .idle_timeout(Duration::from_secs(300))
            .max_lifetime(Duration::from_secs(3600))
            // after_connect: 每个新连接建立时强制设 connection-level PRAGMA。
            // sqlx 的 execute(pool) 每次 acquire 的 Acquire Guard 释放后被回收，
            // 下一次 acquire 可能返回"不同"的 Acquire Guard（虽然底层只有一个连接）。
            // busy_timeout / foreign_keys 都是 connection-level，
            // 必须在 after_connect 里设才能对所有 Acquire Guard 生效。
            // journal_mode=WAL 是 database-level（持久化到 sqlite_master），这里重复设无副作用。
            .after_connect(move |conn, _meta| Box::pin(async move {
                // after_connect: 每个 SQLite 新连接建立时强制执行 PRAGMA。
                // busy_timeout / foreign_keys 是 connection-level，
                // WAL 等是 database-level（持久化但重复设无害）。
                // 注意 after_connect 回调里 conn 已经是 &mut AnyConnection，
                // 直接 execute(&mut conn) 会 double &mut → 报 E0277。
                // 用 as_mut() 不需要 — 直接 conn.execute() 就够了。
                // &mut AnyConnection → reborrow 每次 execute() 不 move
                let c: &mut sqlx::AnyConnection = &mut *conn;
                if let Err(e) = sqlx::query("PRAGMA journal_mode=WAL").execute(&mut *c).await {
                    warn!(error = %e, "sqlite PRAGMA journal_mode=WAL failed");
                }
                let _ = sqlx::query("PRAGMA synchronous=NORMAL").execute(&mut *c).await;
                if let Err(e) = sqlx::query("PRAGMA busy_timeout=5000").execute(&mut *c).await {
                    warn!(error = %e, "sqlite PRAGMA busy_timeout failed");
                }
                let _ = sqlx::query("PRAGMA wal_autocheckpoint=1000").execute(&mut *c).await;
                let _ = sqlx::query("PRAGMA auto_vacuum=INCREMENTAL").execute(&mut *c).await;
                let _ = sqlx::query("PRAGMA foreign_keys=ON").execute(&mut *c).await;
                Ok::<(), sqlx::Error>(())
            }));
    } else {
        // PostgreSQL/MySQL: allow tuning via NSBC_DB_POOL_MAX env var; default sqlx = 10
        if let Ok(v) = std::env::var("NSBC_DB_POOL_MAX") {
            if let Ok(n) = v.parse::<u32>() {
                if n > 0 { builder = builder.max_connections(n); }
            }
        }
        // Health timeouts: fast-fail on pool exhaustion, recycle idle/long-lived connections
        builder = builder
            .acquire_timeout(Duration::from_secs(5))     // 5s → API 快速 500，不挂住
            .idle_timeout(Duration::from_secs(300))       // 5min 空闲后关，防服务器断 stale conn
            .max_lifetime(Duration::from_secs(3600));     // 1h 强制回收，防止 max_connections 占满
    }

    let pool = builder.connect(dsn).await?;

    // SQLite PRAGMA 统一在 after_connect hook 里设（L1600-1622），
    // 这里不再重复 — after_connect 是 connection-level PRAGMA 的唯一靠谱入口。

    run_migrations(&pool, backend).await?;
    Ok(pool)
}

/// Auto-detect the machine's public IPv4 address.
///
/// Priority (fast → slow):
///   1) `NSBC_PUBLIC_IP` env var (explicit ops override, highest priority, zero latency)
///   2) `NSBC_SKIP_PUBLIC_IP_DETECT=1` → skip detection return None (pure intranet / full NAT scenario)
///   3) Domestic first: ip.sb (10ms) → ip138 (50ms) → myip.ipip.net (30ms)
///      all with 1.5s timeout parallel, first to return wins
///   4) International fallback: ifconfig.me / api.ipify.org / ident.me (1.5s timeout each)
///
/// Domestic servers going through Alibaba Cloud international egress can reach ifconfig.me etc.
/// but >500ms; ip.sb / ipip.net hit the domestic circuit <20ms stable. Run the domestic round
/// first, only fall back when domestic all fail.
///
/// Implementation uses `std::process::Command` to call `curl` (always present on cloud
/// servers), zero new crate deps.
async fn detect_public_ip() -> Option<String> {
    // 1) env var is highest priority
    if let Ok(v) = std::env::var("NSBC_PUBLIC_IP") {
        let v = v.trim().to_string();
        if is_valid_ipv4(&v) {
            tracing::info!(ip = %v, "🌐 NSBC_PUBLIC_IP env takes effect");
            return Some(v);
        }
    }

    // 2) explicit skip detection
    if std::env::var("NSBC_SKIP_PUBLIC_IP_DETECT").ok()
        .map(|v| v == "1" || v.eq_ignore_ascii_case("true"))
        .unwrap_or(false)
    {
        tracing::info!("🌐 NSBC_SKIP_PUBLIC_IP_DETECT=1 — skip public IP probe");
        return None;
    }

    // 3) Domestic first (Aliyun/Tencent domestic egress hits <20ms; 1.5s timeout each)
    let domestic: &[&str] = &[
        "https://ip.sb/ip",          // Qiniu Cloud IP detection, fastest domestic
        "https://myip.ipip.net",       // ipip.net domestic node
        "https://api.ip.sb/ip",        // ip.sb API path variant
        "https://ip138.com/ips138.asp?action=ip", // ip138
    ];

    if let Some(ip) = probe_batch(domestic, 1500).await {
        return Some(ip);
    }

    // 4) International fallback (only runs when domestic all fail; uncommon but covers special networks)
    let international: &[&str] = &[
        "https://ifconfig.me/ip",
        "https://api.ipify.org",
        "https://ident.me",
    ];

    probe_batch(international, 1500).await
}

/// Probe a batch of IP services in parallel, **the first to return a valid IPv4 wins
/// immediately** (does not wait for the rest). All failures/timeouts → None. Per-request
/// max timeout in ms.
///
/// Key: all curl processes are launched in parallel using `spawn_blocking`, and tokio
/// select! is used for real race — the fastest (domestic ip.sb <20ms) returning a valid IP
/// causes immediate return, not waiting for the slowest one to timeout.
async fn probe_batch(services: &[&str], timeout_ms: u64) -> Option<String> {
    let timeout_s = (timeout_ms as f64 / 1000.0).ceil() as u64;

    // Launch all curls in parallel
    let mut handles: Vec<tokio::task::JoinHandle<Option<String>>> = Vec::with_capacity(services.len());
    for url in services {
        let url = url.to_string();
        let t = timeout_s;
        handles.push(tokio::task::spawn_blocking(move || {
            let out = std::process::Command::new("curl")
                .arg("-s")
                .arg("--max-time").arg(t.to_string())
                .arg("-4")
                .arg("--ipv4")
                .arg("--connect-timeout").arg(t.to_string())
                .arg(&url)
                .output();
            match out {
                Ok(o) if o.status.success() => {
                    let s = String::from_utf8_lossy(&o.stdout).trim().to_string();
                    if is_valid_ipv4(&s) { Some(s) } else { None }
                }
                _ => None,
            }
        }));
    }

    // Race to the first valid IP: drain handles as they complete so we never poll the
    // same JoinHandle twice (tokio panics on double-poll of a completed JoinHandle).
    loop {
        if handles.is_empty() { break; }
        let mut i = 0;
        while i < handles.len() {
            if !handles[i].is_finished() {
                i += 1;
                continue;  // still running, skip
            }
            // Completed → poll exactly ONCE, then drop the handle (Vec::swap_remove
            // is O(1) and guarantees this handle is never touched again).
            let h = handles.swap_remove(i);
            if let Ok(Some(ip)) = h.await {
                return Some(ip);
            }
            // else: returned None or JoinError, move on to next handle
        }
        if handles.is_empty() { break; }
        tokio::task::yield_now().await;  // yield CPU so blocking threads can finish and we check again
    }
    None
}

/// Minimal IPv4 validator: four dotted 0-255 numbers.
/// Does not depend on std::net::Ipv4Addr (could, but keeping zero-dep style).
fn is_valid_ipv4(s: &str) -> bool {
    let mut parts = 0u32;
    for seg in s.split('.') {
        if parts >= 4 { return false; }
        parts += 1;
        if seg.is_empty() || seg.len() > 3 { return false; }
        if !seg.chars().all(|c| c.is_ascii_digit()) { return false; }
        if let Ok(n) = seg.parse::<u16>() {
            if n > 255 { return false; }
        } else {
            return false;
        }
    }
    parts == 4
}

/// Execute DDL (idempotent, all statements carry IF NOT EXISTS).
/// Cross-backend syntax differences handled in each branch.
async fn run_migrations(pool: &Pool<Any>, backend: &str) -> Result<(), sqlx::Error> {
    // --- cdr table (call detail records, carries tens of millions to hundreds of millions of rows) ---
    // answer_time / billsec are INSERT-required columns (previously manually ALTER-patched;
    // new DBs must have them in the create-table statement).
    // ====================================================================
    // Tenant (REQ-TENANT-001) — tenant-dimension isolation
    // tenant_id is the foreign key for all business tables; tenant_name is the
    // human-readable identifier, present throughout logs/CDRs/APIs.
    // Match rule (matched on inbound): domain matches SIP Realm, did_prefix
    // matches inbound DID, trunk matches inbound trunk name.
    // Default tenant (id=1, name='default') is INSERTed at the end of run_migrations,
    // backward-compatible with zero-tenant-era legacy data.
    // ====================================================================
    let _ = sqlx::query(&match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS tenants (
                id             INTEGER PRIMARY KEY AUTOINCREMENT,
                tenant_name    TEXT    NOT NULL UNIQUE,
                description    TEXT    NOT NULL DEFAULT '',
                enabled        INTEGER NOT NULL DEFAULT 1,
                match_domain   TEXT    NOT NULL DEFAULT '',
                match_did_prefix TEXT  NOT NULL DEFAULT '',
                match_trunk    TEXT    NOT NULL DEFAULT '',
                created_at     TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at     TEXT    NOT NULL DEFAULT (datetime('now'))
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS tenants (
                id             BIGSERIAL PRIMARY KEY,
                tenant_name    VARCHAR(64)  NOT NULL UNIQUE,
                description    VARCHAR(256) NOT NULL DEFAULT '',
                enabled        INTEGER     NOT NULL DEFAULT 1,
                match_domain   VARCHAR(128) NOT NULL DEFAULT '',
                match_did_prefix VARCHAR(64) NOT NULL DEFAULT '',
                match_trunk    VARCHAR(64)  NOT NULL DEFAULT '',
                created_at     TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at     TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )",
        _ =>
            "CREATE TABLE IF NOT EXISTS tenants (
                id             BIGINT AUTO_INCREMENT PRIMARY KEY,
                tenant_name    VARCHAR(64)  NOT NULL UNIQUE,
                description    VARCHAR(256) NOT NULL DEFAULT '',
                enabled        TINYINT(1)   NOT NULL DEFAULT 1,
                match_domain   VARCHAR(128) NOT NULL DEFAULT '',
                match_did_prefix VARCHAR(64) NOT NULL DEFAULT '',
                match_trunk    VARCHAR(64)  NOT NULL DEFAULT '',
                created_at     TEXT NOT NULL DEFAULT (CAST(CURRENT_TIMESTAMP(3) AS CHAR)),
                updated_at     TEXT NOT NULL DEFAULT (CAST(CURRENT_TIMESTAMP(3) AS CHAR))
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
    }).execute(pool).await;

    // Ensure the default tenant exists (id=1, name='nsbc.local' — SIP default realm)
    {
        let cnt: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM tenants")
            .fetch_one(pool).await.unwrap_or(0);
        if cnt == 0 {
            let _ = sqlx::query(
                "INSERT INTO tenants (id, tenant_name, description, enabled) VALUES (1, 'nsbc.local', 'Default SIP realm', 1)"
            ).execute(pool).await;
            // Auto-increment ID alignment (PG uses setval, SQLite AUTOINCREMENT no-op, MySQL AUTO_INCREMENT no-op)
            if backend == "postgres" {
                let _ = sqlx::query("SELECT setval(pg_get_serial_sequence('tenants','id'), GREATEST(COALESCE((SELECT MAX(id) FROM tenants),1),1), true)").execute(pool).await;
            }
        }
    }

    // ================================================================
    // CDR (call detail record)
    // ================================================================
    // Index strategy: single start_time index already covers time-range queries; caller/callee
    // each have their own index for number filtering; compound (start_time, caller) /
    // (start_time, callee) covers the most common "time range + number" query pattern.
    // SQLite: no native partitioning — rely on WAL + auto_vacuum + good indexes; single
    // table with 1-200 million rows is proven usable.
    // PostgreSQL: monthly partitioning recommended (RANGE PARTITION BY start_time_date),
    // see run_cdr_partitioning().
    // MySQL: PARTITION BY RANGE (TO_DAYS(start_time)) recommended, see run_cdr_partitioning().
    let cdr_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS cdr (
                id           INTEGER PRIMARY KEY AUTOINCREMENT,
                call_id      TEXT    NOT NULL UNIQUE,
                a_call_id    TEXT,
                b_call_id    TEXT,
                caller       TEXT,
                callee       TEXT,
                start_time   TEXT    NOT NULL,
                answer_time  TEXT,
                end_time     TEXT,
                duration_sec INTEGER,
                billsec      INTEGER,
                cause_code   INTEGER,
                cause_text   TEXT,
                leg_a_final  INTEGER,
                leg_b_final  INTEGER,
                metadata     TEXT,
                created_at   TEXT    NOT NULL DEFAULT (datetime('now'))
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS cdr (
                id           BIGSERIAL PRIMARY KEY,
                call_id      VARCHAR(127) NOT NULL UNIQUE,
                a_call_id    VARCHAR(127),
                b_call_id    VARCHAR(127),
                caller       VARCHAR(64),
                callee       VARCHAR(64),
                start_time   TEXT         NOT NULL,
                answer_time  TEXT,
                end_time     TEXT,
                duration_sec INTEGER,
                billsec      INTEGER,
                cause_code   INTEGER,
                cause_text   VARCHAR(64),
                leg_a_final  INTEGER,
                leg_b_final  INTEGER,
                metadata     TEXT,
                created_at   TEXT    NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )",
        "mysql" =>
            "CREATE TABLE IF NOT EXISTS cdr (
                id           BIGINT AUTO_INCREMENT PRIMARY KEY,
                call_id      VARCHAR(127) NOT NULL UNIQUE,
                a_call_id    VARCHAR(127),
                b_call_id    VARCHAR(127),
                caller       VARCHAR(64),
                callee       VARCHAR(64),
                start_time   VARCHAR(40)  NOT NULL,
                answer_time  VARCHAR(40),
                end_time     VARCHAR(40),
                duration_sec INT,
                billsec      INT,
                cause_code   INT,
                cause_text   VARCHAR(64),
                leg_a_final  INT,
                leg_b_final  INT,
                metadata     JSON,
                created_at   DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
        _ => {
            return Err(sqlx::Error::Configuration(
                format!("unsupported NSBC_DB_DSN scheme: {backend}").into()
            ));
        }
    };
    sqlx::query(cdr_ddl).execute(pool).await?;

    // --- cdr indexes (idempotent, IF NOT EXISTS) ---
    // Single-column: caller / callee / start_time / cause_code for basic filtering;
    // compound (start_time, caller) / (start_time, callee) for "time range + number" queries.
    // Note: compound indexes cannot go through a format! loop (would become ON cdr((a,b))
    // → SQLite row value misused).
    let cdr_single_indexes: &[(&str, &str)] = &[
        ("idx_cdr_start",  "start_time"),
        ("idx_cdr_caller", "caller"),
        ("idx_cdr_callee", "callee"),
        ("idx_cdr_cause",  "cause_code"),
    ];
    for (idx, col) in cdr_single_indexes {
        ensure_index(pool, backend, idx, "cdr", col).await;
    }
    ensure_index(pool, backend, "idx_cdr_start_caller", "cdr", "start_time, caller").await;
    ensure_index(pool, backend, "idx_cdr_start_callee", "cdr", "start_time, callee").await;
    ensure_index(pool, backend, "idx_cdr_cause_start", "cdr", "cause_code, start_time").await;

    // --- Upgrade migration: append answer_time / billsec to old tables (idempotent) ---
    ensure_column(pool, backend, "cdr", "answer_time", "TEXT", "TEXT", "VARCHAR(40)").await;
    ensure_column(pool, backend, "cdr", "billsec", "INTEGER", "INTEGER", "INT").await;

    // SQLite: enable WAL + auto_vacuum=INCREMENTAL (essential for multi-million-row data)
    // busy_timeout=5000: WAL 模式下多 reader 竞争 writer 时最多等 5s
    // wal_autocheckpoint=1000: WAL 超过 1000 页自动 checkpoint（默认 1000）
    if backend == "sqlite" {
        let _ = sqlx::query("PRAGMA journal_mode=WAL").execute(pool).await;
        let _ = sqlx::query("PRAGMA auto_vacuum=INCREMENTAL").execute(pool).await;
        let _ = sqlx::query("PRAGMA busy_timeout=5000").execute(pool).await;
        let _ = sqlx::query("PRAGMA wal_autocheckpoint=1000").execute(pool).await;
    }

    // --- config_history ---
    let cfg_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS config_history (
                id          INTEGER PRIMARY KEY AUTOINCREMENT,
                changed_at  TEXT    NOT NULL DEFAULT (datetime('now')),
                actor       TEXT    NOT NULL,
                action      TEXT    NOT NULL,
                key         TEXT,
                old_value   TEXT,
                new_value   TEXT,
                session_id  TEXT
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS config_history (
                id          BIGSERIAL PRIMARY KEY,
                changed_at  TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                actor       VARCHAR(64) NOT NULL,
                action      VARCHAR(16) NOT NULL,
                key         VARCHAR(256),
                old_value   TEXT,
                new_value   TEXT,
                session_id  VARCHAR(128)
            )",
        "mysql" =>
            "CREATE TABLE IF NOT EXISTS config_history (
                id          BIGINT AUTO_INCREMENT PRIMARY KEY,
                changed_at  DATETIME(3) NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                actor       VARCHAR(64) NOT NULL,
                action      VARCHAR(16) NOT NULL,
                `key`       VARCHAR(256),
                old_value   TEXT,
                new_value   TEXT,
                session_id  VARCHAR(128)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
        _ => unreachable!(),
    };
    sqlx::query(cfg_ddl).execute(pool).await?;

    // --- audit_log (Web-side auth/operation events) ---
    let audit_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS audit_log (
                id          INTEGER PRIMARY KEY AUTOINCREMENT,
                ts          TEXT    NOT NULL DEFAULT (datetime('now')),
                event       TEXT    NOT NULL,
                actor       TEXT,
                ip          TEXT,
                target      TEXT,
                status      TEXT,
                detail      TEXT
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS audit_log (
                id          BIGSERIAL PRIMARY KEY,
                ts          TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                event       VARCHAR(32) NOT NULL,
                actor       VARCHAR(64),
                ip          INET,
                target      VARCHAR(256),
                status      VARCHAR(16),
                detail      TEXT
            )",
        "mysql" =>
            "CREATE TABLE IF NOT EXISTS audit_log (
                id          BIGINT AUTO_INCREMENT PRIMARY KEY,
                ts          DATETIME(3) NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                event       VARCHAR(32) NOT NULL,
                actor       VARCHAR(64),
                ip          VARCHAR(64),
                target      VARCHAR(256),
                status      VARCHAR(16),
                detail      TEXT
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
        _ => unreachable!(),
    };
    sqlx::query(audit_ddl).execute(pool).await?;

    // --- registrations (REQ-DATA-SVC-002 C→Web register.write target table) ---
    // C-side snapshot pushed via UDS (extensions + register-type trunk outbound registration state).
    // user_name + instance_id is unique (multi-terminal/GRUU scenarios); repeated pushes UPSERT
    // to refresh. Time columns uniformly use TEXT storing ISO 8601 strings (same pattern as
    // cdr.start_time, compatible across all three backends).
    // NAT metadata (REQ-NAT-001): received_ip/received_port/nat_detected/
    // public_contact/transport are filled by C-side registrar.c detection, Web stores as-is.
    let reg_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS registrations (
                id             INTEGER PRIMARY KEY AUTOINCREMENT,
                user_name      TEXT    NOT NULL,
                contact        TEXT,
                instance_id    TEXT    NOT NULL DEFAULT '',
                agent          TEXT,
                expires_at     TEXT,
                registered_at  TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at     TEXT,
                received_ip    TEXT    NOT NULL DEFAULT '',
                received_port  INTEGER NOT NULL DEFAULT 0,
                nat_detected   INTEGER NOT NULL DEFAULT 0,
                public_contact TEXT    NOT NULL DEFAULT '',
                transport      TEXT    NOT NULL DEFAULT '',
                UNIQUE (user_name, instance_id)
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS registrations (
                id             BIGSERIAL PRIMARY KEY,
                user_name      VARCHAR(64) NOT NULL,
                contact        TEXT,
                instance_id    VARCHAR(128) NOT NULL DEFAULT '',
                agent          TEXT,
                expires_at     TEXT,
                registered_at  TEXT    NOT NULL DEFAULT NOW()::text,
                updated_at     TEXT,
                received_ip    VARCHAR(64) NOT NULL DEFAULT '',
                received_port  INTEGER NOT NULL DEFAULT 0,
                nat_detected   INTEGER NOT NULL DEFAULT 0,
                public_contact TEXT    NOT NULL DEFAULT '',
                transport      VARCHAR(16) NOT NULL DEFAULT '',
                UNIQUE (user_name, instance_id)
            )",
        "mysql" =>
            "CREATE TABLE IF NOT EXISTS registrations (
                id             BIGINT AUTO_INCREMENT PRIMARY KEY,
                user_name      VARCHAR(64) NOT NULL,
                contact        TEXT,
                instance_id    VARCHAR(128) NOT NULL DEFAULT '',
                agent          TEXT,
                expires_at     TEXT,
                registered_at  DATETIME(3) NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at     TEXT,
                received_ip    VARCHAR(64) NOT NULL DEFAULT '',
                received_port  INT NOT NULL DEFAULT 0,
                nat_detected   TINYINT(1) NOT NULL DEFAULT 0,
                public_contact VARCHAR(256) NOT NULL DEFAULT '',
                transport      VARCHAR(16) NOT NULL DEFAULT '',
                UNIQUE KEY uq_reg_user_inst (user_name, instance_id)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
        _ => unreachable!(),
    };
    sqlx::query(reg_ddl).execute(pool).await?;

    // --- registrations NAT fields ALTER TABLE migration (REQ-NAT-001) ---
    // Add 5 NAT columns to existing registrations table; new tables (CREATE TABLE IF NOT EXISTS)
    // already include them — this ALTER only applies to "upgrade from old table" scenarios.
    // Each backend handles IF NOT EXISTS independently.
    {
        let nat_cols: &[(&str, &str, &str)] = &[
            ("received_ip",    "TEXT NOT NULL DEFAULT ''",          "VARCHAR(64) NOT NULL DEFAULT ''"),
            ("received_port",  "INTEGER NOT NULL DEFAULT 0",        "INTEGER NOT NULL DEFAULT 0"),
            ("nat_detected",   "INTEGER NOT NULL DEFAULT 0",        "INTEGER NOT NULL DEFAULT 0"),
            ("public_contact", "TEXT NOT NULL DEFAULT ''",          "TEXT NOT NULL DEFAULT ''"),
            ("transport",      "TEXT NOT NULL DEFAULT ''",          "VARCHAR(16) NOT NULL DEFAULT ''"),
        ];
        if backend == "sqlite" {
            let cols: Vec<(i64, String)> =
                sqlx::query_as("PRAGMA table_info(registrations)")
                    .fetch_all(pool).await.unwrap_or_default();
            let col_names: Vec<&str> = cols.iter().map(|(_, c)| c.as_str()).collect();
            for (name, _, _) in nat_cols {
                if !col_names.contains(name) {
                    let _ = sqlx::query(&format!(
                        "ALTER TABLE registrations ADD COLUMN {} {}", name, "TEXT NOT NULL DEFAULT ''"
                    )).execute(pool).await;
                }
            }
        } else if backend == "postgres" {
            for (name, _, pg_def) in nat_cols {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE registrations ADD COLUMN IF NOT EXISTS {} {}", name, pg_def
                )).execute(pool).await;
            }
        } else if backend == "mysql" {
            // 逐列探测，避免任一列已存在导致整条多列 ALTER 失败
            for (name, _, _) in nat_cols {
                let def = match *name {
                    "received_port" => "INT NOT NULL DEFAULT 0",
                    "nat_detected"  => "TINYINT(1) NOT NULL DEFAULT 0",
                    "transport"     => "VARCHAR(16) NOT NULL DEFAULT ''",
                    _               => "VARCHAR(256) NOT NULL DEFAULT ''",
                };
                ensure_column(pool, backend, "registrations", name, "", "", def).await;
            }
        }
    }

    // --- runtime_state (REQ-DATA-SVC-002 runtime.write target table) ---
    // Call state change trajectory (DIALING/EARLY/ANSWERED/HANGUP...), real-time trajectory
    // outside of CDR. Note: create-table and index must be two separate statements (sqlx
    // prepared statements do not support `;` chains).
    let rt_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS runtime_state (
                id       INTEGER PRIMARY KEY AUTOINCREMENT,
                call_id  TEXT    NOT NULL,
                state    TEXT    NOT NULL,
                detail   TEXT,
                ts       TEXT    NOT NULL DEFAULT (datetime('now'))
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS runtime_state (
                id       BIGSERIAL PRIMARY KEY,
                call_id  VARCHAR(128) NOT NULL,
                state    VARCHAR(32)  NOT NULL,
                detail   TEXT,
                ts       TEXT    NOT NULL DEFAULT NOW()::text
            )",
        "mysql" =>
            "CREATE TABLE IF NOT EXISTS runtime_state (
                id       BIGINT AUTO_INCREMENT PRIMARY KEY,
                call_id  VARCHAR(128) NOT NULL,
                state    VARCHAR(32)  NOT NULL,
                detail   TEXT,
                ts       VARCHAR(40)  NOT NULL DEFAULT '',
                INDEX idx_rt_call (call_id)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
        _ => unreachable!(),
    };
    sqlx::query(rt_ddl).execute(pool).await?;
    ensure_index(pool, backend, "idx_rt_call", "runtime_state", "call_id").await;

    // --- calls (REQ-DATA-SVC-002 session.write target table) ---
    // Real-time session snapshot (UPDATE ON CONFLICT), call_id unique key; every session
    // event refreshes state/event/cause/last_seen; from_num/to_num use CASE WHEN empty-value
    // protection (session events may only carry call_id + state, number fields left empty —
    // avoid overwriting existing values to empty during initialization).
    let calls_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS calls (
                id        INTEGER PRIMARY KEY AUTOINCREMENT,
                call_id   TEXT    NOT NULL UNIQUE,
                from_num  TEXT    NOT NULL DEFAULT '',
                to_num    TEXT    NOT NULL DEFAULT '',
                dir       TEXT    NOT NULL DEFAULT 'inbound',
                state     TEXT    NOT NULL DEFAULT '',
                event     TEXT    NOT NULL DEFAULT '',
                cause     INTEGER NOT NULL DEFAULT 0,
                from_ip   TEXT    NOT NULL DEFAULT '',
                codec_a   TEXT    NOT NULL DEFAULT '',
                codec_b   TEXT    NOT NULL DEFAULT '',
                a_peer_ip TEXT    NOT NULL DEFAULT '',
                b_peer_ip TEXT    NOT NULL DEFAULT '',
                last_seen TEXT    NOT NULL DEFAULT (datetime('now'))
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS calls (
                id        BIGSERIAL PRIMARY KEY,
                call_id   VARCHAR(128) NOT NULL UNIQUE,
                from_num  VARCHAR(64)  NOT NULL DEFAULT '',
                to_num    VARCHAR(64)  NOT NULL DEFAULT '',
                dir       VARCHAR(16)  NOT NULL DEFAULT 'inbound',
                state     VARCHAR(32)  NOT NULL DEFAULT '',
                event     VARCHAR(32)  NOT NULL DEFAULT '',
                cause     INTEGER      NOT NULL DEFAULT 0,
                from_ip   VARCHAR(64)  NOT NULL DEFAULT '',
                codec_a   VARCHAR(32)  NOT NULL DEFAULT '',
                codec_b   VARCHAR(32)  NOT NULL DEFAULT '',
                a_peer_ip VARCHAR(64)  NOT NULL DEFAULT '',
                b_peer_ip VARCHAR(64)  NOT NULL DEFAULT '',
                last_seen TEXT    NOT NULL DEFAULT NOW()::text
            )",
        "mysql" =>
            "CREATE TABLE IF NOT EXISTS calls (
                id        BIGINT AUTO_INCREMENT PRIMARY KEY,
                call_id   VARCHAR(128) NOT NULL UNIQUE,
                from_num  VARCHAR(64)  NOT NULL DEFAULT '',
                to_num    VARCHAR(64)  NOT NULL DEFAULT '',
                dir       VARCHAR(16)  NOT NULL DEFAULT 'inbound',
                state     VARCHAR(32)  NOT NULL DEFAULT '',
                event     VARCHAR(32)  NOT NULL DEFAULT '',
                cause     INT          NOT NULL DEFAULT 0,
                from_ip   VARCHAR(64)  NOT NULL DEFAULT '',
                codec_a   VARCHAR(32)  NOT NULL DEFAULT '',
                codec_b   VARCHAR(32)  NOT NULL DEFAULT '',
                a_peer_ip VARCHAR(64)  NOT NULL DEFAULT '',
                b_peer_ip VARCHAR(64)  NOT NULL DEFAULT '',
                last_seen VARCHAR(40)  NOT NULL DEFAULT ''
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
        _ => unreachable!(),
    };
    sqlx::query(calls_ddl).execute(pool).await?;
    ensure_index(pool, backend, "idx_calls_state", "calls", "state").await;

    // --- Auto-migration: add new columns to existing calls table when missing
    // (SQLite ALTER TABLE ADD COLUMN is safe and idempotent) ---
    // from_ip / codec_a / codec_b / a_peer_ip / b_peer_ip — new columns added this round
    for (col, def) in &[
        ("from_ip",   "TEXT NOT NULL DEFAULT ''"),
        ("codec_a",   "TEXT NOT NULL DEFAULT ''"),
        ("codec_b",   "TEXT NOT NULL DEFAULT ''"),
        ("a_peer_ip", "TEXT NOT NULL DEFAULT ''"),
        ("b_peer_ip", "TEXT NOT NULL DEFAULT ''"),
    ] {
        // 三库幂等加列；MySQL 的 TEXT 列不允许字面量 DEFAULT，故用 VARCHAR(64)
        ensure_column(pool, backend, "calls", col, def, def,
                      "VARCHAR(64) NOT NULL DEFAULT ''").await;
    }

    // --- extensions (REQ-WEB-016 extension management CRUD) ---
    // Each extension: extension (extension number) + ha1 (SIP auth hash) + realm (SIP domain)
    // + enabled (enabled?) + clip (force CLIP) + clir (CLIR Privacy:id) +
    // max_contacts (max simultaneous registrations) + dialplan_match (DP match rule JSON) +
    // description (remark). extension + realm is composite unique key (extension number unique
    // within the same domain).
    let ext_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS extensions (
                id              INTEGER PRIMARY KEY AUTOINCREMENT,
                tenant_id       INTEGER NOT NULL DEFAULT 1,
                extension       TEXT    NOT NULL,
                realm           TEXT    NOT NULL DEFAULT '',
                password        TEXT    NOT NULL DEFAULT '',
                ha1             TEXT    NOT NULL DEFAULT '',
                ha1b            TEXT    NOT NULL DEFAULT '',
                enabled         INTEGER NOT NULL DEFAULT 1,
                clip            TEXT    NOT NULL DEFAULT '',
                clir            INTEGER NOT NULL DEFAULT 0,
                max_contacts    INTEGER NOT NULL DEFAULT 10,
                dialplan_match  TEXT    NOT NULL DEFAULT '{}',
                description     TEXT    NOT NULL DEFAULT '',
                ext_type        TEXT    NOT NULL DEFAULT 'internal',
                external_number TEXT    NOT NULL DEFAULT '',
                trunk_name      TEXT    NOT NULL DEFAULT '',
                display_number  TEXT    NOT NULL DEFAULT '',
                created_at      TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at      TEXT    NOT NULL DEFAULT (datetime('now')),
                UNIQUE(tenant_id, extension, realm)
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS extensions (
                id              BIGSERIAL PRIMARY KEY,
                tenant_id       BIGINT     NOT NULL DEFAULT 1,
                extension       VARCHAR(64)  NOT NULL,
                realm           VARCHAR(128) NOT NULL DEFAULT '',
                password        TEXT         NOT NULL DEFAULT '',
                ha1             VARCHAR(128) NOT NULL DEFAULT '',
                ha1b            VARCHAR(128) NOT NULL DEFAULT '',
                enabled         INTEGER     NOT NULL DEFAULT 1,
                clip            VARCHAR(64)  NOT NULL DEFAULT '',
                clir            INTEGER     NOT NULL DEFAULT 0,
                max_contacts    INTEGER     NOT NULL DEFAULT 10,
                dialplan_match  TEXT       NOT NULL DEFAULT '{}',
                description     VARCHAR(256) NOT NULL DEFAULT '',
                ext_type        VARCHAR(16)  NOT NULL DEFAULT 'internal',
                external_number VARCHAR(64)  NOT NULL DEFAULT '',
                trunk_name      VARCHAR(64)  NOT NULL DEFAULT '',
                display_number  VARCHAR(64)  NOT NULL DEFAULT '',
                created_at      TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at      TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                UNIQUE(tenant_id, extension, realm)
            )",
        "mysql" =>
            "CREATE TABLE IF NOT EXISTS extensions (
                id              BIGINT AUTO_INCREMENT PRIMARY KEY,
                tenant_id       BIGINT       NOT NULL DEFAULT 1,
                extension       VARCHAR(64)  NOT NULL,
                realm           VARCHAR(128) NOT NULL DEFAULT '',
                password        VARCHAR(256) NOT NULL DEFAULT '',
                ha1             VARCHAR(128) NOT NULL DEFAULT '',
                ha1b            VARCHAR(128) NOT NULL DEFAULT '',
                enabled         TINYINT(1)   NOT NULL DEFAULT 1,
                clip            VARCHAR(64)  NOT NULL DEFAULT '',
                clir            TINYINT(1)   NOT NULL DEFAULT 0,
                max_contacts    INT          NOT NULL DEFAULT 10,
                dialplan_match  VARCHAR(2048) NOT NULL DEFAULT '{}',
                description     VARCHAR(256) NOT NULL DEFAULT '',
                ext_type        VARCHAR(16)  NOT NULL DEFAULT 'internal',
                external_number VARCHAR(64)  NOT NULL DEFAULT '',
                trunk_name      VARCHAR(64)  NOT NULL DEFAULT '',
                display_number  VARCHAR(64)  NOT NULL DEFAULT '',
                created_at      TEXT         NOT NULL DEFAULT (CAST(CURRENT_TIMESTAMP(3) AS CHAR)),
                updated_at      TEXT         NOT NULL DEFAULT (CAST(CURRENT_TIMESTAMP(3) AS CHAR)),
                UNIQUE KEY uq_ext_tenant_realm (tenant_id, extension, realm)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
        _ => unreachable!(),
    };
    sqlx::query(ext_ddl).execute(pool).await?;

    // --- extensions upgrade (old tables append external extension columns + tenant_id, idempotent) ---
    {
        const EXT_REQUIRED_COLS: &[(&str, &str, &str)] = &[
            ("tenant_id",        "INTEGER NOT NULL DEFAULT 1",          "BIGINT NOT NULL DEFAULT 1"),
            ("ext_type",         "TEXT NOT NULL DEFAULT 'internal'",    "VARCHAR(16) NOT NULL DEFAULT 'internal'"),
            ("external_number",  "TEXT NOT NULL DEFAULT ''",             "VARCHAR(64) NOT NULL DEFAULT ''"),
            ("trunk_name",       "TEXT NOT NULL DEFAULT ''",             "VARCHAR(64) NOT NULL DEFAULT ''"),
            ("display_number",   "TEXT NOT NULL DEFAULT ''",             "VARCHAR(64) NOT NULL DEFAULT ''"),
        ];
        if backend == "sqlite" {
            let cols: Vec<(i64, String)> = sqlx::query_as(
                "PRAGMA table_info(extensions)"
            ).fetch_all(pool).await.unwrap_or_default();
            let col_names: Vec<&str> = cols.iter().map(|(_, c)| c.as_str()).collect();
            for (name, sql_type, _) in EXT_REQUIRED_COLS {
                if !col_names.contains(name) {
                    let _ = sqlx::query(&format!(
                        "ALTER TABLE extensions ADD COLUMN {} {}", name, sql_type
                    )).execute(pool).await;
                }
            }
        } else if backend == "postgres" {
            for (name, _pg_type, pg_type) in EXT_REQUIRED_COLS {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE extensions ADD COLUMN IF NOT EXISTS {} {}", name, pg_type
                )).execute(pool).await;
            }
        } else if backend == "mysql" {
            let mut sql = String::from("ALTER TABLE extensions ");
            let mut first = true;
            for (name, _sqlite_type, _pg_type) in EXT_REQUIRED_COLS {
                let comma = if first { "" } else { ", " };
                first = false;
                let def = match *name {
                    "tenant_id" => "BIGINT NOT NULL DEFAULT 1",
                    "ext_type"  => "VARCHAR(16) NOT NULL DEFAULT 'internal'",
                    _           => "VARCHAR(64) NOT NULL DEFAULT ''",
                };
                sql.push_str(&format!("{} ADD COLUMN {} {}", comma, name, def));
            }
            let _ = sqlx::query(&sql).execute(pool).await;
        }
    }

    // --- extensions indexes ---
    for (idx, col) in [
        ("idx_ext_enabled", "enabled"),
        ("idx_ext_clip",    "clip"),
    ] {
        ensure_index(pool, backend, idx, "extensions", col).await;
    }

    // --- gateways (REQ-WEB-016 outbound gateway logical group, corresponds to route_group_t) ---
    let gw_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS gateways (
                id          INTEGER PRIMARY KEY AUTOINCREMENT,
                name        TEXT    NOT NULL UNIQUE,
                description TEXT    NOT NULL DEFAULT '',
                enabled     INTEGER NOT NULL DEFAULT 1,
                created_at  TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at  TEXT    NOT NULL DEFAULT (datetime('now'))
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS gateways (
                id          BIGSERIAL PRIMARY KEY,
                name        VARCHAR(64)  NOT NULL UNIQUE,
                description VARCHAR(256) NOT NULL DEFAULT '',
                enabled     INTEGER     NOT NULL DEFAULT 1,
                created_at  TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at  TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )",
        "mysql" =>
            "CREATE TABLE IF NOT EXISTS gateways (
                id          BIGINT AUTO_INCREMENT PRIMARY KEY,
                name        VARCHAR(64)  NOT NULL UNIQUE,
                description VARCHAR(256) NOT NULL DEFAULT '',
                enabled     TINYINT(1)   NOT NULL DEFAULT 1,
                created_at  DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at  DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_gw_name (name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
        _ => unreachable!(),
    };
    sqlx::query(gw_ddl).execute(pool).await?;

    // --- trunks (REQ-WEB-016 trunk, corresponds to trunk_t) ---
    let tr_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS trunks (
                id                      INTEGER PRIMARY KEY AUTOINCREMENT,
                tenant_id               INTEGER NOT NULL DEFAULT 1,
                name                    TEXT    NOT NULL,
                gateway_name            TEXT    NOT NULL DEFAULT '',
                profile_name            TEXT    NOT NULL DEFAULT '',
                kind                    TEXT    NOT NULL DEFAULT 'static_peer',
                proto                   INTEGER NOT NULL DEFAULT 0,
                host                    TEXT    NOT NULL DEFAULT '',
                port                    INTEGER NOT NULL DEFAULT 5060,
                auth_user               TEXT    NOT NULL DEFAULT '',
                realm                   TEXT    NOT NULL DEFAULT '',
                codec_set               TEXT    NOT NULL DEFAULT '',
                weight                  INTEGER NOT NULL DEFAULT 1,
                priority                INTEGER NOT NULL DEFAULT 1,
                enabled                 INTEGER NOT NULL DEFAULT 1,
                max_channels            INTEGER NOT NULL DEFAULT 0,
                failover_code           INTEGER NOT NULL DEFAULT 0,
                description             TEXT    NOT NULL DEFAULT '',
                password                TEXT    NOT NULL DEFAULT '',
                from_user               TEXT    NOT NULL DEFAULT '',
                from_domain             TEXT    NOT NULL DEFAULT '',
                proxy                   TEXT    NOT NULL DEFAULT '',
                register_proxy          TEXT    NOT NULL DEFAULT '',
                expire_seconds          INTEGER NOT NULL DEFAULT 3600,
                retry_seconds           INTEGER NOT NULL DEFAULT 5,
                caller_id_in_from       INTEGER NOT NULL DEFAULT 0,
                contact_params          TEXT    NOT NULL DEFAULT '',
                extension_in_contact    INTEGER NOT NULL DEFAULT 0,
                ping_seconds            INTEGER NOT NULL DEFAULT 0,
                inbound_extension       TEXT    NOT NULL DEFAULT '',
                cid_type                TEXT    NOT NULL DEFAULT '',
                rfc5626                 INTEGER NOT NULL DEFAULT 0,
                reg_id                  TEXT    NOT NULL DEFAULT '',
                peer_ip                 TEXT    NOT NULL DEFAULT '',
                caller_id_pool          TEXT    NOT NULL DEFAULT '',
                per_number_max_channels INTEGER NOT NULL DEFAULT 0,
                custom_headers          TEXT    NOT NULL DEFAULT '',
                created_at              TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at              TEXT    NOT NULL DEFAULT (datetime('now')),
                UNIQUE(tenant_id, name)
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS trunks (
                id                      BIGSERIAL PRIMARY KEY,
                tenant_id               BIGINT     NOT NULL DEFAULT 1,
                name                    VARCHAR(64) NOT NULL,
                gateway_name            VARCHAR(64)  NOT NULL DEFAULT '',
                profile_name            VARCHAR(64)  NOT NULL DEFAULT '',
                kind                    VARCHAR(16)  NOT NULL DEFAULT 'static_peer',
                proto                   INTEGER      NOT NULL DEFAULT 0,
                host                    VARCHAR(256) NOT NULL DEFAULT '',
                port                    INTEGER      NOT NULL DEFAULT 5060,
                auth_user               VARCHAR(64)  NOT NULL DEFAULT '',
                realm                   VARCHAR(128) NOT NULL DEFAULT '',
                codec_set               VARCHAR(32)  NOT NULL DEFAULT '',
                weight                  INTEGER      NOT NULL DEFAULT 1,
                priority                INTEGER      NOT NULL DEFAULT 1,
                enabled                 INTEGER      NOT NULL DEFAULT 1,
                max_channels            INTEGER      NOT NULL DEFAULT 0,
                failover_code           INTEGER      NOT NULL DEFAULT 0,
                description             VARCHAR(256) NOT NULL DEFAULT '',
                password                VARCHAR(256) NOT NULL DEFAULT '',
                from_user               VARCHAR(64)  NOT NULL DEFAULT '',
                from_domain             VARCHAR(256) NOT NULL DEFAULT '',
                proxy                   VARCHAR(256) NOT NULL DEFAULT '',
                register_proxy          VARCHAR(256) NOT NULL DEFAULT '',
                expire_seconds          INTEGER      NOT NULL DEFAULT 3600,
                retry_seconds           INTEGER      NOT NULL DEFAULT 5,
                caller_id_in_from       INTEGER      NOT NULL DEFAULT 0,
                contact_params          VARCHAR(256) NOT NULL DEFAULT '',
                extension_in_contact    INTEGER      NOT NULL DEFAULT 0,
                ping_seconds            INTEGER      NOT NULL DEFAULT 0,
                inbound_extension       VARCHAR(64)  NOT NULL DEFAULT '',
                cid_type                VARCHAR(32)  NOT NULL DEFAULT '',
                rfc5626                 INTEGER      NOT NULL DEFAULT 0,
                reg_id                  VARCHAR(32)  NOT NULL DEFAULT '',
                peer_ip                 VARCHAR(256) NOT NULL DEFAULT '',
                caller_id_pool          VARCHAR(2048) NOT NULL DEFAULT '',
                per_number_max_channels INTEGER      NOT NULL DEFAULT 0,
                custom_headers          VARCHAR(2048) NOT NULL DEFAULT '',
                created_at      TEXT    NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at      TEXT    NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                UNIQUE(tenant_id, name)
            )",
        "mysql" =>
            "CREATE TABLE IF NOT EXISTS trunks (
                id                      BIGINT AUTO_INCREMENT PRIMARY KEY,
                tenant_id               BIGINT       NOT NULL DEFAULT 1,
                name                    VARCHAR(64)  NOT NULL,
                gateway_name            VARCHAR(64)  NOT NULL DEFAULT '',
                profile_name            VARCHAR(64)  NOT NULL DEFAULT '',
                kind                    VARCHAR(16)  NOT NULL DEFAULT 'static_peer',
                proto                   INT          NOT NULL DEFAULT 0,
                host                    VARCHAR(256) NOT NULL DEFAULT '',
                port                    INT          NOT NULL DEFAULT 5060,
                auth_user               VARCHAR(64)  NOT NULL DEFAULT '',
                realm                   VARCHAR(128) NOT NULL DEFAULT '',
                codec_set               VARCHAR(32)  NOT NULL DEFAULT '',
                weight                  INT          NOT NULL DEFAULT 1,
                priority                INT          NOT NULL DEFAULT 1,
                enabled                 TINYINT(1)   NOT NULL DEFAULT 1,
                max_channels            INT          NOT NULL DEFAULT 0,
                failover_code           INT          NOT NULL DEFAULT 0,
                description             VARCHAR(256) NOT NULL DEFAULT '',
                password                VARCHAR(256) NOT NULL DEFAULT '',
                from_user               VARCHAR(64)  NOT NULL DEFAULT '',
                from_domain             VARCHAR(256) NOT NULL DEFAULT '',
                proxy                   VARCHAR(256) NOT NULL DEFAULT '',
                register_proxy          VARCHAR(256) NOT NULL DEFAULT '',
                expire_seconds          INT          NOT NULL DEFAULT 3600,
                retry_seconds           INT          NOT NULL DEFAULT 5,
                caller_id_in_from       TINYINT(1)   NOT NULL DEFAULT 0,
                contact_params          VARCHAR(256) NOT NULL DEFAULT '',
                extension_in_contact    TINYINT(1)   NOT NULL DEFAULT 0,
                ping_seconds            INT          NOT NULL DEFAULT 0,
                inbound_extension       VARCHAR(64)  NOT NULL DEFAULT '',
                cid_type                VARCHAR(32)  NOT NULL DEFAULT '',
                rfc5626                 TINYINT(1)   NOT NULL DEFAULT 0,
                reg_id                  VARCHAR(32)  NOT NULL DEFAULT '',
                peer_ip                 VARCHAR(256) NOT NULL DEFAULT '',
                caller_id_pool          VARCHAR(2048) NOT NULL DEFAULT '',
                per_number_max_channels INT          NOT NULL DEFAULT 0,
                custom_headers          VARCHAR(2048) NOT NULL DEFAULT '',
                created_at              DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at              DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_tr_name (name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
        _ => unreachable!(),
    };
    sqlx::query(tr_ddl).execute(pool).await?;

    // Upgrade: append FreeSWITCH-compatible + user-added columns to existing tables (idempotent)
    // Expert 3.7: explicit REQUIRED_COLS (name, sqlite_type, pg_type) tuples, avoid missing at implementation
    {
        const TRUNK_REQUIRED_COLS: &[(&str, &str, &str)] = &[
            ("tenant_id",              "INTEGER NOT NULL DEFAULT 1",         "BIGINT NOT NULL DEFAULT 1"),
            // (column name, SQLite type, PG type) — profile_name was already added in a separate block earlier; keep here for idempotency
            ("profile_name",          "TEXT NOT NULL DEFAULT ''",          "VARCHAR(64) NOT NULL DEFAULT ''"),
            ("password",               "TEXT NOT NULL DEFAULT ''",          "VARCHAR(256) NOT NULL DEFAULT ''"),
            ("from_user",              "TEXT NOT NULL DEFAULT ''",          "VARCHAR(64) NOT NULL DEFAULT ''"),
            ("from_domain",            "TEXT NOT NULL DEFAULT ''",          "VARCHAR(256) NOT NULL DEFAULT ''"),
            ("proxy",                  "TEXT NOT NULL DEFAULT ''",          "VARCHAR(256) NOT NULL DEFAULT ''"),
            ("register_proxy",         "TEXT NOT NULL DEFAULT ''",          "VARCHAR(256) NOT NULL DEFAULT ''"),
            ("expire_seconds",         "INTEGER NOT NULL DEFAULT 3600",     "INTEGER NOT NULL DEFAULT 3600"),
            ("retry_seconds",          "INTEGER NOT NULL DEFAULT 5",        "INTEGER NOT NULL DEFAULT 5"),
            ("caller_id_in_from",      "INTEGER NOT NULL DEFAULT 0",        "INTEGER NOT NULL DEFAULT 0"),
            ("contact_params",         "TEXT NOT NULL DEFAULT ''",          "VARCHAR(256) NOT NULL DEFAULT ''"),
            ("extension_in_contact",   "INTEGER NOT NULL DEFAULT 0",        "INTEGER NOT NULL DEFAULT 0"),
            ("ping_seconds",           "INTEGER NOT NULL DEFAULT 0",        "INTEGER NOT NULL DEFAULT 0"),
            ("inbound_extension",      "TEXT NOT NULL DEFAULT ''",          "VARCHAR(64) NOT NULL DEFAULT ''"),
            ("cid_type",               "TEXT NOT NULL DEFAULT ''",          "VARCHAR(32) NOT NULL DEFAULT ''"),
            ("rfc5626",                "INTEGER NOT NULL DEFAULT 0",        "INTEGER NOT NULL DEFAULT 0"),
            ("reg_id",                 "TEXT NOT NULL DEFAULT ''",          "VARCHAR(32) NOT NULL DEFAULT ''"),
            ("peer_ip",                "TEXT NOT NULL DEFAULT ''",          "VARCHAR(256) NOT NULL DEFAULT ''"),
            ("caller_id_pool",         "TEXT NOT NULL DEFAULT ''",          "VARCHAR(2048) NOT NULL DEFAULT ''"),
            ("per_number_max_channels","INTEGER NOT NULL DEFAULT 0",        "INTEGER NOT NULL DEFAULT 0"),
            ("custom_headers",         "TEXT NOT NULL DEFAULT ''",          "VARCHAR(2048) NOT NULL DEFAULT ''"),
            ("ims_enabled",            "INTEGER NOT NULL DEFAULT 0",        "INTEGER NOT NULL DEFAULT 0"),
            ("ims_domain",             "TEXT NOT NULL DEFAULT ''",          "VARCHAR(128) NOT NULL DEFAULT ''"),
            ("ims_auto_privacy",       "INTEGER NOT NULL DEFAULT 0",        "INTEGER NOT NULL DEFAULT 0"),
            ("ims_auto_pani",          "INTEGER NOT NULL DEFAULT 0",        "INTEGER NOT NULL DEFAULT 0"),
            ("ims_pani_value",         "TEXT NOT NULL DEFAULT ''",          "VARCHAR(128) NOT NULL DEFAULT ''"),
        ];

        if backend == "sqlite" {
            let cols: Vec<(i64, String)> = sqlx::query_as(
                "PRAGMA table_info(trunks)"
            ).fetch_all(pool).await.unwrap_or_default();
            let col_names: Vec<&str> = cols.iter().map(|(_, c)| c.as_str()).collect();
            for (name, sql_type, _pg_type) in TRUNK_REQUIRED_COLS {
                if !col_names.contains(name) {
                    let _ = sqlx::query(&format!(
                        "ALTER TABLE trunks ADD COLUMN {} {}", name, sql_type
                    )).execute(pool).await;
                }
            }
        } else if backend == "postgres" {
            for (name, _sqlite_type, pg_type) in TRUNK_REQUIRED_COLS {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE trunks ADD COLUMN IF NOT EXISTS {} {}", name, pg_type
                )).execute(pool).await;
            }
        } else if backend == "mysql" {
            let mut sql = String::from("ALTER TABLE trunks ");
            let mut first = true;
            for (name, _sqlite_type, _pg_type) in TRUNK_REQUIRED_COLS {
                let comma = if first { "" } else { ", " };
                first = false;
                let def = match *name {
                    "tenant_id"              => "BIGINT NOT NULL DEFAULT 1",
                    "profile_name"          => "VARCHAR(64) NOT NULL DEFAULT ''",
                    "expire_seconds"        => "INT NOT NULL DEFAULT 3600",
                    "retry_seconds"         => "INT NOT NULL DEFAULT 5",
                    "caller_id_in_from" | "extension_in_contact" | "rfc5626"
                    | "per_number_max_channels"
                    | "ims_enabled" | "ims_auto_privacy" | "ims_auto_pani"
                                            => "TINYINT(1) NOT NULL DEFAULT 0",
                    "ping_seconds"          => "INT NOT NULL DEFAULT 0",
                    "caller_id_pool"        => "VARCHAR(2048) NOT NULL DEFAULT ''",
                    "ims_domain" | "ims_pani_value"
                                            => "VARCHAR(128) NOT NULL DEFAULT ''",
                    _ => "VARCHAR(256) NOT NULL DEFAULT ''",
                };
                sql.push_str(&format!("{}ADD COLUMN {} {}", comma, name, def));
            }
            let _ = sqlx::query(&sql).execute(pool).await;
        }
    }

    // trunks indexes
    for (idx, col) in [
        ("idx_tr_enabled",     "enabled"),
        ("idx_tr_gateway",     "gateway_name"),
        ("idx_tr_profile",     "profile_name"),
        ("idx_tr_priority",    "priority"),
    ] {
        ensure_index(pool, backend, idx, "trunks", col).await;
    }

    // ================ routes (strategy groups) ================
    let rt_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS routes (
                id            INTEGER PRIMARY KEY AUTOINCREMENT,
                name          TEXT    NOT NULL UNIQUE,
                strategy      TEXT    NOT NULL DEFAULT 'priority',
                enabled       INTEGER NOT NULL DEFAULT 1,
                description   TEXT    NOT NULL DEFAULT '',
                created_at    TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at    TEXT    NOT NULL DEFAULT (datetime('now'))
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS routes (
                id            BIGSERIAL PRIMARY KEY,
                name          TEXT    NOT NULL UNIQUE,
                strategy      TEXT    NOT NULL DEFAULT 'priority',
                enabled       INTEGER NOT NULL DEFAULT 1,
                description   TEXT    NOT NULL DEFAULT '',
                created_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS routes (
                id            BIGINT AUTO_INCREMENT PRIMARY KEY,
                name          VARCHAR(128) NOT NULL,
                strategy      VARCHAR(32)  NOT NULL DEFAULT 'priority',
                enabled       TINYINT(1)   NOT NULL DEFAULT 1,
                description   VARCHAR(512) NOT NULL DEFAULT '',
                created_at    DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at    DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_routes_name (name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(rt_ddl).execute(pool).await?;

    // ================ dialplan_rules (extension/DID/outbound rules) ================
    let dp_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS dialplan_rules (
                id            INTEGER PRIMARY KEY AUTOINCREMENT,
                tenant_id     INTEGER NOT NULL DEFAULT 1,
                name          TEXT    NOT NULL,
                layer         TEXT    NOT NULL DEFAULT 'ext',  -- §15: preserved but deprecated, inferred automatically from target prefix
                /* ====== §15 additions ====== */
                profile_name  TEXT    NOT NULL DEFAULT 'internal',
                src_ip_cidr   TEXT    NOT NULL DEFAULT '0.0.0.0/0',
                /* ===================== */
                match_expr    TEXT    NOT NULL,
                caller_match  TEXT    NOT NULL DEFAULT '',
                prio          INTEGER NOT NULL DEFAULT 1,
                strip         INTEGER NOT NULL DEFAULT 0,
                target        TEXT    NOT NULL,
                rec_action    INTEGER NOT NULL DEFAULT 0,  /* 0=none 1=start 2=stop, passed through by C-side dp_execute */
                rec_path_template TEXT NOT NULL DEFAULT '',  /* optional recording path template, empty = system default yyyymmdd/callid_mix_seq.wav */
                rec_fmt       TEXT    NOT NULL DEFAULT '',   /* §19 规则级录音格式：''=全局默认 wav/mp3/opus/mp4 */
                /* IMS force-override 三态字段：0=inherit 1=force on 2=force off */
                force_prack        INTEGER NOT NULL DEFAULT 0,
                force_precondition INTEGER NOT NULL DEFAULT 0,
                force_timer        INTEGER NOT NULL DEFAULT 0,
                force_gruu         INTEGER NOT NULL DEFAULT 0,
                /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override（秒，0=不限/走全局） */
                sched_hangup_s           INTEGER NOT NULL DEFAULT 0,
                originate_call_timeout_s INTEGER NOT NULL DEFAULT 0,
                action_json   TEXT    NOT NULL DEFAULT '{}',
                app_chain     TEXT    NOT NULL DEFAULT '[]',  /* REQ-DP-APP-001: Application chain JSON array */
                enabled       INTEGER NOT NULL DEFAULT 1,
                description   TEXT    NOT NULL DEFAULT '',
                created_at    TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at    TEXT    NOT NULL DEFAULT (datetime('now')),
                UNIQUE(tenant_id, name)
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS dialplan_rules (
                id            BIGSERIAL PRIMARY KEY,
                tenant_id     BIGINT  NOT NULL DEFAULT 1,
                name          TEXT    NOT NULL,
                layer         TEXT    NOT NULL DEFAULT 'ext',  -- §15: preserved but deprecated, inferred automatically from target prefix
                /* ====== §15 additions ====== */
                profile_name  TEXT    NOT NULL DEFAULT 'internal',
                src_ip_cidr   TEXT    NOT NULL DEFAULT '0.0.0.0/0',
                /* ===================== */
                match_expr    TEXT    NOT NULL,
                caller_match  TEXT    NOT NULL DEFAULT '',
                prio          INTEGER NOT NULL DEFAULT 1,
                strip         INTEGER NOT NULL DEFAULT 0,
                target        TEXT    NOT NULL,
                rec_action    INTEGER NOT NULL DEFAULT 0,
                rec_path_template TEXT NOT NULL DEFAULT '',
                rec_fmt       TEXT    NOT NULL DEFAULT '',   /* §19 规则级录音格式：''=全局默认 wav/mp3/opus/mp4 */
                /* IMS force-override 三态字段：0=inherit 1=force on 2=force off */
                force_prack        INTEGER NOT NULL DEFAULT 0,
                force_precondition INTEGER NOT NULL DEFAULT 0,
                force_timer        INTEGER NOT NULL DEFAULT 0,
                force_gruu         INTEGER NOT NULL DEFAULT 0,
                /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override（秒，0=不限/走全局） */
                sched_hangup_s           INTEGER NOT NULL DEFAULT 0,
                originate_call_timeout_s INTEGER NOT NULL DEFAULT 0,
                action_json   TEXT   NOT NULL DEFAULT '{}',
                app_chain     TEXT   NOT NULL DEFAULT '[]',  /* REQ-DP-APP-001: Application chain JSON array */
                enabled       INTEGER NOT NULL DEFAULT 1,
                description   TEXT    NOT NULL DEFAULT '',
                created_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                UNIQUE(tenant_id, name)
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS dialplan_rules (
                id            BIGINT AUTO_INCREMENT PRIMARY KEY,
                tenant_id     BIGINT       NOT NULL DEFAULT 1,
                name          VARCHAR(128) NOT NULL,
                layer         VARCHAR(16)  NOT NULL DEFAULT 'ext',  -- §15: preserved but deprecated, inferred automatically from target prefix
                /* ====== §15 additions ====== */
                profile_name  VARCHAR(32)  NOT NULL DEFAULT 'internal',
                src_ip_cidr   VARCHAR(128) NOT NULL DEFAULT '0.0.0.0/0',
                /* ===================== */
                match_expr    VARCHAR(256) NOT NULL,
                caller_match  VARCHAR(256) NOT NULL DEFAULT '',
                prio          INT          NOT NULL DEFAULT 1,
                strip         INT          NOT NULL DEFAULT 0,
                target        VARCHAR(256) NOT NULL,
                rec_action    INT          NOT NULL DEFAULT 0,
                rec_path_template VARCHAR(256) NOT NULL DEFAULT '',
                rec_fmt       VARCHAR(16)  NOT NULL DEFAULT '',   /* §19 规则级录音格式：''=全局默认 wav/mp3/opus/mp4 */
                /* IMS force-override 三态字段：0=inherit 1=force on 2=force off */
                force_prack        TINYINT NOT NULL DEFAULT 0,
                force_precondition TINYINT NOT NULL DEFAULT 0,
                force_timer        TINYINT NOT NULL DEFAULT 0,
                force_gruu         TINYINT NOT NULL DEFAULT 0,
                /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override（秒，0=不限/走全局） */
                sched_hangup_s           INT NOT NULL DEFAULT 0,
                originate_call_timeout_s INT NOT NULL DEFAULT 0,
                action_json   JSON         NOT NULL,
                app_chain     JSON         NOT NULL,  /* REQ-DP-APP-001: Application chain JSON array */
                enabled       TINYINT(1)   NOT NULL DEFAULT 1,
                description   VARCHAR(512) NOT NULL DEFAULT '',
                created_at    DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at    DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_dp_tenant_name (tenant_id, name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(dp_ddl).execute(pool).await?;

    // dialplan_rules indexes
    for (idx, col) in [
        ("idx_dp_layer",   "layer"),
        ("idx_dp_enabled", "enabled"),
        ("idx_dp_prio",    "prio"),
    ] {
        ensure_index(pool, backend, idx, "dialplan_rules", col).await;
    }

    /* ====== §15 incremental ALTER TABLE: profile_name + src_ip_cidr ======
     * Runtime (table exists and has data): ALTER TABLE ADD COLUMN auto-fills DEFAULT values
     *   -> old rules default profile_name='internal', src_ip_cidr='0.0.0.0/0'
     *   -> behavior unchanged (backward compatible)
     * New DB: CREATE TABLE already includes these columns (see §15.3 DDL)
     *
     * SQLite does not support ALTER with multiple columns at once; issue separate statements
     * MySQL ALTER supports multiple columns at once
     * PostgreSQL ALTER supports multiple columns at once */
    let dp_alter = match backend {
        "mysql" => "ALTER TABLE dialplan_rules \
                    ADD COLUMN profile_name VARCHAR(32) NOT NULL DEFAULT 'internal' AFTER layer, \
                    ADD COLUMN src_ip_cidr  VARCHAR(128) NOT NULL DEFAULT '0.0.0.0/0' AFTER profile_name, \
                    ADD COLUMN rec_action  INT NOT NULL DEFAULT 0 AFTER target, \
                    ADD COLUMN rec_path_template VARCHAR(256) NOT NULL DEFAULT '' AFTER rec_action, \
                    ADD COLUMN force_prack        TINYINT NOT NULL DEFAULT 0 AFTER rec_path_template, \
                    ADD COLUMN force_precondition TINYINT NOT NULL DEFAULT 0 AFTER force_prack, \
                    ADD COLUMN force_timer        TINYINT NOT NULL DEFAULT 0 AFTER force_precondition, \
                    ADD COLUMN force_gruu         TINYINT NOT NULL DEFAULT 0 AFTER force_timer, \
                    ADD COLUMN sched_hangup_s           INT NOT NULL DEFAULT 0 AFTER force_gruu, \
                    ADD COLUMN originate_call_timeout_s INT NOT NULL DEFAULT 0 AFTER sched_hangup_s, \
                    ADD COLUMN app_chain  JSON NOT NULL AFTER action_json",
        _ => {
            // SQLite / PostgreSQL each get their own statements
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN profile_name TEXT NOT NULL DEFAULT 'internal'")
                .execute(pool).await.ok();  // ignore error if column already exists
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN src_ip_cidr TEXT NOT NULL DEFAULT '0.0.0.0/0'")
                .execute(pool).await.ok();
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN rec_action INTEGER NOT NULL DEFAULT 0")
                .execute(pool).await.ok();
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN rec_path_template TEXT NOT NULL DEFAULT ''")
                .execute(pool).await.ok();
            /* IMS force-override 三态字段 */
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN force_prack INTEGER NOT NULL DEFAULT 0")
                .execute(pool).await.ok();
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN force_precondition INTEGER NOT NULL DEFAULT 0")
                .execute(pool).await.ok();
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN force_timer INTEGER NOT NULL DEFAULT 0")
                .execute(pool).await.ok();
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN force_gruu INTEGER NOT NULL DEFAULT 0")
                .execute(pool).await.ok();
            /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override */
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN sched_hangup_s INTEGER NOT NULL DEFAULT 0")
                .execute(pool).await.ok();
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN originate_call_timeout_s INTEGER NOT NULL DEFAULT 0")
                .execute(pool).await.ok();
            /* REQ-DP-APP-001: Application chain column (backfill for existing DBs) */
            sqlx::query("ALTER TABLE dialplan_rules ADD COLUMN app_chain TEXT NOT NULL DEFAULT '[]'")
                .execute(pool).await.ok();
            ""  // return empty string to avoid duplicate execution below
        }
    };
    if !dp_alter.is_empty() {
        sqlx::query(dp_alter).execute(pool).await.ok();
    }
    // §15 new: (profile_name, prio) compound index — high-frequency access point in
    //   the dialplan hot path
    ensure_index(pool, backend, "idx_dp_profile_prio", "dialplan_rules", "profile_name, prio").await;

    // ================ ha_groups (high-availability groups — 双机主备 Active-Standby) ================
    // 字段对齐 conf/ha配置.md 中的 yaml 配置模型
    let ha_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS ha_groups (
                id                      INTEGER PRIMARY KEY AUTOINCREMENT,
                name                    TEXT    NOT NULL UNIQUE,
                enabled                 INTEGER NOT NULL DEFAULT 0,
                peer                    TEXT    NOT NULL DEFAULT '',
                heartbeat_ms            INTEGER NOT NULL DEFAULT 500,
                failover_ms             INTEGER NOT NULL DEFAULT 3000,
                priority                INTEGER NOT NULL DEFAULT 100,
                evlag_warn_ms           INTEGER NOT NULL DEFAULT 200,
                evlag_fail_ms           INTEGER NOT NULL DEFAULT 1000,
                cpu_warn_pct            INTEGER NOT NULL DEFAULT 80,
                cpu_fail_pct            INTEGER NOT NULL DEFAULT 95,
                replica_enabled         INTEGER NOT NULL DEFAULT 0,
                replica_port            INTEGER NOT NULL DEFAULT 5071,
                replica_ring_cap        INTEGER NOT NULL DEFAULT 8192,
                replica_payload_max     INTEGER NOT NULL DEFAULT 4096,
                replica_lag_warn        INTEGER NOT NULL DEFAULT 10000,
                replica_full_resync_interval INTEGER NOT NULL DEFAULT 0,
                bfd_enabled             INTEGER NOT NULL DEFAULT 0,
                bfd_local_disc          INTEGER NOT NULL DEFAULT 1,
                bfd_tx_interval         INTEGER NOT NULL DEFAULT 200,
                bfd_rx_interval         INTEGER NOT NULL DEFAULT 200,
                bfd_detect_mult         INTEGER NOT NULL DEFAULT 3,
                hitless_enabled         INTEGER NOT NULL DEFAULT 0,
                hitless_shm_prefix      TEXT    NOT NULL DEFAULT 'nsbc_ha_',
                hitless_freeze_ms       INTEGER NOT NULL DEFAULT 1000,
                hitless_timeout_ms      INTEGER NOT NULL DEFAULT 10000,
                state                   TEXT    NOT NULL DEFAULT 'standby',
                description             TEXT    NOT NULL DEFAULT '',
                created_at              TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at              TEXT    NOT NULL DEFAULT (datetime('now'))
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS ha_groups (
                id                      BIGSERIAL PRIMARY KEY,
                name                    TEXT    NOT NULL UNIQUE,
                enabled                 INTEGER NOT NULL DEFAULT 0,
                peer                    TEXT    NOT NULL DEFAULT '',
                heartbeat_ms            INTEGER NOT NULL DEFAULT 500,
                failover_ms             INTEGER NOT NULL DEFAULT 3000,
                priority                INTEGER NOT NULL DEFAULT 100,
                evlag_warn_ms           INTEGER NOT NULL DEFAULT 200,
                evlag_fail_ms           INTEGER NOT NULL DEFAULT 1000,
                cpu_warn_pct            INTEGER NOT NULL DEFAULT 80,
                cpu_fail_pct            INTEGER NOT NULL DEFAULT 95,
                replica_enabled         INTEGER NOT NULL DEFAULT 0,
                replica_port            INTEGER NOT NULL DEFAULT 5071,
                replica_ring_cap        INTEGER NOT NULL DEFAULT 8192,
                replica_payload_max     INTEGER NOT NULL DEFAULT 4096,
                replica_lag_warn        INTEGER NOT NULL DEFAULT 10000,
                replica_full_resync_interval INTEGER NOT NULL DEFAULT 0,
                bfd_enabled             INTEGER NOT NULL DEFAULT 0,
                bfd_local_disc          INTEGER NOT NULL DEFAULT 1,
                bfd_tx_interval         INTEGER NOT NULL DEFAULT 200,
                bfd_rx_interval         INTEGER NOT NULL DEFAULT 200,
                bfd_detect_mult         INTEGER NOT NULL DEFAULT 3,
                hitless_enabled         INTEGER NOT NULL DEFAULT 0,
                hitless_shm_prefix      TEXT    NOT NULL DEFAULT 'nsbc_ha_',
                hitless_freeze_ms       INTEGER NOT NULL DEFAULT 1000,
                hitless_timeout_ms      INTEGER NOT NULL DEFAULT 10000,
                state                   TEXT    NOT NULL DEFAULT 'standby',
                description             TEXT    NOT NULL DEFAULT '',
                created_at              TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at              TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS ha_groups (
                id                      BIGINT AUTO_INCREMENT PRIMARY KEY,
                name                    VARCHAR(128) NOT NULL,
                enabled                 TINYINT(1)   NOT NULL DEFAULT 0,
                peer                    VARCHAR(128) NOT NULL DEFAULT '',
                heartbeat_ms            INT          NOT NULL DEFAULT 500,
                failover_ms             INT          NOT NULL DEFAULT 3000,
                priority                INT          NOT NULL DEFAULT 100,
                evlag_warn_ms           INT          NOT NULL DEFAULT 200,
                evlag_fail_ms           INT          NOT NULL DEFAULT 1000,
                cpu_warn_pct            INT          NOT NULL DEFAULT 80,
                cpu_fail_pct            INT          NOT NULL DEFAULT 95,
                replica_enabled         TINYINT(1)   NOT NULL DEFAULT 0,
                replica_port            INT          NOT NULL DEFAULT 5071,
                replica_ring_cap        INT          NOT NULL DEFAULT 8192,
                replica_payload_max     INT          NOT NULL DEFAULT 4096,
                replica_lag_warn        INT          NOT NULL DEFAULT 10000,
                replica_full_resync_interval INT   NOT NULL DEFAULT 0,
                bfd_enabled             TINYINT(1)   NOT NULL DEFAULT 0,
                bfd_local_disc          INT          NOT NULL DEFAULT 1,
                bfd_tx_interval         INT          NOT NULL DEFAULT 200,
                bfd_rx_interval         INT          NOT NULL DEFAULT 200,
                bfd_detect_mult         INT          NOT NULL DEFAULT 3,
                hitless_enabled         TINYINT(1)   NOT NULL DEFAULT 0,
                hitless_shm_prefix      VARCHAR(64)  NOT NULL DEFAULT 'nsbc_ha_',
                hitless_freeze_ms       INT          NOT NULL DEFAULT 1000,
                hitless_timeout_ms      INT          NOT NULL DEFAULT 10000,
                state                   VARCHAR(32)  NOT NULL DEFAULT 'standby',
                description             VARCHAR(512) NOT NULL DEFAULT '',
                created_at              DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at              DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_ha_name (name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(ha_ddl).execute(pool).await?;
    ensure_index(pool, backend, "idx_ha_enabled", "ha_groups", "enabled").await;

// ================ rate_tables (REQ-OAM-009) ================
let rt_ddl = match backend {
    "sqlite" => r#"
        CREATE TABLE IF NOT EXISTS rate_tables (
            id                 INTEGER PRIMARY KEY AUTOINCREMENT,
            prefix             TEXT    NOT NULL UNIQUE,
            name               TEXT    NOT NULL DEFAULT '',
            price_per_min_uc   INTEGER NOT NULL DEFAULT 0,
            connect_fee_uc     INTEGER NOT NULL DEFAULT 0,
            bill_inc_s         INTEGER NOT NULL DEFAULT 1,
            min_bill_s         INTEGER NOT NULL DEFAULT 0,
            initial_s          INTEGER NOT NULL DEFAULT 0,
            enabled            INTEGER NOT NULL DEFAULT 1,
            description        TEXT    NOT NULL DEFAULT '',
            created_at         TEXT    NOT NULL DEFAULT (datetime('now')),
            updated_at         TEXT    NOT NULL DEFAULT (datetime('now'))
        )
    "#,
    "postgres" => r#"
        CREATE TABLE IF NOT EXISTS rate_tables (
            id                 BIGSERIAL PRIMARY KEY,
            prefix             VARCHAR(24)  NOT NULL UNIQUE,
            name               VARCHAR(48)  NOT NULL DEFAULT '',
            price_per_min_uc   BIGINT       NOT NULL DEFAULT 0,
            connect_fee_uc     BIGINT       NOT NULL DEFAULT 0,
            bill_inc_s         INTEGER      NOT NULL DEFAULT 1,
            min_bill_s         INTEGER      NOT NULL DEFAULT 0,
            initial_s          INTEGER      NOT NULL DEFAULT 0,
            enabled            INTEGER      NOT NULL DEFAULT 1,
            description        VARCHAR(256) NOT NULL DEFAULT '',
            created_at         TEXT    NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
            updated_at         TEXT    NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
        )
    "#,
    _ => r#"
        CREATE TABLE IF NOT EXISTS rate_tables (
            id                 BIGINT AUTO_INCREMENT PRIMARY KEY,
            prefix             VARCHAR(24)  NOT NULL UNIQUE,
            name               VARCHAR(48)  NOT NULL DEFAULT '',
            price_per_min_uc   BIGINT       NOT NULL DEFAULT 0,
            connect_fee_uc     BIGINT       NOT NULL DEFAULT 0,
            bill_inc_s         INT          NOT NULL DEFAULT 1,
            min_bill_s         INT          NOT NULL DEFAULT 0,
            initial_s          INT          NOT NULL DEFAULT 0,
            enabled            INTEGER      NOT NULL DEFAULT 1,
            description        VARCHAR(256) NOT NULL DEFAULT '',
            created_at         DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
            updated_at         DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3)
        )
    "#,
};
sqlx::query(rt_ddl).execute(pool).await?;
    ensure_index(pool, backend, "idx_rt_enabled", "rate_tables", "enabled").await;

// ================ accounts (REQ-OAM-009) ================
let acct_ddl = match backend {
    "sqlite" => r#"
        CREATE TABLE IF NOT EXISTS accounts (
            id               INTEGER PRIMARY KEY AUTOINCREMENT,
            account_key      TEXT    NOT NULL UNIQUE,
            balance_uc       INTEGER NOT NULL DEFAULT 0,
            credit_limit_uc  INTEGER NOT NULL DEFAULT 0,
            description      TEXT    NOT NULL DEFAULT '',
            created_at       TEXT    NOT NULL DEFAULT (datetime('now')),
            updated_at       TEXT    NOT NULL DEFAULT (datetime('now'))
        )
    "#,
    "postgres" => r#"
        CREATE TABLE IF NOT EXISTS accounts (
            id               BIGSERIAL PRIMARY KEY,
            account_key      VARCHAR(64)  NOT NULL UNIQUE,
            balance_uc       BIGINT       NOT NULL DEFAULT 0,
            credit_limit_uc  BIGINT       NOT NULL DEFAULT 0,
            description      VARCHAR(256) NOT NULL DEFAULT '',
            created_at       TEXT    NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
            updated_at       TEXT    NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
        )
    "#,
    _ => r#"
        CREATE TABLE IF NOT EXISTS accounts (
            id               BIGINT AUTO_INCREMENT PRIMARY KEY,
            account_key      VARCHAR(64)  NOT NULL UNIQUE,
            balance_uc       BIGINT       NOT NULL DEFAULT 0,
            credit_limit_uc  BIGINT       NOT NULL DEFAULT 0,
            description      VARCHAR(256) NOT NULL DEFAULT '',
            created_at       DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
            updated_at       DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3)
        )
    "#,
};
sqlx::query(acct_ddl).execute(pool).await?;

    // ================ rate_plans (reusable plan template, REQ-BILL-001) ================
    let rp_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS rate_plans (
                id            INTEGER PRIMARY KEY AUTOINCREMENT,
                tenant_id     INTEGER NOT NULL DEFAULT 1,
                name          TEXT    NOT NULL,
                description   TEXT    NOT NULL DEFAULT '',
                enabled       INTEGER NOT NULL DEFAULT 1,
                created_at    TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at    TEXT    NOT NULL DEFAULT (datetime('now')),
                UNIQUE(tenant_id, name)
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS rate_plans (
                id            BIGSERIAL PRIMARY KEY,
                tenant_id     BIGINT  NOT NULL DEFAULT 1,
                name          VARCHAR(64) NOT NULL,
                description   TEXT    NOT NULL DEFAULT '',
                enabled       INTEGER NOT NULL DEFAULT 1,
                created_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                UNIQUE(tenant_id, name)
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS rate_plans (
                id            BIGINT AUTO_INCREMENT PRIMARY KEY,
                tenant_id     BIGINT       NOT NULL DEFAULT 1,
                name          VARCHAR(64)  NOT NULL,
                description   VARCHAR(512) NOT NULL DEFAULT '',
                enabled       TINYINT(1)   NOT NULL DEFAULT 1,
                created_at    DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at    DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_rp_tenant_name (tenant_id, name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(rp_ddl).execute(pool).await?;

    // ================ rate_plan_entries (tiered entries, REQ-BILL-001) ================
    let rpe_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS rate_plan_entries (
                id               INTEGER PRIMARY KEY AUTOINCREMENT,
                plan_id          INTEGER NOT NULL,
                prefix           TEXT    NOT NULL,
                trunk_id         INTEGER,
                enabled          INTEGER NOT NULL DEFAULT 1,
                time_from        TEXT,
                time_to          TEXT,
                weekdays         TEXT,
                tier_min_sec     INTEGER NOT NULL DEFAULT 0,
                tier_max_sec     INTEGER,
                price_per_min_uc INTEGER NOT NULL,
                bill_inc_s       INTEGER NOT NULL DEFAULT 60,
                min_bill_s       INTEGER NOT NULL DEFAULT 60,
                connect_fee_uc   INTEGER NOT NULL DEFAULT 0,
                precedence       INTEGER NOT NULL DEFAULT 0
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS rate_plan_entries (
                id               BIGSERIAL PRIMARY KEY,
                plan_id          BIGINT  NOT NULL,
                prefix           VARCHAR(24) NOT NULL,
                trunk_id         BIGINT,
                enabled          INTEGER NOT NULL DEFAULT 1,
                time_from        VARCHAR(16),
                time_to          VARCHAR(16),
                weekdays         VARCHAR(16),
                tier_min_sec     BIGINT  NOT NULL DEFAULT 0,
                tier_max_sec     BIGINT,
                price_per_min_uc BIGINT  NOT NULL,
                bill_inc_s       INTEGER NOT NULL DEFAULT 60,
                min_bill_s       INTEGER NOT NULL DEFAULT 60,
                connect_fee_uc   BIGINT  NOT NULL DEFAULT 0,
                precedence       INTEGER NOT NULL DEFAULT 0
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS rate_plan_entries (
                id               BIGINT AUTO_INCREMENT PRIMARY KEY,
                plan_id          BIGINT      NOT NULL,
                prefix           VARCHAR(24) NOT NULL,
                trunk_id         BIGINT      NULL,
                enabled          TINYINT(1)  NOT NULL DEFAULT 1,
                time_from        VARCHAR(16) NULL,
                time_to          VARCHAR(16) NULL,
                weekdays         VARCHAR(16) NULL,
                tier_min_sec     BIGINT      NOT NULL DEFAULT 0,
                tier_max_sec     BIGINT      NULL,
                price_per_min_uc BIGINT      NOT NULL,
                bill_inc_s       INT         NOT NULL DEFAULT 60,
                min_bill_s       INT         NOT NULL DEFAULT 60,
                connect_fee_uc   BIGINT      NOT NULL DEFAULT 0,
                precedence       INT         NOT NULL DEFAULT 0,
                INDEX idx_rpe_plan_prefix (plan_id, prefix)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(rpe_ddl).execute(pool).await?;
    // index for sqlite & postgres & mysql (idempotent)
    ensure_index(pool, backend, "idx_rpe_plan_prefix", "rate_plan_entries", "plan_id, prefix").await;

    // ================ trunk_rate_overrides (trunk-dimension special rates, REQ-BILL-001) ================
    let tro_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS trunk_rate_overrides (
                id               INTEGER PRIMARY KEY AUTOINCREMENT,
                trunk_id         INTEGER NOT NULL,
                prefix           TEXT    NOT NULL,
                price_per_min_uc INTEGER NOT NULL,
                bill_inc_s       INTEGER NOT NULL DEFAULT 60,
                UNIQUE(trunk_id, prefix)
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS trunk_rate_overrides (
                id               BIGSERIAL PRIMARY KEY,
                trunk_id         BIGINT      NOT NULL,
                prefix           VARCHAR(24) NOT NULL,
                price_per_min_uc BIGINT      NOT NULL,
                bill_inc_s       INTEGER     NOT NULL DEFAULT 60,
                UNIQUE(trunk_id, prefix)
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS trunk_rate_overrides (
                id               BIGINT AUTO_INCREMENT PRIMARY KEY,
                trunk_id         BIGINT      NOT NULL,
                prefix           VARCHAR(24) NOT NULL,
                price_per_min_uc BIGINT      NOT NULL,
                bill_inc_s       INT         NOT NULL DEFAULT 60,
                UNIQUE KEY uq_tro_trunk_prefix (trunk_id, prefix)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(tro_ddl).execute(pool).await?;

    // ================ billing_transactions (ledger, REQ-BILL-001) ================
    let bt_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS billing_transactions (
                id              INTEGER PRIMARY KEY AUTOINCREMENT,
                account_id      INTEGER NOT NULL,
                call_id         TEXT,
                tx_type         TEXT    NOT NULL,
                amount_uc       INTEGER NOT NULL,
                balance_after_uc INTEGER NOT NULL,
                operator        TEXT,
                remark          TEXT,
                created_at      TEXT    NOT NULL DEFAULT (datetime('now'))
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS billing_transactions (
                id              BIGSERIAL PRIMARY KEY,
                account_id      BIGINT      NOT NULL,
                call_id         VARCHAR(127),
                tx_type         VARCHAR(16) NOT NULL,
                amount_uc       BIGINT      NOT NULL,
                balance_after_uc BIGINT     NOT NULL,
                operator        VARCHAR(64),
                remark          TEXT,
                created_at      TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS billing_transactions (
                id              BIGINT AUTO_INCREMENT PRIMARY KEY,
                account_id      BIGINT       NOT NULL,
                call_id         VARCHAR(127) NULL,
                tx_type         VARCHAR(16)  NOT NULL,
                amount_uc       BIGINT       NOT NULL,
                balance_after_uc BIGINT      NOT NULL,
                operator        VARCHAR(64)  NULL,
                remark          TEXT         NULL,
                created_at      DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                INDEX idx_bt_account (account_id),
                INDEX idx_bt_call (call_id),
                INDEX idx_bt_created (created_at)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(bt_ddl).execute(pool).await?;
    // indexes for sqlite & postgres
    ensure_index(pool, backend, "idx_bt_account", "billing_transactions", "account_id").await;
    ensure_index(pool, backend, "idx_bt_call", "billing_transactions", "call_id").await;
    ensure_index(pool, backend, "idx_bt_created", "billing_transactions", "created_at").await;
    // Idempotency key for call settlement: one ledger row per (account, call).
    // NULL call_id (topup/refund) stays unaffected on all three backends.
    ensure_unique_index(pool, backend, "uq_bt_account_call", "billing_transactions", "account_id, call_id").await;

    // --- accounts upgrade: add billing columns (idempotent, cross-backend) ---
    {
        const ACCT_REQUIRED_COLS: &[(&str, &str, &str, &str)] = &[
            ("tenant_id",    "INTEGER NOT NULL DEFAULT 1",  "BIGINT NOT NULL DEFAULT 1",    "BIGINT NOT NULL DEFAULT 1"),
            ("account_type", "TEXT NOT NULL DEFAULT 'extension'", "VARCHAR(16) NOT NULL DEFAULT 'extension'", "VARCHAR(16) NOT NULL DEFAULT 'extension'"),
            ("rate_plan_id", "INTEGER",                     "BIGINT",                        "BIGINT"),
            ("low_threshold_uc", "INTEGER NOT NULL DEFAULT 0", "BIGINT NOT NULL DEFAULT 0", "BIGINT NOT NULL DEFAULT 0"),
        ];
        if backend == "sqlite" {
            let cols: Vec<(i64, String)> = sqlx::query_as("PRAGMA table_info(accounts)")
                .fetch_all(pool).await.unwrap_or_default();
            let col_names: Vec<&str> = cols.iter().map(|(_, c)| c.as_str()).collect();
            for (name, sql_type, _pg_type, _my_type) in ACCT_REQUIRED_COLS {
                if !col_names.contains(name) {
                    let _ = sqlx::query(&format!(
                        "ALTER TABLE accounts ADD COLUMN {} {}", name, sql_type
                    )).execute(pool).await;
                }
            }
        } else if backend == "postgres" {
            for (name, _sqlite, pg_type, _my) in ACCT_REQUIRED_COLS {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE accounts ADD COLUMN IF NOT EXISTS {} {}", name, pg_type
                )).execute(pool).await;
            }
        } else if backend == "mysql" {
            let mut missing: Vec<String> = Vec::new();
            for (name, _sq, _pg, my_type) in ACCT_REQUIRED_COLS {
                let cnt: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM information_schema.columns WHERE table_schema = DATABASE() AND table_name='accounts' AND column_name=?")
                    .bind(name).fetch_one(pool).await.unwrap_or(0);
                if cnt == 0 {
                    missing.push(format!("ADD COLUMN {} {}", name, my_type));
                }
            }
            if !missing.is_empty() {
                let sql = format!("ALTER TABLE accounts {}", missing.join(", "));
                let _ = sqlx::query(&sql).execute(pool).await;
            }
        }
    }

    // --- rate_tables upgrade: add tenant_id / rate_plan_id (idempotent, cross-backend) ---
    {
        const RT_REQUIRED_COLS: &[(&str, &str, &str, &str)] = &[
            ("tenant_id",    "INTEGER NOT NULL DEFAULT 1",  "BIGINT NOT NULL DEFAULT 1",    "BIGINT NOT NULL DEFAULT 1"),
            ("rate_plan_id", "INTEGER",                     "BIGINT",                        "BIGINT"),
        ];
        if backend == "sqlite" {
            let cols: Vec<(i64, String)> = sqlx::query_as("PRAGMA table_info(rate_tables)")
                .fetch_all(pool).await.unwrap_or_default();
            let col_names: Vec<&str> = cols.iter().map(|(_, c)| c.as_str()).collect();
            for (name, sql_type, _pg_type, _my_type) in RT_REQUIRED_COLS {
                if !col_names.contains(name) {
                    let _ = sqlx::query(&format!(
                        "ALTER TABLE rate_tables ADD COLUMN {} {}", name, sql_type
                    )).execute(pool).await;
                }
            }
        } else if backend == "postgres" {
            for (name, _sqlite, pg_type, _my) in RT_REQUIRED_COLS {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE rate_tables ADD COLUMN IF NOT EXISTS {} {}", name, pg_type
                )).execute(pool).await;
            }
        } else if backend == "mysql" {
            let mut missing: Vec<String> = Vec::new();
            for (name, _sq, _pg, my_type) in RT_REQUIRED_COLS {
                let cnt: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM information_schema.columns WHERE table_schema = DATABASE() AND table_name='rate_tables' AND column_name=?")
                    .bind(name).fetch_one(pool).await.unwrap_or(0);
                if cnt == 0 {
                    missing.push(format!("ADD COLUMN {} {}", name, my_type));
                }
            }
            if !missing.is_empty() {
                let sql = format!("ALTER TABLE rate_tables {}", missing.join(", "));
                let _ = sqlx::query(&sql).execute(pool).await;
            }
        }
    }

    // ================ time_groups (time policy groups) ================
    let tg_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS time_groups (
                id            INTEGER PRIMARY KEY AUTOINCREMENT,
                name          TEXT    NOT NULL UNIQUE,
                enabled       INTEGER NOT NULL DEFAULT 1,
                time_ranges   TEXT    NOT NULL DEFAULT '[]',
                fallback_to   TEXT    NOT NULL DEFAULT '',
                description   TEXT    NOT NULL DEFAULT '',
                created_at    TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at    TEXT    NOT NULL DEFAULT (datetime('now'))
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS time_groups (
                id            BIGSERIAL PRIMARY KEY,
                name          TEXT    NOT NULL UNIQUE,
                enabled       INTEGER NOT NULL DEFAULT 1,
                time_ranges   TEXT   NOT NULL DEFAULT '[]',
                fallback_to   TEXT    NOT NULL DEFAULT '',
                description   TEXT    NOT NULL DEFAULT '',
                created_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS time_groups (
                id            BIGINT AUTO_INCREMENT PRIMARY KEY,
                name          VARCHAR(128) NOT NULL,
                enabled       TINYINT(1)   NOT NULL DEFAULT 1,
                time_ranges   JSON         NOT NULL,
                fallback_to   VARCHAR(128) NOT NULL DEFAULT '',
                description   VARCHAR(512) NOT NULL DEFAULT '',
                created_at    DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at    DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_tg_name (name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(tg_ddl).execute(pool).await?;

    // ================ queues (extension queues) ================
    let q_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS queues (
                id            INTEGER PRIMARY KEY AUTOINCREMENT,
                tenant_id     INTEGER NOT NULL DEFAULT 1,
                name          TEXT    NOT NULL,
                enabled       INTEGER NOT NULL DEFAULT 1,
                ring_strategy TEXT    NOT NULL DEFAULT 'ringall',
                max_wait_sec  INTEGER NOT NULL DEFAULT 600,
                wrap_time_s   INTEGER NOT NULL DEFAULT 30,
                require_skill TEXT    NOT NULL DEFAULT '',
                overflow      TEXT    NOT NULL DEFAULT '',
                moh_sound     TEXT    NOT NULL DEFAULT 'default',
                members_json  TEXT    NOT NULL DEFAULT '[]',
                description   TEXT    NOT NULL DEFAULT '',
                created_at    TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at    TEXT    NOT NULL DEFAULT (datetime('now')),
                UNIQUE(tenant_id, name)
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS queues (
                id            BIGSERIAL PRIMARY KEY,
                tenant_id     BIGINT  NOT NULL DEFAULT 1,
                name          TEXT    NOT NULL,
                enabled       INTEGER NOT NULL DEFAULT 1,
                ring_strategy TEXT    NOT NULL DEFAULT 'ringall',
                max_wait_sec  INTEGER NOT NULL DEFAULT 600,
                wrap_time_s   INT     NOT NULL DEFAULT 30,
                require_skill VARCHAR(64)  NOT NULL DEFAULT '',
                overflow      VARCHAR(128) NOT NULL DEFAULT '',
                moh_sound     TEXT    NOT NULL DEFAULT 'default',
                members_json  TEXT   NOT NULL DEFAULT '[]',
                description   TEXT    NOT NULL DEFAULT '',
                created_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                UNIQUE(tenant_id, name)
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS queues (
                id            BIGINT AUTO_INCREMENT PRIMARY KEY,
                tenant_id     BIGINT       NOT NULL DEFAULT 1,
                name          VARCHAR(128) NOT NULL,
                enabled       TINYINT(1)   NOT NULL DEFAULT 1,
                ring_strategy VARCHAR(32)  NOT NULL DEFAULT 'ringall',
                max_wait_sec  INT          NOT NULL DEFAULT 600,
                wrap_time_s   INT          NOT NULL DEFAULT 30,
                require_skill VARCHAR(64)  NOT NULL DEFAULT '',
                overflow      VARCHAR(128) NOT NULL DEFAULT '',
                moh_sound     VARCHAR(128) NOT NULL DEFAULT 'default',
                members_json  JSON         NOT NULL,
                description   VARCHAR(512) NOT NULL DEFAULT '',
                created_at    DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at    DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_q_tenant_name (tenant_id, name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(q_ddl).execute(pool).await?;

    // queues 表幂等升级：旧库缺少 C 侧 cq_queue_t 需要的字段
    // （wrap_time_s / require_skill / overflow），reload 时不再硬编码默认值。
    {
        const QUEUE_REQUIRED_COLS: &[(&str, &str, &str, &str)] = &[
            ("wrap_time_s",
             "INTEGER NOT NULL DEFAULT 30",
             "INT NOT NULL DEFAULT 30",
             "INT NOT NULL DEFAULT 30"),
            ("require_skill",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(64) NOT NULL DEFAULT ''",
             "VARCHAR(64) NOT NULL DEFAULT ''"),
            ("overflow",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(128) NOT NULL DEFAULT ''",
             "VARCHAR(128) NOT NULL DEFAULT ''"),
        ];

        if backend == "sqlite" {
            let cols: Vec<(i64, String)> = sqlx::query_as(
                "PRAGMA table_info(queues)"
            ).fetch_all(pool).await.unwrap_or_default();
            let col_names: Vec<&str> = cols.iter().map(|(_, c)| c.as_str()).collect();
            for (name, sql_type, _pg_type, _my_type) in QUEUE_REQUIRED_COLS {
                if !col_names.contains(name) {
                    let _ = sqlx::query(&format!(
                        "ALTER TABLE queues ADD COLUMN {} {}", name, sql_type
                    )).execute(pool).await;
                }
            }
        } else if backend == "postgres" {
            for (name, _sqlite, pg_type, _my) in QUEUE_REQUIRED_COLS {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE queues ADD COLUMN IF NOT EXISTS {} {}", name, pg_type
                )).execute(pool).await;
            }
        } else if backend == "mysql" {
            let mut missing: Vec<String> = Vec::new();
            for (name, _sq, _pg, my_type) in QUEUE_REQUIRED_COLS {
                let cnt: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM information_schema.columns WHERE table_schema = DATABASE() AND table_name='queues' AND column_name=?")
                    .bind(name).fetch_one(pool).await.unwrap_or(0);
                if cnt == 0 {
                    missing.push(format!("ADD COLUMN {} {}", name, my_type));
                }
            }
            if !missing.is_empty() {
                let sql = format!("ALTER TABLE queues {}", missing.join(", "));
                let _ = sqlx::query(&sql).execute(pool).await;
            }
        }
    }

    // ================ ivr_menus (IVR menus) ================
    // 三层数据模型（REQ-PBX-IVR-001~006）：
    //   tenant_id        — 绑到 SIP Domain（同 extensions/gateways 多租户模型）
    //   entry_node       — 入口节点名（对应 C 侧 ivr_profile_t.nodes[0].name）
    //   nodes_json       — 完整菜单树 JSON（ivr_node_t[] 序列化，含 SUBMENU 跨节点跳转）
    //   options_json     — 遗留扁平选项（兼容旧数据；nodes_json 为空时降级）
    let ivr_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS ivr_menus (
                id              INTEGER PRIMARY KEY AUTOINCREMENT,
                tenant_id       INTEGER NOT NULL DEFAULT 1,
                name            TEXT    NOT NULL,
                enabled         INTEGER NOT NULL DEFAULT 1,
                entry_node      TEXT    NOT NULL DEFAULT 'main',
                nodes_json      TEXT    NOT NULL DEFAULT '[{"name":"main","prompt":"","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,"choices":[],"timeout_action":{"act":"hangup","arg":""},"invalid_action":{"act":"hangup","arg":""}}]',
                prompt_audio    TEXT    NOT NULL DEFAULT '',
                invalid_audio   TEXT    NOT NULL DEFAULT '',
                timeout_sec     INTEGER NOT NULL DEFAULT 10,
                max_attempts    INTEGER NOT NULL DEFAULT 3,
                options_json    TEXT    NOT NULL DEFAULT '[]',
                timeout_target  TEXT    NOT NULL DEFAULT '',
                invalid_target  TEXT    NOT NULL DEFAULT '',
                description     TEXT    NOT NULL DEFAULT '',
                created_at      TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at      TEXT    NOT NULL DEFAULT (datetime('now')),
                UNIQUE(tenant_id, name)
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS ivr_menus (
                id              BIGSERIAL PRIMARY KEY,
                tenant_id       BIGINT  NOT NULL DEFAULT 1,
                name            TEXT    NOT NULL,
                enabled         INTEGER NOT NULL DEFAULT 1,
                entry_node      TEXT    NOT NULL DEFAULT 'main',
                nodes_json      TEXT    NOT NULL DEFAULT '[{"name":"main","prompt":"","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,"choices":[],"timeout_action":{"act":"hangup","arg":""},"invalid_action":{"act":"hangup","arg":""}}]',
                prompt_audio    TEXT    NOT NULL DEFAULT '',
                invalid_audio   TEXT    NOT NULL DEFAULT '',
                timeout_sec     INTEGER NOT NULL DEFAULT 10,
                max_attempts    INTEGER NOT NULL DEFAULT 3,
                options_json    TEXT   NOT NULL DEFAULT '[]',
                timeout_target  TEXT    NOT NULL DEFAULT '',
                invalid_target  TEXT    NOT NULL DEFAULT '',
                description     TEXT    NOT NULL DEFAULT '',
                created_at      TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at      TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                UNIQUE(tenant_id, name)
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS ivr_menus (
                id              BIGINT AUTO_INCREMENT PRIMARY KEY,
                tenant_id       BIGINT       NOT NULL DEFAULT 1,
                name            VARCHAR(128) NOT NULL,
                enabled         TINYINT(1)   NOT NULL DEFAULT 1,
                entry_node      VARCHAR(64)  NOT NULL DEFAULT 'main',
                nodes_json      JSON         NOT NULL,
                prompt_audio    VARCHAR(256) NOT NULL DEFAULT '',
                invalid_audio   VARCHAR(256) NOT NULL DEFAULT '',
                timeout_sec     INT          NOT NULL DEFAULT 10,
                max_attempts    INT          NOT NULL DEFAULT 3,
                options_json    JSON         NOT NULL,
                timeout_target  VARCHAR(256) NOT NULL DEFAULT '',
                invalid_target  VARCHAR(256) NOT NULL DEFAULT '',
                description     VARCHAR(512) NOT NULL DEFAULT '',
                created_at      DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at      DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_ivr_tenant_name (tenant_id, name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(ivr_ddl).execute(pool).await?;

    // --- ivr_menus upgrade（旧表补全所有列，幂等，跨 backend ---
    // REQUIRED_COLS: (col_name, sqlite_ddl, pg_ddl, mysql_ddl)
    // 覆盖 upgrade 前旧表可能缺失的全部列（从 Rust IvrMenu struct 推导）
    {
        const IVR_REQUIRED_COLS: &[(&str, &str, &str, &str)] = &[
            ("tenant_id",
             "INTEGER NOT NULL DEFAULT 1",
             "BIGINT NOT NULL DEFAULT 1",
             "BIGINT NOT NULL DEFAULT 1"),
            ("entry_node",
             "TEXT NOT NULL DEFAULT 'main'",
             "VARCHAR(64) NOT NULL DEFAULT 'main'",
             "VARCHAR(64) NOT NULL DEFAULT 'main'"),
            ("nodes_json",
             "TEXT NOT NULL DEFAULT '[{\"name\":\"main\",\"prompt\":\"\",\"initial_timeout_s\":5,\"interdigit_timeout_s\":3,\"max_retries\":3,\"choices\":[],\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}}]'",
             "TEXT NOT NULL DEFAULT '[{\"name\":\"main\",\"prompt\":\"\",\"initial_timeout_s\":5,\"interdigit_timeout_s\":3,\"max_retries\":3,\"choices\":[],\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}}]'",
             "JSON NOT NULL"),
            ("prompt_audio",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(256) NOT NULL DEFAULT ''",
             "VARCHAR(256) NOT NULL DEFAULT ''"),
            ("invalid_audio",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(256) NOT NULL DEFAULT ''",
             "VARCHAR(256) NOT NULL DEFAULT ''"),
            ("timeout_sec",
             "INTEGER NOT NULL DEFAULT 10",
             "INTEGER NOT NULL DEFAULT 10",
             "INT NOT NULL DEFAULT 10"),
            ("max_attempts",
             "INTEGER NOT NULL DEFAULT 3",
             "INTEGER NOT NULL DEFAULT 3",
             "INT NOT NULL DEFAULT 3"),
            ("options_json",
             "TEXT NOT NULL DEFAULT '[]'",
             "TEXT NOT NULL DEFAULT '[]'",
             "JSON NOT NULL"),
            ("timeout_target",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(256) NOT NULL DEFAULT ''",
             "VARCHAR(256) NOT NULL DEFAULT ''"),
            ("invalid_target",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(256) NOT NULL DEFAULT ''",
             "VARCHAR(256) NOT NULL DEFAULT ''"),
            ("description",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(512) NOT NULL DEFAULT ''",
             "VARCHAR(512) NOT NULL DEFAULT ''"),
            ("created_at",
             "TEXT NOT NULL DEFAULT (datetime('now'))",
             "TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')",
             "DATETIME(3) NOT NULL DEFAULT CURRENT_TIMESTAMP(3)"),
            ("updated_at",
             "TEXT NOT NULL DEFAULT (datetime('now'))",
             "TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')",
             "DATETIME(3) NOT NULL DEFAULT CURRENT_TIMESTAMP(3)"),
        ];

        if backend == "sqlite" {
            let cols: Vec<(i64, String)> = sqlx::query_as(
                "PRAGMA table_info(ivr_menus)"
            ).fetch_all(pool).await.unwrap_or_default();
            let col_names: Vec<&str> = cols.iter().map(|(_, c)| c.as_str()).collect();
            for (name, sql_type, _pg_type, _my_type) in IVR_REQUIRED_COLS {
                if !col_names.contains(name) {
                    let _ = sqlx::query(&format!(
                        "ALTER TABLE ivr_menus ADD COLUMN {} {}", name, sql_type
                    )).execute(pool).await;
                }
            }
        } else if backend == "postgres" {
            for (name, _sqlite, pg_type, _my) in IVR_REQUIRED_COLS {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE ivr_menus ADD COLUMN IF NOT EXISTS {} {}", name, pg_type
                )).execute(pool).await;
            }
        } else if backend == "mysql" {
            // 先查 information_schema 确认哪些列缺失，避免一次性 ALTER TABLE 里有已存在的列导致整批失败
            let mut missing: Vec<String> = Vec::new();
            for (name, _sq, _pg, my_type) in IVR_REQUIRED_COLS {
                let cnt: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM information_schema.columns WHERE table_schema = DATABASE() AND table_name='ivr_menus' AND column_name=?")
                    .bind(name).fetch_one(pool).await.unwrap_or(0);
                if cnt == 0 {
                    missing.push(format!("ADD COLUMN {} {}", name, my_type));
                }
            }
            if !missing.is_empty() {
                let sql = format!("ALTER TABLE ivr_menus {}", missing.join(", "));
                let _ = sqlx::query(&sql).execute(pool).await;
            }
        }
    }

    // ================ sip_profiles (multi-SIP transport Profiles) ================
    // Fields 1:1 aligned with C-side src/include/sip_profile.h sip_profile_t
    let sp_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS sip_profiles (
                id                   INTEGER PRIMARY KEY AUTOINCREMENT,
                name                 TEXT    NOT NULL UNIQUE,
                enabled              INTEGER NOT NULL DEFAULT 1,
                sip_ip               TEXT    NOT NULL DEFAULT '0.0.0.0',
                external_sip_ip      TEXT    NOT NULL DEFAULT '',
                rtp_ip               TEXT    NOT NULL DEFAULT '0.0.0.0',
                external_rtp_ip      TEXT    NOT NULL DEFAULT '',
                sip_udp_port         INTEGER NOT NULL DEFAULT 5060,
                sip_tcp_port         INTEGER NOT NULL DEFAULT 5060,
                sip_tls_port         INTEGER NOT NULL DEFAULT 5061,
                enable_udp           INTEGER NOT NULL DEFAULT 1,
                enable_tcp           INTEGER NOT NULL DEFAULT 1,
                enable_tls           INTEGER NOT NULL DEFAULT 1,
                rtp_port_start       INTEGER NOT NULL DEFAULT 10000,
                rtp_port_end         INTEGER NOT NULL DEFAULT 59999,
                enable_prack         INTEGER NOT NULL DEFAULT 0,
                enable_update        INTEGER NOT NULL DEFAULT 1,
                enable_t140          INTEGER NOT NULL DEFAULT 0,
                /* 3GPP IMS 协议特性开关（与 C 端 sip_profile_t 1:1 对齐） */
                enable_precondition  INTEGER NOT NULL DEFAULT 0,
                enable_timer         INTEGER NOT NULL DEFAULT 0,
                enable_gruu          INTEGER NOT NULL DEFAULT 0,
                dtmf_mode            TEXT    NOT NULL DEFAULT 'rfc4733',
                realm                TEXT    NOT NULL DEFAULT 'nsbc.local',
                auth_calls           INTEGER NOT NULL DEFAULT 0,
                ip_whitelist         TEXT    NOT NULL DEFAULT '',
                ip_blacklist         TEXT    NOT NULL DEFAULT '',
                description          TEXT    NOT NULL DEFAULT '',
                created_at           TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at           TEXT    NOT NULL DEFAULT (datetime('now'))
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS sip_profiles (
                id                   BIGSERIAL PRIMARY KEY,
                name                 TEXT    NOT NULL UNIQUE,
                enabled              INTEGER NOT NULL DEFAULT 1,
                sip_ip               TEXT    NOT NULL DEFAULT '0.0.0.0',
                external_sip_ip      TEXT    NOT NULL DEFAULT '',
                rtp_ip               TEXT    NOT NULL DEFAULT '0.0.0.0',
                external_rtp_ip      TEXT    NOT NULL DEFAULT '',
                sip_udp_port         INTEGER NOT NULL DEFAULT 5060,
                sip_tcp_port         INTEGER NOT NULL DEFAULT 5060,
                sip_tls_port         INTEGER NOT NULL DEFAULT 5061,
                enable_udp           INTEGER NOT NULL DEFAULT 1,
                enable_tcp           INTEGER NOT NULL DEFAULT 1,
                enable_tls           INTEGER NOT NULL DEFAULT 1,
                rtp_port_start       INTEGER NOT NULL DEFAULT 10000,
                rtp_port_end         INTEGER NOT NULL DEFAULT 59999,
                enable_prack         INTEGER NOT NULL DEFAULT 0,
                enable_update        INTEGER NOT NULL DEFAULT 1,
                enable_t140          INTEGER NOT NULL DEFAULT 0,
                /* 3GPP IMS 协议特性开关（与 C 端 sip_profile_t 1:1 对齐） */
                enable_precondition  INTEGER NOT NULL DEFAULT 0,
                enable_timer         INTEGER NOT NULL DEFAULT 0,
                enable_gruu          INTEGER NOT NULL DEFAULT 0,
                dtmf_mode            TEXT    NOT NULL DEFAULT 'rfc4733',
                realm                TEXT    NOT NULL DEFAULT 'nsbc.local',
                auth_calls           INTEGER NOT NULL DEFAULT 0,
                ip_whitelist         TEXT    NOT NULL DEFAULT '',
                ip_blacklist         TEXT    NOT NULL DEFAULT '',
                description          TEXT    NOT NULL DEFAULT '',
                created_at           TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at           TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS sip_profiles (
                id                   BIGINT AUTO_INCREMENT PRIMARY KEY,
                name                 VARCHAR(32)  NOT NULL,
                enabled              TINYINT(1)   NOT NULL DEFAULT 1,
                sip_ip               VARCHAR(64)  NOT NULL DEFAULT '0.0.0.0',
                external_sip_ip      VARCHAR(64)  NOT NULL DEFAULT '',
                rtp_ip               VARCHAR(64)  NOT NULL DEFAULT '0.0.0.0',
                external_rtp_ip      VARCHAR(64)  NOT NULL DEFAULT '',
                sip_udp_port         INT          NOT NULL DEFAULT 5060,
                sip_tcp_port         INT          NOT NULL DEFAULT 5060,
                sip_tls_port         INT          NOT NULL DEFAULT 5061,
                enable_udp           TINYINT(1)   NOT NULL DEFAULT 1,
                enable_tcp           TINYINT(1)   NOT NULL DEFAULT 1,
                enable_tls           TINYINT(1)   NOT NULL DEFAULT 1,
                rtp_port_start       INT          NOT NULL DEFAULT 10000,
                rtp_port_end         INT          NOT NULL DEFAULT 59999,
                enable_prack         TINYINT(1)   NOT NULL DEFAULT 0,
                enable_update        TINYINT(1)   NOT NULL DEFAULT 1,
                dtmf_mode            VARCHAR(16)  NOT NULL DEFAULT 'rfc4733',
                realm                VARCHAR(64)  NOT NULL DEFAULT 'nsbc.local',
                auth_calls           TINYINT(1)   NOT NULL DEFAULT 0,
                ip_whitelist         VARCHAR(512) NOT NULL DEFAULT '',
                ip_blacklist         VARCHAR(512) NOT NULL DEFAULT '',
                description          VARCHAR(512) NOT NULL DEFAULT '',
                created_at           DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at           DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_sp_name (name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(sp_ddl).execute(pool).await?;

    // Upgrade: append auth_calls / ip_whitelist / ip_blacklist to existing tables (idempotent)
    match backend {
        "sqlite" => {
            let cols: Vec<(i64, String)> = sqlx::query_as("PRAGMA table_info(sip_profiles)")
                .fetch_all(pool).await.unwrap_or_default();
            let col_names: Vec<&str> = cols.iter().map(|(_, c)| c.as_str()).collect();
            if !col_names.contains(&"auth_calls") {
                let _ = sqlx::query("ALTER TABLE sip_profiles ADD COLUMN auth_calls INTEGER NOT NULL DEFAULT 0").execute(pool).await;
            }
            if !col_names.contains(&"ip_whitelist") {
                let _ = sqlx::query("ALTER TABLE sip_profiles ADD COLUMN ip_whitelist TEXT NOT NULL DEFAULT ''").execute(pool).await;
            }
            if !col_names.contains(&"ip_blacklist") {
                let _ = sqlx::query("ALTER TABLE sip_profiles ADD COLUMN ip_blacklist TEXT NOT NULL DEFAULT ''").execute(pool).await;
            }
            /* ★ 3GPP IMS 协议特性开关（与 C 端 sip_profile_t.enable_* 对齐） */
            for col in ["enable_t140", "enable_precondition", "enable_timer", "enable_gruu"] {
                if !col_names.contains(&col) {
                    let sql = format!("ALTER TABLE sip_profiles ADD COLUMN {} INTEGER NOT NULL DEFAULT 0", col);
                    let _ = sqlx::query(&sql).execute(pool).await;
                }
            }
        }
        _ => {
            // MySQL 不支持 ADD COLUMN IF NOT EXISTS（MariaDB 扩展），改用 information_schema 探测
            ensure_column(pool, backend, "sip_profiles", "auth_calls",
                "INTEGER NOT NULL DEFAULT 0", "INTEGER NOT NULL DEFAULT 0", "TINYINT(1) NOT NULL DEFAULT 0").await;
            ensure_column(pool, backend, "sip_profiles", "ip_whitelist",
                "TEXT NOT NULL DEFAULT ''", "TEXT NOT NULL DEFAULT ''", "VARCHAR(512) NOT NULL DEFAULT ''").await;
            ensure_column(pool, backend, "sip_profiles", "ip_blacklist",
                "TEXT NOT NULL DEFAULT ''", "TEXT NOT NULL DEFAULT ''", "VARCHAR(512) NOT NULL DEFAULT ''").await;
            /* ★ 3GPP IMS 协议特性开关（与 C 端 sip_profile_t.enable_* 对齐） */
            for col in ["enable_t140", "enable_precondition", "enable_timer", "enable_gruu"] {
                ensure_column(pool, backend, "sip_profiles", col,
                    "INTEGER NOT NULL DEFAULT 0", "INTEGER NOT NULL DEFAULT 0", "TINYINT(1) NOT NULL DEFAULT 0").await;
            }
        }
    }

    ensure_index(pool, backend, "idx_sp_enabled", "sip_profiles", "enabled").await;

    // Default seed: internal (auth_calls=true, mandatory Digest auth) + external (auth_calls=false, FreeSWITCH external mode)
    // Only INSERT IF NOT EXISTS; do not overwrite user changes
    let seed = match backend {
        "sqlite" => r#"
            INSERT OR IGNORE INTO sip_profiles
                (name, enabled, sip_ip, rtp_ip, sip_udp_port, sip_tcp_port, sip_tls_port,
                 enable_udp, enable_tcp, enable_tls, rtp_port_start, rtp_port_end,
                 enable_update, realm, auth_calls, ip_whitelist, ip_blacklist, description)
            VALUES
                ('internal', 1, '0.0.0.0', '0.0.0.0', 5060, 5060, 5061, 1, 1, 0,
                 10000, 59999, 1, 'nsbc.local', 1, '', '',
                 'Internal profile — all endpoints must Digest-authenticate (FreeSWITCH-like internal)'),
                ('external', 1, '0.0.0.0', '0.0.0.0', 5080, 5080, 5081, 1, 1, 0,
                 10000, 59999, 1, 'nsbc.local', 0, '', '',
                 'External profile — FreeSWITCH-like external mode; auth not enforced by default; silent-drop scans via IP blacklist')
        "#,
        "postgres" => r#"
            INSERT INTO sip_profiles
                (name, enabled, sip_ip, rtp_ip, sip_udp_port, sip_tcp_port, sip_tls_port,
                 enable_udp, enable_tcp, enable_tls, rtp_port_start, rtp_port_end,
                 enable_update, realm, auth_calls, ip_whitelist, ip_blacklist, description)
            VALUES
                ('internal', 1, '0.0.0.0', '0.0.0.0', 5060, 5060, 5061, 1, 1, 0,
                 10000, 59999, 1, 'nsbc.local', 1, '', '',
                 'Internal profile — all endpoints must Digest-authenticate (FreeSWITCH-like internal)'),
                ('external', 1, '0.0.0.0', '0.0.0.0', 5080, 5080, 5081, 1, 1, 0,
                 10000, 59999, 1, 'nsbc.local', 0, '', '',
                 'External profile — FreeSWITCH-like external mode; auth not enforced by default; silent-drop scans via IP blacklist')
            ON CONFLICT (name) DO NOTHING
        "#,
        _ => r#"
            INSERT IGNORE INTO sip_profiles
                (name, enabled, sip_ip, rtp_ip, sip_udp_port, sip_tcp_port, sip_tls_port,
                 enable_udp, enable_tcp, enable_tls, rtp_port_start, rtp_port_end,
                 enable_update, realm, auth_calls, ip_whitelist, ip_blacklist, description)
            VALUES
                ('internal', 1, '0.0.0.0', '0.0.0.0', 5060, 5060, 5061, 1, 1, 0,
                 10000, 59999, 1, 'nsbc.local', 1, '', '',
                 'Internal profile — all endpoints must Digest-authenticate (FreeSWITCH-like internal)'),
                ('external', 1, '0.0.0.0', '0.0.0.0', 5080, 5080, 5081, 1, 1, 0,
                 10000, 59999, 1, 'nsbc.local', 0, '', '',
                 'External profile — FreeSWITCH-like external mode; auth not enforced by default; silent-drop scans via IP blacklist')
        "#,
    };
    let _ = sqlx::query(seed).execute(pool).await;

    // ===== Auto-detect public IP + backfill (P1 enhancement) =====
    // Only UPDATE when the profile's external_sip_ip / external_rtp_ip fields are empty —
    // do not overwrite manually configured values; on detection failure, silently skip (pure optional enhancement).
    match detect_public_ip().await {
        Some(pub_ip) => {
            info!(ip = %pub_ip, "🌐 Detected public IP — backfilling sip_profiles.external_sip_ip/external_rtp_ip");
            let upd_sql = match backend {
                "postgres" =>
                    "UPDATE sip_profiles \
                     SET external_sip_ip = CASE WHEN external_sip_ip = '' THEN $1 ELSE external_sip_ip END, \
                         external_rtp_ip  = CASE WHEN external_rtp_ip  = '' THEN $1 ELSE external_rtp_ip  END",
                "mysql" =>
                    "UPDATE sip_profiles \
                     SET external_sip_ip = IF(external_sip_ip = '', ?, external_sip_ip), \
                         external_rtp_ip  = IF(external_rtp_ip  = '', ?, external_rtp_ip)",
                _ =>
                    "UPDATE sip_profiles \
                     SET external_sip_ip = CASE WHEN external_sip_ip = '' THEN $1 ELSE external_sip_ip END, \
                         external_rtp_ip  = CASE WHEN external_rtp_ip  = '' THEN $1 ELSE external_rtp_ip  END",
            };
            match sqlx::query(upd_sql).bind(&pub_ip).execute(pool).await {
                Ok(r) => {
                    if r.rows_affected() > 0 {
                        info!(rows = r.rows_affected(), pub_ip = %pub_ip,
                              "✅ sip_profiles external_sip_ip/external_rtp_ip auto-set successfully")
                    } else {
                        info!("All sip_profiles already have external_ip configured — skipping auto-detect backfill");
                    }
                }
                Err(e) => warn!(error = %e, "sip_profiles external_ip auto-update failed (non-fatal)"),
            }
        }
        None => {
            warn!("⚠️ No public IP detected — sip_profiles.external_sip_ip/external_rtp_ip remain empty; \
                  for public deployments, fill them manually or set NSBC_PUBLIC_IP env");
        }
    }

    // Default extensions seed: only seed when extensions table is EMPTY
    // (prevents re-seeding after DELETE). Seed small office range 1000-1019 (20 extensions).
    let ext_count: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM extensions")
        .fetch_one(pool).await.unwrap_or(0);
    if ext_count > 0 {
        info!("extensions table already has {ext_count} rows — skipping default seed");
    } else {
        info!("extensions table is empty — seeding range 1000-1019 (20 extensions)");
    }
    let default_realm = "nsbc.local";
    let default_pass  = "876876";
    let seed_range: Vec<u32> = if ext_count == 0 { (1000..1020).collect() } else { Vec::new() };
    for n in seed_range {
        let ext = format!("{n}");
        let clip = format!("{n}");
        let password = default_pass;
        let ha1  = ha1_of(&ext, default_realm, default_pass);
        let ha1b = ha1.clone();
        let sql = match backend {
            "postgres" =>
                "INSERT INTO extensions (tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, description) \
                 VALUES (1, $1, $2, $3, $4, $5, 1, $6, $7) \
                 ON CONFLICT (tenant_id, extension, realm) DO NOTHING",
            "mysql" =>
                "INSERT IGNORE INTO extensions (tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, description) \
                 VALUES (1, ?, ?, ?, ?, ?, 1, ?, ?)",
            _ =>
                "INSERT OR IGNORE INTO extensions (tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, description) \
                 VALUES (1, $1, $2, $3, $4, $5, 1, $6, $7)",
        };
        let _ = sqlx::query(sql)
            .bind(&ext).bind(default_realm).bind(password)
            .bind(&ha1).bind(&ha1b)
            .bind(&clip).bind(format!("Default ext {ext}"))
            .execute(pool).await;
    }

    // Default dialplan_rules seed: Internal extension-to-extension calls + default outbound placeholder rule
    // Idempotent (ON CONFLICT DO NOTHING / INSERT OR IGNORE)
    //
    // Rule design:
    // 1. Internal extension-to-extension (prio=10, highest priority)
    //    layer=ext, match=^\d{4}$  -> directly route to extension ${1}
    //    matches 4-digit extensions (1000-9999)
    //    ⚠️ External profile does not accept REGISTER (silent drop), so no separate ext-layer rule needed.
    // 2. Default outbound placeholder (prio=99)
    //    layer=out, match=^\d{5,}$      -> send to default gateway (configure gateway later to enable)
    //
    // run_migrations already knows the backend (postgresql/mysql/sqlite), match directly
    let rules: &[(&str, &str, &str, i64, i64, &str, &str, i64, &str)] = &[
        // name, layer, match_expr, prio, strip, target, action_json, enabled, description
        ("Internal extension-to-extension",  "ext",  "^\\d{4}$",      10, 0, "${1}", "{}", 1, "Internal profile: 1000-9999 (4-digit) extensions call each other directly"),
        ("Default outbound placeholder",     "out",  "^\\d{5,}$",     99, 0, "gateway:default", "{}", 0, "Match 5+ digit called numbers; disabled by default, enable after gateway is configured"),
    ];
    for (name, layer, mx, prio, strip, target, action, en, desc) in rules {
        let sql = match backend {
            "postgres" =>
                "INSERT INTO dialplan_rules \
                 (tenant_id, name, layer, match_expr, caller_match, prio, strip, target, action_json, enabled, description) \
                 VALUES (1, $1, $2, $3, '', $4, $5, $6, $7, $8, $9) \
                 ON CONFLICT (tenant_id, name) DO NOTHING",
            "mysql" =>
                "INSERT IGNORE INTO dialplan_rules \
                 (tenant_id, name, layer, match_expr, caller_match, prio, strip, target, action_json, enabled, description) \
                 VALUES (1, ?, ?, ?, '', ?, ?, ?, ?, ?, ?)",
            _ =>
                "INSERT OR IGNORE INTO dialplan_rules \
                 (tenant_id, name, layer, match_expr, caller_match, prio, strip, target, action_json, enabled, description) \
                 VALUES (1, $1, $2, $3, '', $4, $5, $6, $7, $8, $9)",
        };
        let _ = sqlx::query(sql)
            .bind(*name).bind(*layer).bind(*mx)
            .bind(prio).bind(strip).bind(*target)
            .bind(*action).bind(en).bind(*desc)
            .execute(pool).await;
    }

    // ================ web_users (Web admin login users) ================
    // Web admin backend login account table: username + role(L0/L1/L2) + argon2id PHC.
    // Completely independent from extensions (SIP extensions): extensions store SIP Digest ha1,
    // web_users store Web admin login argon2id password hashes.
    // Account source priority: DB web_users table -> if empty, fallback to AuthSvc in-memory AccountStore.
    let wu_ddl = match backend {
        /* ★ P1-32: web_users 表加 tenant_id（三后端） */
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS web_users (
                id               INTEGER PRIMARY KEY AUTOINCREMENT,
                username         TEXT    NOT NULL UNIQUE,
                role             TEXT    NOT NULL DEFAULT 'L2',
                password_phc     TEXT    NOT NULL DEFAULT '',
                enabled          INTEGER NOT NULL DEFAULT 1,
                description      TEXT    NOT NULL DEFAULT '',
                tenant_id        INTEGER,
                created_at       TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at       TEXT    NOT NULL DEFAULT (datetime('now'))
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS web_users (
                id               BIGSERIAL PRIMARY KEY,
                username         VARCHAR(64)  NOT NULL UNIQUE,
                role             VARCHAR(4)   NOT NULL DEFAULT 'L2',
                password_phc     TEXT         NOT NULL DEFAULT '',
                enabled          INTEGER      NOT NULL DEFAULT 1,
                description      VARCHAR(256) NOT NULL DEFAULT '',
                tenant_id        BIGINT,
                created_at       TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at       TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS web_users (
                id               BIGINT AUTO_INCREMENT PRIMARY KEY,
                username         VARCHAR(64)  NOT NULL UNIQUE,
                role             VARCHAR(4)   NOT NULL DEFAULT 'L2',
                password_phc     TEXT         NOT NULL DEFAULT '',
                enabled          TINYINT(1)   NOT NULL DEFAULT 1,
                description      VARCHAR(256) NOT NULL DEFAULT '',
                tenant_id        BIGINT,
                created_at       TEXT         NOT NULL DEFAULT (CAST(CURRENT_TIMESTAMP(3) AS CHAR)),
                updated_at       TEXT         NOT NULL DEFAULT (CAST(CURRENT_TIMESTAMP(3) AS CHAR))
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(wu_ddl).execute(pool).await?;

    /* ★ P1-32: 老库 migration — CREATE TABLE IF NOT EXISTS 不做 ALTER；
     * 对已存在的表补 tenant_id 列；SQLite 不支持 ADD COLUMN IF NOT EXISTS，
     * 用 try/catch 容忍 "duplicate column" 错误。 */
    let mig_sql = match backend {
        "postgres" => "ALTER TABLE web_users ADD COLUMN IF NOT EXISTS tenant_id BIGINT",
        "mysql"    => "ALTER TABLE web_users ADD COLUMN IF NOT EXISTS tenant_id BIGINT",
        _          => "ALTER TABLE web_users ADD COLUMN tenant_id INTEGER", // SQLite
    };
    let _ = sqlx::query(mig_sql).execute(pool).await;

    // ================ security_blacklist (static security fence: NIP 3-layer + deny/allow dual mode) ================
    // rule_type: 'ip_cidr' | 'ua' | 'called_prefix' | 'caller_prefix'
    // kind:      'deny' (drop on match) | 'allow' (pass on match; once allow is configured, unmatched items are dropped)
    // Web security center manages -> spawn_push -> C security.blacklist.reload <json> full table replace.
    let bl_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS security_blacklist (
                id          INTEGER PRIMARY KEY AUTOINCREMENT,
                kind        TEXT    NOT NULL DEFAULT 'deny',
                rule_type   TEXT    NOT NULL,
                value       TEXT    NOT NULL,
                comment     TEXT    NOT NULL DEFAULT '',
                enabled     INTEGER NOT NULL DEFAULT 1,
                created_at  TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at  TEXT    NOT NULL DEFAULT (datetime('now')),
                UNIQUE(kind, rule_type, value)
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS security_blacklist (
                id          BIGSERIAL PRIMARY KEY,
                kind        VARCHAR(16)  NOT NULL DEFAULT 'deny',
                rule_type   VARCHAR(16)  NOT NULL,
                value       VARCHAR(128) NOT NULL,
                comment     VARCHAR(64)  NOT NULL DEFAULT '',
                enabled     INTEGER      NOT NULL DEFAULT 1,
                created_at  TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at  TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                UNIQUE(kind, rule_type, value)
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS security_blacklist (
                id          BIGINT AUTO_INCREMENT PRIMARY KEY,
                kind        VARCHAR(16)  NOT NULL DEFAULT 'deny',
                rule_type   VARCHAR(16)  NOT NULL,
                value       VARCHAR(128) NOT NULL,
                comment     VARCHAR(64)  NOT NULL DEFAULT '',
                enabled     TINYINT(1)   NOT NULL DEFAULT 1,
                created_at  DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at  DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_bl_kind_type_value (kind, rule_type, value)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(bl_ddl).execute(pool).await?;

    // --- security_blacklist schema upgrade (backfill kind column when missing in old tables) ---
    match backend {
        "sqlite" => {
            // SQLite: query PRAGMA -> if no kind column, ADD COLUMN
            let has_kind: String = sqlx::query_scalar(
                "SELECT COUNT(*) FROM pragma_table_info('security_blacklist') WHERE name='kind'"
            ).fetch_one(pool).await.unwrap_or_default();
            if has_kind == "0" {
                sqlx::query(
                    "ALTER TABLE security_blacklist ADD COLUMN kind TEXT NOT NULL DEFAULT 'deny'"
                ).execute(pool).await?;
            }
            // Old UNIQUE(rule_type, value) constraint cannot be directly changed to UNIQUE(kind, rule_type, value),
            // SQLite 3.35+ supports ALTER TABLE ... RENAME + CREATE TABLE, but for simplicity:
            // runtime conflict checking (kind='deny', rule_type='ip_cidr', value='X' coexisting with kind='allow' same value is allowed)
        }
        "postgres" => {
            sqlx::query(
                "ALTER TABLE security_blacklist ADD COLUMN IF NOT EXISTS kind VARCHAR(16) NOT NULL DEFAULT 'deny'"
            ).execute(pool).await?;
            sqlx::query(
                "ALTER TABLE security_blacklist ALTER COLUMN rule_type TYPE VARCHAR(16)"
            ).execute(pool).await.ok();  // widen column width; ignore if already wider
            sqlx::query(
                "ALTER TABLE security_blacklist DROP CONSTRAINT IF EXISTS security_blacklist_rule_type_value_key"
            ).execute(pool).await.ok();
            sqlx::query(
                "ALTER TABLE security_blacklist DROP CONSTRAINT IF EXISTS security_blacklist_rule_type_value_unique"
            ).execute(pool).await.ok();
            sqlx::query(
                "ALTER TABLE security_blacklist ADD CONSTRAINT security_blacklist_kind_rule_type_value_key \
                 UNIQUE (kind, rule_type, value)"
            ).execute(pool).await.ok();
        }
        _ => {
            // MySQL: 不支持 ADD COLUMN IF NOT EXISTS，故依赖 ensure_column 的 information_schema 探测（此处列已存在时会被忽略）
            sqlx::query(
                "ALTER TABLE security_blacklist ADD COLUMN kind VARCHAR(16) NOT NULL DEFAULT 'deny'"
            ).execute(pool).await.ok();
            sqlx::query(
                "ALTER TABLE security_blacklist MODIFY COLUMN rule_type VARCHAR(16) NOT NULL"
            ).execute(pool).await.ok();
            sqlx::query(
                "ALTER TABLE security_blacklist DROP INDEX uq_bl_type_value"
            ).execute(pool).await.ok();
            sqlx::query(
                "ALTER TABLE security_blacklist ADD UNIQUE KEY uq_bl_kind_type_value (kind, rule_type, value)"
            ).execute(pool).await.ok();
        }
    }

    // --- security_blacklist built-in UA deny seeds (idempotent) ---
    // SIP scanners / fake PBX / brute-force tools — block on sight.
    // Matches C core g_nip_default_ua_deny[] in src/mod/security/security.c.
    {
        let builtin_ua: &[&str] = &[
            // Core SIP scanners
            "friendly-scanner", "sipvicious", "sipsak", "sip-scan",
            "siparmyknife", "sipcli", "sipv", "sip-user-agent",
            "simpleSIP", "CSipSimple", "SIPUserAgent",
            // Forged PBX devices
            "Cisco-SIPGateway", "Cisco-CUCM", "fpbx",
            "PolycomSoundPointIP", "PolycomVVX", "tandberg",
            "mitel", "communitgatepro", "zxmvc8900", "zte",
            "avaya", "agfeo", "telovoxpbx", "abto",
            "linksys", "kamailio", "sippy", "mera",
            "webitel", "technicolor", "sphairon",
            "smartswitch", "astpp", "devolo",
            // Brute-force tools
            "voxalot", "pplsip", "3cxphonesystem", "mizuphone",
            "ozeki", "iwar", "sundayddr", "independant", "skipper",
            "rv", "hello", "voip", "test agent",
            "vaxsipuseragent", "vaxisipuseragent", "tramb2017",
            // Known malicious signatures
            "&", "zxcvfdf11", "fgfd", "97",
            "ipbx-2.11.0", "VOS2009 V2.1.1.5", "NWS_SIP_v1.00",
            "cisco", "pjsip", "gulp", "sivus",
            "nxnxbxa", "mic", "tmd", "badua",
        ];
        let comment = "nip-default";
        let enabled: i32 = 1;
        let kind = "deny";
        let rule_type = "ua";
        let mut tx = pool.begin().await?;
        for ua in builtin_ua {
            let ua_owned = ua.to_string();
            let affected = match backend {
                "sqlite" => {
                    sqlx::query(
                        "INSERT OR IGNORE INTO security_blacklist \
                         (kind, rule_type, value, comment, enabled) \
                         VALUES ($1, $2, $3, $4, $5)"
                    )
                    .bind(kind).bind(rule_type).bind(&ua_owned).bind(comment).bind(enabled)
                    .execute(&mut *tx).await?
                    .rows_affected()
                }
                "postgres" => {
                    sqlx::query(
                        "INSERT INTO security_blacklist \
                         (kind, rule_type, value, comment, enabled) \
                         VALUES ($1, $2, $3, $4, $5) \
                         ON CONFLICT (kind, rule_type, value) DO NOTHING"
                    )
                    .bind(kind).bind(rule_type).bind(&ua_owned).bind(comment).bind(enabled)
                    .execute(&mut *tx).await?
                    .rows_affected()
                }
                _ => { // MySQL
                    sqlx::query(
                        "INSERT IGNORE INTO security_blacklist \
                         (kind, rule_type, value, comment, enabled) \
                         VALUES (?, ?, ?, ?, ?)"
                    )
                    .bind(kind).bind(rule_type).bind(&ua_owned).bind(comment).bind(enabled)
                    .execute(&mut *tx).await?
                    .rows_affected()
                }
            };
            let _ = affected;
        }
        tx.commit().await?;
        tracing::info!("db: security_blacklist built-in UA deny seeds ensured ({})", builtin_ua.len());
    }

    // security_config (single row: fence mode + fail2ban 5-dimension configuration)
    // fence_mode: 1=security (full fence, default) / 0=performance (all off)
    // method_blocked: bitmap (1<<(method-1)), uint32
    // auto_ban=1/0, authfail_threshold=1-1000, authfail_window_s=1-86400,
    // ban_duration_s=1-604800(7d), ratelimit_regs=1-1000, ratelimit_window_s=1-3600,
    // ratelimit_invites=0-1000, ratelimit_invites_active=0-1000 (INVITE 速率限制, 可选)
    let sc_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS security_config (
                id                    INTEGER PRIMARY KEY CHECK (id = 1),
                fence_mode            INTEGER NOT NULL DEFAULT 1,
                method_blocked        INTEGER NOT NULL DEFAULT 0,
                auto_ban              INTEGER NOT NULL DEFAULT 1,
                authfail_threshold    INTEGER NOT NULL DEFAULT 5,
                authfail_window_s     INTEGER NOT NULL DEFAULT 60,
                ban_duration_s        INTEGER NOT NULL DEFAULT 3600,
                ratelimit_regs        INTEGER NOT NULL DEFAULT 20,
                ratelimit_window_s    INTEGER NOT NULL DEFAULT 60,
                ratelimit_invites     INTEGER NOT NULL DEFAULT 0,
                ratelimit_invites_active INTEGER NOT NULL DEFAULT 0
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS security_config (
                id                    INTEGER PRIMARY KEY CHECK (id = 1),
                fence_mode            INTEGER NOT NULL DEFAULT 1,
                method_blocked        INTEGER NOT NULL DEFAULT 0,
                auto_ban              INTEGER NOT NULL DEFAULT 1,
                authfail_threshold    INTEGER NOT NULL DEFAULT 5,
                authfail_window_s     INTEGER NOT NULL DEFAULT 60,
                ban_duration_s        INTEGER NOT NULL DEFAULT 3600,
                ratelimit_regs        INTEGER NOT NULL DEFAULT 20,
                ratelimit_window_s    INTEGER NOT NULL DEFAULT 60,
                ratelimit_invites     INTEGER NOT NULL DEFAULT 0,
                ratelimit_invites_active INTEGER NOT NULL DEFAULT 0
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS security_config (
                id                    TINYINT PRIMARY KEY,
                fence_mode            TINYINT(1) NOT NULL DEFAULT 1,
                method_blocked        INT UNSIGNED NOT NULL DEFAULT 0,
                auto_ban              TINYINT(1) NOT NULL DEFAULT 1,
                authfail_threshold    INT NOT NULL DEFAULT 5,
                authfail_window_s     INT NOT NULL DEFAULT 60,
                ban_duration_s        INT NOT NULL DEFAULT 3600,
                ratelimit_regs        INT NOT NULL DEFAULT 20,
                ratelimit_window_s    INT NOT NULL DEFAULT 60,
                ratelimit_invites     INT NOT NULL DEFAULT 0,
                ratelimit_invites_active INT NOT NULL DEFAULT 0
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(sc_ddl).execute(pool).await?;

    // --- security_config incremental ALTER TABLE migration ---
    // Old tables: only fence_mode + method_blocked columns. New fail2ban 6 dimensions added.
    // SQLite: ALTER TABLE does not support IF NOT EXISTS; try and ignore duplicate column errors
    // Postgres: 9.6+ supports ADD COLUMN IF NOT EXISTS
    // MySQL: 不支持 IF NOT EXISTS，走 ensure_column 的 information_schema 探测
    for (name, col_def) in [
        ("auto_ban",           "INTEGER NOT NULL DEFAULT 1"),
        ("authfail_threshold", "INTEGER NOT NULL DEFAULT 5"),
        ("authfail_window_s",  "INTEGER NOT NULL DEFAULT 60"),
        ("ban_duration_s",     "INTEGER NOT NULL DEFAULT 3600"),
        ("ratelimit_regs",     "INTEGER NOT NULL DEFAULT 20"),
        ("ratelimit_window_s", "INTEGER NOT NULL DEFAULT 60"),
        ("ratelimit_invites",        "INTEGER NOT NULL DEFAULT 0"),
        ("ratelimit_invites_active", "INTEGER NOT NULL DEFAULT 0"),
    ] {
        match backend {
            "sqlite" => {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE security_config ADD COLUMN {} {}", name, col_def
                )).execute(pool).await;
            }
            "postgres" => {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE security_config ADD COLUMN IF NOT EXISTS {} {}",
                    name, col_def
                )).execute(pool).await;
            }
            _ => {
                // MySQL: auto_ban uses TINYINT(1); others use INT
                let mysql_def = if name == "auto_ban" {
                    "TINYINT(1) NOT NULL DEFAULT 1".to_string()
                } else {
                    format!("INT NOT NULL DEFAULT {}",
                        match name {
                            "authfail_threshold" => "5",
                            "authfail_window_s"  => "60",
                            "ban_duration_s"     => "3600",
                            "ratelimit_regs"     => "20",
                            "ratelimit_window_s" => "60",
                            "ratelimit_invites"  => "0",
                            "ratelimit_invites_active" => "0",
                            _                    => "0",
                        }
                    )
                };
                ensure_column(pool, backend, "security_config", name, "", "", &mysql_def).await;
            }
        }
    }

    // ====================================================================
    // REQ-EXT-API-001: ext_api_keys — 外部 API Key 鉴权
    // 和 Web UI 的 web_users（JWT + rbac）完全隔离
    // ====================================================================
    let ext_keys_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS ext_api_keys (
                id            INTEGER PRIMARY KEY AUTOINCREMENT,
                key_hash      TEXT    NOT NULL UNIQUE,
                label         TEXT    NOT NULL DEFAULT '',
                scope         TEXT    NOT NULL DEFAULT 'readwrite',
                created_at    TEXT    NOT NULL DEFAULT (datetime('now')),
                last_used_at  TEXT,
                revoked_at    TEXT
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS ext_api_keys (
                id            BIGSERIAL PRIMARY KEY,
                key_hash      VARCHAR(64) NOT NULL UNIQUE,
                label         VARCHAR(128) NOT NULL DEFAULT '',
                scope         VARCHAR(16)  NOT NULL DEFAULT 'readwrite',
                created_at    TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                last_used_at  TEXT,
                revoked_at    TEXT
            )",
        _ =>
            "CREATE TABLE IF NOT EXISTS ext_api_keys (
                id            BIGINT AUTO_INCREMENT PRIMARY KEY,
                key_hash      VARCHAR(64) NOT NULL UNIQUE,
                label         VARCHAR(128) NOT NULL DEFAULT '',
                scope         VARCHAR(16)  NOT NULL DEFAULT 'readwrite',
                created_at    DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP,
                last_used_at  DATETIME NULL,
                revoked_at    DATETIME NULL,
                UNIQUE KEY uq_key_hash (key_hash)
            )",
    };
    sqlx::query(ext_keys_ddl).execute(pool).await?;

    // ====================================================================
    // REQ-EXT-API-001: ext_webhooks — 外部事件回调注册
    // （dispatcher task 在 P1 实现，先建表 + CRUD）
    // ====================================================================
    let webhooks_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS ext_webhooks (
                id             INTEGER PRIMARY KEY AUTOINCREMENT,
                url            TEXT    NOT NULL,
                events_filter  TEXT    NOT NULL DEFAULT 'CALL_INCOMING,CALL_ANSWERED,CALL_END',
                active         INTEGER NOT NULL DEFAULT 1,
                last_ok_at     TEXT,
                fail_count     INTEGER NOT NULL DEFAULT 0,
                created_at     TEXT    NOT NULL DEFAULT (datetime('now'))
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS ext_webhooks (
                id             BIGSERIAL PRIMARY KEY,
                url            VARCHAR(512) NOT NULL,
                events_filter  VARCHAR(256) NOT NULL DEFAULT 'CALL_INCOMING,CALL_ANSWERED,CALL_END',
                active         INTEGER NOT NULL DEFAULT 1,
                last_ok_at     TEXT,
                fail_count     INTEGER NOT NULL DEFAULT 0,
                created_at     TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )",
        _ =>
            "CREATE TABLE IF NOT EXISTS ext_webhooks (
                id             BIGINT AUTO_INCREMENT PRIMARY KEY,
                url            VARCHAR(512) NOT NULL,
                events_filter  VARCHAR(256) NOT NULL DEFAULT 'CALL_INCOMING,CALL_ANSWERED,CALL_END',
                active         TINYINT(1)   NOT NULL DEFAULT 1,
                last_ok_at     DATETIME NULL,
                fail_count     INT          NOT NULL DEFAULT 0,
                created_at     DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP
            )",
    };
    sqlx::query(webhooks_ddl).execute(pool).await?;

    // 种子 key：如果 ext_api_keys 表为空，自动生成一个 admin scope 的 key
    // 原文只在生成时输出一次日志（key_hash 存 DB，原文永不落地）
    let count: (i64,) = sqlx::query_as("SELECT COUNT(*) FROM ext_api_keys")
        .fetch_one(pool)
        .await?;
    if count.0 == 0 {
        use ring::digest::{Context, SHA256};

        fn hex_encode(bytes: &[u8]) -> String {
            const HEX: &[u8; 16] = b"0123456789abcdef";
            let mut out = String::with_capacity(bytes.len() * 2);
            for b in bytes {
                out.push(HEX[(b >> 4) as usize] as char);
                out.push(HEX[(b & 0x0f) as usize] as char);
            }
            out
        }
        let mut random = [0u8; 32];
        getrandom::getrandom(&mut random).map_err(|error| {
            sqlx::Error::Protocol(format!("failed to generate external API seed key: {error}"))
        })?;
        let raw_key = format!("nsbc_live_{}", hex_encode(&random));
        let mut h = Context::new(&SHA256);
        h.update(raw_key.as_bytes());
        let hash_hex = hex_encode(h.finish().as_ref());
        sqlx::query(
            match backend {
                "sqlite" =>
                    "INSERT INTO ext_api_keys (key_hash, label, scope) VALUES (?, ?, ?)",
                "postgres" =>
                    "INSERT INTO ext_api_keys (key_hash, label, scope) VALUES ($1, $2, $3)",
                _ =>
                    "INSERT INTO ext_api_keys (key_hash, label, scope) VALUES (?, ?, ?)",
            },
        )
        .bind(&hash_hex)
        .bind("auto-generated admin key (change immediately)")
        .bind("admin")
        .execute(pool)
        .await?;
        tracing::warn!(
            "🔑 REQ-EXT-API-001: first-time ext_api_keys table created. Seed admin key: \
             {}  (STORE THIS NOW — shown ONLY ONCE, DB stores hash, not raw). \
             Rotate via nsbc-web API Key management page after first login.",
            raw_key,
        );
    }

    // ================================================================
    //  AI backend registry — 2026-11-19 NEW TABLE
    //  Stores per-AI-provider configuration. Dialplan rules reference
    //  ai_backends by name (e.g. target='local:ai:default'). The Go
    //  ai_agent_daemon reads this table via nsbc-web HTTP API so operators
    //  can change ASR/TTS/LLM endpoints + credentials without restarting.
    // ================================================================
    let ai_backend_ddl = match backend {
        "sqlite" =>
            "CREATE TABLE IF NOT EXISTS ai_backends (
                id               INTEGER PRIMARY KEY AUTOINCREMENT,
                name             TEXT    NOT NULL UNIQUE,
                description      TEXT,

                -- nsbc-web connection (ai_agent reads this to talk back)
                nsb_web_url      TEXT    NOT NULL DEFAULT 'https://127.0.0.1:443',
                nsb_web_token    TEXT,
                transport        TEXT    NOT NULL DEFAULT 'https',
                insecure         INTEGER NOT NULL DEFAULT 1,

                -- LLM
                llm_provider     TEXT    NOT NULL DEFAULT 'mock',
                llm_api_key      TEXT,
                llm_model        TEXT    DEFAULT 'gpt-4o-mini',
                llm_endpoint     TEXT,

                -- ASR
                asr_provider     TEXT    NOT NULL DEFAULT 'nway',
                asr_addr         TEXT    DEFAULT '127.0.0.1:8089',

                -- TTS
                tts_provider     TEXT    NOT NULL DEFAULT 'nway',
                tts_addr         TEXT    DEFAULT '127.0.0.1:8090',

                -- Agent behaviour
                transfer_dest    TEXT,
                barge_in         INTEGER NOT NULL DEFAULT 1,
                vad_threshold    TEXT    DEFAULT 'default',
                vad_mode         TEXT    NOT NULL DEFAULT 'external',
                record_dir       TEXT    DEFAULT 'records',

                enabled          INTEGER NOT NULL DEFAULT 1,
                updated_at       TEXT    NOT NULL DEFAULT (datetime('now'))
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS ai_backends (
                id               BIGSERIAL PRIMARY KEY,
                name             VARCHAR(64) NOT NULL UNIQUE,
                description      TEXT,

                nsb_web_url      VARCHAR(512) NOT NULL DEFAULT 'https://127.0.0.1:443',
                nsb_web_token    TEXT,
                transport        VARCHAR(16) NOT NULL DEFAULT 'https',
                insecure         INTEGER NOT NULL DEFAULT 1,

                llm_provider     VARCHAR(32) NOT NULL DEFAULT 'mock',
                llm_api_key      TEXT,
                llm_model        VARCHAR(128) DEFAULT 'gpt-4o-mini',
                llm_endpoint     VARCHAR(512),

                asr_provider     VARCHAR(32) NOT NULL DEFAULT 'nway',
                asr_addr         VARCHAR(128) DEFAULT '127.0.0.1:8089',

                tts_provider     VARCHAR(32) NOT NULL DEFAULT 'nway',
                tts_addr         VARCHAR(128) DEFAULT '127.0.0.1:8090',

                transfer_dest    VARCHAR(64),
                barge_in         INTEGER NOT NULL DEFAULT 1,
                vad_threshold    VARCHAR(16) DEFAULT 'default',
                vad_mode         VARCHAR(16) NOT NULL DEFAULT 'external',
                record_dir       VARCHAR(256) DEFAULT 'records',

                enabled          INTEGER NOT NULL DEFAULT 1,
                updated_at       TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z')
            )",
        _ =>  /* mysql */
            "CREATE TABLE IF NOT EXISTS ai_backends (
                id               BIGINT AUTO_INCREMENT PRIMARY KEY,
                name             VARCHAR(64) NOT NULL UNIQUE,
                description      TEXT,

                nsb_web_url      VARCHAR(512) NOT NULL DEFAULT 'https://127.0.0.1:443',
                nsb_web_token    TEXT,
                transport        VARCHAR(16) NOT NULL DEFAULT 'https',
                insecure         TINYINT(1)   NOT NULL DEFAULT 1,

                llm_provider     VARCHAR(32) NOT NULL DEFAULT 'mock',
                llm_api_key      TEXT,
                llm_model        VARCHAR(128) DEFAULT 'gpt-4o-mini',
                llm_endpoint     VARCHAR(512),

                asr_provider     VARCHAR(32) NOT NULL DEFAULT 'nway',
                asr_addr         VARCHAR(128) DEFAULT '127.0.0.1:8089',

                tts_provider     VARCHAR(32) NOT NULL DEFAULT 'nway',
                tts_addr         VARCHAR(128) DEFAULT '127.0.0.1:8090',

                transfer_dest    VARCHAR(64),
                barge_in         TINYINT(1)   NOT NULL DEFAULT 1,
                vad_threshold    VARCHAR(16) DEFAULT 'default',
                vad_mode         VARCHAR(16) NOT NULL DEFAULT 'external',
                record_dir       VARCHAR(256) DEFAULT 'records',

                enabled          TINYINT(1)   NOT NULL DEFAULT 1,
                updated_at       DATETIME NOT NULL DEFAULT CURRENT_TIMESTAMP
            )",
    };
    sqlx::query(ai_backend_ddl).execute(pool).await?;

    // 种子：ai_backends 为空时自动插入一条 name='default' 的默认配置
    // 这样 dialplan 规则 target='local:ai' 或 'local:ai:default' 立即可用
    let ai_count: (i64,) = sqlx::query_as("SELECT COUNT(*) FROM ai_backends")
        .fetch_one(pool).await.unwrap_or((0,));
    if ai_count.0 == 0 {
        let seed_sql = match backend {
            "postgres" =>
                "INSERT INTO ai_backends (name, description, llm_provider, transfer_dest) \
                 VALUES ('default', '默认 AI 后端 — 首次启动自动创建，可在 AI 配置页修改', 'mock', '1007') \
                 ON CONFLICT (name) DO NOTHING",
            _ =>
                "INSERT OR IGNORE INTO ai_backends (name, description, llm_provider, transfer_dest) \
                 VALUES ('default', '默认 AI 后端 — 首次启动自动创建，可在 AI 配置页修改', 'mock', '1007')",
        };
        let _ = sqlx::query(seed_sql).execute(pool).await;
        tracing::info!("🤖 ai_backends: seeded default backend (name='default', llm=mock, transfer=1007)");
    }

    // 种子：dialplan_rules 为空时自动插入 9999 → local:ai 默认入口
    // ★ prio 必须=0（全局最高优先级）——C 端 dp_execute 排序是 prio 升序，
    //   命中第一条就 return。若 9999 规则 prio 比通配 ^\d{4}$ 大，9999 永远被通配先抢。
    // ★ app_chain 必须是 [{"app":"ai","data":""}] — 空数组 ai_dialog 不执行。
    // 迁移 UPDATE 同时修已有 DB 的 prio 和 app_chain。
    let dp_fix = sqlx::query(
        "UPDATE dialplan_rules SET prio=0, app_chain='[{\"app\":\"ai\",\"data\":\"\"}]' \
         WHERE match_expr='^9999$' AND target='local:ai'"
    ).execute(pool).await;
    if let Ok(ur) = dp_fix {
        if ur.rows_affected() > 0 {
            tracing::info!("📞 dialplan_rules: fixed {} AI rule rows (prio→0, app_chain→ai)", ur.rows_affected());
        }
    }

    let dp_count: (i64,) = sqlx::query_as(
        "SELECT COUNT(*) FROM dialplan_rules WHERE match_expr='^9999$' AND target='local:ai'"
    ).fetch_one(pool).await.unwrap_or((0,));
    if dp_count.0 == 0 {
        let seed_dp = match backend {
            "postgres" =>
                "INSERT INTO dialplan_rules
                    (tenant_id, name, profile_name, match_expr, caller_match, prio, strip, target,
                     action_json, app_chain, enabled, description)
                 VALUES
                    (1, '默认 AI 入口 9999', 'internal', '^9999$', '', 0, 0, 'local:ai',
                     '{}', '[{\"app\":\"ai\",\"data\":\"\"}]', 1, '首次启动自动创建 — 分机拨 9999 进入 AI 对话（依赖 ai_backends 表 default 行）')
                 ON CONFLICT (tenant_id, name) DO NOTHING",
            _ =>
                "INSERT OR IGNORE INTO dialplan_rules
                    (tenant_id, name, profile_name, match_expr, caller_match, prio, strip, target,
                     action_json, app_chain, enabled, description)
                 VALUES
                    (1, '默认 AI 入口 9999', 'internal', '^9999$', '', 0, 0, 'local:ai',
                     '{}', '[{\"app\":\"ai\",\"data\":\"\"}]', 1, '首次启动自动创建 — 分机拨 9999 进入 AI 对话（依赖 ai_backends 表 default 行）')",
        };
        let _ = sqlx::query(seed_dp).execute(pool).await;
        tracing::info!("📞 dialplan_rules: seeded default AI entry (9999 → local:ai, app_chain=[ai], prio=0)");
    }

    Ok(())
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

/// CDR record (SELECT output structure).
#[derive(Clone, Debug, sqlx::FromRow, serde::Serialize)]
pub struct CdrRow {
    pub call_id: String,
    pub a_call_id: Option<String>,
    pub b_call_id: Option<String>,
    pub caller: Option<String>,
    pub callee: Option<String>,
    pub start_time: String,
    pub answer_time: Option<String>,
    pub end_time: Option<String>,
    pub duration_sec: Option<i64>,
    pub billsec: Option<i64>,
    pub cause_code: Option<i32>,
    pub cause_text: Option<String>,
    pub leg_a_final: Option<i32>,
    pub leg_b_final: Option<i32>,
    pub metadata: Option<String>,
    /* REQ-SEC-005: 从 metadata JSON 解析出的恶意标记 — 前端 Tab 分流（全部/正常/恶意） */
    pub is_malicious: u8,
    pub threat_reason: Option<String>,
    /* from_ip 从 metadata JSON 解析 — 前端 Source IP 列显示 + from_ip= 搜索 */
    pub from_ip: Option<String>,
}

/// Pagination parameters.
#[derive(Clone, Debug, Default)]
pub struct CdrQuery {
    pub caller: Option<String>,
    pub callee: Option<String>,
    /// Call-ID substring search (preserves the existing SQL LIKE behavior).
    pub call_id: Option<String>,
    /// 源 IP 搜索（从 metadata JSON 提取，在数据库侧执行子串匹配）
    pub from_ip: Option<String>,
    pub from: Option<String>,
    pub to: Option<String>,
    /// 通话时长范围（秒）— WHERE duration_sec >= min AND <= max
    pub duration_min: Option<i64>,
    pub duration_max: Option<i64>,
    pub limit: u32,
    pub offset: u32,
    /* REQ-SEC-005: disposition + is_malicious filters (front-end tabs). */
    pub disposition: Option<String>,
    pub is_malicious: Option<u8>,  /* Some(0)=正常, Some(1)=恶意, None=全部 */
    /// 排序：默认 start_time DESC；可选 ("duration"|"answer_time") ("asc"|"desc")
    pub sort_by: Option<String>,
    pub sort_dir: Option<String>,
    /* ★ P1-32: None=不过滤（L0 平台管理员跨租户）；Some(id)=租户内账号必须匹配。
     * 兼容阶段：CDR 表暂没有独立 tenant_id 列，先从 metadata JSON 提取匹配。 */
    pub tenant_id: Option<i64>,
}

impl CdrQuery {
    pub fn normalized(self) -> Self {
        Self {
            limit: self.limit.clamp(1, 500),
            offset: self.offset.max(0),
            ..self
        }
    }
}

/// Execute CDR query (dynamic WHERE clause, parameterized to avoid injection).
pub async fn query_cdrs(
    pool: &Pool<Any>,
    q: &CdrQuery,
    backend: &str,
) -> Result<(Vec<CdrRow>, i64), sqlx::Error> {
    let q = q.clone().normalized();

    // Build WHERE clause dynamically with `?` placeholders; the final SQL is passed
    // through fix_ph() below so PostgreSQL receives `$N` while MySQL/SQLite keep `?`.
    // (sqlx::Any does NOT rewrite placeholders by itself.)
    // Mixing '$N' and manually replaced LIMIT/OFFSET placeholders breaks Any's
    // per-backend mapping — on SQLite this can silently drop the LIMIT clause.
    let mut where_clauses: Vec<String> = Vec::new();
    let mut binds: Vec<String> = Vec::new();

    /* ★ P1-32: 租户过滤强制在最前面（L0=None 不过滤）。
     * 兼容阶段：CDR 表暂没有独立 tenant_id 列，从 metadata JSON 提取；
     * 后续加列后改 `tenant_id = ?` 即可。
     * from_ip / is_malicious 已有三后端 JSON 表达式模板，复用同模式。 */
    if let Some(tid) = q.tenant_id {
        let predicate = match backend {
            "mysql" => "JSON_EXTRACT(metadata, '$.tenant_id') = ?",
            "postgres" => "metadata ->> 'tenant_id' = ?",
            _ => "json_extract(metadata, '$.tenant_id') = ?",
        };
        where_clauses.push(predicate.to_string());
        binds.push(tid.to_string());
    }

    if let Some(c) = &q.caller {
        where_clauses.push("caller LIKE ?".to_string());
        binds.push(format!("%{}%", c));
    }
    if let Some(c) = &q.callee {
        where_clauses.push("callee LIKE ?".to_string());
        binds.push(format!("%{}%", c));
    }
    if let Some(cid) = &q.call_id {
        where_clauses.push("call_id LIKE ?".to_string());
        binds.push(format!("%{}%", cid));
    }
    if let Some(f) = &q.from {
        where_clauses.push("start_time >= ?".to_string());
        binds.push(f.clone());
    }
    if let Some(t) = &q.to {
        where_clauses.push("start_time <= ?".to_string());
        binds.push(t.clone());
    }
    /* REQ-SEC-005: disposition filter — cause_text 列就是 "answered"/"failed"/"busy" */
    if let Some(d) = &q.disposition {
        where_clauses.push("cause_text = ?".to_string());
        binds.push(d.clone());
    }
    if let Some(want) = q.is_malicious {
        let predicate = match backend {
            "mysql" => {
                "CASE WHEN JSON_TYPE(JSON_EXTRACT(metadata, '$.is_malicious')) = 'INTEGER' \
                 THEN CAST(JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.is_malicious')) AS SIGNED) \
                 ELSE 0 END"
            }
            "postgres" => {
                if want == 1 {
                    "COALESCE(metadata ~ '\"is_malicious\"[[:space:]]*:[[:space:]]*1([[:space:],}]|$)', FALSE)"
                } else if want == 0 {
                    "NOT COALESCE(metadata ~ '\"is_malicious\"[[:space:]]*:[[:space:]]*1([[:space:],}]|$)', FALSE)"
                } else {
                    "FALSE"
                }
            }
            _ => {
                "CASE WHEN json_valid(metadata) THEN \
                   CASE WHEN json_type(metadata, '$.is_malicious') = 'integer' \
                     THEN CAST(json_extract(metadata, '$.is_malicious') AS INTEGER) \
                     ELSE 0 END \
                 ELSE 0 END"
            }
        };
        if backend == "postgres" {
            where_clauses.push(predicate.to_string());
        } else {
            where_clauses.push(format!("{predicate} = {}", want));
        }
    }
    if let Some(ip) = &q.from_ip {
        let expression = match backend {
            "mysql" => {
                "CASE WHEN JSON_TYPE(JSON_EXTRACT(metadata, '$.from_ip')) = 'STRING' \
                 THEN JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.from_ip')) ELSE '' END"
            }
            "postgres" => {
                "COALESCE(substring(metadata from '\"from_ip\"[[:space:]]*:[[:space:]]*\"([^\"]*)\"'), '')"
            }
            _ => {
                "CASE WHEN json_valid(metadata) THEN \
                   CASE WHEN json_type(metadata, '$.from_ip') = 'text' \
                     THEN json_extract(metadata, '$.from_ip') ELSE '' END \
                 ELSE '' END"
            }
        };
        let predicate = match backend {
            "mysql" => format!("LOCATE(LOWER(?), LOWER({expression})) > 0"),
            "postgres" => format!("strpos(LOWER({expression}), LOWER(?)) > 0"),
            _ => format!("instr(LOWER({expression}), LOWER(?)) > 0"),
        };
        where_clauses.push(predicate);
        binds.push(ip.clone());
    }

    // 数值过滤放在最后，绑定为 i64（String 绑定 INTEGER 列在 PostgreSQL 上直接 500）。
    // 具体值在 count/rows 查询处按同一顺序绑定，这里只负责拼 WHERE。
    if q.duration_min.is_some() {
        where_clauses.push("duration_sec >= ?".to_string());
    }
    if q.duration_max.is_some() {
        where_clauses.push("duration_sec <= ?".to_string());
    }

    let where_sql = if where_clauses.is_empty() {
        String::new()
    } else {
        "WHERE ".to_string() + &where_clauses.join(" AND ")
    };

    let binds_strs: Vec<&str> = binds.iter().map(|s| s.as_str()).collect();

    // Count and pagination use the same backend-aware metadata predicates.
    let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM cdr {where_sql}"), backend);
    let mut count_q = sqlx::query_scalar::<_, i64>(&count_sql);
    for b in &binds_strs { count_q = count_q.bind(b); }
    if let Some(min) = q.duration_min { count_q = count_q.bind(min); }
    if let Some(max) = q.duration_max { count_q = count_q.bind(max); }
    let total: i64 = count_q.fetch_one(pool).await?;

    /* ---- 动态 ORDER BY（sort_by + sort_dir）----
     * 安全：白名单列名（只允许 start_time/duration_sec/answer_time/caller/callee），
     * 直接拼进 SQL（不是用户输入 bind），所以必须硬编码白名单。 */
    let sort_col = match q.sort_by.as_deref() {
        Some("duration") | Some("duration_sec") => "duration_sec",
        Some("answer") | Some("answer_time") => "answer_time",
        Some("caller") => "caller",
        Some("callee") => "callee",
        _ => "start_time",  /* 默认 */
    };
    let sort_dir = match q.sort_dir.as_deref() {
        Some("asc") => "ASC",
        _ => "DESC",  /* 默认 */
    };
    let order_by = format!("ORDER BY {sort_col} {sort_dir}, start_time DESC");

    let rows_sql = fix_ph(&format!(
        "SELECT call_id, a_call_id, b_call_id, caller, callee, \
                start_time, answer_time, end_time, duration_sec, billsec, \
                cause_code, cause_text, leg_a_final, leg_b_final, metadata \
         FROM cdr {where_sql} {order_by} LIMIT ? OFFSET ?"
    ), backend);

    let rows_raw: Vec<CdrRowRaw> = {
        let mut rows_q = sqlx::query_as::<_, CdrRowRaw>(&rows_sql);
        for b in &binds_strs { rows_q = rows_q.bind(b); }
        if let Some(min) = q.duration_min { rows_q = rows_q.bind(min); }
        if let Some(max) = q.duration_max { rows_q = rows_q.bind(max); }
        rows_q = rows_q.bind(q.limit as i64).bind(q.offset as i64);
        rows_q.fetch_all(pool).await?
    };

    let rows: Vec<CdrRow> = rows_raw.into_iter()
        .map(|raw| {
            let (is_mal, threat_reason, from_ip) = parse_meta(&raw.metadata);
            CdrRow {
                call_id: raw.call_id,
                a_call_id: raw.a_call_id,
                b_call_id: raw.b_call_id,
                caller: raw.caller,
                callee: raw.callee,
                start_time: raw.start_time,
                answer_time: raw.answer_time,
                end_time: raw.end_time,
                duration_sec: raw.duration_sec,
                billsec: raw.billsec,
                cause_code: raw.cause_code,
                cause_text: raw.cause_text,
                leg_a_final: raw.leg_a_final,
                leg_b_final: raw.leg_b_final,
                metadata: raw.metadata,
                is_malicious: is_mal,
                threat_reason,
                from_ip,
            }
        })
        .collect();

    Ok((rows, total))
}

/// CDR 原始行（不带 is_malicious/threat_reason — 从 metadata JSON 解析）
#[derive(Clone, Debug, sqlx::FromRow)]
struct CdrRowRaw {
    call_id: String,
    a_call_id: Option<String>,
    b_call_id: Option<String>,
    caller: Option<String>,
    callee: Option<String>,
    start_time: String,
    answer_time: Option<String>,
    end_time: Option<String>,
    duration_sec: Option<i64>,
    billsec: Option<i64>,
    cause_code: Option<i32>,
    cause_text: Option<String>,
    leg_a_final: Option<i32>,
    leg_b_final: Option<i32>,
    metadata: Option<String>,
}

/// 从 metadata JSON 解析 is_malicious (u8) + threat_reason + from_ip。
/// metadata 格式固定由 insert_cdr 的 meta_obj 生成：
///   {"tenant":..., "is_malicious":0|1, "threat_reason":"ban"|"blacklist"|null, "from_ip":"1.2.3.4", ...}
/// 解析失败（JSON 损坏 / key 不存在 / 旧数据）→ 默认 is_malicious=0, 其余 None。
fn parse_meta(meta: &Option<String>) -> (u8, Option<String>, Option<String>) {
    let Some(s) = meta else { return (0, None, None); };
    let Ok(v) = serde_json::from_str::<serde_json::Value>(s) else { return (0, None, None); };
    let is_mal = v.get("is_malicious").and_then(|x| x.as_u64()).unwrap_or(0) as u8;
    let threat = v.get("threat_reason").and_then(|x| x.as_str())
        .filter(|s| !s.is_empty())
        .map(|s| s.to_string());
    let from_ip = v.get("from_ip").and_then(|x| x.as_str())
        .filter(|s| !s.is_empty())
        .map(|s| s.to_string());
    (is_mal, threat, from_ip)
}

// ---------- recordings query (REQ-REC-004 Web REST) ----------

/// Single recording row: extract records with metadata containing rec_path from cdr table.
#[derive(Debug, Clone, serde::Serialize)]
pub struct RecordingRow {
    pub call_id:      String,
    pub tenant:       Option<String>,
    pub caller:       String,
    pub callee:       String,
    pub start_time:   Option<String>,
    pub end_time:     Option<String>,
    pub duration_sec: Option<i64>,
    pub rec_path:     String,
    pub cause_code:   Option<i64>,
    pub cause_text:   Option<String>,
}

#[derive(Clone)]
pub struct RecordingQuery {
    pub caller: Option<String>,
    pub callee: Option<String>,
    pub from:   Option<String>,
    pub to:     Option<String>,
    pub limit:  Option<u32>,
    pub offset: Option<u32>,
    /* ★ P1-32: 同 CdrQuery，None=不过滤（L0），Some(id)=租户匹配 */
    pub tenant_id: Option<i64>,
}

impl Default for RecordingQuery {
    fn default() -> Self {
        Self { caller: None, callee: None, from: None, to: None,
               limit: Some(50), offset: Some(0), tenant_id: None }
    }
}

pub async fn query_recordings(
    pool: &Pool<Any>,
    q: &RecordingQuery,
    backend: &str,
) -> Result<(Vec<RecordingRow>, i64), sqlx::Error> {
    let limit  = q.limit.unwrap_or(50).clamp(1, 500) as i64;
    let offset = q.offset.unwrap_or(0).max(0) as i64;

    // Cross-backend metadata->rec_path extraction:
    //   PG      metadata ->> 'rec_path'  (jsonb text operator)
    //   MySQL   JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.rec_path'))
    //   SQLite  json_extract(metadata, '$.rec_path')
    let (rec_path_sql, has_rec_sql): (&str, &str) = match backend {
        "postgres" => (
            "metadata ->> 'rec_path'",
            "metadata ->> 'rec_path' IS NOT NULL AND metadata ->> 'rec_path' != ''",
        ),
        "mysql" => (
            "JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.rec_path'))",
            "JSON_EXTRACT(metadata, '$.rec_path') IS NOT NULL",
        ),
        _ => (
            "json_extract(metadata, '$.rec_path')",
            "json_extract(metadata, '$.rec_path') IS NOT NULL",
        ),
    };

    // Dynamic WHERE clause (has_rec_sql is a fixed condition; caller/callee/from/to are optional conditions)
    let mut where_clauses: Vec<String> = vec![has_rec_sql.to_string()];
    let mut binds: Vec<String> = Vec::new();
    let mut idx: u32 = 0;

    let add = |cond: &str, val: String, where_clauses: &mut Vec<String>,
                   binds: &mut Vec<String>, idx: &mut u32| {
        *idx += 1;
        where_clauses.push(format!("{cond} ${idx}"));
        binds.push(val);
    };

    /* ★ P1-32: 租户过滤（同 CDR，metadata JSON 回退） */
    if let Some(tid) = q.tenant_id {
        let predicate = match backend {
            "mysql" => "JSON_EXTRACT(metadata, '$.tenant_id')",
            "postgres" => "metadata ->> 'tenant_id'",
            _ => "json_extract(metadata, '$.tenant_id')",
        };
        add(predicate, tid.to_string(), &mut where_clauses, &mut binds, &mut idx);
    }

    if let Some(c) = &q.caller {
        add("caller LIKE", format!("%{c}%"), &mut where_clauses, &mut binds, &mut idx);
    }
    if let Some(c) = &q.callee {
        add("callee LIKE", format!("%{c}%"), &mut where_clauses, &mut binds, &mut idx);
    }
    if let Some(f) = &q.from {
        add("start_time >=", f.clone(), &mut where_clauses, &mut binds, &mut idx);
    }
    if let Some(t) = &q.to {
        add("start_time <=", t.clone(), &mut where_clauses, &mut binds, &mut idx);
    }

    let where_sql = format!("WHERE {}", where_clauses.join(" AND "));

    // COUNT — reuse the same WHERE + binds (no extra placeholders)
    let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM cdr {where_sql}"), backend);
    let mut count_q = sqlx::query_scalar::<_, i64>(&count_sql);
    for b in &binds { count_q = count_q.bind(b.as_str()); }
    let total: i64 = count_q.fetch_one(pool).await.unwrap_or(0);

    // ROWS
    let last_l = idx + 1;  // LIMIT
    let last_o = idx + 2;  // OFFSET
    let rows_sql = fix_ph(&format!(
        "SELECT call_id, caller, callee, start_time, end_time, duration_sec, \
                cause_code, cause_text, metadata, \
                {rec_path_sql} AS rec_path \
         FROM cdr {where_sql} \
         ORDER BY start_time DESC \
         LIMIT ${last_l} OFFSET ${last_o}"
    ), backend);
    let mut rows_q = sqlx::query::<sqlx::Any>(&rows_sql);
    for b in &binds { rows_q = rows_q.bind(b.as_str()); }
    rows_q = rows_q.bind(limit).bind(offset);

    let mut out: Vec<RecordingRow> = Vec::new();
    let mut rows = rows_q.fetch_all(pool).await?;
    for row in rows.drain(..) {
        let call_id: String           = row.try_get("call_id")?;
        let caller: String            = row.try_get("caller")?;
        let callee: String            = row.try_get("callee")?;
        let start_time: Option<String>   = row.try_get("start_time").ok();
        let end_time: Option<String>     = row.try_get("end_time").ok();
        let duration_sec: Option<i64>    = row.try_get("duration_sec").ok();
        let cause_code: Option<i64>      = row.try_get("cause_code").ok();
        let cause_text: Option<String>   = row.try_get("cause_text").ok();
        let metadata: Option<String>     = row.try_get("metadata").ok();
        let rec_path: String             = row.try_get("rec_path").unwrap_or_default();

        // tenant parsed from metadata JSON (all three backends use the same column name; no separate column needed)
        let tenant = metadata
            .as_ref()
            .and_then(|m| serde_json::from_str::<serde_json::Value>(m).ok())
            .and_then(|v: serde_json::Value| v.get("tenant").cloned())
            .and_then(|v| v.as_str().map(|s: &str| s.to_string()));

        out.push(RecordingRow {
            call_id, tenant, caller, callee,
            start_time, end_time, duration_sec, rec_path,
            cause_code, cause_text,
        });
    }

    Ok((out, total))
}

// ---------- extensions CRUD (REQ-WEB-016) ----------

/// Extension record (used uniformly for SELECT output + INSERT/UPDATE input).
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct Extension {
    pub id:           i64,
    pub tenant_id:    i64,
    pub extension:    String,
    pub realm:         String,
    pub password:      String,    // plaintext password (visible to intranet admin endpoint, exposed in API)
    pub ha1:           String,
    pub ha1b:          String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:       i64,
    pub clip:          String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub clir:          i64,
    pub max_contacts:  i64,
    pub dialplan_match: String,
    pub description:   String,
    // --- External extension support (REQ-PBX-EXT-EXT-001) ---
    pub ext_type:        String,   // 'internal' | 'external'
    pub external_number: String,   // Outbound target number (E.164)
    pub trunk_name:      String,   // Outbound trunk (which trunk to use for outbound calls)
    pub display_number:  String,   // Caller display number during outbound calls (caller_id)
    pub created_at:    String,
    pub updated_at:    String,
}

/// Create extension request body (excludes id/created_at/updated_at, generated by DB).
/// password is optional: if provided, server computes ha1/ha1b; otherwise ha1 must be supplied manually.
#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct ExtensionCreate {
    pub tenant_id:      i64,
    pub extension:    String,
    #[serde(default)]
    pub realm:          String,
    /// Optional plaintext password: if provided, server auto-computes ha1 = md5(ext:realm:password).
    /// API response **never echoes this field back**.
    #[serde(default)]
    pub password:       String,
    #[serde(default)]
    pub ha1:            String,
    #[serde(default)]
    pub ha1b:           String,
    #[serde(default = "default_enabled")]
    pub enabled:        bool,
    #[serde(default)]
    pub clip:           String,
    #[serde(default)]
    pub clir:           bool,
    #[serde(default = "default_max_contacts")]
    pub max_contacts:   i64,
    #[serde(default)]
    pub dialplan_match: String,
    #[serde(default)]
    pub description:    String,
    // --- External extension support ---
    #[serde(default = "default_internal")]
    pub ext_type:        String,
    #[serde(default)]
    pub external_number: String,
    #[serde(default)]
    pub trunk_name:      String,
    #[serde(default)]
    pub display_number:  String,
}

fn default_enabled() -> bool { true }
fn default_max_contacts() -> i64 { 10 }
fn default_internal() -> String { "internal".to_string() }

/// Update extension request body (all fields optional). If password is provided, ha1/ha1b are updated together.
#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct ExtensionUpdate {
    pub tenant_id:      Option<i64>,
    pub extension:      Option<String>,
    pub password:       Option<String>,
    pub ha1:            Option<String>,
    pub ha1b:           Option<String>,
    pub enabled:        Option<bool>,
    pub clip:           Option<String>,
    pub clir:           Option<bool>,
    pub max_contacts:   Option<i64>,
    pub dialplan_match: Option<String>,
    pub description:    Option<String>,
    // --- External extension support ---
    pub ext_type:        Option<String>,
    pub external_number: Option<String>,
    pub trunk_name:      Option<String>,
    pub display_number:  Option<String>,
}

impl Db {
    /// List query: filter by extension/realm/enabled, paginated.
    pub async fn list_extensions(
        &self,
        tenant_id: Option<i64>,
        extension: Option<&str>,
        realm: Option<&str>,
        enabled: Option<bool>,
        keyword: Option<&str>,
        limit: i64,
        offset: i64,
    ) -> Result<(Vec<Extension>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Ok((Vec::new(), 0));
        };
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(t) = tenant_id {
            if t > 0 { idx += 1; clauses.push(format!("tenant_id = ${idx}")); binds.push(t.to_string()); }
        }
        if let Some(e) = extension {
            idx += 1;
            clauses.push(format!("extension LIKE ${idx}"));
            binds.push(format!("%{e}%"));
        }
        if let Some(r) = realm {
            idx += 1;
            clauses.push(format!("realm LIKE ${idx}"));
            binds.push(format!("%{r}%"));
        }
        if let Some(en) = enabled {
            idx += 1;
            clauses.push(format!("enabled = ${idx}"));
            binds.push(if en { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; let p1 = idx;
                idx += 1; let p2 = idx;
                idx += 1; let p3 = idx;
                clauses.push(format!("(extension LIKE ${p1} OR description LIKE ${p2} OR display_number LIKE ${p3})"));
                for _ in 0..3 { binds.push(format!("%{}%", kw)); }
            }
        }

        let where_sql = if clauses.is_empty() {
            String::new()
        } else {
            "WHERE ".to_string() + &clauses.join(" AND ")
        };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM extensions {where_sql}"), self.backend());
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);

        let l = idx + 1;
        let o = idx + 2;
        let rows_sql = fix_ph(&format!(
            "SELECT id, tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, clir, max_contacts, dialplan_match, description, ext_type, external_number, trunk_name, display_number, created_at, updated_at FROM extensions {where_sql} ORDER BY extension LIMIT ${l} OFFSET ${o}"
        ), self.backend());
        let mut q = sqlx::query_as::<_, Extension>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    /// Look up a single record by id.
    pub async fn get_extension(&self, id: i64) -> Result<Option<Extension>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let sql = fix_ph("SELECT id, tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, clir, max_contacts, dialplan_match, description, ext_type, external_number, trunk_name, display_number, created_at, updated_at FROM extensions WHERE id = $1", self.backend());
        let row = sqlx::query_as::<_, Extension>(&sql)
            .bind(id).fetch_optional(pool).await?;
        Ok(row)
    }

    /// Look up by the compound unique key extension + realm.
    pub async fn get_extension_by_eaor(
        &self, extension: &str, realm: &str,
    ) -> Result<Option<Extension>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let sql = fix_ph(
            "SELECT id, tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, clir, max_contacts, dialplan_match, description, ext_type, external_number, trunk_name, display_number, created_at, updated_at FROM extensions WHERE extension = $1 AND realm = $2",
            self.backend()
        );
        let row = sqlx::query_as::<_, Extension>(&sql)
            .bind(extension).bind(realm).fetch_optional(pool).await?;
        Ok(row)
    }

    /// Create an extension. UNIQUE conflict returns sqlx::Error (caller decides 409).
    pub async fn create_extension(
        &self, c: ExtensionCreate,
    ) -> Result<Extension, sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Err(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()));
        };
        let backend = self.backend();
        let dp = if c.dialplan_match.is_empty() { "{}".to_string() } else { c.dialplan_match };
        /* Phase 2 multi-tenant hardening: realm forced = tenant_name (lookup from tenants table by tenant_id)
         * Previously hardcoded "nsbc.local" or trusting frontend input -> different-tenant extensions could
         * share the same realm -> ep_ha1_lookup auth would incorrectly match/mismatch.
         * tenant_id not found (tenant deleted) -> fallback "nsbc.local". */
        let realm_sub_sql = fix_ph("SELECT tenant_name FROM tenants WHERE id = $1", backend);
        let realm: String = sqlx::query_scalar(&realm_sub_sql)
            .bind(c.tenant_id).fetch_optional(pool).await?
            .unwrap_or_else(|| "nsbc.local".to_string());

        // Password handling: if plaintext provided, compute ha1/ha1b; otherwise use supplied ha1 directly.
        // ★ 防御：password 和 ha1 都空 → 返回错误（不让创建空 ha1 的死账号）
        // 早返回：避免 else 分支 return 语句让 let 绑定类型推断混乱（Rust 编译器报位置飘到 } 后缺分号）
        if c.password.is_empty() && c.ha1.is_empty() {
            return Err(sqlx::Error::Protocol(
                "extensions: must provide either `password` or `ha1`".into()
            ));
        }
        let (password, ha1, ha1b) = if !c.password.is_empty() {
            let ha1_hex = ha1_of(&c.extension, &realm, &c.password);
            let ha1b_hex = ha1_of(&c.extension, &realm, &c.password);
            (c.password.clone(), ha1_hex, ha1b_hex)
        } else {
            // 前端显式传了预计算 ha1（32 hex），不重新算
            ("".to_string(), c.ha1.clone(), c.ha1b.clone())
        };

        let raw_sql = "INSERT INTO extensions
                (tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, clir,
                 max_contacts, dialplan_match, description,
                 ext_type, external_number, trunk_name, display_number)
             VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16)
             RETURNING id, tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, clir,
                       max_contacts, dialplan_match, description,
                       ext_type, external_number, trunk_name, display_number,
                       created_at, updated_at";

        if backend == "mysql" {
            let exec_sql = fix_ph(&strip_returning(raw_sql), backend);
            let mut q = sqlx::query(&exec_sql);
            q = q.bind(c.tenant_id).bind(&c.extension).bind(&realm);
            q = q.bind(&password).bind(&ha1).bind(&ha1b);
            q = q.bind(c.enabled as i64).bind(&c.clip).bind(c.clir as i64);
            q = q.bind(c.max_contacts).bind(&dp).bind(&c.description);
            q = q.bind(&c.ext_type).bind(&c.external_number).bind(&c.trunk_name).bind(&c.display_number);
            q.execute(pool).await?;
            let row = sqlx::query_as::<_, Extension>(
                "SELECT id, tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, clir, max_contacts, dialplan_match, description, ext_type, external_number, trunk_name, display_number, created_at, updated_at FROM extensions WHERE id = LAST_INSERT_ID()"
            ).fetch_one(pool).await?;
            Ok(row)
        } else {
            let exec_sql = fix_ph(raw_sql, backend);
            let mut q = sqlx::query_as::<_, Extension>(&exec_sql);
            q = q.bind(c.tenant_id).bind(&c.extension).bind(&realm);
            q = q.bind(&password).bind(&ha1).bind(&ha1b);
            q = q.bind(c.enabled as i64).bind(&c.clip).bind(c.clir as i64);
            q = q.bind(c.max_contacts).bind(&dp).bind(&c.description);
            q = q.bind(&c.ext_type).bind(&c.external_number).bind(&c.trunk_name).bind(&c.display_number);
            Ok(q.fetch_one(pool).await?)
        }
    }

    /// Partial update. Returns the updated record; returns sqlx::Error if not found (caller decides 404).
    pub async fn update_extension(
        &self, id: i64, u: ExtensionUpdate,
    ) -> Result<Extension, sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Err(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()));
        };
        let backend = self.backend();
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_if_some {
            ($field:expr, $val:expr) => {{
                if let Some(v) = $val {
                    idx += 1;
                    sets.push(format!("{} = ${}", $field, idx));
                    binds.push(v);
                }
            }};
        }

        /* Phase 2 multi-tenant: first look up the existing extension's tenant_id/realm/extension,
         * because realm is forced = tenant_name; when tenant_id changes, realm must change in sync. */
        let old_row_sql = fix_ph("SELECT tenant_id, realm, extension FROM extensions WHERE id = $1", backend);
        let (old_tid, old_realm, ext): (i64, String, String) = sqlx::query_as(&old_row_sql)
            .bind(id).fetch_one(pool).await?;
        let new_tid = u.tenant_id.unwrap_or(old_tid);
        let realm_changed = new_tid != old_tid;

        /* Compute the updated realm: tenant_id changed -> look up new tenant_name from tenants table;
         * unchanged -> keep old value. tenant deleted -> fallback "nsbc.local". */
        let new_realm: String = if realm_changed {
            let realm_sub_sql = fix_ph("SELECT tenant_name FROM tenants WHERE id = $1", backend);
            sqlx::query_scalar(&realm_sub_sql)
                .bind(new_tid).fetch_optional(pool).await?
                .unwrap_or_else(|| "nsbc.local".to_string())
        } else { old_realm.clone() };

        // password + realm combined handling: compute correct ha1
        let ha1_from_password: Option<(String, String)> = if let Some(ref pw) = u.password {
            let ha1_hex = ha1_of(&ext, &new_realm, pw);
            let ha1b_hex = ha1_of(&ext, &new_realm, pw);
            Some((ha1_hex, ha1b_hex))
        } else if realm_changed {
            /* tenant_id changed but password not updated -> recompute ha1 with new realm
             * (old ha1 was computed against old realm, will cause auth failure) */
            let pw_sql = fix_ph("SELECT password FROM extensions WHERE id = $1", backend);
            let cur_pw: String = sqlx::query_scalar(&pw_sql).bind(id).fetch_one(pool).await?;
            if !cur_pw.is_empty() {
                let ha1_hex = ha1_of(&ext, &new_realm, &cur_pw);
                let ha1b_hex = ha1_of(&ext, &new_realm, &cur_pw);
                Some((ha1_hex, ha1b_hex))
            } else { None }
        } else { None };

        // tenant_id + realm written in sync
        set_if_some!("tenant_id", Some(new_tid.to_string()));
        if realm_changed {
            idx += 1; sets.push(format!("realm = ${idx}")); binds.push(new_realm.clone());
        }

        if let Some(ref pw) = u.password {
            idx += 1; sets.push(format!("password = ${idx}")); binds.push(pw.clone());
        }
        if let Some((h1, h1b)) = &ha1_from_password {
            idx += 1; sets.push(format!("ha1 = ${idx}"));  binds.push(h1.clone());
            idx += 1; sets.push(format!("ha1b = ${idx}")); binds.push(h1b.clone());
        } else {
            set_if_some!("ha1",  u.ha1.as_ref().map(|s| s.clone()));
            set_if_some!("ha1b", u.ha1b.as_ref().map(|s| s.clone()));
        }
        if let Some(en) = u.enabled   { idx += 1; sets.push(format!("enabled = CAST(${idx} AS INTEGER)")); binds.push(if en { "1".into() } else { "0".into() }); }
        set_if_some!("clip",          u.clip.as_ref().map(|s| s.clone()));
        if let Some(cl) = u.clir      { idx += 1; sets.push(format!("clir = CAST(${idx} AS INTEGER)")); binds.push(if cl { "1".into() } else { "0".into() }); }
        if let Some(mc) = u.max_contacts {
            idx += 1; sets.push(format!("max_contacts = CAST(${idx} AS INTEGER)")); binds.push(mc.to_string());
        }
        set_if_some!("dialplan_match", u.dialplan_match.as_ref().map(|s| s.clone()));
        set_if_some!("description",    u.description.as_ref().map(|s| s.clone()));
        // --- External extension support ---
        set_if_some!("ext_type",        u.ext_type.as_ref().map(|s| s.clone()));
        set_if_some!("external_number", u.external_number.as_ref().map(|s| s.clone()));
        set_if_some!("trunk_name",      u.trunk_name.as_ref().map(|s| s.clone()));
        set_if_some!("display_number",  u.display_number.as_ref().map(|s| s.clone()));

        if sets.is_empty() {
            // No fields supplied — just return the existing record
            return self.get_extension(id).await.and_then(|r| {
                r.ok_or_else(|| sqlx::Error::RowNotFound)
            });
        }

        // updated_at auto-updated (expression differs slightly across backends)
        let ts_expr = match backend {
            "sqlite" => "datetime('now')",
            "postgres" => "CAST(NOW() AS TEXT)",
            _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)",
        };
        sets.push(format!("updated_at = {ts_expr}"));

        let where_idx = idx + 1;
        let raw_sql = format!(
            "UPDATE extensions SET {} WHERE id = ${where_idx} \
             RETURNING id, extension, realm, password, ha1, ha1b, enabled, clip, clir, \
                       max_contacts, dialplan_match, description, \
                       ext_type, external_number, trunk_name, display_number, \
                       created_at, updated_at",
            sets.join(", ")
        );

        if backend == "mysql" {
            let exec_sql = fix_ph(&strip_returning(&raw_sql), backend);
            let mut q = sqlx::query(&exec_sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let row_sql = fix_ph(
                "SELECT id, tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, clir, max_contacts, dialplan_match, description, ext_type, external_number, trunk_name, display_number, created_at, updated_at FROM extensions WHERE id = $1",
                backend
            );
            let row = sqlx::query_as::<_, Extension>(&row_sql).bind(id).fetch_one(pool).await?;
            Ok(row)
        } else {
            let exec_sql = fix_ph(&raw_sql, backend);
            let mut q = sqlx::query_as::<_, Extension>(&exec_sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            Ok(q.fetch_one(pool).await?)
        }
    }

    /// Delete extension. Returns true=deleted; false=not found.
    pub async fn delete_extension(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let sql = fix_ph("DELETE FROM extensions WHERE id = $1", self.backend());
        let res = sqlx::query(&sql).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    /// Count enabled extensions (O(1) vs list_enabled_extensions's O(n)).
    /// Used by cfg.pull_all to decide whether to include extensions in the
    /// batch payload — >5000 extensions × ~140B = 12MB exceeds NSBC_MAX_FRAME.
    pub async fn count_enabled_extensions(&self) -> Result<i64, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(0); };
        let n = sqlx::query_scalar::<_, i64>(
            "SELECT COUNT(*) FROM extensions WHERE enabled = 1"
        ).fetch_one(pool).await?;
        Ok(n)
    }

    /// Export all enabled extensions (bulk-push into core via extensions.reload UDS command).
    pub async fn list_enabled_extensions(&self) -> Result<Vec<Extension>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        let rows = sqlx::query_as::<_, Extension>(
            "SELECT id, tenant_id, extension, realm, password, ha1, ha1b, enabled, clip, clir, max_contacts, dialplan_match, description, ext_type, external_number, trunk_name, display_number, created_at, updated_at FROM extensions WHERE enabled = 1 ORDER BY extension"
        ).fetch_all(pool).await?;
        Ok(rows)
    }
}

// ---------- gateways + trunks CRUD（REQ-WEB-016）----------

/// Outbound gateway (logical group, corresponds to route_group_t).
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct Gateway {
    pub id:            i64,
    pub name:          String,
    pub description:   String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:       i64,
    pub created_at:    String,
    pub updated_at:    String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct GatewayCreate {
    pub name:          String,
    #[serde(default)]
    pub description:   String,
    #[serde(default = "default_true")]
    pub enabled:       bool,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct GatewayUpdate {
    pub name:          Option<String>,
    pub description:   Option<String>,
    pub enabled:       Option<bool>,
}

/// Trunk (corresponds to trunk_t).
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct Trunk {
    pub id:             i64,
    pub tenant_id:      i64,
    pub name:           String,
    pub gateway_name:   String,
    pub profile_name:   String,
    pub kind:           String,
    pub proto:          i64,
    pub host:           String,
    pub port:           i64,
    pub auth_user:      String,
    pub realm:          String,
    pub codec_set:      String,
    pub weight:         i64,
    pub priority:       i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:        i64,
    pub max_channels:   i64,
    pub failover_code:  i64,
    pub description:    String,
    // --- FreeSWITCH-compatible + user-added fields ---
    pub password:                String,
    pub from_user:               String,
    pub from_domain:             String,
    pub proxy:                   String,
    pub register_proxy:          String,
    pub expire_seconds:          i64,
    pub retry_seconds:           i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub caller_id_in_from:       i64,
    pub contact_params:          String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub extension_in_contact:    i64,
    pub ping_seconds:            i64,
    pub inbound_extension:       String,
    pub cid_type:                String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub rfc5626:                 i64,
    pub reg_id:                  String,
    pub peer_ip:                 String,
    pub caller_id_pool:          String,
    pub per_number_max_channels: i64,
    pub custom_headers:          String,
    // --- 3GPP IMS automatic header injection (REQ-TRUNK-IMS-001) ---
    #[serde(serialize_with = "bool_i64::serialize")]
    pub ims_enabled:             i64,
    pub ims_domain:              String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub ims_auto_privacy:        i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub ims_auto_pani:           i64,
    pub ims_pani_value:          String,
    pub created_at:     String,
    pub updated_at:     String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TrunkCreate {
    pub tenant_id:      i64,
    pub name:           String,
    #[serde(default)]
    pub gateway_name:   String,
    #[serde(default)]
    pub profile_name:   String,
    #[serde(default = "default_static_peer")]
    pub kind:           String,
    #[serde(default)]
    pub proto:          i64,
    #[serde(default)]
    pub host:           String,
    #[serde(default = "default_5060")]
    pub port:           i64,
    #[serde(default)]
    pub auth_user:      String,
    #[serde(default)]
    pub realm:          String,
    #[serde(default)]
    pub codec_set:      String,
    #[serde(default = "default_1")]
    pub weight:         i64,
    #[serde(default = "default_1")]
    pub priority:       i64,
    #[serde(default = "default_true")]
    pub enabled:        bool,
    #[serde(default)]
    pub max_channels:   i64,
    #[serde(default)]
    pub failover_code:  i64,
    #[serde(default)]
    pub description:    String,
    // --- FreeSWITCH-compatible + user-added fields ---
    #[serde(default)] pub password:                String,
    #[serde(default)] pub from_user:               String,
    #[serde(default)] pub from_domain:             String,
    #[serde(default)] pub proxy:                   String,
    #[serde(default)] pub register_proxy:          String,
    #[serde(default = "default_3600")] pub expire_seconds: i64,
    #[serde(default = "default_5")]    pub retry_seconds:  i64,
    #[serde(default, deserialize_with = "deserialize_i64_or_bool")]
    pub caller_id_in_from:       i64,
    #[serde(default)] pub contact_params:          String,
    #[serde(default, deserialize_with = "deserialize_i64_or_bool")]
    pub extension_in_contact:    i64,
    #[serde(default)] pub ping_seconds:            i64,
    #[serde(default)] pub inbound_extension:       String,
    #[serde(default)] pub cid_type:                String,
    #[serde(default, alias = "rfc5626_enabled", deserialize_with = "deserialize_i64_or_bool")]
    pub rfc5626:                 i64,
    #[serde(default)] pub reg_id:                  String,
    #[serde(default)] pub peer_ip:                 String,
    #[serde(default)] pub caller_id_pool:          String,
    #[serde(default)] pub per_number_max_channels: i64,
    #[serde(default)] pub custom_headers:          String,
    // --- 3GPP IMS automatic header injection ---
    #[serde(default, deserialize_with = "deserialize_i64_or_bool")] pub ims_enabled: i64,
    #[serde(default)] pub ims_domain:              String,
    #[serde(default, deserialize_with = "deserialize_i64_or_bool")] pub ims_auto_privacy: i64,
    #[serde(default, deserialize_with = "deserialize_i64_or_bool")] pub ims_auto_pani:    i64,
    #[serde(default)] pub ims_pani_value:          String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TrunkUpdate {
    pub tenant_id:      Option<i64>,
    pub name:           Option<String>,
    pub gateway_name:   Option<String>,
    pub profile_name:   Option<String>,
    pub kind:           Option<String>,
    pub proto:          Option<i64>,
    pub host:           Option<String>,
    pub port:           Option<i64>,
    pub auth_user:      Option<String>,
    pub realm:          Option<String>,
    pub codec_set:      Option<String>,
    pub weight:         Option<i64>,
    pub priority:       Option<i64>,
    pub enabled:        Option<bool>,
    pub max_channels:   Option<i64>,
    pub failover_code:  Option<i64>,
    pub description:    Option<String>,
    // --- FreeSWITCH-compatible + user-added fields ---
    pub password:                Option<String>,
    pub from_user:               Option<String>,
    pub from_domain:             Option<String>,
    pub proxy:                   Option<String>,
    pub register_proxy:          Option<String>,
    pub expire_seconds:          Option<i64>,
    pub retry_seconds:           Option<i64>,
    #[serde(deserialize_with = "deserialize_opt_i64_or_bool", default)]
    pub caller_id_in_from:       Option<i64>,
    pub contact_params:          Option<String>,
    #[serde(deserialize_with = "deserialize_opt_i64_or_bool", default)]
    pub extension_in_contact:    Option<i64>,
    pub ping_seconds:            Option<i64>,
    pub inbound_extension:       Option<String>,
    pub cid_type:                Option<String>,
    #[serde(alias = "rfc5626_enabled", deserialize_with = "deserialize_opt_i64_or_bool", default)]
    pub rfc5626:                 Option<i64>,
    pub reg_id:                  Option<String>,
    pub peer_ip:                 Option<String>,
    pub caller_id_pool:          Option<String>,
    pub per_number_max_channels: Option<i64>,
    pub custom_headers:          Option<String>,
    // --- 3GPP IMS automatic header injection ---
    pub ims_enabled:             Option<bool>,
    pub ims_domain:              Option<String>,
    pub ims_auto_privacy:        Option<bool>,
    pub ims_auto_pani:           Option<bool>,
    pub ims_pani_value:          Option<String>,
}

fn default_true() -> bool { true }
fn default_1() -> i64 { 1 }
fn default_5() -> i64 { 5 }
fn default_3600() -> i64 { 3600 }
fn default_5060() -> i64 { 5060 }
fn default_static_peer() -> String { "static_peer".to_string() }

/// Frontend bool fields (true/false) -> Rust i64(0/1) compatibility. serde does not auto-convert bool<->i64,
/// so when frontend formSchema has type:'bool' and POSTs JSON true/false, Rust i64 would 422.
/// Usage: #[serde(default, deserialize_with = "deserialize_i64_or_bool")]
fn deserialize_i64_or_bool<'de, D>(deserializer: D) -> Result<i64, D::Error>
where D: serde::Deserializer<'de>
{
    use serde::Deserialize;
    #[derive(serde::Deserialize)]
    #[serde(untagged)]
    enum MaybeBoolOrI64 { Bool(bool), Int(i64) }
    match MaybeBoolOrI64::deserialize(deserializer)? {
        MaybeBoolOrI64::Bool(b) => Ok(if b { 1 } else { 0 }),
        MaybeBoolOrI64::Int(i) => Ok(i),
    }
}
/// Option<i64> version: frontend may pass bool / i64 / null / omit -> Option<i64>
fn deserialize_opt_i64_or_bool<'de, D>(deserializer: D) -> Result<Option<i64>, D::Error>
where D: serde::Deserializer<'de>
{
    use serde::Deserialize;
    #[derive(serde::Deserialize)]
    #[serde(untagged)]
    enum MaybeBoolOrI64 { Bool(bool), Int(i64) }
    let v: Option<MaybeBoolOrI64> = Option::deserialize(deserializer)?;
    Ok(v.map(|x| match x {
        MaybeBoolOrI64::Bool(b) => if b { 1 } else { 0 },
        MaybeBoolOrI64::Int(i) => i,
    }))
}

impl Db {
    // ===== gateways =====

    pub async fn list_gateways(
        &self, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<Gateway>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM gateways {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM gateways {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, Gateway>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn list_enabled_gateways(&self) -> Result<Vec<Gateway>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, Gateway>(
            "SELECT * FROM gateways WHERE enabled = 1 ORDER BY name"
        ).fetch_all(pool).await
    }

    pub async fn get_gateway(&self, id: i64) -> Result<Option<Gateway>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let sql = fix_ph("SELECT * FROM gateways WHERE id = $1", self.backend());
        sqlx::query_as::<_, Gateway>(&sql)
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_gateway(&self, c: GatewayCreate) -> Result<Gateway, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let raw_sql = "INSERT INTO gateways (name, description, enabled) VALUES ($1, $2, $3) RETURNING *";

        if backend == "mysql" {
            let exec_sql = fix_ph(&strip_returning(raw_sql), backend);
            sqlx::query(&exec_sql)
                .bind(&c.name).bind(&c.description).bind(c.enabled as i64)
                .execute(pool).await?;
            let row = sqlx::query_as::<_, Gateway>(
                "SELECT * FROM gateways WHERE id = LAST_INSERT_ID()"
            ).fetch_one(pool).await?;
            Ok(row)
        } else {
            let exec_sql = fix_ph(raw_sql, backend);
            Ok(sqlx::query_as::<_, Gateway>(&exec_sql)
                .bind(&c.name).bind(&c.description).bind(c.enabled as i64)
                .fetch_one(pool).await?)
        }
    }

    pub async fn update_gateway(
        &self, id: i64, u: GatewayUpdate,
    ) -> Result<Gateway, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(n) = u.name { idx += 1; sets.push(format!("name = ${idx}")); binds.push(n); }
        if let Some(d) = u.description { idx += 1; sets.push(format!("description = ${idx}")); binds.push(d); }
        if let Some(en) = u.enabled { idx += 1; sets.push(format!("enabled = ${idx}")); binds.push(if en { "1".into() } else { "0".into() }); }

        if sets.is_empty() {
            return self.get_gateway(id).await.and_then(|r| {
                r.ok_or_else(|| sqlx::Error::RowNotFound)
            });
        }

        let ts = match backend {
            "sqlite" => "datetime('now')",
            "postgres" => "CAST(NOW() AS TEXT)",
            _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)",
        };
        sets.push(format!("updated_at = {ts}"));

        let where_idx = idx + 1;
        let raw_sql = format!("UPDATE gateways SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));

        if backend == "mysql" {
            let exec_sql = fix_ph(&strip_returning(&raw_sql), backend);
            let mut q = sqlx::query(&exec_sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let row_sql = fix_ph("SELECT * FROM gateways WHERE id = $1", backend);
            let row = sqlx::query_as::<_, Gateway>(&row_sql).bind(id).fetch_one(pool).await?;
            Ok(row)
        } else {
            let exec_sql = fix_ph(&raw_sql, backend);
            let mut q = sqlx::query_as::<_, Gateway>(&exec_sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            Ok(q.fetch_one(pool).await?)
        }
    }

    pub async fn delete_gateway(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let sql = fix_ph("DELETE FROM gateways WHERE id = $1", self.backend());
        let res = sqlx::query(&sql).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    // ===== trunks =====

    pub async fn list_trunks(
        &self,
        tenant_id: Option<i64>,
        gateway_name: Option<&str>,
        enabled: Option<bool>,
        keyword: Option<&str>,
        limit: i64,
        offset: i64,
    ) -> Result<(Vec<Trunk>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(t) = tenant_id {
            if t > 0 { idx += 1; clauses.push(format!("tenant_id = ${idx}")); binds.push(t.to_string()); }
        }
        if let Some(g) = gateway_name {
            idx += 1; clauses.push(format!("gateway_name = ${idx}")); binds.push(g.to_string());
        }
        if let Some(en) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if en { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }

        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM trunks {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);

        let l = idx + 1;
        let o = idx + 2;
        let rows_sql = fix_ph(&format!("SELECT * FROM trunks {where_sql} ORDER BY priority, name LIMIT ${l} OFFSET ${o}"), backend);
        let mut q = sqlx::query_as::<_, Trunk>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_trunk(&self, id: i64) -> Result<Option<Trunk>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let sql = fix_ph("SELECT * FROM trunks WHERE id = $1", self.backend());
        sqlx::query_as::<_, Trunk>(&sql)
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_trunk(&self, c: TrunkCreate) -> Result<Trunk, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let raw_sql = "INSERT INTO trunks
                (tenant_id, name, gateway_name, kind, proto, host, port, auth_user, realm,
                 codec_set, weight, priority, enabled, max_channels, failover_code, description,
                 password, from_user, from_domain, proxy, register_proxy,
                 expire_seconds, retry_seconds, caller_id_in_from, contact_params,
                 extension_in_contact, ping_seconds, inbound_extension, cid_type,
                 rfc5626, reg_id, peer_ip, caller_id_pool, per_number_max_channels, custom_headers,
                 ims_enabled, ims_domain, ims_auto_privacy, ims_auto_pani, ims_pani_value)
             VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15,
                     $16, $17, $18, $19, $20, $21, $22, $23, $24, $25, $26, $27, $28,
                     $29, $30, $31, $32, $33, $34,
                     $35, $36, $37, $38, $39, $40)
             RETURNING *";

        if backend == "mysql" {
            let exec_sql = fix_ph(&strip_returning(raw_sql), backend);
            sqlx::query(&exec_sql)
                .bind(c.tenant_id).bind(&c.name).bind(&c.gateway_name).bind(&c.kind)
                .bind(c.proto).bind(&c.host).bind(c.port).bind(&c.auth_user).bind(&c.realm)
                .bind(&c.codec_set).bind(c.weight).bind(c.priority).bind(c.enabled as i64)
                .bind(c.max_channels).bind(c.failover_code).bind(&c.description)
                .bind(&c.password).bind(&c.from_user).bind(&c.from_domain).bind(&c.proxy)
                .bind(&c.register_proxy).bind(c.expire_seconds).bind(c.retry_seconds)
                .bind(c.caller_id_in_from).bind(&c.contact_params).bind(c.extension_in_contact)
                .bind(c.ping_seconds).bind(&c.inbound_extension).bind(&c.cid_type)
                .bind(c.rfc5626).bind(&c.reg_id).bind(&c.peer_ip).bind(&c.caller_id_pool)
                .bind(c.per_number_max_channels).bind(&c.custom_headers)
                .bind(c.ims_enabled).bind(&c.ims_domain).bind(c.ims_auto_privacy)
                .bind(c.ims_auto_pani).bind(&c.ims_pani_value)
                .execute(pool).await?;
            let row = sqlx::query_as::<_, Trunk>(
                "SELECT * FROM trunks WHERE id = LAST_INSERT_ID()"
            ).fetch_one(pool).await?;
            Ok(row)
        } else {
            let exec_sql = fix_ph(raw_sql, backend);
            Ok(sqlx::query_as::<_, Trunk>(&exec_sql)
                .bind(c.tenant_id).bind(&c.name).bind(&c.gateway_name).bind(&c.kind)
                .bind(c.proto).bind(&c.host).bind(c.port).bind(&c.auth_user).bind(&c.realm)
                .bind(&c.codec_set).bind(c.weight).bind(c.priority).bind(c.enabled as i64)
                .bind(c.max_channels).bind(c.failover_code).bind(&c.description)
                .bind(&c.password).bind(&c.from_user).bind(&c.from_domain).bind(&c.proxy)
                .bind(&c.register_proxy).bind(c.expire_seconds).bind(c.retry_seconds)
                .bind(c.caller_id_in_from).bind(&c.contact_params).bind(c.extension_in_contact)
                .bind(c.ping_seconds).bind(&c.inbound_extension).bind(&c.cid_type)
                .bind(c.rfc5626).bind(&c.reg_id).bind(&c.peer_ip).bind(&c.caller_id_pool)
                .bind(c.per_number_max_channels).bind(&c.custom_headers)
                .bind(c.ims_enabled).bind(&c.ims_domain).bind(c.ims_auto_privacy)
                .bind(c.ims_auto_pani).bind(&c.ims_pani_value)
                .fetch_one(pool).await?)
        }
    }

    pub async fn update_trunk(
        &self, id: i64, u: TrunkUpdate,
    ) -> Result<Trunk, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_s {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_i {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_b {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_s!("gateway_name", u.gateway_name.clone());
        set_s!("kind", u.kind.clone());
        set_i!("proto", u.proto);
        set_s!("host", u.host.clone());
        set_i!("port", u.port);
        set_s!("auth_user", u.auth_user.clone());
        set_s!("realm", u.realm.clone());
        set_s!("codec_set", u.codec_set.clone());
        set_i!("weight", u.weight);
        set_i!("priority", u.priority);
        set_b!("enabled", u.enabled);
        set_i!("max_channels", u.max_channels);
        set_i!("failover_code", u.failover_code);
        set_s!("description", u.description.clone());
        // --- FreeSWITCH-compatible + user-added fields ---
        set_s!("password", u.password.clone());
        set_s!("from_user", u.from_user.clone());
        set_s!("from_domain", u.from_domain.clone());
        set_s!("proxy", u.proxy.clone());
        set_s!("register_proxy", u.register_proxy.clone());
        set_i!("expire_seconds", u.expire_seconds);
        set_i!("retry_seconds", u.retry_seconds);
        set_i!("caller_id_in_from", u.caller_id_in_from);
        set_s!("contact_params", u.contact_params.clone());
        set_i!("extension_in_contact", u.extension_in_contact);
        set_i!("ping_seconds", u.ping_seconds);
        set_s!("inbound_extension", u.inbound_extension.clone());
        set_s!("cid_type", u.cid_type.clone());
        set_i!("rfc5626", u.rfc5626);
        set_s!("reg_id", u.reg_id.clone());
        set_s!("peer_ip", u.peer_ip.clone());
        set_s!("caller_id_pool", u.caller_id_pool.clone());
        set_i!("per_number_max_channels", u.per_number_max_channels);
        set_s!("custom_headers", u.custom_headers.clone());
        // --- 3GPP IMS automatic header injection ---
        set_b!("ims_enabled",      u.ims_enabled);
        set_s!("ims_domain",       u.ims_domain.clone());
        set_b!("ims_auto_privacy", u.ims_auto_privacy);
        set_b!("ims_auto_pani",    u.ims_auto_pani);
        set_s!("ims_pani_value",   u.ims_pani_value.clone());

        if sets.is_empty() {
            return self.get_trunk(id).await.and_then(|r| {
                r.ok_or_else(|| sqlx::Error::RowNotFound)
            });
        }

        let ts = match backend {
            "sqlite" => "datetime('now')",
            "postgres" => "CAST(NOW() AS TEXT)",
            _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)",
        };
        sets.push(format!("updated_at = {ts}"));

        let where_idx = idx + 1;
        let raw_sql = format!("UPDATE trunks SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));

        if backend == "mysql" {
            let exec_sql = fix_ph(&strip_returning(&raw_sql), backend);
            let mut q = sqlx::query(&exec_sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let row_sql = fix_ph("SELECT * FROM trunks WHERE id = $1", backend);
            let row = sqlx::query_as::<_, Trunk>(&row_sql).bind(id).fetch_one(pool).await?;
            Ok(row)
        } else {
            let exec_sql = fix_ph(&raw_sql, backend);
            let mut q = sqlx::query_as::<_, Trunk>(&exec_sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            Ok(q.fetch_one(pool).await?)
        }
    }

    pub async fn delete_trunk(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let sql = fix_ph("DELETE FROM trunks WHERE id = $1", self.backend());
        let res = sqlx::query(&sql).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_trunks(&self) -> Result<Vec<Trunk>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, Trunk>(
            "SELECT * FROM trunks WHERE enabled = 1 ORDER BY priority, name"
        ).fetch_all(pool).await
    }
}

// ---------- dialplan_rules + routes CRUD（REQ-WEB-016 / REQ-PBX-DP-001）----------

/// Route policy group (corresponds to C side route_group_t — route selection policy container).
/// A route may associate with multiple trunks (via trunk.gateway_name or an independent join table —
/// currently using gateway_name string association; will decide at compile time later whether to add a route_trunks join table).
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct Route {
    pub id:            i64,
    pub name:          String,
    pub strategy:       String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:       i64,
    pub description:   String,
    pub created_at:    String,
    pub updated_at:    String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RouteCreate {
    pub name:          String,
    #[serde(default = "default_priority")]
    pub strategy:       String,
    #[serde(default = "default_true")]
    pub enabled:       bool,
    #[serde(default)]
    pub description:   String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RouteUpdate {
    pub name:          Option<String>,
    pub strategy:       Option<String>,
    pub enabled:       Option<bool>,
    pub description:   Option<String>,
}

/// Extension/DID/outbound rule (corresponds to C side dp_rule).
/// - layer: "ext" extension internal call / "biz" enterprise business number / "out" outbound route
/// - match_expr: called/calling pattern ("2000" / "100[0-9]" / "_44XXX" etc., pm_pattern_t matching)
/// - target: out layer = route/trunk name; ext/biz layer = extension number/IVR/queue
/// - action: JSON {"clip":"...", "clir":true, "record":true, "emergency":false, ...}
#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct DialplanRule {
    pub id:         i64,
    pub tenant_id:  i64,
    pub name:       String,
    pub layer:          String,
    /* §15 new: forced partition key + per-rule IP admission */
    pub profile_name:   String,  /* DEFAULT 'internal' */
    pub src_ip_cidr:    String,  /* DEFAULT '0.0.0.0/0' — default open, per-rule tighten in UI */
    pub match_expr:     String,
    pub caller_match:   String,
    pub prio:           i64,
    pub strip:          i64,
    pub target:         String,
    pub rec_action:     i64,  /* 0=none 1=start 2=stop — C side dp_execute carries independently per rule */
    pub rec_path_template: String,  /* optional path template, empty=default yyyymmdd/callid_mix_seq.wav */
    pub rec_fmt:        String,  /* §19 规则级录音格式：''=全局默认 wav/mp3/opus/mp4 */
    /* IMS force-override 三态字段：0=inherit 1=force on 2=force off */
    pub force_prack:       i64,
    pub force_precondition: i64,
    pub force_timer:       i64,
    pub force_gruu:        i64,
    /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override（秒，0=不限/走全局） */
    pub sched_hangup_s:           i64,
    pub originate_call_timeout_s: i64,
    #[serde(with = "json_text_as_value")]
    pub action_json:    String,
    /* REQ-DP-APP-001: Application chain JSON array — pushed to C side dp_json_parse_one on reload.
     * DB 存 JSON 文本（TEXT 列），但 serde 序列化时要还原成真正的 JSON array/object 节点，
     * 不能把 String 原样序列化成带引号的字符串（会让 C 端 cJSON_IsArray 返回 false）。 */
    #[serde(with = "json_text_as_value")]
    pub app_chain:      String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:        i64,
    pub description:    String,
    pub created_at:     String,
    pub updated_at:     String,
}

#[derive(Debug, Clone, serde::Deserialize)]
pub struct DialplanRuleCreate {
    pub tenant_id:  i64,
    pub name:       String,
    /* §15: layer kept but deprecated, auto-inferred from target prefix — no longer required from frontend */
    #[serde(default = "default_ext")]
    pub layer:          String,
    /* §15 new: default 'internal' and RFC1918 intranet subnets, backward-compatible with old API callers */
    #[serde(default = "default_internal")]
    pub profile_name:   String,
    #[serde(default = "default_rfc1918")]
    pub src_ip_cidr:    String,
    pub match_expr:     String,
    #[serde(default)]
    pub caller_match:   String,
    #[serde(default = "default_1")]
    pub prio:           i64,
    #[serde(default)]
    pub strip:          i64,
    pub target:         String,
    #[serde(default)]
    pub rec_action:     i64,  /* 0=none 1=start 2=stop */
    #[serde(default)]
    pub rec_path_template: String,  /* optional path template, empty=system default */
    #[serde(default)]
    pub rec_fmt:        String,  /* §19 规则级录音格式：''=全局默认 */
    /* IMS force-override 三态字段，default 0 = inherit */
    #[serde(default)]
    pub force_prack:       i64,
    #[serde(default)]
    pub force_precondition: i64,
    #[serde(default)]
    pub force_timer:       i64,
    #[serde(default)]
    pub force_gruu:        i64,
    /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override（秒，0=不限/走全局） */
    #[serde(default)]
    pub sched_hangup_s:           i64,
    #[serde(default)]
    pub originate_call_timeout_s: i64,
    #[serde(default = "default_empty_json")]
    pub action_json:    String,
    /* REQ-DP-APP-001: default empty array (skip when no app_chain) */
    #[serde(default = "default_empty_array")]
    pub app_chain:      String,
    #[serde(default = "default_true")]
    pub enabled:        bool,
    #[serde(default)]
    pub description:    String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
pub struct DialplanRuleUpdate {
    pub tenant_id:  Option<i64>,
    pub name:       Option<String>,
    pub layer:      Option<String>,
    /* §15 new: updates allowed */
    pub profile_name:   Option<String>,
    pub src_ip_cidr:    Option<String>,
    pub match_expr:     Option<String>,
    pub caller_match:   Option<String>,
    pub prio:           Option<i64>,
    pub strip:          Option<i64>,
    pub target:         Option<String>,
    pub rec_action:     Option<i64>,  /* 0=none 1=start 2=stop */
    pub rec_path_template: Option<String>,  /* optional path template */
    pub rec_fmt:        Option<String>,  /* §19 规则级录音格式：''=全局默认 */
    /* IMS force-override 三态字段 */
    pub force_prack:       Option<i64>,
    pub force_precondition: Option<i64>,
    pub force_timer:       Option<i64>,
    pub force_gruu:        Option<i64>,
    /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override */
    pub sched_hangup_s:           Option<i64>,
    pub originate_call_timeout_s: Option<i64>,
    pub action_json:    Option<String>,
    /* REQ-DP-APP-001 */
    pub app_chain:      Option<String>,
    pub enabled:        Option<bool>,
    pub description:    Option<String>,
}

// ===== ai_backends =====  (2026-11-19 NEW)

#[derive(Clone, Debug, Default, sqlx::FromRow, serde::Serialize)]
pub struct AiBackend {
    pub id: i64,
    pub name: String,
    pub description: Option<String>,

    pub nsb_web_url: String,
    pub nsb_web_token: Option<String>,
    pub transport: String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub insecure: i64,

    pub llm_provider: String,
    pub llm_api_key: Option<String>,
    pub llm_model: Option<String>,
    pub llm_endpoint: Option<String>,

    pub asr_provider: String,
    pub asr_addr: Option<String>,

    pub tts_provider: String,
    pub tts_addr: Option<String>,

    pub transfer_dest: Option<String>,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub barge_in: i64,
    pub vad_threshold: Option<String>,
    pub vad_mode: String,
    pub record_dir: Option<String>,

    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled: i64,
    pub updated_at: String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
pub struct AiBackendCreate {
    pub name: String,
    #[serde(default)]
    pub description: Option<String>,

    #[serde(default = "default_https_url")]
    pub nsb_web_url: String,
    #[serde(default)]
    pub nsb_web_token: Option<String>,
    #[serde(default = "default_https")]
    pub transport: String,
    #[serde(default = "default_true")]
    pub insecure: bool,

    #[serde(default = "default_mock")]
    pub llm_provider: String,
    #[serde(default)]
    pub llm_api_key: Option<String>,
    #[serde(default = "default_gpt_model")]
    pub llm_model: Option<String>,
    #[serde(default)]
    pub llm_endpoint: Option<String>,

    #[serde(default = "default_nway")]
    pub asr_provider: String,
    #[serde(default = "default_asr_addr")]
    pub asr_addr: Option<String>,

    #[serde(default = "default_nway")]
    pub tts_provider: String,
    #[serde(default = "default_tts_addr")]
    pub tts_addr: Option<String>,

    #[serde(default)]
    pub transfer_dest: Option<String>,
    #[serde(default = "default_true")]
    pub barge_in: bool,
    #[serde(default = "default_vad")]
    pub vad_threshold: Option<String>,
    #[serde(default = "default_vad_mode")]
    pub vad_mode: String,
    #[serde(default = "default_record_dir")]
    pub record_dir: Option<String>,

    #[serde(default = "default_true")]
    pub enabled: bool,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
pub struct AiBackendUpdate {
    pub name: Option<String>,
    pub description: Option<String>,

    pub nsb_web_url: Option<String>,
    pub nsb_web_token: Option<String>,
    pub transport: Option<String>,
    pub insecure: Option<bool>,

    pub llm_provider: Option<String>,
    pub llm_api_key: Option<String>,
    pub llm_model: Option<String>,
    pub llm_endpoint: Option<String>,

    pub asr_provider: Option<String>,
    pub asr_addr: Option<String>,

    pub tts_provider: Option<String>,
    pub tts_addr: Option<String>,

    pub transfer_dest: Option<String>,
    pub barge_in: Option<bool>,
    pub vad_threshold: Option<String>,
    pub vad_mode: Option<String>,
    pub record_dir: Option<String>,

    pub enabled: Option<bool>,
}

fn default_https_url() -> String { "https://127.0.0.1:443".to_string() }
fn default_https() -> String { "https".to_string() }
fn default_mock() -> String { "mock".to_string() }
fn default_gpt_model() -> Option<String> { Some("gpt-4o-mini".to_string()) }
fn default_nway() -> String { "nway".to_string() }
fn default_asr_addr() -> Option<String> { Some("127.0.0.1:8089".to_string()) }
fn default_tts_addr() -> Option<String> { Some("127.0.0.1:8090".to_string()) }
fn default_vad() -> Option<String> { Some("default".to_string()) }
fn default_vad_mode() -> String { "external".to_string() }
fn default_record_dir() -> Option<String> { Some("records".to_string()) }

fn default_priority() -> String { "priority".to_string() }
fn default_empty_json() -> String { "{}".to_string() }
fn default_ivr_entry() -> String { "main".to_string() }
fn default_ivr_nodes_json() -> String {
    r#"[{"name":"main","prompt":"","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,"choices":[],"timeout_action":{"act":"hangup","arg":""},"invalid_action":{"act":"hangup","arg":""}}]"#.to_string()
}
fn default_one() -> i64 { 1 }
fn default_empty_array() -> String { "[]".to_string() }
/* §15 RFC1918 intranet subnets (default IP admission, toll fraud prevention) */
/* 默认放行所有源 IP。安全边界在 auth/profile 层，CIDR 仅做额外闸门。 */
const RFC1918_CIDR_DEFAULT: &str = "0.0.0.0/0";
fn default_ext() -> String { "ext".to_string() }
/* default_internal() already defined at L2633 */
/* §15 RFC1918 intranet subnets default IP admission (toll fraud prevention) */
fn default_rfc1918() -> String { RFC1918_CIDR_DEFAULT.to_string() }

// ---------- ha_groups CRUD (对齐 conf/ha配置.md 双机主备 Active-Standby 模型) ----------

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct HaGroup {
    pub id:                     i64,
    pub name:                   String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:                i64,
    pub peer:                   String,
    pub heartbeat_ms:           i64,
    pub failover_ms:            i64,
    pub priority:               i64,
    pub evlag_warn_ms:          i64,
    pub evlag_fail_ms:          i64,
    pub cpu_warn_pct:           i64,
    pub cpu_fail_pct:           i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub replica_enabled:        i64,
    pub replica_port:           i64,
    pub replica_ring_cap:       i64,
    pub replica_payload_max:    i64,
    pub replica_lag_warn:       i64,
    pub replica_full_resync_interval: i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub bfd_enabled:            i64,
    pub bfd_local_disc:         i64,
    pub bfd_tx_interval:        i64,
    pub bfd_rx_interval:        i64,
    pub bfd_detect_mult:        i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub hitless_enabled:        i64,
    pub hitless_shm_prefix:     String,
    pub hitless_freeze_ms:      i64,
    pub hitless_timeout_ms:     i64,
    pub state:                  String,
    pub description:            String,
    pub created_at:             String,
    pub updated_at:             String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct HaGroupCreate {
    pub name:             String,
    #[serde(default)]
    pub enabled:          bool,
    #[serde(default)]
    pub peer:             String,
    #[serde(default = "default_500")]
    pub heartbeat_ms:     i64,
    #[serde(default = "default_3000")]
    pub failover_ms:      i64,
    #[serde(default = "default_100")]
    pub priority:         i64,
    #[serde(default = "default_evlag_warn")]
    pub evlag_warn_ms:    i64,
    #[serde(default = "default_evlag_fail")]
    pub evlag_fail_ms:    i64,
    #[serde(default = "default_cpu_warn")]
    pub cpu_warn_pct:     i64,
    #[serde(default = "default_cpu_fail")]
    pub cpu_fail_pct:     i64,
    #[serde(default)]
    pub replica_enabled:  bool,
    #[serde(default = "default_5071")]
    pub replica_port:     i64,
    #[serde(default = "default_8192")]
    pub replica_ring_cap: i64,
    #[serde(default = "default_payload_max")]
    pub replica_payload_max: i64,
    #[serde(default = "default_10000")]
    pub replica_lag_warn: i64,
    #[serde(default)]
    pub replica_full_resync_interval: i64,
    #[serde(default)]
    pub bfd_enabled:      bool,
    #[serde(default = "default_ha_disc")]
    pub bfd_local_disc:   i64,
    #[serde(default = "default_ha_tx")]
    pub bfd_tx_interval:  i64,
    #[serde(default = "default_ha_rx")]
    pub bfd_rx_interval:  i64,
    #[serde(default = "default_ha_mult")]
    pub bfd_detect_mult:  i64,
    #[serde(default)]
    pub hitless_enabled:  bool,
    #[serde(default = "default_shm_prefix")]
    pub hitless_shm_prefix: String,
    #[serde(default = "default_ha_freeze")]
    pub hitless_freeze_ms:   i64,
    #[serde(default = "default_ha_timeout")]
    pub hitless_timeout_ms:  i64,
    #[serde(default = "default_standby")]
    pub state:            String,
    #[serde(default)]
    pub description:      String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct HaGroupUpdate {
    pub enabled:           Option<bool>,
    pub peer:              Option<String>,
    pub heartbeat_ms:      Option<i64>,
    pub failover_ms:       Option<i64>,
    pub priority:          Option<i64>,
    pub evlag_warn_ms:     Option<i64>,
    pub evlag_fail_ms:     Option<i64>,
    pub cpu_warn_pct:      Option<i64>,
    pub cpu_fail_pct:      Option<i64>,
    pub replica_enabled:   Option<bool>,
    pub replica_port:      Option<i64>,
    pub replica_ring_cap:  Option<i64>,
    pub replica_payload_max: Option<i64>,
    pub replica_lag_warn:  Option<i64>,
    pub replica_full_resync_interval: Option<i64>,
    pub bfd_enabled:       Option<bool>,
    pub bfd_local_disc:    Option<i64>,
    pub bfd_tx_interval:   Option<i64>,
    pub bfd_rx_interval:   Option<i64>,
    pub bfd_detect_mult:   Option<i64>,
    pub hitless_enabled:   Option<bool>,
    pub hitless_shm_prefix: Option<String>,
    pub hitless_freeze_ms:    Option<i64>,
    pub hitless_timeout_ms:   Option<i64>,
    pub state:             Option<String>,
    pub description:       Option<String>,
}

fn default_evlag_warn() -> i64 { 200 }
fn default_evlag_fail() -> i64 { 1000 }
fn default_cpu_warn() -> i64 { 80 }
fn default_cpu_fail() -> i64 { 95 }
fn default_payload_max() -> i64 { 4096 }
fn default_ha_rx() -> i64 { 200 }
fn default_shm_prefix() -> String { "nsbc_ha_".to_string() }

fn default_500() -> i64 { 500 }
fn default_3000() -> i64 { 3000 }
fn default_100() -> i64 { 100 }
fn default_5071() -> i64 { 5071 }
fn default_8192() -> i64 { 8192 }
fn default_10000() -> i64 { 10000 }
fn default_ha_disc() -> i64 { 1 }
fn default_ha_tx() -> i64 { 200 }
fn default_ha_mult() -> i64 { 3 }
fn default_ha_freeze() -> i64 { 1000 }
fn default_ha_timeout() -> i64 { 10000 }
fn default_standby() -> String { "standby".to_string() }

// ---------- time_groups CRUD ----------

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct TimeGroup {
    pub id:          i64,
    pub name:        String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:     i64,
    pub time_ranges: String,
    pub fallback_to: String,
    pub description: String,
    pub created_at:  String,
    pub updated_at:  String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TimeGroupCreate {
    pub name:         String,
    #[serde(default = "default_true")]
    pub enabled:      bool,
    #[serde(default = "default_empty_json")]
    pub time_ranges:  String,
    #[serde(default)]
    pub fallback_to:  String,
    #[serde(default)]
    pub description:  String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TimeGroupUpdate {
    pub enabled:      Option<bool>,
    pub time_ranges:  Option<String>,
    pub fallback_to:  Option<String>,
    pub description:  Option<String>,
}

// ---------- queues CRUD ----------

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct Queue {
    pub id:            i64,
    pub tenant_id:     i64,
    pub name:          String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:       i64,
    pub ring_strategy: String,
    pub max_wait_sec:  i64,
    pub wrap_time_s:   i64,
    pub require_skill: String,
    pub overflow:      String,
    pub moh_sound:     String,
    pub members_json:  String,
    pub description:   String,
    pub created_at:    String,
    pub updated_at:    String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct QueueCreate {
    pub tenant_id:     i64,
    pub name:            String,
    #[serde(default = "default_true")]
    pub enabled:         bool,
    #[serde(default = "default_ringall")]
    pub ring_strategy:   String,
    #[serde(default = "default_600")]
    pub max_wait_sec:    i64,
    #[serde(default = "default_30")]
    pub wrap_time_s:     i64,
    #[serde(default)]
    pub require_skill:   String,
    #[serde(default)]
    pub overflow:        String,
    #[serde(default = "default_moh")]
    pub moh_sound:       String,
    #[serde(default = "default_empty_json")]
    pub members_json:    String,
    #[serde(default)]
    pub description:     String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct QueueUpdate {
    pub tenant_id:       Option<i64>,
    pub name:            Option<String>,
    pub enabled:         Option<bool>,
    pub ring_strategy:   Option<String>,
    pub max_wait_sec:    Option<i64>,
    pub wrap_time_s:     Option<i64>,
    pub require_skill:   Option<String>,
    pub overflow:        Option<String>,
    pub moh_sound:       Option<String>,
    pub members_json:    Option<String>,
    pub description:     Option<String>,
}

fn default_ringall() -> String { "ringall".to_string() }
fn default_600() -> i64 { 600 }
fn default_30() -> i64 { 30 }
fn default_moh() -> String { "default".to_string() }

// ---------- ivr_menus CRUD ----------

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct IvrMenu {
    pub id:             i64,
    pub tenant_id:      i64,
    pub name:           String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:        i64,
    pub entry_node:     String,
    pub nodes_json:     String,
    pub prompt_audio:   String,
    pub invalid_audio:  String,
    pub timeout_sec:    i64,
    pub max_attempts:   i64,
    pub options_json:   String,
    pub timeout_target: String,
    pub invalid_target: String,
    pub description:    String,
    pub created_at:     String,
    pub updated_at:     String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct IvrMenuCreate {
    #[serde(default = "default_one")]
    pub tenant_id:       i64,
    pub name:             String,
    #[serde(default = "default_true")]
    pub enabled:          bool,
    #[serde(default = "default_ivr_entry")]
    pub entry_node:       String,
    #[serde(default = "default_ivr_nodes_json")]
    pub nodes_json:       String,
    #[serde(default)]
    pub prompt_audio:     String,
    #[serde(default)]
    pub invalid_audio:    String,
    #[serde(default = "default_10")]
    pub timeout_sec:      i64,
    #[serde(default = "default_3")]
    pub max_attempts:     i64,
    #[serde(default = "default_empty_json")]
    pub options_json:     String,
    #[serde(default)]
    pub timeout_target:   String,
    #[serde(default)]
    pub invalid_target:   String,
    #[serde(default)]
    pub description:      String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct IvrMenuUpdate {
    pub enabled:         Option<bool>,
    pub entry_node:      Option<String>,
    pub nodes_json:      Option<String>,
    pub prompt_audio:    Option<String>,
    pub invalid_audio:   Option<String>,
    pub timeout_sec:     Option<i64>,
    pub max_attempts:    Option<i64>,
    pub options_json:    Option<String>,
    pub timeout_target:  Option<String>,
    pub invalid_target:  Option<String>,
    pub description:     Option<String>,
}

/// SIP transport profile (multi-instance: each profile has independent socket/RTP/protocol characteristics).
/// Fields align 1:1 with C side src/include/sip_profile.h sip_profile_t.
#[derive(Clone, Debug, sqlx::FromRow, serde::Serialize, serde::Deserialize)]
pub struct SipProfile {
    pub id:              i64,
    pub name:            String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:         i64,
    pub sip_ip:          String,
    pub external_sip_ip: String,
    pub rtp_ip:          String,
    pub external_rtp_ip: String,
    pub sip_udp_port:    i64,
    pub sip_tcp_port:    i64,
    pub sip_tls_port:    i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_udp:      i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_tcp:      i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_tls:      i64,
    pub rtp_port_start:  i64,
    pub rtp_port_end:    i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_prack:    i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_update:   i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_t140:     i64,
    /* 3GPP IMS 协议特性开关（与 C 端 sip_profile_t 1:1 对齐） */
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_precondition: i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_timer:    i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enable_gruu:     i64,
    pub dtmf_mode:       String,
    pub realm:           String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub auth_calls:      i64,
    pub ip_whitelist:    String,
    pub ip_blacklist:    String,
    pub description:     String,
    pub created_at:      String,
    pub updated_at:      String,
}

#[derive(Clone, Debug, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SipProfileCreate {
    pub name:            String,
    pub enabled:         Option<bool>,
    pub sip_ip:          Option<String>,
    pub external_sip_ip: Option<String>,
    pub rtp_ip:          Option<String>,
    pub external_rtp_ip: Option<String>,
    pub sip_udp_port:    Option<i64>,
    pub sip_tcp_port:    Option<i64>,
    pub sip_tls_port:    Option<i64>,
    pub enable_udp:      Option<bool>,
    pub enable_tcp:      Option<bool>,
    pub enable_tls:      Option<bool>,
    pub rtp_port_start:  Option<i64>,
    pub rtp_port_end:    Option<i64>,
    pub enable_prack:    Option<bool>,
    pub enable_update:   Option<bool>,
    pub enable_t140:     Option<bool>,
    /* 3GPP IMS 协议特性开关（与 C 端 sip_profile_t 1:1 对齐） */
    pub enable_precondition: Option<bool>,
    pub enable_timer:    Option<bool>,
    pub enable_gruu:     Option<bool>,
    pub dtmf_mode:       Option<String>,
    pub realm:           Option<String>,
    pub auth_calls:      Option<bool>,
    pub ip_whitelist:    Option<String>,
    pub ip_blacklist:    Option<String>,
    pub description:     Option<String>,
}

#[derive(Clone, Debug, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct SipProfileUpdate {
    pub name:            Option<String>,
    pub enabled:         Option<bool>,
    pub sip_ip:          Option<String>,
    pub external_sip_ip: Option<String>,
    pub rtp_ip:          Option<String>,
    pub external_rtp_ip: Option<String>,
    pub sip_udp_port:    Option<i64>,
    pub sip_tcp_port:    Option<i64>,
    pub sip_tls_port:    Option<i64>,
    pub enable_udp:      Option<bool>,
    pub enable_tcp:      Option<bool>,
    pub enable_tls:      Option<bool>,
    pub rtp_port_start:  Option<i64>,
    pub rtp_port_end:    Option<i64>,
    pub enable_prack:    Option<bool>,
    pub enable_update:   Option<bool>,
    pub enable_t140:     Option<bool>,
    /* 3GPP IMS 协议特性开关（与 C 端 sip_profile_t 1:1 对齐） */
    pub enable_precondition: Option<bool>,
    pub enable_timer:    Option<bool>,
    pub enable_gruu:     Option<bool>,
    pub dtmf_mode:       Option<String>,
    pub realm:           Option<String>,
    pub auth_calls:      Option<bool>,
    pub ip_whitelist:    Option<String>,
    pub ip_blacklist:    Option<String>,
    pub description:     Option<String>,
}


// ================ rate_tables structs ================

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct RateTable {
    pub id:               i64,
    pub prefix:           String,
    pub name:             String,
    pub price_per_min_uc: i64,
    pub connect_fee_uc:   i64,
    pub bill_inc_s:       i64,
    pub min_bill_s:       i64,
    pub initial_s:        i64,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:          i64,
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
    pub price_per_min_uc: i64,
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
    #[serde(default)]
    pub description:      String,
}

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct RateTableUpdate {
    pub prefix:           Option<String>,
    pub name:             Option<String>,
    pub price_per_min_uc: Option<i64>,
    pub connect_fee_uc:   Option<i64>,
    pub bill_inc_s:       Option<i64>,
    pub min_bill_s:       Option<i64>,
    pub initial_s:        Option<i64>,
    pub enabled:          Option<bool>,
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
}
fn default_one_i64() -> i64 { 1 }
fn default_account_type() -> String { "extension".to_string() }
fn default_10() -> i64 { 10 }
fn default_3() -> i64 { 3 }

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
    pub price_per_min_uc: i64,
    pub bill_inc_s:      i64,
    pub min_bill_s:      i64,
    pub connect_fee_uc:  i64,
    pub precedence:      i64,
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
    pub price_per_min_uc: i64,
    #[serde(default = "default_60i64")]
    pub bill_inc_s:       i64,
    #[serde(default = "default_60i64")]
    pub min_bill_s:       i64,
    #[serde(default)]
    pub connect_fee_uc:   i64,
    #[serde(default)]
    pub precedence:       i64,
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
    // ===== routes =====

    pub async fn list_routes(
        &self, enabled: Option<bool>, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<Route>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(v) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if v { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM routes {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM routes {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, Route>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_route(&self, id: i64) -> Result<Option<Route>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, Route>(&fix_ph("SELECT * FROM routes WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_route(&self, c: RouteCreate) -> Result<Route, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let raw_sql = "INSERT INTO routes (name, strategy, enabled, description)
             VALUES ($1, $2, $3, $4) RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(&c.name).bind(&c.strategy).bind(c.enabled as i64).bind(&c.description)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM routes WHERE id = ?", backend);
            return sqlx::query_as::<_, Route>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, Route>(&sql)
        .bind(&c.name).bind(&c.strategy).bind(c.enabled as i64).bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_route(
        &self, id: i64, u: RouteUpdate,
    ) -> Result<Route, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(n) = u.name { idx += 1; sets.push(format!("name = ${idx}")); binds.push(n); }
        if let Some(s) = u.strategy { idx += 1; sets.push(format!("strategy = ${idx}")); binds.push(s); }
        if let Some(en) = u.enabled { idx += 1; sets.push(format!("enabled = ${idx}")); binds.push(if en { "1".into() } else { "0".into() }); }
        if let Some(d) = u.description { idx += 1; sets.push(format!("description = ${idx}")); binds.push(d); }

        if sets.is_empty() {
            return self.get_route(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match self.backend() { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let backend = self.backend();
        let raw_sql = format!("UPDATE routes SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if backend == "mysql" {
            // MySQL 不支持 UPDATE ... RETURNING：先执行再回读
            let sql = fix_ph(&strip_returning(&raw_sql), backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q.bind(id).execute(pool).await?;
            return self.get_route(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let sql = fix_ph(&raw_sql, backend);
        let mut q = sqlx::query_as::<_, Route>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_route(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM routes WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_routes(&self) -> Result<Vec<Route>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, Route>("SELECT * FROM routes WHERE enabled = 1 ORDER BY name")
            .fetch_all(pool).await
    }

    // ===== dialplan_rules =====

    pub async fn list_dialplan_rules(
        &self,
        tenant_id: Option<i64>,
        layer: Option<&str>,
        enabled: Option<bool>,
        keyword: Option<&str>,
        limit: i64,
        offset: i64,
    ) -> Result<(Vec<DialplanRule>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(t) = tenant_id {
            if t > 0 { idx += 1; clauses.push(format!("tenant_id = ${idx}")); binds.push(t.to_string()); }
        }
        if let Some(l) = layer { idx += 1; clauses.push(format!("layer = ${idx}")); binds.push(l.to_string()); }
        if let Some(en) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if en { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; let p1 = idx;
                idx += 1; let p2 = idx;
                idx += 1; let p3 = idx;
                clauses.push(format!("(profile_name LIKE ${p1} OR rule_name LIKE ${p2} OR pattern LIKE ${p3})"));
                for _ in 0..3 { binds.push(format!("%{}%", kw)); }
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM dialplan_rules {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);

        let l = idx + 1;
        let o = idx + 2;
        let rows_sql = fix_ph(&format!("SELECT * FROM dialplan_rules {where_sql} ORDER BY layer, prio, name LIMIT ${l} OFFSET ${o}"), backend);
        let mut q = sqlx::query_as::<_, DialplanRule>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_dialplan_rule(&self, id: i64) -> Result<Option<DialplanRule>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, DialplanRule>(&fix_ph("SELECT * FROM dialplan_rules WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_dialplan_rule(
        &self, c: DialplanRuleCreate,
    ) -> Result<DialplanRule, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let act = if c.action_json.is_empty() { "{}".to_string() } else { c.action_json };
        let ac = if c.app_chain.is_empty() { "[]".to_string() } else { c.app_chain };
        sqlx::query_as::<_, DialplanRule>(
            "INSERT INTO dialplan_rules
                (tenant_id, name, layer, profile_name, src_ip_cidr, match_expr, caller_match,
                 prio, strip, target, rec_action, rec_path_template, rec_fmt,
                 force_prack, force_precondition, force_timer, force_gruu,
                 sched_hangup_s, originate_call_timeout_s,
                 action_json, app_chain, enabled, description)
             VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, $17, $18, $19, $20, $21, $22, $23)
             RETURNING *"
        )
        .bind(c.tenant_id).bind(&c.name).bind(&c.layer).bind(&c.profile_name).bind(&c.src_ip_cidr)
        .bind(&c.match_expr).bind(&c.caller_match)
        .bind(c.prio).bind(c.strip).bind(&c.target).bind(c.rec_action).bind(&c.rec_path_template).bind(&c.rec_fmt)
        .bind(c.force_prack).bind(c.force_precondition).bind(c.force_timer).bind(c.force_gruu)
        .bind(c.sched_hangup_s).bind(c.originate_call_timeout_s)
        .bind(&act).bind(&ac)
        .bind(c.enabled as i64).bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_dialplan_rule(
        &self, id: i64, u: DialplanRuleUpdate,
    ) -> Result<DialplanRule, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_sr {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_ir {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_br {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_ir!("tenant_id", u.tenant_id);
        set_sr!("name", u.name.clone());
        set_sr!("layer", u.layer.clone());
        set_sr!("profile_name", u.profile_name.clone());
        set_sr!("src_ip_cidr", u.src_ip_cidr.clone());
        set_sr!("match_expr", u.match_expr.clone());
        set_sr!("caller_match", u.caller_match.clone());
        set_ir!("prio", u.prio);
        set_ir!("strip", u.strip);
        set_sr!("target", u.target.clone());
        set_ir!("rec_action", u.rec_action);  /* §16 new: recording control per rule independently */
        set_sr!("rec_path_template", u.rec_path_template.clone());  /* §18 new: optional path template */
        set_sr!("rec_fmt", u.rec_fmt.clone());  /* §19 规则级录音格式 */
        /* IMS force-override 三态字段 */
        set_ir!("force_prack", u.force_prack);
        set_ir!("force_precondition", u.force_precondition);
        set_ir!("force_timer", u.force_timer);
        set_ir!("force_gruu", u.force_gruu);
        /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override */
        set_ir!("sched_hangup_s", u.sched_hangup_s);
        set_ir!("originate_call_timeout_s", u.originate_call_timeout_s);
        set_sr!("action_json", u.action_json.clone());
        set_sr!("app_chain", u.app_chain.clone());  /* REQ-DP-APP-001 */
        set_br!("enabled", u.enabled);
        set_sr!("description", u.description.clone());

        if sets.is_empty() {
            return self.get_dialplan_rule(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE dialplan_rules SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM dialplan_rules WHERE id = ?", backend);
            return sqlx::query_as::<_, DialplanRule>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, DialplanRule>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_dialplan_rule(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM dialplan_rules WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_dialplan_rules(
        &self, layer: Option<&str>,
    ) -> Result<Vec<DialplanRule>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        let backend = self.backend();
        let rows = if let Some(l) = layer {
            sqlx::query_as::<_, DialplanRule>(&fix_ph(
                "SELECT * FROM dialplan_rules WHERE enabled = 1 AND layer = $1 \
                 ORDER BY profile_name, prio, id", backend
            )).bind(l).fetch_all(pool).await?
        } else {
            sqlx::query_as::<_, DialplanRule>(&fix_ph(
                "SELECT * FROM dialplan_rules WHERE enabled = 1 \
                 ORDER BY profile_name, prio, id", backend
            )).fetch_all(pool).await?
        };
        Ok(rows)
    }

    // ===== ai_backends CRUD =====  (2026-11-19 NEW)

    pub async fn list_ai_backends(
        &self, enabled: Option<bool>, keyword: Option<&str>,
    ) -> Result<Vec<AiBackend>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        let backend = self.backend();
        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(v) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if v { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; let p1 = idx;
                idx += 1; let p2 = idx;
                idx += 1; let p3 = idx;
                idx += 1; let p4 = idx;
                idx += 1; let p5 = idx;
                clauses.push(format!("(name LIKE ${p1} OR description LIKE ${p2} OR llm_provider LIKE ${p3} OR asr_provider LIKE ${p4} OR tts_provider LIKE ${p5})"));
                for _ in 0..5 { binds.push(format!("%{}%", kw)); }
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };
        let sql = fix_ph(&format!("SELECT * FROM ai_backends {where_sql} ORDER BY name"), backend);
        let mut q = sqlx::query_as::<_, AiBackend>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q.fetch_all(pool).await
    }

    pub async fn get_ai_backend(&self, id: i64) -> Result<Option<AiBackend>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, AiBackend>(&fix_ph("SELECT * FROM ai_backends WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn get_ai_backend_by_name(&self, name: &str) -> Result<Option<AiBackend>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, AiBackend>(&fix_ph("SELECT * FROM ai_backends WHERE name = $1", backend))
            .bind(name).fetch_optional(pool).await
    }

    pub async fn create_ai_backend(&self, c: AiBackendCreate) -> Result<AiBackend, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let raw_sql = "INSERT INTO ai_backends
            (name, description, nsb_web_url, nsb_web_token, transport, insecure,
             llm_provider, llm_api_key, llm_model, llm_endpoint,
             asr_provider, asr_addr,
             tts_provider, tts_addr,
             transfer_dest, barge_in, vad_threshold, vad_mode, record_dir,
             enabled)
         VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,$20)
         RETURNING *";

        if backend == "mysql" {
            let exec_sql = fix_ph(&strip_returning(raw_sql), backend);
            sqlx::query(&exec_sql)
                .bind(&c.name).bind(&c.description)
                .bind(&c.nsb_web_url).bind(&c.nsb_web_token)
                .bind(&c.transport).bind(c.insecure as i64)
                .bind(&c.llm_provider).bind(&c.llm_api_key)
                .bind(&c.llm_model).bind(&c.llm_endpoint)
                .bind(&c.asr_provider).bind(&c.asr_addr)
                .bind(&c.tts_provider).bind(&c.tts_addr)
                .bind(&c.transfer_dest)
                .bind(c.barge_in as i64)
                .bind(&c.vad_threshold).bind(&c.vad_mode).bind(&c.record_dir)
                .bind(c.enabled as i64)
                .execute(pool).await?;
            let row = sqlx::query_as::<_, AiBackend>(
                "SELECT * FROM ai_backends WHERE id = LAST_INSERT_ID()"
            ).fetch_one(pool).await?;
            Ok(row)
        } else {
            let exec_sql = fix_ph(raw_sql, backend);
            Ok(sqlx::query_as::<_, AiBackend>(&exec_sql)
                .bind(&c.name).bind(&c.description)
                .bind(&c.nsb_web_url).bind(&c.nsb_web_token)
                .bind(&c.transport).bind(c.insecure as i64)
                .bind(&c.llm_provider).bind(&c.llm_api_key)
                .bind(&c.llm_model).bind(&c.llm_endpoint)
                .bind(&c.asr_provider).bind(&c.asr_addr)
                .bind(&c.tts_provider).bind(&c.tts_addr)
                .bind(&c.transfer_dest)
                .bind(c.barge_in as i64)
                .bind(&c.vad_threshold).bind(&c.vad_mode).bind(&c.record_dir)
                .bind(c.enabled as i64)
                .fetch_one(pool).await?)
        }
    }

    pub async fn update_ai_backend(
        &self, id: i64, u: AiBackendUpdate,
    ) -> Result<AiBackend, sqlx::Error> {
        let pool = self.pool().ok_or(
            sqlx::Error::Configuration("NSBC_DB_DSN not set".into())
        )?;
        let backend = self.backend();
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_s {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_b {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_s!("name", u.name.clone());
        set_s!("description", u.description.clone());
        set_s!("nsb_web_url", u.nsb_web_url.clone());
        set_s!("nsb_web_token", u.nsb_web_token.clone());
        set_s!("transport", u.transport.clone());
        set_b!("insecure", u.insecure);
        set_s!("llm_provider", u.llm_provider.clone());
        set_s!("llm_api_key", u.llm_api_key.clone());
        set_s!("llm_model", u.llm_model.clone());
        set_s!("llm_endpoint", u.llm_endpoint.clone());
        set_s!("asr_provider", u.asr_provider.clone());
        set_s!("asr_addr", u.asr_addr.clone());
        set_s!("tts_provider", u.tts_provider.clone());
        set_s!("tts_addr", u.tts_addr.clone());
        set_s!("transfer_dest", u.transfer_dest.clone());
        set_b!("barge_in", u.barge_in);
        set_s!("vad_threshold", u.vad_threshold.clone());
        set_s!("vad_mode", u.vad_mode.clone());
        set_s!("record_dir", u.record_dir.clone());
        set_b!("enabled", u.enabled);

        if sets.is_empty() {
            return self.get_ai_backend(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend {
            "sqlite" => "datetime('now')",
            "postgres" => "CAST(NOW() AS TEXT)",
            _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)",
        };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw_sql = format!("UPDATE ai_backends SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));

        if backend == "mysql" {
            let exec_sql = fix_ph(&strip_returning(&raw_sql), backend);
            let mut q = sqlx::query(&exec_sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let row_sql = fix_ph("SELECT * FROM ai_backends WHERE id = $1", backend);
            let row = sqlx::query_as::<_, AiBackend>(&row_sql).bind(id).fetch_one(pool).await?;
            Ok(row)
        } else {
            let exec_sql = fix_ph(&raw_sql, backend);
            let mut q = sqlx::query_as::<_, AiBackend>(&exec_sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.fetch_one(pool).await
        }
    }

    pub async fn delete_ai_backend(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM ai_backends WHERE id = $1", backend))
            .bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    // ===== ha_groups =====

    pub async fn list_ha_groups(
        &self, enabled: Option<bool>, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<HaGroup>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(v) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if v { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };
        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM ha_groups {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM ha_groups {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, HaGroup>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_ha_group(&self, id: i64) -> Result<Option<HaGroup>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, HaGroup>(&fix_ph("SELECT * FROM ha_groups WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_ha_group(&self, c: HaGroupCreate) -> Result<HaGroup, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let raw_sql = "INSERT INTO ha_groups
                (name, enabled, peer, heartbeat_ms, failover_ms, priority,
                 evlag_warn_ms, evlag_fail_ms, cpu_warn_pct, cpu_fail_pct,
                 replica_enabled, replica_port, replica_ring_cap, replica_payload_max, replica_lag_warn, replica_full_resync_interval,
                 bfd_enabled, bfd_local_disc, bfd_tx_interval, bfd_rx_interval, bfd_detect_mult,
                 hitless_enabled, hitless_shm_prefix, hitless_freeze_ms, hitless_timeout_ms,
                 state, description)
             VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,$20,$21,$22,$23,$24,$25,$26,$27)
             RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(&c.name).bind(c.enabled as i64).bind(&c.peer)
                .bind(c.heartbeat_ms).bind(c.failover_ms).bind(c.priority)
                .bind(c.evlag_warn_ms).bind(c.evlag_fail_ms).bind(c.cpu_warn_pct).bind(c.cpu_fail_pct)
                .bind(c.replica_enabled as i64).bind(c.replica_port).bind(c.replica_ring_cap).bind(c.replica_payload_max).bind(c.replica_lag_warn).bind(c.replica_full_resync_interval)
                .bind(c.bfd_enabled as i64).bind(c.bfd_local_disc).bind(c.bfd_tx_interval).bind(c.bfd_rx_interval).bind(c.bfd_detect_mult)
                .bind(c.hitless_enabled as i64).bind(&c.hitless_shm_prefix).bind(c.hitless_freeze_ms).bind(c.hitless_timeout_ms)
                .bind(&c.state).bind(&c.description)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM ha_groups WHERE id = ?", backend);
            return sqlx::query_as::<_, HaGroup>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, HaGroup>(&sql)
        .bind(&c.name).bind(c.enabled as i64).bind(&c.peer)
        .bind(c.heartbeat_ms).bind(c.failover_ms).bind(c.priority)
        .bind(c.evlag_warn_ms).bind(c.evlag_fail_ms).bind(c.cpu_warn_pct).bind(c.cpu_fail_pct)
        .bind(c.replica_enabled as i64).bind(c.replica_port).bind(c.replica_ring_cap).bind(c.replica_payload_max).bind(c.replica_lag_warn).bind(c.replica_full_resync_interval)
        .bind(c.bfd_enabled as i64).bind(c.bfd_local_disc).bind(c.bfd_tx_interval).bind(c.bfd_rx_interval).bind(c.bfd_detect_mult)
        .bind(c.hitless_enabled as i64).bind(&c.hitless_shm_prefix).bind(c.hitless_freeze_ms).bind(c.hitless_timeout_ms)
        .bind(&c.state).bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_ha_group(&self, id: i64, u: HaGroupUpdate) -> Result<HaGroup, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_sr {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_ir {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_br {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_br!("enabled", u.enabled);
        set_sr!("peer", u.peer.clone());
        set_ir!("heartbeat_ms", u.heartbeat_ms);
        set_ir!("failover_ms", u.failover_ms);
        set_ir!("priority", u.priority);
        set_ir!("evlag_warn_ms", u.evlag_warn_ms);
        set_ir!("evlag_fail_ms", u.evlag_fail_ms);
        set_ir!("cpu_warn_pct", u.cpu_warn_pct);
        set_ir!("cpu_fail_pct", u.cpu_fail_pct);
        set_br!("replica_enabled", u.replica_enabled);
        set_ir!("replica_port", u.replica_port);
        set_ir!("replica_ring_cap", u.replica_ring_cap);
        set_ir!("replica_payload_max", u.replica_payload_max);
        set_ir!("replica_lag_warn", u.replica_lag_warn);
        set_ir!("replica_full_resync_interval", u.replica_full_resync_interval);
        set_br!("bfd_enabled", u.bfd_enabled);
        set_ir!("bfd_local_disc", u.bfd_local_disc);
        set_ir!("bfd_tx_interval", u.bfd_tx_interval);
        set_ir!("bfd_rx_interval", u.bfd_rx_interval);
        set_ir!("bfd_detect_mult", u.bfd_detect_mult);
        set_br!("hitless_enabled", u.hitless_enabled);
        set_sr!("hitless_shm_prefix", u.hitless_shm_prefix.clone());
        set_ir!("hitless_freeze_ms", u.hitless_freeze_ms);
        set_ir!("hitless_timeout_ms", u.hitless_timeout_ms);
        set_sr!("state", u.state.clone());
        set_sr!("description", u.description.clone());

        if sets.is_empty() {
            return self.get_ha_group(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE ha_groups SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM ha_groups WHERE id = ?", backend);
            return sqlx::query_as::<_, HaGroup>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, HaGroup>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_ha_group(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM ha_groups WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_ha_groups(&self) -> Result<Vec<HaGroup>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, HaGroup>("SELECT * FROM ha_groups WHERE enabled = 1 ORDER BY name")
            .fetch_all(pool).await
    }

    // ===== time_groups =====

    pub async fn list_time_groups(
        &self, enabled: Option<bool>, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<TimeGroup>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(v) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if v { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM time_groups {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM time_groups {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, TimeGroup>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_time_group(&self, id: i64) -> Result<Option<TimeGroup>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, TimeGroup>(&fix_ph("SELECT * FROM time_groups WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_time_group(&self, c: TimeGroupCreate) -> Result<TimeGroup, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let tr = if c.time_ranges.is_empty() { "[]".to_string() } else { c.time_ranges };
        let raw_sql = "INSERT INTO time_groups (name, enabled, time_ranges, fallback_to, description)
             VALUES ($1, $2, $3, $4, $5) RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(&c.name).bind(c.enabled as i64).bind(&tr).bind(&c.fallback_to).bind(&c.description)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM time_groups WHERE id = ?", backend);
            return sqlx::query_as::<_, TimeGroup>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, TimeGroup>(&sql)
        .bind(&c.name).bind(c.enabled as i64).bind(&tr).bind(&c.fallback_to).bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_time_group(&self, id: i64, u: TimeGroupUpdate) -> Result<TimeGroup, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_sr_ {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_br_ {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_br_!("enabled", u.enabled);
        set_sr_!("time_ranges", u.time_ranges.clone());
        set_sr_!("fallback_to", u.fallback_to.clone());
        set_sr_!("description", u.description.clone());

        if sets.is_empty() {
            return self.get_time_group(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE time_groups SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM time_groups WHERE id = ?", backend);
            return sqlx::query_as::<_, TimeGroup>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, TimeGroup>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_time_group(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM time_groups WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_time_groups(&self) -> Result<Vec<TimeGroup>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, TimeGroup>("SELECT * FROM time_groups WHERE enabled = 1 ORDER BY name")
            .fetch_all(pool).await
    }

    // ===== queues =====

    pub async fn list_queues(
        &self, tenant_id: Option<i64>, enabled: Option<bool>, keyword: Option<&str>,
        limit: i64, offset: i64,
    ) -> Result<(Vec<Queue>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(t) = tenant_id {
            if t > 0 { idx += 1; clauses.push(format!("tenant_id = ${idx}")); binds.push(t.to_string()); }
        }
        if let Some(en) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if en { "1".to_string() } else { "0".to_string() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM queues {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM queues {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, Queue>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_queue(&self, id: i64) -> Result<Option<Queue>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, Queue>(&fix_ph("SELECT * FROM queues WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_queue(&self, c: QueueCreate) -> Result<Queue, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let members = if c.members_json.is_empty() { "[]".to_string() } else { c.members_json };
        let raw_sql = "INSERT INTO queues (tenant_id, name, enabled, ring_strategy, max_wait_sec, wrap_time_s, require_skill, overflow, moh_sound, members_json, description)
             VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11) RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(c.tenant_id).bind(&c.name).bind(c.enabled as i64).bind(&c.ring_strategy)
                .bind(c.max_wait_sec).bind(c.wrap_time_s).bind(&c.require_skill).bind(&c.overflow)
                .bind(&c.moh_sound).bind(&members).bind(&c.description)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM queues WHERE id = ?", backend);
            return sqlx::query_as::<_, Queue>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, Queue>(&sql)
        .bind(c.tenant_id).bind(&c.name).bind(c.enabled as i64).bind(&c.ring_strategy)
        .bind(c.max_wait_sec).bind(c.wrap_time_s).bind(&c.require_skill).bind(&c.overflow)
        .bind(&c.moh_sound).bind(&members).bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_queue(&self, id: i64, u: QueueUpdate) -> Result<Queue, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_srq {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_iq {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_bq {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_bq!("enabled", u.enabled);
        set_srq!("ring_strategy", u.ring_strategy.clone());
        set_iq!("max_wait_sec", u.max_wait_sec);
        set_iq!("wrap_time_s", u.wrap_time_s);
        set_srq!("require_skill", u.require_skill.clone());
        set_srq!("overflow", u.overflow.clone());
        set_srq!("moh_sound", u.moh_sound.clone());
        set_srq!("members_json", u.members_json.clone());
        set_srq!("description", u.description.clone());

        if sets.is_empty() {
            return self.get_queue(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE queues SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM queues WHERE id = ?", backend);
            return sqlx::query_as::<_, Queue>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, Queue>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_queue(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM queues WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    /// List all enabled queues (for C side reload). Also JOINs tenants table to get tenant_name,
    /// because C side queue_table_reload_json matches on tenant_name string (SIP realm),
    /// cannot use tenant_id numeric string.
    pub async fn list_enabled_queues(&self) -> Result<Vec<(Queue, String)>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        // Use LEFT JOIN approach to handle deleted tenants (fallback uses tenant_id numeric string)
        // sqlx::query_as does not support tuples with Option<T>; use manual Fetch then assemble
        let rows: Vec<Queue> = sqlx::query_as::<_, Queue>(
            "SELECT q.* FROM queues q WHERE q.enabled = 1 ORDER BY q.name"
        ).fetch_all(pool).await?;
        // Batch fetch tenant_id -> tenant_name mapping
        let tenant_ids: Vec<i64> = rows.iter().map(|q| q.tenant_id).collect();
        let mut map: std::collections::HashMap<i64, String> = std::collections::HashMap::new();
        if !tenant_ids.is_empty() {
            // Use individual lookups to fetch tenant_name (multi-backend param placeholders all use $1 binding per slice entry)
            // Simple approach: query each one separately (queue count is typically <100, O(n) acceptable)
            for tid in &tenant_ids {
                if map.contains_key(tid) { continue; }
                let name: Option<String> = sqlx::query_scalar(&fix_ph(
                    "SELECT tenant_name FROM tenants WHERE id = $1",
                    self.backend(),
                ))
                    .bind(tid).fetch_optional(pool).await.unwrap_or(None);
                let tn = name.unwrap_or_else(|| format!("{}", tid));
                map.insert(*tid, tn);
            }
        }
        Ok(rows.into_iter().map(|q| {
            let tn = map.get(&q.tenant_id).cloned().unwrap_or_else(|| format!("{}", q.tenant_id));
            (q, tn)
        }).collect())
    }

    // ===== ivr_menus =====

    pub async fn list_ivr_menus(
        &self, enabled: Option<bool>, tenant_id: Option<i64>,
        keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<IvrMenu>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);
        let mut where_parts: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        if let Some(v) = enabled {
            where_parts.push("enabled = $1".to_string());
            binds.push(if v { "1".to_string() } else { "0".to_string() });
        }
        if let Some(tid) = tenant_id {
            let ph = format!("${}", binds.len() + 1);
            where_parts.push(format!("tenant_id = {ph}"));
            binds.push(tid.to_string());
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                where_parts.push(format!("name LIKE ${}", binds.len() + 1));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if where_parts.is_empty() { String::new() } else { format!("WHERE {}", where_parts.join(" AND ")) };
        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM ivr_menus {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total: i64 = cq.fetch_one(pool).await?;
        let rows_sql = fix_ph(&format!("SELECT * FROM ivr_menus {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, IvrMenu>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_ivr_menu(&self, id: i64) -> Result<Option<IvrMenu>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, IvrMenu>(&fix_ph("SELECT * FROM ivr_menus WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_ivr_menu(&self, c: IvrMenuCreate) -> Result<IvrMenu, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let opts = if c.options_json.is_empty() { "[]".to_string() } else { c.options_json };
        let nodes = if c.nodes_json.is_empty() { default_ivr_nodes_json() } else { c.nodes_json };
        let raw_sql = "INSERT INTO ivr_menus
                (tenant_id, name, enabled, entry_node, nodes_json, prompt_audio, invalid_audio,
                 timeout_sec, max_attempts, options_json, timeout_target, invalid_target, description)
             VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13)
             RETURNING *";
        if is_mysql {
            let plain_sql = strip_returning(raw_sql);
            let sql = fix_ph(&plain_sql, backend);
            let res = sqlx::query(&sql)
                .bind(c.tenant_id).bind(&c.name).bind(c.enabled as i64)
                .bind(&c.entry_node).bind(&nodes)
                .bind(&c.prompt_audio).bind(&c.invalid_audio)
                .bind(c.timeout_sec).bind(c.max_attempts)
                .bind(&opts).bind(&c.timeout_target).bind(&c.invalid_target)
                .bind(&c.description)
                .execute(pool).await?;
            let id = res.last_insert_id();
            let pick_sql = fix_ph("SELECT * FROM ivr_menus WHERE id = ?", backend);
            return sqlx::query_as::<_, IvrMenu>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(raw_sql, backend);
        sqlx::query_as::<_, IvrMenu>(&sql)
        .bind(c.tenant_id).bind(&c.name).bind(c.enabled as i64)
        .bind(&c.entry_node).bind(&nodes)
        .bind(&c.prompt_audio).bind(&c.invalid_audio)
        .bind(c.timeout_sec).bind(c.max_attempts)
        .bind(&opts).bind(&c.timeout_target).bind(&c.invalid_target)
        .bind(&c.description)
        .fetch_one(pool).await
    }

    pub async fn update_ivr_menu(&self, id: i64, u: IvrMenuUpdate) -> Result<IvrMenu, sqlx::Error> {
        let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();
        let is_mysql = backend == "mysql";
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        macro_rules! set_siv {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = ${idx}", $col)); binds.push(v); }
            }};
        }
        macro_rules! set_iiv {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_biv {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { idx += 1; sets.push(format!("{} = CAST(${idx} AS INTEGER)", $col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_biv!("enabled", u.enabled);
        set_siv!("entry_node", u.entry_node.clone());
        set_siv!("nodes_json", u.nodes_json.clone());
        set_siv!("prompt_audio", u.prompt_audio.clone());
        set_siv!("invalid_audio", u.invalid_audio.clone());
        set_iiv!("timeout_sec", u.timeout_sec);
        set_iiv!("max_attempts", u.max_attempts);
        set_siv!("options_json", u.options_json.clone());
        set_siv!("timeout_target", u.timeout_target.clone());
        set_siv!("invalid_target", u.invalid_target.clone());
        set_siv!("description", u.description.clone());

        if sets.is_empty() {
            return self.get_ivr_menu(id).await.and_then(|r| r.ok_or_else(|| sqlx::Error::RowNotFound));
        }
        let ts = match backend { "sqlite" => "datetime('now')", "postgres" => "CAST(NOW() AS TEXT)", _ => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)" };
        sets.push(format!("updated_at = {ts}"));
        let where_idx = idx + 1;
        let raw = format!("UPDATE ivr_menus SET {} WHERE id = ${where_idx} RETURNING *", sets.join(", "));
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM ivr_menus WHERE id = ?", backend);
            return sqlx::query_as::<_, IvrMenu>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, IvrMenu>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_ivr_menu(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM ivr_menus WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_ivr_menus(&self) -> Result<Vec<IvrMenu>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, IvrMenu>("SELECT * FROM ivr_menus WHERE enabled = 1 ORDER BY name")
            .fetch_all(pool).await
    }

    // ===== sip_profiles =====

    pub async fn list_sip_profiles(
        &self, enabled: Option<bool>, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<SipProfile>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(v) = enabled {
            idx += 1; clauses.push(format!("enabled = ${idx}"));
            binds.push(if v { "1".into() } else { "0".into() });
        }
        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; clauses.push(format!("name LIKE ${idx}"));
                binds.push(format!("%{}%", kw));
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM sip_profiles {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM sip_profiles {where_sql} ORDER BY name LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, SipProfile>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_sip_profile(&self, id: i64) -> Result<Option<SipProfile>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, SipProfile>(&fix_ph(
            "SELECT * FROM sip_profiles WHERE id = ?", backend
        )).bind(id).fetch_optional(pool).await
    }

    pub async fn create_sip_profile(
        &self, c: SipProfileCreate,
    ) -> Result<SipProfile, sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Err(sqlx::Error::AnyDriverError("DB not configured".into()));
        };
        let backend = self.backend();
        let default = SipProfileCreate {
            name: c.name,
            enabled: c.enabled.or(Some(true)),
            sip_ip: c.sip_ip.or_else(|| Some("0.0.0.0".into())),
            external_sip_ip: c.external_sip_ip.or_else(|| Some("".into())),
            rtp_ip: c.rtp_ip.or_else(|| Some("0.0.0.0".into())),
            external_rtp_ip: c.external_rtp_ip.or_else(|| Some("".into())),
            sip_udp_port: c.sip_udp_port.or(Some(5060)),
            sip_tcp_port: c.sip_tcp_port.or(Some(5060)),
            sip_tls_port: c.sip_tls_port.or(Some(5061)),
            enable_udp: c.enable_udp.or(Some(true)),
            enable_tcp: c.enable_tcp.or(Some(true)),
            enable_tls: c.enable_tls.or(Some(false)),
            rtp_port_start: c.rtp_port_start.or(Some(10000)),
            rtp_port_end: c.rtp_port_end.or(Some(59999)),
            enable_prack: c.enable_prack.or(Some(false)),
            enable_update: c.enable_update.or(Some(true)),
            enable_t140: c.enable_t140.or(Some(false)),
            /* 3GPP IMS：默认全关——需要 IMS 的客户显式开，普通中继场景保持原样 */
            enable_precondition: c.enable_precondition.or(Some(false)),
            enable_timer: c.enable_timer.or(Some(false)),
            enable_gruu: c.enable_gruu.or(Some(false)),
            dtmf_mode: c.dtmf_mode.or_else(|| Some("rfc4733".into())),
            realm: c.realm.or_else(|| Some("nsbc.local".into())),
            auth_calls: c.auth_calls.or(Some(true)),
            ip_whitelist: c.ip_whitelist.or_else(|| Some("".into())),
            ip_blacklist: c.ip_blacklist.or_else(|| Some("".into())),
            description: c.description.or_else(|| Some("".into())),
        };
        let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
        let sql = fix_ph(&format!(
            "INSERT INTO sip_profiles \
             (name, enabled, sip_ip, external_sip_ip, rtp_ip, external_rtp_ip, \
              sip_udp_port, sip_tcp_port, sip_tls_port, enable_udp, enable_tcp, enable_tls, \
              rtp_port_start, rtp_port_end, enable_prack, enable_update, enable_t140, \
              enable_precondition, enable_timer, enable_gruu, \
              dtmf_mode, realm, \
              auth_calls, ip_whitelist, ip_blacklist, description, created_at, updated_at) \
             VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, {ts}, {ts})"
        ), backend);
        let res = sqlx::query(&sql)
            .bind(&default.name)
            .bind(i64::from(default.enabled.unwrap_or(true)))
            .bind(&default.sip_ip.unwrap())
            .bind(&default.external_sip_ip.unwrap())
            .bind(&default.rtp_ip.unwrap())
            .bind(&default.external_rtp_ip.unwrap())
            .bind(default.sip_udp_port.unwrap_or(5060))
            .bind(default.sip_tcp_port.unwrap_or(5060))
            .bind(default.sip_tls_port.unwrap_or(5061))
            .bind(i64::from(default.enable_udp.unwrap_or(true)))
            .bind(i64::from(default.enable_tcp.unwrap_or(true)))
            .bind(i64::from(default.enable_tls.unwrap_or(false)))
            .bind(default.rtp_port_start.unwrap_or(10000))
            .bind(default.rtp_port_end.unwrap_or(59999))
            .bind(i64::from(default.enable_prack.unwrap_or(false)))
            .bind(i64::from(default.enable_update.unwrap_or(true)))
            .bind(i64::from(default.enable_t140.unwrap_or(false)))
            .bind(i64::from(default.enable_precondition.unwrap_or(false)))
            .bind(i64::from(default.enable_timer.unwrap_or(false)))
            .bind(i64::from(default.enable_gruu.unwrap_or(false)))
            .bind(&default.dtmf_mode.unwrap())
            .bind(&default.realm.unwrap())
            .bind(i64::from(default.auth_calls.unwrap_or(true)))
            .bind(&default.ip_whitelist.unwrap())
            .bind(&default.ip_blacklist.unwrap())
            .bind(&default.description.unwrap())
            .execute(pool).await?;
        let id = res.last_insert_id();
        sqlx::query_as::<_, SipProfile>(&fix_ph(
            "SELECT * FROM sip_profiles WHERE id = ?", backend
        )).bind(id).fetch_one(pool).await
    }

    pub async fn update_sip_profile(
        &self, id: i64, u: SipProfileUpdate,
    ) -> Result<SipProfile, sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Err(sqlx::Error::Configuration("DB not configured".into()));
        };
        let backend = self.backend();
        let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();

        macro_rules! set_s {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { sets.push(format!("{col} = ?", col=$col)); binds.push(v); }
            }};
        }
        macro_rules! set_i {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { sets.push(format!("{col} = CAST(? AS INTEGER)", col=$col)); binds.push(v.to_string()); }
            }};
        }
        macro_rules! set_b {
            ($col:expr, $val:expr) => {{
                if let Some(v) = $val { sets.push(format!("{col} = CAST(? AS INTEGER)", col=$col)); binds.push(if v { "1".into() } else { "0".into() }); }
            }};
        }

        set_s!("name", u.name);
        set_b!("enabled", u.enabled);
        set_s!("sip_ip", u.sip_ip);
        set_s!("external_sip_ip", u.external_sip_ip);
        set_s!("rtp_ip", u.rtp_ip);
        set_s!("external_rtp_ip", u.external_rtp_ip);
        set_i!("sip_udp_port", u.sip_udp_port);
        set_i!("sip_tcp_port", u.sip_tcp_port);
        set_i!("sip_tls_port", u.sip_tls_port);
        set_b!("enable_udp", u.enable_udp);
        set_b!("enable_tcp", u.enable_tcp);
        set_b!("enable_tls", u.enable_tls);
        set_i!("rtp_port_start", u.rtp_port_start);
        set_i!("rtp_port_end", u.rtp_port_end);
        set_b!("enable_prack", u.enable_prack);
        set_b!("enable_update", u.enable_update);
        set_b!("enable_t140", u.enable_t140);
        /* 3GPP IMS 协议特性开关（与 C 端 sip_profile_t 1:1 对齐） */
        set_b!("enable_precondition", u.enable_precondition);
        set_b!("enable_timer", u.enable_timer);
        set_b!("enable_gruu", u.enable_gruu);
        set_s!("dtmf_mode", u.dtmf_mode);
        set_s!("realm", u.realm);
        set_b!("auth_calls", u.auth_calls);
        set_s!("ip_whitelist", u.ip_whitelist);
        set_s!("ip_blacklist", u.ip_blacklist);
        set_s!("description", u.description);

        if sets.is_empty() {
            return self.get_sip_profile(id).await.and_then(|r| r.ok_or(sqlx::Error::RowNotFound));
        }
        sets.push(format!("updated_at = {ts}"));
        let raw = format!("UPDATE sip_profiles SET {} WHERE id = ? RETURNING *", sets.join(", "));
        let is_mysql = backend == "mysql";
        if is_mysql {
            let plain_sql = strip_returning(&raw);
            let sql = fix_ph(&plain_sql, backend);
            let mut q = sqlx::query(&sql);
            for b in &binds { q = q.bind(b.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM sip_profiles WHERE id = ?", backend);
            return sqlx::query_as::<_, SipProfile>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw, backend);
        let mut q = sqlx::query_as::<_, SipProfile>(&sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    pub async fn delete_sip_profile(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph(
            "DELETE FROM sip_profiles WHERE id = ?", backend
        )).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }

    pub async fn list_enabled_sip_profiles(&self) -> Result<Vec<SipProfile>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(Vec::new()); };
        sqlx::query_as::<_, SipProfile>("SELECT * FROM sip_profiles WHERE enabled = 1 ORDER BY name")
            .fetch_all(pool).await
    }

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
    let sql_with_ret = "INSERT INTO rate_tables (prefix, name, price_per_min_uc, connect_fee_uc, bill_inc_s, min_bill_s, initial_s, enabled, description) VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9) RETURNING *";
    let is_mysql = backend == "mysql";
    if is_mysql {
        let plain_sql = strip_returning(sql_with_ret);
        let sql = fix_ph(&plain_sql, backend);
        sqlx::query(&sql)
            .bind(&c.prefix)
            .bind(&c.name)
            .bind(c.price_per_min_uc)
            .bind(c.connect_fee_uc)
            .bind(c.bill_inc_s)
            .bind(c.min_bill_s)
            .bind(c.initial_s)
            .bind(c.enabled as i64)
            .bind(&c.description)
            .execute(pool).await?;
        let pick_sql = fix_ph("SELECT * FROM rate_tables WHERE id = LAST_INSERT_ID()", backend);
        return sqlx::query_as::<_, RateTable>(&pick_sql).fetch_one(pool).await;
    }
    sqlx::query_as::<_, RateTable>(&fix_ph(sql_with_ret, backend))
    .bind(&c.prefix)
    .bind(&c.name)
    .bind(c.price_per_min_uc)
    .bind(c.connect_fee_uc)
    .bind(c.bill_inc_s)
    .bind(c.min_bill_s)
    .bind(c.initial_s)
    .bind(c.enabled as i64)
    .bind(&c.description)
    .fetch_one(pool).await
}

pub async fn update_rate(&self, id: i64, u: RateTableUpdate) -> Result<RateTable, sqlx::Error> {
    let Some(pool) = self.pool() else { return Err(sqlx::Error::RowNotFound); };
    let backend = self.backend();
    let mut binds: Vec<(&str, String)> = Vec::new();
    if let Some(ref v) = u.prefix { binds.push(("prefix", v.clone())); }
    if let Some(ref v) = u.name { binds.push(("name", v.clone())); }
    if let Some(v) = u.price_per_min_uc { binds.push(("price_per_min_uc", v.to_string())); }
    if let Some(v) = u.connect_fee_uc { binds.push(("connect_fee_uc", v.to_string())); }
    if let Some(v) = u.bill_inc_s { binds.push(("bill_inc_s", v.to_string())); }
    if let Some(v) = u.min_bill_s { binds.push(("min_bill_s", v.to_string())); }
    if let Some(v) = u.initial_s { binds.push(("initial_s", v.to_string())); }
    if let Some(v) = u.enabled { binds.push(("enabled", (v as i64).to_string())); }
    if let Some(ref v) = u.description { binds.push(("description", v.clone())); }
    if binds.is_empty() { return Err(sqlx::Error::RowNotFound); }
    // Distinguish by column type: integer columns need CAST (pg strict types do not accept text params for integer columns), text columns use $n directly
    let sets: Vec<String> = binds.iter().enumerate().map(|(i, (k, _))| {
        if matches!(*k, "enabled" | "price_per_min_uc" | "connect_fee_uc" | "bill_inc_s" | "min_bill_s" | "initial_s") {
            format!("{} = CAST(${} AS INTEGER)", k, i + 1)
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
         tier_min_sec, tier_max_sec, price_per_min_uc, bill_inc_s, min_bill_s,
         connect_fee_uc, precedence)
        VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14)
        RETURNING *";
    if is_mysql {
        let plain_sql = strip_returning(raw_sql);
        let sql = fix_ph(&plain_sql, backend);
        sqlx::query(&sql)
            .bind(c.plan_id).bind(&c.prefix).bind(c.trunk_id)
            .bind(c.enabled as i64).bind(&c.time_from).bind(&c.time_to).bind(&c.weekdays)
            .bind(c.tier_min_sec).bind(c.tier_max_sec).bind(c.price_per_min_uc)
            .bind(c.bill_inc_s).bind(c.min_bill_s).bind(c.connect_fee_uc).bind(c.precedence)
            .execute(pool).await?;
        let pick_sql = fix_ph("SELECT * FROM rate_plan_entries WHERE id = LAST_INSERT_ID()", backend);
        return sqlx::query_as::<_, RatePlanEntry>(&pick_sql).fetch_one(pool).await;
    }
    let sql = fix_ph(raw_sql, backend);
    sqlx::query_as::<_, RatePlanEntry>(&sql)
        .bind(c.plan_id).bind(&c.prefix).bind(c.trunk_id)
        .bind(c.enabled as i64).bind(&c.time_from).bind(&c.time_to).bind(&c.weekdays)
        .bind(c.tier_min_sec).bind(c.tier_max_sec).bind(c.price_per_min_uc)
        .bind(c.bill_inc_s).bind(c.min_bill_s).bind(c.connect_fee_uc).bind(c.precedence)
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

/// Account topup: increment balance, write ledger entry.
pub async fn account_topup(&self, account_id: i64, delta_uc: i64, operator: Option<&str>, remark: Option<&str>) -> Result<Account, sqlx::Error> {
    let pool = self.pool().ok_or(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
    let backend = self.backend();
    let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };

    // Fetch current balance for ledger
    let acct = self.get_account(account_id).await?.ok_or(sqlx::Error::RowNotFound)?;
    let new_balance = acct.balance_uc + delta_uc;

    // Update account
    let is_mysql = backend == "mysql";
    let update_sql_raw = format!(
        "UPDATE accounts SET balance_uc = balance_uc + $1, updated_at = {ts} WHERE id = $2 RETURNING *"
    );
    let account: Account = if is_mysql {
        let plain = fix_ph(&strip_returning(&update_sql_raw), backend);
        sqlx::query(&plain).bind(delta_uc).bind(account_id).execute(pool).await?;
        let pick = fix_ph("SELECT * FROM accounts WHERE id = $1", backend);
        sqlx::query_as::<_, Account>(&pick).bind(account_id).fetch_one(pool).await?
    } else {
        let sql = fix_ph(&update_sql_raw, backend);
        sqlx::query_as::<_, Account>(&sql).bind(delta_uc).bind(account_id).fetch_one(pool).await?
    };

    // Insert ledger entry
    let tx_type = if delta_uc >= 0 { "topup" } else { "credit_adjust" };
    let tx_sql = fix_ph(
        "INSERT INTO billing_transactions (account_id, call_id, tx_type, amount_uc, balance_after_uc, operator, remark) VALUES ($1, NULL, $2, $3, $4, $5, $6)",
        backend
    );
    sqlx::query(&tx_sql)
        .bind(account_id).bind(tx_type).bind(delta_uc).bind(new_balance)
        .bind(operator).bind(remark)
        .execute(pool).await?;

    Ok(account)
}

/// Settle call billing: deduct from balance, write ledger entry — atomically and idempotently.
pub async fn settle_billing(&self, account_id: i64, call_id: &str, charge_uc: i64, remark: Option<&str>) -> Result<(), sqlx::Error> {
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
    let dup_sql = fix_ph(
        "SELECT COUNT(*) FROM billing_transactions WHERE account_id = $1 AND call_id = $2",
        backend,
    );
    let existing: i64 = sqlx::query_scalar::<_, i64>(&dup_sql)
        .bind(account_id)
        .bind(call_id)
        .fetch_one(&mut *tx)
        .await?;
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
            "INSERT IGNORE INTO billing_transactions (account_id, call_id, tx_type, amount_uc, balance_after_uc, operator, remark) VALUES ($1, $2, 'call_charge', $3, $4, NULL, $5)",
            backend,
        ),
        _ => fix_ph(
            "INSERT INTO billing_transactions (account_id, call_id, tx_type, amount_uc, balance_after_uc, operator, remark) VALUES ($1, $2, 'call_charge', $3, $4, NULL, $5) ON CONFLICT DO NOTHING",
            backend,
        ),
    };
    let ins = sqlx::query(&tx_sql)
        .bind(account_id).bind(call_id).bind(-charge_uc).bind(new_balance).bind(remark)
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
        let sql_with_ret = "INSERT INTO accounts (tenant_id, account_key, balance_uc, credit_limit_uc, description, account_type, rate_plan_id, low_threshold_uc) VALUES ($1, $2, $3, $4, $5, $6, $7, $8) RETURNING *";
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

pub async fn update_account(&self, id: i64, description: &str, credit_limit_uc: i64) -> Result<Option<Account>, sqlx::Error> {
    let Some(pool) = self.pool() else { return Ok(None); };
    let backend = self.backend();
    let ts = match backend { "postgres" => "CAST(NOW() AS TEXT)", "mysql" => "CAST(CURRENT_TIMESTAMP(3) AS CHAR)", _ => "datetime('now')" };
    let raw_sql = format!(
        "UPDATE accounts SET description = $1, credit_limit_uc = $2, updated_at = {ts} WHERE id = $3 RETURNING *"
    );
    if backend == "mysql" {
        // MySQL 不支持 UPDATE ... RETURNING：先执行再回读
        let sql = fix_ph(&strip_returning(&raw_sql), backend);
        sqlx::query(&sql)
            .bind(description)
            .bind(credit_limit_uc)
            .bind(id)
            .execute(pool).await?;
        return self.get_account(id).await;
    }
    sqlx::query_as::<_, Account>(&fix_ph(&raw_sql, backend))
        .bind(description)
        .bind(credit_limit_uc)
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

// ==================== Tenants (REQ-TENANT-001) ====================

#[derive(Debug, Clone, serde::Serialize, serde::Deserialize, sqlx::FromRow)]
pub struct Tenant {
    pub id:             i64,
    pub tenant_name:    String,
    pub description:    String,
    #[serde(serialize_with = "bool_i64::serialize")]
    pub enabled:        i64,
    pub match_domain:   String,
    pub match_did_prefix: String,
    pub match_trunk:    String,
    pub created_at:     String,
    pub updated_at:     String,
}

#[derive(Debug, Clone, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TenantCreate {
    pub tenant_name:    String,
    #[serde(default)] pub description: String,
    #[serde(default = "default_true_i64")] pub enabled: i64,
    #[serde(default)] pub match_domain: String,
    #[serde(default)] pub match_did_prefix: String,
    #[serde(default)] pub match_trunk: String,
}
fn default_true_i64() -> i64 { 1 }

#[derive(Debug, Clone, Default, serde::Deserialize)]
#[serde(deny_unknown_fields)]
pub struct TenantUpdate {
    pub tenant_name:      Option<String>,
    pub description:      Option<String>,
    pub enabled:          Option<bool>,
    pub match_domain:     Option<String>,
    pub match_did_prefix: Option<String>,
    pub match_trunk:      Option<String>,
}

impl Db {
    pub async fn list_tenants(
        &self, keyword: Option<&str>, limit: i64, offset: i64,
    ) -> Result<(Vec<Tenant>, i64), sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok((Vec::new(), 0)); };
        let backend = self.backend();
        let limit = limit.clamp(1, 500);
        let offset = offset.max(0);

        let mut clauses: Vec<String> = Vec::new();
        let mut binds: Vec<String> = Vec::new();
        let mut idx: u32 = 0;

        if let Some(kw) = keyword {
            let kw = kw.trim();
            if !kw.is_empty() {
                idx += 1; let p1 = idx;
                idx += 1; let p2 = idx;
                clauses.push(format!("tenant_name LIKE ${p1} OR description LIKE ${p2}"));
                for _ in 0..2 { binds.push(format!("%{}%", kw)); }
            }
        }
        let where_sql = if clauses.is_empty() { String::new() } else { "WHERE ".to_string() + &clauses.join(" AND ") };

        let count_sql = fix_ph(&format!("SELECT COUNT(*) FROM tenants {where_sql}"), backend);
        let mut cq = sqlx::query_scalar::<_, i64>(&count_sql);
        for b in &binds { cq = cq.bind(b.as_str()); }
        let total = cq.fetch_one(pool).await.unwrap_or(0);
        let rows_sql = fix_ph(&format!("SELECT * FROM tenants {where_sql} ORDER BY id LIMIT ${} OFFSET ${}",
            binds.len() + 1, binds.len() + 2), backend);
        let mut q = sqlx::query_as::<_, Tenant>(&rows_sql);
        for b in &binds { q = q.bind(b.as_str()); }
        q = q.bind(limit).bind(offset);
        let rows = q.fetch_all(pool).await?;
        Ok((rows, total))
    }

    pub async fn get_tenant(&self, id: i64) -> Result<Option<Tenant>, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(None); };
        let backend = self.backend();
        sqlx::query_as::<_, Tenant>(&fix_ph("SELECT * FROM tenants WHERE id = $1", backend))
            .bind(id).fetch_optional(pool).await
    }

    pub async fn create_tenant(&self, c: TenantCreate) -> Result<Tenant, sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Err(sqlx::Error::Configuration("NSBC_DB_DSN not set".into()));
        };
        let backend = self.backend();
        let sql_with_ret = "INSERT INTO tenants (tenant_name, description, enabled, match_domain, match_did_prefix, match_trunk) VALUES ($1, $2, $3, $4, $5, $6) RETURNING *";
        let is_mysql = backend == "mysql";
        if is_mysql {
            let sql = fix_ph(&strip_returning(sql_with_ret), backend);
            sqlx::query(&sql)
                .bind(&c.tenant_name)
                .bind(&c.description)
                .bind(c.enabled)
                .bind(&c.match_domain)
                .bind(&c.match_did_prefix)
                .bind(&c.match_trunk)
                .execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM tenants WHERE id = LAST_INSERT_ID()", backend);
            return sqlx::query_as::<_, Tenant>(&pick_sql).fetch_one(pool).await;
        }
        sqlx::query_as::<_, Tenant>(&fix_ph(sql_with_ret, backend))
        .bind(&c.tenant_name)
        .bind(&c.description)
        .bind(c.enabled)
        .bind(&c.match_domain)
        .bind(&c.match_did_prefix)
        .bind(&c.match_trunk)
        .fetch_one(pool).await
    }

    pub async fn update_tenant(&self, id: i64, u: TenantUpdate) -> Result<Tenant, sqlx::Error> {
        let Some(pool) = self.pool() else { return Err(sqlx::Error::RowNotFound); };
        let backend = self.backend();
        let mut sets: Vec<String> = Vec::new();
        let mut binds: Vec<(&str, String)> = Vec::new();
        let mut idx = 1usize;
        if let Some(v) = u.tenant_name      { sets.push(format!("tenant_name = ${idx}"));       binds.push(("t", v)); idx += 1; }
        if let Some(v) = u.description      { sets.push(format!("description = ${idx}"));       binds.push(("t", v)); idx += 1; }
        if let Some(v) = u.enabled          { sets.push(format!("enabled = ${idx}"));           binds.push(("t", (v as i64).to_string())); idx += 1; }
        if let Some(v) = u.match_domain     { sets.push(format!("match_domain = ${idx}"));      binds.push(("t", v)); idx += 1; }
        if let Some(v) = u.match_did_prefix { sets.push(format!("match_did_prefix = ${idx}"));  binds.push(("t", v)); idx += 1; }
        if let Some(v) = u.match_trunk      { sets.push(format!("match_trunk = ${idx}"));       binds.push(("t", v)); idx += 1; }
        if sets.is_empty() {
            let sql = fix_ph("SELECT * FROM tenants WHERE id = $1", backend);
            return sqlx::query_as::<_, Tenant>(&sql).bind(id).fetch_one(pool).await;
        }
        let ts = match backend {
            "postgres" => "updated_at = NOW()",
            "mysql"    => "updated_at = CURRENT_TIMESTAMP(3)",
            _          => "updated_at = datetime('now')",
        };
        sets.push(ts.into());
        let raw_sql = format!("UPDATE tenants SET {} WHERE id = ${} RETURNING *", sets.join(", "), idx);
        let is_mysql = backend == "mysql";
        if is_mysql {
            let plain_sql = fix_ph(&strip_returning(&raw_sql), backend);
            let mut q = sqlx::query(&plain_sql);
            for (_, v) in &binds { q = q.bind(v.as_str()); }
            q = q.bind(id);
            q.execute(pool).await?;
            let pick_sql = fix_ph("SELECT * FROM tenants WHERE id = $1", backend);
            return sqlx::query_as::<_, Tenant>(&pick_sql).bind(id).fetch_one(pool).await;
        }
        let sql = fix_ph(&raw_sql, backend);
        let mut q = sqlx::query_as::<_, Tenant>(&sql);
        for (_, v) in &binds { q = q.bind(v); }
        q = q.bind(id);
        q.fetch_one(pool).await
    }

    /// P2-14：删除租户前检查是否仍被业务表引用（扩展/中继/拨号规则/费率计划/队列/IVR）。
    /// 用 SELECT 1 ... LIMIT 1 判断存在性，避免各后端 COUNT 返回类型差异。
    pub async fn tenant_has_refs(&self, id: i64) -> Result<bool, sqlx::Error> {
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        for tbl in ["extensions", "trunks", "dialplan_rules", "rate_plans", "queues", "ivr_menus"] {
            let sql = fix_ph(&format!("SELECT 1 FROM {} WHERE tenant_id = $1 LIMIT 1", tbl), backend);
            if sqlx::query(&sql).bind(id).fetch_optional(pool).await?.is_some() {
                return Ok(true);
            }
        }
        Ok(false)
    }

    pub async fn delete_tenant(&self, id: i64) -> Result<bool, sqlx::Error> {
        if id == 1 { return Ok(false); } // default tenant cannot be deleted
        let Some(pool) = self.pool() else { return Ok(false); };
        let backend = self.backend();
        let res = sqlx::query(&fix_ph("DELETE FROM tenants WHERE id = $1", backend)).bind(id).execute(pool).await?;
        Ok(res.rows_affected() > 0)
    }
}

#[cfg(test)]
mod cdr_query_tests {
    use super::{query_cdrs, CdrQuery};
    use sqlx::{any::AnyPoolOptions, Any};

    async fn test_pool() -> sqlx::Pool<Any> {
        sqlx::any::install_default_drivers();
        let pool = AnyPoolOptions::new()
            .max_connections(1)
            .connect("sqlite::memory:")
            .await
            .expect("in-memory SQLite pool");
        sqlx::query(
            "CREATE TABLE cdr (
                call_id TEXT NOT NULL,
                a_call_id TEXT,
                b_call_id TEXT,
                caller TEXT,
                callee TEXT,
                start_time TEXT NOT NULL,
                answer_time TEXT,
                end_time TEXT,
                duration_sec INTEGER,
                billsec INTEGER,
                cause_code INTEGER,
                cause_text TEXT,
                leg_a_final INTEGER,
                leg_b_final INTEGER,
                metadata TEXT
            )",
        )
        .execute(&pool)
        .await
        .expect("create test CDR table");

        let records = [
            (
                "malicious-new",
                "2025-04",
                r#"{"is_malicious":1,"from_ip":"203.0.113.8"}"#,
            ),
            (
                "malicious-old",
                "2025-03",
                r#"{"is_malicious":1,"from_ip":"198.51.100.7"}"#,
            ),
            (
                "normal",
                "2025-02",
                r#"{"is_malicious":0,"from_ip":"192.0.2.1"}"#,
            ),
            ("invalid-metadata", "2025-01", "not-json"),
        ];
        for (call_id, start_time, metadata) in records {
            sqlx::query("INSERT INTO cdr (call_id, start_time, metadata) VALUES (?, ?, ?)")
                .bind(call_id)
                .bind(start_time)
                .bind(metadata)
                .execute(&pool)
                .await
                .expect("insert test CDR");
        }
        pool
    }

    #[tokio::test]
    async fn malicious_filter_counts_and_paginates_in_sql() {
        let pool = test_pool().await;
        let query = CdrQuery {
            is_malicious: Some(1),
            limit: 1,
            offset: 1,
            ..CdrQuery::default()
        };

        let (rows, total) = query_cdrs(&pool, &query, "sqlite")
            .await
            .expect("query malicious CDR page");

        assert_eq!(total, 2);
        assert_eq!(rows.len(), 1);
        assert_eq!(rows[0].call_id, "malicious-old");
        assert_eq!(rows[0].is_malicious, 1);
    }

    #[tokio::test]
    async fn malformed_metadata_keeps_default_normal_classification() {
        let pool = test_pool().await;
        let query = CdrQuery {
            is_malicious: Some(0),
            limit: 1,
            offset: 1,
            ..CdrQuery::default()
        };

        let (rows, total) = query_cdrs(&pool, &query, "sqlite")
            .await
            .expect("query normal CDR page");

        assert_eq!(total, 2);
        assert_eq!(rows.len(), 1);
        assert_eq!(rows[0].call_id, "invalid-metadata");
        assert_eq!(rows[0].is_malicious, 0);
    }

    #[tokio::test]
    async fn source_ip_filter_combines_with_malicious_filter() {
        let pool = test_pool().await;
        let query = CdrQuery {
            from_ip: Some("203.0.113".into()),
            is_malicious: Some(1),
            limit: 10,
            ..CdrQuery::default()
        };

        let (rows, total) = query_cdrs(&pool, &query, "sqlite")
            .await
            .expect("query CDR by threat and source IP");

        assert_eq!(total, 1);
        assert_eq!(rows.len(), 1);
        assert_eq!(rows[0].call_id, "malicious-new");
        assert_eq!(rows[0].from_ip.as_deref(), Some("203.0.113.8"));
    }
}
