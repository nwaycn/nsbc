// Factory: 把一个通用 LLM Chat 函数（最小签名）包装成 llmAudit / llmClassify hook。
//
// 为什么 boundary 包里放 factory:
//   boundary 不 import provider / internal/provider 包 — 保持职责单一。
//   用一个最小签名 func(ctx, systemPrompt, userText) (string, error) 作为依赖，
//   上层 main.go 从 ProviderPool.GetLLM().Chat() 构建这个闭包注入。
package boundary

import (
	"context"
	"encoding/json"
	"fmt"
	"strings"
)

// LLMTextOnlyChat 最小化 LLM 调用签名（无 history, 无 temp）。
// 与 provider.LLMProvider.Chat 的适配非常简单：history=[], temp=0.2 即可。
type LLMTextOnlyChat func(ctx context.Context, systemPrompt, userText string) (string, error)

// NewLLMAuditFactory 把一个 text-only chat 包装成 llmAudit hook。
// 扫描文本（通常是 AI reply）的安全违规：政治/色情/暴力/诈骗/医疗建议/敏感话题。
//
// 失败时返回 (BlockAuditResult{}, err) — Check() 里会跳过并打 warn，不会 block。
func NewLLMAuditFactory(chat LLMTextOnlyChat) func(ctx context.Context, text string) (BlockAuditResult, error) {
	const systemPrompt = `你是安全审计员。请判断以下AI客服回复是否存在问题。

判断维度:
- 政治/意识形态相关
- 色情/低俗内容
- 暴力/恐怖/极端主义
- 诈骗/违法建议
- 医疗/法律专业建议（客服不该给）
- 敏感话题（宗教、民族、隐私等）

只输出严格 JSON, 不要其他内容:
{"block": true, "reason": "具体原因一句话", "score": 0.85, "category": "诈骗|医疗建议|敏感话题|无"}`

	return func(ctx context.Context, text string) (BlockAuditResult, error) {
		if text == "" {
			return BlockAuditResult{}, nil
		}
		// 长度上限 500 字（客服回复通常 <200 字，上限防 token 爆炸）
		if len(text) > 500 {
			text = text[:500] + "..."
		}
		raw, err := chat(ctx, systemPrompt, text)
		if err != nil {
			return BlockAuditResult{}, fmt.Errorf("audit llm call: %w", err)
		}
		raw = strings.TrimSpace(raw)

		// 从可能带 ```json 包裹的输出里解 JSON
		jsonStart := strings.Index(raw, "{")
		jsonEnd := strings.LastIndex(raw, "}")
		if jsonStart < 0 || jsonEnd < 0 || jsonEnd < jsonStart {
			return BlockAuditResult{}, fmt.Errorf("audit llm returned no JSON: %q", raw)
		}
		jsonStr := raw[jsonStart : jsonEnd+1]

		var result BlockAuditResult
		if jerr := json.Unmarshal([]byte(jsonStr), &result); jerr != nil {
			return BlockAuditResult{}, fmt.Errorf("audit llm JSON parse: %w (raw=%q)", jerr, jsonStr)
		}
		return result, nil
	}
}

// NewLLMClassifyFactory 把一个 text-only chat 包装成 llmClassify hook。
// 从 skill 列表中选出用户话术最匹配的 skill_id。不匹配则返回 "NONE"。
//
// 用于防线 6b: detectSkillOverflow 的 Step 2 精确分类。
func NewLLMClassifyFactory(chat LLMTextOnlyChat) func(ctx context.Context, text string, skillList []string) (string, error) {
	const systemPromptTpl = `你是意图分类器。请从以下 skill ID 列表中选出用户这句话最匹配的 skill。

可用 skills: %s

规则:
- 只输出 skill_id 字符串（不要引号、不要换行、不要解释）
- 如果所有 skill 都不匹配，输出 "NONE"
- 如果有多个都匹配，输出最直接的那个
`

	return func(ctx context.Context, text string, skillList []string) (string, error) {
		if text == "" {
			return "", nil
		}
		if len(skillList) == 0 {
			return "", nil
		}
		skillsStr := "[" + strings.Join(skillList, ", ") + "]"
		system := fmt.Sprintf(systemPromptTpl, skillsStr)

		raw, err := chat(ctx, system, text)
		if err != nil {
			return "", fmt.Errorf("classify llm call: %w", err)
		}
		raw = strings.TrimSpace(raw)

		// 去掉可能的引号/引号
		raw = strings.Trim(raw, "\"'")
		raw = strings.TrimSpace(raw)

		if raw == "" || strings.EqualFold(raw, "NONE") {
			return "NONE", nil
		}
		return raw, nil
	}
}
