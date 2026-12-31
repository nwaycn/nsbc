// 分区维护：number_call_attempts（话单，按 dialed_at）与 call_logs（逐轮对话，按 created_at）
// 都按 Asia/Shanghai 自然日做范围分区，自动预建未来分区并清理超期分区。
//
// 为什么要分区：外呼话单与逐轮对话每天可能数百万行，单表会迅速膨胀（VACUUM/索引维护成本高、
// 删除历史数据产生大量死元组）。按天分区后：
//   - 按天/按通查询只扫对应分区（裁剪）
//   - 过期数据 DROP PARTITION，秒级且无膨胀
package pg

import (
	"context"
	"fmt"
	"log/slog"
	"os"
	"strconv"
	"strings"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
)

// 分区维护默认值（可用环境变量覆盖）
const (
	defaultAheadDays     = 7  // 预建未来 N 天分区（含昨天）
	defaultRetentionDays = 90 // 话单/对话保留天数，超期分区整表删除
)

// callPartitionConfig 读分区维护配置
func callPartitionConfig() (aheadDays, retentionDays int) {
	aheadDays, retentionDays = defaultAheadDays, defaultRetentionDays
	if v, err := strconv.Atoi(os.Getenv("AI_CDR_AHEAD_DAYS")); err == nil && v >= 1 && v <= 60 {
		aheadDays = v
	}
	if v, err := strconv.Atoi(os.Getenv("AI_CDR_RETENTION_DAYS")); err == nil && v >= 7 && v <= 3650 {
		retentionDays = v
	}
	return aheadDays, retentionDays
}

// MaintainCallPartitions 预建 [昨天, 今天+aheadDays] 的分区，并删除早于保留期的分区。
// 幂等，可重复调用；内部按 Asia/Shanghai 自然日切分。
// 单天建分区失败（例如 default 分区里已有当日数据冲突）只跳过该天，不影响其它天。
func MaintainCallPartitions(ctx context.Context, pool *pgxpool.Pool) error {
	aheadDays, retentionDays := callPartitionConfig()
	var errs []string

	for d := -1; d <= aheadDays; d++ {
		var day time.Time
		// 自然日交给 PG 算，避免本地时区/夏令时误差
		if err := pool.QueryRow(ctx,
			`SELECT (NOW() AT TIME ZONE 'Asia/Shanghai')::date + $1::int`, d).Scan(&day); err != nil {
			return fmt.Errorf("resolve partition day: %w", err)
		}
		if _, err := pool.Exec(ctx, `SELECT create_call_attempt_partition($1)`, day); err != nil {
			errs = append(errs, fmt.Sprintf("call_attempt %s: %v", day.Format("20060102"), err))
		}
		if _, err := pool.Exec(ctx, `SELECT create_call_log_partition($1)`, day); err != nil {
			errs = append(errs, fmt.Sprintf("call_log %s: %v", day.Format("20060102"), err))
		}
	}

	const dropQ = `
		SELECT drop_call_attempt_partitions_before(
		    (NOW() AT TIME ZONE 'Asia/Shanghai')::date - $1::int)`
	var dropped int
	if err := pool.QueryRow(ctx, dropQ, retentionDays).Scan(&dropped); err != nil {
		errs = append(errs, fmt.Sprintf("drop call_attempt partitions: %v", err))
	} else if dropped > 0 {
		slog.Info("call partitions dropped", "table", "number_call_attempts",
			"count", dropped, "retention_days", retentionDays)
	}

	const dropLogQ = `
		SELECT drop_call_log_partitions_before(
		    (NOW() AT TIME ZONE 'Asia/Shanghai')::date - $1::int)`
	if err := pool.QueryRow(ctx, dropLogQ, retentionDays).Scan(&dropped); err != nil {
		errs = append(errs, fmt.Sprintf("drop call_log partitions: %v", err))
	} else if dropped > 0 {
		slog.Info("call partitions dropped", "table", "call_logs",
			"count", dropped, "retention_days", retentionDays)
	}

	if len(errs) > 0 {
		return fmt.Errorf("%s", strings.Join(errs, "; "))
	}
	return nil
}

// RunCallPartitionMaintenance 启动即维护一次，之后每 6 小时一次（直到 ctx 结束）。
func RunCallPartitionMaintenance(ctx context.Context, pool *pgxpool.Pool) {
	run := func() {
		mctx, cancel := context.WithTimeout(ctx, 30*time.Second)
		defer cancel()
		if err := MaintainCallPartitions(mctx, pool); err != nil {
			slog.Warn("call partition maintenance failed", "err", err)
		}
	}
	run()

	ticker := time.NewTicker(6 * time.Hour)
	defer ticker.Stop()
	for {
		select {
		case <-ctx.Done():
			return
		case <-ticker.C:
			run()
		}
	}
}
