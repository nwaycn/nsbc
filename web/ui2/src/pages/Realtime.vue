<template>
  <div>
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-gauge-high"></i></span><h2 class="ui-page-title">{{ t(' Realtime Overview') }}</h2>
      <div class="ml-auto flex items-center gap-2">
        <el-button type="primary" size="small" @click="showOrigDlg = true">
          <i class="fa-solid fa-phone-plus mr-1"></i> {{ t('Originate test') }}
        </el-button>
        <span class="text-xs text-gray-500">
          {{ t('Last updated:') }} {{ lastUpdated }}
          <span v-if="paused" class="ml-1 text-[var(--warning)]">· {{ t('Paused (page hidden)') }}</span>
        </span>
        <el-button size="small" :loading="loading" @click="load()">{{ t('Refresh') }}</el-button>
      </div>
    </div>

    <div v-if="loading && !calls" class="text-gray-400">{{ t('Loading...') }}</div>
    <div v-else-if="error" class="text-red-500 mb-4">⚠ {{ error }}</div>
    <div v-else class="grid grid-cols-2 md:grid-cols-3 xl:grid-cols-6 gap-3">
      <StatCard icon="fa-solid fa-phone-volume" tint="accent"
        :label="t('Active calls')" :hint="t('Current calls')"
        :value="calls && calls.active != null ? calls.active : '-'" />
      <StatCard icon="fa-solid fa-layer-group" tint="success"
        :label="t('Total calls')" :hint="t('Cumulative since start')"
        :value="calls && calls.total != null ? calls.total : '-'" />
      <StatCard icon="fa-solid fa-circle-check" tint="success"
        :label="t('Success rate')" hint="total − failed / total"
        :value="successRate" />
      <StatCard icon="fa-solid fa-triangle-exclamation" tint="danger"
        :label="t('Failed')" :hint="t('Failed calls')"
        :value="calls && calls.failed != null ? calls.failed : '-'" />
      <StatCard icon="fa-solid fa-percent" tint="danger"
        :label="t('Failure rate')" hint="failed / total"
        :value="failRate" />
      <StatCard icon="fa-solid fa-user-check" tint="muted"
        :label="t('Registrations')" :hint="t('Online SIP endpoints')"
        :value="regs && regs.registrations != null ? regs.registrations : '-'" />
    </div>

    <!-- Originate test 弹窗 -->
    <el-dialog v-model="showOrigDlg" :title="t('Originate test')" width="420px" destroy-on-close>
      <div class="space-y-4">
        <div>
          <label class="block text-xs font-medium text-gray-600 mb-1">{{ t('Destination / call-url') }}</label>
          <el-input v-model="origForm.call_url" :placeholder="t('e.g. sip:1001@nsbc.local')"></el-input>
        </div>
        <div class="grid grid-cols-2 gap-3">
          <div>
            <label class="block text-xs font-medium text-gray-600 mb-1">{{ t('Caller ID Override') }}</label>
            <el-input v-model="origForm.caller_id" :placeholder="t('e.g. 1001 or empty')"></el-input>
          </div>
          <div>
            <label class="block text-xs font-medium text-gray-600 mb-1">{{ t('CallerDisplay name') }}</label>
            <el-input v-model="origForm.caller_name" :placeholder="t('e.g. Alice or empty')"></el-input>
          </div>
        </div>
        <div>
          <label class="block text-xs font-medium text-gray-600 mb-1">{{ t('Ringing timeout (s)') }}</label>
          <el-input v-model="origForm.timeout" type="number" min="1" max="3600" :placeholder="30"></el-input>
        </div>
        <div>
          <label class="block text-xs font-medium text-gray-600 mb-1">{{ t('Application (optional)') }}</label>
          <el-select v-model="origForm.app" style="width:100%">
            <el-option value="park" :label="t('park（Hold）')"></el-option>
            <el-option value="echo" :label="t('echo (echo test)')"></el-option>
            <el-option value="hangup" :label="t('hangup（Hang up）')"></el-option>
            <el-option value="answer" :label="t('answer (auto-answer)')"></el-option>
          </el-select>
        </div>
        <div class="flex items-center gap-2 text-xs text-gray-500 bg-blue-50 border border-blue-200 rounded px-3 py-2">
          <i class="fa-solid fa-info-circle text-blue-600"></i>
          <span>{{ t('Send to core ') }}<code class="font-mono">originate {var=val,...}&lt;dest&gt; &amp;&lt;app&gt;</code>{{ t('，ESL/api command takes effect immediately') }}</span>
        </div>
        <div v-if="origMsg" class="text-sm rounded px-3 py-2 border"
             :class="origOk ? 'text-green-600 bg-green-50 border-green-200' : 'text-red-600 bg-red-50 border-red-200'">
          {{ origMsg }}
        </div>
      </div>
      <template #footer>
        <el-button @click="showOrigDlg = false">{{ t('Cancel') }}</el-button>
        <el-button type="primary" :loading="origLoading" :disabled="origLoading || !origForm.call_url"
          @click="submitOriginate">
          {{ origLoading ? t('Sending...') : t('Originate now') }}
        </el-button>
      </template>
    </el-dialog>
  </div>
</template>

<script setup>
import { ref, computed, onMounted, onBeforeUnmount, watch } from 'vue';
import { useDocumentVisibility, useIntervalFn } from '@vueuse/core';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';
import { isCoreOfflineError } from '@/utils/formatters.js';
import StatCard from '@/components/StatCard.vue';

// 旧版：web/static/js/pages-live.js:42 app.component('realtime', {...})
const calls = ref(null), regs = ref(null), loading = ref(false), error = ref(null), lastUpdated = ref('');

const totalCalls = computed(() => Number(calls.value && calls.value.total) || 0);
const failedCalls = computed(() => Number(calls.value && calls.value.failed) || 0);
const successRate = computed(() => (totalCalls.value
  ? (((totalCalls.value - failedCalls.value) / totalCalls.value) * 100).toFixed(1) + '%'
  : '-'));
const failRate = computed(() => (totalCalls.value
  ? ((failedCalls.value / totalCalls.value) * 100).toFixed(1) + '%'
  : '-'));

// 外呼测试弹窗状态
const showOrigDlg = ref(false);
const origForm = ref({ call_url: '', app: 'park', caller_id: '', caller_name: '', timeout: '' });
const origLoading = ref(false);
const origMsg = ref('');
const origOk = ref(false);

// core 的 FS 风格变量块解析（src/oam/call_commands.c:1076 parse_fs_brace_vars）：
//   '}' 收尾、',' 分隔 k=v，值原样 snprintf 进 SIP 头（caller id number/name）。
// ⇒ 用户输入里的 '{' '}' ',' 会破坏 {k=v,k=v} 结构（能注入额外变量、提前截断），
//   CR/LF 会变成 SIP 头注入。这里统一挡掉。
function sanitizeVarValue(v) {
  return String(v == null ? '' : v)
    .replace(/[\r\n\0]/g, '')   // 防 SIP 头注入
    .replace(/[{},]/g, '')      // 防破坏变量块结构
    .trim();
}
// 被叫地址排在 '}' 之后，属于命令剩余部分：不能带空白/控制字符，
// 否则会把后面的 '&app' 挤进地址解析里。
function sanitizeDest(v) {
  return String(v == null ? '' : v).replace(/[\s\r\n\0]/g, '');
}

async function submitOriginate() {
  const f = origForm.value;
  const dest = sanitizeDest(f.call_url);
  if (!dest) { return; }
  // 组装 FreeSWITCH 风格命令：{var=val,...}dest &app
  // Core parse_fs_brace_vars 支持 origination_caller_id_number /
  // origination_caller_id_name / originate_timeout（s）。
  const vars = [];
  if (f.caller_id) vars.push('origination_caller_id_number=' + sanitizeVarValue(f.caller_id));
  if (f.caller_name) vars.push('origination_caller_id_name=' + sanitizeVarValue(f.caller_name));
  if (f.timeout) vars.push('originate_timeout=' + parseInt(f.timeout, 10));
  let url = (vars.length ? '{' + vars.join(',') + '}' : '') + dest;
  // answer 不是 Core 支持的后置 app（Core 里它会跳过），仅支持 park/echo/hangup
  if (f.app && f.app !== 'answer') url += ' &' + f.app;
  origLoading.value = true; origMsg.value = '';
  try {
    const r = await API.post('/originate', { call_url: url });
    origMsg.value = r.status || 'originate-dispatched';
    origOk.value = true;
  } catch (e) {
    origMsg.value = e.message || t('Originate failed');
    origOk.value = false;
  }
  origLoading.value = false;
}

let refreshTimer = null;  // SSE 去抖 timer（对齐 app-core.js 全局 scheduleRefresh）
let inflight = false;      // in-flight 互斥：上一个 load 没回来不再发新请求

/* 页面不可见时停表：切走标签页不再每 5s 打后端；回来立即补一轮 */
const visibility = useDocumentVisibility();
const paused = computed(() => visibility.value !== 'visible');
const { pause, resume } = useIntervalFn(() => load(true), 5000, { immediate: false });
watch(visibility, (v) => {
  if (v === 'visible') { load(true); resume(); }
  else pause();
});

function scheduleRefresh() {
  if (refreshTimer) return;  // 已有计划中，跳过
  refreshTimer = setTimeout(() => {
    refreshTimer = null;
    load(true);              // silent=true，不闪 loading
  }, 300);
}

async function load(silent) {
  if (inflight) return;      // 上一个还没回来，跳过
  inflight = true;
  if (silent !== true) loading.value = true;
  error.value = null;
  try {
    const [c, r] = await Promise.all([API.get('/calls'), API.get('/registrations')]);
    calls.value = c; regs.value = r;
    lastUpdated.value = new Date().toLocaleTimeString();
  } catch (e) {
    if (isCoreOfflineError(e.message)) { console.warn('[live] core offline:', e.message); }
    else error.value = e.message;
  } finally {
    inflight = false;
    if (silent !== true) loading.value = false;
  }
}

onMounted(() => {
  load();
  if (visibility.value === 'visible') resume();
  document.addEventListener('nsbc-refresh', scheduleRefresh);
});
// 修复：SSE 推送用 300ms 去抖 + silent 模式，避免 session 事件密集时
// 瞬间同时发 /calls + /registrations 打爆后端。
onBeforeUnmount(() => {
  pause();
  clearTimeout(refreshTimer);
  document.removeEventListener('nsbc-refresh', scheduleRefresh);
});
</script>
