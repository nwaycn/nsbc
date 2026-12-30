<template>
  <div class="space-y-3">
    <HaTopology :rows="rows" />
    <CrudTable
      :entity="entity"
      path="/ha-groups"
      :columns="columns"
      :form-schema="formSchema"
      @loaded="onLoaded"
    />
  </div>
</template>

<script setup>
import { computed, ref } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import HaTopology from '@/components/flow/HaTopology.vue';
import { t } from '@/stores/i18n.js';

// 旧版：web/static/js/pages-crud.js:1532 app.component('ha-groups', crudTable(...))
// 字段 1:1 对齐 docs/ha-guide.md 的 yaml 配置模型（双机主备 Active-Standby）
const entity = computed(() => ({
  label: t('HA Groups'),
  icon: 'fa-solid fa-server',
}));

// 画布数据来自 CrudTable 的 loaded 事件（翻页/搜索后同步刷新）
const rows = ref([]);
function onLoaded({ items }) {
  rows.value = items || [];
}

const columns = computed(() => [
  { key: 'name', label: t('Group name'), type: 'text' },
  { key: 'enabled', label: t('Enabled'), type: 'bool' },
  { key: 'peer', label: t('Peer address'), type: 'text' },
  { key: 'priority', label: t('Priority'), type: 'text' },
  { key: 'state', label: t('Current role'), type: 'text' },
]);

const formSchema = computed(() => [
  // HaGroupCreate 有 name，HaGroupUpdate 没有（web/src/db/mod.rs:7058 / 7116），
  // 两者都 deny_unknown_fields ⇒ 编辑时带着 name 必然 422。
  { key: 'name', label: t('Group name'), type: 'text', default: '', omitOnUpdate: true,
    section: t('Basics') },
  { key: 'enabled', label: t('Enable HA'), type: 'bool', default: false,
    help: t('Master switch of the HA module; when off, nsbcd runs in solo-active mode'), section: t('Basics') },

  // ---- 核心仲裁 ----
  { key: 'peer', label: t('Peer address (peer)'), type: 'text', default: '',
    help: t('Heartbeat address IP:port of the peer nsbcd (e.g. 10.0.0.81:5070); leave empty to enable UDP broadcast auto discovery'),
    section: t('Heartbeat & arbitration') },
  { key: 'heartbeat_ms', label: t('Heartbeat interval (ms)'), type: 'number', default: 500, half: true,
    help: t('Default 500ms; arbitration period = heartbeat_ms / 4 = 125ms; range [50, 10000]'), section: t('Heartbeat & arbitration') },
  { key: 'failover_ms', label: t('Failover window (ms)'), type: 'number', default: 3000, half: true,
    help: t('The peer must stay invisible for this long before promoting; heartbeat_ms × 6 is recommended; range [100, 60000]'), section: t('Heartbeat & arbitration') },
  { key: 'priority', label: t('Arbitration priority'), type: 'number', default: 100, half: true,
    help: t('Higher wins ACTIVE; equal values are tie-broken by hostname; keep the primary higher to avoid ambiguity'), section: t('Heartbeat & arbitration') },

  // ---- 健康门阈值（可覆盖默认）----
  { key: 'evlag_warn_ms', label: t('Event loop lag warning (ms)'), type: 'number', default: 200, half: true,
    help: t('Event loop lag warning threshold; default 200'), section: t('Health gate') },
  { key: 'evlag_fail_ms', label: t('Event loop lag failure (ms)'), type: 'number', default: 1000, half: true,
    help: t('Above this value → health gate UNHEALTHY → yields to STANDBY'), section: t('Health gate') },
  { key: 'cpu_warn_pct', label: t('CPU warning (%)'), type: 'number', default: 80, half: true,
    help: t('CPU usage warning threshold; default 80'), section: t('Health gate') },
  { key: 'cpu_fail_pct', label: t('CPU failure (%)'), type: 'number', default: 95, half: true,
    help: t('CPU usage ≥ this value → health gate UNHEALTHY → yields to STANDBY'), section: t('Health gate') },

  // ---- 状态复制 (replica) ----
  { key: 'replica_enabled', label: t('Enable state replication (replica)'), type: 'bool', default: false,
    help: t('Master switch for primary→standby registration/dialog TCP push; peer must be set as well'), section: t('State replication') },
  { key: 'replica_port', label: t('Replication TCP port'), type: 'number', default: 5071, half: true,
    help: t('The primary listens and the standby connects; separate from the UDP heartbeat on 5070'), section: t('State replication') },
  { key: 'replica_ring_cap', label: t('Ring buffer capacity (entries)'), type: 'number', default: 8192, half: true,
    help: t('Standby ACK lags a full ring → primary returns NOSPC → a full snapshot is triggered'), section: t('State replication') },
  { key: 'replica_payload_max', label: t('Max payload per entry (bytes)'), type: 'number', default: 4096, half: true,
    help: t('A single REPL_REG/REPL_DIALOG above this size is fragmented or switched to FULL'), section: t('State replication') },
  { key: 'replica_lag_warn', label: t('Replication lag warning (entries)'), type: 'number', default: 10000, half: true,
    help: t('Standby applied_seq lags primary pub_seq by more than this → health gate DEGRADED'), section: t('State replication') },
  { key: 'replica_full_resync_interval', label: t('Full snapshot interval (s)'), type: 'number', default: 0, half: true,
    help: t('0 = off; 3600 is recommended in production (one full sync per hour prevents gap accumulation)'), section: t('State replication') },

  // ---- BFD 亚秒探测 ----
  { key: 'bfd_enabled', label: t('Enable BFD sub-second probing'), type: 'bool', default: false,
    help: t('RFC 5881; the heartbeat thread also sends BFD Control packets; lower failover_ms accordingly'), section: t('BFD sub-second probing') },
  { key: 'bfd_local_disc', label: t('Local Discriminator'), type: 'number', default: 1, half: true,
    help: t('1–2^24-1, must differ on both sides'), section: t('BFD sub-second probing') },
  { key: 'bfd_tx_interval', label: t('Transmit interval (ms)'), type: 'number', default: 200, half: true,
    help: t('desired_min_tx_interval; 100–500 is recommended'), section: t('BFD sub-second probing') },
  { key: 'bfd_rx_interval', label: t('Expected peer transmit interval (ms)'), type: 'number', default: 200, half: true,
    help: 'required_min_rx_interval', section: t('BFD sub-second probing') },
  { key: 'bfd_detect_mult', label: t('Detection multiplier'), type: 'number', default: 3, half: true,
    help: t('detect_multiplier; the classic rule is interval × 3 = failover time'), section: t('BFD sub-second probing') },

  // ---- Hitless Upgrade ----
  { key: 'hitless_enabled', label: t('Enable hitless upgrade'), type: 'bool', default: false,
    help: t('FREEZE→DRAIN→FULL push→yield seamless switch; does not use SHM shared memory'), section: t('Hitless upgrade') },
  { key: 'hitless_shm_prefix', label: t('SHM segment name prefix'), type: 'text', default: 'nsbc_ha_', half: true,
    help: t('Actual segment name = prefix + hostname; multiple nodes do not interfere'), section: t('Hitless upgrade') },
  { key: 'hitless_freeze_ms', label: t('Freeze window (ms)'), type: 'number', default: 1000, half: true,
    help: t('The old process freezes input before stop and waits for the new process to be ready'), section: t('Hitless upgrade') },
  { key: 'hitless_timeout_ms', label: t('Upgrade timeout (ms)'), type: 'number', default: 10000, half: true,
    help: t('If the new process is not up within the freeze window, the hitless upgrade is abandoned and the old process is restarted'), section: t('Hitless upgrade') },

  { key: 'description', label: t('Notes'), type: 'textarea', default: '', section: t('Other') },
]);
</script>
