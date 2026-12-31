// skill_repo.go — 技能业务仓储（事务 + 版本快照 + 归属校验 + 引用检查）。
//
// 文档依据：AI智能技能与知识库管理.md §6.2 / §6.4 / §9.3（P0）。
//
// 为什么不用通用 CRUD：保存技能必须「更新主表 + 写 skill_versions 快照」同事务，
// 通用 CRUD（internal/admin/crud.go）无法保证，因此技能写路径统一走本文件的函数。
package pg

import (
	"context"
	"encoding/json"
	"fmt"
	"log/slog"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// MaxSkillsPerScenario 场景分支技能上限（文档 §0.2 / §10）
const MaxSkillsPerScenario = 5

// MaxSkillVersions 技能保留的最近版本数（不删当前版本，超出仅告警，不物理删）
const MaxSkillVersions = 20

// skillColumns 技能主表完整列（顺序与 scanSkill 一致）
const skillColumns = `skill_id, tenant_id, name, display_name, version, description, category,
	system_prompt, trigger_words, trigger_pattern, overflow_check_llm, transfer_to, transfer_to_skill_id,
	confidence_threshold, priority, max_duration_sec, enabled, origin, created_by_user_id, created_at, updated_at`

// SkillInput 技能可写字段（来自业务端点的 JSON body）。
type SkillInput struct {
	Name                string   `json:"name"`
	DisplayName         *string  `json:"display_name"`
	Description         *string  `json:"description"`
	Category            *string  `json:"category"`
	SystemPrompt        string   `json:"system_prompt"`
	TriggerWords        []string `json:"trigger_words"`
	TriggerPattern      *string  `json:"trigger_pattern"`
	ConfidenceThreshold float64  `json:"confidence_threshold"`
	Priority            int64    `json:"priority"`
	TransferTo          *string  `json:"transfer_to"`
	TransferToSkillID   *string  `json:"transfer_to_skill_id"`
	MaxDurationSec      int64    `json:"max_duration_sec"`
	OverflowCheckLLM    bool     `json:"overflow_check_llm"`
	Enabled             bool     `json:"enabled"`
}

// scanSkill 显式按列序扫描（避免依赖 pgx 反射匹配）
func scanSkill(row pgx.Row) (*Skill, error) {
	var s Skill
	err := row.Scan(
		&s.SkillID, &s.TenantID, &s.Name, &s.DisplayName, &s.Version, &s.Description, &s.Category,
		&s.SystemPrompt, &s.TriggerWords, &s.TriggerPattern, &s.OverflowCheckLLM, &s.TransferTo, &s.TransferToSkillID,
		&s.ConfidenceThreshold, &s.Priority, &s.MaxDurationSec, &s.Enabled, &s.Origin, &s.CreatedByUserID,
		&s.CreatedAt, &s.UpdatedAt,
	)
	if err != nil {
		if isNoRows(err) {
			return nil, ErrNotFound
		}
		return nil, err
	}
	return &s, nil
}

// snapshotOf 把技能行序列化成快照 JSON（skill_versions.snapshot）。
func snapshotOf(s *Skill) (string, error) {
	raw, err := json.Marshal(s)
	if err != nil {
		return "", fmt.Errorf("marshal skill snapshot: %w", err)
	}
	return string(raw), nil
}

// insertVersion 写一条版本快照（调用方保证已在事务内）。
func insertVersion(ctx context.Context, tx pgx.Tx, skill *Skill, versionNo int64, changeLog, changeType string, operator int64) error {
	snap, err := snapshotOf(skill)
	if err != nil {
		return err
	}
	var op *int64
	if operator > 0 {
		op = &operator
	}
	_, err = tx.Exec(ctx, `
INSERT INTO skill_versions (skill_id, version_no, snapshot, change_log, change_type, created_by)
VALUES ($1, $2, $3::jsonb, $4, $5, $6)`,
		skill.SkillID, versionNo, snap, changeLog, changeType, op)
	if err != nil {
		return fmt.Errorf("insert skill version v%d: %w", versionNo, err)
	}
	return nil
}

// normalizeSkillInput 兜底：trigger_words 空数组写 NULL 会破坏 NOT NULL/前端渲染
func normalizeSkillInput(in *SkillInput) {
	if in.TriggerWords == nil {
		in.TriggerWords = []string{}
	}
	if in.ConfidenceThreshold <= 0 {
		in.ConfidenceThreshold = 0.6
	}
	if in.MaxDurationSec < 0 {
		in.MaxDurationSec = 0
	}
}

// skillInsertSQL 新建（version 固定 1，origin 由调用方指定）
const skillInsertSQL = `
INSERT INTO skills (skill_id, tenant_id, name, display_name, description, category, system_prompt,
	trigger_words, trigger_pattern, confidence_threshold, priority, transfer_to, transfer_to_skill_id,
	max_duration_sec, overflow_check_llm, enabled, version, origin, created_by_user_id)
VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15, $16, 1, $17, $18)`

// CreateSkill 新建技能：事务内插主表 v1 + 写 v1 快照（文档 §6.2）。
func CreateSkill(ctx context.Context, pool *pgxpool.Pool, tenantID string, in SkillInput, origin string, operator int64) (*Skill, error) {
	if pool == nil {
		return nil, fmt.Errorf("pg pool not configured")
	}
	normalizeSkillInput(&in)
	if strings.TrimSpace(in.Name) == "" {
		return nil, bizErr("invalid", "技能名称不能为空")
	}
	if strings.TrimSpace(in.SystemPrompt) == "" {
		return nil, bizErr("invalid", "system_prompt 不能为空")
	}
	if origin == "" {
		origin = "manual"
	}
	skillID := fmt.Sprintf("sk-%d", time.Now().UnixNano())
	var createdBy *int64
	if operator > 0 {
		createdBy = &operator
	}

	tx, err := pool.Begin(ctx)
	if err != nil {
		return nil, fmt.Errorf("begin: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	_, err = tx.Exec(ctx, skillInsertSQL,
		skillID, tenantID, in.Name, in.DisplayName, in.Description, in.Category, in.SystemPrompt,
		in.TriggerWords, in.TriggerPattern, in.ConfidenceThreshold, in.Priority, in.TransferTo, in.TransferToSkillID,
		in.MaxDurationSec, in.OverflowCheckLLM, in.Enabled, origin, createdBy)
	if err != nil {
		return nil, fmt.Errorf("insert skill: %w", err)
	}

	skill, err := scanSkill(tx.QueryRow(ctx, `SELECT `+skillColumns+` FROM skills WHERE skill_id = $1`, skillID))
	if err != nil {
		return nil, fmt.Errorf("read created skill: %w", err)
	}
	if err := insertVersion(ctx, tx, skill, 1, "created", "save", operator); err != nil {
		return nil, err
	}
	if err := tx.Commit(ctx); err != nil {
		return nil, fmt.Errorf("commit: %w", err)
	}
	return skill, nil
}

// updateSkillSQL 保存技能（version 在 SQL 内 +1，避免读-改-写竞态；行锁由调用方事务保证）
const updateSkillSQL = `
UPDATE skills SET name=$3, display_name=$4, description=$5, category=$6, system_prompt=$7,
	trigger_words=$8, trigger_pattern=$9, confidence_threshold=$10, priority=$11, transfer_to=$12,
	transfer_to_skill_id=$13, max_duration_sec=$14, overflow_check_llm=$15, enabled=$16,
	version = version + 1, updated_at = NOW()
WHERE skill_id=$1 AND tenant_id=$2
RETURNING version`

// UpdateSkill 保存技能：行锁 → version+1 → 写新版本快照（同事务）。
// 平台级技能（tenant_id IS NULL）因 WHERE 不匹配 → forbidden（文档 §6.4）。
func UpdateSkill(ctx context.Context, pool *pgxpool.Pool, tenantID, skillID string, in SkillInput, operator int64, changeLog string) (*Skill, error) {
	if pool == nil {
		return nil, fmt.Errorf("pg pool not configured")
	}
	normalizeSkillInput(&in)
	if strings.TrimSpace(in.Name) == "" {
		return nil, bizErr("invalid", "技能名称不能为空")
	}
	if strings.TrimSpace(in.SystemPrompt) == "" {
		return nil, bizErr("invalid", "system_prompt 不能为空")
	}

	var lastErr error
	// 唯一约束 (skill_id, version_no) 冲突时重试一次（文档 §6.2 并发处理）
	for attempt := 0; attempt < 2; attempt++ {
		skill, err := updateSkillOnce(ctx, pool, tenantID, skillID, in, operator, changeLog)
		if err == nil {
			return skill, nil
		}
		lastErr = err
		if !isUniqueViolation(err) {
			return nil, err
		}
		slog.Warn("skill version unique conflict, retrying", "skill", skillID, "attempt", attempt+1)
	}
	return nil, lastErr
}

func updateSkillOnce(ctx context.Context, pool *pgxpool.Pool, tenantID, skillID string, in SkillInput, operator int64, changeLog string) (*Skill, error) {
	tx, err := pool.Begin(ctx)
	if err != nil {
		return nil, fmt.Errorf("begin: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	// 行锁：并发保存同一技能时串行化 version+1
	var cur int64
	err = tx.QueryRow(ctx, `SELECT version FROM skills WHERE skill_id=$1 AND tenant_id=$2 FOR UPDATE`, skillID, tenantID).Scan(&cur)
	if err != nil {
		if isNoRows(err) {
			// 区分「不存在」与「平台级/他人技能」→ 403 更符合 §6.4
			var exists bool
			_ = tx.QueryRow(ctx, `SELECT EXISTS(SELECT 1 FROM skills WHERE skill_id=$1)`, skillID).Scan(&exists)
			if exists {
				return nil, bizErr("forbidden", "平台级或其他租户的技能不可修改")
			}
			return nil, bizErr("not_found", "技能不存在")
		}
		return nil, fmt.Errorf("lock skill: %w", err)
	}

	var newVersion int64
	err = tx.QueryRow(ctx, updateSkillSQL,
		skillID, tenantID, in.Name, in.DisplayName, in.Description, in.Category, in.SystemPrompt,
		in.TriggerWords, in.TriggerPattern, in.ConfidenceThreshold, in.Priority, in.TransferTo, in.TransferToSkillID,
		in.MaxDurationSec, in.OverflowCheckLLM, in.Enabled).Scan(&newVersion)
	if err != nil {
		return nil, fmt.Errorf("update skill: %w", err)
	}

	skill, err := scanSkill(tx.QueryRow(ctx, `SELECT `+skillColumns+` FROM skills WHERE skill_id = $1`, skillID))
	if err != nil {
		return nil, fmt.Errorf("read updated skill: %w", err)
	}
	if changeLog == "" {
		changeLog = "saved"
	}
	if err := insertVersion(ctx, tx, skill, newVersion, changeLog, "save", operator); err != nil {
		return nil, err
	}
	if err := tx.Commit(ctx); err != nil {
		return nil, fmt.Errorf("commit: %w", err)
	}
	return skill, nil
}

// RollbackSkill 回滚到指定版本：用旧快照覆盖业务字段，version+1，写新快照（文档 §6.2 / §6.5）。
// 不覆盖：skill_id / tenant_id / version / created_at / created_by / updated_at / origin / enabled。
func RollbackSkill(ctx context.Context, pool *pgxpool.Pool, tenantID, skillID string, versionNo int64, operator int64) (*Skill, error) {
	if pool == nil {
		return nil, fmt.Errorf("pg pool not configured")
	}
	tx, err := pool.Begin(ctx)
	if err != nil {
		return nil, fmt.Errorf("begin: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	var cur int64
	err = tx.QueryRow(ctx, `SELECT version FROM skills WHERE skill_id=$1 AND tenant_id=$2 FOR UPDATE`, skillID, tenantID).Scan(&cur)
	if err != nil {
		if isNoRows(err) {
			return nil, bizErr("forbidden", "平台级或其他租户的技能不可回滚")
		}
		return nil, fmt.Errorf("lock skill: %w", err)
	}

	var snapRaw []byte
	err = tx.QueryRow(ctx, `SELECT snapshot FROM skill_versions WHERE skill_id=$1 AND version_no=$2`, skillID, versionNo).Scan(&snapRaw)
	if err != nil {
		if isNoRows(err) {
			return nil, bizErr("not_found", fmt.Sprintf("版本 v%d 不存在", versionNo))
		}
		return nil, fmt.Errorf("read snapshot: %w", err)
	}
	var snap Skill
	if err := json.Unmarshal(snapRaw, &snap); err != nil {
		return nil, fmt.Errorf("decode snapshot: %w", err)
	}

	// 只覆盖业务字段；enabled 保留当前状态（审计 N8：避免回滚把停用技能误启用）
	var newVersion int64
	err = tx.QueryRow(ctx, `
UPDATE skills SET name=$3, display_name=$4, description=$5, category=$6, system_prompt=$7,
	trigger_words=$8, trigger_pattern=$9, confidence_threshold=$10, priority=$11, transfer_to=$12,
	transfer_to_skill_id=$13, max_duration_sec=$14, overflow_check_llm=$15,
	version = version + 1, updated_at = NOW()
WHERE skill_id=$1 AND tenant_id=$2
RETURNING version`,
		skillID, tenantID, snap.Name, snap.DisplayName, snap.Description, snap.Category, snap.SystemPrompt,
		snap.TriggerWords, snap.TriggerPattern, snap.ConfidenceThreshold, snap.Priority, snap.TransferTo,
		snap.TransferToSkillID, snap.MaxDurationSec, snap.OverflowCheckLLM).Scan(&newVersion)
	if err != nil {
		return nil, fmt.Errorf("rollback update: %w", err)
	}

	skill, err := scanSkill(tx.QueryRow(ctx, `SELECT `+skillColumns+` FROM skills WHERE skill_id = $1`, skillID))
	if err != nil {
		return nil, fmt.Errorf("read rolled back skill: %w", err)
	}
	op := ""
	if operator > 0 {
		op = fmt.Sprintf(" by user:%d", operator)
	}
	if err := insertVersion(ctx, tx, skill, newVersion, fmt.Sprintf("rollback to v%d%s", versionNo, op), "rollback", operator); err != nil {
		return nil, err
	}
	if err := tx.Commit(ctx); err != nil {
		return nil, fmt.Errorf("commit: %w", err)
	}
	return skill, nil
}

// CopySkill 复制为租户级副本（文档 §6.4）：源可为平台级或本租户技能。
// 新技能 version=1、origin='manual'、enabled=false，同事务写 v1 快照。
func CopySkill(ctx context.Context, pool *pgxpool.Pool, tenantID, srcSkillID string, operator int64) (*Skill, error) {
	src, err := GetSkillVisible(ctx, pool, tenantID, srcSkillID)
	if err != nil {
		return nil, err
	}
	in := SkillInput{
		Name:                src.Name,
		DisplayName:         src.DisplayName,
		Description:         src.Description,
		Category:            src.Category,
		SystemPrompt:        src.SystemPrompt,
		TriggerWords:        src.TriggerWords,
		TriggerPattern:      src.TriggerPattern,
		ConfidenceThreshold: src.ConfidenceThreshold,
		Priority:            src.Priority,
		TransferTo:          src.TransferTo,
		TransferToSkillID:   src.TransferToSkillID,
		MaxDurationSec:      src.MaxDurationSec,
		OverflowCheckLLM:    src.OverflowCheckLLM,
		Enabled:             false, // 副本默认停用，人工确认后再启用
	}
	if in.DisplayName != nil {
		v := *in.DisplayName + "（副本）"
		in.DisplayName = &v
	} else {
		v := src.Name + "（副本）"
		in.DisplayName = &v
	}
	return CreateSkill(ctx, pool, tenantID, in, "manual", operator)
}

// DeleteSkill 删除技能：先做三类引用检查（文档 §9.3），无引用才删。
func DeleteSkill(ctx context.Context, pool *pgxpool.Pool, tenantID, skillID string) error {
	if pool == nil {
		return fmt.Errorf("pg pool not configured")
	}
	scenarios, skills, err := SkillRefs(ctx, pool, tenantID, skillID)
	if err != nil {
		return err
	}
	if len(scenarios) > 0 {
		return bizErr("conflict", fmt.Sprintf("被场景 %s 引用，请先解绑", strings.Join(scenarios, ", ")))
	}
	if len(skills) > 0 {
		return bizErr("conflict", fmt.Sprintf("被技能 %s 作为溢出去向引用", strings.Join(skills, ", ")))
	}
	tag, err := pool.Exec(ctx, `DELETE FROM skills WHERE skill_id=$1 AND tenant_id=$2`, skillID, tenantID)
	if err != nil {
		return fmt.Errorf("delete skill: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return bizErr("forbidden", "平台级或其他租户的技能不可删除")
	}
	return nil
}

// SkillRefs 返回引用该技能的场景 id 与其他技能 id（文档 §9.3）。
func SkillRefs(ctx context.Context, pool *pgxpool.Pool, tenantID, skillID string) (scenarios, skills []string, err error) {
	rows, err := pool.Query(ctx, `
SELECT scenario_id FROM scenarios
 WHERE tenant_id = $1
   AND (skills @> to_jsonb(ARRAY[$2]::text[]) OR default_skill_id = $2
        OR fallback_skill_id = $2 OR end_skill_id = $2)`, tenantID, skillID)
	if err != nil {
		return nil, nil, fmt.Errorf("check scenario refs: %w", err)
	}
	for rows.Next() {
		var sid string
		if err := rows.Scan(&sid); err != nil {
			rows.Close()
			return nil, nil, err
		}
		scenarios = append(scenarios, sid)
	}
	rows.Close()

	// 转接引用包含平台级技能（审计 S5）
	rows, err = pool.Query(ctx, `
SELECT skill_id FROM skills
 WHERE transfer_to_skill_id = $1 AND (tenant_id = $2 OR tenant_id IS NULL)`, skillID, tenantID)
	if err != nil {
		return nil, nil, fmt.Errorf("check skill refs: %w", err)
	}
	for rows.Next() {
		var sid string
		if err := rows.Scan(&sid); err != nil {
			rows.Close()
			return nil, nil, err
		}
		skills = append(skills, sid)
	}
	rows.Close()
	return scenarios, skills, nil
}

// GetSkill 读取本租户技能（不含平台级）。
func GetSkill(ctx context.Context, pool *pgxpool.Pool, tenantID, skillID string) (*Skill, error) {
	row := pool.QueryRow(ctx, `SELECT `+skillColumns+` FROM skills WHERE skill_id=$1 AND tenant_id=$2`, skillID, tenantID)
	return scanSkill(row)
}

// GetSkillVisible 读取租户可见技能（本租户 + 平台级）。
func GetSkillVisible(ctx context.Context, pool *pgxpool.Pool, tenantID, skillID string) (*Skill, error) {
	row := pool.QueryRow(ctx, `SELECT `+skillColumns+` FROM skills
		WHERE skill_id=$1 AND (tenant_id=$2 OR tenant_id IS NULL)`, skillID, tenantID)
	s, err := scanSkill(row)
	if err != nil {
		if err == ErrNotFound {
			return nil, bizErr("not_found", "技能不存在或不可见")
		}
		return nil, err
	}
	return s, nil
}

// ListSkills 列出租户可见技能（本租户 + 平台级；管理界面用，含停用）。
func ListSkills(ctx context.Context, pool *pgxpool.Pool, tenantID string) ([]Skill, error) {
	rows, err := pool.Query(ctx, `SELECT `+skillColumns+` FROM skills
		WHERE tenant_id=$1 OR tenant_id IS NULL
		ORDER BY priority DESC, skill_id ASC`, tenantID)
	if err != nil {
		return nil, fmt.Errorf("list skills: %w", err)
	}
	defer rows.Close()
	return collectSkills(rows)
}

// LoadRuntimeSkills 运行时加载：仅启用技能，含平台级（文档 §3.3.2 F1）。
func LoadRuntimeSkills(ctx context.Context, pool *pgxpool.Pool, tenantID string) ([]Skill, error) {
	rows, err := pool.Query(ctx, `SELECT `+skillColumns+` FROM skills
		WHERE enabled = TRUE AND (tenant_id=$1 OR tenant_id IS NULL)
		ORDER BY priority DESC, skill_id ASC`, tenantID)
	if err != nil {
		return nil, fmt.Errorf("load runtime skills: %w", err)
	}
	defer rows.Close()
	return collectSkills(rows)
}

func collectSkills(rows pgx.Rows) ([]Skill, error) {
	var out []Skill
	for rows.Next() {
		s, err := scanSkill(rows)
		if err != nil {
			return nil, err
		}
		out = append(out, *s)
	}
	return out, rows.Err()
}

// ListSkillVersions 列出版本（新→旧，限制条数）。
func ListSkillVersions(ctx context.Context, pool *pgxpool.Pool, skillID string, limit int) ([]SkillVersion, error) {
	if limit <= 0 || limit > MaxSkillVersions {
		limit = MaxSkillVersions
	}
	rows, err := pool.Query(ctx, `
SELECT version_id, skill_id, version_no, snapshot, change_log, change_type, created_by, created_at
  FROM skill_versions WHERE skill_id=$1 ORDER BY version_no DESC LIMIT $2`, skillID, limit)
	if err != nil {
		return nil, fmt.Errorf("list skill versions: %w", err)
	}
	defer rows.Close()
	var out []SkillVersion
	for rows.Next() {
		var v SkillVersion
		if err := rows.Scan(&v.VersionID, &v.SkillID, &v.VersionNo, &v.Snapshot, &v.ChangeLog, &v.ChangeType, &v.CreatedBy, &v.CreatedAt); err != nil {
			return nil, err
		}
		out = append(out, v)
	}
	return out, rows.Err()
}

// GetSkillVersion 取单个版本快照。
func GetSkillVersion(ctx context.Context, pool *pgxpool.Pool, skillID string, versionNo int64) (*SkillVersion, error) {
	var v SkillVersion
	err := pool.QueryRow(ctx, `
SELECT version_id, skill_id, version_no, snapshot, change_log, change_type, created_by, created_at
  FROM skill_versions WHERE skill_id=$1 AND version_no=$2`, skillID, versionNo).
		Scan(&v.VersionID, &v.SkillID, &v.VersionNo, &v.Snapshot, &v.ChangeLog, &v.ChangeType, &v.CreatedBy, &v.CreatedAt)
	if err != nil {
		if isNoRows(err) {
			return nil, bizErr("not_found", "版本不存在")
		}
		return nil, fmt.Errorf("get skill version: %w", err)
	}
	return &v, nil
}
