package pg

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
	"github.com/jackc/pgx/v5/pgxpool"
)

// VarFetchRepo — biz_api_endpoints 与号码池变量的读取（AI话术变量改造.md §4 / §5.2）
type VarFetchRepo struct {
	pool *pgxpool.Pool
}

// NewVarFetchRepo 创建仓储
func NewVarFetchRepo(pool *pgxpool.Pool) *VarFetchRepo {
	return &VarFetchRepo{pool: pool}
}

// EndpointsByID 批量取接口定义。只返回该租户下存在的行。
func (r *VarFetchRepo) EndpointsByID(ctx context.Context, tenantID string, ids []int64) (map[int64]*BizAPIEndpoint, error) {
	out := make(map[int64]*BizAPIEndpoint, len(ids))
	if len(ids) == 0 {
		return out, nil
	}
	rows, err := r.pool.Query(ctx, `
		SELECT endpoint_id, tenant_id, name, biz_line, fetch_key, method, url,
		       headers_json, envelope, body_template, sign_mode, adapter,
		       timeout_ms, retry, on_fail, var_map_json, enabled, created_at, updated_at,
		       (sign_secret_enc IS NOT NULL AND length(sign_secret_enc) > 0) AS has_secret
		  FROM biz_api_endpoints
		 WHERE tenant_id = $1 AND endpoint_id = ANY($2)`, tenantID, ids)
	if err != nil {
		return nil, fmt.Errorf("load biz_api_endpoints: %w", err)
	}
	defer rows.Close()
	for rows.Next() {
		var ep BizAPIEndpoint
		if err := rows.Scan(
			&ep.EndpointID, &ep.TenantID, &ep.Name, &ep.BizLine, &ep.FetchKey,
			&ep.Method, &ep.URL, &ep.HeadersJSON, &ep.Envelope, &ep.BodyTemplate,
			&ep.SignMode, &ep.Adapter, &ep.TimeoutMs, &ep.Retry, &ep.OnFail,
			&ep.VarMapJSON, &ep.Enabled, &ep.CreatedAt, &ep.UpdatedAt, &ep.HasSecret,
		); err != nil {
			return nil, fmt.Errorf("scan biz_api_endpoint: %w", err)
		}
		out[ep.EndpointID] = &ep
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate biz_api_endpoints: %w", err)
	}
	return out, nil
}

// EndpointSecret 取签名密钥密文（不返回明文；解密由调用方注入的函数负责）。
func (r *VarFetchRepo) EndpointSecret(ctx context.Context, tenantID string, endpointID int64) ([]byte, error) {
	var enc []byte
	err := r.pool.QueryRow(ctx, `
		SELECT COALESCE(sign_secret_enc, ''::bytea)
		  FROM biz_api_endpoints
		 WHERE tenant_id = $1 AND endpoint_id = $2`, tenantID, endpointID).Scan(&enc)
	if err != nil {
		return nil, fmt.Errorf("load endpoint secret: %w", err)
	}
	return enc, nil
}

// ErrVarEndpointNotFound — 接口不存在或不属于该租户
var ErrVarEndpointNotFound = errors.New("biz api endpoint not found")

const endpointCols = `endpoint_id, tenant_id, name, biz_line, fetch_key, method, url,
	headers_json, envelope, body_template, sign_mode, adapter,
	timeout_ms, retry, on_fail, var_map_json, enabled, created_at, updated_at,
	(sign_secret_enc IS NOT NULL AND length(sign_secret_enc) > 0) AS has_secret`

func scanEndpoint(row pgx.Row) (*BizAPIEndpoint, error) {
	var ep BizAPIEndpoint
	if err := row.Scan(
		&ep.EndpointID, &ep.TenantID, &ep.Name, &ep.BizLine, &ep.FetchKey,
		&ep.Method, &ep.URL, &ep.HeadersJSON, &ep.Envelope, &ep.BodyTemplate,
		&ep.SignMode, &ep.Adapter, &ep.TimeoutMs, &ep.Retry, &ep.OnFail,
		&ep.VarMapJSON, &ep.Enabled, &ep.CreatedAt, &ep.UpdatedAt, &ep.HasSecret,
	); err != nil {
		return nil, err
	}
	return &ep, nil
}

// List 列出租户下全部外部接口（按 endpoint_id 升序）。密钥只返回 has_secret。
func (r *VarFetchRepo) List(ctx context.Context, tenantID string) ([]BizAPIEndpoint, error) {
	rows, err := r.pool.Query(ctx, `SELECT `+endpointCols+`
		  FROM biz_api_endpoints WHERE tenant_id = $1 ORDER BY endpoint_id`, tenantID)
	if err != nil {
		return nil, fmt.Errorf("list biz_api_endpoints: %w", err)
	}
	defer rows.Close()
	out := make([]BizAPIEndpoint, 0, 8)
	for rows.Next() {
		ep, err := scanEndpoint(rows)
		if err != nil {
			return nil, fmt.Errorf("scan biz_api_endpoint: %w", err)
		}
		out = append(out, *ep)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate biz_api_endpoints: %w", err)
	}
	return out, nil
}

// Get 取单条
func (r *VarFetchRepo) Get(ctx context.Context, tenantID string, id int64) (*BizAPIEndpoint, error) {
	ep, err := scanEndpoint(r.pool.QueryRow(ctx, `SELECT `+endpointCols+`
		  FROM biz_api_endpoints WHERE tenant_id = $1 AND endpoint_id = $2`, tenantID, id))
	if errors.Is(err, pgx.ErrNoRows) {
		return nil, ErrVarEndpointNotFound
	}
	if err != nil {
		return nil, fmt.Errorf("get biz_api_endpoint: %w", err)
	}
	return ep, nil
}

// Create 新增。secretEnc 为空表示不配签名密钥。
func (r *VarFetchRepo) Create(ctx context.Context, ep *BizAPIEndpoint, secretEnc []byte) error {
	if ep.HeadersJSON == nil {
		ep.HeadersJSON = map[string]any{}
	}
	if ep.VarMapJSON == nil {
		ep.VarMapJSON = map[string]any{}
	}
	var enc any
	if len(secretEnc) > 0 {
		enc = secretEnc
	}
	err := r.pool.QueryRow(ctx, `
		INSERT INTO biz_api_endpoints (
			tenant_id, name, biz_line, fetch_key, method, url, headers_json,
			envelope, body_template, sign_mode, sign_secret_enc, adapter,
			timeout_ms, retry, on_fail, var_map_json, enabled)
		VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17)
		RETURNING endpoint_id, created_at, updated_at`,
		ep.TenantID, ep.Name, ep.BizLine, ep.FetchKey, ep.Method, ep.URL, ep.HeadersJSON,
		ep.Envelope, ep.BodyTemplate, ep.SignMode, enc, ep.Adapter,
		ep.TimeoutMs, ep.Retry, ep.OnFail, ep.VarMapJSON, ep.Enabled,
	).Scan(&ep.EndpointID, &ep.CreatedAt, &ep.UpdatedAt)
	if err != nil {
		return fmt.Errorf("insert biz_api_endpoint: %w", err)
	}
	ep.HasSecret = len(secretEnc) > 0
	return nil
}

// Update 全量更新；setSecret=false 时保留原密钥（前端留空 = 不改）。
func (r *VarFetchRepo) Update(ctx context.Context, ep *BizAPIEndpoint, secretEnc []byte, setSecret bool) error {
	if ep.HeadersJSON == nil {
		ep.HeadersJSON = map[string]any{}
	}
	if ep.VarMapJSON == nil {
		ep.VarMapJSON = map[string]any{}
	}
	var (
		enc any
		ct  pgconn.CommandTag
		err error
	)
	if setSecret {
		if len(secretEnc) > 0 {
			enc = secretEnc
		}
		ct, err = r.pool.Exec(ctx, `
			UPDATE biz_api_endpoints SET
				name=$1, biz_line=$2, fetch_key=$3, method=$4, url=$5, headers_json=$6,
				envelope=$7, body_template=$8, sign_mode=$9, sign_secret_enc=$10,
				adapter=$11, timeout_ms=$12, retry=$13, on_fail=$14, var_map_json=$15,
				enabled=$16
			WHERE tenant_id=$17 AND endpoint_id=$18`,
			ep.Name, ep.BizLine, ep.FetchKey, ep.Method, ep.URL, ep.HeadersJSON,
			ep.Envelope, ep.BodyTemplate, ep.SignMode, enc, ep.Adapter,
			ep.TimeoutMs, ep.Retry, ep.OnFail, ep.VarMapJSON, ep.Enabled,
			ep.TenantID, ep.EndpointID)
	} else {
		ct, err = r.pool.Exec(ctx, `
			UPDATE biz_api_endpoints SET
				name=$1, biz_line=$2, fetch_key=$3, method=$4, url=$5, headers_json=$6,
				envelope=$7, body_template=$8, sign_mode=$9,
				adapter=$10, timeout_ms=$11, retry=$12, on_fail=$13, var_map_json=$14,
				enabled=$15
			WHERE tenant_id=$16 AND endpoint_id=$17`,
			ep.Name, ep.BizLine, ep.FetchKey, ep.Method, ep.URL, ep.HeadersJSON,
			ep.Envelope, ep.BodyTemplate, ep.SignMode, ep.Adapter,
			ep.TimeoutMs, ep.Retry, ep.OnFail, ep.VarMapJSON, ep.Enabled,
			ep.TenantID, ep.EndpointID)
	}
	if err != nil {
		return fmt.Errorf("update biz_api_endpoint: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrVarEndpointNotFound
	}
	return nil
}

// Delete 删除
func (r *VarFetchRepo) Delete(ctx context.Context, tenantID string, id int64) error {
	ct, err := r.pool.Exec(ctx,
		`DELETE FROM biz_api_endpoints WHERE tenant_id = $1 AND endpoint_id = $2`, tenantID, id)
	if err != nil {
		return fmt.Errorf("delete biz_api_endpoint: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrVarEndpointNotFound
	}
	return nil
}

// NumberRecordVars 用 call_id 反查号码池里的客户变量（§5.2）。
//
// 为什么用 call_id：AI 会话由 SSE CALL_ANSWERED 构建，构造器只有
// (callID, tenantID, orig, to)，没有透传通道；但外呼发起成功时已把 callID 回写号码池。
// 限定 2 小时窗口，避免号码池清理后串到旧行。
func (r *VarFetchRepo) NumberRecordVars(ctx context.Context, callID string) (map[string]string, error) {
	out := map[string]string{}
	if callID == "" {
		return out, nil
	}
	var (
		name string
		tag  *string
		ext  []byte
	)
	err := r.pool.QueryRow(ctx, `
		SELECT COALESCE(name, ''), customer_tag, COALESCE(ext_json, '{}'::jsonb)
		  FROM number_records
		 WHERE call_id = $1
		   AND updated_at > now() - interval '2 hours'
		 ORDER BY updated_at DESC
		 LIMIT 1`, callID).Scan(&name, &tag, &ext)
	if err != nil {
		// 没有号码池行是常态（呼入 / 非本控制台发起），不当作错误
		return out, nil //nolint:nilerr
	}
	if name != "" {
		out["customer_name"] = name
	}
	if tag != nil && *tag != "" {
		out["customer_tag"] = *tag
	}
	if len(ext) > 0 {
		var m map[string]any
		if json.Unmarshal(ext, &m) == nil {
			for k, v := range m {
				if s, ok := v.(string); ok {
					out[k] = s
				} else if v != nil {
					out[k] = fmt.Sprint(v)
				}
			}
		}
	}
	return out, nil
}
