//! `web/src/db/` 模块化拆分后的独立集成单元测试（基于真实 SQLite `:memory:`）。
//!
//! 覆盖全部 8 个文件：
//!   - `dialect.rs`      — `fix_ph` 跨方言占位符转换（含引号/注释保护）、`ha1_of` MD5
//!   - `schema.rs`       — 完整三库 DDL 建表与默认种子初始化
//!   - `mod.rs`          — 空 DSN 降级、连接池初始化、注册/呼叫/审计/CDR 写入
//!   - `batch.rs`        — `submit_cdr` / `submit_register` / `submit_session` 异步批处理合并落库
//!   - `cdr.rs`          — `query_cdrs` / `query_recordings` 及原有 `cdr_query_tests`
//!   - `sip_entities.rs` — `Extension` / `Gateway` 创建（自动算 HA1）、更新、删除
//!   - `pbx_config.rs`   — `Route` / `Tenant` CRUD、默认租户禁删
//!   - `billing_sec.rs`  — `Account` 开户/充值/幂等 `settle_billing`、`SecurityBlacklist` 与 `SecurityConfig`

#![allow(dead_code)]

mod config {
    pub struct DbSection {
        pub dsn: String,
    }
}

#[path = "../src/db/mod.rs"]
mod db;

use std::time::Duration;

async fn init_mem_db() -> db::Db {
    std::env::set_var("NSBC_SKIP_PUBLIC_IP_DETECT", "1");
    let d = db::Db::from_dsn("sqlite::memory:").await;
    assert!(d.pool().is_some(), "in-memory SQLite pool should initialize");
    assert_eq!(d.backend(), "sqlite");
    d
}

#[test]
fn dialect_fix_ph_and_ha1() {
    // Postgres: `?` -> `$1, $2` 且不改写单引号内或注释内的占位符
    let sql = "SELECT * FROM t WHERE a = ? AND b LIKE '%?%' AND c = ? -- comment ?";
    let pg = db::fix_ph(sql, "postgres");
    assert_eq!(
        pg,
        "SELECT * FROM t WHERE a = $1 AND b LIKE '%?%' AND c = $2 -- comment ?"
    );

    // SQLite / MySQL: `$N` -> `?` 且跳过单引号内 '$1'
    let sql2 = "UPDATE t SET x = $1, y = '$2' WHERE id = $2";
    assert_eq!(
        db::fix_ph(sql2, "sqlite"),
        "UPDATE t SET x = ?, y = '$2' WHERE id = ?"
    );
    assert_eq!(
        db::fix_ph(sql2, "mysql"),
        "UPDATE t SET x = ?, y = '$2' WHERE id = ?"
    );

    // RFC 2617 HA1: md5("1001:nsbc.local:secret")
    let h = db::ha1_of("1001", "nsbc.local", "secret");
    assert_eq!(h.len(), 32);
    assert_eq!(h, db::ha1_of("1001", "nsbc.local", "secret"));
    assert_ne!(h, db::ha1_of("1001", "nsbc.local", "wrong"));
}

#[tokio::test]
async fn empty_dsn_degrades_safely() {
    let d = db::Db::from_dsn("").await;
    assert!(d.pool().is_none());
    assert_eq!(d.backend(), "none");
    let (exts, total) = d
        .list_extensions(None, None, None, None, None, 10, 0)
        .await
        .unwrap();
    assert!(exts.is_empty() && total == 0);
}

#[tokio::test]
async fn sip_entities_extension_and_gateway_crud() {
    let d = init_mem_db().await;

    let created = d
        .create_extension(db::ExtensionCreate {
            tenant_id: 1,
            extension: "2099".into(),
            realm: "nsbc.test".into(),
            password: "PassWord#2099".into(),
            ha1: String::new(),
            ha1b: String::new(),
            enabled: true,
            clip: "2099".into(),
            clir: false,
            max_contacts: 5,
            dialplan_match: String::new(),
            description: "split-test".into(),
            ext_type: "internal".into(),
            external_number: String::new(),
            trunk_name: String::new(),
            display_number: String::new(),
        })
        .await
        .expect("create extension");

    assert_eq!(created.extension, "2099");
    assert!(!created.realm.is_empty());
    assert_eq!(created.ha1, db::ha1_of("2099", &created.realm, "PassWord#2099"));

    let fetched = d.get_extension(created.id).await.unwrap().expect("get extension");
    assert_eq!(fetched.extension, "2099");

    let updated = d
        .update_extension(
            created.id,
            db::ExtensionUpdate {
                description: Some("updated-desc".into()),
                password: Some("NewPass#2099".into()),
                ..Default::default()
            },
        )
        .await
        .expect("update extension");
    assert_eq!(updated.description, "updated-desc");
    assert_eq!(updated.ha1, db::ha1_of("2099", &updated.realm, "NewPass#2099"));

    assert!(d.delete_extension(created.id).await.unwrap());
    assert!(d.get_extension(created.id).await.unwrap().is_none());
}

#[tokio::test]
async fn pbx_config_route_and_tenant_crud() {
    let d = init_mem_db().await;

    let route = d
        .create_route(db::RouteCreate {
            name: "rt-split-test".into(),
            strategy: "priority".into(),
            enabled: true,
            description: "test route".into(),
        })
        .await
        .expect("create route");
    assert_eq!(route.name, "rt-split-test");
    assert_eq!(route.enabled, 1);

    let (routes, total) = d.list_routes(Some(true), Some("rt-split"), 10, 0).await.unwrap();
    assert_eq!(total, 1);
    assert_eq!(routes[0].id, route.id);
    assert!(d.delete_route(route.id).await.unwrap());

    // 默认租户 id=1 不可删除
    assert!(!d.delete_tenant(1).await.unwrap());

    let tenant = d
        .create_tenant(db::TenantCreate {
            tenant_name: "acme-split".into(),
            description: "unit test tenant".into(),
            enabled: 1,
            match_domain: "acme.local".into(),
            match_did_prefix: String::new(),
            match_trunk: String::new(),
        })
        .await
        .expect("create tenant");
    assert_eq!(tenant.tenant_name, "acme-split");
    assert!(d.delete_tenant(tenant.id).await.unwrap());
}

#[tokio::test]
async fn billing_and_security_crud_and_idempotent_settlement() {
    let d = init_mem_db().await;

    // 账户开户 + 充值 + 幂等扣费结算
    let acc = d
        .open_account(db::AccountCreate {
            tenant_id: 1,
            account_key: "ext:3001".into(),
            balance_uc: 100_000,
            credit_limit_uc: 0,
            description: "billing test".into(),
            account_type: "extension".into(),
            rate_plan_id: None,
            low_threshold_uc: 10_000,
        })
        .await
        .expect("open account");
    assert_eq!(acc.balance_uc, 100_000);

    let topped = d
        .account_topup(acc.id, 50_000, Some("tester"), Some("init topup"))
        .await
        .expect("topup");
    assert_eq!(topped.balance_uc, 150_000);

    // 第一次扣费 25_000
    d.settle_billing(acc.id, "call-settle-001", 25_000, Some("normal call"))
        .await
        .expect("first settle");
    let after1 = d.get_account(acc.id).await.unwrap().unwrap();
    assert_eq!(after1.balance_uc, 125_000);

    // 同一 call_id 重试结算必须幂等，不再扣款
    d.settle_billing(acc.id, "call-settle-001", 25_000, Some("dup retry"))
        .await
        .expect("idempotent second settle");
    let after2 = d.get_account(acc.id).await.unwrap().unwrap();
    assert_eq!(after2.balance_uc, 125_000);

    // 安全黑白名单与配置
    let bl = d
        .create_security_blacklist(db::SecurityBlacklistCreate {
            kind: "deny".into(),
            rule_type: "ip".into(),
            value: "198.51.100.42".into(),
            comment: "scanner".into(),
            enabled: true,
        })
        .await
        .expect("create blacklist");
    assert_eq!(bl.value, "198.51.100.42");
    assert!(d.delete_security_blacklist(bl.id).await.unwrap());

    let mut scfg = d.get_security_config().await.expect("get security config");
    scfg.authfail_threshold = 7;
    let saved = d.upsert_security_config(&scfg).await.expect("upsert security config");
    assert_eq!(saved.authfail_threshold, 7);
}

#[tokio::test]
async fn batch_cdr_merge_and_recordings_query() {
    let d = init_mem_db().await;

    // 通过 DbBatch 提交同一 call_id 的 START + ANSWER + END，验证批内合并与定时 flush
    d.submit_cdr(
        "call-batch-001".into(),
        Some("default".into()),
        "1001".into(),
        "1002".into(),
        None,
        None,
        "inbound".into(),
        "START".into(),
        "RINGING".into(),
        1_700_000_000_000,
        0,
        0,
        0,
        0,
        0,
        false,
        Some("192.0.2.10".into()),
        Some("PCMU".into()),
        Some("PCMU".into()),
        None,
        None,
        0,
        None,
        /* 双腿号码（桥接 A/B 腿对端号码） */
        None,
        None,
    );
    d.submit_cdr(
        "call-batch-001".into(),
        Some("default".into()),
        "1001".into(),
        "1002".into(),
        None,
        None,
        "inbound".into(),
        "ANSWER".into(),
        "ANSWERED".into(),
        1_700_000_000_000,
        1_700_000_005_000,
        0,
        0,
        5,
        200,
        false,
        Some("192.0.2.10".into()),
        Some("PCMU".into()),
        Some("PCMU".into()),
        None,
        None,
        0,
        None,
        /* 双腿号码（桥接 A/B 腿对端号码） */
        None,
        None,
    );
    d.submit_cdr(
        "call-batch-001".into(),
        Some("default".into()),
        "1001".into(),
        "1002".into(),
        None,
        Some("/var/lib/nsbc/recordings/call-batch-001.wav".into()),
        "inbound".into(),
        "END".into(),
        "ANSWERED".into(),
        1_700_000_000_000,
        0, // 模拟 END 帧未带 answer_ms，应由批内合并保留 ANSWER 帧的 answer_time
        1_700_000_025_000,
        20,
        25,
        200,
        false,
        Some("192.0.2.10".into()),
        Some("PCMU".into()),
        Some("PCMU".into()),
        None,
        None,
        0,
        None,
        /* 双腿号码（桥接 A/B 腿对端号码） */
        None,
        None,
    );

    // 等待 batch consumer 100ms 窗口 flush
    tokio::time::sleep(Duration::from_millis(260)).await;

    let pool = d.pool().unwrap();
    let (rows, total) = db::query_cdrs(
        pool,
        &db::CdrQuery {
            call_id: Some("call-batch-001".into()),
            limit: 10,
            ..Default::default()
        },
        "sqlite",
    )
    .await
    .expect("query flushed CDR");
    assert_eq!(total, 1);
    assert_eq!(rows[0].call_id, "call-batch-001");
    assert_eq!(rows[0].billsec, Some(20));
    assert!(
        rows[0].answer_time.is_some(),
        "batch merge should preserve answer_time from ANSWER event"
    );

    let (recs, rec_total) = db::query_recordings(
        pool,
        &db::RecordingQuery {
            caller: Some("1001".into()),
            limit: Some(10),
            ..Default::default()
        },
        "sqlite",
    )
    .await
    .expect("query recordings");
    assert_eq!(rec_total, 1);
    assert!(recs[0].rec_path.ends_with("call-batch-001.wav"));
}

#[tokio::test]
async fn batch_consumer_drains_and_exits_and_registers_dedup_null_safe() {
    let d = init_mem_db().await;
    let pool = std::sync::Arc::new(d.pool().unwrap().clone());

    // 独立构造一对 DbBatch + consumer，验证 channel 关闭时 consumer 能 drain 并及时退出（修复原 else 死分支）
    let (batch, rx) = db::DbBatch::new(pool.clone(), "sqlite");
    let handle = db::spawn_batch_consumer(rx, pool.clone(), "sqlite");

    // 推送两条同 (user_name, instance_id) 且 received_port/nat_detected 为 None 的注册事件
    batch.try_send(
        db::DbBatchItem::Register {
            user_name: "8001".into(),
            contact: Some("sip:8001@10.0.0.1:5060".into()),
            instance_id: "inst-1".into(),
            agent: Some("UA-v1".into()),
            expires_sec: 120,
            received_ip: None,
            received_port: None,
            nat_detected: None,
            public_contact: None,
            transport: None,
        },
        |_sem| true,
    );
    batch.try_send(
        db::DbBatchItem::Register {
            user_name: "8001".into(),
            contact: Some("sip:8001@10.0.0.2:5060".into()),
            instance_id: "inst-1".into(),
            agent: Some("UA-v2".into()),
            expires_sec: 300,
            received_ip: None,
            received_port: None,
            nat_detected: None,
            public_contact: None,
            transport: None,
        },
        |_sem| true,
    );

    // 释放发送端，consumer 必须在短时间内 drain 完并退出
    drop(batch);
    tokio::time::timeout(Duration::from_secs(2), handle)
        .await
        .expect("consumer should exit promptly when channel closes")
        .expect("consumer task should not panic");

    let (regs, total) = d.list_registrations(Some("8001"), 10, 0).await.unwrap();
    assert_eq!(total, 1);
    assert_eq!(regs.len(), 1);
    assert_eq!(regs[0].agent.as_deref(), Some("UA-v2"));
    assert_eq!(regs[0].received_port, 0);
}

#[tokio::test]
async fn recordings_query_tolerates_malformed_json_and_null_caller() {
    let d = init_mem_db().await;
    let pool = d.pool().unwrap();

    // 插入非法 JSON 记录、空 rec_path 记录、以及 caller=NULL 但带合法 rec_path 的记录
    sqlx::query("INSERT INTO cdr (call_id, start_time, metadata) VALUES (?, ?, ?)")
        .bind("rec-bad-json")
        .bind("2026-01-01T00:00:00Z")
        .bind("not-valid-json")
        .execute(pool)
        .await
        .unwrap();
    sqlx::query("INSERT INTO cdr (call_id, start_time, metadata) VALUES (?, ?, ?)")
        .bind("rec-empty-path")
        .bind("2026-01-01T00:00:01Z")
        .bind(r#"{"rec_path":""}"#)
        .execute(pool)
        .await
        .unwrap();
    sqlx::query("INSERT INTO cdr (call_id, caller, callee, start_time, metadata) VALUES (?, NULL, NULL, ?, ?)")
        .bind("rec-null-caller")
        .bind("2026-01-01T00:00:02Z")
        .bind(r#"{"rec_path":"/tmp/rec-null-caller.wav","tenant_id":42}"#)
        .execute(pool)
        .await
        .unwrap();
    sqlx::query("INSERT INTO cdr (call_id, caller, callee, start_time, metadata) VALUES (?, ?, ?, ?, ?)")
        .bind("rec-other-tenant")
        .bind("1009")
        .bind("2009")
        .bind("2026-01-01T00:00:03Z")
        .bind(r#"{"rec_path":"/tmp/rec-other.wav","tenant_id":99}"#)
        .execute(pool)
        .await
        .unwrap();

    // 按租户 42 过滤 CDR 与录音（同时验证 SQL 语法与畸形 JSON 容错）
    let (cdrs_42, cdrs_42_total) = db::query_cdrs(
        pool,
        &db::CdrQuery {
            tenant_id: Some(42),
            limit: 10,
            ..Default::default()
        },
        "sqlite",
    )
    .await
    .unwrap();
    assert_eq!(cdrs_42_total, 1);
    assert_eq!(cdrs_42[0].call_id, "rec-null-caller");

    let (recs_42, recs_42_total) = db::query_recordings(
        pool,
        &db::RecordingQuery {
            tenant_id: Some(42),
            ..Default::default()
        },
        "sqlite",
    )
    .await
    .unwrap();
    assert_eq!(recs_42_total, 1);
    assert_eq!(recs_42[0].call_id, "rec-null-caller");
    assert_eq!(recs_42[0].caller, "");

    let (recs, total) = db::query_recordings(pool, &db::RecordingQuery::default(), "sqlite")
        .await
        .expect("query_recordings should ignore malformed json and handle NULL caller");
    assert_eq!(total, 2);
    let r_null = recs.iter().find(|r| r.call_id == "rec-null-caller").unwrap();
    assert_eq!(r_null.caller, "");
    assert_eq!(r_null.rec_path, "/tmp/rec-null-caller.wav");
}

#[tokio::test]
async fn ext_keys_and_webhooks_crud_encapsulated() {
    let d = init_mem_db().await;
    assert!(d.is_available());
    assert!(d.require_available().is_some());

    // 1. ext_api_keys 全生命周期
    let hash = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    let key_id = d
        .create_ext_key(hash, "crm-bot", "readwrite")
        .await
        .expect("create_ext_key");
    assert!(key_id > 0);

    let found = d.lookup_active_ext_key(hash).await.unwrap();
    assert_eq!(found, Some(("crm-bot".to_string(), "readwrite".to_string())));

    d.touch_ext_key_last_used(hash).await.unwrap();
    let list = d.list_ext_keys().await.unwrap();
    let item = list.iter().find(|k| k.id == key_id).expect("created key in list");
    assert!(item.active);
    assert!(item.last_used_at.is_some());

    // 吊销后不可被鉴权查到，且二次吊销返回 false
    assert!(d.revoke_ext_key(key_id).await.unwrap());
    assert!(!d.revoke_ext_key(key_id).await.unwrap());
    assert_eq!(d.lookup_active_ext_key(hash).await.unwrap(), None);

    // 硬删除
    assert!(d.delete_ext_key(key_id).await.unwrap());
    assert!(!d.delete_ext_key(key_id).await.unwrap());

    // 2. ext_webhooks 全生命周期（同时验证 SQLite INTEGER active -> bool 解码）
    let wh_id = d
        .create_webhook("https://example.com/hook", "CALL_END")
        .await
        .expect("create_webhook");
    assert!(wh_id > 0);
    let whs = d.list_webhooks().await.expect("list_webhooks");
    let wh = whs.iter().find(|w| w.id == wh_id).expect("created webhook in list");
    assert_eq!(wh.url, "https://example.com/hook");
    assert_eq!(wh.events_filter, "CALL_END");
    assert!(wh.active);
    assert_eq!(wh.fail_count, 0);

    assert!(d.delete_webhook(wh_id).await.unwrap());
    assert!(!d.delete_webhook(wh_id).await.unwrap());
}

#[tokio::test]
async fn cdr_query_builder_prevents_sqli_and_escapes_like_wildcards() {
    let d = init_mem_db().await;
    let pool = d.pool().unwrap();

    sqlx::query("INSERT INTO cdr (call_id, caller, callee, start_time, metadata) VALUES (?, ?, ?, ?, ?)")
        .bind("c-normal")
        .bind("1001")
        .bind("2001")
        .bind("2026-01-01T00:00:01Z")
        .bind("{}")
        .execute(pool)
        .await
        .unwrap();
    sqlx::query("INSERT INTO cdr (call_id, caller, callee, start_time, metadata) VALUES (?, ?, ?, ?, ?)")
        .bind("c-wild")
        .bind("vip_50%!test")
        .bind("2002")
        .bind("2026-01-01T00:00:02Z")
        .bind("{}")
        .execute(pool)
        .await
        .unwrap();

    // 1. 常见 SQL 注入载荷必须被参数化拦截，返回 0 条而非全表
    let (rows, total) = d
        .query_cdrs(&db::CdrQuery {
            caller: Some("' OR 1=1 --".to_string()),
            sort_by: Some("caller; DROP TABLE cdr; --".to_string()),
            sort_dir: Some("desc; DROP TABLE cdr".to_string()),
            limit: 10,
            ..Default::default()
        })
        .await
        .expect("sqli payload should safely return 0 rows");
    assert_eq!(total, 0);
    assert!(rows.is_empty());

    // 2. LIKE 通配符 '%' / '_' / '!' 必须按字面量转义，不能把 "1001" 误匹配出来
    let (rows_pct, total_pct) = d
        .query_cdrs(&db::CdrQuery {
            caller: Some("50%!".to_string()),
            limit: 10,
            ..Default::default()
        })
        .await
        .unwrap();
    assert_eq!(total_pct, 1);
    assert_eq!(rows_pct[0].call_id, "c-wild");
}

#[test]
fn dialect_validate_db_name_whitelist() {
    assert!(db::validate_db_name("nsbc").is_ok());
    assert!(db::validate_db_name("nsbc_prod-01").is_ok());
    assert!(db::validate_db_name("_internal").is_ok());

    assert!(db::validate_db_name("").is_err());
    assert!(db::validate_db_name("-leading-dash").is_err());
    assert!(db::validate_db_name("123digit").is_err());
    assert!(db::validate_db_name("nsbc; DROP DATABASE mysql").is_err());
    assert!(db::validate_db_name("nsbc\"test").is_err());
    assert!(db::validate_db_name("nsbc`test").is_err());
    assert!(db::validate_db_name(&"a".repeat(65)).is_err());
}
