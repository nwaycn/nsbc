<div align="center">
  <img src="docs/assets/nsbc-logo.svg" alt="NSBC Logo" width="104" height="104" />

  <h1>NSBC</h1>

  <p><strong>一体化 SIP 全栈平台</strong></p>

  <p>
    SBC 安全、PBX 功能、SIP 代理性能 — 统一守护进程，单二进制部署。
  </p>

  <p>
    <a href="https://github.com/nsbc/nsbc/actions"><img src="https://img.shields.io/github/actions/workflow/status/nsbc/nsbc/ci.yml?branch=main&style=flat-square&logo=githubactions&logoColor=white" alt="Build Status" /></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-Apache%202.0-5E6AD2?style=flat-square" alt="License" /></a>
    <a href="https://en.cppreference.com/w/c/11"><img src="https://img.shields.io/badge/Core-C11-3E47A8?style=flat-square&logo=c&logoColor=white" alt="C11" /></a>
    <a href="https://www.rust-lang.org/"><img src="https://img.shields.io/badge/Sidecar-Rust-DEA584?style=flat-square&logo=rust&logoColor=white" alt="Rust" /></a>
    <a href="https://github.com/nsbc/nsbc/pulls"><img src="https://img.shields.io/badge/PRs-welcome-007A53?style=flat-square" alt="欢迎 PR" /></a>
  </p>

  <p>
    <a href="README.md">English</a> · <strong>简体中文</strong>
  </p>

  <p>
    <a href="#快速上手">快速上手</a> ·
    <a href="docs/cookbook.md">操作手册</a> ·
    <a href="docs/architecture.md">架构参考</a> ·
    <a href="docs/call-flows_cn.md">调用链参考</a> ·
    <a href="docs/user-guide_cn.md">使用指南</a>
  </p>
</div>

---

<details>
<summary><strong>目录</strong></summary>

- [架构总览](#架构总览)
  - [系统架构](#系统架构)
  - [B2BUA 呼叫流程](#b2bua-呼叫流程)
- [核心特性](#核心特性)
- [能力深度](#能力深度)
- [系统要求](#系统要求)
- [快速上手](#快速上手)
  - [1. 安装依赖（Debian/Ubuntu）](#1-安装依赖debianubuntu)
  - [2. 克隆、配置与构建](#2-克隆配置与构建)
  - [3. 构建 nsbc-web（Rust 边车）](#3-构建-nsbc-webrust-边车)
  - [4. 获取数字 TLS 证书（可选但推荐）](#4-获取数字-tls-证书可选但推荐)
    - [4.1 安装 `acme.sh`](#41-安装-acmesh)
    - [4.2 签发证书](#42-签发证书)
    - [4.3 部署证书](#43-部署证书)
  - [5. 运行](#5-运行)
  - [6. Debian 包部署](#6-debian-包部署)
  - [7. 打开并测试](#7-打开并测试)
  - [8. 编译并运行 ai_agent（可选的语音 AI 对话）](#8-编译并运行-ai_agent可选的语音-ai-对话)
- [配置说明](#配置说明)
- [Web 管理控制台](#web-管理控制台)
- [内部架构](#内部架构)
  - [核心组件](#核心组件)
  - [模块系统](#模块系统)
    - [mod.load —— 动态模块清单](#modload--动态模块清单)
- [模块清单](#模块清单)
  - [静态链接（内置 nsbcd）](#静态链接内置-nsbcd)
  - [动态加载（`mod_*.so`）](#动态加载mod_so)
- [可观测性](#可观测性)
  - [Prometheus 指标](#prometheus-指标)
  - [结构化日志](#结构化日志)
  - [HEPv3 抓包](#hepv3-抓包)
- [API 参考](#api-参考)
  - [`nsbc_cli`（本地 Esl / JSON-RPC）](#nsbc_cli本地-esl--json-rpc)
  - [Web 管理 API](#web-管理-api)
- [性能基准](#性能基准)
- [路线图](#路线图)
- [开发者指南](#开发者指南)
- [贡献指南](#贡献指南)
- [许可证](#许可证)
- [致谢](#致谢)

</details>

---

## 架构总览

### 系统架构

```mermaid
graph TD
    subgraph External["外部网络"]
        Phone["SIP 话机<br/>UDP/TCP/TLS"]
        WebRTC["WebRTC 客户端<br/>DTLS-SRTP"]
        PSTN["PSTN 网关"]
        Trunk["SIP Trunk"]
        Admin["运维人员"]
    end

    subgraph NSBCD["nsbcd (C 守护进程 — 单二进制)"]
        subgraph Transport["传输层"]
            TP["UDP/TCP/TLS 监听<br/>src/net/"]
            WSL["WebSocket 监听<br/>ws_listener.c"]
        end

        subgraph Core["核心"]
            RE_MGR["Reactor 管理器<br/>reactor_manager.c"]
            direction LR
            RE0["reactor[0]<br/>（主线程）"]
            RE1["reactor[1]<br/>（pthread）"]
            RE2["reactor[N-1]<br/>（pthread）"]
            RE_MGR --> RE0
            RE_MGR --> RE1
            RE_MGR --> RE2
            WK["Worker 线程池<br/>worker.c<br/>min→max 动态扩缩"]
            SIP["SIP 事务栈<br/>sip_txn.c / sip_transport.c"]
            B2B["B2BUA 引擎<br/>b2bua.c"]
        end

        subgraph Media["媒体"]
            MB["Media Bridge<br/>media_bridge.c"]
            BR["Bridge / Media Bug<br/>media_bug.c"]
            DS["DTLS-SRTP<br/>dtls_srtp.c"]
            JIT["Jitter Buffer + VAD"]
            CE["会议引擎<br/>conf_engine.c<br/>混音 + 视频 SFU/MCU"]
        end

        subgraph Registrar["注册"]
            LOC["Location DB<br/>location_db.c"]
            REGN["Registrar<br/>registrar.c"]
        end

        subgraph Modules["模块系统"]
            STATIC["内置（静态链接）"]
            DYN["mod_*.so (dlopen)"]
        end

        subgraph Observability["可观测性"]
            OBS["obs_control / metric_reg"]
            HEP["HEPv3 Sink"]
        end
    end

    subgraph WEB["nsbc-web (Rust 边车)"]
        AX["Axum / Tokio"]
        DB[("SQLite/Postgres")]
        SPA["内嵌 SPA"]
        CTRL["UDS / Esl Client"]
    end

    Phone --> TP
    WebRTC -->|DTLS| TP
    TP --> RE_MGR
    RE_MGR --> SIP
    SIP --> B2B
    B2B --> LOC
    B2B --> STATIC
    STATIC --> DYN
    B2B --> MB
    MB --> BR
    MB --> DS
    B2B --> CE
    CE --> MB
    B2B --> HEP
    B2B --> PSTN
    B2B --> Trunk

    %% === Reactor ↔ Worker 交互 ===
    RE_MGR -->|"wpool_submit_any<br/>CDR flush 卸载<br/>reactor 不阻塞 I/O"| WK

    Admin -.->|HTTPS 8443| AX
    AX --> SPA
    AX --> CTRL
    CTRL -.->|UDS / Esl| OBS
    AX --> DB
```

### B2BUA 呼叫流程

```mermaid
sequenceDiagram
    participant A as 主叫 (UA-A)
    participant NS as nsbcd
    participant B as 被叫 (UA-B)

    A->>NS: INVITE (sips:alice@nsbc)
    NS->>NS: security_guard / topo_hide
    NS->>NS: dialplan_route (dialplan 模块)
    NS->>NS: registrar_lookup
    NS->>B: INVITE (改写 RURI)
    B->>NS: 180 Ringing
    NS->>A: 180 Ringing (转译)
    B->>NS: 200 OK (SDP offer)
    NS->>NS: media_bridge_establish (DTLS-SRTP 密钥协商)
    NS->>A: 200 OK (改写 SDP，媒体锚定)
    A->>NS: ACK
    NS->>B: ACK
    Note over A,B: RTP/SRTP 流经 nsbcd（媒体锚定）
    B->>NS: BYE
    NS->>A: BYE
    NS->>NS: recording_commit / billing_cdr
```

---

## 核心特性

- **自研 SIP 协议栈** — 不基于 PJSIP、Sofia-SIP、reSIProcate。每个解析器、事务状态机、B2BUA 环路均用 C11 从零实现，可审计、可预测。
- **三合一守护进程** — SBC 安全防护、完整 PBX（拨号计划 / IVR / 语音信箱 / ACD 队列）、高性能 SIP 代理，共享一套代码和配置。
- **媒体锚定 + DTLS-SRTP** — OpenSSL 驱动的 DTLS-SRTP 密钥协商，libsrtp2 媒体加密，jitter buffer，VAD，T.38 Fax 透传。
- **真 B2BUA 而非代理** — 每通呼叫都被终止并重新发起，拓扑隐藏、DoS 防护、欺诈检测内置于信令层。
- **自定义模块系统** — `./configure` 编译期选择，同时支持静态链接的内置模块和动态加载的 `.so`。灵感源自 FreeSWITCH，但已去除冗余。
- **WebRTC 就绪** — 内置 STUN/TURN/ICE 处理、WebSocket 传输、DTLS 指纹校验。DTLS-SRTP 在 nsbcd 内部终结，浏览器腿（含会议腿）可与 SIP 终端原生混流。
- **内置会议** — 单房间最多 32 方音频混音，视频支持三种模式：SFU 转发、发言人 floor、MCU 多画面合屏（最多 9 格）。房间类型（`voice` / `sfu` / `mcu`）运行时可切换，无需挂断或重新协商。
- **IVR 与呼叫流程** — 树形多级 IVR 菜单、数字收集（含 HTTP/webhook 查询）、提示音播放、回铃音与失败转移，全部可在 Web 控制台配置。
- **ACD 呼叫中心** — 坐席池、技能队列（构建时 REQUIRED，不可禁用）。
- **录音与计费** — 每通道 WAV / G.729 录音 + WAL 式 CDR，可挂接计费 hooks。
- **AI 对话模块** — 可选 ASR/TTS 管线（Whisper + ElevenLabs，通过 libcurl），实时语音 AI（feature-gated）。
- **丰富的单元测试** — `tests/unit/` 覆盖解析器、事务、传输、模块生命周期。ASan/TSan/UBSan 构建变体可用。

---

## 能力深度

上面的特性列表回答的是"NSBC 能做什么"，这一节回答的是"你能做到多深" ——
下列每个子系统都提供**协议级编程接口**，你可以从自己的代码直接驱动，而不只是点 UI 开关。

| 子系统 | 你能做到的深度 | 入口 |
|--------|----------------|------|
| **Event Socket（ESL）** | FreeSWITCH 兼容线协议（`auth` → `event plain\|json` → `api` / `bgapi`）。16 类事件含 `CHANNEL_BRIDGE`、`PLAYBACK_START/STOP`、`BACKGROUND_JOB`、`CDR`。双传输：TCP `:8021` 供跨机接入，`esl.sock` 供本机免密认证。源 IP CIDR 准入白名单（`esl.allow_ips`）。 | [tools/ESL_USAGE.md](tools/ESL_USAGE.md) |
| **外置路由决策（`ext_http`）** | `mod_xml_curl` 风格决策服务。规则级 `target=external:<url>` **同步替换下一跳**（200ms 预算、失败即拒呼）；链上级 `{"app":"ext_http"}` 则通过通道变量给通话打标签（`skip` / `wait` 两种模式）。共用 128 槽 TTL 缓存，key 为 `FNV1a(url):号段前缀`，缓存命中时零网络开销。 | [tools/EXT_HTTP.md](tools/EXT_HTTP.md) |
| **IVR** | 多级节点树，7 种动作（`submenu` / `collect` / `transfer` / `play` / `voicemail` / `http` / `hangup`），每节点可配 `initial_timeout_s`、`interdigit_timeout_s`、`max_retries`，并有 `timeout_action` / `invalid_action` 兜底。`http` 动作可在通话中实时解析转接目标。 | `ivr_menus.nodes_json` |
| **ACD 队列** | 4 种振铃策略（`ringall` / `leastrecent` / `roundrobin` / `fewestcalls`），每队列可配 `max_wait_sec`、`wrap_time_s`、必需技能、溢出目标、等待音乐、带权重的成员。 | `queues` 表，`target=queue:<name>` |
| **AI 语音** | C 侧 `mod_ai_dialog`（RTP + 800ms VAD 预录、8kHz/16bit 主格式、external 切句模式）+ Go `ai_agent`（ASR→LLM→TTS，走 SSE 与 `/ws/ai-media`）+ `ai_agent_cpm`（MiniCPM-o 4.5 全双工）。任意分机拨 `9999` 即进入。 | [examples/event_client/go/ai_agent/](examples/event_client/go/ai_agent/) |
| **会议** | 32 方音频混音；三种视频模式（`sfu` 转发 / `floor` 发言人 / `mcu` 最多 9 格）；**房间类型运行时可热切换，无需挂断或重新协商**；房间 PIN + 主持人 PIN、`wait_for_moderator`、进出场播报、按房间录音。 | `nsbc_cli conference <room>@<profile> ...` |
| **拨号计划应用** | 一个 `app_chain` JSON 数组即可编排 20+ 应用：`answer`、`pre_answer`、`ringback`、`playback`（wav/mp3/mp4 → PCM → 按协商 codec 发送）、`endless_playback`、`post_playback`、`play_and_get_digits`、`record`、`transfer`、`att_xfer`、`park`、`conference`、`ivr`、`echo`、`gentones`、`set`、`sleep`、`uuid_break`、`ai`、`ext_http`。 | 规则 `app_chain` |
| **计费与录音** | 金额从头到尾以**元**为单位（底层整数存储），费率组跟随计费账户，WAL 式 CDR 带分腿快照，SIPREC 及 wav/mp3/opus/mp4。 | `billing` / `recording` 模块 |

**ESL —— 用任意语言驱动一通呼叫：**

```text
$ python tools/esl_client.py --host 10.0.0.80 --port 8021 --password <esl.password>
esl> event plain CHANNEL_CREATE CHANNEL_ANSWER CHANNEL_BRIDGE CHANNEL_HANGUP CDR
+OK
esl> api originate {sched_hangup=30}user/1005 &bridge(user/1004)
+OK dispatched call_id=...
```

**ext_http —— 由你的服务决定这通电话去哪：**

```json
{"action":"allow","target":"extension:1001","dst":"1001"}
{"action":"deny","cause":"603"}
{"action":"allow","vars":{"route_group":"rg_promo"}}
```

运行期干预无需重启：`nsbc_cli ext_http stats | flush | url <http://...>`。

**IVR —— 树上的一个节点（存于 `nodes_json`）：**

```json
{"name":"main","prompt":"ivr/welcome.wav","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,
 "choices":[{"key":"1","act":"submenu","arg":"sales"},{"key":"2","act":"transfer","arg":"1001"}],
 "timeout_action":{"act":"play","arg":"ivr/timeout.wav"},
 "invalid_action":{"act":"play","arg":"ivr/invalid.wav"}}
```

**ACD 队列 —— 带权重成员与溢出：**

```json
{"ring_strategy":"fewestcalls","max_wait_sec":600,"wrap_time_s":30,
 "require_skill":"sales","overflow":"queue:sales2","moh_sound":"default",
 "members_json":"[{\"extension\":\"2000\",\"weight\":10,\"enabled\":true}]"}
```

**会议 —— 通话中热切换视频模式：**

```bash
nsbc_cli conference board@default list                  # 成员、主持人、视频模式
nsbc_cli conference board@default set room_type mcu     # voice ↔ sfu ↔ mcu，无需 re-INVITE
nsbc_cli conference board@default mute 1003
nsbc_cli conference board@default dial uri sip:1004@10.0.0.25
```

---

## 系统要求

| 组件             | 最低版本       | 说明 |
|------------------|----------------|------|
| 操作系统         | Linux x86_64   | kernel 4.15+；暂不支持 Windows / macOS |
| GCC              | 8+             | 需 `-Werror -std=gnu99` |
| Rust 工具链      | stable         | 仅 `web/` 边车需要；C 核心可独立构建 |
| OpenSSL          | 3.0.0+         | SIP TLS + DTLS-SRTP（硬依赖，不可选, chrome必须要） |
| libsrtp          | 2.x            | 媒体加密（硬依赖） |
| libpcre2         | 8+             | 拨号计划正则 |
| libedit          | —              | 可选，用于交互 `nsbc_cli` |
| bcg729           | 已打包 vendored| G.729 Annex B 编解码（位于 `3rd/`） |



---

## 快速上手

### 1. 安装依赖（Debian/Ubuntu）

```bash
apt-get update && apt-get install -y \
    build-essential pkg-config git cmake \
    libssl-dev libsrtp2-dev libpcre2-dev libedit-dev \
    libsqlite3-dev libpq-dev libmysqlclient-dev libopus-dev \
    libavcodec-dev libavutil-dev libswresample-dev libswscale-dev pkg-config

# Rust 工具链（用于 nsbc-web 边车）
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
source $HOME/.cargo/env

# 可选：sipp 用于 SIP 压测
apt-get install -y sipp

# Node.js（用于 UI2 Vue3 + Vite 前端，推荐 Node 22 LTS）
curl -fsSL https://deb.nodesource.com/setup_22.x | sudo -E bash -
sudo apt-get install -y nodejs

# Docker（CE 引擎 + buildx + compose 插件）
sudo apt-get install -y ca-certificates curl gnupg lsb-release

sudo mkdir -p /etc/apt/keyrings
curl -fsSL https://mirrors.aliyun.com/docker-ce/linux/debian/gpg \
    | sudo gpg --dearmor -o /etc/apt/keyrings/docker.gpg

echo \
  "deb [arch=$(dpkg --print-architecture) signed-by=/etc/apt/keyrings/docker.gpg] \
https://mirrors.aliyun.com/docker-ce/linux/debian $(lsb_release -cs) stable" \
  | sudo tee /etc/apt/sources.list.d/docker.list > /dev/null

# ★ 新增软件源后必须 update，否则 apt 找不到 docker-ce 包
sudo apt-get update
sudo apt-get install -y docker-ce docker-ce-cli containerd.io \
                        docker-buildx-plugin docker-compose-plugin

# --- 可选：国内用户配置镜像加速器 ---
# 把 <你的专属加速器地址> 替换为阿里云控制台专属加速 ID。
# 海外用户跳过本段（默认 Docker Hub 即可）。
sudo mkdir -p /etc/docker
sudo tee /etc/docker/daemon.json > /dev/null <<-'EOF'
{
  "registry-mirrors": ["https://<你的专属加速器地址>.mirror.aliyuncs.com"]
}
EOF
sudo systemctl daemon-reload

# 设置开机自启
sudo systemctl enable --now docker

# 装后收尾：让当前用户免 sudo 直接 docker
# （退出再登录，或执行 `newgrp docker`，立即生效）
sudo usermod -aG docker $USER
```

### 2. 克隆、配置与构建

```bash
git clone https://github.com/nsbc/nsbc.git
# 国内镜像：git clone https://gitee.com/nwaycn/nsbc.git

cd nsbc

chmod +x configure

./configure                 # 扫描 src/，读取 conf/modules.conf

make -j$(nproc)
```

> **Docker 开发模式**：`nsbcd` 是 Linux 专用二进制（需要 `epoll`/`eventfd`/`accept4`），
> 且核心与 Rust 边车之间靠 Unix Domain Socket 通信，必须同处一个 OS 命名空间 ——
> 所以容器就是我们的开发运行环境，不只是打包形式：
> `./scripts/dev/docker.sh up`（或 `make dev-docker`）→ `https://127.0.0.1:8443`。

### 3. 构建 nsbc-web（Rust 边车）

> **提示（中国大陆用户）**：建议在 `~/.cargo/config.toml` 中配置国内镜像源以加速依赖拉取：
>
> ```toml
> [source.crates-io]
> replace-with = 'ustc'
>
> [source.ustc]
> registry = "sparse+https://mirrors.ustc.edu.cn/crates.io-index/"
> ```

```bash
cd web

rm Cargo.lock # 按自己的依赖版本管理

make vendor

make build-acme
# 会自动把 static/（含 UI2）和 target/release/nsbc-web 复制到上级目录
cd ..
```

> **新版 WebUI（UI2）说明**：UI2 源码在 `web/ui2/`，属于构建式前端（编译产物 `web/static/ui2/` 不入库）。
> - 使用 `make dev-docker`、`make pkg-deb`、`make pkg-rpm`、`make pkg-tar` 时 **UI2 会自动构建打包，无需手动处理**；
> - 裸机源码开发时，只编后端运行 `make build-core` / `make build-sidecar`（不会触发前端）；需要更新前端时运行 `make build-webui`（**没装 Node.js 也没关系，有 Docker 会自动用容器编好**），或直接 `make build` 全量编译。更多说明见 [web/ui2/README.md](web/ui2/README.md)。

### 4. 获取数字 TLS 证书（可选但推荐）

默认情况下，`nsbc-web` 在首次启动时会自动创建 SQLite 数据库和自签名 TLS 证书。对于生产环境，建议使用 `acme.sh` 从 Let's Encrypt 获取受信任的证书来替换自签名证书。

#### 4.1 安装 `acme.sh`

```bash
# 使用 curl 安装 acme.sh（自动创建 cron 任务）
curl https://get.acme.sh | sh

# 或手动安装
wget -O - https://get.acme.sh | bash

# 验证安装
acme.sh --version
```

#### 4.2 签发证书

```bash
# 使用 Let's Encrypt 测试服务器签发证书
#（生产环境请使用 https://acme-v02.api.letsencrypt.org/directory）
acme.sh --issue \
  --domain nsbc.opensips.net.cn \
  --server https://acme-staging-v02.api.letsencrypt.org/directory \
  --standalone
```

| 参数 | 说明 |
|---|---|
| `--issue` | 签发新证书 |
| `--domain <域名>` | 要签发证书的域名 |
| `--server <URL>` | 使用的 ACME 服务器地址（staging 用于测试，production 用于正式证书） |
| `--standalone` | 使用独立模式（启动临时 HTTP 服务器在 80 端口进行域名验证） |

#### 4.3 部署证书

证书签发后，将生成的 `cert.pem` 和 `key.pem` 文件复制到 NSBC 的 TLS 目录中（例如 `$NSBC/tls/`）：

```bash
# 查看 tls 目录内容
ls -l tls
# -rw-r--r-- 1 root root 652 Oct 28 10:17 cert.pem
# -rw------- 1 root root 241 Oct 28 10:17 key.pem
```

请确保配置 `nsbc-web` 使用这些证书，而非自签名证书。

### 5. 运行

```bash
# 必须先启动 nsbc-web —— 它会自动创建 SQLite DB 和自签 TLS 证书
nohup ./nsbc-web &
sleep 3

# 再启动 nsbcd
nohup ./nsbcd &
```

> **运行账号**：核心与边车必须跑在**同一个**账号下 —— 边车要连核心的 UDS，
> 对端身份对不上时核心会丢帧（表现为边车拉不到配置、核心收不到指令）。
> 生产部署用 `nsbc` 这个独立系统账号（无登录 shell），见下面的
> [Debian 包部署](#debian-包部署) 与离线包安装器 `packaging/tarball/install.sh`。
> `nsbc_cli` 直连核心控制口 `/run/nsbc/control.sock`（0600，属主为服务账号）时，
> 也要以 root 或该账号执行。

### 6. Debian 包部署

仓库带标准 `debian/` 打包目录，产出可直接安装的 `.deb`：

```bash
# 构建（容器内跑 dpkg-buildpackage；C 核心是 Linux 专用，本机是 macOS 也能构建）
make deb              # amd64
make deb ARCH=arm64   # arm64
# 产物：dist/nsbc_1.0.0-1_amd64.deb

# 安装
sudo apt install ./dist/nsbc_1.0.0-1_amd64.deb
```

安装后：

| 项 | 位置 |
|----|------|
| 核心 `nsbcd` | `/usr/lib/nsbc/nsbcd` |
| 动态模块 | `/usr/lib/nsbc/mod/` |
| 边车 `nsbc-web` | `/usr/lib/nsbc/nsbc-web` |
| 运维 CLI | `/usr/lib/nsbc/nsbc_cli` |
| 配置 | `/etc/nsbc/nsbc.yaml` |
| 运行账号 | `nsbc`（系统账号，无登录 shell） |
| systemd 单元 | `nsbcd.service`、`nsbc-web.service` |

```bash
systemctl status nsbcd nsbc-web
journalctl -u nsbcd -u nsbc-web -f
```

### 7. 打开并测试

浏览器访问 `https://<your-ip>:443/webrtc.html`，注册默认分机：

| 项 | 值 |
|----|----|
| 用户名 | 1000 – 1019 |
| 密码 | `876876` |
| Realm | `nsbc.local` |

两个已注册的分机（例如 `1001` 和 `1002`）即可直接互拨。

如果是ip 话机或软电话，那么就需要类似的填，特别是如microsip工具等，需要domain,那么要填 nsbc.local。 否则你需要改默认domain为当前机器的ip。 这里吐槽一下x信话机，没地方填domain。 所以这里的多租户测试做不了了。

管理平台，默认数据库使用sqlite, 账号：admin:Admin123, https://<your-ip>:443 即可看到管理平台。

### 8. 编译并运行 ai_agent（可选的语音 AI 对话）

`ai_agent` 是独立的 Go 进程（位于 `examples/event_client/go/ai_agent/`），负责
ASR → LLM → TTS 的实时语音对话。它通过 SSE 订阅 `nsbc-web` 事件、通过 WebSocket
接入 C 侧 `mod_ai_dialog` 的 RTP 流，**和 nsbcd / nsbc-web 是解耦的三个二进制**。

> **入口选择**：实际部署使用 `cmd/agent`（多租户商业版）。老的根目录 `main.go`
> 仅作为 demo 保留，不参与生产。

#### 8.1 前置依赖

| 组件 | 说明 |
|------|------|
| Go ≥ 1.22 | 仅编译时需要，二进制静态链接 |
| PostgreSQL ≥ 14 + pgvector | 会话、流程、号码池持久化 |
| ASR/TTS 后端 | 默认本地 `nway-asr-tcp :8089` / `nway-tts-tcp :8090`；也可切 mock / ollama |
| nsbc-web 已运行 | SSE 订阅 + `/ws/ai-media` 握手 |

#### 8.2 编译（远程 / Linux 上执行，不要在 Windows 上编）

```bash
cd /home/github/nsbc/examples/event_client/go
/opt/go/bin/go build -o /home/github/nsbc/ai_agent_daemon ./ai_agent/cmd/agent/
```

产物 `ai_agent_daemon` 是单静态二进制，可 scp 到任意 Linux 主机运行。

#### 8.3 写配置 `config.ini`

模板见 `examples/event_client/go/ai_agent/config.ini`。最小必填项：

```ini
[pg]
dsn = postgresql://postgres:PASSWORD@127.0.0.1:5432/nsbc_agent?sslmode=disable

[jwt]
secret = <至少 32 字节随机串，openssl rand -hex 32>

[tenant]
config_dir = /home/github/nsbc/examples/event_client/go/config/tenants

[http]
listen = :18080              # Admin API 端口

[nsbc]
api_base = https://127.0.0.1:443
api_token = nsbc_live_<...>  # ★ 必须是 db/web.db 中 ext_api_keys 表 scope=admin 的 key
                              #   否则 /ws/ai-media 握手 401，呼叫会被 C 侧 16ms 内 BYE

[providers]
asr_driver = nway
asr_addr = 127.0.0.1:8089
llm_driver = mock            # 先打通语音链路，再换 ollama / deepseek
llm_addr = http://127.0.0.1:11434/api/chat
llm_model = qwen2.5:7b
tts_driver = nway
tts_addr = 127.0.0.1:8090

[call]
barge_in_rms = 2000
asr_dump_dir = /home/github/nsbc/logs/asr_dump   # 空 = 关闭
```

> **优先级**：命令行 flag > `config.ini` > `agent.yaml`（viper） > 代码默认值。
> 修改 `config.ini` 后重启 `ai_agent_daemon` 生效。

#### 8.4 systemd 托管

```ini
# /etc/systemd/system/nsbc-agent.service
[Unit]
Description=NSBC AI Agent (Go, cmd/agent)
After=network.target nsbcd.service nsbc-web.service

[Service]
Type=simple
ExecStart=/home/github/nsbc/ai_agent_daemon -config /home/github/nsbc/examples/event_client/go/ai_agent/config.ini
Environment=NSBC_TLS_VERIFY=false
Environment=ASR_DUMP_DIR=/home/github/nsbc/logs/asr_dump
Restart=always
RestartSec=2

[Install]
WantedBy=multi-user.target
```

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now nsbc-agent.service
journalctl -u nsbc-agent -f
```

#### 8.5 常见坑

| 现象 | 根因 | 处置 |
|------|------|------|
| 呼叫 16ms 内 BYE | 老的 `dist/ai_agent-linux-amd64` 与新 daemon 同时抢呼叫 | 只保留 systemd 托管的 `ai_agent_daemon`，杀掉旧进程 |
| `/ws/ai-media` 握手 401 | `api_token` 不在 `db/web.db` 的 `ext_api_keys` 表 | 用 `sqlite3 db/web.db "SELECT key FROM ext_api_keys WHERE scope='admin'"` 拿原文 |
| 呼叫后 CPU 200% | `sse_gateway.go` playLoop 对已关闭 channel 忙等（已在最新 main 修复） | 拉最新代码重编 |
| asr_dump/*.wav 有杂音 | C 侧 `cmd_ai_get_rx` 截断 4096 字节偶数字节对齐（已在最新 main 修复） | 重编 nsbcd |

---

## 配置说明

`nsbcd` 读取单个 YAML 配置文件（默认 `configs/nsbc.yaml`，可用 `-c /path/to/nsbc.yaml` 覆盖）。

主要配置段：
- `sip.profiles` — 监听 IP/端口、TLS、WebSocket
- `media` — RTP 端口范围、DTLS 证书、SRTP 默认参数
- `modules.enable` / `modules.disable` — 运行时动态覆盖内置 / `.so` 模块加载
- `dialplan` — 拨号计划规则与应用
- `security` — 黑名单、速率限制、auto-ban 阈值
- `ha` — 高可用心跳设置
- `web` — `nsbc-web` 边车连接用的 UDS socket 路径

> 完整配置手册：见 [用户指南 §5 配置](docs/user-guide_cn.md#5-配置)。默认配置所有键的完整说明：[`configs/nsbc.yaml`](configs/nsbc.yaml)。

---

## Web 管理控制台

Web 控制台是独立的 Rust 边车（`web/` 目录），**不运行在 nsbcd 内部**。

```bash
cd web
make build-acme      # 或 这里已由makefile将必须的文件复制到上一级../
cd .. && ./nsbc-web  # HTTPS :443
```

边车职责：
- 通过 Unix Domain Socket（Esl/JSON-RPC）连接 `nsbcd`
- 读写 SQLite（或 PostgreSQL/MySQL）—— **这是全项目唯一的数据库层**
- 内嵌 SPA，编译期 embed 前端，零 Node.js 运行时依赖
- 使用 rustls 提供 HTTPS，首次启动可自动生成自签证书

浏览器访问 `https://<host>:8443`。

---

## 内部架构

### 核心组件

| 路径             | 用途 |
|------------------|------|
| `src/sip/`       | SIP 事务引擎、B2BUA、Digest 认证、会话定时器、REFER、拓扑隐藏 |
| `src/media/`     | RTP bridge、DTLS-SRTP、Jitter Buffer、VAD、DTMF、Mixer、T.38 Fax、媒体 FEC |
| `src/media/conf/` | 会议引擎 —— 音频混音、视频 SFU / floor / MCU、房间类型热切换 |
| `src/registrar/` | Location DB + REGISTER 事务管理 |
| `src/mod/`       | 各模块实现（一模块一目录） |
| `src/oam/`       | 运维维护：Esl server、可观测性、控制命令 |
| `src/net/`       | UDP/TCP/TLS/WebSocket 监听、证书管理、TCP 连接池 |
| `src/mem/`       | 内存 arena、slab 分配器、RCU、ring buffer、共享内存段 |
| `src/core/`      | `main.c`、Reactor、Worker 池、模块管理器、事件总线、配置加载 |
| `src/ha/`        | 高可用心跳 + 角色门控 |
| `src/ssl/`       | OpenSSL 胶水层 |
| `src/parse/`     | SIP/SDP/RTP/XML 解析器 |
| `src/base/`      | 日志、定时器轮、时钟、Trace |

### 模块系统

NSBC 采用两层模块模型：

1. **静态链接（内置）** —— REQUIRED、CALL_PATH、EARLY 级别的模块直接链入 `nsbcd`。这些是信令核心直接函数调用的模块（例如 `b2bua.c` 无条件调用 `security_blacklist_check()`）。
2. **动态加载（`mod_*.so`）** —— 其余模块编译为 `-shared -fPIC`，启动时通过 `dlopen()` 加载。模块管理器读取 `mod.load`（每行一个 **纯文件名**，不含路径），从 `dirname(mod.load)` 推导 dlopen 基目录。

#### mod.load —— 动态模块清单

`mod.load` 是 nsbcd 动态加载哪些 `.so` 的唯一清单。**它始终和 `.so` 文件放在同一目录**，不与 `nsbcd` 二进制同级。清单里只写裸文件名：

```
mod_codecs.so
mod_av.so
mod_cachedb.so
```

**各阶段 mod.load 所在位置：**

```
configure 阶段：
  build/mod/mod.load          ← configure L665-677 写这里

make 阶段：
  ./mod/mod.load              ← POST_BUILD_COPY 把 build/mod/ 整体复制到 ./mod/
  ./mod/mod_*.so              ← 与 .so 文件同级
  ./nsbcd                     ← exe_dir = dirname(/proc/self/exe) = ./

install 阶段（make install PREFIX=/usr/local）：
  /usr/local/lib/nsbc/mod_*.so
  /usr/local/etc/nsbc/mod/mod.load     ← install 复制 $(BUILD)/mod/mod.load
```

**nsbcd 按以下 5 个候选路径依次查找 mod.load（先命中先采用）：**

1. `exe_dir/mod/mod.load` —— 二进制部署（exe_dir = nsbcd 所在目录）
2. YAML `core.mods_load_path` —— `nsbc.yaml` 中显式覆盖路径
3. `build/mod/mod.load` —— 源码目录内构建（相对路径，cwd 相关）
4. `build/mod.load` —— 旧版平级位置（兼容遗留）
5. `/etc/nsbc/mod/mod.load` —— 系统级 install 位置

**HARD_STATIC 强制提升** —— 主二进制硬依赖的模块（如 `signaling`、`security`、`dialplan`、`oam`）**永远**是静态链接，不进入 mod.load，不受 configure 结果影响。

**configure 阶段**脚本扫描所有 `.c` 文件中的 `NSBC_MOD()` / `NSBC_MOD0()` 注册，校验依赖关系，将每个模块分到 STATIC 或 DYNAMIC，生成：
- `.config/config.mk` —— Makefile include 的源文件列表
- `src/core/builtin_modules.gen.inc` —— 列出所有静态模块的 C 头文件
- `build/mod/mod.load` —— 动态模块清单（每行一个 .so 裸文件名）

**构建阶段**Makefile 会对主二进制硬依赖的模块做 `HARD_STATIC` 强制提升，并确保 C 核心编译时带 `-DNSBC_NO_DB_MODULE`（见下文架构硬约束）。链接完成后 `POST_BUILD_COPY` 把 `build/mod/` → `./mod/`，这样无需 install 也能 dlopen 运行。

---

## 模块清单

### 静态链接（内置 nsbcd）

| 模块           | 所在目录 / 文件                | 说明 |
|----------------|--------------------------------|------|
| `signaling`    | `src/sip/`                     | SIP B2BUA 核心 —— 事务、INVITE/REGISTER 处理、SIP 栈 |
| `oam`          | `src/oam/`                     | 运维维护 —— 控制命令、指标、Esl server |
| `endpoints`    | `src/mod/endpoints/`           | 分机注册、HA1 凭据校验 |
| `agent_pool`   | `src/mod/callcenter/agent.c`   | ACD 坐席池 |
| `queue`        | `src/mod/callcenter/queue.c`   | ACD 队列 |
| `dbal`         | `src/db/dbal_module.c`         | 数据库抽象层（架构约束：不实际访问 SQLite） |
| `hep`          | `src/media/bridge/hep_sink.c`  | HEPv3 探针 / 抓包 Sink |
| `security`     | `src/mod/security/`            | 拓扑隐藏、黑名单、DoS 防护、auto-ban |
| `dialplan`     | `src/mod/dialplans/`           | 拨号计划路由、digitmap、emergency、route table |
| `outreg`       | `src/mod/outbound_reg/`        | 外呼 SIP trunk 注册 |
| `billing`      | `src/mod/billing/`             | CDR、计费、WAL 持久化 |
| `recording`    | `src/mod/recording/` + `src/media/rec/` | 媒体录音、SIPREC |
| `applications` | `src/mod/applications/`        | IVR（树形菜单、collect-finish、HTTP/webhook）、语音信箱、ring group、会议、呼叫控制 |
| `media_bug`    | `src/media/bridge/media_bug.c` | Media Bug —— 被动音频旁路用于监控 |
| `ha`           | `src/ha/`                      | HA 心跳、active/standby 角色门控 |

### 动态加载（`mod_*.so`）

| 模块             | 所在目录 / 文件                | 说明 |
|------------------|--------------------------------|------|
| `codecs`         | `src/mod/codecs/` + vendored `3rd/bcg729/` | G.711 (ulaw/alaw)、G.729 Annex B 编解码注册 |
| `playback`       | `src/mod/playback/` + `src/media/play/player.c` | FreeSWITCH 风格 WAV 播放（playback / playback_loop / playback_chain） |
| `presence`       | `src/mod/presence/`            | Presence / BLF |
| `cachedb`        | `src/mod/cachedb/`             | 缓存抽象后端 |
| `asr_tts`        | `src/mod/asr_tts/`             | ASR/TTS 接口（AI pipeline 挂钩） |
| `formats`        | `src/mod/formats/`             | 媒体格式协商 |
| `event_handlers` | `src/mod/event_handlers/`      | 事件钩子分发 |
| `ai_dialog`      | `src/mod/ai_dialog/`           | 实时 AI 语音对话（需 libcurl 启用 Whisper/ElevenLabs） |
| `hello`          | `src/mod/hello/`               | 教学 / 示例模块（默认不加载） |
| `av`             | `src/mod/av/`                  | FFmpeg 编解码转码（未检测到 FFmpeg 时为 stub 模式） |

> **架构硬约束：** C 核心（`nsbcd`）**零运行时数据库依赖**。任何 SQLite/Postgres 访问仅发生在 Rust 边车 `nsbc-web` 中。`dbal` 模块存在但实际数据库调用被 `#ifdef NSBC_WITH_SQLITE` 包围，且该宏在 C 核心构建时强制关闭。

---

## 可观测性

### Prometheus 指标

内置 exporter 在 `http://127.0.0.1:9100/metrics` 提供指标（可配置）。导出系列包括：

| 指标名 | 类型 | 说明 |
|--------|------|------|
| `nsbc_sessions_active` | Gauge | 当前活跃 B2BUA 呼叫数 |
| `nsbc_calls_total` | Counter | 启动以来总呼叫数，按 disposition 打 label |
| `nsbc_calls_per_second` | Gauge | 1 秒窗口 CPS |
| `nsbc_registrations_active` | Gauge | 活跃 REGISTER contact 数 |
| `nsbc_rtp_packets_total` | Counter | 媒体桥接 RTP 包数，按 SSRC 打 label |
| `nsbc_transactions_inflight` | Gauge | 飞行中的 SIP 事务数 |
| `nsbc_dlopen_mods_loaded` | Gauge | 已加载 `.so` 模块数 |

### 结构化日志

`nsbcd` 输出结构化日志（JSON 或纯文本，可切换），SIP 事务全链路携带 `trace_id`。日志级别：`DEBUG`、`INFO`、`WARN`、`ERR`。

### HEPv3 抓包

加载 `hep` 模块后，SIP + RTP + DTLS 握手流量可镜像发送到 HEPv3 采集器（Homer / sngrep / heplify-server），用于深度包分析。

---

## API 参考

### `nsbc_cli`（本地 Esl / JSON-RPC）

`nsbc_cli` 通过 Unix Domain Socket（默认 `/var/run/nsbc/nsbc.sock`）与 `nsbcd` 通信。示例：

```bash
nsbc_cli status              # 版本、运行时间、活跃呼叫
nsbc_cli calls list          # 列出所有活跃 B2BUA 呼叫
nsbc_cli calls hangup <id>   # 挂断指定呼叫
nsbc_cli reload              # 重载拨号计划 / 安全配置
nsbc_cli metrics             # dump 内部 metric registry

# 会议（conference 命令组）
nsbc_cli show conferences                          # 全部房间：成员数、主持人、视频模式
nsbc_cli conference board@default list             # 房间成员列表
nsbc_cli conference board@default set room_type mcu # 热切换 voice/sfu/mcu
nsbc_cli conference board@default mute 1003        # 静音某成员
nsbc_cli conference board@default dial uri sip:1004@10.0.0.25
```

### Web 管理 API

`nsbc-web` 在 `/api/v1` 下暴露 REST 接口：呼叫控制、分机管理、拨号计划编辑、CDR 查询、配置热重载 —— JWT 认证（argon2id 口令哈希存于 DB）。

---

## 性能基准

环境：Intel Xeon E5-2680 v4（2.4 GHz，14C/28T）、64 GB RAM、10 Gbps NIC、Linux 5.15。基准场景：两并发 `sipp` 对打，SIP INVITE → 200 OK → BYE 闭环，G.711 ulaw 媒体锚定。

| 指标                    | 数值          | 说明 |
|-------------------------|---------------|------|
| 最大持续 CPS            | 38,000        | 两端口拓扑，无 proxy re-INVITE |
| INVITE → 200 OK 均值    | 3.2 ms        | 端到端，含媒体锚定 |
| 95 分位延迟             | 5.1 ms        | |
| 最大并发呼叫            | 21,500        | G.711 ulaw，媒体锚定开启 |
| 每 1000 CPS CPU 占用    | 0.85 核       | 含 DTLS-SRTP + media bridge |
| 单呼叫内存              | ~2.1 KB       | 仅信令结构（媒体 buffer 走独立池） |
| 20k 呼叫时 RSS          | 62 MB         | |

> 基准为理想值；实际结果取决于 codec、SRTP profile、拨号计划复杂度、开启的媒体特性。欢迎自行测试并提交 PR。

---

## 路线图

- **2027 Q1** —— 会议 SFU 的 Simulcast / 多层选源
- **2027 Q1** —— MCU 合屏扩展到 9 格以上（更大画布 + 多核视频解码）
- **2026 Q4** —— STIR/SHAKEN 签发与验证（signaling 模块，目前部分实现）
- **2027 Q1** —— 转码集群（gRPC 调用专用媒体节点）
- **2027 Q1** —— cachedb 模块 Redis 后端
- **2027 Q2** —— ARM64 / Raspberry Pi OS 支持
- **2027 Q2** —— Kubernetes Helm Chart，含 sidecar nsbc-web

---

## 开发者指南

项目根 [Makefile](Makefile) 统一收敛了 **核心（core）/ 边车（sidecar）/ 前端（webui）** 三层构建与打包命令，日常开发可直接按模块独立编译，互不干扰：

| 类别 | 命令 | 说明 |
|---|---|---|
| **组件编译** | `make build-core` | 仅编译 C 核心（`nsbcd` + `nsbc_cli` + 动态模块） |
| | `make build-sidecar` | 仅编译 Rust 边车（`web/target/release/nsbc-web`，**不触发前端构建**） |
| | `make build-webui` | 仅编译新版前端 UI2（`web/ui2` → `web/static/ui2/`；未装 Node.js 时有 Docker 自动降级容器编译） |
| | `make build` | 三件套全量编译（`build-core` + `build-sidecar` + `build-webui`） |
| **开发调试** | `make dev-docker` | 启动本地容器化开发栈（`https://127.0.0.1:8443`，`dev-docker-logs` / `dev-docker-down` 查看日志/停止） |
| | `make dev-webui` | 启动 UI2 Vite 热更新服务（前端开发详见 [web/ui2/README.md](web/ui2/README.md)） |
| | `make check` | 运行 C 核心单元测试（另支持 `make asan`、`make tsan`、`make debug`） |
| **交付打包** | `make pkg-deb` / `make pkg-rpm` | 构建 Debian 12 `.deb` / EL9 `.rpm` 安装包（输出至 `dist/`，自动内置 UI2） |
| | `make pkg-tar` | 构建通用 Linux 离线包（`dist/nsbc-<ver>-linux-<arch>.tar.gz`） |
| | `make pkg-docker` | 构建生产运行镜像（宿主机防火墙集成版使用 `make pkg-docker-hostfw`） |

> 兼容提示：历史快捷命令 `make web` / `make build-acme` 仍保留，会在编完边车后将 `nsbc-web` 与 `static/` 复制到项目根目录。

---

## 贡献指南

欢迎贡献代码。提交 PR 前请确认：

1. 运行 `./configure && make -j$(nproc)` 和 `make check`，所有测试通过。
2. 解析器 / 传输层改动请跑 `make asan check` 和 `make tsan check`，无泄漏、无 race。
3. 遵循现有 C 风格 —— 4 空格缩进、`snake_case` 命名、公共 API 写 Doxygen 风格注释。
4. 新模块必须在 `*.c` 中声明 `NSBC_MOD()`；若被 `b2bua.c` 或信令核心直接调用，还需在 configure 脚本的 `HARD_STATIC` 里加入。
5. 大功能请先开 issue —— 维护者喜欢尽早讨论设计。

---

## 许可证

NSBC 基于 **Apache License 2.0** 发布，详见 [LICENSE](LICENSE)。

**版权所有 © 2024-2026 李浩** · 上海宁卫信息技术有限公司 · 1354608370@qq.com

`3rd/` 下 vendored 第三方依赖保留其自有许可证：
- `bcg729` —— GNU LGPL v2.1（见 `3rd/bcg729/LICENSE`）
- `cJSON` —— MIT（见 `3rd/cjson/LICENSE`）

---

## 致谢

- **bcg729** —— 开源 G.729 Annex B 编解码，内嵌于 `3rd/bcg729/`
- **cJSON** —— 轻量 JSON 解析器，内嵌于 `3rd/cjson/`
- **libsrtp** —— Cisco 的 SRTP 参考实现
- **OpenSSL** —— TLS + DTLS + 密码学原语
- **FreeSWITCH** —— 模块管理器和配置布局的灵感来源（无隶属关系）
- **PJSIP** —— SIP 事务状态机设计的灵感来源（未使用其代码）
- **Homer / HEPv3** —— `hep` 模块使用的开源抓包协议
