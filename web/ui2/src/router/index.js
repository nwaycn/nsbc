import { createRouter, createWebHashHistory } from 'vue-router';
import { useAuth } from '@/stores/auth.js';

// Hash 路由：Rust 侧 static_files.rs 没有 SPA fallback（注释里写明），
// 因此沿用旧版的 #/path 形式，避免深链 404。
const routes = [
  { path: '/login', name: 'login', component: () => import('@/pages/Login.vue'), meta: { public: true } },
  { path: '/setup', name: 'setup', component: () => import('@/pages/Setup.vue'), meta: { public: true } },
  { path: '/', redirect: '/realtime' },
  { path: '/realtime', name: 'realtime', component: () => import('@/pages/Realtime.vue') },
  { path: '/channels', name: 'channels', component: () => import('@/pages/Channels.vue') },
  { path: '/cdrs', name: 'cdrs', component: () => import('@/pages/Cdrs.vue') },
  { path: '/metrics', name: 'metrics', component: () => import('@/pages/Metrics.vue') },
  { path: '/registrations', name: 'registrations', component: () => import('@/pages/Registrations.vue') },
  { path: '/security-center', name: 'security-center', component: () => import('@/pages/SecurityCenter.vue') },
  { path: '/tenants', name: 'tenants', component: () => import('@/pages/Tenants.vue') },
  { path: '/extensions', name: 'extensions', component: () => import('@/pages/Extensions.vue') },
  { path: '/sip-profiles', name: 'sip-profiles', component: () => import('@/pages/SipProfiles.vue') },
  { path: '/config', name: 'config', component: () => import('@/pages/ConfigEditor.vue') },
  { path: '/gateways', name: 'gateways', component: () => import('@/pages/Gateways.vue') },
  { path: '/trunks', name: 'trunks', component: () => import('@/pages/Trunks.vue') },
  { path: '/dialplan-rules', name: 'dialplan-rules', component: () => import('@/pages/DialplanRules.vue') },
  { path: '/ai-backends', name: 'ai-backends', component: () => import('@/pages/AiBackends.vue') },
  { path: '/time-groups', name: 'time-groups', component: () => import('@/pages/TimeGroups.vue') },
  { path: '/queues', name: 'queues', component: () => import('@/pages/Queues.vue') },
  { path: '/queue-agents', name: 'queue-agents', component: () => import('@/pages/QueueAgents.vue') },
  { path: '/ivr-menus', name: 'ivr-menus', component: () => import('@/pages/IvrMenus.vue') },
  { path: '/ha-groups', name: 'ha-groups', component: () => import('@/pages/HaGroups.vue') },
  { path: '/billing', name: 'billing', component: () => import('@/pages/Billing.vue') },
  { path: '/rates', name: 'rates', component: () => import('@/pages/Rates.vue') },
  { path: '/balances', name: 'balances', component: () => import('@/pages/Balances.vue') },
  { path: '/transcode', name: 'transcode', component: () => import('@/pages/Transcode.vue') },
  { path: '/codecs', name: 'codecs', component: () => import('@/pages/Codecs.vue') },
  { path: '/webrtc', name: 'webrtc', component: () => import('@/pages/Webrtc.vue') },
  { path: '/ext/keys', name: 'ext-keys', component: () => import('@/pages/ExtKeys.vue') },
  { path: '/ext/webhooks', name: 'ext-webhooks', component: () => import('@/pages/ExtWebhooks.vue') },
  { path: '/ext/guide', name: 'ext-guide', component: () => import('@/pages/ExtGuide.vue') },
];

const router = createRouter({
  history: createWebHashHistory(),
  routes,
});

router.beforeEach((to) => {
  const { isAuthed } = useAuth();
  if (to.meta && to.meta.public) return true;
  if (!isAuthed.value) return { path: '/login' };
  return true;
});

export default router;
