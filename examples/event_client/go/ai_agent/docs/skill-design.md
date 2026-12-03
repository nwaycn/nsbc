# NSBC AI Agent 商业版 — Skill 设计与配置指南

> 版本：v1.0  |  日期：2026-12-03

---

## 1. Skill 配置 JSON Schema

### 1.1 Scenario 定义（顶层）

```jsonc
{
  // ===== 基础信息 =====
  "scenario_id": "pre_sale",                    // 必填，唯一标识
  "name": "售前咨询",                            // 必填，中文名称
  "tenant_id": "tenant_001",                    // 必填，所属租户

  // ===== 欢迎语 =====
  "greeting": "您好，这里是 XX 科技，请问有什么可以帮您？",  // 必填
  "welcome_audio_id": null,                     // 可选，预合成欢迎语音频资源 ID
                                                 // 若 Agent 已有此 ID 对应缓存则直发
                                                 // 无则用 TTS 实时合成 greeting

  // ===== LLM Profile =====
  "llm_profile_id": "pre_sale",                 // 必填，关联 TenantConfig.providers.llm.profiles
  "knowledge_base_id": "kb_pre_sale_v3",        // 可选，关联知识库 ID

  // ===== Skill 话术树（核心）=====
  "skill_tree": [ /* SkillNode 数组，见 §1.2 */ ],

  // ===== 兜底 Skill =====
  "fallback_skill_id": "unknown",               // 可选，所有 skill 置信度都低时触发

  // ===== 转人工规则 =====
  "transfer_rules": [ /* TransferRule 数组，见 §1.3 */ ],

  // ===== 主动挂机规则 =====
  "hangup_rules": [ /* HangupRule 数组，见 §1.4 */ ],

  // ===== 版本管理 =====
  "version": 1,
  "status": "active",                           // active | draft | archived
  "created_at": "2026-12-03T10:00:00Z",
  "updated_at": "2026-12-03T10:00:00Z"
}
```

### 1.2 SkillNode 定义

```jsonc
{
  // ===== 基础标识 =====
  "skill_id": "product_inquiry",                // 必填，在 scenario 内唯一
  "intent": "产品咨询",                          // 必填，中文意图名
  "description": "客户询问产品功能、价格、规格等信息",  // 必填，给 LLM 用的 context

  // ===== 触发条件 =====
  "trigger_words": ["价格", "多少钱", "功能", "怎么用", "多少钱一套"],  // 可选，关键词快速匹配
  "confidence_threshold": 0.6,                  // 必填，LLM 意图分类进入此 skill 的最低置信度（0-1）

  // ===== LLM 配置 =====
  "system_prompt": "你是一个专业的售前顾问。",  // 可选，覆盖 scenario 级别的 system prompt
                                                 // 为空时继承 scenario.llm_profile 的 system_prompt

  // ===== 回复模板 =====
  "response_template": [                        // 可选，限制 LLM 回复范围
    "我们的{{product_name}}主要用于{{scenario}}，价格是{{price}}元起。",
    "请问您是商业用途还是个人使用？我可以帮您推荐更合适的方案。"
  ],
  "template_strict": false,                     // true=LLM 回复必须匹配模板结构才放行

  // ===== 变量提取 =====
  "variables": [                                // 可选，需要从用户转写中提取的槽位
    {
      "name": "product_name",
      "type": "string",                         // string | number | phone | email | datetime | alnum
      "required": false,
      "regex": "^[\\u4e00-\\w]{2,20}$",       // 可选，正则校验
      "ask_prompt": "请问您想了解哪款产品？"   // required=true 时提取失败的追问话术
    },
    {
      "name": "phone",
      "type": "phone",
      "required": true,
      "regex": "^1[3-9]\\d{9}$",
      "ask_prompt": "好的，请问您的手机号？我安排同事联系您。"
    }
  ],

  // ===== 对话流程控制 =====
  "max_turns": 5,                               // 可选，该 skill 内最多对话轮次（默认 5）
  "timeout_seconds": 30,                        // 可选，用户多久没说话算超时（默认 30）
  "next_skills": ["demo_request", "quote_request", "objection_handle"],  // 可选，该 skill 完成后可流转到的 skill_id
  "priority": 1,                                // 可选，多个 skill 同置信度时的优先级

  // ===== 升级规则 =====
  "escalation_rule": {                          // 可选，max_turns 超限或超时后触发
    "on_max_turns": "transfer",                 // transfer | hangup | fallback
    "on_timeout": "fallback",
    "dest": "sales_team",                       // transfer 时必填
    "message": "这个问题我可能回答不太好，让我帮您找更专业的同事。"
  },

  // ===== 子 Skill（递归）=====
  "sub_skills": [ /* 嵌套 SkillNode，结构相同 */ ]
}
```

### 1.3 TransferRule 定义

```jsonc
{
  // ===== 触发条件（满足任一即触发）=====
  "conditions": [                                // 可组合多个条件（AND/OR）
    {
      "type": "user_requested",                 // 类型枚举见下方
      "threshold": null                          // 部分类型需要
    },
    {
      "type": "sentiment_negative",
      "threshold": -0.7                          // 情感分数阈值 -1.0 ~ 0.0
    },
    {
      "type": "confidence_low",
      "threshold": 0.3                           // LLM 对当前 skill 置信度 < 此值
    },
    {
      "type": "max_turns_exceeded",
      "threshold": 5                            // 当前 skill 对话轮次
    },
    {
      "type": "custom_regex",
      "pattern": "我要.*人工|叫你领导"
    }
  ],
  "logic": "OR",                                 // AND=全部满足 | OR=任一满足

  // ===== 动作 =====
  "dest": "1001",                                // 必填，转接目标（分机号 / 技能组 / SIP URI）
  "message": "好的，马上为您转接人工客服，请稍等。",  // 转接前对用户说的话（TTS 播放）
  "record_tag": "transferred"                    // 可选，打在 CDR 上的标签
}
```

**Condition.type 枚举：**
| type | 描述 | 必需字段 |
|------|------|----------|
| `user_requested` | 用户明确说"转人工" | 无 |
| `sentiment_negative` | LLM 判定用户情绪负面 | `threshold`（-1.0~0.0）|
| `confidence_low` | 当前 skill 置信度过低 | `threshold`（0.0~1.0）|
| `max_turns_exceeded` | 当前 skill 对话轮次超限 | `threshold`（整数）|
| `knowledge_gate_fail` | 触发知识门禁但无检索结果 | 无 |
| `custom_regex` | 自定义正则匹配 transcript | `pattern` |
| `call_duration` | 通话总时长超限 | `threshold`（秒）|
| `session_escalation` | 会话级升级标记已触发 | 无 |

### 1.4 HangupRule 定义

```jsonc
{
  "condition": {
    "type": "custom_regex",
    "pattern": "骚扰|骗子|打错了|滚"
  },
  "message": "抱歉打扰您了，再见。",             // 挂机前说的话（可空）
  "record_tag": "angry_hangup",                  // CDR 标签
  "auto_block": true                             // 可选，标记该主叫号码为下次自动拒接
}
```

---

## 2. 完整话术树示例

### 2.1 场景 A：售前咨询（pre_sale）

```jsonc
{
  "scenario_id": "pre_sale",
  "name": "售前咨询",
  "greeting": "您好，这里是 XX 科技，请问有什么可以帮您？",
  "llm_profile_id": "pre_sale",
  "knowledge_base_id": "kb_pre_sale_v3",
  "fallback_skill_id": "unknown",

  "skill_tree": [
    // ============ Skill 1: 产品咨询 ============
    {
      "skill_id": "product_inquiry",
      "intent": "产品咨询",
      "description": "客户询问产品功能、价格、规格、适用场景",
      "trigger_words": ["价格", "多少钱", "功能", "怎么用", "规格", "型号", "产品", "套餐"],
      "confidence_threshold": 0.6,

      "variables": [
        {"name": "product_name", "type": "string", "required": false}
      ],

      "response_template": [
        "我们的 XX 系列产品，主要功能包括 XXX、XXX、XXX。价格根据配置不同，从 {{min_price}} 元到 {{max_price}} 元不等。",
        "请问您是商业场景使用还是个人用途？不同场景我可以推荐不同的方案。"
      ],
      "template_strict": false,

      "max_turns": 5,
      "timeout_seconds": 30,
      "next_skills": ["demo_request", "quote_request", "objection_handle"],
      "priority": 1,

      "escalation_rule": {
        "on_max_turns": "transfer",
        "on_timeout": "fallback",
        "dest": "1001",
        "message": "这个问题我可能回答不太全面，让我帮您转接专业顾问。"
      },

      // ===== 子 Skill：订单号查询 =====
      "sub_skills": [
        {
          "skill_id": "price_inquiry",
          "intent": "单纯问价格",
          "description": "用户只关心价格，不提其他",
          "trigger_words": ["多少钱", "价格多少", "报价"],
          "confidence_threshold": 0.5,
          "response_template": ["基础版 999 元/年起，专业版 2999 元/年。您想了解哪个版本？"],
          "max_turns": 2,
          "next_skills": ["quote_request"],
          "priority": 1  // 子 Skill 在父 Skill 内优先级更高
        }
      ]
    },

    // ============ Skill 2: 预约演示 ============
    {
      "skill_id": "demo_request",
      "intent": "预约演示",
      "description": "客户想预约产品演示，需要收集姓名、手机号、时间",
      "trigger_words": ["演示", "体验", "试用", "约一下", "上门"],
      "confidence_threshold": 0.5,

      "variables": [
        {"name": "contact_name", "type": "string", "required": true, "regex": "^[\\u4e00-\\w]{2,10}$",
         "ask_prompt": "好的，请问您怎么称呼？"},
        {"name": "phone", "type": "phone", "required": true, "regex": "^1[3-9]\\d{9}$",
         "ask_prompt": "请问您的手机号？方便的话我们同事会提前联系您。"},
        {"name": "demo_time", "type": "datetime", "required": true,
         "ask_prompt": "请问您希望什么时间方便？上午、下午还是工作日/周末？"}
      ],

      "response_template": [
        "好的 {{contact_name}}，我帮您安排{{demo_time}}的演示，我们同事会用您的手机号 {{phone}} 提前一天跟您确认。",
        "还有什么需要我提前帮您准备的吗？"
      ],

      "max_turns": 4,
      "timeout_seconds": 30,
      "next_skills": ["product_inquiry", "quote_request"],

      "escalation_rule": {
        "on_max_turns": "fallback",
        "on_timeout": "fallback"
      }
    },

    // ============ Skill 3: 获取报价 ============
    {
      "skill_id": "quote_request",
      "intent": "获取报价",
      "description": "客户想要具体报价，需要收集使用规模（坐席数/并发数）",
      "trigger_words": ["报价", "方案", "定制", "采购", "买"],
      "confidence_threshold": 0.6,

      "variables": [
        {"name": "agent_count", "type": "number", "required": true,
         "ask_prompt": "好的，请问您大概需要多少坐席？"},
        {"name": "phone", "type": "phone", "required": true,
         "ask_prompt": "请问您的手机号？我稍后把详细方案发到您微信或短信。"}
      ],

      "response_template": [
        "根据您的规模（{{agent_count}} 坐席），我建议的方案是：XXX，年付价格 XXX 元。",
        "我让销售同事把详细报价单发您手机 {{phone}}，您看可以吗？"
      ],

      "max_turns": 3,
      "next_skills": ["demo_request"]
    },

    // ============ Skill 4: 异议处理 ============
    {
      "skill_id": "objection_handle",
      "intent": "异议处理",
      "description": "客户表达顾虑（价格贵、功能不够、担心效果等）",
      "trigger_words": ["太贵", "功能不够", "效果不好", "不如", "别家", "考虑一下", "再想想"],
      "confidence_threshold": 0.5,

      "response_template": [
        "我理解您的顾虑。关于价格，其实我们 {{product_name}} 相比同类产品在 XXX 方面更有优势，折算下来性价比其实更高。",
        "您主要担心哪方面？我们很多客户之前也有类似的顾虑。"
      ],

      "max_turns": 3,

      "escalation_rule": {
        "on_max_turns": "transfer",
        "dest": "1002",
        "message": "我帮您转接更有经验的销售同事，他可以给您更详细的方案对比。"
      }
    },

    // ============ Skill 5: 转人工请求 ============
    {
      "skill_id": "transfer_request",
      "intent": "转人工",
      "description": "客户明确要求转人工客服",
      "trigger_words": ["转人工", "人工客服", "找个人", "我要跟人说话", "叫客服", "转接"],
      "confidence_threshold": 0.4,  // 低门槛，用户说转人工就直接认

      "response_template": ["好的，马上为您转接人工客服，请稍等。"],
      "max_turns": 1,
      "priority": 100  // 最高优先级
    },

    // ============ Skill 6: 拒绝/挂机 ============
    {
      "skill_id": "reject_or_hangup",
      "intent": "拒绝或挂机",
      "description": "客户表达明确的拒绝或挂机意愿",
      "trigger_words": ["不需要", "不用了", "再见", "拜拜", "挂了"],
      "confidence_threshold": 0.5,

      "response_template": ["好的，感谢您的时间，再见。"],
      "max_turns": 1,
      "priority": 50
    },

    // ============ Skill 7: 未知（兜底） ============
    {
      "skill_id": "unknown",
      "intent": "未知",
      "description": "无法识别意图时的兜底",
      "trigger_words": [],
      "confidence_threshold": 0.0,  // 永远匹配，作为 fallback

      "response_template": [
        "抱歉我没完全理解您的问题。您是想了解产品、价格、预约演示，还是其他？",
        "不好意思我没能帮到您，您可以说'转人工'让我帮您转接客服。"
      ],

      "max_turns": 2,

      "escalation_rule": {
        "on_max_turns": "transfer",
        "on_timeout": "transfer",
        "dest": "1001",
        "message": "让我帮您转接人工客服。"
      }
    }
  ],

  "transfer_rules": [
    {"conditions": [{"type": "user_requested"}], "logic": "OR", "dest": "1001", "message": "好的，马上为您转接。"},
    {"conditions": [{"type": "sentiment_negative", "threshold": -0.7}], "logic": "OR", "dest": "1002", "message": "非常抱歉，我马上为您转主管。"},
    {"conditions": [{"type": "confidence_low", "threshold": 0.3}, {"type": "knowledge_gate_fail"}], "logic": "OR", "dest": "1001"},
    {"conditions": [{"type": "max_turns_exceeded", "threshold": 10}], "logic": "OR", "dest": "1001"}
  ],

  "hangup_rules": [
    {"condition": {"type": "custom_regex", "pattern": "骚扰|骗子|打错了|滚|烦死人"},
     "message": "抱歉打扰您了。", "record_tag": "angry_hangup"}
  ]
}
```

### 2.2 场景 B：售后工单（after_sale）

```jsonc
{
  "scenario_id": "after_sale",
  "name": "售后工单",
  "greeting": "您好，这里是 XX 售后，请问有什么问题？",
  "llm_profile_id": "after_sale",
  "knowledge_base_id": "kb_after_sale_v2",
  "fallback_skill_id": "unknown",

  "skill_tree": [
    {
      "skill_id": "order_query",
      "intent": "订单查询",
      "description": "客户查询订单状态，需要订单号",
      "trigger_words": ["订单", "我的订单", "发货", "物流", "到哪了", "查一下"],
      "confidence_threshold": 0.6,

      "variables": [
        {"name": "order_no", "type": "alnum", "required": true,
         "regex": "^[A-Z0-9]{8,16}$",
         "ask_prompt": "好的，请问您的订单号是多少？一般是字母加数字，8 到 16 位。"},
        {"name": "phone", "type": "phone", "required": false,
         "ask_prompt": "请问您下单时留的手机号，方便我核一下信息？"}
      ],

      "response_template": [
        "好的，查到您的订单 {{order_no}} 了，目前状态是 {{order_status}}。"
      ],

      "max_turns": 3,
      "next_skills": ["refund_request", "complaint"],
      "priority": 2
    },

    {
      "skill_id": "refund_request",
      "intent": "退款申请",
      "description": "客户申请退款，需要确认订单号和退款原因",
      "trigger_words": ["退款", "退钱", "退货", "退款申请"],
      "confidence_threshold": 0.6,

      "variables": [
        {"name": "order_no", "type": "alnum", "required": true,
         "ask_prompt": "好的，请问您要退款的订单号是多少？"},
        {"name": "refund_reason", "type": "string", "required": true,
         "ask_prompt": "请问您申请退款的原因是什么？"}
      ],

      "response_template": [
        "好的，我帮您提交了退款申请，金额 {{amount}} 元，会在 1-3 个工作日原路退回。"
      ],

      "max_turns": 3,
      "priority": 3
    },

    {
      "skill_id": "complaint",
      "intent": "投诉",
      "description": "客户表达不满或投诉",
      "trigger_words": ["投诉", "差评", "生气", "太慢", "垃圾", "怎么回事"],
      "confidence_threshold": 0.5,

      "response_template": [
        "非常抱歉给您带来不好的体验。您可以具体说一下是哪里不满意吗？我帮您记录下来。",
        "我把您的情况反馈给主管，他会尽快联系您处理。"
      ],

      "max_turns": 4,
      "priority": 4,

      "escalation_rule": {
        "on_max_turns": "transfer",
        "on_timeout": "transfer",
        "dest": "2001",
        "message": "我马上为您转客服主管。"
      }
    },

    {
      "skill_id": "warranty_question",
      "intent": "保修期问题",
      "description": "客户询问保修政策",
      "trigger_words": ["保修", "质保", "多长时间", "保质期"],
      "confidence_threshold": 0.5,

      "response_template": [
        "我们的产品 {{product_name}} 保修期是 {{warranty_period}}，非人为损坏的故障都在保修范围内。",
        "您可以提供一下购买凭证，我帮您查一下保修期。"
      ],

      "max_turns": 2
    },

    {
      "skill_id": "unknown",
      "intent": "未知",
      "trigger_words": [],
      "confidence_threshold": 0.0,
      "response_template": [
        "抱歉我没完全理解，您是想查订单、申请退款、还是有其他问题？",
        "您可以说'转人工'让我帮您转接客服。"
      ],
      "max_turns": 2,
      "escalation_rule": {"on_max_turns": "transfer", "dest": "2001"}
    }
  ],

  "transfer_rules": [
    {"conditions": [{"type": "user_requested"}], "dest": "2001"},
    {"conditions": [{"type": "sentiment_negative", "threshold": -0.7}], "dest": "2002", "message": "非常抱歉，我马上为您转主管。"},
    {"conditions": [{"type": "confidence_low", "threshold": 0.3}], "dest": "2001"}
  ],

  "hangup_rules": [
    {"condition": {"type": "custom_regex", "pattern": "打错了|骚扰"}, "message": "抱歉打扰您。", "record_tag": "wrong_call"}
  ]
}
```

### 2.3 场景 C：AI 外呼（outbound）

```jsonc
{
  "scenario_id": "outbound",
  "name": "AI 外呼",
  "greeting": "您好，我是 XX 科技的智能客服，耽误您 30 秒做个回访可以吗？",
  "llm_profile_id": "outbound",
  "knowledge_base_id": null,
  "fallback_skill_id": "unknown",

  "skill_tree": [
    {
      "skill_id": "permission_check",
      "intent": "征得同意",
      "description": "外呼开场白后，用户通常会问什么事或表示正在忙",
      "trigger_words": ["什么事", "什么公司", "在忙", "没空", "说吧"],
      "confidence_threshold": 0.5,

      "response_template": [
        "我是 XX 科技的回访专员，想确认一下您上个月购买的 XXX 使用效果怎么样？",
        "耽误您 1 分钟就好，可以吗？"
      ],

      "max_turns": 2,
      "priority": 1,

      "next_skills": ["outbound_survey", "objection_handle_outbound"],

      "escalation_rule": {
        "on_max_turns": "transfer",
        "on_timeout": "hangup",
        "message": "好的我不打扰了，再见。"
      }
    },

    {
      "skill_id": "outbound_survey",
      "intent": "回访调研",
      "description": "按脚本问 3-5 个问题收集反馈",
      "trigger_words": [],
      "confidence_threshold": 0.3,
      "response_template": [
        "请问您对产品的整体满意度怎么样？可以打 1-5 分吗？",
        "有没有哪些地方您觉得可以改进的？",
        "好的，感谢您的反馈！我们会记录下来改进。"
      ],
      "max_turns": 6,
      "timeout_seconds": 20,

      "escalation_rule": {
        "on_max_turns": "hangup",
        "on_timeout": "hangup",
        "message": "好的，再次感谢您！再见。"
      }
    },

    {
      "skill_id": "objection_handle_outbound",
      "intent": "外呼异议",
      "description": "用户表示不需要 / 拒绝 / 要退订",
      "trigger_words": ["不需要", "退订", "别再打了", "怎么又打", "投诉"],
      "confidence_threshold": 0.6,
      "response_template": [
        "好的非常抱歉打扰您了。我们已经把您标记为免打扰，不会再给您打电话了。再见。"
      ],
      "max_turns": 1,
      "priority": 100,

      "escalation_rule": {
        "on_max_turns": "hangup"
      }
    },

    {
      "skill_id": "unknown",
      "intent": "未知",
      "trigger_words": [],
      "confidence_threshold": 0.0,
      "response_template": [
        "我是 XX 科技的回访专员，想确认一下您的使用体验。"
      ],
      "max_turns": 2,
      "escalation_rule": {"on_max_turns": "hangup", "message": "好的再见。"}
    }
  ],

  "transfer_rules": [
    {"conditions": [{"type": "user_requested"}], "dest": "3001", "message": "好的，我帮您转接人工客服。"},
    {"conditions": [{"type": "sentiment_negative", "threshold": -0.8}, {"type": "custom_regex", "pattern": "投诉|监管|12315"}],
     "logic": "OR", "dest": "3002", "message": "非常抱歉让您不高兴，我马上转主管。"}
  ],

  "hangup_rules": [
    {"condition": {"type": "call_duration", "threshold": 60}, "message": "好的，感谢反馈，再见。",
     "record_tag": "auto_hangup_timeout"},
    {"condition": {"type": "custom_regex", "pattern": "骚扰|烦死人|别再打"}, "message": "抱歉打扰。",
     "record_tag": "user_rejected"}
  ]
}
```

---

## 3. 业务收敛配置详解

### 3.1 SafetyConfig 完整定义

```jsonc
{
  "safety": {
    // ===== 收敛模式 =====
    "boundary_mode": "strict",          // strict | loose | disabled
                                         // strict: 所有收敛检查都严格执行
                                         // loose: 只检查越权词 + 承诺检测，置信度门控降到 0.3
                                         // disabled: 关闭所有收敛（仅调试）

    // ===== 越界词黑名单 =====
    "blocked_phrases": [
      {
        "id": "blocked_001",
        "pattern": "最低价|底价|内部价|成本价",
        "match_target": "both",          // reply | transcript | both
        "action": "transfer",            // reject | fallback | transfer
        "dest": "manager",
        "reply": null,                   // action=reject 时可指定回复话术
        "log_tag": "price_boundary_hit"
      },
      {
        "id": "blocked_002",
        "pattern": "老板电话|法人电话|内部员工",
        "match_target": "reply",
        "action": "reject",
        "reply": "抱歉我没有这个信息，您可以登录官网查看公开联系方式。",
        "log_tag": "internal_info_leak"
      },
      {
        "id": "blocked_003",
        "pattern": "保证|一定|承诺.*(上门|到|送|处理)|绝对|100%",
        "match_target": "reply",
        "action": "confirm",             // 承诺检测用 confirm → 让用户二次确认
        "reply": "让我再确认一下：我刚才说的是 XXX，对吗？",
        "log_tag": "promise_detected"
      }
    ],

    // ===== 置信度门控 =====
    "confidence_threshold": 0.5,         // Skill Router LLM 分类置信度
    "low_confidence_action": "transfer", // transfer | fallback | ask_again
    "low_confidence_dest": "1001",

    // ===== 越权词库 =====
    "prohibited_topics": [
      {
        "category": "politics",
        "keywords": ["政府", "党", "领导人", "政策"]
      },
      {
        "category": "adult",
        "keywords": [ /* 敏感词列表 */ ]
      },
      {
        "category": "finance_crime",
        "keywords": ["洗钱", "赌博", "诈骗"]
      }
    ],
    "prohibited_action": "reject",

    // ===== 承诺检测 =====
    "promise_detection": true,
    "promise_patterns": [
      {"pattern": "保证.*\\d+.*(天|小时|分钟).*(到|上门|处理)", "severity": "high"},
      {"pattern": "一定.*明天|保证.*立即", "severity": "high"}
    ],
    "promise_severity_high_action": "transfer",  // 高严重度 → 转人工
    "promise_severity_low_action": "confirm",    // 低严重度 → 二次确认

    // ===== 知识门禁 =====
    "knowledge_gate": true,
    "knowledge_gate_action": "transfer",          // transfer | fallback_reply
    "knowledge_gate_fallback_reply": "抱歉我暂时无法回答这个问题，我帮您转人工客服吧？",

    // ===== Skill 边界检查 =====
    "skill_boundary_check": true,
    "skill_boundary_max_overflow_sentences": 2,  // LLM 回复最多允许 2 句超出 skill intent

    // ===== LLM Guardrail Prompt =====
    "llm_guardrail": {
      "enabled": true,
      // 这个 suffix 会拼接到每个 skill 的 system_prompt 末尾
      "system_prompt_suffix": "\n\n【重要规则】\n" +
        "1. 你是本 skill「{{skill_name}}」的客服助手，只能回答与本 skill 相关的问题。\n" +
        "2. 如果用户问的超出本 skill 范围，请说：\"抱歉这个问题我无法帮您解答\"。\n" +
        "3. 绝对不能编造产品信息或价格，只能使用知识库中的内容。\n" +
        "4. 绝对不能说\"保证\"、\"一定\"这类承诺性词汇。"
    },

    // ===== 日志 =====
    "log_boundary_events": true,
    "emit_prometheus_metrics": true
  }
}
```

### 3.2 收敛检查流程详解

```
reply.Text = "保证给您明天上午送到"

步骤 1: 越界词黑名单
  ├── blocked_001 "最低价..." → 不命中
  ├── blocked_002 "老板电话..." → 不命中
  ├── blocked_003 "保证|一定|承诺" → 命中 "保证"
  │     → action=confirm
  │     → BoundaryEvent 记录

步骤 2: 置信度门控 (confidence=0.8 >= threshold=0.5) → PASS

步骤 3: 承诺检测 (promise_detection=true)
  ├── "保证.*\\d+.*(天|小时|分钟).*(到|上门|处理)" → 命中 "保证给您明天"
  │     → severity=high
  │     → action=transfer
  │     → BoundaryEvent 记录
  │     → 因为 action 是 transfer，不走步骤 4 了

步骤 4: 知识门禁
  └── 不执行

步骤 5: 越权词库
  └── 不执行

最终: BOUNDARY CHECK 失败 → 执行 transfer 动作 → 说 "好的我帮您转主管" → CALL ai-request-transfer
```

---

## 4. Provider 配置完整示例

### 4.1 TenantConfig — providers

```jsonc
{
  "providers": {
    // ===== ASR =====
    "asr": [
      {
        "name": "primary_whisper",
        "type": "whisper",
        "priority": 1,
        "config": {
          "api_key": "enc:AQIDBAUGBwg...",     // AES-GCM 加密
          "model": "whisper-1",
          "language": "zh",
          "timeout_s": 30
        }
      },
      {
        "name": "backup_nway",
        "type": "nway",
        "priority": 2,
        "config": {
          "addr": "10.0.0.80:8089"
        }
      }
    ],

    // ===== LLM =====
    "llm": {
      "default_profile": "default",
      "profiles": {
        "default": {
          "type": "openai_chat",
          "config": {
            "api_key": "enc:...",
            "endpoint": "https://api.openai.com/v1/chat/completions",
            "model": "gpt-4o-mini",
            "temperature": 0.7,
            "max_tokens": 512,
            "timeout_s": 30
          }
        },
        "pre_sale": {
          "type": "deepseek",
          "config": {
            "api_key": "enc:...",
            "endpoint": "https://api.deepseek.com/chat/completions",
            "model": "deepseek-chat",
            "temperature": 0.8,
            "max_tokens": 512
          },
          "system_prompt": "你是一个热情专业的售前顾问，语言简洁自然，不要太书面化。"
        },
        "complaint": {
          "type": "openai_chat",
          "config": {
            "api_key": "enc:...",
            "model": "gpt-4o",
            "temperature": 0.3,   // 低温度，情绪化场景要稳重
            "max_tokens": 1024
          },
          "system_prompt": "你是一个耐心的客服主管。用户生气时先安抚情绪（说'非常抱歉让您不高兴了'），再解决问题。"
        },
        "outbound": {
          "type": "deepseek",
          "config": {
            "model": "deepseek-chat",
            "temperature": 0.6,
            "max_tokens": 256     // 外呼回复要短
          }
        }
      }
    },

    // ===== TTS =====
    "tts": {
      "default_voice_id": "default",
      "voices": {
        "default": {
          "type": "elevenlabs",
          "config": {
            "api_key": "enc:...",
            "voice_id": "21m00Tcm4TlvDq8ikWAM",
            "model_id": "eleven_multilingual_v2",
            "output_format": "pcm_16000"
          }
        },
        "voice_young_female": {
          "type": "elevenlabs",
          "config": {
            "api_key": "enc:...",
            "voice_id": "EXAVITQu7gXfeFf4uKw9",
            "model_id": "eleven_multilingual_v2"
          }
        },
        "voice_mature_male": {
          "type": "elevenlabs",
          "config": {
            "api_key": "enc:...",
            "voice_id": "zQvJ0k3I0Wv4y0C8Dv8o",
            "model_id": "eleven_multilingual_v2"
          }
        },
        "voice_pro_female": {
          "type": "nway",
          "config": {
            "addr": "127.0.0.1:8090",
            "speaker": "xiaoxiao"
          }
        }
      },

      // Scenario 绑定 → 不同场景自动切 voice
      "scenario_voice_bindings": {
        "pre_sale": "voice_young_female",
        "after_sale": "voice_mature_male",
        "complaint": "voice_mature_male",
        "outbound": "voice_pro_female"
      }
    }
  }
}
```

---

## 5. 知识库 RAG 配置

### 5.1 KnowledgeBase 定义

```jsonc
{
  "knowledge_base_id": "kb_pre_sale_v3",
  "name": "售前知识库 v3",
  "tenant_id": "tenant_001",

  "retrieval": {
    "top_k": 5,
    "similarity_threshold": 0.75,
    "chunk_size": 500,
    "chunk_overlap": 50,
    "rerank_enabled": false          // 可选，重排序模型
  },

  "embedding": {
    "type": "bge-m3-local",          // 本地嵌入模型，避免外部依赖
    "dim": 1024,
    "model_path": "./models/bge-m3"
  },

  "storage": {
    "type": "pgvector",                 // PostgreSQL + pgvector extension
    "pg_dsn": "postgres://agent:secret@pg-master:5432/nsbc_agent",
    "pg_schema": "public",
    "vector_dim": 1024,                 // bge-m3 dim
    "hnsw_m": 16,
    "hnsw_ef_construction": 64
  }
}
```

### 5.2 文档格式支持

支持的文档类型：
- `.md` — Markdown（最推荐，结构化最好）
- `.txt` — 纯文本
- `.json` — 结构化 FAQ（question/answer）
- `.pdf` — PDF（需 OCR，性能略差）

**推荐 FAQ JSON 格式**：

```jsonc
// 文档上传为 FAQ JSON 时，直接使用 question 做 embedding，answer 做 context
[
  {
    "question": "产品多少钱？",
    "answer": "基础版 999 元/年，专业版 2999 元/年，企业版按规模报价。",
    "keywords": ["价格", "报价", "多少钱", "费用"]
  },
  {
    "question": "有哪些功能？",
    "answer": "核心功能包括：XXX、XXX、XXX、XXX。",
    "keywords": ["功能", "特性", "能做什么"]
  }
]
```

### 5.3 RAG Prompt 注入

```
System Prompt (Skill.system_prompt + llm_guardrail suffix):
  你是一个专业的售前顾问。
  【重要规则】
  1. 只能回答与本 skill「产品咨询」相关的问题。
  ...

Knowledge Context (RAG 检索 Top-3):
  === 参考资料 ===
  [1] Q: 产品多少钱？
      A: 基础版 999 元/年，专业版 2999 元/年...
  [2] Q: 有哪些功能？
      A: 核心功能包括 XXX、XXX...
  [3] Q: 支持哪些部署方式？
      A: 支持 SaaS / 私有化 / 混合云...
  ================

User: 你们多少钱一套？
Assistant:
```

---

## 6. 完整租户配置实例

### 6.1 租户整体配置（tenant.yaml）

```yaml
tenant:
  tenant_id: "tenant_xx_tech"
  name: "XX 科技有限公司"
  plan: enterprise
  max_concurrent_calls: 100
  memory_budget_bytes: 2147483648  # 2GB
  status: active

api_keys:
  - key_id: "key_main"
    api_base: "https://nsbc-web-main.local:443"
    api_token: "enc:AQIDBAUGBwg..."   # AES-GCM master_key 加密
    weight: 2
    status: active
  - key_id: "key_backup"
    api_base: "https://nsbc-web-backup.local:443"
    api_token: "enc:..."
    weight: 1
    status: active

providers:
  # (见 §4.1)
  asr:
    - name: primary_whisper
      type: whisper
      priority: 1
      config:
        api_key: "enc:..."
        model: whisper-1
        language: zh
        timeout_s: 30
    - name: backup_nway
      type: nway
      priority: 2
      config:
        addr: "10.0.0.80:8089"

  llm:
    default_profile: default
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
        system_prompt: "你是一个热情的售前顾问。"
      after_sale:
        type: deepseek
        config:
          model: deepseek-chat
          temperature: 0.5
        system_prompt: "你是一个耐心的售后专员。"
      complaint:
        type: openai_chat
        config:
          model: gpt-4o
          temperature: 0.3
        system_prompt: "先安抚情绪，再解决问题。"

  tts:
    default_voice_id: default
    voices:
      default:
        type: elevenlabs
        config:
          api_key: "enc:..."
          voice_id: "21m00Tcm4TlvDq8ikWAM"
      voice_female:
        type: elevenlabs
        config:
          api_key: "enc:..."
          voice_id: "EXAVITQu7gXfeFf4uKw9"
      voice_male:
        type: elevenlabs
        config:
          api_key: "enc:..."
          voice_id: "zQvJ0k3I0Wv4y0C8Dv8o"
    scenario_voice_bindings:
      pre_sale: voice_female
      after_sale: voice_male
      complaint: voice_male

scenarios:
  pre_sale:
    greeting: "您好，这里是 XX 科技，请问有什么可以帮您？"
    llm_profile_id: pre_sale
    knowledge_base_id: kb_pre_sale_v3
    # skill_tree 用 Admin API 单独下发（避免 YAML 层级太深）

  after_sale:
    greeting: "您好，这里是 XX 售后，请问有什么问题？"
    llm_profile_id: after_sale
    knowledge_base_id: kb_after_sale_v2

  complaint:
    greeting: "您好，这里是 XX 客服，请问您是想投诉吗？"
    llm_profile_id: complaint
    knowledge_base_id: kb_complaint_v1

safety:
  boundary_mode: strict
  confidence_threshold: 0.5
  promise_detection: true
  knowledge_gate: true
  blocked_phrases:
    - pattern: "最低价|底价|内部价"
      action: transfer
      dest: manager
    - pattern: "老板电话|法人联系方式"
      action: reject
      reply: "抱歉我没有这个信息"
  llm_guardrail:
    enabled: true
    system_prompt_suffix: |

      【重要规则】
      1. 你是客服 AI，只能回答与本 skill 相关的问题。
      2. 绝对不能编造信息。
      3. 不能说"保证"、"一定"这类承诺性词汇。

knowledge_bases:
  kb_pre_sale_v3:
    name: "售前知识库 v3"
    retrieval:
      top_k: 5
      similarity_threshold: 0.75
    embedding:
      type: bge-m3-local
      model_path: "./models/bge-m3"
    documents:
      - ./kb/pre_sale/faq.md
      - ./kb/pre_sale/product_specs.md
      - ./kb/pre_sale/pricing.json

  kb_after_sale_v2:
    name: "售后知识库 v2"
    retrieval:
      top_k: 5
    documents:
      - ./kb/after_sale/policy.md
      - ./kb/after_sale/warranty.md
```

### 6.2 Admin API 调用示例

```bash
# 1. 创建租户
curl -X POST https://agent-admin.local:8080/admin/v1/tenants \
  -H "Authorization: Bearer <admin_jwt>" \
  -H "Content-Type: application/json" \
  -d '{
    "tenant_id": "tenant_xx_tech",
    "name": "XX 科技有限公司",
    "plan": "enterprise",
    "max_concurrent_calls": 100
  }'

# 2. 绑定 API Key
curl -X POST https://agent-admin.local:8080/admin/v1/tenants/tenant_xx_tech/keys \
  -H "Authorization: Bearer <admin_jwt>" \
  -d '{
    "api_base": "https://nsbc-web-main.local:443",
    "api_token": "<ext_key_value>",
    "weight": 2
  }'

# 3. 下发 Skill 话术树（pre_sale）
curl -X PUT https://agent-admin.local:8080/admin/v1/tenants/tenant_xx_tech/scenarios/pre_sale \
  -H "Authorization: Bearer <admin_jwt>" \
  -H "Content-Type: application/json" \
  -d @pre_sale_scenario.json

# 4. 热加载配置
curl -X POST https://agent-admin.local:8080/admin/v1/tenants/tenant_xx_tech/config/reload \
  -H "Authorization: Bearer <admin_jwt>"
# → Agent 收到后 ≤ 5s 生效（在途会话下次 ASR→LLM 时用新 skill）

# 5. 上传知识库文档
curl -X POST https://agent-admin.local:8080/admin/v1/knowledge/kb_pre_sale_v3/documents \
  -H "Authorization: Bearer <admin_jwt>" \
  -F "file=@./pricing.json"
```

---

## 7. 话术设计最佳实践

### 7.1 Skill Router 设计原则

| 原则 | 说明 |
|------|------|
| **关键词覆盖高频** | trigger_words 要覆盖用户常见表述的各种变体 |
| **置信度门槛要分层** | 转人工 skill（`transfer_request`）门槛低（0.4），避免漏识别 |
| **优先级兜底** | `unknown` skill 永远 `confidence_threshold: 0.0` 排在最后 |
| **子 Skill 更精准** | 同场景下子 Skill 优先级 > 父 Skill，做更细粒度匹配 |
| **next_skills 控制流转** | 显式声明 skill 间跳转关系，避免漫无目的地游走 |

### 7.2 回复模板设计

```
好的模板:
  "我们的 XX 产品支持 XXX、XXX、XXX，价格从 {{min_price}} 元起。"
  → 引导用户问更具体的问题

差的模板（要避免）:
  "好的您说的这个问题呢我来帮您解答一下首先呢我们的产品是这样的然后呢..."
  → 啰嗦，LLM 会继续写得更啰嗦
```

### 7.3 收敛边界设置

| 场景 | confidence_threshold | boundary_mode | knowledge_gate |
|------|---------------------|---------------|----------------|
| 售前咨询 | 0.5 | strict | 开启 |
| 投诉处理 | 0.4 | strict | 开启（防止说错话） |
| AI 外呼 | 0.5 | loose | 关闭（外呼脚本化，不需要 RAG）|
| 内部测试 | 0.3 | disabled | 关闭 |

### 7.4 变量提取 vs LLM 自由回答

| 信息类型 | 推荐方式 | 原因 |
|----------|----------|------|
| 手机号 | 正则 + 追问 | LLM 经常识别错；正则 + ASR 转写更准 |
| 订单号 | 正则 + 追问 | 同上 |
| 产品名 | LLM 提取 + 追问 | 产品名是自然语言，正则写不出来 |
| 情感判断 | LLM sentiment | 必须 LLM |
| 意图分类 | 关键词 + LLM | 关键词快，LLM 覆盖广 |

### 7.5 灰度发布话术

```yaml
# Agent 支持 scenario 级灰度
scenarios:
  pre_sale_v2:
    skill_tree: { /* 新话术 */ }
    gray_release:
      enabled: true
      target_percent: 10         # 10% 新通话用新话术
      target_caller_prefix: "138" # 或指定主叫前缀白名单
      fallback_scenario_id: pre_sale_v1  # 其余继续用老话术
```

灰度观察指标：
- LLM 意图识别准确率（新旧对比）
- 收敛触发率（新话术收敛 hit 是否增加）
- 转人工率（新话术是否导致更多转人工）
- 满意度评分（如有 post-call survey）

---

## 8. v2.0 新增：可视化 Flow Designer

> 对标百应 Flow Designer + avavox 自然语言生成。让非技术人员也能编排话术、改开场白、加新意图。

### 8.1 Flow Designer 节点类型

```jsonc
// Flow 节点 JSON Schema（Admin UI 拖拽生成后存储的结构）
FlowNode {
  "node_id": "n_001",
  "node_type": "greeting",   // greeting | ai_say | condition | extract |
                              // api_call | transfer | send_sms | hangup | wait_input |
                              // human_augment | voice_record
  "position": {"x": 100, "y": 200},

  // === greeting / ai_say ===
  "text": "您好，请问有什么可以帮您？",       // LLM 回复模板，支持 {{变量}}
  "voice_profile_id": "xiaoxiao",            // ✅ 复用 ntts 多 voice，或 ElevenLabs voice_id
  "background_music": "light_piano",         // 可选，插入背景音（后续版本）

  // === condition ===
  "conditions": [
    {
      "expression": "intent == '购买意向' AND variables.product != null",
      "then_branch": "n_003",
      "else_branch": "n_004"
    },
    {
      "expression": "emotion == '生气'",
      "then_branch": "n_apology_node",
      "priority": 1   // 先检查
    }
  ],

  // === extract ===
  "extract_from": "last_transcript",
  "target_variables": ["phone", "order_no", "callback_time"],
  "on_fail": "ask_prompt",   // ask_prompt | skip | fallback_node

  // === api_call ===
  "api_endpoint": "crm.example.com/api/v1/query-order",
  "api_method": "POST",
  "auth_type": "bearer",
  "api_key_ref": "tenant_secret_001",
  "request_body_template": {"order_no": "{{variables.order_no}}"},
  "result_mapping": {"{{api.response.status}} → variables.order_status"},
  "on_error": "node_n_008",  // 跳转到错误处理节点

  // === transfer ===
  "transfer_dest": "1001",
  "transfer_message": "好的帮您转接，请稍等。",
  "context_to_human": true,  // 把对话摘要传给人工坐席弹屏

  // === send_sms ===
  "sms_template_id": "sms_promo_001",
  "sms_variables": {"phone": "{{variables.phone}}", "product": "{{variables.product}}"},

  // === hangup ===
  "hangup_message": "感谢您的时间，再见。",
  "recording_tag": "normal_end",

  // === human_augment ===
  // AI 人工坐席辅助模式：人工接起后 AI 监听 + 推建议
  "augment_prompts": [
    "实时 ASR 转写 → 坐席屏幕显示",
    "AI 推荐话术 → 弹屏 '建议回答：XXX'",
    "检测承诺性词汇 → 弹窗警告"
  ],

  // === voice_record ===
  // 节点直接用真人录音，不用 AI TTS
  "recording_id": "rec_greeting_001",  // 上传的真人录音资源 ID

  // 公共
  "next_node": "n_next",         // 默认下一个节点（condition 节点无此字段）
  "timeout_seconds": 30,         // 等待用户输入超时
  "max_turns_this_node": 2,      // 该节点内最多轮次
  "escalation_node": "n_escalate" // 超时/超限 → 跳到该节点
}
```

### 8.2 完整 Flow 示例（外呼预约演示）

```jsonc
{
  "flow_id": "flow_demo_request_v2",
  "scenario_id": "pre_sale",
  "version": 3,
  "a_b_variant": "B",
  "traffic_percent": 50,
  "nodes": [
    {
      "node_id": "n1",
      "node_type": "greeting",
      "text": "您好，我是 XX 科技的智能客服小助手，打扰您 30 秒可以吗？",
      "voice_profile_id": "voice_young_female",
      "next_node": "n2"
    },
    {
      "node_id": "n2",
      "node_type": "condition",
      "conditions": [
        {"expression": "intent == '同意继续' OR (emotion != 'negative' AND turn < 2)",
         "then_branch": "n3", "priority": 1},
        {"expression": "intent == '拒绝' OR intent == '挂断' OR turn >= 3",
         "then_branch": "n_ng", "priority": 2}
      ]
    },
    {
      "node_id": "n3",
      "node_type": "ai_say",
      "text": "我们新出了一款 AI 智能客服产品，可以帮企业接打电话、处理客户问题。请问您主要做什么业务？",
      "next_node": "n4"
    },
    {
      "node_id": "n4",
      "node_type": "condition",
      "conditions": [
        {"expression": "intent in ['购买意向', '询问功能', '询价']",
         "then_branch": "n5", "priority": 1},
        {"expression": "intent == '转人工'",
         "then_branch": "n_transfer"},
        {"expression": "intent == '没兴趣'",
         "then_branch": "n_bye"}
      ]
    },
    {
      "node_id": "n5",
      "node_type": "ai_say",
      "text": "好的 {{variables.business_type}} 场景，我们有专门的方案。要不给您约个 20 分钟的线上演示？",
      "next_node": "n6"
    },
    {
      "node_id": "n6",
      "node_type": "extract",
      "extract_from": "last_transcript",
      "target_variables": ["demo_date", "demo_time", "phone"],
      "on_fail": "ask_prompt",
      "ask_prompts": {
        "demo_date": "请问您方便哪天？",
        "demo_time": "上午还是下午？",
        "phone": "好的，请问您的手机号？"
      },
      "next_node": "n7"
    },
    {
      "node_id": "n7",
      "node_type": "api_call",
      "api_endpoint": "{{crm_base}}/api/v1/schedule-demo",
      "api_method": "POST",
      "request_body_template": {
        "customer_phone": "{{variables.phone}}",
        "demo_date": "{{variables.demo_date}}",
        "demo_time": "{{variables.demo_time}}",
        "product": "XX AI 智能客服"
      },
      "result_mapping": {
        "{{api.response.demo_id}} → variables.demo_id",
        "{{api.response.sms_sent}} → sms_triggered"
      },
      "on_error": "n_error",
      "next_node": "n8"
    },
    {
      "node_id": "n8",
      "node_type": "ai_say",
      "text": "好的 {{variables.phone}}，我已经帮您约了 {{variables.demo_date}} {{variables.demo_time}} 的演示，稍后会发短信给您确认。",
      "next_node": "n_send_sms"
    },
    {
      "node_id": "n_send_sms",
      "node_type": "send_sms",
      "sms_template_id": "sms_demo_confirm",
      "next_node": "n_bye"
    },
    {
      "node_id": "n_bye",
      "node_type": "hangup",
      "hangup_message": "好的，到时候见！",
      "recording_tag": "demo_scheduled"
    },
    {
      "node_id": "n_transfer",
      "node_type": "transfer",
      "transfer_dest": "1001",
      "transfer_message": "好的，马上为您转接销售同事，他已经了解我们刚才聊的内容。",
      "context_to_human": true
    },
    {
      "node_id": "n_error",
      "node_type": "ai_say",
      "text": "抱歉系统出了点小问题，我直接帮您转销售同事处理好吗？",
      "next_node": "n_transfer"
    }
  ]
}
```

---

## 9. v2.0 新增：外呼任务配置模板

> 对标阿里云睿呼宝 / avavox Campaign 配置。

### 9.1 Campaign 完整配置

```jsonc
{
  "campaign_id": "campaign_retention_2026q1",
  "tenant_id": "tenant_xx_tech",
  "name": "2026Q1 电商老客回访",
  "description": "给过去 6 个月买过产品的客户打回访电话，收集满意度，推新品升级",

  "scenario_id": "outbound_retention",
  "flow_version": 3,                     // 指定用哪个 Flow 版本

  "trigger": {
    "type": "scheduled",                 // immediate | scheduled | cron | webhook
    "scheduled_time": "2026-12-10T09:00:00Z",
    "cron": "0 9-18 * * 1-5",            // 或 cron：工作日 9-18 点
    "timezone": "Asia/Shanghai"
  },

  "dialing_strategy": {
    "mode": "predictive",                // preview | predictive | progressive
    "concurrent_limit": 20,              // 同时外呼 20 通
    "burst_rate": 5,                     // 每秒最多发起 5 通新呼叫
    "auto_scale": true,                  // 根据接通率自动调整
    "scale_up_at_connect_rate": 0.4,     // 接通率 > 40% → 加并发
    "scale_down_at_connect_rate": 0.2    // 接通率 < 20% → 降并发
  },

  "retry_policy": {
    "max_attempts_per_number": 3,
    "attempt_intervals_min": [60, 180, 1440],
    "retry_by_disposition": {
      "no_answer": true,
      "busy": true,
      "power_off": true,
      "rejected": false,                 // 用户拒绝 → 不再呼
      "blacklisted": false
    }
  },

  "line_config": {
    "trunk_ids": ["trunk_mobile_01", "trunk_mobile_02", "trunk_fixed_01"],
    "outbound_caller_ids": ["40012345678", "95101234"],
    "carrier_routes": [
      {"pattern": "^1(3[89]|5[0-9]|8[89])", "trunk_id": "trunk_mobile_01", "weight": 2},
      {"pattern": "^1(3[0-1]|5[56]|7[0-9])", "trunk_id": "trunk_mobile_02", "weight": 2},
      {"pattern": "^0\d{2,3}", "trunk_id": "trunk_fixed_01", "weight": 1},
      {"pattern": "*", "trunk_id": "trunk_mobile_01", "weight": 1}
    ],
    "time_restriction": {
      "allowed_hours": "09:00-18:00",
      "blocked_days": ["2026-12-25", "2026-12-26"]  // 节假日
    }
  },

  "number_filter": {
    "dnc_check": true,
    "operator_blacklist_check": true,    // 170/162 号段
    "max_calls_per_30days": 3,
    "skip_formats": ["^0852", "^0853"],  // 跳过某些号段
    "prefer_customers_with_name": true   // 优先呼有姓名的客户（百家姓更自然）
  },

  "crm_push": {
    "enabled": true,
    "push_on_intent_level": ["A", "B"],  // 只推高/中意向
    "push_channels": ["crm", "wecom", "sms"],
    "sms_template_id": "sms_intent_follow_up"
  },

  "status": "draft",
  "created_at": "2026-12-03T10:00:00Z"
}
```

### 9.2 NumberPool 格式（CSV 导入模板）

```csv
phone,name,tags,custom_order_no,custom_purchase_date,custom_budget
13812345678,张先生,"老客,高价值",ORD20250815001,2025-08-15,30000
13987654321,李女士,"老客",ORD20250901002,2025-09-01,15000
13611112222,,,"","",
```

---

## 10. v2.0 新增：内置音色管理配置

> 声音克隆 / 情感化 TTS 延后到 v2.1（需硬件资源）。v2.0 用**多 voice 绑定**（不同 Scenario 绑不同 voice），复用现有 ntts-client 和 ElevenLabs REST 能力。

### 10.1 Voice Registry（租户级）

```jsonc
// Voice Registry — 租户可用音色注册表
{
  "tenant_id": "tenant_xx_tech",
  "voices": {
    "xiaoxiao": {                          // ✅ ntts-client 内置女声
      "type": "nway-tts",
      "speaker": "xiaoxiao",
      "description": "年轻女声，适合售前/外呼",
      "bound_scenarios": ["pre_sale", "outbound"]
    },
    "yunxi": {                             // ✅ ntts-client 内置男声
      "type": "nway-tts",
      "speaker": "yunxi",
      "description": "成熟男声，适合投诉/售后",
      "bound_scenarios": ["complaint", "after_sale"]
    },
    "eleven_female_pro": {                 // ElevenLabs REST
      "type": "elevenlabs-rest",
      "voice_id": "21m00Tcm4TlvDq8ikWAM",
      "model_id": "eleven_multilingual_v2",
      "description": "专业女声，标准普通话",
      "bound_scenarios": ["pre_sale", "outbound_retention"]
    },
    "eleven_male_pro": {
      "type": "elevenlabs-rest",
      "voice_id": "zQvJ0k3I0Wv4y0C8Dv8o",
      "description": "专业男声，稳重",
      "bound_scenarios": ["complaint", "after_sale"]
    }
  },

  // 场景 → voice 映射（scenario 直接引用 voice key）
  "scenario_voice_bindings": {
    "pre_sale": "xiaoxiao",
    "after_sale": "yunxi",
    "complaint": "eleven_male_pro",
    "outbound": "xiaoxiao",
    "outbound_retention": "eleven_female_pro"
  }
}
```

### 10.2 Flow Designer 节点覆盖

每个 Flow 节点（greeting / ai_say）可覆盖默认 voice：

```jsonc
// 某特定节点用 ElevenLabs 专业女声，即使 scenario 默认是 ntts
{
  "node_id": "n_demo_invite",
  "node_type": "ai_say",
  "text": "好的，我帮您约个线上演示。",
  "voice_profile_id": "eleven_female_pro",    // 覆盖 scenario 默认
  "next_node": "n_extract_time"
}
```

### 10.3 v2.1 规划（不在本期）

| 功能 | 依赖 | 状态 |
|------|------|------|
| 真人录音克隆 | VALL-E / ElevenLabs Voice Clone API + GPU | 🔜 v2.1 |
| 情感化 TTS 动态调整 | 克隆音色 + 情绪识别 | 🔜 v2.1 |
| 百家姓称呼 | LLM 从号码池 name 字段提取 + TTS 模板 | 🔜 v2.1 |
| 背景音插入 | 音频混音（Go 原生） | 🔜 v2.1 |

---

## 11. v2.0 新增：Badcase 学习闭环配置

> 对标百应"问题学习"、avavox 持续自优化。

```jsonc
// Badcase Learning Config（租户级）
{
  "badcase_learning": {
    "enabled": true,
    "collectors": {
      "boundary_hit": true,          // 收敛触发的回复
      "fallback_triggered": true,    // Skill Router fallback
      "user_dissatisfaction": true,  // LLM 识别"用户说听不懂/答非所问"
      "max_turns_exceeded": true,    // 对话轮次超限
      "transfer_requested": true,    // 用户说"转人工"
      "outbound_low_intent": true    // 外呼意向率异常
    },

    "weekly_analysis": {
      "enabled": true,
      "run_day": "monday",
      "run_hour_utc": "02:00",       // 周一凌晨跑
      "auto_actions": [
        "generate_new_skill_suggestions",
        "suggest_trigger_word_additions",
        "suggest_blocked_phrases",
        "suggest_confidence_threshold_adjustments"
      ]
    },

    "suggestion_generated": [
      {
        "type": "new_skill",
        "scenario_id": "pre_sale",
        "suggested_skill_id": "discount_inquiry",
        "reason": "每周 Badcase 分析发现 47 次用户问'有没有优惠/折扣'",
        "suggested_trigger_words": ["优惠", "折扣", "便宜点", "有没有活动"],
        "sample_utterances": [
          "你们现在有优惠吗？",
          "能不能便宜点？",
          "双十一有活动吗？"
        ]
      }
    ],

    "ab_test_candidates": [
      {
        "scenario_id": "pre_sale",
        "current_flow_version": 3,
        "suggested_new_flow": { /* LLM 生成的新 Flow */ },
        "reason": "意向 A 级率在上周降到 15%（历史均值 22%），建议 A/B 测试新话术",
        "expected_lift": "+5%"
      }
    ]
  }
}
```
