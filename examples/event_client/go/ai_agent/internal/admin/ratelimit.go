// Package admin — 登录失败限流（内存实现）。
//
// 策略：
//   - key = ip + "|" + username
//   - 同一 key 连续失败 ≥ 5 次 → 锁定 15 分钟
//   - 锁定期间任何登录尝试（无论密码对错）直接 429
//   - 登录成功时重置该 key 的计数
//   - 后端重启即清空（够用，暴力破解防得住）
package admin

import (
	"fmt"
	"sync"
	"time"
)

const (
	maxLoginFailures    = 5
	loginLockDuration  = 15 * time.Minute
	loginFailResetTime = 30 * time.Minute // 30 分钟无新失败，计数自动衰减
)

type loginFailEntry struct {
	failures   int
	lockedUntil time.Time
	lastSeen   time.Time
}

var (
	loginFailStore   = make(map[string]*loginFailEntry)
	loginFailStoreMu sync.Mutex
)

func loginKey(ip, username string) string {
	return ip + "|" + username
}

// isLocked — 返回 (是否锁定, 剩余秒数)
func isLocked(key string) (bool, int) {
	loginFailStoreMu.Lock()
	defer loginFailStoreMu.Unlock()
	e, ok := loginFailStore[key]
	if !ok {
		return false, 0
	}
	// 自动清理过期项
	if time.Now().After(e.lockedUntil) && time.Now().Sub(e.lockedUntil) > loginLockDuration {
		// 锁定已过期 → 清掉
		delete(loginFailStore, key)
		return false, 0
	}
	if time.Now().Before(e.lockedUntil) {
		return true, int(e.lockedUntil.Sub(time.Now()).Seconds())
	}
	return false, 0
}

// recordFailure — 记一次失败，返回 (是否刚被锁, 剩余秒数)
func recordFailure(key string) (bool, int) {
	loginFailStoreMu.Lock()
	defer loginFailStoreMu.Unlock()
	e, ok := loginFailStore[key]
	if !ok {
		e = &loginFailEntry{}
		loginFailStore[key] = e
	}
	// 超过衰减窗口，重新计数
	if time.Since(e.lastSeen) > loginFailResetTime {
		e.failures = 0
	}
	e.failures++
	e.lastSeen = time.Now()

	if e.failures >= maxLoginFailures {
		e.lockedUntil = time.Now().Add(loginLockDuration)
		return true, int(loginLockDuration.Seconds())
	}
	return false, 0
}

// resetFailures — 登录成功后清掉
func resetFailures(key string) {
	loginFailStoreMu.Lock()
	defer loginFailStoreMu.Unlock()
	delete(loginFailStore, key)
}

func (e *loginFailEntry) String() string {
	return fmt.Sprintf("failures=%d lockedUntil=%v", e.failures, e.lockedUntil)
}
