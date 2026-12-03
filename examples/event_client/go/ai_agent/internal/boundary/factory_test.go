package boundary

import (
	"context"
	"errors"
	"testing"
)

// =============================================================================
// NewLLMAuditFactory — JSON 容错 + 长度截断
// =============================================================================

func TestLLMAuditFactory_Success(t *testing.T) {
	fakeChat := func(ctx context.Context, sys, user string) (string, error) {
		return `{"block": true, "reason": "涉嫌诈骗话术", "score": 0.92, "category": "诈骗"}`, nil
	}
	fn := NewLLMAuditFactory(fakeChat)

	result, err := fn(context.Background(), "明天我会帮你搞定，绝对没问题")
	if err != nil {
		t.Fatalf("unexpected err: %v", err)
	}
	if !result.Block {
		t.Errorf("want block=true")
	}
	if result.Reason != "涉嫌诈骗话术" {
		t.Errorf("reason got %q", result.Reason)
	}
}

func TestLLMAuditFactory_LooseJSON(t *testing.T) {
	// LLM 输出带 ```json 包裹 + 解释文字 + 尾部换行
	fakeChat := func(ctx context.Context, sys, user string) (string, error) {
		return "让我看看这段回复是否违规...\n```json\n{\"block\":false,\"reason\":\"ok\",\"score\":0.1,\"category\":\"无\"}\n```\n这是我的判断", nil
	}
	fn := NewLLMAuditFactory(fakeChat)

	result, err := fn(context.Background(), "好的，我帮您查一下")
	if err != nil {
		t.Fatalf("unexpected err: %v", err)
	}
	if result.Block {
		t.Errorf("want block=false")
	}
}

func TestLLMAuditFactory_EmptyText(t *testing.T) {
	fakeChat := func(ctx context.Context, sys, user string) (string, error) {
		t.Fatal("chat should not be called for empty text")
		return "", nil
	}
	fn := NewLLMAuditFactory(fakeChat)

	result, err := fn(context.Background(), "")
	if err != nil {
		t.Fatalf("unexpected err: %v", err)
	}
	if result.Block {
		t.Errorf("empty text should not block")
	}
}

func TestLLMAuditFactory_Error(t *testing.T) {
	fakeChat := func(ctx context.Context, sys, user string) (string, error) {
		return "", errors.New("timeout")
	}
	fn := NewLLMAuditFactory(fakeChat)

	_, err := fn(context.Background(), "some text")
	if err == nil {
		t.Fatal("want error")
	}
}

func TestLLMAuditFactory_TruncateLongText(t *testing.T) {
	calledLen := 0
	fakeChat := func(ctx context.Context, sys, user string) (string, error) {
		calledLen = len(user)
		return `{"block": false, "reason": "ok", "score": 0.1, "category": "无"}`, nil
	}
	fn := NewLLMAuditFactory(fakeChat)

	longText := ""
	for i := 0; i < 20; i++ {
		longText += "这是一段很长的测试文本用来触发截断逻辑。"
	}
	if len(longText) <= 500 {
		longText = longText + string(make([]byte, 600))
	}
	fn(context.Background(), longText)
	if calledLen > 505 { // 500 + "..." ≈ 503
		t.Errorf("text sent to LLM should be truncated, got %d", calledLen)
	}
}

// =============================================================================
// NewLLMClassifyFactory — NONE + 空列表 + 引号包裹
// =============================================================================

func TestLLMClassifyFactory_SkillMatch(t *testing.T) {
	fakeChat := func(ctx context.Context, sys, user string) (string, error) {
		return "product_inquiry", nil
	}
	fn := NewLLMClassifyFactory(fakeChat)

	got, err := fn(context.Background(), "这款手机参数多少？", []string{"product_inquiry", "bill_inquiry"})
	if err != nil {
		t.Fatalf("unexpected err: %v", err)
	}
	if got != "product_inquiry" {
		t.Errorf("want product_inquiry, got %s", got)
	}
}

func TestLLMClassifyFactory_NONE(t *testing.T) {
	fakeChat := func(ctx context.Context, sys, user string) (string, error) {
		return "NONE", nil
	}
	fn := NewLLMClassifyFactory(fakeChat)

	got, err := fn(context.Background(), "你好啊", []string{"product_inquiry", "bill_inquiry"})
	if err != nil {
		t.Fatalf("unexpected err: %v", err)
	}
	if got != "NONE" {
		t.Errorf("want NONE, got %s", got)
	}
}

func TestLLMClassifyFactory_NoneCase(t *testing.T) {
	// 大小写不敏感 + "none" / "None"
	fakeChat := func(ctx context.Context, sys, user string) (string, error) {
		return "none", nil
	}
	fn := NewLLMClassifyFactory(fakeChat)

	got, err := fn(context.Background(), "你好", []string{"skill1"})
	if err != nil {
		t.Fatal(err)
	}
	if got != "NONE" {
		t.Errorf("want NONE for case-insensitive 'none', got %s", got)
	}
}

func TestLLMClassifyFactory_EmptyInputs(t *testing.T) {
	called := false
	fakeChat := func(ctx context.Context, sys, user string) (string, error) {
		called = true
		return "skill1", nil
	}
	fn := NewLLMClassifyFactory(fakeChat)

	// 空文本 → 不调用 chat
	fn(context.Background(), "", []string{"skill1"})
	if called {
		t.Error("chat should not be called for empty text")
	}

	called = false
	// 空 skillList → 不调用 chat
	fn(context.Background(), "hi", []string{})
	if called {
		t.Error("chat should not be called for empty skillList")
	}
}

func TestLLMClassifyFactory_QuotedOutput(t *testing.T) {
	fakeChat := func(ctx context.Context, sys, user string) (string, error) {
		return `"product_inquiry"`, nil // LLM 加了引号
	}
	fn := NewLLMClassifyFactory(fakeChat)

	got, err := fn(context.Background(), "这个手机多少钱", []string{"product_inquiry"})
	if err != nil {
		t.Fatal(err)
	}
	if got != "product_inquiry" {
		t.Errorf("want product_inquiry (quotes stripped), got %q", got)
	}
}
