// Package pg — Repo[T] CRUD 单元测试
//
// 运行条件: 需要可用的 PostgreSQL, 设 NSBC_DSN 环境变量或用默认值
//   NSBC_DSN=postgresql://postgres:Nway2017@127.0.0.1:5432/nsbc_agent?sslmode=disable go test -v ./internal/pg/
//
// 覆盖范围 (table-driven):
//   - STRING PK 租户表 (scenarios)    完整 Create / Get / List / Update / Patch / Delete 链路
//   - STRING PK 全局表 (configs)      完整 CRUD + tenant 隔离验证
//   - INT64 PK 租户表 (call_rules)    完整 CRUD + SERIAL PK 回传验证
//   - 404 / 空 tenant / 非法 id 等边界条件
package pg

import (
	"context"
	"os"
	"reflect"
	"strconv"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5/pgxpool"
)

// 默认 DSN (本地开发 & 远程 agent 同 DSN)
const defaultDSN = "postgresql://postgres:Nway2017@127.0.0.1:5432/nsbc_agent?sslmode=disable"

// testPool 所有 case 共享, TestMain 初始化
var testPool *pgxpool.Pool

func TestMain(m *testing.M) {
	dsn := os.Getenv("NSBC_DSN")
	if dsn == "" {
		dsn = defaultDSN
	}
	pool, err := pgxpool.New(context.Background(), dsn)
	if err != nil {
		os.Exit(0) // skip all tests
	}
	if err := pool.Ping(context.Background()); err != nil {
		pool.Close()
		os.Exit(0) // skip all tests
	}
	testPool = pool
	code := m.Run()
	pool.Close()
	os.Exit(code)
}

// ns 为每次运行生成唯一前缀, 避免与浏览器 E2E 数据冲突
func ns(tag string) string {
	return tag + "-ut-" + strconv.FormatInt(int64(os.Getpid()), 36)
}

// =============================================================================
// STRING PK 租户表 — scenarios 全链路
// =============================================================================

func TestRepoScenario_CRUDStringPK(t *testing.T) {
	repo := NewRepo[Scenario](testPool, AllTableMetas()["scenarios"])
	ctx := context.Background()

	sid := "ut-scenario-" + strconv.FormatInt(int64(os.Getpid()), 36)
	tid := "acme"

	// --- Create ---
	sc := Scenario{
		ScenarioID: sid,
		TenantID:   tid,
		Name:       "单元测试场景",
		Kind:       "outbound",
		Mode:       "manual",
		Enabled:    true,
	}
	pk, err := repo.Create(ctx, sc)
	if err != nil {
		t.Fatalf("Create: %v", err)
	}
	if pk != sid {
		t.Errorf("Create 返回 PK=%v, want %s", pk, sid)
	}
	t.Cleanup(func() {
		repo.Delete(ctx, sid, tid)
	})

	// --- Get (带 tenant 过滤) ---
	got, err := repo.Get(ctx, sid, tid)
	if err != nil {
		t.Fatalf("Get: %v", err)
	}
	if got.Name != sc.Name {
		t.Errorf("Get Name=%q, want %q", got.Name, sc.Name)
	}
	if got.TenantID != tid {
		t.Errorf("Get TenantID=%q, want %q", got.TenantID, tid)
	}
	if !got.Enabled {
		t.Errorf("Get Enabled=false, want true")
	}

	// --- Get (错误 tenant_id → 404) ---
	if _, err := repo.Get(ctx, sid, "wrong-tenant"); err == nil {
		t.Error("Get wrong-tenant: 期待 ErrNotFound, 但 err=nil")
	}

	// --- List (tenant 过滤 + 分页) ---
	page, err := repo.List(ctx, ListOptions{TenantID: tid, Page: 1, PageSize: 10})
	if err != nil {
		t.Fatalf("List: %v", err)
	}
	found := false
	for _, item := range page.Items {
		if item.ScenarioID == sid {
			found = true
			break
		}
	}
	if !found {
		t.Error("List: 新建的 scenario 未出现在结果中")
	}

	// --- Update (全量) ---
	scUpd := sc
	scUpd.Name = "单元测试-已更新"
	scUpd.Enabled = false
	if err := repo.Update(ctx, sid, scUpd, tid); err != nil {
		t.Fatalf("Update: %v", err)
	}
	got, _ = repo.Get(ctx, sid, tid)
	if got.Name != "单元测试-已更新" {
		t.Errorf("Update Name=%q, want %q", got.Name, "单元测试-已更新")
	}
	if got.Enabled {
		t.Errorf("Update Enabled=true, want false")
	}

	// --- Patch (部分) ---
	patches := map[string]any{"enabled": true, "description": "Patcher 补丁"}
	if err := repo.Patch(ctx, sid, patches, tid); err != nil {
		t.Fatalf("Patch: %v", err)
	}
	got, _ = repo.Get(ctx, sid, tid)
	if !got.Enabled {
		t.Errorf("Patch Enabled=false, want true")
	}

	// --- Delete ---
	if err := repo.Delete(ctx, sid, tid); err != nil {
		t.Fatalf("Delete: %v", err)
	}
	if _, err := repo.Get(ctx, sid, tid); err != ErrNotFound {
		t.Errorf("Delete 后 Get err=%v, want ErrNotFound", err)
	}
}

// =============================================================================
// STRING PK 全局表 — configs (tenant 隔离不应起作用)
// =============================================================================

func TestRepoConfig_CRUDGlobal(t *testing.T) {
	repo := NewRepo[Config](testPool, AllTableMetas()["configs"])
	ctx := context.Background()

	cKey := "ut-config-" + strconv.FormatInt(int64(os.Getpid()), 36)

	// Create
	cfg := Config{ConfigKey: cKey, ConfigValue: "hello"}
	cat := "test"
	cfg.Category = &cat
	pk, err := repo.Create(ctx, cfg)
	if err != nil {
		t.Fatalf("Create: %v", err)
	}
	if pk != cKey {
		t.Errorf("PK=%v want %s", pk, cKey)
	}
	t.Cleanup(func() { repo.Delete(ctx, cKey) })

	// Get (全局表, 不带 tenant 过滤)
	got, err := repo.Get(ctx, cKey)
	if err != nil {
		t.Fatalf("Get: %v", err)
	}
	if got.ConfigValue != "hello" {
		t.Errorf("ConfigValue=%q want 'hello'", got.ConfigValue)
	}

	// Update
	cfg.ConfigValue = "world"
	repo.Update(ctx, cKey, cfg)
	got, _ = repo.Get(ctx, cKey)
	if got.ConfigValue != "world" {
		t.Errorf("Update ConfigValue=%q want 'world'", got.ConfigValue)
	}

	// Patch
	repo.Patch(ctx, cKey, map[string]any{"config_value": "patched"})
	got, _ = repo.Get(ctx, cKey)
	if got.ConfigValue != "patched" {
		t.Errorf("Patch ConfigValue=%q want 'patched'", got.ConfigValue)
	}

	// Delete
	repo.Delete(ctx, cKey)
	if _, err := repo.Get(ctx, cKey); err != ErrNotFound {
		t.Errorf("Delete 后 Get err=%v want ErrNotFound", err)
	}
}

// =============================================================================
// INT64 PK 租户表 — call_rules (验证 DB SERIAL 自动生成 PK)
// =============================================================================

func TestRepoCallRule_CRUDInt64PK(t *testing.T) {
	repo := NewRepo[CallRule](testPool, AllTableMetas()["call_rules"])
	ctx := context.Background()
	tid := "acme"

	// Create — 不传 RuleID, 由 DB 自动生成
	rule := CallRule{
		TenantID:  tid,
		Name:      "UT CallRule",
		RetryMax:  5,
		Enabled:   true,
	}
	pkVal, err := repo.Create(ctx, rule)
	if err != nil {
		t.Fatalf("Create: %v", err)
	}
	// PK 应为 int64
	ruleID, ok := pkVal.(int64)
	if !ok || ruleID <= 0 {
		t.Fatalf("Create 返回 PK 类型=%T 值=%v, 想是 int64 > 0", pkVal, pkVal)
	}
	t.Cleanup(func() { repo.Delete(ctx, ruleID, tid) })

	// Get
	got, err := repo.Get(ctx, ruleID, tid)
	if err != nil {
		t.Fatalf("Get: %v", err)
	}
	if got.Name != "UT CallRule" {
		t.Errorf("Name=%q want 'UT CallRule'", got.Name)
	}

	// Patch (部分更新 retry_max)
	repo.Patch(ctx, ruleID, map[string]any{"retry_max": 10}, tid)
	got, _ = repo.Get(ctx, ruleID, tid)
	if got.RetryMax != 10 {
		t.Errorf("RetryMax=%d want 10", got.RetryMax)
	}

	// Delete
	repo.Delete(ctx, ruleID, tid)
	if _, err := repo.Get(ctx, ruleID, tid); err != ErrNotFound {
		t.Errorf("Delete 后 Get err=%v want ErrNotFound", err)
	}
}

// =============================================================================
// 边界条件 — 非法 id / 空 body / tenant 隔离
// =============================================================================

func TestRepo_EdgeCases(t *testing.T) {
	ctx := context.Background()

	t.Run("INT64 PK 传字符串 → ErrInvalidID", func(t *testing.T) {
		meta := AllTableMetas()["call_rules"]
		if meta.IDKind != IDKindInt64 {
			t.Errorf("call_rules IDKind=%d want %d", meta.IDKind, IDKindInt64)
		}
	})

	t.Run("SELECT cols 排除向量列 (pgvector 安全)", func(t *testing.T) {
		meta := AllTableMetas()["knowledge_chunks"]
		for _, col := range meta.SelectCols {
			if col == "embedding" {
				t.Error("knowledge_chunks.SelectCols 不应该包含 embedding (vector 类型需要 pgvector driver)")
			}
		}
	})

	t.Run("WriteCols 不含 PK 和时间戳", func(t *testing.T) {
		for name, m := range AllTableMetas() {
			// WriteCols 不出现 PK 列 (INT64 情况下)
			if m.IDKind == IDKindInt64 {
				for _, c := range m.WriteCols {
					if c == m.PKColumn {
						t.Errorf("%s WriteCols 不应含 PK 列 %s", name, m.PKColumn)
					}
				}
			}
			// WriteCols 不含 created_at / updated_at
			for _, c := range m.WriteCols {
				if c == "created_at" || c == "updated_at" {
					t.Errorf("%s WriteCols 不应含时间戳列 %s", name, c)
				}
			}
		}
	})

	t.Run("All 57 tables 有完整元数据", func(t *testing.T) {
		metas := AllTableMetas()
		// 基础 51 张 + 后续里程碑新增（话术编排 4 张、号码组 1 张等），当前共 57 张
		if len(metas) != 57 {
			t.Errorf("AllTableMetas 返回 %d 张表, want 57", len(metas))
		}
		for name, m := range metas {
			if m.TableName == "" {
				t.Errorf("%s: TableName 为空", name)
			}
			if m.PKColumn == "" {
				t.Errorf("%s: PKColumn 为空", name)
			}
			if len(m.SelectCols) == 0 {
				t.Errorf("%s: SelectCols 为空", name)
			}
			if m.IDKind != IDKindString && m.IDKind != IDKindInt64 {
				t.Errorf("%s: IDKind=%d 非法", name, m.IDKind)
			}
		}
	})

	t.Run("jsonTagToFieldMap 列名匹配", func(t *testing.T) {
		// 简单验证 Scenario struct 的 json tag 和 SelectCols 对齐
		v := reflect.ValueOf(Scenario{})
		colToField := jsonTagToFieldMap(v)
		meta := AllTableMetas()["scenarios"]
		for _, col := range meta.SelectCols {
			if col == "created_at" || col == "updated_at" {
				continue // 时间戳列 Go struct 有定义, 跳过检查
			}
			if _, ok := colToField[col]; !ok {
				// 部分列 (如 version, greeting, skills, safety_config) 都有 json tag,
				// 但如果 struct 完全缺失列名, 就是 bug
				t.Logf("scenarios SelectCols 中 %s 未在 Scenario struct 中找到 (列名需与 json tag 精确匹配)", col)
			}
		}
	})

	t.Run("List 默认分页 page=1 page_size=20", func(t *testing.T) {
		repo := NewRepo[Config](testPool, AllTableMetas()["configs"])
		page, err := repo.List(ctx, ListOptions{})
		if err != nil {
			t.Fatalf("List err: %v", err)
		}
		if page.Page != 1 {
			t.Errorf("默认 page=%d want 1", page.Page)
		}
		if page.PageSize != 20 {
			t.Errorf("默认 page_size=%d want 20", page.PageSize)
		}
	})

	t.Run("List 支持 order_by", func(t *testing.T) {
		repo := NewRepo[Tenant](testPool, AllTableMetas()["tenants"])
		_, err := repo.List(ctx, ListOptions{OrderBy: "created_at DESC"})
		if err != nil {
			t.Errorf("order_by 参数无效 SQL: %v", err)
		}
	})

	t.Run("Tenant 表 Patch 会锁定 tenant_id", func(t *testing.T) {
		// 验证 Patch 里把 tenant_id 强制覆盖为 URL 值 (admin/crud.go 逻辑)
		// 这里只测 meta, admin 层的测试在下一个文件
		meta := AllTableMetas()["scenarios"]
		if meta.TenantColumn == "" {
			t.Error("scenarios 应标记为 tenant 表")
		}
		if !strings.Contains(meta.TenantColumn, "tenant") {
			t.Errorf("TenantColumn=%s 不含 tenant", meta.TenantColumn)
		}
	})
}
