<template>
  <div class="struct-editor">
    <div class="struct-header">
      <span class="font-semibold">{{ t('Media & join options') }}</span>
      <span class="text-gray-400 text-[11px]">{{ t('Pushed to core via conference.reload on save') }}</span>
    </div>

    <!-- 启用开关：停用的房间不下发给核心（enabled=0 仍保留在库里，便于先配后开） -->
    <div class="struct-row">
      <span class="struct-label">{{ t('Enabled') }}</span>
      <el-switch v-model="form.enabled" class="mx-2" :active-text="t('ON')" :inactive-text="t('OFF')" />
      <span class="hint ml-auto">{{ t('Disabled rooms stay in DB but are skipped on reload') }}</span>
    </div>

    <div class="struct-row">
      <span class="struct-label">{{ t('Display name') }}</span>
      <el-input v-model="form.display_name" size="small" style="width:240px"
        :placeholder="t('Shown in listings, e.g. Board meeting room')" clearable></el-input>
    </div>

    <!-- 人数：C 侧 CONF_MEMBER_MAX = 32，后端也按 32 硬校验（超过直接 400） -->
    <div class="struct-row">
      <span class="struct-label">{{ t('Max members') }}</span>
      <el-slider v-model="form.max_members" :min="1" :max="32" :step="1" show-input
        :show-input-controls="false" size="small" style="width:280px;margin-left:8px"></el-slider>
      <span class="hint ml-auto">{{ t('Engine hard cap: 32') }}</span>
    </div>

    <!-- 房间类型：voice=纯语音 / sfu=单源转发 / mcu=服务端合屏（FFmpeg）。
         内部仍写 video + video_mode：C 侧只在 video_mode=none 时摘掉 m=video，
         所以这里两者必须同步改，不能只改一个。 -->
    <div class="struct-row">
      <span class="struct-label">{{ t('Room type') }}</span>
      <el-select v-model="roomType" size="small" style="width:220px">
        <el-option value="voice" :label="t('Voice only (no video)')"></el-option>
        <el-option value="sfu" :label="t('SFU (forward one video source)')"></el-option>
        <el-option value="mcu" :label="t('MCU (server-side video mixing)')"></el-option>
      </el-select>
      <span class="hint ml-auto">{{ t('MCU needs FFmpeg; it shows up to 1/4/6/9 tiles by layout, more video members auto-fall back to SFU (use speaker for big rooms)') }}</span>
    </div>
    <div v-if="roomType === 'sfu'" class="struct-row">
      <span class="struct-label">{{ t('Follow speaker') }}</span>
      <el-switch v-model="followSpeaker" class="mx-2" :active-text="t('ON')" :inactive-text="t('OFF')" />
      <span class="hint ml-auto">{{ t('Only forward the floor / active speaker') }}</span>
    </div>
    <div v-if="showLayout" class="struct-row">
      <span class="struct-label">{{ t('Video layout') }}</span>
      <el-select v-model="form.layout" size="small" style="width:200px">
        <el-option v-for="o in layouts" :key="o.value" :label="o.label" :value="o.value"></el-option>
      </el-select>
      <span class="hint ml-auto">{{ t('Server-side tile arrangement for MCU; speaker follows the active talker and is the cheapest for big rooms') }}</span>
    </div>
    <div v-if="roomType !== 'voice'" class="struct-row">
      <span class="struct-label">{{ t('Video codec') }}</span>
      <el-select v-model="form.video_codec" size="small" style="width:200px">
        <el-option v-for="o in videoCodecs" :key="o.value" :label="o.label" :value="o.value"></el-option>
      </el-select>
      <span class="hint ml-auto">{{ t('Preferred RTP codec both sides must negotiate; MCU encoder matches this') }}</span>
    </div>

    <!-- 混音模式：1=single-talker（单讲者，默认：谁大声全场听谁） 2=all（全员混音） -->
    <div class="struct-row">
      <span class="struct-label">{{ t('Mix mode') }}</span>
      <el-select v-model="form.mix_mode" size="small" style="width:200px">
        <el-option :label="t('single-talker')" :value="1"></el-option>
        <el-option :label="t('all (mix everyone)')" :value="2"></el-option>
      </el-select>
      <span class="hint ml-auto">{{ t('single-talker = loudest speaker wins (low load); all = everyone summed') }}</span>
    </div>

    <!-- 声音文件：留空 = 走核心默认提示音 -->
    <div class="struct-row">
      <span class="struct-label">{{ t('Welcome sound') }}</span>
      <el-input v-model="form.welcome_sound" size="small" style="width:240px"
        :placeholder="t('e.g. welcome.wav (empty = default prompt)')" clearable></el-input>
    </div>
    <div class="struct-row">
      <span class="struct-label">{{ t('MOH sound') }}</span>
      <el-input v-model="form.moh_sound" size="small" style="width:240px"
        :placeholder="t('Hold music while waiting (empty = default)')" clearable></el-input>
    </div>

    <div class="struct-row">
      <span class="struct-label">{{ t('Announce join/leave') }}</span>
      <el-switch v-model="form.announce_join_leave" class="mx-2" :active-text="t('ON')" :inactive-text="t('OFF')" />
      <span class="hint ml-auto">{{ t('Play a name announcement when members enter or exit') }}</span>
    </div>
    <div class="struct-row">
      <span class="struct-label">{{ t('Wait for moderator') }}</span>
      <el-switch v-model="form.wait_for_moderator" class="mx-2" :active-text="t('ON')" :inactive-text="t('OFF')" />
      <span class="hint ml-auto">{{ t('Members hear MOH until a moderator joins; set with moderator PIN above') }}</span>
    </div>
    <div class="struct-row">
      <span class="struct-label">{{ t('Allow recording') }}</span>
      <el-switch v-model="form.record_enabled" class="mx-2" :active-text="t('ON')" :inactive-text="t('OFF')" />
      <span class="hint ml-auto">{{ t('Enables record start/stop from the live Members panel; files land in records/') }}</span>
    </div>
    <div class="struct-row">
      <span class="struct-label">{{ t('Room locked') }}</span>
      <el-switch v-model="form.locked" class="mx-2" :active-text="t('ON')" :inactive-text="t('OFF')" />
      <span class="hint ml-auto">{{ t('Reject new joiners once the room reaches its live session state') }}</span>
    </div>
  </div>
</template>

<script setup>
// 会议室的「媒体 / 入会策略」字段编辑器。
// 直接编辑父级 CrudTable 的实时 form 对象（与 Queues.vue 用 #dialog-extra 传 form 一致）：
// 这些键在 formSchema 里是 type:'hidden'（由本组件渲染，save() 仍会随表单提交）。
import { computed, watch } from 'vue';
import { t } from '@/stores/i18n.js';

const props = defineProps({
  form: { type: Object, required: true },
});

// 旧数据里可能是 128（历史默认值），进编辑器直接压到硬上限，避免保存时被后端 400 顶回来
watch(
  () => props.form.max_members,
  (v) => {
    const n = Number(v);
    if (Number.isFinite(n) && n > 32) props.form.max_members = 32;
  },
  { immediate: true },
);

// 混音模式：历史库默认值 0 的语义是"单讲者"（核心侧同样按单讲者处理），
// 进编辑器统一显示为 1；2 才表示全员混音。
watch(
  () => props.form.mix_mode,
  (v) => {
    if (Number(v) === 0) props.form.mix_mode = 1;
  },
  { immediate: true },
);

// 房间类型（UI 语义层）↔ video/video_mode 的映射，与 C 侧
// conf_room_type_name()/conf_room_type_apply() 完全一致：
//   voice ↔ video=0, video_mode=none
//   sfu   ↔ video=1, video_mode=sfu（floor 为"跟随发言人"策略）
//   mcu   ↔ video=1, video_mode=layout
const roomType = computed({
  get: () => {
    const mode = props.form.video_mode || 'sfu';
    if (!props.form.video || mode === 'none' || mode === 'off') return 'voice';
    return mode === 'layout' ? 'mcu' : 'sfu';
  },
  set: (v) => {
    props.form.video = v !== 'voice';
    if (v === 'voice') props.form.video_mode = 'none';
    else if (v === 'mcu') props.form.video_mode = 'layout';
    else props.form.video_mode = 'sfu';
  },
});

// SFU 的选源策略：开 = floor（只跟发言人），关 = 自动选最近有视频的说话人
const followSpeaker = computed({
  get: () => props.form.video_mode === 'floor',
  set: (v) => {
    if (v) props.form.video_mode = 'floor';
    else if (props.form.video_mode === 'floor') props.form.video_mode = 'sfu';
  },
});

// 布局只在 MCU（服务端排版合屏）下有意义
const showLayout = computed(() => roomType.value === 'mcu');

const layouts = [
  { value: 'grid-2x2', label: t('grid-2x2 (4 tiles)') },
  { value: 'grid-3x3', label: t('grid-3x3 (9 tiles)') },
  { value: '1+5', label: t('1+5 (speaker + 5)') },
  { value: 'speaker', label: t('speaker (active talker only)') },
];

const videoCodecs = [
  { value: 'h264', label: 'H.264' },
  { value: 'h265', label: 'H.265' },
  { value: 'vp8', label: 'VP8' },
  { value: 'vp9', label: 'VP9' },
];
</script>
