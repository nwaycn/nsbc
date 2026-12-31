// Package admin — 业务类型字典 API（业务大类 → 业务细分）
//
// 端点（基址 /admin/v1/tenants/:tenant_id）：
//
//	GET    /biz-types             — 全量列表（含治理字段 + 场景引用计数）
//	POST   /biz-types             — 新建（服务端算 level/path，校验编码唯一）
//	PUT    /biz-types/:biz_id     — 修改
//	POST   /biz-types/:biz_id/enabled — 启用/停用（被引用时的唯一「下线」手段）
//	DELETE /biz-types/:biz_id     — 删除（有细分或被场景引用 → 409）
//	GET    /biz-types/:biz_id/refs    — 反查：哪些话术模板引用了它
//
// 为什么不让前端直接走通用 /db/biz-types：
//   - 通用 CRUD 全量覆盖写，没法保证 path 一致、编码唯一
//   - 删除需要引用校验（删除保护），通用 CRUD 会直接级联删掉
package admin

import (
	"errors"
	"net/http"
	"strings"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/pg"
)

// NewBizTypeRoutes 注册业务类型字典专用路由
func NewBizTypeRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool) {
	if pool == nil {
		return
	}
	repo := pg.NewBizTypeRepo(pool)

	g := protected.Group("/admin/v1/tenants/:tenant_id/biz-types")
	g.Use(TenantMiddleware())
	g.Use(func(c *gin.Context) {
		if c.Request.Method == http.MethodGet || c.Request.Method == http.MethodHead {
			c.Next()
			return
		}
		requireWriteRole(c)
	})

	// -------- 列表 --------
	g.GET("", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		items, err := repo.List(c.Request.Context(), tenantID)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": items, "total": len(items)})
	})

	// -------- 新建 --------
	g.POST("", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		var in pg.BizTypeInput
		if err := c.ShouldBindJSON(&in); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		if strings.TrimSpace(in.Name) == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "名称必填"})
			return
		}
		// 新建走服务端生成主键，避免前端拼出来的 id 撞车
		in.BizID = ""
		out, err := repo.Save(c.Request.Context(), tenantID, in)
		if err != nil {
			writeBizTypeError(c, err)
			return
		}
		c.JSON(http.StatusOK, out)
	})

	// -------- 修改 --------
	g.PUT("/:biz_id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		bizID := c.Param("biz_id")
		var in pg.BizTypeInput
		if err := c.ShouldBindJSON(&in); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		if strings.TrimSpace(in.Name) == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "名称必填"})
			return
		}
		in.BizID = bizID
		out, err := repo.Save(c.Request.Context(), tenantID, in)
		if err != nil {
			writeBizTypeError(c, err)
			return
		}
		c.JSON(http.StatusOK, out)
	})

	// -------- 启用/停用 --------
	g.POST("/:biz_id/enabled", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		var req struct {
			Enabled bool `json:"enabled"`
		}
		if err := c.ShouldBindJSON(&req); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		if err := repo.SetEnabled(c.Request.Context(), tenantID, c.Param("biz_id"), req.Enabled); err != nil {
			writeBizTypeError(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"status": "ok", "enabled": req.Enabled})
	})

	// -------- 删除（带保护） --------
	g.DELETE("/:biz_id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		if err := repo.Delete(c.Request.Context(), tenantID, c.Param("biz_id")); err != nil {
			writeBizTypeError(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"status": "deleted"})
	})

	// -------- 引用反查：哪些话术模板用了它 --------
	g.GET("/:biz_id/refs", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		item, err := repo.Get(c.Request.Context(), tenantID, c.Param("biz_id"))
		if err != nil {
			writeBizTypeError(c, err)
			return
		}
		refs, err := repo.ListRefs(c.Request.Context(), tenantID, item.Name)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"biz_type": item, "items": refs, "total": len(refs)})
	})
}

// writeBizTypeError — 仓储错误 → HTTP 状态码（409 = 需人工处理，前端引导停用）
func writeBizTypeError(c *gin.Context, err error) {
	switch {
	case errors.Is(err, pg.ErrBizTypeNotFound):
		c.JSON(http.StatusNotFound, gin.H{"error": "业务类型不存在"})
	case errors.Is(err, pg.ErrBizTypeCodeConflict):
		c.JSON(http.StatusConflict, gin.H{"error": "编码已被占用，请换一个（细分建议用父级编码.细分，如 edu.k12）"})
	case errors.Is(err, pg.ErrBizTypeNameConflict):
		c.JSON(http.StatusConflict, gin.H{"error": "同一上级下已存在同名业务类型"})
	case errors.Is(err, pg.ErrBizTypeHasChildren):
		c.JSON(http.StatusConflict, gin.H{"error": "该大类下还有业务细分，请先删除或转移细分后再删除"})
	case errors.Is(err, pg.ErrBizTypeReferenced):
		c.JSON(http.StatusConflict, gin.H{"error": "已被话术模板引用，不能删除；请改为「停用」"})
	default:
		c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
	}
}
