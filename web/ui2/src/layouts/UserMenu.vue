<template>
  <el-popover ref="popRef" placement="bottom-end" :width="264" trigger="click" popper-class="nsbc-user-pop">
    <template #reference>
      <button class="topbar-btn pl-1.5" :title="auth.user">
        <span class="topbar-avatar">{{ (auth.user || '?').slice(0, 1).toUpperCase() }}</span>
        <span class="text-sm max-w-[120px] truncate hidden md:inline">{{ auth.user }}</span>
        <i class="fa-solid fa-chevron-down text-[10px] opacity-60"></i>
      </button>
    </template>

    <div class="user-panel">
      <!-- 登录用户 -->
      <div class="flex items-center gap-2 pb-3 mb-3 border-b" style="border-color:var(--hairline)">
        <i class="fa-solid fa-user-circle" style="color:var(--accent-text)"></i>
        <span class="user-panel-title font-semibold text-sm">{{ auth.user }}</span>
        <span class="px-1.5 py-0.5 rounded text-[10px] font-semibold"
          :class="auth.role === 'L2' ? 'tint-danger' : auth.role === 'L1' ? 'tint-warning' : 'tint-accent'">
          {{ auth.role }}
        </span>
      </div>

      <!-- 操作 -->
      <div>
        <!-- 语言切换：登录页只有 EN / 中文，控制台内也必须能切 -->
        <div class="user-menu-item cursor-default">
          <i class="fa-solid fa-language"></i>
          <span class="flex-1">{{ t('Language') }}</span>
          <span class="flex gap-1">
            <button @click="switchLang('zh')" :class="lang === 'zh' ? 'text-blue-600 font-semibold' : 'text-gray-400'">中文</button>
            <span class="text-gray-300">/</span>
            <button @click="switchLang('en')" :class="lang === 'en' ? 'text-blue-600 font-semibold' : 'text-gray-400'">EN</button>
          </span>
        </div>

        <button class="user-menu-item" @click="openChangePassword">
          <i class="fa-solid fa-key"></i><span>{{ t('Change Password') }}</span>
        </button>

        <button class="user-menu-item danger" @click="doLogout">
          <i class="fa-solid fa-right-from-bracket"></i><span>{{ t('Logout') }}</span>
        </button>
      </div>
    </div>
  </el-popover>

  <ChangePasswordDialog v-model="showPwdDialog" />
</template>

<script setup>
import { ref, computed } from 'vue';
import { useAuth } from '@/stores/auth.js';
import { t } from '@/stores/i18n.js';
import { useI18n } from '@/stores/i18n.js';
import ChangePasswordDialog from '@/components/ChangePasswordDialog.vue';

const auth = useAuth().state;
const popRef = ref(null);
const showPwdDialog = ref(false);
const { state: i18nState, setLang } = useI18n();
const lang = computed(() => i18nState.lang);

function switchLang(next) {
  setLang(next);
  try { if (popRef.value && popRef.value.hide) popRef.value.hide(); } catch (e) {}
}

function closeMenu() {
  try { if (popRef.value && popRef.value.hide) popRef.value.hide(); } catch (e) {}
}
function openChangePassword() { closeMenu(); showPwdDialog.value = true; }
function doLogout() { closeMenu(); useAuth().logout(); }
</script>
