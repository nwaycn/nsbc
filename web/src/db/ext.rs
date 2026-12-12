//! 外部 API Key（`ext_api_keys`）与 Webhook（`ext_webhooks`）持久化层（REQ-EXT-API-001）。
//!
//! 将原先散落在 `middleware/ext_key.rs`、`routes/ext_admin.rs`、`ws.rs` 中的原始 SQL
//! 统一收口到 `web/src/db/`，所有查询均使用完整的静态 SQL 字面量与参数化绑定。

use serde::Serialize;

use super::builder::static_sql;
use super::Db;

/// 外部 API Key 列表项（不包含 `key_hash`，前端仅展示元信息）。
#[derive(Debug, Clone, Serialize)]
pub struct ExtKeyRow {
    pub id: i64,
    pub label: String,
    pub scope: String,
    pub created_at: String,
    pub last_used_at: Option<String>,
    pub revoked_at: Option<String>,
    pub active: bool,
}

/// 外部事件 Webhook 列表项。
#[derive(Debug, Clone, Serialize)]
pub struct WebhookRow {
    pub id: i64,
    pub url: String,
    pub events_filter: String,
    pub active: bool,
    pub last_ok_at: Option<String>,
    pub fail_count: i64,
}

impl Db {
    /// 根据 SHA-256 `key_hash` 查询未吊销的 API Key，返回 `(label, scope)`。
    pub async fn lookup_active_ext_key(
        &self,
        key_hash: &str,
    ) -> Result<Option<(String, String)>, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let sql = static_sql(
            "SELECT label, scope FROM ext_api_keys WHERE key_hash = ? AND revoked_at IS NULL LIMIT 1",
            self.backend(),
        );
        sqlx::query_as(&sql)
            .bind(key_hash)
            .fetch_optional(pool)
            .await
    }

    /// 异步刷新 API Key 的 `last_used_at` 时间戳。
    pub async fn touch_ext_key_last_used(&self, key_hash: &str) -> Result<(), sqlx::Error> {
        let Some(pool) = self.pool() else {
            return Ok(());
        };
        let sql = match self.backend() {
            "postgres" => "UPDATE ext_api_keys SET last_used_at = NOW()::text WHERE key_hash = $1",
            "mysql" => "UPDATE ext_api_keys SET last_used_at = CURRENT_TIMESTAMP WHERE key_hash = ?",
            _ => "UPDATE ext_api_keys SET last_used_at = datetime('now') WHERE key_hash = ?",
        };
        sqlx::query(sql).bind(key_hash).execute(pool).await?;
        Ok(())
    }

    /// 列出外部 API Key（按 id 倒序，最多 500 条）。
    pub async fn list_ext_keys(&self) -> Result<Vec<ExtKeyRow>, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        // MySQL 的 DATETIME 列在 sqlx::Any 下需 CAST AS CHAR 才能稳定解码为 String
        let sql = if self.backend() == "mysql" {
            "SELECT id, label, scope, CAST(created_at AS CHAR), \
                    CAST(last_used_at AS CHAR), CAST(revoked_at AS CHAR) \
             FROM ext_api_keys ORDER BY id DESC LIMIT 500"
        } else {
            "SELECT id, label, scope, created_at, last_used_at, revoked_at \
             FROM ext_api_keys ORDER BY id DESC LIMIT 500"
        };
        let rows: Vec<(i64, String, String, String, Option<String>, Option<String>)> =
            sqlx::query_as(sql).fetch_all(pool).await?;

        Ok(rows
            .into_iter()
            .map(|(id, label, scope, created_at, last_used_at, revoked_at)| {
                let active = revoked_at.is_none();
                ExtKeyRow {
                    id,
                    label,
                    scope,
                    created_at,
                    last_used_at,
                    revoked_at,
                    active,
                }
            })
            .collect())
    }

    /// 创建新的外部 API Key 记录并返回自增 `id`。
    pub async fn create_ext_key(
        &self,
        key_hash: &str,
        label: &str,
        scope: &str,
    ) -> Result<i64, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();

        match backend {
            "postgres" | "sqlite" => {
                let sql = static_sql(
                    "INSERT INTO ext_api_keys (key_hash, label, scope) VALUES (?, ?, ?) RETURNING id",
                    backend,
                );
                let (id,): (i64,) = sqlx::query_as(&sql)
                    .bind(key_hash)
                    .bind(label)
                    .bind(scope)
                    .fetch_one(pool)
                    .await?;
                Ok(id)
            }
            _ => {
                // MySQL 不支持 RETURNING：从本次 execute 的 Result 直接取 last_insert_id，
                // 避免连接池换连接执行 SELECT LAST_INSERT_ID() 拿到错误 id。
                let res = sqlx::query(
                    "INSERT INTO ext_api_keys (key_hash, label, scope) VALUES (?, ?, ?)",
                )
                .bind(key_hash)
                .bind(label)
                .bind(scope)
                .execute(pool)
                .await?;
                res.last_insert_id()
                    .ok_or_else(|| sqlx::Error::Protocol("insert id unavailable".into()))
            }
        }
    }

    /// 软吊销 API Key；返回是否命中未吊销记录。
    pub async fn revoke_ext_key(&self, id: i64) -> Result<bool, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let sql = match self.backend() {
            "postgres" => {
                "UPDATE ext_api_keys SET revoked_at = NOW()::text WHERE id = $1 AND revoked_at IS NULL"
            }
            "mysql" => {
                "UPDATE ext_api_keys SET revoked_at = CURRENT_TIMESTAMP WHERE id = ? AND revoked_at IS NULL"
            }
            _ => {
                "UPDATE ext_api_keys SET revoked_at = datetime('now') WHERE id = ? AND revoked_at IS NULL"
            }
        };
        let rc = sqlx::query(sql).bind(id).execute(pool).await?;
        Ok(rc.rows_affected() > 0)
    }

    /// 硬删除 API Key；返回是否命中记录。
    pub async fn delete_ext_key(&self, id: i64) -> Result<bool, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let sql = static_sql("DELETE FROM ext_api_keys WHERE id = ?", self.backend());
        let rc = sqlx::query(&sql).bind(id).execute(pool).await?;
        Ok(rc.rows_affected() > 0)
    }

    /// 列出外部事件 Webhook（按 id 倒序，最多 500 条）。
    pub async fn list_webhooks(&self) -> Result<Vec<WebhookRow>, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        // active 列在 SQLite/Postgres 为 INTEGER，MySQL 为 TINYINT(1)，统一按 i64 解码避免 sqlx::Any 报类型不匹配；
        // MySQL 的 last_ok_at 为 DATETIME，CAST AS CHAR 保证解码为 Option<String>。
        let sql = if self.backend() == "mysql" {
            "SELECT id, url, events_filter, active, CAST(last_ok_at AS CHAR), fail_count \
             FROM ext_webhooks ORDER BY id DESC LIMIT 500"
        } else {
            "SELECT id, url, events_filter, active, last_ok_at, fail_count \
             FROM ext_webhooks ORDER BY id DESC LIMIT 500"
        };
        let rows: Vec<(i64, String, String, i64, Option<String>, i64)> =
            sqlx::query_as(sql).fetch_all(pool).await?;

        Ok(rows
            .into_iter()
            .map(
                |(id, url, events_filter, active, last_ok_at, fail_count)| WebhookRow {
                    id,
                    url,
                    events_filter,
                    active: active != 0,
                    last_ok_at,
                    fail_count,
                },
            )
            .collect())
    }

    /// 创建 Webhook 记录并返回自增 `id`。
    pub async fn create_webhook(
        &self,
        url: &str,
        events_filter: &str,
    ) -> Result<i64, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let backend = self.backend();

        match backend {
            "postgres" | "sqlite" => {
                let sql = static_sql(
                    "INSERT INTO ext_webhooks (url, events_filter) VALUES (?, ?) RETURNING id",
                    backend,
                );
                let (id,): (i64,) = sqlx::query_as(&sql)
                    .bind(url)
                    .bind(events_filter)
                    .fetch_one(pool)
                    .await?;
                Ok(id)
            }
            _ => {
                let res = sqlx::query(
                    "INSERT INTO ext_webhooks (url, events_filter) VALUES (?, ?)",
                )
                .bind(url)
                .bind(events_filter)
                .execute(pool)
                .await?;
                res.last_insert_id()
                    .ok_or_else(|| sqlx::Error::Protocol("insert id unavailable".into()))
            }
        }
    }

    /// 删除 Webhook；返回是否命中记录。
    pub async fn delete_webhook(&self, id: i64) -> Result<bool, sqlx::Error> {
        let pool = self
            .pool()
            .ok_or_else(|| sqlx::Error::Configuration("NSBC_DB_DSN not set".into()))?;
        let sql = static_sql("DELETE FROM ext_webhooks WHERE id = ?", self.backend());
        let rc = sqlx::query(&sql).bind(id).execute(pool).await?;
        Ok(rc.rows_affected() > 0)
    }
}
