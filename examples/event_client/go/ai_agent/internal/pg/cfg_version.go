// cfg_version.go — 租户配置单调版本（热重载判定）。
//
// 文档依据：AI智能技能与知识库管理.md §3.3.5 / §3.4（审计 N1）。
// 不用 MAX(updated_at)：删除/解绑后 MAX 可能不变或变小，TTL 会误判「未变」。
//
// 递增必须用 UPSERT：新租户若未初始化行，裸 UPDATE 影响 0 行 → 版本永远不增。
package pg

import (
	"context"
	"fmt"

	"github.com/jackc/pgx/v5/pgxpool"
)

// bumpVersionSQL 单个租户版本 UPSERT +1（文档 §3.4 的定稿写法）
const bumpVersionSQL = `
INSERT INTO tenant_cfg_version(tenant_id, version, updated_at)
VALUES ($1, 1, NOW())
ON CONFLICT (tenant_id) DO UPDATE
   SET version = tenant_cfg_version.version + 1,
       updated_at = NOW()
RETURNING version`

// BumpTenantCfgVersion 租户配置版本 +1，返回递增后的版本号。
func BumpTenantCfgVersion(ctx context.Context, pool *pgxpool.Pool, tenantID string) (int64, error) {
	if pool == nil {
		return 0, fmt.Errorf("pg pool not configured")
	}
	var v int64
	if err := pool.QueryRow(ctx, bumpVersionSQL, tenantID).Scan(&v); err != nil {
		return 0, fmt.Errorf("bump tenant cfg version: %w", err)
	}
	return v, nil
}

// BumpAllTenantCfgVersions 平台级技能（tenant_id IS NULL）变更后广播：
// 所有租户版本 +1，返回受影响租户列表（供调用方逐租户重载）。
func BumpAllTenantCfgVersions(ctx context.Context, pool *pgxpool.Pool) ([]string, error) {
	if pool == nil {
		return nil, fmt.Errorf("pg pool not configured")
	}
	rows, err := pool.Query(ctx, `
INSERT INTO tenant_cfg_version(tenant_id, version, updated_at)
SELECT tenant_id, 1, NOW() FROM tenants
ON CONFLICT (tenant_id) DO UPDATE
   SET version = tenant_cfg_version.version + 1,
       updated_at = NOW()
RETURNING tenant_id`)
	if err != nil {
		return nil, fmt.Errorf("bump all tenant cfg versions: %w", err)
	}
	defer rows.Close()

	var ids []string
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err != nil {
			return nil, fmt.Errorf("scan tenant id: %w", err)
		}
		ids = append(ids, id)
	}
	return ids, rows.Err()
}

// TenantCfgVersion 读取租户当前配置版本（未初始化返回 0, nil）。
func TenantCfgVersion(ctx context.Context, pool *pgxpool.Pool, tenantID string) (int64, error) {
	if pool == nil {
		return 0, fmt.Errorf("pg pool not configured")
	}
	var v int64
	err := pool.QueryRow(ctx, `SELECT version FROM tenant_cfg_version WHERE tenant_id = $1`, tenantID).Scan(&v)
	if err != nil {
		if isNoRows(err) {
			return 0, nil
		}
		return 0, fmt.Errorf("read tenant cfg version: %w", err)
	}
	return v, nil
}

// InitTenantCfgVersion 租户创建流程补一条初始化行（幂等）。
func InitTenantCfgVersion(ctx context.Context, pool *pgxpool.Pool, tenantID string) error {
	if pool == nil {
		return fmt.Errorf("pg pool not configured")
	}
	_, err := pool.Exec(ctx, `
INSERT INTO tenant_cfg_version(tenant_id, version, updated_at) VALUES ($1, 0, NOW())
ON CONFLICT (tenant_id) DO NOTHING`, tenantID)
	if err != nil {
		return fmt.Errorf("init tenant cfg version: %w", err)
	}
	return nil
}
