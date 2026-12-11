import { ElMessage, ElMessageBox, ElLoading } from 'element-plus';
import API from '@/api/client.js';
import { t } from '@/stores/i18n.js';

// 通话实时操作 —— 对应旧版 app-core.js 的 window.nsbcHangup / nsbcSnapshot /
// window.nsbcPlayback / nsbcPlaybackStop / nsbcPlaybackStatus

export async function hangupCall(callId) {
  if (!callId) return;
  try {
    await ElMessageBox.confirm(t('Confirm hang up call ') + callId + '?', t('Confirm'), { type: 'warning' });
  } catch (e) { return; }
  try {
    await API.post('/calls/' + encodeURIComponent(callId) + '/hangup', {});
    document.dispatchEvent(new CustomEvent('nsbc-refresh'));
    ElMessage.success('Hang up command sent');
  } catch (e) {
    ElMessage.error('Hang up failed: ' + (e.message || e));
  }
}

// 视频抓图：POST 启动作业 → 轮询 /calls/snapshot/{job} → GET .../image → data: URL 弹窗
export async function snapshotCall(callId) {
  if (!callId) return;
  let loading = null;
  try { loading = ElLoading.service({ lock: true, text: t('Snapshot') }); } catch (_) {}
  try {
    const started = await API.post('/calls/' + encodeURIComponent(callId) + '/snapshot', { frames: 1 });
    const jobs = (started && started.jobs) || [];
    const skipped = (started && started.skipped) || [];
    const hints = {
      NO_VIDEO: t('No video on this leg'),
      NO_KEYFRAME: t('No keyframe received (video peer did not respond to PLI)'),
      NO_CODEC: t('Video codec has no decoder on this server'),
      NO_PARAM_SETS: t('No SPS/PPS received for this leg'),
      DECODE_FAIL: t('Video decode failed'),
      TIMEOUT: t('No frame captured before timeout'),
      FETCH_FAIL: t('Failed to download snapshot image'),
    };
    const legName = (l) => (l === 0 ? t('A-leg') : (l === 1 ? t('B-leg') : ('leg ' + l)));
    if (!jobs.length) {
      if (skipped.length) {
        throw new Error(skipped.map((s) => legName(s.leg) + ': ' + (hints[s.reason] || s.reason)).join('; '));
      }
      throw new Error('NO_VIDEO');
    }
    const pollOneJob = async (job) => {
      let last = 'TIMEOUT';
      for (let i = 0; i < 20; i++) {
        let stt = null;
        try { stt = await API.get('/calls/snapshot/' + encodeURIComponent(job.job_id)); }
        catch (e) { last = e.message || String(e); break; }
        if (stt && !stt.running) { last = stt.result || 'UNKNOWN'; break; }
        await new Promise((r) => setTimeout(r, 300));
      }
      if (last !== 'OK') return { job, ok: false, why: last };
      try {
        const res = await fetch(API.base + '/calls/snapshot/' + encodeURIComponent(job.job_id) + '/image', { headers: API.headers(false) });
        if (!res.ok) return { job, ok: false, why: 'HTTP_' + res.status };
        const blob = await res.blob();
        const dataUrl = await new Promise((resolve, reject) => {
          const fr = new FileReader();
          fr.onload = () => resolve(fr.result);
          fr.onerror = () => reject(new Error('read fail'));
          fr.readAsDataURL(blob);
        });
        return { job, ok: true, dataUrl };
      } catch (e) { return { job, ok: false, why: 'FETCH_FAIL' }; }
    };
    const results = await Promise.all(jobs.map(pollOneJob));
    const successes = results.filter((r) => r.ok);
    const failures = results.filter((r) => !r.ok);
    const badLines = failures.map((r) => legName(r.job.leg) + ': ' + (hints[r.why] || r.why))
      .concat(skipped.map((s) => legName(s.leg) + ': ' + (hints[s.reason] || s.reason)));
    if (!successes.length) throw new Error(badLines.length ? badLines.join('; ') : 'UNKNOWN');
    let html = '';
    if (badLines.length) {
      html += '<div style="font-size:12px;color:#b91c1c;background:#fef2f2;border:1px solid #fecaca;padding:6px 10px;border-radius:4px;margin-bottom:10px">';
      html += badLines.join('<br>');
      html += '</div>';
    }
    html += '<div style="display:flex;gap:12px;flex-wrap:wrap">';
    html += successes.map((r) =>
      '<div style="flex:1;min-width:240px">' +
      '<div style="font-size:12px;color:#6b7280;margin-bottom:6px">' + legName(r.job.leg) + ' \xB7 job ' + r.job.job_id + '</div>' +
      '<img src="' + r.dataUrl + '" style="max-width:100%;border-radius:6px">' +
      '</div>'
    ).join('');
    html += '</div>';
    ElMessageBox.alert(html, t('Snapshot'), { dangerouslyUseHTMLString: true });
  } catch (e) {
    ElMessage.error(t('Snapshot') + ' failed: ' + (e.message || e));
  } finally {
    if (loading) loading.close();
  }
}

// 播放指定 WAV —— 对应旧版 window.nsbcPlayback(callId, wav, side, loop)
// （app-core.js:1997）：同一个 POST，wav 为空时表示放系统默认提示音
export async function playWav(callId, wav, side = -1, loop = 0) {
  if (!callId) return;
  if (!wav) return;
  try {
    await API.post('/calls/' + encodeURIComponent(callId) + '/playback', {
      wav: wav,
      side: (side !== undefined && side !== null) ? side : -1,
      loop: (loop !== undefined && loop !== null) ? loop : 0,
    });
    ElMessage.success('Playback started: ' + wav);
  } catch (e) {
    ElMessage.error('Playback failed: ' + (e.message || e));
  }
}

// 放音 —— 对应旧版 window.nsbcPlayPrompt(callId)（app-core.js:2021）：
// 旧版会弹框让操作员输入 WAV 路径（默认 welcome.wav，支持用 | 串成链），
// 再拿这个 wav 去播放。ui2 此前直接发 wav:''（= 放系统默认音），
// ⇒ 操作员没法指定放哪个文件，属于能力缺失。
export async function playPrompt(callId) {
  if (!callId) return;
  let wav = '';
  try {
    const r = await ElMessageBox.prompt(t('WAV path or chain (| sep)'), '', { inputValue: 'welcome.wav' });
    wav = r && r.value;
  } catch (e) { return; /* 用户取消 */ }
  if (!wav) return;
  await playWav(callId, wav, -1, 0);
}

export async function stopPlayback(callId) {
  if (!callId) return;
  try {
    await API.post('/calls/' + encodeURIComponent(callId) + '/playback-stop', {});
    ElMessage.success('Playback stopped');
  } catch (e) {
    ElMessage.error('Playback stop failed: ' + (e.message || e));
  }
}

export async function playbackStatus(callId) {
  if (!callId) return null;
  try {
    return await API.get('/calls/' + encodeURIComponent(callId) + '/playback-status');
  } catch (e) {
    return null;
  }
}
