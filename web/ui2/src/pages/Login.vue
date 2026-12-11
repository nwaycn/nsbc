<template>
  <div class="min-h-screen flex items-center justify-center bg-gradient-to-br from-[#0F0F10] via-[#1A1433] to-[#2D1B5E]">
    <div class="login-card rounded-2xl shadow-pop p-8 w-[400px] border border-black/5">
      <div class="flex items-center gap-3 mb-5">
        <div class="w-10 h-10 rounded-xl bg-gradient-to-br from-blue-500 to-blue-700 flex items-center justify-center shadow-lg shadow-blue-600/30">
          <i class="fa-solid fa-server text-white text-lg"></i>
        </div>
        <div>
          <h1 class="text-xl font-bold text-slate-800">{{ t('NSBC Console') }}</h1>
          <p class="text-xs text-slate-500">{{ t('Session Border Controller') }}</p>
        </div>
      </div>

      <form @submit.prevent="doLogin">
        <!-- 布局对齐旧版 web/static/index.html:556-596：
             旧版是「左标签(w-16,右对齐) + 右输入框」的横向行（field-label / field-input 家族），
             ui2 此前是纵向堆叠 —— 登录卡是首屏最显眼的表面，视觉必须一致。 -->
        <div class="space-y-4">
          <div class="flex items-center gap-3">
            <label class="field-label w-16 flex-shrink-0 text-right mb-0">{{ t('Username') }}</label>
            <el-input v-model="form.username" class="flex-1" placeholder="admin" autocomplete="username"></el-input>
          </div>
          <div class="flex items-center gap-3">
            <label class="field-label w-16 flex-shrink-0 text-right mb-0">{{ t('Password') }}</label>
            <el-input v-model="form.password" type="password" show-password class="flex-1"
              placeholder="••••••••" autocomplete="current-password"></el-input>
          </div>
          <div class="flex items-center gap-3">
            <label class="field-label w-16 flex-shrink-0 text-right mb-0">{{ t('Captcha') }}</label>
            <div class="flex items-center gap-2">
              <el-input v-model="form.captcha_code" class="w-24"
                :placeholder="t('Captcha')" maxlength="6" autocomplete="off"></el-input>
              <div class="flex-shrink-0 relative">
                <div v-if="captchaSvg" v-html="captchaSvg"
                  class="h-9 w-24 border border-gray-300 rounded cursor-pointer overflow-hidden bg-white"
                  @click="refreshCaptcha" :title="t('Click to refresh captcha')"></div>
                <div v-else class="h-9 w-24 border border-gray-300 rounded bg-gray-100 flex items-center justify-center text-xs text-gray-400">
                  <i class="fa-solid fa-spinner fa-spin mr-1"></i>{{ t('Loading...') }}
                </div>
              </div>
              <button @click="refreshCaptcha" type="button"
                class="flex-shrink-0 p-2 border border-gray-300 rounded hover:bg-gray-50 text-gray-500 hover:text-blue-600"
                :title="t('Refresh captcha')">
                <i class="fa-solid fa-rotate-right"></i>
              </button>
            </div>
          </div>
          <el-button type="primary" size="large" class="w-full mt-2" :loading="loading" native-type="submit">
            <i class="fa-solid fa-right-to-bracket mr-2"></i>
            {{ loading ? t('Signing in...') : t('Sign in') }}
          </el-button>
          <p v-if="error" class="text-red-600 text-sm text-center bg-red-50 border border-red-100 rounded py-2 px-3 mt-2">{{ error }}</p>
        </div>
      </form>

      <div class="mt-6 pt-4 border-t border-gray-100 text-xs text-gray-400 flex items-center justify-between">
        <span>{{ t('NSBC v2.5.5 · Secure Login · IP') }} {{ clientIp }}</span>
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
import { takeStashedSetupPassword } from '@/stores/setup.js';

// 旧版：web/static/js/app-core.js 的登录区（captchaSvg + refreshCaptcha + login）
const router = useRouter();
const { login, state: auth } = useAuth();

// 旧版：web/static/js/app-core.js:1117
//   const loginForm = reactive({ username: 'admin', password: 'admin', captcha_code: '' });
// 旧版密码框默认预填 'admin'，实测确认（登录页 input[autocomplete=current-password].value === 'admin'）。
// 这里保持同口径，避免两版登录页初始状态不一致。
const form = reactive({ username: 'admin', password: 'admin', captcha_code: '' });
const captchaSvg = ref('');
const captchaId = ref('');
const loading = ref(false);
const error = ref('');
// 旧版 clientIp 是死变量（恒为 '---'，从未被赋值），此处保持同口径
const clientIp = ref('---');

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

onMounted(() => {
  // 初始化向导生成的一次性密码预填登录框（只在本标签页有效，与旧版一致）
  const sp = takeStashedSetupPassword();
  if (sp) form.password = sp;
  refreshCaptcha();
});
</script>

<style scoped>
.captcha-box { background:#fff; border-radius:8px; padding:6px; }
.captcha-box :deep(svg) { width:100%; height:44px; }
</style>
