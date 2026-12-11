<template>
  <CrudTable
    :entity="entity"
    path="/queues"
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

// 旧版：app.component('queues', crudTable({...}, '/queues', columns, formSchema, asyncLoaders))
const entity = computed(() => ({
  label: t('Extension queues'),
  icon: 'fa-solid fa-people-group',
}));

const columns = computed(() => [
  { key: 'tenant_id', label: t('Tenant ID'), type: 'text' },
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'enabled', label: t('Status'), type: 'bool' },
  { key: 'ring_strategy', label: '策略', type: 'text' },
  { key: 'max_wait_sec', label: '最大等待', type: 'text' },
  { key: 'moh_sound', label: t('Hold tone'), type: 'text' },
]);

const formSchema = computed(() => [
  { key: 'tenant_id', label: t('Tenant'), type: 'async-select',
    help: t('Owner tenant (list auto-filtered by current tenant)') },
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true },
  { key: 'ring_strategy', label: t('Ringing strategy'), type: 'select', options: [
    { value: 'ringall', label: t('ringall (ring all)') },
    { value: 'leastrecent', label: t('leastrecent (least recently idle)') },
    { value: 'roundrobin', label: t('roundrobin (round robin)') },
    { value: 'fewestcalls', label: t('fewestcalls (fewest calls)') },
  ], default: 'ringall' },
  { key: 'max_wait_sec', label: t('Max wait (s)'), type: 'number', default: 600 },
  { key: 'wrap_time_s', label: t('After-call work (s)'), type: 'number', default: 30 },
  { key: 'require_skill', label: t('Required skills'), type: 'text', default: '',
    help: t('Empty = no skill filter; an agent needs the skill to be offered the call') },
  { key: 'overflow', label: t('Overflow target'), type: 'text', default: '',
    help: t('Where the call goes after the wait times out, e.g. queue:sales2 / ivr:main / voicemail') },
  { key: 'moh_sound', label: t('Hold music'), type: 'text', default: 'default' },
  { key: 'members_json', label: '队列成员', type: 'json', editor: 'queue-members',
    default: '[{"extension":"2000","weight":10,"enabled":true}]' },
  { key: 'description', label: t('Notes'), type: 'textarea' },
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
