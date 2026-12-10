<template>
  <div v-if="!isAuthed">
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
