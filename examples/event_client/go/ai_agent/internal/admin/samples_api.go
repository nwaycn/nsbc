// samples_api.go — 样例数据一键导入（P1 §H）。
//
// 目的：新租户 / 空库时，一键把「上海宁卫客服」场景所需的技能、知识库、文档、FAQ
// 全部预置好，避免用户面对空表不知道从哪下手。
//
// 端点（挂在 /admin/v1/tenants/:tenant_id 下，与 skills/kb 同组）：
//
//	POST /samples/apply  body: { "scenario_id": "scene-xxx" }
//
// 幂等：同名技能 / 同名知识库已存在则跳过，不重复创建。
// 导入完成后 bump + 热重载（与手动保存一致）。
package admin

import (
	"net/http"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/pg"
)

// NewSampleRoutes 注册样例导入路由。
func NewSampleRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool, svc *Services) {
	if pool == nil {
		return
	}
	g := protected.Group("/admin/v1/tenants/:tenant_id")
	g.Use(TenantMiddleware())

	g.POST("/samples/apply", func(c *gin.Context) {
		tid := c.Param("tenant_id")
		var body struct {
			ScenarioID string `json:"scenario_id"`
		}
		_ = c.ShouldBindJSON(&body)

		op := operatorID(c)
		report, err := pg.ApplySampleData(c.Request.Context(), pool, tid, body.ScenarioID, op)
		if err != nil {
			respondBizErr(c, err)
			return
		}
		bumpAndReload(c.Request.Context(), svc, tid)
		c.JSON(http.StatusOK, gin.H{
			"status":  "applied",
			"skipped": report.Skipped,
			"created": report.Created,
			"message": report.Message,
		})
	})
}
