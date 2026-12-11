<template>
  <LivePanel
    :title="t('Codec Registry')"
    icon="fa-solid fa-code"
    :columns="columns"
    api-path="/codecs"
    :refresh-ms="10000"
  />
</template>

<script setup>
import { computed } from 'vue';
import LivePanel from '@/components/LivePanel.vue';
import { t } from '@/stores/i18n.js';

// 旧版：web/static/js/pages-live.js:1234 app.component('codecs-live', livePanel(...))
// 只读面板：编码器由 Core 自行注册。
const columns = computed(() => [
  { key: 'name', label: t('Codec Name') },
  { key: 'pt', label: t('PT') },
  { key: 'sample_rate', label: t('Sample Rate') },
  { key: 'impl_module', label: t('Impl Module') },
  { key: 'fmtp_default', label: t('FMTP Default') },
  { key: 'media_type', label: t('Media Type') },
]);
</script>
