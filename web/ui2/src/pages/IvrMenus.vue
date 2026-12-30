<template>
  <div class="space-y-4">
    <!-- 页头 -->
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-circle-question"></i></span>
      <h2 class="ui-page-title">{{ t('IVR Menus') }}</h2>
      <div class="flex items-center gap-2">
        <el-button size="small" :title="listOpen ? t('Collapse menu list') : t('Expand menu list')" @click="listOpen = !listOpen">
          <i class="fa-solid fa-table-columns"></i>
        </el-button>
        <el-select v-model="scopeTenant" size="small" style="width:220px" filterable @change="onScopeChange">
          <el-option v-for="tn in tenantOptions" :key="tn.id" :value="tn.id"
                     :label="'T' + tn.id + ' — ' + tn.tenant_name + (tn.enabled ? '' : t(' (Disable)'))"></el-option>
        </el-select>
        <el-button type="primary" size="small" @click="openCreate">
          <el-icon><Plus /></el-icon>{{ t('New IVR') }}
        </el-button>
      </div>
    </div>

    <div class="flex gap-3 items-start">
      <!-- 左：IVR 列表（可收起，给表单和画布让出宽度） -->
      <div v-if="listOpen" class="w-64 shrink-0 border border-slate-200 rounded-lg bg-white overflow-hidden">
        <div class="px-2 py-2 border-b">
          <el-input v-model="search" size="small" clearable :placeholder="t('Search menu name / entry node')"></el-input>
        </div>
        <div class="px-3 py-2 bg-slate-50 border-b flex items-center justify-between">
          <span class="text-xs font-semibold text-slate-600">{{ t('Menu list') }}</span>
          <span class="text-[11px] text-slate-400">{{ filteredItems.length }} / {{ items.length }}</span>
        </div>
        <div v-if="loading" class="p-4 text-center text-xs text-slate-400">{{ t('Loading...') }}</div>
        <div v-else-if="!filteredItems.length" class="p-4 text-center text-xs text-slate-400 leading-5">
          <template v-if="items.length">{{ t('No matching menus') }}</template>
          <template v-else>{{ t('No IVR menus yet') }}<br>{{ t('Click "New IVR" at the top right to start') }}</template>
        </div>
        <div v-else class="divide-y divide-slate-100 max-h-[70vh] overflow-auto">
          <div v-for="row in filteredItems" :key="row.id"
               class="px-3 py-2 cursor-pointer hover:bg-blue-50/60 transition-colors"
               :class="draft && draft.id === row.id ? 'bg-blue-50 border-l-2 border-blue-500' : ''"
               @click="select(row)">
            <div class="flex items-center gap-1">
              <span class="text-sm font-medium text-slate-700 truncate flex-1">{{ row.name }}</span>
              <el-tag v-if="!row.enabled" size="small" type="info" effect="plain">{{ t('Disabled') }}</el-tag>
            </div>
            <div class="text-[11px] text-slate-400 truncate">
              {{ t('Entry') }} {{ row.entry_node || 'main' }} · {{ nodeCount(row) }} {{ t('nodes') }} · T{{ row.tenant_id }}
            </div>          </div>
        </div>
      </div>
      <div v-else class="w-8 shrink-0 border border-slate-200 rounded-lg bg-white py-1 flex flex-col items-center gap-1 cursor-pointer hover:bg-slate-50"
           :title="t('Expand menu list')" @click="listOpen = true">
        <i class="fa-solid fa-bars text-[11px] text-slate-500"></i>
        <span class="text-[10px] text-slate-400" style="writing-mode: vertical-rl">{{ filteredItems.length }} {{ t('menus') }}</span>
      </div>

      <!-- 右：设计器 -->
      <div class="flex-1 min-w-0">
        <div v-if="!draft" class="border border-dashed border-slate-300 rounded-lg p-10 text-center text-sm text-slate-400 leading-6">
          <i class="fa-solid fa-diagram-project text-3xl text-slate-300 mb-2"></i><br>
          {{ t('Pick a menu on the left to start editing, or create a new IVR.') }}<br>
          <span class="text-xs">{{ t('Choices can be reordered by dragging and nodes moved up or down; the star marks the entry node.') }}</span>
        </div>
        <div v-else class="space-y-3">
          <!-- 固定操作条：路径 + 未保存 + 保存/应用（原来这些只在页面最底部的小字里） -->
          <div class="sticky top-0 z-20 bg-white/95 backdrop-blur border border-slate-200 rounded-lg px-3 py-1.5 shadow-sm flex items-center gap-2">
            <i class="fa-solid fa-circle-question text-blue-600"></i>
            <span class="text-sm font-semibold text-slate-700 truncate max-w-[160px]" :title="draft.name">{{ draft.name }}</span>
            <span class="text-[11px] text-slate-400 min-w-0 truncate">
              <template v-if="selPath.length">
                <template v-for="(p, i) in selPath" :key="p + i">
                  <i v-if="i" class="fa-solid fa-chevron-right text-[8px] mx-0.5 text-slate-300"></i>
                  <span class="font-mono" :class="i === selPath.length - 1 ? 'text-slate-600' : ''">{{ p }}</span>
                </template>
              </template>
              <span v-else class="italic">{{ t('No node selected') }}</span>
            </span>
            <el-tag v-if="dirty" size="small" type="warning" effect="plain">● {{ t('Unsaved') }}</el-tag>
            <div class="flex-1"></div>
            <el-popover placement="bottom-end" :width="430" trigger="click">
              <template #reference>
                <el-button link size="small" :title="t('Save / apply help')"><i class="fa-solid fa-circle-info"></i></el-button>
              </template>
              <div class="text-[12px] leading-5 text-slate-600">
                {{ t('"Save" only writes to the console database; the menu is loaded into the core only when you click "Save and apply".') }}
                {{ t('When the same configuration is reused on several numbers, applying it once is enough.') }}<br>
                {{ t('You can also bind numbers in the dialplan with') }} <code class="bg-slate-100 px-1 rounded">local:ivr</code> +
                <code class="bg-slate-100 px-1 rounded">app_chain=[{"app":"ivr","data":"{{ draft.name }}"}]</code> {{ t('to bind numbers.') }}<br>
                {{ t('Transferring to an extension falls back to a server-side transfer even when the phone has no REFER support; pick the') }} <b>{{ t('collect digits and transfer') }}</b> {{ t('node type to get "enter the extension, then press #".') }}
              </div>
            </el-popover>
            <el-button size="small" :loading="saving" :disabled="!dirty" @click="save">{{ t('Save') }}</el-button>
            <el-button size="small" type="primary" :loading="saving" @click="saveAndApply">{{ t('Save and apply') }}</el-button>
          </div>

          <!-- 菜单元信息 -->
          <div class="border border-slate-200 rounded-lg bg-white px-3 py-2">
            <div class="flex flex-wrap items-center gap-3">
              <div class="flex items-center gap-2 min-w-[160px]">
                <i class="fa-solid fa-sliders text-slate-400"></i>
                <el-tag size="small" effect="plain">{{ draftStats.nodes }} {{ t('nodes') }}</el-tag>
                <el-tag size="small" effect="plain" type="info">{{ draftStats.keys }} {{ t('keys') }}</el-tag>
              </div>
              <label class="flex items-center gap-1 text-xs text-slate-500">
                {{ t('Entry Node') }}
                <el-select v-model="draft.entry_node" size="small" style="width:130px">
                  <el-option v-for="n in draftNodeNames" :key="n" :value="n" :label="n"></el-option>
                </el-select>
              </label>
              <label class="flex items-center gap-1 text-xs text-slate-500">
                {{ t('Enable') }}
                <el-switch v-model="draft.enabled" size="small"></el-switch>
              </label>
              <div class="flex-1"></div>
              <el-button size="small" @click="openPromptDrawer">
                <el-icon><Files /></el-icon>{{ t('Prompt library') }}<span class="ml-1 text-slate-400">{{ menuPrompts.length }}</span>
              </el-button>
              <el-button size="small" @click="copyJson">{{ t('Copy JSON') }}</el-button>
              <el-button size="small" :title="t('Export nodes as a JSON file')" @click="exportJson">{{ t('Export') }}</el-button>
              <el-button size="small" :title="t('Import nodes from a JSON file / pasted text')" @click="openImport">{{ t('Import') }}</el-button>
              <el-popconfirm :title="t('Delete this IVR menu?')" @confirm="remove(draft)">
                <template #reference>
                  <el-button size="small" type="danger" plain>{{ t('Delete') }}</el-button>
                </template>
              </el-popconfirm>
            </div>
            <div class="mt-2 flex items-center gap-2">
              <span class="text-xs text-slate-500 shrink-0">{{ t('Notes') }}</span>
              <el-input v-model="draft.description" size="small" :placeholder="t('Purpose (optional)')"></el-input>
            </div>
          </div>

          <!-- 节点编排 -->
          <div class="border border-slate-200 rounded-lg bg-white p-3">
            <IvrMenuDesigner ref="designerRef"
                             v-model="draft.nodes_json"
                             v-model:entryNode="draft.entry_node"
                             :prompts="promptOptions"
                             :preview-clip="previewClipByName"
                             :upload-prompt="openPromptDrawer"
                             @request-save="save"
                             @selection="onSelection" />
          </div>
        </div>
      </div>
    </div>

    <!-- 新建弹窗 -->
    <el-dialog v-model="showCreate" :title="t('New IVR menu')" width="520px" destroy-on-close>
      <el-form tag="div" label-position="top">
        <el-form-item :label="t('Menu name (referenced by the dialplan app_chain, not editable after save)')" required>
          <el-input v-model="createForm.name" :placeholder="t('e.g. main_menu')" class="font-mono" maxlength="31"></el-input>
        </el-form-item>
        <el-form-item :label="t('Add an IVR sample (optional template)')">
          <el-select v-model="createForm.template" style="width:100%" @change="onTemplateChange">
            <el-option v-for="tpl in TEMPLATES" :key="tpl.id" :value="tpl.id" :label="t(tpl.label)"></el-option>
          </el-select>
          <div class="text-[11px] text-slate-400 mt-1 leading-4">
            {{ t(createTemplate.desc) }}
            <span v-if="createTemplate.nodes.length > 1" class="text-slate-500">
              ({{ createTemplate.nodes.length }} {{ t('nodes') }})
            </span>
          </div>
        </el-form-item>
        <el-form-item :label="t('Tenant')">
          <el-select v-model="createForm.tenant_id" style="width:100%" filterable>
            <el-option v-for="tn in tenantOptions" :key="tn.id" :value="tn.id"
                       :label="'T' + tn.id + ' — ' + tn.tenant_name"></el-option>
          </el-select>
        </el-form-item>
        <el-form-item :label="t('Notes')">
          <el-input v-model="createForm.description" type="textarea" :rows="2" :placeholder="t('Optional')"></el-input>
        </el-form-item>
        <div class="text-xs text-slate-400 leading-5">
          {{ t('Picking a sample generates a working multi-level menu right away (the audio paths can be replaced in the prompt library afterwards);') }}
          {{ t('picking "blank menu" leaves a single main root node (press 0 goes to the front desk 1000).') }}<br>
          {{ t('Multi-level menus are supported: click') }} <i class="fa-solid fa-plus"></i> {{ t('on a node to attach submenus level by level; to get "enter the extension" switch the node type to') }} <b>{{ t('collect digits and transfer') }}</b>.
        </div>
      </el-form>
      <template #footer>
        <el-button @click="showCreate = false">{{ t('Cancel') }}</el-button>
        <el-button type="primary" :loading="creating" @click="doCreate">{{ t('Create and edit') }}</el-button>
      </template>
    </el-dialog>

    <!-- 导入节点 JSON：粘贴或选文件，解析校验后确认替换当前草稿 -->
    <el-dialog v-model="showImport" :title="t('Import nodes JSON')" width="640px" destroy-on-close>
      <div class="space-y-2">
        <div class="text-xs text-slate-500 leading-5">
          {{ t('Paste node JSON (an array, or the content of a file generated by "Export" with a nodes array), or simply pick a .json file.') }}
          {{ t('Importing') }} <b>{{ t('replaces every node of the current menu') }}</b>{{ t(', it only changes the draft, nothing takes effect until you click "Save".') }}
        </div>
        <el-input v-model="importText" type="textarea" :rows="10"
                  placeholder='[{"name":"main","prompt":"ivr/welcome.wav","choices":[...]}]'></el-input>
        <div class="flex items-center gap-2">
          <input ref="importFileInput" type="file" accept=".json,application/json" class="hidden" @change="onImportFile">
          <el-button size="small" @click="pickImportFile">{{ t('Choose a file…') }}</el-button>
          <span v-if="importParsed" class="text-xs"
                :class="importParsed.error ? 'text-red-600' : 'text-emerald-600'">
            {{ importParsed.error || tplMsg('Parsed successfully: {n} nodes', { n: importParsed.nodes.length }) }}
          </span>
        </div>
      </div>
      <template #footer>
        <el-button @click="showImport = false">{{ t('Cancel') }}</el-button>
        <el-button type="primary" :disabled="!importParsed || !!importParsed.error" @click="doImport">
          {{ t('Replace current nodes') }}
        </el-button>
      </template>
    </el-dialog>

    <!-- 语音库抽屉：按当前 IVR 菜单维护 prompts/ivr/<menu>/*.wav -->
    <el-drawer v-model="promptDrawer" :title="t('IVR prompt library') + ' · ' + (draft ? draft.name : t('No menu selected'))" size="540px">
      <div v-if="!draft" class="text-sm text-slate-400 border border-dashed rounded-lg p-8 text-center leading-6">
        {{ t('Pick an IVR menu on the left first,') }}<br>{{ t('then maintain its own audio files here.') }}
      </div>
      <div v-else class="space-y-3">
        <div class="border border-dashed border-slate-300 rounded-lg p-3 text-center">
          <input ref="fileInput" type="file" accept=".wav" class="hidden" @change="onUpload">
          <el-button size="small" type="primary" :loading="uploading" @click="pickUpload">
            <el-icon><UploadFilled /></el-icon>{{ t('Upload to') }} {{ draft.name }}
          </el-button>
          <div class="text-[11px] text-slate-400 mt-1 leading-4">
            {{ t('Every upload gets a unique storage name, so') }} <b>{{ t('files with the same name never overwrite each other') }}</b>{{ t('; use the inline "Replace" to update an existing audio file.') }}<br>
            {{ t('Recommended') }} <b>8000Hz / {{ t('mono') }} / 16bit</b>{{ t(' (best for G.711 playback),') }}
            {{ t('directory') }} <code class="bg-slate-100 px-1 rounded">{{ promptDir || ('prompts/ivr/' + draft.name) }}</code>
          </div>
        </div>

        <div v-if="promptLoading" class="text-xs text-slate-400 text-center py-4">{{ t('Loading...') }}</div>
        <template v-else>
          <div>
            <div class="text-xs font-semibold text-slate-600 mb-1">
              {{ t('Prompts for this menu') }} <span class="font-normal text-slate-400">({{ menuPrompts.length }})</span>
            </div>
            <div v-if="!menuPrompts.length" class="text-[11px] text-slate-400 text-center py-4 border border-dashed rounded-lg">
              {{ t('No prompts uploaded yet, use') }} “{{ t('Upload to') }} {{ draft.name }}”
            </div>
            <div v-else class="divide-y divide-slate-100 border border-slate-200 rounded-lg overflow-hidden">
              <div v-for="f in menuPrompts" :key="f.name" class="px-3 py-2">
                <div class="flex items-center gap-2">
                  <i class="fa-solid fa-music text-blue-500 text-xs"></i>
                  <span class="text-xs flex-1 truncate" :title="f.clip">{{ f.display_name || f.name }}</span>
                  <el-tag v-if="usedPrompts.has(f.clip)" size="small" type="success" effect="plain">{{ t('In use') }}</el-tag>
                  <el-tag v-if="!isPreferredWav(f)" size="small" type="warning" effect="plain">{{ t('Not 8k/mono') }}</el-tag>
                  <el-button link size="small" @click="pickReplace(f)">{{ t('Replace') }}</el-button>
                  <el-button link size="small" @click="previewPrompt(f)">{{ t('Preview') }}</el-button>
                  <el-popconfirm :title="t('Delete this prompt?')" @confirm="deletePrompt(f)">
                    <template #reference><el-button link type="danger" size="small">{{ t('Delete') }}</el-button></template>
                  </el-popconfirm>
                </div>
                <div class="text-[11px] text-slate-400 pl-5">
                  {{ wavInfo(f) }} · {{ fmtSize(f.size) }} · {{ t('ref') }} <code class="bg-slate-100 px-1 rounded">{{ f.clip }}</code>
                </div>
              </div>
            </div>
          </div>

          <div v-if="sharedPrompts.length">
            <div class="text-xs font-semibold text-slate-600 mb-1">
              {{ t('Shared prompts') }} <span class="font-normal text-slate-400">({{ sharedPrompts.length }} · {{ t('read-only under prompts/ivr') }})</span>
            </div>
            <div class="divide-y divide-slate-100 border border-slate-200 rounded-lg overflow-hidden bg-slate-50/50">
              <div v-for="f in sharedPrompts" :key="f.clip" class="px-3 py-2">
                <div class="flex items-center gap-2">
                  <i class="fa-solid fa-share-nodes text-slate-400 text-xs"></i>
                  <span class="text-xs flex-1 truncate" :title="f.clip">{{ f.display_name || f.name }}</span>
                  <el-tag v-if="usedPrompts.has(f.clip)" size="small" type="success" effect="plain">{{ t('In use') }}</el-tag>
                  <el-tag v-if="!isPreferredWav(f)" size="small" type="warning" effect="plain">{{ t('Not 8k/mono') }}</el-tag>
                  <el-button link size="small" @click="previewPrompt(f)">{{ t('Preview') }}</el-button>
                </div>
                <div class="text-[11px] text-slate-400 pl-5">
                  {{ wavInfo(f) }} · {{ fmtSize(f.size) }} · {{ t('ref') }} <code class="bg-slate-100 px-1 rounded">{{ f.clip }}</code>
                </div>
              </div>
            </div>
          </div>
        </template>

        <div v-if="previewUrl" class="border border-slate-200 rounded-lg p-2">
          <div class="text-[11px] text-slate-500 mb-1">{{ t('Preview:') }} {{ previewName }}</div>
          <audio :src="previewUrl" controls class="w-full" style="height:32px"></audio>
        </div>
      </div>
    </el-drawer>
  </div>
</template>

<script setup>
// IVR 菜单页：列表 + 可视化拖拽编排（vuedraggable），替代原来的 720px 弹窗 JSON 编辑。
// 数据模型：ivr_menus.nodes_json（节点树数组字符串）+ entry_node（入口节点名）。
import { computed, onBeforeUnmount, onMounted, ref } from 'vue';
import { ElMessage, ElMessageBox } from 'element-plus';
import API from '@/api/client.js';
import { t, tpl as tplMsg } from '@/stores/i18n.js';
import IvrMenuDesigner from '@/components/editors/IvrMenuDesigner.vue';

const API_PATH = '/ivr-menus';

/* ---- 新建 IVR 示例模板 ----
 * 节点模型与设计器一致：type=menu/collect，parent 只用于树状展示，
 * 运行期靠 choices(act=submenu,arg=节点名) 跳转；语音路径可创建后替换。 */
function menuNode(name, parent, prompt, choices) {
  return {
    name,
    type: 'menu',
    parent: parent || '',
    prompt: prompt || '',
    initial_timeout_s: 5,
    interdigit_timeout_s: 3,
    max_retries: 3,
    choices: choices || [],
    timeout_action: { act: 'play', arg: 'ivr/timeout.wav' },
    invalid_action: { act: 'play', arg: 'ivr/invalid.wav' },
  };
}
function collectNode(name, parent, prompt, min, max, term, prefix) {
  return {
    name,
    type: 'collect',
    parent: parent || '',
    prompt: prompt || '',
    initial_timeout_s: 8,
    interdigit_timeout_s: 4,
    max_retries: 3,
    collect_min_digits: min,
    collect_max_digits: max,
    collect_terminator: term,
    collect_prefix: prefix || '',
    choices: [],
    timeout_action: { act: 'play', arg: 'ivr/timeout.wav' },
    invalid_action: { act: 'play', arg: 'ivr/invalid.wav' },
  };
}
const ch = (k, act, arg) => ({ key: k, act, arg });

const TEMPLATES = [
  {
    id: 'blank',
    label: 'Blank menu (single node)',
    suggestName: '',
    entry: 'main',
    desc: 'One main root node, press 0 goes to the front desk 1000, build from scratch.',
    nodes: [menuNode('main', '', '', [ch('0', 'transfer', '1000')])],
  },
  {
    id: 'operator_l5',
    label: 'Five-level operator sample (language → business → content → collect)',
    suggestName: 'ivr_demo_5level',
    entry: 'main',
    desc: 'main(language) → cn/en(business) → biz_personal(business content) → content_bill(details) → ext_input(collect and transfer), 8 nodes in total, with * back to the parent; apart from welcome.wav the sample prompts must be uploaded in the prompt library.',
    nodes: [
      menuNode('main', '', 'ivr/welcome.wav', [
        ch('1', 'submenu', 'cn'),
        ch('2', 'submenu', 'en'),
        ch('0', 'transfer', '1000'),
      ]),
      menuNode('cn', 'main', 'ivr/lang_cn.wav', [
        ch('1', 'submenu', 'biz_personal'),
        ch('2', 'submenu', 'biz_enterprise'),
        ch('0', 'transfer', '1000'),
        ch('*', 'submenu', 'main'),
      ]),
      menuNode('en', 'main', 'ivr/lang_en.wav', [
        ch('1', 'submenu', 'biz_personal'),
        ch('0', 'transfer', '1000'),
        ch('*', 'submenu', 'main'),
      ]),
      menuNode('biz_personal', 'cn', 'ivr/biz_personal.wav', [
        ch('1', 'submenu', 'content_bill'),
        ch('2', 'submenu', 'content_plan'),
        ch('0', 'transfer', '1000'),
        ch('*', 'submenu', 'cn'),
      ]),
      menuNode('biz_enterprise', 'cn', 'ivr/biz_enterprise.wav', [
        ch('1', 'transfer', '1002'),
        ch('0', 'transfer', '1000'),
        ch('*', 'submenu', 'cn'),
      ]),
      menuNode('content_bill', 'biz_personal', 'ivr/content_bill.wav', [
        ch('1', 'submenu', 'ext_input'),
        ch('2', 'transfer', '1001'),
        ch('0', 'transfer', '1000'),
        ch('*', 'submenu', 'biz_personal'),
      ]),
      menuNode('content_plan', 'biz_personal', 'ivr/content_plan.wav', [
        ch('1', 'transfer', '1003'),
        ch('0', 'transfer', '1000'),
        ch('*', 'submenu', 'biz_personal'),
      ]),
      collectNode('ext_input', 'content_bill', 'ivr/ask_ext.wav', 2, 4, '#', ''),
    ],
  },
  {
    id: 'ext_input',
    label: 'Front desk + extension input',
    suggestName: 'ivr_ext_input',
    entry: 'main',
    desc: 'Press 1 to enter a 2~4 digit extension (# to finish, full length transfers automatically), press 0 goes to the front desk 1000.',
    nodes: [
      menuNode('main', '', 'ivr/welcome.wav', [
        ch('1', 'submenu', 'ext_input'),
        ch('0', 'transfer', '1000'),
      ]),
      collectNode('ext_input', 'main', 'ivr/ask_ext.wav', 2, 4, '#', ''),
    ],
  },
];

const items = ref([]);
const loading = ref(false);
const saving = ref(false);
const creating = ref(false);
const showCreate = ref(false);
const draft = ref(null);          // 当前编辑的菜单（含 id）
const designerRef = ref(null);    // 设计器：保存前校验 / 定位错误节点
const snapshot = ref('');         // 保存基线（脏检查）
const tenantOptions = ref([]);
const scopeTenant = ref(API.tenantId());
const createForm = ref({ name: '', tenant_id: API.tenantId(), description: '', template: 'blank' });
const search = ref('');
/* 菜单列表可收起：给中间表单和右侧画布让出宽度（1920 以下屏幕很有用） */
const listOpen = ref(true);
/* 设计器回报的选中路径：粘性操作条上的面包屑 */
const selPath = ref([]);
function onSelection(info) {
  selPath.value = (info && info.path) || [];
}

const createTemplate = computed(() =>
  TEMPLATES.find(x => x.id === createForm.value.template) || TEMPLATES[0]);

// 切换示例：仅在该字段为空/仍是模板文案时才自动填充，避免覆盖用户输入
function onTemplateChange(id) {
  const tpl = TEMPLATES.find(x => x.id === id) || TEMPLATES[0];
  if (!(createForm.value.name || '').trim() && tpl.suggestName)
    createForm.value.name = tpl.suggestName;
  const desc = (createForm.value.description || '').trim();
  const isTplDesc = TEMPLATES.some(x => x.desc === desc || t(x.desc) === desc);
  if (!desc || isTplDesc)
    createForm.value.description = t(tpl.desc);
}

/* ===== 语音库（按当前 IVR 菜单隔离：prompts/ivr/<menu>/） ===== */
const menuPrompts = ref([]);
const sharedPrompts = ref([]);
const promptDir = ref('');
const promptLoading = ref(false);
const promptDrawer = ref(false);
const uploading = ref(false);
const fileInput = ref(null);
const previewUrl = ref('');
const previewName = ref('');
const replaceTarget = ref(null);   // 非空 = 本次选择文件用于替换该提示音

const filteredItems = computed(() => {
  const q = search.value.trim().toLowerCase();
  if (!q) return items.value;
  return items.value.filter(r =>
    (r.name || '').toLowerCase().includes(q) || (r.entry_node || '').toLowerCase().includes(q));
});

// 交给设计器的提示音下拉：本菜单语音 + 共享语音（info 给 PromptField 做就地质量提示）
const promptOptions = computed(() => [...menuPrompts.value, ...sharedPrompts.value].map(f => ({
  value: f.clip,
  label: `${f.clip} — ${wavInfo(f)}`,
  info: wavInfo(f) + (f.size ? ' · ' + fmtSize(f.size) : '') + (isPreferredWav(f) ? '' : ' · ' + t('8kHz/mono recommended')),
})));

function wavInfo(f) {
  const sr = f.sample_rate
    ? (f.sample_rate % 1000 ? (f.sample_rate / 1000).toFixed(1) : (f.sample_rate / 1000)) + 'kHz'
    : '?kHz';
  const ch = f.channels === 1 ? 'mono' : (f.channels ? f.channels + 'ch' : '?ch');
  return `${sr} · ${ch} · ${f.bits ? f.bits + 'bit' : '?bit'}`;
}
function isPreferredWav(f) {
  return f.sample_rate === 8000 && f.channels === 1 && (f.bits === 16 || !f.bits);
}
function fmtSize(n) {
  return n > 1048576 ? (n / 1048576).toFixed(1) + ' MB' : Math.max(1, Math.round(n / 1024)) + ' KB';
}

function nodeCount(row) {
  try {
    const a = JSON.parse(row.nodes_json || '[]');
    return Array.isArray(a) ? a.length : 0;
  } catch (e) { return 0; }
}

const draftNodeNames = computed(() => {
  if (!draft.value) return [];
  try {
    const a = JSON.parse(draft.value.nodes_json || '[]');
    return (Array.isArray(a) ? a : []).map(n => n.name).filter(Boolean);
  } catch (e) { return []; }
});

const draftStats = computed(() => {
  if (!draft.value) return { nodes: 0, keys: 0 };
  try {
    const a = JSON.parse(draft.value.nodes_json || '[]');
    if (!Array.isArray(a)) return { nodes: 0, keys: 0 };
    return { nodes: a.length, keys: a.reduce((s, n) => s + ((n.choices || []).length), 0) };
  } catch (e) { return { nodes: 0, keys: 0 }; }
});

// 当前菜单引用到的提示音（语音库里标“使用中”，避免误删）
const usedPrompts = computed(() => {
  const set = new Set();
  try {
    const a = JSON.parse(draft.value?.nodes_json || '[]');
    for (const n of (Array.isArray(a) ? a : [])) {
      if (n.prompt) set.add(n.prompt);
      for (const k of ['collect_prompt', 'collect_http_prompt', 'collect_hangup_prompt', 'collect_fail_prompt']) {
        if (n[k]) set.add(n[k]);
      }
      for (const c of (n.choices || [])) if (c.act === 'play' && c.arg) set.add(c.arg);
      if (n.timeout_action?.act === 'play' && n.timeout_action.arg) set.add(n.timeout_action.arg);
      if (n.invalid_action?.act === 'play' && n.invalid_action.arg) set.add(n.invalid_action.arg);
    }
  } catch (e) { /* 草稿非法时忽略 */ }
  return set;
});

function payloadOf(d) {
  return {
    enabled: !!d.enabled,
    entry_node: d.entry_node || 'main',
    nodes_json: d.nodes_json || '[]',
    description: d.description || '',
  };
}
const dirty = computed(() => !!draft.value && JSON.stringify(payloadOf(draft.value)) !== snapshot.value);

async function load() {
  loading.value = true;
  try {
    const q = new URLSearchParams({ limit: '500', offset: '0', tenant_id: String(scopeTenant.value) });
    const r = await API.get(API_PATH + '?' + q.toString());
    items.value = Array.isArray(r.items) ? r.items : [];
    if (draft.value && !items.value.some(x => x.id === draft.value.id)) draft.value = null;
  } catch (e) {
    items.value = [];
    ElMessage.error(t('Failed to load the IVR list: ') + (e.message || e));
  } finally { loading.value = false; }
}

async function fetchTenants() {
  try {
    const r = await API.get('/tenants');
    tenantOptions.value = r.items || [];
  } catch (e) { /* tenants 接口不可用时只显示当前租户 */ }
}

/* 有未保存修改时，切换菜单 / 租户前确认，避免静默丢失编排。 */
async function confirmDiscard() {
  if (!draft.value || !dirty.value) return true;
  try {
    await ElMessageBox.confirm(
      t('This menu has unsaved changes; continuing will discard them.'),
      t('Unsaved changes'),
      { type: 'warning', confirmButtonText: t('Discard changes'), cancelButtonText: t('Keep editing') });
    return true;
  } catch (e) {
    return false;
  }
}

async function select(row) {
  if (draft.value && draft.value.id !== row.id && !(await confirmDiscard())) return;
  draft.value = {
    id: row.id,
    name: row.name,
    tenant_id: row.tenant_id,
    enabled: !!row.enabled,
    entry_node: row.entry_node || 'main',
    nodes_json: typeof row.nodes_json === 'string' ? row.nodes_json : JSON.stringify(row.nodes_json || []),
    description: row.description || '',
  };
  snapshot.value = JSON.stringify(payloadOf(draft.value));
  clearPreview();
  loadPrompts(draft.value.name);
}

function openCreate() {
  createForm.value = { name: '', tenant_id: scopeTenant.value, description: '', template: 'blank' };
  showCreate.value = true;
}

async function doCreate() {
  const name = (createForm.value.name || '').trim();
  if (!name) { ElMessage.error(t('Please fill in the menu name')); return; }
  const tpl = createTemplate.value;
  creating.value = true;
  try {
    const row = await API.post(API_PATH, {
      tenant_id: createForm.value.tenant_id,
      name,
      enabled: true,
      entry_node: tpl.entry || 'main',
      nodes_json: JSON.stringify(tpl.nodes),
      description: createForm.value.description || '',
    });
    showCreate.value = false;
    await load();
    const fresh = items.value.find(x => x.id === row.id);
    if (fresh) await select(fresh);
    ElMessage.success(tpl.id === 'blank'
      ? t('Created, start building nodes')
      : tplMsg('Created from "{name}", you can change the prompts and nodes right away', { name: t(tpl.label) }));
  } catch (e) {
    ElMessage.error(t('Create failed: ') + (e.message || e));
  } finally { creating.value = false; }
}

async function save() {
  if (!draft.value) return false;
  /* 保存闸门：error 级别问题（重名/断链/HTTP 缺失等）直接阻断，并定位到出错节点 */
  const v = designerRef.value?.validate?.();
  if (v && v.errors.length) {
    const first = v.errors[0];
    ElMessage({
      message: tplMsg('The configuration has {n} error(s) and was not saved: {msg}', { n: v.errors.length, msg: first.msg }),
      type: 'error', duration: 6000, showClose: true,
    });
    designerRef.value.focusIssue?.(first);
    return false;
  }
  saving.value = true;
  try {
    await API.put(API_PATH + '/' + draft.value.id, payloadOf(draft.value));
    snapshot.value = JSON.stringify(payloadOf(draft.value));
    await load();
    if (v && v.warnings.length) {
      ElMessage({
        message: tplMsg('Saved, with {n} remaining suggestion(s) (already marked on the tree, the choice rows and the canvas)', { n: v.warnings.length }),
        type: 'warning', duration: 4000, showClose: true,
      });
    }
    return true;
  } catch (e) {
    ElMessage.error(t('Save failed: ') + (e.message || e));
    return false;
  } finally { saving.value = false; }
}

/* 保存后紧接着加载到核心：把“保存 → 应用”两步收成一个动作 */
async function saveAndApply() {
  if (await save()) await reloadCore();
}

async function remove(d) {
  try {
    await API.del(API_PATH + '/' + d.id);
    draft.value = null;
    await loadPrompts('');
    await load();
    ElMessage.success(t('Deleted'));
  } catch (e) {
    ElMessage.error(t('Delete failed: ') + (e.message || e));
  }
}

async function reloadCore() {
  try {
    const r = await API.post(API_PATH + '/reload');
    ElMessage({ message: tplMsg('Loaded into the core: {n} enabled menu(s)', { n: r.reloaded ?? 0 }), type: 'success', duration: 3000, showClose: true });
  } catch (e) {
    ElMessage({ message: t('Loading into the core failed: ') + (e.message || e), type: 'error', duration: 5000, showClose: true });
  }
}

function copyJson() {
  if (!draft.value) return;
  navigator.clipboard?.writeText(draft.value.nodes_json || '[]')
    .then(() => ElMessage.success(t('Node JSON copied')))
    .catch(() => ElMessage.warning(t('Copy failed, please select and copy manually')));
}

/* ===== 导出 / 导入节点 JSON（跨菜单 / 跨环境搬运用） ===== */
const showImport = ref(false);
const importText = ref('');
const importFileInput = ref(null);

function exportJson() {
  if (!draft.value) return;
  let nodes = [];
  try { nodes = JSON.parse(draft.value.nodes_json || '[]'); } catch (e) { nodes = []; }
  const payload = { menu: draft.value.name, entry_node: draft.value.entry_node || 'main', nodes };
  const blob = new Blob([JSON.stringify(payload, null, 2)], { type: 'application/json' });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = `${draft.value.name}.ivr.json`;
  a.click();
  URL.revokeObjectURL(url);
  ElMessage.success(t('JSON file exported'));
}

function openImport() {
  importText.value = '';
  showImport.value = true;
}

function pickImportFile() {
  if (importFileInput.value) { importFileInput.value.value = ''; importFileInput.value.click(); }
}

async function onImportFile(ev) {
  const input = ev.target;
  const file = input.files && input.files[0];
  input.value = '';
  if (!file) return;
  try {
    importText.value = await file.text();
  } catch (e) {
    ElMessage.error(t('Failed to read the file: ') + (e.message || e));
  }
}

/* 实时解析校验：数组或导出对象（含 nodes 数组），节点必须是对象 */
const importParsed = computed(() => {
  const text = (importText.value || '').trim();
  if (!text) return null;
  let data;
  try { data = JSON.parse(text); } catch (e) { return { error: t('JSON parse failed: ') + e.message }; }
  const nodes = Array.isArray(data) ? data
    : (data && typeof data === 'object' && Array.isArray(data.nodes) ? data.nodes : null);
  if (!nodes) return { error: t('A node array is required, or an exported file object containing a nodes array') };
  if (!nodes.length) return { error: t('The node array is empty') };
  if (nodes.some(n => !n || typeof n !== 'object' || Array.isArray(n)))
    return { error: t('Invalid node found (every node must be an object)') };
  const entry = (!Array.isArray(data) && data.entry_node) || '';
  return { nodes, entry };
});

async function doImport() {
  const p = importParsed.value;
  if (!draft.value || !p || p.error) return;
  try {
    await ElMessageBox.confirm(
      tplMsg('All nodes of the current menu "{menu}" will be replaced by the {n} imported node(s).', { menu: draft.value.name, n: p.nodes.length }),
      t('Confirm import'), { type: 'warning', confirmButtonText: t('Replace'), cancelButtonText: t('Cancel') });
  } catch (e) { return; }
  draft.value.nodes_json = JSON.stringify(p.nodes);
  if (p.entry && p.nodes.some(n => n.name === p.entry)) draft.value.entry_node = p.entry;
  showImport.value = false;
  importText.value = '';
  ElMessage.success(tplMsg('Imported {n} node(s), click "Save" to apply', { n: p.nodes.length }));
}

async function loadPrompts(menu) {
  if (!menu) {
    menuPrompts.value = [];
    sharedPrompts.value = [];
    promptDir.value = '';
    return;
  }
  promptLoading.value = true;
  try {
    const r = await API.get('/ivr-prompts/' + encodeURIComponent(menu));
    menuPrompts.value = Array.isArray(r.files) ? r.files : [];
    sharedPrompts.value = Array.isArray(r.shared) ? r.shared : [];
    promptDir.value = r.dir || '';
  } catch (e) {
    menuPrompts.value = [];
    sharedPrompts.value = [];
  } finally { promptLoading.value = false; }
}

function openPromptDrawer() {
  if (!draft.value) {
    ElMessage.warning(t('Pick or create an IVR menu first, then maintain its prompts'));
    return;
  }
  promptDrawer.value = true;
  loadPrompts(draft.value.name);
}

function pickUpload() {
  replaceTarget.value = null;
  if (fileInput.value) { fileInput.value.value = ''; fileInput.value.click(); }
}

function pickReplace(f) {
  replaceTarget.value = f;
  if (fileInput.value) { fileInput.value.value = ''; fileInput.value.click(); }
}

async function onUpload(ev) {
  const input = ev.target;
  const file = input.files && input.files[0];
  input.value = '';
  if (!file || !draft.value) return;
  if (!/\.wav$/i.test(file.name)) { ElMessage.error(t('Only .wav prompts are supported')); return; }
  const menu = draft.value.name;
  const target = replaceTarget.value;
  replaceTarget.value = null;
  const url = target
    ? API.base + '/ivr-prompts/' + encodeURIComponent(menu) + '/' + encodeURIComponent(target.name)
    : API.base + '/ivr-prompts/' + encodeURIComponent(menu) + '?name=' + encodeURIComponent(file.name);
  uploading.value = true;
  try {
    const res = await fetch(url, {
      method: target ? 'PUT' : 'POST',
      headers: Object.assign(API.headers(true), { 'Content-Type': 'application/octet-stream' }),
      body: file,
    });
    const text = await res.text();
    let data = null;
    try { data = text ? JSON.parse(text) : null; } catch (e) { /* 非 JSON 错误体 */ }
    if (!res.ok) {
      throw new Error((data && (data.detail || (data.error && data.error.message))) || res.statusText);
    }
    const warns = (data && data.warnings) || [];
    if (warns.length) {
      ElMessage({ message: warns.join('; '), type: 'warning', duration: 6000, showClose: true });
    } else {
      ElMessage.success(target ? tplMsg('Replaced {name}', { name: target.display_name || target.name }) : tplMsg('Uploaded {name}', { name: file.name }));
    }
    await loadPrompts(menu);
  } catch (e) {
    ElMessage.error(t('Upload failed: ') + (e.message || e));
  } finally { uploading.value = false; }
}

async function deletePrompt(f) {
  if (!draft.value) return;
  const menu = draft.value.name;
  try {
    await API.del('/ivr-prompts/' + encodeURIComponent(menu) + '/' + encodeURIComponent(f.name));
    if (previewName.value === f.name) clearPreview();
    await loadPrompts(menu);
    ElMessage.success(t('Deleted'));
  } catch (e) {
    ElMessage.error(t('Delete failed: ') + (e.message || e));
  }
}

async function previewPrompt(f) {
  if (!draft.value) return;
  try {
    const res = await fetch(
      API.base + '/ivr-prompts/' + encodeURIComponent(draft.value.name) + '/' + encodeURIComponent(f.name),
      { headers: API.headers(false) });
    if (!res.ok) throw new Error(res.statusText);
    const blob = await res.blob();
    clearPreview();
    previewUrl.value = URL.createObjectURL(blob);
    previewName.value = f.display_name || f.name;
  } catch (e) {
    ElMessage.error(t('Preview failed: ') + (e.message || e));
  }
}

function clearPreview() {
  if (previewUrl.value) URL.revokeObjectURL(previewUrl.value);
  previewUrl.value = '';
  previewName.value = '';
}

/* 设计器内联试听：直接播放，不依赖语音库抽屉里的 <audio>。
 * 返回 Promise → PromptField 用它显示“试听中”转圈，播放结束/被打断后复位。 */
let inlineAudio = null;
let inlineDone = null;   // 当前播放的 resolve：被新播放打断时也要收尾，避免按钮一直转圈
function stopInlineAudio() {
  if (inlineAudio) {
    inlineAudio.onended = null;
    inlineAudio.onerror = null;
    inlineAudio.pause();
    try { URL.revokeObjectURL(inlineAudio.src); } catch (e) { /* 忽略 */ }
    inlineAudio = null;
  }
  if (inlineDone) { const done = inlineDone; inlineDone = null; done(); }
}

function previewClipByName(clip) {
  return new Promise((resolve) => {
    if (!draft.value || !clip) { resolve(); return; }
    const f = [...menuPrompts.value, ...sharedPrompts.value].find(x => x.clip === clip);
    if (!f) {
      ElMessage.warning(tplMsg('The prompt library has no {clip} (not uploaded or the path is wrong)', { clip }));
      resolve();
      return;
    }
    fetch(API.base + '/ivr-prompts/' + encodeURIComponent(draft.value.name) + '/' + encodeURIComponent(f.name),
          { headers: API.headers(false) })
      .then(res => {
        if (!res.ok) throw new Error(res.statusText);
        return res.blob();
      })
      .then(blob => {
        stopInlineAudio();     // 先收尾上一次（会让上一个 Promise resolve）
        inlineAudio = new Audio(URL.createObjectURL(blob));
        inlineDone = resolve;
        inlineAudio.onended = () => stopInlineAudio();
        inlineAudio.onerror = () => stopInlineAudio();
        inlineAudio.play().catch(() => stopInlineAudio());
      })
      .catch(e => {
        ElMessage.error(t('Preview failed: ') + (e.message || e));
        resolve();
      });
  });
}

async function onScopeChange() {
  if (!(await confirmDiscard())) {
    scopeTenant.value = draft.value ? draft.value.tenant_id : API.tenantId();
    return;
  }
  draft.value = null;
  loadPrompts('');
  load();
}

async function onGlobalTenantChanged(e) {
  const id = Number(e.detail) || API.tenantId();
  if (id === scopeTenant.value) return;
  if (!(await confirmDiscard())) {
    if (draft.value) scopeTenant.value = draft.value.tenant_id;
    return;
  }
  scopeTenant.value = id;
  draft.value = null;
  loadPrompts('');
  load();
}

/* 浏览器关闭/刷新时拦一下未保存修改 */
function onBeforeUnload(e) {
  if (!dirty.value) return;
  e.preventDefault();
  e.returnValue = '';
}

onMounted(() => {
  load();
  fetchTenants();
  window.addEventListener('nsbc-tenant-changed', onGlobalTenantChanged);
  window.addEventListener('beforeunload', onBeforeUnload);
});
onBeforeUnmount(() => {
  clearPreview();
  stopInlineAudio();
  window.removeEventListener('nsbc-tenant-changed', onGlobalTenantChanged);
  window.removeEventListener('beforeunload', onBeforeUnload);
});
</script>
