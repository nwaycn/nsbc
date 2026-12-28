/* main.go — MiniCPM-o 4.5 一体化语音 Agent（daemon 模式）
 *
 * ★ 与 ai_agent 目录隔离：本版本跳过 NWAY ASR + MockLLM + NWAYTTS 三步合成，
 *   直接用 MiniCPM-o 4.5 做音频输入 → 文字理解 + 音频输出 一体化
 *
 * 架构（两条链路，用 --bridge-endpoint 二选一）：
 *   sentenceBuf (PCM16 LE 8kHz)
 *     → upsample 16k float32
 *     → Ollama /api/chat  ｜  MiniCPM/rust 桥 POST /v1/turn
 *     → MiniCPM-o: Whisper-medium ASR → Qwen3-8B LLM → CosyVoice2 TTS
 *     → 16k float32 → downsample 8k PCM16 → audioPlayer（边到边播）
 *     → 模型不给音频时，NWAY TTS 兜底（--tts-addr）
 *
 * 依赖：
 *   默认：Ollama 同机运行 + 模型（在线 pull 或本地 GGUF 封装，见 docs/debian12-deploy.md）
 *   桥模式：llama.cpp-omni + MiniCPM/Models（见 MiniCPM/Docs/rust-wrapper.md）
 *   RTX 2060 6GB 需分层 offload，单轮约 2-3s；纯 CPU 3-5s
 *
 * 用法：
 *   go run . --api-base https://127.0.0.1:8080 --api-token <ext_key> \
 *       --ollama-endpoint http://127.0.0.1:11434 --ollama-model openbmb/minicpm-o4.5
 *   go run . --api-base https://127.0.0.1:8080 --api-token <ext_key> \
 *       --bridge-endpoint http://127.0.0.1:11435
 */
package main

import (
	"bufio"
	"bytes"
	"context"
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
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"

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

// greetingPCM — 预生成的开场白音频（8kHz mono PCM16 LE，来自 greeting.pcm）。
// MiniCPM-o 对静音/机械合成音的回复不稳定（"嗯"/"你说什么"/"好的"），
// 因此在模型侧预生成一次固定问候语，之后每通直接播，音色与模型一致；
// 想换音色/文案时，替换 greeting.pcm 即可（8kHz mono s16le）。
var greetingPCM []byte

// greetingWav — greeting.wav 的绝对路径；存在时优先让 C 侧 uuid_playback 播放。
var greetingWav string

// ★ 全局共享 http.Transport —— 复用 TCP 连接，避免 TIME_WAIT 爆炸
var (
	globalTransport = &http.Transport{
		TLSClientConfig:     &tls.Config{InsecureSkipVerify: true},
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

// parseVADThreshold — 页面 vad_threshold 解析。
//
// 页面是下拉（low/default/high），这里映射成 C 侧 VAD 的能量阈值
// （PCMA 8k 幅度范围 ±2048，正常说话 RMS 约 600+）：
//
//	low     → 350  更灵敏：小声也触发，适合安静环境
//	default → 480  与 C 侧编译期默认值一致
//	high    → 700  更严格：需要较响才触发，适合嘈杂环境防呼吸/空调误触发
//
// 也接受 100..30000 的直接数字（与 uuid_vad_start 校验范围一致）。
// 返回 ok=false 表示保持 C 侧默认，不下发。
func parseVADThreshold(s string) (int, bool) {
	s = strings.TrimSpace(s)
	switch strings.ToLower(s) {
	case "":
		return 0, false
	case "low":
		return 350, true
	case "default":
		return 480, true
	case "high":
		return 700, true
	}
	n, err := strconv.Atoi(s)
	if err != nil || n < 100 || n > 30000 {
		return 0, false
	}
	return n, true
}

// aiSetVadThreshold — 下发页面配置的 VAD 阈值。
// 必须在 ai-set-producer 1 之后调用：producer=1 会先以默认阈值拉起 VAD，
// 这里再带上页面阈值重启一次（vad_start_for_call 对同一通话是幂等的）。
func aiSetVadThreshold(apiBase, apiToken, callID string, threshold int) bool {
	rc, out := cmd(apiBase, apiToken, fmt.Sprintf("uuid_vad_start %s %d", callID, threshold), 10*time.Second)
	fmt.Printf("[ai] set_vad_threshold call=%s threshold=%d → %s\n", callID, threshold, truncate(out, 120))
	return checkOK(rc, out)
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
// waitTxReady — 轮询 ai-tx-ready，等待 A 腿 latch 到对端真实 RTP 地址。
// NAT/公网话机场景：接通初期 latched=0，此时 SDP 声明的媒体地址可能不可达
// 或 NAT 映射尚未建立，推开场白会直接丢掉（表现为"用户不说话就没声音"）。
func waitTxReady(apiBase, apiToken, callID string, cs *callSession, timeout time.Duration) bool {
	deadline := time.Now().Add(timeout)
	for time.Now().Before(deadline) {
		if cs != nil {
			select {
			case <-cs.done:
				return false
			case <-cs.stopped:
				return false
			default:
			}
		}
		rc, out := cmd(apiBase, apiToken, "ai-tx-ready "+callID, 5*time.Second)
		if checkOK(rc, out) && strings.Contains(out, "latched=1") {
			fmt.Printf("[ai_agent] ✅ A 腿已 latch 对端地址，开始推开场白\n")
			return true
		}
		time.Sleep(120 * time.Millisecond)
	}
	fmt.Printf("[ai_agent] ⚠ 等待 A 腿 latch 超时（%v），仍推开场白\n", timeout)
	return false
}

// sendAudioPaced — 整段 PCM16 按 40ms 帧推送（节奏与 player.play 一致）
func sendAudioPaced(apiBase, apiToken, callID string, pcm16 []byte,
	ws *wsTransport, cs *callSession, bargeIn bool, bargeRMS int) bool {
	const frameBytes = 640 // 40ms PCM16_LE @8kHz (320 samples × 2 bytes)
	const frameMs = 40
	start := time.Now()
	sent := 0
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
		if bargeIn && sent > 0 && sent%5 == 0 {
			if vad := aiVadState(apiBase, apiToken, callID); vad.aState == "SPEECH" && vad.aRms >= bargeRMS {
				fmt.Printf("[ai_agent] ★ barge-in! 用户说话 → 停 TTS (rms=%d)\n", vad.aRms)
				return false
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
		due := start.Add(time.Duration(sent*frameMs) * time.Millisecond)
		if d := time.Until(due); d > 0 {
			time.Sleep(d)
		}
	}
	return true
}

func aiRequestTransfer(apiBase, apiToken, callID, dest string) bool {
	rc, out := cmd(apiBase, apiToken, fmt.Sprintf("ai-request-transfer %s %s", callID, dest), 10*time.Second)
	fmt.Printf("[ai] ★ request_transfer call=%s dest=%s → %s\n", callID, dest, truncate(out, 120))
	return checkOK(rc, out)
}

func aiHangup(apiBase, apiToken, callID string) bool {
	// C 侧命令名是下划线风格：uuid_kill（用横杠会返回 unknown command）
	rc, out := cmd(apiBase, apiToken, fmt.Sprintf("uuid_kill %s", callID), 10*time.Second)
	fmt.Printf("[ai] ★ hangup call=%s → %s\n", callID, truncate(out, 120))
	return checkOK(rc, out)
}

// bridgeSay — 调桥 /v1/say 让 CPM 生成语音（纯文本驱动，引擎无独立 TTS 接口，
// 桥内部用「静音 + prefill.text」实现）。返回 8kHz PCM16 LE 与模型实际说出的文本。
func bridgeSay(endpoint, text string) ([]byte, string, error) {
	url := strings.TrimRight(endpoint, "/") + "/v1/say"
	body, _ := json.Marshal(map[string]string{"text": text})
	ctx, cancel := context.WithTimeout(context.Background(), 180*time.Second)
	defer cancel()
	req, err := http.NewRequestWithContext(ctx, "POST", url, bytes.NewReader(body))
	if err != nil {
		return nil, "", err
	}
	req.Header.Set("Content-Type", "application/json")
	resp, err := globalHTTPClient.Do(req)
	if err != nil {
		return nil, "", err
	}
	defer resp.Body.Close()
	var j struct {
		Text     string `json:"text"`
		PCM16B64 string `json:"pcm16_b64"`
		Error    string `json:"error"`
	}
	if err := json.NewDecoder(resp.Body).Decode(&j); err != nil {
		return nil, "", err
	}
	if j.Error != "" {
		return nil, j.Text, fmt.Errorf("say: %s", j.Error)
	}
	if j.PCM16B64 == "" {
		return nil, j.Text, fmt.Errorf("say: 无音频")
	}
	pcm, err := base64.StdEncoding.DecodeString(j.PCM16B64)
	if err != nil {
		return nil, j.Text, err
	}
	return pcm, j.Text, nil
}

// aiPlayback — 让 C 侧自己播 wav 文件。
// 开场白用它在接通瞬间播报：绕开 agent→C 的 tx 时序（producer=1 刚生效时
// tx 通道可能还没就绪，直接推 PCM 会静默丢弃）。
func aiPlayback(apiBase, apiToken, callID, wavPath string) bool {
	rc, out := cmd(apiBase, apiToken, fmt.Sprintf("uuid_playback %s %s", callID, wavPath), 10*time.Second)
	fmt.Printf("[ai] ★ playback call=%s file=%s → %s\n", callID, wavPath, truncate(out, 120))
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
	wsOpBinary wsOpcode = 0x2
	wsOpClose  wsOpcode = 0x8
	wsOpPing   wsOpcode = 0x9
	wsOpPong   wsOpcode = 0xA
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
		conn, err = tls.Dial("tcp", hostPort, &tls.Config{InsecureSkipVerify: true})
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
	t.conn.SetReadDeadline(time.Now().Add(50 * time.Millisecond))

	var hdr [2]byte
	if _, err := io.ReadFull(t.rw.Reader, hdr[:]); err != nil {
		return wsFrame{}, err
	}

	var opcode wsOpcode = wsOpcode(hdr[0] & 0x0F)
	masked := (hdr[1] & 0x80) != 0
	length := int(hdr[1] & 0x7F)

	if length == 126 {
		var lb [2]byte
		if _, err := io.ReadFull(t.rw.Reader, lb[:]); err != nil {
			return wsFrame{}, err
		}
		length = int(lb[0])<<8 | int(lb[1])
	} else if length == 127 {
		var lb [8]byte
		if _, err := io.ReadFull(t.rw.Reader, lb[:]); err != nil {
			return wsFrame{}, err
		}
		length = int(lb[4])<<24 | int(lb[5])<<16 | int(lb[6])<<8 | int(lb[7])
	}
	if length > 256*1024 {
		return wsFrame{}, fmt.Errorf("frame too large: %d", length)
	}

	var mask [4]byte
	if masked {
		if _, err := io.ReadFull(t.rw.Reader, mask[:]); err != nil {
			return wsFrame{}, err
		}
	}

	payload := make([]byte, length)
	if length > 0 {
		if _, err := io.ReadFull(t.rw.Reader, payload); err != nil {
			return wsFrame{}, err
		}
		if masked {
			for i := range payload {
				payload[i] ^= mask[i%4]
			}
		}
	}

	return wsFrame{opcode: opcode, payload: payload}, nil
}

func (t *wsTransport) wsWrite(opcode wsOpcode, payload []byte) error {
	t.mu.Lock()
	defer t.mu.Unlock()

	var buf []byte
	buf = append(buf, byte(0x80|byte(opcode)))

	n := len(payload)
	switch {
	case n < 126:
		buf = append(buf, byte(n))
	case n < 65536:
		buf = append(buf, 126, byte(n>>8), byte(n))
	default:
		buf = append(buf, 127, 0, 0, 0, 0, byte(n>>24), byte(n>>16), byte(n>>8), byte(n))
	}

	if _, err := t.conn.Write(buf); err != nil {
		return err
	}
	if n > 0 {
		if _, err := t.conn.Write(payload); err != nil {
			return err
		}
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

// =============================================================================
// MiniCPM-o Provider 工厂
// =============================================================================

// transferKeywords / hangupKeywords — 两种 provider 共用的关键词表
//
// 注意：MiniCPM-o 不会严格照 prompt 原样输出，同一个“帮我转人工”它可能回
// “好的，正在为您转接人工客服”“好的，请您稍等”“抱歉，目前我无法执行转接操作”。
// 因此判定必须覆盖“转”语义的各种说法，而不是只认“转人工”。
var (
	transferKeywords = []string{"转人工", "人工", "客服", "人工服务", "找人工", "转客服",
		"agent", "human", "operator", "representative", "帮我转",
		"转接", "为您转", "帮您转", "转给", "真人", "找同事", "转过去",
		"接通", "为您联系", "帮您联系"}
	hangupKeywords = []string{"挂断", "再见", "拜拜", "hangup", "bye"}
)

func buildCPM(endpoint, model, transferDest string) *CPMOllamaProvider {
	return NewCPMOllamaProvider(
		endpoint, model,
		"你是 NSBC 智能客服助手，名字叫小冰。"+
			"请用中文简洁回答用户问题，保持对话自然。"+
			"如果用户说'转人工'或'帮我转接'，请回复'好的，正在为您转接人工客服'。"+
			"如果用户说'再见'或'挂断'，请礼貌告别。",
		transferDest,
		transferKeywords,
		hangupKeywords,
	)
}

// =============================================================================
// 运行期配置（一次 daemon 运行内不变，避免 handleCall 尾巴拖十几个参数）
// =============================================================================

type agentConfig struct {
	APIBase      string
	APIToken     string
	TransferDest string
	ChunkBytes   int
	BargeIn      bool
	BargeInRMS   int
	Transport    string
	RecordDir    string
	VADMode      string
	// VADThreshold — 页面 ai_backends.vad_threshold 原样带入：
	// 数字（100..30000）= 下发给 C 侧 VAD；"default"/空 = 用 C 侧编译期默认值
	VADThreshold string
	// GreetingText — 开场白触发语；启动时交给 CPM /v1/say 生成问候语音
	GreetingText string

	HistoryTurns      int // 历史总轮数上限（0 → 默认 6）
	HistoryAudioTurns int // 保留原始音频的 user 轮数
	HistoryAudioSec   int // 单轮历史音频最长秒数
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
// handleCall — 每通电话的 AI 处理 goroutine（daemon 模式入口）
// =============================================================================

func handleCall(
	cs *callSession,
	cfg *agentConfig,
	cpm voiceLLM,
	tts *nwayTTS,
) {
	callID := cs.callID
	fmt.Printf("\n%s\n", strings.Repeat("═", 70))
	fmt.Printf("[ai_agent_cpm] ★ 接管通话 call=%s  %s → %s\n", callID, cs.orig, cs.to)
	fmt.Printf("  transport=%s  barge_in=%v  chunk=%d  vad_mode=%s\n",
		cfg.Transport, cfg.BargeIn, cfg.ChunkBytes, cfg.VADMode)
	fmt.Printf("  %s\n", cpm.Describe())
	if tts != nil {
		fmt.Printf("  TTS 兜底=%s（模型不给音频时启用）\n", tts.Addr)
	} else {
		fmt.Printf("  TTS 兜底=未启用\n")
	}
	fmt.Printf("%s\n\n", strings.Repeat("═", 70))

	// --- 录音落盘（★ PCM16 LE 8kHz mono，C 侧 ai_rec_feed ulaw_decode 后 ring buffer 存 PCM16）---
	var recPCM16 *os.File
	var recWAVPath string
	var recAllPCM16 []byte
	if cfg.RecordDir != "" {
		_ = os.MkdirAll(cfg.RecordDir, 0o755)
		pcm16Path := fmt.Sprintf("%s/%s_%s_%s.pcm16", cfg.RecordDir, callID, cs.orig, cs.to)
		if f, err := os.Create(pcm16Path); err == nil {
			recPCM16 = f
			fmt.Printf("[ai_agent] ★ 录音 PCM16 LE 8kHz → %s\n", pcm16Path)
			recWAVPath = fmt.Sprintf("%s/%s_%s_%s.wav", cfg.RecordDir, callID, cs.orig, cs.to)
		} else {
			fmt.Fprintf(stderr, "[ai_agent] ⚠ 录音创建失败: %v\n", err)
		}
	}

	// --- transport ---
	var httpMode bool
	var ws *wsTransport
	var wsRxCh chan []byte
	var wsErrCh chan error

	if cfg.Transport == "ws" || cfg.Transport == "auto" {
		w, err := newWsTransport(cfg.APIBase, cfg.APIToken, callID)
		if err == nil {
			ws = w
			httpMode = false
			wsRxCh = make(chan []byte, 128)
			wsErrCh = make(chan error, 1)
			go ws.runReadLoop(wsRxCh, wsErrCh)
		} else {
			if cfg.Transport == "ws" {
				fmt.Fprintf(stderr, "[ai_agent] 指定 --transport ws 但连接失败: %v\n", err)
				ws = nil
				httpMode = true
			} else {
				fmt.Fprintf(stderr, "[ai_agent] WS 连接失败 (%v)，降级 HTTP polling\n", err)
				httpMode = true
			}
		}
	} else {
		httpMode = true
	}

	if httpMode {
		if !aiSetProducer(cfg.APIBase, cfg.APIToken, callID, 1) {
			fmt.Fprintln(stderr, "[ai_agent] producer 设置失败")
			cs.markDone()
			return
		}
		// ★ 页面 vad_threshold 下发：producer=1 已用默认阈值拉起 VAD，
		//   这里带页面阈值重启一次，让「AI Backends」页面的配置真正生效。
		if n, ok := parseVADThreshold(cfg.VADThreshold); ok {
			aiSetVadThreshold(cfg.APIBase, cfg.APIToken, callID, n)
		} else if cfg.VADThreshold != "" {
			fmt.Printf("[ai_agent] ⚠ 页面 vad_threshold=%q 无法识别（支持 low/default/high 或 100..30000），沿用默认\n",
				cfg.VADThreshold)
		}
	}

	// cleanup：退出时 producer=0 + 关闭 WS + 清理引擎 session
	defer func() {
		fmt.Printf("[ai_agent] ★ cleanup call=%s producer=0\n", callID)
		// ★ 挂机清理：通知引擎销毁该 call_id 的 session（KV cache / 多轮上下文），
		//   避免下一通同号来电复用上一通的脏上下文
		cpm.CloseSession(callID)
		if ws != nil {
			ws.close()
		} else {
			aiSetProducer(cfg.APIBase, cfg.APIToken, callID, 0)
		}
		cs.markDone()
	}()

	// --- ★ 播放器 ---
	// 欢迎语、模型原生 TTS、兜底 TTS 共用：绝对时钟控节奏 + barge-in + 流式分块入队。
	// ttsPlaying 用原子标志而不是 channel，主循环阻塞在推理时也不会把播放卡死。
	var ttsPlaying atomic.Bool
	audioCh := make(chan []byte, 128)
	player := newAudioPlayer(cfg, callID, ws, cs, &ttsPlaying)
	go player.run(audioCh)
	defer func() {
		player.stop()
		close(audioCh)
	}()

	// --- 开场白：预生成音频直接播；没有文件时退回静音触发（异步，不阻塞拉帧）---
	// 真正的播放/推理在 hist 初始化之后启动（需要 ctx/hist），这里只声明完成信号。
	greetDone := make(chan struct{})

	fmt.Printf("[ai_agent] 循环开始 — 等待用户说话 ...\n")

	// --- 主循环 ---
	// ★ 设计：
	//   - VAD ticker select：只做快速状态检测 + 设 flag，不做任何阻塞操作
	//   - flushSentence（ASR+LLM+TTS）：在非 ticker 路径串行执行，推理期间主循环暂停拉帧
	//   - 音频播放放在独立播放器 goroutine，通过原子标志 ttsPlaying 与主循环同步
	//   - 流式推理的音频块边到边播，flush 结束前用户已经能听到开头
	//
	// 为什么 flush 前要先清空 sentenceBuf：推理期间主 goroutine 停转，ring buffer 里
	// 会继续堆积音频；先清空可保证下一句从干净缓冲区开始，不会和正在推理的那句混在一起。
	vadTicker := time.NewTicker(100 * time.Millisecond)
	defer vadTicker.Stop()

	const (
		vadGraceMs     = 700   // SILENCE 后 700ms 才真正 flush（原 400ms：呼吸间隙即被切句）
		asrBufMinBytes = 6400  // 400ms PCM16 @ 8kHz 最短有效语音 —— 低于此判为呼吸/噪声，丢弃不送模型
		asrBufMaxBytes = 80000 // 5000ms PCM16 @ 8kHz safety limit（16000 B/s）
	)

	var (
		// --- per-sentence 缓冲 ---
		sentenceActive       bool
		sentenceBuf          []byte
		sentenceSilenceStart time.Time
		sentenceIdx          int

		// --- 异步状态 ---
		needFlush   bool // ticker 检测到 grace DONE → 主循环尾部处理
		flushReason string

		// transferred — 已发起转接后置位：停止后续切句/推理，
		// 否则同一条"帮您转接人工"会被重复请求 N 次（实测 4 次，
		// 每次都走一遍 b2b attach_b，失败时还会反复对用户重播）。
		transferred bool
	)

	// 每通电话独立的多轮上下文（user 轮存原始音频，assistant 轮存文本）
	hist := newDialogHistory(cfg.HistoryTurns, cfg.HistoryAudioTurns, cfg.HistoryAudioSec)

	// --- 开场白 ---
	go func() {
		defer close(greetDone)

		// 优先：agent 侧整段推 PCM。
		// 与 AI 回复走同一条 tx 通道，不会像 uuid_playback 那样另起一路 RTP
		// 注入、和 AI 的 tx 抢媒体导致混音成"乱音"。
		if len(greetingPCM) > 0 {
			// NAT 场景：等 A 腿 latch 到对端真实地址后再推，否则开场白会发往
			// SDP 声明但不可达的地址（"不说话就没声音"的根因）。
			waitTxReady(cfg.APIBase, cfg.APIToken, callID, cs, 3*time.Second)
			fmt.Printf("[ai_agent_cpm] → 开场白（player 通道 %d bytes / %.2fs）\n",
				len(greetingPCM), float64(len(greetingPCM))/16000.0)
			// 走与 ChatAudioStream 回复完全相同的播放路径（player.enqueue），
			// 保证音质/采样率一致。之前走 ai-send-tx 推送会变声。
			// 按 640B(40ms) 分块入队，与 player.play 的帧推进节奏一致。
			ttsPlaying.Store(true)
			const gFrame = 640
			for off := 0; off < len(greetingPCM); off += gFrame {
				end := off + gFrame
				if end > len(greetingPCM) {
					end = len(greetingPCM)
				}
				player.enqueue(audioCh, greetingPCM[off:end])
			}
			time.Sleep(time.Duration(len(greetingPCM)/16) * time.Millisecond) // 16 bytes/ms @8k PCM16
			ttsPlaying.Store(false)
			fmt.Printf("[ai_agent_cpm] 开场白播放完成\n")
			return
		}

		// 兜底：C 侧 uuid_playback
		if greetingWav != "" && aiPlayback(cfg.APIBase, cfg.APIToken, callID, greetingWav) {
			return
		}

		// 兜底：静音触发模型（回复内容不稳定，仅当 greeting.pcm 缺失时使用）
		gctx, gcancel := context.WithTimeout(context.Background(), 90*time.Second)
		defer gcancel()
		silence := make([]byte, 16000) // 1s PCM16 LE 8kHz
		greetAudio := 0
		fmt.Printf("[ai_agent_cpm] → 开场白（无 greeting.pcm，静音触发模型）\n")
		gReply, gErr := cpm.ChatAudioStream(gctx, callID, silence, nil,
			func(pcm []byte) {
				greetAudio += len(pcm)
				player.enqueue(audioCh, pcm)
			}, nil)
		if gErr != nil {
			fmt.Printf("[ai_agent_cpm] 开场白失败: %v\n", gErr)
			return
		}
		if gReply.Text != "" {
			hist.AppendAssistant(gReply.Text)
		}
		fmt.Printf("[ai_agent_cpm] 开场白 text=%q audio=%d bytes\n", gReply.Text, greetAudio)
	}()

	// --- flushSentence：MiniCPM-o 一体化 ChatAudio（流式 + 多轮） ---
	flushSentence := func(reason string) {
		if len(sentenceBuf) == 0 {
			return
		}

		// ★ 最短语音门控：呼吸/环境噪声也能让 C 侧 VAD 短暂判 SPEECH，
		// 但持续时间远小于一句正常话。低于 400ms 的片段直接丢弃，不送模型
		// （原实现 660ms 的气声片段都会被推理并回复，用户感知为"呼吸也触发"）。
		if len(sentenceBuf) < asrBufMinBytes {
			fmt.Printf("[ai_agent_cpm] (丢弃过短片段 %d bytes = %d ms，判为呼吸/噪声)\n",
				len(sentenceBuf), len(sentenceBuf)/320*20)
			sentenceBuf = sentenceBuf[:0]
			sentenceActive = false
			sentenceSilenceStart = time.Time{}
			return
		}

		// ★ Step 0: 保存本地副本（清空 sentenceBuf 前！）
		audioBytes := make([]byte, len(sentenceBuf))
		copy(audioBytes, sentenceBuf)

		// Step 1: per-sentence wav 落盘（未配置录音目录就跳过）
		if cfg.RecordDir != "" {
			sentenceIdx++
			sentenceWAV := fmt.Sprintf("%s/%s_sentence_%03d.wav", cfg.RecordDir, callID, sentenceIdx)
			wav := pcm16BytesToWav(audioBytes, 8000)
			if err := os.WriteFile(sentenceWAV, wav, 0o644); err == nil {
				fmt.Printf("[ai_agent_cpm] ★ sentence WAV → %s (%d bytes = %d ms)\n",
					sentenceWAV, len(wav), len(audioBytes)/320*20)
			}
		}

		// ★ Step 2: 立即清空 sentenceBuf — 让下一句干净累积
		// MiniCPM-o 推理 ~2-5s，期间主循环继续拉帧 → 累积到干净 buffer
		sentenceBuf = sentenceBuf[:0]
		sentenceActive = false
		sentenceSilenceStart = time.Time{}

		history := hist.Snapshot()
		fmt.Printf("[ai_agent_cpm] ★ flush reason=%s buf=%d bytes (%d ms) history=%d 轮 → MiniCPM-o ChatAudioStream\n",
			reason, len(audioBytes), len(audioBytes)/320*20, len(history))

		// Step 3: 流式一体化：音频 → (文字决策 + 逐块 TTS 音频)
		ctx, cancel := context.WithTimeout(context.Background(), 120*time.Second)
		defer cancel()

		streamedAudio := 0
		reply, err := cpm.ChatAudioStream(ctx, callID, audioBytes, history,
			func(pcm []byte) {
				streamedAudio += len(pcm)
				player.enqueue(audioCh, pcm)
			}, nil)
		if err != nil {
			fmt.Printf("[ai_agent_cpm] ❌ ChatAudio 失败: %v\n", err)
			return
		}

		// Step 4: 记录本轮上下文。模型不返回用户转写，user 轮保留原始音频。
		hist.AppendUser(audioBytes)
		hist.AppendAssistant(reply.Text)

		fmt.Printf("[ai_agent_cpm] ChatAudio → text=%q action=%s streamed_audio=%d bytes\n",
			reply.Text, reply.Action, streamedAudio)

		// Step 5: 处理 action
		switch reply.Action {
		case "transfer":
			dest := reply.TransferDest
			if dest == "" {
				dest = cfg.TransferDest
			}
			fmt.Printf("[ai_agent_cpm] ★ → transfer dest=%s\n", dest)
			transferred = true // 停止后续切句，避免重复请求转接
			aiRequestTransfer(cfg.APIBase, cfg.APIToken, callID, dest)
			return

		case "hangup":
			fmt.Printf("[ai_agent_cpm] ★ → hangup\n")
			aiHangup(cfg.APIBase, cfg.APIToken, callID)
			return

		case "say":
			fmt.Printf("[ai_agent_cpm] → say: %q\n", reply.Text)

			if streamedAudio > 0 {
				// 模型原生 TTS 已经边出边播，无需再做任何事
				return
			}
			if tts == nil || reply.Text == "" {
				fmt.Printf("[ai_agent_cpm] (模型未给音频且未配置 --tts-addr，跳过播放)\n")
				return
			}

			// ★ 兜底：模型没给原生 TTS → NWAY TTS 合成
			pcm, terr := tts.Synthesize(ctx, reply.Text)
			if terr != nil {
				fmt.Printf("[ai_agent_cpm] ⚠ TTS 兜底失败: %v\n", terr)
				return
			}
			if len(pcm) == 0 {
				fmt.Printf("[ai_agent_cpm] ⚠ TTS 兜底返回空音频\n")
				return
			}
			fmt.Printf("[ai_agent_cpm] ★ TTS 兜底 → PCM16 8kHz %d bytes (%d ms)\n",
				len(pcm), len(pcm)/320*20)
			const ttsChunk = 640 * 25 // 1s 一块入队，避免一次性压满 channel
			for off := 0; off < len(pcm); off += ttsChunk {
				end := off + ttsChunk
				if end > len(pcm) {
					end = len(pcm)
				}
				player.enqueue(audioCh, pcm[off:end])
			}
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
	}()

	for {
		select {
		case <-cs.stopped:
			fmt.Printf("[ai_agent] ★ 通话已结束（CALL_END 事件）\n")
			return
		case <-cs.done:
			return

		// ★ 主事件：VAD ticker + grace period 边界检测
		case <-vadTicker.C:
			vad := aiVadState(cfg.APIBase, cfg.APIToken, callID)
			var nowVadSpeech bool
			if vad.aState == "SPEECH" || vad.bState == "SPEECH" {
				nowVadSpeech = true
			}

			// --- barge-in ---
			if nowVadSpeech && ttsPlaying.Load() {
				fmt.Printf("[ai_agent] ★ barge-in! 用户说话 (aRms=%d bRms=%d) → 停 TTS\n",
					vad.aRms, vad.bRms)
				// 真正的停播在 player.play() 里按 200ms 轮询 VAD 完成，这里只记录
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

		default:
			// 非 ticker 路径 — 处理 pending flush + 拉音频帧
		}

		// ★ flush 在主循环尾部串行执行，推理期间主循环不拉帧；
		//   推理产出的音频块由播放器 goroutine 实时推给内核
		if needFlush && !transferred {
			needFlush = false
			// 等开场白推理结束再进第一次 flush：两者共用同一个 call 的轮次计数，
			// 并发会撞轮次。开场通常 2~3s，此时用户还在听问候语。
			<-greetDone
			flushSentence(flushReason) // 推理同步、播放异步
		}

		// --- 拉用户语音帧 ---
		var rx []byte
		if ws != nil {
			select {
			case rx = <-wsRxCh:
			case err := <-wsErrCh:
				fmt.Fprintf(stderr, "[ai_agent] WS 断开: %v\n", err)
				return
			case <-time.After(100 * time.Millisecond):
				continue
			}
		} else {
			rx = aiGetRx(cfg.APIBase, cfg.APIToken, callID, cfg.ChunkBytes)
			if len(rx) == 0 {
				time.Sleep(50 * time.Millisecond)
				continue
			}
		}

		// --- sentenceBuf 累积 ---
		// external 模式：C 侧 VAD SPEECH 期间才累积（sentenceActive 门控）
		// passthrough 模式：Provider 自带 VAD（MiniCPM-o 内置 Whisper-medium），
		// Go 端全量 stream 无条件累积，避免 C 侧 VAD 门控丢音频前导
		// transferred 后不再累积：转接已发起，继续累积只会触发重复推理
		if !transferred && (cfg.VADMode == "passthrough" || sentenceActive) {
			sentenceBuf = append(sentenceBuf, rx...)
		}

		// --- 全通话录音落盘（★ PCM16 LE 8kHz，全程都录）---
		if recPCM16 != nil {
			recPCM16.Write(rx)
			recAllPCM16 = append(recAllPCM16, rx...)
		}

		// safety limit（两种模式都检查）
		if len(sentenceBuf) >= asrBufMaxBytes {
			if sentenceActive {
				needFlush = true
				flushReason = "max-len"
			} else {
				// ★ passthrough 下全量累积，持续环境噪声（空调/风扇）也会攒满 5s
				// 走 max-len 兜底送模型。C 侧 VAD 没判 SPEECH 就说明没人说话，直接丢弃。
				fmt.Printf("[ai_agent_cpm] (丢弃 5s 环境噪声 %d bytes，当前无语音活动)\n",
					len(sentenceBuf))
				sentenceBuf = sentenceBuf[:0]
			}
		}
	}

}

// =============================================================================
// main — daemon 模式（默认） 或 单通模式（--call-id 指定）
// =============================================================================

func main() {
	configPath := flag.String("config", "config.ini", "配置文件路径（INI；命令行参数优先级更高）")

	apiBase := flag.String("api-base", "https://nsbc-web.local:443", "nsbc-web 基址")
	apiToken := flag.String("api-token", "", "Admin scope ext_key")
	callID := flag.String("call-id", "", "单通模式：手动指定 call_id（不启 daemon）")
	sseURL := flag.String("sse-url", "", "SSE stream URL（默认 {api_base}/ext/v1/events/stream）")
	transferDest := flag.String("transfer-dest", "1001", "transfer 默认目标")
	// greeting-text — 开场白触发语：启动时发给 CPM 的 /v1/say，由模型生成问候语音。
	// 注意不是"原样朗读"：模型受 assistant_prompt 约束，实测传"喂，你好"会得到
	// "您好，有什么可以帮您的吗"（模型原声，自然）。留空则用 greeting.pcm/wav 文件。
	greetingText := flag.String("greeting-text", "", "开场白触发语（CPM /v1/say 生成），留空则用 greeting.pcm 文件")
	bargeInEnabled := flag.Bool("vad-barge-in", true, "启用 barge-in")
	bargeInRMS := flag.Int("barge-in-rms", 800, "barge-in VAD RMS 阈值")
	chunkBytes := flag.Int("chunk-bytes", 320, "ai-get-rx 每次拉多少字节（PCM16 20ms = 320B）")
	transport := flag.String("transport", "auto", "http | ws | auto")
	insecure := flag.Bool("insecure", true, "跳过 TLS 证书验证（默认 true，自签证书）")
	vadMode := flag.String("vad-mode", "passthrough", "VAD 模式：external=C侧VAD切句, passthrough=全量stream Provider自切 (默认 passthrough)")

	// ★ MiniCPM-o / Ollama flags（一体化，不需要单独 ASR/LLM/TTS）
	ollamaEndpoint := flag.String("ollama-endpoint", "http://127.0.0.1:11434", "Ollama 服务地址")
	ollamaModel := flag.String("ollama-model", "openbmb/minicpm-o4.5", "Ollama 模型名")
	recordDir := flag.String("record-dir", "records", "录音落盘目录")

	// ★ 多轮上下文（Ollama 无状态，历史由 Go 侧维护）
	historyTurns := flag.Int("history-turns", 6, "多轮上下文保留轮数（user+assistant 合计，<=0 关闭）")
	historyAudioTurns := flag.Int("history-audio-turns", 2, "保留原始音频的 user 轮数（模型靠音频理解上下文）")
	historyAudioSec := flag.Int("history-audio-sec", 6, "每轮历史音频最长秒数")

	// ★ TTS 兜底（模型不返回原生音频时用）
	ttsAddr := flag.String("tts-addr", "", "NWAY TTS 兜底地址（如 127.0.0.1:8090，空=不启用）")

	// ★ Rust 桥（MiniCPM/rust/minicpm-omni-bridge）：非空则优先走 llama.cpp-omni，绕开 Ollama
	bridgeEndpoint := flag.String("bridge-endpoint", "",
		"MiniCPM-o Rust 桥地址（如 http://127.0.0.1:11435；空=直连 Ollama）")

	// ★ 页面「AI Backends」记录名（模型 / 端点 / 转人工等从这里覆盖）
	backendName := flag.String("backend", "default",
		"AI Backends 名称（页面配置；启动时与每通来电各解析一次）")

	// ★ 配置：config.ini 的值先写回 flag 默认值，命令行显式参数仍优先
	ini := loadINI(preScanConfigPath(*configPath))
	applyINIToFlags(ini)

	flag.Parse()

	// ★ 单实例约束：与 ai_agent / admin console 互斥。
	// C 侧 ai-get-rx 是单消费者，多进程并存会各拿到一部分音频，识别必然丢字。
	instLock, lerr := singleton.Acquire("ai_media")
	if lerr != nil {
		fmt.Fprintf(os.Stderr, "[fatal] %v\n", lerr)
		os.Exit(98)
	}
	defer instLock.Release()

	if ini.loaded {
		fmt.Printf("[config] %s（%d 项，命令行参数优先）\n", ini.path, ini.count())
	} else {
		fmt.Printf("[config] %s 不存在，使用内置默认值\n", ini.path)
	}

	// [provider] mode = bridge 时，即使没写 bridge_endpoint 也走桥
	if strings.EqualFold(ini.get("provider", "mode"), "bridge") && *bridgeEndpoint == "" {
		*bridgeEndpoint = "http://127.0.0.1:11435"
	}

	if *apiToken == "" {
		flag.Usage()
		fmt.Fprintln(stderr, "\n错误: --api-token 是必需的（命令行或 config.ini 的 [api] token）")
		os.Exit(1)
	}

	if *insecure {
		nsbc_sdk.SetSSLVerify(false)
	}

	cfg := &agentConfig{
		APIBase:           *apiBase,
		APIToken:          *apiToken,
		TransferDest:      *transferDest,
		ChunkBytes:        *chunkBytes,
		BargeIn:           *bargeInEnabled,
		BargeInRMS:        *bargeInRMS,
		Transport:         *transport,
		RecordDir:         *recordDir,
		VADMode:           *vadMode,
		HistoryTurns:      *historyTurns,
		HistoryAudioTurns: *historyAudioTurns,
		HistoryAudioSec:   *historyAudioSec,
		GreetingText:      *greetingText,
	}

	// --- MiniCPM-o Provider（一体化：ASR+LLM+TTS）---
	// 默认直连 Ollama；给了 --bridge-endpoint 就走 Rust 桥（llama.cpp-omni）
	var cpm voiceLLM = buildCPM(*ollamaEndpoint, *ollamaModel, *transferDest)
	if *bridgeEndpoint != "" {
		cpm = NewCPMBridgeProvider(*bridgeEndpoint, *transferDest, transferKeywords, hangupKeywords)
	}
	tts := newNwayTTS(*ttsAddr)

	// ★ 页面「AI Backends」运行期配置：启动时按 -backend 解析一次，
	//   之后每通来电按 AI_SESSION_OPENED 下发（local:ai:<name>）再解析一次，
	//   拉取失败 / 行不存在 / 已停用 都自动回落 config.ini。
	resolver := newBackendResolver(*apiBase, *apiToken, cfg, cpm, tts,
		*ollamaEndpoint, *ollamaModel, *bridgeEndpoint)
	cfg, cpm, tts = resolver.resolve(*backendName)
	pendings := newBackendNotes()

	// ============================================================
	// 单通模式：--call-id 已指定 → 直接跑，不启 daemon
	// ============================================================
	if *callID != "" {
		fmt.Printf("\n%s\n", strings.Repeat("=", 70))
		fmt.Printf("[ai_agent_cpm] 单通模式 call=%s transfer_dest=%s\n", *callID, cfg.TransferDest)
		fmt.Printf("  transport=%s  barge_in=%v  chunk=%d\n", cfg.Transport, cfg.BargeIn, cfg.ChunkBytes)
		fmt.Printf("  %s\n", cpm.Describe())
		fmt.Printf("  history=%d 轮（音频 %d 轮 × %ds）  tts_fallback=%s\n",
			cfg.HistoryTurns, cfg.HistoryAudioTurns, cfg.HistoryAudioSec, ttsAddrOf(tts))
		fmt.Printf("%s\n\n", strings.Repeat("=", 70))

		cs := newCallSession(*callID, "?", "?")
		handleCall(cs, cfg, cpm, tts)
		return
	}

	// ============================================================
	// daemon 模式：SSE 订阅 → 每通一个 goroutine
	// ============================================================
	fmt.Printf("\n%s\n", strings.Repeat("=", 70))
	fmt.Printf("[ai_agent_cpm] ★ DAEMON 模式 — 常驻监听\n")
	fmt.Printf("  api_base=%s\n", *apiBase)
	fmt.Printf("  transport=%s  barge_in=%v  chunk=%d\n", cfg.Transport, cfg.BargeIn, cfg.ChunkBytes)
	fmt.Printf("  %s\n", cpm.Describe())
	fmt.Printf("  history=%d 轮（音频 %d 轮 × %ds）  tts_fallback=%s\n",
		cfg.HistoryTurns, cfg.HistoryAudioTurns, cfg.HistoryAudioSec, ttsAddrOf(tts))
	fmt.Printf("  等待新来电 ... (Ctrl+C 退出)\n")
	fmt.Printf("%s\n\n", strings.Repeat("=", 70))

	// MiniCPM-o 版：开场白改用预生成音频（greeting.pcm），不再依赖 nway TTS 预合成
	cachedGreeting = nil
	greetingPCM = nil
	greetingWav = ""
	// 优先：配置了 greeting_text → 启动时让 CPM 生成问候语音（模型原声）
	if cfg.GreetingText != "" && *bridgeEndpoint != "" {
		fmt.Printf("[daemon] 开场白生成中（CPM /v1/say ← %q）...\n", cfg.GreetingText)
		// 模型输出有随机性（实测同一句触发语可能得到"谢谢关心"这类无关回复），
		// 最多试 3 次，优先采用含问候语关键词的结果；都不合格则回退 greeting.pcm。
		var bestPCM []byte
		var bestText string
		for attempt := 1; attempt <= 3; attempt++ {
			pcm, said, serr := bridgeSay(*bridgeEndpoint, cfg.GreetingText)
			if serr != nil || len(pcm) == 0 {
				fmt.Printf("[daemon] ⚠ 第 %d 次生成失败: %v\n", attempt, serr)
				continue
			}
			good := strings.Contains(said, "您好") || strings.Contains(said, "你好") ||
				strings.Contains(said, "帮您") || strings.Contains(said, "为您")
			fmt.Printf("[daemon] 第 %d 次: %q%s\n", attempt, said, map[bool]string{true: " ✅", false: "（不含问候语，继续试）"}[good])
			if bestPCM == nil {
				bestPCM, bestText = pcm, said
			}
			if good {
				bestPCM, bestText = pcm, said
				break
			}
		}
		if bestPCM != nil {
			greetingPCM = bestPCM
			fmt.Printf("[daemon] ✅ 开场白由 CPM 生成: %q → %d bytes (%.2fs)\n",
				bestText, len(bestPCM), float64(len(bestPCM))/16000.0)
		} else {
			fmt.Printf("[daemon] ⚠ CPM 生成开场白全部失败，回退 greeting.pcm/wav\n")
		}
	}
	// 次选：本地 greeting.pcm 文件
	if len(greetingPCM) == 0 {
		if b, rerr := os.ReadFile("greeting.pcm"); rerr == nil && len(b) > 0 {
			greetingPCM = b
			fmt.Printf("[daemon] 开场白 greeting.pcm %d bytes (%.2fs)\n",
				len(b), float64(len(b))/16000.0)
		} else {
			fmt.Printf("[daemon] 未找到 greeting.pcm，开场白将退回静音触发模型\n")
		}
	}
	if wd, werr := os.Getwd(); werr == nil {
		cand := wd + string(os.PathSeparator) + "greeting.wav"
		if _, serr := os.Stat(cand); serr == nil {
			greetingWav = cand
		}
	}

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
				/* 拨号规则 target=local:ai:<name>（或 app data）下发的后端名。
				 * 必须早于 CALL_ANSWERED 记住，起通话时才能用对应模型。 */
				if bk := strField(frame.Fields, "backend"); bk != "" && bk != "?" {
					pendings.set(callID, bk)
					fmt.Printf("[sse] 🤖 AI_SESSION_OPENED call=%s backend=%s\n", callID, bk)
				}

			case "AI_SESSION_CLOSED":
				pendings.drop(callID)

			case "CALL_ANSWERED":
				if orig == "" {
					fmt.Printf("[sse] ⚠ CALL_ANSWERED 缺少主叫字段，raw=%s\n", frame.Raw)
				}
				fmt.Printf("[sse] ✅ CALL_ANSWERED call=%s %s→%s\n", callID, orig, to)
				cs := newCallSession(callID, orig, to)
				if tracker.add(cs) {
					backendForCall := pendings.take(callID)
					go func() {
						defer tracker.remove(callID)
						/* 每通按 backend 名解析（15s 缓存）：页面改完下一通即生效；
						 * 放在 goroutine 里，HTTP 再慢也不堵 SSE 事件循环。 */
						callCfg, callLLM, callTTS := resolver.resolve(backendForCall)
						handleCall(cs, callCfg, callLLM, callTTS)
					}()
				} else {
					fmt.Printf("[sse] ⚠ 该通话已在处理中，跳过\n")
				}

			case "CALL_END", "END":
				disp := strField(frame.Fields, "disposition")
				if disp == "?" {
					disp = strField(frame.Fields, "disp")
				}
				fmt.Printf("[sse] ❌ CALL_END call=%s %s→%s disp=%s\n",
					callID, orig, to, disp)
				pendings.drop(callID)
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

// =============================================================================
// 工具函数
// =============================================================================

// truncate — 字符串截断（用于 log 输出）
func truncate(s string, max int) string {
	if len(s) <= max {
		return s
	}
	return s[:max] + "..."
}

// pcm16BytesToWav — PCM16 LE int16 字节流 → 完整 WAV 文件字节
// 输入: PCM16 LE 8kHz mono 原始样本字节（每 2 字节一个 int16）
// 输出: 标准 WAV 文件（含 44 字节 header）
func pcm16BytesToWav(pcm16LE []byte, sampleRate int) []byte {
	nSamples := len(pcm16LE) / 2
	dataSize := nSamples * 2 // PCM16 = 2 bytes/sample, mono
	// fmt.Printf("PCM16ToWav: pcm16=%d bytes samples=%d dataSize=%d sr=%d\n", len(pcm16LE), nSamples, dataSize, sampleRate)

	wav := make([]byte, 44+dataSize)

	// RIFF header
	copy(wav[0:4], []byte("RIFF"))
	// file size - 8 (little-endian)
	wav[4] = byte((36 + dataSize) & 0xff)
	wav[5] = byte(((36 + dataSize) >> 8) & 0xff)
	wav[6] = byte(((36 + dataSize) >> 16) & 0xff)
	wav[7] = byte(((36 + dataSize) >> 24) & 0xff)
	copy(wav[8:12], []byte("WAVE"))
	copy(wav[12:16], []byte("fmt "))
	// PCM sub-chunk size = 16
	wav[16] = 16
	wav[17] = 0
	wav[18] = 0
	wav[19] = 0
	// audio format = 1 (PCM)
	wav[20] = 1
	wav[21] = 0
	// num channels = 1 (mono)
	wav[22] = 1
	wav[23] = 0
	// sample rate (little-endian)
	wav[24] = byte(sampleRate & 0xff)
	wav[25] = byte((sampleRate >> 8) & 0xff)
	wav[26] = byte((sampleRate >> 16) & 0xff)
	wav[27] = byte((sampleRate >> 24) & 0xff)
	// byte rate = sr * channels * bits/8
	byteRate := sampleRate * 1 * 16 / 8
	wav[28] = byte(byteRate & 0xff)
	wav[29] = byte((byteRate >> 8) & 0xff)
	wav[30] = byte((byteRate >> 16) & 0xff)
	wav[31] = byte((byteRate >> 24) & 0xff)
	// block align = channels * bits/8
	blockAlign := 1 * 16 / 8
	wav[32] = byte(blockAlign & 0xff)
	wav[33] = byte((blockAlign >> 8) & 0xff)
	// bits per sample = 16
	wav[34] = 16
	wav[35] = 0
	// data chunk header
	copy(wav[36:40], []byte("data"))
	// data size
	wav[40] = byte(dataSize & 0xff)
	wav[41] = byte((dataSize >> 8) & 0xff)
	wav[42] = byte((dataSize >> 16) & 0xff)
	wav[43] = byte((dataSize >> 24) & 0xff)

	// copy PCM16 data
	copy(wav[44:], pcm16LE)

	return wav
}
