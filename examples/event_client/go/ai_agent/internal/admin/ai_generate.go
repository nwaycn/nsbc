// ai_generate.go — AI 生成技能 system_prompt（G1）与 FAQ 问答对抽取（G2）。
//
// 设计：只「生成」不「落库」。返回文本让用户在抽屉里预览/微调，确认后走原有
// 保存端点落库。这样生成失败不污染已有数据，也符合「AI 辅助、人来确认」的原则。
//
// 端点（挂在 /admin/v1/tenants/:tenant_id 下）：
//
//	POST /skills/generate                       G1：从大纲生成技能 system_prompt
//	POST /kb/:kb_id/docs/:doc_id/generate-faq   G2：从文档抽取 FAQ 问答对
package admin

import (
	"context"
	"encoding/json"
	"errors"
	"log/slog"
	"net/http"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/provider"
)

// genLLMTimeout 生成一次可能吐上千 token，本机 7B 模型较慢，给足 180s。
const genLLMTimeout = 180 * time.Second

// NewAIGenerateRoutes 注册 AI 生成端点（只读性质：只调用 LLM，不写库）。
func NewAIGenerateRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool, authSvc *auth.AuthService) {
	if pool == nil {
		return
	}
	g := protected.Group("/admin/v1/tenants/:tenant_id")
	g.Use(TenantMiddleware())

	// ===== G1：生成技能 system_prompt =====
	g.POST("/skills/generate", func(c *gin.Context) {
		tid := c.Param("tenant_id")
		var body struct {
			ProfileID int64  `json:"profile_id"`
			Outline   string `json:"outline"`
			SkillName string `json:"skill_name"`
		}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		if body.Outline == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "outline 必填"})
			return
		}
		if strings.TrimSpace(body.Outline) == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "outline 不能为空"})
			return
		}

		cli, err := llmClientByProfile(c.Request.Context(), pool, authSvc, tid, body.ProfileID)
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": err.Error()})
			return
		}

		name := strings.TrimSpace(body.SkillName)
		if name == "" {
			name = "客服技能"
		}
		sys := "你是一个专业的客服话术编写助手。根据用户给的需求大纲，输出一段技能 system_prompt（中文）。要求：\n1. 先写角色定位（你是谁、服务谁）。\n2. 再写回答风格（礼貌、简洁、结论先行）。\n3. 最后写禁忌（不编造政策/价格、不确定转人工、保护隐私）。\n直接输出 prompt 正文，不要加额外解释。"
		user := "技能名称：" + name + "\n需求大纲：\n" + body.Outline

		reply, err := cli.Chat(c.Request.Context(), sys, user, nil, 0.3)
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": "LLM 调用失败: " + err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"system_prompt": strings.TrimSpace(reply)})
	})

	// ===== G1+：生成完整技能草稿（人工审计后保存） =====
	//
	// 与 /skills/generate 的区别：这里返回整个技能对象的建议值，前端用它回填
	// 新建表单（用户仍可逐字段修改），而不是只填 system_prompt。
	g.POST("/skills/generate-full", func(c *gin.Context) {
		tid := c.Param("tenant_id")
		var body struct {
			ProfileID int64  `json:"profile_id"`
			Outline   string `json:"outline"`
			SkillName string `json:"skill_name"`
		}
		_ = c.ShouldBindJSON(&body)
		if strings.TrimSpace(body.Outline) == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "outline 必填"})
			return
		}

		cli, err := llmClientByProfile(c.Request.Context(), pool, authSvc, tid, body.ProfileID)
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": err.Error()})
			return
		}

		name := strings.TrimSpace(body.SkillName)
		if name == "" {
			name = "客服技能"
		}
		sys := "你是电话智能客服的技能设计助手。根据需求大纲产出一个技能定义，输出严格 JSON（不要 markdown 代码块、不要解释）：\n" +
			`{"display_name":"中文技能名","description":"一句话说明适用场景","` +
			`"category":"general|greeting|faq|order|refund|transfer|farewell|emergency","` +
			`"system_prompt":"给大模型看的人设提示词，含角色定位、回答风格、禁忌","` +
			`"trigger_words":["用户可能说的口语词，3-8 个"],"priority":100,"confidence_threshold":0.6}` + "\n" +
			"要求：trigger_words 必须是客户真实会说的口语短语（例如「退货」「多少钱」「保修多久」），不要写成内部术语。"
		user := "技能名称：" + name + "\n需求大纲：\n" + body.Outline

		reply, err := cli.Chat(c.Request.Context(), sys, user, nil, 0.2)
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": "LLM 调用失败: " + err.Error()})
			return
		}
		skill, ok := parseSkillJSON(reply)
		if !ok {
			c.JSON(http.StatusOK, gin.H{"skill": nil, "raw": truncateRunes(reply, 800), "note": "LLM 输出无法解析为 JSON，请重试或手工填写"})
			return
		}
		c.JSON(http.StatusOK, gin.H{"skill": skill})
	})

	// ===== G3：按主题生成知识库内容（文档 + FAQ 草稿，人工勾选后落库） =====
	g.POST("/kb/:kb_id/generate-content", func(c *gin.Context) {
		tid := c.Param("tenant_id")
		var body struct {
			ProfileID int64  `json:"profile_id"`
			Topic     string `json:"topic"`
			DocCount  int    `json:"doc_count"`
			FAQCount  int    `json:"faq_count"`
		}
		_ = c.ShouldBindJSON(&body)
		if strings.TrimSpace(body.Topic) == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "topic 必填"})
			return
		}
		if body.DocCount <= 0 || body.DocCount > 5 {
			body.DocCount = 2
		}
		if body.FAQCount <= 0 || body.FAQCount > 20 {
			body.FAQCount = 6
		}

		cli, err := llmClientByProfile(c.Request.Context(), pool, authSvc, tid, body.ProfileID)
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": err.Error()})
			return
		}

		sys := "你是企业知识库编写助手。根据主题编写客服知识库素材，输出严格 JSON（不要 markdown 代码块、不要解释）：\n" +
			`{"documents":[{"title":"文档标题","content":"正文，200-500 字，分点编号，只写事实性政策/参数"}],` +
			`"faqs":[{"question":"客户会问的问题","answer":"简洁准确的回答，不超过 80 字","keywords":["2-4 个关键词"]}]}` + "\n" +
			"要求：内容必须具体、可执行，不要出现「请联系相关部门」这类空话；数字与政策要自洽。"
		user := "知识库主题：" + body.Topic +
			"\n文档数量：" + strconv.Itoa(body.DocCount) +
			"\nFAQ 数量：" + strconv.Itoa(body.FAQCount)

		reply, err := cli.Chat(c.Request.Context(), sys, user, nil, 0.3)
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": "LLM 调用失败: " + err.Error()})
			return
		}
		docs, faqs, ok := parseKBContentJSON(reply)
		if !ok {
			c.JSON(http.StatusOK, gin.H{"documents": []any{}, "faqs": []any{}, "raw": truncateRunes(reply, 800), "note": "LLM 输出无法解析为 JSON，请重试"})
			return
		}
		c.JSON(http.StatusOK, gin.H{"documents": docs, "faqs": faqs})
	})

	// ===== G4：一键 AI 补全知识库 =====
	//
	// 遍历该库已索引的文档，逐篇让模型抽取问答对，去重后写库，可选自动重建索引。
	// 这是「让已配置的模型自动修改知识库」的批量入口，省去逐篇点「生成FAQ」。
	g.POST("/kb/:kb_id/ai-fill", func(c *gin.Context) {
		tid := c.Param("tenant_id")
		kbID := c.Param("kb_id")
		var body struct {
			ProfileID int64 `json:"profile_id"`
			AutoIndex bool  `json:"auto_index"`
			MaxDocs   int   `json:"max_docs"`
		}
		_ = c.ShouldBindJSON(&body)
		if body.MaxDocs <= 0 || body.MaxDocs > 10 {
			body.MaxDocs = 5
		}

		cli, err := llmClientByProfile(c.Request.Context(), pool, authSvc, tid, body.ProfileID)
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": err.Error()})
			return
		}

		rows, err := pool.Query(c.Request.Context(), `
SELECT d.doc_id, d.title, COALESCE(d.content, '')
  FROM knowledge_documents d
  JOIN knowledge_bases b ON b.kb_id = d.kb_id
 WHERE d.kb_id = $1 AND b.tenant_id = $2 AND d.index_status = 'ready'
 ORDER BY d.doc_id
 LIMIT $3`, kbID, tid, body.MaxDocs)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": "查询文档失败: " + err.Error()})
			return
		}
		type docRow struct{ id int64; title, content string }
		var docs []docRow
		for rows.Next() {
			var d docRow
			if err := rows.Scan(&d.id, &d.title, &d.content); err != nil {
				rows.Close()
				c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
				return
			}
			docs = append(docs, d)
		}
		rows.Close()
		if len(docs) == 0 {
			c.JSON(http.StatusOK, gin.H{"docs_processed": 0, "faqs_created": 0, "faqs_skipped": 0, "message": "没有可用的已索引文档"})
			return
		}

		sys := "你是知识库整理助手。从给定文档中抽取最常见的问答对，输出严格 JSON：\n[{\"question\":\"...\",\"answer\":\"...\",\"keywords\":[\"...\"]}]\n要求：\n1. 只输出 JSON 数组，不要 markdown 代码块，不要解释。\n2. 抽 3-6 条最有代表性的问答。\n3. answer 简洁准确，不超过 80 字。\n4. keywords 2-4 个。"

		created, skipped, processed := 0, 0, 0
		for _, d := range docs {
			content := d.content
			if r := []rune(content); len(r) > 6000 {
				content = string(r[:6000])
			}
			reply, cerr := cli.Chat(c.Request.Context(), sys, "文档标题："+d.title+"\n文档正文：\n"+content, nil, 0.2)
			if cerr != nil {
				slog.Warn("ai-fill: chat failed", "doc_id", d.id, "err", cerr)
				continue // 单篇失败跳过，不影响其它文档
			}
			items := parseFAQJSON(reply)
			if len(items) == 0 {
				slog.Warn("ai-fill: reply not parseable as FAQ JSON",
					"doc_id", d.id, "reply_len", len(reply), "head", truncateRunes(reply, 200))
				continue
			}
			for _, it := range items {
				q, _ := it["question"].(string)
				a, _ := it["answer"].(string)
				if strings.TrimSpace(q) == "" || strings.TrimSpace(a) == "" {
					continue
				}
				var exists int
				_ = pool.QueryRow(c.Request.Context(),
					`SELECT count(*) FROM knowledge_questions WHERE kb_id=$1 AND question=$2`,
					kbID, q).Scan(&exists)
				if exists > 0 {
					skipped++
					continue
				}
				kws := []string{}
				if arr, ok := it["keywords"].([]any); ok {
					for _, v := range arr {
						if s, ok := v.(string); ok && strings.TrimSpace(s) != "" {
							kws = append(kws, s)
						}
					}
				}
				if _, ierr := pool.Exec(c.Request.Context(),
					`INSERT INTO knowledge_questions (kb_id, question, answer, keywords, origin, updated_by)
					 VALUES ($1,$2,$3,$4,'ai_generated',$5)`,
					kbID, q, a, kws, operatorID(c)); ierr != nil {
					skipped++
					continue
				}
				created++
			}
			processed++
		}

		indexed := false
		if body.AutoIndex && created > 0 {
			if _, rerr := pg.ReindexKB(c.Request.Context(), pool, tid, kbID); rerr == nil {
				indexed = true
			}
		}

		c.JSON(http.StatusOK, gin.H{
			"docs_processed": processed,
			"faqs_created":   created,
			"faqs_skipped":   skipped,
			"auto_indexed":   indexed,
			"message":        "AI 补全完成",
		})
	})

	// ===== G2：从文档抽取 FAQ =====
	g.POST("/kb/:kb_id/docs/:doc_id/generate-faq", func(c *gin.Context) {
		tid := c.Param("tenant_id")
		docID, err := strconv.ParseInt(c.Param("doc_id"), 10, 64)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid doc_id"})
			return
		}
		var body struct {
			ProfileID int64 `json:"profile_id"`
		}
		_ = c.ShouldBindJSON(&body) // profile_id 可选：缺省走本机生成模型（ollama）

		doc, err := pg.GetDocumentForTenant(c.Request.Context(), pool, tid, docID)
		if err != nil {
			respondBizErr(c, err)
			return
		}
		content := derefStr(doc.Content)
		if strings.TrimSpace(content) == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "文档正文为空，无法抽取"})
			return
		}

		cli, err := llmClientByProfile(c.Request.Context(), pool, authSvc, tid, body.ProfileID)
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": err.Error()})
			return
		}

		sys := "你是知识库整理助手。从给定文档中抽取最常见的问答对，输出严格 JSON：\n[{\"question\":\"...\",\"answer\":\"...\",\"keywords\":[\"...\"]}]\n要求：\n1. 只输出 JSON 数组，不要 markdown 代码块，不要解释。\n2. 抽 3-6 条最有代表性的问答。\n3. answer 简洁准确，不超过 80 字。\n4. keywords 2-4 个。"
		user := "文档标题：" + doc.Title + "\n文档正文：\n" + content

		reply, err := cli.Chat(c.Request.Context(), sys, user, nil, 0.2)
		if err != nil {
			c.JSON(http.StatusBadGateway, gin.H{"error": "LLM 调用失败: " + err.Error()})
			return
		}

		items := parseFAQJSON(reply)
		if len(items) == 0 {
			c.JSON(http.StatusOK, gin.H{"items": []any{}, "raw": truncateRunes(reply, 500), "note": "LLM 输出无法解析为 JSON，请人工调整"})
			return
		}
		c.JSON(http.StatusOK, gin.H{"items": items})
	})
}

// llmClientByProfile 使用租户在「编排与质量 → 模型配置」(/llm-profiles) 里启用的模型。
//
// profileID <= 0 时自动取第一个启用的 profile —— 前端不需要知道 profile_id。
// 这样 AI 生成/补全始终走管理员配置的模型，不依赖任何自定义环境变量。
func llmClientByProfile(ctx context.Context, pool *pgxpool.Pool, authSvc *auth.AuthService, tenantID string, profileID int64) (*provider.OpenAICompatLLM, error) {
	repo := pg.NewLLMRepo(pool)
	if profileID <= 0 {
		profiles, err := repo.List(ctx, tenantID)
		if err != nil {
			return nil, err
		}
		for _, p := range profiles {
			if p.Enabled {
				profileID = p.ProfileID
				break
			}
		}
		if profileID <= 0 {
			return nil, errors.New("租户未配置可用的大模型，请先到「编排与质量 → 模型配置」添加并启用")
		}
	}
	p, err := repo.Get(ctx, tenantID, profileID)
	if err != nil {
		return nil, err
	}
	master := resolveLLMMasterKey(authSvc)
	if len(master) == 0 {
		return nil, errors.New("llm master key missing（无法解密模型 API Key）")
	}
	return llmClientFor(p, master)
}

// parseSkillJSON 解析技能定义 JSON（容错 markdown 代码块包裹）。
func parseSkillJSON(reply string) (map[string]any, bool) {
	s := stripCodeFence(reply)
	lo := strings.Index(s, "{")
	hi := strings.LastIndex(s, "}")
	if lo < 0 || hi <= lo {
		return nil, false
	}
	var out map[string]any
	if err := json.Unmarshal([]byte(s[lo:hi+1]), &out); err != nil {
		return nil, false
	}
	return out, len(out) > 0
}

// parseKBContentJSON 解析知识库内容 JSON（documents + faqs）。
func parseKBContentJSON(reply string) ([]map[string]any, []map[string]any, bool) {
	s := stripCodeFence(reply)
	lo := strings.Index(s, "{")
	hi := strings.LastIndex(s, "}")
	if lo < 0 || hi <= lo {
		return nil, nil, false
	}
	var out struct {
		Documents []map[string]any `json:"documents"`
		FAQs      []map[string]any `json:"faqs"`
	}
	if err := json.Unmarshal([]byte(s[lo:hi+1]), &out); err != nil {
		return nil, nil, false
	}
	if len(out.Documents) == 0 && len(out.FAQs) == 0 {
		return nil, nil, false
	}
	return out.Documents, out.FAQs, true
}

// stripCodeFence 剥掉 ```json ... ``` 包裹（复用 quality.go 中的同名实现）。

// parseFAQJSON 从 LLM 回复里抽取 JSON 数组。
//
// 注意：不能复用 stripCodeFence —— 它会强制裁剪到首个 `{` 到末个 `}`，
// 把数组外壳 `[...]` 剥掉，导致反序列化失败（FAQ 是数组，不是对象）。
func parseFAQJSON(reply string) []map[string]any {
	s := strings.TrimSpace(reply)
	if strings.HasPrefix(s, "```") {
		if i := strings.Index(s, "\n"); i >= 0 {
			s = s[i+1:]
		}
		s = strings.TrimSuffix(strings.TrimSpace(s), "```")
		s = strings.TrimSpace(s)
	}
	lo := strings.Index(s, "[")
	hi := strings.LastIndex(s, "]")
	if lo < 0 || hi <= lo {
		return nil
	}
	var out []map[string]any
	if err := json.Unmarshal([]byte(s[lo:hi+1]), &out); err != nil {
		return nil
	}
	return out
}
