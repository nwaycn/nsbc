// =============================================================================
// NSBC Web — 实时监控 / 只读面板组件
// 加载顺序：必须在 app-core.js 之后
// 依赖：app-core.js 中声明的全局 const app, livePanel, API, ref, onMounted
// =============================================================================

// ---- 辅助：epoch ms → 人类可读时间 ----
function fmtTime(ms) {
  if (!ms) return '-';
  const d = new Date(ms);
  const pad = n => String(n).padStart(2, '0');
  return `${d.getFullYear()}-${pad(d.getMonth()+1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
}
function fmtClock(ms) {
  if (!ms) return '-';
  const d = new Date(ms);
  const pad = n => String(n).padStart(2, '0');
  return `${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
}
function fmtDuration(ms) {
  if (!ms || ms < 0) return '0s';
  const s = Math.floor(ms / 1000);
  if (s < 60) return `${s}s`;
  const m = Math.floor(s / 60); const sec = s % 60;
  if (m < 60) return `${m}m${sec}s`;
  const h = Math.floor(m / 60); const min = m % 60;
  return `${h}h${min}m${sec}s`;
}

// ---- 辅助：判断是否为"Core（nsbcd）Not connected/启动"类Error，
// 这类Error属于系统级（C Core没跑、UDS 不存在、502 Bad Gateway），
// 面板应静默（Hold显示空/上次数据）+ console.warn，不渲染红色报错，
// 避免Core offline时 6 个轮询组件每 5s 各自刷一"弹错"。
function isCoreOfflineError(msg) {
  if (!msg) return false;
  const m = String(msg).toLowerCase();
  return m.includes('bad gateway') || m.includes('core') || m.includes('unavailable')
      || m.includes('timeout') || m.includes('connect') || m.includes('no such file');
}

// ===== Realtime Overview（综合Status） =====
app.component('realtime', {
  template: `
    <div>
      <div class="flex items-center justify-between mb-4">
        <h2 class="text-lg font-semibold"><i class="fa-solid fa-gauge-high"></i>{{ t(' Realtime Overview') }}</h2>
        <div class="flex items-center gap-2">
          <button @click="showOrigDlg = true" class="px-3 py-1.5 text-sm bg-blue-600 hover:bg-blue-700 text-white rounded shadow-sm">
            <i class="fa-solid fa-phone-plus mr-1"></i> {{ t('Originate test') }}
          </button>
          <span class="text-xs text-gray-500">{{ t('Last updated:') }} {{ lastUpdated }}</span>
        </div>
      </div>
      <div v-if="loading" class="text-gray-400">{{ t('Loading...') }}</div>
      <div v-else-if="error" class="text-red-500 mb-4">⚠ {{ error }}</div>
      <div v-else class="grid grid-cols-2 md:grid-cols-4 gap-4">
        <div class="bg-blue-50 border border-blue-200 rounded-lg p-4">
          <div class="text-xs text-blue-600 font-medium">{{ t('Active calls') }}</div>
          <div class="text-3xl font-bold text-blue-700 mt-1">{{ calls && calls.active != null ? calls.active : '-' }}</div>
        </div>
        <div class="bg-green-50 border border-green-200 rounded-lg p-4">
          <div class="text-xs text-green-600 font-medium">{{ t('Total calls') }}</div>
          <div class="text-3xl font-bold text-green-700 mt-1">{{ calls && calls.total != null ? calls.total : '-' }}</div>
        </div>
        <div class="bg-red-50 border border-red-200 rounded-lg p-4">
          <div class="text-xs text-red-600 font-medium">{{ t('Failed') }}</div>
          <div class="text-3xl font-bold text-red-700 mt-1">{{ calls && calls.failed != null ? calls.failed : '-' }}</div>
        </div>
        <div class="bg-purple-50 border border-purple-200 rounded-lg p-4">
          <div class="text-xs text-purple-600 font-medium">{{ t('Registrations') }}</div>
          <div class="text-3xl font-bold text-purple-700 mt-1">{{ regs && regs.registrations != null ? regs.registrations : '-' }}</div>
        </div>
      </div>

      <!-- Originate test弹窗 -->
      <div v-if="showOrigDlg" class="fixed inset-0 bg-black/40 flex items-center justify-center z-50" @click.self="showOrigDlg = false">
        <div class="bg-white rounded-xl shadow-2xl w-[420px] overflow-hidden">
          <div class="px-5 py-3 bg-blue-600 text-white flex items-center justify-between">
            <h3 class="font-semibold"><i class="fa-solid fa-phone-plus mr-2"></i>{{ t('Originate test') }}</h3>
            <button @click="showOrigDlg = false" class="hover:bg-white/20 rounded px-2">✕</button>
          </div>
          <div class="p-5 space-y-4">
            <div>
              <label class="field-label">{{ t('Destination / call-url') }}</label>
              <input v-model="origForm.call_url" class="field-input" :placeholder="t('e.g. sip:1001@nsbc.local')">
            </div>
            <div class="grid grid-cols-2 gap-3">
              <div>
                <label class="field-label">{{ t('Caller ID Override') }}</label>
                <input v-model="origForm.caller_id" class="field-input" :placeholder="t('e.g. 1001 or empty')">
              </div>
              <div>
                <label class="field-label">{{ t('CallerDisplay name') }}</label>
                <input v-model="origForm.caller_name" class="field-input" :placeholder="t('e.g. Alice or empty')">
              </div>
            </div>
            <div>
              <label class="field-label">{{ t('Ringing timeout (s)') }}</label>
              <input v-model="origForm.timeout" type="number" min="1" max="3600"
                     class="field-input" placeholder="30">
            </div>
            <div>
              <label class="field-label">{{ t('Application (optional)') }}</label>
              <select v-model="origForm.app" class="field-input">
                <option value="park">{{ t('park（Hold）') }}</option>
                <option value="echo">{{ t('echo (echo test)') }}</option>
                <option value="hangup">{{ t('hangup（Hang up）') }}</option>
                <option value="answer">{{ t('answer (auto-answer)') }}</option>
              </select>
            </div>
            <div class="flex items-center gap-2 text-xs text-gray-500 bg-blue-50 border border-blue-200 rounded px-3 py-2">
              <i class="fa-solid fa-info-circle text-blue-600"></i>
              <span>{{ t('Send to core ') }}<code class="font-mono">originate {var=val,...}&lt;dest&gt; &amp;&lt;app&gt;</code>{{ t('，ESL/api command takes effect immediately') }}</span>
            </div>
            <div v-if="origMsg" class="text-sm" :class="origOk ? 'text-green-600 bg-green-50' : 'text-red-600 bg-red-50'"
                 class="rounded px-3 py-2 border" :class="origOk ? 'border-green-200' : 'border-red-200'">
              {{ origMsg }}
            </div>
          </div>
          <div class="px-5 py-3 bg-gray-50 flex justify-end gap-2">
            <button @click="showOrigDlg = false" class="btn btn-ghost">{{ t('Cancel') }}</button>
            <button @click="submitOriginate" :disabled="origLoading || !origForm.call_url"
                    class="btn btn-primary disabled:opacity-50">
              <i v-if="origLoading" class="fa-solid fa-spinner fa-spin mr-1"></i>
              {{ origLoading ? t('Sending...') : t('Originate now') }}
            </button>
          </div>
        </div>
      </div>
    </div>
  `,
  setup() {
    const calls = ref(null), regs = ref(null), loading = ref(false), error = ref(null), lastUpdated = ref('');
    // 外呼测试弹窗Status
    const showOrigDlg = ref(false);
    const origForm = ref({ call_url: '', app: 'park', caller_id: '', caller_name: '', timeout: '' });
    const origLoading = ref(false);
    const origMsg = ref('');
    const origOk = ref(false);

    async function submitOriginate() {
      const f = origForm.value;
      const dest = (f.call_url || '').trim();
      if (!dest) { return; }
      // 组装 FreeSWITCH 风格命令：{var=val,...}dest &app
      // Core parse_fs_brace_vars 支持 origination_caller_id_number /
      // origination_caller_id_name / originate_timeout（s）。
      const vars = [];
      if (f.caller_id)   vars.push('origination_caller_id_number=' + String(f.caller_id).trim());
      if (f.caller_name) vars.push('origination_caller_id_name=' + String(f.caller_name).trim());
      if (f.timeout)     vars.push('originate_timeout=' + parseInt(f.timeout, 10));
      let url = (vars.length ? '{' + vars.join(',') + '}' : '') + dest;
      // answer 不是Core支持的后置 app（Core里它会跳过），仅支持 park/echo/hangup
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

    let timer;
    let refreshTimer = null;       // SSE 去抖 timer（对齐 app-core.js 全局 scheduleRefresh）
    let inflight = false;          // in-flight 互斥：上一个 load 没回来不再发新请求
    function scheduleRefresh() {
      if (refreshTimer) return;    // 已有计划中，跳过
      refreshTimer = setTimeout(() => {
        refreshTimer = null;
        load(true);                // silent=true，不闪 loading
      }, 300);
    }
    async function load(silent) {
      if (inflight) return;        // 上一个还没回来，跳过
      inflight = true;
      if (silent !== true) loading.value = true; error.value = null;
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
    onMounted(() => { load(); timer = setInterval(() => load(true), 5000); });
    // 修复：SSE 推送用 300ms 去抖 + silent 模式，避免 session 事件密集时
    // 瞬间同时发 /calls + /registrations 打爆后端。
    onMounted(() => document.addEventListener('nsbc-refresh', scheduleRefresh));
    onBeforeUnmount(() => { clearInterval(timer); clearTimeout(refreshTimer); document.removeEventListener('nsbc-refresh', scheduleRefresh); });
    return { calls, regs, loading, error, lastUpdated,
             showOrigDlg, origForm, origLoading, origMsg, origOk, submitOriginate };
  },
});

// MOS×1000 → "3.62"（保留 2 位）
function fmtMos(v) {
  if (v == null || v < 0) return '-';
  return (v / 1000).toFixed(2);
}
// 丢包率 %（0-100）；0 是有效值（无丢包），只有采集缺失(null)才显示 '-'
function fmtLoss(v) {
  if (v == null) return '-';
  return v + '%';
}

// Status字符串 → 带颜色徽章（stateBadge）。
// 覆盖 C 侧 LEG_* Status名 + hold/unhold 自定义Value：
//   LEG_NONE/CALLING → calling | LEG_RINGING → ringing | LEG_EARLY → early
//   LEG_CONFIRMED → confirmed | LEG_HELD → held | LEG_TERMINATING → terminated
//   LEG_TERMINATED/NULL → terminated
//   hold → held | unhold → active（Active，语义同 confirmed）
function stateBadge(v) {
  if (!v) return '<span class="text-gray-400">-</span>';
  const s = String(v).toLowerCase();
  const map = {
    calling:    ['bg-blue-100 text-blue-700',    '💬 ' + t('Calling')],
    ringing:    ['bg-yellow-100 text-yellow-700','🔔 ' + t('Ringing')],
    early:      ['bg-amber-100 text-amber-700',  '📢 ' + t('Early')],
    confirmed:  ['bg-green-100 text-green-700',  '✅ ' + t('Confirmed')],
    active:     ['bg-green-100 text-green-700',  '✅ ' + t('Active')],
    held:       ['bg-purple-100 text-purple-700','⏸ ' + t('Held')],
    terminated: ['bg-red-100 text-red-700',      '❌ ' + t('Terminated')],
    failed:     ['bg-red-100 text-red-700',      '❌ ' + t('Failed')],
    ended:      ['bg-gray-100 text-gray-600',    '⏹ ' + t('Ended')],
  };
  const [cls, label] = map[s] || ['bg-gray-100 text-gray-600', v];
  return `<span class="inline-block px-2 py-0.5 rounded text-xs font-medium ${cls}">${label}</span>`;
}

// ===== 在途Call =====
app.component('channels-live', livePanel(t('Live channels'), 'fa-solid fa-phone-volume',
  [
    { key: 'a_call_id',    label: t('A-Leg Call-ID') },
    { key: 'a_state',      label: t('A-State'), fmt: stateBadge },
    { key: 'b_call_id',    label: t('B-Leg Call-ID') },
    { key: 'b_state',      label: t('B-State'), fmt: stateBadge },
    { key: 'caller',       label: t('Caller') },
    { key: 'callee',       label: t('Callee') },
    { key: 'start_ms',     label: t('Start time'), fmt: fmtTime },
    { key: 'answer_ms',    label: t('Answer time'), fmt: fmtClock },
    { key: 'duration_ms',  label: t('Duration'), fmt: fmtDuration },
    { key: 'codec_a',      label: t('A-Codec') },
    { key: 'codec_b',      label: t('B-Codec') },
    { key: 'from_ip',      label: t('Source IP') },
    { key: 'a_peer_ip',    label: t('A-RTP') },
    { key: 'b_peer_ip',    label: t('B-RTP') },
    { key: 'mos_x1000',    label: t('MOS'), fmt: fmtMos },
    { key: 'rtp_loss_pct', label: '丢包', fmt: fmtLoss },
    { key: 'rtp_jitter_ms',label: '抖动(ms)' },
  ], '/channels', {
    refreshMs: 5000,
    sortBy: 'start_ms', sortDir: 'desc',
    pageSize: 10,
    actionCol: (row) => {
      const callId = row.a_call_id || row.b_call_id || '';
      if (!callId) return '';
      // Percent-encode so the Call-ID is inert text inside the attribute, never HTML/JS.
      const id = encodeURIComponent(callId);
      return [
        `<button data-act="hangup" data-call-id="${id}" class="px-2 py-1 text-xs text-red-600 border border-red-300 rounded hover:bg-red-50 hover:text-red-800"><i class="fa-solid fa-phone-slash"></i> ${t('Hang up')}</button>`,
        `<button data-act="snapshot" data-call-id="${id}" class="px-2 py-1 text-xs text-blue-600 border border-blue-300 rounded hover:bg-blue-50 hover:text-blue-800"><i class="fa-solid fa-camera"></i> ${t('Snapshot')}</button>`,
        `<button data-act="play" data-call-id="${id}" class="px-2 py-1 text-xs text-green-600 border border-green-300 rounded hover:bg-green-50 hover:text-green-800"><i class="fa-solid fa-play"></i> ${t('Play')}</button>`,
        `<button data-act="stop" data-call-id="${id}" class="px-2 py-1 text-xs text-amber-600 border border-amber-300 rounded hover:bg-amber-50 hover:text-amber-800"><i class="fa-solid fa-stop"></i> ${t('Stop')}</button>`,
        `<button data-act="status" data-call-id="${id}" class="px-2 py-1 text-xs text-slate-600 border border-slate-300 rounded hover:bg-slate-50 hover:text-slate-800"><i class="fa-solid fa-circle-info"></i> ${t('Status')}</button>`,
      ].join(' ');
    },
  }));

// ISO8601 字符串 → 人类可读时间
function fmtIso(s) {
  if (!s) return '-';
  const d = new Date(s);
  if (isNaN(d.getTime())) return '-';
  const pad = n => String(n).padStart(2, '0');
  return `${d.getFullYear()}-${pad(d.getMonth()+1)}-${pad(d.getDate())} ${pad(d.getHours())}:${pad(d.getMinutes())}:${pad(d.getSeconds())}`;
}
// ISO8601 字符串 → epoch ms
function isoMs(s) {
  if (!s) return 0;
  const d = new Date(s);
  return isNaN(d.getTime()) ? 0 : d.getTime();
}

// ===== Call Record（CDR） =====
app.component('cdrs-live', {
  template: `
    <div>
      <!-- 标题栏 + Tab 切换（全部/正常/恶意） -->
      <div class="flex items-center justify-between mb-3">
        <h2 class="text-lg font-semibold"><i class="fa-solid fa-file-lines"></i>{{ t(' Recent call records') }}</h2>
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
        </div>
      </div>

      <!-- 搜索面板 -->
      <div class="flex flex-wrap gap-2 mb-3 p-3 bg-gray-50 rounded-lg text-xs">
        <input v-model="q.caller" @keyup.enter="currentPage=1; load()"
          :placeholder="t('Caller')" class="px-2 py-1 border rounded w-28">
        <input v-model="q.callee" @keyup.enter="currentPage=1; load()"
          :placeholder="t('Callee')" class="px-2 py-1 border rounded w-28">
        <input v-model="q.call_id" @keyup.enter="currentPage=1; load()"
          :placeholder="t('Call-ID')" class="px-2 py-1 border rounded w-40">
        <input v-model="q.from_ip" @keyup.enter="currentPage=1; load()"
          :placeholder="t('Source IP')" class="px-2 py-1 border rounded w-32">
        <select v-model="q.disposition" @change="currentPage=1; load()" class="px-2 py-1 border rounded">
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
        <select v-model="sortBy" @change="currentPage=1; load()" class="px-2 py-1 border rounded">
          <option value="start_time">{{ t('Sort by start time') }}</option>
          <option value="duration">{{ t('Sort by duration') }}</option>
          <option value="answer_time">{{ t('Sort by answer time') }}</option>
          <option value="caller">{{ t('Sort by caller') }}</option>
          <option value="callee">{{ t('Sort by callee') }}</option>
        </select>
        <select v-model="sortDir" @change="currentPage=1; load()" class="px-2 py-1 border rounded">
          <option value="desc">{{ t('Descending') }}</option>
          <option value="asc">{{ t('Ascending') }}</option>
        </select>
        <button @click="currentPage=1; load()" class="px-3 py-1 bg-blue-600 text-white rounded hover:bg-blue-700">
          <i class="fa-solid fa-magnifying-glass"></i> {{ t('Search') }}
        </button>
        <button @click="resetFilters" class="px-3 py-1 border rounded hover:bg-gray-100">
          <i class="fa-solid fa-rotate-left"></i> {{ t('Reset') }}
        </button>
      </div>

      <!-- 加载/错误/空状态 -->
      <div v-if="loading" class="text-gray-400">{{ t('Loading...') }}</div>
      <div v-else-if="error" class="text-red-500">⚠ {{ error }}</div>
      <div v-else-if="!rows.length" class="text-center text-gray-400 py-12">{{ t('No CDRs yet') }}</div>

      <!-- 表格 -->
      <table v-else class="live-table w-full text-sm border-collapse">
        <thead><tr class="bg-gray-50 border-b">
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Caller') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Callee') }}</th>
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
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Disposition') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Threat') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Recording') }}</th>
        </tr></thead>
        <tbody>
          <tr v-for="(row, idx) in rows" :key="idx"
              :class="[
                'border-b hover:bg-blue-50/50',
                row.is_malicious ? 'bg-red-50/40' : ''
              ]">
            <td class="px-3 py-2 font-mono text-xs">{{ row.caller || '-' }}</td>
            <td class="px-3 py-2 font-mono text-xs">{{ row.callee || '-' }}</td>
            <td class="px-3 py-2 font-mono text-xs whitespace-nowrap"
                :class="row.is_malicious ? 'text-red-600 font-semibold' : 'text-blue-600'">
              <span>{{ srcIp(row) || '-' }}</span>
              <button v-if="srcIp(row)" @click="banIp(srcIp(row))"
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
      <!-- Pagination -->
      <div v-if="total > pageSize" class="flex items-center justify-between mt-3 text-xs text-gray-500">
        <div>{{ t('Total') }} {{ total }} · {{ t('Page size') }} {{ pageSize }}</div>
        <div class="flex items-center gap-1">
          <button @click="goPage(1)" :disabled="currentPage===1" class="px-2 py-1 border rounded disabled:opacity-30">«</button>
          <button @click="goPage(currentPage-1)" :disabled="currentPage===1" class="px-2 py-1 border rounded disabled:opacity-30">‹</button>
          <span class="px-2">{{ currentPage }} / {{ totalPages }}</span>
          <button @click="goPage(currentPage+1)" :disabled="currentPage===totalPages" class="px-2 py-1 border rounded disabled:opacity-30">›</button>
          <button @click="goPage(totalPages)" :disabled="currentPage===totalPages" class="px-2 py-1 border rounded disabled:opacity-30">»</button>
        </div>
      </div>
    </div>
  `,
  setup() {
    const rows = ref([]), total = ref(0), loading = ref(false), error = ref(null);
    const pageSize = ref(20);
    const currentPage = ref(1);
    const totalPages = computed(() => Math.max(1, Math.ceil(total.value / pageSize.value)));
    let timer;
    let inflight = false;          // in-flight 互斥

    // Tab 切换（REQ-SEC-005: malicious filter）
    // 项目风格：中文硬编码为主 + t() 做通用项翻译
    const tabs = [
      { key: 'all',      label: '全部',   icon: '📋' },
      { key: 'normal',   label: '正常',   icon: '✅' },
      { key: 'malicious',label: '恶意',   icon: '⚠️' },
    ];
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
    });

    // 排序
    const sortBy = ref('start_time');
    const sortDir = ref('desc');

    function resetFilters() {
      q.caller = ''; q.callee = ''; q.call_id = ''; q.from_ip = '';
      q.disposition = ''; q.duration_min = null; q.duration_max = null;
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
      } catch { return null; }
    }
    // 来源 IP：优先取 CDR 主字段，回落 metadata.from_ip（老记录可能只有 metadata）
    function srcIp(row) {
      return row.from_ip || getMeta(row, 'from_ip') || '';
    }

    // 直接封禁来源 IP：POST /security/bans → core ban 表 + nftables 同步生效。
    // 该端点需要 L2 权限，API 层会在 403 step-up 时自动弹密码框并重放。
    async function banIp(ip) {
      if (!ip) return;
      try {
        await window.ElMessageBox.confirm(`${ip} — ${t('Ban this IP')}?`, t('Confirm'), { type: 'warning' });
      } catch { return; } // 用户取消
      try {
        await API.post('/security/bans', { ip });
        if (window.ElMessage) window.ElMessage.success(t('Banned') + ' ' + ip);
      } catch (e) {
        if (window.ElMessage) window.ElMessage.error(t('Ban failed') + ': ' + (e.message || String(e)));
      }
    }

    function getRecUrl(row) {
      if (!row.metadata) return null;
      let recPath = null;
      try {
        const m = typeof row.metadata === 'string' ? JSON.parse(row.metadata) : row.metadata;
        recPath = m.rec_path || null;
      } catch { return null; }
      if (!recPath) return null;
      return '/recordings/' + recPath.replace(/^\/+/, '');
    }
    function isVideoRec(row) {
      const url = getRecUrl(row);
      return !!url && url.toLowerCase().endsWith('.mp4');
    }
    // /recordings/* now requires JWT; fetch with Authorization → Blob → object URL.
    // Nothing is downloaded until the user clicks "Recording" (preload="none" kept).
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
        if (window.ElMessage) window.ElMessage.error(e.message || String(e));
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

    async function load(silent) {
      if (inflight) return;
      inflight = true;
      if (silent !== true) loading.value = true; error.value = null;
      try {
        const offset = (currentPage.value - 1) * pageSize.value;
        const params = new URLSearchParams();
        params.set('limit', pageSize.value);
        params.set('offset', offset);
        // 搜索条件
        if (q.caller) params.set('caller', q.caller);
        if (q.callee) params.set('callee', q.callee);
        if (q.call_id) params.set('call_id', q.call_id);
        if (q.from_ip) params.set('from_ip', q.from_ip);
        if (q.disposition) params.set('disposition', q.disposition);
        if (q.duration_min != null && q.duration_min !== '') params.set('duration_min', q.duration_min);
        if (q.duration_max != null && q.duration_max !== '') params.set('duration_max', q.duration_max);
        // Tab 切换 → malicious= filter
        if (activeTab.value === 'malicious') params.set('malicious', '1');
        else if (activeTab.value === 'normal') params.set('malicious', '0');
        // 排序
        if (sortBy.value !== 'start_time') params.set('sort_by', sortBy.value);
        if (sortDir.value !== 'desc') params.set('sort_dir', sortDir.value);

        const data = await API.get(`/cdrs?${params.toString()}`);
        rows.value = data.items || [];
        total.value = data.total || 0;
      } catch (e) {
        if (isCoreOfflineError(e.message)) { console.warn('[live] core offline:', e.message); }
        else error.value = e.message;
      } finally {
        inflight = false;
        if (silent !== true) loading.value = false;
      }
    }
    onMounted(() => { load(); timer = setInterval(() => load(true), 10000); });
    onBeforeUnmount(() => {
      clearInterval(timer);
      Object.values(recUrls).forEach((u) => { try { URL.revokeObjectURL(u); } catch { /* ignore */ } });
    });
    return { rows, total, loading, error, pageSize, currentPage, totalPages, goPage,
             getRecUrl, isVideoRec, getMeta, ringTime, formatBillsec, fmtIso, isoMs,
             recUrls, loadRec, recName, srcIp, banIp,
             tabs, activeTab, q, sortBy, sortDir, resetFilters,
             load };  // ← load + pageSize 必须都 return，模板 v-if="total > pageSize" 靠它
  },
});

// ===== 性能指标（Prometheus） =====
app.component('metrics-live', {
  template: `
    <div>
      <h2 class="text-lg font-semibold mb-4"><i class="fa-solid fa-chart-line"></i> Prometheus 指标</h2>
      <div v-if="loading" class="text-gray-400">{{ t('Loading...') }}</div>
      <div v-else-if="error" class="text-red-500">⚠ {{ error }}</div>
      <div v-else class="grid grid-cols-1 md:grid-cols-2 gap-2">
        <div v-for="(v, k) in metrics" :key="k" class="flex justify-between px-3 py-2 border rounded hover:bg-blue-50/50">
          <span class="font-mono text-xs text-gray-600">{{ k }}</span>
          <span class="font-mono text-sm font-semibold text-blue-700">{{ v }}</span>
        </div>
      </div>
    </div>
  `,
  setup() {
    const metrics = ref({}), loading = ref(false), error = ref(null);
    let timer;
    let inflight = false;
    async function load(silent) {
      if (inflight) return;
      inflight = true;
      if (silent !== true) loading.value = true; error.value = null;
      try {
        metrics.value = await API.get('/metrics');
      } catch (e) {
        if (isCoreOfflineError(e.message)) { console.warn('[live] core offline:', e.message); }
        else error.value = e.message;
      } finally {
        inflight = false;
        if (silent !== true) loading.value = false;
      }
    }
    onMounted(() => { load(); timer = setInterval(() => load(true), 10000); });
    onBeforeUnmount(() => clearInterval(timer));
    return { metrics, loading, error };
  },
});

// ===== Reg Status =====
app.component('registrations-live', {
  template: `
    <div>
      <div class="flex items-center justify-between mb-4">
        <h2 class="text-lg font-semibold"><i class="fa-solid fa-user-check"></i> {{ t('Registration status') }}
          <span v-if="total" class="text-sm text-gray-500">
            ({{ shown }} <span v-if="total > shown"> · {{ total }} {{ t('registration endpoints') }}</span>)
          </span>
        </h2>
        <div v-if="truncated" class="text-xs text-yellow-600">{{ t('⚠ Output truncated') }}</div>
      </div>
      <!-- 搜索栏（debounce → 后端 DB 原生过滤） -->
      <div class="flex items-center gap-2 mb-3">
        <el-input
          v-model="searchKeyword"
          size="small"
          style="width:280px"
          :placeholder="t('Search extension/AoR/contact...')"
          clearable
        >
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
      <table v-else class="live-table w-full text-sm border-collapse">
        <thead><tr class="bg-gray-50 border-b">
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Extension') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('AoR') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">Contact（原始）</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('NAT') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Received') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Public contact') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Transport') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Registered') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Remaining') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Status') }}</th>
        </tr></thead>
        <tbody>
          <tr v-for="(row, idx) in rows" :key="row.user + '-' + row.received_ip + '-' + idx" class="border-b hover:bg-blue-50/50">
            <td class="px-3 py-2 font-mono text-sm font-semibold text-blue-700">{{ row.user || '-' }}</td>
            <td class="px-3 py-2 font-mono text-xs text-gray-600">{{ row.aor || '-' }}</td>
            <td class="px-3 py-2 font-mono text-xs text-gray-500 truncate max-w-[240px]" :title="row.contact">{{ row.contact || '-' }}</td>
            <!-- NAT 标记 -->
            <td class="px-3 py-2 text-xs">
              <span v-if="row.nat_detected" class="inline-block px-1.5 py-0.5 rounded text-white bg-amber-500 font-semibold">{{ t('NAT') }}</span>
              <span v-else-if="row.received_ip && row.received_ip.length" class="text-green-600 font-medium">无</span>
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
      <!-- 分页器（后端 DB 原生分页，避免前端全量加载大表） -->
      <div v-if="total > pageSize" class="flex justify-end pt-2">
        <el-pagination
          v-model:current-page="currentPage"
          :page-size="pageSize"
          :total="total"
          layout="total, prev, pager, next"
          small
          background
          @current-change="onPageChange"
        ></el-pagination>
      </div>
    </div>
  `,
  setup() {
    const data = ref(null), loading = ref(false), error = ref(null);
    const searchKeyword = ref('');
    const currentPage = ref(1);
    const pageSize = ref(50);
    const loadDebouncing = ref(false);
    let debounceTimer = null;
    let inflight = false;
    let autoRefreshTimer = null;

    // 直接用后端返回的行（DB 已经 keyword 过滤 + 分页）
    const rows = computed(() => (data.value && data.value.bindings) || []);
    const total = computed(() => data.value?.registrations || 0);
    const shown = computed(() => rows.value.length);
    const truncated = computed(() => data.value?.truncated || false);

    // 每次 keyword 变化（停止输入 300ms 后）→ 后端 DB 原生过滤
    watch(searchKeyword, () => {
      if (debounceTimer) clearTimeout(debounceTimer);
      loadDebouncing.value = true;
      debounceTimer = setTimeout(() => {
        currentPage.value = 1;  // 搜索变化回到第一页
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

    function fmtDur(sec) {
      if (sec == null) return '-';
      sec = Math.max(0, sec);
      if (sec < 60) return sec + 's';
      if (sec < 3600) return Math.floor(sec/60) + 'm' + (sec%60 ? (sec%60) + 's' : '');
      const h = Math.floor(sec/3600), m = Math.floor((sec%3600)/60);
      return h + 'h' + (m ? m + 'm' : '');
    }
    function renewClass(sec) {
      if (sec == null || sec < 0) return 'text-yellow-600 font-medium';
      if (sec < 60) return 'text-red-600 font-medium';
      return 'text-gray-600';
    }

    // 后端 DB 原生过滤 + 分页
    async function load(silent) {
      if (inflight) return;
      inflight = true;
      if (silent !== true) loading.value = true; error.value = null;
      try {
        const params = new URLSearchParams();
        if (searchKeyword.value && searchKeyword.value.trim()) {
          params.set('keyword', searchKeyword.value.trim());
        }
        params.set('limit', pageSize.value);
        params.set('offset', (currentPage.value - 1) * pageSize.value);
        const url = '/registrations?' + params.toString();
        data.value = await API.get(url);
      } catch (e) { error.value = e.message; }
      finally {
        inflight = false;
        if (silent !== true) loading.value = false;
      }
    }

    onMounted(() => {
      load();
      // 只在无 keyword 且在第一页时自动刷新（keyword 搜索时用户可能在逐页翻，自动刷新会打乱偏移）
      autoRefreshTimer = setInterval(() => {
        if (!searchKeyword.value && currentPage.value === 1) {
          load(true);
        }
      }, 5000);
    });
    onBeforeUnmount(() => {
      if (autoRefreshTimer) clearInterval(autoRefreshTimer);
      if (debounceTimer) clearTimeout(debounceTimer);
    });

    return { rows, total, shown, truncated, loading, error, fmtDur, renewClass,
             searchKeyword, currentPage, pageSize, loadDebouncing, clearSearch, onPageChange };
  },
});

// ===== 费率管理（完整 CRUD） =====
app.component('rates-live', crudTable(
  { label: t('Rate Table'), icon: 'fa-solid fa-coins' },
  '/rates',
  [
    { key: 'prefix', label: t('Prefix') },
    { key: 'name', label: t('Name') },
    { key: 'price_per_min_uc', label: t('Rate/min (µ)') },
    { key: 'connect_fee_uc',   label: t('Connect fee (µ)') },
    { key: 'bill_inc_s',      label: t('Billing block (s)') },
    { key: 'min_bill_s',      label: t('Min bill (s)') },
    { key: 'enabled',         label: t('Enable'), type: 'bool' },
  ],
  [
    { key: 'prefix',          label: t('Prefix'),              type: 'text',   required: true, placeholder: 'e.g. 86, 8610, 44' },
    { key: 'name',            label: t('Name'),                type: 'text',   default: '' },
    { key: 'price_per_min_uc',label: t('Rate/min (µ)'),       type: 'number', default: 0, help: t('Micro-units per minute (1e-6 CNY)') },
    { key: 'connect_fee_uc',  label: t('Connect fee (µ)'),     type: 'number', default: 0 },
    { key: 'bill_inc_s',      label: t('Billing block (s)'),   type: 'select', default: 60,
      options: [
        { value: 30,  label: t('Per 30 seconds') },
        { value: 60,  label: t('Per minute (60s)') },
        { value: 180, label: t('Per 3 minutes') },
        { value: 300, label: t('Per 5 minutes') },
      ],
      help: t('Per-call billing granularity') },
    { key: 'min_bill_s',      label: t('Min bill (s)'),       type: 'number', default: 60, help: t('Minimum billing seconds per call (≥ bill_inc_s)') },
    { key: 'enabled',         label: t('Enable'),              type: 'bool',   default: true },
  ],
));

// ===== 账户余额（完整 CRUD：open/close + edit credit_limit/description） =====
app.component('balances-live', crudTable(
  { label: t('Account Balance'), icon: 'fa-solid fa-wallet' },
  '/balances',
  [
    { key: 'account_key',     label: t('Account Key') },
    { key: 'balance_uc',      label: t('Balance (µ)') },
    { key: 'credit_limit_uc', label: t('Credit limit (µ)') },
    { key: 'description',     label: t('Description') },
  ],
  [
    { key: 'account_key',     label: t('Account Key'),     type: 'text',   required: true, help: t('Unique account identifier (e.g. tenant-001)') },
    { key: 'balance_uc',      label: t('Opening balance (µ)'), type: 'number', default: 0, help: t('Initial credit in micro-units (1e-6 CNY)') },
    { key: 'credit_limit_uc', label: t('Credit limit (µ)'),   type: 'number', default: 0 },
    { key: 'description',     label: t('Description'),       type: 'textarea' },
  ],
));

// ===== MediaSession（bridge/transcode） =====
app.component('transcode-live', {
  template: `
    <div>
      <div class="flex items-center justify-between mb-4">
        <h2 class="text-lg font-semibold"><i class="fa-solid fa-microphone"></i>{{ t(' Media Bridge sessions') }}</h2>
        <span class="text-xs text-gray-500">{{ t('Active sessions:') }} {{ total }}</span>
      </div>
      <!-- 搜索栏 -->
      <div class="flex items-center gap-2 mb-3">
        <el-input
          v-model="searchKeyword"
          size="small"
          style="width:260px"
          :placeholder="t('Search call_key/rtp...')"
          clearable
        >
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
        {{ searchKeyword ? t('No matching sessions') : t('无活跃Media sessions') }}
      </div>
      <table v-else class="live-table w-full text-sm border-collapse">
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
          <tr v-for="(row, idx) in pagedRows" :key="idx" class="border-b hover:bg-blue-50/50">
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
            <td class="px-3 py-2 font-mono text-right"
                :class="row.drops > 0 ? 'text-red-600' : 'text-gray-400'">{{ row.drops }}</td>
          </tr>
        </tbody>
      </table>
      <!-- 分页器 -->
      <div v-if="filteredRows.length > pageSize" class="flex justify-end pt-2">
        <el-pagination
          v-model:current-page="currentPage"
          :page-size="pageSize"
          :total="filteredRows.length"
          layout="total, prev, pager, next"
          small
          background
        ></el-pagination>
      </div>
    </div>
  `,
  setup() {
    const rows = ref([]), total = ref(0), loading = ref(false), error = ref(null);
    const searchKeyword = ref('');
    const currentPage = ref(1);
    const pageSize = ref(50);
    // 前端过滤 + 分页
    const filteredRows = computed(() => {
      const kw = (searchKeyword.value || '').trim().toLowerCase();
      if (!kw) return rows.value;
      return rows.value.filter(row => {
        const hay = [row.call_key_ptr, row.mode, row.a_rtp, row.b_rtp]
          .filter(v => v != null).join(' ').toLowerCase();
        return hay.includes(kw);
      });
    });
    const pagedRows = computed(() => {
      const start = (currentPage.value - 1) * pageSize.value;
      return filteredRows.value.slice(start, start + pageSize.value);
    });
    watch(searchKeyword, () => { currentPage.value = 1; });

    let timer;
    let inflight = false;
    async function load(silent) {
      if (inflight) return;
      inflight = true;
      if (silent !== true) loading.value = true; error.value = null;
      try {
        const data = await API.get('/transcode');
        rows.value = data.sessions || [];
        total.value = data.total || rows.value.length;
      } catch (e) {
        if (isCoreOfflineError(e.message)) { console.warn('[live] core offline:', e.message); }
        else error.value = e.message;
      } finally {
        inflight = false;
        if (silent !== true) loading.value = false;
      }
    }
    onMounted(() => { load(); timer = setInterval(() => load(true), 3000); });
    onBeforeUnmount(() => clearInterval(timer));
    return { filteredRows, pagedRows, total, loading, error, searchKeyword, currentPage, pageSize };
  },
});

// ===== Billing 管理（Phase 2） =====
app.component('billing-page', {
  template: `
    <div>
      <!-- ==== 顶部：计费启停 + 状态卡片 ==== -->
      <div class="grid grid-cols-1 md:grid-cols-4 gap-4 mb-6">
        <!-- 启停开关卡片 -->
        <div class="bg-white rounded-lg border border-gray-200 p-4 md:col-span-2">
          <div class="flex items-center justify-between">
            <div>
              <h2 class="text-lg font-semibold"><i class="fa-solid fa-chart-line text-blue-600"></i> {{ t('Billing') }}</h2>
              <p class="text-xs text-gray-500 mt-1">Phase 2 · L4v2+L4v3 tick · L5 OVERDRAWN kill</p>
            </div>
            <label class="flex items-center gap-3 cursor-pointer select-none">
              <span class="text-sm font-medium" :class="billingEnabled ? 'text-green-600' : 'text-gray-400'">
                {{ billingEnabled ? '● 已启用' : '○ 已关闭' }}
              </span>
              <input type="checkbox" class="sr-only peer" v-model="switchLoading" :disabled="switchBusy"
                     @change="toggleBilling">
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
            <a href="#/rates" class="hover:text-blue-600"><i class="fa-solid fa-coins"></i> 费率管理 →</a>
            <a href="#/balances" class="hover:text-blue-600"><i class="fa-solid fa-wallet"></i> 账户余额 →</a>
            <a href="#/transcode" class="hover:text-blue-600"><i class="fa-solid fa-microphone"></i> 媒体会话 →</a>
          </div>
        </div>

        <!-- 活跃 reservation -->
        <div class="bg-white rounded-lg border border-gray-200 p-4">
          <div class="text-xs text-gray-500 mb-1">活跃 Reservation</div>
          <div class="text-2xl font-bold" :class="resvTotal > 0 ? 'text-blue-600' : 'text-gray-400'">
            {{ resvTotal }}
          </div>
          <div class="text-xs text-gray-400 mt-1">每 5s 刷新</div>
        </div>

        <!-- 总预占金额 -->
        <div class="bg-white rounded-lg border border-gray-200 p-4">
          <div class="text-xs text-gray-500 mb-1">总预占 Reserved</div>
          <div class="text-2xl font-bold" :class="totalReserved > 0 ? 'text-orange-600' : 'text-gray-400'">
            {{ (totalReserved / 1000000).toFixed(2) }}
            <span class="text-sm font-normal">元</span>
          </div>
          <div class="text-xs text-gray-400 mt-1">累计 reserved_uc / 1e6</div>
        </div>
      </div>

      <!-- ==== 活跃 Reservation 表格 ==== -->
      <div class="bg-white rounded-lg border border-gray-200">
        <div class="flex items-center justify-between px-4 py-3 border-b">
          <h3 class="font-semibold text-gray-700"><i class="fa-solid fa-list-check text-blue-500"></i> 活跃通话 Reservation</h3>
          <div class="flex items-center gap-3">
            <span class="text-xs text-gray-400" v-if="!enabledLoadError">
              <span v-if="billingEnabled">计费已启用 · tick 正常</span>
              <span v-else>计费已关闭 · tick 旁路跳过</span>
            </span>
            <el-input
              v-model="resvKeyword"
              size="small"
              style="width:220px"
              :placeholder="t('Search call/account...')"
              clearable
            >
              <template #prefix><i class="fa-solid fa-magnifying-glass text-gray-400"></i></template>
            </el-input>
            <button @click="resvPage=1; loadReservations()" class="text-xs px-2 py-1 rounded border hover:bg-gray-50"
                    :disabled="resvLoading">
              <i class="fa-solid fa-rotate-right" :class="{ 'animate-spin': resvLoading }"></i> 刷新
            </button>
          </div>
        </div>
        <div v-if="resvLoading && !resvRows.length" class="p-8 text-center text-gray-400">加载中...</div>
        <div v-else-if="resvError" class="p-6 text-center text-red-500">⚠ {{ resvError }}</div>
        <div v-else-if="!filteredResvRows.length" class="p-12 text-center text-gray-400">
          <i class="fa-solid fa-phone-slash text-4xl mb-3 opacity-30"></i>
          <div>{{ resvKeyword ? t('No matching reservations') : '暂无活跃通话 Reservation' }}</div>
          <div class="text-xs mt-1">发起通话后，L4 tick 会显示每个通话的实时预占</div>
        </div>
        <table v-else class="live-table w-full text-sm border-collapse">
          <thead><tr class="bg-gray-50 border-b">
            <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('ID') }}</th>
            <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Call-ID') }}</th>
            <th class="px-3 py-2 text-left font-medium text-gray-600">账户</th>
            <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Billsec') }}</th>
            <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Reserved') }} (元)</th>
            <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Called') }}</th>
            <th class="px-3 py-2 text-right font-medium text-gray-600">{{ t('Trunk') }}</th>
          </tr></thead>
          <tbody>
            <tr v-for="(row, idx) in pagedResvRows" :key="idx" class="border-b hover:bg-blue-50/50">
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
        <!-- Reservations 分页器 -->
        <div v-if="filteredResvRows.length > resvPageSize" class="flex justify-end px-4 pb-3">
          <el-pagination
            v-model:current-page="resvPage"
            :page-size="resvPageSize"
            :total="filteredResvRows.length"
            layout="total, prev, pager, next"
            small
            background
          ></el-pagination>
        </div>
      </div>
    </div>
  `,
  setup() {
    const billingEnabled = ref(false);
    const switchLoading = ref(false);    // 双向绑定的"视觉 loading"
    const switchBusy = ref(false);        // API 调用锁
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
    let resvTimer;
    let resvInflight = false;

    // 前端过滤 + 分页
    const filteredResvRows = computed(() => {
      const kw = (resvKeyword.value || '').trim().toLowerCase();
      if (!kw) return resvRows.value;
      return resvRows.value.filter(r => {
        const hay = [r.call, r.acct, r.called, r.trunk_id]
          .filter(v => v != null).join(' ').toLowerCase();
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

    async function toggleBilling() {
      if (switchBusy.value) { switchLoading.value = !switchLoading.value; return; }
      const want = switchLoading.value;  // 已经是新 state（v-model 先更新了）
      switchBusy.value = true;
      switchMsg.value = '';
      try {
        const data = await API.put('/enabled', { enabled: want });
        billingEnabled.value = want;
        switchMsg.value = want
          ? `✓ 计费已启用（热切换生效中，tick 3s 内开始跑）`
          : `✓ 计费已关闭（reserve/settle/tick 全旁路）`;
        switchMsgOk.value = true;
      } catch (e) {
        switchLoading.value = !want;  // 回滚视觉 state
        switchMsg.value = `✗ 切换失败：${e.message}`;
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

    return {
      billingEnabled, switchLoading, switchBusy, switchMsg, switchMsgOk, enabledLoadError,
      resvRows, resvTotal, resvLoading, resvError, totalReserved,
      resvKeyword, resvPage, resvPageSize, filteredResvRows, pagedResvRows,
      loadReservations, toggleBilling, truncate,
    };
  },
});

// ===== Codec Registry (read-only, core self-registered) =====
app.component('codecs-live', livePanel(t('Codec Registry'), 'fa-solid fa-code', [
  { key: 'name',         label: t('Codec Name') },
  { key: 'pt',           label: t('PT') },
  { key: 'sample_rate',  label: t('Sample Rate') },
  { key: 'channels',     label: t('Channels') },
  { key: 'ptime_ms',     label: t('PTIME (ms)') },
  { key: 'decode',       label: t('Dec'),   fmt: (v) => (v ? '✓' : '-') },
  { key: 'encode',       label: t('Enc'),   fmt: (v) => (v ? '✓' : '-') },
  { key: 'source',       label: t('Source') },
  { key: 'media_type',   label: t('Media Type') },
], '/codecs', { refreshMs: 10000 }));

// ===== Queue Agent State（忙线 / 置忙）=====
// 数据源：GET /queues/agents → C 侧 cc.agent_list（已跟踪的分机）
// 置忙/恢复：POST /queues/agents/{pause,resume} → C 侧 cc.agent_* 命令
// 说明：分机只有在“通话中/振铃”或“已置忙”后才会进入跟踪表，因此空闲且
// 从未通话的座席不在表格里；顶部手动区可直接指定分机置忙。
app.component('queue-agents', {
  template: `
    <div>
      <div class="flex items-center justify-between mb-4">
        <h2 class="text-lg font-semibold"><i class="fa-solid fa-user-clock"></i> 队列座席状态
          <span v-if="rows.length" class="text-sm text-gray-500">({{ shownRows.length }}/{{ rows.length }})</span>
        </h2>
        <div class="flex items-center gap-2 text-xs text-gray-500">
          <span>{{ t('Last updated:') }} {{ lastUpdated }}</span>
          <button @click="load()" class="px-2 py-1 border rounded hover:bg-gray-50">
            <i class="fa-solid fa-rotate"></i> {{ t('Refresh') }}
          </button>
        </div>
      </div>

      <div class="flex flex-wrap items-center gap-2 mb-3">
        <el-input v-model="ext" size="small" style="width:140px" :placeholder="t('Extension')" clearable />
        <el-input v-model="tenant" size="small" style="width:200px" placeholder="租户（如 nsbc.local）" clearable />
        <el-select v-model="reason" size="small" style="width:150px">
          <el-option :value="1" label="小休 / 午餐" />
          <el-option :value="2" label="培训" />
          <el-option :value="3" label="其他" />
        </el-select>
        <button :disabled="acting" @click="pauseExt"
          class="px-3 py-1.5 text-sm bg-amber-600 hover:bg-amber-700 text-white rounded disabled:opacity-50">置忙</button>
        <button :disabled="acting" @click="resumeExt"
          class="px-3 py-1.5 text-sm bg-green-600 hover:bg-green-700 text-white rounded disabled:opacity-50">恢复</button>
        <el-input v-model="filter" size="small" style="width:160px" placeholder="过滤分机" clearable />
      </div>

      <div v-if="loading" class="text-gray-400">{{ t('Loading...') }}</div>
      <div v-else-if="error" class="text-red-500">⚠ {{ error }}</div>
      <div v-else-if="!shownRows.length" class="text-center text-gray-400 py-10">
        暂无已跟踪分机（通话中或置忙后才会出现在这里；也可在上方直接指定分机置忙）
      </div>
      <table v-else class="live-table w-full text-sm border-collapse">
        <thead><tr class="bg-gray-50 border-b">
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Tenant') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">{{ t('Extension') }}</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">忙线</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">置忙</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">原因</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">最近变更</th>
          <th class="px-3 py-2 text-left font-medium text-gray-600">操作</th>
        </tr></thead>
        <tbody>
          <tr v-for="r in shownRows" :key="(r.tenant || '') + ':' + r.ext" class="border-b hover:bg-blue-50/50">
            <td class="px-3 py-2 text-xs text-gray-600">{{ r.tenant || '-' }}</td>
            <td class="px-3 py-2 font-mono text-sm font-semibold text-blue-700">{{ r.ext }}</td>
            <td class="px-3 py-2 text-xs">
              <span v-if="r.busy" class="text-amber-600 font-medium">通话中 ×{{ r.busy }}</span>
              <span v-else class="text-gray-400">空闲</span>
            </td>
            <td class="px-3 py-2 text-xs">
              <span v-if="r.paused" class="inline-block px-1.5 py-0.5 rounded text-white bg-amber-500 font-semibold">置忙</span>
              <span v-else class="text-green-600">就绪</span>
            </td>
            <td class="px-3 py-2 text-xs text-gray-600">{{ reasonText(r.reason) }}</td>
            <td class="px-3 py-2 text-xs text-gray-500">{{ fmtTime(r.since_ms) }}</td>
            <td class="px-3 py-2">
              <button v-if="!r.paused" :disabled="acting" @click="pauseRow(r)"
                class="px-2 py-1 text-xs text-amber-600 border border-amber-300 rounded hover:bg-amber-50 disabled:opacity-50">置忙</button>
              <button v-else :disabled="acting" @click="resumeRow(r)"
                class="px-2 py-1 text-xs text-green-600 border border-green-300 rounded hover:bg-green-50 disabled:opacity-50">恢复</button>
            </td>
          </tr>
        </tbody>
      </table>
    </div>
  `,
  setup() {
    const rows = ref([]), loading = ref(false), error = ref(null);
    const lastUpdated = ref('');
    const ext = ref(''), tenant = ref(''), reason = ref(1), filter = ref('');
    const acting = ref(false);
    let timer = null, inflight = false;

    const shownRows = computed(() => {
      const k = filter.value.trim();
      if (!k) return rows.value;
      return rows.value.filter(r => String(r.ext || '').includes(k));
    });

    function reasonText(n) {
      return n === 1 ? '小休/午餐' : n === 2 ? '培训' : n === 3 ? '其他' : '-';
    }

    async function load(silent) {
      if (inflight) return;
      inflight = true;
      if (silent !== true) loading.value = true;
      try {
        const r = await API.get('/queues/agents');
        rows.value = Array.isArray(r.items) ? r.items : [];
        error.value = null;
        lastUpdated.value = new Date().toLocaleTimeString();
      } catch (e) {
        // Core 未启动（502/503）时保留上次数据，不刷红条
        if (silent !== true) error.value = e.message;
      } finally {
        inflight = false;
        if (silent !== true) loading.value = false;
      }
    }

    async function act(kind, tn, ex, rs) {
      acting.value = true;
      try {
        const body = { tenant: tn, ext: ex };
        if (kind === 'pause') body.reason = rs;
        await API.post('/queues/agents/' + kind, body);
        window.ElMessage.success(`分机 ${ex} ${kind === 'pause' ? '已置忙' : '已恢复'}`);
        await load(true);
      } catch (e) {
        window.ElMessage.error(e.message || '操作失败');
      } finally {
        acting.value = false;
      }
    }

    function pauseRow(r) { return act('pause', r.tenant || '', r.ext, reason.value); }
    function resumeRow(r) { return act('resume', r.tenant || '', r.ext, 0); }

    function pauseExt() {
      const ex = ext.value.trim(), tn = tenant.value.trim();
      if (!ex) return window.ElMessage.warning('请输入分机号');
      if (!tn) return window.ElMessage.warning('请输入租户（如 nsbc.local）');
      return act('pause', tn, ex, reason.value);
    }
    function resumeExt() {
      const ex = ext.value.trim(), tn = tenant.value.trim();
      if (!ex) return window.ElMessage.warning('请输入分机号');
      if (!tn) return window.ElMessage.warning('请输入租户（如 nsbc.local）');
      return act('resume', tn, ex, 0);
    }

    onMounted(() => {
      load();
      timer = setInterval(() => load(true), 5000);
    });
    onBeforeUnmount(() => { if (timer) clearInterval(timer); });

    return { rows, shownRows, loading, error, lastUpdated, ext, tenant, reason, filter,
             acting, reasonText, fmtTime, load, pauseRow, resumeRow, pauseExt, resumeExt };
  },
});


