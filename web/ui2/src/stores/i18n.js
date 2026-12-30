import { ref, watch } from 'vue';
import { defineStore, storeToRefs } from 'pinia';
import zh from '@/locales/zh.js';
import en from '@/locales/en.js';
import { pinia } from './pinia.js';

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

// 纯函数：按语言取值，缺 key 回落 key 本身。
// 单独拆出来是为了让 store 内部的 watch 不必回头再取一次 store（避免自调用）。
function translate(lang, key) {
  const d = dict[lang];
  if (d && Object.prototype.hasOwnProperty.call(d, key)) return d[key];
  return key;
}

export const useI18nStore = defineStore('i18n', () => {
  const lang = ref(detectLang());

  // 标签页标题随语言更新（对齐旧版 i18n.js:22 的 document.title = window.t('NSBC Management Console)）
  watch(() => lang.value, (l) => {
    document.title = translate(l, 'NSBC Management Console');
  }, { immediate: true });

  function setLang(next) {
    if (next !== 'zh' && next !== 'en') return;
    lang.value = next;
    try { localStorage.setItem('nsbc_lang', next); } catch (e) {}
    document.documentElement.lang = next === 'zh' ? 'zh-CN' : 'en';
  }

  return { lang, setLang };
});

// ===== 兼容层：保持既有模块级导出面（40+ 处调用点零改动）=====
let _store = null;
function i18nStore() {
  if (!_store) _store = useI18nStore(pinia);
  return _store;
}

export function t(key) {
  return translate(i18nStore().lang, key);
}

/**
 * 带占位符的翻译：key 写成整句（如 `Node "{node}" choice {key} has no submenu`），
 * vars 按 `{name}` 逐个替换。用于所有原本靠字符串拼接的提示语——
 * 拼接会让中文语序错乱，必须整句进词典。
 */
export function tpl(key, vars) {
  let s = translate(i18nStore().lang, key);
  if (vars) {
    for (const k of Object.keys(vars)) {
      s = s.split('{' + k + '}').join(String(vars[k] ?? ''));
    }
  }
  return s;
}

export function getLang() {
  return i18nStore().lang;
}

export function setLang(lang) {
  i18nStore().setLang(lang);
}

export function useI18n() {
  const { lang } = storeToRefs(i18nStore());
  return {
    // state 保持旧形态：state.lang 直接是字符串（不是 ref 对象）。
    state: { get lang() { return lang.value; } },
    t,
    getLang,
    setLang,
  };
}
