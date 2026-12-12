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
        <button class="user-menu-item" @click="openChangePassword">
          <i class="fa-solid fa-key"></i><span>{{ t('Change Password') }}</span>
        </button>

        <!-- 旧版纯静态 UI 入口（两版并存对照）
             带当前 hash：旧版没有 hash 时按 app-core.js:1139 落到 /realtime，
             会把用户从当前功能页（如 #/tenants）甩到实时总览；
             反向（旧版 → ui2）走 index.html:25 的 ?ui=v2 跳转，本来就保留 hash，
             这里补齐反向，做到往返对称。 -->
        <a class="user-menu-item" :href="legacyHref" :title="t('Legacy UI')">
          <i class="fa-solid fa-code-branch"></i><span>{{ t('Legacy UI') }}</span>
        </a>

        <button class="user-menu-item danger" @click="doLogout">
          <i class="fa-solid fa-right-from-bracket"></i><span>{{ t('Logout') }}</span>
        </button>
      </div>
    </div>
  </el-popover>

  <ChangePasswordDialog v-model="showPwdDialog" />
</template>

<script setup>
import { computed, ref } from 'vue';
import { useRoute } from 'vue-router';
import { useAuth } from '@/stores/auth.js';
import { t } from '@/stores/i18n.js';
import ChangePasswordDialog from '@/components/ChangePasswordDialog.vue';

const auth = useAuth().state;
const route = useRoute();
const popRef = ref(null);
const showPwdDialog = ref(false);

// 回旧版 UI 的链接：带上当前 hash，让两版往返对称。
// 旧版 hash 路由集合（web/static/index.html 的 v-if/v-else-if 分支，共 29 个）
// 与 ui2 的路由表一致 ⇒ 当前页在旧版同样存在，带 hash 过去能落到同一页。
// 例外：/login 与 /setup 是 ui2 独有的（旧版的登录卡/向导是内嵌条件渲染，
// 不走 hash 路由）⇒ 这两个不带 hash，否则旧版会命中 v-else 兜底页。
const LEGACY_ONLY_UI_ROUTES = new Set(['/login', '/setup']);
const legacyHref = computed(() => {
  const p = route.path;
  if (!p || p === '/' || LEGACY_ONLY_UI_ROUTES.has(p)) return '/index.html';
  return '/index.html#' + p;
});

function closeMenu() {
  try { if (popRef.value && popRef.value.hide) popRef.value.hide(); } catch (e) {}
}
function openChangePassword() { closeMenu(); showPwdDialog.value = true; }
function doLogout() { closeMenu(); useAuth().logout(); }
</script>
