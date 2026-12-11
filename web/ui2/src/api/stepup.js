// ===== Step-up（L2 二次授权）=====
// 后端 rbac 对 L2 操作要求 X-Nsbc-Step-Up（60s JWT）；入口 POST /auth/step-up 需重输密码。
// 令牌只放内存：不落 localStorage，刷新页面即失效。
//
// 1:1 对照旧版 web/static/js/app-core.js:88-123 的 window.__stepUp。
// 旧版两个关键点，ui2 此前都做错了：
//   ① 请求必须带 Authorization —— 后端 step_up 的处理函数签名是
//      `Extension(Identity(access))`（web/src/routes/auth.rs:459-461），缺鉴权直接 401
//      （实测：不带头 401 / 带头 200）。
//   ② 响应字段是 `step_up_token` / `expires_in`（auth.rs:519-523），
//      不是 access_token —— 取错字段会拿到 undefined，后续请求仍然 403。
// 另外旧版的弹窗文案走 t()（英文界面显示英文），ui2 此前是硬编码中文。
import { ElMessageBox } from 'element-plus';
import { t } from '@/stores/i18n.js';

const StepUp = {
  _token: null,
  _exp: 0,
  _pending: null, // 单飞：并发 L2 请求只弹一次密码框（对齐旧版 app-core.js:77/85-88）

  token() { return (this._token && Date.now() < this._exp) ? this._token : null; },
  clear() { this._token = null; this._exp = 0; },

  async acquire() {
    const cached = this.token();
    if (cached) return cached;
    if (!this._pending) {
      this._pending = this._issue().finally(() => { this._pending = null; });
    }
    return this._pending;
  },

  async _issue() {
    const cached = this.token();
    if (cached) return cached;
    let password = '';
    try {
      const r = await ElMessageBox.prompt(
        t('This operation requires step-up authorization. Re-enter your password (valid for 60 seconds).'),
        t('High-risk operation confirmation'),
        {
          confirmButtonText: t('Authorize'),
          cancelButtonText: t('Cancel'),
          inputType: 'password',
          inputPlaceholder: t('Password'),
          inputValidator: (v) => (v && v.length > 0) || t('Password required'),
          closeOnClickModal: false,
        });
      password = r.value;
    } catch (_) {
      throw new Error(t('Step-up authorization cancelled'));
    }
    // 原始 fetch：不能走 API.req，否则会再次触发本拦截
    // 鉴权头自己带（不 import API，避免与 api/client.js 形成循环依赖）
    const headers = { 'Content-Type': 'application/json', 'x-nsbc-api-version': '1' };
    const tk = localStorage.getItem('nsbc_token');
    if (tk) headers['Authorization'] = 'Bearer ' + tk;
    const res = await fetch('/api/v1/auth/step-up', {
      method: 'POST',
      headers,
      body: JSON.stringify({ password }),
    });
    const data = await res.json().catch(() => null);
    if (!res.ok) {
      throw new Error((data && data.error && data.error.message) || t('Step-up authorization failed'));
    }
    this._token = data.step_up_token;
    this._exp = Date.now() + Math.max(10, (data.expires_in || 60) - 5) * 1000;
    return this._token;
  },
};

export default StepUp;
