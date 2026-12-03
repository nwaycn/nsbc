package tenant

import (
	"regexp"
	"sync"
)

// LineGroupConfig 线路组配置 —— 给 linegroup 包用的结构。
//
// 用途：把 nsbc route group 映射到 AI Agent 侧的线路组，并在 AI Agent 侧做
// 并发硬控、trunk 权重分配。
type LineGroupConfig struct {
	RouteGroupName  string         `yaml:"route_group_name"`  // 映射 nsbc route group 名
	ConcurrentLimit int            `yaml:"concurrent_limit"`  // AI Agent 侧硬控并发上限
	Trunks          []TrunkBinding `yaml:"trunks"`
}

// TrunkBinding trunk 与线路组的绑定关系
type TrunkBinding struct {
	TrunkName     string  `yaml:"trunk_name"`      // 对应 nsbc trunks.name
	DesiredShare  float64 `yaml:"desired_share"`  // 期望占比（0.0 ~ 1.0）
	MaxConcurrent int     `yaml:"max_concurrent"` // 对应 trunk.max_channels
}

// CarrierRoute 运营商路由规则
//
// Pattern 是正则表达式，用于匹配被叫号或主叫号前缀。
// LineGroup 指定匹配后走哪个线路组。
type CarrierRoute struct {
	Name      string `yaml:"name"`
	Pattern   string `yaml:"pattern"` // regex
	LineGroup string `yaml:"line_group"`

	// 运行时编译缓存（Parse 后填充）
	reOnce sync.Once
	re     *regexp.Regexp
	reErr  error
}

// Parse 编译正则表达式。首次调用时编译并缓存，后续调用直接返回缓存结果。
func (r *CarrierRoute) Parse() error {
	r.reOnce.Do(func() {
		r.re, r.reErr = regexp.Compile(r.Pattern)
	})
	return r.reErr
}

// Match 检查输入是否匹配 Pattern。未编译时会自动 Parse。
func (r *CarrierRoute) Match(input string) (bool, error) {
	if err := r.Parse(); err != nil {
		return false, err
	}
	return r.re.MatchString(input), nil
}
