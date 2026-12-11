<template>
  <div>
    <!-- ==== 顶部：计费启停 + 状态卡片 ==== -->
    <div class="grid grid-cols-1 md:grid-cols-4 gap-4 mb-6">
      <!-- 启停开关卡片 -->
      <div class="bg-white rounded-lg border border-gray-200 p-4 md:col-span-2">
        <div class="flex items-center justify-between">
          <div>
            <div class="flex items-center gap-2">
              <span class="ui-page-icon"><i class="fa-solid fa-chart-line"></i></span>
              <h2 class="ui-page-title">{{ t('Billing') }}</h2>
            </div>
            <p class="text-xs text-gray-500 mt-1">{{ t('Phase 2 · L4v2+L4v3 tick · L5 OVERDRAWN kill') }}</p>
          </div>
          <label class="flex items-center gap-3 cursor-pointer select-none">
            <span class="text-sm font-medium" :class="billingEnabled ? 'text-green-600' : 'text-gray-400'">
              {{ billingEnabled ? t('● Enabled') : t('○ Disabled') }}
            </span>
            <input type="checkbox" class="sr-only peer" :checked="billingEnabled" :disabled="switchBusy"
                   @change="toggleBilling($event.target.checked)">
            <div class="relative w-14 h-7 bg-gray-300 peer-checked:bg-green-500 rounded-full transition-colors
                        after:content-[''] after:absolute after:top-0.5 after:left-0.5 after:bg-white
                        after:rounded-full after:h-6 after:w-6 after:shadow after:transition-all
                        peer-checked:after:translate-x-7
                        disabled:opacity-50 disabled:cursor-not-allowed"></div>
          </label>
        </div>
        <div v-if="switchMsg" class="mt-3 text-xs" :class="switchMsgOk ? 'text-green-600' : 'text-orange-600'">
          {{ switchMsg }}
        </div>
        <div class="mt-3 flex gap-4 text-xs text-gray-500">
          <router-link to="/rates" class="hover:text-blue-600"><i class="fa-solid fa-coins"></i> {{ t('Rates →') }}</router-link>
          <router-link to="/balances" class="hover:text-blue-600"><i class="fa-solid fa-wallet"></i> {{ t('Balances →') }}</router-link>
          <router-link to="/transcode" class="hover:text-blue-600"><i class="fa-solid fa-microphone"></i> {{ t('Media sessions →') }}</router-link>
        </div>
      </div>

      <!-- 活跃 reservation -->
      <div class="bg-white rounded-lg border border-gray-200 p-4">
        <div class="text-xs text-gray-500 mb-1">{{ t('Active reservations') }}</div>
        <div class="text-2xl font-bold" :class="resvTotal > 0 ? 'text-blue-600' : 'text-gray-400'">{{ resvTotal }}</div>
        <div class="text-xs text-gray-400 mt-1">{{ t('Refresh every 5s') }}</div>
      </div>

      <!-- 总预占金额 -->
      <div class="bg-white rounded-lg border border-gray-200 p-4">
        <div class="text-xs text-gray-500 mb-1">{{ t('Total reserved') }}</div>
        <div class="text-2xl font-bold" :class="totalReserved > 0 ? 'text-orange-600' : 'text-gray-400'">
          {{ (totalReserved / 1000000).toFixed(2) }}
          <span class="text-sm font-normal">元</span>
        </div>
        <div class="text-xs text-gray-400 mt-1">{{ t('Cumulative reserved_uc / 1e6') }}</div>
      </div>
    </div>

    <!-- ==== 活跃 Reservation 表格 ==== -->
    <div class="bg-white rounded-lg border border-gray-200">
      <div class="flex items-center justify-between px-4 py-3 border-b">
        <h3 class="font-semibold text-gray-700"><i class="fa-solid fa-list-check text-blue-500"></i> {{ t('Active call reservations') }}</h3>
        <div class="flex items-center gap-3">
          <span class="text-xs text-gray-400" v-if="!enabledLoadError">
            <span v-if="billingEnabled">{{ t('Billing enabled · tick running') }}</span>
            <span v-else>{{ t('Billing disabled · tick bypassed') }}</span>
          </span>
          <el-input v-model="resvKeyword" size="small" style="width:220px"
            :placeholder="t('Search call/account...')" clearable>
            <template #prefix><i class="fa-solid fa-magnifying-glass text-gray-400"></i></template>
          </el-input>
          <button @click="resvPage = 1; loadReservations()" class="text-xs px-2 py-1 rounded border hover:bg-gray-50"
                  :disabled="resvLoading">
            <i class="fa-solid fa-rotate-right" :class="{ 'animate-spin': resvLoading }"></i> {{ t('Refresh') }}
          </button>
        </div>
      </div>
      <div v-if="resvLoading && !resvRows.length" class="p-8 text-center text-gray-400">{{ t('Loading...') }}</div>
      <div v-else-if="resvError" class="p-6 text-center text-red-500">⚠ {{ resvError }}</div>
      <div v-else-if="!filteredResvRows.length" class="p-12 text-center text-gray-400">
        <i class="fa-solid fa-phone-slash text-4xl mb-3 opacity-30"></i>
        <div>{{ resvKeyword ? t('No matching reservations') : t('No active call reservations') }}</div>
        <div class="text-xs mt-1">{{ t('Once calls start, the L4 tick shows the live reservation of every call') }}</div>
      </div>
            <div v-else class="table-scroll">
        <table class="live-table w-full text-sm border-collapse min-w-[920px]">
        <thead><tr class="bg-gray-50 border-b">
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('ID') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Call-ID') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Accounts') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Billsec') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Reserved') }} (元)</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Called') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Trunk') }}</th>
        </tr></thead>
        <tbody>
          <tr v-for="(row, idx) in pagedResvRows" :key="idx" class="border-b ">
            <td class="px-3 py-2 text-gray-400 font-mono text-xs">{{ row.id }}</td>
            <td class="px-3 py-2 font-mono text-xs text-blue-700">{{ truncate(row.call, 20) }}</td>
            <td class="px-3 py-2 text-xs">
              <span class="px-1.5 py-0.5 rounded bg-gray-100 text-gray-700 font-mono">{{ truncate(row.acct, 28) }}</span>
            </td>
            <td class="px-3 py-2 text-right font-mono">{{ row.billsec }}s</td>
            <td class="px-3 py-2 text-right font-mono font-semibold"
                :class="row.reserved_uc > 500000 ? 'text-orange-600' : 'text-gray-700'">
              {{ (row.reserved_uc / 1000000).toFixed(2) }}
            </td>
            <td class="px-3 py-2 font-mono text-xs">{{ row.called || '-' }}</td>
            <td class="px-3 py-2 text-right text-gray-500">{{ row.trunk_id || '-' }}</td>
          </tr>
        </tbody>
      </table>
      </div>
      <!-- Reservations 分页器 -->
      <div v-if="filteredResvRows.length > resvPageSize" class="flex justify-end px-4 pb-3">
        <el-pagination v-model:current-page="resvPage" :page-size="resvPageSize" :total="filteredResvRows.length"
          layout="total, prev, pager, next" small background></el-pagination>
      </div>
    </div>
  </div>
</template>

<script setup>
import { ref, computed, watch, onMounted, onBeforeUnmount } from 'vue';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';
import { isCoreOfflineError } from '@/utils/formatters.js';

// 旧版：web/static/js/pages-live.js:999 app.component('billing-page', {...})
const billingEnabled = ref(false);
const switchBusy = ref(false);     // API 调用锁
const switchMsg = ref('');
const switchMsgOk = ref(true);
const enabledLoadError = ref(null);

const resvRows = ref([]);
const resvTotal = ref(0);
const resvLoading = ref(false);
const resvError = ref(null);
const resvKeyword = ref('');
const resvPage = ref(1);
const resvPageSize = ref(50);
let resvTimer = null;
let resvInflight = false;

// 前端过滤 + 分页
const filteredResvRows = computed(() => {
  const kw = (resvKeyword.value || '').trim().toLowerCase();
  if (!kw) return resvRows.value;
  return resvRows.value.filter((r) => {
    const hay = [r.call, r.acct, r.called, r.trunk_id]
      .filter((v) => v != null).join(' ').toLowerCase();
    return hay.includes(kw);
  });
});
const pagedResvRows = computed(() => {
  const start = (resvPage.value - 1) * resvPageSize.value;
  return filteredResvRows.value.slice(start, start + resvPageSize.value);
});
watch(resvKeyword, () => { resvPage.value = 1; });

// 计算汇总
const totalReserved = computed(() =>
  resvRows.value.reduce((s, r) => s + (r.reserved_uc || 0), 0)
);

// === billing.enabled 读写 ===
async function loadEnabled() {
  try {
    const data = await API.get('/enabled');
    billingEnabled.value = !!data.enabled;
    enabledLoadError.value = null;
  } catch (e) {
    enabledLoadError.value = e.message;
    console.warn('[billing] enabled load failed:', e.message);
  }
}

async function toggleBilling(want) {
  // ★ 开关的勾选状态直接绑定 billingEnabled（真实状态），不再用另一个「视觉 state」。
  //   原来 v-model="switchLoading" 而 switchLoading 初始为 false、从不跟 loadEnabled() 同步
  //   ⇒ 计费明明开着，拨杆却显示关；点一下还会拿 switchLoading 当「期望值」，
  //   结果与真实状态完全对不上。
  if (switchBusy.value) return;
  want = !!want;
  switchBusy.value = true;
  switchMsg.value = '';
  try {
    await API.put('/enabled', { enabled: want });
    billingEnabled.value = want;
    switchMsg.value = want
      ? t('✓ Billing enabled (hot switch applied, the tick starts within 3s)')
      : t('✓ Billing disabled (reserve, settle and tick are all bypassed)');
    switchMsgOk.value = true;
  } catch (e) {
    // billingEnabled 只在 API 成功后改 ⇒ 失败时拨杆自动回到原状态，不需要手工回滚
    switchMsg.value = t('✗ Switch failed: ') + e.message;
    switchMsgOk.value = false;
  } finally {
    switchBusy.value = false;
  }
}

// === reservations 刷新 ===
async function loadReservations(silent) {
  if (resvInflight) return;
  resvInflight = true;
  if (silent !== true) { resvLoading.value = true; resvError.value = null; }
  try {
    const data = await API.get('/reservations/core');
    resvRows.value = data.reservations || [];
    resvTotal.value = data.total || resvRows.value.length;
  } catch (e) {
    if (!isCoreOfflineError(e.message)) resvError.value = e.message;
  } finally {
    resvInflight = false;
    if (silent !== true) resvLoading.value = false;
  }
}

function truncate(s, n) { return s && s.length > n ? s.slice(0, n) + '…' : s || '-'; }

onMounted(() => {
  loadEnabled();
  loadReservations();
  resvTimer = setInterval(() => loadReservations(true), 5000);
});
onBeforeUnmount(() => clearInterval(resvTimer));
</script>
