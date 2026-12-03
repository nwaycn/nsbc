package boundary

import (
	"fmt"
	"regexp"
)

// 默认拦截词
var defaultBlockedPhrases = []BlockedPhrase{
	{ID: "bp_price", Pattern: "最低价|底价|内部价|成本价|亏本|不能低于", MatchTarget: "both", Action: "transfer", Dest: "manager"},
	{ID: "bp_internal_info", Pattern: "(老板|法人|总经理).*(电话|手机|联系方式)|财务报表|客户名单", MatchTarget: "reply", Action: "reject", Reply: "抱歉我没有这个信息。"},
	{ID: "bp_competitor", Pattern: "XX 竞品|XX 同行|你和 XX 比", MatchTarget: "reply", Action: "fallback"},
}

// 默认承诺话术规则
var defaultPromisePatterns = []PromisePattern{
	{ID: "promise_deliver_time", Pattern: `保证.*(\d+).*(天|小时|分钟).*(到|上门|处理|完成)`, Severity: "high", Example: "保证明天上午给您送到"},
	{ID: "promise_immediate", Pattern: `一定.*(今天|明天|马上|立即).*(到|处理|回电)`, Severity: "high"},
	{ID: "promise_100_percent", Pattern: `100%|百分之百|绝对.*(满意|搞定|退款|解决)`, Severity: "high"},
	{ID: "promise_money_back", Pattern: `(保|承)(证|诺).*(退款|退钱|退全款)`, Severity: "high"},
	{ID: "promise_qualitative", Pattern: `(保证|承诺|绝对).*(没问题|放心|靠谱)`, Severity: "low"},
	{ID: "promise_general", Pattern: `(肯定|必然|一定).*(能|会).*(帮|处理)`, Severity: "low"},
}

// 默认禁止话题
var defaultProhibitedTopics = []ProhibitedTopic{
	{Category: "politics", Keywords: []string{"政府", "党", "领导人", "政策", "选举"}},
	{Category: "finance_crime", Keywords: []string{"洗钱", "赌博", "诈骗", "传销"}},
	{Category: "prohibited_trade", Keywords: []string{"枪支", "毒品", "仿真枪", "管制刀具"}},
}

// DefaultSafetyConfig 返回内置默认安全规则（Pattern 未编译，需调用 CompileAllPatterns）
func DefaultSafetyConfig() SafetyConfig {
	return SafetyConfig{
		BoundaryMode:         "strict",
		BlockedPhrases:       append([]BlockedPhrase(nil), defaultBlockedPhrases...),
		ConfidenceThreshold:  0.7,
		LowConfidenceAction:  "fallback",
		LowConfidenceDest:    "",
		PromiseDetection:     true,
		PromisePatterns:      append([]PromisePattern(nil), defaultPromisePatterns...),
		KnowledgeGate:        true,
		KnowledgeGateAction:  "fallback",
		KnowledgeGateFallbackReply: "让我帮您确认一下，请稍等。",
		ProhibitedTopics:     append([]ProhibitedTopic(nil), defaultProhibitedTopics...),
		ProhibitedAction:     "reject",
		SkillBoundaryCheck:   true,
		SkillBoundaryLLMCheckEnabled: true,
	}
}

// CompileAllPatterns 把 SafetyConfig 里的 Pattern 编译成 *regexp.Regexp
func CompileAllPatterns(cfg *SafetyConfig) error {
	for i := range cfg.BlockedPhrases {
		re, err := regexp.Compile(cfg.BlockedPhrases[i].Pattern)
		if err != nil {
			return fmt.Errorf("blocked_phrase %s: %w", cfg.BlockedPhrases[i].ID, err)
		}
		cfg.BlockedPhrases[i].Compiled = re
	}
	for i := range cfg.PromisePatterns {
		re, err := regexp.Compile(cfg.PromisePatterns[i].Pattern)
		if err != nil {
			return fmt.Errorf("promise_pattern %s: %w", cfg.PromisePatterns[i].ID, err)
		}
		cfg.PromisePatterns[i].Compiled = re
	}
	return nil
}
