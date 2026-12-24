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
	"time"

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

// FetchPending 原子「取出并占用」一批待拨号码。
//
// 单条 UPDATE ... WHERE record_id IN (SELECT ... FOR UPDATE SKIP LOCKED) RETURNING：
//   - 取号与置 dialing 在同一个语句里完成，不存在「取到但没标记」的窗口
//   - SKIP LOCKED 保证多实例/多 goroutine 不抢同一行
//   - next_dial_at 支持重试退避（重试中的号码未到点不被取出）
func (r *NumberRepo) FetchPending(ctx context.Context, campaignID string, limit int) ([]campaign.NumberRecord, error) {
	const q = `
		UPDATE number_records SET status = 'dialing', last_dial_at = NOW()
		WHERE record_id IN (
		    SELECT record_id FROM number_records
		    WHERE campaign_id = $1
		      AND status = 'pending'
		      AND (next_dial_at IS NULL OR next_dial_at <= NOW())
		      AND (last_dial_at IS NULL OR last_dial_at < NOW() - INTERVAL '10 seconds')
		    ORDER BY record_id ASC
		    LIMIT $2
		    FOR UPDATE SKIP LOCKED
		)
		RETURNING record_id, phone, COALESCE(name, ''), status, COALESCE(attempt, 0), COALESCE(last_result, '')`
	rows, err := r.pool.Query(ctx, q, campaignID, limit)
	if err != nil {
		return nil, fmt.Errorf("fetch pending: %w", err)
	}
	defer rows.Close()

	result := make([]campaign.NumberRecord, 0, limit)
	for rows.Next() {
		var rec campaign.NumberRecord
		if err := rows.Scan(&rec.RecordID, &rec.Phone, &rec.Name, &rec.Status, &rec.Attempt, &rec.LastResult); err != nil {
			return nil, fmt.Errorf("scan pending: %w", err)
		}
		rec.CampaignID = campaignID
		result = append(result, rec)
	}
	return result, rows.Err()
}

// ScheduleRetry 拨号失败但未达上限：退回 pending 并设置下次拨号时间
func (r *NumberRepo) ScheduleRetry(ctx context.Context, recordID int64, attempt int, nextDialAt time.Time) error {
	const q = `UPDATE number_records
		SET status = 'pending', attempt = $1, next_dial_at = $2, last_result = 'retry_scheduled'
		WHERE record_id = $3`
	_, err := r.pool.Exec(ctx, q, attempt, nextDialAt, recordID)
	return err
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
// 任务号码池（M6）
// =============================================================================

// ImportFromGroup 把号码组内的号码复制进任务号码池（任务内按 phone 去重，黑名单跳过）。
// 返回 (插入数, 跳过数)。
func (r *NumberRepo) ImportFromGroup(ctx context.Context, campaignID, groupID string) (int, int, error) {
	// 显式 ::varchar 转换：同一个占位符同时出现在 INSERT 目标列与 WHERE 比较里，
	// 不写转换时 PG 会推断出冲突的类型（inconsistent types deduced for parameter）。
	const q = `
		WITH src AS (
		    SELECT DISTINCT ON (phone) phone, COALESCE(name, '') AS name
		    FROM number_records
		    WHERE group_id = $2::varchar AND status NOT IN ('dnc', 'do_not_call')
		    ORDER BY phone, record_id
		), ins AS (
		    INSERT INTO number_records (campaign_id, phone, name, status, group_id)
		    SELECT $1::varchar, s.phone, s.name, 'pending', $2::varchar
		    FROM src s
		    WHERE NOT EXISTS (
		        SELECT 1 FROM number_records t
		        WHERE t.campaign_id = $1::varchar AND t.phone = s.phone
		    )
		    RETURNING record_id
		)
		SELECT (SELECT COUNT(*) FROM ins), (SELECT COUNT(*) FROM src)`
	var inserted, total int
	if err := r.pool.QueryRow(ctx, q, campaignID, groupID).Scan(&inserted, &total); err != nil {
		return 0, 0, fmt.Errorf("import from group: %w", err)
	}
	return inserted, total - inserted, nil
}

// ListCampaignNumbers 任务号码池（分页/状态筛选/关键词）
func (r *NumberRepo) ListCampaignNumbers(ctx context.Context, campaignID, status, keyword string, page, size int) (*Page[NumberRow], error) {
	if page <= 0 {
		page = 1
	}
	if size <= 0 || size > 500 {
		size = 50
	}
	where := `WHERE campaign_id = $1`
	args := []any{campaignID}
	if status != "" {
		args = append(args, status)
		where += fmt.Sprintf(" AND status = $%d", len(args))
	}
	if keyword != "" {
		args = append(args, "%"+keyword+"%")
		where += fmt.Sprintf(" AND (phone LIKE $%d OR name LIKE $%d)", len(args), len(args))
	}

	var total int64
	if err := r.pool.QueryRow(ctx, `SELECT COUNT(*) FROM number_records `+where, args...).Scan(&total); err != nil {
		return nil, fmt.Errorf("count campaign numbers: %w", err)
	}
	args = append(args, size, (page-1)*size)
	rows, err := r.pool.Query(ctx, `
		SELECT record_id, group_id, phone, COALESCE(name,''), status, attempt, COALESCE(last_result,'')
		FROM number_records `+where+`
		ORDER BY record_id DESC
		LIMIT $`+itoa(len(args)-1)+` OFFSET $`+itoa(len(args)), args...)
	if err != nil {
		return nil, fmt.Errorf("list campaign numbers: %w", err)
	}
	defer rows.Close()

	items := []NumberRow{}
	for rows.Next() {
		var n NumberRow
		if err := rows.Scan(&n.RecordID, &n.GroupID, &n.Phone, &n.Name, &n.Status, &n.Attempt, &n.LastResult); err != nil {
			return nil, fmt.Errorf("scan campaign number: %w", err)
		}
		items = append(items, n)
	}
	return &Page[NumberRow]{Items: items, Total: total, Page: page, PageSize: size}, rows.Err()
}

// ResetCampaignPool 任务号码池重置为待拨（黑名单保持不变）
func (r *NumberRepo) ResetCampaignPool(ctx context.Context, campaignID string) (int64, error) {
	ct, err := r.pool.Exec(ctx, `
		UPDATE number_records
		SET status = 'pending', attempt = 0, last_result = '', next_dial_at = NULL
		WHERE campaign_id = $1 AND status NOT IN ('dnc', 'do_not_call')`, campaignID)
	if err != nil {
		return 0, fmt.Errorf("reset campaign pool: %w", err)
	}
	return ct.RowsAffected(), nil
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
