//! SQLite / PostgreSQL / MySQL 三库幂等 DDL 建表、列迁移与默认种子（从 db/mod.rs 拆出）。

use sqlx::{Any, Pool};
use tracing::{info, warn};

use super::dialect::{detect_public_ip, ensure_column, ensure_index, ensure_unique_index, fix_ph, ha1_of};

/// 把 cdr 唯一键从 (call_id) 迁移到 (call_id, start_time)，跨三库幂等。
/// 背景：话单 call_id 来自入站 SIP Call-ID，客户端可能跨通话复用同一值；
/// 旧 UNIQUE(call_id) 会让新通话被 ON CONFLICT 合并进旧行（身份字段不更新）。
/// SQLite 列级 UNIQUE 生成不可 DROP 的自动索引，因此必须重建表（事务内完成，
/// 且只拷贝旧表实际存在的列，兼容缺 answer_time/billsec 的老库）。
async fn migrate_cdr_unique_key(pool: &Pool<Any>, backend: &str) {
    if backend == "sqlite" {
        let idx_list: Vec<(i64, String, i64)> =
            match sqlx::query_as("PRAGMA index_list(cdr)").fetch_all(pool).await {
                Ok(v) => v,
                Err(e) => {
                    warn!("cdr unique-key: PRAGMA index_list failed: {}", e);
                    return;
                }
            };
        let mut has_composite = false;
        let mut has_single_callid = false;
        for (_seq, name, unique) in &idx_list {
            if *unique == 0 {
                continue;
            }
            let cols: Vec<(i64, i64, Option<String>)> = sqlx::query_as(&format!(
                "PRAGMA index_info('{}')",
                name.replace('\'', "")
            ))
            .fetch_all(pool)
            .await
            .unwrap_or_default();
            let names: Vec<String> = cols.into_iter().filter_map(|(_, _, n)| n).collect();
            if names.len() == 2 && names[0].as_str() == "call_id" && names[1].as_str() == "start_time" {
                has_composite = true;
            } else if names.len() == 1 && names[0].as_str() == "call_id" {
                has_single_callid = true;
            }
        }
        if has_composite && !has_single_callid {
            return; // 已是目标结构
        }

        // 取旧表实际存在的列（交集），避免 ALTER 过列的老库报错
        let info: Vec<(i64, String)> = sqlx::query_as("PRAGMA table_info(cdr)")
            .fetch_all(pool)
            .await
            .unwrap_or_default();
        let existing: Vec<String> = info.into_iter().map(|(_, n)| n).collect();
        let all_cols = [
            "id", "call_id", "a_call_id", "b_call_id", "caller", "callee", "start_time",
            "answer_time", "end_time", "duration_sec", "billsec", "cause_code", "cause_text",
            "leg_a_final", "leg_b_final", "metadata", "created_at",
        ];
        let cols: Vec<&str> = all_cols
            .iter()
            .copied()
            .filter(|c| existing.iter().any(|e| e.as_str() == *c))
            .collect();
        let collist = cols.join(", ");

        let new_ddl = "CREATE TABLE cdr_new (
                id           INTEGER PRIMARY KEY AUTOINCREMENT,
                call_id      TEXT    NOT NULL,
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
                created_at   TEXT    NOT NULL DEFAULT (datetime('now')),
                UNIQUE (call_id, start_time)
            )";

        let mut tx = match pool.begin().await {
            Ok(t) => t,
            Err(e) => {
                warn!("cdr unique-key: begin tx failed: {}", e);
                return;
            }
        };
        let steps = [
            new_ddl.to_string(),
            format!("INSERT INTO cdr_new ({}) SELECT {} FROM cdr", collist, collist),
            "DROP TABLE cdr".to_string(),
            "ALTER TABLE cdr_new RENAME TO cdr".to_string(),
        ];
        for s in &steps {
            if let Err(e) = sqlx::query(s).execute(&mut *tx).await {
                warn!("cdr unique-key: migration step failed: {} ({})", e, s);
                return; // tx drop → rollback
            }
        }
        match tx.commit().await {
            Ok(_) => info!("cdr: unique key migrated to (call_id, start_time)"),
            Err(e) => warn!("cdr unique-key: commit failed: {}", e),
        }
        return;
    }

    if backend == "postgres" {
        // 列级 UNIQUE 在 PG 里生成约束 cdr_call_id_key
        let _ = sqlx::query("ALTER TABLE cdr DROP CONSTRAINT IF EXISTS cdr_call_id_key")
            .execute(pool)
            .await;
        if let Err(e) = sqlx::query(
            "CREATE UNIQUE INDEX IF NOT EXISTS ux_cdr_callid_start ON cdr(call_id, start_time)",
        )
        .execute(pool)
        .await
        {
            warn!("cdr unique-key: postgres create composite index failed: {}", e);
        }
        return;
    }

    // mysql：列级 UNIQUE 的索引名默认是列名 call_id
    let has_composite: i64 = sqlx::query_scalar(
        "SELECT COUNT(*) FROM information_schema.statistics \
         WHERE table_schema = DATABASE() AND table_name = 'cdr' \
           AND index_name = 'uq_cdr_callid_start'",
    )
    .fetch_one(pool)
    .await
    .unwrap_or(0);
    if has_composite > 0 {
        return;
    }
    let has_single: i64 = sqlx::query_scalar(
        "SELECT COUNT(*) FROM information_schema.statistics \
         WHERE table_schema = DATABASE() AND table_name = 'cdr' AND index_name = 'call_id'",
    )
    .fetch_one(pool)
    .await
    .unwrap_or(0);
    if has_single > 0 {
        let _ = sqlx::query("ALTER TABLE cdr DROP INDEX call_id").execute(pool).await;
    }
    if let Err(e) =
        sqlx::query("ALTER TABLE cdr ADD UNIQUE KEY uq_cdr_callid_start (call_id, start_time)")
            .execute(pool)
            .await
    {
        warn!("cdr unique-key: mysql add composite key failed: {}", e);
    }
}

/// YYYY-MM-DDTHH:MM:SS[.mmm][Z] → epoch 毫秒。
/// 只认 `ms_to_iso` 生成的格式（UTC，无时区偏移）；解析失败返回 None，
/// 由调用方记 WARN + 异常清单（查询层不做文本解析回退，避免全表扫）。
fn iso_to_ms(s: &str) -> Option<i64> {
    let b = s.as_bytes();
    if b.len() < 19 || b[4] != b'-' || b[7] != b'-' || (b[10] != b'T' && b[10] != b' ') {
        return None;
    }
    let num = |a: usize, z: usize| -> Option<i64> { s.get(a..z)?.trim().parse::<i64>().ok() };
    let (y, mo, d) = (num(0, 4)?, num(5, 7)?, num(8, 10)?);
    let (h, mi, sec) = (num(11, 13)?, num(14, 16)?, num(17, 19)?);
    if !(1..=12).contains(&mo) || !(1..=31).contains(&d) { return None; }
    // 毫秒：仅接受 ".mmm"
    let ms = if b.len() >= 23 && b[19] == b'.' { num(20, 23).unwrap_or(0) } else { 0 };
    // days_from_civil（Howard Hinnant），无 chrono 依赖
    let yy = y - if mo <= 2 { 1 } else { 0 };
    let era = if yy >= 0 { yy } else { yy - 399 } / 400;
    let yoe = yy - era * 400;
    let mp = (mo + 9) % 12;
    let doy = (153 * mp + 2) / 5 + d - 1;
    let doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    let days = era * 146_097 + doe - 719_468;
    Some(days * 86_400_000 + h * 3_600_000 + mi * 60_000 + sec * 1000 + ms)
}

/// 历史话单回填（需求 V1.2 §5.2，应用层、三后端一致）：
///   ① `start_ms` ← `start_time`（RFC3339 文本，精确反解）
///   ② `trunk` / `dir` ← `metadata` JSON 里的原值（不是推测值）
/// 约束：
///   - 每 1000 行一个事务；单行 SQL 失败用 SAVEPOINT 回滚该行，不污染整批
///     （PG/MySQL 事务内一条语句失败会 abort 整个事务，不能直接 continue）
///   - 空串一律转 NULL（`trunk=''` / `dir=''`，需求 D-21），否则报表出现「空名中继」
///   - 解析失败/不可解析行记 WARN 并进异常清单；幂等，可反复执行
pub(super) async fn backfill_cdr_columns(pool: &Pool<Any>, backend: &str) {
    // ---------------- ① start_ms ----------------
    let rows: Vec<(i64, Option<String>)> =
        match sqlx::query_as("SELECT id, start_time FROM cdr WHERE start_ms IS NULL")
            .fetch_all(pool)
            .await
        {
            Ok(v) => v,
            Err(e) => {
                warn!("cdr backfill: query start_ms rows failed: {}", e);
                return;
            }
        };
    if !rows.is_empty() {
        info!("cdr backfill: {} rows need start_ms", rows.len());
    }
    let mut bad: Vec<i64> = Vec::new();
    let mut done = 0usize;
    for chunk in rows.chunks(1000) {
        let mut tx = match pool.begin().await {
            Ok(t) => t,
            Err(e) => {
                warn!("cdr backfill: begin tx failed: {}", e);
                return;
            }
        };
        for (id, start_time) in chunk {
            let ms = start_time.as_deref().and_then(iso_to_ms);
            let Some(ms) = ms else {
                bad.push(*id);
                continue;
            };
            let _ = sqlx::query("SAVEPOINT sp_backfill")
                .execute(&mut *tx)
                .await;
            let upd = sqlx::query(&fix_ph("UPDATE cdr SET start_ms = ? WHERE id = ?", backend))
                .bind(ms)
                .bind(*id)
                .execute(&mut *tx)
                .await;
            match upd {
                Ok(_) => done += 1,
                Err(e) => {
                    let _ = sqlx::query("ROLLBACK TO SAVEPOINT sp_backfill")
                        .execute(&mut *tx)
                        .await;
                    warn!(id = *id, err = %e, "start_ms backfill row failed");
                }
            }
        }
        if let Err(e) = tx.commit().await {
            warn!("cdr backfill: commit failed: {}", e);
            return;
        }
    }
    if !bad.is_empty() {
        let head: Vec<String> = bad.iter().take(20).map(|v| v.to_string()).collect();
        warn!(
            count = bad.len(),
            ids = %head.join(","),
            "start_ms backfill skipped (start_time NULL / unparsable) — 清单见上，查询层不解析文本"
        );
    }

    // ---------------- ② trunk / dir ----------------
    // 条件三条并列：空串待清洗、或 metadata 里有原值可补
    let rows2: Vec<(i64, Option<String>, Option<String>, Option<String>)> = match sqlx::query_as(
        "SELECT id, metadata, trunk, dir FROM cdr \
         WHERE trunk = '' OR dir = '' \
            OR ((trunk IS NULL OR dir IS NULL) AND metadata IS NOT NULL AND metadata <> '')",
    )
    .fetch_all(pool)
    .await
    {
        Ok(v) => v,
        Err(e) => {
            warn!("cdr backfill: query metadata rows failed: {}", e);
            return;
        }
    };
    let mut updated = 0usize;
    let mut bad_meta: Vec<i64> = Vec::new();
    for chunk in rows2.chunks(1000) {
        let mut tx = match pool.begin().await {
            Ok(t) => t,
            Err(e) => {
                warn!("cdr backfill: begin tx failed: {}", e);
                return;
            }
        };
        for (id, metadata, trunk, dir) in chunk {
            let (t, d) = match metadata.as_deref() {
                None | Some("") => (None, None),
                Some(m) => match serde_json::from_str::<serde_json::Value>(m) {
                    Ok(v) => (
                        v.get("trunk").and_then(|x| x.as_str())
                            .filter(|s| !s.is_empty()).map(str::to_string),
                        v.get("dir").and_then(|x| x.as_str())
                            .filter(|s| !s.is_empty()).map(str::to_string),
                    ),
                    Err(e) => {
                        bad_meta.push(*id);
                        warn!(id = *id, err = %e, "metadata parse failed, keep NULL");
                        (None, None)
                    }
                },
            };
            // 已有非空值优先（两次独立回填、互不覆盖）；空串 → NULL
            let nt = t.or_else(|| trunk.clone().filter(|s| !s.is_empty()));
            let nd = d.or_else(|| dir.clone().filter(|s| !s.is_empty()));
            let _ = sqlx::query("SAVEPOINT sp_backfill")
                .execute(&mut *tx)
                .await;
            let upd = sqlx::query(&fix_ph(
                "UPDATE cdr SET trunk = ?, dir = ? WHERE id = ?",
                backend,
            ))
            .bind(nt)
            .bind(nd)
            .bind(*id)
            .execute(&mut *tx)
            .await;
            match upd {
                Ok(_) => updated += 1,
                Err(e) => {
                    let _ = sqlx::query("ROLLBACK TO SAVEPOINT sp_backfill")
                        .execute(&mut *tx)
                        .await;
                    warn!(id = *id, err = %e, "trunk/dir backfill row failed");
                }
            }
        }
        if let Err(e) = tx.commit().await {
            warn!("cdr backfill: commit failed: {}", e);
            return;
        }
    }
    if done > 0 || updated > 0 || !bad_meta.is_empty() {
        info!(
            start_ms_filled = done,
            trunk_dir_filled = updated,
            metadata_bad = bad_meta.len(),
            "cdr backfill done (start_ms ← start_time, trunk/dir ← metadata JSON)"
        );
    }
}


/// Cross-backend syntax differences handled in each branch.
/// Execute DDL (idempotent, all statements carry IF NOT EXISTS).
/// Cross-backend syntax differences handled in each branch.
pub(super) async fn run_migrations(pool: &Pool<Any>, backend: &str) -> Result<(), sqlx::Error> {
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
                call_id      TEXT    NOT NULL,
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
                created_at   TEXT    NOT NULL DEFAULT (datetime('now')),
                UNIQUE (call_id, start_time)
            )",
        "postgres" =>
            "CREATE TABLE IF NOT EXISTS cdr (
                id           BIGSERIAL PRIMARY KEY,
                call_id      VARCHAR(127) NOT NULL,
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
                created_at   TEXT    NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                UNIQUE (call_id, start_time)
            )",
        "mysql" =>
            "CREATE TABLE IF NOT EXISTS cdr (
                id           BIGINT AUTO_INCREMENT PRIMARY KEY,
                call_id      VARCHAR(127) NOT NULL,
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
                created_at   DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_cdr_callid_start (call_id, start_time)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",
        _ => {
            return Err(sqlx::Error::Configuration(
                format!("unsupported NSBC_DB_DSN scheme: {backend}").into()
            ));
        }
    };
    sqlx::query(cdr_ddl).execute(pool).await?;

    // --- cdr 唯一键迁移：call_id 单列唯一 → (call_id, start_time) 复合唯一 ---
    // 背景：话单 call_id 取自入站 SIP Call-ID，客户端可能跨通话复用同一个值。
    // 旧实现 UNIQUE(call_id) + ON CONFLICT(call_id) 会把新通话合并进旧行
    // （caller/callee/start_time 不更新），导致新话单"看不到"。改用复合键后
    // 同一 Call-ID 的每次呼叫各占一行。详见 migrate_cdr_unique_key()。
    migrate_cdr_unique_key(pool, backend).await;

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
            prefix             TEXT    NOT NULL,
            name               TEXT    NOT NULL DEFAULT '',
            price_per_min_uc   INTEGER NOT NULL DEFAULT 0,
            connect_fee_uc     INTEGER NOT NULL DEFAULT 0,
            bill_inc_s         INTEGER NOT NULL DEFAULT 1,
            min_bill_s         INTEGER NOT NULL DEFAULT 0,
            initial_s          INTEGER NOT NULL DEFAULT 0,
            enabled            INTEGER NOT NULL DEFAULT 1,
            description        TEXT    NOT NULL DEFAULT '',
            created_at         TEXT    NOT NULL DEFAULT (datetime('now')),
            updated_at         TEXT    NOT NULL DEFAULT (datetime('now')),
            tenant_id          INTEGER NOT NULL DEFAULT 1,
            rate_plan_id       INTEGER,
            unit_price_uc      INTEGER NOT NULL DEFAULT 0,
            direction          INTEGER NOT NULL DEFAULT 0,
            UNIQUE(prefix, rate_plan_id, direction)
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
            // 账户名称：账户 key 是 C 侧唯一标识（必须稳定），名称只用于界面展示
            // （拨号规则 / 中继 选账户时按名称挑，避免多个账户同名前缀时选错）
            ("display_name", "TEXT NOT NULL DEFAULT ''", "VARCHAR(64) NOT NULL DEFAULT ''", "VARCHAR(64) NOT NULL DEFAULT ''"),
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
            // 适用方向：0=呼入呼出通用 / 1=仅呼出 / 2=仅呼入
            ("direction",    "INTEGER NOT NULL DEFAULT 0",  "INTEGER NOT NULL DEFAULT 0",    "INT NOT NULL DEFAULT 0"),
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

    // --- rate_plan_entries upgrade: add direction (0=通用 / 1=仅呼出 / 2=仅呼入) ---
    {
        const RPE_REQUIRED_COLS: &[(&str, &str, &str, &str)] = &[
            ("direction", "INTEGER NOT NULL DEFAULT 0", "INTEGER NOT NULL DEFAULT 0", "INT NOT NULL DEFAULT 0"),
        ];
        if backend == "sqlite" {
            let cols: Vec<(i64, String)> = sqlx::query_as("PRAGMA table_info(rate_plan_entries)")
                .fetch_all(pool).await.unwrap_or_default();
            let col_names: Vec<&str> = cols.iter().map(|(_, c)| c.as_str()).collect();
            for (name, sql_type, _pg_type, _my_type) in RPE_REQUIRED_COLS {
                if !col_names.contains(name) {
                    let _ = sqlx::query(&format!(
                        "ALTER TABLE rate_plan_entries ADD COLUMN {} {}", name, sql_type
                    )).execute(pool).await;
                }
            }
        } else if backend == "postgres" {
            for (name, _sqlite, pg_type, _my) in RPE_REQUIRED_COLS {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE rate_plan_entries ADD COLUMN IF NOT EXISTS {} {}", name, pg_type
                )).execute(pool).await;
            }
        } else if backend == "mysql" {
            let mut missing: Vec<String> = Vec::new();
            for (name, _sq, _pg, my_type) in RPE_REQUIRED_COLS {
                let cnt: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM information_schema.columns WHERE table_schema = DATABASE() AND table_name='rate_plan_entries' AND column_name=?")
                    .bind(name).fetch_one(pool).await.unwrap_or(0);
                if cnt == 0 {
                    missing.push(format!("ADD COLUMN {} {}", name, my_type));
                }
            }
            if !missing.is_empty() {
                let sql = format!("ALTER TABLE rate_plan_entries {}", missing.join(", "));
                let _ = sqlx::query(&sql).execute(pool).await;
            }
        }
    }

    // --- rate_tables: prefix 单列唯一 → (prefix, rate_plan_id, direction) ---
    // 业务要求同前缀能分别配"呼入价"和"呼出价"，旧的 prefix UNIQUE 会挡住第二条。
    // SQLite 的列级 UNIQUE 是自动索引（不能 DROP），只能重建表（表很小，安全）。
    if backend == "sqlite" {
        let uniq_on_prefix_only: i64 = sqlx::query_scalar(
            "SELECT COUNT(*) FROM pragma_index_list('rate_tables') il \
             WHERE il.\"unique\" = 1 \
               AND (SELECT COUNT(*) FROM pragma_index_info(il.name)) = 1 \
               AND (SELECT name FROM pragma_index_info(il.name) LIMIT 1) = 'prefix'"
        ).fetch_one(pool).await.unwrap_or(0);
        if uniq_on_prefix_only > 0 {
            let steps = [
                "ALTER TABLE rate_tables RENAME TO rate_tables_old_dir",
                "CREATE TABLE rate_tables (
                    id INTEGER PRIMARY KEY AUTOINCREMENT,
                    prefix TEXT NOT NULL,
                    name TEXT NOT NULL DEFAULT '',
                    price_per_min_uc INTEGER NOT NULL DEFAULT 0,
                    connect_fee_uc INTEGER NOT NULL DEFAULT 0,
                    bill_inc_s INTEGER NOT NULL DEFAULT 1,
                    min_bill_s INTEGER NOT NULL DEFAULT 0,
                    initial_s INTEGER NOT NULL DEFAULT 0,
                    enabled INTEGER NOT NULL DEFAULT 1,
                    description TEXT NOT NULL DEFAULT '',
                    created_at TEXT NOT NULL DEFAULT (datetime('now')),
                    updated_at TEXT NOT NULL DEFAULT (datetime('now')),
                    tenant_id INTEGER NOT NULL DEFAULT 1,
                    rate_plan_id INTEGER,
                    unit_price_uc INTEGER NOT NULL DEFAULT 0,
                    direction INTEGER NOT NULL DEFAULT 0,
                    UNIQUE(prefix, rate_plan_id, direction)
                )",
                "INSERT INTO rate_tables (id, prefix, name, price_per_min_uc, connect_fee_uc, bill_inc_s,
                    min_bill_s, initial_s, enabled, description, created_at, updated_at,
                    tenant_id, rate_plan_id, unit_price_uc, direction)
                 SELECT id, prefix, name, price_per_min_uc, connect_fee_uc, bill_inc_s,
                    min_bill_s, initial_s, enabled, description, created_at, updated_at,
                    COALESCE(tenant_id, 1), COALESCE(rate_plan_id, 0),
                    COALESCE(unit_price_uc, 0), COALESCE(direction, 0)
                 FROM rate_tables_old_dir",
                "DROP TABLE rate_tables_old_dir",
            ];
            let mut rebuild_ok = true;
            for s in steps {
                if rebuild_ok {
                    if sqlx::query(s).execute(pool).await.is_err() { rebuild_ok = false; }
                }
            }
            if rebuild_ok {
                tracing::info!("rate_tables rebuilt: UNIQUE(prefix) -> UNIQUE(prefix, rate_plan_id, direction)");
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

    // ================ conference_rooms (会议室 / 会议桥房间) ================
    // 字段与 C 侧 conf_rooms_reload_json（src/media/conf/conf_room.c）解析的 JSON key
    // 一一对应（snake_case）；tenant_id 同 queues，由 JOIN tenants 得到 realm 下发。
    let cr_ddl = match backend {
        "sqlite" => r#"
            CREATE TABLE IF NOT EXISTS conference_rooms (
                id                  INTEGER PRIMARY KEY AUTOINCREMENT,
                tenant_id           INTEGER NOT NULL DEFAULT 1,
                name                TEXT    NOT NULL,
                profile             TEXT    NOT NULL DEFAULT 'default',
                pin                 TEXT    NOT NULL DEFAULT '',
                mod_pin             TEXT    NOT NULL DEFAULT '',
                max_members         INTEGER NOT NULL DEFAULT 32,
                announce_join_leave INTEGER NOT NULL DEFAULT 0,
                record_enabled      INTEGER NOT NULL DEFAULT 0,
                locked              INTEGER NOT NULL DEFAULT 0,
                wait_for_moderator  INTEGER NOT NULL DEFAULT 0,
                mix_mode            INTEGER NOT NULL DEFAULT 1,
                video               INTEGER NOT NULL DEFAULT 0,
                video_mode          TEXT    NOT NULL DEFAULT 'sfu',
                audio_codecs        TEXT    NOT NULL DEFAULT 'PCMA,PCMU',
                enabled             INTEGER NOT NULL DEFAULT 1,
                display_name        TEXT    NOT NULL DEFAULT '',
                layout              TEXT    NOT NULL DEFAULT 'grid-2x2',
                video_codec         TEXT    NOT NULL DEFAULT 'h264',
                welcome_sound       TEXT    NOT NULL DEFAULT '',
                moh_sound           TEXT    NOT NULL DEFAULT '',
                options_json        TEXT    NOT NULL DEFAULT '{}',
                created_at          TEXT    NOT NULL DEFAULT (datetime('now')),
                updated_at          TEXT    NOT NULL DEFAULT (datetime('now')),
                UNIQUE(tenant_id, name)
            )
        "#,
        "postgres" => r#"
            CREATE TABLE IF NOT EXISTS conference_rooms (
                id                  BIGSERIAL PRIMARY KEY,
                tenant_id           BIGINT  NOT NULL DEFAULT 1,
                name                TEXT    NOT NULL,
                profile             VARCHAR(32)  NOT NULL DEFAULT 'default',
                pin                 VARCHAR(32)  NOT NULL DEFAULT '',
                mod_pin             VARCHAR(32)  NOT NULL DEFAULT '',
                max_members         INT     NOT NULL DEFAULT 32,
                announce_join_leave INTEGER NOT NULL DEFAULT 0,
                record_enabled      INTEGER NOT NULL DEFAULT 0,
                locked              INTEGER NOT NULL DEFAULT 0,
                wait_for_moderator  INTEGER NOT NULL DEFAULT 0,
                mix_mode            INTEGER NOT NULL DEFAULT 1,
                video               INTEGER NOT NULL DEFAULT 0,
                video_mode          VARCHAR(16)  NOT NULL DEFAULT 'sfu',
                audio_codecs        VARCHAR(128) NOT NULL DEFAULT 'PCMA,PCMU',
                enabled             INTEGER NOT NULL DEFAULT 1,
                display_name        TEXT    NOT NULL DEFAULT '',
                layout              VARCHAR(16)  NOT NULL DEFAULT 'grid-2x2',
                video_codec         VARCHAR(16)  NOT NULL DEFAULT 'h264',
                welcome_sound       TEXT    NOT NULL DEFAULT '',
                moh_sound           TEXT    NOT NULL DEFAULT '',
                options_json        TEXT    NOT NULL DEFAULT '{}',
                created_at          TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                updated_at          TEXT NOT NULL DEFAULT (to_char(NOW() AT TIME ZONE 'UTC', 'YYYY-MM-DD') || 'T' || to_char(NOW() AT TIME ZONE 'UTC', 'HH24:MI:SS.MS') || 'Z'),
                UNIQUE(tenant_id, name)
            )
        "#,
        _ => r#"
            CREATE TABLE IF NOT EXISTS conference_rooms (
                id                  BIGINT AUTO_INCREMENT PRIMARY KEY,
                tenant_id           BIGINT       NOT NULL DEFAULT 1,
                name                VARCHAR(32)  NOT NULL,
                profile             VARCHAR(32)  NOT NULL DEFAULT 'default',
                pin                 VARCHAR(32)  NOT NULL DEFAULT '',
                mod_pin             VARCHAR(32)  NOT NULL DEFAULT '',
                max_members         INT          NOT NULL DEFAULT 32,
                announce_join_leave TINYINT(1)   NOT NULL DEFAULT 0,
                record_enabled      TINYINT(1)   NOT NULL DEFAULT 0,
                locked              TINYINT(1)   NOT NULL DEFAULT 0,
                wait_for_moderator  TINYINT(1)   NOT NULL DEFAULT 0,
                mix_mode            INT          NOT NULL DEFAULT 1,
                video               TINYINT(1)   NOT NULL DEFAULT 0,
                video_mode          VARCHAR(16)  NOT NULL DEFAULT 'sfu',
                audio_codecs        VARCHAR(128) NOT NULL DEFAULT 'PCMA,PCMU',
                enabled             TINYINT(1)   NOT NULL DEFAULT 1,
                display_name        VARCHAR(64)  NOT NULL DEFAULT '',
                layout              VARCHAR(16)  NOT NULL DEFAULT 'grid-2x2',
                video_codec         VARCHAR(16)  NOT NULL DEFAULT 'h264',
                welcome_sound       VARCHAR(255) NOT NULL DEFAULT '',
                moh_sound           VARCHAR(255) NOT NULL DEFAULT '',
                options_json        VARCHAR(4096) NOT NULL DEFAULT '',
                created_at          DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3),
                updated_at          DATETIME(3)  NOT NULL DEFAULT CURRENT_TIMESTAMP(3) ON UPDATE CURRENT_TIMESTAMP(3),
                UNIQUE KEY uq_conf_tenant_name (tenant_id, name)
            ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4
        "#,
    };
    sqlx::query(cr_ddl).execute(pool).await?;

    // conference_rooms 幂等升级：旧库补列（同 queues 的 REQUIRED_COLS 写法）
    {
        const CONF_REQUIRED_COLS: &[(&str, &str, &str, &str)] = &[
            ("profile",
             "TEXT NOT NULL DEFAULT 'default'",
             "VARCHAR(32) NOT NULL DEFAULT 'default'",
             "VARCHAR(32) NOT NULL DEFAULT 'default'"),
            ("pin",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(32) NOT NULL DEFAULT ''",
             "VARCHAR(32) NOT NULL DEFAULT ''"),
            ("mod_pin",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(32) NOT NULL DEFAULT ''",
             "VARCHAR(32) NOT NULL DEFAULT ''"),
            ("max_members",
             "INTEGER NOT NULL DEFAULT 32",
             "INT NOT NULL DEFAULT 32",
             "INT NOT NULL DEFAULT 32"),
            ("announce_join_leave",
             "INTEGER NOT NULL DEFAULT 0",
             "INTEGER NOT NULL DEFAULT 0",
             "TINYINT(1) NOT NULL DEFAULT 0"),
            ("record_enabled",
             "INTEGER NOT NULL DEFAULT 0",
             "INTEGER NOT NULL DEFAULT 0",
             "TINYINT(1) NOT NULL DEFAULT 0"),
            ("locked",
             "INTEGER NOT NULL DEFAULT 0",
             "INTEGER NOT NULL DEFAULT 0",
             "TINYINT(1) NOT NULL DEFAULT 0"),
            ("wait_for_moderator",
             "INTEGER NOT NULL DEFAULT 0",
             "INTEGER NOT NULL DEFAULT 0",
             "TINYINT(1) NOT NULL DEFAULT 0"),
            ("mix_mode",
             "INTEGER NOT NULL DEFAULT 0",
             "INTEGER NOT NULL DEFAULT 0",
             "INT NOT NULL DEFAULT 0"),
            ("video",
             "INTEGER NOT NULL DEFAULT 0",
             "INTEGER NOT NULL DEFAULT 0",
             "TINYINT(1) NOT NULL DEFAULT 0"),
            ("video_mode",
             "TEXT NOT NULL DEFAULT 'sfu'",
             "VARCHAR(16) NOT NULL DEFAULT 'sfu'",
             "VARCHAR(16) NOT NULL DEFAULT 'sfu'"),
            ("audio_codecs",
             "TEXT NOT NULL DEFAULT 'PCMA,PCMU'",
             "VARCHAR(128) NOT NULL DEFAULT 'PCMA,PCMU'",
             "VARCHAR(128) NOT NULL DEFAULT 'PCMA,PCMU'"),
            // 会议管理面补齐的字段（C 侧 conf_rooms_reload_json 暂未消费，多字段被忽略）
            ("enabled",
             "INTEGER NOT NULL DEFAULT 1",
             "INTEGER NOT NULL DEFAULT 1",
             "TINYINT(1) NOT NULL DEFAULT 1"),
            ("display_name",
             "TEXT NOT NULL DEFAULT ''",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(64) NOT NULL DEFAULT ''"),
            ("layout",
             "TEXT NOT NULL DEFAULT 'grid-2x2'",
             "VARCHAR(16) NOT NULL DEFAULT 'grid-2x2'",
             "VARCHAR(16) NOT NULL DEFAULT 'grid-2x2'"),
            ("video_codec",
             "TEXT NOT NULL DEFAULT 'h264'",
             "VARCHAR(16) NOT NULL DEFAULT 'h264'",
             "VARCHAR(16) NOT NULL DEFAULT 'h264'"),
            ("welcome_sound",
             "TEXT NOT NULL DEFAULT ''",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(255) NOT NULL DEFAULT ''"),
            ("moh_sound",
             "TEXT NOT NULL DEFAULT ''",
             "TEXT NOT NULL DEFAULT ''",
             "VARCHAR(255) NOT NULL DEFAULT ''"),
            ("options_json",
             "TEXT NOT NULL DEFAULT '{}'",
             "TEXT NOT NULL DEFAULT '{}'",
             "VARCHAR(4096) NOT NULL DEFAULT ''"),
        ];

        if backend == "sqlite" {
            let cols: Vec<(i64, String)> = sqlx::query_as(
                "PRAGMA table_info(conference_rooms)"
            ).fetch_all(pool).await.unwrap_or_default();
            let col_names: Vec<&str> = cols.iter().map(|(_, c)| c.as_str()).collect();
            for (name, sql_type, _pg_type, _my_type) in CONF_REQUIRED_COLS {
                if !col_names.contains(name) {
                    let _ = sqlx::query(&format!(
                        "ALTER TABLE conference_rooms ADD COLUMN {} {}", name, sql_type
                    )).execute(pool).await;
                }
            }
        } else if backend == "postgres" {
            for (name, _sqlite, pg_type, _my) in CONF_REQUIRED_COLS {
                let _ = sqlx::query(&format!(
                    "ALTER TABLE conference_rooms ADD COLUMN IF NOT EXISTS {} {}", name, pg_type
                )).execute(pool).await;
            }
        } else if backend == "mysql" {
            let mut missing: Vec<String> = Vec::new();
            for (name, _sq, _pg, my_type) in CONF_REQUIRED_COLS {
                let cnt: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM information_schema.columns WHERE table_schema = DATABASE() AND table_name='conference_rooms' AND column_name=?")
                    .bind(name).fetch_one(pool).await.unwrap_or(0);
                if cnt == 0 {
                    missing.push(format!("ADD COLUMN {} {}", name, my_type));
                }
            }
            if !missing.is_empty() {
                let sql = format!("ALTER TABLE conference_rooms {}", missing.join(", "));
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

    // ================ 默认会议室 + 3500 拨号规则 ================
    // 全新库开箱即用：conference_rooms 为空时建默认房间 3500（对齐 extensions 的
    // “空表才 seed”策略），并幂等补一条“拨 3500 直入该会议”的拨号规则。
    // prio=5 高于内置 ^\d{4}$ 分机直呼（prio=10），确保 3500 走会议而不是被当成分机。
    let conf_count: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM conference_rooms")
        .fetch_one(pool).await.unwrap_or(0);
    if conf_count == 0 {
        info!("conference_rooms is empty — seeding default conference room '3500'");
        let sql = match backend {
            "postgres" =>
                "INSERT INTO conference_rooms \
                 (tenant_id, name, profile, max_members, audio_codecs, enabled, display_name) \
                 VALUES (1, $1, 'default', 32, 'PCMA,PCMU', 1, $2) \
                 ON CONFLICT (tenant_id, name) DO NOTHING",
            "mysql" =>
                "INSERT IGNORE INTO conference_rooms \
                 (tenant_id, name, profile, max_members, audio_codecs, enabled, display_name) \
                 VALUES (1, ?, 'default', 32, 'PCMA,PCMU', 1, ?)",
            _ =>
                "INSERT OR IGNORE INTO conference_rooms \
                 (tenant_id, name, profile, max_members, audio_codecs, enabled, display_name) \
                 VALUES (1, $1, 'default', 32, 'PCMA,PCMU', 1, $2)",
        };
        let _ = sqlx::query(sql)
            .bind("3500")
            .bind("默认会议室 3500")
            .execute(pool).await;
    } else {
        info!("conference_rooms already has {conf_count} rows — skipping default conference seed");
    }
    {
        let sql = match backend {
            "postgres" =>
                "INSERT INTO dialplan_rules \
                 (tenant_id, name, layer, profile_name, match_expr, caller_match, prio, strip, \
                  target, action_json, app_chain, enabled, description) \
                 VALUES (1, $1, 'biz', 'internal', '=3500', '', 5, 0, \
                         'conference:3500@default', '{}', '[]', 1, $2) \
                 ON CONFLICT (tenant_id, name) DO NOTHING",
            "mysql" =>
                "INSERT IGNORE INTO dialplan_rules \
                 (tenant_id, name, layer, profile_name, match_expr, caller_match, prio, strip, \
                  target, action_json, app_chain, enabled, description) \
                 VALUES (1, ?, 'biz', 'internal', '=3500', '', 5, 0, \
                         'conference:3500@default', '{}', '[]', 1, ?)",
            _ =>
                "INSERT OR IGNORE INTO dialplan_rules \
                 (tenant_id, name, layer, profile_name, match_expr, caller_match, prio, strip, \
                  target, action_json, app_chain, enabled, description) \
                 VALUES (1, $1, 'biz', 'internal', '=3500', '', 5, 0, \
                         'conference:3500@default', '{}', '[]', 1, $2)",
        };
        let _ = sqlx::query(sql)
            .bind("会议室 3500 直入")
            .bind("拨 3500 直接进入默认会议室 conference:3500@default")
            .execute(pool).await;
    }

    // ================ 默认分机队列 + 3300 拨号规则 ================
    // 全新库开箱即用：queues 为空时建默认队列 'support'（对齐 extensions 的
    // “空表才 seed”策略），并幂等补一条“拨 3300 进入该队列”的拨号规则。
    // prio=5 高于内置 ^\d{4}$ 分机直呼（prio=10），确保 3300 走队列而不是被当成分机。
    let queue_count: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM queues")
        .fetch_one(pool).await.unwrap_or(0);
    if queue_count == 0 {
        info!("queues is empty — seeding default extension queue 'support'");
        let sql = match backend {
            "postgres" =>
                "INSERT INTO queues \
                 (tenant_id, name, enabled, ring_strategy, max_wait_sec, wrap_time_s, require_skill, overflow, moh_sound, members_json, description) \
                 VALUES (1, $1, 1, 'ringall', 600, 30, '', '', 'default', '[]', $2) \
                 ON CONFLICT (tenant_id, name) DO NOTHING",
            "mysql" =>
                "INSERT IGNORE INTO queues \
                 (tenant_id, name, enabled, ring_strategy, max_wait_sec, wrap_time_s, require_skill, overflow, moh_sound, members_json, description) \
                 VALUES (1, ?, 1, 'ringall', 600, 30, '', '', 'default', '[]', ?)",
            _ =>
                "INSERT OR IGNORE INTO queues \
                 (tenant_id, name, enabled, ring_strategy, max_wait_sec, wrap_time_s, require_skill, overflow, moh_sound, members_json, description) \
                 VALUES (1, $1, 1, 'ringall', 600, 30, '', '', 'default', '[]', $2)",
        };
        let _ = sqlx::query(sql)
            .bind("support")
            .bind("默认客服队列（ringall 全员振铃，初始无成员，请在队列管理中添加座席分机）")
            .execute(pool).await;
    } else {
        info!("queues already has {queue_count} rows — skipping default queue seed");
    }
    {
        let sql = match backend {
            "postgres" =>
                "INSERT INTO dialplan_rules \
                 (tenant_id, name, layer, profile_name, match_expr, caller_match, prio, strip, \
                  target, action_json, app_chain, enabled, description) \
                 VALUES (1, $1, 'biz', 'internal', '=3300', '', 5, 0, \
                         'queue:support', '{}', '[]', 1, $2) \
                 ON CONFLICT (tenant_id, name) DO NOTHING",
            "mysql" =>
                "INSERT IGNORE INTO dialplan_rules \
                 (tenant_id, name, layer, profile_name, match_expr, caller_match, prio, strip, \
                  target, action_json, app_chain, enabled, description) \
                 VALUES (1, ?, 'biz', 'internal', '=3300', '', 5, 0, \
                         'queue:support', '{}', '[]', 1, ?)",
            _ =>
                "INSERT OR IGNORE INTO dialplan_rules \
                 (tenant_id, name, layer, profile_name, match_expr, caller_match, prio, strip, \
                  target, action_json, app_chain, enabled, description) \
                 VALUES (1, $1, 'biz', 'internal', '=3300', '', 5, 0, \
                         'queue:support', '{}', '[]', 1, $2)",
        };
        let _ = sqlx::query(sql)
            .bind("分机队列 3300 直入")
            .bind("拨 3300 进入默认客服队列 queue:support（请在队列管理中添加座席分机）")
            .execute(pool).await;
    }

    // ================ web_users (Web admin login users) ================
    // Web admin backend login account table: username + role(L0/L1/L2) + argon2id PHC.
    // Completely independent from extensions (SIP extensions): extensions store SIP Digest ha1,
    // web_users store Web admin login argon2id password hashes.
    // Account source priority: DB web_users table -> if empty, fallback to AuthSvc in-memory AccountStore.
    let wu_ddl = match backend {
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

    /* ★ P1-32: 老库 migration — 复用跨后端 ensure_column，兼容 MySQL 8.0（不支持 ADD COLUMN IF NOT EXISTS） */
    ensure_column(pool, backend, "web_users", "tenant_id", "INTEGER", "BIGINT", "BIGINT").await;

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
        // 安全修复：禁止把明文 Admin API Key 写入持久化日志（避免日志外泄导致全站接管）
        let prefix: String = raw_key.chars().take(16).collect();
        tracing::warn!(
            key_prefix = %prefix,
            "REQ-EXT-API-001: first-time ext_api_keys table initialized (raw key redacted from logs; \
             create or rotate API keys via Web Console -> External API -> API Keys)"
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

    // ================ 默认 IVR（分机拨 3000）种子 ================
    // 首次启动（ivr_menus 为空）自动创建 main_menu + 拨号规则 ^3000$ → local:ivr。
    // 语音文件：nsbcd 工作目录 prompts/ivr/*.wav（仓库自带 prompts/ivr/，由
    // scripts/gen_ivr_prompts.ps1 生成），节点 prompt 用相对路径 ivr/xxx.wav，
    // C 侧解析顺序 <data_dir>/prompts/ivr/xxx.wav → <cwd>/prompts/ivr/xxx.wav。
    // 分机号取自默认分机段 1000-1019：0=前台 1000，销售 1001/1002，
    // 技术支持 1003/1004，总机 1008。
    let ivr_count: (i64,) = sqlx::query_as("SELECT COUNT(*) FROM ivr_menus")
        .fetch_one(pool).await.unwrap_or((0,));
    if ivr_count.0 == 0 {
        let nodes_json = concat!(
            r#"[{"name":"main","prompt":"ivr/welcome.wav","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,"#,
            r#""choices":[{"key":"1","act":"submenu","arg":"sales"},{"key":"2","act":"submenu","arg":"support"},"#,
            r#"{"key":"3","act":"submenu","arg":"operator"},{"key":"0","act":"transfer","arg":"1000"},"#,
            r#"{"key":"9","act":"play","arg":"ivr/goodbye.wav"},{"key":"*","act":"submenu","arg":"main"}],"#,
            r#""timeout_action":{"act":"play","arg":"ivr/timeout.wav"},"invalid_action":{"act":"play","arg":"ivr/invalid.wav"}},"#,
            r#"{"name":"sales","prompt":"ivr/menu_sales.wav","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,"#,
            r#""choices":[{"key":"1","act":"transfer","arg":"1001"},{"key":"2","act":"transfer","arg":"1002"},"#,
            r#"{"key":"0","act":"submenu","arg":"main"}],"#,
            r#""timeout_action":{"act":"play","arg":"ivr/timeout.wav"},"invalid_action":{"act":"play","arg":"ivr/invalid.wav"}},"#,
            r#"{"name":"support","prompt":"ivr/menu_support.wav","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,"#,
            r#""choices":[{"key":"1","act":"transfer","arg":"1003"},{"key":"2","act":"transfer","arg":"1004"},"#,
            r#"{"key":"0","act":"submenu","arg":"main"}],"#,
            r#""timeout_action":{"act":"play","arg":"ivr/timeout.wav"},"invalid_action":{"act":"play","arg":"ivr/invalid.wav"}},"#,
            r#"{"name":"operator","prompt":"ivr/menu_operator.wav","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,"#,
            r#""choices":[{"key":"1","act":"transfer","arg":"1008"},{"key":"2","act":"transfer","arg":"1000"},"#,
            r#"{"key":"0","act":"submenu","arg":"main"}],"#,
            r#""timeout_action":{"act":"play","arg":"ivr/timeout.wav"},"invalid_action":{"act":"play","arg":"ivr/invalid.wav"}}]"#,
        );
        let seed_ivr = match backend {
            "postgres" =>
                "INSERT INTO ivr_menus (tenant_id, name, enabled, entry_node, nodes_json, \
                 timeout_sec, max_attempts, description) \
                 VALUES (1, $1, 1, $2, $3, 5, 3, $4) \
                 ON CONFLICT (tenant_id, name) DO NOTHING",
            "mysql" =>
                "INSERT IGNORE INTO ivr_menus (tenant_id, name, enabled, entry_node, nodes_json, \
                 timeout_sec, max_attempts, description) \
                 VALUES (1, ?, 1, ?, ?, 5, 3, ?)",
            _ =>
                "INSERT OR IGNORE INTO ivr_menus (tenant_id, name, enabled, entry_node, nodes_json, \
                 timeout_sec, max_attempts, description) \
                 VALUES (1, $1, 1, $2, $3, 5, 3, $4)",
        };
        let _ = sqlx::query(seed_ivr)
            .bind("main_menu").bind("main").bind(nodes_json)
            .bind("默认 IVR 主菜单 — 分机拨 3000 进入（首次启动自动创建，语音在 prompts/ivr/）")
            .execute(pool).await;
        tracing::info!("☎️ ivr_menus: seeded default menu 'main_menu' (entry=main, 4 nodes, prompts=prompts/ivr/)");
    }

    // 拨号规则种子：^3000$ → local:ivr（app_chain 指定菜单名）
    // ★ prio=0：比通用分机规则 ^\d{4}$(prio=10) 先命中，否则 3000 会被当成普通分机。
    let ivr_dp_count: (i64,) = sqlx::query_as(
        "SELECT COUNT(*) FROM dialplan_rules WHERE match_expr='^3000$' AND target='local:ivr'"
    ).fetch_one(pool).await.unwrap_or((0,));
    if ivr_dp_count.0 == 0 {
        let seed_ivr_dp = match backend {
            "postgres" =>
                "INSERT INTO dialplan_rules
                    (tenant_id, name, profile_name, match_expr, caller_match, prio, strip, target,
                     action_json, app_chain, enabled, description)
                 VALUES
                    (1, '默认 IVR 入口 3000', 'internal', '^3000$', '', 0, 0, 'local:ivr',
                     '{}', '[{\"app\":\"ivr\",\"data\":\"main_menu\"}]', 1,
                     '首次启动自动创建 — 分机拨 3000 进入 IVR（依赖 ivr_menus.main_menu 与 prompts/ivr/ 语音文件）')
                 ON CONFLICT (tenant_id, name) DO NOTHING",
            _ =>
                "INSERT OR IGNORE INTO dialplan_rules
                    (tenant_id, name, profile_name, match_expr, caller_match, prio, strip, target,
                     action_json, app_chain, enabled, description)
                 VALUES
                    (1, '默认 IVR 入口 3000', 'internal', '^3000$', '', 0, 0, 'local:ivr',
                     '{}', '[{\"app\":\"ivr\",\"data\":\"main_menu\"}]', 1,
                     '首次启动自动创建 — 分机拨 3000 进入 IVR（依赖 ivr_menus.main_menu 与 prompts/ivr/ 语音文件）')",
        };
        let _ = sqlx::query(seed_ivr_dp).execute(pool).await;
        tracing::info!("☎️ dialplan_rules: seeded default IVR entry (3000 → local:ivr, app_chain=[ivr:main_menu], prio=0)");
    }

    // ================ 默认外部路由决策（拨 4444 → ext_http）种子 ================
    // 拨 4444 时 C 侧 dp_execute 识别 target 前缀 external: → 同步 POST 呼叫上下文到
    // 外部路由服务（tools/ext_http_server.py，默认 127.0.0.1:8000/route），
    // 由外部应用决定下一步（demo：播 /root/welcome.eav 后转 extension:1001）。
    // app_chain 的 playback 是本地放音（183+SDP Early Media），外部返回 target 后再桥接。
    // ★ prio=5：必须小于通用 4 位分机规则 ^\d{4}$(prio=10)，否则 4444 会先被当分机抢走。
    {
        let seed_ext_http = match backend {
            "postgres" =>
                "INSERT INTO dialplan_rules
                    (tenant_id, name, profile_name, match_expr, caller_match, prio, strip, target,
                     action_json, app_chain, enabled, description)
                 VALUES
                    (1, '外部请求 4444', 'internal', '=4444', '', 5, 0,
                     'external:http://127.0.0.1:8000/route',
                     '{}', '[{\"app\":\"playback\",\"data\":\"/root/welcome.eav\"}]', 1,
                     '首次启动自动创建 — 拨 4444 交由外部路由服务决策（tools/ext_http_server.py:8000）')
                 ON CONFLICT (tenant_id, name) DO NOTHING",
            "mysql" =>
                "INSERT IGNORE INTO dialplan_rules
                    (tenant_id, name, profile_name, match_expr, caller_match, prio, strip, target,
                     action_json, app_chain, enabled, description)
                 VALUES
                    (1, '外部请求 4444', 'internal', '=4444', '', 5, 0,
                     'external:http://127.0.0.1:8000/route',
                     '{}', '[{\"app\":\"playback\",\"data\":\"/root/welcome.eav\"}]', 1,
                     '首次启动自动创建 — 拨 4444 交由外部路由服务决策（tools/ext_http_server.py:8000）')",
            _ =>
                "INSERT OR IGNORE INTO dialplan_rules
                    (tenant_id, name, profile_name, match_expr, caller_match, prio, strip, target,
                     action_json, app_chain, enabled, description)
                 VALUES
                    (1, '外部请求 4444', 'internal', '=4444', '', 5, 0,
                     'external:http://127.0.0.1:8000/route',
                     '{}', '[{\"app\":\"playback\",\"data\":\"/root/welcome.eav\"}]', 1,
                     '首次启动自动创建 — 拨 4444 交由外部路由服务决策（tools/ext_http_server.py:8000）')",
        };
        let _ = sqlx::query(seed_ext_http).execute(pool).await;
        tracing::info!("🌐 dialplan_rules: seeded default external routing entry (4444 → external:http://127.0.0.1:8000/route)");
    }

    // ====================================================================
    // NSBC 计费（需求 V1.2 P0）增量迁移
    //  - rate_tables.unit_price_uc（每周期单价，计费权威）+ rate_plan_id
    //  - rate_plan_entries.unit_price_uc
    //  - dialplan_rules / trunks：billing_account + rate_plan_id（每规则/每中继计费）
    //  - cdr：计费快照列（重算/补偿依据）
    //  - billing_transactions：call_start_ms + request_id（幂等键）
    // ADD COLUMN 在三种后端都不支持 "IF NOT EXISTS"（SQLite/MySQL），统一容错忽略。
    // ====================================================================
    {
        let cols: [(&str, &str, &str); 27] = [
            ("rate_tables", "unit_price_uc", "BIGINT NOT NULL DEFAULT 0"),
            ("rate_tables", "rate_plan_id",  "BIGINT NOT NULL DEFAULT 0"),
            ("rate_plan_entries", "unit_price_uc", "BIGINT NOT NULL DEFAULT 0"),
            ("dialplan_rules", "billing_account", "VARCHAR(64) NOT NULL DEFAULT ''"),
            ("dialplan_rules", "rate_plan_id", "BIGINT NOT NULL DEFAULT 0"),
            // 规则/中继上手动选定的"具体费率明细"（rate_plan_entries.id）。
            // 0 = 未锁定，按所选费率组内最长前缀 + 方向自动匹配。
            ("dialplan_rules", "rate_entry_id", "BIGINT NOT NULL DEFAULT 0"),
            ("trunks", "billing_account", "VARCHAR(64) NOT NULL DEFAULT ''"),
            ("trunks", "rate_plan_id", "BIGINT NOT NULL DEFAULT 0"),
            ("trunks", "rate_entry_id", "BIGINT NOT NULL DEFAULT 0"),
            ("cdr", "start_ms", "BIGINT"),
            ("cdr", "dir", "VARCHAR(16)"),
            ("cdr", "account_key", "VARCHAR(64)"),
            ("cdr", "trunk", "VARCHAR(32)"),
            /* 需求 V1.2 P0：中继分列 + 命中规则 + 计费归属腿（trunk 列冻结，新代码不写） */
            ("cdr", "trunk_in", "VARCHAR(32)"),
            ("cdr", "trunk_out", "VARCHAR(32)"),
            ("cdr", "rule_id", "BIGINT"),
            ("cdr", "bill_inbound", "SMALLINT"),
            ("cdr", "matched_prefix", "VARCHAR(24)"),
            ("cdr", "rate_plan_id", "BIGINT"),
            ("cdr", "billing_unit", "INT"),
            ("cdr", "unit_price_uc", "BIGINT"),
            ("cdr", "cycles", "INT"),
            ("cdr", "charge_uc", "BIGINT"),
            ("cdr", "cost_uc", "BIGINT"),
            ("cdr", "rate_snapshot", "TEXT"),
            ("billing_transactions", "call_start_ms", "BIGINT"),
            ("billing_transactions", "request_id", "VARCHAR(64)"),
        ];
        for (table, col, def) in cols {
            let sql = match backend {
                "postgres" => format!("ALTER TABLE {} ADD COLUMN IF NOT EXISTS {} {}", table, col, def),
                "sqlite"   => format!("ALTER TABLE {} ADD COLUMN {} {}", table, col, def),
                _          => format!("ALTER TABLE {} ADD COLUMN {} {}", table, col, def),
            };
            let _ = sqlx::query(&sql).execute(pool).await;
        }
        // 旧的两列幂等索引 -> 三列（Call-ID 复用不再漏扣）。MySQL 无 IF NOT EXISTS，失败忽略。
        match backend {
            "postgres" => {
                let _ = sqlx::query("ALTER TABLE billing_transactions DROP CONSTRAINT IF EXISTS uq_bt_account_call").execute(pool).await;
            }
            "sqlite" => {
                let _ = sqlx::query("DROP INDEX IF EXISTS uq_bt_account_call").execute(pool).await;
            }
            _ => {
                let _ = sqlx::query("ALTER TABLE billing_transactions DROP INDEX uq_bt_account_call").execute(pool).await;
            }
        }
        let _ = sqlx::query(
            "CREATE UNIQUE INDEX IF NOT EXISTS uq_bt_account_call_start \
             ON billing_transactions (account_id, call_id, call_start_ms)"
        ).execute(pool).await;

        // ------------------------------------------------------------------
        // 报表索引（需求 V1.2 §5.5）：cdr 7 条 + billing_transactions 1 条 = 8 条。
        // 全部走 ensure_index（SQLite/PG 用 IF NOT EXISTS，MySQL 查 information_schema
        // 先判存在），复合索引必须独立语句，不能用循环拼。
        // 第 7 条 cdr(trunk,start_ms) 专供历史回推分支（§4.4.1），禁止在 WHERE 写 COALESCE。
        // ------------------------------------------------------------------
        for (name, cols) in [
            ("idx_cdr_start_ms",      "start_ms"),
            ("idx_cdr_account_ms",    "account_key, start_ms"),
            ("idx_cdr_trunk_in_ms",   "trunk_in, start_ms"),
            ("idx_cdr_trunk_out_ms",  "trunk_out, start_ms"),
            ("idx_cdr_rule_ms",       "rule_id, start_ms"),
            ("idx_cdr_plan_prefix_ms","rate_plan_id, matched_prefix, start_ms"),
            ("idx_cdr_trunk_ms",      "trunk, start_ms"),
        ] {
            ensure_index(pool, backend, name, "cdr", cols).await;
        }
        ensure_index(pool, backend, "idx_bt_tx_call", "billing_transactions",
                     "tx_type, call_start_ms").await;

        // P0 口径收敛（D-01/D-02/D-05）：步长只允许 6/60；最小收费 0；接通费 0。
        // 历史行 unit_price_uc 保持 0 → C 侧走分钟价回退，不改变既有计费结果。
        // 幂等：每启动执行一次，已收敛的行不受影响。
        for sql in [
            "UPDATE rate_tables SET bill_inc_s = 60 WHERE bill_inc_s NOT IN (6, 60)",
            "UPDATE rate_tables SET min_bill_s = 0",
            "UPDATE rate_tables SET connect_fee_uc = 0",
            "UPDATE rate_plan_entries SET bill_inc_s = 60 WHERE bill_inc_s NOT IN (6, 60)",
            "UPDATE rate_plan_entries SET min_bill_s = 0",
            "UPDATE rate_plan_entries SET connect_fee_uc = 0",
        ] {
            let _ = sqlx::query(sql).execute(pool).await;
        }
    }

    // ====================================================================
    // 计费默认数据（开箱可试）：
    //   1) 呼出账户 + 呼入账户，各 10 万元（余额单位微元：100_000 元 × 1e6）
    //   2) 默认费率 0-9 前缀，0.1 元/分钟（每 60 秒 100000 微元，无最低消费）
    //   3) 现有出局规则（target=trunk:/gateway:/route:）自动挂呼出账户
    //   4) 所有中继自动挂呼入账户（落实"每条中继都要计费"）
    //   5) trunks 为空时种一条 disabled 的默认中继，展示呼入账户绑定关系
    //
    // 全部幂等：只插入不存在的行、只填充为空的计费配置，绝不覆盖用户已配置的值。
    // ====================================================================
    {
        // 1) 单一默认计费账户 default。
        //    历史上有 tenant:1:outbound:default / tenant:1:inbound:default 两个种子账户，
        //    各带 10 万元"名义余额"（无账本流水支撑），删除后又被这里重新种回来，
        //    造成余额重复计入。现在统一成一个 default 账户，余额为 0，
        //    由操作员在「账户管理」里充值；费率组也绑在这个账户上。
        let acct_sql = match backend {
            "mysql" =>
                "INSERT IGNORE INTO accounts (account_key, balance_uc, credit_limit_uc, description, display_name) \
                 VALUES (?, 0, 0, ?, ?)",
            _ =>
                "INSERT INTO accounts (account_key, balance_uc, credit_limit_uc, description, display_name) \
                 VALUES ($1, 0, 0, $2, $3) ON CONFLICT (account_key) DO NOTHING",
        };
        let _ = sqlx::query(acct_sql)
            .bind("default")
            .bind("统一计费账户：拨号规则 / 中继都指向它，费率组绑定在它上面")
            .bind("默认账户")
            .execute(pool).await;
        tracing::info!("💰 billing: default billing account ensured (single account, balance 0)");

        // 2) 不再种"全局兜底费率"。
        //    费率统一跟随账户的费率组（accounts.rate_plan_id → rate_plan_entries），
        //    全局 rate_tables 只作为历史兼容表保留；空表时未绑费率组的呼叫会被严格拒绝，
        //    这正是"必须先给账户配资费"的预期行为。
        tracing::info!("💰 billing: global fallback rates skipped (rates live in account-bound plans)");

        // 3) 出局规则自动挂 default 账户（只填空值）。
        //    只认"明确指向中继/网关/路由"的目标：
        //      - trunk: / gateway: / route: 前缀
        //      - 或者 target 就是某条中继的名字
        //    纯号码、${1} 变量、extension:/local:/ivr:/queue:/conference:/app: 一律不挂
        //    （内部分机互拨不应扣呼出账户）。
        for sql in [
            "UPDATE dialplan_rules SET billing_account = 'default' \
             WHERE (billing_account IS NULL OR billing_account = '') \
               AND (target LIKE 'trunk:%' OR target LIKE 'gateway:%' OR target LIKE 'route:%')",
            "UPDATE dialplan_rules SET billing_account = 'default' \
             WHERE (billing_account IS NULL OR billing_account = '') \
               AND target IN (SELECT name FROM trunks)",
        ] {
            let _ = sqlx::query(sql).execute(pool).await;
        }

        // 4) 所有中继自动挂 default 账户（每一条中继都要计费）
        let _ = sqlx::query(
            "UPDATE trunks SET billing_account = 'default' \
             WHERE billing_account IS NULL OR billing_account = ''"
        ).execute(pool).await;

        // 5) 没有任何中继时种一条 disabled 占位中继，便于在 UI 中看到呼入账户绑定
        let trunk_count: i64 = sqlx::query_scalar("SELECT COUNT(*) FROM trunks")
            .fetch_one(pool).await.unwrap_or(0);
        if trunk_count == 0 {
            let trunk_sql = match backend {
                "mysql" =>
                    "INSERT IGNORE INTO trunks \
                     (tenant_id, name, host, enabled, billing_account, description) \
                     VALUES (1, 'default', '', 0, 'default', ?)",
                _ =>
                    "INSERT INTO trunks \
                     (tenant_id, name, host, enabled, billing_account, description) \
                     VALUES (1, 'default', '', 0, 'default', $1) \
                     ON CONFLICT (tenant_id, name) DO NOTHING",
            };
            let _ = sqlx::query(trunk_sql)
                .bind("默认入中继占位（未启用）：填写 host 并启用后，呼入按默认账户计费")
                .execute(pool).await;
            tracing::info!("💰 billing: seeded placeholder trunk 'default' (disabled)");
        }
    }

    // 历史话单列回填（需求 V1.2 §5.2）：幂等，无待回填行时只做一次索引命中的空查询。
    backfill_cdr_columns(pool, backend).await;

    Ok(())
}
