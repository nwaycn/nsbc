import { ref } from 'vue';
import { defineStore, storeToRefs } from 'pinia';
import API from '@/api/client.js';
import { pinia } from './pinia.js';
import { t } from './i18n.js';

// 当前租户（作用域）：与旧版一致 —— localStorage['nsbc_tenant_id'] + 广播 nsbc-tenant-changed
export const useTenantStore = defineStore('tenant', () => {
  const tenantId = ref(parseInt(localStorage.getItem('nsbc_tenant_id') || '1', 10) || 1);
  const tenantOptions = ref([]);
  const tenantLoading = ref(false);

  async function fetchTenants() {
    tenantLoading.value = true;
    try {
      const r = await API.get('/tenants?limit=500&offset=0');
      tenantOptions.value = (r.items || []).map((row) => ({
        value: row.id,
        domain: row.tenant_name,
        label: row.tenant_name + (row.enabled ? '' : t(' (Disable)')),
      }));
    } catch (e) {
      tenantOptions.value = [];
    } finally {
      tenantLoading.value = false;
    }
  }

  function changeTenant(id) {
    tenantId.value = id;
    localStorage.setItem('nsbc_tenant_id', String(id));
    // 用 domain 字段取 SIP 域，避免从已本地化的 label 里剥后缀
    const opt = tenantOptions.value.find((x) => x.value === id);
    const domain = (opt && (opt.domain || opt.label)) || '';
    if (domain) {
      try { localStorage.setItem('nsbc_sip_domain', domain); } catch (_) {}
    }
    window.dispatchEvent(new CustomEvent('nsbc-tenant-changed', { detail: id }));
  }

  return { tenantId, tenantOptions, tenantLoading, fetchTenants, changeTenant };
});

// ===== 兼容层：保持既有模块级导出面 =====
let _store = null;
function tenantStore() {
  if (!_store) _store = useTenantStore(pinia);
  return _store;
}

export function useTenant() {
  const store = tenantStore();
  const { tenantId, tenantOptions, tenantLoading } = storeToRefs(store);
  return {
    // tenantId 必须保持可写 ref：
    //   AppTopBar 的 <el-select v-model="tenantId"> 编译为
    //   `_isRef(tenantId) ? (tenantId).value = $event : null` —— 非 ref 会写成空操作。
    tenantId,
    tenantOptions,
    tenantLoading,
    fetchTenants: store.fetchTenants,
    changeTenant: store.changeTenant,
  };
}
