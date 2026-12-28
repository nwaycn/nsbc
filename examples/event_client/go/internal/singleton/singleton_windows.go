//go:build windows

// Package singleton 的 Windows 占位实现：生产环境只在 Debian 运行单实例锁，
// 此处保留同签名以便在 Windows 开发机上通过编译/静态检查。
package singleton

// Lock 占位类型。
type Lock struct{}

// Acquire 在 Windows 上不做互斥，直接返回空锁。
func Acquire(name string) (*Lock, error) { return &Lock{}, nil }

// Release 占位实现。
func (l *Lock) Release() {}
