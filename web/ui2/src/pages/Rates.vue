<template>
  <CrudTable
    :entity="entity"
    path="/rates"
    :columns="columns"
    :form-schema="formSchema"
  />
</template>

<script setup>
import { computed } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import { t } from '@/stores/i18n.js';

// 旧版：web/static/js/pages-live.js:833 app.component('rates-live', crudTable(...))
const entity = computed(() => ({
  label: t('Rate Table'),
  icon: 'fa-solid fa-coins',
}));

const columns = computed(() => [
  { key: 'prefix', label: t('Prefix'), type: 'text' },
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'price_per_min_uc', label: t('Rate/min (µ)'), type: 'text' },
  { key: 'connect_fee_uc', label: t('Connect fee (µ)'), type: 'text' },
  { key: 'bill_inc_s', label: t('Billing block (s)'), type: 'text' },
  { key: 'min_bill_s', label: t('Min bill (s)'), type: 'text' },
  { key: 'enabled', label: t('Enable'), type: 'bool' },
]);

const formSchema = computed(() => [
  { key: 'prefix', label: t('Prefix'), type: 'text',
    required: true, placeholder: 'e.g. 86, 8610, 44' },
  { key: 'name', label: t('Name'), type: 'text', default: '' },
  { key: 'price_per_min_uc', label: t('Rate/min (µ)'), type: 'number', default: 0,
    help: t('Micro-units per minute (1e-6 CNY)') },
  { key: 'connect_fee_uc', label: t('Connect fee (µ)'), type: 'number', default: 0 },
  { key: 'bill_inc_s', label: t('Billing block (s)'), type: 'select', default: 60,
    options: [
      { value: 30, label: t('Per 30 seconds') },
      { value: 60, label: t('Per minute (60s)') },
      { value: 180, label: t('Per 3 minutes') },
      { value: 300, label: t('Per 5 minutes') },
    ],
    help: t('Per-call billing granularity') },
  { key: 'min_bill_s', label: t('Min bill (s)'), type: 'number', default: 60,
    help: t('Minimum billing seconds per call (≥ bill_inc_s)') },
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true },
]);
</script>
