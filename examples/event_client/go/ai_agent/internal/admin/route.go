// Package admin — 呼入路由 API（M3）
//
// 呼入路由 = 「拨号正则 → 话术模板 → AI Backend」，保存时自动同步为 NSBC dialplan rule：
//
//	match_expr: <路由正则>
//	target:     local:ai:<backend_name>
//	app_chain:  [{"app":"ai","data":"backend=<backend_name>"}]
//
// NSBC 侧通过 /ext/v1/dialplan-rules 完成（ext_key 鉴权，无需 Web UI JWT）。
// 所需环境变量：NSBC_BASE（如 http://127.0.0.1:8080）、NSBC_EXT_KEY（ext API Key）。
package admin

import (
	"context"
	"errors"
	"net/http"
	"os"
	"regexp"
	"strconv"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/nsbc"
	"event_client/ai_agent/internal/pg"
)

// backendNameRe 限制 backend 名，防止注入 app_chain JSON
var backendNameRe = regexp.MustCompile(`^[A-Za-z0-9_-]{1,64}$`)

// NewRouteRoutes 注册呼入路由专用路由
func NewRouteRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool) {
	repo := pg.NewRouteRepo(pool)
	flowRepo := pg.NewFlowRepo(pool)

	g := protected.Group("/admin/v1/tenants/:tenant_id/route")
	g.Use(TenantMiddleware())
	g.Use(func(c *gin.Context) {
		if c.Request.Method == http.MethodGet || c.Request.Method == http.MethodHead {
			c.Next()
			return
		}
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
	})

	// -------- 列表 --------
	g.GET("/rules", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		items, err := repo.List(c.Request.Context(), tenantID)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": items, "total": len(items)})
	})

	// -------- 新建（落库 + 同步） --------
	g.POST("/rules", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		var rule pg.RouteRule
		if err := c.ShouldBindJSON(&rule); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		rule.RouteID = 0
		rule.TenantID = tenantID
		rule.NsbcRuleID = nil
		rule.SyncStatus = "pending"
		// backend 留空 → 用场景 id（backend 名与场景一一对应，拨号规则里直接可读）
		rule.BackendName = resolveBackendName(c.Request.Context(), flowRepo, tenantID, &rule)

		if errs := validateRouteRule(&rule); len(errs) > 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "validation failed", "details": errs})
			return
		}
		// 模板必须存在且属于本租户
		if _, err := flowRepo.LoadTree(c.Request.Context(), tenantID, rule.TemplateID); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "话术模板不存在或不属于本租户"})
			return
		}
		id, err := repo.Create(c.Request.Context(), &rule)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		rule.RouteID = id

		status, msg := syncRoute(c.Request.Context(), repo, &rule)
		saved, gerr := repo.Get(c.Request.Context(), tenantID, id)
		if gerr != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": gerr.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"rule": saved, "sync_status": status, "sync_error": msg})
	})

	// -------- 更新（落库 + 重新同步） --------
	g.PUT("/rules/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		old, err := repo.Get(c.Request.Context(), tenantID, id)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		var rule pg.RouteRule
		if err := c.ShouldBindJSON(&rule); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		rule.RouteID = id
		rule.TenantID = tenantID
		rule.NsbcRuleID = old.NsbcRuleID // 保留关联
		if rule.ProfileName == "" {
			rule.ProfileName = old.ProfileName // 老前端不传该字段时不把 external 改回 internal
		}
		rule.BackendName = resolveBackendName(c.Request.Context(), flowRepo, tenantID, &rule)
		if errs := validateRouteRule(&rule); len(errs) > 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "validation failed", "details": errs})
			return
		}
		if _, err := flowRepo.LoadTree(c.Request.Context(), tenantID, rule.TemplateID); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "话术模板不存在或不属于本租户"})
			return
		}
		if err := repo.Update(c.Request.Context(), &rule); err != nil {
			writeFlowErr(c, err)
			return
		}
		status, msg := syncRoute(c.Request.Context(), repo, &rule)
		saved, gerr := repo.Get(c.Request.Context(), tenantID, id)
		if gerr != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": gerr.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"rule": saved, "sync_status": status, "sync_error": msg})
	})

	// -------- 删除（先删 NSBC，再删本地） --------
	g.DELETE("/rules/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		rule, err := repo.Get(c.Request.Context(), tenantID, id)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		if rule.NsbcRuleID != nil && *rule.NsbcRuleID > 0 {
			client, cerr := newNsbcClient()
			if cerr != nil {
				c.JSON(http.StatusBadGateway, gin.H{"error": "无法连接 NSBC 删除规则: " + cerr.Error()})
				return
			}
			if derr := client.Delete(c.Request.Context(), *rule.NsbcRuleID); derr != nil {
				// 404 视为 NSBC 侧已不存在，允许继续删本地
				if !strings.Contains(derr.Error(), "HTTP 404") {
					_ = repo.SetSync(c.Request.Context(), rule.RouteID, nil, "pending_delete", derr.Error())
					c.JSON(http.StatusBadGateway, gin.H{"error": "删除 NSBC 规则失败: " + derr.Error()})
					return
				}
			}
		}
		if err := repo.Delete(c.Request.Context(), tenantID, id); err != nil {
			writeFlowErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"status": "deleted", "route_id": id})
	})

	// -------- 手动重同步 --------
	g.POST("/rules/:id/resync", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		rule, err := repo.Get(c.Request.Context(), tenantID, id)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		status, msg := syncRoute(c.Request.Context(), repo, rule)
		saved, gerr := repo.Get(c.Request.Context(), tenantID, id)
		if gerr != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": gerr.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"rule": saved, "sync_status": status, "sync_error": msg})
	})

	// -------- 正则测试 --------
	g.POST("/test", func(c *gin.Context) {
		var req struct {
			Pattern string `json:"pattern"`
			Input   string `json:"input"`
		}
		if err := c.ShouldBindJSON(&req); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json"})
			return
		}
		re, err := regexp.Compile(req.Pattern)
		if err != nil {
			c.JSON(http.StatusOK, gin.H{"valid": false, "matched": false, "error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"valid": true, "matched": re.MatchString(req.Input)})
	})
}

// =============================================================================
// 校验与同步
// =============================================================================

// resolveBackendName 补齐 backend 名（dialplan target=local:ai:<backend> 的后缀）。
//
//	非空 → 原样使用（允许一个场景配多个别名路由）
//	空   → 场景 id（scenarios.flow_template_id 关联到本模板）
//	再空 → rt_<templateID>（模板还没绑场景时的稳定兜底）
func resolveBackendName(ctx context.Context, flowRepo *pg.FlowRepo, tenantID string, rule *pg.RouteRule) string {
	if rule.BackendName != "" {
		return rule.BackendName
	}
	if sc, err := flowRepo.ScenarioByFlowTemplate(ctx, tenantID, rule.TemplateID); err == nil && sc != nil && sc.ScenarioID != "" {
		return sc.ScenarioID
	}
	return "rt_" + strconv.FormatInt(rule.TemplateID, 10)
}

// validateRouteRule 校验并补齐默认值
func validateRouteRule(rule *pg.RouteRule) []string {
	var errs []string
	if rule.MatchRe == "" {
		errs = append(errs, "路由正则不能为空")
	} else if _, err := regexp.Compile(rule.MatchRe); err != nil {
		errs = append(errs, "路由正则非法: "+err.Error())
	}
	if rule.BackendName == "" {
		errs = append(errs, "backend 名为空（模板未绑定场景，请手工指定）")
	} else if !backendNameRe.MatchString(rule.BackendName) {
		errs = append(errs, "backend 名只能包含字母/数字/下划线/短横线（≤64）")
	}
	if rule.Priority < 0 || rule.Priority > 999 {
		errs = append(errs, "优先级需在 0-999 之间")
	}
	// profile 决定 dialplan 分区：internal(5060) / external(5080)
	switch rule.ProfileName {
	case "":
		rule.ProfileName = "internal"
	case "internal", "external":
	default:
		errs = append(errs, "profile 只能是 internal(5060) 或 external(5080)")
	}
	if rule.TemplateID <= 0 {
		errs = append(errs, "必须选择话术模板")
	}
	if rule.NsbcTenantID <= 0 {
		rule.NsbcTenantID = 1
	}
	if rule.RouteName == "" {
		rule.RouteName = "ai_route"
	}
	return errs
}

// syncRoute 把 route_rules 同步为 NSBC dialplan rule，返回 (status, errMsg)
func syncRoute(ctx context.Context, repo *pg.RouteRepo, rule *pg.RouteRule) (string, string) {
	client, err := newNsbcClient()
	if err != nil {
		_ = repo.SetSync(ctx, rule.RouteID, nil, "failed", err.Error())
		return "failed", err.Error()
	}
	desc := &nsbc.Rule{
		TenantID:    rule.NsbcTenantID,
		ProfileName: rule.ProfileName,
		// dialplan 规则名唯一：route_id 后缀避免同号码段的多条路由撞名（NSBC 返回 409）
		Name:        routeDisplayName(rule) + "#" + strconv.FormatInt(rule.RouteID, 10),
		MatchExpr:   rule.MatchRe,
		// target 不再携带场景名：号码→场景由 agent 按 (profile, 被叫号) 匹配，
		// dialplan 里只保留「这个号码进 AI」这一个判断，改场景不用动 NSBC 配置。
		Target:      "local:ai",
		Prio:        rule.Priority,
		AppChain:    `[{"app":"ai","data":""}]`,
		Enabled:     rule.Enabled,
		Description: "managed_by=ai_agent route_id=" + strconv.FormatInt(rule.RouteID, 10),
	}

	// 已有 NSBC 规则 → 先更新
	if rule.NsbcRuleID != nil && *rule.NsbcRuleID > 0 {
		oldID := *rule.NsbcRuleID
		if uerr := client.Update(ctx, oldID, desc); uerr == nil {
			_ = repo.SetSync(ctx, rule.RouteID, &oldID, "synced", "")
			return "synced", ""
		}
		// 更新失败：若 NSBC 侧规则已不存在则重建
		if _, gerr := client.Get(ctx, oldID); gerr == nil {
			msg := "更新 NSBC 规则失败（规则仍存在，请检查参数）"
			_ = repo.SetSync(ctx, rule.RouteID, nil, "failed", msg)
			return "failed", msg
		}
	}

	// 新建 NSBC 规则
	row, cerr := client.Create(ctx, desc)
	if cerr != nil {
		msg := cerr.Error()
		_ = repo.SetSync(ctx, rule.RouteID, nil, "failed", msg)
		return "failed", msg
	}
	newID := row.ID
	_ = repo.SetSync(ctx, rule.RouteID, &newID, "synced", "")
	return "synced", ""
}

// nsbcAccess — 由 cmd/agent 启动时注入的 NSBC 访问配置。
//
// 为什么需要它：目录同步 / 线路组自动同步走 newNsbcClient()，历史上只认环境变量
// NSBC_BASE / NSBC_EXT_KEY；而 config.ini 的 [nsbc] api_base/api_token 只映射成了
// 命令行 flag。结果出现「显式调中继能用、目录同步报未配置」的割裂。
// 现在 env 仍优先（便于容器覆盖），env 缺失时回落到这里。
var nsbcAccess struct {
	base     string
	token    string
	tenantID int64
}

// SetNSBCAccess 注入 NSBC 访问配置（来自 config.ini [nsbc]）
func SetNSBCAccess(base, token string, tenantID int64) {
	nsbcAccess.base = strings.TrimSpace(base)
	nsbcAccess.token = strings.TrimSpace(token)
	nsbcAccess.tenantID = tenantID
}

// newNsbcClient 构造 NSBC 客户端：优先用 config.ini 注入的配置，
// 完全没配时才回落到环境变量（兼容老部署），两者都没有才报错。
func newNsbcClient() (*nsbc.Client, error) {
	base, key := nsbcAccess.base, nsbcAccess.token
	if base == "" {
		base = os.Getenv("NSBC_BASE")
	}
	if key == "" {
		key = os.Getenv("NSBC_EXT_KEY")
	}
	if base == "" || key == "" {
		return nil, errors.New("未配置 NSBC 接入参数，请在 config.ini 填 [nsbc] api_base / api_token")
	}
	return nsbc.NewClient(base, key), nil
}

// routeDisplayName 生成 NSBC 规则名
func routeDisplayName(rule *pg.RouteRule) string {
	if rule.DetailName != "" {
		return rule.DetailName
	}
	if rule.RouteName != "" {
		return rule.RouteName
	}
	return rule.MatchRe
}
