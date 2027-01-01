<template>
  <div>
    <!-- 标题栏 + Tab 切换（全部/正常/恶意） -->
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-file-lines"></i></span><h2 class="ui-page-title">{{ t(' Recent call records') }}</h2>
      <div class="flex items-center gap-4">
        <!-- Tab 切换 -->
        <div class="flex gap-1 bg-gray-100 rounded-lg p-1" role="tablist">
          <button v-for="tab in tabs" :key="tab.key"
            @click="activeTab = tab.key; currentPage = 1; load()"
            :class="[
              'px-3 py-1 text-xs rounded-md transition-colors',
              activeTab === tab.key ? 'bg-white shadow text-blue-700 font-medium' : 'text-gray-500 hover:text-gray-700'
            ]">
            {{ tab.icon }} {{ tab.label }}
          </button>
        </div>
        <!-- 总数 & 自动刷新 -->
        <div class="text-xs text-gray-500">
          {{ t('Total') }} {{ total }} · {{ t('refresh every 10s') }}
        </div>
        <el-button size="small" @click="exportCsv">
          <i class="fa-solid fa-file-csv"></i> {{ t('Export CSV') }}
        </el-button>
      </div>
    </div>

    <!-- 搜索面板 -->
    <div class="flex flex-wrap gap-2 mb-3 p-3 bg-gray-50 rounded-lg text-xs">
      <input v-model="q.caller" @keyup.enter="currentPage = 1; load()"
        :placeholder="t('Caller')" class="px-2 py-1 border rounded w-28">
      <input v-model="q.callee" @keyup.enter="currentPage = 1; load()"
        :placeholder="t('Callee')" class="px-2 py-1 border rounded w-28">
      <input v-model="q.call_id" @keyup.enter="currentPage = 1; load()"
        :placeholder="t('Call-ID')" class="px-2 py-1 border rounded w-40">
      <input v-model="q.from_ip" @keyup.enter="currentPage = 1; load()"
        :placeholder="t('Source IP')" class="px-2 py-1 border rounded w-32">
      <!-- 需求 V1.2：多维搜索（时间/账户/方向/中继/规则/费用/是否接通） -->
      <input type="date" v-model="q.from_date" @change="currentPage = 1; load()"
        class="px-2 py-1 border rounded" :title="t('Start date')">
      <input type="date" v-model="q.to_date" @change="currentPage = 1; load()"
        class="px-2 py-1 border rounded" :title="t('End date')">
      <input v-model="q.account_key" @keyup.enter="currentPage = 1; load()"
        :placeholder="t('Billing account')" class="px-2 py-1 border rounded w-32">
      <select v-model="q.dir" @change="currentPage = 1; load()" class="px-2 py-1 border rounded"
        :title="t('Source direction')">
        <option value="">{{ t('All directions') }}</option>
        <option value="inbound">inbound</option>
        <option value="outbound">outbound</option>
      </select>
      <input v-model="q.trunk_in" @keyup.enter="currentPage = 1; load()"
        :placeholder="t('Inbound trunk')" class="px-2 py-1 border rounded w-28">
      <input v-model="q.trunk_out" @keyup.enter="currentPage = 1; load()"
        :placeholder="t('Outbound trunk')" class="px-2 py-1 border rounded w-28">
      <input type="number" v-model.number="q.rule_id" @keyup.enter="currentPage = 1; load()"
        :placeholder="t('Rule ID (0=miss)')" class="px-2 py-1 border rounded w-28 text-center">
      <select v-model="q.answered" @change="currentPage = 1; load()" class="px-2 py-1 border rounded">
        <option value="">{{ t('All calls') }}</option>
        <option value="true">{{ t('Answered only') }}</option>
        <option value="false">{{ t('Unanswered only') }}</option>
      </select>
      <span class="flex items-center gap-1">
        <input type="number" v-model.number="q.charge_min" :placeholder="t('Min fee')" class="px-2 py-1 border rounded w-20 text-center">
        <span class="text-gray-300">-</span>
        <input type="number" v-model.number="q.charge_max" :placeholder="t('Max fee')" class="px-2 py-1 border rounded w-20 text-center">
        <span class="text-gray-400">CNY</span>
      </span>
      <select v-model="q.disposition" @change="currentPage = 1; load()" class="px-2 py-1 border rounded">
        <option value="">{{ t('All disposition') }}</option>
        <option value="answered">{{ t('Answered') }}</option>
        <option value="failed">{{ t('Failed') }}</option>
        <option value="busy">{{ t('Busy') }}</option>
        <option value="noanswer">{{ t('No Answer') }}</option>
      </select>
      <span class="flex items-center gap-1">
        <input type="number" v-model.number="q.duration_min" :placeholder="t('min')" class="px-2 py-1 border rounded w-16 text-center">
        <span class="text-gray-400">s</span>
        <span class="text-gray-300">-</span>
        <input type="number" v-model.number="q.duration_max" :placeholder="t('max')" class="px-2 py-1 border rounded w-16 text-center">
        <span class="text-gray-400">s</span>
      </span>
      <select v-model="sortBy" @change="currentPage = 1; load()" class="px-2 py-1 border rounded">
        <option value="start_time">{{ t('Sort by start time') }}</option>
        <option value="duration">{{ t('Sort by duration') }}</option>
        <option value="answer_time">{{ t('Sort by answer time') }}</option>
        <option value="caller">{{ t('Sort by caller') }}</option>
        <option value="callee">{{ t('Sort by callee') }}</option>
      </select>
      <select v-model="sortDir" @change="currentPage = 1; load()" class="px-2 py-1 border rounded">
        <option value="desc">{{ t('Descending') }}</option>
        <option value="asc">{{ t('Ascending') }}</option>
      </select>
      <el-button type="primary" size="small" @click="currentPage = 1; load()">
        <i class="fa-solid fa-magnifying-glass"></i> {{ t('Search') }}
      </el-button>
      <button @click="resetFilters" class="px-3 py-1 border rounded hover:bg-gray-100">
        <i class="fa-solid fa-rotate-left"></i> {{ t('Reset') }}
      </button>
    </div>

    <!-- 加载/错误/空状态 -->
    <div v-if="loading" class="text-gray-400">{{ t('Loading...') }}</div>
    <div v-else-if="error" class="text-red-500">⚠ {{ error }}</div>
    <div v-else-if="!rows.length" class="text-center text-gray-400 py-12">{{ t('No CDRs yet') }}</div>

    <!-- 表格 -->
        <div v-else class="table-scroll">
      <table class="live-table table-sticky w-full text-sm border-collapse min-w-[1600px]">
      <thead><tr class="bg-gray-50 border-b">
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Caller') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Callee') }}</th>
        <!-- 双腿号码：bridge 场景（如 originate user/1004 &bridge(user/1005)）两个被叫都要看得到 -->
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('A-Leg Number') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('B-Leg Number') }}</th>
        <!-- 需求 V1.2 FR-CDR-12：计费方向（bill_inbound）+ 来源方向（dir）+ 中继分列 + 规则 -->
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Billing leg') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Source direction') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Inbound trunk') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Outbound trunk') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Dialplan rule') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Source IP') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('A-Codec') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('B-Codec') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Call-ID') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Start time') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Answer time') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Ringing time') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('End time') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Total duration') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Billing duration') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Cost (CNY)') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Billing account') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Disposition') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Threat') }}</th>
        <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Recording') }}</th>
      </tr></thead>
      <tbody>
        <tr v-for="(row, idx) in rows" :key="idx"
            :class="[
              'border-b ',
              row.is_malicious ? 'bg-red-50/40' : ''
            ]">
          <td class="px-3 py-2 font-mono text-xs">{{ row.caller || '-' }}</td>
          <td class="px-3 py-2 font-mono text-xs">{{ row.callee || '-' }}</td>
          <td class="px-3 py-2 font-mono text-xs">{{ row.a_leg_number || '-' }}</td>
          <td class="px-3 py-2 font-mono text-xs">{{ row.b_leg_number || '-' }}</td>
          <td class="px-3 py-2 text-xs">
            <span :class="{
              'text-blue-600': row.bill_inbound === 1,
              'text-purple-600': row.bill_inbound === 0,
              'text-gray-400': row.bill_inbound !== 0 && row.bill_inbound !== 1,
            }">{{ billLeg(row) }}</span>
          </td>
          <td class="px-3 py-2 text-xs">{{ row.dir || '-' }}</td>
          <td class="px-3 py-2 text-xs font-mono">{{ row.trunk_in || '-' }}</td>
          <td class="px-3 py-2 text-xs font-mono">{{ row.trunk_out || '-' }}</td>
          <td class="px-3 py-2 text-xs max-w-[160px] truncate" :title="ruleLabel(row)">{{ ruleLabel(row) }}</td>
          <td class="px-3 py-2 font-mono text-xs whitespace-nowrap"
              :class="row.is_malicious ? 'text-red-600 font-semibold' : 'text-blue-600'">
            <span>{{ srcIp(row) || '-' }}</span>
            <button v-if="srcIp(row)" @click="openBan(srcIp(row))"
              :title="t('Ban this IP')"
              class="ml-2 px-1.5 py-0.5 text-[10px] leading-none border border-red-300 text-red-600 rounded hover:bg-red-50 align-middle">
              <i class="fa-solid fa-ban"></i>
            </button>
          </td>
          <td class="px-3 py-2 font-mono text-xs">{{ getMeta(row, 'codec_a') || '-' }}</td>
          <td class="px-3 py-2 font-mono text-xs">{{ getMeta(row, 'codec_b') || '-' }}</td>
          <td class="px-3 py-2 font-mono text-[10px] text-gray-400 max-w-[120px] truncate" :title="row.call_id">{{ row.call_id || '-' }}</td>
          <td class="px-3 py-2 text-xs">{{ fmtIso(row.start_time) }}</td>
          <td class="px-3 py-2 text-xs">{{ fmtIso(row.answer_time) }}</td>
          <td class="px-3 py-2 text-xs text-gray-600">{{ ringTime(row.start_time, row.answer_time) }}</td>
          <td class="px-3 py-2 text-xs">{{ fmtIso(row.end_time) }}</td>
          <td class="px-3 py-2 text-xs">{{ row.duration_sec != null ? row.duration_sec + 's' : '-' }}</td>
          <td class="px-3 py-2 text-xs font-medium text-blue-700">{{ formatBillsec(row) }}</td>
          <!-- 计费快照：charge = unit_price_uc × ceil(billsec / billing_unit) -->
          <td class="px-3 py-2 text-xs font-mono text-amber-700">{{ fmtCost(row.charge_uc) }}</td>
          <td class="px-3 py-2 text-xs font-mono text-gray-500 max-w-[160px] truncate"
              :title="row.account_key || ''">{{ row.account_key || '-' }}</td>
          <td class="px-3 py-2 text-xs">
            <span :class="{
              'text-green-600': row.cause_text === 'answered' || row.cause_text === 'NORMAL_CLEARING',
              'text-yellow-600': row.cause_text === 'noanswer',
              'text-red-600': ['busy','failed'].includes(row.cause_text),
            }">{{ row.cause_text || '-' }}</span>
          </td>
          <!-- Threat 标记（REQ-SEC-005） -->
          <td class="px-3 py-2 text-xs">
            <template v-if="row.is_malicious">
              <span class="inline-flex items-center gap-1 px-2 py-0.5 bg-red-100 text-red-700 rounded-full text-[10px] font-medium">
                <i class="fa-solid fa-triangle-exclamation"></i>
                {{ row.threat_reason || t('malicious') }}
              </span>
            </template>
            <template v-else>
              <span class="text-gray-300">-</span>
            </template>
          </td>
          <td class="px-3 py-2 text-xs">
            <template v-if="getRecUrl(row)">
              <template v-if="recUrls[getRecUrl(row)]">
                <video v-if="isVideoRec(row)" :src="recUrls[getRecUrl(row)]" controls preload="none" class="h-20 align-middle"></video>
                <audio v-else :src="recUrls[getRecUrl(row)]" controls preload="none" class="h-6 align-middle"></audio>
                <a :href="recUrls[getRecUrl(row)]" :download="recName(row)" class="ml-2 text-blue-600 hover:underline">
                  <i class="fa-solid fa-download"></i>
                </a>
              </template>
              <button v-else @click="loadRec(row)" class="px-2 py-1 text-xs border rounded hover:bg-gray-50">
                <i class="fa-solid fa-volume-high"></i> {{ t('Recording') }}
              </button>
            </template>
            <template v-else>-</template>
          </td>
        </tr>
      </tbody>
    </table>
    </div>

    <!-- Pagination -->
    <div v-if="total > pageSize" class="flex items-center justify-between mt-3 text-xs text-gray-500">
      <div>{{ t('Total') }} {{ total }} · {{ t('Page size') }} {{ pageSize }}</div>
      <div class="flex items-center gap-1">
        <button @click="goPage(1)" :disabled="currentPage === 1" class="px-2 py-1 border rounded disabled:opacity-30">«</button>
        <button @click="goPage(currentPage - 1)" :disabled="currentPage === 1" class="px-2 py-1 border rounded disabled:opacity-30">‹</button>
        <span class="px-2">{{ currentPage }} / {{ totalPages }}</span>
        <button @click="goPage(currentPage + 1)" :disabled="currentPage === totalPages" class="px-2 py-1 border rounded disabled:opacity-30">›</button>
        <button @click="goPage(totalPages)" :disabled="currentPage === totalPages" class="px-2 py-1 border rounded disabled:opacity-30">»</button>
      </div>
    </div>

    <!-- 封禁来源 IP：支持子网掩码，永久生效（与安全中心一致） -->
    <el-dialog v-model="banDlg.visible" :title="t('Ban this IP')" width="420px">
      <div class="space-y-3">
        <div>
          <label class="block text-xs text-gray-500 mb-1">{{ t('IP Address') }}</label>
          <el-input v-model="banDlg.ip" size="small" :placeholder="t('e.g. 40.124.187.47')" />
        </div>
        <div>
          <label class="block text-xs text-gray-500 mb-1">{{ t('Mask (CIDR)') }}</label>
          <el-select v-model="banDlg.mask" size="small" style="width:100%">
            <el-option :label="t('/32 single host')" value="32"></el-option>
            <el-option :label="t('/24 256 hosts')" value="24"></el-option>
            <el-option :label="t('/16 65536 hosts')" value="16"></el-option>
            <el-option :label="t('/8 16.7M hosts')" value="8"></el-option>
          </el-select>
        </div>
        <div class="text-xs text-gray-500">
          {{ t('Target') }}：<span class="font-mono text-red-600">{{ banTarget }}</span>
          <span class="ml-1 text-gray-400">· {{ t('permanent until unban') }}</span>
        </div>
      </div>
      <template #footer>
        <el-button @click="banDlg.visible = false">{{ t('Cancel') }}</el-button>
        <el-button type="danger" :loading="banDlg.sending" :disabled="!banDlg.ip"
          @click="submitBan">{{ t('Ban Forever') }}</el-button>
      </template>
    </el-dialog>
  </div>
</template>

<script setup>
import { ref, reactive, computed, onMounted, onBeforeUnmount } from 'vue';
import { ElMessage } from 'element-plus';
import { useStorage } from '@vueuse/core';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';
import { fmtIso, isoMs, isCoreOfflineError } from '@/utils/formatters.js';

// 旧版：web/static/js/pages-live.js:293 app.component('cdrs-live', {...})
const rows = ref([]);
const total = ref(0);
const loading = ref(false);
const error = ref(null);
const pageSize = useStorage('nsbc.cdrs.pageSize', 20);
const currentPage = ref(1);
const totalPages = computed(() => Math.max(1, Math.ceil(total.value / pageSize.value)));
let timer = null;
let inflight = false; // in-flight 互斥
let pendingReload = false;    // 在途期间又来了新请求 → 记下来，当前这次跑完补一次
let pendingSilent = true;     // 补跑是否静默：只要有一次是非静默（用户操作），就必须显示 loading

// Tab 切换（REQ-SEC-005: malicious filter）
const tabs = computed(() => [
  { key: 'all', label: t('All records'), icon: '📋' },
  { key: 'normal', label: t('Normal'), icon: '✅' },
  { key: 'malicious', label: t('Malicious'), icon: '⚠️' },
]);
const activeTab = ref('all');

// 搜索条件
const q = reactive({
  caller: '',
  callee: '',
  call_id: '',
  from_ip: '',
  disposition: '',
  duration_min: null,
  duration_max: null,
  /* 需求 V1.2 增量条件 */
  from_date: '',
  to_date: '',
  account_key: '',
  dir: '',
  trunk_in: '',
  trunk_out: '',
  rule_id: null,
  answered: '',
  charge_min: null,
  charge_max: null,
});

// 日期（本地自然日）→ epoch ms；左闭右开：to 取次日 00:00
function dateToMs(s) {
  if (!s) return null;
  const d = new Date(s + 'T00:00:00');
  const ms = d.getTime();
  return Number.isFinite(ms) ? ms : null;
}

// 计费归属腿（bill_inbound）：1=入中继 / 0=出中继 / 其它=内部或未知
function billLeg(row) {
  if (row.bill_inbound === 1) return t('Inbound trunk');
  if (row.bill_inbound === 0) return t('Outbound trunk');
  return t('Internal / unbilled');
}

// 规则显示：未命中 / 规则名 / 规则#id（规则已删）
function ruleLabel(row) {
  if (!row.rule_id) return t('No rule matched');
  if (row.rule_name) return row.rule_name;
  return '#' + row.rule_id;
}

// 排序
const sortBy = ref('start_time');
const sortDir = ref('desc');

function resetFilters() {
  q.caller = ''; q.callee = ''; q.call_id = ''; q.from_ip = '';
  q.disposition = ''; q.duration_min = null; q.duration_max = null;
  q.from_date = ''; q.to_date = ''; q.account_key = ''; q.dir = '';
  q.trunk_in = ''; q.trunk_out = ''; q.rule_id = null; q.answered = '';
  q.charge_min = null; q.charge_max = null;
  activeTab.value = 'all';
  sortBy.value = 'start_time'; sortDir.value = 'desc';
  currentPage.value = 1;
  load();
}

function goPage(p) {
  currentPage.value = p;
  load();
}

function getMeta(row, key) {
  if (!row.metadata) return null;
  try {
    const m = typeof row.metadata === 'string' ? JSON.parse(row.metadata) : row.metadata;
    return m[key] || null;
  } catch (e) { return null; }
}

// 来源 IP：优先取 CDR 主字段，回落 metadata.from_ip（老记录可能只有 metadata）
function srcIp(row) {
  return row.from_ip || getMeta(row, 'from_ip') || '';
}

// 封禁来源 IP：写 blacklist（kind=deny / ip_cidr），永久生效。
// 支持子网掩码：默认 /32，可改 /24 /16 /8，IPv4 自动归零到网络地址。
// 与安全中心的手工永久封禁同一链路：C 侧 fence 立即生效 + 随 60s 同步入 nftables。
const banDlg = reactive({ visible: false, ip: '', mask: '32', sending: false });

function cidrOf(ip, mask) {
  const s = String(ip || '').trim();
  if (!s) return '';
  if (s.includes('/') || s.includes(':')) return s; // 已是 CIDR / IPv6
  const parts = s.split('.');
  if (parts.length !== 4) return s;
  const oct = parts.map((p) => Number(p));
  if (oct.some((v) => !Number.isInteger(v) || v < 0 || v > 255)) return s;
  const m = Number(mask);
  if (!Number.isInteger(m) || m < 0 || m > 32) return s;
  const bits = ((oct[0] << 24) | (oct[1] << 16) | (oct[2] << 8) | oct[3]) >>> 0;
  const mm = m === 0 ? 0 : (0xffffffff << (32 - m)) >>> 0;
  const net = (bits & mm) >>> 0;
  return [(net >>> 24) & 255, (net >>> 16) & 255, (net >>> 8) & 255, net & 255].join('.') + '/' + m;
}

const banTarget = computed(() => {
  const ip = (banDlg.ip || '').trim();
  if (!ip) return '';
  if (ip.includes('/') || ip.includes(':')) return ip;
  return cidrOf(ip, banDlg.mask);
});

function openBan(ip) {
  banDlg.ip = ip || '';
  banDlg.mask = '32';
  banDlg.visible = true;
}

async function submitBan() {
  const v = banTarget.value;
  if (!v) return;
  banDlg.sending = true;
  try {
    await API.post('/security/blacklist', {
      kind: 'deny', type: 'ip_cidr', value: v,
      comment: 'ban from CDR', enabled: true,
    });
    ElMessage.success(t('Banned') + ' ' + v);
    banDlg.visible = false;
  } catch (e) {
    ElMessage.error(t('Ban failed') + ': ' + (e.message || String(e)));
  }
  banDlg.sending = false;
}

function getRecUrl(row) {
  if (!row.metadata) return null;
  let recPath = null;
  try {
    const m = typeof row.metadata === 'string' ? JSON.parse(row.metadata) : row.metadata;
    recPath = m.rec_path || null;
  } catch (e) { return null; }
  if (!recPath) return null;
  return '/recordings/' + recPath.replace(/^\/+/, '');
}

function isVideoRec(row) {
  const url = getRecUrl(row);
  return !!url && url.toLowerCase().endsWith('.mp4');
}

// /recordings/* 需要 JWT：fetch 带 Authorization → Blob → object URL。
// 用户点「Recording」前不下载（preload="none"）。
const recUrls = reactive({});
const recLoading = reactive({});

async function loadRec(row) {
  const url = getRecUrl(row);
  if (!url || recUrls[url] || recLoading[url]) return;
  recLoading[url] = true;
  try {
    const res = await fetch(url, { headers: API.headers(false) });
    if (!res.ok) throw new Error(t('Recording not found'));
    recUrls[url] = URL.createObjectURL(await res.blob());
  } catch (e) {
    ElMessage.error(e.message || String(e));
  } finally {
    delete recLoading[url];
  }
}

function recName(row) {
  const url = getRecUrl(row) || '';
  return url.split('/').pop() || 'recording';
}

function ringTime(startIso, answerIso) {
  if (!answerIso) return '-';
  const d = Math.round((isoMs(answerIso) - isoMs(startIso)) / 1000);
  return d >= 0 ? d + 's' : '-';
}

function formatBillsec(row) {
  if (row.billsec != null) return row.billsec + 's';
  if (row.duration_sec != null && row.answer_time) {
    const ring = Math.round((isoMs(row.answer_time) - isoMs(row.start_time)) / 1000);
    return Math.max(0, row.duration_sec - ring) + 's';
  }
  return row.duration_sec != null ? row.duration_sec + 's' : '-';
}

/* 计费快照 charge_uc（微元）→ 元；无快照显示 '-' */
function fmtCost(uc) {
  if (uc == null) return '-';
  const n = Number(uc) / 1_000_000;
  return n.toLocaleString('zh-CN', { minimumFractionDigits: 2, maximumFractionDigits: 6 });
}

// 统一拼装查询参数（列表与导出共用，保证两处口径一致）
function buildParams(offset, limit) {
  const params = new URLSearchParams();
  params.set('limit', limit);
  params.set('offset', offset);
  if (q.caller) params.set('caller', q.caller);
  if (q.callee) params.set('callee', q.callee);
  if (q.call_id) params.set('call_id', q.call_id);
  if (q.from_ip) params.set('from_ip', q.from_ip);
  if (q.disposition) params.set('disposition', q.disposition);
  if (q.duration_min != null && q.duration_min !== '') params.set('duration_min', q.duration_min);
  if (q.duration_max != null && q.duration_max !== '') params.set('duration_max', q.duration_max);
  // 时间：左闭右开 [from 00:00, to+1day 00:00)
  const fromMs = dateToMs(q.from_date);
  const toMs = dateToMs(q.to_date);
  if (fromMs != null) params.set('from_ms', fromMs);
  if (toMs != null) params.set('to_ms', toMs + 86400000);
  if (q.account_key) params.set('account_key', q.account_key);
  if (q.dir) params.set('dir', q.dir);
  if (q.trunk_in) params.set('trunk_in', q.trunk_in);
  if (q.trunk_out) params.set('trunk_out', q.trunk_out);
  if (q.rule_id != null && q.rule_id !== '') params.set('rule_id', q.rule_id);
  if (q.answered) params.set('answered', q.answered);
  // 费用区间（前端元 → 后端微元，闭区间）
  if (q.charge_min != null && q.charge_min !== '') {
    params.set('charge_min_uc', Math.round(Number(q.charge_min) * 1000000));
  }
  if (q.charge_max != null && q.charge_max !== '') {
    params.set('charge_max_uc', Math.round(Number(q.charge_max) * 1000000));
  }
  // Tab 切换 → malicious= filter
  if (activeTab.value === 'malicious') params.set('malicious', '1');
  else if (activeTab.value === 'normal') params.set('malicious', '0');
  // 排序
  if (sortBy.value !== 'start_time') params.set('sort_by', sortBy.value);
  if (sortDir.value !== 'desc') params.set('sort_dir', sortDir.value);
  return params;
}

// 明细导出（/api/v1/cdrs/export，默认上限 10 万行，超限 413）
async function exportCsv() {
  try {
    const params = buildParams(0, 100000);
    const res = await fetch('/api/v1/cdrs/export?' + params.toString(), {
      headers: API.headers(false),
    });
    if (res.status === 413) {
      const j = await res.json().catch(() => ({}));
      ElMessage.warning(j.message || t('Too many rows, narrow the time range'));
      return;
    }
    if (!res.ok) throw new Error('HTTP ' + res.status);
    const blob = await res.blob();
    const url = URL.createObjectURL(blob);
    const a = document.createElement('a');
    a.href = url;
    a.download = 'cdrs.csv';
    a.click();
    URL.revokeObjectURL(url);
  } catch (e) {
    ElMessage.error((e && e.message) || String(e));
  }
}

async function load(silent) {
  // ★ 不要直接丢弃在途期间到来的新请求：翻页/切 Tab 时正好撞上上一轮拉取，
  //   旧实现 `if (inflight) return;` 会让这次翻页永远不生效，界面停在旧页。
  //   改成记一个 pending：当前这轮跑完立刻补一轮，按最新状态（页码/筛选）取数。
  if (inflight) {
    pendingReload = true;
    if (silent !== true) pendingSilent = false;
    return;
  }
  inflight = true;
  if (silent !== true) loading.value = true;
  error.value = null;
  try {
    const offset = (currentPage.value - 1) * pageSize.value;
    const params = buildParams(offset, pageSize.value);
    const data = await API.get('/cdrs?' + params.toString());
    rows.value = data.items || [];
    total.value = data.total || 0;
  } catch (e) {
    if (isCoreOfflineError(e.message)) console.warn('[live] core offline:', e.message);
    else error.value = e.message;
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
  timer = setInterval(() => load(true), 10000);
});
onBeforeUnmount(() => {
  clearInterval(timer);
  Object.values(recUrls).forEach((u) => { try { URL.revokeObjectURL(u); } catch (e) { /* ignore */ } });
});
</script>
