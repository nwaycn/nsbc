import { ref, computed } from 'vue';
import { defineStore, storeToRefs } from 'pinia';
import { pinia } from './pinia.js';

// 主题三态：system / light / dark —— system 跟随 prefers-color-scheme 实时切换
const THEME_KEY = 'nsbc_theme';
const MODES = ['system', 'light', 'dark'];

function readMode() {
  const v = localStorage.getItem(THEME_KEY);
  return MODES.includes(v) ? v : 'system';
}
function prefersDark() {
  try { return !!(window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches); }
  catch (e) { return false; }
}
function resolveDark(mode) {
  if (mode === 'dark') return true;
  if (mode === 'light') return false;
  return prefersDark();
}
function paint(mode) {
  if (resolveDark(mode)) document.documentElement.dataset.theme = 'dark';
  else document.documentElement.removeAttribute('data-theme');
}

export const useThemeStore = defineStore('theme', () => {
  const themeMode = ref(readMode());
  const isDark = ref(resolveDark(themeMode.value));

  function setTheme(mode) {
    if (!MODES.includes(mode)) return;
    themeMode.value = mode;
    isDark.value = resolveDark(mode);
    try { localStorage.setItem(THEME_KEY, mode); } catch (e) {}
    paint(mode);
  }

  // system 模式下系统主题变化实时跟随
  if (window.matchMedia) {
    const mq = window.matchMedia('(prefers-color-scheme: dark)');
    const onChange = () => {
      if (themeMode.value !== 'system') return;
      isDark.value = resolveDark('system');
      paint('system');
    };
    if (mq.addEventListener) mq.addEventListener('change', onChange);
    else if (mq.addListener) mq.addListener(onChange);
  }

  return { themeMode, isDark, setTheme };
});

// ===== 兼容层：保持既有模块级导出面 =====
let _store = null;
function themeStore() {
  if (!_store) _store = useThemeStore(pinia);
  return _store;
}

export function setTheme(mode) {
  themeStore().setTheme(mode);
}

export function useTheme() {
  const store = themeStore();
  const { themeMode, isDark } = storeToRefs(store);
  return {
    // themeMode / isDark 保持 ref 形态：
    //   AppTopBar 模板用 `themeMode === 'system'`（编译为 _unref(themeMode)），
    //   脚本里用 `themeMode.value` —— 两者都要求它是一个真正的 ref。
    themeMode,
    isDark,
    setTheme: store.setTheme,
  };
}
