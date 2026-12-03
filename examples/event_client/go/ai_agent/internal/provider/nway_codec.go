// Package provider
// nway_codec.go — PCM16 LE codec & 重采样辅助函数
// 从简易版 providers.go 直接搬过来（零改动），nway_asr.go / nway_tts.go 共享。
package provider

import "encoding/binary"

// pcm16LEToInt16: 小端 PCM16 字节流 → int16 slice
func pcm16LEToInt16(data []byte) []int16 {
	if len(data) == 0 {
		return nil
	}
	n := len(data) / 2
	out := make([]int16, n)
	for i := 0; i < n; i++ {
		out[i] = int16(binary.LittleEndian.Uint16(data[i*2:]))
	}
	return out
}

// int16ToPcm16LE: int16 slice → 小端 PCM16 字节流
func int16ToPcm16LE(samples []int16) []byte {
	out := make([]byte, len(samples)*2)
	for i, s := range samples {
		binary.LittleEndian.PutUint16(out[i*2:], uint16(s))
	}
	return out
}

// upsample8kTo16k: 每个点翻倍（线性插值更准，但翻倍对 ASR/TTS 足够）
func upsample8kTo16k(in []int16) []int16 {
	out := make([]int16, len(in)*2)
	for i, s := range in {
		out[i*2] = s
		out[i*2+1] = s
	}
	return out
}

// downsample16kTo8k: 隔点取（偶数样本保留）
func downsample16kTo8k(in []int16) []int16 {
	n := len(in) / 2
	out := make([]int16, n)
	for i := 0; i < n; i++ {
		out[i] = in[i*2]
	}
	return out
}
