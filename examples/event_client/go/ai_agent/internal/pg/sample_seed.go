// sample_seed.go — 样例数据预置（P1 §H）。
//
// 提供一套「上海宁卫客服」开箱即用的技能 + 知识库 + 文档 + FAQ，
// 让空租户能立刻看到 RAG 检索效果。幂等：按 name 查重，已存在则跳过。
package pg

import (
	"context"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5/pgxpool"
)

// timeNow 包一层便于测试
func timeNow() time.Time { return time.Now() }

// SampleReport — 导入结果汇总
type SampleReport struct {
	Skipped int            `json:"skipped"`
	Created int            `json:"created"`
	Message string         `json:"message"`
	Items   map[string]int `json:"items,omitempty"`
}

// ApplySampleData 一键导入样例。scenarioID 非空时知识库归属到该场景。
func ApplySampleData(ctx context.Context, pool *pgxpool.Pool, tenantID, scenarioID string, operator int64) (*SampleReport, error) {
	rep := &SampleReport{Items: map[string]int{}}

	// ===== 1) 技能（按 name 查重） =====
	skills := []struct {
		in   SkillInput
		skip string // 查重 name
	}{
		{
			skip: "售前咨询",
			in: SkillInput{
				Name:         "presale_inquiry",
				DisplayName:   strPtr("售前咨询"),
				Description:   strPtr("产品参数、价格、库存、交货期相关问题"),
				Category:      strPtr("customer_service"),
				SystemPrompt:  "你是售前客服。客户问产品参数/价格/库存时，先确认型号，再给准确数字；不确定的不要编，记录下来转人工。",
				TriggerWords:  []string{"多少钱", "价格", "库存", "参数", "型号"},
				ConfidenceThreshold: 0.6,
				Priority:      80,
				MaxDurationSec: 120,
				Enabled:       true,
			},
		},
		{
			skip: "售后支持",
			in: SkillInput{
				Name:         "after_sale",
				DisplayName:   strPtr("售后支持"),
				Description:   strPtr("退换货、保修、投诉处理"),
				Category:      strPtr("customer_service"),
				SystemPrompt:  "你是售后客服。先安抚客户情绪，再按政策给出处理方案（7 天无理由 / 1 年保修）；涉及退款金额必须核对订单。",
				TriggerWords:  []string{"退货", "换货", "保修", "坏了", "投诉"},
				ConfidenceThreshold: 0.6,
				Priority:      90,
				MaxDurationSec: 180,
				Enabled:       true,
			},
		},
	}
	for _, sk := range skills {
		ok, err := upsertSkillOnce(ctx, pool, tenantID, sk.skip, sk.in, operator)
		if err != nil {
			return nil, err
		}
		if ok {
			rep.Created++
			rep.Items["skills"]++
		} else {
			rep.Skipped++
		}
	}

	// ===== 2) 知识库（按 name 查重，归属到场景） =====
	const kbName = "宁卫客服产品手册"
	kbID, kbCreated, err := upsertKBOnce(ctx, pool, tenantID, kbName, scenarioID)
	if err != nil {
		return nil, err
	}
	if kbCreated {
		rep.Created++
		rep.Items["knowledge_bases"]++
	} else {
		rep.Skipped++
	}

	// ===== 3) 文档（按 title 查重） =====
	docs := []DocInput{
		{
			Title:      "退换货政策说明",
			SourceType: "manual",
			Content: "根据宁卫售后政策：\n1. 自签收之日起 7 天内，产品不影响二次销售可无理由退货。\n2. 15 天内出现质量问题可免费换货。\n3. 主机保修 1 年，配件保修 6 个月。\n4. 退货需保留原包装与发票，退款在收到退货后 3 个工作日内原路退回。\n5. 定制类产品不支持无理由退货。",
		},
		{
			Title:      "产品型号与价格表",
			SourceType: "manual",
			Content: "宁卫主力产品：\nNW-100 标准版：￥1999，月销 500 台，库存充足。\nNW-200 升级版：￥2999，含智能模块，库存约 200 台。\nNW-Pro 专业版：￥4999，面向企业客户，需预订，交货期 7 个工作日。\n批量采购（>10 台）享 9 折，具体折扣联系销售经理。",
		},
	}
	for _, d := range docs {
		ok, err := upsertDocOnce(ctx, pool, tenantID, kbID, d, operator)
		if err != nil {
			return nil, err
		}
		if ok {
			rep.Created++
			rep.Items["documents"]++
		} else {
			rep.Skipped++
		}
	}

	// ===== 4) FAQ 问答对（按 question 查重） =====
	faqs := []QuestionInput{
		{Question: "退货要扣手续费吗？", Answer: "7 天无理由退货不扣手续费，但需保留原包装；定制类产品除外。", Keywords: []string{"退货", "手续费", "无理由"}},
		{Question: "NW-200 有现货吗？", Answer: "NW-200 当前库存约 200 台，现货可发；批量采购请提前 3 天联系。", Keywords: []string{"NW-200", "库存", "现货"}},
		{Question: "保修期多久？", Answer: "主机保修 1 年，配件保修 6 个月，自购买之日起算。", Keywords: []string{"保修", "保修期"}},
		{Question: "退款多久到账？", Answer: "收到退货验收后，3 个工作日内原路退回您的支付账户。", Keywords: []string{"退款", "到账"}},
	}
	for _, q := range faqs {
		ok, err := upsertQuestionOnce(ctx, pool, tenantID, kbID, q, operator)
		if err != nil {
			return nil, err
		}
		if ok {
			rep.Created++
			rep.Items["questions"]++
		} else {
			rep.Skipped++
		}
	}

	rep.Message = fmt.Sprintf("导入完成：新建 %d 项，跳过 %d 项（已存在）", rep.Created, rep.Skipped)
	return rep, nil
}

// ===== helpers =====

func strPtr(s string) *string { return &s }

// upsertSkillOnce 按 display_name 查重；不存在则创建，返回 true=新建
func upsertSkillOnce(ctx context.Context, pool *pgxpool.Pool, tenantID, displayName string, in SkillInput, operator int64) (bool, error) {
	var exists int
	_ = pool.QueryRow(ctx,
		`SELECT count(*) FROM skills WHERE tenant_id=$1 AND display_name=$2`,
		tenantID, displayName,
	).Scan(&exists)
	if exists > 0 {
		return false, nil
	}
	_, err := CreateSkill(ctx, pool, tenantID, in, "sample", operator)
	if err != nil {
		return false, err
	}
	return true, nil
}

// upsertKBOnce 按 name 查重；不存在则插入 knowledge_bases 表。
//
// 返回 (kbID, 是否新建)：已存在时必须返回**已有 kb_id**，否则后续建文档/FAQ
// 会拿到空 kb_id 而报「kb_id 不能为空」。
func upsertKBOnce(ctx context.Context, pool *pgxpool.Pool, tenantID, name, scenarioID string) (string, bool, error) {
	var kbID string
	err := pool.QueryRow(ctx,
		`SELECT kb_id FROM knowledge_bases WHERE tenant_id=$1 AND name=$2`,
		tenantID, name,
	).Scan(&kbID)
	if err == nil && kbID != "" {
		return kbID, false, nil // 已存在：复用已有 id，不算新建
	}
	kbID = fmt.Sprintf("kb-sample-%d", timeNow().UnixNano())
	_, err = pool.Exec(ctx,
		`INSERT INTO knowledge_bases (kb_id, tenant_id, scenario_id, name, description, category, embedding_model, chunk_size, chunk_overlap, chunk_count, doc_count, index_status, enabled)
		 VALUES ($1,$2,$3,$4,$5,$6,$7,$8,$9,0,0,$10,true)`,
		kbID, tenantID, nullableStr(scenarioID), name,
		"宁卫客服产品手册与售后政策样例", "faq",
		"text-embedding-3-small", 512, 64, KBIndexPending,
	)
	if err != nil {
		return "", false, err
	}
	return kbID, true, nil
}

// upsertDocOnce 按 (kb_id, title) 查重
func upsertDocOnce(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string, in DocInput, operator int64) (bool, error) {
	var exists int
	_ = pool.QueryRow(ctx,
		`SELECT count(*) FROM knowledge_documents WHERE kb_id=$1 AND title=$2`,
		kbID, in.Title,
	).Scan(&exists)
	if exists > 0 {
		return false, nil
	}
	_, err := CreateDocument(ctx, pool, tenantID, kbID, in, operator)
	if err != nil {
		return false, err
	}
	return true, nil
}

// upsertQuestionOnce 按 (kb_id, question) 查重
func upsertQuestionOnce(ctx context.Context, pool *pgxpool.Pool, tenantID, kbID string, in QuestionInput, operator int64) (bool, error) {
	var exists int
	_ = pool.QueryRow(ctx,
		`SELECT count(*) FROM knowledge_questions WHERE kb_id=$1 AND question=$2`,
		kbID, in.Question,
	).Scan(&exists)
	if exists > 0 {
		return false, nil
	}
	_, err := CreateQuestion(ctx, pool, tenantID, kbID, in, "sample", operator)
	if err != nil {
		return false, err
	}
	return true, nil
}
