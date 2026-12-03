// Package boundary 实现 **话术按业务收敛 — 六层防线**。
//
// 独立轻量版：SafetyConfig 不依赖 tenant 包，避免循环引用。
package boundary

import (
	"regexp"
	"time"
)

// SessionContext — BoundaryChecker 需要从 Session 拿到的信息（独立定义避免循环依赖）
type SessionContext struct {
	SessionID               string
	TenantID                string
	CallID                  string
	CurrentSkill            string
	LastTranscript          string
	Confidence              float64
	ChatHistory             []ChatTurn
	RAGUsed                 bool
	ScenarioID              string
	SkillIDs                []string            // 当前 scenario 下所有 skill_id
	SkillTriggerWords       map[string][]string // skill_id → trigger_words
	ScenarioFallbackSkillID string
	ScenarioKnowledgeBaseID string
}

// ChatTurn 对话轮次
type ChatTurn struct {
	Role    string // user | assistant | system
	Content string
}

// LLMReply — LLM 回复结构
type LLMReply struct {
	Text       string
	Confidence float64
	UsedRAG    bool
}

// BoundaryEvent — 收敛触发记录
type BoundaryEvent struct {
	SessionID    string         `json:"session_id"`
	TenantID     string         `json:"tenant_id"`
	CallID       string         `json:"call_id"`
	BoundaryType string         `json:"type"`
	Details      map[string]any `json:"details"`
	Action       string         `json:"action"`
	ActionDest   string         `json:"action_dest"`
	OriginalText string         `json:"original_text"`
	SafeText     string         `json:"safe_text"`
	CreatedAt    time.Time      `json:"created_at"`
}

// BoundaryResult — 收敛检查结果
type BoundaryResult struct {
	Passed   bool
	Events   []BoundaryEvent
	SafeText string
	Action   string // reject | fallback | transfer | confirm | continue
	Dest     string
}

// SafetyConfig 轻量版（不依赖 tenant 包）
type SafetyConfig struct {
	BoundaryMode               string           `json:"boundary_mode"`           // strict | loose | disabled
	BlockedPhrases             []BlockedPhrase  `json:"blocked_phrases"`
	ConfidenceThreshold        float64          `json:"confidence_threshold"`
	LowConfidenceAction        string           `json:"low_confidence_action"`
	LowConfidenceDest          string           `json:"low_confidence_dest"`
	PromiseDetection           bool             `json:"promise_detection"`
	PromisePatterns            []PromisePattern `json:"promise_patterns"`
	KnowledgeGate              bool             `json:"knowledge_gate"`
	KnowledgeGateAction        string           `json:"knowledge_gate_action"`
	KnowledgeGateFallbackReply string           `json:"knowledge_gate_fallback_reply"`
	ProhibitedTopics           []ProhibitedTopic `json:"prohibited_topics"`
	ProhibitedAction           string           `json:"prohibited_action"`
	LLMAuditEnabled            bool             `json:"llm_audit_enabled"`
	SkillBoundaryCheck         bool             `json:"skill_boundary_check"`
	SkillBoundaryLLMCheckEnabled bool           `json:"skill_boundary_llm_check_enabled"`
}

// BlockedPhrase 敏感词拦截规则
type BlockedPhrase struct {
	ID          string `json:"id"`
	Pattern     string `json:"pattern"`
	MatchTarget string `json:"match_target"`
	Action      string `json:"action"`
	Dest        string `json:"dest"`
	Reply       string `json:"reply"`
	LogTag      string `json:"log_tag"`
	Compiled    *regexp.Regexp `json:"-"`
}

// PromisePattern 承诺话术检测
type PromisePattern struct {
	ID       string `json:"id"`
	Pattern  string `json:"pattern"`
	Severity string `json:"severity"`
	Action   string `json:"action"`
	Example  string `json:"example"`
	Compiled *regexp.Regexp `json:"-"`
}

// ProhibitedTopic 禁止话题分类
type ProhibitedTopic struct {
	Category string   `json:"category"`
	Keywords []string `json:"keywords"`
}

// SkillOverflowResult — Skill 越权检测结果
type SkillOverflowResult struct {
	IsOverflow bool   `json:"is_overflow"`
	OtherSkill string `json:"other_skill,omitempty"`
	Text       string `json:"text,omitempty"`
	Reason     string `json:"reason,omitempty"`
}
