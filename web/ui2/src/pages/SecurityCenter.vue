<template>
  <div>
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-shield-halved"></i></span><h2 class="ui-page-title">{{ t('Security Center') }}
      </h2>
    </div>

    <el-tabs v-model="tab">

      <!-- ================ Tab 1: Dynamic Ban ================ -->
      <el-tab-pane :label="t('🚫 Dynamic Ban')" name="bans">
        <div class="flex items-center justify-between mb-3">
          <el-input v-model="query" :placeholder="t('Search IP (wildcard e.g. 8.10.*)')"
            size="small" style="width:280px" clearable
            @keyup.enter="reload" @clear="reload">
            <template #prefix><i class="fa-solid fa-magnifying-glass text-gray-400"></i></template>
          </el-input>
          <div class="flex items-center gap-2">
            <el-button size="small" type="primary" :disabled="!missingFwIps.length"
              @click="fwSyncMissing" :title="t('Push') + ' ' + missingFwIps.length + ' ' + t('core-banned IP(s) to nftables')">
              <i class="fa-solid fa-fire"></i> {{ t('Sync Missing to FW') }} ({{ missingFwIps.length }})
            </el-button>
            <el-button size="small" type="primary" @click="reload">
              <i class="fa-solid fa-magnifying-glass"></i> {{ t('Search') }}
            </el-button>
            <el-button size="small" @click="fullReload">
              <i class="fa-solid fa-rotate"></i> {{ t('Refresh All') }}
            </el-button>
          </div>
        </div>

        <el-alert type="info" :closable="false" class="mb-3"
          :title="t('Auto-ban when the same IP hits the REGISTER auth failure threshold within the counting window; while banned its REGISTER/INVITE are silently dropped. Observing = count below threshold; it unbans automatically once the remaining time reaches zero. Click Unban to clear it immediately. nsbc-web snapshots the active ban list to disk every 60s (security_bans.json) and re-arms bans on nsbcd / nsbc-web restart, so active bans survive restarts. Observing counters reset on restart (expected fail2ban behavior).')" />

        <!-- 错误横幅独立于表格：/security/bans 与 /security/firewall 是两路独立请求，
             只想屏蔽掉那一路出错时，bans 的真实数据仍要看得见。
             同时：有 error 时不再显示「无封禁记录」——那正是后端挂了时的误导。 -->
        <div v-if="error && !loading" class="text-red-500 py-2 mb-2 text-center">⚠ {{ error }}</div>
        <div v-if="loading" class="text-gray-400 py-8 text-center">{{ t('Loading......') }}</div>

        <!-- ============ 动态封禁三个子 Tab：手工封禁 / 自动封禁 / 观察中 ============
             数量多时三部分各自独立成 Tab，避免垂直堆叠导致后续分组完全看不到。 -->
        <el-tabs v-if="!loading" v-model="banSubTab">

          <!-- ---------- 子 Tab 1：手工封禁（blacklist deny ip_cidr，永久） ---------- -->
          <el-tab-pane name="manual">
            <template #label>
              <i class="fa-solid fa-user-lock text-red-500 mr-1"></i>
              {{ t('Manual Permanent Ban') }} ({{ manualFiltered.length }})
            </template>

            <!-- Manual permanent ban (supports CIDR subnet) -->
            <el-card shadow="never" class="border mb-3">
              <div class="flex items-center justify-between mb-2">
                <div class="flex items-center gap-2 font-semibold text-sm">
                  <i class="fa-solid fa-user-pen text-red-500"></i>
                  {{ t('Manual Permanent Ban (supports CIDR)') }}
                </div>
                <el-tooltip placement="top" effect="dark"
                  :content="t('Writes a permanent deny rule: applies at core fence + nftables, never expires until you unban. Pick a mask to ban a whole subnet.')">
                  <i class="fa-solid fa-circle-question text-gray-400 cursor-help"></i>
                </el-tooltip>
              </div>
              <div class="flex items-end gap-2">
                <div class="flex-1">
                  <label class="text-xs text-gray-500 block mb-1">{{ t('IP Address') }}</label>
                  <el-input v-model="banIp" size="small" :placeholder="t('e.g. 40.124.187.47')" clearable />
                </div>
                <div style="width:170px">
                  <label class="text-xs text-gray-500 block mb-1">{{ t('Mask (CIDR)') }}</label>
                  <el-select v-model="banMask" size="small" style="width:100%">
                    <el-option :label="t('/32 single host')" value="32"></el-option>
                    <el-option :label="t('/24 256 hosts')" value="24"></el-option>
                    <el-option :label="t('/16 65536 hosts')" value="16"></el-option>
                    <el-option :label="t('/8 16.7M hosts')" value="8"></el-option>
                  </el-select>
                </div>
                <div>
                  <el-button size="small" type="danger" :loading="banSending"
                    :disabled="!banIp" @click="manualBan">
                    <i class="fa-solid fa-ban"></i> {{ t('Ban Forever') }}
                  </el-button>
                </div>
              </div>
              <div v-if="banPreview" class="text-xs text-gray-500 mt-2">
                {{ t('Target') }}：<span class="font-mono text-red-600">{{ banPreview }}</span>
                <span class="ml-1 text-gray-400">· {{ t('permanent until unban') }}</span>
              </div>
            </el-card>

            <div class="flex items-center gap-2 mb-2 mt-1">
              <span class="text-xs text-gray-500">{{ t('CIDR rules that never expire while enabled') }}</span>
            </div>
            <el-table v-if="manualFiltered.length" :data="manualFiltered" size="small" border>
              <el-table-column :label="t('IP / CIDR')" min-width="170">
                <template #default="{ row }">
                  <span class="font-mono">{{ row.value }}</span>
                </template>
              </el-table-column>
              <el-table-column :label="t('Geo')" min-width="140">
                <template #default="{ row }">
                  <span class="text-gray-600">{{ geoTexts[netAddr(row.value)] || '-' }}</span>
                </template>
              </el-table-column>
              <el-table-column :label="t('Created')" width="170">
                <template #default="{ row }">{{ row.created_at }}</template>
              </el-table-column>
              <el-table-column :label="t('Action')" width="120" align="center">
                <template #default="{ row }">
                  <el-popconfirm :title="t('Unban') + ' ' + row.value + ' ?'"
                    :confirm-button-text="t('Unban')" :cancel-button-text="t('Cancel')"
                    @confirm="unbanManual(row)">
                    <template #reference>
                      <el-button size="small" type="danger" plain>
                        <i class="fa-solid fa-user-xmark"></i> {{ t('Unban') }}
                      </el-button>
                    </template>
                  </el-popconfirm>
                </template>
              </el-table-column>
            </el-table>
            <div v-else class="text-gray-400 text-sm py-3 text-center mb-1">
              <i class="fa-solid fa-circle-check"></i> {{ t('No manual permanent bans') }}
            </div>
          </el-tab-pane>

          <!-- ---------- 子 Tab 2：自动封禁（fail2ban 达阈值，state=ban） ---------- -->
          <el-tab-pane name="auto">
            <template #label>
              <i class="fa-solid fa-robot text-orange-500 mr-1"></i>
              {{ t('Auto Ban') }} ({{ autoBannedFiltered.length }})
            </template>

            <div class="flex items-center gap-2 mb-2 mt-1">
              <span class="text-xs text-gray-500">{{ t('IPs currently dropped at core + nftables') }}</span>
            </div>
            <el-table v-if="autoBannedFiltered.length" :data="autoBannedFiltered" size="small" border>
              <el-table-column :label="t('IP Address')" min-width="150">
                <template #default="{ row }">
                  <span class="font-mono">{{ row.ip }}</span>
                </template>
              </el-table-column>
              <el-table-column :label="t('Geo')" min-width="140">
                <template #default="{ row }">
                  <span class="text-gray-600">{{ geoTexts[row.ip] || '-' }}</span>
                </template>
              </el-table-column>
              <el-table-column :label="t('State')" width="100">
                <template #default="{ row }">
                  <el-tag type="danger" size="small">{{ t('Banned') }}</el-tag>
                </template>
              </el-table-column>
              <el-table-column :label="t('Fails')" width="90" align="center">
                <template #default="{ row }">{{ row.fails }}</template>
              </el-table-column>
              <el-table-column :label="t('Remaining')" width="110" align="center">
                <template #default="{ row }">
                  <span class="text-red-600 font-mono">{{ fmtDur(row.remaining_s) }}</span>
                </template>
              </el-table-column>
              <el-table-column :label="t('Last Activity')" width="110" align="center">
                <template #default="{ row }">{{ row.act_ago_s }} {{ t('s ago') }}</template>
              </el-table-column>
              <el-table-column :label="t('Core Ban')" width="90" align="center">
                <template #default="{ row }">
                  <el-tag type="danger" size="small">
                    <i class="fa-solid fa-lock"></i> {{ t('Core') }}
                  </el-tag>
                </template>
              </el-table-column>
              <el-table-column :label="t('nftables FW')" width="110" align="center">
                <template #default="{ row }">
                  <el-tag v-if="fwIps.includes(row.ip)" type="success" size="small" effect="light">
                    <i class="fa-solid fa-shield-halved"></i> {{ t('Synced') }}
                  </el-tag>
                  <el-tag v-else type="warning" size="small" effect="light">
                    <i class="fa-solid fa-triangle-exclamation"></i> {{ t('Missing') }}
                  </el-tag>
                </template>
              </el-table-column>
              <el-table-column :label="t('Action')" min-width="260" align="center">
                <template #default="{ row }">
                  <el-popconfirm :title="unbanTitle(row)"
                    :confirm-button-text="t('Unban')" :cancel-button-text="t('Cancel')"
                    @confirm="unban(row.ip)">
                    <template #reference>
                      <el-button size="small" type="danger" plain>
                        <i class="fa-solid fa-user-xmark"></i> {{ t('Unban') }}
                      </el-button>
                    </template>
                  </el-popconfirm>
                  <el-button v-if="fwIps.includes(row.ip)"
                    size="small" type="warning" plain
                    @click="fwDelFor(row.ip)">
                    <i class="fa-solid fa-shield"></i> {{ t('Remove FW') }}
                  </el-button>
                  <el-button v-else
                    size="small" type="primary" plain
                    @click="fwAddFor(row.ip)">
                    <i class="fa-solid fa-fire"></i> {{ t('Push FW') }}
                  </el-button>
                </template>
              </el-table-column>
            </el-table>
            <div v-else class="text-gray-400 text-sm py-3 text-center mb-3">
              <i class="fa-solid fa-circle-check"></i> {{ t('No auto-banned IPs right now') }}
            </div>

            <!-- 自动封禁分页器（手工封禁为全量；搜索时不分页） -->
            <div v-if="!query.trim() && banTotal > banLimit" class="flex justify-end pt-2">
              <el-pagination
                v-model:current-page="banPage"
                :page-size="banLimit"
                :total="banTotal"
                layout="total, prev, pager, next"
                small
                background
                @current-change="load"
              ></el-pagination>
            </div>
          </el-tab-pane>

          <!-- ---------- 子 Tab 3：观察中（命中计数未达阈值，state=watch） ---------- -->
          <el-tab-pane name="observe">
            <template #label>
              <i class="fa-solid fa-eye text-yellow-500 mr-1"></i>
              {{ t('Observing') }} ({{ observingFiltered.length }})
            </template>

            <div class="flex items-center gap-2 mb-2 mt-1">
              <span class="text-xs text-gray-500">{{ t('Below threshold, not banned yet') }}</span>
            </div>
            <el-table v-if="observingFiltered.length" :data="observingFiltered" size="small" border>
              <el-table-column :label="t('IP Address')" min-width="150">
                <template #default="{ row }">
                  <span class="font-mono">{{ row.ip }}</span>
                </template>
              </el-table-column>
              <el-table-column :label="t('Geo')" min-width="140">
                <template #default="{ row }">
                  <span class="text-gray-600">{{ geoTexts[row.ip] || '-' }}</span>
                </template>
              </el-table-column>
              <el-table-column :label="t('State')" width="100">
                <template #default="{ row }">
                  <el-tag type="warning" size="small">{{ t('Observing') }}</el-tag>
                </template>
              </el-table-column>
              <el-table-column :label="t('Fails')" width="90" align="center">
                <template #default="{ row }">{{ row.fails }}</template>
              </el-table-column>
              <el-table-column :label="t('Remaining')" width="110" align="center">
                <template #default="{ row }"><span class="text-gray-300">-</span></template>
              </el-table-column>
              <el-table-column :label="t('Last Activity')" width="110" align="center">
                <template #default="{ row }">{{ row.act_ago_s }} {{ t('s ago') }}</template>
              </el-table-column>
              <el-table-column :label="t('Core Ban')" width="90" align="center">
                <template #default="{ row }">
                  <el-tag type="warning" size="small">{{ t('Observe') }}</el-tag>
                </template>
              </el-table-column>
              <el-table-column :label="t('nftables FW')" width="110" align="center">
                <template #default="{ row }"><span class="text-gray-300">-</span></template>
              </el-table-column>
              <el-table-column :label="t('Action')" min-width="260" align="center">
                <template #default="{ row }">
                  <!-- 主按钮默认 /32 永久封；点右侧箭头可选子网掩码（IP 已自动带入，无需手输） -->
                  <el-dropdown split-button type="danger" size="small" trigger="click"
                    @click="manualBanFor(row.ip, '32')"
                    @command="(m) => manualBanFor(row.ip, m)">
                    <i class="fa-solid fa-ban"></i> {{ t('Ban Now') }}
                    <template #dropdown>
                      <el-dropdown-menu>
                        <el-dropdown-item command="32">{{ t('/32 single host') }}</el-dropdown-item>
                        <el-dropdown-item command="24">{{ t('/24 256 hosts') }}</el-dropdown-item>
                        <el-dropdown-item command="16">{{ t('/16 65536 hosts') }}</el-dropdown-item>
                        <el-dropdown-item command="8">{{ t('/8 16.7M hosts') }}</el-dropdown-item>
                      </el-dropdown-menu>
                    </template>
                  </el-dropdown>
                  <el-button size="small" type="warning" plain class="ml-2"
                    @click="fwAddFor(row.ip)">
                    <i class="fa-solid fa-shield-halved"></i> {{ t('FW Only') }}
                  </el-button>
                  <el-popconfirm v-if="row.fails > 0"
                    :title="t('Clear fail counts for ') + row.ip + '?'"
                    :confirm-button-text="t('Clear')" :cancel-button-text="t('Cancel')"
                    @confirm="clearCounts(row.ip)">
                    <template #reference>
                      <el-button size="small" plain>
                        <i class="fa-solid fa-eraser"></i> {{ t('Clear') }}
                      </el-button>
                    </template>
                  </el-popconfirm>
                </template>
              </el-table-column>
            </el-table>
            <div v-else class="text-gray-400 text-sm py-3 text-center">
              <i class="fa-solid fa-shield"></i> {{ t('No observing IPs below threshold') }}
            </div>
          </el-tab-pane>
        </el-tabs>
      </el-tab-pane>

      <!-- ================ Tab 2: Fence Rules ================ -->
      <el-tab-pane :label="t('🛡️ Fence Rules')" name="fence">
        <div class="flex items-center justify-between mb-3">
          <div class="flex items-center gap-3">
            <el-radio-group v-model="blKind" size="small" @change="blPage = 1; loadBl()">
              <el-radio-button value="">{{ t('All (filter)') }}</el-radio-button>
              <el-radio-button value="deny">{{ t('Blacklist (deny)') }}</el-radio-button>
              <el-radio-button value="allow">{{ t('Whitelist (allow)') }}</el-radio-button>
            </el-radio-group>
            <el-radio-group v-model="blType" size="small" @change="blPage = 1; loadBl()">
              <el-radio-button value="">{{ t('All (filter)') }}</el-radio-button>
              <el-radio-button value="ip_cidr">{{ t('IP CIDR') }}</el-radio-button>
              <el-radio-button value="ua">{{ t('UA') }}</el-radio-button>
              <el-radio-button value="called_prefix">{{ t('Called Prefix') }}</el-radio-button>
              <el-radio-button value="caller_prefix">{{ t('Caller Prefix') }}</el-radio-button>
            </el-radio-group>
            <el-input
              v-model="blKeyword"
              size="small"
              style="width:240px"
              :placeholder="t('Search value/notes...')"
              clearable
              @keyup.enter="blPage = 1; loadBl()"
              @clear="blPage = 1; loadBl()"
            >
              <template #prefix><i class="fa-solid fa-magnifying-glass text-gray-400"></i></template>
            </el-input>
            <el-button size="small" type="primary" @click="blPage = 1; loadBl()">{{ t('Search') }}</el-button>
          </div>
          <div class="flex items-center gap-2">
            <el-button size="small" @click="blPage = 1; loadBl()">
              <i class="fa-solid fa-rotate"></i> {{ t('Refresh') }}
            </el-button>
            <el-button size="small" type="primary" @click="openAdd">
              <i class="fa-solid fa-plus"></i> {{ t('New Rule') }}
            </el-button>
          </div>
        </div>

        <el-alert type="warning" :closable="false" class="mb-3"
          :title="t('3-layer NIP fence — deny rules silently drop on match (no SIP reply); allow rules only pass on match. Priority: method disable → deny allow → allowlist miss → deny hit → pass.After save, auto-push to nsbcd; takes effect immediately。')" />

        <div v-if="blLoading" class="text-gray-400 py-8 text-center">{{ t('Loading......') }}</div>
        <div v-else-if="blError" class="text-red-500 py-8 text-center">⚠ {{ blError }}</div>
        <div v-else-if="!blRows.length" class="text-gray-400 py-8 text-center">
          <i class="fa-solid fa-circle-check text-2xl mb-2 block text-green-500"></i>
          {{ t('No fence rules') }}
        </div>
        <el-table v-else :data="blRows" size="small" border>
          <el-table-column :label="t('Mode')" width="100">
            <template #default="{ row }">
              <el-tag v-if="row.kind === 'allow'" type="success" size="small">{{ t('ALLOW') }}</el-tag>
              <el-tag v-else type="danger" size="small">{{ t('DENY') }}</el-tag>
            </template>
          </el-table-column>
          <el-table-column :label="t('Type')" width="110">
            <template #default="{ row }">
              <el-tag v-if="row.rule_type === 'ip_cidr'" type="info" size="small">{{ t('IP CIDR') }}</el-tag>
              <el-tag v-else-if="row.rule_type === 'ua'" type="warning" size="small">{{ t('UA') }}</el-tag>
              <el-tag v-else-if="row.rule_type === 'called_prefix'" type="" size="small">{{ t('Called Prefix') }}</el-tag>
              <el-tag v-else type="" size="small">{{ t('Caller Prefix') }}</el-tag>
            </template>
          </el-table-column>
          <el-table-column :label="t('Value')" min-width="200">
            <template #default="{ row }">
              <span class="font-mono">{{ row.value }}</span>
            </template>
          </el-table-column>
          <el-table-column :label="t('Notes')" min-width="120" show-overflow-tooltip>
            <template #default="{ row }">{{ row.comment || '-' }}</template>
          </el-table-column>
          <el-table-column :label="t('Enabled')" width="80" align="center">
            <template #default="{ row }">
              <!-- ★ enabled 后端返回布尔（SecurityBlacklist 挂了 bool_i64::serialize），
                   用 `row.enabled === 1` 判断会让已启用的规则恒显示为「关」
                   （true === 1 为 false）⇒ 用真值判断，兼容布尔与 0/1 两种形态。 -->
              <el-switch :model-value="!!row.enabled" size="small"
                @change="(v) => toggleBl(row, v)" />
            </template>
          </el-table-column>
          <el-table-column :label="t('Created')" width="170">
            <template #default="{ row }">{{ row.created_at }}</template>
          </el-table-column>
          <el-table-column :label="t('Action')" width="90" align="center">
            <template #default="{ row }">
              <el-popconfirm :title="t('Delete rule') + ' ' + row.value + '？'"
                :confirm-button-text="t('Delete')" :cancel-button-text="t('Cancel')"
                @confirm="removeBl(row.id)">
                <template #reference>
                  <el-button size="small" type="danger" plain>{{ t('Delete') }}</el-button>
                </template>
              </el-popconfirm>
            </template>
          </el-table-column>
        </el-table>
        <!-- Blacklist 分页器 -->
        <div v-if="blTotal > blLimit" class="flex justify-end pt-2">
          <el-pagination
            v-model:current-page="blPage"
            :page-size="blLimit"
            :total="blTotal"
            layout="total, prev, pager, next"
            small
            background
            @current-change="loadBl"
          ></el-pagination>
        </div>

        <!-- New Rule dialog -->
        <el-dialog v-model="dlgVisible" :title="t('New Fence Rule')" width="480px">
          <el-form tag="div" label-width="90px">
            <el-form-item :label="t('Mode')">
              <el-radio-group v-model="form.kind">
                <el-radio value="deny">{{ t('Blacklist (match → drop)') }}</el-radio>
                <el-radio value="allow">{{ t('Whitelist (match → allow)') }}</el-radio>
              </el-radio-group>
            </el-form-item>
            <el-form-item :label="t('Type')">
              <el-select v-model="form.type" style="width:200px">
                <el-option :label="t('IP CIDR')" value="ip_cidr"></el-option>
                <el-option :label="t('UA Substring')" value="ua"></el-option>
                <el-option :label="t('Called Prefix')" value="called_prefix"></el-option>
                <el-option :label="t('Caller Prefix')" value="caller_prefix"></el-option>
              </el-select>
            </el-form-item>
            <el-form-item :label="valueLabel">
              <el-input v-model="form.value" :placeholder="valuePlaceholder"></el-input>
            </el-form-item>
            <el-form-item :label="t('Notes')">
              <el-input v-model="form.comment" maxlength="64"
                :placeholder="t('Optional')" />
            </el-form-item>
            <el-form-item :label="t('Enable')">
              <el-switch v-model="form.enabled" />
            </el-form-item>
          </el-form>
          <template #footer>
            <el-button @click="dlgVisible = false">{{ t('Cancel') }}</el-button>
            <el-button type="primary" :loading="saving" @click="saveBl">{{ t('Save') }}</el-button>
          </template>
        </el-dialog>
      </el-tab-pane>

      <!-- ================ Tab 3: Global Config ================ -->
      <el-tab-pane :label="t('⚙️ Global Config')" name="config">
        <div v-if="cfgLoading" class="text-gray-400 py-8 text-center">{{ t('Loading......') }}</div>
        <div v-else-if="cfgError" class="text-red-500 py-8 text-center">⚠ {{ cfgError }}</div>
        <div v-else class="space-y-5">

          <!-- fence_mode -->
          <el-card shadow="never" class="border">
            <template #header>
              <div class="flex items-center gap-2 font-semibold">
                <i class="fa-solid fa-layer-group"></i> {{ t('Fence Mode') }}
              </div>
            </template>
            <div class="flex items-center justify-between">
              <div>
                <div class="text-sm font-medium">fence_mode</div>
                <div class="text-xs text-gray-500 mt-1">
                  {{ t('performance (0): skip fence check (UA / number prefix / method block / allowlist); auto-ban and reactor-level IP drop still apply；') }}
                  {{ t('security (1): full fence check (recommended)') }}
                </div>
              </div>
              <el-switch
                :model-value="cfg.fence_mode === 1"
                active-text="security" inactive-text="performance"
                inline-prompt
                @change="(v) => (cfg.fence_mode = v ? 1 : 0)"
              />
            </div>
          </el-card>

          <!-- method_blocked -->
          <el-card shadow="never" class="border">
            <template #header>
              <div class="flex items-center gap-2 font-semibold">
                <i class="fa-solid fa-ban"></i> {{ t('Disable SIP Methods') }}
              </div>
            </template>
            <div class="text-xs text-gray-500 mb-3">
              {{ t('Requests matching disabled methods are silently dropped. Bitmap (1<<(idx-1)), 0=allow.') }}
            </div>
            <div class="grid grid-cols-4 gap-3">
              <el-checkbox v-for="m in methodList" :key="m.name"
                :model-value="isMethodSet(cfg.method_blocked, m.bit)"
                @change="(v) => toggleMethod(m.bit, v)"
              >{{ m.name }}
                <span class="text-gray-400 text-xs ml-1">0x{{ m.bit.toString(16) }}</span>
              </el-checkbox>
            </div>
            <div class="mt-3 text-sm">
              {{ t('Current bitmap') }}：<span class="font-mono text-red-500">0x{{ cfg.method_blocked.toString(16) }}</span>
            </div>
            <div class="mt-1 text-xs text-gray-400">
              {{ t('Effective scope: only REGISTER / INVITE / OPTIONS are checked at the SIP entry point; other methods currently have no fence check-point.') }}
            </div>
          </el-card>

          <!-- fail2ban 五维 -->
          <el-card shadow="never" class="border">
            <template #header>
              <div class="flex items-center gap-2 font-semibold">
                <i class="fa-solid fa-triangle-exclamation"></i> {{ t('Auto-Ban (fail2ban)') }}
              </div>
            </template>

            <div class="flex items-center justify-between mb-4">
              <div>
                <div class="text-sm font-medium">auto_ban</div>
                <div class="text-xs text-gray-500 mt-1">
                  {{ t('REGISTER auth failures reaching the threshold within the counting window → the IP is banned automatically; while banned its REGISTER/INVITE are silently dropped') }}
                </div>
              </div>
              <el-switch
                :model-value="cfg.auto_ban === 1"
                active-text="ON" inactive-text="OFF"
                inline-prompt
                @change="(v) => (cfg.auto_ban = v ? 1 : 0)"
              />
            </div>

            <div class="grid grid-cols-2 md:grid-cols-3 gap-4">
              <div>
                <label class="text-xs text-gray-500 block mb-1">
                  <i class="fa-solid fa-crosshairs text-orange-500 mr-1"></i>
                  {{ t('Fail threshold (count / window)') }}
                </label>
                <el-input-number v-model="cfg.authfail_threshold"
                  :min="1" :max="1000" :step="1" size="small"
                  style="width:100%" />
                <div class="text-xs text-gray-400 mt-1">{{ t('1–1000, default 5') }}</div>
              </div>
              <div>
                <label class="text-xs text-gray-500 block mb-1">
                  <i class="fa-solid fa-clock text-blue-500 mr-1"></i>
                  {{ t('Counting window (s)') }}
                </label>
                <el-input-number v-model="cfg.authfail_window_s"
                  :min="1" :max="86400" :step="10" size="small"
                  style="width:100%" />
                <div class="text-xs text-gray-400 mt-1">{{ t('1–86400, default 60') }}</div>
              </div>
              <div>
                <label class="text-xs text-gray-500 block mb-1">
                  <i class="fa-solid fa-hourglass-half text-red-500 mr-1"></i>
                  {{ t('Ban duration (s)') }}
                </label>
                <el-input-number v-model="cfg.ban_duration_s"
                  :min="1" :max="604800" :step="60" size="small"
                  style="width:100%" />
                <div class="text-xs text-gray-400 mt-1">{{ t('1–604800 (7d), default 3600') }}</div>
              </div>
              <div>
                <label class="text-xs text-gray-500 block mb-1">
                  <i class="fa-solid fa-gauge-high text-purple-500 mr-1"></i>
                  {{ t('REGISTER rate limit (count / window)') }}
                </label>
                <el-input-number v-model="cfg.ratelimit_regs"
                  :min="1" :max="1000" :step="1" size="small"
                  style="width:100%" />
                <div class="text-xs text-gray-400 mt-1">{{ t('1–1000, default 20') }}</div>
              </div>
              <div>
                <label class="text-xs text-gray-500 block mb-1">
                  <i class="fa-solid fa-clock text-blue-500 mr-1"></i>
                  {{ t('Rate window (s)') }}
                </label>
                <el-input-number v-model="cfg.ratelimit_window_s"
                  :min="1" :max="3600" :step="5" size="small"
                  style="width:100%" />
                <div class="text-xs text-gray-400 mt-1">{{ t('1–3600, default 60') }}</div>
              </div>
            </div>

            <el-alert type="warning" :closable="false" class="mt-4"
              :title="t('When it takes effect: after saving, nsb-web pushes to nsbcd immediately (security.blacklist.reload <json>) and the C side swaps it atomically — new REGISTERs use the new threshold right away, while IPs already in the ban or observing counters are unaffected.')" />
          </el-card>

          <div class="flex justify-end gap-2">
            <el-button size="small" @click="loadCfg">{{ t('Reload') }}</el-button>
            <el-button size="small" type="primary" :loading="cfgSaving" @click="saveCfg">
              <i class="fa-solid fa-floppy-disk"></i> {{ t('Save & Push to Core') }}
            </el-button>
          </div>
        </div>
      </el-tab-pane>

      <!-- Tab 4: Firewall (nftables kernel DROP) -->
      <el-tab-pane :label="t('Firewall (nftables)')" name="fw">
        <div class="flex items-center justify-between mb-3">
          <div class="text-sm text-gray-500">
            {{ t('nftables table') }} <span class="font-mono">inet nsbc_ban</span> -
            {{ t('kernel DROP at NIC. Auto-sync every 60s from core ban list.') }}
          </div>
          <div class="flex items-center gap-2">
            <el-button size="small" @click="loadFw">
              <i class="fa-solid fa-rotate"></i> {{ t('Refresh') }}
            </el-button>
            <el-button size="small" type="primary" :loading="fwSyncing"
              @click="fwSync">
              <i class="fa-solid fa-arrows-rotate"></i> {{ t('Sync From Core') }}
            </el-button>
          </div>
        </div>

        <div v-if="fwLoading" class="text-gray-400 py-8 text-center">{{ t('Loading...') }}</div>
        <div v-else-if="fwError" class="text-red-500 py-8 text-center">{{ t('Error') }}: {{ fwError }}</div>
        <div v-else-if="!fwIps || !fwIps.length" class="text-gray-400 py-8 text-center">
          {{ t('nftables ban set is empty') }}
        </div>
        <el-table v-else :data="fwIps" size="small" border>
          <el-table-column :label="t('IP Address')" min-width="180">
            <template #default="{ row }">
              <span class="font-mono">{{ row }}</span>
            </template>
          </el-table-column>
          <el-table-column :label="t('Action')" width="120" align="center">
            <template #default="{ row }">
              <el-button size="small" type="danger" plain
                @click="fwDel(row)">{{ t('Remove') }}</el-button>
            </template>
          </el-table-column>
        </el-table>

        <div v-if="missingFwIps && missingFwIps.length" class="mt-3 text-xs text-yellow-600">
          <i class="fa-solid fa-triangle-exclamation"></i>
          {{ missingFwIps.length }} {{ t('core-banned IP(s) missing from nftables - click "Sync From Core".') }}
        </div>

        <!-- manually add to nftables only (pre-block before auto-ban threshold) -->
        <el-card shadow="never" class="border mt-4">
          <div class="flex items-center gap-2 font-semibold text-sm mb-2">
            <i class="fa-solid fa-circle-plus text-blue-500"></i>
            {{ t('Add to nftables only (pre-block, skips core)') }}
          </div>
          <div class="flex items-end gap-2">
            <div class="flex-1">
              <el-input v-model="fwAddIp" size="small" :placeholder="t('e.g. 1.2.3.4')" clearable />
            </div>
            <el-button size="small" type="primary" :loading="fwAdding"
              :disabled="!fwAddIp" @click="fwAdd">
              <i class="fa-solid fa-plus"></i> {{ t('Add') }}
            </el-button>
          </div>
          <div class="text-xs text-yellow-600 mt-2">
            {{ t('This does NOT create a core ban entry - will NOT survive auto-sync (60s).') }}
            {{ t('Use "Ban Now" in Tab 1 to block at both layers.') }}
          </div>
        </el-card>
      </el-tab-pane>

    </el-tabs>
  </div>
</template>

<script setup>
// 安全中心 1:1 复刻自旧版 web/static/js/pages-security.js
//   Tab 1 动态封禁（fail2ban）  Tab 2 围栏规则（黑白名单）
//   Tab 3 全局配置（fence_mode / method_blocked / fail2ban 五维）
//   Tab 4 防火墙（nftables 内核 DROP）
import { ref, reactive, computed, onMounted, onBeforeUnmount } from 'vue';
import { ElMessage } from 'element-plus';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const tab = ref('bans');

// ============ Tab 1: Dynamic Ban ============
const rows = ref([]), loading = ref(false), error = ref(null);
const query = ref('');
const banPage = ref(1), banLimit = ref(50), banTotal = ref(0);
const banSubTab = ref('manual');     // 子 Tab：manual / auto / observe
let timer = null;

// ---------- 模糊搜索匹配器 ----------
// 支持 * 通配（任意字符序列）与 ? 单字符，例：8.10.* 只匹配 8.10 打头的 IP；
// 无通配符号时退化为「子串包含」，与后端 security.ban.list 的 strstr 语义一致。
function makeMatcher(pattern) {
  const p = String(pattern || '').trim();
  if (!p) return () => true;
  if (!p.includes('*') && !p.includes('?')) {
    return (ip) => String(ip || '').includes(p);
  }
  const escaped = p
    .replace(/[.+^${}()|[\]\\]/g, '\\$&')
    .replace(/\*/g, '.*')
    .replace(/\?/g, '.');
  let re = null;
  try { re = new RegExp('^' + escaped + '$'); } catch (_) { re = null; }
  return re ? (ip) => re.test(String(ip || '')) : (ip) => String(ip || '').includes(p);
}

// ---------- IP 归属地解析（geo）----------
// 设计要点（参考同类工具 fail2ban-dashboard / pfblockerng 的通用做法）：
//   1) 归属地由后端同源接口 /security/geo?ip= 代查并缓存（国内免费 IP 归属地
//      接口都不返回 CORS 头，浏览器直连必被拦；服务器在国内，出网正常）；
//   2) 内存缓存（Map<ip, text>），相同 IP 不重复请求；
//   3) 去重并发：本批 IP 只发尚未解析的部分，失败兜底为 '-'；
//   4) 内网/回环/保留地址本地直接给出语义化标签，不发请求；
//   5) 解析是异步的，第一次渲染先用 '-'，等结果回来再回填，不阻塞主表格。
const geoCache = new Map();          // ip -> "上海市" / "法国斯特拉斯堡" / '-'
const geoInflight = new Set();        // 正在解析中的 ip，避免重复并发
const geoTexts = ref({});            // 响应式 { ip: text }，用于模板渲染

function isPrivateIp(ip) {
  if (!ip) return true;
  const v4 = ip.split('.');
  if (v4.length === 4) {
    const o1 = Number(v4[0]);
    if (o1 === 10) return true;
    if (o1 === 127) return true;
    if (o1 === 172 && Number(v4[1]) >= 16 && Number(v4[1]) <= 31) return true;
    if (o1 === 192 && v4[1] === '168') return true;
    if (o1 === 169 && v4[1] === '254') return true;
    if (o1 === 0) return true;
  }
  if (ip.startsWith('fc') || ip.startsWith('fd') || ip.startsWith('fe80') || ip === '::1') return true;
  return false;
}

async function resolveGeo(ip) {
  if (!ip) return;
  if (geoCache.has(ip)) {
    geoTexts.value = { ...geoTexts.value, [ip]: geoCache.get(ip) };
    return;
  }
  if (isPrivateIp(ip)) {
    const text = t('private / local');
    geoCache.set(ip, text);
    geoTexts.value = { ...geoTexts.value, [ip]: text };
    return;
  }
  if (geoInflight.has(ip)) return;
  geoInflight.add(ip);
  let text = '-';
  try {
    // 同源后端代查（国内免费接口不开 CORS，浏览器直连必失败）
    const r = await API.get('/security/geo?ip=' + encodeURIComponent(ip));
    if (r && r.location) text = r.location;
  } catch (_) { /* 后端暂不可达：保留 '-'，下次轮询再试 */ }
  finally {
    geoCache.set(ip, text);
    geoTexts.value = { ...geoTexts.value, [ip]: text };
    geoInflight.delete(ip);
  }
}

// 批量触发：对当前行里所有未解析 IP 去重并发解析（最多并发 4）
// 每个请求都会在后端 spawn_blocking 里发一次 TCP 查询，并发压低可避免瞬时线程/外网压力。
async function resolveGeoBatch(ips) {
  const todo = [...new Set(ips)].filter((ip) => ip && !geoCache.has(ip) && !geoInflight.has(ip));
  if (!todo.length) return;
  const CONC = 4;
  let idx = 0;
  async function worker() {
    while (idx < todo.length) {
      const ip = todo[idx++];
      await resolveGeo(ip);
    }
  }
  const workers = [];
  for (let i = 0; i < Math.min(CONC, todo.length); i++) workers.push(worker());
  await Promise.all(workers);
}

function fmtDur(s) {
  if (s >= 3600) return Math.floor(s / 3600) + 'h' + Math.floor((s % 3600) / 60) + 'm';
  if (s >= 60) return Math.floor(s / 60) + 'm' + (s % 60) + 's';
  return s + 's';
}

async function load() {
  loading.value = true; error.value = null;
  try {
    const q = (query.value || '').trim();
    // 后端 security.ban.list <filter> 只接受 hexdigit/./:（C 侧按 strstr 子串匹配），
    // 把通配符剥掉后传给后端先做粗筛；精确的通配语义由前端 makeMatcher 再过滤。
    const backendQuery = q.replace(/[^0-9a-fA-F.:]/g, '');
    const searching = backendQuery !== '';
    // 搜索时尽量取全量（后端上限 500），避免只取前 50 条导致匹配的 IP 看不到。
    const limit = searching ? 500 : banLimit.value;
    const offset = searching ? 0 : (banPage.value - 1) * banLimit.value;
    const params = new URLSearchParams({ limit, offset });
    if (searching) params.set('query', backendQuery);
    // Parallel: core ban list + nftables fw set
    // 失败不能吞成空列表：/security/bans 挂掉（403/500/core 不可达）时若回落到 {data:[]}
    // 界面会显示「无封禁记录」，运维据此误判为没有封禁。逐路记录错误并显示出来。
    const errs = [];
    const [banData, fwData] = await Promise.all([
      API.get('/security/bans?' + params.toString())
        .catch((e) => { errs.push('bans: ' + (e.message || String(e))); return { data: [], total: 0 }; }),
      API.get('/security/firewall')
        .catch((e) => { errs.push('firewall: ' + (e.message || String(e))); return { ips: [] }; }),
    ]);
    rows.value = banData.data || [];
    banTotal.value = banData.total || rows.value.length;
    fwIps.value = fwData.ips || [];
    if (errs.length) error.value = errs.join(' | ');
    // 拉到数据后异步解析所有 IP 的归属地（不 await，避免拖慢主表格）
    resolveGeoBatch(rows.value.map((r) => r.ip));
  } catch (e) {
    error.value = e.message;
  }
  loading.value = false;
}
function fullReload() { banPage.value = 1; load(); loadFw(); }
function reload() { banPage.value = 1; load(); }

async function unban(ip) {
  try {
    await API.del('/security/bans/' + encodeURIComponent(ip));
    ElMessage.success('Unbanned ' + ip + ' (core + nftables)');
    load();
  } catch (e) {
    ElMessage.error('Unban failed: ' + e.message);
  }
}

// ---------- Tab 1: Manual Permanent Ban (blacklist deny ip_cidr) ----------
// 语义：手工封禁 = 永久（blacklist 无过期字段），直到手动解封。
// 写入后 C 侧 fence 立即生效（spawn_push），并随 60s 同步推入 nftables 内核层。
const banIp = ref('');
const banMask = ref('32');
const banSending = ref(false);
const manualBans = ref([]);

// blacklist 的 value 形如 "40.124.187.0/24"，查归属地用网络地址部分
const netAddr = (v) => String(v || '').split('/')[0];

// 把 IPv4 归零到网络地址（40.124.187.47 + /24 → 40.124.187.0/24）；
// 已是 CIDR 或 IPv6 时原样返回（IPv6 由后端补 /128）。
function cidrOf(ip, mask) {
  const s = String(ip || '').trim();
  if (!s) return '';
  if (s.includes('/') || s.includes(':')) return s;
  const parts = s.split('.');
  if (parts.length !== 4) return s;
  const oct = parts.map((p) => Number(p));
  if (oct.some((v) => !Number.isInteger(v) || v < 0 || v > 255)) return s;
  const m = Number(mask);
  if (!Number.isInteger(m) || m < 0 || m > 32) return s;
  const bits = ((oct[0] << 24) | (oct[1] << 16) | (oct[2] << 8) | oct[3]) >>> 0;
  const mm = m === 0 ? 0 : (0xffffffff << (32 - m)) >>> 0;
  const net = (bits & mm) >>> 0;
  return [(net >>> 24) & 255, (net >>> 16) & 255, (net >>> 8) & 255, net & 255].join('.') + '/' + m;
}

// 预览最终写入的 CIDR
const banPreview = computed(() => {
  const raw = (banIp.value || '').trim();
  if (!raw) return '';
  if (raw.includes('/') || raw.includes(':')) return raw;
  return cidrOf(raw, banMask.value);
});

async function loadManualBans() {
  try {
    const d = await API.get('/security/blacklist?kind=deny&type=ip_cidr&enabled=true&limit=500');
    manualBans.value = (d.items || []).filter((r) => !!r.enabled);
    resolveGeoBatch(manualBans.value.map((r) => netAddr(r.value)));
  } catch (_) {
    manualBans.value = [];
  }
}

async function manualBan() {
  const v = banPreview.value;
  if (!v) return;
  banSending.value = true;
  try {
    await API.post('/security/blacklist', {
      kind: 'deny', type: 'ip_cidr', value: v,
      comment: 'manual permanent ban', enabled: true,
    });
    ElMessage.success('Permanently banned ' + v);
    banIp.value = '';
    await Promise.all([loadManualBans(), loadFw()]);
  } catch (e) {
    ElMessage.error('Ban failed: ' + e.message);
  }
  banSending.value = false;
}

async function unbanManual(row) {
  try {
    await API.del('/security/blacklist/' + row.id);
    ElMessage.success('Unbanned ' + row.value);
    await Promise.all([loadManualBans(), loadFw()]);
  } catch (e) {
    ElMessage.error('Unban failed: ' + e.message);
  }
}

// ============ Tab 2: Fence Rules ============
const blRows = ref([]), blLoading = ref(false), blError = ref(null);
const blKind = ref(''), blType = ref('');
const blKeyword = ref('');
const blPage = ref(1), blLimit = ref(50), blTotal = ref(0);
const dlgVisible = ref(false), saving = ref(false);
const form = reactive({ kind: 'deny', type: 'ip_cidr', value: '', comment: '', enabled: true });

const valueLabel = computed(() => {
  switch (form.type) {
    case 'ip_cidr': return t('IP / CIDR');
    case 'ua': return t('UA Substring');
    case 'called_prefix': return t('Callee Number Prefix');
    case 'caller_prefix': return t('Caller ID Prefix');
    default: return t('Value');
  }
});
const valuePlaceholder = computed(() => {
  switch (form.type) {
    case 'ip_cidr': return t('e.g. 66.94.0.0/16 or 1.2.3.4 (single IP auto-adds /32)');
    case 'ua': return t('e.g. friendly-scanner (case-insensitive substring)');
    case 'called_prefix': return t('e.g. 100* or 100 (exact)');
    case 'caller_prefix': return t('e.g. 900*');
    default: return t('Value');
  }
});

async function loadBl() {
  blLoading.value = true; blError.value = null;
  try {
    const params = new URLSearchParams({ limit: blLimit.value, offset: (blPage.value - 1) * blLimit.value });
    if (blKind.value) params.set('kind', blKind.value);
    if (blType.value) params.set('type', blType.value);
    const kw = (blKeyword.value || '').trim();
    if (kw) params.set('keyword', kw);
    const p = params.toString();
    const data = await API.get('/security/blacklist' + (p ? '?' + p : ''));
    blRows.value = data.items || [];
    blTotal.value = data.total || blRows.value.length;
  } catch (e) {
    blError.value = e.message;
  }
  blLoading.value = false;
}

function openAdd() {
  form.kind = blKind.value || 'deny';
  form.type = blType.value || 'ip_cidr';
  form.value = ''; form.comment = ''; form.enabled = true;
  dlgVisible.value = true;
}

async function saveBl() {
  const v = (form.value || '').trim();
  if (!v) { ElMessage.warning('Please fill in rule value'); return; }
  saving.value = true;
  try {
    await API.post('/security/blacklist', {
      kind: form.kind, type: form.type, value: v,
      comment: (form.comment || '').trim(), enabled: form.enabled,
    });
    ElMessage.success('Saved & pushed to Core');
    dlgVisible.value = false;
    loadBl();
  } catch (e) {
    ElMessage.error('Save failed: ' + e.message);
  }
  saving.value = false;
}

async function toggleBl(row, v) {
  try {
    await API.put('/security/blacklist/' + row.id, { enabled: v });
    row.enabled = v;   // 接口回布尔，保持与列表返回形态一致（不再塞 0/1）
    ElMessage.success(v ? t('Enabled & pushed') : t('Disabled & pushed'));
  } catch (e) { ElMessage.error('Action failed: ' + e.message); }
}

async function removeBl(id) {
  try {
    await API.del('/security/blacklist/' + id);
    ElMessage.success('Deleted & pushed');
    loadBl();
  } catch (e) { ElMessage.error('Delete failed: ' + e.message); }
}

// ============ Tab 3: Global Config ============
const cfg = reactive({
  fence_mode: 1, method_blocked: 0,
  // fail2ban 五维（与后端 security_config 表 / C 侧 g_cfg 默认值对齐：5 次 / 60s / 3600s）
  auto_ban: 1, authfail_threshold: 5, authfail_window_s: 60,
  ban_duration_s: 3600, ratelimit_regs: 20, ratelimit_window_s: 60,
  // INVITE 限速两维 —— 必须一起读、一起写：后端 PUT 对缺失键一律 unwrap_or(0)
  // （web/src/routes/security.rs:467-474）后整行 upsert，只写其余字段会把它俩清零。
  ratelimit_invites: 0, ratelimit_invites_active: 0,
});
const cfgLoading = ref(false), cfgError = ref(null), cfgSaving = ref(false);

// method_blocked Bitmap 定义 —— 必须与 C 侧 sip_method_t 枚举顺序一致：
//   src/include/sip_msg.h:20-36  SIP_M_UNKNOWN=0, INVITE=1, ACK=2, OPTIONS=3, BYE=4,
//                               CANCEL=5, REGISTER=6, PRACK=7, SUBSCRIBE=8, NOTIFY=9,
//                               PUBLISH=10, INFO=11, REFER=12, MESSAGE=13, UPDATE=14
//   src/mod/security/security.c:634-636  mask = 1u << (method - 1)
// 旧表把 BYE/CANCEL/REGISTER/OPTIONS 整段错位（勾 BYE 实际禁 OPTIONS），且漏了 PRACK。
const methodList = [
  { name: 'INVITE',    bit: 1 << 0  },  // SIP_M_INVITE   = 1
  { name: 'ACK',       bit: 1 << 1  },  // SIP_M_ACK      = 2
  { name: 'OPTIONS',   bit: 1 << 2  },  // SIP_M_OPTIONS  = 3
  { name: 'BYE',       bit: 1 << 3  },  // SIP_M_BYE      = 4
  { name: 'CANCEL',    bit: 1 << 4  },  // SIP_M_CANCEL   = 5
  { name: 'REGISTER',  bit: 1 << 5  },  // SIP_M_REGISTER = 6
  { name: 'PRACK',     bit: 1 << 6  },  // SIP_M_PRACK    = 7
  { name: 'SUBSCRIBE', bit: 1 << 7  },  // SIP_M_SUBSCRIBE= 8
  { name: 'NOTIFY',    bit: 1 << 8  },  // SIP_M_NOTIFY   = 9
  { name: 'PUBLISH',   bit: 1 << 9  },  // SIP_M_PUBLISH  = 10
  { name: 'INFO',      bit: 1 << 10 },  // SIP_M_INFO     = 11
  { name: 'REFER',     bit: 1 << 11 },  // SIP_M_REFER    = 12
  { name: 'MESSAGE',   bit: 1 << 12 },  // SIP_M_MESSAGE  = 13
  // C 侧 security_check_fence 的守卫是 method < SIP_M_MESSAGE + 1，UPDATE(14) 取不到，
  // 所以这个位目前不会被核心生效；保留条目是为了与枚举对齐，别误以为它已生效。
  { name: 'UPDATE',    bit: 1 << 13 },  // SIP_M_UPDATE   = 14（核心当前不检查）
];

function isMethodSet(blocked, bit) { return (blocked & bit) !== 0; }
function toggleMethod(bit, on) {
  if (on) cfg.method_blocked = cfg.method_blocked | bit;
  else    cfg.method_blocked = cfg.method_blocked & ~bit;
}

async function loadCfg() {
  cfgLoading.value = true; cfgError.value = null;
  try {
    const data = await API.get('/security/config');
    cfg.fence_mode           = data.fence_mode         ?? 1;
    cfg.method_blocked       = data.method_blocked     ?? 0;
    cfg.auto_ban             = data.auto_ban           ?? 1;
    cfg.authfail_threshold   = data.authfail_threshold ?? 5;
    cfg.authfail_window_s    = data.authfail_window_s  ?? 60;
    cfg.ban_duration_s       = data.ban_duration_s     ?? 3600;
    cfg.ratelimit_regs       = data.ratelimit_regs     ?? 20;
    cfg.ratelimit_window_s   = data.ratelimit_window_s ?? 60;
    // 界面上没有这两个控件，但必须读进来原样回传：
    // 后端 PUT 对缺失键 unwrap_or(0) 后整行 upsert（security.rs:467-474），
    // 只写其余字段会把 INVITE 限速清零并推给核心。
    cfg.ratelimit_invites        = data.ratelimit_invites        ?? 0;
    cfg.ratelimit_invites_active = data.ratelimit_invites_active ?? 0;
  } catch (e) { cfgError.value = e.message; }
  cfgLoading.value = false;
}

async function saveCfg() {
  cfgSaving.value = true;
  try {
    const data = await API.put('/security/config', {
      fence_mode: cfg.fence_mode,
      method_blocked: cfg.method_blocked,
      auto_ban: cfg.auto_ban,
      authfail_threshold: cfg.authfail_threshold,
      authfail_window_s: cfg.authfail_window_s,
      ban_duration_s: cfg.ban_duration_s,
      ratelimit_regs: cfg.ratelimit_regs,
      ratelimit_window_s: cfg.ratelimit_window_s,
      // 原样回传：后端对缺失键 unwrap_or(0) 后整行 upsert，漏写即清零
      ratelimit_invites: cfg.ratelimit_invites,
      ratelimit_invites_active: cfg.ratelimit_invites_active,
    });
    // API 返回完整行 — 用后端值覆写（防御后端 clamp 默认值）
    Object.assign(cfg, data);
    ElMessage.success('Config saved & pushed to Core');
  } catch (e) { ElMessage.error('Save failed: ' + e.message); }
  cfgSaving.value = false;
}

// ============ Tab 4: Firewall (nftables) ============
// ============ FW state shared by Tab 1 and Tab 4 ============
const fwIps = ref([]);             // nftables set as flat IP list
const fwLoading = ref(false), fwError = ref(null);
const fwSyncing = ref(false), fwAdding = ref(false), fwAddIp = ref('');

// Tab 1 里 state=ban 但 nft set 里找不到的 IP
const missingFwIps = computed(() =>
  rows.value.filter(r => r.state === 'ban' && !fwIps.value.includes(r.ip))
            .map(r => r.ip)
);

// 已封禁 / 未封禁 两组（用户要求把 IP 分成两类方便管理）
// - bannedRows:    state === 'ban'，正在被丢包的 IP
// - observingRows: 其它（state !== 'ban'，命中但还没到阈值）
// ★ 已在「手动永久黑名单」里的单 IP（/32 / /128）从观察中剔除——
//   这类 IP 已经走 deny 路径永久封禁，不该再挂在 fail2ban 计数残留里。
//   CIDR 网段（/24 等）不过滤，因为同网段其他 IP 仍可能有独立计数条目。
function maskOfCidr(cidr) {
  const i = (cidr || '').lastIndexOf('/');
  return i >= 0 ? cidr.slice(i + 1) : '';
}
const manualBanSingleIps = computed(() => new Set(
  manualBans.value
    .filter(r => r.kind === 'deny' && r.rule_type === 'ip_cidr')
    .filter(r => {
      const m = maskOfCidr(r.value);
      return m === '32' || m === '128';
    })
    .map(r => (r.value || '').split('/')[0])
));
const bannedRows = computed(() => rows.value.filter(r => r.state === 'ban'));
const observingRows = computed(() => rows.value.filter(r =>
  r.state !== 'ban' && !manualBanSingleIps.value.has(r.ip)
));

// ---- 三个子 Tab 经搜索过滤后的数据源（搜索框同时作用于三类） ----
const manualFiltered = computed(() => {
  const m = makeMatcher(query.value);
  return manualBans.value.filter((r) => m(netAddr(r.value)) || m(r.value));
});
const autoBannedFiltered = computed(() => {
  const m = makeMatcher(query.value);
  return bannedRows.value.filter((r) => m(r.ip));
});
const observingFiltered = computed(() => {
  const m = makeMatcher(query.value);
  return observingRows.value.filter((r) => m(r.ip));
});

// Unban popconfirm 动态标题：如果 nft 层已同步，提示也清 kernel drop
function unbanTitle(row) {
  const synced = fwIps.value.includes(row.ip);
  if (synced)
    return t('Unban') + ' ' + row.ip + ' ?\n' + t('Clear core ban + remove nftables kernel DROP');
  return t('Unban') + ' ' + row.ip + ' ?\n' + t('Clear core ban (not yet in nftables anyway)');
}

// Observing 行的 "Ban Now"：主按钮默认 /32，下拉可选 /24 /16 /8（IP 自动带入）
async function manualBanFor(ip, mask = '32') {
  const v = cidrOf(ip, mask);
  if (!v) return;
  try {
    await API.post('/security/blacklist', {
      kind: 'deny', type: 'ip_cidr', value: v,
      comment: 'manual permanent ban', enabled: true,
    });
    ElMessage.success('Permanently banned ' + v);
    await Promise.all([loadManualBans(), loadFw(), load()]);
  } catch (e) {
    ElMessage.error('Ban failed: ' + e.message);
  }
}

// ---- per-row FW 快捷按钮（不进 core ban 表） ----
async function fwAddFor(ip) {
  try {
    await API.post('/security/firewall/add', { ip });
    ElMessage.success('Pushed ' + ip + ' to nftables');
    await loadFw();
  } catch (e) { ElMessage.error('Push failed: ' + e.message); }
}
async function fwDelFor(ip) {
  try {
    await API.post('/security/firewall/del', { ip });
    ElMessage.success('Removed ' + ip + ' from nftables');
    await loadFw();
  } catch (e) { ElMessage.error('Remove failed: ' + e.message); }
}

// 清 fail2ban 计数（Observing 行：删 entry 同时清 fails）
async function clearCounts(ip) {
  // 与 unban 同逻辑：DELETE /security/bans/{ip} 删整个 entry
  await unban(ip);
}

// 一键差集 sync（把 core 里所有 banned IP 推到 nftables）
async function fwSyncMissing() {
  fwSyncing.value = true;
  try {
    const data = await API.post('/security/firewall/sync', {});
    ElMessage.success('Synced: v4=' + data.pushed_v4 + ' v6=' + data.pushed_v6);
    fwIps.value = await API.get('/security/firewall').then(d => d.ips || []);
  } catch (e) { ElMessage.error('Sync failed: ' + e.message); }
  fwSyncing.value = false;
}

async function loadFw() {
  fwLoading.value = true; fwError.value = null;
  try {
    const data = await API.get('/security/firewall');
    fwIps.value = data.ips || [];
  } catch (e) { fwError.value = e.message; }
  fwLoading.value = false;
}

async function fwSync() {
  fwSyncing.value = true;
  try {
    const data = await API.post('/security/firewall/sync', {});
    ElMessage.success('Synced: v4=' + data.pushed_v4 + ' v6=' + data.pushed_v6);
    await loadFw();
  } catch (e) { ElMessage.error('Sync failed: ' + e.message); }
  fwSyncing.value = false;
}

async function fwAdd() {
  const ip = (fwAddIp.value || '').trim();
  if (!ip) return;
  fwAdding.value = true;
  try {
    await API.post('/security/firewall/add', { ip });
    ElMessage.success('Added ' + ip + ' to nftables');
    fwAddIp.value = '';
    await loadFw();
  } catch (e) { ElMessage.error('Add failed: ' + e.message); }
  fwAdding.value = false;
}

async function fwDel(ip) {
  try {
    await API.post('/security/firewall/del', { ip });
    ElMessage.success('Removed ' + ip + ' from nftables');
    await loadFw();
  } catch (e) { ElMessage.error('Remove failed: ' + e.message); }
}

// 轮询节奏：原来 10s 一次，bans 列表每次全量重渲，观察中 IP 多时视觉上刷屏；
// 用户要求时间加倍 → 20s 一次。手动操作（ban/unban/sync）仍立即触发 load()，
// 不依赖这个定时节奏，所以安全性不受影响。
onMounted(() => {
  load();
  loadManualBans();
  loadBl();
  loadCfg();
  timer = setInterval(() => { load(); loadManualBans(); }, 20000);
});
onBeforeUnmount(() => clearInterval(timer));
</script>
