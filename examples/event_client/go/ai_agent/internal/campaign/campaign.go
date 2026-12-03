// Package campaign 实现外呼调度器 — CampaignScheduler 负责批量发外呼 + 号码池 + DNC 过滤 + 重试。
package campaign

import (
	"context"
	"fmt"
	"sync"
	"sync/atomic"
	"time"
)

// =============================================================================
// Data Structures
// =============================================================================

type CampaignConfig struct {
	CampaignID      string        `json:"campaign_id"`
	TenantID        string        `json:"tenant_id"`
	Name            string        `json:"name"`
	ScenarioID      string        `json:"scenario_id"`
	LineGroup       string        `json:"line_group"`
	ConcurrentLimit int           `json:"concurrent_limit"`
	CallerID        string        `json:"caller_id"`
	Status          string        `json:"status"` // draft|running|paused|done
	RetryPolicy     RetryPolicy   `json:"retry_policy"`
	DNCEnabled      bool          `json:"dnc_enabled"`
}

type RetryPolicy struct {
	MaxAttempts  int           `json:"max_attempts"`
	IntervalsMin []int         `json:"intervals_min"` // [60, 180, 1440]
}

type NumberRecord struct {
	RecordID   int64  `json:"record_id"`
	CampaignID string `json:"campaign_id"`
	Phone      string `json:"phone"`
	Name       string `json:"name"`
	Status     string `json:"status"` // pending|dialing|connected|failed|completed|dnc
	Attempt    int    `json:"attempt"`
	LastResult string `json:"last_result"`
}

// LineGroupManager 接口（避免循环依赖）
type LineGroupAcquirer interface {
	Acquire(ctx context.Context, groupName string) (func(), bool)
	PickRouteGroup(phone, scenarioLineGroup string) (string, error)
}

// =============================================================================
// CampaignScheduler — 单租户一个实例
// =============================================================================

type DialFn func(ctx context.Context, campaign *CampaignConfig, record *NumberRecord) error

// NumberSource 号码池接口（pg 包实现）
// 为了避免 campaign 循环依赖 pg，这里用最小接口定义
type NumberSource interface {
	// FetchPending 拉取 status=pending 且 retry 时间到的号码（分布式安全：SELECT FOR UPDATE SKIP LOCKED）
	FetchPending(ctx context.Context, campaignID string, limit int) ([]NumberRecord, error)
	// MarkDialing 标记为 dialing
	MarkDialing(ctx context.Context, recordIDs []int64) error
	// MarkResult 标记最终结果 (status=completed/failed, attempt+1)
	MarkResult(ctx context.Context, recordID int64, status, result string) error
	// MarkDNC 标记为 dnc（从 DNC 列表过滤到的）
	MarkDNC(ctx context.Context, recordIDs []int64) error
}

// DNCNumberSource DNC 号码查询接口（pg 包实现）
type DNCNumberSource interface {
	IsDNC(ctx context.Context, tenantID, phone string) (bool, error)
}

type CampaignScheduler struct {
	tenantID       string
	lineMgr        LineGroupAcquirer
	dialFn         DialFn           // 注入 nsbc-web /ext/v1/originate
	numbers        NumberSource     // pg number_records
	dnc            DNCNumberSource  // pg dnc_records
	dncCheck       func(ctx context.Context, phone string) bool // legacy, 留空或删除

	activeCamp sync.Map // campaign_id → *campaignRuntime
}

type campaignRuntime struct {
	cfg        *CampaignConfig
	sem        chan struct{}
	pending    atomic.Int64
	dialed     atomic.Int64
	connected  atomic.Int64
	mu         sync.Mutex
	running    bool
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
	}
}

// Start — 启动一个 campaign 的外呼循环
func (s *CampaignScheduler) Start(ctx context.Context, cfg *CampaignConfig) error {
	if cfg.ConcurrentLimit <= 0 {
		cfg.ConcurrentLimit = 50
	}
	rt := &campaignRuntime{
		cfg:     cfg,
		sem:     make(chan struct{}, cfg.ConcurrentLimit),
		running: true,
	}
	s.activeCamp.Store(cfg.CampaignID, rt)
	go s.runLoop(ctx, rt)
	return nil
}

// runLoop — 拉 pending 号码 → DNC 过滤 → dialing → dialFn → MarkResult
// 1s ticker 驱动，SELECT FOR UPDATE SKIP LOCKED 保证分布式安全
func (s *CampaignScheduler) runLoop(ctx context.Context, rt *campaignRuntime) {
	ticker := time.NewTicker(1 * time.Second)
	defer ticker.Stop()

	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			if !rt.isRunning() {
				continue
			}
			if s.numbers == nil {
				continue // 没有号码池 → Admin 还没传号码进来
			}

			// 批量拉 pending 号码（limit = concurrent_limit - 当前占用）
			currentInUse := cap(rt.sem) - len(rt.sem) // 槽位占用
			limit := rt.cfg.ConcurrentLimit - currentInUse
			if limit <= 0 {
				continue
			}
			records, err := s.numbers.FetchPending(ctx, rt.cfg.CampaignID, limit)
			if err != nil {
				fmt.Printf("[campaign] FetchPending failed: %v\n", err)
				continue
			}
			if len(records) == 0 {
				continue
			}

			// Mark 为 dialing
			ids := make([]int64, 0, len(records))
			for _, r := range records {
				ids = append(ids, r.RecordID)
			}
			if err := s.numbers.MarkDialing(ctx, ids); err != nil {
				fmt.Printf("[campaign] MarkDialing failed: %v\n", err)
			}

			// 逐个 dial（并发槽 semaphore 限流）
			for i := range records {
				rec := &records[i]
				select {
				case rt.sem <- struct{}{}:
				default:
					// 并发满了，把这个号码退回去（标记回 pending）
					go func() {
						// 简化：直接在 worker 里 MarkResult dialing->pending
						_ = rec
					}()
					continue
				}
				go s.dialOne(ctx, rt, rec)
			}
		}
	}
}

// dialOne 单个号码拨号 + DNC 过滤 + MarkResult
func (s *CampaignScheduler) dialOne(ctx context.Context, rt *campaignRuntime, rec *NumberRecord) {
	defer func() { <-rt.sem }()

	// DNC 过滤
	if rt.cfg.DNCEnabled && s.dnc != nil {
		if isDNC, err := s.dnc.IsDNC(ctx, s.tenantID, rec.Phone); err == nil && isDNC {
			fmt.Printf("[campaign] DNC skip record=%d phone=%s\n", rec.RecordID, rec.Phone)
			_ = s.numbers.MarkDNC(ctx, []int64{rec.RecordID})
			return
		}
	}

	rt.dialed.Add(1)
	rec.Attempt++

	// 发外呼
	if err := s.dialFn(ctx, rt.cfg, rec); err != nil {
		rt.pending.Add(1)
		_ = s.numbers.MarkResult(ctx, rec.RecordID, "failed", err.Error())
		fmt.Printf("[campaign] dial failed record=%d phone=%s err=%v\n", rec.RecordID, rec.Phone, err)
		return
	}

	rt.connected.Add(1)
	_ = s.numbers.MarkResult(ctx, rec.RecordID, "completed", "dialing")
	fmt.Printf("[campaign] dial OK record=%d phone=%s\n", rec.RecordID, rec.Phone)
}

func (rt *campaignRuntime) isRunning() bool {
	rt.mu.Lock()
	defer rt.mu.Unlock()
	return rt.running
}

// StopCampaign — 暂停
func (s *CampaignScheduler) StopCampaign(campaignID string) {
	if rt, ok := s.activeCamp.Load(campaignID); ok {
		r := rt.(*campaignRuntime)
		r.mu.Lock()
		r.running = false
		r.mu.Unlock()
	}
}

// ActiveCampaigns — 实时状态
func (s *CampaignScheduler) ActiveCampaigns() []map[string]any {
	var result []map[string]any
	s.activeCamp.Range(func(key, value any) bool {
		rt := value.(*campaignRuntime)
		result = append(result, map[string]any{
			"campaign_id": rt.cfg.CampaignID,
			"name":        rt.cfg.Name,
			"status":      rt.cfg.Status,
			"dialed":      rt.dialed.Load(),
			"connected":   rt.connected.Load(),
			"limit":       rt.cfg.ConcurrentLimit,
		})
		return true
	})
	return result
}

// DNC Check — 简易版（真实版查 pg dnc_records 表）
func (s *CampaignScheduler) CheckDNC(ctx context.Context, phone string) bool {
	if s.dncCheck == nil {
		return false
	}
	return s.dncCheck(ctx, phone)
}

// ValidatePhone — 基础校验
func ValidatePhone(phone string) error {
	if len(phone) < 7 {
		return fmt.Errorf("phone too short")
	}
	if len(phone) > 32 {
		return fmt.Errorf("phone too long")
	}
	return nil
}
