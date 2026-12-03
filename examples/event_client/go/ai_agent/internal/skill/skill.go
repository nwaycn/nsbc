// Package skill 实现 SkillEngine — 管理 scenario + skill + Flow Designer。
package skill

import (
	"encoding/json"
	"fmt"
	"sync/atomic"
)

// =============================================================================
// Data Structures
// =============================================================================

type SkillNode struct {
	SkillID             string            `json:"skill_id"`
	Name                string            `json:"name"`
	SystemPrompt        string            `json:"system_prompt"`
	TriggerWords        []string          `json:"trigger_words"`
	NegativeWords       []string          `json:"negative_words,omitempty"`
	ConfidenceBoost     float64           `json:"confidence_boost"`
	TransferTo          string            `json:"transfer_to,omitempty"`
	KnowledgeBaseID     string            `json:"knowledge_base_id,omitempty"`
	OverflowCheckLLM    bool              `json:"overflow_check_llm"`
	Variables           map[string]string `json:"variables,omitempty"`
}

type TransferRule struct {
	ID          string `json:"id"`
	Trigger     string `json:"trigger"`    // 关键词 / regex
	Action      string `json:"action"`     // transfer|hangup|confirm
	Dest        string `json:"dest"`
	Reply       string `json:"reply"`
}

type HangupRule struct {
	ID          string `json:"id"`
	Trigger     string `json:"trigger"`
	Reply       string `json:"reply"`
}

// ScenarioConfig — 一个业务场景（如 pre_sale / complaint）
type ScenarioConfig struct {
	ScenarioID      string                      `json:"scenario_id"`
	Name            string                      `json:"name"`
	Description     string                      `json:"description,omitempty"`
	Kind            string                      `json:"kind"`   // inbound|outbound
	DefaultSkill    string                      `json:"default_skill"`
	FallbackSkillID string                      `json:"fallback_skill_id"`
	KnowledgeBaseID string                      `json:"knowledge_base_id,omitempty"`
	LineGroupOut    string                      `json:"line_group_out,omitempty"`
	LineGroupIn     string                      `json:"line_group_in,omitempty"`
	Skills          map[string]SkillNode        `json:"skills"`
	TransferRules   []TransferRule              `json:"transfer_rules,omitempty"`
	HangupRules     []HangupRule                `json:"hangup_rules,omitempty"`
}

// =============================================================================
// SkillEngine
// =============================================================================

type SkillEngine struct {
	scenarios atomic.Value // map[string]*ScenarioConfig
}

func NewSkillEngine() *SkillEngine {
	e := &SkillEngine{}
	e.scenarios.Store(make(map[string]*ScenarioConfig))
	return e
}

func (e *SkillEngine) LoadScenarios(configs []ScenarioConfig) {
	m := make(map[string]*ScenarioConfig, len(configs))
	for i := range configs {
		c := configs[i]
		m[c.ScenarioID] = &c
	}
	e.scenarios.Store(m)
}

func (e *SkillEngine) GetScenario(scenarioID string) (*ScenarioConfig, bool) {
	m := e.scenarios.Load().(map[string]*ScenarioConfig)
	s, ok := m[scenarioID]
	return s, ok
}

func (e *SkillEngine) ListScenarioIDs() []string {
	m := e.scenarios.Load().(map[string]*ScenarioConfig)
	ids := make([]string, 0, len(m))
	for id := range m {
		ids = append(ids, id)
	}
	return ids
}

// =============================================================================
// Flow — 简化版 Flow Designer（拖拽式节点，JSON 配置）
// =============================================================================

type FlowNode struct {
	NodeID   string         `json:"node_id"`
	Type     string         `json:"type"`     // prompt|transfer|api|hangup|variable|llm
	Config   map[string]any `json:"config"`
	Next     map[string]string `json:"next"` // condition → next_node_id
}

type Flow struct {
	FlowID     string     `json:"flow_id"`
	ScenarioID string     `json:"scenario_id"`
	StartNode  string     `json:"start_node"`
	Nodes      []FlowNode `json:"nodes"`
}

// =============================================================================
// Util
// =============================================================================

// ScenarioFromJSON — 从 JSON bytes 解析 ScenarioConfig
func ScenarioFromJSON(data []byte) (*ScenarioConfig, error) {
	var s ScenarioConfig
	if err := json.Unmarshal(data, &s); err != nil {
		return nil, fmt.Errorf("unmarshal scenario: %w", err)
	}
	return &s, nil
}

// ValidateScenario — 基础校验
func ValidateScenario(s *ScenarioConfig) error {
	if s.ScenarioID == "" {
		return fmt.Errorf("scenario_id required")
	}
	if len(s.Skills) == 0 {
		return fmt.Errorf("scenario must have at least one skill")
	}
	return nil
}
