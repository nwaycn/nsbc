<template>
  <div class="ivr-designer">
    <div class="flex gap-3 items-stretch">
      <!-- ===== 左：节点列表（拖拽排序） ===== -->
      <div class="w-52 shrink-0">
        <div class="flex items-center justify-between mb-1">
          <span class="text-xs font-semibold text-slate-600">节点 {{ nodes.length }}</span>
          <el-button link type="primary" size="small" @click="addNode">+ 新增</el-button>
        </div>
        <draggable v-model="nodes" item-key="_id" handle=".drag-handle" :animation="150"
                   ghost-class="ivr-ghost" class="space-y-1 min-h-[48px]">
          <template #item="{ element: n }">
            <div class="ivr-node-card" :class="{ 'is-active': n._id === selectedId }" @click="selectedId = n._id">
              <i class="fa-solid fa-grip-vertical drag-handle text-slate-300" title="拖拽调整顺序"></i>
              <div class="min-w-0 flex-1">
                <div class="text-xs font-mono truncate" :class="n.name ? 'text-slate-700' : 'text-slate-300'">
                  {{ n.name || '(未命名)' }}
                </div>
                <div class="text-[11px] text-slate-400 truncate">
                  {{ shortClip(n.prompt) || '无提示音' }} · {{ n.choices.length }} 键
                </div>
              </div>
              <i class="fa-solid fa-star text-[11px]"
                 :class="entryNode === n.name ? 'text-amber-400' : 'text-slate-200 hover:text-amber-300'"
                 :title="entryNode === n.name ? '入口节点' : '设为入口节点'"
                 @click.stop="makeEntry(n)"></i>
            </div>
          </template>
        </draggable>
        <div v-if="!nodes.length" class="text-[11px] text-slate-400 border border-dashed rounded p-2 text-center">
          暂无节点，点“+ 新增”
        </div>
        <div class="text-[11px] text-slate-400 mt-2 leading-4">
          <i class="fa-solid fa-star text-amber-400 mr-1"></i>点击星标把节点设为<b>入口节点</b>（当前：<b>{{ entryNode || 'main' }}</b>）
        </div>
      </div>

      <!-- ===== 右：选中节点详情 ===== -->
      <div class="flex-1 min-w-0">
        <div v-if="!cur" class="text-sm text-slate-400 border border-dashed rounded p-6 text-center">
          选择左侧节点开始配置
        </div>
        <div v-else class="space-y-2">
          <!-- 基本信息 -->
          <div class="border border-slate-200 rounded-lg bg-white">
            <div class="px-3 py-2 bg-slate-50 border-b flex items-center gap-2 rounded-t-lg">
              <i class="fa-solid fa-branch text-blue-600"></i>
              <span class="text-xs font-semibold text-slate-600">节点设置</span>
              <span v-if="entryNode === cur.name" class="text-[11px] bg-amber-100 text-amber-700 px-1.5 rounded">入口</span>
              <div class="flex-1"></div>
              <el-button link size="small" @click="duplicateNode">复制</el-button>
              <el-button link type="danger" size="small" :disabled="nodes.length <= 1" @click="removeNode">删除</el-button>
            </div>
            <div class="p-3 grid grid-cols-2 gap-3">
              <label class="block">
                <span class="text-xs text-slate-500">节点名（子菜单跳转以此为准）</span>
                <el-input v-model="cur.name" size="small" placeholder="main / sales / support" class="font-mono"></el-input>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">提示音</span>
                <el-select v-model="cur.prompt" size="small" filterable allow-create default-first-option
                           placeholder="选择或输入 prompts/ivr/ 下的文件名" style="width:100%">
                  <el-option value="" label="（无提示音）"></el-option>
                  <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                </el-select>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">首次等待（秒）</span>
                <el-input-number v-model="cur.initial_timeout_s" :min="1" :max="120" :controls="false" size="small" style="width:100%"></el-input-number>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">按键间隔（秒）</span>
                <el-input-number v-model="cur.interdigit_timeout_s" :min="1" :max="60" :controls="false" size="small" style="width:100%"></el-input-number>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">最大重试次数</span>
                <el-input-number v-model="cur.max_retries" :min="1" :max="10" :controls="false" size="small" style="width:100%"></el-input-number>
              </label>
              <div class="text-[11px] text-slate-400 self-end leading-4">
                提示音相对路径按 <code class="bg-slate-100 px-1 rounded">prompts/</code> 解析：<code class="bg-slate-100 px-1 rounded">ivr/welcome.wav</code> → <code class="bg-slate-100 px-1 rounded">prompts/ivr/welcome.wav</code>
              </div>
            </div>
          </div>

          <!-- 按键应答 -->
          <div class="border border-slate-200 rounded-lg bg-white">
            <div class="px-3 py-2 bg-slate-50 border-b flex items-center gap-2 rounded-t-lg">
              <i class="fa-solid fa-keyboard text-emerald-600"></i>
              <span class="text-xs font-semibold text-slate-600">按键应答（拖拽排序）</span>
              <div class="flex-1"></div>
              <el-button link type="primary" size="small" @click="addChoice(cur)">+ 按键</el-button>
            </div>
            <div class="p-3">
              <div v-if="!cur.choices.length" class="text-[11px] text-slate-400 italic mb-2">
                还没有按键。未匹配任何按键时走下方的“无效输入”处理。
              </div>
              <draggable v-model="cur.choices" item-key="_cid" handle=".choice-handle" :animation="150"
                         ghost-class="ivr-ghost" class="space-y-1">
                <template #item="{ element: ch, index: ci }">
                  <div class="flex items-center gap-1">
                    <i class="fa-solid fa-grip-vertical choice-handle text-slate-300 text-xs cursor-move"></i>
                    <el-select v-model="ch.key" size="small" style="width:64px">
                      <el-option v-for="k in DIGITS" :key="k" :value="k" :label="k"></el-option>
                    </el-select>
                    <el-select v-model="ch.act" size="small" style="width:112px" @change="onActChange(ch)">
                      <el-option v-for="a in ACTS" :key="a.value" :value="a.value" :label="a.label"></el-option>
                    </el-select>
                    <el-select v-if="ch.act === 'submenu'" v-model="ch.arg" size="small" filterable allow-create
                               default-first-option placeholder="目标节点" class="flex-1 min-w-0">
                      <el-option v-for="n in nodes" :key="n._id" :value="n.name" :label="n.name || '(未命名)'"></el-option>
                    </el-select>
                    <el-select v-else-if="ch.act === 'play'" v-model="ch.arg" size="small" filterable allow-create
                               default-first-option placeholder="音频文件" class="flex-1 min-w-0">
                      <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                    </el-select>
                    <el-input v-else-if="ch.act === 'hangup'" size="small" disabled placeholder="挂断，无需参数" class="flex-1 min-w-0"></el-input>
                    <el-input v-else v-model="ch.arg" size="small" class="flex-1 min-w-0"
                              :placeholder="argHint(ch.act)"></el-input>
                    <i class="fa-solid fa-trash text-gray-300 hover:text-red-500 cursor-pointer text-xs ml-1"
                       @click="cur.choices.splice(ci, 1)"></i>
                  </div>
                </template>
              </draggable>
            </div>
          </div>

          <!-- 超时 / 无效输入 -->
          <div class="border border-slate-200 rounded-lg bg-white">
            <div class="px-3 py-2 bg-slate-50 border-b rounded-t-lg flex items-center gap-2">
              <i class="fa-solid fa-triangle-exclamation text-amber-500"></i>
              <span class="text-xs font-semibold text-slate-600">兜底处理</span>
              <span class="text-[11px] text-slate-400">重试次数用尽后执行</span>
            </div>
            <div class="p-3 grid grid-cols-2 gap-3">
              <div>
                <div class="text-xs text-slate-500 mb-1">无输入超时</div>
                <div class="flex gap-1">
                  <el-select v-model="cur.timeout_action.act" size="small" style="width:112px" @change="onActChange(cur.timeout_action)">
                    <el-option v-for="a in FALLBACK_ACTS" :key="a.value" :value="a.value" :label="a.label"></el-option>
                  </el-select>
                  <el-select v-if="cur.timeout_action.act === 'play'" v-model="cur.timeout_action.arg" size="small"
                             filterable allow-create default-first-option class="flex-1 min-w-0">
                    <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                  </el-select>
                  <el-input v-else v-model="cur.timeout_action.arg" size="small" class="flex-1 min-w-0"
                            :disabled="cur.timeout_action.act === 'hangup'"
                            :placeholder="argHint(cur.timeout_action.act)"></el-input>
                </div>
              </div>
              <div>
                <div class="text-xs text-slate-500 mb-1">无效按键</div>
                <div class="flex gap-1">
                  <el-select v-model="cur.invalid_action.act" size="small" style="width:112px" @change="onActChange(cur.invalid_action)">
                    <el-option v-for="a in FALLBACK_ACTS" :key="a.value" :value="a.value" :label="a.label"></el-option>
                  </el-select>
                  <el-select v-if="cur.invalid_action.act === 'play'" v-model="cur.invalid_action.arg" size="small"
                             filterable allow-create default-first-option class="flex-1 min-w-0">
                    <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                  </el-select>
                  <el-input v-else v-model="cur.invalid_action.arg" size="small" class="flex-1 min-w-0"
                            :disabled="cur.invalid_action.act === 'hangup'"
                            :placeholder="argHint(cur.invalid_action.act)"></el-input>
                </div>
              </div>
            </div>
          </div>
        </div>
      </div>
    </div>

    <!-- 校验提示 -->
    <div v-if="warnings.length" class="mt-2 text-[11px] text-amber-600 leading-4">
      <div v-for="(w, i) in warnings" :key="i"><i class="fa-solid fa-circle-exclamation mr-1"></i>{{ w }}</div>
    </div>
  </div>
</template>

<script setup>
// IVR 节点设计器：vuedraggable 拖拽排序「节点」与「按键」。
// 只吐出 nodes_json（数组字符串），节点内部的 _id/_cid 仅用于拖拽，序列化时剔除。
import { computed, ref, watch } from 'vue';
import draggable from 'vuedraggable';

const props = defineProps({
  modelValue: { type: [String, Array, Object], default: '' },
  entryNode:  { type: String, default: 'main' },
  /** 语音库（父组件从 /ivr-prompts 拉取）：[{ value:'ivr/x.wav', label:'...' }] */
  prompts:    { type: Array, default: () => [] },
});
const emit = defineEmits(['update:modelValue', 'update:entryNode']);

const DIGITS = ['0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '*', '#'];
const ACTS = [
  { value: 'submenu',    label: '子菜单' },
  { value: 'transfer',   label: '转分机' },
  { value: 'play',       label: '放音' },
  { value: 'hangup',     label: '挂断' },
  { value: 'voicemail',  label: '语音信箱' },
  { value: 'http_query', label: 'HTTP 查询' },
];
const FALLBACK_ACTS = [
  { value: 'play',     label: '放音' },
  { value: 'transfer', label: '转分机' },
  { value: 'hangup',   label: '挂断' },
];
// 仓库自带 prompts/ivr/ 下的语音（scripts/gen_ivr_prompts.ps1 生成）。
// 父组件传入语音库时以语音库为准，这里只作兜底/说明用。
const DEFAULT_PROMPTS = [
  { value: 'ivr/welcome.wav',        label: 'ivr/welcome.wav — 主菜单欢迎语' },
  { value: 'ivr/menu_sales.wav',     label: 'ivr/menu_sales.wav — 销售子菜单' },
  { value: 'ivr/menu_support.wav',   label: 'ivr/menu_support.wav — 技术支持子菜单' },
  { value: 'ivr/menu_operator.wav',  label: 'ivr/menu_operator.wav — 总机子菜单' },
  { value: 'ivr/invalid.wav',        label: 'ivr/invalid.wav — 输入有误' },
  { value: 'ivr/timeout.wav',        label: 'ivr/timeout.wav — 超时' },
  { value: 'ivr/transferring.wav',   label: 'ivr/transferring.wav — 正在转接' },
  { value: 'ivr/goodbye.wav',        label: 'ivr/goodbye.wav — 结束语' },
];

const promptOptions = computed(() => (props.prompts && props.prompts.length ? props.prompts : DEFAULT_PROMPTS));

let _uid = 0;
const nid = (p) => p + (++_uid);
const nodes = ref([]);
const selectedId = ref('');
let _syncing = false;

const cur = computed(() => nodes.value.find(n => n._id === selectedId.value) || null);

function normalizeNode(n) {
  return {
    _id: nid('n'),
    name: n.name || '',
    prompt: n.prompt || '',
    initial_timeout_s: Number(n.initial_timeout_s) || 5,
    interdigit_timeout_s: Number(n.interdigit_timeout_s) || 3,
    max_retries: Number(n.max_retries) || 3,
    choices: (n.choices || []).map(c => ({
      _cid: nid('c'),
      key: c.key || '1',
      act: c.act || c.action?.act || 'transfer',
      arg: c.arg || c.action?.arg || '',
    })),
    timeout_action: { act: n.timeout_action?.act || 'hangup', arg: n.timeout_action?.arg || '' },
    invalid_action: { act: n.invalid_action?.act || 'hangup', arg: n.invalid_action?.arg || '' },
  };
}

// 拖拽用的 _id/_cid 不能写进 JSON（C 侧解析不认，且会撑大配置）
function cleanNode(n) {
  return {
    name: n.name,
    prompt: n.prompt,
    initial_timeout_s: Number(n.initial_timeout_s) || 5,
    interdigit_timeout_s: Number(n.interdigit_timeout_s) || 3,
    max_retries: Number(n.max_retries) || 3,
    choices: n.choices.map(c => ({ key: c.key, act: c.act, arg: c.arg })),
    timeout_action: { act: n.timeout_action.act, arg: n.timeout_action.arg },
    invalid_action: { act: n.invalid_action.act, arg: n.invalid_action.arg },
  };
}

function parseIn() {
  const raw = props.modelValue;
  let arr = [];
  try {
    if (Array.isArray(raw)) arr = raw;
    else if (raw && typeof raw === 'object') arr = Array.isArray(raw.nodes) ? raw.nodes : [];
    else if (typeof raw === 'string' && raw.trim().startsWith('[')) arr = JSON.parse(raw);
  } catch (e) { arr = []; }
  if (!Array.isArray(arr)) return [];
  // 兼容旧扁平格式（只有 key/act/arg 的选项列表）→ 还原成单个 main 节点
  if (arr.length && !('name' in arr[0] || 'choices' in arr[0] || 'prompt' in arr[0])) {
    return [{
      name: 'main', prompt: '',
      choices: arr.map(o => ({ key: o.key || '1', act: o.act || o.action?.act || 'transfer', arg: o.arg || o.target || '' })),
      timeout_action: { act: 'hangup', arg: '' },
      invalid_action: { act: 'hangup', arg: '' },
    }];
  }
  return arr;
}

function normJson(arr) {
  return JSON.stringify((Array.isArray(arr) ? arr : []).map(cleanNode));
}

function syncFrom() {
  // 回环保护：父组件把刚 emit 出去的 JSON 原样传回来时，不要重建节点数组，
  // 否则每次输入都会重新生成 _id → 选中节点跳回第一个、拖拽也会被打断。
  const incoming = parseIn();
  if (nodes.value.length && normJson(incoming) === normJson(nodes.value)) return;
  _syncing = true;
  nodes.value = incoming.map(normalizeNode);
  if (!nodes.value.length) nodes.value = [normalizeNode({ name: 'main' })];
  if (!nodes.value.some(n => n._id === selectedId.value)) selectedId.value = nodes.value[0]._id;
  _syncing = false;
}

function syncTo() {
  if (_syncing) return;
  const json = normJson(nodes.value);
  if (json !== normJson(parseIn())) emit('update:modelValue', json);
}

function shortClip(p) {
  if (!p) return '';
  const s = String(p);
  return s.split('/').pop();
}

function makeEntry(n) {
  if (!n.name) return;
  emit('update:entryNode', n.name);
}

function addNode() {
  let i = nodes.value.length + 1;
  const taken = new Set(nodes.value.map(n => n.name));
  let name = 'node_' + i;
  while (taken.has(name)) name = 'node_' + (++i);
  const n = normalizeNode({ name, prompt: 'ivr/welcome.wav' });
  nodes.value.push(n);
  selectedId.value = n._id;
}

function duplicateNode() {
  if (!cur.value) return;
  const n = normalizeNode(cleanNode(cur.value));
  n.name = (cur.value.name || 'node') + '_copy';
  nodes.value.push(n);
  selectedId.value = n._id;
}

function removeNode() {
  if (!cur.value || nodes.value.length <= 1) return;
  const idx = nodes.value.findIndex(n => n._id === cur.value._id);
  const removed = nodes.value.splice(idx, 1)[0];
  if (props.entryNode === removed.name && nodes.value[0]) emit('update:entryNode', nodes.value[0].name);
  selectedId.value = nodes.value[Math.max(0, idx - 1)]._id;
}

function addChoice(node) {
  if (!node) return;
  const used = new Set(node.choices.map(c => c.key));
  const key = DIGITS.find(k => !used.has(k)) || '1';
  node.choices.push({ _cid: nid('c'), key, act: 'transfer', arg: '' });
}

// 切换动作类型时清掉不适用的旧参数，避免 submenu 里残留分机号
function onActChange(o) {
  if (o.act === 'hangup') o.arg = '';
  else if ((o.act === 'play') && o.arg && !o.arg.includes('.wav')) o.arg = '';
  else if (o.act === 'submenu' && o.arg && !nodes.value.some(n => n.name === o.arg)) o.arg = '';
}

function argHint(act) {
  if (act === 'transfer') return '分机/队列，如 1000';
  if (act === 'submenu') return '目标节点名';
  if (act === 'play') return '音频文件，如 ivr/invalid.wav';
  if (act === 'http_query') return 'URL';
  if (act === 'voicemail') return '信箱号';
  return '';
}

const warnings = computed(() => {
  const out = [];
  const names = nodes.value.map(n => n.name).filter(Boolean);
  const dupNames = names.filter((n, i) => names.indexOf(n) !== i);
  if (dupNames.length) out.push('节点名重复：' + [...new Set(dupNames)].join(', '));
  if (!names.includes(props.entryNode)) out.push(`入口节点 "${props.entryNode || 'main'}" 不存在，请点节点星标重设`);
  nodes.value.forEach(n => {
    const keys = n.choices.map(c => c.key);
    const dup = keys.filter((k, i) => keys.indexOf(k) !== i);
    if (dup.length) out.push(`节点 ${n.name || '(未命名)'} 按键 ${[...new Set(dup)].join('/')} 重复`);
    n.choices.forEach(c => {
      if (c.act === 'submenu' && c.arg && !names.includes(c.arg))
        out.push(`节点 ${n.name || '(未命名)'} 按键 ${c.key} 指向不存在的子菜单 "${c.arg}"`);
      if (c.act === 'transfer' && !c.arg)
        out.push(`节点 ${n.name || '(未命名)'} 按键 ${c.key} 未填转接目标`);
    });
  });
  return out;
});

watch(() => props.modelValue, syncFrom);
watch(() => props.entryNode, (v) => { if (v && cur.value && v === cur.value.name) selectedId.value = cur.value._id; });
watch(nodes, syncTo, { deep: true });
syncFrom();
</script>

<style scoped>
.ivr-node-card {
  display: flex; align-items: center; gap: 6px;
  padding: 5px 8px; border: 1px solid #e2e8f0; border-radius: 6px;
  background: #fff; cursor: pointer; transition: all .15s;
}
.ivr-node-card:hover { border-color: #93c5fd; }
.ivr-node-card.is-active { border-color: #3b82f6; background: #eff6ff; box-shadow: 0 0 0 1px #bfdbfe inset; }
.drag-handle, .choice-handle { cursor: grab; }
.drag-handle:active, .choice-handle:active { cursor: grabbing; }
.ivr-ghost { opacity: .45; background: #dbeafe !important; }
</style>
