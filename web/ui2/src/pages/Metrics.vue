<template>
  <div>
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-chart-line"></i></span>
      <h2 class="ui-page-title">{{ t('Prometheus metrics') }}</h2>
    </div>
    <div v-if="loading" class="text-gray-400">{{ t('Loading...') }}</div>
    <div v-else-if="error" class="text-red-500">⚠ {{ error }}</div>
    <div v-else class="grid grid-cols-1 md:grid-cols-2 gap-2">
      <div v-for="(v, k) in metrics" :key="k" class="flex justify-between px-3 py-2 border rounded hover:bg-blue-50/50">
        <span class="font-mono text-xs text-gray-600">{{ k }}</span>
        <span class="font-mono text-sm font-semibold text-blue-700">{{ v }}</span>
      </div>
    </div>
  </div>
</template>

<script setup>
import { ref, onMounted, onBeforeUnmount } from 'vue';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';
import { isCoreOfflineError } from '@/utils/formatters.js';

// 旧版：web/static/js/pages-live.js:607 app.component('metrics-live', {...})
const metrics = ref({});
const loading = ref(false);
const error = ref(null);
let timer = null;
let inflight = false;

async function load(silent) {
  if (inflight) return;
  inflight = true;
  if (silent !== true) loading.value = true;
  error.value = null;
  try {
    metrics.value = await API.get('/metrics');
  } catch (e) {
    // Core 未启动时静默，不刷红条
    if (isCoreOfflineError(e.message)) console.warn('[live] core offline:', e.message);
    else error.value = e.message;
  } finally {
    inflight = false;
    if (silent !== true) loading.value = false;
  }
}

onMounted(() => {
  load();
  timer = setInterval(() => load(true), 10000);
});
onBeforeUnmount(() => clearInterval(timer));
</script>
