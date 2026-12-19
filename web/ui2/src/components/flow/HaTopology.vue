<template>
  <!-- HA 拓扑：当前节点 ↔ 对端，心跳 / 状态复制 / BFD 三条链路分开着色 -->
  <div class="ui-card p-3">
    <div class="flex items-center gap-2 mb-2">
      <span class="ui-page-icon" style="width:28px;height:28px;border-radius:8px"><i class="fa-solid fa-server"></i></span>
      <div class="min-w-0">
        <div class="text-sm font-semibold text-[var(--ink)]">HA 拓扑</div>
        <div class="text-xs text-[var(--ink-4)]">心跳仲裁 · 状态复制 · BFD 亚秒探测</div>
      </div>
      <div class="ml-auto flex items-center gap-3 text-[11px] text-[var(--ink-4)]">
        <span><i class="fa-solid fa-minus text-[#E0A500] mr-1"></i>心跳</span>
        <span><i class="fa-solid fa-minus text-[#8B5CF6] mr-1"></i>复制</span>
        <span><i class="fa-solid fa-minus text-[#0EA5E9] mr-1"></i>BFD</span>
      </div>
    </div>
    <FlowCanvas :nodes="nodes" :edges="edges" direction="TB"
      :height="rows.length > 2 ? 320 : 250"
      :node-width="196" :node-height="64"
      :show-minimap="rows.length > 2"
      :layout-key="rows.length"
      empty-text="还没有 HA 组" />
  </div>
</template>

<script setup>
import { computed } from 'vue';
import FlowCanvas from './FlowCanvas.vue';

const props = defineProps({
  rows: { type: Array, default: () => [] },
});

function stateTone(state) {
  const s = String(state || '').toUpperCase();
  if (s === 'ACTIVE') return 'success';
  if (s === 'STANDBY') return 'muted';
  return 'accent';
}

const nodes = computed(() => {
  const out = [];
  for (const r of props.rows) {
    const gid = 'g' + r.id;
    const pid = 'p' + r.id;
    const replica = !!r.replica_enabled;
    const bfd = !!r.bfd_enabled;
    out.push({
      id: gid,
      label: r.name || ('HA-' + r.id),
      sub: `优先级 ${r.priority ?? 100} · ${r.state || '未知'}`,
      tone: stateTone(r.state),
      badges: [
        { text: r.enabled ? '启用' : '停用', tone: r.enabled ? 'success' : 'muted' },
        ...(replica ? [{ text: '复制', tone: 'accent' }] : []),
        ...(bfd ? [{ text: 'BFD', tone: 'accent' }] : []),
      ],
    });
    out.push({
      id: pid,
      label: r.peer || '自动发现',
      sub: r.peer ? '对端 nsbcd' : 'UDP broadcast discover',
      tone: r.enabled ? 'default' : 'muted',
      badges: [{ text: 'peer', tone: 'muted' }],
    });
  }
  return out;
});

const edges = computed(() => {
  const out = [];
  for (const r of props.rows) {
    const gid = 'g' + r.id;
    const pid = 'p' + r.id;
    out.push({ id: `hb-${r.id}`, source: gid, target: pid, kind: 'warning',
      label: `心跳 ${r.heartbeat_ms ?? 500}ms` });
    if (r.replica_enabled) {
      out.push({ id: `rp-${r.id}`, source: gid, target: pid, kind: 'purple',
        label: `复制 :${r.replica_port ?? 5071}` });
    }
    if (r.bfd_enabled) {
      out.push({ id: `bfd-${r.id}`, source: gid, target: pid, kind: 'info',
        label: `BFD ${r.bfd_tx_interval ?? 200}ms` });
    }
  }
  return out;
});
</script>
