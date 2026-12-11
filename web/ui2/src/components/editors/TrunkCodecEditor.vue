<template>
  <div class="struct-editor">
    <div class="struct-header">
      <span class="font-semibold">{{ t('Available Codecs') }} ({{ selected.length }})</span>
      <span class="text-gray-400 text-[11px]">{{ t('check to build comma list') }}</span>
    </div>
    <div class="codec-grid">
      <label v-for="c in TRUNK_CODECS" :key="c">
        <input type="checkbox" :value="c" v-model="selected"> {{ c }}
      </label>
    </div>
    <div class="struct-header border-t bg-white">
      <span class="font-mono text-xs text-gray-600 truncate">{{ modelValue || t('not selected') }}</span>
      <button class="text-xs text-blue-600 hover:text-blue-800" @click="selectAll(true)">{{ t('All') }}</button>
    </div>
  </div>
</template>

<script setup>
// 旧版 TrunkCodecEditor（web/static/js/app-core.js）1:1 复刻
// codec_set 字段 —— 逗号分隔字符串 "PCMA,PCMU,G729"（旧版即为此形态，非 JSON）
import { ref, watch } from 'vue';
import { t } from '@/stores/i18n.js';

const props = defineProps({
  modelValue: { type: [String, Array], default: '' },
});
const emit = defineEmits(['update:modelValue']);

const TRUNK_CODECS = ['PCMA', 'PCMU', 'G711U', 'G711A', 'G729', 'G722', 'G722.2', 'ILBC', 'OPUS', 'SPEEX', 'GSM', 'AMR', 'AMR-WB'];

const selected = ref([]);
let _s = false;

function syncFrom() {
  _s = true;
  const raw = Array.isArray(props.modelValue) ? props.modelValue.join(',') : (props.modelValue || '');
  selected.value = raw.split(',').map(s => s.trim()).filter(Boolean);
  _s = false;
}

function syncTo() {
  if (_s) return;
  emit('update:modelValue', selected.value.join(','));
}

function selectAll(v) {
  selected.value = v ? [...TRUNK_CODECS] : [];
}

watch(() => props.modelValue, syncFrom);
watch(selected, syncTo, { deep: true });
syncFrom();
</script>

<style scoped>
.codec-grid { display: grid; grid-template-columns: repeat(5, 1fr); gap: 8px; padding: 8px 12px; }
.codec-grid label {
  display: inline-flex; align-items: center; gap: 6px; font-size: 13px; cursor: pointer;
  background: var(--bg); border: 1px solid var(--border); border-radius: 8px; padding: 4px 8px;
  transition: border-color 0.15s;
}
.codec-grid label:hover { border-color: var(--el-color-primary); }
[data-theme='dark'] .codec-grid label { background: var(--bg-soft); border-color: var(--border); }
</style>
