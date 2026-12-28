// Package admin — 话术模板专用 API（M1）
//
// 通用 CRUD 只能按单表操作（flow_templates / flow_nodes / ...），
// 但话术编辑器需要"整棵树"的读写 + 发布 + 校验 + YAML 导入导出。
// 本文件提供租户级专用端点：
//
//	GET    /admin/v1/tenants/:tenant_id/flow/templates             — 列表（分页/状态筛选）
//	POST   /admin/v1/tenants/:tenant_id/flow/templates             — 新建（body=整棵树）
//	GET    /admin/v1/tenants/:tenant_id/flow/templates/:id         — 详情树
//	PUT    /admin/v1/tenants/:tenant_id/flow/templates/:id         — 全量保存
//	DELETE /admin/v1/tenants/:tenant_id/flow/templates/:id         — 软删除
//	POST   /admin/v1/tenants/:tenant_id/flow/templates/:id/publish — 发布（version+1）
//	POST   /admin/v1/tenants/:tenant_id/flow/templates/:id/validate— 校验（V1-V9）
//	POST   /admin/v1/tenants/:tenant_id/flow/templates/:id/clone   — 复制
//	GET    /admin/v1/tenants/:tenant_id/flow/templates/:id/export  — 导出 YAML
//	POST   /admin/v1/tenants/:tenant_id/flow/import                — 导入 YAML（新建）
package admin

import (
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"
	"gopkg.in/yaml.v3"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
)

// 关键词正则在保存校验与对话模拟里都会被反复使用；
// 单节点可配置上万条关键词，逐次 regexp.Compile 会成为瓶颈，故做进程内缓存。
var (
	reCacheMu sync.RWMutex
	reCache   = make(map[string]*regexp.Regexp, 4096)
)

// normalizeKeyRegex 把「话术里习惯写的通配」翻译成正则：
//   - `*`        → `.*`        任意内容（公共问答节点常用）
//   - `*客服*`   → `.*客服.*`  包含匹配
//
// 已经是合法正则的写法保持原样。
func normalizeKeyRegex(p string) string {
	s := strings.TrimSpace(p)
	if s == "" {
		return s
	}
	if s == "*" {
		return ".*"
	}
	if strings.Contains(s, "*") && !strings.Contains(s, ".*") {
		if _, err := regexp.Compile("(?i)" + s); err != nil {
			return strings.ReplaceAll(s, "*", ".*")
		}
	}
	return s
}

/** cachedRegexp 编译并缓存大小写不敏感的正则（按 pattern 去重） */
func cachedRegexp(pattern string) (*regexp.Regexp, error) {
	norm := normalizeKeyRegex(pattern)
	reCacheMu.RLock()
	if re, ok := reCache[norm]; ok {
		reCacheMu.RUnlock()
		return re, nil
	}
	reCacheMu.RUnlock()
	re, err := regexp.Compile("(?i)" + norm)
	if err != nil {
		return nil, err
	}
	reCacheMu.Lock()
	// 防御性上限：极端情况下清空重建，避免无界增长
	if len(reCache) > 200000 {
		reCache = make(map[string]*regexp.Regexp, 4096)
	}
	reCache[norm] = re
	reCacheMu.Unlock()
	return re, nil
}

// NewFlowRoutes 注册话术模板专用路由（挂在 protected 组上，内部再建租户组）
func NewFlowRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool) {
	repo := pg.NewFlowRepo(pool)

	g := protected.Group("/admin/v1/tenants/:tenant_id/flow")
	g.Use(TenantMiddleware())
	// 写操作需 tenant_admin / super_admin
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
	g.GET("/templates", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		page, _ := strconv.Atoi(c.Query("page"))
		size, _ := strconv.Atoi(c.Query("page_size"))
		status := c.Query("status")
		res, err := repo.ListTemplates(c.Request.Context(), tenantID, status, page, size)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, res)
	})

	// -------- 新建（整棵树） --------
	g.POST("/templates", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		var tree pg.FlowTemplateTree
		if err := c.ShouldBindJSON(&tree); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		tree.Template.TemplateID = 0 // 新建忽略前端传入的 id
		tree.Template.TenantID = tenantID
		// 模板继承：父模板必须存在且属于本租户；entry 可继承自父模板
		skipValidate := false
		if tree.Template.RootID > 0 {
			parent, perr := repo.LoadTree(c.Request.Context(), tenantID, tree.Template.RootID)
			if perr != nil {
				c.JSON(http.StatusBadRequest, gin.H{"error": "父模板不存在或不属于本租户"})
				return
			}
			if tree.Template.EntryNode == "" {
				tree.Template.EntryNode = parent.Template.EntryNode
			}
			if len(tree.Nodes) == 0 {
				skipValidate = true // 纯继承模板：节点全部来自父模板
			}
		}
		if !skipValidate {
			if errs := ValidateFlowTree(&tree); len(errs) > 0 {
				// 只把 ERROR 级别当校验失败返回 400；WARN 级别（如「没有终止节点」）仅提示不阻塞创建
				hasErr := false
				for _, e := range errs {
					if e.Level == "ERROR" {
						hasErr = true
						break
					}
				}
				if hasErr {
					c.JSON(http.StatusBadRequest, gin.H{"error": "validation failed", "details": errs})
					return
				}
			}
		}
		id, err := repo.SaveTree(c.Request.Context(), tenantID, &tree)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		tree.Template.TemplateID = id
		c.JSON(http.StatusOK, tree)
	})

	// -------- 详情树 --------
	g.GET("/templates/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		tree, err := repo.LoadTree(c.Request.Context(), tenantID, id)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		c.JSON(http.StatusOK, tree)
	})

	// -------- 全量保存 --------
	g.PUT("/templates/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		var tree pg.FlowTemplateTree
		if err := c.ShouldBindJSON(&tree); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		tree.Template.TemplateID = id // 以 URL 为准
		tree.Template.TenantID = tenantID
		// 只把 ERROR 级别当校验失败；WARN（如「没有终止节点」）仅提示，不阻塞保存草稿
		if errs := ValidateFlowTree(&tree); len(errs) > 0 {
			hasErr := false
			for _, e := range errs {
				if e.Level == "ERROR" {
					hasErr = true
					break
				}
			}
			if hasErr {
				c.JSON(http.StatusBadRequest, gin.H{"error": "validation failed", "details": errs})
				return
			}
		}
		if _, err := repo.SaveTree(c.Request.Context(), tenantID, &tree); err != nil {
			writeFlowErr(c, err)
			return
		}
		// 保存后重新加载，返回带真实 node_id / content_id / key_id 的树
		saved, err := repo.LoadTree(c.Request.Context(), tenantID, id)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		c.JSON(http.StatusOK, saved)
	})

	// -------- 软删除 --------
	g.DELETE("/templates/:id", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		if err := repo.SoftDelete(c.Request.Context(), tenantID, id); err != nil {
			writeFlowErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"status": "deleted", "template_id": id})
	})

	// -------- 发布 --------
	g.POST("/templates/:id/publish", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		// 发布前校验：只有 ERROR 阻断；WARN（如缺少终止节点）作为提醒返回
		tree, err := repo.LoadTree(c.Request.Context(), tenantID, id)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		errs := ValidateFlowTree(tree)
		// 发布时：草稿阶段放行的「空 TTS 台词」WARN 升级为阻断（发布前必须补台词）
		var hard []FlowValidationError
		for _, e := range errs {
			if e.Level == "ERROR" {
				hard = append(hard, e)
			} else if e.Code == "V4" && strings.Contains(e.Message, "TTS 内容为空") {
				hard = append(hard, FlowValidationError{Code: "V4", Level: "ERROR", NodeKey: e.NodeKey, Message: "发布前 TTS 内容不能为空: " + e.NodeKey})
			}
		}
		if len(hard) > 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "validation failed", "details": hard})
			return
		}
		if err := repo.SetStatus(c.Request.Context(), tenantID, id, "published", true); err != nil {
			writeFlowErr(c, err)
			return
		}
		c.JSON(http.StatusOK, gin.H{"status": "published", "template_id": id, "warnings": errs})
	})

	// -------- 校验（不落库） --------
	g.POST("/templates/:id/validate", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		tree, err := repo.LoadTree(c.Request.Context(), tenantID, id)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		errs := ValidateFlowTree(tree)
		c.JSON(http.StatusOK, gin.H{"ok": len(errs) == 0, "errors": errs})
	})

	// -------- 对话模拟（单步；前端维护当前节点支持多轮） --------
	g.POST("/templates/:id/simulate", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		var req struct {
			Input   string `json:"input"`
			NodeKey string `json:"node_key"`
		}
		_ = c.ShouldBindJSON(&req)
		tree, err := repo.LoadTree(c.Request.Context(), tenantID, id)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		c.JSON(http.StatusOK, simulateStep(tree, req.NodeKey, req.Input))
	})

	// -------- 复制 --------
	g.POST("/templates/:id/clone", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		src, err := repo.LoadTree(c.Request.Context(), tenantID, id)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		cp := *src
		cp.Template.TemplateID = 0
		cp.Template.TenantID = tenantID
		cp.Template.Name = cp.Template.Name + "_copy"
		cp.Template.Status = "draft"
		cp.Template.Version = 1
		// 清掉子行主键，强制重插
		for i := range cp.Nodes {
			cp.Nodes[i].NodeID = 0
			for j := range cp.Nodes[i].Contents {
				cp.Nodes[i].Contents[j].ContentID = 0
				cp.Nodes[i].Contents[j].NodeID = 0
			}
			for j := range cp.Nodes[i].Keys {
				cp.Nodes[i].Keys[j].KeyID = 0
				cp.Nodes[i].Keys[j].NodeID = 0
			}
		}
		newID, err := repo.SaveTree(c.Request.Context(), tenantID, &cp)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"template_id": newID, "name": cp.Template.Name})
	})

	// -------- 导出 YAML --------
	// 默认输出「运行时格式」（可直接用于 ai_agent --flow xxx.yaml）
	// ?raw=1 输出「DB 树格式」（用于备份/迁移到另一实例再导入）
	g.GET("/templates/:id/export", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		id, ok := parseFlowID(c)
		if !ok {
			return
		}
		tree, err := repo.LoadTree(c.Request.Context(), tenantID, id)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		var out []byte
		suffix := ".runtime.yaml"
		if c.Query("raw") == "1" {
			out, err = yaml.Marshal(tree)
			suffix = ".yaml"
		} else {
			out, err = treeToRuntimeYAML(tree)
		}
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": "marshal yaml: " + err.Error()})
			return
		}
		fname := sanitizeFilename(tree.Template.Name) + suffix
		c.Header("Content-Disposition", "attachment; filename=\""+fname+"\"")
		c.Data(http.StatusOK, "application/x-yaml; charset=utf-8", out)
	})

	// -------- 导入 YAML（新建） --------
	g.POST("/import", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		body, err := io.ReadAll(c.Request.Body)
		if err != nil || len(body) == 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "empty body"})
			return
		}
		var tree pg.FlowTemplateTree
		if err := yaml.Unmarshal(body, &tree); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid yaml: " + err.Error()})
			return
		}
		tree.Template.TemplateID = 0
		tree.Template.TenantID = tenantID
		if tree.Template.Status == "" || tree.Template.Status == "published" {
			tree.Template.Status = "draft" // 导入一律先落地为草稿
		}
		if tree.Template.Name == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "template.name is required"})
			return
		}
		for i := range tree.Nodes {
			tree.Nodes[i].NodeID = 0
			for j := range tree.Nodes[i].Contents {
				tree.Nodes[i].Contents[j].ContentID = 0
				tree.Nodes[i].Contents[j].NodeID = 0
			}
			for j := range tree.Nodes[i].Keys {
				tree.Nodes[i].Keys[j].KeyID = 0
				tree.Nodes[i].Keys[j].NodeID = 0
			}
		}
		if errs := ValidateFlowTree(&tree); len(errs) > 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "validation failed", "details": errs})
			return
		}
		newID, err := repo.SaveTree(c.Request.Context(), tenantID, &tree)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"template_id": newID, "name": tree.Template.Name, "nodes": len(tree.Nodes)})
	})

	// -------- 上传录音文件（audio_file 段用） --------
	// 保存到 SOUNDS_DIR（默认 ./sounds），返回可写入 audio_path 的路径。
	// 支持 wav（PCM）/ pcm；mp3/mp4 需转码，暂不接受。
	g.POST("/upload", func(c *gin.Context) {
		fh, err := c.FormFile("file")
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "missing file field"})
			return
		}
		ext := strings.ToLower(filepath.Ext(fh.Filename))
		if ext != ".wav" && ext != ".pcm" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "仅支持 .wav / .pcm 文件"})
			return
		}
		const maxSize = 20 << 20 // 20MB
		if fh.Size > maxSize {
			c.JSON(http.StatusBadRequest, gin.H{"error": "文件超过 20MB 上限"})
			return
		}
		dir := os.Getenv("SOUNDS_DIR")
		if dir == "" {
			dir = "sounds"
		}
		if err := os.MkdirAll(dir, 0o755); err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": "mkdir: " + err.Error()})
			return
		}
		var rb [4]byte
		_, _ = rand.Read(rb[:])
		name := fmt.Sprintf("%d_%s%s", time.Now().UnixNano(), hex.EncodeToString(rb[:]), ext)
		dst := filepath.Join(dir, name)
		if err := c.SaveUploadedFile(fh, dst); err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": "save: " + err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"path": filepath.ToSlash(dst), "size": fh.Size})
	})
}

// =============================================================================
// 校验：V1-V9（见 flow-and-routing-requirements.md §2.9）
// =============================================================================

// FlowValidationError — 单条校验错误
type FlowValidationError struct {
	Code    string `json:"code"`
	Level   string `json:"level"` // ERROR / WARN
	NodeKey string `json:"node_key,omitempty"`
	Message string `json:"message"`
}

// ValidateFlowTree 校验整棵树，返回错误/警告列表（ERROR 阻止发布）
func ValidateFlowTree(tree *pg.FlowTemplateTree) []FlowValidationError {
	var errs []FlowValidationError
	if tree == nil || len(tree.Nodes) == 0 {
		return []FlowValidationError{{Code: "V0", Level: "ERROR", Message: "话术没有任何节点"}}
	}

	// 建立 node_key 索引
	keys := make(map[string]*pg.FlowNodeTree, len(tree.Nodes))
	for i := range tree.Nodes {
		n := &tree.Nodes[i]
		if n.NodeKey == "" {
			errs = append(errs, FlowValidationError{Code: "V0", Level: "ERROR", Message: "存在缺少 node_key 的节点"})
			continue
		}
		if _, dup := keys[n.NodeKey]; dup {
			errs = append(errs, FlowValidationError{Code: "V0", Level: "ERROR", NodeKey: n.NodeKey, Message: "node_key 重复"})
		}
		keys[n.NodeKey] = n
	}

	// V1 entry 存在
	entry := tree.Template.EntryNode
	if entry == "" {
		entry = "node_0"
	}
	if _, ok := keys[entry]; !ok {
		errs = append(errs, FlowValidationError{Code: "V1", Level: "ERROR", NodeKey: entry, Message: "入口节点不存在"})
	}

	// 逐节点校验
	hasTerminal := false
	for i := range tree.Nodes {
		n := &tree.Nodes[i]

		// V2 goto 目标存在；V3 正则合法
		for _, k := range n.Keys {
			if k.MatchRe == "" {
				errs = append(errs, FlowValidationError{Code: "V3", Level: "ERROR", NodeKey: n.NodeKey, Message: "关键词匹配正则为空"})
			} else if _, err := cachedRegexp(k.MatchRe); err != nil {
				errs = append(errs, FlowValidationError{Code: "V3", Level: "ERROR", NodeKey: n.NodeKey, Message: "非法正则: " + k.MatchRe})
			}
			if k.GotoKey == "" {
				errs = append(errs, FlowValidationError{Code: "V2", Level: "ERROR", NodeKey: n.NodeKey, Message: "关键词缺少跳转目标"})
			} else if _, ok := keys[k.GotoKey]; !ok {
				errs = append(errs, FlowValidationError{Code: "V2", Level: "ERROR", NodeKey: n.NodeKey, Message: "跳转目标不存在: " + k.GotoKey})
			}
		}

		// action.goto / fallback.after 目标存在
		if tgt := jsonStr(n.ActionJSON, "target"); tgt != "" {
			if _, ok := keys[tgt]; !ok {
				errs = append(errs, FlowValidationError{Code: "V2", Level: "ERROR", NodeKey: n.NodeKey, Message: "action.target 不存在: " + tgt})
			}
		}
		if after := jsonStr(n.FallbackJSON, "after"); after != "" {
			if _, ok := keys[after]; !ok {
				errs = append(errs, FlowValidationError{Code: "V2", Level: "ERROR", NodeKey: n.NodeKey, Message: "fallback.after 不存在: " + after})
			}
		}

		// V4 内容段非空（草稿允许节点先建结构、台词后补；发布时再强制）
		if len(n.Contents) == 0 {
			errs = append(errs, FlowValidationError{Code: "V4", Level: "ERROR", NodeKey: n.NodeKey, Message: "节点没有任何内容段"})
		}
		for _, ct := range n.Contents {
			switch ct.Ctype {
			case "tts_text":
				if ct.Text == "" {
					// 草稿阶段允许空台词（先存节点结构），仅 WARN 提示；发布前需补
					errs = append(errs, FlowValidationError{Code: "V4", Level: "WARN", NodeKey: n.NodeKey, Message: "TTS 内容为空（草稿可先存结构，发布前请补台词）"})
				}
			case "audio_file":
				if ct.AudioPath == "" {
					errs = append(errs, FlowValidationError{Code: "V5", Level: "ERROR", NodeKey: n.NodeKey, Message: "录音文件路径为空"})
				}
			}
		}

		// V6 终止节点（seat_group 是「转座席组」的历史动作，同样是终止动作）
		if at := jsonStr(n.ActionJSON, "type"); at == "hangup" || at == "transfer" || at == "seat_group" {
			hasTerminal = true
		}
	}

	if !hasTerminal {
		errs = append(errs, FlowValidationError{Code: "V6", Level: "WARN", Message: "话术没有任何终止节点（挂断/转人工）"})
	}

	// V7 孤立节点（从 entry BFS 可达性）
	if _, ok := keys[entry]; ok {
		reachable := map[string]bool{}
		queue := []string{entry}

		// 全局兜底节点（globals.silence_list / mismatch_list / global_nodes[].goto）
		// 由运行时静默/不匹配/全局规则触发，不经过 entry 的关键词跳转，
		// 因此不算孤立节点——把它们当作可达起点。
		gj := tree.Template.GlobalsJSON
		for _, s := range strListOf(gj, "silence_list") {
			if s != "" {
				queue = append(queue, s)
			}
		}
		if s := strings.TrimSpace(strOf(gj, "silence")); s != "" {
			queue = append(queue, s)
		}
		for _, s := range strListOf(gj, "mismatch_list") {
			if s != "" {
				queue = append(queue, s)
			}
		}
		if s := strings.TrimSpace(strOf(gj, "mismatch")); s != "" {
			queue = append(queue, s)
		}
		for _, gr := range globalRulesOf(gj) {
			if gr.Goto != "" {
				queue = append(queue, gr.Goto)
			}
		}

		for len(queue) > 0 {
			cur := queue[0]
			queue = queue[1:]
			if reachable[cur] {
				continue
			}
			reachable[cur] = true
			n, ok := keys[cur]
			if !ok {
				continue
			}
			for _, k := range n.Keys {
				if k.GotoKey != "" && !reachable[k.GotoKey] {
					queue = append(queue, k.GotoKey)
				}
			}
			if tgt := jsonStr(n.ActionJSON, "target"); tgt != "" && !reachable[tgt] {
				queue = append(queue, tgt)
			}
			if after := jsonStr(n.FallbackJSON, "after"); after != "" && !reachable[after] {
				queue = append(queue, after)
			}
		}
		for i := range tree.Nodes {
			nk := tree.Nodes[i].NodeKey
			if !reachable[nk] {
				errs = append(errs, FlowValidationError{Code: "V7", Level: "WARN", NodeKey: nk, Message: "节点不可达（孤立节点）"})
			}
		}
	}

	return errs
}

// =============================================================================
// 工具
// =============================================================================

func parseFlowID(c *gin.Context) (int64, bool) {
	id, err := strconv.ParseInt(c.Param("id"), 10, 64)
	if err != nil || id <= 0 {
		c.JSON(http.StatusBadRequest, gin.H{"error": "invalid id"})
		return 0, false
	}
	return id, true
}

func writeFlowErr(c *gin.Context, err error) {
	if errors.Is(err, pg.ErrFlowNotFound) {
		c.JSON(http.StatusNotFound, gin.H{"error": "template not found"})
		return
	}
	c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
}

// =============================================================================
// 对话模拟（flow-and-routing-requirements.md §2.10）
// =============================================================================

// SimResult 单步模拟结果
type SimResult struct {
	From    string `json:"from"`
	To      string `json:"to"`
	Say     string `json:"say"`
	Matched bool   `json:"matched"`
	Keyword string `json:"keyword,omitempty"`
	Intent  string `json:"intent"`
	Action  string `json:"action,omitempty"`
}

// simulateStep 给定当前节点 + 用户输入，返回下一步（无状态，多轮由前端串接）
func simulateStep(tree *pg.FlowTemplateTree, fromKey, input string) SimResult {
	res := SimResult{Intent: "unknown"}
	if tree == nil || len(tree.Nodes) == 0 {
		return res
	}
	byKey := make(map[string]*pg.FlowNodeTree, len(tree.Nodes))
	for i := range tree.Nodes {
		byKey[tree.Nodes[i].NodeKey] = &tree.Nodes[i]
	}
	cur := fromKey
	if cur == "" {
		cur = tree.Template.EntryNode
	}
	if cur == "" {
		cur = tree.Nodes[0].NodeKey
	}
	node, ok := byKey[cur]
	if !ok {
		return res
	}
	res.From = cur

	// 初始进入（无输入）→ 展示当前节点内容
	if input == "" {
		res.To = cur
		res.Say = simNodeSay(node)
		res.Intent = node.Scene
		if at := jsonStr(node.ActionJSON, "type"); at != "" {
			res.Action = at
		}
		return res
	}

	// 关键词匹配（同 weight 取先出现的；weight 大者优先）
	bestWeight := -1
	var target *pg.FlowNodeTree
	matchedKw := ""
	for _, k := range node.Keys {
		if k.MatchRe == "" {
			continue
		}
		re, err := cachedRegexp(k.MatchRe)
		if err != nil {
			continue
		}
		if re.MatchString(input) && int(k.Weight) > bestWeight {
			if t, ok := byKey[k.GotoKey]; ok {
				bestWeight = int(k.Weight)
				target = t
				matchedKw = k.MatchRe
			}
		}
	}
	if target != nil {
		res.Matched = true
		res.Keyword = matchedKw
		res.To = target.NodeKey
		res.Say = simNodeSay(target)
		res.Intent = target.Scene
		if at := jsonStr(target.ActionJSON, "type"); at != "" {
			res.Action = at
		}
		return res
	}

	// 未命中 → fallback.after
	if after := jsonStr(node.FallbackJSON, "after"); after != "" {
		if t, ok := byKey[after]; ok {
			res.To = t.NodeKey
			res.Say = simNodeSay(t)
			res.Intent = t.Scene
			return res
		}
	}
	// 重复当前节点
	res.To = cur
	res.Say = simNodeSay(node)
	res.Intent = node.Scene
	return res
}

// simNodeSay 拼出节点的可读内容（TTS 文本 + 录音标记）
func simNodeSay(n *pg.FlowNodeTree) string {
	var sb strings.Builder
	for _, c := range n.Contents {
		switch c.Ctype {
		case "tts_text":
			if c.Text == "" {
				continue
			}
			if sb.Len() > 0 {
				sb.WriteString("。")
			}
			sb.WriteString(c.Text)
		case "audio_file":
			if c.AudioPath == "" {
				continue
			}
			if sb.Len() > 0 {
				sb.WriteString("。")
			}
			sb.WriteString("🔊" + c.AudioPath)
		}
	}
	return sb.String()
}

// jsonStr 从 map[string]any 取字符串字段（不存在/类型不符返回空串）
func jsonStr(m map[string]any, key string) string {
	if m == nil {
		return ""
	}
	if v, ok := m[key].(string); ok {
		return v
	}
	return ""
}

// sanitizeFilename 去掉文件名中的危险字符
func sanitizeFilename(name string) string {
	if name == "" {
		return "flow"
	}
	bad := []string{"/", "\\", ":", "*", "?", "\"", "<", ">", "|", " "}
	out := name
	for _, b := range bad {
		out = regexp.MustCompile(regexp.QuoteMeta(b)).ReplaceAllString(out, "_")
	}
	if out == "" {
		out = fmt.Sprintf("flow_%d", len(name))
	}
	return out
}

// =============================================================================
// 运行时格式转换：DB 树 → FlowConfig YAML（main 包 LoadFlowConfig 可直接加载）
//
// 两套格式字段名不同（DB: node_key/ctype/match_re/goto_key；运行时: entry/type/match/goto），
// 这里做映射，让「编辑器导出 → ai_agent --flow」闭环。
// =============================================================================

type rtContent struct {
	Order      int     `yaml:"order"`
	Type       string  `yaml:"type"`
	Text       string  `yaml:"text,omitempty"`
	AudioPath  string  `yaml:"audio_path,omitempty"`
	SpeechRate float64 `yaml:"speech_rate,omitempty"`
}

type rtKey struct {
	Match  string `yaml:"match"`
	Goto   string `yaml:"goto"`
	Weight int    `yaml:"weight,omitempty"`
}

type rtAction struct {
	Type string `yaml:"type"`
	// Dest / DestKind / DestGroup — 转人工目标（分机 / 座席组 / SIP URI）。
	// 缺了 dest_kind / dest_group，编辑器的「座席组」选择往返就丢字段。
	Dest      string `yaml:"dest,omitempty"`
	DestKind  string `yaml:"dest_kind,omitempty"`
	DestGroup string `yaml:"dest_group,omitempty"`
	URL       string `yaml:"url,omitempty"`
	Method    string `yaml:"method,omitempty"`
}

type rtFallback struct {
	RepeatMax int    `yaml:"repeat_max,omitempty"`
	After     string `yaml:"after,omitempty"`
}

type rtNode struct {
	Name           string      `yaml:"name"`
	NodeType       string      `yaml:"node_type,omitempty"`
	Scene          string      `yaml:"scene,omitempty"`
	Mode           string      `yaml:"mode,omitempty"`
	BInterrupt     bool        `yaml:"b_interrupt,omitempty"`
	AdjustKeyword  string      `yaml:"adjust_keyword,omitempty"`
	Say            string      `yaml:"say,omitempty"`
	Contents       []rtContent `yaml:"contents"`
	Keys           []rtKey     `yaml:"keys,omitempty"`
	Action         *rtAction   `yaml:"action,omitempty"`
	Fallback       *rtFallback `yaml:"fallback,omitempty"`
	MinSpeakMs     int         `yaml:"min_speak_ms,omitempty"`
	MinPauseMs     int         `yaml:"min_pause_ms,omitempty"`
	MaxWaitingMs   int         `yaml:"max_waiting_ms,omitempty"`
	MaxRecordingMs int         `yaml:"max_recording_ms,omitempty"`
	Gain           float64     `yaml:"gain,omitempty"`
	Retry          int         `yaml:"retry,omitempty"`
}

type rtGlobals struct {
	Mismatch     string         `yaml:"mismatch,omitempty"`
	Silence      string         `yaml:"silence,omitempty"`
	Public       string         `yaml:"public,omitempty"`
	MismatchList []string       `yaml:"mismatch_list,omitempty"`
	SilenceList  []string       `yaml:"silence_list,omitempty"`
	GlobalNodes  []rtGlobalRule `yaml:"global_nodes,omitempty"`
}

// rtGlobalRule 全局节点规则（价格 / 区域 / 周期…）：按 seq 顺序匹配，命中即跳转
type rtGlobalRule struct {
	Label string `yaml:"label,omitempty"`
	Match string `yaml:"match"`
	Goto  string `yaml:"goto"`
	Seq   int    `yaml:"seq,omitempty"`
}

// rtConverge 逻辑收敛（意图分类服务）配置：关键词全部未命中时调用
type rtConverge struct {
	Enabled    bool    `yaml:"enabled"`
	Endpoint   string  `yaml:"endpoint,omitempty"`
	TimeoutMs  int     `yaml:"timeout_ms,omitempty"`
	MinConfide float64 `yaml:"min_confidence,omitempty"`
}

type rtFlow struct {
	Entry    string            `yaml:"entry"`
	RootID   int64             `yaml:"root_id,omitempty"`
	Nodes    map[string]rtNode `yaml:"nodes"`
	Globals  *rtGlobals        `yaml:"globals,omitempty"`
	Converge *rtConverge       `yaml:"logic_converge,omitempty"`
}

// treeToRuntimeYAML 把 DB 树转成运行时 FlowConfig YAML
func treeToRuntimeYAML(tree *pg.FlowTemplateTree) ([]byte, error) {
	if tree == nil {
		return nil, errors.New("nil tree")
	}
	out := rtFlow{
		Entry:  tree.Template.EntryNode,
		RootID: tree.Template.RootID,
		Nodes:  make(map[string]rtNode, len(tree.Nodes)),
	}
	if out.Entry == "" {
		out.Entry = "node_0"
	}
	// 全局节点（不匹配 / 静音支持多候选：每条候选是一个节点，运行时随机选一条播放）
	gj := tree.Template.GlobalsJSON
	mm := strListOf(gj, "mismatch")
	ss := strListOf(gj, "silence")
	gn := globalRulesOf(gj)
	if len(mm) > 0 || len(ss) > 0 || len(gn) > 0 || strOf(gj, "public") != "" {
		g := &rtGlobals{Public: strOf(gj, "public"), GlobalNodes: gn}
		if len(mm) > 0 {
			g.Mismatch = mm[0]
			if len(mm) > 1 {
				g.MismatchList = mm
			}
		}
		if len(ss) > 0 {
			g.Silence = ss[0]
			if len(ss) > 1 {
				g.SilenceList = ss
			}
		}
		out.Globals = g
	}
	// 逻辑收敛（意图分类服务）：关键词全部未命中时兜底调用
	if boolOf(gj, "logic_converge_enabled") {
		ep := strOf(gj, "logic_converge_endpoint")
		if ep == "" {
			ep = "http://127.0.0.1:18880/classify"
		}
		to := intOf(gj, "logic_converge_timeout_ms")
		if to <= 0 {
			to = 300
		}
		mc := 0.0
		if v, ok := gj["logic_converge_min_confidence"].(float64); ok {
			mc = v
		}
		out.Converge = &rtConverge{Enabled: true, Endpoint: ep, TimeoutMs: to, MinConfide: mc}
	}
	// 节点
	for i := range tree.Nodes {
		n := &tree.Nodes[i]
		rn := rtNode{
			Name:           n.Name,
			NodeType:       n.NodeType,
			Scene:          n.Scene,
			Mode:           n.Mode,
			BInterrupt:     n.BInterrupt,
			AdjustKeyword:  n.AdjustKeyword,
			MinSpeakMs:     int(n.MinSpeakMs),
			MinPauseMs:     int(n.MinPauseMs),
			MaxWaitingMs:   int(n.MaxWaitingMs),
			MaxRecordingMs: int(n.MaxRecordingMs),
			Gain:           n.Gain,
			Retry:          int(n.Retry),
		}
		for _, c := range n.Contents {
			rn.Contents = append(rn.Contents, rtContent{
				Order:      int(c.Seq),
				Type:       c.Ctype,
				Text:       c.Text,
				AudioPath:  c.AudioPath,
				SpeechRate: c.SpeechRate,
			})
			// 兼容旧版：单 tts_text 回填 say
			if c.Ctype == "tts_text" && rn.Say == "" {
				rn.Say = c.Text
			}
		}
		for _, k := range n.Keys {
			rn.Keys = append(rn.Keys, rtKey{Match: normalizeKeyRegex(k.MatchRe), Goto: k.GotoKey, Weight: int(k.Weight)})
		}
		// 动作：仅导出有意义的（next 是默认，省略）
		if at := strOf(n.ActionJSON, "type"); at != "" && at != "next" {
			rn.Action = &rtAction{
				Type:      at,
				Dest:      strOf(n.ActionJSON, "dest"),
				DestKind:  strOf(n.ActionJSON, "dest_kind"),
				DestGroup: strOf(n.ActionJSON, "dest_group"),
				URL:       strOf(n.ActionJSON, "url"),
				Method:    strOf(n.ActionJSON, "method"),
			}
		}
		// 兜底
		if rm := intOf(n.FallbackJSON, "repeat_max"); rm > 0 || strOf(n.FallbackJSON, "after") != "" {
			rn.Fallback = &rtFallback{RepeatMax: rm, After: strOf(n.FallbackJSON, "after")}
		}
		out.Nodes[n.NodeKey] = rn
	}
	return yaml.Marshal(out)
}

// strOf 从 map 取字符串
func strOf(m map[string]any, key string) string {
	if m == nil {
		return ""
	}
	if v, ok := m[key].(string); ok {
		return v
	}
	return ""
}

// strListOf 取字符串列表：兼容历史单值写法（string）与新的多值写法（[]any）
func strListOf(m map[string]any, key string) []string {
	if m == nil {
		return nil
	}
	switch v := m[key].(type) {
	case string:
		if v == "" {
			return nil
		}
		return []string{v}
	case []string:
		return v
	case []any:
		out := make([]string, 0, len(v))
		for _, it := range v {
			if s, ok := it.(string); ok && s != "" {
				out = append(out, s)
			}
		}
		return out
	}
	return nil
}

// globalRulesOf 解析 globals_json.global_nodes（[{label,match,goto,seq}]），按 seq 升序返回；
// 关键词里的 `*` 通配在这里就翻译成正则，运行时直接编译。
func globalRulesOf(m map[string]any) []rtGlobalRule {
	if m == nil {
		return nil
	}
	arr, ok := m["global_nodes"].([]any)
	if !ok {
		return nil
	}
	out := make([]rtGlobalRule, 0, len(arr))
	for _, it := range arr {
		row, ok := it.(map[string]any)
		if !ok {
			continue
		}
		match := strings.TrimSpace(strOf(row, "match"))
		gotoKey := strings.TrimSpace(strOf(row, "goto"))
		if match == "" || gotoKey == "" {
			continue
		}
		// 表格里「启用」关掉的规则不下发，配置保留便于临时停用
		if b, ok := row["enabled"].(bool); ok && !b {
			continue
		}
		out = append(out, rtGlobalRule{
			Label: strOf(row, "label"),
			Match: normalizeKeyRegex(match),
			Goto:  gotoKey,
			Seq:   intOf(row, "seq"),
		})
	}
	sort.SliceStable(out, func(i, j int) bool { return out[i].Seq < out[j].Seq })
	return out
}

// intOf 从 map 取整数（JSONB 反序列化可能是 float64 / int / json.Number）
func intOf(m map[string]any, key string) int {
	if m == nil {
		return 0
	}
	switch v := m[key].(type) {
	case float64:
		return int(v)
	case int:
		return v
	case int64:
		return int(v)
	}
	return 0
}

// boolOf 从 map 取布尔
func boolOf(m map[string]any, key string) bool {
	if m == nil {
		return false
	}
	if v, ok := m[key].(bool); ok {
		return v
	}
	return false
}
