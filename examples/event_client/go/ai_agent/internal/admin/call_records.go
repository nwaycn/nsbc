// Package admin — 通话记录（整通列表 + 逐轮对话 + 录音）。
//
// 数据来源:
//   - agent_sessions   → 整通维度（号码/时长/意向/录音路径 recording_path）
//   - call_logs        → 消息维度（speaker=user|bot，同一轮共用 turn_id）
//   - nsbcd recording  → recording_path 是相对 recording 根的路径，本文件负责切片/整通下发
//
// 路由（Auth + TenantMiddleware）:
//
//	GET /admin/v1/tenants/:tenant_id/call-records
//	GET /admin/v1/tenants/:tenant_id/call-records/:session_id/turns
//	GET /admin/v1/tenants/:tenant_id/call-records/:session_id/audio
//	GET /admin/v1/tenants/:tenant_id/call-records/:session_id/turns/:turn_id/audio?speaker=user|bot
package admin

import (
	"encoding/csv"
	"fmt"
	"net/http"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"time"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"
)

// callRecordFilter 把「列表 / 导出」共用的查询条件拼出来（$1 固定为 tenant_id）。
//
// keyword 默认只匹号码/通话ID；in_transcript=1 时同时匹配对话内容。
// call_logs 按 created_at 天分区，所以子查询一律带 start_at 附近的时间范围，
// 否则会退化成全分区扫描。
func callRecordFilter(c *gin.Context) (string, []any) {
	where := []string{"s.tenant_id = $1"}
	args := []any{c.Param("tenant_id")}

	if kw := strings.TrimSpace(c.Query("keyword")); kw != "" {
		args = append(args, "%"+kw+"%")
		n := len(args)
		clause := fmt.Sprintf(
			"(s.origin_number ILIKE $%d OR s.destination ILIKE $%d OR s.call_id ILIKE $%d)", n, n, n)
		if c.Query("in_transcript") == "1" {
			clause = fmt.Sprintf(`(%s OR EXISTS (
				SELECT 1 FROM call_logs cl
				WHERE cl.session_id = s.session_id
				  AND cl.created_at >= s.start_at - INTERVAL '1 day'
				  AND cl.created_at <  s.start_at + INTERVAL '2 days'
				  AND (cl.audio_text ILIKE $%d OR cl.llm_reply ILIKE $%d OR cl.tts_text ILIKE $%d)))`,
				clause, n, n, n)
		}
		where = append(where, clause)
	}
	if dir := c.Query("direction"); dir != "" {
		args = append(args, dir)
		where = append(where, fmt.Sprintf("s.direction = $%d", len(args)))
	}
	if lv := c.Query("intent_level"); lv != "" {
		args = append(args, lv)
		where = append(where, fmt.Sprintf("s.intent_level = $%d", len(args)))
	}
	if c.Query("has_recording") == "1" {
		where = append(where, "s.recording_path IS NOT NULL AND s.recording_path <> ''")
	}
	if from := c.Query("from"); from != "" {
		args = append(args, from)
		where = append(where, fmt.Sprintf("s.start_at >= $%d::date", len(args)))
	}
	if to := c.Query("to"); to != "" {
		args = append(args, to)
		where = append(where, fmt.Sprintf("s.start_at < ($%d::date + INTERVAL '1 day')", len(args)))
	}
	return strings.Join(where, " AND "), args
}

// turnCountSQL — 用户轮次数（带 created_at 范围做分区裁剪）
const turnCountSQL = `(SELECT COUNT(*) FROM call_logs cl
	WHERE cl.session_id = s.session_id AND cl.speaker = 'user'
	  AND cl.created_at >= s.start_at - INTERVAL '1 day'
	  AND cl.created_at <  s.start_at + INTERVAL '2 days')`

// NewCallRecordRoutes 注册通话记录相关接口。
// recordingDir 为空时录音接口统一返回 404（前端只显示文本）。
func NewCallRecordRoutes(protected *gin.RouterGroup, pool *pgxpool.Pool, recordingDir string) {
	if pool == nil {
		return
	}

	g := protected.Group("/admin/v1/tenants/:tenant_id/call-records")
	g.Use(TenantMiddleware())

	// -------- 整通列表 --------
	g.GET("", func(c *gin.Context) {
		page, _ := strconv.Atoi(c.DefaultQuery("page", "1"))
		if page < 1 {
			page = 1
		}
		pageSize, _ := strconv.Atoi(c.DefaultQuery("page_size", "20"))
		if pageSize < 1 || pageSize > 200 {
			pageSize = 20
		}

		cond, args := callRecordFilter(c)

		ctx := c.Request.Context()
		var total int64
		if err := pool.QueryRow(ctx, `SELECT COUNT(*) FROM agent_sessions s WHERE `+cond, args...).Scan(&total); err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}

		listArgs := append(append([]any{}, args...), pageSize, (page-1)*pageSize)
		q := fmt.Sprintf(`SELECT s.session_id, s.call_id, s.direction,
				COALESCE(s.origin_number, ''), COALESCE(s.destination, ''),
				COALESCE(s.status, ''), s.start_at, COALESCE(s.duration_ms, 0),
				COALESCE(s.final_intent, ''), COALESCE(s.intent_level, ''),
				COALESCE(s.termination_reason, ''),
				COALESCE(s.recording_path, ''), COALESCE(s.recording_ms, 0),
				COALESCE(%s, 0)
			FROM agent_sessions s
			WHERE %s
			ORDER BY s.start_at DESC
			LIMIT $%d OFFSET $%d`, turnCountSQL, cond, len(args)+1, len(args)+2)

		rows, err := pool.Query(ctx, q, listArgs...)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		defer rows.Close()

		items := make([]gin.H, 0, pageSize)
		for rows.Next() {
			var (
				sessionID, callID, direction         string
				origin, destination, status          string
				startAt                              time.Time
				durationMS                           int64
				finalIntent, intentLevel, termReason string
				recordingPath                        string
				recordingMS, turnCount               int64
			)
			if err := rows.Scan(&sessionID, &callID, &direction, &origin, &destination,
				&status, &startAt, &durationMS, &finalIntent, &intentLevel,
				&termReason, &recordingPath, &recordingMS, &turnCount); err != nil {
				continue
			}
			items = append(items, gin.H{
				"session_id":         sessionID,
				"call_id":            callID,
				"direction":          direction,
				"origin_number":      origin,
				"destination":        destination,
				"status":             status,
				"start_at":           startAt,
				"duration_ms":        durationMS,
				"final_intent":       finalIntent,
				"intent_level":       intentLevel,
				"termination_reason": termReason,
				"has_recording":      recordingPath != "",
				"recording_ms":       recordingMS,
				"turn_count":         turnCount,
			})
		}
		c.JSON(http.StatusOK, gin.H{
			"items": items, "total": total, "page": page, "page_size": pageSize,
		})
	})

	// -------- CSV 导出（与列表同一套筛选条件） --------
	g.GET("/export", func(c *gin.Context) {
		cond, args := callRecordFilter(c)
		q := fmt.Sprintf(`SELECT s.start_at, s.call_id, s.session_id, s.direction,
				COALESCE(s.origin_number, ''), COALESCE(s.destination, ''),
				COALESCE(s.status, ''), COALESCE(s.duration_ms, 0),
				COALESCE(s.final_intent, ''), COALESCE(s.intent_level, ''),
				COALESCE(s.termination_reason, ''),
				COALESCE(%s, 0),
				(s.recording_path IS NOT NULL AND s.recording_path <> '')
			FROM agent_sessions s
			WHERE %s
			ORDER BY s.start_at DESC
			LIMIT 50000`, turnCountSQL, cond)

		rows, err := pool.Query(c.Request.Context(), q, args...)
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		defer rows.Close()

		c.Header("Content-Type", "text/csv; charset=utf-8")
		c.Header("Content-Disposition",
			fmt.Sprintf(`attachment; filename="call-records-%s.csv"`, time.Now().Format("20060102-150405")))
		// Excel 打开 UTF-8 CSV 需要 BOM，否则中文乱码
		_, _ = c.Writer.WriteString("\xEF\xBB\xBF")

		w := csv.NewWriter(c.Writer)
		_ = w.Write([]string{"开始时间", "通话ID", "会话ID", "方向", "主叫", "被叫", "状态",
			"时长(秒)", "轮次", "最终意向", "意向等级", "结束原因", "是否有录音"})

		n := 0
		for rows.Next() {
			var (
				startAt                              time.Time
				callID, sessionID, direction         string
				origin, destination, status          string
				durationMS                           int64
				finalIntent, intentLevel, termReason string
				turnCount                            int64
				hasRec                               bool
			)
			if err := rows.Scan(&startAt, &callID, &sessionID, &direction, &origin, &destination,
				&status, &durationMS, &finalIntent, &intentLevel, &termReason,
				&turnCount, &hasRec); err != nil {
				continue
			}
			dirText := "呼出"
			if direction == "inbound" {
				dirText = "呼入"
			}
			recText := "无"
			if hasRec {
				recText = "有"
			}
			_ = w.Write([]string{
				startAt.Format("2006-01-02 15:04:05"), callID, sessionID, dirText,
				origin, destination, status, fmt.Sprintf("%.1f", float64(durationMS)/1000),
				strconv.FormatInt(turnCount, 10), finalIntent, intentLevel, termReason, recText,
			})
			// 边写边冲，避免大导出全压在内存
			if n++; n%500 == 0 {
				w.Flush()
			}
		}
		w.Flush()
	})

	// -------- 逐轮对话（微信式气泡数据） --------
	g.GET("/:session_id/turns", func(c *gin.Context) {
		tenantID := c.Param("tenant_id")
		sessionID := c.Param("session_id")
		ctx := c.Request.Context()

		var (
			callID, direction, origin, destination string
			status, finalIntent, intentLevel       string
			startAt                                time.Time
			durationMS, recordingMS                int64
			recordingPath                          string
		)
		err := pool.QueryRow(ctx, `SELECT call_id, direction,
				COALESCE(origin_number, ''), COALESCE(destination, ''),
				COALESCE(status, ''), COALESCE(final_intent, ''), COALESCE(intent_level, ''),
				start_at, COALESCE(duration_ms, 0),
				COALESCE(recording_path, ''), COALESCE(recording_ms, 0)
			FROM agent_sessions WHERE session_id = $1 AND tenant_id = $2`,
			sessionID, tenantID,
		).Scan(&callID, &direction, &origin, &destination, &status, &finalIntent,
			&intentLevel, &startAt, &durationMS, &recordingPath, &recordingMS)
		if err != nil {
			c.JSON(http.StatusNotFound, gin.H{"error": "session_not_found"})
			return
		}

		rows, err := pool.Query(ctx, `SELECT log_id, seq, COALESCE(turn_id, ''),
				COALESCE(speaker, ''), COALESCE(audio_text, ''), COALESCE(llm_reply, ''),
				COALESCE(tts_text, ''), COALESCE(intent, ''), COALESCE(confidence, 0),
				COALESCE(duration_ms, 0), COALESCE(started_ms, 0), COALESCE(ended_ms, 0),
				created_at
			FROM call_logs
			WHERE session_id = $1 AND tenant_id = $2 AND speaker IN ('user', 'bot')
			  AND created_at >= $3 AND created_at < $4
			ORDER BY seq ASC
			LIMIT 1000`, sessionID, tenantID, startAt.Add(-24*time.Hour), startAt.Add(48*time.Hour))
		if err != nil {
			c.JSON(http.StatusInternalServerError, gin.H{"error": err.Error()})
			return
		}
		defer rows.Close()

		turns := make([]gin.H, 0, 32)
		for rows.Next() {
			var (
				logID, seq            int64
				turnID, speaker       string
				audioText, llmReply   string
				ttsText, intent       string
				confidence            float64
				durationMS, startedMS int64
				endedMS               int64
				createdAt             time.Time
			)
			if err := rows.Scan(&logID, &seq, &turnID, &speaker, &audioText, &llmReply,
				&ttsText, &intent, &confidence, &durationMS, &startedMS, &endedMS,
				&createdAt); err != nil {
				continue
			}
			turns = append(turns, gin.H{
				"log_id":      logID,
				"seq":         seq,
				"turn_id":     turnID,
				"speaker":     speaker,
				"text":        pickText(speaker, audioText, llmReply, ttsText),
				"audio_text":  audioText,
				"llm_reply":   llmReply,
				"tts_text":    ttsText,
				"intent":      intent,
				"confidence":  confidence,
				"duration_ms": durationMS,
				"started_ms":  startedMS,
				"ended_ms":    endedMS,
				"created_at":  createdAt,
			})
		}

		c.JSON(http.StatusOK, gin.H{
			"session": gin.H{
				"session_id":    sessionID,
				"call_id":       callID,
				"direction":     direction,
				"origin_number": origin,
				"destination":   destination,
				"status":        status,
				"final_intent":  finalIntent,
				"intent_level":  intentLevel,
				"start_at":      startAt,
				"duration_ms":   durationMS,
				"has_recording": recordingPath != "",
				"recording_ms":  recordingMS,
			},
			"items": turns,
			"total": len(turns),
		})
	})

	// -------- 整通录音 --------
	g.GET("/:session_id/audio", func(c *gin.Context) {
		full, ok := resolveRecording(c, pool, recordingDir)
		if !ok {
			return
		}
		c.Header("Content-Type", "audio/wav")
		c.Header("Cache-Control", "no-store")
		c.File(full)
	})

	// -------- 单轮/单条录音（按 started_ms / ended_ms 切片，缓存） --------
	g.GET("/:session_id/turns/:turn_id/audio", func(c *gin.Context) {
		full, ok := resolveRecording(c, pool, recordingDir)
		if !ok {
			return
		}
		speaker := c.DefaultQuery("speaker", "bot")
		if speaker != "user" && speaker != "bot" {
			speaker = "bot"
		}
		turnID := c.Param("turn_id")

		var startedMS, endedMS int64
		err := pool.QueryRow(c.Request.Context(), `SELECT COALESCE(cl.started_ms, 0), COALESCE(cl.ended_ms, 0)
			FROM call_logs cl
			JOIN agent_sessions s ON s.session_id = cl.session_id
			WHERE cl.turn_id = $1 AND cl.speaker = $2 AND cl.session_id = $3
			  AND cl.created_at >= s.start_at - INTERVAL '1 day'
			  AND cl.created_at <  s.start_at + INTERVAL '2 days'
			ORDER BY cl.seq ASC LIMIT 1`,
			turnID, speaker, c.Param("session_id")).Scan(&startedMS, &endedMS)
		if err != nil || endedMS <= startedMS {
			// 没有时间戳（老数据）→ 退回整通录音，前端仍能听到声音
			c.Header("Content-Type", "audio/wav")
			c.Header("Cache-Control", "no-store")
			c.File(full)
			return
		}

		cacheDir := filepath.Join(os.TempDir(), "nsbc-turn-audio")
		_ = os.MkdirAll(cacheDir, 0o755)
		name := sanitize(sessionParam(c)) + "-" + sanitize(turnID) + "-" + speaker + ".wav"
		slice := filepath.Join(cacheDir, name)
		if _, statErr := os.Stat(slice); statErr != nil {
			if err := sliceAudio(full, slice, startedMS, endedMS); err != nil {
				c.Header("Content-Type", "audio/wav")
				c.Header("Cache-Control", "no-store")
				c.File(full)
				return
			}
		}
		c.Header("Content-Type", "audio/wav")
		c.Header("Cache-Control", "no-store")
		c.File(slice)
	})
}

// pickText — 气泡里显示哪段文字：用户看 ASR 原文，机器人优先看实际播报文本
func pickText(speaker, audioText, llmReply, ttsText string) string {
	if speaker == "user" {
		return audioText
	}
	if ttsText != "" {
		return ttsText
	}
	return llmReply
}

func sessionParam(c *gin.Context) string { return c.Param("session_id") }

// resolveRecording — 取 session 的录音绝对路径，失败直接写 HTTP 错误。
func resolveRecording(c *gin.Context, pool *pgxpool.Pool, recordingDir string) (string, bool) {
	if recordingDir == "" {
		c.JSON(http.StatusNotFound, gin.H{"error": "recording_dir_not_configured"})
		return "", false
	}
	var recPath string
	err := pool.QueryRow(c.Request.Context(), `SELECT COALESCE(recording_path, '')
		FROM agent_sessions WHERE session_id = $1 AND tenant_id = $2`,
		c.Param("session_id"), c.Param("tenant_id")).Scan(&recPath)
	if err != nil || recPath == "" {
		c.JSON(http.StatusNotFound, gin.H{"error": "recording_not_found"})
		return "", false
	}
	full, ok := safeJoin(recordingDir, recPath)
	if !ok {
		c.JSON(http.StatusBadRequest, gin.H{"error": "invalid_recording_path"})
		return "", false
	}
	if _, statErr := os.Stat(full); statErr != nil {
		c.JSON(http.StatusNotFound, gin.H{"error": "recording_file_missing", "path": recPath})
		return "", false
	}
	return full, true
}

// safeJoin — 把 rec_path 限制在录音根目录内，阻断 ../ 穿越与绝对路径。
func safeJoin(root, rel string) (string, bool) {
	if rel == "" {
		return "", false
	}
	norm := strings.TrimPrefix(filepath.ToSlash(filepath.Clean("/"+strings.ReplaceAll(rel, "\\", "/"))), "/")
	if norm == "" {
		return "", false
	}
	absRoot, err := filepath.Abs(root)
	if err != nil {
		return "", false
	}
	absFull, err := filepath.Abs(filepath.Join(absRoot, filepath.FromSlash(norm)))
	if err != nil {
		return "", false
	}
	if absFull != absRoot && !strings.HasPrefix(absFull, absRoot+string(os.PathSeparator)) {
		return "", false
	}
	return absFull, true
}

// sliceAudio — ffmpeg 切片（重编码 PCM，保证时长精确；-c copy 会按包边界截断）。
// ffmpeg 不可用时返回错误，由调用方退回整通录音。
func sliceAudio(src, dst string, startMS, endedMS int64) error {
	start := float64(startMS) / 1000
	dur := float64(endedMS-startMS) / 1000
	if dur <= 0 {
		return fmt.Errorf("empty slice")
	}
	// -ss 放 -i 前（输入定位，快）；-t 必须放 -i 后（输出时长），
	// 否则会被当成「输入只读原时间轴的前 N 秒」，切出来少不可控。
	cmd := exec.Command("ffmpeg", "-y", "-loglevel", "error",
		"-ss", fmt.Sprintf("%.3f", start),
		"-i", src, "-t", fmt.Sprintf("%.3f", dur),
		"-vn", "-c:a", "pcm_s16le", dst)
	if err := cmd.Run(); err != nil {
		return err
	}
	// ffmpeg 可能返回 0 但产出空文件（切点超出时长）
	if fi, err := os.Stat(dst); err != nil || fi.Size() == 0 {
		return fmt.Errorf("slice empty")
	}
	return nil
}

func sanitize(s string) string {
	var b strings.Builder
	for _, r := range s {
		switch {
		case r >= 'a' && r <= 'z', r >= 'A' && r <= 'Z', r >= '0' && r <= '9', r == '-', r == '_':
			b.WriteRune(r)
		default:
			b.WriteByte('_')
		}
	}
	if b.Len() == 0 {
		return "x"
	}
	return b.String()
}
