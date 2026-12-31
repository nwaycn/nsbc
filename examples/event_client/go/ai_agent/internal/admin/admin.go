// Package admin 实现 Admin API — Gin 路由注册 + AuthMiddleware + 完整 CRUD。
//
// 完整路由树:
//
//	公开:
//	  POST /admin/v1/auth/login
//	  GET  /health
//	  GET  /health/detailed
//
//	登录后 (AuthMiddleware):
//	  GET  /admin/v1/auth/me
//	  POST /admin/v1/auth/logout
//
//	租户级 (Auth + TenantMiddleware):
//	  GET    /admin/v1/tenants/:tid/scenarios           — list
//	  GET    /admin/v1/tenants/:tid/scenarios/:sid      — get
//	  PUT    /admin/v1/tenants/:tid/scenarios/:sid      — upsert (整体替换)
//	  DELETE /admin/v1/tenants/:tid/scenarios/:sid      — delete
//	  GET    /admin/v1/tenants/:tid/skills              — list (扁平化所有 scenario 下的 skills)
//	  GET    /admin/v1/tenants/:tid/skills/:skid        — get
//	  PUT    /admin/v1/tenants/:tid/safety              — upsert safety config
//	  GET    /admin/v1/tenants/:tid/line-groups         — list
//	  GET    /admin/v1/tenants/:tid/line-config         — full config (for edit page)
//	  GET    /admin/v1/tenants/:tid/campaigns           — list active
//	  POST   /admin/v1/tenants/:tid/campaigns/:cid/start
//	  POST   /admin/v1/tenants/:tid/campaigns/:cid/stop
//	  GET    /admin/v1/tenants/:tid/sessions            — active sessions status
package admin

import (
	"context"
	"embed"
	"fmt"
	"io/fs"
	"log/slog"
	"mime"
	"net/http"
	"os"
	"path"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/campaign"
	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/session"
	"event_client/ai_agent/internal/tenant"
)

//go:embed all:crud-ui
var crudUIFS embed.FS

// =============================================================================
// Dependencies (注入，避免循环依赖)
// =============================================================================

type Services struct {
	Auth          *auth.AuthService
	RoleChecker   *auth.RoleChecker
	TenantManager *tenant.TenantManager
	YamlStore     *tenant.YamlStore // CRUD 写回 YAML 文件（原子写 + viper 热更新）
	CampaignSched *campaign.CampaignScheduler
	// LineMgr — 线路组并发硬控 + route_group 映射（main.go 注入；nil 表示不限制）
	LineMgr     campaign.LineGroupAcquirer
	SessionMgr  *session.SessionManager
	HealthCheck func(ctx context.Context) map[string]any
	BadcaseRepo interface{} // *pg.BadcaseRepo (用 interface{} 避免循环 import; 断言时再取)
	// BadcaseAggregate — 聚合 top N 拦截类型。由 main.go 注入（pg.BadcaseRepo.AggregateByType 包装）。
	// 用函数签名避免 admin 依赖 pg 包（循环 import）。返回 []map 保证 JSON 直出。
	BadcaseAggregate func(ctx context.Context, tenantID string, since time.Duration) ([]map[string]any, error)
	LLMChat          func(ctx context.Context, systemPrompt, userText string) (string, error)
	PgPool           *pgxpool.Pool // 供 NewDBRoutes 注册 51 张表的 PG CRUD 路由
	// OnSkillChanged — 技能/场景绑定变更后的运行期热重载回调（文档 §3.3.5 F5）。
	// 单实例部署下直接调运行时内存重载；nil 表示未注入（保存照常成功，仅 TTL 兜底）。
	OnSkillChanged func(ctx context.Context, tenantID string)
	// RecordingDir — nsbcd 录音根目录（recording.path）。通话记录详情靠它定位 wav。
	// 空表示未配置：录音接口返回 404，通话记录页只展示文本。
	RecordingDir string
	// NSBC — 中继管理代理（nil 表示未配置 NSBC_BASE / NSBC_EXT_KEY）
	NSBC interface {
		ListTrunks(ctx context.Context, tenantID int64) ([]TrunkLite, error)
		CreateTrunk(ctx context.Context, t *TrunkLite) (*TrunkLite, error)
		UpdateTrunk(ctx context.Context, id int64, t *TrunkLite) (*TrunkLite, error)
		DeleteTrunk(ctx context.Context, id int64) error
		ReloadTrunks(ctx context.Context) error
	}
}

// TrunkLite — admin 层用的中继结构（避免直接 import nsbc 包）
// ID 用指针：POST 创建时不传 id（让 DB 自增）
type TrunkLite struct {
	ID          *int64 `json:"id,omitempty"`
	TenantID    int64  `json:"tenant_id"`
	Name        string `json:"name"`
	GatewayName string `json:"gateway_name"`
	ProfileName string `json:"profile_name"`
	Kind        string `json:"kind"`
	Host        string `json:"host"`
	Port        int64  `json:"port"`
	Weight      int64  `json:"weight"`
	Priority    int64  `json:"priority"`
	MaxChannels int64  `json:"max_channels"`
	Enabled     bool   `json:"enabled"`
}

// TrunkAdapter — 把 nsbc.Client 适配成 Services.NSBC interface
// 避免 admin 包直接 import nsbc（循环依赖）
type TrunkAdapter struct {
	ListFn   func(ctx context.Context, tenantID int64) ([]TrunkLite, error)
	CreateFn func(ctx context.Context, t *TrunkLite) (*TrunkLite, error)
	UpdateFn func(ctx context.Context, id int64, t *TrunkLite) (*TrunkLite, error)
	DeleteFn func(ctx context.Context, id int64) error
	ReloadFn func(ctx context.Context) error
}

func (a *TrunkAdapter) ListTrunks(ctx context.Context, tenantID int64) ([]TrunkLite, error) {
	return a.ListFn(ctx, tenantID)
}
func (a *TrunkAdapter) CreateTrunk(ctx context.Context, t *TrunkLite) (*TrunkLite, error) {
	return a.CreateFn(ctx, t)
}
func (a *TrunkAdapter) UpdateTrunk(ctx context.Context, id int64, t *TrunkLite) (*TrunkLite, error) {
	return a.UpdateFn(ctx, id, t)
}
func (a *TrunkAdapter) DeleteTrunk(ctx context.Context, id int64) error {
	return a.DeleteFn(ctx, id)
}
func (a *TrunkAdapter) ReloadTrunks(ctx context.Context) error {
	return a.ReloadFn(ctx)
}

// =============================================================================
// AuthMiddleware
// =============================================================================

func AuthMiddleware(svc *Services) gin.HandlerFunc {
	return func(c *gin.Context) {
		var raw string
		// 1) header Authorization: Bearer xxx (正常 fetch / ajax)
		header := c.GetHeader("Authorization")
		if strings.HasPrefix(header, "Bearer ") {
			raw = strings.TrimPrefix(header, "Bearer ")
		} else {
			// 2) query ?token=xxx (EventSource 不能带 header, 退到 query param)
			raw = c.Query("token")
		}
		if raw == "" {
			c.AbortWithStatusJSON(http.StatusUnauthorized, gin.H{"error": "missing_token"})
			return
		}
		claims, err := svc.Auth.ValidateToken(c.Request.Context(), raw)
		if err != nil {
			c.AbortWithStatusJSON(http.StatusUnauthorized, gin.H{"error": err.Error()})
			return
		}
		c.Set("claims", claims)
		c.Next()
	}
}

// RoleMiddleware — 检查角色
func RoleMiddleware(svc *Services, roles ...string) gin.HandlerFunc {
	return func(c *gin.Context) {
		claims := c.MustGet("claims").(*auth.AuthClaims)
		allowed := false
		for _, r := range roles {
			if claims.Role == r {
				allowed = true
				break
			}
		}
		if !allowed {
			c.AbortWithStatusJSON(http.StatusForbidden, gin.H{"error": "insufficient_role"})
			return
		}
		c.Next()
	}
}

// TenantMiddleware — 租户隔离（fail-closed）
func TenantMiddleware() gin.HandlerFunc {
	return func(c *gin.Context) {
		claims := c.MustGet("claims").(*auth.AuthClaims)
		urlTenant := c.Param("tenant_id")
		if err := auth.RequireTenantMatch(claims, urlTenant); err != nil {
			c.AbortWithStatusJSON(http.StatusForbidden, gin.H{"error": err.Error()})
			return
		}
		c.Next()
	}
}

// =============================================================================
// Router
// =============================================================================

func NewRouter(svc *Services) *gin.Engine {
	r := gin.New()
	r.Use(gin.Recovery())

	// --- 安全响应头 ---
	r.Use(func(c *gin.Context) {
		h := c.Header
		h("X-Frame-Options", "DENY")           // 防嵌套 iframe 点击劫持
		h("X-Content-Type-Options", "nosniff") // 防 MIME 嗅探
		h("Referrer-Policy", "no-referrer")
		h("X-XSS-Protection", "1; mode=block")
		// CSP：仅允许同源脚本/样式，杜绝内联脚本注入
		h("Content-Security-Policy", "default-src 'self'; img-src 'self' data:; style-src 'self' 'unsafe-inline'; script-src 'self'; connect-src 'self'; media-src 'self' blob:")
		c.Next()
	})

	// --- 公开：图形验证码 ---
	r.GET("/admin/v1/auth/captcha", func(c *gin.Context) {
		ip := clientIP(c)
		if !allowCaptchaRequest(ip) {
			c.JSON(429, gin.H{"error": "too_many_captcha_requests"})
			return
		}
		id, svg, _ := generateCaptcha()
		// 注意：Header 必须在 Data 之前设置，否则已 flush 无效
		c.Header("X-Captcha-Id", id)
		c.Data(200, "image/svg+xml; charset=utf-8", []byte(svg))
	})

	// --- 公开：登录（带验证码 + 失败限流）---
	r.POST("/admin/v1/auth/login", func(c *gin.Context) {
		var req auth.LoginRequest
		if err := c.ShouldBindJSON(&req); err != nil {
			c.JSON(400, gin.H{"error": "bad_request"})
			return
		}

		ip := clientIP(c)
		key := loginKey(ip, req.Username)

		// 1) 是否已被锁
		if locked, remain := isLocked(key); locked {
			c.JSON(429, gin.H{
				"error":       "account_locked",
				"remain_sec":  remain,
				"retry_after": remain,
			})
			return
		}

		// 2) 先校验验证码（一次性消费）
		if !verifyCaptcha(req.CaptchaID, req.Captcha) {
			recordFailure(key)
			c.JSON(400, gin.H{"error": "invalid_captcha"})
			return
		}

		// 3) 走正常登录（传 tenant_id 区分超管/租户账号）
		resp, err := svc.Auth.Login(c.Request.Context(), req.TenantID, req.Username, req.Password)
		if err != nil {
			// 4) 统一错误信息：不区分「用户不存在」vs「密码错」（防用户名枚举）
			if locked, remain := recordFailure(key); locked {
				c.JSON(429, gin.H{
					"error":       "account_locked",
					"remain_sec":  remain,
					"retry_after": remain,
				})
				return
			}
			c.JSON(401, gin.H{"error": "invalid_credentials"})
			return
		}

		// 5) 登录成功：清失败计数
		resetFailures(key)
		c.JSON(200, resp)
	})

	r.GET("/health", func(c *gin.Context) {
		c.JSON(200, gin.H{
			"status": "ok",
			"time":   time.Now().Format(time.RFC3339),
		})
	})
	if svc.HealthCheck != nil {
		r.GET("/health/detailed", func(c *gin.Context) {
			c.JSON(200, gin.H{"components": svc.HealthCheck(c.Request.Context())})
		})
	}

	// --- 需要登录 ---
	protected := r.Group("")
	protected.Use(AuthMiddleware(svc))
	{
		// ===== PostgreSQL CRUD — 51 张表自动注册 RESTful 路由 =====
		if svc.PgPool != nil {
			NewDBRoutes(protected, svc.PgPool)
			// 技能 / 场景绑定业务端点（事务 + 版本快照 + bind/unbind + 热重载）
			NewSkillRoutes(protected, svc.PgPool, svc)
			// 知识库业务端点（文档 / FAQ / 索引闭环 / 删除级联）
			NewKBRoutes(protected, svc.PgPool, svc)
			// 样例数据一键导入（P1 §H：空库开箱即用）
			NewSampleRoutes(protected, svc.PgPool, svc)
			// AI 生成：技能 system_prompt（G1）+ 文档抽 FAQ（G2）
			NewAIGenerateRoutes(protected, svc.PgPool, svc.Auth)
			// 话术模板专用 API（整棵树读写 / 发布 / 校验 / YAML 导入导出）
			NewFlowRoutes(protected, svc.PgPool)
			// AI 话术生成器：模型配置 + SSE 生成 + 落库（AI话术生成器设计.md）
			NewLLMRoutes(protected, svc.PgPool, svc.Auth)
			NewFlowGenerateRoutes(protected, svc.PgPool, svc.Auth)
			// 业务接口注册表：节点级取数的外部接口 CRUD（AI话术变量改造.md §4.2）
			NewVarEndpointRoutes(protected, svc.PgPool, svc.Auth)
			// 话术 AI 调整：基于现有话术节点按指令改写（不重新生成整棵）
			NewFlowAdjustRoutes(protected, svc.PgPool, svc.Auth)
			// 业务类型字典专用 API（编码/路径治理 + 引用反查 + 删除保护）
			NewBizTypeRoutes(protected, svc.PgPool)
			// 呼入路由专用 API（CRUD + NSBC dialplan 自动同步）
			NewRouteRoutes(protected, svc.PgPool)
			// 线路组辅助 API（从 NSBC 拉可用中继）
			NewLineGroupRoutes(protected)
			// NSBC 分机 / 座席组只读目录（转人工目标候选 + 存量脏目标体检 + 5min 定时同步）
			dirSync := NewDirectoryRoutes(protected, svc.PgPool)
			go dirSync.Run(context.Background())
			// 号码组与号码导入 API
			NewNumberRoutes(protected, svc.PgPool)
			// 通话记录：整通列表 + 逐轮对话 + 录音播放（微信式会话详情）
			NewCallRecordRoutes(protected, svc.PgPool, svc.RecordingDir)
			// 质检：评分卡 + 规则/LLM 打分 + 申诉
			NewQualityRoutes(protected, svc.PgPool, svc.LLMChat)

			// 外呼任务：向导 + 调度 + 监控（M6）
			// 调度器在本函数内自建并回填到 svc.CampaignSched，
			// 旧 /tenants/:tid/campaigns 端点随即可用（请求期读取，无初始化顺序问题）。
			campMgr := NewCampaignRoutes(protected, svc.PgPool, svc.LineMgr)
			svc.CampaignSched = campMgr.Scheduler()
			go campMgr.RunDispatcher(context.Background())

			// DB 元数据 — 供前端动态渲染表选择器 + 列头
			protected.GET("/admin/v1/db/schema", func(c *gin.Context) {
				metas := pg.AllTableMetas()
				out := make([]gin.H, 0, len(metas))
				for name, m := range metas {
					// route_path 对应 crud.go 里 registerDBRoutes 注册的 URL 路径 (短横线)
					routePath := strings.ReplaceAll(name, "_", "-")
					out = append(out, gin.H{
						"name":          name,
						"display_name":  m.DisplayName,
						"route_path":    routePath,
						"module":        m.Module,
						"table_name":    m.TableName,
						"pk_column":     m.PKColumn,
						"id_kind":       m.IDKind,
						"tenant_column": m.TenantColumn,
						"is_tenant":     m.TenantColumn != "",
						"select_cols":   m.SelectCols,
						"write_cols":    m.WriteCols,
					})
				}
				c.JSON(200, gin.H{"tables": out, "total": len(out)})
			})

			// === SSE — 对话观察台实时数据源 ===
			bus := GlobalObserveBus()
			if bus != nil {
				protected.GET("/admin/v1/stream/observe", bus.SSEHandler)
				slog.Info("SSE observe handler registered", "path", "/admin/v1/stream/observe")
			} else {
				slog.Warn("GlobalObserveBus is nil — SSE observe endpoint skipped")
			}
		}

		// Auth self-service
		protected.GET("/admin/v1/auth/me", func(c *gin.Context) {
			claims := c.MustGet("claims").(*auth.AuthClaims)
			c.JSON(200, gin.H{
				"user_id":   claims.UserID,
				"username":  claims.Username,
				"role":      claims.Role,
				"tenant_id": claims.TenantID,
			})
		})
		protected.POST("/admin/v1/auth/logout", func(c *gin.Context) {
			claims := c.MustGet("claims").(*auth.AuthClaims)
			jti := claims.RegisteredClaims.ID
			if jti == "" {
				c.JSON(400, gin.H{"error": "no jti in token"})
				return
			}
			if err := svc.Auth.Logout(c.Request.Context(), jti); err != nil {
				c.JSON(500, gin.H{"error": err.Error()})
				return
			}
			c.JSON(200, gin.H{"status": "logged_out"})
		})

		// --- Tenants (Auth + TenantMiddleware) ---
		tenants := protected.Group("/admin/v1/tenants/:tenant_id").Use(TenantMiddleware())
		{
			// 完整租户配置（编辑页用）
			tenants.GET("/line-config", func(c *gin.Context) {
				cfg, ok := getTenantConfig(c, svc)
				if !ok {
					return
				}
				c.JSON(200, cfg)
			})

			// ============== Scenarios (方案 A：统一走 PG scenarios 表，不再读 YAML) ==============
			tenants.GET("/scenarios", func(c *gin.Context) {
				if svc.PgPool == nil {
					c.JSON(503, gin.H{"error": "pg pool not configured"})
					return
				}
				tid := c.Param("tenant_id")
				repo := pg.NewRepo[pg.Scenario](svc.PgPool, pg.AllTableMetas()["scenarios"])
				page, err := repo.List(c.Request.Context(), pg.ListOptions{
					TenantID: tid,
					Page:     1,
					PageSize: 200,
					OrderBy:  "updated_at DESC",
				})
				if err != nil {
					c.JSON(500, gin.H{"error": err.Error()})
					return
				}
				// 兼容旧调用 shape: 同时返回 items 数组和 by_id map
				items := make([]pg.Scenario, 0, len(page.Items))
				m := make(map[string]pg.Scenario, len(page.Items))
				for i := range page.Items {
					it := page.Items[i]
					items = append(items, it)
					m[it.ScenarioID] = it
				}
				c.JSON(200, gin.H{"items": items, "total": page.Total, "by_id": m})
			})

			tenants.GET("/scenarios/:scenario_id", func(c *gin.Context) {
				if svc.PgPool == nil {
					c.JSON(503, gin.H{"error": "pg pool not configured"})
					return
				}
				tid := c.Param("tenant_id")
				sid := c.Param("scenario_id")
				repo := pg.NewRepo[pg.Scenario](svc.PgPool, pg.AllTableMetas()["scenarios"])
				sc, err := repo.Get(c.Request.Context(), sid, tid)
				if err != nil {
					c.JSON(404, gin.H{"error": "scenario not found"})
					return
				}
				c.JSON(200, sc)
			})

			tenants.PUT("/scenarios/:scenario_id", func(c *gin.Context) {
				if svc.PgPool == nil {
					c.JSON(503, gin.H{"error": "pg pool not configured"})
					return
				}
				tid := c.Param("tenant_id")
				sid := c.Param("scenario_id")
				// PATCH 语义：允许只传部分字段（例如 FlowEditor 只 PUT flow_template_id）
				var patches map[string]any
				if err := c.ShouldBindJSON(&patches); err != nil {
					c.JSON(400, gin.H{"error": err.Error()})
					return
				}
				if patches == nil {
					patches = map[string]any{}
				}
				// 场景保存改业务端点（文档 §10 / 审计 N3、S5）：
				//   - skills 走三路 diff（toAdd/toRemove），避免把 Skills 页刚绑定的覆盖掉
				//   - 携带 scenario_updated_at 时做乐观锁，不一致 409
				//   - 保存成功后 bump tenant_cfg_version 并触发热重载
				input := pg.ScenarioSaveInput{Patches: patches}
				if v, ok := patches["base_skills"]; ok {
					input.BaseSkills = toStringList(v)
				}
				if v, ok := patches["scenario_updated_at"]; ok {
					if s, ok := v.(string); ok {
						input.BaseUpdatedAt = s
					}
				}
				delete(patches, "base_skills")
				delete(patches, "scenario_updated_at")
				delete(patches, "scenario_id")
				delete(patches, "tenant_id")

				sc, err := pg.SaveScenario(c.Request.Context(), svc.PgPool, tid, sid, input)
				if err != nil {
					respondBizErr(c, err)
					return
				}
				bumpAndReload(c.Request.Context(), svc, tid)
				c.JSON(200, sc)
			})

			tenants.DELETE("/scenarios/:scenario_id", func(c *gin.Context) {
				if svc.PgPool == nil {
					c.JSON(503, gin.H{"error": "pg pool not configured"})
					return
				}
				tid := c.Param("tenant_id")
				sid := c.Param("scenario_id")
				repo := pg.NewRepo[pg.Scenario](svc.PgPool, pg.AllTableMetas()["scenarios"])
				if err := repo.Delete(c.Request.Context(), sid, tid); err != nil {
					c.JSON(404, gin.H{"error": "scenario not found"})
					return
				}
				// 场景删除同样影响运行期绑定（§3.3.5 触发清单）
				bumpAndReload(c.Request.Context(), svc, tid)
				c.JSON(200, gin.H{"status": "deleted", "scenario_id": sid})
			})

			// ============== Skills（PG 为唯一数据源；含平台级技能） ==============
			// v7 §3.3.2 F1：控制台与运行时统一读 PG skills 表，YAML 技能段已废弃。
			tenants.GET("/skills", func(c *gin.Context) {
				if svc.PgPool == nil {
					c.JSON(503, gin.H{"error": "pg pool not configured"})
					return
				}
				tid := c.Param("tenant_id")
				skills, err := pg.ListSkills(c.Request.Context(), svc.PgPool, tid)
				if err != nil {
					c.JSON(500, gin.H{"error": err.Error()})
					return
				}
				bindings, err := pg.LoadScenarioBindings(c.Request.Context(), svc.PgPool, tid)
				if err != nil {
					c.JSON(500, gin.H{"error": err.Error()})
					return
				}
				type skillWithScenario struct {
					ScenarioID     string   `json:"scenario_id"`
					BoundScenarios []string `json:"bound_scenarios"`
					Skill          pg.Skill `json:"skill"`
				}
				list := make([]skillWithScenario, 0, len(skills))
				for _, sk := range skills {
					var bound []string
					for sid, b := range bindings {
						for _, id := range b.Skills {
							if id == sk.SkillID {
								bound = append(bound, sid)
								break
							}
						}
					}
					row := skillWithScenario{ScenarioID: "", BoundScenarios: bound, Skill: sk}
					if len(bound) > 0 {
						row.ScenarioID = bound[0]
					}
					list = append(list, row)
				}
				c.JSON(200, gin.H{"skills": list, "total": len(list)})
			})

			// 按 skill_id 查（含平台级）
			tenants.GET("/skills/:skill_id", func(c *gin.Context) {
				if svc.PgPool == nil {
					c.JSON(503, gin.H{"error": "pg pool not configured"})
					return
				}
				sk, err := pg.GetSkillVisible(c.Request.Context(), svc.PgPool, c.Param("tenant_id"), c.Param("skill_id"))
				if err != nil {
					respondBizErr(c, err)
					return
				}
				c.JSON(200, gin.H{"skill": sk})
			})

			// ============== Safety ==============
			tenants.GET("/safety", func(c *gin.Context) {
				cfg, ok := getTenantConfig(c, svc)
				if !ok {
					return
				}
				c.JSON(200, cfg.Safety)
			})

			tenants.PUT("/safety", func(c *gin.Context) {
				cfg, ok := getTenantConfig(c, svc)
				if !ok {
					return
				}
				var s tenant.SafetyConfig
				if err := c.ShouldBindJSON(&s); err != nil {
					c.JSON(400, gin.H{"error": err.Error()})
					return
				}
				cfg.Safety = s
				if err := saveTenantConfig(c, svc, cfg); err != nil {
					c.JSON(500, gin.H{"error": err.Error()})
					return
				}
				c.JSON(200, cfg.Safety)
			})

			// ============== Line Groups ==============
			tenants.GET("/line-groups", func(c *gin.Context) {
				cfg, ok := getTenantConfig(c, svc)
				if !ok {
					return
				}
				c.JSON(200, cfg.LineGroups)
			})

			tenants.PUT("/line-groups/:group_name", func(c *gin.Context) {
				cfg, ok := getTenantConfig(c, svc)
				if !ok {
					return
				}
				gn := c.Param("group_name")
				var lg tenant.LineGroupConfig
				if err := c.ShouldBindJSON(&lg); err != nil {
					c.JSON(400, gin.H{"error": err.Error()})
					return
				}
				cfg.LineGroups[gn] = lg
				if err := saveTenantConfig(c, svc, cfg); err != nil {
					c.JSON(500, gin.H{"error": err.Error()})
					return
				}
				c.JSON(200, lg)
			})

			// ============== Carrier Routes ==============
			tenants.GET("/carrier-routes", func(c *gin.Context) {
				cfg, ok := getTenantConfig(c, svc)
				if !ok {
					return
				}
				c.JSON(200, cfg.CarrierRoutes)
			})

			tenants.PUT("/carrier-routes", func(c *gin.Context) {
				cfg, ok := getTenantConfig(c, svc)
				if !ok {
					return
				}
				var routes []tenant.CarrierRoute
				if err := c.ShouldBindJSON(&routes); err != nil {
					c.JSON(400, gin.H{"error": err.Error()})
					return
				}
				cfg.CarrierRoutes = routes
				if err := saveTenantConfig(c, svc, cfg); err != nil {
					c.JSON(500, gin.H{"error": err.Error()})
					return
				}
				c.JSON(200, cfg.CarrierRoutes)
			})

			// ============== Campaigns ==============
			tenants.GET("/campaigns", func(c *gin.Context) {
				if svc.CampaignSched == nil {
					c.JSON(500, gin.H{"error": "campaign scheduler not configured"})
					return
				}
				c.JSON(200, svc.CampaignSched.ActiveCampaigns())
			})

			tenants.POST("/campaigns/:campaign_id/start", func(c *gin.Context) {
				if svc.CampaignSched == nil {
					c.JSON(500, gin.H{"error": "campaign scheduler not configured"})
					return
				}
				cid := c.Param("campaign_id")
				var req struct {
					Name            string `json:"name"`
					ScenarioID      string `json:"scenario_id"`
					LineGroup       string `json:"line_group"`
					ConcurrentLimit int    `json:"concurrent_limit"`
					CallerID        string `json:"caller_id"`
				}
				if err := c.ShouldBindJSON(&req); err != nil {
					c.JSON(400, gin.H{"error": err.Error()})
					return
				}
				if req.ConcurrentLimit <= 0 {
					req.ConcurrentLimit = 10
				}
				cfg := &campaign.CampaignConfig{
					CampaignID:      cid,
					TenantID:        c.Param("tenant_id"),
					Name:            req.Name,
					ScenarioID:      req.ScenarioID,
					LineGroup:       req.LineGroup,
					ConcurrentLimit: req.ConcurrentLimit,
					CallerID:        req.CallerID,
					Status:          "running",
				}
				// 调度循环生命周期长于请求：不能用 c.Request.Context()（handler 返回即被取消）
				if err := svc.CampaignSched.Start(context.Background(), cfg); err != nil {
					c.JSON(500, gin.H{"error": err.Error()})
					return
				}
				c.JSON(200, gin.H{"status": "started", "campaign_id": cid})
			})

			tenants.POST("/campaigns/:campaign_id/stop", func(c *gin.Context) {
				if svc.CampaignSched == nil {
					c.JSON(500, gin.H{"error": "campaign scheduler not configured"})
					return
				}
				svc.CampaignSched.StopCampaign(c.Param("campaign_id"))
				c.JSON(200, gin.H{"status": "stopped"})
			})

			// ============== Sessions (实时状态) ==============
			tenants.GET("/sessions", func(c *gin.Context) {
				if svc.SessionMgr == nil {
					c.JSON(200, gin.H{"active": 0})
					return
				}
				c.JSON(200, gin.H{"active": svc.SessionMgr.ActiveCount()})
			})

			// Session 详细（按 call_id 查）
			tenants.GET("/sessions/:call_id", func(c *gin.Context) {
				if svc.SessionMgr == nil {
					c.JSON(500, gin.H{"error": "session manager not configured"})
					return
				}
				callID := c.Param("call_id")
				sess, ok := svc.SessionMgr.Get(callID)
				if !ok {
					c.JSON(404, gin.H{"error": "session not found"})
					return
				}
				c.JSON(200, gin.H{
					"session_id": sess.Sess.SessionID,
					"call_id":    sess.Sess.CallID,
					"tenant_id":  sess.Sess.TenantID,
					"state":      sess.Sess.State,
					"skill":      sess.Sess.CurrentSkill,
					"confidence": sess.Sess.Confidence,
					"transcript": sess.Sess.Transcript,
					"rag_used":   sess.Sess.RAGUsed,
					"start_time": sess.Sess.StartTime,
					"chat_turns": len(sess.Sess.ChatHistory),
				})
			})

			// 线路状态（占位，真实实现需要 linegroup.Manager）
			tenants.GET("/line-status", func(c *gin.Context) {
				c.JSON(200, gin.H{"tenant_id": c.Param("tenant_id")})
			})

			// =================================================================
			// NSBC 中继管理代理（透传 NSBC web 的 trunk CRUD API）
			//   GET    /line/trunks           — 拉列表
			//   POST   /line/trunks           — 新建
			//   PUT    /line/trunks/:id       — 更新
			//   DELETE /line/trunks/:id       — 删除
			//   POST   /line/trunks/reload    — 触发 NSBC 重载
			// =================================================================
			tenants.GET("/line/trunks", func(c *gin.Context) {
				if svc.NSBC == nil {
					c.JSON(503, gin.H{"error": "nsbc_not_configured", "hint": "请配置 NSBC_BASE / NSBC_EXT_KEY 环境变量"})
					return
				}
				// ai_agent 的 tenant_id 是字符串（acme），NSBC 的 tenant_id 是数字（1）
				// 简单映射：默认用 1（NSBC 目前只有一个租户）
				tid := int64(1)
				if v, err := strconv.ParseInt(c.Param("tenant_id"), 10, 64); err == nil {
					tid = v
				}
				items, err := svc.NSBC.ListTrunks(c.Request.Context(), tid)
				if err != nil {
					c.JSON(502, gin.H{"error": "list_trunks_failed", "detail": err.Error()})
					return
				}
				c.JSON(200, gin.H{"items": items, "total": len(items)})
			})

			tenants.POST("/line/trunks", func(c *gin.Context) {
				if svc.NSBC == nil {
					c.JSON(503, gin.H{"error": "nsbc_not_configured"})
					return
				}
				var body TrunkLite
				if err := c.ShouldBindJSON(&body); err != nil {
					c.JSON(400, gin.H{"error": err.Error()})
					return
				}
				tid := int64(1)
				if v, err := strconv.ParseInt(c.Param("tenant_id"), 10, 64); err == nil {
					tid = v
				}
				body.TenantID = tid
				out, err := svc.NSBC.CreateTrunk(c.Request.Context(), &body)
				if err != nil {
					c.JSON(502, gin.H{"error": "create_trunk_failed", "detail": err.Error()})
					return
				}
				c.JSON(200, out)
			})

			tenants.PUT("/line/trunks/:id", func(c *gin.Context) {
				if svc.NSBC == nil {
					c.JSON(503, gin.H{"error": "nsbc_not_configured"})
					return
				}
				id, _ := strconv.ParseInt(c.Param("id"), 10, 64)
				var body TrunkLite
				if err := c.ShouldBindJSON(&body); err != nil {
					c.JSON(400, gin.H{"error": err.Error()})
					return
				}
				out, err := svc.NSBC.UpdateTrunk(c.Request.Context(), id, &body)
				if err != nil {
					c.JSON(502, gin.H{"error": "update_trunk_failed", "detail": err.Error()})
					return
				}
				c.JSON(200, out)
			})

			tenants.DELETE("/line/trunks/:id", func(c *gin.Context) {
				if svc.NSBC == nil {
					c.JSON(503, gin.H{"error": "nsbc_not_configured"})
					return
				}
				id, _ := strconv.ParseInt(c.Param("id"), 10, 64)
				if err := svc.NSBC.DeleteTrunk(c.Request.Context(), id); err != nil {
					c.JSON(502, gin.H{"error": "delete_trunk_failed", "detail": err.Error()})
					return
				}
				c.JSON(200, gin.H{"deleted": id})
			})

			tenants.POST("/line/trunks/reload", func(c *gin.Context) {
				if svc.NSBC == nil {
					c.JSON(503, gin.H{"error": "nsbc_not_configured"})
					return
				}
				if err := svc.NSBC.ReloadTrunks(c.Request.Context()); err != nil {
					c.JSON(502, gin.H{"error": "reload_failed", "detail": err.Error()})
					return
				}
				c.JSON(200, gin.H{"reloaded": true})
			})

			// =================================================================
			// Badcase 学习闭环 — 三个端点
			//   GET  /badcases            — 聚合统计（by boundary_type + action）
			//   POST /badcases/suggest    — LLM 自动生成改进建议
			//   POST /badcases/approve    — 审批建议 → 自动更新 tenant YAML
			// =================================================================
			// GET /badcases?since=24h — 聚合拦截 top N
			tenants.GET("/badcases", func(c *gin.Context) {
				sinceStr := c.DefaultQuery("since", "24h")
				since, err := time.ParseDuration(sinceStr)
				if err != nil || since <= 0 || since > 7*24*time.Hour {
					since = 24 * time.Hour
				}
				tid := c.Param("tenant_id")

				if svc.BadcaseAggregate == nil {
					c.JSON(200, gin.H{"items": []any{}, "since": sinceStr, "note": "badcase repo not configured"})
					return
				}
				items, err := svc.BadcaseAggregate(c.Request.Context(), tid, since)
				if err != nil {
					slog.Warn("badcase aggregate failed", "tenant", tid, "err", err)
					c.JSON(502, gin.H{"error": "aggregate failed: " + err.Error(), "items": []any{}})
					return
				}
				c.JSON(200, gin.H{"items": items, "since": sinceStr, "count": len(items)})
			})

			// POST /badcases/suggest — LLM 生成改进建议
			tenants.POST("/badcases/suggest", func(c *gin.Context) {
				body := struct {
					BoundaryType string   `json:"boundary_type"`
					SampleTexts  []string `json:"sample_texts"`
				}{}
				if err := c.ShouldBindJSON(&body); err != nil {
					c.JSON(400, gin.H{"error": err.Error()})
					return
				}
				if svc.LLMChat == nil {
					c.JSON(503, gin.H{"error": "llm not configured"})
					return
				}
				sysPrompt := fmt.Sprintf(`你是 AI Agent 安全配置专家。最近 boundary_check.%s 拦截频繁。
请给出 3 条具体可执行的改进建议。输出严格 JSON, 数组格式:
[{"category":"add_blocked_phrase|add_knowledge_chunk|add_skill","action":"自动执行的描述","reason":"为什么这条建议有效"}]`, body.BoundaryType)
				userText := "典型触发文本:\n"
				for i, t := range body.SampleTexts {
					userText += fmt.Sprintf("%d. %s\n", i+1, t)
				}
				userText += "\n请给出建议。"

				raw, err := svc.LLMChat(c.Request.Context(), sysPrompt, userText)
				if err != nil {
					c.JSON(502, gin.H{"error": "llm call failed: " + err.Error()})
					return
				}
				c.JSON(200, gin.H{"suggestion_raw": raw})
			})

			// POST /badcases/approve — 审批建议 → 自动更新 tenant YAML
			tenants.POST("/badcases/approve", func(c *gin.Context) {
				tid := c.Param("tenant_id")
				body := struct {
					ApproveAction string `json:"approve_action"`
					Payload       struct {
						Pattern     string `json:"pattern"`
						Reply       string `json:"reply"`
						MatchTarget string `json:"match_target"`
						Content     string `json:"content"`
					} `json:"payload"`
				}{}
				if err := c.ShouldBindJSON(&body); err != nil {
					c.JSON(400, gin.H{"error": err.Error()})
					return
				}
				cfg, ok := getTenantConfig(c, svc)
				if !ok {
					return
				}

				switch body.ApproveAction {
				case "add_blocked_phrase":
					if body.Payload.Pattern == "" {
						c.JSON(400, gin.H{"error": "pattern required"})
						return
					}
					id := fmt.Sprintf("auto-%d", time.Now().UnixNano())
					mt := body.Payload.MatchTarget
					if mt == "" {
						mt = "reply"
					}
					cfg.Safety.BlockedPhrases = append(cfg.Safety.BlockedPhrases, tenant.BlockedPhrase{
						ID:          id,
						Pattern:     body.Payload.Pattern,
						MatchTarget: mt,
						Action:      "reject",
						Reply:       body.Payload.Reply,
					})
				case "add_knowledge_chunk":
					if body.Payload.Content == "" {
						c.JSON(400, gin.H{"error": "content required"})
						return
					}
					c.JSON(200, gin.H{"message": "knowledge_chunk add pending pg injection", "content": body.Payload.Content})
					return
				default:
					c.JSON(400, gin.H{"error": "unknown approve_action: " + body.ApproveAction})
					return
				}

				if svc.YamlStore != nil {
					if err := svc.YamlStore.SaveTenantConfig(c.Request.Context(), cfg); err != nil {
						c.JSON(500, gin.H{"error": "save config: " + err.Error()})
						return
					}
				}
				c.JSON(200, gin.H{"status": "approved", "tenant_id": tid, "action": body.ApproveAction})
			})
		}
	}

	// --- 静态文件: React SPA（Vite 构建产物，embed 到二进制） ---
	// 构建：cd web && npm run build；产物同步到 internal/admin/crud-ui（index.html + assets/）。
	// 路由由 React Router 接管（history 模式），因此除 /assets 与 API 外一律回落 index.html。
	// --- 录音文件公网静态目录：/sounds/* → SOUNDS_DIR（默认 ./sounds） ---
	// 话术编排页用 <audio src="/sounds/x.wav"> 试听，浏览器无法带 Authorization 头，故独立于鉴权。
	{
		soundsDir := os.Getenv("SOUNDS_DIR")
		if soundsDir == "" {
			soundsDir = "sounds"
		}
		if err := os.MkdirAll(soundsDir, 0o755); err == nil {
			r.Static("/sounds", soundsDir)
			slog.Info("sounds static route registered", "dir", soundsDir)
		} else {
			slog.Warn("sounds dir unavailable, audio preview disabled", "dir", soundsDir, "err", err)
		}
	}
	if uiFS, err := fs.Sub(crudUIFS, "crud-ui"); err == nil {
		if indexBytes, rerr := fs.ReadFile(uiFS, "index.html"); rerr == nil {
			// Vite 产物：crud-ui/assets/* → /assets/*
			if assetsFS, aerr := fs.Sub(crudUIFS, "crud-ui/assets"); aerr == nil {
				r.StaticFS("/assets", http.FS(assetsFS))
			}
			serveIndex := func(c *gin.Context) {
				// index.html 每次都要回源校验：否则重新部署后浏览器仍用旧 HTML，
				// 引用的还是旧 assets bundle，表现为「部署了但 UI 没变」。
				c.Header("Cache-Control", "no-cache, must-revalidate")
				c.Data(http.StatusOK, "text/html; charset=utf-8", indexBytes)
			}
			r.GET("/", serveIndex)
			// SPA fallback：非 API 路径返回 index.html；
			// 根目录静态文件（favicon.svg / icons.svg 等）存在则按 MIME 直出。
			r.NoRoute(func(c *gin.Context) {
				p := c.Request.URL.Path
				if strings.HasPrefix(p, "/admin/") || strings.HasPrefix(p, "/health") {
					c.JSON(http.StatusNotFound, gin.H{"error": "not found"})
					return
				}
				if rel := strings.TrimPrefix(p, "/"); rel != "" && !strings.Contains(rel, "..") {
					if data, ferr := fs.ReadFile(uiFS, rel); ferr == nil {
						if ct := mime.TypeByExtension(path.Ext(rel)); ct != "" {
							c.Data(http.StatusOK, ct, data)
						} else {
							c.Data(http.StatusOK, "application/octet-stream", data)
						}
						return
					}
				}
				serveIndex(c)
			})
		}
	}

	return r
}

// =============================================================================
// Helpers
// =============================================================================

// getTenantConfig 安全取 tenant config 并 404 处理（短函数方便多处复用）
func getTenantConfig(c *gin.Context, svc *Services) (*tenant.TenantConfig, bool) {
	tid := c.Param("tenant_id")
	if svc.TenantManager == nil {
		c.JSON(500, gin.H{"error": "tenant manager not configured"})
		return nil, false
	}
	cfg := svc.TenantManager.GetConfig(tid)
	if cfg == nil {
		c.JSON(404, gin.H{"error": fmt.Sprintf("tenant %s not found", tid)})
		return nil, false
	}
	if cfg.Scenarios == nil {
		cfg.Scenarios = make(map[string]tenant.ScenarioConfig)
	}
	if cfg.LineGroups == nil {
		cfg.LineGroups = make(map[string]tenant.LineGroupConfig)
	}
	return cfg, true
}

// saveTenantConfig 原子写 YAML 文件 — viper OnConfigChange 自动热更新 TenantRuntime
func saveTenantConfig(c *gin.Context, svc *Services, cfg *tenant.TenantConfig) error {
	if svc.YamlStore == nil {
		return fmt.Errorf("yaml store not configured")
	}
	// TenantID 确保一致
	if cfg.TenantID == "" {
		cfg.TenantID = c.Param("tenant_id")
	}
	if err := svc.YamlStore.SaveTenantConfig(c.Request.Context(), cfg); err != nil {
		return fmt.Errorf("save: %w", err)
	}
	// 小 sleep 等 viper OnConfigChange 触发（毫秒级）
	time.Sleep(50 * time.Millisecond)
	return nil
}
