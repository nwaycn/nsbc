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
	"event_client/ai_agent/internal/nsbc"
	"event_client/ai_agent/internal/pg"
	"event_client/ai_agent/internal/provider"
	"event_client/ai_agent/internal/session"
	"event_client/ai_agent/internal/skill"
	"event_client/ai_agent/internal/tenant"
	"event_client/ai_agent/internal/varfetch"
	"event_client/internal/singleton"
	"event_client/nsbc_sdk"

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
	nsbcAPIBase := flag.String("nsbc-api-base", env("NSBC_BASE", "https://127.0.0.1:443"), "nsbc-web API base")
	nsbcAPIToken := flag.String("nsbc-api-token", os.Getenv("NSBC_EXT_KEY"), "nsbc-web API key (external)")
	// NSBC 侧租户 id：配置在 config.ini [nsbc] tenant_id，不再依赖环境变量
	nsbcTenantID := flag.Int64("nsbc-tenant-id", 1, "NSBC 侧租户 id（config.ini [nsbc] tenant_id，默认 1）")
	// nsbc-web TLS 证书校验：内网自签证书可配 tls_verify=false 跳过
	nsbcTLSVerify := flag.Bool("nsbc-tls-verify", true, "校验 nsbc-web TLS 证书（config.ini [nsbc] tls_verify）")
	asrDriver := flag.String("asr", "mock", "ASR driver: mock|nway|ollama")
	asrAddr := flag.String("asr-addr", "localhost:8888", "ASR TCP/HTTP addr")
	llmDriver := flag.String("llm", "mock", "LLM driver: mock|ollama|openai")
	llmAddr := flag.String("llm-addr", "http://localhost:11434/api/chat", "LLM endpoint (ollama: /api/chat, openai: /v1/chat/completions)")
	llmModel := flag.String("llm-model", "llama3.1:8b", "LLM model name (ollama/openai)")
	llmAPIKey := flag.String("llm-api-key", "", "LLM API key (openai 需要, ollama 空)")
	ttsDriver := flag.String("tts", "mock", "TTS driver: mock|nway|elevenlabs")
	ttsAddr := flag.String("tts-addr", "localhost:9999", "TTS TCP/HTTP addr")
	bargeInRMS := flag.Int("barge-in-rms", 2000, "barge-in VAD RMS 阈值（PCM16 幅度；800 会被 AEC 残留回声误触发，导致 AI 自我打断/重播）")
	asrDumpDir := flag.String("asr-dump-dir", env("ASR_DUMP_DIR", ""),
		"ASR 输入缓存目录（空=关闭）。开启后每通落 <callID>_sentence_NNN.wav + .txt + _asr_index.tsv，用于人工对照「这段音频=这句文字」")
	// -config 显式指定 INI 路径（在 flag.Parse 之前被 locateINI 扫描使用）
	_ = flag.String("config", "", "config.ini 路径（默认: AGENT_CONFIG_INI env > exe 同目录 > cwd）")

	// =========================================================================
	// INI 配置加载（在 flag.Parse 之前）
	// 优先级: 命令行 flag > config.ini > agent.yaml(viper) > 代码默认值
	// INI 路径: -config 显式指定 > AGENT_CONFIG_INI env > exe 同目录 config.ini > cwd config.ini
	// =========================================================================
	if iniPath := locateINI(); iniPath != "" {
		iniFile := loadINI(iniPath)
		if iniFile.loaded {
			applyINIToFlags(iniFile)
			slog.Info("config.ini loaded", "file", iniPath, "keys", iniFile.count())
		} else {
			slog.Info("config.ini not found", "tried", iniPath)
		}
	} else {
		slog.Info("config.ini not found (looked: -config, AGENT_CONFIG_INI, exe-dir, cwd)")
	}

	flag.Parse()

	// ★ 单实例约束：只有会消费通话音频（SSE gateway）时才需要 ai_media 锁。
	// --nsbc-api-token 为空 = 纯 Admin API 模式（只提供 :18080 管理界面），
	// 不碰 ai-get-rx，可与 ai_agent / ai_agent_cpm 同时运行。
	var instLock *singleton.Lock
	if strings.TrimSpace(*nsbcAPIToken) != "" {
		var lerr error
		instLock, lerr = singleton.Acquire("ai_media")
		if lerr != nil {
			slog.Error("single-instance check failed", "err", lerr)
			fmt.Fprintf(os.Stderr, "[fatal] %v\n", lerr)
			os.Exit(98)
		}
		defer instLock.Release()
	} else {
		slog.Warn("nsbc-api-token 为空：纯 Admin API 模式，不消费通话音频，跳过 ai_media 锁")
	}

	// ASR 输入缓存：开启时确保目录存在（不建则 dumpASRInput 静默跳过）
	asrDumpDirValue := strings.TrimSpace(*asrDumpDir)
	if asrDumpDirValue != "" {
		if err := os.MkdirAll(asrDumpDirValue, 0o755); err != nil {
			slog.Warn("asr-dump-dir mkdir failed, dump disabled", "dir", asrDumpDirValue, "err", err)
			asrDumpDirValue = ""
		} else {
			slog.Info("ASR input dump enabled", "dir", asrDumpDirValue)
		}
	}

	// 测试环境 nsbc-web 常用自签/过期证书：显式 NSBC_TLS_VERIFY=false 才关闭校验（默认严格校验）
	if strings.EqualFold(strings.TrimSpace(os.Getenv("NSBC_TLS_VERIFY")), "false") {
		nsbc_sdk.SetSSLVerify(false)
		slog.Warn("NSBC TLS verify disabled by NSBC_TLS_VERIFY=false")
	}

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

	// 话单分区后台维护：预建未来分区 + 清理超期分区（每 6 小时）
	go pg.RunCallPartitionMaintenance(ctx, pool)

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
	// 2b. 运行时断链修复（P0）：YAML 技能一次性迁移 PG + 残留索引状态复位
	// =========================================================================
	// 迁移失败只告警：技能段回退读 YAML（AGENT_SKILL_SOURCE=yaml），不能让技能全丢
	if err := migrateYamlSkills(ctx, pool, tm, *configDir); err != nil {
		slog.Error("yaml skill migration failed — fallback to yaml skills",
			"err", err, "hint", "可设置 AGENT_SKILL_SOURCE=yaml 回退")
	}
	// 进程重启后残留 building 的 kb/文档置 pending，避免永久卡住（§4.5）
	if err := pg.ResetStaleIndexStates(ctx, pool); err != nil {
		slog.Warn("reset stale index states failed", "err", err)
	}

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
	numberRepo := pg.NewNumberRepo(pool)
	callLogRepo := pg.NewCallLogRepo(pool) // 逐轮对话（call_logs）

	svcs := &admin.Services{
		Auth:          authSvc,
		RoleChecker:   roleChecker,
		TenantManager: tm,
		YamlStore:     yamlStore, // CRUD 写回 YAML（原子写 + viper 自动热更新）
		SessionMgr:    sessMgr,
		BadcaseRepo:   badcaseRepo,
		PgPool:        pool, // 51 张表 PG CRUD 路由
		// 录音根目录（nsbcd recording.path）— 通话记录详情播放/切片用
		RecordingDir: env("RECORDING_DIR", "/var/lib/nsbc/recordings"),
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

	// =========================================================================
	// 7b. 运行期租户依赖（技能 / 场景绑定 / RAG 均来自 PG）+ 热重载注入
	// =========================================================================
	// 文档 §3.3.5：admin 与运行时同进程，保存成功后直接调 ReloadTenant（近实时）。
	depStore := newDepStore(pool, tm, env("AGENT_SKILL_SOURCE", "pg"),
		func(cfg *tenant.TenantConfig) (*boundary.BoundaryChecker, boundary.SafetyConfig) {
			textOnlyChat := func(c context.Context, systemPrompt, userText string) (string, error) {
				llm, err := pool2.GetLLM(c)
				if err != nil {
					return "", fmt.Errorf("no LLM provider: %w", err)
				}
				return llm.Chat(c, systemPrompt, userText, nil, 0.2)
			}
			llmAudit := boundary.NewLLMAuditFactory(textOnlyChat)
			llmClassify := boundary.NewLLMClassifyFactory(textOnlyChat)
			bc := boundary.NewBoundaryChecker(llmAudit, llmClassify)
			safety := convertSafetyConfig(cfg.Safety)
			bc.ReloadProhibitedTopics(safety.ProhibitedTopics)
			return bc, safety
		})
	depStore.ReloadAll(ctx)
	svcs.OnSkillChanged = func(c context.Context, tenantID string) {
		if err := depStore.Reload(c, tenantID); err != nil {
			// 保留旧配置继续服务，TTL 兜底（文档 §3.3.5）
			slog.Error("hot reload failed, keep old deps (TTL fallback)", "tenant", tenantID, "err", err)
		}
	}

	// 线路组管理器 → 外呼任务（并发硬控 + 出局 route_group）
	if lineMgr != nil {
		svcs.LineMgr = lineMgr
	}

	// === 注入 NSBC 中继管理代理（配了 NSBC_BASE + NSBC_EXT_KEY 才启用）===
	// 同时把 flag/config.ini 的值交给 admin 作为兜底：目录同步、线路组自动同步
	// 走的是 newNsbcClient()，历史上只认环境变量，会出现「显式能用、同步报未配置」。
	admin.SetNSBCAccess(*nsbcAPIBase, *nsbcAPIToken, *nsbcTenantID)
	// SSE / NSBC HTTP 客户端的证书校验开关（由 config.ini 决定，默认校验）
	nsbc_sdk.SetSSLVerify(*nsbcTLSVerify)
	if *nsbcAPIBase != "" && *nsbcAPIToken != "" {
		nsbcClient := nsbc.NewClient(*nsbcAPIBase, *nsbcAPIToken)
		// adapter：nsbc.Trunk → admin.TrunkLite（类型转换）
		svcs.NSBC = &admin.TrunkAdapter{
			ListFn: func(ctx context.Context, tid int64) ([]admin.TrunkLite, error) {
				items, err := nsbcClient.ListTrunks(ctx, tid)
				if err != nil {
					return nil, err
				}
				out := make([]admin.TrunkLite, 0, len(items))
				for _, t := range items {
					out = append(out, admin.TrunkLite(t))
				}
				return out, nil
			},
			CreateFn: func(ctx context.Context, t *admin.TrunkLite) (*admin.TrunkLite, error) {
				created, err := nsbcClient.CreateTrunk(ctx, (*nsbc.Trunk)(t))
				if err != nil {
					return nil, err
				}
				out := admin.TrunkLite(*created)
				return &out, nil
			},
			UpdateFn: func(ctx context.Context, id int64, t *admin.TrunkLite) (*admin.TrunkLite, error) {
				updated, err := nsbcClient.UpdateTrunk(ctx, id, (*nsbc.Trunk)(t))
				if err != nil {
					return nil, err
				}
				out := admin.TrunkLite(*updated)
				return &out, nil
			},
			DeleteFn: func(ctx context.Context, id int64) error {
				return nsbcClient.DeleteTrunk(ctx, id)
			},
			ReloadFn: func(ctx context.Context) error {
				return nsbcClient.ReloadTrunks(ctx)
			},
		}
		slog.Info("NSBC trunk proxy enabled", "base", *nsbcAPIBase)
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

		// 节点级变量取数（AI话术变量改造.md §4）：同步 HTTP，签名密钥与 llm_profiles 共用主密钥
		varStore := pg.NewVarFetchRepo(pool)
		varFetcher := varfetch.New(varStore, varfetch.WithSecretResolver(func(enc []byte) (string, error) {
			return admin.DecryptSecret(authSvc, enc)
		}))

		// 租户依赖（技能 / 场景绑定 / BoundaryChecker）由 depStore 统一管理：
		// 启动时已 ReloadAll，技能保存后由 OnSkillChanged → Reload 近实时替换。

		// BuildSessionDeps — 每通电话按 tenantID 取 deps 注入
		buildSessionDeps := func(callID, tenantID string) session.SessionDeps {
			td := depStore.Get(tenantID)

			deps := session.SessionDeps{
				// --- ASR 输入缓存目录（人工对照「这段音频=这句文字」用） ---
				// 空串 → dumpASRInput 直接返回，零开销；非空 → 自动建目录 + 落盘。
				ASRDumpDir: asrDumpDirValue,

				// --- VAD + Barge-in ---
				VadCheck: func(ctx context.Context) (bool, int, bool, int, error) {
					vad := apiClient.VadState(callID)
					aSpeech := vad.ALeg == "SPEECH"
					bSpeech := vad.BLeg == "SPEECH"
					return aSpeech, vad.ARms, bSpeech, vad.BRms, nil
				},
				BargeInEnabled: true,
				BargeInRMS:     *bargeInRMS,

				// 节点级取数（§5.3）：播报前钩子，nil 时退化为纯模板渲染
				VarFetch: varFetcher.Fetch,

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
				// 真流式：nway-tts 逐包推送，首音延迟 ≈ 首包时间；其他 Provider 回退一次性合成
				TTSStream: func(ctx context.Context, text string, onChunk func(pcm []byte) error) error {
					tts, err := pool2.GetTTS(ctx)
					if err != nil {
						return fmt.Errorf("no TTS provider: %w", err)
					}
					if st, ok := tts.(provider.TTSStreamer); ok {
						return st.SynthesizeStream(ctx, text, onChunk)
					}
					pcm, err := tts.Synthesize(ctx, text)
					if err != nil {
						return err
					}
					return onChunk(pcm)
				},
				TransferRequest: func(ctx context.Context, callID, dest string) error {
					return apiClient.Transfer(callID, dest)
				},
				// 兜底转接目标：话术节点/边界检查都没给 dest 时用它。
				// 可写分机号（1001）、座席组（queue:sales_team）或 SIP URI。
				// 空串 = 未配置 → 运行期播兜底话术，不会把空 dest 发下去。
				TransferDefaultDest: env("TRANSFER_DEST", ""),
				DefaultSystemPrompt: "你是电话里的智能客服。说话必须口语化、短句，一次回复不超过 60 字；" +
					"不要使用列表、编号、markdown、表情符号；不要编造信息，不确定时引导客户转人工；" +
					"每次回复尽量以一个问题结尾，推动对话继续。",

				// --- Skill 路由（F1/F2：技能与绑定来自 PG，场景级路由优先） ---
				SkillRouter:            intent.NewSkillRouter(td.skillList, nil), // LLM 分类暂时 nil
				SkillRouterForScenario: td.SkillRouterFor,
				ScenarioDefaultSkill:   td.DefaultSkillFor,
				SkillSystemPrompt: func(skillID, scenarioID string) string {
					if sk, ok := td.skills[skillID]; ok {
						return sk.SystemPrompt
					}
					return ""
				},

				// --- RAG 检索（F3：场景 knowledge_base_id → FAQ + chunks；无 kb 直接跳过） ---
				RetrieveKnowledge: func(ctx context.Context, scenarioID, query string) (string, []int64, []int64) {
					kbID := td.KBFor(scenarioID)
					if kbID == "" {
						return "", nil, nil
					}
					res, rerr := pg.Retrieve(ctx, pool, kbID, query)
					if rerr != nil {
						slog.Warn("rag retrieve failed", "tenant", tenantID, "kb", kbID, "err", rerr)
						return "", nil, nil
					}
					return res.Prompt, res.FAQIDs, res.ChunkIDs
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
					// 逐轮对话：同一批事件里抽出 user / bot 消息写 call_logs
					callLogRepo.HandleTurn(ctx, sessID, tenantID, callID, seq, eventType, data)
				},

				// --- agent_sessions 主表生命周期 ---
				// Upsert: NewSession 创建后立即 INSERT，让 agent_sessions 有行（ON CONFLICT DO NOTHING）。
				// Finish: Run defer 里 UPDATE 最终快照（duration / final_intent / status / badcase）。
				// 观察台 DBPoller 靠 updated_at 字段增量取新行 —— repo.FinishSession 里会写 updated_at = NOW()。
				OnSessionUpsert: func(ctx context.Context, sess *session.SessionContext) {
					if sessionRepo == nil {
						return
					}
					var scenarioPtr, destPtr, lineGrpPtr, originPtr *string
					if sess.ScenarioID != "" {
						s := sess.ScenarioID
						scenarioPtr = &s
					}
					if sess.Destination != "" {
						d := sess.Destination
						destPtr = &d
					}
					if sess.OriginNumber != "" {
						o := sess.OriginNumber
						originPtr = &o
					}
					if sess.LineGroup != "" {
						lg := sess.LineGroup
						lineGrpPtr = &lg
					}
					_ = sessionRepo.UpsertSession(ctx, &pg.AgentSession{
						SessionID:    sess.SessionID,
						TenantID:     sess.TenantID,
						CallID:       sess.CallID,
						ScenarioID:   scenarioPtr,
						Direction:    sess.Direction,
						OriginNumber: originPtr,
						Destination:  destPtr,
						LineGroup:    lineGrpPtr,
						Status:       "listening",
						StartAt:      sess.StartTime,
					})
					// 会话建立即代表已接通：号码池 dialing → connected（未接回收不会误杀这通）
					if numberRepo != nil && sess.CallID != "" {
						actx, acancel := context.WithTimeout(context.Background(), 2*time.Second)
						defer acancel()
						_ = numberRepo.MarkAnsweredByCallID(actx, sess.CallID)
					}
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
					if sess.CallID == "" {
						return
					}
					// 清理本通取数缓存与熔断计数（避免 map 随通话数无界增长）
					varFetcher.Release(sess.CallID)
					// 释放外呼拨号时占用的线路组并发槽（幂等；未占用时无副作用）
					campaign.ReleaseCall(sess.CallID)
					// 通话结果回写号码池：接通状态 / 通话时长 / 最终意向 —— 任务统计靠这条链路
					if numberRepo == nil {
						return
					}
					durMs := int64(0)
					if !sess.StartTime.IsZero() {
						durMs = time.Since(sess.StartTime).Milliseconds()
					}
					wctx, wcancel := context.WithTimeout(context.Background(), 3*time.Second)
					defer wcancel()
					n, werr := numberRepo.FinishByCallID(wctx, sess.CallID, durMs, sess.CurrentSkill, sess.IntentLevel)
					if werr != nil {
						slog.Warn("number record writeback failed", "call_id", sess.CallID, "err", werr)
					} else if n == 0 {
						// 呼入通话不走任务号码池；外呼出现这条日志说明 call_id 与拨号时不一致，需要排查
						slog.Warn("number record writeback matched nothing", "call_id", sess.CallID)
					}
				},
			}
			return deps
		}

		// --- 呼入路由运行期解析（backend 名 → 租户 / 场景 / 话术流程）---
		inbound := newInboundRouter(pg.NewRouteRepo(pool), pg.NewFlowRepo(pool), varStore)

		gw := daemon.NewSseGateway(daemon.DaemonDeps{
			ApiClient:        apiClient,
			BaseURL:          *nsbcAPIBase,
			APIToken:         *nsbcAPIToken,
			BuildSessionDeps: buildSessionDeps,
			SessionMgr:       sessMgr,

			// BindSession — 呼入路由：C 侧 AI_SESSION_OPENED.backend →
			// route_rules → 租户 / 场景 / 话术模板（教育邀约等流程场景）
			BindSession: inbound.bind,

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

			// OnCDR — 通话结束话单：rec_path 回填 agent_sessions，供通话记录详情播放
			OnCDR: func(ctx context.Context, callID, recPath string, durationSec int64, disposition string) {
				if sessionRepo == nil || recPath == "" {
					return
				}
				wctx, wcancel := context.WithTimeout(context.Background(), 3*time.Second)
				defer wcancel()
				if err := sessionRepo.SetRecording(wctx, callID, recPath, durationSec*1000); err != nil {
					slog.Warn("recording path writeback failed", "call_id", callID, "rec", recPath, "err", err)
					return
				}
				slog.Info("recording path saved", "call_id", callID, "rec", recPath, "dur_s", durationSec, "disp", disposition)
			},
		})

		go func() {
			if err := gw.Run(ctx); err != nil {
				slog.Error("SSE gateway exited", "error", err)
			}
		}()

		// =================================================================
		// 8b. CampaignScheduler — 由 admin.NewRouter 内部创建（M6）
		//
		// 调度器需要 dialFn（nsbc /ext/v1/originate）+ 号码池 + DNC，三者都在 admin 包内，
		// 因此统一由 admin.NewCampaignRoutes 构造，再回填到 svcs.CampaignSched。
		// 这里只做可用性检查，避免出现「两个调度器各跑一套」的双写风险。
		// =================================================================
		if svcs.CampaignSched == nil {
			slog.Warn("campaign scheduler unavailable — PgPool 未初始化，外呼任务不可用")
		} else {
			slog.Info("campaign scheduler ready", "active", svcs.CampaignSched.ActiveCount())
		}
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
