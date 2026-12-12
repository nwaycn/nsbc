import { createApp } from 'vue';
import ElementPlus from 'element-plus';
import * as ElementPlusIconsVue from '@element-plus/icons-vue';
import 'element-plus/dist/index.css';
import '@/styles/main.css';

import App from './App.vue';
import router from './router/index.js';
import { pinia } from './stores/pinia.js';
import { t, getLang, setLang } from './stores/i18n.js';
import { startSessionStream } from './utils/sse.js';

// ===== 入口地址归一化（必须在 router 挂载前跑）=====
// ui2 现在是 history 模式，干净地址形如 /ui2/realtime。
// 历史发过的两类旧链接要继续能用：
//   ① /ui2/index.html#/realtime  → /ui2/realtime
//   ② /ui2/index.html            → /ui2/（由路由的 '/' → '/realtime' 兜底）
// 旧版 UI 的「新版 UI」入口走 ?ui=v2，同一段 hash 逻辑在旧版 index.html 里。
(function normalizeEntryUrl() {
  const BASE = '/ui2/';
  const toUrl = (route) => BASE + String(route || '').replace(/^\/+/, '');
  const path = location.pathname;
  const hash = location.hash || '';
  const hashRoute = hash.charAt(0) === '#' && hash.length > 1 ? hash.slice(1) : '';

  let target = null;
  if (path === BASE + 'index.html' || path === BASE || path === BASE.slice(0, -1)) {
    target = toUrl(hashRoute);
  } else if (hashRoute && hashRoute.charAt(0) === '/') {
    // 干净地址上还挂着旧 hash（/ui2/realtime#/tenants）⇒ 以 hash 里的路由为准
    target = toUrl(hashRoute);
  }
  // 必须比对目标与当前路径是否相同：location.replace 到同一路径会触发整页重载，
  // 而这段代码在每次加载时都会跑 ⇒ 相同即不跳，否则 /ui2/ 会陷入「重载→重载」死循环，
  // Vue 根本来不及挂载（实测：/ui2/ 白屏，app 容器为空）。
  if (target && target !== path) location.replace(target);
})();

const app = createApp(App);

// Pinia：6 个 store（auth / i18n / setup / sidebar / tenant / theme）都挂在它上面。
// 必须在 app.mount() 之前 app.use(pinia)（否则组件里的 useStore() 拿不到 pinia），
// 放在最前面也让 router 的 beforeEach（首次导航就会跑）能拿到 store。
app.use(pinia);

app.use(ElementPlus);
for (const [key, component] of Object.entries(ElementPlusIconsVue)) {
  app.component(key, component);
}

// 模板里直接用 t() / getLang() / setLang()
app.config.globalProperties.t = t;
app.config.globalProperties.getLang = getLang;
app.config.globalProperties.setLang = setLang;

// 跳登录页：history 模式下 location.hash 不会触发路由跳转，
// 登出（stores/auth.js）与 401 强制登出（api/client.js）统一派发这个事件，
// 由这里（router 已就位）执行 router.push。
window.addEventListener('nsbc-goto-login', () => {
  if (router.currentRoute.value.path !== '/login') router.push('/login');
});

document.documentElement.lang = getLang() === 'zh' ? 'zh-CN' : 'en';
app.use(router);
app.mount('#app');

// SESSION 实时推送消费者（/calls/stream SSE → nsbc-refresh → live 面板即时刷新）
// 1:1 对齐旧版 app-core.js 里的 SSE 消费者；轮询兜底仍在各面板内。
startSessionStream();
