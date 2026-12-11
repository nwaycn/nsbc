<template>
  <div>
    <div class="ui-page-head">
      <h2 class="ui-page-title">{{ t('🔑 API Key management') }}</h2>
      <div>
        <el-button @click="load" :loading="loading">{{ t('🔄 Refresh') }}</el-button>
        <el-button type="primary" @click="showCreate">{{ t('+ Create API Key') }}</el-button>
      </div>
    </div>

    <el-table :data="rows" v-loading="loading" stripe style="width:100%">
      <el-table-column prop="id" :label="t('ID')" width="70"/>
      <el-table-column prop="label" :label="t('Label')" min-width="160"/>
      <el-table-column prop="scope" :label="t('Scope')" width="110">
        <template #default="{ row }">
          <el-tag :type="scopeColor(row.scope)" size="small">{{ row.scope }}</el-tag>
        </template>
      </el-table-column>
      <el-table-column :label="t('Status')" width="90">
        <template #default="{ row }">
          <el-tag v-if="row.active" type="success" size="small">{{ t('Valid') }}</el-tag>
          <el-tag v-else type="info" size="small">{{ t('Revoked') }}</el-tag>
        </template>
      </el-table-column>
      <el-table-column prop="created_at" :label="t('Created at')" width="170"/>
      <el-table-column prop="last_used_at" :label="t('Last used')" width="170">
        <template #default="{ row }">{{ row.last_used_at || '—' }}</template>
      </el-table-column>
      <el-table-column :label="t('Action')" width="200">
        <template #default="{ row }">
          <el-button v-if="row.active" size="small" type="warning"
            @click="revoke(row)">{{ t('Revoke') }}</el-button>
          <el-button size="small" type="danger" @click="remove(row)">{{ t('Delete') }}</el-button>
        </template>
      </el-table-column>
    </el-table>

    <!-- 创建表单 -->
    <el-dialog v-model="formVisible" :title="t('Create a new API Key')" width="440px">
      <el-form tag="div" :model="form" label-width="80px">
        <el-form-item :label="t('Label')">
          <el-input v-model="form.label" :placeholder="t('e.g. Acme Call Center CRM')" maxlength="128"/>
        </el-form-item>
        <el-form-item :label="t('Scope')">
          <el-select v-model="form.scope" style="width:100%">
            <el-option value="readonly" :label="t('🔍 readonly — only the GET monitoring endpoints are allowed')"/>
            <el-option value="readwrite" :label="t('📞 readwrite — the control endpoints (originate/hangup) and SSE events are allowed')"/>
            <el-option value="admin" :label="t('👑 admin — all permissions (including API key management)')"/>
          </el-select>
        </el-form-item>
      </el-form>
      <template #footer>
        <el-button @click="formVisible = false">{{ t('Cancel') }}</el-button>
        <el-button type="primary" @click="create">{{ t('Create and show the key') }}</el-button>
      </template>
    </el-dialog>

    <!-- 一次性显示 Key -->
    <el-dialog v-model="createdVisible" :title="t('🔑 API Key created')" width="560px"
      :close-on-click-modal="false">
      <el-alert type="warning" :closable="false" show-icon style="margin-bottom:12px">
        <b>{{ t('⚠️ This is the only time the API key is shown!') }}</b><br/>
        {{ t('The database only stores a SHA-256 hash, so you cannot view this value again.') }}<br/>
        {{ t('Copy it to a secure password manager right away.') }}
      </el-alert>
      <div style="font-family:monospace;background:#f4f4f5;padding:12px;border-radius:6px;
                  word-break:break-all;border:1px solid #e4e4e7">
        {{ createdData?.raw_key }}
      </div>
      <div style="margin-top:16px;color:#71717a">
        {{ t('ID') }}: <b>{{ createdData?.id }}</b> &nbsp;|&nbsp;
        {{ t('Scope') }}: <b>{{ createdData?.scope }}</b> &nbsp;|&nbsp;
        {{ t('Label') }}: <b>{{ createdData?.label }}</b>
      </div>
      <template #footer>
        <el-button type="primary" @click="createdVisible = false">{{ t('I have saved it, close') }}</el-button>
      </template>
    </el-dialog>
  </div>
</template>

<script setup>
// API Key 管理 1:1 复刻自旧版 web/static/js/pages-ext.js（ext-keys + ext-key-created-dialog）
import { ref, reactive, onMounted } from 'vue';
import { ElMessage, ElMessageBox } from 'element-plus';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const loading = ref(false);
const rows = ref([]);
const formVisible = ref(false);
const form = reactive({ label: '', scope: 'readwrite' });
const createdVisible = ref(false);
const createdData = ref(null);

function scopeColor(s) {
  return { readonly: 'info', readwrite: 'primary', admin: 'danger' }[s] || '';
}

async function load() {
  loading.value = true;
  try {
    const res = await API.get('/ext-keys');
    rows.value = res || [];
  } catch (e) {
    ElMessage.error(e.message || t('Load failed'));
  } finally {
    loading.value = false;
  }
}

function showCreate() {
  form.label = '';
  form.scope = 'readwrite';
  formVisible.value = true;
}

async function create() {
  if (!form.label.trim()) {
    ElMessage.warning(t('Please enter a label')); return;
  }
  try {
    const res = await API.post('/ext-keys', { label: form.label, scope: form.scope });
    formVisible.value = false;
    createdData.value = res;
    createdVisible.value = true;
    await load();
  } catch (e) {
    ElMessage.error(e.message || t('Create failed'));
  }
}

async function revoke(row) {
  try {
    await ElMessageBox.confirm(
      t('Revoke "{label}" (id={id})? It takes effect immediately and cannot be undone.')
        .replace('{label}', row.label).replace('{id}', row.id),
      t('Confirm revoke'),
      { type: 'warning' }
    );
    await API.post('/ext-keys/' + row.id + '/revoke');
    ElMessage.success(t('Revoked'));
    await load();
  } catch (e) {
    if (e !== 'cancel') ElMessage.error(e.message || t('Operation failed'));
  }
}

async function remove(row) {
  try {
    await ElMessageBox.confirm(
      t('Permanently delete "{label}" (id={id})? This cannot be undone.')
        .replace('{label}', row.label).replace('{id}', row.id),
      t('Confirm delete'),
      { type: 'warning' }
    );
    await API.del('/ext-keys/' + row.id);
    ElMessage.success(t('Deleted'));
    await load();
  } catch (e) {
    if (e !== 'cancel') ElMessage.error(e.message || t('Operation failed'));
  }
}

onMounted(() => { load(); });
</script>
