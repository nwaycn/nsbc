<template>
  <div>
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-microphone"></i></span><h2 class="ui-page-title">{{ t(' Media Bridge sessions') }}</h2>
      <span class="text-xs text-gray-500">{{ t('Active sessions:') }} {{ total }}</span>
    </div>

    <!-- 搜索栏 -->
    <div class="flex items-center gap-2 mb-3">
      <el-input v-model="searchKeyword" size="small" style="width:260px"
        :placeholder="t('Search call_key/rtp...')" clearable>
        <template #prefix><i class="fa-solid fa-magnifying-glass text-gray-400"></i></template>
      </el-input>
      <span v-if="searchKeyword" class="text-xs text-gray-400">
        {{ t('Filtering') }}: "{{ searchKeyword }}"
        <i class="fa-solid fa-xmark ml-1 cursor-pointer text-gray-300 hover:text-gray-500" @click="searchKeyword = ''"></i>
      </span>
    </div>

    <div v-if="loading" class="text-gray-400">{{ t('Loading...') }}</div>
    <div v-else-if="error" class="text-red-500">⚠ {{ error }}</div>
    <div v-else-if="!filteredRows.length" class="text-center text-gray-400 py-12">
      {{ searchKeyword ? t('No matching sessions') : t('No active media sessions') }}
    </div>
        <div v-else class="table-scroll">
      <table class="live-table w-full text-sm border-collapse min-w-[860px]">
      <thead><tr class="bg-gray-50 border-b">
        <th class="px-3 py-2 text-left font-medium text-gray-600">#</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Call Key') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Mode') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('A-RTP') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('B-RTP') }}</th>
        <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Forwarded pkts') }}</th>
        <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Dropped pkts') }}</th>
      </tr></thead>
      <tbody>
        <tr v-for="(row, idx) in pagedRows" :key="idx" class="border-b ">
          <td class="px-3 py-2 text-gray-400">{{ row.idx }}</td>
          <td class="px-3 py-2 font-mono text-xs">{{ row.call_key_ptr }}</td>
          <td class="px-3 py-2">
            <span :class="{
              'px-2 py-0.5 rounded text-xs font-medium': true,
              'bg-gray-100 text-gray-600': row.mode === 'bypass',
              'bg-blue-100 text-blue-700': row.mode === 'relay',
              'bg-orange-100 text-orange-700': row.mode === 'transcode',
            }">{{ row.mode }}</span>
          </td>
          <td class="px-3 py-2 font-mono">{{ row.a_rtp || '-' }}</td>
          <td class="px-3 py-2 font-mono">{{ row.b_rtp || '-' }}</td>
          <td class="px-3 py-2 font-mono text-right">{{ row.pkts }}</td>
          <td class="px-3 py-2 font-mono text-right" :class="row.drops > 0 ? 'text-red-600' : 'text-gray-400'">{{ row.drops }}</td>
        </tr>
      </tbody>
    </table>
    </div>

    <!-- 分页器 -->
    <div v-if="filteredRows.length > pageSize" class="flex justify-end pt-2">
      <el-pagination v-model:current-page="currentPage" :page-size="pageSize" :total="filteredRows.length"
        layout="total, prev, pager, next" small background></el-pagination>
    </div>
  </div>
</template>

<script setup>
import { ref, computed, watch, onMounted, onBeforeUnmount } from 'vue';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';
import { isCoreOfflineError } from '@/utils/formatters.js';

// 旧版：web/static/js/pages-live.js:882 app.component('transcode-live', {...})
const rows = ref([]);
const total = ref(0);
const loading = ref(false);
const error = ref(null);
const searchKeyword = ref('');
const currentPage = ref(1);
const pageSize = ref(50);

// 前端过滤 + 分页
const filteredRows = computed(() => {
  const kw = (searchKeyword.value || '').trim().toLowerCase();
  if (!kw) return rows.value;
  return rows.value.filter((row) => {
    const hay = [row.call_key_ptr, row.mode, row.a_rtp, row.b_rtp]
      .filter((v) => v != null).join(' ').toLowerCase();
    return hay.includes(kw);
  });
});
const pagedRows = computed(() => {
  const start = (currentPage.value - 1) * pageSize.value;
  return filteredRows.value.slice(start, start + pageSize.value);
});
watch(searchKeyword, () => { currentPage.value = 1; });

let timer = null;
let inflight = false;
async function load(silent) {
  if (inflight) return;
  inflight = true;
  if (silent !== true) loading.value = true;
  error.value = null;
  try {
    const data = await API.get('/transcode');
    rows.value = data.sessions || [];
    total.value = data.total || rows.value.length;
  } catch (e) {
    if (isCoreOfflineError(e.message)) console.warn('[live] core offline:', e.message);
    else error.value = e.message;
  } finally {
    inflight = false;
    if (silent !== true) loading.value = false;
  }
}

onMounted(() => {
  load();
  timer = setInterval(() => load(true), 3000);
});
onBeforeUnmount(() => clearInterval(timer));
</script>
