// Package tenant 提供租户级配置管理 + 热更新能力。
//
// 设计原则：
//   - 配置存 YAML，用 viper 做文件 watch + 热加载
//   - 运行时配置用 sync/atomic.Value 存指针，无锁读
//   - 不依赖 pgx（internal/pg 包完成后再接入）
package tenant

// TenantConfig 单个租户的完整配置
type TenantConfig struct {
	TenantID      string                    `yaml:"tenant_id"`
	Name          string                    `yaml:"name"`
	MaxConcurrent int                       `yaml:"max_concurrent"`
	ApiKey        string                    `yaml:"api_key"`
	Scenarios     map[string]ScenarioConfig `yaml:"scenarios"`
	LineGroups    map[string]LineGroupConfig `yaml:"line_groups"`
	CarrierRoutes []CarrierRoute            `yaml:"carrier_routes"`
	Safety        SafetyConfig              `yaml:"safety"`
}

// ScenarioConfig 一个业务场景（呼入/呼出）的配置
type ScenarioConfig struct {
	ScenarioID       string                `yaml:"scenario_id"`
	Name             string                `yaml:"name"`
	Kind             string                `yaml:"kind"` // inbound | outbound
	Skills           map[string]SkillConfig `yaml:"skills"`
	DefaultLineGroup string                `yaml:"default_line_group"`
	KnowledgeBaseID  string                `yaml:"knowledge_base_id"`
	FallbackSkillID  string                `yaml:"fallback_skill_id"`
}

// SkillConfig AI 技能配置
type SkillConfig struct {
	SkillID             string   `yaml:"skill_id"`
	Name                string   `yaml:"name"`
	SystemPrompt        string   `yaml:"system_prompt"`
	TriggerWords        []string `yaml:"trigger_words"`
	ConfidenceThreshold float64  `yaml:"confidence_threshold"`
	OverflowCheckLLM    bool     `yaml:"overflow_check_llm"`
	TransferTo          string   `yaml:"transfer_to"`
}

// SafetyConfig 安全边界配置
type SafetyConfig struct {
	BoundaryMode          string           `yaml:"boundary_mode"`           // strict | loose | disabled
	BlockedPhrases        []BlockedPhrase  `yaml:"blocked_phrases"`
	ConfidenceThreshold   float64          `yaml:"confidence_threshold"`
	LowConfidenceAction   string           `yaml:"low_confidence_action"`
	LowConfidenceDest     string           `yaml:"low_confidence_dest"`
	PromiseDetection      bool             `yaml:"promise_detection"`
	PromisePatterns       []PromisePattern `yaml:"promise_patterns"`
	KnowledgeGate         bool             `yaml:"knowledge_gate"`
	KnowledgeGateAction   string           `yaml:"knowledge_gate_action"`
	KnowledgeGateFallback string           `yaml:"knowledge_gate_fallback_reply"`
	ProhibitedTopics      []ProhibitedTopic `yaml:"prohibited_topics"`
	ProhibitedAction      string           `yaml:"prohibited_action"`
	LLMAuditEnabled       bool             `yaml:"llm_audit_enabled"`
	SkillBoundaryCheck    bool             `yaml:"skill_boundary_check"`
	SkillBoundaryLLMCheck bool             `yaml:"skill_boundary_llm_check_enabled"`
	LLMGuardrail          LLMGuardrail     `yaml:"llm_guardrail"`
}

// BlockedPhrase 敏感词拦截规则
type BlockedPhrase struct {
	ID          string `yaml:"id"`
	Pattern     string `yaml:"pattern"`
	MatchTarget string `yaml:"match_target"` // reply | transcript | both
	Action      string `yaml:"action"`       // reject | fallback | transfer
	Dest        string `yaml:"dest"`
	Reply       string `yaml:"reply"`
	LogTag      string `yaml:"log_tag"`
}

// PromisePattern 承诺话术检测
type PromisePattern struct {
	ID       string `yaml:"id"`
	Pattern  string `yaml:"pattern"`
	Severity string `yaml:"severity"` // high | low
	Action   string `yaml:"action"`
	Example  string `yaml:"example"`
}

// ProhibitedTopic 禁止话题分类
type ProhibitedTopic struct {
	Category string   `yaml:"category"`
	Keywords []string `yaml:"keywords"`
}

// LLMGuardrail 最终兜底护栏
type LLMGuardrail struct {
	Enabled bool   `yaml:"enabled"`
	Suffix  string `yaml:"suffix"`
}
