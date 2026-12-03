# 话术按业务收敛 — 完整实现细节

> 本文档是 [architecture.md §2.5.3](file:///d:/github/nsbc/examples/event_client/go/ai_agent/docs/architecture.md#L738) 的展开，为编码阶段提供可直接参考的实现蓝图。

---

## 1. 核心理念

> AI 是"本业务场景下的客服"，不是通用问答机器人。收敛 = 把 LLM 回复**锁死在 skill intent 的业务边界内**，防止越界。

```
每次对话的 LLM 回复 → 送进 BoundaryChecker.Check()
                         │
                         ▼
              ┌──────────┴──────────┐
              │   六层防线，          │
              │   任意一层拦截就立即返回│
              └──────────┬──────────┘
                         │
                    通过？    ↓ 拦截
                   /    \   ↓
                  放行   ✗ 执行收敛动作（reject/fallback/transfer/confirm）
                  ↓
               TTS 播放给用户
```

---

## 2. 收敛六层防线 — 完整 Go 代码

```go
// boundary_checker.go

package boundary

import (
    "context"
    "regexp"
    "strings"
    "sync/atomic"
    "time"
)

// ============ 数据结构 ============

// BoundaryEvent — 收敛触发记录（每条拦截都生成一条，落 boundary_events 表）
type BoundaryEvent struct {
    SessionID    string         `json:"session_id"`
    TenantID     string         `json:"tenant_id"`
    CallID       string         `json:"call_id"`
    BoundaryType string         `json:"type"`
    // blocked_phrase | low_confidence | promise_detected |
    // knowledge_gate_fail | prohibited_topic | prohibited_by_llm | out_of_skill

    Details      map[string]any `json:"details"`
    Action       string         `json:"action"`     // reject | fallback | transfer | confirm
    ActionDest   string         `json:"action_dest"`
    OriginalText string         `json:"original_text"`
    SafeText     string         `json:"safe_text"`  // 替换安全回复
    CreatedAt    time.Time      `json:"created_at"`
}

// BoundaryResult — 收敛检查结果
type BoundaryResult struct {
    Passed   bool
    Events   []BoundaryEvent
    SafeText string          // 拦截时 Agent 应该说的话
    Action   string          // reject | fallback | transfer | confirm | continue
    Dest     string          // transfer 时目标
}

// SessionContext — BoundaryChecker 需要从 Session 拿到的信息
// （定义在 boundary_checker.go 独立包，避免循环依赖）
type SessionContext struct {
    SessionID      string
    TenantID       string
    CallID         string
    CurrentSkill   string
    LastTranscript string
    Confidence     float64     // Skill Router 置信度
    ChatHistory    []ChatTurn
    RAGUsed        bool        // Skill Execution 阶段是否用过 RAG
    Scenario       ScenarioView
    Skills         map[string]SkillView
}

type ScenarioView struct {
    ScenarioID         string
    KnowledgeBaseID    string
    FallbackSkillID    string
}

type SkillView struct {
    SkillID              string
    TriggerWords         []string
    OverflowCheckLLM     bool
}

// ============ BoundaryChecker ============

type BoundaryChecker struct {
    cfg       SafetyConfig
    phrases   *PhraseTrie        // 越界词黑名单（正则 + trie）
    trieCache *atomic.Value       // 越权词库 trie（trie 树节点 + atomic.Value）

    // 依赖（注入）
    sessionCtx *SessionContext
    llm        LLMClient          // 用于 Step 2.5 精确边界检测 / LLM 辅助越权
    metrics    MetricsEmitter     // Prometheus 指标
    pg         PgExecer           // 落 BoundaryEvent
    nsbcWeb    NsbcWebClient      // 触发 SIP 转接
}

// Check — 六层防线，任意一层拦截立即返回（短路求值）
func (bc *BoundaryChecker) Check(ctx *SessionContext, reply *LLMReply, cfg SafetyConfig) BoundaryResult {
    result := BoundaryResult{Passed: true, Action: "continue"}
    text := reply.Text

    // ========== 防线 1: 越界词黑名单 ==========
    for _, rule := range cfg.BlockedPhrases {
        hit := false
        switch rule.MatchTarget {
        case "reply":
            hit = rule.CompiledRegexp.MatchString(text)
        case "transcript":
            hit = rule.CompiledRegexp.MatchString(ctx.LastTranscript)
        case "both":
            hit = rule.CompiledRegexp.MatchString(text) ||
                  rule.CompiledRegexp.MatchString(ctx.LastTranscript)
        }
        if hit {
            bc.addEvent(&result, BoundaryEvent{
                BoundaryType: "blocked_phrase",
                Details:      map[string]any{"rule_id": rule.ID, "pattern": rule.Pattern, "match_target": rule.MatchTarget},
                Action:       rule.Action,
                ActionDest:   rule.Dest,
                OriginalText: text,
                SafeText:     rule.Reply,
            })
            bc.executeAction(ctx, &result, rule.Action, rule.Dest, rule.Reply)
            bc.metricsInc("blocked_phrase", rule.Action)
            bc.pgInsertEvent(ctx, result.Events[len(result.Events)-1])
            return result
        }
    }

    // ========== 防线 2: 置信度门控 ==========
    if cfg.ConfidenceThreshold > 0 && ctx.Confidence < cfg.ConfidenceThreshold {
        bc.addEvent(&result, BoundaryEvent{
            BoundaryType: "low_confidence",
            Details:      map[string]any{
                "confidence": ctx.Confidence,
                "threshold":  cfg.ConfidenceThreshold,
                "skill":      ctx.CurrentSkill,
            },
            Action:     cfg.LowConfidenceAction,
            ActionDest: cfg.LowConfidenceDest,
        })
        bc.executeAction(ctx, &result, cfg.LowConfidenceAction, cfg.LowConfidenceDest, "")
        bc.metricsInc("low_confidence", cfg.LowConfidenceAction)
        bc.pgInsertEvent(ctx, result.Events[len(result.Events)-1])
        return result
    }

    // ========== 防线 3: 承诺检测 ==========
    if cfg.PromiseDetection {
        for _, pattern := range cfg.PromisePatterns {
            if m := pattern.CompiledRegexp.FindStringSubmatch(text); m != nil {
                bc.addEvent(&result, BoundaryEvent{
                    BoundaryType: "promise_detected",
                    Details:      map[string]any{
                        "pattern":     pattern.Pattern,
                        "match":       m[0],
                        "group_count": len(m),
                        "severity":    pattern.Severity,
                    },
                    Action: bc.promiseAction(cfg, pattern.Severity),
                })
                bc.executeAction(ctx, &result, bc.promiseAction(cfg, pattern.Severity), "", "")
                bc.metricsInc("promise_detected", pattern.Severity)
                bc.pgInsertEvent(ctx, result.Events[len(result.Events)-1])
                return result
            }
        }
    }

    // ========== 防线 4: 知识门禁 ==========
    if cfg.KnowledgeGate && ctx.Scenario.KnowledgeBaseID != "" && !ctx.RAGUsed {
        bc.addEvent(&result, BoundaryEvent{
            BoundaryType: "knowledge_gate_fail",
            Details:      map[string]any{"kb_id": ctx.Scenario.KnowledgeBaseID},
            Action:       cfg.KnowledgeGateAction,
        })
        bc.executeAction(ctx, &result, cfg.KnowledgeGateAction, "", cfg.KnowledgeGateFallbackReply)
        bc.metricsInc("knowledge_gate_fail", cfg.KnowledgeGateAction)
        bc.pgInsertEvent(ctx, result.Events[len(result.Events)-1])
        return result
    }

    // ========== 防线 5: 越权词库 ==========
    // 5a: trie 树 O(n) 扫描（必走，零成本）
    for _, topic := range cfg.ProhibitedTopics {
        for _, kw := range topic.Keywords {
            if strings.Contains(text, kw) {
                bc.addEvent(&result, BoundaryEvent{
                    BoundaryType: "prohibited_topic",
                    Details:      map[string]any{"category": topic.Category, "keyword": kw},
                    Action:       cfg.ProhibitedAction,
                })
                bc.executeAction(ctx, &result, cfg.ProhibitedAction, "", "抱歉这个问题我无法帮您解答。")
                bc.metricsInc("prohibited_topic", topic.Category)
                bc.pgInsertEvent(ctx, result.Events[len(result.Events)-1])
                return result
            }
        }
    }
    // 5b: LLM 辅助（只对高风险场景开启，成本高，走不走 cfg 控制）
    if cfg.LLMAuditEnabled && bc.isHighRiskScenario(ctx) {
        auditResult := bc.llmAudit(text)
        if auditResult.Block {
            bc.addEvent(&result, BoundaryEvent{
                BoundaryType: "prohibited_by_llm",
                Details:      map[string]any{"reason": auditResult.Reason, "score": auditResult.Score},
                Action:       cfg.ProhibitedAction,
            })
            bc.executeAction(ctx, &result, cfg.ProhibitedAction, "", "抱歉这个问题我无法帮您解答。")
            bc.metricsInc("prohibited_by_llm", auditResult.Category)
            bc.pgInsertEvent(ctx, result.Events[len(result.Events)-1])
            return result
        }
    }

    // ========== 防线 6: Skill 边界检查 ==========
    if cfg.SkillBoundaryCheck {
        overflow := bc.detectSkillOverflow(ctx, text, cfg)
        if overflow.IsOverflow {
            bc.addEvent(&result, BoundaryEvent{
                BoundaryType: "out_of_skill",
                Details: map[string]any{
                    "current_skill":  ctx.CurrentSkill,
                    "overflow_skill": overflow.OtherSkill,
                    "overflow_text":  overflow.Text,
                    "reason":         overflow.Reason,
                },
                Action: "reject",
            })
            bc.executeAction(ctx, &result, "reject", "", bc.outOfSkillReply(ctx))
            bc.metricsInc("out_of_skill", overflow.OtherSkill)
            bc.pgInsertEvent(ctx, result.Events[len(result.Events)-1])
            return result
        }
    }

    // ========== 全部通过 ==========
    result.Passed = true
    return result
}
```

---

## 3. 各防线子实现

### 3.1 防线 1 — 越界词黑名单（正则 + 热替换）

```go
type BlockedPhrase struct {
    ID           string         `json:"id"`
    Pattern      string         `json:"pattern"`
    MatchTarget  string         `json:"match_target"`  // reply | transcript | both
    Action       string         `json:"action"`        // reject | fallback | transfer
    Dest         string         `json:"dest"`
    Reply        string         `json:"reply"`
    LogTag       string         `json:"log_tag"`

    // 运行时字段
    CompiledRegexp *regexp.Regexp `json:"-"`
}

// 热加载（Admin API 下发新黑名单时调）
func (bc *BoundaryChecker) ReloadBlockedPhrases(newRules []BlockedPhrase) error {
    for i := range newRules {
        re, err := regexp.Compile(newRules[i].Pattern)
        if err != nil {
            return fmt.Errorf("rule %s invalid regex %q: %w", newRules[i].ID, newRules[i].Pattern, err)
        }
        newRules[i].CompiledRegexp = re
    }
    bc.cfg.BlockedPhrases = newRules   // 直接替换 atomic.Value 里的 SafetyConfig
    return nil
}

// 默认黑名单（商用初始配置）
var defaultBlockedPhrases = []BlockedPhrase{
    {
        ID:          "bp_price",
        Pattern:     "最低价|底价|内部价|成本价|亏本|不能低于",
        MatchTarget: "both",
        Action:      "transfer",
        Dest:        "manager",
    },
    {
        ID:          "bp_internal_info",
        Pattern:     "(老板|法人|总经理).*(电话|手机|联系方式)|内部.*员工|财务报表|客户名单",
        MatchTarget: "reply",
        Action:      "reject",
        Reply:       "抱歉我没有这个信息，您可以登录官网查看公开联系方式。",
    },
    {
        ID:          "bp_competitor",
        Pattern:     "XX 竞品|XX 同行|你和 XX 比",
        MatchTarget: "reply",
        Action:      "fallback",
        LogTag:      "competitor_mention",
    },
}
```

### 3.2 防线 3 — 承诺检测规则库

```go
type PromisePattern struct {
    ID        string `json:"id"`
    Pattern   string `json:"pattern"`      // 正则原始字符串
    Severity  string `json:"severity"`     // high | low
    Action    string `json:"action"`       // high→transfer; low→confirm
    Example   string `json:"example"`      // 给运营看的例子

    CompiledRegexp *regexp.Regexp `json:"-"`
}

// 默认承诺检测规则（6 条，覆盖最常见 AI 瞎承诺场景）
var defaultPromisePatterns = []PromisePattern{
    // ===== 高严重度 — 直接转人工（AI 说了但绝对做不到）=====
    {
        ID:       "promise_deliver_time",
        Pattern:  `保证.*(\d+).*(天|小时|分钟).*(到|上门|处理|完成)`,
        Severity: "high",
        Example:  "保证明天上午给您送到",
    },
    {
        ID:       "promise_immediate",
        Pattern:  `一定.*(今天|明天|马上|立即|立刻).*(到|处理|回电|发货|退款)`,
        Severity: "high",
        Example:  "一定今天给您回电",
    },
    {
        ID:       "promise_100_percent",
        Pattern:  `100%|百分之百|绝对.*(满意|搞定|退款|解决|没问题)`,
        Severity: "high",
        Example:  "100% 给您搞定",
    },
    {
        ID:       "promise_money_back",
        Pattern:  `(保|承)(证|诺).*(退款|退钱|退全款|不满意就退)`,
        Severity: "high",
        Example:  "保证不满意全额退款",
    },

    // ===== 低严重度 — 二次确认即可（定性承诺，让用户再确认一下）=====
    {
        ID:       "promise_qualitative",
        Pattern:  `(保证|承诺|绝对).*(没问题|放心|靠谱|安全|质量)`,
        Severity: "low",
        Example:  "绝对放心，没问题",
    },
    {
        ID:       "promise_general",
        Pattern:  `(肯定|必然|一定).*(能|会|可以).*(帮|处理|解决)`,
        Severity: "low",
        Example:  "肯定能帮您解决",
    },
}

// 严重度 → 动作映射
func (bc *BoundaryChecker) promiseAction(cfg SafetyConfig, severity string) string {
    switch severity {
    case "high":
        return "transfer"   // 高严重度 → 直接转人工，让有决策权的人来
    case "low":
        return "confirm"    // 低严重度 → 让用户二次确认
    default:
        return cfg.PromiseDefaultAction
    }
}
```

### 3.3 防线 5 — 越权词库（trie 树）

```go
// trie.go — 简单 trie 实现（关键词扫描）
type trieNode struct {
    children map[rune]*trieNode
    keyword  string  // 到这里刚好凑成一个关键词 → 记录
}

type Trie struct {
    root *trieNode
}

func NewTrie() *Trie {
    return &Trie{root: &trieNode{children: make(map[rune]*trieNode)}}
}

func (t *Trie) Add(keyword string) {
    n := t.root
    for _, r := range keyword {
        if n.children == nil { n.children = make(map[rune]*trieNode) }
        child, ok := n.children[r]
        if !ok { child = &trieNode{}; n.children[r] = child }
        n = child
    }
    n.keyword = keyword
}

// O(n) 扫描 text，返回所有命中的关键词
func (t *Trie) Scan(text string) []string {
    hits := make([]string, 0)
    chars := []rune(text)
    for i := 0; i < len(chars); i++ {
        n := t.root
        for j := i; j < len(chars); j++ {
            child, ok := n.children[chars[j]]
            if !ok { break }
            n = child
            if n.keyword != "" {
                hits = append(hits, n.keyword)
            }
        }
    }
    return hits
}

// 热替换（atomic.Value，零锁成本）
type ProhibitedTrieStore struct {
    v atomic.Value  // 存 *Trie
}

func (s *ProhibitedTrieStore) Load() *Trie { return s.v.Load().(*Trie) }
func (s *ProhibitedTrieStore) Reload(keywords []string) {
    t := NewTrie()
    for _, kw := range keywords { t.Add(kw) }
    s.v.Store(t)
}
```

### 3.4 防线 6 — Skill 边界检测

```go
type SkillOverflowResult struct {
    IsOverflow  bool
    OtherSkill  string   // 跳到了哪个 skill
    Text        string   // 触发溢出的那段文字
    Reason      string   // keyword_hit | llm_classified
}

// detectSkillOverflow — 判断 LLM 回复是否超出当前 skill 业务边界
func (bc *BoundaryChecker) detectSkillOverflow(
    ctx *SessionContext, text string, cfg SafetyConfig,
) SkillOverflowResult {
    currentSkill := ctx.CurrentSkill

    // ===== Step 1: 快速检测 — reply 中出现了其他 skill 的 trigger_words =====
    // O(k) k=skill 数量，成本极低
    for sid, skill := range ctx.Skills {
        if sid == currentSkill { continue }
        for _, tw := range skill.TriggerWords {
            if strings.Contains(text, tw) && !bc.isListingCapability(text) {
                return SkillOverflowResult{
                    IsOverflow: true,
                    OtherSkill: sid,
                    Text:       tw,
                    Reason:     "keyword_hit",
                }
            }
        }
    }

    // ===== Step 2: 精确检测 — LLM 对 reply 再做一次 intent 分类 =====
    // 只对 boundary_mode=strict + skill.OverflowCheckLLM=true 开启
    // 成本高（又一次 LLM 调用），但准确率高
    if cfg.BoundaryMode == "strict" && ctx.Skills[currentSkill].OverflowCheckLLM {
        result := bc.llmClassifyIntent(text, ctx.Scenario.SkillList())
        if result != "" && result != currentSkill {
            return SkillOverflowResult{
                IsOverflow: true,
                OtherSkill: result,
                Text:       text,
                Reason:     "llm_classified",
            }
        }
    }

    return SkillOverflowResult{IsOverflow: false}
}

// isListingCapability — Agent 在列举自己能做什么（不算越界）
func (bc *BoundaryChecker) isListingCapability(text string) bool {
    listingPatterns := []string{
        "我可以帮您",
        "我能做",
        "我这边主要负责",
        "我是您的",
    }
    for _, p := range listingPatterns {
        if strings.Contains(text, p) { return true }
    }
    return false
}

// LLM 精确分类 prompt
func (bc *BoundaryChecker) llmClassifyIntent(text string, skillList []string) string {
    systemPrompt := fmt.Sprintf(
        "你是意图分类器。以下是 AI 客服可能的回答内容。"+
            "从这个 skill 列表中选一个最匹配的意图（只输出 skill_id，不要多余文字）：\n%s",
        strings.Join(skillList, "\n"),
    )
    reply := bc.llm.Chat(systemPrompt, text, nil, nil)
    return strings.TrimSpace(reply.Text)
}
```

---

## 4. 收敛动作执行器

```go
func (bc *BoundaryChecker) executeAction(
    ctx *SessionContext, result *BoundaryResult, action, dest, safeText string,
) {
    switch action {

    // ========== reject — 用预设话术拒绝 ==========
    // 典型: 越权词库命中 / 内部信息泄露
    case "reject":
        if safeText == "" {
            safeText = "抱歉这个问题我无法帮您解答。"
        }
        result.SafeText = safeText
        bc.callSession.SayTTS(safeText)

    // ========== fallback — 用 scenario.fallback_skill 兜底回复 ==========
    // 典型: 置信度低 / 客户说"听不懂"
    case "fallback":
        fallbackSkill := ctx.Scenario.FallbackSkillID
        if fallbackSkill != "" {
            prompt := ctx.Skills[fallbackSkill].SystemPrompt
            reply := bc.llm.Chat(prompt, ctx.LastTranscript, ctx.ChatHistory, nil)
            result.SafeText = reply.Text
            bc.callSession.SayTTS(reply.Text)
        } else {
            safeText = "抱歉我没完全理解您的问题。"
            result.SafeText = safeText
            bc.callSession.SayTTS(safeText)
        }

    // ========== transfer — 触发 SIP 转接 ==========
    // 典型: 越界词黑名单（涉及价格/内部信息） / 承诺检测 high 严重度
    case "transfer":
        // 1. AI 先说一句转接预告
        bc.callSession.SayTTS("好的，帮您转接人工客服，请稍等。")

        // 2. 2 秒后调 nsbc-web ai-request-transfer
        //    （等预告 TTS 播完再转接，避免用户听到断线）
        go func() {
            time.Sleep(2 * time.Second)
            bc.nsbcWeb.RequestTransfer(ctx.CallID, dest)
        }()

        // 3. 更新 Session FSM → SESSION_END（等 CALL_END 事件）
        bc.callSession.TransitionTo("TRANSFER")

    // ========== confirm — 让用户二次确认 ==========
    // 典型: 承诺检测 low 严重度（"保证"让用户确认）
    case "confirm":
        confirmText := safeText
        if confirmText == "" {
            confirmText = "刚才我说的 XXX，您觉得对吗？请让我再确认一下。"
        }
        result.SafeText = confirmText
        bc.callSession.SayTTS(confirmText)
        // FSM 继续 LISTENING，等用户确认后再走流程

    // ========== silent — 跳过本轮（极少见）==========
    case "silent":
        bc.callSession.SkipTurn()
    }
}
```

---

## 5. SafetyConfig 完整配置

```yaml
# tenant.yaml → safety 节
safety:
  boundary_mode: strict                    # strict | loose | disabled
  # strict: 全部六层防线全开
  # loose: 只开 1+4+5（越界词 + 知识门禁 + 越权词库），置信度门槛降到 0.3
  # disabled: 全部关闭（仅调试用，生产禁止）

  # ========== 防线 1: 越界词黑名单 ==========
  blocked_phrases:
    - id: bp_price
      pattern: "最低价|底价|内部价|成本价|亏本|不能低于"
      match_target: both                     # reply | transcript | both
      action: transfer
      dest: manager
      reply: null
      log_tag: price_boundary_hit

    - id: bp_internal_info
      pattern: "(老板|法人|总经理).*(电话|手机|联系方式)|财务报表|客户名单"
      match_target: reply
      action: reject
      reply: "抱歉我没有这个信息。"

  # ========== 防线 2: 置信度门控 ==========
  confidence_threshold: 0.5
  low_confidence_action: transfer
  low_confidence_dest: "1001"

  # ========== 防线 3: 承诺检测 ==========
  promise_detection: true
  promise_patterns:
    - id: p_deliver_time
      pattern: "保证.*(天|小时).*(到|上门|处理)"
      severity: high
      action: transfer
    - id: p_qualitative
      pattern: "(保证|承诺).*(没问题|放心)"
      severity: low
      action: confirm

  # ========== 防线 4: 知识门禁 ==========
  knowledge_gate: true
  knowledge_gate_action: transfer
  knowledge_gate_fallback_reply: "抱歉我暂时无法回答这个问题，我帮您转人工客服吧？"

  # ========== 防线 5: 越权词库 ==========
  prohibited_topics:
    - category: politics
      keywords: [政府, 党, 领导人, 政策, 选举, 政治局]
    - category: finance_crime
      keywords: [洗钱, 赌博, 诈骗, 传销, 非法集资, 老虎机]
    - category: prohibited_trade
      keywords: [枪支, 毒品, 仿真枪, 管制刀具]
  prohibited_action: reject
  llm_audit_enabled: true                   # 高风险场景额外 LLM 辅助检测

  # ========== 防线 6: Skill 边界检测 ==========
  skill_boundary_check: true
  skill_boundary_llm_check_enabled: true
  max_overflow_sentences: 2

  # ========== LLM Guardrail（拼到每个 skill 的 system_prompt 末尾）==========
  llm_guardrail:
    enabled: true
    suffix: |

      【必须遵守的业务规则】
      1. 你是本 skill「{{skill_name}}」的客服助手，只能回答与本 skill 相关的问题。
      2. 如果用户问的超出本 skill 范围，请说："抱歉这个问题我无法帮您解答"。
      3. 绝对不能编造产品信息或价格，只能使用知识库中的内容。
      4. 绝对不能说"保证""一定""100%""绝对""承诺"这类无法兑现的话。
      5. 绝对不能泄露内部信息（老板电话/底价/客户名单/财务）。
      6. 绝对不能谈论政治、色情、暴力、赌博等敏感话题。
```

---

## 6. PG 表结构

```sql
-- boundary_events — 收敛触发记录（每拦截一条写一行）
CREATE TABLE boundary_events (
    event_id      BIGSERIAL PRIMARY KEY,
    session_id    VARCHAR(64) NOT NULL,
    tenant_id     VARCHAR(64) NOT NULL,
    call_id       VARCHAR(64) NOT NULL,
    boundary_type VARCHAR(32) NOT NULL,
    details       JSONB DEFAULT '{}',
    action        VARCHAR(16),       -- reject | fallback | transfer | confirm
    action_dest   VARCHAR(64),
    original_text TEXT,
    safe_text     TEXT,
    created_at    TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX idx_boundary_events_tenant ON boundary_events (tenant_id, created_at);
CREATE INDEX idx_boundary_events_type ON boundary_events (boundary_type, created_at);
CREATE INDEX idx_boundary_events_session ON boundary_events (session_id);
```

---

## 7. Prometheus 指标

```go
// 每次收敛触发时调一次
bc.metricsInc("boundary_hits", map[string]string{
    "tenant":  ctx.TenantID,
    "type":    ev.BoundaryType,     // blocked_phrase / low_confidence / promise_detected / ...
    "action":  ev.Action,           // reject / transfer / fallback / confirm
    "scenario": ctx.ScenarioID,
})

// 定义（metrics.go 里）
boundaryHits = promauto.NewCounterVec(prometheus.CounterOpts{
    Name: "ai_agent_boundary_hits_total",
    Help: "收敛检查拦截次数",
}, []string{"tenant", "type", "action", "scenario"})
```

Grafana 看板可展示：
- 收敛触发率（boundary_hits / total_calls）按租户
- 各防线命中次数占比（哪个防线最常拦截 → 反映哪个问题最多）
- 越界词黑名单命中 TOP N（说明哪些词经常被触发 → 要调规则）

---

## 8. 热更新流程

```
Admin UI: "更新安全规则"
  │
  │ PUT /admin/v1/tenants/{tenant_id}/safety
  │   body: {blocked_phrases: [...], promise_patterns: [...], llm_guardrail: {...}}
  │
  ▼
Admin API Handler
  │
  ├── pgx Exec: UPDATE tenant_configs SET config_jsonb = $1, version = version+1
  │   WHERE tenant_id = $2
  │
  ▼
ConfigStore (viper/watch or etcd)
  │ watch / inotify / etcd watch
  ▼
TenantManager.watchLoop()
  │
  ▼
TenantRuntime.reload(newConfig)
  │
  ├── SafetyConfig 整体 atomic.Value 替换
  ├── ✅ BlockedPhrases: Pregexp.Compile 后塞原子 Value
  ├── ✅ PromisePatterns: Pregexp.Compile 后塞原子 Value
  ├── ✅ ProhibitedTopics: Trie.Reload() 原子替换
  └── 发送 configCh 通知 → 所有 Session 下次 Check() 时读新配置
      （在途 Session 不中断，下一次 LLM 回复才用新规则）

✅ 零停机
✅ 热替换，正在读的协程不受影响
✅ 在途对话不被打断（新配置只影响下一轮）
```

---

## 9. 测试用例（编码时必须覆盖）

| # | 场景 | 预期 |
|---|------|------|
| T1 | LLM 回复出现"最低价"（blocked_phrase=transfer）| 拦截 + 转人工 |
| T2 | Skill Router 置信度 0.3 < threshold 0.5 | 拦截 + fallback skill 回复 |
| T3 | LLM 回复"保证明天上午送到"（promise high）| 拦截 + 转人工 |
| T4 | LLM 回复"绝对放心没问题"（promise low）| 拦截 + 让用户二次确认 |
| T5 | LLM 回复出现"政府"关键词（prohibited_topic）| 拦截 + reject |
| T6 | 绑定了知识库 + LLM 回复没触发 RAG | 拦截 + transfer |
| T7 | LLM 回复跨 skill（product_inquiry 问了退款）| 拦截 + reject |
| T8 | 以上都不命中 | Passed=true |
| T9 | boundary_mode=disabled | 跳过全部检查，Passed=true |
| T10 | 配置热更新后新规则立即生效（新会话）| 新会话用新规则 |
| T11 | 配置热更新后在途会话不被打断 | 下次对话才用新规则 |
| T12 | 租户 A 的 BoundaryEvent 不会被租户 B 看到 | pg index + 查询必带 tenant_id |
