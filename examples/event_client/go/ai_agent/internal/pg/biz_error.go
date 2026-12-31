// biz_error.go — 业务端点统一错误类型（admin 层据此映射 HTTP 状态码）。
//
// 为什么不用裸 error：业务端点需要区分「404 不存在 / 403 越权 / 409 冲突 / 400 非法参数」，
// 否则 admin 层只能一律 500，前端无法给出可操作提示。
package pg

import (
	"errors"

	"github.com/jackc/pgx/v5"
)

// BizError 业务错误：Code 是稳定的机器可读标识，Msg 是给前端/操作员看的中文提示。
type BizError struct {
	Code string // forbidden | not_found | conflict | invalid
	Msg  string
}

func (e *BizError) Error() string { return e.Msg }

func bizErr(code, msg string) error { return &BizError{Code: code, Msg: msg} }

// isNoRows 判定 pgx 的「无行」错误（避免每个文件都 import pgx/pgconn）。
func isNoRows(err error) bool { return errors.Is(err, pgx.ErrNoRows) }

// isUniqueViolation 判定唯一约束冲突（并发写同一 version_no 时由 DB 兜底）。
func isUniqueViolation(err error) bool {
	var pgErr interface{ SQLState() string }
	if errors.As(err, &pgErr) {
		return pgErr.SQLState() == "23505"
	}
	return false
}
