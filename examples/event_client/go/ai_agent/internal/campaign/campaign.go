// Package campaign 实现外呼调度器 — CampaignScheduler 负责批量发外呼 + 号码池 + DNC 过滤 + 重试。
//
// 一个任务 = 一个 campaignRuntime（独立 goroutine + 独立 semaphore + 独立统计）。
// 设计要点：
//   - 1s ticker 拉号，拉号由 pg 侧 UPDATE ... RETURNING 原子完成（多实例安全）
//   - 时间窗内才发外呼；窗外只空转，不消耗号码
//   - 连续 N 个 tick 拉不到号码且没有在途拨号 → 任务自然结束（finished）
//   - 统计通过 StatsSink 每 3s 上报一次，由上层决定落库方式（避免 campaign 依赖 pg）
package campaign

import (
	"context"
	"errors"
	"fmt"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

// ErrAlreadyRunning 同任务重复启动（幂等：调用方可当作成功处理）
var ErrAlreadyRunning = errors.New("campaign already running")

// idleFinishTicks 连续多少个 tick 无号可拨 → 判定任务结束
const idleFinishTicks = 3

// =============================================================================
// Data Structures
// =============================================================================

// RetryPolicy 重试策略
type RetryPolicy struct {
	MaxAttempts  int   `json:"max_attempts"`  // 0 = 不重试
	IntervalsMin []int `json:"intervals_min"` // [5,30,120] 第 n 次重试的间隔（分钟）
}

// CampaignConfig 任务运行配置（由 admin 层从 DB 行构建）
type CampaignConfig struct {
	CampaignID      string `json:"campaign_id"`
	TenantID        string `json:"tenant_id"`
	Name            string `json:"name"`
	ScenarioID      string `json:"scenario_id"`
	FlowTemplateID  int64  `json:"flow_template_id"`
	LineGroup       string `json:"line_group"`
	ConcurrentLimit int    `json:"concurrent_limit"`
	CallerID        string `json:"caller_id"`
	Status          string `json:"status"` // draft|scheduled|running|paused|finished|failed
	// 时间窗（本地时间 HH:MM；任一为空 = 不限时段）
	TimeWindowStart string      `json:"time_window_start"`
	TimeWindowEnd   string      `json:"time_window_end"`
	DNCEnabled      bool        `json:"dnc_enabled"`
	RetryPolicy     RetryPolicy `json:"retry_policy"`
}

// NumberRecord 号码池中的一行
type NumberRecord struct {
	RecordID   int64  `json:"record_id"`
	CampaignID string `json:"campaign_id"`
	Phone      string `json:"phone"`
	Name       string `json:"name"`
	Status     string `json:"status"` // pending|dialing|connected|failed|completed|dnc
	Attempt    int    `json:"attempt"`
	LastResult string `json:"last_result"`
}

// Stats 运行态统计快照
type Stats struct {
	CampaignID string    `json:"campaign_id"`
	Status     string    `json:"status"`
	Dialed     int64     `json:"dialed"`
	Connected  int64     `json:"connected"`
	Success    int64     `json:"success"`
	Failure    int64     `json:"failure"`
	InFlight   int64     `json:"in_flight"`
	Concurrent int       `json:"concurrent"`
	StartedAt  time.Time `json:"started_at"`
	LastError  string    `json:"last_error,omitempty"`
}

// LineGroupAcquirer 线路组接口（避免循环依赖；当前 admin 层传 nil）
type LineGroupAcquirer interface {
	Acquire(ctx context.Context, groupName string) (func(), bool)
	PickRouteGroup(phone, scenarioLineGroup string) (string, error)
}

// DialFn 单号码外呼函数（admin 层注入 → POST /ext/v1/originate）
type DialFn func(ctx context.Context, campaign *CampaignConfig, record *NumberRecord) error

// StatsSink 统计上报（每 3s 一次 + 结束时一次）
type StatsSink func(stats Stats)

// FinishHook 任务自然结束/被停止时回调（落库 finished + 刷新统计）
type FinishHook func(campaignID string, stats Stats)

// NumberSource 号码池接口（pg.NumberRepo 实现）
type NumberSource interface {
	// FetchPending 原子取出并置为 dialing（SELECT ... FOR UPDATE SKIP LOCKED）
	FetchPending(ctx context.Context, campaignID string, limit int) ([]NumberRecord, error)
	// MarkResult 标记最终结果（success/failed）
	MarkResult(ctx context.Context, recordID int64, status, result string) error
	// ScheduleRetry 未达重试上限：退回 pending 并设置下次拨号时间
	ScheduleRetry(ctx context.Context, recordID int64, attempt int, nextDialAt time.Time) error
	// MarkDNC 命中 DNC 名单
	MarkDNC(ctx context.Context, recordIDs []int64) error
}

// DNCNumberSource DNC 号码查询接口（pg.DNCRepo 实现）
type DNCNumberSource interface {
	IsDNC(ctx context.Context, tenantID, phone string) (bool, error)
}

// =============================================================================
// CampaignScheduler — 进程内单例，管理所有任务的 runtime
// =============================================================================

type CampaignScheduler struct {
	tenantID string
	lineMgr  LineGroupAcquirer
	dialFn   DialFn
	numbers  NumberSource
	dnc      DNCNumberSource

	sink   StatsSink
	onDone FinishHook

	mu     sync.Mutex
	active map[string]*campaignRuntime
}

type campaignRuntime struct {
	cfg     *CampaignConfig
	sem     chan struct{}
	cancel  context.CancelFunc
	started time.Time

	mu      sync.Mutex
	running bool
	lastErr string
	idle    int

	dialed    atomic.Int64
	connected atomic.Int64
	success   atomic.Int64
	failure   atomic.Int64
	inFlight  atomic.Int64
}

func NewCampaignScheduler(
	tenantID string,
	lineMgr LineGroupAcquirer,
	dialFn DialFn,
	numbers NumberSource,
	dnc DNCNumberSource,
) *CampaignScheduler {
	return &CampaignScheduler{
		tenantID: tenantID,
		lineMgr:  lineMgr,
		dialFn:   dialFn,
		numbers:  numbers,
		dnc:      dnc,
		active:   make(map[string]*campaignRuntime),
	}
}

// SetStatsSink 注册统计上报回调（运行中每 3s 一次）
func (s *CampaignScheduler) SetStatsSink(fn StatsSink) { s.sink = fn }

// SetFinishHook 注册结束回调（自然结束 / 被停止 / 启动失败）
func (s *CampaignScheduler) SetFinishHook(fn FinishHook) { s.onDone = fn }

// =============================================================================
// Start / Stop
// =============================================================================

// Start 启动（或恢复）一个任务的拨号循环。
// 幂等：同 campaign 已在运行则直接恢复 running=true 并返回 ErrAlreadyRunning。
func (s *CampaignScheduler) Start(ctx context.Context, cfg *CampaignConfig) error {
	if cfg == nil || cfg.CampaignID == "" {
		return errors.New("campaign config invalid")
	}
	if cfg.ConcurrentLimit <= 0 {
		cfg.ConcurrentLimit = 10
	}
	if cfg.ConcurrentLimit > 500 {
		cfg.ConcurrentLimit = 500
	}
	if cfg.Status == "" {
		cfg.Status = "running"
	}

	s.mu.Lock()
	if rt, ok := s.active[cfg.CampaignID]; ok {
		rt.mu.Lock()
		rt.running = true
		rt.cfg = cfg // 恢复时以最新配置为准（并发/时间窗可能改过）
		rt.idle = 0
		rt.mu.Unlock()
		s.mu.Unlock()
		return ErrAlreadyRunning // 幂等：已在内存中，视为已恢复
	}
	rctx, cancel := context.WithCancel(ctx)
	rt := &campaignRuntime{
		cfg:     cfg,
		sem:     make(chan struct{}, cfg.ConcurrentLimit),
		cancel:  cancel,
		started: time.Now(),
		running: true,
	}
	s.active[cfg.CampaignID] = rt
	s.mu.Unlock()

	go s.runLoop(rctx, rt)
	return nil
}

// StopCampaign 暂停（保留 runtime 与统计，可再次 Start 恢复）
func (s *CampaignScheduler) StopCampaign(campaignID string) {
	s.mu.Lock()
	rt, ok := s.active[campaignID]
	s.mu.Unlock()
	if !ok {
		return
	}
	rt.mu.Lock()
	rt.running = false
	rt.mu.Unlock()
	s.report(rt)
}

// StopAndRemove 彻底停止：取消 goroutine 并移出内存（finished / 删除任务时用）
func (s *CampaignScheduler) StopAndRemove(campaignID string) {
	s.mu.Lock()
	rt, ok := s.active[campaignID]
	if ok {
		delete(s.active, campaignID)
	}
	s.mu.Unlock()
	if !ok {
		return
	}
	rt.mu.Lock()
	rt.running = false
	rt.mu.Unlock()
	if rt.cancel != nil {
		rt.cancel()
	}
	if s.onDone != nil {
		s.onDone(campaignID, rt.stats())
	}
}

// IsRunning 内存中是否有该任务的活跃循环
func (s *CampaignScheduler) IsRunning(campaignID string) bool {
	s.mu.Lock()
	rt, ok := s.active[campaignID]
	s.mu.Unlock()
	if !ok {
		return false
	}
	rt.mu.Lock()
	defer rt.mu.Unlock()
	return rt.running
}

// Stats 取某任务运行态统计
func (s *CampaignScheduler) Stats(campaignID string) (Stats, bool) {
	s.mu.Lock()
	rt, ok := s.active[campaignID]
	s.mu.Unlock()
	if !ok {
		return Stats{}, false
	}
	return rt.stats(), true
}

// ActiveCount 活跃（running=true）任务数
func (s *CampaignScheduler) ActiveCount() int {
	s.mu.Lock()
	defer s.mu.Unlock()
	n := 0
	for _, rt := range s.active {
		rt.mu.Lock()
		if rt.running {
			n++
		}
		rt.mu.Unlock()
	}
	return n
}

// ActiveCampaigns 内存中所有任务（legacy /tenants/:tid/campaigns 用）
func (s *CampaignScheduler) ActiveCampaigns() []map[string]any {
	s.mu.Lock()
	defer s.mu.Unlock()
	result := make([]map[string]any, 0, len(s.active))
	for _, rt := range s.active {
		st := rt.stats()
		result = append(result, map[string]any{
			"campaign_id": st.CampaignID,
			"name":        rt.cfg.Name,
			"status":      st.Status,
			"dialed":      st.Dialed,
			"connected":   st.Connected,
			"in_flight":   st.InFlight,
			"limit":       st.Concurrent,
			"last_error":  st.LastError,
		})
	}
	return result
}

// =============================================================================
// runLoop
// =============================================================================

func (s *CampaignScheduler) runLoop(ctx context.Context, rt *campaignRuntime) {
	ticker := time.NewTicker(time.Second)
	defer ticker.Stop()
	lastReport := time.Now()

	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
		}

		s.tick(ctx, rt)

		if time.Since(lastReport) >= 3*time.Second {
			lastReport = time.Now()
			s.report(rt)
		}
	}
}

// tick 一次调度：时间窗 → 取号 → 起拨号 goroutine → 空闲检测
func (s *CampaignScheduler) tick(ctx context.Context, rt *campaignRuntime) {
	if !rt.isRunning() {
		return
	}
	if !InTimeWindow(rt.cfg.TimeWindowStart, rt.cfg.TimeWindowEnd, time.Now()) {
		return // 窗外空转，不取号
	}
	if s.numbers == nil || s.dialFn == nil {
		return
	}

	free := cap(rt.sem) - len(rt.sem)
	if free <= 0 {
		return
	}

	recs, err := s.numbers.FetchPending(ctx, rt.cfg.CampaignID, free)
	if err != nil {
		rt.setError("fetch_pending: " + err.Error())
		return
	}
	if len(recs) == 0 {
		// 没号可拨：确认在途也清零才算「空闲」
		if rt.inFlight.Load() == 0 {
			rt.mu.Lock()
			rt.idle++
			idle := rt.idle
			rt.mu.Unlock()
			if idle >= idleFinishTicks {
				s.finish(rt)
			}
		}
		return
	}
	rt.resetIdle()

	for i := range recs {
		rec := recs[i]
		select {
		case rt.sem <- struct{}{}:
			rt.inFlight.Add(1)
			go s.dialOne(ctx, rt, &rec)
		default:
			// 槽位竞态（极少）：退回重试队列，不计失败
			_ = s.numbers.ScheduleRetry(ctx, rec.RecordID, rec.Attempt, time.Now().Add(time.Minute))
		}
	}
}

// dialOne 单号码：DNC 过滤 → 外呼 → 结果落库（失败按策略重试）
func (s *CampaignScheduler) dialOne(ctx context.Context, rt *campaignRuntime, rec *NumberRecord) {
	defer func() {
		<-rt.sem
		rt.inFlight.Add(-1)
	}()

	// --- DNC 过滤 ---
	if rt.cfg.DNCEnabled && s.dnc != nil {
		tenant := rt.cfg.TenantID
		if tenant == "" {
			tenant = s.tenantID
		}
		if isDNC, err := s.dnc.IsDNC(ctx, tenant, rec.Phone); err == nil && isDNC {
			_ = s.numbers.MarkDNC(ctx, []int64{rec.RecordID})
			return
		}
	}

	rt.dialed.Add(1)
	if err := s.dialFn(ctx, rt.cfg, rec); err != nil {
		rt.failure.Add(1)
		rt.setError(err.Error())

		attempt := rec.Attempt + 1
		if max := rt.cfg.RetryPolicy.MaxAttempts; max > 0 && attempt < max {
			next := time.Now().Add(time.Duration(retryInterval(rt.cfg.RetryPolicy.IntervalsMin, attempt)) * time.Minute)
			if serr := s.numbers.ScheduleRetry(ctx, rec.RecordID, attempt, next); serr == nil {
				return
			}
		}
		_ = s.numbers.MarkResult(ctx, rec.RecordID, "failed", trim(err.Error(), 60))
		return
	}

	rt.success.Add(1)
	rt.connected.Add(1)
	_ = s.numbers.MarkResult(ctx, rec.RecordID, "success", "originated")
}

// finish 自然结束：停循环 + 回调
func (s *CampaignScheduler) finish(rt *campaignRuntime) {
	rt.mu.Lock()
	if !rt.running {
		rt.mu.Unlock()
		return
	}
	rt.running = false
	rt.mu.Unlock()

	s.mu.Lock()
	if cur, ok := s.active[rt.cfg.CampaignID]; ok && cur == rt {
		delete(s.active, rt.cfg.CampaignID)
	}
	s.mu.Unlock()

	if rt.cancel != nil {
		rt.cancel()
	}
	if s.onDone != nil {
		s.onDone(rt.cfg.CampaignID, rt.stats())
	}
}

func (s *CampaignScheduler) report(rt *campaignRuntime) {
	if s.sink == nil {
		return
	}
	s.sink(rt.stats())
}

// =============================================================================
// runtime helpers
// =============================================================================

func (rt *campaignRuntime) isRunning() bool {
	rt.mu.Lock()
	defer rt.mu.Unlock()
	return rt.running
}

func (rt *campaignRuntime) resetIdle() {
	rt.mu.Lock()
	rt.idle = 0
	rt.mu.Unlock()
}

func (rt *campaignRuntime) setError(msg string) {
	rt.mu.Lock()
	if len(msg) > 200 {
		msg = msg[:200]
	}
	rt.lastErr = msg
	rt.mu.Unlock()
}

func (rt *campaignRuntime) stats() Stats {
	rt.mu.Lock()
	running, lastErr := rt.running, rt.lastErr
	rt.mu.Unlock()
	status := "paused"
	if running {
		status = "running"
	}
	return Stats{
		CampaignID: rt.cfg.CampaignID,
		Status:     status,
		Dialed:     rt.dialed.Load(),
		Connected:  rt.connected.Load(),
		Success:    rt.success.Load(),
		Failure:    rt.failure.Load(),
		InFlight:   rt.inFlight.Load(),
		Concurrent: cap(rt.sem),
		StartedAt:  rt.started,
		LastError:  lastErr,
	}
}

// =============================================================================
// 时间窗
// =============================================================================

// InTimeWindow 判断当前是否在 [start,end) 内（HH:MM，本地时间）。
// 任一为空 → 视为全天可拨；start > end → 跨夜（如 22:00-06:00）。
func InTimeWindow(start, end string, now time.Time) bool {
	sm, ok1 := parseHHMM(start)
	em, ok2 := parseHHMM(end)
	if !ok1 || !ok2 {
		return true
	}
	if sm == em {
		return true // 视为 24 小时
	}
	cur := now.Hour()*60 + now.Minute()
	if sm < em {
		return cur >= sm && cur < em
	}
	return cur >= sm || cur < em
}

func parseHHMM(s string) (int, bool) {
	s = strings.TrimSpace(s)
	if s == "" {
		return 0, false
	}
	parts := strings.SplitN(s, ":", 2)
	if len(parts) != 2 {
		return 0, false
	}
	h, err1 := strconv.Atoi(strings.TrimSpace(parts[0]))
	m, err2 := strconv.Atoi(strings.TrimSpace(parts[1]))
	if err1 != nil || err2 != nil || h < 0 || h > 23 || m < 0 || m > 59 {
		return 0, false
	}
	return h*60 + m, true
}

// retryInterval 第 attempt 次重试的间隔（分钟），越界则复用最后一档
func retryInterval(intervals []int, attempt int) int {
	if len(intervals) == 0 {
		return 5
	}
	idx := attempt - 1
	if idx < 0 {
		idx = 0
	}
	if idx >= len(intervals) {
		idx = len(intervals) - 1
	}
	if intervals[idx] <= 0 {
		return 5
	}
	return intervals[idx]
}

// =============================================================================
// 校验 / 工具
// =============================================================================

// ValidatePhone 基础校验
func ValidatePhone(phone string) error {
	if len(phone) < 7 {
		return fmt.Errorf("phone too short")
	}
	if len(phone) > 32 {
		return fmt.Errorf("phone too long")
	}
	return nil
}

func trim(s string, n int) string {
	if len(s) <= n {
		return s
	}
	return s[:n]
}
