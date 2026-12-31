// Package admin — 号码组与号码导入 API（M5）
//
//	GET    /admin/v1/tenants/:tid/number/groups                     — 组列表（含状态计数）
//	POST   /admin/v1/tenants/:tid/number/groups                     — 新建组
//	PUT    /admin/v1/tenants/:tid/number/groups/:id                 — 更新
//	DELETE /admin/v1/tenants/:tid/number/groups/:id                 — 删除（含组内号码）
//	GET    /admin/v1/tenants/:tid/number/groups/:id/numbers         — 组内号码（分页/筛选）
//	POST   /admin/v1/tenants/:tid/number/groups/:id/import          — CSV 文本导入
//	POST   /admin/v1/tenants/:tid/number/groups/:id/reset           — 组内重置为 pending
//	POST   /admin/v1/tenants/:tid/number/groups/:id/batch           — 批量 dnc/reset/delete
//	GET    /admin/v1/tenants/:tid/number/groups/:id/export          — 导出 CSV
package admin

import (
	"encoding/csv"
	"fmt"
	"io"
	"net/http"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
)

// NewNumberRoutes 注册号码组专用路由
func NewNumberRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool) {
	repo := pg.NewNumberGroupRepo(pool)

	g := protected.Group("/admin/v1/tenants/:tenant_id/number")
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

	// -------- 组列表 --------
	g.GET("/groups", func(c *gin.Context) {
		items, err := repo.List(c.Request.Context(), c.Param("tenant_id"))
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": items, "total": len(items)})
	})

	// -------- 新建组 --------
	g.POST("/groups", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		var body struct {
			Name        string `json:"name"`
			Description string `json:"description"`
		}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json"})
			return
		}
		body.Name = strings.TrimSpace(body.Name)
		if body.Name == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "名称必填"})
			return
		}
		grp := &pg.NumberGroup{
			GroupID:     fmt.Sprintf("ng_%d", time.Now().UnixNano()),
			TenantID:    tenantID,
			Name:        body.Name,
			Description: body.Description,
		}
		if err := repo.Create(c.Request.Context(), grp); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, grp)
	})

	// -------- 更新组 --------
	g.PUT("/groups/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		groupID := c.Param("id")
		var body struct {
			Name        string `json:"name"`
			Description string `json:"description"`
		}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json"})
			return
		}
		grp := &pg.NumberGroup{GroupID: groupID, TenantID: tenantID, Name: body.Name, Description: body.Description}
		if err := repo.Update(c.Request.Context(), grp); err != nil {
			writeFlowErr(c, err)
			return
		}
		c.JSON(http.StatusOK, grp)
	})

	// -------- 删除组 --------
	g.DELETE("/groups/:id", func(c *gin.Context) {
		if err := repo.Delete(c.Request.Context(), c.Param("tenant_id"), c.Param("id")); err != nil {
			writeFlowErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"status": "deleted"})
	})

	// -------- 组内号码列表 --------
	g.GET("/groups/:id/numbers", func(c *gin.Context) {
		page, _ := strconv.Atoi(c.Query("page"))
		size, _ := strconv.Atoi(c.Query("page_size"))
		res, err := repo.ListNumbers(c.Request.Context(), c.Param("id"),
			c.Query("status"), c.Query("keyword"), page, size)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, res)
	})

	// -------- CSV 导入 --------
	g.POST("/groups/:id/import", func(c *gin.Context) {
		var body struct {
			CSV string `json:"csv"`
		}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json"})
			return
		}
		rows, bad := parseNumbersCSV(body.CSV)
		inserted, skipped, err := repo.ImportBatch(c.Request.Context(), c.Param("id"), rows)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{
			"inserted": inserted,
			"skipped":  skipped,   // 组内重复
			"invalid":  len(bad),  // 格式错误行数
			"errors":   head(bad, 20),
		})
	})

	// -------- 重置组 --------
	g.POST("/groups/:id/reset", func(c *gin.Context) {
		n, err := repo.ResetGroup(c.Request.Context(), c.Param("id"))
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"reset": n})
	})

	// -------- 批量操作 --------
	g.POST("/groups/:id/batch", func(c *gin.Context) {
		var body struct {
			Action    string  `json:"action"`
			RecordIDs []int64 `json:"record_ids"`
		}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json"})
			return
		}
		n, err := repo.Batch(c.Request.Context(), c.Param("id"), body.Action, body.RecordIDs)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"affected": n})
	})

	// -------- 导出 CSV --------
	g.GET("/groups/:id/export", func(c *gin.Context) {
		groupID := c.Param("id")
		rowsOut, err := repo.ExportRows(c.Request.Context(), groupID)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		var sb strings.Builder
		sb.WriteString("\uFEFFphone,name,status,attempt,last_result\n") // BOM 便于 Excel 识别 UTF-8
		for _, r := range rowsOut {
			sb.WriteString(fmt.Sprintf("%s,%s,%s,%d,%s\n", r.Phone, csvSafe(r.Name), r.Status, r.Attempt, csvSafe(r.LastResult)))
		}
		c.Header("Content-Disposition", "attachment; filename=\""+groupID+".csv\"")
		c.Data(http.StatusOK, "text/csv; charset=utf-8", []byte(sb.String()))
	})
}

// =============================================================================
// CSV 解析
// =============================================================================

// parseNumbersCSV 解析号码 CSV：每行 `phone[,name[,remark]]`，首行可为表头。
// 兼容纯号码逐行（无逗号）格式。
func parseNumbersCSV(text string) (rows []pg.NumberRow, bad []string) {
	text = strings.TrimPrefix(text, "\uFEFF") // 去 BOM
	rdr := csv.NewReader(strings.NewReader(text))
	rdr.FieldsPerRecord = -1
	rdr.LazyQuotes = true

	line := 0
	for {
		rec, err := rdr.Read()
		if err == io.EOF {
			break
		}
		line++
		if err != nil {
			bad = append(bad, fmt.Sprintf("第%d行: %v", line, err))
			continue
		}
		if len(rec) == 0 {
			continue
		}
		phone := normalizePhone(rec[0])
		// 首行表头：非纯数字则跳过
		if line == 1 && !isPhoneLike(phone) {
			continue
		}
		if !isPhoneLike(phone) {
			bad = append(bad, fmt.Sprintf("第%d行: 非法号码 %q", line, rec[0]))
			continue
		}
		name := ""
		if len(rec) > 1 {
			name = strings.TrimSpace(rec[1])
		}
		rows = append(rows, pg.NumberRow{Phone: phone, Name: name})
	}
	return rows, bad
}

// normalizePhone 去空格/横线/+86 前缀
func normalizePhone(s string) string {
	s = strings.TrimSpace(s)
	s = strings.ReplaceAll(s, " ", "")
	s = strings.ReplaceAll(s, "-", "")
	s = strings.TrimPrefix(s, "+86")
	s = strings.TrimPrefix(s, "0086")
	return s
}

// isPhoneLike 纯数字 5~20 位（兼容手机号与固话）
func isPhoneLike(s string) bool {
	if len(s) < 5 || len(s) > 20 {
		return false
	}
	for i := 0; i < len(s); i++ {
		if s[i] < '0' || s[i] > '9' {
			return false
		}
	}
	return true
}

// csvSafe 转义 CSV 字段中的逗号/引号
func csvSafe(s string) string {
	if strings.ContainsAny(s, ",\"\n") {
		return `"` + strings.ReplaceAll(s, `"`, `""`) + `"`
	}
	return s
}

func head(list []string, n int) []string {
	if len(list) <= n {
		return list
	}
	return list[:n]
}
