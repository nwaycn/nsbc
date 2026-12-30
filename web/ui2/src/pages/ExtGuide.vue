<template>
  <div class="max-w-6xl">
    <div class="ui-page-head">
      <h2 class="ui-page-title">{{ t('📡 External API & HA configuration guide') }}
        <el-tag size="small" class="ml-2" v-if="docs">v{{ docs.web_version }}</el-tag>
      </h2>
    </div>

    <el-tabs v-model="activeTab" type="border-card">
      <!-- ==================== Tab 1: 外部 API ==================== -->
      <el-tab-pane :label="t('🔐 External API guide')" name="api">
        <div class="bg-gray-50 border rounded-lg p-4 mb-4">
          <el-alert type="success" :closable="false" show-icon>
            {{ t('An external system (call center / CRM / AI agent) only needs one API key to integrate with NSBC — no Python client to deploy and no UDS access needed.') }}
            {{ t('All endpoint metadata is served by the backend') }} <code>GET /ext/v1/docs</code> {{ t('dynamically.') }}
          </el-alert>
        </div>

        <h3 class="font-bold mt-4 mb-2">🔐 {{ t('Authentication') }}</h3>
        <div class="bg-gray-900 text-green-400 p-3 rounded font-mono text-sm mb-4">
          Authorization: Bearer nsbc_live_&lt;64hex&gt;
        </div>

        <h3 class="font-bold mt-4 mb-2">📋 {{ t('Scope levels') }}</h3>
        <el-table :data="docs?.scopes || []" size="small" stripe style="margin-bottom:20px">
          <el-table-column prop="scope" :label="t('Scope')" width="120"/>
          <el-table-column prop="can" :label="t('What it allows')"/>
          <el-table-column prop="example" :label="t('Use cases')" width="260"/>
        </el-table>

        <h3 class="font-bold mt-4 mb-2">🔗 {{ t('Endpoint list') }}
          <el-tag size="small" type="info" class="ml-2">{{ (docs?.endpoints || []).length }} {{ t(' endpoints') }}</el-tag>
        </h3>
        <el-table :data="docs?.endpoints || []" size="small" stripe v-loading="loading">
          <el-table-column prop="method" :label="t('Method')" width="80">
            <template #default="{ row }">
              <el-tag :type="row.method === 'GET' ? 'success' : 'warning'" size="small">{{ row.method }}</el-tag>
            </template>
          </el-table-column>
          <el-table-column prop="path" :label="t('Path')" width="220"/>
          <el-table-column prop="min_scope" :label="t('Minimum scope')" width="120">
            <template #default="{ row }">
              <el-tag :type="row.min_scope === 'readonly' ? 'info' : row.min_scope === 'readwrite' ? 'primary' : 'danger'" size="small">{{ row.min_scope }}</el-tag>
            </template>
          </el-table-column>
          <el-table-column prop="desc" :label="t('Description')"/>
        </el-table>

        <h3 class="font-bold mt-4 mb-2">🛠 {{ t('nsbcd command registry') }}
          <el-tag size="small" type="warning" class="ml-2">{{ docs?.cmd_count || 0 }} {{ t(' commands') }}</el-tag>
        </h3>
        <el-alert type="info" :closable="false" show-icon style="margin-bottom:12px">
          {{ t('All of these commands can be executed through the') }} <code>POST /ext/v1/cmd</code> {{ t('transparent proxy.') }}
          <span class="ml-2">{{ t('command prefix') }} <code>[2]</code> {{ t('means L2 admin level, ') }}<code>[1]</code> {{ t('means L1 monitor level.') }}</span>
        </el-alert>
        <el-input v-model="cmdFilter" :placeholder="t('🔍 Search by command name or help text...')" clearable style="margin-bottom:10px"/>
        <el-table :data="filteredCmds" size="small" stripe height="360">
          <el-table-column :label="t('Level')" width="70">
            <template #default="{ row }">
              <el-tag :type="row.level === 2 ? 'danger' : 'info'" size="small">L{{ row.level }}</el-tag>
            </template>
          </el-table-column>
          <el-table-column prop="name" :label="t('Command name')" width="180">
            <template #default="{ row }"><code>{{ row.name }}</code></template>
          </el-table-column>
          <el-table-column prop="help" :label="t('Help')"/>
        </el-table>

        <h3 class="font-bold mt-4 mb-2">💡 {{ t('Integration steps') }}</h3>
        <ol class="list-decimal pl-5 space-y-1">
          <li>{{ t('Create a key in the web UI under "External API → API Key management" (pick a scope, add a label)') }}</li>
          <li>{{ t('⚠️ The key is shown only once — copy it to your password manager right away') }}</li>
          <li>{{ t('Call the API with this key as a Bearer token: ') }} <code>/ext/v1/*</code> {{ t('endpoint') }}</li>
          <li>{{ t('Need event push? Register a callback URL under "External API → Webhook callback management"') }}</li>
        </ol>

        <h3 class="font-bold mt-4 mb-2">📥 {{ t('curl example') }}</h3>
        <pre class="bg-gray-900 text-green-400 p-3 rounded text-xs overflow-x-auto">{{ curlExample }}</pre>
      </el-tab-pane>

      <!-- ==================== Tab 2: 高可用配置 ==================== -->
      <el-tab-pane :label="t('🏗 HA configuration guide')" name="ha">
        <div class="bg-gray-50 border rounded-lg p-4 mb-4">
          <el-alert type="warning" :closable="false" show-icon>
            <b>{{ t('Two-node active-standby mode') }}</b> —— {{ t('The VIP failover is handled by external keepalived / HAProxy; this process only reports the role state and gates the signalling.') }}
            {{ t('See the project documentation for the full details') }} <code>docs/ha-guide.md</code>。
          </el-alert>
        </div>

        <!-- 架构图 -->
        <h3 class="font-bold mt-4 mb-2">📐 {{ t('Architecture') }}</h3>
        <div class="bg-gray-900 text-gray-200 p-4 rounded font-mono text-xs leading-relaxed overflow-x-auto whitespace-pre">
{{ archDiagram }}
        </div>

        <!-- 快速启用三步法 -->
        <h3 class="font-bold mt-6 mb-2">⚡ {{ t('Three steps to enable it') }}</h3>

        <div class="bg-white border rounded-lg p-4 mb-3">
          <div class="font-bold text-blue-600 mb-2">{{ t('Step 1') }} — nsbc.yaml（{{ t('Change 4–5 lines on each node') }}）</div>
          <div class="text-xs text-gray-500 mb-2">{{ t('Minimal principle:') }}<code>heartbeat_ms</code> / <code>failover_ms</code> {{ t('Leave it out — the defaults are enough.') }}</div>
          <pre class="bg-gray-900 text-green-400 p-3 rounded text-xs overflow-x-auto">
# node-a ({{ t('primary node') }} 10.0.0.80)
ha:
  enabled: true
  peer: "10.0.0.81:5070"
  priority: 100          # {{ t('primary higher than standby, avoids hostname nondeterminism') }}

# node-b ({{ t('standby node') }} 10.0.0.81)
ha:
  enabled: true
  peer: "10.0.0.80:5070"  # {{ t('each points at the other') }}
  priority: 90
            </pre>
        </div>

        <div class="bg-white border rounded-lg p-4 mb-3">
          <div class="font-bold text-blue-600 mb-2">{{ t('Step 2') }} — {{ t('Open the firewall port (on both nodes)') }}</div>
          <pre class="bg-gray-900 text-green-400 p-3 rounded text-xs overflow-x-auto">
firewall-cmd --permanent --add-port=5060/udp   # SIP
firewall-cmd --permanent --add-port=5070/udp   # {{ t('HA heartbeat') }}
firewall-cmd --permanent --add-port=5071/tcp   # {{ t('state replication (only needed when replica.enabled=true)') }}
firewall-cmd --reload
            </pre>
        </div>

        <div class="bg-white border rounded-lg p-4 mb-3">
          <div class="font-bold text-blue-600 mb-2">{{ t('Step 3') }} — {{ t('keepalived VIP failover (optional but strongly recommended)') }}</div>
          <pre class="bg-gray-900 text-green-400 p-3 rounded text-xs overflow-x-auto">
# node-a (MASTER) / node-b (BACKUP) — {{ t('the only difference is state + priority') }}
global_defs { router_id NSBC_HA }
vrrp_instance VI_1 {
    state MASTER          # {{ t('node-b uses BACKUP') }}
    interface eth0
    virtual_router_id 51
    priority 150          # {{ t('node-b uses 140') }}
    advert_int 1
    authentication { auth_type PASS auth_pass nsbc_ha }
    virtual_ipaddress { 139.226.66.211/24 }
    track_process { nsbcd }   # {{ t('drops the VIP automatically when nsbcd dies') }}
}
            </pre>
        </div>

        <!-- P2-9 discover 模式 -->
        <div class="bg-amber-50 border border-amber-200 rounded-lg p-4 mb-3">
          <div class="font-bold text-amber-700 mb-2">💫 {{ t('P2-9 zero-config discover mode') }}</div>
          <div class="text-sm text-gray-700">
            {{ t('When both nodes are on the') }}<b>{{ t('same layer-2 subnet,') }}</b>{{ t('the HA module finds each other automatically over UDP broadcast.') }}<b>{{ t('Do not write any peer line at all.') }}</b>，{{ t('The HA module uses UDP broadcast to') }}
            <code>255.255.255.255:5070</code> {{ t('discover the other node automatically. A start interval of ≤ 3 seconds is enough.') }}
          </div>
          <div class="text-xs text-gray-500 mt-2">{{ t('Prerequisite: the firewall must let broadcast packets through on 5070/UDP.') }}</div>
        </div>

        <!-- 仲裁规则 -->
        <h3 class="font-bold mt-6 mb-2">⚖️ {{ t('Arbitration rules') }}</h3>
        <el-table :data="arbRules" size="small" stripe>
          <el-table-column prop="scene" :label="t('Scenario')" width="200"/>
          <el-table-column prop="cond" :label="t('Condition')"/>
          <el-table-column prop="result" :label="t('Result')" width="180"/>
        </el-table>

        <!-- 信令门控 -->
        <h3 class="font-bold mt-6 mb-2">🚦 {{ t('Signalling gate overview') }}</h3>
        <el-table :data="signalGate" size="small" stripe>
          <el-table-column prop="path" :label="t('Path')" width="160"/>
          <el-table-column :label="t('ACTIVE')" width="100">
            <template #default="{ row }"><el-tag type="success" size="small">✅ {{ row.active }}</el-tag></template>
          </el-table-column>
          <el-table-column :label="t('STANDBY')" width="140">
            <template #default="{ row }"><el-tag :type="row.standbyOk ? 'success' : 'danger'" size="small">{{ row.standbyOk ? '✅ ✅ ' + t('but reg_push is skipped') : '❌ ' + row.standby }}</el-tag></template>
          </el-table-column>
        </el-table>

        <!-- 配置项详解 -->
        <h3 class="font-bold mt-6 mb-2">⚙️ {{ t('Configuration reference (everything lives in the ha: section of nsbc.yaml)') }}</h3>
        <pre class="bg-gray-900 text-gray-200 p-3 rounded text-xs overflow-x-auto">{{ haConfigDump }}</pre>

        <!-- 配置变更生效方式 -->
        <h3 class="font-bold mt-6 mb-2">🔄 {{ t('How configuration changes take effect') }}</h3>
        <el-table :data="configEffect" size="small" stripe max-height="360">
          <el-table-column prop="key" :label="t('Setting')" width="260"/>
          <el-table-column prop="effect" :label="t('Applies')" width="120">
            <template #default="{ row }">
              <!-- ★ 用显式字段判「是否需要重启」，不要拿本地化后的文案做 includes('重启') 匹配：
                   英文界面下 t('Restart')='Restart'，老写法会把所有需重启项渲染成 success 绿标。 -->
              <el-tag :type="row.needsRestart ? 'warning' : 'success'" size="small">{{ row.effect }}</el-tag>
            </template>
          </el-table-column>
          <el-table-column prop="note" :label="t('Notes')"/>
        </el-table>

        <!-- 故障降级 -->
        <h3 class="font-bold mt-6 mb-2">🛟 {{ t('Failure degradation strategy') }}</h3>
        <div class="bg-red-50 border border-red-200 rounded-lg p-4">
          <div class="text-sm text-gray-700 mb-2">{{ t('HA module failure') }}<b>{{ t('Never takes the whole node down') }}</b> —— {{ t('Every failure point degrades to') }} <code>solo-active</code>{{ t('(this node is unconditionally ACTIVE):') }}</div>
          <ul class="text-sm text-gray-600 space-y-1 pl-5 list-disc">
            <li>{{ t('socket / bind / pthread_create failure → WARN log and skip the HA initialisation') }}</li>
            <li>{{ t('ha.peer DNS resolution failure → single node ACTIVE') }}</li>
            <li>{{ t('health gate creation failure → the health gate is silently disabled, heartbeat arbitration still runs') }}</li>
          </ul>
        </div>

        <!-- OAM CLI -->
        <h3 class="font-bold mt-6 mb-2">🛠 {{ t('OAM CLI commands') }}</h3>
        <el-table :data="haCommands" size="small" stripe>
          <el-table-column prop="cmd" :label="t('Command')" width="200">
            <template #default="{ row }"><code>{{ row.cmd }}</code></template>
          </el-table-column>
          <el-table-column prop="perm" :label="t('Permission')" width="80"/>
          <el-table-column prop="desc" :label="t('Description')"/>
        </el-table>

        <!-- 验证清单 -->
        <h3 class="font-bold mt-6 mb-2">✅ {{ t('Deployment checklist (30 seconds)') }}</h3>
        <ol class="list-decimal pl-5 space-y-1 text-sm">
          <li><b>{{ t('Heartbeats reach each other') }}</b>：<code>grep 'heartbeat enabled' /var/log/nsbcd.log</code> — {{ t('Both nodes should have peer=<the other node>') }}</li>
          <li><b>{{ t('Roles converge') }}</b>：<code>grep 'role' /var/log/nsbcd.log | tail -5</code> — {{ t('The primary goes STANDBY→ACTIVE while the standby stays STANDBY') }}</li>
          <li><b>{{ t('Registration hot standby') }}</b>：{{ t('After the UA registers on the VIP, both nodes show it when grepping for REGISTER-200') }}</li>
          <li><b>{{ t('Failover test') }}</b>：{{ t('kill nsbcd on the primary → within 3 seconds the standby becomes ACTIVE → keepalived moves the VIP') }}</li>
          <li><b>{{ t('Recovery test') }}</b>：{{ t('Restart the primary → higher priority → it switches back to ACTIVE automatically') }}</li>
        </ol>
      </el-tab-pane>
    </el-tabs>
  </div>
</template>

<script setup>
// 外部 API 使用说明 + 高可用配置指南 1:1 复刻自旧版 web/static/js/pages-ext.js（ext-api-guide）
// 外部 API 数据来自后端 GET /api/v1/ext-docs；HA 配置内容来自 docs/ha-guide.md
import { ref, computed, onMounted } from 'vue';
import { ElMessage } from 'element-plus';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const loading = ref(false);
const docs = ref(null);
const cmdFilter = ref('');
const activeTab = ref('api');

// ---- HA 配置指南数据 ----
const archDiagram = `
  ┌─────────────────────────────────────────────────────────┐
  │                    外部 keepalived                       │
  │         VIP 139.226.66.211 漂移 → ACTIVE 节点            │
  └──────────────┬───────────────────────────┬─────────────┘
                 │  SIP UDP 5060             │
     ┌───────────▼──────────┐        ┌────────▼─────────────┐
     │   nsbcd (ACTIVE)     │  UDP   │   nsbcd (STANDBY)    │
     │                      │ 5070   │                      │
     │  • INVITE ✅ 接呼     │◄────► │  • INVITE ❌ 丢弃     │
     │  • REGISTER ✅ 受理   │心跳    │  • REGISTER ✅ 受理   │
     │  • 外呼 ✅ 允许        │       │  • 外呼 ❌ 拒绝       │
     │  • reg_push ✅ DB写入 │       │  • reg_push ❌ 跳过   │
     │  • replica TCP 推送   │──────► │  • loc_db ✅ 热备     │
     └──────────────────────┘ 5071   └───────────────────────┘
`.trim();

// 表格文案随语言切换重算（旧版 data() 是一次性求值，这里改为 computed 以支持切语言）
const arbRules = computed(() => ([
  { scene: t('Single node (ha.enabled=false)'), cond: t('No peer configured'), result: t('ACTIVE（solo-active）') },
  { scene: t('Peer not reachable'), cond: t('No heartbeat within failover_ms after startup'), result: t('ACTIVE (failover takes over)') },
  { scene: t('Normal active/standby'), cond: t('The peer is alive'), result: t('The node with the higher priority becomes ACTIVE') },
  { scene: t('Equal priority'), cond: t('The peer is alive and the priorities are equal'), result: t('Tie-break by hostname in lexicographic order') },
  { scene: t('The health gate yields'), cond: t('This node is UNHEALTHY for 3 consecutive cycles'), result: t('It voluntarily drops to STANDBY') },
]));

const signalGate = computed(() => ([
  { path: t('REGISTER accepted'), active: '✅', standbyOk: true, standby: t('✅ loc_db written in memory') },
  { path: t('reg_push (DB/event)'), active: '✅', standbyOk: false, standby: t('❌ skipped to avoid a double write') },
  { path: t('INVITE new call'), active: '✅', standbyOk: false, standby: t('❌ 503 fallback (SOS excluded)') },
  { path: t('INVITE in-dialog'), active: '✅', standbyOk: true, standby: t('✅ accepts BYE/re-INVITE') },
  { path: t('Outbound originate'), active: '✅', standbyOk: false, standby: t('❌ rejected') },
]));

const haConfigDump = `ha:
  enabled: false                 # 默认 false = 单机模式
  peer: "10.0.0.81:5070"         # 对端心跳地址；空则启用 broadcast discover
  heartbeat_ms: 500              # 心跳间隔，实际仲裁周期 = heartbeat_ms / 4 = 125ms
  failover_ms: 3000              # failover 窗口，对端连续不可见超此时长才升主
  priority: 100                  # 仲裁优先级，大者 ACTIVE；相同则 hostname tie-break

  # === 状态复制（replica.enabled=true 需同时 ha.enabled=true + peer 有效）===
  replica:
    enabled: false               # 主→备注册/对话 TCP 推送总开关
    port: 5071                   # 复制 TCP 监听端口
    ring_cap: 8192               # 环形缓冲容量（条）
    lag_warn: 10000              # 备端 applied_seq 落后 pub_seq 超过此值 → DEGRADED

  # === BFD 亚秒探测（RFC 5881）===
  bfd:
    enabled: false               # 启用后建议同步调小 failover_ms
    local_discriminator: 1       # 双方不同
    desired_min_tx_interval: 200 # BFD 控制面发包间隔
    detect_multiplier: 3         # interval × 3 = failover 时间

  # === Hitless Upgrade 滚动升级 ===
  hitless:
    enabled: false               # FREEZE→DRAIN→FULL push→yield 无感切换
    freeze_ms: 1000              # 老进程 stop 前冻结输入等待新进程 ready
    upgrade_timeout_ms: 10000    # 新进程超时未上线则放弃滚动
`.trim();

const configEffect = computed(() => ([
  { key: 'ha.enabled', effect: t('Restart'), needsRestart: true, note: 'CGF_RESTART' },
  { key: 'ha.peer', effect: t('Restart'), needsRestart: true, note: t('A resolution failure degrades to solo-active') },
  { key: 'ha.heartbeat_ms', effect: t('Hot reload'), needsRestart: false, note: t('Range [50, 10000], default 500') },
  { key: 'ha.failover_ms', effect: t('Hot reload'), needsRestart: false, note: t('Range [100, 60000], default 3000') },
  { key: 'ha.priority', effect: t('Hot reload'), needsRestart: false, note: t('Range [1, 65535], default 100') },
  { key: 'ha.replica.enabled', effect: t('Restart'), needsRestart: true, note: t('transport TCP connect/listen needs a rebuild') },
  { key: 'ha.replica.port', effect: t('Restart'), needsRestart: true, note: t('default 5071') },
  { key: 'ha.replica.ring_cap', effect: t('Restart'), needsRestart: true, note: t('ring buffer, statically allocated') },
  { key: 'ha.replica.lag_warn', effect: t('Hot reload'), needsRestart: false, note: t('default 10000') },
  { key: 'ha.bfd.enabled', effect: t('Restart'), needsRestart: true, note: t('the BFD control socket must be created') },
  { key: 'ha.bfd.desired_min_tx_interval', effect: t('Hot reload'), needsRestart: false, note: t('default 200') },
  { key: 'ha.bfd.detect_multiplier', effect: t('Hot reload'), needsRestart: false, note: t('default 3') },
  { key: 'ha.hitless.enabled', effect: t('Restart'), needsRestart: true, note: '' },
]));

const haCommands = computed(() => ([
  { cmd: 'ha status', perm: 'L1', desc: t('Overall status on one screen: role/peer/hb/failover/priority/health gate/replica/BFD/Hitless') },
  { cmd: 'ha status-frozen', perm: 'L1', desc: t('Hitless upgrade FREEZE state (yes/no)') },
  { cmd: 'ha hitless_upgrade [force]', perm: 'L2', desc: t('Trigger a rolling upgrade (ACTIVE→STANDBY); force bypasses the config guard') },
]));

const filteredCmds = computed(() => {
  const all = docs.value?.cmds || [];
  if (!cmdFilter.value) return all;
  const q = cmdFilter.value.toLowerCase();
  return all.filter(c =>
    c.name.toLowerCase().includes(q) ||
    c.help.toLowerCase().includes(q)
  );
});

const curlExample = `# 1) 先拉完整端点文档
curl -k https://YOUR_HOST/ext/v1/docs \\
  -H "Authorization: Bearer nsbc_live_xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx"

# 2) 发外呼（结构化端点）
curl -k -X POST https://YOUR_HOST/ext/v1/originate \\
  -H "Authorization: Bearer nsbc_live_xxx" \\
  -H "Content-Type: application/json" \\
  -d '{"call_url": "user/1000 &echo"}'

# 3) ★ 透明代理 —— 任意 nsbc_cli 命令直送 core
curl -k -X POST https://YOUR_HOST/ext/v1/cmd \\
  -H "Authorization: Bearer nsbc_live_xxx" \\
  -H "Content-Type: application/json" \\
  -d '{"cmd": "ha status"}'        # HA 综合状态
  #-d '{"cmd": "show channels"}'   # 活动呼叫
  #-d '{"cmd": "help"}'            # 完整命令列表

# 4) 订阅实时事件流（SSE，会一直挂着）
curl -k -N https://YOUR_HOST/ext/v1/events/stream \\
  -H "Authorization: Bearer nsbc_live_xxx"`;

async function load() {
  loading.value = true;
  try {
    docs.value = await API.get('/ext-docs');
  } catch (e) {
    ElMessage.error(t('Failed to load the document: ') + (e.message || e));
  } finally {
    loading.value = false;
  }
}

onMounted(() => { load(); });
</script>
