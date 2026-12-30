//! 极简、编译期防 SQL 注入的查询辅助（零新依赖，保持 SQL 所见即所得）。
//!
//! 设计原则（KISS）：
//! - **固定结构 SQL**：直接写完整的 `&'static str` 字面量，经 [`static_sql`] 适配方言占位符，
//!   不再用链式 Builder 切碎 SQL。
//! - **多条件动态 WHERE**：用 [`Filters`] 收集完整的 `&'static str` 条件子句（保留 `?`）与参数，
//!   `COUNT(*)` 与分页 `SELECT` 复用同一份 `Filters`，杜绝手算 `$N` 错位与用户输入拼接。
//! - **LIKE 通配符转义**：[`like_contains`] 配合 `LIKE ? ESCAPE '!'`（SQLite/PG/MySQL 通用）。

use sqlx::any::AnyArguments;
use sqlx::{Any, FromRow};

use super::dialect::fix_ph;

/// 固定 SQL 方言占位符适配：入参强制为 `&'static str`，在编译期禁止传入动态拼接字符串。
pub(super) fn static_sql(sql: &'static str, backend: &str) -> String {
    fix_ph(sql, backend)
}

/// 转义 `LIKE` 模式中的通配符（`!`、`%`、`_`），配合 `ESCAPE '!'` 使用。
///
/// 使用 `!` 而非 `\`：MySQL 默认解析字符串字面量中的反斜杠，而 PostgreSQL / SQLite 不解析，
/// `ESCAPE '!'` 在三库上语法与语义完全一致。
pub(super) fn escape_like(raw: &str) -> String {
    let mut out = String::with_capacity(raw.len());
    for ch in raw.chars() {
        match ch {
            '!' | '%' | '_' => {
                out.push('!');
                out.push(ch);
            }
            _ => out.push(ch),
        }
    }
    out
}

/// 构造包含匹配模式 `%<escaped>%`，配合 `LIKE ? ESCAPE '!'` 使用。
pub(super) fn like_contains(raw: &str) -> String {
    format!("%{}%", escape_like(raw))
}

/// 支持绑定到 `sqlx::Any` 预处理语句的参数值。
#[derive(Debug, Clone)]
#[allow(dead_code)]
pub(super) enum SqlParam {
    Text(String),
    OptText(Option<String>),
    I64(i64),
    OptI64(Option<i64>),
    I32(i32),
    F64(f64),
    Bool(bool),
}

impl From<String> for SqlParam {
    fn from(v: String) -> Self { Self::Text(v) }
}
impl From<&str> for SqlParam {
    fn from(v: &str) -> Self { Self::Text(v.to_string()) }
}
impl From<&String> for SqlParam {
    fn from(v: &String) -> Self { Self::Text(v.clone()) }
}
impl From<Option<String>> for SqlParam {
    fn from(v: Option<String>) -> Self { Self::OptText(v) }
}
impl From<i64> for SqlParam {
    fn from(v: i64) -> Self { Self::I64(v) }
}
impl From<Option<i64>> for SqlParam {
    fn from(v: Option<i64>) -> Self { Self::OptI64(v) }
}
impl From<i32> for SqlParam {
    fn from(v: i32) -> Self { Self::I32(v) }
}
impl From<u32> for SqlParam {
    fn from(v: u32) -> Self { Self::I64(v as i64) }
}
impl From<u8> for SqlParam {
    fn from(v: u8) -> Self { Self::I64(v as i64) }
}
impl From<f64> for SqlParam {
    fn from(v: f64) -> Self { Self::F64(v) }
}
impl From<bool> for SqlParam {
    fn from(v: bool) -> Self { Self::Bool(v) }
}

/// 统计 SQL 片段中不在单引号字面量内的 `?` 数量，用于 debug 下校验单参子句契约。
#[cfg(debug_assertions)]
fn count_unquoted_qmarks(sql: &str) -> usize {
    let mut in_single_quote = false;
    let mut chars = sql.chars().peekable();
    let mut count = 0usize;
    while let Some(c) = chars.next() {
        if in_single_quote {
            if c == '\'' {
                if chars.peek() == Some(&'\'') {
                    chars.next();
                } else {
                    in_single_quote = false;
                }
            }
        } else if c == '\'' {
            in_single_quote = true;
        } else if c == '?' {
            count += 1;
        }
    }
    count
}

/// 批量将 `SqlParam` 绑定到任意 `sqlx` 查询对象，消除三种查询包装器的重复代码。
macro_rules! bind_sql_params {
    ($query:expr, $params:expr) => {{
        let mut q = $query;
        for p in $params {
            q = match p {
                SqlParam::Text(v) => q.bind(v.as_str()),
                SqlParam::OptText(v) => q.bind(v.as_deref()),
                SqlParam::I64(v) => q.bind(*v),
                SqlParam::OptI64(v) => q.bind(*v),
                SqlParam::I32(v) => q.bind(*v),
                SqlParam::F64(v) => q.bind(*v),
                SqlParam::Bool(v) => q.bind(*v),
            };
        }
        q
    }};
}

/// 直接以 `SqlParam` 切片绑定到查询（供动态 SQL 模块复用，避免重复实现绑定循环）。
pub(super) fn bind_ex<'q>(
    sql: &'q str,
    params: &'q [SqlParam],
) -> sqlx::query::Query<'q, Any, AnyArguments<'q>> {
    bind_sql_params!(sqlx::query::<Any>(sql), params.iter())
}

/// 同 [`bind_ex`]，返回 `QueryAs`。
pub(super) fn bind_as_ex<'q, T>(
    sql: &'q str,
    params: &'q [SqlParam],
) -> sqlx::query::QueryAs<'q, Any, T, AnyArguments<'q>>
where
    T: for<'r> FromRow<'r, sqlx::any::AnyRow> + Send + Unpin,
{
    bind_sql_params!(sqlx::query_as::<Any, T>(sql), params.iter())
}

/// 同 [`bind_ex`]，返回 `QueryScalar`。
pub(super) fn bind_scalar_ex<'q, T>(
    sql: &'q str,
    params: &'q [SqlParam],
) -> sqlx::query::QueryScalar<'q, Any, T, AnyArguments<'q>>
where
    (T,): for<'r> FromRow<'r, sqlx::any::AnyRow>,
{
    bind_sql_params!(sqlx::query_scalar::<Any, T>(sql), params.iter())
}

/// 极简动态 `WHERE` 收集器：只接受完整 `&'static str` 子句（保留 `?`），不切碎表达式。
#[derive(Debug, Clone, Default)]
pub(super) struct Filters {
    clauses: Vec<&'static str>,
    params: Vec<SqlParam>,
}

impl Filters {
    pub(super) fn new() -> Self {
        Self::default()
    }

    /// 追加无参静态条件，例如 `filters.raw("enabled = 1")`。
    pub(super) fn raw(&mut self, expr: &'static str) -> &mut Self {
        debug_assert!(!expr.trim().is_empty(), "Filters::raw requires non-empty SQL fragment");
        if !expr.trim().is_empty() {
            self.clauses.push(expr);
        }
        self
    }

    /// 追加带 1 个 `?` 占位符的完整静态条件，例如 `filters.and("start_time >= ?", from)`。
    pub(super) fn and(&mut self, expr: &'static str, val: impl Into<SqlParam>) -> &mut Self {
        #[cfg(debug_assertions)]
        debug_assert_eq!(
            count_unquoted_qmarks(expr),
            1,
            "Filters::and expr must contain exactly one unquoted '?' placeholder: {expr}"
        );
        self.clauses.push(expr);
        self.params.push(val.into());
        self
    }

    /// 追加带 2 个 `?` 占位符的完整静态条件（如 `(a = ? OR (b IS NULL AND c = ?))`）。
    pub(super) fn and2(
        &mut self,
        expr: &'static str,
        a: impl Into<SqlParam>,
        b: impl Into<SqlParam>,
    ) -> &mut Self {
        self.clauses.push(expr);
        self.params.push(a.into());
        self.params.push(b.into());
        self
    }

    /// 拼装完整 SQL（`select_from` + 可选 `WHERE ...` + 可选 `suffix`）并转换方言占位符。
    ///
    /// 所有 SQL 片段均为 `&'static str`，仅允许在编译期确定结构。
    pub(super) fn render(
        &self,
        select_from: &'static str,
        suffix: &'static str,
        backend: &str,
    ) -> String {
        let mut raw = String::from(select_from);
        if !self.clauses.is_empty() {
            raw.push_str(" WHERE ");
            raw.push_str(&self.clauses.join(" AND "));
        }
        if !suffix.is_empty() {
            raw.push(' ');
            raw.push_str(suffix);
        }
        fix_ph(&raw, backend)
    }

    /// 将 `Filters` 参数与尾部附加参数（如 `LIMIT ? OFFSET ?`）按顺序绑定到 `Query`。
    pub(super) fn bind_query<'q>(
        &'q self,
        sql: &'q str,
        extra: &'q [SqlParam],
    ) -> sqlx::query::Query<'q, Any, AnyArguments<'q>> {
        bind_sql_params!(sqlx::query::<Any>(sql), self.params.iter().chain(extra.iter()))
    }

    /// 将 `Filters` 参数与尾部附加参数按顺序绑定到 `QueryAs<_, T>`。
    pub(super) fn bind_query_as<'q, T>(
        &'q self,
        sql: &'q str,
        extra: &'q [SqlParam],
    ) -> sqlx::query::QueryAs<'q, Any, T, AnyArguments<'q>>
    where
        T: for<'r> FromRow<'r, sqlx::any::AnyRow> + Send + Unpin,
    {
        bind_sql_params!(
            sqlx::query_as::<Any, T>(sql),
            self.params.iter().chain(extra.iter())
        )
    }

    /// 将 `Filters` 参数与尾部附加参数按顺序绑定到 `QueryScalar<_, T>`。
    pub(super) fn bind_query_scalar<'q, T>(
        &'q self,
        sql: &'q str,
        extra: &'q [SqlParam],
    ) -> sqlx::query::QueryScalar<'q, Any, T, AnyArguments<'q>>
    where
        (T,): for<'r> FromRow<'r, sqlx::any::AnyRow>,
    {
        bind_sql_params!(
            sqlx::query_scalar::<Any, T>(sql),
            self.params.iter().chain(extra.iter())
        )
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn filters_render_preserves_readable_sql_and_adapts_placeholders() {
        let mut f = Filters::new();
        f.raw("enabled = 1")
            .and("caller LIKE ? ESCAPE '!'", like_contains("100%_!a"))
            .and("duration_sec >= ?", 10i64);

        assert_eq!(
            f.render("SELECT * FROM cdr", "ORDER BY start_time DESC LIMIT ? OFFSET ?", "postgres"),
            "SELECT * FROM cdr WHERE enabled = 1 AND caller LIKE $1 ESCAPE '!' AND duration_sec >= $2 ORDER BY start_time DESC LIMIT $3 OFFSET $4"
        );
        assert_eq!(
            f.render("SELECT * FROM cdr", "ORDER BY start_time DESC LIMIT ? OFFSET ?", "sqlite"),
            "SELECT * FROM cdr WHERE enabled = 1 AND caller LIKE ? ESCAPE '!' AND duration_sec >= ? ORDER BY start_time DESC LIMIT ? OFFSET ?"
        );
        assert_eq!(escape_like("100%_!a"), "100!%!_!!a");
        assert_eq!(like_contains("a%b"), "%a!%b%");
    }
}
