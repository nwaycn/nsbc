package campaign

import (
	"context"
	"testing"
	"time"
)

func TestValidatePhone(t *testing.T) {
	tests := []struct {
		name    string
		phone   string
		wantErr bool
	}{
		{"valid mobile", "13800138000", false},
		{"valid with +", "+8613800138000", false},
		{"valid 400", "4001234567", false},
		{"valid short 7 digits", "1234567", false},
		{"too short 6", "123456", true},
		{"empty", "", true},
		{"too long 33", string(make([]byte, 33)), true},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			err := ValidatePhone(tc.phone)
			if (err != nil) != tc.wantErr {
				t.Errorf("ValidatePhone(%q) err=%v, wantErr=%v", tc.phone, err, tc.wantErr)
			}
		})
	}
}

func TestCampaignScheduler_StopCampaign(t *testing.T) {
	s := NewCampaignScheduler("t1", nil, nil, nil, nil)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	cfg := &CampaignConfig{
		CampaignID:     "c1",
		ConcurrentLimit: 2,
		LineGroup:       "lg1",
	}
	if err := s.Start(ctx, cfg); err != nil {
		t.Fatal(err)
	}

	time.Sleep(50 * time.Millisecond)

	// Start + Stop 不应 panic
	s.StopCampaign("c1")

	time.Sleep(50 * time.Millisecond)

	// Stop 后再 Stop 同一个 id 不 panic
	s.StopCampaign("c1")

	// Stop 不存在的 id 不 panic
	s.StopCampaign("no-such")
}

func TestCampaignScheduler_StartIDOverwrite(t *testing.T) {
	s := NewCampaignScheduler("t1", nil, nil, nil, nil)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()

	cfg := &CampaignConfig{CampaignID: "c1", ConcurrentLimit: 1}
	_ = s.Start(ctx, cfg)
	time.Sleep(50 * time.Millisecond)

	// 用同一个 ID 再次 Start → 应该覆盖（先 Stop 再 Start）
	cfg2 := &CampaignConfig{CampaignID: "c1", ConcurrentLimit: 5}
	_ = s.Start(ctx, cfg2)
	time.Sleep(50 * time.Millisecond)

	active := s.ActiveCampaigns()
	count := 0
	for _, c := range active {
		if c["campaign_id"] == "c1" {
			count++
		}
	}
	if count > 1 {
		t.Errorf("c1 started twice but still has %d instances", count)
	}
}

func TestInTimeWindow(t *testing.T) {
	at := func(h, m int) time.Time { return time.Date(2026, 12, 24, h, m, 0, 0, time.Local) }

	// 未配置 → 全天可拨
	if !InTimeWindow("", "", at(3, 0)) || !InTimeWindow("09:00", "", at(3, 0)) {
		t.Fatal("empty window should allow any time")
	}
	// 普通窗口
	if !InTimeWindow("09:00", "18:00", at(9, 0)) {
		t.Fatal("09:00 should be inside")
	}
	if InTimeWindow("09:00", "18:00", at(18, 0)) {
		t.Fatal("18:00 is exclusive")
	}
	if InTimeWindow("09:00", "18:00", at(8, 59)) {
		t.Fatal("08:59 should be outside")
	}
	// 跨夜窗口
	if !InTimeWindow("22:00", "06:00", at(23, 30)) || !InTimeWindow("22:00", "06:00", at(5, 0)) {
		t.Fatal("cross-midnight window should allow 23:30 and 05:00")
	}
	if InTimeWindow("22:00", "06:00", at(12, 0)) {
		t.Fatal("12:00 should be outside cross-midnight window")
	}
	// 非法格式 → 视为不限
	if !InTimeWindow("9点", "18:00", at(3, 0)) {
		t.Fatal("invalid format should fall back to allow-all")
	}
}

func TestRetryInterval(t *testing.T) {
	iv := []int{5, 30, 120}
	if retryInterval(iv, 1) != 5 || retryInterval(iv, 2) != 30 || retryInterval(iv, 3) != 120 {
		t.Fatal("index mapping wrong")
	}
	if retryInterval(iv, 9) != 120 {
		t.Fatal("overflow should reuse last interval")
	}
	if retryInterval(nil, 1) != 5 {
		t.Fatal("empty intervals should default to 5")
	}
}

func TestCampaignScheduler_StopNonexistent(t *testing.T) {
	s := NewCampaignScheduler("t1", nil, nil, nil, nil)
	// stop 一个不存在的 campaign 不应 panic
	s.StopCampaign("no-such-id")
}
