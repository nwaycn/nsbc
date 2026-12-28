// Package daemon — SSE daemon 核心：SSE Gateway + WebSocket 音频通道 + nsbc-web API Client。
//
// 协议来源: 100% 照搬 examples/event_client/go/ai_agent/main.go 简易版实现
//  (cmd, aiSetProducer, aiVadState, sendAudioPaced, transfer 等)。
//
// 完整对接链路:
//
//	SSE Stream ──┬── AI_SESSION_OPENED   → aiTracker.markOpened
//	             ├── CALL_ANSWERED        → Session 生命周期
//	             ├── CALL_END / END       → Session.Close + cleanup
//	             └── AI_SESSION_CLOSED    → aiTracker.markClosed
//	                  │
//	                  ▼
//	        new SessionManager.Register(sess)
//	                  │
//	                  ├── wsTransport.runReadLoop  → Session.InAudio  (用户 PCM16_LE 8kHz)
//	                  └── Session.OutAudio         → sendAudioPaced   (TTS PCM16_LE 8kHz)
package daemon

import (
	"bytes"
	"context"
	"crypto/tls"
	"encoding/json"
	"fmt"
	"io"
	"log/slog"
	"net"
	"net/http"
	"strings"
	"time"
)

// =============================================================================
// ApiClient — nsbc-web HTTP ext/v1/cmd 封装
// =============================================================================

// ApiClient 封装 nsbc-web 外部 API Key 鉴权的 /ext/v1/cmd 命令通道。
// 所有 AI Agent 对 nsbcd 的控制命令都走这条路（ai-set-producer / ai-vad-state / transfer / hangup）。
type ApiClient struct {
	baseURL string
	token   string
	hc      *http.Client
}

// NewApiClient 创建 ApiClient。baseURL 形如 https://127.0.0.1:443，token 是 ext API key。
func NewApiClient(baseURL, token string) *ApiClient {
	return &ApiClient{
		baseURL: strings.TrimRight(baseURL, "/"),
		token:   token,
		hc: &http.Client{
			Transport: &http.Transport{
				TLSClientConfig: &tls.Config{InsecureSkipVerify: true},
				DialContext: (&net.Dialer{Timeout: 5 * time.Second}).DialContext,
			},
			Timeout: 0, // 流式调用自己控制超时
		},
	}
}

// rawCmd 发命令返回 (exitCode, stdout)。exitCode 0=OK，-1=网络错误。
func (c *ApiClient) rawCmd(command string, timeout time.Duration) (int, string) {
	body, _ := json.Marshal(map[string]string{"cmd": command})
	req, err := http.NewRequest("POST", c.baseURL+"/ext/v1/cmd",
		bytes.NewReader(body))
	if err != nil {
		return -1, err.Error()
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Accept", "text/plain")
	if c.token != "" {
		req.Header.Set("Authorization", "Bearer "+c.token)
	}

	hc := c.hc
	if timeout > 0 {
		hc = &http.Client{Transport: c.hc.Transport, Timeout: timeout}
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

// =============================================================================
// 业务命令封装
// =============================================================================

// SetProducer — 设置 ai_session producer 数量（1=AI 接管音频，0=释放）。
// producer=0 时如果 C 侧 session 已清除返回 notfound，视为成功。
func (c *ApiClient) SetProducer(callID string, producer int) bool {
	rc, out := c.rawCmd(fmt.Sprintf("ai-set-producer %s %d", callID, producer), 10*time.Second)
	slog.Debug("ai-set-producer", "call", callID, "producer", producer, "rc", rc, "out", truncate(out, 120))
	if rc == 0 && strings.Contains(out, "OK") && !strings.Contains(out, "ERR") {
		return true
	}
	if producer == 0 && strings.Contains(out, "notfound") {
		// cleanup 阶段 session 可能已被 C 侧 call_destroy 清除
		slog.Debug("ai-set-producer producer=0 notfound → 视为 OK")
		return true
	}
	return false
}

type VadState struct {
	ALeg    string // "SILENCE" / "SPEECH"
	ARms    int
	BLeg    string
	BRms    int
}

// VadState — 查询通话当前 VAD 状态。barge-in 用。
func (c *ApiClient) VadState(callID string) VadState {
	rc, out := c.rawCmd(fmt.Sprintf("ai-vad-state %s", callID), 5*time.Second)
	if rc != 0 {
		return VadState{ALeg: "SILENCE", BLeg: "SILENCE"}
	}
	r := VadState{ALeg: "SILENCE", BLeg: "SILENCE"}
	for _, line := range strings.Split(out, "\n") {
		line = strings.TrimSpace(line)
		if strings.HasPrefix(line, "OK A_leg=") {
			parts := strings.Fields(strings.TrimPrefix(line, "OK A_leg="))
			if len(parts) > 0 {
				r.ALeg = parts[0]
			}
			if len(parts) > 1 {
				fmt.Sscanf(parts[1], "rms=%d", &r.ARms)
			}
		} else if strings.HasPrefix(line, "OK B_leg=") {
			parts := strings.Fields(strings.TrimPrefix(line, "OK B_leg="))
			if len(parts) > 0 {
				r.BLeg = parts[0]
			}
			if len(parts) > 1 {
				fmt.Sscanf(parts[1], "rms=%d", &r.BRms)
			}
		}
	}
	return r
}

// Transfer — 触发转接人工 (ai-request-transfer)。
// 注意：C 侧业务失败也回 HTTP 200 + "ERR ..."（见 docs/ai/call-control.md §1），
// 只判 rc 会把「座席组不存在 / 组内无可振铃座席」当成功，所以必须同时看 body。
func (c *ApiClient) Transfer(callID, dest string) error {
	rc, out := c.rawCmd(fmt.Sprintf("ai-request-transfer %s %s", callID, dest), 10*time.Second)
	if rc != 0 {
		return fmt.Errorf("transfer %s → %s: rc=%d out=%s", callID, dest, rc, truncate(out, 200))
	}
	if strings.Contains(out, "ERR") || !strings.Contains(out, "OK") {
		return fmt.Errorf("transfer %s → %s 被核心拒绝: %s", callID, dest, truncate(out, 200))
	}
	slog.Info("transfer OK", "call", callID, "dest", dest)
	return nil
}

// Hangup — 挂断通话 (uuid_kill <call-id> [cause])。
// C 侧仿 FreeSWITCH 命令名 uuid_kill（下划线）；cause 默认 487，16=normal clearing。
func (c *ApiClient) Hangup(callID string) error {
	rc, out := c.rawCmd(fmt.Sprintf("uuid_kill %s 16", callID), 5*time.Second)
	if rc != 0 {
		return fmt.Errorf("hangup %s: rc=%d out=%s", callID, rc, out)
	}
	return nil
}

// Originate — 通用外呼。走 nsbc-web HTTP /ext/v1/originate（与 nsbc_sdk.originateViaWeb 同端点）。
// callURL 是 FreeSWITCH 风格 originate call_url，形如:
//   "route_group_1/user/13800138000 &ai"
//   "{origination_caller_id_number=+8640012345678}route_group_1/user/13800138000 &ai"
// 返回的 map 里通常含 call_id / ok / via 字段。
func (c *ApiClient) Originate(ctx context.Context, callURL string) (map[string]interface{}, error) {
	body, _ := json.Marshal(map[string]string{"call_url": callURL})
	req, err := http.NewRequestWithContext(ctx, "POST", c.baseURL+"/ext/v1/originate", bytes.NewReader(body))
	if err != nil {
		return nil, fmt.Errorf("build originate request: %w", err)
	}
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Accept", "application/json")
	if c.token != "" {
		req.Header.Set("Authorization", "Bearer "+c.token)
	}

	hc := c.hc
	if c.hc.Timeout == 0 {
		orig := c.hc
		hc = &http.Client{Transport: orig.Transport, Timeout: 15 * time.Second}
	}

	resp, err := hc.Do(req)
	if err != nil {
		return nil, fmt.Errorf("originate HTTP: %w", err)
	}
	defer resp.Body.Close()

	data, _ := io.ReadAll(resp.Body)
	if resp.StatusCode >= 400 {
		return nil, fmt.Errorf("originate HTTP %d: %s", resp.StatusCode, string(data))
	}

	var result map[string]interface{}
	if jerr := json.Unmarshal(data, &result); jerr != nil {
		// 兼容 plain text 返回
		return map[string]interface{}{"raw": string(data), "ok": true}, nil
	}
	return result, nil
}

// truncate 截断长输出用于日志
func truncate(s string, n int) string {
	if len(s) <= n {
		return s
	}
	return s[:n] + "..."
}
