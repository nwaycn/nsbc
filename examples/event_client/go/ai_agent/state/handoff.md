# AI Agent 商业版 — 工程交接文档

> 本文件是当前实现状态 + 后续填充指引，接手时先读。
>
> **最新会话交接（2026-12-25）**：[SESSION_HANDOFF_20261225.md](./SESSION_HANDOFF_20261225.md) — 三条 AI 链路接线、FlowEditor 树化、外呼媒体 relay 待修。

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

---

## 9. Admin 工作台专业设计器交付（2026-12-04 新增）

### 背景

原始 admin/admin.go 只有基础 Gin 路由骨架 + CRUD 挂载点，没有前端。本次交付将通用 DB CRUD 控制台升级为**专业 AI 客服运营工作台**。

### 两个 commit

```
commit 369827f — add admin DB console with generic CRUD for 51 tables
commit 7dcd3e5 — professional admin workspace with 7 design tools + SSE live observe
```

### 新增/修改文件

| 文件 | 类型 | 量 | 说明 |
|------|------|----|------|
| `internal/pg/crud.go` | 新建 | +887 行 | Repo[T] 泛型 + 51 表全量 DisplayName 中文名 + Module 分组 + route_path 辅助字段 |
| `internal/admin/crud.go` | 新建 | +335 行 | `registerDBRoutes[T]` 泛型，每表自动生成 6 端点 GET(list)/GET/POST/PUT/PATCH/DELETE |
| `internal/admin/observe.go` | 新建 | +440 行 | ObserveBus pub/sub + DBPoller 3s 轮询 + SSE endpoint |
| `internal/admin/crud-ui/index.html` | 新建 | +2800 行 | Alpine.js + Tailwind SPA，7 大专业设计器 + EventSource 实时观察台 |
| `internal/admin/admin.go` | 修改 | +22 行 | schema API 加 `display_name`/`route_path` · AuthMiddleware 支持 `?token=xxx` query param · SSE 路由注册 |
| `cmd/agent/main.go` | 修改 | +11 行 | InitObserveBus + Start(ctx) goroutine |

### 7 大专业设计器（前端）

| 表名 | 设计器 | 核心能力 |
|------|--------|----------|
| `scenarios` | sceneDesigner 🎯 | 4 Tab 基本/流程/高级/版本 · 可视化流程节点条: 开场→默认技能→意图路由→安全兜底→结束技能 · 开场问候变量支持 |
| `skills` | skillsDesigner 💬 | 4 Tab 角色/触发词/对话/高级 · System Prompt 大编辑框 · 标签化触发词（回车加 × 删）· 置信度滑块 0-100% |
| `boundary_events` | safetyDesigner 🛡️ | 2 Tab 配置/预览 · 8 种规则类型（敏感词/涉政/辱骂/欺诈/转人工/投诉/信息泄露/自定义）· **触发预览即时验证**（输入测试话术看规则会不会命中） |
| `agent_sessions` | observeDesigner 👂 | **实时 SSE** · 时间轴对话视角（绿=客户 / 紫=AI / 黄=系统事件）· 意图/技能徽章 · BADCASE 高亮 · 左侧状态过滤 |
| `campaigns` | campaignDesigner 📞 | 3 Tab 基本/时间/意图 · 5 指标卡片（计划/已拨/接通/成功率/并发）· 进度条 · 一键启动/暂停 · 时间窗口预览网格 |
| `contacts` | contactDesigner 👥 | 渐变头像首字母 · A/B/C/D 意向等级下拉 · 来源标签 · 搜索过滤 |
| `knowledge_bases` | kbDesigner 📚 | 4 指标卡片（文档/切片/切片大小/重叠字数）· Embedding 模型输入 · 索引状态徽章 · 关联文档列表 · 一键重新索引 |
| 其他 44 表 | 通用 CRUD 📋 | 自动回退 registerDBRoutes 泛型端点 |

### 关键踩坑（必须记住）

| 坑 | 原因 | 解法 |
|---|---|---|
| **InitObserveBus 顺序** | 第一次写在 NewRouter 之后 → 路由注册时 GlobalObserveBus() 返回 nil → 整个 SSE handler 被跳过，日志里出现 WARN "GlobalObserveBus is nil" | **InitObserveBus(pool) 必须在 NewRouter() 之前** |
| **EventSource 无 Authorization header** | 浏览器 EventSource API 不允许自定义 header，AuthMiddleware 只查 header → SSE 被拦 401 | AuthMiddleware 加 query param `?token=xxx` fallback，前端 Alpine 自动拼接 |
| **Alpine.$persist 不是 Alpine 3 API** | 原始代码用了 Alpine 2 的 `Alpine.$persist(false)`，Alpine 3 CDN 没有 → Alpine 初始化直接抛 TypeError → 后续所有 Alpine.data() 注册中断 → 所有字段 undefined | 删掉 persist 插件 CDN，用原生 localStorage.getItem/setItem 代替 |
| **route_path vs table_name** | `agent_session_events` (下划线) 不能直接拼 URL，后端路由注册用的是 `agent-session-events` (短横线) | schema API 加 `route_path: strings.ReplaceAll(name, "_", "-")` 字段，前端用它拼 URL |
| **DB Poller 不依赖 Session 写表** | session.Session 当前不写 agent_session_events 表 → 观察台靠 3s poller 兜底，只要 DB 有新行就能推 | 这是**设计正确** — 不依赖谁在写 DB |
| **AuthMiddleware 双路径** | header 正常 fetch/ajax 走 Authorization，EventSource 走 query param | 两者都支持，代码里先查 header，再 fallback query |
| **agent_sessions 必须有 updated_at 列** | observe.go DBPoller 靠 `SELECT MAX(updated_at)` 做 agent_sessions 增量识别，旧 DB 没这列 → 永远走 fallback `NOW()` | schema.go 已补 `ALTER TABLE agent_sessions ADD COLUMN IF NOT EXISTS updated_at TIMESTAMPTZ DEFAULT NOW()`；FinishSession UPDATE 时显式写 `updated_at = NOW()` |
| **OnSessionFinish prevState 抓时机** | 先置 `State=Ended` 再抓 prevState → `termination_reason` 判断 transfer 时永远 false（prevState 已经是 Ended） | **在置 `s.Sess.State = StateEnded` 之前**先抓 `prevState := s.Sess.State` |
| **DB writer goroutine 必须加 recover()** | fireEvent / OnSessionUpsert / OnSessionFinish 都是 goroutine + context.Background()，repo 内部 panic 会炸 Session.Run 主循环 | 每个 goroutine 加 `defer func() { _ = recover() }()` |
| **Ollama Ready() 用 TCP dial** | HTTP GET /api/tags 健康检查 1s+ 延迟，而且 Ollama 没启动就会返回连接错误但信息不够准 | 用 3s timeout TCP dial 直接探活 host:port，比 HTTP 轻量 |

### SSE 实时架构（Session DB writer 已接入）

```
Session.Run() / RunTurn() / speak() / Transfer()
  ├── OnSessionUpsert   ──► agent_sessions (INSERT status=listening)
  ├── fireEvent() ×7    ──► agent_session_events (流水: asr_done / llm_done / tts_start / tts_done / boundary_blocked / transfer_start / session_end)
  └── OnSessionFinish   ──► agent_sessions (UPDATE final snapshot + updated_at=NOW())
         │
         ▼
DB (PostgreSQL)
  ├── agent_session_events  → pollEventTable(event_id > last_id, 3s, max 200 rows)  ← event_id BIGSERIAL
  └── agent_sessions        → pollSessionTable(updated_at epoch > last, 3s)          ← updated_at TIMESTAMPTZ ✓
         │
         ▼
  ObserveBus goroutine — broadcast() 带缓冲 channel 64, 消费者慢自动丢最旧
         │
         ▼
  SSE Handler (Gin) — text/event-stream, 15s ": keepalive\n\n" 心跳
  GET /admin/v1/stream/observe?tenant=acme&token=xxx
         │
         ▼
  前端 EventSource — hello/agent_session_events/agent_sessions 事件监听
  observeDesigner.connectSSE() Alpine init 时自动连接
```

### 远端部署

```bash
# SSH
10.0.0.80:22322  root / Nway@2025

# Binary 位置
/home/github/nsbc/examples/event_client/go/ai_agent/cmd/agent/agent

# Restart (幂等)
bash /tmp/restart.sh

# Admin
http://10.0.0.80:8080/  admin / admin123

# 实时数据验证
curl -N -m 5 "http://10.0.0.80:8080/admin/v1/stream/observe?token=..."
# → event: hello
#   data: {"status":"connected", "subscribe":1, ...}
```

### Session 写 DB 已实现（callback injection 模式）

**已接入 4 条写入链路**，全部 fire-and-forget goroutine + `context.Background()` + 2s timeout + `defer recover()`：

| 回调 | 触发点 | 写入表 | SQL 语义 |
|------|--------|--------|----------|
| `OnSessionUpsert` | `NewSession()` 后立即 | `agent_sessions` | `INSERT ... ON CONFLICT (session_id) DO NOTHING` — status=listening |
| `OnSessionFinish` | `Run()` defer 结束前（先抓 prevState） | `agent_sessions` | `UPDATE ... SET end_at, duration_ms, status, final_intent, badcase, termination_reason, updated_at = NOW()` |
| `OnSessionEvent`  | `fireEvent()` 每次调用 | `agent_session_events` | `INSERT ON CONFLICT (session_id, seq) DO NOTHING` — 7 种事件类型 × seq 原子递增 |
| `BadcaseCollector` | `BoundaryResult!Passed` 时 | `boundary_events` | INSERT — 独立 goroutine（原有） |

**解耦设计**：`session.Session` 不 import `pg` 包。所有 PG repo 都由 `cmd/agent/main.go` 组装，通过函数字段注入到 `SessionDeps`。这样 session 层可以在测试里用 stub repo 替换。

**关键约束**：agent_sessions 表必须有 `updated_at` TIMESTAMPTZ 列（`schema.go` ALTER TABLE 已补 IF NOT EXISTS）。`observe.go` DBPoller 靠它做增量识别——没这列永远走 fallback。

### 本轮新增/修改文件

| 文件 | 类型 | 量 | 说明 |
|------|------|----|------|
| `internal/pg/session_repo.go` | **新建** | +110 行 | `UpsertSession` + `FinishSession` + `FinishFields` — agent_sessions 主表生命周期 |
| `internal/pg/session_event_repo.go` | **新建** | +65 行 | `Save` — agent_session_events 流水表写入 |
| `internal/provider/ollama.go` | **新建** | +165 行 | 纯 stdlib HTTP POST `/api/chat`，完整 messages 历史 + temperature option + TCP dial 健康检查 |
| `docs/grafana-dashboard.json` | **新建** | +250 行 | 9 类 Prometheus 指标的 Grafana 面板 JSON，直接 Import |
| `internal/session/session.go` | 修改 | +119 行 | 新增 `OnSessionUpsert`/`OnSessionFinish` 回调字段 + `fireEvent` 辅助 + 7 个事件打点 + NewSession/Run defer 触发点 |
| `cmd/agent/main.go` | 修改 | +105 行 | `sessionRepo`/`sessionEventRepo` 注入 + Ollama driver 接入 + 3 个新 LLM flags (`--llm-addr` `--llm-model` `--llm-api-key`) |
| `internal/admin/admin.go` | 修改 | +20 行 | `GET /tenants/:tid/badcases` 从占位 → 真实调用 `BadcaseRepo.AggregateByType` |
| `internal/pg/schema.go` | 修改 | +2 行 | agent_sessions 补 `updated_at TIMESTAMPTZ DEFAULT NOW()` + ALTER TABLE upgrade 分支 |

### 剩余未做（本轮之后）

- Badcase 学习闭环 — LLM 生成 trigger_words 建议 + Postgres INSERT 自动写 knowledge_chunks
- 单元测试 — session / session_repo / ollama 基础 UT
- OpenAI/DeepSeek LLM 驱动 — `main.go` case "openai" 预留（当前 mock fallback）
- state.json / handoff.md 更新后提交 git commit


所有代码**严格对应文档规格**——实现和文档一致，改文档时同步改代码。
