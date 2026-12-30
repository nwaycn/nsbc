// Package intent 实现意图识别 — 基于 Keyword + LLM 分类 + 置信度打分。
// Skill Router 用这个包决定当前轮对话应该走哪个 skill。
package intent

import (
	"context"
	"regexp"
	"strings"
)

// =============================================================================
// SkillRouter — 基于 trigger_words + LLM fallback 选 skill
// =============================================================================

type SkillDef struct {
	SkillID          string
	Name             string
	SystemPrompt     string
	TriggerWords     []string // 快速关键词触发
	TriggerPattern   string   // 正则触发（文档 §3.3.2 字段全集；非法正则忽略）
	NegativeWords    []string // 出现这些词就排除本 skill
	ConfidenceBoost  float64  // 关键词命中后给的置信度加分
	TransferTo       string
	OverflowCheckLLM bool
}

type RouteResult struct {
	SkillID    string
	Confidence float64
	Method     string // keyword | llm | fallback
}

type SkillRouter struct {
	skills   []SkillDef
	patterns map[string]*regexp.Regexp // skill_id → 预编译 trigger_pattern（避免每轮重复编译）
	llm      func(ctx context.Context, text string, candidates []string) (string, float64)
}

func NewSkillRouter(skills []SkillDef, llm func(ctx context.Context, text string, candidates []string) (string, float64)) *SkillRouter {
	patterns := make(map[string]*regexp.Regexp, len(skills))
	for _, s := range skills {
		if s.TriggerPattern == "" {
			continue
		}
		re, err := regexp.Compile(s.TriggerPattern)
		if err != nil {
			continue // 非法正则忽略，不阻塞路由
		}
		patterns[s.SkillID] = re
	}
	return &SkillRouter{skills: skills, patterns: patterns, llm: llm}
}

// SkillsSummary 把 SkillRouter 内部的 skill 列表扁平化给 boundary.Check 用。
// 返回: skillIDs（所有可选 skill_id）+ skillTriggerWords（skill_id → trigger_words）
// 用于防线 6 detectSkillOverflow 的 Step 1 快速关键词比对。
func (r *SkillRouter) SkillsSummary() ([]string, map[string][]string) {
	ids := make([]string, 0, len(r.skills))
	tws := make(map[string][]string, len(r.skills))
	for _, s := range r.skills {
		ids = append(ids, s.SkillID)
		tws[s.SkillID] = s.TriggerWords
	}
	return ids, tws
}

// Route — 输入用户话术，输出最可能的 skill + 置信度
func (r *SkillRouter) Route(ctx context.Context, transcript string) RouteResult {
	// Step 1: 关键词匹配（快速，零 LLM 调用）
	bestID := ""
	bestConf := 0.0
	for _, s := range r.skills {
		// 先看 negative_words（出现就跳过）
		neg := false
		for _, nw := range s.NegativeWords {
			if nw != "" && strings.Contains(transcript, nw) {
				neg = true
				break
			}
		}
		if neg {
			continue
		}

		// trigger_words 命中计数
		hits := 0
		for _, tw := range s.TriggerWords {
			if tw != "" && strings.Contains(transcript, tw) {
				hits++
			}
		}
		// trigger_pattern 正则命中（等价一次关键词命中）
		if re := r.patterns[s.SkillID]; re != nil && re.MatchString(transcript) {
			hits++
		}
		if hits > 0 {
			conf := s.ConfidenceBoost * float64(hits)
			if conf > bestConf {
				bestConf = conf
				bestID = s.SkillID
			}
		}
	}

	// 关键词有明确结果就直接返回
	if bestID != "" && bestConf >= 0.4 {
		return RouteResult{SkillID: bestID, Confidence: bestConf, Method: "keyword"}
	}

	// Step 2: LLM 分类（成本高但准确）
	if r.llm != nil {
		candidates := make([]string, 0, len(r.skills))
		for _, s := range r.skills {
			candidates = append(candidates, s.SkillID)
		}
		if llmID, llmConf := r.llm(ctx, transcript, candidates); llmID != "" {
			return RouteResult{SkillID: llmID, Confidence: llmConf, Method: "llm"}
		}
	}

	// Step 3: 兜底 → 第一个 skill
	if len(r.skills) > 0 {
		return RouteResult{SkillID: r.skills[0].SkillID, Confidence: 0.3, Method: "fallback"}
	}
	return RouteResult{Confidence: 0, Method: "none"}
}

// =============================================================================
// CarrierIntent — 运营商号码段识别（和 linegroup 包的 CarrierRouter 配合）
// =============================================================================

var mobilePattern = regexp.MustCompile(`^1(3[0-9]|4[57]|5[0135-7]|66|7[025-9]|8[0-9])`)
var fixedPattern = regexp.MustCompile(`^0\d{2,3}`)

func ClassifyCarrier(phone string) string {
	switch {
	case mobilePattern.MatchString(phone):
		return "mobile"
	case fixedPattern.MatchString(phone):
		return "fixed"
	default:
		return "unknown"
	}
}
