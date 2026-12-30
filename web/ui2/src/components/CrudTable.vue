<template>
  <div class="space-y-4">
    <div v-if="errorMsg" class="mb-2 p-3 rounded-lg text-sm flex items-center gap-2 tint-danger">
      <i class="fa-solid fa-triangle-exclamation"></i>{{ errorMsg }}
    </div>

    <!-- 统一的页面标题区（与各独立页面的 .ui-page-head 同构） -->
    <div class="ui-page-head">
      <span class="ui-page-icon"><i :class="entity.icon"></i></span>
      <h2 class="ui-page-title">{{ entity.label }}</h2>
      <span class="text-xs text-[var(--ink-4)] tabular-nums">{{ total }} {{ t('records') }}</span>
      <div class="ml-auto flex items-center gap-2">
        <el-select v-if="hasBoolColumn" v-model="filterEnabled" :placeholder="t('All (filter)')" size="small" style="width:110px" clearable>
          <el-option :label="t('All (filter)')" value=""></el-option>
          <el-option :label="t('Enabled')" value="true"></el-option>
          <el-option :label="t('Disabled')" value="false"></el-option>
        </el-select>

        <!-- 列显示：按实体持久化，刷新后保留 -->
        <el-popover trigger="click" :width="210" placement="bottom-end">
          <template #reference>
            <el-button size="small" :title="t('Show columns')">
              <el-icon><Operation /></el-icon>
            </el-button>
          </template>
          <div class="text-xs font-semibold mb-2">{{ t('Show columns') }}</div>
          <div class="max-h-64 overflow-auto">
            <el-checkbox v-for="c in columns" :key="c.key"
              :model-value="colVis[c.key] !== false"
              class="!h-7"
              @change="toggleCol(c.key)">{{ c.label }}</el-checkbox>
          </div>
          <div class="flex justify-end pt-2 border-t border-[var(--hairline)] mt-1">
            <el-button link size="small" @click="resetCols">{{ t('Reset') }}</el-button>
          </div>
        </el-popover>

        <!-- 行密度 -->
        <el-button size="small" :title="t('Row density')" @click="toggleDensity">
          <el-icon><component :is="density === 'small' ? 'Tickets' : 'Menu'" /></el-icon>
        </el-button>

        <el-button type="primary" size="small" @click="openCreate">
          <el-icon><Plus /></el-icon>{{ t('New') }}
        </el-button>
      </div>
    </div>

    <!-- 搜索栏：输入即搜（350ms 去抖），回车立即搜索 -->
    <div class="ui-toolbar">
      <el-input ref="searchRef" v-model="searchKeyword" size="small" style="width:260px"
        :placeholder="t('Search name/description...')" clearable
        @keyup.enter="doSearch" @clear="doSearch">
        <template #prefix><i class="fa-solid fa-magnifying-glass text-gray-400"></i></template>
        <template #suffix><span class="text-[10px] text-[var(--ink-4)] border border-[var(--hairline)] rounded px-1">/</span></template>
      </el-input>
      <el-button size="small" type="primary" @click="doSearch">
        <i class="fa-solid fa-magnifying-glass mr-1"></i>{{ t('Search') }}
      </el-button>
      <el-button size="small" @click="resetSearch">
        <i class="fa-solid fa-rotate-left mr-1"></i>{{ t('Reset') }}
      </el-button>
      <span v-if="keyword" class="text-xs text-[var(--ink-4)] ml-2">
        {{ t('Filtering') }}: "{{ keyword }}"
        <i class="fa-solid fa-xmark ml-1 cursor-pointer text-gray-300 hover:text-gray-500" @click="resetSearch"></i>
      </span>
    </div>

    <div v-loading="loading" class="min-h-[60px]">
      <el-table :data="items" border stripe :size="density" style="width:100%"
        @row-dblclick="openEdit">
        <el-table-column type="index" label="#" width="55" align="center"></el-table-column>
        <el-table-column v-for="c in visibleColumns" :key="c.key" :prop="c.key" :label="c.label" min-width="120">
          <template #default="{ row }">
            <el-tag v-if="c.type === 'bool'" :type="row[c.key] ? 'success' : 'info'" effect="light" size="small" round>
              {{ row[c.key] ? t('Enable') : t('Disable') }}
            </el-tag>
            <span v-else-if="c.type === 'json'" class="font-mono text-xs text-slate-500" :title="row[c.key]"
              style="max-width:200px;display:inline-block;overflow:hidden;text-overflow:ellipsis;white-space:nowrap;">{{ row[c.key] }}</span>
            <span v-else class="text-slate-700">{{ c.format
              ? c.format(row[c.key], row)
              : (row[c.key] != null && row[c.key] !== '' ? row[c.key] : '-') }}</span>
          </template>
        </el-table-column>
        <el-table-column :label="t('Actions')" :width="hasRowActions ? 400 : 210" align="center" fixed="right">
          <template #default="{ row }">
            <div style="display:flex; gap:4px; justify-content:center; align-items:center; flex-wrap:nowrap;">
              <!-- 实体自定义的行操作（如会议的"实时成员/生成拨号规则"），插槽缺省时行为不变 -->
              <slot name="row-actions" :row="row"></slot>
              <el-button link type="primary" size="small" @click="openEdit(row)">
                <el-icon><Edit /></el-icon>{{ t('Edit') }}
              </el-button>
              <el-button link size="small" :title="t('Copy as JSON')" @click="copyRow(row)">
                <el-icon><CopyDocument /></el-icon>
              </el-button>
              <el-popconfirm :title="t('Delete this record?')" @confirm="del(row.id)">
                <template #reference>
                  <el-button link type="danger" size="small">
                    <el-icon><Delete /></el-icon>{{ t('Delete') }}
                  </el-button>
                </template>
              </el-popconfirm>
            </div>
          </template>
        </el-table-column>
        <template #empty>
          <div class="py-10 text-center text-[var(--ink-4)]">
            <i class="fa-regular fa-folder-open text-2xl block mb-2 opacity-60"></i>
            {{ keyword ? t('No matching records') : t('No data') }}
          </div>
        </template>
      </el-table>
    </div>

    <div class="flex justify-end pt-2">
      <el-pagination v-model:current-page="page" v-model:page-size="pageSize"
        :page-sizes="[20, 50, 100, 200]" :total="total"
        layout="total, sizes, prev, pager, next" small background
        @size-change="page = 1"></el-pagination>
    </div>

    <el-dialog v-model="showModal" :title="editingId ? t('Edit') : t('Create New')" width="780px"
      destroy-on-close :before-close="beforeClose">
      <el-form class="crud-form" tag="div" :model="form" label-position="top">
        <template v-for="(f, i) in formSchema" :key="f.key">
          <el-divider v-if="!f.hidden && sectionAt(i)" class="crud-section" content-position="left">
            {{ sectionAt(i) }}
          </el-divider>
          <el-form-item v-if="!f.hidden" :label="f.label" :class="{ 'is-half': f.half }">
            <template v-if="f.type === 'select'">
              <el-select v-model="form[f.key]" :placeholder="t('Please select')" style="width:100%" clearable :disabled="locked(f)">
                <el-option v-for="o in f.options" :key="o.value" :label="o.label" :value="o.value"></el-option>
              </el-select>
            </template>
            <template v-else-if="f.type === 'async-select'">
              <el-select v-model="form[f.key]" :placeholder="t('Loading options...')" style="width:100%" clearable :loading="asyncLoading[f.key]" :disabled="locked(f)">
                <el-option v-for="o in asyncOptions[f.key]" :key="o.value" :label="o.label" :value="o.value"></el-option>
              </el-select>
            </template>
            <el-input-number v-else-if="f.type === 'number'" v-model="form[f.key]" :controls="false" style="width:100%" :disabled="locked(f)"></el-input-number>
            <el-switch v-else-if="f.type === 'bool'" v-model="form[f.key]" :active-text="t('ON')" :inactive-text="t('OFF')" :disabled="locked(f)"></el-switch>
            <template v-else-if="f.type === 'json'">
              <div class="w-full">
                <div class="flex justify-between items-center mb-1">
                  <span class="text-xs text-slate-500">{{ t('Structured data (click to toggle Raw JSON)') }}</span>
                  <el-button link size="small" type="primary" @click="rawMode[f.key] = !rawMode[f.key]">
                    {{ rawMode[f.key] ? t('Structured') : t('Raw JSON') }}
                  </el-button>
                </div>
                <el-input v-if="rawMode[f.key]" v-model="form[f.key]" type="textarea" :rows="6"
                  :placeholder="t('Valid JSON, e.g. {&quot;clip&quot;:&quot;44&quot;}')" resize="none" :disabled="locked(f)"></el-input>
                <TrunkCodecEditor v-else-if="f.editor === 'trunk-codec'" v-model="form[f.key]"></TrunkCodecEditor>
                <DpActionEditor v-else-if="f.editor === 'dp-action'" v-model="form[f.key]"></DpActionEditor>
                <DpAppChainEditor v-else-if="f.editor === 'dp-app-chain'" v-model="form[f.key]"></DpAppChainEditor>
                <TimeRangeEditor v-else-if="f.editor === 'time-ranges'" v-model="form[f.key]"></TimeRangeEditor>
                <QueueMembersEditor v-else-if="f.editor === 'queue-members'" v-model="form[f.key]"></QueueMembersEditor>
                <IvrOptionsEditor v-else-if="f.editor === 'ivr-options'" v-model="form[f.key]"></IvrOptionsEditor>
                <HaNodeListEditor v-else-if="f.editor === 'ha-node-list'" v-model="form[f.key]"></HaNodeListEditor>
                <el-input v-else v-model="form[f.key]" type="textarea" :rows="6" resize="none"
                  :placeholder="t('Enter JSON string')" :disabled="locked(f)"></el-input>
              </div>
            </template>
            <el-input v-else-if="f.type === 'textarea'" v-model="form[f.key]" type="textarea" :rows="3" resize="vertical"
              :placeholder="f.placeholder || ''" :disabled="locked(f)"></el-input>
            <el-input v-else-if="f.type === 'password'" v-model="form[f.key]" type="password" show-password
              :placeholder="f.placeholder || '••••••••'" :disabled="locked(f)"></el-input>
            <el-input v-else v-model="form[f.key]" :placeholder="f.placeholder || ''" :disabled="locked(f)"></el-input>
            <div v-if="f.help" class="text-xs text-slate-400 mt-1">{{ f.help }}</div>
            <div v-if="locked(f)" class="text-xs text-amber-600 mt-1">
              {{ t('Not editable after creation — the backend update API does not accept this field') }}
            </div>
          </el-form-item>
        </template>
      </el-form>
      <!-- 详情插槽：只在编辑/新建某个实体时显示该实体的可视化（如队列拓扑），
           不占用列表页空间。form 是实时响应式对象，子组件可随表单编辑同步刷新。 -->
      <slot name="dialog-extra" :form="form" :editing-id="editingId"></slot>
      <template #footer>
        <div class="flex items-center justify-end gap-2">
          <span v-if="dirty" class="text-xs text-[var(--warning)] mr-auto">
            <i class="fa-solid fa-circle mr-1 text-[6px] align-middle"></i>{{ t('Unsaved changes') }}
          </span>
          <el-button @click="requestClose">{{ t('Cancel') }}</el-button>
          <el-button type="primary" :loading="saving" @click="save">{{ t('Save') }}</el-button>
        </div>
      </template>
    </el-dialog>
  </div>
</template>

<script setup>
import { ref, reactive, computed, watch, nextTick, onMounted, onBeforeUnmount, useSlots } from 'vue';
import { ElMessage, ElMessageBox } from 'element-plus';
import { useDebounceFn, useEventListener, useStorage } from '@vueuse/core';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';
import TrunkCodecEditor from './editors/TrunkCodecEditor.vue';
import DpActionEditor from './editors/DpActionEditor.vue';
import DpAppChainEditor from './editors/DpAppChainEditor.vue';
import TimeRangeEditor from './editors/TimeRangeEditor.vue';
import QueueMembersEditor from './editors/QueueMembersEditor.vue';
import IvrOptionsEditor from './editors/IvrOptionsEditor.vue';
import HaNodeListEditor from './editors/HaNodeListEditor.vue';

// props 与旧版 crudTable(entity, path, columns, formSchema, asyncLoaders) 一一对应
const props = defineProps({
  entity: { type: Object, required: true },        // { label, icon }
  path: { type: String, required: true },          // 列表 API 路径
  columns: { type: Array, required: true },        // [{ key, label, type }]
  formSchema: { type: Array, required: true },     // [{ key, label, type, options, default, help, editor, section, half, hidden }]
                                                   // hidden: true → 不参与通用渲染（由 #dialog-extra 里的专用编辑器渲染），仍随表单提交
  asyncLoaders: { type: Object, default: null },   // { [formKey]: async () => [{value,label}] }
});
const emit = defineEmits(['loaded']);

const items = ref([]), total = ref(0), page = ref(1);
const filterEnabled = ref('');
const keyword = ref('');
const searchKeyword = ref('');
const searchRef = ref(null);
const showModal = ref(false), editingId = ref(null);
const form = reactive({});
const saving = ref(false);
const loading = ref(false);
const rawMode = reactive({});
const errorMsg = ref('');
const asyncOptions = reactive({});
const asyncLoading = reactive({});
const initialSnapshot = ref('');

// 偏好持久化：列显隐 / 行密度 / 每页条数 —— 每个实体独立键，互不污染
const colVis = useStorage('nsbc.crud.cols:' + props.path, {});
const density = useStorage('nsbc.crud.density', 'default');
const pageSize = useStorage('nsbc.crud.limit:' + props.path, 50);

const hasBoolColumn = computed(() => props.columns.some((c) => c.type === 'bool'));
// 行操作插槽：Conferences.vue 用它挂"实时成员/生成拨号规则"，有插槽时给操作列多留点宽度
const slots = useSlots();
const hasRowActions = computed(() => !!slots['row-actions']);
const visibleColumns = computed(() => props.columns.filter((c) => colVis.value[c.key] !== false));
const dirty = computed(() => showModal.value && JSON.stringify(form) !== initialSnapshot.value);

function toggleCol(key) {
  colVis.value = { ...colVis.value, [key]: colVis.value[key] === false ? true : false };
}
function resetCols() {
  colVis.value = {};
}
function toggleDensity() {
  density.value = density.value === 'small' ? 'default' : 'small';
}

function sectionAt(i) {
  const f = props.formSchema[i];
  if (!f || !f.section) return '';
  if (i === 0) return f.section;
  const prev = props.formSchema[i - 1];
  return prev && prev.section === f.section ? '' : f.section;
}

// ★ 后端 Create / Update DTO 的字段集常常不一致，而且两边都带
//   #[serde(deny_unknown_fields)]：HaGroupUpdate / TimeGroupUpdate 没有 name，
//   IvrMenuUpdate 连 name 和 tenant_id 都没有。整表单提交会把只在创建侧存在的
//   字段带进 PUT ⇒ serde 直接拒成 422，编辑必然失败。
//   所以 formSchema 支持逐字段声明只在某一侧提交：
//     omitOnCreate: true  → POST 时不带
//     omitOnUpdate: true  → PUT 时不带，且编辑态下控件置灰（改了也不会生效，别让人白改）
//     intOnCreate:  true  → 创建侧把布尔转成 1/0（TenantCreate.enabled 是 i64）
function locked(f) {
  return !!editingId.value && !!f.omitOnUpdate;
}

function doSearch() {
  keyword.value = (searchKeyword.value || '').trim();
  page.value = 1;
  load();
}
function resetSearch() {
  searchKeyword.value = '';
  keyword.value = '';
  page.value = 1;
  load();
}

// 输入即搜：350ms 去抖；与回车/按钮共用同一个 keyword，重复触发会被守卫挡掉
const debouncedSearch = useDebounceFn(() => {
  const kw = (searchKeyword.value || '').trim();
  if (kw === keyword.value) return;
  keyword.value = kw;
  page.value = 1;
  load();
}, 350);
watch(searchKeyword, () => debouncedSearch());

// "/" 快速聚焦搜索框（焦点不在输入控件、弹窗未打开时）
useEventListener(document, 'keydown', (e) => {
  if (e.key !== '/' || showModal.value) return;
  const tag = (document.activeElement && document.activeElement.tagName) || '';
  if (['INPUT', 'TEXTAREA', 'SELECT'].includes(tag)) return;
  e.preventDefault();
  searchRef.value?.focus?.();
});

async function load() {
  const q = new URLSearchParams({ limit: pageSize.value, offset: (page.value - 1) * pageSize.value });
  if (filterEnabled.value) q.set('enabled', filterEnabled.value);
  if (keyword.value) q.set('keyword', keyword.value);
  errorMsg.value = '';
  loading.value = true;
  try {
    const r = await API.get(props.path + '?' + q.toString());
    items.value = r.items || [];
    total.value = r.total || items.value.length;
    emit('loaded', { items: items.value, total: total.value });
  } catch (e) {
    items.value = [];
    total.value = 0;
    errorMsg.value = t('Load failed: ') + (e.message || e) + t(' (check backend build / DB availability / login expiry)');
  } finally {
    loading.value = false;
  }
}

async function loadAsyncOptions() {
  if (!props.asyncLoaders) return;
  await Promise.all(Object.entries(props.asyncLoaders).map(async ([key, fn]) => {
    asyncLoading[key] = true;
    try { asyncOptions[key] = await fn(form); } catch (e) { asyncOptions[key] = []; }
    finally { asyncLoading[key] = false; }
  }));
}

/* 级联下拉：字段声明 deps:['<父字段>'] 时，父字段变化 → 清空自身并重新拉取。
 * loader 会收到当前 form，可据此按父字段过滤（如"按账户拉费率组"）。 */
const depSig = computed(() => {
  const o = {};
  (props.formSchema || []).forEach((f) => {
    if (f.deps && f.deps.length) o[f.key] = f.deps.map((d) => form[d] ?? '').join('|');
  });
  return o;
});
watch(depSig, async (nv, ov) => {
  if (!props.asyncLoaders) return;
  for (const k of Object.keys(nv)) {
    if (nv[k] === ((ov || {})[k] ?? '')) continue;
    form[k] = '';
    const fn = props.asyncLoaders[k];
    if (!fn) continue;
    asyncLoading[k] = true;
    try { asyncOptions[k] = await fn(form); } catch (e) { asyncOptions[k] = []; }
    finally { asyncLoading[k] = false; }
  }
});

function snapshot() {
  initialSnapshot.value = JSON.stringify(form);
}

function openCreate() {
  Object.keys(form).forEach((k) => delete form[k]);
  Object.keys(rawMode).forEach((k) => delete rawMode[k]);
  props.formSchema.forEach((f) => {
    form[f.key] = f.type === 'bool' ? true : (f.default ?? '');
    if (f.editor) rawMode[f.key] = false;
  });
  if (props.formSchema.some((f) => f.key === 'tenant_id')) form.tenant_id = API.tenantId();
  editingId.value = null;
  showModal.value = true;
  nextTick(snapshot);
}

function openEdit(row) {
  Object.keys(form).forEach((k) => delete form[k]);
  Object.keys(rawMode).forEach((k) => delete rawMode[k]);
  Object.assign(form, row);
  props.formSchema.forEach((f) => {
    // ★ 后端把 enabled 之类的开关列存成 i64（0/1），且只有部分实体挂了
    //   bool_i64::serialize（tenants / trunk 的 ims_* 等没挂）⇒ 列表 API 返回数字 1。
    //   而 el-switch 的 modelValue 只认布尔，Element Plus 的归一逻辑
    //   （[activeValue,inactiveValue].includes(v) || emit(inactiveValue)）
    //   会把不匹配的 1 立刻改写成 false ⇒ 弹窗一打开开关就显示「关」，
    //   保存时把 enabled=false 回写库 ⇒ 启用中的记录被静默禁用。
    //   这里统一转成真正的布尔，开关显示与库里的值一致。
    //
    //   只在该字段确实存在于行数据里时才转：表单键名与后端字段名不一致时
    //   （trunk 的 rfc5626_enabled ↔ 后端 rfc5626）row[f.key] 是 undefined，
    //   若无条件写成 false，保存时就会把 undefined 变成 false 回写 ⇒ 反而损坏数据。
    //   保持 undefined 则 save() 会跳过该字段（v === undefined 直接 return），
    //   与旧版 crudTable 的行为一致。
    if (f.type === 'bool' && row[f.key] !== undefined) form[f.key] = !!row[f.key];
    // 字段级回填转换：界面单位与后端单位不一致时（如"元 ↔ 微元"），由 fromApi 负责换算
    if (typeof f.fromApi === 'function') form[f.key] = f.fromApi(row, f);
    if (f.editor) rawMode[f.key] = false;
  });
  editingId.value = row.id;
  showModal.value = true;
  nextTick(snapshot);
}

function beforeClose(done) {
  if (!dirty.value) { done(); return; }
  ElMessageBox.confirm(t('Discard unsaved changes?'), t('Confirm'), { type: 'warning' })
    .then(() => done())
    .catch(() => {});
}
function requestClose() {
  beforeClose(() => { showModal.value = false; });
}

async function copyRow(row) {
  try {
    await navigator.clipboard.writeText(JSON.stringify(row, null, 2));
    ElMessage.success(t('Copied to clipboard'));
  } catch (e) {
    ElMessage.warning(t('Copy failed — copy manually'));
  }
}

async function save() {
  saving.value = true;
  try {
    for (const f of props.formSchema) {
      if (f.type === 'json') {
        try {
          const v = form[f.key] || 'null';
          if (v !== 'null') JSON.parse(v);
        } catch (e) {
          ElMessage.error(f.label + ' is not valid JSON');
          saving.value = false;
          return;
        }
      }
    }
    const body = {};
    const isUpdate = !!editingId.value;
    props.formSchema.forEach((f) => {
      // 只在一侧存在的字段绝不能带到另一侧（deny_unknown_fields ⇒ 422）
      if (isUpdate ? f.omitOnUpdate : f.omitOnCreate) return;
      const v = form[f.key];
      if (v === undefined) return;
      if (f.type === 'password' && v === '') return;
      // 数字型下拉被清空时 el-select 给的是 ''，直接提交会让 Option<i64> 反序列化失败（422）。
      // 字段声明 numberWhenEmpty 后，按声明的值提交（如 0 = 解绑费率组）。
      if (v === '' && f.numberWhenEmpty !== undefined) { body[f.key] = f.numberWhenEmpty; return; }
      // 有的 Create DTO 把开关列声明成 i64（TenantCreate.enabled），传 JSON 布尔会被
      // serde 拒成 422；创建侧按 1/0 提交，编辑侧仍传布尔（TenantUpdate.enabled 是 bool）。
      // 字段级提交转换：toApi 负责单位换算（如"元 → 微元"），apiKey 用于改名提交
      const outVal = typeof f.toApi === 'function' ? f.toApi(v, form, f) : v;
      const outKey = f.apiKey || f.key;
      if (outVal === undefined) return;
      if (!isUpdate && f.intOnCreate && typeof outVal === 'boolean') body[outKey] = outVal ? 1 : 0;
      else body[outKey] = outVal;
    });
    if (editingId.value) await API.put(props.path + '/' + editingId.value, body);
    else await API.post(props.path, body);
    showModal.value = false;
    await load();
  } catch (e) {
    ElMessage.error('Save failed: ' + e.message);
  } finally {
    saving.value = false;
  }
}

async function del(id) {
  try {
    await ElMessageBox.confirm(t('Confirm delete ID=') + id + '?', t('Confirm'), { type: 'warning' });
  } catch (e) { return; }
  try {
    await API.del(props.path + '/' + id);
    await load();
  } catch (e) {
    ElMessage.error('Delete failed: ' + e.message);
  }
}

const onTenantChanged = () => { load(); };
onMounted(() => {
  load();
  loadAsyncOptions();
  window.addEventListener('nsbc-tenant-changed', onTenantChanged);
});
onBeforeUnmount(() => window.removeEventListener('nsbc-tenant-changed', onTenantChanged));
watch([page, pageSize, filterEnabled], load);

// 供父级在外部动作（如会议抽屉里"销毁房间"）后立即刷新列表
defineExpose({ reload: load });
</script>

<style>
/* 表单网格：默认整行，短字段（half）两列并排 —— HaGroups 这类 28 字段的表单不再无限拉长。
   用非 scoped：el-form-item / el-divider 是 Element Plus 的子组件，scoped 选择器够不到；
   .crud-form 类名只在本组件使用，不会外溢。 */
.crud-form {
  display: grid;
  grid-template-columns: repeat(2, minmax(0, 1fr));
  column-gap: 16px;
}
.crud-form > .el-form-item { grid-column: span 2; margin-bottom: 14px; }
.crud-form > .el-form-item.is-half { grid-column: span 1; }
.crud-form > .crud-section {
  grid-column: span 2;
  margin: 2px 0 12px;
  border-top-color: var(--hairline);
}
.crud-form > .crud-section .el-divider__text {
  font-size: 11px;
  font-weight: 650;
  letter-spacing: 0.04em;
  text-transform: uppercase;
  color: var(--ink-3) !important;
  background: var(--surface) !important;
}
</style>
