/* main.go — Go External AI Agent（daemon 模式）
 *
 * 纯 stdlib，零第三方依赖。套 PROTOCOL.md §4 + §4.4
 *
 * 架构：
 *   daemon 常驻 → SSE 订阅 /api/v1/calls/stream → 收到 CALL_ANSWERED
 *   → go handleCall(callID) 每通一个 goroutine → producer=1 → greeting
 *   → 主循环（ASR→LLM→TTS）→ CALL_END 事件退出
 *
 * Provider：
 *   --asr mock|whisper|nway  --llm mock|ollama|openai_chat  --tts mock|elevenlabs|nway
 *
 * 用法（daemon 模式，一直监听）：
 *   go run main.go --api-base https://nsbc-web.local:443 --api-token <ext_key> \
 *       --asr nway --tts nway --llm mock
 *
 * 用法（单通模式，手动指定 call-id）：
 *   go run main.go --api-base https://nsbc-web.local:443 --api-token <ext_key> \
 *       --call-id <call_id> --asr nway --tts nway
 */
package main

import (
	"bufio"
	"bytes"
	"crypto/rand"
	"crypto/sha1"
	"crypto/tls"
	"encoding/base64"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"os"
	"os/signal"
	"strings"
	"sync"
	"syscall"
	"time"

	"event_client/ai_agent/internal/nsbc"
	"event_client/internal/singleton"
	"event_client/nsbc_sdk"
)

// =============================================================================
// HTTP cmd + AI pass-through API（和 Python client.py 对称）
// =============================================================================

var stderr = os.Stderr

// welcomeText 是静态欢迎语；cachedGreeting 在 daemon 启动时预合成一次，
// 避免每通来电都阻塞等 ONNX TTS（比实时慢时，短通话在 BYE 前都拿不到欢迎语）。
const welcomeText = "你好，我是 sbc 智能客服，请问有什么能为您服务！"

var cachedGreeting []byte

// insecureTLS 由 --insecure 显式开启：默认校验服务端证书（P1-9）。
var insecureTLS bool

// ★ 全局共享 http.Transport —— 复用 TCP 连接，避免 TIME_WAIT 爆炸
// 原来 cmd() 每次 new Transport → 每次独立 TCP → 28231 个 TIME_WAIT！
var (
	globalTransport = &http.Transport{
		TLSClientConfig:     &tls.Config{},
		MaxIdleConns:        32,
		MaxIdleConnsPerHost: 32,
		IdleConnTimeout:     90 * time.Second,
	}
	globalHTTPClient = &http.Client{Transport: globalTransport, Timeout: 30 * time.Second}
)

func cmd(apiBase, apiToken, command string, timeout time.Duration) (int, string) {
	body, _ := json.Marshal(map[string]string{"cmd": command})
	req, _ := http.NewRequest("POST", strings.TrimRight(apiBase, "/")+"/ext/v1/cmd",
		bytes.NewReader(body))
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Accept", "text/plain")
	req.Header.Set("Authorization", "Bearer "+apiToken)
	// ★ 复用全局 Transport —— TCP keep-alive 自动生效
	hc := globalHTTPClient
	if timeout != 0 {
		hc = &http.Client{Transport: globalTransport, Timeout: timeout}
	}
	resp, err := hc.Do(req)
	if err != nil {
		return -1, err.Error()
	}
	defer resp.Body.Close()
	data, _ := io.ReadAll(resp.Body)
	if resp.StatusCode != 200 {
		return resp.StatusCode, string(data)
	}
	return 0, string(data)
}

func checkOK(rc int, out string) bool {
	return rc == 0 && strings.Contains(out, "OK") && !strings.Contains(out, "ERR")
}

const maxCmdLine = 4096

func aiSetProducer(apiBase, apiToken, callID string, producer int) bool {
	rc, out := cmd(apiBase, apiToken, fmt.Sprintf("ai-set-producer %s %d", callID, producer), 10*time.Second)
	fmt.Printf("[ai] set_producer call=%s producer=%d → %s\n", callID, producer, truncate(out, 150))
	if checkOK(rc, out) {
		return true
	}
	// cleanup 阶段 session 可能已被 C 侧 call_destroy 清除，
	// producer=0 的语义是"标记 AI 不再接管"，session 不存在就等于"没在接管"，视为成功。
	if producer == 0 && strings.Contains(out, "notfound") {
		fmt.Printf("[ai] set_producer producer=0 notfound (session 已清) → 视为 OK\n")
		return true
	}
	return false
}

type vadResp struct {
	aState, bState string
	aRms, bRms     int
}

func aiVadState(apiBase, apiToken, callID string) vadResp {
	rc, out := cmd(apiBase, apiToken, fmt.Sprintf("ai-vad-state %s", callID), 5*time.Second)
	if rc != 0 {
		return vadResp{aState: "SILENCE", bState: "SILENCE"}
	}
	r := vadResp{aState: "SILENCE", bState: "SILENCE"}
	for _, line := range strings.Split(out, "\n") {
		line = strings.TrimSpace(line)
		if strings.HasPrefix(line, "OK A_leg=") {
			parts := strings.Fields(strings.TrimPrefix(line, "OK A_leg="))
			if len(parts) > 0 {
				r.aState = parts[0]
			}
			if len(parts) > 1 {
				fmt.Sscanf(parts[1], "rms=%d", &r.aRms)
			}
		} else if strings.HasPrefix(line, "OK B_leg=") {
			parts := strings.Fields(strings.TrimPrefix(line, "OK B_leg="))
			if len(parts) > 0 {
				r.bState = parts[0]
			}
			if len(parts) > 1 {
				fmt.Sscanf(parts[1], "rms=%d", &r.bRms)
			}
		}
	}
	return r
}

// sendAudioPaced 把 PCM16_LE 音频按实时节奏分片推给内核（format=1）。
//
// C 侧 bridge_send_raw 单帧上限 2048B（扣 12B RTP 头），整段直塞会被
// -EMSGSIZE 拒绝，ai_send_tx_audio 再归为 NSBC_NOENT（rc=-6）。
// 每片 640B（40ms PCM16_LE @8kHz：320 samples × 16bit）以降低 HTTPS+UDS 单次往返开销；
// C 侧 ai_send_tx_audio(format=1) 会直接用 G.711 encoder.encode() 一次编码到对端 codec。
// bargeHitsNeeded：连续多少次 VAD 命中才判定为用户插话（每次轮询 200ms）。
// 单次呼吸声/环境噪声不应打断整句播报，尤其挂断前的告别语。
var bargeHitsNeeded = 3

func sendAudioPaced(apiBase, apiToken, callID string, pcm16 []byte,
	ws *wsTransport, cs *callSession, bargeIn bool, bargeRMS int) bool {
	// 单次推送 2880B = 180ms 音频：受 /ext/v1/cmd 命令 4096 字节上限约束
	// （b64 膨胀 4/3 后仍有余量）。原 640B/40ms 一帧一次 HTTPS 请求，
	// 请求耗时接近或超过 40ms 时推速低于播放速度，C 侧 ring 饥饿 → 开头断续。
	const frameBytes = 2880
	const frameMs = 180
	const bargeStepMs = 200
	start := time.Now()
	sent := 0
	sentMs := 0
	lastBarge := -10000
	bargeHits := 0
	for off := 0; off < len(pcm16); off += frameBytes {
		if cs != nil {
			select {
			case <-cs.stopped:
				return false
			case <-cs.done:
				return false
			default:
			}
		}
		// barge-in 去抖：每 200ms 采样一次，连续 bargeHitsNeeded 次命中才中断。
		if bargeIn && sentMs-lastBarge >= bargeStepMs {
			lastBarge = sentMs
			if vad := aiVadState(apiBase, apiToken, callID); vad.aState == "SPEECH" && vad.aRms >= bargeRMS {
				bargeHits++
				if bargeHits >= bargeHitsNeeded {
					fmt.Printf("[ai_agent] ★ barge-in! 用户持续说话 → 停 TTS (rms=%d hits=%d)\n",
						vad.aRms, bargeHits)
					return false
				}
			} else {
				bargeHits = 0
			}
		}
		end := off + frameBytes
		if end > len(pcm16) {
			end = len(pcm16)
		}
		var ok bool
		if ws != nil {
			ok = ws.sendTx(pcm16[off:end])
		} else {
			ok = aiSendTx(apiBase, apiToken, callID, pcm16[off:end], true) // format=1 PCM16
		}
		if !ok {
			return false
		}
		sent++
		sentMs += (end - off) / 16
		due := start.Add(time.Duration(sent*frameMs) * time.Millisecond)
		if d := time.Until(due); d > 0 {
			time.Sleep(d)
		}
	}
	return true
}

// streamTTSPlayback 边合成边推送：首个 DATA 包到达即开始发往 C 侧播放，
// 首字延迟从「整句合成完（~2.3s）」降到「首包到达」。内部按已发送时长
// 做实时 pacing（合成快于实时时限速），并每 ~600ms 检查一次 barge-in。
func streamTTSPlayback(st StreamTTS, text, apiBase, apiToken, callID string,
	ws *wsTransport, cs *callSession, bargeIn bool, bargeRMS int, bytesOut *int) error {

	const pushChunk = 2880 // 受 /ext/v1/cmd 4096 字节上限约束
	start := time.Now()
	sentMs := 0
	lastBarge := -10000
	bargeHits := 0
	aborted := false

	err := st.SynthesizeStream(text, func(pcm []byte) bool {
		if cs != nil {
			select {
			case <-cs.stopped:
				return false
			case <-cs.done:
				return false
			default:
			}
		}
		// barge-in 去抖：每 200ms 采样一次，连续 bargeHitsNeeded 次命中才中断。
		if bargeIn && sentMs-lastBarge >= 200 {
			lastBarge = sentMs
			if vad := aiVadState(apiBase, apiToken, callID); vad.aState == "SPEECH" && vad.aRms >= bargeRMS {
				bargeHits++
				if bargeHits >= bargeHitsNeeded {
					fmt.Printf("[ai_agent] ★ barge-in! 用户持续说话 → 停 TTS (rms=%d hits=%d)\n",
						vad.aRms, bargeHits)
					aborted = true
					return false
				}
			} else {
				bargeHits = 0
			}
		}
		for off := 0; off < len(pcm); off += pushChunk {
			end := off + pushChunk
			if end > len(pcm) {
				end = len(pcm)
			}
			piece := pcm[off:end]
			var ok bool
			if ws != nil {
				ok = ws.sendTx(piece)
			} else {
				ok = aiSendTx(apiBase, apiToken, callID, piece, true)
			}
			if !ok {
				return false
			}
			*bytesOut += len(piece)
			sentMs += len(piece) / 16 // 8kHz PCM16：16B = 1ms
		}
		if due := start.Add(time.Duration(sentMs) * time.Millisecond); true {
			if d := time.Until(due); d > 0 {
				time.Sleep(d)
			}
		}
		return true
	})
	if aborted {
		return nil
	}
	return err
}

func aiRequestTransfer(apiBase, apiToken, callID, dest string) (bool, string) {
	rc, out := cmd(apiBase, apiToken, fmt.Sprintf("ai-request-transfer %s %s", callID, dest), 10*time.Second)
	fmt.Printf("[ai] ★ request_transfer call=%s dest=%s → %s\n", callID, dest, truncate(out, 120))
	return checkOK(rc, out), out
}

func aiHangup(apiBase, apiToken, callID string) bool {
	// C 侧只注册了下划线版 uuid_kill（src/oam/call_commands.c L2462），
	// uuid-kill 是审计日志标签，不是命令名。
	rc, out := cmd(apiBase, apiToken, fmt.Sprintf("uuid_kill %s", callID), 10*time.Second)
	fmt.Printf("[ai] ★ hangup call=%s → %s\n", callID, truncate(out, 120))
	return checkOK(rc, out)
}

func aiGetRx(apiBase, apiToken, callID string, maxBytes int) []byte {
	rc, out := cmd(apiBase, apiToken, fmt.Sprintf("ai-get-rx %s %d", callID, maxBytes), 5*time.Second)
	if rc != 0 {
		return nil
	}
	for _, line := range strings.Split(out, "\n") {
		if strings.HasPrefix(line, "b64:") {
			b, err := base64.StdEncoding.DecodeString(strings.TrimSpace(strings.TrimPrefix(line, "b64:")))
			if err != nil {
				return nil
			}
			return b
		}
	}
	return nil
}

func aiSendTx(apiBase, apiToken, callID string, pcmBytes []byte, formatPCM16 bool) bool {
	if len(pcmBytes) == 0 {
		return true
	}
	fmtNum := 0
	if formatPCM16 {
		fmtNum = 1
	}
	chunkCap := (maxCmdLine - 80) * 3 / 4
	for i := 0; i < len(pcmBytes); i += chunkCap {
		end := i + chunkCap
		if end > len(pcmBytes) {
			end = len(pcmBytes)
		}
		b64 := base64.StdEncoding.EncodeToString(pcmBytes[i:end])
		rc, out := cmd(apiBase, apiToken, fmt.Sprintf("ai-send-tx %s %d %s", callID, fmtNum, b64), 10*time.Second)
		if !checkOK(rc, out) {
			fmt.Fprintf(stderr, "[ai] send_tx FAILED chunk=%d rc=%d out=%s\n", i, rc, truncate(out, 100))
			return false
		}
	}
	return true
}

// =============================================================================
// WebSocket transport — RFC 6455 子集（纯 stdlib，零依赖）
// =============================================================================

const wsGUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"

type wsOpcode byte

const (
	wsOpContinuation wsOpcode = 0x0
	wsOpBinary       wsOpcode = 0x2
	wsOpClose        wsOpcode = 0x8
	wsOpPing         wsOpcode = 0x9
	wsOpPong         wsOpcode = 0xA
)

type wsFrame struct {
	opcode  wsOpcode
	payload []byte
}

type wsTransport struct {
	conn   net.Conn
	rw     *bufio.ReadWriter
	mu     sync.Mutex
	closed bool

	lastPingSent       time.Time
	lastClientActivity time.Time
	pendingPing        bool

	apiBase, apiToken, callID string
}

func newWsTransport(apiBase, apiToken, callID string) (*wsTransport, error) {
	base := strings.TrimRight(apiBase, "/")
	scheme := "ws"
	if strings.HasPrefix(base, "https://") {
		scheme = "wss"
		base = base[len("https://"):]
	} else if strings.HasPrefix(base, "http://") {
		base = base[len("http://"):]
	}
	wsURL := fmt.Sprintf("%s://%s/ws/ai-media/%s?token=%s", scheme, base, callID, url.QueryEscape(apiToken))

	hostPort := base
	if idx := strings.Index(base, "/"); idx >= 0 {
		hostPort = base[:idx]
	}
	if _, _, err := net.SplitHostPort(hostPort); err != nil {
		defaultPort := "80"
		if scheme == "wss" {
			defaultPort = "443"
		}
		hostPort = net.JoinHostPort(hostPort, defaultPort)
	}
	var conn net.Conn
	var err error
	if scheme == "wss" {
		conn, err = tls.Dial("tcp", hostPort,
			&tls.Config{InsecureSkipVerify: insecureTLS})
	} else {
		conn, err = net.DialTimeout("tcp", hostPort, 10*time.Second)
	}
	if err != nil {
		return nil, fmt.Errorf("dial %s: %w", wsURL, err)
	}

	keyBytes := make([]byte, 16)
	_, _ = rand.Read(keyBytes)
	key := base64.StdEncoding.EncodeToString(keyBytes)

	req, _ := http.NewRequest("GET", wsURL, nil)
	req.Header.Set("Upgrade", "websocket")
	req.Header.Set("Connection", "Upgrade")
	req.Header.Set("Sec-WebSocket-Key", key)
	req.Header.Set("Sec-WebSocket-Version", "13")

	rawReq := req.Method + " " + wsURL[len(scheme)+3:] + " HTTP/1.1\r\n"
	for k, v := range req.Header {
		rawReq += k + ": " + v[0] + "\r\n"
	}
	rawReq += "\r\n"

	if _, err = conn.Write([]byte(rawReq)); err != nil {
		conn.Close()
		return nil, fmt.Errorf("upgrade write: %w", err)
	}

	conn.SetReadDeadline(time.Now().Add(10 * time.Second))
	resp, err := http.ReadResponse(bufio.NewReader(conn), req)
	conn.SetReadDeadline(time.Time{})
	if err != nil {
		conn.Close()
		return nil, fmt.Errorf("upgrade response: %w", err)
	}
	if resp.StatusCode != 101 {
		conn.Close()
		return nil, fmt.Errorf("upgrade failed: %s", resp.Status)
	}

	expectedAccept := computeAccept(key)
	actualAccept := resp.Header.Get("Sec-WebSocket-Accept")
	if actualAccept != expectedAccept {
		conn.Close()
		return nil, fmt.Errorf("accept mismatch: got %q want %q", actualAccept, expectedAccept)
	}

	fmt.Printf("[WsTransport] 已连接 → handler 自动 producer=1 + VAD on\n")

	now := time.Now()
	return &wsTransport{
		conn:               conn,
		rw:                 bufio.NewReadWriter(bufio.NewReader(conn), bufio.NewWriter(conn)),
		lastPingSent:       now.Add(-30 * time.Second),
		lastClientActivity: now,
	}, nil
}

func computeAccept(key string) string {
	h := sha1.New()
	h.Write([]byte(key + wsGUID))
	return base64.StdEncoding.EncodeToString(h.Sum(nil))
}

func (t *wsTransport) wsRead() (wsFrame, error) {
	frame, fin, err := t.wsReadOne()
	if err != nil {
		return wsFrame{}, err
	}
	if fin {
		return frame, nil
	}
	// P2-16：分片消息（RFC 6455 §5.4）——继续读 continuation 帧直到 FIN 置位
	opcode := frame.opcode
	payload := frame.payload
	for !fin {
		next, nfin, err := t.wsReadOne()
		if err != nil {
			return wsFrame{}, err
		}
		switch next.opcode {
		case wsOpContinuation:
			payload = append(payload, next.payload...)
			if len(payload) > 256*1024 {
				return wsFrame{}, fmt.Errorf("fragmented message too large")
			}
			fin = nfin
		case wsOpPing, wsOpPong, wsOpClose:
			// 控制帧允许穿插在分片消息之间，忽略
		default:
			return wsFrame{}, fmt.Errorf("unexpected opcode 0x%X in fragmented message", byte(next.opcode))
		}
	}
	frame.opcode = opcode
	frame.payload = payload
	return frame, nil
}

// wsReadOne 读取单个 WebSocket 帧（可能只是分片中的一片），返回 (帧, FIN)。
func (t *wsTransport) wsReadOne() (wsFrame, bool, error) {
	// P2-13：50ms 只用于"首字节"轮询；帧已开始后改用整体超时读完
	// header/payload，避免大帧或慢链路读到一半被 50ms 截断导致流失步。
	t.conn.SetReadDeadline(time.Now().Add(50 * time.Millisecond))

	var hdr [2]byte
	if _, err := io.ReadFull(t.rw.Reader, hdr[:]); err != nil {
		return wsFrame{}, false, err
	}
	_ = t.conn.SetReadDeadline(time.Now().Add(5 * time.Second))

	fin := (hdr[0] & 0x80) != 0
	var opcode wsOpcode = wsOpcode(hdr[0] & 0x0F)
	masked := (hdr[1] & 0x80) != 0
	length := int(hdr[1] & 0x7F)

	if length == 126 {
		var lb [2]byte
		if _, err := io.ReadFull(t.rw.Reader, lb[:]); err != nil {
			return wsFrame{}, false, err
		}
		length = int(lb[0])<<8 | int(lb[1])
	} else if length == 127 {
		var lb [8]byte
		if _, err := io.ReadFull(t.rw.Reader, lb[:]); err != nil {
			return wsFrame{}, false, err
		}
		length = int(lb[4])<<24 | int(lb[5])<<16 | int(lb[6])<<8 | int(lb[7])
	}
	if length > 256*1024 {
		return wsFrame{}, false, fmt.Errorf("frame too large: %d", length)
	}

	var mask [4]byte
	if masked {
		if _, err := io.ReadFull(t.rw.Reader, mask[:]); err != nil {
			return wsFrame{}, false, err
		}
	}

	payload := make([]byte, length)
	if length > 0 {
		if _, err := io.ReadFull(t.rw.Reader, payload); err != nil {
			return wsFrame{}, false, err
		}
		if masked {
			for i := range payload {
				payload[i] ^= mask[i%4]
			}
		}
	}

	return wsFrame{opcode: opcode, payload: payload}, fin, nil
}

func (t *wsTransport) wsWrite(opcode wsOpcode, payload []byte) error {
	t.mu.Lock()
	defer t.mu.Unlock()

	n := len(payload)
	// P2-15：客户端 → 服务端帧必须加掩码（RFC 6455 §5.3），
	// 不加 MASK 会被严格的服务端实现直接断开连接。
	var maskKey [4]byte
	if _, err := rand.Read(maskKey[:]); err != nil {
		return err
	}
	masked := make([]byte, n)
	for i := 0; i < n; i++ {
		masked[i] = payload[i] ^ maskKey[i%4]
	}

	var buf []byte
	buf = append(buf, byte(0x80|byte(opcode)))
	switch {
	case n < 126:
		buf = append(buf, 0x80|byte(n))
	case n < 65536:
		buf = append(buf, 0x80|126, byte(n>>8), byte(n))
	default:
		buf = append(buf, 0x80|127,
			byte(uint64(n)>>56), byte(uint64(n)>>48), byte(uint64(n)>>40), byte(uint64(n)>>32),
			byte(n>>24), byte(n>>16), byte(n>>8), byte(n))
	}
	buf = append(buf, maskKey[:]...)
	buf = append(buf, masked...)

	if _, err := t.conn.Write(buf); err != nil {
		return err
	}
	return t.rw.Flush()
}

func (t *wsTransport) sendTx(pcmu []byte) bool {
	if len(pcmu) == 0 {
		return true
	}
	return t.wsWrite(wsOpBinary, pcmu) == nil
}

func (t *wsTransport) close() {
	t.mu.Lock()
	if t.closed {
		t.mu.Unlock()
		return
	}
	t.closed = true
	t.mu.Unlock()

	_ = t.wsWrite(wsOpClose, nil)
	t.conn.Close()
}

// =============================================================================
// Provider 工厂
// =============================================================================

func buildASR(name string, apiKey string, nwayAddr string, nasrClient string) ASRProvider {
	switch name {
	case "whisper":
		return &WhisperASR{APIKey: apiKey, Model: "whisper-1", TimeoutS: 30}
	case "nway":
		return &NWAYASR{Addr: nwayAddr, NasrClient: nasrClient}
	}
	return &MockASR{TriggerWord: "我想转人工", EnergyThreshold: 24}
}

func buildLLM(name, transferDest string, apiKey, endpoint, model string, transferKeywords []string) LLMProvider {
	switch name {
	case "ollama", "openai_chat", "deepseek":
		return &OllamaLLM{Driver: name, Model: model, Endpoint: endpoint, APIKey: apiKey,
			TransferDest: transferDest, TransferKeywords: transferKeywords, TimeoutS: 30}
	case "intent":
		// testing环境.md — nQwen/dist/intent-svc 监听 127.0.0.1:18880
		ep := endpoint
		if ep == "" {
			ep = "http://127.0.0.1:18880/classify"
		}
		return &IntentSvcLLM{
			Endpoint:     ep,
			RootNodeID:   "root",
			RootNodeName: "测试",
			Children: []IntentChild{
				{ID: "stock_query", Label: "库存", Priority: 10},
				{ID: "price_query", Label: "价格", Priority: 15},
			},
			TransferDest:     transferDest,
			TransferKeywords: transferKeywords,
			HangupKeywords:   []string{"挂断", "再见", "拜拜", "hangup", "bye"},
			TimeoutS:         5,
		}
	}
	return &MockLLM{TransferDest: transferDest,
		TransferKeywords: transferKeywords,
		HangupKeywords:   []string{"挂断", "再见", "拜拜", "hangup", "bye"}}
}

func buildTTS(name, apiKey, voiceID, nwayAddr string) TTSProvider {
	switch name {
	case "elevenlabs":
		return &ElevenLabsTTS{APIKey: apiKey, VoiceID: voiceID, ModelID: "eleven_monolingual_v1", TimeoutS: 15}
	case "nway":
		return &NWAYTTS{Addr: nwayAddr}
	}
	return &MockTTS{DurationMs: 2000}
}

// =============================================================================
// 每通电话的运行状态
// =============================================================================

type callSession struct {
	callID   string
	orig, to string        // 主被叫
	done     chan struct{} // 关闭时表示该通话已结束
	stopped  chan struct{} // 收到 hangup 事件时关闭
	stopOnce sync.Once
}

func newCallSession(callID, orig, to string) *callSession {
	return &callSession{
		callID:  callID,
		orig:    orig,
		to:      to,
		done:    make(chan struct{}),
		stopped: make(chan struct{}),
	}
}

func (s *callSession) markDone() {
	close(s.done)
}

func (s *callSession) markStopped() {
	s.stopOnce.Do(func() { close(s.stopped) })
}

// callTracker — 跟踪所有活跃的 per-call goroutine
type callTracker struct {
	mu    sync.Mutex
	calls map[string]*callSession
}

func newCallTracker() *callTracker {
	return &callTracker{calls: make(map[string]*callSession)}
}

func (t *callTracker) add(cs *callSession) bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	if _, exists := t.calls[cs.callID]; exists {
		return false // 已在处理
	}
	t.calls[cs.callID] = cs
	return true
}

func (t *callTracker) remove(callID string) {
	t.mu.Lock()
	defer t.mu.Unlock()
	delete(t.calls, callID)
}

// stopCall — CALL_END 事件到达，通知对应 goroutine 退出
func (t *callTracker) stopCall(callID string) {
	t.mu.Lock()
	defer t.mu.Unlock()
	if cs, ok := t.calls[callID]; ok {
		cs.markStopped()
	}
}

func (t *callTracker) activeCount() int {
	t.mu.Lock()
	defer t.mu.Unlock()
	return len(t.calls)
}

// =============================================================================
// aiSessionTracker — dual-event gate
// 只有收到 AI_SESSION_OPENED（C 侧拨号规则命中 ai app → 创建 ai_session）
// + CALL_ANSWERED (media established) before spawning handleCall.
// 防止普通通话（拨号规则没命中 ai）的 goroutine 空转浪费。
// =============================================================================

type aiSessionTracker struct {
	mu sync.Mutex
	ai map[string]bool // call_id → true 表示 C 侧已创建 ai_session
}

func newAISessionTracker() *aiSessionTracker {
	return &aiSessionTracker{ai: make(map[string]bool)}
}

func (t *aiSessionTracker) markOpened(callID string) {
	t.mu.Lock()
	defer t.mu.Unlock()
	t.ai[callID] = true
}

func (t *aiSessionTracker) markClosed(callID string) {
	t.mu.Lock()
	defer t.mu.Unlock()
	delete(t.ai, callID)
}

// isAICall — CALL_ANSWERED 时检查：C 侧有没有 AI_SESSION_OPENED 记录？
// 没有 → 拨号规则没命中 ai → 这是普通通话 → Go agent 不接管
func (t *aiSessionTracker) isAICall(callID string) bool {
	t.mu.Lock()
	defer t.mu.Unlock()
	return t.ai[callID]
}

// =============================================================================
// handleCall — 每通电话的 AI 处理 goroutine（daemon 模式入口）
// =============================================================================

func handleCall(
	cs *callSession,
	apiBase, apiToken string,
	transferDest string,
	chunkBytes int,
	bargeInEnabled bool,
	bargeInRMS int,
	transport string,
	recordDir string,
	vadMode string,
	asr ASRProvider, llm LLMProvider, tts TTSProvider,
	flowCfg *FlowConfig,
) {
	callID := cs.callID
	fmt.Printf("\n%s\n", strings.Repeat("═", 70))
	fmt.Printf("[ai_agent] ★ 接管通话 call=%s  %s → %s\n", callID, cs.orig, cs.to)
	fmt.Printf("  transport=%s  barge_in=%v  chunk=%d  vad_mode=%s\n", transport, bargeInEnabled, chunkBytes, vadMode)
	fmt.Printf("  ASR=%T  LLM=%T  TTS=%T  flow=%v\n", asr, llm, tts, flowCfg != nil)
	fmt.Printf("%s\n\n", strings.Repeat("═", 70))

	// 话术引擎：每通来电一个独立运行时实例（互不干扰）
	var flow *FlowRuntime
	if flowCfg != nil {
		flow = NewFlowRuntime(flowCfg)
		if flow != nil {
			fmt.Printf("[ai_agent] ★ 话术引擎启动 entry=%s\n", flow.CurrentID())
		}
	}

	// --- record audio to disk (PCM16 LE 8kHz mono, ring buffer stores this format) ---
	var recPCM16 *os.File
	var recWAVPath string
	var recAllPCM16 []byte
	if recordDir != "" {
		_ = os.MkdirAll(recordDir, 0o755)
		pcm16Path := fmt.Sprintf("%s/%s_%s_%s.pcm16", recordDir, callID, cs.orig, cs.to)
		if f, err := os.Create(pcm16Path); err == nil {
			recPCM16 = f
			fmt.Printf("[ai_agent] ★ 录音 PCM16 LE 8kHz → %s\n", pcm16Path)
			recWAVPath = fmt.Sprintf("%s/%s_%s_%s.wav", recordDir, callID, cs.orig, cs.to)
		} else {
			fmt.Fprintf(stderr, "[ai_agent] ⚠ 录音创建失败: %v\n", err)
		}
	}

	// --- transport ---
	var ws *wsTransport
	var wsRxCh chan []byte
	var wsErrCh chan error

	if transport == "ws" || transport == "auto" {
		w, err := newWsTransport(apiBase, apiToken, callID)
		if err == nil {
			ws = w
			wsRxCh = make(chan []byte, 128)
			wsErrCh = make(chan error, 1)
			go ws.runReadLoop(wsRxCh, wsErrCh)
		} else {
			if transport == "ws" {
				fmt.Fprintf(stderr, "[ai_agent] 指定 --transport ws 但连接失败: %v\n", err)
				ws = nil
			} else {
				fmt.Fprintf(stderr, "[ai_agent] WS 连接失败 (%v)，降级 HTTP polling\n", err)
			}
		}
	}

	// producer=1（外部 AI 接管）在两种传输下都必须设置：
	// WS 只负责收音频，C 侧仍需知道由外部 agent 接管，否则内置线程会消费 ring。
	if !aiSetProducer(apiBase, apiToken, callID, 1) {
		fmt.Fprintln(stderr, "[ai_agent] producer 设置失败")
		cs.markDone()
		return
	}

	// cleanup：退出时 producer=0 + 关闭 WS
	defer func() {
		fmt.Printf("[ai_agent] ★ cleanup call=%s producer=0\n", callID)
		if ws != nil {
			ws.close()
		} else {
			aiSetProducer(apiBase, apiToken, callID, 0)
		}
		cs.markDone()
	}()

	// --- channel MUST be declared before greeting goroutine spawns ---
	// 欢迎语和后续所有 TTS 播放都用这个 channel 通知主循环
	ttsPlayingCh := make(chan bool, 1)

	// --- welcome greeting (async play, does not block main loop entry) ---
	// 优先用 daemon 启动时预合成的欢迎语（零延迟）；没有则现场合成。
	welcome := cachedGreeting
	if len(welcome) == 0 {
		welcome = tts.Synthesize(welcomeText)
	}
	if len(welcome) > 0 {
		fmt.Printf("[ai_agent] → TTS 欢迎语 (%d bytes, 异步)\n", len(welcome))
		go func() {
			ttsPlayingCh <- true
			sendAudioPaced(apiBase, apiToken, callID, welcome, ws, cs, bargeInEnabled, bargeInRMS)
			ttsPlayingCh <- false
		}()
	}

	fmt.Printf("[ai_agent] 循环开始 — 等待用户说话 ...\n")

	// --- 主循环 ---
	// key design: main loop goroutine NEVER blocks!
	//   - VAD ticker select：只做快速状态检测 + 设 flag，不做任何阻塞操作
	//   - flushSentence（ASR+LLM+TTS）：标记 needFlush=true，主循环尾部在非 ticker 路径异步处理
	//   - sendAudioPaced：TTS 播放放在独立 goroutine，通过 channel 同步 ttsPlaying 状态
	//
	// 为什么？上一版 flushSentence 在 ticker select 里同步阻塞 ~5 秒（ASR 1s + TTS 4.4s），
	// 主 goroutine 停转期间 ring buffer 里塞满陈旧数据，后续 sentenceBuf 累积的都是静音/回声。
	vadTicker := time.NewTicker(100 * time.Millisecond)
	defer vadTicker.Stop()

	const (
		vadGraceMs     = 600   // SILENCE 后 600ms 才真正 flush（短停顿不碎句）
		asrBufMaxBytes = 40000 // 5000ms PCMU @ 8kHz safety limit
	)

	var (
		// --- per-sentence 缓冲 ---
		sentenceActive       bool
		sentenceBuf          []byte
		sentenceSilenceStart time.Time
		sentenceIdx          int
		// ASR 输入缓存索引：每通会话结束时汇总成一份 .tsv，方便人工对照
		// 「这段送给 ASR 的 PCM16 音频 = 这句 ASR 文字」，定位文字与录音不匹配。
		sentenceManifest []string

		// --- 异步 TTS 状态（channel 驱动，主循环永不阻塞）---
		// ttsPlayingCh declared before greeting (L656) — avoids forward reference
		ttsPlaying  bool
		needFlush   bool // ticker 检测到 grace DONE → 主循环尾部异步处理
		flushReason string
	)

	// --- flushSentence：在主循环尾部被异步调用，里面的 TTS 也跑独立 goroutine ---
	flushSentence := func(reason string) {
		if len(sentenceBuf) == 0 {
			return
		}

		// 1. per-sentence wav — PCM16 LE 8kHz mono (ring buffer format after ulaw_decode)
		sentenceIdx++
		sentenceWAV := fmt.Sprintf("%s/%s_sentence_%03d.wav", recordDir, callID, sentenceIdx)
		wav := pcm16BytesToWav(sentenceBuf, 8000)
		if err := os.WriteFile(sentenceWAV, wav, 0o644); err == nil {
			fmt.Printf("[ai_agent] ★ sentence WAV → %s (%d bytes = %d ms)\n",
				sentenceWAV, len(wav), len(sentenceBuf)/320*20)
		}

		// 2. NASR ASR — 同步但很快（<2s 对 3s 音频）
		// sentenceBuf 已经是 PCM16 LE 8kHz mono，直接喂 NASR
		fmt.Printf("[ai_agent] ★ ASR flush reason=%s buf=%d bytes (%d ms)\n",
			reason, len(sentenceBuf), len(sentenceBuf)/320*20)
		transcript := asr.Transcribe(sentenceBuf)

		// 2b. ASR 文字落盘：与 sentence WAV 同名 .txt，方便人工对照「这段音频=这句文字」
		if recordDir != "" {
			txtPath := fmt.Sprintf("%s/%s_sentence_%03d.txt", recordDir, callID, sentenceIdx)
			_ = os.WriteFile(txtPath, []byte(transcript), 0o644)
			// 索引行：seq \t 时长ms \t 字节数 \t transcript
			msDur := len(sentenceBuf) / 320 * 20
			sentenceManifest = append(sentenceManifest,
				fmt.Sprintf("%d\t%d\t%d\t%s", sentenceIdx, msDur, len(sentenceBuf), transcript))
		}

		// 3. 清空句子缓冲（立即！让后续 sentenceBuf 从干净状态开始）
		sentenceBuf = sentenceBuf[:0]
		sentenceActive = false
		sentenceSilenceStart = time.Time{}

		if transcript == "" {
			return
		}
		fmt.Printf("[ai_agent] ASR: %s\n", transcript)

		// 4a. 话术引擎：关键词路由 → 节点内容放音 → 节点动作
		if flow != nil {
			act := flow.OnTranscript(transcript)
			pcm := buildNodeAudio(flow, tts)
			action := flow.CurrentAction() // 进入的新节点自带动作（挂断/转人工）
			fmt.Printf("[ai_agent] ★ flow %s → node=%s intent=%s pcm=%d bytes\n",
				act.Type, flow.CurrentID(), act.Intent, len(pcm))
			// 打断方式由话术节点 mode 决定：no_barge_in（不打断）优先；
			// 挂断前的告别语也强制不打断，避免呼吸声让「祝您生活愉快，再见」半句中断。
			noBarge := action != nil && action.Type == "hangup"
			if flow.CurrentMode() == ModeNoBargeIn {
				noBarge = true
			}
			if noBarge {
				fmt.Printf("[ai_agent] ★ node mode=%s → 本节点不打断\n", flow.CurrentMode())
			}
			go func() {
				if len(pcm) > 0 {
					ttsPlayingCh <- true
					sendAudioPaced(apiBase, apiToken, callID, pcm, ws, cs, bargeInEnabled && !noBarge, bargeInRMS)
					ttsPlayingCh <- false
				}
				// 放音结束后再执行终止动作，保证时序（先说完再挂断/转接）
				if action != nil {
					switch action.Type {
					case "hangup":
						fmt.Printf("[ai_agent] ★ flow → hangup\n")
						aiHangup(apiBase, apiToken, callID)
					case "transfer", "seat_group":
						// 分机 / 座席组 / SIP URI 统一归一化（queue:<name> 由 C 侧挑空闲座席）
						kind, d0 := action.DestKind, action.Dest
						if d0 == "" && action.DestGroup != "" {
							kind, d0 = nsbc.TransferKindGroup, action.DestGroup
						}
						if action.Type == "seat_group" && kind == "" {
							kind = nsbc.TransferKindGroup
						}
						dest, derr := nsbc.ResolveTransferDest(kind, d0, transferDest)
						if derr != nil {
							fmt.Printf("[ai_agent] ★ flow → transfer 目标非法: %v\n", derr)
							return
						}
						fmt.Printf("[ai_agent] ★ flow → transfer dest=%s\n", dest)
						if ok, out := aiRequestTransfer(apiBase, apiToken, callID, dest); !ok {
							fmt.Printf("[ai_agent] ★ transfer 失败 dest=%s out=%s\n", dest, truncate(out, 160))
						}
					}
				}
			}()
			return
		}

		// 4b. LLM 对话（未接入话术引擎时）
		reply := llm.Chat(transcript)
		switch reply.Action {
		case "transfer":
			dest, derr := nsbc.ResolveTransferDest("", reply.Dest, transferDest)
			if derr != nil {
				fmt.Printf("[ai_agent] ★ LLM → transfer 目标非法: %v\n", derr)
				return
			}
			fmt.Printf("[ai_agent] ★ LLM → transfer dest=%s reason=%s\n", dest, reply.Reason)
			if ok, out := aiRequestTransfer(apiBase, apiToken, callID, dest); !ok {
				fmt.Printf("[ai_agent] ★ transfer 失败 dest=%s out=%s\n", dest, truncate(out, 160))
			}
			return

		case "hangup":
			fmt.Printf("[ai_agent] ★ LLM → hangup reason=%s\n", reply.Reason)
			aiHangup(apiBase, apiToken, callID)
			return

		case "say":
			fmt.Printf("[ai_agent] LLM say: %s\n", reply.Text)

			// ★ 优先流式 TTS：首包到达即开播，避免等整句合成完（实测 ~2.3s）
			if streamer, ok := tts.(StreamTTS); ok {
				go func() {
					ttsPlayingCh <- true // 通知主循环：TTS 开始
					t0 := time.Now()
					var n int
					fmt.Printf("[ai_agent] ★ TTS 流式开始: %s\n", reply.Text)
					err := streamTTSPlayback(streamer, reply.Text, apiBase, apiToken, callID,
						ws, cs, bargeInEnabled, bargeInRMS, &n)
					fmt.Printf("[ai_agent] ← TTS 流式结束 err=%v bytes=%d 首包后耗时=%dms\n",
						err, n, time.Since(t0).Milliseconds())
					ttsPlayingCh <- false // 通知主循环：TTS 结束
				}()
				return
			}

			// 回退：阻塞式合成 + 定速推送
			pcmu := tts.Synthesize(reply.Text)
			if len(pcmu) == 0 {
				return
			}

			// ★ 等上一次 TTS goroutine 彻底结束（不阻塞，只看 channel 状态）
			// 如果上一个 TTS 还在播，等它结束再播新的（tail call — 自动排队）
			go func() {
				ttsPlayingCh <- true // 通知主循环：TTS 开始
				fmt.Printf("[ai_agent] ★ TTS start (%d bytes, ~%d ms)\n",
					len(pcmu), len(pcmu)/640*40)
				sendAudioPaced(apiBase, apiToken, callID, pcmu, ws, cs, bargeInEnabled, bargeInRMS)
				fmt.Printf("[ai_agent] ← TTS 回复 (%d bytes)\n", len(pcmu))
				ttsPlayingCh <- false // 通知主循环：TTS 结束
			}()
		}
	}

	// --- cleanup defer（意外挂断时也把最后一句 flush） ---
	defer func() {
		if sentenceActive && len(sentenceBuf) > 0 {
			flushSentence("CALL_END")
		}
		if recPCM16 != nil {
			recPCM16.Close()
			if recWAVPath != "" && len(recAllPCM16) > 0 {
				wav := pcm16BytesToWav(recAllPCM16, 8000)
				if err := os.WriteFile(recWAVPath, wav, 0o644); err == nil {
					fmt.Printf("[ai_agent] ★ 全通话录音 WAV → %s (%d bytes)\n", recWAVPath, len(wav))
				}
			}
		}
		// ASR 输入索引：把整通所有 sentence 的「序号 / 时长 / 字节数 / ASR文字」汇总成 .tsv
		// 操作员打开它就能一眼对照「这段送给 ASR 的音频 = 这句 ASR 文字」，定位错位。
		if recordDir != "" && len(sentenceManifest) > 0 {
			idxPath := fmt.Sprintf("%s/%s_asr_index.tsv", recordDir, callID)
			body := "seq\tduration_ms\tpcm_bytes\tasr_text\n" +
				strings.Join(sentenceManifest, "\n") + "\n"
			if err := os.WriteFile(idxPath, []byte(body), 0o644); err == nil {
				fmt.Printf("[ai_agent] ★ ASR 输入索引 → %s (%d sentences)\n", idxPath, len(sentenceManifest))
			}
		}
	}()

	for {
		select {
		case <-cs.stopped:
			fmt.Printf("[ai_agent] ★ 通话已结束（CALL_END 事件）\n")
			return
		case <-cs.done:
			return

		// ★ ttsPlayingCh — TTS goroutine 通知主循环 TTS 开始/结束
		// 这是唯一改 ttsPlaying 的路径（避免 race）
		case playing := <-ttsPlayingCh:
			ttsPlaying = playing
			fmt.Printf("[ai_agent] ★ ttsPlaying=%v\n", ttsPlaying)
			continue

		// ★ 主事件：VAD ticker + grace period 边界检测
		case <-vadTicker.C:
			vad := aiVadState(apiBase, apiToken, callID)
			var nowVadSpeech bool
			// rms 极低的 SPEECH 是 WebRTC VAD 在静音段的误判（日志实测 rms=0 也报
			// SPEECH），用它维持 sentenceActive 会让切句点漂移、句子被切成碎片。
			const vadMinRms = 100
			if (vad.aState == "SPEECH" && vad.aRms >= vadMinRms) ||
				(vad.bState == "SPEECH" && vad.bRms >= vadMinRms) {
				nowVadSpeech = true
			}

			// --- barge-in ---
			if nowVadSpeech && ttsPlaying {
				fmt.Printf("[ai_agent] ★ barge-in! 用户说话 (aRms=%d bRms=%d) → 停 TTS\n",
					vad.aRms, vad.bRms)
				// ttsPlaying flag 会被 goroutine 里的 barge-in 检测触发提前 return，
				// 主循环这里只标记即可
			}

			// --- grace period 切句（只设 flag，不阻塞）---
			if nowVadSpeech {
				if !sentenceActive {
					sentenceActive = true
					fmt.Printf("[ai_agent] ★ SENTENCE_START — 用户开始说话\n")
				}
				if !sentenceSilenceStart.IsZero() {
					sentenceSilenceStart = time.Time{}
					fmt.Printf("[ai_agent] ★ grace CANCEL — 用户继续说\n")
				}
			} else if sentenceActive {
				if sentenceSilenceStart.IsZero() {
					sentenceSilenceStart = time.Now()
					fmt.Printf("[ai_agent] ★ grace START — 静音中 (400ms)\n")
				} else if time.Since(sentenceSilenceStart) >= vadGraceMs*time.Millisecond {
					fmt.Printf("[ai_agent] ★ grace DONE — 用户说完了\n")
					needFlush = true
					flushReason = "vad-grace"
				}
			}

		}

		// ★ 异步 flush（主循环尾部，永不阻塞 VAD ticker）
		if needFlush {
			needFlush = false
			flushSentence(flushReason) // ASR+LLM+TTS-Synthesize 同步，TTS 播放异步
		}

		// --- 拉用户语音帧 ---
		// http 模式必须一次把 C 侧 ring 拉空：主循环只在 100ms ticker 唤醒，
		// 若每轮只取 320B（20ms），实际只拿到实时速率的 1/5，ring 被覆盖丢弃。
		// ws 模式首帧阻塞等待，随后非阻塞排空。
		first := true
		drained := 0
		for {
			var rx []byte
			if ws != nil {
				if first {
					select {
					case rx = <-wsRxCh:
					case err := <-wsErrCh:
						fmt.Fprintf(stderr, "[ai_agent] WS 断开: %v\n", err)
						return
					case <-time.After(100 * time.Millisecond):
					}
				} else {
					select {
					case rx = <-wsRxCh:
					default:
					}
				}
			} else {
				rx = aiGetRx(apiBase, apiToken, callID, chunkBytes)
			}
			if len(rx) == 0 {
				break
			}
			first = false

			// --- sentenceBuf 累积 ---
			// C 侧 gate 已按 VAD 门控，并在 SPEECH 起点补发 800ms pre-roll
			// （低能量字头如「不」依赖它）。Go 侧若再用 sentenceActive 二次过滤，
			// 补发的字头会在门控打开前被丢弃 → 「不是的」被切成「是的」，语义反转。
			sentenceBuf = append(sentenceBuf, rx...)

			// --- 全通话录音落盘（★ PCM16 LE 8kHz，全程都录）---
			if recPCM16 != nil {
				recPCM16.Write(rx)
				recAllPCM16 = append(recAllPCM16, rx...)
			}

			// safety limit（两种模式都检查）
			if len(sentenceBuf) >= asrBufMaxBytes {
				needFlush = true
				flushReason = "max-len"
				break
			}

			// 单轮最多拉 400 帧（8s），防止极端情况长时间占用主循环
			drained++
			if drained >= 400 {
				break
			}
		}
	}
}

// =============================================================================
// main — daemon 模式（默认） 或 单通模式（--call-id 指定）
// =============================================================================

func main() {
	apiBase := flag.String("api-base", "https://nsbc-web.local:443", "nsbc-web 基址")
	apiToken := flag.String("api-token", "", "Admin scope ext_key")
	callID := flag.String("call-id", "", "单通模式：手动指定 call_id（不启 daemon）")
	sseURL := flag.String("sse-url", "", "SSE stream URL（默认 {api_base}/api/v1/calls/stream）")
	transferDest := flag.String("transfer-dest", "1001", "transfer 默认目标")
	bargeInEnabled := flag.Bool("vad-barge-in", true, "启用 barge-in")
	bargeInRMS := flag.Int("barge-in-rms", 1400, "barge-in VAD RMS 阈值（低于此值视为噪声/呼吸声，默认 1400）")
	bargeInHits := flag.Int("barge-in-hits", 3, "连续 VAD 命中次数才判定插话（每次轮询 200ms，默认 3=600ms）")
	chunkBytes := flag.Int("chunk-bytes", 320, "ai-get-rx 每次拉多少字节（PCM16 20ms = 320B）")
	transport := flag.String("transport", "auto", "http | ws | auto")
	insecure := flag.Bool("insecure", false, "跳过 TLS 证书验证（自签证书部署需显式开启）")
	vadMode := flag.String("vad-mode", "external", "VAD 模式：external=C侧VAD切句, passthrough=全量stream Provider自切")

	// Provider flags
	asrName := flag.String("asr", "mock", "mock | whisper | nway")
	llmName := flag.String("llm", "mock", "mock | ollama | openai_chat | deepseek | intent(nQwen :18880)")
	ttsName := flag.String("tts", "mock", "mock | elevenlabs | nway")

	apiKeyWhisper := flag.String("api-key-whisper", os.Getenv("NSBC_WHISPER_API_KEY"), "")
	llmEndpoint := flag.String("llm-endpoint", getEnv("NSBC_OLLAMA_ENDPOINT", "http://localhost:11434/api/chat"), "")
	llmModel := flag.String("llm-model", getEnv("NSBC_OLLAMA_MODEL", "llama3.1:8b"), "")
	apiKeyLLM := flag.String("api-key-llm", os.Getenv("NSBC_OLLAMA_API_KEY"), "")
	apiKeyTTS := flag.String("api-key-tts", os.Getenv("NSBC_ELEVENLABS_API_KEY"), "")
	ttsVoiceID := flag.String("tts-voice-id", getEnv("NSBC_ELEVENLABS_VOICE_ID", "21m00Tcm4TlvDq8ikWAM"), "")
	nwayASRAddr := flag.String("nway-asr-addr", "127.0.0.1:8089", "NASR TCP 服务地址")
	nwayTTSAddr := flag.String("nway-tts-addr", "127.0.0.1:8090", "NTTS TCP 服务地址")
	nasrClient := flag.String("nasr-client", "/home/lihao/nway_asr/nasr-client", "nasr-client 可执行文件路径")
	recordDir := flag.String("record-dir", "records", "录音落盘目录（每通 call 一个 .pcmu + .wav）")
	backendName := flag.String("backend", "default", "AI Backends 名称（页面配置；启动时与每通来电各解析一次）")
	flowPath := flag.String("flow", "", "话术模板 YAML 路径（留空=走 LLM 对话模式；none=显式关闭话术引擎）")

	flag.Parse()

	// ★ 单实例约束：C 侧 ai-get-rx 是单消费者，ai_agent / ai_agent_cpm /
	// admin console 同机只能有一个在跑，否则会同时抢音频导致识别丢字。
	instLock, err := singleton.Acquire("ai_media")
	if err != nil {
		fmt.Fprintf(stderr, "[fatal] %v\n", err)
		os.Exit(98)
	}
	defer instLock.Release()

	if *bargeInHits > 0 {
		bargeHitsNeeded = *bargeInHits
	}

	if *apiToken == "" {
		flag.Usage()
		fmt.Fprintln(stderr, "\n错误: --api-token 是必需的")
		os.Exit(1)
	}

	if *insecure {
		// P1-9：只有显式 --insecure 才关闭证书校验（HTTP 与 WSS 两条路径）
		insecureTLS = true
		globalTransport.TLSClientConfig = &tls.Config{InsecureSkipVerify: true}
		nsbc_sdk.SetSSLVerify(false)
		fmt.Fprintln(stderr, "[warn] --insecure 已开启：TLS 证书校验被跳过，仅限测试环境")
	}

	// --- 话术引擎：--flow 指定 YAML 时启用（编辑器导出的 YAML 可直接加载）---
	var flowCfg *FlowConfig
	switch *flowPath {
	case "":
		// 留空 → 走 LLM 对话模式（向后兼容）
	case "none":
		fmt.Printf("[flow] 话术引擎显式关闭（--flow none）\n")
	default:
		cfg, err := LoadFlowConfig(*flowPath)
		if err != nil {
			fmt.Fprintf(stderr, "[flow] ❌ 加载话术失败: %v（回退 LLM 对话模式）\n", err)
		} else {
			flowCfg = cfg
			fmt.Printf("[flow] 已加载话术 %s\n%s", *flowPath, FlowSummary(flowCfg))
		}
	}

	// --- providers ---
	// ★ 页面「AI Backends」运行期配置：启动时按 -backend 解析一次，
	//   之后每通来电按 AI_SESSION_OPENED 下发（local:ai:<name>）再解析一次，
	//   拉取失败 / 行不存在 / 已停用 都自动回落命令行启动配置。
	resolver := newAgentBackendResolver(backendDefaults{
		apiBase:  *apiBase,
		apiToken: *apiToken,

		asrName:     *asrName,
		apiKeyASR:   *apiKeyWhisper,
		nwayASRAddr: *nwayASRAddr,
		nasrClient:  *nasrClient,

		llmName:     *llmName,
		apiKeyLLM:   *apiKeyLLM,
		llmEndpoint: *llmEndpoint,
		llmModel:    *llmModel,

		ttsName:     *ttsName,
		apiKeyTTS:   *apiKeyTTS,
		ttsVoiceID:  *ttsVoiceID,
		nwayTTSAddr: *nwayTTSAddr,

		transferDest: *transferDest,
		bargeIn:      *bargeInEnabled,
		bargeInRMS:   *bargeInRMS,
		recordDir:    *recordDir,
		vadMode:      *vadMode,
	})
	profile := resolver.resolve(*backendName)
	pendings := newBackendNotes()

	// ============================================================
	// 单通模式：--call-id 已指定 → 直接跑，不启 daemon
	// ============================================================
	if *callID != "" {
		fmt.Printf("\n%s\n", strings.Repeat("=", 70))
		fmt.Printf("[ai_agent Go] 单通模式 call=%s transfer_dest=%s\n", *callID, profile.transferDest)
		fmt.Printf("  transport=%s  barge_in=%v  chunk=%d\n", *transport, profile.bargeIn, *chunkBytes)
		fmt.Printf("  ASR=%s  LLM=%s  TTS=%s\n",
			providerName(profile.asr), providerName(profile.llm), providerName(profile.tts))
		fmt.Printf("%s\n\n", strings.Repeat("=", 70))

		cs := newCallSession(*callID, "?", "?")
		handleCall(cs, *apiBase, *apiToken, profile.transferDest, *chunkBytes,
			profile.bargeIn, profile.bargeInRMS, *transport, profile.recordDir, profile.vadMode,
			profile.asr, profile.llm, profile.tts, flowCfg)
		return
	}

	// ============================================================
	// daemon 模式：SSE 订阅 → 每通一个 goroutine
	// ============================================================
	fmt.Printf("\n%s\n", strings.Repeat("=", 70))
	fmt.Printf("[ai_agent Go] ★ DAEMON 模式 — 常驻监听\n")
	fmt.Printf("  api_base=%s\n", *apiBase)
	fmt.Printf("  transport=%s  barge_in=%v  chunk=%d\n", *transport, profile.bargeIn, *chunkBytes)
	fmt.Printf("  ASR=%s  LLM=%s  TTS=%s\n",
		providerName(profile.asr), providerName(profile.llm), providerName(profile.tts))
	fmt.Printf("  等待新来电 ... (Ctrl+C 退出)\n")
	fmt.Printf("%s\n\n", strings.Repeat("=", 70))

	// 预合成欢迎语（静态文本）一次，后续每通来电零延迟直发。
	// 注意：用启动 profile 的 TTS；按通话切 TTS 时欢迎语仍是这条（PCM16 与模型无关）。
	cachedGreeting = profile.tts.Synthesize(welcomeText)
	fmt.Printf("[daemon] 欢迎语预合成 %d bytes\n", len(cachedGreeting))

	// 组装 SSE URL：/ext/v1/events/stream（ext API Key 鉴权；
	// /api/v1/calls/stream 走 JWT RBAC，外部 agent 不适用）
	sseUrl := *sseURL
	if sseUrl == "" {
		sseUrl = strings.TrimRight(*apiBase, "/") + "/ext/v1/events/stream"
	}
	fmt.Printf("[daemon] SSE → %s\n", sseUrl)

	headers := map[string]string{
		"Authorization": "Bearer " + *apiToken,
	}

	tracker := newCallTracker()
	aiTracker := newAISessionTracker() // ★ P2: 双重事件门控

	// ★ 顺序无关门控：
	//   呼入  → AI_SESSION_OPENED（INVITE resolve 阶段）先于 CALL_ANSWERED；
	//   外呼（originate &ai）→ AI 会话在 B 腿接通后才 attach，CALL_ANSWERED 先到。
	// answered 记录已应答的呼叫（orig→to），任一事件后到都调 startAICall；
	// tracker.add 本身幂等（已在处理中返回 false），不会重复接管。
	type answeredCall struct{ orig, to string }
	answered := make(map[string]answeredCall)
	var answeredMu sync.Mutex

	startAICall := func(callID, o, t string) {
		cs := newCallSession(callID, o, t)
		if !tracker.add(cs) {
			fmt.Printf("[sse] ⚠ 该通话已在处理中，跳过\n")
			return
		}
		backendForCall := pendings.take(callID)
		go func() {
			defer tracker.remove(callID)
			/* 每通按 backend 名解析（15s 缓存）：页面改完下一通即生效；
			 * 放在 goroutine 里，HTTP 再慢也不堵 SSE 事件循环。 */
			p := resolver.resolve(backendForCall)
			handleCall(cs, *apiBase, *apiToken, p.transferDest, *chunkBytes,
				p.bargeIn, p.bargeInRMS, *transport, p.recordDir, p.vadMode,
				p.asr, p.llm, p.tts, flowCfg)
		}()
	}

	// 启动 SSE 客户端（自动重连）
	sseClient := nsbc_sdk.NewSseClient(sseUrl, 30, headers)
	if err := sseClient.Connect(); err != nil {
		fmt.Fprintf(stderr, "[daemon] ❌ SSE 连接失败: %v\n", err)
		fmt.Fprintln(stderr, "请检查：")
		fmt.Fprintln(stderr, "  1) nsbc-web 是否在运行")
		fmt.Fprintln(stderr, "  2) API token 是否有效")
		fmt.Fprintln(stderr, "  3) API Key 是否有 readwrite scope")
		os.Exit(2)
	}
	defer sseClient.Close()
	fmt.Printf("[daemon] ✅ SSE 已连接\n")

	sigCh := make(chan os.Signal, 1)
	signal.Notify(sigCh, syscall.SIGINT, syscall.SIGTERM)

	rawCh := make(chan nsbc_sdk.SseEvent, 64)
	go sseClient.IterEvents(rawCh)

	fmt.Printf("[daemon] 等待事件 ...\n\n")

	for {
		select {
		case <-sigCh:
			fmt.Printf("\n[daemon] ★ 收到退出信号，关闭所有活跃通话 (%d)\n", tracker.activeCount())
			// 给所有活跃 session 发退出信号
			tracker.mu.Lock()
			for _, cs := range tracker.calls {
				cs.markStopped()
			}
			tracker.mu.Unlock()
			// 等一下 goroutine 清理
			time.Sleep(500 * time.Millisecond)
			fmt.Println("[daemon] 已退出")
			return

		case ev, ok := <-rawCh:
			if !ok {
				fmt.Fprintln(stderr, "[daemon] SSE channel 关闭")
				return
			}

			frame := nsbc_sdk.SseEventToFrame(ev)
			if frame == nil {
				continue
			}

			callID := strField(frame.Fields, "call_id")
			if callID == "" {
				continue
			}

			orig := strField(frame.Fields, "orig")
			if orig == "" || orig == "?" {
				/* C 内核 session 事件用 from 字段（answer/create/end/hangup），
				 * CDR 用 from；strField 缺失返回 "?" 而非 ""，故这里要显式判 "?" */
				orig = strField(frame.Fields, "from")
			}
			to := strField(frame.Fields, "to")

			switch frame.Domain {
			case "AI_SESSION_OPENED":
				/* ★ P2: C 侧拨号规则命中 ai app → 创建 ai_session → 推此事件。
				 * 早于 CALL_ANSWERED（INVITE resolve 阶段）。call_id 从 obs_event 字段解析。 */
				cid := strField(frame.Fields, "call_id")
				if cid != "" && cid != "?" && cid != "unknown" {
					aiTracker.markOpened(cid)
					backendForCall := ""
					if bk := strField(frame.Fields, "backend"); bk != "" && bk != "?" {
						pendings.set(cid, bk)
						backendForCall = " backend=" + bk
					}
					fmt.Printf("[sse] 🤖 AI_SESSION_OPENED call_id=%s (dialplan/&ai app)%s\n",
						cid, backendForCall)
					/* 外呼顺序：CALL_ANSWERED 已先到（originate 接通后才 attach）→ 现在接管 */
					answeredMu.Lock()
					ac, answeredAlready := answered[cid]
					answeredMu.Unlock()
					if answeredAlready && aiTracker.isAICall(cid) {
						fmt.Printf("[sse] 🤖 AI_SESSION_OPENED call=%s 已接通 → 接管 AI 对话（外呼顺序）\n", cid)
						startAICall(cid, ac.orig, ac.to)
					}
				}

			case "AI_SESSION_CLOSED":
				cid := strField(frame.Fields, "call_id")
				if cid != "" && cid != "?" && cid != "unknown" {
					aiTracker.markClosed(cid)
					pendings.drop(cid)
					fmt.Printf("[sse] 🤖 AI_SESSION_CLOSED call_id=%s\n", cid)
				}

			case "CALL_ANSWERED":
				if orig == "" {
					fmt.Printf("[sse] ⚠ CALL_ANSWERED 缺少主叫字段，raw=%s\n", frame.Raw)
				}
				fmt.Printf("[sse] ✅ CALL_ANSWERED call=%s %s→%s\n", callID, orig, to)

				/* ★ 记下已应答呼叫：外呼场景 AI_SESSION_OPENED 后到，靠这张表补接管 */
				answeredMu.Lock()
				answered[callID] = answeredCall{orig: orig, to: to}
				answeredMu.Unlock()

				/* ★ P2: 双重事件门控 — 只有收到 AI_SESSION_OPENED 的 call 才接管
				 * 普通通话（拨号规则没命中 ai）→ Go agent 不 goroutine 不浪费 */
				if !aiTracker.isAICall(callID) {
					fmt.Printf("[sse] ⏭ CALL_ANSWERED call=%s 无 AI_SESSION_OPENED 记录 → 普通通话，跳过\n", callID)
					continue
				}
				fmt.Printf("[sse] 🤖 CALL_ANSWERED call=%s 有 AI_SESSION_OPENED → 接管 AI 对话\n", callID)
				startAICall(callID, orig, to)

			case "CALL_END", "END":
				disp := strField(frame.Fields, "disposition")
				if disp == "?" {
					disp = strField(frame.Fields, "disp")
				}
				fmt.Printf("[sse] ❌ CALL_END call=%s %s→%s disp=%s\n",
					callID, orig, to, disp)
				pendings.drop(callID)
				answeredMu.Lock()
				delete(answered, callID)
				answeredMu.Unlock()
				tracker.stopCall(callID)

			case "CALL_INCOMING":
				fmt.Printf("[sse] 📞 CALL_INCOMING call=%s %s→%s\n", callID, orig, to)

			case "CDR":
				fmt.Printf("[sse] 📋 CDR call=%s %s→%s disp=%s dur=%sbill=%s\n",
					callID, orig, to, strField(frame.Fields, "disposition"),
					strField(frame.Fields, "duration_s"), strField(frame.Fields, "billsec"))

			default:
				fmt.Printf("[sse] %s call=%s %v\n", frame.Domain, callID, frame.Fields)
			}
		}
	}
}

// =============================================================================
// Utils
// =============================================================================

func getEnv(key, def string) string {
	if v := os.Getenv(key); v != "" {
		return v
	}
	return def
}

func strField(m map[string]interface{}, key string) string {
	if v, ok := m[key].(string); ok {
		return v
	}
	if v, ok := m[key].(float64); ok {
		return fmt.Sprintf("%v", v)
	}
	return "?"
}

// =============================================================================
// WebSocket 读循环 + 心跳
// =============================================================================

const (
	wsPingInterval  = 30 * time.Second
	wsPongTimeout   = 10 * time.Second
	wsZombieTimeout = 120 * time.Second
)

func (t *wsTransport) runReadLoop(rxCh chan []byte, errCh chan error) {
	ticker := time.NewTicker(50 * time.Millisecond)
	defer ticker.Stop()

	for range ticker.C {
		now := time.Now()

		// A: 读帧
		frame, err := t.wsRead()
		if err == nil {
			t.lastClientActivity = now
			if t.pendingPing {
				t.pendingPing = false
			}

			switch frame.opcode {
			case wsOpBinary:
				select {
				case rxCh <- frame.payload:
				default:
					<-rxCh
					rxCh <- frame.payload
				}
			case wsOpPing:
				_ = t.wsWrite(wsOpPong, frame.payload)
			case wsOpClose:
				_ = t.wsWrite(wsOpClose, nil)
				errCh <- fmt.Errorf("peer close")
				return
			case wsOpPong:
				// OK
			}
		} else {
			if netErr, ok := err.(net.Error); ok && netErr.Timeout() {
				// 50ms deadline 正常过期
			} else if err.Error() != "EOF" {
				errCh <- err
				return
			} else {
				errCh <- err
				return
			}
		}

		// B: 心跳三重检查
		if now.Sub(t.lastClientActivity) > wsZombieTimeout {
			errCh <- fmt.Errorf("zombie: %s no client data", wsZombieTimeout)
			return
		}
		if t.pendingPing && now.Sub(t.lastPingSent) > wsPongTimeout {
			errCh <- fmt.Errorf("pong timeout: %s", wsPongTimeout)
			return
		}
		if !t.pendingPing && now.Sub(t.lastPingSent) > wsPingInterval {
			if err := t.wsWrite(wsOpPing, []byte("ping")); err != nil {
				errCh <- err
				return
			}
			t.lastPingSent = now
			t.pendingPing = true
		}
	}
}
