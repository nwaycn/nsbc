<template>
  <div class="space-y-4">
    <CrudTable
      ref="crudRef"
      :entity="entity"
      path="/rate-plans"
      :columns="columns"
      :form-schema="formSchema"
    >
      <template #row-actions="{ row }">
        <el-button link type="primary" size="small" @click="openEntries(row)">{{ t('Detail') }}</el-button>
      </template>
    </CrudTable>

    <RatePlanEntriesDrawer v-model="drawerShow" :plan-id="planId" :plan-name="planName" />
  </div>
</template>

<script setup>
import { ref, computed } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import RatePlanEntriesDrawer from '@/components/RatePlanEntriesDrawer.vue';
import { t } from '@/stores/i18n.js';

const crudRef = ref(null);

const entity = computed(() => ({
  label: t('Rate plans'),
  icon: 'fa-solid fa-layer-group',
}));

const columns = computed(() => [
  { key: 'id', label: 'ID', type: 'text' },
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'description', label: t('Description'), type: 'text' },
  { key: 'enabled', label: t('Enabled'), type: 'bool' },
]);

const formSchema = computed(() => [
  // RatePlanUpdate 没有 tenant_id ⇒ 编辑态不提交
  { key: 'tenant_id', label: t('Tenant'), type: 'number', default: 1, omitOnUpdate: true, half: true },
  { key: 'enabled', label: t('Enabled'), type: 'bool', default: true, half: true },
  { key: 'name', label: t('Rate plan name'), type: 'text', required: true, placeholder: t('e.g. VIP A / International') },
  { key: 'description', label: t('Description'), type: 'textarea' },
]);

const drawerShow = ref(false);
const planId = ref(0);
const planName = ref('');

function openEntries(row) {
  planId.value = row.id;
  planName.value = row.name || '';
  drawerShow.value = true;
}
</script>
