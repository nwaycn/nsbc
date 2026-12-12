<template>
  <CrudTable
    :entity="entity"
    path="/routes"
    :columns="columns"
    :form-schema="formSchema"
  />
</template>

<script setup>
import { computed } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import { t } from '@/stores/i18n.js';

// 旧版：app.component('route-groups', crudTable({...}, '/routes', columns, formSchema))
// —— web/static/js/pages-crud.js:193
//
// 这张页在旧 UI 里【不在侧栏菜单里】（菜单 28 项与 ui2 一致），
// 但 index.html:753 有 <route-groups v-else-if="route === '/routes'">，
// 即旧 UI 输入 #/routes 就能打开。ui2 补上同名路由保持行为等价，
// 同样不进菜单。
const entity = computed(() => ({
  label: '路由组',            // 旧版硬编码中文（未走 t()），照搬
  icon: 'fa-solid fa-route',
}));

// 列
const columns = computed(() => [
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'strategy', label: '策略', type: 'text' },   // 旧版硬编码中文，照搬
  { key: 'enabled', label: t('Status'), type: 'bool' },
]);

// 表单
const formSchema = computed(() => [
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'strategy', label: t('Routing strategy'), type: 'select', options: [   // 与旧版同键（词典两边都有）
    { value: 'priority', label: t('priority (primary/backup first)') },
    { value: 'weight', label: t('weight (weighted hash)') },
    { value: 'least_busy', label: t('least_busy (least busy first)') },
    { value: 'ring', label: t('ring (round robin)') },
  ], default: 'priority' },
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true },
  { key: 'description', label: t('Notes'), type: 'textarea' },
]);
</script>
