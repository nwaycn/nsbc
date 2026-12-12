<template>
  <!-- 外壳：侧栏（自带品牌头，全高）+ 右侧内容列（顶栏 + 内容）
       侧栏与内容列各自独立滚动；侧栏宽度有过渡，折叠时是「滑过去」而不是瞬移。 -->
  <div class="shell">
    <AppSideBar />
    <div class="shell-main">
      <AppTopBar />
      <main class="shell-content">
        <slot />
      </main>
    </div>
  </div>
</template>

<script setup>
import AppTopBar from './AppTopBar.vue';
import AppSideBar from './AppSideBar.vue';
</script>
