// Package pg — 频次策略（租户级）：网页"频次设置"里维护，外呼调度启动时读取。
package pg

import (
	"context"
	"errors"
	"fmt"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// DialPolicy 租户级频次策略
type DialPolicy struct {
	TenantID         string `json:"tenant_id"`
	DailyCallLimit   int    `json:"daily_call_limit"`   // 单号码每日呼叫上限，0 = 不限
	DefaultDedupDays int    `json:"default_dedup_days"` // 新建任务默认去重天数（前端预填）
}

// DialPolicyRepo dial_policies 表访问
type DialPolicyRepo struct {
	pool *pgxpool.Pool
}

// NewDialPolicyRepo 构造
func NewDialPolicyRepo(pool *pgxpool.Pool) *DialPolicyRepo {
	return &DialPolicyRepo{pool: pool}
}

// Get 读租户策略；未配置时返回默认值（1 次/天、不去重），不报错
func (r *DialPolicyRepo) Get(ctx context.Context, tenantID string) (*DialPolicy, error) {
	p := &DialPolicy{TenantID: tenantID, DailyCallLimit: 1}
	err := r.pool.QueryRow(ctx,
		`SELECT daily_call_limit, default_dedup_days FROM dial_policies WHERE tenant_id = $1`, tenantID).
		Scan(&p.DailyCallLimit, &p.DefaultDedupDays)
	if errors.Is(err, pgx.ErrNoRows) {
		return p, nil
	}
	if err != nil {
		return nil, fmt.Errorf("get dial policy: %w", err)
	}
	return p, nil
}

// Upsert 保存租户策略
func (r *DialPolicyRepo) Upsert(ctx context.Context, p *DialPolicy) error {
	if p == nil || p.TenantID == "" {
		return errors.New("dial policy invalid")
	}
	_, err := r.pool.Exec(ctx, `
		INSERT INTO dial_policies (tenant_id, daily_call_limit, default_dedup_days, updated_at)
		VALUES ($1, $2, $3, NOW())
		ON CONFLICT (tenant_id) DO UPDATE SET
		    daily_call_limit = EXCLUDED.daily_call_limit,
		    default_dedup_days = EXCLUDED.default_dedup_days,
		    updated_at = NOW()`,
		p.TenantID, p.DailyCallLimit, p.DefaultDedupDays)
	if err != nil {
		return fmt.Errorf("upsert dial policy: %w", err)
	}
	return nil
}
