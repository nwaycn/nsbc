// Package provider — OpenAI 兼容 /v1/chat/completions 驱动。
//
// 接口: provider.LLMProvider
//
//	Chat(ctx, systemPrompt, userText, history, temperature) (string, error)
//
// 覆盖: OpenAI / DeepSeek / 通义 / one-api / vLLM / LM Studio 等一切
// OpenAI 兼容网关（它们都实现 POST {endpoint} + choices[0].message.content）。
//
// 依赖: 纯 stdlib。熔断由 ProviderPool.gobreaker 统一管理。
package provider

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"log/slog"
	"net"
	"net/http"
	"strings"
	"time"
)

const (
	openaiDefaultEndpoint = "https://api.openai.com/v1/chat/completions"
	openaiDefaultModel    = "gpt-4o-mini"
	openaiTimeout         = 30 * time.Second
)

// OpenAICompatLLM — OpenAI 兼容 chat completions 同步模式（stream=false）
type OpenAICompatLLM struct {
	Endpoint string
	Model    string
	APIKey   string
	Timeout  time.Duration
	client   *http.Client
}

func NewOpenAICompatLLM(endpoint, model, apiKey string) *OpenAICompatLLM {
	if endpoint == "" {
		endpoint = openaiDefaultEndpoint
	}
	if model == "" {
		model = openaiDefaultModel
	}
	transport := &http.Transport{
		DialContext:         (&net.Dialer{Timeout: 5 * time.Second}).DialContext,
		TLSHandshakeTimeout: 5 * time.Second,
		MaxIdleConns:        4,
		IdleConnTimeout:     30 * time.Second,
	}
	return &OpenAICompatLLM{
		Endpoint: endpoint,
		Model:    model,
		APIKey:   apiKey,
		Timeout:  openaiTimeout,
		client: &http.Client{
			Timeout:   openaiTimeout,
			Transport: transport,
		},
	}
}

func (o *OpenAICompatLLM) Name() string       { return "openai-compat-" + o.Model }
func (o *OpenAICompatLLM) Type() ProviderType { return ProviderLLM }

// NewOpenAICompatLLMWithTimeout — 与 NewOpenAICompatLLM 相同，但可指定单次请求超时。
// 话术生成一次要吐上千 token，30s 默认值不够（实测 deepseek-chat 单批 8 节点 30–60s）。
func NewOpenAICompatLLMWithTimeout(endpoint, model, apiKey string, timeout time.Duration) *OpenAICompatLLM {
	o := NewOpenAICompatLLM(endpoint, model, apiKey)
	if timeout > 0 {
		o.Timeout = timeout
		if o.client != nil {
			o.client.Timeout = timeout
		}
	}
	return o
}

// Ready — TCP dial（host:port）探活，比完整 HTTP 请求轻量。
func (o *OpenAICompatLLM) Ready(ctx context.Context) error {
	hostPort := dialHostPort(o.Endpoint)
	dialer := net.Dialer{Timeout: 2 * time.Second}
	conn, err := dialer.DialContext(ctx, "tcp", hostPort)
	if err != nil {
		return fmt.Errorf("openai-compat tcp %s: %w", hostPort, err)
	}
	return conn.Close()
}

type openaiMessage struct {
	Role    string `json:"role"`
	Content string `json:"content"`
}

type openaiRequest struct {
	Model       string          `json:"model"`
	Messages    []openaiMessage `json:"messages"`
	Temperature float64         `json:"temperature,omitempty"`
	Stream      bool            `json:"stream"`
}

type openaiResponse struct {
	Choices []struct {
		Message struct {
			Content string `json:"content"`
		} `json:"message"`
		FinishReason string `json:"finish_reason"`
	} `json:"choices"`
	Error *struct {
		Message string `json:"message"`
		Type    string `json:"type"`
	} `json:"error,omitempty"`
}

// Chat — provider.LLMProvider 接口实现
func (o *OpenAICompatLLM) Chat(ctx context.Context, systemPrompt, userText string, history [][]string, temperature float64) (string, error) {
	msgs := make([]openaiMessage, 0, 2+len(history))
	if systemPrompt != "" {
		msgs = append(msgs, openaiMessage{Role: "system", Content: systemPrompt})
	}
	for _, h := range history {
		if len(h) >= 2 {
			msgs = append(msgs, openaiMessage{Role: h[0], Content: h[1]})
		}
	}
	if userText != "" {
		msgs = append(msgs, openaiMessage{Role: "user", Content: userText})
	}

	body := openaiRequest{
		Model:       o.Model,
		Messages:    msgs,
		Temperature: temperature,
		Stream:      false,
	}
	payload, err := json.Marshal(body)
	if err != nil {
		return "", fmt.Errorf("marshal: %w", err)
	}

	req, err := http.NewRequestWithContext(ctx, "POST", o.Endpoint, bytes.NewReader(payload))
	if err != nil {
		return "", fmt.Errorf("request: %w", err)
	}
	req.Header.Set("Content-Type", "application/json")
	if o.APIKey != "" {
		req.Header.Set("Authorization", "Bearer "+o.APIKey)
	}

	hc := o.client
	if hc == nil {
		hc = http.DefaultClient
	}
	resp, err := hc.Do(req)
	if err != nil {
		slog.Warn("openai-compat chat failed", "err", err, "endpoint", o.Endpoint)
		return "", fmt.Errorf("openai-compat POST %s: %w", o.Endpoint, err)
	}
	defer resp.Body.Close()

	respBody, err := io.ReadAll(io.LimitReader(resp.Body, 8<<20))
	if err != nil {
		return "", fmt.Errorf("read body: %w", err)
	}
	if resp.StatusCode != http.StatusOK {
		slog.Warn("openai-compat http error", "status", resp.StatusCode,
			"body", string(respBody[:min(len(respBody), 300)]))
		return "", fmt.Errorf("openai-compat HTTP %d: %s", resp.StatusCode,
			string(respBody[:min(len(respBody), 200)]))
	}

	var blob openaiResponse
	if err := json.Unmarshal(respBody, &blob); err != nil {
		return "", fmt.Errorf("unmarshal: %w (body=%s)", err, string(respBody[:min(len(respBody), 200)]))
	}
	if blob.Error != nil {
		return "", fmt.Errorf("openai-compat error: %s", blob.Error.Message)
	}
	if len(blob.Choices) == 0 {
		return "", fmt.Errorf("openai-compat empty choices")
	}
	return strings.TrimSpace(blob.Choices[0].Message.Content), nil
}

// dialHostPort — 从 endpoint 提 host:port，缺端口按 scheme 补 443/80
func dialHostPort(endpoint string) string {
	host := extractHost(endpoint)
	if host == "" {
		return "api.openai.com:443"
	}
	if _, _, err := net.SplitHostPort(host); err == nil {
		return host
	}
	if strings.HasPrefix(strings.ToLower(endpoint), "https://") {
		return net.JoinHostPort(host, "443")
	}
	return net.JoinHostPort(host, "80")
}
