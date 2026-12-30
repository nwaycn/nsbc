// Package admin — PostgreSQL CRUD 路由自动注册器。
//
// 设计思路:
//   51 张表都走统一的 RESTful 模式，差异只有: 表名 | PK 类型 | tenant 过滤列 | 对应 Go struct
//   registerDBRoutes[T] 用 Go 泛型一次生成 6 个端点，零重复代码
//
// 路由树:
//
//	租户级 (AuthMiddleware + TenantMiddleware):
//	  /admin/v1/tenants/:tenant_id/db/:table_name
//	    GET           — list (分页, ?page=1&page_size=20&order_by=created_at+DESC)
//	    GET    /:id   — get  (PK 查单条)
//	    POST          — create
//	    PUT    /:id   — update (全量字段覆盖)
//	    PATCH  /:id   — patch  (只更新指定字段, 白名单校验)
//	    DELETE /:id   — delete
//
//	全局表 (AuthMiddleware only, 不分租户):
//	  /admin/v1/db/:table_name
//	    (同上 6 个端点)
package admin

import (
	"errors"
	"net/http"
	"reflect"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
)

// =============================================================================
// 泛型路由注册 — 一次调用生成 6 个端点
// =============================================================================

// registerDBRoutes 为一张表注册完整 RESTful CRUD 路由
//
// group: 已经挂好中间件的 Gin IRoutes (租户级带 TenantMiddleware, 全局表只带 AuthMiddleware)
// tablePath: URL 里的表名 (比如 "tenants" / "skills")
// meta: 表的 CRUD 元数据
// idParam: URL 里 PK 路由参数名 ( ":id" 或 ":tenant_id" 等)
//
// T 是 models.go 里定义的 Go struct 类型 (pgx RowToStructByName 会自动用 json tag 匹配列名)
func registerDBRoutes[T any](group *gin.RouterGroup, pool *pgxpool.Pool, meta pg.TableMeta, tablePath, idParam string) {
	repo := pg.NewRepo[T](pool, meta)

	// idParam 传入 ":id"（Gin 路由模板格式）, c.Param 要去掉冒号变成 "id"
	cParam := strings.TrimPrefix(idParam, ":")

	g := group.Group("/" + tablePath)

	// GET — List (分页)
	g.GET("", func(c *gin.Context) {
		var page, pageSize int
		var err error
		if v := c.Query("page"); v != "" {
			page, err = strconv.Atoi(v)
			if err != nil {
				c.JSON(400, gin.H{"error": "invalid page"})
				return
			}
		}
		if v := c.Query("page_size"); v != "" {
			pageSize, err = strconv.Atoi(v)
			if err != nil {
				c.JSON(400, gin.H{"error": "invalid page_size"})
				return
			}
		}
		opts := pg.ListOptions{
			Page:     page,
			PageSize: pageSize,
			OrderBy:  c.Query("order_by"),
		}
		if meta.TenantColumn != "" {
			opts.TenantID = c.Param("tenant_id")
		}
		// 通用等值过滤：除分页/排序外的 query 参数，且列名必须在 SelectCols 白名单内。
		// 例：/db/knowledge-bases?scenario_id=scene-xxx → 只返回该场景的库，total 同步过滤。
		allowed := make(map[string]bool, len(meta.SelectCols))
		for _, col := range meta.SelectCols {
			allowed[col] = true
		}
		for k, vs := range c.Request.URL.Query() {
			switch k {
			case "page", "page_size", "order_by", "filter":
				continue
			}
			if !allowed[k] || len(vs) == 0 {
				continue
			}
			if opts.Where == nil {
				opts.Where = map[string]any{}
			}
			opts.Where[k] = vs[0]
		}
		pageResult, err := repo.List(c.Request.Context(), opts)
		if err != nil {
			c.JSON(500, gin.H{"error": err.Error()})
			return
		}
		c.JSON(200, pageResult)
	})

	// GET /:id — Get
	g.GET("/"+idParam, func(c *gin.Context) {
		id := parseID(c, meta.IDKind, cParam)
		if c.IsAborted() {
			return
		}
		var tenantArg []string
		if meta.TenantColumn != "" {
			tenantArg = []string{c.Param("tenant_id")}
		}
		item, err := repo.Get(c.Request.Context(), id, tenantArg...)
		if err != nil {
			if errors.Is(err, pg.ErrNotFound) {
				c.JSON(404, gin.H{"error": "not found"})
				return
			}
			c.JSON(500, gin.H{"error": err.Error()})
			return
		}
		c.JSON(200, item)
	})

	// POST — Create
	g.POST("", func(c *gin.Context) {
		var entity T
		if err := c.ShouldBindJSON(&entity); err != nil {
			c.JSON(400, gin.H{"error": err.Error()})
			return
		}
		// 从 URL 注入 tenant_id (租户级表)
		if meta.TenantColumn != "" {
			injectTenantID(&entity, c.Param("tenant_id"))
		}
		pk, err := repo.Create(c.Request.Context(), entity)
		if err != nil {
			c.JSON(400, gin.H{"error": err.Error()})
			return
		}
		c.JSON(201, gin.H{"created_id": pk})
	})

	// PUT /:id — Update (全量)
	g.PUT("/"+idParam, func(c *gin.Context) {
		var entity T
		if err := c.ShouldBindJSON(&entity); err != nil {
			c.JSON(400, gin.H{"error": err.Error()})
			return
		}
		if meta.TenantColumn != "" {
			injectTenantID(&entity, c.Param("tenant_id"))
		}
		id := parseID(c, meta.IDKind, cParam)
		if c.IsAborted() {
			return
		}
		var tenantArg []string
		if meta.TenantColumn != "" {
			tenantArg = []string{c.Param("tenant_id")}
		}
		if err := repo.Update(c.Request.Context(), id, entity, tenantArg...); err != nil {
			if errors.Is(err, pg.ErrNotFound) {
				c.JSON(404, gin.H{"error": "not found"})
				return
			}
			c.JSON(500, gin.H{"error": err.Error()})
			return
		}
		c.JSON(200, gin.H{"status": "updated"})
	})

	// PATCH /:id — Patch (部分)
	g.PATCH("/"+idParam, func(c *gin.Context) {
		var patches map[string]any
		if err := c.ShouldBindJSON(&patches); err != nil {
			c.JSON(400, gin.H{"error": err.Error()})
			return
		}
		// tenant_id 不允许 PATCH (从 URL 锁定) — 仅租户级表
		if meta.TenantColumn != "" {
			patches["tenant_id"] = c.Param("tenant_id")
		}
		id := parseID(c, meta.IDKind, cParam)
		if c.IsAborted() {
			return
		}
		var tenantArg []string
		if meta.TenantColumn != "" {
			tenantArg = []string{c.Param("tenant_id")}
		}
		if err := repo.Patch(c.Request.Context(), id, patches, tenantArg...); err != nil {
			if errors.Is(err, pg.ErrNotFound) {
				c.JSON(404, gin.H{"error": "not found"})
				return
			}
			c.JSON(400, gin.H{"error": err.Error()})
			return
		}
		c.JSON(200, gin.H{"status": "patched"})
	})

	// DELETE /:id — Delete
	g.DELETE("/"+idParam, func(c *gin.Context) {
		id := parseID(c, meta.IDKind, cParam)
		if c.IsAborted() {
			return
		}
		var tenantArg []string
		if meta.TenantColumn != "" {
			tenantArg = []string{c.Param("tenant_id")}
		}
		if err := repo.Delete(c.Request.Context(), id, tenantArg...); err != nil {
			if errors.Is(err, pg.ErrNotFound) {
				c.JSON(404, gin.H{"error": "not found"})
				return
			}
			c.JSON(500, gin.H{"error": err.Error()})
			return
		}
		c.JSON(200, gin.H{"status": "deleted"})
	})
}

// =============================================================================
// Helpers
// =============================================================================

// injectTenantID 反射设置 entity 的 tenant_id 字段 (json tag = "tenant_id")
// 租户级表的 POST/PUT handler 用这个从 URL 注入 tenant_id, 避免调用方在 body 里显式传
func injectTenantID(entity any, tenantID string) {
	v := reflect.ValueOf(entity)
	if v.Kind() != reflect.Ptr {
		return
	}
	v = v.Elem()
	t := v.Type()
	for i := 0; i < t.NumField(); i++ {
		sf := t.Field(i)
		tag := sf.Tag.Get("json")
		if tag == "tenant_id" || tag == "tenant_id,omitempty" {
			f := v.Field(i)
			if f.CanSet() && f.Kind() == reflect.String {
				f.SetString(tenantID)
			}
			return
		}
	}
}

// parseID 根据主键类型解析 URL 参数
func parseID(c *gin.Context, kind pg.IDKind, paramName string) any {
	raw := c.Param(paramName)
	switch kind {
	case pg.IDKindInt64:
		id, err := strconv.ParseInt(raw, 10, 64)
		if err != nil {
			c.AbortWithStatusJSON(http.StatusBadRequest, gin.H{"error": "invalid id"})
			return nil
		}
		return id
	default: // IDKindString
		return raw
	}
}

// =============================================================================
// NewDBRoutes — 注册所有 51 张表的 CRUD 路由
//
// 调用方需要确保: protected 组已经挂好 AuthMiddleware + TenantMiddleware (对租户级路由)
// =============================================================================

func NewDBRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool) {
	allMetas := pg.AllTableMetas()

	// 租户级路由组 (protected 上已经有 AuthMiddleware, 再加 TenantMiddleware + 写操作 RBAC)
	tenantGroup := protected.Group("/admin/v1/tenants/:tenant_id/db")
	tenantGroup.Use(TenantMiddleware())
	tenantGroup.Use(func(c *gin.Context) {
		if c.Request.Method != http.MethodGet && c.Request.Method != http.MethodHead {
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
		}
		c.Next()
	})

	// 全局路由组：安全修复 — 必须 super_admin 才能访问 admin_users/roles/tenants 等全局表
	globalGroup := protected.Group("/admin/v1/db")
	globalGroup.Use(RoleMiddleware(nil, auth.RoleSuperAdmin))

	// ===== MODULE 1: 租户 & 用户 & RBAC =====
	// tenants 本身是全局表, 不做租户隔离
	registerDBRoutes[pg.Tenant](globalGroup, pool, allMetas["tenants"], "tenants", ":id")
	registerDBRoutes[pg.AdminUserDB](globalGroup, pool, allMetas["admin_users"], "admin-users", ":id")
	registerDBRoutes[pg.Role](globalGroup, pool, allMetas["roles"], "roles", ":id")
	registerDBRoutes[pg.UserSessionDB](globalGroup, pool, allMetas["user_sessions"], "user-sessions", ":id")
	registerDBRoutes[pg.APIKey](tenantGroup, pool, allMetas["api_keys"], "api-keys", ":id")

	// ===== MODULE 2: 话术/技能/RAG =====
	registerDBRoutes[pg.Skill](tenantGroup, pool, allMetas["skills"], "skills", ":id")
	registerDBRoutes[pg.SkillVersion](globalGroup, pool, allMetas["skill_versions"], "skill-versions", ":id")
	registerDBRoutes[pg.Scenario](tenantGroup, pool, allMetas["scenarios"], "scenarios", ":id")
	// 业务类型字典（业务大类 / 业务细分）：场景表单下拉的取值来源
	registerDBRoutes[pg.BizType](tenantGroup, pool, allMetas["biz_types"], "biz-types", ":id")
	registerDBRoutes[pg.ScenarioVersion](globalGroup, pool, allMetas["scenario_versions"], "scenario-versions", ":id")
	registerDBRoutes[pg.PhraseLibrary](tenantGroup, pool, allMetas["phrase_libraries"], "phrase-libraries", ":id")
	registerDBRoutes[pg.KnowledgeBase](tenantGroup, pool, allMetas["knowledge_bases"], "knowledge-bases", ":id")
	registerDBRoutes[pg.KnowledgeDocument](globalGroup, pool, allMetas["knowledge_documents"], "knowledge-documents", ":id")
	registerDBRoutes[pg.KnowledgeChunk](globalGroup, pool, allMetas["knowledge_chunks"], "knowledge-chunks", ":id")
	registerDBRoutes[pg.KnowledgeQuestion](globalGroup, pool, allMetas["knowledge_questions"], "knowledge-questions", ":id")

	// ===== MODULE 3: 线路/SIP/号码 =====
	registerDBRoutes[pg.Trunk](tenantGroup, pool, allMetas["trunks"], "trunks", ":id")
	registerDBRoutes[pg.TrunkStat](globalGroup, pool, allMetas["trunk_stats"], "trunk-stats", ":id")
	registerDBRoutes[pg.LineGroup](tenantGroup, pool, allMetas["line_groups"], "line-groups", ":id")
	registerDBRoutes[pg.CarrierRoute](tenantGroup, pool, allMetas["carrier_routes"], "carrier-routes", ":id")
	registerDBRoutes[pg.PhoneNumber](tenantGroup, pool, allMetas["phone_numbers"], "phone-numbers", ":id")
	registerDBRoutes[pg.SIPCredential](tenantGroup, pool, allMetas["sip_credentials"], "sip-credentials", ":id")

	// ===== MODULE 4: 会话/对话 =====
	registerDBRoutes[pg.AgentSession](tenantGroup, pool, allMetas["agent_sessions"], "agent-sessions", ":id")
	registerDBRoutes[pg.AgentSessionEvent](tenantGroup, pool, allMetas["agent_session_events"], "agent-session-events", ":id")
	registerDBRoutes[pg.CallLog](tenantGroup, pool, allMetas["call_logs"], "call-logs", ":id")
	registerDBRoutes[pg.ASRSegment](globalGroup, pool, allMetas["asr_segments"], "asr-segments", ":id")
	registerDBRoutes[pg.LLMMessage](globalGroup, pool, allMetas["llm_messages"], "llm-messages", ":id")
	registerDBRoutes[pg.IntentResult](tenantGroup, pool, allMetas["intent_results"], "intent-results", ":id")

	// ===== MODULE 5: 外呼任务/调度 =====
	registerDBRoutes[pg.Campaign](tenantGroup, pool, allMetas["campaigns"], "campaigns", ":id")
	registerDBRoutes[pg.CampaignSchedule](globalGroup, pool, allMetas["campaign_schedules"], "campaign-schedules", ":id")
	registerDBRoutes[pg.CallRule](tenantGroup, pool, allMetas["call_rules"], "call-rules", ":id")
	registerDBRoutes[pg.NumberRecordDB](globalGroup, pool, allMetas["number_records"], "number-records", ":id")
	registerDBRoutes[pg.ImportTask](tenantGroup, pool, allMetas["import_tasks"], "import-tasks", ":id")

	// ===== MODULE 6: 质量/Badcase =====
	registerDBRoutes[pg.BoundaryEvent](tenantGroup, pool, allMetas["boundary_events"], "boundary-events", ":id")
	registerDBRoutes[pg.Badcase](tenantGroup, pool, allMetas["badcases"], "badcases", ":id")
	registerDBRoutes[pg.BadcaseComment](globalGroup, pool, allMetas["badcase_comments"], "badcase-comments", ":id")

	// ===== MODULE 7: 客户/线索 =====
	registerDBRoutes[pg.Contact](tenantGroup, pool, allMetas["contacts"], "contacts", ":id")
	registerDBRoutes[pg.ContactGroup](tenantGroup, pool, allMetas["contact_groups"], "contact-groups", ":id")
	registerDBRoutes[pg.LeadRecord](tenantGroup, pool, allMetas["lead_records"], "lead-records", ":id")

	// ===== MODULE 8: Provider/模型 =====
	registerDBRoutes[pg.LLMModel](tenantGroup, pool, allMetas["llm_models"], "llm-models", ":id")
	registerDBRoutes[pg.ASRModel](tenantGroup, pool, allMetas["asr_models"], "asr-models", ":id")
	registerDBRoutes[pg.TTSModel](tenantGroup, pool, allMetas["tts_models"], "tts-models", ":id")
	registerDBRoutes[pg.ProviderCredential](tenantGroup, pool, allMetas["provider_credentials"], "provider-credentials", ":id")

	// ===== MODULE 9: 报表/计费/限流 =====
	registerDBRoutes[pg.HourlyStat](tenantGroup, pool, allMetas["hourly_stats"], "hourly-stats", ":id")
	registerDBRoutes[pg.DailyStat](tenantGroup, pool, allMetas["daily_stats"], "daily-stats", ":id")
	registerDBRoutes[pg.FunnelStat](tenantGroup, pool, allMetas["funnel_stats"], "funnel-stats", ":id")
	registerDBRoutes[pg.BillingRecord](tenantGroup, pool, allMetas["billing_records"], "billing-records", ":id")
	registerDBRoutes[pg.RateLimit](tenantGroup, pool, allMetas["rate_limits"], "rate-limits", ":id")

	// ===== MODULE 10: 系统/合规/Webhook/审计 =====
	registerDBRoutes[pg.DNCRecord](tenantGroup, pool, allMetas["dnc_records"], "dnc-records", ":id")
	registerDBRoutes[pg.AuditLog](tenantGroup, pool, allMetas["audit_logs"], "audit-logs", ":id")
	registerDBRoutes[pg.Webhook](tenantGroup, pool, allMetas["webhooks"], "webhooks", ":id")
	registerDBRoutes[pg.FeatureFlag](globalGroup, pool, allMetas["feature_flags"], "feature-flags", ":id")
	registerDBRoutes[pg.Config](globalGroup, pool, allMetas["configs"], "configs", ":id")

	// ===== MODULE 11: 话术编排（M1）=====
	// 模板走租户组（含 tenant_id）；子表（节点/内容/key）无 tenant_id 列，
	// 通过 template_id 关联，走全局组仅 super_admin 兜底管理，
	// 租户级操作走专用 API（admin/flow.go: NewFlowRoutes）。
	registerDBRoutes[pg.FlowTemplate](tenantGroup, pool, allMetas["flow_templates"], "flow-templates", ":id")
	registerDBRoutes[pg.FlowNode](globalGroup, pool, allMetas["flow_nodes"], "flow-nodes", ":id")
	registerDBRoutes[pg.FlowNodeContent](globalGroup, pool, allMetas["flow_node_contents"], "flow-node-contents", ":id")
	registerDBRoutes[pg.FlowNodeKey](globalGroup, pool, allMetas["flow_node_keys"], "flow-node-keys", ":id")
	// 呼入路由：含 tenant_id，走租户组（专用同步 API 见 admin/route.go）
	registerDBRoutes[pg.RouteRule](tenantGroup, pool, allMetas["route_rules"], "route-rules-db", ":id")
	// 号码组：专用 API 见 admin/number.go（通用 CRUD 兜底）
	registerDBRoutes[pg.NumberGroup](tenantGroup, pool, allMetas["number_groups"], "number-groups-db", ":id")
}
