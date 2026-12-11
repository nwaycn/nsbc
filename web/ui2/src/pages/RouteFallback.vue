<template>
  <!-- 未知路由兜底 —— 对齐旧版 web/static/index.html:790 的 v-else 分支：
       旧版对任何不匹配的 hash 显示「从左侧选择菜单项开始」，而不是空白页。
       ui2 用 vue-router，未知 path 会渲染空 router-view（整页白），这里补上同款提示。 -->
  <div class="text-center text-gray-500 py-20">
    <i class="fa-solid fa-hand-point-right text-4xl mb-4"></i>
    <p>{{ t('Select a module from the sidebar to start') }}</p>
  </div>
</template>

<script setup>
import { t } from '@/stores/i18n.js';
</script>
