// inbound.go — 「呼入路由」运行期解析。
//
// 链路：C 侧 dialplan target=local:ai（不再带场景名）→ ai_dialog 在
// AI_SESSION_OPENED 里带上命中的 sip_profile → daemon 记下 backend/profile →
// CALL_ANSWERED 时调本文件 bind()，用 (profile, 被叫号) 在 route_rules 里选场景。
//
// 解析顺序：
//  1. AI_SESSION_OPENED.backend 非空（旧模型 target=local:ai:<name>）→ 按 backend 查
//  2. 按 profile + 被叫号匹配 route_rules.match_re（新模型，号码/入口全在 agent 维护）
//  3. 都没有 → 不覆盖任何字段，Session 走默认租户 + LLM 对话模式
//
// 缓存 30s：页面改完（改模板/改话术/改优先级）后下一通电话内生效。
package main

import (
	"context"
	"log/slog"
	"regexp"
	"sync"
	"time"

	"event_client/ai_agent/internal/flow"
	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/session"
	"event_client/ai_agent/internal/varfetch"
)

// inboundCacheTTL 路由解析结果缓存时长
const inboundCacheTTL = 30 * time.Second

// inboundEntry 一个 route key 的解析结果（缓存单位）
type inboundEntry struct {
	at         time.Time
	tenantID   string
	scenarioID string
	greeting   string
	tree       *pg.FlowTemplateTree
	// llmBinds — 未绑话术流程时的取数声明（scenarios.safety_config.var_fetch）
	llmBinds []varfetch.Bind
}

// inboundRouter 呼入路由运行期解析器
type inboundRouter struct {
	routes *pg.RouteRepo
	flows  *pg.FlowRepo
	vars   *pg.VarFetchRepo // 号码池变量反查（AI话术变量改造.md §5.2）

	mu    sync.Mutex
	cache map[string]inboundEntry
}

func newInboundRouter(routes *pg.RouteRepo, flows *pg.FlowRepo, vars *pg.VarFetchRepo) *inboundRouter {
	return &inboundRouter{routes: routes, flows: flows, vars: vars, cache: make(map[string]inboundEntry)}
}

// resolve backend/profile/to → 租户 / 场景 / 话术树。找不到返回 nil（保持默认行为）。
func (r *inboundRouter) resolve(backend, profile, to string) *inboundEntry {
	key := cacheKey(backend, profile, to)

	r.mu.Lock()
	if e, ok := r.cache[key]; ok && time.Since(e.at) < inboundCacheTTL {
		r.mu.Unlock()
		return &e
	}
	r.mu.Unlock()

	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()

	var (
		tenantID   string
		scenarioID string
		templateID int64
	)

	// 1. 旧模型：dialplan target=local:ai:<backend>
	if backend != "" && backend != "default" {
		rule, err := r.routes.FindEnabledByBackend(ctx, backend)
		if err != nil {
			slog.Warn("inbound route lookup failed", "backend", backend, "err", err)
			return nil
		}
		if rule != nil {
			tenantID, templateID = rule.TenantID, rule.TemplateID
		}
		// backend 本身就是场景 id（backend 留空时 admin 自动填场景 id）
		if tenantID == "" && templateID <= 0 {
			if sc, e := r.flows.ScenarioByID(ctx, backend); e == nil && sc != nil {
				tenantID = sc.TenantID
				scenarioID = sc.ScenarioID
				if sc.FlowTemplateID != nil {
					templateID = *sc.FlowTemplateID
				}
			}
		}
	}

	// 2. 新模型：号码 + 入口全在 ai_agent 配，按 (profile, 被叫号) 匹配 match_re
	if templateID <= 0 && profile != "" && to != "" {
		rules, err := r.routes.ListEnabledByProfile(ctx, profile)
		if err != nil {
			slog.Warn("inbound route list failed", "profile", profile, "err", err)
			return nil
		}
		for i := range rules {
			rule := &rules[i]
			re, reErr := regexp.Compile(rule.MatchRe)
			if reErr != nil {
				continue
			}
			if !re.MatchString(to) {
				continue
			}
			tenantID, templateID = rule.TenantID, rule.TemplateID
			slog.Info("inbound rule matched",
				"profile", profile, "to", to, "route_id", rule.RouteID,
				"match_re", rule.MatchRe, "backend", rule.BackendName)
			break
		}
	}

	if tenantID == "" || templateID <= 0 {
		slog.Warn("inbound backend unresolved — fallback to default tenant",
			"backend", backend, "profile", profile, "to", to)
		return nil
	}

	tree, ferr := r.flows.LoadTree(ctx, tenantID, templateID)
	if ferr != nil {
		slog.Warn("inbound flow load failed",
			"tenant", tenantID, "template", templateID, "err", ferr)
		return nil
	}

	// 场景回填：先按 backend/场景 id，再按模板反查（拿 scenario_id 与 greeting）
	var sc *pg.Scenario
	if backend != "" && backend != "default" {
		if s, e := r.flows.ScenarioByID(ctx, backend); e == nil {
			sc = s
		}
	}
	if sc == nil {
		if s, e := r.flows.ScenarioByFlowTemplate(ctx, tenantID, templateID); e == nil {
			sc = s
		}
	}
	if sc != nil {
		scenarioID = sc.ScenarioID
	}

	e := inboundEntry{
		at:         time.Now(),
		tenantID:   tenantID,
		scenarioID: scenarioID,
		tree:       tree,
	}
	// 开场白：入口节点话术优先，场景 greeting 只做兜底
	if sc != nil && sc.Greeting != nil {
		e.greeting = *sc.Greeting
	}
	// LLM 路径取数声明（§6.4）：scenarios.safety_config.var_fetch
	if sc != nil && sc.SafetyConfig != nil {
		if raw, ok := sc.SafetyConfig["var_fetch"]; ok && raw != nil {
			e.llmBinds = varfetch.ParseBinds(map[string]any{"fetch": raw})
		}
	}
	slog.Info("inbound route resolved",
		"backend", backend, "profile", profile, "to", to,
		"tenant", e.tenantID, "scenario", e.scenarioID,
		"template", templateID, "nodes", len(tree.Nodes))

	r.mu.Lock()
	r.cache[key] = e
	r.mu.Unlock()
	return &e
}

// bind 把解析结果写进 SessionContext（每通电话新建 Flow 实例，游标不共享）。
//
// 即便没有话术树（纯 LLM 场景），也要铺变量与 LLM 取数声明：
// 否则"未绑模板 + 银行客服"这类形态拿不到任何客户信息（§6.4）。
func (r *inboundRouter) bind(sessCtx *session.SessionContext, backend, profile, to string) {
	e := r.resolve(backend, profile, to)
	if e == nil {
		return
	}
	sessCtx.TenantID = e.tenantID
	sessCtx.ScenarioID = e.scenarioID
	sessCtx.Greeting = e.greeting
	sessCtx.Vars = r.buildVars(sessCtx, e)
	sessCtx.LLMFetch = e.llmBinds
	if e.tree == nil {
		return
	}
	f, err := flow.FromTree(e.tree)
	if err != nil {
		slog.Warn("inbound flow build failed", "backend", backend, "err", err)
		return
	}
	sessCtx.Flow = f
	slog.Info("session bound to flow",
		"call", sessCtx.CallID, "backend", backend, "profile", profile, "to", to,
		"tenant", e.tenantID, "scenario", e.scenarioID, "entry", f.Entry)
}

// buildVars — 接通时铺一层「这通电话开始就确定」的变量（AI话术变量改造.md §5.2）。
//
// 业务值（账单、额度）不在这里取：那些必须走到节点时带上下文问对端（§5.3）。
// 这里只放静态配置、内置上下文、号码池里已有的客户信息。
func (r *inboundRouter) buildVars(sessCtx *session.SessionContext, e *inboundEntry) map[string]string {
	vars := map[string]string{}
	if e.tree != nil {
		if sv, ok := e.tree.Template.GlobalsJSON["static_vars"].(map[string]any); ok {
			for k, v := range sv {
				if s, ok := v.(string); ok && s != "" {
					vars[k] = s
				}
			}
		}
	}

	// 内置上下文
	if sessCtx.Direction == "outbound" {
		vars["customer_phone"] = sessCtx.Destination // 外呼：被叫=客户
	} else {
		vars["customer_phone"] = sessCtx.OriginNumber // 呼入：主叫=客户
	}
	if sessCtx.OriginNumber != "" {
		vars["caller_id"] = sessCtx.OriginNumber
	}
	now := time.Now()
	vars["now_date"] = now.Format("2006-01-02")
	vars["now_time"] = now.Format("15:04")
	if e.scenarioID != "" {
		vars["scenario_id"] = e.scenarioID
	}

	// 号码池反查：name → customer_name，customer_tag，ext_json 整体摊平。
	// 会话由 SSE CALL_ANSWERED 构建、没有透传通道，只能靠 call_id 反查（§5.2）。
	if r.vars != nil && sessCtx.CallID != "" {
		ctx, cancel := context.WithTimeout(context.Background(), 800*time.Millisecond)
		defer cancel()
		if m, err := r.vars.NumberRecordVars(ctx, sessCtx.CallID); err == nil {
			for k, v := range m {
				vars[k] = v
			}
		}
	}
	return vars
}

// cacheKey 缓存键：优先 backend（旧模型），否则 profile+被叫号（新模型）
func cacheKey(backend, profile, to string) string {
	if backend != "" && backend != "default" {
		return "b:" + backend
	}
	return "p:" + profile + "|" + to
}
