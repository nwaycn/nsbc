// Package pg provides PostgreSQL connection + schema initialization
// for the commercial AI Agent. Zero external deps beyond pgx/v5.
package pg

import (
	"context"
	"fmt"
	"log/slog"
	"os"

	"github.com/jackc/pgx/v5/pgxpool"
	// pgvector-go registers its pgvector type automatically via init()
	_ "github.com/pgvector/pgvector-go"
)

// FullDDL — 幂等建表 SQL。全部 IF NOT EXISTS，跑一次就全部到位。
const FullDDL = `
CREATE EXTENSION IF NOT EXISTS vector;
CREATE EXTENSION IF NOT EXISTS pgcrypto;

-- ===== 租户 =====
CREATE TABLE IF NOT EXISTS tenants (
    tenant_id   VARCHAR(64) PRIMARY KEY,
    name        VARCHAR(128) NOT NULL,
    api_key     VARCHAR(255) NOT NULL,
    max_concurrent INTEGER DEFAULT 100,
    status      VARCHAR(16) DEFAULT 'active',
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);

-- ===== Admin 用户 =====
CREATE TABLE IF NOT EXISTS admin_users (
    user_id     BIGSERIAL PRIMARY KEY,
    username    VARCHAR(64) UNIQUE NOT NULL,
    password    VARCHAR(255) NOT NULL,
    email       VARCHAR(128),
    role        VARCHAR(16) NOT NULL,
    tenant_id   VARCHAR(64),
    status      VARCHAR(16) DEFAULT 'active',
    last_login  TIMESTAMPTZ,
    created_at  TIMESTAMPTZ DEFAULT NOW()
);

-- ===== 可撤销会话 =====
CREATE TABLE IF NOT EXISTS user_sessions (
    session_id  VARCHAR(64) PRIMARY KEY,
    user_id     BIGINT NOT NULL REFERENCES admin_users(user_id) ON DELETE CASCADE,
    tenant_id   VARCHAR(64),
    device_info JSONB DEFAULT '{}',
    access_expires_at  TIMESTAMPTZ NOT NULL,
    refresh_expires_at TIMESTAMPTZ,
    revoked_at  TIMESTAMPTZ,
    revoked_reason VARCHAR(32),
    created_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_user_sessions_user_revoked ON user_sessions(user_id, revoked_at);
CREATE INDEX IF NOT EXISTS idx_user_sessions_tenant ON user_sessions(tenant_id);

-- ===== 场景/话术 =====
CREATE TABLE IF NOT EXISTS scenarios (
    scenario_id VARCHAR(64) PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL,
    name        VARCHAR(128) NOT NULL,
    description TEXT,
    kind        VARCHAR(16) DEFAULT 'outbound',
    skills      JSONB DEFAULT '[]',
    default_line_group VARCHAR(64),
    knowledge_base_id VARCHAR(64),
    fallback_skill_id VARCHAR(64),
    safety_config JSONB DEFAULT '{}',
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_scenarios_tenant ON scenarios(tenant_id);

-- ===== 通话维度会话 =====
CREATE TABLE IF NOT EXISTS agent_sessions (
    session_id  VARCHAR(64) PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL,
    call_id     VARCHAR(64) NOT NULL,
    scenario_id VARCHAR(64) NOT NULL,
    direction   VARCHAR(8) NOT NULL,
    destination VARCHAR(32),
    line_group  VARCHAR(64),
    status      VARCHAR(16) DEFAULT 'listening',
    start_at    TIMESTAMPTZ DEFAULT NOW(),
    end_at      TIMESTAMPTZ,
    duration_ms INTEGER DEFAULT 0,
    transferred_to VARCHAR(64),
    intent_level VARCHAR(16),
    badcase     BOOLEAN DEFAULT FALSE
);
CREATE INDEX IF NOT EXISTS idx_agent_sessions_tenant ON agent_sessions(tenant_id, start_at);
CREATE INDEX IF NOT EXISTS idx_agent_sessions_call ON agent_sessions(call_id);

-- ===== 收敛事件 =====
CREATE TABLE IF NOT EXISTS boundary_events (
    event_id      BIGSERIAL PRIMARY KEY,
    session_id    VARCHAR(64) NOT NULL,
    tenant_id     VARCHAR(64) NOT NULL,
    call_id       VARCHAR(64) NOT NULL,
    boundary_type VARCHAR(32) NOT NULL,
    details       JSONB DEFAULT '{}',
    action        VARCHAR(16),
    action_dest   VARCHAR(64),
    original_text TEXT,
    safe_text     TEXT,
    created_at    TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_boundary_events_tenant ON boundary_events(tenant_id, created_at);

-- ===== 知识库 + RAG =====
CREATE TABLE IF NOT EXISTS knowledge_bases (
    kb_id       VARCHAR(64) PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL,
    name        VARCHAR(128) NOT NULL,
    description TEXT,
    created_at  TIMESTAMPTZ DEFAULT NOW()
);

CREATE TABLE IF NOT EXISTS knowledge_chunks (
    chunk_id    BIGSERIAL PRIMARY KEY,
    kb_id       VARCHAR(64) NOT NULL REFERENCES knowledge_bases(kb_id) ON DELETE CASCADE,
    content     TEXT NOT NULL,
    metadata    JSONB DEFAULT '{}',
    embedding   vector(1024),
    created_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_knowledge_chunks_kb ON knowledge_chunks(kb_id);

-- ===== 外呼任务 =====
CREATE TABLE IF NOT EXISTS campaigns (
    campaign_id VARCHAR(64) PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL,
    name        VARCHAR(128) NOT NULL,
    scenario_id VARCHAR(64) NOT NULL,
    line_group  VARCHAR(64) NOT NULL,
    concurrent_limit INTEGER DEFAULT 50,
    caller_id   VARCHAR(32),
    status      VARCHAR(16) DEFAULT 'draft',
    total_count INTEGER DEFAULT 0,
    dialed_count INTEGER DEFAULT 0,
    connected_count INTEGER DEFAULT 0,
    intent_a INTEGER DEFAULT 0,
    intent_b INTEGER DEFAULT 0,
    intent_c INTEGER DEFAULT 0,
    intent_d INTEGER DEFAULT 0,
    intent_e INTEGER DEFAULT 0,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_campaigns_tenant ON campaigns(tenant_id);

-- ===== 外呼号码池 =====
CREATE TABLE IF NOT EXISTS number_records (
    record_id   BIGSERIAL PRIMARY KEY,
    campaign_id VARCHAR(64) NOT NULL REFERENCES campaigns(campaign_id) ON DELETE CASCADE,
    phone       VARCHAR(32) NOT NULL,
    name        VARCHAR(128),
    status      VARCHAR(16) DEFAULT 'pending',
    attempt     INTEGER DEFAULT 0,
    last_dial_at TIMESTAMPTZ,
    last_result VARCHAR(64),
    created_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_number_records_campaign ON number_records(campaign_id);
CREATE INDEX IF NOT EXISTS idx_number_records_phone ON number_records(phone);

-- ===== DNC（Do Not Call）=====
CREATE TABLE IF NOT EXISTS dnc_records (
    phone       VARCHAR(32) PRIMARY KEY,
    tenant_id   VARCHAR(64),
    reason      VARCHAR(64),
    created_at  TIMESTAMPTZ DEFAULT NOW()
);
`

// Init — 创建连接池 + 跑幂等 DDL。dsn 为空时读 env AGENT_PG_DSN。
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
	slog.Info("postgres initialized", "dsn", dsn, "pool", "ok", "ddl", "applied")
	return pool, nil
}
