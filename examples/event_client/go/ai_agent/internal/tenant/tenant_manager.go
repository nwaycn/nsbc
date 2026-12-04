package tenant

import (
	"context"
	"fmt"
	"log/slog"
	"sync"
	"sync/atomic"
)

// TenantRuntime 单个租户的运行时状态。
//
// 配置用 atomic.Value 存指针，读路径完全无锁，适合高频查询场景。
// configCh 每次配置变更会被 close 并重建，外部可以 select 这个 channel
// 来感知变更事件（类似 signal.Notify 的用法）。
type TenantRuntime struct {
	tenantID string

	// config 存 *TenantConfig 指针，Load() 无锁读，Store() 原子替换
	config atomic.Value

	mu      sync.Mutex       // 保护 configCh 的 close + 重建
	configCh chan struct{}   // 变更信号：close 表示有新配置，之后立即重建

	cancel context.CancelFunc // 停止 watcher
}

// Config 返回当前配置快照。首次 Load 前返回 nil。
func (rt *TenantRuntime) Config() *TenantConfig {
	v := rt.config.Load()
	if v == nil {
		return nil
	}
	return v.(*TenantConfig)
}

// Wait 阻塞直到配置变更信号触发。
// 每次 close configCh 后会重建，调用方应该在 for 循环里调用 Wait。
func (rt *TenantRuntime) Wait() <-chan struct{} {
	rt.mu.Lock()
	defer rt.mu.Unlock()
	return rt.configCh
}

// TenantManager 多租户运行时管理器。
//
// 职责：
//  1. 延迟加载/按需加载租户配置
//  2. 维护每个租户的 watcher goroutine
//  3. 提供无锁配置读取
type TenantManager struct {
	store ConfigStore

	mu      sync.Mutex      // 保护 runtimes map 的创建
	runtimes map[string]*TenantRuntime
}

// NewTenantManager 创建多租户管理器。
func NewTenantManager(store ConfigStore) *TenantManager {
	return &TenantManager{
		store:    store,
		runtimes: make(map[string]*TenantRuntime),
	}
}

// Load 加载租户配置并启动后台 watcher。
// 可重复调用：已加载的租户会跳过，不会重复创建 watcher。
func (m *TenantManager) Load(ctx context.Context, tenantID string) error {
	m.mu.Lock()
	if _, exists := m.runtimes[tenantID]; exists {
		m.mu.Unlock()
		slog.Debug("tenant already loaded, skip", "tenant_id", tenantID)
		return nil
	}
	m.mu.Unlock()

	// 先手动 Load 一次，验证配置存在且合法
	initial, err := m.store.LoadTenantConfig(ctx, tenantID)
	if err != nil {
		return fmt.Errorf("tenant %s load: %w", tenantID, err)
	}

	rtCtx, cancel := context.WithCancel(ctx)
	rt := &TenantRuntime{
		tenantID: tenantID,
		configCh: make(chan struct{}),
		cancel:   cancel,
	}
	rt.config.Store(initial)

	// 注册到 manager（必须在 watch goroutine 启动前）
	m.mu.Lock()
	m.runtimes[tenantID] = rt
	m.mu.Unlock()

	// 启动 watch goroutine
	go m.watchLoop(rtCtx, rt, tenantID)

	slog.Info("tenant loaded", "tenant_id", tenantID, "name", initial.Name)
	return nil
}

// watchLoop 后台循环：从 store.WatchTenantConfig 接收配置变更，
// 原子替换 runtime.config 并 close configCh 通知等待方。
func (m *TenantManager) watchLoop(ctx context.Context, rt *TenantRuntime, tenantID string) {
	ch, err := m.store.WatchTenantConfig(ctx, tenantID)
	if err != nil {
		slog.Error("tenant watch start failed", "tenant_id", tenantID, "err", err)
		return
	}

	for {
		select {
		case <-ctx.Done():
			return
		case newCfg, ok := <-ch:
			if !ok {
				slog.Info("tenant watch channel closed", "tenant_id", tenantID)
				return
			}
			if newCfg == nil {
				continue
			}
			// 原子替换
			rt.config.Store(newCfg)

			// close 旧 configCh 并重建（mutex 保护，防止多次 close panic）
			rt.mu.Lock()
			close(rt.configCh)
			rt.configCh = make(chan struct{})
			rt.mu.Unlock()

			slog.Info("tenant config updated",
				"tenant_id", tenantID,
				"scenarios", len(newCfg.Scenarios),
				"line_groups", len(newCfg.LineGroups))
		}
	}
}

// GetConfig 无锁读取当前租户配置快照。
// 未加载返回 nil。
func (m *TenantManager) GetConfig(tenantID string) *TenantConfig {
	m.mu.Lock()
	rt, ok := m.runtimes[tenantID]
	m.mu.Unlock()
	if !ok {
		return nil
	}
	return rt.Config()
}

// WatchConfigChanges 返回一个 channel，每次租户配置变更时推送最新快照。
// channel 关闭表示租户已卸载。
//
// 内部会把 runtime 的变更信号（close configCh）和 atomic.Value 里的最新配置
// 组合起来，推送给调用方一个新鲜拷贝。
func (m *TenantManager) WatchConfigChanges(ctx context.Context, tenantID string) <-chan *TenantConfig {
	out := make(chan *TenantConfig, 1)

	m.mu.Lock()
	rt, ok := m.runtimes[tenantID]
	m.mu.Unlock()

	if !ok {
		// 未加载，直接关闭
		close(out)
		return out
	}

	go func() {
		defer close(out)

		// 先推一次当前配置
		if cfg := rt.Config(); cfg != nil {
			select {
			case out <- cfg:
			case <-ctx.Done():
				return
			}
		}

		for {
			// Wait 到下一次 close configCh
			select {
			case <-ctx.Done():
				return
			case <-rt.Wait():
				// configCh 被 close 说明有新配置
				cfg := rt.Config()
				if cfg == nil {
					continue
				}
				select {
				case out <- cfg:
				case <-ctx.Done():
					return
				}
			}
		}
	}()

	return out
}

// ListTenantIDs 返回已加载的租户 ID 列表。
func (m *TenantManager) ListTenantIDs() []string {
	m.mu.Lock()
	defer m.mu.Unlock()

	ids := make([]string, 0, len(m.runtimes))
	for id := range m.runtimes {
		ids = append(ids, id)
	}
	return ids
}

// Unload 卸载租户（停止 watcher）。主要用于测试或动态租户移除场景。
func (m *TenantManager) Unload(tenantID string) {
	m.mu.Lock()
	rt, ok := m.runtimes[tenantID]
	if ok {
		delete(m.runtimes, tenantID)
	}
	m.mu.Unlock()

	if ok {
		rt.cancel()
		slog.Info("tenant unloaded", "tenant_id", tenantID)
	}
}
