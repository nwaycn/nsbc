// Package pg — SessionEventRepo — 写 agent_session_events 表。
//
// 只做一件事: 接收上游 (session.Session.OnSessionEvent 回调) 投递的事件，
// 直接 INSERT 进 DB。不做聚合、不做查询 —— 查询由 observe.go DBPoller 和 CRUD 路由负责。
//
// 调用方 (cmd/agent/main.go) 负责把调用做成 async goroutine + context.Background()，
// 避免 session ctx cancel 时写一半。本函数本身是同步的（pgx Exec 默认短 timeout）。
package pg

import (
	"context"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
)

type SessionEventRepo struct {
	pool *pgxpool.Pool
}

func NewSessionEventRepo(pool *pgxpool.Pool) *SessionEventRepo {
	return &SessionEventRepo{pool: pool}
}

// Save — 同步写一条 agent_session_events。timeout 2s (session ctx 一般 < 这个)。
// event_type 必须在已知集合里 — 参考 schema.go 第 580 行注释。
func (r *SessionEventRepo) Save(ctx context.Context, ev *AgentSessionEvent) error {
	if r.pool == nil {
		return fmt.Errorf("pg pool nil")
	}
	if ev == nil {
		return fmt.Errorf("nil event")
	}
	if ev.SessionID == "" || ev.TenantID == "" || ev.CallID == "" || ev.EventType == "" {
		return fmt.Errorf("missing required fields: session/tenant/call/event_type")
	}

	// 2s 独立 timeout — 调用方可能给的是 context.Background() 或 session ctx
	writeCtx, cancel := context.WithTimeout(ctx, 2*time.Second)
	defer cancel()

	const q = `INSERT INTO agent_session_events
		(session_id, tenant_id, call_id, seq, event_type, leg, data)
		VALUES ($1, $2, $3, $4, $5, $6, $7)
		ON CONFLICT (session_id, seq) DO NOTHING`

	var leg *string
	if ev.Leg != nil && *ev.Leg != "" {
		s := *ev.Leg
		leg = &s
	}
	if ev.Data == nil {
		ev.Data = map[string]any{}
	}

	_, err := r.pool.Exec(writeCtx, q,
		ev.SessionID, ev.TenantID, ev.CallID,
		ev.Seq, ev.EventType, leg, ev.Data,
	)
	return err
}
