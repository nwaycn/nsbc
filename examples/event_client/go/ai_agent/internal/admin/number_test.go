package admin

import "testing"

func TestNormalizePhone(t *testing.T) {
	cases := map[string]string{
		" 138-0013-8000 ": "13800138000",
		"+8613800138000":  "13800138000",
		"008613800138000": "13800138000",
		"010-88886666":    "01088886666",
	}
	for in, want := range cases {
		if got := normalizePhone(in); got != want {
			t.Fatalf("normalizePhone(%q) = %q, want %q", in, got, want)
		}
	}
}

func TestIsPhoneLike(t *testing.T) {
	ok := []string{"13800138000", "01088886666", "95588"}
	bad := []string{"", "abc", "1380013800a", "123", "123456789012345678901"}
	for _, s := range ok {
		if !isPhoneLike(s) {
			t.Fatalf("%q should be valid", s)
		}
	}
	for _, s := range bad {
		if isPhoneLike(s) {
			t.Fatalf("%q should be invalid", s)
		}
	}
}

func TestParseNumbersCSV(t *testing.T) {
	// 带表头 + 姓名
	rows, bad := parseNumbersCSV("phone,name\n13800138000,张三\n13900139000,李四\n")
	if len(rows) != 2 || len(bad) != 0 {
		t.Fatalf("header case: rows=%d bad=%d", len(rows), len(bad))
	}
	if rows[0].Phone != "13800138000" || rows[0].Name != "张三" {
		t.Fatalf("first row = %+v", rows[0])
	}

	// 纯号码逐行
	rows, bad = parseNumbersCSV("13800138000\n13900139000\n")
	if len(rows) != 2 || len(bad) != 0 {
		t.Fatalf("plain case: rows=%d bad=%d", len(rows), len(bad))
	}

	// 首行非号码 → 视为表头（不计错误）
	rows, bad = parseNumbersCSV("任意说明\n13800138000\n")
	if len(rows) != 1 || len(bad) != 0 {
		t.Fatalf("first-line-header case: rows=%d bad=%d", len(rows), len(bad))
	}

	// 非首行非法 → 计入 bad
	rows, bad = parseNumbersCSV("13800138000\nabc\n13900139000\n")
	if len(rows) != 2 || len(bad) != 1 {
		t.Fatalf("invalid-middle case: rows=%d bad=%d", len(rows), len(bad))
	}

	// 去 +86 / 横线
	rows, _ = parseNumbersCSV("+86 138-0013-8000\n")
	if len(rows) != 1 || rows[0].Phone != "13800138000" {
		t.Fatalf("normalize case: %+v", rows)
	}

	// 空输入
	rows, bad = parseNumbersCSV("")
	if len(rows) != 0 || len(bad) != 0 {
		t.Fatalf("empty case: rows=%d bad=%d", len(rows), len(bad))
	}

	// BOM 前缀
	rows, _ = parseNumbersCSV("\uFEFF13800138000\n")
	if len(rows) != 1 || rows[0].Phone != "13800138000" {
		t.Fatalf("bom case: %+v", rows)
	}
}
