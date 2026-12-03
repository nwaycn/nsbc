# Admin 多账号登录 — 完整实现细节

> 本文档是 [architecture.md §2.1.4](file:///d:/github/nsbc/examples/event_client/go/ai_agent/docs/architecture.md#L276) 的展开，为编码阶段提供可直接参考的实现蓝图。

---

## 1. 设计原则（踩过坑才定下来的）

| 决策 | 为什么 | 反面教训 |
|------|--------|----------|
| **服务端可撤销会话**（不走纯 JWT 黑盒） | 纯 JWT 签发后无法吊销，logout 不能立即失效；服务端 session 表让每个 token 有记录可查可吊销 | 经验 #928178：纯 JWT 方案导致"禁用账号后用户还能继续操作" |
| **允许多设备同时登录**（不强制单 token） | PC + 手机同时登录是真实需求，强制单 token = 用户体验灾难 | 经验 #928178：强制单 token 被用户投诉，来回切换方案引发表结构回滚 |
| **租户隔离 fail-closed** | 任何请求缺失 tenant_id 或角色不匹配 → 直接拒绝（而不是降级放行） | 经验 #626104：map/struct 混用导致租户上下文解析为空 → 隔离退化 |
| **会话键复合化** | 所有会话/缓存 key = `tenant_id + user_id + session_id`，禁止只用 session_id | 经验 #626104：仅用 session_id 导致跨租户串话 |
| **强类型 claims** | JWT claims 用 Go struct（`AuthClaims`），不用 `map[string]any` | 经验 #626104：map/struct 混用导致调用链上解析不一致 |

---

## 2. 数据库 DDL

```sql
-- 必须先执行（PostgreSQL 16+）
CREATE EXTENSION IF NOT EXISTS pgcrypto;

-- ===== 用户表 =====
CREATE TABLE admin_users (
    user_id     BIGSERIAL PRIMARY KEY,
    username    VARCHAR(64) UNIQUE NOT NULL,
    password    VARCHAR(255) NOT NULL,          -- bcrypt hash（用 golang.org/x/crypto/bcrypt）
    email       VARCHAR(128),
    role        VARCHAR(16) NOT NULL,           -- super_admin | tenant_admin | operator | viewer
    tenant_id   VARCHAR(64),                     -- NULL=全局 super_admin; 非 NULL=租户专属
    status      VARCHAR(16) DEFAULT 'active',   -- active | suspended | deleted
    last_login  TIMESTAMPTZ,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX idx_admin_users_tenant_status ON admin_users (tenant_id, status);
CREATE INDEX idx_admin_users_username ON admin_users (username);

-- ===== 服务端可撤销会话表 =====
-- 核心设计：JWT 的 jti claim = 本表 session_id
-- 每个 access_token 的 jti 都有一行记录，可被 revoked_at 标记失效
CREATE TABLE user_sessions (
    session_id      VARCHAR(64) PRIMARY KEY,        -- 存 JWT 的 jti claim (crypto/rand hex 32 bytes)
    user_id         BIGINT NOT NULL REFERENCES admin_users(user_id) ON DELETE CASCADE,
    tenant_id       VARCHAR(64),                     -- 冗余存储（加速越界检测，不用 JOIN）
    device_id       VARCHAR(128),                   -- 设备指纹（UA hash + IP hash），可选
    device_info     JSONB DEFAULT '{}',             -- {"user_agent": "...", "ip": "...", "os": "..."}
    access_expires_at  TIMESTAMPTZ NOT NULL,        -- access_token 过期时间（2h）
    refresh_expires_at TIMESTAMPTZ,                 -- refresh_token 过期时间（7d）
    revoked_at      TIMESTAMPTZ,                     -- NULL=有效; 非 NULL=已失效
    revoked_reason  VARCHAR(32),                    -- logout | password_changed | admin_kick | session_expired | tenant_suspended
    created_at      TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX idx_user_sessions_user_revoked ON user_sessions (user_id, revoked_at);
CREATE INDEX idx_user_sessions_tenant ON user_sessions (tenant_id);
CREATE INDEX idx_user_sessions_expired ON user_sessions (access_expires_at) WHERE revoked_at IS NULL;

-- ===== 审计日志（所有登录/登出/踢下线事件）=====
CREATE TABLE auth_audit_log (
    log_id      BIGSERIAL PRIMARY KEY,
    event_type  VARCHAR(32) NOT NULL,               -- login | logout | kick | token_refresh | password_change | login_failed
    user_id     BIGINT,
    tenant_id   VARCHAR(64),
    session_id  VARCHAR(64),
    ip          VARCHAR(64),
    user_agent  TEXT,
    details     JSONB DEFAULT '{}',
    created_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX idx_auth_audit_user ON auth_audit_log (user_id, created_at);
CREATE INDEX idx_auth_audit_tenant ON auth_audit_log (tenant_id, created_at);

-- ===== 幂等迁移（避免经验 #928178 的"以为加了字段实际没生效"问题）=====
-- 初始化脚本里加一段（SQL 必须幂等，已存在列不报错）:
DO $$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM information_schema.columns WHERE table_name='user_sessions' AND column_name='device_info') THEN
        ALTER TABLE user_sessions ADD COLUMN device_info JSONB DEFAULT '{}';
    END IF;
END$$;
```

---

## 3. Go 数据结构

```go
// auth/models.go

const (
    RoleSuperAdmin   = "super_admin"
    RoleTenantAdmin  = "tenant_admin"
    RoleOperator     = "operator"
    RoleViewer       = "viewer"

    UserStatusActive    = "active"
    UserStatusSuspended = "suspended"
    UserStatusDeleted   = "deleted"

    AuthHeader = "Authorization"
    Bearer     = "Bearer "

    AccessTokenTTL  = 2 * time.Hour
    RefreshTokenTTL = 7 * 24 * time.Hour
)

// AuthClaims — JWT claims 统一结构（强类型，不要用 map）
// 不要用 jwt.MapClaims！避免类型断言到处写
type AuthClaims struct {
    jwt.RegisteredClaims                     // 含 jti (session_id) / exp / iat / sub (user_id)
    UserID    int64  `json:"uid"`
    TenantID  string `json:"tid"`           // 冗余但关键：快速越界检查
    Role      string `json:"role"`
    Username  string `json:"uname"`
    IsRefresh bool   `json:"refresh,omitempty"`  // true=refresh_token
}

// LoginRequest / Response
type LoginRequest struct {
    Username string `json:"username" validate:"required,min=3,max=64"`
    Password string `json:"password" validate:"required,min=6"`
}

type LoginResponse struct {
    AccessToken  string `json:"access_token"`
    RefreshToken string `json:"refresh_token"`
    ExpiresAt    int64  `json:"expires_at"`      // Unix
    UserID       int64  `json:"user_id"`
    Role         string `json:"role"`
    TenantID     string `json:"tenant_id"`
}

// SessionInfo — 返回给 Admin 管理会话列表
type SessionInfo struct {
    SessionID      string    `json:"session_id"`
    UserID         int64     `json:"user_id"`
    Username       string    `json:"username"`
    TenantID       string    `json:"tenant_id"`
    DeviceInfo     string    `json:"device_info"`
    AccessExpires  time.Time `json:"access_expires_at"`
    RefreshExpires time.Time `json:"refresh_expires_at"`
    CreatedAt      time.Time `json:"created_at"`
    RevokedAt      *time.Time `json:"revoked_at,omitempty"`
    RevokedReason  string    `json:"revoked_reason,omitempty"`
}

// TenantScope — 注入 context 的租户级范围
type TenantScope struct {
    TenantID string
    Role     string
}
```

---

## 4. 核心实现流程（Go 伪代码 → 可直接落地）

### 4.1 登录

```go
// auth/service.go

func (s *AuthService) Login(ctx context.Context, req LoginRequest, remoteIP, userAgent string) (*LoginResponse, error) {
    // 1. 查用户
    var user adminUser
    err := s.pgx.QueryRow(ctx, `
        SELECT user_id, username, password, role, tenant_id, status
        FROM admin_users WHERE username = $1`, req.Username,
    ).Scan(&user.UserID, &user.Username, &user.Password, &user.Role, &user.TenantID, &user.Status)
    if errors.Is(err, pgx.ErrNoRows) {
        s.audit(AuthEventLoginFailed, 0, "", remoteIP, userAgent, map[string]any{"reason": "user_not_found"})
        return nil, ErrInvalidCredentials
    }

    // 2. 检查状态
    switch user.Status {
    case UserStatusSuspended:
        return nil, ErrUserSuspended
    case UserStatusDeleted:
        return nil, ErrInvalidCredentials
    }

    // 3. 校验密码
    if err := bcrypt.CompareHashAndPassword([]byte(user.Password), []byte(req.Password)); err != nil {
        s.audit(AuthEventLoginFailed, user.UserID, user.TenantID, remoteIP, userAgent, map[string]any{"reason": "wrong_password"})
        return nil, ErrInvalidCredentials
    }

    // 4. 生成 session_id (crypto/rand → hex)
    sessionID := randomHex(32)

    // 5. 生成两个 JWT（access 短期 + refresh 长期，同一个 jti）
    now := time.Now()
    accessClaims := AuthClaims{
        RegisteredClaims: jwt.RegisteredClaims{
            ID:        sessionID,        // jti
            Subject:   strconv.FormatInt(user.UserID, 10),
            IssuedAt:  jwt.NewNumericDate(now),
            ExpiresAt: jwt.NewNumericDate(now.Add(AccessTokenTTL)),
        },
        UserID:   user.UserID,
        TenantID: user.TenantID,
        Role:     user.Role,
        Username: user.Username,
    }
    accessToken := s.signJWT(accessClaims)

    refreshClaims := accessClaims
    refreshClaims.IsRefresh = true
    refreshClaims.RegisteredClaims.ExpiresAt = jwt.NewNumericDate(now.Add(RefreshTokenTTL))
    refreshToken := s.signJWT(refreshClaims)

    // 6. 写 user_sessions（INSERT，不删旧行 → 多设备同时在线）
    //    用 pgx.ConnPool Exec
    _, err = s.pgx.Exec(ctx, `
        INSERT INTO user_sessions (session_id, user_id, tenant_id, device_info,
                                   access_expires_at, refresh_expires_at, created_at)
        VALUES ($1, $2, $3, $4, $5, $6, NOW())`,
        sessionID, user.UserID, user.TenantID,
        map[string]any{"user_agent": userAgent, "ip": remoteIP},
        now.Add(AccessTokenTTL), now.Add(RefreshTokenTTL),
    )
    if err != nil {
        return nil, err
    }

    // 7. 更新 last_login
    _, _ = s.pgx.Exec(ctx, `UPDATE admin_users SET last_login = NOW() WHERE user_id = $1`, user.UserID)

    // 8. 审计日志
    s.audit(AuthEventLogin, user.UserID, user.TenantID, remoteIP, userAgent, nil)

    return &LoginResponse{
        AccessToken:  accessToken,
        RefreshToken: refreshToken,
        ExpiresAt:    now.Add(AccessTokenTTL).Unix(),
        UserID:       user.UserID,
        Role:         user.Role,
        TenantID:     user.TenantID,
    }, nil
}
```

### 4.2 Token 验证中间件

```go
// auth/middleware.go

func AuthMiddleware(pgx *pgxpool.Pool, jwtSecret []byte) gin.HandlerFunc {
    return func(c *gin.Context) {
        // 1. 提取 Bearer token
        header := c.GetHeader(authHeader)
        if !strings.HasPrefix(header, bearerPrefix) {
            c.AbortWithStatusJSON(401, gin.H{"error": "missing_token"})
            return
        }
        rawToken := strings.TrimPrefix(header, bearerPrefix)

        // 2. 解析 JWT（只验签名，jti/exp 后面还要查库二次确认）
        var claims AuthClaims
        token, err := jwt.ParseWithClaims(rawToken, &claims, func(t *jwt.Token) (any, error) {
            return jwtSecret, nil
        })
        if err != nil || !token.Valid {
            c.AbortWithStatusJSON(401, gin.H{"error": "invalid_token"})
            return
        }

        // 3. 查 user_sessions —— 这是核心，纯 JWT 做不到这步
        ctx := c.Request.Context()
        row := pgx.QueryRow(ctx, `
            SELECT revoked_at, access_expires_at, refresh_expires_at, revoked_reason
            FROM user_sessions WHERE session_id = $1`,
            claims.RegisteredClaims.ID,  // jti
        )
        var revokedAt, accessExpires, refreshExpires *time.Time
        var revokedReason sql.NullString
        // ... Scan
        if err != nil {
            c.AbortWithStatusJSON(401, gin.H{"error": "session_not_found"})
            return
        }
        if revokedAt != nil {
            // 已被 logout / kick / tenant_suspended
            c.AbortWithStatusJSON(401, gin.H{
                "error":  "session_revoked",
                "reason": revokedReason.String,
            })
            return
        }
        if accessExpires != nil && accessExpires.Before(time.Now()) {
            c.AbortWithStatusJSON(401, gin.H{"error": "session_expired"})
            return
        }

        // 4. 查用户状态（suspended / deleted）
        var userStatus string
        err = pgx.QueryRow(ctx, `SELECT status FROM admin_users WHERE user_id = $1`, claims.UserID).Scan(&userStatus)
        if userStatus == UserStatusSuspended || userStatus == UserStatusDeleted {
            c.AbortWithStatusJSON(401, gin.H{"error": "user_disabled"})
            return
        }

        // 5. 写入 gin context —— handler 里用 c.MustGet("claims").(*AuthClaims)
        c.Set("claims", claims)
        c.Set("tenant_scope", TenantScope{
            TenantID: claims.TenantID,
            Role:     claims.Role,
        })

        c.Next()
    }
}
```

### 4.3 租户隔离中间件（fail-closed）

```go
func RequireTenantMatch(paramName string) gin.HandlerFunc {
    return func(c *gin.Context) {
        claims := c.MustGet("claims").(*AuthClaims)
        urlTenant := c.Param(paramName)   // 来自 URL path，如 /tenants/{tenant_id}/scenarios

        // super_admin 可以跨租户
        if claims.Role == RoleSuperAdmin {
            c.Next()
            return
        }

        // tenant_admin/operator/viewer: URL tenant_id 必须 == claims.TenantID
        if urlTenant != "" && urlTenant != claims.TenantID {
            // ✅ fail-closed: 不匹配直接 403
            // ✅ 防越界: 写 URL tenant_B 但 JWT 是 tenant_A → 拒绝
            c.AbortWithStatusJSON(403, gin.H{
                "error":          "tenant_mismatch",
                "requested":      urlTenant,
                "user_tenant":    claims.TenantID,
            })
            return
        }

        // 强制把 URL tenant_id 设为 claims.TenantID（防止 URL tenant_id 为空的情况）
        if urlTenant == "" {
            c.Params = append(c.Params, gin.Param{Key: paramName, Value: claims.TenantID})
        }
        c.Next()
    }
}

// 角色检查中间件（可链式组合）
func RequireRoles(roles ...string) gin.HandlerFunc {
    roleSet := make(map[string]struct{}, len(roles))
    for _, r := range roles { roleSet[r] = struct{}{} }
    return func(c *gin.Context) {
        claims := c.MustGet("claims").(*AuthClaims)
        if _, ok := roleSet[claims.Role]; !ok {
            c.AbortWithStatusJSON(403, gin.H{
                "error":          "insufficient_role",
                "required":       roles,
                "user_role":      claims.Role,
            })
            return
        }
        c.Next()
    }
}
```

### 4.4 路由注册示例

```go
// auth/routes.go

func RegisterAuthRoutes(r *gin.Engine, deps *Deps) {
    api := r.Group("/admin/v1")

    // 公开（不需要 token）
    api.POST("/auth/login", rateLimit(loginRateLimit), deps.AuthService.Login)
    api.POST("/auth/refresh", deps.AuthService.Refresh)
    api.POST("/auth/login", ...)  // 已有

    // 需要登录（AuthMiddleware + 租户隔离 + 角色）
    protected := api.Group("").Use(
        AuthMiddleware(deps.Pgx, deps.JWTSecret),
    )

    // 自己的会话（登出）
    protected.POST("/auth/logout", deps.AuthService.Logout)
    protected.GET("/auth/me", deps.AuthService.Me)

    // ten
    // ----------
    protected.GET("/tenants",
        RequireRoles(RoleSuperAdmin, RoleTenantAdmin, RoleOperator, RoleViewer),
        deps.TenantService.List,
    )
    protected.POST("/tenants",
        RequireRoles(RoleSuperAdmin),   // 只有 super_admin 能创建租户
        deps.TenantService.Create,
    )
    protected.GET("/tenants/:tenant_id",
        RequireTenantMatch("tenant_id"),
        deps.TenantService.Get,
    )
    protected.PUT("/tenants/:tenant_id",
        RequireRoles(RoleSuperAdmin, RoleTenantAdmin),
        RequireTenantMatch("tenant_id"),
        deps.TenantService.Update,
    )

    // scenarios — 租户隔离 + 角色
    protected.GET("/tenants/:tenant_id/scenarios",
        RequireTenantMatch("tenant_id"),
        deps.ScenarioService.List,
    )
    protected.POST("/tenants/:tenant_id/scenarios",
        RequireRoles(RoleSuperAdmin, RoleTenantAdmin, RoleOperator),
        RequireTenantMatch("tenant_id"),
        deps.ScenarioService.Create,
    )

    // campaigns / skills / logs / ... 同样模式
    protected.POST("/tenants/:tenant_id/campaigns",
        RequireRoles(RoleSuperAdmin, RoleTenantAdmin, RoleOperator),
        RequireTenantMatch("tenant_id"),
        deps.CampaignService.Create,
    )

    // Admin 踢下线（super_admin 或 tenant_admin 可以踢自己租户的）
    protected.DELETE("/sessions/:session_id",
        RequireRoles(RoleSuperAdmin, RoleTenantAdmin),
        deps.AuthService.KickSession,
    )
    protected.DELETE("/tenants/:tenant_id/sessions",
        RequireRoles(RoleSuperAdmin, RoleTenantAdmin),
        RequireTenantMatch("tenant_id"),
        deps.AuthService.KickTenantAllSessions,
    )
}
```

### 4.5 登出 / 踢下线

```go
func (s *AuthService) Logout(ctx context.Context, sessionID string) error {
    _, err := s.pgx.Exec(ctx, `
        UPDATE user_sessions SET revoked_at = NOW(), revoked_reason = 'logout'
        WHERE session_id = $1 AND revoked_at IS NULL`, sessionID)
    return err
}

func (s *AuthService) KickSession(ctx context.Context, sessionID, reason string) error {
    _, err := s.pgx.Exec(ctx, `
        UPDATE user_sessions SET revoked_at = NOW(), revoked_reason = $1
        WHERE session_id = $2 AND revoked_at IS NULL`,
        reason, sessionID)
    return err
}

func (s *AuthService) KickTenantAllSessions(ctx context.Context, tenantID string, reason string) error {
    _, err := s.pgx.Exec(ctx, `
        UPDATE user_sessions SET revoked_at = NOW(), revoked_reason = $1
        WHERE tenant_id = $2 AND revoked_at IS NULL`,
        reason, tenantID)
    return err
}
```

---

## 5. RBAC 完整权限矩阵

| API | super_admin | tenant_admin | operator | viewer | 隔离检查 |
|-----|:-----------:|:-----------:|:--------:|:------:|:--------:|
| POST `/admin/v1/tenants` | ✅ | ❌ | ❌ | ❌ | — |
| GET `/admin/v1/tenants` | 全部 | 自己租户 | 自己租户 | 自己租户 | 强制 |
| PUT `/admin/v1/tenants/:id` | 全部 | 自己租户 | ❌ | ❌ | tenant_id |
| DELETE `/admin/v1/tenants/:id` | ✅ | ❌ | ❌ | ❌ | — |
| CRUD `tenants/:id/scenarios` | 全部 | 自己租户 | 自己租户 | ❌ | tenant_id |
| CRUD `tenants/:id/skills` | 全部 | 自己租户 | 自己租户 | ❌ | tenant_id |
| CRUD `tenants/:id/campaigns` | 全部 | 自己租户 | 自己租户 | ❌ | tenant_id |
| GET `tenants/:id/logs` | 全部 | 自己租户 | 自己租户 | 自己租户 | tenant_id |
| GET `tenants/:id/metrics` | 全部 | 自己租户 | 自己租户 | 自己租户 | tenant_id |
| POST `tenants/:id/campaigns/:id/start` | 全部 | 自己租户 | 自己租户 | ❌ | tenant_id |
| POST `tenants/:id/campaigns/:id/pause` | 全部 | 自己租户 | 自己租户 | ❌ | tenant_id |
| DELETE `sessions/:id` | ✅ | 自己租户 | ❌ | ❌ | — |
| DELETE `tenants/:id/sessions` | ✅ | 自己租户 | ❌ | ❌ | tenant_id |
| POST `tenants/:id/users` | 全部 | 自己租户 | ❌ | ❌ | tenant_id |
| /health /metrics (公开) | ✅ | ✅ | ✅ | ✅ | — |

---

## 6. 定期清理任务

```go
// auth/janitor.go
// 每天凌晨 3 点清理过期会话

func (s *AuthService) StartJanitor(cronExp string) error {
    c := cron.New()
    _, err := c.AddFunc(cronExp, func() {
        ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
        defer cancel()

        // 清理 access_token 已过期 + 3 天以上的
        res, _ := s.pgx.Exec(ctx, `
            DELETE FROM user_sessions
            WHERE revoked_at IS NOT NULL
               OR (access_expires_at < NOW() - INTERVAL '3 days')`,
        )
        log.Infof("auth janitor: cleaned %d sessions", res.RowsAffected())
    })
    if err != nil { return err }
    c.Start()
    return nil
}
```

---

## 7. 安全加固清单

| 项 | 做法 |
|----|------|
| **密码存储** | bcrypt cost=12（不要 MD5/SHA1）|
| **密码传输** | HTTPS 强制 + 服务端做 rate limit（登录接口每 IP 10 次/分钟）|
| **JWT secret** | 从环境变量读 `AGENT_JWT_SECRET`，至少 32 bytes（`openssl rand -hex 32`）|
| **JWT 算法** | 固定 HS256，禁止 none 算法 |
| **token 验证** | 签名验证 + `nbf/iat/exp` 检查 + 查库二次确认 revoked_at（三重防线）|
| **SQL 注入** | pgx 参数化查询（所有值用 $1/$2，不拼接字符串）|
| **审计日志** | 所有登录/登出/踢下线写入 auth_audit_log，保留 180 天 |
| **租户隔离** | 任何带 tenant_id 的查询都必须同时从 URL 和 claims 两处比对 |
| **fail-closed** | 任何字段缺失 / claims 为空 / 签名无效 → 401/403，绝不降级放行 |
