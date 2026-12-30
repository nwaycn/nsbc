<template>
  <div class="min-h-screen flex items-center justify-center bg-gradient-to-br from-[#0F0F10] via-[#1A1433] to-[#2D1B5E]">
    <div class="login-card rounded-2xl shadow-pop p-8 w-[480px] border border-black/5">
      <div class="flex items-center gap-3 mb-5">
        <div class="w-10 h-10 rounded-xl bg-gradient-to-br from-emerald-500 to-emerald-700 flex items-center justify-center shadow-lg shadow-emerald-600/30">
          <i class="fa-solid fa-database text-white text-lg"></i>
        </div>
        <div>
          <h1 class="text-xl font-bold text-slate-800">{{ t('System initialization') }}</h1>
          <p class="text-xs text-slate-500">{{ t('First run — choose a database') }}</p>
        </div>
      </div>

      <!-- 未提交：配置数据库 -->
      <div v-if="!done" class="space-y-3">
        <p class="text-xs text-slate-500 leading-relaxed">
          {{ t('Security tokens are generated automatically. A fresh database is bootstrapped with admin / Admin123 (override with NSBC_DEFAULT_ADMIN_PW); an existing database keeps its current password — only choose where the database lives.') }}
        </p>

        <!-- 仅在服务端显式设置 NSBC_SETUP_LOOPBACK_ONLY=1 时才会出现（默认允许远程初始化） -->
        <p v-if="setupBlocked"
           class="text-[11px] leading-relaxed text-amber-700 bg-amber-50 border border-amber-200 rounded py-2 px-3">
          {{ t('The server sets NSBC_SETUP_LOOPBACK_ONLY=1, so initialisation is only allowed from this machine. Remove that environment variable and restart nsbc-web, or access it through an SSH port forward from an admin host.') }}
        </p>

        <div class="flex items-center gap-3">
          <label class="field-label w-20 flex-shrink-0 text-right mb-0">{{ t('Database') }}</label>
          <el-select v-model="form.backend" style="width:100%" @change="onBackendChange">
            <el-option :label="t('SQLite (single node, recommended)')" value="sqlite"></el-option>
            <el-option label="PostgreSQL" value="postgres"></el-option>
            <el-option label="MySQL" value="mysql"></el-option>
          </el-select>
        </div>

        <p v-if="form.backend === 'sqlite'" class="text-[11px] text-gray-400 break-all pl-[92px]">
          {{ t('Will be created automatically:') }} {{ sqlitePath }}
        </p>

        <template v-else>
          <div class="flex items-center gap-3">
            <label class="field-label w-20 flex-shrink-0 text-right mb-0">{{ t('Host') }}</label>
            <el-input v-model="form.host" placeholder="127.0.0.1"></el-input>
          </div>
          <div class="flex items-center gap-3">
            <label class="field-label w-20 flex-shrink-0 text-right mb-0">{{ t('Port') }}</label>
            <el-input v-model.number="form.port" type="number"></el-input>
          </div>
          <div class="flex items-center gap-3">
            <label class="field-label w-20 flex-shrink-0 text-right mb-0">{{ t('Database name') }}</label>
            <el-input v-model="form.database" placeholder="nsbc"></el-input>
          </div>
          <div class="flex items-center gap-3">
            <label class="field-label w-20 flex-shrink-0 text-right mb-0">{{ t('Username') }}</label>
            <el-input v-model="form.user" placeholder="nsbc"></el-input>
          </div>
          <div class="flex items-center gap-3">
            <label class="field-label w-20 flex-shrink-0 text-right mb-0">{{ t('Password') }}</label>
            <el-input v-model="form.password" type="password" placeholder="••••••••"></el-input>
          </div>
        </template>

        <el-button type="primary" class="w-full" :loading="submitting" @click="submit">
          <i class="fa-solid fa-play mr-2"></i>
          {{ submitting ? t('Initializing...') : t('Initialize and restart') }}
        </el-button>
        <p v-if="error" class="text-red-600 text-sm text-center bg-red-50 border border-red-100 rounded py-2 px-3">{{ error }}</p>
      </div>

      <!-- 已提交：显示生成的一次性凭据 -->
      <div v-else class="space-y-3">
        <p class="text-green-700 text-sm bg-green-50 border border-green-100 rounded py-2 px-3">
          <i class="fa-solid fa-circle-check mr-1"></i>{{ t('Initialization complete') }}
        </p>
        <div class="text-xs text-slate-500">{{ t('Sign in with the admin account:') }}</div>
        <div class="font-mono text-sm bg-slate-50 border border-slate-200 rounded p-3 space-y-1">
          <div>user: <b>{{ adminUser || 'admin' }}</b></div>
          <div>pass: <b>{{ adminPassword || t('keep existing password') }}</b></div>
        </div>
        <p class="text-xs text-amber-600">
          {{ restarting ? t('Restarting, the page will reload automatically…') : t('Already saved. Restart nsbc-web, then reload this page.') }}
        </p>
      </div>
    </div>
  </div>
</template>

<script setup>
import { reactive, ref, onMounted } from 'vue';
import { t } from '@/stores/i18n.js';
import { waitSetupRestart, stashSetupPassword, setupBlocked } from '@/stores/setup.js';

// 旧版：web/static/js/app-core.js 的 setup 状态机（setup.reactive + submitSetup + waitSetupRestart）
// 后端契约（web/src/setup.rs）：SetupReq = { backend, host, port, user, password, database }
//   —— deny_unknown_fields，且**没有** admin_password 字段（管理员密码由服务端生成）
const form = reactive({
  backend: 'sqlite',
  host: '127.0.0.1',
  port: 5432,
  user: 'nsbc',
  password: '',
  database: 'nsbc',
});

const sqlitePath = ref('');
const submitting = ref(false);
const done = ref(false);
const restarting = ref(false);
const error = ref('');
const adminUser = ref('');
const adminPassword = ref('');

function onBackendChange(v) {
  // 切到 sqlite 用默认端口，切回 pg/mysql 用 5432/3306
  form.port = v === 'mysql' ? 3306 : 5432;
}

onMounted(async () => {
  try {
    const res = await fetch('/setup/status', { cache: 'no-store' });
    const data = await res.json().catch(() => null);
    sqlitePath.value = (data && data.sqlite_path) || '';
  } catch (e) { /* ignore */ }
});

async function submit() {
  submitting.value = true;
  error.value = '';
  try {
    const res = await fetch('/setup', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({
        backend: form.backend,
        host: form.host,
        port: Number(form.port) || 0,
        user: form.user,
        password: form.password,
        database: form.database,
      }),
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      throw new Error((data && data.error && data.error.message) || ('HTTP ' + res.status));
    }
    done.value = true;
    adminUser.value = (data && data.admin_user) || 'admin';
    adminPassword.value = (data && data.admin_password) || '';
    if (adminPassword.value) stashSetupPassword(adminPassword.value);
    if (data && data.restart) {
      restarting.value = true;
      await waitSetupRestart(() => {
        restarting.value = false;
        error.value = t('Auto restart did not complete. Please restart nsbc-web manually.');
      });
    }
  } catch (e) {
    error.value = e.message;
  } finally {
    submitting.value = false;
  }
}
</script>
