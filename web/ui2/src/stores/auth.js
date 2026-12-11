import { reactive, computed } from 'vue';
import API from '@/api/client.js';
import StepUp from '@/api/stepup.js';

const state = reactive({
  token: localStorage.getItem('nsbc_token') || null,
  user: localStorage.getItem('nsbc_user') || '',
  role: localStorage.getItem('nsbc_role') || '',
  loading: false,
  error: null,
});

export const isAuthed = computed(() => !!state.token);

// ===== 会话态同步 =====
// 旧版把 auth 对象挂到 window.__auth（app-core.js:1427），API 的 401 处理器直接改它：
//   app-core.js:204  续期成功后 window.__auth.token = 新 token
//   app-core.js:225  强制登出时 window.__auth.token/user/role = null
// 旧版 index.html:465 用 `!auth.token` 决定「整页换成独立登录卡」还是「渲染顶栏+侧栏外壳」，
// 所以内存态必须跟着 localStorage 一起清，否则登录页会渲染在仍可见的业务外壳里。
// ui2 的 auth 在模块作用域（不能被 api/client.js 反向 import：会形成循环依赖），
// 因此沿用 client.js 已有的 CustomEvent 通道做同步。
export function clearSession() {
  state.token = null;
  state.user = '';
  state.role = '';
}

if (typeof window !== 'undefined') {
  // 401 强制登出（api/client.js 的 _forceLogout）⇒ 清内存态
  window.addEventListener('nsbc-force-logout', () => {
    clearSession();
  });
  // 401 续期成功 ⇒ 换上新 token（否则 state.token 一直是那个已过期的旧 token）
  window.addEventListener('nsbc-token-refreshed', (e) => {
    if (e && e.detail) state.token = e.detail;
  });
}

export function useAuth() {
  async function login(username, password, captcha) {
    state.loading = true;
    state.error = null;
    try {
      const body = { username, password };
      if (captcha && captcha.captcha_id && captcha.captcha_code) {
        body.captcha_id = captcha.captcha_id;
        body.captcha_code = captcha.captcha_code;
      }
      const r = await API.post('/auth/login', body);
      StepUp.clear();
      state.token = r.access_token;
      state.user = username;
      state.role = r.role || 'admin';
      localStorage.setItem('nsbc_token', r.access_token);
      localStorage.setItem('nsbc_user', state.user);
      localStorage.setItem('nsbc_role', state.role);
      if (r.refresh_token) localStorage.setItem('nsbc_refresh_token', r.refresh_token);
      return true;
    } catch (e) {
      state.error = e.message;
      throw e;
    } finally {
      state.loading = false;
    }
  }

  function logout() {
    StepUp.clear();
    // 侧边栏的收缩态/分组展开态是本 UI 的界面偏好，登出不该把它一起清掉
    // （localStorage.clear() 会连同 nsbc_lang / nsbc_theme 一起清，这里只保住自己的两份）。
    const uiPrefs = {
      nsbc_sidebar_collapsed: localStorage.getItem('nsbc_sidebar_collapsed'),
      nsbc_sidebar_groups: localStorage.getItem('nsbc_sidebar_groups'),
    };
    localStorage.clear();
    for (const [k, v] of Object.entries(uiPrefs)) {
      if (v !== null) localStorage.setItem(k, v);
    }
    clearSession();
    // 主动登出也要掐掉 SSE 长连接（utils/sse.js 监听这个事件）。
    // 之前只有 401 强制登出路径会派发，正常登出时 SSE 仍带着旧 token 存活。
    window.dispatchEvent(new CustomEvent('nsbc-force-logout'));
    // history 模式下不能用 location.hash —— 它只改 hash 不改路径，router 不会跳。
    // 统一走 CustomEvent，由 main.js（router 在手边）执行 router.push。
    window.dispatchEvent(new CustomEvent('nsbc-goto-login'));
  }

  return { state, isAuthed, login, logout };
}
