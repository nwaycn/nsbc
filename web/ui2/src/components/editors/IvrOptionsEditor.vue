<template>
  <div class="struct-editor">
    <div class="struct-header">
      <span class="font-semibold">{{ t('IVR Menu Tree') }} ({{ nodes.length }} {{ t('nodes') }})</span>
      <span class="text-gray-400 text-[11px]">{{ t('entry node:') }} <b>{{ entryNode || 'main' }}</b>
        · {{ t('act:') }} submenu / transfer / play / hangup / vm / http
        · {{ t('choices key 0-9/*/#; act=submenu arg=other_node_name jumps to that node') }}
      </span>
    </div>
    <div v-if="!nodes.length" class="px-3 py-6 text-center text-gray-400 text-sm">{{ t('No nodes — add one to start') }}</div>

    <!-- 节点卡片列表 -->
    <div v-for="(node, ni) in nodes" :key="ni"
         class="border border-slate-200 rounded-lg mb-3 bg-white shadow-sm overflow-hidden">
      <!-- 节点头 -->
      <div class="px-3 py-2 bg-slate-50 flex items-center gap-2 border-b">
        <i class="fa-solid fa-branch text-blue-600"></i>
        <input v-model="node.name" class="w-32 text-sm font-mono" :placeholder="t('node_name')">
        <input v-model="node.prompt" class="flex-1 text-sm" :placeholder="t('prompt audio (e.g. welcome.wav)')">
        <i v-if="nodes.length > 1" class="fa-solid fa-trash text-red-500 cursor-pointer hover:text-red-700"
           @click="removeNode(ni)"></i>
      </div>

      <!-- 节点超时配置 -->
      <div class="px-3 py-2 bg-slate-50/50 flex flex-wrap gap-3 border-b text-sm">
        <label class="flex items-center gap-1 text-gray-600">
          {{ t('Initial timeout (s)') }}
          <input type="number" v-model.number="node.initial_timeout_s" min="1" max="120" class="w-14 text-center border rounded">
        </label>
        <label class="flex items-center gap-1 text-gray-600">
          {{ t('Interdigit (s)') }}
          <input type="number" v-model.number="node.interdigit_timeout_s" min="1" max="60" class="w-14 text-center border rounded">
        </label>
        <label class="flex items-center gap-1 text-gray-600">
          {{ t('Max retries') }}
          <input type="number" v-model.number="node.max_retries" min="1" max="10" class="w-14 text-center border rounded">
        </label>
      </div>

      <!-- 按键选项表 -->
      <div class="px-3 py-2 border-b">
        <div class="text-xs text-gray-500 mb-1">{{ t('Digit Choices') }} ({{ node.choices.length }})</div>
        <div v-if="!node.choices.length" class="text-gray-300 text-xs italic mb-2">{{ t('no choices yet') }}</div>
        <div v-for="(ch, ci) in node.choices" :key="ci" class="flex items-center gap-1 mb-1">
          <select v-model="ch.key" class="w-16 text-sm">
            <option v-for="k in DIGIT_KEYS" :key="k" :value="k">{{ k }}</option>
          </select>
          <select v-model="ch.act" class="w-24 text-sm">
            <option value="submenu">{{ t('submenu') }}</option>
            <option value="transfer">{{ t('transfer') }}</option>
            <option value="play">{{ t('play') }}</option>
            <option value="hangup">{{ t('hangup') }}</option>
            <option value="voicemail">{{ t('voicemail') }}</option>
            <option value="http_query">{{ t('http_query') }}</option>
          </select>
          <input v-model="ch.arg" class="flex-1 text-sm"
                 :placeholder="ch.act==='submenu' ? t('target node name (e.g. sales)') :
                              ch.act==='transfer' ? t('target ext/queue (e.g. 1000)') :
                              ch.act==='play' ? t('audio file path') :
                              ch.act==='http_query' ? 'URL' : ''">
          <i class="fa-solid fa-trash text-gray-300 hover:text-red-500 cursor-pointer text-xs ml-1"
             @click="node.choices.splice(ci,1)"></i>
        </div>
        <div class="text-blue-600 text-xs cursor-pointer hover:text-blue-800"
             @click="addChoice(node)">
          <i class="fa-solid fa-plus mr-1"></i>{{ t('Add choice') }}
        </div>
      </div>

      <!-- timeout_action / invalid_action -->
      <div class="px-3 py-2 flex gap-3 text-xs">
        <div class="flex-1 border-r pr-3">
          <div class="text-gray-500 mb-1">{{ t('Timeout Action (after retries exhausted)') }}</div>
          <div class="flex gap-1">
            <select v-model="node.timeout_action.act" class="w-24">
              <option value="hangup">{{ t('hangup') }}</option>
              <option value="transfer">{{ t('transfer') }}</option>
              <option value="play">{{ t('play') }}</option>
            </select>
            <input v-model="node.timeout_action.arg" class="flex-1" :placeholder="t('target or audio')">
          </div>
        </div>
        <div class="flex-1">
          <div class="text-gray-500 mb-1">{{ t('Invalid Action (unmatched digit)') }}</div>
          <div class="flex gap-1">
            <select v-model="node.invalid_action.act" class="w-24">
              <option value="hangup">{{ t('hangup') }}</option>
              <option value="transfer">{{ t('transfer') }}</option>
              <option value="play">{{ t('play') }}</option>
            </select>
            <input v-model="node.invalid_action.arg" class="flex-1" :placeholder="t('target or audio')">
          </div>
        </div>
      </div>
    </div>

    <!-- 底部：加节点 + 入口节点提示 -->
    <div class="flex items-center gap-2 mt-2">
      <div class="text-blue-600 text-xs cursor-pointer hover:text-blue-800 flex items-center gap-1"
           @click="addNode">
        <i class="fa-solid fa-plus"></i>{{ t('Add node') }}
      </div>
      <span class="text-gray-300">|</span>
      <span class="text-gray-500 text-xs">{{ t('Tip: set entry_node field (above) to match a node.name') }}</span>
    </div>
  </div>
</template>

<script setup>
// 旧版 IvrOptionsEditor（= 旧 IvrTreeEditor，web/static/js/app-core.js）1:1 复刻
// nodes_json 字段 —— IVR 菜单树 JSON 数组；兼容旧版扁平 options_json（单 main 节点）
import { ref, watch } from 'vue';
import { t } from '@/stores/i18n.js';

const props = defineProps({
  modelValue: { type: [String, Array, Object], default: '' },
});
const emit = defineEmits(['update:modelValue']);

const DIGIT_KEYS = ['0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '*', '#'];

const nodes = ref([]);
const entryNode = ref('main');
let _syncing = false;

function normalizeNode(n) {
  return {
    name: n.name || '',
    prompt: n.prompt || '',
    initial_timeout_s: n.initial_timeout_s || 5,
    interdigit_timeout_s: n.interdigit_timeout_s || 3,
    max_retries: n.max_retries || 3,
    choices: (n.choices || []).map(c => ({
      key: c.key || '1',
      act: c.act || c.action?.act || 'transfer',
      arg: c.arg || c.action?.arg || '',
    })),
    timeout_action: n.timeout_action || { act: 'hangup', arg: '' },
    invalid_action: n.invalid_action || { act: 'hangup', arg: '' },
  };
}

// 判断一个 JSON 数组是「节点树」还是旧版「扁平选项列表」。
// 节点条目必带 name/choices/prompt/timeout_action 之一；扁平条目只有 key/act/arg。
function isNodeTree(arr) {
  if (!arr.length) return true;
  const e = arr[0] || {};
  return 'name' in e || 'choices' in e || 'prompt' in e
    || 'timeout_action' in e || 'invalid_action' in e;
}

function syncFrom() {
  _syncing = true;
  try {
    const raw = props.modelValue || '';
    let parsed;
    if (typeof raw === 'string' && raw.trim().startsWith('[')) {
      parsed = JSON.parse(raw);
    } else if (Array.isArray(raw)) {
      parsed = raw;
    } else {
      parsed = raw ? JSON.parse(raw) : [];
    }
    const arr = Array.isArray(parsed) ? parsed : [];
    if (isNodeTree(arr)) {
      nodes.value = arr.map(normalizeNode);
    } else {
      // ★ 旧扁平 options_json：[{"key":"1","act":"transfer","arg":"1000"}]
      //   旧实现只按 '[' 开头判断，扁平数组也被节点数组分支接走、normalizeNode
      //   改写成一堆空名节点 ⇒ 打开再保存就丢掉全部选项（原扁平兼容分支是死代码）。
      //   现在按内容判定，扁平格式还原成单个 main 节点，选项原样带回。
      const choices = arr.map(o => ({
        key: o.key || '1',
        act: o.act || o.action?.act || 'transfer',
        arg: o.arg || o.target || '',
      }));
      nodes.value = [{
        name: 'main', prompt: '',
        initial_timeout_s: 5, interdigit_timeout_s: 3, max_retries: 3,
        choices, timeout_action: { act: 'hangup', arg: '' },
        invalid_action: { act: 'hangup', arg: '' },
      }];
      entryNode.value = 'main';
    }
    if (!nodes.value.length) nodes.value.push(normalizeNode({ name: 'main' }));
  } catch (e) {
    nodes.value = [normalizeNode({ name: 'main' })];
  }
  _syncing = false;
}

function syncTo() {
  if (_syncing) return;
  emit('update:modelValue', JSON.stringify(nodes.value));
}

function addNode() {
  nodes.value.push(normalizeNode({ name: 'node_' + (nodes.value.length + 1) }));
}

function removeNode(ni) {
  nodes.value.splice(ni, 1);
}

function addChoice(node) {
  node.choices.push({ key: '1', act: 'transfer', arg: '' });
}

watch(() => props.modelValue, syncFrom);
watch(nodes, syncTo, { deep: true });
syncFrom();
</script>
