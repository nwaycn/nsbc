<template>
  <div class="min-h-screen flex items-center justify-center bg-gradient-to-br from-[#0F0F10] via-[#1A1433] to-[#2D1B5E]">
    <div class="login-card rounded-2xl shadow-pop p-8 w-[480px] border border-black/5">
      <div class="flex items-center gap-3 mb-5">
        <div class="w-10 h-10 rounded-xl bg-gradient-to-br from-emerald-500 to-emerald-700 flex items-center justify-center shadow-lg shadow-emerald-600/30">
          <i class="fa-solid fa-database text-white text-lg"></i>
        </div>
        <div>
          <h1 class="text-xl font-bold text-slate-800">{{ t('System initialization') }}</h1>
          <p class="text-xs text-slate-500">{{ t('Initialize and restart') }}</p>
        </div>
      </div>

      <el-alert type="info" :closable="false" class="mb-4"
        :title="t('Keep existing password') + ' · ' + (sqlitePath || 'sqlite')" />

      <label class="block text-xs text-slate-500 mb-1">{{ t('Admin Password') }}</label>
      <el-input v-model="form.admin_password" type="password" show-password class="mb-3"></el-input>

      <el-button type="primary" class="w-full" :loading="loading" @click="submit">
        {{ t('Initialize and restart') }}
      </el-button>
      <p v-if="error" class="text-red-600 text-sm mt-2">{{ error }}</p>
      <p v-if="restarting" class="text-sm text-slate-500 mt-2">{{ t('Restarting, the page will reload automatically…') }}</p>
    </div>
  </div>
</template>

<script setup>
import { reactive, ref, onMounted } from 'vue';
import { t } from '@/stores/i18n.js';

const form = reactive({ backend: 'sqlite', admin_password: '' });
const sqlitePath = ref('');
const loading = ref(false);
const restarting = ref(false);
const error = ref('');

onMounted(async () => {
  try {
    const res = await fetch('/setup/status', { cache: 'no-store' });
    const data = await res.json().catch(() => null);
    sqlitePath.value = (data && data.sqlite_path) || '';
  } catch (e) { /* ignore */ }
});

async function submit() {
  loading.value = true;
  error.value = '';
  try {
    const res = await fetch('/setup', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(form),
    });
    const data = await res.json().catch(() => ({}));
    if (!res.ok) {
      error.value = (data.error && data.error.message) || data.detail || t('Network error');
      return;
    }
    restarting.value = true;
    setTimeout(() => location.reload(), 3000);
  } catch (e) {
    error.value = e.message;
  } finally {
    loading.value = false;
  }
}
</script>
