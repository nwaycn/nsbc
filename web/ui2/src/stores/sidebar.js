import { reactive, ref } from 'vue';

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

const collapsed = ref(readCollapsed());
const groups = reactive(readGroups());

export function setCollapsed(v) {
  collapsed.value = !!v;
  try { localStorage.setItem(COLLAPSED_KEY, collapsed.value ? '1' : '0'); } catch (e) {}
}

export function toggleCollapsed() {
  setCollapsed(!collapsed.value);
}

export function toggleGroup(key) {
  if (!(key in groups)) return;
  groups[key] = !groups[key];
  try { localStorage.setItem(GROUPS_KEY, JSON.stringify(groups)); } catch (e) {}
}

export function useSidebar() {
  return { collapsed, groups, toggleCollapsed, toggleGroup, setCollapsed };
}
