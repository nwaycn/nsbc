// scenario_repo.go — 场景绑定业务仓储（bind/unbind 原子端点 + 场景保存三路 diff + 乐观锁）。
//
// 文档依据：AI智能技能与知识库管理.md §10（P0 必须实现 bind/unbind，审计 N3）。
//
// 为什么不用通用 CRUD：通用 CRUD 无 AfterUpdate 钩子（已核验），走 /db/scenarios
// 既不会 bump tenant_cfg_version 也不会触发运行期重载，并发绑定还会丢更新。
package pg

import (
	"context"
	"encoding/json"
	"fmt"
	"sort"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// ScenarioBindings 场景的运行期绑定（F2：运行时消费的字段全集）。
type ScenarioBindings struct {
	ScenarioID      string   `json:"scenario_id"`
	Skills          []string `json:"skills"`
	DefaultSkillID  string   `json:"default_skill_id"`
	FallbackSkillID string   `json:"fallback_skill_id"`
	EndSkillID      string   `json:"end_skill_id"`
	KnowledgeBaseID string   `json:"knowledge_base_id"`
	Enabled         bool     `json:"enabled"`
}

// LoadScenarioBindings 加载租户全部场景的绑定关系（运行时 F2 / 列表展示）。
func LoadScenarioBindings(ctx context.Context, pool *pgxpool.Pool, tenantID string) (map[string]ScenarioBindings, error) {
	rows, err := pool.Query(ctx, `
SELECT scenario_id, COALESCE(skills, '[]'::jsonb), default_skill_id, fallback_skill_id,
       end_skill_id, knowledge_base_id, enabled
  FROM scenarios WHERE tenant_id = $1`, tenantID)
	if err != nil {
		return nil, fmt.Errorf("load scenario bindings: %w", err)
	}
	defer rows.Close()

	out := make(map[string]ScenarioBindings)
	for rows.Next() {
		var (
			b        ScenarioBindings
			raw      []byte
			def      *string
			fallback *string
			end      *string
			kb       *string
		)
		if err := rows.Scan(&b.ScenarioID, &raw, &def, &fallback, &end, &kb, &b.Enabled); err != nil {
			return nil, err
		}
		b.Skills = decodeSkillIDArray(raw)
		if def != nil {
			b.DefaultSkillID = *def
		}
		if fallback != nil {
			b.FallbackSkillID = *fallback
		}
		if end != nil {
			b.EndSkillID = *end
		}
		if kb != nil {
			b.KnowledgeBaseID = *kb
		}
		out[b.ScenarioID] = b
	}
	return out, rows.Err()
}

// decodeSkillIDArray 兼容两种历史写法：["sk-1","sk-2"] 与 [{"skill_id":"sk-1"}]
func decodeSkillIDArray(raw []byte) []string {
	if len(raw) == 0 {
		return nil
	}
	var arr []any
	if err := json.Unmarshal(raw, &arr); err != nil {
		return nil
	}
	out := make([]string, 0, len(arr))
	for _, item := range arr {
		switch v := item.(type) {
		case string:
			if v != "" {
				out = append(out, v)
			}
		case map[string]any:
			if id, ok := v["skill_id"].(string); ok && id != "" {
				out = append(out, id)
			}
		}
	}
	return out
}

// loadScenarioSkillsForUpdate 事务内读取并锁住场景的 skills。
func loadScenarioSkillsForUpdate(ctx context.Context, tx pgx.Tx, tenantID, scenarioID string) ([]string, error) {
	var raw []byte
	err := tx.QueryRow(ctx, `
SELECT COALESCE(skills, '[]'::jsonb) FROM scenarios
 WHERE scenario_id=$1 AND tenant_id=$2 FOR UPDATE`, scenarioID, tenantID).Scan(&raw)
	if err != nil {
		if isNoRows(err) {
			return nil, bizErr("not_found", "场景不存在")
		}
		return nil, fmt.Errorf("lock scenario: %w", err)
	}
	return decodeSkillIDArray(raw), nil
}

func saveScenarioSkills(ctx context.Context, tx pgx.Tx, tenantID, scenarioID string, ids []string) error {
	if ids == nil {
		ids = []string{}
	}
	raw, err := json.Marshal(ids)
	if err != nil {
		return err
	}
	_, err = tx.Exec(ctx, `UPDATE scenarios SET skills=$3::jsonb, updated_at=NOW()
		WHERE scenario_id=$1 AND tenant_id=$2`, scenarioID, tenantID, string(raw))
	if err != nil {
		return fmt.Errorf("save scenario skills: %w", err)
	}
	return nil
}

// ensureSkillVisible 校验技能属于本租户或为平台级（越权 403）。
func ensureSkillVisible(ctx context.Context, q interface {
	QueryRow(ctx context.Context, sql string, args ...any) pgx.Row
}, tenantID, skillID string) error {
	var exists bool
	err := q.QueryRow(ctx, `SELECT EXISTS(SELECT 1 FROM skills WHERE skill_id=$1 AND (tenant_id=$2 OR tenant_id IS NULL))`,
		skillID, tenantID).Scan(&exists)
	if err != nil {
		return fmt.Errorf("check skill: %w", err)
	}
	if !exists {
		return bizErr("forbidden", "技能不存在或不属于当前租户")
	}
	return nil
}

// BindSkill 原子追加绑定（幂等；上限 5）。
func BindSkill(ctx context.Context, pool *pgxpool.Pool, tenantID, scenarioID, skillID string) ([]string, error) {
	if strings.TrimSpace(skillID) == "" {
		return nil, bizErr("invalid", "skill_id 不能为空")
	}
	if err := ensureSkillVisible(ctx, pool, tenantID, skillID); err != nil {
		return nil, err
	}
	tx, err := pool.Begin(ctx)
	if err != nil {
		return nil, fmt.Errorf("begin: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	ids, err := loadScenarioSkillsForUpdate(ctx, tx, tenantID, scenarioID)
	if err != nil {
		return nil, err
	}
	for _, id := range ids {
		if id == skillID {
			return ids, tx.Commit(ctx) // 幂等：已绑定直接返回
		}
	}
	if len(ids) >= MaxSkillsPerScenario {
		return nil, bizErr("conflict", fmt.Sprintf("分支技能最多 %d 个，请先解绑", MaxSkillsPerScenario))
	}
	ids = append(ids, skillID)
	if err := saveScenarioSkills(ctx, tx, tenantID, scenarioID, ids); err != nil {
		return nil, err
	}
	if err := tx.Commit(ctx); err != nil {
		return nil, fmt.Errorf("commit: %w", err)
	}
	return ids, nil
}

// UnbindSkill 原子移除绑定（幂等）。
func UnbindSkill(ctx context.Context, pool *pgxpool.Pool, tenantID, scenarioID, skillID string) ([]string, error) {
	tx, err := pool.Begin(ctx)
	if err != nil {
		return nil, fmt.Errorf("begin: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	ids, err := loadScenarioSkillsForUpdate(ctx, tx, tenantID, scenarioID)
	if err != nil {
		return nil, err
	}
	out := make([]string, 0, len(ids))
	for _, id := range ids {
		if id != skillID {
			out = append(out, id)
		}
	}
	if err := saveScenarioSkills(ctx, tx, tenantID, scenarioID, out); err != nil {
		return nil, err
	}
	if err := tx.Commit(ctx); err != nil {
		return nil, fmt.Errorf("commit: %w", err)
	}
	return out, nil
}

// BindRole 写 default / fallback / end 单值列；skillID 为空则置 NULL（文档 §10 bind-role）。
func BindRole(ctx context.Context, pool *pgxpool.Pool, tenantID, scenarioID, role, skillID string) error {
	var col string
	switch role {
	case "default":
		col = "default_skill_id"
	case "fallback":
		col = "fallback_skill_id"
	case "end":
		col = "end_skill_id"
	default:
		return bizErr("invalid", "role 仅支持 default | fallback | end")
	}
	if skillID != "" {
		if err := ensureSkillVisible(ctx, pool, tenantID, skillID); err != nil {
			return err
		}
	}
	tag, err := pool.Exec(ctx, fmt.Sprintf(
		`UPDATE scenarios SET %s = NULLIF($3,''), updated_at=NOW() WHERE scenario_id=$1 AND tenant_id=$2`, col),
		scenarioID, tenantID, skillID)
	if err != nil {
		return fmt.Errorf("bind role: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return bizErr("not_found", "场景不存在")
	}
	return nil
}

// scenarioPatchFields 场景保存允许的字段白名单（skills 单独按三路 diff 处理）
var scenarioPatchFields = []string{
	"name", "display_name", "description", "kind", "mode", "greeting",
	"default_skill_id", "fallback_skill_id", "end_skill_id", "knowledge_base_id",
	"silence_timeout_sec", "max_turns", "biz_category", "biz_grade", "flow_template_id",
	"enabled", "safety_config", "default_line_group",
}

// ScenarioSaveInput 场景保存业务端点的入参。
type ScenarioSaveInput struct {
	Patches map[string]any
	// BaseSkills 抽屉打开时的 skills 快照；为空时退化为「当前值」作为基线（兼容旧前端）
	BaseSkills []string
	// BaseUpdatedAt 乐观锁：不一致则 409（文档 §10 / 审计 S5）
	BaseUpdatedAt string
}

// SaveScenario 场景保存：三路 diff（skills）+ 乐观锁 + 归属校验。
func SaveScenario(ctx context.Context, pool *pgxpool.Pool, tenantID, scenarioID string, in ScenarioSaveInput) (*Scenario, error) {
	tx, err := pool.Begin(ctx)
	if err != nil {
		return nil, fmt.Errorf("begin: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	var (
		curSkills  []string
		curUpdated time.Time
		raw        []byte
	)
	err = tx.QueryRow(ctx, `SELECT COALESCE(skills,'[]'::jsonb), updated_at FROM scenarios
		WHERE scenario_id=$1 AND tenant_id=$2 FOR UPDATE`, scenarioID, tenantID).Scan(&raw, &curUpdated)
	if err != nil {
		if isNoRows(err) {
			return nil, bizErr("not_found", "场景不存在")
		}
		return nil, fmt.Errorf("lock scenario: %w", err)
	}
	curSkills = decodeSkillIDArray(raw)

	// 乐观锁：提交携带 scenario_updated_at，不一致 409（避免覆盖并发修改）
	if in.BaseUpdatedAt != "" {
		base, perr := time.Parse(time.RFC3339Nano, in.BaseUpdatedAt)
		if perr == nil && !base.Equal(curUpdated.UTC()) && !base.Equal(curUpdated) {
			return nil, bizErr("conflict", "场景已被他人修改，请刷新后重试")
		}
	}

	// 三路 diff：toAdd = 提交 - base，toRemove = base - 提交
	var sets []string
	var args []any
	add := func(expr string, val any) {
		args = append(args, val)
		sets = append(sets, fmt.Sprintf(expr, len(args)+2)) // $1/$2 是 scenario_id / tenant_id
	}

	if target, ok := in.Patches["skills"]; ok {
		targetIDs := toStringSlice(target)
		base := in.BaseSkills
		if base == nil {
			base = curSkills
		} else if !sameStringSet(base, curSkills) {
			return nil, bizErr("conflict", "场景绑定已被他人修改，请刷新后重试")
		}
		cur := append([]string{}, curSkills...)
		for _, id := range base {
			if !containsStr(targetIDs, id) {
				cur = removeStr(cur, id)
			}
		}
		for _, id := range targetIDs {
			if !containsStr(base, id) && !containsStr(cur, id) {
				if len(cur) >= MaxSkillsPerScenario {
					return nil, bizErr("conflict", fmt.Sprintf("分支技能最多 %d 个", MaxSkillsPerScenario))
				}
				cur = append(cur, id)
			}
		}
		curSkills = cur
	}

	for _, field := range scenarioPatchFields {
		v, ok := in.Patches[field]
		if !ok {
			continue
		}
		switch field {
		case "default_skill_id", "fallback_skill_id", "end_skill_id":
			if s := asStringPtr(v); s != nil && *s != "" {
				if err := ensureSkillVisible(ctx, tx, tenantID, *s); err != nil {
					return nil, err
				}
			}
			add(field+" = $%d", v)
		case "knowledge_base_id":
			if s := asStringPtr(v); s != nil && *s != "" {
				var ok bool
				if err := tx.QueryRow(ctx, `SELECT EXISTS(SELECT 1 FROM knowledge_bases WHERE kb_id=$1 AND tenant_id=$2)`,
					*s, tenantID).Scan(&ok); err != nil {
					return nil, fmt.Errorf("check kb: %w", err)
				}
				if !ok {
					return nil, bizErr("forbidden", "知识库不存在或不属于当前租户")
				}
			}
			add(field+" = $%d", v)
		case "safety_config":
			raw, err := json.Marshal(v)
			if err != nil {
				return nil, bizErr("invalid", "safety_config 格式非法")
			}
			add(field+" = $%d::jsonb", string(raw))
		case "silence_timeout_sec", "max_turns", "flow_template_id":
			add(field+" = $%d", toInt64(v))
		case "enabled":
			add(field+" = $%d", toBool(v))
		default:
			add(field+" = $%d", v)
		}
	}

	skillsRaw, err := json.Marshal(curSkills)
	if err != nil {
		return nil, err
	}
	args = append(args, string(skillsRaw))
	sets = append(sets, fmt.Sprintf("skills = $%d::jsonb", len(args)+2))

	sql := fmt.Sprintf(`UPDATE scenarios SET %s, updated_at = NOW()
		WHERE scenario_id = $1 AND tenant_id = $2`, strings.Join(sets, ", "))
	if _, err := tx.Exec(ctx, sql, append([]any{scenarioID, tenantID}, args...)...); err != nil {
		return nil, fmt.Errorf("update scenario: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return nil, fmt.Errorf("commit: %w", err)
	}

	repo := NewRepo[Scenario](pool, AllTableMetas()["scenarios"])
	sc, err := repo.Get(ctx, scenarioID, tenantID)
	if err != nil {
		return nil, fmt.Errorf("reload scenario: %w", err)
	}
	return sc, nil
}

// ===== 小工具（避免引入第三方切片库） =====

func toStringSlice(v any) []string {
	switch t := v.(type) {
	case []string:
		return t
	case []any:
		out := make([]string, 0, len(t))
		for _, it := range t {
			if s, ok := it.(string); ok && s != "" {
				out = append(out, s)
			}
		}
		return out
	}
	return nil
}

func asStringPtr(v any) *string {
	if v == nil {
		return nil
	}
	if s, ok := v.(string); ok {
		return &s
	}
	return nil
}

func toInt64(v any) any {
	switch t := v.(type) {
	case float64:
		return int64(t)
	case int:
		return int64(t)
	case int64:
		return t
	case json.Number:
		if n, err := t.Int64(); err == nil {
			return n
		}
	}
	return v
}

func toBool(v any) any {
	if b, ok := v.(bool); ok {
		return b
	}
	return v
}

func containsStr(list []string, s string) bool {
	for _, it := range list {
		if it == s {
			return true
		}
	}
	return false
}

func removeStr(list []string, s string) []string {
	out := make([]string, 0, len(list))
	for _, it := range list {
		if it != s {
			out = append(out, it)
		}
	}
	return out
}

func sameStringSet(a, b []string) bool {
	if len(a) != len(b) {
		return false
	}
	x := append([]string{}, a...)
	y := append([]string{}, b...)
	sort.Strings(x)
	sort.Strings(y)
	for i := range x {
		if x[i] != y[i] {
			return false
		}
	}
	return true
}
