// Package pg schema — 全量 DDL，约 50 张表分 10 大模块。
// 全部 IF NOT EXISTS + DO $$ trigger，幂等可重复跑。
// 设计原则:
//   - 所有 updated_at 列靠通用 trigger touch_updated_at() 自动维护
//   - JSONB 列一律 DEFAULT '{}'
//   - 外键带 ON DELETE 策略（CASCADE for 子表, SET NULL for 可选引用）
//   - 高频查询路径有 index
//   - PG Debian 版不支持 CREATE TRIGGER IF NOT EXISTS，用 DO $$ IF NOT EXISTS(pg_trigger) 绕过
package pg

// FullDDL — 一次性跑完就能把所有表建好。已存在的表/列/索引会被跳过（IF NOT EXISTS）。
const FullDDL = `
CREATE EXTENSION IF NOT EXISTS vector;
-- pg_trgm：号码/通话ID/对话内容 ILIKE '%kw%' 模糊检索走 GIN 索引（否则全表扫描）。
-- 少数环境没装 contrib，装不上就降级为普通扫描，不能阻塞启动。
DO $$
BEGIN
    BEGIN
        CREATE EXTENSION IF NOT EXISTS pg_trgm;
    EXCEPTION WHEN OTHERS THEN
        RAISE NOTICE 'pg_trgm unavailable, fallback to seq scan: %', SQLERRM;
    END;
END $$;

-- =====================================================================
-- 0. 通用触发器函数（所有含 updated_at 的表复用）
-- =====================================================================
CREATE OR REPLACE FUNCTION touch_updated_at()
RETURNS TRIGGER AS $$
BEGIN
    NEW.updated_at = NOW();
    RETURN NEW;
END;
$$ LANGUAGE plpgsql;

-- =====================================================================
-- ALTER TABLE UPGRADE（幂等：新库跳过，老库补列）
-- 每个表先 IF EXISTS 判断再 ALTER，确保在 CREATE TABLE 之前也安全
-- =====================================================================
DO $$
BEGIN
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_schema='public' AND table_name='tenants') THEN
        ALTER TABLE tenants ADD COLUMN IF NOT EXISTS display_name VARCHAR(255);
        ALTER TABLE tenants ADD COLUMN IF NOT EXISTS industry VARCHAR(64);
        ALTER TABLE tenants ADD COLUMN IF NOT EXISTS seat_limit INTEGER DEFAULT 20;
        ALTER TABLE tenants ADD COLUMN IF NOT EXISTS time_zone VARCHAR(32) DEFAULT 'Asia/Shanghai';
        ALTER TABLE tenants ADD COLUMN IF NOT EXISTS locale VARCHAR(16) DEFAULT 'zh-CN';
        ALTER TABLE tenants ADD COLUMN IF NOT EXISTS plan VARCHAR(16) DEFAULT 'free';
        ALTER TABLE tenants ADD COLUMN IF NOT EXISTS trial_ends_at TIMESTAMPTZ;
        ALTER TABLE tenants ADD COLUMN IF NOT EXISTS signed_up_at TIMESTAMPTZ;
        ALTER TABLE tenants ADD COLUMN IF NOT EXISTS enabled BOOLEAN DEFAULT TRUE;
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='admin_users') THEN
        ALTER TABLE admin_users ADD COLUMN IF NOT EXISTS phone VARCHAR(32);
        ALTER TABLE admin_users ADD COLUMN IF NOT EXISTS display_name VARCHAR(128);
        ALTER TABLE admin_users ADD COLUMN IF NOT EXISTS avatar_url VARCHAR(512);
        ALTER TABLE admin_users ADD COLUMN IF NOT EXISTS department VARCHAR(64);
        ALTER TABLE admin_users ADD COLUMN IF NOT EXISTS must_change_pw BOOLEAN DEFAULT FALSE;
        ALTER TABLE admin_users ADD COLUMN IF NOT EXISTS last_login_ip VARCHAR(64);
        ALTER TABLE admin_users ADD COLUMN IF NOT EXISTS login_attempts INTEGER DEFAULT 0;
        ALTER TABLE admin_users ADD COLUMN IF NOT EXISTS locked_until TIMESTAMPTZ;
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='user_sessions') THEN
        ALTER TABLE user_sessions ADD COLUMN IF NOT EXISTS access_token_hash VARCHAR(255);
        ALTER TABLE user_sessions ADD COLUMN IF NOT EXISTS updated_at TIMESTAMPTZ DEFAULT NOW();
        ALTER TABLE user_sessions ADD COLUMN IF NOT EXISTS ip VARCHAR(64);
        ALTER TABLE user_sessions ADD COLUMN IF NOT EXISTS user_agent VARCHAR(512);
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='scenarios') THEN
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS display_name VARCHAR(128);
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS kind VARCHAR(16) DEFAULT 'outbound';
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS mode VARCHAR(16) DEFAULT 'manual';
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS version INTEGER DEFAULT 1;
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS greeting TEXT;
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS default_skill_id VARCHAR(64);
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS silence_timeout_sec INTEGER DEFAULT 8;
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS max_turns INTEGER DEFAULT 30;
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS end_skill_id VARCHAR(64);
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS enabled BOOLEAN DEFAULT TRUE;
        ALTER TABLE scenarios ADD COLUMN IF NOT EXISTS created_by_user_id BIGINT;
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='biz_types') THEN
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS path VARCHAR(255);              -- 父级编码路径 edu.k12
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS direction VARCHAR(16) DEFAULT 'outbound'; -- outbound|inbound|both
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS purpose VARCHAR(32);            -- marketing|notify|callback|invite|collection|survey|service
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS is_marketing BOOLEAN DEFAULT FALSE;
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS need_consent BOOLEAN DEFAULT TRUE;  -- 是否需授权（营销/敏感）
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS compliance_level VARCHAR(16) DEFAULT 'low'; -- low|medium|high
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS tags JSONB DEFAULT '[]';         -- 合规/敏感标签
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS channels JSONB DEFAULT '["voice"]'; -- voice|sms|wechat|human
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS call_window VARCHAR(32);         -- 默认外呼时段 09:00-20:00
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS max_calls_per_day INTEGER DEFAULT 3;
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS redial_interval_min INTEGER DEFAULT 240;
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS optout_policy VARCHAR(16) DEFAULT 'global'; -- global|category|none
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS default_transfer VARCHAR(64);    -- 默认转人工目标
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS fallback_strategy VARCHAR(16) DEFAULT 'transfer'; -- transfer|hangup|callback
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS scope VARCHAR(16) DEFAULT 'tenant'; -- system(系统预置)|tenant(租户自建)
        ALTER TABLE biz_types ADD COLUMN IF NOT EXISTS created_by VARCHAR(64);
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='agent_sessions') THEN
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS origin_number VARCHAR(32);
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS trunk_id VARCHAR(64);
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS hold_ms INTEGER DEFAULT 0;
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS silence_ms INTEGER DEFAULT 0;
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS interrupt_count INTEGER DEFAULT 0;
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS transfer_reason VARCHAR(64);
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS final_intent VARCHAR(64);
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS termination_reason VARCHAR(64);
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS asr_provider VARCHAR(32);
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS llm_provider VARCHAR(32);
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS contact_id BIGINT;
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS campaign_id VARCHAR(64);
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS updated_at TIMESTAMPTZ DEFAULT NOW();
        -- 录音：rec_path 由 nsbcd CDR END 事件回填（相对 recording 根的路径）
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS recording_path VARCHAR(512);
        ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS recording_ms BIGINT DEFAULT 0;
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='call_logs') THEN
        -- 逐轮对话：同一轮 user/bot 共用一个 turn_id（UUID），推荐按 seq 排序展示
        ALTER TABLE call_logs ADD COLUMN IF NOT EXISTS turn_id VARCHAR(36);
        ALTER TABLE call_logs ADD COLUMN IF NOT EXISTS speaker VARCHAR(8);
        ALTER TABLE call_logs ADD COLUMN IF NOT EXISTS started_ms INTEGER;
        ALTER TABLE call_logs ADD COLUMN IF NOT EXISTS ended_ms INTEGER;
        -- P1：本轮 bot 回复是否命中 RAG（FAQ/切片），用于事后统计知识库命中率
        ALTER TABLE call_logs ADD COLUMN IF NOT EXISTS rag_used BOOLEAN NOT NULL DEFAULT FALSE;
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='campaigns') THEN
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS display_name VARCHAR(128);
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS concurrent_limit INTEGER DEFAULT 50;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS priority INTEGER DEFAULT 100;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS success_count INTEGER DEFAULT 0;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS failure_count INTEGER DEFAULT 0;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS answer_rate NUMERIC(5,2) DEFAULT 0;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS caller_id_pool TEXT[] DEFAULT '{}';
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS time_window_start VARCHAR(8);
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS time_window_end VARCHAR(8);
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS time_windows JSONB DEFAULT '[]'::jsonb;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS daily_call_limit INTEGER;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS dnc_on_refuse BOOLEAN DEFAULT TRUE;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS voicemail_strategy VARCHAR(32);
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS scheduled_at TIMESTAMPTZ;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS started_at TIMESTAMPTZ;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS finished_at TIMESTAMPTZ;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS created_by_user_id BIGINT;
        -- M6：任务向导 —— 话术模板引用 / 号码组来源 / DNC 开关 / 重试策略
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS flow_template_id BIGINT;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS number_group_id VARCHAR(64);
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS dnc_enabled BOOLEAN DEFAULT TRUE;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS retry_max_attempts INTEGER DEFAULT 3;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS retry_intervals_min VARCHAR(64) DEFAULT '5,30,120';
        -- 频次控制：同一号码 N 天内被别的任务拨过就跳过（0 = 不限）
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS dedup_days INTEGER DEFAULT 0;
        -- 整体起止日期：NULL = 不限（老任务行为不变）
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS start_date DATE;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS end_date DATE;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS paused_at TIMESTAMPTZ;
        ALTER TABLE campaigns ADD COLUMN IF NOT EXISTS stop_reason VARCHAR(32) DEFAULT '';
        ALTER TABLE campaigns ALTER COLUMN scenario_id DROP NOT NULL;
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='number_records') THEN
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS company VARCHAR(128);
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS title VARCHAR(64);
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS email VARCHAR(128);
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS ext_json JSONB DEFAULT '{}';
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS max_attempts INTEGER DEFAULT 3;
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS next_dial_at TIMESTAMPTZ;
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS last_result VARCHAR(64);
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS duration_ms INTEGER DEFAULT 0;
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS intent_label VARCHAR(64);
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS call_back_needed BOOLEAN DEFAULT FALSE;
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS call_id VARCHAR(64);
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS customer_tag VARCHAR(32);
        ALTER TABLE number_records ADD COLUMN IF NOT EXISTS updated_at TIMESTAMPTZ DEFAULT NOW();
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='knowledge_bases') THEN
        ALTER TABLE knowledge_bases ADD COLUMN IF NOT EXISTS category VARCHAR(64);
        ALTER TABLE knowledge_bases ADD COLUMN IF NOT EXISTS embedding_model VARCHAR(32) DEFAULT 'nway-embedding-v1';
        ALTER TABLE knowledge_bases ADD COLUMN IF NOT EXISTS chunk_size INTEGER DEFAULT 512;
        ALTER TABLE knowledge_bases ADD COLUMN IF NOT EXISTS chunk_overlap INTEGER DEFAULT 64;
        ALTER TABLE knowledge_bases ADD COLUMN IF NOT EXISTS doc_count INTEGER DEFAULT 0;
        ALTER TABLE knowledge_bases ADD COLUMN IF NOT EXISTS index_status VARCHAR(16) DEFAULT 'ready';
        ALTER TABLE knowledge_bases ADD COLUMN IF NOT EXISTS last_indexed_at TIMESTAMPTZ;
        ALTER TABLE knowledge_bases ADD COLUMN IF NOT EXISTS enabled BOOLEAN DEFAULT TRUE;
        -- 知识库随话术（scenario 级归属）
        ALTER TABLE knowledge_bases ADD COLUMN IF NOT EXISTS scenario_id VARCHAR(64);
        CREATE INDEX IF NOT EXISTS idx_knowledge_bases_scenario ON knowledge_bases(scenario_id);
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='knowledge_chunks') THEN
        ALTER TABLE knowledge_chunks ADD COLUMN IF NOT EXISTS doc_id BIGINT;
        ALTER TABLE knowledge_chunks ADD COLUMN IF NOT EXISTS chunk_seq INTEGER;
        ALTER TABLE knowledge_chunks ADD COLUMN IF NOT EXISTS updated_at TIMESTAMPTZ DEFAULT NOW();
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='boundary_events') THEN
        ALTER TABLE boundary_events ADD COLUMN IF NOT EXISTS severity VARCHAR(8) DEFAULT 'medium';
        ALTER TABLE boundary_events ADD COLUMN IF NOT EXISTS rule_id VARCHAR(64);
        ALTER TABLE boundary_events ADD COLUMN IF NOT EXISTS updated_at TIMESTAMPTZ DEFAULT NOW();
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='badcases') THEN
        ALTER TABLE badcases ADD COLUMN IF NOT EXISTS agent_reply TEXT;
        ALTER TABLE badcases ADD COLUMN IF NOT EXISTS customer_text TEXT;
        ALTER TABLE badcases ADD COLUMN IF NOT EXISTS fix_applied BOOLEAN DEFAULT FALSE;
        ALTER TABLE badcases ADD COLUMN IF NOT EXISTS assignee_id BIGINT;
        ALTER TABLE badcases ADD COLUMN IF NOT EXISTS closed_at TIMESTAMPTZ;
        ALTER TABLE badcases ADD COLUMN IF NOT EXISTS updated_at TIMESTAMPTZ DEFAULT NOW();
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='dnc_records') THEN
        ALTER TABLE dnc_records ADD COLUMN IF NOT EXISTS source VARCHAR(32) DEFAULT 'manual';
        ALTER TABLE dnc_records ADD COLUMN IF NOT EXISTS added_by BIGINT;
        ALTER TABLE dnc_records ADD COLUMN IF NOT EXISTS expires_at TIMESTAMPTZ;
    END IF;
    IF EXISTS (SELECT 1 FROM information_schema.tables WHERE table_name='hourly_stats') THEN
        ALTER TABLE hourly_stats ADD COLUMN IF NOT EXISTS sessions_connected INTEGER DEFAULT 0;
        ALTER TABLE hourly_stats ADD COLUMN IF NOT EXISTS connect_rate NUMERIC(5,2) DEFAULT 0;
        ALTER TABLE hourly_stats ADD COLUMN IF NOT EXISTS llm_tokens_total INTEGER DEFAULT 0;
        ALTER TABLE hourly_stats ADD COLUMN IF NOT EXISTS asr_seconds_total INTEGER DEFAULT 0;
        ALTER TABLE hourly_stats ADD COLUMN IF NOT EXISTS tts_seconds_total INTEGER DEFAULT 0;
        ALTER TABLE hourly_stats ADD COLUMN IF NOT EXISTS cost_total NUMERIC(10,4) DEFAULT 0;
        ALTER TABLE hourly_stats ADD COLUMN IF NOT EXISTS updated_at TIMESTAMPTZ DEFAULT NOW();
    END IF;
END $$;

-- =====================================================================
-- MODULE 1: 租户 & 用户 & API Key（6 表）
-- =====================================================================

-- 1.1 租户
CREATE TABLE IF NOT EXISTS tenants (
    tenant_id       VARCHAR(64)  PRIMARY KEY,
    name            VARCHAR(128) NOT NULL,
    display_name    VARCHAR(255),
    industry        VARCHAR(64),
    api_key         VARCHAR(255) NOT NULL,
    max_concurrent  INTEGER DEFAULT 100,
    seat_limit      INTEGER DEFAULT 20,
    time_zone       VARCHAR(32) DEFAULT 'Asia/Shanghai',
    locale          VARCHAR(16) DEFAULT 'zh-CN',
    enabled         BOOLEAN DEFAULT TRUE,
    status          VARCHAR(16)  DEFAULT 'active',          -- active | suspended | trial | expired
    plan            VARCHAR(16)  DEFAULT 'free',            -- free | basic | pro | enterprise
    trial_ends_at   TIMESTAMPTZ,
    signed_up_at    TIMESTAMPTZ,
    created_at      TIMESTAMPTZ  DEFAULT NOW(),
    updated_at      TIMESTAMPTZ  DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_tenants_status ON tenants(status);
CREATE INDEX IF NOT EXISTS idx_tenants_plan   ON tenants(plan);

-- 1.2 Admin 用户（RBAC）
CREATE TABLE IF NOT EXISTS admin_users (
    user_id       BIGSERIAL PRIMARY KEY,
    username      VARCHAR(64) UNIQUE NOT NULL,
    password      VARCHAR(255) NOT NULL,                      -- bcrypt
    email         VARCHAR(128) UNIQUE,
    phone         VARCHAR(32),
    display_name  VARCHAR(128),
    avatar_url    VARCHAR(512),
    role          VARCHAR(16) NOT NULL DEFAULT 'admin',       -- super_admin | admin | operator | agent | viewer
    tenant_id     VARCHAR(64),
    department    VARCHAR(64),
    status        VARCHAR(16) DEFAULT 'active',               -- active | disabled | invited
    must_change_pw BOOLEAN DEFAULT FALSE,
    last_login    TIMESTAMPTZ,
    last_login_ip VARCHAR(64),
    login_attempts INTEGER DEFAULT 0,
    locked_until  TIMESTAMPTZ,
    created_at    TIMESTAMPTZ DEFAULT NOW(),
    updated_at    TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_admin_users_tenant ON admin_users(tenant_id);
CREATE INDEX IF NOT EXISTS idx_admin_users_role   ON admin_users(role);

-- 1.3 RBAC 角色定义（租户可自定义角色）
CREATE TABLE IF NOT EXISTS roles (
    role_id     BIGSERIAL PRIMARY KEY,
    tenant_id   VARCHAR(64),                                   -- NULL=平台级共享
    code        VARCHAR(64) NOT NULL,                          -- super_admin/admin/operator/agent/viewer
    name        VARCHAR(128) NOT NULL,
    description VARCHAR(255),
    permissions TEXT[] DEFAULT '{}',                            -- ['scenario.read','scenario.write','campaign.run',...]
    builtin     BOOLEAN DEFAULT FALSE,                         -- 平台内置不可删
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (tenant_id, code)
);

-- 1.4 可撤销会话
CREATE TABLE IF NOT EXISTS user_sessions (
    session_id          VARCHAR(64) PRIMARY KEY,
    user_id             BIGINT NOT NULL REFERENCES admin_users(user_id) ON DELETE CASCADE,
    tenant_id           VARCHAR(64),
    device_info         JSONB DEFAULT '{}',
    access_token_hash   VARCHAR(255),
    access_expires_at   TIMESTAMPTZ NOT NULL,
    refresh_expires_at  TIMESTAMPTZ,
    revoked_at          TIMESTAMPTZ,
    revoked_reason      VARCHAR(32),
    ip                  VARCHAR(64),
    user_agent          VARCHAR(512),
    created_at          TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_user_sessions_user_revoked ON user_sessions(user_id, revoked_at);
CREATE INDEX IF NOT EXISTS idx_user_sessions_tenant ON user_sessions(tenant_id);

-- 1.5 API Key 管理（租户侧开放 API）
CREATE TABLE IF NOT EXISTS api_keys (
    key_id         BIGSERIAL PRIMARY KEY,
    tenant_id      VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    user_id        BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    name           VARCHAR(128),
    key_hash       VARCHAR(255) NOT NULL,                      -- 只存 hash
    last_8_chars   VARCHAR(8) NOT NULL,                       -- 方便识别
    scopes         TEXT[] DEFAULT '{}',                        -- ['campaign:read','campaign:write',...]
    enabled        BOOLEAN DEFAULT TRUE,
    rate_limit     INTEGER DEFAULT 1000,                      -- per minute
    expires_at     TIMESTAMPTZ,
    last_used_at   TIMESTAMPTZ,
    created_at     TIMESTAMPTZ DEFAULT NOW(),
    updated_at     TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_api_keys_tenant ON api_keys(tenant_id);
CREATE INDEX IF NOT EXISTS idx_api_keys_hash   ON api_keys(key_hash);

-- =====================================================================
-- MODULE 2: 话术/技能/Prompt/知识库（10 表）
-- =====================================================================

-- 2.1 技能（可跨租户共享）
CREATE TABLE IF NOT EXISTS skills (
    skill_id             VARCHAR(64) PRIMARY KEY,
    tenant_id            VARCHAR(64),                          -- NULL=平台级
    name                 VARCHAR(128) NOT NULL,
    display_name         VARCHAR(128),
    version              INTEGER DEFAULT 1,
    description          TEXT,
    category             VARCHAR(32),                          -- sales | support | complaint | transfer
    system_prompt        TEXT NOT NULL,
    trigger_words        TEXT[] DEFAULT '{}',
    trigger_pattern      TEXT,                                 -- 正则，可选
    overflow_check_llm   BOOLEAN DEFAULT FALSE,
    transfer_to          VARCHAR(64),
    transfer_to_skill_id VARCHAR(64),
    confidence_threshold NUMERIC(4,2) DEFAULT 0.50,
    priority             INTEGER DEFAULT 100,
    max_duration_sec     INTEGER DEFAULT 120,
    enabled              BOOLEAN DEFAULT TRUE,
    created_by_user_id   BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    created_at           TIMESTAMPTZ DEFAULT NOW(),
    updated_at           TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_skills_tenant ON skills(tenant_id);
CREATE INDEX IF NOT EXISTS idx_skills_category ON skills(category);

-- 2.2 技能历史版本
CREATE TABLE IF NOT EXISTS skill_versions (
    version_id   BIGSERIAL PRIMARY KEY,
    skill_id     VARCHAR(64) NOT NULL REFERENCES skills(skill_id) ON DELETE CASCADE,
    version_no   INTEGER NOT NULL,
    snapshot     JSONB NOT NULL,                               -- 当时完整快照
    change_log   TEXT,
    created_by   BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    created_at   TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (skill_id, version_no)
);

-- 2.3 话术模板（原 scenarios，业务上叫「话术模板」）
CREATE TABLE IF NOT EXISTS scenarios (
    scenario_id         VARCHAR(64) PRIMARY KEY,
    tenant_id           VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    name                VARCHAR(128) NOT NULL,
    display_name        VARCHAR(128),
    description         TEXT,
    kind                VARCHAR(16) DEFAULT 'outbound',        -- inbound | outbound
    mode                VARCHAR(16) DEFAULT 'manual',          -- manual | schedule | trigger
    version             INTEGER DEFAULT 1,
    greeting            TEXT,                                  -- 开场白
    skills              JSONB DEFAULT '[]',                    -- 按顺序排列（兼容旧字段，新流程用 flow_nodes）
    default_skill_id    VARCHAR(64),
    fallback_skill_id   VARCHAR(64),
    default_line_group  VARCHAR(64),
    knowledge_base_id   VARCHAR(64),
    safety_config       JSONB DEFAULT '{}',
    silence_timeout_sec INTEGER DEFAULT 8,
    max_turns           INTEGER DEFAULT 30,
    end_skill_id        VARCHAR(64),
    -- 业务分类（同一类场景不同客户/年级话术不同）
    biz_category        VARCHAR(64),                           -- 教育 | 金融 | 医疗 ...
    biz_grade           VARCHAR(64),                           -- 小学二年级 | 初中三年级 ...
    -- 关联流程图（FlowEditor 生成的拖拉拽画布）
    flow_template_id    BIGINT REFERENCES flow_templates(template_id) ON DELETE SET NULL,
    enabled             BOOLEAN DEFAULT TRUE,
    created_by_user_id  BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    created_at          TIMESTAMPTZ DEFAULT NOW(),
    updated_at          TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_scenarios_tenant ON scenarios(tenant_id);
CREATE INDEX IF NOT EXISTS idx_scenarios_kind   ON scenarios(kind);
CREATE INDEX IF NOT EXISTS idx_scenarios_biz     ON scenarios(biz_category, biz_grade);

-- 2.3.1 业务类型字典（两级：业务大类 → 业务细分）
-- 场景表单里的「业务大类 / 业务细分」不再自由填写，下拉取值来自本表；
-- 场景仍按名称引用（scenarios.biz_category / biz_grade 存名称），改字典名不影响历史数据。
CREATE TABLE IF NOT EXISTS biz_types (
    biz_id      VARCHAR(64) PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    name        VARCHAR(64) NOT NULL,                          -- 大类 / 细分名称
    parent_id   VARCHAR(64) REFERENCES biz_types(biz_id) ON DELETE CASCADE,
    level       INTEGER DEFAULT 1,                             -- 1 = 业务大类，2 = 业务细分
    code        VARCHAR(64),                                   -- 对外编码：大类 edu，细分 edu.k12
    path        VARCHAR(255),                                  -- 父级路径：edu / edu.k12（接口/权限判断用）
    direction   VARCHAR(16) DEFAULT 'outbound',                -- outbound | inbound | both
    purpose     VARCHAR(32),                                   -- marketing|notify|callback|invite|collection|survey|service
    is_marketing BOOLEAN DEFAULT FALSE,                        -- 是否营销（影响频次/时段/退订）
    need_consent BOOLEAN DEFAULT TRUE,                         -- 是否需要客户授权
    compliance_level VARCHAR(16) DEFAULT 'low',                -- low | medium | high
    tags        JSONB DEFAULT '[]',                            -- 合规/敏感标签：催收/医疗/政务/反欺诈...
    channels    JSONB DEFAULT '["voice"]',                     -- voice | sms | wechat | human
    call_window VARCHAR(32),                                   -- 默认外呼时段 09:00-20:00
    max_calls_per_day INTEGER DEFAULT 3,                       -- 默认频次（每天最多呼叫次数）
    redial_interval_min INTEGER DEFAULT 240,                   -- 默认重呼间隔（分钟）
    optout_policy VARCHAR(16) DEFAULT 'global',                -- 退订/拒呼策略 global|category|none
    default_transfer VARCHAR(64),                              -- 默认转人工目标（座席组/分机）
    fallback_strategy VARCHAR(16) DEFAULT 'transfer',          -- 兜底策略 transfer|hangup|callback
    scope       VARCHAR(16) DEFAULT 'tenant',                  -- system(系统预置) | tenant(租户自建)
    sort_order  INTEGER DEFAULT 100,
    enabled     BOOLEAN DEFAULT TRUE,
    remark      TEXT,
    created_by  VARCHAR(64),
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_biz_types_tenant ON biz_types(tenant_id, level, sort_order);
CREATE INDEX IF NOT EXISTS idx_biz_types_path   ON biz_types(tenant_id, path);
-- 同一上级下名称唯一（大类 parent_id 为空，用 '' 占位避免 NULL 让唯一约束失效）
CREATE UNIQUE INDEX IF NOT EXISTS uq_biz_types_name ON biz_types(tenant_id, COALESCE(parent_id, ''), name);
-- 编码唯一：细分编码是场景引用/统计的稳定锚点，老库存量重复编码不能阻塞启动，失败只告警
DO $$
BEGIN
    BEGIN
        CREATE UNIQUE INDEX IF NOT EXISTS uq_biz_types_code ON biz_types(tenant_id, code) WHERE code IS NOT NULL;
    EXCEPTION WHEN OTHERS THEN
        RAISE NOTICE 'biz_types code index skipped (duplicate codes exist?): %', SQLERRM;
    END;
END $$;

-- 系统种子版本表：保证「补种子数据」只跑一次，不会把用户删掉的内置类型反复加回来
CREATE TABLE IF NOT EXISTS seed_state (
    seed_key    VARCHAR(64) PRIMARY KEY,
    version     INTEGER NOT NULL DEFAULT 0,
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);

-- 注意：flow_nodes 表在第 10b 节（话术编排）定义，不要重复定义

-- 2.4 话术历史版本
CREATE TABLE IF NOT EXISTS scenario_versions (
    version_id   BIGSERIAL PRIMARY KEY,
    scenario_id  VARCHAR(64) NOT NULL REFERENCES scenarios(scenario_id) ON DELETE CASCADE,
    version_no   INTEGER NOT NULL,
    snapshot     JSONB NOT NULL,
    change_log   TEXT,
    created_by   BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    created_at   TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (scenario_id, version_no)
);

-- 2.5 话术短语库（触发词、问候语、结束语等可复用片段）
CREATE TABLE IF NOT EXISTS phrase_libraries (
    phrase_id   BIGSERIAL PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    scenario_id VARCHAR(64) REFERENCES scenarios(scenario_id) ON DELETE SET NULL,
    category    VARCHAR(32) NOT NULL,                          -- trigger_word | greeting | farewell | confirm | question
    phrase      TEXT NOT NULL,
    weight      INTEGER DEFAULT 1,
    enabled     BOOLEAN DEFAULT TRUE,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_phrase_libraries_tenant ON phrase_libraries(tenant_id);

-- 2.6 知识库（RAG）—— 归属到具体话术（scenario），一个话术挂一个知识库
CREATE TABLE IF NOT EXISTS knowledge_bases (
    kb_id           VARCHAR(64) PRIMARY KEY,
    tenant_id       VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    scenario_id     VARCHAR(64) REFERENCES scenarios(scenario_id) ON DELETE CASCADE,  -- 知识库随话术
    name            VARCHAR(128) NOT NULL,
    description     TEXT,
    category        VARCHAR(64),
    embedding_model VARCHAR(32) DEFAULT 'nway-embedding-v1',
    chunk_size      INTEGER DEFAULT 512,
    chunk_overlap   INTEGER DEFAULT 64,
    chunk_count     INTEGER DEFAULT 0,
    doc_count       INTEGER DEFAULT 0,
    index_status    VARCHAR(16) DEFAULT 'ready',               -- ready | building | failed
    last_indexed_at TIMESTAMPTZ,
    enabled         BOOLEAN DEFAULT TRUE,
    created_at      TIMESTAMPTZ DEFAULT NOW(),
    updated_at      TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_knowledge_bases_tenant ON knowledge_bases(tenant_id);
CREATE INDEX IF NOT EXISTS idx_knowledge_bases_scenario ON knowledge_bases(scenario_id);

-- 2.7 知识文档（原始来源）
CREATE TABLE IF NOT EXISTS knowledge_documents (
    doc_id      BIGSERIAL PRIMARY KEY,
    kb_id       VARCHAR(64) NOT NULL REFERENCES knowledge_bases(kb_id) ON DELETE CASCADE,
    title       VARCHAR(255) NOT NULL,
    source_type VARCHAR(16) DEFAULT 'upload',                  -- upload | url | api | manual
    source_url  TEXT,
    mime_type   VARCHAR(64),
    file_size   INTEGER,
    content_hash VARCHAR(64),
    content     TEXT,                                          -- 纯文本（可选）
    metadata    JSONB DEFAULT '{}',
    chunk_count INTEGER DEFAULT 0,
    index_status VARCHAR(16) DEFAULT 'pending',                -- pending | chunking | embedding | ready | failed
    indexed_at  TIMESTAMPTZ,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_knowledge_documents_kb ON knowledge_documents(kb_id);

-- 2.8 知识块（向量化）
--    维度需与 pg.EmbeddingDim 一致（当前 ollama qwen2.5-coder:7b = 3584）。
CREATE TABLE IF NOT EXISTS knowledge_chunks (
    chunk_id   BIGSERIAL PRIMARY KEY,
    kb_id      VARCHAR(64) NOT NULL REFERENCES knowledge_bases(kb_id) ON DELETE CASCADE,
    doc_id     BIGINT REFERENCES knowledge_documents(doc_id) ON DELETE SET NULL,
    chunk_seq  INTEGER,
    content    TEXT NOT NULL,
    metadata   JSONB DEFAULT '{}',
    embedding  vector(3584),
    created_at TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_knowledge_chunks_kb ON knowledge_chunks(kb_id);

-- 2.8.1 旧库维度迁移：老版本建的是 vector(1024)，与当前向量模型不兼容。
--       仅在「没有已写入的向量」时自动改列维度；若有数据则保留并提示重索引。
DO $$
BEGIN
    IF EXISTS (
        SELECT 1 FROM pg_attribute a
         WHERE a.attrelid = 'knowledge_chunks'::regclass
           AND a.attname = 'embedding'
           AND format_type(a.atttypid, a.atttypmod) = 'vector(1024)'
    ) THEN
        IF EXISTS (SELECT 1 FROM knowledge_chunks WHERE embedding IS NOT NULL) THEN
            RAISE NOTICE 'knowledge_chunks.embedding 仍为 vector(1024) 且已有向量数据，跳过迁移（请清空后重建索引）';
        ELSE
            ALTER TABLE knowledge_chunks ALTER COLUMN embedding TYPE vector(3584);
            RAISE NOTICE 'knowledge_chunks.embedding 已迁移为 vector(3584)';
        END IF;
    END IF;
END $$;

-- 2.9 FAQ 问答对（直接可检索 + 可作为 LLM few-shot 示例）
CREATE TABLE IF NOT EXISTS knowledge_questions (
    kq_id       BIGSERIAL PRIMARY KEY,
    kb_id       VARCHAR(64) NOT NULL REFERENCES knowledge_bases(kb_id) ON DELETE CASCADE,
    question    TEXT NOT NULL,
    answer      TEXT NOT NULL,
    keywords    TEXT[] DEFAULT '{}',
    hits        INTEGER DEFAULT 0,
    good_answer INTEGER DEFAULT 0,
    bad_answer  INTEGER DEFAULT 0,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_knowledge_questions_kb ON knowledge_questions(kb_id);

-- =====================================================================
-- MODULE 3: 线路/SIP/号码（6 表）
-- =====================================================================

-- 3.1 SIP Trunk
CREATE TABLE IF NOT EXISTS trunks (
    trunk_id       VARCHAR(64) PRIMARY KEY,
    tenant_id      VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    name           VARCHAR(128) NOT NULL,
    provider       VARCHAR(64),                                 -- nway | aliyun | tencent | aws
    ip             VARCHAR(64),
    port           INTEGER DEFAULT 5060,
    transport      VARCHAR(8) DEFAULT 'udp',                    -- udp | tcp | tls
    username       VARCHAR(64),
    auth_password  VARCHAR(255),                                -- 加密存储
    caller_id_pool TEXT[] DEFAULT '{}',
    max_concurrent INTEGER DEFAULT 50,
    registered     BOOLEAN DEFAULT FALSE,
    last_register  TIMESTAMPTZ,
    enabled        BOOLEAN DEFAULT TRUE,
    created_at     TIMESTAMPTZ DEFAULT NOW(),
    updated_at     TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_trunks_tenant ON trunks(tenant_id);

-- 3.2 Trunk 实时统计
CREATE TABLE IF NOT EXISTS trunk_stats (
    trunk_id           VARCHAR(64) NOT NULL REFERENCES trunks(trunk_id) ON DELETE CASCADE,
    stat_time          TIMESTAMPTZ NOT NULL,
    concurrent_calls   INTEGER DEFAULT 0,
    calls_inbound      INTEGER DEFAULT 0,
    calls_outbound     INTEGER DEFAULT 0,
    duration_seconds   INTEGER DEFAULT 0,
    asr_seconds        INTEGER DEFAULT 0,
    tts_seconds        INTEGER DEFAULT 0,
    pdd_ms_avg         INTEGER DEFAULT 0,                      -- post-dial delay
    rtp_loss_pct       NUMERIC(5,2) DEFAULT 0,
    created_at         TIMESTAMPTZ DEFAULT NOW(),
    PRIMARY KEY (trunk_id, stat_time)
);

-- 3.3 线路组
CREATE TABLE IF NOT EXISTS line_groups (
    group_id            VARCHAR(64) PRIMARY KEY,
    tenant_id           VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    name                VARCHAR(128) NOT NULL,
    route_group         VARCHAR(64),
    trunk_ids           TEXT[] DEFAULT '{}',
    concurrent_limit    INTEGER DEFAULT 50,
    max_share_per_trunk INTEGER DEFAULT 20,
    strategy            VARCHAR(16) DEFAULT 'round_robin',      -- round_robin | least_load | priority
    enabled             BOOLEAN DEFAULT TRUE,
    created_at          TIMESTAMPTZ DEFAULT NOW(),
    updated_at          TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (tenant_id, name)
);

-- 3.4 运营商号段路由
CREATE TABLE IF NOT EXISTS carrier_routes (
    route_id    VARCHAR(64) PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    name        VARCHAR(128) NOT NULL,
    pattern     VARCHAR(128) NOT NULL,                          -- 正则或号段前缀
    line_group  VARCHAR(64) NOT NULL,
    priority    INTEGER DEFAULT 100,
    direction   VARCHAR(8)  DEFAULT 'orig',                     -- orig | term | both
    enabled     BOOLEAN DEFAULT TRUE,
    hit_count   INTEGER DEFAULT 0,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (tenant_id, name)
);
CREATE INDEX IF NOT EXISTS idx_carrier_routes_pattern ON carrier_routes(pattern);

-- 3.5 租户号码资源池
CREATE TABLE IF NOT EXISTS phone_numbers (
    number_id   BIGSERIAL PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    phone       VARCHAR(32) NOT NULL,
    type        VARCHAR(16) DEFAULT 'local',                    -- local | toll_free | mobile | vbn
    carrier     VARCHAR(32),
    trunk_id    VARCHAR(64) REFERENCES trunks(trunk_id) ON DELETE SET NULL,
    line_group  VARCHAR(64),
    purpose     VARCHAR(32),                                    -- caller_id | destination | both
    in_use      BOOLEAN DEFAULT FALSE,
    status      VARCHAR(16) DEFAULT 'active',
    expires_at  TIMESTAMPTZ,
    created_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_phone_numbers_tenant ON phone_numbers(tenant_id);
CREATE INDEX IF NOT EXISTS idx_phone_numbers_phone  ON phone_numbers(phone);

-- 3.6 SIP 账号（可选，多账号场景）
CREATE TABLE IF NOT EXISTS sip_credentials (
    sip_id      BIGSERIAL PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    trunk_id    VARCHAR(64) REFERENCES trunks(trunk_id) ON DELETE SET NULL,
    username    VARCHAR(64) NOT NULL,
    password    VARCHAR(255) NOT NULL,                           -- 加密
    domain      VARCHAR(128),
    proxy       VARCHAR(128),
    registered  BOOLEAN DEFAULT FALSE,
    last_register TIMESTAMPTZ,
    enabled     BOOLEAN DEFAULT TRUE,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (tenant_id, username)
);

-- =====================================================================
-- MODULE 4: 会话/对话（6 表）
-- =====================================================================

-- 4.1 会话主表
CREATE TABLE IF NOT EXISTS agent_sessions (
    session_id      VARCHAR(64) PRIMARY KEY,
    tenant_id       VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    call_id         VARCHAR(64) NOT NULL,
    scenario_id     VARCHAR(64) REFERENCES scenarios(scenario_id) ON DELETE SET NULL,
    direction       VARCHAR(8)  NOT NULL,                       -- inbound | outbound
    origin_number   VARCHAR(32),
    destination     VARCHAR(32),
    line_group      VARCHAR(64),
    trunk_id        VARCHAR(64),
    status          VARCHAR(16) DEFAULT 'listening',            -- listening | speaking | transferring | transferred | ended
    start_at        TIMESTAMPTZ DEFAULT NOW(),
    end_at          TIMESTAMPTZ,
    duration_ms     INTEGER DEFAULT 0,
    hold_ms         INTEGER DEFAULT 0,
    silence_ms      INTEGER DEFAULT 0,
    interrupt_count INTEGER DEFAULT 0,
    transferred_to  VARCHAR(64),
    transfer_reason VARCHAR(64),
    intent_level    VARCHAR(16),                                -- A/B/C/D/E
    final_intent    VARCHAR(64),
    badcase         BOOLEAN DEFAULT FALSE,
    termination_reason VARCHAR(64),                             -- normal | no_answer | busy | rejected | hangup | timeout | transfer
    asr_provider    VARCHAR(32),
    llm_provider    VARCHAR(32),
    tts_provider    VARCHAR(32),
    contact_id      BIGINT,                                     -- 关联 contacts.id
    campaign_id     VARCHAR(64),
    created_at      TIMESTAMPTZ DEFAULT NOW(),
    updated_at      TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_agent_sessions_tenant_time ON agent_sessions(tenant_id, start_at);
CREATE INDEX IF NOT EXISTS idx_agent_sessions_call     ON agent_sessions(call_id);
CREATE INDEX IF NOT EXISTS idx_agent_sessions_status    ON agent_sessions(status);
CREATE INDEX IF NOT EXISTS idx_agent_sessions_intent    ON agent_sessions(intent_level);
-- 通话记录检索：号码/通话ID 模糊匹配（ILIKE '%kw%' 走 trigram GIN）
DO $$
BEGIN
    IF EXISTS (SELECT 1 FROM pg_extension WHERE extname = 'pg_trgm') THEN
        CREATE INDEX IF NOT EXISTS idx_agent_sessions_trgm_origin ON agent_sessions USING gin (origin_number gin_trgm_ops);
        CREATE INDEX IF NOT EXISTS idx_agent_sessions_trgm_dest   ON agent_sessions USING gin (destination gin_trgm_ops);
        CREATE INDEX IF NOT EXISTS idx_agent_sessions_trgm_call   ON agent_sessions USING gin (call_id gin_trgm_ops);
    END IF;
END $$;

-- 4.2 会话事件流（比 call_logs 更细粒度）
CREATE TABLE IF NOT EXISTS agent_session_events (
    event_id    BIGSERIAL PRIMARY KEY,
    session_id  VARCHAR(64) NOT NULL REFERENCES agent_sessions(session_id) ON DELETE CASCADE,
    tenant_id   VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    call_id     VARCHAR(64) NOT NULL,
    seq         INTEGER NOT NULL,
    event_type  VARCHAR(32) NOT NULL,                           -- vad_start | vad_end | asr_done | llm_done | tts_start | tts_done | interrupt | silence | transfer | hangup | error
    leg         VARCHAR(4),                                     -- A | B | SYS
    data        JSONB DEFAULT '{}',
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (session_id, seq)
);
CREATE INDEX IF NOT EXISTS idx_agent_session_events_session ON agent_session_events(session_id);
CREATE INDEX IF NOT EXISTS idx_agent_session_events_type   ON agent_session_events(event_type);

-- 4.3 通话转录（ASR 文本 + LLM 回复 + TTS）
-- 一条消息一行（user/bot），量大（每天可达数百万行）→ 按 created_at 天分区：
--   * 按通查询必须用 agent_sessions.start_at 限定 created_at 范围，才有分区裁剪
--   * 超期分区整表 DROP，删除不产生膨胀
--   * 分区表唯一约束必须包含分区键 → UNIQUE(session_id, seq, created_at)
--     写入端因此只能写无目标的 ON CONFLICT DO NOTHING
--   * default 分区兜底，任何日期都不丢消息
--   * 预建未来分区由应用定时维护（pg.MaintainCallPartitions）
CREATE OR REPLACE FUNCTION create_call_log_partition(p_day date) RETURNS void AS $$
DECLARE
    v_name  text := 'call_logs_p' || to_char(p_day, 'YYYYMMDD');
    v_start timestamptz := (p_day::timestamp AT TIME ZONE 'Asia/Shanghai');
    v_end   timestamptz := ((p_day + 1)::timestamp AT TIME ZONE 'Asia/Shanghai');
BEGIN
    IF to_regclass(v_name) IS NULL THEN
        EXECUTE format('CREATE TABLE %I PARTITION OF call_logs FOR VALUES FROM (%L) TO (%L)',
                       v_name, v_start, v_end);
    END IF;
END;
$$ LANGUAGE plpgsql;

CREATE OR REPLACE FUNCTION drop_call_log_partitions_before(p_day date) RETURNS int AS $$
DECLARE
    r record;
    n int := 0;
BEGIN
    FOR r IN
        SELECT child.relname AS name
        FROM pg_inherits i
        JOIN pg_class parent ON parent.oid = i.inhparent
        JOIN pg_class child  ON child.oid  = i.inhrelid
        WHERE parent.relname = 'call_logs'
          AND child.relname ~ '^call_logs_p[0-9]{8}$'
          AND to_date(substring(child.relname from 12), 'YYYYMMDD') < p_day
    LOOP
        EXECUTE format('DROP TABLE IF EXISTS %I', r.name);
        n := n + 1;
    END LOOP;
    RETURN n;
END;
$$ LANGUAGE plpgsql;

DO $$
DECLARE
    v_kind "char";
    v_seq  text;
    r      record;
BEGIN
    SELECT relkind INTO v_kind
    FROM pg_class
    WHERE relname = 'call_logs' AND relnamespace = 'public'::regnamespace;

    -- 老库：普通表 → 改名后按分区表重建并搬数据（幂等：搬完即删）
    IF v_kind IS NOT NULL AND v_kind <> 'p' THEN
        ALTER TABLE call_logs RENAME TO call_logs_legacy;
        -- 序列名字会撞新表 BIGSERIAL 生成的同名序列，先改名让位
        SELECT pg_get_serial_sequence('call_logs_legacy', 'log_id') INTO v_seq;
        IF v_seq IS NOT NULL THEN
            EXECUTE format('ALTER SEQUENCE %s RENAME TO call_logs_legacy_log_id_seq', v_seq);
        END IF;
        -- 主键/唯一约束的索引名（call_logs_pkey 等）是 schema 内全局唯一，
        -- 不先摘掉会和分区表新约束的索引名冲突
        FOR r IN
            SELECT conname FROM pg_constraint
            WHERE conrelid = 'call_logs_legacy'::regclass AND contype IN ('p', 'u')
        LOOP
            EXECUTE format('ALTER TABLE call_logs_legacy DROP CONSTRAINT %I', r.conname);
        END LOOP;
        v_kind := NULL;
    END IF;

    IF v_kind IS NULL THEN
        CREATE TABLE call_logs (
            log_id      BIGSERIAL,
            session_id  VARCHAR(64) NOT NULL REFERENCES agent_sessions(session_id) ON DELETE CASCADE,
            tenant_id   VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
            call_id     VARCHAR(64) NOT NULL,
            seq         INTEGER NOT NULL,
            leg         VARCHAR(4)  NOT NULL,                   -- A=来电 | B=agent | SYS
            direction   VARCHAR(8),                             -- in | out | sys
            audio_text  TEXT,                                   -- ASR 原文
            llm_reply   TEXT,                                   -- LLM 生成的回复文本
            tts_text    TEXT,                                   -- 实际 TTS 合成文本（可能与 llm_reply 有差异）
            skill_id    VARCHAR(64) REFERENCES skills(skill_id) ON DELETE SET NULL,
            intent      VARCHAR(64),
            confidence  NUMERIC(4,2),
            duration_ms INTEGER,
            llm_latency_ms INTEGER,
            tts_latency_ms INTEGER,
            asr_latency_ms INTEGER,
            audio_url   VARCHAR(512),
            turn_id     VARCHAR(36),                            -- 同一轮 user/bot 消息共用（UUID）
            speaker     VARCHAR(8),                             -- user | bot
            started_ms  INTEGER,                                -- 相对本通开头的毫秒偏移
            ended_ms    INTEGER,
            rag_used    BOOLEAN NOT NULL DEFAULT FALSE,           -- 本轮 bot 回复是否命中 RAG
            created_at  TIMESTAMPTZ NOT NULL DEFAULT NOW(),
            PRIMARY KEY (log_id, created_at),
            UNIQUE (session_id, seq, created_at)
        ) PARTITION BY RANGE (created_at);

        IF to_regclass('call_logs_legacy') IS NOT NULL THEN
            -- 先按历史数据覆盖的日期建分区（近 400 天），更老的落 default
            FOR r IN
                SELECT DISTINCT (created_at AT TIME ZONE 'Asia/Shanghai')::date AS d
                FROM call_logs_legacy
                WHERE created_at >= NOW() - INTERVAL '400 days'
            LOOP
                PERFORM create_call_log_partition(r.d);
            END LOOP;
        END IF;

        IF to_regclass('call_logs_default') IS NULL THEN
            CREATE TABLE call_logs_default PARTITION OF call_logs DEFAULT;
        END IF;

        IF to_regclass('call_logs_legacy') IS NOT NULL THEN
            INSERT INTO call_logs
                (log_id, session_id, tenant_id, call_id, seq, leg, direction,
                 audio_text, llm_reply, tts_text, skill_id, intent, confidence, duration_ms,
                 llm_latency_ms, tts_latency_ms, asr_latency_ms, audio_url, turn_id, speaker,
                 started_ms, ended_ms, created_at)
            SELECT log_id, session_id, tenant_id, call_id, seq, leg, direction,
                 audio_text, llm_reply, tts_text, skill_id, intent, confidence, duration_ms,
                 llm_latency_ms, tts_latency_ms, asr_latency_ms, audio_url, turn_id, speaker,
                 started_ms, ended_ms, COALESCE(created_at, NOW())
            FROM call_logs_legacy;
            PERFORM setval(pg_get_serial_sequence('call_logs', 'log_id'),
                           COALESCE((SELECT MAX(log_id) FROM call_logs), 0) + 1, false);
            DROP TABLE call_logs_legacy;
        END IF;
    END IF;
END $$;

-- 初始分区（昨天 ~ 未来 7 天；后续由应用定时维护）
SELECT create_call_log_partition((NOW() AT TIME ZONE 'Asia/Shanghai')::date + g)
FROM generate_series(-1, 7) g;

CREATE INDEX IF NOT EXISTS idx_call_logs_turn        ON call_logs(turn_id);
CREATE INDEX IF NOT EXISTS idx_call_logs_session     ON call_logs(session_id);
CREATE INDEX IF NOT EXISTS idx_call_logs_call        ON call_logs(call_id);
CREATE INDEX IF NOT EXISTS idx_call_logs_tenant_time ON call_logs(tenant_id, created_at);
-- 按通查逐轮：session_id + created_at 范围（配合 agent_sessions.start_at 做裁剪）
CREATE INDEX IF NOT EXISTS idx_call_logs_session_time ON call_logs(session_id, created_at);
-- 对话内容检索（通话记录「含对话内容」搜索走 trigram GIN；父表建索引自动级联到所有分区）
DO $$
BEGIN
    IF EXISTS (SELECT 1 FROM pg_extension WHERE extname = 'pg_trgm') THEN
        CREATE INDEX IF NOT EXISTS idx_call_logs_trgm_audio ON call_logs USING gin (audio_text gin_trgm_ops);
        CREATE INDEX IF NOT EXISTS idx_call_logs_trgm_reply ON call_logs USING gin (llm_reply gin_trgm_ops);
        CREATE INDEX IF NOT EXISTS idx_call_logs_trgm_tts   ON call_logs USING gin (tts_text gin_trgm_ops);
    END IF;
END $$;

-- 4.3b 质检评分卡（模板）：维度/权重/规则配置，rule 与 llm 两种评分来源共用
CREATE TABLE IF NOT EXISTS quality_scorecards (
    scorecard_id BIGSERIAL PRIMARY KEY,
    tenant_id    VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    name         VARCHAR(128) NOT NULL,
    description  VARCHAR(512),
    kind         VARCHAR(8) DEFAULT 'rule',                     -- rule | llm | hybrid
    dimensions   JSONB DEFAULT '[]',                            -- [{key,label,weight,type,params}]
    enabled      BOOLEAN DEFAULT TRUE,
    created_at   TIMESTAMPTZ DEFAULT NOW(),
    updated_at   TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_quality_scorecards_tenant ON quality_scorecards(tenant_id);

-- 4.3c 质检结果：一通会话 × 一张评分卡 = 一条（重评覆盖）
-- appeal_status 形成「通话记录 → 质检 → 申诉」闭环
CREATE TABLE IF NOT EXISTS quality_results (
    result_id     BIGSERIAL PRIMARY KEY,
    tenant_id     VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    session_id    VARCHAR(64) NOT NULL REFERENCES agent_sessions(session_id) ON DELETE CASCADE,
    call_id       VARCHAR(64),
    scorecard_id  BIGINT REFERENCES quality_scorecards(scorecard_id) ON DELETE SET NULL,
    source        VARCHAR(8) DEFAULT 'rule',                    -- rule | llm
    score         NUMERIC(5,2) DEFAULT 0,
    grade         VARCHAR(4),                                   -- A/B/C/D
    dimensions    JSONB DEFAULT '[]',                           -- 维度明细（含得分/说明）
    comment       TEXT,
    appeal_status VARCHAR(16) DEFAULT 'none',                   -- none | pending | accepted | rejected
    appeal_reason TEXT,
    appealed_at   TIMESTAMPTZ,
    created_at    TIMESTAMPTZ DEFAULT NOW(),
    updated_at    TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (session_id, scorecard_id)
);
CREATE INDEX IF NOT EXISTS idx_quality_results_session     ON quality_results(session_id);
CREATE INDEX IF NOT EXISTS idx_quality_results_tenant_time ON quality_results(tenant_id, created_at);
CREATE INDEX IF NOT EXISTS idx_quality_results_grade       ON quality_results(tenant_id, grade);

-- 4.4 ASR 分段（utterance 级，时间戳精确）
CREATE TABLE IF NOT EXISTS asr_segments (
    seg_id      BIGSERIAL PRIMARY KEY,
    session_id  VARCHAR(64) NOT NULL REFERENCES agent_sessions(session_id) ON DELETE CASCADE,
    seq         INTEGER NOT NULL,
    leg         VARCHAR(4)  NOT NULL,
    start_ms    INTEGER NOT NULL,
    end_ms      INTEGER NOT NULL,
    text        TEXT NOT NULL,
    confidence  NUMERIC(4,2),
    language    VARCHAR(8) DEFAULT 'zh-CN',
    is_final    BOOLEAN DEFAULT TRUE,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (session_id, seq)
);
CREATE INDEX IF NOT EXISTS idx_asr_segments_session ON asr_segments(session_id);

-- 4.5 LLM 完整消息历史（system/user/assistant role 全量，供复盘 + few-shot）
CREATE TABLE IF NOT EXISTS llm_messages (
    msg_id      BIGSERIAL PRIMARY KEY,
    session_id  VARCHAR(64) NOT NULL REFERENCES agent_sessions(session_id) ON DELETE CASCADE,
    seq         INTEGER NOT NULL,
    role        VARCHAR(16) NOT NULL,                           -- system | user | assistant | tool
    skill_id    VARCHAR(64),
    prompt_tokens  INTEGER,
    completion_tokens INTEGER,
    total_tokens   INTEGER,
    latency_ms     INTEGER,
    model_name     VARCHAR(64),
    temperature    NUMERIC(4,2),
    content        TEXT NOT NULL,
    tool_calls     JSONB,
    created_at     TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (session_id, seq)
);
CREATE INDEX IF NOT EXISTS idx_llm_messages_session ON llm_messages(session_id);

-- 4.6 意图结构化
CREATE TABLE IF NOT EXISTS intent_results (
    intent_id       BIGSERIAL PRIMARY KEY,
    session_id      VARCHAR(64) NOT NULL REFERENCES agent_sessions(session_id) ON DELETE CASCADE,
    tenant_id       VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    call_id         VARCHAR(64) NOT NULL,
    seq             INTEGER NOT NULL,
    intent_label    VARCHAR(64) NOT NULL,                       -- product_inquiry | price | complaint | transfer | ...
    confidence      NUMERIC(4,2) NOT NULL,
    skill_id        VARCHAR(64) REFERENCES skills(skill_id) ON DELETE SET NULL,
    scenario_id     VARCHAR(64),
    llm_text        TEXT,                                       -- LLM 原始 JSON 输出
    extracted_entities JSONB DEFAULT '{}',                      -- 提取的姓名/电话/产品/金额等
    action_taken    VARCHAR(32),                                -- speak | transfer | hangup | skip
    action_dest     VARCHAR(64),
    created_at      TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_intent_results_session ON intent_results(session_id);
CREATE INDEX IF NOT EXISTS idx_intent_results_intent  ON intent_results(tenant_id, intent_label);

-- =====================================================================
-- MODULE 5: 外呼任务/号码/调度（5 表）
-- =====================================================================

-- 5.1 外呼任务
CREATE TABLE IF NOT EXISTS campaigns (
    campaign_id      VARCHAR(64) PRIMARY KEY,
    tenant_id        VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    name             VARCHAR(128) NOT NULL,
    display_name     VARCHAR(128),
    -- M6：话术来源改为 flow_templates（scenario_id 保留向后兼容，可为空）
    scenario_id      VARCHAR(64) REFERENCES scenarios(scenario_id) ON DELETE RESTRICT,
    flow_template_id BIGINT,                                    -- → flow_templates.template_id（软引用，避免建表顺序依赖）
    number_group_id  VARCHAR(64),                               -- 号码来源：号码组（向导导入用）
    line_group       VARCHAR(64) NOT NULL DEFAULT '',
    concurrent_limit INTEGER DEFAULT 50,
    caller_id        VARCHAR(32),
    caller_id_pool   TEXT[] DEFAULT '{}',
    status           VARCHAR(16) DEFAULT 'draft',               -- draft | scheduled | running | paused | finished | failed
    priority         INTEGER DEFAULT 100,
    total_count      INTEGER DEFAULT 0,
    dialed_count     INTEGER DEFAULT 0,
    connected_count  INTEGER DEFAULT 0,
    success_count    INTEGER DEFAULT 0,
    failure_count    INTEGER DEFAULT 0,
    answer_rate      NUMERIC(5,2) DEFAULT 0,
    intent_a INTEGER DEFAULT 0,
    intent_b INTEGER DEFAULT 0,
    intent_c INTEGER DEFAULT 0,
    intent_d INTEGER DEFAULT 0,
    intent_e INTEGER DEFAULT 0,
    time_window_start VARCHAR(8),                               -- 本地时间 HH:MM
    time_window_end  VARCHAR(8),
    time_windows     JSONB DEFAULT '[]'::jsonb,                  -- 多时段作息 [{start,end}]，段间即休息时间
    voicemail_strategy VARCHAR(32),                            -- skip | call_again | leave_msg
    dnc_enabled      BOOLEAN DEFAULT TRUE,                     -- 拨号前查 dnc_records
    retry_max_attempts   INTEGER DEFAULT 3,                    -- 单个号码最多尝试次数（0=不重试）
    retry_intervals_min  VARCHAR(64) DEFAULT '5,30,120',       -- 逗号分隔的重试间隔（分钟）
    dedup_days       INTEGER DEFAULT 0,                        -- 频次控制：同号码 N 天内不重复呼叫
    daily_call_limit INTEGER,                                  -- 单号码每日呼叫上限（NULL=平台默认）
    dnc_on_refuse    BOOLEAN DEFAULT TRUE,                      -- 客户明确拒绝时自动加入 DNC
    start_date       DATE,                                     -- 整体区间：首个可拨日（NULL=不限，启动即拨）
    end_date         DATE,                                     -- 整体区间：最后可拨日（含当天；NULL=不限）
    paused_at        TIMESTAMPTZ,                              -- 暂停时刻（审计）
    stop_reason      VARCHAR(32) DEFAULT '',                   -- manual | end_date | exhausted
    scheduled_at     TIMESTAMPTZ,                              -- 定时启动时间（status=scheduled 时生效）
    started_at       TIMESTAMPTZ,
    finished_at      TIMESTAMPTZ,
    created_by_user_id BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    created_at       TIMESTAMPTZ DEFAULT NOW(),
    updated_at       TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_campaigns_tenant ON campaigns(tenant_id);
CREATE INDEX IF NOT EXISTS idx_campaigns_status ON campaigns(status);
-- M6：调度分发器每 15s 扫 (status='scheduled' AND scheduled_at<=NOW())，走这条索引
CREATE INDEX IF NOT EXISTS idx_campaigns_sched ON campaigns(status, scheduled_at);

-- 5.2 外呼定时
CREATE TABLE IF NOT EXISTS campaign_schedules (
    schedule_id        VARCHAR(64) PRIMARY KEY,
    campaign_id        VARCHAR(64) NOT NULL REFERENCES campaigns(campaign_id) ON DELETE CASCADE,
    schedule_type      VARCHAR(16) NOT NULL,                    -- one_time | daily | weekly | monthly
    scheduled_at       TIMESTAMPTZ,
    cron_expression    VARCHAR(64),
    retry_on_fail      BOOLEAN DEFAULT TRUE,
    retry_max          INTEGER DEFAULT 3,
    retry_interval_min INTEGER DEFAULT 30,
    window_start_hour  INTEGER DEFAULT 9,
    window_end_hour    INTEGER DEFAULT 20,
    enabled            BOOLEAN DEFAULT TRUE,
    last_run_at        TIMESTAMPTZ,
    next_run_at        TIMESTAMPTZ,
    created_at         TIMESTAMPTZ DEFAULT NOW(),
    updated_at         TIMESTAMPTZ DEFAULT NOW()
);

-- 5.3 外呼规则（重试/时间窗/并发等细粒度）
CREATE TABLE IF NOT EXISTS call_rules (
    rule_id         BIGSERIAL PRIMARY KEY,
    tenant_id       VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    campaign_id     VARCHAR(64) REFERENCES campaigns(campaign_id) ON DELETE CASCADE,
    name            VARCHAR(128) NOT NULL,
    retry_max       INTEGER DEFAULT 3,
    retry_intervals_min INTEGER DEFAULT 5,                     -- 逗号分隔 "5,30,120"
    call_after_dnc  BOOLEAN DEFAULT FALSE,
    call_blocked_hours TEXT[] DEFAULT '{}',                    -- ["00-08"]
    timezone        VARCHAR(32) DEFAULT 'Asia/Shanghai',
    enabled         BOOLEAN DEFAULT TRUE,
    created_at      TIMESTAMPTZ DEFAULT NOW(),
    updated_at      TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_call_rules_tenant ON call_rules(tenant_id);

-- 5.4 号码池
-- 5.4a 号码组（M5：独立号码池，可被任务复用来导入）
CREATE TABLE IF NOT EXISTS number_groups (
    group_id      VARCHAR(64) PRIMARY KEY,
    tenant_id     VARCHAR(64) NOT NULL,
    name          VARCHAR(128) NOT NULL,
    description   VARCHAR(256) NOT NULL DEFAULT '',
    created_at    TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    updated_at    TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    UNIQUE (tenant_id, name)
);

CREATE TABLE IF NOT EXISTS number_records (
    record_id    BIGSERIAL PRIMARY KEY,
    campaign_id  VARCHAR(64) NOT NULL REFERENCES campaigns(campaign_id) ON DELETE CASCADE,
    phone        VARCHAR(32) NOT NULL,
    name         VARCHAR(128),
    company      VARCHAR(128),
    title        VARCHAR(64),
    email        VARCHAR(128),
    ext_json     JSONB DEFAULT '{}',
    status       VARCHAR(16) DEFAULT 'pending',                -- pending | dialing | connected | failed | dnc | success | do_not_call
    attempt      INTEGER DEFAULT 0,
    max_attempts INTEGER DEFAULT 3,
    last_dial_at TIMESTAMPTZ,
    next_dial_at TIMESTAMPTZ,
    last_result  VARCHAR(64),
    duration_ms  INTEGER DEFAULT 0,
    session_id   VARCHAR(64) REFERENCES agent_sessions(session_id) ON DELETE SET NULL,
    call_id      VARCHAR(64),                                  -- NSBC call_id：通话结果按此回写
    customer_tag VARCHAR(32),                                  -- 客户分类：intent_high/intent_mid/follow_up/intent_low/refused/no_answer
    intent_label VARCHAR(64),
    call_back_needed BOOLEAN DEFAULT FALSE,
    created_at   TIMESTAMPTZ DEFAULT NOW(),
    updated_at   TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_number_records_campaign ON number_records(campaign_id);
CREATE INDEX IF NOT EXISTS idx_number_records_phone    ON number_records(phone);
CREATE INDEX IF NOT EXISTS idx_number_records_status   ON number_records(campaign_id, status);
-- M5：号码可同时归属号码组（group_id 非空、campaign_id 为空表示池内待分配）
ALTER TABLE number_records ADD COLUMN IF NOT EXISTS group_id VARCHAR(64);
ALTER TABLE number_records ALTER COLUMN campaign_id DROP NOT NULL;
CREATE INDEX IF NOT EXISTS idx_number_records_group      ON number_records(group_id);
CREATE INDEX IF NOT EXISTS idx_number_records_grp_status ON number_records(group_id, status);
-- 通话结果回写：agent 会话结束时按 call_id 反查号码行
CREATE INDEX IF NOT EXISTS idx_number_records_call_id    ON number_records(call_id);
CREATE INDEX IF NOT EXISTS idx_number_records_tag        ON number_records(campaign_id, customer_tag);

-- 外呼话单（通话尝试流水）：单号码每日频次的计数依据，也是话单明细。
-- 量大（每天可达数百万行）→ 按 dialed_at 天分区（Asia/Shanghai 自然日）：
--   * 查询/统计按天裁剪；超期分区整表 DROP，删除不产生膨胀
--   * default 分区兜底，极端情况下不丢话单
--   * 预建未来分区由应用定时维护（pg.MaintainCallPartitions）
--   * 分区表主键必须包含分区键，所以是 (attempt_id, dialed_at)
CREATE OR REPLACE FUNCTION create_call_attempt_partition(p_day date) RETURNS void AS $$
DECLARE
    v_name  text := 'number_call_attempts_p' || to_char(p_day, 'YYYYMMDD');
    v_start timestamptz := (p_day::timestamp AT TIME ZONE 'Asia/Shanghai');
    v_end   timestamptz := ((p_day + 1)::timestamp AT TIME ZONE 'Asia/Shanghai');
BEGIN
    IF to_regclass(v_name) IS NULL THEN
        EXECUTE format('CREATE TABLE %I PARTITION OF number_call_attempts FOR VALUES FROM (%L) TO (%L)',
                       v_name, v_start, v_end);
    END IF;
END;
$$ LANGUAGE plpgsql;

CREATE OR REPLACE FUNCTION drop_call_attempt_partitions_before(p_day date) RETURNS int AS $$
DECLARE
    r record;
    n int := 0;
BEGIN
    FOR r IN
        SELECT child.relname AS name
        FROM pg_inherits i
        JOIN pg_class parent ON parent.oid = i.inhparent
        JOIN pg_class child  ON child.oid  = i.inhrelid
        WHERE parent.relname = 'number_call_attempts'
          AND child.relname ~ '^number_call_attempts_p[0-9]{8}$'
          AND to_date(substring(child.relname from 23), 'YYYYMMDD') < p_day
    LOOP
        EXECUTE format('DROP TABLE IF EXISTS %I', r.name);
        n := n + 1;
    END LOOP;
    RETURN n;
END;
$$ LANGUAGE plpgsql;

DO $$
DECLARE
    v_kind "char";
BEGIN
    SELECT relkind INTO v_kind
    FROM pg_class
    WHERE relname = 'number_call_attempts' AND relnamespace = 'public'::regnamespace;

    -- 老库：普通表 → 改名后按分区表重建并搬数据（幂等：搬完即删）
    IF v_kind IS NOT NULL AND v_kind <> 'p' THEN
        ALTER TABLE number_call_attempts RENAME TO number_call_attempts_legacy;
        v_kind := NULL;
    END IF;

    IF v_kind IS NULL THEN
        CREATE TABLE number_call_attempts (
            attempt_id  BIGSERIAL,
            tenant_id   VARCHAR(64) NOT NULL DEFAULT '',
            campaign_id VARCHAR(64) NOT NULL DEFAULT '',
            phone       VARCHAR(32) NOT NULL,
            call_id     VARCHAR(64),
            result      VARCHAR(32) DEFAULT 'dialed',
            duration_ms BIGINT DEFAULT 0,
            dialed_at   TIMESTAMPTZ NOT NULL DEFAULT NOW(),
            answered_at TIMESTAMPTZ,
            PRIMARY KEY (attempt_id, dialed_at)
        ) PARTITION BY RANGE (dialed_at);

        IF to_regclass('number_call_attempts_legacy') IS NOT NULL THEN
            INSERT INTO number_call_attempts
                (attempt_id, tenant_id, campaign_id, phone, call_id, result, duration_ms, dialed_at, answered_at)
            SELECT attempt_id, tenant_id, campaign_id, phone, call_id, result, duration_ms, dialed_at, answered_at
            FROM number_call_attempts_legacy;
            PERFORM setval(pg_get_serial_sequence('number_call_attempts', 'attempt_id'),
                           COALESCE((SELECT MAX(attempt_id) FROM number_call_attempts), 0) + 1, false);
            DROP TABLE number_call_attempts_legacy;
        END IF;
    END IF;
END $$;

-- 兜底分区 + 初始分区（昨天 ~ 未来 7 天；后续由应用定时维护）
DO $$
BEGIN
    IF to_regclass('number_call_attempts_default') IS NULL THEN
        CREATE TABLE number_call_attempts_default PARTITION OF number_call_attempts DEFAULT;
    END IF;
END $$;

SELECT create_call_attempt_partition((NOW() AT TIME ZONE 'Asia/Shanghai')::date + g)
FROM generate_series(-1, 7) g;
CREATE INDEX IF NOT EXISTS idx_call_attempts_phone_day ON number_call_attempts(phone, dialed_at);
CREATE INDEX IF NOT EXISTS idx_call_attempts_tenant    ON number_call_attempts(tenant_id, dialed_at);
CREATE INDEX IF NOT EXISTS idx_call_attempts_call_id   ON number_call_attempts(call_id);

-- 频次策略（租户级，网页「任务监控 → 频次设置」维护）
CREATE TABLE IF NOT EXISTS dial_policies (
    tenant_id          VARCHAR(64) PRIMARY KEY,
    daily_call_limit   INTEGER DEFAULT 1,     -- 单号码每日呼叫上限（0 = 不限）
    default_dedup_days INTEGER DEFAULT 0,     -- 新建任务默认跨任务去重天数
    updated_at         TIMESTAMPTZ DEFAULT NOW()
);

-- 5.5 异步号码导入
CREATE TABLE IF NOT EXISTS import_tasks (
    import_id     BIGSERIAL PRIMARY KEY,
    tenant_id     VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    campaign_id   VARCHAR(64) REFERENCES campaigns(campaign_id) ON DELETE CASCADE,
    filename      VARCHAR(255) NOT NULL,
    format        VARCHAR(8) DEFAULT 'csv',                     -- csv | xlsx
    total_rows    INTEGER DEFAULT 0,
    success_rows  INTEGER DEFAULT 0,
    failed_rows   INTEGER DEFAULT 0,
    status        VARCHAR(16) DEFAULT 'pending',                -- pending | parsing | importing | done | failed
    error_msg     VARCHAR(512),
    created_by    BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    created_at    TIMESTAMPTZ DEFAULT NOW()
);

-- =====================================================================
-- MODULE 6: 质量/边界/Badcase（3 表）
-- =====================================================================

-- 6.1 收敛/边界事件
CREATE TABLE IF NOT EXISTS boundary_events (
    event_id        BIGSERIAL PRIMARY KEY,
    session_id      VARCHAR(64) NOT NULL REFERENCES agent_sessions(session_id) ON DELETE CASCADE,
    tenant_id       VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    call_id         VARCHAR(64) NOT NULL,
    boundary_type   VARCHAR(32) NOT NULL,                       -- prohibited_prompt | promise | knowledge_gate | blocked_phrase | pii_leak
    severity        VARCHAR(8) DEFAULT 'medium',                 -- low | medium | high | critical
    details         JSONB DEFAULT '{}',
    action          VARCHAR(16),                                -- reject | redirect | flag | accept
    action_dest     VARCHAR(64),
    original_text   TEXT,
    safe_text       TEXT,
    rule_id         VARCHAR(64),
    created_at      TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_boundary_events_tenant ON boundary_events(tenant_id, created_at);
CREATE INDEX IF NOT EXISTS idx_boundary_events_type   ON boundary_events(boundary_type);

-- 6.2 Badcase 工单
CREATE TABLE IF NOT EXISTS badcases (
    badcase_id      BIGSERIAL PRIMARY KEY,
    session_id      VARCHAR(64) NOT NULL REFERENCES agent_sessions(session_id) ON DELETE CASCADE,
    tenant_id       VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    call_id         VARCHAR(64) NOT NULL,
    category        VARCHAR(32) NOT NULL,                       -- boundary | intent | transfer | silence | script | tts | asr | other
    severity        VARCHAR(8)  DEFAULT 'medium',
    agent_reply     TEXT,
    customer_text   TEXT,
    expected_reply  TEXT,
    root_cause      VARCHAR(64),                                -- llm_bad_prompt | skill_missing | trigger_word_miss | boundary_too_strict | tts_choppy | ...
    fix_suggestion  TEXT,
    fix_applied     BOOLEAN DEFAULT FALSE,
    status          VARCHAR(16) DEFAULT 'pending',              -- pending | reviewing | fixing | fixed | discarded
    assignee_id     BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    reviewer_id     BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    reviewed_at     TIMESTAMPTZ,
    closed_at       TIMESTAMPTZ,
    created_at      TIMESTAMPTZ DEFAULT NOW(),
    updated_at      TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_badcases_tenant_status ON badcases(tenant_id, status);
CREATE INDEX IF NOT EXISTS idx_badcases_session       ON badcases(session_id);
CREATE INDEX IF NOT EXISTS idx_badcases_category      ON badcases(category);

-- 6.3 Badcase 评审评论流
CREATE TABLE IF NOT EXISTS badcase_comments (
    comment_id   BIGSERIAL PRIMARY KEY,
    badcase_id   BIGINT NOT NULL REFERENCES badcases(badcase_id) ON DELETE CASCADE,
    user_id      BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    content      TEXT NOT NULL,
    kind         VARCHAR(16) DEFAULT 'comment',                 -- comment | decision | fix_verified
    created_at   TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_badcase_comments_badcase ON badcase_comments(badcase_id);

-- =====================================================================
-- MODULE 7: 客户/线索（3 表）
-- =====================================================================

-- 7.1 联系人（CRM 客户主档）
CREATE TABLE IF NOT EXISTS contacts (
    contact_id    BIGSERIAL PRIMARY KEY,
    tenant_id     VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    phone         VARCHAR(32),
    name          VARCHAR(128),
    company       VARCHAR(128),
    title         VARCHAR(64),
    email         VARCHAR(128),
    address       TEXT,
    source        VARCHAR(32),                                  -- campaign | manual | web | import
    source_ref    VARCHAR(128),                                 -- campaign_id 或 import_id
    tags          TEXT[] DEFAULT '{}',
    interest      VARCHAR(16) DEFAULT 'unknown',                -- cold | warm | hot | converted | lost
    last_contact_at TIMESTAMPTZ,
    created_at    TIMESTAMPTZ DEFAULT NOW(),
    updated_at    TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_contacts_tenant ON contacts(tenant_id);
CREATE INDEX IF NOT EXISTS idx_contacts_phone  ON contacts(phone);
CREATE INDEX IF NOT EXISTS idx_contacts_interest ON contacts(interest);

-- 7.2 联系人分组
CREATE TABLE IF NOT EXISTS contact_groups (
    group_id    BIGSERIAL PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    name        VARCHAR(128) NOT NULL,
    description VARCHAR(255),
    rule        JSONB,                                          -- 动态分组规则
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (tenant_id, name)
);

-- 7.3 意向线索（对话中自动提取）
CREATE TABLE IF NOT EXISTS lead_records (
    lead_id         BIGSERIAL PRIMARY KEY,
    tenant_id       VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    session_id      VARCHAR(64) REFERENCES agent_sessions(session_id) ON DELETE SET NULL,
    contact_id      BIGINT REFERENCES contacts(contact_id) ON DELETE SET NULL,
    intent_label    VARCHAR(64) NOT NULL,
    interest_level  VARCHAR(16),                                 -- cold | warm | hot | super_hot
    contact_method  TEXT,                                         -- "明天下午 2 点联系"
    product_mentioned TEXT,
    price_range     VARCHAR(64),
    follow_up_needed BOOLEAN DEFAULT TRUE,
    follow_up_notes TEXT,
    status          VARCHAR(16) DEFAULT 'pending',               -- pending | contacted | closed | converted
    created_at      TIMESTAMPTZ DEFAULT NOW(),
    updated_at      TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_lead_records_tenant  ON lead_records(tenant_id);
CREATE INDEX IF NOT EXISTS idx_lead_records_contact ON lead_records(contact_id);
CREATE INDEX IF NOT EXISTS idx_lead_records_status  ON lead_records(status);

-- =====================================================================
-- MODULE 8: Provider/模型（4 表）
-- =====================================================================

-- 8.1 LLM 模型注册
CREATE TABLE IF NOT EXISTS llm_models (
    model_id    VARCHAR(64) PRIMARY KEY,
    tenant_id   VARCHAR(64),                                     -- NULL=全局
    provider    VARCHAR(32) NOT NULL,                            -- nway | ollama | openai | deepseek | qwen
    name        VARCHAR(128) NOT NULL,
    display_name VARCHAR(128),
    model_code  VARCHAR(128) NOT NULL,                          -- API 里的 model 参数
    context_len INTEGER DEFAULT 8000,
    cost_per_1k_tokens NUMERIC(6,4) DEFAULT 0,
    latency_ms_avg INTEGER DEFAULT 0,
    enabled     BOOLEAN DEFAULT TRUE,
    capabilities TEXT[] DEFAULT '{}',                             -- ['function_call','vision','json_mode']
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_llm_models_provider ON llm_models(provider);

-- 8.2 ASR 模型注册
CREATE TABLE IF NOT EXISTS asr_models (
    model_id    VARCHAR(64) PRIMARY KEY,
    tenant_id   VARCHAR(64),
    provider    VARCHAR(32) NOT NULL,
    name        VARCHAR(128) NOT NULL,
    model_code  VARCHAR(128) NOT NULL,
    languages   TEXT[] DEFAULT '{}',
    cost_per_1k_sec NUMERIC(6,4) DEFAULT 0,
    enabled     BOOLEAN DEFAULT TRUE,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);

-- 8.3 TTS 模型注册
CREATE TABLE IF NOT EXISTS tts_models (
    model_id    VARCHAR(64) PRIMARY KEY,
    tenant_id   VARCHAR(64),
    provider    VARCHAR(32) NOT NULL,
    name        VARCHAR(128) NOT NULL,
    voice_code  VARCHAR(64) NOT NULL,
    sample_rate INTEGER DEFAULT 8000,
    codec       VARCHAR(16) DEFAULT 'pcm',
    cost_per_1k_sec NUMERIC(6,4) DEFAULT 0,
    enabled     BOOLEAN DEFAULT TRUE,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);

-- 8.4 Provider API Key
CREATE TABLE IF NOT EXISTS provider_credentials (
    cred_id     BIGSERIAL PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    provider    VARCHAR(32) NOT NULL,
    api_key     VARCHAR(512) NOT NULL,                           -- 加密存储
    api_secret  VARCHAR(512),
    base_url    VARCHAR(255),
    extra       JSONB DEFAULT '{}',
    enabled     BOOLEAN DEFAULT TRUE,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (tenant_id, provider)
);

-- =====================================================================
-- MODULE 9: 报表/计费/限流（5 表）
-- =====================================================================

-- 9.1 小时级聚合
CREATE TABLE IF NOT EXISTS hourly_stats (
    stat_id              BIGSERIAL PRIMARY KEY,
    tenant_id            VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    stat_hour            TIMESTAMPTZ NOT NULL,
    sessions_total       INTEGER DEFAULT 0,
    sessions_inbound     INTEGER DEFAULT 0,
    sessions_outbound    INTEGER DEFAULT 0,
    sessions_connected   INTEGER DEFAULT 0,
    sessions_transferred INTEGER DEFAULT 0,
    sessions_badcase     INTEGER DEFAULT 0,
    total_duration_ms    INTEGER DEFAULT 0,
    avg_duration_ms      INTEGER DEFAULT 0,
    connect_rate         NUMERIC(5,2) DEFAULT 0,
    intent_a INTEGER DEFAULT 0,
    intent_b INTEGER DEFAULT 0,
    intent_c INTEGER DEFAULT 0,
    intent_d INTEGER DEFAULT 0,
    intent_e INTEGER DEFAULT 0,
    boundary_triggers    INTEGER DEFAULT 0,
    llm_tokens_total     INTEGER DEFAULT 0,
    asr_seconds_total    INTEGER DEFAULT 0,
    tts_seconds_total    INTEGER DEFAULT 0,
    cost_total           NUMERIC(10,4) DEFAULT 0,
    created_at           TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (tenant_id, stat_hour)
);
CREATE INDEX IF NOT EXISTS idx_hourly_stats_time ON hourly_stats(tenant_id, stat_hour);

-- 9.2 日级聚合
CREATE TABLE IF NOT EXISTS daily_stats (
    stat_id              BIGSERIAL PRIMARY KEY,
    tenant_id            VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    stat_date            DATE NOT NULL,
    sessions_total       INTEGER DEFAULT 0,
    sessions_inbound     INTEGER DEFAULT 0,
    sessions_outbound    INTEGER DEFAULT 0,
    sessions_connected   INTEGER DEFAULT 0,
    sessions_transferred INTEGER DEFAULT 0,
    sessions_badcase     INTEGER DEFAULT 0,
    total_duration_ms    INTEGER DEFAULT 0,
    avg_duration_ms      INTEGER DEFAULT 0,
    max_duration_ms      INTEGER DEFAULT 0,
    connect_rate         NUMERIC(5,2) DEFAULT 0,
    intent_a INTEGER DEFAULT 0,
    intent_b INTEGER DEFAULT 0,
    intent_c INTEGER DEFAULT 0,
    intent_d INTEGER DEFAULT 0,
    intent_e INTEGER DEFAULT 0,
    boundary_triggers    INTEGER DEFAULT 0,
    badcases_new         INTEGER DEFAULT 0,
    badcases_fixed       INTEGER DEFAULT 0,
    skills_used          INTEGER DEFAULT 0,
    llm_tokens_total     INTEGER DEFAULT 0,
    asr_seconds_total    INTEGER DEFAULT 0,
    tts_seconds_total    INTEGER DEFAULT 0,
    cost_total           NUMERIC(10,4) DEFAULT 0,
    created_at           TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (tenant_id, stat_date)
);
CREATE INDEX IF NOT EXISTS idx_daily_stats_date ON daily_stats(tenant_id, stat_date);

-- 9.3 意图漏斗统计
CREATE TABLE IF NOT EXISTS funnel_stats (
    stat_id      BIGSERIAL PRIMARY KEY,
    tenant_id    VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    stat_period  VARCHAR(8) NOT NULL,                              -- hour | day | week | month
    stat_value   VARCHAR(32) NOT NULL,                              -- 2026-12-04 或 2026-W49
    sessions_in  INTEGER DEFAULT 0,                                -- 漏斗顶层
    intent_a     INTEGER DEFAULT 0,
    intent_b     INTEGER DEFAULT 0,
    intent_c     INTEGER DEFAULT 0,
    intent_d     INTEGER DEFAULT 0,
    intent_e     INTEGER DEFAULT 0,
    transferred  INTEGER DEFAULT 0,
    ended_normal INTEGER DEFAULT 0,
    ended_hangup INTEGER DEFAULT 0,
    intent_a_rate NUMERIC(5,2) DEFAULT 0,
    intent_b_rate NUMERIC(5,2) DEFAULT 0,
    intent_c_rate NUMERIC(5,2) DEFAULT 0,
    success_rate  NUMERIC(5,2) DEFAULT 0,
    created_at   TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (tenant_id, stat_period, stat_value)
);
CREATE INDEX IF NOT EXISTS idx_funnel_stats_tenant ON funnel_stats(tenant_id, stat_period);

-- 9.4 计费记录
CREATE TABLE IF NOT EXISTS billing_records (
    bill_id      BIGSERIAL PRIMARY KEY,
    tenant_id    VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    session_id   VARCHAR(64),
    call_id      VARCHAR(64),
    service_type VARCHAR(16) NOT NULL,                             -- llm | asr | tts | trunk | storage | seat
    provider     VARCHAR(32),
    model        VARCHAR(64),
    amount       NUMERIC(12,4) NOT NULL,                           -- 单价×数量
    unit         VARCHAR(8),                                       -- token | second | call | seat
    quantity     INTEGER,
    unit_price   NUMERIC(8,6),
    currency     VARCHAR(3) DEFAULT 'CNY',
    bill_date    DATE NOT NULL,
    created_at   TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_billing_records_tenant ON billing_records(tenant_id, bill_date);
CREATE INDEX IF NOT EXISTS idx_billing_records_service ON billing_records(tenant_id, service_type);

-- 9.5 租户限流
CREATE TABLE IF NOT EXISTS rate_limits (
    limit_id          BIGSERIAL PRIMARY KEY,
    tenant_id         VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    scope             VARCHAR(32) NOT NULL,                         -- api | trunk | llm | asr | tts | concurrent
    max_value         INTEGER NOT NULL,
    time_window_sec   INTEGER DEFAULT 60,
    current_value     INTEGER DEFAULT 0,
    reset_at          TIMESTAMPTZ,
    created_at        TIMESTAMPTZ DEFAULT NOW(),
    updated_at        TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE (tenant_id, scope)
);

-- =====================================================================
-- MODULE 10: 系统/合规/Webhook/审计（5 表）
-- =====================================================================

-- 10.1 DNC (Do Not Call)
CREATE TABLE IF NOT EXISTS dnc_records (
    phone      VARCHAR(32) PRIMARY KEY,
    tenant_id  VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    source     VARCHAR(32) DEFAULT 'manual',                        -- manual | campaign | customer_request | compliance | law
    reason     VARCHAR(255),
    added_by   BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    expires_at TIMESTAMPTZ,
    created_at TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_dnc_tenant ON dnc_records(tenant_id);

-- 10.2 审计日志
CREATE TABLE IF NOT EXISTS audit_logs (
    audit_id    BIGSERIAL PRIMARY KEY,
    user_id     BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    username    VARCHAR(64),
    tenant_id   VARCHAR(64),
    action      VARCHAR(64) NOT NULL,
    target_type VARCHAR(32),
    target_id   VARCHAR(64),
    detail      JSONB DEFAULT '{}',
    old_value   JSONB,
    new_value   JSONB,
    ip          VARCHAR(64),
    user_agent  VARCHAR(512),
    result      VARCHAR(16) DEFAULT 'success',
    error_msg   VARCHAR(255),
    created_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_audit_logs_user   ON audit_logs(user_id);
CREATE INDEX IF NOT EXISTS idx_audit_logs_action ON audit_logs(action);
CREATE INDEX IF NOT EXISTS idx_audit_logs_time   ON audit_logs(created_at);
CREATE INDEX IF NOT EXISTS idx_audit_logs_tenant ON audit_logs(tenant_id);

-- 10.3 Webhook 订阅
CREATE TABLE IF NOT EXISTS webhooks (
    webhook_id  BIGSERIAL PRIMARY KEY,
    tenant_id   VARCHAR(64) NOT NULL REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    user_id     BIGINT REFERENCES admin_users(user_id) ON DELETE SET NULL,
    name        VARCHAR(128),
    url         VARCHAR(512) NOT NULL,
    secret      VARCHAR(255),                                      -- 签名密钥
    events      TEXT[] NOT NULL,                                   -- ['session.ended','campaign.started',...]
    retry_max   INTEGER DEFAULT 3,
    retry_interval_sec INTEGER DEFAULT 60,
    timeout_sec INTEGER DEFAULT 5,
    enabled     BOOLEAN DEFAULT TRUE,
    last_fired_at TIMESTAMPTZ,
    last_status  INTEGER,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_webhooks_tenant ON webhooks(tenant_id);

-- 10.4 Feature Flags（灰度控制）
CREATE TABLE IF NOT EXISTS feature_flags (
    flag_id     BIGSERIAL PRIMARY KEY,
    key         VARCHAR(64) UNIQUE NOT NULL,
    name        VARCHAR(128) NOT NULL,
    description VARCHAR(255),
    scope       VARCHAR(16) DEFAULT 'platform',                     -- platform | tenant | user
    rule        JSONB DEFAULT '{}',                                -- {"tenant_ids":["acme"],"percentage":20,"enabled":true}
    enabled     BOOLEAN DEFAULT FALSE,
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    updated_at  TIMESTAMPTZ DEFAULT NOW()
);

-- 10.5 系统配置 KV
CREATE TABLE IF NOT EXISTS configs (
    config_key   VARCHAR(128) PRIMARY KEY,
    config_value TEXT NOT NULL,
    description  VARCHAR(255),
    category     VARCHAR(64),
    sensitive    BOOLEAN DEFAULT FALSE,
    updated_at   TIMESTAMPTZ DEFAULT NOW()
);


-- =====================================================================
-- 10b. 话术编排（flow-and-routing-requirements.md §9.1 / M1）
--   话术模板 → 节点 → 内容段 / 关键词路由，四层结构
-- =====================================================================
CREATE TABLE IF NOT EXISTS flow_templates (
    template_id  BIGSERIAL PRIMARY KEY,
    tenant_id    VARCHAR(64)  NOT NULL,
    name         VARCHAR(64)  NOT NULL,
    description  VARCHAR(256) NOT NULL DEFAULT '',
    entry_node   VARCHAR(64)  NOT NULL DEFAULT 'node_0',
    root_id      BIGINT       NOT NULL DEFAULT 0,
    status       VARCHAR(16)  NOT NULL DEFAULT 'draft',
    version      INTEGER      NOT NULL DEFAULT 1,
    globals_json JSONB        NOT NULL DEFAULT '{}',
    node_count   INTEGER      NOT NULL DEFAULT 0,
    created_at   TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    updated_at   TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    deleted_at   TIMESTAMPTZ
);
CREATE UNIQUE INDEX IF NOT EXISTS uq_flow_templates_name
    ON flow_templates(tenant_id, name) WHERE deleted_at IS NULL;
CREATE INDEX IF NOT EXISTS idx_flow_templates_tenant
    ON flow_templates(tenant_id, status);

CREATE TABLE IF NOT EXISTS flow_nodes (
    node_id        BIGSERIAL PRIMARY KEY,
    template_id    BIGINT       NOT NULL REFERENCES flow_templates(template_id) ON DELETE CASCADE,
    node_key       VARCHAR(64)  NOT NULL,
    node_seq       INTEGER      NOT NULL DEFAULT 0,
    name           VARCHAR(64)  NOT NULL,
    description    VARCHAR(256) NOT NULL DEFAULT '',
    node_type      VARCHAR(16)  NOT NULL DEFAULT 'tts_text',
    scene          VARCHAR(24)  NOT NULL DEFAULT 'unknown',
    mode           VARCHAR(24)  NOT NULL DEFAULT 'barge_in',
    b_interrupt    BOOLEAN      NOT NULL DEFAULT FALSE,
    adjust_keyword VARCHAR(512) NOT NULL DEFAULT '',
    min_speak_ms   INTEGER      NOT NULL DEFAULT 300,
    min_pause_ms   INTEGER      NOT NULL DEFAULT 200,
    max_waiting_ms INTEGER      NOT NULL DEFAULT 5000,
    max_recording_ms INTEGER    NOT NULL DEFAULT 15000,
    gain           NUMERIC(3,2) NOT NULL DEFAULT 1.00,
    retry          INTEGER      NOT NULL DEFAULT 2,
    action_json    JSONB        NOT NULL DEFAULT '{}',
    fallback_json  JSONB        NOT NULL DEFAULT '{}',
    position_x     INTEGER      NOT NULL DEFAULT 0,
    position_y     INTEGER      NOT NULL DEFAULT 0,
    disabled       BOOLEAN      NOT NULL DEFAULT FALSE,
    created_at     TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    updated_at     TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    UNIQUE (template_id, node_key)
);
CREATE INDEX IF NOT EXISTS idx_flow_nodes_tpl ON flow_nodes(template_id, node_seq);

CREATE TABLE IF NOT EXISTS flow_node_contents (
    content_id  BIGSERIAL PRIMARY KEY,
    node_id     BIGINT       NOT NULL REFERENCES flow_nodes(node_id) ON DELETE CASCADE,
    seq         INTEGER      NOT NULL DEFAULT 1,
    ctype       VARCHAR(16)  NOT NULL DEFAULT 'tts_text',
    text        TEXT         NOT NULL DEFAULT '',
    audio_path  VARCHAR(512) NOT NULL DEFAULT '',
    speech_rate NUMERIC(3,2) NOT NULL DEFAULT 1.00,
    created_at  TIMESTAMPTZ  NOT NULL DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_flow_contents_node ON flow_node_contents(node_id, seq);

CREATE TABLE IF NOT EXISTS flow_node_keys (
    key_id     BIGSERIAL PRIMARY KEY,
    node_id    BIGINT       NOT NULL REFERENCES flow_nodes(node_id) ON DELETE CASCADE,
    match_re   VARCHAR(512) NOT NULL,
    goto_key   VARCHAR(64)  NOT NULL,
    weight     INTEGER      NOT NULL DEFAULT 0,
    created_at TIMESTAMPTZ  NOT NULL DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_flow_keys_node ON flow_node_keys(node_id);

-- 10d. AI 话术生成器（AI话术生成器设计.md §7.2 / §10）
--   llm_profiles        — 生成器可用的模型配置（OpenAI 兼容网关；api_key 只存 AES-GCM 密文）
--   llm_generation_logs — 生成审计（谁、用哪个模型、耗时、校验结果、是否落库）
CREATE TABLE IF NOT EXISTS llm_profiles (
    profile_id     BIGSERIAL PRIMARY KEY,
    tenant_id      VARCHAR(64)  NOT NULL,
    name           VARCHAR(64)  NOT NULL,                      -- 显示名：DeepSeek 主力
    provider       VARCHAR(24)  NOT NULL DEFAULT 'openai_compat', -- deepseek | qwen | openai_compat
    endpoint       VARCHAR(256) NOT NULL,                      -- 完整 chat completions URL
    model          VARCHAR(64)  NOT NULL,                      -- deepseek-chat / qwen-plus ...
    api_key_enc    BYTEA        NOT NULL DEFAULT ''::bytea,     -- AES-256-GCM 密文（nonce||ct）
    api_key_hint   VARCHAR(16)  NOT NULL DEFAULT '',            -- 后 4 位，用于展示 sk-****abcd
    temperature    NUMERIC(3,2) NOT NULL DEFAULT 0.30,
    max_tokens     INTEGER      NOT NULL DEFAULT 4096,
    enabled        BOOLEAN      NOT NULL DEFAULT TRUE,
    created_at     TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    updated_at     TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    UNIQUE (tenant_id, name)
);
CREATE INDEX IF NOT EXISTS idx_llm_profiles_tenant ON llm_profiles(tenant_id, enabled);

CREATE TABLE IF NOT EXISTS llm_generation_logs (
    log_id       BIGSERIAL PRIMARY KEY,
    tenant_id    VARCHAR(64) NOT NULL,
    operator     VARCHAR(64) NOT NULL DEFAULT '',               -- 操作人（claims.username）
    profile_id   BIGINT      NOT NULL DEFAULT 0,
    outline_hash VARCHAR(64) NOT NULL DEFAULT '',               -- sha256(大纲)：同大纲可复用/比对
    node_count   INTEGER     NOT NULL DEFAULT 0,
    cost_ms      INTEGER     NOT NULL DEFAULT 0,
    error_count  INTEGER     NOT NULL DEFAULT 0,
    warn_count   INTEGER     NOT NULL DEFAULT 0,
    applied      BOOLEAN     NOT NULL DEFAULT FALSE,            -- 是否已落库为 draft
    scenario_id  VARCHAR(64) NOT NULL DEFAULT '',
    detail       TEXT        NOT NULL DEFAULT '',               -- 失败原因 / 修复轮次等
    created_at   TIMESTAMPTZ NOT NULL DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_llm_gen_logs_tenant ON llm_generation_logs(tenant_id, created_at DESC);


-- =====================================================================
-- 10c. 呼入路由（M3）— 与 NSBC dialplan rule 双向关联
--   match_re + template_id → 生成 NSBC 规则：
--     target: local:ai:<backend_name>
--     app_chain: [{"app":"ai","data":"backend=<backend_name>"}]
-- =====================================================================
CREATE TABLE IF NOT EXISTS route_rules (
    route_id       BIGSERIAL PRIMARY KEY,
    tenant_id      VARCHAR(64)  NOT NULL,
    match_re       VARCHAR(255) NOT NULL,
    detail_name    VARCHAR(64)  NOT NULL DEFAULT '',
    route_name     VARCHAR(64)  NOT NULL DEFAULT '',
    template_id    BIGINT       NOT NULL REFERENCES flow_templates(template_id),
    backend_name   VARCHAR(64)  NOT NULL DEFAULT 'default',
    profile_name   VARCHAR(16)  NOT NULL DEFAULT 'internal',
    priority       INTEGER      NOT NULL DEFAULT 1,
    enabled        BOOLEAN      NOT NULL DEFAULT TRUE,
    nsbc_tenant_id BIGINT       NOT NULL DEFAULT 1,
    nsbc_rule_id   BIGINT,
    sync_status    VARCHAR(16)  NOT NULL DEFAULT 'pending',
    last_error     TEXT         NOT NULL DEFAULT '',
    created_at     TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    updated_at     TIMESTAMPTZ  NOT NULL DEFAULT NOW()
);
CREATE INDEX IF NOT EXISTS idx_route_rules_tenant ON route_rules(tenant_id, enabled);
CREATE INDEX IF NOT EXISTS idx_route_rules_sync   ON route_rules(sync_status);
-- 增量迁移：老库没有 profile_name（5060 internal / 5080 external 分区路由）
ALTER TABLE route_rules ADD COLUMN IF NOT EXISTS profile_name VARCHAR(16) NOT NULL DEFAULT 'internal';


-- =====================================================================
-- 10d. NSBC 转人工目录（REQ-AI-DIRECTORY-001）
--   从 nsbc-web /ext/v1/extensions、/ext/v1/queues 同步的只读目录：
--     分机      → dest = <extension>
--     座席组    → dest = queue:<name>（C 侧按队列策略挑一个可振铃座席直转）
--   仅做缓存 + 编辑器候选 + 保存时软校验；运行期以 C 侧为准。
-- =====================================================================
CREATE TABLE IF NOT EXISTS nsbc_extensions (
    id              BIGSERIAL PRIMARY KEY,
    tenant_id       VARCHAR(64)  NOT NULL,
    nsbc_tenant_id  BIGINT       NOT NULL DEFAULT 1,
    extension       VARCHAR(32)  NOT NULL,
    realm           VARCHAR(128) NOT NULL,
    enabled         BOOLEAN      NOT NULL DEFAULT TRUE,
    ext_type        VARCHAR(16)  NOT NULL DEFAULT 'internal',
    clip            VARCHAR(64)  NOT NULL DEFAULT '',
    description     VARCHAR(255) NOT NULL DEFAULT '',
    synced_at       TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    UNIQUE (tenant_id, realm, extension)
);
CREATE INDEX IF NOT EXISTS idx_nsbc_ext_tenant ON nsbc_extensions(tenant_id, extension);

CREATE TABLE IF NOT EXISTS nsbc_agent_groups (
    id              BIGSERIAL PRIMARY KEY,
    tenant_id       VARCHAR(64)  NOT NULL,
    nsbc_tenant_id  BIGINT       NOT NULL DEFAULT 1,
    name            VARCHAR(64)  NOT NULL,
    enabled         BOOLEAN      NOT NULL DEFAULT TRUE,
    ring_strategy   VARCHAR(24)  NOT NULL DEFAULT 'ringall',
    max_wait_sec    INTEGER      NOT NULL DEFAULT 600,
    wrap_time_s     INTEGER      NOT NULL DEFAULT 30,
    require_skill   VARCHAR(128) NOT NULL DEFAULT '',
    overflow        VARCHAR(64)  NOT NULL DEFAULT '',
    moh_sound       VARCHAR(64)  NOT NULL DEFAULT 'default',
    description     VARCHAR(255) NOT NULL DEFAULT '',
    members_json    JSONB        NOT NULL DEFAULT '[]',
    synced_at       TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    UNIQUE (tenant_id, name)
);
CREATE INDEX IF NOT EXISTS idx_nsbc_grp_tenant ON nsbc_agent_groups(tenant_id, name);

-- 每个租户最近一次目录同步的结果（页面「立即同步」后的时效/错误展示）
CREATE TABLE IF NOT EXISTS nsbc_directory_sync (
    tenant_id       VARCHAR(64) PRIMARY KEY,
    synced_at       TIMESTAMPTZ NOT NULL DEFAULT NOW(),
    ext_count       INTEGER     NOT NULL DEFAULT 0,
    group_count     INTEGER     NOT NULL DEFAULT 0,
    last_error      TEXT        NOT NULL DEFAULT ''
);


-- =====================================================================
-- 11. Seed: 默认 admin 用户
-- =====================================================================
-- =====================================================================
-- bcrypt hash of "admin123" (cost=10), generated by bcrypt.gensalt(10)
INSERT INTO admin_users (username, password, email, role, status)
VALUES (
    'admin',
    '$2b$10$ROGMGrrblhNjo.D8y098Tum0T6oTvOgs2GPGCZhaxcs4ZGmqiJk/6',
    'admin@local',
    'super_admin',
    'active'
) ON CONFLICT (username) DO NOTHING;

-- bcrypt hash of "acme123" (cost=10) — acme 租户管理员
INSERT INTO admin_users (username, password, email, role, tenant_id, display_name, status)
VALUES (
    'acme_admin',
    '$2b$10$ydL/SnJFwD1WMXUs3REFsOSZ/yZnzOozIVoVfvV2exArH8Om/Wzcu',
    'acme_admin@acme.local',
    'tenant_admin',
    'acme',
    'Acme 租户管理员',
    'active'
) ON CONFLICT (username) DO NOTHING;

-- 11b. Seed: 平台内置角色（tenants 独立后才用）
INSERT INTO roles (tenant_id, code, name, description, permissions, builtin)
VALUES
    (NULL, 'super_admin', '超级管理员', '全平台最高权限', ARRAY['*'], TRUE),
    (NULL, 'admin',       '管理员',       '租户级管理权限', ARRAY['tenant.*','campaign.*','scenario.*','skill.*','knowledge.*','report.*','user.*','config.read'], TRUE),
    (NULL, 'operator',    '运营',         '外呼运营',       ARRAY['campaign.*','scenario.read','skill.read','knowledge.read','report.read','session.*'], TRUE),
    (NULL, 'agent',       '坐席',         '实时监控',       ARRAY['session.read','session.control','scenario.read','skill.read'], TRUE),
    (NULL, 'viewer',      '只读访客',     '只读报表',       ARRAY['report.read','session.read','scenario.read','skill.read'], TRUE)
ON CONFLICT DO NOTHING;

-- =====================================================================
-- 12. updated_at 触发器（DO 块幂等创建，兼容 PG Debian）
-- =====================================================================
DO $$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_tenants_updated_at')            THEN CREATE TRIGGER trg_tenants_updated_at            BEFORE UPDATE ON tenants            FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_admin_users_updated_at')       THEN CREATE TRIGGER trg_admin_users_updated_at       BEFORE UPDATE ON admin_users       FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_roles_updated_at')             THEN CREATE TRIGGER trg_roles_updated_at             BEFORE UPDATE ON roles              FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_api_keys_updated_at')          THEN CREATE TRIGGER trg_api_keys_updated_at          BEFORE UPDATE ON api_keys           FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_skills_updated_at')            THEN CREATE TRIGGER trg_skills_updated_at            BEFORE UPDATE ON skills             FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_scenarios_updated_at')         THEN CREATE TRIGGER trg_scenarios_updated_at         BEFORE UPDATE ON scenarios          FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_phrase_libraries_updated_at')  THEN CREATE TRIGGER trg_phrase_libraries_updated_at  BEFORE UPDATE ON phrase_libraries   FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_knowledge_bases_updated_at')   THEN CREATE TRIGGER trg_knowledge_bases_updated_at   BEFORE UPDATE ON knowledge_bases    FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_knowledge_documents_updated_at') THEN CREATE TRIGGER trg_knowledge_documents_updated_at BEFORE UPDATE ON knowledge_documents FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_knowledge_questions_updated_at')  THEN CREATE TRIGGER trg_knowledge_questions_updated_at  BEFORE UPDATE ON knowledge_questions  FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_trunks_updated_at')            THEN CREATE TRIGGER trg_trunks_updated_at            BEFORE UPDATE ON trunks             FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_line_groups_updated_at')       THEN CREATE TRIGGER trg_line_groups_updated_at       BEFORE UPDATE ON line_groups        FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_carrier_routes_updated_at')    THEN CREATE TRIGGER trg_carrier_routes_updated_at    BEFORE UPDATE ON carrier_routes     FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_sip_credentials_updated_at')   THEN CREATE TRIGGER trg_sip_credentials_updated_at   BEFORE UPDATE ON sip_credentials    FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_badcases_updated_at')          THEN CREATE TRIGGER trg_badcases_updated_at          BEFORE UPDATE ON badcases           FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_contacts_updated_at')           THEN CREATE TRIGGER trg_contacts_updated_at           BEFORE UPDATE ON contacts            FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_contact_groups_updated_at')     THEN CREATE TRIGGER trg_contact_groups_updated_at     BEFORE UPDATE ON contact_groups      FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_lead_records_updated_at')      THEN CREATE TRIGGER trg_lead_records_updated_at      BEFORE UPDATE ON lead_records       FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_llm_models_updated_at')        THEN CREATE TRIGGER trg_llm_models_updated_at        BEFORE UPDATE ON llm_models         FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_asr_models_updated_at')        THEN CREATE TRIGGER trg_asr_models_updated_at        BEFORE UPDATE ON asr_models         FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_tts_models_updated_at')        THEN CREATE TRIGGER trg_tts_models_updated_at        BEFORE UPDATE ON tts_models         FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_provider_credentials_updated_at') THEN CREATE TRIGGER trg_provider_credentials_updated_at BEFORE UPDATE ON provider_credentials FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_campaigns_updated_at')         THEN CREATE TRIGGER trg_campaigns_updated_at         BEFORE UPDATE ON campaigns          FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_campaign_schedules_updated_at') THEN CREATE TRIGGER trg_campaign_schedules_updated_at BEFORE UPDATE ON campaign_schedules FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_call_rules_updated_at')         THEN CREATE TRIGGER trg_call_rules_updated_at         BEFORE UPDATE ON call_rules         FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_number_records_updated_at')     THEN CREATE TRIGGER trg_number_records_updated_at     BEFORE UPDATE ON number_records     FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_rate_limits_updated_at')       THEN CREATE TRIGGER trg_rate_limits_updated_at       BEFORE UPDATE ON rate_limits        FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_webhooks_updated_at')          THEN CREATE TRIGGER trg_webhooks_updated_at          BEFORE UPDATE ON webhooks           FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_feature_flags_updated_at')      THEN CREATE TRIGGER trg_feature_flags_updated_at      BEFORE UPDATE ON feature_flags      FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_flow_templates_updated_at')     THEN CREATE TRIGGER trg_flow_templates_updated_at     BEFORE UPDATE ON flow_templates     FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_flow_nodes_updated_at')         THEN CREATE TRIGGER trg_flow_nodes_updated_at         BEFORE UPDATE ON flow_nodes         FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_route_rules_updated_at')        THEN CREATE TRIGGER trg_route_rules_updated_at        BEFORE UPDATE ON route_rules        FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_llm_profiles_updated_at')       THEN CREATE TRIGGER trg_llm_profiles_updated_at       BEFORE UPDATE ON llm_profiles       FOR EACH ROW EXECUTE FUNCTION touch_updated_at(); END IF;
END $$;

-- =====================================================================
-- 13. AI 智能技能与知识库管理 v7 §3.4 — P0 增量迁移（全部幂等）
-- =====================================================================
-- 13.1 租户配置单调版本：热重载判定用（替代 MAX(updated_at)，删除/解绑也能被感知）
CREATE TABLE IF NOT EXISTS tenant_cfg_version (
    tenant_id   VARCHAR(64) PRIMARY KEY REFERENCES tenants(tenant_id) ON DELETE CASCADE,
    version     BIGINT      NOT NULL DEFAULT 0,
    updated_at  TIMESTAMPTZ NOT NULL DEFAULT NOW()
);
-- 已有租户补 0（新租户由租户创建流程 / BumpTenantCfgVersion 的 UPSERT 兜底）
INSERT INTO tenant_cfg_version(tenant_id)
SELECT tenant_id FROM tenants
ON CONFLICT (tenant_id) DO NOTHING;

-- 13.2 索引失败原因（前端展示 + 排障）
ALTER TABLE knowledge_documents ADD COLUMN IF NOT EXISTS index_error TEXT;
ALTER TABLE knowledge_bases     ADD COLUMN IF NOT EXISTS index_error TEXT;

-- 13.3 内容来源标记（manual 人工 / ai 生成 / imported 样例导入）
ALTER TABLE skills              ADD COLUMN IF NOT EXISTS origin VARCHAR(16) DEFAULT 'manual';
ALTER TABLE knowledge_questions ADD COLUMN IF NOT EXISTS origin VARCHAR(16) DEFAULT 'manual';

-- 13.4 技能版本区分 save / rollback
ALTER TABLE skill_versions ADD COLUMN IF NOT EXISTS change_type VARCHAR(16) DEFAULT 'save';

-- 13.5 操作审计（FAQ / 文档缺操作人）
ALTER TABLE knowledge_questions ADD COLUMN IF NOT EXISTS updated_by BIGINT;
ALTER TABLE knowledge_documents ADD COLUMN IF NOT EXISTS updated_by BIGINT;

-- 13.6 AI 生成分类计数（flow | skill | faq）
ALTER TABLE llm_generation_logs ADD COLUMN IF NOT EXISTS kind VARCHAR(16) DEFAULT 'flow';

-- 13.7 节点级变量取数（AI话术变量改造.md §4）
--   flow_nodes.meta_json       — 节点元数据，含 fetch[] 取数声明（§4.5）
--   biz_api_endpoints          — 外部业务接口注册表（同步取数，HMAC-SHA256 签名）
ALTER TABLE flow_nodes ADD COLUMN IF NOT EXISTS meta_json JSONB NOT NULL DEFAULT '{}';

CREATE TABLE IF NOT EXISTS biz_api_endpoints (
    endpoint_id     BIGSERIAL PRIMARY KEY,
    tenant_id       VARCHAR(64)  NOT NULL,
    name            VARCHAR(64)  NOT NULL,
    biz_line        VARCHAR(64)  NOT NULL DEFAULT '',
    fetch_key       VARCHAR(64)  NOT NULL,                 -- 业务标记，请求原样带给对端
    method          VARCHAR(8)   NOT NULL DEFAULT 'GET',   -- 取数语义默认 GET（GET=query string，POST=JSON body）
    url             VARCHAR(512) NOT NULL,
    headers_json    JSONB        NOT NULL DEFAULT '{}',
    envelope        BOOLEAN      NOT NULL DEFAULT TRUE,    -- TRUE=发标准信封(§4.3)
    body_template   TEXT         NOT NULL DEFAULT '',      -- envelope=FALSE 时使用
    sign_mode       VARCHAR(16)  NOT NULL DEFAULT 'hmac_sha256',
    sign_secret_enc BYTEA,                                 -- AES-256-GCM 密文
    adapter         VARCHAR(16)  NOT NULL DEFAULT 'direct',-- direct | middleware(§4.7)
    timeout_ms      INTEGER      NOT NULL DEFAULT 1200,
    retry           INTEGER      NOT NULL DEFAULT 0,
    on_fail         VARCHAR(16)  NOT NULL DEFAULT 'fallback_text',
    var_map_json    JSONB        NOT NULL DEFAULT '{}',
    enabled         BOOLEAN      NOT NULL DEFAULT TRUE,
    created_at      TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    updated_at      TIMESTAMPTZ  NOT NULL DEFAULT NOW(),
    UNIQUE (tenant_id, name)
);
CREATE UNIQUE INDEX IF NOT EXISTS uq_biz_api_endpoints_key
    ON biz_api_endpoints(tenant_id, fetch_key);
CREATE INDEX IF NOT EXISTS idx_biz_api_endpoints_tenant
    ON biz_api_endpoints(tenant_id, enabled);

DO $$
BEGIN
    IF NOT EXISTS (SELECT 1 FROM pg_trigger WHERE tgname = 'trg_biz_api_endpoints_updated_at') THEN
        CREATE TRIGGER trg_biz_api_endpoints_updated_at
            BEFORE UPDATE ON biz_api_endpoints
            FOR EACH ROW EXECUTE FUNCTION touch_updated_at();
    END IF;
END $$;
`
