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
      ① 在右侧给 main 设置<b>提示音</b>（欢迎语，可在页面「语音库」上传）；
      ② 在「按键应答」里加按键，如 <b>1 → 子菜单</b>、<b>0 → 转分机 1000</b>；
      ③ 点节点上的 <i class="fa-solid fa-plus"></i> 挂子菜单逐层扩展，完成后<b>保存 → 应用到核心</b>。
    </div>

    <div class="flex gap-3 items-stretch">
      <!-- ===== 左：菜单树（根节点 = 入口节点，逐层挂子菜单） ===== -->
      <div class="w-64 shrink-0">
        <div class="flex items-center justify-between mb-1">
          <span class="text-xs font-semibold text-slate-600">菜单树 {{ nodes.length }}</span>
          <div class="flex items-center gap-1">
            <el-button link size="small" title="全部折叠" @click="toggleAll(true)">
              <i class="fa-solid fa-compress"></i>
            </el-button>
            <el-button link size="small" title="全部展开" @click="toggleAll(false)">
              <i class="fa-solid fa-expand"></i>
            </el-button>
            <el-button link size="small" :disabled="history.length < 2" title="撤销 (Ctrl+Z)" @click="undo">
              <i class="fa-solid fa-rotate-left"></i>
            </el-button>
            <el-button link size="small" :disabled="!redoStack.length" title="重做 (Ctrl+Shift+Z)" @click="redo">
              <i class="fa-solid fa-rotate-right"></i>
            </el-button>
            <el-button link type="primary" size="small" @click="addChild(null)">+ 一级菜单</el-button>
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
            <el-tag v-if="row.node.kind === 1" size="small" type="warning" effect="plain">收号</el-tag>
            <span class="text-[10px] text-slate-400 shrink-0">
              {{ row.node.kind === 1 ? '分机' : row.node.choices.length + ' 键' }}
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
        <div class="text-[11px] text-slate-400 mt-2 leading-4">
          <i class="fa-solid fa-star text-amber-400 mr-1"></i>星标 = <b>入口节点（根）</b>，当前：<b>{{ entryNode || 'main' }}</b><br>
          在节点上点 <i class="fa-solid fa-plus"></i> 逐层挂接子菜单，层级不限（建议 ≤ 5 层）。<br>
          快捷键：Ctrl+Z 撤销 · Ctrl+Shift+Z 重做 · Ctrl+D 复制子树 · Delete 删除节点 · Ctrl+S 保存
        </div>
      </div>

      <!-- ===== 右：选中节点详情 ===== -->
      <div class="flex-1 min-w-0">
        <div v-if="!cur" class="text-sm text-slate-400 border border-dashed rounded p-6 text-center">
          选择左侧节点开始配置
        </div>
        <div v-else class="space-y-2">
          <!-- 基本信息 -->
          <div class="border border-slate-200 rounded-lg bg-white">
            <div class="px-3 py-2 bg-slate-50 border-b flex items-center gap-2 rounded-t-lg">
              <i class="fa-solid fa-branch text-blue-600"></i>
              <span class="text-xs font-semibold text-slate-600">
                节点设置 · 第 {{ curDepth + 1 }} 层
              </span>
              <span v-if="entryNode === cur.name" class="text-[11px] bg-amber-100 text-amber-700 px-1.5 rounded">根 / 入口</span>
              <div class="flex-1"></div>
              <el-button link size="small" @click="addChild(cur)">+ 子菜单</el-button>
              <el-button link size="small" title="复制当前节点及其子树 (Ctrl+D)" @click="duplicateNode">复制子树</el-button>
              <el-button link type="danger" size="small" :disabled="nodes.length <= 1" @click="removeNode">删除</el-button>
            </div>
            <div class="p-3 grid grid-cols-2 gap-3">
              <label class="block">
                <span class="text-xs text-slate-500">节点名（子菜单跳转以此为准）</span>
                <el-input v-model="cur.name" size="small" placeholder="main / sales / support" class="font-mono"
                          :maxlength="MAX_NAME_LEN" @focus="onNameFocus" @change="onNameChange"></el-input>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">上级菜单（树结构，仅影响编排展示）</span>
                <el-select v-model="cur.parent" size="small" style="width:100%"
                           :disabled="entryNode === cur.name">
                  <el-option v-for="o in parentOptions" :key="o.value" :value="o.value" :label="o.label"></el-option>
                </el-select>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">节点类型</span>
                <el-select v-model="cur.kind" size="small" style="width:100%">
                  <el-option :value="0" label="按键菜单（按 1/2/3 选择）"></el-option>
                  <el-option :value="1" label="收号转接（请输入分机号）"></el-option>
                </el-select>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">提示音</span>
                <div class="flex items-center gap-1">
                  <el-select v-model="cur.prompt" size="small" filterable allow-create default-first-option
                             placeholder="选择或输入 prompts/ivr/ 下的文件名" class="flex-1 min-w-0">
                    <el-option value="" label="（无提示音）"></el-option>
                    <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                  </el-select>
                  <i class="fa-solid fa-play text-[11px] cursor-pointer"
                     :class="cur.prompt ? 'text-blue-500 hover:text-blue-700' : 'text-slate-300'"
                     title="试听" @click="tryPreview(cur.prompt)"></i>
                </div>
                <div v-if="curPromptMissing" class="text-[11px] text-red-500 mt-0.5">
                  <i class="fa-solid fa-circle-exclamation mr-1"></i>语音库中没有此文件（未上传或路径写错）
                </div>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">首次等待（秒）</span>
                <el-input-number v-model="cur.initial_timeout_s" :min="1" :max="120" :controls="false" size="small" style="width:100%"></el-input-number>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">{{ cur.kind === 1 ? '位间等待（秒，停顿即完成输入）' : '按键间隔（秒）' }}</span>
                <el-input-number v-model="cur.interdigit_timeout_s" :min="1" :max="60" :controls="false" size="small" style="width:100%"></el-input-number>
              </label>
              <label class="block">
                <span class="text-xs text-slate-500">最大重试次数</span>
                <el-input-number v-model="cur.max_retries" :min="1" :max="10" :controls="false" size="small" style="width:100%"></el-input-number>
              </label>
              <div class="text-[11px] text-slate-400 self-end leading-4">
                提示音相对路径按 <code class="bg-slate-100 px-1 rounded">prompts/</code> 解析：<code class="bg-slate-100 px-1 rounded">ivr/welcome.wav</code> → <code class="bg-slate-100 px-1 rounded">prompts/ivr/</code> 下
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
              <span class="text-[10px] text-slate-400">可在上级菜单“按键应答 → 收号转接”进入本节点</span>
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
                  <el-option :value="3" label="HTTP 查询后进入菜单（放音并收键）"></el-option>
                </el-select>
              </label>
              <label v-if="cur.collect_finish === 2" class="block">
                <span class="text-xs text-slate-500">挂断前放音（可空）</span>
                <div class="flex items-center gap-1">
                  <el-select v-model="cur.collect_hangup_prompt" size="small" filterable allow-create
                             default-first-option placeholder="如 ivr/bye.wav" class="flex-1 min-w-0">
                    <el-option value="" label="（不放音）"></el-option>
                    <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                  </el-select>
                  <i class="fa-solid fa-play text-[11px] cursor-pointer"
                     :class="cur.collect_hangup_prompt ? 'text-blue-500 hover:text-blue-700' : 'text-slate-300'"
                     title="试听" @click="tryPreview(cur.collect_hangup_prompt)"></i>
                </div>
              </label>
              <label v-else-if="cur.collect_finish === 1 || cur.collect_finish === 3" class="block">
                <span class="text-xs text-slate-500">
                  {{ cur.collect_finish === 1 ? 'HTTP 查询前放音（随后转接，可空）' : 'HTTP 查询前放音（随后进入菜单，可空）' }}
                </span>
                <div class="flex items-center gap-1">
                  <el-select v-model="cur.collect_http_prompt" size="small" filterable allow-create
                             default-first-option placeholder="如 ivr/looking_up.wav" class="flex-1 min-w-0">
                    <el-option value="" label="（不放音）"></el-option>
                    <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                  </el-select>
                  <i class="fa-solid fa-play text-[11px] cursor-pointer"
                     :class="cur.collect_http_prompt ? 'text-blue-500 hover:text-blue-700' : 'text-slate-300'"
                     title="试听" @click="tryPreview(cur.collect_http_prompt)"></i>
                </div>
              </label>
              <label v-else class="block">
                <span class="text-xs text-slate-500">转接前放音（可空）</span>
                <div class="flex items-center gap-1">
                  <el-select v-model="cur.collect_prompt" size="small" filterable allow-create
                             default-first-option placeholder="如 ivr/connecting.wav" class="flex-1 min-w-0">
                    <el-option value="" label="（不放音）"></el-option>
                    <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                  </el-select>
                  <i class="fa-solid fa-play text-[11px] cursor-pointer"
                     :class="cur.collect_prompt ? 'text-blue-500 hover:text-blue-700' : 'text-slate-300'"
                     title="试听" @click="tryPreview(cur.collect_prompt)"></i>
                </div>
              </label>
              <label v-if="cur.collect_finish !== 0" class="block col-span-2">
                <span class="text-xs text-slate-500">
                  HTTP 地址（支持 http:// 与 https://，<code class="bg-slate-100 px-1 rounded">{digits}</code> 会替换成用户输入的号码）
                </span>
                <el-input v-model="cur.collect_http_url" size="small" class="font-mono"
                          :maxlength="MAX_URL_LEN"
                          placeholder="https://ivr.example.com:8443/lookup?ext={digits}"></el-input>
                <el-checkbox v-model="cur.collect_http_insecure" :true-label="1" :false-label="0"
                             class="mt-1">
                  <span class="text-[11px] text-slate-500">忽略证书校验（自签证书 / 内网 HTTPS 才需要）</span>
                </el-checkbox>
              </label>
              <label v-if="cur.collect_finish === 0 || cur.collect_finish === 1" class="block col-span-2">
                <el-checkbox v-model="cur.collect_ringback" :true-label="1" :false-label="0">
                  <span class="text-[11px] text-slate-500">转接时给主叫放内置回铃音（B 腿接通自动停）</span>
                </el-checkbox>
              </label>
              <label v-if="cur.collect_finish === 3" class="block">
                <span class="text-xs text-slate-500">查询后进入的节点（放音并继续收键）</span>
                <el-select v-model="cur.collect_next_node" size="small" filterable style="width:100%">
                  <el-option value="" label="（未选择，将降级为查询后挂断）"></el-option>
                  <el-option v-for="n in nodes" :key="n._id" :value="n.name"
                             :label="nodeLabel(n)" :disabled="n._id === cur._id"></el-option>
                </el-select>
              </label>
              <label v-if="cur.collect_finish === 0 || cur.collect_finish === 1" class="block">
                <span class="text-xs text-slate-500">转接失败提示音（可空）</span>
                <div class="flex items-center gap-1">
                  <el-select v-model="cur.collect_fail_prompt" size="small" filterable allow-create
                             default-first-option placeholder="如 ivr/transfer_fail.wav" class="flex-1 min-w-0">
                    <el-option value="" label="（不放音）"></el-option>
                    <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                  </el-select>
                  <i class="fa-solid fa-play text-[11px] cursor-pointer"
                     :class="cur.collect_fail_prompt ? 'text-blue-500 hover:text-blue-700' : 'text-slate-300'"
                     title="试听" @click="tryPreview(cur.collect_fail_prompt)"></i>
                </div>
              </label>
              <label v-if="cur.collect_finish === 0 || cur.collect_finish === 1" class="block">
                <span class="text-xs text-slate-500">转接失败后</span>
                <el-select v-model="cur.collect_fail_goto" size="small" filterable style="width:100%">
                  <el-option value="" label="挂断"></el-option>
                  <el-option v-for="n in nodes" :key="n._id" :value="n.name"
                             :label="'返回节点 ' + n.name" :disabled="n._id === cur._id"></el-option>
                </el-select>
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
                  查询完成后进入节点
                  <b class="font-mono text-blue-600">{{ cur.collect_next_node || '（未选择）' }}</b>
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
                  转接{{ cur.collect_ringback ? '时主叫听内置回铃音' : '不放回铃音' }}。<br>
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
            <div class="p-3">
              <div v-if="!cur.choices.length" class="text-[11px] text-slate-400 italic mb-2">
                还没有按键。未匹配任何按键时走下方的“无效输入”处理。
              </div>
              <draggable v-model="cur.choices" item-key="_cid" handle=".choice-handle" :animation="150"
                         ghost-class="ivr-ghost" class="space-y-1">
                <template #item="{ element: ch, index: ci }">
                  <div class="flex items-center gap-1">
                    <i class="fa-solid fa-grip-vertical choice-handle text-slate-300 text-xs cursor-move"></i>
                    <el-select v-model="ch.key" size="small" style="width:64px">
                      <el-option v-for="k in DIGITS" :key="k" :value="k" :label="k"></el-option>
                    </el-select>
                    <el-select v-model="ch.act" size="small" style="width:112px" @change="onActChange(ch)">
                      <el-option v-for="a in ACTS" :key="a.value" :value="a.value" :label="a.label"></el-option>
                    </el-select>
                    <template v-if="ch.act === 'submenu'">
                      <el-select v-model="ch.arg" size="small" filterable allow-create
                                 default-first-option placeholder="目标节点" class="flex-1 min-w-0">
                        <el-option v-for="n in nodes" :key="n._id" :value="n.name" :label="nodeLabel(n)"></el-option>
                      </el-select>
                    </template>
                    <template v-else-if="ch.act === 'collect'">
                      <el-select v-model="ch.arg" size="small"
                                 placeholder="收号节点（请输入分机号）" class="flex-1 min-w-0">
                        <el-option v-for="n in collectNodes" :key="n._id" :value="n.name"
                                   :label="n.name || '(未命名)'"></el-option>
                      </el-select>
                      <el-button v-if="ch.arg" link type="primary" size="small"
                                 @click.stop="selectNodeByName(ch.arg)">配置</el-button>
                      <el-button v-else link type="primary" size="small"
                                 @click.stop="onActChange(ch)">创建收号节点</el-button>
                    </template>
                    <template v-else-if="ch.act === 'play'">
                      <el-select v-model="ch.arg" size="small" filterable allow-create
                                 default-first-option placeholder="音频文件" class="flex-1 min-w-0">
                        <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                      </el-select>
                    </template>
                    <el-input v-else-if="ch.act === 'hangup'" size="small" disabled placeholder="挂断，无需参数" class="flex-1 min-w-0"></el-input>
                    <el-input v-else v-model="ch.arg" size="small" class="flex-1 min-w-0"
                              :placeholder="argHint(ch.act)"></el-input>
                    <i class="fa-solid fa-trash text-gray-300 hover:text-red-500 cursor-pointer text-xs ml-1"
                       @click="cur.choices.splice(ci, 1)"></i>
                  </div>
                </template>
              </draggable>
            </div>
          </div>

          <!-- 超时 / 无效输入 -->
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
              <div>
                <div class="text-xs text-slate-500 mb-1">无输入超时</div>
                <div class="flex gap-1">
                  <el-select v-model="cur.timeout_action.act" size="small" style="width:112px" @change="onActChange(cur.timeout_action)">
                    <el-option v-for="a in FALLBACK_ACTS" :key="a.value" :value="a.value" :label="a.label"></el-option>
                  </el-select>
                  <el-select v-if="cur.timeout_action.act === 'play'" v-model="cur.timeout_action.arg" size="small"
                             filterable allow-create default-first-option class="flex-1 min-w-0">
                    <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                  </el-select>
                  <el-input v-else v-model="cur.timeout_action.arg" size="small" class="flex-1 min-w-0"
                            :disabled="cur.timeout_action.act === 'hangup'"
                            :placeholder="argHint(cur.timeout_action.act)"></el-input>
                </div>
              </div>
              <div>
                <div class="text-xs text-slate-500 mb-1">无效按键</div>
                <div class="flex gap-1">
                  <el-select v-model="cur.invalid_action.act" size="small" style="width:112px" @change="onActChange(cur.invalid_action)">
                    <el-option v-for="a in FALLBACK_ACTS" :key="a.value" :value="a.value" :label="a.label"></el-option>
                  </el-select>
                  <el-select v-if="cur.invalid_action.act === 'play'" v-model="cur.invalid_action.arg" size="small"
                             filterable allow-create default-first-option class="flex-1 min-w-0">
                    <el-option v-for="p in promptOptions" :key="p.value" :value="p.value" :label="p.label"></el-option>
                  </el-select>
                  <el-input v-else v-model="cur.invalid_action.arg" size="small" class="flex-1 min-w-0"
                            :disabled="cur.invalid_action.act === 'hangup'"
                            :placeholder="argHint(cur.invalid_action.act)"></el-input>
                </div>
              </div>
            </div>
          </div>

          <!-- 引用关系 -->
          <div class="border border-slate-200 rounded-lg bg-white">
            <div class="px-3 py-2 bg-slate-50 border-b rounded-t-lg flex items-center gap-2">
              <i class="fa-solid fa-link text-slate-500"></i>
              <span class="text-xs font-semibold text-slate-600">引用关系</span>
              <span class="text-[11px] text-slate-400">改名会自动同步这些引用；点击目标可跳转</span>
            </div>
            <div class="p-3 grid grid-cols-2 gap-3 text-[11px]">
              <div>
                <div class="text-slate-500 mb-1">谁跳到我（{{ refsOf.in.length }}）</div>
                <div v-if="!refsOf.in.length" class="text-slate-300">入口或无人引用</div>
                <div v-for="(r, i) in refsOf.in" :key="'in' + i" class="text-slate-600 truncate">· {{ r }}</div>
              </div>
              <div>
                <div class="text-slate-500 mb-1">我跳向谁（{{ refsOf.out.length }}）</div>
                <div v-if="!refsOf.out.length" class="text-slate-300">终态（只放音 / 转接 / 挂断）</div>
                <div v-for="(r, i) in refsOf.out" :key="'out' + i">
                  <span class="text-slate-500">{{ r.label }} →</span>
                  <a class="text-blue-600 font-mono cursor-pointer"
                     @click="r.target && selectNodeByName(r.target)">{{ r.target || '（未填）' }}</a>
                </div>
              </div>
            </div>
          </div>
        </div>
      </div>
    </div>

    <!-- 流程预览（只读）：按真实跳转关系自动布局，点击节点定位编辑 -->
    <div class="mt-2 border border-slate-200 rounded-lg bg-white">
      <div class="px-3 py-2 bg-slate-50 border-b rounded-t-lg flex items-center gap-2">
        <i class="fa-solid fa-diagram-project text-indigo-500"></i>
        <span class="text-xs font-semibold text-slate-600">流程预览</span>
        <span class="text-[11px] text-slate-400">
          只读 · 实线=按键跳转，点线=HTTP 后进菜单，虚线=转接失败；点击节点定位编辑
        </span>
        <div class="flex-1"></div>
        <el-button link size="small" @click="toggleGraph">{{ showGraph ? '收起' : '展开' }}</el-button>
      </div>
      <div v-show="showGraph" class="p-2 overflow-auto" style="max-height:46vh">
        <div v-if="!graph.nodes.length" class="text-[11px] text-slate-400 text-center py-6">
          还没有带名字的节点
        </div>
        <svg v-else :width="graph.width" :height="graph.height" class="block">
          <defs>
            <marker id="ivr-graph-arrow" viewBox="0 0 10 10" refX="9" refY="5"
                    markerWidth="6" markerHeight="6" orient="auto-start-reverse">
              <path d="M0,0 L10,5 L0,10 z" fill="#94a3b8"></path>
            </marker>
          </defs>
          <path v-for="(e, i) in graph.edges" :key="'ge' + i" :d="e.d" fill="none"
                :stroke="e.color" :stroke-width="1.2" :stroke-dasharray="e.dash"
                marker-end="url(#ivr-graph-arrow)"></path>
          <text v-for="(e, i) in graph.edges" :key="'gt' + i" :x="e.lx" :y="e.ly"
                font-size="10" fill="#64748b" text-anchor="middle">{{ e.label }}</text>
          <g v-for="n in graph.nodes" :key="n.name" class="ivr-graph-node" @click="selectNodeByName(n.name)">
            <rect :x="n.x" :y="n.y" :width="NODE_W" :height="NODE_H" rx="8"
                  :fill="n.name === selectedName ? '#eff6ff' : '#ffffff'"
                  :stroke="n.orphan ? '#fca5a5' : (n.entry ? '#f59e0b' : (n.name === selectedName ? '#3b82f6' : '#cbd5e1'))"
                  :stroke-width="n.entry || n.name === selectedName ? 2 : 1"></rect>
            <text :x="n.x + 10" :y="n.y + 21" font-size="12" font-weight="600" fill="#334155">
              {{ n.name }}
            </text>
            <text :x="n.x + 10" :y="n.y + 39" font-size="10" fill="#94a3b8">
              {{ n.entry ? '入口 · ' : '' }}{{ n.sub }}{{ n.orphan ? ' · 不可达' : '' }}
            </text>
          </g>
        </svg>
      </div>
    </div>

    <!-- 校验提示（错误阻断保存，点击定位节点） -->
    <div v-if="issues.length" class="mt-2 text-[11px] leading-4 space-y-0.5">
      <div v-for="(w, i) in issues" :key="i"
           class="cursor-pointer hover:underline"
           :class="w.level === 'error' ? 'text-red-600' : 'text-amber-600'"
           @click="focusIssue(w)">
        <i class="fa-solid mr-1"
           :class="w.level === 'error' ? 'fa-circle-xmark' : 'fa-circle-exclamation'"></i>{{ w.msg }}
      </div>
    </div>
  </div>
</template>

<script setup>
// IVR 菜单树设计器
// 数据模型：ivr_menus.nodes_json = 节点数组（扁平存储 + 名称跳转）
//   parent      仅用于树状编排展示；运行期仍靠 choices(act=submenu,arg=节点名) 跳转
//   type        menu=按键菜单（缺省）/ collect=收号转接（“请输入分机号”）
// 兼容：没有 parent 的旧数据按子菜单引用关系自动推断层级；没有 type 的按按键菜单处理。
import { computed, nextTick, onBeforeUnmount, onMounted, ref, watch } from 'vue';
import { ElMessage, ElMessageBox } from 'element-plus';
import draggable from 'vuedraggable';

const props = defineProps({
  modelValue: { type: [String, Array, Object], default: '' },
  entryNode:  { type: String, default: 'main' },
  /** 语音库（父组件从 /ivr-prompts 拉取）：[{ value:'ivr/x.wav', label:'...' }] */
  prompts:    { type: Array, default: () => [] },
  /** 内联试听：父组件按 clip 拉取音频并播放 */
  previewClip: { type: Function, default: null },
});
const emit = defineEmits(['update:modelValue', 'update:entryNode', 'request-save']);

const DIGITS = ['0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '*', '#'];
/* 核心侧字段上限（src/include/ivr.h）：C 的 jstr 按 cap-1 静默截断、不报错，
 * 超长会在核心里变成另一个名字/路径 → 跳转断链、放音失败。这里提前拦住。 */
const MAX_NAME_LEN = 31;     /* IVR_NAME_MAX=32 含终止符 */
const MAX_CLIP_LEN = 127;    /* IVR_PROMPT_MAX=128 */
const MAX_URL_LEN = 191;     /* IVR_HTTP_URL_MAX=192 */
const MAX_PREFIX_LEN = 15;   /* collect_prefix[16] */
const ACTS = [
  { value: 'submenu',    label: '子菜单' },
  { value: 'collect',    label: '收号转接（输入分机号）' },
  { value: 'transfer',   label: '转分机' },
  { value: 'play',       label: '放音' },
  { value: 'hangup',     label: '挂断' },
  { value: 'voicemail',  label: '语音信箱' },
  { value: 'http_query', label: 'HTTP 查询' },
];
const FALLBACK_ACTS = [
  { value: 'play',     label: '放音' },
  { value: 'transfer', label: '转分机' },
  { value: 'hangup',   label: '挂断' },
];
// 仓库自带 prompts/ivr/ 下的语音（scripts/gen_ivr_prompts.ps1 生成）。
// 父组件传入语音库时以语音库为准，这里只作兜底/说明用。
const DEFAULT_PROMPTS = [
  { value: 'ivr/welcome.wav',        label: 'ivr/welcome.wav — 主菜单欢迎语' },
  { value: 'ivr/menu_sales.wav',     label: 'ivr/menu_sales.wav — 销售子菜单' },
  { value: 'ivr/menu_support.wav',   label: 'ivr/menu_support.wav — 技术支持子菜单' },
  { value: 'ivr/menu_operator.wav',  label: 'ivr/menu_operator.wav — 总机子菜单' },
  { value: 'ivr/invalid.wav',        label: 'ivr/invalid.wav — 输入有误' },
  { value: 'ivr/timeout.wav',        label: 'ivr/timeout.wav — 超时' },
  { value: 'ivr/transferring.wav',   label: 'ivr/transferring.wav — 正在转接' },
  { value: 'ivr/goodbye.wav',        label: 'ivr/goodbye.wav — 结束语' },
];

const promptOptions = computed(() => (props.prompts && props.prompts.length ? props.prompts : DEFAULT_PROMPTS));

let _uid = 0;
const nid = (p) => p + (++_uid);
const nodes = ref([]);
const selectedId = ref('');
const collapsed = ref(new Set());
let _syncing = false;

/* ===== 树搜索：按节点名 / 提示音过滤，自动展开匹配节点的上级 ===== */
const treeQuery = ref('');
const treeBox = ref(null);
function rowMatches(n) {
  const q = treeQuery.value.trim().toLowerCase();
  if (!q) return false;
  return (n.name || '').toLowerCase().includes(q) || (n.prompt || '').toLowerCase().includes(q);
}
const searchMatches = computed(() => nodes.value.filter(rowMatches).length);

/* 只有一个默认 main 节点时显示三步上手指引 */
const guideDismissed = ref(false);
const showGuide = computed(() => {
  if (nodes.value.length !== 1) return false;
  const n = nodes.value[0];
  return n.name === 'main' && !n.prompt && n.choices.length <= 1;
});

const cur = computed(() => nodes.value.find(n => n._id === selectedId.value) || null);

function normalizeNode(n) {
  const isCollect = n.type === 'collect';
  return {
    _id: nid('n'),
    name: n.name || '',
    parent: n.parent || '',
    kind: isCollect ? 1 : 0,
    prompt: n.prompt || '',
    initial_timeout_s: Number(n.initial_timeout_s) || 5,
    interdigit_timeout_s: Number(n.interdigit_timeout_s) || 3,
    max_retries: Number(n.max_retries) || 3,
    collect_min_digits: Number(n.collect_min_digits) || 1,
    collect_max_digits: Number(n.collect_max_digits) || 4,
    collect_terminator: typeof n.collect_terminator === 'string' ? n.collect_terminator : '#',
    collect_prefix: n.collect_prefix || '',
    collect_finish: (n.collect_finish === 'http' || n.collect_finish === 'http_transfer') ? 1
                  : n.collect_finish === 'http_notify' ? 2
                  : n.collect_finish === 'http_menu' ? 3 : 0,
    collect_http_url: n.collect_http_url || '',
    collect_http_insecure: n.collect_http_insecure ? 1 : 0,
    collect_prompt: n.collect_prompt || '',
    collect_http_prompt: n.collect_http_prompt || '',
    collect_hangup_prompt: n.collect_hangup_prompt || '',
    collect_ringback: Number(n.collect_ringback) === 0 ? 0 : 1,
    collect_fail_prompt: n.collect_fail_prompt || '',
    collect_fail_goto: n.collect_fail_goto || '',
    collect_next_node: n.collect_next_node || '',
    choices: (n.choices || []).map(c => ({
      _cid: nid('c'),
      key: c.key || '1',
      act: c.act || c.action?.act || 'transfer',
      arg: c.arg || c.action?.arg || '',
    })),
    timeout_action: { act: n.timeout_action?.act || 'hangup', arg: n.timeout_action?.arg || '' },
    invalid_action: { act: n.invalid_action?.act || 'hangup', arg: n.invalid_action?.arg || '' },
  };
}

// 拖拽用的 _id/_cid 不能写进 JSON（C 侧解析不认，且会撑大配置）
function cleanNode(n) {
  const out = {
    name: n.name,
    type: n.kind === 1 ? 'collect' : 'menu',
    parent: n.parent || '',
    prompt: n.prompt,
    initial_timeout_s: Number(n.initial_timeout_s) || 5,
    interdigit_timeout_s: Number(n.interdigit_timeout_s) || 3,
    max_retries: Number(n.max_retries) || 3,
    choices: n.choices.map(c => ({ key: c.key, act: c.act, arg: c.arg })),
    timeout_action: { act: n.timeout_action.act, arg: n.timeout_action.arg },
    invalid_action: { act: n.invalid_action.act, arg: n.invalid_action.arg },
  };
  if (n.kind === 1) {
    out.collect_min_digits = Number(n.collect_min_digits) || 1;
    out.collect_max_digits = Number(n.collect_max_digits) || 1;
    out.collect_terminator = n.collect_terminator || '';
    out.collect_prefix = n.collect_prefix || '';
    out.collect_finish = n.collect_finish === 1 ? 'http_transfer'
                       : n.collect_finish === 2 ? 'http_notify'
                       : n.collect_finish === 3 ? 'http_menu' : 'transfer';
    out.collect_http_url = n.collect_http_url || '';
    out.collect_http_insecure = n.collect_http_insecure ? 1 : 0;
    out.collect_prompt = n.collect_prompt || '';
    out.collect_http_prompt = n.collect_http_prompt || '';
    out.collect_hangup_prompt = n.collect_hangup_prompt || '';
    out.collect_ringback = Number(n.collect_ringback) === 0 ? 0 : 1;
    out.collect_fail_prompt = n.collect_fail_prompt || '';
    out.collect_fail_goto = n.collect_fail_goto || '';
    out.collect_next_node = n.collect_next_node || '';
  }
  return out;
}

function parseIn() {
  const raw = props.modelValue;
  let arr = [];
  try {
    if (Array.isArray(raw)) arr = raw;
    else if (raw && typeof raw === 'object') arr = Array.isArray(raw.nodes) ? raw.nodes : [];
    else if (typeof raw === 'string' && raw.trim().startsWith('[')) arr = JSON.parse(raw);
  } catch (e) { arr = []; }
  if (!Array.isArray(arr)) return [];
  // 兼容旧扁平格式（只有 key/act/arg 的选项列表）→ 还原成单个 main 节点
  if (arr.length && !('name' in arr[0] || 'choices' in arr[0] || 'prompt' in arr[0])) {
    return [{
      name: 'main', prompt: '',
      choices: arr.map(o => ({ key: o.key || '1', act: o.act || o.action?.act || 'transfer', arg: o.arg || o.target || '' })),
      timeout_action: { act: 'hangup', arg: '' },
      invalid_action: { act: 'hangup', arg: '' },
    }];
  }
  return arr;
}

function normJson(arr) {
  return JSON.stringify((Array.isArray(arr) ? arr : []).map(cleanNode));
}

function syncFrom() {
  // 回环保护：父组件把刚 emit 出去的 JSON 原样传回来时，不要重建节点数组，
  // 否则每次输入都会重新生成 _id → 选中节点跳回第一个、拖拽也会被打断。
  const incoming = parseIn();
  if (nodes.value.length && normJson(incoming) === normJson(nodes.value)) return;
  _syncing = true;
  nodes.value = incoming.map(normalizeNode);
  if (!nodes.value.length) nodes.value = [normalizeNode({ name: 'main' })];
  if (!nodes.value.some(n => n._id === selectedId.value)) selectedId.value = nodes.value[0]._id;
  _syncing = false;
  resetHistory();   /* 切换菜单 / 外部替换配置：历史从新配置重新开始 */
}

function syncTo() {
  if (_syncing) return;
  const json = normJson(nodes.value);
  if (json !== normJson(parseIn())) emit('update:modelValue', json);
}

/* ===== 树结构 =====
 * parent 显式优先；旧数据没有 parent 时按「子菜单引用」推断：被谁引用就挂谁下面。
 * 循环引用 / 找不到上级时挂到根层，渲染用 visited 防死循环。 */
function buildTree() {
  const list = nodes.value.filter(n => n.name);
  const byName = new Map();
  list.forEach(n => { if (!byName.has(n.name)) byName.set(n.name, n); });

  const inbound = new Map();
  for (const n of list) {
    for (const c of n.choices || []) {
      if (c.act === 'submenu' && c.arg && c.arg !== n.name && !inbound.has(c.arg))
        inbound.set(c.arg, n.name);
    }
  }

  const childrenOf = new Map();
  const roots = [];
  for (const n of list) {
    let p = n.parent;
    if (!p || p === n.name || !byName.has(p)) p = inbound.get(n.name) || '';
    if (p && p !== n.name && byName.has(p)) {
      if (!childrenOf.has(p)) childrenOf.set(p, []);
      childrenOf.get(p).push(n);
    } else {
      roots.push(n);
    }
  }
  return { byName, childrenOf, roots };
}

const rows = computed(() => {
  const { childrenOf, roots } = buildTree();
  const out = [];
  const visited = new Set();
  const walk = (n, depth) => {
    if (!n || visited.has(n._id)) return;
    visited.add(n._id);
    const kids = childrenOf.get(n.name) || [];
    out.push({ node: n, depth, hasChildren: kids.length > 0 });
    /* 搜索时忽略折叠：折叠分支里的匹配也要能出现（祖先自动展开） */
    if (treeQuery.value.trim() || !collapsed.value.has(n.name)) kids.forEach(k => walk(k, depth + 1));
  };
  const entry = nodes.value.find(n => n.name === props.entryNode);
  if (entry) walk(entry, 0);
  roots.forEach(r => walk(r, 0));
  // 循环引用等导致从入口不可达的节点也展示出来（在根层）
  nodes.value.forEach(n => { if (!visited.has(n._id)) walk(n, 0); });
  return out;
});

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

const curDepth = computed(() => {
  const r = rows.value.find(x => x.node._id === selectedId.value);
  return r ? r.depth : 0;
});

/* 按键应答里“收号转接”可选的目标：所有 type=collect 的节点 */
const collectNodes = computed(() => nodes.value.filter(n => n.kind === 1));

/* 收号结束后实际播放的提示音（各完成方式独立配置，空则回落公共提示音） */
const previewFinishPrompt = computed(() => {
  const n = cur.value;
  if (!n) return '';
  if (n.collect_finish === 2)
    return n.collect_hangup_prompt || n.collect_prompt || '';
  if (n.collect_finish === 1 || n.collect_finish === 3)
    return n.collect_http_prompt || n.collect_prompt || '';
  return n.collect_prompt || '';
});

/* 当前节点提示音不在语音库（语音库已加载才判断，避免加载前误报） */
const curPromptMissing = computed(() => {
  const n = cur.value;
  if (!n || !n.prompt || !(props.prompts && props.prompts.length)) return false;
  return !promptOptions.value.some(p => p.value === n.prompt);
});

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

/* ===== 流程预览（只读）=====
 * 用内联 SVG + 分层布局渲染真实跳转关系：入口 BFS 定层，层内按名字排序。
 * 不引第三方流程图库，避免增加构建依赖；点击节点直接定位到树编辑。 */
const showGraph = ref(true);

function toggleGraph() {
  showGraph.value = !showGraph.value;
}
const NODE_W = 176;
const NODE_H = 54;
const COL_GAP = 76;
const ROW_GAP = 22;

const selectedName = computed(() => (cur.value ? cur.value.name : ''));

function finishLabel(f) {
  if (f === 1) return 'HTTP 后转接';
  if (f === 2) return 'HTTP 后挂断';
  if (f === 3) return 'HTTP 后进菜单';
  return '转接';
}

const graph = computed(() => {
  const list = nodes.value.filter(n => n.name);
  if (!list.length) return { nodes: [], edges: [], width: 10, height: 10 };
  const byName = new Map(list.map(n => [n.name, n]));

  /* 1. 收集边：按键跳转 / HTTP 后进菜单 / 转接失败跳转 */
  const raw = [];
  for (const n of list) {
    for (const c of n.choices || []) {
      if ((c.act === 'submenu' || c.act === 'collect') &&
          byName.has(c.arg) && c.arg !== n.name)
        raw.push({ from: n.name, to: c.arg, label: c.key, kind: 'key' });
    }
    if (n.kind === 1) {
      if (n.collect_next_node && byName.has(n.collect_next_node) && n.collect_next_node !== n.name)
        raw.push({ from: n.name, to: n.collect_next_node, label: 'HTTP后', kind: 'http' });
      if (n.collect_fail_goto && byName.has(n.collect_fail_goto) && n.collect_fail_goto !== n.name)
        raw.push({ from: n.name, to: n.collect_fail_goto, label: '失败', kind: 'fail' });
    }
  }
  /* 同一对节点的多条按键合并成一条边，标签拼接 */
  const merged = new Map();
  for (const e of raw) {
    const k = `${e.from}>${e.to}>${e.kind}`;
    if (!merged.has(k)) merged.set(k, { ...e, labels: [String(e.label || '?')] });
    else merged.get(k).labels.push(String(e.label || '?'));
  }
  const edges = [...merged.values()];

  /* 2. 入口 BFS 分层；不可达节点单独放最右列并标红 */
  const adj = new Map();
  edges.forEach(e => {
    if (!adj.has(e.from)) adj.set(e.from, []);
    adj.get(e.from).push(e.to);
  });
  const depth = new Map();
  if (byName.has(props.entryNode)) {
    depth.set(props.entryNode, 0);
    const q = [props.entryNode];
    while (q.length) {
      const x = q.shift();
      for (const t of (adj.get(x) || [])) {
        if (!depth.has(t)) { depth.set(t, depth.get(x) + 1); q.push(t); }
      }
    }
  }
  let maxD = 0;
  depth.forEach(d => { if (d > maxD) maxD = d; });

  const cols = new Map();
  for (const n of list) {
    const d = depth.has(n.name) ? depth.get(n.name) : maxD + 1;
    if (!cols.has(d)) cols.set(d, []);
    cols.get(d).push(n);
  }

  const pos = new Map();
  let maxRows = 1;
  [...cols.keys()].sort((a, b) => a - b).forEach(d => {
    const arr = cols.get(d).sort((a, b) => a.name.localeCompare(b.name));
    if (arr.length > maxRows) maxRows = arr.length;
    arr.forEach((n, i) => {
      pos.set(n.name, {
        x: 14 + d * (NODE_W + COL_GAP),
        y: 16 + i * (NODE_H + ROW_GAP),
      });
    });
  });

  const gNodes = list.map(n => {
    const p = pos.get(n.name);
    const sub = n.kind === 1
      ? `收号 ${n.collect_min_digits}~${n.collect_max_digits} 位 · ${finishLabel(n.collect_finish)}`
      : `菜单 · ${(n.choices || []).length} 键`;
    return {
      name: n.name, x: p.x, y: p.y, sub,
      entry: n.name === props.entryNode,
      orphan: !depth.has(n.name),
    };
  });

  const gEdges = edges.map(e => {
    const a = pos.get(e.from);
    const b = pos.get(e.to);
    const sx = a.x + NODE_W, sy = a.y + NODE_H / 2;
    const tx = b.x, ty = b.y + NODE_H / 2;
    const backward = tx <= sx;   /* 回跳/同层：曲线下绕，避免和正向线重叠 */
    const d = backward
      ? `M${sx},${sy} C${sx + 70},${sy + 46} ${tx - 70},${ty + 46} ${tx},${ty}`
      : `M${sx},${sy} C${sx + 70},${sy} ${tx - 70},${ty} ${tx},${ty}`;
    return {
      d,
      lx: (sx + tx) / 2,
      ly: (sy + ty) / 2 - 4,
      label: e.labels.join(' '),
      color: e.kind === 'fail' ? '#f59e0b' : e.kind === 'http' ? '#8b5cf6' : '#94a3b8',
      dash: e.kind === 'fail' ? '4 3' : e.kind === 'http' ? '1 3' : '',
    };
  });

  const maxCol = Math.max(...cols.keys());
  return {
    nodes: gNodes,
    edges: gEdges,
    width: 14 + (maxCol + 1) * (NODE_W + COL_GAP),
    height: 16 + maxRows * (NODE_H + ROW_GAP),
  };
});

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
    prompt: '',                 /* 留空 → 界面提示上传“请输入分机号”提示音 */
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

function isCollapsed(n) { return collapsed.value.has(n.name); }
function toggle(n) {
  const s = new Set(collapsed.value);
  if (s.has(n.name)) s.delete(n.name); else s.add(n.name);
  collapsed.value = s;
}
function toggleAll(v) {
  collapsed.value = v ? new Set(nodes.value.map(n => n.name).filter(Boolean)) : new Set();
}

function nodeLabel(n) {
  const depthTag = n.kind === 1 ? '收号' : '菜单';
  return `${n.name || '(未命名)'} · ${depthTag}`;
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
  const { childrenOf } = buildTree();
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
  const { childrenOf } = buildTree();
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
  const { childrenOf, roots } = buildTree();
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

const parentOptions = computed(() => {
  const opts = [{ value: '', label: '（根 / 一级菜单）' }];
  if (!cur.value || !cur.value.name) return opts;
  const { childrenOf } = buildTree();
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

function argHint(act) {
  if (act === 'transfer') return '分机/队列，如 1000';
  if (act === 'submenu') return '目标节点名';
  if (act === 'collect') return '收号节点名（请输入分机号）';
  if (act === 'play') return '音频文件，如 ivr/invalid.wav';
  if (act === 'http_query') return 'URL';
  if (act === 'voicemail') return '信箱号';
  return '';
}

/* 内联试听：交给父组件取音频（带认证头），设计器不关心存储细节 */
function tryPreview(clip) {
  if (!clip) return;
  if (typeof props.previewClip === 'function') props.previewClip(clip);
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
    if (x.parent === n.name) inRefs.push(`${x.name}（上级菜单）`);
    for (const c of x.choices || []) {
      if ((c.act === 'submenu' || c.act === 'collect') && c.arg === n.name)
        inRefs.push(`${x.name} 按键 ${c.key}`);
    }
    if (x.collect_next_node === n.name) inRefs.push(`${x.name}（HTTP 后进菜单）`);
    if (x.collect_fail_goto === n.name) inRefs.push(`${x.name}（转接失败跳转）`);
  }
  const out = [];
  for (const c of n.choices || []) {
    if (c.act === 'submenu' || c.act === 'collect')
      out.push({ label: `按键 ${c.key}`, target: c.arg });
  }
  if (n.kind === 1) {
    if (n.collect_next_node) out.push({ label: 'HTTP 后进菜单', target: n.collect_next_node });
    if (n.collect_fail_goto) out.push({ label: '转接失败跳转', target: n.collect_fail_goto });
  }
  return { in: inRefs, out };
});

/* 校验：error 阻断保存，warn 只提示。每条都带节点名，点击可定位。 */
const issues = computed(() => {
  const out = [];
  const push = (level, msg, name) => out.push({ level, msg, name: name || '' });
  const names = nodes.value.map(n => n.name).filter(Boolean);
  const dupNames = names.filter((n, i) => names.indexOf(n) !== i);
  if (dupNames.length) push('error', '节点名重复：' + [...new Set(dupNames)].join(', '), dupNames[0]);
  if (nodes.value.some(n => !n.name)) push('error', '存在未命名节点：节点名是入口/跳转的引用键，必须填写');
  if (!names.includes(props.entryNode))
    push('error', `入口节点 "${props.entryNode || 'main'}" 不存在，请点节点星标重设`);

  /* 语音库已加载时才检查缺失语音，避免列表未拉取时误报 */
  const clipKnown = (props.prompts && props.prompts.length)
    ? new Set(promptOptions.value.map(p => p.value)) : null;

  nodes.value.forEach(n => {
    const label = n.name || '(未命名)';
    if (n.parent && !names.includes(n.parent))
      push('warn', `节点 ${label} 的上级菜单 "${n.parent}" 不存在，已临时挂到根层`, n.name);
    /* 核心侧字段长度：C 的 jstr 静默截断，超长会导致断链 / 放音失败 */
    if ((n.name || '').length > MAX_NAME_LEN)
      push('error', `节点名 "${n.name.slice(0, 12)}…" 超过 ${MAX_NAME_LEN} 字符（核心会截断，跳转将断链）`, n.name);
    const longClips = [
      n.prompt, n.collect_prompt, n.collect_http_prompt, n.collect_hangup_prompt, n.collect_fail_prompt,
      ...(n.choices || []).filter(c => c.act === 'play').map(c => c.arg),
      n.timeout_action && n.timeout_action.act === 'play' ? n.timeout_action.arg : '',
      n.invalid_action && n.invalid_action.act === 'play' ? n.invalid_action.arg : '',
    ].filter(v => v && v.length > MAX_CLIP_LEN);
    if (longClips.length)
      push('error', `节点 ${label} 的提示音路径超过 ${MAX_CLIP_LEN} 字符（核心会截断 → 放音失败直接挂机）`, n.name);
    if (n.kind === 1) {
      if ((n.collect_http_url || '').length > MAX_URL_LEN)
        push('error', `收号节点 ${label} 的 HTTP 地址超过 ${MAX_URL_LEN} 字符（核心会截断 → 请求到错误地址）`, n.name);
      if ((n.collect_prefix || '').length > MAX_PREFIX_LEN)
        push('error', `收号节点 ${label} 的转接前缀超过 ${MAX_PREFIX_LEN} 字符（核心会截断）`, n.name);
    }
    if (clipKnown) {
      const missing = new Set();
      const checkClip = (clip) => { if (clip && !clipKnown.has(clip)) missing.add(clip); };
      checkClip(n.prompt);
      ['collect_prompt', 'collect_http_prompt', 'collect_hangup_prompt', 'collect_fail_prompt']
        .forEach(k => checkClip(n[k]));
      for (const c of n.choices || []) if (c.act === 'play') checkClip(c.arg);
      if (n.timeout_action && n.timeout_action.act === 'play') checkClip(n.timeout_action.arg);
      if (n.invalid_action && n.invalid_action.act === 'play') checkClip(n.invalid_action.arg);
      if (missing.size)
        push('warn', `节点 ${label} 引用的语音不在语音库：${[...missing].join('、')}（未上传或路径写错；呼入会放音失败直接挂机）`, n.name);
    }
    for (const [t, a] of [['无输入超时', n.timeout_action], ['无效按键', n.invalid_action]]) {
      if (a && a.act === 'transfer' && !a.arg)
        push('error', `节点 ${label} 的${t}转接目标为空`, n.name);
      if (a && a.act === 'submenu' && !names.includes(a.arg || ''))
        push('error', `节点 ${label} 的${t}跳转节点 "${a.arg || ''}" 不存在`, n.name);
    }
    if (n.kind === 1) {
      if (Number(n.collect_max_digits) < Number(n.collect_min_digits))
        push('error', `收号节点 ${label}：最多位数小于最少位数`, n.name);
      if (!n.prompt) push('warn', `收号节点 ${label} 未设置提示音（建议“请输入分机号”）`, n.name);
      if (n.collect_finish !== 0) {
        if (!n.collect_http_url) push('error', `收号节点 ${label} 未填写 HTTP 地址`, n.name);
        else if (!/^https?:\/\//i.test(n.collect_http_url))
          push('error', `收号节点 ${label} 的 HTTP 地址必须以 http:// 或 https:// 开头`, n.name);
      }
      if (n.collect_finish === 3) {
        if (!n.collect_next_node) push('error', `收号节点 ${label} 选择“HTTP 查询后进入菜单”但未指定目标节点`, n.name);
        else if (!names.includes(n.collect_next_node))
          push('error', `收号节点 ${label} 的目标节点 "${n.collect_next_node}" 不存在`, n.name);
      }
      if (n.collect_fail_goto && !names.includes(n.collect_fail_goto))
        push('error', `收号节点 ${label} 的转接失败跳转节点 "${n.collect_fail_goto}" 不存在`, n.name);
      return;
    }
    const keys = n.choices.map(c => c.key);
    const dup = keys.filter((k, i) => keys.indexOf(k) !== i);
    if (dup.length) push('error', `节点 ${label} 按键 ${[...new Set(dup)].join('/')} 重复`, n.name);
    n.choices.forEach(c => {
      if (c.act === 'submenu') {
        if (!c.arg) push('error', `节点 ${label} 按键 ${c.key} 未指定子菜单`, n.name);
        else if (!names.includes(c.arg))
          push('error', `节点 ${label} 按键 ${c.key} 指向不存在的子菜单 "${c.arg}"`, n.name);
      }
      if (c.act === 'collect') {
        const t = nodes.value.find(x => x.name === c.arg);
        if (!c.arg || !t) push('error', `节点 ${label} 按键 ${c.key} 未指定收号节点`, n.name);
        else if (t.kind !== 1) push('error', `节点 ${label} 按键 ${c.key} 指向的 "${c.arg}" 不是收号节点`, n.name);
      }
      if (c.act === 'transfer' && !c.arg)
        push('error', `节点 ${label} 按键 ${c.key} 未填转接目标`, n.name);
    });
  });

  const maxDepth = rows.value.reduce((m, r) => Math.max(m, r.depth), 0);
  if (maxDepth >= 8) push('warn', `菜单层级已达 ${maxDepth + 1} 层，建议控制在 5 层以内，避免用户迷路`);
  if (nodes.value.length > 120) push('warn', `节点数 ${nodes.value.length} 接近核心上限 128，超出部分不会加载`);
  return out;
});

function focusIssue(issue) {
  if (!issue || !issue.name) return;
  if (nodes.value.some(n => n.name === issue.name)) selectNodeByName(issue.name);
}

function validate() {
  return {
    errors: issues.value.filter(i => i.level === 'error'),
    warnings: issues.value.filter(i => i.level === 'warn'),
  };
}

/* ===== 撤销 / 重做（JSON 快照，按编辑停顿合并） ===== */
const history = ref([]);
const redoStack = ref([]);
const HISTORY_MAX = 40;
let histTimer = null;

function snapshot() {
  return { json: normJson(nodes.value), entry: props.entryNode };
}

function pushHistory() {
  const s = snapshot();
  const top = history.value[history.value.length - 1];
  if (top && top.json === s.json && top.entry === s.entry) return;
  history.value.push(s);
  if (history.value.length > HISTORY_MAX) history.value.shift();
  redoStack.value = [];
}

function resetHistory() {
  clearTimeout(histTimer);
  history.value = [snapshot()];
  redoStack.value = [];
  renameFrom.value = '';
  guideDismissed.value = false;
}

function applySnapshot(s) {
  clearTimeout(histTimer);
  nodes.value = JSON.parse(s.json).map(normalizeNode);
  if (!nodes.value.length) nodes.value = [normalizeNode({ name: 'main' })];
  if (!nodes.value.some(n => n._id === selectedId.value)) selectedId.value = nodes.value[0]._id;
  emit('update:entryNode', s.entry || 'main');
}

function undo() {
  if (history.value.length < 2) return;
  redoStack.value.push(history.value.pop());
  applySnapshot(history.value[history.value.length - 1]);
}

function redo() {
  if (!redoStack.value.length) return;
  const s = redoStack.value.pop();
  history.value.push(s);
  applySnapshot(s);
}

watch([() => normJson(nodes.value), () => props.entryNode], () => {
  if (_syncing) return;
  clearTimeout(histTimer);
  histTimer = setTimeout(pushHistory, 400);
});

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

onMounted(() => window.addEventListener('keydown', onKeydown));
onBeforeUnmount(() => {
  window.removeEventListener('keydown', onKeydown);
  clearTimeout(histTimer);
});

defineExpose({ validate, focusIssue, undo, redo });

/* 选中节点自动滚动入视（只在树容器内滚，block:nearest 不打断页面） */
watch(selectedId, (id) => {
  if (!id) return;
  nextTick(() => {
    const el = treeBox.value && treeBox.value.querySelector(`[data-nid="${id}"]`);
    if (el) el.scrollIntoView({ block: 'nearest' });
  });
});

watch(() => props.modelValue, syncFrom);
watch(() => props.entryNode, (v) => { if (v && cur.value && v === cur.value.name) selectedId.value = cur.value._id; });
watch(nodes, syncTo, { deep: true });
syncFrom();
</script>

<style scoped>
.ivr-tree-row {
  display: flex; align-items: center; gap: 4px;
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
.drag-handle, .choice-handle { cursor: grab; }
.drag-handle:active, .choice-handle:active { cursor: grabbing; }
.ivr-ghost { opacity: .45; background: #dbeafe !important; }
.ivr-graph-node { cursor: pointer; }
.ivr-graph-node:hover rect { stroke: #3b82f6; }
</style>
