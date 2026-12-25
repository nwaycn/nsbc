// Package linegroup 实现线路资源分配 — LineGroupManager 并发硬控 + CarrierRouter 运营商前缀路由。
// AI Agent 侧只管告诉 nsbc "这通电话用哪个 route_group"，nsbc C 侧 rt_select 自己选 trunk、控并发。
package linegroup

import (
	"context"
	"fmt"
	"regexp"
	"strings"
	"sync"
	"sync/atomic"
)

// =============================================================================
// Data Structures
// =============================================================================

// LineGroupConfig — 租户级线路组配置
type LineGroupConfig struct {
	TenantID        string         `json:"tenant_id"`
	GroupName       string         `json:"group_name"`
	RouteGroupName  string         `json:"route_group_name"` // 映射 nsbc route_group
	ConcurrentLimit int            `json:"concurrent_limit"`
	Trunks          []TrunkBinding `json:"trunks"`
}

type TrunkBinding struct {
	TrunkName     string  `json:"trunk_name"`
	DesiredShare  float64 `json:"desired_share"`
	MaxConcurrent int     `json:"max_concurrent"`
}

// CarrierRoute — 运营商前缀正则 → line_group
type CarrierRoute struct {
	Name      string `json:"name"`
	Pattern   string `json:"pattern"`
	LineGroup string `json:"line_group"`
	compiled  *regexp.Regexp
}

// =============================================================================
// CarrierRouter — 运营商前缀路由
// =============================================================================

type CarrierRouter struct {
	rules []CarrierRoute
}

func NewCarrierRouter(routes []CarrierRoute) (*CarrierRouter, error) {
	c := &CarrierRouter{}
	for _, r := range routes {
		re, err := regexp.Compile(r.Pattern)
		if err != nil {
			return nil, fmt.Errorf("carrier route %s invalid regex %q: %w", r.Name, r.Pattern, err)
		}
		rr := r
		rr.compiled = re
		c.rules = append(c.rules, rr)
	}
	// 保证有兜底
	hasDefault := false
	for _, r := range c.rules {
		if r.Pattern == "^" || r.Pattern == "*" {
			hasDefault = true
			break
		}
	}
	if !hasDefault {
		c.rules = append(c.rules, CarrierRoute{
			Name:      "default",
			Pattern:   "^",
			LineGroup: "group_mobile",
			compiled:  regexp.MustCompile("^"),
		})
	}
	return c, nil
}

// Match — 输入手机号 → line_group
func (c *CarrierRouter) Match(phone string) (string, error) {
	for _, r := range c.rules {
		if r.compiled != nil && r.compiled.MatchString(phone) {
			return r.LineGroup, nil
		}
	}
	return "", fmt.Errorf("no carrier rule matched for %s", phone)
}

// Reload — 热更新
func (c *CarrierRouter) Reload(routes []CarrierRoute) error {
	newRouter, err := NewCarrierRouter(routes)
	if err != nil {
		return err
	}
	c.rules = newRouter.rules
	return nil
}

// DefaultCarrierRoutes — 中国三大运营商 + 固话 + 兜底
var DefaultCarrierRoutes = []CarrierRoute{
	{Name: "中国移动", Pattern: `^1(3[4-9]|47|5[0-17]|7[2-8]|8[2-9])`, LineGroup: "group_mobile"},
	{Name: "中国联通", Pattern: `^1(3[0-1]|4[56]|5[56]|66|7[05-79]|8[56])`, LineGroup: "group_carrier_a"},
	{Name: "中国电信", Pattern: `^1(33|49|53|77|8[019])`, LineGroup: "group_mobile"},
	{Name: "虚拟运营商", Pattern: `^1(6[25]|70|87)`, LineGroup: "group_mobile"},
	{Name: "固定电话", Pattern: `^0\d{2,3}`, LineGroup: "group_fixed_inbound"},
	{Name: "默认兜底", Pattern: "^", LineGroup: "group_mobile"},
}

// =============================================================================
// LineGroupManager — 并发硬控 + 选 nsbc route_group
// =============================================================================

type LineGroupManager struct {
	tenantID       string
	groups         map[string]*lineGroupController
	carrierRouter  *CarrierRouter
	defaultLineGroup string
	mu             sync.RWMutex
}

type lineGroupController struct {
	groupName      string
	routeGroupName string
	limit          int
	sem            chan struct{}          // 并发硬控信号量
	trunks         []TrunkBinding
	activeCount    atomic.Int64
}

func NewLineGroupManager(tenantID string, configs []LineGroupConfig, carrierRoutes []CarrierRoute) (*LineGroupManager, error) {
	router, err := NewCarrierRouter(carrierRoutes)
	if err != nil {
		return nil, err
	}
	m := &LineGroupManager{
		tenantID:      tenantID,
		groups:        make(map[string]*lineGroupController),
		carrierRouter: router,
	}
	for _, cfg := range configs {
		limit := cfg.ConcurrentLimit
		if limit <= 0 {
			limit = 100
		}
		m.groups[cfg.GroupName] = &lineGroupController{
			groupName:      cfg.GroupName,
			routeGroupName: cfg.RouteGroupName,
			limit:          limit,
			sem:            make(chan struct{}, limit),
			trunks:         cfg.Trunks,
		}
		if m.defaultLineGroup == "" {
			m.defaultLineGroup = cfg.GroupName
		}
	}
	return m, nil
}

// Acquire — 外呼前拿并发槽。ctx 超时返回 ok=false。
// 返回的 release 必须在呼叫结束时调用（defer 或 SSE CALL_END 触发）。
// 租户未配置任何线路组 / 指定的组与默认组都不存在时，视为“不做并发限制”，
// 返回 no-op release + ok=true —— 否则外呼任务会一直退避、一个号都拨不出去。
func (m *LineGroupManager) Acquire(ctx context.Context, groupName string) (release func(), ok bool) {
	m.mu.RLock()
	g, exists := m.groups[groupName]
	if !exists {
		g, exists = m.groups[m.defaultLineGroup]
	}
	m.mu.RUnlock()
	if !exists || g == nil {
		return func() {}, true
	}
	select {
	case g.sem <- struct{}{}:
		g.activeCount.Add(1)
		return func() {
			<-g.sem
			g.activeCount.Add(-1)
		}, true
	case <-ctx.Done():
		return nil, false
	}
}

// PickRouteGroup — 外呼调度时调：输入手机号 + scenario 指定的 line_group → 输出 nsbc route_group 名
func (m *LineGroupManager) PickRouteGroup(phone, scenarioLineGroup string) (routeGroup string, err error) {
	lgName := scenarioLineGroup
	if lgName == "" {
		lgName, _ = m.carrierRouter.Match(phone)
	}
	if lgName == "" {
		lgName = m.defaultLineGroup
	}
	m.mu.RLock()
	g, ok := m.groups[lgName]
	m.mu.RUnlock()
	if !ok {
		return "", fmt.Errorf("line_group %s not found for tenant %s", lgName, m.tenantID)
	}
	return g.routeGroupName, nil
}

// Reload — 热更新所有配置
func (m *LineGroupManager) Reload(configs []LineGroupConfig, carrierRoutes []CarrierRoute) error {
	router, err := NewCarrierRouter(carrierRoutes)
	if err != nil {
		return err
	}
	newGroups := make(map[string]*lineGroupController)
	newDefault := ""
	for _, cfg := range configs {
		limit := cfg.ConcurrentLimit
		if limit <= 0 {
			limit = 100
		}
		newGroups[cfg.GroupName] = &lineGroupController{
			groupName:      cfg.GroupName,
			routeGroupName: cfg.RouteGroupName,
			limit:          limit,
			sem:            make(chan struct{}, limit),
			trunks:         cfg.Trunks,
		}
		if newDefault == "" {
			newDefault = cfg.GroupName
		}
	}
	m.mu.Lock()
	m.groups = newGroups
	m.carrierRouter = router
	m.defaultLineGroup = newDefault
	m.mu.Unlock()
	return nil
}

// GroupStatus — Admin 看实时状态
type GroupStatus struct {
	RouteGroupName string  `json:"route_group"`
	Limit          int     `json:"limit"`
	Active         int     `json:"active"`
	Utilization    float64 `json:"utilization"`
	Trunks         []TrunkBinding `json:"trunks"`
}

func (m *LineGroupManager) GetStatus() map[string]GroupStatus {
	m.mu.RLock()
	defer m.mu.RUnlock()
	status := make(map[string]GroupStatus)
	for name, g := range m.groups {
		active := g.activeCount.Load()
		var util float64
		if g.limit > 0 {
			util = float64(active) / float64(g.limit)
		}
		status[name] = GroupStatus{
			RouteGroupName: g.routeGroupName,
			Limit:          g.limit,
			Active:         int(active),
			Utilization:    util,
			Trunks:         g.trunks,
		}
	}
	return status
}

// =============================================================================
// NsbcDialRequest — 透传给 nsbc-web /api/v1/ai-request-dial 的结构
// =============================================================================

type NsbcDialRequest struct {
	CallID        string         `json:"call_id"`
	TenantID      string         `json:"tenant_id"`
	Destination   string         `json:"destination"`
	RouteGroup    string         `json:"route_group"` // ★ AI Agent 指定的 route_group
	ScenarioID    string         `json:"scenario_id"`
	CallerID      string         `json:"caller_id"`
	CampaignID    string         `json:"campaign_id,omitempty"`
	NumberRecordID int64         `json:"number_record_id,omitempty"`
	CarrierMeta   map[string]any `json:"carrier_meta,omitempty"`
}

// BuildDialRequest — 组合 PickRouteGroup + Acquire + 构建请求
func (m *LineGroupManager) BuildDialRequest(
	ctx context.Context,
	phone, scenarioLineGroup, callID, scenarioID, callerID, campaignID string,
) (*NsbcDialRequest, func(), error) {
	routeGroup, err := m.PickRouteGroup(phone, scenarioLineGroup)
	if err != nil {
		return nil, nil, err
	}
	lgName := scenarioLineGroup
	if lgName == "" {
		lgName, _ = m.carrierRouter.Match(phone)
	}
	if lgName == "" {
		lgName = m.defaultLineGroup
	}
	release, ok := m.Acquire(ctx, lgName)
	if !ok {
		return nil, nil, fmt.Errorf("line_group %s concurrent limit reached", lgName)
	}
	return &NsbcDialRequest{
		CallID:      callID,
		TenantID:    m.tenantID,
		Destination: phone,
		RouteGroup:  routeGroup,
		ScenarioID:  scenarioID,
		CallerID:    callerID,
		CampaignID:  campaignID,
		CarrierMeta: map[string]any{
			"carrier":    detectCarrier(phone),
			"route_group": routeGroup,
		},
	}, release, nil
}

// detectCarrier — 简易运营商判断（用 CarrierRouter 第一个规则名）
func detectCarrier(phone string) string {
	if strings.HasPrefix(phone, "1") {
		return "mobile"
	}
	if strings.HasPrefix(phone, "0") {
		return "fixed"
	}
	return "unknown"
}
