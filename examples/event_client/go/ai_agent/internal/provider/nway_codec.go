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

// resamplePCM — 任意采样率 → 目标采样率（线性插值）。
// 用于把 ntts 返回的 16k/22.05k/24k/44.1k/48k 音频统一转成 C 侧要求的 8kHz PCM16。
// 升采样（8k→16k）时行为等价于原来的点翻倍，保持 ASR 侧行为不变。
func resamplePCM(in []int16, srcRate, dstRate int) []int16 {
	if srcRate == dstRate || len(in) == 0 || srcRate <= 0 || dstRate <= 0 {
		return in
	}
	outLen := int(int64(len(in)) * int64(dstRate) / int64(srcRate))
	if outLen <= 0 {
		return nil
	}
	out := make([]int16, outLen)
	ratio := float64(srcRate) / float64(dstRate)
	last := len(in) - 1
	for i := 0; i < outLen; i++ {
		pos := float64(i) * ratio
		i0 := int(pos)
		if i0 >= last {
			out[i] = in[last]
			continue
		}
		frac := pos - float64(i0)
		v := float64(in[i0])*(1-frac) + float64(in[i0+1])*frac
		out[i] = int16(v)
	}
	return out
}
