import { createPinia } from 'pinia';

// 全局唯一的 pinia 实例。
//
// 为什么单独成模块（而不是直接写在 main.js 里）：
//   各 store 的「兼容层」（模块级函数导出：t / getLang / setTheme / clearSession …）
//   需要在组件之外解析 store —— 例如 main.js 顶层取 getLang()、
//   api/client.js 的 401 处理器里调 auth store 的 action。
//   若 createPinia() 写在 main.js 的函数体里，main.js 的 import 会先于函数体求值，
//   那些位置只能依赖 activePinia 的时序（此刻还没 setActivePinia）。
//   这里提前建好实例，各处统一用显式实例 useXxxStore(pinia) 解析 ⇒ 与调用时序无关。
//
// main.js 负责 app.use(pinia) 装配，app.use 必须在 app.mount() 之前。
export const pinia = createPinia();

export default pinia;
