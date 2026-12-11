<template>
  <CrudTable
    :entity="entity"
    path="/gateways"
    :columns="columns"
    :form-schema="formSchema"
  />
</template>

<script setup>
import { computed } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import { t } from '@/stores/i18n.js';

// 旧版：app.component('gateways', crudTable({...}, '/gateways', columns, formSchema))
const entity = computed(() => ({
  label: t('Gateway'),
  icon: 'fa-solid fa-tower-broadcast',
}));

const columns = computed(() => [
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'enabled', label: t('Status'), type: 'bool' },
  { key: 'description', label: t('Notes'), type: 'text' },
]);

const formSchema = computed(() => [
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true },
  { key: 'description', label: t('Notes'), type: 'textarea' },
]);
</script>
