<template>
  <div class="crud-page">
    <div class="ui-page-head">
      <h2 class="ui-page-title">{{ t('Config Hot-Editor') }}</h2>
      <div class="header-actions">
        <el-button size="small" @click="load">
          <i class="fas fa-sync-alt"></i> {{ t('Refresh') }}
        </el-button>
      </div>
    </div>

    <!-- Listen addresses (core bind points, read-only) -->
    <div class="mb-4 p-3 bg-gray-50 rounded border border-gray-200" v-if="listens.length">
      <div class="text-xs text-gray-500 mb-1">
        <i class="fas fa-network-wired mr-1"></i>{{ t('Core Listen Addresses') }}
      </div>
      <div v-for="l in listens" :key="l" class="text-xs font-mono text-gray-700">{{ l }}</div>
    </div>

    <el-table :data="items" v-loading="loading" style="width:100%" :height="'calc(100vh - 260px)'">
      <el-table-column prop="key" :label="t('Key')" width="280" fixed />
      <el-table-column :label="t('Effective Value')" min-width="300">
        <template #default="{ row }">
          <span v-if="row.secret" class="text-gray-400 italic">
            <i class="fas fa-lock mr-1"></i>{{ row.value || '****' }}
          </span>
          <span v-else class="font-mono break-all text-sm">{{ row.value ?? t('(unset)') }}</span>
        </template>
      </el-table-column>
      <el-table-column :label="t('Layer')" width="120">
        <template #default="{ row }">{{ row.layer || '-' }}</template>
      </el-table-column>
      <el-table-column :label="t('Action')" width="140" fixed="right">
        <template #default="{ row }">
          <el-button
            size="small"
            :disabled="row.secret"
            @click="openEdit(row)"
          >
            <i class="fas fa-edit mr-1"></i>{{ t('Edit') }}
          </el-button>
        </template>
      </el-table-column>
    </el-table>

    <!-- Edit Dialog -->
    <el-dialog
      v-model="dialogVisible"
      :title="t('Hot-Set Config')"
      width="520px"
    >
      <el-form tag="div" label-width="120px">
        <el-form-item :label="t('Key')">
          <el-input v-model="editKey" disabled />
        </el-form-item>
        <el-form-item :label="t('Layer')" v-if="editLayer">
          <el-tag type="info">{{ editLayer }}</el-tag>
        </el-form-item>
        <el-form-item :label="t('New Value')">
          <!-- Enum keys: dropdown for safe selection; text-input for all others -->
          <el-select
            v-if="enumOptions"
            v-model="editValue"
            @change="clearValidate"
            style="width:100%"
          >
            <el-option
              v-for="opt in enumOptions"
              :key="opt.value"
              :label="opt.label"
              :value="opt.value"
            />
          </el-select>
          <el-input
            v-else
            v-model="editValue"
            type="textarea"
            :rows="3"
            :placeholder="t('(empty = delete)')"
            @input="clearValidate"
          />
        </el-form-item>
        <el-form-item v-if="validateMsg">
          <el-alert
            :title="validateMsg"
            :type="validOk ? 'success' : 'error'"
            show-icon
            :closable="false"
          />
        </el-form-item>
      </el-form>
      <template #footer>
        <el-button @click="dialogVisible = false">{{ t('Cancel') }}</el-button>
        <el-button type="warning" @click="doValidate" :loading="validating">
          <i class="fas fa-check-circle mr-1"></i>{{ t('Validate (Dry-run)') }}
        </el-button>
        <el-button type="primary" :disabled="!validOk" @click="doSet" :loading="setting">
          <i class="fas fa-save mr-1"></i>{{ t('Hot-Set') }}
        </el-button>
      </template>
    </el-dialog>
  </div>
</template>

<script setup>
// 配置热编辑器 1:1 复刻自旧版 web/static/js/pages-config.js
// 后端契约（web/src/routes/config.rs）：
//   GET  /config          → ConfigExport { redacted, items: [{key, value?, secret}] }
//   GET  /config/:key     → ConfigValue  { key, value?, layer, secret }
//   POST /config/validate → { valid, key } 或 400 + reason
//   POST /config/set      → ConfigSetResult { key, changed }
//   GET  /listens         → 核心监听地址列表
import { ref, computed, onMounted } from 'vue';
import { ElMessage } from 'element-plus';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const items = ref([]);
const listens = ref([]);
const loading = ref(false);

const dialogVisible = ref(false);
const editKey = ref('');
const editValue = ref('');
const editLayer = ref('');
const validateMsg = ref('');
const validOk = ref(false);
const validating = ref(false);
const setting = ref(false);

/* Enum key → dropdown options map (kept in sync with src/core/cfg_schema.c enum lists)
   label 在函数内求值：模块级常量会把语言固化成初始值。 */
function enumOptionsMap() {
  return {
  'recording.format': [
    { value: 'wav',  label: 'WAV PCM ' + t('(native, no dependencies)') },
    { value: 'mp3',  label: 'MP3 ' + t('(libmp3lame, works in any player)') },
    { value: 'opus', label: 'Opus ' + t('(OGG Opus, small size, patent-free)') },
    { value: 'mp4',  label: 'MP4 AAC ' + t('(AAC audio track, .mp4 container, plays directly in <audio>)') },
  ],
  'recording.mode': [
    { value: 'single',  label: t('mono (the two PCM legs are mixed)') },
    { value: 'mixed',   label: t('mixed mono (the two legs are summed)') },
    { value: 'separate', label: t('stereo (L=leg A, R=leg B)') },
  ],
  'force_register_ok': [
    { value: '0', label: '0 — ' + t('enable digest auth + security fence') },
    { value: '1', label: '1 — ' + t('skip auth (required for IAD / domestic SIP devices)') },
  ],
  };
}
const enumOptions = computed(() => enumOptionsMap()[editKey.value] || null);

const load = async () => {
  loading.value = true;
  try {
    const r = await API.get('/config');
    items.value = (r && r.items) || [];
  } catch (e) {
    ElMessage.error(e.message);
  }
  // Listen addresses
  try {
    const lr = await API.get('/listens');
    listens.value = (lr && lr.listens) || [];
  } catch (_) { /* optional */ }
  loading.value = false;
};

const openEdit = async (row) => {
  clearValidate();
  editKey.value = row.key;
  editLayer.value = row.layer || '';
  // Fetch current effective value via GET /config/:key for accuracy
  try {
    const r = await API.get('/config/' + encodeURIComponent(row.key));
    editValue.value = r.value ?? '';
    editLayer.value = r.layer || editLayer.value;
  } catch (_) {
    editValue.value = row.value ?? '';
  }
  dialogVisible.value = true;
};

const clearValidate = () => {
  validateMsg.value = '';
  validOk.value = false;
};

const doValidate = async () => {
  validating.value = true;
  try {
    await API.post('/config/validate', { key: editKey.value, value: editValue.value });
    validOk.value = true;
    validateMsg.value = t('Valid — core accepts this value');
  } catch (e) {
    validOk.value = false;
    validateMsg.value = e.message || t('Core rejected this value');
  }
  validating.value = false;
};

const doSet = async () => {
  setting.value = true;
  try {
    const r = await API.post('/config/set', { key: editKey.value, value: editValue.value });
    const changed = r.changed;
    ElMessage.success(
      changed ? t('Hot-set applied — core value changed') : t('Idempotent — value already equals target')
    );
    dialogVisible.value = false;
    await load();
  } catch (e) {
    ElMessage.error(e.message);
  }
  setting.value = false;
};

onMounted(load);
</script>
