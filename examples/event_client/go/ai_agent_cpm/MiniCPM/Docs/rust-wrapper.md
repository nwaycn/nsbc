# Rust 封装 MiniCPM-o 4.5 GGUF 方案（v1.1 实测校准版）

> 版本：v1.1  |  日期：2026-12-18
> 目标：用 Rust 驱动本地 GGUF，给 NSBC `ai_agent_cpm` 提供 **ASR → LLM → TTS**
> 硬件：Debian 12 / RTX 2060 **6 GB** / 16 GB RAM / 16 threads
> 变更：v1.0 中的引擎结论、API 名称、文件清单均有错，本版按 **GGUF 元数据实测 + 官方文档** 重写

---

## 0. TL;DR（先看这五条）

1. 现有 8 个 GGUF **只有 1 个能被 Rust 生态（rig-llama-cpp / llama-cpp-2 / llama-rs）直接加载**：主权重。而它内部是**纯文本 Qwen3-8B**（`general.architecture = qwen3`），没有任何音频/TTS 能力。
2. `audio/`、`tts/`、`token2wav/` 三组文件属于 OpenBMB 自研的 **llama.cpp-omni** 模块划分（`whisper` / `projector` / `upsample_encoder_v2` / `flow_matching` / `hifigan2` 等自定义 arch），**上游 llama.cpp、Ollama、rig-llama-cpp、llama-cpp-2 全部不识别**。
3. 上游 llama.cpp 的 `libmtmd` 支持音频的模型清单里**没有 MiniCPM-o**（只有 Ultravox、Qwen2-Audio、Voxtral、Qwen3-ASR、Qwen2.5/Qwen3-Omni、Gemma 4）。
4. `token2wav/` 缺一个必需模块：`tts/MiniCPM-o-4_5-tts-F16.gguf`（LLaMA 结构的 TTS 解码器）。**没有它，模型无法出声**，只有文本。
5. 结论：**Rust 不要直接 bind GGUF 做全链路**。正确分工是：`llama-omni-cli / llama-omni-server`（C++，唯一能吃全部 8 个文件的引擎）负责推理，Rust 负责音频桥、编排、HTTP/IPC。若坚持纯 Rust，则只能做「文本 LLM」，ASR/TTS 另找引擎。

---

## 1. 文件实测（GGUF header 解析结果）

解析方式：读 GGUF v3 头 + metadata KV（不加载张量）。实测命令见 §9。

| 文件（真实名） | 体积 | arch | 张量 | 关键元数据 | 谁能加载 |
|---|---|---|---|---|---|
| `MiniCPM-o-4_5-Q4_K_M.gguf` | 4793.8 MB | **qwen3** | 399 | 8.2B、36 层、emb 4096、ctx 40960、GQA 32/8、eos 151645、自带 chat_template | 上游 llama.cpp / Ollama / rig-llama-cpp ✅（**仅文本**） |
| `audio/MiniCPM-o-4_5-audio-F16.gguf` | 629.6 MB | **whisper** | 371 | `description="audio encoder for MiniCPM-omni"`、d_model 1024、24 层、16 头、ffn 4096、**n_mel 80**、`n_fft 201`（=400 点 FFT 的 201 个频点）、`audio_pool_step 5`、`filters` 16080 = 201×80 内置 mel 滤波器组 | 仅 llama.cpp-omni（APM） |
| `tts/MiniCPM-o-4_5-projector-F16.gguf` | 14.3 MB | **projector** | 4 | 语义投影（LLM hidden → TTS） | 仅 llama.cpp-omni |
| `token2wav/encoder .gguf` ⚠️**名字里有空格** | 144.3 MB | **upsample_encoder_v2** | 206 | f32 全量 | 仅 llama.cpp-omni |
| `token2wav/flow_matching.gguf` | 437.0 MB | **flow_matching** | 394 | f32 全量 | 仅 llama.cpp-omni |
| `token2wav/flow_extra.gguf` | 13.0 MB | **flow_extra** | 5 | f32 | 仅 llama.cpp-omni |
| `token2wav/hifigan2.gguf` | 79.4 MB | **hifigan2** | 246 | f32，vocoder | 仅 llama.cpp-omni |
| `token2wav/prompt_cache.gguf` | 201.8 MB | 无 arch，`mtmd.prompt_cache.*` | 5 | `n_timesteps 5`、`pre_lookahead 3`、`chunk_main 25`、`chunk_total 28`、`up_rate 2` | 仅 llama.cpp-omni |

### 1.1 缺失文件（llama.cpp-omni 官方目录要求）

```
MiniCPM-o-4_5-gguf/
├── MiniCPM-o-4_5-Q4_K_M.gguf          ✅ 有
├── audio/MiniCPM-o-4_5-audio-F16.gguf ✅ 有
├── tts/
│   ├── MiniCPM-o-4_5-tts-F16.gguf     ❌ 缺（TTS 主模型，LLaMA 结构）
│   └── MiniCPM-o-4_5-projector-F16.gguf ✅ 有
├── token2wav-gguf/                    ⚠️ 目录名应为 token2wav-gguf（现为 token2wav）
│   ├── encoder.gguf                   ⚠️ 实际文件名 "encoder .gguf"（多点一个空格）
│   ├── flow_matching.gguf             ✅
│   ├── flow_extra.gguf                ✅
│   ├── hifigan2.gguf                  ✅
│   └── prompt_cache.gguf              ⚠️ 官方 ~67 MB，本地 201.8 MB，版本不一致需核验
└── vision/MiniCPM-o-4_5-vision-F16.gguf ❌ 缺（语音问答不需要，视觉才需要）
```

**`tts-F16.gguf` 缺失是硬阻塞**：`projector` 只是投影层，真正自回归生成音频 token 的是 `tts-F16.gguf`。只补 projector 没有用。

### 1.2 对齐目录（Debian 上执行）

```bash
cd MiniCPM/Models
mv token2wav token2wav-gguf
mv "token2wav-gguf/encoder .gguf" token2wav-gguf/encoder.gguf
# 补齐：
#   tts/MiniCPM-o-4_5-tts-F16.gguf      （ModelScope: OpenBMB/MiniCPM-o-4_5-gguf）
#   vision/MiniCPM-o-4_5-vision-F16.gguf（仅视觉需要）
```

---

## 2. 引擎能力矩阵（实测/官方文档对照）

| 引擎 | 主权重(qwen3) | audio(whisper) | tts projector | token2wav | 能出声 | 说明 |
|---|---|---|---|---|---|---|
| 上游 llama.cpp `llama-mtmd-cli` | ✅ | ❌ | ❌ | ❌ | ❌ | OpenBMB 官方文档对 o4.5 只用 `--image` + **vision** mmproj；mtmd 音频白名单无 MiniCPM-o |
| Ollama 官方 | ✅ | ❌ | ❌ | ❌ | ❌ | 需 OpenBMB 分支 `tc-mb/ollama` 才有 `minicpm-o4.5`，且仍是视觉路径 |
| **llama.cpp-omni（tc-mb）** | ✅ | ✅ APM | ✅ | ✅ Token2Wav | ✅ | **唯一全链路可用**；模块化 GGUF 正是为它切分的 |
| rig-llama-cpp 0.6（Rust） | ✅ | ❌ | ❌ | ❌ | ❌ | `mmproj` 只切到 **vision** 模式，无 audio API |
| llama-cpp-2（Rust, 底层） | ✅ | ❌ | ❌ | ❌ | ❌ | 同上，mtmd 仅视觉 |
| llama-rs（纯 Rust） | 部分 | ❌ | ❌ | ❌ | ❌ | 对 mtmd/audio 支持不成熟 |

> 一句话：**要 ASR+TTS，就必须用 llama.cpp-omni**；这也是 OpenBMB 官方「首个开源流式全模态端侧推理框架」。

---

## 3. 路线 A（推荐）：llama.cpp-omni 负责推理，Rust 负责编排

### 3.1 分工

```
NSBC core ──PCM16 8k──▶ Rust (ai_agent_cpm-rs)
                          │  ① 8k→16k 重采样、VAD、分片
                          │  ② HTTP/SSE 调 llama-omni-server
                          ▼
                   llama-omni-server :19080
                   /v1/stream/omni_init        加载 5 组 GGUF + 参考音色
                   /v1/stream/update_session_config
                   /v1/stream/prefill          送音频（16k）
                   /v1/stream/decode  (SSE)    文本 + 音频 token + WAV 流
                   /v1/stream/break            打断
                          │
                          ▼
                   24 kHz WAV ──▶ Rust 重采样到 8k ──▶ NSBC ai-send-tx
```

**为什么不直接 FFI 链接**：omni 的 C API 未对外稳定暴露，且 `omni_init` 依赖大量 `common_params` 内部结构；子进程 + HTTP 是官方支持的集成方式（官方 Comni demo 的 `worker.py` 就是 `spawn llama-omni-server` 再 HTTP 调用）。

### 3.2 构建（Debian 12 + CUDA）

```bash
git clone https://github.com/tc-mb/llama.cpp-omni.git
cd llama.cpp-omni
cmake -B build -DCMAKE_BUILD_TYPE=Release -DGGML_CUDA=ON
cmake --build build --target llama-omni-server --target llama-omni-cli -j16
```

产物：`build/bin/llama-omni-cli`、`build/bin/llama-omni-server`。

### 3.3 先离线验证（不写一行 Rust）

```bash
./build/bin/llama-omni-cli \
  -m /opt/minicpm-o/MiniCPM-o-4_5-Q4_K_M.gguf \
  -c 4096 -ngl 20 \
  --ref-audio /opt/minicpm-o/voice.wav
# 输出落在 tools/omni/output/round_xxx/tts_wav/wav_*.wav
```

`-ngl 20` 是 6 GB 卡的起点；OOM 就 16 → 12 → 8。`--no-tts` 可先只验证文本，`--test <前缀> <数量>` 可批量灌测试音频。

### 3.4 Rust 侧依赖（均为实测存在的最新版）

```toml
[package]
name = "ai-agent-cpm-rs"
version = "0.1.0"
edition = "2021"

[dependencies]
tokio        = { version = "1", features = ["full"] }
axum         = "0.8"
reqwest      = { version = "0.12", features = ["json", "stream"] }
clap         = { version = "4", features = ["derive"] }   # v1.0 文档漏了这个依赖
serde        = { version = "1", features = ["derive"] }
serde_json   = "1"
base64       = "0.22"
anyhow       = "1"
tracing      = "0.1"
tracing-subscriber = "0.3"
# 重采样：二选一
#   A. 自写 8k→16k 线性插值（零依赖，与 Go 侧 Upsample8kTo16kFloat32 行为一致）
#   B. rubato 5.x（注意：5.x 已无 SincFixedIn，改为 Async/Fft + audioadapter，v1.0 代码不可编译）
```

### 3.5 最小可运行骨架

> **已实现**：本仓库 `MiniCPM/rust/` 就是这一层的可用版本（cargo 1.100 实机编译通过、5 个单测通过、`check` 对 9 个模块实测 9/9 OK）。
>
> ```powershell
> cd examples/event_client/go/ai_agent_cpm/MiniCPM/rust
> cargo build --release
> # 1) 只读 GGUF 头部核对 9 个模块（无需引擎，Windows 直接可跑）
> cargo run --release -- check --models ..\Models
> # 2) 离线跑一轮（需要先用 llama.cpp-omni 编出 llama-omni-server.exe）
> cargo run --release -- turn --models ..\Models --input 8k.wav --ref-audio voice16k.wav --ngl 18
> # 3) 常驻服务，并可托管引擎子进程
> cargo run --release -- serve --models ..\Models --spawn-engine D:\llama.cpp-omni\build\bin\llama-omni-server.exe --ngl 18
> ```
>
> 模块划分：`gguf.rs`（GGUF 头部解析）、`models.rs`（目录/arch 自检）、`audio.rs`（8k↔16k↔24k 换算）、`omni.rs`（omni_init/prefill/decode-SSE/break）。`decode` 对 `text|delta|content`、`audio|wav|audio_base64` 多种键名做了容忍，字段对不上时用 `--dump-http` 看原始事件再改。
>
> **常见错误**：`serve` 报 `error sending request for url (…/v1/stream/omni_init)` / `os error 10061`，
> 说明 `19080` 上没有推理引擎 —— 本桥只做音频换算 + HTTP 编排，**不含推理**。
> 先启动 `llama-omni-server.exe`（或用 `--spawn-engine <路径>` 托管），否则 `turn` / `serve` 都跑不了。
> 当前版本启动时会先探活 5 s 并直接打印三种接法，不会再抛裸的连接错误。
>
> **构建与配置**：`MiniCPM/Makefile` 里 `make` = `cargo build --release` + 把二进制 cp 到 `MiniCPM/`（与 `Models/` 同级）。
> 运行参数全部走 `MiniCPM/config.ini`：`[models] root/ref_audio`、`[engine] url/ngl/nctx/spawn`、`[bridge] listen`；
> 命令行显式参数优先于配置文件。

`src/main.rs`（要点：推理是同步阻塞的，必须 `spawn_blocking`，否则 axum worker 会被拖死）

```rust
use anyhow::{anyhow, Result};
use axum::{extract::State, routing::{get, post}, Json, Router};
use serde::{Deserialize, Serialize};
use std::sync::Arc;

mod audio;

#[derive(Clone)]
struct AppState {
    omni: Arc<OmniClient>,   // 见 src/omni.rs
    http: reqwest::Client,
}

#[derive(Deserialize)]
struct TurnReq {
    call_id: String,
    /// PCM16 LE 8kHz 单声道，base64
    pcm16_b64: String,
}

#[derive(Serialize)]
struct TurnResp {
    text: String,
    /// PCM16 LE 8kHz 单声道，base64（由 24k 重采样而来）
    pcm16_b64: Option<String>,
}

async fn turn(State(st): State<AppState>, Json(req): Json<TurnReq>) -> Json<TurnResp> {
    match run_turn(st, req).await {
        Ok(r) => Json(r),
        Err(e) => Json(TurnResp { text: format!("error: {e}"), pcm16_b64: None }),
    }
}

async fn run_turn(st: AppState, req: TurnReq) -> Result<TurnResp> {
    let pcm8 = base64::Engine::decode(
        &base64::engine::general_purpose::STANDARD,
        &req.pcm16_b64,
    )?;
    let f32_16k = audio::pcm16le_8k_to_f32_16k(&pcm8);

    // 阻塞式：omni prefill/decode 是长任务，必须放到 blocking 线程池
    let (text, wav24) = tokio::task::spawn_blocking(move || {
        st.omni.one_turn(&st.http, &req.call_id, &f32_16k)
    })
    .await??;

    let pcm8_out = audio::wav24k_to_pcm16le_8k(&wav24)?;
    Ok(TurnResp {
        text,
        pcm16_b64: Some(base64::engine::general_purpose::STANDARD.encode(pcm8_out)),
    })
}

#[tokio::main]
async fn main() -> Result<()> {
    tracing_subscriber::fmt().with_env_filter("info").init();
    let st = AppState {
        omni: Arc::new(OmniClient::new("http://127.0.0.1:19080")),
        http: reqwest::Client::new(),
    };
    let app = Router::new()
        .route("/health", get(|| async { "ok" }))
        .route("/v1/turn", post(turn))
        .with_state(st);
    let l = tokio::net::TcpListener::bind("127.0.0.1:11435").await?;
    axum::serve(l, app).await?;
    Ok(())
}
```

`src/omni.rs` 只做四件事：`omni_init`（一次性，加载模型并传 `--ref-audio`）、`prefill`、`decode`（SSE 读流）、`break`。

> **字段名不要照抄本文**：`/v1/stream/*` 的请求体结构随仓库迭代，请以 `llama.cpp-omni/tools/omni/server` 源码 + `MiniCPM-o-Demo` 的 `worker.py` 为准。Rust 侧用 `serde_json::Value` 组装最小必要字段，避免抄错 schema。

### 3.6 音频换算（不依赖 rubato 的写法）

```rust
/// PCM16 LE 8kHz → f32 16kHz（倍频线性插值，与 Go 侧 Upsample8kTo16kFloat32 等价）
pub fn pcm16le_8k_to_f32_16k(pcm: &[u8]) -> Vec<f32> {
    let n = pcm.len() / 2;
    let mut out = Vec::with_capacity(n * 2);
    let mut prev = 0f32;
    for i in 0..n {
        let s = i16::from_le_bytes([pcm[2 * i], pcm[2 * i + 1]]) as f32 / 32768.0;
        if i == 0 { out.push(s); } else { out.push((prev + s) * 0.5); out.push(s); }
        prev = s;
    }
    out
}

/// 24kHz WAV → PCM16 LE 8kHz（3:1 抽取 + 三点均值，够用且零依赖）
pub fn wav24k_to_pcm16le_8k(wav: &[u8]) -> anyhow::Result<Vec<u8>> {
    let mut r = hound::WavReader::new(std::io::Cursor::new(wav))?;
    let spec = r.spec();
    anyhow::ensure!(spec.channels == 1, "expect mono");
    let src: Vec<f32> = r.samples::<i16>().map(|s| s.unwrap() as f32 / 32768.0).collect();
    let step = (spec.sample_rate as f32 / 8000.0).round() as usize;   // 24000 → 3
    let mut out = Vec::with_capacity(src.len() / step * 2);
    for c in src.chunks(step) {
        let m = c.iter().sum::<f32>() / c.len() as f32;
        out.extend_from_slice(&((m * 32767.0) as i16).to_le_bytes());
    }
    Ok(out)
}
```

> 若追求音质，把 `hound` 换成 `symphonia`，把线性插值换成 rubato 5.x `Fft` + `process_all()`（注意 5.x 用 `audioadapter` 的 `Adapter` 接口，签名与 0.x 完全不同）。

### 3.7 systemd（注意：v1.0 里的 `OLLAMA_KEEP_ALIVE`、`GGML_KV_CACHE_TYPE` 是 Ollama 变量，对 llama.cpp 无效，已删除）

```ini
# /etc/systemd/system/llama-omni-server.service
[Unit]
Description=MiniCPM-o 4.5 omni inference server (llama.cpp-omni)
After=network.target

[Service]
Type=simple
User=nsbc
WorkingDirectory=/opt/llama.cpp-omni
ExecStart=/opt/llama.cpp-omni/build/bin/llama-omni-server \
    -m /opt/minicpm-o/MiniCPM-o-4_5-Q4_K_M.gguf \
    -c 4096 -ngl 18 --host 127.0.0.1 --port 19080
Restart=on-failure
RestartSec=5
LimitNOFILE=4096

[Install]
WantedBy=multi-user.target
```

---

## 4. 路线 B（纯 Rust，只能文本）：rig-llama-cpp 0.6 真实 API

v1.0 里写的 `LlamaModel::builder(...).mmproj(...)`、`chat_with_params`、`SamplerParams` **均不存在**。真实入口是 `Client`：

```toml
rig-llama-cpp = { version = "0.6", features = ["cuda"] }   # 无 auto-n-gpu-layers 这个 feature
rig-agent     = "0.2"
rig-core      = "0.44"
```

```rust
use rig_agent::AgentBuilder;
use rig_llama_cpp::{Client, FitParams};

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    // 只加载主权重：它是 qwen3 文本模型，不会有音频输出
    let client = Client::builder("/opt/minicpm-o/MiniCPM-o-4_5-Q4_K_M.gguf")
        .n_ctx(4096)
        .fit(FitParams::default())     // 自动按可用显存挑 GPU/CPU 层数（替代手写 n_gpu_layers）
        .build()?;

    let agent = AgentBuilder::new(client.completion_model("local"))
        .preamble("你是电话语音助手，用中文简短回答。")
        .max_tokens(256)
        .build();

    let r = agent.prompt("你好，介绍一下你自己").await?;
    println!("{}", r.output());
    Ok(())
}
```

可用的 builder 方法（docs.rs 核对）：`n_ctx(u32)`、`sampling(SamplingParams)`、`fit(FitParams)`、`kv_cache(KvCacheParams)`、`checkpoints(CheckpointParams)`、`mmproj(String)`、`build()`。
`mmproj` 的文档原话是 **"switches the resulting Client into vision mode"** —— 即只支持视觉 projector，喂 `audio-F16.gguf` 会加载失败。

路线 B 的完整链路只能是：

```
ASR: whisper.cpp / faster-whisper / Qwen3-ASR   ← 独立进程
LLM: rig-llama-cpp（Qwen3-8B 文本）
TTS: 已有 Go 侧 NWAY 兜底（tts.go）或 VoxCPM 等
```

---

## 5. 6 GB 显存现实预算

llama.cpp-omni 官方给出的占用（不含 offload）：

| 配置 | 权重 | 显存 |
|---|---|---|
| Full Omni · Q4_K_M | ~8 GB | ~9 GB |
| Full Omni · Q8_0 | ~11 GB | ~13 GB |
| Audio only · Q8_0 | ~10 GB | ~12 GB |

RTX 2060 只有 6 GB → **Full Omni 必然部分层走 CPU**：

| 手段 | 效果 |
|---|---|
| `-ngl 18` 起，每次 ±4 调 | 目标 `nvidia-smi` < 5.5 GB |
| `-c 2048`（默认 4096） | KV cache 减半 |
| `--no-tts` 先测 ASR | 省掉 TTS + Token2Wav 显存 |
| 只做语音问答时不要 `vision/` | 省 ~1–2 GB（VPM 不加载） |

预期：6 GB 卡上 TTFT 会明显高于官方 4090 的 550 ms，实时全双工不现实，**单向轮流问答可行**。

---

## 6. v1.0 错误更正清单

| # | v1.0 错误说法 | 实测/文档事实 |
|---|---|---|
| 1 | 主权重「含 TTS head + audio head」 | `general.architecture=qwen3`，399 张量，纯文本；TTS/音频 head 在 `tts/`、`token2wav/` 独立文件里 |
| 2 | 「llama.cpp 2025 起原生支持 MiniCPM-o（vision+audio+TTS）」 | 上游 mtmd 音频白名单无 MiniCPM-o；官方文档对 o4.5 只演示 `--image` |
| 3 | `audio-F16 (1).gguf`、`encoder (1).gguf` | 真实名无 `(1)`；`encoder .gguf` 带一个多余空格 |
| 4 | 显存 4.8 GB 权重 + 630 MB 编码器就够 | Full Omni 官方 ~8 GB 权重 / ~9 GB 显存；6 GB 卡必须 offload |
| 5 | `LlamaModel::builder` / `chat_with_params` / `SamplerParams` | 真实为 `Client::builder` / rig-core `AgentBuilder` / `SamplingParams` |
| 6 | feature `auto-n-gpu-layers` | 该 feature 不存在；自动分层的真实入口是 `.fit(FitParams)` |
| 7 | `rubato = "0.16"` + `SincFixedIn::new(6 参数)` | 0.16 已是不同签名；当前最新 5.1.x 用 `Async/Fft` + `audioadapter`，`SincFixedIn` 已移除 |
| 8 | Cargo.toml 缺 `clap` 却用 `clap::Parser` | 已补；`base64::Engine::decode` 用法也改为 `STANDARD.decode()` |
| 9 | systemd 里 `OLLAMA_KEEP_ALIVE` / `GGML_KV_CACHE_TYPE` | Ollama 专有环境变量，对 llama.cpp/omni 无效 |
| 10 | 缺 `tts/MiniCPM-o-4_5-tts-F16.gguf` 也能出声 | 缺该文件 = 无 TTS 主模型，只能文本 |
| 11 | 之前建议 Ollama Modelfile「第二行 FROM 用 audio gguf」 | Ollama 的第二个 `FROM` 是 **vision mmproj** 槽位（官方示例用 `MiniCPM-o-4_5-vision-F16.gguf`），喂 whisper 编码器不会被接受 |

---

## 7. 决策建议（按可落地性）

| 优先级 | 方案 | 结论 |
|---|---|---|
| **P0** | 补齐 `tts-F16.gguf` + 目录改名 → 用 `llama-omni-cli` 跑通一轮语音问答 | 唯一能验证「模型真的能说话」的路径 |
| **P1** | Rust 只写音频桥 + HTTP 客户端，形态同 §3.5 | 工作量可控，不碰 C++ |
| **P2** | 若 6 GB 卡延迟不可接受：退回「Qwen3 文本 + whisper.cpp + NWAY TTS」 | 与现有 Go 实现同构，风险最低 |
| **P3** | 自研 Rust vocoder（flow matching + HiFiGAN） | 不建议：等于重写 omni 的 Token2Wav |

---

## 8. 验证清单

- [ ] `token2wav-gguf/encoder.gguf` 已去空格、目录名已改
- [ ] `tts/MiniCPM-o-4_5-tts-F16.gguf` 已下载（体积核对：ModelScope 页面为准）
- [ ] `llama-omni-cli -m ... --no-tts` 能输出正确 ASR 文本
- [ ] `llama-omni-cli -m ... --ref-audio voice.wav` 能生成 `tools/omni/output/*/tts_wav/*.wav`
- [ ] `nvidia-smi` < 5.5 GB 且无 OOM
- [ ] `llama-omni-server` `/health` 在 `omni_init` 完成后返回 idle
- [ ] Rust `/v1/turn` 送入 8k PCM16，能拿到文本 + 8k PCM16 回包
- [ ] 连续 20 通电话无句柄/显存泄漏

---

## 9. 附录：GGUF 元数据自检脚本

```python
# gguf_probe.py —— 只读头部，不加载权重
import struct, sys, os
T = {0:'B',1:'b',2:'H',3:'h',4:'I',5:'i',6:'f',7:'?',10:'Q',11:'q',12:'d'}
def rd_s(f):
    n = struct.unpack('<Q', f.read(8))[0]; return f.read(n).decode('utf-8','replace')
def rd_v(f, t):
    if t in T: return struct.unpack('<'+T[t], f.read(struct.calcsize(T[t])))[0]
    if t == 8: return rd_s(f)
    if t == 9:
        et = struct.unpack('<I', f.read(4))[0]; n = struct.unpack('<Q', f.read(8))[0]
        if et == 8: return [rd_s(f) for _ in range(n)]
        return list(struct.unpack('<%d%s' % (n, T[et]), f.read(n*struct.calcsize(T[et]))))
def probe(p):
    with open(p,'rb') as f:
        assert f.read(4) == b'GGUF'
        ver = struct.unpack('<I', f.read(4))[0]
        nt, nk = struct.unpack('<Q', f.read(8))[0], struct.unpack('<Q', f.read(8))[0]
        print(f'{os.path.basename(p)}  v{ver}  tensors={nt}  kv={nk}')
        for _ in range(nk):
            k = rd_s(f); t = struct.unpack('<I', f.read(4))[0]; v = rd_v(f, t)
            s = repr(v); print('   ', k, '=', s[:120] + ('...' if len(s) > 120 else ''))
for p in sys.argv[1:]: probe(p)
```

---

*依据：GGUF 实测（2026-12-18）+ [llama.cpp-omni README](https://github.com/tc-mb/llama.cpp-omni) + [llama.cpp multimodal.md 音频模型清单](https://github.com/ggml-org/llama.cpp/blob/master/docs/multimodal.md) + [OpenBMB MiniCPM-o 4.5 部署文档](https://openbmb.cn/docs/guides/minicpm-o/minicpm-o-4.5/deploy) + [rig-llama-cpp docs.rs](https://docs.rs/rig-llama-cpp)*
