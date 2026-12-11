<template>
  <CrudTable
    :entity="entity"
    path="/extensions"
    :columns="columns"
    :form-schema="formSchema"
    :async-loaders="asyncLoaders"
  />
</template>

<script setup>
import { computed } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

// 旧版：app.component('extensions', crudTable({...}, '/extensions', columns, formSchema, asyncLoaders))
const entity = computed(() => ({
  label: t('Extension'),
  icon: 'fa-solid fa-phone',
}));

const columns = computed(() => [
  { key: 'tenant_id', label: t('Tenant ID'), type: 'text' },
  { key: 'extension', label: t('Extension'), type: 'text' },
  { key: 'ext_type', label: t('Type'), type: 'text' },
  { key: 'enabled', label: t('Status'), type: 'bool' },
]);

// full_name 是幽灵字段：后端 Extension / ExtensionCreate / ExtensionUpdate（web/src/db/mod.rs:5678-5767）
// 都没有它，而两个 DTO 都带 deny_unknown_fields ⇒ 带着它新建/编辑必然 422，列表里也恒为 '-'。
// 已从表单与列里删掉；要支持「全名」需先在 DB 与三个结构体里加列。
const formSchema = computed(() => [
  { key: 'tenant_id', label: t('Tenant'), type: 'async-select',
    help: t('Owner tenant (list auto-filtered by current tenant)') },
  { key: 'extension', label: t('Extension'), type: 'text' },
  { key: 'ext_type', label: t('Type'), type: 'select',
    options: [{ value: 'internal', label: t('Internal Extension (SIP Register)') },
              { value: 'external', label: t('External Extension (outbound via trunk)') }],
    default: 'internal', help: t('Required for external') },
  { key: 'password', label: t('Password'), type: 'password', help: t('Leave empty if external extension does not register') },
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true },
  { key: 'description', label: t('Notes'), type: 'textarea' },
  // 外部ExtensionConfig（ext_type=external 时有效）
  { key: 'external_number', label: t('External Number (E.164, e.g. +8613800138000)'), type: 'text',
    placeholder: t('+8613800138000'), help: t('Real outbound number') },
  { key: 'trunk_name', label: t('Outbound Trunk'), type: 'text',
    placeholder: t('Carrier IMS'), help: t('Which trunk to use for outbound calls (the name shown in trunk management)') },
  { key: 'display_number', label: t('Caller display number (Caller ID)'), type: 'text',
    placeholder: t('+861012345678'), help: t('Incoming number the peer sees (empty = use the trunk default)') },
]);

// asyncLoaders：动态下拉数据源
const asyncLoaders = {
  tenant_id: async () => {
    try {
      const r = await API.get('/tenants?limit=500&offset=0');
      const opts = (r.items || []).map(x => ({ value: x.id, label: x.tenant_name + (x.enabled ? '' : t(' (Disable)')) }));
      if (!opts.length) console.warn('[tenant_id async-loader] /tenants 返回空列表——检查 DB 是否有DefaultTenant');
      return opts;
    } catch (e) {
      console.error('[tenant_id async-loader] /tenants 加载失败:', e.message || e);
      return [];
    }
  },
};
</script>
