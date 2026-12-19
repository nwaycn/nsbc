# NSBC v0.7.0 — Production IVR, Drag-and-Drop Designer, Single-UI2 Frontend

对应版本：**v0.7.0**（commit `eca9969`，squash of 13 earlier commits）
访问入口：`https://nsbc.opensips.net.cn/ui2/ivr-menus`
前置阅读：[architecture.md](../architecture.md)、[call-flows.md](../call-flows.md)

---

## 0. 总览

本轮把 IVR 从"骨架原型"推到**生产可用**——前端、后端、C 核心三层打通，44 个文件变更、净减 10,800 行（主要是废弃的旧静态控制台）。

| 层 | 关键提交 | 核心改动 |
|---|---|---|
| **前端** | `547f741` → `4dc283c` | UI2 默认入口（legacy 静态控制台全部删除）、vuedraggable 拖拽式 IVR 设计器、每菜单独立语音库 |
| **Rust Web** | `390c898`、`59f033c`、`bcbda27` | `/ivr-prompts/:menu[/:name]` API（随机存储名 + `.index.json` 显示名映射）、DB 种子 main_menu + 3000 拨号规则、RBAC 白名单补漏 |
| **C 核心** | `b7d9c3d`、`5db85fc`、`9653942`、`4dc283c` | REFER 盲转 + 405/超时/看门狗回退服务端 attach_bid、plain extension 补 `sip:<ext>@<host>`、RFC4733 DTMF end=1 包去重状态机 |

---

## 1. 前端：UI2 默认入口 + 拖拽式 IVR 设计器

### 1.1 单一 UI2 入口，legacy 静态控制台删除

Web 根路径 `/` → 302 到 `/ui2/`；`web/static/` 下原控制台全部删除（`index.html`、`app-core.js`、`pages-*.js`、`lang-zh.js`、`vendor/element-plus.*` 等 23 个文件）。**只保留独立 `webrtc.html` Demo 页**。

关键文件：[main.rs static_files 路由](../../web/src/static_files.rs)、[vite.config.js](../../web/ui2/vite.config.js)。

### 1.2 拖拽式 IVR 菜单设计器

入口：业务配置 → IVR 语音菜单 → 菜单卡片。
核心组件：[IvrMenuDesigner.vue](../../web/ui2/src/components/editors/IvrMenuDesigner.vue)、[IvrMenus.vue](../../web/ui2/src/pages/IvrMenus.vue)。

节点卡片（每个菜单一个）：
- **节点名**（子菜单跳转以此为准，例如 `main` / `sales` / `support` / `operator`）
- **提示音下拉**：显示 WAV 的元信息（`welcome.wav · 8kHz · mono · 16bit`），切换即触发音频预览
- **首次等待（秒）**、**按键间隔（秒）**、**最大重试次数**
- **按键列表**：按键数字 + 动作类型（子菜单 / 转分机 / 挂机 / 语音信箱）+ 动作参数（下拉选子菜单节点、分机号、SIP URI）
- **"+ 按键" / 删除 / 复制 JSON / 删除节点**

UI 截图（生产环境）：

```
┌─ IVR 语音菜单 ─────────────────────────────────────────────┐
│ [租户 ▾] [🔄] [应用到核心] [新建 IVR]                       │
│ [搜索菜单名 / 入口节点]                                     │
│ ┌─ main_menu  入口 main · 4 节点 · T1 ──────────────────┐  │
│ │                                                       │  │
│ │  ● main  ○ sales  ○ support  ○ operator  [语音库]     │  │
│ │  ┌─ main ─────────────────────────────────────────┐  │  │
│ │  │ 提示音: welcome.wav — 8kHz · mono · 16bit     │  │  │
│ │  │ 首次等待 3s   按键间隔 1s   最大重试 3          │  │  │
│ │  │ 按键 1 → 子菜单 sales                          │  │  │
│ │  │ 按键 2 → 子菜单 support                        │  │  │
│ │  │ 按键 9 → 转分机 operator@nsbc.local            │  │  │
│ │  └────────────────────────────────────────────────┘  │  │
│ └───────────────────────────────────────────────────────┘  │
└───────────────────────────────────────────────────────────┘
```

### 1.3 每菜单独立语音库

按钮位置：每个 IVR 编辑栏右上角的"**语音库** N"（N 为当前菜单已上传数量）。

为什么 per-menu？v0.6.2 版本语音文件全局共享，多级菜单同名提示音互相覆盖。v0.7.0 改为：

```
prompts/
  ivr/
    main_menu/
      a1f2b3c4d5e6f701.wav    ← 随机 16hex 存储名
      index.json              ← {"a1f2b3c4d5e6f701":{"display":"welcome.wav"}}
    support_menu/
      b9c8d7e6f5a4b3c2.wav
      index.json
    *.wav                      ← 共享只读（全局回退解析）
```

上传时前端调 `/ivr-prompts/<menu>` POST，后端用 `rand_bytes(8).hex()` 生成存储名，原始文件名只入 `.index.json`，**磁盘上永远不会出现两个 `welcome.wav`**。

---

## 2. Rust Web：IVR Prompts API + DB 种子 + RBAC 白名单

### 2.1 REST 端点

入口：[ivr_prompts.rs](../../web/src/routes/ivr_prompts.rs)，基路径 `/api/ivr-prompts`。

| 方法 | 路径 | 说明 |
|---|---|---|
| GET    | `/ivr-prompts/:menu`                         | 列出该菜单所有提示音（返回 `[{id, display, size_kb}]`） |
| POST   | `/ivr-prompts/:menu`（multipart）            | 上传 → 随机存储名 → 写 `.index.json` |
| PUT    | `/ivr-prompts/:menu/:id`（multipart）        | 替换 |
| DELETE | `/ivr-prompts/:menu/:id`                     | 删除文件 + `.index.json` 条目 |

额外便利路由：
- GET `/ivr-prompts/:menu/:id/play`：`Content-Type: audio/wav` 直接流式返回
- GET `/ivr-prompts/:menu/:id/info`：返回 `{display, size_kb, sample_rate, channels, bits_per_sample}`，前端提示音下拉直接展示这些元信息

### 2.2 DB 种子（首次启动自动）

[schema.rs#L2981-L3053](../../web/src/db/schema.rs#L2981-L3053)：nsbc-web 首次启动检测到 `ivr_menus` 表为空时，自动插入：

```sql
-- 默认 IVR 菜单：main_menu
INSERT INTO ivr_menus (tenant_id, name, enabled, entry_node, nodes_json, ...)
  VALUES (1, 'main_menu', 1, 'main', '[{name:"main",prompt:"ivr/main_menu/welcome.wav",keys:[{digit:"1",action:"sub",target:"sales"},{digit:"2",action:"sub",target:"support"},{digit:"9",action:"transfer",target:"operator"}]},{name:"sales",prompt:"ivr/main_menu/menu_sales.wav",...},...]');

-- 默认拨号规则：3000 → local:ivr
INSERT INTO dialplan_rules (profile, callee_match, target, priority, ...)
  VALUES ('default', '^3000$', '[{"app":"ivr","data":"main_menu"}]', 10, ...);
```

**运维意义**：第一次部署后分机拨 `3000` 直接进 IVR，不需要手工建表。

### 2.3 RBAC 白名单补漏

`/ivr-prompts/*` 在 v0.7.0 初期 403 —— [rbac.rs#L65-L99](../../web/src/middleware/rbac.rs#L65-L99) 未把该路由加入 L1 写白名单，落进 fail-closed 的 L2+step-up 分支。修复：

```rust
// L1 写权限（admin 直接放行，不查 DB）
| "ivr-prompts"                          // POST/PUT/DELETE
// L1 嵌套只读
| "ivr-prompts/"                         // GET /ivr-prompts/:menu
```

---

## 3. C 核心：REFER 盲转 + 看门狗 + 服务端回退

### 3.1 IVR 启动时机：A 腿 200 OK 之后

[app_registry.c#L608-L720](../../src/mod/dialplans/app_registry.c#L608-L720)：dialplan `target: "local:ivr"` 命中 → resolve_cb 返回 `HANDOFF_SILENT` → 上层只对 A 腿回 **200 OK + SDP**，**B 腿不建立**，进入 B2BUA `local_media` 模式（单腿，relay 直接桥到本地 IVR engine）。

### 3.2 REFER 盲转到主叫话机

用户按"转分机"时：

```
IVR engine (app_registry)
  → b2b_transfer_call(call, ua_leg=0, dest="1001", kind=BLIND, ...)
    → b2b_refer_to_ua: 组 REFER 请求 → 主叫话机
      → 202 Accepted + NOTIFY ... wait
      → b2b_refer_fallback_arm(c, B2B_REFER_FALLBACK_MS=2500)   ← 看门狗
```

### 3.3 REFER 回退链（三级容错）

```
主叫话机行为                  → 核心处理
──────────────────────────────────────────────────────
回 405 Method Not Allowed     → CLI_TU 4xx → cancel 看门狗
                               → b2b_transfer_attach_bid 服务端补 B 腿
回 202 Accepted               → cancel 2500ms 看门狗
                               → re-arm 6000ms "post-2xx grace"
2.5s 无任何响应               → 看门狗超时 → 服务端补 B 腿
6s post-2xx 仍未执行 REFER    → 看门狗超时 → 服务端补 B 腿
```

关键常量：[b2bua.h#L934-L937](../../src/include/b2bua.h#L934-L937)

```c
#define B2B_REFER_FALLBACK_MS       2500   /* REFER 发出后的主超时 */
#define B2B_REFER_ACCEPT_GRACE_MS   6000   /* 202 Accepted 后给话机的执行时间 */
```

看门狗实现：[b2bua.c#L3632-L3650](../../src/sip/b2bua.c#L3632-L3650)

```c
void b2b_refer_fallback_arm(b2b_call_t *c, int delay_ms) {
    tw_del(c->core->cfg.tw, &c->refer_fallback_node);
    tw_add(c->core->cfg.tw, &c->refer_fallback_node,
           now_ms() + delay_ms, refer_fallback_expire_cb, c);
    c->refer_fallback_armed = 1;
}
void b2b_refer_fallback_cancel(b2b_call_t *c) {
    tw_del(c->core->cfg.tw, &c->refer_fallback_node);
    c->refer_fallback_armed = 0;
}
```

expire_cb 在 reactor timer 线程触发，锁序：`B2B_CALL_GUARD → call->lock → attach_bid`。

### 3.4 attach_bid：plain extension → 完整 SIP URI

[b2bua.c#L10081-L10132](../../src/sip/b2bua.c#L10081-L10132)：**v0.6.2 的坑**——resolve_cb 要求完整 SIP URI，但 IVR 菜单填的是裸号 `1001`，直接丢给 resolve 返回 rc=-6（NSBC_INVAL）。

v0.7.0 修复：

```c
char target[B2B_HDR_MAX];
if (!strncasecmp(dest, "sip:", 4) || !strncasecmp(dest, "sips:", 5)) {
    snprintf(target, sizeof(target), "%s", dest);   /* 已是完整 URI，原样 */
} else {
    const char *host = co->cfg.local_host[0] ? co->cfg.local_host : "localhost";
    snprintf(target, sizeof(target), "sip:%s@%s", dest, host);  /* 补 realm */
}
int rc = b2b_resolve_dst(co, target, strlen(target), &bd, ruri, sizeof(ruri),
                         to, sizeof(to), &meta);
```

前置条件校验：`leg[0].state == LEG_CONFIRMED && leg[1].state == LEG_IDLE`，避免 IVR 已挂断或 B 腿已存在时误建。

### 3.5 媒体桥接（attach_bid 成功后）

attach_bid 调 `b2b_start_b_leg(c, NULL, bd, ruri, to)` → B 腿建腿 → A 腿 `bridge_confirm` → `MB_RELAY` 桥接（offer_hook 检测到 `e->relay` 存在则强制复用该 relay 端口，不新建）。**IVR 提示音播放自动 stop_on_answer=1**（B 腿 200 OK 接通时 pb_start 停止）。

---

## 4. DTMF 去重：RFC4733 end=1 重传 3 次怎么办

### 4.1 问题来源

RFC4733 规范：端包（end=1）**必须重传至少 3 次**、间隔 ≥ 40ms、duration 固定。v0.6.2 dtmf_rx 对每个 end=1 包都上报事件 → **按一次按键触发 N 次**（2~3 次不等），表现为"按 1 进子菜单 → 立即又按 1 在子菜单里跳回主菜单"。

### 4.2 去重状态机

[dtmf.c#L10-L85](../../src/media/dtmf/dtmf.c#L10-L85)，dtmf_rx_t 新增字段：

```c
struct dtmf_rx {
    int           pt;
    char          cur;          /* 当前按键 */
    uint16_t      cur_dur;      /* 已观测到的最大 duration */
    int           armed;        /* 是否已收到过 end=1（用于识别重传） */
    dtmf_event_t  last;         /* 上一次上报事件（duration_ms 比较基准） */
};
```

逻辑：

```
end=0 → 按键期间
   ├── cur 变化？重置 cur_dur=0, armed=0
   ├── duration > cur_dur → 更新 cur_dur
   └── armed=0，返回 0（不上报）

end=1 → 按键结束
   ├── armed=1 && duration <= last.duration_ms → 返回 0（重传包，丢弃）
   └── 否则 → armed=1，last=*out，返回 1（上报一次）
```

**边界**：duration 是单调递增的（RFC4733 规范），同一按键的 end 重传包 duration **不变**，所以 `duration <= last.duration_ms` 等价于"这是重传"，零误判。

---

## 5. 文件速查

| 模块 | 路径 | 职责 |
|---|---|---|
| IVR 设计器组件 | [IvrMenuDesigner.vue](../../web/ui2/src/components/editors/IvrMenuDesigner.vue) | 节点卡片 + 按键动作编辑器 |
| IVR 菜单页面 | [IvrMenus.vue](../../web/ui2/src/pages/IvrMenus.vue) | 列表 + 路由 + 应用到核心 |
| IVR Prompts API | [ivr_prompts.rs](../../web/src/routes/ivr_prompts.rs) | 上传/列表/试听/删除 + 随机存储名 |
| DB 种子 | [schema.rs#L2981-L3053](../../web/src/db/schema.rs#L2981-L3053) | main_menu + 3000 拨号规则 |
| RBAC 白名单 | [rbac.rs#L65-L99](../../web/src/middleware/rbac.rs#L65-L99) | ivr-prompts L1 写 |
| C 核心 IVR glue | [app_registry.c](../../src/mod/dialplans/app_registry.c) | 128 槽活跃表 + 200ms sweep + REFER 发起 |
| REFER 状态机 | [b2b_xfer.c](../../src/sip/b2b_xfer.c) | refer_to_ua + 入站 REFER |
| 看门狗 + attach_b | [b2bua.c#L3615-L3650](../../src/sip/b2bua.c#L3615-L3650)、[b2bua.c#L10081-L10132](../../src/sip/b2bua.c#L10081-L10132) | 看门狗 arm/cancel/expire + 服务端补 B 腿 |
| 头文件常量 | [b2bua.h#L475-L481](../../src/include/b2bua.h#L475-L481)、[b2bua.h#L934-L937](../../src/include/b2bua.h#L934-L937) | ivr_xfer_dest + refer_fallback_node + 超时常量 |
| DTMF 去重 | [dtmf.c#L10-L85](../../src/media/dtmf/dtmf.c#L10-L85) | RFC4733 end=1 状态机 |
| IVR 启动路由 | [dialplan.c](../../src/mod/dialplans/dialplan.c) | `target: "local:ivr"` 命中 → resolve_cb → HANDOFF_SILENT |
| 前端路由默认 | [static_files.rs](../../web/src/static_files.rs) | `/` → 302 `/ui2/` |

---

## 6. 日志关键字

grep 这些可以快速定位整条 IVR 生命周期：

| 关键字 | 含义 |
|---|---|
| `ivr.*started` / `app_registry.*enter` | IVR engine 启动（A 腿 200 OK 后） |
| `ivr.*REFER → UA` | 发起盲转 |
| `REFER 看门狗 armed 2500ms` | 发出 REFER 后 arm |
| `REFER 看门狗 armed 6000ms` | 202 Accepted 后 re-arm |
| `REFER 看门狗超时` | 看门狗到期 → 回退服务端转接 |
| `attach_b: 服务端转接 dest=... ruri=...` | attach_bid 成功补 B 腿 |
| `attach_b: resolve '1001'` rc=-6 | 裸号补 URI 失败（查 cfg.local_host 是否正确） |
| `dtmf.*event '1'` / `dtmf.*dedup drop` | DTMF 上报 / 去重丢弃 |
| `ivr.*node=main.*play welcome.wav` | 节点放音开始 |
| `ivr.*transfer.*op=operator` | 按键触发转接 |

---

## 7. 部署 checklist

- [ ] `/opt/nsbc/prompts/ivr/main_menu/` 下有 `welcome.wav` / `menu_sales.wav` / `menu_support.wav` / `menu_operator.wav`（PCM 8kHz mono 16bit）
- [ ] `/opt/nsbc/prompts/ivr/main_menu/.index.json` 正确映射存储名 → 原始文件名
- [ ] nsbc-web 启动后自动建表 + 种子 main_menu / 拨号规则 `^3000$` → `local:ivr`
- [ ] nsbcd cfg.local_host 配置正确（plain extension 补 URI 用）
- [ ] `post-dialplan-rules reload`（如果手动配置了规则，也可以通过 UI 的"应用到核心"按钮）

---

## 8. 已知边界

> 已按当前代码（含 v0.7.x 收号管线）重新核对；括号内为证据位置。

| 边界 | 说明 | 影响 / 缓解 |
|---|---|---|
| DTMF 只支持 RFC4733 | `dtmf_rx_on_info()` / `dtmf_rx_on_pcm()` 有实现但**全仓零调用**（dtmf.c、app_registry.c 自注 P0 占位）；INFO 走 b2bua 透传到对端腿（b2bua.c `SIP_M_INFO`），而 IVR 是单腿 local_media 无对端 | 纯 SIP INFO 话机（SIP.js 默认等）在 IVR 里**按键完全无效**，inband 收号也未接线 |
| 字段超长静默截断 | `jstr` 按 `cap-1` 截断且不报错：节点名 31 / 提示音路径 127 / HTTP URL 191 / 转接前缀 15（ivr.h） | 超长名截断后与跳转引用不符 → **断链**、可能与其他长名截断成同名；UI 已加 maxlength + error 校验拦截 |
| 提示音缺失 = 直接挂机 | `ivr_exec_action` 里 PLAY 返回非 OK 即 hangup | 路径写错 / 文件未上传 → 呼入立即挂断；UI 校验给 warn 并注明后果 |
| 语音信箱 action | `voicemail.c` 已编译进 applications，但 `vm_create()` 无任何调用，模块从未实例化 | `voicemail` 动作实际是：arg 非空按 transfer 转接、arg 空走挂机 |
| 转接看门狗幂等 | `attach_bid` 前置校验 `leg[1].state != LEG_IDLE` → 返回 **NSBC_NOENT** + WARN `state not ready`（不是 `LEG_CONFIRMED`）；二次按键因 `call->ivr_sess` 已摘直接 NOENT | 安全、不会重复建 B 腿；日志有 WARN |
| IVR 活跃表 128 上限 | `IVR_GLUE_MAX=128`；表满时拒绝本条 IVR（`APP_RC_FAILED`），不再静默悬挂 | 第 129 路并发呼入被拒绝。此前版本只打 WARN，主叫听静音且超时不触发（已修） |
| 收号 HTTP 并发 8 | `IVR_HTTP_JOBS=8` + **单 worker 线程**（app_registry.c），队列满立即兜底 | 8 路以上同时查询 → 静默降级为转接 / 挂机 |
| 手写 HTTP 客户端 | HTTP/1.0 GET、原始响应缓冲 2KB、无 chunked / gzip 解码 | 后端返回 `Transfer-Encoding: chunked` 会解析失败 → 走兜底 |
| `.index.json` 一致性 | 已改为临时文件 + `rename` 原子写 + 进程内互斥；解析失败会 warn 并按空索引处理 | 单实例并发上传不再丢映射；多进程部署仍需文件锁 |
| 跨租户同名菜单 | tenant 取自 chan_var `tenant_id`，取不到传空串；`ivr_profile_find` 在 tenant 为空时返回**第一个同名** profile | 拨号规则未写入 tenant 时，可能命中其他租户的同名菜单 |
| 录音与 IVR | 配置键是 `recording.enabled` / `recording.policy`（默认 `manual`，即不自动录音）；不存在 `recording_enabled` | 默认不会自动挂录音；`policy=always` 或拨号规则带 record 时才需验证与单腿 IVR 的冲突 |

