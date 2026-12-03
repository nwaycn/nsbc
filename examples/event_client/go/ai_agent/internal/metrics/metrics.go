// Package metrics 定义所有 Prometheus 指标。用 promauto 在 init() 里自注册，
// 任何包 import metrics 就自动把指标挂到 /metrics。
package metrics

import (
	"github.com/prometheus/client_golang/prometheus"
	"github.com/prometheus/client_golang/prometheus/promauto"
)

// =============================================================================
// Convergence 收敛
// =============================================================================

var (
	BoundaryHitsTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ai_agent_boundary_hits_total",
		Help: "话术收敛拦截次数",
	}, []string{"tenant", "type", "action", "scenario"})
)

// =============================================================================
// Campaign / Outbound 外呼
// =============================================================================

var (
	CampaignCallsTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ai_agent_campaign_calls_total",
		Help: "外呼任务发起次数",
	}, []string{"tenant", "campaign", "result"})

	SessionsActive = promauto.NewGaugeVec(prometheus.GaugeOpts{
		Name: "ai_agent_sessions_active",
		Help: "当前活跃会话数",
	}, []string{"tenant", "direction"})
)

// =============================================================================
// LLM / ASR / TTS Provider
// =============================================================================

var (
	LLMCallsTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ai_agent_llm_calls_total",
		Help: "LLM 调用次数",
	}, []string{"tenant", "scenario", "skill", "provider", "result"})

	LLMLatencySeconds = promauto.NewHistogramVec(prometheus.HistogramOpts{
		Name:    "ai_agent_llm_latency_seconds",
		Help:    "LLM 调用延迟",
		Buckets: []float64{0.1, 0.25, 0.5, 1, 2, 4, 8},
	}, []string{"tenant", "scenario", "skill", "provider"})

	ASRCallsTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ai_agent_asr_calls_total",
		Help: "ASR 调用次数",
	}, []string{"tenant", "provider", "result"})

	TTSCallsTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ai_agent_tts_calls_total",
		Help: "TTS 调用次数",
	}, []string{"tenant", "provider", "result"})
)

// =============================================================================
// Line Group / Trunk Health
// =============================================================================

var (
	LineGroupUtilization = promauto.NewGaugeVec(prometheus.GaugeOpts{
		Name: "ai_agent_line_group_utilization",
		Help: "线路组并发使用率 active/limit",
	}, []string{"tenant", "group"})

	TrunkHealthStatus = promauto.NewGaugeVec(prometheus.GaugeOpts{
		Name: "ai_agent_trunk_health",
		Help: "Trunk 健康状态 1=healthy 0=unhealthy 2=full",
	}, []string{"tenant", "trunk", "status"})
)

// =============================================================================
// Admin API HTTP
// =============================================================================

var (
	HTTPRequestsTotal = promauto.NewCounterVec(prometheus.CounterOpts{
		Name: "ai_agent_http_requests_total",
		Help: "Admin API 请求次数",
	}, []string{"method", "path", "status"})

	HTTPLatencySeconds = promauto.NewHistogramVec(prometheus.HistogramOpts{
		Name:    "ai_agent_http_latency_seconds",
		Help:    "Admin API 延迟",
		Buckets: []float64{0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5},
	}, []string{"method", "path"})
)

// =============================================================================
// Provider Pool Breaker 熔断器
// =============================================================================

var (
	ProviderBreakerState = promauto.NewGaugeVec(prometheus.GaugeOpts{
		Name: "ai_agent_provider_breaker_state",
		Help: "Provider 熔断器状态 1=closed 2=open 3=half-open",
	}, []string{"tenant", "provider_type", "provider_name"})
)
