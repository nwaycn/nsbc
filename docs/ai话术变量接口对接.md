# AI 话术变量接口对接说明

> 适用系统：NSBC AI Agent 运营控制台（`ai_agent_admin`）+ 话术流程引擎
>
> 适用对象：需要给 AI 话术提供变量值的第三方业务系统
>
> 代码依据：`internal/varfetch/varfetch.go`、`internal/admin/varfetch_api.go`、`cmd/agent/inbound.go`、`internal/session/session.go`

***

## 1. 这套接口解决什么问题

AI 话术里的变量（`{{customer_name}}`、`{{due_amount}}`）有两类来源：

| 来源                     | 何时确定        | 配置位置                                                 | 是否需要对端接口    |
| ---------------------- | ----------- | ---------------------------------------------------- | ----------- |
| 静态变量 / 内置上下文 / 号码池客户信息 | 电话接通那一刻     | 话术模板 `globals_json.static_vars`、号码池 `number_records` | 不需要         |
| 业务实时值（账单、额度、课程、工单状态）   | 走到某个话术节点那一刻 | 节点 `meta_json.fetch[]` → `biz_api_endpoints`         | **需要**（本文档） |

业务实时值不做"通话前预加载"，原因是：对端必须拿到 `call_id / 主叫 / 被叫 / 当前节点 / 查询标记` 才允许返回数据。因此每次执行到「带取数声明的节点」时，AI Agent 会在**播报之前**同步调用一次对端接口，拿到值 → 合并进变量表 → 渲染话术 → 播报。

时序：

```
客户说话 → 话术节点跳转 → 【取数：HTTP GET 到对端】→ 渲染 {{var}} → TTS 播报 → 节点动作
                              ↑ 必须在这段内返回；超时后按 on_fail 处理（见 §4.3）
```

超时**不等于"这句话播不出来"**，而是按节点/接口上配的 `on_fail` 处理：可能缺变量继续播（`use_default`）、整句换成兜底句（`fallback_text`）、或播完本节点再挂机/转接（`hangup`/`transfer`）。但无论哪种，都会给客户造成可感知的停顿，所以对端仍应尽量快返回。

**接口必须同步返回**：TTS 要先有文本才能合成，异步回调的结果进不了本轮对话。

***

## 2. 在哪里配置

| 配置项      | 位置                                                       | 说明                               |
| -------- | -------------------------------------------------------- | -------------------------------- |
| 接口定义     | 控制台「业务接口」页（`/var/endpoints`）→ 表 `biz_api_endpoints`      | URL / 方法 / 签名 / 超时 / 失败动作 / 字段映射 |
| 接口密钥     | 同上（`sign_secret`，只写不读，AES-256-GCM 加密存 `sign_secret_enc`） | 用于 HMAC 签名；列表只回 `has_secret`     |
| 节点取数声明   | 话术编辑 → 节点 → `meta_json.fetch[]`                          | 该节点要取哪些量、用哪个接口、等多久、失败了怎么办        |
| 静态变量     | 话术模板 `globals_json.static_vars`                          | `{"org_name":"新梦想课程中心"}`         |
| LLM 场景取数 | 场景 `scenarios.safety_config.var_fetch`                   | 未绑话术流程（纯 LLM）时使用                 |

`biz_api_endpoints` 关键字段（完整 DDL 见 `internal/pg/schema.go`）：

```
endpoint_id, tenant_id, name, biz_line,
fetch_key        -- 业务标记，租户内唯一；仅用于展示/测试默认值（见 §3.5 注意）
method, url, headers_json,
envelope         -- TRUE = 发标准信封（本文 §3）；FALSE = 发 body_template
body_template    -- envelope=FALSE 时使用，可写 {{call_id}} {{customer_name}} 等
sign_mode        -- hmac_sha256 | none
adapter          -- direct | middleware
timeout_ms       -- 200~5000，默认 1200
retry            -- 0~2，重试间隔 200ms
on_fail          -- use_default | fallback_text | hangup | transfer（默认 fallback_text）
var_map_json     -- 响应字段 → 话术变量名（见 §4.2）
enabled          -- 停用后该接口不再被调用（取数按失败处理）
```

> 注意：`fallback_text` **只在节点 `fetch[]` 上配**（见下表），接口表 `biz_api_endpoints` 没有独立的接口级兜底句字段。接口级失败动作只决定"用哪种策略"（on_fail），具体兜底文案由节点提供。

节点取数声明示例（`flow_nodes.meta_json`）：

```json
{
  "fetch": [
    {
      "key": "customer_name",
      "endpoint_id": 3,
      "wait_ms": 800,
      "on_fail": "use_default",
      "fallback_text": "",
      "deps": ["customer_phone"]
    }
  ]
}
```

| 字段              | 必填 | 含义                                              |
| --------------- | -- | ----------------------------------------------- |
| `key`           | 是  | 本条取数在本节点内的标识，**同时就是信封里的 `fetch_key`**。**同一节点内必须唯一**（缓存键 = call_id+node_key+fetch_key，重复 key 会互相覆盖） |
| `endpoint_id`   | 是  | 调哪个接口（`biz_api_endpoints.endpoint_id`）          |
| `wait_ms`       | 否  | 覆盖接口的 `timeout_ms`；0/缺省=用接口配置                   |
| `on_fail`       | 否  | 覆盖接口的 `on_fail`（优先级最高）                          |
| `fallback_text` | 否  | 失败时整句替换成这句（`on_fail=fallback_text` 时用）。**为空时不替换话术**，继续用渲染后的文本播报（缺失变量保留原文） |
| `deps`          | 否  | 本取数依赖的变量名，仅作声明/排查线索；实际执行顺序 = `fetch[]` 数组顺序（串行） |

***

## 3. 标准信封（envelope = TRUE）

`envelope=TRUE` 时，每次取数向 `url` 发一个请求。**方法由控制台配置，默认 GET**：

| 方法 | 信封怎么传 | 适用 |
| --- | --- | --- |
| **GET**（默认） | 所有字段转成 **query string**（`?tenant_id=..&call_id=..&vars=<url-encoded JSON>`），**不带请求体** | 纯取数语义，推荐；URL 通常 1~2KB，远低于 8KB 上限 |
| POST | 信封作为 **JSON 请求体** | 对端网关只接受 POST，或 `vars` 很大导致 URL 超长时 |

> 早期实现把 GET 也写成"带 JSON body 的 GET"——那是非法 HTTP，会被网关丢弃。当前版本 GET 已改为规范的 query string。

### 3.1 完整示例

```json
{
  "tenant_id": "acme",
  "call_id": "90b8421d882fb00e694d70924290f533",
  "caller": "13800138000",
  "callee": "9999",
  "node_key": "node_0",
  "fetch_key": "customer_name",
  "round": 1,
  "vars": {
    "customer_phone": "13800138000",
    "caller_id": "13800138000",
    "now_date": "2026-12-31",
    "now_time": "16:20",
    "scenario_id": "edu_invite",
    "org_name": "新梦想课程中心"
  },
  "ts": 1767163200
}
```

字段出现顺序固定为：`tenant_id, call_id, caller, callee, (direction), (scenario_id), (template_id), node_key, (node_name), fetch_key, round, (vars), ts`。

若方法为 **GET（默认）**，上面这封信封会以 query string 形式发送，**不带请求体**：

```http
GET /fetch?call_id=90b8421d882fb00e694d70924290f533&caller=13800138000&callee=9999&fetch_key=customer_name&node_key=node_0&round=1&tenant_id=acme&ts=1767163200&vars=%7B%22caller_id%22%3A%2213800138000%22%2C%22customer_phone%22%3A%2213800138000%22%7D HTTP/1.1
```

- 参数名与 §3.2 字段一一对应，**按字母序排列**（由 `url.Values.Encode` 保证）。
- `vars` 是**整体 JSON 字符串**作为一个参数值，对端需 `json.loads` 还原成对象。
- 所有参数值都是**字符串**，数字（`round`/`ts`）需对端自行转换。
- `null` / 空字段不出现（与 `omitempty` 一致）。

> ⚠️ 顺序只是当前实现（Go struct 字段声明序）的**现象**，不是兼容性承诺。**对端不得依赖字段顺序解析**——应按 JSON key 取值。签名也只依赖原始 body 字节（POST）或原始 query string（GET，见 §3.4），与键序无关。本端未来新增字段时，对端按 §7.4 忽略未知字段即可。

### 3.2 字段逐条含义

| 字段            | 类型     | 必出现 | 含义 / 对端怎么用                                                                                           |
| ------------- | ------ | --- | ---------------------------------------------------------------------------------------------------- |
| `tenant_id`   | string | 是   | 租户标识。**决定数据边界**：对端必须按租户隔离查询，不能跨租户返回数据                                                                |
| `call_id`     | string | 是   | 本通电话全局唯一 ID。用于：① 幂等/去重（同一 `call_id+fetch_key` 在同一节点只会真正查一次，除非缓存 TTL 过期）② 对端日志关联 ③ 返回体里不用回传，但建议落库便于对账 |
| `caller`      | string | 是   | 主叫号码。呼入=客户号码；外呼=外呼显示的主叫号码                                                                            |
| `callee`      | string | 是   | 被叫号码。呼入=被叫的路由号（如 9999）；外呼=客户号码                                                                       |
| `direction`   | string | 否   | `inbound` / `outbound`；空串时不发送该字段（`omitempty`）                                                        |
| `scenario_id` | string | 否   | 场景 ID（话术模板绑定的业务场景），用于对端区分业务线                                                                         |
| `template_id` | number | 否   | 话术模板 ID，>0 时才出现                                                                                      |
| `node_key`    | string | 是   | 当前播报节点 key（如 `node_0`、`node_price`）。对端可据此判断"现在是问到哪一步"，返回不同粒度                                         |
| `node_name`   | string | 否   | 节点中文名，仅辅助排查                                                                                          |
| `fetch_key`   | string | 是   | **节点 `fetch[].key`**，表示"这次要查什么"。对端按它分支返回不同变量集合                                                       |
| `round`       | number | 是   | 本通电话第几次取数（从 1 开始，同一通话内单调递增）。可用于对端区分首查/追问                                                             |
| `vars`        | object | 否   | **当前已知道的可外发变量快照**（静态变量 + 内置 + 号码池 + 之前节点取到的值；`_` 前缀私有变量已过滤，见 §6.1）。对端可据此做二次判断（例如已知道年级就不用再问）；返回体中的同名键会覆盖这里的值。全部为空时不发送该字段    |
| `ts`          | number | 是   | Unix 秒级时间戳。对端可用于防重放（建议与 `X-Nsbc-Timestamp` 一起校验，容忍 ±5 分钟）                                            |

### 3.2.1 字段来源：哪些自动、哪些要配置

对端最常问"这几个字段谁给的"。结论：**除 `fetch_key` 外，全部自动**。

| 字段 | 来源 | 谁控制 |
| --- | --- | --- |
| `tenant_id` | 会话租户 | 自动（按呼入路由确定） |
| `call_id` | 通话唯一 ID | 自动（NSBC 分配） |
| `caller` / `callee` | SIP 信令主被叫 | 自动 |
| `direction` | 呼入 / 呼出 | 自动 |
| `scenario_id` / `template_id` | 绑定的场景 / 模板 | 自动 |
| `node_key` | **当前流程节点 key** | **自动**（流程引擎播到哪个节点就带哪个；纯 LLM 场景写死 `llm_turn`） |
| `node_name` | 节点中文名 | 自动 |
| **`fetch_key`** | **节点 `fetch[].key`** | **你配的**（在话术节点 `meta_json.fetch[]` 里声明） |
| `round` | **本通取数计数器** | **自动**（每次取数前 `VarsRound++`，同一通内从 1 递增，跨通话重置） |
| `vars` | 当前变量快照 | 自动（静态 + 内置 + 号码池 + 之前节点取到的值；`_` 前缀私有变量已过滤，见 §6.1） |
| `ts` | 当前时间戳 | 自动 |

代码位置：`internal/session/session.go` 的 VarFetch 调用处——`NodeKey: step.Node`、`Round: s.Sess.VarsRound`（取数前 `s.Sess.VarsRound++`）。

**`round` 递增规则**（避免对端误判）：

- `round` 取自 `s.Sess.VarsRound`，在每次「走到带取数声明的节点、准备取数」时**无条件 +1**（`prepareVars` 里先 `VarsRound++`，再调取数）。
- **一个节点一次 +1**，与该节点挂了几条 `fetch[]` 无关——多条共享同一个 `round` 值。
- **缓存命中**（同节点重播未过 `ttl_sec`）不发 HTTP，但 `round` **已经 +1 了**，因此对端看到的 `round` 序列可能**跳号**（如 1、3、5），属正常现象。
- **熔断期**同理：`round` +1 但不发请求。
- **重试**（`retry` 0~2 次）在单次调用内部循环，**不影响 `round`**。
- 结论：对端**不要把 `round` 当连续序号**，只能用「数值大小」判断先后。

### 3.3 请求头

| 头                                | 何时带                     | 含义                                          |
| -------------------------------- | ----------------------- | ------------------------------------------- |
| `Content-Type: application/json` | 仅 POST（GET 无请求体，不带）      | —                                           |
| `X-Nsbc-Call-Id`                 | 总是                      | 同 `call_id`，方便网关/日志按通话过滤                    |
| 自定义头（`headers_json`）             | 配了才带                    | 例如 `{"X-Api-Key":"xxx","X-Biz-Line":"edu"}` |
| `X-Nsbc-Timestamp`               | `sign_mode=hmac_sha256` | Unix 秒                                      |
| `X-Nsbc-Nonce`                   | `sign_mode=hmac_sha256` | `<纳秒时间戳>-<call_id>`，每次请求唯一                  |
| `X-Nsbc-Signature`               | `sign_mode=hmac_sha256` | 见 §3.4                                      |

> `sign_mode=none` 时只依赖 `headers_json` 里的静态凭据（如 `X-Api-Key`），仅建议内网可信链路使用。

### 3.4 HMAC-SHA256 签名

```
payload   = 待签名内容：
            POST → 原始请求体字节（§3.1 那段 JSON，不要重新序列化）
            GET  → 已排序编码的 query string（URL 中 "?" 之后那一段，原样取用）
sign_data = X-Nsbc-Timestamp + "\n" + X-Nsbc-Nonce + "\n" + payload
signature = hex( HMAC_SHA256( sign_secret, sign_data ) )
```

对端验签要点：

1. POST：用**原始 body 字节**计算，不要先 `json.loads` 再 `json.dumps`（键序/空格会变）。
2. GET：直接取**原始 query string**（Go `r.URL.RawQuery` / Python `request.META['QUERY_STRING']` / Java `request.getQueryString()`）计算，不要重新拼装（排序/编码差异会导致签名不一致）。
3. 校验 `X-Nsbc-Timestamp` 与本地时间偏差 ≤ 5 分钟，并缓存 `X-Nsbc-Nonce` 防重放。
4. `sign_secret` 只在控制台录入，任何查询接口都不回显明文。

Python 验签示例：

```python
import hmac, hashlib

def verify(secret: bytes, ts: str, nonce: str, payload: bytes, sign: str) -> bool:
    # POST: payload = 原始 body 字节
    # GET : payload = URL 里 "?" 之后的原始 query string（未解码）
    data = ts.encode() + b"\n" + nonce.encode() + b"\n" + payload
    expect = hmac.new(secret, data, hashlib.sha256).hexdigest()
    return hmac.compare_digest(expect, sign)
```

### 3.5 ⚠️ `fetch_key` 的取值来源（最容易踩的坑）

信封里的 `fetch_key` = **节点 `fetch[].key`**，不是 `biz_api_endpoints.fetch_key`。

`biz_api_endpoints.fetch_key` 只用于：

- 租户内唯一约束（`uq_biz_api_endpoints_key`）；
- 控制台展示；
- 测试调用时 `fetch_key` 留空则用它兜底。

对端接到的值请以实际收到的 `fetch_key` 为准；如果希望两者一致，配置时把节点 `fetch[].key` 写成和接口 `fetch_key` 相同即可。一个接口可以被多个节点的不同 `key` 复用，对端靠 `fetch_key` 分支。

### 3.6 超时与重试

- 超时优先级：`fetch[].wait_ms` > `endpoint.timeout_ms` > 默认 1200ms；配置范围 200\~5000ms。
- 重试：`retry` 0\~2 次，间隔 200ms。**重试会消耗客户等待时间**，实时性要求高的接口建议 `retry=0`。
- 对端建议在 300ms 内返回；超过 1s 客户会明显感到"停顿"。
- 同一通话连续失败 2 次会触发**熔断**：后续节点不再发请求，直接按失败动作处理（避免每个节点都白等超时）。
  - **熔断粒度 = 整通电话全局**（按 `call_id` 计数，不分 endpoint、不分 fetch_key）。
  - 一次取数成功后，失败计数**清零**（`resetFail`）。
  - 重试（`retry` 0~2 次）全部失败才算 **1 次**失败（不是每次重试都计一次）。
  - 通话结束（`Release`）时清空计数与缓存。

***

## 4. 响应契约

### 4.1 响应体

```json
{
  "code": 0,
  "message": "ok",
  "vars": {
    "customer_name": "李浩",
    "student_grade": "二年级",
    "due_amount": "1280.00"
  },
  "ttl_sec": 300,
  "speak": "",
  "fallback_text": "",
  "action_hint": ""
}
```

| 字段              | 必填 | 含义                                    |
| --------------- | -- | ------------------------------------- |
| `code`          | 是  | `0` = 成功；非 0 一律按失败处理（`message` 只用于日志）。**必须是数字 0**，字符串 `"0"` 不识别 |
| `message`       | 否  | 失败原因，写日志                              |
| `vars`          | 视情况 | 变量键值对象。**`speak` 为空时不能为空对象**（空对象视为失败，避免静默播报空值）；**`speak` 非空时允许为空**——合规声明等固定话术不依赖任何变量，无需再塞占位键 |
| `ttl_sec`       | 否  | 本结果在本通话内的缓存秒数，默认 300。**≤0 时按默认 300 处理**。同一节点重播不会重复查询     |
| `speak`         | 否  | 非空时**整句照读**，优先级高于模板渲染（用于合规声明等固定话术）    |
| `fallback_text` | 否  | 失败兜底句。**仅在 HTTP 200 且 code=0 时才会被读取**；HTTP 非 200 或 code≠0 的响应体不解析本字段 |
| `action_hint`   | 否  | `hangup` / `transfer`，让本节点播完后直接挂机/转接  |

约定：

- HTTP 状态码必须 `200`；非 200（含 3xx/4xx/5xx）一律按失败处理，**且不解析响应体里的 `fallback_text`/`speak`**。
- 响应体上限 1MB：本端用 `io.LimitReader` 读到 1MB 为止，**超限部分被截断**，截断后 JSON 通常解析失败，因而按失败处理（不存在"超限仍完整解析"的情况）。
- `Content-Type` 应是 `application/json`，UTF-8；本端按字节读 body 后 `json.Unmarshal`，不校验 Content-Type，但非 JSON 会失败。
- 值类型会转成字符串：数字按原样、布尔 `true/false`、`null` → 空串。
- **嵌套对象/数组**：对端 `vars` 应**扁平化为字符串键值对**。本端不做 JSON 递归摊平——如果 `vars` 里出现对象/数组，会被 `fmt.Sprint` 转成 **Go 格式字符串**（如 `map[grade:二年级]`，不是合法 JSON）作为该键的值，通常不是想要的。需要嵌套数据时，在 `var_map_json` 里用 `$.student.grade` 这类路径显式取叶子值（见 §4.2）。
- 变量值请**不要**放换行/引号，TTS 会原样读出来。

### 4.2 字段名不一样怎么办（`var_map_json`）

**路径根 = 对端响应里的 `vars` 对象**（即 §4.1 响应体的 `vars` 字段内部）。写 `$.dueAmount` 或 `$.vars.dueAmount` 等价（本端把 `vars` 包成根再查路径）。

三种模式，按配置区分：

| 配置 | 行为 |
| --- | --- |
| `{}`（空对象，默认） | **全量透传**：`vars` 里所有键直接成为话术变量名 |
| 非空、且没有任何**值**为 `"*"` 的项 | **白名单模式**：只取列出的路径，未列出的键**全部丢弃** |
| 含**值**为 `"*"` 的项（如 `"*": "*"`） | 已列出的路径按映射改名，**其余键原样透传** |

> 判定依据是**映射的值**（value）是否为 `"*"`，不是键。写 `{"*": "due_amount"}` 不会触发透传（会去找名为 `*` 的路径，取不到）。

映射写法（键=路径，值=话术变量名）：

```json
{
  "$.dueAmount": "due_amount",
  "$.student.grade": "student_grade",
  "*": "*"
}
```

- 路径以对端 `vars` 为根，支持嵌套取叶子值（`$.student.grade`）。
- `"*": "*"` 表示"已列映射 + 其余键原样透传"。**不要写成 `"*": "raw"`**——那会把"其余键"塞进一个名为 `raw` 的变量，不是透传。
- 目标名必须与话术里 `{{变量名}}` 完全一致（区分大小写，只允许 `[A-Za-z_][A-Za-z0-9_]*`）。

### 4.3 失败动作（`on_fail`）

优先级：`fetch[].on_fail` > `biz_api_endpoints.on_fail` > 默认 `fallback_text`。

| 取值              | 行为                                                                |
| --------------- | ----------------------------------------------------------------- |
| `use_default`   | 保留已有变量（静态/上次取到）继续播报；模板里仍缺失的 `{{var}}` 保持原文并打 `tts var missing` 日志 |
| `fallback_text` | 本节点整句替换成 `fallback_text`（**只在节点 `fetch[]` 上配**），再播。**节点 `fallback_text` 为空串时不替换**，继续用渲染后的文本（缺失变量保留原文） |
| `hangup`        | 播完本节点后挂机                                                          |
| `transfer`      | 播完本节点后转人工                                                         |

> 接口表 `biz_api_endpoints` **没有**独立的接口级 `fallback_text` 字段（只有 `on_fail` 策略）。兜底文案由节点提供。

***

## 5. 变量的生命周期、优先级与渲染

### 5.1 接通时铺的变量（无需接口）

1. **静态变量**：话术模板 `globals_json.static_vars`（`{"org_name":"新梦想课程中心"}`）
2. **内置变量**：
   - `customer_phone`：呼入=主叫，外呼=被叫
   - `caller_id`：主叫号码
   - `now_date`（`2026-12-31`）、`now_time`（`16:20`）
   - `scenario_id`：场景 ID
3. **号码池反查**（按 `call_id` 反查 `number_records`，仅 2 小时内的记录）：
   - `name` → `customer_name`
   - `customer_tag` → `customer_tag`
   - `ext_json` 整体摊平（字符串直出，其他类型转字符串）

### 5.2 覆盖顺序（后者覆盖前者）

```
静态变量 → 内置变量 → 号码池 → 节点取数结果（按 fetch[] 顺序，后一条覆盖前一条）
```

取到的值只驻内存（`SessionContext.Vars`，`json:"-"`），**不写日志、不入库**；通话结束即释放。

### 5.3 模板渲染

- `{{customer_name}}`：直接替换；变量缺失时保留原文 `{{customer_name}}`，并打日志 `tts var missing`。
- `{{customer_phone|digits}}`：逐位加空格读（"1 3 8 0 0 …"），用于号码/金额类逐位播报。
- 变量名规则：`[A-Za-z_][A-Za-z0-9_]*`。

### 5.4 纯 LLM 场景

未绑话术流程时，取数声明来自 `scenarios.safety_config.var_fetch`，结果不渲染模板，而是拼进 systemPrompt 作为"已知客户信息"，并显式禁止模型编造金额/日期。

***

## 6. 私有变量怎么处理

"私有变量"分三种情况，处理方式不同。

### 6.1 内部私有：不该发给对端的变量

典型：内部风控标记 `_risk_level`、内部客户 ID、只给话术渲染用的中间值。

**已实现行为**：以 `_` 开头的变量**不会出现在发给对端的 `vars` 里**，但本通话内仍可正常用于话术渲染。

1. 命名约定：`_` 前缀 = 仅本地使用，永不外发。例：
   - `_internal_customer_id`、`_risk_level`、`_asr_noise_flag`
2. 落地位置：`internal/varfetch/varfetch.go` 的 `publicVars()`，`buildBody` 的两个分支（标准信封 / `body_template`）都经过它：

```go
const privateVarPrefix = "_"

// publicVars 过滤出可外发的变量（去掉私有变量）。
// 全为私有变量时返回 nil，配合 omitempty 让信封里不出现 vars 字段。
func publicVars(in map[string]string) map[string]string {
	out := make(map[string]string, len(in))
	for k, v := range in {
		if strings.HasPrefix(k, privateVarPrefix) {
			continue
		}
		out[k] = v
	}
	if len(out) == 0 {
		return nil
	}
	return out
}
```

效果示例（已实测）：

```jsonc
// 本地变量：{"_risk_level":"HIGH","_internal_id":"42","customer_phone":"13800138000"}
// 对端实际收到：
"vars": {"customer_phone": "13800138000"}
```

3. `body_template` 分支同样过滤：模板里即使写了 `{{_risk_level}}` 也只会渲染成空串，不会外泄。
4. 对端**返回**的变量默认全量注入；若只想取部分，把 `var_map_json` 写成白名单（只列需要的键），未列出的自然被丢弃 —— 这也是"对端多给了字段，但我不想进话术"的处理方式。

### 6.2 敏感值：可以外发给已授权接口，但不能进日志/观察台

- 变量值只在内存与话术文本里存在，不写 `agent_sessions`、不写 `agent_session_events`。
- 新增代码时**禁止** `slog` 打印变量值（现有日志只打 `len(vars)`、`vars=3` 这类计数）。
- 对端侧同样要求：不要把 `vars` 明文写入可被多人查看的日志。
- 需要脱敏展示（如号码 `138****8000`）时，建议由对端直接返回脱敏后的值，或在模板里用单独变量（`{{customer_name_masked}}`），不要在同名变量上反复改写。

### 6.3 对端返回的"私有"变量（只在本通话用，不回传下一节点）

如果某个值只给当前节点用、不希望出现在下一个节点的信封 `vars` 里，用 `_` 前缀命名 + §6.1 的过滤即可（本地可用、对外不发）。

> 结论：**私有变量的判定与过滤是"发送侧"的责任**，不要依赖对端忽略。当前已在 `publicVars()` 实现（`_` 前缀），对已有配置零影响。

***

## 7. 增加 / 减少字段怎么办

分两个维度，成本完全不同。

### 7.1 增加变量（最常见，零改动）

1. 对端在响应 `vars` 里多返回一个键，例如 `"student_grade": "二年级"`；
2. 若键名与话术变量名不一致，在 `var_map_json` 加一条映射；
3. 话术节点文本里写 `{{student_grade}}`；
4. 用控制台「业务接口 → 测试调用」验证返回。

**不需要改代码、不需要重启**（`biz_api_endpoints` 每次取数实时读库）。

### 7.2 减少变量（建议按顺序下线，避免播报缺值）

1. 先把话术里 `{{old_var}}` 改成静态文本或别的变量（或在节点 `meta_json.fetch[]` 里去掉该绑定）；
2. 确认该接口的其它字段仍被使用，再决定是否删接口；
3. 只想"临时不再查"时把 `enabled=false`，不要直接删（保留密钥与配置便于回滚）；
4. 观察日志：`varfetch failed` / `tts var missing` 应为 0；
5. 最后再删 `fetch[]` 条目或整条接口。

### 7.3 增加 / 删除信封字段（改契约，需要改代码）

信封字段是**固定契约**，代码里写死在 `varfetch.go` 的 `envelope` 结构体：

- **新增字段**（如 `campaign_id`）：
  1. `envelope` 结构体加字段 + json tag（可选字段加 `omitempty`，空值不发送，保证老对端无感）；
  2. `buildBody` 里从 `Req` 赋值；
  3. `Req` 结构体加字段，并在调用方（`internal/session/session.go` 的 `VarFetch` 调用、`cmd/agent/inbound.go`）填值；
  4. 通知对端：**只增不删、未知字段必须忽略**，否则对端严格 JSON 校验会 400。
- **删除 / 改名信封字段**：属于破坏性变更，必须①保留旧字段一段时间并同时发新字段，②确认所有对端切完，③再删。不要直接改 json tag。
- **删除只影响本端逻辑的字段**（对端未使用）：可直接删，但同样建议按"先停发、观察一版、再删字段"的节奏。

`vars` 是唯一可以自由增减、不涉及代码发布的部分 —— 新增业务数据优先走 `vars` + `var_map_json`，不要轻易扩信封。

### 7.4 兼容性三条铁律

1. 对端必须**忽略未知字段**（本端只会加字段，不会在未通知前删/改语义）。
2. 本端对响应只强制要求 `code=0`，且 **`vars` 非空（或 `speak` 非空）**，其余字段缺失都有默认值。
3. 字段语义变更 = 新增字段 + 旧字段保留，不原地改语义。

***

## 8. 一个接口被多个节点使用

- 同一 `endpoint_id` 可被任意多节点的 `fetch[]` 引用；对端靠 `node_key` + `fetch_key` + `round` 区分场景。
- 执行顺序 = `fetch[]` 数组顺序，**串行**；后一条可以看到前一条取到的变量（`req.Vars` 会带上）。
- 缓存键是 `call_id + node_key + fetch_key`：同一节点重播（未匹配重放）不会重复请求，除非超过返回的 `ttl_sec`。

### 8.1 同一节点多个 `fetch[]` 的冲突规则

一个节点挂了多条取数（`fetch[]` 数组有多项）时：

1. **串行执行，不短路**：即使某条失败触发了 `fallback_text` 整句替换，**后续 `fetch[]` 仍会继续执行**（`fetch[]` 是数组遍历，没有 break）。
2. **`speak` / `fallback_text` / `action_hint` 都取"第一个非空"**：代码用 `res.Speak == ""`（及对应字段）判断才覆盖，所以第一条返回非空值后就**锁定**，后续条的同名非空值不再覆盖。最终 `say` 在所有 `fetch[]` 跑完后，由这个锁定的 `Speak`（成功时）或 `FallbackText`（失败时）替换一次。
3. **`hangup`/`transfer` 优先级**：失败动作里的 `hangup`/`transfer`（`on_fail` 触发）会**覆盖**对端成功返回的 `action_hint`（代码 `if res.Failed` 分支强制改 `hint`）。即"失败要挂机"比"成功要转接"优先。
4. **失败计数合并**：多条取数只要有一条失败，`res.Failed=true`，整节点按失败动作处理；成功的变量仍合并进 `res.Vars`。

> 简化建议：一个节点尽量只挂一条取数；确需多条时，让对端在第一条就返回全部需要的变量，避免依赖上述覆盖顺序。

***

## 9. 自测与排查

### 9.1 控制台测试调用（不产生真实呼叫）

```
POST /admin/v1/tenants/{tenant_id}/var/endpoints/{endpoint_id}/test
Authorization: Bearer <token>
Content-Type: application/json

{
  "call_id": "test-1",
  "caller": "13800138000",
  "callee": "9999",
  "node_key": "node_0",
  "fetch_key": "customer_name",
  "vars": {"customer_phone": "13800138000"}
}
```

返回：

```json
{
  "ok": true, "failed": false, "on_fail": "", "elapsed_ms": 83,
  "vars": {"customer_name": "李浩"},
  "speak": "", "action_hint": "", "fallback_text": "",
  "request": {"call_id": "test-1", "node_key": "node_0", "fetch_key": "customer_name"}
}
```

`call_id` / `node_key` / `fetch_key` 都可以省略（自动补 `test-<时间戳>` / `test_node` / 接口的 `fetch_key`）。

> ⚠️ 测试调用**不产生真实呼叫，但会向对端发真实 HTTP 请求**——可能查到对端真实业务数据。建议对端能识别 `call_id` 以 `test-` 开头的请求，走测试数据或只读模式，避免污染业务库。

### 9.2 日志关键字（`logs/ai_agent_admin.log`）

| 日志                                                | 含义                                     |
| ------------------------------------------------- | -------------------------------------- |
| `varfetch ok call=.. node=.. key=.. vars=N code=0 elapsed_ms=N` | 取数成功（字段顺序：call/node/key/vars/code/elapsed_ms） |
| `varfetch failed call=.. node=.. key=.. elapsed_ms=N err=http 500:` | 对端返回错误，本条按 `on_fail` 处理                |
| `varfetch endpoint missing call=.. node=.. key=.. endpoint=N` | `fetch[]` 引用了不存在的 `endpoint_id`，或接口被停用 |
| `varfetch circuit open call=.. node=..`            | 本通已连续失败 2 次，后续节点跳过取数                   |
| `tts var missing var=xxx`                          | 模板里的变量没有被任何来源提供（配置错/对端没返回）             |

### 9.3 常见问题

| 现象                           | 排查                                                            |
| ---------------------------- | ------------------------------------------------------------- |
| 播报里出现 `{{customer_name}}` 原文 | 变量名没匹配上（大小写/拼写）；或对端 `vars` 里没这个键；看 `tts var missing`          |
| 对端收到 `fetch_key` 与接口配置不一致    | 正常现象，见 §3.5；以节点 `fetch[].key` 为准                              |
| 对端 401/403                   | `headers_json` 凭据或 `sign_secret` 配置问题；`sign_mode=none` 时不发签名头 |
| 每通电话明显停顿 1s 以上               | 对端慢或超时；先调小 `timeout_ms`，再查对端耗时                                |
| 同一个量被查了两次                    | 节点不同或 `node_key` 不同（缓存按节点隔离）；或 `ttl_sec` 太小                   |
| 改了变量但话术没变                    | 话术树有 30s 缓存（inbound 解析缓存），等 30s 或重启 agent                     |

***

## 10. 最小对接清单（给对端）

1. 提供一个取数接口（**默认 GET，query string 传信封**；也可要求 POST + JSON body），按 §3.1 解析参数，返回 §4.1 的 JSON。
2. HTTP 状态码必须 **200**；必须**忽略未知字段**；`code=0`（数字）；`vars` 非空（`speak` 非空时可空）。
3. 300ms 内返回（最迟不超过 1s）。
4. 按 `tenant_id` 隔离数据，按 `caller`/`callee`/`call_id` 定位客户，按 `node_key`+`fetch_key` 决定返回哪些变量。
5. **仅 `sign_mode=hmac_sha256` 时**验签：GET 对**原始 query string**、POST 对**原始 body** 计算 `X-Nsbc-Signature`；校验 `X-Nsbc-Timestamp` ±5 分钟，去重 `X-Nsbc-Nonce`；`sign_mode=none` 时没有签名头，靠 `headers_json` 静态凭据。
6. 不把 `vars` 明文落可共享日志（含客户姓名/号码）。
7. 上线前用控制台「测试调用」跑通，再在测试话术里跑一通真实呼叫。

***

## 11. 真实呼叫请求示例（2026-12-31 实测，GET 模式）

以下是一通 1005 软呼 9999、走 `education_invite_v2` 流程的开场白取数，来自 `logs/mock_var_server.log`（对端实际收到的原文）：

```http
GET /fetch?call_id=fd85bd8fcc790866d5b939af01572e46&callee=9999&caller=1005&direction=inbound&fetch_key=edu_profile&node_key=node_0&round=1&scenario_id=scene-my16w087&tenant_id=acme&ts=1798710127&vars=%7B%22caller_id%22%3A%221005%22%2C%22customer_phone%22%3A%221005%22%2C%22now_date%22%3A%222026-12-31%22%2C%22now_time%22%3A%2217%3A42%22%2C%22scenario_id%22%3A%22scene-my16w087%22%7D HTTP/1.1
Host: 127.0.0.1:18090
X-Nsbc-Call-Id: fd85bd8fcc790866d5b939af01572e46
```

对端解析 query string 后得到的信封（等价于以下 JSON）：

```json
{
  "tenant_id": "acme",
  "call_id": "fd85bd8fcc790866d5b939af01572e46",
  "caller": "1005",
  "callee": "9999",
  "direction": "inbound",
  "scenario_id": "scene-my16w087",
  "node_key": "node_0",
  "fetch_key": "edu_profile",
  "round": 1,
  "vars": {
    "caller_id": "1005",
    "customer_phone": "1005",
    "now_date": "2026-12-31",
    "now_time": "17:42",
    "scenario_id": "scene-my16w087"
  },
  "ts": 1798710127
}
```

对照说明：

- **参数按字母序排列**（`call_id, callee, caller, direction, fetch_key, node_key, round, scenario_id, tenant_id, ts, vars`），由 `url.Values.Encode` 保证——对端验签时必须用**原始 query string**（`request.META['QUERY_STRING']` / `r.URL.RawQuery`），不能重新拼装。
- `vars` 是**整体 JSON 字符串**作为一个参数值（URL 编码后），对端需 `json.loads` 还原。
- `fetch_key` 是 `edu_profile`（一次取整个学生档案），对端返回 6 个变量（`customer_name`、`student_grade` 等），不是逐字段查。对应日志 `varfetch ok ... key=edu_profile vars=6 code=0 elapsed_ms=2`。
- `vars` 里只有 5 个内置变量，没有 `org_name` / `customer_name` —— 说明静态变量 `org_name` 没配，号码池反查也没命中（日志 `number record writeback matched nothing`），`customer_name` 完全靠这次取数拿到。
- `direction`、`scenario_id` 在契约里标"可选"但实际都填了；`node_key` 是**必填**字段（不是可选）——对端能据此判断"edu_invite 场景的开场白节点"。
- `elapsed_ms=2` 是 mock 本地返回；真实对端（学校 CRM）应控制在 300ms 内。
- 若对端配置为 **POST**，请求会是 `POST /fetch` + 上述 JSON body（无 query string），签名对象变为原始 body 字节。
