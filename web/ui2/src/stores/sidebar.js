import { reactive, ref } from 'vue';
import { defineStore, storeToRefs } from 'pinia';
import { pinia } from './pinia.js';

// 侧边栏状态（收缩态 + 各分组展开态），localStorage 持久化。
// 键名前缀 nsbc_sidebar_ 与旧版（nsbc_theme / nsbc_lang / nsbc_tenant_id）不冲突。
const COLLAPSED_KEY = 'nsbc_sidebar_collapsed';
const GROUPS_KEY = 'nsbc_sidebar_groups';

// 分组 key 与 AppSideBar.vue 的 menuGroups[].key 一一对应；
// 缺项默认展开（新增分组时不必改 localStorage 兼容逻辑）。
export const SIDEBAR_GROUP_KEYS = [
  'monitoring',
  'business',
  'billing',
  'system',
  'extapi',
];

function readCollapsed() {
  try { return localStorage.getItem(COLLAPSED_KEY) === '1'; } catch (e) { return false; }
}

function readGroups() {
  let saved = null;
  try { saved = JSON.parse(localStorage.getItem(GROUPS_KEY) || 'null'); } catch (e) { saved = null; }
  const state = {};
  for (const k of SIDEBAR_GROUP_KEYS) {
    state[k] = saved && typeof saved[k] === 'boolean' ? saved[k] : true;
  }
  return state;
}

export const useSidebarStore = defineStore('sidebar', () => {
  const collapsed = ref(readCollapsed());
  const groups = reactive(readGroups());

  function setCollapsed(v) {
    collapsed.value = !!v;
    try { localStorage.setItem(COLLAPSED_KEY, collapsed.value ? '1' : '0'); } catch (e) {}
  }

  function toggleCollapsed() {
    setCollapsed(!collapsed.value);
  }

  function toggleGroup(key) {
    if (!(key in groups)) return;
    groups[key] = !groups[key];
    try { localStorage.setItem(GROUPS_KEY, JSON.stringify(groups)); } catch (e) {}
  }

  return { collapsed, groups, setCollapsed, toggleCollapsed, toggleGroup };
});

// ===== 兼容层：保持既有模块级导出面 =====
let _store = null;
function sidebarStore() {
  if (!_store) _store = useSidebarStore(pinia);
  return _store;
}

export function setCollapsed(v) {
  sidebarStore().setCollapsed(v);
}

export function toggleCollapsed() {
  sidebarStore().toggleCollapsed();
}

export function toggleGroup(key) {
  sidebarStore().toggleGroup(key);
}

export function useSidebar() {
  const store = sidebarStore();
  const { collapsed, groups } = storeToRefs(store);
  return {
    // collapsed / groups 保持 ref 形态：
    //   AppSideBar 模板用 `collapsed`（编译为 _unref(collapsed)）与
    //   `groups[g.key]`（编译为 _unref(groups)[g.key]）—— 都要求真正的 ref。
    collapsed,
    groups,
    toggleCollapsed: store.toggleCollapsed,
    toggleGroup: store.toggleGroup,
    setCollapsed: store.setCollapsed,
  };
}
