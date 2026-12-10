import StepUp from './stepup.js';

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
  _refreshing: false,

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
    if (!hasBody && method === 'GET' && !path.startsWith('/tenants')) {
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
        const refreshToken = localStorage.getItem('nsbc_refresh_token');
        const isRefreshReq = path === '/auth/refresh';
        if (refreshToken && !isRefreshReq && !this._refreshing) {
          try {
            this._refreshing = true;
            const refreshRes = await fetch(this.base + '/auth/refresh', {
              method: 'POST',
              headers: { 'Content-Type': 'application/json' },
              body: JSON.stringify({ refresh_token: refreshToken }),
            });
            if (refreshRes.ok) {
              const rd = await refreshRes.json();
              localStorage.setItem('nsbc_token', rd.access_token);
              if (rd.refresh_token) localStorage.setItem('nsbc_refresh_token', rd.refresh_token);
              window.dispatchEvent(new CustomEvent('nsbc-token-refreshed', { detail: rd.access_token }));
              const retryOpts = Object.assign({}, opts, { headers: this.headers(opts.body !== undefined) });
              const retryRes = await fetch(this.base + path, retryOpts);
              if (retryRes.status === 401) { this._forceLogout(); throw new Error('Unauthorized'); }
              const retryText = await retryRes.text();
              if (!retryRes.ok) throw new Error(retryText || retryRes.statusText);
              return retryText ? JSON.parse(retryText) : null;
            }
          } catch (e) {
            // refresh 失败 → 落到下面清 localStorage
          } finally { this._refreshing = false; }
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
        throw new Error(msg);
      }
      return data;
    }
    throw new Error('Too Many Requests');
  },

  _forceLogout() {
    StepUp.clear();
    localStorage.clear();
    window.location.hash = '#/login';
  },

  get(p) { return this.req('GET', p); },
  post(p, b) { return this.req('POST', p, b ?? {}); },
  put(p, b) { return this.req('PUT', p, b ?? {}); },
  del(p, b) { return this.req('DELETE', p, b); },
};

export default API;
