# ui2 运行时行为对账闸

**目的**：给「ui2 完整覆盖旧 UI 的全部前端能力」这个主张提供**可复现的运行时证据**，
而不是靠读源码或凭印象判断。

旧版是纯静态 UI（`web/static/`），ui2 是构建式前端（`web/ui2/`）。静态对账能查字段名、
查组件是否移植，但查不出「渲染条件」「实际文案」「取错后端字段名 ⇒ 卡片渲染成 0/—」
这类只有跑起来才暴露的问题 —— 本工具就是补这个盲区的。

## 怎么跑

前置：

1. 容器已起，两版 UI 都在 `http://127.0.0.1:18443` 上（旧版 `/index.html`，新版 `/ui2/`）
2. Chrome 开 `--remote-debugging-port=9334`，且该窗口已登录管理台

```bash
bash scripts/ui2-parity/run-all.sh            # 输出到 .local/parity/
```

单个维度也可以单独跑：

```bash
node scripts/ui2-parity/collect.mjs scripts/ui2-parity/probes/fingerprint.js \
     "realtime channels cdrs" .local/parity/fp-old.jsonl old
node scripts/ui2-parity/diff/fingerprint.mjs .local/parity/fp-old.jsonl .local/parity/fp-new.jsonl
```

环境变量：`CDP_HTTP`（默认 `http://127.0.0.1:9334`）、`BASE_OLD`、`BASE_NEW`。

## 四个维度

| 维度 | 探针 | 比什么 | 补的是哪个盲区 |
|---|---|---|---|
| `fp` | `probes/fingerprint.js` | 标题/按钮/表头/标签/选项/占位符/链接/图标 | 渲染条件、实际文案、图标是否真渲染出来 |
| `tbl` | `probes/table.js` | 表格列头 + 行签名集合 | **数据级**：ui2 取错后端字段名 ⇒ 单元格渲染成空/— |
| `form` | `probes/form.js` | 表单控件（类型/取值/必填/范围） | 编辑弹窗的字段与约束是否与旧版一致 |
| `stat` | `probes/stat.js` | 统计区叶子文本（含数值） | 其它三个维度都把纯数字当易变值过滤掉了；<br>取错字段名时统计卡会变成 0/— 而这里能看出来 |

## 两个关键设计

**1. 采集必须走 CDP 直连，不能用 `agent-browser open/eval`。**
本 UI 常驻 SSE 长连接（`/calls/stream`），浏览器永远等不到「网络空闲」，
`agent-browser` 的 `open`/`eval` 每次都硬等 23s~36s 到超时（58 次抓取 = 20 分钟以上）。
`collect.mjs` 用 Node 内置 WebSocket 直连 CDP，一次建连、全程毫秒级往返，
每版只整页加载 1 次，之后纯 SPA 内换路由（旧版 `location.hash` / 新版 `history.pushState`）。
实测：**0.95s/次**，提速 25 倍以上。

**2. 比对要做「等价归一」。**
旧版有些文案是硬编码英文（没走 `t()`），但旧词典里其实有对应中文；ui2 走了 `t()`
⇒ 渲染成中文 ⇒ 纯文本比对会把它们误判成「旧版有 ui2 无」。
`build-legacy-dict.mjs` 从 `web/static/js/lang-zh.js` 生成 `legacy-dict.json`，
规则是：**若 ui2 的文本 Y 恰好等于旧词典里 X 的译文，则 X ≡ Y（能力等价，不算差异）**。

## 判定口径

- `fp` 维度报出的「旧版有 ui2 无」= **能力缺口**，需要修
- `fp` 维度报出的「ui2 额外」通常无害（如 ui2 多了独立软电话页入口），但要看一眼
- `tbl/form/stat` 报出的差异 = **行为不等价**，需要逐条查
- 采集时若某行指纹为空，说明该页在该版本没渲染出来 —— 先排除「路由不存在」
  （例如 `/routes` 只有 ui2 有，旧版会落兜底页），再判定为缺口

## 目录

```
scripts/ui2-parity/
  run-all.sh              编排：建词典 → 采 4 维 → 比 4 维
  collect.mjs             CDP 直连采集器
  build-legacy-dict.mjs   旧版词典 → legacy-dict.json（等价归一依据）
  probes/{fingerprint,table,form,stat}.js
  diff/{fingerprint,table,form,stat}.mjs
```
