<template>
  <div>
    <div class="flex items-center justify-between mb-4">
      <h2 class="text-lg font-semibold text-slate-800"><i class="fa-solid fa-gauge-high mr-2 text-blue-600"></i>{{ t('Realtime Overview') }}</h2>
      <div class="flex items-center gap-2">
        <el-button size="small" type="primary" @click="originate">
          {{ t('Originate test') }}
        </el-button>
        <span class="text-xs text-gray-500">{{ lastUpdated }}</span>
      </div>
    </div>

    <el-alert v-if="error" type="error" :closable="false" :title="error" class="mb-4"></el-alert>

    <div class="grid grid-cols-2 md:grid-cols-4 gap-4">
      <el-card v-for="c in cards" :key="c.key" shadow="never" class="border">
        <div class="text-xs text-gray-500">{{ c.label }}</div>
        <div class="text-2xl font-semibold text-slate-800">{{ c.value }}</div>
      </el-card>
    </div>
  </div>
</template>

<script setup>
import { ref, computed, onMounted, onBeforeUnmount } from 'vue';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const calls = ref([]);
const registrations = ref([]);
const error = ref('');
const lastUpdated = ref('');
let timer = null;

const cards = computed(() => ([
  { key: 'calls', label: t('Live Calls'), value: calls.value.length },
  { key: 'regs', label: t('Reg Status'), value: registrations.value.length },
]));

async function load() {
  try {
    const [c, r] = await Promise.all([API.get('/calls'), API.get('/registrations')]);
    calls.value = c || [];
    registrations.value = r || [];
    error.value = '';
    lastUpdated.value = new Date().toLocaleTimeString();
  } catch (e) {
    error.value = e.message;
  }
}

async function originate() {
  const url = prompt(t('Call URL'), 'sip:1001@127.0.0.1');
  if (!url) return;
  try {
    await API.post('/originate', { call_url: url });
    load();
  } catch (e) {
    error.value = e.message;
  }
}

onMounted(() => {
  load();
  timer = setInterval(load, 5000);
});
onBeforeUnmount(() => { if (timer) clearInterval(timer); });
</script>
