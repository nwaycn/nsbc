import { createRouter, createWebHistory } from 'vue-router';
import { useAuth } from '@/stores/auth.js';
import { setupRequired, setupChecked, loadSetupStatus } from '@/stores/setup.js';

// History 路由（干净地址 /ui2/<route>，如 /ui2/realtime）。
// 早期版本用 hash 路由（/ui2/index.html#/realtime），因为 Rust 侧 static_files.rs
// 没有 SPA fallback，深链会 404。现在服务端已支持回落（static_files.rs 的
// ui2/ 分支 ⇒ /ui2/<route> 一律返回 ui2/index.html），故改用 history 模式。
// 旧 hash 链接由 main.js 的入口地址归一化在挂载前转成干净地址。
const routes = [
  { path: '/login', name: 'login', component: () => import('@/pages/Login.vue'), meta: { public: true } },
  { path: '/setup', name: 'setup', component: () => import('@/pages/Setup.vue'), meta: { public: true } },
  { path: '/', redirect: '/realtime' },
  { path: '/realtime', name: 'realtime', component: () => import('@/pages/Realtime.vue') },
  { path: '/channels', name: 'channels', component: () => import('@/pages/Channels.vue') },
  { path: '/cdrs', name: 'cdrs', component: () => import('@/pages/Cdrs.vue') },
  { path: '/finance-report', name: 'finance-report', component: () => import('@/pages/FinanceReport.vue') },
  { path: '/metrics', name: 'metrics', component: () => import('@/pages/Metrics.vue') },
  { path: '/registrations', name: 'registrations', component: () => import('@/pages/Registrations.vue') },
  { path: '/security-center', name: 'security-center', component: () => import('@/pages/SecurityCenter.vue') },
  { path: '/tenants', name: 'tenants', component: () => import('@/pages/Tenants.vue') },
  { path: '/extensions', name: 'extensions', component: () => import('@/pages/Extensions.vue') },
  { path: '/sip-profiles', name: 'sip-profiles', component: () => import('@/pages/SipProfiles.vue') },
  { path: '/config', name: 'config', component: () => import('@/pages/ConfigEditor.vue') },
  { path: '/gateways', name: 'gateways', component: () => import('@/pages/Gateways.vue') },
  { path: '/trunks', name: 'trunks', component: () => import('@/pages/Trunks.vue') },
  { path: '/routes', name: 'routes', component: () => import('@/pages/Routes.vue') },
  { path: '/dialplan-rules', name: 'dialplan-rules', component: () => import('@/pages/DialplanRules.vue') },
  { path: '/ai-backends', name: 'ai-backends', component: () => import('@/pages/AiBackends.vue') },
  { path: '/time-groups', name: 'time-groups', component: () => import('@/pages/TimeGroups.vue') },
  { path: '/queues', name: 'queues', component: () => import('@/pages/Queues.vue') },
  { path: '/queue-agents', name: 'queue-agents', component: () => import('@/pages/QueueAgents.vue') },
  { path: '/conferences', name: 'conferences', component: () => import('@/pages/Conferences.vue') },
  { path: '/ivr-menus', name: 'ivr-menus', component: () => import('@/pages/IvrMenus.vue') },
  { path: '/ha-groups', name: 'ha-groups', component: () => import('@/pages/HaGroups.vue') },
  { path: '/billing', name: 'billing', component: () => import('@/pages/Billing.vue') },
  // 费率 / 费率组全部在「账户管理」行内按钮维护（账户 → 费率组 → 明细），不再单独开页面
  { path: '/rates', redirect: '/balances' },
  { path: '/rate-plans', redirect: '/balances' },
  { path: '/balances', name: 'balances', component: () => import('@/pages/Balances.vue') },
  { path: '/transcode', name: 'transcode', component: () => import('@/pages/Transcode.vue') },
  { path: '/codecs', name: 'codecs', component: () => import('@/pages/Codecs.vue') },
  { path: '/webrtc', name: 'webrtc', component: () => import('@/pages/Webrtc.vue') },
  { path: '/ext/keys', name: 'ext-keys', component: () => import('@/pages/ExtKeys.vue') },
  { path: '/ext/webhooks', name: 'ext-webhooks', component: () => import('@/pages/ExtWebhooks.vue') },
  { path: '/ext/guide', name: 'ext-guide', component: () => import('@/pages/ExtGuide.vue') },
  // 未知路由兜底 —— 对齐旧版 web/static/index.html:790 的 v-else 分支。
  // 旧版对任何不匹配的 hash 显示「从左侧选择菜单项开始」；ui2 缺这条会渲染空白页。
  { path: '/:pathMatch(.*)*', name: 'fallback', component: () => import('@/pages/RouteFallback.vue') },
];

const router = createRouter({
  history: createWebHistory('/ui2/'),
  routes,
});

router.beforeEach(async (to) => {
  // 首次启动判定：服务端处于初始化模式时强制回 /setup（对齐旧版 loadSetupStatus）
  if (!setupChecked.value) await loadSetupStatus();
  if (setupRequired.value && to.path !== '/setup') return { path: '/setup' };

  const { isAuthed } = useAuth();
  // 初始化已完成后不再停留在向导页：旧版 setup.required=false 时直接渲染登录表单，
  // 而 ui2 的 /setup 是独立路由 —— 缺这一条，向导提交→后端重启→页面刷新后
  // 会重新落在向导表单上（实测 Docker 全链路复现），用户看不到登录入口。
  if (!setupRequired.value && to.path === '/setup') {
    return { path: isAuthed.value ? '/' : '/login' };
  }
  if (to.meta && to.meta.public) return true;
  if (!isAuthed.value) return { path: '/login' };
  return true;
});

export default router;
