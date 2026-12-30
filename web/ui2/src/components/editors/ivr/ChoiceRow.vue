<template>
  <!-- 单条按键：动作类型决定参数控件；错误/警告就地显示，不再只堆在页面底部 -->
  <div class="rounded-md transition-colors"
       :class="[highlight ? 'bg-blue-50 ring-1 ring-blue-400' : (errMsg ? 'bg-red-50/70' : 'hover:bg-slate-50')]">
    <div class="flex items-center gap-1 px-1 py-0.5">
      <i class="fa-solid fa-grip-vertical choice-handle text-slate-300 text-xs cursor-move"></i>
      <el-select v-model="choice.key" size="small" style="width:62px" :title="t('Key')">
        <el-option v-for="k in DIGITS" :key="k" :value="k" :label="k"></el-option>
      </el-select>
      <span class="w-1.5 h-1.5 rounded-full shrink-0" :class="ACT_DOT[choice.act] || 'bg-slate-300'"
            :title="actLabel(choice.act) || choice.act"></span>
      <el-select v-model="choice.act" size="small" style="width:150px" @change="$emit('act-change')">
        <el-option v-for="a in ACTS" :key="a.value" :value="a.value" :label="actLabel(a.value)"></el-option>
      </el-select>

      <!-- 子菜单：只列节点，带层级说明 -->
      <template v-if="choice.act === 'submenu'">
        <el-select v-model="choice.arg" size="small" filterable allow-create default-first-option
                   :placeholder="t('Target node')" class="flex-1 min-w-0">
          <el-option v-for="n in nodes" :key="n._id" :value="n.name" :label="nodeLabel(n)"></el-option>
        </el-select>
        <el-tag v-if="isSelf" size="small" type="warning" effect="plain" :title="t('Points to itself: the call stays in this menu')">{{ t('Self loop') }}</el-tag>
      </template>

      <!-- 收号转接：目标必须是收号节点，可直达其参数 -->
      <template v-else-if="choice.act === 'collect'">
        <el-select v-model="choice.arg" size="small" :placeholder="t('Collect node (enter the extension)')" class="flex-1 min-w-0">
          <el-option v-for="n in collectNodes" :key="n._id" :value="n.name" :label="n.name || t('(unnamed)')"></el-option>
        </el-select>
        <el-button v-if="choice.arg" link type="primary" size="small" @click="$emit('goto', choice.arg)">{{ t('Configure') }}</el-button>
        <el-button v-else link type="primary" size="small" @click="$emit('create-collect')">{{ t('Create a collect node') }}</el-button>
      </template>

      <!-- 放音：走统一的提示音控件（试听/清空/上传） -->
      <template v-else-if="choice.act === 'play'">
        <div class="flex-1 min-w-0">
          <PromptField v-model="choice.arg" :prompts="prompts" :preview="preview" :upload="upload"
                       :library-loaded="libraryLoaded"
                       :placeholder="t('Audio file, e.g. ivr/invalid.wav')" @upload="$emit('upload')" />
        </div>
      </template>

      <el-input v-else-if="choice.act === 'hangup'" size="small" disabled :placeholder="t('Hang up, no argument needed')" class="flex-1 min-w-0"></el-input>

      <el-input v-else v-model="choice.arg" size="small" class="flex-1 min-w-0" :placeholder="argHint(choice.act)"></el-input>

      <el-button link size="small" :disabled="!canUp" :title="t('Move up')" @click="$emit('move', -1)">
        <i class="fa-solid fa-arrow-up text-[11px]"></i>
      </el-button>
      <el-button link size="small" :disabled="!canDown" :title="t('Move down')" @click="$emit('move', 1)">
        <i class="fa-solid fa-arrow-down text-[11px]"></i>
      </el-button>
      <i class="fa-solid fa-trash text-gray-300 hover:text-red-500 cursor-pointer text-xs ml-1" :title="t('Delete choice')"
         @click="$emit('remove')"></i>
    </div>
    <div v-if="errMsg" class="text-[10px] text-red-600 pl-7 pb-0.5 leading-3">
      <i class="fa-solid fa-circle-xmark mr-1"></i>{{ errMsg }}
    </div>
    <div v-else-if="warnMsg" class="text-[10px] text-amber-600 pl-7 pb-0.5 leading-3">
      <i class="fa-solid fa-circle-exclamation mr-1"></i>{{ warnMsg }}
    </div>
  </div>
</template>

<script setup>
// 按键行组件：把原来模板里 5 段 v-if 收进来，行内自带错误/警告反馈。
import { computed } from 'vue';
import { t } from '@/stores/i18n.js';
import PromptField from './PromptField.vue';
import { ACTS, ACT_DOT, actLabel, DIGITS, argHint, nodeLabel } from '@/composables/useIvrModel';

const props = defineProps({
  choice: { type: Object, required: true },
  nodes: { type: Array, default: () => [] },
  collectNodes: { type: Array, default: () => [] },
  prompts: { type: Array, default: () => [] },
  nodeName: { type: String, default: '' },
  errMsg: { type: String, default: '' },
  warnMsg: { type: String, default: '' },
  highlight: { type: Boolean, default: false },
  canUp: { type: Boolean, default: false },
  canDown: { type: Boolean, default: false },
  preview: { type: Function, default: null },
  upload: { type: Boolean, default: false },
  libraryLoaded: { type: Boolean, default: true },
});
defineEmits(['act-change', 'remove', 'move', 'goto', 'create-collect', 'upload']);

const isSelf = computed(() =>
  (props.choice.act === 'submenu' || props.choice.act === 'collect') &&
  !!props.choice.arg && props.choice.arg === props.nodeName);
</script>
