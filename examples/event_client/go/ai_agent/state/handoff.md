# AI Agent 商业版 — 工程交接文档

> 本文件是当前实现状态 + 后续填充指引，接手时先读。

---

## 1. 已交付（编译通过 `go build ./ai_agent/...` ✅）

### 包结构（13 包 + 2 入口）

```
examples/event_client/go/ai_agent/
├── cmd/agent/main.go          ★ 新商业版入口（启动脚手架，见 §4）
├── main.go                    简易版基线（纯 stdlib daemon，保留不动）
├── providers.go               简易版 ASR/LLM/TTS 实现（保留，可搬运）
├── internal/
│   ├── pg/pg.go                       DDL + pgxpool 初始化
│   ├── tenant/models.go               TenantConfig / SafetyConfig 等
│   ├── tenant/config_store.go         ConfigStore 接口 + YamlStore (viper)
│   ├── tenant/tenant_manager.go       多租户 runtime + atomic.Value 热替换
│   ├── tenant/line_config.go          LineGroupConfig + CarrierRoute
│   ├── auth/auth.go                   JWT + bcrypt + UserRepo + RBAC + 租户隔离
│   ├── boundary/models.go             SafetyConfig + BlockedPhrase + PromisePattern
│   ├── boundary/checker.go            BoundaryChecker.Check() 六层防线完整实现
│   ├── boundary/trie.go              越权词库 O(n) 扫描 + atomic.Value 热替换
│   ├── boundary/patterns.go           defaultBlockedPhrases / PromisePatterns / ProhibitedTopics
│   ├── linegroup/linegroup.go         CarrierRouter + LineGroupManager 信号量并发硬控
│   ├── session/session.go             Session FSM (6 状态) + Run 主循环 + SessionManager
│   ├── skill/skill.go                 SkillEngine + ScenarioConfig + Flow 简化版
│   ├── intent/intent.go               SkillRouter keyword+LLM + CarrierIntent
│   ├── provider/provider.go           ProviderPool + gobreaker + priority/weight 选路
│   ├── campaign/campaign.go           CampaignScheduler + RetryPolicy + DNC 接口
│   ├── metrics/metrics.go             Prometheus 9 类指标（promauto 自注册）
│   └── admin/admin.go                 Gin 路由 + AuthMiddleware + TenantMiddleware
├── docs/                              设计文档（已提交 git）
└── state/
    ├── state.json                     实时进度（机器可读）
    └── handoff.md                     本文档（给人读）
```

### 编译验证

```bash
cd examples/event_client/go
go build ./ai_agent/...    # exit 0 ✅
go vet ./ai_agent/...      # exit 0 ✅
```

---

## 2. 各模块完成度 + 剩余填充点

| 包 | 状态 | 剩余工作 | 难度 |
|----|------|----------|------|
| **pg** | ✅ DDL 全齐 | 写 UserRepo 实现（`auth.UserRepo` 接口）— `admin_users` / `user_sessions` 表增删改查 | 低（SQL 直接写）|
| **tenant** | ✅ 热更新齐 | 写示例 YAML（`config/tenants/tenant-a.yaml`）；加 `DbStore` 实现从 PG 读 | 低 |
| **auth** | ✅ 逻辑齐 | 接 pg.UserRepo（`admin.go` 里用了 `nilUserRepo()` 占位） | 低 |
| **boundary** | ✅ 六层防线齐 | LLM 辅助钩子（`llmAudit`/`llmClassify`）注入 ProviderPool | 中 |
| **linegroup** | ✅ 并发硬控齐 | 把 `BuildDialRequest` 和 CampaignScheduler 串起来 | 低 |
| **session** | ✅ FSM 齐 | 在 `RunTurn()` 里注入 SkillRouter + BoundaryChecker（目前只调 LLM） | 中 |
| **skill** | ✅ 结构齐 | JSON 反序列化完整校验 + Admin CRUD 路由 | 低 |
| **intent** | ✅ 关键词齐 | LLM 分类 fn 注入 ProviderPool.GetLLM() | 中 |
| **provider** | ✅ Pool 齐 | 从 `main.go` 搬 **nway TCP 协议**（nasr-client/ntts-client）到 NWayASR/NWayTTS | **高**（核心工作量）|
| **campaign** | ✅ 调度器骨架 | DB 查询 pending 号码、DNC 查 PG、dialFn 调 nsbc-web | 中 |
| **metrics** | ✅ 全齐 | 直接用，Grafana 看板配置 | — |
| **admin** | ⚠️ 路由骨架 | 完整 CRUD：scenarios/skills/campaigns/line-config/safety/rbac | 中 |

---

## 3. 关键设计决策（踩过坑才定下来的）

| 决策 | 为什么 | 文档位置 |
|------|--------|----------|
| **服务端可撤销会话**（JWT jti → `user_sessions` 表） | 纯 JWT 签发后无法吊销 | docs/admin-auth-implementation.md §2 |
| **允许多设备同时登录**（INSERT 新行不删旧行） | 强制单 token = 用户体验灾难 | 同上 |
| **租户隔离 fail-closed**（URL tenant_id vs claims.TenantID 必须 match） | 隔离失效 = 客户数据泄露 | 同上 §4.3 |
| **会话键复合化**（所有缓存 key = tenant_id + session_id） | 只用 session_id → 跨租户串话 | docs/boundary-checker-implementation.md |
| **ConfigStore 接口抽象**（YamlStore 实现 + atomic.Value） | 后续集群版加 EtcdStore 不用改业务代码 | architecture.md §2.1 |
| **boundary/trie + boundary/checker 独立包** | 六层防线 ~500 行，必须单独 | boundary 包 |
| **linegroup.LineGroupManager 信号量硬控** | 四层并发硬控最底层 | linegroup 包 |
| **nsbc route_group 直接透传** | AI Agent 不管 SIP trunk 选路，nsbc C 侧 rt_select 自己来 | linegroup 包 |

---

## 4. 启动方式

```bash
cd examples/event_client/go

# 前置: PostgreSQL 16+ + pgvector extension
psql -c "CREATE EXTENSION IF NOT EXISTS vector;" nsbc_agent

# 准备租户配置（新建 tenant-a.yaml）
mkdir -p config/tenants
cat > config/tenants/tenant-a.yaml << 'EOF'
tenant_id: tenant-a
name: "示例租户"
max_concurrent: 100

line_groups:
  group_mobile:
    route_group_name: "tenant_a_mobile"
    concurrent_limit: 100
    trunks:
      - trunk_name: "trunk_A"
        desired_share: 0.3
        max_concurrent: 30
      - trunk_name: "trunk_B"
        desired_share: 0.5
        max_concurrent: 50

scenarios:
  pre_sale:
    scenario_id: pre_sale
    name: "售前咨询"
    kind: inbound
    default_skill: product_inquiry
    skills:
      product_inquiry:
        skill_id: product_inquiry
        name: "产品咨询"
        system_prompt: "你是本公司产品咨询专家..."
        trigger_words: [产品, 规格, 功能, 参数]
        confidence_boost: 0.3

carrier_routes:
  - {name: "移动", pattern: "^1(3[4-9]|47)", line_group: "group_mobile"}
  - {name: "固话", pattern: "^0\\d{2,3}", line_group: "group_mobile"}
  - {name: "兜底", pattern: "^", line_group: "group_mobile"}
EOF

# 启动
go run ./ai_agent/cmd/agent \
  --pg-dsn "postgresql://localhost:5432/nsbc_agent?sslmode=disable" \
  --jwt-secret "$(openssl rand -hex 32)" \
  --config-dir ./config/tenants \
  --http-listen ":8080" \
  --asr mock --llm mock --tts mock

# Admin API（mock provider 也能响应）
curl http://localhost:8080/health
curl http://localhost:8080/health/detailed

# 创建 admin 用户（直接 SQL）
psql nsbc_agent -c "
INSERT INTO admin_users (username, password, role, tenant_id)
VALUES ('admin', '\$2a\$12\$...bcrypt_hash...', 'super_admin', NULL);
"
```

---

## 5. 真实 Provider 对接指引（高优先级剩余工作）

### 5.1 搬运 nway TCP 协议（ASR/TTS）

**现有代码位置**：`examples/event_client/go/ai_agent/main.go` 的 `handleCall()` 里 ASR/TTS 调用段 + `providers.go`。

**要做什么**：
1. 把 `main.go` 里 dial TCP → 发音频帧 → 收 ASR 文本的代码搬到 `internal/provider/nway_asr.go`
2. 把 `providers.go` 里的 `Provider` 接口和 `nwayDial` 函数适配成 `provider.ASRProvider`
3. 同理 TTS

**预期代码结构**：
```
internal/provider/
├── provider.go          ProviderPool + gobreaker（已有）
├── nway_asr.go          NWayASR 实现 ASRProvider 接口（待补）
├── nway_tts.go          NWayTTS 实现 TTSProvider 接口（待补）
├── ollama_llm.go        OllamaLLM 实现 LLMProvider（待补）
└── mock_providers.go    mockASR/mockLLM/mockTTS（cmd/agent/main.go 里，搬到这里）
```

### 5.2 nsbc-web `ai-request-dial` HTTP 调用

**API 契约**：nsbc-web `/api/v1/ai-request-dial`（详细字段看 docs/line-config-implementation.md）

**注入点**：
```go
// campaign/campaign.go — DialFn 类型
type DialFn func(ctx context.Context, campaign *CampaignConfig, record *NumberRecord) error

// cmd/agent/main.go 里构造:
scheduler := campaign.NewCampaignScheduler(..., lineMgr, func(ctx context.Context, c *CampaignConfig, r *NumberRecord) error {
    // 1. lineMgr.BuildDialRequest(ctx, r.Phone, ...) → route_group + 并发槽
    // 2. http.Post("https://nsbc-web/api/v1/ai-request-dial", dialReq)
    // 3. 并发槽 release 在 SSE CALL_END 里触发
    return nil
}, dncCheck)
```

---

## 6. 热更新架构

```
Admin UI 改配置 (tenants/:id/safety)
    │ PUT
    ▼
Admin API → pg UPDATE tenant_configs → pg_notify
    │ 或者
Admin UI 直接改 tenant-a.yaml
    │
    ▼
tenant.YamlStore (viper.OnConfigChange)
    │ callback
    ▼
TenantManager.Loopereload()
    │ config atomic.Value Store(newCfg)
    │ configCh close + 重建
    ▼
所有 runtime 模块读 atomic.Value (无锁)
    ├── SkillEngine.LoadScenarios()
    ├── BoundaryChecker (cfg 下一次 Check() 用新 SafetyConfig)
    ├── LineGroupManager.Reload()
    └── Session 下一轮对话
```

**零停机，在途会话不被打断，新配置只影响下一轮调用。**

---

## 7. 下一步实现路线图

```
Week 1: Provider 实现 + pg UserRepo + Admin API 完整 CRUD
  ↓
Week 2: SSE daemon 真实实现 + CampaignScheduler 跑通全链路
  ↓
Week 3: Session.RunTurn 完整串 SkillRouter + BoundaryChecker + LLM Chat + TTS
  ↓
Week 4: Badcase 闭环 + Grafana 看板 + 单元测试 + 压测
```

---

## 8. docs/ 文档索引

| 文档 | 内容 |
|------|------|
| requirements.md | 产品需求规格 v2.0 + 竞品矩阵 + 里程碑 |
| architecture.md | 分层架构图 + ProviderPool + ConfigStore 选型 |
| skill-design.md | Skill/Scenario/Flow JSON Schema + 3 套话术树 |
| admin-auth-implementation.md | **多账号登录** DDL + Go 伪代码 + RBAC |
| boundary-checker-implementation.md | **话术收敛六层防线**完整 Check() 代码 |
| line-config-implementation.md | **线路资源 × nsbc trunk** 三层映射 + 四层并发硬控 |

所有代码**严格对应文档规格**——实现和文档一致，改文档时同步改代码。
