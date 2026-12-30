<template>
  <el-drawer :model-value="modelValue" size="62%" :title="title"
    @update:model-value="(v) => emit('update:modelValue', v)" @open="load">
    <div class="flex items-center gap-2 mb-3">
      <el-button type="primary" size="small" @click="newEntry">
        <i class="fa-solid fa-plus mr-1"></i>{{ t('Add prefix rate') }}
      </el-button>
      <el-button size="small" @click="reloadEntries">{{ t('Re-push to core') }}</el-button>
      <span class="text-xs text-slate-500 ml-2">
        {{ t('Fee = price per cycle × ceil(billsec / block), no division; block is 6 or 60s only.') }}
      </span>
    </div>

    <el-table :data="entries" border size="small" style="width:100%" v-loading="loading">
      <el-table-column prop="prefix" :label="t('Called prefix')" width="110">
        <template #default="{ row }"><code class="text-xs">{{ row.prefix }}</code></template>
      </el-table-column>
      <el-table-column :label="t('Price per cycle')" min-width="180">
        <template #default="{ row }">
          <b>{{ fmtYuan(row.unit_price_uc) }}</b> {{ t('CNY') }} / {{ row.bill_inc_s }} {{ t('s') }}
        </template>
      </el-table-column>
      <el-table-column prop="bill_inc_s" :label="t('Block (s)')" width="90" align="center"></el-table-column>
      <el-table-column :label="t('Direction')" width="110" align="center">
        <template #default="{ row }">
          {{ Number(row.direction) === 1 ? t('Outbound') : Number(row.direction) === 2 ? t('Inbound') : t('Common') }}
        </template>
      </el-table-column>
      <el-table-column prop="min_bill_s" :label="t('Min bill (s)')" width="110" align="center"></el-table-column>
      <el-table-column prop="connect_fee_uc" :label="t('Connection fee (µ)')" width="100" align="center"></el-table-column>
      <el-table-column :label="t('Status')" width="80" align="center">
        <template #default="{ row }">
          <el-tag :type="row.enabled ? 'success' : 'info'" effect="light" size="small" round>
            {{ row.enabled ? t('Enabled') : t('Disabled') }}
          </el-tag>
        </template>
      </el-table-column>
      <el-table-column :label="t('Actions')" width="90" align="center" fixed="right">
        <template #default="{ row }">
          <el-popconfirm :title="t('Remove this prefix rate?')" @confirm="delEntry(row)">
            <template #reference><el-button link type="danger" size="small">{{ t('Delete') }}</el-button></template>
          </el-popconfirm>
        </template>
      </el-table-column>
      <template #empty>
        <div class="py-8 text-center text-slate-400 text-xs">
          {{ t('No prefix rates in this plan yet. Calls without a matching prefix are rejected (strict billing).') }}
        </div>
      </template>
    </el-table>

    <el-dialog v-model="dlg.show" :title="t('Add prefix rate')" width="520px" append-to-body destroy-on-close>
      <el-form label-position="top">
        <el-form-item :label="t('Called prefix')" required>
          <el-input v-model="dlg.form.prefix" :placeholder="t('e.g. 86 / 1380 / 9999 (longest prefix wins)')"></el-input>
        </el-form-item>
        <el-form-item :label="t('Price per cycle (CNY)')" required>
          <el-input-number v-model="dlg.form.price_yuan" :min="0" :step="0.01" :precision="6"
            :controls="false" :placeholder="t('e.g. 0.07')" style="width:100%"></el-input-number>
          <div class="form-hint">
            = <b>{{ fmtYuan(dlg.form.price_yuan * 1_000_000) }}</b> {{ t('CNY') }} / {{ dlg.form.bill_inc_s }} {{ t('s') }}
            （{{ t('about') }} {{ (dlg.form.price_yuan * 100).toFixed(2) }} {{ t('cents; 6 decimals allowed, e.g. 0.006500') }}）
          </div>
        </el-form-item>
        <el-form-item :label="t('Billing block')">
          <el-select v-model="dlg.form.bill_inc_s" style="width:100%">
            <el-option :value="6" :label="t('6 s (round up to 6s)')"></el-option>
            <el-option :value="60" :label="t('60 s (round up to minute)')"></el-option>
          </el-select>
        </el-form-item>
        <el-form-item :label="t('Direction')">
          <el-select v-model="dlg.form.direction" style="width:100%">
            <el-option :value="0" :label="t('Both directions')"></el-option>
            <el-option :value="1" :label="t('Outbound only (extension originated)')"></el-option>
            <el-option :value="2" :label="t('Inbound only (from trunk)')"></el-option>
          </el-select>
          <div class="form-hint">{{ t('Same prefix can have separate inbound/outbound prices: create two rows with different directions') }}</div>
        </el-form-item>
      </el-form>
      <template #footer>
        <el-button @click="dlg.show = false">{{ t('Cancel') }}</el-button>
        <el-button type="primary" :loading="dlg.busy" @click="saveEntry">{{ t('Save') }}</el-button>
      </template>
    </el-dialog>
  </el-drawer>
</template>

<script setup>
import { ref, reactive, computed } from 'vue';
import { ElMessage } from 'element-plus';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const props = defineProps({
  modelValue: { type: Boolean, default: false },
  planId: { type: Number, default: 0 },
  planName: { type: String, default: '' },
});
const emit = defineEmits(['update:modelValue', 'changed']);

const title = computed(() => `${t('Rate detail')} — #${props.planId || ''} ${props.planName || ''}`.trim());
const entries = ref([]);
const loading = ref(false);

const dlg = reactive({
  show: false,
  busy: false,
  form: { prefix: '', price_yuan: 0.1, bill_inc_s: 60, direction: 0 },
});

function fmtYuan(uc) {
  const n = Number(uc || 0) / 1_000_000;
  return n.toLocaleString('zh-CN', { minimumFractionDigits: 2, maximumFractionDigits: 6 });
}

async function load() {
  if (!props.planId) { entries.value = []; return; }
  loading.value = true;
  try {
    const q = new URLSearchParams({ plan_id: String(props.planId), limit: '500', offset: '0' });
    const r = await API.get('/rate-plan-entries?' + q.toString());
    entries.value = r.items || [];
  } catch (e) {
    entries.value = [];
    ElMessage.error(t('Load rate entries failed: ') + (e.message || e));
  } finally {
    loading.value = false;
  }
}

function newEntry() {
  dlg.form = { prefix: '', price_yuan: 0.1, bill_inc_s: 60, direction: 0 };
  dlg.busy = false;
  dlg.show = true;
}

async function saveEntry() {
  const prefix = (dlg.form.prefix || '').trim();
  if (!prefix) { ElMessage.warning(t('Prefix is required')); return; }
  const yuan = Number(dlg.form.price_yuan);
  if (!(yuan > 0)) { ElMessage.warning(t('Price per cycle must be greater than 0')); return; }
  // 界面按"元"录入，存储仍用微元（µ，1 元 = 1,000,000 µ），四舍五入避免浮点误差
  const unit_price_uc = Math.round(yuan * 1_000_000);
  dlg.busy = true;
  try {
    await API.post('/rate-plan-entries', {
      plan_id: props.planId,
      prefix,
      enabled: true,
      unit_price_uc,
      price_per_min_uc: 0,
      bill_inc_s: Number(dlg.form.bill_inc_s),
      min_bill_s: 0,
      connect_fee_uc: 0,
      tier_min_sec: 0,
      precedence: 0,
      direction: Number(dlg.form.direction) || 0,
    });
    ElMessage.success(t('Added and pushed to core'));
    dlg.show = false;
    await load();
    emit('changed');
  } catch (e) {
    ElMessage.error(t('Save failed: ') + (e.message || e));
  } finally {
    dlg.busy = false;
  }
}

async function delEntry(row) {
  try {
    await API.del('/rate-plan-entries/' + row.id);
    ElMessage.success(t('Deleted'));
    await load();
    emit('changed');
  } catch (e) {
    ElMessage.error(t('Delete failed: ') + (e.message || e));
  }
}

async function reloadEntries() {
  try {
    const r = await API.post('/rate-plan-entries/reload');
    ElMessage.success(t('Pushed to core: ') + (r.loaded ?? r.count ?? ''));
  } catch (e) {
    ElMessage.error(t('Push failed: ') + (e.message || e));
  }
}

defineExpose({ load });
</script>
