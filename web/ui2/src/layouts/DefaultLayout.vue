<template>
  <div class="min-h-screen flex flex-col bg-white">
    <AppTopBar />
    <div class="flex-1 flex min-h-0">
      <AppSideBar />
      <main class="flex-1 p-6 overflow-auto bg-[#FAFAFA] min-w-0">
        <slot />
      </main>
    </div>
  </div>
</template>

<script setup>
import AppTopBar from './AppTopBar.vue';
import AppSideBar from './AppSideBar.vue';
</script>
