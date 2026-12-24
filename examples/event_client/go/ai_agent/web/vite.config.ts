import react from '@vitejs/plugin-react'
import { defineConfig } from 'vite'

// 构建产物由 Go 侧 embed（internal/admin/crud-ui）托管，因此 base 用根路径。
// 开发期 `npm run dev` 通过 proxy 直连本地 nsbc agent（:8080），避免跨域。
export default defineConfig({
  plugins: [react()],
  base: '/',
  server: {
    port: 5173,
    proxy: {
      '/admin': 'http://127.0.0.1:8080',
      '/health': 'http://127.0.0.1:8080',
    },
  },
  build: {
    // 直接输出到 Go embed 目录（internal/admin/crud-ui），`npm run build` 即完成前端发布；
    // emptyOutDir 必须显式开启：outDir 在工程根之外，Vite 默认不会清理。
    outDir: '../internal/admin/crud-ui',
    emptyOutDir: true,
    chunkSizeWarningLimit: 1600,
    rollupOptions: {
      output: {
        // 按依赖拆包：antd 体积大且变动少，单独成 chunk 利于浏览器缓存
        manualChunks(id: string) {
          if (!id.includes('node_modules')) return
          if (id.includes('@ant-design') || id.includes('/antd/')) return 'antd'
          if (id.includes('react-router')) return 'react'
          if (id.includes('/react/') || id.includes('/react-dom/') || id.includes('scheduler')) return 'react'
          return
        },
      },
    },
  },
})
