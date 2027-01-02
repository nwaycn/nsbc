// runtime_deps.go — 运行期租户依赖（技能 / 场景绑定 / RAG）从 PG 加载 + 热重载。
//
// 文档依据：AI智能技能与知识库管理.md §3.3.2（F1/F2）、§3.3.3（F3）、§3.3.5（F5 缓存失效）。
//
// 断链修复前：运行时读 tenant/<tid>.yaml 的技能段，控制台改 PG 不生效。
// 修复后：运行时与��制台统一读 PG；技能保存后由 admin 调用 Reload 近实时替换内存。
package main

import (
	"context"
	"log/slog"
	"sync"

	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/boundary"
	"event_client/ai_agent/internal/intent"
	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/tenant"
)

// tenantDeps 单租户运行期依赖（不可变快照：重载时整体替换，读路径无锁）。
type tenantDeps struct {
	skills           map[string]tenant.SkillConfig  // skill_id → SkillConfig（SkillSystemPrompt 用）
	skillList        []intent.SkillDef              // 租户级全量技能（场景未绑定时兜底）
	scenarioRouters  map[string]*intent.SkillRouter // scenario_id → 只含该场景绑定技能的路由器
	scenarioDefaults map[string]string              // scenario_id → default_skill_id
	scenarioKB       map[string]string              // scenario_id → knowledge_base_id（RAG 来源）
	boundaryChecker  *boundary.BoundaryChecker
	safetyCfg        boundary.SafetyConfig
}

// SkillRouterFor 返回场景级路由器；未绑定技能时返回 nil（调用方退回租户级全量）。
func (td *tenantDeps) SkillRouterFor(scenarioID string) *intent.SkillRouter {
	if td == nil || scenarioID == "" {
		return nil
	}
	return td.scenarioRouters[scenarioID]
}

// DefaultSkillFor 返回场景 default_skill_id。
func (td *tenantDeps) DefaultSkillFor(scenarioID string) string {
	if td == nil {
		return ""
	}
	return td.scenarioDefaults[scenarioID]
}

// KBFor 返回场景关联的知识库 id。
func (td *tenantDeps) KBFor(scenarioID string) string {
	if td == nil {
		return ""
	}
	return td.scenarioKB[scenarioID]
}

// depStore 多租户依赖表 + 热重载入口。
type depStore struct {
	mu   sync.RWMutex
	deps map[string]*tenantDeps

	pool *pgxpool.Pool
	tm   *tenant.TenantManager

	// skillSource pg（默认，读 PG）| yaml（回退期读 YAML 技能段，§3.3.6）
	skillSource string

	// boundaryFactory 构造租户级边界检查器（依赖 LLM，由 main 注入）
	boundaryFactory func(cfg *tenant.TenantConfig) (*boundary.BoundaryChecker, boundary.SafetyConfig)
}

func newDepStore(pool *pgxpool.Pool, tm *tenant.TenantManager, source string,
	factory func(cfg *tenant.TenantConfig) (*boundary.BoundaryChecker, boundary.SafetyConfig)) *depStore {
	if source == "" {
		source = "pg"
	}
	return &depStore{
		deps:            make(map[string]*tenantDeps),
		pool:            pool,
		tm:              tm,
		skillSource:     source,
		boundaryFactory: factory,
	}
}

// Get 读取租户依赖快照（未加载时退回 default-tenant）。
func (s *depStore) Get(tenantID string) *tenantDeps {
	s.mu.RLock()
	defer s.mu.RUnlock()
	if td, ok := s.deps[tenantID]; ok {
		return td
	}
	if td, ok := s.deps["default-tenant"]; ok {
		return td
	}
	return &tenantDeps{}
}

// Reload 重建单个租户依赖并原子替换。
//
// 失败时保留旧配置继续服务（文档 §3.3.5 重载失败处理：不阻塞通话）。
func (s *depStore) Reload(ctx context.Context, tenantID string) error {
	td, err := s.build(ctx, tenantID)
	if err != nil {
		return err
	}
	s.mu.Lock()
	s.deps[tenantID] = td
	s.mu.Unlock()
	slog.Info("tenant deps reloaded", "tenant", tenantID, "source", s.skillSource,
		"skills", len(td.skills), "scenarios", len(td.scenarioRouters))
	return nil
}

// ReloadAll 全量重载（启动 / 平台级技能变更广播）。
func (s *depStore) ReloadAll(ctx context.Context) {
	for _, tid := range s.tm.ListTenantIDs() {
		if err := s.Reload(ctx, tid); err != nil {
			slog.Error("tenant deps reload failed", "tenant", tid, "err", err)
		}
	}
}

// build 从 PG（或 YAML 回退）构建依赖快照。
func (s *depStore) build(ctx context.Context, tenantID string) (*tenantDeps, error) {
	var cfg *tenant.TenantConfig
	if s.tm != nil {
		cfg = s.tm.GetConfig(tenantID)
	}

	td := &tenantDeps{
		skills:           make(map[string]tenant.SkillConfig),
		scenarioRouters:  make(map[string]*intent.SkillRouter),
		scenarioDefaults: make(map[string]string),
		scenarioKB:       make(map[string]string),
	}

	if cfg != nil && s.boundaryFactory != nil {
		td.boundaryChecker, td.safetyCfg = s.boundaryFactory(cfg)
	}

	// 回退模式：读 YAML 技能段（迁移失败/线上异常时手动切 AGENT_SKILL_SOURCE=yaml）
	if s.skillSource == "yaml" {
		if cfg != nil {
			for _, sc := range cfg.Scenarios {
				for _, sk := range sc.Skills {
					if _, exists := td.skills[sk.SkillID]; exists {
						continue
					}
					td.skills[sk.SkillID] = sk
					td.skillList = append(td.skillList, intent.SkillDef{
						SkillID:          sk.SkillID,
						Name:             sk.Name,
						SystemPrompt:     sk.SystemPrompt,
						TriggerWords:     sk.TriggerWords,
						ConfidenceBoost:  sk.ConfidenceThreshold,
						OverflowCheckLLM: sk.OverflowCheckLLM,
						TransferTo:       sk.TransferTo,
					})
				}
			}
		}
		return td, nil
	}

	// 正常模式：技能 + 场景绑定全部来自 PG
	skills, err := pg.LoadRuntimeSkills(ctx, s.pool, tenantID)
	if err != nil {
		return nil, err
	}
	bindings, err := pg.LoadScenarioBindings(ctx, s.pool, tenantID)
	if err != nil {
		return nil, err
	}

	defs := make(map[string]intent.SkillDef, len(skills))
	for _, sk := range skills {
		sc := tenant.SkillConfig{
			SkillID:             sk.SkillID,
			Name:                sk.Name,
			SystemPrompt:        sk.SystemPrompt,
			TriggerWords:        sk.TriggerWords,
			ConfidenceThreshold: sk.ConfidenceThreshold,
			OverflowCheckLLM:    sk.OverflowCheckLLM,
		}
		if sk.TransferTo != nil {
			sc.TransferTo = *sk.TransferTo
		}
		td.skills[sk.SkillID] = sc

		def := intent.SkillDef{
			SkillID:          sk.SkillID,
			Name:             sk.Name,
			SystemPrompt:     sk.SystemPrompt,
			TriggerWords:     sk.TriggerWords,
			ConfidenceBoost:  sk.ConfidenceThreshold,
			OverflowCheckLLM: sk.OverflowCheckLLM,
			TransferTo:       sc.TransferTo,
		}
		if sk.TriggerPattern != nil {
			def.TriggerPattern = *sk.TriggerPattern
		}
		defs[sk.SkillID] = def
		td.skillList = append(td.skillList, def)
	}

	// 场景绑定：只把「本场景绑定且已启用」的技能装进场景路由器
	for sid, b := range bindings {
		if !b.Enabled {
			continue
		}
		var bound []intent.SkillDef
		for _, id := range b.Skills {
			def, ok := defs[id]
			if !ok {
				// 已绑定但技能被删除/禁用 → 忽略并告警，不阻塞启动（§3.3.2 禁用与失效规则）
				slog.Warn("scenario binds missing/disabled skill, ignored",
					"tenant", tenantID, "scenario", sid, "skill", id)
				continue
			}
			bound = append(bound, def)
		}
		if len(bound) > 0 {
			td.scenarioRouters[sid] = intent.NewSkillRouter(bound, nil)
		}
		if b.DefaultSkillID != "" {
			if _, ok := defs[b.DefaultSkillID]; ok {
				td.scenarioDefaults[sid] = b.DefaultSkillID
			} else {
				// default 指向禁用/已删除技能 → 降级为通用 prompt + 引导转人工（告警）
				slog.Warn("scenario default skill missing/disabled, fallback to generic prompt",
					"tenant", tenantID, "scenario", sid, "skill", b.DefaultSkillID)
			}
		}
		if b.KnowledgeBaseID != "" {
			td.scenarioKB[sid] = b.KnowledgeBaseID
		}
	}

	return td, nil
}
