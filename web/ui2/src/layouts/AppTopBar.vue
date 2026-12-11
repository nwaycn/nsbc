<template>
  <!-- 顶栏只管「全局作用域 + 账号」；品牌与折叠开关已移入侧栏头，
       顶栏不再需要跟着侧栏宽度伸缩（原实现里品牌块 w-60↔w-14 会让按钮飞出 200px）。 -->
  <header class="shell-topbar">
    <!-- 左：当前租户（作用域切换） -->
    <div class="topbar-scope" :title="t('Current Tenant')">
      <i class="fa-solid fa-building text-[13px]"></i>
      <el-select v-model="tenantId" size="small" style="width:170px"
        :placeholder="t('Loading...')" :loading="tenantLoading"
        @change="changeTenant">
        <el-option v-for="to in tenantOptions" :key="to.value" :value="to.value" :label="to.label"></el-option>
      </el-select>
    </div>

    <!-- 右：语言 → 主题 → 头像 -->
    <div class="flex-1 flex items-center justify-end gap-1 min-w-0">
      <el-dropdown trigger="click" @command="onLangCommand">
        <button class="topbar-btn" :title="t('Language')">
          <i class="fa-solid fa-globe"></i>
          <span class="text-sm">{{ getLang() === 'zh' ? '中文' : 'English' }}</span>
          <i class="fa-solid fa-chevron-down text-[10px] opacity-60"></i>
        </button>
        <template #dropdown>
          <el-dropdown-menu>
            <el-dropdown-item command="zh">
              <span class="flex items-center gap-2">
                <span class="inline-flex items-center justify-center w-3"><i class="fa-solid fa-check text-[10px]" v-if="getLang() === 'zh'"></i></span>
                <span>中文</span>
              </span>
            </el-dropdown-item>
            <el-dropdown-item command="en">
              <span class="flex items-center gap-2">
                <span class="inline-flex items-center justify-center w-3"><i class="fa-solid fa-check text-[10px]" v-if="getLang() === 'en'"></i></span>
                <span>English</span>
              </span>
            </el-dropdown-item>
          </el-dropdown-menu>
        </template>
      </el-dropdown>

      <el-dropdown trigger="click" @command="onThemeCommand">
        <button class="topbar-btn" :title="t('Theme')">
          <i :class="themeMode === 'system' ? 'fa-solid fa-desktop' : (themeMode === 'light' ? 'fa-solid fa-sun' : 'fa-solid fa-moon')"></i>
          <span class="text-sm">{{ themeMode === 'system' ? t('Follow system') : (themeMode === 'light' ? t('Light mode') : t('Dark mode')) }}</span>
          <i class="fa-solid fa-chevron-down text-[10px] opacity-60"></i>
        </button>
        <template #dropdown>
          <el-dropdown-menu>
            <el-dropdown-item v-for="m in themeOptions" :key="m.value" :command="m.value">
              <span class="flex items-center gap-2">
                <span class="inline-flex items-center justify-center w-3"><i class="fa-solid fa-check text-[10px]" v-if="themeMode === m.value"></i></span>
                <i :class="m.icon + ' w-3 text-center'"></i>
                <span>{{ m.label }}</span>
              </span>
            </el-dropdown-item>
          </el-dropdown-menu>
        </template>
      </el-dropdown>

      <!-- 旧版 UI 入口在头像菜单里（见 UserMenu.vue） -->
      <UserMenu />
    </div>
  </header>
</template>

<script setup>
import { computed } from 'vue';
import { useTenant } from '@/stores/tenant.js';
import { useTheme } from '@/stores/theme.js';
import { t, getLang, setLang } from '@/stores/i18n.js';
import UserMenu from './UserMenu.vue';

const { tenantId, tenantOptions, tenantLoading, changeTenant } = useTenant();
const { themeMode, setTheme } = useTheme();

const themeOptions = computed(() => ([
  { value: 'system', icon: 'fa-solid fa-desktop', label: t('Follow system') },
  { value: 'light', icon: 'fa-solid fa-sun', label: t('Light mode') },
  { value: 'dark', icon: 'fa-solid fa-moon', label: t('Dark mode') },
]));

function onLangCommand(cmd) {
  if (cmd !== getLang()) setLang(cmd);
}
function onThemeCommand(cmd) {
  if (cmd !== themeMode.value) setTheme(cmd);
}
</script>
