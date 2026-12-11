<template>
  <LivePanel
    :title="t('Live channels')"
    icon="fa-solid fa-phone-volume"
    :columns="columns"
    api-path="/channels"
    :refresh-ms="5000"
    sort-by="start_ms"
    sort-dir="desc"
    :page-size="10"
    :action-col="actionCol"
  />
</template>

<script setup>
import { computed } from 'vue';
import LivePanel from '@/components/LivePanel.vue';
import { t } from '@/stores/i18n.js';
import { fmtTime, fmtClock, fmtDuration, fmtMos, fmtLoss, stateBadge } from '@/utils/formatters.js';

// 旧版：web/static/js/pages-live.js:239 app.component('channels-live', livePanel(...))
const columns = computed(() => [
  { key: 'a_call_id', label: t('A-Leg Call-ID') },
  { key: 'a_state', label: t('A-State'), fmt: stateBadge },
  { key: 'b_call_id', label: t('B-Leg Call-ID') },
  { key: 'b_state', label: t('B-State'), fmt: stateBadge },
  { key: 'caller', label: t('Caller') },
  { key: 'callee', label: t('Callee') },
  { key: 'start_ms', label: t('Start time'), fmt: fmtTime },
  { key: 'answer_ms', label: t('Answer time'), fmt: fmtClock },
  { key: 'duration_ms', label: t('Duration'), fmt: fmtDuration },
  { key: 'codec_a', label: t('A-Codec') },
  { key: 'codec_b', label: t('B-Codec') },
  { key: 'from_ip', label: t('Source IP') },
  { key: 'a_peer_ip', label: t('A-RTP') },
  { key: 'b_peer_ip', label: t('B-RTP') },
  { key: 'mos_x1000', label: t('MOS'), fmt: fmtMos },
  { key: 'rtp_loss_pct', label: t('Packet loss'), fmt: fmtLoss },
  { key: 'rtp_jitter_ms', label: t('Jitter (ms)') },
]);

// 操作列：Call-ID 只以 percent-encode 形式出现在 data 属性里，绝不作为内联 HTML/JS。
const actionCol = computed(() => (row) => {
  const callId = row.a_call_id || row.b_call_id || '';
  if (!callId) return '';
  const id = encodeURIComponent(callId);
  return [
    `<button data-act="hangup" data-call-id="${id}" class="px-2 py-1 text-xs text-red-600 border border-red-300 rounded hover:bg-red-50 hover:text-red-800"><i class="fa-solid fa-phone-slash"></i> ${t('Hang up')}</button>`,
    `<button data-act="snapshot" data-call-id="${id}" class="px-2 py-1 text-xs text-blue-600 border border-blue-300 rounded hover:bg-blue-50 hover:text-blue-800"><i class="fa-solid fa-camera"></i> ${t('Snapshot')}</button>`,
    `<button data-act="play" data-call-id="${id}" class="px-2 py-1 text-xs text-green-600 border border-green-300 rounded hover:bg-green-50 hover:text-green-800"><i class="fa-solid fa-play"></i> ${t('Play')}</button>`,
    `<button data-act="stop" data-call-id="${id}" class="px-2 py-1 text-xs text-amber-600 border border-amber-300 rounded hover:bg-amber-50 hover:text-amber-800"><i class="fa-solid fa-stop"></i> ${t('Stop')}</button>`,
    `<button data-act="status" data-call-id="${id}" class="px-2 py-1 text-xs text-slate-600 border border-slate-300 rounded hover:bg-slate-50 hover:text-slate-800"><i class="fa-solid fa-circle-info"></i> ${t('Status')}</button>`,
  ].join(' ');
});
</script>
