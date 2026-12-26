// Package session 实现 SessionManager — 每通电话一个 Session，管 FSM + 完整对话主循环。
//
// RunTurn 完整链路（P1 完成）:
//
//	ASR → SkillRouter.Route(userText) → systemPrompt(skill) → LLM Chat
//	→ BoundaryChecker.Check(sessCtx, LLMReply, safetyCfg) → TTS / Transfer
package session

import (
	"context"
	"fmt"
	"log/slog"
	"sync"
	"sync/atomic"
	"time"

	"event_client/ai_agent/internal/boundary"
	"event_client/ai_agent/internal/flow"
	"event_client/ai_agent/internal/intent"
)

// =============================================================================
// FSM States
// =============================================================================

const (
	StateGreeting     = "greeting"     // 欢迎语 TTS 播报中
	StateListening    = "listening"    // 等用户说话（ASR）
	StateThinking     = "thinking"     // LLM 推理中
	StateSpeaking     = "speaking"     // TTS 播报 AI 回复中
	StateTransferring = "transferring" // 转接人工中
	StateEnded        = "ended"
)

// =============================================================================
// Data Structures
// =============================================================================

type ChatTurn struct {
	Role    string `json:"role"`
	Content string `json:"content"`
}

// SessionContext — 给 boundary/boundary + intent/skill 用的核心结构
type SessionContext struct {
	SessionID   string
	TenantID    string
	CallID      string
	ScenarioID  string
	Direction     string // inbound|outbound
	OriginNumber  string // 主叫号码（inbound=客户号码, outbound=外呼显示主叫）
	Destination   string // 被叫号码（inbound=路由号码, outbound=客户号码）
	LineGroup     string

	// 对话
	CurrentSkill string
	Confidence   float64
	Transcript   string // 当前轮用户说的话
	ChatHistory  []ChatTurn

	// RAG
	RAGUsed    bool
	ChunkCount int

	// FSM
	State        string
	StartTime    time.Time
	EndTime      time.Time
	IntentLevel  string
	Badcase      bool
	TransferDest string

	// --- 呼入路由 / 话术流程（route_rules → scenarios → flow_templates 解析后注入）---
	// Greeting 非空时替代固定欢迎语；Flow 非空时整通电话走节点话术流程（不再走 LLM）。
	// Flow 是 per-call 实例（游标状态），由 cmd/agent 的 inboundRouter 每通新建。
	Greeting string         `json:"-"`
	Flow     *flow.Flow     `json:"-"`
}

// Provider 依赖（由 daemon.SseGateway 组装注入）
//
// 完整 RunTurn 链路:
//
//	ASR → SkillRouter → systemPrompt(skill) → LLM Chat → BoundaryChecker → TTS/Transfer
//
// 其中 SkillRouter / BoundaryChecker / SafetyConfig 都是可选的（nil 时走降级路径）。
// 降级策略:
//   - SkillRouter=nil → 跳过 skill 路由，用 DefaultSystemPrompt
//   - BoundaryChecker=nil 或 SafetyConfig.BoundaryMode="disabled" → 跳过边界检查
//   - LLMChat=nil → mock reply（开发用）
//   - VadCheck=nil → passthrough 模式（Provider 自带 VAD，Go 端全量累积）
type SessionDeps struct {
	// --- 核心 Provider 接口（必需） ---
	ASRRecognize    func(ctx context.Context, audio []byte) (string, error)
	LLMChat         func(ctx context.Context, systemPrompt, userText string, history []ChatTurn) (string, bool, error)
	TTSSynthesize   func(ctx context.Context, text string) ([]byte, error)
	TransferRequest func(ctx context.Context, callID, dest string) error

	// --- C 侧 VAD 检测（可选，nil 则 passthrough 模式） ---
	// 返回: (aLegSpeech bool, aLegRMS int, bLegSpeech bool, bLegRMS int, err error)
	VadCheck       func(ctx context.Context) (bool, int, bool, int, error)
	BargeInEnabled bool
	BargeInRMS     int

	// --- Skill 路由（可选，nil 时跳过） ---
	SkillRouter *intent.SkillRouter
	// SkillSystemPrompt 根据 skill_id + scenario_id 返回 SystemPrompt
	// 若 SkillRouter=nil 或没匹配到 skill，会 fallback 到 DefaultSystemPrompt
	SkillSystemPrompt   func(skillID, scenarioID string) string
	DefaultSystemPrompt string // 兜底 prompt（默认值: "你是 AI 客服助手..."）

	// --- 边界检查（可选，nil 时跳过） ---
	BoundaryChecker *boundary.BoundaryChecker
	SafetyConfig    boundary.SafetyConfig // 当前 session 用的安全配置（从 tenant config 转来）

	// --- Badcase 收集器（可选，nil 时跳过） ---
	// BoundaryResult 被拦截时 async 写 boundary_events 表
	BadcaseCollector func(ctx context.Context, ev BoundaryEventRecord)

	// --- 数据库事件回调（可选，nil 时跳过） ---
	// 由 cmd/agent/main.go 注入 pg.SessionEventRepo.Save —— 让观察台 SSE 不再只靠 poller 兜底。
	// eventType 取值参考 pg/schema.go agent_session_events.event_type 注释:
	//   greeting_done | asr_done | llm_done | tts_start | tts_done | boundary_blocked | transfer_start | session_end
	// leg 取值 A | B | SYS；seq 由 Session 内部原子递增；data 放诊断字段。
	OnSessionEvent func(ctx context.Context, sessionID, tenantID, callID string, seq int64, eventType, leg string, data map[string]any)

	// --- agent_sessions 主表生命周期写入（可选，nil 时跳过） ---
	// Upsert — NewSession 刚创建时调。让 agent_sessions 有 row（ON CONFLICT DO NOTHING）。
	// main.go 包装 pg.SessionRepo.UpsertSession，fire-and-forget。
	OnSessionUpsert func(ctx context.Context, sess *SessionContext)

	// Finish — Run() defer 里调。补全 final_intent / duration / status / badcase。
	// sess 已经是最终状态（State=ended, EndTime 已设, CurrentSkill 就是 final_intent）。
	OnSessionFinish func(ctx context.Context, sess *SessionContext, terminationReason string)

	// --- 事件回调（可选） ---
	OnBoundaryEvent func(ctx *SessionContext, eventType, action, safeText string)
	OnIntentChange  func(ctx *SessionContext, newSkill string, confidence float64)
	OnSessionEnd    func(ctx *SessionContext)
}

// BoundaryEventRecord — RunTurn 拦截后 async 写 DB 的最小载荷
// 和 pg.BoundaryEvent 独立定义（避免 session → pg 循环依赖）
type BoundaryEventRecord struct {
	SessionID    string
	TenantID     string
	CallID       string
	BoundaryType string
	Action       string
	ActionDest   string
	OriginalText string
	SafeText     string
}

// =============================================================================
// Session — 单通电话会话
// =============================================================================

type Session struct {
	ctx    context.Context
	cancel context.CancelFunc
	mu     sync.Mutex

	Sess *SessionContext
	deps SessionDeps

	// 输入/输出通道（和 SSE Gateway 对接）
	InAudio  chan []byte   // nsbc WebSocket 下来的用户音频
	OutAudio chan []byte   // TTS 合成后给 nsbc 播放
	End      chan struct{} // CALL_END 信号（close 语义：关闭后所有接收方立即返回）
	endOnce  sync.Once

	// --- VAD + Sentence Buffering 状态 ---
	sentenceActive       bool      // 当前正在积累一句
	sentenceBuf          []byte    // PCM16_LE 8kHz 累积
	sentenceSilenceStart time.Time // 静音开始时间（用于 grace period）

	// --- TTS 播放状态（跨 goroutine：Session 主循环 ↔ daemon 播放器）---
	// ttsPlaying: speak() 置 true，daemon 播放器播完/被打断后 MarkPlaybackDone 置 false
	// bargeIn:    VAD ticker 检测到用户抢话时置 true，daemon 播放器每帧 ConsumeBargeIn 消费
	ttsPlaying   atomic.Bool
	bargeIn      atomic.Bool
	lastTTSBytes atomic.Int64

	// --- DB 事件 seq 计数器（per-session，原子递增）---
	seq atomic.Int64

	// --- 话术流程播报节流（防重复播同一节点）---
	// 未匹配时 flow 会重播当前节点；若 ASR 连续给出噪声结果，会把同一句话术
	// 连播多次。这里限制同一节点最小间隔，超过才允许再次播报。
	flowSayAt   time.Time
	flowSayNode string
	// 同一节点"没听清"提示语只播一次（避免提示语也变成复读机）
	flowPromptNode string
}

// greetingText — 开场白（固定文本，可跨通话预合成缓存，避免每通电话阻塞等 TTS）
const greetingText = "你好，我是智能客服，请问有什么能帮您？"

// greetingCache — 开场白 TTS 音频缓存（text → PCM16_LE 8kHz）
var greetingCache sync.Map

// flowReplayGap — 同一节点「未匹配重播」的最小间隔
const flowReplayGap = 3 * time.Second

// flowRepromptText — 连续未匹配、不再重播整段话术时的提示语
const flowRepromptText = "抱歉，我没有听清，请您再说一遍好吗？"

// vadGracePeriod 静音后多少 ms 真正切句 flush（简易版 400ms）
const vadGracePeriod = 400 * time.Millisecond

// maxHistoryTurns 送给 LLM 的最大历史轮数（user+assistant = 1 轮）
const maxHistoryTurns = 10

// vadBufMaxBytes 单句 PCM16_LE 8kHz 上限（~5s 音频 × 16000 bytes/s = 80KB，留安全裕度）
const vadBufMaxBytes = 80_000

func NewSession(ctx context.Context, sess *SessionContext, deps SessionDeps) *Session {
	ctx, cancel := context.WithCancel(ctx)
	s := &Session{
		ctx:      ctx,
		cancel:   cancel,
		Sess:     sess,
		deps:     deps,
		InAudio:  make(chan []byte, 64), // 20ms/帧，64 帧 ≈ 1.28s 缓冲（ASR/LLM 阻塞期间不丢帧）
		OutAudio: make(chan []byte, 4),
		End:      make(chan struct{}),
	}
	sess.StartTime = time.Now()
	sess.State = StateGreeting

	// --- agent_sessions 主表 INSERT (fire-and-forget) ---
	// main.go 没注入 OnSessionUpsert 则跳过。
	if deps.OnSessionUpsert != nil {
		go func() {
			defer func() { _ = recover() }()
			ctx2, cancel2 := context.WithTimeout(context.Background(), 2*time.Second)
			defer cancel2()
			deps.OnSessionUpsert(ctx2, sess)
		}()
	}

	return s
}

// Close — 主动关闭 Session（cancel context + 设 State=Ended）。
// 可在 Run() 外部调用（比如 SSE CALL_END 到达时）。幂等。
func (s *Session) Close() {
	s.SignalEnd()
	s.cancel()
	s.mu.Lock()
	if s.Sess.EndTime.IsZero() {
		s.Sess.EndTime = time.Now()
	}
	s.Sess.State = StateEnded
	s.mu.Unlock()
}

// SignalEnd — 通知"通话结束"。close 语义而不是 channel send：
// 播放器 / Run / runCall 多个接收方都能同时看到，不会有谁抢走信号。
func (s *Session) SignalEnd() {
	s.endOnce.Do(func() { close(s.End) })
}

// Run — 主循环（每个 Session 一个 goroutine）
//
// VAD ticker 驱动，永不阻塞（简易版 main.go L785-L954 模式）:
//
//	┌─ VAD ticker (100ms) ──────────────────────────────────┐
//	│ VadCheck(ctx) → (aSpeech, aRMS, bSpeech, bRMS)       │
//	│  · sentenceActive 门控 sentenceBuf 累积               │
//	│  · 静音 → grace period 400ms → needFlush=true         │
//	│  · barge-in: 用户说话 + ttsPlaying → 标记打断         │
//	└───────────────────────────────────────────────────────┘
//	┌─ 主循环尾部 ──────────────────────────────────────────┐
//	│ if needFlush:                                          │
//	│   ASR(sentenceBuf) → transcript                        │
//	│   RunTurn(transcript)                                  │
//	│                                                        │
//	│ select 拉 InAudio (PCM16_LE 8kHz) → sentenceBuf 累积  │
//	└───────────────────────────────────────────────────────┘
func (s *Session) Run() error {
	defer func() {
		s.mu.Lock()
		s.Sess.EndTime = time.Now()
		prevState := s.Sess.State // 先抓前一状态（transferring 时 termination_reason 是 transfer）
		s.Sess.State = StateEnded
		s.mu.Unlock()
		// 最后一句也要 flush 掉（CALL_END 时用户可能刚说完）
		if s.sentenceActive && len(s.sentenceBuf) > 0 {
			s.flushAndRecognize("CALL_END")
		}
		if s.deps.OnSessionEnd != nil {
			s.deps.OnSessionEnd(s.Sess)
		}

		// DB: agent_session_events 流水
		s.fireEvent("session_end", "SYS", map[string]any{
			"duration_ms": s.Sess.EndTime.Sub(s.Sess.StartTime).Milliseconds(),
			"badcase":     s.Sess.Badcase,
		})

		// DB: agent_sessions 主表 UPDATE（最终快照）
		terminationReason := "normal"
		if prevState == StateTransferring || s.Sess.TransferDest != "" {
			terminationReason = "transfer"
		}
		if s.deps.OnSessionFinish != nil {
			sessSnapshot := s.Sess // 捕获指针引用
			go func() {
				defer func() { _ = recover() }()
				ctx2, cancel2 := context.WithTimeout(context.Background(), 2*time.Second)
				defer cancel2()
				s.deps.OnSessionFinish(ctx2, sessSnapshot, terminationReason)
			}()
		}

		s.cancel()
	}()

	// --- Step 1: 欢迎语 ---
	s.mu.Lock()
	s.Sess.State = StateGreeting
	s.mu.Unlock()
	if err := s.playGreeting(); err != nil {
		slog.Warn("greeting play failed", "call", s.Sess.CallID, "err", err)
	}

	s.mu.Lock()
	s.Sess.State = StateListening
	s.mu.Unlock()

	// --- Step 2: VAD ticker + 主循环 ---
	vadTicker := time.NewTicker(100 * time.Millisecond)
	defer vadTicker.Stop()

	// Passthrough 模式（VadCheck=nil）：sentenceBuf 全量累积，手动 flush
	passthrough := s.deps.VadCheck == nil

	// 强制 flush 定时器（passthrough 模式用，每 5s 自动 flush 一次防止积压）
	// 非 passthrough 时 C 是 nil channel —— select 会永久阻塞该 case，不 panic；
	// 直接对 nil *time.Ticker 取 .C 会在第一次 select 就 nil deref（整进程崩）。
	var passthroughFlush *time.Ticker
	var passthroughFlushC <-chan time.Time
	if passthrough {
		passthroughFlush = time.NewTicker(5 * time.Second)
		passthroughFlushC = passthroughFlush.C
		defer passthroughFlush.Stop()
	}

	for {
		select {
		case <-s.ctx.Done():
			return nil
		case <-s.End:
			return nil

		// --- VAD ticker (100ms) ---
		case <-vadTicker.C:
			s.onVadTick()

		// --- passthrough 模式自动 flush ---
		case <-passthroughFlushC:
			if len(s.sentenceBuf) > 512 { // 至少 512 bytes (32ms 8kHz) 才 flush
				s.flushAndRecognize("passthrough-timer")
			}

		// --- WS 音频帧 ---
		case audio, ok := <-s.InAudio:
			if !ok {
				return nil
			}
			if len(audio) == 0 {
				continue
			}
			// 累积到 sentenceBuf（VAD sentenceActive 门控 或 passthrough 无条件）
			if passthrough || s.sentenceActive {
				s.sentenceBuf = append(s.sentenceBuf, audio...)
				// 安全上限防内存泄漏
				if len(s.sentenceBuf) > vadBufMaxBytes {
					s.flushAndRecognize("buf-max")
				}
			}
		}
	}
}

// onVadTick — 100ms ticker 调 VAD 状态，管理 sentenceActive + grace + barge-in
func (s *Session) onVadTick() {
	ctx := s.ctx
	if s.deps.VadCheck == nil {
		return // passthrough 模式由 passthroughFlush 管
	}
	aSpeech, aRMS, bSpeech, _, err := s.deps.VadCheck(ctx)
	if err != nil {
		slog.Debug("vad check error", "call", s.Sess.CallID, "err", err)
		return
	}
	nowSpeech := aSpeech || bSpeech
	playing := s.ttsPlaying.Load()

	// --- Barge-in：TTS 播放期间用户抢话（A 腿 RMS 超过阈值）→ 请求打断 ---
	if playing && s.deps.BargeInEnabled && aSpeech && aRMS >= s.deps.BargeInRMS {
		s.bargeIn.Store(true)
		slog.Info("barge-in detected", "call", s.Sess.CallID, "rms", aRMS, "threshold", s.deps.BargeInRMS)
	}

	// --- 播放期间的自激抑制：本端 TTS 回采进麦克风时 RMS 通常低于 barge-in 阈值。
	//     播放期间只承认"越过阈值"的 A 腿语音，其余（含 B 腿回采）一律当静音，
	//     否则 AI 会被自己的回声反复触发新一轮对话 ---
	if playing && !(s.deps.BargeInEnabled && aSpeech && aRMS >= s.deps.BargeInRMS) {
		nowSpeech = false
	}

	// --- Grace period 切句 ---
	if nowSpeech {
		if !s.sentenceActive {
			s.sentenceActive = true
			slog.Debug("sentence start", "call", s.Sess.CallID)
		}
		if !s.sentenceSilenceStart.IsZero() {
			// 用户继续说，取消 grace
			s.sentenceSilenceStart = time.Time{}
		}
	} else if s.sentenceActive {
		if s.sentenceSilenceStart.IsZero() {
			s.sentenceSilenceStart = time.Now()
		} else if time.Since(s.sentenceSilenceStart) >= vadGracePeriod {
			s.flushAndRecognize("vad-grace")
		}
	}
}

// flushAndRecognize — 切句 flush: sentenceBuf → ASR → RunTurn
func (s *Session) flushAndRecognize(reason string) {
	pcm := s.sentenceBuf
	if len(pcm) == 0 {
		return
	}
	s.sentenceBuf = s.sentenceBuf[:0]
	s.sentenceActive = false
	s.sentenceSilenceStart = time.Time{}

	// ★ 播放期间不送 ASR：AEC 未完全消除回声时，AI 自己的声音会被识别成用户输入
	// （实测 transcript=" o 的我的道的"），flow 未匹配就重播当前节点 → 听感上多段
	// 话术叠在一起。真 barge-in 由 daemon 播放器 ConsumeBargeIn 打断并 drain，
	// 播放器 MarkPlaybackDone 之后 ttsPlaying=false，用户的下一句才放行。
	if s.ttsPlaying.Load() {
		slog.Debug("drop sentence during TTS playback", "call", s.Sess.CallID, "reason", reason, "bytes", len(pcm))
		s.bargeIn.Store(false)
		return
	}

	if s.deps.ASRRecognize == nil {
		// mock 模式：直接把 PCM 当 transcript
		// 生产版不应该到这里
		return
	}

	slog.Debug("flush ASR", "call", s.Sess.CallID, "reason", reason, "bytes", len(pcm))
	text, err := s.deps.ASRRecognize(s.ctx, pcm)
	if err != nil {
		slog.Error("ASR recognize failed", "call", s.Sess.CallID, "err", err)
		return
	}
	if text == "" {
		return
	}
	slog.Info("ASR transcript", "call", s.Sess.CallID, "text", text)

	// DB: asr_done
	s.fireEvent("asr_done", "A", map[string]any{
		"reason":    reason,
		"pcm_bytes": len(pcm),
		"text":      text,
	})

	// 设 State → Thinking
	s.mu.Lock()
	s.Sess.Transcript = text
	s.Sess.State = StateThinking
	s.mu.Unlock()

	// 话术流程场景（教育邀约等）：节点关键词路由，不走 LLM
	if s.Sess.Flow != nil {
		if err := s.RunFlowTurn(text); err != nil {
			slog.Error("RunFlowTurn failed", "call", s.Sess.CallID, "err", err)
		}
	} else if err := s.RunTurn(text); err != nil {
		slog.Error("RunTurn failed", "call", s.Sess.CallID, "err", err)
	}

	// 回到 Listening
	s.mu.Lock()
	s.Sess.State = StateListening
	s.mu.Unlock()
}

// RunTurn — 一轮对话的完整流程（ASR 已完成 → Skill 路由 → LLM → Boundary → TTS/Transfer）
//
// 降级策略: SkillRouter / BoundaryChecker 都可为 nil；缺啥跳啥。
//
// Step 1  SkillRouter.Route(userText) → RouteResult{SkillID, Confidence, Method}
// Step 2  查 SystemPrompt（SkillSystemPrompt → DefaultSystemPrompt 兜底）
// Step 3  LLMChat(systemPrompt, userText, history)
// Step 4  BoundaryChecker.Check(sessCtx, LLMReply{Text, Confidence}, safetyCfg)
// Step 5  根据 BoundaryResult.Action 分支:
//
//	"continue" / "" → speak(reply)
//	"transfer"      → Transfer(Dest)
//	"reject"        → speak(SafeText)   (或 hangup — 由外层决定)
//	"fallback"      → speak(SafeText)
func (s *Session) RunTurn(userText string) error {
	if s.deps.LLMChat == nil {
		return fmt.Errorf("LLMChat not configured")
	}

	// --- Step 1: Skill 路由 ---
	skillID := ""
	confidence := 0.0
	routeMethod := ""
	if s.deps.SkillRouter != nil {
		r := s.deps.SkillRouter.Route(s.ctx, userText)
		skillID = r.SkillID
		confidence = r.Confidence
		routeMethod = r.Method
		slog.Debug("skill routed", "call", s.Sess.CallID, "skill", skillID, "confidence", confidence, "method", r.Method)

		s.mu.Lock()
		prevSkill := s.Sess.CurrentSkill
		s.Sess.CurrentSkill = skillID
		s.Sess.Confidence = confidence
		s.mu.Unlock()

		if prevSkill != skillID && s.deps.OnIntentChange != nil {
			s.deps.OnIntentChange(s.Sess, skillID, confidence)
		}
	}

	// --- Step 2: SystemPrompt ---
	systemPrompt := s.deps.DefaultSystemPrompt
	if systemPrompt == "" {
		systemPrompt = "你是本业务场景的 AI 客服助手。回答简洁专业，不编造信息。"
	}
	if skillID != "" && s.deps.SkillSystemPrompt != nil {
		if sp := s.deps.SkillSystemPrompt(skillID, s.Sess.ScenarioID); sp != "" {
			systemPrompt = sp
		}
	}

	// --- Step 3: LLM Chat ---
	s.mu.Lock()
	history := make([]ChatTurn, len(s.Sess.ChatHistory))
	copy(history, s.Sess.ChatHistory)
	s.mu.Unlock()

	// 上下文窗口保护 — 只带最近 N 轮（user+assistant 各一条算一轮），
	// 避免长通话把 prompt 撑爆导致 LLM 变慢/超上下文。
	if maxMsgs := maxHistoryTurns * 2; len(history) > maxMsgs {
		history = history[len(history)-maxMsgs:]
	}

	// history 格式适配: session.ChatTurn → boundary.ChatTurn（同名但独立定义，字段一致可直接转）
	bdHistory := make([]boundary.ChatTurn, len(history))
	for i, h := range history {
		bdHistory[i] = boundary.ChatTurn{Role: h.Role, Content: h.Content}
	}

	reply, ragUsed, err := s.deps.LLMChat(s.ctx, systemPrompt, userText, history)
	if err != nil {
		slog.Error("llm chat failed", "call", s.Sess.CallID, "err", err)
		return fmt.Errorf("llm chat: %w", err)
	}

	// DB: llm_done（reply 全文 — 逐轮对话表 call_logs 的 bot 消息就是它）
	s.fireEvent("llm_done", "SYS", map[string]any{
		"skill":      skillID,
		"confidence": confidence,
		"rag_used":   ragUsed,
		"reply_len":  len(reply),
		"reply":      reply,
	})

	// --- Step 4: Boundary Check ---
	// boundary.SessionContext 和 session.SessionContext 独立定义（避免循环依赖），做字段映射
	bdSess := &boundary.SessionContext{
		SessionID:      s.Sess.SessionID,
		TenantID:       s.Sess.TenantID,
		CallID:         s.Sess.CallID,
		CurrentSkill:   skillID,
		LastTranscript: userText,
		Confidence:     confidence,
		ChatHistory:    bdHistory,
		RAGUsed:        ragUsed,
		ScenarioID:     s.Sess.ScenarioID,
	}
	// 防线 6 检测 Skill 越权需要 SkillIDs + SkillTriggerWords
	if s.deps.SkillRouter != nil {
		bdSess.SkillIDs, bdSess.SkillTriggerWords = s.deps.SkillRouter.SkillsSummary()
	}

	// 置信度门控只看"真实路由到某个 skill"的那一轮：
	// Route 的 fallback（没命中任何 trigger_word，退到第一个 skill 的 0.3）并不代表
	// AI 回复不可信 —— 此时走的是 DefaultSystemPrompt 的通用回答，若仍按 0.6 门槛拦，
	// 每句都会被换成"抱歉我没能理解您"，语音客服直接废掉。所以 fallback/none 传 1.0。
	boundaryConfidence := confidence
	if routeMethod == "fallback" || routeMethod == "none" || skillID == "" {
		boundaryConfidence = 1.0
	}

	bdReply := &boundary.LLMReply{
		Text:       reply,
		Confidence: boundaryConfidence,
		UsedRAG:    ragUsed,
	}

	// SafetyConfig: 从 SessionDeps 取（tenant config 转换来的 boundary.SafetyConfig）
	safetyCfg := s.deps.SafetyConfig

	// 默认 Passed=true；BoundaryChecker=nil 或 BoundaryMode="disabled" 时直接跳过
	bdResult := boundary.BoundaryResult{Passed: true, Action: "continue"}
	if s.deps.BoundaryChecker != nil && safetyCfg.BoundaryMode != "disabled" {
		bdResult = s.deps.BoundaryChecker.Check(s.ctx, bdSess, bdReply, safetyCfg)
		slog.Debug("boundary check", "call", s.Sess.CallID, "passed", bdResult.Passed,
			"action", bdResult.Action, "safe_text", len(bdResult.SafeText))

		// DB: boundary_blocked（被拦截时写）
		if !bdResult.Passed {
			bdType := ""
			for _, ev := range bdResult.Events {
				if ev.BoundaryType != "" {
					bdType = ev.BoundaryType
					break
				}
			}
			s.fireEvent("boundary_blocked", "SYS", map[string]any{
				"boundary_type": bdType,
				"action":        bdResult.Action,
				"safe_text":     bdResult.SafeText,
			})
		}

		// 回调: 边界事件
		if len(bdResult.Events) > 0 && s.deps.OnBoundaryEvent != nil {
			for _, ev := range bdResult.Events {
				s.deps.OnBoundaryEvent(s.Sess, ev.BoundaryType, ev.Action, ev.SafeText)
			}
		}
	}

	// --- 追加对话历史（先追加再 speak/transfer，保证边界事件也入历史）---
	s.mu.Lock()
	s.Sess.RAGUsed = ragUsed
	s.Sess.ChatHistory = append(s.Sess.ChatHistory,
		ChatTurn{Role: "user", Content: userText},
		ChatTurn{Role: "assistant", Content: reply},
	)
	s.mu.Unlock()

	// --- Step 5: Badcase 收集（async, Fire-and-Forget, 不阻塞对话）---
	if !bdResult.Passed && s.deps.BadcaseCollector != nil {
		// 取最严重事件的 boundary_type（Events 里第一个就是最早触发的）
		bdType := ""
		for _, ev := range bdResult.Events {
			if ev.BoundaryType != "" {
				bdType = ev.BoundaryType
				break
			}
		}
		rec := BoundaryEventRecord{
			SessionID:    s.Sess.SessionID,
			TenantID:     s.Sess.TenantID,
			CallID:       s.Sess.CallID,
			BoundaryType: bdType,
			Action:       bdResult.Action,
			ActionDest:   bdResult.Dest,
			OriginalText: reply,
			SafeText:     bdResult.SafeText,
		}
		// 用独立 goroutine + context.Background() 避免 session ctx cancel 时写一半
		go s.deps.BadcaseCollector(context.Background(), rec)
	}

	// --- Step 6: 根据 BoundaryResult.Action 分支 ---
	return s.executeBoundaryAction(bdResult, reply)
}

// executeBoundaryAction 根据 BoundaryResult 决定 speak / transfer / reject
func (s *Session) executeBoundaryAction(bd boundary.BoundaryResult, originalReply string) error {
	switch bd.Action {
	case "continue", "":
		// 通过边界检查，播 originalReply
		return s.speak(originalReply)

	case "transfer":
		dest := bd.Dest
		if dest == "" {
			dest = s.Sess.TransferDest
		}
		slog.Info("boundary → transfer", "call", s.Sess.CallID, "dest", dest)
		if err := s.Transfer(dest); err != nil {
			slog.Error("transfer failed", "call", s.Sess.CallID, "err", err)
			return err
		}
		return nil

	case "reject":
		// 敏感词/越权拦截 — 播 SafeText（固定话术或静默）
		safe := bd.SafeText
		if safe == "" {
			safe = "抱歉，我无法回答这个问题。请问还有其他可以帮您的吗？"
		}
		slog.Warn("boundary → reject", "call", s.Sess.CallID, "safe", safe)
		return s.speak(safe)

	case "fallback":
		// 低置信度兜底 — 播 SafeText 话术
		safe := bd.SafeText
		if safe == "" {
			safe = "抱歉，我没能理解您的意思。能否换种方式描述一下？"
		}
		slog.Info("boundary → fallback", "call", s.Sess.CallID, "safe", safe)
		return s.speak(safe)

	default:
		// 未知 action — 保守播 originalReply
		slog.Warn("boundary unknown action", "action", bd.Action, "call", s.Sess.CallID)
		return s.speak(originalReply)
	}
}

// playGreeting — 播欢迎语
//
// 优先级：话术流程入口节点（node_0）> 场景 greeting（scenarios.greeting）> 固定欢迎语。
func (s *Session) playGreeting() error {
	if s.Sess.Flow != nil {
		step := s.Sess.Flow.Start()
		slog.Info("flow greeting", "call", s.Sess.CallID, "node", step.Node, "say_len", len(step.Say))
		// say 为空也要执行节点动作（可能是纯 hangup 节点）
		if step.Say != "" {
			if err := s.speak(step.Say); err != nil {
				return err
			}
			s.flowSayNode, s.flowSayAt = step.Node, time.Now()
		}
		return s.applyFlowAction(step.Action)
	}
	text := s.Sess.Greeting
	if text == "" {
		text = greetingText
	}
	return s.speak(text)
}

// RunFlowTurn — 话术流程一轮（ASR 结果 → 节点跳转 → 播报 → 节点动作）
func (s *Session) RunFlowTurn(userText string) error {
	step := s.Sess.Flow.Next(userText)
	s.mu.Lock()
	s.Sess.State = StateSpeaking
	s.mu.Unlock()

	slog.Info("flow turn", "call", s.Sess.CallID, "node", step.Node, "matched", step.Matched,
		"say_len", len(step.Say), "action", step.Action.Type)
	// llm_done 事件语义沿用：reply 字段填节点话术，观察台/通话记录可直接看到播报内容
	s.fireEvent("llm_done", "SYS", map[string]any{
		"skill":      "",
		"confidence": 1.0,
		"rag_used":   false,
		"flow_node":  step.Node,
		"matched":    step.Matched,
		"reply_len":  len(step.Say),
		"reply":      step.Say,
	})

	if step.Say == "" {
		// flow 已停止重播（连续未匹配超过上限）：说一句提示语，只播一次
		if s.flowPromptNode != step.Node {
			s.flowPromptNode = step.Node
			if err := s.speak(flowRepromptText); err != nil {
				return err
			}
		}
		return s.applyFlowAction(step.Action)
	}

	if step.Say != "" {
		// 同一节点重播节流：未匹配时 flow 会重播当前节点，噪声 ASR 会让同一句话术
		// 连播多次（听起来像两套话术混在一起）。短时间内只播一次。
		if !step.Matched && step.Node == s.flowSayNode && time.Since(s.flowSayAt) < flowReplayGap {
			slog.Info("flow replay skipped (throttle)", "call", s.Sess.CallID, "node", step.Node)
		} else {
			if err := s.speak(step.Say); err != nil {
				return err
			}
			s.flowSayNode, s.flowSayAt = step.Node, time.Now()
		}
	}
	return s.applyFlowAction(step.Action)
}

// applyFlowAction — 节点动作：hangup 等播完再挂；transfer 直接转人工
func (s *Session) applyFlowAction(a flow.Action) error {
	switch a.Type {
	case "hangup":
		slog.Info("flow → hangup", "call", s.Sess.CallID)
		s.hangupAfterPlayback()
		return nil
	case "transfer":
		slog.Info("flow → transfer", "call", s.Sess.CallID, "dest", a.Dest)
		return s.Transfer(a.Dest)
	}
	return nil
}

// hangupAfterPlayback — 等 TTS 播放结束再挂断。
// OutAudio 只是入队，立即 SignalEnd 会让 daemon 播放器中途退出，告别语被掐掉。
func (s *Session) hangupAfterPlayback() {
	go func() {
		defer func() { _ = recover() }()
		deadline := time.Now().Add(10 * time.Second)
		for time.Now().Before(deadline) && s.ttsPlaying.Load() {
			time.Sleep(100 * time.Millisecond)
		}
		// 播放器已推完最后一帧，再留 200ms 给 C 侧 jitter buffer
		time.Sleep(200 * time.Millisecond)
		s.SignalEnd()
	}()
}

// listenAndRecognize — Listening 态：等音频 → ASR
func (s *Session) listenAndRecognize() (string, error) {
	// 等超时 15s
	timer := time.NewTimer(15 * time.Second)
	defer timer.Stop()

	for {
		select {
		case <-s.End:
			return "", fmt.Errorf("call ended")
		case <-s.ctx.Done():
			return "", fmt.Errorf("context cancelled")
		case <-timer.C:
			return "", fmt.Errorf("listen timeout")
		case audio := <-s.InAudio:
			if s.deps.ASRRecognize == nil {
				return string(audio), nil // mock
			}
			text, err := s.deps.ASRRecognize(s.ctx, audio)
			if err != nil {
				return "", err
			}
			if text != "" {
				return text, nil
			}
		}
	}
}

// speak — Thinking → Speaking → TTS
//
// 只负责合成 + 把整段 PCM 塞进 OutAudio；真正的实时节奏播放由 daemon 播放器负责
// （ws 单帧 ≤2048B，必须切片 + 40ms 节奏推给 C 侧），播放结束后 daemon 调
// MarkPlaybackDone 复位 ttsPlaying。
func (s *Session) speak(text string) error {
	s.mu.Lock()
	s.Sess.State = StateSpeaking
	s.mu.Unlock()

	// DB: tts_start（text = 真正播出去的话术，边界拦截后可能与 llm_done.reply 不同）
	s.fireEvent("tts_start", "B", map[string]any{
		"text_len": len(text),
		"text":     text,
	})

	if s.deps.TTSSynthesize == nil {
		return nil
	}

	// 开场白命中缓存 → 零等待（本地 ASR/TTS 合成一次 1~2s，短通话会被拖死）
	if text == greetingText {
		if v, ok := greetingCache.Load(greetingText); ok {
			if pcm, _ := v.([]byte); len(pcm) > 0 {
				return s.playPCM(pcm)
			}
		}
	}

	audio, err := s.deps.TTSSynthesize(s.ctx, text)
	if err != nil {
		return fmt.Errorf("tts: %w", err)
	}
	if text == greetingText && len(audio) > 0 {
		greetingCache.Store(greetingText, audio)
	}
	return s.playPCM(audio)
}

// playPCM — 把一整段 PCM16_LE 8kHz 交给 daemon 播放器，并进入"播放中"态
func (s *Session) playPCM(audio []byte) error {
	if len(audio) == 0 {
		return nil
	}

	s.lastTTSBytes.Store(int64(len(audio)))
	s.bargeIn.Store(false)
	s.ttsPlaying.Store(true)

	// 兜底看门狗：daemon 播放器异常（ws 卡死/goroutine 丢失）时也必须复位，
	// 否则 ttsPlaying 永远为 true，VAD 抑制逻辑会让会话变"聋"。
	// 8kHz PCM16 = 16000 B/s → 时长 ms = len/16；留 2 倍 + 3s 余量。
	expected := time.Duration(len(audio)/16) * time.Millisecond
	time.AfterFunc(expected*2+3*time.Second, func() { s.MarkPlaybackDone(false) })

	select {
	case s.OutAudio <- audio:
		return nil
	case <-s.ctx.Done():
		s.MarkPlaybackDone(true)
		return nil
	}
}

// MarkPlaybackDone — daemon 播放器播完（或被打断）后调用，复位播放态并落 tts_done 事件。
// 幂等：只有从 true→false 的那一次生效。
func (s *Session) MarkPlaybackDone(aborted bool) {
	if !s.ttsPlaying.CompareAndSwap(true, false) {
		return
	}
	s.bargeIn.Store(false)
	s.fireEvent("tts_done", "B", map[string]any{
		"audio_bytes": s.lastTTSBytes.Load(),
		"aborted":     aborted,
	})
	if aborted {
		slog.Info("tts playback aborted (barge-in/pipeline stop)", "call", s.Sess.CallID)
	}
}

// PlaybackActive — 当前是否有 TTS 音频在播放
func (s *Session) PlaybackActive() bool { return s.ttsPlaying.Load() }

// ConsumeBargeIn — daemon 播放器每帧调用：消费一次"用户抢话"请求
func (s *Session) ConsumeBargeIn() bool { return s.bargeIn.Swap(false) }

// Transfer — 触发转接人工
func (s *Session) Transfer(dest string) error {
	s.mu.Lock()
	s.Sess.State = StateTransferring
	s.Sess.TransferDest = dest
	s.mu.Unlock()

	// DB: transfer_start
	s.fireEvent("transfer_start", "SYS", map[string]any{
		"dest": dest,
	})

	if s.deps.TransferRequest != nil {
		return s.deps.TransferRequest(s.ctx, s.Sess.CallID, dest)
	}
	return nil
}

// fireEvent — DB 事件回调辅助。nil callback 直接跳过。
// 每次调用 seq++，保证 (session_id, seq) 唯一，对应 PG UNIQUE 约束。
// 用独立 goroutine + context.Background()，避免 session ctx cancel 时阻塞。
func (s *Session) fireEvent(eventType, leg string, data map[string]any) {
	if s.deps.OnSessionEvent == nil {
		return
	}
	seq := s.seq.Add(1)
	sess := s.Sess // 捕获引用
	go func() {
		defer func() { _ = recover() }() // goroutine 内 panic 隔离
		ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		s.deps.OnSessionEvent(ctx, sess.SessionID, sess.TenantID, sess.CallID, seq, eventType, leg, data)
	}()
}

// =============================================================================
// SessionManager — 管理多租户多通话 Session
// =============================================================================

type SessionManager struct {
	mu       sync.RWMutex
	sessions map[string]*Session // session_id → *Session
}

func NewSessionManager() *SessionManager {
	return &SessionManager{sessions: make(map[string]*Session)}
}

func (m *SessionManager) Register(s *Session) {
	m.mu.Lock()
	m.sessions[s.Sess.SessionID] = s
	m.mu.Unlock()
}

func (m *SessionManager) Get(sessionID string) (*Session, bool) {
	m.mu.RLock()
	defer m.mu.RUnlock()
	s, ok := m.sessions[sessionID]
	return s, ok
}

func (m *SessionManager) Close(sessionID string) {
	m.mu.Lock()
	defer m.mu.Unlock()
	if s, ok := m.sessions[sessionID]; ok {
		s.cancel()
		delete(m.sessions, sessionID)
	}
}

func (m *SessionManager) ActiveCount() int {
	m.mu.RLock()
	defer m.mu.RUnlock()
	return len(m.sessions)
}
