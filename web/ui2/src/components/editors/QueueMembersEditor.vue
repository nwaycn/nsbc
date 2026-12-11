<template>
  <div class="struct-editor">
    <div class="struct-header">
      <span class="font-semibold">{{ t('Queue Members') }} ({{ rows.length }})</span>
      <span class="text-gray-400 text-[11px]">{{ t('extension / weight(1-100) / enabled') }}</span>
    </div>
    <div v-if="!rows.length" class="px-3 py-6 text-center text-gray-400 text-sm">{{ t('No members') }}</div>
    <div v-for="(row, idx) in rows" :key="idx" class="struct-row">
      <input v-model="row.extension" :placeholder="t('Extension')" class="w-32">
      <input v-model.number="row.weight" type="number" min="1" max="100" :placeholder="t('Weight')" class="w-20">
      <label class="flex items-center gap-1 text-xs">
        <input type="checkbox" v-model="row.enabled"> {{ t('Enable') }}
      </label>
      <i class="fa-solid fa-trash struct-del ml-auto" @click="removeAt(idx)"></i>
    </div>
    <div class="struct-add" @click="addRow">
      <i class="fa-solid fa-plus mr-1"></i>{{ t('Add member') }}
    </div>
  </div>
</template>

<script setup>
// 旧版 QueueMembersEditor（web/static/js/app-core.js）1:1 复刻
// members_json 字段 —— JSON 数组 [{extension,weight,enabled}, ...]
import { ref, watch } from 'vue';
import { t } from '@/stores/i18n.js';

const props = defineProps({
  modelValue: { type: [String, Array, Object], default: '' },
});
const emit = defineEmits(['update:modelValue']);

const rows = ref([]);
let _s = false;

function defaultRow() {
  return { extension: '', weight: 10, enabled: true };
}

function syncFrom() {
  _s = true;
  let parsed = true;
  try {
    const v = JSON.parse(props.modelValue || '[]');
    // ★ enabled 归一成真布尔。
    //   DB 里的 members_json 可能把 enabled 存成数字 0/1（历史数据 / 手写 SQL），
    //   而 v-model 绑 checkbox 时 Vue 用 looseEqual(value, true) 判定勾选状态
    //   ⇒ 数字 1 和数字 0 都显示成「未勾选」，界面与真实状态相反。
    //   缺失时按启用处理（与后端 normalize_queue_members 的 unwrap_or(true) 一致）。
    rows.value = (Array.isArray(v) ? v : []).map((r) => {
      const e = r && r.enabled;
      return {
        ...r,
        enabled: e === undefined || e === null ? true
          : (typeof e === 'number' ? e !== 0 : !!e),
      };
    });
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
.struct-row input[type='checkbox'] { flex: none; width: auto; }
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
