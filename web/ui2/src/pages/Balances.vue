<template>
  <CrudTable
    ref="crudRef"
    :entity="entity"
    path="/balances"
    :columns="columns"
    :form-schema="formSchema"
    :async-loaders="asyncLoaders"
  >
    <!-- 行操作：费率（该账户的资费）/ 充值 / 返还 -->
    <template #row-actions="{ row }">
      <el-button link type="primary" size="small" @click="openRate(row)">
        {{ t('Rate tables') }}
      </el-button>
      <el-button link type="success" size="small" @click="openDialog(row, 'topup')">
        {{ t('Top up') }}
      </el-button>
      <el-button link type="warning" size="small" @click="openDialog(row, 'refund')">
        {{ t('Refund') }}
      </el-button>
    </template>
  </CrudTable>

  <!-- 账户资费：直接维护该账户绑定的费率组明细（费用随账户走） -->
  <RatePlanEntriesDrawer v-model="rateDrawer" :plan-id="ratePlanId" :plan-name="ratePlanName" />

  <el-dialog v-model="dlg.show" :width="440" destroy-on-close
             :title="dlg.mode === 'topup' ? t('Top up account') : t('Refund to account')">
    <div class="text-xs text-slate-500 mb-2 font-mono break-all">{{ dlg.row?.account_key }}</div>
    <el-form label-position="top">
      <el-form-item :label="t('Amount (CNY)')">
        <el-input-number v-model="dlg.yuan" :min="0.000001" :precision="6" :step="10"
                         controls-position="right" style="width:100%" />
        <div class="form-hint">
          {{ t('1 CNY = 1,000,000 µ; charged to balance_uc') }}
        </div>
      </el-form-item>
      <el-form-item v-if="dlg.mode === 'refund'" :label="t('Refund reason')">
        <el-input v-model="dlg.remark" type="textarea" :rows="2"
                  :placeholder="t('e.g. charge dispute / call failure compensation')" />
      </el-form-item>
      <div class="text-xs text-slate-500">
        {{ t('Current balance') }}: <b>{{ fmtYuan(dlg.row?.balance_uc) }}</b> CNY
        → <b>{{ fmtYuan(afterYuan) }}</b> CNY
      </div>
    </el-form>
    <template #footer>
      <el-button @click="dlg.show = false">{{ t('Cancel') }}</el-button>
      <el-button type="primary" :loading="dlg.busy" @click="submit">{{ t('Confirm') }}</el-button>
    </template>
  </el-dialog>
</template>

<script setup>
import { ref, computed, reactive } from 'vue';
import { ElMessage } from 'element-plus';
import CrudTable from '@/components/CrudTable.vue';
import RatePlanEntriesDrawer from '@/components/RatePlanEntriesDrawer.vue';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

// 账户资费抽屉：费用随账户走 —— 账户绑费率组，组内配前缀/方向/步长/单价
const rateDrawer = ref(false);
const ratePlanId = ref(0);
const ratePlanName = ref('');

/**
 * 打开某账户的资费明细：
 *  - 已绑费率组 → 直接打开
 *  - 未绑 → 自动建一个"<账户> 资费"的费率组并回写账户，再打开
 */
async function openRate(row) {
  try {
    let pid = Number(row.rate_plan_id || 0);
    let pname = `#${pid} ${t('Account rate plan')}`;
    if (!pid) {
      const created = await API.post('/rate-plans', {
        tenant_id: 1,
        name: `${row.account_key} ${t('rate plan')}`,
        description: `${t('Rate plan of account')} ${row.account_key} (${t('created from account management')})`,
        enabled: true,
      });
      pid = created.id;
      pname = created.name || `${row.account_key} ${t('rate plan')}`;
      await API.put('/balances/' + row.id, {
        account_key: row.account_key,
        description: row.description || '',
        credit_limit_uc: Number(row.credit_limit_uc || 0),
        rate_plan_id: pid,
      });
      crudRef.value?.reload?.();
    } else {
      pname = row.account_key + ' ' + t('rate plan');
    }
    ratePlanId.value = pid;
    ratePlanName.value = pname;
    rateDrawer.value = true;
  } catch (e) {
    ElMessage.error(t('Open account rate plan failed: ') + (e.message || e));
  }
}

// 旧版：web/static/js/pages-live.js:864 app.component('balances-live', crudTable(...))
const crudRef = ref(null);

const entity = computed(() => ({
  label: t('Account Balance'),
  icon: 'fa-solid fa-wallet',
}));

/* 微元 → 元（6 位小数，最多 6 位；显示不带千分位歧义） */
function fmtYuan(uc) {
  const n = Number(uc || 0) / 1_000_000;
  return n.toLocaleString('zh-CN', { minimumFractionDigits: 2, maximumFractionDigits: 6 });
}

const columns = computed(() => [
  { key: 'display_name', label: t('Name'), type: 'text' },
  { key: 'account_key', label: t('Account Key'), type: 'text' },
  { key: 'balance_uc', label: t('Balance (CNY)'), type: 'text', format: (v) => fmtYuan(v) },
  { key: 'credit_limit_uc', label: t('Credit limit (CNY)'), type: 'text', format: (v) => fmtYuan(v) },
  { key: 'rate_plan_id', label: t('Rate plan'), type: 'text',
    format: (v) => (v ? '#' + v : t('Global rates (no plan)')) },
  { key: 'description', label: t('Description'), type: 'text' },
]);

// 费率组下拉：0 = 不绑定，直接用全局费率（rate_tables 里 rate_plan_id=0 的条目）
const asyncLoaders = {
  rate_plan_id: async () => {
    try {
      const r = await API.get('/rate-plans?limit=500&offset=0');
      const opts = (r.items || []).map(p => ({ value: p.id, label: `#${p.id} — ${p.name}` }));
      return [{ value: 0, label: t('Global rates (no plan)') }, ...opts];
    } catch (e) {
      return [{ value: 0, label: t('Global rates (no plan)') }];
    }
  },
};

const formSchema = computed(() => [
  { key: 'account_key', label: t('Account Key'), type: 'text', required: true,
    help: t('Stable identifier used by the core billing engine; must match dialplan rule / trunk billing_account') },
  // 名称只用于展示：拨号规则 / 中继选账户时按名称挑，避免多个账户选错
  { key: 'display_name', label: t('Name'), type: 'text', default: '',
    help: t('Shown when picking an account in dialplan rules / trunks. Account Key stays the billing identity.') },
  // 金额一律按"元"录入，提交时换算成微元；后端仍以 µ 整数记账，保证平账无浮点误差
  { key: 'balance_yuan', apiKey: 'balance_uc', label: t('Opening balance (CNY)'), type: 'number', default: 0,
    omitOnUpdate: true,
    fromApi: (row) => Number(row.balance_uc || 0) / 1_000_000,
    toApi: (v) => Math.round(Number(v || 0) * 1_000_000),
    help: t('Initial balance of the new account, in CNY (100000 = 100k CNY). Use Top up / Refund to adjust later.') },
  { key: 'credit_limit_yuan', apiKey: 'credit_limit_uc', label: t('Credit limit (CNY)'), type: 'number', default: 0,
    fromApi: (row) => Number(row.credit_limit_uc || 0) / 1_000_000,
    toApi: (v) => Math.round(Number(v || 0) * 1_000_000),
    help: t('Allowed overdraft in CNY; 0 = prepaid, no overdraft') },
  { key: 'rate_plan_id', label: t('Rate plan'), type: 'async-select', default: 0, numberWhenEmpty: 0,
    help: t('Price table bound to this account; the dialplan rule / trunk only picks the account, the plan follows it. Global rates = use rate_tables prefix entries') },
  { key: 'description', label: t('Description'), type: 'textarea' },
]);

const dlg = reactive({
  show: false,
  mode: 'topup',   // topup | refund
  row: null,
  yuan: 100,
  remark: '',
  busy: false,
});

const afterYuan = computed(() => {
  const base = Number(dlg.row?.balance_uc || 0) / 1_000_000;
  return Math.round((base + Number(dlg.yuan || 0)) * 1_000_000);
});

function openDialog(row, mode) {
  dlg.row = row;
  dlg.mode = mode;
  dlg.yuan = mode === 'topup' ? 100 : 1;
  dlg.remark = '';
  dlg.busy = false;
  dlg.show = true;
}

async function submit() {
  if (!dlg.row) return;
  const yuan = Number(dlg.yuan);
  if (!(yuan > 0)) {
    ElMessage.warning(t('Amount must be greater than 0'));
    return;
  }
  const delta_uc = Math.round(yuan * 1_000_000);
  dlg.busy = true;
  try {
    if (dlg.mode === 'topup') {
      await API.post(`/balances/${dlg.row.id}/topup`, { delta_uc });
    } else {
      await API.post(`/balances/${dlg.row.id}/refund`, {
        delta_uc,
        remark: dlg.remark || null,
      });
    }
    ElMessage.success(dlg.mode === 'topup' ? t('Top up succeeded') : t('Refund succeeded'));
    dlg.show = false;
    await crudRef.value?.reload?.();
  } catch (e) {
    // 常见原因：非管理员（topup/refund 需要 L2 权限）或后端记账失败
    ElMessage.error((e && e.message) || String(e));
  } finally {
    dlg.busy = false;
  }
}
</script>
