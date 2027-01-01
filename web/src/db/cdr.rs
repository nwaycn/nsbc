//! CDR 话单查询、威胁 metadata 解析与录音列表查询（从 db/mod.rs 拆出）。

use sqlx::{Any, Pool, Row};

use super::builder::{like_contains, Filters, SqlParam};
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
    /* 双腿号码（从 metadata JSON 解析）：bridge 场景 to 只剩 B 腿，
     * `originate user/1004 &bridge(user/1005)` 的 1004 只在这两个字段里 */
    pub a_leg_number: Option<String>,
    pub b_leg_number: Option<String>,
    /* ---- 计费快照（END 落库；重算公式 charge = unit_price_uc × ceil(billsec/billing_unit)）---- */
    pub account_key: Option<String>,
    pub matched_prefix: Option<String>,
    pub rate_plan_id: Option<i64>,
    pub billing_unit: Option<i64>,
    pub unit_price_uc: Option<i64>,
    pub cycles: Option<i64>,
    pub charge_uc: Option<i64>,
    /* ---- 需求 V1.2：时间轴 / 来源方向 / 中继分列 / 命中规则 / 计费归属腿 ---- */
    pub start_ms: Option<i64>,
    /// 来源方向（四个值：inbound/outbound/internal/unknown），不是中继方向
    pub dir: Option<String>,
    pub rule_id: Option<i64>,
    pub rule_name: Option<String>,
    pub trunk_in: Option<String>,
    pub trunk_out: Option<String>,
    /// 计费归属腿：1=入中继、0=出中继、NULL=历史/内部/未知
    pub bill_inbound: Option<i64>,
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
    /* ---- 需求 V1.2 §7.2 增量筛选 ---- */
    /// 按 start_ms 过滤（左闭右开 [from_ms, to_ms)）
    pub from_ms: Option<i64>,
    pub to_ms: Option<i64>,
    /// 计费账户精确匹配
    pub account_key: Option<String>,
    /// 来源方向：只接受 inbound / outbound（internal / unknown 通过不传看到）
    pub dir: Option<String>,
    /// 入/出中继：新列段 + 历史回推段（trunk + dir 常量）两段 OR，禁止 COALESCE
    pub trunk_in: Option<String>,
    pub trunk_out: Option<String>,
    /// 命中规则 id；0 = 未命中（用 COALESCE(rule_id,0) 覆盖 NULL/0 两种历史形态）
    pub rule_id: Option<i64>,
    pub rate_plan_id: Option<i64>,
    /// 费用闭区间（微元）
    pub charge_min_uc: Option<i64>,
    pub charge_max_uc: Option<i64>,
    /// 是否接通三态：None=全部、Some(true)=billsec>0、Some(false)=billsec=0
    pub answered: Option<bool>,
    /* ★ P1-32: None=不过滤（L0 平台管理员跨租户）；Some(id)=租户内账号必须匹配 */
    pub tenant_id: Option<i64>,
}

impl CdrQuery {
    pub fn normalized(self) -> Self {
        Self {
            // 上限放到导出档（默认 10 万），列表分页由路由层传 20/50/100 控制
            limit: self.limit.clamp(1, 200_000),
            offset: self.offset.max(0),
            ..self
        }
    }
}

/// Execute CDR query（通过只收 `&'static str` 完整子句的 [`Filters`] 构造动态 WHERE，所见即所得且防注入）。
pub async fn query_cdrs(
    pool: &Pool<Any>,
    q: &CdrQuery,
    backend: &str,
) -> Result<(Vec<CdrRow>, i64), sqlx::Error> {
    let q = q.clone().normalized();

    let mut filters = Filters::new();

    /* ★ P1-32: 租户过滤强制在最前面（L0=None 不过滤）；兼容 JSON 畸形行与数字/字符串类型 */
    if let Some(tid) = q.tenant_id {
        let predicate = match backend {
            "mysql" => {
                "JSON_VALID(metadata) AND JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.tenant_id')) = ?"
            }
            "postgres" => "metadata LIKE '{%' AND (metadata::jsonb ->> 'tenant_id') = ?",
            _ => "json_valid(metadata) AND CAST(json_extract(metadata, '$.tenant_id') AS TEXT) = ?",
        };
        filters.and(predicate, tid.to_string());
    }

    if let Some(c) = &q.caller {
        filters.and("caller LIKE ? ESCAPE '!'", like_contains(c));
    }
    if let Some(c) = &q.callee {
        filters.and("callee LIKE ? ESCAPE '!'", like_contains(c));
    }
    if let Some(cid) = &q.call_id {
        filters.and("call_id LIKE ? ESCAPE '!'", like_contains(cid));
    }
    if let Some(f) = &q.from {
        filters.and("start_time >= ?", f);
    }
    if let Some(t) = &q.to {
        filters.and("start_time <= ?", t);
    }
    /* ---- 需求 V1.2 §7.2：start_ms 左闭右开 + 多维筛选 ---- */
    if let Some(v) = q.from_ms {
        filters.and("start_ms >= ?", v);
    }
    if let Some(v) = q.to_ms {
        filters.and("start_ms < ?", v);
    }
    if let Some(v) = &q.account_key {
        filters.and("account_key = ?", v);
    }
    if let Some(v) = &q.dir {
        filters.and("dir = ?", v);
    }
    if let Some(v) = q.rule_id {
        /* 0 = 未命中规则，NULL 与 0 都算未命中（历史行 rule_id 为 NULL） */
        filters.and("COALESCE(rule_id, 0) = ?", v);
    }
    if let Some(v) = q.rate_plan_id {
        filters.and("rate_plan_id = ?", v);
    }
    if let Some(v) = q.charge_min_uc {
        filters.and("charge_uc >= ?", v);
    }
    if let Some(v) = q.charge_max_uc {
        filters.and("charge_uc <= ?", v);
    }
    match q.answered {
        Some(true) => { filters.raw("billsec > 0"); }
        Some(false) => { filters.raw("billsec = 0"); }
        None => {}
    }
    /* 中继筛选 = 新列段 OR 历史回推段（§7.2）：
     *   新列段走 idx_cdr_trunk_in_ms / idx_cdr_trunk_out_ms；
     *   历史段 dir 是常量（inbound/outbound），走 idx_cdr_trunk_ms；
     *   两段各自可索引，禁止在 WHERE 里写 COALESCE（不走索引）。
     *   优先级 1（两侧都非空）与优先级 7（无中继名）都不匹配任何 trunk_* 搜索。 */
    if let Some(v) = &q.trunk_in {
        filters.and2(
            "((trunk_in = ? AND trunk_out IS NULL) \
              OR (trunk_in IS NULL AND trunk_out IS NULL AND trunk = ? AND dir = 'inbound'))",
            v.clone(),
            v.clone(),
        );
    }
    if let Some(v) = &q.trunk_out {
        filters.and2(
            "((trunk_out = ? AND trunk_in IS NULL) \
              OR (trunk_in IS NULL AND trunk_out IS NULL AND trunk = ? AND dir = 'outbound'))",
            v.clone(),
            v.clone(),
        );
    }
    /* REQ-SEC-005: disposition filter — cause_text 列就是 "answered"/"failed"/"busy" */
    if let Some(d) = &q.disposition {
        filters.and("cause_text = ?", d);
    }
    if let Some(want) = q.is_malicious {
        match backend {
            "postgres" => {
                let predicate = if want == 1 {
                    "COALESCE(metadata ~ '\"is_malicious\"[[:space:]]*:[[:space:]]*1([[:space:],}]|$)', FALSE)"
                } else if want == 0 {
                    "NOT COALESCE(metadata ~ '\"is_malicious\"[[:space:]]*:[[:space:]]*1([[:space:],}]|$)', FALSE)"
                } else {
                    "FALSE"
                };
                filters.raw(predicate);
            }
            "mysql" => {
                filters.and(
                    "CASE WHEN JSON_TYPE(JSON_EXTRACT(metadata, '$.is_malicious')) = 'INTEGER' \
                     THEN CAST(JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.is_malicious')) AS SIGNED) \
                     ELSE 0 END = ?",
                    want,
                );
            }
            _ => {
                filters.and(
                    "CASE WHEN json_valid(metadata) THEN \
                       CASE WHEN json_type(metadata, '$.is_malicious') = 'integer' \
                         THEN CAST(json_extract(metadata, '$.is_malicious') AS INTEGER) \
                         ELSE 0 END \
                     ELSE 0 END = ?",
                    want,
                );
            }
        }
    }
    if let Some(ip) = &q.from_ip {
        let predicate = match backend {
            "mysql" => {
                "LOCATE(LOWER(?), LOWER(CASE WHEN JSON_TYPE(JSON_EXTRACT(metadata, '$.from_ip')) = 'STRING' \
                 THEN JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.from_ip')) ELSE '' END)) > 0"
            }
            "postgres" => {
                "strpos(LOWER(COALESCE(substring(metadata from '\"from_ip\"[[:space:]]*:[[:space:]]*\"([^\"]*)\"'), '')), LOWER(?)) > 0"
            }
            _ => {
                "instr(LOWER(CASE WHEN json_valid(metadata) THEN \
                   CASE WHEN json_type(metadata, '$.from_ip') = 'text' \
                     THEN json_extract(metadata, '$.from_ip') ELSE '' END \
                 ELSE '' END), LOWER(?)) > 0"
            }
        };
        filters.and(predicate, ip);
    }

    // 数值过滤：直接按 i64 绑定（String 绑定 INTEGER 列在 PostgreSQL 上会 500）
    if let Some(min) = q.duration_min {
        filters.and("duration_sec >= ?", min);
    }
    if let Some(max) = q.duration_max {
        filters.and("duration_sec <= ?", max);
    }

    // Count 与分页共享同一份 Filters，占位符与参数绑定 100% 同步
    let count_sql = filters.render("SELECT COUNT(*) FROM cdr", "", backend);
    let total: i64 = filters
        .bind_query_scalar::<i64>(&count_sql, &[])
        .fetch_one(pool)
        .await?;

    /* ---- 动态 ORDER BY（编译期 &'static str 白名单）----
     * 默认排序 §FR-CDR-13：start_ms DESC NULLS LAST, id DESC。
     * PG 的 DESC 默认 NULLS FIRST，异常行（start_ms 为 NULL）会顶到首屏，必须显式写；
     * MySQL 不支持 `NULLS LAST` 语法，用 `start_ms IS NULL` 升序等价表达。 */
    let order_limit: &'static str = match (q.sort_by.as_deref(), q.sort_dir.as_deref()) {
        (Some("duration" | "duration_sec"), Some("asc")) => {
            "ORDER BY duration_sec ASC, start_time DESC LIMIT ? OFFSET ?"
        }
        (Some("duration" | "duration_sec"), _) => {
            "ORDER BY duration_sec DESC, start_time DESC LIMIT ? OFFSET ?"
        }
        (Some("answer" | "answer_time"), Some("asc")) => {
            "ORDER BY answer_time ASC, start_time DESC LIMIT ? OFFSET ?"
        }
        (Some("answer" | "answer_time"), _) => {
            "ORDER BY answer_time DESC, start_time DESC LIMIT ? OFFSET ?"
        }
        (Some("billsec"), Some("asc")) => "ORDER BY billsec ASC, start_time DESC LIMIT ? OFFSET ?",
        (Some("billsec"), _) => "ORDER BY billsec DESC, start_time DESC LIMIT ? OFFSET ?",
        (Some("charge_uc"), Some("asc")) => "ORDER BY charge_uc ASC, start_time DESC LIMIT ? OFFSET ?",
        (Some("charge_uc"), _) => "ORDER BY charge_uc DESC, start_time DESC LIMIT ? OFFSET ?",
        (Some("caller"), Some("asc")) => "ORDER BY caller ASC, start_time DESC LIMIT ? OFFSET ?",
        (Some("caller"), _) => "ORDER BY caller DESC, start_time DESC LIMIT ? OFFSET ?",
        (Some("callee"), Some("asc")) => "ORDER BY callee ASC, start_time DESC LIMIT ? OFFSET ?",
        (Some("callee"), _) => "ORDER BY callee DESC, start_time DESC LIMIT ? OFFSET ?",
        (Some("start_time"), Some("asc")) => "ORDER BY start_time ASC, id ASC LIMIT ? OFFSET ?",
        (Some("start_time"), _) => "ORDER BY start_time DESC, id DESC LIMIT ? OFFSET ?",
        (_, Some("asc")) => "ORDER BY start_ms ASC, id ASC LIMIT ? OFFSET ?",
        _ => {
            if backend == "mysql" {
                "ORDER BY start_ms IS NULL ASC, start_ms DESC, id DESC LIMIT ? OFFSET ?"
            } else {
                "ORDER BY start_ms DESC NULLS LAST, id DESC LIMIT ? OFFSET ?"
            }
        }
    };

    let rows_sql = filters.render(
        "SELECT call_id, a_call_id, b_call_id, caller, callee, \
                start_time, answer_time, end_time, duration_sec, billsec, \
                cause_code, cause_text, leg_a_final, leg_b_final, metadata, \
                account_key, matched_prefix, rate_plan_id, billing_unit, \
                unit_price_uc, cycles, charge_uc, \
                start_ms, dir, rule_id, trunk_in, trunk_out, bill_inbound \
         FROM cdr",
        order_limit,
        backend,
    );
    let page_params = [SqlParam::I64(q.limit as i64), SqlParam::I64(q.offset as i64)];
    let rows_raw: Vec<CdrRowRaw> = filters
        .bind_query_as::<CdrRowRaw>(&rows_sql, &page_params)
        .fetch_all(pool)
        .await?;

    /* 规则名映射（dialplan_rules 是配置小表，一次全量拉取即可）：
     * 规则已删 → None，前端展示 `规则#<id>`；rule_id 为空/0 → 「未命中规则」。 */
    let mut rule_names: std::collections::HashMap<i64, String> = std::collections::HashMap::new();
    {
        let sql = fix_ph("SELECT id, name FROM dialplan_rules", backend);
        if let Ok(list) = sqlx::query_as::<_, (i64, String)>(&sql).fetch_all(pool).await {
            for (id, name) in list {
                rule_names.insert(id, name);
            }
        }
    }

    let rows: Vec<CdrRow> = rows_raw.into_iter()
        .map(|raw| {
            let (is_mal, threat_reason, from_ip, a_leg_number, b_leg_number) = parse_meta(&raw.metadata);
            let rule_name = raw.rule_id.and_then(|id| rule_names.get(&id).cloned());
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
                a_leg_number,
                b_leg_number,
                account_key: raw.account_key,
                matched_prefix: raw.matched_prefix,
                rate_plan_id: raw.rate_plan_id,
                billing_unit: raw.billing_unit,
                unit_price_uc: raw.unit_price_uc,
                cycles: raw.cycles,
                charge_uc: raw.charge_uc,
                start_ms: raw.start_ms,
                dir: raw.dir,
                rule_id: raw.rule_id,
                rule_name,
                trunk_in: raw.trunk_in,
                trunk_out: raw.trunk_out,
                bill_inbound: raw.bill_inbound,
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
    account_key: Option<String>,
    matched_prefix: Option<String>,
    rate_plan_id: Option<i64>,
    billing_unit: Option<i64>,
    unit_price_uc: Option<i64>,
    cycles: Option<i64>,
    charge_uc: Option<i64>,
    start_ms: Option<i64>,
    dir: Option<String>,
    rule_id: Option<i64>,
    trunk_in: Option<String>,
    trunk_out: Option<String>,
    bill_inbound: Option<i64>,
}

/// 从 metadata JSON 解析 is_malicious (u8) + threat_reason + from_ip + 双腿号码。
/// metadata 格式固定由 insert_cdr 的 meta_obj 生成：
///   {"tenant":..., "is_malicious":0|1, "threat_reason":"ban"|"blacklist"|null, "from_ip":"1.2.3.4", ...}
/// 解析失败（JSON 损坏 / key 不存在 / 旧数据）→ 默认 is_malicious=0, 其余 None。
type MetaExtra = (u8, Option<String>, Option<String>, Option<String>, Option<String>);

fn parse_meta(meta: &Option<String>) -> MetaExtra {
    let Some(s) = meta else { return (0, None, None, None, None); };
    let Ok(v) = serde_json::from_str::<serde_json::Value>(s) else { return (0, None, None, None, None); };
    let is_mal = v.get("is_malicious").and_then(|x| x.as_u64()).unwrap_or(0) as u8;
    let threat = v.get("threat_reason").and_then(|x| x.as_str())
        .filter(|s| !s.is_empty())
        .map(|s| s.to_string());
    let from_ip = v.get("from_ip").and_then(|x| x.as_str())
        .filter(|s| !s.is_empty())
        .map(|s| s.to_string());
    let a_leg = v.get("a_leg_number").and_then(|x| x.as_str())
        .filter(|s| !s.is_empty())
        .map(|s| s.to_string());
    let b_leg = v.get("b_leg_number").and_then(|x| x.as_str())
        .filter(|s| !s.is_empty())
        .map(|s| s.to_string());
    (is_mal, threat, from_ip, a_leg, b_leg)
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
    let (select_sql, has_rec_sql): (&'static str, &'static str) = match backend {
        "postgres" => (
            "SELECT call_id, caller, callee, start_time, end_time, duration_sec, \
                    cause_code, cause_text, metadata, \
                    CASE WHEN metadata LIKE '{%' THEN (metadata::jsonb ->> 'rec_path') ELSE NULL END AS rec_path \
             FROM cdr",
            "metadata LIKE '{%' AND COALESCE(metadata::jsonb ->> 'rec_path', '') != ''",
        ),
        "mysql" => (
            "SELECT call_id, caller, callee, start_time, end_time, duration_sec, \
                    cause_code, cause_text, metadata, \
                    JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.rec_path')) AS rec_path \
             FROM cdr",
            "JSON_VALID(metadata) AND JSON_TYPE(JSON_EXTRACT(metadata, '$.rec_path')) = 'STRING' AND JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.rec_path')) != ''",
        ),
        _ => (
            "SELECT call_id, caller, callee, start_time, end_time, duration_sec, \
                    cause_code, cause_text, metadata, \
                    json_extract(metadata, '$.rec_path') AS rec_path \
             FROM cdr",
            "json_valid(metadata) AND COALESCE(json_extract(metadata, '$.rec_path'), '') != ''",
        ),
    };

    let mut filters = Filters::new();
    filters.raw(has_rec_sql);

    /* ★ P1-32: 租户过滤（同 CDR，补齐 '=' 运算符及 PG jsonb/SQLite json_valid 防护） */
    if let Some(tid) = q.tenant_id {
        let predicate = match backend {
            "mysql" => "JSON_VALID(metadata) AND JSON_UNQUOTE(JSON_EXTRACT(metadata, '$.tenant_id')) = ?",
            "postgres" => "metadata LIKE '{%' AND (metadata::jsonb ->> 'tenant_id') = ?",
            _ => "json_valid(metadata) AND CAST(json_extract(metadata, '$.tenant_id') AS TEXT) = ?",
        };
        filters.and(predicate, tid.to_string());
    }

    if let Some(c) = &q.caller {
        filters.and("caller LIKE ? ESCAPE '!'", like_contains(c));
    }
    if let Some(c) = &q.callee {
        filters.and("callee LIKE ? ESCAPE '!'", like_contains(c));
    }
    if let Some(f) = &q.from {
        filters.and("start_time >= ?", f);
    }
    if let Some(t) = &q.to {
        filters.and("start_time <= ?", t);
    }

    // COUNT — 与 ROWS 共享同一 Filters
    let count_sql = filters.render("SELECT COUNT(*) FROM cdr", "", backend);
    let total: i64 = filters
        .bind_query_scalar::<i64>(&count_sql, &[])
        .fetch_one(pool)
        .await
        .unwrap_or(0);

    // ROWS
    let rows_sql = filters.render(select_sql, "ORDER BY start_time DESC LIMIT ? OFFSET ?", backend);
    let page_params = [SqlParam::I64(limit), SqlParam::I64(offset)];

    let mut out: Vec<RecordingRow> = Vec::new();
    let mut rows = filters
        .bind_query(&rows_sql, &page_params)
        .fetch_all(pool)
        .await?;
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
