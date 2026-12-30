<template>
  <CrudTable
    ref="tableRef"
    :entity="entity"
    path="/conferences"
    :columns="columns"
    :form-schema="formSchema"
    :async-loaders="asyncLoaders"
  >
    <!-- 行操作：实时成员抽屉 + 一键生成拨号规则 -->
    <template #row-actions="{ row }">
      <el-button link type="success" size="small" :title="t('Live members')" @click="openMembers(row)">
        <el-icon><Monitor /></el-icon>{{ t('Members') }}
      </el-button>
      <el-button link size="small" :title="t('Generate a dialplan rule that dials into this room')" @click="openRule(row)">
        <el-icon><Connection /></el-icon>{{ t('Dial rule') }}
      </el-button>
    </template>

    <!-- 媒体/入会策略字段由专用编辑器渲染（video=on 才显示 video_mode） -->
    <template #dialog-extra="{ form }">
      <ConfRoomEditor :form="form" />
    </template>
  </CrudTable>

  <!-- ============ 实时成员抽屉：每 2s 轮询 GET /conferences/:id/members ============ -->
  <el-drawer v-model="membersOpen" :title="drawerTitle" size="62%" destroy-on-close @closed="onDrawerClosed">
    <div class="space-y-3">
      <div class="flex flex-wrap items-center gap-2">
        <el-tag v-if="currentRoom" size="small" effect="plain">T{{ currentRoom.tenant_id }}</el-tag>
        <el-tag size="small" :type="roomState.locked ? 'warning' : 'info'" effect="light">
          {{ roomState.locked ? t('Locked') : t('Unlocked') }}
        </el-tag>
        <span class="text-xs text-[var(--ink-4)]">
          {{ t('Members') }}: {{ roomState.members ?? memberRows.length }} / {{ roomState.max_members || currentRoom?.max_members || '-' }}
        </span>
        <span class="text-xs text-[var(--ink-4)]">type: {{ dash(roomState.room_type) }} · video: {{ dash(roomState.video) }} · mix: {{ dash(roomState.mix) }}</span>
        <span class="text-xs text-[var(--ink-4)] ml-auto flex items-center gap-1">
          <i class="fa-solid fa-rotate" :class="membersLoading ? 'fa-spin' : ''"></i>
          {{ t('Auto refresh every 2s') }}
        </span>
      </div>

      <!-- 房间级动作 -->
      <div class="flex flex-wrap items-center gap-2">
        <el-button size="small" @click="toggleLock">
          {{ roomState.locked ? t('Unlock room') : t('Lock room') }}
        </el-button>
        <el-button size="small" @click="toggleRecord">
          {{ recording ? t('Stop recording') : t('Start recording') }}
        </el-button>
        <!-- 房间类型热切换：立即改媒体面，不断呼叫、不重新协商 SDP -->
        <el-select :model-value="roomTypeNow" size="small" style="width:160px"
          :title="mcuOverCapacity
            ? t('MCU tiles full') + ': ' + videoMemberCount + '/' + layoutCells +
              ' — ' + t('switch again after someone leaves, or use speaker layout')
            : t('Switch room type in realtime')" @change="switchRoomType">
          <el-option value="voice" :label="t('Voice only')"></el-option>
          <el-option value="sfu" label="SFU" :disabled="!capsSfu"></el-option>
          <el-option value="mcu" label="MCU"
            :disabled="!capsMcu || mcuOverCapacity"></el-option>
        </el-select>
        <el-select v-model="floorExt" size="small" style="width:170px" clearable
          :placeholder="t('Video floor member')">
          <el-option v-for="m in memberRows" :key="m.seq" :value="m.ext"
            :label="m.ext + ' (' + (m.role || '-') + ')'"></el-option>
        </el-select>
        <el-button size="small" :disabled="!floorExt" @click="setFloor">{{ t('Give floor') }}</el-button>
        <el-button size="small" :disabled="!floorExt" @click="clearFloor">{{ t('Cancel floor') }}</el-button>
        <el-popconfirm :title="t('Delete this conference room configuration?')" @confirm="destroyRoom">
          <template #reference>
            <el-button size="small" type="danger" plain>{{ t('Destroy room') }}</el-button>
          </template>
        </el-popconfirm>
      </div>

      <div v-if="membersError" class="p-2 rounded text-xs tint-danger">
        <i class="fa-solid fa-triangle-exclamation mr-1"></i>{{ membersError }}
      </div>

      <el-table :data="memberRows" border stripe size="small" style="width:100%">
        <el-table-column prop="seq" label="#" width="55" align="center"></el-table-column>
        <el-table-column :label="t('Member / Extension')" min-width="130">
          <template #default="{ row }">{{ dash(row.ext) }}</template>
        </el-table-column>
        <el-table-column :label="t('Role')" width="110" align="center">
          <template #default="{ row }">
            <el-tag size="small" effect="light" :type="row.role === 'moderator' ? 'success' : 'info'">
              {{ dash(row.role) }}
            </el-tag>
          </template>
        </el-table-column>
        <el-table-column :label="t('Muted')" width="80" align="center">
          <template #default="{ row }">
            <span :class="row.muted ? 'text-amber-600' : 'text-slate-500'">{{ row.muted ? t('Yes') : t('No') }}</span>
          </template>
        </el-table-column>
        <el-table-column :label="t('Video')" width="90" align="center">
          <template #default="{ row }">{{ dash(row.video) }}</template>
        </el-table-column>
        <el-table-column :label="t('Floor')" width="80" align="center">
          <template #default="{ row }">{{ dash(row.floor) }}</template>
        </el-table-column>
        <el-table-column :label="t('Joined for')" width="100" align="center">
          <template #default="{ row }">{{ fmtDuration(row.duration_s) }}</template>
        </el-table-column>
        <el-table-column :label="t('Last spoke')" width="110" align="center">
          <template #default="{ row }">
            <span v-if="row.talking" class="text-emerald-600">{{ t('Speaking') }}</span>
            <span v-else>{{ dash(row.last_talk) }}</span>
          </template>
        </el-table-column>
        <el-table-column :label="t('Actions')" width="250" align="center" fixed="right">
          <template #default="{ row }">
            <el-button link type="danger" size="small" @click="kickMember(row)">{{ t('Hangup') }}</el-button>
            <el-button link size="small" @click="toggleMute(row)">{{ row.muted ? t('Unmute') : t('Mute') }}</el-button>
            <el-button link type="primary" size="small" @click="makeModerator(row)">{{ t('Moderator') }}</el-button>
            <el-button link size="small" @click="transferMember(row)">{{ t('Transfer') }}</el-button>
          </template>
        </el-table-column>
        <template #empty>
          <div class="py-8 text-center text-[var(--ink-4)]">
            <i class="fa-regular fa-user text-2xl block mb-2 opacity-60"></i>
            {{ t('No members in this room') }}
          </div>
        </template>
      </el-table>
    </div>
  </el-drawer>

  <!-- ============ 生成拨号规则 ============ -->
  <el-dialog v-model="ruleOpen" :title="t('Generate dialplan rule')" width="520px">
    <el-form tag="div" label-position="top">
      <el-form-item :label="t('Conference room')">
        <el-input :model-value="ruleRoom ? `${ruleRoom.name}@${ruleRoom.profile || 'default'}` : ''" disabled></el-input>
      </el-form-item>
      <el-form-item :label="t('Dialplan profile (context)')">
        <el-select v-model="ruleProfile" style="width:100%" filterable allow-create default-first-option>
          <el-option v-for="o in profileOptions" :key="o.value" :value="o.value" :label="o.label"></el-option>
        </el-select>
        <div class="text-xs text-slate-400 mt-1">
          {{ t('Rules live in that profile; the generated target is conference:<room>@<profile>') }}
        </div>
      </el-form-item>
      <el-form-item :label="t('Generated rule')">
        <div class="text-xs text-slate-500 w-full space-y-1">
          <div>match_expr = <code class="bg-slate-100 px-1 rounded">={{ ruleRoom?.name }}</code></div>
          <div>target = <code class="bg-slate-100 px-1 rounded">conference:{{ ruleRoom?.name }}@{{ ruleProfile }}</code></div>
          <div>enabled = 1 · app_chain = []</div>
          <div class="text-slate-400">
            {{ t('match_expr uses the "=" exact-match form of the core dialplan (dp_parse_match)') }}
          </div>
        </div>
      </el-form-item>
    </el-form>
    <template #footer>
      <el-button @click="ruleOpen = false">{{ t('Cancel') }}</el-button>
      <el-button type="primary" :loading="ruleSaving" @click="createRule">{{ t('Create rule') }}</el-button>
    </template>
  </el-dialog>
</template>

<script setup>
import { ref, computed, onBeforeUnmount } from 'vue';
import { ElMessage, ElMessageBox } from 'element-plus';
import CrudTable from '@/components/CrudTable.vue';
import ConfRoomEditor from '@/components/editors/ConfRoomEditor.vue';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const tableRef = ref(null);

const entity = computed(() => ({
  label: t('Conference rooms'),
  icon: 'fa-solid fa-users-rectangle',
}));

// 列全用 type:'text'：会议列表接口没有 enabled 过滤参数，
// 用 bool 列会让顶部出现一个点了也不生效的启用/禁用过滤。
const columns = computed(() => [
  { key: 'tenant_id', label: t('Tenant ID'), type: 'text' },
  { key: 'name', label: t('Name'), type: 'text' },
  { key: 'display_name', label: t('Display name'), type: 'text' },
  { key: 'profile', label: 'Profile', type: 'text' },
  { key: 'max_members', label: t('Max members'), type: 'text' },
  { key: 'audio_codecs', label: t('Audio codecs'), type: 'text' },
  { key: 'video', label: t('Video'), type: 'text' },
  { key: 'locked', label: t('Room locked'), type: 'text' },
]);

const formSchema = computed(() => [
  // tenant_id / name 是房间身份（会议 URL = <name>@<profile>），创建后不可改
  { key: 'tenant_id', label: t('Tenant'), type: 'async-select', omitOnUpdate: true,
    help: t('Owner tenant (the SIP realm sent to core)'), section: t('Basics') },
  { key: 'name', label: t('Room name'), type: 'text', omitOnUpdate: true,
    help: t('Letters/digits/_/- only, max 32; the room URL is <name>@<profile>'), section: t('Basics') },
  { key: 'profile', label: 'Profile', type: 'text', default: 'default',
    help: t('Conference profile name (default: default)'), section: t('Basics') },
  { key: 'max_members', type: 'hidden', default: 32 },
  { key: 'pin', label: t('Join PIN'), type: 'text', default: '',
    help: t('Empty = join without PIN'), half: true, section: t('Authentication') },
  { key: 'mod_pin', label: t('Moderator PIN'), type: 'text', default: '',
    help: t('Empty = no moderator PIN'), half: true, section: t('Authentication') },
  { key: 'audio_codecs', label: t('Audio codecs'), type: 'text', default: 'PCMA,PCMU',
    help: t('Comma separated codec preference'), section: t('Media') },
  // 以下字段由 ConfRoomEditor 渲染（hidden:true = 跳过 CrudTable 通用渲染，但 form 会初始化、save 会提交）
  { key: 'enabled', hidden: true, default: true },
  { key: 'display_name', hidden: true, default: '' },
  { key: 'layout', hidden: true, default: 'grid-2x2' },
  { key: 'video_codec', hidden: true, default: 'h264' },
  { key: 'welcome_sound', hidden: true, default: '' },
  { key: 'moh_sound', hidden: true, default: '' },
  { key: 'video', hidden: true, default: false },
  { key: 'video_mode', hidden: true, default: 'sfu' },
  { key: 'mix_mode', hidden: true, default: 1 },
  { key: 'announce_join_leave', hidden: true, default: false },
  { key: 'wait_for_moderator', hidden: true, default: false },
  { key: 'record_enabled', hidden: true, default: false },
  { key: 'locked', hidden: true, default: false },
]);

// asyncLoaders：动态下拉数据源（与 Queues 一致）
const asyncLoaders = {
  tenant_id: async () => {
    try {
      const r = await API.get('/tenants?limit=500&offset=0');
      const opts = (r.items || []).map(x => ({ value: x.id, label: x.tenant_name + (x.enabled ? '' : t(' (Disable)')) }));
      if (!opts.length) console.warn('[tenant_id async-loader] /tenants 返回空列表——检查 DB 是否有DefaultTenant');
      return opts;
    } catch (e) {
      console.error('[tenant_id async-loader] /tenants 加载失败:', e.message || e);
      return [];
    }
  },
};

// ===================== 实时成员（轮询） =====================
const POLL_MS = 2000;
const membersOpen = ref(false);
const currentRoom = ref(null);
const roomState = ref({});
const memberRows = ref([]);
const membersError = ref('');
const membersLoading = ref(false);
const recording = ref(false);
const floorExt = ref('');
let pollTimer = null;

// ===================== 房间类型（voice / sfu / mcu） =====================
// C 侧 list 头部带回 room_type 与 caps 位（bit0=SFU, bit1=MCU）；
// 切换走 POST /conferences/:id/room_type，以后端返回的 effective 为准。
const roomTypeNow = computed(() => {
  const rt = roomState.value.room_type;
  if (rt) return rt;
  const v = roomState.value.video;
  return v && v !== 'off' ? 'sfu' : 'voice';
});
const capsSfu = computed(() => (Number(roomState.value.caps ?? 1) & 1) !== 0);
const capsMcu = computed(() => (Number(roomState.value.caps ?? 0) & 2) !== 0);

// MCU 一帧只能画固定格子数（与 C 侧 ce_layout_cells / vmi_apply_layout 一致）。
// 房间里有视频的成员超过格子数时，C 侧会强制降级 SFU，所以这里直接置灰，
// 避免"点了 MCU 又立刻跳回 SFU"的来回闪。大房间请改用 speaker 布局
// （只画主讲人一路，CPU 与 SFU 相当）。
const layoutCells = computed(() => {
  const lay = roomState.value.layout || currentRoom.value?.layout || '';
  if (!lay) return 9;              // 拿不到布局时按最大格子数，避免误禁
  if (lay === 'speaker') return 1;
  if (lay === '1+5') return 6;
  if (lay === 'grid-3x3') return 9;
  return 4;                        // grid-2x2 及未知布局
});
const videoMemberCount = computed(() =>
  memberRows.value.filter(m => Number(m.video) === 1 || m.video === true).length);
const mcuOverCapacity = computed(() => videoMemberCount.value > layoutCells.value);

async function switchRoomType(v) {
  if (!v) return;
  const r = await roomAction('room_type', { room_type: v },
    t('Room type') + ': ' + v);
  // 引擎按容量/能力降级时（如 mcu 格子不够），以后端 effective 为准并明确告知，
  // 不静默改类型。
  const eff = r && typeof r === 'object' ? r.effective : '';
  if (eff && eff !== v) {
    ElMessage.warning(t('Requested') + ' ' + v + ' → ' + t('effective') + ' ' + eff +
      ' (' + t('MCU tiles full') + ')');
  }
}

const drawerTitle = computed(() =>
  currentRoom.value
    ? t('Live members') + ' — ' + currentRoom.value.name
    : t('Live members'),
);

function dash(v) {
  return v === null || v === undefined || v === '' ? '-' : v;
}

// 入会时长：<1min 显示秒，<1h 显示分秒，超过显示时分
function fmtDuration(s) {
  const n = Number(s);
  if (!Number.isFinite(n) || n < 0) return '-';
  const h = Math.floor(n / 3600);
  const m = Math.floor((n % 3600) / 60);
  const sec = Math.floor(n % 60);
  if (h > 0) return `${h}h${String(m).padStart(2, '0')}m`;
  if (m > 0) return `${m}m${String(sec).padStart(2, '0')}s`;
  return `${sec}s`;
}

async function loadMembers() {
  if (!currentRoom.value) return;
  membersLoading.value = true;
  try {
    const r = await API.get(`/conferences/${currentRoom.value.id}/members`);
    roomState.value = r?.room || {};
    memberRows.value = r?.members || [];
    membersError.value = '';
  } catch (e) {
    // 轮询失败不清空上一帧数据，只提示（房间被删/核心未接线时常见）
    membersError.value = t('Load members failed: ') + (e.message || e);
  } finally {
    membersLoading.value = false;
  }
}

function startPolling() {
  stopPolling();
  pollTimer = setInterval(loadMembers, POLL_MS);
}

function stopPolling() {
  if (pollTimer) { clearInterval(pollTimer); pollTimer = null; }
}

function onDrawerClosed() {
  stopPolling();
  currentRoom.value = null;
  memberRows.value = [];
  roomState.value = {};
  membersError.value = '';
  floorExt.value = '';
}

onBeforeUnmount(stopPolling);

function openMembers(row) {
  currentRoom.value = row;
  roomState.value = {};
  memberRows.value = [];
  membersError.value = '';
  floorExt.value = '';
  recording.value = !!row.record_enabled;
  membersOpen.value = true;
  loadMembers();
  startPolling();
}

// 动作统一走这里：调用成功后立刻刷新成员表（不依赖下一次轮询）
// 返回是否成功，供需要本地状态翻转的调用方（如录音开关）判断
async function roomAction(path, body, okMsg) {
  if (!currentRoom.value) return false;
  try {
    const r = await API.post(`/conferences/${currentRoom.value.id}/${path}`, body);
    if (okMsg) ElMessage.success(okMsg);
    await loadMembers();
    return r ?? true;
  } catch (e) {
    ElMessage.error(t('Action failed: ') + (e.message || e));
    return false;
  }
}

function toggleLock() {
  const locking = !roomState.value.locked;
  roomAction(locking ? 'lock' : 'unlock', {}, locking ? t('Room locked') : t('Room unlocked'));
}

async function toggleRecord() {
  const action = recording.value ? 'stop' : 'start';
  const ok = await roomAction('record', { action }, action === 'stop' ? t('Recording stopped') : t('Recording started'));
  if (ok) recording.value = action !== 'stop';
}

function setFloor() {
  if (!floorExt.value) return;
  roomAction('floor', { ext: floorExt.value }, t('Floor granted') + ': ' + floorExt.value);
}

function clearFloor() {
  roomAction('floor', { ext: '' }, t('Floor released'));
}

async function kickMember(row) {
  try {
    await ElMessageBox.confirm(t('Hang up member ') + dash(row.ext) + '?', t('Confirm'), { type: 'warning' });
  } catch (e) { return; }
  roomAction('kick/' + encodeURIComponent(row.ext), {}, t('Member hangup') + ': ' + dash(row.ext));
}

function toggleMute(row) {
  // body 形式：{ ext, muted } —— 路径参数形式 /mute/:member 后端仍然保留
  roomAction('mute', { ext: row.ext, muted: !row.muted },
    (!row.muted ? t('Muted') : t('Unmuted')) + ': ' + dash(row.ext));
}

function makeModerator(row) {
  roomAction('moderator', { ext: row.ext }, t('Moderator set') + ': ' + dash(row.ext));
}

async function transferMember(row) {
  let value = '';
  try {
    const r = await ElMessageBox.prompt(
      t('Target room name (or room@profile)'),
      t('Transfer member ') + dash(row.ext),
      { inputPlaceholder: 'other', inputValue: '' },
    );
    value = (r.value || '').trim();
  } catch (e) { return; }
  if (!value) { ElMessage.warning(t('Target room is required')); return; }
  roomAction('transfer', { ext: row.ext, room: value }, t('Transferred') + ': ' + dash(row.ext) + ' → ' + value);
}

async function destroyRoom() {
  if (!currentRoom.value) return;
  const id = currentRoom.value.id;
  try {
    await API.del(`/conferences/${id}`);
    ElMessage.success(t('Conference room deleted'));
    membersOpen.value = false;
    // 列表在 CrudTable 内部：用它的 reload 立即刷新，而不是等下一次搜索
    tableRef.value?.reload?.();
  } catch (e) {
    ElMessage.error(t('Delete failed: ') + (e.message || e));
  }
}

// ===================== 生成拨号规则 =====================
const ruleOpen = ref(false);
const ruleRoom = ref(null);
const ruleProfile = ref('internal');
const ruleSaving = ref(false);
const profileOptions = ref([]);

// 拨号 profile 列表：与 DialplanRules.vue 的「Profile (= FreeSWITCH context)」同一来源
async function fetchProfiles() {
  try {
    const r = await API.get('/sip-profiles?limit=500&offset=0');
    profileOptions.value = (r.items || []).map(p => ({ value: p.name, label: p.name }));
  } catch (e) {
    profileOptions.value = [];
  }
  if (!profileOptions.value.length) {
    // 后端不可用时的兜底：dialplan 的两个内置上下文
    profileOptions.value = [
      { value: 'internal', label: 'internal' },
      { value: 'external', label: 'external' },
    ];
  }
}

function openRule(row) {
  ruleRoom.value = row;
  ruleProfile.value = 'internal';
  ruleOpen.value = true;
  if (!profileOptions.value.length) fetchProfiles();
}

async function createRule() {
  const room = ruleRoom.value;
  if (!room) return;
  const profile = (ruleProfile.value || '').trim();
  if (!profile) { ElMessage.warning(t('Dialplan profile is required')); return; }
  ruleSaving.value = true;
  try {
    // 后端 DialplanRuleCreate：enabled 是 bool，app_chain 是 JSON 文本（TEXT 列）
    const payload = {
      tenant_id: room.tenant_id || API.tenantId(),
      name: t('Conference ') + room.name + t(' direct in'),
      profile_name: profile,
      src_ip_cidr: '0.0.0.0/0',
      // C 侧 dp_parse_match：'=' 前缀 = 精确匹配（裸 "exact xxx" 会被当成数字通配，永不命中）
      match_expr: '=' + room.name,
      caller_match: '',
      prio: 1,
      strip: 0,
      target: 'conference:' + room.name + '@' + profile,
      rec_action: 0,
      rec_path_template: '',
      rec_fmt: '',
      force_prack: 0,
      force_precondition: 0,
      force_timer: 0,
      force_gruu: 0,
      sched_hangup_s: 0,
      originate_call_timeout_s: 0,
      action_json: '{}',
      app_chain: '[]',
      enabled: true,
      description: t('Auto-generated: dialing ') + room.name + t(' joins the room'),
    };
    await API.post('/dialplan-rules', payload);
    ruleOpen.value = false;
    ElMessage.success(t('Rule created — dial ') + room.name + t(' to join'));
  } catch (e) {
    ElMessage.error(t('Create rule failed: ') + (e.message || e));
  } finally {
    ruleSaving.value = false;
  }
}
</script>
