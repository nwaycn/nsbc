// WebSocket transport — RFC 6455 子集（纯 stdlib，零依赖）
// 100% 照搬简易版 main.go wsTransport 实现。
//
// 用途: 双向音频通道 — C 侧 ↔ Go Agent
//   - 读方向: nsbc-web /ws/ai-media/{callID} → 用户 PCM16_LE 8kHz → Session.InAudio
//   - 写方向: Session.OutAudio → TTS PCM16_LE 8kHz → C 侧 ai_send_tx_audio
//
// 心跳三重保护:
//   PingInterval 30s → PongTimeout 10s → ZombieTimeout 120s（无用户音频）
package daemon

import (
	"bufio"
	"crypto/rand"
	"crypto/sha1"
	"crypto/tls"
	"encoding/base64"
	"fmt"
	"io"
	"log/slog"
	"net"
	"net/http"
	"net/url"
	"strings"
	"sync"
	"time"
)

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

// WebSocket 心跳常量
const (
	wsPingInterval  = 30 * time.Second
	wsPongTimeout   = 10 * time.Second
	wsZombieTimeout = 120 * time.Second
)

type wsTransport struct {
	conn net.Conn
	rw   *bufio.ReadWriter
	mu   sync.Mutex

	closed bool

	lastPingSent       time.Time
	lastClientActivity time.Time
	pendingPing        bool

	apiBase, apiToken, callID string

	// 16bit 采样对齐：C 侧可能吐出奇数长度 payload，末尾单字节留到下一帧拼接
	oddByte  []byte
	oddCount int
}

// NewWsTransport 拨号 nsbc-web /ws/ai-media/{callID} WebSocket 端点。
func NewWsTransport(apiBase, apiToken, callID string) (*wsTransport, error) {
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
			&tls.Config{InsecureSkipVerify: true})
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

	/* 请求行必须用 origin-form（"/path?query"）：
	 * 旧代码 "GET " + wsURL[len(scheme)+3:] 拼出 "GET 127.0.0.1:443/ws/..."，
	 * 既不是 origin-form 也不是合法 absolute-form（缺 scheme）→ hyper 在路由
	 * 之前直接 400 Bad Request，表现为 "ws connect failed ... 400"，AI 全程无音频。 */
	target := wsURL
	if i := strings.Index(target, "://"); i >= 0 {
		rest := target[i+3:]
		if j := strings.Index(rest, "/"); j >= 0 {
			target = rest[j:]
		}
	}
	rawReq := req.Method + " " + target + " HTTP/1.1\r\n"
	/* Host 头必须手写：http.NewRequest 只设置 req.Host 字段，不会进 Header，
	 * 而 HTTP/1.1 要求 Host —— 缺了同样会被 hyper 直接 400。 */
	rawReq += "Host: " + hostPort + "\r\n"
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

	now := time.Now()
	t := &wsTransport{
		conn:               conn,
		rw:                 bufio.NewReadWriter(bufio.NewReader(conn), bufio.NewWriter(conn)),
		lastPingSent:       now.Add(-30 * time.Second),
		lastClientActivity: now,
		apiBase:            apiBase,
		apiToken:           apiToken,
		callID:             callID,
	}
	slog.Info("ws_transport connected", "call", callID, "url", wsURL)
	return t, nil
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
	// 分片消息（RFC 6455 §5.4）——继续读 continuation 帧直到 FIN 置位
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
			// 控制帧允许穿插在分片消息之间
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
	// 50ms 只用于"首字节"轮询；帧已开始后改用整体超时读完 header/payload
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
	// 客户端 → 服务端帧必须加掩码（RFC 6455 §5.3）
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

// SendAudio — TTS PCM16_LE 8kHz → WS binary frame → C 侧 ai_send_tx_audio(format=1)
func (t *wsTransport) SendAudio(pcm16 []byte) bool {
	if len(pcm16) == 0 {
		return true
	}
	return t.wsWrite(wsOpBinary, pcm16) == nil
}

// Close — 发送 WS close frame + 关闭 TCP 连接
func (t *wsTransport) Close() {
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

// RunReadLoop — 启动 50ms ticker 驱动的 WS 读循环 + 心跳三重检查。
//
// 输出:
//   rxCh: nsbc 推来的用户 PCM16_LE 8kHz 音频帧 → Session.InAudio
//   errCh: WS 断线 / zombie / pong timeout 等致命错误
//
// 调用者必须在独立 goroutine 里跑：go ws.RunReadLoop(rxCh, errCh)
// rxCh 必须是缓冲 channel，允许读写两端都操作。
func (t *wsTransport) RunReadLoop(rxCh chan []byte, errCh chan<- error) {
	ticker := time.NewTicker(50 * time.Millisecond)
	defer ticker.Stop()

	for now := range ticker.C {
		// A: 读帧
		frame, err := t.wsRead()
		if err == nil {
			t.lastClientActivity = now
			if t.pendingPing {
				t.pendingPing = false
			}

			switch frame.opcode {
			case wsOpBinary:
				// 采样边界保护：PCM16 必须以 2 字节为单位。
				// C 侧 ai-get-rx 可能吐出奇数长度（ring 游标恰好切在样本中间），
				// 一旦有 1 个字节错位，后续整条流全部变成噪声（实测每段只有开头
				// 200~400ms 与录音对得上，后面全错、峰值满幅）。
				// 处理：把末尾的单字节留到下一帧拼上，保证 16bit 对齐。
				payload := frame.payload
				if len(t.oddByte) > 0 {
					payload = append(t.oddByte, payload...)
					t.oddByte = nil
				}
				if len(payload)%2 == 1 {
					t.oddByte = []byte{payload[len(payload)-1]}
					payload = payload[:len(payload)-1]
					// 奇数帧说明上游少给了字节（历史根因：ai-get-rx 回复被 4096
					// 字节 printf 缓冲截断）。只告警首帧会掩盖复发，这里按次数节流。
					t.oddCount++
					if t.oddCount == 1 || t.oddCount%100 == 0 {
						slog.Warn("WS audio payload odd length, carrying 1 byte to next frame",
							"call", t.callID, "len", len(frame.payload), "odd_total", t.oddCount)
					}
				}
				if len(payload) == 0 {
					break
				}
				select {
				case rxCh <- payload:
				default:
					// consumer lagging — drop oldest, send new
					<-rxCh
					rxCh <- payload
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
				// 50ms deadline 正常过期 — 继续心跳检查
			} else {
				slog.Debug("ws read error", "call", t.callID, "err", err)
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
