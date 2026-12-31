// Package session 实现 SessionManager — 每通电话一个 Session，管 FSM + 完整对话主循环。
//
// RunTurn 完整链路（P1 完成）:
//
//	ASR → SkillRouter.Route(userText) → systemPrompt(skill) → LLM Chat
//	→ BoundaryChecker.Check(sessCtx, LLMReply, safetyCfg) → TTS / Transfer
package session

import (
	"context"
	"encoding/binary"
	"fmt"
	"log/slog"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"event_client/ai_agent/internal/boundary"
	"event_client/ai_agent/internal/flow"
	"event_client/ai_agent/internal/intent"
	"event_client/ai_agent/internal/nsbc"
	"event_client/ai_agent/internal/varfetch"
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
	SessionID    string
	TenantID     string
	CallID       string
	ScenarioID   string
	Direction    string // inbound|outbound
	OriginNumber string // 主叫号码（inbound=客户号码, outbound=外呼显示主叫）
	Destination  string // 被叫号码（inbound=路由号码, outbound=客户号码）
	LineGroup    string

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
	Greeting string     `json:"-"`
	Flow     *flow.Flow `json:"-"`

	// 变量（AI话术变量改造.md §5.1）：接通时铺静态/内置，节点取数时增量覆盖。
	// 只驻内存，不序列化、不入库、不写日志（隐私）。
	Vars      map[string]string `json:"-"`
	VarsRound int               `json:"-"`

	// LLMFetch — 未绑话术流程时的取数声明（来自 scenarios.safety_config.var_fetch）。
	// 在 RunTurn 调 LLM 之前执行，结果注入 systemPrompt（§6.4）。
	LLMFetch []varfetch.Bind `json:"-"`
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
	ASRRecognize  func(ctx context.Context, audio []byte) (string, error)
	LLMChat       func(ctx context.Context, systemPrompt, userText string, history []ChatTurn) (string, bool, error)
	TTSSynthesize func(ctx context.Context, text string) ([]byte, error)
	// TTSStream — 可选真流式合成。非 nil 时 speak() 优先走它：TTS 每产出一块
	// PCM16_LE 8kHz 就立即推给播放器，首音延迟从「整段合成」降到「首包」。
	// 为 nil（或想强制批处理）时回退 TTSSynthesize。
	TTSStream       func(ctx context.Context, text string, onChunk func(pcm []byte) error) error
	TransferRequest func(ctx context.Context, callID, dest string) error
	// TransferDefaultDest — 节点/边界都没给目标时的兜底转接目标（AI Backend 的
	// transfer_dest，或环境变量 TRANSFER_DEST）。空串表示未配置：转接前会先报
	// 「未配置默认转接目标」并播兜底话术，而不是把空 dest 发给 C 侧。
	TransferDefaultDest string

	// VarFetch — 节点级取数（AI话术变量改造.md §5.3）。nil 时跳过取数，
	// 变量只来自静态/内置，模板里的 {{var}} 保留原文。
	VarFetch func(ctx context.Context, req varfetch.Req) varfetch.Result

	// --- C 侧 VAD 检测（可选，nil 则 passthrough 模式） ---
	// 返回: (aLegSpeech bool, aLegRMS int, bLegSpeech bool, bLegRMS int, err error)
	VadCheck       func(ctx context.Context) (bool, int, bool, int, error)
	BargeInEnabled bool
	BargeInRMS     int

	// --- Skill 路由（可选，nil 时跳过） ---
	SkillRouter *intent.SkillRouter
	// SkillRouterForScenario — 按场景返回只包含该场景绑定技能的路由器（F2）。
	// 返回 nil 时退回 SkillRouter（租户级全量技能），保证场景未绑定技能时行为不退化。
	SkillRouterForScenario func(scenarioID string) *intent.SkillRouter
	// ScenarioDefaultSkill — 场景 default_skill_id：首轮无命中时激活（F2）
	ScenarioDefaultSkill func(scenarioID string) string
	// SkillSystemPrompt 根据 skill_id + scenario_id 返回 SystemPrompt
	// 若 SkillRouter=nil 或没匹配到 skill，会 fallback 到 DefaultSystemPrompt
	SkillSystemPrompt   func(skillID, scenarioID string) string
	DefaultSystemPrompt string // 兜底 prompt（默认值: "你是 AI 客服助手..."）

	// --- RAG 检索（F3，可选，nil 时跳过） ---
	// 返回拼好的知识块 prompt（空串=未命中）与命中的 FAQ/切片 id（写 agent_session_events.data）
	RetrieveKnowledge func(ctx context.Context, scenarioID, query string) (prompt string, faqIDs, chunkIDs []int64)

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

	// --- ASR 输入缓存目录（可选，空串则不落盘） ---
	// 非空时把每段送给 ASR 的 PCM16 写成 <ASRDumpDir>/<callID>_sentence_NNN.wav，
	// ASR 文字写成同名 .txt；会话结束时汇总 <callID>_asr_index.tsv。
	// 用途：人工对照「这段音频 = 这句文字」排查 ASR/VAD 错位，不影响主链路。
	ASRDumpDir string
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
	preRoll              []byte    // 最近 400ms 音频，句首回填防丢字头

	// 句首回填水位：preRoll 是无条件滚动的，上一句尾部 400ms 也在里面。
	// 若每句都整段回填，会把上一句已送过 ASR 的音频再送一遍（实测 sentence N-1
	// 尾部与 sentence N 头部 8 个 20ms 块完全相同）。用「已决策水位」裁剪后只
	// 回填真正还没送过识别的那一段。
	rxTotal     int64 // 累计收到的音频字节数（单调递增）
	flushedUpTo int64 // 已送 ASR（或已明确丢弃）到的绝对字节位置

	// --- ASR 输入缓存（对照「这段音频 = 这句 ASR 文字」排查错配用） ---
	// 开启后每通会落 <recordDir>/<callID>_sentence_NNN.wav + .txt，并在会话结束时汇总
	// 一份 <callID>_asr_index.tsv。recordDir 来自 SessionDeps.ASRDumpDir（环境变量注入）。
	// 关闭（空串）→ 完全不落盘，零开销。
	asrDumpIdx      int      // 本通已写过的 sentence 序号
	asrDumpManifest []string // 本通 ASR 索引行（seq \t ms \t bytes \t text）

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
	// flowReplayN — 当前节点连续未匹配后已重播的次数（0=还没重播过，允许立即重播一次）
	flowReplayN int
	// 同一节点"没听清"提示语只播一次（避免提示语也变成复读机）
	flowPromptNode string
}

// greetingText — 开场白（固定文本，可跨通话预合成缓存，避免每通电话阻塞等 TTS）
const greetingText = "你好，我是智能客服，请问有什么能帮您？"

// greetingCache — 开场白 TTS 音频缓存（text → PCM16_LE 8kHz）
var greetingCache sync.Map

// flowReplayGap — 同一节点「未匹配重播」的最小间隔
const flowReplayGap = 3 * time.Second

// mediaWaitMax — 开场白前等媒体通道（首帧上行音频）的最长时间。
// 实测软电话接通后 ~2.4s 才发 RTP；超时后照常播，由 bridge 侧缓冲兜底。
const mediaWaitMax = 2500 * time.Millisecond

// flowRepromptText — 连续未匹配、不再重播整段话术时的提示语
const flowRepromptText = "抱歉，我没有听清，请您再说一遍好吗？"

// transferUnavailableText — 转人工失败（目标不存在 / 组内无空闲座席）时的兜底话术。
// 注意：这里不挂断，让对话继续，避免客户听到「正在为您转接」后直接静音。
const transferUnavailableText = "不好意思，人工坐席暂时无法接通，我先帮您记录，请问您方便再说一下需求吗？"

// vadGracePeriod 静音后多少 ms 真正切句 flush（简易版 400ms）
const vadGracePeriod = 400 * time.Millisecond

// maxHistoryTurns 送给 LLM 的最大历史轮数（user+assistant = 1 轮）
const maxHistoryTurns = 10

// vadBufMaxBytes 单句 PCM16_LE 8kHz 上限（~5s 音频 × 16000 bytes/s = 80KB，留安全裕度）
const vadBufMaxBytes = 80_000

// vadPreRollBytes 句首回填预录上限（400ms × 16000 bytes/s = 6400 bytes）。
// C 侧 VAD 一判 SPEECH 就放行音频，但 Go 侧靠 100ms 轮询 ai-vad-state 才知道
// 「开始了」，这段时差内的字头会被 Go 的 sentenceActive 门控丢掉
// （实测「不方便」被切成「方便」）。因此音频路径常驻保留最近 400ms，
// 句首回填即可补回字头。
const vadPreRollBytes = 6_400

func NewSession(ctx context.Context, sess *SessionContext, deps SessionDeps) *Session {
	ctx, cancel := context.WithCancel(ctx)
	s := &Session{
		ctx:      ctx,
		cancel:   cancel,
		Sess:     sess,
		deps:     deps,
		InAudio:  make(chan []byte, 1024), // 20ms/帧，1024 帧 ≈ 20s 缓冲：ASR/LLM/TTS 阻塞期间不丢帧（丢帧会造成句内拼接断点）
		OutAudio: make(chan []byte, 4),
		End:      make(chan struct{}),
	}
	sess.StartTime = time.Now()
	sess.State = StateGreeting
	if sess.Vars == nil {
		sess.Vars = map[string]string{}
	}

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
		// 写 ASR 输入索引（.tsv）—— 人工对照「这段音频=这句文字」用
		s.flushASRManifest()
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

	// --- Step 0: 等媒体通道就绪 ---
	//  NSBC 侧只有在收到 A 腿 RTP 后才会建立 comedia latch，此前注入的 AI 音频
	//  会发往 SDP 里那个不可达地址（实测 1005 写的是公网 IP）→ 开场白前半句丢失。
	//  这里等到「第一帧上行音频」再开口（最多 mediaWaitMax），从根上避免积压与突发。
	if !s.waitMediaReady(mediaWaitMax) {
		slog.Warn("media not ready before greeting", "call", s.Sess.CallID,
			"wait_ms", mediaWaitMax.Milliseconds())
	}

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
			// 预录：无论当前是否在句中，都滚动保留最近 400ms 音频。
			// 句首由 onVadTick 回填，补回被「Go 侧 VAD 轮询滞后」切掉的字头。
			s.pushPreRoll(audio)
			s.rxTotal += int64(len(audio))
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
	aSpeech, aRMS, bSpeech, bRMS, err := s.deps.VadCheck(ctx)
	if err != nil {
		slog.Debug("vad check error", "call", s.Sess.CallID, "err", err)
		return
	}
	// 客户腿在呼入时是 A 腿、单腿外呼时是 B 腿（C 侧按 1-tx_leg 过滤，并在腿假设
	// 反了时自动纠正）。这里刻意不做方向假设：任一腿有语音即视为客户在说话，
	// RMS 取两者较大值，保证呼入/外呼两种链路的 barge-in 与切句都能工作。
	nowSpeech := aSpeech || bSpeech
	rms := aRMS
	if bRMS > rms {
		rms = bRMS
	}
	playing := s.ttsPlaying.Load()
	barge := s.deps.BargeInEnabled && nowSpeech && rms >= s.deps.BargeInRMS

	// --- Barge-in：TTS 播放期间客户抢话（客户腿 RMS 超过阈值）→ 请求打断 ---
	if playing && barge {
		s.bargeIn.Store(true)
		slog.Info("barge-in detected", "call", s.Sess.CallID, "rms", rms, "threshold", s.deps.BargeInRMS)
	}

	// --- 播放期间的自激抑制：本端 TTS 回采进麦克风时 RMS 通常低于 barge-in 阈值。
	//     播放期间只承认"越过阈值"的客户语音，其余（含对端回采）一律当静音，
	//     否则 AI 会被自己的回声反复触发新一轮对话 ---
	if playing && !barge {
		nowSpeech = false
	}

	// --- Grace period 切句 ---
	if nowSpeech {
		if !s.sentenceActive {
			s.sentenceActive = true
			// 句首回填预录：补齐 C 侧已放行、但被 Go 侧轮询时差丢掉的字头。
			// 只回填 flushedUpTo 之后的音频——已送过 ASR 的上一句尾部不能重复送。
			if len(s.sentenceBuf) == 0 && len(s.preRoll) > 0 {
				skip := s.flushedUpTo - (s.rxTotal - int64(len(s.preRoll)))
				if skip < 0 {
					skip = 0
				}
				if skip < int64(len(s.preRoll)) {
					s.sentenceBuf = append(s.sentenceBuf, s.preRoll[skip:]...)
				}
			}
			slog.Debug("sentence start", "call", s.Sess.CallID,
				"preroll_bytes", len(s.preRoll), "used_bytes", len(s.sentenceBuf))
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
	// 水位前移：本段音频已经"决策过"（送 ASR 或按播放期策略丢弃），
	// 下一句句首回填时不得再重复带上这一段。
	s.flushedUpTo = s.rxTotal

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
		s.dumpASRInput(pcm, reason, "", "asr_error:"+err.Error())
		return
	}
	if text == "" {
		s.dumpASRInput(pcm, reason, "", "asr_empty")
		return
	}
	slog.Info("ASR transcript", "call", s.Sess.CallID, "text", text)

	// ASR 输入缓存：把「送给 ASR 的同一份 PCM16」+「ASR 文字」成对落盘，
	// 用于人工对照排查「这段音频 = 这句文字」错位（ASRDumpDir 为空时此调用是零开销）。
	s.dumpASRInput(pcm, reason, text, "")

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
	// F2：优先用「本场景绑定的技能」路由（场景未绑定则退回租户级全量）
	router := s.deps.SkillRouter
	if s.deps.SkillRouterForScenario != nil {
		if r := s.deps.SkillRouterForScenario(s.Sess.ScenarioID); r != nil {
			router = r
		}
	}
	if router != nil {
		r := router.Route(s.ctx, userText)
		skillID = r.SkillID
		confidence = r.Confidence
		routeMethod = r.Method
		slog.Debug("skill routed", "call", s.Sess.CallID, "skill", skillID, "confidence", confidence, "method", r.Method)

		s.mu.Lock()
		prevSkill := s.Sess.CurrentSkill
		// 首轮没命中任何技能时，用场景 default_skill_id 激活（F2）
		if skillID == "" && s.deps.ScenarioDefaultSkill != nil && len(s.Sess.ChatHistory) == 0 {
			if def := s.deps.ScenarioDefaultSkill(s.Sess.ScenarioID); def != "" {
				skillID = def
				routeMethod = "default"
			}
		}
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

	// --- Step 2.6: 变量取数（LLM 路径，AI话术变量改造.md §6.4）---
	// 未绑话术流程（Flow==nil）时也要能拿到客户信息：用虚拟节点 llm_turn 走同一取数通道，
	// 把结果拼进 systemPrompt，并强约束"只能用这些值"。
	systemPrompt = s.injectVarsForLLM(s.ctx, systemPrompt)

	// --- Step 2.5: RAG 检索（F3）---
	// 命中知识块时拼在 systemPrompt 前面；未命中保持原 prompt 并保留「引导转人工」兜底指令。
	var (
		ragPrompt   string
		ragFAQIDs   []int64
		ragChunkIDs []int64
	)
	if s.deps.RetrieveKnowledge != nil {
		p, fids, cids := s.deps.RetrieveKnowledge(s.ctx, s.Sess.ScenarioID, userText)
		if p != "" {
			ragPrompt, ragFAQIDs, ragChunkIDs = p, fids, cids
			systemPrompt = p + "\n\n" + systemPrompt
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

	reply, llmRagUsed, err := s.deps.LLMChat(s.ctx, systemPrompt, userText, history)
	if err != nil {
		slog.Error("llm chat failed", "call", s.Sess.CallID, "err", err)
		return fmt.Errorf("llm chat: %w", err)
	}
	// RAG 是否使用据实上报：LLM 层标记 或 本轮确实拼入了知识块
	ragUsed := llmRagUsed || ragPrompt != ""

	// DB: llm_done（reply 全文 — 逐轮对话表 call_logs 的 bot 消息就是它）
	eventData := map[string]any{
		"skill":      skillID,
		"confidence": confidence,
		"rag_used":   ragUsed,
		"reply_len":  len(reply),
		"reply":      reply,
	}
	if ragUsed {
		eventData["retrieved_faq_ids"] = ragFAQIDs
		eventData["retrieved_chunk_ids"] = ragChunkIDs
	}
	s.fireEvent("llm_done", "SYS", eventData)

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
	if router != nil {
		bdSess.SkillIDs, bdSess.SkillTriggerWords = router.SkillsSummary()
	}

	// 置信度门控只看"真实路由到某个 skill"的那一轮：
	// Route 的 fallback（没命中任何 trigger_word，退到第一个 skill 的 0.3）并不代表
	// AI 回复不可信 —— 此时走的是 DefaultSystemPrompt 的通用回答，若仍按 0.6 门槛拦，
	// 每句都会被换成"抱歉我没能理解您"，语音客服直接废掉。所以 fallback/none 传 1.0。
	boundaryConfidence := confidence
	if routeMethod == "fallback" || routeMethod == "none" || routeMethod == "default" || skillID == "" {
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
			dest = s.deps.TransferDefaultDest
		}
		normalized, rerr := nsbc.ResolveTransferDest("", dest, s.deps.TransferDefaultDest)
		if rerr != nil {
			slog.Error("boundary → transfer 目标非法", "call", s.Sess.CallID, "dest", dest, "err", rerr)
			return s.speak(transferUnavailableText)
		}
		slog.Info("boundary → transfer", "call", s.Sess.CallID, "dest", normalized)
		if err := s.Transfer(normalized); err != nil {
			slog.Error("transfer failed", "call", s.Sess.CallID, "dest", normalized, "err", err)
			s.revertTransferState()
			return s.speak(transferUnavailableText)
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

// waitMediaReady — 等第一帧上行音频（等价于 NSBC 侧 comedia latch 已建立）。
//
// 为什么要等：local_media（AI 单腿）时，latch 建立前 bridge_send_raw 只能按 SDP
// 的 c= 地址盲发，软电话常把公网/私网不可达地址写进 SDP（实测 1005 =
// 112.64.68.227），于是开场白前 ~2.4s 的音频整段黑洞。
// 等到首帧上行音频再播，等价于「媒体通了再开口」，不产生积压也不产生突发。
//
// 返回 true=已就绪；false=超时/通话提前结束（调用方照常播，由 bridge 侧缓冲兜底）。
func (s *Session) waitMediaReady(max time.Duration) bool {
	if max <= 0 {
		return false
	}
	timer := time.NewTimer(max)
	defer timer.Stop()
	for {
		select {
		case <-s.ctx.Done():
			return false
		case <-s.End:
			return false
		case <-timer.C:
			return false
		case audio, ok := <-s.InAudio:
			if !ok {
				return false
			}
			if len(audio) == 0 {
				continue
			}
			// 与主循环一致：只滚动预录，不当作一句话（AI 先开口，此时客户还没说话）
			s.pushPreRoll(audio)
			s.rxTotal += int64(len(audio))
			return true
		}
	}
}

// playGreeting — 播欢迎语
//
// 优先级：话术流程入口节点（node_0）> 场景 greeting（scenarios.greeting）> 固定欢迎语。
func (s *Session) playGreeting() error {
	if s.Sess.Flow != nil {
		step := s.Sess.Flow.Start()
		slog.Info("flow greeting", "call", s.Sess.CallID, "node", step.Node, "say_len", len(step.Say))
		say, hint := s.prepareVars(s.ctx, step)
		// say 为空也要执行节点动作（可能是纯 hangup 节点）
		if say != "" {
			if err := s.speak(say); err != nil {
				return err
			}
			s.flowSayNode, s.flowSayAt = step.Node, time.Now()
			s.flowReplayN = 0
		}
		return s.applyFlowAction(step.Action, hint)
	}
	text := s.Sess.Greeting
	if text == "" {
		text = greetingText
	}
	return s.speak(text)
}

// RunFlowTurn — 话术流程一轮（ASR 结果 → 节点跳转 → 取数 → 播报 → 节点动作）
func (s *Session) RunFlowTurn(userText string) error {
	step := s.Sess.Flow.Next(userText)
	s.mu.Lock()
	s.Sess.State = StateSpeaking
	s.mu.Unlock()

	// 取数必须在 speak 之前：值晚到就等于错位（§4.1）
	say, hint := s.prepareVars(s.ctx, step)

	slog.Info("flow turn", "call", s.Sess.CallID, "node", step.Node, "matched", step.Matched,
		"say_len", len(say), "action", step.Action.Type, "hint", hint)
	// llm_done 事件语义沿用：reply 字段填节点话术，观察台/通话记录可直接看到播报内容
	s.fireEvent("llm_done", "SYS", map[string]any{
		"skill":      "",
		"confidence": 1.0,
		"rag_used":   false,
		"flow_node":  step.Node,
		"matched":    step.Matched,
		"reply_len":  len(say),
		"reply":      say,
	})

	if say == "" {
		// flow 已停止重播（连续未匹配超过上限）：说一句提示语，只播一次
		if s.flowPromptNode != step.Node {
			s.flowPromptNode = step.Node
			if err := s.speak(flowRepromptText); err != nil {
				return err
			}
		}
		return s.applyFlowAction(step.Action, hint)
	}

	// 同一节点重播节流：未匹配时 flow 会重播当前节点，噪声 ASR 会让同一句话术
	// 连播多次（听起来像两套话术混在一起）。
	//  但"一次都不重播"也不行（BUG-C）：客户第一句没听懂时会把当前节点整段吞掉，
	//  于是 ASR 把「嗯你说」交给语义兜底 → 直接转人工。规则改为：
	//  同一节点连续未匹配时，第一次允许立即重播（客户需要再听一遍），
	//  之后同一节点在 flowReplayGap 内不再重复播。
	sameNode := step.Node == s.flowSayNode
	throttle := !step.Matched && sameNode && s.flowReplayN >= 1 &&
		time.Since(s.flowSayAt) < flowReplayGap
	if throttle {
		slog.Info("flow replay skipped (throttle)", "call", s.Sess.CallID, "node", step.Node,
			"replay_n", s.flowReplayN)
	} else {
		if err := s.speak(say); err != nil {
			return err
		}
		if !step.Matched && sameNode {
			s.flowReplayN++
		} else {
			s.flowReplayN = 0
		}
		s.flowSayNode, s.flowSayAt = step.Node, time.Now()
	}
	return s.applyFlowAction(step.Action, hint)
}

// prepareVars — 播报前钩子：节点取数 → 合并变量 → 渲染模板（AI话术变量改造.md §5.3）
//
// 返回 (要播报的文本, 对端给出的流程提示 hangup|transfer)。
// 没有取数声明时只做渲染，不产生任何额外延迟。
func (s *Session) prepareVars(ctx context.Context, step flow.Step) (string, string) {
	if s.Sess.Vars == nil {
		s.Sess.Vars = map[string]string{}
	}
	binds := varfetch.ParseBinds(s.Sess.Flow.MetaOf(step.Node))
	if len(binds) == 0 || s.deps.VarFetch == nil {
		return flow.RenderVars(step.Say, s.Sess.Vars), ""
	}

	s.Sess.VarsRound++
	res := s.deps.VarFetch(ctx, varfetch.Req{
		TenantID:   s.Sess.TenantID,
		CallID:     s.Sess.CallID,
		Caller:     s.Sess.OriginNumber,
		Callee:     s.Sess.Destination,
		Direction:  s.Sess.Direction,
		ScenarioID: s.Sess.ScenarioID,
		NodeKey:    step.Node,
		Round:      s.Sess.VarsRound,
		Vars:       copyVars(s.Sess.Vars), // 只读快照，避免取数期间被并发改
		Binds:      binds,
	})
	for k, v := range res.Vars {
		s.Sess.Vars[k] = v
	}

	say := flow.RenderVars(step.Say, s.Sess.Vars)
	if res.Speak != "" {
		say = res.Speak // 对端要求原话照读（合规声明等）
	}
	hint := res.ActionHint

	if res.Failed {
		switch res.OnFail {
		case varfetch.OnFailHangup:
			hint = "hangup"
		case varfetch.OnFailTransfer:
			hint = "transfer"
		case varfetch.OnFailUseDefault:
			// 静态默认值已在 Vars 里，继续正常播报
		default: // fallback_text 及其他未知值
			if res.FallbackText != "" {
				say = res.FallbackText
			}
		}
	}
	return say, hint
}

// injectVarsForLLM — LLM 路径的取数注入（AI话术变量改造.md §6.4）
//
// 未绑话术流程时，变量不经过模板渲染，而是作为"已知客户信息"拼进 systemPrompt，
// 并明确禁止模型编造金额/日期（银行场景一旦编错就是合规事故）。
func (s *Session) injectVarsForLLM(ctx context.Context, prompt string) string {
	if len(s.Sess.LLMFetch) == 0 || s.deps.VarFetch == nil {
		return prompt
	}
	if s.Sess.Vars == nil {
		s.Sess.Vars = map[string]string{}
	}
	s.Sess.VarsRound++
	res := s.deps.VarFetch(ctx, varfetch.Req{
		TenantID: s.Sess.TenantID, CallID: s.Sess.CallID,
		Caller: s.Sess.OriginNumber, Callee: s.Sess.Destination,
		Direction: s.Sess.Direction, ScenarioID: s.Sess.ScenarioID,
		NodeKey: "llm_turn", Round: s.Sess.VarsRound,
		Vars: copyVars(s.Sess.Vars), Binds: s.Sess.LLMFetch,
	})
	for k, v := range res.Vars {
		s.Sess.Vars[k] = v
	}
	if len(s.Sess.Vars) == 0 {
		if res.FallbackText != "" {
			return "【本轮已确认】" + res.FallbackText + "\n\n" + prompt
		}
		return prompt
	}
	keys := make([]string, 0, len(s.Sess.Vars))
	for k := range s.Sess.Vars {
		keys = append(keys, k)
	}
	sort.Strings(keys) // 固定顺序，避免 prompt 抖动影响缓存命中
	var sb strings.Builder
	sb.WriteString("【已查到的客户信息】只能使用下列值，禁止编造金额、日期、身份：\n")
	for _, k := range keys {
		sb.WriteString("- ")
		sb.WriteString(k)
		sb.WriteString("：")
		sb.WriteString(s.Sess.Vars[k])
		sb.WriteString("\n")
	}
	sb.WriteString("\n")
	sb.WriteString(prompt)
	return sb.String()
}

// copyVars 复制变量表（取数请求里只带快照，防止对端耗时期间被并发写坏）
func copyVars(in map[string]string) map[string]string {
	if len(in) == 0 {
		return nil
	}
	out := make(map[string]string, len(in))
	for k, v := range in {
		out[k] = v
	}
	return out
}

// applyFlowAction — 节点动作：hangup 等播完再挂；transfer/seat_group 归一化后转人工
//
// hint 是取数接口返回的业务结论（§4.4 action_hint），优先级高于节点自带 action：
// 对端说"客户已销户，直接转人工"时，模板里配的动作不应再执行。
func (s *Session) applyFlowAction(a flow.Action, hint string) error {
	switch hint {
	case "hangup":
		a = flow.Action{Type: "hangup"}
	case "transfer":
		if a.Type != "transfer" && a.Type != "seat_group" {
			a = flow.Action{Type: "transfer"}
		}
	}
	switch a.Type {
	case "hangup":
		slog.Info("flow → hangup", "call", s.Sess.CallID)
		s.hangupAfterPlayback()
		return nil
	case "transfer", "seat_group":
		// 目标的三种历史写法统一归一化（见 internal/nsbc/transfer.go）：
		//   dest_kind=group    → queue:<组名>
		//   dest_kind=extension→ 分机号
		//   dest_group 单独存组名（seat_group 老数据）
		kind, dest := a.DestKind, a.Dest
		if dest == "" && a.DestGroup != "" {
			kind, dest = nsbc.TransferKindGroup, a.DestGroup
		}
		if a.Type == "seat_group" && kind == "" {
			kind = nsbc.TransferKindGroup
		}
		normalized, rerr := nsbc.ResolveTransferDest(kind, dest, s.deps.TransferDefaultDest)
		if rerr != nil {
			slog.Error("flow → transfer 目标非法", "call", s.Sess.CallID,
				"type", a.Type, "dest", dest, "err", rerr)
			return s.speak(transferUnavailableText)
		}
		slog.Info("flow → transfer", "call", s.Sess.CallID, "type", a.Type, "dest", normalized)
		if err := s.Transfer(normalized); err != nil {
			slog.Error("flow → transfer failed", "call", s.Sess.CallID, "dest", normalized, "err", err)
			s.revertTransferState()
			return s.speak(transferUnavailableText)
		}
		return nil
	}
	return nil
}

// revertTransferState — 转接被 C 侧拒绝后把状态退回可继续对话。
// 不退回的话 terminationReason 会被写成 "transfer"，话单与实际不符。
func (s *Session) revertTransferState() {
	s.mu.Lock()
	if s.Sess.State == StateTransferring {
		s.Sess.State = StateListening
	}
	s.Sess.TransferDest = ""
	s.mu.Unlock()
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

	// 真流式优先：TTS 边合成边推给播放器，首音延迟 ≈ 首包合成时间
	if s.deps.TTSStream != nil {
		return s.speakStream(text)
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

// speakStream — 真流式播报：TTS 每产出一块 PCM 就立刻推给播放器。
// 播放器在收到 nil（流结束）并把缓冲播完后调 MarkPlaybackDone 复位播放态。
// 看门狗兜底：TTS 中途卡死（长时间无新 chunk）时也必须复位，否则会话变"聋"。
func (s *Session) speakStream(text string) error {
	s.mu.Lock()
	s.Sess.State = StateSpeaking
	s.mu.Unlock()

	s.bargeIn.Store(false)
	s.ttsPlaying.Store(true)
	s.lastTTSBytes.Store(0)

	var wdMu sync.Mutex
	var wd *time.Timer
	armWd := func() {
		wdMu.Lock()
		defer wdMu.Unlock()
		if wd != nil {
			wd.Stop()
		}
		// 10s 无新数据视为 TTS 卡死；正常时每收到一块都会重置
		wd = time.AfterFunc(10*time.Second, func() { s.MarkPlaybackDone(false) })
	}
	disarmWd := func() {
		wdMu.Lock()
		defer wdMu.Unlock()
		if wd != nil {
			wd.Stop()
			wd = nil
		}
	}
	armWd()

	total := 0
	err := s.deps.TTSStream(s.ctx, text, func(pcm []byte) error {
		if len(pcm) == 0 {
			return nil
		}
		armWd()
		total += len(pcm)
		s.lastTTSBytes.Store(int64(total))
		select {
		case s.OutAudio <- pcm:
			return nil
		case <-s.ctx.Done():
			return s.ctx.Err()
		case <-s.End:
			return s.ctx.Err()
		}
	})

	// 无论成功/失败/中断，都发流结束标记，让播放器把已缓冲音频播完并复位
	select {
	case s.OutAudio <- nil:
	case <-s.ctx.Done():
	case <-s.End:
	}
	disarmWd()

	if err != nil && s.ctx.Err() == nil {
		return fmt.Errorf("tts stream: %w", err)
	}
	return nil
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
	case <-s.ctx.Done():
		s.MarkPlaybackDone(true)
		return nil
	}

	// 流结束标记：统一播放器语义（非空 chunk = 数据，nil = 本段结束）。
	// 批处理路径只有一段音频，发完即标记结束，播放器播完缓冲后复位播放态。
	select {
	case s.OutAudio <- nil:
	case <-s.ctx.Done():
	case <-s.End:
	}
	return nil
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

// pushPreRoll — 滚动保留最近 vadPreRollBytes 字节音频，供句首回填补字头。
// 用 copy 前移而非切片引用，避免底层数组无限增长。
func (s *Session) pushPreRoll(pcm []byte) {
	if len(pcm) >= vadPreRollBytes {
		s.preRoll = append(s.preRoll[:0], pcm[len(pcm)-vadPreRollBytes:]...)
		return
	}
	s.preRoll = append(s.preRoll, pcm...)
	if len(s.preRoll) > vadPreRollBytes {
		extra := len(s.preRoll) - vadPreRollBytes
		copy(s.preRoll, s.preRoll[extra:])
		s.preRoll = s.preRoll[:vadPreRollBytes]
	}
}

// dumpASRInput — 把「送给 ASR 的 PCM16」和「ASR 文字」成对落盘，用于人工对照排查。
// ASRDumpDir 为空 → 直接返回（零开销）。任何写盘错误只记日志，不影响主链路。
//
// 文件命名约定：
//
//	<dir>/<callID>_sentence_NNN.wav   44B WAV header + PCM16 LE 8kHz
//	<dir>/<callID>_sentence_NNN.txt   ASR 转写文字（UTF-8，可能为空或带 asr_error 标记）
//	<dir>/<callID>_asr_index.tsv      会话结束时汇总的索引（seq \t ms \t bytes \t reason \t text）
func (s *Session) dumpASRInput(pcm []byte, reason, text, failTag string) {
	dir := s.deps.ASRDumpDir
	if dir == "" || len(pcm) == 0 {
		return
	}
	s.asrDumpIdx++
	idx := s.asrDumpIdx
	callID := s.Sess.CallID
	if callID == "" {
		callID = "unknown"
	}
	name := fmt.Sprintf("%s_sentence_%03d", callID, idx)

	// 1. 写 WAV（PCM16 LE 8kHz）
	wavPath := filepath.Join(dir, name+".wav")
	wav := pcm16LE8kToWav(pcm)
	if err := os.WriteFile(wavPath, wav, 0o644); err != nil {
		slog.Warn("asr dump wav write failed", "call", callID, "path", wavPath, "err", err)
		return
	}

	// 2. 写 ASR 文字（失败时 text 为空，但 txt 仍落盘，便于知道「这段音频没识别出文字」）
	txt := text
	if failTag != "" {
		txt = failTag + "\t" + text
	}
	txtPath := filepath.Join(dir, name+".txt")
	if err := os.WriteFile(txtPath, []byte(txt), 0o644); err != nil {
		slog.Warn("asr dump txt write failed", "call", callID, "path", txtPath, "err", err)
	}

	// 3. 累积索引行（会话结束时统一写 .tsv）
	msDur := len(pcm) / 320 * 20 // PCM16 8kHz mono: 320 bytes = 20ms
	s.asrDumpManifest = append(s.asrDumpManifest,
		fmt.Sprintf("%d\t%d\t%d\t%s\t%s", idx, msDur, len(pcm), reason, strings.ReplaceAll(txt, "\n", " ")))
}

// flushASRManifest — 会话结束时把整通 ASR 索引写成 <callID>_asr_index.tsv
func (s *Session) flushASRManifest() {
	dir := s.deps.ASRDumpDir
	if dir == "" || len(s.asrDumpManifest) == 0 {
		return
	}
	callID := s.Sess.CallID
	if callID == "" {
		callID = "unknown"
	}
	path := filepath.Join(dir, fmt.Sprintf("%s_asr_index.tsv", callID))
	body := "seq\tduration_ms\tpcm_bytes\treason\tasr_text\n" +
		strings.Join(s.asrDumpManifest, "\n") + "\n"
	if err := os.WriteFile(path, []byte(body), 0o644); err != nil {
		slog.Warn("asr index write failed", "call", callID, "path", path, "err", err)
	}
}

// pcm16LE8kToWav — 加 44B WAV header（PCM16 LE 8kHz mono）
func pcm16LE8kToWav(pcm []byte) []byte {
	const hdrLen = 44
	dataSize := len(pcm)
	buf := make([]byte, hdrLen+dataSize)
	copy(buf[0:4], "RIFF")
	binary.LittleEndian.PutUint32(buf[4:], uint32(dataSize+36))
	copy(buf[8:12], "WAVE")
	copy(buf[12:16], "fmt ")
	binary.LittleEndian.PutUint32(buf[16:], 16)
	binary.LittleEndian.PutUint16(buf[20:], 1)
	binary.LittleEndian.PutUint16(buf[22:], 1)
	binary.LittleEndian.PutUint32(buf[24:], 8000)
	binary.LittleEndian.PutUint32(buf[28:], 16000)
	binary.LittleEndian.PutUint16(buf[32:], 2)
	binary.LittleEndian.PutUint16(buf[34:], 16)
	copy(buf[36:40], "data")
	binary.LittleEndian.PutUint32(buf[40:], uint32(dataSize))
	copy(buf[44:], pcm)
	return buf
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
