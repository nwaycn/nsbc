# Debian 12 部署 MiniCPM-o 4.5（RTX 2060 / 16 GB RAM）

> 版本：v1.0  |  日期：2026-12-18
> 目标机器：Debian 12 (bookworm) amd64，16 线程，16 GB 内存，NVIDIA RTX 2060 6 GB

本文覆盖：系统准备 → NVIDIA 驱动 → Ollama → 模型下载（ModelScope）→ GGUF 封装 → 冒烟验证 → 离线打包 → 服务化 → 6 GB 显存调优 → 排障。

---

## 0. 前置检查

```bash
uname -a                      # 6.1.x-amd64
lscpu | grep -E 'Model name|^CPU\(s\)|Flags' | head -3   # 需含 avx2 / f16c
free -h                       # 16 GiB
lspci | grep -i nvidia        # 应出现 GA106 [GeForce RTX 2060]
df -h /data                   # 模型与 blob 至少预留 30 GB
```

RTX 2060 关键参数：6 GB GDDR6、Turing sm_75、支持 FP16、**不支持 BF16**。这决定了只能走 GGUF 量化 + 部分层 offload。

---

## 1. 系统准备

### 1.1 基础包

```bash
sudo apt update
sudo apt install -y build-essential dkms linux-headers-$(uname -r) \
    curl ca-certificates git jq pciutils aria2 ffmpeg \
    python3 python3-venv python3-pip
```

### 1.2 打开 non-free 仓库

Debian 12 的 `/etc/apt/sources.list` 默认只带 `main non-free-firmware`，需要补 `contrib non-free`：

```bash
sudo sed -i 's/main non-free-firmware/main contrib non-free non-free-firmware/g' /etc/apt/sources.list
grep -n '^deb ' /etc/apt/sources.list
sudo apt update
```

> 若使用 deb822 格式（`/etc/apt/sources.list.d/debian.sources`），把 `Components:` 行改成
> `Components: main contrib non-free non-free-firmware`。

### 1.3 swap（16 GB 内存必配）

```bash
sudo fallocate -l 8G /swapfile
sudo chmod 600 /swapfile
sudo mkswap /swapfile
sudo swapon /swapfile
echo '/swapfile none swap sw 0 0' | sudo tee -a /etc/fstab
echo 'vm.swappiness=10' | sudo tee /etc/sysctl.d/99-ollama.conf
sudo sysctl -p /etc/sysctl.d/99-ollama.conf
```

---

## 2. NVIDIA 驱动

### 方案 A：Debian 官方仓库（推荐，版本 535.x）

```bash
sudo apt install -y nvidia-driver firmware-misc-nonfree
sudo reboot
```

### 方案 B：NVIDIA CUDA 仓库（需要更新驱动时）

```bash
wget https://developer.download.nvidia.com/compute/cuda/repos/debian12/x86_64/cuda-keyring_1.1-1_all.deb
sudo dpkg -i cuda-keyring_1.1-1_all.deb
sudo apt update
sudo apt install -y cuda-drivers
sudo reboot
```

### 验证

```bash
nvidia-smi
```

期望输出包含：

```
NVIDIA-SMI 5xx.xx    Driver Version: 5xx.xx    CUDA Version: 12.x
GPU  Name                 Persistence-M | Bus-Id        Disp.A | Volatile Uncorr. ECC
  0  NVIDIA GeForce RTX 2060    Off | 00000000:01:00.0 Off |                  N/A
    0MiB / 6144MiB
```

驱动必须 **≥ 525**（CUDA 12 的最低要求），建议 535 及以上。

---

## 3. Ollama 安装与系统级配置

### 3.1 安装

```bash
curl -fsSL https://ollama.com/install.sh | sh
systemctl status ollama --no-pager
```

安装脚本会创建 `ollama` 系统用户与 `ollama.service`，默认监听 `127.0.0.1:11434`。

### 3.2 目录与权限

```bash
sudo mkdir -p /var/lib/ollama/models
sudo chown -R ollama:ollama /var/lib/ollama
sudo usermod -aG video,render ollama
```

### 3.3 systemd drop-in

```bash
sudo mkdir -p /etc/systemd/system/ollama.service.d
sudo tee /etc/systemd/system/ollama.service.d/10-nsbc.conf >/dev/null <<'EOF'
[Service]
Environment="OLLAMA_HOST=127.0.0.1:11434"
Environment="OLLAMA_MODELS=/var/lib/ollama/models"
Environment="OLLAMA_KEEP_ALIVE=-1"
Environment="OLLAMA_NUM_PARALLEL=1"
Environment="OLLAMA_MAX_LOADED_MODELS=1"
Environment="OLLAMA_FLASH_ATTENTION=1"
Environment="OLLAMA_KV_CACHE_TYPE=q8_0"
EOF
sudo systemctl daemon-reload
sudo systemctl restart ollama
journalctl -u ollama -n 50 --no-pager
```

参数说明：

| 变量 | 作用 | 本机取值理由 |
|---|---|---|
| `OLLAMA_HOST` | 监听地址 | 只给本机 Agent 用，不对外暴露 |
| `OLLAMA_MODELS` | 模型/blob 目录 | 放 `/var/lib`，便于整目录打包迁移 |
| `OLLAMA_KEEP_ALIVE=-1` | 常驻不卸载 | 避免每次通话 30–60 s 冷加载 |
| `OLLAMA_NUM_PARALLEL=1` | 单并发 | 16 GB 内存 + 6 GB 显存只能串行 |
| `OLLAMA_MAX_LOADED_MODELS=1` | 只留一个模型 | 防止两份权重同时占内存 |
| `OLLAMA_FLASH_ATTENTION=1` | 降 KV 显存 | Turing 支持；若启动报不支持就去掉 |
| `OLLAMA_KV_CACHE_TYPE=q8_0` | KV 量化 | 6 GB 显存下省 30%–50% KV |

---

## 4. 获取模型

两条路线，按现场网络条件选一条。

### 4.1 路线 A：在线拉取（最省事）

```bash
ollama pull openbmb/minicpm-o4.5
ollama list
```

### 4.2 路线 B：从 ModelScope 下载 GGUF 再封装（推荐，可离线分发）

整个 GGUF 仓库含多档量化、总量约 70 GB，**只下需要的两个文件**：

```bash
sudo python3 -m venv /opt/modelscope
sudo /opt/modelscope/bin/pip install -U modelscope

sudo mkdir -p /data/models/minicpm-o4.5
sudo /opt/modelscope/bin/modelscope download \
    --model OpenBMB/MiniCPM-o-4_5-gguf \
    --include "MiniCPM-o-4_5-Q4_K_M.gguf" "mmproj*" \
    --local_dir /data/models/minicpm-o4.5
```

> `--include` 支持 glob。6 GB 显存优先 Q4 系列；OOM 时按 `Q4_K_S`（4.80 GB）→ `Q4_0`（4.77 GB）退让；确认显存有余量再上 `Q5_K_M`（5.85 GB）。
> 也可用 `git lfs clone https://www.modelscope.cn/OpenBMB/MiniCPM-o-4_5-gguf.git`，但会拉全量历史，不推荐。

校验并留档：

```bash
cd /data/models/minicpm-o4.5
ls -lh
sha256sum *.gguf | tee SHA256SUMS
```

目录应至少包含：

```
MiniCPM-o-4_5-Q4_K_M.gguf    # LLM + TTS 主权重，约 5.03 GB
mmproj-model-f16.gguf        # 音频/视觉编码器（ASR 必需）
```

**没有 mmproj 就没有 ASR**，模型只会对文本回复。

### 4.3 量化档位怎么选（RTX 2060 6 GB / 16 GB RAM）

| 文件 | 体积 | 结论 |
|---|---|---|
| Q4_0 | 4.77 GB | 最小，显存最宽松；4bit 纯传统量化，质量略低于同体积 K-quant |
| **Q4_K_M** | **5.03 GB** | **首选**：K-quant 混合量化，同体积下质量最好，5 GB 权重 + mmproj 仍可部分上卡 |
| Q4_K_S | 4.80 GB | Q4 系列的省显存退路，质量略逊 Q4_K_M |
| Q4_1 | 5.25 GB | 比 Q4_0 好一点，但已被 Q4_K_M 全面覆盖，不选 |
| Q5_* | 5.72–6.19 GB | 权重已接近整卡容量，叠加 mmproj+KV 必溢出，CPU 占比反而更高、更慢 |
| Q6_K | 6.72 GB | 6 GB 显存放不下，纯 CPU 推理太慢 |
| Q8_0 | 8.71 GB | 16 GB 内存能装下但几乎全走 CPU，单轮 >5 s，仅用于质量对照 |
| F16 | 16.38 GB | **禁止**：仅权重就超过 16 GB 物理内存，加载即 OOM/swap 抖动 |

一句话：**Q4_K_M 打底，OOM 再退 Q4_K_S → Q4_0；换 12 GB 以上显卡后再考虑 Q6_K/Q8_0。**

---

## 5. 封装成 Ollama 模型

### 5.1 Modelfile

```bash
cat > /data/models/minicpm-o4.5/Modelfile <<'EOF'
FROM /data/models/minicpm-o4.5/MiniCPM-o-4_5-Q4_K_M.gguf
FROM /data/models/minicpm-o4.5/mmproj-model-f16.gguf

PARAMETER num_gpu 16
PARAMETER num_thread 12
PARAMETER num_ctx 4096
PARAMETER num_batch 128
PARAMETER num_predict 256
PARAMETER temperature 0.7
PARAMETER repeat_penalty 1.05

SYSTEM """你是 NSBC 智能客服助手，名字叫小冰。请用中文简洁回答用户问题，保持对话自然。"""
EOF
```

### 5.2 创建与查看

```bash
ollama create minicpm-o4.5:q4 -f /data/models/minicpm-o4.5/Modelfile
ollama show minicpm-o4.5:q4 --modelfile
ollama list
```

`ollama show --modelfile` 必须能看到两行 `FROM`（主权重 + mmproj）以及你设置的 `PARAMETER`。

### 5.3 关于 TEMPLATE

GGUF 内通常已带对话模板，`ollama show --modelfile` 里能看到 `TEMPLATE`。**若模板缺失**（表现为 `ollama run` 输出乱码或空串），按官方仓库 README 的模板补进 Modelfile，不要自行猜测：

```
TEMPLATE """{{- if .System }}<|im_start|>system
{{ .System }}<|im_end|>
{{ end }}{{- range .Messages }}<|im_start|>{{ .Role }}
{{ .Content }}<|im_end|>
{{ end }}<|im_start|>assistant
"""
```

> 上面只是形态示例。MiniCPM-o 4.5 的准确模板以 `OpenBMB/MiniCPM-o-4_5-gguf` 仓库说明为准。

---

## 6. 冒烟验证

### 6.1 文本

```bash
curl -s http://127.0.0.1:11434/api/chat -d '{
  "model": "minicpm-o4.5:q4",
  "stream": false,
  "messages": [{"role": "user", "content": "你好，请用一句话介绍你自己"}]
}' | jq -r '.message.content'
```

### 6.2 音频（与 ai_agent_cpm 完全一致的格式）

准备一段 16 kHz 单声道 wav（任何 mp3 都能转）：

```bash
ffmpeg -i sample.mp3 -ar 16000 -ac 1 -c:a pcm_s16le /tmp/test16k.wav
```

发送脚本 `/tmp/audio_probe.py`：

```python
#!/usr/bin/env python3
"""按 ai_agent_cpm 的协议发一段 16k float32 音频，验证 ASR + TTS 是否都通。"""
import base64, json, struct, sys, urllib.request, wave

path = sys.argv[1]
with wave.open(path, "rb") as w:
    assert w.getnchannels() == 1, "必须单声道"
    assert w.getframerate() == 16000, "必须 16kHz"
    assert w.getsampwidth() == 2, "必须 16bit PCM"
    raw = w.readframes(w.getnframes())

# PCM16 → float32 raw（小端）
n = len(raw) // 2
pcm = struct.unpack("<%dh" % n, raw)
f32 = b"".join(struct.pack("<f", s / 32768.0) for s in pcm)

body = {
    "model": "minicpm-o4.5:q4",
    "stream": False,
    "messages": [{
        "role": "user",
        "content": [{
            "type": "audio",
            "audio": {"data": base64.b64encode(f32).decode(), "sample_rate": 16000},
        }],
    }],
}
req = urllib.request.Request(
    "http://127.0.0.1:11434/api/chat",
    data=json.dumps(body).encode(),
    headers={"Content-Type": "application/json"},
)
resp = json.load(urllib.request.urlopen(req, timeout=120))
msg = resp.get("message", {})
print("text :", msg.get("content"))
print("audio:", "yes" if msg.get("audio") else "NO（需补 TTS 兜底）")
print("audio_sample_rate:", (msg.get("audio") or {}).get("sample_rate"))
```

```bash
python3 /tmp/audio_probe.py /tmp/test16k.wav
```

判定标准：

- `text` 是通顺中文 → ASR + LLM 通；
- `audio: yes` → 原生 TTS 通；`NO` 说明当前量化/版本不返回语音，需走 NWAYTTS 兜底。

### 6.3 显存与分层

```bash
ollama ps
nvidia-smi --query-gpu=memory.used,memory.total,utilization.gpu --format=csv
```

`ollama ps` 的 `PROCESSOR` 列会显示 `100% GPU` 或 `xx%/yy% CPU/GPU`。6 GB 卡上出现百分比混合是**正常**的。

---

## 7. 离线打包与分发

### 7.1 方式一：GGUF + Modelfile（推荐）

体积最小、可控、目标机无需联网：

```bash
cd /data/models/minicpm-o4.5
tar czf minicpm-o4.5-offline.tar.gz *.gguf Modelfile SHA256SUMS
sha256sum minicpm-o4.5-offline.tar.gz
```

目标机：

```bash
sudo mkdir -p /data/models/minicpm-o4.5
sudo tar xzf minicpm-o4.5-offline.tar.gz -C /data/models/minicpm-o4.5
cd /data/models/minicpm-o4.5 && sha256sum -c SHA256SUMS
ollama create minicpm-o4.5:q4 -f Modelfile
ollama list
```

### 7.2 方式二：整块 blob 目录快照（已有 registry 拉取结果时）

```bash
sudo systemctl stop ollama
sudo tar czf /data/ollama-models-$(date +%F).tar.gz -C /var/lib/ollama/models .
sudo systemctl start ollama
```

目标机：

```bash
sudo systemctl stop ollama
sudo tar xzf ollama-models-YYYY-MM-DD.tar.gz -C /var/lib/ollama/models
sudo chown -R ollama:ollama /var/lib/ollama/models
sudo systemctl start ollama
ollama list
```

> 同架构（amd64）之间可直接搬；`manifest` 引用的是 blob 哈希，路径结构不能改。

---

## 8. ai_agent_cpm 服务化

### 8.1 编译（在构建机执行，产物拷到部署机）

```bash
cd examples/event_client/go/ai_agent_cpm
GOOS=linux GOARCH=amd64 CGO_ENABLED=0 go build -trimpath -ldflags "-s -w" -o ai_agent_cpm .
```

### 8.2 systemd 单元

```bash
sudo mkdir -p /opt/nsbc /var/log/ai_agent_cpm/records
sudo cp ai_agent_cpm /opt/nsbc/
sudo useradd -r -s /usr/sbin/nologin nsbc 2>/dev/null || true
sudo chown -R nsbc:nsbc /opt/nsbc /var/log/ai_agent_cpm
```

```ini
# /etc/systemd/system/ai_agent_cpm.service
[Unit]
Description=NSBC AI Agent CPM (MiniCPM-o 4.5)
After=network-online.target ollama.service
Wants=network-online.target

[Service]
Type=simple
User=nsbc
Group=nsbc
WorkingDirectory=/opt/nsbc
ExecStart=/opt/nsbc/ai_agent_cpm \
    --api-base https://127.0.0.1:443 \
    --api-token <ext_key_admin> \
    --transport auto \
    --ollama-endpoint http://127.0.0.1:11434 \
    --ollama-model minicpm-o4.5:q4 \
    --transfer-dest 1001 \
    --vad-barge-in \
    --barge-in-rms 800 \
    --history-turns 6 \
    --history-audio-turns 2 \
    --history-audio-sec 6 \
    --record-dir /var/log/ai_agent_cpm/records
Restart=on-failure
RestartSec=5
LimitNOFILE=65535
MemoryMax=2G

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now ai_agent_cpm
journalctl -u ai_agent_cpm -f
```

新增运行参数：

| 参数 | 默认 | 说明 |
|---|---|---|
| `--history-turns` | 6 | 多轮上下文总轮数（user+assistant），`0` 关闭历史 |
| `--history-audio-turns` | 2 | 保留原始音频的 user 轮数；`0` 等于关闭历史（模型拿不到用户原话），调大更聪明但更慢 |
| `--history-audio-sec` | 6 | 每轮历史音频最长秒数，超长按尾部截断 |
| `--tts-addr` | 空 | NWAY TTS 兜底地址；留空表示不做兜底（模型不给音频就不播） |

正常日志：

```
[daemon] ✅ SSE 已连接
[sse] ✅ CALL_ANSWERED call=xxx 13800001234→4001
[CPM] → POST http://127.0.0.1:11434/api/chat model=minicpm-o4.5:q4 messages=3
[CPM] ← text="..." action=say streamed_audio=16000 bytes elapsed=2.4s
[ai_agent_cpm] ChatAudio → text="..." action=say streamed_audio=16000 bytes
```

---

## 9. RTX 2060 6 GB 调优

### 9.1 显存预算

| 项 | 约占用 |
|---|---|
| 主权重 Q4_K_M | 5.03 GB |
| mmproj（音频编码器，F16） | 1–2 GB |
| KV cache（q8_0, ctx 4096） | 0.3–0.5 GB |
| 运行时缓冲 | 0.3 GB |

合计超过 6 GB → **必然溢出**，只能让一部分层上卡。目标是把显存控制在 5.5 GB 以内，避免 OOM。

### 9.2 参数调整

| 参数 | 起始 | 调整策略 |
|---|---|---|
| `num_gpu` | 16 | 每次 +4，直到 `nvidia-smi` 接近 5.5 GB；一旦 OOM 回退 2 |
| `num_ctx` | 4096 | 显存紧就降到 2048（客服单轮话术足够） |
| `num_batch` | 128 | OOM 时降到 64 |
| `num_thread` | 12 | 留 4 线程给 nsbcd / nsbc-web / RTP |
| `OLLAMA_KEEP_ALIVE` | -1 | 避免冷加载 |
| 量化 | Q4_K_M | 仍 OOM 换 Q4_K_S（4.80 GB）或 Q4_0（4.77 GB） |

改完重新封装：

```bash
ollama create minicpm-o4.5:q4 -f /data/models/minicpm-o4.5/Modelfile
sudo systemctl restart ollama
```

### 9.3 预期性能

| 配置 | 每轮延迟 |
|---|---|
| 纯 CPU（16 线程） | 3–5 s |
| num_gpu 12–20（本机建议） | 2–3 s |
| 12 GB+ 显存全量上卡 | <1 s |

**不要承诺实时对话**。2–3 s 只够"问一句、答一句"的慢节奏问答；如果业务要求自然插话/打断，先换显卡。

---

## 10. 排障

| 现象 | 原因 | 处理 |
|---|---|---|
| `nvidia-smi` 报 `No devices were found` | Secure Boot 阻止签名驱动 / nouveau 未禁用 | `mokutil --sb-state`；关闭 Secure Boot 或注册 DKMS 密钥；`lsmod \| grep nouveau` 应为空 |
| 驱动装了但 `dkms status` 无模块 | 内核头版本不匹配 | `sudo apt install linux-headers-$(uname -r) && sudo dkms autoinstall` |
| Ollama 日志 `no compatible GPUs found` | `libcuda` 不可见或权限不足 | `ldconfig -p \| grep libcuda`；确认 `ollama` 在 `video,render` 组；重启服务 |
| `CUDA error: out of memory` | `num_gpu` 过高 | 降 4 层重试；`num_ctx` 降到 2048 |
| `ollama create` 报找不到模型 | Modelfile 里是相对路径 | 用绝对路径，或先 `cd` 到 GGUF 目录 |
| 只有文字、没有 `audio` | Ollama 版本旧 / mmproj 未加载 / 该量化不带 TTS | 升级 Ollama；`ollama show --modelfile` 确认两行 `FROM`；换官方量化 |
| ASR 输出乱码或空 | 送入的不是 16 kHz float32（比如直接塞了 8 kHz PCM16） | 用第 6.2 节脚本自检；确认 Go 侧走 `Upsample8kTo16kFloat32` |
| 首次调用 30–60 s | 权重冷加载 | 正常；设置 `OLLAMA_KEEP_ALIVE=-1` 并预热：`ollama run minicpm-o4.5:q4 "hi"` |
| Agent 延迟 >5 s | 模型大量跑在 CPU / 机器同时跑别的重服务 | `ollama ps` 看 CPU 占比；提高 `num_gpu`；避免同机跑 PostgreSQL 等内存大户 |
| `ollama pull` 卡住 | 直连 registry 慢 | 走第 4.2 节 ModelScope 路线 |

---

## 11. 验收清单

- [ ] `nvidia-smi` 识别到 RTX 2060，驱动 ≥ 525，CUDA 12.x
- [ ] `systemctl status ollama` active，drop-in 变量已生效（`systemctl show ollama -p Environment`）
- [ ] `ollama list` 存在 `minicpm-o4.5:q4`
- [ ] `ollama show --modelfile` 含主权重 + mmproj 两行 `FROM`
- [ ] 文本冒烟返回通顺中文
- [ ] 音频冒烟 `text` 正确、`audio` 有值（或明确记录无 audio 需兜底）
- [ ] `ollama ps` 显示有 GPU 参与
- [ ] `ai_agent_cpm` 单通模式能听到模型回复，全通话录音落盘
- [ ] 连续 20 通呼叫无 OOM、无进程退出
- [ ] 离线包在纯净机器上可复现安装
