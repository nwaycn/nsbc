// Package pg — Badcase / Boundary 事件持久化 + 聚合查询。
//
// 闭环设计:
//   1. Session.RunTurn → BoundaryChecker.Check() → boundary_events INSERT
//   2. Admin API GET /tenants/:tid/badcases → 聚合 top 10 拦截原因
//   3. Admin API POST /tenants/:tid/badcases/suggest → LLM 生成建议
//   4. Admin API POST /tenants/:tid/badcases/approve → 自动更新 tenant YAML / 写 knowledge_chunks
//
// 关键 SQL:
//   FetchRecent:  WHERE tenant_id=$1 AND created_at > NOW() - $2  ORDER BY created_at DESC
//   AggregateByType:  GROUP BY boundary_type, action → COUNT + 典型文本
package pg

import (
	"context"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
)

// =============================================================================
// BoundaryEvent — 一条收敛事件
// =============================================================================

type BoundaryEvent struct {
	EventID      int64          `json:"event_id"`
	SessionID    string         `json:"session_id"`
	TenantID     string         `json:"tenant_id"`
	CallID       string         `json:"call_id"`
	BoundaryType string         `json:"boundary_type"`
	Action       string         `json:"action"`
	ActionDest   string         `json:"action_dest"`
	OriginalText string         `json:"original_text"`
	SafeText     string         `json:"safe_text"`
	Details      map[string]any `json:"details"`
	CreatedAt    time.Time      `json:"created_at"`
}

// BadcaseSuggestion — Admin API 返回的一条建议
type BadcaseSuggestion struct {
	Category      string `json:"category"`       // blocked_phrase_add | knowledge_gap | skill_add
	Summary       string `json:"summary"`        // 一句话描述
	SampleTexts   []string `json:"sample_texts"` // 典型触发文本
	Suggestion    string `json:"suggestion"`     // 具体建议（LLM 生成）
	ApproveAction string `json:"approve_action"` // add_blocked_phrase | add_knowledge_chunk | add_skill
}

// BadcaseAggregate — 聚合视图
type BadcaseAggregate struct {
	BoundaryType string `json:"boundary_type"`
	Action       string `json:"action"`
	Count        int    `json:"count"`
	SampleText   string `json:"sample_text"`
	SampleReason string `json:"sample_reason"`
}

type BadcaseRepo struct {
	pool *pgxpool.Pool
}

func NewBadcaseRepo(pool *pgxpool.Pool) *BadcaseRepo {
	return &BadcaseRepo{pool: pool}
}

// =============================================================================
// Write: SaveBoundaryEvent — RunTurn 拦截时调用
// =============================================================================

func (r *BadcaseRepo) SaveBoundaryEvent(ctx context.Context, ev BoundaryEvent) error {
	const q = `INSERT INTO boundary_events
		(session_id, tenant_id, call_id, boundary_type, action, action_dest, original_text, safe_text, details)
		VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9)`
	_, err := r.pool.Exec(ctx, q,
		ev.SessionID, ev.TenantID, ev.CallID,
		ev.BoundaryType, ev.Action, ev.ActionDest,
		ev.OriginalText, ev.SafeText, ev.Details,
	)
	return err
}

// =============================================================================
// Query: 聚合 badcase（Admin API 首页）
// =============================================================================

// AggregateByType — GROUP BY boundary_type + action，取 count + 最近一条的样本
func (r *BadcaseRepo) AggregateByType(ctx context.Context, tenantID string, since time.Duration) ([]BadcaseAggregate, error) {
	const q = `
		WITH cnt AS (
			SELECT boundary_type, action, COUNT(*) AS c
			FROM boundary_events
			WHERE tenant_id = $1 AND created_at > NOW() - $2
			GROUP BY boundary_type, action
			ORDER BY c DESC
			LIMIT 20
		),
		samples AS (
			SELECT DISTINCT ON (e.boundary_type, e.action)
				e.boundary_type, e.action, e.original_text, e.details->>'reason' AS reason
			FROM boundary_events e
			WHERE e.tenant_id = $1 AND e.created_at > NOW() - $2
			ORDER BY e.boundary_type, e.action, e.created_at DESC
		)
		SELECT c.boundary_type, c.action, c.c AS count, s.original_text, s.reason
		FROM cnt c LEFT JOIN samples s ON c.boundary_type = s.boundary_type AND c.action = s.action
		ORDER BY c.c DESC
	`
	rows, err := r.pool.Query(ctx, q, tenantID, since)
	if err != nil {
		return nil, fmt.Errorf("aggregate: %w", err)
	}
	defer rows.Close()

	var result []BadcaseAggregate
	for rows.Next() {
		var a BadcaseAggregate
		var sample, reason *string
		if err := rows.Scan(&a.BoundaryType, &a.Action, &a.Count, &sample, &reason); err != nil {
			return nil, fmt.Errorf("scan: %w", err)
		}
		if sample != nil {
			a.SampleText = *sample
		}
		if reason != nil {
			a.SampleReason = *reason
		}
		result = append(result, a)
	}
	return result, rows.Err()
}

// FetchSamples — 某一类拦截的典型样本（去重后 top N）
func (r *BadcaseRepo) FetchSamples(ctx context.Context, tenantID, boundaryType string, since time.Duration, limit int) ([]BoundaryEvent, error) {
	const q = `
		SELECT event_id, session_id, tenant_id, call_id, boundary_type, action, action_dest,
		       original_text, safe_text, details, created_at
		FROM boundary_events
		WHERE tenant_id = $1 AND boundary_type = $2 AND created_at > NOW() - $3
		ORDER BY created_at DESC
		LIMIT $4
	`
	rows, err := r.pool.Query(ctx, q, tenantID, boundaryType, since, limit)
	if err != nil {
		return nil, err
	}
	defer rows.Close()

	var result []BoundaryEvent
	for rows.Next() {
		var ev BoundaryEvent
		var detailsBytes []byte
		if err := rows.Scan(&ev.EventID, &ev.SessionID, &ev.TenantID, &ev.CallID,
			&ev.BoundaryType, &ev.Action, &ev.ActionDest,
			&ev.OriginalText, &ev.SafeText, &detailsBytes, &ev.CreatedAt); err != nil {
			return nil, err
		}
		result = append(result, ev)
	}
	return result, rows.Err()
}

// =============================================================================
// MarkAgentSessionBadcase — Admin 手工标记某个会话是 badcase
// =============================================================================

func (r *BadcaseRepo) MarkAgentSessionBadcase(ctx context.Context, sessionID string, badcase bool) error {
	const q = `UPDATE agent_sessions SET badcase = $1 WHERE session_id = $2`
	_, err := r.pool.Exec(ctx, q, badcase, sessionID)
	return err
}

// =============================================================================
// Knowledge Chunk insert — Admin approve → 写知识库
// =============================================================================

func (r *BadcaseRepo) InsertKnowledgeChunk(ctx context.Context, kbID, content string, metadata map[string]any) (int64, error) {
	const q = `INSERT INTO knowledge_chunks (kb_id, content, metadata)
		VALUES ($1, $2, $3)
		RETURNING chunk_id`
	var id int64
	if err := r.pool.QueryRow(ctx, q, kbID, content, metadata).Scan(&id); err != nil {
		return 0, err
	}
	return id, nil
}
