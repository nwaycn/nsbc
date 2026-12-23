// llama-omni-server HTTP 客户端。
//
// 服务端对外只有 5 个端点（来自 llama.cpp-omni README 的 "Runtime Pipeline"）：
//   POST /v1/stream/omni_init            加载 VPM/APM/LLM/TTS/Token2Wav + 参考音色
//   POST /v1/stream/update_session_config
//   POST /v1/stream/prefill              送 16 kHz 音频
//   POST /v1/stream/decode   (SSE)       文本 + 音频流
//   POST /v1/stream/break                打断
//
// 注意：请求体的具体字段随仓库版本变化，官方没有冻结 schema。这里用保守字段集 +
// `--dump-http` 打印原始收发，方便对照 tools/omni/server 源码后一行行改。
// 解析响应时对多种可能的键名都做了容忍，避免字段改名就整条链路失败。

use crate::audio;
use anyhow::{bail, Context, Result};
use futures_util::StreamExt;
use serde_json::{json, Value};
use std::path::Path;
use std::sync::Mutex;
use std::sync::Arc;
use std::time::Duration;

#[derive(Clone)]
pub struct OmniClient {
    base: String,
    http: reqwest::Client,
    dump: bool,
    /// 轮次计数器：(call_id, 已用轮数)。每次 decode 递增，与引擎 round_NNN 目录对齐。
    /// ★ 必须按 call_id 复位：引擎把 cnt 当 KV cache 的 index 用，换了一通电话
    /// （新 session）还沿用上一通的计数，用户音频会被写到错误的 KV 位置 →
    /// 模型等于"听不到"用户，只会反复回问候语（历史现场：第二通起全程"你好"）。
    round_counter: Arc<Mutex<(String, u32)>>,
}

pub struct TurnOutput {
    pub text: String,
    /// 已换算到 PCM16 LE 8 kHz，可直接 `ai-send-tx <call_id> 1 <base64>`
    pub pcm16le_8k: Vec<u8>,
    pub events: usize,
}

impl OmniClient {
    pub fn new(base: impl Into<String>, dump: bool) -> Self {
        Self {
            base: base.into().trim_end_matches('/').to_string(),
            // decode SSE 流可能持续 60-120s（TTS 后台生成），timeout 设大些
            http: reqwest::Client::builder()
                .timeout(Duration::from_secs(300))
                .build()
                .expect("reqwest client"),
            dump,
            round_counter: Arc::new(Mutex::new((String::new(), 0))),
        }
    }

    /// 取本轮轮次号（call_id 变化 → 从 0 重新开始）。
    /// advance=false 用于 prefill（只读当前轮），true 用于 decode（取完递增）。
    fn call_round(&self, call_id: &str, advance: bool) -> u32 {
        let mut g = self.round_counter.lock().unwrap();
        if g.0 != call_id {
            g.0.clear();
            g.0.push_str(call_id);
            g.1 = 0;
        }
        let r = g.1;
        if advance {
            g.1 += 1;
        }
        r
    }

    /// 引擎基地址（日志/health 展示用）。
    #[allow(dead_code)]
    pub fn base(&self) -> &str {
        &self.base
    }

    fn log_req(&self, what: &str, url: &str, body: &Value) {
        if self.dump {
            tracing::info!(
                "→ {what} {url}\n{}",
                serde_json::to_string_pretty(body).unwrap_or_default()
            );
        }
    }

    fn log_resp(&self, what: &str, text: &str) {
        if self.dump {
            let mut s = text.to_string();
            if s.len() > 2000 {
                s.truncate(2000);
                s.push_str("...(truncated)");
            }
            tracing::info!("← {what} {s}");
        }
    }

    /// /health：omni_init 完成后 backend 才会返回 idle。
    pub async fn health(&self) -> Result<Value> {
        let url = format!("{}/health", self.base);
        let resp = self
            .http
            .get(&url)
            .send()
            .await
            .context("连不上 llama-omni-server")?;
        if !resp.status().is_success() {
            bail!("引擎 /health 返回 {}", resp.status());
        }
        let v: Value = resp.json().await.unwrap_or(Value::Null);
        Ok(v)
    }

    /// 加载全部模块。耗时 10–60 s，只在启动时调一次。
    ///
    /// llama.cpp-omni 新版引擎从 `-m` 的父目录推导所有子模型路径，omni_init 需要显式传：
    /// - voice_audio（参考音色 wav，16kHz mono 3-10s）
    /// - assistant_prompt（系统提示后半段，否则模型输出退化成上一轮残留）
    /// - output_dir（TTS wav 落盘目录，必须与引擎 cwd 对齐）
    /// - tts_bin_dir（token2wav-gguf 所在目录的父目录）
    /// msg_type=0/media_type=0 = 纯语音模式（已打 vision 校验补丁，不强制校验 vision 模型）。
    pub async fn init(
        &self,
        llm: &Path,
        _audio: &Path,
        _tts: &Path,
        _projector: &Path,
        _token2wav_dir: &Path,
        _ngl: i32,
        _nctx: u32,
        ref_audio: Option<&Path>,
        tts_bin_dir: Option<&Path>,
        assistant_prompt: Option<&str>,
    ) -> Result<Value> {
        // 从 -m 的父目录推导模型根（与引擎 ensure_omni_model_paths_from_llm 对齐）
        let model_dir = llm.parent().map(|p| p.to_string_lossy().to_string())
            .unwrap_or_default();
        // output_dir 默认到 cwd/tools/omni/output（与引擎默认一致）
        let output_dir = std::env::current_dir()
            .unwrap_or_else(|_| std::path::PathBuf::from("."))
            .join("tools").join("omni").join("output")
            .to_string_lossy().to_string();
        // tts_bin_dir：引擎二进制所在目录（token2wav 的 C++ 实现依赖此处的 libomni.so）。
        // 优先级：命令行/配置 [engine] bin_dir > Unix 默认安装路径；Windows 下不传，由引擎自行定位。
        let bin_dir = tts_bin_dir
            .map(|p| p.to_string_lossy().to_string())
            .or_else(|| {
                if cfg!(unix) {
                    Some("/opt/sources/llama.cpp-omni/build/bin".to_string())
                } else {
                    None
                }
            });
        let prompt = assistant_prompt
            .unwrap_or("你是一个 helpful 的中文语音助手，请用中文简短回答。");

        // msg_type/media_type=1 → audio 模式。引擎 omni.cpp 只有 media_type==1 才处理
        // 用户音频（== 2 是音视频全模态，需要 vision 模型）；传 0 会两分支都不进，
        // 音频被静默丢弃、n_past 恒为 0，模型在"听不到"的情况下瞎编。
        let mut body = json!({
            "msg_type": 1,
            "media_type": 1,
            "model_dir": model_dir,
            "output_dir": output_dir,
            "assistant_prompt": prompt,
        });
        if let Some(b) = bin_dir {
            body["tts_bin_dir"] = json!(b);
        }
        // 参考音色（可选）
        if let Some(ref_path) = ref_audio {
            if let Some(p) = ref_path.to_str() {
                body["voice_audio"] = json!(p);
            }
        }

        let url = format!("{}/v1/stream/omni_init", self.base);
        self.log_req("omni_init", &url, &body);
        let resp = self.http.post(&url).json(&body).send().await?;
        let status = resp.status();
        let text = resp.text().await.unwrap_or_default();
        self.log_resp("omni_init", &text);
        if !status.is_success() {
            bail!("omni_init 失败 {status}: {text}");
        }
        Ok(serde_json::from_str(&text).unwrap_or(Value::Null))
    }

    /// 送一轮用户语音（16 kHz f32，base64 后的 PCM16 LE 16 kHz）。
    pub async fn prefill(&self, call_id: &str, pcm16k_f32: &[f32]) -> Result<Value> {
        self.prefill_ext(call_id, pcm16k_f32, None).await
    }

    /// prefill 并附带文本（引擎 stream_prefill 的 `text` 字段）。
    /// 用于「按指定文字说话」：静音音频 + text 指令，让模型输出该句的语音。
    pub async fn prefill_ext(
        &self,
        call_id: &str,
        pcm16k_f32: &[f32],
        text: Option<&str>,
    ) -> Result<Value> {
        // llama.cpp-omni 新版 prefill 只接受 audio_path_prefix（文件路径），不认 base64 内联音频。
        // 这里把 16 kHz f32 → 写临时 WAV → 传路径。
        let (wav_path, _n_samples) = write_temp_wav(call_id, pcm16k_f32, audio::OMNI_RATE)?;
        // cnt 是轮次编号（首轮 0），不是采样点数——引擎把它当 KV cache 的 index 用
        let cnt = self.call_round(call_id, false);
        let mut body = json!({
            "msg_type": 1,
            "media_type": 1,
            "session_id": call_id,
            "call_id": call_id,
            "audio_path_prefix": wav_path,
            "cnt": cnt,
        });
        if let Some(t) = text {
            if !t.is_empty() {
                body["text"] = json!(t);
            }
        }
        let url = format!("{}/v1/stream/prefill", self.base);
        self.log_req("prefill", &url, &json!({"session_id": call_id, "cnt": cnt, "text": text.unwrap_or("")}));
        let resp = self.http.post(&url).json(&body).send().await?;
        let status = resp.status();
        let text_resp = resp.text().await.unwrap_or_default();
        self.log_resp("prefill", &text_resp);
        if !status.is_success() {
            bail!("prefill 失败 {status}: {text_resp}");
        }
        // 用完删掉临时文件
        let _ = std::fs::remove_file(&wav_path);
        Ok(serde_json::from_str(&text_resp).unwrap_or(Value::Null))
    }

    /// 读 SSE 流 + 从引擎磁盘 output 拼 TTS 音频。
    ///
    /// llama.cpp-omni 的 decode SSE **不返回音频 base64**，只回 token id 文本；
    /// TTS vocoder 直接把 24 kHz PCM16 写成多个 `./tools/omni/output/round_XXX/tts_wav/wav_*.wav` 小文件。
    /// 所以我们：SSE 累积文本 → 等 wav 文件稳定 → 拼 wav → 重采样。
    pub async fn decode(&self, call_id: &str) -> Result<TurnOutput> {
        // 递增轮次计数器，与引擎 round_NNN 目录对齐（按 call_id 独立计数）
        let round_idx = self.call_round(call_id, true);
        let body = json!({
            "msg_type": 1,
            "media_type": 1,
            "session_id": call_id,
            "call_id": call_id,
            "stream": true,
            "round_idx": round_idx,
        });
        let url = format!("{}/v1/stream/decode", self.base);
        self.log_req("decode", &url, &body);

        // ① 目标 round 目录（与请求的 round_idx 对齐，不再靠扫描找"新 round"）
        let output_root = std::env::current_dir()
            .unwrap_or_else(|_| std::path::PathBuf::from("."))
            .join("tools")
            .join("omni")
            .join("output");
        tracing::info!(
            "decode[{call_id}]: output_root={}, round_idx={round_idx}",
            output_root.display(),
        );

        // 预清理目标 round 目录：保证 generation_done.flag / wav_* 都是本轮新写的，
        // 避免上一轮残留（尤其是 serve 模式复用 round 编号时）导致提前判定"已完成"。
        let target_dir = output_root.join(format!("round_{round_idx:03}"));
        if target_dir.exists() {
            let mut ok = std::fs::remove_dir_all(&target_dir).is_ok();
            if !ok {
                // ENOTEMPTY 多为与引擎写盘竞态，短暂退避后重试一次
                std::thread::sleep(std::time::Duration::from_millis(150));
                ok = std::fs::remove_dir_all(&target_dir).is_ok();
            }
            if ok {
                tracing::info!("decode[{call_id}]: 已清理旧目录 {}", target_dir.display());
            } else {
                // 清理失败不致命：collect_from_round 会用 flag mtime 过滤旧产物
                tracing::warn!("decode[{call_id}]: 清理旧目录失败，将依赖 flag mtime 过滤");
            }
        }

        let resp = self.http.post(&url).json(&body).send().await?;
        if !resp.status().is_success() {
            let status = resp.status();
            let text = resp.text().await.unwrap_or_default();
            bail!("decode 失败 {status}: {text}");
        }

        // ② 读 SSE 累积文本
        let mut text_out = String::new();
        let mut events = 0usize;
        let mut got_end = false;
        let mut buf = String::new();
        let mut stream = resp.bytes_stream();

        while let Some(chunk) = stream.next().await {
            let chunk = chunk.context("SSE 读流中断")?;
            buf.push_str(&String::from_utf8_lossy(&chunk));
            while let Some(pos) = buf.find('\n') {
                let line: String = buf.drain(..=pos).collect();
                let line = line.trim();
                if !line.starts_with("data:") {
                    continue;
                }
                let payload = line[5..].trim();
                if payload.is_empty() || payload == "[DONE]" || payload == "null" {
                    if payload == "[DONE]" { got_end = true; }
                    continue;
                }
                let v: Value = match serde_json::from_str(payload) {
                    Ok(v) => v,
                    Err(_) => continue,
                };
                events += 1;
                self.log_resp("decode-event", payload);

                // 打印所有顶层 key（调试用，上线可删）
                let keys: Vec<String> = v.as_object()
                    .map(|m| m.iter().map(|(k, val)| format!("{k}={}", match val {
                        Value::String(_) => "str",
                        Value::Number(_) => "num",
                        Value::Bool(_) => "bool",
                        Value::Array(_) => "arr",
                        Value::Object(_) => "obj",
                        Value::Null => "null",
                    })).collect())
                    .unwrap_or_default();
                tracing::info!("decode-event keys: [{}]", keys.join(", "));

                for key in ["delta", "text", "content", "text_delta"] {
                    if let Some(s) = v.get(key).and_then(Value::as_str) {
                        // 引擎 SSE 里 content 有时是 token id 空格串（比如 "0 0 0 0"），跳过
                        if !is_token_id_string(s) {
                            text_out.push_str(s);
                        }
                        break;
                    }
                }
                if v.get("end_of_turn").and_then(Value::as_bool).unwrap_or(false) {
                    got_end = true;
                }
            }
        }
        tracing::info!("decode[{call_id}]: SSE done, events={events}, text={:?}", text_out.chars().take(80).collect::<String>());

        // ③ 拼音频：直接按 round_idx 等 wav 文件稳定 → 拼 wav
        let pcm16le_8k = if got_end {
            match collect_from_round(&output_root, round_idx).await {
                Ok(pcm) => pcm,
                Err(e) => {
                    tracing::warn!("decode[{call_id}]: 音频拼合失败（不影响文本）: {e}");
                    Vec::new()
                }
            }
        } else {
            tracing::warn!("decode[{call_id}]: SSE 没收到 end_of_turn，跳过音频拼合");
            Vec::new()
        };

        tracing::info!(
            "decode[{call_id}]: final text={} chars, pcm16_8k={} bytes ({:.2}s)",
            text_out.chars().count(),
            pcm16le_8k.len(),
            pcm16le_8k.len() as f32 / (audio::NSBC_RATE * 2) as f32,
        );

        Ok(TurnOutput { text: text_out, pcm16le_8k, events })
    }

    /// 打断当前生成（用户 barge-in）。
    /// 目前 NSBC 侧打断由 Go 的 player.go 负责静音，此接口预留给后续全双工模式。
    #[allow(dead_code)]
    pub async fn interrupt(&self, call_id: &str) -> Result<()> {
        let body = json!({ "session_id": call_id, "call_id": call_id });
        let url = format!("{}/v1/stream/break", self.base);
        let resp = self.http.post(&url).json(&body).send().await?;
        if !resp.status().is_success() {
            let status = resp.status();
            let text = resp.text().await.unwrap_or_default();
            tracing::warn!("break 失败 {status}: {text}");
        }
        Ok(())
    }

    /// 关闭引擎侧 session（挂机时清理 KV cache / 多轮上下文）。
    /// 引擎端点：DELETE /sessions/:session_id/close
    pub async fn close_session(&self, call_id: &str) -> Result<()> {
        let url = format!("{}/sessions/{}/close", self.base, call_id);
        let resp = self.http.delete(&url).send().await?;
        if !resp.status().is_success() {
            let status = resp.status();
            let text = resp.text().await.unwrap_or_default();
            tracing::warn!("close_session 失败 {status}: {text}");
        } else {
            tracing::info!("close_session[{call_id}]: 引擎 session 已清理");
        }
        Ok(())
    }
}

/// 把 f32 PCM（单声道，给定采样率）写入临时 WAV 文件。
/// 返回 (文件路径, 采样点数)，路径用正斜杠避免 JSON 转义问题。
fn write_temp_wav(call_id: &str, samples: &[f32], rate: u32) -> Result<(String, u32)> {
    use hound::{SampleFormat, WavSpec, WavWriter};
    let spec = WavSpec {
        channels: 1,
        sample_rate: rate,
        bits_per_sample: 16,
        sample_format: SampleFormat::Int,
    };
    let dir = std::env::temp_dir().join("omni-bridge");
    std::fs::create_dir_all(&dir).ok();
    let safe_id = call_id.chars().map(|c| if c.is_alphanumeric() || c == '-' { c } else { '_' }).collect::<String>();
    let path = dir.join(format!("{}-{}.wav", safe_id, std::process::id()));
    let mut w = WavWriter::create(&path, spec).context("写临时 WAV 失败")?;
    for &s in samples {
        let v = (s.clamp(-1.0, 1.0) * i16::MAX as f32) as i16;
        w.write_sample(v)?;
    }
    w.finalize()?;
    let n = samples.len() as u32;
    // 用正斜杠，JSON 友好
    let p = path.display().to_string().replace('\\', "/");
    Ok((p, n))
}

/// 解析 WAV（PCM16/PCM32/F32）为 f32 采样 + 采样率。
fn wav_f32(bytes: &[u8]) -> Result<(Vec<f32>, u32)> {
    use hound::SampleFormat;
    let mut r = hound::WavReader::new(std::io::Cursor::new(bytes))?;
    let spec = r.spec();
    let max = if spec.bits_per_sample >= 32 {
        i32::MAX as f32
    } else {
        ((1i64 << (spec.bits_per_sample.saturating_sub(1))) - 1) as f32
    };
    let mut out = Vec::new();
    match spec.sample_format {
        SampleFormat::Int => {
            for s in r.samples::<i32>() {
                out.push(s? as f32 / max);
            }
        }
        SampleFormat::Float => {
            for s in r.samples::<f32>() {
                out.push(s?);
            }
        }
    }
    if spec.channels > 1 {
        out = out.chunks(spec.channels as usize).map(|c| c[0]).collect();
    }
    Ok((out, spec.sample_rate))
}

// ---------------------------------------------------------------------------
// TTS disk audio helpers
// ---------------------------------------------------------------------------

/// 等 TTS 写完 → 拼 wav → 24k f32 → 8k PCM16 LE。
///
/// 主判定：等 `generation_done.flag`（引擎在 round 结束时明确写入，实测可靠）。
/// 兜底：若 120s 未见 flag，退回"wav 数量稳定 + 最新 wav 静默 >1.5s"判定。
///
/// 早期版本只靠"数量稳定连续 1s"会导致**音频截断**：T2W 每段间隔约 1.5s，
/// 桥在 wav_1 还没落盘时就判定完成，只拿到 wav_0。
async fn collect_from_round(output_root: &Path, round: u32) -> Result<Vec<u8>> {
    let round_dir = output_root.join(format!("round_{round:03}"));
    let tts_wav = round_dir.join("tts_wav");
    let flag = tts_wav.join("generation_done.flag");

    // 记录进入时的旧 flag mtime：清理目录可能失败（并发写导致 ENOTEMPTY），
    // 此时旧 flag 仍在，必须只认"比进入时更新"的 flag，否则会读到上一轮音频。
    let old_flag_mtime = std::fs::metadata(&flag).ok().and_then(|m| m.modified().ok());

    // 等 tts_wav 目录出现（最多 8s）
    //
    // 正常情况 SSE done 后 1s 内就出现。只有引擎/桥刚启动、T2W vocoder 尚未
    // 预热时才会迟迟不出——那种情况下干等 30s 会把单轮拖到 35s（实测首通
    // "45 秒才听到声音"）。这里降到 8s：拿不到音频就当轮只回文本，由启动期
    // 预热（warmup）保证后续轮次正常。
    for _ in 0..16 {
        if tts_wav.is_dir() { break; }
        tokio::time::sleep(Duration::from_millis(500)).await;
    }
    if !tts_wav.is_dir() {
        bail!("等了 8s 还没看到 {}", tts_wav.display());
    }

    // 主判定：等 generation_done.flag（最多 120s）
    let mut got_flag = false;
    for _ in 0..240 {
        if let Ok(meta) = std::fs::metadata(&flag) {
            let fresh = match (old_flag_mtime, meta.modified().ok()) {
                (Some(old), Some(new)) => new > old,
                _ => true,
            };
            if fresh {
                got_flag = true;
                break;
            }
        }
        tokio::time::sleep(Duration::from_millis(500)).await;
    }

    if got_flag {
        let n = count_wav_files(&tts_wav);
        tracing::info!("round_{round:03}: generation_done.flag 已出现，wav 共 {n} 段");
        // 等最后一个 wav flush 到磁盘
        tokio::time::sleep(Duration::from_millis(300)).await;
    } else {
        tracing::warn!("round_{round:03}: 120s 未见 generation_done.flag，退回 wav 静默判定");
        // 兜底：数量稳定 + 最新 wav 的 mtime 距今 > 1.5s（大于 T2W 段间隔）
        let mut last_count = usize::MAX;
        let mut stable = 0;
        for _ in 0..120 {
            let count = count_wav_files(&tts_wav);
            let quiet = newest_wav_age(&tts_wav)
                .map(|d| d.as_millis() > 1500)
                .unwrap_or(false);
            if count > 0 && count == last_count && quiet {
                stable += 1;
                if stable >= 2 { break; }
            } else {
                stable = 0;
            }
            last_count = count;
            tokio::time::sleep(Duration::from_millis(500)).await;
        }
    }

    // 找所有 wav_*.wav，按数字排序
    let mut wavs: Vec<(u32, std::path::PathBuf)> = Vec::new();
    for entry in std::fs::read_dir(&tts_wav)
        .with_context(|| format!("读 tts_wav 失败: {}", tts_wav.display()))?
    {
        let entry = entry?;
        let name = entry.file_name();
        if let Some(rest) = name.to_string_lossy().strip_prefix("wav_") {
            if let Some(idx) = rest.strip_suffix(".wav") {
                if let Ok(n) = idx.parse::<u32>() {
                    wavs.push((n, entry.path()));
                }
            }
        }
    }
    wavs.sort_by_key(|(n, _)| *n);
    if wavs.is_empty() {
        bail!("tts_wav 里没有 wav_*.wav 文件");
    }
    tracing::info!("tts_wav: 找到 {} 个 wav", wavs.len());

    // 拼 f32 PCM（每个 wav 都是 24kHz PCM16 mono）
    let mut pcm24k: Vec<f32> = Vec::new();
    for (idx, path) in &wavs {
        let bytes = std::fs::read(path)
            .with_context(|| format!("读 {} 失败", path.display()))?;
        match wav_f32(&bytes) {
            Ok((samples, rate)) => {
                let s = if rate == audio::TTS_RATE {
                    samples
                } else {
                    audio::resample_any(&samples, rate, audio::TTS_RATE)
                };
                pcm24k.extend_from_slice(&s);
                tracing::info!("  wav_{idx}: {} samples @ {rate}", s.len());
            }
            Err(e) => {
                tracing::warn!("  wav_{idx}: 解码失败 {e}，跳过");
            }
        }
    }

    tracing::info!(
        "拼合完成: {} f32 samples @ 24kHz → {:.2}s",
        pcm24k.len(),
        pcm24k.len() as f32 / audio::TTS_RATE as f32,
    );

    // 重采样 24k → 8k → PCM16 LE
    let pcm8k_f32 = audio::resample_to_8k(&pcm24k, audio::TTS_RATE);
    Ok(audio::f32_to_pcm16le(&pcm8k_f32))
}

/// SSE content 字段可能是 token id 空格串（"0 0 0 0"），也可能是自然语言。
/// 前者长度通常很短且全是数字/空格；后者含字母/汉字/标点。
fn is_token_id_string(s: &str) -> bool {
    let trimmed = s.trim();
    if trimmed.is_empty() { return true; }
    // token id 串：只含数字和空白
    trimmed.chars().all(|c| c.is_ascii_digit() || c.is_whitespace())
}

/// 数 tts_wav 目录下 wav_*.wav 文件个数（用于判断 TTS 是否写完）。
fn count_wav_files(tts_wav: &Path) -> usize {
    let Ok(dir) = std::fs::read_dir(tts_wav) else { return 0 };
    dir.flatten()
        .filter(|e| {
            e.file_name()
                .to_string_lossy()
                .strip_prefix("wav_")
                .and_then(|s| s.strip_suffix(".wav"))
                .is_some()
        })
        .count()
}

/// 最新 wav 文件距今多久（用于兜底判定 TTS 是否已静默）。
fn newest_wav_age(tts_wav: &Path) -> Option<Duration> {
    let dir = std::fs::read_dir(tts_wav).ok()?;
    let mut newest: Option<std::time::SystemTime> = None;
    for entry in dir.flatten() {
        let name = entry.file_name();
        if name.to_string_lossy().strip_prefix("wav_").and_then(|s| s.strip_suffix(".wav")).is_none() {
            continue;
        }
        if let Ok(m) = entry.metadata() {
            if let Ok(t) = m.modified() {
                if newest.map(|n| t > n).unwrap_or(true) {
                    newest = Some(t);
                }
            }
        }
    }
    newest.and_then(|t| std::time::SystemTime::now().duration_since(t).ok())
}
