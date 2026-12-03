package intent

import (
	"context"
	"testing"
)

func TestSkillRouter_Route_Keyword(t *testing.T) {
	skills := []SkillDef{
		{SkillID: "product_inquiry", TriggerWords: []string{"产品", "参数", "型号"}, ConfidenceBoost: 0.5},
		{SkillID: "price_inquiry", TriggerWords: []string{"价格", "多少钱", "报价"}, ConfidenceBoost: 0.5},
		{SkillID: "complaint", TriggerWords: []string{"投诉", "差评", "不满意"}, ConfidenceBoost: 0.5},
	}
	router := NewSkillRouter(skills, nil)

	tests := []struct {
		name      string
		text      string
		wantSkill string
		wantMethod string
	}{
		{"price keyword match", "这款手机多少钱", "price_inquiry", "keyword"},
		{"product keyword match", "给我看看产品参数", "product_inquiry", "keyword"},
		{"complaint keyword match", "我要投诉你们", "complaint", "keyword"},
		{"no keyword match -> fallback first skill", "你好啊", "product_inquiry", "fallback"},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			result := router.Route(context.Background(), tc.text)
			if result.SkillID != tc.wantSkill {
				t.Errorf("SkillID: want %q got %q", tc.wantSkill, result.SkillID)
			}
			if result.Method != tc.wantMethod {
				t.Errorf("Method: want %q got %q", tc.wantMethod, result.Method)
			}
		})
	}
}

func TestSkillRouter_Route_NegativeWord(t *testing.T) {
	skills := []SkillDef{
		{SkillID: "product_inquiry", TriggerWords: []string{"产品", "参数"}, NegativeWords: []string{"价格", "报价"}, ConfidenceBoost: 0.5},
		{SkillID: "price_inquiry", TriggerWords: []string{"价格", "多少钱"}, ConfidenceBoost: 0.5},
	}
	router := NewSkillRouter(skills, nil)

	// "价格" 命中 product_inquiry trigger_words 吗？没有。
	// 但 negative_words 是 "价格"，也就是说 transcript 包含 "价格" 时 product_inquiry 被跳过
	result := router.Route(context.Background(), "这个产品价格多少")
	// product_inquiry: trigger="产品" 命中但 negative="价格" 也命中 → 跳过
	// price_inquiry: trigger="价格" 命中 → keyword
	if result.SkillID != "price_inquiry" || result.Method != "keyword" {
		t.Errorf("want price_inquiry/keyword (negative skip product), got %s/%s", result.SkillID, result.Method)
	}
}

func TestSkillRouter_Route_LLMFallback(t *testing.T) {
	skills := []SkillDef{
		{SkillID: "product_inquiry", TriggerWords: []string{"产品", "参数"}},
		{SkillID: "price_inquiry", TriggerWords: []string{"价格", "多少钱"}},
	}
	llm := func(ctx context.Context, text string, candidates []string) (string, float64) {
		if text == "这个东西怎么卖" {
			return "price_inquiry", 0.85
		}
		return "", 0.0
	}
	router := NewSkillRouter(skills, llm)

	// 关键词不命中 → LLM fallback → 命中
	result := router.Route(context.Background(), "这个东西怎么卖")
	if result.SkillID != "price_inquiry" {
		t.Errorf("want price_inquiry via llm fallback, got %q", result.SkillID)
	}
	if result.Method != "llm" {
		t.Errorf("want method=llm, got %q", result.Method)
	}
	if result.Confidence <= 0 {
		t.Errorf("confidence should be positive, got %v", result.Confidence)
	}

	// 关键词也不命中 + LLM 也返回空 → fallback 第一个 skill
	result2 := router.Route(context.Background(), "你好")
	if result2.SkillID != "product_inquiry" {
		t.Errorf("want fallback first skill, got %q", result2.SkillID)
	}
	if result2.Method != "fallback" {
		t.Errorf("want method=fallback, got %q", result2.Method)
	}
}

func TestSkillRouter_NoLLM(t *testing.T) {
	skills := []SkillDef{
		{SkillID: "product_inquiry", TriggerWords: []string{"产品"}},
	}
	router := NewSkillRouter(skills, nil)

	// nil llm + keyword 不命中 → fallback 第一个 skill（不会返回空）
	result := router.Route(context.Background(), "你好")
	if result.SkillID != "product_inquiry" {
		t.Errorf("want fallback first skill, got %q", result.SkillID)
	}
	if result.Method != "fallback" {
		t.Errorf("want fallback, got %q", result.Method)
	}
}

func TestSkillRouter_EmptySkills(t *testing.T) {
	router := NewSkillRouter(nil, nil)
	result := router.Route(context.Background(), "你好")
	if result.SkillID != "" {
		t.Errorf("want empty, got %q", result.SkillID)
	}
}

func TestSkillRouter_SkillsSummary(t *testing.T) {
	skills := []SkillDef{
		{SkillID: "s1", TriggerWords: []string{"a", "b"}},
		{SkillID: "s2", TriggerWords: []string{"c"}},
	}
	router := NewSkillRouter(skills, nil)

	ids, tws := router.SkillsSummary()
	if len(ids) != 2 {
		t.Errorf("want 2 skill ids, got %d", len(ids))
	}
	if len(tws["s1"]) != 2 {
		t.Errorf("s1 trigger words want 2, got %d", len(tws["s1"]))
	}
	if len(tws["s2"]) != 1 {
		t.Errorf("s2 trigger words want 1, got %d", len(tws["s2"]))
	}
}
