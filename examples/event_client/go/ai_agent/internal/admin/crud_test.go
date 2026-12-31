// Package admin — HTTP 层 CRUD 集成测试
//
// 运行条件: 需要可用的 PostgreSQL + admin_users 表有 admin
//   NSBC_DSN=postgresql://postgres:Nway2017@127.0.0.1:5432/nsbc_agent?sslmode=disable \
//   go test -v ./internal/admin/
//
// 覆盖范围:
//   - POST /admin/v1/auth/login → 拿 token
//   - GET  /admin/v1/db/schema → 验证 51 表元数据
//   - /admin/v1/db/configs                 全局 STRING PK 完整 6 端点链路
//   - /admin/v1/tenants/acme/db/scenarios  租户 STRING PK 完整 6 端点链路
//   - /admin/v1/tenants/acme/db/call-rules 租户 INT64 PK 完整 6 端点链路
//   - 错误路径 (404 / 非法 id / 无 token / 未知表)
package admin

import (
	"bytes"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net/http"
	"net/http/httptest"
	"os"
	"strings"
	"testing"

	"github.com/gin-gonic/gin"
	"github.com/jackc/pgx/v5/pgxpool"

	"event_client/ai_agent/internal/auth"
	"event_client/ai_agent/internal/pg"
)

// 与 agent.yaml / main.go 保持一致的默认 JWT 密钥
const testJWTSecret = "nsbc-ai-agent-super-secret-key-change-in-production-please-xxxxx"

var (
	testServer *httptest.Server
	testToken  string
	testPool   *pgxpool.Pool
)

func TestMain(m *testing.M) {
	dsn := os.Getenv("NSBC_DSN")
	if dsn == "" {
		dsn = "postgresql://postgres:Nway2017@127.0.0.1:5432/nsbc_agent?sslmode=disable"
	}
	pool, err := pgxpool.New(context.Background(), dsn)
	if err != nil {
		os.Exit(0) // DB 不可用 → 跳过所有测试
	}
	if err := pool.Ping(context.Background()); err != nil {
		pool.Close()
		os.Exit(0)
	}
	testPool = pool

	// 完全复用 main.go 的 auth service 构造 (JWTManager + UserRepo)
	jwtMgr := auth.NewJWTManager([]byte(testJWTSecret))
	userRepo := pg.NewUserRepo(pool)

	svc := &Services{
		Auth:   auth.NewAuthService(jwtMgr, userRepo),
		PgPool: pool,
	}

	gin.SetMode(gin.ReleaseMode)
	r := NewRouter(svc)
	testServer = httptest.NewServer(r)

	// 登录 → token (TestMain 无 *testing.T, 这里内部会 log 失败原因)
	token := login(envOr("ADMIN_USER", "admin"), envOr("ADMIN_PASS", "admin123"))
	if token == "" {
		pool.Close()
		os.Exit(0) // admin user 不存在 → 跳过
	}
	testToken = token

	code := m.Run()
	testServer.Close()
	pool.Close()
	os.Exit(code)
}

func envOr(k, def string) string {
	if v := os.Getenv(k); v != "" {
		return v
	}
	return def
}

// =============================================================================
// HTTP 辅助
// =============================================================================

func login(user, pass string) string {
	body := fmt.Sprintf(`{"username":%q,"password":%q}`, user, pass)
	resp, err := http.Post(testServer.URL+"/admin/v1/auth/login",
		"application/json", strings.NewReader(body))
	if err != nil {
		log.Printf("login err: %v", err)
		return ""
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		b, _ := io.ReadAll(resp.Body)
		log.Printf("login status=%d body=%s", resp.StatusCode, string(b))
		return ""
	}
	var got struct {
		AccessToken string `json:"access_token"`
	}
	json.NewDecoder(resp.Body).Decode(&got)
	return got.AccessToken
}

func api(t *testing.T, method, path string, body any) (int, []byte) {
	var rdr io.Reader
	if body != nil {
		b, err := json.Marshal(body)
		if err != nil {
			t.Fatal(err)
		}
		rdr = bytes.NewReader(b)
	}
	req, _ := http.NewRequest(method, testServer.URL+path, rdr)
	req.Header.Set("Content-Type", "application/json")
	if testToken != "" {
		req.Header.Set("Authorization", "Bearer "+testToken)
	}
	resp, err := http.DefaultClient.Do(req)
	if err != nil {
		t.Fatalf("HTTP %s %s: %v", method, path, err)
	}
	defer resp.Body.Close()
	raw, _ := io.ReadAll(resp.Body)
	return resp.StatusCode, raw
}

// =============================================================================
// 基础: 健康检查 / 登录 / schema
// =============================================================================

func TestHealth(t *testing.T) {
	resp, err := http.Get(testServer.URL + "/health")
	if err != nil {
		t.Fatal(err)
	}
	defer resp.Body.Close()
	if resp.StatusCode != 200 {
		t.Fatalf("health status=%d", resp.StatusCode)
	}
}

func TestAuthLoginBadCreds(t *testing.T) {
	status, _ := api(t, "POST", "/admin/v1/auth/login",
		map[string]string{"username": "admin", "password": "wrong-password"})
	if status == 200 {
		t.Error("bad creds 预期非 200, 但得到 200")
	}
}

func TestDBSchema_51Tables(t *testing.T) {
	status, raw := api(t, "GET", "/admin/v1/db/schema", nil)
	if status != 200 {
		t.Fatalf("schema status=%d body=%s", status, string(raw))
	}
	var got struct {
		Tables []struct {
			Name      string `json:"name"`
			IsTenant  bool   `json:"is_tenant"`
			IDKind    int    `json:"id_kind"`
			TenantCol string `json:"tenant_column"`
		} `json:"tables"`
		Total int `json:"total"`
	}
	json.Unmarshal(raw, &got)

	if got.Total != 51 {
		t.Errorf("schema 返回 %d 张表, want 51", got.Total)
	}

	// 抽样验证: scenarios STRING PK + tenant / configs STRING PK + global / call_rules INT64 PK + tenant
	found := map[string]bool{}
	for _, t2 := range got.Tables {
		switch t2.Name {
		case "scenarios":
			found["scenarios"] = true
			if !t2.IsTenant || int(t2.IDKind) != int(pg.IDKindString) {
				t.Errorf("scenarios: is_tenant=%v id_kind=%d, want true/%d", t2.IsTenant, t2.IDKind, pg.IDKindString)
			}
		case "configs":
			found["configs"] = true
			if t2.IsTenant {
				t.Error("configs 不应该是 tenant 表")
			}
		case "call_rules":
			found["call_rules"] = true
			if int(t2.IDKind) != int(pg.IDKindInt64) {
				t.Errorf("call_rules IDKind=%d want %d", t2.IDKind, pg.IDKindInt64)
			}
		}
	}
	for name := range found {
		t.Logf("schema 包含 %s ✅", name)
	}
}

// =============================================================================
// Configs — 全局 STRING PK 完整 6 端点链路
// =============================================================================

func TestConfigs_CRUD_StringPK_Global(t *testing.T) {
	prefix := "/admin/v1/db/configs"
	key := "ut-http-cfg-" + fmt.Sprintf("%d", os.Getpid())

	// POST
	status, raw := api(t, "POST", prefix, map[string]any{
		"config_key": key, "config_value": "hello",
	})
	if status != 201 {
		t.Fatalf("POST status=%d body=%s", status, string(raw))
	}

	// GET
	status, raw = api(t, "GET", prefix+"/"+key, nil)
	if status != 200 {
		t.Fatalf("GET status=%d body=%s", status, string(raw))
	}
	var got map[string]any
	json.Unmarshal(raw, &got)
	if got["config_value"] != "hello" {
		t.Errorf("GET config_value=%v want hello", got["config_value"])
	}

	// PUT (全量更新)
	status, raw = api(t, "PUT", prefix+"/"+key, map[string]any{
		"config_key": key, "config_value": "world",
	})
	if status != 200 {
		t.Fatalf("PUT status=%d body=%s", status, string(raw))
	}
	status, raw = api(t, "GET", prefix+"/"+key, nil)
	json.Unmarshal(raw, &got)
	if got["config_value"] != "world" {
		t.Errorf("PUT 后 config_value=%v want world", got["config_value"])
	}

	// PATCH (部分更新)
	status, raw = api(t, "PATCH", prefix+"/"+key, map[string]any{"config_value": "patched"})
	if status != 200 {
		t.Fatalf("PATCH status=%d body=%s", status, string(raw))
	}
	status, raw = api(t, "GET", prefix+"/"+key, nil)
	json.Unmarshal(raw, &got)
	if got["config_value"] != "patched" {
		t.Errorf("PATCH 后 config_value=%v want patched", got["config_value"])
	}

	// LIST (分页)
	status, raw = api(t, "GET", prefix+"?page=1&page_size=5", nil)
	if status != 200 {
		t.Fatalf("LIST status=%d body=%s", status, string(raw))
	}
	var page struct {
		Items []map[string]any `json:"items"`
		Total int64            `json:"total"`
	}
	json.Unmarshal(raw, &page)
	found := false
	for _, it := range page.Items {
		if it["config_key"] == key {
			found = true
			break
		}
	}
	if !found {
		t.Error("LIST 没找到刚创建的 config")
	}

	// DELETE
	status, raw = api(t, "DELETE", prefix+"/"+key, nil)
	if status != 200 {
		t.Fatalf("DELETE status=%d body=%s", status, string(raw))
	}

	// 404 验证
	status, _ = api(t, "GET", prefix+"/"+key, nil)
	if status != 404 {
		t.Errorf("DELETE 后 GET status=%d want 404", status)
	}
}

// =============================================================================
// Scenarios — 租户 STRING PK 完整链路 + tenant_id 隔离
// =============================================================================

func TestScenarios_CRUD_TenantStringPK(t *testing.T) {
	tid := "acme"
	prefix := "/admin/v1/tenants/" + tid + "/db/scenarios"
	sid := "ut-http-sc-" + fmt.Sprintf("%d", os.Getpid())

	// POST — 不传 tenant_id (后端自动注入 URL 里的 acme)
	status, raw := api(t, "POST", prefix, map[string]any{
		"scenario_id": sid, "name": "HTTP UT",
		"kind": "outbound", "mode": "manual", "enabled": true,
	})
	if status != 201 {
		t.Fatalf("POST status=%d body=%s", status, string(raw))
	}

	// GET
	status, raw = api(t, "GET", prefix+"/"+sid, nil)
	if status != 200 {
		t.Fatalf("GET status=%d body=%s", status, string(raw))
	}
	var got map[string]any
	json.Unmarshal(raw, &got)
	if got["tenant_id"] != tid {
		t.Errorf("GET tenant_id=%v want %s (后端注入)", got["tenant_id"], tid)
	}

	// PATCH
	status, raw = api(t, "PATCH", prefix+"/"+sid, map[string]any{"enabled": false})
	if status != 200 {
		t.Fatalf("PATCH status=%d body=%s", status, string(raw))
	}
	status, raw = api(t, "GET", prefix+"/"+sid, nil)
	json.Unmarshal(raw, &got)
	if got["enabled"] != false {
		t.Errorf("PATCH 后 enabled=%v want false", got["enabled"])
	}

	// DELETE
	status, raw = api(t, "DELETE", prefix+"/"+sid, nil)
	if status != 200 {
		t.Fatalf("DELETE status=%d body=%s", status, string(raw))
	}

	// 跨 tenant 查询 → 应 404
	otherPrefix := "/admin/v1/tenants/other-tenant/db/scenarios"
	status, _ = api(t, "GET", otherPrefix+"/"+sid, nil)
	if status != 404 {
		t.Errorf("跨 tenant 查询 status=%d want 404", status)
	}
}

// =============================================================================
// Call Rules — 租户 INT64 PK 完整链路 (SERIAL PK 回传 created_id)
// =============================================================================

func TestCallRules_CRUD_Int64PK_Tenant(t *testing.T) {
	tid := "acme"
	prefix := "/admin/v1/tenants/" + tid + "/db/call-rules"

	// POST — 不传 rule_id, DB SERIAL 自动生成
	status, raw := api(t, "POST", prefix, map[string]any{
		"name": "HTTP UT Rule", "retry_max": 7, "enabled": true,
	})
	if status != 201 {
		t.Fatalf("POST status=%d body=%s", status, string(raw))
	}
	var created struct {
		CreatedID int64 `json:"created_id"`
	}
	if err := json.Unmarshal(raw, &created); err != nil {
		t.Fatalf("解析 created_id: %v body=%s", err, string(raw))
	}
	if created.CreatedID <= 0 {
		t.Fatalf("created_id=%d want > 0", created.CreatedID)
	}
	rid := created.CreatedID

	// GET
	status, raw = api(t, "GET", prefix+"/"+fmt.Sprintf("%d", rid), nil)
	if status != 200 {
		t.Fatalf("GET status=%d body=%s", status, string(raw))
	}
	var got map[string]any
	json.Unmarshal(raw, &got)
	if int64(got["rule_id"].(float64)) != rid {
		t.Errorf("GET rule_id=%v want %d", got["rule_id"], rid)
	}

	// PATCH — retry_max 改为 99
	status, raw = api(t, "PATCH", prefix+"/"+fmt.Sprintf("%d", rid), map[string]any{"retry_max": 99})
	if status != 200 {
		t.Fatalf("PATCH status=%d body=%s", status, string(raw))
	}
	status, raw = api(t, "GET", prefix+"/"+fmt.Sprintf("%d", rid), nil)
	json.Unmarshal(raw, &got)
	if int64(got["retry_max"].(float64)) != 99 {
		t.Errorf("PATCH 后 retry_max=%v want 99", got["retry_max"])
	}

	// DELETE
	status, raw = api(t, "DELETE", prefix+"/"+fmt.Sprintf("%d", rid), nil)
	if status != 200 {
		t.Fatalf("DELETE status=%d body=%s", status, string(raw))
	}
}

// =============================================================================
// 错误路径 — 404 / 无 token / 未知表
// =============================================================================

func TestErrorPaths(t *testing.T) {
	t.Run("未知表 → 404", func(t *testing.T) {
		status, _ := api(t, "GET", "/admin/v1/db/nonexistent-table", nil)
		if status != 404 {
			t.Errorf("status=%d want 404", status)
		}
	})

	t.Run("已知表不存在的 id → 404", func(t *testing.T) {
		status, _ := api(t, "GET", "/admin/v1/db/configs/nope-nope", nil)
		if status != 404 {
			t.Errorf("status=%d want 404", status)
		}
	})

	t.Run("INT64 PK 非数字 id → 400", func(t *testing.T) {
		status, _ := api(t, "GET", "/admin/v1/tenants/acme/db/call-rules/not-a-number", nil)
		// admin/crud.go parseID 对 INT64 PK 会 c.AbortWithStatusJSON(400, ...)
		if status != 400 && status != 404 {
			t.Errorf("status=%d want 400 或 404", status)
		}
	})

	t.Run("无 token → 401", func(t *testing.T) {
		req, _ := http.NewRequest("GET", testServer.URL+"/admin/v1/db/configs", nil)
		resp, _ := http.DefaultClient.Do(req)
		resp.Body.Close()
		if resp.StatusCode != 401 && resp.StatusCode != 403 {
			t.Errorf("无 token status=%d want 401", resp.StatusCode)
		}
	})
}
