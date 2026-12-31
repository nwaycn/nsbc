// Package pg — CallLogRepo — 逐轮对话落库（call_logs）。
//
// 一行 = 一条消息（user 或 bot），同一轮的 user/bot 两行共用同一个 turn_id（UUID），
// 前端按 seq 升序渲染成微信式气泡，按 turn_id 关联同一轮，按 started_ms/ended_ms
// 从整通录音里切片播放。
//
// 事件映射（session.fireEvent → 本类）:
//
//	asr_done   → INSERT user 行（audio_text = ASR 文本）
//	llm_done   → 缓存 reply / skill / confidence（不落库，等 tts_start 用它）
//	tts_start  → INSERT bot 行（llm_reply = 缓存回复，tts_text = 实际播报文本）
//	tts_done   → UPDATE bot 行 ended_ms / duration_ms
//	session_end→ 释放会话状态
//
// 注意: session.fireEvent 每个事件单独起 goroutine 写库，到达顺序不确定。
// 因此这里按 seq 做「连续前缀重排」——攒到连续的 seq 才按序消费；
// 缺号超过 2s 直接跳号兜底，避免某个事件丢包把后续轮次全卡住。
package pg

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"log/slog"
	"sync"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
)

// CallLogRepo — call_logs 写入器（内部持有每通会话的轮次状态 + 重排缓冲）
type CallLogRepo struct {
	pool *pgxpool.Pool

	mu sync.Mutex
	st map[string]*turnState
}

// gapTimeout — 缺号等待上限，超过就跳号继续（事件 goroutine 极少数情况下会丢）
const gapTimeout = 2 * time.Second

type pendingEvent struct {
	at        time.Time
	eventType string
	data      map[string]any
}

type turnState struct {
	base    time.Time // 本通第一个事件的时间（毫秒偏移基准）
	lastEnd int       // 上一条消息结束的毫秒偏移
	nextSeq int64     // 期待消费的下一个 seq
	pending map[int64]*pendingEvent

	turnID   string  // 当前轮 UUID
	reply    string  // llm_done 缓存
	skill    string  // llm_done 缓存
	conf     float64 // llm_done 缓存
	ragUsed  bool    // llm_done 缓存：本轮是否命中 RAG
	botSeq   int64   // bot 行的 seq（tts_done 回填用）
	botStart int
	hasBot   bool
	ended    bool // 收到 session_end，本状态可从 map 摘除
}

// TurnRow — 一条消息
type TurnRow struct {
	SessionID  string
	TenantID   string
	CallID     string
	Seq        int64
	Leg        string // A=用户 | B=agent
	Direction  string // in | out
	Speaker    string // user | bot
	TurnID     string
	AudioText  string
	LLMReply   string
	TTSText    string
	Intent     string
	Confidence float64
	RAGUsed    bool // 仅 bot 行有效：本轮是否命中 RAG
	StartedMS  int
	EndedMS    int
	// CreatedAt — 本通基准时间（同一通所有消息落同一分区；UPDATE 时靠它裁剪）
	CreatedAt time.Time
}

// writeAction — 解锁后统一执行的 DB 操作
type writeAction struct {
	insert       *TurnRow
	closeSeq     int64
	closeEnd     int
	closeDur     int
	closeCreated time.Time
}

// NewCallLogRepo 创建写入器。
func NewCallLogRepo(pool *pgxpool.Pool) *CallLogRepo {
	return &CallLogRepo{pool: pool, st: make(map[string]*turnState)}
}

// HandleTurn 消费一个会话事件，按 seq 重排后写 call_logs。
func (r *CallLogRepo) HandleTurn(ctx context.Context, sessionID, tenantID, callID string, seq int64, eventType string, data map[string]any) {
	if r == nil || r.pool == nil || sessionID == "" || data == nil {
		return
	}
	now := time.Now()

	r.mu.Lock()
	st := r.st[sessionID]
	if st == nil {
		// seq 来自 session 内自增计数器，从 1 开始
		st = &turnState{base: now, nextSeq: 1, pending: make(map[int64]*pendingEvent)}
		r.st[sessionID] = st
	}
	if seq < st.nextSeq {
		r.mu.Unlock()
		return
	}
	if _, dup := st.pending[seq]; !dup {
		st.pending[seq] = &pendingEvent{at: now, eventType: eventType, data: data}
	}

	var actions []writeAction
	// 连续前缀
	for {
		ev, ok := st.pending[st.nextSeq]
		if !ok {
			break
		}
		actions = append(actions, applyEvent(st, sessionID, tenantID, callID, st.nextSeq, now, ev)...)
		delete(st.pending, st.nextSeq)
		st.nextSeq++
	}
	// 缺号兜底：最老的待处理事件超时 → 跳号继续，避免永久卡住
	for {
		if len(st.pending) == 0 {
			break
		}
		var minSeq int64
		var oldest time.Time
		for q, pe := range st.pending {
			if minSeq == 0 || q < minSeq {
				minSeq, oldest = q, pe.at
			}
		}
		if now.Sub(oldest) < gapTimeout {
			break
		}
		ev := st.pending[minSeq]
		slog.Warn("call log seq gap skipped", "session", sessionID, "seq", minSeq)
		actions = append(actions, applyEvent(st, sessionID, tenantID, callID, minSeq, now, ev)...)
		delete(st.pending, minSeq)
		st.nextSeq = minSeq + 1
	}

	ended := st.ended
	overflow := len(r.st) > 2000
	if ended {
		delete(r.st, sessionID)
	}
	r.mu.Unlock()

	for _, a := range actions {
		if a.insert != nil {
			row := a.insert
			r.execRetry(func(ctx context.Context) (int64, error) { return r.insert(ctx, row) })
		}
		if a.closeSeq > 0 {
			seq, end, dur := a.closeSeq, a.closeEnd, a.closeDur
			created := a.closeCreated
			r.execRetry(func(ctx context.Context) (int64, error) {
				return r.closeBot(ctx, sessionID, seq, end, dur, created)
			})
		}
	}

	if overflow {
		r.evictStale(now)
	}
}

// applyEvent — 在锁内推进轮次状态，返回需要落库的动作。
func applyEvent(st *turnState, sessionID, tenantID, callID string, seq int64, now time.Time, ev *pendingEvent) []writeAction {
	ms := func() int { return int(now.Sub(st.base).Milliseconds()) }

	switch ev.eventType {
	case "asr_done":
		text := strVal(ev.data["text"])
		if text == "" {
			return nil
		}
		// 新一轮：开新 UUID，清掉上一轮的残留缓存
		st.turnID = newUUID()
		st.reply, st.skill, st.conf = "", "", 0
		st.hasBot, st.botSeq = false, 0
		row := &TurnRow{
			SessionID: sessionID, TenantID: tenantID, CallID: callID, Seq: seq,
			Leg: "A", Direction: "in", Speaker: "user", TurnID: st.turnID,
			AudioText: text,
			StartedMS: st.lastEnd,
			EndedMS:   ms(),
			CreatedAt: st.base,
		}
		st.lastEnd = row.EndedMS
		return []writeAction{{insert: row}}

	case "llm_done":
		st.reply = strVal(ev.data["reply"])
		st.skill = strVal(ev.data["skill"])
		st.conf = floatVal(ev.data["confidence"])
		st.ragUsed = boolVal(ev.data["rag_used"])
		return nil

	case "tts_start":
		if st.turnID == "" {
			st.turnID = newUUID() // 开场白：没有 asr_done 也要占一轮
		}
		start := ms()
		row := &TurnRow{
			SessionID: sessionID, TenantID: tenantID, CallID: callID, Seq: seq,
			Leg: "B", Direction: "out", Speaker: "bot", TurnID: st.turnID,
			LLMReply:   st.reply,
			TTSText:    strVal(ev.data["text"]),
			Intent:     st.skill,
			Confidence: st.conf,
			RAGUsed:    st.ragUsed,
			StartedMS:  start,
			CreatedAt:  st.base,
		}
		st.botSeq, st.botStart, st.hasBot = seq, start, true
		st.reply, st.skill, st.conf, st.ragUsed = "", "", 0, false
		return []writeAction{{insert: row}}

	case "tts_done":
		if !st.hasBot {
			return nil
		}
		end := ms()
		dur := end - st.botStart
		if dur < 0 {
			dur = 0
		}
		act := writeAction{closeSeq: st.botSeq, closeEnd: end, closeDur: dur, closeCreated: st.base}
		st.lastEnd, st.hasBot = end, false
		return []writeAction{act}

	case "session_end":
		st.ended = true
		return nil
	}
	return nil
}

// execRetry — 事件按 seq 到达但写库是各自 goroutine，可能出现
// 「UPDATE 先于 INSERT」或「FK 行还没提交」。affected=0 或报错就短退避重试。
func (r *CallLogRepo) execRetry(fn func(context.Context) (int64, error)) {
	for i := 0; i < 3; i++ {
		ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		n, err := fn(ctx)
		cancel()
		if err == nil && n > 0 {
			return
		}
		if i < 2 {
			time.Sleep(time.Duration(60*(i+1)) * time.Millisecond)
		}
	}
}

// insert — 幂等插入（(session_id, seq) 唯一，重放事件不会产生重复气泡）
// call_logs 按 created_at 天分区，唯一约束含分区键，所以只能写无目标的 ON CONFLICT DO NOTHING；
// created_at 显式写本通基准时间（同一通落在同一分区，UPDATE 时可裁剪）。
func (r *CallLogRepo) insert(ctx context.Context, row *TurnRow) (int64, error) {
	const q = `INSERT INTO call_logs
		(session_id, tenant_id, call_id, seq, leg, direction, speaker, turn_id,
		 audio_text, llm_reply, tts_text, intent, confidence, rag_used, started_ms, ended_ms, created_at)
		VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17)
		ON CONFLICT DO NOTHING`

	tag, err := r.pool.Exec(ctx, q,
		row.SessionID, row.TenantID, row.CallID, row.Seq, row.Leg, row.Direction,
		row.Speaker, row.TurnID,
		ns(row.AudioText), ns(row.LLMReply), ns(row.TTSText), ns(row.Intent),
		nf(row.Confidence), row.RAGUsed, row.StartedMS, row.EndedMS, row.CreatedAt,
	)
	if err != nil {
		return 0, err
	}
	return tag.RowsAffected(), nil
}

// closeBot — bot 行补齐结束时间与时长（created_at 带上，命中单个分区）
func (r *CallLogRepo) closeBot(ctx context.Context, sessionID string, seq int64, endedMS, durationMS int, createdAt time.Time) (int64, error) {
	const q = `UPDATE call_logs SET ended_ms = $1, duration_ms = $2
		WHERE session_id = $3 AND seq = $4 AND created_at = $5`

	tag, err := r.pool.Exec(ctx, q, endedMS, durationMS, sessionID, seq, createdAt)
	if err != nil {
		return 0, err
	}
	return tag.RowsAffected(), nil
}

// evictStale — 极端情况下（session_end 丢失）清掉超 6 小时的会话状态
func (r *CallLogRepo) evictStale(now time.Time) {
	r.mu.Lock()
	defer r.mu.Unlock()
	for sid, st := range r.st {
		if now.Sub(st.base) > 6*time.Hour {
			delete(r.st, sid)
		}
	}
}

// ns — 空字符串转 NULL（列可空语义更干净）
func ns(s string) *string {
	if s == "" {
		return nil
	}
	v := s
	return &v
}

// nf — 0 视为没有置信度
func nf(f float64) *float64 {
	if f <= 0 {
		return nil
	}
	v := f
	return &v
}

func strVal(v any) string {
	if s, ok := v.(string); ok {
		return s
	}
	return ""
}

func floatVal(v any) float64 {
	switch n := v.(type) {
	case float64:
		return n
	case float32:
		return float64(n)
	case int:
		return float64(n)
	case int64:
		return float64(n)
	}
	return 0
}

// boolVal 兼容 JSON 反序列化出的 bool / 数字（1=true）
func boolVal(v any) bool {
	switch b := v.(type) {
	case bool:
		return b
	case float64:
		return b != 0
	case int:
		return b != 0
	}
	return false
}

// newUUID — RFC4122 v4（避免为了一个 UUID 引第三方依赖）
func newUUID() string {
	var b [16]byte
	if _, err := rand.Read(b[:]); err != nil {
		return fmt.Sprintf("%d", time.Now().UnixNano())
	}
	b[6] = (b[6] & 0x0f) | 0x40
	b[8] = (b[8] & 0x3f) | 0x80
	dst := make([]byte, 36)
	hex.Encode(dst[0:8], b[0:4])
	dst[8] = '-'
	hex.Encode(dst[9:13], b[4:6])
	dst[13] = '-'
	hex.Encode(dst[14:18], b[6:8])
	dst[18] = '-'
	hex.Encode(dst[19:23], b[8:10])
	dst[23] = '-'
	hex.Encode(dst[24:36], b[10:16])
	return string(dst)
}
