<template>
  <el-dialog :model-value="modelValue" :title="t('Change Password')" width="420px"
    :close-on-click-modal="false" @update:model-value="$emit('update:modelValue', $event)">
    <el-form :model="form" :rules="rules" ref="formRef" label-width="110px">
      <el-form-item :label="t('Current Password')" prop="old_password">
        <el-input v-model="form.old_password" type="password" show-password autocomplete="current-password"></el-input>
      </el-form-item>
      <el-form-item :label="t('New Password')" prop="new_password">
        <el-input v-model="form.new_password" type="password" show-password autocomplete="new-password"></el-input>
      </el-form-item>
      <el-form-item :label="t('Confirm New Password')" prop="confirm_password">
        <el-input v-model="form.confirm_password" type="password" show-password autocomplete="new-password"></el-input>
      </el-form-item>
    </el-form>
    <template #footer>
      <el-button @click="$emit('update:modelValue', false)">{{ t('Cancel') }}</el-button>
      <el-button type="primary" :loading="loading" @click="submit">{{ t('Confirm') }}</el-button>
    </template>
  </el-dialog>
</template>

<script setup>
import { reactive, ref, watch, computed } from 'vue';
import { ElMessage } from 'element-plus';
import API from '@/api/client.js';
import StepUp from '@/api/stepup.js';
import { t } from '@/stores/i18n.js';

const props = defineProps({ modelValue: { type: Boolean, default: false } });
const emit = defineEmits(['update:modelValue']);

const formRef = ref(null);
const loading = ref(false);
const form = reactive({ old_password: '', new_password: '', confirm_password: '' });

const rules = computed(() => ({
  old_password: [{ required: true, message: () => t('Please enter current password'), trigger: 'blur' }],
  new_password: [
    { required: true, message: () => t('Please enter new password'), trigger: 'blur' },
    { min: 12, message: () => t('Password must be at least 12 characters'), trigger: 'blur' },
    {
      validator: (_, v, cb) => {
        if (!v) return cb();
        let c = 0;
        if (/[a-z]/.test(v)) c++;
        if (/[A-Z]/.test(v)) c++;
        if (/\d/.test(v)) c++;
        if (/[^a-zA-Z0-9]/.test(v)) c++;
        c >= 3 ? cb() : cb(new Error(t('Password must contain at least 3 of: uppercase, lowercase, digit, symbol')));
      },
      trigger: 'blur',
    },
  ],
  confirm_password: [
    { required: true, message: () => t('Please confirm new password'), trigger: 'blur' },
    {
      validator: (_, v, cb) => (v === form.new_password ? cb() : cb(new Error(t('Passwords do not match')))),
      trigger: 'blur',
    },
  ],
}));

watch(() => props.modelValue, (v) => {
  if (v) { form.old_password = ''; form.new_password = ''; form.confirm_password = ''; }
});

async function submit() {
  if (!formRef.value) return;
  try { await formRef.value.validate(); } catch { return; }
  loading.value = true;
  try {
    const res = await fetch('/api/v1/auth/change-password', {
      method: 'POST',
      headers: { ...API.headers(true), Authorization: 'Bearer ' + (localStorage.getItem('nsbc_token') || '') },
      body: JSON.stringify({ old_password: form.old_password, new_password: form.new_password }),
    });
    const data = await res.json().catch(() => ({}));
    if (res.ok) {
      ElMessage.success(t('Password changed. Please log in again.'));
      StepUp.clear();
      emit('update:modelValue', false);
      setTimeout(() => { localStorage.clear(); window.location.hash = '#/login'; }, 800);
    } else {
      const msg = (data.error && data.error.message) || data.detail || t('Password change failed');
      ElMessage.error(msg);
    }
  } catch (e) {
    ElMessage.error(t('Network error') + ': ' + e.message);
  } finally {
    loading.value = false;
  }
}
</script>
