package admin

import (
	"strings"
	"testing"

	"event_client/ai_agent/internal/campaign"
)

func TestBuildOutboundCallURL(t *testing.T) {
	t.Setenv("AI_OUTBOUND_APP", "")

	// 无主叫 → 只有 user/phone + 默认 &park
	url, err := buildOutboundCallURL(&campaign.CampaignConfig{}, "13800138000", "", "")
	if err != nil {
		t.Fatalf("unexpected err: %v", err)
	}
	if url != "user/13800138000 &park" {
		t.Fatalf("url = %q", url)
	}

	// 有主叫 → 带 brace var，且号码被规范化
	cfg := &campaign.CampaignConfig{CallerID: "+86 400-123-4567"}
	url, err = buildOutboundCallURL(cfg, "+86 138-0013-8000", "", "")
	if err != nil {
		t.Fatalf("unexpected err: %v", err)
	}
	if url != "{origination_caller_id_number=4001234567}user/13800138000 &park" {
		t.Fatalf("url = %q", url)
	}

	// 环境变量覆盖尾随 app（AI 接入形态）
	t.Setenv("AI_OUTBOUND_APP", "bridge(local:ai:default)")
	url, _ = buildOutboundCallURL(&campaign.CampaignConfig{}, "13800138000", "", "")
	if !strings.HasSuffix(url, " &bridge(local:ai:default)") {
		t.Fatalf("url = %q", url)
	}

	// app 内含空白 → 拒绝（nsbc-web valid_originate_url 只允许一个空格）
	t.Setenv("AI_OUTBOUND_APP", "&bridge(local:ai:de fault)")
	if _, err := buildOutboundCallURL(&campaign.CampaignConfig{}, "13800138000", "", ""); err == nil {
		t.Fatal("expected error for whitespace in app")
	}

	// 非法号码
	t.Setenv("AI_OUTBOUND_APP", "")
	if _, err := buildOutboundCallURL(&campaign.CampaignConfig{}, "abc", "", ""); err == nil {
		t.Fatal("expected error for invalid phone")
	}

	// 线路组映射出的 route_group 优先于环境变量
	t.Setenv("AI_OUTBOUND_APP", "")
	t.Setenv("AI_OUTBOUND_ROUTE_GROUP", "rg_env")
	url, _ = buildOutboundCallURL(&campaign.CampaignConfig{}, "13800138000", "rg_line", "")
	if url != "rg_line/user/13800138000 &park" {
		t.Fatalf("url = %q", url)
	}
	url, _ = buildOutboundCallURL(&campaign.CampaignConfig{}, "13800138000", "", "")
	if url != "rg_env/user/13800138000 &park" {
		t.Fatalf("env fallback url = %q", url)
	}

	// 号码池轮换给出的主叫优先于任务级 CallerID
	url, _ = buildOutboundCallURL(&campaign.CampaignConfig{CallerID: "4000000001"}, "13800138000", "", "4000000002")
	if url != "{origination_caller_id_number=4000000002}rg_env/user/13800138000 &park" {
		t.Fatalf("pool caller url = %q", url)
	}
}

func TestNormalizeTimeWindows(t *testing.T) {
	wins, err := normalizeTimeWindows([]campaign.TimeWindow{
		{Start: "09:00", End: "12:00"},
		{Start: " ", End: ""},
		{Start: "13:30", End: "18:00"},
	})
	if err != nil || len(wins) != 2 {
		t.Fatalf("wins=%v err=%v", wins, err)
	}
	if _, err := normalizeTimeWindows([]campaign.TimeWindow{{Start: "09:00", End: ""}}); err == nil {
		t.Fatal("expected error for unpaired window")
	}
	if _, err := normalizeTimeWindows([]campaign.TimeWindow{{Start: "09:00", End: "09:00"}}); err == nil {
		t.Fatal("expected error for identical start/end")
	}
}

func TestParseRetryIntervals(t *testing.T) {
	if got := parseRetryIntervals("5, 30 ,120"); len(got) != 3 || got[1] != 30 {
		t.Fatalf("got %v", got)
	}
	// 全空/全非法 → 兜底默认
	if got := parseRetryIntervals("a,b"); len(got) != 3 {
		t.Fatalf("fallback got %v", got)
	}
}

func TestValidHHMM(t *testing.T) {
	ok := []string{"00:00", "09:30", "23:59"}
	bad := []string{"", "24:00", "9:60", "930", "09-30"}
	for _, s := range ok {
		if !validHHMM(s) {
			t.Fatalf("%q should be valid", s)
		}
	}
	for _, s := range bad {
		if validHHMM(s) {
			t.Fatalf("%q should be invalid", s)
		}
	}
}

func TestParseTimeAny(t *testing.T) {
	for _, s := range []string{"2026-12-24T10:30", "2026-12-24T10:30:00", "2026-12-24 10:30"} {
		if _, err := parseTimeAny(s); err != nil {
			t.Fatalf("parseTimeAny(%q) err: %v", s, err)
		}
	}
	if _, err := parseTimeAny("明天上午"); err == nil {
		t.Fatal("expected error")
	}
}
