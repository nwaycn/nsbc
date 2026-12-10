import { createApp } from 'vue';
import ElementPlus from 'element-plus';
import * as ElementPlusIconsVue from '@element-plus/icons-vue';
import 'element-plus/dist/index.css';
import '@/styles/main.css';

import App from './App.vue';
import router from './router/index.js';
import { t, getLang, setLang } from './stores/i18n.js';

const app = createApp(App);

app.use(ElementPlus);
for (const [key, component] of Object.entries(ElementPlusIconsVue)) {
  app.component(key, component);
}

// 模板里直接用 t() / getLang() / setLang()
app.config.globalProperties.t = t;
app.config.globalProperties.getLang = getLang;
app.config.globalProperties.setLang = setLang;

document.documentElement.lang = getLang() === 'zh' ? 'zh-CN' : 'en';
app.use(router);
app.mount('#app');
