package nsbc_test

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"testing"

	"event_client/ai_agent/internal/nsbc"
)

func TestBuildAppChain(t *testing.T) {
	got := nsbc.BuildAppChain("default")
	want := `[{"app":"ai","data":"backend=default"}]`
	if got != want {
		t.Fatalf("BuildAppChain = %q, want %q", got, want)
	}
	// 必须能被 NSBC 侧解析为数组
	var arr []struct {
		App  string `json:"app"`
		Data string `json:"data"`
	}
	if err := json.Unmarshal([]byte(got), &arr); err != nil {
		t.Fatalf("app_chain not valid json: %v", err)
	}
	if len(arr) != 1 || arr[0].App != "ai" || arr[0].Data != "backend=default" {
		t.Fatalf("app_chain content wrong: %+v", arr)
	}
	// 空 backend → default
	if nsbc.BuildAppChain("") != want {
		t.Fatal("empty backend should fall back to default")
	}
}

func TestClientCreate(t *testing.T) {
	var gotPath, gotAuth, gotMethod string
	var gotBody nsbc.Rule
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		gotPath, gotAuth, gotMethod = r.URL.Path, r.Header.Get("Authorization"), r.Method
		_ = json.NewDecoder(r.Body).Decode(&gotBody)
		w.Header().Set("Content-Type", "application/json")
		w.WriteHeader(http.StatusCreated)
		_, _ = w.Write([]byte(`{"id":42,"tenant_id":1,"name":"客服线","match_expr":"^1001$","target":"local:ai:default","enabled":true}`))
	}))
	defer srv.Close()

	c := nsbc.NewClient(srv.URL, "ext-key-1")
	row, err := c.Create(context.Background(), &nsbc.Rule{
		TenantID: 1, Name: "客服线", MatchExpr: "^1001$",
		Target: "local:ai:default", Prio: 10,
		AppChain: nsbc.BuildAppChain("default"), Enabled: true,
	})
	if err != nil {
		t.Fatalf("Create: %v", err)
	}
	if gotMethod != http.MethodPost || gotPath != "/ext/v1/dialplan-rules" {
		t.Fatalf("request = %s %s", gotMethod, gotPath)
	}
	if gotAuth != "Bearer ext-key-1" {
		t.Fatalf("auth header = %q", gotAuth)
	}
	if gotBody.MatchExpr != "^1001$" || gotBody.Target != "local:ai:default" || gotBody.TenantID != 1 {
		t.Fatalf("body mismatch: %+v", gotBody)
	}
	if row.ID != 42 {
		t.Fatalf("row.ID = %d, want 42", row.ID)
	}
}

func TestClientUpdateDeletePaths(t *testing.T) {
	var paths []string
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		paths = append(paths, r.Method+" "+r.URL.Path)
		w.WriteHeader(http.StatusNoContent)
	}))
	defer srv.Close()

	c := nsbc.NewClient(srv.URL, "k")
	ctx := context.Background()
	if err := c.Update(ctx, 7, &nsbc.Rule{TenantID: 1, Name: "n", MatchExpr: "x", Target: "t", AppChain: "[]"}); err != nil {
		t.Fatalf("Update: %v", err)
	}
	if err := c.Delete(ctx, 7); err != nil {
		t.Fatalf("Delete: %v", err)
	}
	if err := c.Reload(ctx); err != nil {
		t.Fatalf("Reload: %v", err)
	}
	want := []string{
		"PUT /ext/v1/dialplan-rules/7",
		"DELETE /ext/v1/dialplan-rules/7",
		"POST /ext/v1/dialplan-rules/reload",
	}
	if len(paths) != len(want) {
		t.Fatalf("paths = %v, want %v", paths, want)
	}
	for i := range want {
		if paths[i] != want[i] {
			t.Fatalf("paths[%d] = %q, want %q", i, paths[i], want[i])
		}
	}
}

func TestClientErrorStatus(t *testing.T) {
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.WriteHeader(http.StatusBadRequest)
		_, _ = w.Write([]byte(`{"error":"bad app_chain"}`))
	}))
	defer srv.Close()

	c := nsbc.NewClient(srv.URL, "k")
	_, err := c.Create(context.Background(), &nsbc.Rule{TenantID: 1, Name: "n", MatchExpr: "x", Target: "t"})
	if err == nil {
		t.Fatal("expected error for HTTP 400")
	}
	if !contains(err.Error(), "HTTP 400") {
		t.Fatalf("error should mention status: %v", err)
	}
}

func contains(s, sub string) bool {
	return len(s) >= len(sub) && (func() bool {
		for i := 0; i+len(sub) <= len(s); i++ {
			if s[i:i+len(sub)] == sub {
				return true
			}
		}
		return false
	})()
}
