package main

/*
 * tts.go — NWAY TTS 兜底
 *
 * 什么时候用：MiniCPM-o 走完流式推理后一块音频都没给（部分量化/版本只返回文本），
 * 此时用 nway-tts-tcp 把回复文本合成成 PCM16 LE 8kHz 回放，保证通话不断音。
 *
 * 协议 v2（与 ai_agent/internal/provider/nway_tts.go 完全一致）：
 *   客户端 → 服务端: 4B_LE(text_len) + UTF-8 text
 *   服务端 → 客户端: 循环 { 1B type | 4B_LE payload_len | payload }
 *     0x01 HEAD — payload[0:4] = u32 LE sample_rate
 *     0x02 DATA — payload = PCM16_LE
 *     0x03 END  — 结束
 *     0xFF ERR  — payload = 错误信息
 */

import (
	"bytes"
	"context"
	"encoding/binary"
	"fmt"
	"io"
	"net"
	"time"
)

const (
	nwayTTSHead       = 0x01
	nwayTTSData       = 0x02
	nwayTTSEnd        = 0x03
	nwayTTSErr        = 0xFF
	nwayTTSMaxPayload = 16 << 20 // 单包上限
	nwayTTSMaxTotal   = 32 << 20 // 总音频上限，防 OOM
)

// nwayTTS — nway-tts-tcp 客户端
type nwayTTS struct {
	Addr    string
	Timeout time.Duration
}

// newNwayTTS — addr 为空时返回 nil，调用方按「未启用兜底」处理
func newNwayTTS(addr string) *nwayTTS {
	if addr == "" {
		return nil
	}
	return &nwayTTS{Addr: addr, Timeout: 60 * time.Second}
}

// Synthesize — 文本 → PCM16 LE 8kHz mono
func (t *nwayTTS) Synthesize(ctx context.Context, text string) ([]byte, error) {
	textBytes := []byte(text)
	if len(textBytes) == 0 {
		return nil, nil
	}

	d := net.Dialer{Timeout: 5 * time.Second}
	conn, err := d.DialContext(ctx, "tcp", t.Addr)
	if err != nil {
		return nil, fmt.Errorf("nway-tts dial %s: %w", t.Addr, err)
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(t.Timeout))

	lenBuf := make([]byte, 4)
	binary.LittleEndian.PutUint32(lenBuf, uint32(len(textBytes)))
	if _, err := conn.Write(lenBuf); err != nil {
		return nil, fmt.Errorf("nway-tts write len: %w", err)
	}
	if _, err := conn.Write(textBytes); err != nil {
		return nil, fmt.Errorf("nway-tts write text: %w", err)
	}

	var pcmBuf bytes.Buffer
	sampleRate := 0

readLoop:
	for {
		var hdr [5]byte
		if _, err := io.ReadFull(conn, hdr[:]); err != nil {
			// 连接断开时已收到的数据照样返回，避免整句没声
			if err == io.EOF || err == io.ErrUnexpectedEOF {
				break
			}
			return nil, fmt.Errorf("nway-tts read header: %w", err)
		}

		pt := hdr[0]
		plen := binary.LittleEndian.Uint32(hdr[1:])
		if plen > nwayTTSMaxPayload {
			return nil, fmt.Errorf("nway-tts payload_len %d too large", plen)
		}

		payload := make([]byte, plen)
		if plen > 0 {
			if _, err := io.ReadFull(conn, payload); err != nil {
				return nil, fmt.Errorf("nway-tts read payload: %w", err)
			}
		}

		switch pt {
		case nwayTTSHead:
			if plen >= 4 {
				sampleRate = int(binary.LittleEndian.Uint32(payload[:4]))
			}
		case nwayTTSData:
			if pcmBuf.Len()+len(payload) > nwayTTSMaxTotal {
				return nil, fmt.Errorf("nway-tts total audio > %d bytes, safety abort", nwayTTSMaxTotal)
			}
			pcmBuf.Write(payload)
		case nwayTTSEnd:
			break readLoop
		case nwayTTSErr:
			return nil, fmt.Errorf("nway-tts error: %s", string(payload))
		}
	}

	if pcmBuf.Len() == 0 {
		return nil, nil
	}
	if sampleRate == 0 {
		sampleRate = 8000
	}
	pcm := pcmBuf.Bytes()
	if sampleRate == 8000 {
		return pcm, nil
	}
	return resamplePCM16LE(pcm, sampleRate, 8000), nil
}

// resamplePCM16LE — PCM16 LE 任意采样率 → 目标采样率（线性插值）
func resamplePCM16LE(pcm []byte, srcRate, dstRate int) []byte {
	if srcRate == dstRate || srcRate <= 0 || dstRate <= 0 || len(pcm) < 4 {
		return pcm
	}
	n := len(pcm) / 2
	in := make([]float32, n)
	for i := 0; i < n; i++ {
		in[i] = float32(int16(binary.LittleEndian.Uint16(pcm[i*2:]))) / 32768.0
	}
	return Float32ToPCM16Int16LE(resampleFloat32(in, srcRate, dstRate))
}
