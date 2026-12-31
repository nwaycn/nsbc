// skills_api.go — 技能 / 场景绑定的业务端点（P0）。
//
// 文档依据：AI智能技能与知识库管理.md §6.2（技能版本事务）、§6.4（平台级只读/复制）、
// §9.3（删除引用检查）、§10（bind/unbind 原子端点）。
//
// 与通用 CRUD 的分工：本文件只处理「需要事务 / 归属校验 / 热重载」的写路径，
// 其余只读查询仍可走 /db/*。
package admin

import (
	"context"
	"errors"
	"log/slog"
	"net/http"
	"strconv"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
)

// NewSkillRoutes 注册技能与场景绑定的业务端点。
//
// 路由（均带 TenantMiddleware + 写操作 RBAC）：
//
//	POST   /tenants/:tenant_id/skills
//	PUT    /tenants/:tenant_id/skills/:skill_id
//	DELETE /tenants/:tenant_id/skills/:skill_id
//	GET    /tenants/:tenant_id/skills/:skill_id/versions
//	GET    /tenants/:tenant_id/skills/:skill_id/versions/:version_no
//	POST   /tenants/:tenant_id/skills/:skill_id/rollback
//	POST   /tenants/:tenant_id/skills/:skill_id/copy
//	POST   /tenants/:tenant_id/scenarios/:scenario_id/skills/bind
//	POST   /tenants/:tenant_id/scenarios/:scenario_id/skills/unbind
//	POST   /tenants/:tenant_id/scenarios/:scenario_id/skills/bind-role
func NewSkillRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool, svc *Services) {
	if pool == nil {
		return
	}
	g := protected.Group("/admin/v1/tenants/:tenant_id")
	g.Use(TenantMiddleware())

	writeOnly := func(c *gin.Context) {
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

	// --- 技能写路径 ---
	g.POST("/skills", writeOnly, func(c *gin.Context) {
		tid := c.Param("tenant_id")
		var in pg.SkillInput
		if err := c.ShouldBindJSON(&in); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		skill, err := pg.CreateSkill(c.Request.Context(), pool, tid, in, "manual", operatorID(c))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		bumpAndReload(c.Request.Context(), svc, tid)
		c.JSON(http.StatusCreated, skill)
	})

	g.PUT("/skills/:skill_id", writeOnly, func(c *gin.Context) {
		tid := c.Param("tenant_id")
		var in pg.SkillInput
		if err := c.ShouldBindJSON(&in); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		skill, err := pg.UpdateSkill(c.Request.Context(), pool, tid, c.Param("skill_id"), in, operatorID(c), "saved")
		if err != nil {
			respondBizErr(c, err)
			return
		}
		bumpAndReload(c.Request.Context(), svc, tid)
		c.JSON(http.StatusOK, skill)
	})

	g.DELETE("/skills/:skill_id", writeOnly, func(c *gin.Context) {
		tid := c.Param("tenant_id")
		if err := pg.DeleteSkill(c.Request.Context(), pool, tid, c.Param("skill_id")); err != nil {
			respondBizErr(c, err)
			return
		}
		bumpAndReload(c.Request.Context(), svc, tid)
		c.JSON(http.StatusOK, gin.H{"status": "deleted"})
	})

	g.GET("/skills/:skill_id/versions", func(c *gin.Context) {
		versions, err := pg.ListSkillVersions(c.Request.Context(), pool, c.Param("skill_id"), 20)
		if err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": versions, "total": len(versions)})
	})

	g.GET("/skills/:skill_id/versions/:version_no", func(c *gin.Context) {
		no, err := strconv.ParseInt(c.Param("version_no"), 10, 64)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid version_no"})
			return
		}
		v, err := pg.GetSkillVersion(c.Request.Context(), pool, c.Param("skill_id"), no)
		if err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusOK, v)
	})

	g.POST("/skills/:skill_id/rollback", writeOnly, func(c *gin.Context) {
		tid := c.Param("tenant_id")
		var body struct {
			VersionNo int64 `json:"version_no"`
		}
		if err := c.ShouldBindJSON(&body); err != nil || body.VersionNo <= 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "version_no 必填且 > 0"})
			return
		}
		skill, err := pg.RollbackSkill(c.Request.Context(), pool, tid, c.Param("skill_id"), body.VersionNo, operatorID(c))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		bumpAndReload(c.Request.Context(), svc, tid)
		c.JSON(http.StatusOK, skill)
	})

	g.POST("/skills/:skill_id/copy", writeOnly, func(c *gin.Context) {
		tid := c.Param("tenant_id")
		skill, err := pg.CopySkill(c.Request.Context(), pool, tid, c.Param("skill_id"), operatorID(c))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		bumpAndReload(c.Request.Context(), svc, tid)
		c.JSON(http.StatusCreated, skill)
	})

	// --- 场景绑定原子端点（P0 必须：走通用 CRUD 不会 bump / 重载） ---
	g.POST("/scenarios/:scenario_id/skills/bind", writeOnly, func(c *gin.Context) {
		tid := c.Param("tenant_id")
		var body struct {
			SkillID string `json:"skill_id"`
		}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		ids, err := pg.BindSkill(c.Request.Context(), pool, tid, c.Param("scenario_id"), body.SkillID)
		if err != nil {
			respondBizErr(c, err)
			return
		}
		bumpAndReload(c.Request.Context(), svc, tid)
		c.JSON(http.StatusOK, gin.H{"scenario_id": c.Param("scenario_id"), "skills": ids})
	})

	g.POST("/scenarios/:scenario_id/skills/unbind", writeOnly, func(c *gin.Context) {
		tid := c.Param("tenant_id")
		var body struct {
			SkillID string `json:"skill_id"`
		}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		ids, err := pg.UnbindSkill(c.Request.Context(), pool, tid, c.Param("scenario_id"), body.SkillID)
		if err != nil {
			respondBizErr(c, err)
			return
		}
		bumpAndReload(c.Request.Context(), svc, tid)
		c.JSON(http.StatusOK, gin.H{"scenario_id": c.Param("scenario_id"), "skills": ids})
	})

	g.POST("/scenarios/:scenario_id/skills/bind-role", writeOnly, func(c *gin.Context) {
		tid := c.Param("tenant_id")
		var body struct {
			Role    string `json:"role"`
			SkillID string `json:"skill_id"`
		}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		if err := pg.BindRole(c.Request.Context(), pool, tid, c.Param("scenario_id"), body.Role, body.SkillID); err != nil {
			respondBizErr(c, err)
			return
		}
		bumpAndReload(c.Request.Context(), svc, tid)
		c.JSON(http.StatusOK, gin.H{"status": "ok", "role": body.Role, "skill_id": body.SkillID})
	})
}

// =============================================================================
// 共享辅助
// =============================================================================

// operatorID 取当前登录用户 id（0 表示匿名/系统）。
func operatorID(c *gin.Context) int64 {
	claims, ok := c.Get("claims")
	if !ok {
		return 0
	}
	ac, ok := claims.(*auth.AuthClaims)
	if !ok {
		return 0
	}
	return ac.UserID
}

// toStringList JSON body 里的数组 → []string（只保留字符串元素）。
func toStringList(v any) []string {
	switch t := v.(type) {
	case []string:
		return t
	case []any:
		out := make([]string, 0, len(t))
		for _, it := range t {
			if s, ok := it.(string); ok && s != "" {
				out = append(out, s)
			}
		}
		return out
	}
	return nil
}

// respondBizErr 把 pg.BizError 映射成 HTTP 状态码；非业务错误一律 500。
// 返回 true 表示已写响应。
func respondBizErr(c *gin.Context, err error) bool {
	var be *pg.BizError
	if !errors.As(err, &be) {
		c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
		return true
	}
	switch be.Code {
	case "forbidden":
		c.JSON(http.StatusForbidden, gin.H{"error": be.Msg, "code": be.Code})
	case "not_found":
		c.JSON(http.StatusNotFound, gin.H{"error": be.Msg, "code": be.Code})
	case "conflict":
		c.JSON(http.StatusConflict, gin.H{"error": be.Msg, "code": be.Code})
	case "async":
		c.JSON(http.StatusAccepted, gin.H{"error": be.Msg, "code": be.Code})
	default:
		c.JSON(http.StatusBadRequest, gin.H{"error": be.Msg, "code": be.Code})
	}
	return true
}

// bumpAndReload 写路径统一收口：tenant_cfg_version +1 → 触发运行期重载。
// 重载失败只告警（TTL 兜底 ≤30s），不阻塞保存（§3.3.5 重载失败处理）。
func bumpAndReload(ctx context.Context, svc *Services, tenantID string) {
	if svc == nil || svc.PgPool == nil {
		return
	}
	version, err := pg.BumpTenantCfgVersion(ctx, svc.PgPool, tenantID)
	if err != nil {
		// 版本没涨会导致热重载失效，但保存本身已成功，返回错误反而误导调用方
		// 用独立超时 context，避免请求 ctx 已取消
		retryCtx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		if v, rerr := pg.BumpTenantCfgVersion(retryCtx, svc.PgPool, tenantID); rerr == nil {
			version = v
			err = nil
		}
	}
	if err != nil {
		slog.Warn("bump tenant cfg version failed", "tenant", tenantID, "err", err)
	} else {
		slog.Info("tenant cfg version bumped", "tenant", tenantID, "version", version)
	}
	if svc.OnSkillChanged == nil {
		slog.Info("OnSkillChanged not injected — hot reload disabled, TTL only", "tenant", tenantID)
		return
	}
	// 重载 panic 不能冒泡到请求（保留旧配置继续服务）
	defer func() {
		if r := recover(); r != nil {
			slog.Error("OnSkillChanged panic recovered", "tenant", tenantID, "panic", r)
		}
	}()
	svc.OnSkillChanged(ctx, tenantID)
}
