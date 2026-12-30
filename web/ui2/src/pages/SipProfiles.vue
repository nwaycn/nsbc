<template>
  <CrudTable
    :entity="entity"
    path="/sip-profiles"
    :columns="columns"
    :form-schema="formSchema"
  />
</template>

<script setup>
import { computed } from 'vue';
import CrudTable from '@/components/CrudTable.vue';
import { t } from '@/stores/i18n.js';

// 旧版：app.component('sip-profiles', crudTable({...}, '/sip-profiles', columns, formSchema))
const entity = computed(() => ({
  label: t('SIP transport profile'),
  icon: 'fa-solid fa-network-wired',
}));

const columns = computed(() => [
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'enabled', label: t('Status'), type: 'bool' },
  { key: 'sip_ip', label: t('SIP bind IP'), type: 'text' },
  { key: 'sip_udp_port', label: t('UDP Port'), type: 'text' },
  { key: 'dtmf_mode', label: t('DTMF mode'), type: 'text' },
]);

const formSchema = computed(() => [
  { key: 'name', label: t('Profile Name'), type: 'text' },
  { key: 'enabled', label: t('Enable'), type: 'bool', default: true },
  // ---- SIP 监听 ----
  { key: 'sip_ip', label: t('SIP bind IP'), type: 'text', default: '0.0.0.0' },
  { key: 'external_sip_ip', label: t('SIP NAT public IP'), type: 'text' },
  { key: 'sip_udp_port', label: t('UDP Port'), type: 'number', default: 5060 },
  { key: 'sip_tcp_port', label: t('TCP Port'), type: 'number', default: 5060 },
  { key: 'sip_tls_port', label: t('TLS Port'), type: 'number', default: 5061 },
  { key: 'enable_udp', label: t('Enable UDP'), type: 'bool', default: true },
  { key: 'enable_tcp', label: t('Enable TCP'), type: 'bool', default: true },
  { key: 'enable_tls', label: t('Enable TLS'), type: 'bool', default: false },
  // ---- RTP ----
  { key: 'rtp_ip', label: t('RTP bind IP'), type: 'text', default: '0.0.0.0' },
  { key: 'external_rtp_ip', label: t('RTP NAT public IP'), type: 'text' },
  { key: 'rtp_port_start', label: t('RTP port start'), type: 'number', default: 10000 },
  { key: 'rtp_port_end', label: t('RTP port end'), type: 'number', default: 59999 },
  // ---- 协议特性 ----
  { key: 'enable_prack', label: t('Enable PRACK (RFC 3262)'), type: 'bool', default: false },
  { key: 'enable_update', label: t('Enable UPDATE (RFC 3311)'), type: 'bool', default: true },
  // ---- 3GPP/IMS 协议特性（默认关闭，按客户需求开启） ----
  { key: 'enable_precondition', label: t('IMS Precondition (RFC 3312)'), type: 'bool', default: false },
  { key: 'enable_timer', label: t('IMS Session Timer (RFC 4028)'), type: 'bool', default: false },
  { key: 'enable_gruu', label: t('IMS GRUU (+sip.instance)'), type: 'bool', default: false },
  { key: 'dtmf_mode', label: t('DTMF mode'), type: 'select', options: [
    { value: 'rfc4733', label: t('RFC 4733 telephone-event (recommended)') },
    { value: 'info',    label: t('SIP INFO application/dtmf-relay') },
    { value: 'inband',  label: t('Inband dual-tone G.711') },
    { value: 'auto',    label: t('Auto (SDP negotiation prefers RFC4733)') },
  ], default: 'rfc4733' },
  { key: 'realm', label: t('SIP Realm'), type: 'text', default: 'nsbc.local' },
  { key: 'description', label: t('Notes'), type: 'textarea' },
]);
</script>
