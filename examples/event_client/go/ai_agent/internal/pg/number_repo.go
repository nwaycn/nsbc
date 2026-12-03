// Package pg — PostgreSQL 仓储层。
//
// NumberRepo + DNCRepo 实现 campaign.NumberSource / campaign.DNCNumberSource 接口。
// 关键 SQL:
//   FetchPending: SELECT FOR UPDATE SKIP LOCKED — 分布式安全，两个 scheduler 不互锁
//   IsDNC:        SELECT 1 FROM dnc_records — 主键查询 O(logN)
package pg

import (
	"context"
	"fmt"

	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/campaign"
)

// =============================================================================
// NumberRepo — number_records 表访问
// =============================================================================

type NumberRepo struct {
	pool *pgxpool.Pool
}

func NewNumberRepo(pool *pgxpool.Pool) *NumberRepo {
	return &NumberRepo{pool: pool}
}

// FetchPending 拉取 status=pending 且 retry 时间已到的号码。
// SELECT FOR UPDATE SKIP LOCKED — 分布式安全:
//   - 同一行只会被一个事务拿到
//   - 被其他事务锁住的行直接 skip，不阻塞
func (r *NumberRepo) FetchPending(ctx context.Context, campaignID string, limit int) ([]campaign.NumberRecord, error) {
	const q = `
		BEGIN;
		SELECT record_id, phone, name, status, COALESCE(attempt, 0), COALESCE(last_result, '')
		FROM number_records
		WHERE campaign_id = $1
		  AND status = 'pending'
		  AND (last_dial_at IS NULL OR last_dial_at < NOW() - INTERVAL '10 seconds')
		ORDER BY record_id ASC
		LIMIT $2
		FOR UPDATE SKIP LOCKED;
	`
	// SKIP LOCKED 必须在事务里
	tx, err := r.pool.Begin(ctx)
	if err != nil {
		return nil, fmt.Errorf("begin tx: %w", err)
	}
	defer tx.Rollback(ctx)

	rows, err := tx.Query(ctx, q, campaignID, limit)
	if err != nil {
		return nil, fmt.Errorf("fetch pending: %w", err)
	}
	defer rows.Close()

	var result []campaign.NumberRecord
	for rows.Next() {
		var rec campaign.NumberRecord
		if err := rows.Scan(&rec.RecordID, &rec.Phone, &rec.Name, &rec.Status, &rec.Attempt, &rec.LastResult); err != nil {
			return nil, fmt.Errorf("scan: %w", err)
		}
		rec.CampaignID = campaignID
		result = append(result, rec)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("rows: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return nil, fmt.Errorf("commit: %w", err)
	}
	return result, nil
}

// MarkDialing 批量标记为 dialing（刚从 SKIP LOCKED 拉出来的行）
func (r *NumberRepo) MarkDialing(ctx context.Context, recordIDs []int64) error {
	if len(recordIDs) == 0 {
		return nil
	}
	const q = `UPDATE number_records SET status = 'dialing', last_dial_at = NOW() WHERE record_id = ANY($1)`
	_, err := r.pool.Exec(ctx, q, recordIDs)
	return err
}

// MarkResult 标记最终结果
func (r *NumberRepo) MarkResult(ctx context.Context, recordID int64, status, result string) error {
	const q = `UPDATE number_records
		SET status = $1, attempt = attempt + 1, last_result = $2, last_dial_at = NOW()
		WHERE record_id = $3`
	_, err := r.pool.Exec(ctx, q, status, result, recordID)
	return err
}

// MarkDNC 批量标记为 dnc
func (r *NumberRepo) MarkDNC(ctx context.Context, recordIDs []int64) error {
	if len(recordIDs) == 0 {
		return nil
	}
	const q = `UPDATE number_records SET status = 'dnc', last_result = 'dnc' WHERE record_id = ANY($1)`
	_, err := r.pool.Exec(ctx, q, recordIDs)
	return err
}

// InsertNumbers 批量插入号码（Admin API 导入时用）
func (r *NumberRepo) InsertNumbers(ctx context.Context, campaignID string, records []campaign.NumberRecord) (int, error) {
	if len(records) == 0 {
		return 0, nil
	}
	const q = `INSERT INTO number_records (campaign_id, phone, name, status) VALUES ($1, $2, $3, 'pending')`
	total := 0
	for _, rec := range records {
		if _, err := r.pool.Exec(ctx, q, campaignID, rec.Phone, rec.Name); err != nil {
			return total, fmt.Errorf("insert record: %w (phone=%s)", err, rec.Phone)
		}
		total++
	}
	return total, nil
}

// ImportNumbers 导入 CSV 格式号码文件路径（简化：直接用 records list）
func (r *NumberRepo) ImportNumbers(ctx context.Context, campaignID string, phones []string) (int, error) {
	if len(phones) == 0 {
		return 0, nil
	}
	recs := make([]campaign.NumberRecord, 0, len(phones))
	for _, p := range phones {
		recs = append(recs, campaign.NumberRecord{Phone: p})
	}
	return r.InsertNumbers(ctx, campaignID, recs)
}

// =============================================================================
// DNCRepo — dnc_records 表访问
// =============================================================================

type DNCRepo struct {
	pool *pgxpool.Pool
}

func NewDNCRepo(pool *pgxpool.Pool) *DNCRepo {
	return &DNCRepo{pool: pool}
}

// IsDNC 检查号码是否在 DNC 列表（tenant 级优先 → 全局兜底 tenant_id 为空）
func (r *DNCRepo) IsDNC(ctx context.Context, tenantID, phone string) (bool, error) {
	const q = `SELECT EXISTS(
		SELECT 1 FROM dnc_records
		WHERE phone = $1 AND (tenant_id = $2 OR tenant_id = '')
	)`
	var exists bool
	if err := r.pool.QueryRow(ctx, q, phone, tenantID).Scan(&exists); err != nil {
		return false, fmt.Errorf("is dnc: %w", err)
	}
	return exists, nil
}

// AddDNC 批量加入 DNC
func (r *DNCRepo) AddDNC(ctx context.Context, tenantID string, phones []string) (int, error) {
	const q = `INSERT INTO dnc_records (phone, tenant_id) VALUES ($1, $2)
		ON CONFLICT (phone) DO NOTHING`
	total := 0
	for _, p := range phones {
		if _, err := r.pool.Exec(ctx, q, p, tenantID); err != nil {
			return total, fmt.Errorf("add dnc %s: %w", p, err)
		}
		total++
	}
	return total, nil
}

// RemoveDNC 移除单个号码
func (r *DNCRepo) RemoveDNC(ctx context.Context, phone string) error {
	_, err := r.pool.Exec(ctx, `DELETE FROM dnc_records WHERE phone = $1`, phone)
	return err
}
