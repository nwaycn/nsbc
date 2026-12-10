<template>
  <aside class="w-60 bg-[#0F0F10] text-[#8A8F98] flex flex-col border-r border-white/[0.04] flex-shrink-0">
    <nav class="flex-1 p-2 space-y-0.5 text-sm overflow-auto">
      <a v-for="m in menuItems" :key="m.path"
        :href="'#' + m.path"
        :class="route === m.path ? 'nav-item active' : 'nav-item'"
        class="flex items-center gap-2 px-3 py-2 rounded transition-colors">
        <i :class="m.icon"></i>
        <span>{{ m.label }}</span>
      </a>
    </nav>
  </aside>
</template>

<script setup>
import { computed } from 'vue';
import { useRoute } from 'vue-router';
import { t } from '@/stores/i18n.js';

const route = useRoute();

// 菜单结构与旧版 web/static/js/app-core.js 的 menuItems 保持一致
const menuItems = computed(() => ([
  { path: '/realtime',      label: t('Realtime Overview'), icon: 'fa-solid fa-gauge-high' },
  { path: '/channels',     label: t('Live Calls'), icon: 'fa-solid fa-phone-volume' },
  { path: '/cdrs',          label: t('Call Record'), icon: 'fa-solid fa-file-lines' },
  { path: '/metrics',       label: t('Metrics'), icon: 'fa-solid fa-chart-line' },
  { path: '/registrations', label: t('Reg Status'), icon: 'fa-solid fa-user-check' },
  { path: '/security-center', label: t('Security Center'), icon: 'fa-solid fa-shield-halved' },
  { path: '/tenants',      label: t('Tenant (SIP Realm)'), icon: 'fa-solid fa-building' },
  { path: '/extensions',   label: t('Extension'),     icon: 'fa-solid fa-phone' },
  { path: '/sip-profiles', label: 'SIP Profile', icon: 'fa-solid fa-network-wired' },
  { path: '/config',       label: t('Config Hot-Editor'), icon: 'fa-solid fa-sliders' },
  { path: '/gateways',     label: t('Gateway'),     icon: 'fa-solid fa-tower-broadcast' },
  { path: '/trunks',       label: t('Trunk'),     icon: 'fa-solid fa-signal' },
  { path: '/dialplan-rules', label: t('Dialplan Rules'), icon: 'fa-solid fa-code-branch' },
  { path: '/ai-backends',   label: t('AI Backends'), icon: 'fa-solid fa-robot' },
  { path: '/time-groups',  label: t('Time Groups'), icon: 'fa-solid fa-clock' },
  { path: '/queues',       label: t('Queues'), icon: 'fa-solid fa-headset' },
  { path: '/queue-agents', label: t('Queue Agents'), icon: 'fa-solid fa-user-tie' },
  { path: '/ivr-menus',    label: t('IVR Menus'), icon: 'fa-solid fa-list' },
  { path: '/ha-groups',    label: t('HA Groups'), icon: 'fa-solid fa-layer-group' },
  { path: '/billing',      label: t('Billing'), icon: 'fa-solid fa-coins' },
  { path: '/rates',        label: t('Rate Table'), icon: 'fa-solid fa-tags' },
  { path: '/balances',     label: t('Balances'), icon: 'fa-solid fa-scale-balanced' },
  { path: '/transcode',    label: t('Transcode'), icon: 'fa-solid fa-file-code' },
  { path: '/codecs',       label: t('Codecs'), icon: 'fa-solid fa-audio-lines' },
  { path: '/webrtc',       label: t('WebRTC'), icon: 'fa-solid fa-video' },
  { path: '/ext/keys',     label: t('API Keys'), icon: 'fa-solid fa-key' },
  { path: '/ext/webhooks', label: t('Webhooks'), icon: 'fa-solid fa-code-pull-request' },
  { path: '/ext/guide',    label: t('API Guide'), icon: 'fa-solid fa-book' },
]));
</script>
