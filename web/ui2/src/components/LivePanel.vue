<template>
  <div>
    <div class="ui-page-head">
      <span class="ui-page-icon"><i :class="icon"></i></span>
      <h2 class="ui-page-title">{{ title }}</h2>
      <div class="ml-auto flex items-center gap-2 text-xs text-gray-500">
        <span v-if="loading"><i class="fa-solid fa-spinner fa-spin"></i>{{ t(' Loading...') }}</span>
        <span v-else-if="error" class="text-red-500">⚠ {{ error }}</span>
        <span v-else>✓ {{ t('Refreshed') }} {{ lastUpdated }}</span>
        <el-button size="small" @click="load()">{{ t('Refresh') }}</el-button>
      </div>
    </div>

    <div class="flex items-center gap-2 mb-3">
      <el-input v-model="searchKeyword" size="small" style="width:260px"
        :placeholder="t('Search all fields...')" clearable>
        <template #prefix><i class="fa-solid fa-magnifying-glass text-gray-400"></i></template>
      </el-input>
      <span v-if="searchKeyword" class="text-xs text-gray-400">
        {{ t('Filtering') }}: "{{ searchKeyword }}"
        <i class="fa-solid fa-xmark ml-1 cursor-pointer text-gray-300 hover:text-gray-500" @click="searchKeyword = ''"></i>
      </span>
    </div>

    <div v-if="!filteredRows.length && !loading" class="text-center text-gray-400 py-12">
      {{ searchKeyword ? t('No matching records') : 'No data' }}
    </div>
    <div v-else class="overflow-x-auto border rounded">
      <table class="live-table w-full text-sm border-collapse min-w-[1400px]">
        <thead>
          <tr class="bg-gray-50 border-b">
            <th v-for="c in columns" :key="c.key" class="px-3 py-2 text-left font-medium text-gray-600 whitespace-nowrap">{{ c.label }}</th>
            <th v-if="actionCol" class="px-3 py-2 text-left font-medium text-gray-600 sticky right-0 bg-gray-50 border-l">{{ t('Action') }}</th>
          </tr>
        </thead>
        <tbody>
          <tr v-for="(row, idx) in pagedRows" :key="idx" class="border-b hover:bg-blue-50/50">
            <td v-for="c in columns" :key="c.key" class="px-3 py-2 font-mono text-xs text-gray-700 whitespace-nowrap">
              <template v-if="row[c.key] !== undefined && row[c.key] !== null && row[c.key] !== ''">
                <span v-if="c.fmt" v-html="c.fmt(row[c.key])"></span>
                <template v-else>{{ row[c.key] }}</template>
              </template>
              <template v-else>-</template>
            </td>
            <td v-if="actionCol" class="px-3 py-2 sticky right-0 bg-white border-l" @click="handleRowAction">
              <span v-html="actionCol(row)"></span>
            </td>
          </tr>
        </tbody>
      </table>
    </div>

    <div v-if="filteredRows.length > pageSize" class="flex items-center justify-between mt-3 text-xs text-gray-500">
      <div>Total {{ filteredRows.length }} {{ searchKeyword ? ('(' + allRows.length + ' ' + t('raw') + ')') : '' }} · {{ pageSize }} per page </div>
      <div class="flex items-center gap-1">
        <button @click="currentPage = 1" :disabled="currentPage === 1" class="px-2 py-1 border rounded disabled:opacity-30">«</button>
        <button @click="currentPage--" :disabled="currentPage === 1" class="px-2 py-1 border rounded disabled:opacity-30">‹</button>
        <span class="px-2">{{ currentPage }} / {{ totalPages }}</span>
        <button @click="currentPage++" :disabled="currentPage === totalPages" class="px-2 py-1 border rounded disabled:opacity-30">›</button>
        <button @click="currentPage = totalPages" :disabled="currentPage === totalPages" class="px-2 py-1 border rounded disabled:opacity-30">»</button>
      </div>
    </div>
  </div>
</template>

<script setup>
import { ref, computed, watch, onMounted, onBeforeUnmount } from 'vue';
import { ElMessage } from 'element-plus';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';
import { hangupCall, snapshotCall, playPrompt, stopPlayback, playbackStatus } from '@/utils/callActions.js';

// 对应旧版 livePanel(title, icon, columns, apiPath, opts)
const props = defineProps({
  title: { type: String, required: true },
  icon: { type: String, default: 'fa-solid fa-table' },
  columns: { type: Array, required: true },       // [{ key, label, fmt? }]
  apiPath: { type: String, required: true },
  refreshMs: { type: Number, default: 5000 },
  actionCol: { type: Function, default: null },  // row => html
  pageSize: { type: Number, default: 20 },
  sortBy: { type: String, default: null },
  sortDir: { type: String, default: 'desc' },
});

const allRows = ref([]);
const loading = ref(false);
const error = ref(null);
const lastUpdated = ref('');
const currentPage = ref(1);
const searchKeyword = ref('');
let timer = null;
let inflight = false;
let refreshTimer = null;

const filteredRows = computed(() => {
  const kw = (searchKeyword.value || '').trim().toLowerCase();
  if (!kw) return allRows.value;
  return allRows.value.filter((row) => {
    for (const col of props.columns) {
      const v = row[col.key];
      if (v != null && String(v).toLowerCase().includes(kw)) return true;
    }
    return false;
  });
});
const totalPages = computed(() => Math.max(1, Math.ceil(filteredRows.value.length / props.pageSize)));
const pagedRows = computed(() => {
  let cp = currentPage.value;
  if (cp > totalPages.value) cp = totalPages.value;
  const start = (cp - 1) * props.pageSize;
  return filteredRows.value.slice(start, start + props.pageSize);
});

let lastSearchKw = '';
watch(searchKeyword, (val) => {
  if (val !== lastSearchKw) { lastSearchKw = val; currentPage.value = 1; }
});

function extractRows(data) {
  if (!data) return [];
  return data.rates || data.accounts || data.sessions || data.calls || data.cdrs
    || data.items
    || (data.metrics && Object.entries(data.metrics).map(([k, v]) => ({ metric: k, value: v })))
    || (Array.isArray(data) ? data : []);
}

async function load(silent) {
  if (inflight) return;
  inflight = true;
  if (silent !== true) loading.value = true;
  error.value = null;
  try {
    const data = await API.get(props.apiPath);
    let rows = extractRows(data);
    if (props.sortBy) {
      rows = rows.slice().sort((a, b) => {
        let va = a[props.sortBy], vb = b[props.sortBy];
        if (va == null) va = 0;
        if (vb == null) vb = 0;
        if (typeof va === 'string') return props.sortDir === 'asc' ? va.localeCompare(vb) : vb.localeCompare(va);
        return props.sortDir === 'asc' ? va - vb : vb - va;
      });
    }
    allRows.value = rows;
    if (currentPage.value > totalPages.value) currentPage.value = totalPages.value;
    lastUpdated.value = new Date().toLocaleTimeString();
  } catch (e) {
    error.value = e.message;
  } finally {
    inflight = false;
    if (silent !== true) loading.value = false;
  }
}

function scheduleRefresh() {
  if (refreshTimer) return;
  refreshTimer = setTimeout(() => { refreshTimer = null; load(true); }, 300);
}

function handleRowAction(ev) {
  const btn = ev.target && ev.target.closest ? ev.target.closest('button[data-act]') : null;
  if (!btn) return;
  let callId = '';
  try { callId = decodeURIComponent(btn.getAttribute('data-call-id') || ''); } catch (e) { return; }
  if (!callId) return;
  const act = btn.getAttribute('data-act');
  if (act === 'hangup') hangupCall(callId);
  else if (act === 'snapshot') snapshotCall(callId);
  else if (act === 'play') playPrompt(callId);
  else if (act === 'stop') stopPlayback(callId);
  else if (act === 'status') {
    playbackStatus(callId).then((s) => {
      if (s) ElMessage.success('active=' + s.active + ' side=' + s.side + ' loop=' + s.loop);
      else ElMessage.info('not playing');
    });
  }
}

onMounted(() => {
  load();
  if (props.refreshMs > 0) timer = setInterval(() => load(true), props.refreshMs);
  document.addEventListener('nsbc-refresh', scheduleRefresh);
});
onBeforeUnmount(() => {
  if (timer) clearInterval(timer);
  clearTimeout(refreshTimer);
  document.removeEventListener('nsbc-refresh', scheduleRefresh);
});

defineExpose({ load, allRows, filteredRows });
</script>
