// Package pg — 呼入路由仓储（M3）
package pg

import (
	"context"
	"errors"
	"fmt"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// RouteRepo — route_rules 仓储
type RouteRepo struct {
	pool *pgxpool.Pool
}

func NewRouteRepo(pool *pgxpool.Pool) *RouteRepo {
	return &RouteRepo{pool: pool}
}

const routeCols = `route_id, tenant_id, match_re, detail_name, route_name, template_id,
	backend_name, profile_name, priority, enabled, nsbc_tenant_id, nsbc_rule_id, sync_status, last_error,
	created_at, updated_at`

func scanRoute(row pgx.Row) (*RouteRule, error) {
	var r RouteRule
	err := row.Scan(&r.RouteID, &r.TenantID, &r.MatchRe, &r.DetailName, &r.RouteName,
		&r.TemplateID, &r.BackendName, &r.ProfileName, &r.Priority, &r.Enabled, &r.NsbcTenantID,
		&r.NsbcRuleID, &r.SyncStatus, &r.LastError, &r.CreatedAt, &r.UpdatedAt)
	if err != nil {
		return nil, err
	}
	return &r, nil
}

// List 列出某租户的全部路由（按优先级倒序）
func (r *RouteRepo) List(ctx context.Context, tenantID string) ([]RouteRule, error) {
	rows, err := r.pool.Query(ctx,
		`SELECT `+routeCols+` FROM route_rules WHERE tenant_id = $1 ORDER BY priority DESC, route_id`, tenantID)
	if err != nil {
		return nil, fmt.Errorf("list route rules: %w", err)
	}
	defer rows.Close()
	out := []RouteRule{}
	for rows.Next() {
		item, err := scanRoute(rows)
		if err != nil {
			return nil, fmt.Errorf("scan route rule: %w", err)
		}
		out = append(out, *item)
	}
	return out, rows.Err()
}

// FindEnabledByBackend 按 backend 名取启用中的路由（优先级倒序第一条）。
// 运行期用：C 侧 AI_SESSION_OPENED 里带的就是 dialplan target 解析出的 backend 名。
// 返回 (nil, nil) 表示没有匹配规则 —— 调用方回退到默认租户 / LLM 对话模式。
func (r *RouteRepo) FindEnabledByBackend(ctx context.Context, backend string) (*RouteRule, error) {
	row := r.pool.QueryRow(ctx,
		`SELECT `+routeCols+` FROM route_rules
		 WHERE backend_name = $1 AND enabled = true
		 ORDER BY priority DESC, route_id LIMIT 1`, backend)
	item, err := scanRoute(row)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return nil, nil
		}
		return nil, err
	}
	return item, nil
}

// ListEnabledByProfile 列出某 profile 下启用的路由（优先级倒序）。
// 运行期用：dialplan target 统一为 local:ai（不带场景名），agent 拿
// (profile, 被叫号) 在这个列表里按 match_re 匹配，命中即选场景。
func (r *RouteRepo) ListEnabledByProfile(ctx context.Context, profile string) ([]RouteRule, error) {
	rows, err := r.pool.Query(ctx,
		`SELECT `+routeCols+` FROM route_rules
		 WHERE profile_name = $1 AND enabled = true
		 ORDER BY priority DESC, route_id`, profile)
	if err != nil {
		return nil, fmt.Errorf("list route rules by profile: %w", err)
	}
	defer rows.Close()
	out := []RouteRule{}
	for rows.Next() {
		item, err := scanRoute(rows)
		if err != nil {
			return nil, fmt.Errorf("scan route rule: %w", err)
		}
		out = append(out, *item)
	}
	return out, rows.Err()
}

// Get 取单条
func (r *RouteRepo) Get(ctx context.Context, tenantID string, id int64) (*RouteRule, error) {
	row := r.pool.QueryRow(ctx,
		`SELECT `+routeCols+` FROM route_rules WHERE route_id = $1 AND tenant_id = $2`, id, tenantID)
	item, err := scanRoute(row)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return nil, ErrFlowNotFound
		}
		return nil, err
	}
	return item, nil
}

// Create 新建（初始 sync_status=pending）
func (r *RouteRepo) Create(ctx context.Context, rule *RouteRule) (int64, error) {
	if rule.SyncStatus == "" {
		rule.SyncStatus = "pending"
	}
	var id int64
	err := r.pool.QueryRow(ctx, `
		INSERT INTO route_rules (tenant_id, match_re, detail_name, route_name, template_id,
			backend_name, profile_name, priority, enabled, nsbc_tenant_id, sync_status)
		VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11)
		RETURNING route_id`,
		rule.TenantID, rule.MatchRe, rule.DetailName, rule.RouteName, rule.TemplateID,
		rule.BackendName, rule.ProfileName, rule.Priority, rule.Enabled, rule.NsbcTenantID, rule.SyncStatus,
	).Scan(&id)
	if err != nil {
		return 0, fmt.Errorf("insert route rule: %w", err)
	}
	return id, nil
}

// Update 更新可编辑字段
func (r *RouteRepo) Update(ctx context.Context, rule *RouteRule) error {
	ct, err := r.pool.Exec(ctx, `
		UPDATE route_rules SET match_re=$1, detail_name=$2, route_name=$3, template_id=$4,
			backend_name=$5, profile_name=$6, priority=$7, enabled=$8
		WHERE route_id=$9 AND tenant_id=$10`,
		rule.MatchRe, rule.DetailName, rule.RouteName, rule.TemplateID,
		rule.BackendName, rule.ProfileName, rule.Priority, rule.Enabled, rule.RouteID, rule.TenantID)
	if err != nil {
		return fmt.Errorf("update route rule: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrFlowNotFound
	}
	return nil
}

// Delete 删除
func (r *RouteRepo) Delete(ctx context.Context, tenantID string, id int64) error {
	ct, err := r.pool.Exec(ctx,
		`DELETE FROM route_rules WHERE route_id = $1 AND tenant_id = $2`, id, tenantID)
	if err != nil {
		return fmt.Errorf("delete route rule: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrFlowNotFound
	}
	return nil
}

// SetSync 回写同步结果（nsbcRuleID 为 nil 表示保持原值）
func (r *RouteRepo) SetSync(ctx context.Context, id int64, nsbcRuleID *int64, status, lastErr string) error {
	if nsbcRuleID != nil {
		_, err := r.pool.Exec(ctx,
			`UPDATE route_rules SET nsbc_rule_id=$1, sync_status=$2, last_error=$3 WHERE route_id=$4`,
			*nsbcRuleID, status, lastErr, id)
		return err
	}
	_, err := r.pool.Exec(ctx,
		`UPDATE route_rules SET sync_status=$1, last_error=$2 WHERE route_id=$3`,
		status, lastErr, id)
	return err
}
