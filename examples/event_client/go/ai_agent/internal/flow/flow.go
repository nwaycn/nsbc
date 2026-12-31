// Package flow — 话术流程运行时（教育邀约等「话术模板」场景）。
//
// 数据来源：pg.FlowRepo.LoadTree 组装的 pg.FlowTemplateTree
// （flow_templates / flow_nodes / flow_node_contents / flow_node_keys）。
//
// 语义沿用 legacy ai_agent/flow.go 的 OnTranscript：
//  1. 当前节点 keys 命中（weight 最大者优先）→ 跳转到 goto_key
//  2. 未命中 → 重播当前节点；连续不匹配达到 fallback.repeat_max 次后走 fallback.after
//
// 游标是 per-call 状态：每通电话必须 New 一个新实例，不能跨通话共享。
package flow

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"log/slog"
	"net/http"
	"regexp"
	"sort"
	"strings"
	"time"

	"event_client/ai_agent/internal/pg"
)

// Action — 节点动作（flow_nodes.action_json）
type Action struct {
	Type string // repeat | hangup | transfer | seat_group | next
	Dest string // 分机号 / queue:<队列名> / SIP URI
	// DestKind — extension | group | manual（空串时按 Dest 内容自动判别）
	// C 侧 ai_request_transfer 只认「分机号 / queue:<name> / sip URI」三种编码，
	// 见 internal/nsbc/transfer.go ResolveTransferDest。
	DestKind  string
	DestGroup string // 历史字段：seat_group 动作单独存座席组名
	URL       string
	Method    string
}

// Key — 关键词路由（flow_node_keys）
type Key struct {
	Re     *regexp.Regexp
	Goto   string
	Weight int
}

// Node — 运行时节点
type Node struct {
	Key    string
	Name   string
	Mode   string
	Scene  string
	Say    string // tts_text 内容段按 seq 拼接（audio_file 不拼文字，由外呼侧放音）
	Keys   []Key
	Action Action
	Retry  int    // fallback_json.repeat_max > 0 时覆盖
	After  string // fallback_json.after
	// Meta — 节点元数据（flow_nodes.meta_json），取数声明 fetch[] 在 meta["fetch"]
	Meta map[string]any
}

// Flow — 单通话流程实例（游标 + 不匹配计数）
type Flow struct {
	Entry string
	Nodes map[string]*Node

	// 全局兜底（globals_json）——任意节点可命中
	GlobalRules   []GlobalRule // 全局关键词规则（投诉/转人工/骚扰），按 seq 排序
	MismatchNodes []string     // 不匹配兜底候选节点 key 列表（随机轮播）
	SilenceNodes  []string     // 静音兜底候选节点 key 列表

	// 逻辑收敛（意图分类服务）：关键词与全局规则都没命中时兜底
	Converge *Converge

	cur  string
	miss int
}

// Converge — 意图分类服务兜底配置（globals_json.logic_converge_*）
//
// 正则只能覆盖写死的说法；「我说你们是做什么的」这类口语问法永远补不全。
// 全部关键词落空时把当前节点的候选节点交给 intent-svc 做语义分类。
type Converge struct {
	Endpoint string            // 默认 http://127.0.0.1:18880/classify
	Timeout  time.Duration     // 单次请求超时
	MinConf  float64           // 置信度下限，低于它视为未命中
	LabelMap map[string]string // 模型标签 → 话术节点 key
	client   *http.Client      // 懒初始化，per-Flow 复用连接
}

// GlobalRule — 全局关键词规则（globals_json.global_nodes[]）
type GlobalRule struct {
	Re   *regexp.Regexp
	Goto string
	Seq  int
}

// Step — 一轮决策结果
type Step struct {
	Node    string
	Say     string
	Action  Action
	Matched bool
}

// FromTree 把 PG 话术树编译成运行时实例。空树 / 入口节点缺失返回 error。
func FromTree(tree *pg.FlowTemplateTree) (*Flow, error) {
	if tree == nil {
		return nil, fmt.Errorf("nil flow tree")
	}
	entry := tree.Template.EntryNode
	if entry == "" {
		entry = "node_0"
	}
	f := &Flow{Entry: entry, Nodes: make(map[string]*Node, len(tree.Nodes))}
	for i := range tree.Nodes {
		n := &tree.Nodes[i]
		if n.Disabled || n.NodeKey == "" {
			continue
		}
		rn := &Node{
			Key:   n.NodeKey,
			Name:  n.Name,
			Mode:  n.Mode,
			Scene: n.Scene,
			Retry: int(n.Retry),
			Action: Action{
				Type:      strOf(n.ActionJSON, "type"),
				Dest:      strOf(n.ActionJSON, "dest"),
				DestKind:  strOf(n.ActionJSON, "dest_kind"),
				DestGroup: strOf(n.ActionJSON, "dest_group"),
				URL:       strOf(n.ActionJSON, "url"),
				Method:    strOf(n.ActionJSON, "method"),
			},
			After: strOf(n.FallbackJSON, "after"),
			Meta:  n.MetaJSON,
		}
		if rm := intOf(n.FallbackJSON, "repeat_max"); rm > 0 {
			rn.Retry = rm
		}
		// 内容段：按 seq 升序拼 tts_text，段间加句号（与 legacy nodeSay 一致）
		contents := make([]pg.FlowNodeContent, len(n.Contents))
		copy(contents, n.Contents)
		sort.SliceStable(contents, func(a, b int) bool { return contents[a].Seq < contents[b].Seq })
		var sb strings.Builder
		for _, c := range contents {
			if c.Ctype != "" && c.Ctype != "tts_text" {
				continue
			}
			if c.Text == "" {
				continue
			}
			if sb.Len() > 0 {
				sb.WriteString("。")
			}
			sb.WriteString(c.Text)
		}
		rn.Say = sb.String()

		// 关键词编译失败只跳过该条，不影响整棵树
		for _, k := range n.Keys {
			if strings.TrimSpace(k.MatchRe) == "" || k.GotoKey == "" {
				continue
			}
			re, err := regexp.Compile("(?i)" + normalizeKey(k.MatchRe))
			if err != nil {
				continue
			}
			rn.Keys = append(rn.Keys, Key{Re: re, Goto: k.GotoKey, Weight: int(k.Weight)})
		}
		f.Nodes[n.NodeKey] = rn
	}
	if _, ok := f.Nodes[entry]; !ok {
		return nil, fmt.Errorf("flow entry node %q missing (%d nodes)", entry, len(f.Nodes))
	}
	f.cur = entry
	f.loadGlobals(tree.Template.GlobalsJSON)
	return f, nil
}

// loadGlobals 把 globals_json 编译成运行时全局规则/兜底列表。
func (f *Flow) loadGlobals(gj map[string]any) {
	if gj == nil {
		return
	}
	// 全局关键词规则 global_nodes[]
	if raw, ok := gj["global_nodes"].([]any); ok {
		for _, item := range raw {
			m, ok := item.(map[string]any)
			if !ok {
				continue
			}
			match, _ := m["match"].(string)
			gotoKey, _ := m["goto"].(string)
			enabled, _ := m["enabled"].(bool)
			if match == "" || gotoKey == "" || !enabled {
				continue
			}
			re, err := regexp.Compile("(?i)" + normalizeKey(match))
			if err != nil {
				continue
			}
			seq, _ := m["seq"].(float64)
			f.GlobalRules = append(f.GlobalRules, GlobalRule{Re: re, Goto: gotoKey, Seq: int(seq)})
		}
		// 按 seq 升序（低 seq 先匹配）
		sort.SliceStable(f.GlobalRules, func(i, j int) bool { return f.GlobalRules[i].Seq < f.GlobalRules[j].Seq })
	}
	// 不匹配兜底列表 mismatch_list[]
	if raw, ok := gj["mismatch_list"].([]any); ok {
		for _, s := range raw {
			if key, ok := s.(string); ok && key != "" {
				f.MismatchNodes = append(f.MismatchNodes, key)
			}
		}
	}
	if key, ok := gj["mismatch"].(string); ok && key != "" && len(f.MismatchNodes) == 0 {
		f.MismatchNodes = append(f.MismatchNodes, key)
	}
	// 静音兜底列表 silence_list[]
	if raw, ok := gj["silence_list"].([]any); ok {
		for _, s := range raw {
			if key, ok := s.(string); ok && key != "" {
				f.SilenceNodes = append(f.SilenceNodes, key)
			}
		}
	}
	if key, ok := gj["silence"].(string); ok && key != "" && len(f.SilenceNodes) == 0 {
		f.SilenceNodes = append(f.SilenceNodes, key)
	}

	// 逻辑收敛（intent-svc 语义兜底）：默认关闭，只有显式 enabled=true 才启用
	if enabled, _ := gj["logic_converge_enabled"].(bool); enabled {
		ep, _ := gj["logic_converge_endpoint"].(string)
		if strings.TrimSpace(ep) == "" {
			ep = "http://127.0.0.1:18880/classify"
		}
		timeoutMs := intOf(gj, "logic_converge_timeout_ms")
		if timeoutMs <= 0 {
			timeoutMs = 800
		}
		minConf := 0.0
		if v, ok := gj["logic_converge_min_confidence"].(float64); ok {
			minConf = v
		}
		if minConf <= 0 {
			/*  0.8（BUG-C）：0.55 会把「嗯」「你说」这类语气词判成 human_agent
			 *  （实测 conf=0.633），客户一开口就被转走。语义兜底宁可漏判，
			 *  也不能在没有明确诉求时改变化术走向。 */
			minConf = 0.8
		}
		// 标签映射：intent-svc 的模型标签 → 话术节点 key。
		// 分类服务是固定标签集（微调产物 labels.json），不能直接接受节点 key，
		// 必须由这里把「模型认识的意图」翻译成「话术树里的节点」。
		labelMap := make(map[string]string, 16)
		if raw, ok := gj["logic_converge_label_map"].(map[string]any); ok {
			for label, v := range raw {
				if key, ok := v.(string); ok && key != "" {
					labelMap[label] = key
				}
			}
		}
		if len(labelMap) == 0 {
			slog.Warn("logic_converge enabled but label_map empty — converge disabled")
			return
		}
		f.Converge = &Converge{
			Endpoint: strings.TrimSpace(ep),
			Timeout:  time.Duration(timeoutMs) * time.Millisecond,
			MinConf:  minConf,
			LabelMap: labelMap,
		}
	}
}

// Start 进入入口节点，返回开场话术 + 节点动作。
func (f *Flow) Start() Step {
	f.cur = f.Entry
	f.miss = 0
	return f.stepFor(f.Entry)
}

// Next 一轮 ASR 结果 → 下一个节点。
func (f *Flow) Next(transcript string) Step {
	n, ok := f.Nodes[f.cur]
	if !ok {
		return Step{Node: f.cur, Action: Action{Type: "hangup"}}
	}

	// ASR 会把号码识别成中文数字（「幺八六二幺五七五九零八」），
	// 归一化后再匹配一次，否则 1[3-9][0-9]{9} 这类数字规则永远命中不了。
	digitText := normalizeDigits(transcript)

	// 1. 当前节点关键词：命中多条时取 weight 最大的（同 weight 取先配置的）
	var best *Key
	for i := range n.Keys {
		k := &n.Keys[i]
		if !matchEither(k.Re, transcript, digitText) {
			continue
		}
		if best == nil || k.Weight > best.Weight {
			best = k
		}
	}
	if best != nil {
		if _, exists := f.Nodes[best.Goto]; exists {
			f.miss = 0
			f.cur = best.Goto
			st := f.stepFor(best.Goto)
			st.Matched = true
			return st
		}
	}

	// 1.5 全局规则匹配（投诉/转人工/骚扰）——任意节点可命中，优先于兜底
	for _, gr := range f.GlobalRules {
		if !matchEither(gr.Re, transcript, digitText) {
			continue
		}
		if _, exists := f.Nodes[gr.Goto]; exists {
			f.miss = 0
			f.cur = gr.Goto
			st := f.stepFor(gr.Goto)
			st.Matched = true
			return st
		}
	}

	// 1.6 逻辑收敛：正则全部落空时交给 intent-svc 做语义分类
	//     （「我说你们是做什么的」这类口语问法靠补正则永远补不全）
	if f.Converge != nil {
		if dst, ok := f.convergeRoute(n, transcript); ok {
			f.miss = 0
			f.cur = dst
			st := f.stepFor(dst)
			st.Matched = true
			return st
		}
	}

	// 2. 不匹配：达到 repeat_max 后走 fallback.after（若配置且存在）
	f.miss++
	max := n.Retry
	if max <= 0 {
		max = 2
	}
	if n.After != "" && f.miss >= max {
		if _, exists := f.Nodes[n.After]; exists {
			f.miss = 0
			f.cur = n.After
			return f.stepFor(n.After)
		}
	}
	// 否则重播当前节点；但达到上限后不再重播整段话术（否则同一个开场白会
	// 无限重复），改用 mismatch_list 随机候选节点兜底。
	if n.After == "" && f.miss > max {
		if len(f.MismatchNodes) > 0 {
			// 随机选一个 mismatch 兜底节点（不重复当前节点）
			pick := f.MismatchNodes[f.miss%len(f.MismatchNodes)]
			if _, exists := f.Nodes[pick]; exists {
				f.miss = 0
				f.cur = pick
				return f.stepFor(pick)
			}
		}
		return Step{Node: f.cur, Action: n.Action, Matched: false}
	}
	return f.stepFor(f.cur)
}

// Current 当前节点 key
func (f *Flow) Current() string { return f.cur }

// MetaOf 返回节点的 meta_json（取数声明等）；节点不存在时返回 nil。
func (f *Flow) MetaOf(nodeKey string) map[string]any {
	if n, ok := f.Nodes[nodeKey]; ok {
		return n.Meta
	}
	return nil
}

// CurrentAction 当前节点动作（空 Type 视为 next）
func (f *Flow) CurrentAction() Action {
	if n, ok := f.Nodes[f.cur]; ok {
		return n.Action
	}
	return Action{}
}

// Say 当前节点要播的话术
func (f *Flow) Say() string {
	if n, ok := f.Nodes[f.cur]; ok {
		return n.Say
	}
	return ""
}

func (f *Flow) stepFor(nodeKey string) Step {
	n, ok := f.Nodes[nodeKey]
	if !ok {
		return Step{Node: nodeKey, Action: Action{Type: "hangup"}}
	}
	return Step{Node: nodeKey, Say: n.Say, Action: n.Action}
}

// =============================================================================
// 变量渲染（AI话术变量改造.md §5.4）
// =============================================================================

// tplVarRe 匹配 {{name}} / {{name|mod}} / {{name|mod:"arg"}}。
// 包级编译一次：这是每轮对话的热路径。
var tplVarRe = regexp.MustCompile(`\{\{\s*([a-zA-Z_][a-zA-Z0-9_]*)\s*(?:\|\s*([a-zA-Z]+)\s*(?::\s*"([^"]*)")?)?\s*\}\}`)

// RenderVars 把话术模板里的 {{var}} 替换成运行时值。
//
// 规则（§5.6）：
//   - 变量存在且有值 → 直接替换
//   - 变量存在但为空   → 替换成空串
//   - 变量不存在       → 保留原文并打 warn（TTS 会念出占位符，便于现场发现漏配）
//   - 修饰符 digits    → 逐位读（8888 → "8 8 8 8"，避免 TTS 念成"八千八百八十八"）
//
// 注意：只读模板、不改模板。调用方不要回写节点原文，否则二次渲染会把已替换的值当模板再解析。
func RenderVars(tpl string, vars map[string]string) string {
	if !strings.Contains(tpl, "{{") {
		return tpl // 绝大多数节点不含变量，快速返回
	}
	return tplVarRe.ReplaceAllStringFunc(tpl, func(m string) string {
		g := tplVarRe.FindStringSubmatch(m)
		if len(g) < 2 {
			return m
		}
		name, mod := g[1], g[2]
		v, ok := vars[name]
		if !ok {
			slog.Warn("tts var missing", "var", name)
			return m
		}
		if mod == "digits" {
			return strings.Join(strings.Split(v, ""), " ")
		}
		return v
	})
}

// normalizeKey 把话术里习惯写的通配翻译成正则：`*` → `.*`（与 legacy 一致）
func normalizeKey(p string) string {
	s := strings.TrimSpace(p)
	if s == "" {
		return s
	}
	if s == "*" {
		return ".*"
	}
	if strings.Contains(s, "*") && !strings.Contains(s, ".*") {
		if _, err := regexp.Compile("(?i)" + s); err != nil {
			return strings.ReplaceAll(s, "*", ".*")
		}
	}
	return s
}

func strOf(m map[string]any, key string) string {
	if m == nil {
		return ""
	}
	if v, ok := m[key].(string); ok {
		return v
	}
	return ""
}

func intOf(m map[string]any, key string) int {
	if m == nil {
		return 0
	}
	switch v := m[key].(type) {
	case float64:
		return int(v)
	case int:
		return v
	case int64:
		return int(v)
	}
	return 0
}

// =============================================================================
// 逻辑收敛 — intent-svc 语义兜底
// =============================================================================

// convChild intent-svc 候选意图（id = 目标节点 key，label = 节点名，priority = 权重）
type convChild struct {
	ID       string `json:"id"`
	Label    string `json:"label"`
	Priority int    `json:"priority"`
}

type convNode struct {
	ID       string      `json:"id"`
	Name     string      `json:"name"`
	Children []convChild `json:"children"`
}

type convReq struct {
	RequestID   string      `json:"request_id"`
	Utterance   string      `json:"utterance"`
	Node        convNode    `json:"node"`
	GlobalNodes []convChild `json:"global_nodes"`
}

type convResp struct {
	Status     string  `json:"status"`
	Action     string  `json:"action"`
	Intent     string  `json:"intent"`
	Label      string  `json:"label"`
	Scope      string  `json:"scope"`
	Confidence float64 `json:"confidence"`
	Level      string  `json:"level"`
}

// convergeRoute 调 intent-svc 做一次语义分类；命中返回目标节点 key。
//
// 候选构造（见 convergeCandidates）：
//   - children = 「模型标签 → 节点」中，当前节点 keys 能跳到的目标（按 weight 定优先级）
//   - globals  = 其中属于全局规则的目标（按 seq 反序定优先级）
//
// 任何异常（超时/连不上/解析失败）都返回 ok=false，交由原有 fallback 兜底，
// 绝不让分类服务的不可用影响正常通话。
func (f *Flow) convergeRoute(n *Node, transcript string) (string, bool) {
	text := strings.TrimSpace(transcript)
	// 单字/空串（"嗯"、"啊"）没有语义信息，交给正则与兜底处理
	if len([]rune(text)) < 2 {
		return "", false
	}
	children, globals, allowed := f.convergeCandidates(n)
	if len(children) == 0 {
		return "", false
	}
	if globals == nil {
		globals = []convChild{} // 序列化成 []，避免服务端按 null 解析失败
	}

	reqBody := convReq{
		RequestID:   fmt.Sprintf("flow-%s-%d", n.Key, time.Now().UnixNano()),
		Utterance:   text,
		Node:        convNode{ID: n.Key, Name: defaultLabel(n.Name, n.Key), Children: children},
		GlobalNodes: globals,
	}
	payload, err := json.Marshal(reqBody)
	if err != nil {
		return "", false
	}

	if f.Converge.client == nil {
		f.Converge.client = &http.Client{}
	}
	hc := f.Converge.client

	deadline := f.Converge.Timeout
	if deadline <= 0 {
		deadline = 800 * time.Millisecond
	}
	ctx, cancel := context.WithTimeout(context.Background(), deadline)
	defer cancel()

	httpReq, err := http.NewRequestWithContext(ctx, http.MethodPost, f.Converge.Endpoint, bytes.NewReader(payload))
	if err != nil {
		return "", false
	}
	httpReq.Header.Set("Content-Type", "application/json")

	start := time.Now()
	resp, err := hc.Do(httpReq)
	if err != nil {
		slog.Warn("converge request failed", "node", n.Key, "endpoint", f.Converge.Endpoint,
			"cost_ms", time.Since(start).Milliseconds(), "err", err)
		return "", false
	}
	defer resp.Body.Close()
	body, _ := io.ReadAll(io.LimitReader(resp.Body, 32<<10))
	if resp.StatusCode != http.StatusOK {
		slog.Warn("converge bad status", "node", n.Key, "status", resp.StatusCode)
		return "", false
	}

	var out convResp
	if err := json.Unmarshal(body, &out); err != nil {
		slog.Warn("converge bad json", "node", n.Key, "err", err)
		return "", false
	}

	conf := out.Confidence
	if out.Status != "matched" || out.Intent == "" || out.Intent == "__NO_MATCH__" {
		slog.Info("converge no match", "node", n.Key, "utterance", text,
			"status", out.Status, "conf", fmt.Sprintf("%.3f", conf),
			"cost_ms", time.Since(start).Milliseconds())
		return "", false
	}
	if conf < f.Converge.MinConf {
		slog.Info("converge low confidence", "node", n.Key, "intent", out.Intent,
			"conf", fmt.Sprintf("%.3f", conf), "min", f.Converge.MinConf)
		return "", false
	}

	// 模型标签 → 话术节点。两种写法都支持：
	//   1) label_map 里配置过的（当前微调模型：company_info → node_identity_explain）
	//   2) 模型直接用节点 key 当标签（将来用节点 key 重新微调时无需改配置）
	target := ""
	if mapped, ok := f.Converge.LabelMap[out.Intent]; ok {
		target = mapped
	} else if _, ok := f.Nodes[out.Intent]; ok {
		target = out.Intent
	}
	if target == "" {
		slog.Warn("converge unmapped intent", "node", n.Key, "intent", out.Intent)
		return "", false
	}
	// 只允许当前节点的合法下一步：绝不因为分类结果凭空造出话术树里没有的边
	if !allowed[target] {
		slog.Warn("converge target not allowed here", "node", n.Key, "intent", out.Intent, "target", target)
		return "", false
	}
	//  转人工类目标硬门槛（BUG-C）：语义分类对「嗯」「你说」这类语气词也常给出
	//  human_agent 标签（实测 conf=0.633），一旦命中就把客户直接转走。规则：
	//  目标节点是转接类（transfer / seat_group）时，客户原话里必须出现明确的
	//  转人工诉求词，否则不采纳分类结果，继续走不匹配兜底。
	if dst, ok := f.Nodes[target]; ok && isHandoffNode(dst) && !hasHandoffIntent(text) {
		slog.Warn("converge handoff rejected", "node", n.Key, "intent", out.Intent,
			"target", target, "conf", fmt.Sprintf("%.3f", conf), "utterance", text)
		return "", false
	}

	slog.Info("converge hit", "node", n.Key, "intent", out.Intent, "target", target,
		"label", out.Label, "scope", out.Scope, "conf", fmt.Sprintf("%.3f", conf),
		"cost_ms", time.Since(start).Milliseconds(), "utterance", text)
	return target, true
}

// convergeCandidates 把「模型标签 → 节点」翻译成 intent-svc 的候选意图。
//
// 关键约束：候选只包含当前节点本来就能跳到的目标（keys 的 goto + 全局规则 goto），
// 因此语义分类只能在这些目标里挑一个，不会把话术引到不该去的节点。
// 返回的 allowed 是「模型标签和节点 key」的并集，供命中后二次校验。
func (f *Flow) convergeCandidates(n *Node) (children []convChild, globals []convChild, allowed map[string]bool) {
	allowed = make(map[string]bool, len(n.Keys)+len(f.GlobalRules))

	// 当前节点可达目标 → 最高 weight（决定候选优先级）
	weights := make(map[string]int, len(n.Keys))
	for _, k := range n.Keys {
		if _, ok := f.Nodes[k.Goto]; !ok {
			continue
		}
		if k.Weight > weights[k.Goto] {
			weights[k.Goto] = k.Weight
		}
	}

	// children：label_map 中、且当前节点可达的目标
	used := make(map[string]bool, len(f.Converge.LabelMap))
	for label, nodeKey := range f.Converge.LabelMap {
		w, reachable := weights[nodeKey]
		if !reachable {
			continue
		}
		dst := f.Nodes[nodeKey]
		children = append(children, convChild{
			ID:       label,
			Label:    defaultLabel(dst.Name, dst.Key),
			Priority: w,
		})
		used[label] = true
		allowed[label] = true
		allowed[nodeKey] = true
	}
	// map 遍历无序：排序保证同一节点每轮请求体一致（便于复现/排查）
	sort.SliceStable(children, func(i, j int) bool {
		if children[i].Priority != children[j].Priority {
			return children[i].Priority > children[j].Priority
		}
		return children[i].ID < children[j].ID
	})

	// globals：label_map 中、且是全局规则目标的安全类意图（投诉/转人工/骚扰…）
	gseq := make(map[string]int, len(f.GlobalRules))
	for _, gr := range f.GlobalRules {
		if s, ok := gseq[gr.Goto]; !ok || gr.Seq < s {
			gseq[gr.Goto] = gr.Seq
		}
	}
	for label, nodeKey := range f.Converge.LabelMap {
		// 已作为当前节点 children 的标签不再重复放进 globals：
		// 同一标签同时出现在两个 scope 里会把 softmax 概率摊薄（实测 0.91 → 0.46），
		// 导致本该命中的高置信结果被 MinConf 过滤掉。
		if used[label] {
			continue
		}
		seq, isGlobal := gseq[nodeKey]
		if !isGlobal {
			continue
		}
		dst, exists := f.Nodes[nodeKey]
		if !exists {
			continue
		}
		globals = append(globals, convChild{
			ID:       label,
			Label:    defaultLabel(dst.Name, dst.Key),
			Priority: 200 - seq, // seq 越小越重要
		})
		allowed[label] = true
		allowed[nodeKey] = true
	}
	sort.SliceStable(globals, func(i, j int) bool {
		if globals[i].Priority != globals[j].Priority {
			return globals[i].Priority > globals[j].Priority
		}
		return globals[i].ID < globals[j].ID
	})
	return children, globals, allowed
}

// isHandoffNode — 节点动作是否是「转人工」（transfer / seat_group）
func isHandoffNode(n *Node) bool {
	return n.Action.Type == "transfer" || n.Action.Type == "seat_group"
}

// handoffKeywords — 客户明确要求转人工的诉求词。
// 只有原话里出现这些词，语义分类才允许把对话切到转接节点。
var handoffKeywords = []string{
	"人工", "客服", "转接", "转人工", "真人", "座席", "坐席", "经理", "主管", "投诉",
}

// hasHandoffIntent — 原话是否包含明确的转人工诉求
func hasHandoffIntent(text string) bool {
	for _, kw := range handoffKeywords {
		if strings.Contains(text, kw) {
			return true
		}
	}
	return false
}

// defaultLabel label 为空时回落到节点 key（intent-svc 不接受空 label）
func defaultLabel(name, key string) string {
	if strings.TrimSpace(name) != "" {
		return name
	}
	return key
}

// =============================================================================
// 中文数字归一化
// =============================================================================

// cnDigitReplacer 中文数字 → ASCII（含大写与口语变体：幺=1、两=2、〇=0）
var cnDigitReplacer = strings.NewReplacer(
	"零", "0", "〇", "0", "○", "0",
	"幺", "1", "一", "1", "壹", "1",
	"二", "2", "两", "2", "贰", "2",
	"三", "3", "叁", "3",
	"四", "4", "肆", "4",
	"五", "5", "伍", "5",
	"六", "6", "陆", "6",
	"七", "7", "柒", "7",
	"八", "8", "捌", "8",
	"九", "9", "玖", "9",
)

// normalizeDigits 把中文数字逐字替换成 ASCII 数字。
//
// 只做逐字映射、不解析「一百二十三」这类复合数词：号码场景本来就是逐位念的
// （幺八六二…），逐字映射正好对得上；同时不会破坏「一年级」→「1年级」之外
// 的任何非数字语义（正则里没有依赖中文数字字面量的规则）。
func normalizeDigits(s string) string {
	if s == "" {
		return s
	}
	// 快速路径：没有中文数字就直接返回，避免每轮都做无谓的字符串重建
	if !containsCNDigit(s) {
		return s
	}
	return cnDigitReplacer.Replace(s)
}

func containsCNDigit(s string) bool {
	for _, r := range s {
		switch r {
		case '零', '〇', '○', '幺', '一', '壹', '二', '两', '贰', '三', '叁',
			'四', '肆', '五', '伍', '六', '陆', '七', '柒', '八', '捌', '九', '玖':
			return true
		}
	}
	return false
}

// matchEither 原文或数字归一化后的文本任一命中即算命中。
// 归一化文本与原文相同（无中文数字）时只匹配一次，零额外开销。
func matchEither(re *regexp.Regexp, raw, normalized string) bool {
	if re.MatchString(raw) {
		return true
	}
	if normalized == raw {
		return false
	}
	return re.MatchString(normalized)
}
