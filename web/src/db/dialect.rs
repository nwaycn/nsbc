//! 数据库方言适配、占位符转换、DSN 解析与公共工具函数（从 db/mod.rs 拆出）。

use md5::{Digest, Md5};
use sqlx::{Any, Pool};
use tracing::{info, warn};

/* 跨领域实体共用的 serde 默认值辅助函数 */
pub(super) fn default_true() -> bool { true }
pub(super) fn default_1() -> i64 { 1 }
pub(super) fn default_3() -> i64 { 3 }
pub(super) fn default_10() -> i64 { 10 }
pub(super) fn default_internal() -> String { "internal".to_string() }

// sqlx Any driver reads SQLite INTEGER as i64, but the business layer needs bool.
// Solution: the FromRow struct stores as i64; serde output auto-converts to bool.
pub(super) mod bool_i64 {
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
pub(super) mod json_text_as_value {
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


pub(super) fn scheme(dsn: &str) -> &str {
    if let Some((s, _)) = dsn.split_once("://") { s }
    else if let Some((s, _)) = dsn.split_once(':') { s }
    else { "?" }
}

pub(super) fn db_error_kind(error: &sqlx::Error) -> &'static str {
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
pub(super) fn sqlite_file_path(dsn: &str) -> Option<std::path::PathBuf> {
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

pub(super) fn sqlite_parent_dir(dsn: &str) -> Option<std::path::PathBuf> {
    let fp = sqlite_file_path(dsn)?;
    fp.parent().map(|d| d.to_path_buf())
}

/// SIP Digest HA1 = md5(username:realm:password) — used throughout the module
pub fn ha1_of(username: &str, realm: &str, password: &str) -> String {
    let h = Md5::digest(format!("{username}:{realm}:{password}").as_bytes());
    h.iter().map(|b| format!("{b:02x}")).collect()
}

pub(super) fn ms_to_iso(ms: u64) -> Option<String> {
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
pub(super) fn db_missing(e: &sqlx::Error) -> bool {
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
pub(super) async fn ensure_index(pool: &Pool<Any>, backend: &str, name: &str, table: &str, cols: &str) {
    ensure_index_ex(pool, backend, name, table, cols, false).await;
}

/// Unique-index variant — needed for idempotency keys such as billing_transactions
/// (account_id, call_id). Existing duplicate rows make creation fail; caller only warns,
/// settlement still guards duplicates inside its transaction.
pub(super) async fn ensure_unique_index(pool: &Pool<Any>, backend: &str, name: &str, table: &str, cols: &str) {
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
pub(super) async fn ensure_column(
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
pub(super) fn strip_returning(sql: &str) -> String {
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

/// 校验自动建库时的数据库名：严格字符白名单（`[A-Za-z_][A-Za-z0-9_-]{0,63}`），
/// 替代原先的黑名单去引号策略，防止 DSN 被篡改时向 `CREATE DATABASE` 注入任意 SQL。
pub fn validate_db_name(name: &str) -> Result<&str, sqlx::Error> {
    let bytes = name.as_bytes();
    if bytes.is_empty() || bytes.len() > 64 {
        return Err(sqlx::Error::Configuration(
            format!("invalid database name length: {name}").into(),
        ));
    }
    let first = bytes[0];
    if !(first.is_ascii_alphabetic() || first == b'_') {
        return Err(sqlx::Error::Configuration(
            format!("invalid database name (must start with ASCII letter or '_'): {name}").into(),
        ));
    }
    if !bytes
        .iter()
        .all(|b| b.is_ascii_alphanumeric() || *b == b'_' || *b == b'-')
    {
        return Err(sqlx::Error::Configuration(
            format!("invalid database name (only [A-Za-z0-9_-] allowed): {name}").into(),
        ));
    }
    Ok(name)
}

/// Extract the database name from a DSN, replace it with the admin DB (postgres/mysql),
/// connect and run CREATE DATABASE. Success returns Ok(()).
///   postgres://user:pass@host:5432/nsbcdb  → first connect to postgres → CREATE DATABASE nsbcdb
///   mysql://user:pass@host:3306/nsbcdb     → first connect to mysql    → CREATE DATABASE nsbcdb
pub(super) async fn auto_create_database(dsn: &str, backend: &str) -> Result<(), sqlx::Error> {
    // Parse the target DB name from the DSN first (clone it out so that the borrowed parsed
    // struct does not block later moves)
    let parsed = parse_dsn(dsn);
    let db_name: String = parsed
        .as_ref()
        .and_then(|d| d.path.strip_prefix('/').map(|s| s.to_string()))
        .ok_or_else(|| sqlx::Error::Configuration("cannot parse database name from DSN".into()))?;

    // 在建立管理连接前先做白名单校验，拒绝任何非法字符
    let safe_name = validate_db_name(&db_name)?;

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

    info!(backend = %backend, database = %safe_name, "connecting admin database to create database");
    let admin_pool = Pool::<Any>::connect(&admin_dsn).await?;
    // CREATE DATABASE cannot use prepared statements (most backends don't support it);
    // safe_name 已通过 [A-Za-z_][A-Za-z0-9_-]{0,63} 白名单校验。
    let sql = match backend {
        "postgres" => format!("CREATE DATABASE \"{safe_name}\" WITH ENCODING 'UTF8'"),
        "mysql"    => format!("CREATE DATABASE `{safe_name}` DEFAULT CHARSET utf8mb4"),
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
pub(super) async fn detect_public_ip() -> Option<String> {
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
