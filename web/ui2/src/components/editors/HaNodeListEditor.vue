<template>
  <div class="struct-editor">
    <div class="struct-header">
      <span class="font-semibold">{{ t('Cluster Nodes') }} ({{ rows.length }})</span>
      <span class="text-gray-400 text-[11px]">node_id/host/port/role(master|slave|witness)</span>
    </div>
    <div v-if="!rows.length" class="px-3 py-6 text-center text-gray-400 text-sm">{{ t('No nodes') }}</div>
    <div v-for="(row, idx) in rows" :key="idx" class="struct-row">
      <input v-model="row.node_id" placeholder="node-1" class="w-28">
      <input v-model="row.host" placeholder="10.0.0.25" class="w-36">
      <input v-model.number="row.port" type="number" min="1" max="65535" placeholder="8080" class="w-20">
      <select v-model="row.role" class="w-24">
        <option value="master">master</option>
        <option value="slave">slave</option>
        <option value="witness">witness</option>
      </select>
      <i class="fa-solid fa-trash struct-del ml-auto" @click="removeAt(idx)"></i>
    </div>
    <div class="struct-add" @click="addRow">
      <i class="fa-solid fa-plus mr-1"></i>{{ t('Add node') }}
    </div>
  </div>
</template>

<script setup>
// 旧版 HaNodeListEditor（web/static/js/app-core.js）1:1 复刻
// node_list_json 字段 —— JSON 数组 [{node_id,host,port,role}, ...]
import { ref, watch } from 'vue';
import { t } from '@/stores/i18n.js';

const props = defineProps({
  modelValue: { type: [String, Array, Object], default: '' },
});
const emit = defineEmits(['update:modelValue']);

const rows = ref([]);
let _s = false;

function defaultRow() {
  return { node_id: '', host: '', port: 8080, role: 'slave' };
}

function syncFrom() {
  _s = true;
  let parsed = true;
  try {
    const v = JSON.parse(props.modelValue || '[]');
    rows.value = Array.isArray(v) ? v : [];
  } catch (e) {
    parsed = false;
  }
  if (parsed && !rows.value.length) rows.value.push(defaultRow());
  _s = false;
}

function syncTo() {
  if (_s) return;
  emit('update:modelValue', JSON.stringify(rows.value));
}

function addRow() {
  rows.value.push(defaultRow());
}

function removeAt(idx) {
  rows.value.splice(idx, 1);
}

watch(() => props.modelValue, syncFrom);
watch(rows, syncTo, { deep: true });
syncFrom();
</script>

<style scoped>
.struct-row input,
.struct-row select {
  flex: 1; padding: 4px 8px; border: 1px solid var(--border); border-left: none;
  border-radius: 0 6px 6px 0; font-size: 13px; background: var(--bg); color: var(--ink);
}
.struct-row input:focus,
.struct-row select:focus {
  outline: none; border-color: var(--el-color-primary);
  box-shadow: 0 0 0 2px color-mix(in srgb, var(--el-color-primary) 20%, transparent);
}
.struct-add {
  padding: 8px 12px; font-size: 12px; color: var(--el-color-primary); cursor: pointer;
  transition: background 0.15s;
}
.struct-add:hover { background: color-mix(in srgb, var(--el-color-primary) 8%, transparent); }
.struct-del { color: var(--el-color-danger); cursor: pointer; }
.struct-del:hover { color: #D13D42; }
[data-theme='dark'] .struct-row input,
[data-theme='dark'] .struct-row select { background: var(--bg); border-color: var(--border); color: var(--ink); }
</style>
