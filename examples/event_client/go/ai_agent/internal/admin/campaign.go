// Package admin — 外呼任务向导 + 调度 + 监控（M6）
//
// 任务本身落 campaigns 表（含话术模板 flow_template_id / 线路组 / 号码组 / 时间窗 / 重试策略）；
// 号码落 number_records（campaign_id 维度）；运行态由 campaign.CampaignScheduler 承载。
//
//	GET    /admin/v1/tenants/:tid/campaign/options                 — 向导下拉（话术模板/线路组/号码组）
//	GET    /admin/v1/tenants/:tid/campaign/tasks                   — 任务列表（含号码池聚合）
//	POST   /admin/v1/tenants/:tid/campaign/tasks                   — 新建任务（向导提交）
//	GET    /admin/v1/tenants/:tid/campaign/tasks/:id               — 任务详情
//	PUT    /admin/v1/tenants/:tid/campaign/tasks/:id               — 编辑任务
//	DELETE /admin/v1/tenants/:tid/campaign/tasks/:id               — 删除任务（含号码池）
//	POST   /admin/v1/tenants/:tid/campaign/tasks/:id/import-group  — 从号码组导入号码
//	POST   /admin/v1/tenants/:tid/campaign/tasks/:id/import        — 手工粘贴 CSV 导入
//	GET    /admin/v1/tenants/:tid/campaign/tasks/:id/numbers       — 任务号码池（分页/筛选）
//	POST   /admin/v1/tenants/:tid/campaign/tasks/:id/reset         — 号码池重置为待拨
//	POST   /admin/v1/tenants/:tid/campaign/tasks/:id/start         — 启动（真实发外呼）
//	POST   /admin/v1/tenants/:tid/campaign/tasks/:id/pause         — 暂停（保留运行态）
//	POST   /admin/v1/tenants/:tid/campaign/tasks/:id/stop          — 停止并结束任务
//	POST   /admin/v1/tenants/:tid/campaign/tasks/:id/schedule      — 定时启动
//	GET    /admin/v1/tenants/:tid/campaign/tasks/:id/live          — 实时统计（前端 3s 轮询）
//
// 外呼依赖环境变量：NSBC_BASE / NSBC_EXT_KEY（与呼入路由共用）；
// 可选 AI_OUTBOUND_APP（默认 "&ai"：被叫接通后 C 侧挂 AI 会话；"&ai(<backend>)"
// 指定后端；"&park" 只外呼不进 AI）、
// AI_OUTBOUND_ROUTE_GROUP（NSBC 出局路由组，拼成 "<rg>/user/<phone>"）。
package admin

import (
	"context"
	"errors"
	"fmt"
	"log/slog"
	"net/http"
	"os"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/campaign"
	"event_client/ai_agent/internal/nsbc"
	"event_client/ai_agent/internal/pg"
)

// CampaignManager 任务管理器：路由 + 调度器接线 + 自动启动分发
type CampaignManager struct {
	pool    *pgxpool.Pool
	sched   *campaign.CampaignScheduler
	tasks   *pg.CampaignRepo
	numbers *pg.NumberRepo
	policy  *pg.DialPolicyRepo         // 租户级频次策略（网页可配置）
	lineMgr campaign.LineGroupAcquirer // 线路组并发硬控 + route_group 选择（nil = 不限制）

	nsbcMu sync.Mutex
	nsbc   *nsbc.Client // 懒加载缓存：避免每个号码新建 Transport（连接池爆炸）

	failMu sync.Mutex
	fails  map[string]int // 恢复失败计数（防重试风暴）
}

// NewCampaignRoutes 注册外呼任务路由，返回管理器（由 admin.NewRouter 启动分发器）
//
// 调度器在本函数内自建：DialFn / NumberSource 都依赖 pg 与 NSBC 客户端，
// 放在这里可以避免 main.go 与 admin 包之间的构造顺序耦合。
func NewCampaignRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool, lineMgr campaign.LineGroupAcquirer) *CampaignManager {
	m := &CampaignManager{
		pool:    pool,
		tasks:   pg.NewCampaignRepo(pool),
		numbers: pg.NewNumberRepo(pool),
		policy:  pg.NewDialPolicyRepo(pool),
		lineMgr: lineMgr,
		fails:   make(map[string]int),
	}
	m.sched = campaign.NewCampaignScheduler("", lineMgr, m.dialFn, m.numbers, pg.NewDNCRepo(pool))
	m.wireScheduler()

	g := protected.Group("/admin/v1/tenants/:tenant_id/campaign")
	g.Use(TenantMiddleware())
	g.Use(writeRoleOnly)

	// -------- 向导下拉 --------
	g.GET("/options", m.handleOptions)
	// -------- 频次策略（网页配置） --------
	g.GET("/settings", m.handleGetSettings)
	g.PUT("/settings", m.handlePutSettings)
	// -------- 客户库（跨任务按分类查询） --------
	g.GET("/customers", m.handleListCustomers)
	// -------- 任务 CRUD --------
	g.GET("/tasks", m.handleListTasks)
	g.POST("/tasks", m.handleCreateTask)
	g.GET("/tasks/:id", m.handleGetTask)
	g.PUT("/tasks/:id", m.handleUpdateTask)
	g.DELETE("/tasks/:id", m.handleDeleteTask)
	// -------- 号码池 --------
	g.POST("/tasks/:id/import-group", m.handleImportGroup)
	g.POST("/tasks/:id/import", m.handleImportCSV)
	g.GET("/tasks/:id/numbers", m.handleListNumbers)
	g.POST("/tasks/:id/reset", m.handleResetPool)
	// -------- 调度 --------
	g.POST("/tasks/:id/start", m.handleStart)
	g.POST("/tasks/:id/pause", m.handlePause)
	g.POST("/tasks/:id/resume", m.handleResume)
	g.POST("/tasks/:id/stop", m.handleStop)
	g.POST("/tasks/:id/schedule", m.handleSchedule)
	g.GET("/tasks/:id/live", m.handleLive)

	return m
}

// Scheduler 暴露调度器（供 admin.Services.CampaignSched 复用，兼容旧 /campaigns 端点）
func (m *CampaignManager) Scheduler() *campaign.CampaignScheduler { return m.sched }

// writeRoleOnly 写操作要求 tenant_admin / super_admin
func writeRoleOnly(c *gin.Context) {
	if c.Request.Method == http.MethodGet || c.Request.Method == http.MethodHead {
		c.Next()
		return
	}
	claims, ok := c.Get("claims")
	if !ok {
		c.AbortWithStatusJSON(http.StatusUnauthorized, gin.H{"error": "unauthenticated"})
		return
	}
	role := claims.(*auth.AuthClaims).Role
	if role != auth.RoleSuperAdmin && role != auth.RoleTenantAdmin {
		c.AbortWithStatusJSON(http.StatusForbidden, gin.H{"error": "insufficient_role"})
		return
	}
	c.Next()
}

// wireScheduler 把调度器统计/结束事件落库
func (m *CampaignManager) wireScheduler() {
	if m.sched == nil {
		return
	}
	m.sched.SetStatsSink(func(st campaign.Stats) {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
		defer cancel()
		if err := m.tasks.UpdateCounters(ctx, st.CampaignID, st.Dialed, st.Connected, st.Success, st.Failure); err != nil {
			slog.Warn("campaign counters update failed", "campaign", st.CampaignID, "err", err)
		}
	})
	m.sched.SetFinishHook(func(campaignID string, st campaign.Stats, reason string) {
		ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		if err := m.tasks.FinishByID(ctx, campaignID, reason); err != nil {
			slog.Warn("campaign finish failed", "campaign", campaignID, "err", err)
		}
		if _, err := m.tasks.RefreshStats(ctx, campaignID); err != nil {
			slog.Warn("campaign refresh stats failed", "campaign", campaignID, "err", err)
		}
		slog.Info("campaign finished", "campaign", campaignID, "reason", reason,
			"dialed", st.Dialed, "success", st.Success, "failure", st.Failure)
	})
}

// =============================================================================
// 分发器：定时启动 + 崩溃恢复
// =============================================================================

// RunDispatcher 每 15s 扫一次：到点的 scheduled 自动启动；running 但内存无实例则恢复
func (m *CampaignManager) RunDispatcher(ctx context.Context) {
	ticker := time.NewTicker(15 * time.Second)
	defer ticker.Stop()
	m.dispatchOnce(ctx)
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			m.dispatchOnce(ctx)
		}
	}
}

func (m *CampaignManager) dispatchOnce(ctx context.Context) {
	if m.sched == nil {
		return
	}
	if due, err := m.tasks.ListDueScheduled(ctx); err == nil {
		for i := range due {
			t := due[i]
			if m.sched.IsRunning(t.CampaignID) {
				continue
			}
			if _, lerr := m.Launch(ctx, t.TenantID, t.CampaignID); lerr != nil {
				if errors.Is(lerr, errStartDateNotReached) {
					continue // 未到起始日：保持 scheduled，等下一次扫描
				}
				slog.Warn("campaign auto-start failed", "campaign", t.CampaignID, "err", lerr)
				_ = m.tasks.SetStatus(ctx, t.TenantID, t.CampaignID, "failed")
				continue
			}
			slog.Info("campaign auto-started", "campaign", t.CampaignID, "name", t.Name)
		}
	} else {
		slog.Warn("scan due campaigns failed", "err", err)
	}

	running, err := m.tasks.ListRunning(ctx)
	if err != nil {
		slog.Warn("scan running campaigns failed", "err", err)
		return
	}
	for i := range running {
		t := running[i]
		if m.sched.IsRunning(t.CampaignID) {
			continue
		}
		if _, lerr := m.recoverLaunch(ctx, t.TenantID, t.CampaignID); lerr != nil {
			if errors.Is(lerr, errStartDateNotReached) {
				continue
			}
			// 连续 5 次失败 → 置 failed，避免每 15s 重试风暴
			m.failMu.Lock()
			m.fails[t.CampaignID]++
			n := m.fails[t.CampaignID]
			m.failMu.Unlock()
			slog.Warn("campaign resume failed", "campaign", t.CampaignID, "attempt", n, "err", lerr)
			if n >= 5 {
				_ = m.tasks.SetStatus(ctx, t.TenantID, t.CampaignID, "failed")
			}
			continue
		}
		m.clearFails(t.CampaignID)
		slog.Info("campaign resumed", "campaign", t.CampaignID, "name", t.Name)
	}
}

func (m *CampaignManager) clearFails(campaignID string) {
	m.failMu.Lock()
	delete(m.fails, campaignID)
	m.failMu.Unlock()
}

// =============================================================================
// Launcher
// =============================================================================

// errStartDateNotReached 未到 start_date：任务保持 scheduled，不启动拨号循环
var errStartDateNotReached = errors.New("未到任务起始日期，已保持定时状态")

// quotaExceededError 平台级并发配额不足（返回 400 + available/requested）
type quotaExceededError struct {
	Available int
	Requested int
}

func (e *quotaExceededError) Error() string {
	return fmt.Sprintf("全局并发不足：当前剩余 %d 路，本任务需要 %d 路。请先暂停其他任务或调小并发数", e.Available, e.Requested)
}

// Launch 读 DB 行 → 构建运行配置 → 启动调度循环
//
// 启动前置校验（任一不通过即返回原因，前端弹窗原文展示）：
//  1. 话术模板存在且已发布
//  2. 线路组存在且启用
//  3. 号码池有待拨号码
//  4. end_date 不早于 start_date
//  5. 全局并发配额够用（Σ running 配额 + 本任务 ≤ PLATFORM_MAX_CONCURRENT）
//  6. start_date 晚于今天 → 只置 scheduled，不启动循环
func (m *CampaignManager) Launch(ctx context.Context, tenantID, campaignID string) (*pg.CampaignTask, error) {
	if m.sched == nil {
		return nil, errors.New("调度器未初始化")
	}
	t, err := m.tasks.GetTask(ctx, tenantID, campaignID)
	if err != nil {
		return nil, err
	}
	if err := m.validateStart(ctx, t); err != nil {
		return nil, err
	}
	return m.startLoop(ctx, tenantID, t)
}

// recoverLaunch 进程重启后的调度恢复：任务本就已分配配额、号码池可能刚好拨空，
// 因此跳过「待拨数量 / 全局配额」这两项启动校验，其余照旧。
func (m *CampaignManager) recoverLaunch(ctx context.Context, tenantID, campaignID string) (*pg.CampaignTask, error) {
	if m.sched == nil {
		return nil, errors.New("调度器未初始化")
	}
	t, err := m.tasks.GetTask(ctx, tenantID, campaignID)
	if err != nil {
		return nil, err
	}
	if t.FlowTemplateID <= 0 {
		return nil, errors.New("任务未配话术模板")
	}
	return m.startLoop(ctx, tenantID, t)
}

// startLoop 挂载调度循环并把状态推进到 running（未到起始日则停在 scheduled）
func (m *CampaignManager) startLoop(ctx context.Context, tenantID string, t *pg.CampaignTask) (*pg.CampaignTask, error) {
	campaignID := t.CampaignID
	if _, cerr := m.nsbcClient(); cerr != nil {
		return nil, cerr
	}
	// 起始日在未来：状态停在 scheduled，由分发器到点再启动
	if t.StartDate != "" && todayStr() < t.StartDate {
		if err := m.tasks.SetStatus(ctx, tenantID, campaignID, "scheduled"); err != nil {
			return nil, err
		}
		return t, errStartDateNotReached
	}

	cfg := m.buildConfig(ctx, t)
	// 注意：调度循环必须用长生命周期 ctx。传入 HTTP 请求 ctx 会在 handler 返回后
	// 被 gin 取消，导致 runLoop 立刻退出（表现为「启动了但一个号都不拨」）。
	if err := m.sched.Start(context.Background(), cfg); err != nil && !errors.Is(err, campaign.ErrAlreadyRunning) {
		return nil, err
	}
	if err := m.tasks.SetStatus(ctx, tenantID, campaignID, "running"); err != nil {
		return nil, err
	}
	if _, err := m.tasks.RefreshStats(ctx, campaignID); err != nil {
		slog.Warn("refresh stats after launch failed", "campaign", campaignID, "err", err)
	}
	m.clearFails(campaignID)
	return t, nil
}

// todayStr 本地日期 YYYY-MM-DD
func todayStr() string { return time.Now().Format("2006-01-02") }

// validateStart 启动前置校验（防错：模板未发布 / 无线路组 / 空号码池 / 日期倒挂 / 配额不足）
func (m *CampaignManager) validateStart(ctx context.Context, t *pg.CampaignTask) error {
	if t.FlowTemplateID <= 0 {
		return errors.New("请先在向导里选择话术模板")
	}
	var tplStatus string
	err := m.pool.QueryRow(ctx,
		`SELECT COALESCE(status, '') FROM flow_templates WHERE tenant_id = $1 AND template_id = $2`,
		t.TenantID, t.FlowTemplateID).Scan(&tplStatus)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return errors.New("话术模板不存在或不属于本租户")
		}
		return fmt.Errorf("校验话术模板失败: %w", err)
	}
	if tplStatus != "published" {
		return fmt.Errorf("话术模板尚未发布（当前状态 %s），请先到「话术编排」发布后再启动", tplStatus)
	}

	if strings.TrimSpace(t.LineGroup) == "" {
		return errors.New("请先选择线路组（线路组决定外呼走哪条 SIP 线路）")
	}
	var lineEnabled bool
	err = m.pool.QueryRow(ctx,
		`SELECT COALESCE(enabled, TRUE) FROM line_groups WHERE tenant_id = $1 AND group_id = $2`,
		t.TenantID, t.LineGroup).Scan(&lineEnabled)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return errors.New("线路组不存在或不属于本租户")
		}
		return fmt.Errorf("校验线路组失败: %w", err)
	}
	if !lineEnabled {
		return errors.New("该线路组已停用，请启用后再启动任务")
	}

	if t.PoolPending <= 0 {
		if t.PoolTotal <= 0 {
			return errors.New("号码池为空，请先导入号码")
		}
		return errors.New("号码池没有待拨号码（已全部拨完），请先在详情里重置号码池")
	}

	if t.StartDate != "" && t.EndDate != "" && t.EndDate < t.StartDate {
		return errors.New("结束日期不能早于起始日期")
	}

	// 全局配额：已申请（不含自己）+ 本任务 ≤ 平台上限
	reserved, qerr := m.tasks.ReservedQuota(ctx, t.TenantID, t.CampaignID)
	if qerr != nil {
		return qerr
	}
	available := m.sched.PlatformMax() - reserved
	if t.ConcurrentLimit > available {
		return &quotaExceededError{Available: maxInt(available, 0), Requested: t.ConcurrentLimit}
	}
	return nil
}

func maxInt(a, b int) int {
	if a > b {
		return a
	}
	return b
}

// taskToConfig DB 行 → 调度配置
func taskToConfig(t *pg.CampaignTask) *campaign.CampaignConfig {
	return &campaign.CampaignConfig{
		CampaignID:      t.CampaignID,
		TenantID:        t.TenantID,
		Name:            t.Name,
		ScenarioID:      t.ScenarioID,
		FlowTemplateID:  t.FlowTemplateID,
		LineGroup:       t.LineGroup,
		ConcurrentLimit: t.ConcurrentLimit,
		CallerID:        t.CallerID,
		Status:          "running",
		TimeWindows:     t.TimeWindows,
		TimeWindowStart: t.TimeWindowStart,
		TimeWindowEnd:   t.TimeWindowEnd,
		StartDate:       t.StartDate,
		EndDate:         t.EndDate,
		DNCEnabled:      t.DNCEnabled,
		RetryPolicy: campaign.RetryPolicy{
			MaxAttempts:  t.RetryMaxAttempts,
			IntervalsMin: parseRetryIntervals(t.RetryIntervalsMin),
		},
		DedupDays: t.DedupDays,
		CallerIDs: t.CallerIDPool,
	}
}

// buildConfig DB 行 + 租户频次策略 → 调度配置
func (m *CampaignManager) buildConfig(ctx context.Context, t *pg.CampaignTask) *campaign.CampaignConfig {
	cfg := taskToConfig(t)
	cfg.Policy = campaign.DialPolicy{
		DedupDays:  t.DedupDays,
		DailyLimit: m.effectiveDailyLimit(ctx, t.TenantID, t.DailyCallLimit),
	}
	return cfg
}

// effectiveDailyLimit 单号码每日上限：任务显式配置 > 租户频次策略（网页配置） > 环境变量 > 1
func (m *CampaignManager) effectiveDailyLimit(ctx context.Context, tenantID string, taskLimit *int) int {
	if taskLimit != nil && *taskLimit >= 0 {
		return *taskLimit
	}
	if m.policy != nil {
		if p, err := m.policy.Get(ctx, tenantID); err == nil && p != nil {
			return p.DailyCallLimit
		}
	}
	v := strings.TrimSpace(os.Getenv("AI_DAILY_CALL_LIMIT"))
	if v == "" {
		return 1
	}
	n, err := strconv.Atoi(v)
	if err != nil || n < 0 || n > 50 {
		return 1
	}
	return n
}

// parseRetryIntervals "5,30,120" → []int
func parseRetryIntervals(s string) []int {
	out := []int{}
	for _, part := range strings.Split(s, ",") {
		part = strings.TrimSpace(part)
		if part == "" {
			continue
		}
		if v, err := strconv.Atoi(part); err == nil && v > 0 && v <= 24*60 {
			out = append(out, v)
		}
	}
	if len(out) == 0 {
		return []int{5, 30, 120}
	}
	return out
}

// nsbcClient 懒加载并缓存 NSBC 客户端（共用连接池，50 并发不炸 TIME_WAIT）
func (m *CampaignManager) nsbcClient() (*nsbc.Client, error) {
	m.nsbcMu.Lock()
	defer m.nsbcMu.Unlock()
	if m.nsbc != nil {
		return m.nsbc, nil
	}
	c, err := newNsbcClient()
	if err != nil {
		return nil, fmt.Errorf("外呼需要 NSBC 凭据: %w", err)
	}
	m.nsbc = c
	return c, nil
}

// dialFn 调度器注入的外呼函数
// 注意：需要在 NewCampaignRoutes 之前构造好；这里通过闭包延迟取客户端。
// 出局 route_group 优先用线路组映射（PickRouteGroup），未命中再退回环境变量。
func (m *CampaignManager) dialFn(ctx context.Context, cfg *campaign.CampaignConfig, rec *campaign.NumberRecord) (string, error) {
	client, err := m.nsbcClient()
	if err != nil {
		return "", err
	}
	routeGroup := ""
	if m.lineMgr != nil {
		if rg, rerr := m.lineMgr.PickRouteGroup(rec.Phone, cfg.LineGroup); rerr == nil {
			routeGroup = rg
		} else if strings.TrimSpace(cfg.LineGroup) != "" {
			// 指定了线路组却解析不到 route_group：值得告警；未指定时按号段兜底，仅调试日志
			slog.Warn("pick route group failed", "phone", rec.Phone, "line_group", cfg.LineGroup, "err", rerr)
		} else {
			slog.Debug("pick route group skipped", "phone", rec.Phone, "err", rerr)
		}
	}
	callURL, err := buildOutboundCallURL(cfg, rec.Phone, routeGroup, rec.CallerID)
	if err != nil {
		return "", err
	}
	callID, err := client.Originate(ctx, callURL)
	if err != nil {
		return "", fmt.Errorf("originate %s: %w", rec.Phone, err)
	}
	if callID != "" {
		rec.LastResult = "call_id=" + callID
	}
	return callID, nil
}

// buildOutboundCallURL 拼 NSBC call_url：
//
//	{origination_caller_id_number=<caller>}[<route_group>/]user/<phone> &ai
//
// route_group 由线路组映射（PickRouteGroup）给出，为空时退回 AI_OUTBOUND_ROUTE_GROUP；
// 尾随 app 由 AI_OUTBOUND_APP 覆盖（默认 &ai：被叫接通后 C 侧把通话挂到 AI 会话；
// 也可用 &ai(<backend>) 指定后端，或 &park 只外呼不进 AI）。
// 约束（nsbc-web valid_originate_url）：≤512 可打印字符、最多一个空格且尾段以 '&' 开头。
// callerID 为空时用任务级 CallerID（号码池轮换由调度器按 rec.CallerID 传入）。
func buildOutboundCallURL(cfg *campaign.CampaignConfig, phone, routeGroup, callerID string) (string, error) {
	phone = normalizePhone(phone)
	if !isPhoneLike(phone) {
		return "", fmt.Errorf("非法号码 %q", phone)
	}
	app := strings.TrimSpace(os.Getenv("AI_OUTBOUND_APP"))
	if app == "" {
		app = "&ai"
	}
	if !strings.HasPrefix(app, "&") {
		app = "&" + app
	}
	if strings.ContainsAny(app, " \t") {
		return "", fmt.Errorf("AI_OUTBOUND_APP 不能包含空白：%q", app)
	}
	if strings.TrimSpace(callerID) == "" {
		callerID = cfg.CallerID
	}
	prefix := ""
	if caller := normalizePhone(callerID); caller != "" && isPhoneLike(caller) {
		prefix = "{origination_caller_id_number=" + caller + "}"
	}
	routePrefix := ""
	if rg := strings.Trim(strings.TrimSpace(routeGroup), "/"); rg != "" {
		routePrefix = rg + "/"
	} else if rg := strings.TrimSpace(os.Getenv("AI_OUTBOUND_ROUTE_GROUP")); rg != "" {
		routePrefix = strings.Trim(rg, "/") + "/"
	}
	callURL := prefix + routePrefix + "user/" + phone + " " + app
	if len(callURL) > 500 {
		return "", errors.New("call_url 超长（>500）")
	}
	return callURL, nil
}

// =============================================================================
// Handlers — 选项 / 列表 / 详情
// =============================================================================

func (m *CampaignManager) handleOptions(c *gin.Context) {
	ctx := c.Request.Context()
	tenantID := c.Param("tenant_id")

	type tplOption struct {
		TemplateID int64  `json:"template_id"`
		Name       string `json:"name"`
		Status     string `json:"status"`
		NodeCount  int64  `json:"node_count"`
	}
	var templates []tplOption
	if res, err := pg.NewFlowRepo(m.pool).ListTemplates(ctx, tenantID, "", 1, 200); err == nil {
		for _, t := range res.Items {
			templates = append(templates, tplOption{t.TemplateID, t.Name, t.Status, t.NodeCount})
		}
	} else {
		slog.Warn("list flow templates failed", "err", err)
	}

	type namedOption struct {
		ID    string `json:"id"`
		Name  string `json:"name"`
		Total int64  `json:"total,omitempty"`
		Ready int64  `json:"ready,omitempty"`
	}
	lineGroups := []namedOption{}
	rows, err := m.pool.Query(ctx, `SELECT group_id, name FROM line_groups WHERE tenant_id = $1 ORDER BY name`, tenantID)
	if err == nil {
		for rows.Next() {
			var o namedOption
			if rows.Scan(&o.ID, &o.Name) == nil {
				lineGroups = append(lineGroups, o)
			}
		}
		rows.Close()
	}

	numberGroups := []namedOption{}
	grpRepo := pg.NewNumberGroupRepo(m.pool)
	if groups, gerr := grpRepo.List(ctx, tenantID); gerr == nil {
		for _, g := range groups {
			numberGroups = append(numberGroups, namedOption{ID: g.GroupID, Name: g.Name, Total: g.Total, Ready: g.Pending})
		}
	}

	c.JSON(http.StatusOK, gin.H{
		"templates":     templates,
		"line_groups":   lineGroups,
		"number_groups": numberGroups,
		"outbound_app":  defaultOutboundApp(),
		"concurrency":   m.quotaSnapshot(ctx, tenantID),
	})
}

// quotaSnapshot 并发配额快照（向导里提示「剩余可用路数」）
func (m *CampaignManager) quotaSnapshot(ctx context.Context, tenantID string) gin.H {
	if m.sched == nil {
		return gin.H{"platform_max": 0, "reserved": 0, "inflight": 0, "available": 0}
	}
	reserved, err := m.tasks.ReservedQuota(ctx, tenantID, "")
	if err != nil {
		slog.Warn("reserved quota failed", "tenant", tenantID, "err", err)
		reserved = 0
	}
	pmax := m.sched.PlatformMax()
	return gin.H{
		"platform_max": pmax,
		"reserved":     reserved,
		"inflight":     m.sched.GlobalInflight(),
		"available":    maxInt(pmax-reserved, 0),
	}
}

func defaultOutboundApp() string {
	if v := strings.TrimSpace(os.Getenv("AI_OUTBOUND_APP")); v != "" {
		return v
	}
	return "&ai"
}

// =============================================================================
// 频次策略（租户级，网页配置）
// =============================================================================

type dialSettingsBody struct {
	DailyCallLimit   *int `json:"daily_call_limit"`
	DefaultDedupDays *int `json:"default_dedup_days"`
}

// handleGetSettings 读租户频次策略（未配置返回默认 1 次/天、不去重）
func (m *CampaignManager) handleGetSettings(c *gin.Context) {
	p, err := m.policy.Get(c.Request.Context(), c.Param("tenant_id"))
	if err != nil {
		c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
		return
	}
	c.JSON(http.StatusOK, p)
}

// handlePutSettings 保存租户频次策略；对已运行任务不追溯，重启任务后生效
func (m *CampaignManager) handlePutSettings(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	var b dialSettingsBody
	if err := c.ShouldBindJSON(&b); err != nil {
		c.JSON(http.StatusBadRequest, gin.H{"error": "参数格式错误"})
		return
	}
	p, err := m.policy.Get(c.Request.Context(), tenantID)
	if err != nil {
		c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
		return
	}
	if b.DailyCallLimit != nil {
		if *b.DailyCallLimit < 0 || *b.DailyCallLimit > 50 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "单号码每日上限需在 0-50 之间（0=不限）"})
			return
		}
		p.DailyCallLimit = *b.DailyCallLimit
	}
	if b.DefaultDedupDays != nil {
		if *b.DefaultDedupDays < 0 || *b.DefaultDedupDays > 365 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "默认去重天数需在 0-365 之间"})
			return
		}
		p.DefaultDedupDays = *b.DefaultDedupDays
	}
	if err := m.policy.Upsert(c.Request.Context(), p); err != nil {
		c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
		return
	}
	c.JSON(http.StatusOK, p)
}

// =============================================================================
// 客户库（跨任务按分类 / 关键词 / 任务查询）
// =============================================================================

func (m *CampaignManager) handleListCustomers(c *gin.Context) {
	page, _ := strconv.Atoi(c.Query("page"))
	size, _ := strconv.Atoi(c.Query("page_size"))
	res, summary, err := m.numbers.ListCustomers(c.Request.Context(), c.Param("tenant_id"),
		strings.TrimSpace(c.Query("tag")), strings.TrimSpace(c.Query("keyword")),
		strings.TrimSpace(c.Query("campaign_id")), page, size)
	if err != nil {
		c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
		return
	}
	c.JSON(http.StatusOK, gin.H{
		"items":     res.Items,
		"total":     res.Total,
		"page":      res.Page,
		"page_size": res.PageSize,
		"summary":   summary,
	})
}

func (m *CampaignManager) handleListTasks(c *gin.Context) {
	page, _ := strconv.Atoi(c.Query("page"))
	size, _ := strconv.Atoi(c.Query("page_size"))
	res, err := m.tasks.ListTasks(c.Request.Context(), c.Param("tenant_id"),
		c.Query("status"), strings.TrimSpace(c.Query("keyword")), page, size)
	if err != nil {
		c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
		return
	}
	// 叠加内存运行态（前端直接展示"实时拨打量"）
	items := make([]gin.H, 0, len(res.Items))
	for i := range res.Items {
		row := gin.H{"task": &res.Items[i]}
		if st, ok := m.sched.Stats(res.Items[i].CampaignID); ok {
			row["runtime"] = st
		}
		items = append(items, row)
	}
	c.JSON(http.StatusOK, gin.H{"items": items, "total": res.Total, "page": res.Page, "page_size": res.PageSize})
}

func (m *CampaignManager) handleGetTask(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	t, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID)
	if err != nil {
		writeCampaignErr(c, err)
		return
	}
	st, running := m.sched.Stats(campaignID)
	c.JSON(http.StatusOK, gin.H{"task": t, "runtime": st, "running": running})
}

// campaignTaskBody 向导提交体
type campaignTaskBody struct {
	Name              string                `json:"name"`
	DisplayName       string                `json:"display_name"`
	FlowTemplateID    int64                 `json:"flow_template_id"`
	LineGroup         string                `json:"line_group"`
	NumberGroupID     string                `json:"number_group_id"`
	ConcurrentLimit   int                   `json:"concurrent_limit"`
	CallerID          string                `json:"caller_id"`
	TimeWindowStart   string                `json:"time_window_start"`
	TimeWindowEnd     string                `json:"time_window_end"`
	TimeWindows       []campaign.TimeWindow `json:"time_windows"`
	VoicemailStrategy string                `json:"voicemail_strategy"`
	DNCEnabled        *bool                 `json:"dnc_enabled"`
	RetryMaxAttempts  *int                  `json:"retry_max_attempts"`
	RetryIntervalsMin string                `json:"retry_intervals_min"`
	DedupDays         int                   `json:"dedup_days"`
	DailyCallLimit    *int                  `json:"daily_call_limit"`
	DNCOnRefuse       *bool                 `json:"dnc_on_refuse"`
	CallerIDPool      []string              `json:"caller_id_pool"`
	ScheduledAt       *string               `json:"scheduled_at"`
	// 整体区间（YYYY-MM-DD，留空 = 不限）
	StartDate      string `json:"start_date"`
	EndDate        string `json:"end_date"`
	ImportGroupNow bool   `json:"import_group_now"`
}

func (b *campaignTaskBody) apply(t *pg.CampaignTask) error {
	if strings.TrimSpace(b.Name) == "" {
		return errors.New("任务名称必填")
	}
	if b.ConcurrentLimit > 2000 {
		return errors.New("并发上限不能超过 2000")
	}
	if _, _, ok := parseWindowPair(b.TimeWindowStart, b.TimeWindowEnd); !ok {
		return errors.New("时间窗格式应为 HH:MM，且开始/结束需成对填写")
	}
	startDate, err := normalizeDate(b.StartDate)
	if err != nil {
		return fmt.Errorf("起始日期格式应为 YYYY-MM-DD: %w", err)
	}
	endDate, err := normalizeDate(b.EndDate)
	if err != nil {
		return fmt.Errorf("结束日期格式应为 YYYY-MM-DD: %w", err)
	}
	if startDate != "" && endDate != "" && endDate < startDate {
		return errors.New("结束日期不能早于起始日期")
	}
	t.StartDate, t.EndDate = startDate, endDate
	t.Name = strings.TrimSpace(b.Name)
	t.DisplayName = strings.TrimSpace(b.DisplayName)
	if t.DisplayName == "" {
		t.DisplayName = t.Name
	}
	t.FlowTemplateID = b.FlowTemplateID
	t.LineGroup = strings.TrimSpace(b.LineGroup)
	t.NumberGroupID = strings.TrimSpace(b.NumberGroupID)
	t.ConcurrentLimit = b.ConcurrentLimit
	if t.ConcurrentLimit <= 0 {
		t.ConcurrentLimit = 10
	}
	t.CallerID = normalizePhone(b.CallerID)
	pool, perr := normalizeCallerPool(b.CallerIDPool)
	if perr != nil {
		return perr
	}
	t.CallerIDPool = pool
	if b.DedupDays < 0 || b.DedupDays > 365 {
		return errors.New("频次控制天数需在 0-365 之间")
	}
	t.DedupDays = b.DedupDays
	if b.DailyCallLimit != nil {
		if *b.DailyCallLimit < 0 || *b.DailyCallLimit > 50 {
			return errors.New("单号码每日呼叫上限需在 0-50 之间（0=不限）")
		}
		t.DailyCallLimit = b.DailyCallLimit
	}
	t.DNCOnRefuse = true
	if b.DNCOnRefuse != nil {
		t.DNCOnRefuse = *b.DNCOnRefuse
	}
	t.TimeWindowStart = strings.TrimSpace(b.TimeWindowStart)
	t.TimeWindowEnd = strings.TrimSpace(b.TimeWindowEnd)
	wins, werr := normalizeTimeWindows(b.TimeWindows)
	if werr != nil {
		return werr
	}
	t.TimeWindows = wins
	t.VoicemailStrategy = b.VoicemailStrategy
	t.DNCEnabled = true
	if b.DNCEnabled != nil {
		t.DNCEnabled = *b.DNCEnabled
	}
	t.RetryMaxAttempts = 3
	if b.RetryMaxAttempts != nil {
		t.RetryMaxAttempts = *b.RetryMaxAttempts
	}
	if b.RetryMaxAttempts != nil && *b.RetryMaxAttempts < 0 {
		return errors.New("重试次数不能为负")
	}
	t.RetryIntervalsMin = strings.TrimSpace(b.RetryIntervalsMin)
	if t.RetryIntervalsMin == "" {
		t.RetryIntervalsMin = "5,30,120"
	}
	if b.ScheduledAt != nil && strings.TrimSpace(*b.ScheduledAt) != "" {
		at, err := parseTimeAny(*b.ScheduledAt)
		if err != nil {
			return fmt.Errorf("定时启动时间解析失败: %w", err)
		}
		t.ScheduledAt = at
	} else {
		t.ScheduledAt = nil
	}
	return nil
}

// parseWindowPair 校验 HH:MM 成对填写
func parseWindowPair(start, end string) (int, int, bool) {
	start, end = strings.TrimSpace(start), strings.TrimSpace(end)
	if start == "" && end == "" {
		return 0, 0, true
	}
	if start == "" || end == "" {
		return 0, 0, false
	}
	ok1 := validHHMM(start)
	ok2 := validHHMM(end)
	return 0, 0, ok1 && ok2
}

// normalizeTimeWindows 清洗多时段作息：空行忽略，成对校验 HH:MM；段间即休息时间
func normalizeTimeWindows(in []campaign.TimeWindow) ([]campaign.TimeWindow, error) {
	out := make([]campaign.TimeWindow, 0, len(in))
	for _, w := range in {
		start, end := strings.TrimSpace(w.Start), strings.TrimSpace(w.End)
		if start == "" && end == "" {
			continue
		}
		if !validHHMM(start) || !validHHMM(end) {
			return nil, fmt.Errorf("时段格式应为 HH:MM（收到 %q-%q）", w.Start, w.End)
		}
		if start == end {
			return nil, fmt.Errorf("时段开始与结束不能相同（%s）", start)
		}
		out = append(out, campaign.TimeWindow{Start: start, End: end})
	}
	if len(out) > 8 {
		return nil, errors.New("最多支持 8 个时段")
	}
	return out, nil
}

// normalizeCallerPool 主叫号码池：去空、规范化、去重（最多 20 个，轮换使用）
func normalizeCallerPool(in []string) ([]string, error) {
	out := make([]string, 0, len(in))
	seen := make(map[string]bool, len(in))
	for _, raw := range in {
		p := normalizePhone(raw)
		if p == "" {
			continue
		}
		if !isPhoneLike(p) {
			return nil, fmt.Errorf("主叫号码池含非法号码 %q", raw)
		}
		if seen[p] {
			continue
		}
		seen[p] = true
		out = append(out, p)
	}
	if len(out) > 20 {
		return nil, errors.New("主叫号码池最多 20 个号码")
	}
	return out, nil
}

func validHHMM(s string) bool {
	parts := strings.SplitN(s, ":", 2)
	if len(parts) != 2 {
		return false
	}
	h, err1 := strconv.Atoi(strings.TrimSpace(parts[0]))
	m, err2 := strconv.Atoi(strings.TrimSpace(parts[1]))
	return err1 == nil && err2 == nil && h >= 0 && h <= 23 && m >= 0 && m <= 59
}

// normalizeDate 校验并规范化日期（YYYY-MM-DD；留空 = 不限）
func normalizeDate(s string) (string, error) {
	s = strings.TrimSpace(s)
	if s == "" {
		return "", nil
	}
	// 兼容前端 RangePicker 带时间的 ISO 串
	if len(s) > 10 && (s[10] == 'T' || s[10] == ' ') {
		s = s[:10]
	}
	d, err := time.ParseInLocation("2006-01-02", s, time.Local)
	if err != nil {
		return "", err
	}
	return d.Format("2006-01-02"), nil
}

// parseTimeAny 兼容 RFC3339 与浏览器 datetime-local（2006-01-02T15:04）
func parseTimeAny(s string) (*time.Time, error) {
	s = strings.TrimSpace(s)
	layouts := []string{time.RFC3339, "2006-01-02T15:04:05", "2006-01-02T15:04", "2006-01-02 15:04:05", "2006-01-02 15:04"}
	for _, l := range layouts {
		if t, err := time.ParseInLocation(l, s, time.Local); err == nil {
			return &t, nil
		}
	}
	return nil, fmt.Errorf("不支持的时间格式 %q", s)
}

func (m *CampaignManager) handleCreateTask(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	var body campaignTaskBody
	if err := c.ShouldBindJSON(&body); err != nil {
		c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
		return
	}
	t := &pg.CampaignTask{TenantID: tenantID, Status: "draft", Priority: 100}
	if err := body.apply(t); err != nil {
		c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
		return
	}
	// 话术模板必须存在且属于本租户
	if t.FlowTemplateID > 0 {
		if _, err := pg.NewFlowRepo(m.pool).LoadTree(c.Request.Context(), tenantID, t.FlowTemplateID); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "话术模板不存在或不属于本租户"})
			return
		}
	}
	t.CampaignID = fmt.Sprintf("cmp_%d", time.Now().UnixNano())
	if err := m.tasks.CreateTask(c.Request.Context(), t); err != nil {
		c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
		return
	}

	imported, skipped := 0, 0
	importErr := ""
	if body.ImportGroupNow && t.NumberGroupID != "" {
		var ierr error
		imported, skipped, ierr = m.numbers.ImportFromGroup(c.Request.Context(), t.CampaignID, t.NumberGroupID)
		if ierr != nil {
			// 任务已创建，导入失败不回滚，把原因回给前端（用户可再点「从号码组导入」重试）
			slog.Warn("import group after create failed", "campaign", t.CampaignID, "err", ierr)
			importErr = ierr.Error()
		}
	}
	stats, _ := m.tasks.RefreshStats(c.Request.Context(), t.CampaignID)
	saved, _ := m.tasks.GetTask(c.Request.Context(), tenantID, t.CampaignID)
	c.JSON(http.StatusOK, gin.H{
		"task":         saved,
		"imported":     imported,
		"skipped":      skipped,
		"import_error": importErr,
		"pool":         stats,
		"campaign_id":  t.CampaignID,
	})
}

func (m *CampaignManager) handleUpdateTask(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	cur, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID)
	if err != nil {
		writeCampaignErr(c, err)
		return
	}
	var body campaignTaskBody
	if err := c.ShouldBindJSON(&body); err != nil {
		c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json: " + err.Error()})
		return
	}
	if err := body.apply(cur); err != nil {
		c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
		return
	}
	if cur.FlowTemplateID > 0 {
		if _, err := pg.NewFlowRepo(m.pool).LoadTree(c.Request.Context(), tenantID, cur.FlowTemplateID); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": "话术模板不存在或不属于本租户"})
			return
		}
	}
	// 运行中改并发上限：重新校验全局配额，避免通过编辑绕过启动校验
	if cur.Status == "running" {
		reserved, qerr := m.tasks.ReservedQuota(c.Request.Context(), tenantID, campaignID)
		if qerr != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": qerr.Error()})
			return
		}
		if available := m.sched.PlatformMax() - reserved; cur.ConcurrentLimit > available {
			c.JSON(http.StatusBadRequest, gin.H{
				"error":     (&quotaExceededError{Available: maxInt(available, 0), Requested: cur.ConcurrentLimit}).Error(),
				"available": maxInt(available, 0),
				"requested": cur.ConcurrentLimit,
			})
			return
		}
	}
	if err := m.tasks.UpdateTask(c.Request.Context(), cur); err != nil {
		writeCampaignErr(c, err)
		return
	}
	// 运行时配置热更新（并发/时间窗改动立即生效）
	if m.sched.IsRunning(campaignID) {
		_ = m.sched.Start(c.Request.Context(), m.buildConfig(c.Request.Context(), cur)) // 幂等：已存在则覆盖配置
	}
	saved, _ := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID)
	c.JSON(http.StatusOK, gin.H{"task": saved})
}

func (m *CampaignManager) handleDeleteTask(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	if t, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID); err == nil {
		if t.Status == "running" {
			c.JSON(http.StatusConflict, gin.H{"error": "任务运行中，请先停止后再删除"})
			return
		}
	} else {
		writeCampaignErr(c, err)
		return
	}
	m.sched.StopAndRemove(campaignID)
	if err := m.tasks.DeleteTask(c.Request.Context(), tenantID, campaignID); err != nil {
		writeCampaignErr(c, err)
		return
	}
	c.JSON(http.StatusOK, gin.H{"status": "deleted", "campaign_id": campaignID})
}

// =============================================================================
// Handlers — 号码池
// =============================================================================

func (m *CampaignManager) handleImportGroup(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	var body struct {
		GroupID string `json:"group_id"`
	}
	if err := c.ShouldBindJSON(&body); err != nil {
		c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json"})
		return
	}
	if _, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID); err != nil {
		writeCampaignErr(c, err)
		return
	}
	if strings.TrimSpace(body.GroupID) == "" {
		c.JSON(http.StatusBadRequest, gin.H{"error": "group_id 必填"})
		return
	}
	// 校验号码组归属本租户
	if _, err := pg.NewNumberGroupRepo(m.pool).Get(c.Request.Context(), tenantID, body.GroupID); err != nil {
		c.JSON(http.StatusBadRequest, gin.H{"error": "号码组不存在或不属于本租户"})
		return
	}
	inserted, skipped, err := m.numbers.ImportFromGroup(c.Request.Context(), campaignID, body.GroupID)
	if err != nil {
		c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
		return
	}
	_, _ = m.pool.Exec(c.Request.Context(), `UPDATE campaigns SET number_group_id = $1 WHERE campaign_id = $2`, body.GroupID, campaignID)
	stats, _ := m.tasks.RefreshStats(c.Request.Context(), campaignID)
	c.JSON(http.StatusOK, gin.H{"imported": inserted, "skipped": skipped, "pool": stats})
}

func (m *CampaignManager) handleImportCSV(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	var body struct {
		CSV string `json:"csv"`
	}
	if err := c.ShouldBindJSON(&body); err != nil {
		c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json"})
		return
	}
	if _, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID); err != nil {
		writeCampaignErr(c, err)
		return
	}
	rows, bad := parseNumbersCSV(body.CSV)
	recs := make([]campaign.NumberRecord, 0, len(rows))
	for _, r := range rows {
		recs = append(recs, campaign.NumberRecord{Phone: r.Phone, Name: r.Name})
	}
	inserted, err := m.numbers.InsertNumbers(c.Request.Context(), campaignID, recs)
	if err != nil {
		c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
		return
	}
	stats, _ := m.tasks.RefreshStats(c.Request.Context(), campaignID)
	c.JSON(http.StatusOK, gin.H{"imported": inserted, "invalid": len(bad), "errors": head(bad, 20), "pool": stats})
}

func (m *CampaignManager) handleListNumbers(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	if _, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID); err != nil {
		writeCampaignErr(c, err)
		return
	}
	page, _ := strconv.Atoi(c.Query("page"))
	size, _ := strconv.Atoi(c.Query("page_size"))
	res, err := m.numbers.ListCampaignNumbers(c.Request.Context(), campaignID,
		c.Query("status"), strings.TrimSpace(c.Query("tag")), strings.TrimSpace(c.Query("keyword")), page, size)
	if err != nil {
		c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
		return
	}
	c.JSON(http.StatusOK, res)
}

func (m *CampaignManager) handleResetPool(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	if _, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID); err != nil {
		writeCampaignErr(c, err)
		return
	}
	n, err := m.numbers.ResetCampaignPool(c.Request.Context(), campaignID)
	if err != nil {
		c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
		return
	}
	stats, _ := m.tasks.RefreshStats(c.Request.Context(), campaignID)
	c.JSON(http.StatusOK, gin.H{"reset": n, "pool": stats})
}

// =============================================================================
// Handlers — 调度控制
// =============================================================================

// handleStart 启动任务。
// paused 状态直接复用（等价「继续」，保留本轮进度，不清零 dialed_count）；
// start_date 在未来时只置 scheduled；配额/前置校验失败返回 400 + 原因。
func (m *CampaignManager) handleStart(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	t, err := m.Launch(c.Request.Context(), tenantID, campaignID)
	if err != nil {
		if errors.Is(err, pg.ErrFlowNotFound) {
			c.JSON(http.StatusNotFound, gin.H{"error": "任务不存在"})
			return
		}
		if errors.Is(err, errStartDateNotReached) {
			c.JSON(http.StatusOK, gin.H{
				"status":  "scheduled",
				"task":    t,
				"message": "未到起始日期，任务已进入定时状态，到点自动开始拨号",
			})
			return
		}
		var qerr *quotaExceededError
		if errors.As(err, &qerr) {
			c.JSON(http.StatusBadRequest, gin.H{
				"error":     qerr.Error(),
				"available": qerr.Available,
				"requested": qerr.Requested,
			})
			return
		}
		c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
		return
	}
	st, _ := m.sched.Stats(campaignID)
	c.JSON(http.StatusOK, gin.H{"status": "running", "task": t, "runtime": st})
}

// handleResume 暂停后恢复：校验 paused → 重新挂载 runtime（号码池与计数保留）
func (m *CampaignManager) handleResume(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	t, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID)
	if err != nil {
		writeCampaignErr(c, err)
		return
	}
	if t.Status != "paused" {
		c.JSON(http.StatusBadRequest, gin.H{"error": fmt.Sprintf("只有已暂停的任务可以继续（当前状态 %s）", t.Status)})
		return
	}
	if _, lerr := m.Launch(c.Request.Context(), tenantID, campaignID); lerr != nil {
		if errors.Is(lerr, errStartDateNotReached) {
			c.JSON(http.StatusOK, gin.H{"status": "scheduled", "task": t, "message": "未到起始日期，已进入定时状态"})
			return
		}
		var qerr *quotaExceededError
		if errors.As(lerr, &qerr) {
			c.JSON(http.StatusBadRequest, gin.H{
				"error":     qerr.Error(),
				"available": qerr.Available,
				"requested": qerr.Requested,
			})
			return
		}
		c.JSON(http.StatusBadRequest, gin.H{"error": lerr.Error()})
		return
	}
	st, _ := m.sched.Stats(campaignID)
	saved, _ := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID)
	c.JSON(http.StatusOK, gin.H{"status": "running", "task": saved, "runtime": st})
}

func (m *CampaignManager) handlePause(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	if _, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID); err != nil {
		writeCampaignErr(c, err)
		return
	}
	m.sched.StopCampaign(campaignID)
	if err := m.tasks.SetStatus(c.Request.Context(), tenantID, campaignID, "paused"); err != nil {
		writeCampaignErr(c, err)
		return
	}
	_, _ = m.tasks.RefreshStats(c.Request.Context(), campaignID)
	c.JSON(http.StatusOK, gin.H{"status": "paused"})
}

func (m *CampaignManager) handleStop(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	if _, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID); err != nil {
		writeCampaignErr(c, err)
		return
	}
	// StopAndRemove 会触发 FinishHook（写 finished + stop_reason=manual + 刷新统计）
	m.sched.StopAndRemove(campaignID)
	if err := m.tasks.FinishByID(c.Request.Context(), campaignID, campaign.StopReasonManual); err != nil {
		writeCampaignErr(c, err)
		return
	}
	if err := m.tasks.SetStatus(c.Request.Context(), tenantID, campaignID, "finished"); err != nil {
		writeCampaignErr(c, err)
		return
	}
	stats, _ := m.tasks.RefreshStats(c.Request.Context(), campaignID)
	c.JSON(http.StatusOK, gin.H{"status": "finished", "pool": stats})
}

func (m *CampaignManager) handleSchedule(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	var body struct {
		ScheduledAt string `json:"scheduled_at"`
	}
	if err := c.ShouldBindJSON(&body); err != nil {
		c.JSON(http.StatusBadRequest, gin.H{"error": "invalid json"})
		return
	}
	if _, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID); err != nil {
		writeCampaignErr(c, err)
		return
	}
	var at *time.Time
	if strings.TrimSpace(body.ScheduledAt) != "" {
		parsed, err := parseTimeAny(body.ScheduledAt)
		if err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		at = parsed
	}
	if err := m.tasks.SetScheduledAt(c.Request.Context(), tenantID, campaignID, at); err != nil {
		writeCampaignErr(c, err)
		return
	}
	saved, _ := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID)
	c.JSON(http.StatusOK, gin.H{"task": saved})
}

// handleLive 实时统计：先聚合号码池（顺带回写 campaigns 计数），再读任务行，保证两者一致
func (m *CampaignManager) handleLive(c *gin.Context) {
	tenantID := c.Param("tenant_id")
	campaignID := c.Param("id")
	pool, perr := m.tasks.RefreshStats(c.Request.Context(), campaignID)
	if perr != nil {
		slog.Warn("live refresh stats failed", "campaign", campaignID, "err", perr)
	}
	t, err := m.tasks.GetTask(c.Request.Context(), tenantID, campaignID)
	if err != nil {
		writeCampaignErr(c, err)
		return
	}
	st, running := m.sched.Stats(campaignID)
	c.JSON(http.StatusOK, gin.H{
		"task":    t,
		"pool":    pool,
		"runtime": st,
		"running": running,
	})
}

// =============================================================================
// 工具
// =============================================================================

func writeCampaignErr(c *gin.Context, err error) {
	if errors.Is(err, pg.ErrFlowNotFound) {
		c.JSON(http.StatusNotFound, gin.H{"error": "任务不存在"})
		return
	}
	c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
}
