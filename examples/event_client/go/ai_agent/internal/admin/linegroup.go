// Package admin — 线路组辅助 API（M4）
//
// 线路组本身的 CRUD 由通用 DB 路由提供：
//
//	GET/POST      /admin/v1/tenants/:tenant_id/db/line-groups
//	PUT/DELETE    /admin/v1/tenants/:tenant_id/db/line-groups/:id
//
// 本文件只提供「从 NSBC 实时拉取可用中继」能力，供页面勾选绑定：
//
//	GET /admin/v1/tenants/:tenant_id/line/available-trunks
//
// 依赖环境变量：NSBC_BASE、NSBC_EXT_KEY（与呼入路由同步共用）、NSBC_TENANT_ID（默认 1）。
package admin

import (
	"net/http"
	"os"
	"strconv"

	"github.com/gin-gonic/gin"
)

// NewLineGroupRoutes 注册线路组辅助路由
func NewLineGroupRoutes(protected *gin.RouterGroup) {
	g := protected.Group("/admin/v1/tenants/:tenant_id/line")
	g.Use(TenantMiddleware())

	// -------- 可用中继（实时从 NSBC 拉取） --------
	g.GET("/available-trunks", func(c *gin.Context) {
		client, err := newNsbcClient()
		if err != nil {
			// 未配置 NSBC 凭据：返回空列表 + 明确原因，页面展示提示而非报错崩溃
			c.JSON(http.StatusServiceUnavailable, gin.H{"error": err.Error(), "items": []any{}})
			return
		}
		nsbcTenantID := int64(1)
		if s := os.Getenv("NSBC_TENANT_ID"); s != "" {
			if v, perr := strconv.ParseInt(s, 10, 64); perr == nil && v > 0 {
				nsbcTenantID = v
			}
		}
		items, lerr := client.ListTrunks(c.Request.Context(), nsbcTenantID)
		if lerr != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": "拉取 NSBC 中继失败: " + lerr.Error(), "items": []any{}})
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": items, "total": len(items)})
	})
}
