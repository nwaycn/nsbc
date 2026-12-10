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
      <div class="flex items-center gap-2 pb-3 mb-3 border-b" style="border-color:var(--border)">
        <i class="fa-solid fa-user-circle text-blue-400"></i>
        <span class="user-panel-title font-semibold text-sm">{{ auth.user }}</span>
        <span class="px-1.5 py-0.5 rounded text-[10px] font-semibold"
          :class="auth.role === 'L2' ? 'bg-red-500/20 text-red-300' : auth.role === 'L1' ? 'bg-amber-500/20 text-amber-300' : 'bg-blue-500/20 text-blue-300'">
          {{ auth.role }}
        </span>
      </div>

      <!-- 操作 -->
      <div>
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
import { ref } from 'vue';
import { useAuth } from '@/stores/auth.js';
import { t } from '@/stores/i18n.js';
import ChangePasswordDialog from '@/components/ChangePasswordDialog.vue';

const auth = useAuth().state;
const popRef = ref(null);
const showPwdDialog = ref(false);

function closeMenu() {
  try { if (popRef.value && popRef.value.hide) popRef.value.hide(); } catch (e) {}
}
function openChangePassword() { closeMenu(); showPwdDialog.value = true; }
function doLogout() { closeMenu(); useAuth().logout(); }
</script>
