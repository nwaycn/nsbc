package main

/*
 * ai_agent_cpm — MiniCPM-o 4.5 一体化语音 provider（流式 + 多轮）
 *
 * 架构：
 *   本轮音频 (PCM16 LE 8kHz, int16)
 *     + 历史轮次（user 轮原始音频 / assistant 轮文本）
 *       │
 *       ├─ 8k PCM16 → 16k float32 → base64
 *       ├─ Ollama /api/chat (stream=true, model=openbmb/minicpm-o4.5)
 *       │
 *       ├─ NDJSON 流：message.content 增量 → 文本累积
 *       └─            message.audio 增量 → 解码成 PCM16 8kHz → 回调实时播放
 *
 * 依赖：
 *   Ollama 同机运行 + 模型（在线 pull 或本地 GGUF 封装，见 docs/debian12-deploy.md）
 *   6GB 显存（RTX 2060）需要按 docs 里 num_gpu 分层 offload
 */

import (
	"bufio"
	"bytes"
	"context"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"io"
	"math"
	"net/http"
	"strings"
	"time"
)

// LLMReply — 统一返回（文字决策 + 可选 TTS 音频）
type LLMReply struct {
	Text         string // 文字回复（用于 action 决策 + 日志）
	Action       string // "say" / "transfer" / "hangup"
	TransferDest string
	AudioPCM16   []byte // 仅非流式 ChatAudio 收集用；流式走 onAudio 回调
}

// LLMProvider — CPM 版用 ChatAudio 一体化
type LLMProvider interface {
	ChatAudio(ctx context.Context, pcm16_8k []byte) (*LLMReply, error)
}

// voiceLLM — 一轮语音问答的统一入口，两种实现：
//
//	CPMOllamaProvider : 直连 Ollama /api/chat（历史在 Go 侧重放）
//	CPMBridgeProvider : 走 MiniCPM/rust 的 /v1/turn（历史在引擎 session 内）
type voiceLLM interface {
	ChatAudioStream(ctx context.Context, callID string, pcm16_8k []byte, history []DialogTurn,
		onAudio func(pcm16_8k []byte), onText func(delta string)) (*LLMReply, error)
	Describe() string
	// CloseSession — 挂机时清理引擎侧 session（KV cache / 多轮上下文）。
	// Ollama 无 session 概念，空实现；Bridge 转发到 Rust 桥 /v1/session/close。
	CloseSession(callID string)
}

// ========== PCM16 ↔ float32 ↔ 重采样 ==========

// PCM16Int16LEToFloat32 — int16 LE 字节 → float32 [-1.0, 1.0]
func PCM16Int16LEToFloat32(pcm16LE []byte) []float32 {
	n := len(pcm16LE) / 2
	out := make([]float32, n)
	for i := 0; i < n; i++ {
		s := int16(binary.LittleEndian.Uint16(pcm16LE[i*2:]))
		out[i] = float32(s) / 32768.0
	}
	return out
}

// Float32ToPCM16Int16LE — float32 [-1.0, 1.0] → int16 LE 字节
func Float32ToPCM16Int16LE(samples []float32) []byte {
	out := make([]byte, len(samples)*2)
	for i, v := range samples {
		if v > 1.0 {
			v = 1.0
		}
		if v < -1.0 {
			v = -1.0
		}
		s := int16(v * 32767.0)
		binary.LittleEndian.PutUint16(out[i*2:], uint16(s))
	}
	return out
}

// Upsample8kTo16kFloat32 — 8kHz → 16kHz（相邻样本线性插值，比直接复制频谱更干净）
func Upsample8kTo16kFloat32(in []float32) []float32 {
	if len(in) == 0 {
		return nil
	}
	out := make([]float32, len(in)*2)
	for i := 0; i < len(in); i++ {
		out[i*2] = in[i]
		if i+1 < len(in) {
			out[i*2+1] = (in[i] + in[i+1]) * 0.5
		} else {
			out[i*2+1] = in[i]
		}
	}
	return out
}

// Downsample16kTo8kFloat32 — 16kHz → 8kHz（相邻两点取均值，等效一阶低通，抑制混叠）
func Downsample16kTo8kFloat32(in []float32) []float32 {
	n := len(in) / 2
	out := make([]float32, n)
	for i := 0; i < n; i++ {
		out[i] = (in[i*2] + in[i*2+1]) * 0.5
	}
	return out
}

// resampleFloat32 — 任意采样率 → 目标采样率（线性插值）
func resampleFloat32(in []float32, srcRate, dstRate int) []float32 {
	if srcRate == dstRate || len(in) == 0 || srcRate <= 0 || dstRate <= 0 {
		return in
	}
	// 整数倍降采样走均值，避免直接抽取带来的混叠
	if srcRate == dstRate*2 {
		out := make([]float32, len(in)/2)
		for i := range out {
			out[i] = (in[i*2] + in[i*2+1]) * 0.5
		}
		return out
	}
	outLen := int(int64(len(in)) * int64(dstRate) / int64(srcRate))
	if outLen <= 0 {
		return nil
	}
	out := make([]float32, outLen)
	ratio := float64(srcRate) / float64(dstRate)
	last := len(in) - 1
	for i := 0; i < outLen; i++ {
		pos := float64(i) * ratio
		i0 := int(pos)
		if i0 >= last {
			out[i] = in[last]
			continue
		}
		frac := float32(pos - float64(i0))
		out[i] = in[i0]*(1-frac) + in[i0+1]*frac
	}
	return out
}

// ========== Ollama MiniCPM-o 多模态 Provider ==========

type CPMOllamaProvider struct {
	Endpoint     string   // e.g. http://127.0.0.1:11434
	Model        string   // e.g. openbmb/minicpm-o4.5
	SystemPrompt string   // AI persona
	TransferDest string   // 转人工默认目标
	TransferKw   []string // 转人工关键词
	HangupKw     []string // 挂断关键词
	Client       *http.Client
}

func NewCPMOllamaProvider(endpoint, model, systemPrompt, transferDest string,
	transferKw, hangupKw []string) *CPMOllamaProvider {
	if endpoint == "" {
		endpoint = "http://127.0.0.1:11434"
	}
	if model == "" {
		model = "openbmb/minicpm-o4.5"
	}
	if systemPrompt == "" {
		systemPrompt = "你是 NSBC 智能客服助手，名字叫小冰。" +
			"请用中文简洁回答用户问题，保持对话自然。" +
			"如果用户说'转人工'或'帮我转接'，请回复'好的，正在为您转接人工客服'。" +
			"如果用户说'再见'或'挂断'，请礼貌告别。"
	}
	return &CPMOllamaProvider{
		Endpoint:     endpoint,
		Model:        model,
		SystemPrompt: systemPrompt,
		TransferDest: transferDest,
		TransferKw:   transferKw,
		HangupKw:     hangupKw,
		Client:       &http.Client{Timeout: 120 * time.Second},
	}
}

// ChatAudio — 非流式封装：跑完整个流，把音频拼起来返回（单通调试/兼容旧调用）
func (p *CPMOllamaProvider) ChatAudio(ctx context.Context, pcm16_8k []byte) (*LLMReply, error) {
	var audio []byte
	reply, err := p.ChatAudioStream(ctx, "", pcm16_8k, nil, func(pcm []byte) {
		audio = append(audio, pcm...)
	}, nil)
	if reply != nil {
		reply.AudioPCM16 = audio
	}
	return reply, err
}

// ChatAudioStream — 流式一体化语音交互
//
// 输入:
//
//	pcm16_8k — 本轮用户音频（PCM16 LE 8kHz）
//	history  — 之前轮次（可为空）
//
// 回调:
//
//	onAudio  — 每解出一块 PCM16 LE 8kHz 音频就回调，调用方应立即入播放队列
//	onText   — 文本增量（可选，为空则只累积）
//
// 返回: 完整文本 + action（音频已通过回调流式送出）
func (p *CPMOllamaProvider) ChatAudioStream(
	ctx context.Context,
	callID string,
	pcm16_8k []byte,
	history []DialogTurn,
	onAudio func(pcm16_8k []byte),
	onText func(delta string),
) (*LLMReply, error) {
	_ = callID // Ollama 无 session 概念，上下文完全由 history 重放
	if len(pcm16_8k) == 0 {
		return &LLMReply{Action: "say"}, nil
	}

	msgs := p.buildMessages(history, pcm16_8k)
	reply, audioBytes, textBytes, err := p.streamOnce(ctx, msgs, onAudio, onText)

	// 历史里带音频时，部分 Ollama 版本可能拒绝历史音频消息。
	// 只有在「一块音频、一个字都没收到」的情况下才降级重试，避免重复播放。
	if err != nil && (audioBytes > 0 || textBytes > 0) {
		return nil, err // 已经产生过输出，不能重试，否则用户会听到两遍
	}
	if err != nil && historyHasAudio(history) {
		fmt.Printf("[CPM] ⚠ 带历史音频请求失败(%v)，去掉历史音频重试\n", err)
		stripped := p.buildMessages(stripHistoryAudio(history), pcm16_8k)
		reply, _, _, err = p.streamOnce(ctx, stripped, onAudio, onText)
	}
	return reply, err
}

// streamOnce — 发一次流式请求，返回 reply、已送出的音频字节数、已收到的文本字节数
func (p *CPMOllamaProvider) streamOnce(
	ctx context.Context,
	msgs []map[string]interface{},
	onAudio func(pcm16_8k []byte),
	onText func(delta string),
) (*LLMReply, int, int, error) {
	reqBody := map[string]interface{}{
		"model":    p.Model,
		"stream":   true,
		"messages": msgs,
	}
	jsonBytes, err := json.Marshal(reqBody)
	if err != nil {
		return nil, 0, 0, fmt.Errorf("marshal req: %w", err)
	}

	endpoint := strings.TrimRight(p.Endpoint, "/") + "/api/chat"
	req, err := http.NewRequestWithContext(ctx, "POST", endpoint, bytes.NewReader(jsonBytes))
	if err != nil {
		return nil, 0, 0, fmt.Errorf("new request: %w", err)
	}
	req.Header.Set("Content-Type", "application/json")

	fmt.Printf("[CPM] → POST %s model=%s messages=%d\n", endpoint, p.Model, len(msgs))

	t0 := time.Now()
	client := p.Client
	if client == nil {
		client = &http.Client{Timeout: 120 * time.Second}
	}
	resp, err := client.Do(req)
	if err != nil {
		return nil, 0, 0, fmt.Errorf("ollama do: %w", err)
	}
	defer resp.Body.Close()

	if resp.StatusCode != 200 {
		raw, _ := io.ReadAll(io.LimitReader(resp.Body, 512))
		return nil, 0, 0, fmt.Errorf("ollama %s: %s", resp.Status,
			strings.TrimSpace(string(raw)))
	}

	var (
		textBuf    strings.Builder
		audioBytes int
	)

	rd := bufio.NewReaderSize(resp.Body, 64*1024)
	for {
		line, rerr := rd.ReadBytes('\n')
		if len(line) > 0 {
			trimmed := bytes.TrimSpace(line)
			if len(trimmed) > 0 {
				var chunk struct {
					Message struct {
						Content string `json:"content"`
						Audio   *struct {
							Data       string `json:"data"`
							SampleRate int    `json:"sample_rate"`
						} `json:"audio"`
					} `json:"message"`
					Done  bool   `json:"done"`
					Error string `json:"error"`
				}
				if jerr := json.Unmarshal(trimmed, &chunk); jerr == nil {
					if chunk.Error != "" {
						return nil, audioBytes, textBuf.Len(), fmt.Errorf("ollama error: %s", chunk.Error)
					}
					if chunk.Message.Content != "" {
						textBuf.WriteString(chunk.Message.Content)
						if onText != nil {
							onText(chunk.Message.Content)
						}
					}
					if a := chunk.Message.Audio; a != nil && a.Data != "" {
						sr := a.SampleRate
						if sr <= 0 {
							sr = 16000
						}
						if pcm := decodeModelAudio(a.Data, sr); len(pcm) > 0 {
							audioBytes += len(pcm)
							if onAudio != nil {
								onAudio(pcm)
							}
						}
					}
					if chunk.Done {
						break
					}
				}
			}
		}
		if rerr == io.EOF {
			break
		}
		if rerr != nil {
			return nil, audioBytes, textBuf.Len(), fmt.Errorf("read stream: %w", rerr)
		}
	}

	text := strings.TrimSpace(textBuf.String())
	reply := &LLMReply{Text: text, Action: p.decideAction(text)}
	if reply.Action == "transfer" {
		reply.TransferDest = p.TransferDest
	}
	fmt.Printf("[CPM] ← text=%q action=%s streamed_audio=%d bytes elapsed=%v\n",
		reply.Text, reply.Action, audioBytes, time.Since(t0))
	return reply, audioBytes, len(text), nil
}

// buildMessages — system + 历史轮 + 本轮音频
func (p *CPMOllamaProvider) buildMessages(history []DialogTurn, pcm16_8k []byte) []map[string]interface{} {
	msgs := make([]map[string]interface{}, 0, len(history)+2)
	if p.SystemPrompt != "" {
		msgs = append(msgs, map[string]interface{}{
			"role":    "system",
			"content": p.SystemPrompt,
		})
	}
	for _, h := range history {
		switch h.Role {
		case "user":
			if len(h.Audio) == 0 {
				continue
			}
			msgs = append(msgs, map[string]interface{}{
				"role":    "user",
				"content": []map[string]interface{}{audioPart(h.Audio)},
			})
		case "assistant":
			if h.Text == "" {
				continue
			}
			msgs = append(msgs, map[string]interface{}{
				"role":    "assistant",
				"content": h.Text,
			})
		}
	}
	if len(pcm16_8k) > 0 {
		msgs = append(msgs, map[string]interface{}{
			"role":    "user",
			"content": []map[string]interface{}{audioPart(pcm16_8k)},
		})
	}
	return msgs
}

// decideAction — 关键词决策（转人工 / 挂断 / 普通回复）
func (p *CPMOllamaProvider) decideAction(text string) string {
	return decideActionByKeywords(text, p.TransferKw, p.HangupKw)
}

// decideActionByKeywords — 两种 provider 共用的关键词决策
func decideActionByKeywords(text string, transferKw, hangupKw []string) string {
	if text == "" {
		return "say"
	}
	for _, kw := range transferKw {
		if strings.Contains(text, kw) {
			return "transfer"
		}
	}
	for _, kw := range hangupKw {
		if strings.Contains(text, kw) {
			return "hangup"
		}
	}
	return "say"
}

// ========== MiniCPM-o Rust 桥（llama.cpp-omni） ==========

// CPMBridgeProvider — 通过 MiniCPM/rust 的 minicpm-omni-bridge 做一轮语音问答。
//
// 为什么需要：Ollama 官方不认 MiniCPM-o 的 audio/projector/token2wav 模块，
// 真正能跑的只有 llama.cpp-omni；Rust 桥把 8k PCM16 ↔ 16k/24k 换算和 SSE 收流都收口了。
//
// 与 CPMOllamaProvider 的差异：
//   - 多轮上下文在引擎 session 内（用 call_id 区分），这里不再重放 history
//   - /v1/turn 一次返回整段回复音频，不是增量流，所以 onAudio 只回调一次
type CPMBridgeProvider struct {
	Endpoint     string
	TransferDest string
	TransferKw   []string
	HangupKw     []string
	Client       *http.Client
}

func NewCPMBridgeProvider(endpoint, transferDest string, transferKw, hangupKw []string) *CPMBridgeProvider {
	if endpoint == "" {
		endpoint = "http://127.0.0.1:11435"
	}
	return &CPMBridgeProvider{
		Endpoint:     endpoint,
		TransferDest: transferDest,
		TransferKw:   transferKw,
		HangupKw:     hangupKw,
		Client:       &http.Client{Timeout: 180 * time.Second},
	}
}

func (p *CPMBridgeProvider) Describe() string {
	return fmt.Sprintf("bridge endpoint=%s（llama.cpp-omni /v1/turn）", p.Endpoint)
}

// CloseSession — 挂机时通知 Rust 桥清理引擎侧 session（KV cache / 多轮上下文）。
// 失败只打日志，不阻断通话清理流程。
func (p *CPMBridgeProvider) CloseSession(callID string) {
	endpoint := strings.TrimRight(p.Endpoint, "/") + "/v1/session/close"
	body, _ := json.Marshal(map[string]string{"call_id": callID})
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, "POST", endpoint, bytes.NewReader(body))
	if err != nil {
		fmt.Fprintf(stderr, "[bridge] CloseSession 构造请求失败: %v\n", err)
		return
	}
	req.Header.Set("Content-Type", "application/json")
	client := p.Client
	if client == nil {
		client = &http.Client{Timeout: 5 * time.Second}
	}
	resp, err := client.Do(req)
	if err != nil {
		fmt.Fprintf(stderr, "[bridge] CloseSession 调用失败 call=%s: %v\n", callID, err)
		return
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		fmt.Fprintf(stderr, "[bridge] CloseSession 返回 %s call=%s\n", resp.Status, callID)
		return
	}
	fmt.Printf("[bridge] ✅ session 已清理 call=%s\n", callID)
}

// Describe — 日志用的一行描述
func (p *CPMOllamaProvider) Describe() string {
	return fmt.Sprintf("Ollama endpoint=%s model=%s", p.Endpoint, p.Model)
}

// CloseSession — Ollama 无 session 概念，空实现
func (p *CPMOllamaProvider) CloseSession(callID string) {
	// no-op
}

// ChatAudioStream — 一轮：8k PCM16 → 桥 → 文本 + 8k PCM16
func (p *CPMBridgeProvider) ChatAudioStream(
	ctx context.Context,
	callID string,
	pcm16_8k []byte,
	history []DialogTurn,
	onAudio func(pcm16_8k []byte),
	onText func(delta string),
) (*LLMReply, error) {
	if len(pcm16_8k) == 0 {
		return &LLMReply{Action: "say"}, nil
	}
	_ = history // 引擎 session 已持有上下文

	body, err := json.Marshal(map[string]string{
		"call_id":   callID,
		"pcm16_b64": base64.StdEncoding.EncodeToString(pcm16_8k),
	})
	if err != nil {
		return nil, fmt.Errorf("marshal bridge req: %w", err)
	}

	endpoint := strings.TrimRight(p.Endpoint, "/") + "/v1/turn"
	req, err := http.NewRequestWithContext(ctx, "POST", endpoint, bytes.NewReader(body))
	if err != nil {
		return nil, fmt.Errorf("new bridge request: %w", err)
	}
	req.Header.Set("Content-Type", "application/json")

	fmt.Printf("[bridge] → POST %s call=%s in=%d bytes\n", endpoint, callID, len(pcm16_8k))
	t0 := time.Now()

	client := p.Client
	if client == nil {
		client = &http.Client{Timeout: 180 * time.Second}
	}
	resp, err := client.Do(req)
	if err != nil {
		return nil, fmt.Errorf("bridge do: %w", err)
	}
	defer resp.Body.Close()

	raw, _ := io.ReadAll(io.LimitReader(resp.Body, 32<<20))
	if resp.StatusCode != 200 {
		return nil, fmt.Errorf("bridge %s: %s", resp.Status, truncate(string(raw), 200))
	}

	var out struct {
		Text     string `json:"text"`
		PCM16B64 string `json:"pcm16_b64"`
		Error    string `json:"error"`
	}
	if err := json.Unmarshal(raw, &out); err != nil {
		return nil, fmt.Errorf("bridge 回包不是合法 JSON: %w", err)
	}
	if out.Error != "" {
		return nil, fmt.Errorf("bridge error: %s", out.Error)
	}

	text := strings.TrimSpace(out.Text)
	reply := &LLMReply{Text: text, Action: decideActionByKeywords(text, p.TransferKw, p.HangupKw)}
	if reply.Action == "transfer" {
		reply.TransferDest = p.TransferDest
	}
	if onText != nil && text != "" {
		onText(text)
	}

	var audioLen int
	if out.PCM16B64 != "" {
		pcm, derr := base64.StdEncoding.DecodeString(out.PCM16B64)
		if derr == nil && len(pcm) > 0 {
			reply.AudioPCM16 = pcm
			audioLen = len(pcm)
			if onAudio != nil {
				onAudio(pcm)
			}
		}
	}
	fmt.Printf("[bridge] ← text=%q action=%s audio=%d bytes elapsed=%v\n",
		reply.Text, reply.Action, audioLen, time.Since(t0))
	return reply, nil
}

// ========== 音频格式工具 ==========

// audioPart — 构造 Ollama content 里的音频片段（16kHz float32 raw + base64）
func audioPart(pcm16_8k []byte) map[string]interface{} {
	return map[string]interface{}{
		"type": "audio",
		"audio": map[string]interface{}{
			"data":        base64.StdEncoding.EncodeToString(pcm16ToFloat32Bytes(pcm16_8k)),
			"sample_rate": 16000,
		},
	}
}

// pcm16ToFloat32Bytes — 8kHz PCM16 LE → 16kHz float32 raw bytes
func pcm16ToFloat32Bytes(pcm16_8k []byte) []byte {
	f32 := PCM16Int16LEToFloat32(pcm16_8k)
	f32 = Upsample8kTo16kFloat32(f32)
	out := make([]byte, len(f32)*4)
	for i, v := range f32 {
		binary.LittleEndian.PutUint32(out[i*4:], math.Float32bits(v))
	}
	return out
}

// decodeModelAudio — 模型返回的一块音频（base64）→ PCM16 LE 8kHz
// 兼容两种封装：raw float32（常见）、RIFF/WAV（部分版本）
func decodeModelAudio(b64 string, sr int) []byte {
	raw, err := base64.StdEncoding.DecodeString(b64)
	if err != nil || len(raw) == 0 {
		return nil
	}
	if sr <= 0 {
		sr = 16000
	}

	// WAV 封装：按 RIFF 头里的真实 format / bits 解码（PCM16 与 IEEE float32 都支持）
	if len(raw) > 12 && string(raw[0:4]) == "RIFF" && string(raw[8:12]) == "WAVE" {
		return decodeWAVToPCM8k(raw)
	}

	// raw float32
	n := len(raw) / 4
	if n == 0 {
		return nil
	}
	f := make([]float32, n)
	for i := 0; i < n; i++ {
		f[i] = math.Float32frombits(binary.LittleEndian.Uint32(raw[i*4:]))
	}
	if sr == 8000 {
		return Float32ToPCM16Int16LE(f)
	}
	return Float32ToPCM16Int16LE(resampleFloat32(f, sr, 8000))
}

// decodeWAVToPCM8k — WAV → PCM16 LE 8kHz。
// 采样率、声道数、位深全部取自文件头，不再假设「44 字节头 + PCM16」：
// 部分版本的 TTS 返回 32-bit float WAV，按 int16 解会变成白噪声。
func decodeWAVToPCM8k(wav []byte) []byte {
	fmtTag, channels, rate, bits, dataOff, dataLen := parseWAV(wav)
	if dataLen <= 0 || dataOff+dataLen > len(wav) {
		return nil
	}
	data := wav[dataOff : dataOff+dataLen]

	var f []float32
	switch {
	case fmtTag == 3 && bits == 32: // WAVE_FORMAT_IEEE_FLOAT
		n := len(data) / 4
		f = make([]float32, n)
		for i := 0; i < n; i++ {
			f[i] = math.Float32frombits(binary.LittleEndian.Uint32(data[i*4:]))
		}
	case fmtTag == 1 && bits == 16: // WAVE_FORMAT_PCM
		n := len(data) / 2
		f = make([]float32, n)
		for i := 0; i < n; i++ {
			f[i] = float32(int16(binary.LittleEndian.Uint16(data[i*2:]))) / 32768.0
		}
	default:
		return nil
	}
	if channels > 1 {
		mono := make([]float32, 0, len(f)/channels)
		for i := 0; i+channels <= len(f); i += channels {
			mono = append(mono, f[i])
		}
		f = mono
	}
	if rate <= 0 {
		rate = 8000
	}
	return Float32ToPCM16Int16LE(resampleFloat32(f, rate, 8000))
}

// parseWAV — 遍历 RIFF 子块，返回 fmt 字段与 data 区间；解析失败时 dataLen 为 0
func parseWAV(wav []byte) (fmtTag, channels, rate, bits, dataOff, dataLen int) {
	for off := 12; off+8 <= len(wav); {
		id := string(wav[off : off+4])
		size := int(binary.LittleEndian.Uint32(wav[off+4:]))
		body := off + 8
		if size < 0 || body+size > len(wav) {
			size = len(wav) - body
		}
		switch id {
		case "fmt ":
			if size >= 16 {
				fmtTag = int(binary.LittleEndian.Uint16(wav[body:]))
				channels = int(binary.LittleEndian.Uint16(wav[body+2:]))
				rate = int(binary.LittleEndian.Uint32(wav[body+4:]))
				bits = int(binary.LittleEndian.Uint16(wav[body+14:]))
			}
		case "data":
			dataOff, dataLen = body, size
		}
		if size == 0 {
			break
		}
		off = body + size + (size & 1)
	}
	return
}

// ========== 历史辅助 ==========

func historyHasAudio(history []DialogTurn) bool {
	for _, h := range history {
		if h.Role == "user" && len(h.Audio) > 0 {
			return true
		}
	}
	return false
}

func stripHistoryAudio(history []DialogTurn) []DialogTurn {
	out := make([]DialogTurn, 0, len(history))
	for _, h := range history {
		if h.Role == "user" {
			continue
		}
		out = append(out, h)
	}
	return out
}

// ========== 工具 ==========

func minInt(a, b int) int {
	if a < b {
		return a
	}
	return b
}
