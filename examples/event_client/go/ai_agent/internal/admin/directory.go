// Package admin — NSBC 分机 / 座席组目录（REQ-AI-DIRECTORY-001）
//
// 转人工节点原来只能手敲 dest（例如 config 里写了不存在的 sales_team），
// 运行期被 C 侧当成同名分机静默 REFER 出去。这里把 NSBC 控制台的
// 「分机管理（extensions）」与「分机队列（queues，= 座席组）」同步成
// ai_agent 本地只读目录，供：
//
//	GET  /admin/v1/tenants/:tid/directory/extensions      — 编辑器候选（分机）
//	GET  /admin/v1/tenants/:tid/directory/agent-groups    — 编辑器候选（座席组）
//	POST /admin/v1/tenants/:tid/directory/sync            — 立即同步
//	GET  /admin/v1/tenants/:tid/directory/status          — 同步时效 / 错误
//	GET  /admin/v1/tenants/:tid/directory/validate        — 存量脏目标体检
//
// 数据来源：nsbc-web /ext/v1/extensions、/ext/v1/queues（ext_key 鉴权）。
// 依赖环境变量：NSBC_BASE、NSBC_EXT_KEY（与呼入路由同步共用）、NSBC_TENANT_ID（默认 1）。
package admin

import (
	"context"
	"encoding/json"
	"log/slog"
	"net/http"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/nsbc"
	"event_client/ai_agent/internal/pg"
)

// directorySyncInterval — 定时同步间隔。只影响编辑器候选与保存软校验的时效，
// 运行期转接始终以 C 侧为准，所以不需要更激进的频率。
const directorySyncInterval = 5 * time.Minute

// DirectorySync — 目录同步器（admin.NewRouter 内创建并起常驻 goroutine）
type DirectorySync struct {
	pool *pgxpool.Pool
	repo *pg.DirectoryRepo
	mu   sync.Mutex // 串行化同步，避免手动 + 定时并发写同一租户
}

// NewDirectoryRoutes 注册目录相关路由，返回同步器供后台定时任务使用
func NewDirectoryRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool) *DirectorySync {
	d := &DirectorySync{pool: pool, repo: pg.NewDirectoryRepo(pool)}

	g := protected.Group("/admin/v1/tenants/:tenant_id/directory")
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

	// -------- 分机目录（本地缓存） --------
	g.GET("/extensions", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		items, err := d.repo.ListExtensions(c.Request.Context(), tenantID,
			c.Query("keyword"), c.Query("enabled") == "true")
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": items, "total": len(items)})
	})

	// -------- 座席组目录（本地缓存） --------
	g.GET("/agent-groups", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		items, err := d.repo.ListGroups(c.Request.Context(), tenantID,
			c.Query("keyword"), c.Query("enabled") == "true")
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": items, "total": len(items)})
	})

	// -------- 立即同步 --------
	g.POST("/sync", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		res, err := d.SyncTenant(c.Request.Context(), tenantID)
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": err.Error(), "result": res})
			return
		}
		c.JSON(http.StatusOK, gin.H{"result": res})
	})

	// -------- 同步状态 --------
	g.GET("/status", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		st, err := d.repo.SyncStatus(c.Request.Context(), tenantID)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"status": st})
	})

	// -------- 存量脏目标体检 --------
	g.GET("/validate", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		items, err := d.ValidateTransferTargets(c.Request.Context(), tenantID)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": items, "total": len(items)})
	})

	return d
}

// DirectorySyncResult — 一次同步的结果（页面展示用）
type DirectorySyncResult struct {
	TenantID   string    `json:"tenant_id"`
	Extensions int       `json:"extensions"`
	Groups     int       `json:"groups"`
	SyncedAt   time.Time `json:"synced_at"`
}

// SyncTenant 从 NSBC 拉一次目录并整体替换本地快照。
// 失败时保留旧缓存（Replace 是事务，失败即回滚），只写 last_error。
func (d *DirectorySync) SyncTenant(ctx context.Context, tenantID string) (*DirectorySyncResult, error) {
	client, err := newNsbcClient()
	if err != nil {
		_ = d.repo.SetSyncResult(ctx, tenantID, 0, 0, err.Error())
		return nil, err
	}
	nsbcTenantID := nsbcTenantIDFromEnv()

	d.mu.Lock()
	defer d.mu.Unlock()

	exts, err := client.ListExtensions(ctx, nsbcTenantID)
	if err != nil {
		_ = d.repo.SetSyncResult(ctx, tenantID, 0, 0, nsbcFetchErrText("分机", err))
		return nil, err
	}
	groups, err := client.ListQueues(ctx, nsbcTenantID)
	if err != nil {
		_ = d.repo.SetSyncResult(ctx, tenantID, 0, 0, nsbcFetchErrText("座席组", err))
		return nil, err
	}

	pgExts := make([]pg.NsbcExtension, 0, len(exts))
	for _, e := range exts {
		pgExts = append(pgExts, pg.NsbcExtension{
			Extension:   e.Extension,
			Realm:       e.Realm,
			Enabled:     e.Enabled,
			ExtType:     e.ExtType,
			Clip:        e.Clip,
			Description: e.Description,
		})
	}
	pgGroups := make([]pg.NsbcAgentGroup, 0, len(groups))
	for _, g := range groups {
		members := make([]pg.NsbcGroupMember, 0, len(g.Members))
		for _, m := range g.Members {
			members = append(members, pg.NsbcGroupMember{
				Extension: m.Extension,
				Weight:    m.Weight,
				Enabled:   m.Enabled,
			})
		}
		pgGroups = append(pgGroups, pg.NsbcAgentGroup{
			Name:         g.Name,
			Enabled:      g.Enabled,
			RingStrategy: g.RingStrategy,
			MaxWaitSec:   g.MaxWaitSec,
			WrapTimeS:    g.WrapTimeS,
			RequireSkill: g.RequireSkill,
			Overflow:     g.Overflow,
			MohSound:     g.MohSound,
			Description:  g.Description,
			Members:      members,
		})
	}

	if err := d.repo.Replace(ctx, tenantID, nsbcTenantID, pgExts, pgGroups); err != nil {
		_ = d.repo.SetSyncResult(ctx, tenantID, 0, 0, err.Error())
		return nil, err
	}
	_ = d.repo.SetSyncResult(ctx, tenantID, len(pgExts), len(pgGroups), "")

	res := &DirectorySyncResult{
		TenantID:   tenantID,
		Extensions: len(pgExts),
		Groups:     len(pgGroups),
		SyncedAt:   time.Now(),
	}
	slog.Info("nsbc directory synced",
		"tenant", tenantID, "extensions", res.Extensions, "groups", res.Groups)
	return res, nil
}

// ValidateTransferTargets 扫描本租户所有话术节点的转人工目标，
// 列出在 NSBC 目录里找不到的条目（如已删除的 sales_team）。
// 只报告，不改数据 —— 修正走话术编辑器。
func (d *DirectorySync) ValidateTransferTargets(ctx context.Context, tenantID string) ([]map[string]any, error) {
	rows, err := d.pool.Query(ctx,
		`SELECT t.template_id, t.name, n.node_key, n.name, n.action_json
		   FROM flow_nodes n
		   JOIN flow_templates t ON t.template_id = n.template_id
		  WHERE t.tenant_id = $1
		    AND t.deleted_at IS NULL
		    AND n.action_json->>'type' IN ('transfer', 'seat_group')
		  ORDER BY t.template_id, n.node_key`, tenantID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()

	// 目录先取成集合，避免逐节点查库
	extSet := map[string]bool{}
	grpSet := map[string]bool{}
	if exts, err := d.repo.ListExtensions(ctx, tenantID, "", false); err == nil {
		for _, e := range exts {
			extSet[e.Extension] = true
		}
	}
	if grps, err := d.repo.ListGroups(ctx, tenantID, "", false); err == nil {
		for _, g := range grps {
			grpSet[g.Name] = true
		}
	}

	out := []map[string]any{}
	for rows.Next() {
		var templateID int64
		var templateName, nodeKey, nodeName string
		var raw []byte
		if err := rows.Scan(&templateID, &templateName, &nodeKey, &nodeName, &raw); err != nil {
			return nil, err
		}
		var action map[string]any
		_ = json.Unmarshal(raw, &action)
		actionType, _ := action["type"].(string)
		kind, _ := action["dest_kind"].(string)
		dest, _ := action["dest"].(string)
		if dest == "" {
			// 未配 dest → 走 AI Backend 默认目标，本体检不覆盖（默认目标由 NSBC 侧配置）
			continue
		}
		if kind == "" {
			if actionType == "seat_group" {
				kind = nsbc.TransferKindGroup
			} else {
				kind, _ = nsbc.ParseTransferDest(dest)
			}
		}

		normalized, rerr := nsbc.ResolveTransferDest(kind, dest, "")
		ok := true
		reason := ""
		switch {
		case rerr != nil:
			ok, reason = false, rerr.Error()
		case strings.HasPrefix(normalized, "queue:"):
			name := strings.TrimPrefix(normalized, "queue:")
			if !grpSet[name] {
				ok, reason = false, "NSBC 中不存在该座席组（分机队列）"
			}
		case kind == nsbc.TransferKindManual:
			// 手工 SIP URI 不做存在性校验
		default:
			if !extSet[strings.TrimPrefix(normalized, "extension:")] {
				ok, reason = false, "NSBC 中不存在该分机"
			}
		}
		if ok {
			continue
		}
		out = append(out, map[string]any{
			"template_id":   templateID,
			"template_name": templateName,
			"node_key":      nodeKey,
			"node_name":     nodeName,
			"action_type":   actionType,
			"dest_kind":     kind,
			"dest":          dest,
			"reason":        reason,
		})
	}
	if err := rows.Err(); err != nil {
		return nil, err
	}
	return out, nil
}

// Run 常驻：启动时同步一次，之后每 directorySyncInterval 同步一次所有租户。
// 失败只记日志，不影响通话与其它后台任务。
func (d *DirectorySync) Run(ctx context.Context) {
	timer := time.NewTimer(10 * time.Second) // 让 admin 其它初始化先完成
	defer timer.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-timer.C:
			d.syncAllTenants(ctx)
			timer.Reset(directorySyncInterval)
		}
	}
}

func (d *DirectorySync) syncAllTenants(ctx context.Context) {
	rows, err := d.pool.Query(ctx, `SELECT tenant_id FROM tenants WHERE enabled = TRUE`)
	if err != nil {
		slog.Warn("directory sync: list tenants failed", "error", err)
		return
	}
	var ids []string
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err == nil {
			ids = append(ids, id)
		}
	}
	rows.Close()

	for _, id := range ids {
		if _, err := d.SyncTenant(ctx, id); err != nil {
			slog.Warn("directory sync failed", "tenant", id, "error", err)
			continue
		}
	}
}

// nsbcFetchErrText 目录同步失败文案：带上实际使用的 NSBC_BASE，
// 并对「连接被拒绝」这类错误给出可操作提示（nsbc-web 没起 / 端口不符）。
// 说明：目录同步本身有自动重试（启动后每 5 分钟一次），上游恢复后会自行补齐，无需手工干预。
func nsbcFetchErrText(what string, err error) string {
	base := strings.TrimRight(os.Getenv("NSBC_BASE"), "/")
	msg := "拉取 NSBC " + what + "失败"
	if base != "" {
		msg += "（NSBC_BASE=" + base + "）"
	}
	msg += ": " + err.Error()
	if strings.Contains(err.Error(), "connection refused") || strings.Contains(err.Error(), "connect: ") {
		msg += "；目标端口没有服务在监听，请确认 nsbc-web 已启动（conf/nsbc.yaml 中 web.bind），恢复后系统会在 5 分钟内自动重连同步"
	}
	return msg
}

// nsbcTenantIDFromEnv — NSBC 侧租户 id（与 linegroup.go / route.go 保持一致）
//
// 优先 config.ini [nsbc] tenant_id；未配时回落到环境变量，最后默认 1。
func nsbcTenantIDFromEnv() int64 {
	if nsbcAccess.tenantID > 0 {
		return nsbcAccess.tenantID
	}
	if v, err := strconv.ParseInt(os.Getenv("NSBC_TENANT_ID"), 10, 64); err == nil && v > 0 {
		return v
	}
	return 1
}
