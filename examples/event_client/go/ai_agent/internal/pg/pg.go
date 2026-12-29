// Package pg provides PostgreSQL connection + schema initialization
// for the commercial AI Agent.
// DDL 定义在 schema.go（约 50 张表，10 大模块）。
package pg

import (
	"context"
	"fmt"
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

