// Package pg — PostgreSQL 仓储层。
//
// NumberRepo + DNCRepo 实现 campaign.NumberSource / campaign.DNCNumberSource 接口。
// 关键 SQL:
//
//	FetchPending: SELECT FOR UPDATE SKIP LOCKED — 分布式安全，两个 scheduler 不互锁
//	IsDNC:        SELECT 1 FROM dnc_records — 主键查询 O(logN)
package pg

import (
	"context"
	"fmt"
	"strings"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/campaign"
)

// =============================================================================
// NumberRepo — number_records 表访问
// =============================================================================

type NumberRepo struct {
	pool *pgxpool.Pool
}

func NewNumberRepo(pool *pgxpool.Pool) *NumberRepo {
	return &NumberRepo{pool: pool}
}

// FetchPending 原子「取出并占用」一批待拨号码。
//
// 单条 UPDATE ... WHERE record_id IN (SELECT ... FOR UPDATE SKIP LOCKED) RETURNING：
//   - 取号与置 dialing 在同一个语句里完成，不存在「取到但没标记」的窗口
//   - SKIP LOCKED 保证多实例/多 goroutine 不抢同一行
//   - next_dial_at 支持重试退避（重试中的号码未到点不被取出）
//   - dedupDays > 0 时先做跨任务去重：同号码在别的任务里 N 天内拨过 → 标 skipped
//   - dailyLimit > 0 时按 number_call_attempts 统计当天该号码已被拨打次数，超限 → 标 skipped
func (r *NumberRepo) FetchPending(ctx context.Context, campaignID string, limit int, policy campaign.DialPolicy) ([]campaign.NumberRecord, error) {
	if policy.DedupDays > 0 {
		const dedup = `
			UPDATE number_records n SET status = 'skipped', last_result = 'dedup'
			WHERE n.campaign_id = $1 AND n.status = 'pending'
			  AND EXISTS (
			      SELECT 1 FROM number_records h
			      JOIN campaigns hc ON hc.campaign_id = h.campaign_id
			      WHERE h.phone = n.phone
			        AND hc.tenant_id = (SELECT tenant_id FROM campaigns WHERE campaign_id = $1)
			        AND h.campaign_id <> n.campaign_id
			        AND h.last_dial_at > NOW() - make_interval(days => $2::int)
			        AND h.status IN ('success', 'connected', 'failed', 'no_answer', 'dnc', 'do_not_call')
			  )`
		if _, err := r.pool.Exec(ctx, dedup, campaignID, policy.DedupDays); err != nil {
			return nil, fmt.Errorf("dedup mark: %w", err)
		}
	}
	if policy.DailyLimit > 0 {
		// 本地自然日（Asia/Shanghai）起点：与话单按天分区边界一致，可做分区裁剪
		const daily = `
			UPDATE number_records n SET status = 'skipped', last_result = 'daily_limit'
			WHERE n.campaign_id = $1 AND n.status = 'pending'
			  AND (
			      SELECT COUNT(*) FROM number_call_attempts a
			      JOIN campaigns ac ON ac.campaign_id = a.campaign_id
			      WHERE a.phone = n.phone
			        AND ac.tenant_id = (SELECT tenant_id FROM campaigns WHERE campaign_id = $1)
			        AND a.dialed_at >= ((NOW() AT TIME ZONE 'Asia/Shanghai')::date::timestamp AT TIME ZONE 'Asia/Shanghai')
			  ) >= $2::int`
		if _, err := r.pool.Exec(ctx, daily, campaignID, policy.DailyLimit); err != nil {
			return nil, fmt.Errorf("daily limit mark: %w", err)
		}
	}

	const q = `
		UPDATE number_records SET status = 'dialing', last_dial_at = NOW()
		WHERE record_id IN (
		    SELECT record_id FROM number_records
		    WHERE campaign_id = $1
		      AND status = 'pending'
		      AND (next_dial_at IS NULL OR next_dial_at <= NOW())
		      AND (last_dial_at IS NULL OR last_dial_at < NOW() - INTERVAL '10 seconds')
		    ORDER BY record_id ASC
		    LIMIT $2
		    FOR UPDATE SKIP LOCKED
		)
		RETURNING record_id, phone, COALESCE(name, ''), status, COALESCE(attempt, 0), COALESCE(last_result, ''),
		          COALESCE(call_id, '')`
	rows, err := r.pool.Query(ctx, q, campaignID, limit)
	if err != nil {
		return nil, fmt.Errorf("fetch pending: %w", err)
	}
	defer rows.Close()

	result := make([]campaign.NumberRecord, 0, limit)
	for rows.Next() {
		var rec campaign.NumberRecord
		if err := rows.Scan(&rec.RecordID, &rec.Phone, &rec.Name, &rec.Status, &rec.Attempt, &rec.LastResult,
			&rec.CallID); err != nil {
			return nil, fmt.Errorf("scan pending: %w", err)
		}
		rec.CampaignID = campaignID
		result = append(result, rec)
	}
	return result, rows.Err()
}

// FetchStaleDialing 拨出后超过 olderThan 仍停在 dialing 的号码 → 标记 no_answer 并返回。
// 调度器据此做「未接通重呼」：按重试策略退回待拨，或落最终 no_answer。
func (r *NumberRepo) FetchStaleDialing(ctx context.Context, campaignID string, olderThan time.Duration) ([]campaign.NumberRecord, error) {
	secs := int(olderThan.Seconds())
	if secs <= 0 {
		secs = 90
	}
	const q = `
		UPDATE number_records SET status = 'no_answer'
		WHERE record_id IN (
		    SELECT record_id FROM number_records
		    WHERE campaign_id = $1 AND status = 'dialing'
		      AND (last_dial_at IS NULL OR last_dial_at < NOW() - make_interval(secs => $2::int))
		    ORDER BY record_id ASC
		    LIMIT 50
		    FOR UPDATE SKIP LOCKED
		)
		RETURNING record_id, phone, COALESCE(name, ''), status, COALESCE(attempt, 0), COALESCE(last_result, ''),
		          COALESCE(call_id, '')`
	rows, err := r.pool.Query(ctx, q, campaignID, secs)
	if err != nil {
		return nil, fmt.Errorf("fetch stale dialing: %w", err)
	}
	defer rows.Close()

	var out []campaign.NumberRecord
	for rows.Next() {
		var rec campaign.NumberRecord
		if err := rows.Scan(&rec.RecordID, &rec.Phone, &rec.Name, &rec.Status, &rec.Attempt, &rec.LastResult,
			&rec.CallID); err != nil {
			return nil, fmt.Errorf("scan stale dialing: %w", err)
		}
		rec.CampaignID = campaignID
		out = append(out, rec)
	}
	return out, rows.Err()
}

// MarkAnsweredByCallID 会话建立即视为接通：dialing → connected（供实时接通率与未接回收区分）
func (r *NumberRepo) MarkAnsweredByCallID(ctx context.Context, callID string) error {
	if callID == "" {
		return nil
	}
	if _, err := r.pool.Exec(ctx,
		`UPDATE number_records SET status = 'connected' WHERE call_id = $1 AND status = 'dialing'`, callID); err != nil {
		return err
	}
	_, err := r.pool.Exec(ctx,
		`UPDATE number_call_attempts SET answered_at = NOW(), result = 'answered'
		 WHERE call_id = $1 AND answered_at IS NULL
		   AND dialed_at >= NOW() - INTERVAL '2 days'`, callID)
	return err
}

// LogAttempt 记录一次成功拨出的通话尝试（单号码每日频次与轻量话单流水的计数依据）
func (r *NumberRepo) LogAttempt(ctx context.Context, campaignID, phone, callID string) error {
	const q = `
		INSERT INTO number_call_attempts (tenant_id, campaign_id, phone, call_id, dialed_at)
		SELECT c.tenant_id, c.campaign_id, $2, $3, NOW() FROM campaigns c WHERE c.campaign_id = $1`
	_, err := r.pool.Exec(ctx, q, campaignID, phone, callID)
	return err
}

// PendingCount 仍待拨的号码数（含退避等待中的 pending）。调度器用它判断任务是否真的没号可拨。
func (r *NumberRepo) PendingCount(ctx context.Context, campaignID string) (int64, error) {
	var n int64
	if err := r.pool.QueryRow(ctx,
		`SELECT COUNT(*) FROM number_records WHERE campaign_id = $1 AND status = 'pending'`, campaignID).Scan(&n); err != nil {
		return 0, fmt.Errorf("pending count: %w", err)
	}
	return n, nil
}

// ScheduleRetry 拨号失败但未达上限：退回 pending 并设置下次拨号时间
func (r *NumberRepo) ScheduleRetry(ctx context.Context, recordID int64, attempt int, nextDialAt time.Time) error {
	const q = `UPDATE number_records
		SET status = 'pending', attempt = $1, next_dial_at = $2, last_result = 'retry_scheduled'
		WHERE record_id = $3`
	_, err := r.pool.Exec(ctx, q, attempt, nextDialAt, recordID)
	return err
}

// MarkDialing 批量标记为 dialing（刚从 SKIP LOCKED 拉出来的行）
func (r *NumberRepo) MarkDialing(ctx context.Context, recordIDs []int64) error {
	if len(recordIDs) == 0 {
		return nil
	}
	const q = `UPDATE number_records SET status = 'dialing', last_dial_at = NOW() WHERE record_id = ANY($1)`
	_, err := r.pool.Exec(ctx, q, recordIDs)
	return err
}

// MarkResult 标记结果；callID 非空时同时记入 call_id（供通话结果回写匹配）。
// status=dialing 表示"已拨出、等接通"，不计入 attempt；其它终态才累加尝试次数。
func (r *NumberRepo) MarkResult(ctx context.Context, recordID int64, status, result, callID string) error {
	const q = `UPDATE number_records
		SET status = $1,
		    attempt = CASE WHEN $1::varchar = 'dialing' THEN attempt ELSE attempt + 1 END,
		    last_result = $2, last_dial_at = NOW(),
		    call_id = COALESCE(NULLIF($4, ''), call_id)
		WHERE record_id = $3`
	_, err := r.pool.Exec(ctx, q, status, result, recordID, callID)
	return err
}

// FinishByCallID 通话结束回写：按 call_id 更新号码池的真实结果
// （接通状态 / 通话时长 / 最终意向 / 客户分类），并按任务配置把明确拒绝的客户自动加入 DNC。
// 只有真正接通并进入 AI 会话的通话才会走到这里；未接通的号码保持拨号时的状态。
// 返回受影响行数：0 表示 call_id 不在任何任务号码池里（呼入通话或 call_id 不一致）。
func (r *NumberRepo) FinishByCallID(ctx context.Context, callID string, durationMs int64, intent, intentLevel string) (int64, error) {
	if callID == "" {
		return 0, nil
	}
	result := strings.TrimSpace(intent)
	if result == "" {
		result = "answered"
	}
	const q = `
		WITH upd AS (
		    UPDATE number_records SET
		        status = 'success',
		        duration_ms = $2,
		        last_result = $3,
		        intent_label = COALESCE(NULLIF($4, ''), intent_label),
		        customer_tag = CASE COALESCE(NULLIF($4, ''), intent_label)
		            WHEN 'A' THEN 'intent_high'
		            WHEN 'B' THEN 'intent_mid'
		            WHEN 'C' THEN 'follow_up'
		            WHEN 'D' THEN 'intent_low'
		            WHEN 'E' THEN 'refused'
		            ELSE customer_tag
		        END
		    WHERE call_id = $1
		    RETURNING record_id, phone, campaign_id, customer_tag
		), ins_dnc AS (
		    INSERT INTO dnc_records (phone, tenant_id, source, reason)
		    SELECT u.phone, c.tenant_id, 'customer_request', '通话中明确拒绝'
		    FROM upd u JOIN campaigns c ON c.campaign_id = u.campaign_id
		    WHERE u.customer_tag = 'refused' AND COALESCE(c.dnc_on_refuse, TRUE)
		    ON CONFLICT (phone) DO NOTHING
		    RETURNING phone
		), att AS (
		    UPDATE number_call_attempts SET
		        answered_at = COALESCE(answered_at, NOW()),
		        duration_ms = $2,
		        result = COALESCE(NULLIF($4, ''), 'answered')
		    WHERE call_id = $1
		      AND dialed_at >= NOW() - INTERVAL '2 days'
		)
		SELECT COUNT(*) FROM upd`
	var n int64
	if err := r.pool.QueryRow(ctx, q, callID, durationMs, result, intentLevel).Scan(&n); err != nil {
		return 0, err
	}
	return n, nil
}

// MarkDNC 批量标记为 dnc
func (r *NumberRepo) MarkDNC(ctx context.Context, recordIDs []int64) error {
	if len(recordIDs) == 0 {
		return nil
	}
	const q = `UPDATE number_records SET status = 'dnc', last_result = 'dnc' WHERE record_id = ANY($1)`
	_, err := r.pool.Exec(ctx, q, recordIDs)
	return err
}

// InsertNumbers 批量插入号码（Admin API 导入时用）
func (r *NumberRepo) InsertNumbers(ctx context.Context, campaignID string, records []campaign.NumberRecord) (int, error) {
	if len(records) == 0 {
		return 0, nil
	}
	const q = `INSERT INTO number_records (campaign_id, phone, name, status) VALUES ($1, $2, $3, 'pending')`
	total := 0
	for _, rec := range records {
		if _, err := r.pool.Exec(ctx, q, campaignID, rec.Phone, rec.Name); err != nil {
			return total, fmt.Errorf("insert record: %w (phone=%s)", err, rec.Phone)
		}
		total++
	}
	return total, nil
}

// ImportNumbers 导入 CSV 格式号码文件路径（简化：直接用 records list）
func (r *NumberRepo) ImportNumbers(ctx context.Context, campaignID string, phones []string) (int, error) {
	if len(phones) == 0 {
		return 0, nil
	}
	recs := make([]campaign.NumberRecord, 0, len(phones))
	for _, p := range phones {
		recs = append(recs, campaign.NumberRecord{Phone: p})
	}
	return r.InsertNumbers(ctx, campaignID, recs)
}

// =============================================================================
// 任务号码池（M6）
// =============================================================================

// ImportFromGroup 把号码组内的号码复制进任务号码池（任务内按 phone 去重，黑名单跳过）。
// 返回 (插入数, 跳过数)。
func (r *NumberRepo) ImportFromGroup(ctx context.Context, campaignID, groupID string) (int, int, error) {
	// 显式 ::varchar 转换：同一个占位符同时出现在 INSERT 目标列与 WHERE 比较里，
	// 不写转换时 PG 会推断出冲突的类型（inconsistent types deduced for parameter）。
	const q = `
		WITH src AS (
		    SELECT DISTINCT ON (phone) phone, COALESCE(name, '') AS name
		    FROM number_records
		    WHERE group_id = $2::varchar AND status NOT IN ('dnc', 'do_not_call')
		    ORDER BY phone, record_id
		), ins AS (
		    INSERT INTO number_records (campaign_id, phone, name, status, group_id)
		    SELECT $1::varchar, s.phone, s.name, 'pending', $2::varchar
		    FROM src s
		    WHERE NOT EXISTS (
		        SELECT 1 FROM number_records t
		        WHERE t.campaign_id = $1::varchar AND t.phone = s.phone
		    )
		    RETURNING record_id
		)
		SELECT (SELECT COUNT(*) FROM ins), (SELECT COUNT(*) FROM src)`
	var inserted, total int
	if err := r.pool.QueryRow(ctx, q, campaignID, groupID).Scan(&inserted, &total); err != nil {
		return 0, 0, fmt.Errorf("import from group: %w", err)
	}
	return inserted, total - inserted, nil
}

// ListCampaignNumbers 任务号码池（分页/状态筛选/客户分类筛选/关键词）
func (r *NumberRepo) ListCampaignNumbers(ctx context.Context, campaignID, status, tag, keyword string, page, size int) (*Page[NumberRow], error) {
	if page <= 0 {
		page = 1
	}
	if size <= 0 || size > 500 {
		size = 50
	}
	where := `WHERE campaign_id = $1`
	args := []any{campaignID}
	if status != "" {
		args = append(args, status)
		where += fmt.Sprintf(" AND status = $%d", len(args))
	}
	if tag != "" {
		args = append(args, tag)
		where += fmt.Sprintf(" AND COALESCE(customer_tag, '') = $%d", len(args))
	}
	if keyword != "" {
		args = append(args, "%"+keyword+"%")
		where += fmt.Sprintf(" AND (phone LIKE $%d OR name LIKE $%d)", len(args), len(args))
	}

	var total int64
	if err := r.pool.QueryRow(ctx, `SELECT COUNT(*) FROM number_records `+where, args...).Scan(&total); err != nil {
		return nil, fmt.Errorf("count campaign numbers: %w", err)
	}
	args = append(args, size, (page-1)*size)
	rows, err := r.pool.Query(ctx, `
		SELECT record_id, group_id, phone, COALESCE(name,''), status, attempt, COALESCE(last_result,''),
		       COALESCE(duration_ms, 0), COALESCE(call_id, ''), COALESCE(customer_tag, '')
		FROM number_records `+where+`
		ORDER BY record_id DESC
		LIMIT $`+itoa(len(args)-1)+` OFFSET $`+itoa(len(args)), args...)
	if err != nil {
		return nil, fmt.Errorf("list campaign numbers: %w", err)
	}
	defer rows.Close()

	items := []NumberRow{}
	for rows.Next() {
		var n NumberRow
		if err := rows.Scan(&n.RecordID, &n.GroupID, &n.Phone, &n.Name, &n.Status, &n.Attempt, &n.LastResult,
			&n.DurationMS, &n.CallID, &n.CustomerTag); err != nil {
			return nil, fmt.Errorf("scan campaign number: %w", err)
		}
		items = append(items, n)
	}
	return &Page[NumberRow]{Items: items, Total: total, Page: page, PageSize: size}, rows.Err()
}

// CustomerRow 客户库一行（同一号码在租户内取最近一次通话记录）
type CustomerRow struct {
	Phone        string     `json:"phone"`
	Name         string     `json:"name"`
	CampaignID   string     `json:"campaign_id"`
	CampaignName string     `json:"campaign_name"`
	CustomerTag  string     `json:"customer_tag"`
	IntentLabel  string     `json:"intent_label"`
	Status       string     `json:"status"`
	DurationMS   int64      `json:"duration_ms"`
	LastResult   string     `json:"last_result"`
	LastDialAt   *time.Time `json:"last_dial_at"`
}

// customerBase 客户库取数：同号码按最近拨打时间去重（租户范围）
const customerBase = `
    SELECT DISTINCT ON (n.phone)
           n.phone,
           COALESCE(n.name, '')          AS name,
           n.campaign_id,
           c.name                        AS campaign_name,
           COALESCE(n.customer_tag, '')  AS customer_tag,
           COALESCE(n.intent_label, '')  AS intent_label,
           n.status,
           COALESCE(n.duration_ms, 0)    AS duration_ms,
           COALESCE(n.last_result, '')   AS last_result,
           n.last_dial_at
    FROM number_records n
    JOIN campaigns c ON c.campaign_id = n.campaign_id
    WHERE c.tenant_id = $1
      AND ($2 = '' OR c.campaign_id = $2)
      AND ($3 = '' OR n.phone LIKE '%' || $3 || '%' OR n.name LIKE '%' || $3 || '%')
    ORDER BY n.phone, n.last_dial_at DESC NULLS LAST, n.record_id DESC`

// ListCustomers 跨任务客户库：按分类 / 关键词 / 任务筛选，返回分页数据与分类汇总
func (r *NumberRepo) ListCustomers(ctx context.Context, tenantID, tag, keyword, campaignID string, page, size int) (*Page[CustomerRow], map[string]int64, error) {
	if page <= 0 {
		page = 1
	}
	if size <= 0 || size > 500 {
		size = 20
	}
	q := `WITH base AS (` + customerBase + `), filtered AS (
	        SELECT * FROM base WHERE ($4 = '' OR customer_tag = $4)
	      )
	      SELECT phone, name, campaign_id, campaign_name, customer_tag, intent_label, status,
	             duration_ms, last_result, last_dial_at, (SELECT COUNT(*) FROM filtered) AS total
	      FROM filtered
	      ORDER BY last_dial_at DESC NULLS LAST, phone
	      LIMIT $5 OFFSET $6`
	rows, err := r.pool.Query(ctx, q, tenantID, campaignID, keyword, tag, size, (page-1)*size)
	if err != nil {
		return nil, nil, fmt.Errorf("list customers: %w", err)
	}
	defer rows.Close()

	items := []CustomerRow{}
	var total int64
	for rows.Next() {
		var c CustomerRow
		if err := rows.Scan(&c.Phone, &c.Name, &c.CampaignID, &c.CampaignName, &c.CustomerTag,
			&c.IntentLabel, &c.Status, &c.DurationMS, &c.LastResult, &c.LastDialAt, &total); err != nil {
			return nil, nil, fmt.Errorf("scan customer: %w", err)
		}
		items = append(items, c)
	}
	if err := rows.Err(); err != nil {
		return nil, nil, err
	}

	// 分类汇总（不受当前分类筛选影响，供页面标签页展示）
	sumRows, err := r.pool.Query(ctx,
		`WITH base AS (`+customerBase+`)
		 SELECT customer_tag, COUNT(*) FROM base GROUP BY customer_tag`, tenantID, campaignID, keyword)
	if err != nil {
		return nil, nil, fmt.Errorf("customer summary: %w", err)
	}
	defer sumRows.Close()
	summary := map[string]int64{}
	for sumRows.Next() {
		var tagKey string
		var n int64
		if err := sumRows.Scan(&tagKey, &n); err != nil {
			return nil, nil, err
		}
		summary[tagKey] = n
	}
	return &Page[CustomerRow]{Items: items, Total: total, Page: page, PageSize: size}, summary, sumRows.Err()
}

// ResetCampaignPool 任务号码池重置为待拨（黑名单保持不变）
func (r *NumberRepo) ResetCampaignPool(ctx context.Context, campaignID string) (int64, error) {
	ct, err := r.pool.Exec(ctx, `
		UPDATE number_records
		SET status = 'pending', attempt = 0, last_result = '', next_dial_at = NULL
		WHERE campaign_id = $1 AND status NOT IN ('dnc', 'do_not_call')`, campaignID)
	if err != nil {
		return 0, fmt.Errorf("reset campaign pool: %w", err)
	}
	return ct.RowsAffected(), nil
}

// =============================================================================
// DNCRepo — dnc_records 表访问
// =============================================================================

type DNCRepo struct {
	pool *pgxpool.Pool
}

func NewDNCRepo(pool *pgxpool.Pool) *DNCRepo {
	return &DNCRepo{pool: pool}
}

// IsDNC 检查号码是否在 DNC 列表（tenant 级优先 → 全局兜底 tenant_id 为空）
func (r *DNCRepo) IsDNC(ctx context.Context, tenantID, phone string) (bool, error) {
	const q = `SELECT EXISTS(
		SELECT 1 FROM dnc_records
		WHERE phone = $1 AND (tenant_id = $2 OR tenant_id = '')
	)`
	var exists bool
	if err := r.pool.QueryRow(ctx, q, phone, tenantID).Scan(&exists); err != nil {
		return false, fmt.Errorf("is dnc: %w", err)
	}
	return exists, nil
}

// AddDNC 批量加入 DNC
func (r *DNCRepo) AddDNC(ctx context.Context, tenantID string, phones []string) (int, error) {
	const q = `INSERT INTO dnc_records (phone, tenant_id) VALUES ($1, $2)
		ON CONFLICT (phone) DO NOTHING`
	total := 0
	for _, p := range phones {
		if _, err := r.pool.Exec(ctx, q, p, tenantID); err != nil {
			return total, fmt.Errorf("add dnc %s: %w", p, err)
		}
		total++
	}
	return total, nil
}

// RemoveDNC 移除单个号码
func (r *DNCRepo) RemoveDNC(ctx context.Context, phone string) error {
	_, err := r.pool.Exec(ctx, `DELETE FROM dnc_records WHERE phone = $1`, phone)
	return err
}
