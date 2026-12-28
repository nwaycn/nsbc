// Package nsbc — 转人工目标归一化（对齐 C 侧 ai_request_transfer 的 dest 编码规则）
//
// C 侧 src/mod/ai_dialog/ai_dialog.c:1609 `ai_request_transfer` 只认三类 dest：
//
//	queue:<队列名>                 → 按队列策略挑一个可振铃座席直转
//	含 sip: / 含 @ 的 SIP URI      → 原样 REFER
//	其它（纯分机号 / extension:x） → 补 <user>@<本呼叫 realm>
//
// 并明确拒绝 trunk: / gateway: / route: / ivr: / hangup，长度上限 256 字节，
// 且只放行可打印 ASCII（0x21..0x7e，不含空格）。
// 平台侧（话术节点、LLM 关键词兜底、AI Backend 默认目标）都必须先过这里，
// 避免 "sales_team" 这种不存在的名字被当成同名分机静默 REFER 出去。
package nsbc

import (
	"fmt"
	"regexp"
	"strings"
)

// 分机号 / 队列名白名单：与 dialplan app 名、C 侧 dest 字符集保持一致。
var destNameRe = regexp.MustCompile(`^[A-Za-z0-9._-]{1,64}$`)

// 需要内部改目标能力（C 侧未实现）的前缀，一律本地提前拒绝。
var rejectedDestPrefixes = []string{"trunk:", "gateway:", "route:", "ivr:", "hangup"}

// 转人工目标类型
const (
	TransferKindExtension = "extension" // 分机
	TransferKindGroup     = "group"     // 座席组（NSBC 分机队列）
	TransferKindManual    = "manual"    // 手工 SIP URI
)

// IsSeatGroupAction 判定节点动作是否「转座席组」（seat_group 为历史值，按组处理）
func IsSeatGroupAction(actionType string) bool {
	return actionType == "seat_group"
}

// ResolveTransferDest 把平台侧配置归一化成 C 侧 ai-request-transfer 的 dest。
//
//	kind     : extension / group / manual，空串按 dest 内容自动判别
//	dest     : 节点动作里的 dest（queue:sales_team / 1001 / sip:a@b）
//	fallback : 兜底目标（AI Backend 的 transfer_dest），dest 为空时使用
//
// 返回 error 表示配置非法：调用方应播兜底话术，不要把非法 dest 发下去。
func ResolveTransferDest(kind, dest, fallback string) (string, error) {
	kind = strings.ToLower(strings.TrimSpace(kind))
	dest = strings.TrimSpace(dest)
	if dest == "" {
		dest = strings.TrimSpace(fallback)
		if dest == "" {
			return "", fmt.Errorf("转人工目标为空，且未配置默认转接目标（ai_backends.transfer_dest）")
		}
		// 默认目标按内容自动判别（它可能是 queue:xxx 也可能是分机号）
		kind = ""
	}

	for _, p := range rejectedDestPrefixes {
		if strings.HasPrefix(dest, p) {
			return "", fmt.Errorf("转人工目标 %q 不受支持（C 侧只支持分机 / queue:<队列名> / SIP URI）", dest)
		}
	}

	if kind == "" {
		switch {
		case strings.HasPrefix(dest, "queue:"):
			kind = TransferKindGroup
		case strings.HasPrefix(dest, "extension:"):
			kind = TransferKindExtension
		case strings.Contains(dest, "sip:") || strings.Contains(dest, "@"):
			kind = TransferKindManual
		default:
			kind = TransferKindExtension
		}
	}

	switch kind {
	case TransferKindGroup:
		name := strings.TrimPrefix(dest, "queue:")
		if !destNameRe.MatchString(name) {
			return "", fmt.Errorf("座席组名 %q 非法（只允许字母/数字/._-，≤64）", name)
		}
		return "queue:" + name, nil

	case TransferKindManual:
		if len(dest) > 256 {
			return "", fmt.Errorf("转接目标过长（>256 字节）")
		}
		for i := 0; i < len(dest); i++ {
			if dest[i] < 0x21 || dest[i] > 0x7e {
				return "", fmt.Errorf("转接目标含非法字符（只允许可打印 ASCII，且不含空格）")
			}
		}
		if !strings.Contains(dest, "sip:") && !strings.Contains(dest, "@") {
			return "", fmt.Errorf("手工目标 %q 不是合法 SIP URI", dest)
		}
		return dest, nil

	default: // extension
		num := strings.TrimPrefix(dest, "extension:")
		if !destNameRe.MatchString(num) {
			return "", fmt.Errorf("分机号 %q 非法（只允许字母/数字/._-，≤64）", num)
		}
		return num, nil
	}
}

// ParseTransferDest 反向解析一个已归一化的 dest（体检报告 / 前端回显用）
//
//	queue:sales_team → ("group", "sales_team")
//	1001             → ("extension", "1001")
//	sip:a@b          → ("manual", "sip:a@b")
func ParseTransferDest(dest string) (kind, name string) {
	d := strings.TrimSpace(dest)
	switch {
	case strings.HasPrefix(d, "queue:"):
		return TransferKindGroup, strings.TrimPrefix(d, "queue:")
	case strings.HasPrefix(d, "extension:"):
		return TransferKindExtension, strings.TrimPrefix(d, "extension:")
	case strings.Contains(d, "sip:") || strings.Contains(d, "@"):
		return TransferKindManual, d
	default:
		return TransferKindExtension, d
	}
}
