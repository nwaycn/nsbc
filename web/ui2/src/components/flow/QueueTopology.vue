<template>
  <!-- 队列拓扑：队列 → 成员分机 / 溢出目标。
       只在单个队列的编辑弹窗里使用，避免列表页平铺几百个队列。 -->
  <div class="ui-card p-3 mt-3">
    <div class="flex items-center gap-2 mb-2">
      <span class="ui-page-icon" style="width:28px;height:28px;border-radius:8px"><i class="fa-solid fa-people-group"></i></span>
      <div class="min-w-0">
        <div class="text-sm font-semibold text-[var(--ink)]">队列拓扑</div>
        <div class="text-xs text-[var(--ink-4)]">
          振铃策略 · 成员权重 · 溢出目标（随右侧成员编辑实时刷新）
        </div>
      </div>
      <div class="ml-auto text-[11px] text-[var(--ink-4)]">
        {{ queueCount }} 个队列 · {{ edges.length }} 条链路
      </div>
    </div>
    <FlowCanvas :nodes="nodes" :edges="edges" direction="LR"
      :height="height"
      :node-width="176" :node-height="58"
      :show-minimap="nodes.length > 8"
      :layout-key="layoutKey"
      empty-text="还没有队列" />
  </div>
</template>

<script setup>
import { computed } from 'vue';
import FlowCanvas from './FlowCanvas.vue';

const props = defineProps({
  // 通常只传一个队列（当前编辑的表单对象）；传多个时仅在调试/概览场景使用
  rows: { type: Array, default: () => [] },
  height: { type: Number, default: 300 },
});

const LIMIT = 8;
const MEMBER_LIMIT = 10;

const queueCount = computed(() => props.rows.length);

function parseMembers(raw) {
  if (!raw) return [];
  try {
    const arr = typeof raw === 'string' ? JSON.parse(raw) : raw;
    return Array.isArray(arr) ? arr : [];
  } catch (e) {
    return [];
  }
}

function queueKey(q, i) {
  return q.id != null ? 'q' + q.id : 'qnew' + i;
}

const nodes = computed(() => {
  const out = [];
  props.rows.slice(0, LIMIT).forEach((q, i) => {
    const qid = queueKey(q, i);
    const members = parseMembers(q.members_json).filter(m => m && m.extension);
    const on = q.enabled !== 0 && q.enabled !== false;
    out.push({
      id: qid,
      label: q.name || ('queue-' + (q.id ?? 'new')),
      sub: `${q.ring_strategy || 'ringall'} · 等待 ${q.max_wait_sec ?? 0}s`,
      tone: on ? 'accent' : 'muted',
      badges: [
        ...(on ? [] : [{ text: '停用', tone: 'danger' }]),
        { text: `${members.length} 成员`, tone: 'muted' },
        ...(q.overflow ? [{ text: '溢出', tone: 'warning' }] : []),
      ],
    });
    for (const m of members.slice(0, MEMBER_LIMIT)) {
      const off = m.enabled === false;
      out.push({
        id: `${qid}:m:${m.extension}`,
        label: String(m.extension),
        sub: `权重 ${m.weight ?? 1}`,
        tone: off ? 'muted' : 'default',
        badges: off ? [{ text: '停用', tone: 'danger' }] : [],
      });
    }
    if (members.length > MEMBER_LIMIT) {
      out.push({
        id: `${qid}:more`,
        label: `+${members.length - MEMBER_LIMIT} 成员`,
        sub: '未在图中展开',
        tone: 'muted',
        badges: [],
      });
    }
    if (q.overflow) {
      out.push({
        id: `${qid}:o`,
        label: q.overflow,
        sub: '溢出目标',
        tone: 'warning',
        badges: [{ text: 'overflow', tone: 'warning' }],
      });
    }
  });
  return out;
});

const edges = computed(() => {
  const out = [];
  props.rows.slice(0, LIMIT).forEach((q, i) => {
    const qid = queueKey(q, i);
    const members = parseMembers(q.members_json).filter(m => m && m.extension);
    for (const m of members.slice(0, MEMBER_LIMIT)) {
      out.push({
        id: `${qid}:e:${m.extension}`,
        source: qid,
        target: `${qid}:m:${m.extension}`,
        kind: 'muted',
      });
    }
    if (members.length > MEMBER_LIMIT) {
      out.push({ id: `${qid}:emore`, source: qid, target: `${qid}:more`, kind: 'muted' });
    }
    if (q.overflow) {
      out.push({ id: `${qid}:eo`, source: qid, target: `${qid}:o`, kind: 'warning', label: '溢出' });
    }
  });
  return out;
});

// 成员/策略/溢出变化时重排并重新适配视口
const layoutKey = computed(() => props.rows
  .map(q => `${q.id || 'new'}:${q.members_json || ''}:${q.overflow || ''}:${q.ring_strategy || ''}`)
  .join('|'));
</script>
