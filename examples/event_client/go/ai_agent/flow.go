/* flow.go — 交互流程引擎（对标 process.go 十年商业沉淀 + 商业产品最佳实践）
 *
 * 三维配置体系：
 *   node_type（节点类型）× scene（场景意向）× mode（打断方式）
 *   + 11 种动作（next/goto/repeat/hangup/transfer/retain/api_call/ask_back/dtmf/jump_flow/seat_group）
 *   + 时序参数（min_speak/pause/waiting/recording_ms + gain + retry）
 *   + 全局节点体系（不匹配/静音/公共节点）
 *   + 话术模板继承（root_id）
 *
 * 热路径约束：
 *   - ASR 结果进来 → 主循环同步调 flow.OnTranscript() → 返回 FlowActionResult
 *   - FlowActionResult 由主循环异步执行（TTS/transfer/hangup/api_call）
 */

package main

import (
	"fmt"
	"math/rand"
	"os"
	"regexp"
	"strings"
	"sync"

	"gopkg.in/yaml.v3"
)

// =============================================================================
// 常量 — 对标 process.go ProcessConfigArr
// =============================================================================

// 节点类型 node_type
const (
	NodeTypeAudioFile = "audio_file" // 真人录音
	NodeTypeTTSText   = "tts_text"   // TTS 文字（默认）
	NodeTypeMixed     = "mixed"      // 多段混合
)

// 场景意向 scene
const (
	ScenePositive     = "positive"      // 肯定 → 意向 A
	SceneNegative     = "negative"      // 否定 → 意向 B
	SceneStrongReject = "strong_reject" // 强烈拒绝 → 意向 C + DNC
	SceneKeyNode      = "key_node"      // 关键节点（必须到达）
	SceneUnknown      = "unknown"       // 未知 → fallback
	SceneSMS          = "sms"           // 触发短信
	SceneRetain       = "retain"        // 挽留
	SceneJudge        = "judge"         // 判断（条件分支）
)

// 打断模式 mode
const (
	ModeBargeIn     = "barge_in"     // 支持打断（默认）
	ModeNoBargeIn   = "no_barge_in"  // 不打断
	ModeDemandBarge = "demand_barge" // 按需打断
)

// 节点动作 action
const (
	ActionNext      = "next"       // 下一个
	ActionGoto      = "goto"       // 跳转
	ActionRepeat    = "repeat"     // 再说一遍
	ActionHangup    = "hangup"     // 挂断
	ActionTransfer  = "transfer"   // 转人工
	ActionRetain    = "retain"     // 挽留
	ActionAPICall   = "api_call"   // 外部请求
	ActionAskBack   = "ask_back"   // 反问
	ActionDTMF      = "dtmf"       // 按键识别
	ActionJumpFlow  = "jump_flow"  // 跳转流程
	ActionSeatGroup = "seat_group" // 座席组
)

// 全局节点 ID（对标 process.go node=-1/-2/-5/-6）
const (
	GlobalNodeMismatch = "__mismatch__" // 全局不匹配
	GlobalNodeSilence  = "__silence__"  // 全局静音
	GlobalNodePublic   = "__public__"   // 全局公共节点
)

// =============================================================================
// YAML 结构
// =============================================================================

// FlowConfig 整个流程文件
type FlowConfig struct {
	Entry   string              `yaml:"entry"`   // 入口节点 ID
	RootID  int64               `yaml:"root_id"` // 父模板 ID（0=独立）
	Nodes   map[string]FlowNode `yaml:"nodes"`
	Globals *FlowGlobals        `yaml:"globals"` // 全局节点
}

// FlowGlobals 全局节点体系
type FlowGlobals struct {
	Mismatch string `yaml:"mismatch"` // 全局不匹配节点 ID（单条捷径字段）
	Silence  string `yaml:"silence"`  // 全局静音节点 ID（单条捷径字段）
	Public   string `yaml:"public"`   // 全局公共节点 ID（已废弃，用关键词 * 代替）

	// 多条候选：每次命中随机选一条播放，避免同一句兜底反复出现。
	// 长度 > 1 时优先于上面的单条字段。
	MismatchList []string `yaml:"mismatch_list"`
	SilenceList  []string `yaml:"silence_list"`

	// 全局节点规则（价格 / 区域 / 周期 等）：按 Seq 顺序匹配，命中即跳转
	GlobalNodes []FlowGlobalRule `yaml:"global_nodes"`
}

// FlowGlobalRule 一条全局节点规则：任何节点上都能命中的意图 → 跳转
type FlowGlobalRule struct {
	Label string `yaml:"label"` // 名称，如「价格」「区域」「周期」
	Match string `yaml:"match"` // 关键词或正则（`*` 已在导出时翻译为 `.*`）
	Goto  string `yaml:"goto"`  // 命中后进入的节点
	Seq   int    `yaml:"seq"`   // 先后顺序，小的先匹配
}

// FlowNode 单个节点（三维配置）
type FlowNode struct {
	// 基础
	Name string `yaml:"name"` // 显示名
	Desc string `yaml:"desc"` // 描述

	// node_type：节点内容
	NodeType string        `yaml:"node_type"` // audio_file / tts_text / mixed
	Contents []FlowContent `yaml:"contents"`  // 多段内容（mixed 时按 order 播）

	// 兼容旧版：单句 say
	Say string `yaml:"say"` // 单句提示语（无 contents 时用）

	// scene：场景意向
	Scene string `yaml:"scene"` // positive/negative/strong_reject/...

	// mode：打断方式
	Mode string `yaml:"mode"` // barge_in/no_barge_in/demand_barge

	// b_interrupt：打断节点标记
	BInterrupt bool `yaml:"b_interrupt"` // 打断后跳回此节点

	// 关键词路由
	Keys          []FlowKey `yaml:"keys"`
	AdjustKeyword string    `yaml:"adjust_keyword"` // 动态关键词

	// 动作
	Action *FlowAction `yaml:"action"`

	// 时序参数
	MinSpeakMs     int     `yaml:"min_speak_ms"`
	MinPauseMs     int     `yaml:"min_pause_ms"`
	MaxWaitingMs   int     `yaml:"max_waiting_ms"`
	MaxRecordingMs int     `yaml:"max_recording_ms"`
	Gain           float64 `yaml:"gain"`
	Retry          int     `yaml:"retry"`

	// 不匹配兜底
	Fallback *FlowFallback `yaml:"fallback"`
}

// FlowContent 节点内的一段内容
type FlowContent struct {
	Order      int     `yaml:"order"`
	Type       string  `yaml:"type"`        // audio_file / tts_text
	Text       string  `yaml:"text"`        // tts_text 时
	AudioPath  string  `yaml:"audio_path"`  // audio_file 时
	SpeechRate float64 `yaml:"speech_rate"` // 语速 0.5~2.0
}

// FlowKey 关键词匹配 → 跳转
type FlowKey struct {
	Match  string `yaml:"match"`
	Goto   string `yaml:"goto"`
	Weight int    `yaml:"weight"` // 优先级（默认 0）
}

// FlowAction 节点动作
type FlowAction struct {
	Type      string `yaml:"type"`
	Dest      string `yaml:"dest"`       // transfer 目标：分机号 / queue:<队列名> / SIP URI
	DestKind  string `yaml:"dest_kind"`  // extension / group / manual（空=按 dest 自动判别）
	DestGroup string `yaml:"dest_group"` // 历史字段：座席组名（seat_group 动作）
	URL       string `yaml:"url"`        // api_call
	Method    string `yaml:"method"`     // api_call method
	Params    string `yaml:"params"`     // api_call params
	Digits    string `yaml:"digits"`     // dtmf 按键映射
	FlowID    string `yaml:"flow_id"`    // jump_flow
}

// FlowFallback 不匹配兜底
type FlowFallback struct {
	RepeatMax int    `yaml:"repeat_max"`
	After     string `yaml:"after"`
}

// =============================================================================
// 运行时动作
// =============================================================================

// FlowActionResult 一次识别后的决策结果
type FlowActionResult struct {
	Type      string // say / transfer / hangup / goto / repeat / api_call / dtmf / jump_flow
	Say       string // 要放音的文本（多段拼接）
	Dest      string // transfer 目标
	DestGroup string // transfer 座席组
	NextID    string // goto 的下一个节点 ID
	URL       string // api_call
	Method    string
	Params    string
	Intent    string // scene 识别结果（回填意向）
}

// =============================================================================
// FlowRuntime — 每通来电一个实例
// =============================================================================

type FlowRuntime struct {
	cfg         *FlowConfig
	mu          sync.Mutex
	currentID   string
	mismatchCnt int
	intent      string // 累计意向（positive/negative/...）
}

func NewFlowRuntime(cfg *FlowConfig) *FlowRuntime {
	if cfg == nil || cfg.Entry == "" || cfg.Nodes == nil {
		return nil
	}
	if _, ok := cfg.Nodes[cfg.Entry]; !ok {
		return nil
	}
	return &FlowRuntime{
		cfg:       cfg,
		currentID: cfg.Entry,
	}
}

// CurrentSay 返回当前节点的提示语（进入节点时放音）
func (f *FlowRuntime) CurrentSay() string {
	f.mu.Lock()
	defer f.mu.Unlock()
	if n, ok := f.cfg.Nodes[f.currentID]; ok {
		return nodeSay(n)
	}
	return ""
}

// CurrentID 当前节点 ID
func (f *FlowRuntime) CurrentID() string {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.currentID
}

// CurrentMode 当前节点打断模式（主循环 barge-in 用）
func (f *FlowRuntime) CurrentMode() string {
	f.mu.Lock()
	defer f.mu.Unlock()
	if n, ok := f.cfg.Nodes[f.currentID]; ok && n.Mode != "" {
		return n.Mode
	}
	return ModeBargeIn // 默认
}

// CurrentAction 当前节点自带动作（进入节点时检查 transfer/hangup）
func (f *FlowRuntime) CurrentAction() *FlowAction {
	f.mu.Lock()
	defer f.mu.Unlock()
	if n, ok := f.cfg.Nodes[f.currentID]; ok {
		return n.Action
	}
	return nil
}

// CurrentContents 当前节点的内容段（运行时按 order 顺序拼接放音：
// tts_text 走 TTS 合成，audio_file 读录音文件，两者混播）
func (f *FlowRuntime) CurrentContents() []FlowContent {
	f.mu.Lock()
	defer f.mu.Unlock()
	if n, ok := f.cfg.Nodes[f.currentID]; ok {
		return n.Contents
	}
	return nil
}

// Intent 返回累计意向（话单回填用）
func (f *FlowRuntime) Intent() string {
	f.mu.Lock()
	defer f.mu.Unlock()
	return f.intent
}

// OnTranscript 识别结果 → 决策
func (f *FlowRuntime) OnTranscript(transcript string) FlowActionResult {
	f.mu.Lock()
	defer f.mu.Unlock()

	node, ok := f.cfg.Nodes[f.currentID]
	if !ok {
		return FlowActionResult{Type: ActionHangup}
	}

	// 记录 scene（意向分级）
	if node.Scene != "" && node.Scene != SceneUnknown {
		f.intent = node.Scene
	}

	// 1. 关键词匹配（按 weight 降序）
	type matchResult struct {
		key FlowKey
		idx int
	}
	var matches []matchResult
	for i, k := range node.Keys {
		if k.Match == "" {
			continue
		}
		re, err := regexp.Compile("(?i)" + normalizeKeyRegex(k.Match))
		if err != nil {
			continue
		}
		if re.MatchString(transcript) {
			matches = append(matches, matchResult{key: k, idx: i})
		}
	}
	if len(matches) > 0 {
		// 取 weight 最大的
		best := matches[0]
		for _, m := range matches[1:] {
			if m.key.Weight > best.key.Weight {
				best = m
			}
		}
		f.mismatchCnt = 0
		if next, ok := f.cfg.Nodes[best.key.Goto]; ok {
			f.currentID = best.key.Goto
			return FlowActionResult{
				Type:   ActionGoto,
				Say:    nodeSay(next),
				NextID: best.key.Goto,
				Intent: f.intent,
			}
		}
		return FlowActionResult{Type: ActionRepeat, Say: nodeSay(node), Intent: f.intent}
	}

	// 1.5 全局节点规则（价格 / 区域 / 周期…）：任何节点上都能命中，按 Seq 顺序取第一条
	if f.cfg.Globals != nil {
		for _, r := range f.cfg.Globals.GlobalNodes {
			if r.Match == "" || r.Goto == "" {
				continue
			}
			if _, ok := f.cfg.Nodes[r.Goto]; !ok {
				continue
			}
			re, err := regexp.Compile("(?i)" + normalizeKeyRegex(r.Match))
			if err != nil || !re.MatchString(transcript) {
				continue
			}
			target := f.cfg.Nodes[r.Goto]
			f.mismatchCnt = 0
			f.currentID = r.Goto
			return FlowActionResult{
				Type:   ActionGoto,
				Say:    nodeSay(target),
				NextID: r.Goto,
				Intent: f.intent,
			}
		}
	}

	// 2. 不匹配兜底
	f.mismatchCnt++
	retry := node.Retry
	if retry <= 0 {
		retry = 2
	}
	if node.Fallback != nil {
		max := node.Fallback.RepeatMax
		if max <= 0 {
			max = retry
		}
		if f.mismatchCnt >= max {
			if after, ok := f.cfg.Nodes[node.Fallback.After]; ok {
				f.mismatchCnt = 0
				f.currentID = node.Fallback.After
				return FlowActionResult{
					Type:   ActionGoto,
					Say:    nodeSay(after),
					NextID: node.Fallback.After,
					Intent: f.intent,
				}
			}
		}
		return FlowActionResult{Type: ActionRepeat, Say: nodeSay(node), Intent: f.intent}
	}

	// 无 fallback → 全局不匹配节点（多条候选时随机选一条）
	if f.cfg.Globals != nil {
		if id := f.pickGlobalNode(f.cfg.Globals.MismatchList, f.cfg.Globals.Mismatch); id != "" {
			if gm, ok := f.cfg.Nodes[id]; ok {
				f.mismatchCnt = 0
				f.currentID = id
				return FlowActionResult{
					Type:   ActionGoto,
					Say:    nodeSay(gm),
					NextID: id,
					Intent: f.intent,
				}
			}
		}
	}

	return FlowActionResult{Type: ActionRepeat, Say: nodeSay(node), Intent: f.intent}
}

// OnSilence 静音超时 → 进入全局静音节点（多条候选时随机选一条）。
// 调用方为主循环的静音计时器；没有配置静音节点时返回零值（Type 为空）。
func (f *FlowRuntime) OnSilence() FlowActionResult {
	f.mu.Lock()
	defer f.mu.Unlock()

	if f.cfg.Globals != nil {
		if id := f.pickGlobalNode(f.cfg.Globals.SilenceList, f.cfg.Globals.Silence); id != "" {
			sn, ok := f.cfg.Nodes[id]
			if ok {
				f.currentID = id
				return FlowActionResult{
					Type:   ActionGoto,
					Say:    nodeSay(sn),
					NextID: id,
					Intent: f.intent,
				}
			}
		}
	}
	node, ok := f.cfg.Nodes[f.currentID]
	if !ok {
		return FlowActionResult{Type: ActionHangup}
	}
	return FlowActionResult{Type: ActionRepeat, Say: nodeSay(node), Intent: f.intent}
}

// pickGlobalNode 从全局候选里随机选一个「配置中真实存在」的节点：
// 优先使用多候选列表（list），否则回落到单条字段（single）。
// 返回 "" 表示没有可用候选。
func (f *FlowRuntime) pickGlobalNode(list []string, single string) string {
	cands := list
	if len(cands) == 0 {
		if single == "" {
			return ""
		}
		cands = []string{single}
	}
	valid := make([]string, 0, len(cands))
	for _, id := range cands {
		if id == "" {
			continue
		}
		if _, ok := f.cfg.Nodes[id]; ok {
			valid = append(valid, id)
		}
	}
	switch len(valid) {
	case 0:
		return ""
	case 1:
		return valid[0]
	default:
		return valid[rand.Intn(len(valid))]
	}
}

// normalizeKeyRegex 把话术里习惯写的通配翻译成正则：`*` → `.*`，`*客服*` → `.*客服.*`
func normalizeKeyRegex(p string) string {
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

// nodeSay 从节点提取提示语（优先 contents，其次 say）
func nodeSay(n FlowNode) string {
	if len(n.Contents) > 0 {
		var sb strings.Builder
		for _, c := range n.Contents {
			if c.Type == "tts_text" && c.Text != "" {
				if sb.Len() > 0 {
					sb.WriteString("。")
				}
				sb.WriteString(c.Text)
			}
			// audio_file 类型不拼文字（主循环自己处理）
		}
		return sb.String()
	}
	return n.Say
}

// =============================================================================
// 流程文件加载
// =============================================================================

func LoadFlowConfig(path string) (*FlowConfig, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, fmt.Errorf("read flow file %s: %w", path, err)
	}
	var cfg FlowConfig
	if err := yaml.Unmarshal(data, &cfg); err != nil {
		return nil, fmt.Errorf("parse flow yaml %s: %w", path, err)
	}
	if cfg.Entry == "" || cfg.Nodes == nil {
		return nil, fmt.Errorf("flow %s: missing entry or nodes", path)
	}
	if _, ok := cfg.Nodes[cfg.Entry]; !ok {
		return nil, fmt.Errorf("flow %s: entry node %q not found", path, cfg.Entry)
	}
	return &cfg, nil
}

// =============================================================================
// 内置默认流程（demo）
// =============================================================================

func DefaultFlowConfig() *FlowConfig {
	yamlData := `
entry: welcome
nodes:
  welcome:
    name: 开场白
    node_type: tts_text
    say: "你好，我是智能客服，请问需要什么帮助？"
    scene: unknown
    mode: barge_in
    keys:
      - match: "人工|客服|转人工|0"
        goto: transfer_node
        weight: 1
      - match: "账单|话费|余额"
        goto: bill
    fallback:
      repeat_max: 2
      after: goodbye
  bill:
    name: 账单查询
    node_type: tts_text
    say: "您的账单已发送至您的手机，请查收。"
    scene: key_node
    keys:
      - match: "人工|客服|转人工"
        goto: transfer_node
      - match: "再见|拜拜|挂断"
        goto: goodbye
    fallback:
      repeat_max: 1
      after: goodbye
  transfer_node:
    name: 转人工
    node_type: tts_text
    say: "正在为您转接人工座席，请稍候。"
    action:
      type: transfer
      dest: "1001"
  goodbye:
    name: 结束语
    node_type: tts_text
    say: "感谢您的来电，再见。"
    action:
      type: hangup
`
	var cfg FlowConfig
	if err := yaml.Unmarshal([]byte(yamlData), &cfg); err != nil {
		return nil
	}
	return &cfg
}

// =============================================================================
// 工具函数
// =============================================================================

func FlowSummary(cfg *FlowConfig) string {
	if cfg == nil {
		return "(nil)"
	}
	var sb strings.Builder
	sb.WriteString(fmt.Sprintf("entry=%s nodes=%d root_id=%d\n", cfg.Entry, len(cfg.Nodes), cfg.RootID))
	for id, n := range cfg.Nodes {
		sb.WriteString(fmt.Sprintf("  - %s: name=%q type=%s scene=%s mode=%s keys=%d",
			id, n.Name, n.NodeType, n.Scene, n.Mode, len(n.Keys)))
		if n.Action != nil {
			sb.WriteString(fmt.Sprintf(" action=%s", n.Action.Type))
		}
		if n.BInterrupt {
			sb.WriteString(" [b_interrupt]")
		}
		if n.Fallback != nil {
			sb.WriteString(fmt.Sprintf(" fallback=repeat%d→%s", n.Fallback.RepeatMax, n.Fallback.After))
		}
		sb.WriteString("\n")
	}
	if cfg.Globals != nil {
		sb.WriteString(fmt.Sprintf("  globals: mismatch=%s silence=%s public=%s\n",
			cfg.Globals.Mismatch, cfg.Globals.Silence, cfg.Globals.Public))
	}
	return sb.String()
}
