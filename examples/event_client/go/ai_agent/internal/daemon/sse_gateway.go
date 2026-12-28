// Package daemon — SSE Gateway 核心循环。
//
// 100% 照搬简易版 main.go daemon 模式 (L1070-L1223) 的事件路由逻辑，
// 拆成独立包 + 依赖注入，不再把 callTracker/callSession/aiTracker 内联在 main.go。
//
// 事件路由:
//
//	AI_SESSION_OPENED   → aiTracker.markOpened(callID)          (C 侧拨号规则命中 ai app)
//	AI_SESSION_CLOSED   → aiTracker.markClosed(callID)
//	CALL_ANSWERED        → 双重门控: aiTracker.isAICall(callID)
//	                       → Session lifecycle (create + WS + Run)
//	CALL_END / END       → Session.End channel + cleanup (producer=0, WS close)
//	CALL_INCOMING / CDR  → 只打日志
package daemon

import (
	"context"
	"fmt"
	"log/slog"
	"strings"
	"sync"
	"time"

	"event_client/ai_agent/internal/session"
	"event_client/nsbc_sdk"
)

// =============================================================================
// DaemonDeps — 外部依赖（由 cmd/agent/main.go 组装注入）
// =============================================================================

// DaemonDeps 把 SSE Gateway 对外部系统的依赖全部集中起来，方便测试替换。
type DaemonDeps struct {
	ApiClient *ApiClient // nsbc-web HTTP ext/v1/cmd
	BaseURL   string     // nsbc-web API base（"https://127.0.0.1:443"）
	APIToken  string     // nsbc-web ext API key
	SSEURL    string     // 显式 SSE URL — 空则拼 BaseURL + /ext/v1/events/stream

	// SessionDeps 工厂 — 每通电话新 session 注入一组 deps
	// ASR/TTS/LLM 从 ProviderPool 动态取（可能跨 tenant 路由）
	BuildSessionDeps func(callID, tenantID string) session.SessionDeps

	// SessionContext 工厂 — 从 SSE CALL_ANSWERED 事件字段构建初始 SessionContext
	BuildSessionCtx func(callID, tenantID, orig, to string) *session.SessionContext

	// 可选: 全局 SessionManager — 注册进它才能让 /health 的 sessions 计数准确
	SessionMgr *session.SessionManager

	// 可选: tenant 路由 — 从主叫号匹配租户。空则走 default-tenant
	RouteTenant func(orig, to string) string

	// 可选: CDR 回调 — nsbcd 通话结束话单。rec_path 非空时用于回填
	// agent_sessions.recording_path，让「通话记录」详情能播放整通录音。
	OnCDR func(ctx context.Context, callID, recPath string, durationSec int64, disposition string)

	// BindSession — 呼入路由：C 侧 AI_SESSION_OPENED 带 backend / profile，
	// agent 用 (profile, 被叫号) 查 route_rules → 租户/场景/话术流程，
	// 覆盖 SessionContext 的 TenantID / ScenarioID / Greeting / Flow。
	// nil 或无匹配时保持默认（默认租户 + LLM 对话模式）。
	BindSession func(sessCtx *session.SessionContext, backend, profile, to string)
}

// =============================================================================
// SseGateway — 主循环
// =============================================================================

// SseGateway 是 nsbc-web 事件流的消费入口。单例，内部维护所有活跃 Session。
type SseGateway struct {
	deps DaemonDeps

	mu       sync.Mutex
	sessions map[string]*session.Session // callID → Session
	aiTrack  map[string]bool             // callID → true 表示 C 侧已 ai_session
	// callID → AI_SESSION_OPENED 里的 backend 名（dialplan target local:ai:<name>）。
	// 呼入路由靠它定位 route_rules → 租户 / 场景 / 话术模板。
	backends map[string]string
	// callID → 命中规则的 sip_profile（internal / external）
	profiles map[string]string
	// callID → 已应答呼叫（orig/to）：外呼（originate &ai）时 C 侧在 B 腿接通后
	// 才 attach AI 会话，CALL_ANSWERED 早于 AI_SESSION_OPENED，靠这张表补接管。
	answered map[string]aiAnswered

	// 并发硬控信号（每通电话可被 Session.Run 的 End channel 触发退出）
	stopCh chan struct{}
}

// NewSseGateway 创建未启动的 Gateway。Run() 启动 SSE 订阅 + 事件循环。
func NewSseGateway(deps DaemonDeps) *SseGateway {
	if deps.RouteTenant == nil {
		deps.RouteTenant = func(orig, to string) string { return "default-tenant" }
	}
	if deps.BuildSessionCtx == nil {
		deps.BuildSessionCtx = func(callID, tenantID, orig, to string) *session.SessionContext {
			return &session.SessionContext{
				SessionID:    callID,
				CallID:       callID,
				TenantID:     tenantID,
				Direction:    "inbound",
				OriginNumber: orig,
				Destination:  to,
			}
		}
	}
	return &SseGateway{
		deps:     deps,
		sessions: make(map[string]*session.Session),
		aiTrack:  make(map[string]bool),
		backends: make(map[string]string),
		profiles: make(map[string]string),
		answered: make(map[string]aiAnswered),
		stopCh:   make(chan struct{}),
	}
}

// aiAnswered — CALL_ANSWERED 时记录的呼叫信息（AI_SESSION_OPENED 后到时复用）
type aiAnswered struct {
	Orig string
	To   string
}

// Run — 启动 SSE 订阅 + 主循环。阻塞直到 ctx cancel / SIGTERM / SSE 断开。
func (g *SseGateway) Run(ctx context.Context) error {
	sseURL := g.deps.SSEURL
	if sseURL == "" {
		sseURL = strings.TrimRight(g.deps.BaseURL, "/") + "/ext/v1/events/stream"
	}
	slog.Info("SSE gateway starting", "url", sseURL)

	headers := map[string]string{}
	if g.deps.APIToken != "" {
		headers["Authorization"] = "Bearer " + g.deps.APIToken
	}

	client := nsbc_sdk.NewSseClient(sseURL, 30, headers)
	if err := client.Connect(); err != nil {
		return fmt.Errorf("SSE connect: %w", err)
	}
	defer client.Close()
	slog.Info("SSE connected", "url", sseURL)

	rawCh := make(chan nsbc_sdk.SseEvent, 64)
	go client.IterEventsCtx(ctx, rawCh)

	for {
		select {
		case <-ctx.Done():
			slog.Info("SSE gateway shutting down", "active_sessions", g.activeCount())
			g.stopAll()
			return nil

		case <-g.stopCh:
			g.stopAll()
			return nil

		case ev, ok := <-rawCh:
			if !ok {
				slog.Warn("SSE channel closed — reconnect loop handles it")
				return nil
			}
			frame := nsbc_sdk.SseEventToFrame(ev)
			if frame == nil {
				continue
			}
			g.handleFrame(ctx, frame)
		}
	}
}

// Stop — 外部可调用优雅停止
func (g *SseGateway) Stop() {
	select {
	case <-g.stopCh:
	default:
		close(g.stopCh)
	}
}

// ActiveCount — 当前活跃 Session 数
func (g *SseGateway) ActiveCount() int {
	g.mu.Lock()
	defer g.mu.Unlock()
	return len(g.sessions)
}

func (g *SseGateway) activeCount() int {
	return g.ActiveCount()
}

// =============================================================================
// Frame 路由
// =============================================================================

func (g *SseGateway) handleFrame(ctx context.Context, frame *nsbc_sdk.Frame) {
	callID := strField(frame.Fields, "call_id")
	if callID == "" || callID == "?" || callID == "unknown" {
		return
	}

	orig := strField(frame.Fields, "orig")
	if orig == "?" {
		orig = strField(frame.Fields, "from")
	}
	to := strField(frame.Fields, "to")

	switch frame.Domain {
	case "AI_SESSION_OPENED":
		backend := strField(frame.Fields, "backend")
		profile := strField(frame.Fields, "profile")
		g.markAIOpened(callID, backend, profile)
		slog.Info("AI_SESSION_OPENED", "call", callID, "backend", backend, "profile", profile)
		// 外呼顺序：CALL_ANSWERED 已先到（originate 接通后才 attach AI）→ 现在接管
		g.mu.Lock()
		ans, answeredAlready := g.answered[callID]
		g.mu.Unlock()
		if answeredAlready {
			slog.Info("AI_SESSION_OPENED after answer → 接管", "call", callID)
			g.onCallAnswered(ctx, callID, ans.Orig, ans.To)
		}

	case "AI_SESSION_CLOSED":
		g.markAIClosed(callID)
		slog.Info("AI_SESSION_CLOSED", "call", callID)

	case "CALL_ANSWERED":
		g.onCallAnswered(ctx, callID, orig, to)

	case "CALL_END", "END":
		disposition := strField(frame.Fields, "disposition")
		g.onCallEnd(callID, disposition)
		// CDR END 的完整 JSON 走 session 通道复用（payload.event=END），
		// rec_path 就在同一份 payload 里 —— 通话记录详情靠它播放录音。
		g.saveRecording(ctx, callID, frame.Fields, disposition)

	case "CALL_INCOMING":
		slog.Debug("CALL_INCOMING", "call", callID, "from", orig, "to", to)

	case "CALL_OUTGOING":
		slog.Debug("CALL_OUTGOING", "call", callID, "from", orig, "to", to)

	case "CDR":
		disposition := strField(frame.Fields, "disposition")
		slog.Info("CDR", "call", callID, "from", orig, "to", to,
			"disp", disposition,
			"dur", strField(frame.Fields, "duration_s"),
			"bill", strField(frame.Fields, "billsec"),
			"rec", strField(frame.Fields, "rec_path"))
		g.saveRecording(ctx, callID, frame.Fields, disposition)

	default:
		slog.Debug("SSE event", "domain", frame.Domain, "call", callID)
	}
}

// saveRecording — END/CDR 帧里取 rec_path，回填 agent_sessions.recording_path。
func (g *SseGateway) saveRecording(ctx context.Context, callID string, fields map[string]interface{}, disposition string) {
	if g.deps.OnCDR == nil {
		return
	}
	recPath := strField(fields, "rec_path")
	if recPath == "" || recPath == "?" {
		return
	}
	durSec := int64(numField(fields, "duration_s"))
	g.deps.OnCDR(ctx, callID, recPath, durSec, disposition)
}

// =============================================================================
// AI 双重事件门控
// =============================================================================

func (g *SseGateway) markAIOpened(callID, backend, profile string) {
	g.mu.Lock()
	defer g.mu.Unlock()
	g.aiTrack[callID] = true
	if backend != "" && backend != "?" {
		g.backends[callID] = backend
	} else {
		delete(g.backends, callID)
	}
	if profile != "" && profile != "?" {
		g.profiles[callID] = profile
	} else {
		delete(g.profiles, callID)
	}
}

func (g *SseGateway) markAIClosed(callID string) {
	g.mu.Lock()
	defer g.mu.Unlock()
	delete(g.aiTrack, callID)
	delete(g.backends, callID)
	delete(g.profiles, callID)
}

// backendOf — 该通话在 AI_SESSION_OPENED 上报的 backend 名（可能为空）
func (g *SseGateway) backendOf(callID string) string {
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.backends[callID]
}

// profileOf — 该通话命中规则的 sip_profile（internal / external，可能为空）
func (g *SseGateway) profileOf(callID string) string {
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.profiles[callID]
}

// isAICall — CALL_ANSWERED 时检查: C 侧有没有 AI_SESSION_OPENED 记录？
// 没有 → 拨号规则没命中 ai → 这是普通通话 → Go agent 不接管
func (g *SseGateway) isAICall(callID string) bool {
	g.mu.Lock()
	defer g.mu.Unlock()
	return g.aiTrack[callID]
}

// =============================================================================
// CALL_ANSWERED — Session 生命周期起点
// =============================================================================

func (g *SseGateway) onCallAnswered(ctx context.Context, callID, orig, to string) {
	slog.Info("CALL_ANSWERED", "call", callID, "from", orig, "to", to)

	// 记下已应答呼叫（orig/to）——外呼时 AI_SESSION_OPENED 后到，靠它补接管
	g.mu.Lock()
	g.answered[callID] = aiAnswered{Orig: orig, To: to}
	g.mu.Unlock()

	// 双重事件门控 — 只有收到 AI_SESSION_OPENED 的 call 才接管
	if !g.isAICall(callID) {
		slog.Debug("CALL_ANSWERED skipped (no AI_SESSION_OPENED)", "call", callID)
		return
	}

	// 防止重复处理
	g.mu.Lock()
	if _, exists := g.sessions[callID]; exists {
		g.mu.Unlock()
		slog.Warn("CALL_ANSWERED duplicate", "call", callID)
		return
	}
	g.mu.Unlock()

	// 租约路由 — 主叫号/被叫号匹配租户
	tenantID := g.deps.RouteTenant(orig, to)

	// 1. 组装 SessionContext
	sessCtx := g.deps.BuildSessionCtx(callID, tenantID, orig, to)

	// 1.5 呼入路由：backend 或 (profile, 被叫号) 命中 route_rules → 覆盖租户/场景 + 注入话术流程
	if g.deps.BindSession != nil {
		bk, pf := g.backendOf(callID), g.profileOf(callID)
		if bk != "" || pf != "" {
			g.deps.BindSession(sessCtx, bk, pf, to)
			tenantID = sessCtx.TenantID
		}
	}

	// 2. 组装 SessionDeps（ASR/LLM/TTS 从 ProviderPool 取，ApiClient 封装好的 control fn）
	deps := g.deps.BuildSessionDeps(callID, tenantID)

	// 3. 创建 Session
	sess := session.NewSession(ctx, sessCtx, deps)

	// 4. SessionManager 级别的注册（我们用自己的 map 简化，与 session.SessionManager 等价）
	g.mu.Lock()
	g.sessions[callID] = sess
	g.mu.Unlock()
	if g.deps.SessionMgr != nil {
		g.deps.SessionMgr.Register(sess)
	}

	// 5. 启动音频双向 goroutine（WS → Session.InAudio，Session.OutAudio → WS/HTTP）
	//    + Session.Run() 主循环 goroutine
	go g.runCall(ctx, callID, sess, orig, to)
}

// runCall — 每通电话一个 goroutine（从 CALL_ANSWERED 到 CALL_END）
func (g *SseGateway) runCall(ctx context.Context, callID string, sess *session.Session, orig, to string) {
	slog.Info("Session goroutine started", "call", callID, "tenant", sess.Sess.TenantID)

	// --- 启动 WebSocket（音频双向）---
	ws, err := NewWsTransport(g.deps.BaseURL, g.deps.APIToken, callID)
	if err != nil {
		slog.Error("ws connect failed", "call", callID, "err", err)
		// WS 连接失败 → Session 直接 End
		g.cleanupSession(callID, sess)
		return
	}
	defer ws.Close()

	// producer=1 — 告诉 C 侧"AI 开始接管音频"
	if g.deps.ApiClient != nil {
		if ok := g.deps.ApiClient.SetProducer(callID, 1); !ok {
			slog.Warn("ai-set-producer=1 failed", "call", callID)
		}
	}

	defer func() {
		// producer=0 — 释放
		if g.deps.ApiClient != nil {
			_ = g.deps.ApiClient.SetProducer(callID, 0)
		}
	}()

	// --- WS 读循环 → Session.InAudio ---
	wsRxCh := make(chan []byte, 1024)
	wsErrCh := make(chan error, 1)
	go ws.RunReadLoop(wsRxCh, wsErrCh)

	// --- Session.Run() goroutine ---
	runErrCh := make(chan error, 1)
	go func() {
		runErrCh <- sess.Run()
	}()

	// --- TTS 播放器（串行 + 实时节奏 + barge-in）---
	// C 侧 bridge_send_raw 单帧上限 2048B，且必须按 20~40ms 节奏推，
	// 整段直塞会被拒绝或直接把对端 jitter buffer 冲爆 → 必须切片 + 节流。
	ttsQ := make(chan []byte, 8)
	go func() {
		defer func() { _ = recover() }()
		g.playLoop(ctx, callID, sess, ws, ttsQ)
	}()
	defer close(ttsQ)

	// --- 主事件循环：三路汇合 ---
	audioDrops := 0
	for {
		select {
		case <-ctx.Done():
			// 全局 shutdown
			g.cleanupSession(callID, sess)
			return

		case <-sess.End:
			// Session 内部调用 End 关闭
			slog.Info("Session.End triggered", "call", callID)
			g.cleanupSession(callID, sess)
			return

		case err := <-runErrCh:
			// Session.Run() 正常退出 / error
			slog.Info("Session.Run exited", "call", callID, "err", err)
			g.cleanupSession(callID, sess)
			return

		case wsAudio, ok := <-wsRxCh:
			// WS 推来用户 PCM16_LE 8kHz 音频 → Session 缓冲 / ASR
			if !ok {
				continue
			}
			// 简单桥接：直接塞 InAudio（简易版用 VAD ticker + ring buffer，
			// 新架构里 Session.listenAndRecognize() 会从 InAudio 取）
			select {
			case sess.InAudio <- wsAudio:
			default:
				// 消费端落后（ASR/LLM/TTS 阻塞期间）→ 丢最旧、发新的。
				// 丢帧会在句内留下拼接断点：实测使 dump 与录音的逐样本相关从 0.98 掉到 0.71，
				// 听感就是"噪音/破碎"，并直接拉低识别准确率。这里计数并告警，便于确认缓冲是否够。
				<-sess.InAudio
				sess.InAudio <- wsAudio
				audioDrops++
				if audioDrops%50 == 1 {
					slog.Warn("InAudio overflow: dropped oldest audio frame",
						"call", callID, "drops", audioDrops)
				}
			}

		case err := <-wsErrCh:
			// WS 断线 / zombie / pong timeout
			slog.Error("WS fatal", "call", callID, "err", err)
			g.cleanupSession(callID, sess)
			return

		case ttsAudio := <-sess.OutAudio:
			// Session.speak() 合成后 → 交给播放器按实时节奏切片推给 C 侧
			select {
			case ttsQ <- ttsAudio:
			case <-ctx.Done():
				return
			case <-sess.End:
				return
			}
		}
	}
}

// =============================================================================
// TTS 实时播放器 — 切片 + 40ms 节奏 + barge-in 打断
// =============================================================================

const (
	ttsFrameBytes = 640 // 40ms PCM16_LE @8kHz (320 samples × 2B)
	ttsFrameMs    = 40  // 每帧对应时长
)

// playLoop — 串行消费 Session.OutAudio 的 TTS 音频流。
// 统一语义：非空 chunk = PCM 数据（追加播放），nil/空 chunk = 一段话术结束。
// 边收边播：缓冲凑够一帧（40ms）就推给 C 侧，不必等整段合成完 → 首音延迟 ≈ 首包时间。
// 串行是刻意的：同一时刻只允许一段 AI 语音在播，避免多轮回复叠音。
func (g *SseGateway) playLoop(ctx context.Context, callID string, sess *session.Session, ws *wsTransport, q <-chan []byte) {
	var buf []byte       // 待播 PCM 缓冲
	streaming := false   // 当前是否处于一段播报中
	var nextAt time.Time // 下一帧最早发送时刻（40ms 节拍）
	sentFrames := 0

	// drainQ — 打断后丢弃队列里排着的剩余音频（属于上一轮被打断的回复）
	drainQ := func() {
		for {
			select {
			case _, ok := <-q:
				if !ok {
					return
				}
			case <-ctx.Done():
				return
			case <-sess.End:
				return
			default:
				return
			}
		}
	}

	// abortStream — 播放被打断（barge-in / 发送失败）
	abortStream := func(reason bool) {
		if reason {
			slog.Info("barge-in → TTS 播放中断", "call", callID, "sent_frames", sentFrames)
		}
		buf = nil
		sess.MarkPlaybackDone(true)
		streaming = false
		sentFrames = 0
		drainQ()
	}

	for {
		// 1) 缓冲够一帧 → 按 40ms 节拍发一帧
		if len(buf) >= ttsFrameBytes {
			if sess.ConsumeBargeIn() {
				abortStream(true)
				continue
			}
			frame := buf[:ttsFrameBytes]
			buf = buf[ttsFrameBytes:]
			if !ws.SendAudio(frame) {
				slog.Warn("ws send audio failed", "call", callID, "sent_frames", sentFrames)
				abortStream(false)
				continue
			}
			sentFrames++
			if sentFrames == 1 {
				// 首帧真正推给 C 侧的时刻 —— 用户开始听到 AI 声音
				slog.Info("tts first frame sent", "call", callID, "buf_bytes", len(buf)+ttsFrameBytes)
				nextAt = time.Now().Add(ttsFrameMs * time.Millisecond)
			} else {
				nextAt = nextAt.Add(ttsFrameMs * time.Millisecond)
			}
			if d := time.Until(nextAt); d > 0 {
				time.Sleep(d)
			} else if d < -200*time.Millisecond {
				// 供数不足导致落后：重置节拍，避免突发补发
				nextAt = time.Now()
			}
			continue
		}

		// 2) 缓冲不足一帧 → 等新数据或结束标记
		select {
		case <-ctx.Done():
			return
		case <-sess.End:
			return
		case chunk, ok := <-q:
			if !ok {
				return
			}
			if len(chunk) == 0 {
				// 一段话术结束：把剩余不足一帧的尾巴发完，然后复位
				if len(buf) > 0 {
					if !ws.SendAudio(buf) {
						slog.Warn("ws send audio tail failed", "call", callID)
					}
					buf = nil
				}
				if streaming {
					sess.MarkPlaybackDone(false)
					streaming = false
					sentFrames = 0
				}
				continue
			}
			if !streaming {
				streaming = true
				sentFrames = 0
				nextAt = time.Now()
			}
			buf = append(buf, chunk...)
		}
	}
}

// sendPaced — 把整段 PCM16_LE 8kHz 按 40ms/帧 节奏推给 C 侧。
// 返回 true 表示播放被提前终止（barge-in / 通话结束 / 发送失败）。
func (g *SseGateway) sendPaced(ctx context.Context, callID string, sess *session.Session, ws *wsTransport, pcm []byte) bool {
	start := time.Now()
	sent := 0
	for off := 0; off < len(pcm); off += ttsFrameBytes {
		select {
		case <-ctx.Done():
			return true
		case <-sess.End:
			return true
		default:
		}

		// barge-in：VAD ticker 在 Session 侧已判定用户抢话
		if sess.ConsumeBargeIn() {
			slog.Info("barge-in → TTS 播放中断", "call", callID, "sent_frames", sent,
				"remain_frames", (len(pcm)-off)/ttsFrameBytes)
			return true
		}

		end := off + ttsFrameBytes
		if end > len(pcm) {
			end = len(pcm)
		}
		if !ws.SendAudio(pcm[off:end]) {
			slog.Warn("ws send audio failed", "call", callID, "sent_frames", sent)
			return true
		}
		sent++

		due := start.Add(time.Duration(sent*ttsFrameMs) * time.Millisecond)
		if d := time.Until(due); d > 0 {
			time.Sleep(d)
		}
	}
	return false
}

func (g *SseGateway) cleanupSession(callID string, sess *session.Session) {
	slog.Info("Session cleanup", "call", callID, "state", sess.Sess.State, "duration", time.Since(sess.Sess.StartTime))
	sess.Close() // cancel context + mark EndTime + State=Ended
	g.mu.Lock()
	delete(g.sessions, callID)
	g.mu.Unlock()
	if g.deps.SessionMgr != nil {
		g.deps.SessionMgr.Close(sess.Sess.SessionID)
	}
	// AI 侧结束 → 主动发 SIP BYE 挂断通话（否则 C 侧 SIP leg 仍挂着）
	if g.deps.ApiClient != nil {
		if err := g.deps.ApiClient.Hangup(callID); err != nil {
			slog.Warn("api hangup failed", "call", callID, "err", err)
		} else {
			slog.Info("api hangup sent", "call", callID)
		}
	}
}

// =============================================================================
// CALL_END — Session 生命周期终点
// =============================================================================

func (g *SseGateway) onCallEnd(callID, disposition string) {
	slog.Info("CALL_END", "call", callID, "disp", disposition)

	// 双清：Session map + aiTracker
	g.mu.Lock()
	sess, ok := g.sessions[callID]
	delete(g.sessions, callID)
	delete(g.aiTrack, callID)
	delete(g.backends, callID)
	delete(g.profiles, callID)
	g.mu.Unlock()

	if ok {
		// 通知 runCall / 播放器 / Session.Run 退出（close 语义，多方可见）
		sess.SignalEnd()
	}
}

func (g *SseGateway) stopAll() {
	g.mu.Lock()
	for callID, sess := range g.sessions {
		sess.SignalEnd()
		go sess.Close()
		delete(g.sessions, callID)
	}
	g.mu.Unlock()
}

// =============================================================================
// Utils
// =============================================================================

func strField(m map[string]interface{}, key string) string {
	if v, ok := m[key].(string); ok {
		return v
	}
	if v, ok := m[key].(float64); ok {
		return fmt.Sprintf("%v", v)
	}
	return "?"
}

// numField — 取数值字段（JSON 数字默认 float64）。缺失返回 0。
func numField(m map[string]interface{}, key string) float64 {
	switch v := m[key].(type) {
	case float64:
		return v
	case float32:
		return float64(v)
	case int:
		return float64(v)
	case int64:
		return float64(v)
	case string:
		var f float64
		_, _ = fmt.Sscanf(v, "%f", &f)
		return f
	}
	return 0
}
