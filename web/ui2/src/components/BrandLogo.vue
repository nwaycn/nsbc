<template>
  <svg
    xmlns="http://www.w3.org/2000/svg"
    viewBox="0 0 64 64"
    :width="size"
    :height="size"
    fill="none"
    role="img"
    aria-label="NSBC"
    class="block shrink-0"
  >
    <defs>
      <linearGradient :id="`${uid}-bg`" x1="6" y1="4" x2="58" y2="60" gradientUnits="userSpaceOnUse">
        <stop offset="0%" stop-color="#7683EB" />
        <stop offset="52%" stop-color="#5E6AD2" />
        <stop offset="100%" stop-color="#3E47A8" />
      </linearGradient>
      <linearGradient :id="`${uid}-rim`" x1="10" y1="6" x2="54" y2="58" gradientUnits="userSpaceOnUse">
        <stop offset="0%" stop-color="#FFFFFF" stop-opacity="0.32" />
        <stop offset="50%" stop-color="#FFFFFF" stop-opacity="0.06" />
        <stop offset="100%" stop-color="#1E2468" stop-opacity="0.28" />
      </linearGradient>
      <linearGradient :id="`${uid}-mark`" x1="16" y1="16" x2="48" y2="48" gradientUnits="userSpaceOnUse">
        <stop offset="0%" stop-color="#FFFFFF" />
        <stop offset="100%" stop-color="#DDE3FF" />
      </linearGradient>
      <linearGradient :id="`${uid}-bridge`" x1="20" y1="19" x2="44" y2="45" gradientUnits="userSpaceOnUse">
        <stop offset="0%" stop-color="#99F6E4" />
        <stop offset="100%" stop-color="#38BDF8" />
      </linearGradient>
    </defs>

    <rect x="2" y="2" width="60" height="60" rx="15" :fill="`url(#${uid}-bg)`" />
    <rect x="2.75" y="2.75" width="58.5" height="58.5" rx="14.25" :stroke="`url(#${uid}-rim)`" stroke-width="1.5" />

    <path
      v-if="size >= 36"
      d="M32 9.5L49 15.2C50.2 15.6 51 16.7 51 18V31.5C51 42.3 43.3 50.4 32 54.5C20.7 50.4 13 42.3 13 31.5V18C13 16.7 13.8 15.6 15 15.2L32 9.5Z"
      stroke="#FFFFFF"
      stroke-width="1.6"
      stroke-linejoin="round"
      opacity="0.22"
    />

    <rect x="17" y="18" width="6.5" height="28" rx="3.25" :fill="`url(#${uid}-mark)`" />
    <rect x="40.5" y="18" width="6.5" height="28" rx="3.25" :fill="`url(#${uid}-mark)`" />
    <path
      d="M20.25 21.25L43.75 42.75"
      :stroke="`url(#${uid}-bridge)`"
      stroke-width="6.5"
      stroke-linecap="round"
    />

    <circle cx="20.25" cy="21.25" r="2.2" fill="#FFFFFF" />
    <circle cx="43.75" cy="42.75" r="2.2" fill="#FFFFFF" />
    <circle cx="32" cy="32" r="2.6" fill="#FFFFFF" />
  </svg>
</template>

<script setup>
import { useId } from 'vue';

// 品牌图标组件：根据尺寸自动裁剪次要细节，使用独立渐变 ID 避免同页多实例冲突
defineProps({
  size: {
    type: Number,
    default: 28,
  },
});

const uid = useId();
</script>
