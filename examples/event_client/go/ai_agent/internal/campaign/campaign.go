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
	"os"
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

// 任务结束原因（campaigns.stop_reason）
const (
	StopReasonManual    = "manual"    // 手工停止
	StopReasonEndDate   = "end_date"  // 超过 end_date 自动收尾
	StopReasonExhausted = "exhausted" // 号码池耗尽
)

// 并发配额：任务级硬上限 / 平台级默认值
const (
	maxTaskConcurrent            = 2000
	defaultPlatformMaxConcurrent = 4000
	hardPlatformMaxConcurrent    = 100000
)

// platformMaxConcurrent 平台级（单机）并发上限：环境变量 PLATFORM_MAX_CONCURRENT，默认 4000。
// 这是唯一的「全平台总呼出路数」闸门，避免多任务叠加打爆单机。
func platformMaxConcurrent() int {
	v := strings.TrimSpace(os.Getenv("PLATFORM_MAX_CONCURRENT"))
	if v == "" {
		return defaultPlatformMaxConcurrent
	}
	n, err := strconv.Atoi(v)
	if err != nil || n <= 0 {
		return defaultPlatformMaxConcurrent
	}
	if n > hardPlatformMaxConcurrent {
		return hardPlatformMaxConcurrent
	}
	return n
}

// =============================================================================
// Data Structures
// =============================================================================

// RetryPolicy 重试策略
type RetryPolicy struct {
	MaxAttempts  int   `json:"max_attempts"`  // 0 = 不重试
	IntervalsMin []int `json:"intervals_min"` // [5,30,120] 第 n 次重试的间隔（分钟）
}

// TimeWindow 单个可拨时段（本地时间 HH:MM，[start,end)）
// 多个时段之间即为休息时间（如 09:00-12:00 + 13:30-18:00 → 午休 12:00-13:30 不外呼）
type TimeWindow struct {
	Start string `json:"start"`
	End   string `json:"end"`
}

// DialPolicy 频次策略（取号前统一执行，命中即标 skipped）
type DialPolicy struct {
	DedupDays  int `json:"dedup_days"`  // 跨任务去重：同号码 N 天内被别的任务拨过 → 跳过
	DailyLimit int `json:"daily_limit"` // 单号码每日上限（含重试次数），0 = 不限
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
	// TimeWindows 非空时优先于 TimeWindowStart/End（多时段作息，含午休）
	TimeWindows     []TimeWindow `json:"time_windows"`
	TimeWindowStart string       `json:"time_window_start"`
	TimeWindowEnd   string       `json:"time_window_end"`
	// 整体区间（YYYY-MM-DD，本地日期）：空 = 不限。
	// start_date 未到 → 空转不拨；end_date 已过 → 自动 finish(StopReasonEndDate)
	StartDate string `json:"start_date"`
	EndDate   string `json:"end_date"`
	// DedupDays 频次控制：同一号码 N 天内被别的任务拨过就跳过（0 = 不限）
	DedupDays   int         `json:"dedup_days"`
	Policy      DialPolicy  `json:"policy"`
	DNCEnabled  bool        `json:"dnc_enabled"`
	RetryPolicy RetryPolicy `json:"retry_policy"`
	// CallerIDs 主叫号码池：按顺序轮换，降低单号被标记风险；为空则用 CallerID
	CallerIDs []string `json:"caller_id_pool"`
}

// NumberRecord 号码池中的一行
type NumberRecord struct {
	RecordID   int64  `json:"record_id"`
	CampaignID string `json:"campaign_id"`
	Phone      string `json:"phone"`
	Name       string `json:"name"`
	Status     string `json:"status"` // pending|dialing|connected|success|no_answer|failed|skipped|dnc
	Attempt    int    `json:"attempt"`
	LastResult string `json:"last_result"`
	CallID     string `json:"call_id"`   // 最近一次外呼的 NSBC call_id
	CallerID   string `json:"caller_id"` // 本次使用的主叫（号码池轮换结果，不落库）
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

// DialFn 单号码外呼函数（admin 层注入 → POST /ext/v1/originate）。
// 返回 call_id 用于把后续通话结果（接通/时长/意向）回写到号码池。
type DialFn func(ctx context.Context, campaign *CampaignConfig, record *NumberRecord) (callID string, err error)

// StatsSink 统计上报（每 3s 一次 + 结束时一次）
type StatsSink func(stats Stats)

// FinishHook 任务自然结束/被停止时回调（落库 finished + stop_reason + 刷新统计）
type FinishHook func(campaignID string, stats Stats, reason string)

// NumberSource 号码池接口（pg.NumberRepo 实现）
type NumberSource interface {
	// FetchPending 原子取出并置为 dialing（SELECT ... FOR UPDATE SKIP LOCKED）
	// policy 非零时先把命中频次策略的号码标 skipped，再取号
	FetchPending(ctx context.Context, campaignID string, limit int, policy DialPolicy) ([]NumberRecord, error)
	// LogAttempt 记录一次成功拨出的通话尝试（单号码每日频次计数依据）
	LogAttempt(ctx context.Context, campaignID, phone, callID string) error
	// FetchStaleDialing 拨出后超过 olderThan 仍未接通的号码（未接听重呼）
	FetchStaleDialing(ctx context.Context, campaignID string, olderThan time.Duration) ([]NumberRecord, error)
	// PendingCount 仍待拨的数量（含退避等待中的 pending）：用于空闲结束判定
	PendingCount(ctx context.Context, campaignID string) (int64, error)
	// MarkResult 标记最终结果（callID 非空时记入 number_records.call_id，供结果回写匹配）
	MarkResult(ctx context.Context, recordID int64, status, result, callID string) error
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

	// global 平台级并发全局信号量（cap = PLATFORM_MAX_CONCURRENT，默认 4000）。
	// 所有任务共用同一组槽位：先抢全局再抢任务，任一失败就本 tick 跳过，不报错、不改状态。
	global chan struct{}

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
	callerIdx atomic.Int64 // 主叫号码池轮换游标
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
		global:   make(chan struct{}, platformMaxConcurrent()),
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
	if cfg.ConcurrentLimit > maxTaskConcurrent {
		cfg.ConcurrentLimit = maxTaskConcurrent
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
		s.onDone(campaignID, rt.stats(), StopReasonManual)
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

// PlatformMax 平台级并发上限（全局信号量容量）
func (s *CampaignScheduler) PlatformMax() int { return cap(s.global) }

// GlobalInflight 当前全局在用路数（已占用的全局槽）
func (s *CampaignScheduler) GlobalInflight() int { return len(s.global) }

// tryAcquireGlobal 非阻塞抢全局槽；失败表示平台并发已饱和
func (s *CampaignScheduler) tryAcquireGlobal() bool {
	select {
	case s.global <- struct{}{}:
		return true
	default:
		return false
	}
}

// releaseGlobal 归还全局槽（幂等：空槽时调用安全）
func (s *CampaignScheduler) releaseGlobal() {
	select {
	case <-s.global:
	default:
	}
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

// tick 一次调度：未接回收 → 整体区间 → 时间窗 → 取号 → 抢全局/任务配额 → 起拨号 goroutine → 空闲检测
func (s *CampaignScheduler) tick(ctx context.Context, rt *campaignRuntime) {
	if !rt.isRunning() {
		return
	}
	if s.numbers != nil {
		s.reapNoAnswer(ctx, rt)
	}
	now := time.Now()
	// ① 整体区间：未到起始日 → 空转（状态由 admin 侧维持 scheduled）
	if today := now.Format("2006-01-02"); rt.cfg.StartDate != "" && today < rt.cfg.StartDate {
		return
	}
	// ② 整体区间：已过结束日（end_date 当天仍按作息拨到最后一个时段结束）→ 自动收尾
	if today := now.Format("2006-01-02"); rt.cfg.EndDate != "" && today > rt.cfg.EndDate {
		s.finish(rt, StopReasonEndDate)
		return
	}
	// ③ 每日作息（含午休）
	if !rt.inWindow(now) {
		return // 窗外（含午休）空转，不取号
	}
	if s.numbers == nil || s.dialFn == nil {
		return
	}
	// ④ 平台级全局槽已满 → 本 tick 不取号，避免空转消耗号码
	if s.GlobalInflight() >= s.PlatformMax() {
		return
	}

	free := cap(rt.sem) - len(rt.sem)
	if free <= 0 {
		return
	}

	recs, err := s.numbers.FetchPending(ctx, rt.cfg.CampaignID, free, rt.cfg.Policy)
	if err != nil {
		rt.setError("fetch_pending: " + err.Error())
		return
	}
	if len(recs) == 0 {
		// 没号可拨：先看在途，再看号码池是不是真的空了。
		// 重试退避中的号码仍是 pending —— 不能因为这一 tick 取不到就把任务判完成。
		if rt.inFlight.Load() == 0 {
			pending, perr := s.numbers.PendingCount(ctx, rt.cfg.CampaignID)
			if perr != nil {
				rt.setError("pending_count: " + perr.Error())
				return
			}
			if pending > 0 {
				rt.resetIdle()
				return
			}
			rt.mu.Lock()
			rt.idle++
			idle := rt.idle
			rt.mu.Unlock()
			if idle >= idleFinishTicks {
				s.finish(rt, StopReasonExhausted)
			}
		}
		return
	}
	rt.resetIdle()

	for i := range recs {
		rec := recs[i]
		// 先抢全局，再抢任务配额；任一失败都退回号码等下一个 tick（不计 attempt、不报错）
		if !s.tryAcquireGlobal() {
			for j := i; j < len(recs); j++ {
				_ = s.numbers.ScheduleRetry(ctx, recs[j].RecordID, recs[j].Attempt, time.Now().Add(30*time.Second))
			}
			// 全局饱和不报错、不改任务状态：号码已退回待拨，下个 tick 重试
			return
		}
		if !rt.tryAcquireTask() {
			s.releaseGlobal()
			_ = s.numbers.ScheduleRetry(ctx, rec.RecordID, rec.Attempt, time.Now().Add(30*time.Second))
			continue
		}
		rt.inFlight.Add(1)
		go s.dialOne(ctx, rt, &rec)
	}
}

// noAnswerTimeout 拨出后多久仍未接通就判未接听（约等于运营商振铃超时）
const noAnswerTimeout = 90 * time.Second

// reapNoAnswer 未接通重呼：拨出后超过 noAnswerTimeout 仍停在 dialing 的号码，
// 视为没人接 → 释放线路槽，按重试策略退回待拨，或直接落 no_answer。
func (s *CampaignScheduler) reapNoAnswer(ctx context.Context, rt *campaignRuntime) {
	stale, err := s.numbers.FetchStaleDialing(ctx, rt.cfg.CampaignID, noAnswerTimeout)
	if err != nil {
		rt.setError("reap_stale: " + err.Error())
		return
	}
	for i := range stale {
		rec := stale[i]
		ReleaseCall(rec.CallID) // 这通没人接，先还线路槽
		rt.failure.Add(1)

		attempt := rec.Attempt + 1
		if max := rt.cfg.RetryPolicy.MaxAttempts; max > 0 && attempt < max {
			next := time.Now().Add(time.Duration(retryInterval(rt.cfg.RetryPolicy.IntervalsMin, attempt)) * time.Minute)
			if serr := s.numbers.ScheduleRetry(ctx, rec.RecordID, attempt, next); serr == nil {
				continue
			}
		}
		_ = s.numbers.MarkResult(ctx, rec.RecordID, "no_answer", "no_answer", "")
	}
}

// dialOne 单号码：DNC 过滤 → 线路组并发 → 外呼 → 结果落库（失败按策略重试）
// 全局槽在整通呼叫期间占用：呼叫结束时由 ReleaseCall 归还（TTL 10 分钟兜底），
// 因此全局信号量的语义是「同时在线的呼出路数」，而不是「同时发起的 originate 数」。
func (s *CampaignScheduler) dialOne(ctx context.Context, rt *campaignRuntime, rec *NumberRecord) {
	// globalInDefer 为 false 表示全局槽已交给通话释放钩子，defer 不再归还
	globalInDefer := true
	defer func() {
		<-rt.sem
		rt.inFlight.Add(-1)
		if globalInDefer {
			s.releaseGlobal()
		}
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

	// --- 线路组并发硬控 ---
	// 线路组已满不算拨号失败：号码退回待拨、attempt 不递增，稍后再取。
	// 槽位在通话结束时释放（ReleaseCall），并带 10 分钟兜底，避免事件丢失导致槽位泄漏。
	releaseLine := func() {}
	acquired := false
	if s.lineMgr != nil && strings.TrimSpace(rt.cfg.LineGroup) != "" {
		actx, acancel := context.WithTimeout(ctx, 800*time.Millisecond)
		release, ok := s.lineMgr.Acquire(actx, rt.cfg.LineGroup)
		acancel()
		if !ok {
			_ = s.numbers.ScheduleRetry(ctx, rec.RecordID, rec.Attempt, time.Now().Add(30*time.Second))
			return
		}
		releaseLine, acquired = release, true
	}

	rt.dialed.Add(1)
	// 主叫号码池轮换（未配池则沿用任务级 CallerID）
	rec.CallerID = rt.nextCallerID()
	callID, err := s.dialFn(ctx, rt.cfg, rec)
	if err != nil {
		if acquired {
			releaseLine()
		}
		rt.failure.Add(1)
		rt.setError(err.Error())

		attempt := rec.Attempt + 1
		if max := rt.cfg.RetryPolicy.MaxAttempts; max > 0 && attempt < max {
			next := time.Now().Add(time.Duration(retryInterval(rt.cfg.RetryPolicy.IntervalsMin, attempt)) * time.Minute)
			if serr := s.numbers.ScheduleRetry(ctx, rec.RecordID, attempt, next); serr == nil {
				return
			}
		}
		_ = s.numbers.MarkResult(ctx, rec.RecordID, "failed", trim(err.Error(), 60), "")
		return
	}

	// 拨出成功 ≠ 接通：先把号码停在 dialing 等会话/未接回收，
	// 会话建立时回写 connected，会话结束回写 success + 时长 + 意向。
	rt.success.Add(1)
	// 全局槽跟着通话生命周期走：有 call_id 就交给释放钩子，否则立即归还
	if callID != "" {
		globalInDefer = false
		RegisterCallRelease(callID, func() {
			if acquired {
				releaseLine()
			}
			s.releaseGlobal()
		})
	} else if acquired {
		releaseLine()
	}
	_ = s.numbers.MarkResult(ctx, rec.RecordID, "dialing", "originated", callID)
	// 记一次通话尝试：单号码每日频次（跨任务、跨重试）按这张流水统计
	if callID != "" {
		_ = s.numbers.LogAttempt(ctx, rt.cfg.CampaignID, rec.Phone, callID)
	}
}

// finish 自然结束：停循环 + 回调（reason 落 campaigns.stop_reason）
func (s *CampaignScheduler) finish(rt *campaignRuntime, reason string) {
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
		s.onDone(rt.cfg.CampaignID, rt.stats(), reason)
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

// tryAcquireTask 非阻塞抢任务级并发槽（concurrent_limit）
func (rt *campaignRuntime) tryAcquireTask() bool {
	select {
	case rt.sem <- struct{}{}:
		return true
	default:
		return false
	}
}

// inWindow 当前是否可拨：优先多时段作息，未配置则退化为旧的单时间窗
func (rt *campaignRuntime) inWindow(now time.Time) bool {
	if len(rt.cfg.TimeWindows) > 0 {
		return InTimeWindows(rt.cfg.TimeWindows, now)
	}
	return InTimeWindow(rt.cfg.TimeWindowStart, rt.cfg.TimeWindowEnd, now)
}

// nextCallerID 主叫号码池轮换；未配置池时返回空串（dialFn 回退到任务级 CallerID）
func (rt *campaignRuntime) nextCallerID() string {
	pool := rt.cfg.CallerIDs
	if len(pool) == 0 {
		return ""
	}
	i := rt.callerIdx.Add(1) - 1
	if i < 0 {
		i = -i
	}
	return pool[int(i%int64(len(pool)))]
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

// InTimeWindows 多时段作息判断：任一 [start,end) 命中即可拨。
// 空列表 → 全天可拨；格式非法的时段被忽略；全部非法 → 全天可拨（与 InTimeWindow 降级一致）。
func InTimeWindows(windows []TimeWindow, now time.Time) bool {
	if len(windows) == 0 {
		return true
	}
	valid := 0
	for _, w := range windows {
		if _, ok := parseHHMM(w.Start); !ok {
			continue
		}
		if _, ok := parseHHMM(w.End); !ok {
			continue
		}
		valid++
		if InTimeWindow(w.Start, w.End, now) {
			return true
		}
	}
	return valid == 0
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
// 线路槽位释放（通话结束回写）
// =============================================================================

// callReleaseTTL 兜底释放时间：事件丢失时也不让线路槽位永久泄漏
const callReleaseTTL = 10 * time.Minute

var callReleases sync.Map // call_id → func()

// RegisterCallRelease 登记某通话占用的线路组槽位释放函数。
// 通话结束（agent 会话 Finish）时调 ReleaseCall；TTL 到期也会自动释放。
func RegisterCallRelease(callID string, release func()) {
	if callID == "" || release == nil {
		return
	}
	callReleases.Store(callID, release)
	time.AfterFunc(callReleaseTTL, func() { ReleaseCall(callID) })
}

// ReleaseCall 释放某通话占用的线路组槽位（幂等：重复调用只有第一次生效）
func ReleaseCall(callID string) {
	if callID == "" {
		return
	}
	if v, ok := callReleases.LoadAndDelete(callID); ok {
		if fn, ok := v.(func()); ok && fn != nil {
			fn()
		}
	}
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
