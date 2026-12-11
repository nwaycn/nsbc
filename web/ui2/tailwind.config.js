// 与旧版 index.html 的 Tailwind Play CDN 配置保持一致（blue=Linear 紫 accent，slate/gray=中性灰）
//
// 本文件必须与旧版 web/static/index.html 的 window.tailwind.config 逐项对齐 ——
// 旧版靠 Play CDN 在运行时注入 Tailwind，theme 配错不会报错、只会「看着不一样」，
// 所以任何一项漏配都会静默回落到 Tailwind 默认值（例：amber-500 默认 #F59E0B，旧版是 #E0A500）。
// 对账脚本：.local/audit-style-parity.mjs（① Tailwind theme token 逐项比对）
export default {
  content: ['./index.html', './src/**/*.{vue,js}'],
  darkMode: ['selector', '[data-theme="dark"]'],
  // Tailwind v3 会 tree-shake @layer components 里「类名未出现在扫描内容中」的规则。
  // 扫描范围是 index.html + src/**/*.{vue,js}（不含 src/styles/*.css），
  // 而 Element Plus 的运行时类名（el-input__wrapper / el-button--primary …）只存在于
  // 运行时 DOM，源码里只写了 <el-input> / <el-button> ⇒ 这些皮肤规则会被整条丢掉。
  // safelist 把它们钉住，否则「旧版 Element Plus 皮肤」这一层在 ui2 里等于没移植。
  safelist: [
    'el-input__wrapper',
    'el-input__wrapper.is-focus',
    'el-button',
    'el-button--primary',
    'el-table',
    'el-table__cell',
    'el-tag',
  ],
  theme: {
    extend: {
      colors: {
        blue: { 50:'#EEF1FF',100:'#DDE2FF',200:'#BEC7FF',300:'#9FADFF',400:'#7F92F2',500:'#6E7CE5',600:'#5E6AD2',700:'#4F5BD0',800:'#404CAD',900:'#323B8A' },
        slate: { 50:'#FAFAFA',100:'#F5F5F5',200:'#E5E5E5',300:'#D4D4D4',400:'#A3A3A3',500:'#737373',600:'#525252',700:'#404040',800:'#262626',900:'#0F0F10' },
        gray:  { 50:'#FAFAFA',100:'#F5F5F5',200:'#E5E5E5',300:'#D4D4D4',400:'#A3A3A3',500:'#737373',600:'#525252',700:'#404040',800:'#262626',900:'#0F0F10' },
        // ↓ 以下四组 Linear 语义色旧版有、ui2 之前漏了 —— 漏了会静默回落到 Tailwind 默认色
        amber:   { 50:'#FEF3C7',100:'#FDE68A',200:'#FCD34D',300:'#FBBF24',400:'#F59E0B',500:'#E0A500',600:'#D97706',700:'#B45309',800:'#92400E',900:'#78350F' },
        orange:  { 50:'#FEF1F2',100:'#FEE3E5',200:'#FEC6C9',300:'#FE9AA0',400:'#FC5C65',500:'#E5484D',600:'#D13D42',700:'#B33338',800:'#962C30',900:'#7D2629' },
        emerald: { 50:'#DBF3E8',100:'#B6E6D1',200:'#8BD5B5',300:'#5EC196',400:'#2FA674',500:'#007A53',600:'#006444',700:'#005037',800:'#003E2B',900:'#002E20' },
        green:   { 50:'#DBF3E8',100:'#B6E6D1',200:'#8BD5B5',300:'#5EC196',400:'#2FA674',500:'#007A53',600:'#006444',700:'#005037',800:'#003E2B',900:'#002E20' },
      },
      // 旧版 fontFamily.sans / .mono（ui2 之前没配 ⇒ font-mono 用的是 Tailwind 默认等宽栈，
      // 与旧版的 JetBrains Mono 不是同一套字体）
      fontFamily: {
        sans: ['Inter', '-apple-system', 'BlinkMacSystemFont', 'Segoe UI', 'PingFang SC', 'Microsoft YaHei', 'sans-serif'],
        mono: ['JetBrains Mono', 'SF Mono', 'Menlo', 'Consolas', 'monospace'],
      },
      // 旧版 borderRadius.DEFAULT = 12px —— 裸 `rounded` 类（ui2 用了 136 处）随之变 12px
      borderRadius: { DEFAULT: '12px' },
      boxShadow: {
        card: '0 1px 2px rgba(0,0,0,0.04), 0 1px 1px rgba(0,0,0,0.03)',
        pop:  '0 8px 24px rgba(0,0,0,0.08), 0 2px 6px rgba(0,0,0,0.04)',
      },
    },
  },
  plugins: [],
};
