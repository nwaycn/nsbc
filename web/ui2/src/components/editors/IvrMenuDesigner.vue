<template>
  <div class="ivr-designer">
    <!-- 单默认节点时的三步上手指引 -->
    <div v-if="showGuide && !guideDismissed"
         class="mb-2 border border-blue-200 bg-blue-50 rounded-lg px-3 py-2 text-[12px] text-slate-600 leading-5">
      <div class="flex items-center gap-2 mb-0.5">
        <i class="fa-solid fa-lightbulb text-amber-500"></i>
        <b>三步上手</b>
        <div class="flex-1"></div>
        <i class="fa-solid fa-xmark cursor-pointer text-slate-400 hover:text-slate-600"
           title="关闭指引" @click="guideDismissed = true"></i>
      </div>
      ① 给 main 设置<b>提示音</b>（欢迎语，右边 <i class="fa-solid fa-upload"></i> 可直接上传）；
      ② 在「按键应答」里加按键，如 <b>1 → 子菜单</b>、<b>0 → 转分机 1000</b>；
      ③ 点节点上的 <i class="fa-solid fa-plus"></i> 挂子菜单逐层扩展，完成后<b>保存 → 应用到核心</b>。
    </div>

    <div class="flex gap-2 items-start">
      <!-- ===== 左：菜单树 ===== -->
      <div v-if="treeOpen" class="w-56 shrink-0">
        <div class="flex items-center justify-between mb-1">
          <span class="text-xs font-semibold text-slate-600">菜单树 {{ nodes.length }}</span>
          <div class="flex items-center gap-1">
            <el-button link size="small" title="收起菜单树" @click="treeOpen = false">
              <i class="fa-solid fa-angles-left"></i>
            </el-button>
            <el-button link size="small" title="全部折叠" @click="toggleAll(true)">
              <i class="fa-solid fa-compress"></i>
            </el-button>
            <el-button link size="small" title="全部展开" @click="toggleAll(false)">
              <i class="fa-solid fa-expand"></i>
            </el-button>
            <el-button link size="small" :disabled="!canUndo" title="撤销 (Ctrl+Z)" @click="undo">
              <i class="fa-solid fa-rotate-left"></i>
            </el-button>
            <el-button link size="small" :disabled="!canRedo" title="重做 (Ctrl+Shift+Z)" @click="redo">
              <i class="fa-solid fa-rotate-right"></i>
            </el-button>
          </div>
        </div>
        <div class="mb-1">
          <el-input v-model="treeQuery" size="small" clearable placeholder="搜索节点名 / 提示音">
            <template #prefix><i class="fa-solid fa-magnifying-glass text-[11px] text-slate-300"></i></template>
          </el-input>
          <div v-if="treeQuery.trim()" class="text-[11px] mt-0.5 px-0.5"
               :class="searchMatches ? 'text-slate-400' : 'text-amber-600'">
            {{ searchMatches ? `匹配 ${searchMatches} 个节点，已自动展开上级` : '没有匹配的节点' }}
          </div>
        </div>
        <div ref="treeBox" class="ivr-tree border border-slate-200 rounded-lg bg-white p-1 max-h-[62vh] overflow-auto">
          <div v-for="row in visibleRows" :key="row.node._id"
               class="ivr-tree-row"
               :data-nid="row.node._id"
               :class="{ 'is-match': rowMatches(row.node) && row.node._id !== selectedId, 'is-active': row.node._id === selectedId }"
               :style="{ paddingLeft: (4 + row.depth * 14) + 'px' }"
               @click="selectedId = row.node._id">
            <i v-if="row.hasChildren" class="fa-solid text-[10px] text-slate-400 w-3 cursor-pointer"
               :class="(treeQuery.trim() || !isCollapsed(row.node)) ? 'fa-caret-down' : 'fa-caret-right'"
               @click.stop="toggle(row.node)"></i>
            <i v-else class="fa-solid fa-circle text-[4px] text-slate-200 w-3"></i>
            <span class="text-xs font-mono truncate flex-1"
                  :class="row.node.name ? 'text-slate-700' : 'text-slate-300'">
              {{ row.node.name || '(未命名)' }}
            </span>
            <!-- 校验徽标：错误/警告直接落在节点上，不再只堆在页面底部 -->
            <i v-if="nodeErrCount(row.node.name)" class="fa-solid fa-circle text-[6px] text-red-500 shrink-0"
               :title="errTip(nodeIssues(row.node.name))"></i>
            <i v-else-if="nodeWarnCount(row.node.name)" class="fa-solid fa-circle text-[6px] text-amber-500 shrink-0"
               :title="warnTip(row.node.name)"></i>
            <i v-if="stats.selfLoop.get(row.node.name)" class="fa-solid fa-rotate-left text-[9px] text-orange-500 shrink-0"
               :title="'自环：有按键指回本节点 ×' + stats.selfLoop.get(row.node.name)"></i>
            <span v-if="stats.count.get(row.node.name)" class="text-[9px] text-slate-400 shrink-0"
                  :title="'被 ' + stats.count.get(row.node.name) + ' 处引用'">↩{{ stats.count.get(row.node.name) }}</span>
            <span class="text-[10px] text-slate-400 shrink-0">
              {{ row.node.kind === 1 ? '收号' : row.node.choices.length + '键' }}
            </span>
            <i class="fa-solid fa-star text-[10px] shrink-0"
               :class="entryNode === row.node.name ? 'text-amber-400' : 'text-slate-200 hover:text-amber-300'"
               :title="entryNode === row.node.name ? '入口节点（根）' : '设为入口节点'"
               @click.stop="makeEntry(row.node)"></i>
            <span class="ivr-row-actions">
              <i class="fa-solid fa-plus" title="新增子菜单" @click.stop="addChild(row.node)"></i>
              <i class="fa-solid fa-arrow-up" title="上移" @click.stop="moveSibling(row.node, -1)"></i>
              <i class="fa-solid fa-arrow-down" title="下移" @click.stop="moveSibling(row.node, 1)"></i>
            </span>
          </div>
          <div v-if="!visibleRows.length" class="text-[11px] text-slate-400 border border-dashed rounded p-2 text-center">
            {{ treeQuery.trim() ? '没有匹配的节点' : '暂无节点，点“+ 一级菜单”' }}
          </div>
        </div>
        <el-button link type="primary" size="small" class="mt-1" @click="addChild(null)">+ 一级菜单</el-button>
        <div class="text-[11px] text-slate-400 mt-1 leading-4">
          星标 = <b>入口节点（根）</b>，当前：<b>{{ entryNode || 'main' }}</b><br>
          快捷键：Ctrl+Z 撤销 · Ctrl+Shift+Z 重做 · Ctrl+D 复制子树 · Delete 删除 · Ctrl+S 保存
        </div>
      </div>
      <div v-else class="w-8 shrink-0 border border-slate-200 rounded-lg bg-white py-1 flex flex-col items-center gap-1 cursor-pointer hover:bg-slate-50"
           title="展开菜单树" @click="treeOpen = true">
        <i class="fa-solid fa-bars text-[11px] text-slate-500"></i>
        <span class="text-[10px] text-slate-400" style="writing-mode: vertical-rl">{{ nodes.length }} 节点</span>
      </div>

      <!-- ===== 中：节点表单（限宽 + 短字段三列） ===== -->
      <div ref="formBox" class="flex-1 min-w-0">
        <div v-if="!cur" class="text-sm text-slate-400 border border-dashed rounded p-6 text-center">
          选择左侧节点开始配置
        </div>
        <div v-else class="space-y-2 max-w-[1000px]">
          <!-- 基本信息 -->
          <div class="border border-slate-200 rounded-lg bg-white">
            <div class="px-3 py-2 bg-slate-50 border-b flex items-center gap-2 rounded-t-lg">
              <i class="fa-solid fa-branch text-blue-600"></i>
              <span class="text-xs font-semibold text-slate-600">节点设置 · 第 {{ curDepth + 1 }} 层</span>
              <span v-if="entryNode === cur.name" class="text-[11px] bg-amber-100 text-amber-700 px-1.5 rounded">根 / 入口</span>
              <div class="flex-1"></div>
              <el-button link size="small" @click="addChild(cur)">+ 子菜单</el-button>
              <el-button link size="small" title="复制当前节点及其子树 (Ctrl+D)" @click="duplicateNode">复制子树</el-button>
              <el-button link type="danger" size="small" :disabled="nodes.length <= 1" @click="removeNode">删除</el-button>
            </div>
            <div class="p-3 grid grid-cols-2 gap-3">
              <label class="block">
                <span class="text-xs text-slate-500">节点名（跳转以此为准）</span>
                <el-input v-model="cur.name" size="small" placeholder="main / sales / support" class="font-mono"
                          :maxlength="MAX_NAME_LEN" @focus="onNameFocus" @change="onNameChange"></el-input>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">节点类型</span>
                <el-select v-model="cur.kind" size="small" style="width:100%">
                  <el-option :value="0" label="按键菜单（按 1/2/3 选择）"></el-option>
                  <el-option :value="1" label="收号转接（请输入分机号）"></el-option>
                </el-select>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">上级菜单（仅影响编排展示）</span>
                <el-select v-model="cur.parent" size="small" style="width:100%" :disabled="entryNode === cur.name">
                  <el-option v-for="o in parentOptions" :key="o.value" :value="o.value" :label="o.label"></el-option>
                </el-select>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">提示音</span>
                <PromptField v-model="cur.prompt" :prompts="promptList" :preview="previewClip" :library-loaded="promptLibraryReady"
                             :upload="!!uploadPrompt" placeholder="选择或输入 prompts/ivr/ 下的文件名"
                             @upload="openPromptLibrary" />
              </label>
              <!-- 三个时间类短字段同一行，避免各占一整块纵向空间 -->
              <div class="col-span-2 grid grid-cols-3 gap-3">
                <label class="block">
                  <span class="text-xs text-slate-500">首次等待（秒）</span>
                  <el-input-number v-model="cur.initial_timeout_s" :min="1" :max="120" :controls="false" size="small" style="width:100%"></el-input-number>
                </label>
                <label class="block">
                  <span class="text-xs text-slate-500">{{ cur.kind === 1 ? '位间等待（秒，停顿即完成）' : '按键间隔（秒）' }}</span>
                  <el-input-number v-model="cur.interdigit_timeout_s" :min="1" :max="60" :controls="false" size="small" style="width:100%"></el-input-number>
                </label>
                <label class="block">
                  <span class="text-xs text-slate-500">最大重试次数</span>
                  <el-input-number v-model="cur.max_retries" :min="1" :max="10" :controls="false" size="small" style="width:100%"></el-input-number>
                </label>
              </div>
              <div class="col-span-2 text-[11px] text-slate-400 leading-4">
                提示音相对路径按 <code class="bg-slate-100 px-1 rounded">prompts/</code> 解析：<code class="bg-slate-100 px-1 rounded">ivr/welcome.wav</code> → <code class="bg-slate-100 px-1 rounded">prompts/ivr/</code> 下；
                建议 8kHz / 单声道 / 16bit（G.711 放音最佳）。
              </div>
            </div>
          </div>

          <!-- 收号设置（collect 节点） -->
          <div v-if="cur.kind === 1" class="border border-slate-200 rounded-lg bg-white">
            <div class="px-3 py-2 bg-slate-50 border-b rounded-t-lg flex items-center gap-2">
              <i class="fa-solid fa-keyboard text-amber-500"></i>
              <span class="text-xs font-semibold text-slate-600">收号设置</span>
              <span class="text-[11px] text-slate-400">用户输入分机号 / 工号后转接</span>
              <div class="flex-1"></div>
              <span class="text-[10px] text-slate-400">在上级菜单“按键应答 → 收号转接”进入本节点</span>
            </div>
            <div class="p-3 grid grid-cols-2 gap-3">
              <label class="block">
                <span class="text-xs text-slate-500">最少位数</span>
                <el-input-number v-model="cur.collect_min_digits" :min="1" :max="15" :controls="false" size="small" style="width:100%"></el-input-number>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">最多位数（满位自动转接）</span>
                <el-input-number v-model="cur.collect_max_digits" :min="1" :max="15" :controls="false" size="small" style="width:100%"></el-input-number>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">结束键</span>
                <el-select v-model="cur.collect_terminator" size="small" style="width:100%">
                  <el-option value="#" label="#（按 # 结束）"></el-option>
                  <el-option value="*" label="*（按 * 结束）"></el-option>
                  <el-option value="" label="无（满位 / 停顿结束）"></el-option>
                </el-select>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">转接前缀（可空，如出局字冠 8）</span>
                <el-input v-model="cur.collect_prefix" size="small" placeholder="例如 8，输入 1234 → 转 81234" class="font-mono"
                          :maxlength="MAX_PREFIX_LEN"></el-input>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">收号完成后</span>
                <el-select v-model="cur.collect_finish" size="small" style="width:100%">
                  <el-option :value="0" label="转接到分机（前缀+号码）"></el-option>
                  <el-option :value="1" label="HTTP 查询后转接"></el-option>
                  <el-option :value="2" label="HTTP 通知后挂断"></el-option>
                  <el-option :value="3" label="HTTP 查询后进入菜单"></el-option>
                </el-select>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">{{ collectPromptLabel }}</span>
                <PromptField v-model="cur[collectPromptKey]" :prompts="promptList" :preview="previewClip" :library-loaded="promptLibraryReady"
                             :upload="!!uploadPrompt" placeholder="如 ivr/connecting.wav" @upload="openPromptLibrary" />
              </label>
              <label v-if="cur.collect_finish !== 0" class="block col-span-2">
                <span class="text-xs text-slate-500">
                  HTTP 地址（支持 http:// 与 https://，<code class="bg-slate-100 px-1 rounded">{digits}</code> 会替换成用户输入的号码）
                </span>
                <el-input v-model="cur.collect_http_url" size="small" class="font-mono"
                          :maxlength="MAX_URL_LEN"
                          placeholder="https://ivr.example.com:8443/lookup?ext={digits}"></el-input>
                <el-checkbox v-model="cur.collect_http_insecure" :true-label="1" :false-label="0" class="mt-1">
                  <span class="text-[11px] text-slate-500">忽略证书校验（自签证书 / 内网 HTTPS 才需要）</span>
                </el-checkbox>
              </label>
              <label v-if="cur.collect_finish === 3" class="block">
                <span class="text-xs text-slate-500">查询后进入的节点</span>
                <el-select v-model="cur.collect_next_node" size="small" filterable style="width:100%">
                  <el-option value="" label="（未选择，将降级为查询后挂断）"></el-option>
                  <el-option v-for="n in nodes" :key="n._id" :value="n.name"
                             :label="nodeLabel(n)" :disabled="n._id === cur._id"></el-option>
                </el-select>
              </label>
              <label v-if="cur.collect_finish === 0 || cur.collect_finish === 1" class="block">
                <span class="text-xs text-slate-500">转接失败提示音（可空）</span>
                <PromptField v-model="cur.collect_fail_prompt" :prompts="promptList" :preview="previewClip" :library-loaded="promptLibraryReady"
                             :upload="!!uploadPrompt" placeholder="如 ivr/transfer_fail.wav" @upload="openPromptLibrary" />
              </label>
              <label v-if="cur.collect_finish === 0 || cur.collect_finish === 1" class="block">
                <span class="text-xs text-slate-500">转接失败后</span>
                <el-select v-model="cur.collect_fail_goto" size="small" filterable style="width:100%">
                  <el-option value="" label="挂断"></el-option>
                  <el-option v-for="n in nodes" :key="n._id" :value="n.name"
                             :label="'返回节点 ' + n.name" :disabled="n._id === cur._id"></el-option>
                </el-select>
              </label>
              <label v-if="cur.collect_finish === 0 || cur.collect_finish === 1" class="block">
                <span class="text-xs text-slate-500">转接时回铃音</span>
                <el-checkbox v-model="cur.collect_ringback" :true-label="1" :false-label="0">
                  <span class="text-[11px] text-slate-500">给主叫放内置回铃音（B 腿接通自动停）</span>
                </el-checkbox>
              </label>
              <div class="col-span-2 text-[11px] text-slate-500 leading-4 bg-slate-50 border border-slate-100 rounded p-2">
                满 <b>{{ cur.collect_max_digits }}</b> 位、按结束键或停顿（{{ cur.interdigit_timeout_s }}s）即结束；
                不足 <b>{{ cur.collect_min_digits }}</b> 位按“无效输入”重试。<br>
                <template v-if="cur.collect_finish === 0">
                  目标预览：输入 <b class="font-mono">1234</b> → 转接
                  <b class="font-mono text-blue-600">{{ (cur.collect_prefix || '') + '1234' }}</b>；
                  <span class="text-emerald-600">由核心自动发起转接，无需再配按键。</span>
                </template>
                <template v-else-if="cur.collect_finish === 1">
                  请求 <b class="font-mono text-blue-600">{{ (cur.collect_http_url || '（未填 URL）').replace('{digits}', '1234') }}</b>；
                  响应体非空则转接响应体，为空/失败则转
                  <b class="font-mono">{{ (cur.collect_prefix || '') + '1234' }}</b>。
                  <span class="text-amber-600">后端需返回纯文本目标号码。</span>
                </template>
                <template v-else-if="cur.collect_finish === 3">
                  请求 <b class="font-mono text-blue-600">{{ (cur.collect_http_url || '（未填 URL）').replace('{digits}', '1234') }}</b>；
                  查询完成后进入节点 <b class="font-mono text-blue-600">{{ cur.collect_next_node || '（未选择）' }}</b>
                  并继续收键（响应体忽略）。
                </template>
                <template v-else>
                  请求 <b class="font-mono text-blue-600">{{ (cur.collect_http_url || '（未填 URL）').replace('{digits}', '1234') }}</b>；
                  <span class="text-amber-600">只做通知，请求结束（或超时 1.5s）后挂断。</span>
                </template><br>
                <span v-if="previewFinishPrompt" class="text-slate-500">
                  收号结束后先放 <b class="font-mono">{{ previewFinishPrompt }}</b>，再执行上面的动作。<br>
                </span>
                <span v-if="cur.collect_finish === 0 || cur.collect_finish === 1" class="text-slate-500">
                  转接失败（号码无法路由/转接请求失败）：{{ cur.collect_fail_prompt ? '先放 ' + cur.collect_fail_prompt + '，' : '' }}{{ cur.collect_fail_goto ? '返回节点 ' + cur.collect_fail_goto : '挂断' }}；
                  REFER 被话机拒绝时核心自动回退服务端转接（主叫听内置回铃音）。<br>
                </span>
                <span class="text-slate-400">HTTP 请求在后台线程执行（总超时 1.5s）不阻塞语音/信令；https 走系统 CA 校验，自签证书勾选上方忽略。</span>
              </div>
            </div>
          </div>

          <!-- 按键应答（menu 节点） -->
          <div v-else class="border border-slate-200 rounded-lg bg-white">
            <div class="px-3 py-2 bg-slate-50 border-b flex items-center gap-2 rounded-t-lg">
              <i class="fa-solid fa-keyboard text-emerald-600"></i>
              <span class="text-xs font-semibold text-slate-600">按键应答（拖拽排序）</span>
              <span class="text-[11px] text-slate-400">{{ cur.choices.length }} 个按键</span>
              <div class="flex-1"></div>
              <el-select v-model="keyTpl" size="small" style="width:126px" placeholder="按键模板"
                         @change="applyKeyTemplate">
                <el-option value="digits" label="补全 0-9"></el-option>
                <el-option value="starhash" label="补全 * #（挂断）"></el-option>
                <el-option value="star_back" label="* 返回上级"></el-option>
                <el-option value="zero_operator" label="0 转人工（待填）"></el-option>
              </el-select>
              <el-button link type="primary" size="small" @click="addChoice(cur)">+ 按键</el-button>
            </div>
            <div class="p-2">
              <div v-if="!cur.choices.length" class="text-[11px] text-slate-400 italic mb-2 px-1">
                还没有按键。未匹配任何按键时走下方的“无效按键”处理。
              </div>
              <draggable v-model="cur.choices" item-key="_cid" handle=".choice-handle" :animation="150"
                         ghost-class="ivr-ghost" class="space-y-0.5">
                <template #item="{ element: ch, index: ci }">
                  <ChoiceRow :choice="ch" :nodes="nodes" :collect-nodes="collectNodes" :prompts="promptList"
                             :node-name="cur.name" :preview="previewClip" :library-loaded="promptLibraryReady" :upload="!!uploadPrompt"
                             :highlight="hlNode === cur.name && highlightKeys.has(ch.key)"
                             :class="{ 'is-hl': hlNode === cur.name && highlightKeys.has(ch.key) }"
                             :err-msg="keyErrMsg(ch.key)" :warn-msg="keyWarnMsg(ch.key)"
                             :can-up="ci > 0" :can-down="ci < cur.choices.length - 1"
                             @act-change="onActChange(ch)"
                             @remove="cur.choices.splice(ci, 1)"
                             @move="moveChoice(ci, $event)"
                             @goto="selectNodeByName"
                             @create-collect="onActChange(ch)"
                             @upload="openPromptLibrary" />
                </template>
              </draggable>
            </div>
          </div>

          <!-- 兜底处理 -->
          <div class="border border-slate-200 rounded-lg bg-white">
            <div class="px-3 py-2 bg-slate-50 border-b rounded-t-lg flex items-center gap-2">
              <i class="fa-solid fa-triangle-exclamation text-amber-500"></i>
              <span class="text-xs font-semibold text-slate-600">兜底处理</span>
              <span class="text-[11px] text-slate-400">重试次数用尽后执行</span>
              <div class="flex-1"></div>
              <el-select v-model="fallbackTpl" size="small" style="width:170px" placeholder="兜底预设（一键设置）"
                         @change="applyFallbackPreset">
                <el-option value="hangup" label="重试后挂断"></el-option>
                <el-option value="operator" label="转人工（待填号码）"></el-option>
                <el-option value="replay" label="重播提示音后挂断"></el-option>
              </el-select>
            </div>
            <div class="p-3 grid grid-cols-2 gap-3">
              <div v-for="fb in fallbacks" :key="fb.key" class="border border-slate-100 rounded-lg p-2 bg-slate-50/50">
                <div class="text-xs text-slate-500 mb-1">{{ fb.label }}</div>
                <div class="flex items-start gap-1">
                  <el-select v-model="fb.target.act" size="small" style="width:104px" @change="onActChange(fb.target)">
                    <el-option v-for="a in FALLBACK_ACTS" :key="a.value" :value="a.value" :label="a.label"></el-option>
                  </el-select>
                  <div class="flex-1 min-w-0">
                    <PromptField v-if="fb.target.act === 'play'" v-model="fb.target.arg" :prompts="promptList"
                                 :preview="previewClip" :library-loaded="promptLibraryReady" :upload="!!uploadPrompt" placeholder="重播音频"
                                 @upload="openPromptLibrary" />
                    <el-input v-else v-model="fb.target.arg" size="small" :disabled="fb.target.act === 'hangup'"
                              :placeholder="fb.target.act === 'hangup' ? '挂断，无需参数' : argHint(fb.target.act)"></el-input>
                  </div>
                </div>
              </div>
            </div>
          </div>

          <!-- 引用关系（双向可点） -->
          <div class="border border-slate-200 rounded-lg bg-white">
            <div class="px-3 py-2 bg-slate-50 border-b rounded-t-lg flex items-center gap-2">
              <i class="fa-solid fa-link text-slate-500"></i>
              <span class="text-xs font-semibold text-slate-600">引用关系</span>
              <span class="text-[11px] text-slate-400">改名会自动同步这些引用；点击跳转</span>
            </div>
            <div class="p-3 grid grid-cols-2 gap-3 text-[11px]">
              <div>
                <div class="text-slate-500 mb-1">谁跳到我（{{ refsOf.in.length }}）</div>
                <div v-if="!refsOf.in.length" class="text-slate-300">入口或无人引用</div>
                <div v-else class="flex flex-wrap gap-1">
                  <button v-for="(r, i) in refsOf.in" :key="'in' + i" class="ivr-chip"
                          :class="r.self ? 'text-orange-600 border-orange-200 bg-orange-50' : ''"
                          @click="selectNodeByName(r.name)">
                    {{ r.label }}<i v-if="r.self" class="fa-solid fa-rotate-left ml-1"></i>
                  </button>
                </div>
              </div>
              <div>
                <div class="text-slate-500 mb-1">我跳向谁（{{ refsOf.out.length }}）</div>
                <div v-if="!refsOf.out.length" class="text-slate-300">终态（只放音 / 转接 / 挂断）</div>
                <div v-else class="flex flex-wrap gap-1">
                  <button v-for="(r, i) in refsOf.out" :key="'out' + i" class="ivr-chip"
                          :class="r.self ? 'text-orange-600 border-orange-200 bg-orange-50' : ''"
                          @click="r.target && selectNodeByName(r.target)">
                    <span class="text-slate-500">{{ r.label }} →</span>
                    <span class="font-mono ml-1" :class="r.self ? '' : 'text-blue-600'">{{ r.target || '（未填）' }}</span>
                  </button>
                </div>
              </div>
            </div>
          </div>
        </div>

        <!-- 校验提示：底部兜底（树/行/画布已就地标记），点击定位 -->
        <div v-if="issues.length" class="mt-2 max-w-[1000px] text-[11px] leading-4">
          <div class="flex items-center gap-2 text-slate-500">
            <i class="fa-solid fa-list-check"></i>
            <span>{{ errors.length }} 个错误 · {{ warns.length }} 条建议</span>
            <el-button link size="small" @click="showIssues = !showIssues">{{ showIssues ? '收起' : '展开' }}</el-button>
          </div>
          <div v-if="showIssues" class="mt-1 space-y-0.5 max-h-40 overflow-auto">
            <div v-for="(w, i) in issues" :key="i"
                 class="cursor-pointer hover:underline truncate"
                 :class="w.level === 'error' ? 'text-red-600' : 'text-amber-600'"
                 :title="w.msg"
                 @click="focusIssue(w)">
              <i class="fa-solid mr-1"
                 :class="w.level === 'error' ? 'fa-circle-xmark' : 'fa-circle-exclamation'"></i>{{ w.msg }}
            </div>
          </div>
        </div>
      </div>

      <!-- ===== 右：流程画布（常驻/可拖宽/可折叠） ===== -->
      <div class="shrink-0 relative" :style="{ width: flowOpen ? flowW + 'px' : '34px' }">
        <div v-if="flowOpen" class="absolute -left-1.5 top-0 bottom-0 w-3 cursor-col-resize z-10 group"
             title="拖动调整宽度" @mousedown="startResize">
          <div class="mx-auto h-full w-0.5 bg-slate-200 group-hover:bg-blue-400"></div>
        </div>
        <div v-if="flowOpen" class="border border-slate-200 rounded-lg bg-white flex flex-col overflow-hidden">
          <div class="px-2 py-1.5 bg-slate-50 border-b flex items-center gap-1 shrink-0">
            <i class="fa-solid fa-diagram-project text-indigo-500 text-[11px]"></i>
            <span class="text-xs font-semibold text-slate-600">流程</span>
            <span class="text-[10px] text-slate-400">点节点/连线定位</span>
            <div class="flex-1"></div>
            <el-button link size="small" title="收起流程面板" @click="flowOpen = false">
              <i class="fa-solid fa-angles-right"></i>
            </el-button>
          </div>
          <div class="min-h-0" style="height: 560px">
            <IvrFlow :nodes="nodes" :entry-node="entryNode" :selected-name="selectedName"
                     :by-node="byNode" @select="onGraphSelect" @pick="focusChoice" />
          </div>
        </div>
        <div v-else
             class="border border-slate-200 rounded-lg bg-white py-1 flex flex-col items-center gap-1 cursor-pointer hover:bg-slate-50"
             title="展开流程面板" @click="flowOpen = true">
          <i class="fa-solid fa-diagram-project text-indigo-500 text-[11px]"></i>
          <span class="text-[10px] text-slate-400" style="writing-mode: vertical-rl">流程</span>
        </div>
      </div>
    </div>
  </div>
</template>

<script setup>
// IVR 菜单树设计器（布局壳）：数据模型/校验/历史分别由 composable 与子组件承担。
// 三栏：菜单树（可收起） | 节点表单（限宽三列） | 流程画布（可拖宽/折叠，双向定位）。
import { computed, defineAsyncComponent, nextTick, ref, watch } from 'vue';
import { ElMessage, ElMessageBox } from 'element-plus';
import draggable from 'vuedraggable';
import { useEventListener, useRefHistory, useStorage } from '@vueuse/core';
import ChoiceRow from './ivr/ChoiceRow.vue';
import PromptField from './ivr/PromptField.vue';
import {
  DIGITS, FALLBACK_ACTS, MAX_NAME_LEN, MAX_PREFIX_LEN, MAX_URL_LEN,
  argHint, buildRows, buildTree, cleanNode, nodeLabel, nodePath, normalizeNode, normJson, parseIn, nid, refStats,
} from '@/composables/useIvrModel';
import { useIvrValidation } from '@/composables/useIvrValidation';

/* 画布（Vue Flow + dagre）体积最大，异步加载：首屏与其它页面不受影响 */
const IvrFlow = defineAsyncComponent(() => import('./ivr/IvrFlow.vue'));

const props = defineProps({
  modelValue: { type: [String, Array, Object], default: '' },
  entryNode:  { type: String, default: 'main' },
  /** 语音库：[{ value:'ivr/x.wav', label:'...', info:'8kHz · mono · 16bit' }] */
  prompts:    { type: Array, default: () => [] },
  /** 内联试听：父组件按 clip 拉取音频并播放，返回 Promise（播放结束/失败后 resolve） */
  previewClip: { type: Function, default: null },
  /** 上传 / 管理语音库（打开父组件的语音库抽屉） */
  uploadPrompt: { type: Function, default: null },
});
const emit = defineEmits(['update:modelValue', 'update:entryNode', 'request-save', 'selection']);

const nodes = ref([]);
const selectedId = ref('');
const collapsed = ref(new Set());
const treeQuery = ref('');
const treeBox = ref(null);
const formBox = ref(null);
const guideDismissed = ref(false);
const showIssues = ref(true);
const highlightKeys = ref(new Set());
const hlNode = ref('');
let _syncing = false;

/* 面板宽度/开合状态：员工日常偏好持久化，避免每台机器重新拖 */
const treeOpen = useStorage('nsbc.ivr.treeOpen', true);
const flowOpen = useStorage('nsbc.ivr.flowOpen', true);
const flowW = useStorage('nsbc.ivr.flowWidth', 380);

/* ===== 撤销 / 重做：useRefHistory 深监听节点数组，400ms 合并连续输入 =====
 * clone 显式走 JSON：节点是纯数据，且避免 structuredClone 处理响应式代理时抛错 */
const { undo, redo, canUndo, canRedo, pause, resume, clear } = useRefHistory(nodes, {
  deep: true,
  capacity: 40,
  throttle: 400,
  clone: (v) => JSON.parse(JSON.stringify(v)),
});

const cur = computed(() => nodes.value.find(n => n._id === selectedId.value) || null);
const selectedName = computed(() => (cur.value ? cur.value.name : ''));

const rows = computed(() => buildRows(nodes.value, props.entryNode, collapsed.value, treeQuery.value));
const curDepth = computed(() => {
  const r = buildRows(nodes.value, props.entryNode, new Set(), '')
    .find(x => x.node._id === selectedId.value);
  return r ? r.depth : 0;
});

function rowMatches(n) {
  const q = treeQuery.value.trim().toLowerCase();
  if (!q) return false;
  return (n.name || '').toLowerCase().includes(q) || (n.prompt || '').toLowerCase().includes(q);
}
const searchMatches = computed(() => nodes.value.filter(rowMatches).length);

/* 搜索过滤：rows 是 DFS 顺序，用栈维护祖先链，命中节点连同祖先一起保留 */
const visibleRows = computed(() => {
  if (!treeQuery.value.trim()) return rows.value;
  const keep = new Set();
  const stack = [];
  for (const r of rows.value) {
    while (stack.length && stack[stack.length - 1].depth >= r.depth) stack.pop();
    if (rowMatches(r.node)) {
      keep.add(r.node._id);
      for (const a of stack) keep.add(a.node._id);
    }
    stack.push(r);
  }
  return rows.value.filter(r => keep.has(r.node._id));
});

const showGuide = computed(() => {
  if (nodes.value.length !== 1) return false;
  const n = nodes.value[0];
  return n.name === 'main' && !n.prompt && n.choices.length <= 1;
});

const stats = computed(() => refStats(nodes.value));

/* 语音库是否真的加载过：没加载时下拉只有内置兜底项，不能据此判定“文件不存在” */
const promptLibraryReady = computed(() => (props.prompts || []).length > 0);

/* ===== 共享校验源：issues 扁平列表 + byNode 聚合（树/行/画布共用） ===== */
const { issues, byNode, errors, warns, promptList, nodeErrCount, nodeWarnCount, nodeIssues, keyIssueOf } =
  useIvrValidation({
    nodes,
    entryNode: computed(() => props.entryNode),
    prompts: computed(() => props.prompts),
  });

function errTip(list) {
  return list.filter(i => i.level === 'error').map(i => i.msg).join('\n');
}
function warnTip(name) {
  return nodeIssues(name).filter(i => i.level === 'warn').map(i => i.msg).join('\n');
}
/* 按键行内联反馈：当前选中节点上某个按键的第一条错误/警告 */
function keyErrMsg(key) {
  const it = keyIssueOf(selectedName.value, key);
  return it && it.level === 'error' ? it.msg : '';
}
function keyWarnMsg(key) {
  const it = keyIssueOf(selectedName.value, key);
  return it && it.level === 'warn' ? it.msg : '';
}

const collectNodes = computed(() => nodes.value.filter(n => n.kind === 1));

/* 收号结束后实际播放的提示音（各完成方式独立配置，空则回落公共提示音） */
const previewFinishPrompt = computed(() => {
  const n = cur.value;
  if (!n) return '';
  if (n.collect_finish === 2) return n.collect_hangup_prompt || n.collect_prompt || '';
  if (n.collect_finish === 1 || n.collect_finish === 3) return n.collect_http_prompt || n.collect_prompt || '';
  return n.collect_prompt || '';
});

/* 收号“结束前提示音”字段随完成方式切换，避免 4 个近义字段同时出现 */
const collectPromptKey = computed(() => {
  const n = cur.value;
  if (!n) return 'collect_prompt';
  if (n.collect_finish === 2) return 'collect_hangup_prompt';
  if (n.collect_finish === 1 || n.collect_finish === 3) return 'collect_http_prompt';
  return 'collect_prompt';
});
const collectPromptLabel = computed(() => {
  const n = cur.value;
  if (!n) return '提示音';
  if (n.collect_finish === 2) return '挂断前放音（可空）';
  if (n.collect_finish === 1) return 'HTTP 查询前放音（随后转接，可空）';
  if (n.collect_finish === 3) return 'HTTP 查询前放音（随后进入菜单，可空）';
  return '转接前放音（可空）';
});

/* 兜底两卡片：直接绑定节点里的对象，el-select / el-input 改动即生效 */
const fallbacks = computed(() => {
  const n = cur.value;
  if (!n) return [];
  return [
    { key: 'timeout', label: '无输入超时', target: n.timeout_action },
    { key: 'invalid', label: '无效按键', target: n.invalid_action },
  ];
});

/* ===== 序列化同步 ===== */
function syncFrom() {
  // 回环保护：父组件把刚 emit 出去的 JSON 原样传回来时，不要重建节点数组，
  // 否则每次输入都会重新生成 _id → 选中节点跳回第一个、拖拽也会被打断。
  const incoming = parseIn(props.modelValue);
  if (nodes.value.length && normJson(incoming) === normJson(nodes.value)) return;
  _syncing = true;
  pause();
  nodes.value = incoming.length ? incoming.map(normalizeNode) : [normalizeNode({ name: 'main' })];
  if (!nodes.value.some(n => n._id === selectedId.value)) selectedId.value = nodes.value[0]._id;
  resume();
  clear();
  nextTick(() => clear());   // 丢弃 resume 之后可能补记的一条同态快照
  _syncing = false;
}

function syncTo() {
  if (_syncing) return;
  const json = normJson(nodes.value);
  if (json !== normJson(parseIn(props.modelValue))) emit('update:modelValue', json);
}

watch(() => props.modelValue, syncFrom);
watch(nodes, syncTo, { deep: true });
syncFrom();

/* 选中节点变化 → 清高亮（画布点连线引发的高亮除外）+ 树内滚动可见 */
watch(selectedId, (id) => {
  const n = nodes.value.find(x => x._id === id);
  if (!n || n.name !== hlNode.value) highlightKeys.value = new Set();
  if (!id) return;
  nextTick(() => {
    const el = treeBox.value && treeBox.value.querySelector(`[data-nid="${id}"]`);
    if (el) el.scrollIntoView({ block: 'nearest' });
  });
});

const selectionInfo = computed(() => ({
  name: cur.value ? cur.value.name : '',
  path: cur.value ? nodePath(nodes.value, cur.value.name) : [],
}));
watch(() => JSON.stringify(selectionInfo.value), () => emit('selection', selectionInfo.value), { immediate: true });

/* ===== 树操作 ===== */
function isCollapsed(n) { return collapsed.value.has(n.name); }
function toggle(n) {
  const s = new Set(collapsed.value);
  if (s.has(n.name)) s.delete(n.name); else s.add(n.name);
  collapsed.value = s;
}
function toggleAll(v) {
  collapsed.value = v ? new Set(nodes.value.map(n => n.name).filter(Boolean)) : new Set();
}

function selectNodeByName(name) {
  const n = nodes.value.find(x => x.name === name);
  if (!n) return;
  selectedId.value = n._id;
  // 展开所有上级，保证目标节点在树上可见
  const s = new Set(collapsed.value);
  let p = n.parent, guard = 0;
  while (p && guard++ < 64) {
    s.delete(p);
    const pn = nodes.value.find(x => x.name === p);
    p = pn ? pn.parent : '';
  }
  collapsed.value = s;
}

/* 画布点节点：选中并把表单滚回视口（否则滚到底看图再点等于没反应） */
function onGraphSelect(name) {
  selectNodeByName(name);
  nextTick(() => formBox.value && formBox.value.scrollIntoView({ behavior: 'smooth', block: 'start' }));
}

/* 画布点连线：选中源节点 + 高亮对应按键行 + 滚动到该行 */
function focusChoice(p) {
  if (!p || !p.from) return;
  selectNodeByName(p.from);
  hlNode.value = p.from;
  highlightKeys.value = new Set(p.keys || []);
  nextTick(() => {
    const row = formBox.value && formBox.value.querySelector('.is-hl');
    if (row) row.scrollIntoView({ behavior: 'smooth', block: 'center' });
    else if (formBox.value) formBox.value.scrollIntoView({ behavior: 'smooth', block: 'start' });
  });
  setTimeout(() => { highlightKeys.value = new Set(); }, 3200);
}

function makeEntry(n) {
  if (!n.name) return;
  n.parent = '';          // 入口节点即根节点
  emit('update:entryNode', n.name);
  ElMessage.success(`入口节点已设为 ${n.name}`);
}

function addChild(parent) {
  const base = (parent && parent.name) ? parent.name : 'menu';
  const taken = new Set(nodes.value.map(n => n.name));
  let i = 1;
  let name = `${base}_${i}`;
  while (taken.has(name)) name = `${base}_${++i}`;
  const n = normalizeNode({ name, parent: parent ? parent.name : '', prompt: '' });
  nodes.value.push(n);
  selectedId.value = n._id;
  if (parent) {
    const s = new Set(collapsed.value);
    s.delete(parent.name);
    collapsed.value = s;
  }
}

/* 复制子树：克隆当前节点及全部后代，名字加唯一后缀；
 * 子树内部引用（parent / 按键跳转 / HTTP 后进菜单 / 失败跳转）重映射到新名字，
 * 指向子树外的引用保持不变。Ctrl+D 同效。 */
function duplicateNode() {
  const root = cur.value;
  if (!root) return;
  const { childrenOf } = buildTree(nodes.value);
  const subtree = [];
  const seen = new Set();
  const walk = (n) => {
    if (!n || seen.has(n._id)) return;
    seen.add(n._id);
    subtree.push(n);
    (childrenOf.get(n.name) || []).forEach(walk);
  };
  walk(root);

  const taken = new Set(nodes.value.map(n => n.name));
  const byId = new Map();    // _id → 新名字（含未命名节点）
  const byName = new Map();  // 旧名字 → 新名字（引用重映射用）
  for (const n of subtree) {
    const base = (n.name || 'node') + '_copy';
    let name = base, i = 1;
    while (taken.has(name)) name = `${base}${++i}`;
    taken.add(name);
    byId.set(n._id, name);
    if (n.name) byName.set(n.name, name);
  }

  const clones = subtree.map(n => {
    const c = normalizeNode(cleanNode(n));
    c.name = byId.get(n._id);
    if (n === root) c.parent = root.parent || '';
    else if (byName.has(c.parent)) c.parent = byName.get(c.parent);
    for (const ch of c.choices) {
      if ((ch.act === 'submenu' || ch.act === 'collect') && byName.has(ch.arg))
        ch.arg = byName.get(ch.arg);
    }
    if (byName.has(c.collect_next_node)) c.collect_next_node = byName.get(c.collect_next_node);
    if (byName.has(c.collect_fail_goto)) c.collect_fail_goto = byName.get(c.collect_fail_goto);
    for (const a of [c.timeout_action, c.invalid_action]) {
      if (a.act === 'submenu' && byName.has(a.arg)) a.arg = byName.get(a.arg);
    }
    return c;
  });
  nodes.value.push(...clones);
  selectedId.value = clones[0]._id;
  if (root.parent) {
    const s = new Set(collapsed.value);
    s.delete(root.parent);
    collapsed.value = s;
  }
  ElMessage.success(`已复制子树（${clones.length} 个节点，内部跳转已重映射）`);
}

/* ===== 改名级联 =====
 * 节点名是唯一业务主键（入口 / parent / 子菜单跳转 / 收号失败跳转 / HTTP 后进菜单
 * 全都按名字引用）。改名时必须同步改所有引用，否则配置静默断链。 */
const renameFrom = ref('');

function onNameFocus() {
  renameFrom.value = cur.value ? cur.value.name : '';
}

function cascadeRename(from, to) {
  for (const n of nodes.value) {
    if (n.name === from) n.name = to;
    if (n.parent === from) n.parent = to;
    if (n.collect_next_node === from) n.collect_next_node = to;
    if (n.collect_fail_goto === from) n.collect_fail_goto = to;
    for (const c of n.choices || []) {
      if ((c.act === 'submenu' || c.act === 'collect') && c.arg === from) c.arg = to;
    }
  }
  if (props.entryNode === from) emit('update:entryNode', to);
  if (collapsed.value.has(from)) {
    const s = new Set(collapsed.value);
    s.delete(from);
    s.add(to);
    collapsed.value = s;
  }
}

function onNameChange() {
  const n = cur.value;
  if (!n) return;
  const from = renameFrom.value;
  const to = (n.name || '').trim();
  if (!from || from === to) { n.name = to; renameFrom.value = to; return; }
  if (!to) {
    n.name = from;
    renameFrom.value = from;
    ElMessage.warning('节点名不能为空（其他节点/入口靠名字跳转）');
    return;
  }
  if (nodes.value.some(x => x !== n && x.name === to)) {
    n.name = from;
    renameFrom.value = from;
    ElMessage.warning(`节点名 "${to}" 已存在，已还原`);
    return;
  }
  cascadeRename(from, to);
  renameFrom.value = to;
}

/* 删除节点：先列出引用方并确认，再清空所有指向它的引用（子菜单挂到上层）。 */
let removing = false;   // 确认弹窗期间防止 Delete 键重复触发
async function removeNode() {
  if (removing || !cur.value || nodes.value.length <= 1) return;
  const victim = cur.value;
  const refs = [];
  for (const n of nodes.value) {
    if (n === victim) continue;
    if (victim.name && n.parent === victim.name) refs.push(`${n.name}（上级菜单）`);
    for (const c of n.choices || []) {
      if (victim.name && (c.act === 'submenu' || c.act === 'collect') && c.arg === victim.name)
        refs.push(`${n.name} 按键 ${c.key}`);
    }
    if (victim.name && n.collect_next_node === victim.name) refs.push(`${n.name}（HTTP 后进菜单）`);
    if (victim.name && n.collect_fail_goto === victim.name) refs.push(`${n.name}（转接失败跳转）`);
  }
  if (refs.length) {
    const sample = refs.slice(0, 8).join('、') + (refs.length > 8 ? ' 等' : '');
    removing = true;
    try {
      await ElMessageBox.confirm(
        `节点 "${victim.name}" 被 ${refs.length} 处引用：${sample}。删除后这些引用会被清空。`,
        '删除节点', { type: 'warning', confirmButtonText: '删除并清理引用', cancelButtonText: '取消' });
    } catch (e) { return; }
    finally { removing = false; }
  }
  const { childrenOf } = buildTree(nodes.value);
  const up = victim.parent || '';
  (childrenOf.get(victim.name) || []).forEach(k => { k.parent = up; });  // 子节点上提一层
  for (const n of nodes.value) {
    if (n === victim) continue;
    if (victim.name && n.parent === victim.name) n.parent = up;
    for (const c of n.choices || []) {
      if (victim.name && (c.act === 'submenu' || c.act === 'collect') && c.arg === victim.name)
        c.arg = '';
    }
    if (victim.name && n.collect_next_node === victim.name) n.collect_next_node = '';
    if (victim.name && n.collect_fail_goto === victim.name) n.collect_fail_goto = '';
  }
  nodes.value = nodes.value.filter(n => n._id !== victim._id);
  if (props.entryNode === victim.name && nodes.value[0]) emit('update:entryNode', nodes.value[0].name);
  selectedId.value = nodes.value[0]?._id || '';
  if (refs.length) ElMessage.success(`已删除节点并清理 ${refs.length} 处引用`);
}

function siblingsOf(n) {
  const { childrenOf, roots } = buildTree(nodes.value);
  if (roots.includes(n)) return roots;
  for (const arr of childrenOf.values()) if (arr.includes(n)) return arr;
  return [n];
}

function moveSibling(n, dir) {
  const sib = siblingsOf(n);
  const i = sib.indexOf(n);
  const j = i + dir;
  if (i < 0 || j < 0 || j >= sib.length) return;
  const a = nodes.value.indexOf(n);
  const b = nodes.value.indexOf(sib[j]);
  if (a < 0 || b < 0) return;
  const tmp = nodes.value[a];
  nodes.value[a] = nodes.value[b];
  nodes.value[b] = tmp;
}

function moveChoice(index, dir) {
  const list = cur.value && cur.value.choices;
  if (!list) return;
  const j = index + dir;
  if (j < 0 || j >= list.length) return;
  const [x] = list.splice(index, 1);
  list.splice(j, 0, x);
}

const parentOptions = computed(() => {
  const opts = [{ value: '', label: '（根 / 一级菜单）' }];
  if (!cur.value || !cur.value.name) return opts;
  const { childrenOf } = buildTree(nodes.value);
  const banned = new Set([cur.value.name]);
  const walk = (name) => {
    for (const c of (childrenOf.get(name) || [])) {
      if (!banned.has(c.name)) { banned.add(c.name); walk(c.name); }
    }
  };
  walk(cur.value.name);
  nodes.value.forEach(n => {
    if (n.name && !banned.has(n.name)) opts.push({ value: n.name, label: n.name });
  });
  return opts;
});

function addChoice(node) {
  if (!node) return;
  const used = new Set(node.choices.map(c => c.key));
  const key = DIGITS.find(k => !used.has(k)) || '1';
  node.choices.push({ _cid: nid('c'), key, act: 'transfer', arg: '' });
}

// 切换动作类型时清掉不适用的旧参数，避免 submenu 里残留分机号
function onActChange(o) {
  if (o.act === 'hangup') o.arg = '';
  else if ((o.act === 'play') && o.arg && !o.arg.includes('.wav')) o.arg = '';
  else if (o.act === 'submenu' && o.arg && !nodes.value.some(n => n.name === o.arg)) o.arg = '';
  else if ((o.act === 'transfer' || o.act === 'voicemail') &&
           o.arg && nodes.value.some(n => n.name === o.arg))
    o.arg = '';   /* 从子菜单/收号切回来时，别把节点名当成分机号 */
  else if (o.act === 'collect') {
    /* 选“收号转接”后必须指向一个 collect 节点：没有就自动建一个 */
    const ok = nodes.value.some(n => n.name === o.arg && n.kind === 1);
    if (!ok) o.arg = ensureCollectNode();
  }
}

/* 按键选“收号转接”时自动生成一个收号节点（挂在当前节点下），
 * 复用已存在的节点可避免重复创建。参数可在节点详情里继续改。 */
function ensureCollectNode() {
  const host = cur.value && cur.value.kind !== 1 ? cur.value : null;
  const taken = new Set(nodes.value.map(n => n.name));
  const base = (host && host.name ? host.name : 'menu') + '_ext';
  let name = base, i = 1;
  while (taken.has(name)) name = `${base}${++i}`;
  const n = normalizeNode({
    name,
    type: 'collect',
    parent: host ? host.name : '',
    prompt: '',                 /* 留空 → 界面会提示上传“请输入分机号”提示音 */
    collect_min_digits: 2,
    collect_max_digits: 4,
    collect_terminator: '#',
    collect_prefix: '',
  });
  nodes.value.push(n);
  if (host) {
    const s = new Set(collapsed.value);
    s.delete(host.name);
    collapsed.value = s;
  }
  return name;
}

/* ===== 按键模板：一键补齐常用按键，减少手工逐行配置 ===== */
const keyTpl = ref('');

function pushChoice(node, key, act, arg) {
  const exist = node.choices.find(c => c.key === key);
  if (exist) { exist.act = act; exist.arg = arg; return; }
  node.choices.push({ _cid: nid('c'), key, act, arg });
}

function applyKeyTemplate(kind) {
  const n = cur.value;
  keyTpl.value = '';
  if (!n || n.kind === 1 || !kind) return;
  if (kind === 'digits') {
    for (let d = 0; d <= 9; ++d) {
      if (!n.choices.some(c => c.key === String(d)))
        n.choices.push({ _cid: nid('c'), key: String(d), act: 'transfer', arg: '' });
    }
  } else if (kind === 'starhash') {
    pushChoice(n, '*', 'hangup', '');
    pushChoice(n, '#', 'hangup', '');
  } else if (kind === 'star_back') {
    if (!n.parent) { ElMessage.warning('当前节点没有上级菜单，无法生成“* 返回上级”'); return; }
    pushChoice(n, '*', 'submenu', n.parent);
  } else if (kind === 'zero_operator') {
    pushChoice(n, '0', 'transfer', '');
  }
}

/* ===== 兜底预设：一键设置"无输入超时 + 无效按键"的兜底动作 =====
 * 注：不提供"回上级"——运行期 ivr_exec_action 尚不支持 submenu 终态动作；
 * 常见的"* 返回上级"用按键模板 star_back 覆盖。 */
const fallbackTpl = ref('');

function applyFallbackPreset(kind) {
  const n = cur.value;
  fallbackTpl.value = '';
  if (!n || !kind) return;
  let act = null, tip = '已应用兜底预设（无输入超时 + 无效按键）';
  if (kind === 'hangup') {
    act = { act: 'hangup', arg: '' };
  } else if (kind === 'operator') {
    act = { act: 'transfer', arg: '' };
    tip = '已设为转人工：请在兜底处理里填写转接号码';
  } else if (kind === 'replay') {
    if (!n.prompt) { ElMessage.warning('当前节点未设置提示音，无法重播'); return; }
    act = { act: 'play', arg: n.prompt };
    tip = '已设为重播提示音后挂断（重试次数用尽后执行）';
  }
  if (!act) return;
  n.timeout_action = { ...act };
  n.invalid_action = { ...act };
  ElMessage.success(tip);
}

/* 引用关系：谁引用当前节点 / 当前节点指向谁（含 HTTP 后进菜单、失败跳转） */
const refsOf = computed(() => {
  const n = cur.value;
  if (!n || !n.name) return { in: [], out: [] };
  const inRefs = [];
  for (const x of nodes.value) {
    if (x === n) continue;
    if (x.parent === n.name) inRefs.push({ label: `${x.name} · 上级菜单`, name: x.name });
    for (const c of x.choices || []) {
      if ((c.act === 'submenu' || c.act === 'collect') && c.arg === n.name)
        inRefs.push({ label: `${x.name} · 按键 ${c.key}`, name: x.name });
    }
    if (x.collect_next_node === n.name) inRefs.push({ label: `${x.name} · HTTP 后进菜单`, name: x.name });
    if (x.collect_fail_goto === n.name) inRefs.push({ label: `${x.name} · 转接失败`, name: x.name });
  }
  /* 自环：本节点自己的按键指回自己 */
  for (const c of n.choices || []) {
    if ((c.act === 'submenu' || c.act === 'collect') && c.arg === n.name)
      inRefs.push({ label: `本节点 · 按键 ${c.key}`, name: n.name, self: true });
  }
  const out = [];
  for (const c of n.choices || []) {
    if (c.act === 'submenu' || c.act === 'collect')
      out.push({ label: `按键 ${c.key}`, target: c.arg, self: c.arg === n.name });
  }
  if (n.kind === 1) {
    if (n.collect_next_node) out.push({ label: 'HTTP 后进菜单', target: n.collect_next_node });
    if (n.collect_fail_goto) out.push({ label: '转接失败跳转', target: n.collect_fail_goto });
  }
  return { in: inRefs, out };
});

function focusIssue(issue) {
  if (!issue || !issue.name) return;
  if (nodes.value.some(n => n.name === issue.name)) selectNodeByName(issue.name);
}

function validate() {
  return { errors: errors.value, warnings: warns.value };
}

function openPromptLibrary() {
  if (typeof props.uploadPrompt === 'function') props.uploadPrompt();
  else ElMessage.info('语音库入口未注入');
}

/* 快捷键：Ctrl+Z / Ctrl+Shift+Z / Ctrl+S / Ctrl+D 复制子树 / Delete 删除节点；
 * 输入框内保留原生文本撤销，不拦截 Delete */
function onKeydown(e) {
  const t = e.target;
  const typing = t && (t.tagName === 'INPUT' || t.tagName === 'TEXTAREA' || t.isContentEditable);
  const k = (e.key || '').toLowerCase();
  if (e.ctrlKey || e.metaKey) {
    if (k === 's') { e.preventDefault(); emit('request-save'); return; }
    if (k === 'd') { if (!typing) { e.preventDefault(); duplicateNode(); } return; }
    if (k === 'z' && !e.shiftKey) {
      if (!typing) { e.preventDefault(); undo(); }
    } else if ((k === 'z' && e.shiftKey) || k === 'y') {
      if (!typing) { e.preventDefault(); redo(); }
    }
    return;
  }
  if (k === 'delete' && !typing) { e.preventDefault(); removeNode(); }
}

useEventListener(window, 'keydown', onKeydown);

defineExpose({ validate, focusIssue, undo, redo, canUndo, canRedo });

/* 流程面板拖宽 */
function startResize(e) {
  e.preventDefault();
  const startX = e.clientX;
  const startW = Number(flowW.value) || 380;
  const move = (ev) => {
    flowW.value = Math.min(720, Math.max(260, startW - (ev.clientX - startX)));
  };
  const up = () => {
    window.removeEventListener('mousemove', move);
    window.removeEventListener('mouseup', up);
    document.body.style.cursor = '';
    document.body.style.userSelect = '';
  };
  document.body.style.cursor = 'col-resize';
  document.body.style.userSelect = 'none';
  window.addEventListener('mousemove', move);
  window.addEventListener('mouseup', up);
}
</script>

<style scoped>
.ivr-tree-row {
  display: flex; align-items: center; gap: 3px;
  padding: 3px 6px 3px 4px; border-radius: 4px; cursor: pointer;
  transition: background .12s;
}
.ivr-tree-row:hover { background: #f8fafc; }
.ivr-tree-row.is-match { background: #fefce8; }
.ivr-tree-row.is-active { background: #eff6ff; box-shadow: 0 0 0 1px #bfdbfe inset; }
.ivr-row-actions {
  display: none; align-items: center; gap: 5px;
  color: #94a3b8; font-size: 10px;
}
.ivr-row-actions i:hover { color: #2563eb; }
.ivr-tree-row:hover .ivr-row-actions { display: inline-flex; }
.choice-handle { cursor: grab; }
.choice-handle:active { cursor: grabbing; }
.ivr-ghost { opacity: .45; background: #dbeafe !important; }
.is-hl { outline: 2px solid #93c5fd; outline-offset: -2px; border-radius: 6px; }
.ivr-chip {
  display: inline-flex; align-items: center; max-width: 100%;
  padding: 1px 6px; border: 1px solid #e2e8f0; border-radius: 999px;
  background: #f8fafc; color: #475569; font-size: 11px;
  cursor: pointer; transition: background .12s, border-color .12s;
  overflow: hidden; text-overflow: ellipsis; white-space: nowrap;
}
.ivr-chip:hover { background: #eff6ff; border-color: #bfdbfe; }
</style>
