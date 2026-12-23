package main

/*
 * backend.go — 页面「AI Backends」运行期配置
 *
 * 为什么需要：
 *   页面配置落在 nsbc-web 的 ai_backends 表，但 /api/v1/* 走 JWT RBAC，
 *   外部 agent 拿不到。所以 nsbc-web 额外提供 GET /ext/v1/ai-backends?name=xxx
 *   （ext Key 鉴权），本文件负责：
 *     1) 启动时按 -backend（默认 default）拉一次，覆盖 config.ini 的模型/端点等；
 *     2) 每通来电按 AI_SESSION_OPENED 事件里的 backend 名再解析一次，
 *        运营在页面上改参数后下一通即生效（带 15s 缓存，不在媒体路径打 HTTP）。
 *
 * 生效字段：
 *   llm_provider / llm_model / llm_endpoint → 一体化 provider（ollama / bridge）
 *   transfer_dest / barge_in / record_dir    → agentConfig
 *   tts_addr                                 → NWAY TTS 兜底
 *
 * 不生效字段（有意为之）：
 *   asr_*：MiniCPM-o 一体化模型自己做 ASR，没有独立 ASR 环节
 *   vad_mode / vad_threshold：CPM 固定 passthrough（模型内置 VAD），C 侧切句只给链式 ai_agent
 *   nsb_web_* / transport / insecure：agent 回连 nsbc-web 的引导参数，只认 config.ini，
 *     避免页面写错后 agent 自己把自己锁在门外
 *   llm_api_key：CPM 走本机 Ollama / llama.cpp-omni，不需要云端 Key
 */

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/url"
	"strings"
	"sync"
	"time"
)

const (
	backendCacheTTL   = 15 * time.Second // 正常结果缓存：页面改完最多 15s 后生效
	backendErrorTTL   = 5 * time.Second  // 失败结果短缓存：404/超时后尽快重试
	backendFetchLimit = 64 << 10         // 响应体上限，防异常大包
	backendFetchTime  = 3 * time.Second  // 单次拉取超时，不能拖住建呼
)

// aiBackendCfg — /ext/v1/ai-backends 的返回结构（只含运行参数，不含凭据）
type aiBackendCfg struct {
	Name         string `json:"name"`
	Enabled      bool   `json:"enabled"`
	LLMProvider  string `json:"llm_provider"`
	LLMModel     string `json:"llm_model"`
	LLMEndpoint  string `json:"llm_endpoint"`
	ASRProvider  string `json:"asr_provider"`
	ASRAddr      string `json:"asr_addr"`
	TTSProvider  string `json:"tts_provider"`
	TTSAddr      string `json:"tts_addr"`
	TransferDest string `json:"transfer_dest"`
	BargeIn      bool   `json:"barge_in"`
	VADMode      string `json:"vad_mode"`
	VADThreshold string `json:"vad_threshold"`
	RecordDir    string `json:"record_dir"`
}

type backendCacheEntry struct {
	cfg *aiBackendCfg
	err error
	at  time.Time
}

// backendResolver — 把页面配置落到每通电话的 (cfg, provider, tts)
type backendResolver struct {
	apiBase  string
	apiToken string

	baseCfg *agentConfig
	baseLLM voiceLLM
	baseTTS *nwayTTS

	// config.ini 的启动值：页面留空时沿用它，而不是写死默认端口
	ollamaEndpoint string
	ollamaModel    string
	bridgeEndpoint string

	mu    sync.Mutex
	cache map[string]backendCacheEntry
}

func newBackendResolver(apiBase, apiToken string, baseCfg *agentConfig,
	baseLLM voiceLLM, baseTTS *nwayTTS,
	ollamaEndpoint, ollamaModel, bridgeEndpoint string) *backendResolver {
	return &backendResolver{
		apiBase:        strings.TrimRight(apiBase, "/"),
		apiToken:       apiToken,
		baseCfg:        baseCfg,
		baseLLM:        baseLLM,
		baseTTS:        baseTTS,
		ollamaEndpoint: ollamaEndpoint,
		ollamaModel:    ollamaModel,
		bridgeEndpoint: bridgeEndpoint,
		cache:          make(map[string]backendCacheEntry),
	}
}

// fetch — 按名字拉一页配置，带进程内缓存
func (r *backendResolver) fetch(name string) (*aiBackendCfg, error) {
	now := time.Now()

	r.mu.Lock()
	if e, ok := r.cache[name]; ok {
		ttl := backendCacheTTL
		if e.err != nil {
			ttl = backendErrorTTL
		}
		if now.Sub(e.at) < ttl {
			r.mu.Unlock()
			return e.cfg, e.err
		}
	}
	r.mu.Unlock()

	cfg, err := r.fetchRemote(name)

	r.mu.Lock()
	r.cache[name] = backendCacheEntry{cfg: cfg, err: err, at: time.Now()}
	r.mu.Unlock()
	return cfg, err
}

func (r *backendResolver) fetchRemote(name string) (*aiBackendCfg, error) {
	ctx, cancel := context.WithTimeout(context.Background(), backendFetchTime)
	defer cancel()

	endpoint := r.apiBase + "/ext/v1/ai-backends?name=" + url.QueryEscape(name)
	req, err := http.NewRequestWithContext(ctx, "GET", endpoint, nil)
	if err != nil {
		return nil, fmt.Errorf("new request: %w", err)
	}
	req.Header.Set("Accept", "application/json")
	if r.apiToken != "" {
		req.Header.Set("Authorization", "Bearer "+r.apiToken)
	}

	resp, err := globalHTTPClient.Do(req)
	if err != nil {
		return nil, fmt.Errorf("GET %s: %w", endpoint, err)
	}
	defer resp.Body.Close()

	raw, _ := io.ReadAll(io.LimitReader(resp.Body, backendFetchLimit))
	if resp.StatusCode != 200 {
		return nil, fmt.Errorf("GET %s → %s: %s", endpoint, resp.Status,
			truncate(strings.TrimSpace(string(raw)), 160))
	}

	var out aiBackendCfg
	if err := json.Unmarshal(raw, &out); err != nil {
		return nil, fmt.Errorf("解析 ai-backends 回包失败: %w", err)
	}
	return &out, nil
}

// resolve — backend 名 → 本通电话运行的配置。任何异常都回落到启动配置，
// 保证页面/网络出问题时通话照常进行。
func (r *backendResolver) resolve(name string) (*agentConfig, voiceLLM, *nwayTTS) {
	name = strings.TrimSpace(name)
	if name == "" {
		name = "default"
	}

	b, err := r.fetch(name)
	if err != nil {
		fmt.Printf("[backend] ⚠ '%s' 未生效（%v），沿用启动配置\n", name, err)
		return r.baseCfg, r.baseLLM, r.baseTTS
	}
	if !b.Enabled {
		fmt.Printf("[backend] ⚠ '%s' 在页面上是停用状态，沿用启动配置\n", name)
		return r.baseCfg, r.baseLLM, r.baseTTS
	}

	cfg := *r.baseCfg
	if strings.TrimSpace(b.TransferDest) != "" {
		cfg.TransferDest = strings.TrimSpace(b.TransferDest)
	}
	if strings.TrimSpace(b.RecordDir) != "" {
		cfg.RecordDir = strings.TrimSpace(b.RecordDir)
	}
	cfg.BargeIn = b.BargeIn
	/* 页面 vad_threshold：数字则下发到 C 侧 VAD（见 aiSetVadThreshold），
	 * "default"/空 保持 C 侧编译期默认值。 */
	cfg.VADThreshold = strings.TrimSpace(b.VADThreshold)

	llm := r.buildLLMFromBackend(b, cfg.TransferDest)

	tts := r.baseTTS
	/* TTS 兜底只在这一行真的按 CPM 配过（ollama/bridge）时才启用：
	 * 默认 seed 行是 provider=mock + nway:8090，若也照搬，会把 config.ini
	 * 里「未启用兜底」的部署改成每次文本回复都去连 8090。 */
	if addr := strings.TrimSpace(b.TTSAddr); addr != "" &&
		strings.EqualFold(strings.TrimSpace(b.TTSProvider), "nway") &&
		isCPMProvider(b.LLMProvider) {
		if tts == nil || tts.Addr != addr {
			tts = newNwayTTS(addr)
		}
	}

	fmt.Printf("[backend] ✅ '%s' %s | transfer=%s barge_in=%v record=%s tts=%s\n",
		name, llm.Describe(), cfg.TransferDest, cfg.BargeIn,
		orDash(cfg.RecordDir), ttsAddrOf(tts))

	return &cfg, llm, tts
}

// buildLLMFromBackend — 页面 llm_provider → 一体化 provider
//
// 只支持 ollama（/api/chat）与 bridge（llama.cpp-omni /v1/turn）：
// CPM 必须模型自己出音频，openai/doubao/qwen 这类纯文本模型接进来也没有声音。
// 其它取值（含默认 seed 的 mock）一律沿用 config.ini 的启动模式，避免默认行
// 把正在跑的部署改坏。页面留空的 endpoint/model 也回落 config.ini。
func (r *backendResolver) buildLLMFromBackend(b *aiBackendCfg, transferDest string) voiceLLM {
	switch strings.ToLower(strings.TrimSpace(b.LLMProvider)) {
	case "bridge":
		ep := strings.TrimSpace(b.LLMEndpoint)
		if ep == "" {
			ep = strings.TrimSpace(r.bridgeEndpoint)
		}
		if ep == "" {
			ep = "http://127.0.0.1:11435"
		}
		return NewCPMBridgeProvider(ep, transferDest, transferKeywords, hangupKeywords)

	case "ollama":
		ep := strings.TrimSpace(b.LLMEndpoint)
		if ep == "" {
			ep = r.ollamaEndpoint
		}
		ep = ollamaBaseEndpoint(ep)
		model := strings.TrimSpace(b.LLMModel)
		if model == "" {
			model = strings.TrimSpace(r.ollamaModel)
		}
		if model == "" {
			model = "openbmb/minicpm-o4.5"
		}
		return buildCPM(ep, model, transferDest)

	default:
		p := strings.ToLower(strings.TrimSpace(b.LLMProvider))
		if p != "" && p != "mock" {
			fmt.Printf("[backend] ⚠ llm_provider=%s 不是 ollama/bridge，CPM 无法直连，沿用启动配置 %s\n",
				b.LLMProvider, r.baseLLM.Describe())
		}
		return copyProviderWithDest(r.baseLLM, transferDest)
	}
}

// copyProviderWithDest — 页面只改了 transfer_dest、没改模型时，
// 复制一份 provider 换掉转人工目标，避免影响并发中的其它通话。
func copyProviderWithDest(base voiceLLM, transferDest string) voiceLLM {
	switch p := base.(type) {
	case *CPMOllamaProvider:
		cp := *p
		cp.TransferDest = transferDest
		return &cp
	case *CPMBridgeProvider:
		cp := *p
		cp.TransferDest = transferDest
		return &cp
	default:
		return base
	}
}

// ollamaBaseEndpoint — 页面里可能填 base 或完整 URL，统一成 base
// （CPMOllamaProvider 会自己拼 /api/chat）
func ollamaBaseEndpoint(ep string) string {
	ep = strings.TrimRight(strings.TrimSpace(ep), "/")
	if ep == "" {
		return "http://127.0.0.1:11434"
	}
	ep = strings.TrimSuffix(ep, "/api/chat")
	ep = strings.TrimSuffix(ep, "/v1")
	return ep
}

// isCPMProvider — 这一行是否按 MiniCPM-o 一体化方式配置
func isCPMProvider(provider string) bool {
	switch strings.ToLower(strings.TrimSpace(provider)) {
	case "ollama", "bridge":
		return true
	}
	return false
}

func ttsAddrOf(t *nwayTTS) string {
	if t == nil {
		return "(off)"
	}
	return t.Addr
}

func orDash(s string) string {
	if s == "" {
		return "-"
	}
	return s
}

// backendNotes — AI_SESSION_OPENED 下发的 backend 名，等 CALL_ANSWERED 消费。
// 事件顺序：dp ai app 在 INVITE resolve 阶段建 session → 先于 200 OK/ANSWER 到达。
// 万一晚到（通话已开始），只记日志不中途换 provider，避免换模型把正在进行的对话打断。
type backendNotes struct {
	mu sync.Mutex
	m  map[string]string
}

func newBackendNotes() *backendNotes {
	return &backendNotes{m: make(map[string]string)}
}

func (b *backendNotes) set(callID, name string) {
	if callID == "" || name == "" || name == "?" {
		return
	}
	b.mu.Lock()
	b.m[callID] = name
	b.mu.Unlock()
}

func (b *backendNotes) take(callID string) string {
	b.mu.Lock()
	name := b.m[callID]
	delete(b.m, callID)
	b.mu.Unlock()
	return name
}

func (b *backendNotes) drop(callID string) {
	b.mu.Lock()
	delete(b.m, callID)
	b.mu.Unlock()
}
