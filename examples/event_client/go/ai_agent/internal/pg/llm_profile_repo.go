// Package pg — AI 话术生成器仓储（llm_profiles / llm_generation_logs / 场景落库）
//
// 设计取舍：
//   - 模型配置是租户级基础数据，独立成表（不复用 llm_models：那张表没有 endpoint/key）
//   - api_key 只进不出：仓储层只吐密文字节，明文解密在 admin 层做（加密密钥由启动密钥派生）
//   - 生成审计与场景落库放在同一仓储，保证「生成 → 落库 → 回填绑定」只依赖一个包
package pg

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// LLMProfile — 表 llm_profiles，OpenAI 兼容网关配置
type LLMProfile struct {
	ProfileID   int64     `json:"profile_id"`
	TenantID    string    `json:"tenant_id"`
	Name        string    `json:"name"`
	Provider    string    `json:"provider"`
	Endpoint    string    `json:"endpoint"`
	Model       string    `json:"model"`
	APIKeyEnc   []byte    `json:"-"` // 密文，永不进 JSON
	APIKeyHint  string    `json:"api_key_hint"`
	Temperature float64   `json:"temperature"`
	MaxTokens   int       `json:"max_tokens"`
	Enabled     bool      `json:"enabled"`
	CreatedAt   time.Time `json:"created_at"`
	UpdatedAt   time.Time `json:"updated_at"`
}

// ErrLLMProfileNotFound — 配置不存在（或不属该租户）
var ErrLLMProfileNotFound = errors.New("llm profile not found")

// LLMRepo — 模型配置 + 生成日志 + 场景落库
type LLMRepo struct {
	pool *pgxpool.Pool
}

func NewLLMRepo(pool *pgxpool.Pool) *LLMRepo {
	return &LLMRepo{pool: pool}
}

const llmProfileCols = `profile_id, tenant_id, name, provider, endpoint, model,
	api_key_enc, api_key_hint, temperature, max_tokens, enabled, created_at, updated_at`

func scanLLMProfile(row pgx.Row) (*LLMProfile, error) {
	var p LLMProfile
	err := row.Scan(&p.ProfileID, &p.TenantID, &p.Name, &p.Provider, &p.Endpoint, &p.Model,
		&p.APIKeyEnc, &p.APIKeyHint, &p.Temperature, &p.MaxTokens, &p.Enabled, &p.CreatedAt, &p.UpdatedAt)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return nil, ErrLLMProfileNotFound
		}
		return nil, fmt.Errorf("scan llm profile: %w", err)
	}
	return &p, nil
}

// List 列出某租户的模型配置（含已停用，前端按 enabled 过滤展示）
func (r *LLMRepo) List(ctx context.Context, tenantID string) ([]LLMProfile, error) {
	rows, err := r.pool.Query(ctx,
		`SELECT `+llmProfileCols+` FROM llm_profiles WHERE tenant_id = $1 ORDER BY profile_id`, tenantID)
	if err != nil {
		return nil, fmt.Errorf("list llm profiles: %w", err)
	}
	defer rows.Close()
	out := make([]LLMProfile, 0, 8)
	for rows.Next() {
		p, err := scanLLMProfile(rows)
		if err != nil {
			return nil, err
		}
		out = append(out, *p)
	}
	return out, rows.Err()
}

// Get 取单条（校验租户归属，防跨租户越权）
func (r *LLMRepo) Get(ctx context.Context, tenantID string, id int64) (*LLMProfile, error) {
	return scanLLMProfile(r.pool.QueryRow(ctx,
		`SELECT `+llmProfileCols+` FROM llm_profiles WHERE profile_id = $1 AND tenant_id = $2`, id, tenantID))
}

// Create 新增配置，回填 profile_id
func (r *LLMRepo) Create(ctx context.Context, p *LLMProfile) error {
	if p.APIKeyEnc == nil {
		p.APIKeyEnc = []byte{}
	}
	return r.pool.QueryRow(ctx, `
		INSERT INTO llm_profiles (tenant_id, name, provider, endpoint, model,
			api_key_enc, api_key_hint, temperature, max_tokens, enabled)
		VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10)
		RETURNING profile_id, created_at, updated_at`,
		p.TenantID, p.Name, p.Provider, p.Endpoint, p.Model,
		p.APIKeyEnc, p.APIKeyHint, p.Temperature, p.MaxTokens, p.Enabled,
	).Scan(&p.ProfileID, &p.CreatedAt, &p.UpdatedAt)
}

// Update 修改配置；keyEnc 为空表示「key 留空 → 保持原值」
func (r *LLMRepo) Update(ctx context.Context, p *LLMProfile) error {
	var rowsAffected int64
	if len(p.APIKeyEnc) > 0 {
		tag, err := r.pool.Exec(ctx, `
			UPDATE llm_profiles
			SET name=$1, provider=$2, endpoint=$3, model=$4,
			    api_key_enc=$5, api_key_hint=$6, temperature=$7, max_tokens=$8, enabled=$9
			WHERE profile_id=$10 AND tenant_id=$11`,
			p.Name, p.Provider, p.Endpoint, p.Model,
			p.APIKeyEnc, p.APIKeyHint, p.Temperature, p.MaxTokens, p.Enabled,
			p.ProfileID, p.TenantID)
		if err != nil {
			return fmt.Errorf("update llm profile: %w", err)
		}
		rowsAffected = tag.RowsAffected()
	} else {
		tag, err := r.pool.Exec(ctx, `
			UPDATE llm_profiles
			SET name=$1, provider=$2, endpoint=$3, model=$4,
			    temperature=$5, max_tokens=$6, enabled=$7
			WHERE profile_id=$8 AND tenant_id=$9`,
			p.Name, p.Provider, p.Endpoint, p.Model,
			p.Temperature, p.MaxTokens, p.Enabled,
			p.ProfileID, p.TenantID)
		if err != nil {
			return fmt.Errorf("update llm profile: %w", err)
		}
		rowsAffected = tag.RowsAffected()
	}
	if rowsAffected == 0 {
		return ErrLLMProfileNotFound
	}
	return nil
}

// Delete 删除配置
func (r *LLMRepo) Delete(ctx context.Context, tenantID string, id int64) error {
	ct, err := r.pool.Exec(ctx,
		`DELETE FROM llm_profiles WHERE profile_id = $1 AND tenant_id = $2`, id, tenantID)
	if err != nil {
		return fmt.Errorf("delete llm profile: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrLLMProfileNotFound
	}
	return nil
}

// =============================================================================
// 生成审计
// =============================================================================

// GenerationLog — 表 llm_generation_logs
type GenerationLog struct {
	LogID       int64     `json:"log_id"`
	TenantID    string    `json:"tenant_id"`
	Operator    string    `json:"operator"`
	ProfileID   int64     `json:"profile_id"`
	OutlineHash string    `json:"outline_hash"`
	NodeCount   int       `json:"node_count"`
	CostMs      int       `json:"cost_ms"`
	ErrorCount  int       `json:"error_count"`
	WarnCount   int       `json:"warn_count"`
	Applied     bool      `json:"applied"`
	ScenarioID  string    `json:"scenario_id"`
	Detail      string    `json:"detail"`
	CreatedAt   time.Time `json:"created_at"`
}

// InsertLog 写一条生成审计，回填 log_id
func (r *LLMRepo) InsertLog(ctx context.Context, l *GenerationLog) error {
	return r.pool.QueryRow(ctx, `
		INSERT INTO llm_generation_logs (tenant_id, operator, profile_id, outline_hash,
			node_count, cost_ms, error_count, warn_count, applied, scenario_id, detail)
		VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11)
		RETURNING log_id, created_at`,
		l.TenantID, l.Operator, l.ProfileID, l.OutlineHash,
		l.NodeCount, l.CostMs, l.ErrorCount, l.WarnCount, l.Applied, l.ScenarioID, l.Detail,
	).Scan(&l.LogID, &l.CreatedAt)
}

// MarkApplied 落库成功后回写审计
func (r *LLMRepo) MarkApplied(ctx context.Context, tenantID string, logID int64, scenarioID string) {
	if logID <= 0 {
		return
	}
	_, _ = r.pool.Exec(ctx,
		`UPDATE llm_generation_logs SET applied = TRUE, scenario_id = $1 WHERE log_id = $2 AND tenant_id = $3`,
		scenarioID, logID, tenantID)
}

// CountToday 单租户当日（自然日）生成次数，用于成本上限
func (r *LLMRepo) CountToday(ctx context.Context, tenantID string) (int, error) {
	var n int
	err := r.pool.QueryRow(ctx,
		`SELECT COUNT(1) FROM llm_generation_logs
		 WHERE tenant_id = $1 AND created_at >= date_trunc('day', NOW())`, tenantID).Scan(&n)
	if err != nil {
		return 0, fmt.Errorf("count llm generation: %w", err)
	}
	return n, nil
}

// =============================================================================
// 场景落库（AI 生成结果一律 draft，必须人工复核后发布）
// =============================================================================

// CreateScenarioForFlow 新建场景并绑定话术模板
func (r *LLMRepo) CreateScenarioForFlow(ctx context.Context, sc *Scenario, templateID int64) error {
	if sc.SafetyConfig == nil {
		sc.SafetyConfig = map[string]any{}
	}
	if sc.Skills == nil {
		sc.Skills = []any{}
	}
	err := r.pool.QueryRow(ctx, `
		INSERT INTO scenarios (scenario_id, tenant_id, name, display_name, description,
			kind, mode, version, greeting, skills, default_skill_id, fallback_skill_id,
			knowledge_base_id, safety_config, silence_timeout_sec, max_turns, end_skill_id,
			biz_category, biz_grade, flow_template_id, enabled, created_by_user_id)
		VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,$20,$21,$22)
		RETURNING created_at, updated_at`,
		sc.ScenarioID, sc.TenantID, sc.Name, sc.DisplayName, sc.Description,
		sc.Kind, sc.Mode, sc.Version, sc.Greeting, sc.Skills, sc.DefaultSkillID, sc.FallbackSkillID,
		sc.KnowledgeBaseID, sc.SafetyConfig, sc.SilenceTimeoutSec, sc.MaxTurns, sc.EndSkillID,
		sc.BizCategory, sc.BizGrade, templateID, sc.Enabled, sc.CreatedByUserID,
	).Scan(&sc.CreatedAt, &sc.UpdatedAt)
	if err != nil {
		return fmt.Errorf("insert scenario: %w", err)
	}
	sc.FlowTemplateID = &templateID
	return nil
}

// BindScenarioFlow 已存在的场景回填 flow_template_id（只更一列，避免全量覆盖）
func (r *LLMRepo) BindScenarioFlow(ctx context.Context, tenantID, scenarioID string, templateID int64) error {
	ct, err := r.pool.Exec(ctx,
		`UPDATE scenarios SET flow_template_id = $1 WHERE scenario_id = $2 AND tenant_id = $3`,
		templateID, scenarioID, tenantID)
	if err != nil {
		return fmt.Errorf("bind scenario flow: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return fmt.Errorf("scenario not found: %s", scenarioID)
	}
	return nil
}
