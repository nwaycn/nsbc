<template>
  <CrudTable
    :entity="entity"
    path="/time-groups"
    :columns="columns"
    :form-schema="formSchema"
  />
</template>

<script setup>
import { computed } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import { t } from '@/stores/i18n.js';

// 旧版：app.component('time-groups', crudTable({...}, '/time-groups', columns, formSchema))
const entity = computed(() => ({
  label: t('Time groups'),
  icon: 'fa-solid fa-clock',
}));

const columns = computed(() => [
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'enabled', label: t('Status'), type: 'bool' },
  { key: 'fallback_to', label: t('Fall back to'), type: 'text' },
  { key: 'description', label: t('Notes'), type: 'text' },
]);

const formSchema = computed(() => [
  // TimeGroupCreate 有 name，TimeGroupUpdate 没有（web/src/db/mod.rs:7183 / 7197），
  // 两者都 deny_unknown_fields ⇒ 编辑时带着 name 必然 422。
  { key: 'name', label: t('Name'), type: 'text', omitOnUpdate: true },
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true },
  { key: 'time_ranges', label: t('Time ranges'), type: 'json', editor: 'time-ranges',
    default: '[{"days":"1-5","from":"09:00","to":"18:00"}]' },
  { key: 'fallback_to', label: t('Fallback target'), type: 'text' },
  { key: 'description', label: t('Notes'), type: 'textarea' },
]);
</script>
