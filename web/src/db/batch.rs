//! C→Web 高频事件异步批量写入器与分桶聚合 flush（从 db/mod.rs 拆出）。

use std::sync::Arc;
use std::time::Duration;

use sqlx::{Any, Pool};
use tokio::sync::mpsc;
use tracing::{error, info, warn};

use super::dialect::{fix_ph, ms_to_iso};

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
        /* ---- 需求 V1.2：中继分列 + 命中规则 + 计费归属腿（None = 旧 C 未发送） ---- */
        rule_id: Option<i64>, trunk_in: Option<String>,
        trunk_out: Option<String>, bill_inbound: Option<i64>,
        /* ---- billing snapshot (END only) ---- */
        account_key: Option<String>, matched_prefix: Option<String>,
        rate_plan_id: Option<i64>, billing_unit: Option<i64>,
        unit_price_uc: Option<i64>, cycles: Option<i64>, charge_uc: Option<i64>,
        /* ---- 双腿号码（桥接场景 A/B 腿对端号码，落 metadata JSON） ---- */
        a_leg_number: Option<String>, b_leg_number: Option<String>,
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
///   - 队满：submit 侧 try_send → spawn fallback task（P1-35 Semaphore 限流）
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
        (
            Self {
                tx,
                pool,
                backend,
                fallback_sem: Arc::new(tokio::sync::Semaphore::new(Self::FALLBACK_MAX_CONCURRENT)),
                channel_full_count: Arc::new(std::sync::atomic::AtomicU64::new(0)),
            },
            rx,
        )
    }

    /// try_send — 队满时调用 fallback closure（通过 Semaphore 限流，防止 DB 抖动正反馈雪崩）。
    #[inline]
    pub fn try_send<F: FnOnce(Arc<tokio::sync::Semaphore>) -> bool>(
        &self,
        item: DbBatchItem,
        fallback: F,
    ) -> bool {
        match self.tx.try_send(item) {
            Ok(()) => true,
            Err(mpsc::error::TrySendError::Full(_item)) => {
                self.channel_full_count
                    .fetch_add(1, std::sync::atomic::Ordering::Relaxed);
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

                // 1) 接收通道消息：Some(item) 分类入桶；None 表示发送端已全部 drop，drain 后退出
                msg = rx.recv() => {
                    let Some(item) = msg else {
                        info!("db batch channel closed — draining remaining items");
                        if !sessions.is_empty()   { flush_sessions(&pool, backend, &mut sessions).await; }
                        if !registers.is_empty()  { flush_registers(&pool, backend, &mut registers).await; }
                        if !cdrs.is_empty()       { flush_cdrs(&pool, backend, &mut cdrs).await; }
                        if !runtimes.is_empty()   { flush_runtimes(&pool, backend, &mut runtimes).await; }
                        info!("db batch consumer exited");
                        break;
                    };

                    // 分类入桶
                    match &item {
                        DbBatchItem::Session { .. } => sessions.push(item),
                        DbBatchItem::Register { .. } => registers.push(item),
                        DbBatchItem::Cdr { .. } => cdrs.push(item),
                        DbBatchItem::Runtime { .. } => runtimes.push(item),
                    }

                    // Drain remaining（单轮最多凑齐一个批次上限，避免超 SQLite 参数上限）
                    let mut drained = 1usize;
                    while drained < DbBatch::MAX_BATCH {
                        match rx.try_recv() {
                            Ok(it) => {
                                drained += 1;
                                match &it {
                                    DbBatchItem::Session { .. } => sessions.push(it),
                                    DbBatchItem::Register { .. } => registers.push(it),
                                    DbBatchItem::Cdr { .. } => cdrs.push(it),
                                    DbBatchItem::Runtime { .. } => runtimes.push(it),
                                }
                            }
                            Err(mpsc::error::TryRecvError::Empty)
                            | Err(mpsc::error::TryRecvError::Disconnected) => break,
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

/// 同一批内同一 (call_id, start_ms) 的 start/answer/end 合并为一条。
///
/// 注意：DB 唯一键已改为 (call_id, start_time)，同一 SIP Call-ID 被客户端
/// 复用时（不同 start_ms）是两通不同的呼叫，必须保持为两行，不能按 call_id
/// 直接合并。因此这里的去重键改为 (call_id, start_ms)。
///
/// 以最后一条为基（END payload 最全），但把更早条目里的非零
/// `start_ms` / `answer_ms` / `end_ms` 补进来 —— 避免 END 行本身不带
/// answer 时间时，首次插入就把 `answer_time` 写成 NULL（跨批 COALESCE 兜不住）。
fn merge_cdr_entries(bucket: &mut Vec<DbBatchItem>) {
    use std::collections::HashMap;
    let mut index: HashMap<String, usize> = HashMap::new();
    let mut out: Vec<DbBatchItem> = Vec::with_capacity(bucket.len());

    for item in bucket.drain(..) {
        let key = match &item {
            DbBatchItem::Cdr { call_id, start_ms, .. } => {
                if *start_ms != 0 {
                    format!("{}\u{1}{}", call_id, start_ms)
                } else {
                    call_id.clone()
                }
            }
            _ => {
                out.push(item);
                continue;
            }
        };
        if let Some(&idx) = index.get(&key) {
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
            index.insert(key, out.len());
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
    if bucket.is_empty() { return; }
    let elapsed = std::time::Instant::now();

    // 同批内按 (user_name, instance_id) 去重，保留最后一条，避免 PG ON CONFLICT 报错
    let mut seen: std::collections::HashSet<(&str, &str)> = std::collections::HashSet::with_capacity(bucket.len());
    let mut items: Vec<&DbBatchItem> = Vec::with_capacity(bucket.len());
    for it in bucket.iter().rev() {
        if let DbBatchItem::Register { user_name, instance_id, .. } = it {
            if seen.insert((user_name.as_str(), instance_id.as_str())) {
                items.push(it);
            }
        }
    }
    items.reverse();
    let n = items.len();
    if n == 0 { return; }

    let now_ms = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    let updated_at = ms_to_iso(now_ms).unwrap_or_else(|| "1970-01-01T00:00:00.000Z".into());

    let mut expires_ats: Vec<String> = Vec::with_capacity(n);
    for &item in items.iter() {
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
    for (idx, &item) in items.iter().enumerate() {
        if let DbBatchItem::Register {
            user_name, contact, instance_id, agent,
            received_ip, received_port, nat_detected, public_contact, transport,
            ..
        } = item {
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
                 .bind(received_port.unwrap_or(0))
                 .bind(nat_detected.unwrap_or(0))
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

    // 24 列（11 原有 + 6 需求 V1.2 新列 start_ms/dir/rule_id/trunk_in/trunk_out/
    //        bill_inbound + 7 计费快照）
    const CDR_COLS: usize = 24;
    let placeholders: Vec<String> = (0..n_rows)
        .map(|i| (1..=CDR_COLS).map(|c| format!("${}", i * CDR_COLS + c)).collect::<Vec<_>>().join(","))
        .collect();
    let values_sql = placeholders.join("), (");

    // 去重后每个 call_id 只剩最后一条（phase=end，payload 最全），因此不会再出现
    // 同一语句命中同一行两次。COALESCE 仍保留：跨 batch 的 START/ANSWER 已落库时，
    // 后续 END 的 NULL 列不覆盖已有值。
    let sql = match backend {
        "mysql" => format!(
            "INSERT INTO cdr \
             (call_id, caller, callee, start_time, answer_time, end_time, \
              duration_sec, billsec, cause_code, cause_text, metadata, \
              start_ms, dir, rule_id, trunk_in, trunk_out, bill_inbound, \
              account_key, matched_prefix, rate_plan_id, billing_unit, unit_price_uc, cycles, charge_uc) \
             VALUES ({}) \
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
            values_sql
        ),
        _ => format!(
            "INSERT INTO cdr \
             (call_id, caller, callee, start_time, answer_time, end_time, \
              duration_sec, billsec, cause_code, cause_text, metadata, \
              start_ms, dir, rule_id, trunk_in, trunk_out, bill_inbound, \
              account_key, matched_prefix, rate_plan_id, billing_unit, unit_price_uc, cycles, charge_uc) \
             VALUES ({}) \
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
            rule_id, trunk_in, trunk_out, bill_inbound,
            account_key, matched_prefix, rate_plan_id, billing_unit,
            unit_price_uc, cycles, charge_uc,
            a_leg_number, b_leg_number,
        } = item {
            // cdr.start_time 为 NOT NULL：start_ms==0 时回退当前 UTC 时间戳避免约束报错
            let fallback_ms = std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map(|d| d.as_millis() as u64)
                .unwrap_or(1);
            let start_iso = ms_to_iso(*start_ms)
                .or_else(|| ms_to_iso(fallback_ms))
                .unwrap_or_else(|| "1970-01-01T00:00:00.000Z".into());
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
            /* 双腿号码落 metadata（bridge 场景 to 只剩 B 腿，A 腿号码只在 metadata 里） */
            if let Some(s) = a_leg_number { if !s.is_empty() { meta_obj["a_leg_number"] = serde_json::Value::String(s.clone()); } }
            if let Some(s) = b_leg_number { if !s.is_empty() { meta_obj["b_leg_number"] = serde_json::Value::String(s.clone()); } }
            let metadata = meta_obj.to_string();

            // 兼容尚未升级的 C 侧：老事件的 cdr_event_t 只有 `trunk`（出局/入局中继组名）
            // 和 `dir`，没有 trunk_in / trunk_out。此时按 dir 兜底映射到对应方向，
            // 否则中继报表整片空白（只升级 web 不升级 nsbcd 的过渡期）。
            // C 侧升级后新字段有值，自然以新字段为准。
            let (ti, to) = if trunk_in.is_some() || trunk_out.is_some() {
                (trunk_in.as_deref(), trunk_out.as_deref())
            } else {
                match (trunk.as_deref().filter(|s| !s.is_empty()), dir.as_str()) {
                    (Some(t), "inbound") => (Some(t), None),
                    (Some(t), "outbound") => (None, Some(t)),
                    _ => (None, None),
                }
            };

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
                 .bind(metadata)
                 .bind(if *start_ms > 0 { Some(*start_ms as i64) } else { None })
                 .bind(dir.as_str())
                 .bind(*rule_id)
                 .bind(ti)
                 .bind(to)
                 .bind(*bill_inbound)
                 .bind(account_key)
                 .bind(matched_prefix)
                 .bind(*rate_plan_id)
                 .bind(*billing_unit)
                 .bind(*unit_price_uc)
                 .bind(*cycles)
                 .bind(*charge_uc);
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
