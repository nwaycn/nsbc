// Package admin — 质检评分卡（规则 / LLM 打分）与申诉。
//
// 闭环：通话记录（agent_sessions + call_logs 逐轮对话）
//
//	→ 质检结果（quality_results：分数 / 等级 / 维度明细）
//	→ 申诉（appeal_status: pending → accepted | rejected）
//
// 路由（Auth + TenantMiddleware）:
//
//	GET    /admin/v1/tenants/:tenant_id/quality/scorecards
//	POST   /admin/v1/tenants/:tenant_id/quality/scorecards
//	PUT    /admin/v1/tenants/:tenant_id/quality/scorecards/:id
//	DELETE /admin/v1/tenants/:tenant_id/quality/scorecards/:id
//	GET    /admin/v1/tenants/:tenant_id/quality/results
//	POST   /admin/v1/tenants/:tenant_id/quality/score
//	POST   /admin/v1/tenants/:tenant_id/quality/results/:id/appeal
//	PATCH  /admin/v1/tenants/:tenant_id/quality/results/:id/appeal
package admin

import (
	"context"
	"database/sql"
	"encoding/json"
	"fmt"
	"net/http"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

// qualityDim — 评分维度（存 quality_scorecards.dimensions 的 JSON 数组元素）
//
// type:
//   - banned        命中违规词 → 不得分
//   - keyword       命中任一关键词 → 得分（正向话术）
//   - no_transfer   未转人工 → 得分
//   - intent_known  识别到客户意向（final_intent 非空）→ 得分
//   - turn_range    用户轮次数在 [min,max] → 得分
//   - silence_max   静音总时长 <= ms → 得分
//   - min_duration  通话时长 >= ms → 得分
type qualityDim struct {
	Key    string  `json:"key"`
	Label  string  `json:"label"`
	Weight float64 `json:"weight"`
	Type   string  `json:"type"`
	Params struct {
		Words []string `json:"words"`
		Min   float64  `json:"min"`
		Max   float64  `json:"max"`
		MS    int64    `json:"ms"`
	} `json:"params"`
}

// qualityDimResult — 单个维度的评分结果（存 quality_results.dimensions）
type qualityDimResult struct {
	Key    string  `json:"key"`
	Label  string  `json:"label"`
	Weight float64 `json:"weight"`
	Passed bool    `json:"passed"`
	Score  float64 `json:"score"`
	Detail string  `json:"detail"`
}

// defaultQualityDims — 新建评分卡（或租户没有评分卡时）用的内置维度
const defaultQualityDims = `[
 {"key":"no_transfer","label":"未转人工","weight":20,"type":"no_transfer"},
 {"key":"intent_known","label":"识别到客户意向","weight":20,"type":"intent_known"},
 {"key":"turn_range","label":"对话轮次合理(2-20轮)","weight":15,"type":"turn_range","params":{"min":2,"max":20}},
 {"key":"silence","label":"静音时长可控","weight":15,"type":"silence_max","params":{"ms":30000}},
 {"key":"banned","label":"无违规话术","weight":20,"type":"banned","params":{"words":["保本","保证收益","稳赚不赔","私下转账","加微信"]}},
 {"key":"polite","label":"有礼貌用语","weight":10,"type":"keyword","params":{"words":["您好","请问","谢谢","再见","祝您"]}}
]`

// sessionFacts — 评分所需的一通会话事实
type sessionFacts struct {
	SessionID         string
	CallID            string
	FinalIntent       string
	IntentLevel       string
	TerminationReason string
	TransferredTo     string
	DurationMS        int64
	SilenceMS         int64
	UserTurns         int
	UserText          string // 客户侧 ASR 全文
	BotText           string // 机器人侧播报全文
}

// NewQualityRoutes 注册质检相关接口。
func NewQualityRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool,
	llmChat func(ctx context.Context, systemPrompt, userText string) (string, error)) {
	if pool == nil {
		return
	}

	g := protected.Group("/admin/v1/tenants/:tenant_id/quality")
	g.Use(TenantMiddleware())

	// -------- 评分卡列表 --------
	g.GET("/scorecards", func(c *gin.Context) {
		rows, err := pool.Query(c.Request.Context(), `SELECT scorecard_id, name,
				COALESCE(description, ''), COALESCE(kind, 'rule'), dimensions,
				COALESCE(enabled, TRUE), updated_at
			FROM quality_scorecards WHERE tenant_id = $1 ORDER BY scorecard_id ASC`,
			c.Param("tenant_id"))
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		defer rows.Close()

		items := make([]gin.H, 0, 8)
		for rows.Next() {
			var (
				id        int64
				name, des string
				kind      string
				dims      []byte
				enabled   bool
				updatedAt time.Time
			)
			if err := rows.Scan(&id, &name, &des, &kind, &dims, &enabled, &updatedAt); err != nil {
				continue
			}
			items = append(items, gin.H{
				"scorecard_id": id, "name": name, "description": des, "kind": kind,
				"dimensions": jsonRaw(dims), "enabled": enabled, "updated_at": updatedAt,
			})
		}
		c.JSON(http.StatusOK, gin.H{"items": items, "total": len(items)})
	})

	// -------- 新建评分卡 --------
	g.POST("/scorecards", func(c *gin.Context) {
		body := struct {
			Name        string          `json:"name"`
			Description string          `json:"description"`
			Kind        string          `json:"kind"`
			Dimensions  json.RawMessage `json:"dimensions"`
		}{}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		name := strings.TrimSpace(body.Name)
		if name == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "name_required"})
			return
		}
		kind := body.Kind
		if kind != "llm" && kind != "hybrid" {
			kind = "rule"
		}
		dims := string(body.Dimensions)
		if strings.TrimSpace(dims) == "" || dims == "null" {
			dims = defaultQualityDims
		}

		var id int64
		err := pool.QueryRow(c.Request.Context(), `INSERT INTO quality_scorecards
				(tenant_id, name, description, kind, dimensions)
			VALUES ($1,$2,$3,$4,$5::jsonb) RETURNING scorecard_id`,
			c.Param("tenant_id"), name, body.Description, kind, dims).Scan(&id)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"scorecard_id": id})
	})

	// -------- 修改评分卡 --------
	g.PUT("/scorecards/:id", func(c *gin.Context) {
		id, _ := strconv.ParseInt(c.Param("id"), 10, 64)
		if id <= 0 {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid_id"})
			return
		}
		body := struct {
			Name        *string          `json:"name"`
			Description *string          `json:"description"`
			Kind        *string          `json:"kind"`
			Dimensions  *json.RawMessage `json:"dimensions"`
			Enabled     *bool            `json:"enabled"`
		}{}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}

		sets := []string{"updated_at = NOW()"}
		args := []any{c.Param("tenant_id"), id}
		add := func(expr string, v any) {
			args = append(args, v)
			sets = append(sets, fmt.Sprintf(expr, len(args)))
		}
		if body.Name != nil {
			add("name = $%d", strings.TrimSpace(*body.Name))
		}
		if body.Description != nil {
			add("description = $%d", *body.Description)
		}
		if body.Kind != nil {
			add("kind = $%d", *body.Kind)
		}
		if body.Dimensions != nil {
			add("dimensions = $%d::jsonb", string(*body.Dimensions))
		}
		if body.Enabled != nil {
			add("enabled = $%d", *body.Enabled)
		}

		tag, err := pool.Exec(c.Request.Context(), `UPDATE quality_scorecards SET `+
			strings.Join(sets, ", ")+` WHERE tenant_id = $1 AND scorecard_id = $2`, args...)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		if tag.RowsAffected() == 0 {
			c.JSON(http.StatusNotFound, gin.H{"error": "scorecard_not_found"})
			return
		}
		c.JSON(http.StatusOK, gin.H{"ok": true})
	})

	// -------- 删除评分卡（结果保留，scorecard_id 置空） --------
	g.DELETE("/scorecards/:id", func(c *gin.Context) {
		tag, err := pool.Exec(c.Request.Context(),
			`DELETE FROM quality_scorecards WHERE tenant_id = $1 AND scorecard_id = $2`,
			c.Param("tenant_id"), c.Param("id"))
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		c.JSON(http.StatusOK, gin.H{"deleted": tag.RowsAffected()})
	})

	// -------- 质检结果列表（可按会话 / 评分卡 / 等级过滤） --------
	g.GET("/results", func(c *gin.Context) {
		where := []string{"r.tenant_id = $1"}
		args := []any{c.Param("tenant_id")}
		if sid := c.Query("session_id"); sid != "" {
			args = append(args, sid)
			where = append(where, fmt.Sprintf("r.session_id = $%d", len(args)))
		}
		if card := c.Query("scorecard_id"); card != "" {
			args = append(args, card)
			where = append(where, fmt.Sprintf("r.scorecard_id = $%d", len(args)))
		}
		if grade := c.Query("grade"); grade != "" {
			args = append(args, grade)
			where = append(where, fmt.Sprintf("r.grade = $%d", len(args)))
		}
		if appeal := c.Query("appeal_status"); appeal != "" {
			args = append(args, appeal)
			where = append(where, fmt.Sprintf("r.appeal_status = $%d", len(args)))
		}
		page, _ := strconv.Atoi(c.DefaultQuery("page", "1"))
		if page < 1 {
			page = 1
		}
		pageSize, _ := strconv.Atoi(c.DefaultQuery("page_size", "20"))
		if pageSize < 1 || pageSize > 200 {
			pageSize = 20
		}
		cond := strings.Join(where, " AND ")

		var total int64
		if err := pool.QueryRow(c.Request.Context(),
			`SELECT COUNT(*) FROM quality_results r WHERE `+cond, args...).Scan(&total); err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}

		listArgs := append(append([]any{}, args...), pageSize, (page-1)*pageSize)
		q := fmt.Sprintf(`SELECT r.result_id, r.session_id, COALESCE(r.call_id, ''),
				COALESCE(r.scorecard_id, 0), COALESCE(q.name, ''), COALESCE(r.source, ''),
				COALESCE(r.score, 0), COALESCE(r.grade, ''), r.dimensions,
				COALESCE(r.comment, ''), COALESCE(r.appeal_status, 'none'),
				COALESCE(r.appeal_reason, ''), r.appealed_at, r.created_at,
				COALESCE(s.origin_number, ''), COALESCE(s.destination, ''),
				COALESCE(s.start_at, r.created_at), COALESCE(s.duration_ms, 0)
			FROM quality_results r
			LEFT JOIN quality_scorecards q ON q.scorecard_id = r.scorecard_id
			LEFT JOIN agent_sessions s ON s.session_id = r.session_id
			WHERE %s
			ORDER BY r.created_at DESC
			LIMIT $%d OFFSET $%d`, cond, len(args)+1, len(args)+2)

		rows, err := pool.Query(c.Request.Context(), q, listArgs...)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		defer rows.Close()

		items := make([]gin.H, 0, pageSize)
		for rows.Next() {
			var (
				resultID      int64
				sessionID     string
				callID        string
				scorecardID   int64
				cardName      string
				source, grade string
				score         float64
				dims          []byte
				comment       string
				appealStatus  string
				appealReason  string
				appealedAt    sql.NullTime
				createdAt     time.Time
				origin, dest  string
				startAt       time.Time
				durationMS    int64
			)
			if err := rows.Scan(&resultID, &sessionID, &callID, &scorecardID, &cardName,
				&source, &score, &grade, &dims, &comment, &appealStatus, &appealReason,
				&appealedAt, &createdAt, &origin, &dest, &startAt, &durationMS); err != nil {
				continue
			}
			items = append(items, gin.H{
				"result_id": resultID, "session_id": sessionID, "call_id": callID,
				"scorecard_id": scorecardID, "scorecard_name": cardName,
				"source": source, "score": score, "grade": grade,
				"dimensions": jsonRaw(dims), "comment": comment,
				"appeal_status": appealStatus, "appeal_reason": appealReason,
				"appealed_at": nullTime(appealedAt), "created_at": createdAt,
				"origin_number": origin, "destination": dest,
				"start_at": startAt, "duration_ms": durationMS,
			})
		}
		c.JSON(http.StatusOK, gin.H{
			"items": items, "total": total, "page": page, "page_size": pageSize,
		})
	})

	// -------- 执行评分（source: rule | llm） --------
	g.POST("/score", func(c *gin.Context) {
		body := struct {
			SessionID   string `json:"session_id"`
			ScorecardID int64  `json:"scorecard_id"`
			Source      string `json:"source"`
		}{}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		if body.SessionID == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "session_id_required"})
			return
		}
		source := body.Source
		if source != "llm" {
			source = "rule"
		}
		tenantID := c.Param("tenant_id")
		ctx := c.Request.Context()

		facts, err := loadSessionFacts(ctx, pool, tenantID, body.SessionID)
		if err != nil {
			c.JSON(http.StatusNotFound, gin.H{"error": "session_not_found"})
			return
		}

		cardID, cardName, _, dims, err := ensureScorecard(ctx, pool, tenantID, body.ScorecardID)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}

		var (
			score   float64
			grade   string
			comment string
			results any
		)
		if source == "llm" {
			if llmChat == nil {
				c.JSON(http.StatusServiceUnavailable, gin.H{"error": "llm_not_configured"})
				return
			}
			score, grade, comment, results, err = llmScore(ctx, llmChat, facts, dims)
			if err != nil {
				c.JSON(http.StatusBadGateway, gin.H{"error": "llm_score_failed: " + err.Error()})
				return
			}
		} else {
			rs, s := evalRuleDims(dims, facts)
			results = rs
			score = s
			grade = qualityGrade(score)
			comment = fmt.Sprintf("规则评分：%d 项维度，通过 %d 项", len(rs), countPassed(rs))
		}

		dimJSON, _ := json.Marshal(results)
		var resultID int64
		err = pool.QueryRow(ctx, `INSERT INTO quality_results
				(tenant_id, session_id, call_id, scorecard_id, source, score, grade, dimensions, comment)
			VALUES ($1,$2,$3,$4,$5,$6,$7,$8::jsonb,$9)
			ON CONFLICT (session_id, scorecard_id) DO UPDATE SET
				source = EXCLUDED.source, score = EXCLUDED.score, grade = EXCLUDED.grade,
				dimensions = EXCLUDED.dimensions, comment = EXCLUDED.comment,
				appeal_status = 'none', appeal_reason = NULL, appealed_at = NULL,
				updated_at = NOW()
			RETURNING result_id`,
			tenantID, body.SessionID, facts.CallID, cardID, source, score, grade,
			string(dimJSON), comment).Scan(&resultID)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}

		c.JSON(http.StatusOK, gin.H{
			"result_id": resultID, "session_id": body.SessionID,
			"scorecard_id": cardID, "scorecard_name": cardName,
			"source": source, "score": score, "grade": grade,
			"dimensions": results, "comment": comment,
		})
	})

	// -------- 申诉（提交） --------
	g.POST("/results/:id/appeal", func(c *gin.Context) {
		body := struct {
			Reason string `json:"reason"`
		}{}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		if strings.TrimSpace(body.Reason) == "" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "reason_required"})
			return
		}
		id, _ := strconv.ParseInt(c.Param("id"), 10, 64)
		tag, err := pool.Exec(c.Request.Context(), `UPDATE quality_results
			SET appeal_status = 'pending', appeal_reason = $1, appealed_at = NOW(), updated_at = NOW()
			WHERE tenant_id = $2 AND result_id = $3`,
			body.Reason, c.Param("tenant_id"), id)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		if tag.RowsAffected() == 0 {
			c.JSON(http.StatusNotFound, gin.H{"error": "result_not_found"})
			return
		}
		c.JSON(http.StatusOK, gin.H{"ok": true, "appeal_status": "pending"})
	})

	// -------- 申诉（复核：accepted | rejected） --------
	g.PATCH("/results/:id/appeal", func(c *gin.Context) {
		body := struct {
			Action string `json:"action"`
		}{}
		if err := c.ShouldBindJSON(&body); err != nil {
			c.JSON(http.StatusBadRequest, gin.H{"error": err.Error()})
			return
		}
		if body.Action != "accepted" && body.Action != "rejected" {
			c.JSON(http.StatusBadRequest, gin.H{"error": "invalid_action"})
			return
		}
		id, _ := strconv.ParseInt(c.Param("id"), 10, 64)
		tag, err := pool.Exec(c.Request.Context(), `UPDATE quality_results
			SET appeal_status = $1, updated_at = NOW()
			WHERE tenant_id = $2 AND result_id = $3`,
			body.Action, c.Param("tenant_id"), id)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		if tag.RowsAffected() == 0 {
			c.JSON(http.StatusNotFound, gin.H{"error": "result_not_found"})
			return
		}
		c.JSON(http.StatusOK, gin.H{"ok": true, "appeal_status": body.Action})
	})
}

// jsonRaw — 把 JSONB 原样交给前端（避免二次字符串转义）
func jsonRaw(b []byte) json.RawMessage {
	if len(b) == 0 {
		return json.RawMessage("[]")
	}
	return json.RawMessage(b)
}

// nullTime — NULL 时间 → null（前端不必处理零值时间）
func nullTime(t sql.NullTime) any {
	if !t.Valid {
		return nil
	}
	return t.Time
}

// loadSessionFacts 读一通会话的评分事实：
//   - agent_sessions：时长 / 静音 / 意向 / 转人工
//   - call_logs：用户轮次 + 双方全文（created_at 带范围，走分区裁剪）
func loadSessionFacts(ctx context.Context, pool *pgxpool.Pool, tenantID, sessionID string) (*sessionFacts, error) {
	f := &sessionFacts{SessionID: sessionID}
	err := pool.QueryRow(ctx, `SELECT COALESCE(call_id, ''),
			COALESCE(final_intent, ''), COALESCE(intent_level, ''),
			COALESCE(termination_reason, ''), COALESCE(transferred_to, ''),
			COALESCE(duration_ms, 0), COALESCE(silence_ms, 0), start_at
		FROM agent_sessions WHERE session_id = $1 AND tenant_id = $2`,
		sessionID, tenantID,
	).Scan(&f.CallID, &f.FinalIntent, &f.IntentLevel, &f.TerminationReason,
		&f.TransferredTo, &f.DurationMS, &f.SilenceMS, new(time.Time))
	if err != nil {
		return nil, err
	}

	rows, err := pool.Query(ctx, `SELECT COALESCE(speaker, ''),
			COALESCE(audio_text, ''), COALESCE(tts_text, ''), COALESCE(llm_reply, '')
		FROM call_logs cl
		JOIN agent_sessions s ON s.session_id = cl.session_id
		WHERE cl.session_id = $1 AND cl.tenant_id = $2
		  AND cl.created_at >= s.start_at - INTERVAL '1 day'
		  AND cl.created_at <  s.start_at + INTERVAL '2 days'
		ORDER BY cl.seq ASC LIMIT 500`, sessionID, tenantID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()

	var userParts, botParts []string
	for rows.Next() {
		var speaker, audioText, ttsText, llmReply string
		if err := rows.Scan(&speaker, &audioText, &ttsText, &llmReply); err != nil {
			continue
		}
		switch speaker {
		case "user":
			f.UserTurns++
			if audioText != "" {
				userParts = append(userParts, audioText)
			}
		case "bot":
			text := ttsText
			if text == "" {
				text = llmReply
			}
			if text != "" {
				botParts = append(botParts, text)
			}
		}
	}
	f.UserText = strings.Join(userParts, "\n")
	f.BotText = strings.Join(botParts, "\n")
	return f, nil
}

// ensureScorecard 取评分卡：id>0 按 id；否则取第一张启用的；都没有就建一张内置默认卡。
// 返回 (id, name, kind, 维度列表)。
func ensureScorecard(ctx context.Context, pool *pgxpool.Pool, tenantID string, id int64) (int64, string, string, []qualityDim, error) {
	var (
		cardID    int64
		name      string
		kind      string
		dimsBytes []byte
	)
	q := `SELECT scorecard_id, name, COALESCE(kind, 'rule'), dimensions
		FROM quality_scorecards WHERE tenant_id = $1 `
	if id > 0 {
		err := pool.QueryRow(ctx, q+`AND scorecard_id = $2`, tenantID, id).
			Scan(&cardID, &name, &kind, &dimsBytes)
		if err != nil {
			return 0, "", "", nil, fmt.Errorf("scorecard_not_found")
		}
	} else {
		err := pool.QueryRow(ctx, q+`AND COALESCE(enabled, TRUE) ORDER BY scorecard_id ASC LIMIT 1`, tenantID).
			Scan(&cardID, &name, &kind, &dimsBytes)
		if err == pgx.ErrNoRows {
			if err := pool.QueryRow(ctx, `INSERT INTO quality_scorecards
					(tenant_id, name, description, kind, dimensions)
				VALUES ($1, '默认质检卡', '系统内置规则维度，可直接改或复制扩展', 'rule', $2::jsonb)
				RETURNING scorecard_id, name, kind, dimensions`,
				tenantID, defaultQualityDims).Scan(&cardID, &name, &kind, &dimsBytes); err != nil {
				return 0, "", "", nil, err
			}
		} else if err != nil {
			return 0, "", "", nil, err
		}
	}

	var dims []qualityDim
	if err := json.Unmarshal(dimsBytes, &dims); err != nil || len(dims) == 0 {
		_ = json.Unmarshal([]byte(defaultQualityDims), &dims)
	}
	return cardID, name, kind, dims, nil
}

// evalRuleDims — 逐维度判定并算加权总分（百分制）
func evalRuleDims(dims []qualityDim, f *sessionFacts) ([]qualityDimResult, float64) {
	allText := f.UserText + "\n" + f.BotText
	outs := make([]qualityDimResult, 0, len(dims))
	var totalW, gotW float64

	for _, d := range dims {
		w := d.Weight
		if w <= 0 {
			w = 1
		}
		res := qualityDimResult{Key: d.Key, Label: d.Label, Weight: d.Weight}
		switch d.Type {
		case "banned":
			hits := matchWords(allText, d.Params.Words)
			res.Passed = len(hits) == 0
			if res.Passed {
				res.Detail = "未命中违规话术"
			} else {
				res.Detail = "命中违规话术：" + strings.Join(hits, "、")
			}
		case "keyword":
			hits := matchWords(allText, d.Params.Words)
			res.Passed = len(hits) > 0
			if res.Passed {
				res.Detail = "命中话术：" + strings.Join(hits, "、")
			} else {
				res.Detail = "未使用预期礼貌用语"
			}
		case "no_transfer":
			res.Passed = strings.TrimSpace(f.TransferredTo) == ""
			if res.Passed {
				res.Detail = "全程由 AI 完成，无转人工"
			} else {
				res.Detail = "已转人工：" + f.TransferredTo
			}
		case "intent_known":
			res.Passed = strings.TrimSpace(f.FinalIntent) != ""
			if res.Passed {
				res.Detail = "识别到意向：" + f.FinalIntent
			} else {
				res.Detail = "未识别到客户意向"
			}
		case "turn_range":
			res.Passed = float64(f.UserTurns) >= d.Params.Min && float64(f.UserTurns) <= d.Params.Max
			res.Detail = fmt.Sprintf("客户发言 %d 轮（要求 %.0f-%.0f）",
				f.UserTurns, d.Params.Min, d.Params.Max)
		case "silence_max":
			res.Passed = f.SilenceMS <= d.Params.MS
			res.Detail = fmt.Sprintf("静音合计 %d ms（上限 %d ms）", f.SilenceMS, d.Params.MS)
		case "min_duration":
			res.Passed = f.DurationMS >= d.Params.MS
			res.Detail = fmt.Sprintf("通话时长 %d ms（下限 %d ms）", f.DurationMS, d.Params.MS)
		default:
			res.Passed = true
			res.Detail = "未识别的维度类型，默认通过"
		}
		if res.Passed {
			res.Score = 100
			gotW += w
		}
		totalW += w
		outs = append(outs, res)
	}

	score := 0.0
	if totalW > 0 {
		score = round2(gotW / totalW * 100)
	}
	return outs, score
}

// llmScore — 让 LLM 按评分卡维度打分，返回 (分数, 等级, 评语, 维度明细)
func llmScore(ctx context.Context, llmChat func(context.Context, string, string) (string, error),
	f *sessionFacts, dims []qualityDim) (float64, string, string, any, error) {
	var dimLines strings.Builder
	for i, d := range dims {
		fmt.Fprintf(&dimLines, "%d. %s（key=%s，权重 %.0f）\n", i+1, d.Label, d.Key, d.Weight)
	}
	if dimLines.Len() == 0 {
		dimLines.WriteString("1. 服务态度\n2. 需求理解\n3. 合规性\n")
	}

	sysPrompt := fmt.Sprintf(`你是呼叫中心质检专家。请对这段 AI 客服通话按下列维度打分（0-100，越高越好）：
%s
只输出 JSON，不要解释，格式严格为：
{"score":0-100,"grade":"A|B|C|D","dimensions":[{"key":"维度key","label":"维度名","score":0-100,"comment":"一句话依据"}],"comment":"总体评语"}
等级标准：A>=90，B>=75，C>=60，D<60。`, dimLines.String())

	var sb strings.Builder
	sb.WriteString("【客户】\n")
	if f.UserText == "" {
		sb.WriteString("（无客户语音）\n")
	} else {
		sb.WriteString(f.UserText + "\n")
	}
	sb.WriteString("\n【AI 客服】\n")
	if f.BotText == "" {
		sb.WriteString("（无机器人播报）\n")
	} else {
		sb.WriteString(f.BotText + "\n")
	}
	fmt.Fprintf(&sb, "\n通话时长 %d ms，客户发言 %d 轮，最终意向：%s，结束原因：%s。\n",
		f.DurationMS, f.UserTurns, orDash(f.FinalIntent), orDash(f.TerminationReason))

	raw, err := llmChat(ctx, sysPrompt, sb.String())
	if err != nil {
		return 0, "", "", nil, err
	}
	js := stripCodeFence(raw)
	if !strings.HasPrefix(js, "{") {
		// 小模型常忽略 JSON 约束：追加一句硬约束再试一次
		if raw2, err2 := llmChat(ctx, sysPrompt,
			"只输出一个 JSON 对象，不要任何解释文字、不要 markdown。\n\n"+sb.String()); err2 == nil {
			raw, js = raw2, stripCodeFence(raw2)
		}
	}

	parsed := struct {
		Score      float64 `json:"score"`
		Grade      string  `json:"grade"`
		Dimensions []struct {
			Key     string  `json:"key"`
			Label   string  `json:"label"`
			Score   float64 `json:"score"`
			Comment string  `json:"comment"`
		} `json:"dimensions"`
		Comment string `json:"comment"`
	}{}
	if err := json.Unmarshal([]byte(js), &parsed); err != nil {
		return 0, "", "", nil, fmt.Errorf("invalid llm json: %w (raw=%.200s)", err, raw)
	}
	if parsed.Score < 0 {
		parsed.Score = 0
	}
	if parsed.Score > 100 {
		parsed.Score = 100
	}

	dims2 := make([]qualityDimResult, 0, len(parsed.Dimensions))
	for _, d := range parsed.Dimensions {
		dims2 = append(dims2, qualityDimResult{
			Key: d.Key, Label: d.Label, Weight: 0,
			Passed: d.Score >= 60, Score: round2(d.Score), Detail: d.Comment,
		})
	}
	grade := strings.TrimSpace(parsed.Grade)
	if grade == "" {
		grade = qualityGrade(parsed.Score)
	}
	return round2(parsed.Score), grade, parsed.Comment, dims2, nil
}

// stripCodeFence — LLM 输出不一定守规矩：可能包 ```json```，也可能前后带解释文字。
// 这里先剥代码围栏，再退化为「取第一个 { 到最后一个 }」。
func stripCodeFence(s string) string {
	s = strings.TrimSpace(s)
	if strings.HasPrefix(s, "```") {
		if i := strings.Index(s, "\n"); i >= 0 {
			s = s[i+1:]
		}
		s = strings.TrimSuffix(strings.TrimSpace(s), "```")
		s = strings.TrimSpace(s)
	}
	if i, j := strings.Index(s, "{"), strings.LastIndex(s, "}"); i >= 0 && j > i {
		return s[i : j+1]
	}
	return s
}

// matchWords — 返回命中的关键词（去重）
func matchWords(text string, words []string) []string {
	if text == "" || len(words) == 0 {
		return nil
	}
	var hits []string
	seen := make(map[string]bool, len(words))
	for _, w := range words {
		w = strings.TrimSpace(w)
		if w == "" || seen[w] {
			continue
		}
		seen[w] = true
		if strings.Contains(text, w) {
			hits = append(hits, w)
		}
	}
	return hits
}

func countPassed(rs []qualityDimResult) int {
	n := 0
	for _, r := range rs {
		if r.Passed {
			n++
		}
	}
	return n
}

// qualityGrade — 百分制转等级
func qualityGrade(score float64) string {
	switch {
	case score >= 90:
		return "A"
	case score >= 75:
		return "B"
	case score >= 60:
		return "C"
	default:
		return "D"
	}
}

func round2(f float64) float64 {
	return float64(int64(f*100+0.5)) / 100
}

func orDash(s string) string {
	if strings.TrimSpace(s) == "" {
		return "-"
	}
	return s
}
