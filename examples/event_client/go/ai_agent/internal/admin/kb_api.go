// kb_api.go — 知识库业务端点（文档 / FAQ / 索引闭环 / 删除级联）。
//
// 文档依据：AI智能技能与知识库管理.md §4（文档）、§5（FAQ）、§4.5（索引）、§7.2（检索试跑）、§9（删除级联）。
//
// 路径说明：统一挂在 /kb/:kb_id 下（而非文档草稿里的 /kb/docs?kb_id=），
// 原因：Gin 路由树不允许 `/kb/docs` 与 `/kb/:kb_id` 同级共存（静态段与通配段冲突）。
package admin

import (
	"net/http"
	"strconv"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
)

// NewKBRoutes 注册知识库业务端点。
func NewKBRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool, svc *Services) {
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

	// ===== 文档 =====
	g.GET("/kb/:kb_id/docs", func(c *gin.Context) {
		docs, err := pg.ListDocuments(c.Request.Context(), pool, c.Param("tenant_id"), c.Param("kb_id"))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": docs, "total": len(docs)})
	})

	g.POST("/kb/:kb_id/docs", writeOnly, func(c *gin.Context) {
		var in pg.DocInput
		if err := c.ShouldBindJSON(&in); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		doc, err := pg.CreateDocument(c.Request.Context(), pool, c.Param("tenant_id"), c.Param("kb_id"), in, operatorID(c))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusCreated, doc)
	})

	g.PUT("/kb/:kb_id/docs/:doc_id", writeOnly, func(c *gin.Context) {
		docID, err := strconv.ParseInt(c.Param("doc_id"), 10, 64)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid doc_id"})
			return
		}
		var in pg.DocInput
		if err := c.ShouldBindJSON(&in); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		doc, err := pg.UpdateDocument(c.Request.Context(), pool, c.Param("tenant_id"), docID, in, operatorID(c))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusOK, doc)
	})

	g.DELETE("/kb/:kb_id/docs/:doc_id", writeOnly, func(c *gin.Context) {
		docID, err := strconv.ParseInt(c.Param("doc_id"), 10, 64)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid doc_id"})
			return
		}
		if err := pg.DeleteDocument(c.Request.Context(), pool, c.Param("tenant_id"), docID); err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"status": "deleted", "doc_id": docID})
	})

	// 单篇索引：≤200KB 同步完成；>200KB 返回 202 转异步（审计 N9）
	g.POST("/kb/:kb_id/docs/:doc_id/index", writeOnly, func(c *gin.Context) {
		tid := c.Param("tenant_id")
		docID, err := strconv.ParseInt(c.Param("doc_id"), 10, 64)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid doc_id"})
			return
		}
		res, err := pg.IndexDocument(c.Request.Context(), pool, tid, docID, true)
		if err != nil {
			if isAsyncRequired(err) {
				pg.IndexDocumentAsync(pool, tid, docID)
				c.JSON(http.StatusAccepted, gin.H{
					"status": "accepted", "doc_id": docID, "async": true,
					"message": "文档超过 200KB，已转异步索引，请轮询索引状态",
				})
				return
			}
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusOK, res)
	})

	// ===== FAQ 问答对 =====
	g.GET("/kb/:kb_id/questions", func(c *gin.Context) {
		items, err := pg.ListQuestions(c.Request.Context(), pool, c.Param("tenant_id"), c.Param("kb_id"))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": items, "total": len(items)})
	})

	g.POST("/kb/:kb_id/questions", writeOnly, func(c *gin.Context) {
		var in pg.QuestionInput
		if err := c.ShouldBindJSON(&in); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		q, err := pg.CreateQuestion(c.Request.Context(), pool, c.Param("tenant_id"), c.Param("kb_id"), in, "manual", operatorID(c))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusCreated, q)
	})

	g.PUT("/kb/:kb_id/questions/:kq_id", writeOnly, func(c *gin.Context) {
		kqID, err := strconv.ParseInt(c.Param("kq_id"), 10, 64)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid kq_id"})
			return
		}
		var in pg.QuestionInput
		if err := c.ShouldBindJSON(&in); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		q, err := pg.UpdateQuestion(c.Request.Context(), pool, c.Param("tenant_id"), c.Param("kb_id"), kqID, in, operatorID(c))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusOK, q)
	})

	g.DELETE("/kb/:kb_id/questions/:kq_id", writeOnly, func(c *gin.Context) {
		kqID, err := strconv.ParseInt(c.Param("kq_id"), 10, 64)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid kq_id"})
			return
		}
		if err := pg.DeleteQuestion(c.Request.Context(), pool, c.Param("tenant_id"), c.Param("kb_id"), kqID); err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"status": "deleted", "kq_id": kqID})
	})

	// ===== 索引闭环 =====
	// 整库索引：异步 202；building 中重复提交 409
	g.POST("/kb/:kb_id/reindex", writeOnly, func(c *gin.Context) {
		total, err := pg.ReindexKB(c.Request.Context(), pool, c.Param("tenant_id"), c.Param("kb_id"))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusAccepted, gin.H{
			"status": "accepted", "kb_id": c.Param("kb_id"), "total_docs": total,
			"message": "整库索引已提交，请轮询索引状态",
		})
	})

	g.GET("/kb/:kb_id/index-status", func(c *gin.Context) {
		st, err := pg.KBIndexStatus(c.Request.Context(), pool, c.Param("tenant_id"), c.Param("kb_id"))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		c.JSON(http.StatusOK, st)
	})

	// 检索试跑（§7.2；P0 预览用，不写 FAQ 统计以外任何状态）
	g.POST("/kb/:kb_id/search", func(c *gin.Context) {
		var body struct {
			Query string `json:"query"`
		}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		if err := pg.EnsureKBOwned(c.Request.Context(), pool, c.Param("tenant_id"), c.Param("kb_id")); err != nil {
			respondBizErr(c, err)
			return
		}
		res, err := pg.Retrieve(c.Request.Context(), pool, c.Param("kb_id"), body.Query)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{
			"faq": res.FAQ, "chunks": res.Chunks,
			"note": "线上对话实际只使用 FAQ Top1 与切片 Top3",
		})
	})

	// 删除知识库：building 409；先置空场景引用（该列无 FK），再级联删除
	g.DELETE("/kb/:kb_id", writeOnly, func(c *gin.Context) {
		tid := c.Param("tenant_id")
		refs, err := pg.DeleteKnowledgeBase(c.Request.Context(), pool, tid, c.Param("kb_id"))
		if err != nil {
			respondBizErr(c, err)
			return
		}
		// 场景引用被置空 → 运行期绑定变化，需要 bump + 重载（§3.3.5 触发清单）
		bumpAndReload(c.Request.Context(), svc, tid)
		c.JSON(http.StatusOK, gin.H{"status": "deleted", "cleared_scenarios": refs})
	})
}

// isAsyncRequired 判断「>200KB 转异步」业务错误。
func isAsyncRequired(err error) bool {
	if be, ok := err.(*pg.BizError); ok {
		return be.Code == "async"
	}
	return false
}
