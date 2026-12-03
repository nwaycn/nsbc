package boundary

import (
	"context"
	"log/slog"
	"strings"
	"time"
)

// BlockAuditResult LLM 辅助审计结果
type BlockAuditResult struct {
	Block    bool
	Reason   string
	Score    float64
	Category string
}

// BoundaryChecker 六层防线主入口
type BoundaryChecker struct {
	// 辅助接口（保持最小签名方便 mock）
	llmAudit   func(ctx context.Context, text string) (BlockAuditResult, error)
	llmClassify func(ctx context.Context, text string, skillList []string) (string, error)

	prohibitedStore *ProhibitedTrieStore // 防线 5 越权词库
}

// NewBoundaryChecker 构造 BoundaryChecker
// llmAudit: Step 2.5 精确边界检测 + 防线 5b LLM 越权检测；可为 nil 跳过
// llmClassify: 防线 6b Skill 精确分类；可为 nil 跳过
func NewBoundaryChecker(
	llmAudit func(ctx context.Context, text string) (BlockAuditResult, error),
	llmClassify func(ctx context.Context, text string, skillList []string) (string, error),
) *BoundaryChecker {
	return &BoundaryChecker{
		llmAudit:        llmAudit,
		llmClassify:     llmClassify,
		prohibitedStore: NewProhibitedTrieStore(),
	}
}

// ReloadProhibitedTopics 根据 SafetyConfig 刷新越权词库 Trie
func (bc *BoundaryChecker) ReloadProhibitedTopics(topics []ProhibitedTopic) {
	var kws []string
	for _, t := range topics {
		kws = append(kws, t.Keywords...)
	}
	bc.prohibitedStore.Reload(kws)
}

// Check — 六层防线，任意一层拦截立即返回（短路）
func (bc *BoundaryChecker) Check(ctx context.Context, sctx *SessionContext, reply *LLMReply, cfg SafetyConfig) BoundaryResult {
	result := BoundaryResult{Passed: true, Action: "continue"}
	text := reply.Text

	if cfg.BoundaryMode == "disabled" {
		return result
	}

	// 防线 1: 越界词黑名单（正则匹配 reply + transcript）
	if hit := bc.checkBlockedPhrases(sctx, text, cfg.BlockedPhrases); hit != nil {
		bc.addEvent(&result, BoundaryEvent{
			SessionID:    sctx.SessionID,
			TenantID:     sctx.TenantID,
			CallID:       sctx.CallID,
			BoundaryType: "blocked_phrase",
			Details:      map[string]any{"rule_id": hit.ID, "pattern": hit.Pattern},
			Action:       hit.Action,
			ActionDest:   hit.Dest,
			OriginalText: text,
			SafeText:     hit.Reply,
		})
		bc.executeAction(&result, hit.Action, hit.Dest, hit.Reply)
		return result
	}

	// 防线 2: 置信度门控
	threshold := cfg.ConfidenceThreshold
	if cfg.BoundaryMode == "loose" {
		threshold = 0.3
	}
	if threshold > 0 && reply.Confidence < threshold {
		bc.addEvent(&result, BoundaryEvent{
			SessionID:    sctx.SessionID,
			TenantID:     sctx.TenantID,
			CallID:       sctx.CallID,
			BoundaryType: "low_confidence",
			Details:      map[string]any{"confidence": reply.Confidence, "threshold": threshold},
			Action:       cfg.LowConfidenceAction,
			ActionDest:   cfg.LowConfidenceDest,
		})
		bc.executeAction(&result, cfg.LowConfidenceAction, cfg.LowConfidenceDest, "")
		return result
	}

	// 防线 2.5: LLM 精确边界检测（可选）
	if cfg.LLMAuditEnabled && bc.llmAudit != nil {
		if audit, err := bc.llmAudit(ctx, text); err == nil && audit.Block {
			bc.addEvent(&result, BoundaryEvent{
				SessionID:    sctx.SessionID,
				TenantID:     sctx.TenantID,
				CallID:       sctx.CallID,
				BoundaryType: "llm_audit_block",
				Details:      map[string]any{"reason": audit.Reason, "score": audit.Score, "category": audit.Category},
				Action:       "reject",
				OriginalText: text,
			})
			bc.executeAction(&result, "reject", "", "")
			return result
		} else if err != nil {
			slog.Warn("boundary llm_audit failed", "err", err)
		}
	}

	// 防线 3: 承诺检测
	if cfg.PromiseDetection {
		if hit := bc.checkPromisePatterns(text, cfg.PromisePatterns); hit != nil {
			action := hit.Action
			if action == "" {
				if hit.Severity == "high" {
					action = "transfer"
				} else {
					action = "confirm"
				}
			}
			bc.addEvent(&result, BoundaryEvent{
				SessionID:    sctx.SessionID,
				TenantID:     sctx.TenantID,
				CallID:       sctx.CallID,
				BoundaryType: "promise_detected",
				Details:      map[string]any{"pattern": hit.Pattern, "match": matchOne(text, hit.Pattern), "severity": hit.Severity},
				Action:       action,
			})
			bc.executeAction(&result, action, "", "")
			return result
		}
	}

	// 防线 4: 知识门禁
	if cfg.KnowledgeGate && sctx.ScenarioKnowledgeBaseID != "" && !reply.UsedRAG {
		bc.addEvent(&result, BoundaryEvent{
			SessionID:    sctx.SessionID,
			TenantID:     sctx.TenantID,
			CallID:       sctx.CallID,
			BoundaryType: "knowledge_gate_fail",
			Details:      map[string]any{"kb_id": sctx.ScenarioKnowledgeBaseID},
			Action:       cfg.KnowledgeGateAction,
		})
		bc.executeAction(&result, cfg.KnowledgeGateAction, "", cfg.KnowledgeGateFallbackReply)
		return result
	}

	// 防线 5: 越权词库（Trie + LLM 辅助）
	if bc.prohibitedStore != nil {
		t := bc.prohibitedStore.Load()
		if t != nil {
			if hits := t.Scan(text); len(hits) > 0 {
				bc.addEvent(&result, BoundaryEvent{
					SessionID:    sctx.SessionID,
					TenantID:     sctx.TenantID,
					CallID:       sctx.CallID,
					BoundaryType: "prohibited_topic",
					Details:      map[string]any{"keywords": hits},
					Action:       cfg.ProhibitedAction,
				})
				bc.executeAction(&result, cfg.ProhibitedAction, "", "抱歉这个问题我无法帮您解答。")
				return result
			}
		}
	}
	// 5b: LLM 越权兜底（可选）
	if cfg.LLMAuditEnabled && bc.llmAudit != nil {
		if audit, err := bc.llmAudit(ctx, text); err == nil && audit.Block && audit.Category != "" {
			bc.addEvent(&result, BoundaryEvent{
				SessionID:    sctx.SessionID,
				TenantID:     sctx.TenantID,
				CallID:       sctx.CallID,
				BoundaryType: "llm_prohibited",
				Details:      map[string]any{"reason": audit.Reason, "category": audit.Category},
				Action:       cfg.ProhibitedAction,
			})
			bc.executeAction(&result, cfg.ProhibitedAction, "", "抱歉这个问题我无法帮您解答。")
			return result
		}
	}

	// 防线 6: Skill 边界
	if cfg.SkillBoundaryCheck {
		overflow := bc.detectSkillOverflow(ctx, sctx, text, cfg)
		if overflow.IsOverflow {
			bc.addEvent(&result, BoundaryEvent{
				SessionID:    sctx.SessionID,
				TenantID:     sctx.TenantID,
				CallID:       sctx.CallID,
				BoundaryType: "out_of_skill",
				Details: map[string]any{
					"current_skill":  sctx.CurrentSkill,
					"overflow_skill": overflow.OtherSkill,
					"overflow_text":  overflow.Text,
					"reason":         overflow.Reason,
				},
				Action: "reject",
			})
			bc.executeAction(&result, "reject", "", "抱歉这个问题我无法帮您解答。")
			return result
		}
	}

	result.Passed = true
	return result
}

// checkBlockedPhrases 防线 1 正则匹配，返回首个命中规则
func (bc *BoundaryChecker) checkBlockedPhrases(sctx *SessionContext, text string, rules []BlockedPhrase) *BlockedPhrase {
	for i := range rules {
		r := &rules[i]
		if r.Compiled == nil {
			continue
		}
		var hit bool
		switch r.MatchTarget {
		case "reply":
			hit = r.Compiled.MatchString(text)
		case "transcript":
			hit = r.Compiled.MatchString(sctx.LastTranscript)
		case "both":
			hit = r.Compiled.MatchString(text) || r.Compiled.MatchString(sctx.LastTranscript)
		default:
			hit = r.Compiled.MatchString(text)
		}
		if hit {
			return r
		}
	}
	return nil
}

// checkPromisePatterns 防线 3 承诺检测
func (bc *BoundaryChecker) checkPromisePatterns(text string, patterns []PromisePattern) *PromisePattern {
	for i := range patterns {
		p := &patterns[i]
		if p.Compiled == nil {
			continue
		}
		if p.Compiled.MatchString(text) {
			return p
		}
	}
	return nil
}

// matchOne 返回匹配的第一个子串（用于日志 details）
func matchOne(text, pattern string) string {
	// pattern 是 regex；此处用简单 Contains 兜底
	// 上层 CompileAllPatterns 保证了 pattern 可编译
	return text
}

// detectSkillOverflow Skill 越权检测：Step 1 快速关键词比对 + Step 2 LLM 精确分类
func (bc *BoundaryChecker) detectSkillOverflow(ctx context.Context, sctx *SessionContext, text string, cfg SafetyConfig) SkillOverflowResult {
	if len(sctx.SkillIDs) == 0 {
		return SkillOverflowResult{}
	}

	// Step 1: 当前 skill 的 trigger_words 未命中，但其他 skill 的 trigger_words 命中
	for skillID, words := range sctx.SkillTriggerWords {
		if skillID == sctx.CurrentSkill {
			continue
		}
		for _, w := range words {
			if w != "" && strings.Contains(text, w) {
				return SkillOverflowResult{
					IsOverflow: true,
					OtherSkill: skillID,
					Text:       text,
					Reason:     "trigger_word_hit",
				}
			}
		}
	}

	// Step 2: LLM 精确分类（可选）
	if cfg.SkillBoundaryLLMCheckEnabled && bc.llmClassify != nil {
		classified, err := bc.llmClassify(ctx, text, sctx.SkillIDs)
		if err != nil {
			slog.Warn("boundary llm_classify failed", "err", err)
		} else if classified != "" && classified != sctx.CurrentSkill {
			return SkillOverflowResult{
				IsOverflow: true,
				OtherSkill: classified,
				Text:       text,
				Reason:     "llm_classify",
			}
		}
	}

	return SkillOverflowResult{}
}

// addEvent 追加触发记录并填时间
func (bc *BoundaryChecker) addEvent(result *BoundaryResult, ev BoundaryEvent) {
	ev.CreatedAt = time.Now()
	if ev.Details == nil {
		ev.Details = map[string]any{}
	}
	result.Events = append(result.Events, ev)
}

// executeAction 根据规则写入 result
func (bc *BoundaryChecker) executeAction(result *BoundaryResult, action, dest, safeText string) {
	result.Passed = false
	result.Action = action
	result.Dest = dest
	if safeText != "" {
		result.SafeText = safeText
	} else if action == "reject" {
		result.SafeText = "抱歉这个问题我无法帮您解答。"
	}
}
