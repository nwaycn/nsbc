package main

/*
 * player.go — 通话下行音频播放器
 *
 * 欢迎语、MiniCPM-o 原生 TTS、NWAY 兜底 TTS 全部走这里：
 *   - 绝对时钟控节奏：多个流式分块之间不会因为计算/网络耗时产生累积漂移
 *   - 每 5 帧（200ms）做一次 barge-in VAD 检查
 *   - 与主循环共享 ttsPlaying 原子标志（不用 channel，避免播放被主循环阻塞）
 */

import (
	"sync/atomic"
	"time"
)

const (
	playerFrameBytes = 640 // 40ms PCM16 LE @8kHz (320 samples × 2 bytes)
	playerFrameMs    = 40
)

// audioPlayer — 单通电话的播放器（一个 goroutine 消费一个 chan）
type audioPlayer struct {
	apiBase  string
	apiToken string
	callID   string
	ws       *wsTransport
	cs       *callSession
	bargeIn  bool
	bargeRMS int

	playing *atomic.Bool
	stopped atomic.Bool

	// muted — 被打断后静音，直到 VAD 回到 SILENCE 才允许继续播
	// （否则用户还在说话时，模型这边持续出音会被反复推给对端）
	muted bool

	nextDue time.Time
}

func newAudioPlayer(cfg *agentConfig, callID string, ws *wsTransport, cs *callSession, playing *atomic.Bool) *audioPlayer {
	return &audioPlayer{
		apiBase:  cfg.APIBase,
		apiToken: cfg.APIToken,
		callID:   callID,
		ws:       ws,
		cs:       cs,
		bargeIn:  cfg.BargeIn,
		bargeRMS: cfg.BargeInRMS,
		playing:  playing,
	}
}

func (p *audioPlayer) stop() { p.stopped.Store(true) }

// enqueue — 非阻塞入队；队列满时丢最旧一块，保证推理 goroutine 不被播放拖住
func (p *audioPlayer) enqueue(ch chan []byte, pcm []byte) {
	if len(pcm) == 0 || p.stopped.Load() {
		return
	}
	select {
	case ch <- pcm:
		return
	default:
	}
	// 队列已满：丢最旧一块，再尝试入队
	select {
	case <-ch:
	default:
	}
	select {
	case ch <- pcm:
	default:
	}
}

// run — 播放 goroutine
func (p *audioPlayer) run(ch <-chan []byte) {
	idle := true
	for {
		select {
		case chunk, ok := <-ch:
			if !ok {
				p.playing.Store(false)
				return
			}
			if len(chunk) == 0 || p.stopped.Load() {
				continue
			}
			p.playing.Store(true)
			idle = false
			if !p.play(chunk) {
				p.playing.Store(false)
				idle = true
			}
		default:
			if !idle {
				idle = true
				p.playing.Store(false)
			}
			time.Sleep(5 * time.Millisecond)
		}
	}
}

// play — 按 40ms 一帧推给内核，返回 false 表示被打断或链路断开
func (p *audioPlayer) play(pcm16 []byte) bool {
	// 被打断后先静音：用户还在说话就直接丢掉这块音频，等 VAD 静音再恢复
	if p.muted {
		vad := aiVadState(p.apiBase, p.apiToken, p.callID)
		if vad.aState == "SPEECH" && vad.aRms >= p.bargeRMS {
			return false
		}
		p.muted = false
	}

	if p.nextDue.IsZero() || time.Since(p.nextDue) > 2*time.Second {
		p.nextDue = time.Now()
	}

	sent := 0
	for off := 0; off < len(pcm16); off += playerFrameBytes {
		if p.cs != nil {
			select {
			case <-p.cs.stopped:
				return false
			case <-p.cs.done:
				return false
			default:
			}
		}
		if p.bargeIn && sent > 0 && sent%5 == 0 {
			if vad := aiVadState(p.apiBase, p.apiToken, p.callID); vad.aState == "SPEECH" && vad.aRms >= p.bargeRMS {
				p.muted = true // 后续音频块在 play 开头被丢弃，直到用户说完
				return false
			}
		}

		end := off + playerFrameBytes
		if end > len(pcm16) {
			end = len(pcm16)
		}
		var ok bool
		if p.ws != nil {
			ok = p.ws.sendTx(pcm16[off:end])
		} else {
			ok = aiSendTx(p.apiBase, p.apiToken, p.callID, pcm16[off:end], true)
		}
		if !ok {
			return false
		}

		sent++
		p.nextDue = p.nextDue.Add(playerFrameMs * time.Millisecond)
		if d := time.Until(p.nextDue); d > 0 {
			time.Sleep(d)
		}
	}
	return true
}
