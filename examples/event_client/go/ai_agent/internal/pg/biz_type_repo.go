// Package pg — 业务类型字典仓储（biz_types，两级：业务大类 → 业务细分）
//
// 为什么单独一个仓储（不复用通用 CRUD）：
//   - 需要带「场景引用计数」的列表（scenarios.biz_category / biz_grade 按名称引用）
//   - 需要服务端计算 path（edu.k12）并保证编码唯一
//   - 需要删除保护：被场景引用 / 有下级细分时不允许删除，只能停用
package pg

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// 业务类型治理维度的错误（admin 层据此映射 HTTP 状态码）
var (
	ErrBizTypeNotFound     = errors.New("biz type not found")
	ErrBizTypeCodeConflict = errors.New("biz type code conflict")
	ErrBizTypeNameConflict = errors.New("biz type name conflict")
	ErrBizTypeHasChildren  = errors.New("biz type has children")
	ErrBizTypeReferenced   = errors.New("biz type referenced by scenarios")
)

// BizTypeInfo — 业务类型（含治理字段 + 引用计数）
type BizTypeInfo struct {
	BizID            string    `json:"biz_id"`
	TenantID         string    `json:"tenant_id"`
	Name             string    `json:"name"`
	ParentID         *string   `json:"parent_id,omitempty"`
	Level            int       `json:"level"`
	Code             *string   `json:"code,omitempty"`
	Path             *string   `json:"path,omitempty"`
	Direction        string    `json:"direction"`
	Purpose          *string   `json:"purpose,omitempty"`
	IsMarketing      bool      `json:"is_marketing"`
	NeedConsent      bool      `json:"need_consent"`
	ComplianceLevel  string    `json:"compliance_level"`
	Tags             []string  `json:"tags"`
	Channels         []string  `json:"channels"`
	CallWindow       *string   `json:"call_window,omitempty"`
	MaxCallsPerDay   int       `json:"max_calls_per_day"`
	RedialIntervalMin int      `json:"redial_interval_min"`
	OptoutPolicy     string    `json:"optout_policy"`
	DefaultTransfer  *string   `json:"default_transfer,omitempty"`
	FallbackStrategy string    `json:"fallback_strategy"`
	Scope            string    `json:"scope"`
	SortOrder        int       `json:"sort_order"`
	Enabled          bool      `json:"enabled"`
	Remark           *string   `json:"remark,omitempty"`
	RefCount         int       `json:"ref_count"`
	CreatedAt        time.Time `json:"created_at"`
	UpdatedAt        time.Time `json:"updated_at"`
}

// BizTypeInput — 新建/修改入参（指针 = 可选，空值不覆盖默认）
type BizTypeInput struct {
	BizID             string   `json:"biz_id"`
	ParentID          *string  `json:"parent_id"`
	Name              string   `json:"name"`
	Code              *string  `json:"code"`
	Direction         string   `json:"direction"`
	Purpose           *string  `json:"purpose"`
	IsMarketing       bool     `json:"is_marketing"`
	NeedConsent       bool     `json:"need_consent"`
	ComplianceLevel   string   `json:"compliance_level"`
	Tags              []string `json:"tags"`
	Channels          []string `json:"channels"`
	CallWindow        *string  `json:"call_window"`
	MaxCallsPerDay    int      `json:"max_calls_per_day"`
	RedialIntervalMin int      `json:"redial_interval_min"`
	OptoutPolicy      string   `json:"optout_policy"`
	DefaultTransfer   *string  `json:"default_transfer"`
	FallbackStrategy  string   `json:"fallback_strategy"`
	SortOrder         int      `json:"sort_order"`
	Enabled           *bool    `json:"enabled"`
	Remark            *string  `json:"remark"`
}

// BizTypeRef — 引用该业务类型的话术模板（scenarios）
type BizTypeRef struct {
	ScenarioID  string    `json:"scenario_id"`
	Name        string    `json:"name"`
	DisplayName *string   `json:"display_name,omitempty"`
	Kind        *string   `json:"kind,omitempty"`
	Mode        *string   `json:"mode,omitempty"`
	BizCategory *string   `json:"biz_category,omitempty"`
	BizGrade    *string   `json:"biz_grade,omitempty"`
	Enabled     bool      `json:"enabled"`
	UpdatedAt   time.Time `json:"updated_at"`
}

// BizTypeRepo — biz_types 专用仓储
type BizTypeRepo struct {
	pool *pgxpool.Pool
}

func NewBizTypeRepo(pool *pgxpool.Pool) *BizTypeRepo {
	return &BizTypeRepo{pool: pool}
}

// bizTypeSelect — 统一 SELECT 片段（含场景引用计数）
// 引用计数按名称统计：scenarios.biz_category 命中大类名，biz_grade 命中细分名
const bizTypeSelect = `
SELECT b.biz_id, b.tenant_id, b.name, b.parent_id, b.level, b.code, b.path, b.direction,
       b.purpose, COALESCE(b.is_marketing, FALSE), COALESCE(b.need_consent, TRUE),
       COALESCE(b.compliance_level, 'low'), COALESCE(b.tags, '[]'::jsonb), COALESCE(b.channels, '["voice"]'::jsonb),
       b.call_window, COALESCE(b.max_calls_per_day, 3), COALESCE(b.redial_interval_min, 240),
       COALESCE(b.optout_policy, 'global'), b.default_transfer, COALESCE(b.fallback_strategy, 'transfer'),
       COALESCE(b.scope, 'tenant'), COALESCE(b.sort_order, 100), COALESCE(b.enabled, TRUE), b.remark,
       COALESCE(r.cnt, 0)::int AS ref_count, b.created_at, b.updated_at
FROM biz_types b
LEFT JOIN (
    SELECT nm AS name, COUNT(*) AS cnt FROM (
        SELECT biz_category AS nm FROM scenarios WHERE tenant_id = $1 AND COALESCE(biz_category, '') <> ''
        UNION ALL
        SELECT biz_grade FROM scenarios WHERE tenant_id = $1 AND COALESCE(biz_grade, '') <> ''
    ) s GROUP BY nm
) r ON r.name = b.name`

func scanBizType(row pgx.Row) (*BizTypeInfo, error) {
	var b BizTypeInfo
	var tagsRaw, channelsRaw []byte
	err := row.Scan(&b.BizID, &b.TenantID, &b.Name, &b.ParentID, &b.Level, &b.Code, &b.Path, &b.Direction,
		&b.Purpose, &b.IsMarketing, &b.NeedConsent,
		&b.ComplianceLevel, &tagsRaw, &channelsRaw,
		&b.CallWindow, &b.MaxCallsPerDay, &b.RedialIntervalMin,
		&b.OptoutPolicy, &b.DefaultTransfer, &b.FallbackStrategy,
		&b.Scope, &b.SortOrder, &b.Enabled, &b.Remark,
		&b.RefCount, &b.CreatedAt, &b.UpdatedAt)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return nil, ErrBizTypeNotFound
		}
		return nil, fmt.Errorf("scan biz type: %w", err)
	}
	b.Tags = decodeStrArray(tagsRaw)
	b.Channels = decodeStrArray(channelsRaw)
	return &b, nil
}

// decodeStrArray — JSONB 数组容错解码（历史数据可能是 null/字符串）
func decodeStrArray(raw []byte) []string {
	if len(raw) == 0 {
		return []string{}
	}
	var out []string
	if err := json.Unmarshal(raw, &out); err != nil || out == nil {
		return []string{}
	}
	return out
}

// List 列出某租户全部业务类型（含停用），按层级 + 排序返回
func (r *BizTypeRepo) List(ctx context.Context, tenantID string) ([]BizTypeInfo, error) {
	rows, err := r.pool.Query(ctx, bizTypeSelect+` WHERE b.tenant_id = $1
ORDER BY b.level, COALESCE(b.sort_order, 100), b.name`, tenantID)
	if err != nil {
		return nil, fmt.Errorf("list biz types: %w", err)
	}
	defer rows.Close()

	out := make([]BizTypeInfo, 0, 64)
	for rows.Next() {
		b, err := scanBizType(rows)
		if err != nil {
			return nil, err
		}
		out = append(out, *b)
	}
	return out, rows.Err()
}

// Get 取单条（校验租户归属）
func (r *BizTypeRepo) Get(ctx context.Context, tenantID, bizID string) (*BizTypeInfo, error) {
	return scanBizType(r.pool.QueryRow(ctx, bizTypeSelect+` WHERE b.tenant_id = $1 AND b.biz_id = $2`, tenantID, bizID))
}

// 默认值兜底：前端没填的维度落库时补默认，避免 NULL 语义混乱
func normalizeBizTypeInput(in *BizTypeInput) {
	in.Name = strings.TrimSpace(in.Name)
	if in.Direction == "" {
		in.Direction = "outbound"
	}
	if in.ComplianceLevel == "" {
		in.ComplianceLevel = "low"
	}
	if in.OptoutPolicy == "" {
		in.OptoutPolicy = "global"
	}
	if in.FallbackStrategy == "" {
		in.FallbackStrategy = "transfer"
	}
	if in.Channels == nil || len(in.Channels) == 0 {
		in.Channels = []string{"voice"}
	}
	if in.Tags == nil {
		in.Tags = []string{}
	}
	if in.MaxCallsPerDay <= 0 {
		in.MaxCallsPerDay = 3
	}
	if in.RedialIntervalMin <= 0 {
		in.RedialIntervalMin = 240
	}
	if in.SortOrder <= 0 {
		in.SortOrder = 100
	}
	if in.Code != nil {
		c := strings.TrimSpace(*in.Code)
		if c == "" {
			in.Code = nil
		} else {
			in.Code = &c
		}
	}
}

func newBizID() string {
	buf := make([]byte, 5)
	if _, err := rand.Read(buf); err != nil {
		return fmt.Sprintf("bt_%d", time.Now().UnixNano())
	}
	return "bt_" + hex.EncodeToString(buf)
}

// Save 新建或修改业务类型，服务端负责 level / path 推导与编码唯一校验
func (r *BizTypeRepo) Save(ctx context.Context, tenantID string, in BizTypeInput) (*BizTypeInfo, error) {
	normalizeBizTypeInput(&in)
	if in.Name == "" {
		return nil, errors.New("name required")
	}

	// 1) 上级大类（决定 level 与 path 前缀）
	var parentPath string
	level := 1
	if in.ParentID != nil && strings.TrimSpace(*in.ParentID) != "" {
		var pCode, pPath *string
		err := r.pool.QueryRow(ctx,
			`SELECT code, path FROM biz_types WHERE tenant_id = $1 AND biz_id = $2 AND parent_id IS NULL`,
			tenantID, *in.ParentID).Scan(&pCode, &pPath)
		if err != nil {
			if errors.Is(err, pgx.ErrNoRows) {
				return nil, errors.New("上级大类不存在")
			}
			return nil, fmt.Errorf("load parent biz type: %w", err)
		}
		level = 2
		if pPath != nil {
			parentPath = *pPath
		} else if pCode != nil {
			parentPath = *pCode
		} else {
			parentPath = *in.ParentID
		}
	} else {
		in.ParentID = nil
	}

	// 2) 编码唯一（同租户内，细分编码是全路径的稳定锚点）
	if in.Code != nil {
		var dup string
		err := r.pool.QueryRow(ctx,
			`SELECT biz_id FROM biz_types WHERE tenant_id = $1 AND code = $2 AND biz_id <> $3 LIMIT 1`,
			tenantID, *in.Code, in.BizID).Scan(&dup)
		if err == nil {
			return nil, ErrBizTypeCodeConflict
		}
		if !errors.Is(err, pgx.ErrNoRows) {
			return nil, fmt.Errorf("check code: %w", err)
		}
	}

	// 3) path：大类 = 编码；细分 = 父级 path + '.' + 细分编码（无编码时退回主键，保证路径唯一）
	if in.BizID == "" {
		in.BizID = newBizID()
	}
	segment := in.BizID
	if in.Code != nil {
		segment = *in.Code
	}
	path := segment
	if level == 2 {
		path = parentPath + "." + segment
	}

	tagsJSON, _ := json.Marshal(in.Tags)
	channelsJSON, _ := json.Marshal(in.Channels)
	enabled := true
	if in.Enabled != nil {
		enabled = *in.Enabled
	}

	// 4) 更新已有 / 插入新行（scope 不改：系统预置还是租户自建由创建时决定）
	tag, err := r.pool.Exec(ctx, `
		UPDATE biz_types SET name=$1, parent_id=$2, level=$3, code=$4, path=$5, direction=$6,
			purpose=$7, is_marketing=$8, need_consent=$9, compliance_level=$10,
			tags=$11::jsonb, channels=$12::jsonb, call_window=$13, max_calls_per_day=$14,
			redial_interval_min=$15, optout_policy=$16, default_transfer=$17, fallback_strategy=$18,
			sort_order=$19, enabled=$20, remark=$21, updated_at=NOW()
		WHERE tenant_id=$22 AND biz_id=$23`,
		in.Name, in.ParentID, level, in.Code, path, in.Direction,
		in.Purpose, in.IsMarketing, in.NeedConsent, in.ComplianceLevel,
		string(tagsJSON), string(channelsJSON), in.CallWindow, in.MaxCallsPerDay,
		in.RedialIntervalMin, in.OptoutPolicy, in.DefaultTransfer, in.FallbackStrategy,
		in.SortOrder, enabled, in.Remark, tenantID, in.BizID)
	if err != nil {
		return nil, mapBizTypePGError(err)
	}
	if tag.RowsAffected() == 0 {
		_, err = r.pool.Exec(ctx, `
			INSERT INTO biz_types (biz_id, tenant_id, name, parent_id, level, code, path, direction,
				purpose, is_marketing, need_consent, compliance_level, tags, channels,
				call_window, max_calls_per_day, redial_interval_min, optout_policy, default_transfer,
				fallback_strategy, scope, sort_order, enabled, remark)
			VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13::jsonb,$14::jsonb,
				$15,$16,$17,$18,$19,$20,'tenant',$21,$22,$23)`,
			in.BizID, tenantID, in.Name, in.ParentID, level, in.Code, path, in.Direction,
			in.Purpose, in.IsMarketing, in.NeedConsent, in.ComplianceLevel,
			string(tagsJSON), string(channelsJSON), in.CallWindow, in.MaxCallsPerDay,
			in.RedialIntervalMin, in.OptoutPolicy, in.DefaultTransfer, in.FallbackStrategy,
			in.SortOrder, enabled, in.Remark)
		if err != nil {
			return nil, mapBizTypePGError(err)
		}
	} else if level == 1 {
		// 大类编码/名称变了 → 下级细分的 path 同步刷新
		if _, err := r.pool.Exec(ctx, `
			UPDATE biz_types c SET path = $3 || '.' || COALESCE(NULLIF(c.code, ''), c.biz_id), updated_at = NOW()
			WHERE c.tenant_id = $1 AND c.parent_id = $2`, tenantID, in.BizID, path); err != nil {
			return nil, fmt.Errorf("refresh child paths: %w", err)
		}
	}

	return r.Get(ctx, tenantID, in.BizID)
}

// mapBizTypePGError — 唯一索引冲突转业务错误
func mapBizTypePGError(err error) error {
	msg := err.Error()
	if strings.Contains(msg, "uq_biz_types_code") {
		return ErrBizTypeCodeConflict
	}
	if strings.Contains(msg, "uq_biz_types_name") {
		return ErrBizTypeNameConflict
	}
	return fmt.Errorf("save biz type: %w", err)
}

// SetEnabled — 启停（被引用时唯一允许的「下线」手段）
func (r *BizTypeRepo) SetEnabled(ctx context.Context, tenantID, bizID string, enabled bool) error {
	tag, err := r.pool.Exec(ctx,
		`UPDATE biz_types SET enabled = $3, updated_at = NOW() WHERE tenant_id = $1 AND biz_id = $2`,
		tenantID, bizID, enabled)
	if err != nil {
		return fmt.Errorf("toggle biz type: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return ErrBizTypeNotFound
	}
	return nil
}

// Delete — 删除保护：有细分 / 被场景引用时拒绝（调用方给 409，引导停用）
func (r *BizTypeRepo) Delete(ctx context.Context, tenantID, bizID string) error {
	var name string
	var children int
	var refCount int
	err := r.pool.QueryRow(ctx, `
		SELECT b.name,
		       (SELECT COUNT(*) FROM biz_types c WHERE c.tenant_id = b.tenant_id AND c.parent_id = b.biz_id),
		       (SELECT COUNT(*) FROM scenarios s
		         WHERE s.tenant_id = b.tenant_id AND (s.biz_category = b.name OR s.biz_grade = b.name))
		FROM biz_types b WHERE b.tenant_id = $1 AND b.biz_id = $2`, tenantID, bizID).Scan(&name, &children, &refCount)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return ErrBizTypeNotFound
		}
		return fmt.Errorf("inspect biz type: %w", err)
	}
	if children > 0 {
		return ErrBizTypeHasChildren
	}
	if refCount > 0 {
		return ErrBizTypeReferenced
	}
	if _, err := r.pool.Exec(ctx,
		`DELETE FROM biz_types WHERE tenant_id = $1 AND biz_id = $2`, tenantID, bizID); err != nil {
		return fmt.Errorf("delete biz type: %w", err)
	}
	return nil
}

// ListRefs — 反查：哪些话术模板（场景）在业务大类/细分里引用了它
func (r *BizTypeRepo) ListRefs(ctx context.Context, tenantID, name string) ([]BizTypeRef, error) {
	rows, err := r.pool.Query(ctx, `
		SELECT scenario_id, name, display_name, kind, mode, biz_category, biz_grade,
		       COALESCE(enabled, TRUE), updated_at
		FROM scenarios
		WHERE tenant_id = $1 AND (biz_category = $2 OR biz_grade = $2)
		ORDER BY updated_at DESC LIMIT 200`, tenantID, name)
	if err != nil {
		return nil, fmt.Errorf("list biz type refs: %w", err)
	}
	defer rows.Close()

	out := make([]BizTypeRef, 0, 8)
	for rows.Next() {
		var s BizTypeRef
		if err := rows.Scan(&s.ScenarioID, &s.Name, &s.DisplayName, &s.Kind, &s.Mode,
			&s.BizCategory, &s.BizGrade, &s.Enabled, &s.UpdatedAt); err != nil {
			return nil, fmt.Errorf("scan biz type ref: %w", err)
		}
		out = append(out, s)
	}
	return out, rows.Err()
}

// BizTypeSeedVersion — 当前代码内置的种子数据版本（pg.go 用它决定是否跑增量补种）
const BizTypeSeedVersion = 2

// SeedVersion 读取种子版本（seed_state.seed_key = 'biz_types'）
func SeedVersion(ctx context.Context, pool *pgxpool.Pool, key string) (int, error) {
	var v int
	err := pool.QueryRow(ctx, `SELECT version FROM seed_state WHERE seed_key = $1`, key).Scan(&v)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return 0, nil
		}
		return 0, fmt.Errorf("read seed version: %w", err)
	}
	return v, nil
}

// SetSeedVersion 写入种子版本
func SetSeedVersion(ctx context.Context, pool *pgxpool.Pool, key string, version int) error {
	_, err := pool.Exec(ctx, `
		INSERT INTO seed_state (seed_key, version, updated_at) VALUES ($1, $2, NOW())
		ON CONFLICT (seed_key) DO UPDATE SET version = EXCLUDED.version, updated_at = NOW()`, key, version)
	if err != nil {
		return fmt.Errorf("write seed version: %w", err)
	}
	return nil
}
