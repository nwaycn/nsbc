# 文档编写规范（SKILL）

> 所有新增或重写的 Markdown 文档必须包含 YAML frontmatter，以便同时用于 GitHub 展示与官方网站（nsbc.opensips.net.cn）渲染。

---

## 1. Frontmatter 模板

每个 `.md` 文件头部必须包含以下 frontmatter，用 `---` 包裹：

```yaml
---
title: WebRTC 与 SIP 互通
title_en: WebRTC ↔ SIP interoperability
order: 40
date: 2026-11-16
summary: WSS 信令、DTLS-SRTP 终结、ICE 与编解码转换的关键配置与自测清单。
summary_en: Key configuration and a self-test checklist for WSS signaling, DTLS-SRTP termination, ICE and codec conversion.
tags: WebRTC, 互通
tags_en: WebRTC, interoperability
---
```

## 2. 字段说明

| 字段 | 必填 | 类型 | 说明 |
|------|------|------|------|
| `title` | ✅ | string | 中文标题（网站侧边栏 + 浏览器 Tab） |
| `title_en` | ✅ | string | 英文标题（双语版网站使用） |
| `order` | ✅ | integer | 网站侧边栏排序权重；数字越小越靠前 |
| `date` | ✅ | `YYYY-MM-DD` | 文档编写/最近一次实质性更新日期 |
| `summary` | ✅ | string | 中文摘要（≤120 字，用于搜索和卡片列表） |
| `summary_en` | ✅ | string | 英文摘要（对应 summary 的英文翻译） |
| `tags` | ⚠️ | comma-separated | 中文标签；多个用逗号分隔 |
| `tags_en` | ⚠️ | comma-separated | 英文标签；与 tags 一一对应 |

**⚠️ 为 7 月内的新文档加"必填"；更早的历史文档暂不强求 tags/tags_en**。

## 3. order 取值参考

| 文档类型 | order 范围 | 示例 |
|----------|-----------|------|
| README / 快速上手 | 10–19 | `order: 10` · `order: 15` |
| 架构 / 设计文档 | 20–39 | `order: 20` · `order: 30` |
| 功能专题（WebRTC / AI / ACD …） | 40–79 | `order: 40` · `order: 50` |
| Cookbook / 操作手册 | 80–89 | `order: 80` |
| 版本升级 / Release Notes | 90–99 | `order: 90` |
| Stress / 测试 | 100–109 | `order: 100` |
| 内部审计 / Review | 110+ | `order: 110` |

同一类型内部按字母或发布日期递增。

## 4. 目录约定

| 目录 | frontmatter 要求 |
|------|-----------------|
| `docs/*.md` | **全部必须** |
| `docs/v0.6.2/*.md` | **全部必须**，date 取版本发布日或文档编写日 |
| `docs/wechat/*.md` | 必须（公众号文章同步到官网） |
| `docs/stress/**/*.md` | 必须 |
| `docs/updates/*.md` | 必须 |

## 5. 示例：v0.6.2 Cookbook

```yaml
---
title: NSBC Cookbook — v0.6.2
title_en: NSBC Cookbook v0.6.2 — Operation Manual
order: 80
date: 2026-11-21
summary: AI 语音对话、ACD 队列、IVR 菜单、分机管理、Web↔Core UDS、Dialplan 与 Control Socket 完整操作手册。
summary_en: Complete operation manual covering AI voice dialog, ACD queues, IVR menus, extension management, Web↔Core UDS, dialplan and control socket.
tags: NSBC, Cookbook, AI, ACD, IVR, Dialplan
tags_en: NSBC, Cookbook, AI Dialog, ACD Queue, IVR Menu, Dialplan
---
```

## 6. 检查清单（写文档时自问）

- [ ] frontmatter 是否在文件最顶部、两个 `---` 之间？
- [ ] 中/英字段是否配对齐全？
- [ ] `order` 是否与同目录其他文档协调？
- [ ] `date` 是否是今天（新文档）或最近一次实质性改动日？
- [ ] `summary` ≤ 120 字？`summary_en` 是否是等价翻译？
- [ ] `tags` / `tags_en` 是否一一对应？
- [ ] 正文首行是否仍是 `# 标题`（不要把 frontmatter 当标题）？

---

## 7. 切记：
一定要注意类似于大于号、小于号等特殊字符，避免在 frontmatter 中使用。



## 8. 生成时中文和英文都要有，类似于以下：

我们的 quickstart.md的规则


## 9. Mermaid 图表硬性约束（mermaid 10.9.x）

官网用 mermaid 渲染 ```mermaid 块，以下写法会直接报 `Syntax error in text`：

| 禁止 | 正确写法 |
|------|----------|
| 节点标签里裸写括号 `A[fn(x)]`、边标签里裸写括号 `A -->\|fn(x)\| B` | 加双引号：`A["fn(x)"]`、`A -->\|"fn(x)"\| B` — label 含 `(` `)` `{` `}` `[` `]` `\|` 一律引号包裹 |
| 用 `<-->` `<-.->` 等带 `<` 的箭头（站点的 markdown 流水线会把 `<...>` 当 HTML 吃掉，mermaid 收到残缺文本） | 拆成两条有向边：`A -->\|"x"\| B` + `B -->\|"y"\| A` |
| `sequenceDiagram` 消息文本里出现 `;`（如 SIP `Contact: ...;expires=3600`），分号会被当作语句结束 | 用空格/逗号代替：`Contact: ... expires=3600` |
| `graph`/`flowchart` 的边指向 subgraph 名 `A --> MySubgraph` | 指向 subgraph 内部节点 `A --> InnerNode` |
| `stateDiagram` 里用 `subgraph X["..."] ... end` | 用复合状态 `state "..." as X { ... }` |
| 边标签里写 `<br/>` `A -->\|"a<br/>b"\| B` | 边标签用单行纯文本；`<br/>` 只能出现在节点标签 |
| 链式边带标签 `A -->\|"x"\| B --> C` | 拆成两行：`A -->\|"x"\| B` + `B --> C` |
| 边标签里非 ASCII 符号 `↔` `→` | 换 ASCII：`<->`、`->`、`plain-RTP` |

>> 提交前自查：每个 mermaid 块都应能在 mermaid 10.9.8 下 `mermaid.parse()` 通过。

**本规范生效日期：2026-11-21**。此后所有新增 / 重写的文档必须遵守。

---

## 10. 当前版本功能快照（v0.7.2，2026-12-22）

> 本节是写文档时的能力基准。功能专题 / Cookbook / Release Notes 引用以下能力时
> 以此为准；版本升级后同步刷新本节。只描述当前具备的能力，不记录开发过程。

### 10.1 会议引擎

- 音频：单 20ms 引擎线程遍历所有房间，混音最多 32 方；媒体快路径零 malloc/free。
- 视频三种模式：SFU 转发、发言人 floor、MCU 多画面合屏（最多 9 格）。
- 房间类型 voice / sfu / mcu 运行时可切换，不挂断、不重协商 SDP；MCU 由 FFmpeg
  可用性门控（`conf_engine_video_caps` 返回 `CONF_VIDEO_CAP_SFU` / `CONF_VIDEO_CAP_MCU`）。
- MCU 容量按布局格数计算（speaker=1、1+5=6、grid-2x2=4、grid-3x3=9）；视频成员
  超过格数时房间以 SFU 运行，`conf_engine_set_video_ex` 通过 `eff` 回传实际生效类型。
- 发言人布局跟随当前 floor：主讲人占第一格，不会被格数上限截断。
- Web/UI 展示房间的 `layout` 与 `mcu_cap`，并在超容量时禁用 MCU 选项。

主要 API：`conf_engine_attach` / `conf_engine_detach` / `conf_engine_video_in` /
`conf_engine_set_video_ex` / `conf_engine_mcu_capacity`。

### 10.2 WebRTC ↔ SIP

- 所有 WebRTC 腿（含会议 `local_media` 腿）在 nsbcd 内终结 DTLS-SRTP，与 SIP 腿
  一样桥接为明文 RTP。
- ICE answer 同时广告 host `local_ip` 与 `external_rtp_ip` 候选，NAT 后的浏览器可连通。
- 每腿 SSRC 由确定性公式推导，answer SDP 与出向 RTP 使用同一组值：

```
audio  l->ssrc  = 0x434F4E46 ^ call_key
video  l->vssrc = l->ssrc ^ 0x56564F31
```

- WebRTC 判定：SDP 使用 UDP/TLS + fingerprint + ice-ufrag。

### 10.3 IVR

- 树形多级菜单 + 分机数字收集。
- collect-finish 管线：提示音、回铃音、HTTP 查询（HTTP/HTTPS）、失败转移。
- 数字收集后支持 webhook 通知。
- 可视化编辑器：流程画布 + 自动布局、搜索、子树复制、JSON 导入导出、内联 prompt
  预览、undo/redo、未保存守卫。
- 字段长度（节点名、clips、URL）与 core 限制一致。

### 10.4 关键数据结构 / 硬上限

| 常量 | 值 | 位置 |
|------|-----|------|
| `CE_LEG_PER_ROOM` | `MIX_MAX_MEMBERS` = 32 | `conf_engine.c` |
| `CE_MCU_W` / `H` / `FPS` | 640 / 360 / 30 | `conf_engine.c` |
| `VIDEO_MIX_MAX` | 9（MCU 单帧格数上限） | `video_mixer.h` |
| `MIX_MAX_MEMBERS` | 32 | `mixer.h` |

### 10.5 部署 / 验证清单

```bash
./configure 2>&1 | grep -i ffmpeg     # MCU 需要 FFmpeg 6.x
make -j$(nproc)

grep -E "auto downgrade mcu|config synced" logs/nsbcd.log
grep -E "mcu fwd slot=.*ssrc=" logs/nsbcd.log
```

验证用例：
1. grid-2x2 房间中视频成员超过格数 → 以 SFU 运行并打印降级 WARN；
2. 切 speaker 布局 → MCU 保持生效且画面跟随发言人；
3. WebRTC 浏览器经 WSS 入会 → 音视频双向通。

### 10.6 工程约束

- 媒体热路径零 malloc/free；
- C 核心不链接 FFmpeg，仅 `mod_av.so` 依赖；
- MCU 不可用或容量超限时 WARN 并回传实际生效类型，不静默降级。
