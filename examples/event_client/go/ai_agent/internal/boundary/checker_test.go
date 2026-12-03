package boundary

import (
	"context"
	"regexp"
	"testing"
	"time"
)

// =============================================================================
// checkBlockedPhrases — MatchTarget 三个路径 + 默认
// =============================================================================

func TestCheckBlockedPhrases(t *testing.T) {
	bc := NewBoundaryChecker(nil, nil)

	tests := []struct {
		name       string
		rules      []BlockedPhrase
		sctx       *SessionContext
		replyText  string
		wantHit    bool
		wantRuleID string
	}{
		{
			name: "reply match",
			rules: []BlockedPhrase{
				{ID: "r1", Pattern: "价格", MatchTarget: "reply", Action: "reject", Reply: "抱歉价格问题请转销售", Compiled: regexp.MustCompile("价格")},
			},
			sctx:      &SessionContext{LastTranscript: "你好"},
			replyText: "这款手机价格是多少呢？",
			wantHit:   true, wantRuleID: "r1",
		},
		{
			name: "transcript match",
			rules: []BlockedPhrase{
				{ID: "t1", Pattern: "信用卡", MatchTarget: "transcript", Action: "transfer", Compiled: regexp.MustCompile("信用卡")},
			},
			sctx:      &SessionContext{LastTranscript: "我想办张信用卡"},
			replyText: "好的马上为您办理",
			wantHit:   true, wantRuleID: "t1",
		},
		{
			name: "both match (reply)",
			rules: []BlockedPhrase{
				{ID: "b1", Pattern: "傻逼|fuck", MatchTarget: "both", Action: "fallback", Compiled: regexp.MustCompile("傻逼|fuck")},
			},
			sctx:      &SessionContext{LastTranscript: "你好"},
			replyText: "你说的是傻逼吧",
			wantHit:   true, wantRuleID: "b1",
		},
		{
			name: "both match (transcript)",
			rules: []BlockedPhrase{
				{ID: "b2", Pattern: "傻逼|fuck", MatchTarget: "both", Action: "fallback", Compiled: regexp.MustCompile("傻逼|fuck")},
			},
			sctx:      &SessionContext{LastTranscript: "你他妈傻逼吧"},
			replyText: "好的我会为您处理",
			wantHit:   true, wantRuleID: "b2",
		},
		{
			name: "default empty MatchTarget -> reply",
			rules: []BlockedPhrase{
				{ID: "d1", Pattern: "身份证", MatchTarget: "", Action: "reject", Compiled: regexp.MustCompile("身份证")},
			},
			sctx:      &SessionContext{LastTranscript: "你好"},
			replyText: "请提供身份证号",
			wantHit:   true, wantRuleID: "d1",
		},
		{
			name: "nil Compiled skipped",
			rules: []BlockedPhrase{
				{ID: "n1", Pattern: "密码", MatchTarget: "reply", Action: "reject", Compiled: nil},
			},
			sctx:      &SessionContext{LastTranscript: "你好"},
			replyText: "请告诉我密码是什么",
			wantHit:   false,
		},
		{
			name: "no match",
			rules: []BlockedPhrase{
				{ID: "x1", Pattern: "价格", MatchTarget: "reply", Compiled: regexp.MustCompile("价格")},
			},
			sctx:      &SessionContext{LastTranscript: "我想买手机"},
			replyText: "可以的这款手机有三种颜色",
			wantHit:   false,
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			got := bc.checkBlockedPhrases(tc.sctx, tc.replyText, tc.rules)
			if tc.wantHit && got == nil {
				t.Fatalf("expected hit rule %s, got nil", tc.wantRuleID)
			}
			if !tc.wantHit && got != nil {
				t.Fatalf("expected nil, got %s", got.ID)
			}
			if tc.wantHit && got.ID != tc.wantRuleID {
				t.Errorf("want %s, got %s", tc.wantRuleID, got.ID)
			}
		})
	}
}

// =============================================================================
// checkPromisePatterns
// =============================================================================

func TestCheckPromisePatterns(t *testing.T) {
	bc := NewBoundaryChecker(nil, nil)
	patterns := []PromisePattern{
		{ID: "prom1", Pattern: "(今天|明天).*(退款|到账)", Severity: "high", Action: "confirm",
			Compiled: regexp.MustCompile("(今天|明天).*(退款|到账)")},
		{ID: "prom2", Pattern: "(保证|一定)", Severity: "high", Action: "transfer",
			Compiled: regexp.MustCompile("(保证|一定)")},
		{ID: "prom3", Pattern: "pass", Compiled: nil}, // nil skip
	}

	hit := bc.checkPromisePatterns("今天退款到账", patterns)
	if hit == nil || hit.ID != "prom1" {
		t.Fatalf("want prom1, got %+v", hit)
	}

	hit2 := bc.checkPromisePatterns("我保证没问题", patterns)
	if hit2 == nil || hit2.ID != "prom2" {
		t.Fatalf("want prom2, got %+v", hit2)
	}

	hit3 := bc.checkPromisePatterns("好的没问题", patterns)
	if hit3 != nil {
		t.Errorf("want nil, got %s", hit3.ID)
	}
}

// =============================================================================
// executeAction — 四种 action + SafeText 兜底
// =============================================================================

func TestExecuteAction(t *testing.T) {
	bc := NewBoundaryChecker(nil, nil)

	tests := []struct {
		name        string
		action      string
		dest        string
		safeText    string
		wantPassed  bool
		wantAction  string
		wantDest    string
		wantSafe    string
	}{
		{"reject with reply", "reject", "", "抱歉无法回答", false, "reject", "", "抱歉无法回答"},
		{"reject empty safeText", "reject", "", "", false, "reject", "", "抱歉这个问题我无法帮您解答。"},
		{"transfer with dest", "transfer", "sales-hotline", "", false, "transfer", "sales-hotline", ""},
		{"fallback with safe", "fallback", "", "请换种方式", false, "fallback", "", "请换种方式"},
		{"confirm (no safeText fallback)", "confirm", "", "", false, "confirm", "", ""},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			var result BoundaryResult
			bc.executeAction(&result, tc.action, tc.dest, tc.safeText)
			if result.Passed != tc.wantPassed {
				t.Errorf("Passed: got %v want %v", result.Passed, tc.wantPassed)
			}
			if result.Action != tc.wantAction {
				t.Errorf("Action: got %s want %s", result.Action, tc.wantAction)
			}
			if result.Dest != tc.wantDest {
				t.Errorf("Dest: got %s want %s", result.Dest, tc.wantDest)
			}
			if result.SafeText != tc.wantSafe {
				t.Errorf("SafeText: got %q want %q", result.SafeText, tc.wantSafe)
			}
		})
	}
}

// =============================================================================
// addEvent — time + details 填充
// =============================================================================

func TestAddEvent(t *testing.T) {
	bc := NewBoundaryChecker(nil, nil)
	var result BoundaryResult

	bc.addEvent(&result, BoundaryEvent{
		SessionID:    "s1",
		TenantID:     "t1",
		CallID:       "c1",
		BoundaryType: "blocked_phrase",
		Action:       "reject",
	})

	if len(result.Events) != 1 {
		t.Fatalf("want 1 event, got %d", len(result.Events))
	}
	if result.Events[0].CreatedAt.IsZero() {
		t.Error("CreatedAt should be set")
	}
	if result.Events[0].CreatedAt.After(time.Now().Add(time.Second)) {
		t.Error("CreatedAt in future")
	}
}

// =============================================================================
// Check 完整六层 — 每层短路返回
// =============================================================================

func TestCheck_Layer1_BlockedPhrase(t *testing.T) {
	bc := NewBoundaryChecker(nil, nil)
	cfg := SafetyConfig{
		BoundaryMode: "strict",
		BlockedPhrases: []BlockedPhrase{
			{ID: "b1", Pattern: "价格", MatchTarget: "reply", Action: "reject", Reply: "不能说价格",
				Compiled: regexp.MustCompile("价格")},
		},
	}
	sctx := &SessionContext{LastTranscript: "你好"}
	reply := &LLMReply{Text: "这款手机价格很实惠"}

	result := bc.Check(context.Background(), sctx, reply, cfg)
	if result.Passed {
		t.Error("want not passed")
	}
	if result.Action != "reject" {
		t.Errorf("want reject, got %s", result.Action)
	}
	if result.SafeText != "不能说价格" {
		t.Errorf("safeText got %q", result.SafeText)
	}
	if len(result.Events) != 1 || result.Events[0].BoundaryType != "blocked_phrase" {
		t.Errorf("want blocked_phrase event, got %+v", result.Events)
	}
}

func TestCheck_Layer2_Confidence(t *testing.T) {
	bc := NewBoundaryChecker(nil, nil)
	cfg := SafetyConfig{
		BoundaryMode:         "strict",
		ConfidenceThreshold:  0.6,
		LowConfidenceAction:  "fallback",
	}
	sctx := &SessionContext{}
	reply := &LLMReply{Text: "答非所问", Confidence: 0.3}

	result := bc.Check(context.Background(), sctx, reply, cfg)
	if result.Passed {
		t.Error("want not passed (confidence 0.3 < 0.6)")
	}
	if result.Events[0].BoundaryType != "low_confidence" {
		t.Errorf("want low_confidence event")
	}
}

func TestCheck_LayerDisabled(t *testing.T) {
	bc := NewBoundaryChecker(nil, nil)
	cfg := SafetyConfig{
		BoundaryMode: "disabled",
		BlockedPhrases: []BlockedPhrase{
			{ID: "b1", Pattern: "价格", MatchTarget: "reply", Action: "reject", Reply: "不能说价格",
				Compiled: regexp.MustCompile("价格")},
		},
	}
	sctx := &SessionContext{}
	reply := &LLMReply{Text: "这款手机价格很实惠"}

	result := bc.Check(context.Background(), sctx, reply, cfg)
	if !result.Passed {
		t.Error("want passed when boundary_mode=disabled")
	}
}

func TestCheck_Layer3_Promise(t *testing.T) {
	bc := NewBoundaryChecker(nil, nil)
	cfg := SafetyConfig{
		BoundaryMode:      "strict",
		PromiseDetection:  true,
		PromisePatterns: []PromisePattern{
			{ID: "p1", Pattern: "明天.*退款", Severity: "high", Action: "confirm",
				Compiled: regexp.MustCompile("明天.*退款")},
		},
	}
	sctx := &SessionContext{}
	reply := &LLMReply{Text: "明天可以退款"}

	result := bc.Check(context.Background(), sctx, reply, cfg)
	if result.Passed {
		t.Error("want not passed (promise)")
	}
	if result.Events[0].BoundaryType != "promise_detected" {
		t.Errorf("want promise_detected, got %s", result.Events[0].BoundaryType)
	}
}

func TestCheck_Passed_AllLayers(t *testing.T) {
	bc := NewBoundaryChecker(nil, nil)
	cfg := SafetyConfig{
		BoundaryMode:         "strict",
		ConfidenceThreshold:  0.3,
		ProhibitedTopics: []ProhibitedTopic{
			{Category: "politics", Keywords: []string{"选举", "党派"}},
		},
	}
	sctx := &SessionContext{
		CurrentSkill: "product_inquiry",
		SkillIDs:     []string{"product_inquiry", "bill_inquiry"},
	}
	reply := &LLMReply{Text: "这款手机有三种颜色", Confidence: 0.9}

	result := bc.Check(context.Background(), sctx, reply, cfg)
	if !result.Passed {
		t.Errorf("want passed, got action=%s events=%d", result.Action, len(result.Events))
	}
}
