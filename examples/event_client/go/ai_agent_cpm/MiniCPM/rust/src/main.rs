// minicpm-omni-bridge —— MiniCPM-o 4.5 语音问答桥（Windows / Linux 通用）
//
// 职责分工（对应 Docs/rust-wrapper.md 路线 A）：
//   本进程  : 模型自检、8k<->16k<->24k 音频换算、HTTP 编排、SSE 收流
//   llama-omni-server.exe : 真正的 GGUF 推理（VPM/APM/LLM/TTS/Token2Wav）
//
// 子命令：
//   check     只读 GGUF 头部，核对 9 个模块的 arch 是否齐全（无需引擎即可跑）
//   turn      离线跑一轮：读 wav → prefill → decode → 写 wav
//   serve     常驻 HTTP 服务，给 NSBC 侧调用

mod audio;
mod config;
mod gguf;
mod models;
mod omni;

use anyhow::{bail, Context, Result};
use axum::{
    extract::State,
    routing::{get, post},
    Json, Router,
};
use clap::{Parser, Subcommand};
use serde::{Deserialize, Serialize};
use std::net::SocketAddr;
use std::path::{Path, PathBuf};
use std::time::Duration;

const DEFAULT_MODELS: &str = "Models";
const DEFAULT_ENGINE: &str = "http://127.0.0.1:19080";
const DEFAULT_LISTEN: &str = "127.0.0.1:11435";
const DEFAULT_NGL: i32 = 18;
const DEFAULT_NCTX: u32 = 4096;

#[derive(Parser)]
#[command(
    name = "minicpm-omni-bridge",
    version,
    about = "MiniCPM-o 4.5 语音问答桥"
)]
struct Args {
    /// 配置文件；默认 ./config.ini，不存在则全部走内置默认值
    #[arg(long, global = true, default_value = "config.ini")]
    config: PathBuf,
    #[command(subcommand)]
    cmd: Cmd,
}

#[derive(Subcommand)]
enum Cmd {
    /// 核对模型目录与 GGUF arch（不启动引擎）
    Check {
        /// 模型根目录；缺省取 config.ini 的 [models] root，再缺省 Models
        #[arg(long)]
        models: Option<PathBuf>,
    },

    /// 离线跑一轮语音问答
    Turn {
        /// 模型根目录；缺省取 config.ini 的 [models] root
        #[arg(long)]
        models: Option<PathBuf>,
        /// 输入 wav（8k/16k/24k 单声道均可）
        #[arg(long)]
        input: PathBuf,
        /// 输出 wav（8 kHz PCM16）
        #[arg(long, default_value = "reply_8k.wav")]
        output: PathBuf,
        /// 引擎地址；缺省取 config.ini 的 [engine] url
        #[arg(long)]
        engine: Option<String>,
        #[arg(long, default_value = "offline-1")]
        call_id: String,
        /// 参考音色 wav（16 kHz 单声道 3–10 s）；缺省取 [models] ref_audio
        #[arg(long)]
        ref_audio: Option<PathBuf>,
        /// GPU 分层；缺省取 [engine] ngl
        #[arg(long)]
        ngl: Option<i32>,
        /// 上下文长度；缺省取 [engine] nctx
        #[arg(long)]
        nctx: Option<u32>,
        #[arg(long)]
        dump_http: bool,
    },

    /// 常驻 HTTP 服务
    Serve {
        /// 模型根目录；缺省取 config.ini 的 [models] root
        #[arg(long)]
        models: Option<PathBuf>,
        /// 引擎地址；缺省取 [engine] url
        #[arg(long)]
        engine: Option<String>,
        /// 桥监听地址；缺省取 [bridge] listen
        #[arg(long)]
        listen: Option<String>,
        /// 参考音色 wav；缺省取 [models] ref_audio
        #[arg(long)]
        ref_audio: Option<PathBuf>,
        /// GPU 分层；缺省取 [engine] ngl
        #[arg(long)]
        ngl: Option<i32>,
        /// 上下文长度；缺省取 [engine] nctx
        #[arg(long)]
        nctx: Option<u32>,
        /// llama-omni-server(.exe) 路径；给了就由本进程拉起并托管，缺省取 [engine] spawn
        #[arg(long)]
        spawn_engine: Option<PathBuf>,
        #[arg(long)]
        dump_http: bool,
    },
}

fn main() -> Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env()
                .unwrap_or_else(|_| tracing_subscriber::EnvFilter::new("info")),
        )
        .init();

    let args = Args::parse();
    let ini = config::Ini::load(&args.config)?;
    if ini.loaded {
        tracing::info!("配置: {}（{} 项）", ini.path.display(), ini.len());
    } else {
        tracing::warn!("配置 {} 不存在，全部使用内置默认值", ini.path.display());
    }

    match args.cmd {
        Cmd::Check { models } => {
            let root = models
                .or_else(|| ini.path("models", "root"))
                .unwrap_or_else(|| PathBuf::from(DEFAULT_MODELS));
            cmd_check(&root)
        }
        Cmd::Turn {
            models,
            input,
            output,
            engine,
            call_id,
            ref_audio,
            ngl,
            nctx,
            dump_http,
        } => {
            let root = models
                .or_else(|| ini.path("models", "root"))
                .unwrap_or_else(|| PathBuf::from(DEFAULT_MODELS));
            let engine = engine
                .or_else(|| ini.s("engine", "url").map(str::to_string))
                .unwrap_or_else(|| DEFAULT_ENGINE.to_string());
            let ref_audio = ref_audio.or_else(|| ini.path("models", "ref_audio"));
            let ngl = ngl
                .or_else(|| ini.i32("engine", "ngl"))
                .unwrap_or(DEFAULT_NGL);
            let nctx = nctx
                .or_else(|| ini.u32("engine", "nctx"))
                .unwrap_or(DEFAULT_NCTX);
            let bin_dir = ini.path("engine", "bin_dir");
            let assistant_prompt = ini.s("models", "assistant_prompt").map(str::to_string);
            run_async(async_main_turn(
                root,
                input,
                output,
                engine,
                call_id,
                ref_audio,
                ngl,
                nctx,
                bin_dir,
                assistant_prompt,
                dump_http,
            ))
        }
        Cmd::Serve {
            models,
            engine,
            listen,
            ref_audio,
            ngl,
            nctx,
            spawn_engine,
            dump_http,
        } => {
            let root = models
                .or_else(|| ini.path("models", "root"))
                .unwrap_or_else(|| PathBuf::from(DEFAULT_MODELS));
            let engine = engine
                .or_else(|| ini.s("engine", "url").map(str::to_string))
                .unwrap_or_else(|| DEFAULT_ENGINE.to_string());
            let listen = listen
                .or_else(|| ini.s("bridge", "listen").map(str::to_string))
                .unwrap_or_else(|| DEFAULT_LISTEN.to_string());
            let ref_audio = ref_audio.or_else(|| ini.path("models", "ref_audio"));
            let ngl = ngl
                .or_else(|| ini.i32("engine", "ngl"))
                .unwrap_or(DEFAULT_NGL);
            let nctx = nctx
                .or_else(|| ini.u32("engine", "nctx"))
                .unwrap_or(DEFAULT_NCTX);
            let spawn_engine = spawn_engine.or_else(|| ini.path("engine", "spawn"));
            let bin_dir = ini.path("engine", "bin_dir");
            let assistant_prompt = ini.s("models", "assistant_prompt").map(str::to_string);
            run_async(async_main_serve(
                root,
                engine,
                listen,
                ref_audio,
                ngl,
                nctx,
                spawn_engine,
                bin_dir,
                assistant_prompt,
                dump_http,
            ))
        }
    }
}

fn run_async<F: std::future::Future<Output = Result<()>>>(f: F) -> Result<()> {
    tokio::runtime::Builder::new_multi_thread()
        .enable_all()
        .build()?
        .block_on(f)
}

// ---------------------------------------------------------------------------
// check
// ---------------------------------------------------------------------------

fn cmd_check(root: &Path) -> Result<()> {
    if !root.exists() {
        bail!("模型目录不存在: {}", root.display());
    }
    let rep = models::check(root);
    println!("模型目录: {}\n", rep.root.display());
    println!(
        "{:<18} {:>10}  {:<22} {:<18} {}",
        "模块", "体积(MB)", "实际 arch", "期望 arch", "状态"
    );
    println!("{}", "-".repeat(88));
    for r in &rep.rows {
        let arch = r.actual_arch.as_deref().unwrap_or("-");
        let expect = r.expect_arch.unwrap_or("-");
        let status = if r.ok {
            "OK".to_string()
        } else if !r.exists {
            "MISSING".to_string()
        } else {
            format!("FAIL {}", r.note)
        };
        println!(
            "{:<18} {:>10.1}  {:<22} {:<18} {}",
            r.label, r.size_mb, arch, expect, status
        );
    }
    println!();
    if let Some(w) = models::warn_non_ascii(root) {
        println!("⚠ {w}");
    }
    let total: f64 = rep.rows.iter().map(|r| r.size_mb).sum();
    println!("合计 {:.1} MB ({:.2} GB)", total, total / 1024.0);

    if rep.all_ok() {
        println!("\n全部就绪。下一步：\n  minicpm-omni-bridge turn --models <dir> --input 8k.wav");
        Ok(())
    } else {
        bail!("有模块缺失或 arch 不符，见上表")
    }
}

// ---------------------------------------------------------------------------
// turn
// ---------------------------------------------------------------------------

#[allow(clippy::too_many_arguments)]
async fn async_main_turn(
    root: PathBuf,
    input: PathBuf,
    output: PathBuf,
    engine: String,
    call_id: String,
    ref_audio: Option<PathBuf>,
    ngl: i32,
    nctx: u32,
    bin_dir: Option<PathBuf>,
    assistant_prompt: Option<String>,
    dump_http: bool,
) -> Result<()> {
    let rep = models::check(&root);
    if !rep.all_ok() {
        for r in rep.rows.iter().filter(|r| !r.ok) {
            tracing::error!("{} {}: {}", r.label, r.path.display(), r.note);
        }
        bail!("模型自检未通过，先跑 `check`");
    }
    let paths = models::EnginePaths::from_root(&root)?;

    let wav = std::fs::read(&input).with_context(|| format!("读不到 {}", input.display()))?;
    let pcm16k = audio::wav_to_f32_16k(&wav)?;
    tracing::info!(
        "输入 {} 采样点（16 kHz，{:.2} s）",
        pcm16k.len(),
        pcm16k.len() as f32 / 16000.0
    );

    let client = omni::OmniClient::new(&engine, dump_http);
    ensure_engine(&client, &engine).await?;
    tracing::info!("omni_init ...（首次加载 10–60 s）");
    client
        .init(
            &paths.llm,
            &paths.audio,
            &paths.tts,
            &paths.projector,
            &paths.token2wav_dir,
            ngl,
            nctx,
            ref_audio.as_deref(),
            bin_dir.as_deref(),
            assistant_prompt.as_deref(),
        )
        .await?;

    client.prefill(&call_id, &pcm16k).await?;
    let out = client.decode(&call_id).await?;
    tracing::info!("文本: {}", out.text);
    tracing::info!(
        "音频: {} 字节 PCM16 LE 8 kHz（{} 个 SSE 事件）",
        out.pcm16le_8k.len(),
        out.events
    );

    if out.pcm16le_8k.is_empty() {
        bail!("引擎没有返回音频：检查 tts-F16 / projector / token2wav 是否加载成功（加 --dump-http 看原始事件）");
    }
    std::fs::write(&output, wav_from_pcm16le_8k(&out.pcm16le_8k)?)?;
    println!("reply -> {}", output.display());
    Ok(())
}

fn wav_from_pcm16le_8k(pcm: &[u8]) -> Result<Vec<u8>> {
    audio::f32_to_wav(&audio::pcm16le_to_f32(pcm), audio::NSBC_RATE)
}

// ---------------------------------------------------------------------------
// serve
// ---------------------------------------------------------------------------

#[derive(Clone)]
struct AppState {
    client: omni::OmniClient,
    root: PathBuf,
}

#[derive(Deserialize)]
struct TurnReq {
    #[serde(default = "default_call_id")]
    call_id: String,
    /// PCM16 LE 8 kHz 单声道，base64（NSBC ai-get-rx 的原样输出）
    pcm16_b64: String,
}

fn default_call_id() -> String {
    "adhoc".into()
}

#[derive(Serialize)]
struct TurnResp {
    text: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pcm16_b64: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    error: Option<String>,
}

#[allow(clippy::too_many_arguments)]
async fn async_main_serve(
    root: PathBuf,
    engine: String,
    listen: String,
    ref_audio: Option<PathBuf>,
    ngl: i32,
    nctx: u32,
    spawn_engine: Option<PathBuf>,
    bin_dir: Option<PathBuf>,
    assistant_prompt: Option<String>,
    dump_http: bool,
) -> Result<()> {
    let rep = models::check(&root);
    if !rep.all_ok() {
        for r in rep.rows.iter().filter(|r| !r.ok) {
            tracing::error!("{} {}: {}", r.label, r.path.display(), r.note);
        }
        bail!("模型自检未通过");
    }
    let paths = models::EnginePaths::from_root(&root)?;
    let client = omni::OmniClient::new(&engine, dump_http);

    // 托管引擎子进程（Windows 下 llama-omni-server.exe 需要 cudart/CUDA 已就位）
    // Child 的 Drop 只 detach、不 kill，所以退出时要显式回收，否则引擎会残留占显存
    //
    // 跨平台降级：config.ini 里的 spawn 可能是另一平台的路径（如在 Linux 保留了
    // Windows 的 llama-server.exe），此时不报错退出，改为连接外部已启动的引擎。
    let spawn_engine = match &spawn_engine {
        Some(exe) if exe.is_file() => Some(exe.clone()),
        Some(exe) => {
            tracing::warn!(
                "spawn 指向的引擎不存在（{}），改为连接外部引擎 {}",
                exe.display(),
                engine
            );
            None
        }
        None => None,
    };
    let engine_child: Option<std::process::Child> = if let Some(exe) = &spawn_engine {
        let url: reqwest::Url = engine.parse().context("--engine 不是合法 URL")?;
        let port = url.port().unwrap_or(19080);
        let host = url.host_str().unwrap_or("127.0.0.1").to_string();
        tracing::info!(
            "拉起引擎: {} -m ... -c {} -ngl {}",
            exe.display(),
            nctx,
            ngl
        );
        // 参数与 llama.cpp-omni README 的启动示例保持一致（长选项名）
        // --parallel 2 + --cache-ram 4096：给 LLM decode + TTS 各一个 slot，KV cache 足够跑完
        let child = std::process::Command::new(exe)
            .arg("--model")
            .arg(&paths.llm)
            .arg("--ctx-size")
            .arg(nctx.to_string())
            .arg("--n-gpu-layers")
            .arg(ngl.to_string())
            .arg("--host")
            .arg(&host)
            .arg("--port")
            .arg(port.to_string())
            .arg("--parallel")
            .arg("2")
            .arg("--cache-ram")
            .arg("4096")
            .spawn()
            .with_context(|| format!("启动失败: {}", exe.display()))?;
        wait_health(&client, Duration::from_secs(120)).await?;
        Some(child)
    } else {
        // 引擎由外部启动：先探活，失败要给出可操作的提示，
        // 而不是让 omni_init 抛一句 "tcp connect error / os error 10061"
        ensure_engine(&client, &engine).await?;
        None
    };

    // omni_init 只做一次，之后各通话复用同一引擎
    tracing::info!("omni_init ...");
    client
        .init(
            &paths.llm,
            &paths.audio,
            &paths.tts,
            &paths.projector,
            &paths.token2wav_dir,
            ngl,
            nctx,
            ref_audio.as_deref(),
            bin_dir.as_deref(),
            assistant_prompt.as_deref(),
        )
        .await?;
    tracing::info!("引擎就绪");

    // ★ 预热 T2W：引擎刚启动时首轮 decode 的 vocoder 冷启动，
    // tts_wav 目录迟迟不出现（实测干等 30s 才失败，导致第一通电话
    // "45 秒才听到声音"）。这里在开始监听前先跑一轮静音推理把 vocoder
    // 拉起来；超时/失败都不影响启动，只是退化成首轮无音频。
    warmup_t2w(&client).await;

    let st = AppState {
        client,
        root: root.clone(),
    };
    let app = Router::new()
        .route("/health", get(handler_health))
        .route("/v1/turn", post(handler_turn))
        .route("/v1/say", post(handler_say))
        .route("/v1/session/close", post(handler_session_close))
        .with_state(st);

    let addr: SocketAddr = listen.parse().context("--listen 不是合法地址")?;
    tracing::info!("监听 http://{addr}");
    let listener = tokio::net::TcpListener::bind(addr).await?;
    let serve_res = axum::serve(listener, app).await;
    if let Some(mut child) = engine_child {
        tracing::info!("停止引擎子进程 pid={}", child.id());
        let _ = child.kill();
        let _ = child.wait();
    }
    serve_res?;
    Ok(())
}

/// 启动期预热 T2W vocoder。
///
/// 引擎首次 decode 时 vocoder 尚未就绪，tts_wav 目录不出现；桥侧只会等 8s
/// 就放弃音频。预热先跑一轮 1s 静音，把首次初始化代价（实测 30s 量级）
/// 挪到启动阶段，真实来电即可正常出声。
/// 整体 90s 上限；失败只告警，不影响 serve 启动。
async fn warmup_t2w(client: &omni::OmniClient) {
    const WARM_ID: &str = "__warmup__";
    tracing::info!("T2W 预热开始（首次可能 30s 量级）");
    let t0 = std::time::Instant::now();
    // 1s 静音 PCM16 LE 8kHz
    let silence = vec![0u8; 16000];
    let fut = async {
        let f32_16k = audio::pcm16le_8k_to_f32_16k(&silence);
        client.prefill(WARM_ID, &f32_16k).await?;
        client.decode(WARM_ID).await
    };
    match tokio::time::timeout(Duration::from_secs(90), fut).await {
        Ok(Ok(out)) => tracing::info!(
            "T2W 预热完成：{}ms，text {} chars，audio {} bytes",
            t0.elapsed().as_millis(),
            out.text.chars().count(),
            out.pcm16le_8k.len()
        ),
        Ok(Err(e)) => tracing::warn!("T2W 预热失败（不影响启动）: {e}"),
        Err(_) => tracing::warn!("T2W 预热超时 90s（不影响启动）"),
    }
    // 清掉预热产物，避免污染 round 编号
    let _ = std::fs::remove_dir_all(
        std::env::current_dir()
            .unwrap_or_else(|_| std::path::PathBuf::from("."))
            .join("tools").join("omni").join("output").join("round_000"),
    );
}

/// POST /v1/say — 按指定文字生成语音（纯文本 TTS）。
/// 引擎没有独立的 TTS 接口，这里用「1s 静音 + prefill.text 指令」让模型说出该句。
/// 请求体：{"text": "您好，请问有什么可以帮您"}
async fn handler_say(State(st): State<AppState>, Json(req): Json<SayReq>) -> Json<SayResp> {
    const SAY_ID: &str = "__say__";
    // 复位该 id 的轮次计数，保证从 round_000 开始
    let _ = st.client.close_session(SAY_ID).await;
    let silence = vec![0.0f32; 16_000]; // 1s @ 16kHz f32
    // 直接把触发语作为 user 文本传给模型。不要加"请原样说出"这类指令前缀——
    // 实测会破坏 assistant_prompt 的对话规则，导致模型回"谢谢关心"等无关内容。
    let text = req.text.clone();
    let fut = async {
        st.client.prefill_ext(SAY_ID, &silence, Some(&text)).await?;
        st.client.decode(SAY_ID).await
    };
    match tokio::time::timeout(Duration::from_secs(120), fut).await {
        Ok(Ok(out)) => Json(SayResp {
            text: out.text.clone(),
            pcm16_b64: Some(base64::Engine::encode(
                &base64::engine::general_purpose::STANDARD,
                &out.pcm16le_8k,
            )),
            error: None,
        }),
        Ok(Err(e)) => Json(SayResp { text: String::new(), pcm16_b64: None, error: Some(e.to_string()) }),
        Err(_) => Json(SayResp { text: String::new(), pcm16_b64: None, error: Some("say 超时 120s".into()) }),
    }
}

#[derive(Deserialize)]
struct SayReq {
    text: String,
}

#[derive(Serialize)]
struct SayResp {
    text: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pcm16_b64: Option<String>,
    #[serde(skip_serializing_if = "Option::is_none")]
    error: Option<String>,
}

async fn wait_health(client: &omni::OmniClient, timeout: Duration) -> Result<()> {    let deadline = std::time::Instant::now() + timeout;
    loop {
        if client.health().await.is_ok() {
            tracing::info!("引擎 /health 可达");
            return Ok(());
        }
        if std::time::Instant::now() > deadline {
            bail!("引擎在 {:?} 内没有起来", timeout);
        }
        tokio::time::sleep(Duration::from_millis(800)).await;
    }
}

/// 探活引擎；失败直接给出三种接法，避免用户对着 reqwest 的原始连接错误猜。
///
/// 先等 5 s 再报错：引擎刚拉起时 `/health` 会返回 503（模型加载中），
/// 这里既覆盖「还没启动」（连接被拒）也覆盖「正在加载」。
async fn ensure_engine(client: &omni::OmniClient, engine: &str) -> Result<()> {
    if let Err(e) = wait_health(client, Duration::from_secs(5)).await {
        bail!(
            "连不上推理引擎 {engine}: {e}\n\
             本桥只做 8k/16k/24k 音频换算与 HTTP 编排，不包含 GGUF 推理。三种接法：\n\
             1) 另开终端启动引擎：\n     llama-omni-server.exe -m <MiniCPM-o-4_5-Q4_K_M.gguf> --host 127.0.0.1 --port 19080\n\
             2) 让本进程托管：--spawn-engine <llama-omni-server.exe 路径>\n\
             3) 引擎在别的机器/端口：--engine http://<host>:<port>"
        );
    }
    Ok(())
}

async fn handler_health(State(st): State<AppState>) -> Json<serde_json::Value> {
    let engine = st.client.health().await;
    let models_ok = models::check(&st.root).all_ok();
    Json(serde_json::json!({
        "models_ok": models_ok,
        "engine": match &engine { Ok(v) => v.clone(), Err(e) => serde_json::json!({"error": e.to_string()}) },
    }))
}

async fn handler_turn(State(st): State<AppState>, Json(req): Json<TurnReq>) -> Json<TurnResp> {
    // base64 解码 + 8k→16k 是纯 CPU，放 blocking 线程，别占 runtime worker
    let pcm =
        match base64::Engine::decode(&base64::engine::general_purpose::STANDARD, &req.pcm16_b64) {
            Ok(v) => v,
            Err(e) => {
                return Json(TurnResp {
                    text: String::new(),
                    pcm16_b64: None,
                    error: Some(format!("pcm16_b64 不是合法 base64: {e}")),
                })
            }
        };
    if pcm.len() < 1600 {
        return Json(TurnResp {
            text: String::new(),
            pcm16_b64: None,
            error: Some(format!("音频过短（{} 字节，至少 100 ms）", pcm.len())),
        });
    }
    let f32_16k =
        match tokio::task::spawn_blocking(move || audio::pcm16le_8k_to_f32_16k(&pcm)).await {
            Ok(v) => v,
            Err(e) => {
                return Json(TurnResp {
                    text: String::new(),
                    pcm16_b64: None,
                    error: Some(format!("音频换算任务失败: {e}")),
                })
            }
        };

    if let Err(e) = st.client.prefill(&req.call_id, &f32_16k).await {
        return Json(TurnResp {
            text: String::new(),
            pcm16_b64: None,
            error: Some(format!("prefill: {e}")),
        });
    }
    match st.client.decode(&req.call_id).await {
        Ok(o) => Json(TurnResp {
            text: o.text,
            pcm16_b64: if o.pcm16le_8k.is_empty() {
                None
            } else {
                Some(base64::Engine::encode(
                    &base64::engine::general_purpose::STANDARD,
                    &o.pcm16le_8k,
                ))
            },
            error: None,
        }),
        Err(e) => Json(TurnResp {
            text: String::new(),
            pcm16_b64: None,
            error: Some(format!("decode: {e}")),
        }),
    }
}

/// POST /v1/session/close — 挂机时调用，清理引擎侧 session 的 KV cache / 多轮上下文。
/// 请求体：{"call_id": "xxx"}
/// 转发到引擎 DELETE /sessions/:session_id/close，失败只告警不阻断（引擎可能不支持）。
async fn handler_session_close(State(st): State<AppState>, Json(req): Json<CloseSessionReq>) -> Json<CloseSessionResp> {
    match st.client.close_session(&req.call_id).await {
        Ok(()) => Json(CloseSessionResp { ok: true, error: None }),
        Err(e) => Json(CloseSessionResp { ok: false, error: Some(e.to_string()) }),
    }
}

#[derive(Deserialize)]
struct CloseSessionReq {
    call_id: String,
}

#[derive(Serialize)]
struct CloseSessionResp {
    ok: bool,
    #[serde(skip_serializing_if = "Option::is_none")]
    error: Option<String>,
}
