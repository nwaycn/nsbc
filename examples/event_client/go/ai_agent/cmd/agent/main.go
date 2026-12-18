// Command agent — 商业版 AI Agent 入口。
//
// 用法:
//
//	go run ./cmd/agent \
//	    --pg-dsn "postgresql://user:pass@host:5432/nsbc_agent?sslmode=disable" \
//	    --jwt-secret "$(openssl rand -hex 32)" \
//	    --config-dir ./config/tenants \
//	    --http-listen ":8080" \
//	    --nsbc-api-base https://nsbc-web.local:443 \
//	    --nsbc-api-token <ext_key> \
//	    --asr nway --asr-addr localhost:8888 \
//	    --llm mock --tts nway --tts-addr localhost:9999
//
// 启动后:
//  1. Init PostgreSQL (DDL + pgvector)
//  2. TenantManager 加载租户配置
//  3. ProviderPool 注册 ASR/LLM/TTS
//  4. SessionManager 启动 SSE 订阅
//  5. Admin API Gin 监听 :8080
//
// 配置热更新: YAML 文件 → viper.OnConfigChange → atomic.Value 替换 → Next call 生效
package main

import (
	"context"
	"flag"
	"fmt"
	"log/slog"
	"net/http"
	"os"
	"os/signal"
	"path/filepath"
	"regexp"
	"strings"
	"syscall"
	"time"

	"event_client/ai_agent/internal/admin"
	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/boundary"
	"event_client/ai_agent/internal/campaign"
	"event_client/ai_agent/internal/daemon"
	"event_client/ai_agent/internal/intent"
	"event_client/ai_agent/internal/linegroup"
	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/provider"
	"event_client/ai_agent/internal/session"
	"event_client/ai_agent/internal/skill"
	"event_client/ai_agent/internal/tenant"

	"github.com/spf13/viper"
)

func main() {
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	// 信号处理
	sigCh := make(chan os.Signal, 1)
	signal.Notify(sigCh, syscall.SIGINT, syscall.SIGTERM)
	go func() {
		<-sigCh
		slog.Info("shutdown signal received")
		cancel()
	}()

	// =========================================================================
	// Flags（仅保留最核心的，其余走 yaml）
	// 优先级: flag > AGENT_CONFIG env 指定的文件 > exe 同目录 agent.yaml > 代码默认值
	// =========================================================================
	pgDSN := flag.String("pg-dsn", env("AGENT_PG_DSN", "postgresql://localhost:5432/nsbc_agent?sslmode=disable"), "PostgreSQL DSN")
	jwtSecret := flag.String("jwt-secret", os.Getenv("AGENT_JWT_SECRET"), "JWT signing secret (>=32 bytes)")
	configDir := flag.String("config-dir", "./config/tenants", "tenant yaml config dir")
	httpListen := flag.String("http-listen", ":8080", "Admin API listen address")
	nsbcAPIBase := flag.String("nsbc-api-base", "https://127.0.0.1:443", "nsbc-web API base")
	nsbcAPIToken := flag.String("nsbc-api-token", "", "nsbc-web API key (external)")
	asrDriver := flag.String("asr", "mock", "ASR driver: mock|nway|ollama")
	asrAddr := flag.String("asr-addr", "localhost:8888", "ASR TCP/HTTP addr")
	llmDriver := flag.String("llm", "mock", "LLM driver: mock|ollama|openai")
	llmAddr := flag.String("llm-addr", "http://localhost:11434/api/chat", "LLM endpoint (ollama: /api/chat, openai: /v1/chat/completions)")
	llmModel := flag.String("llm-model", "llama3.1:8b", "LLM model name (ollama/openai)")
	llmAPIKey := flag.String("llm-api-key", "", "LLM API key (openai 需要, ollama 空)")
	ttsDriver := flag.String("tts", "mock", "TTS driver: mock|nway|elevenlabs")
	ttsAddr := flag.String("tts-addr", "localhost:9999", "TTS TCP/HTTP addr")
	bargeInRMS := flag.Int("barge-in-rms", 800, "barge-in VAD RMS 阈值（PCM16 幅度，800 ≈ 清晰人声）")
	flag.Parse()

	// =========================================================================
	// 定位 yaml: AGENT_CONFIG env 优先 → exe 同目录 agent.yaml → cwd agent.yaml
	// =========================================================================
	var cfgFile string
	if v := os.Getenv("AGENT_CONFIG"); v != "" {
		cfgFile = v
	} else {
		if exe, err := os.Executable(); err == nil {
			candidate := filepath.Join(filepath.Dir(exe), "agent.yaml")
			if _, err := os.Stat(candidate); err == nil {
				cfgFile = candidate
			}
		}
		if cfgFile == "" {
			if _, err := os.Stat("agent.yaml"); err == nil {
				cfgFile = "agent.yaml"
			}
		}
	}

	// defaults — 只有 flag 仍等于这些值（或空）才会被 yaml 覆盖
	defaults := map[string]string{
		"pg-dsn":         "postgresql://localhost:5432/nsbc_agent?sslmode=disable",
		"jwt-secret":     "",
		"config-dir":     "./config/tenants",
		"http-listen":    ":8080",
		"nsbc-api-base":  "https://127.0.0.1:443",
		"nsbc-api-token": "",
		"asr":            "mock",
		"asr-addr":       "localhost:8888",
		"llm":            "mock",
		"llm-addr":       "http://localhost:11434/api/chat",
		"llm-model":      "llama3.1:8b",
		"llm-api-key":    "",
		"tts":            "mock",
		"tts-addr":       "localhost:9999",
	}

	if cfgFile != "" {
		v := viper.New()
		v.SetConfigFile(cfgFile)
		v.SetConfigType("yaml")
		v.AutomaticEnv()
		v.SetEnvKeyReplacer(strings.NewReplacer(".", "_"))
		if err := v.ReadInConfig(); err == nil {
			slog.Info("config loaded", "file", cfgFile)
			type override struct {
				yamlPath string
				flagName string
				target   *string
			}
			overrides := []override{
				{"pg.dsn", "pg-dsn", pgDSN},
				{"jwt.secret", "jwt-secret", jwtSecret},
				{"tenant.config_dir", "config-dir", configDir},
				{"http.listen", "http-listen", httpListen},
				{"nsbc.api_base", "nsbc-api-base", nsbcAPIBase},
				{"nsbc.api_token", "nsbc-api-token", nsbcAPIToken},
				{"providers.asr.driver", "asr", asrDriver},
				{"providers.asr.addr", "asr-addr", asrAddr},
				{"providers.llm.driver", "llm", llmDriver},
				{"providers.llm.addr", "llm-addr", llmAddr},
				{"providers.llm.model", "llm-model", llmModel},
				{"providers.llm.api_key", "llm-api-key", llmAPIKey},
				{"providers.tts.driver", "tts", ttsDriver},
				{"providers.tts.addr", "tts-addr", ttsAddr},
			}
			for _, o := range overrides {
				yval := v.GetString(o.yamlPath)
				if yval == "" {
					continue
				}
				cur := *o.target
				if cur == "" || cur == defaults[o.flagName] {
					*o.target = yval
					slog.Debug("config override", "key", o.yamlPath, "value", yval)
				}
			}
		} else {
			slog.Warn("config file read failed", "file", cfgFile, "error", err)
		}
	} else {
		slog.Info("agent.yaml not found (looked: next to exe + cwd), using flags/env only")
	}

	// config-dir 如果是相对路径，按 exe 目录解析，避免随 cwd 漂移
	if !filepath.IsAbs(*configDir) {
		if exe, err := os.Executable(); err == nil {
			abs := filepath.Clean(filepath.Join(filepath.Dir(exe), *configDir))
			if _, err := os.Stat(abs); err == nil {
				*configDir = abs
				slog.Info("config-dir resolved", "dir", abs)
			} else {
				slog.Warn("config-dir not found at exe-relative path", "path", abs, "error", err)
			}
		}
	}

	// =========================================================================
	// 1. PostgreSQL
	// =========================================================================
	slog.Info("connecting postgres", "dsn", *pgDSN)
	pool, err := pg.Init(ctx, *pgDSN)
	if err != nil {
		slog.Error("postgres init failed", "error", err)
		os.Exit(1)
	}
	defer pool.Close()

	// =========================================================================
	// 2. TenantManager — 租户级配置 + 热更新
	// =========================================================================
	yamlStore := tenant.NewYamlStore(*configDir)
	tm := tenant.NewTenantManager(yamlStore)
	// LoadAll — 先 ListTenantIDs 再逐个 Load（TenantManager.Load 单租户）
	if tids, err := yamlStore.ListTenantIDs(ctx); err == nil {
		for _, tid := range tids {
			if err := tm.Load(ctx, tid); err != nil {
				slog.Warn("load tenant failed", "tenant", tid, "error", err)
			}
		}
	}
	slog.Info("tenant manager ready", "tenant_count", len(tm.ListTenantIDs()))

	// =========================================================================
	// 3. ProviderPool — ASR/LLM/TTS 多实例 + 熔断
	// =========================================================================
	pool2 := provider.NewProviderPool()

	// ASR
	switch *asrDriver {
	case "nway":
		slog.Info("ASR", "driver", "nway", "addr", *asrAddr)
		asr := provider.NewNWayASR(*asrAddr)
		pool2.Register(provider.ProviderConfig{
			Name: "nway-asr", Type: provider.ProviderASR, Driver: "nway",
			Address: *asrAddr, Priority: 1, Weight: 5, Enabled: true,
		}, asr)
	default:
		slog.Info("ASR", "driver", "mock")
		pool2.Register(provider.ProviderConfig{
			Name: "mock-asr", Type: provider.ProviderASR, Driver: "mock", Enabled: true,
		}, &mockASR{})
	}

	// LLM
	switch *llmDriver {
	case "ollama":
		slog.Info("LLM", "driver", "ollama", "endpoint", *llmAddr, "model", *llmModel)
		ollama := provider.NewOllamaLLM(*llmAddr, *llmModel, *llmAPIKey)
		pool2.Register(provider.ProviderConfig{
			Name: "ollama-llm", Type: provider.ProviderLLM, Driver: "ollama",
			Address: *llmAddr, Priority: 1, Enabled: true,
		}, ollama)
	case "openai", "openai_chat", "deepseek":
		// OpenAI 兼容网关（DeepSeek / one-api / vLLM / LM Studio ...）
		slog.Info("LLM", "driver", "openai-compat", "endpoint", *llmAddr, "model", *llmModel)
		oc := provider.NewOpenAICompatLLM(*llmAddr, *llmModel, *llmAPIKey)
		pool2.Register(provider.ProviderConfig{
			Name: "openai-llm", Type: provider.ProviderLLM, Driver: "openai",
			Address: *llmAddr, Priority: 1, Enabled: true,
		}, oc)
	default:
		slog.Info("LLM", "driver", "mock")
		pool2.Register(provider.ProviderConfig{
			Name: "mock-llm", Type: provider.ProviderLLM, Driver: "mock", Enabled: true,
		}, &mockLLM{})
	}

	// TTS
	switch *ttsDriver {
	case "nway":
		slog.Info("TTS", "driver", "nway", "addr", *ttsAddr)
		tts := provider.NewNWayTTS(*ttsAddr)
		pool2.Register(provider.ProviderConfig{
			Name: "nway-tts", Type: provider.ProviderTTS, Driver: "nway",
			Address: *ttsAddr, Priority: 1, Weight: 5, Enabled: true,
		}, tts)
	default:
		slog.Info("TTS", "driver", "mock")
		pool2.Register(provider.ProviderConfig{
			Name: "mock-tts", Type: provider.ProviderTTS, Driver: "mock", Enabled: true,
		}, &mockTTS{})
	}

	// =========================================================================
	// 4. SkillEngine + IntentRouter + BoundaryChecker（暂时只初始化，注入 ProviderPool）
	// =========================================================================
	_ = skill.NewSkillEngine()
	_ = intent.NewSkillRouter(nil, nil)
	_ = boundary.NewBoundaryChecker(nil, nil)

	// =========================================================================
	// 5. SessionManager
	// =========================================================================
	sessMgr := session.NewSessionManager()

	// =========================================================================
	// 6. LineGroupManager — 租户级并发硬控 + nsbc route_group 映射
	// =========================================================================
	var lineMgr *linegroup.LineGroupManager
	for _, tid := range tm.ListTenantIDs() {
		cfg := tm.GetConfig(tid)
		if cfg == nil {
			continue
		}
		// 手动转换 tenant.LineGroupConfig → linegroup.LineGroupConfig（两个包独立定义）
		var lgConfigs []linegroup.LineGroupConfig
		for lgName, lg := range cfg.LineGroups {
			trunks := make([]linegroup.TrunkBinding, 0, len(lg.Trunks))
			for _, t := range lg.Trunks {
				trunks = append(trunks, linegroup.TrunkBinding{
					TrunkName:     t.TrunkName,
					DesiredShare:  t.DesiredShare,
					MaxConcurrent: t.MaxConcurrent,
				})
			}
			lgConfigs = append(lgConfigs, linegroup.LineGroupConfig{
				TenantID:        tid,
				GroupName:       lgName,
				RouteGroupName:  lg.RouteGroupName,
				ConcurrentLimit: lg.ConcurrentLimit,
				Trunks:          trunks,
			})
		}
		carrierRoutes := make([]linegroup.CarrierRoute, 0, len(cfg.CarrierRoutes))
		for i := range cfg.CarrierRoutes {
			cr := &cfg.CarrierRoutes[i]
			carrierRoutes = append(carrierRoutes, linegroup.CarrierRoute{
				Name:      cr.Name,
				Pattern:   cr.Pattern,
				LineGroup: cr.LineGroup,
			})
		}
		m, err := linegroup.NewLineGroupManager(tid, lgConfigs, carrierRoutes)
		if err != nil {
			slog.Warn("line group manager init failed", "tenant", tid, "error", err)
			continue
		}
		lineMgr = m
		slog.Info("line group manager ready", "tenant", tid, "groups", len(lgConfigs))
	}
	_ = lineMgr

	// =========================================================================
	// 7. Auth + Admin API
	// =========================================================================
	jwtMgr := auth.NewJWTManager([]byte(*jwtSecret))
	userRepo := pg.NewUserRepo(pool)
	authSvc := auth.NewAuthService(jwtMgr, userRepo)
	roleChecker := auth.NewRoleChecker()
	badcaseRepo := pg.NewBadcaseRepo(pool)
	sessionEventRepo := pg.NewSessionEventRepo(pool)
	sessionRepo := pg.NewSessionRepo(pool)

	svcs := &admin.Services{
		Auth:          authSvc,
		RoleChecker:   roleChecker,
		TenantManager: tm,
		YamlStore:     yamlStore, // CRUD 写回 YAML（原子写 + viper 自动热更新）
		SessionMgr:    sessMgr,
		BadcaseRepo:   badcaseRepo,
		PgPool:        pool, // 51 张表 PG CRUD 路由
		// BadcaseAggregate — 包装 pg.BadcaseRepo.AggregateByType，返回 []map 供 admin.go JSON 直出
		BadcaseAggregate: func(ctx context.Context, tenantID string, since time.Duration) ([]map[string]any, error) {
			items, err := badcaseRepo.AggregateByType(ctx, tenantID, since)
			if err != nil {
				return nil, err
			}
			out := make([]map[string]any, 0, len(items))
			for _, it := range items {
				out = append(out, map[string]any{
					"boundary_type": it.BoundaryType,
					"action":        it.Action,
					"count":         it.Count,
					"sample_text":   it.SampleText,
					"sample_reason": it.SampleReason,
				})
			}
			return out, nil
		},
		LLMChat: func(ctx context.Context, systemPrompt, userText string) (string, error) {
			llm, err := pool2.GetLLM(ctx)
			if err != nil {
				return "", err
			}
			return llm.Chat(ctx, systemPrompt, userText, nil, 0.2)
		},
		HealthCheck: func(ctx context.Context) map[string]any {
			pgErr := pool.Ping(ctx)
			pgStatus := "ok"
			if pgErr != nil {
				pgStatus = pgErr.Error()
			}
			return map[string]any{
				"postgres":  pgStatus,
				"sessions":  sessMgr.ActiveCount(),
				"providers": pool2.HealthCheck(ctx),
				"tenants":   tm.ListTenantIDs(),
			}
		},
	}

	// === 对话观察台 SSE 实时数据源 ===
	if pool != nil {
		admin.InitObserveBus(pool) // 必须在 NewRouter 之前, 这样 GlobalObserveBus() 非 nil
	}

	router := admin.NewRouter(svcs)

	// Start ObserveBus poller (after NewRouter, so goroutine sees global bus)
	if pool != nil {
		go admin.GlobalObserveBus().Start(ctx)
		slog.Info("ObserveBus started — 对话观察台实时事件总线已就绪")
	}

	srv := &http.Server{
		Addr:         *httpListen,
		Handler:      router,
		ReadTimeout:  30 * time.Second,
		WriteTimeout: 30 * time.Second,
	}

	go func() {
		slog.Info("admin API listening", "addr", *httpListen)
		if err := srv.ListenAndServe(); err != nil && err != http.ErrServerClosed {
			slog.Error("admin API crashed", "error", err)
		}
	}()

	// =========================================================================
	// 8. nsbc-web SSE daemon — 事件订阅 + Session 生命周期
	// =========================================================================
	if *nsbcAPIToken != "" {
		slog.Info("SSE daemon mode enabled", "nsbc_api_base", *nsbcAPIBase)

		apiClient := daemon.NewApiClient(*nsbcAPIBase, *nsbcAPIToken)

		// --- 构建 tenant → 依赖组的映射表 ---
		// 每个 tenant 有自己的 skills / scenarios / safety config
		type tenantDeps struct {
			skills          map[string]tenant.SkillConfig    // skill_id → SkillConfig
			skillList       []intent.SkillDef                // 扁平化给 SkillRouter
			scenarios       map[string]tenant.ScenarioConfig // scenario_id → ScenarioConfig
			boundaryChecker *boundary.BoundaryChecker
			safetyCfg       boundary.SafetyConfig // 默认（tenant 级）
		}
		tdMap := make(map[string]*tenantDeps)
		for _, tid := range tm.ListTenantIDs() {
			cfg := tm.GetConfig(tid)
			if cfg == nil {
				continue
			}
			td := &tenantDeps{
				skills:    make(map[string]tenant.SkillConfig),
				scenarios: cfg.Scenarios,
			}
			// 扁平化: Scenarios[*].Skills[*] → SkillConfig + SkillDef
			for _, sc := range cfg.Scenarios {
				for _, sk := range sc.Skills {
					if _, exists := td.skills[sk.SkillID]; exists {
						continue // 同名 skill 只取第一个
					}
					td.skills[sk.SkillID] = sk
					td.skillList = append(td.skillList, intent.SkillDef{
						SkillID:          sk.SkillID,
						Name:             sk.Name,
						SystemPrompt:     sk.SystemPrompt,
						TriggerWords:     sk.TriggerWords,
						ConfidenceBoost:  sk.ConfidenceThreshold,
						OverflowCheckLLM: sk.OverflowCheckLLM,
						TransferTo:       sk.TransferTo,
					})
				}
			}

			// BoundaryChecker — LLM audit + classify 接入
			// 从 ProviderPool 取 LLM → 适配成 boundary.LLMTextOnlyChat → factory 包装
			textOnlyChat := func(ctx context.Context, systemPrompt, userText string) (string, error) {
				llm, err := pool2.GetLLM(ctx)
				if err != nil {
					return "", fmt.Errorf("no LLM provider: %w", err)
				}
				// provider.LLMProvider.Chat: (ctx, system, user, [][]string history, temp float64)
				// boundary.LLMTextOnlyChat:  (ctx, system, user)
				return llm.Chat(ctx, systemPrompt, userText, nil, 0.2)
			}
			llmAudit := boundary.NewLLMAuditFactory(textOnlyChat)
			llmClassify := boundary.NewLLMClassifyFactory(textOnlyChat)
			td.boundaryChecker = boundary.NewBoundaryChecker(llmAudit, llmClassify)
			// 把 tenant.SafetyConfig 转成 boundary.SafetyConfig
			td.safetyCfg = convertSafetyConfig(cfg.Safety)
			td.boundaryChecker.ReloadProhibitedTopics(td.safetyCfg.ProhibitedTopics)

			tdMap[tid] = td
			slog.Info("tenant deps built", "tenant", tid, "skills", len(td.skills), "scenarios", len(td.scenarios))
		}

		// BuildSessionDeps — 每通电话按 tenantID 取 deps 注入
		buildSessionDeps := func(callID, tenantID string) session.SessionDeps {
			td, ok := tdMap[tenantID]
			if !ok {
				td = tdMap["default-tenant"] // 兜底
				if td == nil {
					td = &tenantDeps{}
				}
			}

			deps := session.SessionDeps{
				// --- VAD + Barge-in ---
				VadCheck: func(ctx context.Context) (bool, int, bool, int, error) {
					vad := apiClient.VadState(callID)
					aSpeech := vad.ALeg == "SPEECH"
					bSpeech := vad.BLeg == "SPEECH"
					return aSpeech, vad.ARms, bSpeech, vad.BRms, nil
				},
				BargeInEnabled: true,
				BargeInRMS:     *bargeInRMS,

				ASRRecognize: func(ctx context.Context, audio []byte) (string, error) {
					asr, err := pool2.GetASR(ctx)
					if err != nil {
						return "", fmt.Errorf("no ASR provider: %w", err)
					}
					return asr.Recognize(ctx, audio)
				},
				LLMChat: func(ctx context.Context, systemPrompt, userText string, history []session.ChatTurn) (string, bool, error) {
					llm, err := pool2.GetLLM(ctx)
					if err != nil {
						return "", false, fmt.Errorf("no LLM provider: %w", err)
					}
					// adapter: []ChatTurn → [][]string{ {role, content}, ... }
					hist2 := make([][]string, 0, len(history))
					for _, t := range history {
						hist2 = append(hist2, []string{t.Role, t.Content})
					}
					reply, err := llm.Chat(ctx, systemPrompt, userText, hist2, 0.2)
					return reply, false, err
				},
				TTSSynthesize: func(ctx context.Context, text string) ([]byte, error) {
					tts, err := pool2.GetTTS(ctx)
					if err != nil {
						return nil, fmt.Errorf("no TTS provider: %w", err)
					}
					return tts.Synthesize(ctx, text)
				},
				TransferRequest: func(ctx context.Context, callID, dest string) error {
					return apiClient.Transfer(callID, dest)
				},
				DefaultSystemPrompt: "你是电话里的智能客服。说话必须口语化、短句，一次回复不超过 60 字；" +
					"不要使用列表、编号、markdown、表情符号；不要编造信息，不确定时引导客户转人工；" +
					"每次回复尽量以一个问题结尾，推动对话继续。",

				// --- Skill 路由 ---
				SkillRouter: intent.NewSkillRouter(td.skillList, nil), // LLM 分类暂时 nil
				SkillSystemPrompt: func(skillID, scenarioID string) string {
					if sk, ok := td.skills[skillID]; ok {
						return sk.SystemPrompt
					}
					return ""
				},

				// --- 边界检查 ---
				BoundaryChecker: td.boundaryChecker,
				SafetyConfig:    td.safetyCfg,

				// --- Badcase 收集 (async, fire-and-forget) ---
				BadcaseCollector: func(ctx context.Context, rec session.BoundaryEventRecord) {
					if badcaseRepo == nil {
						return
					}
					_ = badcaseRepo.SaveBoundaryEvent(ctx, pg.BoundaryEvent{
						SessionID:    rec.SessionID,
						TenantID:     rec.TenantID,
						CallID:       rec.CallID,
						BoundaryType: rec.BoundaryType,
						Action:       rec.Action,
						ActionDest:   rec.ActionDest,
						OriginalText: rec.OriginalText,
						SafeText:     rec.SafeText,
					})
				},

				// --- Session DB events — 主动写 agent_session_events 表 ---
				// 让观察台 SSE 不再只靠 DBPoller 兜底（3s 延迟），而是事件一发生就入表。
				OnSessionEvent: func(ctx context.Context, sessID, tenantID, callID string, seq int64, eventType, leg string, data map[string]any) {
					if sessionEventRepo == nil {
						return
					}
					var legPtr *string
					if leg != "" {
						l := leg
						legPtr = &l
					}
					_ = sessionEventRepo.Save(ctx, &pg.AgentSessionEvent{
						SessionID: sessID,
						TenantID:  tenantID,
						CallID:    callID,
						Seq:       seq,
						EventType: eventType,
						Leg:       legPtr,
						Data:      data,
					})
				},

				// --- agent_sessions 主表生命周期 ---
				// Upsert: NewSession 创建后立即 INSERT，让 agent_sessions 有行（ON CONFLICT DO NOTHING）。
				// Finish: Run defer 里 UPDATE 最终快照（duration / final_intent / status / badcase）。
				// 观察台 DBPoller 靠 updated_at 字段增量取新行 —— repo.FinishSession 里会写 updated_at = NOW()。
				OnSessionUpsert: func(ctx context.Context, sess *session.SessionContext) {
					if sessionRepo == nil {
						return
					}
					var scenarioPtr, destPtr, lineGrpPtr *string
					if sess.ScenarioID != "" {
						s := sess.ScenarioID
						scenarioPtr = &s
					}
					if sess.Destination != "" {
						d := sess.Destination
						destPtr = &d
					}
					if sess.LineGroup != "" {
						lg := sess.LineGroup
						lineGrpPtr = &lg
					}
					_ = sessionRepo.UpsertSession(ctx, &pg.AgentSession{
						SessionID:   sess.SessionID,
						TenantID:    sess.TenantID,
						CallID:      sess.CallID,
						ScenarioID:  scenarioPtr,
						Direction:   sess.Direction,
						Destination: destPtr,
						LineGroup:   lineGrpPtr,
						Status:      "listening",
						StartAt:     sess.StartTime,
					})
				},
				OnSessionFinish: func(ctx context.Context, sess *session.SessionContext, terminationReason string) {
					if sessionRepo == nil {
						return
					}
					_ = sessionRepo.FinishSession(ctx, sess.SessionID, pg.FinishFields{
						StartAt:           sess.StartTime,
						Status:            sess.State,
						FinalIntent:       sess.CurrentSkill,
						IntentLevel:       sess.IntentLevel,
						Badcase:           sess.Badcase,
						TerminationReason: terminationReason,
						TransferredTo:     sess.TransferDest,
					})
				},
			}
			return deps
		}

		gw := daemon.NewSseGateway(daemon.DaemonDeps{
			ApiClient:        apiClient,
			BaseURL:          *nsbcAPIBase,
			APIToken:         *nsbcAPIToken,
			BuildSessionDeps: buildSessionDeps,
			SessionMgr:       sessMgr,

			// RouteTenant — 按主叫/被叫号正则匹配租户（遍历 tenant.CarrierRoutes）
			// 匹配优先级: 主叫号 > 被叫号 > fallback "default-tenant"
			RouteTenant: func(orig, to string) string {
				for _, tid := range tm.ListTenantIDs() {
					cfg := tm.GetConfig(tid)
					if cfg == nil || len(cfg.CarrierRoutes) == 0 {
						continue
					}
					for i := range cfg.CarrierRoutes {
						route := &cfg.CarrierRoutes[i]
						// 匹配主叫号（用户呼入的号段归属哪个租户）
						if match, _ := route.Match(orig); match {
							slog.Debug("route tenant matched by orig", "tenant", tid, "route", route.Name, "orig", orig)
							return tid
						}
						// 匹配被叫号（可能是 400/800 号段分租户）
						if match, _ := route.Match(to); match {
							slog.Debug("route tenant matched by to", "tenant", tid, "route", route.Name, "to", to)
							return tid
						}
					}
				}
				slog.Debug("route tenant fallback", "orig", orig, "to", to)
				return "default-tenant"
			},
		})

		go func() {
			if err := gw.Run(ctx); err != nil {
				slog.Error("SSE gateway exited", "error", err)
			}
		}()

		// =================================================================
		// 8b. CampaignScheduler 组装 — 外呼批量调度
		// =================================================================
		numberRepo := pg.NewNumberRepo(pool)
		dncRepo := pg.NewDNCRepo(pool)

		// 真实 dialFn: 拼 nsbc originate call_url → POST /ext/v1/originate
		// call_url 格式: {origination_caller_id_number=XXX}<route_group>/user/<phone> &ai
		// route_group 由 lineMgr.PickRouteGroup() 从 carrier 正则 + trunk 权重决定
		campaignScheduler := campaign.NewCampaignScheduler(
			"default-tenant",
			lineMgr, // LineGroupAcquirer 接口
			// dialFn: campaign.DialFn
			func(ctx context.Context, cfg *campaign.CampaignConfig, record *campaign.NumberRecord) error {
				// Step 1: 选 route_group（lineMgr.PickRouteGroup 或 cfg.LineGroup 直接用）
				routeGroup := cfg.LineGroup
				if lineMgr != nil {
					if rg, err := lineMgr.PickRouteGroup(record.Phone, cfg.LineGroup); err == nil && rg != "" {
						routeGroup = rg
					}
				}

				// Step 2: 拼 call_url
				// {origination_caller_id_number=...}route_group/user/<phone> &ai
				var callURL string
				if cfg.CallerID != "" {
					callURL = fmt.Sprintf("{origination_caller_id_number=%s}", cfg.CallerID)
				}
				callURL += fmt.Sprintf("%s/user/%s &ai", routeGroup, record.Phone)

				slog.Info("campaign dial",
					"campaign", cfg.CampaignID,
					"phone", record.Phone,
					"route_group", routeGroup,
					"caller_id", cfg.CallerID,
					"attempt", record.Attempt,
					"call_url", callURL,
				)

				// Step 3: 调 nsbc-web /ext/v1/originate
				result, err := apiClient.Originate(ctx, callURL)
				if err != nil {
					slog.Error("campaign originate failed",
						"campaign", cfg.CampaignID, "phone", record.Phone, "err", err)
					return fmt.Errorf("originate: %w", err)
				}
				slog.Debug("campaign originate OK", "result", result)
				return nil
			},
			numberRepo, // campaign.NumberSource
			dncRepo,    // campaign.DNCNumberSource
		)
		svcs.CampaignSched = campaignScheduler // Admin API start/stop campaign 时用
		slog.Info("campaign scheduler ready", "tenant", "default-tenant")
	} else {
		slog.Warn("nsbc-api-token not set — SSE daemon disabled, Admin API only")
	}

	// =========================================================================
	// 9. Main loop — 等信号
	// =========================================================================
	slog.Info("AI Agent started",
		"http", *httpListen,
		"pg", *pgDSN,
		"tenants", len(tm.ListTenantIDs()),
		"providers", pool2.HealthCheck(ctx),
	)

	<-ctx.Done()

	shutdownCtx, shutdownCancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer shutdownCancel()
	_ = srv.Shutdown(shutdownCtx)
	slog.Info("AI Agent stopped")
}

// =============================================================================
// Helpers
// =============================================================================

func env(key, def string) string {
	if v := os.Getenv(key); v != "" {
		return v
	}
	return def
}

// =============================================================================
// Mock Providers — 开发/测试用
// =============================================================================

type mockASR struct{}

func (m *mockASR) Name() string                    { return "mock-asr" }
func (m *mockASR) Type() provider.ProviderType     { return provider.ProviderASR }
func (m *mockASR) Ready(ctx context.Context) error { return nil }
func (m *mockASR) Recognize(ctx context.Context, audio []byte) (string, error) {
	if len(audio) == 0 {
		return "", nil
	}
	return "我想咨询一下你们的产品", nil
}

type mockLLM struct{}

func (m *mockLLM) Name() string                    { return "mock-llm" }
func (m *mockLLM) Type() provider.ProviderType     { return provider.ProviderLLM }
func (m *mockLLM) Ready(ctx context.Context) error { return nil }
func (m *mockLLM) Chat(ctx context.Context, systemPrompt, userText string, history [][]string, temperature float64) (string, error) {
	return fmt.Sprintf("收到您的问题：%s。这是一个 mock LLM 回复。", userText), nil
}

type mockTTS struct{}

func (m *mockTTS) Name() string                    { return "mock-tts" }
func (m *mockTTS) Type() provider.ProviderType     { return provider.ProviderTTS }
func (m *mockTTS) Ready(ctx context.Context) error { return nil }
func (m *mockTTS) Synthesize(ctx context.Context, text string) ([]byte, error) {
	return []byte(text), nil
}

// =============================================================================
// tenant → boundary SafetyConfig 转换（两个包独立定义，字段一一对应）
// =============================================================================

func convertSafetyConfig(s tenant.SafetyConfig) boundary.SafetyConfig {
	out := boundary.SafetyConfig{
		BoundaryMode:                 s.BoundaryMode,
		ConfidenceThreshold:          s.ConfidenceThreshold,
		LowConfidenceAction:          s.LowConfidenceAction,
		LowConfidenceDest:            s.LowConfidenceDest,
		PromiseDetection:             s.PromiseDetection,
		KnowledgeGate:                s.KnowledgeGate,
		KnowledgeGateAction:          s.KnowledgeGateAction,
		KnowledgeGateFallbackReply:   s.KnowledgeGateFallback,
		ProhibitedAction:             s.ProhibitedAction,
		LLMAuditEnabled:              s.LLMAuditEnabled,
		SkillBoundaryCheck:           s.SkillBoundaryCheck,
		SkillBoundaryLLMCheckEnabled: s.SkillBoundaryLLMCheck,
	}

	// BlockedPhrases — 字段相同，多一个 Compiled(*regexp.Regexp) 需要预编译
	out.BlockedPhrases = make([]boundary.BlockedPhrase, 0, len(s.BlockedPhrases))
	for _, bp := range s.BlockedPhrases {
		compiled, _ := regexp.Compile(bp.Pattern)
		out.BlockedPhrases = append(out.BlockedPhrases, boundary.BlockedPhrase{
			ID:          bp.ID,
			Pattern:     bp.Pattern,
			MatchTarget: bp.MatchTarget,
			Action:      bp.Action,
			Dest:        bp.Dest,
			Reply:       bp.Reply,
			LogTag:      bp.LogTag,
			Compiled:    compiled,
		})
	}

	// PromisePatterns — 字段相同，多一个 Compiled
	out.PromisePatterns = make([]boundary.PromisePattern, 0, len(s.PromisePatterns))
	for _, pp := range s.PromisePatterns {
		compiled, _ := regexp.Compile(pp.Pattern)
		out.PromisePatterns = append(out.PromisePatterns, boundary.PromisePattern{
			ID:       pp.ID,
			Pattern:  pp.Pattern,
			Severity: pp.Severity,
			Action:   pp.Action,
			Example:  pp.Example,
			Compiled: compiled,
		})
	}

	// ProhibitedTopics — 字段完全相同（Category + Keywords）
	out.ProhibitedTopics = make([]boundary.ProhibitedTopic, 0, len(s.ProhibitedTopics))
	for _, pt := range s.ProhibitedTopics {
		out.ProhibitedTopics = append(out.ProhibitedTopics, boundary.ProhibitedTopic{
			Category: pt.Category,
			Keywords: pt.Keywords,
		})
	}

	return out
}
