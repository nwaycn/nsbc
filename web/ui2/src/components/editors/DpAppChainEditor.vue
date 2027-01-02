<template>
  <div class="app-chain-editor">
    <div class="struct-header">
      <span class="font-semibold">{{ t('Dial Application Chain') }}</span>
      <span class="text-gray-400 text-[11px]">{{ t('Run in order: pre_answer → playback → sleep → answer …') }}</span>
    </div>
    <div class="px-3 py-3 bg-white space-y-2">
      <!-- 添加Action -->
      <div class="flex items-center gap-2">
        <el-select v-model="nextApp" :placeholder="t('Select app to add...')" style="flex:1" size="small" filterable>
          <el-option-group v-for="g in appGroups" :key="g.label" :label="g.label">
            <el-option v-for="a in g.apps" :key="a.name" :value="a.name" :label="a.name + ' — ' + a.desc">
              <div class="flex justify-between items-center w-full">
                <span class="font-mono text-xs">{{ a.name }}</span>
                <span class="text-gray-400 text-[11px]">{{ a.desc }}</span>
              </div>
            </el-option>
          </el-option-group>
        </el-select>
        <el-button size="small" type="primary" :disabled="!nextApp" @click="addApp">
          <el-icon><Plus /></el-icon>{{ t('Add') }}
        </el-button>
      </div>

      <!-- 空Status -->
      <div v-if="!chain.length" class="text-center py-4 text-gray-400 text-xs">
        {{ t('No dial actions yet. Pick an app above to add it; they run in order.') }}
      </div>

      <!-- 链列表 -->
      <div v-for="(item, idx) in chain" :key="idx"
           class="flex items-start gap-2 p-2 bg-slate-50 border border-slate-200 rounded">
        <span class="flex-none w-6 h-6 flex items-center justify-center bg-blue-500 text-white text-xs rounded-full font-mono mt-0.5">{{ idx + 1 }}</span>
        <div class="flex-1 min-w-0 space-y-1">
          <div class="flex items-center gap-2">
            <el-tag size="small" type="info" effect="plain" class="font-mono">{{ item.app }}</el-tag>
            <span class="text-[11px] text-slate-500">{{ appHint(item.app) }}</span>
          </div>
          <!-- record app: 结构化选择器（action + format 下拉） -->
          <div v-if="item.app === 'record'" class="flex items-center gap-2 flex-wrap">
            <el-select :model-value="recordField(item, 'action')"
                       @update:model-value="v => recordSet(item, 'action', v)"
                       size="small" style="width:130px">
              <el-option :label="t('● start — begin recording')" value="start" />
              <el-option :label="t('■ stop — stop recording')" value="stop" />
            </el-select>
            <el-select :model-value="recordField(item, 'format')"
                       @update:model-value="v => recordSet(item, 'format', v)"
                       size="small" style="width:150px" clearable :placeholder="t('Follow the global default')">
              <el-option :label="t('wav · native PCM, no dependencies')" value="wav" />
              <el-option :label="t('mp3 · universal 128kbps')" value="mp3" />
              <el-option :label="t('opus · smaller size, ~1/10')" value="opus" />
              <el-option :label="t('mp4 · audio and video, played straight in the browser')" value="mp4" />
            </el-select>
          </div>
          <!-- ★ 声音相关 app: data 输入框 + 已有文件下拉 + 上传按钮 -->
          <div v-else-if="isSoundApp(item.app)" class="flex items-center gap-2">
            <el-input v-model="item.data" size="small" style="flex:1"
                      :placeholder="dataPlaceholder(item.app)" clearable>
              <template #append>
                <el-select v-model="item.data" size="small" style="width:180px"
                  filterable clearable :placeholder="t('Choose an existing file')"
                  @change="v => onSoundPicked(item, v)">
                  <el-option :label="t('— the path is filled in automatically after upload —')" disabled value=""></el-option>
                  <el-option v-for="s in sounds" :key="s.name" :value="s.name">
                    <span>{{ s.name }}</span>
                    <span class="text-xs text-slate-400 ml-2">{{ fmtSize(s.size) }}</span>
                  </el-option>
                </el-select>
              </template>
            </el-input>
            <el-upload :show-file-list="false" :before-upload="f => onSoundUpload(f, item)"
              accept=".wav,.mp3,.opus,.gsm">
              <el-button size="small" type="primary" plain>
                <i class="fa-solid fa-upload mr-1"></i>{{ t('Upload') }}
              </el-button>
            </el-upload>
          </div>
          <!-- 其他 app: 通用 data 输入框 -->
          <el-input v-else-if="needsData(item.app)" v-model="item.data" size="small"
                    :placeholder="dataPlaceholder(item.app)" clearable></el-input>
        </div>
        <div class="flex-none flex flex-col gap-0.5">
          <el-button link size="small" :disabled="idx === 0" @click="moveUp(idx)">
            <el-icon><ArrowUp /></el-icon>
          </el-button>
          <el-button link size="small" :disabled="idx === chain.length - 1" @click="moveDown(idx)">
            <el-icon><ArrowDown /></el-icon>
          </el-button>
          <el-button link size="small" type="danger" @click="removeAt(idx)">
            <el-icon><Delete /></el-icon>
          </el-button>
        </div>
      </div>
    </div>
    <div class="struct-header border-t bg-white">
      <span class="font-mono text-[11px] text-gray-500 truncate">
        JSON: {{ chain.length ? preview : t('[] (empty chain, skipped by core)') }}
      </span>
    </div>
  </div>
</template>

<script setup>
// 旧版 AppChainEditor（web/static/js/app-core.js，标签名 dp-app-chain-editor）1:1 复刻
// app_chain 字段 —— C 侧 dp_json_parse_one 解析 top-level "app_chain":
//                   [{"app":"playback","data":"welcome.wav"}, ...]
import { ref, computed, watch, onMounted } from 'vue';
import { ElMessage } from 'element-plus';
import { Plus, ArrowUp, ArrowDown, Delete } from '@element-plus/icons-vue';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const props = defineProps({
  modelValue: { type: [String, Array, Object], default: '' },
});
const emit = defineEmits(['update:modelValue']);

/* C 侧 app_registry.c builtin_apps[] Register的 16 个内建 apps（必须对齐）
 * ★ bridge 已废弃（deprecated）：路由完全由 dialplan rule.target 字段决定，
 *   resolve_cb 里直接走 target → locate ext/trunk，bridge 在 app_chain 里是纯 no-op。
 *   APP_DESCS 里保留 bridge 条是为了兼容已存在的 Raw JSON 配置能正常显示描述，
 *   但 appGroups 不提供 bridge 作为选项，前端下拉里选不到。 */
/* 描述按当前语言求值：模块级常量会固化成初始语言，切语言后下拉描述不刷新。 */
function appDescMap() {
  return {
  answer:              'Answer inbound (send 200 OK)',
  pre_answer:          'Early media pre-answer (183, no 200 OK)',
  bridge:              '⚠️ DEPRECATED — routing handled by rule Target field (no-op)',
  ext_http:            'External policy: POST call context to URL, write decision vars back',
  playback:            'Play a single audio file (plays to completion)',
  ringback:            'Ringback tone: loops while routing, auto-stops when B-leg answers',
  post_playback:       'Play after answer (phase marker)',
  record:              t('Recording: choose start/stop + format from the dropdown (mp4 includes video muxing)'),
  transfer:            'Transfer current call (REFER or 302)',
  ivr:                 'Start IVR menu session (data = menu_name[:entry_node], ' + t('requires target=local:ivr') + ')',
  set:                 'Set channel variable var=value',
  conference:          'Join conference <room>@<profile>',
  play_and_get_digits: 'Play prompt and collect DTMF',
  sleep:               'Pause execution (ms)',
  park:                'Hold call for pickup (hold + MoH)',
  att_xfer:            'Attended/consultative transfer',
  gentones:            'Generate tone sequence',
  endless_playback:    'Endless loop playback (uuid_break to interrupt)',
  uuid_break:          'Interrupt playback/sleep',
  read:                'Collect DTMF digits',
  };
}
function appDesc(name) { return appDescMap()[name] || ''; }

/* 按执行阶段Group（引导用户构建合理顺序）
 * ★ 精简：bridge 已废弃，不在可选列表中。路由 = rule.target 字段。 */
const appGroups = computed(() => [
  { label: t('— Early Media / Answer Phase —'), apps: ['pre_answer', 'ringback', 'playback', 'post_playback', 'sleep', 'answer', 'endless_playback', 'read', 'play_and_get_digits'] },
  { label: t('— External Policy —'), apps: ['ext_http'] },
  { label: t('— Routing / Transfer Phase —'),   apps: ['ivr', 'transfer', 'att_xfer', 'conference', 'park'] },
  { label: t('— Variables / Control —'),        apps: ['set', 'uuid_break', 'gentones'] },
  { label: t('— Media / Recording —'),          apps: ['record'] },
].map(g => ({
  label: g.label,
  apps: g.apps.map(n => ({ name: n, desc: appDesc(n) })),
})));

const nextApp = ref('');
const chain = ref([]);

function appHint(name)  { return appDesc(name); }
function needsData(name){ return ['playback','ringback','post_playback','endless_playback','sleep','transfer','conference','set','gentones','play_and_get_digits','read','ivr','ext_http'].includes(name); }
function isSoundApp(name){ return ['playback','ringback','post_playback','endless_playback','play_and_get_digits'].includes(name); }
function dataPlaceholder(name) {
  const H = {
    playback:             'welcome.wav or /path/to/file.wav',
    ringback:             'ringback.wav (loops, auto-stops on answer)',
    post_playback:        'announce.wav',
    endless_playback:     'hold_music.wav',
    sleep:                '1500 (ms)',
    transfer:             'sip:support@other.com',
    conference:           'my_room@default',
    set:                  'var_name=value',
    gentones:             '1004,1500,800',
    record:               'start format=mp4 (or stop / start format=mp3|opus|wav)',
    play_and_get_digits:  'prompt.wav 3 5000',
    read:                 '5 10000',
    ivr:                  'main_menu ' + t('or main_menu:main (menu name:entry node)'),
    ext_http:             'http://10.0.0.9:8080/route  (empty = global dialplan.ext_http.url)',
  };
  return H[name] || '(no data)';
}

function addApp() {
  if (!nextApp.value) return;
  chain.value.push({ app: nextApp.value, data: '' });
  nextApp.value = '';
}
function removeAt(i)  { chain.value.splice(i, 1); }
function moveUp(i)   { if (i > 0) { const c = chain.value; [c[i-1], c[i]] = [c[i], c[i-1]]; } }
function moveDown(i) { const c = chain.value; if (i < c.length - 1) { [c[i+1], c[i]] = [c[i], c[i+1]]; } }

const preview = computed(() => JSON.stringify(chain.value));

let _s = false;
// 兼容：后端 json_text_as_value 可能把 app_chain 序列化成真正的 array
// 返回；v-model 传递时又是 JSON 字符串。统一成 array。
function asArr(v) {
  if (v == null || v === '') return [];
  if (Array.isArray(v)) return v;
  if (typeof v === 'string') {
    try { const x = JSON.parse(v); return Array.isArray(x) ? x : []; }
    catch { return []; }
  }
  return [];
}
function syncFrom() {
  _s = true;
  const v = asArr(props.modelValue);
  chain.value = v
    .filter(x => x && typeof x.app === 'string' && x.app.length > 0)
    .map(x => ({ app: x.app, data: x.data || '' }));
  _s = false;
}
function syncTo() {
  if (_s) return;
  const clean = chain.value
    .filter(x => x && x.app)
    .map(x => x.data ? { app: x.app, data: x.data } : { app: x.app });
  emit('update:modelValue', JSON.stringify(clean));
}

/* record app 的 data 字符串 ↔ 结构化字段互转
 *   data 格式: "start format=mp4" | "stop format=mp3" | "start" | ""
 *   兼容 C 端 app_record_exec 解析逻辑（recording.c L349-L362）*/
function recordField(item, key) {
  const s = (item.data || '').trim().toLowerCase();
  let action = 'start', fmt = '';
  if (s) {
    if (s.startsWith('stop'))  action = 'stop';
    else if (s.startsWith('start')) action = 'start';
    const fm = s.match(/format=(\S+)/);
    if (fm) fmt = fm[1];
  }
  return key === 'action' ? action : fmt;
}
function recordSet(item, key, val) {
  const a = (key === 'action' ? val : recordField(item, 'action')) || 'start';
  const f = (key === 'format' ? (val || '') : recordField(item, 'format')) || '';
  item.data = f ? a + ' format=' + f : a;
}

watch(() => props.modelValue, syncFrom);
watch(chain, syncTo, { deep: true });
syncFrom();

// ★ Sound files 相关（REQ-DP-UPLOAD）
const sounds = ref([]);
async function fetchSounds() {
  try {
    const r = await API.get('/sounds');
    sounds.value = r.files || [];
  } catch { sounds.value = []; }
}
function fmtSize(b) {
  if (b < 1024) return b + ' B';
  if (b < 1024*1024) return (b/1024).toFixed(1) + ' KB';
  return (b/1024/1024).toFixed(2) + ' MB';
}
function onSoundPicked(item, name) {
  if (name) item.data = name;
}
async function onSoundUpload(file, item) {
  const url = API.base + '/sounds/' + encodeURIComponent(file.name);
  const headers = { 'x-nsbc-api-version': '1' };
  const token = API.token();
  if (token) headers['Authorization'] = 'Bearer ' + token;
  try {
    console.log('[sounds] PUT', url, 'size=', file.size);
    const r = await fetch(url, { method: 'PUT', body: file, headers });
    console.log('[sounds] status:', r.status);
    const text = await r.text();
    console.log('[sounds] body:', text);
    if (!r.ok) {
      let msg = text;
      try { msg = JSON.parse(text).error?.message || JSON.parse(text).detail || text; } catch {}
      throw new Error(msg || r.statusText);
    }
    const res = JSON.parse(text);
    item.data = res.name;
    await fetchSounds();
    ElMessage({ message: `${t('Uploaded')} ${res.name}`, type: 'success', duration: 2000 });
  } catch (e) {
    ElMessage({ message: `${t('Upload failed: ')}${e.message}`, type: 'error', duration: 4000 });
  }
  return false;
}

onMounted(fetchSounds);
</script>
