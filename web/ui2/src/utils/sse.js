// ===== SESSION 实时推送消费者（SSE，nsbc-esl-web §8#1）=====
// 1:1 移植旧版 web/static/js/app-core.js 里的 SSE 消费者（IIFE）。
//
// 双路径设计（项目「订阅推送 + 拉取」约束）：本消费者把服务端 /calls/stream
// 的 SESSION 事件转成本地 nsbc-refresh 事件，即时刷新 livePanel / Realtime；
// 若 SSE 不可用，各面板的 refreshMs 轮询自动兜底，无感降级。
//
// 说明：EventSource 无法携带 Authorization 头，故用 fetch + ReadableStream
// 手解析 SSE 帧（event:/data: 行，空行分隔）；断线按指数退避（1s→30s）重连。

import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

const MAX_BACKOFF = 30000;

let refreshTimer = null;
let backoff = 1000;
let started = false;
let streamAbort = null;   // 当前 SSE 连接的中止器（登出时主动掐断）

// 合并突发事件：一次通话会有 create/answer/hold/... 多个事件，300ms 去抖后
// 只触发一次面板刷新，避免高频重拉。
function scheduleRefresh() {
  if (refreshTimer) return;
  refreshTimer = setTimeout(() => {
    refreshTimer = null;
    document.dispatchEvent(new CustomEvent('nsbc-refresh'));
  }, 300);
}

async function streamLoop() {
  if (!started) return;
  const token = API.token();
  if (!token) { setTimeout(streamLoop, 2000); return; }  // 未登录：稍后重试

  let res;
  try {
    const h = API.headers(false);
    h['Accept'] = 'text/event-stream';
    streamAbort = new AbortController();
    res = await fetch(API.base + '/calls/stream', { headers: h, signal: streamAbort.signal });
    if (!res.ok || !res.body) throw new Error('HTTP ' + res.status);
  } catch (e) {
    if (!started) return;   // 已被 stopSessionStream 掐掉：不再重连
    console.warn(t('[live] SSE connect failed, retrying in ') + backoff + t('ms: '), e.message || e);
    setTimeout(streamLoop, backoff);
    backoff = Math.min(backoff * 2, MAX_BACKOFF);
    return;
  }
  backoff = 1000;  // 连上了，重置退避

  const reader = res.body.getReader();
  const dec = new TextDecoder();
  let buf = '';
  try {
    for (;;) {
      const { value, done } = await reader.read();
      if (done) break;
      buf += dec.decode(value, { stream: true });
      let idx;
      while ((idx = buf.indexOf('\n\n')) >= 0) {
        const frame = buf.slice(0, idx);
        buf = buf.slice(idx + 2);
        const m = /(^|\n)event:\s*([^\n]+)/.exec(frame);
        const ev = m ? m[2].trim() : 'message';
        if (ev === 'session') scheduleRefresh();
      }
    }
  } catch (e) {
    console.warn('[live] SSE read interrupted: ', e.message || e);
  }
  setTimeout(streamLoop, backoff);        // 断线重连
  backoff = Math.min(backoff * 2, MAX_BACKOFF);
}

// 延迟启动，等首帧 / 登录态就绪（对齐旧版 setTimeout(streamLoop, 1500)）
export function startSessionStream() {
  if (started) return;
  started = true;
  setTimeout(streamLoop, 1500);
}

export function stopSessionStream() {
  started = false;
  clearTimeout(refreshTimer);
  refreshTimer = null;
  // ★ 掐断已建立的 SSE 长连接：只置 started=false 的话，
  //   已建立的 HTTP 连接会一直挂着（服务端在握手时就验完了 token），
  //   登出后连接仍存活；而且 token 没了之后 streamLoop 每 2 秒空转一次（token 为空分支），
  //   永远停不下来。
  if (streamAbort) {
    try { streamAbort.abort(); } catch (_) { /* 已断开 */ }
    streamAbort = null;
  }
}

// ★ 强制登出（401 续期失败，api/client.js 的 _forceLogout 会派发这个事件）⇒ 停掉 SSE。
//   之前 stopSessionStream 导出了但全仓没有任何调用点 ⇒ 登出后流一直活着。
if (typeof window !== 'undefined') {
  window.addEventListener('nsbc-force-logout', stopSessionStream);
}

