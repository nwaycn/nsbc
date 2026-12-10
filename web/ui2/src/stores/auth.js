import { reactive, computed } from 'vue';
import API from '@/api/client.js';
import StepUp from '@/api/stepup.js';

const state = reactive({
  token: localStorage.getItem('nsbc_token') || null,
  user: localStorage.getItem('nsbc_user') || '',
  role: localStorage.getItem('nsbc_role') || '',
  loading: false,
  error: null,
});

export const isAuthed = computed(() => !!state.token);

export function useAuth() {
  async function login(username, password, captcha) {
    state.loading = true;
    state.error = null;
    try {
      const body = { username, password };
      if (captcha && captcha.captcha_id && captcha.captcha_code) {
        body.captcha_id = captcha.captcha_id;
        body.captcha_code = captcha.captcha_code;
      }
      const r = await API.post('/auth/login', body);
      StepUp.clear();
      state.token = r.access_token;
      state.user = username;
      state.role = r.role || 'admin';
      localStorage.setItem('nsbc_token', r.access_token);
      localStorage.setItem('nsbc_user', state.user);
      localStorage.setItem('nsbc_role', state.role);
      if (r.refresh_token) localStorage.setItem('nsbc_refresh_token', r.refresh_token);
      return true;
    } catch (e) {
      state.error = e.message;
      throw e;
    } finally {
      state.loading = false;
    }
  }

  function logout() {
    StepUp.clear();
    localStorage.clear();
    state.token = null;
    state.user = '';
    state.role = '';
    window.location.hash = '#/login';
  }

  return { state, isAuthed, login, logout };
}
