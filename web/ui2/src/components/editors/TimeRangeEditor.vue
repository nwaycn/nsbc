<template>
  <div class="struct-editor">
    <div class="struct-header">
      <span class="font-semibold">{{ t('Time Rules') }} ({{ rows.length }})</span>
      <span class="text-gray-400 text-[11px]">{{ t('days: 1-5 / 1,3,5 / 0-6') }}</span>
    </div>
    <div v-if="!rows.length" class="px-3 py-6 text-center text-gray-400 text-sm">{{ t('No time rules') }}</div>
    <div v-for="(row, idx) in rows" :key="idx" class="struct-row">
      <input v-model="row.days" placeholder="1-5" class="w-28">
      <span class="text-gray-400 text-xs">{{ t('From') }}</span>
      <input v-model="row.from" placeholder="09:00" class="w-24">
      <span class="text-gray-400 text-xs">{{ t('To') }}</span>
      <input v-model="row.to" placeholder="18:00" class="w-24">
      <i class="fa-solid fa-trash struct-del ml-auto" @click="removeAt(idx)"></i>
    </div>
    <div class="struct-add" @click="addRow">
      <i class="fa-solid fa-plus mr-1"></i>{{ t('Add time rule') }}
    </div>
  </div>
</template>

<script setup>
// 旧版 TimeRangeEditor（web/static/js/app-core.js）1:1 复刻
// time_ranges 字段 —— JSON 数组 [{days,from,to}, ...]
import { ref, watch } from 'vue';
import { t } from '@/stores/i18n.js';

const props = defineProps({
  modelValue: { type: [String, Array, Object], default: '' },
});
const emit = defineEmits(['update:modelValue']);

const rows = ref([]);
let _s = false;

function defaultRow() {
  return { days: '1-5', from: '09:00', to: '18:00' };
}

function syncFrom() {
  _s = true;
  let parsed = true;
  try {
    const v = JSON.parse(props.modelValue || '[]');
    rows.value = Array.isArray(v) ? v : [];
  } catch (e) {
    // 非法 JSON：保留旧值，不崩、不覆盖用户原始内容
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
