// Package pg — 号码组仓储（M5）
package pg

import (
	"context"
	"errors"
	"fmt"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// NumberGroupRepo — number_groups 仓储
type NumberGroupRepo struct {
	pool *pgxpool.Pool
}

func NewNumberGroupRepo(pool *pgxpool.Pool) *NumberGroupRepo {
	return &NumberGroupRepo{pool: pool}
}

// NumberGroupStat — 号码组 + 状态计数（列表页展示）
type NumberGroupStat struct {
	NumberGroup
	Total   int64 `json:"total"`
	Pending int64 `json:"pending"`
	Done    int64 `json:"done"`
	Failed  int64 `json:"failed"`
	DNC     int64 `json:"dnc"`
}

// NumberRow — 号码行（组内 / 任务号码池列表）
type NumberRow struct {
	RecordID    int64   `json:"record_id"`
	GroupID     *string `json:"group_id,omitempty"`
	Phone       string  `json:"phone"`
	Name        string  `json:"name"`
	Status      string  `json:"status"`
	Attempt     int64   `json:"attempt"`
	LastResult  string  `json:"last_result"`
	DurationMS  int64   `json:"duration_ms"`
	CallID      string  `json:"call_id"`
	CustomerTag string  `json:"customer_tag"`
}

// List 号码组列表（含各状态计数）
func (r *NumberGroupRepo) List(ctx context.Context, tenantID string) ([]NumberGroupStat, error) {
	rows, err := r.pool.Query(ctx, `
		SELECT g.group_id, g.tenant_id, g.name, g.description, g.created_at, g.updated_at,
		       COUNT(n.record_id),
		       COUNT(*) FILTER (WHERE n.status = 'pending'),
		       COUNT(*) FILTER (WHERE n.status IN ('done','success','connected')),
		       COUNT(*) FILTER (WHERE n.status = 'failed'),
		       COUNT(*) FILTER (WHERE n.status IN ('dnc','do_not_call'))
		FROM number_groups g
		LEFT JOIN number_records n ON n.group_id = g.group_id
		WHERE g.tenant_id = $1
		GROUP BY g.group_id
		ORDER BY g.updated_at DESC`, tenantID)
	if err != nil {
		return nil, fmt.Errorf("list number groups: %w", err)
	}
	defer rows.Close()
	out := []NumberGroupStat{}
	for rows.Next() {
		var s NumberGroupStat
		if err := rows.Scan(&s.GroupID, &s.TenantID, &s.Name, &s.Description,
			&s.CreatedAt, &s.UpdatedAt, &s.Total, &s.Pending, &s.Done, &s.Failed, &s.DNC); err != nil {
			return nil, fmt.Errorf("scan number group: %w", err)
		}
		out = append(out, s)
	}
	return out, rows.Err()
}

// Get 单条号码组
func (r *NumberGroupRepo) Get(ctx context.Context, tenantID, groupID string) (*NumberGroup, error) {
	var g NumberGroup
	err := r.pool.QueryRow(ctx, `
		SELECT group_id, tenant_id, name, description, created_at, updated_at
		FROM number_groups WHERE group_id = $1 AND tenant_id = $2`, groupID, tenantID,
	).Scan(&g.GroupID, &g.TenantID, &g.Name, &g.Description, &g.CreatedAt, &g.UpdatedAt)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return nil, ErrFlowNotFound
		}
		return nil, err
	}
	return &g, nil
}

// Create 新建号码组
func (r *NumberGroupRepo) Create(ctx context.Context, g *NumberGroup) error {
	_, err := r.pool.Exec(ctx, `
		INSERT INTO number_groups (group_id, tenant_id, name, description)
		VALUES ($1,$2,$3,$4)`, g.GroupID, g.TenantID, g.Name, g.Description)
	if err != nil {
		return fmt.Errorf("insert number group: %w", err)
	}
	return nil
}

// Update 更新名称/描述
func (r *NumberGroupRepo) Update(ctx context.Context, g *NumberGroup) error {
	ct, err := r.pool.Exec(ctx, `
		UPDATE number_groups SET name=$1, description=$2
		WHERE group_id=$3 AND tenant_id=$4`, g.Name, g.Description, g.GroupID, g.TenantID)
	if err != nil {
		return fmt.Errorf("update number group: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrFlowNotFound
	}
	return nil
}

// Delete 删除号码组及其号码（组内号码记录一并删除）
func (r *NumberGroupRepo) Delete(ctx context.Context, tenantID, groupID string) error {
	tx, err := r.pool.Begin(ctx)
	if err != nil {
		return err
	}
	defer tx.Rollback(ctx) //nolint:errcheck

	if _, err := tx.Exec(ctx, `DELETE FROM number_records WHERE group_id = $1`, groupID); err != nil {
		return fmt.Errorf("delete group numbers: %w", err)
	}
	ct, err := tx.Exec(ctx, `DELETE FROM number_groups WHERE group_id=$1 AND tenant_id=$2`, groupID, tenantID)
	if err != nil {
		return fmt.Errorf("delete number group: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrFlowNotFound
	}
	return tx.Commit(ctx)
}

// ListNumbers 组内号码（分页/状态筛选/关键词）
func (r *NumberGroupRepo) ListNumbers(ctx context.Context, groupID, status, keyword string, page, size int) (*Page[NumberRow], error) {
	if page <= 0 {
		page = 1
	}
	if size <= 0 || size > 500 {
		size = 50
	}
	where := `WHERE group_id = $1`
	args := []any{groupID}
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
		return nil, fmt.Errorf("count numbers: %w", err)
	}

	args = append(args, size, (page-1)*size)
	rows, err := r.pool.Query(ctx, `
		SELECT record_id, group_id, phone, COALESCE(name,''), status, attempt, COALESCE(last_result,'')
		FROM number_records `+where+`
		ORDER BY record_id DESC
		LIMIT $`+itoa(len(args)-1)+` OFFSET $`+itoa(len(args)), args...)
	if err != nil {
		return nil, fmt.Errorf("list numbers: %w", err)
	}
	defer rows.Close()

	items := []NumberRow{}
	for rows.Next() {
		var n NumberRow
		if err := rows.Scan(&n.RecordID, &n.GroupID, &n.Phone, &n.Name, &n.Status, &n.Attempt, &n.LastResult); err != nil {
			return nil, fmt.Errorf("scan number: %w", err)
		}
		items = append(items, n)
	}
	return &Page[NumberRow]{Items: items, Total: total, Page: page, PageSize: size}, rows.Err()
}

// ImportBatch 批量导入（组内去重），返回 (插入数, 跳过数)
func (r *NumberGroupRepo) ImportBatch(ctx context.Context, groupID string, records []NumberRow) (int, int, error) {
	if len(records) == 0 {
		return 0, 0, nil
	}
	// 取已有号码做去重
	existing := map[string]bool{}
	rows, err := r.pool.Query(ctx, `SELECT phone FROM number_records WHERE group_id = $1`, groupID)
	if err != nil {
		return 0, 0, fmt.Errorf("load existing phones: %w", err)
	}
	for rows.Next() {
		var p string
		if err := rows.Scan(&p); err != nil {
			rows.Close()
			return 0, 0, err
		}
		existing[p] = true
	}
	rows.Close()

	batch := &pgx.Batch{}
	inserted, skipped := 0, 0
	for _, rec := range records {
		if existing[rec.Phone] {
			skipped++
			continue
		}
		existing[rec.Phone] = true
		batch.Queue(`INSERT INTO number_records (group_id, phone, name, status) VALUES ($1,$2,$3,'pending')`,
			groupID, rec.Phone, rec.Name)
		inserted++
	}
	if inserted == 0 {
		return 0, skipped, nil
	}

	br := r.pool.SendBatch(ctx, batch)
	defer br.Close()
	for i := 0; i < inserted; i++ {
		if _, err := br.Exec(); err != nil {
			return 0, skipped, fmt.Errorf("batch insert: %w", err)
		}
	}
	// 刷新组更新时间
	_, _ = r.pool.Exec(ctx, `UPDATE number_groups SET updated_at = NOW() WHERE group_id = $1`, groupID)
	return inserted, skipped, nil
}

// ResetGroup 组内号码状态重置为 pending
func (r *NumberGroupRepo) ResetGroup(ctx context.Context, groupID string) (int64, error) {
	ct, err := r.pool.Exec(ctx, `
		UPDATE number_records SET status='pending', attempt=0, last_result=''
		WHERE group_id = $1 AND status <> 'dnc'`, groupID)
	if err != nil {
		return 0, fmt.Errorf("reset group: %w", err)
	}
	return ct.RowsAffected(), nil
}

// Batch 批量操作：dnc / delete / reset
func (r *NumberGroupRepo) Batch(ctx context.Context, groupID, action string, ids []int64) (int64, error) {
	if len(ids) == 0 {
		return 0, nil
	}
	var sql string
	switch action {
	case "dnc":
		sql = `UPDATE number_records SET status='dnc' WHERE group_id=$1 AND record_id = ANY($2)`
	case "reset":
		sql = `UPDATE number_records SET status='pending', attempt=0, last_result='' WHERE group_id=$1 AND record_id = ANY($2)`
	case "delete":
		sql = `DELETE FROM number_records WHERE group_id=$1 AND record_id = ANY($2)`
	default:
		return 0, fmt.Errorf("unknown action %q", action)
	}
	ct, err := r.pool.Exec(ctx, sql, groupID, ids)
	if err != nil {
		return 0, fmt.Errorf("batch %s: %w", action, err)
	}
	return ct.RowsAffected(), nil
}

// ExportRows 导出组内全部号码
func (r *NumberGroupRepo) ExportRows(ctx context.Context, groupID string) ([]NumberRow, error) {
	rows, err := r.pool.Query(ctx, `
		SELECT record_id, group_id, phone, COALESCE(name,''), status, attempt, COALESCE(last_result,'')
		FROM number_records WHERE group_id = $1 ORDER BY record_id`, groupID)
	if err != nil {
		return nil, fmt.Errorf("export numbers: %w", err)
	}
	defer rows.Close()
	out := []NumberRow{}
	for rows.Next() {
		var n NumberRow
		if err := rows.Scan(&n.RecordID, &n.GroupID, &n.Phone, &n.Name, &n.Status, &n.Attempt, &n.LastResult); err != nil {
			return nil, err
		}
		out = append(out, n)
	}
	return out, rows.Err()
}
