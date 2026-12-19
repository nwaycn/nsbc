<template>
  <!-- 提示音字段：选择/试听/清空/上传 一行完成，语音库信息与缺失告警就地反馈 -->
  <div class="min-w-0">
    <div class="flex items-center gap-1 min-w-0">
      <el-select :model-value="modelValue || ''" size="small" filterable allow-create clearable
                 default-first-option class="flex-1 min-w-0"
                 :placeholder="placeholder || '选择或输入 prompts/ 下的路径'"
                 @update:model-value="onPick" @clear="onPick('')">
        <el-option-group v-if="recentOptions.length" label="最近使用">
          <el-option v-for="p in recentOptions" :key="'r-' + p.value" :value="p.value" :label="p.label"></el-option>
        </el-option-group>
        <el-option-group :label="hasLibrary ? '语音库' : '内置提示音'">
          <el-option value="" label="（无提示音）"></el-option>
          <el-option v-for="p in restOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
        </el-option-group>
      </el-select>
      <el-button link size="small" :disabled="!modelValue" :loading="playing"
                 :title="modelValue ? '试听' : '未选择提示音'" @click="play">
        <i v-if="!playing" class="fa-solid fa-play"></i>
      </el-button>
      <el-button link size="small" :disabled="!modelValue" title="清空" @click="onPick('')">
        <i class="fa-solid fa-xmark"></i>
      </el-button>
      <el-button v-if="upload" link size="small" title="上传 / 管理语音库" @click="$emit('upload')">
        <i class="fa-solid fa-upload"></i>
      </el-button>
    </div>
    <div v-if="missing" class="text-[10px] text-amber-600 mt-0.5 leading-3">
      <i class="fa-solid fa-triangle-exclamation mr-1"></i>语音库里没有此文件（未上传或路径写错，呼入会放音失败直接挂机）
    </div>
    <div v-else-if="info" class="text-[10px] text-slate-400 mt-0.5 leading-3 truncate">{{ info }}</div>
  </div>
</template>

<script setup>
// 提示音选择器：把“选择 + 试听 + 清空 + 上传 + 质量信息 + 缺失告警”收到一个控件里。
// 参数路由（props/prompts）由父组件提供，组件本身不关心存储与鉴权。
import { computed, ref } from 'vue';
import { useStorage } from '@vueuse/core';
import { ElMessage } from 'element-plus';

const props = defineProps({
  modelValue: { type: String, default: '' },
  /** [{ value:'ivr/x.wav', label:'...', info:'8kHz · mono · 16bit' }] */
  prompts: { type: Array, default: () => [] },
  placeholder: { type: String, default: '' },
  /** 显示“上传/语音库”按钮 */
  upload: { type: Boolean, default: false },
  /** 语音库是否已实际加载（未加载时不报“文件不存在”，避免误报） */
  libraryLoaded: { type: Boolean, default: true },
  /** 父组件提供的试听函数，返回 Promise（播放结束/失败后 resolve） */
  preview: { type: Function, default: null },
});
const emit = defineEmits(['update:modelValue', 'upload']);

/* 最近使用：同一浏览器内跨节点、跨菜单复用，避免每次翻长下拉 */
const recent = useStorage('nsbc.ivr.recentPrompts', []);

const hasLibrary = computed(() => props.libraryLoaded);

const selected = computed(() => (props.prompts || []).find(p => p.value === props.modelValue) || null);
const missing = computed(() => !!props.modelValue && hasLibrary.value && !selected.value);
const info = computed(() => {
  const p = selected.value;
  if (!p) return '';
  return [p.info, p.value !== p.label ? p.value : ''].filter(Boolean).join(' · ');
});

const recentOptions = computed(() => {
  const byValue = new Map((props.prompts || []).map(p => [p.value, p]));
  return (recent.value || [])
    .filter(v => v && byValue.has(v))
    .map(v => byValue.get(v));
});
const restOptions = computed(() => {
  const used = new Set(recentOptions.value.map(p => p.value));
  return (props.prompts || []).filter(p => !used.has(p.value));
});

const playing = ref(false);

function onPick(v) {
  const val = v || '';
  emit('update:modelValue', val);
  if (!val) return;
  const arr = (recent.value || []).filter(x => x !== val);
  arr.unshift(val);
  recent.value = arr.slice(0, 8);
}

async function play() {
  if (!props.modelValue) return;
  if (typeof props.preview !== 'function') { ElMessage.warning('未提供试听通道'); return; }
  if (playing.value) return;
  playing.value = true;
  try {
    await props.preview(props.modelValue);
  } catch (e) {
    ElMessage.error('试听失败：' + (e.message || e));
  } finally {
    playing.value = false;
  }
}
</script>
