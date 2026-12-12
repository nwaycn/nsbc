// 实时面板格式化辅助 —— 1:1 对应旧版 web/static/js/pages-live.js 顶部的全局函数
// （fmtTime / fmtClock / fmtDuration / fmtMos / fmtLoss / stateBadge），
// 以及 registrations-live 内部的 fmtDur / renewClass。

import { t } from '@/stores/i18n.js';

const pad = (n) => String(n).padStart(2, '0');

// epoch ms → "YYYY-MM-DD HH:mm:ss"
export function fmtTime(ms) {
  if (!ms) return '-';
  const d = new Date(ms);
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
}

// epoch ms → "HH:mm:ss"
export function fmtClock(ms) {
  if (!ms) return '-';
  const d = new Date(ms);
  return `${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
}

// epoch ms → "1h2m3s"
export function fmtDuration(ms) {
  if (!ms || ms < 0) return '0s';
  const s = Math.floor(ms / 1000);
  if (s < 60) return `${s}s`;
  const m = Math.floor(s / 60);
  const sec = s % 60;
  if (m < 60) return `${m}m${sec}s`;
  const h = Math.floor(m / 60);
  const min = m % 60;
  return `${h}h${min}m${sec}s`;
}

// 秒 → "1h2m"（注册剩余时间口径）
export function fmtDur(sec) {
  if (sec == null) return '-';
  sec = Math.max(0, sec);
  if (sec < 60) return sec + 's';
  if (sec < 3600) return Math.floor(sec / 60) + 'm' + (sec % 60 ? (sec % 60) + 's' : '');
  const h = Math.floor(sec / 3600);
  const m = Math.floor((sec % 3600) / 60);
  return h + 'h' + (m ? m + 'm' : '');
}

// 注册剩余时间颜色
export function renewClass(sec) {
  if (sec == null || sec < 0) return 'text-yellow-600 font-medium';
  if (sec < 60) return 'text-red-600 font-medium';
  return 'text-gray-600';
}

// MOS×1000 → "3.62"
export function fmtMos(v) {
  if (v == null || v < 0) return '-';
  return (v / 1000).toFixed(2);
}

// 丢包率 %（0 是有效值，仅 null 显示 '-'）
export function fmtLoss(v) {
  if (v == null) return '-';
  return v + '%';
}

// HTML 转义 —— 供「拼 HTML 字符串再交给 v-html」的格式化函数使用。
// LivePanel 的表格单元格是 v-html（components/LivePanel.vue:43），
// 所以任何来自服务端/内核的原值拼进 HTML 前都必须先转义。
export function escapeHtml(s) {
  return String(s)
    .replace(/&/g, '&amp;')
    .replace(/</g, '&lt;')
    .replace(/>/g, '&gt;')
    .replace(/"/g, '&quot;')
    .replace(/'/g, '&#39;');
}

// Status 字符串 → 带颜色徽章 HTML。
// 覆盖 C 侧 LEG_* 状态名 + hold/unhold 自定义值：
//   calling / ringing / early / confirmed / active / held / terminated / failed / ended
export function stateBadge(v) {
  if (!v) return '<span class="text-gray-400">-</span>';
  const s = String(v).toLowerCase();
  const map = {
    calling: ['bg-blue-100 text-blue-700', '💬 ' + t('Calling')],
    ringing: ['bg-yellow-100 text-yellow-700', '🔔 ' + t('Ringing')],
    early: ['bg-amber-100 text-amber-700', '📢 ' + t('Early')],
    confirmed: ['bg-green-100 text-green-700', '✅ ' + t('Confirmed')],
    active: ['bg-green-100 text-green-700', '✅ ' + t('Active')],
    held: ['bg-purple-100 text-purple-700', '⏸ ' + t('Held')],
    terminated: ['bg-red-100 text-red-700', '❌ ' + t('Terminated')],
    failed: ['bg-red-100 text-red-700', '❌ ' + t('Failed')],
    ended: ['bg-gray-100 text-gray-600', '⏹ ' + t('Ended')],
  };
  // ★ 未命中的回退分支会把服务端原值拼进 HTML，而这个 HTML 会被 v-html 渲染
  //   ⇒ 原值里带 <img onerror=...> 之类就是 DOM 注入。必须转义。
  const [cls, label] = map[s] || ['bg-gray-100 text-gray-600', escapeHtml(v)];
  return `<span class="inline-block px-2 py-0.5 rounded text-xs font-medium ${cls}">${label}</span>`;
}

// ISO8601 字符串 → 人类可读时间
export function fmtIso(s) {
  if (!s) return '-';
  const d = new Date(s);
  if (isNaN(d.getTime())) return '-';
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
}

// ISO8601 字符串 → epoch ms
export function isoMs(s) {
  if (!s) return 0;
  const d = new Date(s);
  return isNaN(d.getTime()) ? 0 : d.getTime();
}

// 判断是否为「Core（nsbcd）未连接/未启动」类错误：
// 这类错误属于系统级，面板应静默（保留空/上次数据）+ console.warn，不渲染红色报错，
// 避免 Core offline 时多个轮询组件每 5s 各自刷一条弹错。
export function isCoreOfflineError(msg) {
  if (!msg) return false;
  const m = String(msg).toLowerCase();
  return m.includes('bad gateway') || m.includes('core') || m.includes('unavailable')
    || m.includes('timeout') || m.includes('connect') || m.includes('no such file');
}
