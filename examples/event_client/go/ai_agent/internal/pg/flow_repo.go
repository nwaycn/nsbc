// Package pg — 话术模板嵌套仓储（M1）
//
// 话术是四层结构：模板 → 节点 → 内容段 / 关键词。
// 通用 Repo[T] 只能按单表 CRUD，这里提供"整棵树"的读写：
//
//	LoadTree  — 一次查询模板 + 全部节点 + 全部内容段 + 全部关键词，组装成树
//	SaveTree  — 事务内全量替换（删旧节点 CASCADE 清子表 → 重插），保证一致性
//
// 设计取舍：
//   - 手写 Scan（不用 RowToStructByName），因为树结构有嵌套、列多，手写最可控
//   - SaveTree 走全量替换：话术是整体编辑，局部 diff 无意义且易错
package pg

import (
	"context"
	"errors"
	"fmt"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// FlowRepo — 话术模板仓储
type FlowRepo struct {
	pool *pgxpool.Pool
}

func NewFlowRepo(pool *pgxpool.Pool) *FlowRepo {
	return &FlowRepo{pool: pool}
}

// FlowNodeTree — 节点 + 其内容段 + 关键词
type FlowNodeTree struct {
	FlowNode
	Contents []FlowNodeContent `json:"contents"`
	Keys     []FlowNodeKey     `json:"keys"`
	// Inherited=true 表示该节点继承自父模板（root_id），只读、保存时不落库
	Inherited bool `json:"inherited,omitempty"`
}

// FlowTemplateTree — 完整话术树（前端编辑器 / YAML 导入导出的载体）
type FlowTemplateTree struct {
	Template FlowTemplate   `json:"template"`
	Nodes    []FlowNodeTree `json:"nodes"`
}

// ErrFlowNotFound — 模板不存在（或不属该租户）
var ErrFlowNotFound = errors.New("flow template not found")

// =============================================================================
// LoadTree — 加载完整话术树
// =============================================================================

func (r *FlowRepo) LoadTree(ctx context.Context, tenantID string, templateID int64) (*FlowTemplateTree, error) {
	return r.loadTreeDepth(ctx, tenantID, templateID, 0)
}

// mergeParent 合并父模板节点（root_id > 0 时）：子模板未定义的 node_key 从父模板补齐并标记 Inherited。
// depth 限制递归层数，防止 root_id 成环。
func (r *FlowRepo) mergeParent(ctx context.Context, tenantID string, tree *FlowTemplateTree, depth int) *FlowTemplateTree {
	if tree == nil || tree.Template.RootID <= 0 || depth >= 3 {
		return tree
	}
	parent, err := r.loadTreeDepth(ctx, tenantID, tree.Template.RootID, depth+1)
	if err != nil || parent == nil {
		return tree
	}
	existing := make(map[string]bool, len(tree.Nodes))
	for i := range tree.Nodes {
		existing[tree.Nodes[i].NodeKey] = true
	}
	for _, pn := range parent.Nodes {
		if existing[pn.NodeKey] {
			continue // 子模板已覆盖
		}
		pn.Inherited = true
		tree.Nodes = append(tree.Nodes, pn)
	}
	return tree
}

// loadTreeDepth 实际加载（带继承深度）
func (r *FlowRepo) loadTreeDepth(ctx context.Context, tenantID string, templateID int64, depth int) (*FlowTemplateTree, error) {
	tree := &FlowTemplateTree{}

	// 1. 模板
	err := r.pool.QueryRow(ctx, `
		SELECT template_id, tenant_id, name, description, entry_node, root_id,
		       status, version, globals_json, node_count, created_at, updated_at
		FROM flow_templates
		WHERE template_id = $1 AND tenant_id = $2 AND deleted_at IS NULL`,
		templateID, tenantID,
	).Scan(
		&tree.Template.TemplateID, &tree.Template.TenantID, &tree.Template.Name,
		&tree.Template.Description, &tree.Template.EntryNode, &tree.Template.RootID,
		&tree.Template.Status, &tree.Template.Version, &tree.Template.GlobalsJSON,
		&tree.Template.NodeCount, &tree.Template.CreatedAt, &tree.Template.UpdatedAt,
	)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return nil, ErrFlowNotFound
		}
		return nil, fmt.Errorf("load flow template: %w", err)
	}

	// 2. 节点
	nodeRows, err := r.pool.Query(ctx, `
		SELECT node_id, template_id, node_key, node_seq, name, description,
		       node_type, scene, mode, b_interrupt, adjust_keyword,
		       min_speak_ms, min_pause_ms, max_waiting_ms, max_recording_ms,
		       gain, retry, action_json, fallback_json, meta_json,
		       position_x, position_y, disabled, created_at, updated_at
		FROM flow_nodes
		WHERE template_id = $1
		ORDER BY node_seq, node_id`, templateID)
	if err != nil {
		return nil, fmt.Errorf("load flow nodes: %w", err)
	}
	defer nodeRows.Close()

	nodeIdx := map[int64]int{} // node_id → tree.Nodes 下标
	for nodeRows.Next() {
		var nt FlowNodeTree
		if err := nodeRows.Scan(
			&nt.NodeID, &nt.TemplateID, &nt.NodeKey, &nt.NodeSeq, &nt.Name, &nt.Description,
			&nt.NodeType, &nt.Scene, &nt.Mode, &nt.BInterrupt, &nt.AdjustKeyword,
			&nt.MinSpeakMs, &nt.MinPauseMs, &nt.MaxWaitingMs, &nt.MaxRecordingMs,
			&nt.Gain, &nt.Retry, &nt.ActionJSON, &nt.FallbackJSON, &nt.MetaJSON,
			&nt.PositionX, &nt.PositionY, &nt.Disabled, &nt.CreatedAt, &nt.UpdatedAt,
		); err != nil {
			return nil, fmt.Errorf("scan flow node: %w", err)
		}
		nt.Contents = []FlowNodeContent{}
		nt.Keys = []FlowNodeKey{}
		nodeIdx[nt.NodeID] = len(tree.Nodes)
		tree.Nodes = append(tree.Nodes, nt)
	}
	if err := nodeRows.Err(); err != nil {
		return nil, fmt.Errorf("iterate flow nodes: %w", err)
	}

	if len(tree.Nodes) == 0 {
		return r.mergeParent(ctx, tenantID, tree, depth), nil
	}

	// 收集 node_id 列表，供子表 ANY() 查询
	ids := make([]int64, 0, len(tree.Nodes))
	for _, n := range tree.Nodes {
		ids = append(ids, n.NodeID)
	}

	// 3. 内容段
	contentRows, err := r.pool.Query(ctx, `
		SELECT content_id, node_id, seq, ctype, text, audio_path, speech_rate, created_at
		FROM flow_node_contents
		WHERE node_id = ANY($1)
		ORDER BY node_id, seq`, ids)
	if err != nil {
		return nil, fmt.Errorf("load flow contents: %w", err)
	}
	defer contentRows.Close()
	for contentRows.Next() {
		var c FlowNodeContent
		if err := contentRows.Scan(&c.ContentID, &c.NodeID, &c.Seq, &c.Ctype,
			&c.Text, &c.AudioPath, &c.SpeechRate, &c.CreatedAt); err != nil {
			return nil, fmt.Errorf("scan flow content: %w", err)
		}
		if i, ok := nodeIdx[c.NodeID]; ok {
			tree.Nodes[i].Contents = append(tree.Nodes[i].Contents, c)
		}
	}
	if err := contentRows.Err(); err != nil {
		return nil, fmt.Errorf("iterate flow contents: %w", err)
	}

	// 4. 关键词
	keyRows, err := r.pool.Query(ctx, `
		SELECT key_id, node_id, match_re, goto_key, weight, created_at
		FROM flow_node_keys
		WHERE node_id = ANY($1)
		ORDER BY node_id, weight DESC, key_id`, ids)
	if err != nil {
		return nil, fmt.Errorf("load flow keys: %w", err)
	}
	defer keyRows.Close()
	for keyRows.Next() {
		var k FlowNodeKey
		if err := keyRows.Scan(&k.KeyID, &k.NodeID, &k.MatchRe, &k.GotoKey, &k.Weight, &k.CreatedAt); err != nil {
			return nil, fmt.Errorf("scan flow key: %w", err)
		}
		if i, ok := nodeIdx[k.NodeID]; ok {
			tree.Nodes[i].Keys = append(tree.Nodes[i].Keys, k)
		}
	}
	if err := keyRows.Err(); err != nil {
		return nil, fmt.Errorf("iterate flow keys: %w", err)
	}

	// 模板继承：补齐父模板中未被覆盖的节点（标记 Inherited）
	return r.mergeParent(ctx, tenantID, tree, depth), nil
}

// ScenarioByFlowTemplate 取绑定了某话术模板的场景（同租户）。
// 运行期用：route_rules 只记 template_id，场景 id / 开场白要从 scenarios 表回填。
// 没有绑定场景时返回 (nil, nil)。
func (r *FlowRepo) ScenarioByFlowTemplate(ctx context.Context, tenantID string, templateID int64) (*Scenario, error) {
	row := r.pool.QueryRow(ctx,
		`SELECT `+scenarioCols+` FROM scenarios
		 WHERE tenant_id = $1 AND flow_template_id = $2
		 ORDER BY updated_at DESC LIMIT 1`, tenantID, templateID)
	return scanScenario(row)
}

// ScenarioByID 按场景 id 取场景（backend 名直接使用 scenario_id 时走这里）。
// 不存在时返回 (nil, nil)。
func (r *FlowRepo) ScenarioByID(ctx context.Context, scenarioID string) (*Scenario, error) {
	row := r.pool.QueryRow(ctx,
		`SELECT `+scenarioCols+` FROM scenarios
		 WHERE scenario_id = $1 AND enabled = true
		 ORDER BY updated_at DESC LIMIT 1`, scenarioID)
	return scanScenario(row)
}

const scenarioCols = `scenario_id, tenant_id, name, display_name, description, kind, mode,
	version, greeting, skills, default_skill_id, fallback_skill_id,
	default_line_group, knowledge_base_id, safety_config,
	silence_timeout_sec, max_turns, end_skill_id, biz_category, biz_grade,
	flow_template_id, enabled, created_by_user_id, created_at, updated_at`

func scanScenario(row pgx.Row) (*Scenario, error) {
	var sc Scenario
	err := row.Scan(&sc.ScenarioID, &sc.TenantID, &sc.Name, &sc.DisplayName, &sc.Description,
		&sc.Kind, &sc.Mode, &sc.Version, &sc.Greeting, &sc.Skills, &sc.DefaultSkillID, &sc.FallbackSkillID,
		&sc.DefaultLineGroup, &sc.KnowledgeBaseID, &sc.SafetyConfig,
		&sc.SilenceTimeoutSec, &sc.MaxTurns, &sc.EndSkillID, &sc.BizCategory, &sc.BizGrade,
		&sc.FlowTemplateID, &sc.Enabled, &sc.CreatedByUserID, &sc.CreatedAt, &sc.UpdatedAt)
	if err != nil {
		if errors.Is(err, pgx.ErrNoRows) {
			return nil, nil
		}
		return nil, fmt.Errorf("load scenario: %w", err)
	}
	return &sc, nil
}

// TemplateNameExists 模板名是否已被占用（flow_templates 有 (tenant_id,name) 唯一索引）。
// AI 生成落库前用：同名时补时间后缀，避免直接撞唯一索引。
func (r *FlowRepo) TemplateNameExists(ctx context.Context, tenantID, name string) (bool, error) {
	var exists bool
	err := r.pool.QueryRow(ctx,
		`SELECT EXISTS(SELECT 1 FROM flow_templates
		   WHERE tenant_id = $1 AND name = $2 AND deleted_at IS NULL)`,
		tenantID, name).Scan(&exists)
	if err != nil {
		return false, fmt.Errorf("check template name: %w", err)
	}
	return exists, nil
}

// =============================================================================
// SaveTree — 事务内全量保存
// =============================================================================

func (r *FlowRepo) SaveTree(ctx context.Context, tenantID string, tree *FlowTemplateTree) (int64, error) {
	if tree == nil {
		return 0, errors.New("nil tree")
	}
	tx, err := r.pool.Begin(ctx)
	if err != nil {
		return 0, fmt.Errorf("begin tx: %w", err)
	}
	defer tx.Rollback(ctx) //nolint:errcheck // 已提交时 Rollback 是 no-op

	t := &tree.Template
	if t.GlobalsJSON == nil {
		t.GlobalsJSON = map[string]any{}
	}
	if t.EntryNode == "" {
		t.EntryNode = "node_0"
	}
	if t.Status == "" {
		t.Status = "draft"
	}
	if t.Version <= 0 {
		t.Version = 1
	}

	var templateID int64
	if t.TemplateID > 0 {
		// 更新（校验归属）
		ct, err := tx.Exec(ctx, `
			UPDATE flow_templates
			SET name=$1, description=$2, entry_node=$3, root_id=$4,
			    status=$5, version=$6, globals_json=$7
			WHERE template_id=$8 AND tenant_id=$9 AND deleted_at IS NULL`,
			t.Name, t.Description, t.EntryNode, t.RootID,
			t.Status, t.Version, t.GlobalsJSON,
			t.TemplateID, tenantID)
		if err != nil {
			return 0, fmt.Errorf("update template: %w", err)
		}
		if ct.RowsAffected() == 0 {
			return 0, ErrFlowNotFound
		}
		templateID = t.TemplateID
	} else {
		// 新建
		err := tx.QueryRow(ctx, `
			INSERT INTO flow_templates (tenant_id, name, description, entry_node, root_id, status, version, globals_json)
			VALUES ($1,$2,$3,$4,$5,$6,$7,$8)
			RETURNING template_id`,
			tenantID, t.Name, t.Description, t.EntryNode, t.RootID, t.Status, t.Version, t.GlobalsJSON,
		).Scan(&templateID)
		if err != nil {
			return 0, fmt.Errorf("insert template: %w", err)
		}
		t.TemplateID = templateID
	}

	// 全量替换节点：先删（CASCADE 清 contents/keys），再插
	if _, err := tx.Exec(ctx, `DELETE FROM flow_nodes WHERE template_id = $1`, templateID); err != nil {
		return 0, fmt.Errorf("clear nodes: %w", err)
	}

	savedCount := 0
	for i := range tree.Nodes {
		n := &tree.Nodes[i]
		if n.Inherited {
			continue // 继承自父模板的节点不落库
		}
		savedCount++
		if n.NodeKey == "" {
			return 0, fmt.Errorf("node[%d] missing node_key", i)
		}
		if n.Name == "" {
			n.Name = n.NodeKey
		}
		if n.NodeType == "" {
			n.NodeType = "tts_text"
		}
		if n.Scene == "" {
			n.Scene = "unknown"
		}
		if n.Mode == "" {
			n.Mode = "barge_in"
		}
		if n.Gain <= 0 {
			n.Gain = 1.0
		}
		if n.ActionJSON == nil {
			n.ActionJSON = map[string]any{}
		}
		if n.FallbackJSON == nil {
			n.FallbackJSON = map[string]any{}
		}
		if n.MetaJSON == nil {
			n.MetaJSON = map[string]any{}
		}

		var nodeID int64
		err := tx.QueryRow(ctx, `
			INSERT INTO flow_nodes (
				template_id, node_key, node_seq, name, description,
				node_type, scene, mode, b_interrupt, adjust_keyword,
				min_speak_ms, min_pause_ms, max_waiting_ms, max_recording_ms,
				gain, retry, action_json, fallback_json, meta_json, position_x, position_y, disabled)
			VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,$12,$13,$14,$15,$16,$17,$18,$19,$20,$21,$22)
			RETURNING node_id`,
			templateID, n.NodeKey, n.NodeSeq, n.Name, n.Description,
			n.NodeType, n.Scene, n.Mode, n.BInterrupt, n.AdjustKeyword,
			n.MinSpeakMs, n.MinPauseMs, n.MaxWaitingMs, n.MaxRecordingMs,
			n.Gain, n.Retry, n.ActionJSON, n.FallbackJSON, n.MetaJSON,
			n.PositionX, n.PositionY, n.Disabled,
		).Scan(&nodeID)
		if err != nil {
			return 0, fmt.Errorf("insert node %s: %w", n.NodeKey, err)
		}
		n.NodeID = nodeID
		n.TemplateID = templateID

		// 内容段
		for j := range n.Contents {
			c := &n.Contents[j]
			if c.Seq <= 0 {
				c.Seq = int64(j + 1)
			}
			if c.Ctype == "" {
				c.Ctype = "tts_text"
			}
			if c.SpeechRate <= 0 {
				c.SpeechRate = 1.0
			}
			var contentID int64
			err := tx.QueryRow(ctx, `
				INSERT INTO flow_node_contents (node_id, seq, ctype, text, audio_path, speech_rate)
				VALUES ($1,$2,$3,$4,$5,$6) RETURNING content_id`,
				nodeID, c.Seq, c.Ctype, c.Text, c.AudioPath, c.SpeechRate,
			).Scan(&contentID)
			if err != nil {
				return 0, fmt.Errorf("insert content for node %s: %w", n.NodeKey, err)
			}
			c.ContentID = contentID
			c.NodeID = nodeID
		}

		// 关键词
		for j := range n.Keys {
			k := &n.Keys[j]
			if k.GotoKey == "" {
				return 0, fmt.Errorf("node %s key[%d] missing goto_key", n.NodeKey, j)
			}
			var keyID int64
			err := tx.QueryRow(ctx, `
				INSERT INTO flow_node_keys (node_id, match_re, goto_key, weight)
				VALUES ($1,$2,$3,$4) RETURNING key_id`,
				nodeID, k.MatchRe, k.GotoKey, k.Weight,
			).Scan(&keyID)
			if err != nil {
				return 0, fmt.Errorf("insert key for node %s: %w", n.NodeKey, err)
			}
			k.KeyID = keyID
			k.NodeID = nodeID
		}
	}

	// 刷新节点计数（只统计自有节点，不含继承）
	if _, err := tx.Exec(ctx,
		`UPDATE flow_templates SET node_count = $1 WHERE template_id = $2`,
		savedCount, templateID); err != nil {
		return 0, fmt.Errorf("update node_count: %w", err)
	}

	if err := tx.Commit(ctx); err != nil {
		return 0, fmt.Errorf("commit: %w", err)
	}
	return templateID, nil
}

// =============================================================================
// ListTemplates — 模板列表（分页）
// =============================================================================

func (r *FlowRepo) ListTemplates(ctx context.Context, tenantID, status string, page, pageSize int) (*Page[FlowTemplate], error) {
	if page <= 0 {
		page = 1
	}
	if pageSize <= 0 {
		pageSize = 20
	}
	if pageSize > 200 {
		pageSize = 200
	}

	where := `WHERE t.tenant_id = $1 AND t.deleted_at IS NULL`
	args := []any{tenantID}
	if status != "" {
		args = append(args, status)
		where += fmt.Sprintf(" AND t.status = $%d", len(args))
	}

	var total int64
	if err := r.pool.QueryRow(ctx, `SELECT COUNT(*) FROM flow_templates t `+where, args...).Scan(&total); err != nil {
		return nil, fmt.Errorf("count templates: %w", err)
	}

	args = append(args, pageSize, (page-1)*pageSize)
	// LEFT JOIN scenarios 带出绑定的场景名（呼入路由选择模板时用场景名区分，避免只看到 flow-xxx 机器名）
	rows, err := r.pool.Query(ctx, `
		SELECT t.template_id, t.tenant_id, t.name, t.description, t.entry_node, t.root_id,
		       t.status, t.version, t.globals_json, t.node_count, t.created_at, t.updated_at,
		       COALESCE(s.display_name, s.name, '') AS scenario_name,
		       COALESCE(s.scenario_id, '') AS scenario_id
		FROM flow_templates t
		LEFT JOIN scenarios s ON s.tenant_id = t.tenant_id AND s.flow_template_id = t.template_id AND s.enabled = true
		`+where+`
		ORDER BY t.updated_at DESC
		LIMIT $`+itoa(len(args)-1)+` OFFSET $`+itoa(len(args)), args...)
	if err != nil {
		return nil, fmt.Errorf("list templates: %w", err)
	}
	defer rows.Close()

	items := []FlowTemplate{}
	for rows.Next() {
		var t FlowTemplate
		if err := rows.Scan(&t.TemplateID, &t.TenantID, &t.Name, &t.Description,
			&t.EntryNode, &t.RootID, &t.Status, &t.Version, &t.GlobalsJSON,
			&t.NodeCount, &t.CreatedAt, &t.UpdatedAt,
			&t.ScenarioName, &t.ScenarioID); err != nil {
			return nil, fmt.Errorf("scan template: %w", err)
		}
		items = append(items, t)
	}
	if err := rows.Err(); err != nil {
		return nil, fmt.Errorf("iterate templates: %w", err)
	}

	return &Page[FlowTemplate]{Items: items, Total: total, Page: page, PageSize: pageSize}, nil
}

// =============================================================================
// SetStatus — 发布 / 归档 / 回退草稿
// =============================================================================

// SetStatus 更新状态；bumpVersion=true 时 version+1（用于发布）
func (r *FlowRepo) SetStatus(ctx context.Context, tenantID string, templateID int64, status string, bumpVersion bool) error {
	q := `UPDATE flow_templates SET status = $1 WHERE template_id = $2 AND tenant_id = $3 AND deleted_at IS NULL`
	if bumpVersion {
		q = `UPDATE flow_templates SET status = $1, version = version + 1 WHERE template_id = $2 AND tenant_id = $3 AND deleted_at IS NULL`
	}
	ct, err := r.pool.Exec(ctx, q, status, templateID, tenantID)
	if err != nil {
		return fmt.Errorf("set status: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrFlowNotFound
	}
	return nil
}

// =============================================================================
// SoftDelete — 软删除
// =============================================================================

func (r *FlowRepo) SoftDelete(ctx context.Context, tenantID string, templateID int64) error {
	ct, err := r.pool.Exec(ctx,
		`UPDATE flow_templates SET deleted_at = NOW() WHERE template_id = $1 AND tenant_id = $2 AND deleted_at IS NULL`,
		templateID, tenantID)
	if err != nil {
		return fmt.Errorf("soft delete: %w", err)
	}
	if ct.RowsAffected() == 0 {
		return ErrFlowNotFound
	}
	return nil
}

// itoa — 极简无依赖整数转字符串（仅用于拼 LIMIT/OFFSET 占位符序号）
func itoa(n int) string {
	if n == 0 {
		return "0"
	}
	var buf [20]byte
	i := len(buf)
	neg := n < 0
	if neg {
		n = -n
	}
	for n > 0 {
		i--
		buf[i] = byte('0' + n%10)
		n /= 10
	}
	if neg {
		i--
		buf[i] = '-'
	}
	return string(buf[i:])
}
