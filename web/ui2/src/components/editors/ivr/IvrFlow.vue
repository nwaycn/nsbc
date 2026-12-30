<template>
  <!-- 流程画布：dagre 自动分层 + 缩放/平移/minimap；点击节点或连线反向定位到表单 -->
  <div class="ivr-flow">
    <VueFlow id="ivr-flow"
             :nodes="flowNodes" :edges="flowEdges"
             :fit-view-on-init="true" :nodes-draggable="false" :nodes-connectable="false"
             :edges-updatable="false" :elements-selectable="true" :zoom-on-double-click="false"
             :min-zoom="0.25" :max-zoom="1.8" :prevent-scrolling="true"
             @node-click="onNodeClick" @edge-click="onEdgeClick">
      <template #node-ivr="{ data }">
        <div class="ivr-node" :class="data.cls">
          <Handle type="target" :position="Position.Left" class="ivr-h" />
          <div class="ivr-node-name">{{ data.name }}</div>
          <div class="ivr-node-sub">{{ data.sub }}</div>
          <div class="ivr-node-badges">
            <span v-if="data.entry" class="ivr-b b-amber">{{ t('Entry') }}</span>
            <span v-if="data.selfLoop" class="ivr-b b-orange">{{ t('Self loop') }} ×{{ data.selfLoop }}</span>
            <span v-if="data.orphan" class="ivr-b b-red">{{ t('Unreachable') }}</span>
            <span v-if="data.ghost" class="ivr-b b-red">{{ t('Missing') }}</span>
            <span v-if="data.errors" class="ivr-b b-red">{{ data.errors }} {{ t('errors') }}</span>
            <span v-if="data.warns" class="ivr-b b-amber">{{ data.warns }} {{ t('warnings') }}</span>
          </div>
          <Handle type="source" :position="Position.Right" class="ivr-h" />
        </div>
      </template>
      <Controls position="bottom-left" />
      <MiniMap v-if="showMinimap" pannable zoomable />
    </VueFlow>
    <div v-if="!flowNodes.length" class="ivr-flow-empty">{{ t('No named nodes yet') }}</div>
  </div>
</template>

<script setup>
// 画布：布局交给 dagre（分层，比手写 BFS 少交叉），交互交给 Vue Flow（缩放/平移/minimap）。
// 自环不画边（会横穿节点框），改为节点橙色虚线框 + “自环 ×N” 角标，稳定可见。
import { computed, nextTick, watch } from 'vue';
import { t, tpl } from '@/stores/i18n.js';
import { Handle, MarkerType, Position, VueFlow, useVueFlow } from '@vue-flow/core';
import { Controls } from '@vue-flow/controls';
import { MiniMap } from '@vue-flow/minimap';
import dagreNS from 'dagre';
import '@vue-flow/core/dist/style.css';
import '@vue-flow/core/dist/theme-default.css';
import '@vue-flow/controls/dist/style.css';
import '@vue-flow/minimap/dist/style.css';
import { finishLabel, reachableFrom, refStats } from '@/composables/useIvrModel';

/* dagre 是 CJS 包：不同打包器/版本下默认导出形态不一致，这里兜一层 */
const dagre = (dagreNS && dagreNS.graphlib) ? dagreNS : (dagreNS.default || dagreNS);

const props = defineProps({
  nodes: { type: Array, default: () => [] },
  entryNode: { type: String, default: 'main' },
  selectedName: { type: String, default: '' },
  byNode: { type: Object, default: () => new Map() },
  showMinimap: { type: Boolean, default: true },
});
const emit = defineEmits(['select', 'pick']);

const NODE_W = 184;
const NODE_H = 62;
const GHOST_W = 128;
const GHOST_H = 40;

const EDGE_COLOR = {
  key: '#94a3b8',
  http: '#8b5cf6',
  fail: '#f59e0b',
  broken: '#ef4444',
};
const EDGE_DASH = {
  key: '',
  http: '2 3',
  fail: '4 3',
  broken: '5 3',
};

const { fitView } = useVueFlow({ id: 'ivr-flow' });

const layout = computed(() => {
  const list = (props.nodes || []).filter(n => n.name);
  if (!list.length) return { nodes: [], edges: [], signature: 'empty' };

  const byName = new Map();
  list.forEach(n => { if (!byName.has(n.name)) byName.set(n.name, n); });
  const reachable = reachableFrom(list, props.entryNode);
  const { selfLoop } = refStats(list);

  const ghosts = new Map();     // id -> 显示名
  const raw = [];               // { id, from, to, keys:[], fixed?:'HTTP后'|'失败' }

  const pushEdge = (from, to, kind, key, fixed) => {
    const id = `${kind}|${from}|>${to}`;
    let e = raw.find(x => x.id === id);
    if (!e) { e = { id, from, to, kind, keys: [], fixed: fixed || '' }; raw.push(e); }
    if (key && !e.keys.includes(key)) e.keys.push(key);
  };

  for (const n of list) {
    for (const c of n.choices || []) {
      if (c.act !== 'submenu' && c.act !== 'collect') continue;
      if (c.arg && c.arg === n.name) continue;   // 自环：不画边，走角标
      if (!c.arg) {
        const g = `ghost:empty:${n.name}`;
        ghosts.set(g, t('empty target'));
        pushEdge(n.name, g, 'broken', c.key);
      } else if (!byName.has(c.arg)) {
        const g = `ghost:t:${c.arg}`;
        ghosts.set(g, tpl('missing {target}', { target: c.arg }));
        pushEdge(n.name, g, 'broken', c.key);
      } else {
        pushEdge(n.name, c.arg, 'key', c.key);
      }
    }
    if (n.kind !== 1) continue;
    for (const [target, kind, label] of [
      [n.collect_next_node, 'http', t('after HTTP')],
      [n.collect_fail_goto, 'fail', t('failure')],
    ]) {
      if (!target || target === n.name) continue;
      if (byName.has(target)) pushEdge(n.name, target, kind, '', label);
      else {
        const g = `ghost:t:${target}`;
        ghosts.set(g, tpl('missing {target}', { target }));
        pushEdge(n.name, g, 'broken', '', label);
      }
    }
  }

  /* dagre 分层布局（LR）：自环不参与，避免图里出现异常折线 */
  const g = new dagre.graphlib.Graph({ multigraph: true });
  g.setGraph({ rankdir: 'LR', nodesep: 26, ranksep: 68, marginx: 12, marginy: 12 });
  g.setDefaultEdgeLabel(() => ({}));
  for (const name of byName.keys()) g.setNode(name, { width: NODE_W, height: NODE_H });
  for (const gid of ghosts.keys()) g.setNode(gid, { width: GHOST_W, height: GHOST_H });
  for (const e of raw) g.setEdge(e.from, e.to, {}, e.id);
  dagre.layout(g);

  const pickPos = (id, w, h, fallbackIndex) => {
    const p = g.node(id);
    if (!p) return { x: 20 + fallbackIndex * 24, y: 20 + fallbackIndex * 24 };
    return { x: p.x - w / 2, y: p.y - h / 2 };
  };

  const outNodes = [];
  let idx = 0;
  for (const n of byName.values()) {
    const stat = props.byNode instanceof Map ? props.byNode.get(n.name) : null;
    const pos = pickPos(n.name, NODE_W, NODE_H, idx++);
    const sub = n.kind === 1
      ? tpl('collect {min}~{max} digits · {finish}', {
        min: n.collect_min_digits, max: n.collect_max_digits, finish: finishLabel(n.collect_finish),
      })
      : tpl('menu · {n} keys', { n: (n.choices || []).length });
    const cls = [
      n.name === props.selectedName ? 'is-selected' : '',
      (selfLoop.get(n.name) || 0) > 0 ? 'is-self' : '',
      reachable.has(n.name) ? '' : 'is-orphan',
    ].filter(Boolean).join(' ');
    outNodes.push({
      id: n.name,
      type: 'ivr',
      position: pos,
      draggable: false,
      selectable: false,
      data: {
        name: n.name,
        sub,
        cls,
        entry: n.name === props.entryNode,
        orphan: !reachable.has(n.name),
        selfLoop: selfLoop.get(n.name) || 0,
        errors: stat ? stat.errors : 0,
        warns: stat ? stat.warns : 0,
        ghost: false,
      },
    });
  }
  for (const [gid, label] of ghosts) {
    outNodes.push({
      id: gid,
      type: 'ivr',
      position: pickPos(gid, GHOST_W, GHOST_H, idx++),
      draggable: false,
      selectable: false,
      data: {
        name: label, sub: '', cls: 'is-ghost',
        entry: false, orphan: false, selfLoop: 0, errors: 0, warns: 0, ghost: true,
      },
    });
  }

  const outEdges = raw.map(e => {
    const color = EDGE_COLOR[e.kind] || EDGE_COLOR.key;
    const label = e.fixed || e.keys.join(' ');
    return {
      id: e.id,
      source: e.from,
      target: e.to,
      type: 'default',
      label,
      data: { from: e.from, to: e.to, keys: e.keys, kind: e.kind },
      style: { stroke: color, strokeWidth: 1.4, strokeDasharray: EDGE_DASH[e.kind] || '' },
      markerEnd: { type: MarkerType.ArrowClosed, color, width: 14, height: 14 },
      labelStyle: { fill: '#475569', fontSize: '10px', fontWeight: 600 },
      labelBgStyle: { fill: '#f8fafc', fillOpacity: 0.92 },
      labelBgPadding: [4, 2],
      labelBgBorderRadius: 3,
      interactionWidth: 18,
    };
  });

  return {
    nodes: outNodes,
    edges: outEdges,
    signature: outNodes.map(n => `${n.id}@${n.position.x},${n.position.y}`).join('|'),
  };
});

const flowNodes = computed(() => layout.value.nodes);
const flowEdges = computed(() => layout.value.edges);

/* 节点增删/改名后重新适配画布；纯改名不重排时不打断用户视角 */
watch(() => layout.value.signature, () => {
  nextTick(() => { try { fitView({ padding: 0.18 }); } catch (e) { /* 画布未就绪 */ } });
});

function onNodeClick({ node }) {
  if (!node || !node.id || String(node.id).startsWith('ghost:')) return;
  emit('select', node.id);
}
function onEdgeClick({ edge }) {
  const d = edge && edge.data;
  if (!d) return;
  emit('pick', { from: d.from, keys: d.keys || [], kind: d.kind });
}
</script>

<style scoped>
.ivr-flow { height: 100%; width: 100%; position: relative; }
.ivr-flow-empty {
  position: absolute; inset: 0; display: flex; align-items: center; justify-content: center;
  font-size: 11px; color: #94a3b8; pointer-events: none;
}
.ivr-node {
  width: 184px; height: 62px; box-sizing: border-box;
  border: 1px solid #cbd5e1; border-radius: 8px; background: #fff;
  padding: 4px 8px; overflow: hidden; cursor: pointer;
  box-shadow: 0 1px 2px rgba(15, 23, 42, .05);
}
.ivr-node:hover { border-color: #3b82f6; }
.ivr-node.is-selected { border-color: #2563eb; box-shadow: 0 0 0 2px #bfdbfe; background: #eff6ff; }
.ivr-node.is-self { border-style: dashed; border-color: #fb923c; }
.ivr-node.is-orphan { border-color: #fca5a5; background: #fef2f2; }
.ivr-node.is-ghost {
  width: 128px; height: 40px; padding: 2px 6px;
  border-style: dashed; border-color: #ef4444; background: #fef2f2;
}
.ivr-node-name { font: 600 12px/16px ui-monospace, SFMono-Regular, Menlo, monospace; color: #334155; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
.ivr-node-sub { font-size: 10px; color: #94a3b8; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
.ivr-node-badges { display: flex; flex-wrap: wrap; gap: 2px; margin-top: 2px; }
.ivr-b { font-size: 9px; line-height: 12px; padding: 0 3px; border-radius: 3px; }
.b-amber { background: #fef3c7; color: #b45309; }
.b-red { background: #fee2e2; color: #b91c1c; }
.b-orange { background: #ffedd5; color: #c2410c; }
.ivr-h { width: 6px; height: 6px; background: #94a3b8; border: none; }
</style>
