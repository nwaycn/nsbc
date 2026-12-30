<template>
  <div>
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-chart-pie"></i></span>
      <h2 class="ui-page-title">{{ t('Financial report') }}</h2>
      <div class="text-xs text-gray-500">
        {{ t('Timezone') }}: Asia/Shanghai ·
        {{ t('Cards use current filters, excluding the time range') }}
      </div>
    </div>

    <!-- 筛选：时间范围 + 账户 / 方向 / 中继 / 规则（§7.1） -->
    <div class="flex flex-wrap items-end gap-2 mb-3 p-3 bg-gray-50 rounded-lg text-xs">
      <label class="flex flex-col gap-1">
        <span class="text-gray-500">{{ t('Start date') }}</span>
        <input type="date" v-model="f.fromDate" class="px-2 py-1 border rounded">
      </label>
      <label class="flex flex-col gap-1">
        <span class="text-gray-500">{{ t('End date') }}</span>
        <input type="date" v-model="f.toDate" class="px-2 py-1 border rounded">
      </label>
      <label class="flex flex-col gap-1">
        <span class="text-gray-500">{{ t('Billing account') }}</span>
        <input v-model="f.accountKey" :placeholder="t('comma separated')" class="px-2 py-1 border rounded w-36">
      </label>
      <label class="flex flex-col gap-1">
        <span class="text-gray-500">{{ t('Source direction') }}</span>
        <select v-model="f.dir" class="px-2 py-1 border rounded">
          <option value="">{{ t('All directions') }}</option>
          <option value="inbound">inbound</option>
          <option value="outbound">outbound</option>
        </select>
      </label>
      <label class="flex flex-col gap-1">
        <span class="text-gray-500">{{ t('Inbound trunk') }}</span>
        <input v-model="f.trunkIn" :placeholder="t('comma separated')" class="px-2 py-1 border rounded w-32">
      </label>
      <label class="flex flex-col gap-1">
        <span class="text-gray-500">{{ t('Outbound trunk') }}</span>
        <input v-model="f.trunkOut" :placeholder="t('comma separated')" class="px-2 py-1 border rounded w-32">
      </label>
      <label class="flex flex-col gap-1">
        <span class="text-gray-500">{{ t('Dialplan rule') }}</span>
        <input v-model="f.ruleId" :placeholder="t('0 = no rule')" class="px-2 py-1 border rounded w-28">
      </label>
      <el-button type="primary" size="small" :loading="loading" @click="reload">
        <i class="fa-solid fa-magnifying-glass"></i> {{ t('Query') }}
      </el-button>
      <el-button size="small" @click="resetFilters">
        <i class="fa-solid fa-rotate-left"></i> {{ t('Reset') }}
      </el-button>
    </div>

    <div v-if="error" class="text-red-500 text-xs mb-3">⚠ {{ error }}</div>

    <!-- 收入汇总卡片（绝对时间窗，不受时间范围影响） -->
    <div class="grid grid-cols-2 md:grid-cols-3 xl:grid-cols-5 gap-3 mb-4">
      <div v-for="card in cards" :key="card.key"
        class="rounded-lg border border-gray-200 bg-white p-3 shadow-sm">
        <div class="text-xs text-gray-500 flex items-center justify-between">
          <span>{{ card.label }}</span>
          <span class="text-[10px] text-gray-400">{{ card.range }}</span>
        </div>
        <div class="text-lg font-semibold text-amber-700 mt-1">{{ fmtYuan(card.revenue_uc) }}</div>
        <div class="text-[11px] text-gray-500 mt-1">
          {{ t('Answered') }} {{ card.answered_calls }} · {{ fmtSec(card.billsec_sum) }}
        </div>
      </div>
    </div>

    <!-- 时间趋势（按日） -->
    <div class="rounded-lg border border-gray-200 bg-white p-3 mb-4">
      <div class="flex items-center justify-between mb-2">
        <div class="text-sm font-medium text-gray-700">{{ t('Daily trend') }}</div>
        <div class="text-[11px] text-gray-400">{{ t('Revenue (CNY) / answered calls') }}</div>
      </div>
      <div v-if="!trend.length" class="text-xs text-gray-400 py-4 text-center">{{ t('No data') }}</div>
      <div v-else class="space-y-1">
        <div v-for="p in trend" :key="p.date" class="flex items-center gap-2 text-[11px]">
          <span class="w-20 text-gray-500 font-mono">{{ p.date }}</span>
          <div class="flex-1 bg-gray-100 rounded h-3 relative">
            <div class="bg-amber-400 h-3 rounded" :style="{ width: barWidth(p.revenue_uc) }"></div>
          </div>
          <span class="w-24 text-right text-amber-700 font-mono">{{ fmtYuan(p.revenue_uc) }}</span>
          <span class="w-16 text-right text-gray-500">{{ p.answered_calls }}</span>
        </div>
      </div>
    </div>

    <!-- 排行 Tab -->
    <div class="rounded-lg border border-gray-200 bg-white p-3">
      <div class="flex items-center justify-between mb-2">
        <div class="flex gap-1 bg-gray-100 rounded-lg p-1">
          <button v-for="tab in tabs" :key="tab.key"
            :class="['px-3 py-1 text-xs rounded-md transition-colors',
                     activeTab === tab.key ? 'bg-white shadow text-blue-700 font-medium' : 'text-gray-500 hover:text-gray-700']"
            @click="activeTab = tab.key">
            {{ tab.label }}
          </button>
        </div>
        <el-button size="small" @click="exportCsv">
          <i class="fa-solid fa-file-csv"></i> {{ t('Export CSV') }}
        </el-button>
      </div>

      <!-- 入中继 / 出中继 -->
      <div v-if="activeTab === 'trunk-in' || activeTab === 'trunk-out'">
        <table class="live-table w-full text-sm border-collapse">
          <thead><tr class="bg-gray-50 border-b">
            <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Trunk') }}</th>
            <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Trunk direction') }}</th>
            <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Total CDRs') }}</th>
            <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Answered') }}</th>
            <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Billable seconds') }}</th>
            <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Revenue (CNY)') }}</th>
          </tr></thead>
          <tbody>
            <tr v-for="(r, i) in trunkRows" :key="i" class="border-b">
              <td class="px-3 py-2 text-xs font-mono">{{ r.trunk_name || t('Unknown trunk') }}</td>
              <td class="px-3 py-2 text-xs">{{ r.trunk_dir }}</td>
              <td class="px-3 py-2 text-xs text-right">{{ r.total_calls }}</td>
              <td class="px-3 py-2 text-xs text-right">{{ r.answered_calls }}</td>
              <td class="px-3 py-2 text-xs text-right">{{ r.billsec_sum }}</td>
              <td class="px-3 py-2 text-xs text-right font-mono text-amber-700">{{ fmtYuan(r.revenue_uc) }}</td>
            </tr>
            <tr v-if="!trunkRows.length"><td colspan="6" class="text-center text-gray-400 py-6 text-xs">{{ t('No data') }}</td></tr>
          </tbody>
        </table>
        <div class="text-[11px] text-gray-400 mt-2">
          {{ t('Historical calls without trunk columns are back-derived from trunk + dir') }}
        </div>
      </div>

      <table v-else-if="activeTab === 'rule'" class="live-table w-full text-sm border-collapse">
        <thead><tr class="bg-gray-50 border-b">
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Rule') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Match expression') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Total CDRs') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Answered') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Billable seconds') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Revenue (CNY)') }}</th>
        </tr></thead>
        <tbody>
          <tr v-for="r in ruleRows" :key="r.rule_id" class="border-b">
            <td class="px-3 py-2 text-xs">{{ ruleLabel(r) }}</td>
            <td class="px-3 py-2 text-xs font-mono text-gray-500">{{ r.match_expr || '-' }}</td>
            <td class="px-3 py-2 text-xs text-right">{{ r.total_calls }}</td>
            <td class="px-3 py-2 text-xs text-right">{{ r.answered_calls }}</td>
            <td class="px-3 py-2 text-xs text-right">{{ r.billsec_sum }}</td>
            <td class="px-3 py-2 text-xs text-right font-mono text-amber-700">{{ fmtYuan(r.revenue_uc) }}</td>
          </tr>
          <tr v-if="!ruleRows.length"><td colspan="6" class="text-center text-gray-400 py-6 text-xs">{{ t('No data') }}</td></tr>
        </tbody>
      </table>

      <!-- 账户 -->
      <table v-else-if="activeTab === 'account'" class="live-table w-full text-sm border-collapse">
        <thead><tr class="bg-gray-50 border-b">
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Account') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600" :title="t('Current balance, not a period value')">{{ t('Current balance') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Revenue (CNY)') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600" :title="t('Net top-up, may be negative')">{{ t('Top-up') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Refund') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600" :title="t('Negative = decrease / Positive = increase')">{{ t('Adjustment') }}</th>
        </tr></thead>
        <tbody>
          <tr v-for="r in accountRows" :key="r.account_key" class="border-b">
            <td class="px-3 py-2 text-xs font-mono">{{ r.account_key }}<span class="text-gray-400 ml-1">{{ r.display_name || '' }}</span></td>
            <td class="px-3 py-2 text-xs text-right font-mono">{{ fmtYuan(r.balance_current_uc) }}</td>
            <td class="px-3 py-2 text-xs text-right font-mono text-amber-700">{{ fmtYuan(r.revenue_uc) }}</td>
            <td class="px-3 py-2 text-xs text-right font-mono">{{ fmtYuan(r.topup_uc) }}</td>
            <td class="px-3 py-2 text-xs text-right font-mono">{{ fmtYuan(r.refund_uc) }}</td>
            <td class="px-3 py-2 text-xs text-right font-mono">{{ fmtYuan(r.adjust_uc) }}</td>
          </tr>
          <tr v-if="!accountRows.length"><td colspan="6" class="text-center text-gray-400 py-6 text-xs">{{ t('No data') }}</td></tr>
        </tbody>
      </table>

      <!-- 费率组 -->
      <table v-else-if="activeTab === 'rate-plan'" class="live-table w-full text-sm border-collapse">
        <thead><tr class="bg-gray-50 border-b">
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Rate plan') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Prefix') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Direction') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Cycles') }}</th>
          <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Revenue (CNY)') }}</th>
        </tr></thead>
        <tbody>
          <tr v-for="(r, i) in rateRows" :key="i" class="border-b">
            <td class="px-3 py-2 text-xs">{{ r.plan_name || ('#' + r.rate_plan_id) }}</td>
            <td class="px-3 py-2 text-xs font-mono">{{ r.matched_prefix || '-' }}</td>
            <td class="px-3 py-2 text-xs">{{ r.dir || '-' }}</td>
            <td class="px-3 py-2 text-xs text-right">{{ r.cycles_sum }}</td>
            <td class="px-3 py-2 text-xs text-right font-mono text-amber-700">{{ fmtYuan(r.revenue_uc) }}</td>
          </tr>
          <tr v-if="!rateRows.length"><td colspan="5" class="text-center text-gray-400 py-6 text-xs">{{ t('No data') }}</td></tr>
        </tbody>
      </table>

      <!-- 对账 -->
      <div v-else class="text-xs space-y-2">
        <div class="grid grid-cols-1 md:grid-cols-3 gap-3">
          <div class="rounded border border-gray-200 p-3">
            <div class="text-gray-500">{{ t('CDR revenue') }}</div>
            <div class="text-base font-semibold text-amber-700">{{ fmtYuan(rc.cdr_revenue_uc || 0) }}</div>
          </div>
          <div class="rounded border border-gray-200 p-3">
            <div class="text-gray-500">{{ t('Ledger revenue') }}</div>
            <div class="text-base font-semibold text-blue-700">{{ fmtYuan(rc.ledger_revenue_uc || 0) }}</div>
          </div>
          <div class="rounded border p-3" :class="diffClass">
            <div class="text-gray-500">{{ t('Difference') }}</div>
            <div class="text-base font-semibold">{{ fmtYuan(rc.diff_uc || 0) }}</div>
          </div>
        </div>
        <div class="text-gray-500">
          {{ t('Difference comes from unfinished P0 #8/#10 compensation, not a report bug') }}
        </div>
        <div class="text-gray-500">
          {{ t('Estimated trunk calls') }}: {{ rc.estimated_trunk_calls || 0 }} ·
          {{ t('Unknown trunk calls') }}: {{ rc.unknown_trunk_calls || 0 }} ·
          {{ t('Unparsed time rows') }}: {{ rc.unparsed_time_rows || 0 }}
        </div>
      </div>
    </div>
  </div>
</template>

<script setup>
import { ref, reactive, computed, onMounted } from 'vue';
import { ElMessage } from 'element-plus';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const loading = ref(false);
const error = ref(null);

function ymd(d) {
  const p = (n) => String(n).padStart(2, '0');
  return d.getFullYear() + '-' + p(d.getMonth() + 1) + '-' + p(d.getDate());
}
const todayStr = ymd(new Date());
const weekAgoStr = ymd(new Date(Date.now() - 6 * 86400000));

const f = reactive({
  fromDate: weekAgoStr,
  toDate: todayStr,
  accountKey: '',
  dir: '',
  trunkIn: '',
  trunkOut: '',
  ruleId: '',
});

const summary = ref(null);
const trend = ref([]);
const trunkIn = ref([]);
const trunkOut = ref([]);
const ruleRows = ref([]);
const accountRows = ref([]);
const rateRows = ref([]);
const rc = ref({});

const activeTab = ref('trunk-in');
const tabs = computed(() => ([
  { key: 'trunk-in', label: t('Inbound trunk') },
  { key: 'trunk-out', label: t('Outbound trunk') },
  { key: 'rule', label: t('Dialplan rule') },
  { key: 'account', label: t('Account') },
  { key: 'rate-plan', label: t('Rate plan') },
  { key: 'reconcile', label: t('Reconciliation') },
]));

const trunkRows = computed(() => (activeTab.value === 'trunk-out' ? trunkOut.value : trunkIn.value));

const cards = computed(() => {
  const s = summary.value || {};
  const mk = (k, label) => {
    const w = s[k] || {};
    return {
      key: k,
      label,
      range: w.from_ms ? fmtRange(w.from_ms, w.to_ms) : '',
      revenue_uc: w.revenue_uc || 0,
      answered_calls: w.answered_calls || 0,
      billsec_sum: w.billsec_sum || 0,
    };
  };
  return [
    mk('total', t('Selected range')),
    mk('today', t('Today')),
    mk('yesterday', t('Yesterday')),
    mk('week', t('This week')),
    mk('month', t('This month')),
  ];
});

const diffClass = computed(() => {
  const d = rc.value.diff_uc || 0;
  if (d > 0) return 'border-yellow-300 bg-yellow-50';
  if (d < 0) return 'border-red-300 bg-red-50';
  return 'border-green-300 bg-green-50';
});

function dateToMs(s) {
  if (!s) return null;
  const ms = new Date(s + 'T00:00:00').getTime();
  return Number.isFinite(ms) ? ms : null;
}

// 左闭右开：to 取次日 00:00
function rangeParams() {
  const from = dateToMs(f.fromDate);
  const to = dateToMs(f.toDate);
  if (from == null || to == null) return null;
  return { from_ms: from, to_ms: to + 86400000 };
}

function baseParams() {
  const rp = rangeParams();
  if (!rp) return null;
  const p = new URLSearchParams();
  p.set('from_ms', rp.from_ms);
  p.set('to_ms', rp.to_ms);
  if (f.accountKey) p.set('account_key', f.accountKey);
  if (f.dir) p.set('dir', f.dir);
  if (f.trunkIn) p.set('trunk_in', f.trunkIn);
  if (f.trunkOut) p.set('trunk_out', f.trunkOut);
  if (f.ruleId !== '' && f.ruleId != null) p.set('rule_id', f.ruleId);
  return p;
}

async function load() {
  const p = baseParams();
  if (!p) {
    ElMessage.warning(t('Please choose the time range'));
    return;
  }
  loading.value = true;
  error.value = null;
  const q = p.toString();
  // 逐块独立加载：单个接口失败不能把整页拖成空白（对账/排行各区块互相独立）
  const tasks = [
    ['summary', API.get('/report/summary?' + q)],
    ['trend', API.get('/report/trend?' + q)],
    ['trunk-in', API.get('/report/trunk-ranking?' + q + '&trunk_dir=inbound&limit=20')],
    ['trunk-out', API.get('/report/trunk-ranking?' + q + '&trunk_dir=outbound&limit=20')],
    ['rule', API.get('/report/rule-ranking?' + q + '&limit=20')],
    ['account', API.get('/report/account-ranking?' + q + '&limit=20')],
    ['rate-plan', API.get('/report/rate-plan-ranking?' + q + '&limit=20')],
    ['reconcile', API.get('/report/reconcile?' + q)],
  ];
  const results = await Promise.allSettled(tasks.map((x) => x[1]));
  const failed = [];
  const data = {};
  results.forEach((r, i) => {
    const key = tasks[i][0];
    if (r.status === 'fulfilled') {
      data[key] = r.value;
    } else {
      failed.push(key);
    }
  });

  if (data.summary) summary.value = data.summary;
  if (data.trend) trend.value = data.trend.items || [];
  if (data['trunk-in']) trunkIn.value = data['trunk-in'].items || [];
  if (data['trunk-out']) trunkOut.value = data['trunk-out'].items || [];
  if (data.rule) ruleRows.value = data.rule.items || [];
  if (data.account) accountRows.value = data.account.items || [];
  if (data['rate-plan']) rateRows.value = data['rate-plan'].items || [];
  if (data.reconcile) rc.value = data.reconcile.reconcile || {};

  if (failed.length) {
    error.value = t('Partial data failed') + ': ' + failed.join(', ');
  }
  loading.value = false;
}

function reload() {
  load();
}

function resetFilters() {
  f.fromDate = weekAgoStr;
  f.toDate = todayStr;
  f.accountKey = '';
  f.dir = '';
  f.trunkIn = '';
  f.trunkOut = '';
  f.ruleId = '';
  load();
}

// 微元 → 元 4 位
function fmtYuan(uc) {
  const n = Number(uc || 0) / 1000000;
  return n.toLocaleString('zh-CN', { minimumFractionDigits: 4, maximumFractionDigits: 4 });
}
function fmtSec(s) {
  const v = Number(s || 0);
  if (v < 60) return v + 's';
  const m = Math.floor(v / 60);
  return m + 'm' + (v % 60) + 's';
}
function fmtRange(from, to) {
  const d = (ms) => {
    const x = new Date(ms);
    const p = (n) => String(n).padStart(2, '0');
    return p(x.getMonth() + 1) + '-' + p(x.getDate());
  };
  return d(from) + '~' + d(to);
}
function barWidth(rev) {
  const max = Math.max(1, ...trend.value.map((x) => Number(x.revenue_uc || 0)));
  const pct = Math.max(1, Math.round((Number(rev || 0) / max) * 100));
  return pct + '%';
}
function ruleLabel(r) {
  if (!r.rule_id) return t('No rule matched');
  if (r.rule_name) return r.rule_name;
  return '#' + r.rule_id;
}

// 聚合表导出（明细导出在「话单记录」页）
async function exportCsv() {
  const p = baseParams();
  if (!p) return;
  let type = '';
  if (activeTab.value === 'trunk-in' || activeTab.value === 'trunk-out') type = 'trunk-ranking';
  else if (activeTab.value === 'rule') type = 'rule-ranking';
  else if (activeTab.value === 'account') type = 'account-ranking';
  else if (activeTab.value === 'rate-plan') type = 'rate-plan-ranking';
  else {
    ElMessage.info(t('Reconciliation is not exportable'));
    return;
  }
  p.set('type', type);
  if (type === 'trunk-ranking') {
    p.set('trunk_dir', activeTab.value === 'trunk-out' ? 'outbound' : 'inbound');
  }
  try {
    const res = await fetch('/api/v1/report/export?' + p.toString(), {
      headers: API.headers(false),
    });
    if (!res.ok) throw new Error('HTTP ' + res.status);
    const blob = await res.blob();
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = 'report_' + type + '.csv';
    a.click();
    URL.revokeObjectURL(url);
  } catch (e) {
    ElMessage.error((e && e.message) || String(e));
  }
}

onMounted(load);
</script>
