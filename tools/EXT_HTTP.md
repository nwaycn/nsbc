# NSBC ext_http 外置路由决策 使用说明

> 参考服务端：[tools/ext_http_server.py](ext_http_server.py)（纯 Python 标准库，零依赖）。
> C 侧实现：[src/mod/dialplans/dp_ext_http.c](../src/mod/dialplans/dp_ext_http.c) + [src/include/dp_ext_http.h](../src/include/dp_ext_http.h)。
> 接线点：[src/mod/dialplans/dialplan.c](../src/mod/dialplans/dialplan.c)（`target=external:` 分支）。
> 管理命令：[src/oam/ext_http_commands.c](../src/oam/ext_http_commands.c)。
> 配置文件：[conf/nsbc.yaml](../conf/nsbc.yaml) 中的 `dialplan.ext_http:` 段。

---

## 1. 什么是 ext_http

ext_http 是 NSBC 的**外置路由决策接口**，语义等价 FreeSWITCH 的 `mod_xml_curl` /
OpenSIPS 的 `mid_registrar` 外挂路由：呼叫命中拨号规则时，nsbcd 把呼叫上下文
POST 给一个外部 HTTP 服务，由外部服务返回"下一步怎么办"。

| 对比项 | ext_http | 静态拨号规则 | IVR |
|--------|----------|--------------|-----|
| 决策方 | 外部 HTTP 服务 | 数据库/JSON 规则表 | IVR 菜单节点 |
| 决策依据 | 任意（可查 CRM/黑名单/时段/负载） | 号码正则 + 来源 CIDR | DTMF 按键 |
| 决策粒度 | 每通呼叫实时决策 | 配置期固定 | 每通呼叫，按键驱动 |
| 呼叫阻塞 | 规则级：同步等待 ≤200ms（默认） | 无 | 放音/收号期间挂起 |
| 失败行为 | 规则级 fail-closed 拒呼 | — | 走 fallback 节点 |
| 典型场景 | 号码归属路由、营销外呼选线、黑名单 | 分机互打、呼出前缀 | 语音导航 |

---

## 2. 两种调用方式

ext_http 有两条互不干扰的接入路径，**推荐的默认是规则级**：

| 维度 | ① 规则级 `target=external:<url>` | ② 链上 app `{"app":"ext_http","data":"<url>"}` |
|------|----------------------------------|-----------------------------------------------|
| 配置位置 | 拨号规则的 **target** 字段 | 拨号规则的 **app_chain** 数组 |
| 执行线程 | 信令线程，**同步阻塞** | reactor（命中缓存）/ worker（HTTP） |
| 能否改路由 | ✅ 可返回 `target` / `dst` 改写下一跳 | ❌ 只写通道变量，路由不变 |
| 未命中缓存 | 直接发 HTTP，超时即失败 | `on_miss=skip` 不阻塞、异步预热；`wait` 挂起等待 |
| 失败行为 | **fail-closed**：拒呼（`NSBC_PERM_DENIED`） | **fail-open**：继续走本地路由 |
| 全局开关 | 规则自带 URL 时**不受** `enabled` 限制 | 必须 `dialplan.ext_http.enabled=1` |
| 适用 | "这通电话该去哪" | "这通电话打什么标签/走哪个费率组" |

> 两条路径**共用同一个 TTL 缓存**，默认 key 都是 `FNV1a(url) : 被叫号前 N 位`，
> 因此规则级预热过的决策，链上 app 可以直接命中（链上 app 可用 `key=` 覆盖后缀）。

---

## 3. 服务端配置（nsbc.yaml）

```yaml
dialplan:
  ext_http:
    enabled: 0                          # 0 = 关闭链上 app 形式（规则级 external:<url> 不受影响）
    url: ""                             # 全局默认决策服务地址（规则未带 URL 时使用）
    timeout_ms: 600                     # 链上 app 单次 HTTP 上限；worker 线程执行，不阻塞 reactor
    cache_ttl_s: 60                     # 决策缓存 TTL（按号段前缀），0 = 不缓存
    on_miss: "skip"                     # skip = 未命中走本地路由并异步预热；wait = 挂起等待
    on_fail: "continue"                 # continue = 失败不干预；hangup = 记录后由链上 hangup 处理
    prefix_len: 6                       # 缓存 key 取被叫号前 N 位
    workers: 1                          # worker 池大小：1 = 单线程（默认，最省资源）
    queue_max: 4096                     # 待处理队列封顶；满了丢弃并降级走本地路由
    resolve_timeout_ms: 200             # target=external 同步咨询超时（信令线程，必须短）
```

| 配置项 | 默认 | 说明 | 生效方式 |
|--------|------|------|----------|
| `enabled` | `0` | 只控制**链上 app** 形式；规则级 `external:<url>` 自带 URL 时不受此开关约束 | 重启 |
| `url` | 空 | 全局默认 URL；为空时链上 app 需自己在 `data` 里写 URL | 重启 |
| `timeout_ms` | `600` | 链上 app 的 `CURLOPT_TIMEOUT_MS`（连接超时固定 200ms） | 重启 |
| `resolve_timeout_ms` | `200` | 规则级同步咨询超时，取值 20–2000 | 重启 |
| `cache_ttl_s` | `60` | 决策缓存有效期；`0` 关闭缓存 | 重启 |
| `prefix_len` | `6` | 缓存 key 取被叫号前 N 位（`0` = 全部号码参与） | 重启 |
| `on_miss` | `skip` | 仅影响链上 app | 重启 |
| `on_fail` | `continue` | 仅影响链上 app | 重启 |
| `workers` | `1` | worker 线程数，实际上限 `min(配置, nproc-1)`；512KB 小栈 + nice(+5) | 重启 |
| `queue_max` | `4096` | 待处理队列上限 | 重启 |

**编译前提**：必须带 libcurl（`--with-curl` / `-DNSBC_WITH_CURL=1`）。
未编入 libcurl 时：

- 链上 app 形式 → 直接返回 OK 空转（不影响呼叫）
- 规则级 `external:<url>` → 咨询必然失败 → **拒呼**

---

## 4. 协议：请求与响应

### 4.1 请求（nsbcd → 你的服务）

```
POST <url> HTTP/1.1
Content-Type: application/json
Content-Length: N

{"call_id":"...","caller":"...","destination":"...","target":"...","layer":"...","prio":0,"profile":"..."}
```

| 字段 | 说明 | 规则级取值 | 链上 app 取值 |
|------|------|------------|---------------|
| `call_id` | 呼叫唯一标识 | ⚠️ 空串（待补） | ✅ |
| `caller` | 主叫号码 | ✅ | ✅（取自 `caller_id_number` 通道变量） |
| `destination` | 被叫号码（号码变换后） | ✅ | ✅ |
| `target` | 命中的规则 target | ⚠️ 空串 | ✅ |
| `layer` | 路由分层 `ext`/`biz`/`out` | ⚠️ 空串 | ✅ |
| `prio` | 规则优先级 | `0` | ✅ |
| `profile` | SIP profile 名 | ✅ | ✅ |

> 请求体缓冲 1024 字节，字段都是短字符串，**不要依赖超长字段**。
> 规则级路径不填 `call_id` / `target` / `layer` / `prio`（这些在拨号匹配阶段已确定或未透传），
> 外部服务应以 `caller` / `destination` / `profile` 为决策依据。

### 4.2 响应（你的服务 → nsbcd）

必须返回 **HTTP 2xx**，body 为扁平 JSON（不要求 Content-Type，但建议 `application/json`）。
响应体上限 4096 字节。

| 字段 | 类型 | 说明 |
|------|------|------|
| `action` | string | `allow`（默认）/ `deny`（拒呼）/ `park`（保持） |
| `target` | string | 下一步路由，如 `extension:1001`、`ivr:main_menu`、`queue:sales`、`gateway:rg1`、`conference:3500@default`；解析层可容纳 192 字节，但**实际生效 ≤ 63 字符**（见下方缓冲区限制） |
| `dst` | string | 改写被叫号码（可选）；上限 63 字符（`dp_result_t.dst_number[64]`） |
| `cause` | string | 拒呼原因（`deny` 时使用），如 `603`/`403`；解析层 32 字节，规则级路径回传**只有 16 字节**（≤15 字符，见下方） |
| `vars` | object | 通道变量，最多 **4** 条；key ≤ 48 字节，value ≤ 128 字节 |

> **⚠️ 缓冲区长度限制（重要）**
>
> `target` / `dst` / `cause` 都落在 C 侧定长缓冲区里，超出部分被 `snprintf` **静默截断**
> （不报错、不告警，最终生效的是截断后的值）：
>
> | 字段 | 解析层容量 | 实际生效容量 | 约束来源 |
> |------|------------|--------------|----------|
> | `target` | 192 | **63 字符** | `dp_result_t.target[64]`（[dialplan.h](../src/include/dialplan.h)） |
> | `dst` | 64 | 63 字符 | `dp_result_t.dst_number[64]` |
> | `cause` | 32 | **15 字符**（仅规则级） | 规则级调用方传 `char x_c[16]`（[dialplan.c](../src/mod/dialplans/dialplan.c)） |
>
> 实践中 `extension:1001`（15）、`ivr:main_menu`（13）、`queue:sales`（11）、
> `gateway:trunk_b`（16）、`conference:3500@default`（23）都远小于 63，正常够用。
> 若将来需要更长的路由值（如 `sip:8613800138000@10.0.0.9:5060`），
> 必须同步扩大 `dp_rule_t.target` / `dp_result_t.target`，否则会被截断成非法路由。

**三种典型响应：**

```json
// 放行并改路由：转 1001 分机，被叫号改写为 1001
{"action":"allow","target":"extension:1001","dst":"1001"}

// 拒呼：回 603 Decline
{"action":"deny","cause":"603"}

// 放行 + 打标签（链上 app 形式使用 vars；规则级路径忽略 vars）
{"action":"allow","vars":{"route_group":"rg_promo","billing_account":"acct_02"}}
```

> **字段解析特点**：C 侧是极简扁平 JSON 解析（`strstr` + 逐字符扫描），
> 只认 `"key":"value"` 形式，不处理嵌套、数组、转义序列的语义（反斜杠按字面吞掉下一个字符）。
> 因此响应务必保持**扁平、单层、无注释**。

### 4.3 失败判定

以下任一情况视为**请求失败**：

- TCP 连接失败 / 超时（连接 200ms，总超时见配置）
- HTTP 状态码非 2xx
- 响应体超过 4096 字节（截断后仍尝试解析，但可能解析失败）

失败后的行为见第 2 节两条路径的差异。

---

## 5. 规则级调用：`target=external:<url>`

### 5.1 配置

在 Web 控制台「拨号规则」页，或直接写库，把规则的 **target** 写成：

```
external:http://127.0.0.1:8000/route
```

- `external:` 前缀是**路由指令**，不会写进 `dst_number`（不会被当成被叫号码）
- `external`（不带冒号和 URL）= 使用全局默认 `dialplan.ext_http.url`
- 规则里显式带 URL 时**不需要**打开 `dialplan.ext_http.enabled`

> **⚠️ 规则 target 最长 63 字符**
>
> `dp_rule_t.target` 是 `char[64]`，**含 `external:` 前缀的整串**不能超过 63 字符，
> 超出会被 `snprintf` 静默截断 —— URL 变成半截后会请求到错误路径，且日志只显示截断后的值。
>
> | 写法 | 长度 | 结果 |
> |------|------|------|
> | `external:http://127.0.0.1:8000/route` | 37 | ✅ |
> | `external:http://10.0.0.80:8000/api/v1/route` | 45 | ✅ |
> | `external:http://10.0.0.80:8000/api/v1/route?t=abc` | 51 | ✅ |
> | `external:https://policy.example.com/sip/route/v1` | 47 | ✅ |
> | `external:https://very-long-policy-host.example.com:8443/api/v2/sip/routing/decide` | 82 | ❌ 截断 |
>
> URL 较长时改用两种规避方式：
>
> 1. 规则里只写 `external`（7 字符），把实际 URL 放 `dialplan.ext_http.url`（可达 256 字符）
> 2. 用 `ext_http url <...>` 运行时覆盖全局 URL

### 5.2 执行时序

```
SIP 呼入
  │
  ├─ 拨号规则匹配（号码变换 → 得到 destination / dst_number）
  │
  ├─ target 以 external: 开头
  │    ├─ 查 TTL 缓存（key = urlhash:dest 前 N 位）→ 命中则零网络开销
  │    └─ 未命中 → 信令线程同步 POST（≤ resolve_timeout_ms，默认 200ms）
  │
  ├─ 成功且返回 target 非空
  │    ├─ 用返回值覆盖 res->target / res->dst_number
  │    ├─ 重新推断 layer（dp_infer_layer_from_target）
  │    └─ 继续执行本规则的 app_chain（playback/pre_answer/answer/...）
  │
  └─ 失败 / action=deny / 返回 target 为空
       └─ 返回 NSBC_PERM_DENIED → 呼叫被拒（fail-closed，绝不误路由）
```

关键点：

1. **app_chain 仍然执行**——ext_http 只决定"去哪"，放什么音、要不要 pre_answer 由 app_chain 决定
2. **fail-closed** 是刻意设计：外部服务挂了宁可拒呼，也不能把通话路由到错误目的地
3. 缓存命中时**完全不走网络**，200ms 的最坏延迟只发生在每个新号段的首通

### 5.3 内置默认规则：拨 4444

nsbc-web 首次启动时会在 `dialplan_rules` 种子里自动创建一条规则（幂等，可在控制台修改）：

| 字段 | 值 |
|------|-----|
| name | `外部请求 4444` |
| match_expr | `=4444` |
| profile_name | `internal` |
| prio | `5`（小于通配 `^\d{4}$` 的 prio=10，保证 4444 不被当分机抢走） |
| target | `external:http://127.0.0.1:8000/route` |
| app_chain | `[{"app":"playback","data":"/root/welcome.eav"}]` |

拨 4444 的完整链路：

```
4444 → POST 127.0.0.1:8000/route → {"target":"extension:1001","dst":"1001"}
     → 播 /root/welcome.eav（183+SDP Early Media）
     → 桥接内部分机 1001
```

---

## 6. 链上 app 调用

### 6.1 data 语法

app_chain 里写：

```json
[{"app":"ext_http","data":"http://127.0.0.1:8000/route"}]
```

| data 写法 | 含义 |
|-----------|------|
| `http://host/path` | 本规则专用 URL |
| `http://host/path\|key=promo` | 专用 URL + 自定义缓存 key 后缀（不用被叫号前缀） |
| `key=promo` | 只用全局 `dialplan.ext_http.url`，缓存 key 用 `promo` |
| 空串 | 只用全局 `dialplan.ext_http.url`，缓存 key 用被叫号前缀 |

### 6.2 skip 与 wait

**`on_miss: skip`（默认，推荐）**

```
命中缓存  → 立即写通道变量，APP_RC_OK，零延迟
未命中    → 入队异步预热，APP_RC_OK，本通走本地路由
下一通    → 同号段命中缓存，拿到外部决策
```

不阻塞呼叫，代价是"首通不吃外部决策"。

**`on_miss: wait`（需要首通即生效时）**

```
未命中 → 入队 + APP_RC_PENDING（app_chain 挂起）
worker 拿到结果 → 写 done 链表
20ms drain 定时器回 reactor → dp_sleep_add(..., 1ms) 续跑 app_chain
超时   → 按 skip 处理继续执行
```

> `wait` 模式会在呼叫建立路径上引入最多 `timeout_ms` 的等待，**高并发场景慎用**。

### 6.3 结果落盘

无论哪种模式，决策结果都写入通道变量，供后续 app 用 `${}` 引用：

| 通道变量 | 值 |
|----------|-----|
| `ext_http_action` | `allow` / `deny` / `park` |
| `ext_http_cause` | deny 时的原因串 |
| 响应 `vars` 里的每个 k/v | 原样写入（≤4 条） |

示例：

```json
[
  {"app":"ext_http","data":"http://127.0.0.1:8000/route"},
  {"app":"set","data":"billing_account=${route_group}"},
  {"app":"playback","data":"/root/welcome.eav"}
]
```

---

## 7. 参考服务端：tools/ext_http_server.py

### 7.1 启动

```bash
# 最小启动（默认 0.0.0.0:8000）
python3 tools/ext_http_server.py

# 自定义端口 / 音频 / 目标分机
EXT_HTTP_PORT=8000 \
EXT_BIND_HOST=0.0.0.0 \
EXT_WELCOME_FILE=/root/welcome.eav \
EXT_TARGET_EXT=1001 \
python3 tools/ext_http_server.py
```

| 环境变量 | 默认 | 说明 |
|----------|------|------|
| `EXT_HTTP_PORT` | `8000` | 监听端口 |
| `EXT_BIND_HOST` | `0.0.0.0` | 监听地址（只本机用可改 `127.0.0.1`） |
| `EXT_WELCOME_FILE` | `/root/welcome.eav` | 欢迎语音文件（供 app_chain 的 playback 引用） |
| `EXT_TARGET_EXT` | `1001` | 决策后转接的目标分机 |

### 7.2 端点

| 方法 | 路径 | 作用 |
|------|------|------|
| `POST` | `/route` | 路由决策（nsbcd 调用） |
| `GET` | `/healthz` | 健康检查，返回当前音频路径与目标分机 |

### 7.3 手工验证

```powershell
# Windows PowerShell
curl.exe -s http://10.0.0.80:8000/healthz

curl.exe -s -X POST http://10.0.0.80:8000/route `
  -H "Content-Type: application/json" `
  -d '{\"caller\":\"13800138000\",\"destination\":\"4444\",\"call_id\":\"test-001\"}'
```

期望输出：

```json
{"action": "allow", "target": "extension:1001", "dst": "1001", "vars": {"ext_http_action": "allow", "welcome_played": "1"}}
```

### 7.4 接入 NSBC

1. 启动服务端（同机 `127.0.0.1:8000`，或改规则里的 host）
2. Web 控制台「拨号规则」里确认/新建 `=4444` 规则，target 为 `external:http://127.0.0.1:8000/route`
3. 分机拨 4444 → 听欢迎语 → 转 1001

日志确认（nsbcd）：

```
ext_http: resolve: target='extension:1001' dst='1001' key=xxxxxxxx:4444
dp:   external decision rule=<id> target='extension:1001' dst='1001'
```

---

## 8. 运维命令

通过 OAM 命令通道（`nsbc_cli` / ESL `api ...` / UDS control.sock）执行，命令组 `dialplan`：

```
ext_http stats                          # 只读统计
ext_http show                           # 同 stats（别名）
ext_http flush                          # 清空决策缓存（L2）
ext_http url http://10.0.0.9/route      # 运行时覆盖全局默认 URL（L2，不落盘）
ext_http url off                        # 恢复 config 里的 dialplan.ext_http.url（L2）
```

`stats` 输出字段：

| 字段 | 含义 |
|------|------|
| `enabled` / `url` / `on_miss` | 当前生效配置 |
| `cache` | 缓存占用 `used/size`（共 128 槽，环形淘汰） |
| `hit` / `miss` | 链上 app 形式的缓存命中率 |
| `prefetch` | skip 模式异步预热次数 |
| `wait` | wait 模式挂起次数 |
| `resume` / `gone` | 结果回来后续跑 app_chain 的次数 / 呼叫已消失的次数 |
| `http_fail` | 链上 app 形式 HTTP 失败数 |
| `enqueue_drop` | 入队失败（内存/队列满） |
| `resolve` | 规则级同步咨询成功次数（`cache_hit` / `fail` 为细分） |

排障顺序建议：`resolve_fail` 涨 → 先查外部服务是否存活、端口是否对；
`http_fail` 涨 → 查响应码与超时；`cache` 长期 0 → 检查 `cache_ttl_s` / `prefix_len`。

---

## 9. 缓存与超时机制

| 机制 | 实现 |
|------|------|
| 缓存槽位 | 128 条固定数组（`EXT_CACHE_N`），环形淘汰，无 malloc |
| 缓存 key | `%08x:%s` = FNV-1a(url) 高 8 位十六进制 + 被叫号前 `prefix_len` 位 |
| 缓存目的 | 同号段复用同一决策；换 URL 不会污染（hash 不同） |
| TTL | `cache_ttl_s`，默认 60s，过期即视为未命中 |
| 连接超时 | 固定 200ms（`CURLOPT_CONNECTTIMEOUT_MS`） |
| 总超时 | 链上 app：`timeout_ms`；规则级：`resolve_timeout_ms` |
| 线程模型 | reactor 只碰缓存 + timer_wheel；worker 只做 cURL；drain 用 20ms 周期定时器回投 |
| worker 资源 | 默认 1 线程，512KB 小栈，`setpriority(PRIO_PROCESS,0,5)` 降优先级 |
| 队列上限 | `queue_max`（默认 4096），满了丢弃并降级 |

> 单次 HTTP 请求 = 一次 `curl_easy_init` + `perform` + `cleanup`，
> 不复用连接句柄（简单、无线程共享问题）；对决策服务的 QPS 期望应低
> （缓存命中率通常 >95%）。

---

## 10. 典型场景

### 10.1 放音后转分机（默认 4444）

```json
{"action":"allow","target":"extension:1001","dst":"1001"}
```

规则 app_chain 配 `playback /root/welcome.eav`，实现"听欢迎语 → 转 1001"。
放音走 183+SDP Early Media，与 B 腿呼叫并行发起（`stop_on_answer=0`，B 接通不打断放音）。

### 10.2 黑名单拒呼

```json
{"action":"deny","cause":"603"}
```

nsbcd 返回 `NSBC_PERM_DENIED`，呼叫直接拒绝，不进 app_chain。

### 10.3 按负载/时段改路由

```json
{"action":"allow","target":"gateway:trunk_b","dst":"8613800138000"}
```

外部服务查中继负载、被叫归属、时段后决定用哪条 trunk，并改写被叫号码。

### 10.4 给通话打标签（链上 app 形式）

```json
{"action":"allow","vars":{"route_group":"rg_promo"}}
```

后续 app 用 `${route_group}` 引用，例如选择费率组或录音模板。

---

## 11. 已知限制 / 注意事项

1. **无签名校验（TODO）**：`dialplan.ext_http.secret` 尚未实现，当前请求不带
   `X-Nsbc-Signature`。该接口等于"外部路由控制权"，务必：
   - 只监听内网 / 本机回环
   - 用防火墙限定只允许 nsbcd 来源 IP
   - 不要暴露到公网
2. **响应必须是扁平 JSON**：C 侧是极简解析器，嵌套对象/数组/多行注释都会解析失败。
3. **规则级路径 fail-closed**：外部服务不可用时呼叫会被拒，不是降级到本地路由。
   上线前请确认服务端有 supervisor/systemd 守护。
4. **规则级请求不传 `call_id`/`target`/`layer`/`prio`**：这几个字段在规则级路径为空，外部服务请
   以 `caller`/`destination`/`profile` 为决策依据（后续版本会补全）。
5. **缓存会掩盖配置变更**：改了外部服务的决策逻辑后，需等 `cache_ttl_s` 过期或执行
   `ext_http flush`，否则旧决策最多再生效 60 秒。
6. **`wait` 模式有建立延迟**：最多 `timeout_ms`（默认 600ms），高并发下会放大信号线程压力。
7. **请求体 1024 字节上限**：外部服务不要指望收到超长自定义字段。
8. **未编 libcurl 时规则级一定拒呼**：确认编译参数含 `--with-curl`，
   启动日志会有 `ext_http: cfg: enabled=... url=...` 一行用于核对。
9. **单次请求不复用连接**：每次决策一次 TCP 握手，外部服务应保持低延迟
   （建议 <20ms），否则会触碰 `resolve_timeout_ms`。
10. **定长缓冲区会静默截断**（当前按 64 字节保留，未扩容）：

    | 位置 | 容量 | 超限后果 |
    |------|------|----------|
    | 规则 target（含 `external:` 前缀） | 63 字符 | URL 被截断 → 请求打到错误路径 |
    | 响应 `target` | 63 字符 | 路由值被截断 → 可能变成非法路由 |
    | 响应 `dst` | 63 字符 | 被叫号被截断 |
    | 响应 `cause`（规则级） | 15 字符 | 原因串被截断（仅影响日志/`ext_http_cause`） |

    截断**不报错、不告警**，只在 `dp: external decision target='...'` 日志里看到短值。
    长 URL 请用「规则写 `external` + 全局 `dialplan.ext_http.url`」或 `ext_http url <...>` 规避。
