// Package provider — OllamaLLM — 本地/自建 Ollama /api/chat REST 驱动。
//
// 接口: provider.LLMProvider
//   Chat(ctx, systemPrompt, userText, history, temperature) (string, error)
//
// 请求体 (stream=false, 同步等待完整回复):
//   { model, stream:false, messages: [{role,content}, ...], options:{temperature} }
//
// 响应: message.content 字段直接就是 AI 回复文本。
//
// 依赖: 纯 stdlib (net/http + encoding/json) — 不需要外部包。
// 熔断: 由 ProviderPool.gobreaker 统一管理，本驱动只管 Ready + Chat。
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
	"time"
)

const (
	ollamaDefaultEndpoint = "http://localhost:11434/api/chat"
	ollamaDefaultModel    = "llama3.1:8b"
	ollamaTimeout         = 30 * time.Second
)

// OllamaLLM — POST /api/chat 同步模式
type OllamaLLM struct {
	Endpoint string
	Model    string
	APIKey   string
	Timeout  time.Duration
	client   *http.Client
}

func NewOllamaLLM(endpoint, model, apiKey string) *OllamaLLM {
	if endpoint == "" {
		endpoint = ollamaDefaultEndpoint
	}
	if model == "" {
		model = ollamaDefaultModel
	}
	transport := &http.Transport{
		DialContext:         (&net.Dialer{Timeout: 3 * time.Second}).DialContext,
		TLSHandshakeTimeout: 3 * time.Second,
		// 连接复用: Ollama 本地长连接 ok，公网服务也 keep-alive
		MaxIdleConns: 4,
		IdleConnTimeout: 30 * time.Second,
	}
	return &OllamaLLM{
		Endpoint: endpoint,
		Model:    model,
		APIKey:   apiKey,
		Timeout:  ollamaTimeout,
		client: &http.Client{
			Timeout:   ollamaTimeout,
			Transport: transport,
		},
	}
}

func (o *OllamaLLM) Name() string             { return "ollama-" + o.Model }
func (o *OllamaLLM) Type() ProviderType { return ProviderLLM }

// Ready — TCP dial + HTTP HEAD / 健康检查
func (o *OllamaLLM) Ready(ctx context.Context) error {
	// 从 endpoint 提取 host:port 做 TCP dial（比完整 HTTP 请求快）
	// 如果 dial 通，HTTP 大概率也通
	urlHost := extractHost(o.Endpoint)
	if urlHost == "" {
		urlHost = "localhost:11434"
	}
	dialer := net.Dialer{Timeout: 2 * time.Second}
	conn, err := dialer.DialContext(ctx, "tcp", urlHost)
	if err != nil {
		return fmt.Errorf("ollama tcp %s: %w", urlHost, err)
	}
	return conn.Close()
}

// ollamaMessage — /api/chat messages 元素
type ollamaMessage struct {
	Role    string `json:"role"`
	Content string `json:"content"`
}

// ollamaRequest — 请求体
type ollamaRequest struct {
	Model    string          `json:"model"`
	Stream   bool            `json:"stream"`
	Messages []ollamaMessage `json:"messages"`
	Options  map[string]any  `json:"options,omitempty"`
}

// ollamaResponse — 响应体 (只关心 message.content)
type ollamaResponse struct {
	Message struct {
		Content string `json:"content"`
	} `json:"message"`
	Done   bool   `json:"done"`
	Error  string `json:"error,omitempty"`
}

// Chat — provider.LLMProvider 接口实现
//
// systemPrompt: 作为 messages[0] role=system
// userText:      作为最后一条 role=user
// history:       [][]string{role, content} 格式，插到 system 和 user 之间
// temperature:   写进 options.temperature (ollama 选项)
func (o *OllamaLLM) Chat(ctx context.Context, systemPrompt, userText string, history [][]string, temperature float64) (string, error) {
	msgs := make([]ollamaMessage, 0, 2+len(history))
	if systemPrompt != "" {
		msgs = append(msgs, ollamaMessage{Role: "system", Content: systemPrompt})
	}
	for _, h := range history {
		if len(h) >= 2 {
			msgs = append(msgs, ollamaMessage{Role: h[0], Content: h[1]})
		}
	}
	if userText != "" {
		msgs = append(msgs, ollamaMessage{Role: "user", Content: userText})
	}

	body := ollamaRequest{
		Model:    o.Model,
		Stream:   false,
		Messages: msgs,
	}
	if temperature > 0 {
		body.Options = map[string]any{"temperature": temperature}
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
		slog.Warn("ollama chat failed", "err", err, "endpoint", o.Endpoint)
		return "", fmt.Errorf("ollama POST %s: %w", o.Endpoint, err)
	}
	defer resp.Body.Close()

	respBody, err := io.ReadAll(io.LimitReader(resp.Body, 8<<20)) // 8MB 上限
	if err != nil {
		return "", fmt.Errorf("read body: %w", err)
	}

	if resp.StatusCode != http.StatusOK {
		slog.Warn("ollama http error", "status", resp.StatusCode, "body", string(respBody[:min(len(respBody), 300)]))
		return "", fmt.Errorf("ollama HTTP %d", resp.StatusCode)
	}

	var blob ollamaResponse
	if err := json.Unmarshal(respBody, &blob); err != nil {
		return "", fmt.Errorf("unmarshal: %w (body=%s)", err, string(respBody[:min(len(respBody), 200)]))
	}
	if blob.Error != "" {
		return "", fmt.Errorf("ollama error: %s", blob.Error)
	}
	return blob.Message.Content, nil
}

// extractHost — 从 "http://host:port/path" 提取 host:port
func extractHost(endpoint string) string {
	// 去掉 scheme
	s := endpoint
	if i := indexOf(s, "://"); i >= 0 {
		s = s[i+3:]
	}
	// 去掉 path
	if i := indexOf(s, "/"); i >= 0 {
		s = s[:i]
	}
	return s
}

func indexOf(s, substr string) int {
	for i := 0; i+len(substr) <= len(s); i++ {
		if s[i:i+len(substr)] == substr {
			return i
		}
	}
	return -1
}

func min(a, b int) int {
	if a < b {
		return a
	}
	return b
}
