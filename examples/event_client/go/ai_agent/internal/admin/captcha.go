// Package admin — 图形验证码（数学算式）。
// 纯标准库实现：不引入外部依赖，生成 SVG 直接给前端 <img> 渲染。
//
// 流程：
//  1. GET /admin/v1/auth/captcha  → 后端生成算式 a op b = ?，把答案存入内存（captcha_id → answer，TTL 5 分钟）
//  2. 前端把 captcha_id + 用户输入的 code 随登录一起 POST
//  3. 后端校验：一次性消费（无论对错都删除），大小写不敏感
package admin

import (
	"fmt"
	"math/rand"
	"sync"
	"time"

	"github.com/gin-gonic/gin"
)

const (
	captchaTTL         = 5 * time.Minute
	captchaIDLen       = 16
	maxAttemptPerIPMin = 10 // 单 IP 每分钟最多请求验证码 10 次（防刷接口）
)

type captchaEntry struct {
	answer    string
	expiresAt time.Time
}

var (
	captchaStore   = make(map[string]*captchaEntry)
	captchaStoreMu sync.Mutex
)

// 简易请求级 IP 计数（防 captcha 接口被刷）
var ipCounter = struct {
	sync.Mutex
	m map[string][]time.Time
}{m: make(map[string][]time.Time)}

func clientIP(c *gin.Context) string {
	// X-Forwarded-For 第一段优先（反代后真实 IP）
	if xff := c.GetHeader("X-Forwarded-For"); xff != "" {
		for i := 0; i < len(xff); i++ {
			if xff[i] == ',' {
				return xff[:i]
			}
		}
		return xff
	}
	return c.ClientIP()
}

// allowCaptchaRequest — 单 IP 每分钟最多 maxAttemptPerIPMin 次
func allowCaptchaRequest(ip string) bool {
	ipCounter.Lock()
	defer ipCounter.Unlock()
	now := time.Now()
	cutoff := now.Add(-time.Minute)
	arr := ipCounter.m[ip][:0]
	for _, t := range ipCounter.m[ip] {
		if t.After(cutoff) {
			arr = append(arr, t)
		}
	}
	if len(arr) >= maxAttemptPerIPMin {
		ipCounter.m[ip] = arr
		return false
	}
	ipCounter.m[ip] = append(arr, now)
	return true
}

func newCaptchaID() string {
	b := make([]byte, captchaIDLen/2)
	_, _ = rand.Read(b)
	return fmt.Sprintf("%x", b)
}

// generateCaptcha — 生成数学算式 + SVG
// 返回 (captchaID, svgBody, answer)
func generateCaptcha() (string, string, string) {
	a := rand.Intn(9) + 1
	b := rand.Intn(9) + 1
	op := "+"
	ans := a + b
	if rand.Intn(2) == 1 {
		op = "-"
		if b > a {
			a, b = b, a
		}
		ans = a - b
	}
	id := newCaptchaID()
	answer := fmt.Sprintf("%d", ans)

	captchaStoreMu.Lock()
	// 顺便清过期项
	for k, v := range captchaStore {
		if time.Now().After(v.expiresAt) {
			delete(captchaStore, k)
		}
	}
	captchaStore[id] = &captchaEntry{answer: answer, expiresAt: time.Now().Add(captchaTTL)}
	captchaStoreMu.Unlock()

	// 生成带噪点的 SVG（宽 120 高 40）
	svg := buildCaptchaSVG(a, op, b)
	return id, svg, answer
}

// verifyCaptcha — 一次性消费（无论对错都删）
func verifyCaptcha(id, code string) bool {
	if id == "" || code == "" {
		return false
	}
	captchaStoreMu.Lock()
	defer captchaStoreMu.Unlock()
	e, ok := captchaStore[id]
	if !ok {
		return false
	}
	delete(captchaStore, id) // 一次性
	if time.Now().After(e.expiresAt) {
		return false
	}
	return e.answer == code
}

// buildCaptchaSVG — 生成验证码 SVG（含干扰线、噪点、随机旋转）
func buildCaptchaSVG(a int, op string, b int) string {
	// 4 个字符位置：a op b = ?
	text := fmt.Sprintf("%d %s %d = ?", a, op, b)
	// 简易噪点
	noise := ""
	rng := rand.New(rand.NewSource(time.Now().UnixNano()))
	for i := 0; i < 5; i++ {
		x1 := rng.Intn(120)
		y1 := rng.Intn(40)
		x2 := rng.Intn(120)
		y2 := rng.Intn(40)
		noise += fmt.Sprintf(`<line x1="%d" y1="%d" x2="%d" y2="%d" stroke="#cbd5e1" stroke-width="1"/>`, x1, y1, x2, y2)
	}
	return fmt.Sprintf(`<svg xmlns="http://www.w3.org/2000/svg" width="120" height="40" viewBox="0 0 120 40">
<rect width="120" height="40" fill="#f1f5f9"/>
%s
<text x="60" y="26" font-family="monospace" font-size="20" font-weight="bold" fill="#1e293b" text-anchor="middle">%s</text>
</svg>`, noise, text)
}
