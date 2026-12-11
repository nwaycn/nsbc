<template>
  <!-- 首次启动：系统状态检查中（对齐旧版 web/static/index.html:467 的 setup.checking 分支）。
       ui2 的 beforeEach 会 await loadSetupStatus()，期间 router-view 还没渲染出内容，
       缺这一分支时首屏是纯空白；旧版此时显示带 spinner 的提示卡。 -->
  <div v-if="!setupChecked" class="min-h-screen flex items-center justify-center bg-gradient-to-br from-[#0F0F10] via-[#1A1433] to-[#2D1B5E]">
    <div class="login-card rounded-2xl shadow-pop p-8 w-[400px] border border-black/5 text-center text-slate-500">
      <i class="fa-solid fa-spinner fa-spin mr-2"></i>{{ t('Checking system status...') }}
    </div>
  </div>
  <div v-else-if="!isAuthed">
    <router-view />
  </div>
  <DefaultLayout v-else>
    <router-view />
  </DefaultLayout>
</template>

<script setup>
import { computed, onMounted } from 'vue';
import { useRoute } from 'vue-router';
import DefaultLayout from '@/layouts/DefaultLayout.vue';
import { useAuth } from '@/stores/auth.js';
import { useTenant } from '@/stores/tenant.js';
import { useTheme } from '@/stores/theme.js';
import { setupChecked } from '@/stores/setup.js';
import { t } from '@/stores/i18n.js';

const { isAuthed } = useAuth();
const { fetchTenants } = useTenant();
const { themeMode, isDark } = useTheme();
const route = useRoute();

// 已登录：拉租户列表；themeMode/isDark 引入以保持与 store 同步（避免 tree-shaking 掉监听）
onMounted(() => {
  if (isAuthed.value) fetchTenants();
});

const ready = computed(() => (isAuthed.value ? true : route.path === '/login' || route.path === '/setup'));
</script>
