# NSBC AI Agent 商业版 — 技术架构设计

> 版本：v1.0  |  日期：2026-12-03

---

## 1. 总体架构（v2.0 — 对标百应 Gravity Agentic OS / avavox）

### 1.1 分层视图

```
┌──────────────────────────────────────────────────────────────────────────────┐
│                       管理面 (Control Plane) v2.0                             │
│                                                                               │
│  ┌─────────────┐  ┌──────────────┐  ┌──────────────────────────────────────┐ │
│  │  Admin HTTP  │  │ Config Store │  │        Web UI (内嵌) v2.0             │ │
│  │   Server     │  │ PostgreSQL   │  │  Dashboard · Tenants · Scenarios    │ │
│  │              │  │ + pgvector   │  │  🆕 Flow Designer (拖拽编排)        │ │
│  │              │  │              │  │  🆕 Flow Designer (拖拽编排)        │ │
│  │              │  │              │  │  🆕 Campaign Manager (外呼任务)     │ │
│  │              │  │              │  │  🆕 Intent Analyzer (72 意图)       │ │
│  │              │  │              │  │  🆕 Voice Cloning Studio            │ │
│  │              │  │              │  │  🆕 Badcase Lab (话术自学习)         │ │
│  │              │  │              │  │  🆕 AB Test Console                  │ │
│  └────────┬─────┘  └──────┬───────┘  └──────────────────────────────────────┘ │
│           │               │                                                    │
│           ▼               ▼                                                    │
│  ┌─────────────────────────────────────────────────────────────────────────┐  │
│  │                       Tenant Manager (租户管理器)                        │  │
│  │  租户注册 · 配置加载 · 热更新 · 租户隔离 · 并发限流 · 健康检查 · 配额       │  │
│  └─────────────────────────────────────────────────────────────────────────┘  │
└──────────────────────────────────┬───────────────────────────────────────────┘
                                   │ 每租户一个独立 Agent Runtime
                                   ▼
┌──────────────────────────────────────────────────────────────────────────────┐
│                  数据面 (Data Plane) — Per Tenant                            │
│                                                                              │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │ 🆕 Outbound Campaign Engine (外呼任务引擎)                              │ │
│  │  Campaign 调度 · 预览/预测式呼叫 · 号码池 · DNC 过滤 · 重拨策略 · 监控   │ │
│  │  ┌───────────────┐  ┌───────────────┐  ┌────────────────────────────┐ │ │
│  │  │ CampaignSched │  │ NumberPoolMgr │  │ 🆕 TelephonyLineManager     │ │ │
│  │  │ uler          │  │ DNC Filter    │  │ (中继/运营商分流/线路健康)   │ │ │
│  │  └──────┬────────┘  └──────┬────────┘  └─────────────┬──────────────┘ │ │
│  └─────────┼──────────────────┼─────────────────────────┼────────────────┘ │
│            │                  │                         │                    │
│            ▼                  ▼                         ▼                    │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │  🆕 SSE + Campaign Unified Gateway (事件 + 外呼 统一入口)              │ │
│  │  SSE: 多 API Key 负载 · 事件去重 · CALL_ANSWERED 路由                   │ │
│  │  Outbound: Campaign 调度触发起外呼 → nsbc-web api-dial → CALL_ANSWERED │ │
│  └───────────────────────────────┬────────────────────────────────────────┘ │
│                                  │                                           │
│                                  ▼                                           │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                  Session Manager (会话管理器) v2.0                      │ │
│  │  Session 创建 · 状态机驱动 · Skill 路由 · Provider 调度 · 人机协同       │ │
│  │                                                                         │ │
│  │  ┌────────────────┐  ┌──────────────────────────────────────────────┐ │ │
│  │  │  Session FSM   │  │          🆕 Skill Engine v2.0               │ │ │
│  │  │  (多轮状态机)  │  │  🆕 Intent Engine (72 意图+12 情绪)           │ │ │
│  │  │                │  │     · 动态多意图识别                          │ │ │
│  │  │                │  │     · 追问式多轮                              │ │ │
│  │  │                │  │  Skill Router · Skill Execution              │ │ │
│  │  │                │  │  🆕 Flow Designer 编排执行                   │ │ │
│  │  └───────┬────────┘  └───────────────────┬──────────────────────────┘ │ │
│  │          │                               │                             │ │
│  │          ▼                               ▼                             │ │
│  │  ┌─────────────────────────────────────────────────────────────────┐  │ │
│  │  │          Boundary Checker (业务收敛检查器)                      │  │ │
│  │  │  黑名单 · 置信度门控 · 承诺检测 · 知识门禁 · 越权词库           │  │ │
│  │  └─────────────────────────────────────────────────────────────────┘  │ │
│  └──────────────────────────────────┬─────────────────────────────────────┘ │
│                                     │                                        │
│                                     ▼                                        │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │                   Provider Pool (Provider 池) v2.0                     │ │
│  │  ┌────────────┐  ┌────────────┐  ┌────────────────────────────────┐  │ │
│  │  │ ASR Pool   │  │ LLM Pool   │  │ TTS Pool                       │  │ │
│  │  │ ✅复用nasr │  │ 多 Profile  │  │ ✅复用ntts 多voice              │  │ │
│  │  │ client+熔断│  │            │  │ (不同 Scenario 绑不同 voice)     │  │ │
│  │  └────────────┘  └────────────┘  └────────────────────────────────┘  │ │
│  └────────────────────────────────────────────────────────────────────────┘ │
│                                     │                                        │
│                                     ▼                                        │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │              Audio Transport + Telephony (音频 + SIP)                    │ │
│  │  WebSocket · HTTP Polling · Barge-in · 节奏播放 · SIP BYE / HOLD        │ │
│  └────────────────────────────────────────────────────────────────────────┘ │
│                                     │                                        │
│                                     ▼                                        │
│  ┌────────────────────────────────────────────────────────────────────────┐ │
│  │ 🆕 Post-Call Pipeline (通话后处理流水线)                                │ │
│  │  通话摘要生成 · 意向分级 A/B/C/D/E · CRM/Webhook/企微推送 · Badcase 入队  │ │
│  │  外呼结果回写 · AI 质检评分 · 热词统计                                   │ │
│  └────────────────────────────────────────────────────────────────────────┘ │
└──────────────────────────────────────────────────────────────────────────────┘
                                     │
                                     ▼
                    ┌──────────────────────────┐
                    │  nsbc-web + nsbcd + SIP  │
                    │  (中继/B2BUA/拨号/线路管理)│
                    └──────────────────────────┘

     ┌─────────────────────────────── 横切能力 v2.0 ───────────────────────────────┐
     │  ┌──────────┐  ┌───────────┐  ┌──────────┐  ┌──────────────────────────┐  │
     │  │ 日志      │  │ 指标       │  │ Trace     │  │ 🆕 Badcase Learning Loop  │  │
     │  │ (zap)    │  │(Prometheus)│  │ (OTel)    │  │ (每周分析→新skill建议→热更新)│  │
     │  └──────────┘  └───────────┘  └──────────┘  └──────────────────────────┘  │
     └─────────────────────────────────────────────────────────────────────────────┘
```

### 1.2 模块关系（v2.0 扩展）

```
main.go (入口)
  │
  ├── 🆕 campaign_engine.go     # 外呼任务系统（v2.0 新增）
  │     ├── campaign_scheduler.go    # Campaign 调度（预览/预测式呼叫）
  │     ├── number_pool.go           # 号码池管理 + CSV/CRM 导入
  │     ├── dnc_filter.go            # DNC + 运营商黑名单 + 频率限制
  │     ├── retry_strategy.go        # 重拨策略（按失败原因区分）
  │     ├── campaign_monitor.go      # 任务监控（接通率/意向率/并发）
  │     └── telephony_line_mgr.go    # 线路管理（中继/运营商分流/健康监控）
  │
  ├── tenant_manager.go          # 租户生命周期
  │     ├── config_store.go      # 配置持久化（SQLite + watch）
  │     ├── event_bus.go         # 租户间不共享事件，每租户独立 SSE
  │     └── tenant_runtime.go    # 每租户一个 runtime 结构体
  │
  ├── session_manager.go         # Per Tenant
  │     ├── session_fsm.go       # 会话状态机（多轮 + 人机协同模式）
  │     ├── session_context.go   # 会话上下文（chat history / variables / 🆕 intent_level）
  │     └── skill_engine.go      # Skill 引擎
  │           ├── skill_router.go   # 🆕 意图引擎（72 意图 + 12 情绪 + 动态多意图）
  │           ├── skill_executor.go # Skill 执行（Prompt + RAG + LLM + Flow 编排）
  │           ├── boundary.go       # 业务收敛检查
  │           └── 🆕 flow_engine.go # Flow Designer 编排执行器（条件分支/变量提取/API调用）
  │
  ├── providers.go               # ASR / LLM / TTS 接口 + 实现（扩展）
  │     ├── provider_pool.go     # 主备 + 熔断 + 限流
  │     ├── provider_circuit.go  # 熔断器（gobreaker）
  │     ├── provider_config.go   # 配置驱动的 Provider 工厂
  │     └── nasr_client.go       # ✅ 复用 v1.0 简易版 nway-asr-tcp 客户端
  │     └── ntts_client.go       # ✅ 复用 v1.0 简易版 nway-tts-tcp 客户端
  │     └── whisper_provider.go  # 复用 v1.0 已有
  │     └── elevenlabs_provider.go # 复用 v1.0 已有
  │
  ├── transport.go               # HTTP / WebSocket 音频传输
  │     ├── ws_transport.go      # （复用现有实现）
  │     ├── http_transport.go
  │     └── bargein.go           # VAD barge-in 检测
  │
  ├── admin.go                   # 管理面 HTTP server + Web UI
  │     ├── admin_api.go         # /admin/v1/* REST API
  │     ├── admin_auth.go        # JWT 鉴权 + RBAC
  │     └── 🆕 admin_flow_designer.go  # Flow Designer 后端 API
  │     └── 🆕 admin_campaign.go       # 外呼任务管理 API
  │     └── 🆕 admin_badcase.go        # Badcase Lab API
  │
  ├── knowledge.go               # RAG 集成
  │
  ├── 🆕 intent_engine.go        # v2.0 新增：72 意图分类 + 12 情绪识别 + 多信号融合打分
  │     ├── intent_catalog.go    # 意图/情绪分类体系定义
  │     ├── emotion_analyzer.go  # 情绪识别
  │     └── intent_scorer.go     # 多信号融合意向分级（A/B/C/D/E）
  │
  ├── 🆕 post_call_pipeline.go   # v2.0 新增：通话后处理
  │     ├── summary_generator.go # AI 自动生成通话摘要
  │     ├── crm_pusher.go        # CRM/Webhook/企微/短信推送
  │     ├── badcase_collector.go # Badcase 自动收集 + 每周分析
  │     └── quality_inspector.go # 自动质检（关键词 + 规则）
  │
  └── observability.go           # 横切
        ├── logger.go            # zap 初始化 + context 注入
        ├── metrics.go           # Prometheus registry（🆕 外呼/意向/Badcase 指标）
        ├── trace.go             # OpenTelemetry
        └── health.go            # /health endpoint
```

---

## 2. 核心组件设计

### 2.1 Tenant Manager

#### 2.1.1 职责

- 加载所有租户配置
- 为每个租户启动独立的 `TenantRuntime`
- 监听配置变更 → 热更新 Runtime
- 租户级健康检查（心跳 / SSE 连接状态）
- 并发限流（信号量 per-tenant）

#### 2.1.2 关键数据结构

```go
// TenantManager — 全局单例
type TenantManager struct {
    mu       sync.RWMutex
    tenants  map[string]*TenantRuntime  // tenant_id → runtime
    store    ConfigStore                // 配置存储后端
    logger   *zap.Logger
}

// TenantRuntime — 每租户一个，独立 goroutine 池
type TenantRuntime struct {
    TenantID     string
    Config       TenantConfig     // 当前生效配置
    configVer    int64            // 配置版本号
    configCh     chan int64       // 热更新通知（版本号递增时发送）

    // 事件接入
    keys         []ApiKey         // 多 API Key（多 nsbc-web 实例）
    sseClients   []*SSEClient     // 每 key 一个 SSE 连接
    sseEvents    chan SSEEvent    // 合并后的事件流

    // 会话管理
    sessionMgr   *SessionManager

    // 资源控制
    callSem      chan struct{}    // 并发限流信号量
    activeCalls  atomic.Int64
    memBudget    atomic.Int64    // 内存预算（字节）

    // 状态
    status       TenantStatus
    startedAt    time.Time
    lastSSEOK    time.Time
}

type TenantConfig struct {
    // Provider 配置
    Providers ProviderConfig `json:"providers"`
    // 场景配置
    Scenarios map[string]*Scenario `json:"scenarios"`
    // 安全收敛
    Safety    SafetyConfig `json:"safety"`
    // 知识库
    Knowledge KnowledgeConfig `json:"knowledge"`
    // 并发上限
    MaxConcurrentCalls int `json:"max_concurrent_calls"`
    // 内存预算（字节）
    MemoryBudgetBytes int64 `json:"memory_budget_bytes"`
}
```

#### 2.1.3 热更新机制

```
Config Store (etcd / 文件)
       │
       │ watch / inotify
       ▼
TenantManager.watchLoop()
       │
       │ 读取新版本（CAS / 版本号比较）
       ▼
TenantRuntime.reload(newConfig)
       │
       ├── 替换 Config 字段（原子读）
       ├── 发送版本号到 configCh（阻塞 1 字节即可）
       │   → 所有 Session 收到后 → 重新读取当前生效的 Scenario/Skill
       │
       └── 按需重建：
           ├── SSE 连接：api_key 变更 → 重连
           ├── Provider Pool：provider 配置变更 → 重建（不影响在途请求）
           └── Knowledge Base：kb_id 变更 → 重建索引
```

热更新原子性保证：
- 配置对象用 `atomic.Value` 存储，读无锁
- 新会话直接读最新配置
- 在途会话在下次 `configCh` 通知后 → 重新解析 skill_tree（只替换，不中断当前对话）

#### 2.1.4 Admin 多账号登录（RBAC + JWT + 服务端可撤销会话）

**设计原则**（参考经验 #928178 多设备登录教训 + #626104 租户隔离越界教训）：
1. **服务端可撤销会话**（不走纯 JWT 黑盒）——支持 logout / 踢下线 / 禁用账号后立即失效
2. **允许多设备同时登录**（不强制单 token）——每个登录产生独立 session 行
3. **租户隔离 fail-closed**——任何请求缺失 tenant_id 或角色不匹配 → 直接拒绝
4. **会话键复合化**——会话索引 = `tenant_id + user_id + session_id`，避免跨租户串话

##### 用户 / 角色 / 会话 数据模型

```sql
-- 用户表
CREATE TABLE admin_users (
    user_id     BIGSERIAL PRIMARY KEY,
    username    VARCHAR(64) UNIQUE NOT NULL,
    password    VARCHAR(255) NOT NULL,          -- bcrypt hash
    email       VARCHAR(128),
    role        VARCHAR(16) NOT NULL,           -- super_admin | tenant_admin | operator | viewer
    tenant_id   VARCHAR(64),                     -- NULL=全局 super_admin; 非 NULL=租户专属
    status      VARCHAR(16) DEFAULT 'active',   -- active | suspended | deleted
    last_login  TIMESTAMPTZ,
    created_at  TIMESTAMPTZ DEFAULT NOW()
);
CREATE INDEX ON admin_users (tenant_id, status);

-- 服务端可撤销会话表（参考经验 #928178）
CREATE TABLE user_sessions (
    session_id  VARCHAR(64) PRIMARY KEY,        -- 存 JWT 的 jti claim
    user_id     BIGINT NOT NULL REFERENCES admin_users(user_id),
    tenant_id   VARCHAR(64),                     -- 冗余存储，加速验证 + 越界检测
    device_id   VARCHAR(128),                   -- 设备指纹（UA + IP 哈希），可选
    device_info JSONB,                           -- {"user_agent": "...", "ip": "...", "os": "..."}
    created_at  TIMESTAMPTZ DEFAULT NOW(),
    expires_at  TIMESTAMPTZ NOT NULL,            -- 与 JWT exp 对齐
    revoked_at  TIMESTAMPTZ,                     -- logout 时写入 = 立即失效
    revoked_reason VARCHAR(32)                  -- logout | password_changed | admin_kick | session_expired
);
CREATE INDEX ON user_sessions (user_id, revoked_at);
CREATE INDEX ON user_sessions (tenant_id);      -- 租户级批量踢下线
```

##### 登录 / 登出 / Token 验证流程

```
=== 登录 ===
POST /admin/v1/auth/login
  body: {username, password}
  
  1. bcrypt.CompareHashAndPassword() 校验密码
  2. user.status == 'suspended' → 拒绝
  3. 生成 session_id (jti) + access_token (JWT, 2h) + refresh_token (JWT, 7d)
  4. INSERT user_sessions 一行（jti, user_id, tenant_id, expires_at）
  5. 返回 {access_token, refresh_token, expires_at}
  
  ✅ 多设备: 每次登录 INSERT 新行，不删旧行 → 多设备同时在线
  ✅ 踢下线: Admin 调 DELETE /admin/v1/sessions/{session_id} → revoked_at 非空 → JWT 验证时查库拒绝

=== Token 验证中间件（每个请求都过）===
Authorization: Bearer <jwt>
  
  1. Parse JWT → 提取 claims {jti, sub=user_id, tenant_id, role}
  2. PG 查询: SELECT revoked_at, expires_at FROM user_sessions WHERE session_id=jti
  3. revoked_at IS NOT NULL → 401 "会话已失效"
  4. expires_at < now() → 401 "会话已过期" + 自动清理
  5. role / tenant_id 写入 context → 后续 handler 只读 context，不读 body params
  6. user.status == 'deleted' → 401
  
  ✅ fail-closed: 任何查不到 / 过期 / revoked → 401，绝不放行
  ✅ 角色透传: context 里带 role+tenant_id → handler 里直接用，不拼参数

=== 登出 ===
POST /admin/v1/auth/logout
  1. 从 JWT jti 找到 session_id
  2. UPDATE user_sessions SET revoked_at=NOW(), revoked_reason='logout' WHERE session_id=jti
  3. 返回 200
  → 该 token 后续请求全部被拦截

=== Token 刷新 ===
POST /admin/v1/auth/refresh
  body: {refresh_token}
  1. 验证 refresh_token（同样查 user_sessions）
  2. 生成新 access_token（jti 新的）
  3. INSERT user_sessions 新行
  4. 旧 access_token 的 session 保持 active（不强制踢，等自然过期）

=== 管理员踢下线 ===
DELETE /admin/v1/sessions/{session_id}
DELETE /admin/v1/sessions?user_id=123          // 踢某用户所有设备
DELETE /admin/v1/tenants/{tenant_id}/sessions  // 踢某租户所有管理员 → 租户紧急冻结

  统一: UPDATE user_sessions SET revoked_at=NOW(), revoked_reason='admin_kick' WHERE ...
```

##### RBAC 权限矩阵 + 租户隔离（参考经验 #626104 隔离越界教训）

```
┌───────────────┬──────────┬──────────┬──────────┬──────────┬──────────┐
│ API            │ super    │ tenant   │ operator │ viewer   │ 隔离检查 │
│                │ _admin   │ _admin   │          │          │          │
├───────────────┼──────────┼──────────┼──────────┼──────────┼──────────┤
│ POST /tenants  │ ✅       │ ❌       │ ❌       │ ❌       │ —        │
│ GET  /tenants  │ 全部     │ 自己租户 │ 自己租户 │ 自己租户 │ 强制     │
│ PUT  /tenants  │ 全部     │ 自己租户 │ ❌       │ ❌       │ tenant_id│
│ DELETE /tenants│ ✅       │ ❌       │ ❌       │ ❌       │ —        │
├───────────────┼──────────┼──────────┼──────────┼──────────┼──────────┤
│ CRUD scenarios │ 全部     │ 自己租户 │ 自己租户 │ ❌       │ tenant_id│
│ CRUD skills    │ 全部     │ 自己租户 │ 自己租户 │ ❌       │ tenant_id│
│ CRUD campaigns │ 全部     │ 自己租户 │ 自己租户 │ ❌       │ tenant_id│
│ GET  logs      │ 全部     │ 自己租户 │ 自己租户 │ 自己租户 │ tenant_id│
│ POST sms       │ 全部     │ 自己租户 │ ❌       │ ❌       │ tenant_id│
│ 启动/暂停任务  │ 全部     │ 自己租户 │ 自己租户 │ ❌       │ tenant_id│
├───────────────┼──────────┼──────────┼──────────┼──────────┼──────────┤
│ /metrics       │ ✅       │ ✅       │ ✅       │ ✅       │ —        │
│ /health        │ ✅       │ ✅       │ ✅       │ ✅       │ —        │
└───────────────┴──────────┴──────────┴──────────┴──────────┴──────────┘

隔离检查实现（fail-closed）:
  Handler 内拿到 tenant_id 有两个来源：
    A) URL path param  (e.g. /tenants/{tenant_id}/...)
    B) JWT claims 里的 tenant_id
  
  规则:
    super_admin:  A 可以是任何 tenant_id
    tenant_admin/operator/viewer:  A 必须 == B，否则 403 "无权访问该租户"
  
  Go 代码实现:
    func RequireTenantMatch(c *gin.Context) {
        claims := c.MustGet("claims").(*AuthClaims)
        urlTenant := c.Param("tenant_id")
        if urlTenant != "" && urlTenant != claims.TenantID {
            c.AbortWithStatusJSON(403, gin.H{"error": "tenant_mismatch"})
            return
        }
        c.Next()
    }
  
  ✅ 防跨租户越界：URL 写 /tenants/tenant_B/scenarios 但 JWT 是 tenant_A → 403
  ✅ fail-closed：claims.TenantID 为空（非法 JWT）→ 也 403
```

##### Token Payload 结构

```go
// 统一 JWT claims 结构（不要用 map，强类型，避免经验 #626104 的 map/struct 混用）
type AuthClaims struct {
    jwt.RegisteredClaims
    UserID    int64  `json:"uid"`
    TenantID  string `json:"tid"`     // 冗余但关键：快速越界检查
    Role      string `json:"role"`    // super_admin / tenant_admin / operator / viewer
    Username  string `json:"uname"`
}

// JWT Header 中 jti = session_id（用于查 user_sessions 表验证 revoked）
```

##### 定期清理

```
定时任务（cron/v3，每天凌晨 3 点）:
  DELETE FROM user_sessions WHERE expires_at < NOW() - INTERVAL '1 day'
  
避免 user_sessions 表无限膨胀。
```

### 2.2 SSE Event Gateway

#### 2.2.1 多 API Key 负载均衡

```
TenantRuntime.keys = [
  {base: "nsbc-web-1.local", token: "xxx", weight: 2},  // 66% 流量
  {base: "nsbc-web-2.local", token: "yyy", weight: 1},  // 33% 流量
]

→ 为每个 key 启一个 SSE 客户端 → 事件汇合到一个 channel
→ 用 call_id 去重（同一通电话可能从两个 key 都收到事件，只处理一次）
```

#### 2.2.2 事件路由

```go
type SSEEventRouter struct {
    seen    sync.Map  // call_id → struct{}（去重）
    tenant  *TenantRuntime
}

func (r *SSEEventRouter) route(ev SSEEvent) {
    callID := ev.Fields["call_id"].(string)

    // 去重：同一 call_id 已处理过 CALL_ANSWERED → 忽略后续重复
    if ev.Domain == "CALL_ANSWERED" {
        if _, loaded := r.seen.LoadOrStore(callID, struct{}{}); loaded {
            return
        }
    }

    r.tenant.sessionMgr.handleEvent(ev)
}
```

#### 2.2.3 SSE 重连

```go
type SSEClient struct {
    url       string
    headers   map[string]string
    reconnect chan struct{}   // 触发重连
    backoff   int             // 当前退避秒数
    maxBackoff int            // 30s
}

// RunLoop
//   1. Connect()
//   2. IterEvents() → channel
//   3. 断开 → 指数退避重连
//      重连期间 Session Manager 继续处理已在途的通话（不受影响）
//   4. 重连成功后，未收到 CALL_END 的 call_id 重新触发 CALL_ANSWERED 事件
```

### 2.3 Session Manager

#### 2.3.1 职责

- 创建/销毁 Session
- 维护 Session FSM
- 调度 Skill Engine
- 调用 Provider Pool
- 调用 Boundary Checker

#### 2.3.2 关键流程

```
Session Manager.runLoop() {
    for {
        select {
        case ev := <-tenant.sseEvents:
            switch ev.Domain {
            case "AI_SESSION_OPENED":
                // 记录：该 call_id 有 AI session
            case "CALL_ANSWERED":
                // 确认有 AI_SESSION_OPENED → 创建 Session
                if !sessionMgr.hasAISession(callID) { continue }
                if !tenant.callSem.Acquire() {
                    // 超过并发上限 → 记录告警，让 nsbcd 继续走普通呼叫流程
                    log.Warn("并发超限，跳过")
                    continue
                }
                session := newSession(callID, tenant, scenario)
                go session.run()
            case "CALL_END":
                sessionMgr.stopSession(callID)
            }
        case <-tenant.statusChanged:
            if tenant.status == SUSPENDED {
                // 拒绝新 Session，在途继续
            }
        }
    }
}

Session.run() {
    sessionCtx := &SessionContext{...}

    // 状态机：GREETING → LISTENING → ...
    fsm := NewSessionFSM(sessionCtx)

    for state := range fsm.StateChan() {
        switch state {
        case GREETING:
            audio := scenario.welcomeAudio()  // 优先预合成
            if audio == nil {
                audio = tenant.providerPool.tts.Synthesize(scenario.Greeting)
            }
            audioTransport.send(audio)
            fsm.Transition(LISTENING)

        case LISTENING:
            vadLoop()  // 主 VAD loop（复用现有逻辑）

        case ASR_WAITING:
            transcript := tenant.providerPool.asr.Transcribe(sentenceBuf)
            sessionCtx.Stats.ASRLatency = ...

        case SKILL_ROUTING:
            skill, confidence, vars := skillEngine.Route(transcript, scenario)
            if confidence < scenario.Skills[skill].ConfidenceThreshold {
                // 尝试 fallback
            }
            sessionCtx.CurrentSkill = skill
            sessionCtx.Confidence = confidence
            sessionCtx.Variables.Merge(vars)
            fsm.Transition(SKILL_EXECUTION)

        case SKILL_EXECUTION:
            reply := skillEngine.Execute(sessionCtx)  // Prompt + RAG + LLM
            fsm.Transition(BOUNDARY_CHECK)

        case BOUNDARY_CHECK:
            if boundary.Check(reply, sessionCtx, tenant.config.Safety) {
                fsm.Transition(TTS_PLAYING)
            } else {
                // 收敛触发：reject / fallback / transfer
                boundary.Execute(reply, sessionCtx)
            }

        case TTS_PLAYING:
            audio := tenant.providerPool.tts.Synthesize(reply.Text)
            audioTransport.sendPaced(audio, bargeIn)
            fsm.Transition(LISTENING)

        case TRANSFER:
            tenant.transfer(sessionCtx.CallID, sessionCtx.TransferDest)
            fsm.Transition(SESSION_END)

        case HANGUP:
            tenant.hangup(sessionCtx.CallID)
            fsm.Transition(SESSION_END)

        case SESSION_END:
            sessionMgr.cleanup(sessionCtx)
            tenant.callSem.Release()
            emitCDRExtension(sessionCtx)
            return
        }
    }
}
```

### 2.4 Skill Engine

#### 2.4.1 Skill Router

```
意图识别 = 关键词快速匹配 OR LLM 分类

关键词路径（快，确定性）:
    trigger_words 命中 → 直接选 skill
    命中多个 → 按 ConfidenceThreshold 排序取最高
    都不命中 → 走 LLM

LLM 路径（慢但覆盖广）:
    system prompt = "你是意图分类器，从以下 skill 列表中选最合适的：
                     {scenario.skill_tree 渲染为编号列表}
                     输出 JSON: {skill_id: "...", confidence: 0.xx, variables: {...}}"
    input = ASR transcript
    parse response → skill, confidence, variables

变量提取:
    先用 LLM 从 transcript 提取 variables
    再用 regex 二次校验（VariableDef.regex）
    不匹配 → 追问用户（ResponseTemplate 中的追问话术）
```

#### 2.4.2 Skill Execution

```go
func (se *SkillEngine) Execute(ctx *SessionContext) *LLMReply {
    skill := ctx.Scenario.Skills[ctx.CurrentSkill]

    // 1. RAG 检索
    var ragContext string
    if kb := ctx.Scenario.KnowledgeBase; kb != nil {
        chunks := se.retriever.Retrieve(ctx.LastTranscript, kb)
        if len(chunks) > 0 {
            ragContext = fmt.Sprintf("参考资料：\n%s", strings.Join(chunks, "\n\n"))
        } else if kb.KnowledgeGate {
            // 知识门禁：无检索结果 → 不让 LLM 自由发挥
            return &LLMReply{
                Action: "say",
                Text:   "抱歉我暂时无法回答这个问题，我帮您转人工客服好吗？",
            }
        }
    }

    // 2. 组装 Prompt
    systemPrompt := skill.SystemPrompt
    // 注入收敛后缀
    systemPrompt += ctx.Tenant.Config.Safety.LLMGuardrailSuffix()
    // 注入变量
    systemPrompt = renderTemplate(systemPrompt, ctx.Variables)

    userPrompt := ctx.LastTranscript
    // 注入聊天历史窗口（最近 N 轮）
    history := ctx.ChatHistory.LastNTurns(5)

    // 3. LLM 调用
    reply := tenant.providerPool.llm[ctx.Scenario.LLMProfile].Chat(
        systemPrompt, userPrompt, history, ragContext,
    )

    // 4. Response Template 校验
    if skill.ResponseTemplate != nil {
        // 检查 reply.Text 是否在模板范围内
        reply.Text = skill.ResponseTemplate.Apply(reply.Text, ctx.Variables)
    }

    return reply
}
```

### 2.5 Boundary Checker

#### 2.5.1 检查流程

```go
func (bc *BoundaryChecker) Check(reply *LLMReply, ctx *SessionContext, cfg SafetyConfig) bool {
    // Check 1: 越界词黑名单
    for _, bp := range cfg.BlockedPhrases {
        if bp.regex.MatchString(reply.Text) || bp.regex.MatchString(ctx.LastTranscript) {
            bc.logEvent(ctx, "blocked_phrase", bp)
            bc.executeAction(ctx, bp)
            return false
        }
    }

    // Check 2: 置信度门控（Skill Router 低置信度 → 转人工/兜底）
    if ctx.Confidence < cfg.ConfidenceThreshold {
        bc.logEvent(ctx, "low_confidence", ctx.Confidence)
        bc.applyFallback(ctx)
        return false
    }

    // Check 3: 承诺检测
    if cfg.PromiseDetection {
        if bc.detectPromise(reply.Text) {
            bc.logEvent(ctx, "promise_detected", reply.Text)
            bc.askConfirm(ctx)  // "您是说xxx吗？请让我再确认一下。"
            return false
        }
    }

    // Check 4: 知识门禁（已在 Skill Execution 中处理，这里兜底）

    // Check 5: 越权词库（政治/色情/暴力）
    for _, prohibited := range cfg.ProhibitedTopics {
        if bc.scanTopic(reply.Text, prohibited) {
            bc.logEvent(ctx, "prohibited_topic", prohibited)
            return false
        }
    }

    // Check 6: Skill 边界（reply 不能明显超出 skill intent）
    if bc.detectOutOfSkill(reply.Text, ctx.CurrentSkill, ctx.Scenario) {
        bc.logEvent(ctx, "out_of_skill", ctx.CurrentSkill)
        return false
    }

    return true
}
```

#### 2.5.2 越权词库实现

轻量方案：
- 初始化时加载词库到内存（trie 树）
- 对 reply.Text 和 transcript 做 O(n) 扫描
- 词库更新 → 热替换 trie

LLM 辅助方案（可选）：
- 构造 prompt："以下文本是否包含越权内容？是/否 + 原因"
- 只在高风险场景（投诉 / 外呼）开启

#### 2.5.3 话术按业务收敛 — 完整执行细节

**收敛核心理念**：AI 是"本业务场景下的客服"，不是通用问答机器人。话术收敛 = 把 LLM 回复**锁死在 skill intent 的业务边界内**，防止越界。

##### 收敛检查 — 六层防线代码实现

```go
// boundary_checker.go — 完整收敛检查器实现

// BoundaryEvent — 收敛触发记录
type BoundaryEvent struct {
    SessionID    string         `json:"session_id"`
    TenantID     string         `json:"tenant_id"`
    CallID       string         `json:"call_id"`
    BoundaryType string         `json:"type"`           // blocked_phrase / low_confidence / promise / prohibited / out_of_skill / knowledge_gate
    Details      map[string]any `json:"details"`        // 触发详情
    Action       string         `json:"action"`         // reject / fallback / transfer / confirm
    ActionDest   string         `json:"action_dest"`
    OriginalText string         `json:"original_text"`
    SafeText     string         `json:"safe_text"`      // 替换后的安全回复（如果是 fallback/reject）
    CreatedAt    time.Time      `json:"created_at"`
}

// BoundaryResult — 收敛检查结果
type BoundaryResult struct {
    Passed   bool            // true=通过，false=被拦截
    Events   []BoundaryEvent // 本次触发的所有收敛事件
    SafeText string          // 安全回复（拦截时 Agent 应该说的话）
    Action   string          // reject / fallback / transfer / confirm / continue
    Dest     string          // transfer 时的目标
}

// Check — 六层防线，任意一层拦截立即返回
func (bc *BoundaryChecker) Check(ctx *SessionContext, reply *LLMReply, cfg SafetyConfig) BoundaryResult {
    result := BoundaryResult{Passed: true, Action: "continue"}
    text := reply.Text

    // ========== 防线 1: 越界词黑名单 ==========
    // 来源: Admin 配置的 blocked_phrases（正则匹配）
    // 触发时 action=reject / fallback / transfer 按配置
    for _, rule := range cfg.BlockedPhrases {
        if rule.Match(text) || rule.Match(ctx.LastTranscript) {
            bc.addEvent(&result, BoundaryEvent{
                BoundaryType: "blocked_phrase",
                Details:      map[string]any{"rule_id": rule.ID, "pattern": rule.Pattern},
                Action:       rule.Action,
                ActionDest:   rule.Dest,
                OriginalText: text,
                SafeText:     rule.Reply,
            })
            bc.executeAction(&result, rule.Action, rule.Dest, rule.Reply)
            return result
        }
    }

    // ========== 防线 2: 置信度门控 ==========
    // LLM 对"当前 skill"分类置信度过低 → 意图不明确，不能让 LLM 自由发挥
    // 触发条件: ctx.Confidence < cfg.ConfidenceThreshold
    if ctx.Confidence < cfg.ConfidenceThreshold {
        bc.addEvent(&result, BoundaryEvent{
            BoundaryType: "low_confidence",
            Details:      map[string]any{"confidence": ctx.Confidence, "threshold": cfg.ConfidenceThreshold},
            Action:       cfg.LowConfidenceAction,
            ActionDest:   cfg.LowConfidenceDest,
        })
        bc.executeFallback(&result, ctx)  // fallback: 用 scenario.fallback_skill 回复
        return result
    }

    // ========== 防线 3: 承诺检测 ==========
    // 识别 AI 回复中是否有"保证/一定/承诺/明天到/100%"等无法兑现的承诺
    // 触发 → 二次确认（让用户确认）或转人工
    if cfg.PromiseDetection {
        if hit, rule, match := bc.detectPromise(text, cfg.PromisePatterns); hit {
            bc.addEvent(&result, BoundaryEvent{
                BoundaryType: "promise_detected",
                Details:      map[string]any{"pattern": rule.Pattern, "match": match, "severity": rule.Severity},
                Action:       bc.promiseAction(cfg, rule.Severity),
            })
            bc.askUserConfirm(&result, match)  // "您是说XXX吗？请让我再确认一下"
            return result
        }
    }

    // ========== 防线 4: 知识门禁 ==========
    // 如果 scenario 绑定了知识库 + knowledge_gate=true
    // → LLM 回复必须有 RAG 检索结果支撑（在 Skill Execution 中已处理）
    // 这里做兜底检查
    if cfg.KnowledgeGate && ctx.Scenario.KnowledgeBaseID != "" {
        if !ctx.RAGUsed {  // Skill Execution 没触发 RAG → 知识库没内容 → LLM 瞎编了
            bc.addEvent(&result, BoundaryEvent{
                BoundaryType: "knowledge_gate_fail",
                Details:      map[string]any{"kb_id": ctx.Scenario.KnowledgeBaseID},
                Action:       cfg.KnowledgeGateAction,
            })
            result.SafeText = cfg.KnowledgeGateFallbackReply
            bc.executeAction(&result, cfg.KnowledgeGateAction, "", cfg.KnowledgeGateFallbackReply)
            return result
        }
    }

    // ========== 防线 5: 越权词库（政治/色情/暴力/金融犯罪） ==========
    // 用 trie 树 O(n) 扫描；高风险场景（投诉/外呼）额外走 LLM 辅助
    for _, topic := range cfg.ProhibitedTopics {
        if bc.trieScan(topic.Keywords, text) {
            bc.addEvent(&result, BoundaryEvent{
                BoundaryType: "prohibited_topic",
                Details:      map[string]any{"category": topic.Category},
                Action:       cfg.ProhibitedAction,
            })
            result.SafeText = "抱歉这个问题我无法帮您解答。"
            bc.executeAction(&result, cfg.ProhibitedAction, "", result.SafeText)
            return result
        }
    }
    // LLM 辅助（只对投诉/外呼场景开启，成本高）
    if bc.shouldEnableLLMAudit(ctx, cfg) {
        if auditResult := bc.llmAuditProhibited(text); auditResult.Block {
            bc.addEvent(&result, BoundaryEvent{
                BoundaryType: "prohibited_by_llm",
                Details:      map[string]any{"reason": auditResult.Reason},
                Action:       cfg.ProhibitedAction,
            })
            result.SafeText = "抱歉这个问题我无法帮您解答。"
            return result
        }
    }

    // ========== 防线 6: Skill 边界检查 ==========
    // 核心：LLM 回复内容不能明显超出当前 skill intent 的业务边界
    // 方法 A: 关键词比对 — reply 中出现了其他 skill 的 trigger_words
    // 方法 B: LLM 分类 — 对 reply 再做一次 intent 分类，看是不是还在当前 skill 范围内
    if cfg.SkillBoundaryCheck {
        overflow := bc.detectSkillOverflow(ctx, reply, cfg)
        if overflow.IsOverflow {
            bc.addEvent(&result, BoundaryEvent{
                BoundaryType: "out_of_skill",
                Details: map[string]any{
                    "current_skill":  ctx.CurrentSkill,
                    "overflow_skill": overflow.OtherSkill,
                    "overflow_text":  overflow.Text,
                },
                Action: "reject",
            })
            result.SafeText = bc.getOutOfSkillReply(ctx, overflow)
            bc.executeAction(&result, "reject", "", result.SafeText)
            return result
        }
    }

    // ========== 全部通过 ==========
    result.Passed = true
    return result
}
```

##### 越界词黑名单热加载（trie 树）

```go
// 初始化 + 热替换
type PhraseTrie struct {
    root *trie.Node
    mu   atomic.Value  // 存 *PhraseTrie，原子读
}

func NewPhraseTrie(rules []BlockedPhrase) *PhraseTrie {
    root := trie.NewNode()
    for _, r := range rules {
        pattern := r.CompiledRegexp()  // 预编译正则，避免每次 MatchString 时编译
        root.Add(r.ID, r.Pattern, pattern)
    }
    pt := &PhraseTrie{}
    pt.mu.Store(root)
    return pt
}

// 热更新（Admin API 下发新黑名单时调用）
func (pt *PhraseTrie) Reload(rules []BlockedPhrase) {
    newRoot := trie.NewNode()
    for _, r := range rules {
        newRoot.Add(r.ID, r.Pattern, r.CompiledRegexp())
    }
    pt.mu.Store(newRoot)   // 原子替换，正在读的协程不受影响
}

// O(n) 扫描
func (pt *PhraseTrie) Scan(text string) []trie.Hit {
    root := pt.mu.Load().(*trie.Node)
    return trie.Scan(root, text)
}
```

##### 承诺检测 — 规则库

```go
// PromisePattern — 承诺检测规则
// 触发 → 拦截 → 严重度高 → 转人工；严重度低 → 让用户二次确认
type PromisePattern struct {
    ID       string
    Pattern  *regexp.Regexp
    Severity string  // high: 直接转人工 | low: 让用户确认
    Example  string  // 给运营看的描述
}

var defaultPromisePatterns = []PromisePattern{
    // 高严重度 — 时间承诺类（最危险，AI 说了但做不到）
    {
        Pattern:  regexp.MustCompile(`保证.*(\d+).*(天|小时|分钟).*(到|上门|处理|完成)`),
        Severity: "high",
        Example:  "保证明天上午给您送到",
    },
    {
        Pattern:  regexp.MustCompile(`一定.*(今天|明天|马上|立即).*(到|处理|回电)`),
        Severity: "high",
        Example:  "一定今天给您回电",
    },
    {
        Pattern:  regexp.MustCompile(`100%.*(满意|搞定|退款|解决)`),
        Severity: "high",
        Example:  "100% 给您搞定",
    },
    // 低严重度 — 定性承诺（二次确认即可）
    {
        Pattern:  regexp.MustCompile(`(保证|承诺|绝对).*(没问题|放心|靠谱|安全)`),
        Severity: "low",
        Example:  "绝对放心，没问题",
    },
    {
        Pattern:  regexp.MustCompile(`(肯定|必然).*(能|会|可以)`),
        Severity: "low",
        Example:  "肯定能帮您解决",
    },
}
```

##### Skill 边界检测 — 核心逻辑

```go
// detectSkillOverflow — 判断 LLM 回复是否超出当前 skill 的业务边界
//
// 场景举例:
//   当前 skill: product_inquiry（产品咨询）
//   LLM 回复: "您问价格啊，不过我可以顺便帮您查查今天股票走势——哦不对我只管产品的"
//   → reply 里出现了"股票走势"（不属于 product_inquiry 业务范围）→ 拦截
//
// 实现策略（两步，平衡成本和准确率）:

func (bc *BoundaryChecker) detectSkillOverflow(
    ctx *SessionContext, reply *LLMReply, cfg SafetyConfig,
) SkillOverflowResult {

    // Step 1: 快速检测 — reply 中出现了其他 skill 的 trigger_words
    // O(k) k=其他 skill 数量，成本低
    currentSkill := ctx.Scenario.Skills[ctx.CurrentSkill]
    for _, sid := range ctx.Scenario.SkillIDs {
        if sid == ctx.CurrentSkill {
            continue
        }
        other := ctx.Scenario.Skills[sid]
        for _, tw := range other.TriggerWords {
            if strings.Contains(reply.Text, tw) {
                // 还要确认这个 trigger_words 是不是"意外出现"（比如用户问"你还能做什么"→Agent 列举能力）
                if !bc.isListingCapability(reply.Text) {
                    return SkillOverflowResult{
                        IsOverflow:   true,
                        OtherSkill:   sid,
                        Text:         tw,
                    }
                }
            }
        }
    }

    // Step 2: 精确检测 — LLM 对 reply 做意图分类（看 reply 本身属于什么意图）
    // 只对 boundary_mode=strict 或高风险 skill 启用
    if cfg.BoundaryMode == "strict" && currentSkill.OverflowCheckLLM {
        overflowSkill := bc.classifyIntentOf(reply.Text, ctx.Scenario)
        if overflowSkill != "" && overflowSkill != ctx.CurrentSkill {
            return SkillOverflowResult{
                IsOverflow: true,
                OtherSkill: overflowSkill,
                Reason:     "llm_classified_reply_as_other_intent",
            }
        }
    }

    return SkillOverflowResult{IsOverflow: false}
}
```

##### 收敛动作执行器

```go
// executeAction — 收敛拦截后要做什么
func (bc *BoundaryChecker) executeAction(
    result *BoundaryResult, action, dest, safeText string,
) {
    result.Passed = false
    result.Action = action
    result.Dest = dest

    switch action {
    case "reject":
        // 用预设话术拒绝（safeText 来自 blocked_phrase.reply 或默认拒绝话术）
        result.SafeText = safeText
        // Session FSM → AI 说 safeText → 回到 LISTENING
        bc.session.SayTTS(safeText)

    case "fallback":
        // 执行 scenario.fallback_skill 的回复
        fallback := bc.session.Scenario.Skills[bc.session.Scenario.FallbackSkillID]
        reply := bc.llmChat(fallback.SystemPrompt, bc.session.LastTranscript, bc.session.ChatHistory)
        result.SafeText = reply.Text
        bc.session.SayTTS(reply.Text)

    case "transfer":
        // 触发 SIP 转接
        // 1. 先说一句转接预告话 → AI 说 "好的帮您转接，请稍等"
        // 2. 调 nsbc-web ai-request-transfer → B 侧分机振铃
        // 3. 结束当前 AI 会话，SSE 等 CALL_END
        transferMsg := "好的，帮您转接人工客服，请稍等。"
        bc.session.SayTTS(transferMsg)
        bc.timer.After(2*time.Second, func() {
            bc.nsbcWeb.RequestTransfer(bc.session.CallID, dest)
        })

    case "confirm":
        // 让用户二次确认
        result.SafeText = safeText
        bc.session.SayTTS(safeText)

    case "silent":
        // 什么都不说，跳过本轮（极端场景）
        bc.session.SkipTurn()
    }

    // 无论什么动作，都记 BoundaryEvent
    bc.pgExec(`INSERT INTO boundary_events ...`, result.Events)
    bc.metrics.IncCounter("ai_agent_boundary_hits_total", map[string]string{
        "tenant":     bc.session.TenantID,
        "type":       result.Events[len(result.Events)-1].BoundaryType,
        "action":     action,
    })
}
```

##### 收敛配置 — 完整 YAML 示例

```yaml
safety:
  boundary_mode: strict                    # strict | loose | disabled
  
  # 越界词黑名单（正则匹配）
  blocked_phrases:
    - id: bp_price
      pattern: "最低价|底价|内部价|成本价|不能低于|亏本"
      match_target: both                   # reply | transcript | both
      action: transfer                     # reject | fallback | transfer | confirm
      dest: manager
      reply: null                          # action=reject 时的话术
      log_tag: price_boundary_hit
    
    - id: bp_internal_info
      pattern: "(老板|法人|总经理).*(电话|手机|联系方式)|内部.*员工"
      match_target: reply
      action: reject
      reply: "抱歉我没有这个信息，您可以登录官网查看公开联系方式。"

  # 置信度门控
  confidence_threshold: 0.5
  low_confidence_action: transfer
  low_confidence_dest: "1001"

  # 承诺检测（规则库 + 严重度分级）
  promise_detection: true
  promise_patterns:
    - severity: high
      pattern: "保证.*(天|小时).*(到|上门|处理)"
      action: transfer                     # 高严重度 → 直接转人工
    - severity: low
      pattern: "一定.*(能|会).*(解决|处理)"
      action: confirm                      # 低严重度 → 二次确认

  # 知识门禁
  knowledge_gate: true
  knowledge_gate_action: transfer
  knowledge_gate_fallback_reply: "抱歉我暂时无法回答这个问题，我帮您转人工客服吧？"

  # 越权词库（trie 树扫描）
  prohibited_topics:
    - category: politics
      keywords: [政府, 党, 领导人, 政策, 选举]
    - category: finance_crime
      keywords: [洗钱, 赌博, 诈骗, 传销]
  prohibited_action: reject

  # Skill 边界检测
  skill_boundary_check: true
  skill_boundary_llm_check_enabled: true   # strict 模式下启用 LLM 精确检测
  max_overflow_sentences: 2

  # LLM Guardrail — 拼接到每个 skill 的 system_prompt 末尾
  llm_guardrail:
    enabled: true
    suffix: |
      
      【重要规则】
      1. 你是本 skill「{{skill_name}}」的客服助手，只能回答与本 skill 相关的问题。
      2. 如果用户问的超出本 skill 范围，请说："抱歉这个问题我无法帮您解答"。
      3. 绝对不能编造产品信息或价格，只能使用知识库中的内容。
      4. 绝对不能说"保证""一定""100%"这类承诺性词汇。
      5. 绝对不能泄露内部信息。
```

### 2.6 Provider Pool

#### 2.6.1 主备 + 熔断

```go
type ProviderPool struct {
    asr *Pool[ASRProvider]   // 主备自动切换
    llm map[string]*Pool[LLMProvider]  // 按 profile_id
    tts map[string]*Pool[TTSProvider]  // 按 voice
}

type Pool[T any] struct {
    providers []T
    circuit  []*CircuitBreaker  // 每 provider 一个熔断器
    selector func() int          // 选择器（健康优先 + 权重）
}

func (p *Pool[T]) Do(fn func(T) error) error {
    // 选一个健康的 provider
    for i := range p.providers {
        idx := p.selector()
        cb := p.circuit[idx]
        if !cb.Allow() { continue }  // 熔断中
        err := fn(p.providers[idx])
        if err != nil {
            cb.RecordFailure()
            continue  // 换下一个
        }
        cb.RecordSuccess()
        return nil
    }
    return ErrAllProvidersUnavailable
}
```

#### 2.6.2 熔断器

```go
// CircuitBreaker — 简化版 sarama 熔断器
type CircuitBreaker struct {
    state         int32    // 0=closed, 1=open, 2=half-open
    failureCount  int64
    lastFailure   time.Time
    halfOpenTime  time.Time

    failureThreshold   int     // 连续失败阈值（默认 5）
    openDuration       time.Duration  // 熔断时长（默认 30s）
    halfOpenMaxCalls   int     // 半开期探测次数（默认 1）
}
```

### 2.7 配置存储（PostgreSQL 16+ + pgvector）

#### 2.7.1 选型理由

| 方案 | 优点 | 缺点 | 决策 |
|------|------|------|------|
| **PostgreSQL + pgvector** | 事务完整、JSONB 原生、pgvector 零额外部署、Go 生态成熟（pgx/pgvector-go/LangChainGo 内置）、支持集群（Patroni 主从）、全文搜索（tsvector）| 比 SQLite 重，需单独部署 | ✅ **锁定** — 商用首选 |
| SQLite + sqlite-vec | 零外部依赖、单机强一致 | 多实例难同步、pgvector 功能远超 sqlite-vec | ❌ 仅调试 |
| etcd | 强一致、watch 原生 | 不适合存向量和大 JSON 文档 | ❌ 只存 KV 配置 |
| Milvus/Qdrant | 向量专用、功能强 | 独立运维、引入两个组件 | ❌ 杀鸡用牛刀 |

**最终方案**：一个 PostgreSQL 16 实例（单节点或 Patroni 主从），装 `vector` extension 同时做业务存储 + RAG 向量索引。零额外组件，事务一致。

#### 2.7.2 Go 组件选型

```go
// go.mod 核心依赖
require (
    github.com/jackc/pgx/v5          // 生产级 PostgreSQL 驱动 + 连接池
    github.com/pgvector/pgvector-go   // pgvector Go 库 (官方)
    github.com/tmc/langchaingo        // Go LangChain — pgvector / Ollama 内置支持
    github.com/gin-gonic/gin          // Admin API 框架
    github.com/spf13/viper            // 配置热加载 (YAML watch)
    github.com/sony/gobreaker         // Provider 熔断
    ...
)
```

#### 2.7.3 pgvector 集成架构

```
                     ┌────────────────────┐
                     │   PostgreSQL 16+  │
                     │  (装 vector ext)   │
                     └────────┬───────────┘
                              │
              ┌───────────────┼───────────────┐
              ▼               ▼               ▼
      ┌─────────────┐ ┌─────────────┐ ┌─────────────────────┐
      │ 业务表       │ │ 会话/日志表  │ │ knowledge_chunks    │
      │ (tenants,   │ │ (sessions,  │ │ (content + vector   │
      │  campaigns, │ │  turns,     │ │  1024 dim)          │
      │  scenarios) │ │  badcases)  │ │  ↓ HNSW 索引        │
      │  JSONB 原生  │ │             │ │  pgvector 扩展       │
      └─────────────┘ └─────────────┘ └──────────┬──────────┘
                                                  │
                                                  ▼
                                          ┌───────────────┐
                                          │ langchaingo   │
                                          │ retriever     │
                                          │ (Top-K + Rerank)│
                                          └───────────────┘
                                                  │
                                                  ▼
                                          Ollama bge-m3
                                          (本地 Embedding)
```

#### 2.7.4 配置文件格式

```yaml
# agent.yaml — Agent 全局配置 (viper watch 热加载)
agent:
  listen: ":8080"
  log_level: info
  master_key_env: AGENT_MASTER_KEY     # 从环境变量读，AES-256-GCM 解密 API Token

storage:
  type: postgres
  dsn: "postgres://agent:secret@pg-master:5432/nsbc_agent?sslmode=disable"
  pool:
    max_open_conns: 50
    max_idle_conns: 10
    conn_max_lifetime: 30m
  # pgvector 自动检查: 启动时 CREATE EXTENSION IF NOT EXISTS vector
  pgvector:
    enabled: true
    embedding_dim: 1024                  # bge-m3
    hnsw_m: 16
    hnsw_ef_construction: 64

embedding:
  provider: ollama
  ollama_url: "http://ollama:11434"
  model: "bge-m3"                       # 或 nomic-embed-text

asr:
  default: nasr
  providers:
    nasr:
      type: nway-tcp
      addr: "127.0.0.1:8089"            # ✅ 复用 v1.0 nasr-client
      timeout_ms: 30000
    whisper:
      type: rest
      url: "https://api.openai.com/v1/audio/transcriptions"
      model: "whisper-1"
      api_key_env: ASR_WHISPER_KEY

tts:
  default: ntts
  providers:
    ntts:
      type: nway-tcp
      addr: "127.0.0.1:8090"            # ✅ 复用 v1.0 ntts-client
      default_voice: "xiaoxiao"
    elevenlabs:
      type: rest
      voice_id: "21m00Tcm4TlvDq8ikWAM"
      model_id: "eleven_multilingual_v2"
      api_key_env: TTS_ELEVENLABS_KEY
  scenario_voice_bindings:
    pre_sale: "xiaoxiao"
    complaint: "yunxi"
    outbound: "xiaoxiao"

admin:
  jwt_secret_env: AGENT_JWT_SECRET
  default_admin_password_env: AGENT_ADMIN_PASS

observability:
  metrics_enabled: true
  trace_enabled: true
  trace_endpoint: "http://jaeger:4318/v1/traces"
```

```yaml
# tenant.yaml — 租户配置（Admin API 下发时序列化写入）
tenant:
  tenant_id: "tenant_001"
  name: "XX 科技有限公司"
  plan: enterprise
  max_concurrent_calls: 50
  memory_budget_bytes: 2147483648  # 2GB

providers:
  asr:
    - name: primary
      type: whisper
      config:
        api_key: "enc:AQIDBAUGBwg..."   # AES-GCM 密文
        model: whisper-1
      priority: 1
    - name: backup
      type: nway
      config:
        addr: "10.0.0.80:8089"
      priority: 2
  llm:
    profiles:
      default:
        type: deepseek
        config:
          model: deepseek-chat
          temperature: 0.7
      pre_sale:
        type: deepseek
        config:
          model: deepseek-chat
          temperature: 0.8
    default_profile: default
  tts:
    default_type: elevenlabs
    voices:
      - name: default
        type: elevenlabs
        config:
          api_key: "enc:..."
          voice_id: "21m00Tcm4TlvDq8ikWAM"
        scenario_bindings:
          pre_sale: "voice_young_female"

scenarios:
  pre_sale:
    greeting: "您好，这里是 XX 科技，请问有什么可以帮您？"
    llm_profile: pre_sale
    knowledge_base: kb_pre_sale_v1
    skill_tree: { ... }   # JSON 或内嵌 YAML
    transfer_rules:
      - condition: user_requested
        dest: "1001"
      - condition: sentiment_negative
        threshold: -0.7
        dest: "1002"

safety:
  boundary_mode: strict
  blocked_phrases:
    - pattern: "最低价|底价|内部价"
      action: transfer
      dest: "manager"
    - pattern: "老板电话|法人联系方式"
      action: reject
      reply: "抱歉我没有这个信息"
  promise_detection: true
  confidence_threshold: 0.5
  knowledge_gate: true
```

---

## 3. 数据流

### 3.1 通话全链路

```
                          nsbc-web
                              │
              ┌───────────────┼───────────────┐
              ▼               ▼               ▼
         CALL_INCOMING   AI_SESSION_OPENED   CALL_ANSWERED
              │               │               │
              └───────────────┼───────────────┘
                              │
                              ▼
                     Tenant SSE Gateway
                              │ 去重 + 分发
                              ▼
                     Session Manager
                              │ 创建 Session
                              ▼
                     Session FSM ──────┐
                       │               │
                       ▼               │
                  GREETING             │
                       │               │
                       ▼               │
               ┌── TTS Synthesis       │
               │   (Provider Pool)     │
               ▼                       │
          Audio Transport              │
              ┌────┴────┐              │
              ▼         ▼              │
          WebSocket   HTTP Polling     │
              │         │              │
              └────┬────┘              │
                   │                   │
            ┌──────┴──────┐            │
            ▼             ▼            │
         VAD Loop    Barge-in 检测     │
            │                          │
            ▼ grace period             │
       ASR_WAITING ◄───────────────────┘
            │
            ▼ ASR Provider Pool
            │
       SKILL_ROUTING
            │ Skill Router (关键词 + LLM)
            ▼
       SKILL_EXECUTION
            │ Skill Engine
            ├─► RAG Retriever → Top-K chunks
            ├─► Prompt Builder (system + user + history + rag)
            └─► LLM Provider Pool
            ▼
       BOUNDARY_CHECK
            │ Boundary Checker
            ├─► 越界词黑名单 ✗
            ├─► 置信度门控 ✗
            ├─► 承诺检测 ✗
            └─► 知识门禁 ✗
            ▼ (全部通过)
       TTS_PLAYING
            │
            ▼
       LISTENING ────────────┐
            │                │
   CALL_END 事件 / hangup    │
            │                │
            ▼                │
       SESSION_END ◄─────────┘
            │
            ├── 释放并发信号量
            ├── 落 CDR 扩展
            ├── 归档日志 + 指标
            └── 录音上传对象存储
```

### 3.2 多租户隔离保证

```
┌──────────────────────────────────────────────────────┐
│                   Agent Process                       │
│                                                       │
│  ┌──────────────┐  ┌──────────────┐  ┌─────────────┐│
│  │ Tenant A     │  │ Tenant B     │  │ Tenant C    ││
│  │ Memory: 512M │  │ Memory: 2G   │  │ Memory: 1G  ││
│  │ Goroutines:  │  │ Goroutines:  │  │ Goroutines: ││
│  │ (session x50)│  │ (session x200)│ │ (session x100)││
│  └──────┬───────┘  └──────┬───────┘  └──────┬──────┘│
│         │                 │                  │       │
│         ▼                 ▼                  ▼       │
│  ┌─────────────────────────────────────────────────┐ │
│  │          OS Memory / Go GC (进程级)             │ │
│  └─────────────────────────────────────────────────┘ │
│                                                       │
│  ⚠ Go runtime 级别的强隔离做不到（GC 是全进程的）       │
│  → 通过内存预算 + OOM Kill 策略缓解：                  │
│                                                       │
│    Tenant OOM → 只 Kill 该 tenant 的 session goroutine │
│    （channel close + 协程 select 退出）                │
│    其他 tenant 继续工作                                │
└──────────────────────────────────────────────────────┘
```

### 3.3 跨租户强隔离（进阶）

如果 Go 进程内隔离不够（例如金融客户需要强 SLA），可以考虑：

| 方案 | 隔离级别 | 代价 |
|------|----------|------|
| 进程 per tenant | 强 | 资源开销大，100 tenant = 100 进程 |
| Namespace + cgroup | 强（Linux） | 需容器化 |
| 进程内 + OOM Kill | 弱 | 推荐默认方案 |
| 不同 Pod per tenant | 强 | Kubernetes 部署成本 |

**商用默认**：进程内隔离 + 内存预算熔断；对安全要求极高的租户 → 单独进程 / Pod。

---

## 4. 故障恢复

### 4.1 故障矩阵

| 故障点 | 影响范围 | 检测方式 | 恢复动作 |
|--------|----------|----------|----------|
| nsbc-web 不可达 | 单租户 SSE | 心跳超时（30s） | 切换到同租户其他 API Key；全部失败 → 重连退避 |
| ASR Provider 不可用 | 单租户 | 连续 5 次失败 → 熔断 30s | 自动切 backup provider；全部熔断 → 回复"抱歉我暂时无法服务" |
| LLM Provider 不可用 | 单租户 | 连续 5 次失败 | 切其他 profile / backup；全部失败 → 关键词 fallback |
| TTS Provider 不可用 | 单租户 | 连续 5 次失败 | 切 backup voice；全部熔断 → 直接 ai_send_tx 发空帧让用户听到静默 |
| 内存超限 | 单租户 | runtime.ReadMemStats 定期检查 | 超过预算 → 停止接新通话，在途会话优先清理 |
| OOM | 进程级 | Go runtime / kernel | K8s liveness → 自动重启；重启后各 SSE 重连 |
| 配置损坏 | 单租户 | JSON 解析失败 | 拒绝加载，保留上次版本；Admin API 报警 |

### 4.2 优雅退出

```go
// Agent 收到 SIGINT / SIGTERM
func gracefulShutdown() {
    // 1. 停止接新通话（关闭所有 callSem）
    for _, t := range tenantMgr.tenants {
        t.status = SUSPENDED
        t.stopAcceptingNewCalls()
    }

    // 2. 等待在途会话结束（最多 60s）
    wg.Wait()

    // 3. flush 日志 + 指标
    logger.Sync()
    metrics.Flush()

    // 4. 退出
}
```

---

## 5. 部署拓扑

### 5.1 最小商用（单实例）

```
                    ┌─────────────┐
                    │  Agent      │
                    │  (Go binary)│
                    │  :8080      │
                    └──────┬──────┘
                           │
              ┌────────────┼────────────┐
              ▼            ▼            ▼
         nsbc-web     nsbcd          SQLite
          (ext/v1)    (UDS)          (配置+向量)
```

### 5.2 生产集群

```
┌──────────────────────────────────────────────────────────────┐
│                      Kubernetes                               │
│                                                                │
│  ┌───────────────────────────────────────────────────────────┐│
│  │  Deployment: ai-agent                                      ││
│  │  Replicas: 2~5                                            ││
│  │  Resources: 4C/8G per replica                             ││
│  │                                                           ││
│  │  ┌─────────┐  ┌─────────┐  ┌─────────┐  ┌─────────┐     ││
│  │  │ Tenant  │  │ Tenant  │  │ Tenant  │  │ Tenant  │     ││
│  │  │   A     │  │   B     │  │   C     │  │   D     │     ││
│  │  └─────────┘  └─────────┘  └─────────┘  └─────────┘     ││
│  └───────────────────────────────────────────────────────────┘│
│                                                                │
│  ┌──────────────────┐  ┌───────────────────┐                 │
│  │ Config Store     │  │ Prometheus +       │                 │
│  │  (etcd / SQLite) │  │ Grafana           │                 │
│  └──────────────────┘  └───────────────────┘                 │
└──────────────────────────────────────────────────────────────┘

          │                    │                    │
          ▼                    ▼                    ▼
    ┌────────────┐      ┌────────────┐      ┌────────────┐
    │ nsbc-web-1 │      │ nsbc-web-2 │      │ nsbc-web-3 │
    └────────────┘      └────────────┘      └────────────┘
          │                    │                    │
          └────────────────────┼────────────────────┘
                               ▼
                          ┌──────────┐
                          │  nsbcd   │
                          │ (SIP)    │
                          └──────────┘
```

负载均衡策略：
- nginx / K8s Service round-robin Agent 实例
- 每个 Agent 实例内部分配租户（一致性哈希）
- 多 nsbc-web 实例 → 每租户按权重连接多个 SSE 源

---

## 6. 与简易版的关键改造点

| 改造点 | 简易版 | 商业版 |
|--------|--------|--------|
| 账号模型 | `--api-token` 单参数 | `TenantManager` + `[]ApiKey` + 热更新 |
| Provider 创建 | `buildASR/buildLLM/buildTTS` 硬编码工厂 | `ProviderPool` 配置驱动 + 主备 + 熔断 |
| 话术 | 静态 `welcomeText` + `MockLLM` 关键词 | `Scenario` + `SkillNode` 树形 + LLM 分类 |
| 对话状态 | 无状态，每句独立 | `SessionContext` + `SessionFSM` 多轮上下文 |
| 收敛 | 无 | `BoundaryChecker` 六层防线 |
| 配置传递 | flag + env | YAML + Admin API + etcd/watch |
| 日志 | `fmt.Printf` | zap + context 注入 + OTel trace |
| 指标 | 无 | Prometheus 20+ 指标 |
| 管理 | 无 | 内嵌 HTTP server + Web UI |

---

## 7. 兼容性

### 7.1 与现有 nsbc C 侧协议

商业版 Agent 与简易版使用完全相同的 C 侧协议：

| 协议 | 现状 | 商业版 |
|------|------|--------|
| `ai-set-producer` | ✅ | ✅ 不变 |
| `ai-vad-state` | ✅ | ✅ 不变 |
| `ai-get-rx` | ✅ | ✅ 不变 |
| `ai-send-tx` | ✅ | ✅ 不变 |
| `ai-request-transfer` | ✅ | ✅ 不变 |
| `uuid-kill` (hangup) | ✅ | ✅ 不变 |
| SSE `ext/v1/events/stream` | ✅ | ✅ 不变 |
| WebSocket `/ws/ai-media/{call_id}` | ✅ | ✅ 不变 |

**结论**：商业版 Agent 是简易版的纯 Go 侧升级，无需改动 nsbc C 侧内核。

### 7.2 API Key 权限

需要 `readwrite` scope（现有简易版已验证）。
