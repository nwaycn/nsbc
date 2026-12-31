package admin

import (
	"errors"
	"net/http"
	"strconv"
	"strings"
	"time"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/varfetch"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"
)

// varEndpointTestReq 「测试调用」请求体：缺省值全部兜底，允许空 body
type varEndpointTestReq struct {
	CallID   string            `json:"call_id"`
	Caller   string            `json:"caller"`
	Callee   string            `json:"callee"`
	NodeKey  string            `json:"node_key"`
	FetchKey string            `json:"fetch_key"`
	Vars     map[string]string `json:"vars"`
}

// =============================================================================
// 业务接口（biz_api_endpoints）CRUD — AI话术变量改造.md §4.2 / §7.1
//
// 节点级取数用到的外部接口定义。密钥 sign_secret 只写不读：
// 入库走 AES-256-GCM（与 llm_profiles 同一主密钥），列表只回 has_secret。
// =============================================================================

// varEndpointReq 写请求体（sign_secret 只写）
type varEndpointReq struct {
	Name         string         `json:"name"`
	BizLine      string         `json:"biz_line"`
	FetchKey     string         `json:"fetch_key"`
	Method       string         `json:"method"`
	URL          string         `json:"url"`
	HeadersJSON  map[string]any `json:"headers_json"`
	Envelope     *bool          `json:"envelope"`
	BodyTemplate string         `json:"body_template"`
	SignMode     string         `json:"sign_mode"`
	Adapter      string         `json:"adapter"`
	TimeoutMs    *int64         `json:"timeout_ms"`
	Retry        *int64         `json:"retry"`
	OnFail       string         `json:"on_fail"`
	VarMapJSON   map[string]any `json:"var_map_json"`
	Enabled      *bool          `json:"enabled"`
	SignSecret   string         `json:"sign_secret"` // 留空 = 不修改
}

var (
	validOnFail   = map[string]bool{"": true, "use_default": true, "fallback_text": true, "hangup": true, "transfer": true}
	validSignMode = map[string]bool{"": true, "hmac_sha256": true, "none": true}
	validAdapter  = map[string]bool{"": true, "direct": true, "middleware": true}
)

// NewVarEndpointRoutes 注册 /admin/v1/tenants/:tenant_id/var/endpoints
func NewVarEndpointRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool, authSvc *auth.AuthService) {
	if pool == nil {
		return
	}
	repo := pg.NewVarFetchRepo(pool)
	master := resolveLLMMasterKey(authSvc)

	g := protected.Group("/admin/v1/tenants/:tenant_id/var")
	g.Use(TenantMiddleware())
	g.Use(func(c *gin.Context) {
		if c.Request.Method == http.MethodGet || c.Request.Method == http.MethodHead {
			c.Next()
			return
		}
		requireWriteRole(c)
	})

	// -------- 列表 --------
	g.GET("/endpoints", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		rows, err := repo.List(c.Request.Context(), tenantID)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": rows, "total": len(rows), "master_key_ready": len(master) > 0})
	})

	// -------- 单条 --------
	g.GET("/endpoints/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseEndpointID(c)
		if !ok {
			return
		}
		ep, err := repo.Get(c.Request.Context(), tenantID, id)
		if err != nil {
			writeVarEndpointErr(c, err)
			return
		}
		c.JSON(http.StatusOK, ep)
	})

	// -------- 新增 --------
	g.POST("/endpoints", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		var req varEndpointReq
		if err := c.ShouldBindJSON(&req); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		ep := pg.BizAPIEndpoint{
			TenantID:  tenantID,
			Name:      strings.TrimSpace(req.Name),
			BizLine:   strings.TrimSpace(req.BizLine),
			FetchKey:  strings.TrimSpace(req.FetchKey),
			Method:    defaultStr(strings.ToUpper(strings.TrimSpace(req.Method)), http.MethodPost),
			URL:       strings.TrimSpace(req.URL),
			Envelope:  true,
			SignMode:  defaultStr(strings.TrimSpace(req.SignMode), "hmac_sha256"),
			Adapter:   defaultStr(strings.TrimSpace(req.Adapter), "direct"),
			TimeoutMs: 1200,
			OnFail:    defaultStr(strings.TrimSpace(req.OnFail), "fallback_text"),
			Enabled:   true,
		}
		ep.HeadersJSON = req.HeadersJSON
		ep.VarMapJSON = req.VarMapJSON
		ep.BodyTemplate = req.BodyTemplate
		if req.Envelope != nil {
			ep.Envelope = *req.Envelope
		}
		if req.TimeoutMs != nil {
			ep.TimeoutMs = *req.TimeoutMs
		}
		if req.Retry != nil {
			ep.Retry = *req.Retry
		}
		if req.Enabled != nil {
			ep.Enabled = *req.Enabled
		}
		if msg := validateEndpoint(&ep); msg != "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": msg})
			return
		}
		enc, ok := encryptEndpointSecret(c, master, req.SignSecret)
		if !ok {
			return
		}
		if err := repo.Create(c.Request.Context(), &ep, enc); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, ep)
	})

	// -------- 修改（局部合并；sign_secret 留空表示不改） --------
	g.PATCH("/endpoints/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseEndpointID(c)
		if !ok {
			return
		}
		cur, err := repo.Get(c.Request.Context(), tenantID, id)
		if err != nil {
			writeVarEndpointErr(c, err)
			return
		}
		var req varEndpointReq
		if err := c.ShouldBindJSON(&req); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		if s := strings.TrimSpace(req.Name); s != "" {
			cur.Name = s
		}
		if s := strings.TrimSpace(req.BizLine); s != "" {
			cur.BizLine = s
		}
		if s := strings.TrimSpace(req.FetchKey); s != "" {
			cur.FetchKey = s
		}
		if s := strings.TrimSpace(req.Method); s != "" {
			cur.Method = strings.ToUpper(s)
		}
		if s := strings.TrimSpace(req.URL); s != "" {
			cur.URL = s
		}
		if req.HeadersJSON != nil {
			cur.HeadersJSON = req.HeadersJSON
		}
		if req.Envelope != nil {
			cur.Envelope = *req.Envelope
		}
		if req.BodyTemplate != "" {
			cur.BodyTemplate = req.BodyTemplate
		}
		if s := strings.TrimSpace(req.SignMode); s != "" {
			cur.SignMode = s
		}
		if s := strings.TrimSpace(req.Adapter); s != "" {
			cur.Adapter = s
		}
		if req.TimeoutMs != nil {
			cur.TimeoutMs = *req.TimeoutMs
		}
		if req.Retry != nil {
			cur.Retry = *req.Retry
		}
		if s := strings.TrimSpace(req.OnFail); s != "" {
			cur.OnFail = s
		}
		if req.VarMapJSON != nil {
			cur.VarMapJSON = req.VarMapJSON
		}
		if req.Enabled != nil {
			cur.Enabled = *req.Enabled
		}
		if msg := validateEndpoint(cur); msg != "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": msg})
			return
		}
		setSecret := strings.TrimSpace(req.SignSecret) != ""
		var enc []byte
		if setSecret {
			var okEnc bool
			enc, okEnc = encryptEndpointSecret(c, master, req.SignSecret)
			if !okEnc {
				return
			}
		}
		if err := repo.Update(c.Request.Context(), cur, enc, setSecret); err != nil {
			writeVarEndpointErr(c, err)
			return
		}
		if setSecret {
			cur.HasSecret = true
		}
		c.JSON(http.StatusOK, cur)
	})

	// -------- 删除 --------
	g.DELETE("/endpoints/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseEndpointID(c)
		if !ok {
			return
		}
		if err := repo.Delete(c.Request.Context(), tenantID, id); err != nil {
			writeVarEndpointErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"deleted": id})
	})

	// -------- 测试调用（发真实信封，看对端返回；不产生真实呼叫） --------
	fetcher := varfetch.New(repo, varfetch.WithSecretResolver(func(enc []byte) (string, error) {
		return decryptAPIKey(master, enc)
	}))
	g.POST("/endpoints/:id/test", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseEndpointID(c)
		if !ok {
			return
		}
		ep, err := repo.Get(c.Request.Context(), tenantID, id)
		if err != nil {
			writeVarEndpointErr(c, err)
			return
		}
		var req varEndpointTestReq
		_ = c.ShouldBindJSON(&req) // 允许空 body：全部用默认值
		callID := strings.TrimSpace(req.CallID)
		if callID == "" {
			callID = "test-" + strconv.FormatInt(time.Now().Unix(), 10)
		}
		fetchKey := strings.TrimSpace(req.FetchKey)
		if fetchKey == "" {
			fetchKey = ep.FetchKey
		}
		nodeKey := strings.TrimSpace(req.NodeKey)
		if nodeKey == "" {
			nodeKey = "test_node"
		}
		res := fetcher.Fetch(c.Request.Context(), varfetch.Req{
			TenantID: tenantID, CallID: callID,
			Caller: strings.TrimSpace(req.Caller), Callee: strings.TrimSpace(req.Callee),
			NodeKey: nodeKey, Round: 1, Vars: req.Vars,
			Binds: []varfetch.Bind{{Key: fetchKey, EndpointID: id, WaitMs: 0}},
		})
		c.JSON(http.StatusOK, gin.H{
			"ok":            !res.Failed,
			"failed":        res.Failed,
			"on_fail":       res.OnFail,
			"elapsed_ms":    res.Elapsed.Milliseconds(),
			"vars":          res.Vars,
			"speak":         res.Speak,
			"action_hint":   res.ActionHint,
			"fallback_text": res.FallbackText,
			"request": gin.H{
				"call_id": callID, "caller": req.Caller, "callee": req.Callee,
				"node_key": nodeKey, "fetch_key": fetchKey,
			},
		})
	})
}

// validateEndpoint 业务校验，返回空串表示通过
func validateEndpoint(ep *pg.BizAPIEndpoint) string {
	if ep.Name == "" || ep.FetchKey == "" || ep.URL == "" {
		return "name / fetch_key / url 必填"
	}
	if !validOnFail[ep.OnFail] {
		return "on_fail 只允许 use_default | fallback_text | hangup | transfer"
	}
	if !validSignMode[ep.SignMode] {
		return "sign_mode 只允许 hmac_sha256 | none"
	}
	if !validAdapter[ep.Adapter] {
		return "adapter 只允许 direct | middleware"
	}
	if ep.TimeoutMs < 200 {
		ep.TimeoutMs = 200 // 低于 200ms 没有意义，直接抬到下限
	}
	if ep.TimeoutMs > 5000 {
		return "timeout_ms 上限 5000（客户在等，别设更长）"
	}
	if ep.Retry < 0 {
		ep.Retry = 0
	}
	if ep.Retry > 2 {
		return "retry 上限 2"
	}
	if !ep.Envelope && strings.TrimSpace(ep.BodyTemplate) == "" {
		return "envelope=false 时必须填 body_template"
	}
	return ""
}

// encryptEndpointSecret 加密签名密钥（明文只在此处出现，不落日志、不回显）
func encryptEndpointSecret(c *gin.Context, master []byte, plain string) ([]byte, bool) {
	plain = strings.TrimSpace(plain)
	if plain == "" {
		return nil, true
	}
	if len(master) == 0 {
		c.JSON(http.StatusServiceUnavailable, gin.H{"error": "llm_master_key_missing",
			"detail": "未配置 " + llmMasterKeyEnv + "，无法加密存储签名密钥"})
		return nil, false
	}
	enc, err := encryptAPIKey(master, plain)
	if err != nil {
		c.JSON(http.StatusInternalServerError, gin.H{"error": "encrypt: " + err.Error()})
		return nil, false
	}
	return enc, true
}

// parseEndpointID 解析路径参数 :id（crud.go 已有通用 parseID，这里单独命名避免重名）
func parseEndpointID(c *gin.Context) (int64, bool) {
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	if err != nil || id <= 0 {
		c.JSON(http.StatusBadRequest, gin.H{"error": "invalid id"})
		return 0, false
	}
	return id, true
}

func writeVarEndpointErr(c *gin.Context, err error) {
	if errors.Is(err, pg.ErrVarEndpointNotFound) {
		c.JSON(http.StatusNotFound, gin.H{"error": "endpoint not found"})
		return
	}
	// 唯一索引冲突给可读提示
	msg := err.Error()
	if strings.Contains(msg, "uq_biz_api_endpoints_key") {
		c.JSON(http.StatusBadRequest, gin.H{"error": "fetch_key 在本租户内已存在"})
		return
	}
	c.JSON(http.StatusInternalServerError, gin.H{"error": msg})
}
