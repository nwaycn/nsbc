<template>
  <CrudTable
    :entity="entity"
    path="/balances"
    :columns="columns"
    :form-schema="formSchema"
  />
</template>

<script setup>
import { computed } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import { t } from '@/stores/i18n.js';

// 旧版：web/static/js/pages-live.js:864 app.component('balances-live', crudTable(...))
const entity = computed(() => ({
  label: t('Account Balance'),
  icon: 'fa-solid fa-wallet',
}));

const columns = computed(() => [
  { key: 'account_key', label: t('Account Key'), type: 'text' },
  { key: 'balance_uc', label: t('Balance (µ)'), type: 'text' },
  { key: 'credit_limit_uc', label: t('Credit limit (µ)'), type: 'text' },
  { key: 'description', label: t('Description'), type: 'text' },
]);

const formSchema = computed(() => [
  { key: 'account_key', label: t('Account Key'), type: 'text', required: true,
    help: t('Unique account identifier (e.g. tenant-001)') },
  { key: 'balance_uc', label: t('Opening balance (µ)'), type: 'number', default: 0,
    help: t('Initial credit in micro-units (1e-6 CNY)') },
  { key: 'credit_limit_uc', label: t('Credit limit (µ)'), type: 'number', default: 0 },
  { key: 'description', label: t('Description'), type: 'textarea' },
]);
</script>
