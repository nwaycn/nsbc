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
  // 适用方向：呼入 / 呼出 / 双向
  { key: 'direction', label: '适用方向', type: 'text',
    format: (v) => (Number(v) === 1 ? '呼出' : Number(v) === 2 ? '呼入' : '呼入+呼出') },
  // 计费权威字段：每周期单价（bill_inc_s 秒）
  { key: 'unit_price_uc', label: t('Price per block (µ)'), type: 'text' },
  { key: 'price_per_min_uc', label: t('Rate/min (µ)'), type: 'text' },
  { key: 'bill_inc_s', label: t('Billing block (s)'), type: 'text' },
  { key: 'min_bill_s', label: t('Min bill (s)'), type: 'text' },
  { key: 'enabled', label: t('Enable'), type: 'bool' },
]);

const formSchema = computed(() => [
  { key: 'prefix', label: t('Prefix'), type: 'text',
    required: true, placeholder: 'e.g. 86, 8610, 44' },
  { key: 'name', label: t('Name'), type: 'text', default: '' },
  // 决定这条费率对哪种呼叫生效：呼入（入中继）/ 呼出（分机发起）
  { key: 'direction', label: '适用方向', type: 'select', default: 0,
    options: [
      { value: 0, label: '呼入 + 呼出（通用）' },
      { value: 1, label: '仅呼出（分机发起）' },
      { value: 2, label: '仅呼入（入中继）' },
    ],
    help: '同一前缀可分别配置呼入价与呼出价：建两条同前缀、不同方向的记录即可' },
  // P0 口径：charge = ceil(billsec / billing_unit) × unit_price_uc（全程无除法）
  { key: 'unit_price_uc', label: t('Price per block (µ)'), type: 'number', default: 0,
    help: t('Charged per billing block: charge = blocks × this price (1e-6 CNY)') },
  { key: 'price_per_min_uc', label: t('Rate/min (µ)'), type: 'number', default: 0,
    help: t('Display only — billing uses price per block') },
  { key: 'connect_fee_uc', label: t('Connect fee (µ)'), type: 'number', default: 0 },
  { key: 'bill_inc_s', label: t('Billing block (s)'), type: 'select', default: 60,
    options: [
      { value: 6, label: t('Per 6 seconds') },
      { value: 60, label: t('Per minute (60s)') },
    ],
    help: t('Per-call billing granularity (6 or 60 seconds)') },
  { key: 'min_bill_s', label: t('Min bill (s)'), type: 'number', default: 0,
    help: t('0 = no minimum (charged by actual blocks)') },
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true },
]);
</script>
