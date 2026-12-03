# 线路资源配置 — 完整实现细节（AI Agent × nsbc trunk 映射）

> 本文档回答：
> 1. nsbc 有哪些 SIP trunk / route / 并发控制能力（已实现的）
> 2. AI Agent 的话术配置如何绑定到 nsbc trunk
> 3. 多租户并发配额怎么分（总 100 → tenant_A 30 + tenant_B 50 + tenant_C 20）
> 4. 一个租户想跑 100 并发，但只有两条落地（30 + 50）怎么配
> 5. 运营商分流、主备 failover、并发超限怎么处理

---

## 1. nsbc 已有的核心能力（不用从零造）

### 1.1 trunks 表（Web 侧 PG DDL）

```sql
-- nsbc-web 已创建的 trunks 表（web/src/db/mod.rs）
CREATE TABLE trunks (
    id              BIGSERIAL PRIMARY KEY,
    tenant_id       BIGINT     NOT NULL DEFAULT 1,    -- 已支持租户隔离！
    name            VARCHAR(64) NOT NULL,              -- trunk 名字（唯一）
    gateway_name    VARCHAR(64)  NOT NULL DEFAULT '',  -- SIP 网关名
    profile_name    VARCHAR(64)  NOT NULL DEFAULT '',  -- SIP profile
    kind            VARCHAR(16)  NOT NULL DEFAULT 'static_peer',
    host            VARCHAR(256) NOT NULL DEFAULT '',   -- SIP gateway IP
    port            INTEGER      NOT NULL DEFAULT 5060,
    username        VARCHAR(128) NOT NULL DEFAULT '',
    password        VARCHAR(256) NOT NULL DEFAULT '',
    realm           VARCHAR(128) NOT NULL DEFAULT '',
    codec_set       VARCHAR(32)  NOT NULL DEFAULT '',

    -- ★ 以下是 AI Agent 关心的字段 ★
    weight          INTEGER      NOT NULL DEFAULT 1,   -- 同 priority 时散列权
    priority        INTEGER      NOT NULL DEFAULT 1,   -- 选路优先级（升序）
    enabled         INTEGER      NOT NULL DEFAULT 1,    -- 开关
    max_channels    INTEGER      NOT NULL DEFAULT 0,   -- ★ 单 trunk 并发上限（0=无限制）
    failover_code   INTEGER      NOT NULL DEFAULT 0,   -- 失败后切换到哪个 code

    created_at      TIMESTAMPTZ DEFAULT NOW(),
    updated_at      TIMESTAMPTZ DEFAULT NOW(),
    UNIQUE(tenant_id, name)
);
```

### 1.2 C 侧选路算法（dialplans/route_table.c）

```c
// ★ 已实现的选路逻辑（rt_select）
// 1. 按 group 找到 trunk_group_t
// 2. 遍历 group 里的 trunk：
//    - enabled=0 → 跳过
//    - max_channels > 0 && in_use >= max_channels → ★ 跳过（并发已满！）
//    - priority 最小者胜出
//    - 同 priority 按 weight 散列
// 3. 返回选中的 trunk

const trunk_t *rt_select(route_table_t *t, const char *group,
                         const char *caller, int fail_reason) {
    // ... 省略 group 查找
    for (int i = 0; i < group->count; i++) {
        int ti = group->members[i].trunk_idx;
        if (!t->trunks[ti].enabled || !t->open[ti]) continue;
        // ★ 核心：并发上限检查
        if (t->trunks[ti].max_channels > 0 &&
            t->in_use[ti] >= (uint64_t)t->trunks[ti].max_channels) {
            continue;  // 这个 trunk 线满了，跳到下一个
        }
        if (best == NULL || t->trunks[ti].priority < best_prio) {
            best = &t->trunks[ti];
            best_prio = best->priority;
        }
    }
    return best;  // 全部满了 → 返回 NULL → 呼叫失败
}
```

### 1.3 热重载

```
Admin UI 改 trunk 配置 → nsbc-web API → pgx Exec UPDATE trunks SET ...
  → C 侧 trunk_table_reload_json()  → route_table 整体原子替换
  → 正在通话不受影响（新呼叫才读新配置）
```

### 1.4 能力总结

| 能力 | nsbc 实现位置 | 状态 |
|------|---------------|------|
| 租户级 trunk 隔离 | `trunks.tenant_id` | ✅ 已实现 |
| 单 trunk 并发上限 | `trunks.max_channels` + C 侧 `rt_select` 检查 | ✅ 已实现 |
| 多 trunk 同 group 散列 | `route_table.groups` + `weight` | ✅ 已实现 |
| priority 分层主备 | `trunks.priority` 升序优先 | ✅ 已实现 |
| trunk 禁用/熔断 | `trunks.enabled` + `__atomic` 快读 | ✅ 已实现 |
| 热重载 | `trunks.reload` 命令 + `route_table` 原子替换 | ✅ 已实现 |
| 运营商按前缀分流 | ❌ route_table 里没 carrier pattern | 🆕 AI Agent 侧做 |

---

## 2. 三层配置模型

AI Agent 不直接操作 SIP，只告诉 nsbc："这通电话应该从哪个 route group 出去"。nsbc 负责选具体 trunk、控制并发、failover。

```
┌─────────────────────────────────────────────────────────────────────────┐
│ Layer 1: AI Agent 租户配置（tenant.yaml / Admin UI）                     │
│                                                                         │
│  ┌─ line_groups ─────────────────────────────────────────────────────┐  │
│  │ "group_mobile":                                                  │  │
│  │   route_group_name: "tenant_001_mobile"   ← 直接映射 nsbc group   │  │
│  │   concurrent_limit: 100                   ← 租户级总并发配额       │  │
│  │   trunks:                                                         │  │
│  │     - { trunk_id: "trunk_mobile_A", share: 0.3, max_per_trunk: 30 }│  │
│  │     - { trunk_id: "trunk_mobile_B", share: 0.5, max_per_trunk: 50 }│  │
│  │     - { trunk_id: "trunk_mobile_C", share: 0.2, max_per_trunk: 20 }│  │
│  │                                                                    │  │
│  │ "group_fixed":                                                    │  │
│  │   route_group_name: "tenant_001_fixed"                           │  │
│  │   concurrent_limit: 30                                            │  │
│  │   trunks:                                                         │  │
│  │     - { trunk_id: "trunk_fixed_main", max_per_trunk: 30 }         │  │
│  └──────────────────────────────────────────────────────────────────┘  │
│                                                                         │
│  ┌─ scenario → line_group 绑定 ─────────────────────────────────────┐  │
│  │ scenario "outbound_retention" → line_group: "group_mobile"       │  │
│  │ scenario "complaint"          → line_group: "group_fixed"         │  │
│  │ campaign 指定的话优先 campaign.line_config，否则 scenario 默认    │  │
│  └──────────────────────────────────────────────────────────────────┘  │
└──────────────────────────────┬──────────────────────────────────────────┘
                               │ 外呼时
                               ▼
┌─────────────────────────────────────────────────────────────────────────┐
│ Layer 2: nsbc-web API 调用（ai-request-dial）                            │
│                                                                         │
│ POST /api/v1/ai-request-dial                                            │
│ {                                                                       │
│   "call_id": "call_xxx",                                                │
│   "tenant_id": "tenant_001",                                            │
│   "destination": "13812345678",                                          │
│   "route_group": "tenant_001_mobile",   ← AI Agent 指定 group           │
│   "scenario_id": "outbound_retention",                                  │
│   "caller_id": "40012345678"                                                  │
│ }                                                                       │
│                                                                         │
│ → C 侧 rt_select(route_table, "tenant_001_mobile", ...)                  │
│   → group 里 3 个 trunk 按 weight 散列 + 并发满了跳过 + priority 选优     │
│   → 选中 trunk_mobile_B → send_invite_b → B 腿振铃                      │
└──────────────────────────────┬──────────────────────────────────────────┘
                               │
                               ▼
┌─────────────────────────────────────────────────────────────────────────┐
│ Layer 3: nsbc trunks 表（真实 SIP trunk 资源）                           │
│                                                                         │
│  trunks:                                                                │
│  ┌───────────────────┬─────────┬──────┬─────┬──────────────┬────────┐  │
│  │ name              │ tenant  │ host  │ pri │ max_channels  │ weight │  │
│  ├───────────────────┼─────────┼──────┼─────┼──────────────┼────────┤  │
│  │ trunk_mobile_A    │ 001     │ 运营商A│  1  │ 30            │ 3      │  │
│  │ trunk_mobile_B    │ 001     │ 运营商B│  1  │ 50            │ 5      │  │
│  │ trunk_mobile_C    │ 001     │ 运营商C│  2  │ 20            │ 2      │  │
│  │ trunk_fixed_main  │ 001     │ 固话商 │  1  │ 30            │ 1      │  │
│  └───────────────────┴─────────┴──────┴─────┴──────────────┴────────┘  │
│                                                                         │
│  ★ group membership（C 侧 route_table.groups）:                         │
│    group "tenant_001_mobile" → [trunk_mobile_A, trunk_mobile_B, trunk_mobile_C]│
│    group "tenant_001_fixed" → [trunk_fixed_main]                        │
│                                                                         │
│  ★ 选路结果:                                                             │
│    priority=1 (A/B) 中按 weight 3:5 散列                                  │
│    A 满了 → 自动跳过 → B 或 C                                             │
│    A/B 都满了 → priority=2 的 C（20 线顶上）                              │
│    全部满了 → rt_select 返回 NULL → 呼叫失败（AI Agent 侧要处理）         │
└─────────────────────────────────────────────────────────────────────────┘
```

---

## 3. 完整配置示例（用户场景：100 并发 + 两条落地 30/50）

### 3.1 nsbc 侧：先建 trunk

```sql
-- DBA 在 nsbc trunks 表创建
INSERT INTO trunks (tenant_id, name, host, kind, priority, weight, max_channels, enabled) VALUES
  -- 租户 tenant_001 的移动线路
  (1, 'tenant_001_mobile_A', '10.0.0.81', 'static_peer', 1, 3, 30, 1),   -- 30 线
  (1, 'tenant_001_mobile_B', '10.0.0.82', 'static_peer', 1, 5, 50, 1),   -- 50 线
  (1, 'tenant_001_mobile_C', '10.0.0.83', 'static_peer', 2, 2, 20, 1);   -- 20 线，priority 2 当备份
```

```yaml
# nsbc trunk group 配置（C 侧 route_table.groups）
# group name 必须和 AI Agent line_groups.route_group_name 一致
route_groups:
  tenant_001_mobile:
    - trunk: tenant_001_mobile_A
    - trunk: tenant_001_mobile_B
    - trunk: tenant_001_mobile_C   # priority=2，主 trunk 都满了才用
```

```
# 让 C 侧热重载
nsbcdctl trunk reload --file route_groups.json
```

### 3.2 AI Agent 侧：line_config 绑定

```yaml
# tenant_001.yaml — 完整线路配置示例

# ============================================================
# line_groups: AI Agent 维护的"线路组"
# 每个 line_group 映射到一个 nsbc route_group
# concurrent_limit = 租户级总并发配额（AI Agent 侧硬控，不超过）
# ============================================================
line_groups:
  # 移动号码外呼组 — 100 并发需求拆分到 3 个 trunk
  group_mobile:
    route_group_name: "tenant_001_mobile"   # ← 必须和 nsbc route group 同名
    concurrent_limit: 100                    # ← AI Agent 侧硬控，最多同时发 100 通外呼
    description: "移动号码外呼组 — 主 trunk A 30线 + B 50线 + 备份 C 20线"
    trunks:
      - trunk_name: "tenant_001_mobile_A"    # ← 和 trunks.name 一致
        desired_share: 0.3                   # 期望分配 30%
        max_concurrent: 30                   # ← 对应 trunk.max_channels=30
      - trunk_name: "tenant_001_mobile_B"
        desired_share: 0.5
        max_concurrent: 50
      - trunk_name: "tenant_001_mobile_C"
        desired_share: 0.2
        max_concurrent: 20

  # 固话/400 接听组
  group_fixed_inbound:
    route_group_name: "tenant_001_fixed_in"
    concurrent_limit: 30
    trunks:
      - trunk_name: "tenant_001_fixed_main"
        max_concurrent: 30

  # 运营商 A 专线（如果租户跟运营商 A 签了专属 SLA）
  group_carrier_a:
    route_group_name: "tenant_001_carrier_a"
    concurrent_limit: 50
    trunks:
      - trunk_name: "tenant_001_carrier_a_line1"
        max_concurrent: 25
      - trunk_name: "tenant_001_carrier_a_line2"
        max_concurrent: 25

# ============================================================
# carrier_routes: 运营商前缀分流（AI Agent 侧做，因为 nsbc route_table 里没 carrier pattern）
# AI Agent 在调 nsbc-web ai-request-dial 之前，根据 destination 前缀选 line_group
# ============================================================
carrier_routes:
  - name: "移动号段 → group_mobile"
    pattern: "^1(3[4-9]|47|5[0-17]|7[2-8]|8[2-9])"
    line_group: "group_mobile"

  - name: "联通号段 → group_carrier_a"
    pattern: "^1(3[0-1]|4[56]|5[56]|66|7[05-79]|8[56])"
    line_group: "group_carrier_a"

  - name: "电信号段 → group_mobile"
    pattern: "^1(33|49|53|77|80-81|89)"
    line_group: "group_mobile"

  - name: "固定电话 → group_fixed_inbound"
    pattern: "^0\\d{2,3}"
    line_group: "group_fixed_inbound"

  - name: "默认 → group_mobile"
    pattern: "*"
    line_group: "group_mobile"

# ============================================================
# scenario 绑定 line_group（话术场景 → 线路）
# ============================================================
scenario_line_bindings:
  pre_sale:
    outbound: "group_mobile"               # 外呼售前 → 移动组
    inbound:  "group_fixed_inbound"         # 呼入售前 → 固话组

  outbound_retention:
    outbound: "group_mobile"               # 外呼老客回访 → 移动组

  complaint:
    inbound:  "group_fixed_inbound"         # 投诉呼入 → 固话组（稳定、音质好）

  after_sale:
    inbound:  "group_fixed_inbound"
    outbound: "group_mobile"

  emergency:
    outbound: "group_carrier_a"             # 紧急任务走运营商 A 专线（高优先级）

# ============================================================
# campaign 默认 line_config（外呼任务级别覆盖 scenario 默认）
# campaign.line_config > scenario_line_bindings > 默认
# ============================================================
campaign_defaults:
  concurrent_limit: 50                      # campaign 级默认并发上限
  auto_scale: true                          # 根据接通率动态调整
  scale_up_at_connect_rate: 0.4
  scale_down_at_connect_rate: 0.2
  retry_policy:
    max_attempts: 3
    intervals_min: [60, 180, 1440]
```

---

## 4. 多层并发配额控制

```
┌──────────────────────────────────────────────────────────────────┐
│  配额层级（严格从下往上控，超限就拦）                               │
│                                                                  │
│  Layer 0: nsbc trunk.max_channels = 单 trunk 物理上限             │
│           ↓ C 侧 rt_select 检查，线满自动跳过                    │
│                                                                  │
│  Layer 1: AI Agent line_group.concurrent_limit = 线路组总配额     │
│           ↓ AI Agent Go 代码控，超过就停止发外呼                   │
│                                                                  │
│  Layer 2: campaign.concurrent_limit = 外呼任务级配额             │
│           ↓ CampaignScheduler 控                                 │
│                                                                  │
│  Layer 3: tenant.max_concurrent_calls = 租户全局配额              │
│           ↓ TenantManager 启动时读，全局限流器                     │
│                                                                  │
│  Layer 4: AI Agent 进程全局 max_concurrent = 机器资源上限         │
│           ↓ 进程级信号量控制                                      │
└──────────────────────────────────────────────────────────────────┘

实际例子（tenant_001）:
  trunk_mobile_A  max_channels=30   → nsbc 侧单 trunk 30 线硬限
  trunk_mobile_B  max_channels=50   → nsbc 侧单 trunk 50 线硬限
  trunk_mobile_C  max_channels=20   → nsbc 侧单 trunk 20 线硬限
  ──────────────────────────────────────
  group_mobile    concurrent_limit=100 → AI Agent 侧这个组最多发 100 通
  ──────────────────────────────────────
  campaign_001    concurrent_limit=50  → 这个 campaign 最多 50 通
  campaign_002    concurrent_limit=30  → 那个 campaign 最多 30 通
  ──────────────────────────────────────
  tenant_001      max_concurrent=200   → 这个租户总共有 200 通配额（含呼入+外呼）

运行时:
  campaign_001 跑 50 通
  campaign_002 跑 30 通
  呼入接了 20 通
  ──────────────────────────────────────
  合计 100 通 ≤ 200 → OK
  其中 80 通外呼走 group_mobile → group_mobile limit 100 → OK
  group_mobile 里 trunk_A 跑 28 通 ≤ 30 → OK
  group_mobile 里 trunk_B 跑 48 通 ≤ 50 → OK
  group_mobile 里 trunk_C 跑 4 通 ≤ 20 → OK
```

---

## 5. Go 实现：并发控制器 + 选线路由器

### 5.1 LineGroupManager — 并发硬控

```go
// line_group_manager.go
// 租户级线路组管理器 — 并发硬控 + 线路健康监控

type LineGroupManager struct {
    tenantID string

    // 每个 line_group 的并发控制器
    groups map[string]*lineGroupController
    // groups[group_name].sem = make(chan struct{}, concurrent_limit)

    // nsbc trunk 实时状态缓存（从 nsbc-web /metrics 或 C 侧 in_use 读取）
    trunkStates map[string]*TrunkState

    // 运营商前缀 → line_group 路由
    carrierRouter *CarrierRouter
}

type lineGroupController struct {
    groupName      string
    routeGroupName string               // 对应 nsbc route group 名
    limit          int                  // concurrent_limit
    sem            chan struct{}        // 信号量，并发硬控
    trunks         []TrunkBinding       // 本 group 绑定的 trunk 列表

    // 实时状态
    activeCount    atomic.Int64         // 当前在途（正在外呼的）
}

// Acquire — 外呼前拿一个并发槽（阻塞等，超时返回 false）
// 返回 release func — 呼叫结束后必须调
func (g *lineGroupController) Acquire(ctx context.Context) (release func(), ok bool) {
    select {
    case g.sem <- struct{}{}:
        g.activeCount.Add(1)
        return func() {
            <-g.sem
            g.activeCount.Add(-1)
        }, true
    case <-ctx.Done():
        return nil, false   // campaign 已取消
    }
}

// PickRouteGroup — AI Agent 外呼调度时调
// 输入: destination 手机号 + scenario_id
// 输出: nsbc route_group 名（直接塞 ai-request-dial API）
func (m *LineGroupManager) PickRouteGroup(destination, scenarioID string) (routeGroup string, err error) {
    // 1. 运营商前缀匹配 → line_group
    lgName, err := m.carrierRouter.Match(destination)
    if err != nil {
        lgName = "group_mobile"   // 兜底
    }

    // 2. scenario 覆盖（如果 scenario 有指定就用 scenario 的）
    if binding, ok := m.scenarioBindings[scenarioID]; ok && binding.Outbound != "" {
        lgName = binding.Outbound
    }

    // 3. 拿到 line_group 配置 → route_group_name
    lg, ok := m.groups[lgName]
    if !ok {
        return "", fmt.Errorf("line_group %s not found for tenant", lgName)
    }

    return lg.routeGroupName, nil
}
```

### 5.2 nsbc-web API 调用（外呼）

```go
func (s *OutboundScheduler) FireDial(campaign *Campaign, record *NumberRecord, lgRelease func()) {
    ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
    defer cancel()

    // 1. 选 route_group
    routeGroup, err := s.lineMgr.PickRouteGroup(record.Phone, campaign.ScenarioID)
    if err != nil {
        // 选不出来 → 这个号码跳过，记日志
        s.recordFailed(record, "line_group_not_found", err.Error())
        return
    }

    // 2. 构建 nsbc-web 请求
    //    AI Agent 只告诉 nsbc "用这个 route group"
    //    nsbc C 侧 rt_select 自己选 trunk、控并发
    dialReq := AiRequestDial{
        CallID:       fmt.Sprintf("call_%s_%d", campaign.CampaignID, record.RecordID),
        TenantID:     campaign.TenantID,
        Destination:  record.Phone,
        RouteGroup:   routeGroup,          // ← 关键：nsbc 按这个 group 选 trunk
        ScenarioID:   campaign.ScenarioID,
        CallerID:     campaign.CallerIDPool.Next(),   // 400/95/企业固话轮询
        CampaignID:   campaign.CampaignID,
        NumberRecordID: record.RecordID,
        // carrier_meta 是 campaign 元数据（AI Agent 不关心，透传给 nsbc 做审计）
        CarrierMeta: map[string]any{
            "carrier":    detectCarrier(record.Phone),
            "route_group": routeGroup,
        },
    }

    // 3. 调 nsbc-web ai-request-dial
    resp, err := s.nsbcWeb.AiRequestDial(ctx, dialReq)
    if err != nil {
        s.recordFailed(record, "nsbc_dial_error", err.Error())
        lgRelease()   // ← 释放并发槽
        return
    }

    // 4. 等 nsbc SSE CALL_ANSWERED → AI Agent 开始接话
    //    并发槽保持到 CALL_END（通话结束）才释放
    s.sseGateway.RegisterWait(resp.CallID, func(event *SSEEvent) {
        if event.Event == "CALL_END" {
            lgRelease()
        }
    })
}
```

### 5.3 并发超限处理矩阵

```
场景                              谁拦            处理方式
───────────────────────────────────────────────────────────────────
Line Group 总并发满 (100/100)     AI Agent Go 侧   阻塞等 → 超时 → 跳过这通
Trunk 单线满 (30/30)              nsbc C 侧       自动跳过该 trunk → 换下一个
Campaign 级满 (50/50)             AI Agent 侧      Scheduler 不再派发新号码
租户级满 (200/200)                TenantManager    全部新外呼请求被拒绝
nsbc trunk 全部满                  nsbc C 侧       rt_select 返回 NULL → 呼叫失败
                                 → AI Agent 收到 CALL_FAILED
                                 → 自动重试失败号码（按 retry_policy）
```

### 5.4 自动扩缩容（预测式呼叫）

```go
// campaign_monitor.go — 根据接通率自动调 concurrent_limit

func (m *CampaignMonitor) autoScale(campaign *Campaign) {
    stats := m.recentConnectStats(campaign.CampaignID)

    if campaign.AutoScale {
        switch {
        // 接通率高 → 说明线路资源没浪费 → 加并发
        case stats.ConnectRate >= campaign.ScaleUpAtConnectRate:
            target := int(float64(campaign.CurrentLimit) * 1.1)   // +10%
            target = min(target, campaign.MaxLimit)
            if target > campaign.CurrentLimit {
                m.resizeSem(campaign, target)
                log.Infof("campaign %s scale up %d → %d (connect_rate=%.2f)",
                    campaign.CampaignID, campaign.CurrentLimit, target, stats.ConnectRate)
            }

        // 接通率低 → 可能是并发太高运营商限流了 → 降并发
        case stats.ConnectRate <= campaign.ScaleDownAtConnectRate:
            target := int(float64(campaign.CurrentLimit) * 0.8)   // -20%
            target = max(target, campaign.MinLimit)
            if target < campaign.CurrentLimit {
                m.resizeSem(campaign, target)
                log.Warnf("campaign %s scale down %d → %d (connect_rate=%.2f)",
                    campaign.CampaignID, campaign.CurrentLimit, target, stats.ConnectRate)
            }
        }
    }
}
```

---

## 6. 运营商前缀路由（nsbc route_table 没有，AI Agent 侧实现）

```go
// carrier_router.go

type CarrierRouter struct {
    rules []CarrierRule   // 按优先级排序的正则匹配规则
}

type CarrierRule struct {
    Name      string
    Pattern   *regexp.Regexp
    LineGroup string
}

func (r *CarrierRouter) Match(phone string) (string, error) {
    for _, rule := range r.rules {
        if rule.Pattern.MatchString(phone) {
            return rule.LineGroup, nil
        }
    }
    return "", fmt.Errorf("no carrier rule matched for %s", phone)
}

// 默认规则集（中国三大运营商 + 固话）
var defaultCarrierRules = []CarrierRule{
    // 移动号段（官方列出的 2026 年最新号段）
    {Pattern: regexp.MustCompile(`^1(3[4-9]|47|5[0-17]|7[2-8]|8[2-9])`), LineGroup: "group_mobile"},
    // 联通
    {Pattern: regexp.MustCompile(`^1(3[0-1]|4[56]|5[56]|66|7[05-79]|8[56])`), LineGroup: "group_carrier_a"},
    // 电信
    {Pattern: regexp.MustCompile(`^1(33|49|53|77|8[019])`), LineGroup: "group_mobile"},
    // 虚拟运营商
    {Pattern: regexp.MustCompile(`^1(6[25]|70|87)`), LineGroup: "group_mobile"},   // 虚拟号段质量差 → 走普通组
    // 固定电话
    {Pattern: regexp.MustCompile(`^0\d{2,3}`), LineGroup: "group_fixed_inbound"},
    // 默认
    {Pattern: regexp.MustCompile(`^`), LineGroup: "group_mobile"},
}
```

---

## 7. 完整的租户级并发配额查询 API（Admin）

```go
// GET /admin/v1/tenants/:tenant_id/line-status
// Admin 看实时线路状态、各 trunk 跑了多少通、哪里满了

type LineStatusResponse struct {
    TenantID  string                     `json:"tenant_id"`
    QueryTime time.Time                  `json:"query_time"`
    Groups    []LineGroupStatus          `json:"groups"`
    Summary   LineStatusSummary          `json:"summary"`
}

type LineGroupStatus struct {
    GroupName     string             `json:"group_name"`
    RouteGroup    string             `json:"route_group"`       // nsbc route_group 名
    Limit         int                `json:"limit"`             // concurrent_limit
    Active        int                `json:"active"`            // 正在跑的通数
    Utilization   float64            `json:"utilization"`       // active / limit
    Trunks        []TrunkRealtime    `json:"trunks"`
}

type TrunkRealtime struct {
    TrunkName     string  `json:"trunk_name"`
    MaxChannels   int     `json:"max_channels"`       // nsbc trunks.max_channels
    InUse         int     `json:"in_use"`             // nsbc C 侧 in_use 实时值
    Utilization   float64 `json:"utilization"`
    Enabled       bool    `json:"enabled"`
    HealthStatus  string  `json:"health_status"`      // healthy | degraded | full | down
    LastCheckAt   string  `json:"last_check_at"`
}

// 健康检查: SIP OPTIONS ping 每个 trunk gateway
func (s *LineHealthChecker) checkTrunk(trunk *TrunkRealtime) {
    ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
    defer cancel()

    err := s.sipClient.Options(ctx, trunk.GatewayAddr)
    switch {
    case err != nil:
        trunk.HealthStatus = "down"
    case trunk.InUse >= trunk.MaxChannels:
        trunk.HealthStatus = "full"
    case trunk.InUse > int(float64(trunk.MaxChannels)*0.8):
        trunk.HealthStatus = "degraded"
    default:
        trunk.HealthStatus = "healthy"
    }
    trunk.LastCheckAt = time.Now().Format(time.RFC3339)
}
```

Grafana 看板可以展示：
```
┌─ 租户 tenant_001 线路资源 ──────────────────────────────────┐
│                                                              │
│ group_mobile  ████████████████░░░░░░  80/100 (80%)          │
│   trunk_mobile_A  ████████████████████████░░ 28/30 (93%) ⚠  │
│   trunk_mobile_B  ██████████████████░░░░░░░░ 48/50 (96%) ⚠  │
│   trunk_mobile_C  ████░░░░░░░░░░░░░░░░░░░░░░  4/20 (20%)     │
│                                                              │
│ group_fixed_inbound  ██████████████░░░░░░░░ 25/30 (83%)      │
│   trunk_fixed_main    ██████████████░░░░░░░ 25/30 (83%)     │
│                                                              │
│ campaign 实时:                                                │
│   campaign_promo_2026q1  48/50  接通率 52%  (auto-scale ON)  │
│   campaign_retention_01  22/30  接通率 38%  (auto-scale ON)  │
│                                                              │
│ SIP 健康检查:                                                 │
│   trunk_mobile_A   healthy  (12ms RTT)                       │
│   trunk_mobile_B   healthy  (15ms RTT)                       │
│   trunk_mobile_C   healthy  (18ms RTT)                       │
│   trunk_fixed_main healthy  (9ms RTT)                        │
└──────────────────────────────────────────────────────────────┘
```

---

## 8. 热更新流程

```
Admin UI: "调整 trunk_mobile_A 并发上限 30 → 40"
  │
  ▼
Admin API Handler
  ① UPDATE trunks SET max_channels = 40 WHERE name = 'tenant_001_mobile_A'
  ② POST /nsbc/command/trunks.reload   (调用 nsbc-web 内部 API)
     → nsbc C 侧 trunk_table_reload_json()
     → route_table.groups[i].members[j].max_channels = 40
     → 新呼叫 rt_select 立即用 40 这个新值
     → 在途呼叫不受影响（C 侧 in_use 是实时计数，不是快照）
  ③ AI Agent 侧 LineGroupManager 也要同步
     → 监听 trunks 表 pg_notify（LISTEN 'trunks_changed'）
     → 收到通知 → 重新加载 line_group trunks
     → concurrent_limit 如果没变就不 resize 信号量
     → 如果变了 → 动态 resize（close + make 新 sem）

Admin UI: "改 carrier route: 170 号段走 group_carrier_a"
  │
  ▼
tenant_configs UPDATE → PG NOTIFY
  → LineGroupManager.reloadCarrierRouter()
  → 新规则立即生效（下一次 Match 就用新规则）
  → Go 里用 atomic.Value 存 carrierRouter，读无锁
```

---

## 9. 安全边界

| 风险 | 防护 |
|------|------|
| AI Agent 误发太多外呼 → 打爆 nsbc trunk | 四层并发硬控（§4）+ 每层都限 |
| 租户 A 外呼走了租户 B 的 trunk | nsbc trunks 表 tenant_id 隔离 + route_group 按租户名前缀命名（tenant_001_xxx）|
| trunk max_channels 改大导致超限 | Admin API 校验：新值不能超过运营商实际承诺的并发数（存在 trunks 表扩展字段 planned_channels）|
| 运营商 trunk 挂了 → 整组外呼失败 | nsbc 选路自动跳下一 trunk；AI Agent 侧检测 trunk health → 把故障 trunk 的呼叫自动切到备份 |
| campaign 并发 limit 被人改大 | Admin API RBAC：只有 super_admin 能改 concurrent_limit；且改后要重新计算 tenant 总配额 |

---

## 10. 总结图

```
                 ┌─ 话术场景 ───────────────┐
                 │ pre_sale                 │
                 │ outbound_retention       │
                 │ complaint                │
                 │ after_sale               │
                 │ emergency               │
                 └──────┬───────────────────┘
                        │ scenario → line_group 绑定
                        ▼
┌─ AI Agent 侧 ───────────────────────────────────────────────────────────┐
│                                                                         │
│  ┌─ line_groups ──────────────────────────────────────────────────┐     │
│  │ group_mobile:   concurrent_limit=100 → nsbc route_group=tenant_001_mobile│
│  │ group_fixed:    concurrent_limit=30  → nsbc route_group=tenant_001_fixed│
│  │ group_carrier_a:concurrent_limit=50  → nsbc route_group=tenant_001_carrier_a│
│  └────────────────────────────────────────────────────────────────┘     │
│                                                                         │
│  ┌─ carrier_routes ──────────────────────────────────────────────┐     │
│  │ 13*/14*/15* 17* 18* (移动/联通/电信) → group_mobile             │     │
│  │ 0开头 (固话)                        → group_fixed_inbound      │     │
│  │ * (兜底)                            → group_mobile             │     │
│  └────────────────────────────────────────────────────────────────┘     │
│                                                                         │
│  LineGroupManager.Acquire() → 并发硬控                                 │
│  CarrierRouter.Match(phone) → 选 line_group → route_group              │
│  CampaignScheduler.FireDial() → 调 nsbc-web ai-request-dial            │
└──────────────────────────────┬────────────────────────────────────────┘
                               │
                               ▼  POST /api/v1/ai-request-dial { route_group: "tenant_001_mobile" }
┌─ nsbc-web + C 侧 ──────────────────────────────────────────────────────┐
│                                                                         │
│  route_table.groups:                                                    │
│    "tenant_001_mobile" → [trunk_A, trunk_B, trunk_C]                   │
│    "tenant_001_fixed"  → [trunk_fixed_main]                            │
│    "tenant_001_carrier_a" → [trunk_carrier_a_1, trunk_carrier_a_2]     │
│                                                                         │
│  rt_select(route_table, route_group, caller, fail_reason):             │
│    1. 遍历 group 里的 trunk                                            │
│    2. enabled=0 → 跳过                                                 │
│    3. max_channels > 0 && in_use >= max_channels → ★ 跳过（线满了）    │
│    4. priority 最小者胜出；同 priority 按 weight 散列                   │
│    5. 返回选中的 trunk → send_invite_b                                 │
│                                                                         │
│  trunks 表 (PG):                                                        │
│  ┌─────┬───────┬──────┬────┬─────┬──────────────┬────────┐              │
│  │ name│ tenant│ host │pri │wt   │max_channels  │enabled │              │
│  ├─────┼───────┼──────┼────┼─────┼──────────────┼────────┤              │
│  │  A  │ 001   │运营商A│  1 │  3  │ 30           │  1     │              │
│  │  B  │ 001   │运营商B│  1 │  5  │ 50           │  1     │              │
│  │  C  │ 001   │运营商C│  2 │  2  │ 20           │  1     │              │
│  └─────┴───────┴──────┴────┴─────┴──────────────┴────────┘              │
│                                                                         │
│  选路结果:                                                               │
│    ├── A 满了 (30/30) → 跳过 → B 或 C                                   │
│    ├── B 满了 (50/50) → 跳过 → A 或 C                                   │
│    ├── A/B 都满了 → priority=2 的 C 顶上                                 │
│    └── A/B/C 全满 → rt_select 返回 NULL → 呼叫失败 → AI Agent 重试      │
└─────────────────────────────────────────────────────────────────────────┘
```
