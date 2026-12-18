package main

/*
 * history.go — 每通电话的多轮会话上下文
 *
 * 为什么需要：Ollama /api/chat 是无状态接口，模型每次只能看到本次请求的 messages。
 * 不自己维护历史，就会出现「上文刚说过的套餐，下一句又从头问一遍」。
 *
 * 为什么不存用户文字：MiniCPM-o 的 ASR 在模型内部完成，message.content 只返回助手回复，
 * 拿不到用户原话。所以 user 轮保留原始 PCM16 音频（模型能直接重听），assistant 轮存文本。
 *
 * 硬上限（6GB 显存 / 16GB 内存下必须收敛）：
 *   - 总轮数上限（user+assistant 合计）
 *   - 保留原始音频的 user 轮数上限
 *   - 单轮音频秒数上限（超长按尾部截断）
 */

import "sync"

// DialogTurn — 一轮对话
type DialogTurn struct {
	Role  string // "user" / "assistant"
	Text  string // assistant 回复文本；user 轮为空
	Audio []byte // user 轮原始 PCM16 LE 8kHz；assistant 轮为空
}

// dialogHistory — 带硬上限的对话历史
type dialogHistory struct {
	mu            sync.Mutex
	turns         []DialogTurn
	maxTurns      int
	maxAudioTurns int
	maxAudioBytes int
}

func newDialogHistory(maxTurns, maxAudioTurns, maxAudioSec int) *dialogHistory {
	if maxTurns < 0 {
		maxTurns = 0
	}
	if maxAudioTurns < 0 {
		maxAudioTurns = 0
	}
	if maxAudioSec <= 0 {
		maxAudioSec = 6
	}
	return &dialogHistory{
		maxTurns:      maxTurns,
		maxAudioTurns: maxAudioTurns,
		maxAudioBytes: maxAudioSec * 16000, // 8000 Hz × 2 bytes/sample
	}
}

// AppendUser — 记录用户这一轮（原始音频）
func (h *dialogHistory) AppendUser(audio []byte) {
	if len(audio) == 0 {
		return
	}
	cp := make([]byte, len(audio))
	copy(cp, audio)

	h.mu.Lock()
	defer h.mu.Unlock()
	h.turns = append(h.turns, DialogTurn{Role: "user", Audio: cp})
	h.trimLocked()
}

// AppendAssistant — 记录助手回复文本
func (h *dialogHistory) AppendAssistant(text string) {
	if text == "" {
		return
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	h.turns = append(h.turns, DialogTurn{Role: "assistant", Text: text})
	h.trimLocked()
}

// Snapshot — 返回可直接拼进 Ollama messages 的历史（已按上限裁剪）
func (h *dialogHistory) Snapshot() []DialogTurn {
	h.mu.Lock()
	defer h.mu.Unlock()

	// 从最新往回数，决定哪些 user 轮保留音频
	keep := make([]bool, len(h.turns))
	remain := h.maxAudioTurns
	for i := len(h.turns) - 1; i >= 0; i-- {
		if h.turns[i].Role == "user" && remain > 0 && len(h.turns[i].Audio) > 0 {
			keep[i] = true
			remain--
		}
	}

	out := make([]DialogTurn, 0, len(h.turns))
	for i, t := range h.turns {
		if t.Role == "user" {
			if !keep[i] {
				// 音频被裁掉的 user 轮没有可表达的文本，整轮丢弃
				continue
			}
			a := t.Audio
			if len(a) > h.maxAudioBytes {
				a = a[len(a)-h.maxAudioBytes:] // 只留最后几秒
			}
			out = append(out, DialogTurn{Role: "user", Audio: a})
			continue
		}
		out = append(out, DialogTurn{Role: "assistant", Text: t.Text})
	}

	// 丢掉开头的 assistant（缺 user 上下文反而会误导模型）
	for len(out) > 0 && out[0].Role == "assistant" {
		out = out[1:]
	}
	return out
}

func (h *dialogHistory) trimLocked() {
	if len(h.turns) > h.maxTurns {
		h.turns = h.turns[len(h.turns)-h.maxTurns:]
	}
	for len(h.turns) > 0 && h.turns[0].Role == "assistant" {
		h.turns = h.turns[1:]
	}
}
