package provider

import (
	"context"
	"encoding/binary"
	"fmt"
	"io"
	"log/slog"
	"net"
	"time"
)

// NWayASR — 本地 nway-asr-tcp 服务
// 典型地址: 10.0.0.80:8089 或 127.0.0.1:8089
type NWayASR struct {
	addr    string
	timeout time.Duration
}

func NewNWayASR(addr string) *NWayASR {
	if addr == "" {
		addr = "127.0.0.1:8089"
	}
	return &NWayASR{addr: addr, timeout: 30 * time.Second}
}

func (a *NWayASR) Name() string { return "nway-asr" }
func (a *NWayASR) Type() ProviderType { return ProviderASR }

func (a *NWayASR) Ready(ctx context.Context) error {
	dialer := net.Dialer{Timeout: 2 * time.Second}
	conn, err := dialer.DialContext(ctx, "tcp", a.addr)
	if err != nil {
		return fmt.Errorf("nway-asr %s: %w", a.addr, err)
	}
	return conn.Close()
}

// Recognize — PCM16_LE 8kHz → 重采样 16kHz → TCP 发 → 收文本
// 输入 audio 是 C 侧 ring buffer 里的原始 PCM16_LE 8kHz mono
func (a *NWayASR) Recognize(ctx context.Context, audio []byte) (string, error) {
	if len(audio) < 4 {
		return "", nil
	}

	// 1. PCM16_LE 8kHz → int16 slice
	pcm8k := pcm16LEToInt16(audio)
	if len(pcm8k) == 0 {
		return "", nil
	}

	// 2. 重采样 8k → 16k（NASR/Whisper 服务端期望 16kHz）
	pcm16k := upsample8kTo16k(pcm8k)

	// 3. TCP 连接
	dialer := net.Dialer{Timeout: a.timeout}
	conn, err := dialer.DialContext(ctx, "tcp", a.addr)
	if err != nil {
		slog.Error("nway-asr dial failed", "addr", a.addr, "err", err)
		return "", fmt.Errorf("nway-asr dial %s: %w", a.addr, err)
	}
	defer conn.Close()
	if tc, ok := conn.(*net.TCPConn); ok {
		_ = tc.SetDeadline(time.Now().Add(a.timeout))
	}

	// 4. 发送: 4B_LE(sample_count) + PCM16_LE 16kHz
	count := make([]byte, 4)
	binary.LittleEndian.PutUint32(count, uint32(len(pcm16k)))
	if _, err := conn.Write(count); err != nil {
		return "", fmt.Errorf("write count: %w", err)
	}
	payload := int16ToPcm16LE(pcm16k)
	if _, err := conn.Write(payload); err != nil {
		return "", fmt.Errorf("write payload: %w", err)
	}
	// 关闭写方向 — 告诉服务端"发送完毕，可以开始识别了"
	if tc, ok := conn.(*net.TCPConn); ok {
		_ = tc.CloseWrite()
	}

	// 5. 接收: 4B_LE(text_len) + UTF-8 transcript
	var lenBuf [4]byte
	if _, err := io.ReadFull(conn, lenBuf[:]); err != nil {
		return "", fmt.Errorf("read text_len: %w", err)
	}
	textLen := binary.LittleEndian.Uint32(lenBuf[:])
	if textLen > 1<<20 { // 安全上限 1MB
		return "", fmt.Errorf("text_len %d too large", textLen)
	}
	text := make([]byte, textLen)
	if textLen > 0 {
		if _, err := io.ReadFull(conn, text); err != nil {
			return "", fmt.Errorf("read text: %w", err)
		}
	}

	slog.Debug("nway-asr result", "input_bytes", len(audio), "samples", len(pcm16k), "text", string(text))
	return string(text), nil
}
