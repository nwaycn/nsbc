<template>
  <!-- 通用拓扑画布：dagre 分层 + Vue Flow 缩放/平移/minimap。
       与 IVR 画布同源，节点/边由调用方描述，颜色统一走设计令牌的语义色。 -->
  <div class="fc" :class="{ 'is-dark': isDark }" :style="{ height: cssHeight }">
    <VueFlow :id="flowId"
             :nodes="flowNodes" :edges="flowEdges"
             :fit-view-on-init="true" :nodes-draggable="false" :nodes-connectable="false"
             :edges-updatable="false" :elements-selectable="true" :zoom-on-double-click="false"
             :min-zoom="0.2" :max-zoom="1.8" :prevent-scrolling="true"
             @node-click="onNodeClick" @edge-click="onEdgeClick">
      <template #node-card="{ data }">
        <div class="fc-node" :style="{ width: nodeWidth + 'px' }"
             :class="['tone-' + data.tone, { 'is-selected': data.selected }]">
          <Handle type="target" :position="targetPos" class="fc-h" />
          <div class="fc-node-label" :title="data.label">{{ data.label }}</div>
          <div v-if="data.sub" class="fc-node-sub" :title="data.sub">{{ data.sub }}</div>
          <div v-if="data.badges && data.badges.length" class="fc-badges">
            <span v-for="(b, i) in data.badges" :key="i" class="fc-b" :class="'b-' + (b.tone || 'muted')">{{ b.text }}</span>
          </div>
          <Handle type="source" :position="sourcePos" class="fc-h" />
        </div>
      </template>
      <Controls position="bottom-left" />
      <MiniMap v-if="showMinimap" pannable zoomable />
    </VueFlow>
    <div v-if="!flowNodes.length" class="fc-empty">{{ emptyText || t('No data') }}</div>
  </div>
</template>

<script setup>
import { computed, nextTick, watch } from 'vue';
import { Handle, MarkerType, Position, VueFlow, useVueFlow } from '@vue-flow/core';
import { Controls } from '@vue-flow/controls';
import { MiniMap } from '@vue-flow/minimap';
import dagreNS from 'dagre';
import '@vue-flow/core/dist/style.css';
import '@vue-flow/core/dist/theme-default.css';
import '@vue-flow/controls/dist/style.css';
import '@vue-flow/minimap/dist/style.css';
import { useTheme } from '@/stores/theme.js';
import { t } from '@/stores/i18n.js';

/* dagre 是 CJS 包：不同打包器下默认导出形态不一致，兜一层 */
const dagre = (dagreNS && dagreNS.graphlib) ? dagreNS : (dagreNS.default || dagreNS);

/* 每个实例独立 id：不同页面的 chunk 各自持有本模块，计数器会重号，
   用随机串避免 Vue Flow 的 store 复用上一个页面的节点。 */
const flowId = 'fc-' + Math.random().toString(36).slice(2, 9);

const props = defineProps({
  // [{ id, label, sub, tone, badges: [{ text, tone }], selected }]
  nodes: { type: Array, default: () => [] },
  // [{ id?, source, target, label?, kind? }]
  edges: { type: Array, default: () => [] },
  direction: { type: String, default: 'LR' },   // LR | TB
  height: { type: [Number, String], default: 280 },
  nodeWidth: { type: Number, default: 176 },
  nodeHeight: { type: Number, default: 58 },
  showMinimap: { type: Boolean, default: true },
  emptyText: { type: String, default: '' },
  // 数据源切换（如 profile 切换）时强制重新适配视口
  layoutKey: { type: [String, Number], default: '' },
});
const emit = defineEmits(['node-click', 'edge-click']);

const { fitView } = useVueFlow({ id: flowId });
const { isDark } = useTheme();

const cssHeight = computed(() => (typeof props.height === 'number' ? props.height + 'px' : props.height));
const sourcePos = computed(() => (props.direction === 'TB' ? Position.Bottom : Position.Right));
const targetPos = computed(() => (props.direction === 'TB' ? Position.Top : Position.Left));

const KIND = {
  primary: { stroke: '#5E6AD2', dash: '' },
  muted:   { stroke: '#94a3b8', dash: '' },
  success: { stroke: '#007A53', dash: '' },
  warning: { stroke: '#E0A500', dash: '4 3' },
  danger:  { stroke: '#E5484D', dash: '5 3' },
  info:    { stroke: '#0EA5E9', dash: '2 3' },
  purple:  { stroke: '#8B5CF6', dash: '2 3' },
};

const layout = computed(() => {
  const list = (props.nodes || []).filter(n => n && n.id);
  if (!list.length) return { nodes: [], edges: [], signature: 'empty' };

  const ids = new Set(list.map(n => n.id));
  const edges = (props.edges || []).filter(e => e && ids.has(e.source) && ids.has(e.target));

  const g = new dagre.graphlib.Graph({ multigraph: true });
  g.setGraph({
    rankdir: props.direction === 'TB' ? 'TB' : 'LR',
    nodesep: props.direction === 'TB' ? 34 : 26,
    ranksep: props.direction === 'TB' ? 48 : 66,
    marginx: 12,
    marginy: 12,
  });
  g.setDefaultEdgeLabel(() => ({}));
  for (const n of list) g.setNode(n.id, { width: props.nodeWidth, height: props.nodeHeight });
  edges.forEach((e, i) => g.setEdge(e.source, e.target, {}, e.id || `e${i}`));
  dagre.layout(g);

  const outNodes = list.map((n, i) => {
    const p = g.node(n.id);
    return {
      id: n.id,
      type: 'card',
      position: p
        ? { x: p.x - props.nodeWidth / 2, y: p.y - props.nodeHeight / 2 }
        : { x: 20 + i * 26, y: 20 + i * 26 },
      draggable: false,
      selectable: false,
      data: {
        label: n.label || n.id,
        sub: n.sub || '',
        tone: n.tone || 'default',
        badges: n.badges || [],
        selected: !!n.selected,
      },
    };
  });

  const outEdges = edges.map((e, i) => {
    const conf = KIND[e.kind] || KIND.muted;
    return {
      id: e.id || `e${i}`,
      source: e.source,
      target: e.target,
      type: 'default',
      label: e.label || '',
      data: { source: e.source, target: e.target, raw: e },
      style: { stroke: conf.stroke, strokeWidth: 1.4, strokeDasharray: conf.dash },
      markerEnd: { type: MarkerType.ArrowClosed, color: conf.stroke, width: 13, height: 13 },
      labelStyle: { fill: isDark.value ? '#cbd5e1' : '#475569', fontSize: '10px', fontWeight: 600 },
      labelBgStyle: { fill: isDark.value ? '#1C1C20' : '#f8fafc', fillOpacity: 0.94 },
      labelBgPadding: [4, 2],
      labelBgBorderRadius: 3,
      interactionWidth: 18,
    };
  });

  return {
    nodes: outNodes,
    edges: outEdges,
    signature: outNodes.map(n => `${n.id}@${n.position.x},${n.position.y}`).join('|') + '#' + outEdges.length,
  };
});

const flowNodes = computed(() => layout.value.nodes);
const flowEdges = computed(() => layout.value.edges);

watch(
  () => [layout.value.signature, props.layoutKey, props.direction, isDark.value].join('~'),
  () => {
    nextTick(() => {
      try { fitView({ padding: 0.16 }); } catch (e) { /* 画布未就绪 */ }
    });
  },
);

function onNodeClick({ node }) {
  if (!node) return;
  emit('node-click', node.id, node.data);
}
function onEdgeClick({ edge }) {
  if (!edge) return;
  emit('edge-click', edge.data ? edge.data.raw : null);
}
</script>

<style scoped>
.fc { width: 100%; position: relative; border-radius: 10px; overflow: hidden; background: var(--surface-2); }
.fc-empty {
  position: absolute; inset: 0; display: flex; align-items: center; justify-content: center;
  font-size: 12px; color: var(--ink-4); pointer-events: none;
}

.fc-node {
  box-sizing: border-box; min-height: 58px;
  border: 1px solid var(--hairline); border-left-width: 3px; border-radius: 8px;
  background: var(--surface); padding: 5px 8px; cursor: pointer;
  box-shadow: 0 1px 2px rgba(15, 23, 42, .05);
  transition: border-color .15s, box-shadow .15s;
}
.fc-node:hover { box-shadow: 0 2px 8px rgba(15, 23, 42, .12); }
.fc-node.is-selected { box-shadow: 0 0 0 2px color-mix(in srgb, var(--accent) 30%, transparent); }
.tone-default { border-left-color: var(--ink-4); }
.tone-accent  { border-left-color: var(--accent); }
.tone-success { border-left-color: var(--success); }
.tone-warning { border-left-color: var(--warning); }
.tone-danger  { border-left-color: var(--danger); }
.tone-purple  { border-left-color: #8B5CF6; }
.tone-muted   { border-left-color: transparent; opacity: .78; }

.fc-node-label {
  font: 600 12px/16px ui-monospace, SFMono-Regular, Menlo, monospace;
  color: var(--ink-2); overflow: hidden; text-overflow: ellipsis; white-space: nowrap;
}
.fc-node-sub {
  font-size: 10px; line-height: 14px; color: var(--ink-4);
  overflow: hidden; text-overflow: ellipsis; white-space: nowrap;
}
.fc-badges { display: flex; flex-wrap: wrap; gap: 2px; margin-top: 3px; }
.fc-b { font-size: 9px; line-height: 12px; padding: 0 3px; border-radius: 3px; white-space: nowrap; }
.b-muted   { background: var(--surface-3); color: var(--ink-3); }
.b-accent  { background: color-mix(in srgb, var(--accent) 14%, transparent); color: var(--accent-text); }
.b-success { background: color-mix(in srgb, var(--success) 14%, transparent); color: var(--success); }
.b-warning { background: color-mix(in srgb, var(--warning) 18%, transparent); color: #94650A; }
.b-danger  { background: color-mix(in srgb, var(--danger) 13%, transparent); color: var(--danger); }

.fc-h { width: 6px; height: 6px; background: #94a3b8; border: none; }

/* Vue Flow 自带面板在暗色下的适配 */
.fc :deep(.vue-flow__controls) { box-shadow: var(--elev-1); border-radius: 8px; overflow: hidden; }
.fc :deep(.vue-flow__controls-button) {
  background: var(--surface); border-bottom: 1px solid var(--hairline); fill: var(--ink-3);
}
.fc :deep(.vue-flow__controls-button:hover) { background: var(--surface-3); }
.fc :deep(.vue-flow__minimap) { border-radius: 8px; overflow: hidden; }
.fc.is-dark :deep(.vue-flow__minimap-mask) { fill: rgba(15, 15, 16, .55); }
.fc.is-dark .fc-node { box-shadow: 0 1px 2px rgba(0, 0, 0, .5); }
</style>
