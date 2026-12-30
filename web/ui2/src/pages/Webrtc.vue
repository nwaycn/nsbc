<template>
  <div class="space-y-6">
    <div class="ui-page-head">
      <span class="ui-page-icon"><i class="fa-solid fa-video"></i></span>
      <h2 class="ui-page-title">{{ t('WebRTC peer-to-peer') }}</h2>
      <span class="text-xs text-gray-400">JsSIP 3.10 + WSS + STUN + nsbcd</span>
    </div>

    <div v-if="!isSecure" class="bg-yellow-50 border border-yellow-200 rounded-lg p-4 text-sm text-yellow-800">
      <i class="fa-solid fa-triangle-exclamation mr-2"></i>
      {{ t('getUserMedia requires HTTPS or localhost. Current: ') }}<code>{{ location }}</code>
    </div>

    <div class="bg-white rounded-lg border p-5 space-y-4">
      <h3 class="font-medium">{{ t('SIP Register ') }}<span class="text-xs text-gray-400 font-normal">{{ t('· Realm = tenant name') }}</span></h3>
      <div class="grid grid-cols-2 gap-3">
        <div><label class="text-xs text-gray-500">{{ t('WSS server') }}</label>
          <input v-model="wssServer" class="w-full border rounded px-2 py-1 text-sm" :disabled="registered" /></div>
        <div><label class="text-xs text-gray-500">{{ t('STUN server') }}</label>
          <input v-model="stunServer" class="w-full border rounded px-2 py-1 text-sm" :disabled="registered" /></div>
        <div><label class="text-xs text-gray-500">{{ t('Extension (username)') }}</label>
          <input v-model="username" class="w-full border rounded px-2 py-1 text-sm" :disabled="registered" /></div>
        <div><label class="text-xs text-gray-500">{{ t('Password') }}</label>
          <input v-model="password" type="password" class="w-full border rounded px-2 py-1 text-sm" :disabled="registered" /></div>
        <div class="col-span-2"><label class="text-xs text-gray-500">{{ t('Realm / Tenant') }}</label>
          <input v-model="realm" @change="onRealmChange"
                 class="w-full border rounded px-2 py-1 text-sm" :disabled="registered"
                 :placeholder="t('nsbc.local · SIP auth realm / tenant unique id')" /></div>
      </div>
      <div class="flex gap-2 items-center">
        <el-button v-if="!registered" type="primary" size="small" @click="doRegister"
          :loading="registering" :disabled="registering">
          <i class="fa-solid fa-right-to-bracket mr-1"></i>{{ t('Register') }}
        </el-button>
        <el-button v-else type="danger" size="small" @click="doUnregister">
          <i class="fa-solid fa-right-from-bracket mr-1"></i>{{ t('Unregister') }}
        </el-button>
        <span class="text-xs" :class="regClass">{{ regStatus }}</span>
      </div>
    </div>

    <div class="bg-white rounded-lg border p-5 space-y-4">
      <h3 class="font-medium">{{ t('Dial / call') }}</h3>
      <div class="flex gap-2 items-center">
        <input v-model="target" :placeholder="'sip:1002@' + realm"
               class="border rounded px-2 py-1 text-sm flex-1" :disabled="!registered || inCall" />
        <el-button type="success" size="small" @click="doCall" :disabled="!registered || (inCall && !pendingSession)">
          <i class="fa-solid fa-phone mr-1"></i>{{ t('Call') }}
        </el-button>
        <el-button type="danger" size="small" @click="doHangup" :disabled="!inCall && !pendingSession">
          <i class="fa-solid fa-phone-slash mr-1"></i>{{ t('Hangup') }}
        </el-button>
      </div>
      <div v-if="incomingCall" class="bg-yellow-50 border border-yellow-300 rounded p-3 flex justify-between items-center">
        <span class="text-sm">📞 {{ t('Incoming:') }} {{ incomingFrom }}</span>
        <div class="flex gap-2">
          <el-button type="success" size="small" @click="doAccept">{{ t('Accept') }}</el-button>
          <el-button type="danger" size="small" @click="doReject">{{ t('Reject') }}</el-button>
        </div>
      </div>
      <!-- 增强：Hold + DTMF -->
      <div v-if="inCall" class="flex gap-2">
        <button @click="doHold" class="px-3 py-1 text-sm border rounded">
          <i class="fa-solid" :class="held ? 'fa-pause' : 'fa-play'"></i> {{ held ? t('Resume') : t('Hold') }}
        </button>
      </div>
    </div>

    <div class="bg-white rounded-lg border p-5 space-y-4">
      <h3 class="font-medium">{{ t('Media') }}</h3>
      <div class="grid grid-cols-2 gap-4">
        <div class="space-y-1">
          <div class="text-xs text-gray-500">{{ t('Local') }} <span v-if="localStream?.getVideoTracks?.().length" class="text-green-500">●</span></div>
          <video ref="localVideo" autoplay muted playsinline
                 class="w-full rounded bg-black border" style="height:200px"></video>
        </div>
        <div class="space-y-1">
          <div class="text-xs text-gray-500">{{ t('Remote') }} <span :class="inCall ? 'text-green-500' : 'text-gray-400'">●</span></div>
          <video ref="remoteVideo" autoplay playsinline
                 class="w-full rounded bg-black border" style="height:200px"></video>
        </div>
      </div>
      <div class="flex gap-2">
        <button @click="toggleAudio" :disabled="!inCall"
                class="px-3 py-1 text-sm border rounded" :class="audioMuted ? 'bg-gray-100' : 'bg-blue-50 text-blue-600'">
          <i class="fa-solid" :class="audioMuted ? 'fa-microphone-slash' : 'fa-microphone'"></i> {{ audioMuted ? t('Unmute') : t('Mute') }}
        </button>
        <button @click="toggleVideo" :disabled="!inCall"
                class="px-3 py-1 text-sm border rounded" :class="videoOff ? 'bg-gray-100' : 'bg-blue-50 text-blue-600'">
          <i class="fa-solid" :class="videoOff ? 'fa-video-slash' : 'fa-video'"></i> {{ videoOff ? t('Start Video') : t('Stop Video') }}
        </button>
      </div>
    </div>

    <div class="bg-white rounded-lg border p-5 space-y-3">
      <h3 class="font-medium">{{ t('DataChannel') }}</h3>
      <div class="flex gap-2">
        <input v-model="dcMsg" @keyup.enter="dcSend" :placeholder="t('Type a message and press Enter...')"
               class="border rounded px-2 py-1 text-sm flex-1" :disabled="!dcOpen" />
        <el-button type="primary" size="small" @click="dcSend" :disabled="!dcOpen || !dcMsg.trim()">{{ t('Send') }}</el-button>
      </div>
      <div class="border rounded p-2 text-xs bg-gray-50 h-40 overflow-y-auto space-y-0.5">
        <div v-for="(l, i) in dcLogs" :key="i" :class="l.incoming ? 'text-blue-600' : 'text-gray-600'">
          {{ l.incoming ? '◀' : '▶' }} {{ l.text }}
        </div>
        <div v-if="dcLogs.length === 0" class="text-gray-400">{{ t('Waiting for the DataChannel to open...') }}</div>
      </div>
    </div>

    <div class="bg-white rounded-lg border p-5 space-y-2">
      <h3 class="font-medium">{{ t('SIP Log') }}</h3>
      <div ref="sipLog" class="border rounded p-2 text-xs bg-gray-900 text-green-400 h-48 overflow-y-auto font-mono">
        <div v-for="(l, i) in sipLogs" :key="i" v-html="l"></div>
      </div>
    </div>
  </div>
</template>

<script setup>
// WebRTC 双端互通 1:1 复刻自旧版 web/static/js/pages-webrtc.js
// 旧版靠 index.html 的 <script src="js/jssip-3.10.0.min.js"> 提供 JsSIP（UMD 全局）；
// 新版改为按需 script 注入（候选路径依次回退），不改 vendor 文件。
// 旧版 nsbc-phone.js 里的 PC_CONFIG / fixVideoPortForLocal / sdpCodecWhitelist /
// ensureVideoReady / tryPlayWithGesture 是全局函数，ui2 不加载该脚本 → 在本组件内内联等价实现。
import { ref, shallowRef, markRaw, onBeforeUnmount } from 'vue';
import { ElMessage } from 'element-plus';
import { t } from '@/stores/i18n.js';

// ---------------------------------------------------------------------------
// JsSIP（UMD）按需加载
// ---------------------------------------------------------------------------
const JSSIP_URLS = [
  '/js/jssip-3.10.0.min.js',          // 仓库实际位置：web/static/js/jssip-3.10.0.min.js
  '/vendor/jssip-3.10.0.min.js',      // 约定路径（若部署时放到 vendor/ 下则命中）
  '/ui2/vendor/jssip-3.10.0.min.js',
];
let jssipPromise = null;

function loadJsSIP() {
  if (window.JsSIP) return Promise.resolve(window.JsSIP);
  if (jssipPromise) return jssipPromise;
  jssipPromise = new Promise((resolve, reject) => {
    let i = 0;
    const tryNext = () => {
      if (i >= JSSIP_URLS.length) {
        jssipPromise = null;
        reject(new Error('JsSIP script not found'));
        return;
      }
      const url = JSSIP_URLS[i++];
      const s = document.createElement('script');
      s.src = url;
      s.async = true;
      s.onload = () => { if (window.JsSIP) resolve(window.JsSIP); else { s.remove(); tryNext(); } };
      s.onerror = () => { s.remove(); tryNext(); };
      document.head.appendChild(s);
    };
    tryNext();
  });
  return jssipPromise;
}

// ---------------------------------------------------------------------------
// 内联工具（等价于旧版 nsbc-phone.js 的全局工具函数）
// ---------------------------------------------------------------------------
const PC_CONFIG = {
  iceServers: [],
  iceTransportPolicy: 'all',
  bundlePolicy: 'max-bundle',
  rtcpMuxPolicy: 'require',
};
const AUDIO_KEEP_MAIN = new Set(['pcma']);
const VIDEO_KEEP_MAIN = new Set(['h264', 'vp9', 'vp8']);

// 必须在所有 patch 之前定义
function fixVideoPortForLocal(sdp) {
  const lines = sdp.split(/\r\n|\n/);
  let validPort = null;
  for (const line of lines) {
    const m = line.match(/^m=\w+ (\d+)/);
    if (m && m[1] !== '0' && m[1] !== '9') {
      validPort = m[1];
      break;
    }
  }
  if (!validPort) {
    console.log('[NSBC] 🔧 fixVideoPort: no valid port found, skip');
    return sdp;
  }
  let fixed = 0;
  for (let i = 0; i < lines.length; i++) {
    if (/^m=(audio|video) 9 /.test(lines[i])) {
      lines[i] = lines[i].replace(/^m=(audio|video) 9 /, 'm=$1 ' + validPort + ' ');
      fixed++;
    }
  }
  if (fixed > 0) {
    console.log('[NSBC] 🔧 fixVideoPort: ' + fixed + ' m-lines 9→' + validPort);
  }
  return lines.join('\r\n');
}

// SDP codec 白名单
function sdpCodecWhitelist(description) {
  if (!description?.sdp) return description;
  const lines = description.sdp.split(/\r\n|\n/);

  const ptToCodec = new Map();
  const aptToRedPts = new Map();
  for (const line of lines) {
    const rm = line.match(/^a=rtpmap:(\d+)\s+([^/\s]+)/i);
    if (rm) ptToCodec.set(rm[1], rm[2].toLowerCase());
    const fm = line.match(/^a=fmtp:(\d+)\s+apt=(\d+)/i);
    if (fm) {
      const redPt = fm[1], mainPt = fm[2];
      if (!aptToRedPts.has(mainPt)) aptToRedPts.set(mainPt, []);
      aptToRedPts.get(mainPt).push(redPt);
    }
  }

  const mKeepPts = [];
  let curMediaIdx = -1;
  let curKind = null;
  for (const line of lines) {
    if (line.startsWith('m=')) {
      curMediaIdx++;
      curKind = line.startsWith('m=audio ') ? 'audio'
               : line.startsWith('m=video ') ? 'video' : null;
      if (curKind) {
        const parts = line.split(' ');
        const pts = parts.slice(3);
        const mainKeep = curKind === 'audio' ? AUDIO_KEEP_MAIN : VIDEO_KEEP_MAIN;
        const keep = new Set();
        for (const pt of pts) {
          const codec = ptToCodec.get(pt);
          if (!codec) continue;
          if (mainKeep.has(codec)) {
            keep.add(pt);
            const reds = aptToRedPts.get(pt);
            if (reds) reds.forEach(r => keep.add(r));
          }
        }
        if (curKind === 'audio') {
          for (const pt of pts) {
            if (ptToCodec.get(pt) === 'telephone-event') keep.add(pt);
          }
        }
        mKeepPts.push(keep);
      } else {
        mKeepPts.push(null);
      }
    }
  }

  curMediaIdx = -1;
  curKind = null;
  for (let i = 0; i < lines.length; i++) {
    const line = lines[i];

    if (line.startsWith('m=')) {
      curMediaIdx++;
      curKind = line.startsWith('m=audio ') ? 'audio' : line.startsWith('m=video ') ? 'video' : null;
      const keep = mKeepPts[curMediaIdx];
      if (keep) {
        const parts = line.split(' ');
        const allPts = parts.slice(3);
        const filtered = allPts.filter(pt => keep.has(pt));
        if (filtered.length > 0) {
          lines[i] = [...parts.slice(0, 3), ...filtered].join(' ');
        }
      }
      continue;
    }

    if (line.startsWith('a=extmap-allow-mixed') || line.startsWith('a=rtcp-xr:')) {
      lines.splice(i, 1); i--; continue;
    }

    const attrMatch = line.match(/^a=(?:rtpmap|fmtp|rtcp-fb):(\d+)/);
    if (attrMatch && curKind) {
      const pt = attrMatch[1];
      const keep = mKeepPts[curMediaIdx];
      if (keep && !keep.has(pt)) {
        lines.splice(i, 1); i--;
      }
    }
  }

  return { sdp: lines.join('\r\n'), type: description.type };
}

// Chrome autoplay 策略 + play() 竞态修复
const _playingEls = new WeakMap();
function tryPlayWithGesture(el) {
  if (!el) return;
  if (!el.paused && el.readyState >= 2) return;  // 已经在播了
  if (_playingEls.has(el)) return;                // 已有 pending play()

  const p = el.play();
  if (p && typeof p.then === 'function') {
    _playingEls.set(el, p);
    p.then(() => {
      _playingEls.delete(el);
      console.log('[NSBC] ✅ 播放Success:', el.id);
    }).catch(err => {
      _playingEls.delete(el);
      console.warn('[NSBC] ⚠️ play() 失败:', el.id, err.name, err.message);
      // ★ AbortError 自动重试 500ms 后
      if (err.name === 'AbortError') {
        console.log('[NSBC] 🔁 AbortError 自动重试 500ms 后...');
        setTimeout(() => tryPlayWithGesture(el), 500);
      }
    });
  }
}

async function ensureVideoReady(stream, timeoutMs = 2500) {
  const v = stream.getVideoTracks()[0];
  if (!v) { pushSipLog(t('⚠️ no video track in the stream')); return; }
  if (v.readyState === 'live' && !v.muted) {
    pushSipLog('🎥 video track Ready (readyState=live, muted=false)');
    return;
  }
  pushSipLog(t('⏳ waiting for video unmute (readyState=') + v.readyState + ', muted=' + v.muted + ')');
  await new Promise((resolve) => {
    const done = (why) => {
      pushSipLog('🎥 video track ' + why + ' (readyState=' + v.readyState + ', muted=' + v.muted + ')');
      resolve();
    };
    const timer = setTimeout(() => done(t('timeout')), timeoutMs);
    v.addEventListener('unmute', () => { clearTimeout(timer); done('unmute'); }, { once: true });
  });
}

// ---------------------------------------------------------------------------
// 关于 addTrack：**ui2 不做任何补丁**
//
// 旧版（web/static/js/nsbc-phone.js:198-217）改写了
// RTCPeerConnection.prototype.addTrack，页面侧也额外做了一次 pre-offer addTrack。
// 这一对其实是「同一个 track 被加了两遍」：
//   · 页面侧：peerconnection 事件里 pc.addTrack(track, localStream)
//   · JsSIP：拿到我们传入的 mediaStream 后自己再加一遍
//     （vendor/jssip-3.10.0.min.js 的 _sendInitialRequest / answer()：
//      `stream.getTracks().forEach(t => connection.addTrack(t, stream))`）
// Chrome 对同一 track 第二次 addTrack 抛 InvalidAccessError，且该调用在 JsSIP 的
// promise 链里 ⇒ 通话在建链阶段失败。
//
// 但 **JsSIP 3.14.0（npm 最新版）的这段逻辑与 3.10.0 逐字相同** ⇒ 升级版本解决不了，
// 这不是 JsSIP 的版本问题。
//
// 而本组件在**两条路径上都把 mediaStream 交给了 JsSIP**（doCall / doAccept 的
// `mediaStream: localStream.value`），JsSIP 会在 createOffer()/createAnswer() **之前**
// 自己把这份流的 track 全部加进 PC（3.10.0 源码实测：answer() 内
// addTrack@2426 < setRemoteDescription@2733 < createLocalDescription@3177）。
// ⇒ 页面侧那一次 addTrack 是**纯冗余**，删掉它即可，
//    既不需要幂等补丁，也不需要改写任何原型。
//
// 实测（真实 JsSIP 驱动，见 .local/probe-sdp-parity.js）：
//   删掉页面侧 addTrack、不打任何补丁 ⇒ JsSIP 内部 addTrack 正常、senders=2、
//   offer SDP 的 m-line 与方向属性（a=sendrecv）与旧版**逐行一致**
//   （唯一差异是 Chrome 每次随机生成的 a=ssrc/cname 值）。
// ---------------------------------------------------------------------------

// Escape SIP/JsSIP-provided strings before they enter pushSipLog (rendered via v-html).
function escapeHtml(v) {
  return String(v).replace(/[&<>"']/g, c => ({
    '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;',
  }[c]));
}

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
const host = window.location.hostname || '127.0.0.1';

const wssServer = ref('wss://' + host + ':5062');
const stunServer = ref('stun:' + host + ':3478');
const username = ref('1001');
const password = ref('');
const realm = ref(localStorage.getItem('nsbc_sip_domain') || 'nsbc.local');
const target = ref('');

const ua = shallowRef(null);
const registered = ref(false);
const registering = ref(false);   // Register 进行中（防连点重复建 UA）
const regStatus = ref(t('Not registered'));
const regClass = ref('text-gray-400');

const session = shallowRef(null);        // confirmed 后的 JsSIP session
const pendingSession = shallowRef(null);  // Ringing阶段的 session（Outgoing call/Incoming未接）
const inCall = ref(false);               // confirmed = true
const incomingCall = ref(false);
const incomingFrom = ref('');
const held = ref(false);
const isHangingUp = ref(false);

const localStream = shallowRef(null);
const remoteStream = shallowRef(null);
const audioMuted = ref(false);
const videoOff = ref(false);

const dc = shallowRef(null);
const dcOpen = ref(false);
const dcMsg = ref('');
const dcLogs = ref([]);

const sipLogs = ref([]);

// ======== 铃声 ========
let ringCtx = null;   // AudioContext（Web Audio API）
let ringNodes = null;  // { o1, o2, gain, interval }  —— 正在响铃的节点
const ringPlaying = ref(false);

const location = ref(window.location.origin);
const isSecure = window.location.protocol === 'https:' || window.location.hostname === 'localhost';

const localVideo = ref(null);
const remoteVideo = ref(null);
const sipLog = ref(null);

// ---------------------------------------------------------------------------
// Log helpers
// ---------------------------------------------------------------------------
function onRealmChange() {
  const v = (realm.value || '').trim();
  if (v) {
    try { localStorage.setItem('nsbc_sip_domain', v); } catch (_) {}
    pushSipLog(t('🔄 Realm = ') + escapeHtml(v) + t(' (Tenant = SIP domain)'));
  }
}

function pushSipLog(html) {
  const ts = new Date().toLocaleTimeString();
  sipLogs.value.push('<span class="text-gray-500">[' + ts + ']</span> ' + html);
  if (sipLogs.value.length > 200) sipLogs.value.shift();
  Promise.resolve().then(() => {
    const el = sipLog.value;
    if (el) el.scrollTop = el.scrollHeight;
  });
  const plain = html.replace(/<[^>]*>/g, '');
  console.log('[NSBC] ' + plain);
}
function pushDcLog(text, incoming) {
  dcLogs.value.unshift({ text, incoming });
  if (dcLogs.value.length > 100) dcLogs.value.pop();
}

// ======== JsSIP SDP 过滤（组件自己的 handleSdpEvent）========
function _handleSdpEvent(e) {
  if (!e?.sdp) return;
  if (e.originator !== 'local') return;  // 只过滤本地
  try {
    e.sdp = fixVideoPortForLocal(e.sdp);
    const filtered = sdpCodecWhitelist({ sdp: e.sdp, type: e.type });
    e.sdp = filtered.sdp;
  } catch (err) {
    console.warn('[NSBC] Vue SDP filter failed:', err);
  }
}

function _makeSessionHandlers(isCallee) {
  return {
    peerconnection(data) {
      const pc = data.peerconnection;
      pushSipLog('🔗 PC event callee=' + isCallee);
      // ★ 这里**不要**再做 pre-offer addTrack。
      //   JsSIP 已经拿到了我们传入的 mediaStream，它自己会在 createOffer/
      //   createAnswer 之前把这份流的 track 全部加进 PC；页面再加一遍就是
      //   同一个 track 加两次 ⇒ Chrome 抛 InvalidAccessError ⇒ 建链失败。
      //   （旧版靠全局原型补丁硬吞这个冗余；ui2 直接不产生冗余。）
      _attachPC(pc);
    },
  };
}

function _attachPC(pc) {
  if (!pc) return;
  if (!remoteStream.value) remoteStream.value = markRaw(new MediaStream());

  pc.ontrack = (e) => {
    if (!remoteStream.value.getTrackById(e.track.id)) remoteStream.value.addTrack(e.track);
    Promise.resolve().then(() => {
      const rv = remoteVideo.value;
      if (rv && rv.srcObject !== remoteStream.value) rv.srcObject = remoteStream.value;
      // ★ 强制 unmute——浏览器 autoplay 策略会静默 mute 有声音的视频
      if (rv) {
        rv.muted = false;
        try { rv.unmute && rv.unmute(); } catch (_) {}
      }
      tryPlayWithGesture(rv);
    });
  };
  pc.ondatachannel = (e) => { dc.value = e.channel; bindDC(); };
  pc.onconnectionstatechange = () => {
    const st = pc.connectionState;
    if (st === 'connected' || st === 'completed') dumpMediaStats(pc, 'connected');
    if (st === 'failed' || st === 'disconnected') dumpMediaStats(pc, 'fail-' + st);
  };
  // Outgoing call侧自己建 DataChannel
  // 旧版条件是 `this.session && !this.isCallee`，但旧版从未给 this.isCallee 赋值
  // （恒为 undefined）⇒ 实际语义等同 “有 session 就建”，此处保持 1:1。
  if (session.value) {
    try { dc.value = pc.createDataChannel('nsbc-chat'); bindDC(); } catch (_) {}
  }

  // ★★★ Incoming路径关Key兜底（与 nsbc-phone.js 同步）★★★
  // JsSIP answer() 内部先 pc.setRemoteDescription(invite.sdp) → 浏览器触发 ontrack
  // 然后才 emit('peerconnection') → _attachPC Register ontrack — 时序反了！
  // Register完 ontrack 后立即扫一遍已有的 receivers，把漏掉的 track 补回来
  setTimeout(() => {
    const existing = pc.getReceivers().filter(r => r.track).length;
    const ours = remoteStream.value ? remoteStream.value.getTracks().length : 0;
    pushSipLog(t('🔍 receiver fallback: receivers=') + existing + ' remoteTracks=' + ours + ' sig=' + pc.signalingState);
    if (existing > ours) {
      pc.getReceivers().forEach(r => {
        if (r.track && !remoteStream.value.getTrackById(r.track.id)) {
          pushSipLog(t('🎬 RECOVER: track recovered from the receiver, kind=') + r.track.kind);
          remoteStream.value.addTrack(r.track);
        }
      });
      Promise.resolve().then(() => {
        const rv = remoteVideo.value;
        if (rv) {
          if (rv.srcObject !== remoteStream.value) rv.srcObject = remoteStream.value;
          rv.muted = false;
          tryPlayWithGesture(rv);
        }
      });
    }
  }, 10);
}

function _setupLocalPreview(pc) {
  if (!pc) return;
  if (!localStream.value) localStream.value = markRaw(new MediaStream());
  pc.getSenders().forEach(s => {
    if (s.track && !localStream.value.getTrackById(s.track.id)) {
      localStream.value.addTrack(s.track);
    }
  });
  const lv = localVideo.value;
  if (localStream.value.getTracks().length > 0 && lv) {
    lv.srcObject = localStream.value;
    try { lv.play().catch(() => {}); } catch (_) {}
  }
}

// ======== Register ========
async function doRegister() {
  // ★ 防重入：原来没有任何保护，连点两次 Register 会建出两个 UA，
  //   前一个既没被 unregister 也没被 stop，一直活到刷新页面（还在占着 WSS 连接）。
  if (registering.value) return;
  registering.value = true;
  let JsSIP = null;
  try {
    JsSIP = await loadJsSIP();
  } catch (e) {
    ElMessage.error(t('JsSIP is not loaded! Check the script src in index.html'));
    regStatus.value = '❌ ' + t('Error');
    regClass.value = 'text-red-500';
    registering.value = false;
    return;
  }
  regStatus.value = t('Connecting...'); regClass.value = 'text-yellow-600';

  try {
    const socket = new JsSIP.WebSocketInterface(wssServer.value);
    // ★ 抓住本次创建的实例：回调里不能再读共享的 ua.value。
    //   原来 ua.value.on('connected', () => ua.value.register()) 读的是当前 ua.value，
    //   一旦重复 Register，前一个 UA 的 connected 回调会去 register 后一个实例。
    const instance = markRaw(new JsSIP.UA({
      sockets: [socket],
      uri: 'sip:' + username.value + '@' + realm.value,
      password: password.value,
      register: false,
      session_timers: false,
      pcConfig: PC_CONFIG,
      connection_recovery_min_interval: 2,
      connection_recovery_max_interval: 30,
    }));
    ua.value = instance;

    instance.on('connecting',   () => pushSipLog('🔌 JsSIP connecting...'));
    instance.on('connected',    () => { pushSipLog('🔌 JsSIP connected'); instance.register(); });
    instance.on('disconnected', () => pushSipLog('🔌 JsSIP disconnected'));
    // 传输层建连失败（网络不通等）：必须放开 Register 按钮，否则永远卡在 loading
    instance.on('failed', (e) => {
      registering.value = false;
      regStatus.value = '❌ ' + t('Register failed');
      regClass.value = 'text-red-500';
      pushSipLog('<span class="text-red-500">TRANSPORT FAILED</span> ' + escapeHtml(e && e.cause ? e.cause : ''));
    });

    instance.on('registered', () => {
      registered.value = true;
      registering.value = false;
      regStatus.value = '✅ Registered ' + username.value;
      regClass.value = 'text-green-600';
      pushSipLog('<span class="text-green-400">REGISTERED</span> as ' + escapeHtml(username.value));
      // ★ 预热 AudioContext——Register 是用户手势，能绕过 autoplay 策略
      if (!ringCtx) {
        try { ringCtx = new (window.AudioContext || window.webkitAudioContext)(); } catch (_) {}
      }
      if (ringCtx && ringCtx.state === 'suspended') {
        ringCtx.resume().catch(() => {});
      }
    });
    instance.on('unregistered', () => {
      registered.value = false;
      regStatus.value = t('Not registered');
      regClass.value = 'text-gray-400';
      pushSipLog('<span class="text-gray-400">UNREGISTERED</span>');
    });
    instance.on('registrationFailed', (e) => {
      registering.value = false;
      regStatus.value = '❌ ' + t('Register failed');
      regClass.value = 'text-red-500';
      pushSipLog('<span class="text-red-500">REGISTRATION FAILED</span> ' + escapeHtml(e.cause));
    });

    instance.on('sip', (e) => {
      try {
        if (e.direction === 'incoming') {
          if (e.response) pushSipLog('← ' + e.response.status_code);
          else if (e.request) pushSipLog('← ' + e.request.method);
        } else if (e.direction === 'outgoing') {
          if (e.request) pushSipLog('→ ' + e.request.method);
        }
      } catch (_) {}
    });

    // ★ 统一 Session 事件绑定（Incoming路径 + Outgoing call路径都走这里）
    instance.on('newRTCSession', (e) => {
      const sess = e.session;
      const from = sess.remote_identity?.uri?.toString() || '?';

      if (e.originator === 'remote') {
        pushSipLog('<span class="text-yellow-400">📞 INCOMING</span> from ' + escapeHtml(from));
        pendingSession.value = markRaw(sess);
        incomingCall.value = true;
        incomingFrom.value = from;
        startRing();
        _bindSession(sess, true);
        // ★ 兜底：JsSIP 在 newRTCSession 之前就已 emit peerconnection + setRemoteDescription
        // session.on('peerconnection') Register太晚 → attachPC 永远不调 → ontrack 丢失
        const incomingPC = sess.connection;
        if (incomingPC) {
          pushSipLog(t('📶 callee: pc already exists — manual attachPC fallback'));
          _attachPC(incomingPC);
        }
      } else {
        pushSipLog('📤 OUTGOING to ' + escapeHtml(from));
        // ★ Outgoing call也要存 session，Ringing阶段能Hang up
        pendingSession.value = markRaw(sess);
        _bindSession(sess, false);
      }
    });

    instance.start();
  } catch (e) {
    regStatus.value = '❌ ' + t('Error');
    regClass.value = 'text-red-500';
    pushSipLog('<span class="text-red-500">EXCEPTION:</span> ' + escapeHtml(e.message || e));
  }
}

function _bindSession(sess, isCallee) {
  sess.on('sdp', _handleSdpEvent);
  sess.on('progress', (e) => {
    const r = e.response;
    pushSipLog('📞 progress: ' + (r?.status_code || '') + ' ' + escapeHtml(r?.reason_phrase || ''));
  });
  sess.on('accepted', () => pushSipLog('✅ accepted (180/183)'));
  sess.on('confirmed', () => {
    stopRing();
    pushSipLog('<span class="text-green-400">✅ CONFIRMED</span>');
    session.value = markRaw(sess);
    pendingSession.value = null;
    incomingCall.value = false;
    inCall.value = true;
    held.value = false;
    const pc = sess.connection;
    if (pc) {
      _setupLocalPreview(pc);
      _attachPC(pc);
    }
  });
  sess.on('ended', (e) => {
    stopRing();
    const org = e?.originator;
    pushSipLog('📴 ended (originator=' + org + ')');
    onCallEnd(org === 'remote' ? t('The peer hung up') : t('Local hangup'));
  });
  sess.on('failed', (e) => {
    stopRing();
    pushSipLog('<span class="text-red-500">❌ failed:</span> ' + escapeHtml(e.cause || ''));
    onCallEnd(t('failed: ') + (e.cause || ''));
  });
  // ★ Incoming路径也要绑 peerconnection——answer() 后 ontrack 在 confirmed 之前就触发，
  // 如果 _attachPC 晚于 ontrack → 远端 track 丢失 → 听不到对端声音。
  sess.on('peerconnection', _makeSessionHandlers(isCallee).peerconnection);
}

async function doUnregister() {
  try { if (ua.value) ua.value.unregister(); } catch (_) {}
  try { if (ua.value) ua.value.stop(); } catch (_) {}
  ua.value = null;
  registered.value = false;
  regStatus.value = t('Not registered');
  regClass.value = 'text-gray-400';
}

// ======== Outgoing call ========
async function doCall() {
  if (!ua.value) return;
  let tgt = target.value.trim();
  if (!tgt.startsWith('sip:')) tgt = 'sip:' + tgt;
  if (!tgt.includes('@')) tgt = tgt + '@' + realm.value;

  pushSipLog('📤 INVITE → ' + escapeHtml(tgt));

  try {
    // ★ 先 getUserMedia + ensureVideoReady（和 nsbc-phone.js 一样）
    if (!localStream.value) {
      localStream.value = markRaw(await navigator.mediaDevices.getUserMedia({ audio: true, video: true }));
      await ensureVideoReady(localStream.value);
      const lv = localVideo.value;
      if (lv) { lv.srcObject = localStream.value; tryPlayWithGesture(lv); }
      pushSipLog(t('📺 local stream ready'));
    }
  } catch (e) {
    pushSipLog('<span class="text-red-500">❌ getUserMedia FAIL:</span> ' + escapeHtml(e.message));
    return;
  }

  try {
    // eventHandlers 提前绑定 peerconnection（解决Outgoing call时序坑）
    ua.value.call(tgt, {
      mediaStream: localStream.value,
      pcConfig: PC_CONFIG,
      eventHandlers: _makeSessionHandlers(false),
    });
  } catch (e) {
    pushSipLog('<span class="text-red-500">CALL FAIL:</span> ' + escapeHtml(e.message));
  }
}

// ======== Accept ========
async function doAccept() {
  if (!pendingSession.value) return;
  stopRing();
  pushSipLog('<span class="text-green-400">✅ ACCEPT</span>');
  incomingCall.value = false;

  try {
    if (!localStream.value) {
      localStream.value = markRaw(await navigator.mediaDevices.getUserMedia({ audio: true, video: true }));
      await ensureVideoReady(localStream.value);
      const lv = localVideo.value;
      if (lv) { lv.srcObject = localStream.value; tryPlayWithGesture(lv); }
      pushSipLog(t('📺 local stream ready'));
    }
  } catch (e) {
    pushSipLog('<span class="text-red-500">❌ getUserMedia FAIL:</span> ' + escapeHtml(e.message));
    return;
  }

  try {
    pendingSession.value.answer({
      mediaStream: localStream.value,
      pcConfig: PC_CONFIG,
    });
  } catch (e) {
    pushSipLog('<span class="text-red-500">ACCEPT FAIL:</span> ' + escapeHtml(e.message));
  }
}

function doReject() {
  stopRing();
  if (pendingSession.value) {
    try { pendingSession.value.terminate({ status_code: 486, reason_phrase: 'Busy Here' }); } catch (_) {}
    pendingSession.value = null;
  }
  incomingCall.value = false;
  pushSipLog('REJECTED');
}

// ======== Hang up ========
function doHangup() {
  stopRing();
  if (isHangingUp.value) { pushSipLog(t('⚠️ hang up in progress')); return; }
  isHangingUp.value = true;

  pushSipLog('📞 HANGUP REQ session=' + !!session.value + ' pending=' + !!pendingSession.value);
  try {
    const s = session.value || pendingSession.value;
    if (s) s.terminate();
  } catch (e) {
    pushSipLog('<span class="text-red-500">HANGUP FAIL:</span> ' + escapeHtml(e.message));
  }
  // 无论怎样都走清理（JsSIP 的 terminate 是异步的，ended 事件会再次调 onCallEnd——但 Vue 的终止幂等检查已兜底）
  setTimeout(() => { onCallEnd(t('Local hangup')); isHangingUp.value = false; }, 500);
}

function onCallEnd(reason) {
  stopRing();
  if (!session.value && !pendingSession.value && !inCall.value && !incomingCall.value) return;  // 幂等
  pushSipLog('CALL END: ' + escapeHtml(reason));
  inCall.value = false;
  held.value = false;
  session.value = null; pendingSession.value = null;
  incomingCall.value = false; incomingFrom.value = '';
  dc.value = null; dcOpen.value = false;
  closePC(); stopMedia();
  isHangingUp.value = false;
}

// ======== Hold ========
function doHold() {
  const s = session.value;
  if (!s) return;
  try {
    if (held.value) {
      s.unhold(); held.value = false;
      pushSipLog('▶️ UNHOLD');
    } else {
      s.hold(); held.value = true;
      pushSipLog('⏸ HOLD');
    }
  } catch (e) {
    pushSipLog('Hold FAIL: ' + escapeHtml(e.message));
  }
}

// ======== Media ========
// ⚠️ DTLS 已建立 ≠ RTP 已起流。connectionstatechange 触发 connected 的那一刻，
// ICE/DTLS 刚握手完，第一批 RTP 还没进 getStats —— 此时直接下「❌ NO MEDIA」必然误报。
// 实测（真实 nsbcd 端到端呼叫）：应用打出「❌ NO MEDIA」，而同一次通话的
// getStats 已有 audio 68KB / video 500KB 双向在跑，远端视频 640x480 正常渲染。
// 旧版 pages-webrtc.js / nsbc-phone.js 是同样的一次性采样，故同样误报（不改旧版）。
// 改法：DTLS=connected 且尚无 RTP 字节时，标注「待起流」并延时复采一次，
// 只复采一次（tag 以 -retry 结尾就不再排下一次），避免无限递归。
async function dumpMediaStats(pc, tag) {
  try {
    const stats = await pc.getStats();
    let rtpSent = 0, rtpRecv = 0, pktSent = 0, pktRecv = 0, decErr = 0, ploss = 0;
    let dtlsState = '?';
    stats.forEach(s => {
      if (s.type === 'transport') dtlsState = s.dtlsState || '?';
      if (s.type === 'remote-inbound-rtp' || s.type === 'inbound-rtp') {
        rtpRecv += s.bytesReceived || 0; pktRecv += s.packetsReceived || 0;
        decErr += s.decodeErrors || 0; ploss += s.packetsLost || 0;
      }
      if (s.type === 'outbound-rtp') { rtpSent += s.bytesSent || 0; pktSent += s.packetsSent || 0; }
    });
    const media = (rtpSent > 0 || rtpRecv > 0) ? '✅ MEDIA' : '❌ NO MEDIA';
    if (media === '❌ NO MEDIA' && dtlsState === 'connected' && !/-retry$/.test(tag)) {
      pushSipLog(t('📊 STATS[') + tag + t('] ⏳ DTLS is up but RTP has not started, sampling again in 2s…'));
      setTimeout(() => { dumpMediaStats(pc, tag + '-retry'); }, 2000);
      return;
    }
    pushSipLog('📊 STATS[' + tag + '] ' + media + ' DTLS=' + dtlsState);
  } catch (e) {
    pushSipLog('📊 STATS[' + tag + '] fail: ' + escapeHtml(e.message));
  }
}

function stopMedia() {
  if (localStream.value) {
    localStream.value.getTracks().forEach(track => track.stop());
    localStream.value = null;
  }
  const lv = localVideo.value; if (lv) lv.srcObject = null;
  const rv = remoteVideo.value; if (rv) rv.srcObject = null;
  remoteStream.value = null;
}

function closePC() {
  if (dc.value) { try { dc.value.close(); } catch (_) {} dc.value = null; }
  dcOpen.value = false;
  const pc = session.value?.connection || pendingSession.value?.connection;
  if (pc && pc.signalingState !== 'closed') {
    try { pc.close(); pushSipLog('🛑 PC closed'); } catch (_) {}
  }
}

function toggleAudio() {
  if (!localStream.value) return;
  audioMuted.value = !audioMuted.value;
  localStream.value.getAudioTracks().forEach(track => { track.enabled = !audioMuted.value; });
}
function toggleVideo() {
  if (!localStream.value) return;
  videoOff.value = !videoOff.value;
  localStream.value.getVideoTracks().forEach(track => { track.enabled = !videoOff.value; });
}

// ======== DataChannel ========
function bindDC() {
  if (!dc.value) return;
  dc.value.onopen = () => { dcOpen.value = true; pushSipLog('<span class="text-green-400">DC OPEN</span>'); };
  dc.value.onclose = () => { dcOpen.value = false; pushSipLog('<span class="text-gray-400">DC CLOSED</span>'); };
  dc.value.onmessage = (e) => pushDcLog(e.data, true);
  dc.value.onerror = (e) => pushSipLog('<span class="text-red-500">DC ERR:</span> ' + e);
}
function dcSend() {
  if (!dc.value || dc.value.readyState !== 'open') return;
  const msg = dcMsg.value.trim();
  if (!msg) return;
  dc.value.send(msg);
  pushDcLog(msg, false);
  dcMsg.value = '';
}

// ======== Incoming铃声（Web Audio API 合成，无需外部 mp3）========
// 经典两音Ringing：440Hz + 480Hz，按 2s 开 / 4s 关循环
function startRing() {
  if (ringPlaying.value) return;
  try {
    if (!ringCtx) {
      // AudioContext 在用户手势后才能Create——首次Incoming时浏览器可能Not registered，
      // 先懒Create一次；如果被 autoplay 策略挂起，register 按钮的点击
      // 手势会在下面 resume 兜底。
      try { ringCtx = new (window.AudioContext || window.webkitAudioContext)(); }
      catch (_) { /* 不支持 Web Audio API */ return; }
    }
    const ctx = ringCtx;
    if (ctx.state === 'suspended') ctx.resume().catch(() => {});

    const gain = ctx.createGain();
    gain.connect(ctx.destination);

    // 440Hz + 480Hz 叠加 → 差频 40Hz 产生颤动感
    const o1 = ctx.createOscillator(); o1.type = 'sine'; o1.frequency.value = 440;
    const o2 = ctx.createOscillator(); o2.type = 'sine'; o2.frequency.value = 480;
    o1.connect(gain); o2.connect(gain);
    o1.start(); o2.start();

    ringNodes = { o1, o2, gain, interval: null };
    ringPlaying.value = true;

    // 2s 响 / 4s 静，用定时切 gain.gain 保证占空比精确
    const loop = () => {
      if (!ringPlaying.value) return;
      const now = ctx.currentTime;
      gain.gain.cancelScheduledValues(now);
      gain.gain.setValueAtTime(0.0, now);
      gain.gain.linearRampToValueAtTime(0.4, now + 0.05);
      gain.gain.setValueAtTime(0.4, now + 1.95);
      gain.gain.linearRampToValueAtTime(0.0, now + 2.0);
    };
    loop();
    ringNodes.interval = setInterval(loop, 6000);
  } catch (e) {
    console.warn('[NSBC] startRing fail:', e);
  }
}
function stopRing() {
  if (!ringPlaying.value) return;
  ringPlaying.value = false;
  try {
    if (ringNodes) {
      if (ringNodes.interval) clearInterval(ringNodes.interval);
      try { ringNodes.o1?.stop(); } catch (_) {}
      try { ringNodes.o2?.stop(); } catch (_) {}
      try { ringNodes.lfo?.stop(); } catch (_) {}
      try { ringNodes.gain?.disconnect(); } catch (_) {}
      ringNodes = null;
    }
  } catch (_) {}
}

onBeforeUnmount(() => {
  stopRing();
  doHangup();
  doUnregister();
  stopMedia();
  // 无全局补丁需要还原：ui2 不改写 RTCPeerConnection.prototype，
  // 也不做多余的页面侧 addTrack ⇒ 页面不残留任何全局副作用。
});
</script>
