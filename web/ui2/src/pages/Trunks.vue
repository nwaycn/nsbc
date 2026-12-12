<template>
  <CrudTable
    :entity="entity"
    path="/trunks"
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

// 旧版：app.component('trunks', crudTable({...}, '/trunks', columns, formSchema, asyncLoaders))
const entity = computed(() => ({
  label: t('Trunk'),
  icon: 'fa-solid fa-signal',
}));

const columns = computed(() => [
  { key: 'tenant_id', label: t('Tenant ID'), type: 'text' },
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'gateway_name', label: t('Gateway'), type: 'text' },
  { key: 'kind', label: t('Type'), type: 'text' },
  { key: 'host', label: '主机', type: 'text' },
  { key: 'port', label: t('Port'), type: 'text' },
  { key: 'enabled', label: t('Status'), type: 'bool' },
]);

const formSchema = computed(() => [
  { key: 'tenant_id', label: t('Tenant'), type: 'async-select',
    help: t('Owner tenant (list auto-filtered by current tenant)') },
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'gateway_name', label: t('Gateway'), type: 'async-select',
    help: t('The group configured on the gateway page (leave empty if the trunk belongs to no group)') },
  { key: 'profile_name', label: t('SIP Profile'), type: 'async-select', default: 'external',
    help: t('Configured on the SIP profile page (internal = default, external = public, local = loopback)') },
  { key: 'kind', label: t('TrunkType'), type: 'select', options: [
    { value: 'static_peer', label: t('static_peer (static peer)') },
    { value: 'register',    label: t('register (registration type)') },
    { value: 'auth_out',    label: t('auth_out (outbound auth)') },
  ]},
  { key: 'proto', label: '协议', type: 'select', options: [
    { value: 0, label: t('UDP (0)') }, { value: 1, label: t('TCP (1)') }, { value: 2, label: t('TLS (2)') },
  ]},
  { key: 'host', label: '主机地址', type: 'text' },
  { key: 'port', label: t('Port'), type: 'number', default: 5060 },
  { key: 'auth_user', label: '鉴权用户名', type: 'text' },
  { key: 'password', label: t('Auth password'), type: 'text', editor: 'password' },
  { key: 'realm', label: t('Realm'), type: 'text' },
  { key: 'codec_set', label: '可用编码（逗号分隔）', type: 'text',
    default: 'PCMA,PCMU' },
  { key: 'weight', label: t('Weight'), type: 'number', default: 10 },
  { key: 'priority', label: t('Priority'), type: 'number', default: 1 },
  { key: 'max_channels', label: t('Max concurrency (hard ceiling)'), type: 'number', default: 0 },
  { key: 'per_number_max_channels', label: '单号码最大并发', type: 'number', default: 0 },
  { key: 'caller_id_pool', label: '号码池（逗号分隔）', type: 'textarea',
    placeholder: t('8613800000000,8613800000001,8613800000002') },
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true },
  { key: 'description', label: t('Notes'), type: 'textarea' },
  { key: 'from_user', label: t('[FS] From user (empty = auth_user)'), type: 'text', default: '' },
  { key: 'from_domain', label: t('From domain (empty = fall back through realm→proxy→host)'), type: 'text', default: '' },
  { key: 'proxy', label: t('Outbound proxy (empty = same host)'), type: 'text', default: '' },
  { key: 'register_proxy', label: t('Dedicated registration proxy (empty = same proxy)'), type: 'text', default: '' },
  { key: 'expire_seconds', label: t('RegisterExpires（s）'), type: 'number', default: 3600 },
  { key: 'retry_seconds', label: t('Backoff base (s, 0 = FS semantics, no retry)'), type: 'number', default: 5 },
  { key: 'caller_id_in_from', label: t('caller_id_in_from (=1 replaces the From user part only)'), type: 'bool', default: false },
  { key: 'contact_params', label: t('Extra Contact parameters (e.g. transport=udp)'), type: 'text', default: '' },
  { key: 'extension_in_contact', label: t('extension_in_contact (=1 puts inbound_extension into the Contact)'), type: 'bool', default: false },
  { key: 'ping_seconds', label: t('OPTIONS health-check interval (0 = off)'), type: 'number', default: 0 },
  { key: 'inbound_extension', label: t('Inbound DID mapping target (e.g. 2001)'), type: 'text', default: '' },
  { key: 'cid_type', label: t('CID type (rpid reserved, etc.)'), type: 'text', default: '' },
  // ★ 键名对齐后端字段名 rfc5626（后端 Trunk 结构体里就是 rfc5626；
  //   旧版用的 rfc5626_enabled 只在写侧靠 serde alias 兼容，读侧永远取不到值
  //   ⇒ 那个开关打开也是「关」，保存也不会落库）。
  { key: 'rfc5626', label: t('RFC 5626 outbound (reserved)'), type: 'bool', default: false },
  { key: 'reg_id', label: t('reg-id (RFC 5626 reserved)'), type: 'text', default: '' },
  { key: 'peer_ip', label: t('peer_ip allowlist (comma-separated CIDR, used by auth_out)'), type: 'textarea', default: '' },
  { key: 'ims_enabled', label: t('Carrier IMS trunk (the PAI/PPID/PCPI headers are injected automatically)'), type: 'bool', default: false },
  { key: 'ims_domain', label: t('IMS root domain (e.g. ims.mnc001.mcc460.3gppnetwork.org)'), type: 'text', default: '',
    placeholder: t('ims.mnc001.mcc460.3gppnetwork.org'),
    help: t('Required: with IMS enabled, PAI/PPID/PCPI build the SIP URI as {auth_user}@{ims_domain}') },
  { key: 'ims_auto_pani', label: t('Inject P-Access-Network-Info automatically (default E-UTRAN-TDD)'), type: 'bool', default: false },
  { key: 'ims_pani_value', label: t('Custom PANI value (empty = E-UTRAN-TDD)'), type: 'text', default: '',
    placeholder: t('E-UTRAN-TDD; utran-cell-id-3gpp=0001001') },
  { key: 'ims_auto_privacy', label: t('Inject Privacy: id automatically (CLIR, the From is anonymised for the peer)'), type: 'bool', default: false },
  { key: 'custom_headers', label: t('Custom SIP headers (outbound INVITE)'), type: 'textarea', default: '',
    placeholder: t('MyID=${callid}\r\nX-Biz-Caller=${caller}\r\nX-Biz-Callee=${callee}'),
    help: t('Custom SIP header format: one header per line, each ending with \\r\\n. Available variables: ${callid} ${caller} ${callee} ${from_user} ${to_user} ${from_ip} ${to_ip}') },
]);

// asyncLoaders：动态下拉数据源
const asyncLoaders = {
  tenant_id: async () => {
    try {
      const r = await API.get('/tenants?limit=500&offset=0');
      const opts = (r.items || []).map(x => ({ value: x.id, label: x.tenant_name + (x.enabled ? '' : t(' (Disable)')) }));
      if (!opts.length) console.warn('[trunks tenant_id] /tenants 返回空列表');
      return opts;
    } catch (e) {
      console.error('[trunks tenant_id] /tenants 加载失败:', e.message || e);
      return [];
    }
  },
  gateway_name: async () => {
    try {
      const r = await API.get('/gateways?limit=500&offset=0');
      return (r.items || []).map(g => ({ value: g.name, label: `${g.name}${g.enabled ? '' : t(' (Disable)')}` }));
    } catch (e) { return []; }
  },
  profile_name: async () => {
    try {
      const r = await API.get('/sip-profiles?limit=500&offset=0');
      return (r.items || []).map(p => ({ value: p.name, label: `${p.name}${p.enabled ? '' : t(' (Disable)')}` }));
    } catch (e) { return []; }
  },
};
</script>
