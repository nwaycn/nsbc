// Package pg 中的 UserRepo —— auth.UserRepo 接口的 pgxpool 实现。
// 查询 admin_users + user_sessions 两张表，覆盖登录/注销/会话校验全链路。
package pg

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
)

// UserRepo — pg 实现 auth.UserRepo
type UserRepo struct {
	pool *pgxpool.Pool
}

// NewUserRepo — 注入已初始化的 pg 连接池
func NewUserRepo(pool *pgxpool.Pool) *UserRepo {
	return &UserRepo{pool: pool}
}

// GetUserByUsername — pgx 单查询，命中失败返回 ErrNoRows
func (r *UserRepo) GetUserByUsername(ctx context.Context, username string) (*auth.AdminUser, error) {
	var u auth.AdminUser
	err := r.pool.QueryRow(ctx, `
		SELECT user_id, username, password, role, COALESCE(tenant_id, ''), status
		FROM admin_users WHERE username = $1`, username,
	).Scan(&u.UserID, &u.Username, &u.Password, &u.Role, &u.TenantID, &u.Status)
	if errors.Is(err, pgx.ErrNoRows) {
		return nil, fmt.Errorf("user not found: %s", username)
	}
	return &u, err
}

// GetUserByTenantUsername — 租户账号登录：必须 tenant_id 匹配（防越权）
func (r *UserRepo) GetUserByTenantUsername(ctx context.Context, tenantID, username string) (*auth.AdminUser, error) {
	var u auth.AdminUser
	err := r.pool.QueryRow(ctx, `
		SELECT user_id, username, password, role, COALESCE(tenant_id, ''), status
		FROM admin_users
		WHERE username = $1 AND tenant_id = $2`, username, tenantID,
	).Scan(&u.UserID, &u.Username, &u.Password, &u.Role, &u.TenantID, &u.Status)
	if errors.Is(err, pgx.ErrNoRows) {
		return nil, fmt.Errorf("user not found: %s/%s", tenantID, username)
	}
	return &u, err
}

// CreateSession — 写 user_sessions 表
func (r *UserRepo) CreateSession(ctx context.Context, s *auth.UserSession) error {
	_, err := r.pool.Exec(ctx, `
		INSERT INTO user_sessions (session_id, user_id, tenant_id, device_info, access_expires_at, refresh_expires_at, created_at)
		VALUES ($1, $2, NULLIF($3, ''), '{}', $4, $5, NOW())`,
		s.SessionID, s.UserID, s.TenantID, s.AccessExpiresAt, s.RefreshExpiresAt,
	)
	return err
}

// RevokeSession — logout / kick 都走这个
func (r *UserRepo) RevokeSession(ctx context.Context, sessionID, reason string) error {
	_, err := r.pool.Exec(ctx, `
		UPDATE user_sessions SET revoked_at = NOW(), revoked_reason = $1
		WHERE session_id = $2 AND revoked_at IS NULL`, reason, sessionID)
	return err
}

// IsSessionActive — 查 revoked_at，同时返回完整 session
func (r *UserRepo) IsSessionActive(ctx context.Context, sessionID string) (bool, *auth.UserSession, error) {
	var revokedAt *time.Time
	var revokedReason *string
	var s auth.UserSession
	err := r.pool.QueryRow(ctx, `
		SELECT session_id, user_id, COALESCE(tenant_id, ''), access_expires_at, refresh_expires_at, revoked_at, revoked_reason
		FROM user_sessions WHERE session_id = $1`, sessionID,
	).Scan(&s.SessionID, &s.UserID, &s.TenantID, &s.AccessExpiresAt, &s.RefreshExpiresAt, &revokedAt, &revokedReason)
	if errors.Is(err, pgx.ErrNoRows) {
		return false, nil, fmt.Errorf("session not found: %s", sessionID)
	}
	if err != nil {
		return false, nil, err
	}
	if revokedAt != nil {
		return false, &s, nil // 已被吊销
	}
	return true, &s, nil
}

// UpdateLastLogin — 登录成功后异步刷新
func (r *UserRepo) UpdateLastLogin(ctx context.Context, userID int64) error {
	_, err := r.pool.Exec(ctx, `
		UPDATE admin_users SET last_login = NOW() WHERE user_id = $1`, userID)
	return err
}
