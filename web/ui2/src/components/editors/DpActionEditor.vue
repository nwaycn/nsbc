<template>
  <div class="struct-editor">
    <div class="struct-header">
      <span class="font-semibold">{{ t('Dial Action (dp_rule extra fields)') }}</span>
      <span class="text-gray-400 text-[11px]">{{ t('number rewrite / SIP header override / recording control') }}</span>
    </div>
    <div class="px-3 py-3 space-y-2.5 bg-white max-h-[600px] overflow-y-auto">
      <!-- 号码变换 -->
      <div class="text-[11px] text-gray-500 font-semibold pt-0.5">{{ t('─ Number Rewrite ─') }}</div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">{{ t('clip forced CLIP') }}</span>
        <input v-model="action.clip" :placeholder="t('e.g. 1234567890')">
      </div>
      <div class="struct-row">
        <label class="inline-flex items-center gap-1.5">
          <input type="checkbox" v-model="action.immediate" class="flex-none">
          <span class="text-gray-600 text-xs">{{ t('immediate — match when digitmap complete') }}</span>
        </label>
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">{{ t('perm outbound permission') }}</span>
        <input v-model.number="action.perm" type="number" min="0" max="255" class="w-20">
        <span class="hint">(0-255)</span>
      </div>

      <!-- From 头 -->
      <div class="text-[11px] text-gray-500 font-semibold pt-2">{{ t('─ From Header (low → high priority) ─') }}</div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">{{ t('sip_from_display Display') }}</span>
        <input v-model="action.sip_from_display" :placeholder="t('e.g. “Sales Team”')">
        <span class="hint">{{ t('component') }}</span>
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">{{ t('sip_from_uri URI part') }}</span>
        <input v-model="action.sip_from_uri" :placeholder="t('e.g. sip:user@domain')">
        <span class="hint">{{ t('component') }}</span>
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">{{ t('sip_invite_from Full From') }}</span>
        <input v-model="action.sip_invite_from" :placeholder="t('Full From value (highest priority)')">
        <span class="hint">{{ t('overrides all') }}</span>
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">sip_invite_from_uri</span>
        <input v-model="action.sip_invite_from_uri" :placeholder="t('URI override only, e.g. sip:alice@nsbc.local')">
        <span class="hint">{{ t('FS-aligned') }}</span>
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">sip_invite_from_params</span>
        <input v-model="action.sip_invite_from_params" :placeholder="t('e.g. transport=tls')">
        <span class="hint">{{ t('From params') }}</span>
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">orig_caller_id_number</span>
        <input v-model="action.origination_caller_id_number" :placeholder="t('FreeSWITCH granular caller — user part only')">
        <span class="hint">{{ t('FS-aligned') }}</span>
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">orig_caller_id_name</span>
        <input v-model="action.origination_caller_id_name" :placeholder="t('Display name (empty = same as number)')">
        <span class="hint">{{ t('FS-aligned') }}</span>
      </div>

      <!-- To / R-URI / Contact -->
      <div class="text-[11px] text-gray-500 font-semibold pt-2">{{ t('─ To / R-URI / Contact ─') }}</div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">{{ t('sip_invite_to_uri To override') }}</span>
        <input v-model="action.sip_invite_to_uri" :placeholder="t('e.g. sip:user@domain')">
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">sip_invite_to_params</span>
        <input v-model="action.sip_invite_to_params" :placeholder="t('e.g. transport=ws')">
        <span class="hint">{{ t('To params') }}</span>
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">sip_invite_req_uri R-URI</span>
        <input v-model="action.sip_invite_req_uri" :placeholder="t('e.g. sip:user@domain')">
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">sip_invite_tel_params</span>
        <input v-model="action.sip_invite_tel_params" :placeholder="t('tel: URI params')">
        <span class="hint">{{ t('tel: append') }}</span>
      </div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">sip_invite_contact_params</span>
        <input v-model="action.sip_invite_contact_params" :placeholder="t('e.g. transport=ws;ob')">
        <span class="hint">{{ t('Contact params') }}</span>
      </div>

      <!-- Domain override -->
      <div class="text-[11px] text-gray-500 font-semibold pt-2">{{ t('─ Domain override ─') }}</div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">{{ t('sip_invite_domain Forced domain') }}</span>
        <input v-model="action.sip_invite_domain" :placeholder="t('e.g. nsbc.local')">
        <span class="hint">{{ t('global host replace') }}</span>
      </div>

      <!-- Extra headers -->
      <div class="text-[11px] text-gray-500 font-semibold pt-2">{{ t('─ Extra SIP Headers (injected into extra block) ─') }}</div>
      <div class="struct-row">
        <span class="struct-label w-40 shrink-0">sip_invite_pid_params</span>
        <input v-model="action.sip_invite_pid_params" :placeholder="t('e.g. P-Asserted-Identity: <sip:...>')">
        <span class="hint">{{ t('full header line or shorthand') }}</span>
      </div>
      <div class="struct-row flex-wrap items-start">
        <span class="struct-label w-40 shrink-0 self-stretch">{{ t('sip_invite_params multi-block') }}</span>
        <div class="flex-1 min-w-0">
          <textarea v-model="action.sip_invite_params" rows="4"
            :placeholder="t(paramsPlaceholder)"
            class="w-full text-xs"></textarea>
          <div class="flex items-center gap-2 mt-1">
            <span class="text-[11px] text-gray-400">{{ t('Quick insert:') }}</span>
            <button type="button" class="inline-block text-[11px] px-2 py-0.5 bg-slate-100 border border-slate-300 rounded hover:bg-slate-200" @click="tpl3gpp">{{ t('3GPP IMS（PAI+PPID+PANI+PCPI）') }}</button>
            <button type="button" class="inline-block text-[11px] px-2 py-0.5 bg-slate-100 border border-slate-300 rounded hover:bg-slate-200" @click="tplClir">{{ t('Carrier CLIR (Privacy + PAI)') }}</button>
          </div>
        </div>
        <span class="hint">{{ t('extra header block') }}</span>
      </div>
    </div>
    <div class="struct-header border-t bg-white">
      <span class="font-mono text-[11px] text-gray-500 truncate">JSON: {{ preview }}</span>
    </div>
  </div>
</template>

<script setup>
// 旧版 DialplanActionEditor（web/static/js/app-core.js）1:1 复刻
// action_json 字段 —— JSON 对象，字段名与 C 侧 sip_hdr_rewrite_t 完全对齐
import { reactive, computed, watch } from 'vue';
import { t } from '@/stores/i18n.js';

const props = defineProps({
  modelValue: { type: [String, Object, Array], default: '' },
});
const emit = defineEmits(['update:modelValue']);

// 所有 action_json 字段与 C 侧 sip_hdr_rewrite_t 同名
const action = reactive({
  // 号码变换
  dst_override: '', clip: '', perm: 0, immediate: false,
  // From 头
  sip_invite_from: '', sip_invite_from_uri: '', sip_from_uri: '', sip_from_display: '', sip_invite_from_params: '',
  // FS 精细化Caller（只填 user part，host 自动走 trunk.from_domain）
  origination_caller_id_number: '', origination_caller_id_name: '',
  // To / R-URI / Contact
  sip_invite_to_uri: '', sip_invite_to_params: '',
  sip_invite_req_uri: '', sip_invite_tel_params: '',
  sip_invite_contact_params: '',
  // Domain
  sip_invite_domain: '',
  // Extra
  sip_invite_params: '', sip_invite_pid_params: '',
  // legacy 别名（兼容旧 JSON）
  clip_from: '',
});

// computed 而非常量：文案需跟随语言切换刷新
const paramsPlaceholder = computed(() => t('One complete header per line (the core joins them with \\r\\n), for example:') + '\r\n'
  + 'P-Access-Network-Info: E-UTRAN-TDD; utran-cell-id-3gpp=0001001\r\n'
  + 'P-Called-Party-ID: <sip:+8613900139000@ims.mnc001.mcc460.3gppnetwork.org>\r\n'
  + 'Privacy: id');

let _s = false;
const preview = computed(() => JSON.stringify(action));

// 兼容：后端 json_text_as_value 可能把 DB 里的 JSON 文本序列化成
// 真正的 object 返回（不是字符串）；而 v-model 传递时又是字符串。
// 统一成 object，避免 JSON.parse(object) 抛异常导致回显丢失所有字段。
function asObj(v) {
  if (v == null || v === '') return {};
  if (typeof v === 'object') return v;
  if (typeof v === 'string') { try { return JSON.parse(v); } catch { return {}; } }
  return {};
}

function syncFrom() {
  _s = true;
  const v = asObj(props.modelValue);
  // 号码变换
  action.dst_override = v.dst_override ?? '';
  action.clip = v.clip ?? '';
  action.perm = Number(v.perm ?? 0);
  action.immediate = !!v.immediate;
  // From 头
  action.sip_invite_from = v.sip_invite_from ?? '';
  action.sip_invite_from_uri = v.sip_invite_from_uri ?? '';
  action.sip_from_uri = v.sip_from_uri ?? '';
  action.sip_from_display = v.sip_from_display ?? '';
  action.sip_invite_from_params = v.sip_invite_from_params ?? '';
  // FS 精细化Caller
  action.origination_caller_id_number = v.origination_caller_id_number ?? '';
  action.origination_caller_id_name = v.origination_caller_id_name ?? '';
  // To / R-URI / Contact
  action.sip_invite_to_uri = v.sip_invite_to_uri ?? '';
  action.sip_invite_to_params = v.sip_invite_to_params ?? '';
  action.sip_invite_req_uri = v.sip_invite_req_uri ?? '';
  action.sip_invite_tel_params = v.sip_invite_tel_params ?? '';
  action.sip_invite_contact_params = v.sip_invite_contact_params ?? '';
  // Domain
  action.sip_invite_domain = v.sip_invite_domain ?? '';
  // Extra
  action.sip_invite_params = v.sip_invite_params ?? '';
  action.sip_invite_pid_params = v.sip_invite_pid_params ?? '';
  // legacy
  action.clip_from = v.clip_from ?? '';
  _s = false;
}

// syncTo: 先 parse 当前 JSON，把已知字段覆盖进去（undefined 不覆盖），
// 保留 ringback / media_mode 等未知字段 —— 避免用户在 Raw JSON 里加的东西
// 被结构化编辑器覆盖掉。
function syncTo() {
  if (_s) return;
  const merged = asObj(props.modelValue);   // 先拿旧值（含未知字段如 ringback）
  for (const k of Object.keys(action)) {
    const v = action[k];
    // undefined 不覆盖；布尔值 false、数字 0、空字符串 '' 都要覆盖（用户明确设过）
    if (v !== undefined) merged[k] = v;
  }
  emit('update:modelValue', JSON.stringify(merged));
}

// —— 快速模板注入 ——
// 3GPP IMS 运营商常用头：PAI（Caller身份）、PPID（首选Caller）、
// PANI（接入网Type）、PCPI（Callee E.164 标识）、Privacy（CLIR）
function tpl3gpp() {
  action.sip_invite_pid_params = 'P-Asserted-Identity: <sip:+8613800138000@ims.mnc001.mcc460.3gppnetwork.org>';
  action.sip_invite_params =
`P-Preferred-Identity: <sip:+8613800138000@ims.mnc001.mcc460.3gppnetwork.org>
P-Access-Network-Info: E-UTRAN-TDD; utran-cell-id-3gpp=0001001
P-Called-Party-ID: <sip:+8613900139000@ims.mnc001.mcc460.3gppnetwork.org>
Privacy: id`;
}
// 运营商 CLIR：Caller ID隐藏（Privacy: id 触发 B 腿 From anonymize）
// + 带 P-Asserted-Identity 让对端网络仍能拿到真实Caller用于计费/路由
function tplClir() {
  action.sip_invite_pid_params = 'P-Asserted-Identity: <sip:+8613800138000@ims.mnc001.mcc460.3gppnetwork.org>';
  action.sip_invite_params =
`Privacy: id`;
}

watch(() => props.modelValue, syncFrom);
watch(action, syncTo, { deep: true });
syncFrom();
</script>

<style scoped>
.struct-row input,
.struct-row select {
  flex: 1; padding: 4px 8px; border: 1px solid var(--border); border-left: none;
  border-radius: 0 6px 6px 0; font-size: 13px; background: var(--bg); color: var(--ink);
}
.struct-row input:focus,
.struct-row select:focus {
  outline: none; border-color: var(--el-color-primary);
  box-shadow: 0 0 0 2px color-mix(in srgb, var(--el-color-primary) 20%, transparent);
}
.struct-row textarea {
  padding: 4px 8px; border: 1px solid var(--border); border-left: none; border-radius: 0 6px 6px 0;
  font-size: 13px; background: var(--bg); color: var(--ink); resize: none;
}
.struct-row textarea:focus {
  outline: none; border-color: var(--el-color-primary);
  box-shadow: 0 0 0 2px color-mix(in srgb, var(--el-color-primary) 20%, transparent);
}
.struct-row input[type='checkbox'] { flex: none; width: auto; }
[data-theme='dark'] .struct-row input,
[data-theme='dark'] .struct-row select,
[data-theme='dark'] .struct-row textarea { background: var(--bg); border-color: var(--border); color: var(--ink); }
</style>
