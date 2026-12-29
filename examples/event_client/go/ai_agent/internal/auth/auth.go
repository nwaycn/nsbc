// Package auth 实现 Admin 多账号登录 — JWT + RBAC + 服务端可撤销会话。
// 详细规格见 docs/admin-auth-implementation.md
package auth

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"strconv"
	"time"

	"github.com/golang-jwt/jwt/v5"
	"golang.org/x/crypto/bcrypt"
)

// =============================================================================
// Constants
// =============================================================================

const (
	RoleSuperAdmin  = "super_admin"
	RoleTenantAdmin = "tenant_admin"
	RoleOperator    = "operator"
	RoleViewer      = "viewer"

	UserStatusActive    = "active"
	UserStatusSuspended = "suspended"
	UserStatusDeleted   = "deleted"

	AccessTokenTTL  = 2 * time.Hour
	RefreshTokenTTL = 7 * 24 * time.Hour
)

// =============================================================================
// Errors
// =============================================================================

var (
	ErrInvalidCredentials = errors.New("invalid credentials")
	ErrUserSuspended      = errors.New("user suspended")
	ErrInvalidToken        = errors.New("invalid token")
	ErrSessionNotFound    = errors.New("session not found")
	ErrSessionRevoked     = errors.New("session revoked")
	ErrSessionExpired     = errors.New("session expired")
	ErrTenantMismatch     = errors.New("tenant mismatch")
	ErrInsufficientRole   = errors.New("insufficient role")
)

// =============================================================================
// Data Structures
// =============================================================================

// AuthClaims — 统一 JWT 结构（强类型，不要用 map）
type AuthClaims struct {
	jwt.RegisteredClaims
	UserID   int64  `json:"uid"`
	TenantID string `json:"tid"`   // 冗余但关键：快速越界检查
	Role     string `json:"role"`
	Username string `json:"uname"`
}

type LoginRequest struct {
	Username  string `json:"username"`
	Password  string `json:"password"`
	TenantID  string `json:"tenant_id"`   // 新增：租户编码（租户管理员必填，super_admin 留空）
	CaptchaID string `json:"captcha_id"`
	Captcha   string `json:"captcha"`
}

type LoginResponse struct {
	AccessToken  string `json:"access_token"`
	RefreshToken string `json:"refresh_token"`
	ExpiresAt    int64  `json:"expires_at"`
	UserID       int64  `json:"user_id"`
	Role         string `json:"role"`
	TenantID     string `json:"tenant_id"`
}

// AdminUser — 从 DB 取出来的用户
type AdminUser struct {
	UserID   int64
	Username string
	Password string // bcrypt hash
	Role     string
	TenantID string
	Status   string
}

// UserSession — 要写入 DB 的会话
type UserSession struct {
	SessionID        string
	UserID           int64
	TenantID         string
	AccessExpiresAt  time.Time
	RefreshExpiresAt time.Time
}

// =============================================================================
// JWT
// =============================================================================

type JWTManager struct {
	secret []byte
}

func NewJWTManager(secret []byte) *JWTManager {
	return &JWTManager{secret: secret}
}

func (j *JWTManager) Sign(claims *AuthClaims) (string, error) {
	token := jwt.NewWithClaims(jwt.SigningMethodHS256, claims)
	return token.SignedString(j.secret)
}

func (j *JWTManager) Parse(raw string) (*AuthClaims, error) {
	var claims AuthClaims
	token, err := jwt.ParseWithClaims(raw, &claims, func(t *jwt.Token) (any, error) {
		if _, ok := t.Method.(*jwt.SigningMethodHMAC); !ok {
			return nil, fmt.Errorf("unexpected signing method: %v", t.Header["alg"])
		}
		return j.secret, nil
	})
	if err != nil {
		return nil, err
	}
	if !token.Valid {
		return nil, fmt.Errorf("token not valid")
	}
	return &claims, nil
}

// =============================================================================
// UserRepo — DB 访问抽象（由 pg 包实现）
// =============================================================================

type UserRepo interface {
	// GetUserByUsername — super_admin 登录用（tenant_id 为空时）
	GetUserByUsername(ctx context.Context, username string) (*AdminUser, error)
	// GetUserByTenantUsername — 租户账号登录用（tenant_id 非空时）
	GetUserByTenantUsername(ctx context.Context, tenantID, username string) (*AdminUser, error)
	CreateSession(ctx context.Context, s *UserSession) error
	RevokeSession(ctx context.Context, sessionID, reason string) error
	IsSessionActive(ctx context.Context, sessionID string) (bool, *UserSession, error)
	UpdateLastLogin(ctx context.Context, userID int64) error
}

// =============================================================================
// AuthService
// =============================================================================

type AuthService struct {
	jwt  *JWTManager
	repo UserRepo
}

func NewAuthService(jwt *JWTManager, repo UserRepo) *AuthService {
	return &AuthService{jwt: jwt, repo: repo}
}

// SecretMaterial — JWT 签名密钥原文。
// 仅供「本地静态加密密钥派生」使用（如 llm_profiles.api_key 的 AES-GCM 主密钥），
// 不要拿它签/验 token，也不要返回给前端。
func (s *AuthService) SecretMaterial() []byte {
	if s == nil || s.jwt == nil {
		return nil
	}
	return s.jwt.secret
}

// Login — 登录完整流程
// tenantID 为空 = super_admin 登录（跨租户）；非空 = 租户账号登录（锁定本租户）
func (s *AuthService) Login(ctx context.Context, tenantID, username, password string) (*LoginResponse, error) {
	var user *AdminUser
	var err error
	if tenantID != "" {
		user, err = s.repo.GetUserByTenantUsername(ctx, tenantID, username)
	} else {
		user, err = s.repo.GetUserByUsername(ctx, username)
	}
	if err != nil {
		return nil, ErrInvalidCredentials
	}
	switch user.Status {
	case UserStatusSuspended:
		return nil, ErrUserSuspended
	case UserStatusDeleted:
		return nil, ErrInvalidCredentials
	}
	if err := bcrypt.CompareHashAndPassword([]byte(user.Password), []byte(password)); err != nil {
		return nil, ErrInvalidCredentials
	}

	sessionID := randomHex(32)
	now := time.Now()

	accessClaims := AuthClaims{
		RegisteredClaims: jwt.RegisteredClaims{
			ID:        sessionID,
			Subject:   strconv.FormatInt(user.UserID, 10),
			IssuedAt:  jwt.NewNumericDate(now),
			ExpiresAt: jwt.NewNumericDate(now.Add(AccessTokenTTL)),
		},
		UserID:   user.UserID,
		TenantID: user.TenantID,
		Role:     user.Role,
		Username: user.Username,
	}
	accessToken, err := s.jwt.Sign(&accessClaims)
	if err != nil {
		return nil, err
	}

	refreshClaims := accessClaims
	refreshClaims.RegisteredClaims.ExpiresAt = jwt.NewNumericDate(now.Add(RefreshTokenTTL))
	refreshToken, err := s.jwt.Sign(&refreshClaims)
	if err != nil {
		return nil, err
	}

	if err := s.repo.CreateSession(ctx, &UserSession{
		SessionID:        sessionID,
		UserID:           user.UserID,
		TenantID:         user.TenantID,
		AccessExpiresAt:  now.Add(AccessTokenTTL),
		RefreshExpiresAt: now.Add(RefreshTokenTTL),
	}); err != nil {
		return nil, err
	}

	go func() { _ = s.repo.UpdateLastLogin(context.Background(), user.UserID) }()

	return &LoginResponse{
		AccessToken:  accessToken,
		RefreshToken: refreshToken,
		ExpiresAt:    now.Add(AccessTokenTTL).Unix(),
		UserID:       user.UserID,
		Role:         user.Role,
		TenantID:     user.TenantID,
	}, nil
}

// Logout — 吊销当前 session
func (s *AuthService) Logout(ctx context.Context, sessionID string) error {
	return s.repo.RevokeSession(ctx, sessionID, "logout")
}

// ValidateToken — JWT 验签 + DB 查 revoked + 过期检查（三重防线）
func (s *AuthService) ValidateToken(ctx context.Context, raw string) (*AuthClaims, error) {
	claims, err := s.jwt.Parse(raw)
	if err != nil {
		return nil, ErrInvalidToken
	}
	active, session, err := s.repo.IsSessionActive(ctx, claims.RegisteredClaims.ID)
	if err != nil {
		return nil, ErrSessionNotFound
	}
	if !active {
		return nil, ErrSessionRevoked
	}
	if session.AccessExpiresAt.Before(time.Now()) {
		return nil, ErrSessionExpired
	}
	return claims, nil
}

// =============================================================================
// Tenant Isolation (fail-closed)
// =============================================================================

// RequireTenantMatch — tenant_admin/operator/viewer 的 URL tenant_id 必须 == claims.TenantID
func RequireTenantMatch(claims *AuthClaims, urlTenant string) error {
	if claims.Role == RoleSuperAdmin {
		return nil
	}
	if urlTenant != "" && urlTenant != claims.TenantID {
		return ErrTenantMismatch
	}
	return nil
}

// =============================================================================
// RBAC Permission Matrix
// =============================================================================

// RoleChecker — API 权限矩阵（纯逻辑，不碰 DB）
type RoleChecker struct {
	apiPermissions map[string]map[string]bool
}

func NewRoleChecker() *RoleChecker {
	return &RoleChecker{
		apiPermissions: map[string]map[string]bool{
			"POST   /admin/v1/tenants":                           {RoleSuperAdmin: true},
			"GET    /admin/v1/tenants":                           {RoleSuperAdmin: true, RoleTenantAdmin: true, RoleOperator: true, RoleViewer: true},
			"PUT    /admin/v1/tenants/:tenant_id":                {RoleSuperAdmin: true, RoleTenantAdmin: true},
			"DELETE /admin/v1/tenants/:tenant_id":                {RoleSuperAdmin: true},
			"GET    /admin/v1/tenants/:tenant_id/scenarios":      {RoleSuperAdmin: true, RoleTenantAdmin: true, RoleOperator: true, RoleViewer: true},
			"POST   /admin/v1/tenants/:tenant_id/scenarios":      {RoleSuperAdmin: true, RoleTenantAdmin: true, RoleOperator: true},
			"GET    /admin/v1/tenants/:tenant_id/campaigns":     {RoleSuperAdmin: true, RoleTenantAdmin: true, RoleOperator: true, RoleViewer: true},
			"POST   /admin/v1/tenants/:tenant_id/campaigns":     {RoleSuperAdmin: true, RoleTenantAdmin: true, RoleOperator: true},
			"DELETE /admin/v1/sessions/:session_id":              {RoleSuperAdmin: true, RoleTenantAdmin: true},
			"DELETE /admin/v1/tenants/:tenant_id/sessions":      {RoleSuperAdmin: true, RoleTenantAdmin: true},
		},
	}
}

func (rc *RoleChecker) Check(method, path, role string) bool {
	key := method + " " + path
	perms, ok := rc.apiPermissions[key]
	if !ok {
		return false
	}
	if len(perms) == 0 {
		return true
	}
	return perms[role]
}

// =============================================================================
// Util
// =============================================================================

func randomHex(n int) string {
	b := make([]byte, n)
	_, _ = rand.Read(b)
	return hex.EncodeToString(b)
}

// HashPassword — bcrypt cost=12（注册时用）
func HashPassword(password string) (string, error) {
	hash, err := bcrypt.GenerateFromPassword([]byte(password), 12)
	if err != nil {
		return "", err
	}
	return string(hash), nil
}
