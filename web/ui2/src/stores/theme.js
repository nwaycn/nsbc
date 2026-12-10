import { ref, computed } from 'vue';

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

const themeMode = ref(readMode());
const isDark = ref(resolveDark(themeMode.value));

export function setTheme(mode) {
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

export function useTheme() {
  return { themeMode, isDark: computed(() => isDark.value), setTheme };
}
