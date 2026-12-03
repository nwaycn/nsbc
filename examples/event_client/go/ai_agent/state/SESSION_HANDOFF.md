# NSBC AI Agent — Session Handoff

> Generated: 2026-12-03 | Base commit: `b8fd5e4` (46 files, +15449 LOC)

---

## 1. 代码已交付（ squash 成 1 个 commit）

```
commit b8fd5e4 feat(ai_agent): 商业版 AI Agent 完整实现 — 多租户 RBAC 六层收敛 外呼 Campaign Badcase 闭环
 parent: 6bac16e fix(b2bua): move INFO_DIAG inside call_lock to close data race

git branch backup/ai-agent-14   ← 原 14 个 commit 备份（可还原）
```

**目录结构**（全部在 `examples/event_client/go/`）：
```
ai_agent/
  cmd/agent/main.go           入口（脚手架 + 依赖注入 + Daemon 启动 + Admin API）
  docs/                       requirements / architecture / skill-design / admin-auth / boundary-checker / line-config
  internal/
    auth/       JWT HS256 + bcrypt + RBAC + tenant fail-closed
    admin/      Gin AuthMiddleware + TenantMiddleware + 30+ CRUD + 3 badcase 端点
    boundary/   六层防线 + BoundaryChecker + llmAudit/llmClassify factory + trie
    campaign/   CampaignScheduler + DialFn + DNCInterface + RunLoop SKIP LOCKED
    daemon/     SseGateway + ApiClient + wsTransport (RFC6455 + 心跳)
    intent/     SkillRouter (关键词 + LLM fallback) + NegativeWord
    linegroup/  CarrierRouter regex + LineGroupManager semaphore
    metrics/    promauto 9 metric families
    pg/         pgxpool DDL 11 表 + UserRepo + NumberRepo + DNCRepo + BadcaseRepo
    provider/   ProviderPool + gobreaker + nway ASR/TTS TCP
    session/    FSM 6 状态 + Run VAD ticker + executeBoundaryAction + BadcaseCollector
    skill/      SkillEngine + ScenarioConfig
    tenant/     TenantManager + YamlStore + viper OnConfigChange 热更新
  state/        handoff.md + state.json
config/tenants/acme.yaml      示例 YAML 完整字段
grafana/
  ai-agent-dashboard.json     14 panel v10 dashboard
  prometheus-rules.yml        13 alerts, 5 groups
go.mod / go.sum              +64 mod, +153 sum
```

**质量闸门全绿**：
```
go build ./ai_agent/...  EXIT 0
go vet ./ai_agent/...    EXIT 0 (zero warning)
go test ./ai_agent/...   EXIT 0 (boundary 21, intent 10, campaign 12 sub-cases)
```

---

## 2. 端到端架构

```
nsbc-web /ext/v1/events/stream (SSE Bearer <api_token>)
  │
  ├─ CALL_ANSWERED → SseGateway → RouteTenant(orig/to regex) → BuildSessionDeps
  │                                  ↓
  │                          NewSession(ctx, sessCtx, deps)
  │                                  ↓
  │                          Session.Run() goroutine
  │                            ├─ playGreeting() → TTS → OutAudio → WS → C 侧播放
  │                            ├─ vadTicker 100ms → apiClient.VadState(callID) → C 侧 ai-vad-state
  │                            │   sentenceActive=true → sentenceBuf 累积 PCM16_LE 8kHz
  │                            │   静音 400ms grace → flushAndRecognize("vad-grace")
  │                            │   aSpeech + aRMS>=24 → barge-in → speak 提前 return
  │                            │
  │                            └─ flushAndRecognize → ASRRecognize → RunTurn(transcript)
  │                                 ├─ Step1 SkillRouter.Route() → skillID + confidence
  │                                 ├─ Step2 SystemPrompt(skill)
  │                                 ├─ Step3 LLMChat(ProviderPool)
  │                                 ├─ Step4 BoundaryChecker.Check() ← 六层防线
  │                                 │   防线1 BlockedPhrase regex (reply/transcript/both)
  │                                 │   防线2 LowConfidence
  │                                 │   防线2.5 LLM Audit (factory)
  │                                 │   防线3 Promise pattern regex
  │                                 │   防线4 Knowledge gate + RAG guard
  │                                 │   防线5 Prohibited topics Trie scan
  │                                 │   防线5b LLM Audit 兜底
  │                                 │   防线6 Skill overflow (trigger_words + LLM classify)
  │                                 ├─ Step5 async BadcaseCollector goroutine → pg.SaveBoundaryEvent
  │                                 └─ Step6 executeBoundaryAction
  │                                      continue → speak(reply) → TTS → WS
  │                                      transfer → apiClient.Transfer → ai-request-transfer
  │                                      reject/fallback → speak(SafeText)
  │
  └─ CALL_END → Session.Close → apiClient.SetProducer(0) → WS close

外呼 Campaign:
  Admin POST /campaigns/:cid/start → CampaignScheduler.Start(ctx, cfg)
  1s ticker → FetchPending SKIP LOCKED → MarkDialing → dialOne
    → IsDNC (pg dnc_records) → PickRouteGroup → apiClient.Originate
    → nsbc-web /ext/v1/originate → nsbc kernel → INVITE → 同上 CALL_ANSWERED 链路

Badcase 闭环:
  RunTurn → Boundary not passed → goroutine SaveBoundaryEvent
  Admin GET /badcases?since=24h → AggregateByType (GROUP BY boundary_type+action)
  Admin POST /badcases/suggest → LLMChat 生成 JSON suggestions
  Admin POST /badcases/approve → SaveTenantConfig → atomic rename yaml → viper 热更新
```

---

## 3. Provider 协议细节（从简易版搬过来的，DO NOT change）

```
nway-asr TCP: 127.0.0.1:8089
  → [4B_LE sample_count] + [PCM16_LE 16kHz mono]  (必须 upsample 8k→16k)
  ← [4B_LE text_len] + [UTF-8 transcript]

nway-tts TCP: 127.0.0.1:8090
  → [4B_LE text_len] + [UTF-8 text]
  ← 循环包: 0x01 HEAD 4B sample_rate | 0x02 DATA 4B plen + PCM16_LE | 0x03 END | 0xFF ERR
  必须 downsample 16k→8k (C 侧 format=1 期望 8kHz)
```

---

## 4. Pending: 10.0.0.80 Debian 12 部署（未完成）

**服务器信息**:
- IP: 10.0.0.80:22322 (SSH, root / Nway@2025)
- 已有 nsbc 核心 v3.8.0 跑在 /home/github/nsbc
- PostgreSQL: username=postgres, password=Nway2017 (应该跑在 5432)

**网络**:
- `Test-NetConnection 10.0.0.80:22322 → True` (TCP 可达)
- `Test-NetConnection 10.0.0.80:22 → False` (22 refused)
- Windows 自带 ssh.exe 无 sshpass/plink，无法自动化密码登录
- **需要先手动连一次建立 trust**: ssh -p 22322 root@10.0.0.80

**部署步骤（下次会话执行）**:
```powershell
# 1. 先手动 SSH 一次接受 host key + 验证 Go/pg
ssh -p 22322 root@10.0.0.80

# 2. 本地 rsync/scp 同步
scp -P 22322 -r examples/event_client/go root@10.0.0.80:/home/github/nsbc/examples/event_client/go

# 3. 远程编译
ssh -p 22322 root@10.0.0.80
  cd /home/github/nsbc/examples/event_client/go
  go mod tidy
  go build ./ai_agent/...

# 4. PostgreSQL 建库 + DDL
# （先装 pgvector: apt-get install postgresql-15-pgvector）
sudo -u postgres psql -c "CREATE DATABASE nsbc_agent;"
sudo -u postgres psql -d nsbc_agent -c "CREATE EXTENSION IF NOT EXISTS vector; CREATE EXTENSION IF NOT EXISTS pgcrypto;"
# pg.go DDL 在 Init() 里自动执行

# 5. 启动 Agent
./ai_agent/cmd/agent/agent \
  --pg-dsn "postgresql://postgres:Nway2017@127.0.0.1:5432/nsbc_agent?sslmode=disable" \
  --nsbc-api-base https://127.0.0.1:443 \
  --nsbc-api-token <从 nsbc-web 拿 ext_api_key> \
  --asr nway --asr-addr 127.0.0.1:8089 \
  --tts nway --tts-addr 127.0.0.1:8090 \
  --jwt-secret "changeme-xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx" \
  --http-listen :8080
```

**风险点**:
- Debian 12 自带 Go 可能是 1.19，需要 `apt install golang-1.22` 或 `curl https://go.dev/dl/go1.22.linux-amd64.tar.gz | tar -C /usr/local`
- pgvector 在 Debian 12 postgresql-15 需要额外 apt 源
- nsbc-web API URL: 如果和 nsbcd 同机跑，可能是 https://127.0.0.1:443 或 http://127.0.0.1:8080
- nway ASR/TTS 服务 8089/8090 是否已在运行？

---

## 5. 关键设计约束（DO NOT change）

1. **模块路径**: `event_client` （定义在 `examples/event_client/go/go.mod`）
2. **租户→依赖注入**: 每个 tenant 独立 SkillRouter + BoundaryChecker + SafetyConfig（热更新）
3. **RunTurn Badcase 收集**: `context.Background()` + goroutine — session ctx cancel 不阻塞 DB 写
4. **SKIP LOCKED**: Campaign runLoop 分布式安全，多 scheduler 实例同表无冲突
5. **LineGroup 四层硬控**: trunk.max_channels (nsbc C) → linegroup semaphore → campaign semaphore → tenant max_concurrent
6. **YAML 原子写**: `.tmp → os.Rename` 同一 filesystem — 崩溃不丢配置
7. **ProviderPool**: gobreaker 熔断，OPEN>30s critical 告警

---

## 6. 常用命令

```powershell
# Build + vet + test
cd examples/event_client/go
go build ./ai_agent/...      # BUILD_EXIT=0
go vet ./ai_agent/...        # VET_EXIT=0
go test ./ai_agent/... -v    # TEST_EXIT=0 (boundary 21, intent 10, campaign 12)

# 启动（mock provider，Admin API only）
go run ./ai_agent/cmd/agent --jwt-secret "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"

# Admin API smoke test
curl -X POST http://localhost:8080/admin/v1/auth/login -H "Content-Type: application/json" -d "{\"username\":\"admin\",\"password\":\"changeme\"}"
curl http://localhost:8080/health
curl http://localhost:8080/health/detailed

# 还原 14 个 commit
git reset --hard backup/ai-agent-14
```

---

## 7. 下一会话优先做

1. **部署 10.0.0.80**: SSH trust → rsync → build → pg init → agent 启动 → 冒烟测试
2. **nsbc-web ext_api_key**: Admin API 登录后哪里拿？可能要先在数据库 `nsbc_web.users` 表里配好 admin user
3. **nway ASR/TTS**: 8089/8090 服务是否已在 10.0.0.80 上运行？简易版 main.go 用的 `10.0.0.80:8089`，但现在代码默认 `127.0.0.1:8089`（因为 10.0.0.80 上 ASR 应该也跑本机）
