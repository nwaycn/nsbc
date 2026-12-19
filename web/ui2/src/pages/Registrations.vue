<template>
  <div>
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-user-check"></i></span><h2 class="ui-page-title">{{ t('Registration status') }}
        <span v-if="total" class="text-sm text-gray-500">
          ({{ shown }} <span v-if="total > shown"> · {{ total }} {{ t('registration endpoints') }}</span>)
        </span>
      </h2>
      <div v-if="truncated" class="text-xs text-yellow-600">{{ t('⚠ Output truncated') }}</div>
    </div>

    <!-- 搜索栏（debounce → 后端 DB 原生过滤） -->
    <div class="flex items-center gap-2 mb-3">
      <el-input v-model="searchKeyword" size="small" style="width:280px"
        :placeholder="t('Search extension/AoR/contact...')" clearable>
        <template #prefix><i class="fa-solid fa-magnifying-glass text-gray-400"></i></template>
      </el-input>
      <span v-if="searchKeyword" class="text-xs text-gray-400">
        {{ t('Filtering') }}: "{{ searchKeyword }}"
        <i class="fa-solid fa-xmark ml-1 cursor-pointer text-gray-300 hover:text-gray-500" @click="clearSearch"></i>
      </span>
      <span v-if="loadDebouncing" class="text-xs text-blue-400 animate-pulse">
        <i class="fa-solid fa-spinner fa-spin"></i> {{ t('Searching...') }}
      </span>
    </div>

    <div v-if="loading" class="text-gray-400">{{ t('Loading...') }}</div>
    <div v-else-if="error" class="text-red-500">⚠ {{ error }}</div>
    <div v-else-if="!rows.length" class="text-center text-gray-400 py-12">
      {{ searchKeyword ? t('No matching registrations') : t('No registrations yet') }}
    </div>
        <div v-else class="table-scroll">
      <table class="live-table table-sticky w-full text-sm border-collapse min-w-[1400px]">
      <thead><tr class="bg-gray-50 border-b">
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Extension') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('AoR') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Contact (raw)') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('NAT') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Received') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Public contact') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Transport') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Registered') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Remaining') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Status') }}</th>
      </tr></thead>
      <tbody>
        <tr v-for="(row, idx) in rows" :key="row.user + '-' + row.received_ip + '-' + idx" class="border-b ">
          <td class="px-3 py-2 font-mono text-sm font-semibold text-blue-700">{{ row.user || '-' }}</td>
          <td class="px-3 py-2 font-mono text-xs text-gray-600">{{ row.aor || '-' }}</td>
          <td class="px-3 py-2 font-mono text-xs text-gray-500 truncate max-w-[240px]" :title="row.contact">{{ row.contact || '-' }}</td>
          <!-- NAT 标记 -->
          <td class="px-3 py-2 text-xs">
            <span v-if="row.nat_detected" class="inline-block px-1.5 py-0.5 rounded text-white bg-amber-500 font-semibold">{{ t('NAT') }}</span>
            <span v-else-if="row.received_ip && row.received_ip.length" class="text-green-600 font-medium">{{ t('None') }}</span>
            <span v-else class="text-gray-400">-</span>
          </td>
          <!-- Received -->
          <td class="px-3 py-2 font-mono text-xs" :class="row.nat_detected ? 'text-amber-600' : 'text-gray-500'">
            <div v-if="row.received_ip || row.received_port">
              <div>{{ row.received_ip || '-' }}<span class="text-gray-400">:</span>{{ row.received_port || '-' }}</div>
            </div>
            <span v-else class="text-gray-400">-</span>
          </td>
          <!-- Public contact -->
          <td class="px-3 py-2 font-mono text-xs truncate max-w-[240px]"
              :class="row.nat_detected ? 'text-amber-700' : 'text-gray-500'"
              :title="row.public_contact">
            {{ row.public_contact && row.public_contact !== row.contact ? row.public_contact : (row.contact || '-') }}
          </td>
          <td class="px-3 py-2 text-xs text-gray-500">{{ row.transport || '-' }}</td>
          <td class="px-3 py-2 text-xs">{{ fmtDur(row.alive_sec) }}</td>
          <td class="px-3 py-2 text-xs" :class="renewClass(row.expires_sec)">{{ fmtDur(row.expires_sec) }}</td>
          <td class="px-3 py-2 text-xs">
            <span class="inline-block w-2 h-2 rounded-full mr-1" :class="row.expires_sec > 30 ? 'bg-green-500' : 'bg-yellow-500'"></span>
            {{ row.expires_sec > 0 ? t('Online') : t('Expiring soon') }}
          </td>
        </tr>
      </tbody>
    </table>
    </div>

    <!-- 分页器（后端 DB 原生分页，避免前端全量加载大表） -->
    <div v-if="total > pageSize" class="flex justify-end pt-2">
      <el-pagination v-model:current-page="currentPage" :page-size="pageSize" :total="total"
        layout="total, prev, pager, next" small background @current-change="onPageChange"></el-pagination>
    </div>
  </div>
</template>

<script setup>
import { ref, computed, watch, onMounted, onBeforeUnmount } from 'vue';
import { useStorage } from '@vueuse/core';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';
import { fmtDur, renewClass } from '@/utils/formatters.js';

// 旧版：web/static/js/pages-live.js:646 app.component('registrations-live', {...})
const data = ref(null);
const loading = ref(false);
const error = ref(null);
const searchKeyword = ref('');
const currentPage = ref(1);
const pageSize = useStorage('nsbc.regs.pageSize', 50);
const loadDebouncing = ref(false);
let debounceTimer = null;
let inflight = false;
let pendingReload = false;    // 在途期间又来了新请求 → 记下来，当前这次跑完补一次
let pendingSilent = true;     // 补跑是否静默：只要有一次是非静默（用户操作），就必须显示 loading
let autoRefreshTimer = null;

// 直接用后端返回的行（DB 已经 keyword 过滤 + 分页）
const rows = computed(() => (data.value && data.value.bindings) || []);
const total = computed(() => (data.value && data.value.registrations) || 0);
const shown = computed(() => rows.value.length);
const truncated = computed(() => (data.value && data.value.truncated) || false);

// 每次 keyword 变化（停止输入 300ms 后）→ 后端 DB 原生过滤
watch(searchKeyword, () => {
  if (debounceTimer) clearTimeout(debounceTimer);
  loadDebouncing.value = true;
  debounceTimer = setTimeout(() => {
    currentPage.value = 1; // 搜索变化回到第一页
    load(true);
    loadDebouncing.value = false;
  }, 300);
});

function clearSearch() {
  searchKeyword.value = '';
}

function onPageChange(page) {
  currentPage.value = page;
  load(true);
}

// 后端 DB 原生过滤 + 分页
async function load(silent) {
  // ★ 不要直接丢弃在途期间到来的新请求：翻页/改搜索词时正好撞上上一轮拉取，
  //   旧实现 `if (inflight) return;` 会让这次翻页永远不生效，界面停在旧页。
  //   改成记一个 pending：当前这轮跑完立刻补一轮，按最新状态取数。
  if (inflight) {
    pendingReload = true;
    if (silent !== true) pendingSilent = false;
    return;
  }
  inflight = true;
  if (silent !== true) loading.value = true;
  error.value = null;
  try {
    const params = new URLSearchParams();
    if (searchKeyword.value && searchKeyword.value.trim()) {
      params.set('keyword', searchKeyword.value.trim());
    }
    params.set('limit', pageSize.value);
    params.set('offset', (currentPage.value - 1) * pageSize.value);
    data.value = await API.get('/registrations?' + params.toString());
  } catch (e) {
    error.value = e.message;
  } finally {
    inflight = false;
    if (silent !== true) loading.value = false;
    if (pendingReload) {
      const s = pendingSilent;
      pendingReload = false; pendingSilent = true;
      load(s);
    }
  }
}

onMounted(() => {
  load();
  // 只在无 keyword 且在第一页时自动刷新（keyword 搜索时用户可能在逐页翻，自动刷新会打乱偏移）
  autoRefreshTimer = setInterval(() => {
    if (!searchKeyword.value && currentPage.value === 1) load(true);
  }, 5000);
});
onBeforeUnmount(() => {
  if (autoRefreshTimer) clearInterval(autoRefreshTimer);
  if (debounceTimer) clearTimeout(debounceTimer);
});
</script>
