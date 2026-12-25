package provider

import (
	"context"
	"encoding/binary"
	"fmt"
	"io"
	"log/slog"
	"net"
	"os"
	"sync/atomic"
	"time"
)

// NWayASR — 本地 nway-asr-tcp 服务
// 典型地址: 10.0.0.80:8089 或 127.0.0.1:8089
type NWayASR struct {
	addr    string
	timeout time.Duration
	// dumpDir 非空时把每段送给 ASR 的 8k PCM16 写成 WAV，便于人工试听/排查。
	// 由环境变量 AI_ASR_DUMP_DIR 指定；不设置则关闭。
	dumpDir string
	dumps   int32
}

func NewNWayASR(addr string) *NWayASR {
	if addr == "" {
		addr = "127.0.0.1:8089"
	}
	return &NWayASR{
		addr:    addr,
		timeout: 30 * time.Second,
		dumpDir: os.Getenv("AI_ASR_DUMP_DIR"),
	}
}

// dumpWAV 把一段 8kHz/16bit/mono PCM 落成标准 WAV（44B 头）。
// 最多写 500 段，避免长期运行把磁盘写满。
func (a *NWayASR) dumpWAV(pcm []int16) {
	if a.dumpDir == "" || pcm == nil {
		return
	}
	if atomic.AddInt32(&a.dumps, 1) > 500 {
		return
	}
	if err := os.MkdirAll(a.dumpDir, 0o755); err != nil {
		slog.Warn("asr dump mkdir failed", "dir", a.dumpDir, "err", err)
		return
	}
	data := int16ToPcm16LE(pcm)
	path := fmt.Sprintf("%s/%d_8k.wav", a.dumpDir, time.Now().UnixNano())
	f, err := os.Create(path)
	if err != nil {
		slog.Warn("asr dump create failed", "path", path, "err", err)
		return
	}
	defer f.Close()
	hdr := make([]byte, 44)
	copy(hdr[0:], "RIFF")
	binary.LittleEndian.PutUint32(hdr[4:], uint32(36+len(data)))
	copy(hdr[8:], "WAVEfmt ")
	binary.LittleEndian.PutUint32(hdr[16:], 16)          // PCM fmt chunk size
	binary.LittleEndian.PutUint16(hdr[20:], 1)           // PCM
	binary.LittleEndian.PutUint16(hdr[22:], 1)           // mono
	binary.LittleEndian.PutUint32(hdr[24:], 8000)        // sample rate
	binary.LittleEndian.PutUint32(hdr[28:], 8000*2)      // byte rate
	binary.LittleEndian.PutUint16(hdr[32:], 2)           // block align
	binary.LittleEndian.PutUint16(hdr[34:], 16)          // bits
	copy(hdr[36:], "data")
	binary.LittleEndian.PutUint32(hdr[40:], uint32(len(data)))
	if _, err := f.Write(hdr); err != nil {
		return
	}
	_, _ = f.Write(data)
	slog.Debug("asr dump", "path", path, "samples", len(pcm), "ms", len(pcm)*1000/8000)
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

// Recognize — PCM16_LE 8kHz mono → TCP 发（4B 样本数 + PCM16 8k）→ 收文本
//
// ★ 这里绝对不能升采样：NASR 服务端（server_asr_q.rs）把收到的 PCM 当作
// 8kHz 输入，自己 resample_8k_to_16k 后再喂 16kHz 模型。若这里先升到 16k，
// 服务端会再升一次（等效 32k 内容配 16k 特征），音调与共振峰整体错位，
// 识别结果只剩"嗯/啊"这类语气词。
func (a *NWayASR) Recognize(ctx context.Context, audio []byte) (string, error) {
	if len(audio) < 4 {
		return "", nil
	}

	// 1. PCM16_LE 8kHz → int16 slice（顺带对齐偶数长度）
	pcm8k := pcm16LEToInt16(audio)
	if len(pcm8k) == 0 {
		return "", nil
	}

	// 1.5 分段落盘（人工试听排查用；AI_ASR_DUMP_DIR 未设置则关闭）
	a.dumpWAV(pcm8k)

	// 2. TCP 连接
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

	// 3. 发送: 4B_LE(sample_count) + PCM16_LE 8kHz
	count := make([]byte, 4)
	binary.LittleEndian.PutUint32(count, uint32(len(pcm8k)))
	if _, err := conn.Write(count); err != nil {
		return "", fmt.Errorf("write count: %w", err)
	}
	payload := int16ToPcm16LE(pcm8k)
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

	slog.Debug("nway-asr result", "input_bytes", len(audio), "samples_8k", len(pcm8k), "text", string(text))
	return string(text), nil
}
