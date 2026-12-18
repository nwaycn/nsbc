# ai_agent_cpm 文档

> 版本：v1.0  |  日期：2026-12-18

`ai_agent_cpm` 是 NSBC 的**一体化语音问答 Agent**：NSBC 把通话音频流（PCM16 LE 8kHz）交给 Ollama 上的 `MiniCPM-o 4.5`，模型在一次推理内完成
**ASR（Whisper-medium）→ 语义理解（Qwen3-8B）→ TTS（CosyVoice2）**，直接把文字决策和语音流回吐给 NSBC 播放。

## 文档索引

| 文档 | 内容 |
|---|---|
| [model-selection.md](model-selection.md) | 模型选型：为什么是 MiniCPM-o 4.5，其余候选为什么落选，升级路线 |
| [debian12-deploy.md](debian12-deploy.md) | Debian 12 部署全流程：NVIDIA 驱动、Ollama、模型下载、GGUF 封装、离线打包、systemd、RTX 2060 调优 |
| [../main.go](../main.go) | daemon 入口、SSE 事件循环、handleCall 主循环、WS/HTTP 传输 |
| [../providers.go](../providers.go) | `ChatAudioStream` 流式调用 + 音频解码 + 历史拼装 |
| [../history.go](../history.go) | 多轮上下文（上限裁剪） |
| [../player.go](../player.go) | 下行播放器（绝对时钟节奏、打断、静音恢复） |
| [../tts.go](../tts.go) | NWAY TTS 兜底客户端 |

## 硬件基线（当前部署机）

| 项目 | 配置 | 对方案的影响 |
|---|---|---|
| CPU | 16 线程（需支持 AVX2） | `num_thread=12`，留 4 线程给 nsbcd / nsbc-web / RTP |
| 内存 | 16 GB | 模型部分 offload 到 CPU 时 RSS 约 8–12 GB，必须配 8 GB swap |
| GPU | **NVIDIA RTX 2060，6 GB 显存** | 5.03 GB 的 Q4_K_M 无法整模驻留显存（还要叠加 mmproj + KV），只能**部分层 offload** |
| 架构 | Turing sm_75，仅 FP16，**不支持 BF16** | 只能用 GGUF 量化（Q4/Q8），不能直接跑 BF16 原版权重 |
| 系统 | Debian 12 (bookworm) amd64 | 驱动走 Debian non-free 或 NVIDIA CUDA 仓库 |

**结论：这台机器可以跑通，但不是实时级。** 预期延迟：

| 模式 | 每轮耗时 | 说明 |
|---|---|---|
| 纯 CPU | 3–5 s | 现有实测值，用于功能验证 |
| RTX 2060 部分 offload（40%–60% 层上卡） | 2–3 s | 显存 6 GB 的上限 |
| ≥12 GB 显卡全量 offload | < 1 s | 生产级实时对话的硬件门槛 |

## 30 秒快速路径

```bash
# 0) 编译（Go agent + Rust 桥一起出）
cd examples/event_client/go/ai_agent_cpm
make                # = make all：先 go build，再 cargo build --release
make models-check   # 可选：核对 MiniCPM/Models 下 9 个 GGUF

# 1) 驱动 + GPU 可见
nvidia-smi

# 2) Ollama（或改用 Rust 桥，见下）
curl -fsSL https://ollama.com/install.sh | sh

# 3) 模型（二选一：在线拉取 / 本地 GGUF 封装，见 debian12-deploy.md）
ollama pull openbmb/minicpm-o4.5

# 4) 验证推理
ollama run openbmb/minicpm-o4.5 "你好，请用一句话介绍你自己"

# 5) 启动 Agent
go run . --api-base https://127.0.0.1:443 --api-token <ext_key_admin> \
    --ollama-model openbmb/minicpm-o4.5 --transfer-dest 1001
```

> `go run .` 而不是 `go run main.go`：本包有 5 个 .go 文件，只编 main.go 会报未定义符号。
>
> 运行参数默认从本目录 `config.ini` 读（`-config` 可改路径），优先级：命令行参数 > config.ini > 内置默认值。
> 桥侧配置在 `MiniCPM/config.ini`（模型目录、引擎地址、ngl/nctx、监听端口、是否托管引擎）。
>
> 走 Rust 桥（llama.cpp-omni，Ollama 不支持的音频模块）时换成：
>
> ```bash
> make run-bridge     # 终端 1：minicpm-omni-bridge serve → 127.0.0.1:11435
> ./ai_agent_cpm --api-base https://127.0.0.1:443 --api-token <ext_key_admin> \
>     --bridge-endpoint http://127.0.0.1:11435 --transfer-dest 1001
> ```


## 与 ai_agent（三组件版）的关系

| 维度 | ai_agent | **ai_agent_cpm（本文档）** |
|---|---|---|
| 链路 | ASR → LLM → TTS 三次调用 | 单模型单次推理 |
| 依赖服务 | NASR + Ollama + NWAYTTS | 只需 Ollama + 一个 GGUF |
| 音频格式 | 多次转码 | PCM16 8k → float32 16k 直接入模 |
| 可替换性 | 三段可分别换供应商 | 模型整体替换 |

`ai_agent` 的 ASR/LLM/TTS Provider 抽象仍保留，用于在 MiniCPM-o 不返回 `message.audio` 时做 TTS 兜底（见 model-selection.md「已知局限」）。

## 已实现能力（v1.1）

| 能力 | 实现 | 关键参数 |
|---|---|---|
| 多轮上下文 | `history.go`：user 轮保留原始音频、assistant 轮保留文本，硬上限裁剪 | `--history-turns` `--history-audio-turns` `--history-audio-sec` |
| 流式出包 | `ChatAudioStream` 按 NDJSON 增量解析，音频边到边入播放队列 | 默认开启（`stream=true`） |
| 连续播放 | `player.go`：绝对时钟控节奏，多块之间无累积漂移 | — |
| 打断 | 播放器每 5 帧（200ms）查一次 `ai-vad-state`，SPEECH 且超阈值即停播，并静音到用户说完 | `--vad-barge-in` `--barge-in-rms` |
| TTS 兜底 | 模型整轮没给音频时，走 NWAY TTS 合成后播放 | `--tts-addr 127.0.0.1:8090` |
| 历史音频降级 | 带历史音频被拒且无任何输出时，自动去音频重试一次 | 自动 |

## 音频契约（不要改错）

```
NSBC 内核 ──PCM16 LE 8kHz──▶ ai_agent_cpm ──float32 16kHz base64──▶ Ollama
NSBC 内核 ◀─PCM16 LE 8kHz── audioPlayer   ◀─float32/WAV 16kHz────── Ollama
```

- 入口：`ai-get-rx` / WebSocket `/ws/ai-media/{call_id}`，格式固定 PCM16 LE 8kHz mono。
- 出口：`ai-send-tx <call_id> 1 <base64>`，`format=1` 表示 PCM16，C 侧自行编码到对端 codec（PCMA/PCMU）。
- 40 ms 一帧（640 B）推送，由 `audioPlayer` 控节奏，禁止整段直塞。
