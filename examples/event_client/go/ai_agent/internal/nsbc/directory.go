// Package nsbc — NSBC web /ext/v1 客户端：分机 / 分机队列（座席组）只读目录
//
// 转人工需要知道 NSBC 里真实存在的目标：
//   分机      → ai-request-transfer <call> <分机号>
//   座席组    → ai-request-transfer <call> queue:<队列名>   （C 侧按队列策略挑一个可振铃座席）
//
// 数据源是 nsbc-web 新增的 /ext/v1/extensions、/ext/v1/queues（ext_key 鉴权、
// 字段白名单、不含密码）。控制台 /api/v1/* 走 JWT + RBAC，agent 拿不到。
package nsbc

import (
	"context"
	"fmt"
	"net/http"
)

// Extension — NSBC 分机（只保留选目标 + 展示所需字段）
type Extension struct {
	ID          int64  `json:"id"`
	TenantID    int64  `json:"tenant_id"`
	TenantName  string `json:"tenant_name"` // = realm（SIP 租户域）
	Extension   string `json:"extension"`
	Realm       string `json:"realm"`
	Enabled     bool   `json:"enabled"`
	ExtType     string `json:"ext_type"` // internal | external
	Clip        string `json:"clip"`
	Description string `json:"description"`
}

// GroupMember — 队列成员（座席）
type GroupMember struct {
	Extension string `json:"extension"`
	Weight    int64  `json:"weight"`
	Enabled   bool   `json:"enabled"`
}

// AgentGroup — NSBC 分机队列（业务口中的「座席组 / 分机组」）
type AgentGroup struct {
	ID           int64         `json:"id"`
	TenantID     int64         `json:"tenant_id"`
	TenantName   string        `json:"tenant_name"` // = realm，C 侧队列按 tenant_name 匹配
	Name         string        `json:"name"`
	Enabled      bool          `json:"enabled"`
	RingStrategy string        `json:"ring_strategy"`
	MaxWaitSec   int64         `json:"max_wait_sec"`
	WrapTimeS    int64         `json:"wrap_time_s"`
	RequireSkill string        `json:"require_skill"`
	Overflow     string        `json:"overflow"`
	MohSound     string        `json:"moh_sound"`
	Description  string        `json:"description"`
	Members      []GroupMember `json:"members"`
}

// ListExtensions 拉取指定 NSBC 租户的分机目录（enabled 全量，含未注册状态由 C 侧判定）
func (c *Client) ListExtensions(ctx context.Context, tenantID int64) ([]Extension, error) {
	var out struct {
		Items []Extension `json:"items"`
		Total int64       `json:"total"`
	}
	path := fmt.Sprintf("/extensions?tenant_id=%d&limit=500", tenantID)
	if err := c.do(ctx, http.MethodGet, path, nil, &out); err != nil {
		return nil, err
	}
	return out.Items, nil
}

// ListQueues 拉取指定 NSBC 租户的分机队列（座席组）
func (c *Client) ListQueues(ctx context.Context, tenantID int64) ([]AgentGroup, error) {
	var out struct {
		Items []AgentGroup `json:"items"`
		Total int64        `json:"total"`
	}
	path := fmt.Sprintf("/queues?tenant_id=%d&limit=500", tenantID)
	if err := c.do(ctx, http.MethodGet, path, nil, &out); err != nil {
		return nil, err
	}
	return out.Items, nil
}
