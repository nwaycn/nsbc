import { ref, computed } from 'vue';
import { defineStore, storeToRefs } from 'pinia';
import API from '@/api/client.js';
import StepUp from '@/api/stepup.js';
import { pinia } from './pinia.js';

// ===== 会话态（Pinia store）=====
// 旧版把 auth 对象挂到 window.__auth（app-core.js:1427），API 的 401 处理器直接改它：
//   app-core.js:204  续期成功后 window.__auth.token = 新 token
//   app-core.js:225  强制登出时 window.__auth.token/user/role = null
// 旧版 index.html:465 用 `!auth.token` 决定「整页换成独立登录卡」还是「渲染顶栏+侧栏外壳」，
// 所以内存态必须跟着 localStorage 一起清，否则登录页会渲染在仍可见的业务外壳里。
//
// ui2 现在用 Pinia store 承载会话态：api/client.js 的 401 强制登出**直接调用**
// 本 store 的 forceLogout() action，不再绕 CustomEvent。
// 注意：api/client.js 反向 import 本文件会形成循环依赖（auth.js 也要用 API），
// 所以 client.js 里的 store 调用必须放在函数体内 —— 模块求值期不触发。
export const useAuthStore = defineStore('auth', () => {
  const token = ref(localStorage.getItem('nsbc_token') || null);
  const user = ref(localStorage.getItem('nsbc_user') || '');
  const role = ref(localStorage.getItem('nsbc_role') || '');
  const loading = ref(false);
  const error = ref(null);

  const isAuthed = computed(() => !!token.value);

  function clearSession() {
    token.value = null;
    user.value = '';
    role.value = '';
  }

  // 401 静默续期成功后换上新 token（否则 token 一直是那个已过期的旧 token）。
  function setToken(tk) {
    token.value = tk;
  }

  async function login(username, password, captcha) {
    loading.value = true;
    error.value = null;
    try {
      const body = { username, password };
      if (captcha && captcha.captcha_id && captcha.captcha_code) {
        body.captcha_id = captcha.captcha_id;
        body.captcha_code = captcha.captcha_code;
      }
      const r = await API.post('/auth/login', body);
      StepUp.clear();
      token.value = r.access_token;
      user.value = username;
      role.value = r.role || 'admin';
      localStorage.setItem('nsbc_token', r.access_token);
      localStorage.setItem('nsbc_user', user.value);
      localStorage.setItem('nsbc_role', role.value);
      if (r.refresh_token) localStorage.setItem('nsbc_refresh_token', r.refresh_token);
      return true;
    } catch (e) {
      error.value = e.message;
      throw e;
    } finally {
      loading.value = false;
    }
  }

  // 结束会话的统一实现（正常登出与 401 强制登出共用）：
  //   清 localStorage（保住侧栏界面偏好）+ 清内存态 + 派发两个事件。
  function terminateSession() {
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

  function logout() {
    terminateSession();
  }

  // 401 强制登出：由 api/client.js 的 _forceLogout() 直接调用。
  // 旧版这里靠 client.js 派发 nsbc-force-logout、再由本文件的监听器清内存态；
  // 现在由 action 自己清，监听器保留作为幂等兜底。
  function forceLogout() {
    terminateSession();
  }

  return {
    token,
    user,
    role,
    loading,
    error,
    isAuthed,
    clearSession,
    setToken,
    login,
    logout,
    forceLogout,
  };
});

// ===== 兼容层：保持既有模块级导出面 =====
let _store = null;
function authStore() {
  if (!_store) _store = useAuthStore(pinia);
  return _store;
}

// 会话态同步（CustomEvent 通道）：nsbc-token-refreshed 由 api/client.js 的
// 静默续期派发；nsbc-force-logout 由登出路径派发（utils/sse.js 也监听它掐断长连接）。
if (typeof window !== 'undefined') {
  // 401 强制登出 ⇒ 清内存态
  window.addEventListener('nsbc-force-logout', () => {
    authStore().clearSession();
  });
  // 401 续期成功 ⇒ 换上新 token
  window.addEventListener('nsbc-token-refreshed', (e) => {
    if (e && e.detail) authStore().setToken(e.detail);
  });
}

export function clearSession() {
  authStore().clearSession();
}

export const isAuthed = computed(() => authStore().isAuthed);

export function useAuth() {
  const store = authStore();
  const { isAuthed: isAuthedRef } = storeToRefs(store);
  return {
    // state 保持旧形态：state.token / state.user / state.role 直接可读
    // （Pinia store 是 reactive，属性访问自动解包 ref）——
    // UserMenu.vue 的 `auth.user` / `auth.role`、Login.vue 的 `state: auth` 用法不变。
    state: store,
    // isAuthed 必须保持 ref 形态：
    //   App.vue 模板用 `!isAuthed`（编译为 _unref(isAuthed)），脚本里用 `isAuthed.value`。
    isAuthed: isAuthedRef,
    login: store.login,
    logout: store.logout,
  };
}
