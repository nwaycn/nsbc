<template>
  <CrudTable
    :entity="entity"
    path="/tenants"
    :columns="columns"
    :form-schema="formSchema"
  />
</template>

<script setup>
import { computed } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import { t } from '@/stores/i18n.js';

// 旧版：app.component('tenants', crudTable({...}, '/tenants', columns, formSchema))
const entity = computed(() => ({
  label: t('Tenant（SIP Realm）'),
  icon: 'fa-solid fa-building',
}));

const columns = computed(() => [
  { key: 'id', label: t('ID'), type: 'text' },
  { key: 'tenant_name', label: t('SIP Realm'), type: 'text' },
  { key: 'enabled', label: t('Status'), type: 'bool' },
]);

const formSchema = computed(() => [
  { key: 'tenant_name', label: t('SIP Realm (Tenant name)'), type: 'text',
    help: t('SIP auth realm / tenant unique id, default nsbc.local. The From domain of an incoming INVITE or the realm of an extension registration must match this value, e.g. "nsbc.local", "acme.com"') },
  // TenantCreate.enabled 是 i64（web/src/db/mod.rs:10112），传 JSON 布尔会被 serde 拒成 422；
  // TenantUpdate.enabled 是 Option<bool>，编辑侧仍传布尔。
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true, intOnCreate: true },
  { key: 'description', label: t('Notes'), type: 'textarea' },
  { key: 'match_domain', label: t('Incoming call From domain match'), type: 'text',
    placeholder: t('acme.com'), help: t('Incoming call From domain matches → tenant (optional; empty = match by tenant_name/realm only)') },
  { key: 'match_did_prefix', label: t('Incoming call DID Number Prefix'), type: 'text',
    placeholder: t('+86101234'), help: t('Incoming callNumber starts with this prefix → tenant (optional)') },
  { key: 'match_trunk', label: t('Incoming callTrunk Name match'), type: 'text',
    placeholder: t('Carrier A'), help: t('Incoming callCalls using this trunk → tenant (optional)') },
]);
</script>
