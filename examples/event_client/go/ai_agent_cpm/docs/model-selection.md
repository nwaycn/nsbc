# 模型选型：MiniCPM-o 4.5

> 版本：v1.0  |  日期：2026-12-18  |  硬件基线：16 线程 / 16 GB RAM / RTX 2060 6 GB

## 1. 结论

**选 `OpenBMB/MiniCPM-o-4_5`（9.37B，Apache-2.0）。**

在 NSBC「语音流进 → 模型理解 → 语音流出」这个需求下，它是当前机器上**唯一能落地且许可证可商用**的一体化模型：

1. 官方 GGUF + Ollama 可直接跑，无需 GPU 也能验证功能；
2. 单次推理完成 ASR → LLM → TTS，少两次网络往返，少两个需要运维的服务；
3. Apache-2.0，商用无授权风险；
4. 现有代码 [providers.go](../providers.go) 已按它的输入输出格式实现完毕，换模型等于重写接入层。

## 2. 候选对比

数据取自 ModelScope「统一多模态」榜单（下载量 / 点赞为 2026-12 快照）。

| 模型 | 参数 | 语音输出 | Ollama/GGUF | 许可 | 下载量 | 在 RTX 2060 6 GB 上 |
|---|---|---|---|---|---|---|
| **MiniCPM-o 4_5** | 9.37B | 有（CosyVoice2） | **有** | Apache-2.0 | 311.3k | **可跑（部分 offload，2–3 s）** |
| Qwen2.5-Omni-7B | 10.73B | 有 | 无 | 未标注 | 2.2m | 不可行（BF16 约 21 GB，6 GB 显存放不下） |
| Qwen3-Omni-30B-A3B | 35.26B | 有 | 无 | other | 268.2k | 不可行（int4 也要 20 GB+） |
| Step-Audio-2-mini | 8.32B | 有 | 无 | Apache-2.0 | 26.5k | 需自建 ONNX 推理服务，接入成本高于收益 |
| LFM3-Omni-2B | 2.17B | 有 | 有（GGUF） | lfm1.0 | — | 能跑，但中文识别与回复质量达不到客服级 |
| gemma-4 E4B / E2B | 8.0B / 5.12B | **无** | 有 | Apache-2.0 | 67.4k / 68.4k | 不满足「生成语音流回复」 |
| EdgeIn-Omni-2B | 2.60B | 有 | 有 | — | 758 | 发布仅 2 天，无可信评测，不用于商用 |
| inclusionAI/Realtime-Venus | 18.74B | 有 | 无 | Apache-2.0 | 1.1k | 体积超限，生态未验证 |
| Sage-Interaction | 9.37B | 有 | 无（ONNX） | Apache-2.0 | 310 | 带 `minicpmo` 标签，疑似 MiniCPM-o 衍生，**列为观察项** |

## 3. 逐个否决理由

### Qwen2.5-Omni-7B — 质量最高但硬件不够

- 中文 ASR 对带口音普通话比 Whisper-medium 稳，TTS 自然度也更好，下载量 2.2m 说明生态最成熟。
- 但它没有官方 GGUF，只能 BF16 权重 + vLLM/Transformers 部署，**最低 16 GB 显存**；本机 6 GB 直接判死。
- 另外需要额外维护一个 Python 推理服务，音频协议从 Ollama `/api/chat` 换成自定义 HTTP/WebSocket，接入成本翻倍。
- **结论：留作升级路线，不是当前实现目标。**

### Qwen3-Omni-30B-A3B — 质量最强但重量级

- MoE 3B 激活，速度在 GPU 上很好，但权重与 KV 至少 20 GB（int4），本机装不下。
- 与 Qwen2.5-Omni 并入同一升级档：**显卡 ≥ 24 GB 时再考虑**。

### Step-Audio-2-mini — 语音对话专用，但工程化成本高

- 端到端语音对话模型，中文表现好；但发布方只给 ONNX/Transformers，没有 GGUF/Ollama 通道。
- 接入需要自建 Triton/ONNX Runtime 服务，收益（相对 MiniCPM-o）不足以覆盖多出来的运维面。

### LFM3-Omni-2B — 唯一纯 CPU 友好，但质量不够

- 2.17B、1.73B GGUF，CPU 上也能接近实时。
- 中文长句识别与客服话术的稳定性明显弱于 9B 级模型，只适合做唤醒词、原型验证或降级兜底。

### gemma-4 E4B / E2B — 直接排除

- 属于「统一多模态」，音频只做**输入**，不产出语音，无法满足「生成语音流回复」。

### EdgeIn-Omni-2B / Realtime-Venus / Sage-Interaction — 不成熟

- 三者分别存在「发布过新」「体积过大」「无 GGUF 且无公开评测」的硬伤。
- Sage-Interaction 参数规模（9.37B）与 MiniCPM-o 完全一致且带 `minicpmo` 标签，大概率是衍生项目，值得每季度回看一次，但不作为首发选择。

## 4. 选 MiniCPM-o 4.5 的工程理由

| 维度 | 说明 |
|---|---|
| 单次推理 | `message.content`（文本）+ `message.audio`（TTS）一次返回，无中间态 |
| 输入 | 16 kHz float32 raw（base64）+ `sample_rate`，与 NSBC 8 kHz PCM16 仅差一次整数倍上采样 |
| 输出 | 16 kHz float32/WAV，Go 侧降采样到 8 kHz 后交 C 侧编码 |
| 全双工 | 原生支持边听边说，与 `ai-vad-state` + RMS 阈值的 barge-in 设计对齐 |
| 显存 | Q4_K_M 约 5.03 GB，可分层 offload，6 GB 卡也能跑 |
| 许可 | Apache-2.0，可闭源分发 |

## 5. 已知局限（必须在产品层面接受）

1. **6 GB 显存跑不满**：Q4_K_M 5.03 GB + mmproj（音频/视觉编码器）+ KV 仍会溢出，只能部分层上卡，延迟 2–3 s。要做 <1 s 的实时对话，需 12 GB 以上显卡。
2. **TTS 可能缺失**：部分量化/版本只返回文本、不返回 `message.audio`。已实现兜底：整轮没有音频时走 `--tts-addr` 指定的 NWAY TTS；未配置该参数则只打日志、不播放。
3. **多轮上下文是近似实现**：模型内部做 ASR、不返回用户转写，所以历史里的 user 轮只能保留原始音频（默认最近 2 轮、每轮最长 6 秒），assistant 轮保留文本。超出上限的轮次会被丢弃，长对话仍会丢早期信息。
4. **ASR 上限**：Whisper-medium 对强方言、专业术语、远场噪声的识别不如专用 ASR 服务。
5. **LLM 上限**：内置 Qwen3-8B，复杂推理、工具调用、长文档问答能力有限。

## 6. 硬件分档建议

| 可用硬件 | 建议 |
|---|---|
| 仅 CPU（当前 16 GB / 16 线程） | 用 MiniCPM-o 验证链路；正式对外建议改走 `ai_agent` 级联（NASR + 小 LLM + NWAYTTS） |
| **RTX 2060 6 GB（本机）** | MiniCPM-o Q4_K_M + `num_gpu` 12–20 部分 offload，功能可用、延迟 2–3 s |
| 12–16 GB 显存 | MiniCPM-o Q4/Q8 全量上卡，<1 s；或切 Qwen2.5-Omni-7B（体验更好） |
| ≥24 GB 显存 | Qwen2.5-Omni-7B（首选）或 Qwen3-Omni-30B-A3B（质量最强） |

## 7. 升级路线（不在本轮范围）

1. 加 12 GB+ 显卡 → MiniCPM-o 全量 offload，先拿到 <1 s 基线。
2. 补齐会话持久化与话术知识库（参考 `ai_agent/internal/session`、`internal/rag`），当前多轮历史只存在单通进程内存里。
3. 若中文识别/音色成为瓶颈 → 引入 Qwen2.5-Omni-7B（vLLM），保留 Ollama 通道做降级。
4. 复核 Sage-Interaction、EdgeIn-Omni 等新模型的公开评测，再决定是否替换。
