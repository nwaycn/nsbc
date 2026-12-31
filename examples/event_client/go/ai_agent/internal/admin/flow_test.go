package admin

import (
	"strings"
	"testing"

	"gopkg.in/yaml.v3"

	"event_client/ai_agent/internal/pg"
)

// mkNode 构造测试节点
func mkNode(key string, contents []pg.FlowNodeContent, keys []pg.FlowNodeKey, action map[string]any) pg.FlowNodeTree {
	return pg.FlowNodeTree{
		FlowNode: pg.FlowNode{NodeKey: key, Name: key, ActionJSON: action},
		Contents: contents,
		Keys:     keys,
	}
}

func tts(text string) []pg.FlowNodeContent {
	return []pg.FlowNodeContent{{Seq: 1, Ctype: "tts_text", Text: text}}
}

// hasCode 判断错误列表里是否有某 code
func hasCode(errs []FlowValidationError, code string) bool {
	for _, e := range errs {
		if e.Code == code {
			return true
		}
	}
	return false
}

// hasErrLevel 判断是否有 ERROR 级
func hasErrLevel(errs []FlowValidationError) bool {
	for _, e := range errs {
		if e.Level == "ERROR" {
			return true
		}
	}
	return false
}

func TestValidateFlowTree_OK(t *testing.T) {
	tree := &pg.FlowTemplateTree{
		Template: pg.FlowTemplate{EntryNode: "node_0"},
		Nodes: []pg.FlowNodeTree{
			mkNode("node_0", tts("你好"), []pg.FlowNodeKey{{MatchRe: "再见|拜拜", GotoKey: "node_1", Weight: 0}}, map[string]any{"type": "next"}),
			mkNode("node_1", tts("再见"), nil, map[string]any{"type": "hangup"}),
		},
	}
	errs := ValidateFlowTree(tree)
	if hasErrLevel(errs) {
		t.Fatalf("expected no ERROR, got %+v", errs)
	}
}

func TestValidateFlowTree_MissingEntry(t *testing.T) {
	tree := &pg.FlowTemplateTree{
		Template: pg.FlowTemplate{EntryNode: "node_0"},
		Nodes: []pg.FlowNodeTree{
			mkNode("node_1", tts("再见"), nil, map[string]any{"type": "hangup"}),
		},
	}
	errs := ValidateFlowTree(tree)
	if !hasCode(errs, "V1") {
		t.Fatalf("expected V1, got %+v", errs)
	}
}

func TestValidateFlowTree_BadGoto(t *testing.T) {
	tree := &pg.FlowTemplateTree{
		Template: pg.FlowTemplate{EntryNode: "node_0"},
		Nodes: []pg.FlowNodeTree{
			mkNode("node_0", tts("你好"), []pg.FlowNodeKey{{MatchRe: "x", GotoKey: "not_exist"}}, map[string]any{"type": "next"}),
		},
	}
	errs := ValidateFlowTree(tree)
	if !hasCode(errs, "V2") {
		t.Fatalf("expected V2, got %+v", errs)
	}
}

func TestValidateFlowTree_BadRegex(t *testing.T) {
	tree := &pg.FlowTemplateTree{
		Template: pg.FlowTemplate{EntryNode: "node_0"},
		Nodes: []pg.FlowNodeTree{
			mkNode("node_0", tts("你好"), []pg.FlowNodeKey{{MatchRe: "[unclosed", GotoKey: "node_0"}}, map[string]any{"type": "next"}),
		},
	}
	errs := ValidateFlowTree(tree)
	if !hasCode(errs, "V3") {
		t.Fatalf("expected V3, got %+v", errs)
	}
}

func TestValidateFlowTree_EmptyContent(t *testing.T) {
	tree := &pg.FlowTemplateTree{
		Template: pg.FlowTemplate{EntryNode: "node_0"},
		Nodes: []pg.FlowNodeTree{
			mkNode("node_0", nil, nil, map[string]any{"type": "hangup"}),
		},
	}
	errs := ValidateFlowTree(tree)
	if !hasCode(errs, "V4") {
		t.Fatalf("expected V4, got %+v", errs)
	}
}

func TestValidateFlowTree_NoTerminal_Warns(t *testing.T) {
	tree := &pg.FlowTemplateTree{
		Template: pg.FlowTemplate{EntryNode: "node_0"},
		Nodes: []pg.FlowNodeTree{
			mkNode("node_0", tts("你好"), nil, map[string]any{"type": "next"}),
		},
	}
	errs := ValidateFlowTree(tree)
	if !hasCode(errs, "V6") {
		t.Fatalf("expected V6 warning, got %+v", errs)
	}
	if hasErrLevel(errs) {
		t.Fatalf("V6 should be WARN only, got %+v", errs)
	}
}

func TestValidateFlowTree_Orphan_Warns(t *testing.T) {
	tree := &pg.FlowTemplateTree{
		Template: pg.FlowTemplate{EntryNode: "node_0"},
		Nodes: []pg.FlowNodeTree{
			mkNode("node_0", tts("你好"), nil, map[string]any{"type": "hangup"}),
			mkNode("node_9", tts("孤立"), nil, map[string]any{"type": "hangup"}), // 不可达
		},
	}
	errs := ValidateFlowTree(tree)
	if !hasCode(errs, "V7") {
		t.Fatalf("expected V7 orphan warning, got %+v", errs)
	}
}

// TestSimulateStep 验证对话模拟的单步路由
func TestSimulateStep(t *testing.T) {
	tree := &pg.FlowTemplateTree{
		Template: pg.FlowTemplate{EntryNode: "node_0"},
		Nodes: []pg.FlowNodeTree{
			{
				FlowNode: pg.FlowNode{NodeKey: "node_0", Scene: "unknown", ActionJSON: map[string]any{"type": "next"}},
				Contents: []pg.FlowNodeContent{{Seq: 1, Ctype: "tts_text", Text: "你好"}},
				Keys:     []pg.FlowNodeKey{{MatchRe: "账单", GotoKey: "node_1", Weight: 1}},
			},
			{
				FlowNode: pg.FlowNode{NodeKey: "node_1", Scene: "key_node"},
				Contents: []pg.FlowNodeContent{{Seq: 1, Ctype: "tts_text", Text: "账单已发送"}},
			},
		},
	}

	// 初始进入
	r := simulateStep(tree, "", "")
	if r.To != "node_0" || r.Say != "你好" {
		t.Fatalf("entry simulate = %+v, want node_0/你好", r)
	}

	// 命中关键词
	r = simulateStep(tree, "node_0", "我要查账单")
	if !r.Matched || r.To != "node_1" || r.Say != "账单已发送" || r.Intent != "key_node" {
		t.Fatalf("matched simulate = %+v", r)
	}

	// 未命中且无 fallback → 停留当前节点
	r = simulateStep(tree, "node_0", "随便说说")
	if r.Matched || r.To != "node_0" {
		t.Fatalf("mismatch simulate = %+v, want stay node_0", r)
	}
}

func TestSanitizeFilename(t *testing.T) {
	if got := sanitizeFilename("客服/主流程 v1"); strings.ContainsAny(got, `/\:`) {
		t.Fatalf("sanitizeFilename left unsafe chars: %q", got)
	}
	if sanitizeFilename("") == "" {
		t.Fatal("empty name should not produce empty filename")
	}
}

// TestTreeToRuntimeYAML 验证 DB 树 → 运行时 YAML 的字段映射
// （用与 main.FlowConfig 相同的 yaml tag 解析，捕获字段名漂移）
func TestTreeToRuntimeYAML(t *testing.T) {
	tree := &pg.FlowTemplateTree{
		Template: pg.FlowTemplate{
			Name:        "t",
			EntryNode:   "node_0",
			GlobalsJSON: map[string]any{"mismatch": "__mismatch__"},
		},
		Nodes: []pg.FlowNodeTree{
			{
				FlowNode: pg.FlowNode{
					NodeKey: "node_0", Name: "开场", NodeType: "tts_text",
					Scene: "unknown", Mode: "barge_in",
					ActionJSON: map[string]any{"type": "next"},
				},
				Contents: []pg.FlowNodeContent{{Seq: 1, Ctype: "tts_text", Text: "你好"}},
				Keys:     []pg.FlowNodeKey{{MatchRe: "再见", GotoKey: "node_1", Weight: 1}},
			},
			{
				FlowNode: pg.FlowNode{
					NodeKey: "node_1", Name: "结束",
					ActionJSON: map[string]any{"type": "hangup"},
				},
				Contents: []pg.FlowNodeContent{{Seq: 1, Ctype: "tts_text", Text: "再见"}},
			},
		},
	}
	out, err := treeToRuntimeYAML(tree)
	if err != nil {
		t.Fatalf("treeToRuntimeYAML: %v", err)
	}

	// 与 main.FlowConfig 相同的解析结构
	var parsed struct {
		Entry string `yaml:"entry"`
		Nodes map[string]struct {
			Name     string `yaml:"name"`
			Say      string `yaml:"say"`
			Contents []struct {
				Order int    `yaml:"order"`
				Type  string `yaml:"type"`
				Text  string `yaml:"text"`
			} `yaml:"contents"`
			Keys []struct {
				Match  string `yaml:"match"`
				Goto   string `yaml:"goto"`
				Weight int    `yaml:"weight"`
			} `yaml:"keys"`
			Action *struct {
				Type string `yaml:"type"`
			} `yaml:"action"`
		} `yaml:"nodes"`
		Globals *struct {
			Mismatch string `yaml:"mismatch"`
		} `yaml:"globals"`
	}
	if err := yaml.Unmarshal(out, &parsed); err != nil {
		t.Fatalf("unmarshal runtime yaml: %v", err)
	}
	if parsed.Entry != "node_0" {
		t.Fatalf("entry = %q, want node_0", parsed.Entry)
	}
	if len(parsed.Nodes) != 2 {
		t.Fatalf("nodes count = %d, want 2", len(parsed.Nodes))
	}
	n0 := parsed.Nodes["node_0"]
	if n0.Say != "你好" {
		t.Fatalf("node_0.say = %q, want 你好", n0.Say)
	}
	if len(n0.Keys) != 1 || n0.Keys[0].Match != "再见" || n0.Keys[0].Goto != "node_1" {
		t.Fatalf("node_0.keys mapping wrong: %+v", n0.Keys)
	}
	if n0.Action != nil {
		t.Fatalf("next action should be omitted, got %+v", n0.Action)
	}
	n1 := parsed.Nodes["node_1"]
	if n1.Action == nil || n1.Action.Type != "hangup" {
		t.Fatalf("node_1.action should be hangup, got %+v", n1.Action)
	}
	if parsed.Globals == nil || parsed.Globals.Mismatch != "__mismatch__" {
		t.Fatalf("globals.mismatch wrong: %+v", parsed.Globals)
	}
}
