import { reactive } from 'vue';
import zh from '@/locales/zh.js';

// key = 英文原文，value = 中文；缺 key 回落英文原文（与旧版 window.t 行为一致）
const dict = { zh, en: {} };

const state = reactive({
  lang: localStorage.getItem('nsbc_lang') === 'zh' ? 'zh' : 'en',
});

export function t(key) {
  const d = dict[state.lang];
  if (d && Object.prototype.hasOwnProperty.call(d, key)) return d[key];
  return key;
}

export function getLang() {
  return state.lang;
}

export function setLang(lang) {
  if (lang !== 'zh' && lang !== 'en') return;
  state.lang = lang;
  try { localStorage.setItem('nsbc_lang', lang); } catch (e) {}
  document.documentElement.lang = lang === 'zh' ? 'zh-CN' : 'en';
}

export function useI18n() {
  return { state, t, getLang, setLang };
}
