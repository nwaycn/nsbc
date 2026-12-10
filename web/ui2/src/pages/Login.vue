<template>
  <div class="min-h-screen flex items-center justify-center bg-gradient-to-br from-[#0F0F10] via-[#1A1433] to-[#2D1B5E]">
    <div class="login-card rounded-2xl shadow-pop p-8 w-[400px] border border-black/5">
      <div class="flex items-center gap-3 mb-5">
        <div class="w-10 h-10 rounded-xl bg-gradient-to-br from-blue-500 to-blue-700 flex items-center justify-center shadow-lg shadow-blue-600/30">
          <i class="fa-solid fa-server text-white text-lg"></i>
        </div>
        <div>
          <h1 class="text-xl font-bold text-slate-800">{{ t('NSBC Console') }}</h1>
          <p class="text-xs text-slate-500">{{ t('Secure Login') }}</p>
        </div>
      </div>

      <form @submit.prevent="doLogin">
        <label class="block text-xs text-slate-500 mb-1">{{ t('Username') }}</label>
        <el-input v-model="form.username" size="large" class="mb-3" autocomplete="username"></el-input>

        <label class="block text-xs text-slate-500 mb-1">{{ t('Password') }}</label>
        <el-input v-model="form.password" size="large" type="password" show-password class="mb-3"
          autocomplete="current-password"></el-input>

        <div v-if="captchaSvg" class="mb-3">
          <div class="captcha-box mb-2" v-html="captchaSvg"></div>
          <el-input v-model="form.captcha_code" size="large" :placeholder="t('Captcha')" autocomplete="off"></el-input>
        </div>

        <el-button type="primary" size="large" class="w-full" :loading="loading" native-type="submit">
          {{ t('Sign in') }}
        </el-button>
        <p v-if="error" class="text-red-600 text-sm text-center bg-red-50 border border-red-100 rounded py-2 px-3 mt-2">{{ error }}</p>
      </form>

      <div class="mt-6 pt-4 border-t border-gray-100 text-xs text-gray-400 flex items-center justify-between">
        <span>NSBC v2.5.5</span>
        <span class="flex items-center gap-1">
          <button @click="setLang('en')" :class="getLang() === 'en' ? 'text-blue-600 font-semibold' : 'text-gray-400 hover:text-gray-600'" class="transition-colors">EN</button>
          <span class="text-gray-300">|</span>
          <button @click="setLang('zh')" :class="getLang() === 'zh' ? 'text-blue-600 font-semibold' : 'text-gray-400 hover:text-gray-600'" class="transition-colors">中文</button>
        </span>
      </div>
    </div>
  </div>
</template>

<script setup>
import { reactive, ref, onMounted } from 'vue';
import { useRouter } from 'vue-router';
import API from '@/api/client.js';
import { useAuth } from '@/stores/auth.js';
import { t, getLang, setLang } from '@/stores/i18n.js';

const router = useRouter();
const { login, state: auth } = useAuth();

const form = reactive({ username: 'admin', password: '', captcha_code: '' });
const captchaSvg = ref('');
const captchaId = ref('');
const loading = ref(false);
const error = ref('');

async function refreshCaptcha() {
  try {
    const r = await API.get('/auth/captcha');
    captchaId.value = r.captcha_id;
    captchaSvg.value = r.svg;
  } catch (e) { /* 验证码加载失败不阻塞登录 */ }
}

async function doLogin() {
  loading.value = true;
  error.value = '';
  try {
    await login(form.username, form.password, { captcha_id: captchaId.value, captcha_code: form.captcha_code });
    await router.push('/realtime');
  } catch (e) {
    error.value = e.message;
    form.captcha_code = '';
    refreshCaptcha();
  } finally {
    loading.value = false;
  }
}

onMounted(refreshCaptcha);
</script>

<style scoped>
.captcha-box { background:#fff; border-radius:8px; padding:6px; }
.captcha-box :deep(svg) { width:100%; height:44px; }
</style>
