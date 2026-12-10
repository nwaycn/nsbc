// ===== Step-up（L2 二次授权）=====
// 后端 rbac 对 L2 操作要求 X-Nsbc-Step-Up（60s JWT）；入口 POST /auth/step-up 需重输密码。
// 令牌只放内存：不落 localStorage，刷新页面即失效。
import { ElMessageBox } from 'element-plus';

const StepUp = {
  _token: null,
  _exp: 0,

  token() { return (this._token && Date.now() < this._exp) ? this._token : null; },
  clear() { this._token = null; this._exp = 0; },

  async acquire() {
    const cached = this.token();
    if (cached) return cached;
    let password = '';
    try {
      const r = await ElMessageBox.prompt(
        '此操作需要 L2 权限，请再次输入密码确认',
        '二次授权',
        { inputType: 'password', confirmButtonText: '确认', cancelButtonText: '取消', inputValidator: (v) => (v && v.length >= 4) || '密码太短' },
      );
      password = r.value;
    } catch (e) {
      throw new Error('需要 L2 二次授权，已取消');
    }
    const res = await fetch('/api/v1/auth/step-up', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json', 'x-nsbc-api-version': '1' },
      body: JSON.stringify({ password }),
    });
    if (!res.ok) throw new Error('二次授权失败');
    const data = await res.json();
    this._token = data.access_token || data.token || null;
    this._exp = Date.now() + 55000; // 服务端 60s，提前 5s 失效
    return this._token;
  },
};

export default StepUp;
