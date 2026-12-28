//go:build !windows

// Package singleton 提供进程级单实例锁。
//
// NSBC 的 C 侧 ai-get-rx 是单消费者语义：同一通电话的音频只能被一个进程拉走。
// 若 ai_agent / ai_agent_cpm / admin console 同时运行，各自只能拿到一部分音频，
// 表现为「丢字头」「识别成碎片」。因此这些进程必须共用同一把锁互斥。
package singleton

import (
	"fmt"
	"os"
	"path/filepath"
	"syscall"
)

// Lock 持有期间进程独占；进程退出（含崩溃）时内核自动释放。
type Lock struct {
	f *os.File
}

// Acquire 以非阻塞方式获取名为 name 的单实例锁。
// 已被其他进程持有时立即返回错误（含持有者 PID），调用方应打印后退出。
func Acquire(name string) (*Lock, error) {
	dir := "/var/run/nsbc"
	if _, err := os.Stat(dir); err != nil {
		dir = os.TempDir()
	}
	path := filepath.Join(dir, name+".lock")

	f, err := os.OpenFile(path, os.O_RDWR|os.O_CREATE, 0644)
	if err != nil {
		return nil, fmt.Errorf("open lock %s: %w", path, err)
	}
	if err := syscall.Flock(int(f.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		holder := "unknown"
		if b, rerr := os.ReadFile(path); rerr == nil && len(b) > 0 {
			holder = string(b)
		}
		_ = f.Close()
		return nil, fmt.Errorf(
			"另一个 AI 媒体进程正在运行（锁 %s 被 PID %s 持有）。\n"+
				"  单进程约束：ai_agent / ai_agent_cpm / ai_agent admin console 同机只允许一个，\n"+
				"  否则会同时争抢 C 侧 ai-get-rx，导致音频被撕裂、识别丢字。\n"+
				"  请先停止已运行的实例（systemctl stop nsbc-agent 或 pkill -f ai_agent）",
			path, holder)
	}
	_ = f.Truncate(0)
	_, _ = f.WriteAt([]byte(fmt.Sprintf("%d\n", os.Getpid())), 0)
	return &Lock{f: f}, nil
}

// Release 主动释放；正常退出路径可调用，进程退出时内核亦会释放。
func (l *Lock) Release() {
	if l != nil && l.f != nil {
		_ = syscall.Flock(int(l.f.Fd()), syscall.LOCK_UN)
		_ = l.f.Close()
		l.f = nil
	}
}
