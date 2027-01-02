<template>
  <div class="space-y-4">
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-code-branch"></i></span><h2 class="ui-page-title">{{ t('Dialplan Rules') }}</h2>
      <div class="flex items-center gap-2">
        <!-- ★ 页面级租户作用域：列表与新建规则用的是同一个租户。
             原来租户选择只在弹窗里，而列表固定按全局 tenant_id 过滤 ⇒
             给别的租户建的规则保存后就从列表里消失了（web/src/db/mod.rs:7878 按 tenant_id 过滤）。 -->
        <el-select v-model="scopeTenant" size="small" style="width:230px" filterable @change="onScopeChange">
          <el-option v-for="tn in tenantOptions" :key="tn.id" :value="tn.id"
            :label="'T' + tn.id + ' — ' + tn.tenant_name + (tn.enabled ? '' : t(' (Disable)'))">
          </el-option>
        </el-select>
        <el-popover placement="bottom-end" :width="190" trigger="click">
          <template #reference>
            <el-button size="small"><i class="fa-solid fa-table-columns mr-1"></i>{{ t('Columns') }}</el-button>
          </template>
          <div class="space-y-1">
            <el-checkbox v-model="colVis.tenant">{{ t('Tenant') }}</el-checkbox>
            <el-checkbox v-model="colVis.recording">{{ t('Recording') }}</el-checkbox>
            <el-checkbox v-model="colVis.rec_path">{{ t('Recording path template') }}</el-checkbox>
            <el-checkbox v-model="colVis.rec_fmt">{{ t('Recording format') }}</el-checkbox>
            <el-checkbox v-model="colVis.prio">{{ t('Priority') }}</el-checkbox>
            <el-checkbox v-model="colVis.src_ip">{{ t('IP allowlist CIDR') }}</el-checkbox>
            <div class="pt-1 border-t border-slate-200">
              <el-button link size="small" @click="resetCols">{{ t('Reset') }}</el-button>
            </div>
          </div>
        </el-popover>
        <el-button size="small" @click="topoOpen = !topoOpen">
          <i class="fa-solid fa-diagram-project mr-1"></i>{{ topoOpen ? t('Collapse topology') : t('Routing topology') }}
        </el-button>
        <el-button size="small" @click="reloadRules">
          <el-icon><Refresh /></el-icon>{{ t('Reload to the C side') }}
        </el-button>
        <el-button type="primary" size="small" @click="openCreate">
          <el-icon><Plus /></el-icon>{{ t('New') }}
        </el-button>
      </div>
    </div>

    <!-- 路由拓扑：节点 = 命中表达式，目标 = trunk/gateway/queue/ivr；停用规则用红色虚线 -->
    <DialplanTopology v-if="topoOpen" :items="filteredItems" :profile="activeProfile" />

    <!-- Profile Tab 分区（= FreeSWITCH context） -->
    <el-tabs v-model="activeProfile" type="border-card">
      <el-tab-pane :label="t('📥 Internal (SIP → internal)')" name="internal">
        <el-table :data="pagedItems" border stripe size="default" style="width:100%">
          <el-table-column type="index" label="#" width="55" align="center"></el-table-column>
          <el-table-column v-if="colVis.tenant" prop="tenant_id" :label="t('Tenant')" width="80" align="center">
            <template #default="{ row }"><el-tag size="small" effect="plain">T{{ row.tenant_id || 1 }}</el-tag></template>
          </el-table-column>
          <el-table-column prop="name" :label="t('Name')" min-width="140"></el-table-column>
          <el-table-column prop="match_expr" :label="t('Match Expression')" min-width="140">
            <template #default="{ row }"><code class="text-xs bg-slate-100 px-1 rounded">{{ row.match_expr }}</code></template>
          </el-table-column>
          <el-table-column prop="target" :label="t('Target')" min-width="160"></el-table-column>
          <el-table-column v-if="colVis.recording" prop="rec_action" :label="t('Recording')" width="90" align="center">
            <template #default="{ row }">
              <el-tag v-if="row.rec_action === 1" type="danger" effect="light" size="small" round>{{ t('Start') }}</el-tag>
              <el-tag v-else-if="row.rec_action === 2" type="warning" effect="light" size="small" round>{{ t('Stop') }}</el-tag>
              <span v-else class="text-slate-400 text-xs">—</span>
            </template>
          </el-table-column>
          <el-table-column v-if="colVis.rec_path" prop="rec_path_template" :label="t('Recording path template')" min-width="200">
            <template #default="{ row }">
              <code v-if="row.rec_path_template" class="text-xs text-emerald-600">{{ row.rec_path_template }}</code>
              <span v-else class="text-slate-400 text-xs">{{ t('Default') }}</span>
            </template>
          </el-table-column>
          <el-table-column v-if="colVis.rec_fmt" prop="rec_fmt" :label="t('Recording format')" width="110" align="center">
            <template #default="{ row }">
              <el-tag v-if="row.rec_fmt" :type="row.rec_fmt === 'mp4' ? 'danger' : 'info'" effect="plain" size="small" round>{{ row.rec_fmt }}</el-tag>
              <span v-else class="text-slate-400 text-xs">{{ t('Global') }}</span>
            </template>
          </el-table-column>
          <el-table-column v-if="colVis.prio" prop="prio" :label="t('Priority')" width="80" align="center"></el-table-column>
          <el-table-column v-if="colVis.src_ip" prop="src_ip_cidr" :label="t('IP allowlist CIDR')" min-width="180">
            <template #default="{ row }">
              <code class="text-xs" :class="row.src_ip_cidr === '0.0.0.0/0' ? 'text-amber-600' : 'text-slate-500'">{{ row.src_ip_cidr }}</code>
            </template>
          </el-table-column>
          <el-table-column prop="enabled" :label="t('Enabled')" width="80" align="center">
            <template #default="{ row }">
              <el-tag :type="row.enabled ? 'success' : 'info'" effect="light" size="small" round>
                {{ row.enabled ? t('Enable') : t('Disable') }}
              </el-tag>
            </template>
          </el-table-column>
          <el-table-column :label="t('Actions')" width="150" align="center" fixed="right">
            <template #default="{ row }">
              <el-button link type="primary" size="small" @click="openEdit(row)">{{ t('Edit') }}</el-button>
              <el-popconfirm :title="t('Delete this rule?')" @confirm="del(row.id)">
                <template #reference><el-button link type="danger" size="small">{{ t('Delete') }}</el-button></template>
              </el-popconfirm>
            </template>
          </el-table-column>
        </el-table>
        <div class="flex justify-end pt-2">
          <el-pagination v-model:current-page="page" :page-size="limit" :total="filteredTotal"
            layout="total, prev, pager, next" small background></el-pagination>
        </div>
      </el-tab-pane>

      <el-tab-pane :label="t('📤 External (Gateway/Trunk → internal)')" name="external">
        <el-table :data="pagedItems" border stripe size="default" style="width:100%">
          <el-table-column type="index" label="#" width="55" align="center"></el-table-column>
          <el-table-column v-if="colVis.tenant" prop="tenant_id" :label="t('Tenant')" width="80" align="center">
            <template #default="{ row }"><el-tag size="small" effect="plain">T{{ row.tenant_id || 1 }}</el-tag></template>
          </el-table-column>
          <el-table-column prop="name" :label="t('Name')" min-width="140"></el-table-column>
          <el-table-column prop="match_expr" :label="t('Match Expression')" min-width="140">
            <template #default="{ row }"><code class="text-xs bg-slate-100 px-1 rounded">{{ row.match_expr }}</code></template>
          </el-table-column>
          <el-table-column prop="target" :label="t('Target')" min-width="160"></el-table-column>
          <el-table-column v-if="colVis.recording" prop="rec_action" :label="t('Recording')" width="90" align="center">
            <template #default="{ row }">
              <el-tag v-if="row.rec_action === 1" type="danger" effect="light" size="small" round>{{ t('Start') }}</el-tag>
              <el-tag v-else-if="row.rec_action === 2" type="warning" effect="light" size="small" round>{{ t('Stop') }}</el-tag>
              <span v-else class="text-slate-400 text-xs">—</span>
            </template>
          </el-table-column>
          <el-table-column v-if="colVis.rec_path" prop="rec_path_template" :label="t('Recording path template')" min-width="200">
            <template #default="{ row }">
              <code v-if="row.rec_path_template" class="text-xs text-emerald-600">{{ row.rec_path_template }}</code>
              <span v-else class="text-slate-400 text-xs">{{ t('Default') }}</span>
            </template>
          </el-table-column>
          <el-table-column v-if="colVis.rec_fmt" prop="rec_fmt" :label="t('Recording format')" width="110" align="center">
            <template #default="{ row }">
              <el-tag v-if="row.rec_fmt" :type="row.rec_fmt === 'mp4' ? 'danger' : 'info'" effect="plain" size="small" round>{{ row.rec_fmt }}</el-tag>
              <span v-else class="text-slate-400 text-xs">{{ t('Global') }}</span>
            </template>
          </el-table-column>
          <el-table-column v-if="colVis.prio" prop="prio" :label="t('Priority')" width="80" align="center"></el-table-column>
          <el-table-column v-if="colVis.src_ip" prop="src_ip_cidr" :label="t('IP allowlist CIDR')" min-width="180">
            <template #default="{ row }">
              <code class="text-xs" :class="row.src_ip_cidr === '0.0.0.0/0' ? 'text-amber-600' : 'text-slate-500'">{{ row.src_ip_cidr }}</code>
            </template>
          </el-table-column>
          <el-table-column prop="enabled" :label="t('Enabled')" width="80" align="center">
            <template #default="{ row }">
              <el-tag :type="row.enabled ? 'success' : 'info'" effect="light" size="small" round>
                {{ row.enabled ? t('Enable') : t('Disable') }}
              </el-tag>
            </template>
          </el-table-column>
          <el-table-column :label="t('Actions')" width="150" align="center" fixed="right">
            <template #default="{ row }">
              <el-button link type="primary" size="small" @click="openEdit(row)">{{ t('Edit') }}</el-button>
              <el-popconfirm :title="t('Delete this rule?')" @confirm="del(row.id)">
                <template #reference><el-button link type="danger" size="small">{{ t('Delete') }}</el-button></template>
              </el-popconfirm>
            </template>
          </el-table-column>
        </el-table>
        <div class="flex justify-end pt-2">
          <el-pagination v-model:current-page="page" :page-size="limit" :total="filteredTotal"
            layout="total, prev, pager, next" small background></el-pagination>
        </div>
      </el-tab-pane>
    </el-tabs>

    <!-- 新建/Edit弹窗 -->
    <el-dialog v-model="showModal" :title="editingId ? t('Edit Dialplan Rule') : t('New Dialplan Rule')" width="900px" destroy-on-close>
      <el-form tag="div" :model="form" label-position="top">
        <el-tabs v-model="formTab">
          <!-- ① 基础信息 -->
          <el-tab-pane :label="t('1. Basic')" name="base">
        <el-form-item :label="t('Tenant')">
          <el-select v-model="form.tenant_id" style="width:100%" filterable disabled>
            <el-option v-for="tn in tenantOptions" :key="tn.id" :value="tn.id"
              :label="'T' + tn.id + ' — ' + tn.tenant_name + (tn.enabled ? '' : t(' (Disable)'))">
            </el-option>
          </el-select>
          <div class="text-xs text-slate-400 mt-1">{{ t('The rule belongs to the tenant selected at the top of this page; rules are isolated per tenant') }}</div>
        </el-form-item>
        <el-form-item :label="t('Rule Name')" required><el-input v-model="form.name" :placeholder="t('e.g. DID 51350820 → internal alice')"></el-input></el-form-item>
        <el-form-item :label="t('Profile (= FreeSWITCH context)')">
          <el-select v-model="form.profile_name" style="width:100%" @change="onProfileChange">
            <el-option value="internal" :label="t('internal (SIP → internal)')"></el-option>
            <el-option value="external" :label="t('external (Gateway/Trunk → internal)')"></el-option>
          </el-select>
          <div class="text-xs text-slate-400 mt-1">{{ t('internal = default.xml, external = public.xml; rules of the two contexts are fully isolated') }}</div>
        </el-form-item>
        <el-form-item :label="t('Source IP allowlist CIDR (comma separated for multiple subnets)') + (form.profile_name === 'external' ? t(' — for external gateways use the carrier IP') : t(' — the default allows 0.0.0.0/0; tighten it per rule in production'))">
          <el-input v-model="form.src_ip_cidr" :placeholder="t('e.g. 0.0.0.0/0 or 10.0.0.0/8,192.168.0.0/16')"></el-input>
        </el-form-item>
          </el-tab-pane>
          <!-- ② 匹配与号码变换 -->
          <el-tab-pane :label="t('2. Match & number transform')" name="match">
        <el-form-item :label="t('CalleeMatch Expression')">
          <div class="flex gap-2 items-start w-full">
            <el-input v-model="form.match_expr" :placeholder="t('Regex / wildcard') + ': ^1[01]\\d{2}$ / 100[0-9] / 51350820'" style="flex:1"></el-input>
            <el-button @click="validateMatchExpr" :type="matchValid === null ? 'info' : (matchValid ? 'success' : 'danger')">{{ t('Validate Expression') }}</el-button>
          </div>
          <div v-if="matchValid !== null" class="mt-1 text-xs" :class="matchValid ? 'text-green-600' : 'text-red-500'">
            <span v-if="matchValid">{{ t('✓ Match expression is valid (regular expressions are supported)') }}</span>
            <span v-else>{{ t('✗ Match expression has a problem: ') }}{{ matchError }}</span>
          </div>
          <div v-if="matchValid" class="mt-1 text-xs text-slate-500">
            <div class="flex gap-2 items-center mt-1">
              <span>{{ t('Test Number：') }}</span>
              <el-input v-model="matchTestNum" size="small" style="width:160px" :placeholder="t('e.g. 11001')"></el-input>
              <el-tag v-if="matchTestResult !== null" :type="matchTestResult ? 'success' : 'info'" size="small">
                {{ matchTestResult ? t('✓ Matches') : t('✗ Does not match') }}
              </el-tag>
            </div>
          </div>
        </el-form-item>
        <el-form-item :label="t('Caller Match (optional)')"><el-input v-model="form.caller_match" :placeholder="t('e.g. caller_id_number=^6202 ; empty = match any')"></el-input></el-form-item>
        <div class="grid grid-cols-2 gap-4">
          <el-form-item :label="t('Priority within the same profile (lower value wins)')">
            <el-input-number v-model="form.prio" :controls="false" style="width:100%"></el-input-number>
          </el-form-item>
          <el-form-item :label="t('Strip leading digits (strip)')">
            <el-input-number v-model="form.strip" :controls="false" style="width:100%"></el-input-number>
          </el-form-item>
        </div>
        <el-form-item :label="t('Callee override (dst_override)')">
          <el-input v-model="form.dst_override"
                    :placeholder="t('Empty = the strip result; $1 $2 or ${1} ${2} are supported; e.g. 888$2')"
                    clearable>
          </el-input>
          <div class="text-xs text-slate-400 mt-1">
            {{ t('Use this when the callee transform is more than stripping leading digits; both regular-expression capture syntaxes are supported: ') }}
            <code class="bg-slate-100 px-1 rounded">$1</code>
            <code class="bg-slate-100 px-1 rounded mx-1">$2</code>
            <span class="mx-1">{{ t('or') }}</span>
            <code class="bg-slate-100 px-1 rounded">${1}</code>
            <code class="bg-slate-100 px-1 rounded mx-1">${2}</code>。
            {{ t('Priority：') }}<b>dst_override</b> > strip > add_prefix。
          </div>
        </el-form-item>
          </el-tab-pane>
          <!-- ③ 路由（目标资源 + 外部应用 URL） -->
          <el-tab-pane :label="t('3. Routing')" name="route">
        <el-form-item :label="t('Target resource (routing only)')">
          <el-select v-model="form.target" filterable allow-create default-first-option
            :placeholder="t('Select target...')" style="width:100%" clearable>
            <el-option-group v-if="gatewayOptions.length" :label="t('— GATEWAY —')">
              <el-option v-for="o in gatewayOptions" :key="o.value" :value="o.value" :label="o.label"></el-option>
            </el-option-group>
            <el-option-group v-if="trunkOptions.length" :label="t('— TRUNK —')">
              <el-option v-for="o in trunkOptions" :key="o.value" :value="o.value" :label="o.label"></el-option>
            </el-option-group>
            <el-option-group v-if="queueOptions.length" :label="t('— QUEUE extension queue —')">
              <el-option v-for="o in queueOptions" :key="o.value" :value="o.value" :label="o.label"></el-option>
            </el-option-group>
            <el-option-group v-if="trunkApiOk && !trunkOptions.length && !gatewayOptions.length" :label="t('— OUT —')">
              <el-option disabled value="" :label="t('(none available)')"></el-option>
            </el-option-group>
            <el-option-group :label="t('— EXT extension / BIZ service —')">
              <el-option value="extension:" :label="t('extension:<extension> → BIZ internal extension')"></el-option>
              <el-option value="queue:"     :label="t('queue:<queue> → BIZ queue')"></el-option>
              <el-option value="ivr:"       :label="t('ivr:<IVR> → BIZ voice menu')"></el-option>
              <el-option value="hangup"     :label="t('hangup → BIZ hangup')"></el-option>
            </el-option-group>
            <el-option-group v-if="conferenceOptions.length" :label="t('— CONFERENCE —')">
              <el-option v-for="o in conferenceOptions" :key="o.value" :value="o.value" :label="o.label"></el-option>
            </el-option-group>
            <el-option-group :label="t('— EXTERNAL APPLICATION —')">
              <el-option value="external" :label="t('external → an external app decides the next target (mod_xml_curl style)')"></el-option>
            </el-option-group>
            <el-option-group :label="t('— LOCAL —')">
              <el-option value="local:ai"   :label="t('local:ai → 🤖 AI conversation (via the ai_backends table)')"></el-option>
            </el-option-group>
          </el-select>
          <div class="text-xs text-slate-400 mt-1">
            <b>★ {{ t('Design decoupling') }}</b>: <b>{{ t('The target resource only drives routing') }}</b>{{ t(', the callee number transform (strip/${N}/dst_override) is configured on its own under "Dial Action" below. This avoids a cartesian explosion.') }}<br>
            <b>{{ t('e.g.') }}</b>: match=<code>^(\d{3,6})(\d{11})$</code>, target=gateway:all_trunks, <b>dst_override=${2}</b> → {{ t('outbound to capture group 2@all_trunks') }} ✅<br>
            <b>{{ t('Queue') }}</b>: target=<code>queue:name</code>, {{ t('a member is picked by the queue strategy and rung; strip/dst_override do not take part in queue routing.') }}<br>
            <b>{{ t('Conference') }}</b>: target=<code>conference:room_name@profile</code> ({{ t('profile is optional') }}), {{ t('a matching inbound call joins that room as a single leg (the room must be created and pushed on the Conferences page first).') }}<br>
            <b>{{ t('External app') }}</b>: target=<code>external</code> {{ t('asks dialplan.ext_http.url which target to use next;') }} <code>external:http://10.0.0.9:8080/route</code> {{ t('uses a dedicated service for this rule (type it directly). The external reply') }} <code>{"target":"ivr:main_menu"}</code> {{ t('is executed by NSBC routing itself; on failure the call is rejected.') }}
          </div>
        </el-form-item>
        <!-- ③-1 外部应用决策 URL（target 以 external 开头时出现） -->
        <el-form-item v-if="isExternalTarget" :label="t('External decision service URL (per-rule override)')">
          <el-input v-model="extUrl" clearable
            :placeholder="t('http://10.0.0.9:8080/route — empty = use the global dialplan.ext_http.url')">
            <template #prepend>external:</template>
          </el-input>
          <div class="text-xs text-slate-400 mt-1">
            {{ t('NSBC POSTs the call context to this URL and routes by the reply') }}
            <code class="bg-slate-100 px-1 rounded">{"target":"ivr:main_menu"}</code>.
            {{ t('Reply with') }} <code class="bg-slate-100 px-1 rounded">{"action":"deny","cause":"603"}</code>
            {{ t('to reject the call. Requires dialplan.ext_http.enabled=1 and a libcurl build.') }}
          </div>
        </el-form-item>
          </el-tab-pane>
          <!-- ④ 动作与媒体 -->
          <el-tab-pane :label="t('4. Actions & media')" name="action">
        <div class="grid grid-cols-2 gap-4">
          <el-form-item :label="t('Recording control (triggered when this rule matches)')">
            <el-select v-model="form.rec_action" style="width:100%">
              <el-option :value="0" :label="t('Never')"></el-option>
              <el-option :value="1" :label="t('Start — begin recording once matched')"></el-option>
              <el-option :value="2" :label="t('Stop — stop recording once matched')"></el-option>
            </el-select>
            <div class="text-xs text-slate-400 mt-1">{{ t('Configured per rule, so the next rule may differ; 0=none 1=start 2=stop') }}</div>
          </el-form-item>
          <el-form-item :label="t('Media mode (while this rule routes)')">
            <el-select v-model="form.media_mode" style="width:100%">
              <el-option :value="0" :label="t('Auto — automatic decision')"></el-option>
              <el-option :value="1" :label="t('Bypass — media goes direct and bypasses nsbc')"></el-option>
              <el-option :value="2" :label="t('Relay — nsbc anchors the media (required for H.264 video recording)')"></el-option>
            </el-select>
            <div class="text-xs text-slate-400 mt-1">
              {{ t('WebRTC calls always use SRTP_RELAY; in BYPASS mode the media is not anchored by nsbc, so') }} <b>{{ t('video recording is not supported') }}</b>.
            </div>
          </el-form-item>
        </div>
        <el-form-item :label="t('Recording format (per rule)')">
          <el-select v-model="form.rec_fmt" style="width:100%" clearable :placeholder="t('Follow the global recording.format')">
            <el-option :label="t('(empty) Follow the global default')" value=""></el-option>
            <el-option-group :label="t('Audio formats')">
              <el-option value="wav"  :label="t('wav · native PCM, no dependencies, largest size')"></el-option>
              <el-option value="mp3"  :label="t('mp3 · universal 128kbps')"></el-option>
              <el-option value="opus" :label="t('opus · smaller size, ~1/10')"></el-option>
            </el-option-group>
            <el-option-group :label="t('Audio + video muxing')">
              <el-option value="mp4"  :label="t('mp4 · audio and video, played straight in the browser')"></el-option>
            </el-option-group>
          </el-select>
          <div class="text-xs text-slate-400 mt-1">
            {{ t('Priority: this rule') }} <b>></b> {{ t('system') }} <code>recording.format</code> <b>></b> {{ t('wav fallback') }}.
            {{ t('mp4 muxes the A/B leg audio and the video into a single mp4 file.') }}
          </div>
        </el-form-item>
        <el-form-item :label="t('Recording path template (empty = system default)')">
          <el-input v-model="form.rec_path_template"
                    :placeholder="t('e.g. YYYY-MM-DD/{caller}-{callee}-{callid}.wav')"
                    clearable>
          </el-input>
          <div class="text-xs text-slate-400 mt-1">
            {{ t('Supported variables:') }}<code class="bg-slate-100 px-1 rounded">{caller}</code>
            <code class="bg-slate-100 px-1 rounded mx-1">{callee}</code>
            <code class="bg-slate-100 px-1 rounded">{callid}</code>
            <code class="bg-slate-100 px-1 rounded mx-1">{date}</code>
            <code class="bg-slate-100 px-1 rounded">{time}</code>
            {{ t('. An empty template uses') }} <code class="bg-slate-100 px-1 rounded">yyyymmdd/callid_mix_seq.wav</code>
          </div>
        </el-form-item>
        <!-- 3GPP/IMS 强制覆盖（三态）：0=自动继承 profile 1=强制开启 2=强制关闭 -->
        <el-divider content-position="left">
          <i class="fas fa-signal mr-1 text-purple-500"></i>
          {{ t('IMS Capability Override (3-state)') }}
        </el-divider>
        <div class="grid grid-cols-2 gap-4">
          <el-form-item :label="t('100rel Force')">
            <el-select v-model="form.force_prack" style="width:100%">
              <el-option :value="0" :label="t('Auto (inherit profile)')"></el-option>
              <el-option :value="1" :label="t('Force ON')"></el-option>
              <el-option :value="2" :label="t('Force OFF')"></el-option>
            </el-select>
          </el-form-item>
          <el-form-item :label="t('Precondition Force')">
            <el-select v-model="form.force_precondition" style="width:100%">
              <el-option :value="0" :label="t('Auto (inherit profile)')"></el-option>
              <el-option :value="1" :label="t('Force ON')"></el-option>
              <el-option :value="2" :label="t('Force OFF')"></el-option>
            </el-select>
          </el-form-item>
          <el-form-item :label="t('Session Timer Force')">
            <el-select v-model="form.force_timer" style="width:100%">
              <el-option :value="0" :label="t('Auto (inherit profile)')"></el-option>
              <el-option :value="1" :label="t('Force ON')"></el-option>
              <el-option :value="2" :label="t('Force OFF')"></el-option>
            </el-select>
          </el-form-item>
          <el-form-item :label="t('GRUU Force')">
            <el-select v-model="form.force_gruu" style="width:100%">
              <el-option :value="0" :label="t('Auto (inherit profile)')"></el-option>
              <el-option :value="1" :label="t('Force ON')"></el-option>
              <el-option :value="2" :label="t('Force OFF')"></el-option>
            </el-select>
          </el-form-item>
        </div>
        <div class="grid grid-cols-2 gap-4">
          <el-form-item :label="t('Max call duration after answer (s)')">
            <el-input-number v-model="form.sched_hangup_s" :min="0" :max="86400" :step="60"
              controls-position="right" style="width:100%"
              :placeholder="t('0 = unlimited / use the global value')"></el-input-number>
            <div class="form-hint">{{ t('REQ-DP-TIMEOUT-001: force the hangup after both legs confirm (0 = Session Timer still applies)') }}</div>
          </el-form-item>
          <el-form-item :label="t('B-leg answer timeout (s)')">
            <el-input-number v-model="form.originate_call_timeout_s" :min="0" :max="3600" :step="5"
              controls-position="right" style="width:100%"
              :placeholder="t('0 = use the global default of 50s')"></el-input-number>
            <div class="form-hint">{{ t('REQ-DP-TIMEOUT-001: how long a call created by originate waits for the answer after sending the B-leg INVITE') }}</div>
          </el-form-item>
        </div>
        <!-- 计费配置（每个呼叫规则都要计费）：只选呼出计费账号。
             费率组完全跟着账号走（accounts.rate_plan_id），规则上不再配 rate_plan_id；
             费率明细直接按该账号绑定的费率组拉取。 -->
        <el-form-item :label="t('Outbound billing account')">
          <el-select v-model="form.billing_account" filterable clearable style="width:100%"
            :placeholder="t('Empty = not configured')" @change="onBillingAccountChange">
            <el-option v-for="a in accountOptions" :key="a.value" :value="a.value" :label="a.label"></el-option>
          </el-select>
          <div class="form-hint">
            {{ t('Account charged for outbound calls matching this rule. The rate plan is the one bound to this account; empty = call rejected (strict billing).') }}
          </div>
        </el-form-item>
        <el-form-item :label="t('Rate entry (optional)')">
          <el-select v-model="form.rate_entry_id" filterable clearable style="width:100%"
            :disabled="!entryPlanId" :loading="entryLoading"
            :placeholder="entryPlanId ? t('Empty = match by longest prefix inside the plan') : t('The billing account has no rate plan bound')">
            <el-option v-for="e in entryOptions" :key="e.value" :value="e.value" :label="e.label"></el-option>
          </el-select>
          <div class="form-hint">
            {{ t('Exact prefix / direction / price for this rule (loaded from the rate plan bound to the selected account).') }}
          </div>
        </el-form-item>
        <el-form-item :label="t('Enable')">
          <el-switch v-model="form.enabled" :active-text="t('ON')" :inactive-text="t('OFF')"></el-switch>
        </el-form-item>
        <el-form-item :label="t('Description')"><el-input v-model="form.description" type="textarea" :rows="2"></el-input></el-form-item>
        <el-form-item :label="t('Dial Action (SIP header rewrite / number transform)')">
          <div class="w-full">
            <div class="flex justify-between items-center mb-1">
              <span class="text-xs text-slate-500">{{ t('Structured data (click to toggle raw JSON)') }}</span>
              <el-button link size="small" type="primary" @click="rawMode.action_json = !rawMode.action_json">
                {{ rawMode.action_json ? t('Structured editor') : t('Raw JSON') }}
              </el-button>
            </div>
            <el-input v-if="rawMode.action_json" v-model="form.action_json" type="textarea" :rows="6"
              :placeholder="t('Valid JSON, e.g. {\'clip\':\'44\'}')" resize="none"></el-input>
            <DpActionEditor v-else v-model="form.action_json"></DpActionEditor>
          </div>
          <div class="text-xs text-slate-400 mt-1">
            {{ t('Settings of the SIP INVITE outbound header rewrite rules (aligned with the native variables of FreeSWITCH sofia_glue.c). Click "Reload to the C side" after saving.') }}
          </div>
        </el-form-item>
        <!-- REQ-DP-APP-001: Application 链Edit器 -->
        <el-form-item :label="t('Dial Application Chain')">
          <div class="w-full">
            <div class="flex justify-between items-center mb-1">
              <span class="text-xs text-slate-500">{{ t('Run in order: pre_answer → playback → sleep → answer …') }}{{ t('(an empty chain is skipped)') }}</span>
              <el-button link size="small" type="primary" @click="rawMode.app_chain = !rawMode.app_chain">
                {{ rawMode.app_chain ? t('Structured editor') : t('Raw JSON') }}
              </el-button>
            </div>
            <el-input v-if="rawMode.app_chain" v-model="form.app_chain" type="textarea" :rows="6"
              :placeholder="t('JSON array of app objects, e.g. [{\'app\':\'pre_answer\'},{\'app\':\'answer\'}]')" resize="none"></el-input>
            <DpAppChainEditor v-else v-model="form.app_chain"></DpAppChainEditor>
          </div>
          <div class="text-xs text-slate-400 mt-1">
            {{ t('The applications executed in order once this rule matches. On the C side dp_execute matches the rule and dp_execute_app_chain calls the 17 built-in apps registered in app_registry one by one.') }}
            <code class="bg-slate-100 px-1 rounded ml-1">sleep</code> {{ t('returns PENDING and timer_wheel suspends until the deadline, then continues automatically.') }}
          </div>
        </el-form-item>
          </el-tab-pane>
          <!-- ⑤ 完整 JSON -->
          <el-tab-pane :label="t('5. Raw JSON')" name="json">
        <!-- ★ 完整 Rule JSON 双向同步预览/编辑框 -->
        <el-divider content-position="left">
          <i class="fas fa-code mr-1 text-indigo-500"></i>
          {{ t('Full Rule JSON (two-way sync — editing it updates the fields above)') }}
        </el-divider>
        <el-form-item label="">
          <div class="w-full">
            <div class="flex justify-between items-center mb-1">
              <span class="text-xs text-slate-500">
                {{ t('Structured fields ↔ full JSON stay in sync in realtime · JSON validity is also checked on save') }}
              </span>
              <div class="flex gap-1">
                <el-button link size="small" @click="ruleJsonSyncFromForm" type="primary" v-if="!ruleJsonUserEdited">
                  ↻ {{ t('Sync from fields') }}
                </el-button>
                <el-button link size="small" @click="ruleJsonFormat">{{ t('Format') }}</el-button>
                <el-button link size="small" @click="ruleJsonCopy">{{ t('Copy') }}</el-button>
              </div>
            </div>
            <el-input v-model="ruleJson" type="textarea" :rows="12"
              placeholder='{"name":"...","profile_name":"internal","match_expr":"^1000$",...}' resize="none"
              @input="ruleJsonOnInput" @blur="ruleJsonOnBlur">
            </el-input>
            <div class="text-xs mt-1" :class="ruleJsonValid ? 'text-green-600' : 'text-red-500'">
              <span v-if="ruleJsonValid">✓ {{ t('Valid JSON') }}</span>
              <span v-else>✗ {{ t('Invalid JSON: ') }}{{ ruleJsonError }}</span>
            </div>
          </div>
        </el-form-item>
          </el-tab-pane>
        </el-tabs>
      </el-form>
      <template #footer>
        <el-button @click="showModal = false">{{ t('Cancel') }}</el-button>
        <el-button type="primary" :loading="saving" @click="save">{{ t('Save') }}</el-button>
      </template>
    </el-dialog>
  </div>
</template>

<script setup>
// 旧版：app.component('dialplan-rules', { template, setup }) —— 带 internal/external Profile Tab 分区
// CIDR DefaultValue：internal/external 都默认 0.0.0.0/0 放行（安全边界在 auth/profile 层，CIDR 是额外闸门）
import { ref, computed, reactive, watch, nextTick, onMounted, onBeforeUnmount } from 'vue';
import { ElMessage } from 'element-plus';
import { useStorage } from '@vueuse/core';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';
import DpActionEditor from '@/components/editors/DpActionEditor.vue';
import DpAppChainEditor from '@/components/editors/DpAppChainEditor.vue';
import DialplanTopology from '@/components/flow/DialplanTopology.vue';

const API_PATH = '/dialplan-rules';
const RFC1918 = '0.0.0.0/0';

const items = ref([]);
const page = ref(1);
const limit = ref(50);
const activeProfile = ref('internal');
// 拓扑面板显隐（持久化：刷新后保持用户上次的选择）
const topoOpen = useStorage('nsbc.dialplan.topo', false);
const showModal = ref(false);
const editingId = ref(null);
const form = ref({});
const saving = ref(false);
const rawMode = reactive({ action_json: false, app_chain: false });
/* 弹窗分页：把 20+ 个字段按「基础 / 匹配 / 路由 / 动作媒体 / JSON」归类 */
const formTab = ref('base');

/* 列表列显示开关：默认只留高频列，低频列（租户/录制路径/格式/优先级/IP 白名单）
 * 折叠起来；选择记忆在 localStorage，刷新与换页保持。 */
const COL_DEFAULTS = { tenant: false, recording: true, rec_path: false, rec_fmt: false, prio: false, src_ip: false };
const colVis = useStorage('nsbc.dialplan.cols', { ...COL_DEFAULTS });
function resetCols() { colVis.value = { ...COL_DEFAULTS }; }

/* target = external[:url] 的 URL 独立输入框（避免手敲 external: 前缀） */
const isExternalTarget = computed(() => String(form.value.target || '').startsWith('external'));
const extUrl = computed({
  get() {
    const m = /^external:(.*)$/.exec(String(form.value.target || ''));
    return m ? m[1] : '';
  },
  set(v) {
    const u = String(v || '').trim();
    form.value.target = u ? 'external:' + u : 'external';
  },
});
// ★ 完整 Rule JSON 双向同步
const ruleJson = ref('');
const ruleJsonValid = ref(true);
const ruleJsonError = ref('');
const ruleJsonUserEdited = ref(false); // 用户手动改过 JSON（blur 时反向解析回条目）
let ruleJsonTimer = null;
const ruleJsonFromForm = () => {
  const f = form.value;
  const obj = {
    tenant_id: f.tenant_id ?? scopeTenant.value,
    name: f.name || '',
    profile_name: f.profile_name || 'internal',
    src_ip_cidr: f.src_ip_cidr || '0.0.0.0/0',
    match_expr: f.match_expr || '',
    caller_match: f.caller_match || '',
    prio: f.prio ?? 1,
    strip: f.strip ?? 0,
    target: f.target || '',
    rec_action: f.rec_action ?? 0,
    rec_path_template: f.rec_path_template || '',
    rec_fmt: f.rec_fmt || '',
    force_prack: f.force_prack ?? 0,
    force_precondition: f.force_precondition ?? 0,
    force_timer: f.force_timer ?? 0,
    force_gruu: f.force_gruu ?? 0,
    sched_hangup_s: f.sched_hangup_s ?? 0,
    originate_call_timeout_s: f.originate_call_timeout_s ?? 0,
    billing_account: f.billing_account || '',
    action_json: toJsonObj(f.action_json || '{}'),
    app_chain: (() => {
      try { return typeof f.app_chain === 'string' ? JSON.parse(f.app_chain || '[]') : f.app_chain; }
      catch { return []; }
    })(),
    enabled: f.enabled !== false,
    description: f.description || '',
  };
  try {
    ruleJson.value = JSON.stringify(obj, null, 2);
    ruleJsonValid.value = true;
    ruleJsonError.value = '';
  } catch (e) { /* ignore */ }
};
function ruleJsonOnInput() {
  ruleJsonUserEdited.value = true;
  // 延迟 400ms 自动校验
  if (ruleJsonTimer) clearTimeout(ruleJsonTimer);
  ruleJsonTimer = setTimeout(() => {
    try {
      JSON.parse(ruleJson.value);
      ruleJsonValid.value = true;
      ruleJsonError.value = '';
    } catch (e) {
      ruleJsonValid.value = false;
      ruleJsonError.value = e.message;
    }
  }, 400);
}
function ruleJsonOnBlur() {
  if (!ruleJsonUserEdited.value) return;
  // 用户停止编辑后：JSON 合法 → 反向解析回 form 条目
  let obj;
  try { obj = JSON.parse(ruleJson.value); }
  catch { ruleJsonValid.value = false; return; }
  ruleJsonValid.value = true;
  ruleJsonError.value = '';
  // 反向 merge 回 form（只覆盖 JSON 里有的字段）
  const f = form.value;
  if (obj.tenant_id !== undefined) f.tenant_id = Number(obj.tenant_id);
  if (obj.name !== undefined) f.name = obj.name;
  if (obj.profile_name !== undefined) f.profile_name = obj.profile_name;
  if (obj.src_ip_cidr !== undefined) f.src_ip_cidr = obj.src_ip_cidr;
  if (obj.match_expr !== undefined) f.match_expr = obj.match_expr;
  if (obj.caller_match !== undefined) f.caller_match = obj.caller_match;
  if (obj.prio !== undefined) f.prio = Number(obj.prio);
  if (obj.strip !== undefined) f.strip = Number(obj.strip);
  if (obj.target !== undefined) f.target = obj.target;
  if (obj.rec_action !== undefined) f.rec_action = Number(obj.rec_action);
  if (obj.rec_path_template !== undefined) f.rec_path_template = obj.rec_path_template;
  if (obj.rec_fmt !== undefined) f.rec_fmt = obj.rec_fmt;
  if (obj.force_prack !== undefined) f.force_prack = Number(obj.force_prack);
  if (obj.force_precondition !== undefined) f.force_precondition = Number(obj.force_precondition);
  if (obj.force_timer !== undefined) f.force_timer = Number(obj.force_timer);
  if (obj.force_gruu !== undefined) f.force_gruu = Number(obj.force_gruu);
  if (obj.sched_hangup_s !== undefined) f.sched_hangup_s = Number(obj.sched_hangup_s);
  if (obj.originate_call_timeout_s !== undefined) f.originate_call_timeout_s = Number(obj.originate_call_timeout_s);
  if (obj.billing_account !== undefined) f.billing_account = obj.billing_account || '';
  if (obj.action_json !== undefined) f.action_json = typeof obj.action_json === 'string'
    ? obj.action_json : JSON.stringify(obj.action_json);
  if (obj.app_chain !== undefined) f.app_chain = typeof obj.app_chain === 'string'
    ? obj.app_chain : JSON.stringify(obj.app_chain);
  if (obj.enabled !== undefined) f.enabled = !!obj.enabled;
  if (obj.description !== undefined) f.description = obj.description;
  // 同步一下 form → JSON 避免循环不一致
  ruleJsonUserEdited.value = false;
  ruleJsonFromForm();
  ruleJsonUserEdited.value = true; // 保持"用户正在编辑"的UI状态，直到用户点保存或切换
}
function ruleJsonSyncFromForm() {
  ruleJsonUserEdited.value = false;
  ruleJsonFromForm();
}
function ruleJsonFormat() {
  let obj; try { obj = JSON.parse(ruleJson.value); }
  catch { ElMessage({ message: t('Invalid JSON, cannot format'), type: 'error' }); return; }
  ruleJson.value = JSON.stringify(obj, null, 2);
}
function ruleJsonCopy() {
  navigator.clipboard?.writeText(ruleJson.value).then(() =>
    ElMessage({ message: t('Copied to the clipboard'), type: 'success' })
  ).catch(() =>
    ElMessage({ message: t('Copy failed (please press Ctrl+C manually)'), type: 'warning' })
  );
}
// ★ 表单字段变化 → 自动同步 JSON（但用户手动编辑 JSON 期间暂停，避免覆盖）
const syncFields = [
  'name','profile_name','src_ip_cidr','match_expr','caller_match',
  'prio','strip','target','rec_action','rec_path_template','rec_fmt',
  'force_prack','force_precondition','force_timer','force_gruu',
  'sched_hangup_s','originate_call_timeout_s','billing_account',
  'action_json','app_chain','enabled','description',
];
watch(
  () => syncFields.map(k => form.value[k]),
  () => {
    if (!showModal.value) return;          // 弹窗关闭时不触发
    if (ruleJsonUserEdited.value) return;  // 用户在手动编辑 JSON → 不覆盖
    ruleJsonFromForm();
  },
  { deep: true }
);
// 正则验证Status
const matchValid = ref(null);    // null=未验证, true=合法, false=非法
const matchError = ref('');
const matchTestNum = ref('');
const matchTestResult = ref(null); // null=未测试, true=能Match, false=不Match

// 外呼下拉选项（纯路由，不再自动拼 |${N} 组合——与 dst_override 解耦）
const trunkOptions = ref([]);     // [{ value: 'trunk:xxx', label }]
const gatewayOptions = ref([]);    // [{ value: 'gateway:xxx', label }]
const queueOptions = ref([]);      // [{ value: 'queue:xxx', label }]
const conferenceOptions = ref([]); // [{ value: 'conference:room@profile', label }]
const trunkApiOk = ref(false);
// 计费账户下拉（账单页 accounts.account_key；费率组由账户决定）
const accountOptions = ref([]);   // [{ value, label }]
/* 费率明细：费率组完全跟随计费账号，明细按账号绑定的组拉取 */
const acctPlanId = ref(0);        // 当前计费账号绑定的 rate_plan_id（0=未绑组）
const entryPlanId = computed(() => Number(acctPlanId.value || 0) || Number(form.value.rate_plan_id || 0));
const entryOptions = ref([]);
const entryLoading = ref(false);
// Tenant下拉（tenant_id 外Key）
const tenantOptions = ref([]);    // [{ id, tenant_name, enabled }]
// 页面级租户作用域：列表按它过滤，新建规则也归它 ⇒ 建完一定在列表里看得到
const scopeTenant = ref(API.tenantId());

async function fetchTenants() {
  try {
    const r = await API.get('/tenants');
    tenantOptions.value = r.items || [];
  } catch (e) { /* 静默——tenants 接口 503 时后端还没配 DB */ }
}

async function fetchTrunkOptions() {
  try {
    const r = await API.get('/trunks?limit=500&offset=0');
    const enabled = (r.items || []).filter(t => t.enabled);
    trunkOptions.value = enabled.map(t => ({
      value: 'trunk:' + t.name, label: `${t.name} (${t.host}:${t.port})`,
    }));
    trunkApiOk.value = true;
    ElMessage({
      message: t('[Diagnostics] fetched ') + (r.items?.length || 0) + t(' trunk(s), enabled=') + enabled.length,
      type: enabled.length ? 'success' : 'warning',
      duration: 4000, showClose: true,
    });
  } catch (e) {
    trunkApiOk.value = false;
    ElMessage({
      message: t('[Diagnostics] fetchTrunkOptions failed: ') + e.message,
      type: 'error', duration: 6000, showClose: true,
    });
  }
}

async function fetchGatewayOptions() {
  try {
    const r = await API.get('/gateways?limit=500&offset=0');
    const enabled = (r.items || []).filter(g => g.enabled);
    gatewayOptions.value = enabled.map(g => ({
      value: 'gateway:' + g.name, label: t('Group') + ': ' + g.name,
    }));
  } catch (e) { /* 静默 */ }
}

/* 分机队列下拉（BIZ 路由：queue:<name>）。
 * 队列成员存在 members_json 字符串里，这里解析成数量仅用于展示。 */
async function fetchQueueOptions() {
  try {
    const r = await API.get('/queues?limit=500&offset=0');
    const enabled = (r.items || []).filter(q => q.enabled !== 0 && q.enabled !== false);
    queueOptions.value = enabled.map(q => {
      let n = 0;
      try { n = (JSON.parse(q.members_json || '[]') || []).length; } catch (e) { n = 0; }
      return { value: 'queue:' + q.name, label: t('Queue ') + q.name + ' (' + n + t(' member(s))') };
    });
  } catch (e) { /* 静默——/queues 503 时后端还没配 DB */ }
}

/* 会议室下拉（BIZ 路由：conference:<room>[@<profile>]）。
 * 呼入命中该 target 后由 C 侧单腿接入会议，不产生 B 腿。 */
async function fetchConferenceOptions() {
  try {
    const r = await API.get('/conferences?limit=500&offset=0');
    conferenceOptions.value = (r.items || []).map(c => ({
      value: `conference:${c.name}@${c.profile || 'default'}`,
      label: t('Conference ') + c.name + ' (' + t('max ') + c.max_members + t(' participant(s)') + (c.video ? ' · ' + t('video') : '') + ')',
    }));
  } catch (e) { /* 静默——/conferences 503 或未启用时不影响拨号规则编辑 */ }
}

async function fetchAccountOptions() {
  try {
    const r = await API.get('/balances?limit=500&offset=0');
    accountOptions.value = (r.items || []).map(a => ({
      value: a.account_key,
      label: (a.display_name ? a.display_name + ' (' + a.account_key + ')' : a.account_key)
             + (a.rate_plan_id ? t(' (rate plan #') + a.rate_plan_id + ')' : t(' (global rates)')),
    }));
  } catch (e) { /* 静默——/balances 503 时后端还没配 DB */ }
}

/* 费率组跟随计费账号：读账号上绑定的 rate_plan_id（未绑组 = 0） */
async function fetchAcctPlan() {
  try {
    const ar = await API.get('/balances?limit=500&offset=0');
    const acct = (ar.items || []).find(a => a.account_key === form.value.billing_account);
    acctPlanId.value = acct ? Number(acct.rate_plan_id || 0) : 0;
  } catch (e) { acctPlanId.value = 0; }
  /* 规则级 rate_plan_id 自动同步成账号的组；账号未绑组时保留历史值，保证已存明细仍可回显 */
  if (acctPlanId.value) form.value.rate_plan_id = acctPlanId.value;
  await fetchEntryOptions();
}

/* 按账号绑定的费率组拉明细（前缀 / 方向 / 单价） */
async function fetchEntryOptions() {
  const pid = Number(entryPlanId.value || 0);
  if (!pid) { entryOptions.value = []; return; }
  entryLoading.value = true;
  try {
    const r = await API.get(`/rate-plan-entries?plan_id=${pid}&limit=500&offset=0`);
    entryOptions.value = (r.items || []).map(e => ({
      value: e.id,
      label: `${e.prefix} · ${e.direction === 2 ? t('Inbound') : (e.direction === 1 ? t('Outbound') : t('Both'))}`
             + ` · ${(Number(e.unit_price_uc || 0) / 1000000).toFixed(4)} ${t('CNY')}/${e.bill_inc_s}s`,
    }));
  } catch (e) { entryOptions.value = []; }
  finally { entryLoading.value = false; }
}

/* 只在用户手动换账号时清空已选明细。
   这里必须用 @change 而不是 watch：watch 会在 openEdit() 回填表单后异步触发，
   把刚回填的 rate_entry_id 再清成 0（表现为"选了明细，保存后编辑又变回未选"）。 */
function onBillingAccountChange() {
  form.value.rate_entry_id = 0;
  fetchAcctPlan();
}

/* 本地按 profile 过滤 + 分 */const filteredItems = computed(() =>
  items.value.filter(r => r.profile_name === activeProfile.value)
);
const filteredTotal = computed(() => filteredItems.value.length);
const pagedItems = computed(() => {
  const start = (page.value - 1) * limit.value;
  return filteredItems.value.slice(start, start + limit.value);
});

async function load() {
  // 显式带上 tenant_id：列表与页面作用域一致（client.js 检测到已显式指定就不再自动拼）
  const q = new URLSearchParams({ limit: '500', offset: '0', tenant_id: String(scopeTenant.value) });
  try {
    const r = await API.get(API_PATH + '?' + q.toString());
    items.value = r.items;
    page.value = 1;
  } catch (e) {
    // 加载失败必须被吞掉：onMounted 里未 await 的 load() 抛出会变成 unhandledrejection
    items.value = [];
    ElMessage.error(t('Load failed: ') + (e.message || e));
  }
}
/* 切换页面级租户作用域 → 重新拉列表 */
function onScopeChange() {
  load();
}
async function reloadRules() {
  try {
    const r = await API.post(API_PATH + '/reload');
    ElMessage({
      message: t('Loaded into the C side: ') + r.loaded + t(' rule(s)'),
      type: 'success',
      duration: 3000,
      showClose: true,
    });
    await load();
  } catch (e) {
    ElMessage({
      message: t('Reload failed: ') + e.message,
      type: 'error',
      duration: 4000,
      showClose: true,
    });
  }
}
// 统一 action_json 为 object —— 后端 json_text_as_value 把 DB 里的
// JSON 文本序列化成真正的 object 返回；但 form 内部 v-model 传的是
// JSON 字符串。兼容两种形态避免字段回退默认值（media_mode 变 auto、
// ringback 丢失等）。
function toJsonObj(v) {
  if (v == null || v === '') return {};
  if (typeof v === 'object') return v;       // 后端返回的是 object
  if (typeof v === 'string') {
    try { return JSON.parse(v); } catch { return {}; }
  }
  return {};
}
// 从 action_json 里安全地取出顶层字段，不存在返回DefaultValue
function actGet(action_json, key, def) {
  const o = toJsonObj(action_json);
  return o[key] ?? def;
}
// 把顶层字段安全地 merge 进 action_json（保留未知字段如 ringback）
function actSet(action_json, patches) {
  const o = toJsonObj(action_json);
  Object.assign(o, patches);
  return JSON.stringify(o);
}
// 把 value 统一成 JSON 字符串（保存 payload 用）
function toJsonStr(v) {
  if (v == null) return '';
  if (typeof v === 'string') return v;
  if (typeof v === 'object') return JSON.stringify(v);
  return String(v);
}

function openCreate() {
  form.value = {
    tenant_id: scopeTenant.value,
    name: '',
    profile_name: activeProfile.value,
    src_ip_cidr: activeProfile.value === 'internal' ? RFC1918 : '0.0.0.0/0',
    match_expr: '',
    caller_match: '',
    prio: 1,
    strip: 0,
    dst_override: '',
    target: '',
    rec_action: 0,
    media_mode: 0,
    rec_path_template: '',
    rec_fmt: '',
    /* IMS 三态强制覆盖：0=inherit 1=force on 2=force off */
    force_prack: 0,
    force_precondition: 0,
    force_timer: 0,
    force_gruu: 0,
    /* REQ-DP-TIMEOUT-001：dialplan 规则级 per-call timeout override */
    sched_hangup_s: 0,
    originate_call_timeout_s: 0,
    billing_account: '',
    rate_plan_id: 0,
    rate_entry_id: 0,
    action_json: '{}',
    /* REQ-DP-APP-001: Application 链 JSON 数组 —— C 侧 dp_json_parse_one 解析 */
    app_chain: '[]',
    enabled: true,
    description: '',
  };
  rawMode.action_json = false;
  rawMode.app_chain = false;
  formTab.value = 'base';
  ruleJsonUserEdited.value = false;
  editingId.value = null;
  showModal.value = true;
  fetchAcctPlan();
  // 初始化 ruleJson（等 Vue tick 完 form 已赋值）
  nextTick(() => ruleJsonFromForm());
}
function openEdit(row) {
  const f = { ...row };
  // 从 action_json 里把顶层快捷字段剥出来
  f.dst_override = actGet(row.action_json, 'dst_override', '');
  f.media_mode = Number(actGet(row.action_json, 'media_mode', 0));
  // app_chain 回显：后端 json_text_as_value 序列化成真正数组，
  // form 内部 v-model 期望字符串，统一成 JSON string
  f.app_chain = toJsonStr(row.app_chain || '[]');
  // action_json 也统一成字符串 —— 供 DialplanActionEditor v-model 使用
  f.action_json = toJsonStr(row.action_json || '{}');
  f.rate_plan_id = Number(row.rate_plan_id || 0);
  f.rate_entry_id = Number(row.rate_entry_id || 0);
  form.value = f;
  rawMode.action_json = false;
  rawMode.app_chain = false;
  formTab.value = 'base';
  ruleJsonUserEdited.value = false;
  editingId.value = row.id;
  showModal.value = true;
  /* 回填后按账号绑定组拉明细，不清空 rate_entry_id（fetchAcctPlan 内部会调 fetchEntryOptions） */
  fetchAcctPlan();
  nextTick(() => ruleJsonFromForm());
}
/* profile 切换时智能填Default CIDR（internal→RFC1918 防盗打，external→0.0.0.0/0 外部Gateway） */
function onProfileChange() {
  if (!editingId.value) {
    form.value.src_ip_cidr = form.value.profile_name === 'internal' ? RFC1918 : '0.0.0.0/0';
  }
}
/* 正则Match Expression验证：JS RegExp 编译测试 + 可选号码Match测试。
 * 注：NSBC C 侧用 POSIX ERE，JS 语法与 POSIX ERE 基本兼容，
 * 但反向引用（\1 \2）等高级特性两端支持不同。这里做基础校验，
 * 避免明显拼写Error（未闭合括号/方括号等）。 */
function validateMatchExpr() {
  const expr = form.value.match_expr || '';
  matchTestResult.value = null;
  if (!expr.trim()) {
    matchValid.value = false;
    matchError.value = t('Match expression is empty');
    return;
  }
  try {
    new RegExp(expr);
    matchValid.value = true;
    matchError.value = '';
    // 如果有Test Number，同时跑一下Match
    const tn = matchTestNum.value.trim();
    if (tn) {
      try {
        const re = new RegExp('^(?:' + expr + ')$');
        matchTestResult.value = re.test(tn);
      } catch {
        // 有些合法 POSIX ERE 在 JS 里 ^(?:...)$ 拼接会有问题，
        // 退而求其次直接 test（不加锚）
        try {
          const re2 = new RegExp(expr);
          matchTestResult.value = re2.test(tn);
        } catch {
          matchTestResult.value = null;
        }
      }
    }
  } catch (e) {
    matchValid.value = false;
    matchError.value = e.message || t('Syntax error');
  }
}
async function save() {
  saving.value = true;
  try {
    // ★ 前端必填校验 — name trim 后为空直接拦截，避免打到后端 400
    if (!form.value.name || !form.value.name.trim()) {
      ElMessage.error(t('Rule Name is required'));
      return;
    }
    form.value.name = form.value.name.trim();

    // ★ 如果用户直接编辑了 JSON 并且合法 → 优先用 JSON 作为 payload
    let payload;
    if (ruleJsonUserEdited.value && ruleJsonValid.value) {
      let obj; try { obj = JSON.parse(ruleJson.value); }
      catch { obj = null; }
      if (obj && typeof obj === 'object') {
        // 确保 action_json / app_chain 是字符串（后端 DB 列是 TEXT）
        if (obj.action_json !== undefined && typeof obj.action_json !== 'string')
          obj.action_json = JSON.stringify(obj.action_json);
        if (obj.app_chain !== undefined && typeof obj.app_chain !== 'string')
          obj.app_chain = JSON.stringify(obj.app_chain);
        payload = obj;
      }
    }
    if (!payload) {
      // 费率组跟随账号：保存前再同步一次，避免账户信息异步加载未完成时落 0
      if (acctPlanId.value) form.value.rate_plan_id = acctPlanId.value;
      // 回退：用 form 结构化字段（走原来的 merge 逻辑）
      payload = { ...form.value };
      payload.action_json = actSet(payload.action_json, {
        dst_override: payload.dst_override || '',
        media_mode: payload.media_mode ?? 0,
      });
      delete payload.dst_override;
      delete payload.media_mode;
    }
    if (editingId.value) await API.put(API_PATH + '/' + editingId.value, payload);
    else await API.post(API_PATH, payload);
    showModal.value = false;
    await load();
  } catch (e) { ElMessage.error(t('Save failed: ') + e.message); }
  finally { saving.value = false; }
}
async function del(id) {
  try {
    await API.del(API_PATH + '/' + id);
    await load();
  } catch (e) { ElMessage.error(t('Delete failed: ') + e.message); }
}

/* 顶栏切换全局租户作用域 → 页面级作用域跟着走，列表重新拉 */
function onGlobalTenantChanged(e) {
  const id = Number(e.detail) || API.tenantId();
  if (id !== scopeTenant.value) { scopeTenant.value = id; load(); }
}
onMounted(() => {
  load(); fetchTrunkOptions(); fetchGatewayOptions(); fetchQueueOptions(); fetchConferenceOptions(); fetchTenants(); fetchAccountOptions();
  window.addEventListener('nsbc-tenant-changed', onGlobalTenantChanged);
});
onBeforeUnmount(() => window.removeEventListener('nsbc-tenant-changed', onGlobalTenantChanged));
</script>
