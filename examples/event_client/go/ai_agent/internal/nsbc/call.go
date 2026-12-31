// Package nsbc — 外呼（originate）客户端
//
// 走 /ext/v1/originate（ext_key 鉴权，需 readwrite scope）：
//
//	POST /ext/v1/originate  {"call_url": "{...}user/13800138000 &park"}
//	→ {"status":"originate-dispatched","call_url":"...","core_output":"OK dispatched call_id=..."}
//
// call_url 语法见 examples/event_client/PROTOCOL.md §1.3：
//	{brace_vars}user/<extension> &<app>
// 服务端 valid_originate_url 只允许 1..512 可打印字符、最多一个空格且尾段以 '&' 开头。
package nsbc

import (
	"context"
	"fmt"
	"net/http"
	"strings"
)

// OriginateResp — /ext/v1/originate 响应
type OriginateResp struct {
	Status     string `json:"status"`
	CallURL    string `json:"call_url"`
	CoreOutput string `json:"core_output"`
}

// Originate 发起一路外呼，返回内核回传的 call_id（解析不到时返回空串）。
func (c *Client) Originate(ctx context.Context, callURL string) (string, error) {
	callURL = strings.TrimSpace(callURL)
	if callURL == "" {
		return "", fmt.Errorf("call_url 为空")
	}
	var out OriginateResp
	if err := c.do(ctx, http.MethodPost, "/originate", map[string]string{"call_url": callURL}, &out); err != nil {
		return "", err
	}
	return parseCallID(out.CoreOutput), nil
}

// parseCallID 从内核文本 "OK: dispatched call_id=abc123..." 里取 call_id
func parseCallID(coreOutput string) string {
	const marker = "call_id="
	i := strings.Index(coreOutput, marker)
	if i < 0 {
		return ""
	}
	rest := coreOutput[i+len(marker):]
	if j := strings.IndexAny(rest, " \r\n\t,;"); j >= 0 {
		rest = rest[:j]
	}
	return strings.TrimSpace(rest)
}
