<template>
  <!-- 拨号规则拓扑：命中表达式 → 目标资源，按优先级横向分层 -->
  <div class="ui-card p-3">
    <div class="flex items-center gap-2 mb-2">
      <span class="ui-page-icon" style="width:28px;height:28px;border-radius:8px"><i class="fa-solid fa-code-branch"></i></span>
      <div class="min-w-0">
        <div class="text-sm font-semibold text-[var(--ink)]">
          路由拓扑 <span class="text-xs font-normal text-[var(--ink-4)]">· {{ profile }}</span>
        </div>
        <div class="text-xs text-[var(--ink-4)]">
          命中表达式 → 目标资源（trunk / gateway / queue / ivr / extension）
          <span v-if="items.length > LIMIT" class="ml-1 text-[var(--warning)]">（仅显示前 {{ LIMIT }} 条，按优先级）</span>
        </div>
      </div>
      <div class="ml-auto text-[11px] text-[var(--ink-4)]">{{ shown.length }} 条规则 · {{ targetCount }} 个目标</div>
    </div>
    <FlowCanvas :nodes="nodes" :edges="edges" direction="LR"
      :height="items.length ? 340 : 200"
      :node-width="180" :node-height="56"
      :show-minimap="nodes.length > 10"
      :layout-key="profile + ':' + items.length"
      empty-text="当前 Profile 下还没有规则" />
  </div>
</template>

<script setup>
import { computed } from 'vue';
import FlowCanvas from './FlowCanvas.vue';

const props = defineProps({
  items: { type: Array, default: () => [] },
  profile: { type: String, default: 'internal' },
});

const LIMIT = 40;

function short(s, n) {
  const v = String(s || '');
  return v.length > n ? v.slice(0, n - 1) + '…' : v;
}

function targetTone(target) {
  if (!target) return 'danger';
  if (target.startsWith('trunk:')) return 'accent';
  if (target.startsWith('gateway:')) return 'success';
  if (target.startsWith('queue:')) return 'warning';
  if (target.startsWith('ivr:')) return 'purple';
  return 'default';
}

const shown = computed(() =>
  props.items
    .slice()
    .sort((a, b) => (a.prio ?? 999) - (b.prio ?? 999))
    .slice(0, LIMIT),
);

const targetCount = computed(() => new Set(shown.value.map(r => r.target || '(none)')).size);

const nodes = computed(() => {
  const out = [];
  const seen = new Set();
  for (const r of shown.value) {
    const rid = 'r' + r.id;
    out.push({
      id: rid,
      label: short(r.match_expr || '(空表达式)', 24),
      sub: `${short(r.name || '未命名', 16)} · prio ${r.prio ?? 1}`,
      tone: r.enabled ? 'accent' : 'muted',
      badges: [
        ...(r.enabled ? [] : [{ text: '停用', tone: 'danger' }]),
        ...(r.rec_action === 1 ? [{ text: '录音', tone: 'danger' }] : []),
      ],
    });
    const tid = 't:' + (r.target || '(none)');
    if (!seen.has(tid)) {
      seen.add(tid);
      out.push({
        id: tid,
        label: r.target ? short(r.target, 24) : '(未设置目标)',
        sub: r.target ? '目标资源' : '规则命中后无处可去',
        tone: targetTone(r.target),
        badges: [],
      });
    }
  }
  return out;
});

const edges = computed(() => shown.value.map(r => ({
  id: 'e' + r.id,
  source: 'r' + r.id,
  target: 't:' + (r.target || '(none)'),
  kind: r.enabled ? 'muted' : 'danger',
})));
</script>
