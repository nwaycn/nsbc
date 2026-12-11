<template>
  <div>
    <div class="ui-page-head">
      <h2 class="ui-page-title">{{ t('🔔 Webhook callback management') }}</h2>
      <div>
        <el-button @click="load" :loading="loading">{{ t('🔄 Refresh') }}</el-button>
        <el-button type="primary" @click="showCreate">{{ t('+ Register webhook') }}</el-button>
      </div>
    </div>

    <el-alert v-if="!rows.length" type="info" :closable="false" style="margin-bottom:16px">
      {{ t('The webhook dispatcher asynchronously POSTs events to your URL from inside nsbc-web (P1 implementation).') }}
      {{ t('You can register the URL now; it becomes effective as soon as the dispatcher is ready.') }}
    </el-alert>

    <el-table :data="rows" v-loading="loading" stripe style="width:100%">
      <el-table-column prop="id" :label="t('ID')" width="70"/>
      <el-table-column prop="url" :label="t('Callback URL')" min-width="280"/>
      <el-table-column prop="events_filter" :label="t('Event filter')" min-width="200"/>
      <el-table-column :label="t('Status')" width="90">
        <template #default="{ row }">
          <el-tag v-if="row.active" type="success" size="small">{{ t('Enable') }}</el-tag>
          <el-tag v-else type="info" size="small">{{ t('Disable') }}</el-tag>
        </template>
      </el-table-column>
      <el-table-column prop="last_ok_at" :label="t('Last success')" width="170">
        <template #default="{ row }">{{ row.last_ok_at || '—' }}</template>
      </el-table-column>
      <el-table-column prop="fail_count" :label="t('Fail count')" width="100"/>
      <el-table-column :label="t('Action')" width="120">
        <template #default="{ row }">
          <el-button size="small" type="danger" @click="remove(row)">{{ t('Delete') }}</el-button>
        </template>
      </el-table-column>
    </el-table>

    <el-dialog v-model="formVisible" :title="t('Register webhook')" width="480px">
      <el-form tag="div" :model="form" label-width="100px">
        <el-form-item :label="t('Callback URL')">
          <el-input v-model="form.url" placeholder="https://your-cc.example.com/api/nsbc-events"
            type="textarea" :rows="2"/>
          <div class="text-xs text-gray-500 mt-1">
            {{ t('Must be http:// or https://; HTTPS is recommended') }}
          </div>
        </el-form-item>
        <el-form-item :label="t('Event filter')">
          <el-input v-model="form.events_filter"
            placeholder="CALL_INCOMING,CALL_ANSWERED,CALL_END,CDR"/>
          <div class="text-xs text-gray-500 mt-1">
            {{ t('Comma separated. Optional: CALL_INCOMING / CALL_ANSWERED / CALL_END / CDR / ALL') }}
          </div>
        </el-form-item>
      </el-form>
      <template #footer>
        <el-button @click="formVisible = false">{{ t('Cancel') }}</el-button>
        <el-button type="primary" @click="create">{{ t('Register') }}</el-button>
      </template>
    </el-dialog>
  </div>
</template>

<script setup>
// Webhook 回调管理 1:1 复刻自旧版 web/static/js/pages-ext.js（ext-webhooks）
import { ref, reactive, onMounted } from 'vue';
import { ElMessage, ElMessageBox } from 'element-plus';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const loading = ref(false);
const rows = ref([]);
const formVisible = ref(false);
const form = reactive({ url: '', events_filter: 'CALL_INCOMING,CALL_ANSWERED,CALL_END' });

async function load() {
  loading.value = true;
  try {
    const res = await API.get('/webhooks');
    rows.value = res || [];
  } catch (e) {
    ElMessage.error(e.message || t('Load failed'));
  } finally { loading.value = false; }
}

function showCreate() {
  form.url = '';
  form.events_filter = 'CALL_INCOMING,CALL_ANSWERED,CALL_END';
  formVisible.value = true;
}

async function create() {
  if (!form.url.startsWith('http://') && !form.url.startsWith('https://')) {
    ElMessage.warning(t('The URL must start with http(s)://')); return;
  }
  try {
    await API.post('/webhooks', { url: form.url, events_filter: form.events_filter });
    formVisible.value = false;
    ElMessage.success(t('Registered'));
    await load();
  } catch (e) {
    ElMessage.error(e.message || t('Register failed'));
  }
}

async function remove(row) {
  try {
    await ElMessageBox.confirm(t('Delete webhook "{url}"?').replace('{url}', row.url), t('Confirm'), { type: 'warning' });
    await API.del('/webhooks/' + row.id);
    ElMessage.success(t('Deleted'));
    await load();
  } catch (e) {
    if (e !== 'cancel') ElMessage.error(e.message || t('Operation failed'));
  }
}

onMounted(() => { load(); });
</script>
