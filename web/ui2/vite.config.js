import { defineConfig } from 'vite';
import vue from '@vitejs/plugin-vue';
import { fileURLToPath, URL } from 'node:url';

// 构建产物直接落到 web/static/ui2/ —— Rust 侧 static_files.rs 运行时从磁盘读，
// 因此新 UI 与旧 UI（web/static/index.html）可以并存，靠 ?ui=v2 参数切换。
export default defineConfig({
  plugins: [vue()],
  base: '/ui2/',
  resolve: {
    alias: { '@': fileURLToPath(new URL('./src', import.meta.url)) },
  },
  build: {
    outDir: '../static/ui2',
    emptyOutDir: true,
    chunkSizeWarningLimit: 1600,
  },
  server: {
    port: 5173,
    proxy: {
      // 可通过 NSBC_API_TARGET=https://127.0.0.1:8443 指定对接 Docker 开发栈
      '/api': {
        target: process.env.NSBC_API_TARGET || 'https://127.0.0.1:443',
        changeOrigin: true,
        secure: false,
      },
    },
  },
});
