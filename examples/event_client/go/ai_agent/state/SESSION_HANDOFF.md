# NSBC AI Agent — Session Handoff

> Generated: 2026-12-04 | **2 commits** | Base: `7dcd3e5`

---

## 0. 最新 commit（本轮 admin workspace + SSE）

```
commit 7dcd3e5 feat(ai_agent): professional admin workspace with 7 design tools + SSE live observe
 5 files changed, 2840 insertions(+), 413 deletions(-)
 create mode 100644 examples/event_client/go/ai_agent/internal/admin/observe.go
  modify internal/pg/crud.go (+103 DisplayName)
  modify internal/admin/admin.go (+22 query param auth + SSE route)
  modify internal/admin/crud-ui/index.html (+2677 7 designers)
  modify cmd/agent/main.go (+11 InitObserveBus before NewRouter)

commit 369827f feat(ai_agent): add admin DB console with generic CRUD for 51 tables
 9 files changed, 1987 insertions(+), 210 deletions(-)
 create internal/admin/crud.go — registerDBRoutes[T] generic
 create internal/admin/crud-ui/index.html — Alpine + Tailwind SPA v1
  modify internal/pg/crud.go — Repo[T] + 51 tables module grouping
  modify internal/admin/admin.go — schema API + route_path
  modify cmd/agent/main.go — admin server mount
  modify internal/pg/models.go / pg.go / badcase_repo.go — generic adapt
  modify internal/tenant/tenant_manager.go + acme.yaml — init adjust
```

---

## 1. 交付全景图

```
admin workspace (7 professional designers)
├── 🎯 scenarioDesigner      — 4 tabs, visual flow strip: 开场→默认技能→意图路由→安全兜底→结束
├── 💬 skillsDesigner       — 4 tabs, System Prompt editor, tag trigger words, confidence slider
├── 🛡️ safetyDesigner       — 2 tabs, 8 boundary types, live trigger preview test dialog
├── 👂 observeDesigner ⚡SSE — real-time EventSource, timeline bubbles, LIVE indicator
├── 📞 campaignDesigner     — 3 tabs, 5 KPI cards, progress bar, start/pause
├── 👥 contactDesigner      — gradient avatar, A/B/C/D intent grade, source tags
├── 📚 kbDesigner RAG       — 4 metric cards, embedding model, index status, reindex
└── 📋 generic CRUD (44 tables fallback)

SSE real-time data source
├── ObserveBus — in-process pub/sub, per-subscriber channel buffer 64
├── DBPoller — 3s interval, max 200 rows/cycle, seed MAX(event_id) on startup
├── SSE endpoint — GET /admin/v1/stream/observe?tenant=&token= (query param auth fallback)
├── Events — hello, agent_session_events, agent_sessions
└── Heartbeat — 15s ": keepalive\n\n" for nginx compatibility
```

---

## 2. 关键踩坑（必须记住）

| # | Pitfall | Root Cause | Fix |
|---|---------|------------|-----|
| 1 | **InitObserveBus 顺序** | 写在 NewRouter 之后 → GlobalObserveBus() nil → SSE handler skipped (WARN log visible) | **InitObserveBus(pool) MUST run BEFORE NewRouter()** |
| 2 | **EventSource 无 Authorization header** | Browser EventSource API 不允许 custom header → AuthMiddleware 只查 header → SSE 401 | AuthMiddleware add `?token=xxx` query param fallback |
| 3 | **Alpine.$persist 是 Alpine 2 API** | Alpine 3 CDN 没有 → Alpine 初始化抛 TypeError → 所有 Alpine.data() registrations interrupted → 所有 fields undefined | Delete persist plugin CDN, use native localStorage |
| 4 | **route_path vs table_name** | `agent_session_events` (underscore) 不能拼 URL → backend routes use `agent-session-events` (kebab) | schema API emits `route_path: strings.ReplaceAll(name, "_", "-")` |
| 5 | **DB Poller 不依赖谁写 DB** | session.Session 当前不写 agent_session_events 表 → poller 兜底 | **Design correct** — works regardless of writer |
| 6 | **scope 对齐** | HTML 重构拆栏时 login 组件字段 `userInfo` 没同步到 app 组件 → Alpine ReferenceError | 所有 scope fields self-consistent |

---

## 3. 远端部署

```bash
SSH: 10.0.0.80:22322  root / Nway@2025

# Restart (everything in one script)
bash /tmp/restart.sh
# → pkill -9 agent; go build; setsid agent > /tmp/ai_agent.log; ss -lntp | grep :8080

Admin: http://10.0.0.80:8080/  admin / admin123

# SSE health check
curl -s -m 5 -N "http://10.0.0.80:8080/admin/v1/stream/observe?tenant=acme&token=xxx"
# → event: hello
#   data: {"status":"connected","subscribe":1,...}
```

---

## 4. 文件清单（7 个 designer 涉及的全部文件）

### 新建
- `internal/pg/crud.go` — Repo[T] 泛型 + 51 表 DisplayName + Module 分组
- `internal/admin/crud.go` — registerDBRoutes[T] 6 endpoints auto-generate
- `internal/admin/observe.go` — ObserveBus + DBPoller + SSE Handler (440 行)
- `internal/admin/crud-ui/index.html` — Alpine + Tailwind SPA, 2800 行

### 修改
- `internal/admin/admin.go` — schema API + query param auth + SSE route register
- `cmd/agent/main.go` — InitObserveBus + Start(ctx) goroutine
- `state/state.json` — progress update
- `state/handoff.md` — Section 9 new chapter (this session)

---

## 5. 会话 Session 未写 DB 的现状

**当前**：`session.Session.RunTurn()` 只调 LLM，不写 `agent_session_events` 表。观察台靠 DB Poller 兜底（3s 延迟）。

**后续**：如果要主动推事件，在 `RunTurn()` 关键节点调 `ObserveBus.Broadcast()` — 跳过 3s poller 等。

---

## 6. 未完成（按优先级）

1. Session.RunTurn() 完整串 SkillRouter + BoundaryChecker + LLM + TTS
2. 真实 Provider（nasr-client/ntts-client TCP 协议）
3. nsbc-web ai-request-dial HTTP 调用
4. Session 内部写 agent_session_events 表（主动推 SSE）
5. Badcase 学习闭环
6. Grafana 看板配置
7. 单元测试

---

## 7. 验证 checklist（接手时快速确认）

- [ ] `go build ./ai_agent/...` exit 0
- [ ] `ss -lntp | grep :8080` 有 LISTEN
- [ ] `curl http://10.0.0.80:8080/health` → 200
- [ ] `curl -N -m 3 .../stream/observe?token=xxx` → event: hello
- [ ] `admin.go` 日志有 `SSE observe handler registered`
- [ ] `admin.go` 日志有 `ObserveBus started`
- [ ] 浏览器 Ctrl+Shift+R 强刷 → 登录 → 左侧菜单 → 会话对话 → 对话会话 → 右上 ✅ LIVE 绿灯
- [ ] 左侧菜单 → 对话场景 → 能看到 4 Tab 流程设计器
