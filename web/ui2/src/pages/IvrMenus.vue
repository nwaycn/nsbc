<template>
  <CrudTable
    :entity="entity"
    path="/ivr-menus"
    :columns="columns"
    :form-schema="formSchema"
  />
</template>

<script setup>
import { computed } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import { t } from '@/stores/i18n.js';

// 旧版：app.component('ivr-menus', crudTable({...}, '/ivr-menus', columns, formSchema))
const entity = computed(() => ({
  label: 'IVR 菜单',
  icon: 'fa-solid fa-circle-question',
}));

const columns = computed(() => [
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'tenant_id', label: t('Tenant'), type: 'text' },
  { key: 'entry_node', label: t('Entry Node'), type: 'text' },
  { key: 'enabled', label: t('Status'), type: 'bool' },
]);

const formSchema = computed(() => [
  // IvrMenuCreate 有 name/tenant_id，IvrMenuUpdate 两个都没有（web/src/db/mod.rs:7296 / 7326），
  // 两者都 deny_unknown_fields ⇒ 编辑时带着它们必然 422。
  { key: 'name', label: t('Name'), type: 'text', omitOnUpdate: true },
  { key: 'tenant_id', label: t('Tenant'), type: 'number', default: 1, omitOnUpdate: true },
  { key: 'entry_node', label: t('Entry Node'), type: 'text', default: 'main' },
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true },
  { key: 'nodes_json', label: t('IVR Menu Tree'), type: 'json', editor: 'ivr-options',
    default: '[{"name":"main","prompt":"welcome.wav","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,"choices":[{"key":"1","act":"submenu","arg":"sales"},{"key":"2","act":"transfer","arg":"1000"},{"key":"*","act":"hangup","arg":""}],"timeout_action":{"act":"hangup","arg":""},"invalid_action":{"act":"play","arg":"invalid.wav"}}]' },
  { key: 'description', label: t('Notes'), type: 'textarea' },
]);
</script>
