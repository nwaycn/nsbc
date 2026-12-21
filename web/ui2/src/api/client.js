import StepUp from './stepup.js';
// ★ Pinia：401 强制登出直接调用 auth store 的 action（取代原先靠 CustomEvent 绕一圈的做法）。
//   stores/auth.js 反向 import 本文件（login 要用 API）⇒ 两者构成循环依赖，
//   所以这里的 store 调用必须放在函数体内 —— 模块求值期不触发，避免 TDZ。
import { useAuthStore } from '@/stores/auth.js';
import { pinia } from '@/stores/pinia.js';

// 与旧版 web/static/js/app-core.js 的 API 对象保持同语义：
//  - base: /api/v1
//  - 自动附加 x-nsbc-api-version / Authorization / X-Nsbc-Step-Up
//  - GET 自动拼 tenant_id（/tenants 本身除外）
//  - GET in-flight 去重；429 指数退避 + Retry-After；401 自动 refresh_token 续期
export const API = {
  base: '/api/v1',
  token: () => localStorage.getItem('nsbc_token'),
  tenantId: () => parseInt(localStorage.getItem('nsbc_tenant_id') || '1', 10) || 1,
  _inflight: new Map(),
  _refreshPromise: null,   // 401 静默续期单飞（见 _ensureRefreshedToken）

  headers(hasBody) {
    const h = { 'x-nsbc-api-version': '1' };
    if (hasBody) h['Content-Type'] = 'application/json';
    const tk = this.token();
    if (tk) h['Authorization'] = 'Bearer ' + tk;
    const su = StepUp.token();
    if (su) h['X-Nsbc-Step-Up'] = su;
    return h;
  },

  async req(method, path, body) {
    const hasBody = body !== undefined;
    const opts = { method, headers: this.headers(hasBody) };
    if (hasBody) opts.body = JSON.stringify(body);

    let finalPath = path;
    // GET 自动拼当前租户作用域（/tenants 本身除外）。
    // 调用方已经显式指定 tenant_id 时不再拼：否则会变成 ?tenant_id=5&tenant_id=1，
    // serde_urlencoded 对重复字段直接报 duplicate field ⇒ 400。
    if (!hasBody && method === 'GET' && !path.startsWith('/tenants')
        && !/[?&]tenant_id=/.test(path)) {
      const tid = this.tenantId();
      if (tid > 0) {
        const sep = path.includes('?') ? '&' : '?';
        finalPath = path + sep + 'tenant_id=' + tid;
      }
    }

    const dedupKey = method + ' ' + finalPath;
    if (method === 'GET' && this._inflight.has(dedupKey)) return this._inflight.get(dedupKey);
    const promise = this._doReq(method, path, body, finalPath, opts);
    if (method === 'GET') this._inflight.set(dedupKey, promise);
    try { return await promise; } finally { if (method === 'GET') this._inflight.delete(dedupKey); }
  },

  // 401 静默续期（单飞）：并发 401 只发一次 /auth/refresh，其余请求等同一个 Promise。
  // 必须带 x-nsbc-api-version：后端 apiversion::enforce 对 /api/v1/* 全局 fail-closed
  // （web/src/main.rs:201），缺头一律 400 API_VERSION_MISMATCH ⇒ 续期永远失败。
  async _ensureRefreshedToken() {
    if (!this._refreshPromise) {
      this._refreshPromise = (async () => {
        const refreshToken = localStorage.getItem('nsbc_refresh_token');
        if (!refreshToken) throw new Error('no refresh token');
        const refreshRes = await fetch(this.base + '/auth/refresh', {
          method: 'POST',
          headers: { 'Content-Type': 'application/json', 'x-nsbc-api-version': '1' },
          body: JSON.stringify({ refresh_token: refreshToken }),
        });
        if (!refreshRes.ok) throw new Error('refresh failed: ' + refreshRes.status);
        const rd = await refreshRes.json();
        localStorage.setItem('nsbc_token', rd.access_token);
        if (rd.refresh_token) localStorage.setItem('nsbc_refresh_token', rd.refresh_token);
        window.dispatchEvent(new CustomEvent('nsbc-token-refreshed', { detail: rd.access_token }));
        return rd.access_token;
      })().finally(() => { this._refreshPromise = null; });
    }
    return this._refreshPromise;
  },

  async _doReq(method, path, body, finalPath, opts) {
    const MAX_429_RETRY = 2;
    let delay = 500;
    for (let attempt = 0; attempt <= MAX_429_RETRY; attempt++) {
      if (attempt > 0) {
        await new Promise((r) => setTimeout(r, delay));
        delay *= 2;
      }
      const res = await fetch(this.base + finalPath, opts);
      if (res.status === 429) {
        const retryAfter = parseInt(res.headers.get('Retry-After'), 10);
        if (!isNaN(retryAfter) && retryAfter > 0) delay = retryAfter * 1000;
        try { await res.text(); } catch (_) {}
        continue;
      }
      if (res.status === 401) {
        const isRefreshReq = path === '/auth/refresh';
        if (!isRefreshReq) {
          // ★ 只有「续期本身失败」才允许走到 _forceLogout()。
          //   原来把重放也裹在同一个 try 里、catch 是空的 ⇒ 续期成功但重放返回
          //   500/404/403 时，异常被空 catch 吞掉，再落到 _forceLogout()：
          //   一次服务端错误就把用户踢下线，还提示 "Unauthorized"（实际跟鉴权无关）。
          let refreshed = false;
          try {
            // 共享单飞续期：并发 401 时只发一次 /auth/refresh，其余请求等同一个 Promise。
            // 旧版（app-core.js:192）用 _refreshing 布尔量：第二个 401 看到标志为 true 就
            // 直接跳到 localStorage.clear() + 跳登录页 —— 会把刚续出来的新 token 一起清掉。
            await this._ensureRefreshedToken();
            refreshed = true;
          } catch (e) {
            // 续期失败 → 令牌确实失效，走下面的强制登出
          }
          if (refreshed) {
            const retryOpts = Object.assign({}, opts, { headers: this.headers(opts.body !== undefined) });
            // 用 finalPath 重放：GET 的 tenant_id 过滤是在 finalPath 上拼的，
            // 用原始 path 会丢掉租户过滤、拿到跨租户数据。
            const retryRes = await fetch(this.base + finalPath, retryOpts);
            if (retryRes.status === 401) { this._forceLogout(); throw new Error('Unauthorized'); }
            const retryText = await retryRes.text();
            if (!retryRes.ok) {
              // 续期成功、重放返回非 401 ⇒ 服务端错误，原样抛给调用方，不登出
              let msg = retryText || retryRes.statusText;
              try {
                const d = JSON.parse(retryText);
                msg = (d && d.error && d.error.message) || (d && d.detail) || msg;
              } catch (_) { /* 非 JSON 响应体，保留原文 */ }
              throw new Error(msg);
            }
            return retryText ? JSON.parse(retryText) : null;
          }
        }
        this._forceLogout();
        throw new Error('Unauthorized');
      }
      const text = await res.text();
      let data = null;
      try { data = text ? JSON.parse(text) : null; } catch (e) { data = null; }
      if (!res.ok) {
        const code = data && data.error && data.error.code;
        const msg = (data && data.error && data.error.message) || (data && data.detail) || res.statusText;
        // ★ 把 HTTP 状态码带进异常：调用方据此区分“服务端处于初始化模式（API 未挂载）”
        //   与“真的业务错误”，避免旧式空 catch 把 404 吞成无限加载。
        const httpErr = new Error(msg);
        httpErr.status = res.status;
        httpErr.code = code;
        if (res.status === 403 && code === 'FORBIDDEN' && String(msg).includes('step-up')) {
          await StepUp.acquire();
          const retryRes = await fetch(this.base + finalPath, {
            method,
            headers: this.headers(opts.body !== undefined),
            body: opts.body,
          });
          const retryText = await retryRes.text();
          let retryData = null;
          try { retryData = retryText ? JSON.parse(retryText) : null; } catch (e) {}
          if (!retryRes.ok) {
            throw new Error((retryData && retryData.error && retryData.error.message)
              || (retryData && retryData.detail) || retryRes.statusText);
          }
          return retryData;
        }
        throw httpErr;
      }
      return data;
    }
    throw new Error('Too Many Requests');
  },

  _forceLogout() {
    // 强制登出（401 且续期也失败）：
    //   清 localStorage（保住侧栏界面偏好）+ 清 auth store 的内存态 + 派发
    //   nsbc-force-logout（掐断 SSE，utils/sse.js 监听）与 nsbc-goto-login（router 跳登录页）。
    //   这三件事现在都在 auth store 的 forceLogout() action 里 —— 对齐旧版 app-core.js:225
    //   「window.__auth.token = null」的语义：内存态必须跟着 localStorage 一起清，
    //   否则 isAuthed 仍为 true，登录表单会渲染在仍可见的顶栏+侧栏外壳里。
    useAuthStore(pinia).forceLogout();
  },

  get(p) { return this.req('GET', p); },
  post(p, b) { return this.req('POST', p, b ?? {}); },
  put(p, b) { return this.req('PUT', p, b ?? {}); },
  del(p, b) { return this.req('DELETE', p, b); },
};

export default API;
