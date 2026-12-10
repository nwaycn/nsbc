// 与旧版 index.html 的 Tailwind Play CDN 配置保持一致（blue=Linear 紫 accent，slate/gray=中性灰）
export default {
  content: ['./index.html', './src/**/*.{vue,js}'],
  darkMode: ['selector', '[data-theme="dark"]'],
  theme: {
    extend: {
      colors: {
        blue: { 50:'#EEF1FF',100:'#DDE2FF',200:'#BEC7FF',300:'#9FADFF',400:'#7F92F2',500:'#6E7CE5',600:'#5E6AD2',700:'#4F5BD0',800:'#404CAD',900:'#323B8A' },
        slate: { 50:'#FAFAFA',100:'#F5F5F5',200:'#E5E5E5',300:'#D4D4D4',400:'#A3A3A3',500:'#737373',600:'#525252',700:'#404040',800:'#262626',900:'#0F0F10' },
        gray:  { 50:'#FAFAFA',100:'#F5F5F5',200:'#E5E5E5',300:'#D4D4D4',400:'#A3A3A3',500:'#737373',600:'#525252',700:'#404040',800:'#262626',900:'#0F0F10' },
      },
      boxShadow: { pop: '0 24px 48px rgba(0,0,0,0.12), 0 4px 12px rgba(0,0,0,0.06)' },
    },
  },
  plugins: [],
};
