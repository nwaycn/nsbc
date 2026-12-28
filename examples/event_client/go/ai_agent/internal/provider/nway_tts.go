package provider

// nway_tts.go — 真实 nway-tts-tcp Provider
// 协议 v2：
//   客户端 → nway-tts-tcp: 4B_LE(text_len) + UTF-8 text
//   nway-tts-tcp → 客户端: 循环包 { 1B type | 4B LE payload_len | payload }
//     type 0x01 HEAD  — payload[0:4] = u32 LE sample_rate
//     type 0x02 DATA  — payload = PCM16_LE 原始字节流
//     type 0x03 END   — 结束
//     type 0xFF ERR   — payload = 错误信息
// 输出：PCM16_LE 8kHz mono — C 侧 ai_send_tx_audio(format=1) 直接 encode 到对端 codec

import (
	"context"
	"encoding/binary"
	"fmt"
	"io"
	"log/slog"
	"net"
	"time"
)

const (
	nwayTTSPacketHead = 0x01
	nwayTTSPacketData = 0x02
	nwayTTSPacketEnd  = 0x03
	nwayTTSPacketErr  = 0xFF

	nwayTTSMaxTotalBytes = 32 << 20 // 32 MiB ≈ 34 分钟音频，防 OOM
	nwayTTSMaxPayload    = 16 << 20 // 单包上限
)

// NWayTTS — 本地 nway-tts-tcp 服务
// 典型地址: 10.0.0.80:8090 或 127.0.0.1:8090
type NWayTTS struct {
	addr    string
	timeout time.Duration
}

func NewNWayTTS(addr string) *NWayTTS {
	if addr == "" {
		addr = "127.0.0.1:8090"
	}
	return &NWayTTS{addr: addr, timeout: 60 * time.Second}
}

func (t *NWayTTS) Name() string       { return "nway-tts" }
func (t *NWayTTS) Type() ProviderType { return ProviderTTS }

func (t *NWayTTS) Ready(ctx context.Context) error {
	dialer := net.Dialer{Timeout: 2 * time.Second}
	conn, err := dialer.DialContext(ctx, "tcp", t.addr)
	if err != nil {
		return fmt.Errorf("nway-tts %s: %w", t.addr, err)
	}
	return conn.Close()
}

// Synthesize — 文本 → PCM16_LE 8kHz mono
func (t *NWayTTS) Synthesize(ctx context.Context, text string) ([]byte, error) {
	textBytes := []byte(text)
	if len(textBytes) == 0 {
		return nil, nil
	}

	// 1. TCP 连接
	dialer := net.Dialer{Timeout: t.timeout}
	conn, err := dialer.DialContext(ctx, "tcp", t.addr)
	if err != nil {
		slog.Error("nway-tts dial failed", "addr", t.addr, "err", err)
		return nil, fmt.Errorf("nway-tts dial %s: %w", t.addr, err)
	}
	defer conn.Close()
	if tc, ok := conn.(*net.TCPConn); ok {
		_ = tc.SetDeadline(time.Now().Add(t.timeout))
	}

	// 2. 发送: 4B_LE(text_len) + UTF-8 文本
	lenBuf := make([]byte, 4)
	binary.LittleEndian.PutUint32(lenBuf, uint32(len(textBytes)))
	if _, err := conn.Write(lenBuf); err != nil {
		return nil, fmt.Errorf("write len: %w", err)
	}
	if _, err := conn.Write(textBytes); err != nil {
		return nil, fmt.Errorf("write text: %w", err)
	}

	// 3. 收循环包: HEAD → DATA* → END / ERR
	var pcm16Samples []int16
	sampleRate := 0
	totalPCM := 0

	for {
		var typeBuf [1]byte
		if _, err := io.ReadFull(conn, typeBuf[:]); err != nil {
			// 读包头失败 → 连接断开，已有数据照样返回
			slog.Warn("nway-tts read type failed", "err", err, "partial_pcm_bytes", totalPCM)
			break
		}
		pt := typeBuf[0]

		var plenBuf [4]byte
		if _, err := io.ReadFull(conn, plenBuf[:]); err != nil {
			return nil, fmt.Errorf("read plen: %w", err)
		}
		plen := binary.LittleEndian.Uint32(plenBuf[:])
		if plen > nwayTTSMaxPayload {
			return nil, fmt.Errorf("payload_len %d too large", plen)
		}

		payload := make([]byte, plen)
		if plen > 0 {
			if _, err := io.ReadFull(conn, payload); err != nil {
				return nil, fmt.Errorf("read payload: %w", err)
			}
		}

		switch pt {
		case nwayTTSPacketHead:
			if plen >= 4 {
				sampleRate = int(binary.LittleEndian.Uint32(payload[0:4]))
				slog.Debug("nway-tts head", "sample_rate", sampleRate)
			}
		case nwayTTSPacketData:
			totalPCM += int(plen)
			if totalPCM > nwayTTSMaxTotalBytes {
				return nil, fmt.Errorf("total audio > %d bytes, safety abort", nwayTTSMaxTotalBytes)
			}
			samples := pcm16LEToInt16(payload)
			pcm16Samples = append(pcm16Samples, samples...)
		case nwayTTSPacketEnd:
			slog.Debug("nway-tts end", "total_samples", len(pcm16Samples), "sample_rate", sampleRate)
			goto done
		case nwayTTSPacketErr:
			return nil, fmt.Errorf("tts error: %s", string(payload))
		default:
			slog.Warn("nway-tts unknown packet", "type", pt, "plen", plen)
		}
	}

done:
	if len(pcm16Samples) == 0 {
		slog.Error("nway-tts no audio received")
		return nil, nil
	}

	// 4. 重采样到 8kHz（C 侧 ai_send_tx_audio format=1 固定 8kHz PCM16）
	//    本地 ntts-server 正常返回 8000（HEAD 报文声明）；16k/22.05k/24k/48k 也要兼容，
	//    否则换模型/换音色后整通电话直接没声音。
	if sampleRate == 0 {
		slog.Warn("nway-tts HEAD 缺失，按 8kHz 处理")
		sampleRate = 8000
	}
	if sampleRate != 8000 {
		if sampleRate < 8000 {
			return nil, fmt.Errorf("sample_rate %d 低于 8kHz，无法降采样", sampleRate)
		}
		before := len(pcm16Samples)
		pcm16Samples = resamplePCM(pcm16Samples, sampleRate, 8000)
		slog.Debug("nway-tts resample", "from", sampleRate, "to", 8000,
			"samples_in", before, "samples_out", len(pcm16Samples))
	}
	pcm16Bytes := int16ToPcm16LE(pcm16Samples)
	slog.Info("nway-tts synthesized", "bytes", len(pcm16Bytes), "samples", len(pcm16Samples), "sr", sampleRate)
	return pcm16Bytes, nil
}

// SynthesizeStream — 流式合成：每个 DATA 包到达就立即回调，首音延迟 ≈ 首包时间。
// 仅当 HEAD 声明 8kHz 时逐包直推（本地 ntts-server 即 8kHz）；
// 非 8kHz 需要整段重采样，退化为「收完再一次性回调」，行为等价于 Synthesize。
func (t *NWayTTS) SynthesizeStream(ctx context.Context, text string, onChunk func(pcm []byte) error) error {
	textBytes := []byte(text)
	if len(textBytes) == 0 {
		return nil
	}

	dialer := net.Dialer{Timeout: t.timeout}
	conn, err := dialer.DialContext(ctx, "tcp", t.addr)
	if err != nil {
		slog.Error("nway-tts dial failed", "addr", t.addr, "err", err)
		return fmt.Errorf("nway-tts dial %s: %w", t.addr, err)
	}
	defer conn.Close()
	if tc, ok := conn.(*net.TCPConn); ok {
		_ = tc.SetDeadline(time.Now().Add(t.timeout))
	}

	lenBuf := make([]byte, 4)
	binary.LittleEndian.PutUint32(lenBuf, uint32(len(textBytes)))
	if _, err := conn.Write(lenBuf); err != nil {
		return fmt.Errorf("write len: %w", err)
	}
	if _, err := conn.Write(textBytes); err != nil {
		return fmt.Errorf("write text: %w", err)
	}

	sampleRate := 0
	totalPCM := 0
	var pending []int16 // 仅非 8kHz 时用于整段重采样
	streamed := 0       // 已回调的字节数（日志用）

	for {
		// 消费方（会话/通话）结束后尽快退出，不再阻塞读
		select {
		case <-ctx.Done():
			return ctx.Err()
		default:
		}

		var typeBuf [1]byte
		if _, err := io.ReadFull(conn, typeBuf[:]); err != nil {
			if streamed > 0 {
				slog.Warn("nway-tts stream read type failed", "err", err, "streamed_bytes", streamed)
				return nil
			}
			return fmt.Errorf("read type: %w", err)
		}
		pt := typeBuf[0]

		var plenBuf [4]byte
		if _, err := io.ReadFull(conn, plenBuf[:]); err != nil {
			return fmt.Errorf("read plen: %w", err)
		}
		plen := binary.LittleEndian.Uint32(plenBuf[:])
		if plen > nwayTTSMaxPayload {
			return fmt.Errorf("payload_len %d too large", plen)
		}

		payload := make([]byte, plen)
		if plen > 0 {
			if _, err := io.ReadFull(conn, payload); err != nil {
				return fmt.Errorf("read payload: %w", err)
			}
		}

		switch pt {
		case nwayTTSPacketHead:
			if plen >= 4 {
				sampleRate = int(binary.LittleEndian.Uint32(payload[0:4]))
				slog.Debug("nway-tts head", "sample_rate", sampleRate)
			}
		case nwayTTSPacketData:
			totalPCM += int(plen)
			if totalPCM > nwayTTSMaxTotalBytes {
				return fmt.Errorf("total audio > %d bytes, safety abort", nwayTTSMaxTotalBytes)
			}
			// 8kHz（或 HEAD 尚未到达时的默认）直接推；DATA 本身已是 PCM16_LE，无需转换
			if sampleRate == 0 || sampleRate == 8000 {
				if len(payload) == 0 {
					continue
				}
				if streamed == 0 {
					// 首包到达 —— 这是「首音延迟」的物理起点
					slog.Info("nway-tts first chunk", "bytes", len(payload))
				}
				streamed += len(payload)
				if err := onChunk(payload); err != nil {
					slog.Info("nway-tts stream aborted by consumer", "streamed_bytes", streamed, "err", err)
					return err
				}
			} else {
				pending = append(pending, pcm16LEToInt16(payload)...)
			}
		case nwayTTSPacketEnd:
			goto done
		case nwayTTSPacketErr:
			return fmt.Errorf("tts error: %s", string(payload))
		default:
			slog.Warn("nway-tts unknown packet", "type", pt, "plen", plen)
		}
	}

done:
	// 非 8kHz：整段重采样后一次性回调
	if sampleRate != 0 && sampleRate != 8000 {
		if sampleRate < 8000 {
			return fmt.Errorf("sample_rate %d 低于 8kHz，无法降采样", sampleRate)
		}
		pcm16Samples := resamplePCM(pending, sampleRate, 8000)
		pcmBytes := int16ToPcm16LE(pcm16Samples)
		if len(pcmBytes) > 0 {
			streamed += len(pcmBytes)
			if err := onChunk(pcmBytes); err != nil {
				return err
			}
		}
	}
	slog.Info("nway-tts streamed", "bytes", streamed, "sr", sampleRate)
	if streamed == 0 {
		slog.Error("nway-tts stream no audio received")
	}
	return nil
}
