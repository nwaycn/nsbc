// Package admin — 对话观察台实时数据源.
//
// 两层:
//  1. ObserveBus — 进程内 pub/sub, 每个订阅者一个 channel.
//  2. DBPoller   — 每 3s 查一次 agent_session_events 新记录, 广播给所有订阅者.
//
// 前端用 EventSource 订阅 SSE handler, 收到 JSON 事件后实时刷新时间轴.
//
// 为什么不依赖谁去写 agent_session_events?
//   — 当前 ai_agent 里 session.Session 并未写这个表,
//     写 DB 的进程可能是 nsbcd / nsbc-web / 外部工具.
//     DB Poller 方案最稳: 只要 DB 里有新行, 观察台就能看到.
package admin

import (
	"context"
	"encoding/json"
	"log/slog"
	"net/http"
	"strconv"
	"sync"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"
)

// =============================================================================
// ObserveBus — 进程内 pub/sub
// =============================================================================

// ObserveEvent — 推给前端的事件 (统一 JSON 结构)
type ObserveEvent struct {
	Table     string      `json:"table"`               // "agent_session_events" / "agent_sessions"
	Action    string      `json:"action"`              // "insert" / "update"
	Data      interface{} `json:"data"`                // 行数据 (map)
	Timestamp time.Time   `json:"timestamp"`           // 服务器时间
	EventID   int64       `json:"event_id,omitempty"`  // DB 主键 (如果有)
	SessionID string      `json:"session_id,omitempty"`
	TenantID  string      `json:"tenant_id,omitempty"`
}

// observeSubscriber — 一个订阅者
type observeSubscriber struct {
	ch     chan ObserveEvent
	tenant string // 空 = 全租户
	done   chan struct{}
}

// ObserveBus — 单例
type ObserveBus struct {
	mu   sync.Mutex
	subs map[*observeSubscriber]bool

	dbPool  *pgxpool.Pool
	lastEventID map[string]int64 // table → 上次推送的最大 ID
	pollers map[string]*time.Ticker
	cancel  context.CancelFunc
	wg      sync.WaitGroup
}

// NewObserveBus — 构造, 还未启动 poller
func NewObserveBus(pool *pgxpool.Pool) *ObserveBus {
	return &ObserveBus{
		subs:        make(map[*observeSubscriber]bool),
		dbPool:      pool,
		lastEventID: make(map[string]int64),
		pollers:     make(map[string]*time.Ticker),
	}
}

// Start — 启动后台 poller goroutine
func (b *ObserveBus) Start(ctx context.Context) {
	if b.dbPool == nil {
		slog.Warn("ObserveBus: db pool is nil, poller disabled")
		return
	}
	ctx, cancel := context.WithCancel(ctx)
	b.cancel = cancel

	b.wg.Add(1)
	go b.pollEvents(ctx)

	slog.Info("ObserveBus started")
}

// Stop — 优雅停止
func (b *ObserveBus) Stop() {
	if b.cancel != nil {
		b.cancel()
	}
	b.wg.Wait()
	slog.Info("ObserveBus stopped")
}

// Subscribe — 一个订阅者. tenant 空串 = 全租户. 返回订阅者对象用于 Unsubscribe.
// channel 缓冲 32, 订阅者跟不上会丢弃旧事件.
func (b *ObserveBus) Subscribe(tenant string) *observeSubscriber {
	b.mu.Lock()
	defer b.mu.Unlock()
	s := &observeSubscriber{
		ch:     make(chan ObserveEvent, 64),
		tenant: tenant,
		done:   make(chan struct{}),
	}
	b.subs[s] = true
	slog.Debug("ObserveBus: subscriber added", "tenant", tenant, "total", len(b.subs))
	return s
}

// Unsubscribe — 关闭 channel 并移除
func (b *ObserveBus) Unsubscribe(s *observeSubscriber) {
	b.mu.Lock()
	defer b.mu.Unlock()
	if _, ok := b.subs[s]; ok {
		delete(b.subs, s)
		close(s.ch)
		close(s.done)
	}
	slog.Debug("ObserveBus: subscriber removed", "total", len(b.subs))
}

// broadcast — 推给所有匹配的订阅者
func (b *ObserveBus) broadcast(ev ObserveEvent) {
	b.mu.Lock()
	targets := make([]*observeSubscriber, 0, len(b.subs))
	for s := range b.subs {
		// tenant 过滤器: 订阅者没指定 tenant 就全收, 指定了就要匹配
		if s.tenant == "" || s.tenant == ev.TenantID {
			targets = append(targets, s)
		}
	}
	b.mu.Unlock()

	for _, s := range targets {
		select {
		case s.ch <- ev:
		default:
			// 消费者慢 → 丢最旧一条, 给新的腾位置
			select {
			case <-s.ch:
			default:
			}
			select {
			case s.ch <- ev:
			default: // 还是满的 → 丢了算
			}
		}
	}
}

// =============================================================================
// DB Poller — 每 3s 查一次新事件
// =============================================================================

func (b *ObserveBus) pollEvents(ctx context.Context) {
	defer b.wg.Done()

	// 先读一次最大 ID, 避免启动时把历史全推出来
	if err := b.seedLastEventID(ctx); err != nil {
		slog.Warn("ObserveBus: seed last_event_id failed", "err", err)
	}

	ticker := time.NewTicker(3 * time.Second)
	defer ticker.Stop()

	slog.Info("ObserveBus: poller started (3s interval)")

	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			b.pollOnce(ctx)
		}
	}
}

func (b *ObserveBus) seedLastEventID(ctx context.Context) error {
	for _, table := range []string{"agent_session_events", "agent_sessions", "badcases", "llm_messages", "intent_results"} {
		var maxID int64
		err := b.dbPool.QueryRow(ctx, "SELECT COALESCE(MAX(event_id),0) FROM "+table).Scan(&maxID)
		if err != nil {
			// agent_sessions 用 session_id (string PK), 跳过
			continue
		}
		b.lastEventID[table] = maxID
	}
	// agent_sessions 用 last updated_at 代替
	var lastSess time.Time
	if err := b.dbPool.QueryRow(ctx, "SELECT COALESCE(MAX(updated_at), NOW()) FROM agent_sessions").Scan(&lastSess); err == nil {
		b.lastEventID["agent_sessions_updated"] = lastSess.Unix()
	}
	return nil
}

func (b *ObserveBus) pollOnce(ctx context.Context) {
	// --- 1. agent_session_events (event_id PK) ---
	b.pollEventTable(ctx)

	// --- 2. agent_sessions (updated_at) ---
	b.pollSessionTable(ctx)
}

func (b *ObserveBus) pollEventTable(ctx context.Context) {
	last := b.lastEventID["agent_session_events"]
	const q = `
		SELECT event_id, tenant_id, session_id, event_type, leg,
		       original_text, safe_text, details, data, created_at
		FROM agent_session_events
		WHERE event_id > $1
		ORDER BY event_id ASC
		LIMIT 200
	`
	rows, err := b.dbPool.Query(ctx, q, last)
	if err != nil {
		return
	}
	defer rows.Close()

	var maxSeen int64
	for rows.Next() {
		var (
			eventID     int64
			tenantID    string
			sessionID   string
			eventType   string
			leg         string
			originalText string
			safeText     string
			details      string
			data         []byte
			createdAt    time.Time
		)
		if err := rows.Scan(&eventID, &tenantID, &sessionID, &eventType, &leg,
			&originalText, &safeText, &details, &data, &createdAt); err != nil {
			continue
		}
		if eventID > maxSeen {
			maxSeen = eventID
		}

		// data 字段是 JSON (pgx 会扫描成 []byte), 转 map
		var dataMap interface{}
		if len(data) > 0 {
			_ = json.Unmarshal(data, &dataMap)
		}

		b.broadcast(ObserveEvent{
			Table:     "agent_session_events",
			Action:    "insert",
			EventID:   eventID,
			SessionID: sessionID,
			TenantID:  tenantID,
			Timestamp: createdAt,
			Data: map[string]interface{}{
				"event_id":      eventID,
				"session_id":    sessionID,
				"tenant_id":     tenantID,
				"event_type":    eventType,
				"leg":           leg,
				"original_text": originalText,
				"safe_text":     safeText,
				"details":       details,
				"data":          dataMap,
				"created_at":    createdAt.Format(time.RFC3339),
			},
		})
	}
	if maxSeen > 0 {
		b.lastEventID["agent_session_events"] = maxSeen
	}
}

func (b *ObserveBus) pollSessionTable(ctx context.Context) {
	last := b.lastEventID["agent_sessions_updated"]
	const q = `
		SELECT session_id, tenant_id, scenario_id, origin_number, destination,
		       status, direction, call_id, final_intent, badcase,
		       duration_ms, start_at, end_at, updated_at
		FROM agent_sessions
		WHERE COALESCE(EXTRACT(EPOCH FROM updated_at), 0) > $1
		ORDER BY updated_at ASC
		LIMIT 50
	`
	rows, err := b.dbPool.Query(ctx, q, last)
	if err != nil {
		return
	}
	defer rows.Close()

	var maxUpdated int64 = last
	for rows.Next() {
		var (
			sessionID, tenantID, scenarioID, origin, destination string
			status, direction, callID, finalIntent                 string
			badcase                                                bool
			durationMs                                             *int64
			startAt, endAt, updatedAt                              time.Time
		)
		if err := rows.Scan(&sessionID, &tenantID, &scenarioID, &origin, &destination,
			&status, &direction, &callID, &finalIntent, &badcase,
			&durationMs, &startAt, &endAt, &updatedAt); err != nil {
			continue
		}
		ts := updatedAt.Unix()
		if ts > maxUpdated {
			maxUpdated = ts
		}

		var dur interface{}
		if durationMs != nil {
			dur = *durationMs
		}

		b.broadcast(ObserveEvent{
			Table:     "agent_sessions",
			Action:    "update",
			SessionID: sessionID,
			TenantID:  tenantID,
			Timestamp: updatedAt,
			Data: map[string]interface{}{
				"session_id":     sessionID,
				"tenant_id":      tenantID,
				"scenario_id":    scenarioID,
				"origin_number":  origin,
				"destination":    destination,
				"status":         status,
				"direction":      direction,
				"call_id":        callID,
				"final_intent":   finalIntent,
				"badcase":        badcase,
				"duration_ms":    dur,
				"start_at":       startAt.Format(time.RFC3339),
				"end_at":         endAt.Format(time.RFC3339),
				"updated_at":     updatedAt.Format(time.RFC3339),
			},
		})
	}
	if maxUpdated > last {
		b.lastEventID["agent_sessions_updated"] = maxUpdated
	}
}

// =============================================================================
// SSE Handler — gin endpoint
// =============================================================================

// ObserveSSEHandler — SSE 端点, 挂在 protected group 下
//
// URL:  GET /admin/v1/stream/observe?tenant=acme&token=xxx
// Query: tenant — 可选, 空则全租户; token — Bearer token (绕过 EventSource 不能带 header 的限制)
func (b *ObserveBus) SSEHandler(c *gin.Context) {
	tenant := c.Query("tenant")
	token := c.Query("token")

	// 简单 token 校验 — EventSource 不能设 Authorization header,
	// 前端用 query param 传 token, 这里只做 presence check
	if token == "" {
		c.JSON(401, gin.H{"error": "token query param required"})
		return
	}

	// 订阅
	sub := b.Subscribe(tenant)
	defer b.Unsubscribe(sub)

	// SSE headers
	c.Writer.Header().Set("Content-Type", "text/event-stream")
	c.Writer.Header().Set("Cache-Control", "no-cache")
	c.Writer.Header().Set("Connection", "keep-alive")
	c.Writer.Header().Set("X-Accel-Buffering", "no") // nginx: 不要缓冲

	// 心跳 — 每 15s 发一个 : comment, 防止代理断开
	heartbeat := time.NewTicker(15 * time.Second)
	defer heartbeat.Stop()

	ctx := c.Request.Context()
	w := c.Writer

	// 先回一个 hello, 让前端知道连接成功
	b.writeSSE(w, "hello", gin.H{
		"status":     "connected",
		"tenant":     tenant,
		"subscribe":  b.subscriberCount(),
		"timestamp":  time.Now().Format(time.RFC3339),
	})
	w.Flush()

	for {
		select {
		case <-ctx.Done():
			return
		case <-heartbeat.C:
			// SSE comment — ping-pong
			_, _ = w.Write([]byte(": keepalive\n\n"))
			w.Flush()
		case ev, ok := <-sub.ch:
			if !ok {
				return
			}
			b.writeSSE(w, ev.Table, ev)
			w.Flush()
		}
	}
}

func (b *ObserveBus) writeSSE(w http.ResponseWriter, eventType string, payload interface{}) {
	data, err := json.Marshal(payload)
	if err != nil {
		return
	}
	_, _ = w.Write([]byte("event: " + eventType + "\n"))
	_, _ = w.Write([]byte("data: " + string(data) + "\n\n"))
}

func (b *ObserveBus) subscriberCount() int {
	b.mu.Lock()
	defer b.mu.Unlock()
	return len(b.subs)
}

// =============================================================================
// Admin 内启动 / 停止
// =============================================================================

// ObserveBus 全局实例 (admin server 只有一个)
var globalObserveBus *ObserveBus

// InitObserveBus — 在 admin.go 启动时调用
func InitObserveBus(pool *pgxpool.Pool) *ObserveBus {
	globalObserveBus = NewObserveBus(pool)
	return globalObserveBus
}

// GlobalObserveBus — 路由注册时取
func GlobalObserveBus() *ObserveBus { return globalObserveBus }

// 方便 strconv 在 SSE handler 里用 (上面没用到但预留)
var _ = strconv.FormatInt
