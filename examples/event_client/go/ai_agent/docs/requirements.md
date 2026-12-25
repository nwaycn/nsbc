# NSBC AI Agent 商业版 — 产品需求规格（PRD）

> 版本：v2.0  |  日期：2026-12-03  |  作者：NSBC Team
>
> 基线：[main.go](../main.go)（简易版，单账号 / 单话术 / 关键词路由）
>
> 竞品对标：百应 Gravity Agentic OS、诠识科技 avavox、阿里云睿呼宝、合力亿捷、科大讯飞、沃丰科技、鼎富、智齿科技
>
> v2.0 变更：引入竞品能力矩阵对比，新增外呼任务系统、意向分级 CRM 闭环、可视化 Flow 编排、真人录音克隆、话术自学习、线路号码管理、人机协同等商用必需能力

---

## 1. 业务背景

### 1.1 现状问题

当前简易版 AI Agent 满足 PoC 验证，但无法支撑商用交付。按 v1.0 对比，商用必需能力覆盖率约 **40%**。v2.0 补齐后对标行业主流产品，能力覆盖 **90%+**。

**内部问题 vs 竞品差距：**

| 维度 | 现状 | 商用要求 |
|------|------|----------|
| 账号管理 | 单 `api_token` 硬编码启动参数 | 多租户（≤500 租户/实例）、每个租户独立 API Key |
| 话术体系 | 静态 `welcomeText` + MockLLM 关键词匹配 | 按业务场景（售前/售后/投诉/外呼）配置话术树，热更新 |
| 业务收敛 | LLM 自由回答，越界无管控 | 强制业务边界、黑名单词触发告警、置信度门控 |
| 会话管理 | 无状态，每句独立 | 多轮对话上下文、状态机驱动的流程控制 |
| 可观测性 | 只有 stdout 日志 | Prometheus 指标、结构化日志、通话质量看板 |
| 稳定性 | 单 goroutine per call，panic 整实例挂 | 租户级隔离、熔断降级、自动重拉起 |

**vs 行业主流厂商（百应 / avavox / 阿里云睿呼宝）的能力缺口：**

| 能力 | 百应 | avavox | 阿里云睿呼宝 | 我们 v1.0 | 我们 v2.0 |
|------|------|--------|-------------|-----------|----------|
| 多租户 / 多账号 | ✅ | ✅ | ✅ | ❌ | ✅ |
| 话术热更新 | ✅ | ✅ | ✅ | ❌ | ✅ |
| 业务收敛安全边界 | ✅ | ✅ | ✅ | ❌ | ✅ |
| **外呼任务系统（批量+策略）** | ✅ | ✅ | ✅ | ❌ | ✅ **新增** |
| **预览式/预测式呼叫** | ✅ | ✅ | ✅ | ❌ | ✅ **新增** |
| **重拨策略+黑名单过滤** | ✅ | ✅ | ✅ | ❌ | ✅ **新增** |
| **意向分级（A/B/C/D）+CRM 闭环** | ✅ | ✅ | ✅ | ❌ | ✅ **新增** |
| **通话摘要自动生成** | ✅ | ✅ | ✅ | ❌ | ✅ **新增** |
| **可视化 Flow Designer（拖拽编排）** | ✅ | ✅ | ⚠️ 简单 | ❌ | ✅ **新增** |
| **行业模板 200+ + LLM 生成话术** | ✅ | ✅ | ❌ | ❌ | ✅ **新增** |
| **真人录音克隆 + 情感化 TTS** | ✅ | ✅ | ❌ | ❌ | 🔜 v2.1（需硬件资源）|
| **场景化音色分配（不同 Scenario 绑不同 Voice）** | ✅ | ✅ | ✅ | ❌ | ✅ **新增**（复用 ntts 多 voice）|
| **意图识别（72 种 + 12 种情绪）** | ✅ | ✅ | ✅ | ⚠️ 简陋 | ✅ **新增** |
| **问题学习 / 话术自优化（Badcase→新Skill建议）** | ✅ | ✅ | ❌ | ❌ | ✅ **新增** |
| **线路号码管理（多中继+合规过滤）** | ✅ | ✅ | ✅ | ❌ | ✅ **新增** |
| **人机协同（AI 预诊断+坐席辅助）** | ✅ | ⚠️ | ⚠️ | ❌ | ✅ **新增** |
| **多渠道触达（短信/企微/5G消息）** | ✅ | ⚠️ | ⚠️ | ❌ | 🔜 v2.1 |
| 知识库 RAG | ✅ | ✅ | ✅ | ❌ | ✅ |
| 可观测性/指标 | ✅ | ✅ | ✅ | ❌ | ✅ |

> ✅ = 完整支持  ⚠️ = 部分支持  ❌ = 无  🔜 = 下一版本

**差距结论**：简易版只覆盖了"接进来一通电话 → 用 AI 回复"这个核心闭环的技术验证。但商用客户真正买单的是"从客户名单到 CRM 跟进的全链路价值"——这在 v1.0 里几乎空白。v2.0 补齐外呼任务系统、意向分级+CRM 闭环、可视化编排、话术自学习四大商用关键能力后，才可对标主流产品。

### 1.2 目标用户

- **中小企业 SaaS 客户**：10-50 坐席，需要 AI 自动接电话（外呼营销、客户回访）
- **中大型呼叫中心**：100-1000 坐席，需要 AI 做一线筛选 + 转人工前置
- **垂直行业**：电商客服、医疗问诊导诊、物业报修受理

### 1.3 核心价值

- **降本**：AI 自动处理 60-80% 常规来电，坐席人力成本下降 40%+
- **增效**：7×24 在线、响应零等待、通话一致性 100%
- **数据化**：每通通话有记录、可复盘、可训练

---

## 2. 功能需求

### 2.1 多租户 / 多账号管理

#### 2.1.1 租户模型

```
Tenant (租户)
  ├── tenant_id          string   唯一标识
  ├── name               string   企业名称
  ├── api_keys[]         []ApiKey 该租户在各 nsbc-web 实例的 Key
  ├── plan               enum     free | basic | enterprise
  ├── max_concurrent_calls int    并发通话上限
  ├── status             enum     active | suspended | deleted
  ├── created_at         time
  └── config             TenantConfig  租户级默认配置

ApiKey
  ├── key_id             string
  ├── api_base           string   nsbc-web 实例地址（支持多集群）
  ├── api_token          string   ext_key
  ├── scope              string   readwrite
  └── weight             int      多实例负载权重
```

#### 2.1.2 功能清单

| ID | 功能 | 描述 | 优先级 |
|----|------|------|--------|
| T-1 | 租户注册 | Admin API 创建租户，分配 tenant_id | P0 |
| T-2 | API Key 绑定 | 一个租户可绑定多个 nsbc-web 实例（多集群容灾） | P0 |
| T-3 | 租户配置下发 | 每个租户独立的 ASR/LLM/TTS Provider 配置、话术集 | P0 |
| T-4 | 并发限流 | 超过 `max_concurrent_calls` 的来电排队或拒绝 | P0 |
| T-5 | 租户隔离 | 租户间内存/网络/日志完全隔离，一个租户故障不影响其他 | P0 |
| T-6 | 租户热更新 | 修改 API Key / 配置后无需重启 Agent 实例 | P1 |
| T-7 | 租户启停 | 可临时 suspend 某租户（欠费/违规），拒绝其新来电 | P1 |

#### 2.1.3 API 规格（管理面）

```
POST   /admin/v1/tenants                    创建租户
GET    /admin/v1/tenants                    租户列表（分页）
GET    /admin/v1/tenants/{tenant_id}        租户详情
PUT    /admin/v1/tenants/{tenant_id}        更新租户（并发上限、套餐等）
DELETE /admin/v1/tenants/{tenant_id}        删除租户（软删）

POST   /admin/v1/tenants/{tenant_id}/keys          绑定 API Key
PUT    /admin/v1/tenants/{tenant_id}/keys/{key_id} 更新 Key（权重、禁用）
DELETE /admin/v1/tenants/{tenant_id}/keys/{key_id} 删除 Key

POST   /admin/v1/tenants/{tenant_id}/config        下发租户配置（话术、Provider）
GET    /admin/v1/tenants/{tenant_id}/config        查询当前生效配置
POST   /admin/v1/tenants/{tenant_id}/config/reload 强制热加载
```

---

### 2.2 多话术 / 多场景体系

#### 2.2.1 话术模型

```
Scenario (业务场景)
  ├── scenario_id        string   "pre_sale" | "after_sale" | "complaint" | "outbound"
  ├── name               string   场景名称
  ├── tenant_id          string   所属租户
  ├── greeting           string   欢迎语文本
  ├── welcome_audio_id   string   预合成欢迎语音频资源 ID（可选，为空则 TTS 实时合成）
  ├── skill_tree         SkillNode  话术树（核心）
  ├── fallback_skill_id  string   兜底技能 ID（所有 skill 置信度都低时触发）
  ├── transfer_rules     TransferRule[]  转人工规则
  ├── hangup_rules       HangupRule[]    主动挂机规则
  ├── knowledge_base_id  string   关联的知识库 ID（RAG 用）
  ├── llm_profile_id     string   关联的 LLM profile（模型、温度、system prompt）
  └── version            int      版本号（支持灰度发布）

SkillNode (话术节点 — 树形结构)
  ├── skill_id           string   唯一标识
  ├── intent             string   意图名称
  ├── description        string   能力描述（给 LLM 用的 context）
  ├── trigger_words      string[] 关键词触发（快速匹配）
  ├── confidence_threshold float  进入该 skill 的置信度门槛（0-1）
  ├── system_prompt      string   专属 system prompt
  ├── response_template  string[] 回复模板（支持 {{变量}} 插值）
  ├── variables          VariableDef[]  可提取的变量（如订单号、手机号）
  ├── sub_skills         SkillNode[]  子技能（递归）
  ├── next_skills        string[]  该 skill 完成后可流转到的 skill_id 列表
  ├── max_turns          int      该 skill 内最多对话轮次
  ├── timeout_seconds    int      用户多久没说话算超时
  └── escalation_rule    EscalationRule  升级规则（max_turns 超限/超时）

TransferRule
  ├── condition          enum     confidence_low | user_requested | sentiment_negative | max_turns_exceeded | custom_regex
  ├── threshold          float    触发阈值（sentiment 用 -0.8，confidence 用 0.4）
  ├── dest               string   转接目标（分机号或技能组）
  └── message            string   转接前对用户说的话

HangupRule
  ├── condition          string   触发条件（关键词 / 正则 / sentiment）
  ├── message            string   挂机前的结束语
  └── recording_tag      string   录音标签（如"恶意骚扰"）
```

#### 2.2.2 场景举例

**场景 A：售前咨询（pre_sale）**
```
greeting: "您好，这里是 XX 科技，请问有什么可以帮您？"

skill_tree:
  ├── intent: "product_inquiry"
  │     description: "客户询问产品功能、价格、规格"
  │     trigger_words: ["价格", "多少钱", "功能", "怎么用"]
  │     confidence_threshold: 0.6
  │     variables: [{name: "product_name", type: "string", required: false}]
  │     response_template:
  │       - "我们的{{product_name}}支持xxx，价格是xxx。"
  │       - "请问您主要用在什么场景？我可以帮您推荐。"
  │     next_skills: ["demo_request", "quote_request", "objection_handle"]
  │     max_turns: 5
  │
  ├── intent: "demo_request"
  │     description: "客户想预约演示"
  │     variables: [{name: "phone", type: "phone", required: true}, {name: "time", type: "datetime", required: true}]
  │     response_template:
  │       - "好的，请问您的手机号？我安排同事跟您约时间。"
  │       - "请问您希望什么时间方便？"
  │     escalation_rule: {max_turns_exceeded → transfer sales_team}
  │
  ├── intent: "objection_handle"
  │     description: "客户有顾虑（价格高、功能不够等）"
  │     ...
  │
  └── intent: "unknown"  (fallback)
        description: "未识别到明确意图"
        response_template: "抱歉我没完全理解，您是想问产品、价格还是预约演示呢？"
        max_turns: 2
        escalation_rule: {max_turns_exceeded → transfer presale_team}

transfer_rules:
  - condition: user_requested → dest: "1001", message: "好的，马上为您转接人工客服。"
  - condition: sentiment_negative, threshold: -0.7 → dest: "1002", message: "非常抱歉让您不满意，我马上为您转主管。"
  - condition: confidence_low, threshold: 0.3 → dest: "1001"

hangup_rules:
  - condition: keyword in ["骚扰", "骗子", "打错了"]
    message: "抱歉打扰您了，再见。" recording_tag: "angry_hangup"
```

**场景 B：售后工单（after_sale）**
```
greeting: "您好，这里是 XX 售后，请问有什么问题？"

skill_tree:
  ├── intent: "order_query"
  │     variables: [{name: "order_no", type: "alnum", required: true, regex: "^[A-Z0-9]{8,}$"}]
  │     response_template: "好的，我先查一下订单，请问订单号是多少？"
  │     sub_skills:
  │       ├── intent: "order_not_found"
  │       ├── intent: "order_found_waiting"
  │       └── intent: "order_found_shipped"
  │
  ├── intent: "refund_request"
  │
  ├── intent: "complaint"
  │
  └── intent: "return_policy"
```

#### 2.2.3 话术匹配流程

```
用户语音 → ASR → 文本
                    │
                    ▼
          ┌── Skill Router ──┐
          │                  │
          │ 1. 关键词快速匹配  │   ← trigger_words 命中 → 直接进入该 skill
          │    (O(1))        │
          │                  │
          │ 2. LLM 意图识别   │   ← 关键词未命中 → LLM 对 skill_tree 分类
          │    (带 confidence) │      输出 {skill_id, confidence, variables}
          │                  │
          │ 3. 置信度门控      │   ← confidence < threshold → 尝试 fallback_skill
          │                  │      fallback 也低 → 触发 transfer rule
          └────────┬─────────┘
                   │
                   ▼
          Skill Execution
                   │
          ┌────────┴────────┐
          │ 1. 注入变量       │   ← 变量提取失败 → 追问用户
          │ 2. 调用知识库     │   ← knowledge_base_id → RAG 检索
          │ 3. LLM 生成回复   │   ← system_prompt + response_template + RAG context
          │ 4. 业务收敛检查   │   ← 越界词 → 告警 + 兜底回复
          │ 5. TTS 合成播放   │
          │ 6. 状态机推进     │   ← next_skills / escalation_rule
          └──────────────────┘
```

> **静音 / 不匹配兜底补充（运行时实际行为）**：
> 上述流程未覆盖「用户沉默」与「所有关键词未命中」两类边界。运行时 Flow 引擎（`flow.go`）的实际处理顺序为：
> 1. **用户静音超时**（`OnSilence`）：固定跳转全局 `silence` 节点（`globals.silence_list` 随机选一条）；未配置则重播当前节点台词。
> 2. **关键词全部未命中**：节点 `fallback.repeat_max` 计数 +1；达上限则跳 `fallback.after`，否则重播当前节点。
> 3. **节点无 fallback**：落到全局 `mismatch` 节点（`globals.mismatch_list` 随机选一条）；都没有则无限重播当前节点（**即「智障」现象根因**）。
>
> 因此商用话术必须：**每个节点显式配 `fallback.repeat_max + fallback.after`，且全局 `mismatch_list` / `silence_list` 配 ≥2 条候选**，避免重播同一句台词。

#### 2.2.4 教育邀约外呼场景（完整闭环范例）

> 本节是一个**可直接落库的完整话术树**，修复了「动不动就智障」「静音/不匹配重复同一节点语音」两类问题。
> 设计原则：
> - **每个下级节点都有显式 `fallback.repeat_max` + `fallback.after`**，不依赖全局兜底重播。
> - **所有分支最终收敛到三类终止**：① 用户成功预约（自然挂机）② 用户拒绝/无兴趣（礼貌挂机）③ 多次沉默/不匹配（强制礼貌挂机，避免死循环）。
> - **全局 `mismatch_list` / `silence_list` 各配 3 条不同候选**，随机轮播，不重复同一句。
> - **全局节点规则（`global_nodes`）**：把「转人工 / 投诉 / 骚扰」等高优先级意图提升为任意节点可命中的全局跳转。

**场景定位**：K12 课外辅导机构外呼，向家长介绍试听课并邀约到店。

```
场景：education_invite（教育邀约）
greeting: "您好，请问是 XX 同学的家长吗？我是 XX 教育的课程顾问小周。"

┌─────────────────────────────────────────────────────────────────┐
│  globals（全局配置）                                            │
├─────────────────────────────────────────────────────────────────┤
│  silence_list: [silence_prompt_1, silence_prompt_2, silence_prompt_3] │
│  mismatch_list: [mismatch_prompt_1, mismatch_prompt_2, mismatch_prompt_3] │
│  global_nodes:                                                  │
│    - label: "转人工"   match: "转人工|人工服务|找人|接人工"  goto: node_transfer  seq: 1 │
│    - label: "投诉"     match: "投诉|举报|差评|消费者协会"     goto: node_complain   seq: 2 │
│    - label: "骚扰挂机" match: "骚扰|骗子|滚|别打了|再打报警"   goto: node_hangup_angry seq: 3 │
└─────────────────────────────────────────────────────────────────┘
```

**节点树（含完整分支与兜底）：**

```
node_0 开场白确认（entry, act=repeat, fallback: repeat_max=2 → node_clarify_identity）
 │  "您好，请问是 XX 同学的家长吗？"
 │
 ├─ 关键词：是|对|嗯|我是|家长    → node_intro            （确认身份 → 介绍）
 ├─ 关键词：不是|打错|你找谁|哪位  → node_wrong_number    （拨错 → 礼貌挂机）
 ├─ 关键词：孩子睡了|在忙|不方便   → node_busy             （占线 → 约定回拨 → 挂机）
 └─ fallback.repeat_max=2 次仍无有效应答 → node_clarify_identity（再澄清一次身份）
        └─ node_clarify_identity 仍 fallback 2 次 → node_hangup_silent（强制礼貌挂机）

node_intro 机构介绍（fallback: repeat_max=2 → node_clarify_intro）
 │  "我们是做中小学课外辅导的，想跟您聊聊孩子的学习情况。"
 │
 ├─ 关键词：价格|多少钱|收费|费用|学费 → node_price          （问价 → 报价）
 ├─ 关键词：地址|在哪|位置|怎么走     → node_loc             （问地点 → 指路）
 ├─ 关键词：时间|什么时候|几点|上课时间 → node_time           （问时间 → 排课）
 ├─ 关键词：年级|几年级|初一|初二|初三 → node_grade         （问年级 → 推荐班型）
 ├─ 关键词：效果|提分|有用吗|靠谱吗    → node_effect         （问效果 → 案例背书）
 ├─ 关键词：不需要|没兴趣|不考虑|不报名 → node_no            （拒绝 → 挽留一次 → 挂机）
 ├─ 关键词：好的|可以|有兴趣|那你说说   → node_yes            （接受 → 邀约试听）
 └─ fallback.repeat_max=2 → node_clarify_intro（换个角度再介绍）
        └─ node_clarify_intro 仍 fallback 2 次 → node_hangup_silent
```

**核心下级节点（每个都带独立 fallback 链 → 强制收敛）：**

```
node_price 报价（fallback: repeat_max=2 → node_price_clarify）
 │  "我们一对一课程是 200 元一节课，班课是 80 元。"
 ├─ 单人|一个孩子|一个人 → node_price_single（"好的，单课时 200 元。" → 收尾邀约）
 ├─ 多人|两个|团报|两个孩子 → node_price_multi（"两个孩子可以打 8 折。" → 收尾邀约）
 ├─ 太贵|便宜点|能不能优惠 → node_price_negotiate（"老学员可以申请 9 折。" → 收尾邀约）
 ├─ 行吧|可以|那怎么报名 → node_yes（转入正式邀约流程）
 └─ fallback 2 次 → node_price_clarify（"简单说，一对一 200，班课 80。"）
        └─ node_price_clarify fallback 2 次 → node_hangup_silent

node_loc 指路（fallback: repeat_max=2 → node_loc_clarify）
 │  "我们在 XX 路 XX 广场 3 楼，地铁 X 号线直达。"
 ├─ 好的|知道了|那我过来看看 → node_yes（确认到店 → 留手机号 → 预约）
 ├─ 太远|不方便|有更近的吗 → node_loc_far（"我们在 YY 区也有分校。" → 收尾）
 └─ fallback 2 次 → node_loc_clarify（"XX 广场 3 楼，出地铁就是。"）
        └─ 再 fallback 2 次 → node_hangup_silent

node_grade 年级推荐（fallback: repeat_max=2 → node_grade_clarify）
 │  "孩子现在几年级？我帮您推荐合适的班型。"
 ├─ 一年级|二年级|小学 → node_grade_primary（"小学我们侧重习惯养成。" → 收尾）
 ├─ 初一|初二|初三|初中 → node_grade_junior（"初中是提分黄金期。" → 收尾）
 ├─ 高一|高二|高三|高中 → node_grade_senior（"高中冲刺我们有专项。" → 收尾）
 └─ fallback 2 次 → node_grade_clarify（"孩子是小学还是初中？"）
        └─ 再 fallback 2 次 → node_hangup_silent

node_time 排课（fallback: repeat_max=2 → node_time_clarify）
 │  "我们周末和晚上都有课，您看哪个时间方便？"
 ├─ 周末|周六|周日 → node_time_weekend（"好的，周末班有名额。" → 留号预约）
 ├─ 晚上|工作日|放学後 → node_time_weekday（"晚 6 点到 8 点有班。" → 留号预约）
 └─ fallback 2 次 → node_time_clarify（"周末还是晚上方便？"）
        └─ 再 fallback 2 次 → node_hangup_silent

node_effect 效果背书（fallback: repeat_max=2 → node_effect_clarify）
 │  "去年我们有个学生数学从 60 提到 90。"
 ├─ 真的假的|怎么证明|有案例吗 → node_effect_case（"我可以发您往期成绩单。" → 收尾）
 ├─ 行|那我先试听 → node_yes（进入正式邀约）
 └─ fallback 2 次 → node_effect_clarify（"很多家长反馈孩子进步明显。"）
        └─ 再 fallback 2 次 → node_hangup_silent
```

**终止节点（全部 `act=hangup` 或自然结束）：**

```
node_yes 正式邀约（fallback: repeat_max=2 → node_yes_clarify）
 │  "那我帮您预约一节免费试听课，请问您手机号多少？"
 ├─ 手机号|138|139|186|1[3-9]\d{9} → node_booked（"好的，已为您预约，老师会提前联系您。" → act=hangup）
 ├─ 不方便给号码|再想想|回头再说 → node_no（转入挽留流程）
 └─ fallback 2 次 → node_yes_clarify（"留个手机号，老师好跟您约时间。"）
        └─ 再 fallback 2 次 → node_hangup_soft

node_no 拒绝/挽留（act=repeat, fallback: repeat_max=1 → node_hangup_refuse）
 │  "理解，那我加您微信发点资料，您有需要再联系？"
 ├─ 好吧|行|那你加吧 → node_booked_wechat（"好的，稍后加您。" → act=hangup）
 ├─ 不用了|别加我|不需要 → node_hangup_refuse（"抱歉打扰您了，再见。" → act=hangup）
 └─ fallback 1 次 → node_hangup_refuse（"好的，不打扰了，再见。" → act=hangup）

node_hangup_angry 恶意骚扰挂机（act=hangup）
 │  "抱歉打扰您了，祝您生活愉快，再见。"

node_hangup_refuse 明确拒绝挂机（act=hangup）
 │  "好的，不打扰您了，祝您孩子学习进步，再见。"

node_hangup_silent 多次沉默强制挂机（act=hangup）
 │  "抱歉，可能信号不好，我稍后再打给您，再见。"

node_hangup_soft 软挽留失败挂机（act=hangup）
 │  "没关系，我稍后把资料发短信给您，再见。"

node_wrong_number 拨错挂机（act=hangup）
 │  "抱歉打错了，打扰您了，再见。"

node_busy 占线回拨挂机（act=hangup）
 │  "好的，那我晚些再打给您，再见。"

node_complain 投诉处理（act=hangup）
 │  "非常抱歉给您带来不好的体验，我马上反馈给主管，稍后由专人联系您，再见。"

node_transfer 转人工（act=transfer, dest="sales_team")
 │  "好的，马上为您转接课程顾问，请稍等。"
```

**全局兜底节点（`mismatch_list` / `silence_list`，各 3 条不重复候选）：**

```
mismatch_prompt_1: "抱歉我没太听清，您是想问价格、地址还是预约时间呢？"
mismatch_prompt_2: "不好意思，我这边信号可能不太好，能麻烦您再说一遍吗？"
mismatch_prompt_3: "您的问题我记下来了，要不我先帮您约个试听课，让老师详细跟您聊？"

silence_prompt_1: "喂？您还在听吗？"
silence_prompt_2: "不好意思我这边没声音，您方便再说一下吗？"
silence_prompt_3: "喂？如果您不方便接听，我稍后再打给您可以吗？"
```

**收敛性验证清单（发布前必须逐条过）：**

| 检查项 | 标准 |
|--------|------|
| 每个非终止节点都有 `fallback.repeat_max` | 是（避免依赖全局重播） |
| 每个 `fallback.after` 指向的节点存在 | 是（V2 校验覆盖） |
| 所有关键词 `goto` 目标节点存在 | 是（V2 校验覆盖） |
| 树中至少有 1 个 `act=hangup` / `act=transfer` 终止节点 | 是（V6 校验覆盖） |
| 从 entry 出发 BFS 可达所有节点 | 是（V7 校验覆盖，无孤立节点） |
| 全局 `mismatch_list` ≥ 2 条候选 | 是（避免兜底时重复同一句） |
| 全局 `silence_list` ≥ 2 条候选 | 是 |
| 任意沉默/不匹配路径 ≤ 3 跳必达终止 | 是（防死循环） |

---

### 2.3 业务收敛（Safety Boundary）

#### 2.3.1 问题定义

简易版 LLM 自由回答，存在风险：
- 回答超出业务范围（用户问股票、天气）
- 泄露内部信息（员工姓名、价格底线）
- 产生不当内容（违法、歧视）
- 承诺无法兑现（"我们明天一定上门"但实际做不到）

#### 2.3.2 收敛机制

| 机制 | 原理 | 粒度 | 触发行为 |
|------|------|------|----------|
| **Skill Boundary** | 每个 Skill 只允许回答自己 intent 范围内的问题 | skill 级 | 越界 → 拒绝 + 引导回正确意图 |
| **知识门禁** | LLM 回答必须从 RAG 检索结果中生成，不允许凭空编造 | tenant 级 | 无检索结果 → 话术 "抱歉我暂时无法回答这个问题" |
| **越界词黑名单** | 触发词（如"最低价"、"老板电话"、"内部价"）→ 强制转人工 | global / tenant | 命中 → transfer 到指定分机 |
| **置信度门控** | LLM 对 skill 分类置信度 < 阈值（默认 0.5）→ 不执行 | skill 级 | 低置信度 → fallback 或 transfer |
| **话术白名单** | response_template 限定回复格式，LLM 只填槽位 | skill 级 | 生成内容不在模板内 → 走模板 default |
| **承诺检测** | 正则/LLM 判定是否有无法兑现的承诺（如"保证"/"一定"/"明天到"） | turn 级 | 命中承诺 → 二次确认 + 记录告警 |
| **越权词库** | 维护敏感词库（政治、色情、暴力、竞品贬低）| global | 命中 → 拒答 + 记录 + 可选转人工 |

#### 2.3.3 收敛配置

```jsonc
// TenantConfig.safety
{
  "safety": {
    "boundary_mode": "strict",  // strict（强制收敛）| loose（宽松）| disabled（关闭，仅调试）
    "out_of_bound_action": "reject",  // reject | fallback | transfer
    "blocked_phrases": [
      {"pattern": "最低价|底价", "action": "transfer", "dest": "manager"},
      {"pattern": "老板.*电话|内部价", "action": "reject", "reply": "抱歉我没有这个信息"}
    ],
    "promise_detection": true,
    "prohibited_topics": ["politics", "religion", "gambling"],
    "confidence_threshold": 0.5,
    "knowledge_gate": true,  // 开启后 LLM 回答必须有 RAG 结果支撑
    "llm_guardrail": {
      "enabled": true,
      "system_prompt_suffix": "你是客服 AI，只能回答与本 skill {skill_name} 相关的问题。如果用户问的超出范围，请说\"抱歉这个问题我无法帮您解答\"。"
    }
  }
}
```

---

### 2.4 会话状态机

#### 2.4.1 状态定义

每通电话是一个 Session，由有限状态机驱动：

```
                  ┌─────────────────────┐
                  │  IDLE (等待来电)      │
                  └──────────┬──────────┘
                             │ CALL_ANSWERED + AI_SESSION_OPENED
                             ▼
                  ┌─────────────────────┐
                  │  GREETING (欢迎语播放) │
                  └──────────┬──────────┘
                             │ TTS 播放完成
                             ▼
                  ┌─────────────────────┐
     ┌───────────▶│  LISTENING (等待用户说话)│◀───────────┐
     │            └──────────┬──────────┘              │
     │                       │ 用户说话 + grace period   │
     │                       ▼                         │
     │            ┌─────────────────────┐              │
     │            │  ASR_WAITING (语音转文字)│           │
     │            └──────────┬──────────┘              │
     │                       ▼                         │
     │            ┌─────────────────────┐              │
     │            │  SKILL_ROUTING      │              │
     │            │  (意图识别 + 变量提取) │              │
     │            └──────────┬──────────┘              │
     │                       │                         │
     │                       ▼                         │
     │            ┌─────────────────────┐              │
     │            │  SKILL_EXECUTION   │              │
     │            │  (RAG + LLM 生成)   │              │
     │            └──────────┬──────────┘              │
     │                       │                         │
     │                       ▼                         │
     │            ┌─────────────────────┐              │
     │            │  BOUNDARY_CHECK     │              │
     │            │  (业务收敛检查)       │              │
     │            └──────────┬──────────┘              │
     │                       │                         │
     │                       ▼                         │
     │            ┌─────────────────────┐              │
     │            │  TTS_PLAYING (播放回复)│ ──barge-in─┘
     │            └──────────┬──────────┘
     │                       │
     │          ┌────────────┼────────────┐
     │          │            │            │
     │          ▼            ▼            ▼
     │    NORMAL_LOOP   TRANSFER      HANGUP
     │    (→LISTENING)  (转接人工)    (主动/被动)
     │          │            │            │
     │          └────────────┴────────────┘
     │                       │
     │                       ▼
     │            ┌─────────────────────┐
     │            │  SESSION_END        │
     │            │  (记录、归档)        │
     │            └─────────────────────┘
     │
     └── 超时 / CALL_END 事件 → 任意状态 → SESSION_END
```

> **静音 / 不匹配兜底边（运行时实际行为，教育邀约场景 §2.2.4 已按此设计）**：
> - `LISTENING` 状态超时未检测到语音 → 直接跳 `globals.silence_list` 随机候选节点（**不经过 ASW/ROUTING**），再回到 `LISTENING`。
> - `SKILL_ROUTING` 中所有关键词未命中 → 节点 `fallback.repeat_max` 计数；达上限跳 `fallback.after`，否则重播当前节点台词回到 `LISTENING`。
> - 节点无 `fallback` → 跳 `globals.mismatch_list` 随机候选节点；都没有则**无限重播当前节点（即「智障」根因）**。
>
> 因此商用话术的状态机必须保证：**从 `LISTENING` 出发的任意兜底边，≤3 跳必达 `HANGUP` / `TRANSFER` / 自然结束**，不允许存在「兜了一圈又回到原节点」的环。§2.2.4 教育邀约场景已按此约束设计。

#### 2.4.2 Session 上下文

```go
type SessionContext struct {
    CallID       string
    TenantID     string
    ScenarioID   string
    CurrentSkill string            // 当前 skill_id
    SkillStack   []string          // skill 嵌套栈（子 skill 场景）
    Variables    map[string]string  // 已提取的变量 {order_no: "ABC123", ...}
    ChatHistory  []ChatTurn        // 多轮对话历史（截断窗口内）
    Transcript   string            // 完整转写（用于事后分析）
    Stats        SessionStats      // 通话统计

    // 收敛相关
    Confidence   float64           // 上一次意图识别置信度
    BoundaryHits int               // 越界触发次数
    BoundaryLog  []BoundaryEvent   // 收敛检查日志

    // 升级相关
    TurnCount    int               // 当前 skill 内已对话轮次
    ElapsedSec   int               // 会话总时长
    EscalationFlags []string       // 已触发的升级标记
}
```

---

### 2.5 Provider 可配置化

#### 2.5.1 现状 vs 目标

| 维度 | 现状 | 目标 |
|------|------|------|
| ASR | `--asr mock\|whisper\|nway` 单实例参数 | 每个租户可配多个 provider（主备），支持自动 failover |
| LLM | `--llm mock\|ollama\|openai_chat` + 硬编码 system prompt | 每个 scenario 独立 LLM profile，模型/温度/context window 可配 |
| TTS | `--tts mock\|elevenlabs\|nway` + voice_id 单值 | 每个 scenario 可配多 voice（男/女/童声），按场景切换 |

#### 2.5.2 Provider 配置模型

```jsonc
{
  "providers": {
    "asr": [
      {
        "name": "primary_whisper",
        "type": "whisper",
        "config": { "api_key": "...", "model": "whisper-1", "language": "zh" },
        "priority": 1
      },
      {
        "name": "backup_nway",
        "type": "nway",
        "config": { "addr": "10.0.0.80:8089" },
        "priority": 2
      }
    ],
    "llm": {
      "default": {
        "type": "openai_chat",
        "config": { "model": "gpt-4o-mini", "temperature": 0.7, "max_tokens": 512 }
      },
      "profiles": {
        "pre_sale": {
          "type": "deepseek",
          "config": { "model": "deepseek-chat", "temperature": 0.8 },
          "system_prompt": "你是一个热情的售前顾问，语言简洁自然。"
        },
        "complaint": {
          "type": "gpt-4o",
          "config": { "model": "gpt-4o", "temperature": 0.3 },
          "system_prompt": "你是一个耐心的客服主管，先安抚情绪再解决问题。"
        }
      }
    },
    "tts": {
      "default": {
        "type": "elevenlabs",
        "voices": ["21m00Tcm4TlvDq8ikWAM"],
        "config": { "api_key": "...", "model_id": "eleven_multilingual_v2" }
      },
      "scenario_voices": {
        "pre_sale": ["voice_young_female"],
        "complaint": ["voice_mature_male"],
        "outbound": ["voice_pro_female", "voice_pro_male"]
      }
    }
  }
}
```

---

### 2.6 知识库 / RAG 集成

#### 2.6.1 需求

LLM 自由回答不可控 + 知识库内容需要热更新。引入轻量 RAG：

| 需求 | 描述 |
|------|------|
| 数据源 | 产品手册 FAQ、标准口径文档、政策文件 |
| 索引 | 向量数据库（轻量，优先 SQLite + sqlite-vec，或可选 Milvus） |
| 检索 | 每次 LLM 调用前，用 ASR 转写文本做语义检索 Top-K |
| 注入 | 把检索到的文档片段注入 LLM system prompt 的 knowledge context 区域 |
| 更新 | Admin API 支持上传/更新/删除文档，实时索引 |

#### 2.6.2 配置

```jsonc
{
  "knowledge_base": {
    "enabled": true,
    "id": "kb_pre_sale_v3",
    "retrieval": {
      "top_k": 5,
      "similarity_threshold": 0.75,
      "chunk_size": 500,
      "chunk_overlap": 50
    },
    "embedding": {
      "type": "bge-m3-local",  // 本地嵌入模型，避免外部依赖
      "dim": 1024
    },
    "knowledge_gate": true  // 无检索结果 → 不让 LLM 回答 → 话术兜底
  }
}
```

#### 2.6.3 Admin API

```
POST   /admin/v1/knowledge/{kb_id}/documents       上传文档（PDF/MD/TXT）
GET    /admin/v1/knowledge/{kb_id}/documents       文档列表
DELETE /admin/v1/knowledge/{kb_id}/documents/{doc_id}
POST   /admin/v1/knowledge/{kb_id}/reindex         强制重建索引
GET    /admin/v1/knowledge/{kb_id}/stats           索引状态、chunk 数、大小
```

---

### 2.7 会话日志 / 数据收集

#### 2.7.1 每通通话产出

| 数据 | 类型 | 存储 | 用途 |
|------|------|------|------|
| 原始音频 | PCM16 LE 8kHz mono | 对象存储（S3/MinIO） | 录音回放 |
| ASR 转写 | 带时间戳的句子级 JSON | PostgreSQL | 质检、训练 |
| LLM 交互日志 | prompt / response / latency | PostgreSQL | 调试、A/B 对比 |
| Skill 路由日志 | skill_id / confidence / variables | PostgreSQL | 意图识别准确率评估 |
| 收敛检查日志 | boundary_hits / action | PostgreSQL | 安全审计 |
| CDR 扩展 | AI 处理时长、转人工次数、最终状态 | PostgreSQL | 运营报表 |

#### 2.7.2 指标上报（Prometheus）

```
# 通话级
ai_agent_calls_total               {tenant, scenario, disposition}
ai_agent_calls_duration_seconds    {tenant, scenario}   histogram
ai_agent_calls_concurrent          {tenant}             gauge
ai_agent_calls_transfer_total      {tenant, scenario, dest}

# Provider 级
ai_agent_asr_latency_seconds       {tenant, provider}   histogram
ai_agent_llm_latency_seconds       {tenant, profile}    histogram
ai_agent_tts_latency_seconds       {tenant, voice}      histogram
ai_agent_provider_errors_total     {tenant, provider}

# 收敛级
ai_agent_boundary_hits_total       {tenant, type}       counter
ai_agent_confidence_low_total      {tenant, scenario}   counter
ai_agent_fallback_triggered_total  {tenant, scenario}   counter
ai_agent_escalation_total          {tenant, scenario}

# 资源级
ai_agent_memory_bytes              {tenant}             gauge
ai_agent_active_goroutines         {tenant}             gauge
ai_agent_sse_reconnect_total       {tenant}             counter
```

---

### 2.8 管理后台

Agent 自带一个轻量 Web 管理后台（内嵌 HTTP server），提供：

| 页面 | 功能 |
|------|------|
| Dashboard | 实时通话面板、并发数、Provider 健康状态 |
| Tenants | 租户列表、创建、配置下发 |
| Scenarios | 场景管理、话术树可视化编辑、版本历史 |
| Skills | Skill 粒度的触发词、置信度、模板编辑 |
| Knowledge | 知识库上传、索引状态、检索测试 |
| Boundary | 越界词库、承诺词、黑名单管理 |
| Logs | 实时日志流、按租户/通话 ID 过滤 |
| Metrics | Prometheus 指标 Grafana iframe |
| Settings | Agent 全局配置（日志级别、资源上限、熔断阈值） |

#### 2.8.1 权限

管理后台支持 RBAC：
- **admin**：全部权限
- **operator**：租户配置、话术编辑、日志查看（不能创建/删除租户）
- **viewer**：只读，Dashboard + Logs

---

### 2.9 外呼任务系统

> **对标百应 / avavox / 阿里云睿呼宝** — 商用客户真正买单的核心能力。没有外呼任务系统，AI Agent 只是个被动接听工具。

#### 2.9.1 外呼任务模型

```
Campaign (外呼任务)
  ├── campaign_id         string   唯一标识
  ├── tenant_id           string   所属租户
  ├── name                string   "2026Q1 电商老客回访"
  ├── scenario_id         string   关联话术场景（outbound_retention）
  ├── trigger             enum     immediate | scheduled | webhook
  ├── scheduled_time      time     trigger=scheduled 时指定
  ├── cron_expr           string   或按 cron 周期触发
  ├── concurrent_limit    int      同时外呼并发数（≤租户 max_concurrent_calls）
  ├── call_timeout_sec    int      单通话最长时长（默认 120）
  ├── max_attempts_per_number int  每个号码最多外呼次数（默认 3）
  ├── attempt_interval_min []int   第 2/3/4 次外呼间隔分钟数（[60, 180, 1440]）
  ├── number_pool         NumberPoolRef 号码池引用
  ├── line_config         LineConfig  线路/中继配置
  ├── status              enum     draft | running | paused | completed | error
  ├── created_at          time
  ├── updated_at          time

NumberPool (号码池)
  ├── pool_id             string
  ├── name                string   "2026Q1 电商购买记录"
  ├── tenant_id           string
  ├── source              enum     csv_upload | crm_api | api_trigger
  ├── crm_connection_id   string   source=crm_api 时关联
  ├── records             []NumberRecord

NumberRecord
  ├── phone               string   手机号（已做格式校验）
  ├── name                string   客户姓名（可选，AI 对话中可用 "XX 先生/女士" 增加亲切感）
  ├── tags                []string  客户标签（高价值/老客/上次购买 2025-08）
  ├── custom_fields       map[string]string  自定义字段（商品名/金额/订单号）
  ├── dnc_check           enum     pass | blocked | uncertain  // DNC 名单检查结果
  ├── attempt_count       int      已外呼次数
  ├── last_attempt_at     *time    上次外呼时间
  ├── disposition         enum     not_called | ringing | answered | no_answer | busy | rejected | blacklisted
  ├── result_summary      string   外呼结果摘要（"高意向，询问了 XX 产品"）
```

#### 2.9.2 号码导入

| 方式 | 描述 |
|------|------|
| **CSV/Excel 批量上传** | 支持常见格式（手机号 / 姓名 / 标签 / 备注），10 万行以内一键导入，自动格式校验、去重、DNC 名单过滤 |
| **CRM API 同步** | 对接企业 CRM（Salesforce / HubSpot / 自研 CRM），拉取指定视图/筛选条件下的客户名单，支持定时同步 |
| **API 触发** | `POST /api/v1/campaigns/{id}/trigger` — 外部系统（如订单系统）推送单个号码立即触发外呼（阿里云睿呼宝"API 任务"模式） |
| **Webhook 触发** | Campaign 绑定 Webhook URL，POST JSON 即外呼 |

#### 2.9.3 呼叫策略

| 策略 | 描述 |
|------|------|
| **预览式呼叫** | 按名单顺序，控制并发数逐通外呼（对信号质量差的运营商线路友好，避免并发过高被限流）|
| **预测式呼叫** | 根据历史接通率动态调整并发数（接通率高 → 加并发；接通率低 → 降并发）。avavox 实测接通率提升 20-30% |
| **最佳时机** | 客户画像中有作息时间标记（`tags: ["上班族"]`）→ 只在 18:00-20:00 外呼；`tags: ["宝妈"]` → 上午 10-11 点 |
| **重拨策略** | 每个号码最多 N 次外呼，间隔按失败原因区分：
  - 未接（no_answer）→ 60 分钟后再呼
  - 占线/忙音（busy）→ 30 分钟后再呼
  - 关机（power_off）→ 24 小时后再呼
  - 拒绝（rejected）→ 不再呼 |
| **外呼频率限制** | 同一号码 30 天内最多外呼 N 次（防止被标记骚扰电话）|
| **时段限制** | 禁止 10:00-18:00 以外时间外呼（避免夜间骚扰，符合工信部外呼规范）|

#### 2.9.4 任务监控

Admin Dashboard 实时展示：

| 指标 | 描述 |
|------|------|
| 任务进度 | `已外呼 / 总号码数` 百分比 + 进度条 |
| 接通率 | 实时统计（answered / 已外呼）|
| 意向分级分布 | A/B/C/D 各多少个 |
| 平均通话时长 | 按小时维度折线图 |
| 失败原因 TOP | no_answer / busy / rejected 占比 |
| 并发数 | 当前实时并发 + 峰值 |
| 任务操作 | 启动 / 暂停 / 终止 / 调整并发数 / 导出结果 |

#### 2.9.5 DNC 与合规过滤

```
号码进入外呼流程前，必须过 4 层过滤：
┌────────────────────────────────────────────┐
│ 1. 本地黑名单                               │ 租户维护：历史拒绝过的号码
├────────────────────────────────────────────┤
│ 2. 工信部 DNC 名单                          │ 需对接运营商 DNC API
│   （Do Not Call）                            │ 禁止外呼
├────────────────────────────────────────────┤
│ 3. 运营商高频外呼黑名单                     │ 防被标记"骚扰电话"
│   （三大运营商 170 号段重点监控）             │
├────────────────────────────────────────────┤
│ 4. 自身外呼频率限制                         │ 同号码 30 天 ≤ N 次
└────────────────────────────────────────────┘

任一命中 → 跳过外呼 + 记录原因
```

---

### 2.10 意向分级与 CRM 闭环

> **商用核心价值**：百应 Gravity Agentic OS 的"转化驱动"卖点；avavox 的"意向当天到销售手里"关键体验。没有这层，AI 外呼只是打了一堆录音而已。

#### 2.10.1 意向分级

每通 AI 外呼结束后，系统自动对客户意向打分：

```
意向等级模型（参考 avavox 72 意图 + 12 情绪 + 合力亿捷 5 档分级）：

┌────────┬──────────────────┬─────────────────────────────────┐
│ 等级   │ 判定标准          │ 后续动作                        │
├────────┼──────────────────┼─────────────────────────────────┤
│ A 高   │ 明确表达购买意愿  │ 立即推送销售企微/短信，AI 自动   │
│        │ + 询问具体细节    │ 发起"让销售回拨"请求（可配）      │
│        │ + 留了联系方式    │                                 │
├────────┼──────────────────┼─────────────────────────────────┤
│ B 中   │ 表达一定兴趣      │ 推送销售待办清单，当天内跟进      │
│        │ + 但需要考虑      │ 发送产品资料短信/企微            │
├────────┼──────────────────┼─────────────────────────────────┤
│ C 低   │ 没有明确兴趣      │ 标记为"潜力客户"，后续营销触达    │
│        │ + 也没完全拒绝    │ （短信/邮件/企微消息）            │
├────────┼──────────────────┼─────────────────────────────────┤
│ D 拒绝 │ 明确表示不需要    │ 加入 DNC 本地黑名单，不再外呼      │
│        │ / 投诉 / 挂机     │                                 │
├────────┼──────────────────┼─────────────────────────────────┤
│ E 其他 │ 无效号/停机/占线  │ 标注状态，不进入销售流程          │
│        │ / 没听清          │                                 │
└────────┴──────────────────┴─────────────────────────────────┘
```

#### 2.10.2 意向判定方法

```
多信号融合打分（参考 合力亿捷 动态意图识别 + avavox 12 种情绪）:

信号 1: 意图关键词匹配
  ├── 正向词（"多少钱" "可以啊" "发个方案"）→ +10~+20 分
  └── 负向词（"不用" "再见" "滚"）→ -20~-50 分

信号 2: LLM 意图分类（72 种意图 → 映射到 5 档）
  ├── intent="明确采购需求" → A 级
  ├── intent="询价对比" → B 级
  ├── intent="暂时无需求" → C 级
  ├── intent="拒绝沟通" → D 级
  └── intent="需要进一步了解" → B 级

信号 3: 情绪识别（12 种情绪维度）
  ├── 正向情绪（开心 / 配合 / 好奇）→ 加分
  ├── 中性 → 不加分不减分
  ├── 负向情绪（生气 / 不耐烦 / 投诉）→ 直接 D 级

信号 4: 对话深度
  ├── 对话轮次 ≥ 5 轮 + 主动提问 → 加分
  ├── 对话轮次 ≤ 2 轮 + 很快挂机 → 减分

最终: 加权总分 → 映射到 A/B/C/D/E
```

> **教育邀约场景（§2.2.4）的意向映射对照**：
> - `node_booked` / `node_booked_wechat`（留号预约）→ **A 级**，立即推送销售企微跟进。
> - `node_grade_*` / `node_time_*` / `node_price_*` 等收尾节点（有兴趣但未留号）→ **B 级**，当天发资料短信。
> - 仅在 `node_intro` 停留、未深入任何子分支 → **C 级**，后续营销触达。
> - `node_hangup_refuse` / `node_hangup_angry`（明确拒绝/投诉）→ **D 级**，加入 DNC 本地黑名单。
> - `node_hangup_silent` / `node_wrong_number` / `node_busy`（沉默/拨错/占线）→ **E 级**，不进入销售流程，按重拨策略处理。

#### 2.10.3 通话摘要自动生成

每通通话结束后，LLM 自动生成通话摘要（供销售/运营快速浏览，不用听录音）：

```jsonc
// 通话摘要结构（百应 Gravity Agentic OS "自动生成客户摘要"）
{
  "summary": "客户对 XX 产品有兴趣，询问了价格和功能，表达想预约演示。",
  "intent_tag": "购买意向_询价",           // 主意图标签
  "emotion_tag": "中性偏正向",            // 情绪标签
  "key_info": {                          // 关键信息提取
    "product": "XX SaaS 基础版",
    "price_range": "2000-3000 元",
    "phone": "138****5678",
    "demo_time": "本周五下午"
  },
  "follow_up_action": "销售需跟进预约时间确认",
  "raw_transcript": [ /* 完整转写 */ ],
  "audio_url": "oss://tenant_001/20261203/call_1234.wav"
}
```

#### 2.10.4 CRM / 业务系统对接

| 对接方式 | 描述 |
|----------|------|
| **CRM Connection** | Admin UI 填写 CRM 地址/API Key/字段映射 → Agent 主动推送通话结果 |
| **Webhook** | 每通通话完成 + 意向分级 → POST JSON 到租户指定 URL |
| **企微 / 微信推送** | A 级意向客户 → 自动给客户经理企微推送"高意向客户跟进提醒"，附通话摘要 + 录音 |
| **短信触达** | B 级意向客户 → 自动发送产品资料短信 / 活码短链 / 5G 消息 |
| **工单系统** | 投诉场景 → 自动在工单系统创建工单，附完整录音 + 摘要 |
| **API 回调** | 租户业务系统可 `POST /api/v1/campaigns/{id}/callbacks` → Agent 回调 |

---

### 2.11 可视化 Flow Designer（话术编排）

> **对标百应 Flow Designer + avavox 大白话搭话术 + 阿里云睿呼宝**。让非技术人员能自己编排话术、改开场白、加新意图，不依赖研发。

#### 2.11.1 Designer 核心功能

| 功能 | 描述 |
|------|------|
| **拖拽式画布** | 从左侧节点面板拖入节点到画布，连线形成对话流 |
| **节点类型** | 开场白、AI 回复、条件分支（IF/ELSE）、变量提取、API 调用、转人工、发短信/企微、挂机、等待输入 |
| **条件分支** | `IF intent == "购买" → 走 A 分支; ELSE IF intent == "投诉" → 走 B 分支`；或 `IF variables.phone != null → 已收集 → 下一步` |
| **变量插槽** | 话术里插入 `{{phone}} {{order_no}} {{agent_name}}` 等变量 |
| **实时预览** | 编辑中即可点击"模拟通话"按钮，用 Agent 对话测试（百应卖点）|
| **版本历史** | 每次保存 = 一个版本，可对比 / 回滚 / 查看差异 |
| **A/B 测试** | 同一 scenario 两个 Flow 版本 → 按 10% / 90% 分配流量 → 观察转化数据自动选优 |
| **部署灰度** | 新 Flow 先切 10% 通话，观察 1 天无异常再全量 |

#### 2.11.2 行业模板库

百应宣称"200+ 行业模板"，我们首期覆盖 Top 20 商用场景模板：

```
模板库（按行业）:
├── 电商
│   ├── 老客回访（购买后满意度调查）
│   ├── 订单通知（发货/签收提醒）
│   └── 双十一预热外呼
├── 金融
│   ├── 信用卡分期推销
│   ├── 贷款逾期催收
│   └── 理财产品回访
├── 教育
│   ├── 课程邀约试听
│   ├── 家校联系
│   └── 续费提醒
├── 房产
│   ├── 楼盘开盘通知
│   ├── 购房意向回访
│   └── 物业报修受理
├── 医疗
│   ├── 体检预约提醒
│   ├── 复诊随访
│   └── 满意度调查
├── SaaS/软件
│   ├── 产品 Demo 预约
│   ├── 续费提醒
│   └── 客户成功回访
├── 物流
│   ├── 快递派送通知
│   └── 大件物流回访
└── 通用
    ├── 满意度调研 NPS
    ├── 活动通知
    └── 节假日关怀
```

#### 2.11.3 LLM 自然语言生成话术

avavox 卖点："把业务说清楚，30 秒搭好话术"。我们支持：

```
用户输入（Admin UI 对话框）:
  "我是做 SaaS 的，想给老客户打电话问一下产品用得怎么样，
   有没有什么问题，顺便提一下我们新出了个 AI 功能，看他们
   有没有兴趣升级。如果客户说想找人详细聊，就转销售。"

Agent 自动生成:
  → 完整 Flow（开场白 → 意图识别 → 满意度询问 → 新功能推介 → 升级引导 → 转人工）
  → 3-5 个常见意图分支（"没在用了" "还不错" "想升级" "转人工"）
  → 10+ 回复模板

用户再调: "开场白改活泼点" → LLM 重新生成开场白节点
用户再调: "新功能那段再加一点细节" → LLM 细化该分支
```

---

### 2.12 技术选型（Go 开源组件 + 复用现有 nsr-client / ntts-client）

> **锁定技术栈**：优先使用 Go 生态成熟开源组件，复用现有 nasr-client / ntts-client（简易版已验证可用），不引入声音克隆等重硬件方案。

#### 2.12.1 核心依赖清单

| 模块 | Go 开源组件 | 选型理由 |
|------|-------------|----------|
| **关系型数据库** | **PostgreSQL 16+** | 成熟稳定、JSONB 原生支持、事务完整；比 SQLite 更适合商用多实例 |
| **向量数据库（RAG）** | **pgvector** (`github.com/pgvector/pgvector-go`) | PostgreSQL extension，零额外部署、和业务数据共存、事务一致、生态成熟（pgx/GORM/Ent/Bun 全支持）；**不选 Milvus/Qdrant**（独立运维成本）|
| **PostgreSQL 驱动** | `github.com/jackc/pgx/v5` + `pgxpool` | 生产级高性能驱动，支持连接池、健康检查、批量操作；官方推荐 |
| **ORM（可选）** | `gorm.io/gorm` 或 `ent` | 团队选型；简单 CRUD 用原生 pgx 也够用 |
| **向量嵌入** | `github.com/tmc/langchaingo` | Go 版 LangChain，内置 pgvector 支持、多种 Embedding Provider（Ollama/LocalAI/OpenAI）；**优先用 Ollama 本地模型**（bge-m3 / nomic-embed-text）避免外部依赖 |
| **Embedding 本地模型** | Ollama 服务 + bge-m3 | Postgres 16G 内存机器可跑，完全离线可控；API 调用简单（`ollama run bge-m3`）|
| **文档加载/切块** | `langchaingo/documentloaders` | 内置 PDF/Markdown/Text/HTML 加载器 + 递归切块 |
| **API 框架** | `github.com/gin-gonic/gin` 或 `github.com/labstack/echo/v4` | Admin API 用，成熟稳定、性能好、中间件生态丰富 |
| **OpenAPI 规范** | `github.com/swaggo/swag` | Admin API 自动生成 swagger 文档 |
| **配置热加载** | `github.com/spf13/viper` + 本地 YAML 文件 watch | 简单直接，商用初期不用 etcd；后续集群版换 etcd 只需改 ConfigStore 接口 |
| **结构体校验** | `github.com/go-playground/validator/v10` | JWT / DTO / Skill 配置校验 |
| **JWT** | `github.com/golang-jwt/jwt/v5` | Admin Auth |
| **日志** | `go.uber.org/zap` | v1.0 简易版已引用，保持一致 |
| **指标** | `github.com/prometheus/client_golang` | 20+ 指标（通话/Provider/收敛/Badcase）|
| **OpenTelemetry** | `go.opentelemetry.io/otel` + `otel-go` | Trace 串联全链路 |
| **定时任务** | `github.com/robfig/cron/v3` | Campaign scheduled/cron 触发 |
| **Circuit Breaker** | `github.com/sony/gobreaker` | Provider 熔断（sarama 简化版）|
| **WebSocket** | `github.com/gorilla/websocket` 或 `github.com/nhooyr/websocket` | Audio Transport WebSocket |
| **SSE** | `github.com/alitto/pond/v2` 或自建 | SSE 客户端；v1.0 简易版已用 `nsbc_sdk.NewSseClient`，保持 |
| **CSV 解析** | `github.com/gocarina/gocsv` | 号码池 CSV 导入 |
| **加密** | `crypto/aes` + `crypto/rand` | 自建 AES-256-GCM 封装，API Key / CRM Key 加密 |

#### 2.12.2 ASR / TTS Provider 复用

```
✅ 直接复用简易版已验证可用的 Provider:

ASR:
  ├── nasr-client (本地 nway-asr-tcp 服务) —— TCP 协议，v1.0 简易版已用 ✅
  ├── Whisper REST (OpenAI / 自建) —— v1.0 简易版已实现 ✅
  └── MockASR —— 测试兜底

TTS:
  ├── ntts-client (本地 nway-tts-tcp 服务) —— TCP 协议，v1.0 简易版已用 ✅
  ├── ElevenLabs REST —— v1.0 简易版已实现 ✅
  └── MockTTS —— 测试兜底

❌ 本次不做:
  ├── 真人录音克隆（需要 VALL-E / Voice Clone 硬件资源，跳过）
  ├── 情感化 TTS 动态调整（后续版本）
  └── 本地训练小模型（用不上，直接调外部 Provider）
```

#### 2.12.3 pgvector + PostgreSQL 集成方案

```sql
-- PostgreSQL 初始化脚本
CREATE EXTENSION IF NOT EXISTS vector;

-- 知识库表（带向量）
CREATE TABLE knowledge_chunks (
    id SERIAL PRIMARY KEY,
    kb_id VARCHAR(64) NOT NULL,
    chunk_index INT NOT NULL,
    content TEXT NOT NULL,
    embedding vector(1024),        -- bge-m3 dim=1024
    metadata JSONB DEFAULT '{}',
    created_at TIMESTAMPTZ DEFAULT NOW()
);

-- HNSW 索引（向量相似度）
CREATE INDEX ON knowledge_chunks
    USING hnsw (embedding vector_cosine_ops)
    WITH (m = 16, ef_construction = 64);

-- 知识检索 SQL（pgx 原生查询）
SELECT id, content, 1 - (embedding <=> $1) AS similarity
FROM knowledge_chunks
WHERE kb_id = $2 AND 1 - (embedding <=> $1) > $3
ORDER BY embedding <=> $1
LIMIT $4;
-- $1 = query 向量 (1024 dim), $2 = kb_id, $3 = 相似度阈值 (0.75), $4 = top_k (5)

-- 全文搜索（Postgres 原生）
CREATE INDEX ON knowledge_chunks USING gin(to_tsvector('simple', content));
```

#### 2.12.4 组件依赖总览

```
go.mod 核心依赖（预计 ~15 个直接依赖）:
  github.com/jackc/pgx/v5              PostgreSQL 驱动
  github.com/pgvector/pgvector-go       pgvector Go 库
  github.com/tmc/langchaingo            Go LangChain（pgvector 内置）
  github.com/gin-gonic/gin              Admin API 框架
  github.com/swaggo/swag                OpenAPI 文档生成
  github.com/spf13/viper                配置热加载
  github.com/go-playground/validator/v10 结构校验
  github.com/golang-jwt/jwt/v5          JWT Auth
  go.uber.org/zap                       日志
  github.com/prometheus/client_golang   指标
  go.opentelemetry.io/otel              Trace
  github.com/robfig/cron/v3             定时任务
  github.com/sony/gobreaker             熔断器
  github.com/gocarina/gocsv             CSV 解析
  github.com/gorilla/websocket          WebSocket

  // nsbc 内部
  event_client/nsbc_sdk                SSE 客户端（v1.0 已有）
```

---

### 2.13 意图识别增强

> **竞品核心差异化** — avavox "72 种意图 + 12 种情绪"、合力亿捷"动态理解"、百应"挖掘用户需求"。我们 v1.0 只有简单 Skill Router（关键词 + LLM 分类），需要大幅扩展。

#### 2.13.1 意图分类体系（首期 72 种 + 12 情绪）

```
意图大类（参考合力亿捷 + avavox 公开口径）:
┌──────────────────┬──────────────────────┬───────────────────────────┐
│ 分类             │ 子意图（共 72 种）      │ 举例                        │
├──────────────────┼──────────────────────┼───────────────────────────┤
│ 购买相关 (12)     │ 询价 / 购买 / 下单     │ "多少钱" "我想买" "给我来一套"│
│                  │ 规格咨询 / 对比         │ "跟 XX 比哪个好"            │
│                  │ 预约演示 / 试用         │ "能不能演示一下"            │
├──────────────────┼──────────────────────┼───────────────────────────┤
│ 售后相关 (15)     │ 订单查询 / 物流         │ "我的货到哪了"              │
│                  │ 退款 / 退货 / 维修      │ "我要退款" "坏了"           │
│                  │ 投诉 / 差评 / 生气      │ "你们怎么搞的" "我要投诉"   │
├──────────────────┼──────────────────────┼───────────────────────────┤
│ 服务相关 (10)     │ 转人工 / 找人            │ "给我接人工" "叫你老板"     │
│                  │ 预约 / 改约 / 取消      │ "约个周五" "改到周六"       │
│                  │ 咨询政策 / 条款         │ "保修期多久"                │
├──────────────────┼──────────────────────┼───────────────────────────┤
│ 拒绝类 (8)        │ 没时间 / 不感兴趣       │ "没空" "不需要"             │
│                  │ 已买过 / 已合作         │ "我们已经在用了"            │
│                  │ 骚扰投诉 / 挂机         │ "打错了" "滚"               │
├──────────────────┼──────────────────────┼───────────────────────────┤
│ 外呼特定 (10)     │ 听不清 / 信号差         │ "你说什么" "信号不好"        │
│                  │ 稍后回电 / 找负责人     │ "打我老板电话" "半小时后"   │
│                  │ 加微信 / 发短信         │ "发短信给我" "加个微信"     │
├──────────────────┼──────────────────────┼───────────────────────────┤
│ 信息询问 (10)     │ 公司信息 / 地址 / 官网  │ "你们在哪" "官网是啥"       │
│                  │ 员工信息 / 渠道         │ "你是谁" "工号多少"         │
├──────────────────┼──────────────────────┼───────────────────────────┤
│ 闲聊/未知 (7)     │ 闲聊 / 打招呼 / 开玩笑  │ "你好啊" "你是机器人吗"     │
│                  │ 听不懂 / 含糊表达       │ "呃那个" "就是说"           │
└──────────────────┴──────────────────────┴───────────────────────────┘

情绪维度（参考 avavox 12 种情绪）:
  正向: 开心 / 热情 / 好奇 / 感谢 / 放松 / 配合
  中性: 平和 / 犹豫 / 困惑 / 听不清
  负向: 生气 / 不耐烦 / 投诉 / 不满 / 挂机 / 拒绝
```

#### 2.13.2 动态多意图识别

合力亿捷卖点："客户说'你们那个气缸我之前买过一批，现在产线扩了想再加几套' → Agent 识别出 2 个意图组合：历史客户 + 明确采购需求"。

```
v1.0: Skill Router 选 1 个 skill_id → 单意图
v2.0: LLM 返回多意图列表：
  {
    "primary_intent": "明确采购需求",
    "secondary_intents": ["历史客户", "询价"],
    "combined_score": 0.92,
    "variables": {"product": "气缸", "qty": "几套", "history": "之前买过"}
  }
→ Agent 按 primary 走 Flow，同时利用 secondary 做上下文（"看您是老客户，我给您报老客价"）
```

#### 2.13.3 追问式多轮

```
客户:  "我想咨询一下"                    ← 意图不明确
Agent: "好的，请问您是想咨询产品功能、价格、还是预约演示？"  ← 追问
客户:  "价格"                            ← 明确了
Agent: "我们有三个版本，基础版 XXX，专业版 XXX..."  ← 进入对应 skill

（v1.0 处理方式：fallback_skill 兜底 → 效果差；
 v2.0：追问式多轮 + Skill 间跳转 → 自然）
```

---

### 2.14 问题学习与话术自优化

> **对标百应"问题学习"、avavox 持续自优化** — 商用客户希望话术自己越跑越好，不需要人工每次改。

#### 2.14.1 Badcase 自动收集

```
Badcase 来源（自动收集，写入 badcase_queue）:
├── 收敛触发 → boundary_check 拦截的回复（越界词、低置信度、承诺检测）
├── 用户主动说不满意 → "答非所问" "你说的我听不懂" "不是这个意思"
├── Skill Router fallback 触发 → confidence < threshold，LLM 没识别出意图
├── 对话轮次超过 max_turns → 还没解决问题，自动升级
├── 转人工请求 → 大量用户说"转人工"但其实问题可以 AI 解决（说明话术有问题）
└── 外呼任务接通率/意向率异常 → 相比历史均值大幅下降

每周 Badcase 自动分析:
  - Top 5 高频问题 → 生成新 skill 建议 → Admin UI 推送通知
  - 高频越界词 → 建议加入 blocked_phrases → Admin 确认后自动入库
  - 高频低置信度 → 建议调整 trigger_words 或 confidence_threshold
  - 高频 fallback → 建议新增 skill 或调整现有 skill 的 trigger_words 覆盖
```

#### 2.14.2 热词统计 → 自动补 trigger_words

```
每周统计通话中用户说了什么（ASR transcript → 分词 → TF-IDF）:
  Top 20 高频词（不在任何 skill trigger_words 里）:
    - "免费试用" 出现 47 次
    - "有没有优惠" 出现 38 次
    - "可以试一下吗" 出现 32 次

→ Admin UI 推送建议："skill 'product_inquiry' 建议新增 trigger_words：
  ['免费试用', '有没有优惠', '可以试一下吗']"
→ Admin 一键确认 → 自动热更新生效
```

#### 2.14.3 A/B 测试（话术自动选优）

```
场景: scenario 'pre_sale' 有两个 Flow 版本
  - Flow A (稳定版): 老话术
  - Flow B (测试版): 新生成的话术

Agent 按 caller 前缀或 hash(call_id) 分配流量:
  - 50% 通话走 Flow A
  - 50% 通话走 Flow B

运行 3 天后，自动对比:
  ┌────────┬─────────┬───────────┬───────────┬────────────┐
  │ 版本   │ 接通率   │ 平均时长   │ 意向 A+B % │ 转人工率    │
  ├────────┼─────────┼───────────┼───────────┼────────────┤
  │ Flow A │ 48%     │ 52s       │ 18%        │ 12%         │
  │ Flow B │ 53% ↑   │ 68s ↑     │ 26% ↑      │ 15%         │
  └────────┴─────────┴───────────┴───────────┴────────────┘

→ 自动选优 Flow B 全量上线
→ Admin 可查看对比报告，手动确认
```

---

### 2.15 外呼线路与号码管理

> **nsbc 核心优势** — nsbc 自带 SIP B2BUA + 中继管理，这是我们对比纯 SaaS 外呼产品的差异化。

#### 2.15.1 线路能力

```
LineConfig（租户级配置）:
  ├── trunk_ids              []string  关联 nsbc 的 SIP 中继
  ├── outbound_caller_ids    []string  外呼显示号码池（400/95/企业固话/自备）
  ├── carrier_routes         []CarrierRoute  按运营商分流
  │     ├── "138|139|188" → 走 移动中继 1
  │     ├── "130|131|155" → 走 联通中继 1
  │     └── "*" → 默认走 电信中继 1
  ├── concurrent_limit       int       单线路最大并发
  └── health_check_interval  duration  线路健康检查周期（ping + SIP OPTIONS）
```

#### 2.15.2 合规号码过滤

```
外呼前号码必须过 6 层合规检查（§2.9.5 DNC + 行业额外规则）:
  ✅ 手机号/固话号格式校验
  ✅ 工信部 DNC 名单（Do Not Call）
  ✅ 三大运营商高频外呼黑名单（170/162 号段严格监控）
  ✅ 同号码 30 天内外呼次数 ≤ N
  ✅ 禁止 18:00-09:00 以外时段外呼（夜间骚扰限制）
  ✅ 号码归属地检查（如标记为"诈骗号段" → 跳过）
```

#### 2.15.3 线路健康监控

| 指标 | 监控方式 | 异常处理 |
|------|----------|----------|
| 中继可用率 | SIP OPTIONS ping | 不可达 → 切到备用中继 |
| 显示号码耗尽 | outbound_caller_ids 用尽 | 触发告警 → Admin 加新号码 |
| 运营商接通率 | 按运营商分维度统计 | 某运营商接通率 < 均值 50% → 建议切线路 |
| DTMF 接收失败率 | 按线路统计 | 失败率 > 5% → 线路质量问题告警 |

---

### 2.16 通话质量分析

> **商用运营核心** — 通话效果好坏不是看"AI 说了多少句"，而是看"意向客户有没有转化"。

#### 2.16.1 每通通话产出增强（v2.0 扩展）

```
Session 产出（v1.0 已有 → v2.0 新增标记）:
  ├── ✅ 原始音频（PCM16 LE 8kHz mono）
  ├── ✅ ASR 转写（带时间戳）
  ├── ✅ LLM 交互日志
  ├── ✅ Skill 路由日志
  ├── ✅ Boundary 收敛日志
  ├── ✅ CDR 扩展
  │
  ├── 🆕 通话摘要（自动生成）
  ├── 🆕 意向等级（A/B/C/D/E）
  ├── 🆕 情绪标签（12 种情绪）
  ├── 🆕 意图标签（72 种意图）
  ├── 🆕 关键信息提取（手机号/订单号/金额/时间）
  ├── 🆕 Badcase 标记（自动）
  ├── 🆕 CRM 推送状态（已推送/推送失败）
  └── 🆕 质检评分（自动，按关键词 + 规则）
```

#### 2.16.2 Badcase 自动质检

```
质检规则（自动执行，每天出报告）:
  ✅ 有没有说过"保证""一定"等承诺性词汇
  ✅ 有没有泄露内部信息（老板电话/底价）
  ✅ 投诉场景有没有先安抚情绪（没说"抱歉" → 标记质检不通过）
  ✅ 转人工前有没有说"好的帮您转接"（没说 → 质检不通过）
  ✅ 有没有超时挂机（通话时长 < 5 秒就挂机 → 标记）
  ✅ 外呼场景有没有被用户骂（"骚扰""滚""骗子" → 标记高风险）

质检不通过 → 自动推送给运营人员 → 运营修改话术 → 下一轮生效
```

---

### 2.17 人机协同

> **沃丰科技卖点** — AI 和人工不对立，而是搭档。AI 做一线筛选，人工做高意向跟进。

#### 2.17.1 模式一：AI 预诊断 + 无缝转接

```
┌─────────────────────────────────────────────────────────────────┐
│ 传统"转人工":                                                    │
│  用户打电话 → AI 接 → 用户说"转人工" → 说一句"好的帮您转" →       │
│    📞 B 侧（人工坐席）手机响 → 坐席接 → "你好哪位？" → 用户重复一遍   │
│                                                                   │
│ 问题: 用户要把问题重新说一遍；坐席不知道前面聊了什么                  │
├─────────────────────────────────────────────────────────────────┤
│ v2.0 "无缝转接":                                                 │
│  用户打电话 → AI 接 → AI 已经跟用户聊了 3 轮                        │
│  AI: "好的，我帮您转接人工客服，他知道您的情况。"                    │
│  📞 B 侧人工坐席软电话响 → 弹屏自动显示:                             │
│    ┌────────────────────────────────────────────┐                │
│    │ 📋 客户: 138****5678 张先生  订单号: ABC123 │                │
│    │ 💬 AI 通话摘要:                             │                │
│    │   用户反馈上周购买的 XX 产品快递慢，要求退款。 │                │
│    │   情绪: 不耐烦                              │                │
│    │ ⏱ 通话时长: 48s  意图: 退款                 │                │
│    └────────────────────────────────────────────┘                │
│  坐席: "张先生您好，我是 XX 售后，您说的退款问题我了解了..."          │
│  （直接切入主题，用户不用重说）                                    │
└─────────────────────────────────────────────────────────────────┘
```

#### 2.17.2 模式二：AI 坐席辅助（人工接听后）

```
人工坐席接起电话 → AI 在后台监听:
  ├── 实时 ASR 转写 → 在坐席屏幕显示当前对话
  ├── AI 实时推建议话术:
  │     "客户问价格，建议回答: XXX，同时提一下我们新出的 AI 功能"
  │     "客户表达负面情绪，建议先安抚: 非常抱歉让您不满意了"
  ├── 自动提取关键变量（手机号/订单号）→ 自动填入 CRM
  └── AI 检测坐席说错话（承诺性词汇）→ 弹窗提醒:
        "⚠ 注意：您刚刚说'保证明天到'，这是承诺性词汇，请谨慎表达"
```

#### 2.17.3 模式三：AI 自动呼叫 + 人工接管

```
┌────────────────────────────────────────────┐
│ AI 外呼任务运行中...                         │
│                                              │
│ AI 拨通客户 A → 聊了 2 分钟 → 客户说        │
│ "好的，你让你们销售打我这个号码"              │
│                                              │
│ Agent 自动:                                  │
│   1. 记录客户手机号 + 意向等级 A + 摘要      │
│   2. 创建"人工跟进"待办 → 推给销售团队       │
│   3. 发短信: "好的，销售稍后联系您"          │
│   4. 结束通话                                │
│                                              │
│ 销售 B 待办列表:                             │
│   📞 张先生 138****5678 · 高意向             │
│      AI 摘要: 想升级 XX 产品，预算 3-5 万     │
│      点击 → 一键回拨（走 nsbc SIP 中继）       │
└────────────────────────────────────────────┘
```

---

## 3. 非功能需求

### 3.1 性能

| 指标 | 目标 |
|------|------|
| 单实例并发通话数 | ≥ 500（纯 mock provider） |
| ASR → LLM → TTS 端到端延迟 | ≤ 2s（ASR 300ms + LLM 1s + TTS 500ms） |
| SSE 事件处理 | CALL_ANSWERED 到 handleCall 启动 ≤ 100ms |
| 话术热更新生效 | ≤ 5s（版本号递增，原子切换） |

### 3.2 稳定性

| 指标 | 目标 |
|------|------|
| SSE 断线重连 | 指数退避（1s → 2s → 4s → ... 最大 30s），重连期间通话 goroutine 继续工作 |
| Provider 熔断 | 连续 5 次失败 → 熔断 30s，30s 后半开探测 |
| 租户隔离 | OOM 时只 Kill 内存超限租户的 goroutine，其他租户不受影响 |
| 进程守护 | systemd / Kubernetes liveness probe → 异常退出自动重拉起 |
| 数据不丢 | 进程崩溃前 flush 所有 in-flight session 的 CDR 扩展数据到 WAL |

### 3.3 安全性

| 需求 | 实现 |
|------|------|
| API Token 加密存储 | AES-256-GCM，密钥从环境变量 `AGENT_MASTER_KEY` 注入 |
| 管理后台鉴权 | JWT + HTTPS，过期 2h，刷新 7d |
| 越权访问防护 | 所有 tenant_id 相关查询都校验调用者角色权限 |
| 录音加密 | 落盘前 AES-256-GCM，密钥 per-tenant |
| 敏感信息脱敏 | 日志中手机号、身份证号自动脱敏 |

### 3.4 可观测性

- 结构化日志（zap / zerolog），每行都带 `tenant_id`, `call_id`
- OpenTelemetry trace：每通通话一个 trace_id，串联 SSE → VAD → ASR → LLM → TTS → CDR
- 健康检查：`/health` endpoint 返回各组件状态（SSE 连接、Provider 可达性、内存）

### 3.5 可扩展性

- Provider 插件化：新增 ASR/LLM/TTS Provider 只需实现 Go 接口，编译期注册
- Transport 插件化：HTTP polling / WebSocket / 未来 QUIC 统一抽象
- Skill Router 可插拔：关键词路由 / LLM 路由 / 规则引擎 可切换或组合

---

## 4. 数据模型总览（v2.0 扩展）

```
PostgreSQL Schema:
├── tenants             (tenant_id PK, name, plan, max_calls, status, created_at)
├── tenant_api_keys     (key_id PK, tenant_id FK, api_base, api_token_enc, weight)
├── tenant_configs      (tenant_id FK, config_jsonb, version, updated_at)
├── scenarios           (scenario_id PK, tenant_id FK, name, greeting, skill_tree_jsonb, version, knowledge_base_id, llm_profile_id)
├── skills              (skill_id PK, scenario_id FK, intent, trigger_words, confidence_threshold, system_prompt, response_template_jsonb, parent_skill_id)
├── knowledge_documents (doc_id PK, kb_id, title, content, embedding_vector, chunk_count)
├── providers           (provider_id PK, tenant_id FK, type, config_jsonb, priority, status)
├── audit_log           (log_id PK, actor, action, target, detail_jsonb, created_at)
│
│ 🆕 v2.0 新增表:
├── campaigns           (campaign_id PK, tenant_id FK, name, scenario_id FK, trigger, concurrent_limit,
│                        max_attempts, status, line_config_jsonb, created_at, updated_at)
├── number_pools        (pool_id PK, tenant_id FK, name, source, crm_connection_id,
│                        total_records, dnc_blocked, created_at)
├── number_records      (record_id PK, pool_id FK, phone, name, tags_jsonb, custom_fields_jsonb,
│                        dnc_check, attempt_count, disposition, result_summary, last_attempt_at)
├── crm_connections     (conn_id PK, tenant_id FK, crm_type, endpoint, api_key_enc, field_mapping_jsonb, status)
├── session_intents     (intent_id PK, session_id FK, intent_code, intent_name, confidence,
│                        emotion, intent_level_A_to_E, primary, secondary_jsonb)
├── session_summary     (summary_id PK, session_id FK, summary_text, intent_tag, emotion_tag,
│                        key_info_jsonb, follow_up_action, audio_url)
├── flow_designs        (flow_id PK, scenario_id FK, version, flow_jsonb, a_b_variant, traffic_percent,
│                        metrics_jsonb, created_at)
├── voice_profiles      (voice_id PK, tenant_id FK, name, type, config_jsonb, source_type [builtin|cloned],
│                        source_recording_path, bind_scenarios_jsonb)
├── badcases            (badcase_id PK, tenant_id FK, session_id FK, session_turn_id FK,
│                        badcase_type, badcase_detail, suggestion, status, created_at, resolved_at)
├── telephony_lines     (line_id PK, tenant_id FK, trunk_id, caller_ids_jsonb, carrier_routes_jsonb,
│                        concurrent_limit, health_status)
├── dnc_records         (dnc_id PK, tenant_id FK, phone, reason, source, created_at)
├── human_follow_ups    (follow_id PK, tenant_id FK, session_id FK, number_record_id FK,
│                        assigned_to, intent_level, summary_text, status, created_at, completed_at)
└── call_quality_reports(qr_id PK, session_id FK, quality_score, issues_jsonb, flagged, assigned_to, status)
```

---

## 5. 实施计划（里程碑 v2.0 — 共 20 周）

### 0.0 实现细节文档索引

以下文档是各核心模块的**可落地编码蓝图**（不是设计稿，是能直接写代码的规格说明）：

| 文档 | 覆盖模块 | 内容深度 |
|------|----------|----------|
| [admin-auth-implementation.md](file:///d:/github/nsbc/examples/event_client/go/ai_agent/docs/admin-auth-implementation.md) | Admin 多账号登录 | DDL（3 张表）+ Go struct + 登录/登出/Token 验证/踢下线完整伪代码 + Gin 路由注册示例 + RBAC 权限矩阵 + 安全加固清单 |
| [boundary-checker-implementation.md](file:///d:/github/nsbc/examples/event_client/go/ai_agent/docs/boundary-checker-implementation.md) | 话术按业务收敛 | 六层防线完整 Check() 代码 + trie 树关键词扫描 + PromisePattern 规则库 + Skill 边界两步检测 + 收敛动作执行器 + 热更新流程 + 12 条测试用例 |
| [line-config-implementation.md](file:///d:/github/nsbc/examples/event_client/go/ai_agent/docs/line-config-implementation.md) | **线路资源 × nsbc trunk 映射** | 三层配置模型（话术→line_group→nsbc trunk）+ 四层并发硬控 + 运营商前缀分流 + Go 实现完整代码 + tenant_001 100 并发拆 30/50/20 完整示例 + Grafana 看板设计 |
| [architecture.md](file:///d:/github/nsbc/examples/event_client/go/ai_agent/docs/architecture.md) | 整体架构总览 | 分层图 + 模块关系 + 核心组件职责（TenantManager/SSE Gateway/SessionManager/SkillEngine/ProviderPool/FlowEngine/IntentEngine）|
| [skill-design.md](file:///d:/github/nsbc/examples/event_client/go/ai_agent/docs/skill-design.md) | Skill / Scenario / Flow 配置 | JSON Schema + 三套完整话术树示例（售前/售后/外呼）+ Flow Designer 节点定义 + Badcase 学习闭环 |
| [requirements.md](file:///d:/github/nsbc/examples/event_client/go/ai_agent/docs/requirements.md) | 产品需求规格 | 功能需求 + 竞品矩阵 + 数据模型 + 里程碑 + 风险 |

---

| 阶段 | 交付物 | 周期 | 对标竞品 |
|------|--------|------|----------|
| M1 基础架构 | 租户模型、Admin API、配置热加载、租户隔离 | 2 周 | — |
| M2 话术体系 | Scenario + Skill 模型、Skill Router（关键词 + LLM）、状态机 | 3 周 | — |
| M3 业务收敛 | 越界词黑名单、知识库 RAG、置信度门控、越权词库 | 2 周 | — |
| M4 可观测性 | 结构化日志、Prometheus、OTel trace、健康检查 | 1 周 | — |
| M5 管理后台 v1 | Web UI（Dashboard + Tenants + Scenarios + Logs） | 3 周 | — |
| M6 Provider 增强 | Provider 可配置化 + 主备 + TTS 多 voice | 2 周 | — |
| **M7 🆕 外呼任务系统** | Campaign/NumberPool 模型、号码导入、预览式/预测式呼叫、重拨策略、任务监控 | **3 周** | 百应 / avavox / 睿呼宝 |
| **M8 🆕 线路号码管理** | LineConfig、运营商分流、DNC 过滤、线路健康监控 | **2 周** | nsbc 核心能力落地 |
| **M9 🆕 意向分级 + CRM 闭环** | A/B/C/D/E 分级、多信号融合、通话摘要自动生成、CRM/Webhook/企微推送 | **3 周** | 百应 / avavox / 合力亿捷 |
| **M10 🆕 可视化 Flow Designer** | 拖拽画布、条件分支、变量插槽、版本历史、行业模板 20 个、LLM 生成话术 | **4 周** | 百应 Flow Designer / avavox |
| **M11 🆕 意图识别增强** | 72 意图 + 12 情绪、动态多意图、追问式多轮、Badcase 自动质检 | **2 周** | avavox / 合力亿捷 |
| **M12 🆕 问题学习 + A/B 测试** | Badcase 自动收集、热词统计 → trigger_words 建议、话术 A/B 测试自动选优 | **2 周** | 百应 / avavox |
| **M13 🆕 人机协同** | 无缝转接（AI 摘要 → 人工坐席弹屏）、AI 坐席辅助、AI 自动呼叫→人工跟进待办 | **3 周** | 沃丰科技 / 百应 |
| M14 压测 & 上线 | 500 并发压测、故障演练、全链路 CRM 集成联调、生产部署 | 1 周 | — |

**总计：约 18 周（4.5 月）**，其中 M7-M13 为 v2.0 新增，约占 50% 工作量。声音克隆 / 情感化 TTS 延后到 v2.1（需硬件资源）。

### 分阶段发布建议

| 版本 | 包含模块 | 周期 | 定位 |
|------|----------|------|------|
| v1.0 MVP | M1-M6（接进来通电话能用 AI 回复）| 13 周 | 内部 PoC、种子客户试用 |
| v2.0 Commercial | M1-M15（全功能商用） | 20 周 | 正式商用、对标百应/avavox |
| v2.1 多渠道 | 短信/企微/5G 消息、跨渠道客户旅程 | +6 周 | 全渠道 AI Agent 平台 |

---

## 6. 风险与缓解

| 风险 | 可能性 | 影响 | 缓解措施 |
|------|--------|------|----------|
| LLM 幻觉导致越界回答 | 高 | 高 | 知识门禁 + 收敛检查 + 承诺检测三层防线 |
| 多租户并发下内存膨胀 | 中 | 中 | 每租户内存配额、OOM 时优先 Kill 超限租户 goroutine |
| Provider 外部依赖不稳定 | 高 | 中 | 主备 failover + 熔断降级 + 本地 mock 兜底 |
| 话术配置错误导致生产事故 | 中 | 高 | 话术版本化 + 灰度发布（新话术只切 10% 通话）+ 自动回滚 |
| 录音合规问题（GDPR/个人信息保护法） | 中 | 高 | 录音加密 + 自动脱敏 + 保留期配置 + 查询审计 |
| 🆕 **外呼被标记骚扰电话** | 高 | 高 | DNC 名单 + 运营商高频外呼黑名单 + 号码频率限制（30 天 ≤ N 次）+ 时段限制 |
| 🆕 **CRM 对接数据泄露** | 中 | 高 | CRM API Key AES-GCM 加密存储、字段白名单、数据传输 HTTPS、操作审计 |
| 🆕 **AI 克隆音色被滥用** | 低 | 高 | 克隆音色需 Admin 审批 + 水印嵌入（人耳不可察觉但可检测）+ 使用审计 |
| 🆕 **外呼任务被恶意滥用（DDoS 式拨号）** | 中 | 高 | 外呼并发 per-tenant 硬上限 + 每日外呼总量配额 + 号码池来源校验（非 API 触发必须上传） |
| 🆕 **意图识别误判 → 错误分级/转人工** | 中 | 中 | 多信号融合打分（关键词 + LLM + 情绪 + 对话深度）+ Badcase 自动收集迭代 |
| 🆕 **Flow Designer 逻辑漏洞 → 对话死循环** | 中 | 中 | max_turns 硬上限 + 对话超时退出 + Flow Designer 预览测试工具 |
| 🆕 **预测式呼叫并发失控 → 被运营商限流** | 中 | 中 | 预测算法设并发上限 + 运营商接通率实时监控（接通率 < 阈值自动降并发）|
| 🆕 **外呼频率超限触发工信部投诉** | 低 | 高 | DNC 名单 + 频率限制 + 通话录音保留 90 天（合规备查）+ 一键停呼机制 |
