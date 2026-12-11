import { reactive, watch } from 'vue';
import zh from '@/locales/zh.js';
import en from '@/locales/en.js';

// key = 英文原文（字符串 ID），value = 该语言的显示文本。
// 两个词典都是 ui2 自己的，与旧版 web/static/js/lang-zh.js 各自独立维护；
// 缺 key 时回落 key 本身（英文原文），与旧版 window.t 的行为一致。
const dict = { zh, en };

// 语言判定与旧版 web/static/index.html:148-154 一致：
//   localStorage 里的手动选择优先，否则跟随浏览器语言（以 zh 开头即中文）。
// 少了「跟随浏览器」这一段会导致首次访问时 ui2 恒为英文，而旧版按浏览器语言显示中文。
function detectLang() {
  let saved = null;
  try { saved = localStorage.getItem('nsbc_lang'); } catch (e) {}
  if (saved === 'zh' || saved === 'en') return saved;
  return (navigator.language || '').indexOf('zh') === 0 ? 'zh' : 'en';
}

const state = reactive({
  lang: detectLang(),
});

// 标签页标题随语言更新（对齐旧版 i18n.js:22 的 document.title = window.t('NSBC Management Console)）
watch(() => state.lang, () => {
  document.title = t('NSBC Management Console');
}, { immediate: true });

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
