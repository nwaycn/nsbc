package main

// audio_file.go — 话术节点「真人录音」放音支持
//
// 运行时链路：flow.CurrentContents() → tts_text 走 TTS，audio_file 读文件 →
// 统一转 PCM16 LE 8kHz mono → sendAudioPaced 发送（与 TTS 输出格式一致）。
//
// 支持格式：
//   - WAV（RIFF/WAVE，PCM 8bit/16bit，单/双声道，任意采样率 → 重采样 8k）
//   - 裸 PCM（无 RIFF 头，默认按 PCM16 LE 8kHz mono 处理）
//
// 不支持 mp3/mp4（需第三方解码器），由上传接口在入口拦截。

import (
	"encoding/binary"
	"fmt"
	"os"
	"sort"
)

// LoadWavToPCM16_8k 读取 wav/pcm 文件，输出 PCM16 LE 8kHz mono 字节流
func LoadWavToPCM16_8k(path string) ([]byte, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	// 非 RIFF → 当裸 PCM16 LE 8k mono
	if len(data) < 12 || string(data[0:4]) != "RIFF" || string(data[8:12]) != "WAVE" {
		return data, nil
	}

	var (
		audioFormat   int
		channels      int
		sampleRate    int
		bitsPerSample int
		pcm           []byte
	)
	i := 12
	for i+8 <= len(data) {
		id := string(data[i : i+4])
		size := int(binary.LittleEndian.Uint32(data[i+4 : i+8]))
		body := data[i+8:]
		if size > len(body) {
			size = len(body)
		}
		switch id {
		case "fmt ":
			if size >= 16 {
				audioFormat = int(binary.LittleEndian.Uint16(body[0:2]))
				channels = int(binary.LittleEndian.Uint16(body[2:4]))
				sampleRate = int(binary.LittleEndian.Uint32(body[4:8]))
				bitsPerSample = int(binary.LittleEndian.Uint16(body[14:16]))
			}
		case "data":
			pcm = body[:size]
		}
		i += 8 + size
		if size%2 == 1 { // chunk 偶数对齐
			i++
		}
	}
	if len(pcm) == 0 {
		return nil, fmt.Errorf("wav: no data chunk")
	}
	if audioFormat != 1 {
		return nil, fmt.Errorf("wav: unsupported audioFormat %d (need PCM=1)", audioFormat)
	}
	if channels <= 0 {
		channels = 1
	}

	var samples []int16
	switch bitsPerSample {
	case 8:
		frames := len(pcm) / channels
		samples = make([]int16, frames)
		for k := 0; k < frames; k++ {
			v := int16(pcm[k*channels]) - 128
			samples[k] = v << 8
		}
	case 16:
		if channels == 1 {
			samples = Pcm16LEToInt16(pcm)
		} else {
			total := len(pcm) / 2
			frames := total / channels
			samples = make([]int16, frames)
			for k := 0; k < frames; k++ {
				samples[k] = int16(binary.LittleEndian.Uint16(pcm[(k*channels)*2:]))
			}
		}
	default:
		return nil, fmt.Errorf("wav: unsupported bitsPerSample %d (need 8/16)", bitsPerSample)
	}

	if sampleRate > 0 && sampleRate != 8000 {
		samples = resampleLinear(samples, sampleRate, 8000)
	}
	return Int16ToPcm16LE(samples), nil
}

// resampleLinear — 线性插值重采样（本地实现，避免依赖 provider 包私有函数）
func resampleLinear(in []int16, srcRate, dstRate int) []int16 {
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
		out[i] = int16(float64(in[i0])*(1-frac) + float64(in[i0+1])*frac)
	}
	return out
}

// buildNodeAudio 按当前节点内容段顺序拼接放音 PCM（tts_text + audio_file 混播）
//
// 无内容段时回退到单句 say（旧版 YAML 兼容）。
func buildNodeAudio(flow *FlowRuntime, tts TTSProvider) []byte {
	contents := flow.CurrentContents()
	if len(contents) == 0 {
		if s := flow.CurrentSay(); s != "" {
			return tts.Synthesize(s)
		}
		return nil
	}
	// 按 order 稳定排序（Order<=0 视为 0，保持原顺序）
	ordered := make([]FlowContent, len(contents))
	copy(ordered, contents)
	sort.SliceStable(ordered, func(i, j int) bool { return ordered[i].Order < ordered[j].Order })

	var out []byte
	for _, c := range ordered {
		switch c.Type {
		case "audio_file":
			if c.AudioPath == "" {
				continue
			}
			pcm, err := LoadWavToPCM16_8k(c.AudioPath)
			if err != nil {
				fmt.Fprintf(stderr, "[flow] audio_file %s 加载失败: %v\n", c.AudioPath, err)
				continue
			}
			out = append(out, pcm...)
		default: // tts_text
			if c.Text != "" {
				out = append(out, tts.Synthesize(c.Text)...)
			}
		}
	}
	return out
}
