// Package nsbc — NSBC web /ext/v1 客户端
//
// 仅用于「呼入路由自动同步」：把 route_rules 映射为 NSBC dialplan rule。
// 走 /ext/v1 面（ext_key 鉴权），避免 Web UI JWT 的验证码登录限制。
package nsbc

import (
	"bytes"
	"context"
	"crypto/tls"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"strings"
	"time"
)

// Client — NSBC ext API 客户端
type Client struct {
	base  string
	token string
	hc    *http.Client
}

// NewClient base 形如 http://127.0.0.1:8080（不含 /ext/v1），token 为 ext_key
// 自动跳过 TLS 验证（NSBC 用自签证书很常见）
func NewClient(base, token string) *Client {
	tr := &http.Transport{
		TLSClientConfig: &tls.Config{InsecureSkipVerify: true},
	}
	return &Client{
		base:  strings.TrimRight(base, "/"),
		token: token,
		hc:    &http.Client{Timeout: 8 * time.Second, Transport: tr},
	}
}

// Rule — 与 nsbc-web `DialplanRuleCreate` 字段对齐
type Rule struct {
	TenantID int64 `json:"tenant_id"`
	// ProfileName — sip_profile 分区：internal(5060) / external(5080)。
	// dialplan 先按 profile 定位分区再匹配号码，两个入口可以给同一号码配不同场景。
	ProfileName string `json:"profile_name"`
	Name        string `json:"name"`
	MatchExpr   string `json:"match_expr"`
	Target      string `json:"target"`
	Prio        int64  `json:"prio"`
	AppChain    string `json:"app_chain"`
	Enabled     bool   `json:"enabled"`
	Description string `json:"description,omitempty"`
}

// RuleRow — 响应行（只取同步所需字段）
type RuleRow struct {
	ID        int64  `json:"id"`
	TenantID  int64  `json:"tenant_id"`
	Name      string `json:"name"`
	MatchExpr string `json:"match_expr"`
	Target    string `json:"target"`
	Enabled   bool   `json:"enabled"`
}

func (c *Client) do(ctx context.Context, method, path string, body any, out any) error {
	var rdr io.Reader
	if body != nil {
		b, err := json.Marshal(body)
		if err != nil {
			return fmt.Errorf("marshal body: %w", err)
		}
		rdr = bytes.NewReader(b)
	}
	url := c.base + "/ext/v1" + path
	req, err := http.NewRequestWithContext(ctx, method, url, rdr)
	if err != nil {
		return err
	}
	if body != nil {
		req.Header.Set("Content-Type", "application/json")
	}
	if c.token != "" {
		req.Header.Set("Authorization", "Bearer "+c.token)
	}
	res, err := c.hc.Do(req)
	if err != nil {
		return err
	}
	defer res.Body.Close()
	data, _ := io.ReadAll(io.LimitReader(res.Body, 1<<20))
	if res.StatusCode < 200 || res.StatusCode >= 300 {
		return fmt.Errorf("nsbc %s %s HTTP %d: %s", method, path, res.StatusCode, truncate(string(data), 300))
	}
	if out != nil && len(data) > 0 {
		if err := json.Unmarshal(data, out); err != nil {
			return fmt.Errorf("decode response: %w", err)
		}
	}
	return nil
}

// Create 新建 dialplan 规则，返回 NSBC 侧 id
func (c *Client) Create(ctx context.Context, r *Rule) (*RuleRow, error) {
	var row RuleRow
	if err := c.do(ctx, http.MethodPost, "/dialplan-rules", r, &row); err != nil {
		return nil, err
	}
	return &row, nil
}

// Update 更新 dialplan 规则
func (c *Client) Update(ctx context.Context, id int64, r *Rule) error {
	return c.do(ctx, http.MethodPut, fmt.Sprintf("/dialplan-rules/%d", id), r, nil)
}

// Delete 删除 dialplan 规则
func (c *Client) Delete(ctx context.Context, id int64) error {
	return c.do(ctx, http.MethodDelete, fmt.Sprintf("/dialplan-rules/%d", id), nil, nil)
}

// Get 查询 dialplan 规则（用于同步校验/补偿）
func (c *Client) Get(ctx context.Context, id int64) (*RuleRow, error) {
	var row RuleRow
	if err := c.do(ctx, http.MethodGet, fmt.Sprintf("/dialplan-rules/%d", id), nil, &row); err != nil {
		return nil, err
	}
	return &row, nil
}

// Reload 触发 NSBC dialplan 重载（让规则立即生效）
func (c *Client) Reload(ctx context.Context) error {
	return c.do(ctx, http.MethodPost, "/dialplan-rules/reload", nil, nil)
}

// Trunk — NSBC 中继（只取线路组页面展示所需字段）
// 注意：NSBC 的 enabled 是 i64，但序列化为 bool。
// ID 用指针：POST 创建时不传 id（让 DB 自增），GET/PUT 时才带。
type Trunk struct {
	ID          *int64 `json:"id,omitempty"`
	TenantID    int64  `json:"tenant_id"`
	Name        string `json:"name"`
	GatewayName string `json:"gateway_name"`
	ProfileName string `json:"profile_name"`
	Kind        string `json:"kind"`
	Host        string `json:"host"`
	Port        int64  `json:"port"`
	Weight      int64  `json:"weight"`
	Priority    int64  `json:"priority"`
	MaxChannels int64  `json:"max_channels"`
	Enabled     bool   `json:"enabled"`
}

// ListTrunks 拉取指定 NSBC 租户的中继列表
func (c *Client) ListTrunks(ctx context.Context, tenantID int64) ([]Trunk, error) {
	var out struct {
		Items []Trunk `json:"items"`
		Total int64   `json:"total"`
	}
	path := fmt.Sprintf("/trunks?tenant_id=%d&limit=500", tenantID)
	if err := c.do(ctx, http.MethodGet, path, nil, &out); err != nil {
		return nil, err
	}
	return out.Items, nil
}

// CreateTrunk 在 NSBC 新建中继
func (c *Client) CreateTrunk(ctx context.Context, t *Trunk) (*Trunk, error) {
	var out Trunk
	if err := c.do(ctx, http.MethodPost, "/trunks", t, &out); err != nil {
		return nil, err
	}
	return &out, nil
}

// UpdateTrunk 更新 NSBC 中继
func (c *Client) UpdateTrunk(ctx context.Context, id int64, t *Trunk) (*Trunk, error) {
	var out Trunk
	path := fmt.Sprintf("/trunks/%d", id)
	if err := c.do(ctx, http.MethodPut, path, t, &out); err != nil {
		return nil, err
	}
	return &out, nil
}

// DeleteTrunk 删除 NSBC 中继
func (c *Client) DeleteTrunk(ctx context.Context, id int64) error {
	path := fmt.Sprintf("/trunks/%d", id)
	return c.do(ctx, http.MethodDelete, path, nil, nil)
}

// ReloadTrunks 触发 NSBC 中继配置重载
func (c *Client) ReloadTrunks(ctx context.Context) error {
	return c.do(ctx, http.MethodPost, "/trunks/reload", nil, nil)
}

// BuildAppChain 构造 app_chain JSON 字符串（NSBC 字段类型是 String，内含 JSON 数组）
//
// 形如：[{"app":"ai","data":"scene-my16w087"}]
//
// ★ data 必须是裸 backend 名，不能写成 "backend=xxx"：C 侧 ai_dialog.c 的
// ai_dp_backend_name() 只保留 [A-Za-z0-9._-]，'=' 会被丢弃，
// "backend=edu" 会变成 "backendedu"，运行期永远匹配不到路由。
func BuildAppChain(backend string) string {
	if backend == "" {
		backend = "default"
	}
	// 手工拼装避免转义歧义；backend 名在入库前已做白名单校验
	return `[{"app":"ai","data":"` + backend + `"}]`
}

func truncate(s string, n int) string {
	if len(s) <= n {
		return s
	}
	return s[:n] + "…"
}
