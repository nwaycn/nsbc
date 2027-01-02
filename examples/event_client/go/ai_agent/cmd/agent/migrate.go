// migrate.go — YAML 技能一次性迁移到 PG（§3.3.6 策略乙：废弃 YAML 技能段）。
//
// 设计要点（文档 §3.3.6）：
//   - 幂等：seed_state 写 yaml_skill_migrated=v1，只跑一次
//   - 多实例安全：pg_advisory_lock 串行化，拿不到锁直接跳过
//   - PG 已有非空值不覆盖（COALESCE / ON CONFLICT DO NOTHING）
//   - 迁移前备份 tenant/*.yaml 到 _backup_<ts>/
//   - 失败只告警，回退读 YAML（AGENT_SKILL_SOURCE=yaml），不让技能全丢
package main

import (
	"context"
	"encoding/json"
	"fmt"
	"log/slog"
	"os"
	"path/filepath"
	"sort"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/tenant"
)

const yamlSkillSeedKey = "yaml_skill_migrated"

// migrateYamlSkills 把 tenant/<tid>.yaml 的技能段 UPSERT 进 PG，并回填场景绑定。
func migrateYamlSkills(ctx context.Context, pool *pgxpool.Pool, tm *tenant.TenantManager, configDir string) error {
	if pool == nil || tm == nil {
		return nil
	}
	if v, err := pg.SeedVersion(ctx, pool, yamlSkillSeedKey); err == nil && v >= 1 {
		slog.Info("yaml skill migration already done, skip", "seed", yamlSkillSeedKey, "version", v)
		return nil
	}

	// 多实例串行化：拿不到锁说明别的实例正在迁，直接跳过
	conn, err := pool.Acquire(ctx)
	if err != nil {
		return fmt.Errorf("acquire conn: %w", err)
	}
	defer conn.Release()
	var locked bool
	if err := conn.QueryRow(ctx, `SELECT pg_try_advisory_lock(hashtext($1))`, yamlSkillSeedKey).Scan(&locked); err != nil {
		return fmt.Errorf("advisory lock: %w", err)
	}
	if !locked {
		slog.Info("yaml skill migration locked by another instance, skip")
		return nil
	}
	defer func() {
		_, _ = conn.Exec(context.Background(), `SELECT pg_advisory_unlock(hashtext($1))`, yamlSkillSeedKey)
	}()

	// 拿到锁后再检查一次（前一个实例可能刚做完）
	if v, err := pg.SeedVersion(ctx, pool, yamlSkillSeedKey); err == nil && v >= 1 {
		return nil
	}

	backupYamlConfig(configDir)

	skillCount, scenarioCount := 0, 0
	for _, tid := range tm.ListTenantIDs() {
		cfg := tm.GetConfig(tid)
		if cfg == nil {
			continue
		}
		for sid, sc := range cfg.Scenarios {
			bindingIDs := make([]string, 0, len(sc.Skills))
			for key, sk := range sc.Skills {
				// YAML 以 map key 作技能 id；SkillConfig.SkillID 可能为空，必须回退用 key
				skillID := sk.SkillID
				if skillID == "" {
					skillID = key
				}
				if skillID == "" {
					slog.Warn("yaml skill has empty id, skipped", "tenant", tid, "scenario", sid)
					continue
				}
				bindingIDs = append(bindingIDs, skillID)
				if err := upsertYamlSkill(ctx, pool, tid, skillID, sk); err != nil {
					slog.Warn("yaml skill upsert failed", "tenant", tid, "skill", skillID, "err", err)
					continue
				}
				skillCount++
			}
			if err := backfillScenario(ctx, pool, tid, sid, sc, bindingIDs); err != nil {
				slog.Warn("yaml scenario backfill failed", "tenant", tid, "scenario", sid, "err", err)
				continue
			}
			scenarioCount++
		}
	}

	if err := pg.SetSeedVersion(ctx, pool, yamlSkillSeedKey, 1); err != nil {
		return fmt.Errorf("write seed state: %w", err)
	}
	slog.Info("yaml skill migration done", "skills", skillCount, "scenarios", scenarioCount)
	return nil
}

// upsertYamlSkill 按 skill_id 幂等插入（已存在不覆盖，保护控制台已改内容）。
func upsertYamlSkill(ctx context.Context, pool *pgxpool.Pool, tenantID, skillID string, sk tenant.SkillConfig) error {
	words := sk.TriggerWords
	if words == nil {
		words = []string{}
	}
	threshold := sk.ConfidenceThreshold
	if threshold <= 0 {
		threshold = 0.6
	}
	display := sk.Name
	if display == "" {
		display = skillID
	}
	_, err := pool.Exec(ctx, `
INSERT INTO skills (skill_id, tenant_id, name, display_name, system_prompt, trigger_words,
	confidence_threshold, overflow_check_llm, transfer_to, enabled, version, origin)
VALUES ($1,$2,$3,$4,$5,$6,$7,$8,NULLIF($9,''),TRUE,1,'manual')
ON CONFLICT (skill_id) DO NOTHING`,
		skillID, tenantID, display, display, sk.SystemPrompt, words,
		threshold, sk.OverflowCheckLLM, sk.TransferTo)
	return err
}

// backfillScenario 回填场景绑定：PG 已有非空值不覆盖。
func backfillScenario(ctx context.Context, pool *pgxpool.Pool, tenantID, scenarioID string,
	sc tenant.ScenarioConfig, bindingIDs []string) error {
	// skills 数组仅在 PG 为空时用 YAML 的绑定填充（保持「PG 为准」）
	if len(bindingIDs) > 0 {
		sort.Strings(bindingIDs)
		raw, err := json.Marshal(bindingIDs)
		if err != nil {
			return err
		}
		if _, err := pool.Exec(ctx, `
UPDATE scenarios SET skills = $2::jsonb
 WHERE scenario_id=$1 AND tenant_id=$3
   AND (skills IS NULL OR jsonb_array_length(skills) = 0)`,
			scenarioID, string(raw), tenantID); err != nil {
			return err
		}
	}
	_, err := pool.Exec(ctx, `
UPDATE scenarios SET
	fallback_skill_id = COALESCE(fallback_skill_id, NULLIF($2,'')),
	knowledge_base_id = COALESCE(knowledge_base_id, NULLIF($3,''))
 WHERE scenario_id=$1 AND tenant_id=$4`,
		scenarioID, sc.FallbackSkillID, sc.KnowledgeBaseID, tenantID)
	return err
}

// backupYamlConfig 迁移前备份 YAML（失败不影响迁移，只告警）。
func backupYamlConfig(configDir string) {
	if configDir == "" {
		return
	}
	entries, err := os.ReadDir(configDir)
	if err != nil {
		slog.Warn("yaml backup skipped: read dir failed", "dir", configDir, "err", err)
		return
	}
	dir := filepath.Join(configDir, "_backup_"+time.Now().Format("20060102_150405"))
	copied := 0
	for _, e := range entries {
		if e.IsDir() || filepath.Ext(e.Name()) != ".yaml" {
			continue
		}
		data, err := os.ReadFile(filepath.Join(configDir, e.Name()))
		if err != nil {
			continue
		}
		if err := os.MkdirAll(dir, 0o755); err != nil {
			slog.Warn("yaml backup mkdir failed", "dir", dir, "err", err)
			return
		}
		if err := os.WriteFile(filepath.Join(dir, e.Name()), data, 0o644); err != nil {
			slog.Warn("yaml backup write failed", "file", e.Name(), "err", err)
			continue
		}
		copied++
	}
	if copied > 0 {
		slog.Info("yaml backup done", "dir", dir, "files", copied)
	}
}
