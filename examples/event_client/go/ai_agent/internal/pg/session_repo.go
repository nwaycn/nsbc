// Package pg — SessionRepo — 写 agent_sessions 主表（状态快照）。
//
// 和 SessionEventRepo（agent_session_events 事件流）职责分离:
//
//	SessionEventRepo 管"流水"（每次 RunTurn/TTL 都写一条）
//	SessionRepo      管"快照"（每通电话一次 INSERT + 一次 UPDATE）
//
// 调用方 (cmd/agent/main.go) 负责把调用做成 fire-and-forget goroutine。
// 本函数本身同步，pgx Exec 默认短 timeout。
package pg

import (
	"context"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
)

type SessionRepo struct {
	pool *pgxpool.Pool
}

func NewSessionRepo(pool *pgxpool.Pool) *SessionRepo {
	return &SessionRepo{pool: pool}
}

// UpsertSession — 会话启动时 INSERT (ON CONFLICT DO NOTHING 幂等)。
// NewSession 创建后立即调一次，让 agent_sessions 有行、status=listening。
func (r *SessionRepo) UpsertSession(ctx context.Context, s *AgentSession) error {
	if r.pool == nil || s == nil {
		return fmt.Errorf("pool or session nil")
	}
	if s.SessionID == "" || s.TenantID == "" {
		return fmt.Errorf("missing session_id/tenant_id")
	}

	q := `INSERT INTO agent_sessions (
		session_id, tenant_id, call_id, scenario_id, direction,
		origin_number, destination, line_group, status, start_at
	) VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10)
	ON CONFLICT (session_id) DO NOTHING`

	writeCtx, cancel := context.WithTimeout(ctx, 2*time.Second)
	defer cancel()

	_, err := r.pool.Exec(writeCtx, q,
		s.SessionID, s.TenantID, s.CallID, s.ScenarioID, s.Direction,
		s.OriginNumber, s.Destination, s.LineGroup, s.Status, s.StartAt,
	)
	return err
}

// FinishSession — 会话结束时 UPDATE 最终快照。
// Run() defer 里调一次，补全 end_at / duration_ms / final_intent / badcase / status / termination_reason。
func (r *SessionRepo) FinishSession(ctx context.Context, sessionID string, fields FinishFields) error {
	if r.pool == nil || sessionID == "" {
		return fmt.Errorf("pool or session_id nil")
	}

	endAt := time.Now()
	durationMs := int64(0)
	if !fields.StartAt.IsZero() {
		durationMs = endAt.Sub(fields.StartAt).Milliseconds()
	}

	q := `UPDATE agent_sessions SET
		end_at = $1,
		duration_ms = $2,
		status = $3,
		final_intent = $4,
		intent_level = $5,
		badcase = $6,
		termination_reason = $7,
		transferred_to = $8,
		updated_at = NOW()
	WHERE session_id = $9`

	writeCtx, cancel := context.WithTimeout(ctx, 2*time.Second)
	defer cancel()

	_, err := r.pool.Exec(writeCtx, q,
		endAt,
		durationMs,
		fields.Status,
		fields.FinalIntent,
		fields.IntentLevel,
		fields.Badcase,
		fields.TerminationReason,
		fields.TransferredTo,
		sessionID,
	)
	return err
}

// SetRecording — 回填录音路径。rec_path 来自 nsbcd CDR END 事件，
// 是相对 recording 根目录的路径（如 "20261011/8613800000000-8613900000000-abc.wav"）。
func (r *SessionRepo) SetRecording(ctx context.Context, callID, recPath string, durationMS int64) error {
	if r.pool == nil || callID == "" || recPath == "" {
		return nil
	}

	const q = `UPDATE agent_sessions SET
		recording_path = $1,
		recording_ms   = $2,
		updated_at     = NOW()
	WHERE call_id = $3`

	writeCtx, cancel := context.WithTimeout(ctx, 2*time.Second)
	defer cancel()

	_, err := r.pool.Exec(writeCtx, q, recPath, durationMS, callID)
	return err
}

// FinishFields — FinishSession 的可变字段集合。nil 安全：空指针/空字符串跳过。
// StartAt 由 Session.Run defer 传进来算 duration_ms。
type FinishFields struct {
	StartAt           time.Time
	Status            string // ended | transferred
	FinalIntent       string // 当前 RunTurn 里 matched 的 skill_id
	IntentLevel       string // A/B/C/D/E，暂时 "" 兜底
	Badcase           bool
	TerminationReason string // normal | transfer | timeout | hangup
	TransferredTo     string // Transfer() 里的 dest
}
