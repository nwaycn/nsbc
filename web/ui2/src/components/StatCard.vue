<template>
  <!-- 指标卡：图标 + 标签 + 数值。数值用等宽数字（tabular-nums），
       刷新时数字宽度不变，不会左右抖动。 -->
  <div class="ui-stat">
    <span class="ui-stat-icon" :class="tintClass"><i :class="icon"></i></span>
    <div class="min-w-0">
      <div class="ui-stat-label">{{ label }}</div>
      <div class="ui-stat-value" :class="valueClass">{{ value }}</div>
      <div v-if="hint" class="ui-stat-hint">{{ hint }}</div>
    </div>
  </div>
</template>

<script setup>
import { computed } from 'vue';

const props = defineProps({
  icon: { type: String, default: 'fa-solid fa-chart-line' },
  label: { type: String, required: true },
  value: { type: [String, Number], default: '-' },
  // 语义色：accent / success / danger / warning / muted
  tint: { type: String, default: 'accent' },
  hint: { type: String, default: '' },
  // 是否给数值上语义色（默认不上：数字本身保持墨色，只有状态色块表达语义）
  colored: { type: Boolean, default: false },
});

const tintClass = computed(() => 'tint-' + props.tint);
const valueClass = computed(() => {
  if (!props.colored) return '';
  return { success: 'text-[#007A53]', danger: 'text-[#E5484D]', warning: 'text-[#94650A]', accent: 'text-[var(--accent-text)]', muted: '' }[props.tint] || '';
});
</script>
