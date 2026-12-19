<template>
  <div class="space-y-4">
    <!-- 页头 -->
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-circle-question"></i></span>
      <h2 class="ui-page-title">IVR 语音菜单</h2>
      <div class="flex items-center gap-2">
        <el-button size="small" :title="listOpen ? '收起菜单列表' : '展开菜单列表'" @click="listOpen = !listOpen">
          <i class="fa-solid fa-table-columns"></i>
        </el-button>
        <el-select v-model="scopeTenant" size="small" style="width:220px" filterable @change="onScopeChange">
          <el-option v-for="tn in tenantOptions" :key="tn.id" :value="tn.id"
                     :label="'T' + tn.id + ' — ' + tn.tenant_name + (tn.enabled ? '' : ' (停用)')"></el-option>
        </el-select>
        <el-button type="primary" size="small" @click="openCreate">
          <el-icon><Plus /></el-icon>新建 IVR
        </el-button>
      </div>
    </div>

    <div class="flex gap-3 items-start">
      <!-- 左：IVR 列表（可收起，给表单和画布让出宽度） -->
      <div v-if="listOpen" class="w-64 shrink-0 border border-slate-200 rounded-lg bg-white overflow-hidden">
        <div class="px-2 py-2 border-b">
          <el-input v-model="search" size="small" clearable placeholder="搜索菜单名 / 入口节点"></el-input>
        </div>
        <div class="px-3 py-2 bg-slate-50 border-b flex items-center justify-between">
          <span class="text-xs font-semibold text-slate-600">菜单列表</span>
          <span class="text-[11px] text-slate-400">{{ filteredItems.length }} / {{ items.length }}</span>
        </div>
        <div v-if="loading" class="p-4 text-center text-xs text-slate-400">加载中…</div>
        <div v-else-if="!filteredItems.length" class="p-4 text-center text-xs text-slate-400 leading-5">
          <template v-if="items.length">没有匹配的菜单</template>
          <template v-else>还没有 IVR 菜单<br>点右上角“新建 IVR”开始</template>
        </div>
        <div v-else class="divide-y divide-slate-100 max-h-[70vh] overflow-auto">
          <div v-for="row in filteredItems" :key="row.id"
               class="px-3 py-2 cursor-pointer hover:bg-blue-50/60 transition-colors"
               :class="draft && draft.id === row.id ? 'bg-blue-50 border-l-2 border-blue-500' : ''"
               @click="select(row)">
            <div class="flex items-center gap-1">
              <span class="text-sm font-medium text-slate-700 truncate flex-1">{{ row.name }}</span>
              <el-tag v-if="!row.enabled" size="small" type="info" effect="plain">停用</el-tag>
            </div>
            <div class="text-[11px] text-slate-400 truncate">
              入口 {{ row.entry_node || 'main' }} · {{ nodeCount(row) }} 节点 · T{{ row.tenant_id }}
            </div>          </div>
        </div>
      </div>
      <div v-else class="w-8 shrink-0 border border-slate-200 rounded-lg bg-white py-1 flex flex-col items-center gap-1 cursor-pointer hover:bg-slate-50"
           title="展开菜单列表" @click="listOpen = true">
        <i class="fa-solid fa-bars text-[11px] text-slate-500"></i>
        <span class="text-[10px] text-slate-400" style="writing-mode: vertical-rl">{{ filteredItems.length }} 个菜单</span>
      </div>

      <!-- 右：设计器 -->
      <div class="flex-1 min-w-0">
        <div v-if="!draft" class="border border-dashed border-slate-300 rounded-lg p-10 text-center text-sm text-slate-400 leading-6">
          <i class="fa-solid fa-diagram-project text-3xl text-slate-300 mb-2"></i><br>
          选择左侧菜单开始编排，或新建一个 IVR。<br>
          <span class="text-xs">按键支持拖拽排序，节点可上下移动；星标决定入口节点。</span>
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
              <span v-else class="italic">未选择节点</span>
            </span>
            <el-tag v-if="dirty" size="small" type="warning" effect="plain">● 未保存</el-tag>
            <div class="flex-1"></div>
            <el-popover placement="bottom-end" :width="430" trigger="click">
              <template #reference>
                <el-button link size="small" title="保存 / 生效说明"><i class="fa-solid fa-circle-info"></i></el-button>
              </template>
              <div class="text-[12px] leading-5 text-slate-600">
                「保存」只写入控制台数据库；点「保存并应用」才会把已保存的菜单加载到核心。
                同一份配置在多个号码上复用时，可只应用一次。<br>
                也可在拨号规则里用 <code class="bg-slate-100 px-1 rounded">local:ivr</code> +
                <code class="bg-slate-100 px-1 rounded">app_chain=[{"app":"ivr","data":"{{ draft.name }}"}]</code> 绑定号码。<br>
                转分机即使话机不支持 REFER 也会自动回退服务端转接；节点类型选<b>收号转接</b>即可实现“请输入分机号，按 # 结束”。
              </div>
            </el-popover>
            <el-button size="small" :loading="saving" :disabled="!dirty" @click="save">保存</el-button>
            <el-button size="small" type="primary" :loading="saving" @click="saveAndApply">保存并应用</el-button>
          </div>

          <!-- 菜单元信息 -->
          <div class="border border-slate-200 rounded-lg bg-white px-3 py-2">
            <div class="flex flex-wrap items-center gap-3">
              <div class="flex items-center gap-2 min-w-[160px]">
                <i class="fa-solid fa-sliders text-slate-400"></i>
                <el-tag size="small" effect="plain">{{ draftStats.nodes }} 节点</el-tag>
                <el-tag size="small" effect="plain" type="info">{{ draftStats.keys }} 按键</el-tag>
              </div>
              <label class="flex items-center gap-1 text-xs text-slate-500">
                入口节点
                <el-select v-model="draft.entry_node" size="small" style="width:130px">
                  <el-option v-for="n in draftNodeNames" :key="n" :value="n" :label="n"></el-option>
                </el-select>
              </label>
              <label class="flex items-center gap-1 text-xs text-slate-500">
                启用
                <el-switch v-model="draft.enabled" size="small"></el-switch>
              </label>
              <div class="flex-1"></div>
              <el-button size="small" @click="openPromptDrawer">
                <el-icon><Files /></el-icon>语音库<span class="ml-1 text-slate-400">{{ menuPrompts.length }}</span>
              </el-button>
              <el-button size="small" @click="copyJson">复制 JSON</el-button>
              <el-button size="small" title="导出节点 JSON 文件" @click="exportJson">导出</el-button>
              <el-button size="small" title="从 JSON 文件 / 粘贴导入节点" @click="openImport">导入</el-button>
              <el-popconfirm title="删除这个 IVR 菜单？" @confirm="remove(draft)">
                <template #reference>
                  <el-button size="small" type="danger" plain>删除</el-button>
                </template>
              </el-popconfirm>
            </div>
            <div class="mt-2 flex items-center gap-2">
              <span class="text-xs text-slate-500 shrink-0">备注</span>
              <el-input v-model="draft.description" size="small" placeholder="用途说明（可选）"></el-input>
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
    <el-dialog v-model="showCreate" title="新建 IVR 菜单" width="520px" destroy-on-close>
      <el-form tag="div" label-position="top">
        <el-form-item label="菜单名（拨号规则 app_chain 里引用，保存后不可改）" required>
          <el-input v-model="createForm.name" placeholder="例如 main_menu" class="font-mono" maxlength="31"></el-input>
        </el-form-item>
        <el-form-item label="增加 IVR 示例（可选模板）">
          <el-select v-model="createForm.template" style="width:100%" @change="onTemplateChange">
            <el-option v-for="t in TEMPLATES" :key="t.id" :value="t.id" :label="t.label"></el-option>
          </el-select>
          <div class="text-[11px] text-slate-400 mt-1 leading-4">
            {{ createTemplate.desc }}
            <span v-if="createTemplate.nodes.length > 1" class="text-slate-500">
              （{{ createTemplate.nodes.length }} 节点）
            </span>
          </div>
        </el-form-item>
        <el-form-item label="租户">
          <el-select v-model="createForm.tenant_id" style="width:100%" filterable>
            <el-option v-for="tn in tenantOptions" :key="tn.id" :value="tn.id"
                       :label="'T' + tn.id + ' — ' + tn.tenant_name"></el-option>
          </el-select>
        </el-form-item>
        <el-form-item label="备注">
          <el-input v-model="createForm.description" type="textarea" :rows="2" placeholder="可选"></el-input>
        </el-form-item>
        <div class="text-xs text-slate-400 leading-5">
          选择示例会自动生成一套可直接跑通的多级菜单（语音路径可创建后在「语音库」里替换）；
          选“空白菜单”则只有一个 main 根节点（按 0 转前台 1000）。<br>
          支持多级菜单：节点上点 <i class="fa-solid fa-plus"></i> 逐层挂子菜单；需要“请输入分机号”时把节点类型改成<b>收号转接</b>。
        </div>
      </el-form>
      <template #footer>
        <el-button @click="showCreate = false">取消</el-button>
        <el-button type="primary" :loading="creating" @click="doCreate">创建并编排</el-button>
      </template>
    </el-dialog>

    <!-- 导入节点 JSON：粘贴或选文件，解析校验后确认替换当前草稿 -->
    <el-dialog v-model="showImport" title="导入节点 JSON" width="640px" destroy-on-close>
      <div class="space-y-2">
        <div class="text-xs text-slate-500 leading-5">
          粘贴节点 JSON（数组，或「导出」生成的含 nodes 数组的文件内容），也可以直接选择 .json 文件。
          导入会<b>替换当前菜单的全部节点</b>，只改草稿，点「保存」才生效。
        </div>
        <el-input v-model="importText" type="textarea" :rows="10"
                  placeholder='[{"name":"main","prompt":"ivr/welcome.wav","choices":[...]}]'></el-input>
        <div class="flex items-center gap-2">
          <input ref="importFileInput" type="file" accept=".json,application/json" class="hidden" @change="onImportFile">
          <el-button size="small" @click="pickImportFile">选择文件…</el-button>
          <span v-if="importParsed" class="text-xs"
                :class="importParsed.error ? 'text-red-600' : 'text-emerald-600'">
            {{ importParsed.error || `解析成功：${importParsed.nodes.length} 个节点` }}
          </span>
        </div>
      </div>
      <template #footer>
        <el-button @click="showImport = false">取消</el-button>
        <el-button type="primary" :disabled="!importParsed || !!importParsed.error" @click="doImport">
          替换当前节点
        </el-button>
      </template>
    </el-dialog>

    <!-- 语音库抽屉：按当前 IVR 菜单维护 prompts/ivr/<menu>/*.wav -->
    <el-drawer v-model="promptDrawer" :title="'IVR 语音库 · ' + (draft ? draft.name : '未选择菜单')" size="540px">
      <div v-if="!draft" class="text-sm text-slate-400 border border-dashed rounded-lg p-8 text-center leading-6">
        先选择左侧一个 IVR 菜单，<br>再在这里维护它自己的语音文件。
      </div>
      <div v-else class="space-y-3">
        <div class="border border-dashed border-slate-300 rounded-lg p-3 text-center">
          <input ref="fileInput" type="file" accept=".wav" class="hidden" @change="onUpload">
          <el-button size="small" type="primary" :loading="uploading" @click="pickUpload">
            <el-icon><UploadFilled /></el-icon>上传到 {{ draft.name }}
          </el-button>
          <div class="text-[11px] text-slate-400 mt-1 leading-4">
            每次上传都会生成唯一存储名，<b>同名不会互相覆盖</b>；要更新已有音频请用行内「替换」。<br>
            建议 <b>8000Hz / 单声道 / 16bit</b>（G.711 放音最佳），
            目录 <code class="bg-slate-100 px-1 rounded">{{ promptDir || ('prompts/ivr/' + draft.name) }}</code>
          </div>
        </div>

        <div v-if="promptLoading" class="text-xs text-slate-400 text-center py-4">加载中…</div>
        <template v-else>
          <div>
            <div class="text-xs font-semibold text-slate-600 mb-1">
              本菜单语音 <span class="font-normal text-slate-400">({{ menuPrompts.length }})</span>
            </div>
            <div v-if="!menuPrompts.length" class="text-[11px] text-slate-400 text-center py-4 border border-dashed rounded-lg">
              还没有上传过语音，点上面“上传到 {{ draft.name }}”
            </div>
            <div v-else class="divide-y divide-slate-100 border border-slate-200 rounded-lg overflow-hidden">
              <div v-for="f in menuPrompts" :key="f.name" class="px-3 py-2">
                <div class="flex items-center gap-2">
                  <i class="fa-solid fa-music text-blue-500 text-xs"></i>
                  <span class="text-xs flex-1 truncate" :title="f.clip">{{ f.display_name || f.name }}</span>
                  <el-tag v-if="usedPrompts.has(f.clip)" size="small" type="success" effect="plain">使用中</el-tag>
                  <el-tag v-if="!isPreferredWav(f)" size="small" type="warning" effect="plain">非 8k/单声道</el-tag>
                  <el-button link size="small" @click="pickReplace(f)">替换</el-button>
                  <el-button link size="small" @click="previewPrompt(f)">试听</el-button>
                  <el-popconfirm title="删除这个提示音？" @confirm="deletePrompt(f)">
                    <template #reference><el-button link type="danger" size="small">删除</el-button></template>
                  </el-popconfirm>
                </div>
                <div class="text-[11px] text-slate-400 pl-5">
                  {{ wavInfo(f) }} · {{ fmtSize(f.size) }} · 引用 <code class="bg-slate-100 px-1 rounded">{{ f.clip }}</code>
                </div>
              </div>
            </div>
          </div>

          <div v-if="sharedPrompts.length">
            <div class="text-xs font-semibold text-slate-600 mb-1">
              共享语音 <span class="font-normal text-slate-400">({{ sharedPrompts.length }} · prompts/ivr 下，只读)</span>
            </div>
            <div class="divide-y divide-slate-100 border border-slate-200 rounded-lg overflow-hidden bg-slate-50/50">
              <div v-for="f in sharedPrompts" :key="f.clip" class="px-3 py-2">
                <div class="flex items-center gap-2">
                  <i class="fa-solid fa-share-nodes text-slate-400 text-xs"></i>
                  <span class="text-xs flex-1 truncate" :title="f.clip">{{ f.display_name || f.name }}</span>
                  <el-tag v-if="usedPrompts.has(f.clip)" size="small" type="success" effect="plain">使用中</el-tag>
                  <el-tag v-if="!isPreferredWav(f)" size="small" type="warning" effect="plain">非 8k/单声道</el-tag>
                  <el-button link size="small" @click="previewPrompt(f)">试听</el-button>
                </div>
                <div class="text-[11px] text-slate-400 pl-5">
                  {{ wavInfo(f) }} · {{ fmtSize(f.size) }} · 引用 <code class="bg-slate-100 px-1 rounded">{{ f.clip }}</code>
                </div>
              </div>
            </div>
          </div>
        </template>

        <div v-if="previewUrl" class="border border-slate-200 rounded-lg p-2">
          <div class="text-[11px] text-slate-500 mb-1">试听：{{ previewName }}</div>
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
    label: '空白菜单（单节点）',
    suggestName: '',
    entry: 'main',
    desc: '一个 main 根节点，按 0 转前台 1000，从零开始编排。',
    nodes: [menuNode('main', '', '', [ch('0', 'transfer', '1000')])],
  },
  {
    id: 'operator_l5',
    label: '五级运营商示例（语言 → 业务 → 内容 → 收号）',
    suggestName: 'ivr_demo_5level',
    entry: 'main',
    desc: 'main(语言) → cn/en(业务) → biz_personal(业务内容) → content_bill(明细) → ext_input(收号转接)，共 8 节点，含 * 返回上级；除 welcome.wav 外需在「语音库」上传示例语音。',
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
    label: '总机 + 分机号输入',
    suggestName: 'ivr_ext_input',
    entry: 'main',
    desc: '按 1 输入 2~4 位分机号（# 结束，满位自动转接），按 0 转前台 1000。',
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
  TEMPLATES.find(t => t.id === createForm.value.template) || TEMPLATES[0]);

// 切换示例：仅在该字段为空/仍是模板文案时才自动填充，避免覆盖用户输入
function onTemplateChange(id) {
  const t = TEMPLATES.find(x => x.id === id) || TEMPLATES[0];
  if (!(createForm.value.name || '').trim() && t.suggestName)
    createForm.value.name = t.suggestName;
  const desc = (createForm.value.description || '').trim();
  const isTplDesc = TEMPLATES.some(x => x.desc === desc);
  if (!desc || isTplDesc)
    createForm.value.description = t.desc;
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
  info: wavInfo(f) + (f.size ? ' · ' + fmtSize(f.size) : '') + (isPreferredWav(f) ? '' : ' · 建议 8kHz/单声道'),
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
    ElMessage.error('加载 IVR 列表失败：' + (e.message || e));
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
      '当前菜单有未保存的修改，继续将丢失这些修改。',
      '未保存的修改',
      { type: 'warning', confirmButtonText: '放弃修改', cancelButtonText: '继续编辑' });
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
  if (!name) { ElMessage.error('请填写菜单名'); return; }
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
      ? '已创建，开始编排节点'
      : `已按「${tpl.label}」创建，可直接改语音与节点`);
  } catch (e) {
    ElMessage.error('创建失败：' + (e.message || e));
  } finally { creating.value = false; }
}

async function save() {
  if (!draft.value) return false;
  /* 保存闸门：error 级别问题（重名/断链/HTTP 缺失等）直接阻断，并定位到出错节点 */
  const v = designerRef.value?.validate?.();
  if (v && v.errors.length) {
    const first = v.errors[0];
    ElMessage({
      message: `配置有 ${v.errors.length} 处错误，未保存：${first.msg}`,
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
        message: `已保存，仍有 ${v.warnings.length} 条建议（菜单树/按键行/画布已就地标记）`,
        type: 'warning', duration: 4000, showClose: true,
      });
    }
    return true;
  } catch (e) {
    ElMessage.error('保存失败：' + (e.message || e));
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
    ElMessage.success('已删除');
  } catch (e) {
    ElMessage.error('删除失败：' + (e.message || e));
  }
}

async function reloadCore() {
  try {
    const r = await API.post(API_PATH + '/reload');
    ElMessage({ message: `已加载到核心：${r.reloaded ?? 0} 个启用菜单`, type: 'success', duration: 3000, showClose: true });
  } catch (e) {
    ElMessage({ message: '加载到核心失败：' + (e.message || e), type: 'error', duration: 5000, showClose: true });
  }
}

function copyJson() {
  if (!draft.value) return;
  navigator.clipboard?.writeText(draft.value.nodes_json || '[]')
    .then(() => ElMessage.success('节点 JSON 已复制'))
    .catch(() => ElMessage.warning('复制失败，请手动选择复制'));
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
  ElMessage.success('已导出 JSON 文件');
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
    ElMessage.error('读取文件失败：' + (e.message || e));
  }
}

/* 实时解析校验：数组或导出对象（含 nodes 数组），节点必须是对象 */
const importParsed = computed(() => {
  const text = (importText.value || '').trim();
  if (!text) return null;
  let data;
  try { data = JSON.parse(text); } catch (e) { return { error: 'JSON 解析失败：' + e.message }; }
  const nodes = Array.isArray(data) ? data
    : (data && typeof data === 'object' && Array.isArray(data.nodes) ? data.nodes : null);
  if (!nodes) return { error: '需要节点数组，或含 nodes 数组的导出文件对象' };
  if (!nodes.length) return { error: '节点数组为空' };
  if (nodes.some(n => !n || typeof n !== 'object' || Array.isArray(n)))
    return { error: '存在非法节点（每个节点必须是对象）' };
  const entry = (!Array.isArray(data) && data.entry_node) || '';
  return { nodes, entry };
});

async function doImport() {
  const p = importParsed.value;
  if (!draft.value || !p || p.error) return;
  try {
    await ElMessageBox.confirm(
      `将用导入的 ${p.nodes.length} 个节点替换当前菜单 "${draft.value.name}" 的全部节点。`,
      '导入确认', { type: 'warning', confirmButtonText: '替换', cancelButtonText: '取消' });
  } catch (e) { return; }
  draft.value.nodes_json = JSON.stringify(p.nodes);
  if (p.entry && p.nodes.some(n => n.name === p.entry)) draft.value.entry_node = p.entry;
  showImport.value = false;
  importText.value = '';
  ElMessage.success(`已导入 ${p.nodes.length} 个节点，点「保存」生效`);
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
    ElMessage.warning('先选择或新建一个 IVR 菜单，再维护它的语音');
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
  if (!/\.wav$/i.test(file.name)) { ElMessage.error('仅支持 .wav 提示音'); return; }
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
      ElMessage({ message: warns.join('；'), type: 'warning', duration: 6000, showClose: true });
    } else {
      ElMessage.success(target ? `已替换 ${target.display_name || target.name}` : `已上传 ${file.name}`);
    }
    await loadPrompts(menu);
  } catch (e) {
    ElMessage.error('上传失败：' + (e.message || e));
  } finally { uploading.value = false; }
}

async function deletePrompt(f) {
  if (!draft.value) return;
  const menu = draft.value.name;
  try {
    await API.del('/ivr-prompts/' + encodeURIComponent(menu) + '/' + encodeURIComponent(f.name));
    if (previewName.value === f.name) clearPreview();
    await loadPrompts(menu);
    ElMessage.success('已删除');
  } catch (e) {
    ElMessage.error('删除失败：' + (e.message || e));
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
    ElMessage.error('试听失败：' + (e.message || e));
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
      ElMessage.warning(`语音库里没有 ${clip}（未上传或路径写错）`);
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
        ElMessage.error('试听失败：' + (e.message || e));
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
