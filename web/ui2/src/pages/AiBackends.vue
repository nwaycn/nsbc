<template>
  <div class="space-y-4">
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-robot"></i></span><h2 class="ui-page-title">{{ t('AI Backends') }}</h2>
      <div class="flex items-center gap-2">
        <el-input v-model="keyword" size="small" :placeholder="t('Search name / provider...')" clearable style="width:220px"
          @keyup.enter="load"></el-input>
        <el-button type="primary" size="small" @click="openCreate">
          <el-icon><Plus /></el-icon>{{ t('New') }}
        </el-button>
      </div>
    </div>

    <el-table :data="items" border stripe size="default" style="width:100%">
      <el-table-column type="index" label="#" width="55" align="center"></el-table-column>
      <el-table-column prop="name" :label="t('Name')" min-width="140"></el-table-column>
      <el-table-column prop="nsb_web_url" :label="t('nsb-web URL')" min-width="180">
        <template #default="{ row }"><code class="text-xs">{{ row.nsb_web_url }}</code></template>
      </el-table-column>
      <el-table-column prop="llm_provider" :label="t('LLM')" width="100" align="center">
        <template #default="{ row }"><el-tag size="small" effect="plain">{{ row.llm_provider }}</el-tag></template>
      </el-table-column>
      <el-table-column prop="llm_model" :label="t('Model')" width="140" align="center">
        <template #default="{ row }"><span class="text-xs text-slate-500">{{ row.llm_model || '—' }}</span></template>
      </el-table-column>
      <el-table-column prop="asr_provider" :label="t('ASR')" width="100" align="center">
        <template #default="{ row }"><el-tag size="small" type="success" effect="plain">{{ row.asr_provider }}</el-tag></template>
      </el-table-column>
      <el-table-column prop="tts_provider" :label="t('TTS')" width="100" align="center">
        <template #default="{ row }"><el-tag size="small" type="warning" effect="plain">{{ row.tts_provider }}</el-tag></template>
      </el-table-column>
      <el-table-column prop="transfer_dest" :label="t('Transfer to agent')" width="100" align="center">
        <template #default="{ row }">
          <span v-if="row.transfer_dest" class="text-sm font-mono text-amber-600">{{ row.transfer_dest }}</span>
          <span v-else class="text-slate-400 text-xs">—</span>
        </template>
      </el-table-column>
      <el-table-column prop="barge_in" :label="t('Barge-in')" width="70" align="center">
        <template #default="{ row }">
          <span v-if="row.barge_in" class="text-green-600 font-bold">✓</span>
          <span v-else class="text-slate-300">—</span>
        </template>
      </el-table-column>
      <el-table-column prop="enabled" :label="t('Enabled')" width="80" align="center">
        <template #default="{ row }">
          <el-tag :type="row.enabled ? 'success' : 'info'" effect="light" size="small" round>
            {{ row.enabled ? t('ON') : t('OFF') }}
          </el-tag>
        </template>
      </el-table-column>
      <el-table-column prop="updated_at" :label="t('Updated')" width="180">
        <template #default="{ row }"><span class="text-xs text-slate-400">{{ row.updated_at }}</span></template>
      </el-table-column>
      <el-table-column :label="t('Actions')" width="150" align="center" fixed="right">
        <template #default="{ row }">
          <el-button link type="primary" size="small" @click="openEdit(row)">{{ t('Edit') }}</el-button>
          <el-popconfirm :title="t('Delete this AI backend?')" @confirm="del(row.id)">
            <template #reference><el-button link type="danger" size="small">{{ t('Delete') }}</el-button></template>
          </el-popconfirm>
        </template>
      </el-table-column>
    </el-table>

    <!-- 新建/编辑弹窗 -->
    <el-dialog v-model="showModal" :title="editingId ? t('Edit AI Backend') : t('New AI Backend')" width="820px" destroy-on-close>
      <el-form tag="div" :model="form" label-position="top">
        <el-tabs v-model="activeTab">
          <!-- Tab 1: 基本 -->
          <el-tab-pane :label="t('Basic info')" name="basic">
            <div class="grid grid-cols-2 gap-4">
              <el-form-item :label="t('Name')" required>
                <el-input v-model="form.name" :placeholder="t('e.g. default / doubao-cn / mock-test')"></el-input>
              </el-form-item>
              <el-form-item :label="t('Enable')">
                <el-switch v-model="form.enabled" :active-text="t('ON')" :inactive-text="t('OFF')"></el-switch>
              </el-form-item>
            </div>
            <el-form-item :label="t('Description')">
              <el-input v-model="form.description" type="textarea" :rows="2" :placeholder="t('Optional')"></el-input>
            </el-form-item>
          </el-tab-pane>

          <!-- Tab 2: 控制通道 -->
          <el-tab-pane :label="t('nsb-web control channel')" name="control">
            <el-form-item :label="t('nsb-web URL')">
              <el-input v-model="form.nsb_web_url" :placeholder="t('https://127.0.0.1:443')"></el-input>
              <div class="text-xs text-slate-400 mt-1">{{ t('The AI agent calls the nsb-web HTTP API at this URL to place SIP calls') }}</div>
            </el-form-item>
            <div class="grid grid-cols-2 gap-4">
              <el-form-item :label="t('Transport')">
                <el-select v-model="form.transport" style="width:100%">
                  <el-option value="https" :label="t('HTTPS (recommended)')"></el-option>
                  <el-option value="http" :label="t('HTTP (intranet development)')"></el-option>
                  <el-option value="wss" :label="t('WSS (WebSocket Secure)')"></el-option>
                  <el-option value="ws" :label="t('WS (WebSocket)')"></el-option>
                </el-select>
              </el-form-item>
              <el-form-item :label="t('TLS certificate verification')">
                <el-switch v-model="form.insecure"
                  :active-text="t('Skip verification')" :inactive-text="t('Strict verification')"></el-switch>
                <div class="text-xs text-slate-400 mt-1">{{ t('For self-signed certificates on the intranet it is best to skip verification') }}</div>
              </el-form-item>
            </div>
            <el-form-item :label="t('API Token')">
              <el-input v-model="form.nsb_web_token" type="password" form="nsbc-f" show-password :placeholder="t('Obtained from nsb-web /api/v1/login')"></el-input>
            </el-form-item>
          </el-tab-pane>

          <!-- Tab 3: LLM -->
          <el-tab-pane :label="t('LLM')" name="llm">
            <div class="grid grid-cols-2 gap-4">
              <el-form-item :label="t('LLM Provider')">
                <el-select v-model="form.llm_provider" style="width:100%">
                  <el-option value="mock" :label="t('mock (built-in echo, for development)')"></el-option>
                  <el-option value="openai" :label="t('OpenAI / compatible (gpt-4o-mini and similar)')"></el-option>
                  <el-option value="doubao" :label="t('Doubao / Volcano Ark')"></el-option>
                  <el-option value="ollama" :label="t('Ollama (self-hosted)')"></el-option>
                  <el-option value="bridge" :label="t('MiniCPM-o bridge (llama.cpp-omni)')"></el-option>
                  <el-option value="qwen" :label="t('Qwen')"></el-option>
                </el-select>
              </el-form-item>
              <el-form-item :label="t('Model')">
                <el-input v-model="form.llm_model" :placeholder="t('gpt-4o-mini')"></el-input>
              </el-form-item>
            </div>
            <el-form-item :label="t('API Key')">
              <el-input v-model="form.llm_api_key" type="password" form="nsbc-f" show-password :placeholder="t('sk-...')"></el-input>
            </el-form-item>
            <el-form-item :label="t('Endpoint (optional, custom URL)')">
              <el-input v-model="form.llm_endpoint" :placeholder="t('https://api.openai.com/v1')"></el-input>
              <div class="text-xs text-slate-400 mt-1">{{ t('Leave empty = provider default URL; fill it in for self-hosted or proxied deployments') }}</div>
            </el-form-item>
          </el-tab-pane>

          <!-- Tab 4: ASR -->
          <el-tab-pane :label="t('ASR')" name="asr">
            <div class="grid grid-cols-2 gap-4">
              <el-form-item :label="t('ASR Provider')">
                <el-select v-model="form.asr_provider" style="width:100%">
                  <el-option value="nway" :label="t('nway (built into NSBC, via Event Client)')"></el-option>
                  <el-option value="whisper" :label="t('Whisper / faster-whisper')"></el-option>
                  <el-option value="aliyun" :label="t('Alibaba Cloud Intelligent Speech')"></el-option>
                  <el-option value="tencent" :label="t('Tencent Cloud ASR')"></el-option>
                </el-select>
              </el-form-item>
              <el-form-item :label="t('ASR address')">
                <el-input v-model="form.asr_addr" :placeholder="t('127.0.0.1:8089')"></el-input>
              </el-form-item>
            </div>
          </el-tab-pane>

          <!-- Tab 5: TTS -->
          <el-tab-pane :label="t('TTS')" name="tts">
            <div class="grid grid-cols-2 gap-4">
              <el-form-item :label="t('TTS Provider')">
                <el-select v-model="form.tts_provider" style="width:100%">
                  <el-option value="nway" :label="t('nway (built into NSBC)')"></el-option>
                  <el-option value="edge" :label="t('Edge TTS (free, offline)')"></el-option>
                  <el-option value="aliyun" :label="t('Alibaba Cloud Intelligent Speech')"></el-option>
                  <el-option value="tencent" :label="t('Tencent Cloud TTS')"></el-option>
                </el-select>
              </el-form-item>
              <el-form-item :label="t('TTS address')">
                <el-input v-model="form.tts_addr" :placeholder="t('127.0.0.1:8090')"></el-input>
              </el-form-item>
            </div>
          </el-tab-pane>

          <!-- Tab 6: 呼叫控制 -->
          <el-tab-pane :label="t('Call control')" name="call">
            <div class="grid grid-cols-2 gap-4">
              <el-form-item :label="t('Transfer target')">
                <div class="flex gap-2 w-full">
                  <el-select v-model="transferKind" style="width:130px" @change="onTransferKindChange">
                    <el-option value="ext" :label="t('Extension')"></el-option>
                    <el-option value="queue" :label="t('Extension queue')"></el-option>
                    <el-option value="uri" label="SIP URI"></el-option>
                  </el-select>
                  <el-select v-if="transferKind === 'queue'" v-model="form.transfer_dest"
                    filterable allow-create default-first-option style="flex:1"
                    :placeholder="t('Select a queue (queue:<name>)')">
                    <el-option v-for="o in queueOptions" :key="o.value" :value="o.value" :label="o.label"></el-option>
                    <template #empty>
                      <div class="p-3 text-xs text-slate-400">
                        {{ t('No enabled extension queue yet, create and enable one on the Extension Queues page first.') }}
                      </div>
                    </template>
                  </el-select>
                  <el-input v-else v-model="form.transfer_dest" style="flex:1"
                    :placeholder="transferKind === 'uri' ? t('sip:1007@example.com') : t('e.g. 1007 or extension:1007')"></el-input>
                </div>
                <div class="text-xs text-slate-400 mt-1">
                  <b>{{ t('Extension') }}</b>: {{ t('transfer to a single extension') }} (1007 / <code>extension:1007</code>);<br>
                  <b>{{ t('Extension queue') }}</b>: {{ t('pick one currently ringable member by the queue strategy and transfer to that agent directly, without queueing') }};<br>
                  <b>SIP URI</b>: {{ t('the full URI is passed through as is.') }} <code>trunk:</code> / <code>gateway:</code> / <code>ivr:</code> {{ t('are not supported yet.') }}
                </div>
              </el-form-item>
              <el-form-item :label="t('VAD silence threshold')">
                <el-select v-model="form.vad_threshold" style="width:100%" clearable>
                  <el-option value="low" :label="t('low (most sensitive — soft speech triggers AI)')"></el-option>
                  <el-option value="default" :label="t('default (balanced)')"></el-option>
                  <el-option value="high" :label="t('high (strict — blocks breathing / AC noise)')"></el-option>
                </el-select>
              </el-form-item>
            </div>
            <div class="grid grid-cols-2 gap-4">
              <el-form-item :label="t('Barge-in (interrupt speech)')">
                <el-switch v-model="form.barge_in" :active-text="t('Allow')" :inactive-text="t('Forbid')"></el-switch>
                <div class="text-xs text-slate-400 mt-1">{{ t('Stop the TTS the LLM is playing as soon as the user starts talking') }}</div>
              </el-form-item>
              <el-form-item :label="t('Recording storage directory')">
                <el-input v-model="form.record_dir" :placeholder="t('/var/lib/nsbc/ai-records')"></el-input>
              </el-form-item>
            </div>
          </el-tab-pane>
        </el-tabs>
      </el-form>
      <template #footer>
        <el-button @click="showModal = false">{{ t('Cancel') }}</el-button>
        <el-button type="primary" :loading="saving" @click="save">{{ t('Save') }}</el-button>
      </template>
    </el-dialog>
  </div>
</template>

<script setup>
// 旧版：app.component('ai-backends', { template, setup })
// REST API: /ai-backends
import { ref, onMounted } from 'vue';
import { ElMessage } from 'element-plus';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const API_PATH = '/ai-backends';

const items = ref([]);
const keyword = ref('');
const showModal = ref(false);
const editingId = ref(null);
const activeTab = ref('basic');
const form = ref({});
const saving = ref(false);
const queueOptions = ref([]);   // [{ value: 'queue:xxx', label }]

/* 转人工目标类型：普通 ref + syncTransferKind() 初始化。
 * 不用 computed getter/setter——setter 清空旧值后 getter 立刻推回 ext，
 * 会造成 el-select 看起来"切换不过去"的死循环。 */
const transferKind = ref('ext');
function syncTransferKind() {
  const v = (form.value.transfer_dest || '').trim();
  if (v.startsWith('queue:')) transferKind.value = 'queue';
  else if (v.startsWith('sip:') || v.startsWith('sips:') || v.includes('@')) transferKind.value = 'uri';
  else transferKind.value = 'ext';
}
function onTransferKindChange(kind) {
  if (kind === 'queue') {
    if (!(form.value.transfer_dest || '').startsWith('queue:')) form.value.transfer_dest = '';
  } else if (kind === 'uri') {
    const v = form.value.transfer_dest || '';
    if (!v.startsWith('sip:') && !v.startsWith('sips:')) form.value.transfer_dest = '';
  } else {
    const v = form.value.transfer_dest || '';
    if (v.startsWith('queue:') || v.startsWith('sip:') || v.startsWith('sips:')) form.value.transfer_dest = '';
  }
}

async function fetchQueueOptions() {
  try {
    const r = await API.get('/queues?limit=500&offset=0');
    const enabled = (r.items || []).filter(q => q.enabled !== 0 && q.enabled !== false);
    queueOptions.value = enabled.map(q => {
      let n = 0;
      try { n = (JSON.parse(q.members_json || '[]') || []).length; } catch (e) { n = 0; }
      return { value: 'queue:' + q.name, label: t('Queue ') + q.name + ' (' + n + t(' member(s))') };
    });
  } catch (e) { /* 静默——/queues 503 时后端还没配 DB */ }
}

function defaultForm() {
  return {
    name: '',
    description: '',
    nsb_web_url: 'https://127.0.0.1:443',
    nsb_web_token: '',
    transport: 'https',
    insecure: true,
    llm_provider: 'mock',
    llm_api_key: '',
    llm_model: 'gpt-4o-mini',
    llm_endpoint: '',
    asr_provider: 'nway',
    asr_addr: '127.0.0.1:8089',
    tts_provider: 'nway',
    tts_addr: '127.0.0.1:8090',
    transfer_dest: '',
    barge_in: true,
    vad_threshold: 'default',
    record_dir: '',
    enabled: true,
  };
}

async function load() {
  const params = new URLSearchParams({ limit: '500', offset: '0' });
  if (keyword.value) params.set('keyword', keyword.value.trim());
  try {
    const r = await API.get(API_PATH + '?' + params.toString());
    items.value = r.items || [];
  } catch (e) {
    // 加载失败必须被吞掉：onMounted 里未 await 的 load() 抛出会变成 unhandledrejection
    items.value = [];
    ElMessage.error(t('Load failed: ') + (e.message || e));
  }
}

function openCreate() {
  form.value = defaultForm();
  activeTab.value = 'basic';
  editingId.value = null;
  syncTransferKind();
  showModal.value = true;
  fetchQueueOptions();
}

function openEdit(row) {
  // 后端 AiBackend bool 字段返回 i64 (0/1)，前端直接映射
  const f = { ...row };
  // Option 字段：null → ''（输入框友好）
  for (const k of ['description','nsb_web_token','llm_api_key','llm_endpoint','asr_addr','tts_addr','transfer_dest','record_dir']) {
    if (f[k] == null) f[k] = '';
  }
  editingId.value = row.id;
  form.value = f;
  activeTab.value = 'basic';
  syncTransferKind();
  showModal.value = true;
  fetchQueueOptions();
}

async function save() {
  saving.value = true;
  try {
    if (!form.value.name || !form.value.name.trim()) {
      ElMessage.error(t('AI Backend Name is required'));
      return;
    }
    const payload = { ...form.value };
    payload.name = payload.name.trim();

    // 队列模式下允许只输入队列名，保存时补 queue: 前缀（C 侧按前缀识别）
    if (transferKind.value === 'queue' && payload.transfer_dest &&
        !String(payload.transfer_dest).startsWith('queue:')) {
      payload.transfer_dest = 'queue:' + String(payload.transfer_dest).trim();
    }

    // 空字符串 → null（后端 Option<String>）
    for (const k of ['description','nsb_web_token','llm_api_key','llm_model','llm_endpoint','asr_addr','tts_addr','transfer_dest','vad_threshold','record_dir']) {
      if (payload[k] != null && payload[k] !== '' && payload[k].trim() !== '') {
        payload[k] = payload[k].trim();
      } else {
        payload[k] = null;
      }
    }

    if (editingId.value) {
      await API.put(API_PATH + '/' + editingId.value, payload);
    } else {
      await API.post(API_PATH, payload);
    }
    showModal.value = false;
    await load();
  } catch (e) {
    ElMessage.error(t('Save failed: ') + (e.message || e));
  } finally {
    saving.value = false;
  }
}
async function del(id) {
  try {
    await API.del(API_PATH + '/' + id);
    await load();
  } catch (e) { ElMessage.error(t('Delete failed: ') + (e.message || e)); }
}

onMounted(() => { load(); fetchQueueOptions(); });
</script>
