<template>
  <div class="space-y-3">
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-chart-line"></i></span>
      <h2 class="ui-page-title">{{ t('Prometheus metrics') }}</h2>
      <span class="text-xs text-[var(--ink-4)] tabular-nums">{{ filtered.length }} / {{ entries.length }}</span>
      <div class="ml-auto flex items-center gap-2 text-xs text-[var(--ink-4)]">
        <span v-if="loading"><i class="fa-solid fa-spinner fa-spin mr-1"></i>{{ t('Loading...') }}</span>
        <span v-else-if="error" class="text-red-500">⚠ {{ error }}</span>
        <span v-else>
          <i class="fa-solid fa-circle text-[6px] text-emerald-500 align-middle mr-1"></i>
          {{ lastUpdated }}<span v-if="paused" class="ml-1 text-[var(--warning)]">· {{ t('Paused') }}</span>
        </span>
        <el-button size="small" @click="load()">{{ t('Refresh') }}</el-button>
      </div>
    </div>

    <div class="ui-toolbar">
      <el-input v-model="kw" size="small" style="width:280px" :placeholder="t('Search metrics...')" clearable>
        <template #prefix><i class="fa-solid fa-magnifying-glass text-gray-400"></i></template>
      </el-input>
      <span class="text-xs text-[var(--ink-4)]">{{ groups.length }} {{ t('groups') }}</span>
      <el-button size="small" link type="primary" class="ml-auto" @click="toggleAll">
        {{ allOpen ? t('Collapse all') : t('Expand all') }}
      </el-button>
    </div>

    <div v-if="!filtered.length && !loading" class="ui-card p-8 text-center text-[var(--ink-4)]">
      <i class="fa-regular fa-folder-open text-2xl block mb-2 opacity-60"></i>
      {{ kw ? t('No matching records') : t('No data') }}
    </div>

    <div v-for="g in groups" :key="g.key" class="ui-card overflow-hidden">
      <button type="button" class="metric-group-head" @click="toggleGroup(g.key)">
        <i class="fa-solid fa-chevron-down text-[10px] transition-transform"
           :class="{ '-rotate-90': closed[g.key] }"></i>
        <span class="font-mono text-xs font-semibold text-[var(--ink)]">{{ g.key }}</span>
        <span class="metric-count">{{ g.items.length }}</span>
        <span class="ml-auto text-[11px] text-[var(--ink-4)]">
          {{ g.items.length }} {{ t('items') }} · {{ t('Click to copy') }}
        </span>
      </button>
      <div v-show="!closed[g.key]" class="metric-grid">
        <div v-for="m in g.items" :key="m.key" class="metric-cell" :title="t('Click to copy')"
             @click="copy(m)">
          <span class="metric-key">{{ m.key }}</span>
          <span class="metric-val">{{ m.value }}</span>
        </div>
      </div>
    </div>
  </div>
</template>

<script setup>
import { computed, ref, onMounted, onBeforeUnmount, watch } from 'vue';
import { ElMessage } from 'element-plus';
import { useDocumentVisibility, useIntervalFn, useStorage } from '@vueuse/core';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';
import { isCoreOfflineError } from '@/utils/formatters.js';

// 旧版：web/static/js/pages-live.js:607 app.component('metrics-live', {...})
const raw = ref({});
const loading = ref(false);
const error = ref(null);
const lastUpdated = ref('');
const kw = ref('');
const closed = useStorage('nsbc.metrics.closed', {});
let inflight = false;

const visibility = useDocumentVisibility();
const paused = computed(() => visibility.value !== 'visible');
const { pause, resume } = useIntervalFn(() => load(true), 10000, { immediate: false });

const entries = computed(() => Object.entries(raw.value || {}).map(([key, v]) => ({
  key,
  value: v != null && typeof v === 'object' ? JSON.stringify(v) : String(v),
})));

const filtered = computed(() => {
  const k = (kw.value || '').trim().toLowerCase();
  if (!k) return entries.value;
  return entries.value.filter(m => m.key.toLowerCase().includes(k) || m.value.toLowerCase().includes(k));
});

function groupKey(key) {
  const m = String(key).match(/^[A-Za-z][\w]*(?=[_.])/);
  return m ? m[0] : 'other';
}

const groups = computed(() => {
  const map = new Map();
  for (const m of filtered.value) {
    const k = groupKey(m.key);
    if (!map.has(k)) map.set(k, []);
    map.get(k).push(m);
  }
  return [...map.entries()]
    .map(([key, items]) => {
      items.sort((a, b) => a.key.localeCompare(b.key));
      return { key, items };
    })
    .sort((a, b) => (a.key === 'other' ? 1 : b.key === 'other' ? -1 : a.key.localeCompare(b.key)));
});

const allOpen = computed(() => groups.value.every(g => !closed.value[g.key]));
function toggleGroup(key) {
  closed.value = { ...closed.value, [key]: !closed.value[key] };
}
function toggleAll() {
  const next = {};
  if (allOpen.value) groups.value.forEach(g => { next[g.key] = true; });
  closed.value = next;
}

async function copy(m) {
  try {
    await navigator.clipboard.writeText(`${m.key} ${m.value}`);
    ElMessage.success(t('Copied to clipboard'));
  } catch (e) {
    ElMessage.warning(t('Copy failed — copy manually'));
  }
}

async function load(silent) {
  if (inflight) return;
  inflight = true;
  if (silent !== true) loading.value = true;
  error.value = null;
  try {
    raw.value = await API.get('/metrics');
    lastUpdated.value = new Date().toLocaleTimeString();
  } catch (e) {
    // Core 未启动时静默，不刷红条
    if (isCoreOfflineError(e.message)) console.warn('[live] core offline:', e.message);
    else error.value = e.message;
  } finally {
    inflight = false;
    if (silent !== true) loading.value = false;
  }
}

watch(visibility, (v) => {
  if (v === 'visible') { load(true); resume(); }
  else pause();
});

onMounted(() => { load(); if (visibility.value === 'visible') resume(); });
onBeforeUnmount(() => pause());
</script>

<style scoped>
.metric-group-head {
  display: flex; align-items: center; gap: 8px; width: 100%;
  padding: 8px 12px; background: transparent; border: none; cursor: pointer;
  border-bottom: 1px solid var(--hairline-soft);
  transition: background-color .15s;
}
.metric-group-head:hover { background: var(--surface-2); }
.metric-count {
  font-size: 10px; line-height: 14px; padding: 0 5px; border-radius: 999px;
  background: var(--surface-3); color: var(--ink-3);
}
.metric-grid {
  display: grid; grid-template-columns: repeat(auto-fill, minmax(300px, 1fr));
  gap: 1px; background: var(--hairline-soft); padding: 1px;
}
.metric-cell {
  display: flex; align-items: center; justify-content: space-between; gap: 12px;
  padding: 7px 12px; background: var(--surface); cursor: pointer;
  transition: background-color .15s;
}
.metric-cell:hover { background: var(--surface-2); }
.metric-key {
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  font-size: 11px; color: var(--ink-3);
  overflow: hidden; text-overflow: ellipsis; white-space: nowrap;
}
.metric-val {
  font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
  font-size: 12px; font-weight: 600; color: var(--accent-text); white-space: nowrap;
  font-variant-numeric: tabular-nums;
}
</style>
