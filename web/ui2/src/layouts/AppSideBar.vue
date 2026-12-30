<template>
  <aside class="shell-side" :class="{ 'is-collapsed': collapsed }">
    <!-- 品牌头：品牌标识 + 折叠开关（开关收在侧栏内，不再寄居顶栏） -->
    <div class="side-head">
      <template v-if="!collapsed">
        <span class="side-logo"><BrandLogo :size="28" /></span>
        <span class="side-brand">{{ t('NSBC Console') }}</span>
        <button type="button" class="side-toggle"
          :title="t('Collapse sidebar')" :aria-label="t('Collapse sidebar')"
          @click="toggleCollapsed">
          <i class="fa-solid fa-angles-left"></i>
        </button>
      </template>
      <template v-else>
        <button type="button" class="side-logo" :title="t('Expand sidebar')" :aria-label="t('Expand sidebar')"
          @click="toggleCollapsed">
          <BrandLogo :size="28" />
        </button>
        <button type="button" class="side-toggle"
          :title="t('Expand sidebar')" :aria-label="t('Expand sidebar')"
          @click="toggleCollapsed">
          <i class="fa-solid fa-angles-right"></i>
        </button>
      </template>
    </div>

    <!-- 展开态：分组菜单（组标题可单独折叠） -->
    <nav v-if="!collapsed" class="side-nav">
      <section v-for="g in menuGroups" :key="g.key" class="side-group">
        <button type="button"
          class="side-group-btn"
          :class="{ 'is-closed': !groups[g.key] }"
          @click="toggleGroup(g.key)">
          <i class="fa-solid fa-chevron-down"></i>
          <span class="truncate">{{ g.title }}</span>
        </button>
        <div v-show="groups[g.key]">
          <router-link v-for="m in g.items" :key="m.path" :to="m.path"
            class="side-item"
            :class="{ 'is-active': route.path === m.path }">
            <i :class="m.icon"></i>
            <span>{{ m.label }}</span>
          </router-link>
        </div>
      </section>
    </nav>

    <!-- 收缩态：纯图标轨道（自带滚动，hover 出名称） -->
    <nav v-else class="side-nav">
      <el-tooltip v-for="m in flatItems" :key="m.path"
        :content="m.label" placement="right" :show-after="300">
        <router-link :to="m.path"
          class="side-item is-rail"
          :class="{ 'is-active': route.path === m.path }">
          <i :class="m.icon"></i>
        </router-link>
      </el-tooltip>
    </nav>
  </aside>
</template>

<script setup>
import { computed } from 'vue';
import { useRoute } from 'vue-router';
import { t } from '@/stores/i18n.js';
import { useSidebar } from '@/stores/sidebar.js';
import BrandLogo from '@/components/BrandLogo.vue';

const route = useRoute();
const { collapsed, groups, toggleCollapsed, toggleGroup } = useSidebar();

// 菜单项与旧版 web/static/js/app-core.js:1192-1240 的 menuItems 逐项一致（label 键、图标、顺序）。
// label 键必须用旧版原键：旧版词典里有中文翻译，ui2 换用自己的键会让中文界面回落显示英文。
//
// 分组依据 = 旧版 menuItems 里的分段注释（实时监控 / 业务数据 / 计费与Media / 系统 / 工具 / 外部 API 平台），
// 其中「系统」与「工具」各只有 1 项，合并成一组更合理（5 组 / 28 项，项集合与顺序不变）。
const menuGroups = computed(() => ([
  {
    key: 'monitoring',
    title: t('Sidebar: Monitoring'),
    items: [
      { path: '/realtime',      label: t('Realtime Overview'), icon: 'fa-solid fa-gauge-high' },
      { path: '/channels',     label: t('Live Calls'), icon: 'fa-solid fa-phone-volume' },
      { path: '/cdrs',          label: t('Call Record'), icon: 'fa-solid fa-file-lines' },
      { path: '/metrics',       label: t('Metrics'), icon: 'fa-solid fa-chart-line' },
      { path: '/registrations', label: t('Reg Status'), icon: 'fa-solid fa-user-check' },
      { path: '/security-center', label: t('Security Center'), icon: 'fa-solid fa-shield-halved' },
    ],
  },
  {
    key: 'business',
    title: t('Sidebar: Business Config'),
    items: [
      { path: '/tenants',      label: t('Tenant (SIP Realm)'), icon: 'fa-solid fa-building' },
      { path: '/extensions',   label: t('Extension'),     icon: 'fa-solid fa-phone' },
      { path: '/sip-profiles', label: 'SIP Profile', icon: 'fa-solid fa-network-wired' },
      { path: '/config',       label: t('Config Hot-Editor'), icon: 'fa-solid fa-sliders' },
      { path: '/gateways',     label: t('Gateway'),     icon: 'fa-solid fa-tower-broadcast' },
      { path: '/trunks',       label: t('Trunk'),     icon: 'fa-solid fa-signal' },
      // 路由组已移到后端 Core 侧（nsbcd route_group_t），Web 侧暂不暴露 —— 与旧版一致，不进菜单
      { path: '/dialplan-rules', label: t('Dialplan Rules'), icon: 'fa-solid fa-code-branch' },
      { path: '/ai-backends',   label: t('AI Backends'), icon: 'fa-solid fa-robot' },
      { path: '/time-groups',  label: t('Time Groups'), icon: 'fa-solid fa-clock' },
      { path: '/queues',       label: t('Extension Queues'), icon: 'fa-solid fa-people-group' },
      { path: '/queue-agents', label: t('Queue Agent Status'), icon: 'fa-solid fa-user-clock' },
      { path: '/conferences',  label: t('Conference Rooms'), icon: 'fa-solid fa-users-rectangle' },
      { path: '/ivr-menus',    label: t('IVR Menus'), icon: 'fa-solid fa-circle-question' },
    ],
  },
  {
    key: 'billing',
    title: t('Sidebar: Billing & Media'),
    items: [
      { path: '/billing',      label: t('Billing'), icon: 'fa-solid fa-chart-line' },
      { path: '/finance-report', label: t('Financial report'), icon: 'fa-solid fa-chart-pie' },
      { path: '/balances',     label: t('Balances'), icon: 'fa-solid fa-wallet' },
      { path: '/transcode',    label: t('MediaSession'), icon: 'fa-solid fa-microphone' },
      { path: '/codecs',       label: t('Codec Registry'), icon: 'fa-solid fa-code' },
    ],
  },
  {
    key: 'system',
    title: t('Sidebar: System & Tools'),
    items: [
      { path: '/ha-groups',    label: t('HA Groups'), icon: 'fa-solid fa-server' },
      { path: '/webrtc',       label: t('WebRTC Test'), icon: 'fa-solid fa-video' },
    ],
  },
  {
    key: 'extapi',
    title: t('Sidebar: External API'),
    items: [
      { path: '/ext/keys',     label: '🔑 ' + t('API Key Management'), icon: 'fa-solid fa-key' },
      { path: '/ext/webhooks', label: '🔔 ' + t('Webhook Callbacks'), icon: 'fa-solid fa-plug' },
      { path: '/ext/guide',    label: '📡 ' + t('External API Guide'), icon: 'fa-solid fa-book-open' },
    ],
  },
]));

// 收缩态（图标轨道）用：按分组顺序拍平的全部菜单项
const flatItems = computed(() => menuGroups.value.flatMap(g => g.items));
</script>
