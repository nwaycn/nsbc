// Package admin — AI 模型配置 API（AI话术生成器设计.md §7.1 / §10）
//
// 端点（基址 /admin/v1/tenants/:tenant_id）：
//
//	GET    /llm/profiles            — 列表（key 脱敏）
//	POST   /llm/profiles            — 新增（key 加密存储）
//	PATCH  /llm/profiles/:id        — 修改（api_key 留空则不变）
//	DELETE /llm/profiles/:id        — 删除
//	POST   /llm/profiles/:id/test   — 连通性测试（发一句 ping）
//
// KEY 安全约定：
//   - 明文只在「进程内存 + 出站请求头」出现，DB 只存 AES-256-GCM 密文（nonce||ct）
//   - 主密钥 = NSBC_LLM_MASTER_KEY 环境变量；缺省时用 JWT 签名密钥派生（零配置可用，
//     换 JWT secret 会导致旧 key 解不开 → 前端提示重新填写）
//   - 任何响应只回 api_key_hint（后 4 位）
package admin

import (
	"crypto/aes"
	"crypto/cipher"
	"crypto/rand"
	"crypto/sha256"
	"errors"
	"net/http"
	"os"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/provider"
)

const (
	// llmMasterKeyEnv — 静态加密主密钥环境变量
	llmMasterKeyEnv = "NSBC_LLM_MASTER_KEY"
	// llmChatTimeout — 生成/测试单次请求超时（模型吐 1–2k token 需要时间）
	llmChatTimeout = 120 * time.Second
)

// =============================================================================
// 密钥派生与 AES-GCM
// =============================================================================

// resolveLLMMasterKey 解析 32 字节主密钥（nil = 未配置，生成功能禁用）
func resolveLLMMasterKey(authSvc *auth.AuthService) []byte {
	seed := strings.TrimSpace(os.Getenv(llmMasterKeyEnv))
	if seed == "" && authSvc != nil {
		seed = string(authSvc.SecretMaterial())
	}
	if seed == "" {
		return nil
	}
	sum := sha256.Sum256([]byte("nsbc/llm-profile/v1|" + seed))
	return sum[:]
}

func newGCM(master []byte) (cipher.AEAD, error) {
	if len(master) == 0 {
		return nil, errors.New("llm master key missing")
	}
	block, err := aes.NewCipher(master)
	if err != nil {
		return nil, err
	}
	return cipher.NewGCM(block)
}

// DecryptSecret 解密入库密文。签名密钥（biz_api_endpoints.sign_secret_enc）与
// llm_profiles.api_key_enc 复用同一主密钥，故此处导出给 varfetch 使用。
// 任何接口都不得返回明文，只用于运行时签名。
func DecryptSecret(authSvc *auth.AuthService, enc []byte) (string, error) {
	return decryptAPIKey(resolveLLMMasterKey(authSvc), enc)
}

// encryptAPIKey 加密明文 key，返回 nonce||ciphertext
func encryptAPIKey(master []byte, plain string) ([]byte, error) {
	if plain == "" {
		return nil, nil
	}
	gcm, err := newGCM(master)
	if err != nil {
		return nil, err
	}
	nonce := make([]byte, gcm.NonceSize())
	if _, err := rand.Read(nonce); err != nil {
		return nil, err
	}
	return gcm.Seal(nonce, nonce, []byte(plain), nil), nil
}

// decryptAPIKey 解密 nonce||ciphertext
func decryptAPIKey(master, enc []byte) (string, error) {
	if len(enc) == 0 {
		return "", nil
	}
	gcm, err := newGCM(master)
	if err != nil {
		return "", err
	}
	if len(enc) < gcm.NonceSize() {
		return "", errors.New("ciphertext too short")
	}
	nonce, ct := enc[:gcm.NonceSize()], enc[gcm.NonceSize():]
	out, err := gcm.Open(nil, nonce, ct, nil)
	if err != nil {
		return "", errors.New("api key 解密失败（主密钥已变更？请重新填写 key）")
	}
	return string(out), nil
}

// keyHint 取后 4 位用于展示（sk-****abcd）
func keyHint(plain string) string {
	if len(plain) <= 4 {
		return plain
	}
	return plain[len(plain)-4:]
}

// normalizeLLMEndpoint 允许用户只填 base 地址：
//
//	https://api.deepseek.com                     → + /v1/chat/completions
//	https://api.deepseek.com/v1                  → + /chat/completions
//	.../compatible-mode/v1（通义）               → + /chat/completions
//	http://127.0.0.1:11434（本地 Ollama）        → + /v1/chat/completions
func normalizeLLMEndpoint(raw string) string {
	s := strings.TrimSpace(raw)
	if s == "" {
		return ""
	}
	s = strings.TrimSuffix(s, "/")
	if strings.HasSuffix(s, "/chat/completions") {
		return s
	}
	if strings.HasSuffix(s, "/v1") {
		return s + "/chat/completions"
	}
	return s + "/v1/chat/completions"
}

// llmClientFor 由配置构造 OpenAI 兼容客户端（解密 key）
func llmClientFor(p *pg.LLMProfile, master []byte) (*provider.OpenAICompatLLM, error) {
	key, err := decryptAPIKey(master, p.APIKeyEnc)
	if err != nil {
		return nil, err
	}
	return provider.NewOpenAICompatLLMWithTimeout(normalizeLLMEndpoint(p.Endpoint), p.Model, key, llmChatTimeout), nil
}

// =============================================================================
// 路由
// =============================================================================

// llmProfileDTO — 出站结构（永远不含明文 key）
type llmProfileDTO struct {
	ProfileID   int64     `json:"profile_id"`
	Name        string    `json:"name"`
	Provider    string    `json:"provider"`
	Endpoint    string    `json:"endpoint"`
	Model       string    `json:"model"`
	HasAPIKey   bool      `json:"has_api_key"`
	APIKeyHint  string    `json:"api_key_hint"`
	Temperature float64   `json:"temperature"`
	MaxTokens   int       `json:"max_tokens"`
	Enabled     bool      `json:"enabled"`
	CreatedAt   time.Time `json:"created_at"`
	UpdatedAt   time.Time `json:"updated_at"`
}

func toLLMProfileDTO(p pg.LLMProfile) llmProfileDTO {
	return llmProfileDTO{
		ProfileID: p.ProfileID, Name: p.Name, Provider: p.Provider,
		Endpoint: p.Endpoint, Model: p.Model,
		HasAPIKey: len(p.APIKeyEnc) > 0, APIKeyHint: p.APIKeyHint,
		Temperature: p.Temperature, MaxTokens: p.MaxTokens, Enabled: p.Enabled,
		CreatedAt: p.CreatedAt, UpdatedAt: p.UpdatedAt,
	}
}

// llmProfileReq — 入站结构（api_key 为空表示不改）
type llmProfileReq struct {
	Name        string   `json:"name"`
	Provider    string   `json:"provider"`
	Endpoint    string   `json:"endpoint"`
	Model       string   `json:"model"`
	APIKey      string   `json:"api_key"`
	Temperature *float64 `json:"temperature"`
	MaxTokens   *int     `json:"max_tokens"`
	Enabled     *bool    `json:"enabled"`
}

// requireWriteRole 写操作需 tenant_admin / super_admin（与 flow 路由一致）
func requireWriteRole(c *gin.Context) {
	claims, ok := c.Get("claims")
	if !ok {
		c.AbortWithStatusJSON(http.StatusUnauthorized, gin.H{"error": "unauthenticated"})
		return
	}
	role := claims.(*auth.AuthClaims).Role
	if role != auth.RoleSuperAdmin && role != auth.RoleTenantAdmin {
		c.AbortWithStatusJSON(http.StatusForbidden, gin.H{"error": "insufficient_role"})
		return
	}
	c.Next()
}

// NewLLMRoutes 注册模型配置路由（挂在 protected 组上）
func NewLLMRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool, authSvc *auth.AuthService) {
	if pool == nil {
		return
	}
	repo := pg.NewLLMRepo(pool)
	master := resolveLLMMasterKey(authSvc)

	g := protected.Group("/admin/v1/tenants/:tenant_id/llm")
	g.Use(TenantMiddleware())
	g.Use(func(c *gin.Context) {
		if c.Request.Method == http.MethodGet || c.Request.Method == http.MethodHead {
			c.Next()
			return
		}
		requireWriteRole(c)
	})

	// -------- 列表 --------
	g.GET("/profiles", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		rows, err := repo.List(c.Request.Context(), tenantID)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		out := make([]llmProfileDTO, 0, len(rows))
		for _, p := range rows {
			out = append(out, toLLMProfileDTO(p))
		}
		c.JSON(http.StatusOK, gin.H{"items": out, "total": len(out), "master_key_ready": len(master) > 0})
	})

	// -------- 新增 --------
	g.POST("/profiles", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		var req llmProfileReq
		if err := c.ShouldBindJSON(&req); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		if strings.TrimSpace(req.Name) == "" || strings.TrimSpace(req.Endpoint) == "" || strings.TrimSpace(req.Model) == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "name / endpoint / model 必填"})
			return
		}
		if len(master) == 0 {
			c.JSON(http.StatusServiceUnavailable, gin.H{"error": "llm_master_key_missing",
				"detail": "未配置 " + llmMasterKeyEnv + "，无法加密存储 API Key"})
			return
		}
		enc, err := encryptAPIKey(master, strings.TrimSpace(req.APIKey))
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": "encrypt: " + err.Error()})
			return
		}
		p := pg.LLMProfile{
			TenantID: tenantID, Name: strings.TrimSpace(req.Name),
			Provider: defaultStr(req.Provider, "openai_compat"),
			Endpoint: strings.TrimSpace(req.Endpoint), Model: strings.TrimSpace(req.Model),
			APIKeyEnc: enc, APIKeyHint: keyHint(strings.TrimSpace(req.APIKey)),
			Temperature: 0.3, MaxTokens: 4096, Enabled: true,
		}
		if req.Temperature != nil {
			p.Temperature = *req.Temperature
		}
		if req.MaxTokens != nil && *req.MaxTokens > 0 {
			p.MaxTokens = *req.MaxTokens
		}
		if req.Enabled != nil {
			p.Enabled = *req.Enabled
		}
		if err := repo.Create(c.Request.Context(), &p); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, toLLMProfileDTO(p))
	})

	// -------- 修改 --------
	g.PATCH("/profiles/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, err := strconv.ParseInt(c.Param("id"), 10, 64)
		if err != nil || id <= 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid id"})
			return
		}
		cur, err := repo.Get(c.Request.Context(), tenantID, id)
		if err != nil {
			writeLLMErr(c, err)
			return
		}
		var req llmProfileReq
		if err := c.ShouldBindJSON(&req); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		if s := strings.TrimSpace(req.Name); s != "" {
			cur.Name = s
		}
		if s := strings.TrimSpace(req.Provider); s != "" {
			cur.Provider = s
		}
		if s := strings.TrimSpace(req.Endpoint); s != "" {
			cur.Endpoint = s
		}
		if s := strings.TrimSpace(req.Model); s != "" {
			cur.Model = s
		}
		if req.Temperature != nil {
			cur.Temperature = *req.Temperature
		}
		if req.MaxTokens != nil && *req.MaxTokens > 0 {
			cur.MaxTokens = *req.MaxTokens
		}
		if req.Enabled != nil {
			cur.Enabled = *req.Enabled
		}
		if key := strings.TrimSpace(req.APIKey); key != "" {
			if len(master) == 0 {
				c.JSON(http.StatusServiceUnavailable, gin.H{"error": "llm_master_key_missing"})
				return
			}
			enc, err := encryptAPIKey(master, key)
			if err != nil {
				c.JSON(http.StatusInternalServerError, gin.H{"error": "encrypt: " + err.Error()})
				return
			}
			cur.APIKeyEnc = enc
			cur.APIKeyHint = keyHint(key)
		}
		if err := repo.Update(c.Request.Context(), cur); err != nil {
			writeLLMErr(c, err)
			return
		}
		c.JSON(http.StatusOK, toLLMProfileDTO(*cur))
	})

	// -------- 删除 --------
	g.DELETE("/profiles/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, err := strconv.ParseInt(c.Param("id"), 10, 64)
		if err != nil || id <= 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid id"})
			return
		}
		if err := repo.Delete(c.Request.Context(), tenantID, id); err != nil {
			writeLLMErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"status": "deleted", "profile_id": id})
	})

	// -------- 连通性测试 --------
	g.POST("/profiles/:id/test", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, err := strconv.ParseInt(c.Param("id"), 10, 64)
		if err != nil || id <= 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid id"})
			return
		}
		p, err := repo.Get(c.Request.Context(), tenantID, id)
		if err != nil {
			writeLLMErr(c, err)
			return
		}
		cli, err := llmClientFor(p, master)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		start := time.Now()
		reply, err := cli.Chat(c.Request.Context(), "你是一个连通性测试助手，只回复一个词。", "ping", nil, 0)
		costMs := int(time.Since(start).Milliseconds())
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"ok": false, "cost_ms": costMs, "error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{
			"ok": true, "cost_ms": costMs, "model": p.Model,
			"reply": truncateRunes(reply, 80),
		})
	})
}

func writeLLMErr(c *gin.Context, err error) {
	if errors.Is(err, pg.ErrLLMProfileNotFound) {
		c.JSON(http.StatusNotFound, gin.H{"error": "profile not found"})
		return
	}
	c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
}

// defaultStr 空串取默认值
func defaultStr(s, def string) string {
	if strings.TrimSpace(s) == "" {
		return def
	}
	return s
}

// truncateRunes 按字符截断（避免把多字节中文截成乱码）
func truncateRunes(s string, n int) string {
	r := []rune(s)
	if len(r) <= n {
		return s
	}
	return string(r[:n]) + "…"
}
