// Package pg provides PostgreSQL connection + schema initialization
// for the commercial AI Agent.
// DDL 定义在 schema.go（约 50 张表，10 大模块）。
package pg

import (
	"context"
	"fmt"
	"hash/crc32"
	"log/slog"
	"os"

	"github.com/jackc/pgx/v5/pgxpool"
	// pgvector-go 注册 pgvector 类型（init()）
	_ "github.com/pgvector/pgvector-go"
)

// Init — 创建连接池 + 执行幂等 FullDDL（schema.go 定义）。
// dsn 为空时读 AGENT_PG_DSN env，再 fallback 默认值。
func Init(ctx context.Context, dsn string) (*pgxpool.Pool, error) {
	if dsn == "" {
		dsn = os.Getenv("AGENT_PG_DSN")
		if dsn == "" {
			dsn = "postgresql://localhost:5432/nsbc_agent?sslmode=disable"
		}
	}
	pool, err := pgxpool.New(ctx, dsn)
	if err != nil {
		return nil, fmt.Errorf("pgxpool.New: %w", err)
	}
	if err := pool.Ping(ctx); err != nil {
		return nil, fmt.Errorf("pg pool ping: %w", err)
	}
	if _, err := pool.Exec(ctx, FullDDL); err != nil {
		return nil, fmt.Errorf("exec DDL: %w", err)
	}
	// 话单分区：预建未来分区 + 清超期分区（失败不阻塞启动，定时任务会再试）
	if err := MaintainCallPartitions(ctx, pool); err != nil {
		slog.Warn("call partition init failed", "err", err)
	}
	// 业务类型字典：给还没有任何字典数据的租户播种一份默认大类/细分（幂等）
	if err := SeedBizTypes(ctx, pool); err != nil {
		slog.Warn("seed biz_types failed", "err", err)
	}
	slog.Info("postgres initialized", "dsn", dsn, "pool", "ok", "ddl", "applied")
	return pool, nil
}

// defaultBizTypes 默认业务类型字典（大类 → 细分），仅在租户字典为空时播种一次。
var defaultBizTypes = []struct {
	Name     string
	Code     string
	Children []string
}{
	{"教育培训", "edu", []string{"K12 辅导", "职业教育", "学前教育", "留学语培"}},
	{"金融理财", "finance", []string{"银行贷款", "信用卡", "证券开户", "保险产品"}},
	{"医疗健康", "medical", []string{"体检预约", "用药回访", "健康管理"}},
	{"电商零售", "ecommerce", []string{"订单回访", "售后关怀", "促销通知"}},
	{"汽车服务", "auto", []string{"保养提醒", "续保提醒", "试驾邀约"}},
	{"房产家居", "realestate", []string{"看房邀约", "交房通知", "装修咨询"}},
	{"政务民生", "government", []string{"满意度调查", "政策通知", "预约提醒"}},
	{"其他", "general", []string{"通用回访"}},
}

// seedBizID 生成确定性主键（同一租户重复播种会命中同一 id，配合 ON CONFLICT 幂等）
func seedBizID(tenantID string, cat, sub int) string {
	sum := crc32.ChecksumIEEE([]byte(tenantID))
	if sub < 0 {
		return fmt.Sprintf("bt_%08x_c%02d", sum, cat)
	}
	return fmt.Sprintf("bt_%08x_c%02d_s%02d", sum, cat, sub)
}

// SeedBizTypes 为「业务类型字典为空」的租户播种默认大类与细分。
// 幂等：只在租户没有任何 biz_types 记录时插入；已有数据（含用户自建）不覆盖。
func SeedBizTypes(ctx context.Context, pool *pgxpool.Pool) error {
	rows, err := pool.Query(ctx, `
		SELECT t.tenant_id FROM tenants t
		WHERE NOT EXISTS (SELECT 1 FROM biz_types b WHERE b.tenant_id = t.tenant_id)`)
	if err != nil {
		return fmt.Errorf("list tenants for biz_types seed: %w", err)
	}
	var tenants []string
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err == nil && id != "" {
			tenants = append(tenants, id)
		}
	}
	rows.Close()
	if len(tenants) == 0 {
		return nil
	}

	for _, tid := range tenants {
		for i, cat := range defaultBizTypes {
			catID := seedBizID(tid, i, -1)
			if _, err := pool.Exec(ctx, `
				INSERT INTO biz_types (biz_id, tenant_id, name, parent_id, level, code, sort_order, enabled)
				VALUES ($1, $2, $3, NULL, 1, $4, $5, TRUE)
				ON CONFLICT (biz_id) DO NOTHING`,
				catID, tid, cat.Name, cat.Code, (i+1)*10); err != nil {
				return fmt.Errorf("seed biz category %s: %w", cat.Name, err)
			}
			for j, child := range cat.Children {
				if _, err := pool.Exec(ctx, `
					INSERT INTO biz_types (biz_id, tenant_id, name, parent_id, level, code, sort_order, enabled)
					VALUES ($1, $2, $3, $4, 2, NULL, $5, TRUE)
					ON CONFLICT (biz_id) DO NOTHING`,
					seedBizID(tid, i, j), tid, child, catID, (i+1)*10+j+1); err != nil {
					return fmt.Errorf("seed biz sub-type %s: %w", child, err)
				}
			}
		}
		slog.Info("biz_types seeded", "tenant", tid, "categories", len(defaultBizTypes))
	}
	return nil
}
