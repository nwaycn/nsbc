// kb_repo.go — 知识库业务仓储：文档 / FAQ / 索引闭环 / 删除级联。
//
// 文档依据：AI智能技能与知识库管理.md §4（文档）、§5（FAQ）、§4.5（索引）、§9（删除级联）、§8.1（两层状态机）。
//
// 关键事实（已核验，见 §2.1.4）：
//   - knowledge_documents 无 tenant_id → 归属靠 kb_id → knowledge_bases.tenant_id 一跳校验
//   - knowledge_chunks.doc_id 是 ON DELETE SET NULL → 删文档必须显式删切片，否则留孤儿
//   - knowledge_chunks.embedding 可空 → P0 同步索引直接写 NULL，无需迁移
//   - 两层状态机：kb = pending|building|ready|failed；doc P0 只用 pending|ready|failed
package pg

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"fmt"
	"log/slog"
	"strings"
	"time"
	"unicode/utf8"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
)

const (
	// MaxDocContentBytes 单篇文档正文上限（§4.3 容量限制）
	MaxDocContentBytes = 1 << 20
	// MaxDocsPerKB 单库文档上限
	MaxDocsPerKB = 200
	// SyncIndexMaxBytes 同步索引上限：>200KB 转异步（§4.5 / 审计 N9）
	SyncIndexMaxBytes = 200 << 10
	// MaxQuestionLen / MaxAnswerLen FAQ 字段上限（§5.1）
	MaxQuestionLen = 100
	MaxAnswerLen   = 500
	MaxKeywordLen  = 20
	MaxKeywords    = 10
)

// 索引状态枚举（§8.1 两层分开）
const (
	KBIndexPending  = "pending"
	KBIndexBuilding = "building"
	KBIndexReady    = "ready"
	KBIndexFailed   = "failed"

	DocIndexPending = "pending"
	DocIndexReady   = "ready"
	DocIndexFailed  = "failed"
)

// DocInput 文档业务端点入参（P0 只支持 manual/paste 纯文本）
type DocInput struct {
	Title      string `json:"title"`
	SourceType string `json:"source_type"`
	Content    string `json:"content"`
}

// QuestionInput FAQ 业务端点入参（统计列不接收，防前端覆盖 hits/good/bad）
type QuestionInput struct {
	Question string   `json:"question"`
	Answer   string   `json:"answer"`
	Keywords []string `json:"keywords"`
}

// docColumns 文档完整列（顺序与 scanDoc 一致）
const docColumns = `doc_id, kb_id, title, source_type, source_url, mime_type, file_size, content_hash,
	content, metadata, chunk_count, index_status, index_error, indexed_at, updated_by, created_at, updated_at`

func scanDoc(row pgx.Row) (*KnowledgeDocument, error) {
	var d KnowledgeDocument
	err := row.Scan(&d.DocID, &d.KBID, &d.Title, &d.SourceType, &d.SourceURL, &d.MimeType, &d.FileSize,
		&d.ContentHash, &d.Content, &d.Metadata, &d.ChunkCount, &d.IndexStatus, &d.IndexError, &d.IndexedAt,
		&d.UpdatedBy, &d.CreatedAt, &d.UpdatedAt)
	if err != nil {
		if isNoRows(err) {
			return nil, ErrNotFound
		}
		return nil, err
	}
	return &d, nil
}

// EnsureKBOwned 校验知识库归属（fail-closed：不存在 404、他人 403）。
func EnsureKBOwned(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string) error {
	if strings.TrimSpace(kbID) == "" {
		return bizErr("invalid", "kb_id 不能为空")
	}
	var owner *string
	err := pool.QueryRow(ctx, `SELECT tenant_id FROM knowledge_bases WHERE kb_id=$1`, kbID).Scan(&owner)
	if err != nil {
		if isNoRows(err) {
			return bizErr("not_found", "知识库不存在")
		}
		return fmt.Errorf("check kb owner: %w", err)
	}
	if owner == nil || *owner != tenantID {
		return bizErr("forbidden", "知识库不属于当前租户")
	}
	return nil
}

// kbChunkParams 读取切片参数（缺省 512/64）。
func kbChunkParams(ctx context.Context, pool *pgxpool.Pool, kbID string) (size, overlap int) {
	size, overlap = 512, 64
	var cs, co *int64
	if err := pool.QueryRow(ctx, `SELECT chunk_size, chunk_overlap FROM knowledge_bases WHERE kb_id=$1`, kbID).
		Scan(&cs, &co); err == nil {
		if cs != nil && *cs > 0 {
			size = int(*cs)
		}
		if co != nil && *co >= 0 && int(*co) < size {
			overlap = int(*co)
		}
	}
	return size, overlap
}

// =============================================================================
// 文档 CRUD
// =============================================================================

// ListDocuments 按 kb 列文档（强制归属校验，替代全局 /db/knowledge-documents）。
func ListDocuments(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string) ([]KnowledgeDocument, error) {
	if err := EnsureKBOwned(ctx, pool, tenantID, kbID); err != nil {
		return nil, err
	}
	rows, err := pool.Query(ctx, `SELECT `+docColumns+` FROM knowledge_documents
		WHERE kb_id=$1 ORDER BY doc_id DESC`, kbID)
	if err != nil {
		return nil, fmt.Errorf("list documents: %w", err)
	}
	defer rows.Close()
	out := make([]KnowledgeDocument, 0)
	for rows.Next() {
		d, err := scanDoc(rows)
		if err != nil {
			return nil, err
		}
		out = append(out, *d)
	}
	return out, rows.Err()
}

// CreateDocument 新建文档：校验归属/容量，落库 pending，并把 kb 置 pending（审计 N6）。
func CreateDocument(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string, in DocInput, operator int64) (*KnowledgeDocument, error) {
	if err := EnsureKBOwned(ctx, pool, tenantID, kbID); err != nil {
		return nil, err
	}
	in.Title = strings.TrimSpace(in.Title)
	if in.Title == "" {
		return nil, bizErr("invalid", "文档标题不能为空")
	}
	if strings.TrimSpace(in.Content) == "" {
		return nil, bizErr("invalid", "文档正文不能为空")
	}
	if len(in.Content) > MaxDocContentBytes {
		return nil, bizErr("invalid", "单篇文档正文不能超过 1MB")
	}
	if in.SourceType != "paste" {
		in.SourceType = "manual"
	}

	var docCount int
	var kbStatus string
	if err := pool.QueryRow(ctx, `SELECT doc_count, index_status FROM knowledge_bases WHERE kb_id=$1`, kbID).
		Scan(&docCount, &kbStatus); err != nil {
		return nil, fmt.Errorf("read kb: %w", err)
	}
	if kbStatus == KBIndexBuilding {
		return nil, bizErr("conflict", "知识库正在索引中，请稍后再试")
	}
	if docCount >= MaxDocsPerKB {
		return nil, bizErr("invalid", fmt.Sprintf("单库文档不能超过 %d 篇", MaxDocsPerKB))
	}

	var operatorPtr *int64
	if operator > 0 {
		operatorPtr = &operator
	}
	var docID int64
	err := pool.QueryRow(ctx, `
INSERT INTO knowledge_documents (kb_id, title, source_type, content, file_size, content_hash, chunk_count, index_status, updated_by)
VALUES ($1,$2,$3,$4,$5,$6,0,$7,$8) RETURNING doc_id`,
		kbID, in.Title, in.SourceType, in.Content, len(in.Content), sha256Hex(in.Content), DocIndexPending, operatorPtr).Scan(&docID)
	if err != nil {
		return nil, fmt.Errorf("insert document: %w", err)
	}
	if _, err := pool.Exec(ctx, `UPDATE knowledge_bases SET index_status=$2, index_error=NULL WHERE kb_id=$1`,
		kbID, KBIndexPending); err != nil {
		slog.Warn("kb set pending failed", "kb", kbID, "err", err)
	}
	return GetDocumentForTenant(ctx, pool, tenantID, docID)
}

// GetDocumentForTenant 按 doc_id 读文档（带归属两跳校验）。
func GetDocumentForTenant(ctx context.Context, pool *pgxpool.Pool, tenantID string, docID int64) (*KnowledgeDocument, error) {
	row := pool.QueryRow(ctx, `SELECT `+prefixCols("d", docColumns)+`
		FROM knowledge_documents d JOIN knowledge_bases b ON b.kb_id = d.kb_id
		WHERE d.doc_id=$1 AND b.tenant_id=$2`, docID, tenantID)
	d, err := scanDoc(row)
	if err != nil {
		if err == ErrNotFound {
			return nil, bizErr("not_found", "文档不存在或不属于当前租户")
		}
		return nil, err
	}
	return d, nil
}

// prefixCols 给逗号分隔的列名加表别名前缀（避免 JOIN 时列名歧义）。
func prefixCols(alias, cols string) string {
	parts := strings.Split(cols, ",")
	for i, p := range parts {
		parts[i] = alias + "." + strings.TrimSpace(p)
	}
	return strings.Join(parts, ", ")
}

// UpdateDocument 全量替换正文：删旧切片 + 文档重置 pending + kb 扣减旧切片数并置 pending（M5/N6）。
func UpdateDocument(ctx context.Context, pool *pgxpool.Pool, tenantID string, docID int64, in DocInput, operator int64) (*KnowledgeDocument, error) {
	if strings.TrimSpace(in.Title) == "" {
		return nil, bizErr("invalid", "文档标题不能为空")
	}
	if strings.TrimSpace(in.Content) == "" {
		return nil, bizErr("invalid", "文档正文不能为空")
	}
	if len(in.Content) > MaxDocContentBytes {
		return nil, bizErr("invalid", "单篇文档正文不能超过 1MB")
	}

	tx, err := pool.Begin(ctx)
	if err != nil {
		return nil, fmt.Errorf("begin: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	var (
		kbID      string
		oldChunks int64
		owner     *string
		kbStatus  string
	)
	err = tx.QueryRow(ctx, `
SELECT d.kb_id, d.chunk_count, b.tenant_id, b.index_status
  FROM knowledge_documents d JOIN knowledge_bases b ON b.kb_id = d.kb_id
 WHERE d.doc_id = $1 FOR UPDATE OF d, b`, docID).Scan(&kbID, &oldChunks, &owner, &kbStatus)
	if err != nil {
		if isNoRows(err) {
			return nil, bizErr("not_found", "文档不存在")
		}
		return nil, fmt.Errorf("lock document: %w", err)
	}
	if owner == nil || *owner != tenantID {
		return nil, bizErr("forbidden", "文档不属于当前租户")
	}
	if kbStatus == KBIndexBuilding {
		return nil, bizErr("conflict", "知识库正在索引中，请稍后再试")
	}

	if _, err := tx.Exec(ctx, `DELETE FROM knowledge_chunks WHERE doc_id=$1`, docID); err != nil {
		return nil, fmt.Errorf("delete old chunks: %w", err)
	}
	var operatorPtr *int64
	if operator > 0 {
		operatorPtr = &operator
	}
	_, err = tx.Exec(ctx, `
UPDATE knowledge_documents SET title=$2, source_type=$3, content=$4, file_size=$5, content_hash=$6,
	chunk_count=0, index_status=$7, indexed_at=NULL, index_error=NULL, updated_by=$8
 WHERE doc_id=$1`,
		docID, in.Title, normalizeSourceType(in.SourceType), in.Content, len(in.Content), sha256Hex(in.Content),
		DocIndexPending, operatorPtr)
	if err != nil {
		return nil, fmt.Errorf("update document: %w", err)
	}
	_, err = tx.Exec(ctx, `
UPDATE knowledge_bases SET chunk_count = GREATEST(chunk_count - $2, 0), index_status=$3, index_error=NULL
 WHERE kb_id=$1`, kbID, oldChunks, KBIndexPending)
	if err != nil {
		return nil, fmt.Errorf("update kb stats: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return nil, fmt.Errorf("commit: %w", err)
	}
	return GetDocumentForTenant(ctx, pool, tenantID, docID)
}

func normalizeSourceType(s string) string {
	if s == "paste" || s == "manual" {
		return s
	}
	return "manual"
}

// DeleteDocument 删除文档 + 显式删切片 + 回写 kb 统计；kb building 中 409（N6/N7）。
func DeleteDocument(ctx context.Context, pool *pgxpool.Pool, tenantID string, docID int64) error {
	tx, err := pool.Begin(ctx)
	if err != nil {
		return fmt.Errorf("begin: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	var (
		kbID      string
		oldChunks int64
		owner     *string
		kbStatus  string
	)
	err = tx.QueryRow(ctx, `
SELECT d.kb_id, d.chunk_count, b.tenant_id, b.index_status
  FROM knowledge_documents d JOIN knowledge_bases b ON b.kb_id = d.kb_id
 WHERE d.doc_id = $1 FOR UPDATE OF d, b`, docID).Scan(&kbID, &oldChunks, &owner, &kbStatus)
	if err != nil {
		if isNoRows(err) {
			return bizErr("not_found", "文档不存在")
		}
		return fmt.Errorf("lock document: %w", err)
	}
	if owner == nil || *owner != tenantID {
		return bizErr("forbidden", "文档不属于当前租户")
	}
	if kbStatus == KBIndexBuilding {
		return bizErr("conflict", "知识库正在索引中，请先等待索引完成")
	}
	// knowledge_chunks.doc_id 是 ON DELETE SET NULL，必须显式删，否则留孤儿切片
	if _, err := tx.Exec(ctx, `DELETE FROM knowledge_chunks WHERE doc_id=$1`, docID); err != nil {
		return fmt.Errorf("delete chunks: %w", err)
	}
	if _, err := tx.Exec(ctx, `DELETE FROM knowledge_documents WHERE doc_id=$1`, docID); err != nil {
		return fmt.Errorf("delete document: %w", err)
	}
	if _, err := tx.Exec(ctx, `
UPDATE knowledge_bases SET doc_count = GREATEST(doc_count - 1, 0),
	chunk_count = GREATEST(chunk_count - $2, 0) WHERE kb_id=$1`, kbID, oldChunks); err != nil {
		return fmt.Errorf("update kb stats: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return fmt.Errorf("commit: %w", err)
	}
	return nil
}

// DeleteKnowledgeBase 删除知识库：building 中 409；先置空场景引用（该列无 FK），再删（级联 docs/chunks/questions）。
func DeleteKnowledgeBase(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string) (int64, error) {
	tx, err := pool.Begin(ctx)
	if err != nil {
		return 0, fmt.Errorf("begin: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	var owner *string
	var status string
	err = tx.QueryRow(ctx, `SELECT tenant_id, index_status FROM knowledge_bases WHERE kb_id=$1 FOR UPDATE`, kbID).
		Scan(&owner, &status)
	if err != nil {
		if isNoRows(err) {
			return 0, bizErr("not_found", "知识库不存在")
		}
		return 0, fmt.Errorf("lock kb: %w", err)
	}
	if owner == nil || *owner != tenantID {
		return 0, bizErr("forbidden", "知识库不属于当前租户")
	}
	if status == KBIndexBuilding {
		return 0, bizErr("conflict", "知识库正在索引中，请等待索引完成后再删除")
	}

	// scenarios.knowledge_base_id 无 FK（§2.1.4 第 14 项），必须应用层置空
	tag, err := tx.Exec(ctx, `UPDATE scenarios SET knowledge_base_id=NULL, updated_at=NOW()
		WHERE tenant_id=$1 AND knowledge_base_id=$2`, tenantID, kbID)
	if err != nil {
		return 0, fmt.Errorf("clear scenario refs: %w", err)
	}
	if _, err := tx.Exec(ctx, `DELETE FROM knowledge_bases WHERE kb_id=$1`, kbID); err != nil {
		return 0, fmt.Errorf("delete kb: %w", err)
	}
	if err := tx.Commit(ctx); err != nil {
		return 0, fmt.Errorf("commit: %w", err)
	}
	return tag.RowsAffected(), nil
}

// =============================================================================
// FAQ 问答对（统计列只读，白名单写 question/answer/keywords）
// =============================================================================

func validateQuestion(in *QuestionInput) error {
	in.Question = strings.TrimSpace(in.Question)
	in.Answer = strings.TrimSpace(in.Answer)
	if in.Question == "" || in.Answer == "" {
		return bizErr("invalid", "question / answer 不能为空")
	}
	if utf8.RuneCountInString(in.Question) > MaxQuestionLen {
		return bizErr("invalid", fmt.Sprintf("question 不能超过 %d 字", MaxQuestionLen))
	}
	if utf8.RuneCountInString(in.Answer) > MaxAnswerLen {
		return bizErr("invalid", fmt.Sprintf("answer 不能超过 %d 字", MaxAnswerLen))
	}
	if len(in.Keywords) > MaxKeywords {
		return bizErr("invalid", fmt.Sprintf("keywords 最多 %d 个", MaxKeywords))
	}
	for _, kw := range in.Keywords {
		if utf8.RuneCountInString(kw) > MaxKeywordLen {
			return bizErr("invalid", fmt.Sprintf("单个 keyword 不能超过 %d 字", MaxKeywordLen))
		}
	}
	if in.Keywords == nil {
		in.Keywords = []string{}
	}
	return nil
}

// ListQuestions 列出 kb 下问答对。
func ListQuestions(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string) ([]KnowledgeQuestion, error) {
	if err := EnsureKBOwned(ctx, pool, tenantID, kbID); err != nil {
		return nil, err
	}
	rows, err := pool.Query(ctx, `
SELECT kq_id, kb_id, question, answer, keywords, hits, good_answer, bad_answer, origin, updated_by, created_at, updated_at
  FROM knowledge_questions WHERE kb_id=$1 ORDER BY kq_id ASC`, kbID)
	if err != nil {
		return nil, fmt.Errorf("list questions: %w", err)
	}
	defer rows.Close()
	out := make([]KnowledgeQuestion, 0)
	for rows.Next() {
		var q KnowledgeQuestion
		if err := rows.Scan(&q.KQID, &q.KBID, &q.Question, &q.Answer, &q.Keywords, &q.Hits,
			&q.GoodAnswer, &q.BadAnswer, &q.Origin, &q.UpdatedBy, &q.CreatedAt, &q.UpdatedAt); err != nil {
			return nil, err
		}
		out = append(out, q)
	}
	return out, rows.Err()
}

// CreateQuestion 新建 FAQ（origin 由调用方指定：manual / ai）。
func CreateQuestion(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string, in QuestionInput, origin string, operator int64) (*KnowledgeQuestion, error) {
	if err := EnsureKBOwned(ctx, pool, tenantID, kbID); err != nil {
		return nil, err
	}
	if err := validateQuestion(&in); err != nil {
		return nil, err
	}
	if origin == "" {
		origin = "manual"
	}
	var op *int64
	if operator > 0 {
		op = &operator
	}
	var id int64
	err := pool.QueryRow(ctx, `
INSERT INTO knowledge_questions (kb_id, question, answer, keywords, origin, updated_by)
VALUES ($1,$2,$3,$4,$5,$6) RETURNING kq_id`, kbID, in.Question, in.Answer, in.Keywords, origin, op).Scan(&id)
	if err != nil {
		return nil, fmt.Errorf("insert question: %w", err)
	}
	return getQuestion(ctx, pool, kbID, id)
}

// UpdateQuestion 编辑 FAQ（不接收统计列）。
func UpdateQuestion(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string, kqID int64, in QuestionInput, operator int64) (*KnowledgeQuestion, error) {
	if err := EnsureKBOwned(ctx, pool, tenantID, kbID); err != nil {
		return nil, err
	}
	if err := validateQuestion(&in); err != nil {
		return nil, err
	}
	var op *int64
	if operator > 0 {
		op = &operator
	}
	tag, err := pool.Exec(ctx, `
UPDATE knowledge_questions SET question=$3, answer=$4, keywords=$5, updated_by=$6
 WHERE kq_id=$1 AND kb_id=$2`, kqID, kbID, in.Question, in.Answer, in.Keywords, op)
	if err != nil {
		return nil, fmt.Errorf("update question: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return nil, bizErr("not_found", "问答对不存在")
	}
	return getQuestion(ctx, pool, kbID, kqID)
}

// DeleteQuestion 删除 FAQ。
func DeleteQuestion(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string, kqID int64) error {
	if err := EnsureKBOwned(ctx, pool, tenantID, kbID); err != nil {
		return err
	}
	tag, err := pool.Exec(ctx, `DELETE FROM knowledge_questions WHERE kq_id=$1 AND kb_id=$2`, kqID, kbID)
	if err != nil {
		return fmt.Errorf("delete question: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return bizErr("not_found", "问答对不存在")
	}
	return nil
}

func getQuestion(ctx context.Context, pool *pgxpool.Pool, kbID string, kqID int64) (*KnowledgeQuestion, error) {
	var q KnowledgeQuestion
	err := pool.QueryRow(ctx, `
SELECT kq_id, kb_id, question, answer, keywords, hits, good_answer, bad_answer, origin, updated_by, created_at, updated_at
  FROM knowledge_questions WHERE kq_id=$1 AND kb_id=$2`, kqID, kbID).
		Scan(&q.KQID, &q.KBID, &q.Question, &q.Answer, &q.Keywords, &q.Hits, &q.GoodAnswer, &q.BadAnswer,
			&q.Origin, &q.UpdatedBy, &q.CreatedAt, &q.UpdatedAt)
	if err != nil {
		if isNoRows(err) {
			return nil, bizErr("not_found", "问答对不存在")
		}
		return nil, err
	}
	return &q, nil
}

// IncrementQuestionHits 运行时命中统计（原子 +1，避免丢失更新；文档 §5.3）。
func IncrementQuestionHits(ctx context.Context, pool *pgxpool.Pool, kqID int64) {
	if _, err := pool.Exec(ctx, `UPDATE knowledge_questions SET hits = hits + 1 WHERE kq_id=$1`, kqID); err != nil {
		slog.Warn("increment question hits failed", "kq_id", kqID, "err", err)
	}
}

// =============================================================================
// 切片算法（§4.5 定稿：按字符，段落 → 句末 → 硬切，重叠回退到句首）
// =============================================================================

var sentenceEnds = []rune{'。', '！', '？', '；', '\n', '!', '?', ';'}

// SplitText 按 chunk_size/overlap 切分（导出供试跑台/单测复用）。
func SplitText(content string, size, overlap int) []string {
	if size <= 0 {
		size = 512
	}
	if overlap < 0 || overlap >= size {
		overlap = 64
	}
	content = strings.ReplaceAll(content, "\r\n", "\n")
	content = strings.TrimSpace(content)
	if content == "" {
		return nil
	}

	// 1) 按空行切段；段内超长再按句末切
	var seeds []string
	for _, para := range splitParagraphs(content) {
		para = strings.TrimSpace(para)
		if para == "" {
			continue
		}
		if utf8.RuneCountInString(para) <= size {
			seeds = append(seeds, para)
			continue
		}
		seeds = append(seeds, splitLongParagraph(para, size)...)
	}

	// 2) 合并过短段 + 加重叠
	var chunks []string
	var buf []rune
	flush := func() {
		if len(buf) == 0 {
			return
		}
		chunks = append(chunks, strings.TrimSpace(string(buf)))
		buf = buf[:0]
	}
	for _, seed := range seeds {
		r := []rune(seed)
		if len(buf)+len(r)+1 > size {
			flush()
		}
		if len(buf) > 0 {
			buf = append(buf, '\n')
		}
		buf = append(buf, r...)
	}
	flush()

	// 3) 重叠：回退到上一个句子起始位置，不切半个词
	if overlap > 0 && len(chunks) > 1 {
		out := make([]string, 0, len(chunks))
		out = append(out, chunks[0])
		for i := 1; i < len(chunks); i++ {
			prev := []rune(chunks[i-1])
			start := len(prev) - overlap
			if start < 0 {
				start = 0
			}
			// 向右找最近的句末标点（避免从句子中间开始）
			for j := start; j < len(prev); j++ {
				if isSentenceEnd(prev[j]) {
					start = j + 1
					break
				}
			}
			if start >= len(prev) {
				start = 0
			}
			out = append(out, strings.TrimSpace(string(prev[start:])+"\n"+chunks[i]))
		}
		return out
	}
	return chunks
}

func splitParagraphs(content string) []string {
	lines := strings.Split(content, "\n")
	var out []string
	var buf []string
	flush := func() {
		if len(buf) > 0 {
			out = append(out, strings.Join(buf, "\n"))
			buf = nil
		}
	}
	for _, ln := range lines {
		if strings.TrimSpace(ln) == "" {
			flush()
			continue
		}
		buf = append(buf, ln)
	}
	flush()
	return out
}

func splitLongParagraph(para string, size int) []string {
	r := []rune(para)
	var out []string
	var buf []rune
	for i := 0; i < len(r); i++ {
		buf = append(buf, r[i])
		if isSentenceEnd(r[i]) && len(buf) >= size {
			out = append(out, strings.TrimSpace(string(buf)))
			buf = buf[:0]
		}
	}
	if len(buf) > 0 {
		rest := []rune(strings.TrimSpace(string(buf)))
		// 单句仍超长 → 硬切，避免死循环
		for len(rest) > size {
			out = append(out, strings.TrimSpace(string(rest[:size])))
			rest = rest[size:]
		}
		if len(rest) > 0 {
			out = append(out, strings.TrimSpace(string(rest)))
		}
	}
	return out
}

func isSentenceEnd(r rune) bool {
	for _, e := range sentenceEnds {
		if r == e {
			return true
		}
	}
	return false
}

func sha256Hex(s string) string {
	sum := sha256.Sum256([]byte(s))
	return hex.EncodeToString(sum[:])
}

// =============================================================================
// 索引闭环（同步 ≤200KB；整库/超额异步）
// =============================================================================

// IndexResult 单篇索引结果。
type IndexResult struct {
	DocID      int64 `json:"doc_id"`
	ChunkCount int   `json:"chunk_count"`
	Async      bool  `json:"async"`
}

// IndexDocument 同步索引单篇文档（>200KB 返回 async 错误，由 admin 转 202 异步）。
func IndexDocument(ctx context.Context, pool *pgxpool.Pool, tenantID string, docID int64, allowAsync bool) (*IndexResult, error) {
	doc, err := GetDocumentForTenant(ctx, pool, tenantID, docID)
	if err != nil {
		return nil, err
	}
	if doc.Content == nil || strings.TrimSpace(*doc.Content) == "" {
		return nil, bizErr("invalid", "文档正文为空，无法索引")
	}
	if allowAsync && len(*doc.Content) > SyncIndexMaxBytes {
		return &IndexResult{DocID: docID, Async: true}, bizErr("async", "文档超过 200KB，已转异步索引")
	}

	tx, err := pool.Begin(ctx)
	if err != nil {
		return nil, fmt.Errorf("begin: %w", err)
	}
	defer func() { _ = tx.Rollback(ctx) }()

	// 单文档索引也短暂置 kb building（M4：否则整库可同时启动，互斥失效）
	var status string
	var owner *string
	err = tx.QueryRow(ctx, `SELECT index_status, tenant_id FROM knowledge_bases WHERE kb_id=$1 FOR UPDATE`, doc.KBID).
		Scan(&status, &owner)
	if err != nil {
		return nil, fmt.Errorf("lock kb: %w", err)
	}
	if owner == nil || *owner != tenantID {
		return nil, bizErr("forbidden", "知识库不属于当前租户")
	}
	if status == KBIndexBuilding {
		return nil, bizErr("conflict", "知识库正在索引中，请稍后重试")
	}
	if _, err := tx.Exec(ctx, `UPDATE knowledge_bases SET index_status=$2, index_error=NULL WHERE kb_id=$1`,
		doc.KBID, KBIndexBuilding); err != nil {
		return nil, fmt.Errorf("set kb building: %w", err)
	}

	size, overlap := kbChunkParams(ctx, pool, doc.KBID)
	n, err := chunkAndStore(ctx, tx, doc, size, overlap)
	if err != nil {
		_ = tx.Rollback(ctx)
		markDocFailed(ctx, pool, docID, err.Error())
		markKBFailed(ctx, pool, doc.KBID, "索引失败："+err.Error())
		return nil, fmt.Errorf("chunk document: %w", err)
	}
	if err := recomputeKBStats(ctx, tx, doc.KBID, ""); err != nil {
		return nil, err
	}
	if err := tx.Commit(ctx); err != nil {
		return nil, fmt.Errorf("commit: %w", err)
	}
	return &IndexResult{DocID: docID, ChunkCount: n}, nil
}

// chunkAndStore 删旧切片 → 批量写新切片 → 文档 ready（调用方持有事务与 kb 行锁）。
//
// 同步计算真向量（pgvector）：向量服务不可用时 embedding 写 NULL，
// 检索侧自动降级为 2-gram 关键词，不影响索引可用性。
func chunkAndStore(ctx context.Context, tx pgx.Tx, doc *KnowledgeDocument, size, overlap int) (int, error) {
	if _, err := tx.Exec(ctx, `DELETE FROM knowledge_chunks WHERE doc_id=$1`, doc.DocID); err != nil {
		return 0, fmt.Errorf("delete old chunks: %w", err)
	}
	chunks := SplitText(*doc.Content, size, overlap)
	if len(chunks) == 0 {
		return 0, fmt.Errorf("正文切分结果为空")
	}
	if vecs := embedChunksQuiet(ctx, doc.KBID, chunks); vecs != nil {
		// 有向量：切片与 embedding 一次写入（NULLIF 允许个别空值）
		if _, err := tx.Exec(ctx, `
INSERT INTO knowledge_chunks (kb_id, doc_id, chunk_seq, content, embedding)
SELECT $1, $2, t.ord - 1, t.c, NULLIF(t.v, '')::vector
  FROM unnest($3::text[], $4::text[]) WITH ORDINALITY AS t(c, v, ord)`,
			doc.KBID, doc.DocID, chunks, vecs); err != nil {
			return 0, fmt.Errorf("insert chunks with embedding: %w", err)
		}
	} else if _, err := tx.Exec(ctx, `
INSERT INTO knowledge_chunks (kb_id, doc_id, chunk_seq, content)
SELECT $1, $2, ord - 1, c FROM unnest($3::text[]) WITH ORDINALITY AS t(c, ord)`,
		doc.KBID, doc.DocID, chunks); err != nil {
		return 0, fmt.Errorf("insert chunks: %w", err)
	}
	if _, err := tx.Exec(ctx, `
UPDATE knowledge_documents SET chunk_count=$2, index_status=$3, indexed_at=NOW(), index_error=NULL
 WHERE doc_id=$1`, doc.DocID, len(chunks), DocIndexReady); err != nil {
		return 0, fmt.Errorf("update document status: %w", err)
	}
	return len(chunks), nil
}

// embedChunksQuiet 批量把切片转成 pgvector 字面量。
// 任一批次失败即整体返回 nil（调用方降级写 NULL），绝不因向量服务故障让索引失败。
func embedChunksQuiet(ctx context.Context, kbID string, chunks []string) []string {
	emb := Embedder()
	if emb == nil || !emb.Available() {
		return nil
	}
	const batchSize = 32
	out := make([]string, len(chunks))
	for i := 0; i < len(chunks); i += batchSize {
		end := i + batchSize
		if end > len(chunks) {
			end = len(chunks)
		}
		ictx, cancel := context.WithTimeout(ctx, embedIndexTimeout)
		vecs, err := emb.Embed(ictx, chunks[i:end])
		cancel()
		if err != nil {
			slog.Warn("kb embedding skipped, fallback to keyword retrieval",
				"kb_id", kbID, "batch_start", i, "err", err)
			return nil
		}
		for j, v := range vecs {
			out[i+j] = VectorLiteral(v)
		}
	}
	slog.Info("kb embedding done", "kb_id", kbID, "chunks", len(chunks), "model", emb.ModelName())
	return out
}

// recomputeKBStats 回写库级统计与状态（errMsg 非空 → failed）。
func recomputeKBStats(ctx context.Context, tx pgx.Tx, kbID, errMsg string) error {
	status := KBIndexReady
	var errPtr *string
	if errMsg != "" {
		status = KBIndexFailed
		errPtr = &errMsg
	}
	_, err := tx.Exec(ctx, `
UPDATE knowledge_bases kb SET
	doc_count    = (SELECT COUNT(*) FROM knowledge_documents WHERE kb_id=$1),
	chunk_count  = (SELECT COALESCE(SUM(chunk_count),0) FROM knowledge_documents WHERE kb_id=$1 AND index_status='ready'),
	index_status = $2::varchar,
	index_error  = $3::text,
	last_indexed_at = CASE WHEN $2::varchar = 'ready' THEN NOW() ELSE last_indexed_at END
 WHERE kb_id=$1`, kbID, status, errPtr)
	if err != nil {
		return fmt.Errorf("recompute kb stats: %w", err)
	}
	return nil
}

func markDocFailed(ctx context.Context, pool *pgxpool.Pool, docID int64, msg string) {
	if _, err := pool.Exec(ctx, `UPDATE knowledge_documents SET index_status=$2, index_error=$3, updated_at=NOW() WHERE doc_id=$1`,
		docID, DocIndexFailed, truncateErr(msg)); err != nil {
		slog.Warn("mark doc failed", "doc_id", docID, "err", err)
	}
}

func markKBFailed(ctx context.Context, pool *pgxpool.Pool, kbID, msg string) {
	if _, err := pool.Exec(ctx, `UPDATE knowledge_bases SET index_status=$2, index_error=$3, updated_at=NOW() WHERE kb_id=$1`,
		kbID, KBIndexFailed, truncateErr(msg)); err != nil {
		slog.Warn("mark kb failed", "kb_id", kbID, "err", err)
	}
}

func truncateErr(s string) string {
	r := []rune(s)
	if len(r) > 300 {
		return string(r[:300])
	}
	return s
}

// ReindexKB 整库异步索引：building 中 409；每批 ≤10 篇、批间 50ms 让出 CPU（§4.5）。
func ReindexKB(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string) (int, error) {
	if err := EnsureKBOwned(ctx, pool, tenantID, kbID); err != nil {
		return 0, err
	}
	var status string
	err := pool.QueryRow(ctx, `SELECT index_status FROM knowledge_bases WHERE kb_id=$1`, kbID).Scan(&status)
	if err != nil {
		return 0, fmt.Errorf("read kb status: %w", err)
	}
	if status == KBIndexBuilding {
		return 0, bizErr("conflict", "索引任务进行中，请稍后")
	}
	tag, err := pool.Exec(ctx, `UPDATE knowledge_bases SET index_status=$2, index_error=NULL
		WHERE kb_id=$1 AND index_status <> $2`, kbID, KBIndexBuilding)
	if err != nil {
		return 0, fmt.Errorf("set kb building: %w", err)
	}
	if tag.RowsAffected() == 0 {
		return 0, bizErr("conflict", "索引任务进行中，请稍后")
	}

	var total int
	if err := pool.QueryRow(ctx, `SELECT COUNT(*) FROM knowledge_documents WHERE kb_id=$1`, kbID).Scan(&total); err != nil {
		return 0, fmt.Errorf("count docs: %w", err)
	}
	docs, err := ListDocuments(ctx, pool, tenantID, kbID)
	if err != nil {
		return 0, err
	}
	ids := make([]int64, 0, len(docs))
	for _, d := range docs {
		ids = append(ids, d.DocID)
	}

	go runBulkIndex(pool, tenantID, kbID, ids)
	return total, nil
}

// runBulkIndex 后台批处理；每批检查 kb 是否仍存在且仍处于 building（删除/取消即退出）。
func runBulkIndex(pool *pgxpool.Pool, tenantID, kbID string, docIDs []int64) {
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Minute)
	defer cancel()

	size, overlap := kbChunkParams(ctx, pool, kbID)
	var failed []string
	for i, docID := range docIDs {
		// 每篇前检查 kb 是否还在 building（删库/被取消则立即退出，避免写孤儿切片）
		var status string
		if err := pool.QueryRow(ctx, `SELECT index_status FROM knowledge_bases WHERE kb_id=$1`, kbID).Scan(&status); err != nil {
			slog.Info("bulk index aborted: kb missing", "kb", kbID)
			return
		}
		if status != KBIndexBuilding {
			slog.Info("bulk index aborted: kb status changed", "kb", kbID, "status", status)
			return
		}
		if err := indexOneForBulk(ctx, pool, kbID, docID, size, overlap); err != nil {
			slog.Warn("bulk index doc failed", "kb", kbID, "doc", docID, "err", err)
			markDocFailed(ctx, pool, docID, err.Error())
			failed = append(failed, fmt.Sprintf("#%d %s", docID, truncateErr(err.Error())))
		}
		if (i+1)%10 == 0 {
			time.Sleep(50 * time.Millisecond)
		}
	}

	tx, err := pool.Begin(ctx)
	if err != nil {
		slog.Error("bulk index finalize begin failed", "kb", kbID, "err", err)
		return
	}
	defer func() { _ = tx.Rollback(ctx) }()
	msg := ""
	if len(failed) > 0 {
		msg = fmt.Sprintf("%d 篇文档失败，首个原因：%s", len(failed), failed[0])
	}
	if err := recomputeKBStats(ctx, tx, kbID, msg); err != nil {
		slog.Error("bulk index finalize failed", "kb", kbID, "err", err)
		return
	}
	if err := tx.Commit(ctx); err != nil {
		slog.Error("bulk index commit failed", "kb", kbID, "err", err)
		return
	}
	slog.Info("bulk index done", "kb", kbID, "docs", len(docIDs), "failed", len(failed))
}

// indexOneForBulk 整库任务内索引单篇（不再单独置 kb building，事务只锁该文档）。
func indexOneForBulk(ctx context.Context, pool *pgxpool.Pool, kbID string, docID int64, size, overlap int) error {
	doc, err := scanDoc(pool.QueryRow(ctx, `SELECT `+docColumns+` FROM knowledge_documents WHERE doc_id=$1`, docID))
	if err != nil {
		return err
	}
	if doc.Content == nil || strings.TrimSpace(*doc.Content) == "" {
		return fmt.Errorf("正文为空")
	}
	tx, err := pool.Begin(ctx)
	if err != nil {
		return err
	}
	defer func() { _ = tx.Rollback(ctx) }()
	if _, err := chunkAndStore(ctx, tx, doc, size, overlap); err != nil {
		return err
	}
	return tx.Commit(ctx)
}

// IndexDocumentAsync 单篇异步索引（>200KB）：立刻返回，后台跑完写状态。
func IndexDocumentAsync(pool *pgxpool.Pool, tenantID string, docID int64) {
	go func() {
		ctx, cancel := context.WithTimeout(context.Background(), 5*time.Minute)
		defer cancel()
		// allowAsync=false：不再二次转异步，直接同步切分（内容已确认 >200KB）
		if _, err := IndexDocument(ctx, pool, tenantID, docID, false); err != nil {
			slog.Warn("async index doc failed", "doc", docID, "err", err)
			markDocFailed(ctx, pool, docID, err.Error())
		}
	}()
}

// ResetStaleIndexStates 启动恢复：残留 building 置 pending，不永久卡住（§4.5 / §8.1）。
func ResetStaleIndexStates(ctx context.Context, pool *pgxpool.Pool) error {
	if pool == nil {
		return nil
	}
	if _, err := pool.Exec(ctx, `UPDATE knowledge_bases SET index_status=$1 WHERE index_status=$2`,
		KBIndexPending, KBIndexBuilding); err != nil {
		return fmt.Errorf("reset kb index status: %w", err)
	}
	if _, err := pool.Exec(ctx, `UPDATE knowledge_documents SET index_status=$1
		WHERE index_status IN ('building','chunking','embedding')`, DocIndexPending); err != nil {
		return fmt.Errorf("reset doc index status: %w", err)
	}
	return nil
}

// kbStatus 供 admin 查询索引进度。
func KBIndexStatus(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string) (map[string]any, error) {
	if err := EnsureKBOwned(ctx, pool, tenantID, kbID); err != nil {
		return nil, err
	}
	var status string
	var docCount, chunkCount int64
	var errMsg *string
	var last *time.Time
	if err := pool.QueryRow(ctx, `SELECT index_status, doc_count, chunk_count, index_error, last_indexed_at
		FROM knowledge_bases WHERE kb_id=$1`, kbID).Scan(&status, &docCount, &chunkCount, &errMsg, &last); err != nil {
		return nil, err
	}
	return map[string]any{
		"kb_id":           kbID,
		"index_status":    status,
		"doc_count":       docCount,
		"chunk_count":     chunkCount,
		"index_error":     errMsg,
		"last_indexed_at": last,
	}, nil
}
