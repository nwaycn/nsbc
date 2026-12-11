// ===== 首次启动 / 初始化状态 =====
// 1:1 对齐旧版 web/static/js/app-core.js 的 setup 状态机：
//   GET /setup/status → { required, sqlite_path, version }
//     - required=true  ：服务端处于初始化模式（旧会话作废，强制回 /setup）
//     - required=false ：正常模式（main.rs 显式返回 false，用于重启后自动刷新判断）
//   POST /setup       → { ok, backend, admin_user, admin_password, restart }

import { ref } from 'vue';

export const setupRequired = ref(false);
export const setupChecked = ref(false);
export const setupSqlitePath = ref('');
export const setupVersion = ref('');

// 旧版 loadSetupStatus()：服务端处于初始化模式时清掉本地会话。
export async function loadSetupStatus() {
  try {
    const res = await fetch('/setup/status', { cache: 'no-store' });
    const data = await res.json().catch(() => null);
    setupRequired.value = !!(data && data.required);
    setupSqlitePath.value = (data && data.sqlite_path) || '';
    setupVersion.value = (data && data.version) || '';
    if (setupRequired.value) {
      try {
        localStorage.removeItem('nsbc_token');
        localStorage.removeItem('nsbc_refresh_token');
        localStorage.removeItem('nsbc_user');
        localStorage.removeItem('nsbc_role');
      } catch (e) { /* ignore */ }
    }
  } catch (e) {
    setupRequired.value = false;  // 旧版本无该端点 → 正常登录模式
  } finally {
    setupChecked.value = true;
  }
  return setupRequired.value;
}

// 旧版 waitSetupRestart()：轮询 /setup/status，直到正常模式（required=false）出现再刷新页面。
export async function waitSetupRestart(onTimeout) {
  for (let i = 0; i < 45; i++) {
    await new Promise((r) => setTimeout(r, 1000));
    try {
      const res = await fetch('/setup/status', { cache: 'no-store' });
      const data = await res.json().catch(() => null);
      if (res.ok && data && data.required === false) { location.reload(); return true; }
    } catch (e) { /* 重启窗口内连接被拒，继续等 */ }
  }
  if (onTimeout) onTimeout();
  return false;
}

// 向导生成的一次性管理员密码：暂存 sessionStorage，正常模式下预填登录框
//（只在本标签页有效，旧版同样如此）。
export function stashSetupPassword(pw) {
  if (!pw) return;
  try { sessionStorage.setItem('nsbc_setup_pw', pw); } catch (e) { /* ignore */ }
}

export function takeStashedSetupPassword() {
  try {
    const sp = sessionStorage.getItem('nsbc_setup_pw');
    if (sp) sessionStorage.removeItem('nsbc_setup_pw');
    return sp || '';
  } catch (e) { return ''; }
}
