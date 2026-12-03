package tenant

import (
	"context"
	"fmt"
	"log/slog"
	"os"
	"path/filepath"
	"strings"
	"sync"

	"github.com/fsnotify/fsnotify"
	"github.com/spf13/viper"
	"gopkg.in/yaml.v3"
)

// ConfigStore 配置存储抽象接口。
//
// 实现可以是：YAML 文件、远程 KV、或内存 mock（测试用）。
type ConfigStore interface {
	// LoadTenantConfig 从存储加载单个租户的最新配置快照
	LoadTenantConfig(ctx context.Context, tenantID string) (*TenantConfig, error)

	// WatchTenantConfig 订阅租户配置变更。
	// 返回的 channel 在配置变更时推送新快照；ctx 取消时 channel 关闭。
	WatchTenantConfig(ctx context.Context, tenantID string) (<-chan *TenantConfig, error)

	// ListTenantIDs 列出存储中所有可用的租户 ID
	ListTenantIDs(ctx context.Context) ([]string, error)
}

// ---------------------------------------------------------------------------
// YamlStore — 本地文件实现
// ---------------------------------------------------------------------------

// YamlStore 每个租户一个 YAML 文件的 ConfigStore 实现。
//
// 文件布局：
//
//	baseDir/
//	  tenant-a.yaml
//	  tenant-b.yaml
//
// 底层用 viper 做文件 watch，避免自己用 fsnotify。
type YamlStore struct {
	baseDir string

	mu      sync.Mutex
	watchers map[string]*viper.Viper // tenantID -> viper 实例，保证每个 watcher 独立
}

// NewYamlStore 创建基于 YAML 文件的配置存储。
// baseDir 是租户配置文件所在目录。
func NewYamlStore(baseDir string) *YamlStore {
	return &YamlStore{
		baseDir:  baseDir,
		watchers: make(map[string]*viper.Viper),
	}
}

// yamlPath 返回租户配置文件的绝对路径。
func (s *YamlStore) yamlPath(tenantID string) string {
	return filepath.Join(s.baseDir, tenantID+".yaml")
}

// LoadTenantConfig 加载租户配置文件。
func (s *YamlStore) LoadTenantConfig(ctx context.Context, tenantID string) (*TenantConfig, error) {
	path := s.yamlPath(tenantID)
	if _, err := os.Stat(path); err != nil {
		return nil, fmt.Errorf("tenant %s config not found at %s: %w", tenantID, path, err)
	}

	v := viper.New()
	v.SetConfigFile(path)
	v.SetConfigType("yaml")

	if err := v.ReadInConfig(); err != nil {
		return nil, fmt.Errorf("read tenant %s config: %w", tenantID, err)
	}

	var cfg TenantConfig
	if err := v.Unmarshal(&cfg); err != nil {
		return nil, fmt.Errorf("unmarshal tenant %s config: %w", tenantID, err)
	}

	if cfg.TenantID == "" {
		cfg.TenantID = tenantID
	}
	return &cfg, nil
}

// WatchTenantConfig 订阅租户配置变更。
//
// 实现细节：
//   - 为每个租户创建独立的 viper 实例，避免多个 watcher 互相干扰
//   - 初始配置立即推送一次，让调用方不用再手动 Load
//   - ctx.Done() 时关闭 channel 并停止 watch
func (s *YamlStore) WatchTenantConfig(ctx context.Context, tenantID string) (<-chan *TenantConfig, error) {
	// 先同步加载一次，确保配置合法
	initial, err := s.LoadTenantConfig(ctx, tenantID)
	if err != nil {
		return nil, err
	}

	ch := make(chan *TenantConfig, 1) // 带缓冲，保证首次推送不阻塞

	v := viper.New()
	v.SetConfigFile(s.yamlPath(tenantID))
	v.SetConfigType("yaml")

	// 已 LoadTenantConfig 读过一次，但 viper 的 WatchConfig 需要自己 ReadInConfig 成功
	// 才能触发 fsnotify watcher，所以这里再读一次（viper 内部缓存会优化）。
	if err := v.ReadInConfig(); err != nil {
		return nil, fmt.Errorf("viper ReadInConfig for watch %s: %w", tenantID, err)
	}

	// 首次推送
	ch <- initial

	v.OnConfigChange(func(e fsnotify.Event) {
		slog.Info("tenant config changed", "tenant_id", tenantID, "file", e.Name)
		var cfg TenantConfig
		if err := v.Unmarshal(&cfg); err != nil {
			slog.Error("failed to unmarshal hot-reloaded config, keeping old",
				"tenant_id", tenantID, "err", err)
			return
		}
		if cfg.TenantID == "" {
			cfg.TenantID = tenantID
		}
		select {
		case ch <- &cfg:
		default:
			// channel 满了就丢，调用方消费慢的时候避免阻塞 viper 的回调
			slog.Warn("config watch channel full, dropping update", "tenant_id", tenantID)
		}
	})

	v.WatchConfig()

	// 后台 goroutine：ctx 取消时停止 watcher 并关闭 channel
	go func() {
		<-ctx.Done()
		// viper 没有 StopWatchConfig，置空 OnConfigChange 即可
		v.OnConfigChange(func(e fsnotify.Event) {})
		close(ch)
	}()

	// 记录 watcher 实例（防止 GC）
	s.mu.Lock()
	s.watchers[tenantID] = v
	s.mu.Unlock()

	return ch, nil
}

// ListTenantIDs 扫描 baseDir 下所有 *.yaml 文件，返回租户 ID 列表。
func (s *YamlStore) ListTenantIDs(ctx context.Context) ([]string, error) {
	entries, err := os.ReadDir(s.baseDir)
	if err != nil {
		return nil, fmt.Errorf("list tenant config dir %s: %w", s.baseDir, err)
	}

	var ids []string
	for _, e := range entries {
		if e.IsDir() {
			continue
		}
		name := e.Name()
		if !strings.HasSuffix(name, ".yaml") {
			continue
		}
		ids = append(ids, strings.TrimSuffix(name, ".yaml"))
	}
	return ids, nil
}

// SaveTenantConfig 写回租户配置到 YAML 文件。
// 写回后 viper OnConfigChange 会自动触发 TenantRuntime 原子替换，无需额外通知。
// 原子写：先写 .tmp 再 rename，防止写到一半进程崩溃导致文件损坏。
func (s *YamlStore) SaveTenantConfig(ctx context.Context, cfg *TenantConfig) error {
	if cfg == nil {
		return fmt.Errorf("nil config")
	}
	if cfg.TenantID == "" {
		return fmt.Errorf("tenant_id required")
	}
	path := s.yamlPath(cfg.TenantID)
	tmpPath := path + ".tmp"

	data, err := yaml.Marshal(cfg)
	if err != nil {
		return fmt.Errorf("marshal config: %w", err)
	}

	// 确保目录存在
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return fmt.Errorf("mkdir: %w", err)
	}

	// 原子写：tmp → rename
	if err := os.WriteFile(tmpPath, data, 0o644); err != nil {
		return fmt.Errorf("write tmp: %w", err)
	}
	if err := os.Rename(tmpPath, path); err != nil {
		os.Remove(tmpPath)
		return fmt.Errorf("rename tmp -> target: %w", err)
	}
	slog.Info("tenant config saved", "tenant_id", cfg.TenantID, "path", path)
	return nil
}
