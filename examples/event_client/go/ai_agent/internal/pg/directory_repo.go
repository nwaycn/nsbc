// Package pg — NSBC 转人工目录仓储（REQ-AI-DIRECTORY-001）
//
// 缓存 nsbc-web /ext/v1/extensions、/ext/v1/queues 的只读快照，供：
//   1) 编辑器下拉候选（分机 / 座席组）
//   2) 保存话术时的存在性软校验
//   3) 存量脏目标（如已删除的 sales_team）体检
//
// 运行期转接仍以 C 侧为准，本表不参与选路。
package pg

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// DirectoryRepo — nsbc_extensions / nsbc_agent_groups / nsbc_directory_sync
type DirectoryRepo struct {
	pool *pgxpool.Pool
}

func NewDirectoryRepo(pool *pgxpool.Pool) *DirectoryRepo {
	return &DirectoryRepo{pool: pool}
}

// NsbcExtension — 一条分机快照
type NsbcExtension struct {
	Extension   string    `json:"extension"`
	Realm       string    `json:"realm"`
	Enabled     bool      `json:"enabled"`
	ExtType     string    `json:"ext_type"`
	Clip        string    `json:"clip"`
	Description string    `json:"description"`
	SyncedAt    time.Time `json:"synced_at,omitempty"`
}

// NsbcGroupMember — 队列成员（座席）
type NsbcGroupMember struct {
	Extension string `json:"extension"`
	Weight    int64  `json:"weight"`
	Enabled   bool   `json:"enabled"`
}

// NsbcAgentGroup — 一条分机队列（座席组）快照
type NsbcAgentGroup struct {
	Name         string            `json:"name"`
	Enabled      bool              `json:"enabled"`
	RingStrategy string            `json:"ring_strategy"`
	MaxWaitSec   int64             `json:"max_wait_sec"`
	WrapTimeS    int64             `json:"wrap_time_s"`
	RequireSkill string            `json:"require_skill"`
	Overflow     string            `json:"overflow"`
	MohSound     string            `json:"moh_sound"`
	Description  string            `json:"description"`
	Members      []NsbcGroupMember `json:"members"`
	SyncedAt     time.Time         `json:"synced_at,omitempty"`
}

// DirectorySyncStatus — 最近一次同步结果
type DirectorySyncStatus struct {
	TenantID   string    `json:"tenant_id"`
	SyncedAt   time.Time `json:"synced_at"`
	ExtCount   int64     `json:"ext_count"`
	GroupCount int64     `json:"group_count"`
	LastError  string    `json:"last_error"`
}

// ListExtensions 读缓存分机（keyword 匹配分机号/描述）
func (r *DirectoryRepo) ListExtensions(
	ctx context.Context, tenantID, keyword string, enabledOnly bool,
) ([]NsbcExtension, error) {
	sql := `SELECT extension, realm, enabled, ext_type, clip, description, synced_at
	          FROM nsbc_extensions WHERE tenant_id = $1`
	args := []any{tenantID}
	if enabledOnly {
		sql += ` AND enabled = TRUE`
	}
	if keyword != "" {
		args = append(args, "%"+keyword+"%")
		sql += fmt.Sprintf(` AND (extension ILIKE $%d OR description ILIKE $%d)`, len(args), len(args))
	}
	sql += ` ORDER BY extension`

	rows, err := r.pool.Query(ctx, sql, args...)
	if err != nil {
		return nil, fmt.Errorf("list nsbc extensions: %w", err)
	}
	defer rows.Close()

	out := []NsbcExtension{}
	for rows.Next() {
		var e NsbcExtension
		if err := rows.Scan(&e.Extension, &e.Realm, &e.Enabled, &e.ExtType,
			&e.Clip, &e.Description, &e.SyncedAt); err != nil {
			return nil, fmt.Errorf("scan nsbc extension: %w", err)
		}
		out = append(out, e)
	}
	return out, rows.Err()
}

// ListGroups 读缓存座席组（keyword 匹配组名/说明）
func (r *DirectoryRepo) ListGroups(
	ctx context.Context, tenantID, keyword string, enabledOnly bool,
) ([]NsbcAgentGroup, error) {
	sql := `SELECT name, enabled, ring_strategy, max_wait_sec, wrap_time_s,
	               require_skill, overflow, moh_sound, description, members_json, synced_at
	          FROM nsbc_agent_groups WHERE tenant_id = $1`
	args := []any{tenantID}
	if enabledOnly {
		sql += ` AND enabled = TRUE`
	}
	if keyword != "" {
		args = append(args, "%"+keyword+"%")
		sql += fmt.Sprintf(` AND (name ILIKE $%d OR description ILIKE $%d)`, len(args), len(args))
	}
	sql += ` ORDER BY name`

	rows, err := r.pool.Query(ctx, sql, args...)
	if err != nil {
		return nil, fmt.Errorf("list nsbc agent groups: %w", err)
	}
	defer rows.Close()

	out := []NsbcAgentGroup{}
	for rows.Next() {
		var g NsbcAgentGroup
		var membersRaw []byte
		if err := rows.Scan(&g.Name, &g.Enabled, &g.RingStrategy, &g.MaxWaitSec, &g.WrapTimeS,
			&g.RequireSkill, &g.Overflow, &g.MohSound, &g.Description, &membersRaw, &g.SyncedAt); err != nil {
			return nil, fmt.Errorf("scan nsbc agent group: %w", err)
		}
		g.Members = []NsbcGroupMember{}
		if len(membersRaw) > 0 {
			_ = json.Unmarshal(membersRaw, &g.Members)
		}
		out = append(out, g)
	}
	return out, rows.Err()
}

// Replace 用最新快照整体替换某租户的目录（事务内 DELETE + INSERT，
// 读者要么看到旧快照、要么看到新快照，不会看到半截）。
func (r *DirectoryRepo) Replace(
	ctx context.Context, tenantID string, nsbcTenantID int64,
	exts []NsbcExtension, groups []NsbcAgentGroup,
) error {
	tx, err := r.pool.Begin(ctx)
	if err != nil {
		return fmt.Errorf("begin directory replace: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	if _, err := tx.Exec(ctx, `DELETE FROM nsbc_extensions WHERE tenant_id = $1`, tenantID); err != nil {
		return fmt.Errorf("clear nsbc extensions: %w", err)
	}
	for _, e := range exts {
		extType := e.ExtType
		if extType == "" {
			extType = "internal"
		}
		if _, err := tx.Exec(ctx,
			`INSERT INTO nsbc_extensions
			   (tenant_id, nsbc_tenant_id, extension, realm, enabled, ext_type, clip, description, synced_at)
			 VALUES ($1, $2, $3, $4, $5, $6, $7, $8, NOW())
			 ON CONFLICT (tenant_id, realm, extension) DO UPDATE
			   SET nsbc_tenant_id = EXCLUDED.nsbc_tenant_id,
			       enabled = EXCLUDED.enabled, ext_type = EXCLUDED.ext_type,
			       clip = EXCLUDED.clip, description = EXCLUDED.description,
			       synced_at = NOW()`,
			tenantID, nsbcTenantID, e.Extension, e.Realm, e.Enabled, extType, e.Clip, e.Description,
		); err != nil {
			return fmt.Errorf("upsert nsbc extension %s: %w", e.Extension, err)
		}
	}

	if _, err := tx.Exec(ctx, `DELETE FROM nsbc_agent_groups WHERE tenant_id = $1`, tenantID); err != nil {
		return fmt.Errorf("clear nsbc agent groups: %w", err)
	}
	for _, g := range groups {
		members := g.Members
		if members == nil {
			members = []NsbcGroupMember{}
		}
		raw, err := json.Marshal(members)
		if err != nil {
			return fmt.Errorf("marshal members of %s: %w", g.Name, err)
		}
		if _, err := tx.Exec(ctx,
			`INSERT INTO nsbc_agent_groups
			   (tenant_id, nsbc_tenant_id, name, enabled, ring_strategy, max_wait_sec, wrap_time_s,
			    require_skill, overflow, moh_sound, description, members_json, synced_at)
			 VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12::jsonb, NOW())
			 ON CONFLICT (tenant_id, name) DO UPDATE
			   SET nsbc_tenant_id = EXCLUDED.nsbc_tenant_id,
			       enabled = EXCLUDED.enabled, ring_strategy = EXCLUDED.ring_strategy,
			       max_wait_sec = EXCLUDED.max_wait_sec, wrap_time_s = EXCLUDED.wrap_time_s,
			       require_skill = EXCLUDED.require_skill, overflow = EXCLUDED.overflow,
			       moh_sound = EXCLUDED.moh_sound, description = EXCLUDED.description,
			       members_json = EXCLUDED.members_json, synced_at = NOW()`,
			tenantID, nsbcTenantID, g.Name, g.Enabled, g.RingStrategy, g.MaxWaitSec, g.WrapTimeS,
			g.RequireSkill, g.Overflow, g.MohSound, g.Description, string(raw),
		); err != nil {
			return fmt.Errorf("upsert nsbc agent group %s: %w", g.Name, err)
		}
	}

	if err := tx.Commit(ctx); err != nil {
		return fmt.Errorf("commit directory replace: %w", err)
	}
	return nil
}

// SetSyncResult 记录一次同步结果（成功/失败都写，供页面展示时效与错误）
func (r *DirectoryRepo) SetSyncResult(
	ctx context.Context, tenantID string, extCount, groupCount int, errMsg string,
) error {
	_, err := r.pool.Exec(ctx,
		`INSERT INTO nsbc_directory_sync (tenant_id, synced_at, ext_count, group_count, last_error)
		 VALUES ($1, NOW(), $2, $3, $4)
		 ON CONFLICT (tenant_id) DO UPDATE
		   SET synced_at = NOW(), ext_count = EXCLUDED.ext_count,
		       group_count = EXCLUDED.group_count, last_error = EXCLUDED.last_error`,
		tenantID, extCount, groupCount, errMsg)
	if err != nil {
		return fmt.Errorf("set directory sync result: %w", err)
	}
	return nil
}

// SyncStatus 读最近一次同步结果；无记录时返回 nil
func (r *DirectoryRepo) SyncStatus(
	ctx context.Context, tenantID string,
) (*DirectorySyncStatus, error) {
	var s DirectorySyncStatus
	err := r.pool.QueryRow(ctx,
		`SELECT tenant_id, synced_at, ext_count, group_count, last_error
		   FROM nsbc_directory_sync WHERE tenant_id = $1`, tenantID,
	).Scan(&s.TenantID, &s.SyncedAt, &s.ExtCount, &s.GroupCount, &s.LastError)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return nil, nil
		}
		return nil, fmt.Errorf("get directory sync status: %w", err)
	}
	return &s, nil
}

// HasGroup 缓存里是否存在该座席组（不做 enabled 过滤——存在即不算脏配置）
func (r *DirectoryRepo) HasGroup(ctx context.Context, tenantID, name string) (bool, error) {
	var ok bool
	err := r.pool.QueryRow(ctx,
		`SELECT EXISTS (SELECT 1 FROM nsbc_agent_groups WHERE tenant_id = $1 AND name = $2)`,
		tenantID, name,
	).Scan(&ok)
	if err != nil {
		return false, fmt.Errorf("check nsbc agent group %s: %w", name, err)
	}
	return ok, nil
}

// HasExtension 缓存里是否存在该分机
func (r *DirectoryRepo) HasExtension(ctx context.Context, tenantID, ext string) (bool, error) {
	var ok bool
	err := r.pool.QueryRow(ctx,
		`SELECT EXISTS (SELECT 1 FROM nsbc_extensions WHERE tenant_id = $1 AND extension = $2)`,
		tenantID, ext,
	).Scan(&ok)
	if err != nil {
		return false, fmt.Errorf("check nsbc extension %s: %w", ext, err)
	}
	return ok, nil
}
