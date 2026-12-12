//! CDR 话单查询、威胁 metadata 解析与录音列表查询（从 db/mod.rs 拆出）。

use sqlx::{Any, Pool, Row};

use super::dialect::fix_ph;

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
    /* ★ P1-32: None=不过滤（L0 平台管理员跨租户）；Some(id)=租户内账号必须匹配 */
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

    /* ★ P1-32: 租户过滤强制在最前面（L0=None 不过滤）；兼容 JSON 畸形行与数字/字符串类型 */
    if let Some(tid) = q.tenant_id {
        let predicate = match backend {
            "mysql" => {
                "JSON_VALID(metadata) AND JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.tenant_id')) = ?"
            }
            "postgres" => "metadata LIKE '{%' AND (metadata::jsonb ->> 'tenant_id') = ?",
            _ => "json_valid(metadata) AND CAST(json_extract(metadata, '$.tenant_id') AS TEXT) = ?",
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
            "CASE WHEN metadata LIKE '{%' THEN (metadata::jsonb ->> 'rec_path') ELSE NULL END",
            "metadata LIKE '{%' AND COALESCE(metadata::jsonb ->> 'rec_path', '') != ''",
        ),
        "mysql" => (
            "JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.rec_path'))",
            "JSON_VALID(metadata) AND JSON_TYPE(JSON_EXTRACT(metadata, '$.rec_path')) = 'STRING' AND JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.rec_path')) != ''",
        ),
        _ => (
            "json_extract(metadata, '$.rec_path')",
            "json_valid(metadata) AND COALESCE(json_extract(metadata, '$.rec_path'), '') != ''",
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

    /* ★ P1-32: 租户过滤（同 CDR，补齐 '=' 运算符及 PG jsonb/SQLite json_valid 防护） */
    if let Some(tid) = q.tenant_id {
        let predicate = match backend {
            "mysql" => "JSON_VALID(metadata) AND JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.tenant_id')) =",
            "postgres" => "metadata LIKE '{%' AND (metadata::jsonb ->> 'tenant_id') =",
            _ => "json_valid(metadata) AND CAST(json_extract(metadata, '$.tenant_id') AS TEXT) =",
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
        let caller: String            = row.try_get::<Option<String>, _>("caller").ok().flatten().unwrap_or_default();
        let callee: String            = row.try_get::<Option<String>, _>("callee").ok().flatten().unwrap_or_default();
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
