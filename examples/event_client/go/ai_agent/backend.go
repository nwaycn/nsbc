package main

/*
 * backend.go — 页面「AI Backends」运行期配置（链式 ASR → LLM → TTS 版）
 *
 * 与 ai_agent_cpm/backend.go 同源：页面配置落在 nsbc-web 的 ai_backends 表，
 * /api/v1/* 走 JWT RBAC 外部 agent 拿不到，所以统一走
 * GET /ext/v1/ai-backends?name=xxx（ext Key 鉴权）。
 *
 * 生效字段：
 *   asr_provider / asr_addr   → NWAYASR / WhisperASR
 *   llm_provider / llm_model / llm_endpoint / llm_api_key → OllamaLLM
 *   tts_provider / tts_addr   → NWAYTTS（nway）
 *   transfer_dest / barge_in / vad_mode / record_dir → handleCall 参数
 *
 * 不支持的值（edge / aliyun / tencent / 各种云端 ASR）保持 config 侧启动值并只告警一次。
 * 任何异常（404 / 网络 / 停用）都回落启动配置，保证通话不中断。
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
	agentBackendCacheTTL   = 15 * time.Second
	agentBackendErrorTTL   = 5 * time.Second
	agentBackendFetchLimit = 64 << 10
	agentBackendFetchTime  = 3 * time.Second
)

// agentTransferKeywords — LLM 结构化输出的转人工关键词（与 ai_agent_cpm 对齐）
var agentTransferKeywords = []string{"转人工", "人工", "客服", "人工服务", "找人工", "转客服",
	"agent", "human", "operator", "representative"}

// aiBackendCfg — /ext/v1/ai-backends 的返回结构
type aiBackendCfg struct {
	Name         string `json:"name"`
	Enabled      bool   `json:"enabled"`
	LLMProvider  string `json:"llm_provider"`
	LLMModel     string `json:"llm_model"`
	LLMEndpoint  string `json:"llm_endpoint"`
	LLMApiKey    string `json:"llm_api_key"`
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

// callProfile — 一通电话实际使用的参数与 provider 组合
type callProfile struct {
	transferDest string
	bargeIn      bool
	bargeInRMS   int
	recordDir    string
	vadMode      string
	asr          ASRProvider
	llm          LLMProvider
	tts          TTSProvider
}

// backendDefaults — 命令行启动值（页面留空 / 不支持时回落）
type backendDefaults struct {
	apiBase  string
	apiToken string

	asrName     string
	apiKeyASR   string
	nwayASRAddr string
	nasrClient  string

	llmName     string
	apiKeyLLM   string
	llmEndpoint string
	llmModel    string

	ttsName     string
	apiKeyTTS   string
	ttsVoiceID  string
	nwayTTSAddr string

	transferDest string
	bargeIn      bool
	bargeInRMS   int
	recordDir    string
	vadMode      string
}

type agentBackendCacheEntry struct {
	cfg *aiBackendCfg
	err error
	at  time.Time
}

type agentBackendResolver struct {
	d backendDefaults

	mu     sync.Mutex
	cache  map[string]agentBackendCacheEntry
	warned map[string]bool
}

func newAgentBackendResolver(d backendDefaults) *agentBackendResolver {
	return &agentBackendResolver{
		d:      d,
		cache:  make(map[string]agentBackendCacheEntry),
		warned: make(map[string]bool),
	}
}

// baseProfile — 完全按启动参数构建（页面不可用时用它）
func (r *agentBackendResolver) baseProfile() callProfile {
	return callProfile{
		transferDest: r.d.transferDest,
		bargeIn:      r.d.bargeIn,
		bargeInRMS:   r.d.bargeInRMS,
		recordDir:    r.d.recordDir,
		vadMode:      r.d.vadMode,
		asr:          buildASR(r.d.asrName, r.d.apiKeyASR, r.d.nwayASRAddr, r.d.nasrClient),
		llm:          buildLLM(r.d.llmName, r.d.transferDest, r.d.apiKeyLLM, r.d.llmEndpoint, r.d.llmModel, agentTransferKeywords),
		tts:          buildTTS(r.d.ttsName, r.d.apiKeyTTS, r.d.ttsVoiceID, r.d.nwayTTSAddr),
	}
}

// resolve — backend 名 → 本通电话的 (参数 + ASR/LLM/TTS)
func (r *agentBackendResolver) resolve(name string) callProfile {
	base := r.baseProfile()

	name = strings.TrimSpace(name)
	if name == "" {
		name = "default"
	}

	b, err := r.fetch(name)
	if err != nil {
		fmt.Printf("[backend] ⚠ '%s' 未生效（%v），沿用启动配置\n", name, err)
		return base
	}
	if !b.Enabled {
		fmt.Printf("[backend] ⚠ '%s' 在页面上是停用状态，沿用启动配置\n", name)
		return base
	}

	p := base
	if v := strings.TrimSpace(b.TransferDest); v != "" {
		p.transferDest = v
	}
	if v := strings.TrimSpace(b.RecordDir); v != "" {
		p.recordDir = v
	}
	if v := strings.TrimSpace(b.VADMode); v != "" {
		p.vadMode = v
	}
	p.bargeIn = b.BargeIn

	p.asr = r.buildASR(b)
	p.llm = r.buildLLM(b, p.transferDest)
	p.tts = r.buildTTS(b)

	fmt.Printf("[backend] ✅ '%s' ASR=%s LLM=%s TTS=%s | transfer=%s barge_in=%v vad=%s record=%s\n",
		name, providerName(p.asr), providerName(p.llm), providerName(p.tts),
		p.transferDest, p.bargeIn, p.vadMode, orDashStr(p.recordDir))
	return p
}

// ---------- HTTP 拉取 ----------

func (r *agentBackendResolver) fetch(name string) (*aiBackendCfg, error) {
	now := time.Now()

	r.mu.Lock()
	if e, ok := r.cache[name]; ok {
		ttl := agentBackendCacheTTL
		if e.err != nil {
			ttl = agentBackendErrorTTL
		}
		if now.Sub(e.at) < ttl {
			r.mu.Unlock()
			return e.cfg, e.err
		}
	}
	r.mu.Unlock()

	cfg, err := r.fetchRemote(name)

	r.mu.Lock()
	r.cache[name] = agentBackendCacheEntry{cfg: cfg, err: err, at: time.Now()}
	r.mu.Unlock()
	return cfg, err
}

func (r *agentBackendResolver) fetchRemote(name string) (*aiBackendCfg, error) {
	ctx, cancel := context.WithTimeout(context.Background(), agentBackendFetchTime)
	defer cancel()

	endpoint := strings.TrimRight(r.d.apiBase, "/") + "/ext/v1/ai-backends?name=" + url.QueryEscape(name)
	req, err := http.NewRequestWithContext(ctx, "GET", endpoint, nil)
	if err != nil {
		return nil, fmt.Errorf("new request: %w", err)
	}
	req.Header.Set("Accept", "application/json")
	if r.d.apiToken != "" {
		req.Header.Set("Authorization", "Bearer "+r.d.apiToken)
	}

	resp, err := globalHTTPClient.Do(req)
	if err != nil {
		return nil, fmt.Errorf("GET %s: %w", endpoint, err)
	}
	defer resp.Body.Close()

	raw, _ := io.ReadAll(io.LimitReader(resp.Body, agentBackendFetchLimit))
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

// ---------- provider 构建 ----------

func (r *agentBackendResolver) buildASR(b *aiBackendCfg) ASRProvider {
	provider := strings.ToLower(strings.TrimSpace(b.ASRProvider))
	switch provider {
	case "nway":
		addr := strings.TrimSpace(b.ASRAddr)
		if addr == "" {
			addr = r.d.nwayASRAddr
		}
		return buildASR("nway", "", addr, r.d.nasrClient)

	case "whisper":
		return buildASR("whisper", r.d.apiKeyASR, "", "")

	case "", "mock":
		// 默认 seed 行 = nway，但空值/ mock 视为「没配」，保持启动值

	default:
		r.warnOnce("asr:"+provider,
			"[backend] ⚠ asr_provider=%s 暂不支持，沿用启动配置（%s）", b.ASRProvider, r.d.asrName)
	}
	return buildASR(r.d.asrName, r.d.apiKeyASR, r.d.nwayASRAddr, r.d.nasrClient)
}

func (r *agentBackendResolver) buildLLM(b *aiBackendCfg, transferDest string) LLMProvider {
	provider := strings.ToLower(strings.TrimSpace(b.LLMProvider))

	model := strings.TrimSpace(b.LLMModel)
	if model == "" {
		model = r.d.llmModel
	}
	key := strings.TrimSpace(b.LLMApiKey)
	if key == "" {
		key = r.d.apiKeyLLM
	}

	switch provider {
	case "ollama":
		return buildLLM("ollama", transferDest, key,
			chatEndpoint(b.LLMEndpoint, "ollama", r.d.llmEndpoint), model, agentTransferKeywords)

	case "openai", "doubao", "qwen", "deepseek":
		return buildLLM("openai_chat", transferDest, key,
			chatEndpoint(b.LLMEndpoint, "openai", r.d.llmEndpoint), model, agentTransferKeywords)

	case "intent", "intent_svc", "nqwen":
		// testing环境.md — nQwen/dist/intent-svc POST :18880/classify
		ep := strings.TrimSpace(b.LLMEndpoint)
		if ep == "" {
			ep = r.d.llmEndpoint
		}
		if ep == "" {
			ep = "http://127.0.0.1:18880/classify"
		}
		return buildLLM("intent", transferDest, key, ep, model, agentTransferKeywords)

	case "", "mock":
		// 保持启动驱动，但转人工目标要跟着本通配置走

	default:
		r.warnOnce("llm:"+provider,
			"[backend] ⚠ llm_provider=%s 暂不支持，沿用启动配置（%s）", b.LLMProvider, r.d.llmName)
	}
	return buildLLM(r.d.llmName, transferDest, r.d.apiKeyLLM, r.d.llmEndpoint, r.d.llmModel, agentTransferKeywords)
}

func (r *agentBackendResolver) buildTTS(b *aiBackendCfg) TTSProvider {
	provider := strings.ToLower(strings.TrimSpace(b.TTSProvider))
	switch provider {
	case "nway":
		addr := strings.TrimSpace(b.TTSAddr)
		if addr == "" {
			addr = r.d.nwayTTSAddr
		}
		return buildTTS("nway", "", "", addr)

	case "elevenlabs":
		return buildTTS("elevenlabs", r.d.apiKeyTTS, r.d.ttsVoiceID, "")

	case "", "mock":
		// 视为「没配」，保持启动值

	default:
		r.warnOnce("tts:"+provider,
			"[backend] ⚠ tts_provider=%s 暂不支持，沿用启动配置（%s）", b.TTSProvider, r.d.ttsName)
	}
	return buildTTS(r.d.ttsName, r.d.apiKeyTTS, r.d.ttsVoiceID, r.d.nwayTTSAddr)
}

// chatEndpoint — 页面可能填 base（http://host:11434 / https://api.openai.com/v1），
// 也可能填完整 chat URL，这里统一成 OllamaLLM.Chat 能直接 POST 的地址。
func chatEndpoint(raw, driver, fallback string) string {
	ep := strings.TrimSpace(raw)
	if ep == "" {
		ep = strings.TrimSpace(fallback)
	}
	if ep == "" {
		if driver == "ollama" {
			return "http://localhost:11434/api/chat"
		}
		return "http://localhost:11434/v1/chat/completions"
	}

	low := strings.ToLower(ep)
	if strings.HasSuffix(low, "/api/chat") || strings.HasSuffix(low, "/chat/completions") {
		return ep
	}
	ep = strings.TrimRight(ep, "/")
	if driver == "ollama" {
		return ep + "/api/chat"
	}
	if strings.HasSuffix(strings.ToLower(ep), "/v1") {
		return ep + "/chat/completions"
	}
	return ep + "/v1/chat/completions"
}

// ---------- 小工具 ----------

func (r *agentBackendResolver) warnOnce(key, format string, args ...interface{}) {
	r.mu.Lock()
	done := r.warned[key]
	if !done {
		r.warned[key] = true
	}
	r.mu.Unlock()
	if !done {
		fmt.Printf(format+"\n", args...)
	}
}

func providerName(p interface{}) string {
	switch v := p.(type) {
	case *MockASR:
		return "asr:mock"
	case *WhisperASR:
		return "asr:whisper"
	case *NWAYASR:
		return "asr:nway " + v.Addr
	case *MockLLM:
		return "llm:mock"
	case *OllamaLLM:
		return "llm:" + defaultStr(v.Driver, "ollama") + " model=" + defaultStr(v.Model, "?")
	case *MockTTS:
		return "tts:mock"
	case *ElevenLabsTTS:
		return "tts:elevenlabs"
	case *NWAYTTS:
		return "tts:nway " + v.Addr
	}
	return fmt.Sprintf("%T", p)
}

func orDashStr(s string) string {
	if s == "" {
		return "-"
	}
	return s
}

// backendNotes — AI_SESSION_OPENED 下发的 backend 名，等 CALL_ANSWERED 消费。
// 事件顺序：C 侧 dp ai app 在 INVITE resolve 阶段建 session → 先于 answer 事件。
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
