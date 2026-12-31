// Package admin — 话术 AI 调整（基于已有内容改写，不是从零生成）
//
// 端点（基址 /admin/v1/tenants/:tenant_id）：
//
//	POST /flow/adjust — SSE 流式调整（stage / plan / tree / done / error）
//
// 与 /flow/generate 的区别：
//   - 生成：给大纲 → 从零出结构 + 台词
//   - 调整：给「现有话术 + 一条调整要求」→ 只改需要改的节点（台词/关键词/增删节点）
//
// 流程：分析调整方案 → 分批改写目标节点 → 合并回原树 → 校验（只修本次改动的节点）。
// 铁律：调整结果只回到编辑器（未保存草稿），绝不直接发布。
package admin

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"log/slog"
	"net/http"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/provider"
)

// derefStr 解引用可选字符串（空指针按空串处理）
func derefStr(s *string) string {
	if s == nil {
		return ""
	}
	return *s
}

// adjustReq — POST /flow/adjust body
type adjustReq struct {
	TemplateID    int64    `json:"template_id"`  // 优先；为 0 时按 scenario_id 反查
	ScenarioID    string   `json:"scenario_id"`
	Instruction   string   `json:"instruction"`  // 调整要求（必填），如「语气更亲切，价格异议多给一轮」
	Scope         string   `json:"scope"`        // all（整篇）| nodes（指定节点）
	NodeKeys      []string `json:"node_keys"`    // scope=nodes 时的目标节点
	KeepStructure bool     `json:"keep_structure"` // 只改台词，不增删/不改分支
	LLMProfileID  int64    `json:"llm_profile_id"`
	Temperature   float64  `json:"temperature"`
}

// adjustOp — 调整方案里的单个节点动作
type adjustOp struct {
	NodeKey string `json:"node_key"`
	Op      string `json:"op"`     // rewrite | add | remove | keep
	Reason  string `json:"reason"`
}

// adjustPlan — 模型产出的调整方案
type adjustPlan struct {
	Summary string     `json:"summary"`
	Changes []adjustOp `json:"changes"`
}

// NewFlowAdjustRoutes 注册话术 AI 调整路由
func NewFlowAdjustRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool, authSvc *auth.AuthService) {
	if pool == nil {
		return
	}
	repo := pg.NewLLMRepo(pool)
	flowRepo := pg.NewFlowRepo(pool)
	master := resolveLLMMasterKey(authSvc)

	g := protected.Group("/admin/v1/tenants/:tenant_id/flow")
	g.Use(TenantMiddleware())
	g.Use(func(c *gin.Context) {
		if c.Request.Method == http.MethodGet || c.Request.Method == http.MethodHead {
			c.Next()
			return
		}
		requireWriteRole(c)
	})

	g.POST("/adjust", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		var req adjustReq
		if err := c.ShouldBindJSON(&req); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		req.Instruction = strings.TrimSpace(req.Instruction)
		if req.Instruction == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "instruction 必填：请写明要怎么调整（如：语气更亲切、价格异议再给一轮）"})
			return
		}
		if req.LLMProfileID <= 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "llm_profile_id 必填：请先选择模型"})
			return
		}
		profile, err := repo.Get(c.Request.Context(), tenantID, req.LLMProfileID)
		if err != nil {
			writeLLMErr(c, err)
			return
		}
		if !profile.Enabled {
			c.JSON(http.StatusBadRequest, gin.H{"error": "该模型配置已停用"})
			return
		}
		if len(master) == 0 {
			c.JSON(http.StatusServiceUnavailable, gin.H{"error": "llm_master_key_missing"})
			return
		}
		cli, err := llmClientFor(profile, master)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		if n, cerr := repo.CountToday(c.Request.Context(), tenantID); cerr == nil && n >= genDailyLimit {
			c.JSON(http.StatusTooManyRequests, gin.H{"error": "daily_limit_exceeded", "limit": genDailyLimit, "used": n})
			return
		}

		// 定位待调整的话术模板
		templateID := req.TemplateID
		scene := genSceneMeta{}
		if strings.TrimSpace(req.ScenarioID) != "" {
			sc, serr := flowRepo.ScenarioByID(c.Request.Context(), strings.TrimSpace(req.ScenarioID))
			if serr != nil {
				c.JSON(http.StatusInternalServerError, gin.H{"error": serr.Error()})
				return
			}
			if sc == nil || sc.TenantID != tenantID {
				c.JSON(http.StatusNotFound, gin.H{"error": "话术模板（场景）不存在"})
				return
			}
			scene = genSceneMeta{
				DisplayName: derefStr(sc.DisplayName), Name: sc.Name,
				Description: derefStr(sc.Description), Kind: sc.Kind, Mode: sc.Mode,
				BizCategory: derefStr(sc.BizCategory), BizGrade: derefStr(sc.BizGrade),
				Greeting: derefStr(sc.Greeting),
			}
			if templateID <= 0 && sc.FlowTemplateID != nil {
				templateID = *sc.FlowTemplateID
			}
		}
		if templateID <= 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "该话术还没有流程图模板，请先用 AI 生成或手工创建后再调整"})
			return
		}
		tree, err := flowRepo.LoadTree(c.Request.Context(), tenantID, templateID)
		if err != nil {
			writeFlowErr(c, err)
			return
		}
		if len(tree.Nodes) == 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "流程图没有任何节点，无法调整"})
			return
		}
		if scene.DisplayName == "" {
			scene.DisplayName = tree.Template.Name
			scene.Name = tree.Template.Name
			scene.Description = tree.Template.Description
		}

		// SSE 响应头
		h := c.Writer.Header()
		h.Set("Content-Type", "text/event-stream; charset=utf-8")
		h.Set("Cache-Control", "no-cache")
		h.Set("Connection", "keep-alive")
		h.Set("X-Accel-Buffering", "no")
		c.Writer.WriteHeader(http.StatusOK)
		c.Writer.Flush()

		start := time.Now()
		temp := req.Temperature
		if temp <= 0 {
			temp = profile.Temperature
		}
		if temp <= 0 {
			temp = 0.3
		}
		adj := &flowAdjust{
			cli: cli, tenantID: tenantID, req: req, tree: tree, scene: scene,
			temperature: temp, emit: func(ev string, payload any) { sseEmit(c, ev, payload) },
		}
		res, adjErr := adj.run(c.Request.Context())
		costMs := int(time.Since(start).Milliseconds())

		// 审计：与生成共用一张日志表（成本口径一致）
		logRow := pg.GenerationLog{
			TenantID: tenantID, Operator: claimsUsername(c),
			ProfileID:   req.LLMProfileID,
			OutlineHash: adjustHash(templateID, req.Instruction),
			NodeCount:   len(tree.Nodes),
			ErrorCount:  len(res.Errors),
			CostMs:      costMs,
		}
		if adjErr != nil {
			logRow.Detail = truncateRunes(adjErr.Error(), 500)
		} else {
			logRow.Detail = truncateRunes("AI 调整: "+res.Summary, 500)
		}
		logCtx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if lerr := repo.InsertLog(logCtx, &logRow); lerr != nil {
			slog.Warn("insert llm adjust log failed", "err", lerr)
		}

		if adjErr != nil {
			sseEmit(c, "error", gin.H{"stage": "adjust", "message": adjErr.Error(), "log_id": logRow.LogID})
			return
		}
		issues := make([]gin.H, 0, len(res.Errors))
		for _, e := range res.Errors {
			issues = append(issues, gin.H{"code": e.Code, "node_key": e.NodeKey, "message": e.Message})
		}
		sseEmit(c, "done", gin.H{
			"summary": res.Summary, "changes": res.Changes,
			"nodes": len(tree.Nodes), "changed": res.Changed, "added": res.Added, "removed": res.Removed,
			"issues": issues, "cost_ms": costMs, "log_id": logRow.LogID, "template_id": templateID,
		})
	})
}

// adjustHash 调整请求指纹（审计用）
func adjustHash(templateID int64, instruction string) string {
	sum := sha256.Sum256([]byte(fmt.Sprintf("%d|%s", templateID, strings.TrimSpace(instruction))))
	return hex.EncodeToString(sum[:16])
}

// =============================================================================
// 调整主流程
// =============================================================================

// flowAdjust — 一次调整任务的上下文
type flowAdjust struct {
	cli         *provider.OpenAICompatLLM
	tenantID    string
	req         adjustReq
	tree        *pg.FlowTemplateTree
	scene       genSceneMeta
	temperature float64
	emit        func(string, any)
}

// adjustResult — 调整结果摘要
type adjustResult struct {
	Summary string
	Changes []adjustOp
	Changed int
	Added   int
	Removed int
	Errors  []FlowValidationError
}

func (a *flowAdjust) run(ctx context.Context) (*adjustResult, error) {
	stage := func(name, msg string, done, total int) {
		a.emit("stage", gin.H{"stage": name, "done": done, "total": total, "message": msg})
	}

	stage("analyze", "正在分析现有话术与调整要求", 0, 1)
	plan, err := a.analyze(ctx)
	if err != nil {
		return nil, err
	}
	plan = a.normalizePlan(plan)
	stage("analyze", fmt.Sprintf("调整方案完成（%d 个节点有变化）", countNonKeep(plan)), 1, 1)
	a.emit("plan", gin.H{"summary": plan.Summary, "changes": plan.Changes})

	// 分批改写
	targets := opsToRewrite(plan)
	var gens []genNode
	if len(targets) > 0 {
		batches := chunkOps(targets, genBatchSize)
		for i, batch := range batches {
			stage("rewrite", fmt.Sprintf("改写节点 %d/%d", i*genBatchSize+1, len(targets)), i, len(batches))
			nodes, rerr := a.rewriteBatch(ctx, plan, batch)
			if rerr != nil {
				return nil, rerr
			}
			gens = append(gens, nodes...)
		}
	}
	stage("rewrite", fmt.Sprintf("台词改写完成（%d 个节点）", len(gens)), len(targets), len(targets))

	res := &adjustResult{Summary: plan.Summary, Changes: plan.Changes}
	res.Changed, res.Added, res.Removed = a.merge(plan, gens)

	// 校验：只修「本次改动过的节点」，避免老话术的历史问题被顺手重写
	touched := make(map[string]bool, len(plan.Changes))
	for _, c := range plan.Changes {
		if c.Op == "rewrite" || c.Op == "add" {
			touched[c.NodeKey] = true
		}
	}
	stage("repair", "正在校验调整结果", 0, 1)
	res.Errors = a.selfCheck(ctx, touched)
	stage("repair", "校验完成", 1, 1)

	// 调整结果整棵树推给前端做预览
	a.emit("tree", a.tree)
	return res, nil
}

// normalizePlan 清洗方案：去重、丢弃未知节点、结构锁定
func (a *flowAdjust) normalizePlan(plan adjustPlan) adjustPlan {
	known := make(map[string]bool, len(a.tree.Nodes))
	for _, n := range a.tree.Nodes {
		known[n.NodeKey] = true
	}
	only := map[string]bool{}
	for _, k := range a.req.NodeKeys {
		only[sanitizeNodeKey(k)] = true
	}
	scopeNodes := a.req.Scope == "nodes" && len(only) > 0

	seen := make(map[string]bool, len(plan.Changes))
	out := make([]adjustOp, 0, len(plan.Changes))
	added := 0
	for _, c := range plan.Changes {
		key := sanitizeNodeKey(c.NodeKey)
		if key == "" || seen[key] {
			continue
		}
		op := strings.ToLower(strings.TrimSpace(c.Op))
		switch op {
		case "rewrite", "add", "remove", "keep":
		default:
			op = "keep"
		}
		if op == "add" {
			if known[key] {
				op = "rewrite"
			}
			if a.req.KeepStructure {
				continue // 结构锁定：不允许新增
			}
			if added >= 8 {
				continue
			}
			added++
		} else {
			if !known[key] {
				continue // 不存在的节点交给模型幻觉，直接丢弃
			}
			if op == "remove" {
				if a.req.KeepStructure || key == a.tree.Template.EntryNode {
					op = "keep"
				}
			}
			if scopeNodes && !only[key] && op != "keep" {
				op = "keep"
			}
		}
		seen[key] = true
		out = append(out, adjustOp{NodeKey: key, Op: op, Reason: truncateRunes(strings.TrimSpace(c.Reason), 120)})
	}
	// 方案里漏掉的节点按 keep 补齐（让模型知道全貌）
	for _, n := range a.tree.Nodes {
		if !seen[n.NodeKey] {
			out = append(out, adjustOp{NodeKey: n.NodeKey, Op: "keep"})
		}
	}
	summary := strings.TrimSpace(plan.Summary)
	if summary == "" {
		summary = "已按调整要求更新话术"
	}
	return adjustPlan{Summary: truncateRunes(summary, 200), Changes: out}
}

// analyze Stage 1 — 产出调整方案（不改台词）
func (a *flowAdjust) analyze(ctx context.Context) (adjustPlan, error) {
	lockRule := "允许新增/删除节点，但必须保持入口节点存在、非终止节点有至少 1 条关键词分支。"
	if a.req.KeepStructure {
		lockRule = "结构锁定：只允许 rewrite / keep，禁止 add / remove，也不要改关键词的跳转目标。"
	}
	scopeRule := "本次可调整整篇话术。"
	if a.req.Scope == "nodes" && len(a.req.NodeKeys) > 0 {
		scopeRule = "本次只允许调整这些节点：" + strings.Join(a.req.NodeKeys, ", ") + "（其他节点必须标 keep）。"
	}
	system := `你是呼叫中心话术调优顾问。用户会给出「现有话术节点 JSON」和「调整要求」，你要输出调整方案，本阶段不要写台词。

输出格式（严格 JSON，不要 markdown 代码块、不要解释）：
{"summary":"一句话说明本次调整做了什么","changes":[{"node_key":"node_price","op":"rewrite","reason":"价格说明更口语化"}]}

规则：
1. op 只能是 rewrite（改台词/关键词）、add（新增节点）、remove（删除节点）、keep（不动）。
2. node_key 必须来自给定节点清单；新增节点用 node_<语义> 命名（小写英文+下划线），不能与现有重复。
3. 调整要求没涉及的节点一律标 keep，不要滥改。
4. ` + lockRule + `
5. ` + scopeRule + `
6. 只输出 JSON。`
	user := "场景信息：\n" + sceneDesc(a.scene) +
		"\n\n现有话术（节点 JSON，terminal 表示结束通话）：\n" + a.treeJSON(nil) +
		"\n\n调整要求：\n" + a.req.Instruction

	var lastErr error
	for attempt := 0; attempt < 2; attempt++ {
		raw, err := a.callJSON(ctx, system, user)
		if err != nil {
			lastErr = err
			continue
		}
		var plan adjustPlan
		if err := json.Unmarshal([]byte(raw), &plan); err != nil {
			lastErr = fmt.Errorf("调整方案 JSON 解析失败: %v", err)
			user += "\n\n上次输出不是合法 JSON，请严格只输出 JSON 对象。"
			continue
		}
		return plan, nil
	}
	return adjustPlan{}, fmt.Errorf("调整方案生成失败: %v", lastErr)
}

// rewriteBatch Stage 2 — 按方案改写一批节点
func (a *flowAdjust) rewriteBatch(ctx context.Context, plan adjustPlan, batch []adjustOp) ([]genNode, error) {
	system := `你是呼叫中心话术撰写师。按「调整要求」和「调整方案」改写指定节点，输出完整节点 JSON。

输出格式（严格 JSON，不要 markdown 代码块、不要解释）：
{"nodes":[{"node_key":"node_price","name":"说明价格","contents":[{"ctype":"tts_text","text":"..."}],"keys":[{"match_re":"(多少钱|收费|学费)","goto_key":"node_yes"}],"action_json":{},"mode":"barge_in","retry":2}]}

规则：
1. 只输出本批需要改写的节点（op=rewrite 或 add），op=keep 的节点不要输出，node_key 与清单一致。
2. 保留节点原有业务意图，只按调整要求改；不要整段替换成无关内容。
3. 台词口语化、亲切不施压；单节点台词 ≤120 字，单句 ≤40 字；不要表情符号、Markdown、网址。
4. 禁止承诺性表述（保证/包过/稳赚/百分百）；禁止索取身份证号、银行卡号、验证码、密码。
5. keys.match_re 必须是可编译的 Go 正则；goto_key 只能取「节点清单」里已有的 node_key。
6. 非终止节点至少 1 条 keys；终止节点 action_json = {"type":"hangup"}（转人工 {"type":"transfer","dest_kind":"group","dest_group":"queue:default"}），终止节点不要 keys。
7. 只输出 JSON。`

	keys := make([]string, 0, len(a.tree.Nodes))
	terminal := make(map[string]bool, len(a.tree.Nodes))
	for _, n := range a.tree.Nodes {
		keys = append(keys, n.NodeKey)
		at := jsonStr(n.ActionJSON, "type")
		terminal[n.NodeKey] = at == "hangup" || at == "transfer" || at == "seat_group"
	}
	// 新增节点的 key 也是合法的跳转目标（老节点可以指向新增的转人工/挽留节点）
	addOps := make([]adjustOp, 0, 4)
	for _, op := range plan.Changes {
		if op.Op == "add" {
			addOps = append(addOps, op)
			keys = append(keys, op.NodeKey)
		}
	}

	var sb strings.Builder
	sb.WriteString("场景信息：\n")
	sb.WriteString(sceneDesc(a.scene))
	sb.WriteString("\n\n节点清单（goto_key 只能取自这里）：\n")
	for _, n := range a.tree.Nodes {
		sb.WriteString("- " + n.NodeKey + " (" + n.Name + ")")
		if terminal[n.NodeKey] {
			sb.WriteString(" [终止]")
		}
		sb.WriteString("\n")
	}
	for _, op := range addOps {
		sb.WriteString("- " + op.NodeKey + "（新增节点）")
		sb.WriteString("\n")
	}
	sb.WriteString("\n调整要求：\n")
	sb.WriteString(a.req.Instruction)
	sb.WriteString("\n\n调整方案：" + plan.Summary + "\n")
	sb.WriteString("\n本批需要改写的节点：\n")
	only := make(map[string]bool, len(batch))
	for _, op := range batch {
		only[op.NodeKey] = true
	}
	sb.WriteString(a.treeJSON(only))
	for _, op := range batch {
		if op.Op == "add" {
			sb.WriteString("\n新增节点 " + op.NodeKey + " 的要求：" + defaultStr(op.Reason, "按调整要求补齐"))
			if terminal[op.NodeKey] {
				sb.WriteString("（终止节点）")
			}
			sb.WriteString("\n")
		}
	}

	var lastErr error
	for attempt := 0; attempt < 2; attempt++ {
		raw, err := a.callJSON(ctx, system, sb.String())
		if err != nil {
			lastErr = err
			continue
		}
		var blob struct {
			Nodes []genNode `json:"nodes"`
		}
		if err := json.Unmarshal([]byte(raw), &blob); err != nil {
			lastErr = fmt.Errorf("改写结果 JSON 解析失败: %v", err)
			sb.WriteString("\n\n上次输出不是合法 JSON，请严格只输出 JSON 对象。")
			continue
		}
		// 用「现有节点 + 本批新增 key」作为合法跳转集合
		outline := a.outlineFor(keys)
		byKey := make(map[string]genNode, len(blob.Nodes))
		for _, n := range blob.Nodes {
			byKey[sanitizeNodeKey(n.NodeKey)] = sanitizeGenNode(n, outline)
		}
		out := make([]genNode, 0, len(batch))
		for _, op := range batch {
			n, ok := byKey[op.NodeKey]
			if !ok {
				if op.Op == "add" {
					continue // 新增节点没写出来就跳过，不阻塞整次调整
				}
				// rewrite 漏了 → 保留原文（不进 merge）
				continue
			}
			n.NodeKey = op.NodeKey
			out = append(out, n)
		}
		return out, nil
	}
	return nil, fmt.Errorf("台词改写失败: %v", lastErr)
}

// merge 把改写结果合并回原树，返回改动数 / 新增数 / 删除数
func (a *flowAdjust) merge(plan adjustPlan, gens []genNode) (changed, added, removed int) {
	byKey := make(map[string]genNode, len(gens))
	for _, g := range gens {
		byKey[g.NodeKey] = g
	}
	removeKeys := make(map[string]bool, 4)
	for _, c := range plan.Changes {
		if c.Op == "remove" {
			removeKeys[c.NodeKey] = true
		}
	}

	// 1) 改写现有节点
	kept := make([]pg.FlowNodeTree, 0, len(a.tree.Nodes)+8)
	for _, n := range a.tree.Nodes {
		if removeKeys[n.NodeKey] {
			removed++
			continue
		}
		if g, ok := byKey[n.NodeKey]; ok {
			n = applyGenToNode(n, g)
			changed++
		}
		kept = append(kept, n)
	}

	// 2) 新增节点（方案里 op=add 且模型真的写出了台词）
	var maxX int64
	for i := range kept {
		if kept[i].PositionX > maxX {
			maxX = kept[i].PositionX
		}
	}
	for _, c := range plan.Changes {
		if c.Op != "add" {
			continue
		}
		g, ok := byKey[c.NodeKey]
		if !ok || len(g.Contents) == 0 {
			continue
		}
		node := pg.FlowNodeTree{
			FlowNode: pg.FlowNode{
				NodeKey: g.NodeKey, NodeSeq: int64(len(kept)),
				Name:        truncateRunes(defaultStr(g.Name, g.NodeKey), 64),
				Description: truncateRunes(defaultStr(c.Reason, "AI 调整新增"), 200),
				NodeType:    "tts_text", Scene: "unknown",
				Mode:       defaultStr(g.Mode, "barge_in"),
				BInterrupt: true,
				MinSpeakMs: 300, MinPauseMs: 200,
				MaxWaitingMs: 5000, MaxRecordingMs: 15000,
				Gain: 1.0, Retry: int64(defaultInt(g.Retry, 2)),
				ActionJSON:   g.ActionJSON,
				FallbackJSON: map[string]any{},
				PositionX:    maxX + 300,
				PositionY:    int64(100 + len(kept)*140),
			},
		}
		if node.ActionJSON == nil {
			node.ActionJSON = map[string]any{}
		}
		for i, c := range g.Contents {
			node.Contents = append(node.Contents, pg.FlowNodeContent{
				Seq: int64(i + 1), Ctype: "tts_text", Text: c.Text, SpeechRate: 1.0,
			})
		}
		for _, k := range g.Keys {
			node.Keys = append(node.Keys, pg.FlowNodeKey{
				MatchRe: k.MatchRe, GotoKey: k.GotoKey, Weight: int64(k.Weight),
			})
		}
		kept = append(kept, node)
		added++
	}

	// 3) 清掉悬空跳转：指向已删节点 / 模型编造但没写出来的新增节点
	exist := make(map[string]bool, len(kept))
	for i := range kept {
		exist[kept[i].NodeKey] = true
	}
	for i := range kept {
		keys := kept[i].Keys[:0]
		for _, k := range kept[i].Keys {
			if k.GotoKey == "" || !exist[k.GotoKey] {
				continue
			}
			keys = append(keys, k)
		}
		kept[i].Keys = keys
	}
	a.tree.Nodes = kept
	return changed, added, removed
}

// selfCheck 校验 + 只修本次改动节点的自动修复（最多 genRepairRounds 轮）
func (a *flowAdjust) selfCheck(ctx context.Context, touched map[string]bool) []FlowValidationError {
	outline := outlineFromTree(a.tree)
	var final []FlowValidationError
	for round := 0; round <= genRepairRounds; round++ {
		errs := filterTouchedErrors(validateGeneratedTree(a.tree, 0), touched)
		final = errs
		if len(errs) == 0 || round == genRepairRounds {
			break
		}
		// 全是全局错误（如整棵树缺终止节点）时没有可重写的节点，重试无意义
		hasNodeErr := false
		for _, e := range errs {
			if e.NodeKey != "" {
				hasNodeErr = true
				break
			}
		}
		if !hasNodeErr {
			break
		}
		if rerr := a.repair(ctx, outline, errs); rerr != nil {
			break // 修复失败不阻塞：把错误作为提醒返回
		}
		outline = outlineFromTree(a.tree)
	}
	return final
}

// repair 只重写校验失败的节点（复用生成的修复提示词）
func (a *flowAdjust) repair(ctx context.Context, outline []outlineNode, errs []FlowValidationError) error {
	bad := map[string]bool{}
	for _, e := range errs {
		if e.Level == "ERROR" && e.NodeKey != "" {
			bad[e.NodeKey] = true
		}
	}
	if len(bad) == 0 {
		return nil
	}
	target := make([]pg.FlowNodeTree, 0, len(bad))
	for _, n := range a.tree.Nodes {
		if bad[n.NodeKey] {
			target = append(target, n)
		}
	}
	if len(target) == 0 {
		return nil
	}
	cur, _ := json.Marshal(gin.H{"nodes": compactNodes(target)})
	errJSON, _ := json.Marshal(errs)
	names := make([]string, 0, len(outline))
	for _, o := range outline {
		names = append(names, o.NodeKey)
	}
	system := `你是话术 JSON 修复器。只重写给出的节点，其余节点不要输出。
输出格式：{"nodes":[{"node_key":"...","name":"...","contents":[{"ctype":"tts_text","text":"..."}],"keys":[{"match_re":"...","goto_key":"..."}],"action_json":{},"mode":"barge_in","retry":2}]}
规则：
1. 单节点台词 ≤120 字，单句 ≤40 字；
2. 非终止节点至少 1 条 keys，goto_key 必须存在于全局节点清单；
3. match_re 必须是可编译的 Go 正则；
4. 终止节点 action_json = {"type":"hangup"}，不要 keys；
5. 只输出 JSON。`
	user := "全局节点清单：" + strings.Join(names, ", ") +
		"\n\n校验错误：" + string(errJSON) +
		"\n\n需要重写的节点原 JSON：\n" + string(cur)
	raw, err := a.callJSON(ctx, system, user)
	if err != nil {
		return err
	}
	var blob struct {
		Nodes []genNode `json:"nodes"`
	}
	if err := json.Unmarshal([]byte(raw), &blob); err != nil {
		return fmt.Errorf("修复结果 JSON 解析失败: %v", err)
	}
	patched := make(map[string]genNode, len(blob.Nodes))
	for _, n := range blob.Nodes {
		patched[sanitizeNodeKey(n.NodeKey)] = sanitizeGenNode(n, outline)
	}
	for i := range a.tree.Nodes {
		n, ok := patched[a.tree.Nodes[i].NodeKey]
		if !ok {
			continue
		}
		a.tree.Nodes[i] = applyGenToNode(a.tree.Nodes[i], n)
	}
	return nil
}

// =============================================================================
// 工具
// =============================================================================

// callJSON 调一次模型并去掉 markdown 围栏
func (a *flowAdjust) callJSON(ctx context.Context, system, user string) (string, error) {
	raw, err := a.cli.Chat(ctx, system, user, nil, a.temperature)
	if err != nil {
		return "", fmt.Errorf("模型调用失败: %w", err)
	}
	out := extractJSON(raw)
	if out == "" {
		return "", fmt.Errorf("模型没有返回 JSON: %s", truncateRunes(raw, 200))
	}
	return out, nil
}

// treeJSON 现有节点压缩成喂模型的 JSON（only 为空表示全量）
func (a *flowAdjust) treeJSON(only map[string]bool) string {
	nodes := make([]pg.FlowNodeTree, 0, len(a.tree.Nodes))
	for _, n := range a.tree.Nodes {
		if only != nil && !only[n.NodeKey] {
			continue
		}
		nodes = append(nodes, n)
	}
	b, err := json.Marshal(gin.H{"entry_node": a.tree.Template.EntryNode, "nodes": compactNodes(nodes)})
	if err != nil {
		return "{}"
	}
	return string(b)
}

// compactNodes 节点裁剪：只留写话术需要的字段，减少 token
func compactNodes(nodes []pg.FlowNodeTree) []gin.H {
	out := make([]gin.H, 0, len(nodes))
	for _, n := range nodes {
		tts := make([]string, 0, len(n.Contents))
		for _, c := range n.Contents {
			if c.Ctype == "tts_text" && strings.TrimSpace(c.Text) != "" {
				tts = append(tts, c.Text)
			}
		}
		keys := make([]gin.H, 0, len(n.Keys))
		for _, k := range n.Keys {
			keys = append(keys, gin.H{"match_re": k.MatchRe, "goto_key": k.GotoKey})
		}
		at := jsonStr(n.ActionJSON, "type")
		out = append(out, gin.H{
			"node_key": n.NodeKey, "name": n.Name, "description": n.Description,
			"terminal": at == "hangup" || at == "transfer" || at == "seat_group",
			"tts":      tts, "keys": keys, "action": n.ActionJSON,
		})
	}
	return out
}

// applyGenToNode 把模型产出的节点内容写回现有节点（保留位置/兜底/录音等字段）
func applyGenToNode(n pg.FlowNodeTree, g genNode) pg.FlowNodeTree {
	if strings.TrimSpace(g.Name) != "" {
		n.Name = truncateRunes(g.Name, 64)
	}
	n.Contents = n.Contents[:0]
	for i, c := range g.Contents {
		n.Contents = append(n.Contents, pg.FlowNodeContent{
			Seq: int64(i + 1), Ctype: "tts_text", Text: c.Text, SpeechRate: 1.0,
		})
	}
	n.Keys = n.Keys[:0]
	for _, k := range g.Keys {
		n.Keys = append(n.Keys, pg.FlowNodeKey{
			MatchRe: k.MatchRe, GotoKey: k.GotoKey, Weight: int64(k.Weight),
		})
	}
	if g.ActionJSON != nil {
		n.ActionJSON = g.ActionJSON
	}
	if g.Mode != "" {
		n.Mode = g.Mode
	}
	if g.Retry > 0 {
		n.Retry = int64(g.Retry)
	}
	return n
}

// outlineFromTree 从现有树反推大纲结构（修复提示词只需要 key/name/terminal）
func outlineFromTree(tree *pg.FlowTemplateTree) []outlineNode {
	out := make([]outlineNode, 0, len(tree.Nodes))
	for _, n := range tree.Nodes {
		at := jsonStr(n.ActionJSON, "type")
		o := outlineNode{
			NodeKey: n.NodeKey, Name: defaultStr(n.Name, n.NodeKey), Intent: n.Description,
			Terminal: at == "hangup" || at == "transfer" || at == "seat_group",
		}
		for _, k := range n.Keys {
			o.Branches = append(o.Branches, outlineBranch{Label: k.MatchRe, Goto: k.GotoKey})
		}
		out = append(out, o)
	}
	return out
}

// outlineFor 构造只含合法 key 的大纲（清洗模型输出里的 goto_key）
func (a *flowAdjust) outlineFor(keys []string) []outlineNode {
	out := make([]outlineNode, 0, len(keys))
	for _, k := range keys {
		out = append(out, outlineNode{NodeKey: k, Name: k})
	}
	return out
}

// filterTouchedErrors 只保留本次改动节点的 ERROR（全局错误如缺终止节点仍保留）
func filterTouchedErrors(errs []FlowValidationError, touched map[string]bool) []FlowValidationError {
	out := make([]FlowValidationError, 0, len(errs))
	for _, e := range errs {
		if e.Level != "ERROR" {
			continue
		}
		if e.NodeKey != "" && !touched[e.NodeKey] {
			continue
		}
		out = append(out, e)
	}
	return out
}

// opsToRewrite 取出需要模型改写的节点动作
func opsToRewrite(plan adjustPlan) []adjustOp {
	out := make([]adjustOp, 0, len(plan.Changes))
	for _, c := range plan.Changes {
		if c.Op == "rewrite" || c.Op == "add" {
			out = append(out, c)
		}
	}
	return out
}

// chunkOps 按批切分
func chunkOps(in []adjustOp, size int) [][]adjustOp {
	if size <= 0 {
		size = genBatchSize
	}
	out := make([][]adjustOp, 0, (len(in)+size-1)/size)
	for i := 0; i < len(in); i += size {
		j := i + size
		if j > len(in) {
			j = len(in)
		}
		out = append(out, in[i:j])
	}
	return out
}

// countNonKeep 统计方案里真正有变化的节点数
func countNonKeep(plan adjustPlan) int {
	n := 0
	for _, c := range plan.Changes {
		if c.Op != "keep" {
			n++
		}
	}
	return n
}
