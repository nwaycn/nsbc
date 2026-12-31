// embedding.go — 文本向量化（pgvector 真语义检索的输入端）。
//
// 设计原则：
//  1. 零外部依赖：默认复用本机 ollama（已装 qwen2.5-coder:7b），不需要 API Key，
//     因此不受 NSBC_LLM_MASTER_KEY 未配置的影响。
//  2. 失败可降级：Embed 出错时上层（kb_repo / rag.go）必须能退回 2-gram 关键词检索，
//     绝不能让向量服务不可用拖垮通话链路。
//  3. 熔断：连续失败后 30s 内直接短路，避免每轮对话都等满超时。
package pg

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"strconv"
	"strings"
	"sync"
	"time"
)

// 向量化默认使用本机 ollama（pgvector 需要固定维度的向量模型）。
// 注意：这是「向量化模型」，与「模型配置」(/llm-profiles) 里的对话模型是两回事，
// DeepSeek 等对话 API 不提供 embedding 接口，因此这里用本地常驻模型。
// 如需更换，直接改下面两个常量并重新编译，不引入环境变量。
const (
	embedDefaultAddr  = "http://127.0.0.1:11434"
	embedDefaultModel = "qwen2.5-coder:7b"

	// EmbeddingDim 必须与 knowledge_chunks.embedding 列维度一致（schema.go）。
	EmbeddingDim = 3584

	// 检索侧超时：通话链路里只允许等这么久，超时即降级关键词检索。
	embedQueryTimeout = 1500 * time.Millisecond
	// 索引侧超时：离线操作，可以慢一些。
	embedIndexTimeout = 120 * time.Second
	// 熔断冷却：失败后这段时间内不再尝试。
	embedBreakerCooldown = 30 * time.Second
)

// EmbeddingProvider 向量化能力。索引与检索必须使用同一模型，否则分数不可比。
type EmbeddingProvider interface {
	ModelName() string
	Dim() int
	// Embed 批量向量化；返回切片顺序与入参一致。
	Embed(ctx context.Context, texts []string) ([][]float32, error)
	// EmbedQuery 检索侧单条向量化（短超时）。
	EmbedQuery(ctx context.Context, text string) ([]float32, error)
	// Available 是否处于可用状态（含熔断判断）。
	Available() bool
}

// ollamaEmbedder 通过 ollama /api/embed 做批量向量化。
type ollamaEmbedder struct {
	addr  string
	model string
	dim   int
	cli   *http.Client

	mu        sync.Mutex
	failUntil time.Time // 熔断截止时间
}

func newOllamaEmbedder(addr, model string, dim int) *ollamaEmbedder {
	return &ollamaEmbedder{
		addr:  strings.TrimRight(addr, "/"),
		model: model,
		dim:   dim,
		cli:   &http.Client{Timeout: embedIndexTimeout},
	}
}

func (o *ollamaEmbedder) ModelName() string { return o.model }
func (o *ollamaEmbedder) Dim() int          { return o.dim }

// Available 熔断窗口内返回 false，上层据此跳过向量检索。
func (o *ollamaEmbedder) Available() bool {
	o.mu.Lock()
	defer o.mu.Unlock()
	return time.Now().After(o.failUntil)
}

func (o *ollamaEmbedder) markFail() {
	o.mu.Lock()
	o.failUntil = time.Now().Add(embedBreakerCooldown)
	o.mu.Unlock()
}

func (o *ollamaEmbedder) markOK() {
	o.mu.Lock()
	o.failUntil = time.Time{}
	o.mu.Unlock()
}

// Embed 调 ollama /api/embed。调用方通过 ctx 控制超时（检索用 1.5s，索引用 120s）。
func (o *ollamaEmbedder) Embed(ctx context.Context, texts []string) ([][]float32, error) {
	if len(texts) == 0 {
		return nil, nil
	}
	body, err := json.Marshal(map[string]any{"model": o.model, "input": texts})
	if err != nil {
		return nil, fmt.Errorf("marshal embed req: %w", err)
	}
	req, err := http.NewRequestWithContext(ctx, http.MethodPost, o.addr+"/api/embed", bytes.NewReader(body))
	if err != nil {
		return nil, err
	}
	req.Header.Set("Content-Type", "application/json")

	resp, err := o.cli.Do(req)
	if err != nil {
		o.markFail()
		return nil, fmt.Errorf("ollama embed: %w", err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != http.StatusOK {
		o.markFail()
		b, _ := io.ReadAll(io.LimitReader(resp.Body, 256))
		return nil, fmt.Errorf("ollama embed http %d: %s", resp.StatusCode, string(b))
	}
	var out struct {
		Embeddings [][]float32 `json:"embeddings"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&out); err != nil {
		o.markFail()
		return nil, fmt.Errorf("decode embed resp: %w", err)
	}
	if len(out.Embeddings) != len(texts) {
		o.markFail()
		return nil, fmt.Errorf("embed count mismatch: got %d want %d", len(out.Embeddings), len(texts))
	}
	// 维度必须与表定义一致，否则写库会被 pgvector 拒绝 —— 提前给出清晰错误。
	for i, v := range out.Embeddings {
		if len(v) != o.dim {
			o.markFail()
			return nil, fmt.Errorf("embed dim mismatch at %d: got %d want %d（检查 NSBC_EMBED_MODEL 与 schema 维度）", i, len(v), o.dim)
		}
	}
	o.markOK()
	return out.Embeddings, nil
}

// EmbedQuery 检索侧单条向量化：短超时，失败返回 error 由上层降级。
func (o *ollamaEmbedder) EmbedQuery(ctx context.Context, text string) ([]float32, error) {
	qctx, cancel := context.WithTimeout(ctx, embedQueryTimeout)
	defer cancel()
	vecs, err := o.Embed(qctx, []string{text})
	if err != nil {
		return nil, err
	}
	if len(vecs) == 0 {
		return nil, fmt.Errorf("empty embedding")
	}
	return vecs[0], nil
}

// ===== 全局注入 =====

var (
	embedOnce sync.Once
	embedProv EmbeddingProvider
)

// Embedder 返回全局向量化 provider（固定用本机 ollama）。
func Embedder() EmbeddingProvider {
	embedOnce.Do(func() {
		embedProv = newOllamaEmbedder(embedDefaultAddr, embedDefaultModel, EmbeddingDim)
	})
	return embedProv
}

// VectorLiteral 把 float32 切片转成 pgvector 文本字面量 '[0.1,0.2,...]'。
func VectorLiteral(v []float32) string {
	var sb strings.Builder
	sb.Grow(len(v)*12 + 2)
	sb.WriteByte('[')
	for i, f := range v {
		if i > 0 {
			sb.WriteByte(',')
		}
		sb.WriteString(strconv.FormatFloat(float64(f), 'f', -1, 32))
	}
	sb.WriteByte(']')
	return sb.String()
}
