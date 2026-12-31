// Package admin — AI 话术生成器（AI话术生成器设计.md §5–§9）
//
// 端点（基址 /admin/v1/tenants/:tenant_id）：
//
//	POST /flow/generate        — SSE 流式生成（stage / outline / tree / done / error）
//	POST /flow/generate/apply  — 落库：创建 scenario + flow_template(draft) + 回填绑定
//
// 生成分两阶段，避免单次直出整棵树超 token / 结构崩：
//
//	Stage 1 结构大纲（1 次调用）：node_key / name / 意图 / 是否终止 / 分支 goto
//	Stage 2 逐批填充（每批 ≤6 节点）：台词 TTS + 关键词正则 + action_json
//	Stage 3 组装 + 校验（ValidateFlowTree + L3 业务规则）
//	Stage 4 自动修复（最多 2 轮，只重写失败节点）
//
// 铁律：生成结果一律 draft，不允许 AI 直接 publish。
package admin

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"log/slog"
	"net/http"
	"regexp"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/provider"
)

const (
	// genDailyLimit — 单租户每日生成次数上限（成本控制，超限 429）
	genDailyLimit = 50
	// genBatchSize — 单批填充节点数（每批 ≤8，兼顾延迟与 token）
	genBatchSize = 6
	// genRepairRounds — 校验失败后自动修复轮数
	genRepairRounds = 2
	// genMaxTTSTextRunes — 单节点 TTS 上限（流式 TTS underrun 实测阈值）
	genMaxTTSTextRunes = 120
	// genMaxSentenceRunes — 单句上限（口语化）
	genMaxSentenceRunes = 40
)

// =============================================================================
// 入站结构
// =============================================================================

// genSceneMeta — 场景元数据（既是生成输入，也是落库字段）
type genSceneMeta struct {
	DisplayName string `json:"display_name"`
	Name        string `json:"name"`
	Description string `json:"description"`
	Kind        string `json:"kind"`
	Mode        string `json:"mode"`
	BizCategory string `json:"biz_category"`
	BizGrade    string `json:"biz_grade"`
	Greeting    string `json:"greeting"`
}

// generateReq — POST /flow/generate body
type generateReq struct {
	Scene        genSceneMeta `json:"scene"`
	Outline      string       `json:"outline"`
	Preset       string       `json:"preset"`
	Constraints  string       `json:"constraints"`
	LLMProfileID int64        `json:"llm_profile_id"`
	Temperature  float64      `json:"temperature"`
	MaxNodes     int          `json:"max_nodes"`
	// FallbackCount — 不匹配 / 静音各生成几条候选（运行时随机选一条播放），默认 3
	FallbackCount int `json:"fallback_count"`
	// NoFallback — true 表示不生成全局兜底节点（默认生成）
	NoFallback bool `json:"no_fallback"`
}

// fallbackCount 兜底候选条数（2~5，默认 3：一条太机械，太多显啰嗦）
func (r generateReq) fallbackCount() int {
	n := r.FallbackCount
	if n <= 0 {
		n = 3
	}
	if n < 2 {
		n = 2
	}
	if n > 5 {
		n = 5
	}
	return n
}

// applyReq — POST /flow/generate/apply body
type applyReq struct {
	ScenarioID   string              `json:"scenario_id"` // 可选：已有场景则只回填绑定
	Scene        genSceneMeta        `json:"scene"`
	Tree         pg.FlowTemplateTree `json:"tree"`
	LLMProfileID int64               `json:"llm_profile_id"`
	LogID        int64               `json:"log_id"`
}

// =============================================================================
// 约束预设（§4.2）：把行业话术的隐含规范固化下来
// =============================================================================

var genPresets = map[string]string{
	"education_invite": `【教育邀约标准（默认）】
0. 结构必须逐级递进、一步一话题：开场白 → 需求确认（孩子年级 / 家长关注点 / 上课时间地点）→ 课程与价格说明 → 异议处理（至少 2 类）→ 邀约确认（到店试听 / 留资 / 加微信 + 确认具体时间）→ 礼貌收尾。
1. 禁止死节点：除终止节点外，每个节点必须至少有 1 条分支；所有节点都必须能从开场白沿分支走到，不允许出现「只能进不能出」的节点。
2. 每个业务要点单独成节点，不要把「问年级 + 说价格 + 约时间」挤在同一个节点里；每级只推进一小步，客户答一句才走下一级。
3. 异议处理：至少 1 个「不需要 / 没兴趣 / 不考虑」拒绝分支，软性挽留一轮后礼貌收尾，不纠缠。
4. 邀约确认：给出明确下一步（到店试听 / 留资 / 加微信），并确认具体时间。
5. 必须有挂断节点；转人工节点可选。
6. 不匹配 / 静音的应对由全局兜底节点统一生成（多条随机播放），不要写进主流程。`,
	"finance": `【金融分期/续保标准】
1. 开场白：自报机构与工号，说明来电目的，先确认对方身份是否方便通话。
2. 必须声明：全程录音、费用以合同为准、不承诺审批结果与额度。
3. 需求探询覆盖：额度需求、还款周期、现有负债情况（只问不索取证件号）。
4. 异议处理：嫌利息高、怕套路、要考虑，各给一轮解释后允许挂断。
5. 禁止索取身份证号、银行卡号、验证码、密码；必须有人工转接节点。`,
	"medical": `【体检/门诊预约标准】
1. 开场白：自报医院/体检中心，说明是预约提醒或回访。
2. 需求探询覆盖：预约项目、日期时段、空腹等注意事项、到店路线。
3. 异议处理：没时间/已预约他处/价格疑问，各一轮。
4. 确认：复述时间与项目，提示携带证件。
5. 必须有挂断节点与转人工节点。`,
	"custom": `【通用外呼标准】
1. 开场白自报身份与来意，30 字内说清「我是谁、为什么打」。
2. 需求分支覆盖大纲中的每个要点，每个要点至少一个节点。
3. 至少 1 个拒绝分支 + 1 个转人工分支 + 1 个挂断节点。
4. 语气亲切不施压，禁止承诺性表述。`,
}

// presetOf 取预设约束文本（空/未知按 custom）
func presetOf(name string) string {
	if s, ok := genPresets[name]; ok {
		return s
	}
	return genPresets["custom"]
}

// =============================================================================
// LLM 输出结构
// =============================================================================

type outlineBranch struct {
	Label string `json:"label"` // 客户可能说什么（一句话）
	Goto  string `json:"goto"`
}

type outlineNode struct {
	NodeKey  string          `json:"node_key"`
	Name     string          `json:"name"`
	Intent   string          `json:"intent"`
	Terminal bool            `json:"terminal"`
	Branches []outlineBranch `json:"branches"`
}

type genContent struct {
	Ctype string `json:"ctype"`
	Text  string `json:"text"`
}

type genKey struct {
	MatchRe string `json:"match_re"`
	GotoKey string `json:"goto_key"`
	Weight  int    `json:"weight"`
}

type genNode struct {
	NodeKey    string         `json:"node_key"`
	Name       string         `json:"name"`
	Contents   []genContent   `json:"contents"`
	Keys       []genKey       `json:"keys"`
	ActionJSON map[string]any `json:"action_json"`
	Mode       string         `json:"mode"`
	Retry      int            `json:"retry"`
	Scene      string         `json:"scene"`
}

// =============================================================================
// 路由注册
// =============================================================================

// NewFlowGenerateRoutes 注册 AI 话术生成路由
func NewFlowGenerateRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool, authSvc *auth.AuthService) {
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

	// -------- SSE 流式生成 --------
	g.POST("/generate", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		var req generateReq
		if err := c.ShouldBindJSON(&req); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		if strings.TrimSpace(req.Outline) == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "outline 必填：请填写需求大纲（一、二、三、四）"})
			return
		}
		if req.LLMProfileID <= 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "llm_profile_id 必填：请先选择模型"})
			return
		}
		if req.MaxNodes <= 0 {
			req.MaxNodes = 30
		}
		if req.MaxNodes < 5 {
			req.MaxNodes = 5
		}
		if req.MaxNodes > 80 {
			req.MaxNodes = 80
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
		// 成本控制：当日次数上限
		if n, cerr := repo.CountToday(c.Request.Context(), tenantID); cerr == nil && n >= genDailyLimit {
			c.JSON(http.StatusTooManyRequests, gin.H{"error": "daily_limit_exceeded",
				"limit": genDailyLimit, "used": n})
			return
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
		gf := &flowGen{
			cli:         cli,
			tenantID:    tenantID,
			req:         req,
			temperature: temp,
			emit:        func(ev string, payload any) { sseEmit(c, ev, payload) },
		}

		tree, genErr := gf.run(c.Request.Context())
		costMs := int(time.Since(start).Milliseconds())

		// 审计（客户断开也要落；用独立 context）
		logRow := pg.GenerationLog{
			TenantID: tenantID, Operator: claimsUsername(c),
			ProfileID:   req.LLMProfileID,
			OutlineHash: outlineHash(req.Outline),
			CostMs:      costMs,
		}
		errCount, warnCount := 0, 0
		if tree != nil {
			logRow.NodeCount = len(tree.Nodes)
			for _, e := range validateGeneratedTree(tree, req.MaxNodes) {
				if e.Level == "ERROR" {
					errCount++
				} else {
					warnCount++
				}
			}
		}
		logRow.ErrorCount, logRow.WarnCount = errCount, warnCount
		if genErr != nil {
			logRow.Detail = truncateRunes(genErr.Error(), 500)
		}
		logCtx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if lerr := repo.InsertLog(logCtx, &logRow); lerr != nil {
			slog.Warn("insert llm generation log failed", "err", lerr)
		}

		if genErr != nil {
			sseEmit(c, "error", gin.H{"stage": "generate", "message": genErr.Error(), "log_id": logRow.LogID})
			return
		}
		sseEmit(c, "tree", tree)
		sseEmit(c, "done", gin.H{
			"nodes": len(tree.Nodes), "errors": errCount, "warnings": warnCount,
			"cost_ms": costMs, "log_id": logRow.LogID,
		})
	})

	// -------- 落库：场景 + 模板(draft) + 绑定 --------
	g.POST("/generate/apply", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		var req applyReq
		if err := c.ShouldBindJSON(&req); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
			return
		}
		if len(req.Tree.Nodes) == 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "tree.nodes 为空，没有可保存的话术"})
			return
		}
		// 只把 ERROR 当阻断（与 /flow/templates 保存语义一致）
		var hard []FlowValidationError
		for _, e := range validateGeneratedTree(&req.Tree, 80) {
			if e.Level == "ERROR" {
				hard = append(hard, e)
			}
		}
		if len(hard) > 0 {
			c.JSON(http.StatusBadRequest, gin.H{
				"error":   "校验未通过: " + hard[0].Message,
				"details": hard,
			})
			return
		}

		scenarioID := strings.TrimSpace(req.ScenarioID)
		created := false
		if scenarioID == "" {
			scenarioID = newScenarioID()
			created = true
		}
		name := "flow-" + scenarioID
		if exists, err := flowTemplateNameExists(c.Request.Context(), flowRepo, tenantID, name); err == nil && exists {
			name = fmt.Sprintf("%s-%s", name, time.Now().Format("150405"))
		}

		tree := req.Tree
		desc := "AI 生成 · " + defaultStr(req.Scene.DisplayName, scenarioID)
		// 关键：保留生成阶段写入的全局兜底配置（globals.mismatch / globals.silence），
		// 否则保存后「不匹配 / 静音」候选就丢了（运行时无法多条随机播放）
		globals := req.Tree.Template.GlobalsJSON
		if globals == nil {
			globals = map[string]any{}
		}
		globals = ensureFallbackGlobals(&tree, globals)
		tree.Template = pg.FlowTemplate{
			TenantID: tenantID, Name: name, Description: truncateRunes(desc, 200),
			EntryNode: defaultStr(tree.Template.EntryNode, "node_0"),
			Status:    "draft", Version: 1, GlobalsJSON: globals,
		}
		for i := range tree.Nodes {
			tree.Nodes[i].NodeID = 0
			tree.Nodes[i].TemplateID = 0
			for j := range tree.Nodes[i].Contents {
				tree.Nodes[i].Contents[j].ContentID = 0
				tree.Nodes[i].Contents[j].NodeID = 0
			}
			for j := range tree.Nodes[i].Keys {
				tree.Nodes[i].Keys[j].KeyID = 0
				tree.Nodes[i].Keys[j].NodeID = 0
			}
		}
		templateID, err := flowRepo.SaveTree(c.Request.Context(), tenantID, &tree)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "保存话术模板失败: " + err.Error()})
			return
		}

		if created {
			sc := &pg.Scenario{
				ScenarioID: scenarioID, TenantID: tenantID,
				Name:              defaultStr(req.Scene.Name, scenarioID),
				DisplayName:       strPtr(defaultStr(req.Scene.DisplayName, scenarioID)),
				Description:       strPtr(req.Scene.Description),
				Kind:              defaultStr(req.Scene.Kind, "telemarketing"),
				Mode:              defaultStr(req.Scene.Mode, "outbound"),
				Version:           1,
				Greeting:          strPtr(req.Scene.Greeting),
				SafetyConfig:      map[string]any{},
				SilenceTimeoutSec: 30, MaxTurns: 30,
				BizCategory: strPtr(req.Scene.BizCategory),
				BizGrade:    strPtr(req.Scene.BizGrade),
				Enabled:     true,
			}
			if uid := claimsUserID(c); uid > 0 {
				sc.CreatedByUserID = &uid
			}
			if err := repo.CreateScenarioForFlow(c.Request.Context(), sc, templateID); err != nil {
				c.JSON(http.StatusBadRequest, gin.H{"error": "创建场景失败: " + err.Error()})
				return
			}
		} else if err := repo.BindScenarioFlow(c.Request.Context(), tenantID, scenarioID, templateID); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}

		repo.MarkApplied(c.Request.Context(), tenantID, req.LogID, scenarioID)
		c.JSON(http.StatusOK, gin.H{
			"scenario_id": scenarioID, "template_id": templateID,
			"nodes": len(tree.Nodes), "created": created,
		})
	})
}

// =============================================================================
// 生成主流程
// =============================================================================

type flowGen struct {
	cli         *provider.OpenAICompatLLM
	tenantID    string
	req         generateReq
	temperature float64
	emit        func(string, any)
}

// run 执行 大纲 → 分批填充 → 校验 → 自动修复
func (g *flowGen) run(ctx context.Context) (*pg.FlowTemplateTree, error) {
	stage := func(name, msg string, done, total int) {
		g.emit("stage", gin.H{"stage": name, "done": done, "total": total, "message": msg})
	}

	stage("outline", "正在生成结构大纲", 0, 1)
	outline, err := g.buildOutline(ctx)
	if err != nil {
		return nil, err
	}
	stage("outline", fmt.Sprintf("结构大纲完成（%d 个节点）", len(outline)), 1, 1)
	preview := make([]gin.H, 0, len(outline))
	for _, n := range outline {
		preview = append(preview, gin.H{"node_key": n.NodeKey, "name": n.Name, "terminal": n.Terminal})
	}
	g.emit("outline", gin.H{"stage": "outline", "nodes": preview})

	// 分批填充
	var gens []genNode
	batches := chunkOutline(outline, genBatchSize)
	for i, batch := range batches {
		stage("fill", fmt.Sprintf("填充节点 %d/%d", i*genBatchSize+1, len(outline)), i, len(batches))
		nodes, ferr := g.fillBatch(ctx, outline, batch, gens)
		if ferr != nil {
			return nil, ferr
		}
		gens = append(gens, nodes...)
	}
	stage("fill", fmt.Sprintf("台词填充完成（%d 个节点）", len(gens)), len(batches), len(batches))

	// 全局兜底：不匹配 / 静音各写多条候选，运行时随机选一条播放
	var fb *fallbackSet
	if !g.req.NoFallback {
		stage("fallback", "正在生成不匹配 / 静音兜底话术", 0, 1)
		fb, err = g.buildFallbacks(ctx, outline)
		if err != nil {
			return nil, err
		}
		if fb != nil {
			stage("fallback", fmt.Sprintf("兜底话术完成（不匹配 %d 条 / 静音 %d 条）", len(fb.Mismatch), len(fb.Silence)), 1, 1)
			g.emit("fallback", gin.H{"mismatch": len(fb.Mismatch), "silence": len(fb.Silence)})
		}
	}

	tree := assembleTree(g.req, outline, gens)
	if fb != nil {
		attachFallbacks(tree, fb)
	}

	// 校验 + 自动修复
	for round := 0; round <= genRepairRounds; round++ {
		errs := validateGeneratedTree(tree, g.req.MaxNodes)
		hasErr := false
		for _, e := range errs {
			if e.Level == "ERROR" {
				hasErr = true
				break
			}
		}
		if !hasErr {
			break
		}
		if round == genRepairRounds {
			// 修复耗尽：带回校验错误（前端提示用户改大纲重试）
			b, _ := json.Marshal(errs)
			return nil, fmt.Errorf("校验未通过（已自动修复 %d 轮）: %s", genRepairRounds, truncateRunes(string(b), 600))
		}
		stage("repair", fmt.Sprintf("自动修复中（第 %d/%d 轮）", round+1, genRepairRounds), round, genRepairRounds)
		if rerr := g.repair(ctx, tree, outline, errs); rerr != nil {
			return nil, rerr
		}
	}
	layoutTree(tree)
	return tree, nil
}

// callJSON 调一次模型，返回纯 JSON 文本（去 markdown 围栏）
func (g *flowGen) callJSON(ctx context.Context, system, user string) (string, error) {
	raw, err := g.cli.Chat(ctx, system, user, nil, g.temperature)
	if err != nil {
		return "", fmt.Errorf("模型调用失败: %w", err)
	}
	out := extractJSON(raw)
	if out == "" {
		return "", fmt.Errorf("模型没有返回 JSON: %s", truncateRunes(raw, 200))
	}
	return out, nil
}

// =============================================================================
// Stage 1 — 结构大纲
// =============================================================================

func (g *flowGen) buildOutline(ctx context.Context) ([]outlineNode, error) {
	system := `你是呼叫中心话术结构设计师。把业务需求大纲拆成电话话术的节点树，本阶段只输出结构，不写台词。

输出格式（严格 JSON，不要 markdown 代码块、不要解释）：
{"nodes":[{"node_key":"node_0","name":"开场白","intent":"一句话意图","terminal":false,"branches":[{"label":"客户拒绝","goto":"node_no"}]}]}

硬性规则：
1. 第一个节点必须是 node_0（主叫是开场白，被叫是欢迎语），全树唯一。
2. node_key 用 node_<语义> 命名，英文小写+下划线，例如 node_price / node_no / node_hangup。
3. terminal=true 表示该节点结束通话（挂断/转人工），terminal 节点不要 branches。
4. 非 terminal 节点必须至少 1 个 branches；每个 branch 的 goto 必须指向本 JSON 中已列出的 node_key。
5. 分支要覆盖大纲里的每个业务要点（价格/地点/时间/项目…），并至少有 1 个拒绝分支。
6. 必须有 terminal 节点：至少 1 个挂断节点；有转人工需求时再加 1 个转人工节点。
7. 节点总数不超过 ` + fmt.Sprint(g.req.MaxNodes) + `，宁少勿滥。
8. 禁止死节点：除 terminal 节点外，每个节点都必须有出边（branches 非空），且所有节点都必须能从 node_0 沿分支走到。
9. 逐级递进：一个节点只处理一个话题（问年级 / 说价格 / 处理异议 / 约时间分开），按客户的回答一步步推进，不要跳级。
10. 不要生成「不匹配 / 静音」兜底节点，它们由系统按全局兜底统一追加。
11. 涉及客户个人信息（姓名/性别）、金额、日期、卡号尾号、机构名称的位置，一律用 {{变量名}} 占位，禁止写死具体值；变量清单由后续阶段决定，大纲阶段只需在 intent 里说明"使用客户姓名/账单金额"等意图。

参考结构（教育邀约，仅示意粒度）：
{"nodes":[
 {"node_key":"node_0","name":"开场白","intent":"自报家门并询问是否方便","branches":[{"label":"客户拒绝","goto":"node_no"},{"label":"询问价格","goto":"node_price"},{"label":"询问上课时间","goto":"node_time"},{"label":"表示有兴趣","goto":"node_yes"}]},
 {"node_key":"node_price","name":"说明价格","intent":"介绍收费方式并给出下一步","branches":[{"label":"觉得贵","goto":"node_price_obj"},{"label":"同意试听","goto":"node_yes"}]},
 {"node_key":"node_price_obj","name":"价格异议","intent":"说明价值不降价","branches":[{"label":"仍拒绝","goto":"node_no"},{"label":"接受","goto":"node_yes"}]},
 {"node_key":"node_time","name":"上课时间","intent":"说明班型时间","branches":[{"label":"可以","goto":"node_yes"},{"label":"再考虑","goto":"node_no"}]},
 {"node_key":"node_yes","name":"邀约确认","intent":"确认到店试听时间","terminal":true},
 {"node_key":"node_no","name":"礼貌收尾","intent":"不纠缠，礼貌挂断","terminal":true}
]}`
	user := "场景信息：\n" + sceneDesc(g.req.Scene) +
		"\n\n业务约束：\n" + presetOf(g.req.Preset) + "\n" + strings.TrimSpace(g.req.Constraints) +
		"\n\n需求大纲：\n" + strings.TrimSpace(g.req.Outline)

	var lastErr error
	for attempt := 0; attempt < 2; attempt++ {
		raw, err := g.callJSON(ctx, system, user)
		if err != nil {
			lastErr = err
			continue
		}
		var blob struct {
			Nodes []outlineNode `json:"nodes"`
		}
		if err := json.Unmarshal([]byte(raw), &blob); err != nil {
			lastErr = fmt.Errorf("大纲 JSON 解析失败: %v", err)
			user += "\n\n上次输出不是合法 JSON，请严格只输出 JSON 对象。"
			continue
		}
		nodes, err := normalizeOutline(blob.Nodes, g.req.MaxNodes)
		if err != nil {
			lastErr = err
			user += "\n\n上次大纲有问题：" + err.Error() + "。请修正后重新输出完整 JSON。"
			continue
		}
		return nodes, nil
	}
	return nil, fmt.Errorf("结构大纲生成失败: %v", lastErr)
}

// normalizeOutline 校验并清洗大纲：入口节点、唯一 key、goto 有效性、非终止节点分支
func normalizeOutline(in []outlineNode, maxNodes int) ([]outlineNode, error) {
	if len(in) == 0 {
		return nil, fmt.Errorf("大纲为空")
	}
	if len(in) > maxNodes {
		in = in[:maxNodes]
	}
	keys := make(map[string]bool, len(in))
	out := make([]outlineNode, 0, len(in))
	for _, n := range in {
		k := strings.TrimSpace(n.NodeKey)
		if k == "" || keys[k] {
			continue
		}
		// node_key 只允许 [a-z0-9_]，非法字符替换掉，避免落库/正则问题
		k = sanitizeNodeKey(k)
		if keys[k] {
			continue
		}
		keys[k] = true
		n.NodeKey = k
		n.Name = defaultStr(strings.TrimSpace(n.Name), k)
		out = append(out, n)
	}
	if len(out) == 0 {
		return nil, fmt.Errorf("大纲没有任何有效节点")
	}
	// 入口必须存在，缺失则把第一个节点改名为 node_0
	if !keys["node_0"] {
		old := out[0].NodeKey
		out[0].NodeKey = "node_0"
		keys["node_0"] = true
		delete(keys, old)
		for i := range out {
			for j := range out[i].Branches {
				if out[i].Branches[j].Goto == old {
					out[i].Branches[j].Goto = "node_0"
				}
			}
		}
	}
	// 清掉指向不存在节点的分支；非终止节点分支为空视为错误交给修复
	for i := range out {
		valid := make([]outlineBranch, 0, len(out[i].Branches))
		for _, b := range out[i].Branches {
			if b.Goto == "" || !keys[b.Goto] || b.Goto == out[i].NodeKey {
				continue
			}
			valid = append(valid, outlineBranch{Label: defaultStr(strings.TrimSpace(b.Label), "其他"), Goto: b.Goto})
		}
		out[i].Branches = valid
	}
	// 可达性裁剪：从入口走不到的节点直接丢弃（生成阶段的「孤立节点」）
	out = pruneUnreachableOutline(out)

	terminalCount := 0
	for _, n := range out {
		if n.Terminal {
			terminalCount++
		}
	}
	if terminalCount == 0 {
		// 兜底：补一个挂断节点（模型漏了时不至于整棵树不可挂机）
		out = append(out, outlineNode{NodeKey: "node_hangup", Name: "礼貌挂断", Intent: "结束通话", Terminal: true})
		for i := range out {
			if !out[i].Terminal && len(out[i].Branches) == 0 {
				out[i].Branches = append(out[i].Branches, outlineBranch{Label: "其他情况", Goto: "node_hangup"})
			}
		}
	}
	// 逐级递进兜底：非终止节点仍没有出边时补一个分支，避免死节点
	fallbackGoto := "node_0"
	for _, n := range out {
		if n.Terminal {
			fallbackGoto = n.NodeKey
			break
		}
	}
	for i := range out {
		if out[i].Terminal || len(out[i].Branches) > 0 {
			continue
		}
		if fallbackGoto == out[i].NodeKey {
			continue // 入口节点自身没有其它出口时交给后续校验/修复
		}
		out[i].Branches = append(out[i].Branches, outlineBranch{Label: "没听清，请再说一次", Goto: fallbackGoto})
	}
	return out, nil
}

// pruneUnreachableOutline 保留从 node_0 沿分支可达的节点（保持原顺序）
func pruneUnreachableOutline(in []outlineNode) []outlineNode {
	byKey := make(map[string]bool, len(in))
	for _, n := range in {
		byKey[n.NodeKey] = true
	}
	if !byKey["node_0"] {
		return in
	}
	reachable := map[string]bool{"node_0": true}
	queue := []string{"node_0"}
	for len(queue) > 0 {
		cur := queue[0]
		queue = queue[1:]
		for _, n := range in {
			if n.NodeKey != cur {
				continue
			}
			for _, b := range n.Branches {
				if b.Goto != "" && !reachable[b.Goto] {
					reachable[b.Goto] = true
					queue = append(queue, b.Goto)
				}
			}
			break
		}
	}
	out := make([]outlineNode, 0, len(in))
	for _, n := range in {
		if reachable[n.NodeKey] {
			out = append(out, n)
		}
	}
	if len(out) == 0 {
		return in
	}
	// 分支也要跟着裁剪，避免指向已丢弃的节点
	for i := range out {
		valid := out[i].Branches[:0]
		for _, b := range out[i].Branches {
			if b.Goto != out[i].NodeKey && reachable[b.Goto] {
				valid = append(valid, b)
			}
		}
		out[i].Branches = valid
	}
	return out
}

// =============================================================================
// Stage 2 — 分批填充台词
// =============================================================================

func (g *flowGen) fillBatch(ctx context.Context, all, batch []outlineNode, done []genNode) ([]genNode, error) {
	system := `你是呼叫中心话术撰写师。根据节点清单为每个节点写 TTS 台词、关键词正则和动作。

输出格式（严格 JSON，不要 markdown 代码块、不要解释）：
{"nodes":[{"node_key":"node_0","name":"开场白","contents":[{"ctype":"tts_text","text":"您好，我是XX教育的李老师，方便说两句吗？"}],"keys":[{"match_re":"(不需要|不用|没兴趣)","goto_key":"node_no"},{"match_re":"(多少钱|收费|学费)","goto_key":"node_price"}],"action_json":{},"mode":"barge_in","retry":2}]}

硬性规则：
1. 台词口语化、亲切、不施压；单节点台词 ≤120 字；单句 ≤40 字；不要出现表情符号、Markdown、网址。
2. 禁止承诺性表述（保证/包过/稳赚/百分百）；禁止索取身份证号、银行卡号、验证码、密码。
3. keys.match_re 必须是可编译的 Go 正则（不要空正则、不要反向引用），用 (说法1|说法2|说法3) 列举客户可能的回应。
4. 非终止节点 keys 至少 1 条；goto_key 只能取「节点清单」里已有的 node_key；终止节点不要 keys。
5. 终止节点 action_json 用 {"type":"hangup"}（转人工用 {"type":"transfer","dest_kind":"group","dest_group":"queue:default"}）；其他节点 action_json 为 {}。
6. 每个节点都必须出现在输出里，node_key 与输入完全一致。
7. 禁止死节点：每个非终止节点至少 1 条 keys；客户可能的说法尽量多列（同义说法用 | 连接）。
8. 台词要推进对话：每句台词结尾都要引导客户说下一句话（提问 / 确认 / 给选项），不要只陈述。
9. 变量占位：凡涉及客户姓名/性别、金额、日期、卡号尾号、机构名称，一律写成 {{变量名}}，禁止写死具体值。
   常用变量：{{customer_name}} {{customer_gender}} {{due_amount}} {{due_date}} {{card_no_tail4}} {{bank_branch}}。
   开场白必须用 {{customer_name}} 称呼客户，不得只写"您好"。
10. 变量名只能用 snake_case（小写字母+下划线），不要用 {{customerName}} 这种驼峰写法。
11. 金额交给 TTS 直接念，不要自己换算成中文大写；卡号尾号写成 {{card_no_tail4|digits}} 以逐位播报。`

	var sb strings.Builder
	sb.WriteString("场景信息：\n")
	sb.WriteString(sceneDesc(g.req.Scene))
	sb.WriteString("\n\n业务约束：\n")
	sb.WriteString(presetOf(g.req.Preset))
	if c := strings.TrimSpace(g.req.Constraints); c != "" {
		sb.WriteString("\n")
		sb.WriteString(c)
	}
	sb.WriteString("\n\n节点清单（全量，goto_key 只能取自这里）：\n")
	for _, n := range all {
		sb.WriteString("- " + n.NodeKey + " (" + n.Name + ")")
		if n.Terminal {
			sb.WriteString(" [终止]")
		}
		sb.WriteString("\n")
	}
	sb.WriteString("\n本批需要撰写的节点（含分支目标，match_re 要覆盖这些分支语义）：\n")
	for _, n := range batch {
		sb.WriteString("- " + n.NodeKey + " (" + n.Name + ") 意图：" + n.Intent + "\n")
		for _, b := range n.Branches {
			sb.WriteString("    分支：" + b.Label + " → " + b.Goto + "\n")
		}
	}
	if len(done) > 0 {
		sb.WriteString("\n已写好的台词（不要重复句式）：\n")
		for _, n := range done {
			for _, c := range n.Contents {
				sb.WriteString("- " + n.NodeKey + ": " + truncateRunes(c.Text, 40) + "\n")
				break
			}
		}
	}

	var lastErr error
	for attempt := 0; attempt < 2; attempt++ {
		raw, err := g.callJSON(ctx, system, sb.String())
		if err != nil {
			lastErr = err
			continue
		}
		var blob struct {
			Nodes []genNode `json:"nodes"`
		}
		if err := json.Unmarshal([]byte(raw), &blob); err != nil {
			lastErr = fmt.Errorf("台词 JSON 解析失败: %v", err)
			sb.WriteString("\n\n上次输出不是合法 JSON，请严格只输出 JSON 对象，不要任何解释。")
			continue
		}
		byKey := make(map[string]genNode, len(blob.Nodes))
		for _, n := range blob.Nodes {
			byKey[sanitizeNodeKey(n.NodeKey)] = n
		}
		out := make([]genNode, 0, len(batch))
		for _, want := range batch {
			n, ok := byKey[want.NodeKey]
			if !ok {
				n = genNode{NodeKey: want.NodeKey, Name: want.Name}
			}
			out = append(out, sanitizeGenNode(n, all))
		}
		return out, nil
	}
	return nil, fmt.Errorf("台词填充失败: %v", lastErr)
}

// sanitizeGenNode 清洗模型输出：补 name、过滤非法 key、限制台词长度
func sanitizeGenNode(n genNode, all []outlineNode) genNode {
	valid := make(map[string]bool, len(all))
	for _, o := range all {
		valid[o.NodeKey] = true
	}
	if n.NodeKey == "" {
		n.NodeKey = "node_x"
	}
	if strings.TrimSpace(n.Name) == "" {
		n.Name = n.NodeKey
	}
	if n.Mode == "" {
		n.Mode = "barge_in"
	}
	if n.Retry <= 0 {
		n.Retry = 2
	}
	// 只保留 tts_text 且有内容的内容段
	contents := make([]genContent, 0, len(n.Contents))
	for _, c := range n.Contents {
		txt := cleanTTSText(c.Text)
		if txt == "" {
			continue
		}
		contents = append(contents, genContent{Ctype: "tts_text", Text: txt})
	}
	n.Contents = contents
	// 只保留 goto 合法的关键词（match_re 列宽 512，超长直接丢弃）
	keys := make([]genKey, 0, len(n.Keys))
	for _, k := range n.Keys {
		m := strings.TrimSpace(k.MatchRe)
		if m == "" || !valid[k.GotoKey] || len(m) > 500 {
			continue
		}
		keys = append(keys, genKey{MatchRe: m, GotoKey: k.GotoKey, Weight: k.Weight})
	}
	n.Keys = keys
	if n.ActionJSON == nil {
		n.ActionJSON = map[string]any{}
	}
	return n
}

// =============================================================================
// Stage 2.5 — 全局兜底（不匹配 / 静音，多条候选随机播放）
// =============================================================================

// fallbackLine — 一条兜底话术
type fallbackLine struct {
	Name string `json:"name"`
	Text string `json:"text"`
}

// fallbackSet — 兜底话术集合
type fallbackSet struct {
	Mismatch []fallbackLine `json:"mismatch"`
	Silence  []fallbackLine `json:"silence"`
}

// defaultFallbackSet 模型没吐好时的兜底（保证功能可用，不让整次生成失败）
func defaultFallbackSet() *fallbackSet {
	return &fallbackSet{
		Mismatch: []fallbackLine{
			{Name: "没听清", Text: "不好意思，刚才没听清，您能再说一遍吗？"},
			{Name: "确认需求", Text: "抱歉我没理解，您是想了解课程还是想约试听呢？"},
			{Name: "换个问法", Text: "可能是我说得不清楚，您方便再说一下您的想法吗？"},
		},
		Silence: []fallbackLine{
			{Name: "在吗", Text: "您还在听吗？有需要我再说一遍。"},
			{Name: "喂", Text: "喂，您好，能听到吗？"},
			{Name: "等待", Text: "没关系，您先忙，需要的话我再跟您说重点。"},
		},
	}
}

// buildFallbacks 生成不匹配 / 静音兜底话术（各 N 条，措辞不重复）
func (g *flowGen) buildFallbacks(ctx context.Context, outline []outlineNode) (*fallbackSet, error) {
	n := g.req.fallbackCount()
	system := `你是呼叫中心话术撰写师。请为这通电话写「客户答非所问 / 没说话」时的兜底话术。

输出格式（严格 JSON，不要 markdown 代码块、不要解释）：
{"mismatch":[{"name":"没听清","text":"不好意思，刚才没听清，您能再说一遍吗？"}],"silence":[{"name":"在吗","text":"您还在听吗？"}]}

规则：
1. mismatch = 客户说的话匹配不上任何关键词时的回应；silence = 客户长时间不说话时的回应。
2. 两类各写 ` + fmt.Sprint(n) + ` 条，条与条之间措辞、角度必须不同（如：没听清 / 换个问法 / 给选项 / 提醒重点），不能只是换标点。
3. 每条 ≤40 字，口语化、亲切、不施压；结尾要引导客户开口（提问 / 给选项 / 确认）。
4. 不要出现承诺性表述、网址、表情符号；不要索取证件号 / 验证码 / 密码。
5. 只输出 JSON。`
	var sb strings.Builder
	sb.WriteString("场景信息：\n")
	sb.WriteString(sceneDesc(g.req.Scene))
	sb.WriteString("\n\n主流程节点（语气与内容要和它们衔接）：\n")
	for _, o := range outline {
		sb.WriteString("- " + o.Name + "：" + o.Intent + "\n")
	}
	raw, err := g.callJSON(ctx, system, sb.String())
	if err != nil {
		// 兜底话术是通用内容，模型失败不应让整次生成失败
		slog.Warn("build fallbacks failed, use defaults", "err", err)
		return defaultFallbackSet(), nil
	}
	var blob fallbackSet
	if err := json.Unmarshal([]byte(raw), &blob); err != nil {
		slog.Warn("parse fallbacks failed, use defaults", "err", err)
		return defaultFallbackSet(), nil
	}
	blob.Mismatch = cleanFallbackLines(blob.Mismatch, n)
	blob.Silence = cleanFallbackLines(blob.Silence, n)
	if len(blob.Mismatch) == 0 || len(blob.Silence) == 0 {
		def := defaultFallbackSet()
		if len(blob.Mismatch) == 0 {
			blob.Mismatch = def.Mismatch[:n]
		}
		if len(blob.Silence) == 0 {
			blob.Silence = def.Silence[:n]
		}
	}
	return &blob, nil
}

// cleanFallbackLines 清洗台词、去重、按条数截断
func cleanFallbackLines(in []fallbackLine, n int) []fallbackLine {
	out := make([]fallbackLine, 0, n)
	seen := map[string]bool{}
	for _, l := range in {
		txt := cleanTTSText(l.Text)
		if txt == "" || seen[txt] {
			continue
		}
		seen[txt] = true
		out = append(out, fallbackLine{Name: defaultStr(strings.TrimSpace(l.Name), "兜底"), Text: truncateRunes(txt, 40)})
		if len(out) >= n {
			break
		}
	}
	return out
}

// attachFallbacks 把兜底话术挂成节点，并写入 globals.mismatch / globals.silence
// 运行时按候选列表随机选一条播放（多条避免每次都一样）
func attachFallbacks(tree *pg.FlowTemplateTree, fb *fallbackSet) {
	if tree == nil || fb == nil {
		return
	}
	entry := tree.Template.EntryNode
	if entry == "" {
		entry = "node_0"
	}
	hangup := ensureHangupNode(tree)

	if tree.Template.GlobalsJSON == nil {
		tree.Template.GlobalsJSON = map[string]any{}
	}
	mismatchKeys := make([]string, 0, len(fb.Mismatch))
	for i, line := range fb.Mismatch {
		key := fmt.Sprintf("node_mismatch_%d", i+1)
		if treeHasNode(tree, key) {
			key = fmt.Sprintf("node_mismatch_%d_%d", i+1, len(tree.Nodes))
		}
		node := newFallbackNode(key, fmt.Sprintf("不匹配回应 %d", i+1), line.Text)
		node.NodeSeq = int64(len(tree.Nodes))
		node.Keys = append(node.Keys,
			pg.FlowNodeKey{MatchRe: `(好的|行|嗯|可以|你说|继续|在听|然后呢)`, GotoKey: entry, Weight: 10})
		if hangup != "" {
			node.Keys = append(node.Keys,
				pg.FlowNodeKey{MatchRe: `(不需要|不用|没兴趣|不考虑|再见|挂了|忙)`, GotoKey: hangup, Weight: 10})
		}
		tree.Nodes = append(tree.Nodes, node)
		mismatchKeys = append(mismatchKeys, key)
	}
	silenceKeys := make([]string, 0, len(fb.Silence))
	for i, line := range fb.Silence {
		key := fmt.Sprintf("node_silence_%d", i+1)
		if treeHasNode(tree, key) {
			key = fmt.Sprintf("node_silence_%d_%d", i+1, len(tree.Nodes))
		}
		node := newFallbackNode(key, fmt.Sprintf("静音回应 %d", i+1), line.Text)
		node.NodeSeq = int64(len(tree.Nodes))
		node.Keys = append(node.Keys,
			pg.FlowNodeKey{MatchRe: `(在|在的|你说|喂|你好|嗯|听到了)`, GotoKey: entry, Weight: 10})
		if hangup != "" {
			node.Keys = append(node.Keys,
				pg.FlowNodeKey{MatchRe: `(不需要|不用|再见|挂了|忙|开会)`, GotoKey: hangup, Weight: 10})
		}
		tree.Nodes = append(tree.Nodes, node)
		silenceKeys = append(silenceKeys, key)
	}
	if len(mismatchKeys) > 0 {
		tree.Template.GlobalsJSON["mismatch"] = mismatchKeys
	}
	if len(silenceKeys) > 0 {
		tree.Template.GlobalsJSON["silence"] = silenceKeys
	}
}

// newFallbackNode 兜底节点默认参数（与主流程节点保持一致）
func newFallbackNode(key, name, text string) pg.FlowNodeTree {
	return pg.FlowNodeTree{
		FlowNode: pg.FlowNode{
			NodeKey: key, Name: name, Description: "全局兜底",
			NodeType: "tts_text", Scene: "unknown", Mode: "barge_in",
			BInterrupt: true,
			MinSpeakMs: 300, MinPauseMs: 200,
			MaxWaitingMs: 5000, MaxRecordingMs: 15000,
			Gain: 1.0, Retry: 2,
			ActionJSON:   map[string]any{},
			FallbackJSON: map[string]any{},
		},
		Contents: []pg.FlowNodeContent{{Seq: 1, Ctype: "tts_text", Text: text, SpeechRate: 1.0}},
	}
}

// ensureHangupNode 找一个可挂断的目标；没有就补一个（兜底节点需要合法的拒绝出口）
func ensureHangupNode(tree *pg.FlowTemplateTree) string {
	for _, n := range tree.Nodes {
		if jsonStr(n.ActionJSON, "type") == "hangup" {
			return n.NodeKey
		}
	}
	for _, n := range tree.Nodes {
		at := jsonStr(n.ActionJSON, "type")
		if at == "transfer" || at == "seat_group" {
			return n.NodeKey
		}
	}
	key := "node_hangup_ai"
	if treeHasNode(tree, key) {
		return key
	}
	tree.Nodes = append(tree.Nodes, pg.FlowNodeTree{
		FlowNode: pg.FlowNode{
			NodeKey: key, Name: "礼貌挂断", Description: "兜底挂断",
			NodeType: "tts_text", Scene: "unknown", Mode: "barge_in",
			BInterrupt: true, MinSpeakMs: 300, MinPauseMs: 200,
			MaxWaitingMs: 5000, MaxRecordingMs: 15000, Gain: 1.0, Retry: 1,
			ActionJSON:   map[string]any{"type": "hangup"},
			FallbackJSON: map[string]any{},
		},
		Contents: []pg.FlowNodeContent{{Seq: 1, Ctype: "tts_text", Text: "好的，那就不打扰您了，祝您生活愉快，再见。", SpeechRate: 1.0}},
	})
	return key
}

// treeHasNode 节点 key 是否已存在
func treeHasNode(tree *pg.FlowTemplateTree, key string) bool {
	for _, n := range tree.Nodes {
		if n.NodeKey == key {
			return true
		}
	}
	return false
}

// ensureFallbackGlobals 兜底保底：globals 里没有 mismatch/silence 时，从兜底节点反推候选列表。
// 前端缓存了老版本、或第三方调用没带 globals 时，避免保存后丢配置。
func ensureFallbackGlobals(tree *pg.FlowTemplateTree, globals map[string]any) map[string]any {
	if globals == nil {
		globals = map[string]any{}
	}
	if len(strListOf(globals, "mismatch")) == 0 {
		if keys := collectNodeKeysByPrefix(tree, "node_mismatch_"); len(keys) > 0 {
			globals["mismatch"] = keys
		}
	}
	if len(strListOf(globals, "silence")) == 0 {
		if keys := collectNodeKeysByPrefix(tree, "node_silence_"); len(keys) > 0 {
			globals["silence"] = keys
		}
	}
	return globals
}

// collectNodeKeysByPrefix 按节点 key 前缀收集候选
func collectNodeKeysByPrefix(tree *pg.FlowTemplateTree, prefix string) []string {
	out := make([]string, 0, 4)
	for _, n := range tree.Nodes {
		if strings.HasPrefix(n.NodeKey, prefix) {
			out = append(out, n.NodeKey)
		}
	}
	return out
}

// =============================================================================
// Stage 4 — 自动修复
// =============================================================================

func (g *flowGen) repair(ctx context.Context, tree *pg.FlowTemplateTree, outline []outlineNode, errs []FlowValidationError) error {
	// 收集失败节点
	bad := map[string]bool{}
	for _, e := range errs {
		if e.Level != "ERROR" || e.NodeKey == "" {
			continue
		}
		bad[e.NodeKey] = true
	}
	if len(bad) == 0 {
		return nil
	}
	var target []pg.FlowNodeTree
	for _, n := range tree.Nodes {
		if bad[n.NodeKey] {
			target = append(target, n)
		}
	}
	if len(target) == 0 {
		return nil
	}
	cur, _ := json.Marshal(gin.H{"nodes": target})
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

	raw, err := g.callJSON(ctx, system, user)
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
	for i := range tree.Nodes {
		n, ok := patched[tree.Nodes[i].NodeKey]
		if !ok {
			continue
		}
		tree.Nodes[i].Contents = tree.Nodes[i].Contents[:0]
		for _, c := range n.Contents {
			tree.Nodes[i].Contents = append(tree.Nodes[i].Contents, pg.FlowNodeContent{
				Seq: 1, Ctype: "tts_text", Text: c.Text, SpeechRate: 1.0,
			})
		}
		tree.Nodes[i].Keys = tree.Nodes[i].Keys[:0]
		for _, k := range n.Keys {
			tree.Nodes[i].Keys = append(tree.Nodes[i].Keys, pg.FlowNodeKey{
				MatchRe: k.MatchRe, GotoKey: k.GotoKey, Weight: int64(k.Weight),
			})
		}
		tree.Nodes[i].ActionJSON = n.ActionJSON
		if n.Mode != "" {
			tree.Nodes[i].Mode = n.Mode
		}
		if n.Retry > 0 {
			tree.Nodes[i].Retry = int64(n.Retry)
		}
	}
	return nil
}

// =============================================================================
// 组装 / 校验 / 布局
// =============================================================================

// assembleTree 把大纲 + 各批台词组装成 FlowTemplateTree
func assembleTree(req generateReq, outline []outlineNode, gens []genNode) *pg.FlowTemplateTree {
	byKey := make(map[string]genNode, len(gens))
	for _, n := range gens {
		byKey[n.NodeKey] = n
	}
	tree := &pg.FlowTemplateTree{
		Template: pg.FlowTemplate{
			Name:        defaultStr(req.Scene.Name, "ai-flow"),
			Description: truncateRunes("AI 生成 · "+req.Scene.DisplayName, 200),
			EntryNode:   "node_0",
			Status:      "draft",
			Version:     1,
			GlobalsJSON: map[string]any{},
		},
		Nodes: make([]pg.FlowNodeTree, 0, len(outline)),
	}
	for i, o := range outline {
		gn := byKey[o.NodeKey]
		node := pg.FlowNodeTree{
			FlowNode: pg.FlowNode{
				NodeKey: o.NodeKey, NodeSeq: int64(i),
				Name:        truncateRunes(defaultStr(o.Name, o.NodeKey), 64),
				Description: truncateRunes(o.Intent, 200),
				NodeType:    "tts_text", Scene: "unknown",
				Mode:       defaultStr(gn.Mode, "barge_in"),
				BInterrupt: true,
				MinSpeakMs: 300, MinPauseMs: 200,
				MaxWaitingMs: 5000, MaxRecordingMs: 15000,
				Gain: 1.0, Retry: int64(defaultInt(gn.Retry, 2)),
				ActionJSON:   map[string]any{},
				FallbackJSON: map[string]any{},
			},
		}
		if o.Terminal {
			node.Mode = "barge_in"
			node.ActionJSON = map[string]any{"type": "hangup"}
			// 终止节点按语义区分转人工
			if strings.Contains(o.Name, "转人工") || strings.Contains(o.Intent, "转人工") {
				node.ActionJSON = map[string]any{
					"type": "transfer", "dest_kind": "group", "dest_group": "queue:default",
				}
			}
		}
		for _, c := range gn.Contents {
			node.Contents = append(node.Contents, pg.FlowNodeContent{
				Seq: int64(len(node.Contents) + 1), Ctype: "tts_text", Text: c.Text, SpeechRate: 1.0,
			})
		}
		for _, k := range gn.Keys {
			node.Keys = append(node.Keys, pg.FlowNodeKey{
				MatchRe: k.MatchRe, GotoKey: k.GotoKey, Weight: int64(k.Weight),
			})
		}
		// 非终止节点若一个关键词都没有，按大纲分支兜底（修复轮再让模型改写）
		if !o.Terminal && len(node.Keys) == 0 {
			for _, b := range o.Branches {
				node.Keys = append(node.Keys, pg.FlowNodeKey{MatchRe: branchToRegex(b.Label), GotoKey: b.Goto, Weight: 10})
			}
		}
		tree.Nodes = append(tree.Nodes, node)
	}
	return tree
}

// validateGeneratedTree 现有规则（ValidateFlowTree）+ L3 业务规则（§6.2）
func validateGeneratedTree(tree *pg.FlowTemplateTree, maxNodes int) []FlowValidationError {
	errs := ValidateFlowTree(tree)
	hasTerminal := false
	for i := range tree.Nodes {
		n := &tree.Nodes[i]
		at := jsonStr(n.ActionJSON, "type")
		terminal := at == "hangup" || at == "transfer" || at == "seat_group"
		if terminal {
			hasTerminal = true
		}
		if !terminal && len(n.Keys) == 0 {
			errs = append(errs, FlowValidationError{Code: "G1", Level: "ERROR", NodeKey: n.NodeKey, Message: "非终止节点缺少关键词分支（会走进死胡同）"})
		}
		total := 0
		varWarned := map[string]bool{}
		for _, c := range n.Contents {
			if c.Ctype != "tts_text" {
				continue
			}
			if c.Text == "" {
				errs = append(errs, FlowValidationError{Code: "G2", Level: "ERROR", NodeKey: n.NodeKey, Message: "TTS 台词为空"})
				continue
			}
			runes := utf8.RuneCountInString(c.Text)
			total += runes
			if runes > genMaxTTSTextRunes {
				errs = append(errs, FlowValidationError{Code: "G3", Level: "ERROR", NodeKey: n.NodeKey,
					Message: fmt.Sprintf("TTS 台词 %d 字，超过上限 %d（流式 TTS 会断续）", runes, genMaxTTSTextRunes)})
			}
			for _, w := range genBannedWords {
				if strings.Contains(c.Text, w) {
					errs = append(errs, FlowValidationError{Code: "G4", Level: "ERROR", NodeKey: n.NodeKey,
						Message: "命中禁止表述: " + w})
					break
				}
			}
			for _, s := range splitSentences(c.Text) {
				if utf8.RuneCountInString(s) > genMaxSentenceRunes {
					errs = append(errs, FlowValidationError{Code: "G5", Level: "WARN", NodeKey: n.NodeKey,
						Message: "存在超过 40 字的长句，建议拆句更口语化"})
					break
				}
			}
			// L4 变量一致性（AI话术变量改造.md §6.3）：命名规范 + 来源提示
			for _, v := range extractVars(c.Text) {
				if varWarned[v] {
					continue
				}
				varWarned[v] = true
				if v != strings.ToLower(v) {
					errs = append(errs, FlowValidationError{Code: "G8", Level: "ERROR", NodeKey: n.NodeKey,
						Message: "变量名必须 snake_case: {{" + v + "}}"})
					continue
				}
				if _, ok := genReservedVars[v]; !ok {
					errs = append(errs, FlowValidationError{Code: "G9", Level: "WARN", NodeKey: n.NodeKey,
						Message: "变量 {{" + v + "}} 未在内置/场景变量中声明，需在 FlowEditor 补取数来源"})
				}
			}
		}
		if total == 0 {
			errs = append(errs, FlowValidationError{Code: "G2", Level: "ERROR", NodeKey: n.NodeKey, Message: "节点没有任何 TTS 台词"})
		}
	}
	if !hasTerminal {
		// 现有规则里 V6 只是 WARN；生成器要求硬性有终止节点
		errs = append(errs, FlowValidationError{Code: "G6", Level: "ERROR", Message: "话术没有终止节点（必须有挂断或转人工）"})
	}
	if maxNodes > 0 && len(tree.Nodes) > maxNodes {
		errs = append(errs, FlowValidationError{Code: "G7", Level: "WARN",
			Message: fmt.Sprintf("节点数 %d 超过上限 %d", len(tree.Nodes), maxNodes)})
	}
	return errs
}

// genBannedWords 合规禁止词（承诺收益 / 隐私索取）
var genBannedWords = []string{
	"保证", "包过", "稳赚", "百分百", "100%", "稳赚不赔",
	"身份证号", "银行卡号", "验证码", "密码",
}

// genReservedVars 内置变量（接通时由 session/inbound 直接铺好，无需配置来源）
var genReservedVars = map[string]struct{}{
	"customer_name": {}, "customer_gender": {}, "customer_phone": {},
	"caller_id": {}, "now_date": {}, "now_time": {},
	"scenario_id": {}, "customer_tag": {},
}

// genVarRe 抽取 TTS 文本里的 {{var}}（只取变量名，忽略修饰符）
var genVarRe = regexp.MustCompile(`\{\{\s*([a-zA-Z_][a-zA-Z0-9_]*)`)

// extractVars 抽取并去重变量名，保持出现顺序
func extractVars(s string) []string {
	m := genVarRe.FindAllStringSubmatch(s, -1)
	if len(m) == 0 {
		return nil
	}
	seen := map[string]bool{}
	out := make([]string, 0, len(m))
	for _, g := range m {
		if len(g) < 2 || seen[g[1]] {
			continue
		}
		seen[g[1]] = true
		out = append(out, g[1])
	}
	return out
}

// splitSentences 按中英文句末标点切句
func splitSentences(s string) []string {
	out := make([]string, 0, 4)
	for _, p := range genSentenceSplitRe.Split(s, -1) {
		p = strings.TrimSpace(p)
		if p != "" {
			out = append(out, p)
		}
	}
	return out
}

var (
	genSentenceSplitRe = regexp.MustCompile(`[。！？!?；;\n]+`)
	genURLRe           = regexp.MustCompile(`https?://\S+`)
	genMarkdownCleaner = strings.NewReplacer("*", "", "`", "", "#", "", "~", "", "｜", "", "|", "")
)

// cleanTTSText 过滤表情 / Markdown / URL / 多余空白（TTS 读出来会怪）
func cleanTTSText(s string) string {
	s = strings.TrimSpace(s)
	if s == "" {
		return ""
	}
	s = genURLRe.ReplaceAllString(s, "")
	s = genMarkdownCleaner.Replace(s)
	s = strings.Join(strings.Fields(s), " ")
	return strings.TrimSpace(s)
}

// sanitizeNodeKey 只保留 [a-z0-9_]
func sanitizeNodeKey(k string) string {
	k = strings.ToLower(strings.TrimSpace(k))
	var sb strings.Builder
	for _, r := range k {
		switch {
		case r >= 'a' && r <= 'z', r >= '0' && r <= '9', r == '_':
			sb.WriteRune(r)
		case r == '-' || r == ' ' || r == '.':
			sb.WriteRune('_')
		}
	}
	out := strings.Trim(sb.String(), "_")
	if out == "" {
		out = "node_x"
	}
	if len(out) > 64 {
		out = out[:64]
	}
	return out
}

// branchToRegex 把分支描述翻成一个宽容的正则（兜底用）
func branchToRegex(label string) string {
	l := strings.TrimSpace(label)
	if l == "" {
		return ".*"
	}
	// 取描述里的关键词（去掉标点），组成 (a|b) 形式；模型正常输出时不会走到这里
	parts := strings.FieldsFunc(l, func(r rune) bool {
		return strings.ContainsRune("，,、/ |（）()【】[]", r)
	})
	if len(parts) == 0 {
		return ".*"
	}
	for i := range parts {
		parts[i] = regexp.QuoteMeta(parts[i])
	}
	return "(" + strings.Join(parts, "|") + ")"
}

// layoutTree 简易分层坐标（FlowEditor 打开时也会自动重排，这里先给个像样的初值）
func layoutTree(tree *pg.FlowTemplateTree) {
	byKey := make(map[string]*pg.FlowNodeTree, len(tree.Nodes))
	for i := range tree.Nodes {
		byKey[tree.Nodes[i].NodeKey] = &tree.Nodes[i]
	}
	depth := map[string]int{tree.Template.EntryNode: 0}
	queue := []string{tree.Template.EntryNode}
	for len(queue) > 0 {
		cur := queue[0]
		queue = queue[1:]
		n, ok := byKey[cur]
		if !ok {
			continue
		}
		for _, k := range n.Keys {
			if _, seen := depth[k.GotoKey]; !seen {
				depth[k.GotoKey] = depth[cur] + 1
				queue = append(queue, k.GotoKey)
			}
		}
	}
	rowOfDepth := map[int]int{}
	for i := range tree.Nodes {
		d := depth[tree.Nodes[i].NodeKey]
		row := rowOfDepth[d]
		rowOfDepth[d] = row + 1
		tree.Nodes[i].PositionX = int64(120 + d*300)
		tree.Nodes[i].PositionY = int64(100 + row*140)
	}
}

// =============================================================================
// SSE / 工具
// =============================================================================

// sseEmit 写一条 SSE 事件并 flush
func sseEmit(c *gin.Context, event string, payload any) {
	data, err := json.Marshal(payload)
	if err != nil {
		return
	}
	if _, err := fmt.Fprintf(c.Writer, "event: %s\ndata: %s\n\n", event, data); err != nil {
		return
	}
	c.Writer.Flush()
}

// extractJSON 去掉 markdown 围栏，取第一个 { 到最后一个 } 之间的内容
func extractJSON(s string) string {
	s = strings.TrimSpace(s)
	if i := strings.Index(s, "```"); i >= 0 {
		s = s[i+3:]
		if j := strings.IndexByte(s, '\n'); j >= 0 {
			// 去掉 ```json 这一行
			s = s[j+1:]
		}
		if k := strings.LastIndex(s, "```"); k >= 0 {
			s = s[:k]
		}
		s = strings.TrimSpace(s)
	}
	i := strings.Index(s, "{")
	j := strings.LastIndex(s, "}")
	if i < 0 || j <= i {
		return ""
	}
	return s[i : j+1]
}

// sceneDesc 场景元数据文本化（喂 prompt）
func sceneDesc(sc genSceneMeta) string {
	kind := map[string]string{
		"customer_service": "智能客服（被叫咨询）",
		"telemarketing":    "智能外呼（主叫邀约）",
		"collection":       "催收提醒",
		"survey":           "满意度调查",
		"welcome":          "来电欢迎",
	}[sc.Kind]
	if kind == "" {
		kind = defaultStr(sc.Kind, "未指定")
	}
	mode := map[string]string{
		"inbound":  "被叫（客户呼入，先有欢迎语）",
		"outbound": "主叫（AI 外呼，先有开场白）",
		"two_way":  "双向",
	}[sc.Mode]
	if mode == "" {
		mode = defaultStr(sc.Mode, "未指定")
	}
	var sb strings.Builder
	sb.WriteString("场景名称：" + defaultStr(sc.DisplayName, sc.Name) + "\n")
	sb.WriteString("业务类型：" + kind + "\n")
	sb.WriteString("通话模式：" + mode)
	if sc.BizCategory != "" {
		sb.WriteString("\n业务大类：" + sc.BizCategory)
	}
	if sc.BizGrade != "" {
		sb.WriteString("\n业务细分：" + sc.BizGrade)
	}
	return sb.String()
}

// outlineHash 大纲指纹（审计/缓存比对用）
func outlineHash(outline string) string {
	sum := sha256.Sum256([]byte(strings.TrimSpace(outline)))
	return hex.EncodeToString(sum[:16])
}

// chunkOutline 按批切分大纲
func chunkOutline(in []outlineNode, size int) [][]outlineNode {
	if size <= 0 {
		size = genBatchSize
	}
	var out [][]outlineNode
	for i := 0; i < len(in); i += size {
		end := i + size
		if end > len(in) {
			end = len(in)
		}
		out = append(out, in[i:end])
	}
	return out
}

// claimsUsername 取操作人（审计）
func claimsUsername(c *gin.Context) string {
	if v, ok := c.Get("claims"); ok {
		if cl, ok := v.(*auth.AuthClaims); ok {
			return cl.Username
		}
	}
	return ""
}

// claimsUserID 取操作人 user_id
func claimsUserID(c *gin.Context) int64 {
	if v, ok := c.Get("claims"); ok {
		if cl, ok := v.(*auth.AuthClaims); ok {
			return cl.UserID
		}
	}
	return 0
}

// strPtr 字符串转指针（空串 → nil）
func strPtr(s string) *string {
	if s == "" {
		return nil
	}
	return &s
}

// defaultInt 0 值取默认
func defaultInt(v, def int) int {
	if v <= 0 {
		return def
	}
	return v
}

// newScenarioID 生成场景 ID（scene-<毫秒时间戳><3 位随机>，天然不撞车）
func newScenarioID() string {
	var b [2]byte
	_, _ = rand.Read(b[:])
	return fmt.Sprintf("scene-%d%s", time.Now().UnixNano()/1e6, hex.EncodeToString(b[:]))
}

// flowTemplateNameExists 模板名是否已占用（flow_templates 有 (tenant_id,name) 唯一索引）
func flowTemplateNameExists(ctx context.Context, repo *pg.FlowRepo, tenantID, name string) (bool, error) {
	return repo.TemplateNameExists(ctx, tenantID, name)
}
