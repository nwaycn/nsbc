// Package pg — 外呼任务仓储（M6）
//
// 通用 CRUD（Repo[Campaign]）只能按单表读写，任务监控页需要：
//   - 任务行 + 话术模板名（JOIN flow_templates）+ 号码池实时聚合（LATERAL COUNT）
//   - 状态机推进（scheduled → running → paused/finished）带时间戳
//   - 统计回写（dialed / connected / success / failure / answer_rate）
//   - 调度分发器扫描（到点启动 / 崩溃恢复）
package pg

import (
	"context"
	"errors"
	"fmt"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/campaign"
)

// CampaignRepo — campaigns 仓储（专用读写）
type CampaignRepo struct {
	pool *pgxpool.Pool
}

func NewCampaignRepo(pool *pgxpool.Pool) *CampaignRepo {
	return &CampaignRepo{pool: pool}
}

// CampaignTask — 任务行 + 展示所需的派生字段
type CampaignTask struct {
	CampaignID        string                `json:"campaign_id"`
	TenantID          string                `json:"tenant_id"`
	Name              string                `json:"name"`
	DisplayName       string                `json:"display_name"`
	FlowTemplateID    int64                 `json:"flow_template_id"`
	FlowTemplateName  string                `json:"flow_template_name"`
	ScenarioID        string                `json:"scenario_id"`
	LineGroup         string                `json:"line_group"`
	NumberGroupID     string                `json:"number_group_id"`
	ConcurrentLimit   int                   `json:"concurrent_limit"`
	CallerID          string                `json:"caller_id"`
	Status            string                `json:"status"`
	Priority          int                   `json:"priority"`
	TotalCount        int                   `json:"total_count"`
	DialedCount       int                   `json:"dialed_count"`
	ConnectedCount    int                   `json:"connected_count"`
	SuccessCount      int                   `json:"success_count"`
	FailureCount      int                   `json:"failure_count"`
	AnswerRate        float64               `json:"answer_rate"`
	TimeWindowStart   string                `json:"time_window_start"`
	TimeWindowEnd     string                `json:"time_window_end"`
	TimeWindows       []campaign.TimeWindow `json:"time_windows"`
	VoicemailStrategy string                `json:"voicemail_strategy"`
	DNCEnabled        bool                  `json:"dnc_enabled"`
	RetryMaxAttempts  int                   `json:"retry_max_attempts"`
	RetryIntervalsMin string                `json:"retry_intervals_min"`
	DedupDays         int                   `json:"dedup_days"`
	DailyCallLimit    *int                  `json:"daily_call_limit"`
	DNCOnRefuse       bool                  `json:"dnc_on_refuse"`
	CallerIDPool      []string              `json:"caller_id_pool"`
	IntentA           int                   `json:"intent_a"`
	IntentB           int                   `json:"intent_b"`
	IntentC           int                   `json:"intent_c"`
	IntentD           int                   `json:"intent_d"`
	IntentE           int                   `json:"intent_e"`
	ScheduledAt       *time.Time            `json:"scheduled_at,omitempty"`
	StartedAt         *time.Time            `json:"started_at,omitempty"`
	FinishedAt        *time.Time            `json:"finished_at,omitempty"`
	// 整体区间（YYYY-MM-DD，空 = 不限）与暂停/结束原因
	StartDate  string     `json:"start_date"`
	EndDate    string     `json:"end_date"`
	PausedAt   *time.Time `json:"paused_at,omitempty"`
	StopReason string     `json:"stop_reason"`
	CreatedAt  time.Time  `json:"created_at"`
	UpdatedAt  time.Time  `json:"updated_at"`

	// 号码池实时聚合（不落 campaigns 表，列表页直接展示）
	PoolTotal    int `json:"pool_total"`
	PoolPending  int `json:"pool_pending"`
	PoolSuccess  int `json:"pool_success"`
	PoolFailed   int `json:"pool_failed"`
	PoolDNC      int `json:"pool_dnc"`
	PoolSkipped  int `json:"pool_skipped"`
	PoolAnswered int `json:"pool_answered"`
	PoolRefused  int `json:"pool_refused"`
}

// CampaignStats — 号码池状态聚合（含接通/时长/意向分布）
type CampaignStats struct {
	Total         int64 `json:"total"`
	Pending       int64 `json:"pending"`
	Dialing       int64 `json:"dialing"`
	Success       int64 `json:"success"`
	Failed        int64 `json:"failed"`
	DNC           int64 `json:"dnc"`
	Skipped       int64 `json:"skipped"`
	Answered      int64 `json:"answered"`
	AvgDurationMs int64 `json:"avg_duration_ms"`
	IntentA       int64 `json:"intent_a"`
	IntentB       int64 `json:"intent_b"`
	IntentC       int64 `json:"intent_c"`
	IntentD       int64 `json:"intent_d"`
	IntentE       int64 `json:"intent_e"`
	Refused       int64 `json:"refused"`
}

// taskSelect — 任务列表统一 SELECT（列表/详情/调度扫描共用，避免多处漂移）
const taskSelect = `
SELECT c.campaign_id, c.tenant_id, c.name, COALESCE(c.display_name, ''),
       COALESCE(c.flow_template_id, 0), COALESCE(ft.name, ''),
       COALESCE(c.scenario_id, ''), COALESCE(c.line_group, ''), COALESCE(c.number_group_id, ''),
       COALESCE(c.concurrent_limit, 50), COALESCE(c.caller_id, ''), COALESCE(c.status, 'draft'),
       COALESCE(c.priority, 100), COALESCE(c.total_count, 0), COALESCE(c.dialed_count, 0),
       COALESCE(c.connected_count, 0), COALESCE(c.success_count, 0), COALESCE(c.failure_count, 0),
       COALESCE(c.answer_rate, 0), COALESCE(c.time_window_start, ''), COALESCE(c.time_window_end, ''),
       COALESCE(c.time_windows, '[]'::jsonb),
       COALESCE(c.voicemail_strategy, ''), COALESCE(c.dnc_enabled, TRUE),
       COALESCE(c.retry_max_attempts, 3), COALESCE(c.retry_intervals_min, '5,30,120'),
       COALESCE(c.dedup_days, 0), COALESCE(c.caller_id_pool, '{}'),
       c.daily_call_limit, COALESCE(c.dnc_on_refuse, TRUE),
       COALESCE(c.intent_a, 0), COALESCE(c.intent_b, 0), COALESCE(c.intent_c, 0),
       COALESCE(c.intent_d, 0), COALESCE(c.intent_e, 0),
       c.scheduled_at, c.started_at, c.finished_at, c.created_at, c.updated_at,
       COALESCE(c.start_date::text, ''), COALESCE(c.end_date::text, ''),
       c.paused_at, COALESCE(c.stop_reason, ''),
       COALESCE(n.total, 0), COALESCE(n.pending, 0), COALESCE(n.success, 0), COALESCE(n.failed, 0),
       COALESCE(n.dnc, 0), COALESCE(n.skipped, 0), COALESCE(n.answered, 0), COALESCE(n.refused, 0)
FROM campaigns c
LEFT JOIN flow_templates ft ON ft.template_id = c.flow_template_id
LEFT JOIN LATERAL (
    SELECT COUNT(*)                                                              AS total,
           COUNT(*) FILTER (WHERE status = 'pending')                            AS pending,
           COUNT(*) FILTER (WHERE status IN ('success', 'done', 'connected'))    AS success,
           COUNT(*) FILTER (WHERE status IN ('failed', 'no_answer'))             AS failed,
           COUNT(*) FILTER (WHERE status IN ('dnc', 'do_not_call'))              AS dnc,
           COUNT(*) FILTER (WHERE status = 'skipped')                            AS skipped,
           COUNT(*) FILTER (WHERE duration_ms > 0)                               AS answered,
           COUNT(*) FILTER (WHERE customer_tag = 'refused')                      AS refused
    FROM number_records WHERE campaign_id = c.campaign_id
) n ON TRUE
`

func scanTask(row pgx.Row) (*CampaignTask, error) {
	var t CampaignTask
	err := row.Scan(&t.CampaignID, &t.TenantID, &t.Name, &t.DisplayName,
		&t.FlowTemplateID, &t.FlowTemplateName,
		&t.ScenarioID, &t.LineGroup, &t.NumberGroupID,
		&t.ConcurrentLimit, &t.CallerID, &t.Status,
		&t.Priority, &t.TotalCount, &t.DialedCount,
		&t.ConnectedCount, &t.SuccessCount, &t.FailureCount,
		&t.AnswerRate, &t.TimeWindowStart, &t.TimeWindowEnd,
		&t.TimeWindows,
		&t.VoicemailStrategy, &t.DNCEnabled,
		&t.RetryMaxAttempts, &t.RetryIntervalsMin,
		&t.DedupDays, &t.CallerIDPool,
		&t.DailyCallLimit, &t.DNCOnRefuse,
		&t.IntentA, &t.IntentB, &t.IntentC, &t.IntentD, &t.IntentE,
		&t.ScheduledAt, &t.StartedAt, &t.FinishedAt, &t.CreatedAt, &t.UpdatedAt,
		&t.StartDate, &t.EndDate, &t.PausedAt, &t.StopReason,
		&t.PoolTotal, &t.PoolPending, &t.PoolSuccess, &t.PoolFailed, &t.PoolDNC,
		&t.PoolSkipped, &t.PoolAnswered, &t.PoolRefused)
	if err != nil {
		return nil, err
	}
	return &t, nil
}

// ListTasks 任务列表（按状态/关键字筛选，分页）
func (r *CampaignRepo) ListTasks(ctx context.Context, tenantID, status, keyword string, page, size int) (*Page[CampaignTask], error) {
	if page <= 0 {
		page = 1
	}
	if size <= 0 || size > 200 {
		size = 20
	}
	where := `WHERE c.tenant_id = $1`
	args := []any{tenantID}
	if status != "" {
		args = append(args, status)
		where += fmt.Sprintf(" AND c.status = $%d", len(args))
	}
	if keyword != "" {
		args = append(args, "%"+keyword+"%")
		where += fmt.Sprintf(" AND (c.name ILIKE $%d OR c.campaign_id ILIKE $%d OR COALESCE(c.display_name,'') ILIKE $%d)",
			len(args), len(args), len(args))
	}

	var total int64
	if err := r.pool.QueryRow(ctx, `SELECT COUNT(*) FROM campaigns c `+where, args...).Scan(&total); err != nil {
		return nil, fmt.Errorf("count campaigns: %w", err)
	}

	listArgs := append(append([]any{}, args...), size, (page-1)*size)
	rows, err := r.pool.Query(ctx, taskSelect+where+
		fmt.Sprintf(` ORDER BY c.priority ASC, c.created_at DESC LIMIT $%d OFFSET $%d`, len(args)+1, len(args)+2),
		listArgs...)
	if err != nil {
		return nil, fmt.Errorf("list campaigns: %w", err)
	}
	defer rows.Close()

	items := []CampaignTask{}
	for rows.Next() {
		t, serr := scanTask(rows)
		if serr != nil {
			return nil, fmt.Errorf("scan campaign: %w", serr)
		}
		items = append(items, *t)
	}
	return &Page[CampaignTask]{Items: items, Total: total, Page: page, PageSize: size}, rows.Err()
}

// GetTask 单任务详情
func (r *CampaignRepo) GetTask(ctx context.Context, tenantID, campaignID string) (*CampaignTask, error) {
	t, err := scanTask(r.pool.QueryRow(ctx, taskSelect+` WHERE c.tenant_id = $1 AND c.campaign_id = $2`, tenantID, campaignID))
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return nil, ErrFlowNotFound
		}
		return nil, fmt.Errorf("get campaign: %w", err)
	}
	return t, nil
}

// CreateTask 新建任务（status 默认 draft，调度时间可空）
func (r *CampaignRepo) CreateTask(ctx context.Context, t *CampaignTask) error {
	if strings.TrimSpace(t.Name) == "" {
		return errors.New("任务名称必填")
	}
	if t.ConcurrentLimit <= 0 {
		t.ConcurrentLimit = 10
	}
	if t.Status == "" {
		t.Status = "draft"
	}
	if t.RetryIntervalsMin == "" {
		t.RetryIntervalsMin = "5,30,120"
	}
	_, err := r.pool.Exec(ctx, `
		INSERT INTO campaigns (campaign_id, tenant_id, name, display_name, flow_template_id, number_group_id,
		    line_group, concurrent_limit, caller_id, status, priority, time_window_start, time_window_end,
		    voicemail_strategy, dnc_enabled, retry_max_attempts, retry_intervals_min, scheduled_at, time_windows,
		    dedup_days, caller_id_pool, daily_call_limit, dnc_on_refuse, start_date, end_date)
		VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,NULLIF($12,''),NULLIF($13,''),NULLIF($14,''),
		        $15,$16,$17,$18,COALESCE($19::jsonb,'[]'::jsonb),$20,COALESCE($21::text[],'{}'),$22,$23,
		        NULLIF($24,'')::date,NULLIF($25,'')::date)`,
		t.CampaignID, t.TenantID, t.Name, t.DisplayName, nullableID(t.FlowTemplateID), nullableStr(t.NumberGroupID),
		t.LineGroup, t.ConcurrentLimit, t.CallerID, t.Status, t.Priority, t.TimeWindowStart, t.TimeWindowEnd,
		t.VoicemailStrategy, t.DNCEnabled, t.RetryMaxAttempts, t.RetryIntervalsMin, t.ScheduledAt, t.TimeWindows,
		t.DedupDays, t.CallerIDPool, t.DailyCallLimit, t.DNCOnRefuse, t.StartDate, t.EndDate)
	if err != nil {
		return fmt.Errorf("insert campaign: %w", err)
	}
	return nil
}

// UpdateTask 更新可编辑字段（不动计数器与运行时间戳）
func (r *CampaignRepo) UpdateTask(ctx context.Context, t *CampaignTask) error {
	if strings.TrimSpace(t.Name) == "" {
		return errors.New("任务名称必填")
	}
	ct, err := r.pool.Exec(ctx, `
		UPDATE campaigns SET
		    name = $1, display_name = $2, flow_template_id = $3, number_group_id = $4,
		    line_group = $5, concurrent_limit = $6, caller_id = $7, priority = $8,
		    time_window_start = NULLIF($9,''), time_window_end = NULLIF($10,''),
		    voicemail_strategy = NULLIF($11,''), dnc_enabled = $12,
		    retry_max_attempts = $13, retry_intervals_min = $14, scheduled_at = $15,
		    time_windows = COALESCE($16::jsonb,'[]'::jsonb),
		    dedup_days = $17, caller_id_pool = COALESCE($18::text[],'{}'),
		    daily_call_limit = $19, dnc_on_refuse = $20,
		    start_date = NULLIF($21,'')::date, end_date = NULLIF($22,'')::date
		WHERE tenant_id = $23 AND campaign_id = $24`,
		t.Name, t.DisplayName, nullableID(t.FlowTemplateID), nullableStr(t.NumberGroupID),
		t.LineGroup, t.ConcurrentLimit, t.CallerID, t.Priority,
		t.TimeWindowStart, t.TimeWindowEnd, t.VoicemailStrategy, t.DNCEnabled,
		t.RetryMaxAttempts, t.RetryIntervalsMin, t.ScheduledAt, t.TimeWindows,
		t.DedupDays, t.CallerIDPool, t.DailyCallLimit, t.DNCOnRefuse,
		t.StartDate, t.EndDate,
		t.TenantID, t.CampaignID)
	if err != nil {
		return fmt.Errorf("update campaign: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrFlowNotFound
	}
	return nil
}

// DeleteTask 删除任务（number_records 由 FK CASCADE 清理）
func (r *CampaignRepo) DeleteTask(ctx context.Context, tenantID, campaignID string) error {
	ct, err := r.pool.Exec(ctx, `DELETE FROM campaigns WHERE tenant_id = $1 AND campaign_id = $2`, tenantID, campaignID)
	if err != nil {
		return fmt.Errorf("delete campaign: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrFlowNotFound
	}
	return nil
}

// SetStatus 状态机推进（running 记 started_at 并清暂停/结束痕迹；finished/failed 记 finished_at）
func (r *CampaignRepo) SetStatus(ctx context.Context, tenantID, campaignID, status string) error {
	// 占位符同时参与「列赋值」与「与字面量比较」，必须显式 ::varchar，
	// 否则 PG 会推断出冲突类型（inconsistent types deduced for parameter $1）。
	ct, err := r.pool.Exec(ctx, `
		UPDATE campaigns SET status = $1::varchar,
		    started_at  = CASE WHEN $1::varchar = 'running' THEN COALESCE(started_at, NOW()) ELSE started_at END,
		    finished_at = CASE WHEN $1::varchar IN ('finished', 'failed') THEN NOW()
		                       WHEN $1::varchar IN ('running', 'scheduled', 'paused') THEN NULL
		                       ELSE finished_at END,
		    paused_at   = CASE WHEN $1::varchar = 'paused' THEN NOW() ELSE NULL END,
		    stop_reason = CASE WHEN $1::varchar = 'running' THEN '' ELSE stop_reason END
		WHERE tenant_id = $2 AND campaign_id = $3`, status, tenantID, campaignID)
	if err != nil {
		return fmt.Errorf("set campaign status: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrFlowNotFound
	}
	return nil
}

// SetScheduledAt 设置定时启动时间（同时把状态置为 scheduled）
func (r *CampaignRepo) SetScheduledAt(ctx context.Context, tenantID, campaignID string, at *time.Time) error {
	var statusExpr string
	if at == nil {
		statusExpr = `status = CASE WHEN status = 'scheduled' THEN 'draft' ELSE status END`
	} else {
		statusExpr = `status = 'scheduled'`
	}
	ct, err := r.pool.Exec(ctx, `UPDATE campaigns SET scheduled_at = $1, `+statusExpr+`
		WHERE tenant_id = $2 AND campaign_id = $3`, at, tenantID, campaignID)
	if err != nil {
		return fmt.Errorf("set scheduled_at: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrFlowNotFound
	}
	return nil
}

// UpdateCounters 运行态计数回写（调度器 StatsSink 每 3s 一次，单条 UPDATE）
func (r *CampaignRepo) UpdateCounters(ctx context.Context, campaignID string, dialed, connected, success, failure int64) error {
	_, err := r.pool.Exec(ctx, `
		UPDATE campaigns SET dialed_count = $2::int, connected_count = $3::int,
		    success_count = $4::int, failure_count = $5::int,
		    answer_rate = CASE WHEN total_count > 0
		                       THEN ROUND($3::int * 100.0 / total_count, 2) ELSE 0 END
		WHERE campaign_id = $1::varchar`, campaignID, dialed, connected, success, failure)
	return err
}

// FinishByID 任务结束（调度器 FinishHook 无租户上下文，按主键更新）
// reason 落 campaigns.stop_reason：manual / end_date / exhausted
func (r *CampaignRepo) FinishByID(ctx context.Context, campaignID, reason string) error {
	_, err := r.pool.Exec(ctx, `
		UPDATE campaigns SET status = 'finished', finished_at = NOW(), stop_reason = COALESCE($2::varchar, '')
		WHERE campaign_id = $1 AND status IN ('running', 'paused')`, campaignID, reason)
	return err
}

// ReservedQuota 已申请配额（Σ 运行中任务的 concurrent_limit），用于启动前的全局配额校验。
// excludeCampaignID 用于编辑/恢复自身时排除自己，避免重复计算。
func (r *CampaignRepo) ReservedQuota(ctx context.Context, tenantID, excludeCampaignID string) (int, error) {
	var n int
	err := r.pool.QueryRow(ctx, `
		SELECT COALESCE(SUM(COALESCE(concurrent_limit, 0)), 0)::int
		FROM campaigns
		WHERE tenant_id = $1 AND status = 'running' AND campaign_id <> $2`, tenantID, excludeCampaignID).Scan(&n)
	if err != nil {
		return 0, fmt.Errorf("reserved quota: %w", err)
	}
	return n, nil
}

// RefreshStats 聚合号码池状态并回写 campaigns 计数（含接通率/意向分布），返回最新统计
func (r *CampaignRepo) RefreshStats(ctx context.Context, campaignID string) (*CampaignStats, error) {
	const q = `
		WITH agg AS (
		    SELECT COUNT(*)                                                           AS total,
		           COUNT(*) FILTER (WHERE status = 'pending')                          AS pending,
		           COUNT(*) FILTER (WHERE status = 'dialing')                          AS dialing,
		           COUNT(*) FILTER (WHERE status = 'connected')                        AS connected,
		           COUNT(*) FILTER (WHERE status IN ('success', 'done'))               AS success,
		           COUNT(*) FILTER (WHERE status IN ('failed', 'no_answer'))           AS failed,
		           COUNT(*) FILTER (WHERE status IN ('dnc', 'do_not_call'))            AS dnc,
		           COUNT(*) FILTER (WHERE status = 'skipped')                          AS skipped,
		           COUNT(*) FILTER (WHERE duration_ms > 0)                             AS answered,
		           COALESCE(AVG(duration_ms) FILTER (WHERE duration_ms > 0), 0)::bigint AS avg_ms,
		           COUNT(*) FILTER (WHERE intent_label = 'A')                          AS ia,
		           COUNT(*) FILTER (WHERE intent_label = 'B')                          AS ib,
		           COUNT(*) FILTER (WHERE intent_label = 'C')                          AS ic,
		           COUNT(*) FILTER (WHERE intent_label = 'D')                          AS id,
		           COUNT(*) FILTER (WHERE intent_label = 'E')                          AS ie,
		           COUNT(*) FILTER (WHERE customer_tag = 'refused')                    AS refused
		    FROM number_records WHERE campaign_id = $1::varchar
		)
		UPDATE campaigns c SET
		    total_count     = agg.total,
		    dialed_count    = agg.success + agg.connected + agg.failed + agg.dialing,
		    connected_count = agg.success + agg.connected,
		    success_count   = agg.success + agg.connected,
		    failure_count   = agg.failed,
		    intent_a = agg.ia, intent_b = agg.ib, intent_c = agg.ic, intent_d = agg.id, intent_e = agg.ie,
		    answer_rate     = CASE WHEN agg.total > 0
		                           THEN ROUND(agg.answered * 100.0 / agg.total, 2) ELSE 0 END
		FROM agg WHERE c.campaign_id = $1::varchar
		RETURNING agg.total, agg.pending, agg.dialing, agg.success, agg.failed, agg.dnc,
		          agg.skipped, agg.answered, agg.avg_ms, agg.ia, agg.ib, agg.ic, agg.id, agg.ie, agg.refused`
	var s CampaignStats
	err := r.pool.QueryRow(ctx, q, campaignID).Scan(
		&s.Total, &s.Pending, &s.Dialing, &s.Success, &s.Failed, &s.DNC,
		&s.Skipped, &s.Answered, &s.AvgDurationMs,
		&s.IntentA, &s.IntentB, &s.IntentC, &s.IntentD, &s.IntentE, &s.Refused)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return &s, nil // 任务已被删除：返回空统计，不报错
		}
		return nil, fmt.Errorf("refresh stats: %w", err)
	}
	return &s, nil
}

// ListDueScheduled 到点待启动的任务（调度分发器 15s 轮询）
func (r *CampaignRepo) ListDueScheduled(ctx context.Context) ([]CampaignTask, error) {
	return r.queryTasks(ctx, taskSelect+`
		WHERE c.status = 'scheduled' AND (c.scheduled_at IS NULL OR c.scheduled_at <= NOW())
		ORDER BY c.priority ASC, c.scheduled_at ASC LIMIT 50`)
}

// ListRunning 应为 running 的任务（进程重启后用于恢复调度）
func (r *CampaignRepo) ListRunning(ctx context.Context) ([]CampaignTask, error) {
	return r.queryTasks(ctx, taskSelect+` WHERE c.status = 'running' ORDER BY c.priority ASC LIMIT 200`)
}

func (r *CampaignRepo) queryTasks(ctx context.Context, sql string, args ...any) ([]CampaignTask, error) {
	rows, err := r.pool.Query(ctx, sql, args...)
	if err != nil {
		return nil, fmt.Errorf("query campaigns: %w", err)
	}
	defer rows.Close()
	out := []CampaignTask{}
	for rows.Next() {
		t, serr := scanTask(rows)
		if serr != nil {
			return nil, fmt.Errorf("scan campaign: %w", serr)
		}
		out = append(out, *t)
	}
	return out, rows.Err()
}

// ---- 小工具 ----

func nullableID(id int64) any {
	if id <= 0 {
		return nil
	}
	return id
}

func nullableStr(s string) any {
	if strings.TrimSpace(s) == "" {
		return nil
	}
	return s
}
