// Package provider 实现 ProviderPool — ASR / LLM / TTS 三类 provider 的多实例、主备、熔断、fallback。
// 复用简易版 nasr-client / ntts-client 的 TCP nway 协议（真实实现从简易版 main.go 搬过来）。
package provider

import (
	"context"
	"fmt"
	"sync"
	"sync/atomic"
	"time"

	"github.com/sony/gobreaker"
)

// =============================================================================
// Data Structures
// =============================================================================

type ProviderType string

const (
	ProviderASR ProviderType = "asr"
	ProviderLLM ProviderType = "llm"
	ProviderTTS ProviderType = "tts"
)

type ProviderConfig struct {
	Name       string         `json:"name"`
	Type       ProviderType   `json:"type"`
	Driver     string         `json:"driver"`      // nway|ollama|openai_chat|elevenlabs
	Address    string         `json:"address"`     // TCP addr or URL
	APIKey     string         `json:"api_key"`
	Weight     int            `json:"weight"`
	Priority   int            `json:"priority"`
	Enabled    bool           `json:"enabled"`
	RateLimit  int            `json:"rate_limit"`  // QPS, 0=unlimited
	Options    map[string]any `json:"options"`
}

type ProviderState struct {
	Config      ProviderConfig
	Failures    atomic.Int64
	LastFailAt  atomic.Pointer[time.Time]
	Breaker     *gobreaker.CircuitBreaker
	Impl        Provider // 具体实现（如 NWayASR / OllamaLLM）
}

// Provider 统一接口
type Provider interface {
	Name() string
	Type() ProviderType
	Ready(ctx context.Context) error
}

type ASRProvider interface {
	Provider
	Recognize(ctx context.Context, audio []byte) (string, error)
}

type LLMProvider interface {
	Provider
	Chat(ctx context.Context, systemPrompt, userText string, history [][]string, temperature float64) (string, error)
}

type TTSProvider interface {
	Provider
	Synthesize(ctx context.Context, text string) ([]byte, error)
}

// TTSStreamer — 可选流式合成能力。实现该接口的 Provider 可边合成边把 PCM16_LE
// 8kHz 分块推给 onChunk，让播放器在首包到达时就开始出声，而不是等整段合成完。
// onChunk 返回非 nil 错误表示消费方要求中止（barge-in / 会话结束），实现应立即停。
// 未实现该接口的 Provider 由调用方回退到 Synthesize 一次性合成。
type TTSStreamer interface {
	SynthesizeStream(ctx context.Context, text string, onChunk func(pcm []byte) error) error
}

// =============================================================================
// ProviderPool
// =============================================================================

type ProviderPool struct {
	providers map[ProviderType][]*ProviderState
	mu        sync.RWMutex
}

func NewProviderPool() *ProviderPool {
	return &ProviderPool{providers: make(map[ProviderType][]*ProviderState)}
}

var errNoHealthy = fmt.Errorf("no healthy provider")

func (p *ProviderPool) Register(cfg ProviderConfig, impl Provider) error {
	if cfg.Priority == 0 {
		cfg.Priority = 1
	}
	if cfg.Weight == 0 {
		cfg.Weight = 1
	}

	cb := gobreaker.NewCircuitBreaker(gobreaker.Settings{
		Name:        fmt.Sprintf("ai_agent_%s_%s", cfg.Type, cfg.Name),
		MaxRequests: 5,
		Interval:    30 * time.Second,
		Timeout:     10 * time.Second,
		ReadyToTrip: func(counts gobreaker.Counts) bool {
			failureRatio := float64(counts.TotalFailures) / float64(counts.Requests)
			return counts.Requests >= 3 && failureRatio >= 0.6
		},
	})

	state := &ProviderState{
		Config:  cfg,
		Breaker: cb,
		Impl:    impl,
	}

	p.mu.Lock()
	p.providers[cfg.Type] = append(p.providers[cfg.Type], state)
	p.mu.Unlock()
	return nil
}

// pickFrom — 和 nsbc rt_select 选路逻辑一致：priority 升序 + breaker open 跳过 + enabled 跳过
func (p *ProviderPool) pickFrom(ctx context.Context, states []*ProviderState) (*ProviderState, error) {
	var best *ProviderState
	bestPriority := 0
	now := time.Now()

	for _, s := range states {
		if !s.Config.Enabled {
			continue
		}
		// Breaker Open → 跳过
		if s.Breaker.State() == gobreaker.StateOpen {
			continue
		}
		// Ready 检查（带 timeout）
		readyCtx, cancel := context.WithTimeout(ctx, 2*time.Second)
		if err := s.Impl.Ready(readyCtx); err != nil {
			cancel()
			continue
		}
		cancel()

		// Priority 最小者胜出；同 priority 选 weight 最大（简单替代散列）
		if best == nil || s.Config.Priority < bestPriority ||
			(s.Config.Priority == bestPriority && s.Config.Weight > best.Config.Weight) {
			best = s
			bestPriority = s.Config.Priority
		}
	}
	if best == nil {
		return nil, errNoHealthy
	}
	_ = now
	return best, nil
}

func (p *ProviderPool) GetASR(ctx context.Context) (ASRProvider, error) {
	p.mu.RLock()
	states := p.providers[ProviderASR]
	p.mu.RUnlock()
	ps, err := p.pickFrom(ctx, states)
	if err != nil {
		return nil, err
	}
	if asr, ok := ps.Impl.(ASRProvider); ok {
		return asr, nil
	}
	return nil, fmt.Errorf("provider %s not ASR", ps.Config.Name)
}

func (p *ProviderPool) GetLLM(ctx context.Context) (LLMProvider, error) {
	p.mu.RLock()
	states := p.providers[ProviderLLM]
	p.mu.RUnlock()
	ps, err := p.pickFrom(ctx, states)
	if err != nil {
		return nil, err
	}
	if llm, ok := ps.Impl.(LLMProvider); ok {
		return llm, nil
	}
	return nil, fmt.Errorf("provider %s not LLM", ps.Config.Name)
}

func (p *ProviderPool) GetTTS(ctx context.Context) (TTSProvider, error) {
	p.mu.RLock()
	states := p.providers[ProviderTTS]
	p.mu.RUnlock()
	ps, err := p.pickFrom(ctx, states)
	if err != nil {
		return nil, err
	}
	if tts, ok := ps.Impl.(TTSProvider); ok {
		return tts, nil
	}
	return nil, fmt.Errorf("provider %s not TTS", ps.Config.Name)
}

// HealthCheck — 返回所有 provider 状态
func (p *ProviderPool) HealthCheck(ctx context.Context) map[string]map[string]string {
	p.mu.RLock()
	defer p.mu.RUnlock()
	result := make(map[string]map[string]string)
	for pt, states := range p.providers {
		for _, s := range states {
			key := string(pt) + "/" + s.Config.Name
			result[key] = map[string]string{
				"enabled":  fmt.Sprintf("%v", s.Config.Enabled),
				"breaker":  s.Breaker.State().String(),
				"priority": fmt.Sprintf("%d", s.Config.Priority),
			}
		}
	}
	return result
}
