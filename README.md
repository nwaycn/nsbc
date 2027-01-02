<div align="center">
  <img src="docs/assets/nsbc-logo.svg" alt="NSBC Logo" width="104" height="104" />

  <h1>NSBC</h1>

  <p><strong>The All-in-One SIP Powerhouse</strong></p>

  <p>
    SBC security, PBX features, and SIP proxy performance — unified in a single daemon.
  </p>

  <p>
    <a href="https://github.com/nsbc/nsbc/actions"><img src="https://img.shields.io/github/actions/workflow/status/nsbc/nsbc/ci.yml?branch=main&style=flat-square&logo=githubactions&logoColor=white" alt="Build Status" /></a>
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-Apache%202.0-5E6AD2?style=flat-square" alt="License" /></a>
    <a href="https://en.cppreference.com/w/c/11"><img src="https://img.shields.io/badge/Core-C11-3E47A8?style=flat-square&logo=c&logoColor=white" alt="C11" /></a>
    <a href="https://www.rust-lang.org/"><img src="https://img.shields.io/badge/Sidecar-Rust-DEA584?style=flat-square&logo=rust&logoColor=white" alt="Rust" /></a>
    <a href="https://github.com/nsbc/nsbc/pulls"><img src="https://img.shields.io/badge/PRs-welcome-007A53?style=flat-square" alt="PRs Welcome" /></a>
  </p>

  <p>
    <strong>English</strong> · <a href="README_CN.md">简体中文</a>
  </p>

  <p>
    <a href="#quick-start">Quick Start</a> ·
    <a href="docs/cookbook.md">Cookbook</a> ·
    <a href="docs/architecture.md">Architecture</a> ·
    <a href="docs/call-flows.md">Call Flows</a> ·
    <a href="docs/user-guide.md">User Guide</a>
  </p>
</div>

---

<details>
<summary><strong>Table of Contents</strong></summary>

- [Architecture Overview](#architecture-overview)
  - [System Architecture](#system-architecture)
  - [B2BUA Call Flow](#b2bua-call-flow)
- [Key Features](#key-features)
- [Capability Deep Dive](#capability-deep-dive)
- [System Requirements](#system-requirements)
- [Quick Start](#quick-start)
  - [1. Install dependencies (Debian/Ubuntu)](#1-install-dependencies-debianubuntu)
  - [2. Clone, configure and build](#2-clone-configure-and-build)
  - [3. Build nsbc-web (Rust sidecar)](#3-build-nsbc-web-rust-sidecar)
  - [4. Obtain a Digital TLS Certificate (Optional but Recommended)](#4-obtain-a-digital-tls-certificate-optional-but-recommended)
    - [4.1 Install `acme.sh`](#41-install-acmesh)
    - [4.2 Issue a Certificate](#42-issue-a-certificate)
    - [4.3 Deploy the Certificate](#43-deploy-the-certificate)
  - [5. Run](#5-run)
  - [6. Debian package deployment](#6-debian-package-deployment)
  - [7. Open and test](#7-open-and-test)
- [For the management platform, the default database uses SQLite. The account is admin:Admin123, and you can access the management platform at https://:443.](#for-the-management-platform-the-default-database-uses-sqlite-the-account-is-adminadmin123-and-you-can-access-the-management-platform-at-https443)
- [Configuration](#configuration)
- [Web Management Console](#web-management-console)
- [Architecture](#architecture)
  - [Core Components](#core-components)
  - [Module System](#module-system)
    - [mod.load — The Dynamic Module Manifest](#modload--the-dynamic-module-manifest)
- [Module List](#module-list)
  - [Statically linked (built into `nsbcd`)](#statically-linked-built-into-nsbcd)
  - [Dynamically loaded (`mod_*.so`)](#dynamically-loaded-mod_so)
- [Observability](#observability)
  - [Prometheus metrics](#prometheus-metrics)
  - [Structured logging](#structured-logging)
  - [HEPv3 capture](#hepv3-capture)
- [API Reference](#api-reference)
  - [`nsbc_cli` (local Esl/JSON-RPC)](#nsbc_cli-local-esljson-rpc)
  - [Web management API](#web-management-api)
- [Performance Benchmarks](#performance-benchmarks)
- [Roadmap](#roadmap)
- [Developer Guide](#developer-guide)
- [Contributing](#contributing)
- [License](#license)
- [Acknowledgements](#acknowledgements)

</details>

---

## Architecture Overview

### System Architecture

```mermaid
graph TD
    subgraph External
        Phone[SIP Phone<br/>UDP/TCP/TLS]
        WebRTC[WebRTC Client<br/>DTLS-SRTP]
        PSTN[PSTN Gateway]
        Trunk[SIP Trunk]
        Admin[Operator]
    end

    subgraph NSBCD["nsbcd (C daemon — single binary)"]
        subgraph Transport
            TP[UDP/TCP/TLS Listener<br/>src/net/]
            WSL[WebSocket Listener<br/>ws_listener.c]
        end

        subgraph Core
            RE_MGR[Reactor Manager<br/>reactor_manager.c]
            direction LR
            RE0["reactor[0]<br/>(main thread)"]
            RE1["reactor[1]<br/>(pthread)"]
            RE2["reactor[N-1]<br/>(pthread)"]
            RE_MGR --> RE0
            RE_MGR --> RE1
            RE_MGR --> RE2
            WK[Worker Pool<br/>worker.c<br/>min→max dynamic scale]
            SIP[SIP Transaction Stack<br/>sip_txn.c / sip_transport.c]
            B2B[B2BUA Engine<br/>b2bua.c]
        end

        subgraph Media
            MB[Media Bridge<br/>media_bridge.c]
            BR[Bridge / Bug<br/>media_bug.c]
            DS[DTLS-SRTP<br/>dtls_srtp.c]
            JIT[Jitter Buffer + VAD]
            CE["Conference Engine<br/>conf_engine.c<br/>audio mix + video SFU/MCU"]
        end

        subgraph Registrar
            LOC[Location DB<br/>location_db.c]
            REGN[Registrar<br/>registrar.c]
        end

        subgraph Modules[Mod System]
            STATIC["Built-in (statically linked)"]
            DYN["mod_*.so (dlopen)"]
        end

        subgraph Observability
            OBS[obs_control / metric_reg]
            HEP[HEPv3 Sink]
        end
    end

    subgraph WEB["nsbc-web (Rust sidecar)"]
        AX[Axum / Tokio]
        DB[(SQLite/Postgres)]
        SPA[Embedded SPA]
        CTRL[UDS/Esl Client]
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

    %% === Reactor ↔ Worker interaction ===
    RE_MGR -->|"wpool_submit_any<br/>CDR flush offload<br/>reactor never blocks on I/O"| WK

    Admin -.->|HTTPS 8443| AX
    AX --> SPA
    AX --> CTRL
    CTRL -.->|UDS / Esl| OBS
    AX --> DB
```

### B2BUA Call Flow

```mermaid
sequenceDiagram
    participant A as Caller (UA-A)
    participant NS as nsbcd
    participant B as Callee (UA-B)

    A->>NS: INVITE (sips:alice@nsbc)
    NS->>NS: security_guard / topo_hide
    NS->>NS: dialplan_route (dialplan module)
    NS->>NS: registrar_lookup
    NS->>B: INVITE (rewritten RURI)
    B->>NS: 180 Ringing
    NS->>A: 180 Ringing (translated)
    B->>NS: 200 OK (SDP offer)
    NS->>NS: media_bridge_establish (DTLS-SRTP keying)
    NS->>A: 200 OK (mangled SDP, anchored media)
    A->>NS: ACK
    NS->>B: ACK
    Note over A,B: RTP/SRTP flows through nsbcd (media anchoring)
    B->>NS: BYE
    NS->>A: BYE
    NS->>NS: recording_commit / billing_cdr
```

---

## Key Features

- **Hand-built SIP stack** — Not PJSIP, not Sofia-SIP, not reSIProcate. Every parser, transaction state machine, and B2BUA loop is written from scratch in C11 for auditability and predictable performance.
- **Three roles, one daemon** — SBC security, full-featured PBX (dialplans, IVR, voicemail, ACD queues), and high-performance SIP proxy share the same codebase and configuration.
- **Media anchoring with DTLS-SRTP** — OpenSSL-backed DTLS-SRTP keying, libsrtp2 media encryption, jitter buffering, VAD, and T.38 fax pass-through.
- **True B2BUA, not proxy** — Every call is terminated and re-originated. Built-in topology hiding, DoS protection, and fraud detection live at the signaling layer.
- **Custom module system** — Compile-time selection via `./configure`, with both statically-linked built-ins and dynamically-loaded `.so` modules. FreeSWITCH-inspired but without the bloat.
- **WebRTC ready** — Integrated STUN/TURN/ICE handling, WebSocket transport, DTLS fingerprint verification. DTLS-SRTP is terminated inside nsbcd, so browser legs (including conference legs) mix natively with SIP endpoints.
- **Built-in conferencing** — Up to 32 members per room with audio mixing, plus three video modes: SFU passthrough, active-speaker floor, and MCU multi-party layout (max 9 cells). Room type (`voice` / `sfu` / `mcu`) switches at runtime without hanging up or re-INVITE.
- **IVR and call flows** — Tree-based multi-level IVR menus, digit collection with HTTP/webhook lookup, prompt playback, ringback and failover — all configurable from the web console.
- **ACD call center** — Agent pools, queue management, skills-based routing (REQUIRED at build time).
- **Recording & billing** — Per-channel WAV / G.729 recording and WAL-based CDR with rating hooks.
- **AI dialog module** — Optional ASR/TTS pipeline (Whisper + ElevenLabs via cURL) for real-time voice AI (feature-gated).
- **Hundreds of tests** — Unit tests under `tests/unit/` covering parser, transaction, transport, and module lifecycles. ASan/TSan/UBSan build variants.

---

## Capability Deep Dive

The bullets above say *what* NSBC does. This section says *how deep you can go* — each
subsystem below exposes a protocol-level surface you can drive from your own code, not just
a UI toggle.

| Subsystem | Depth you actually get | Entry point |
|-----------|------------------------|-------------|
| **Event Socket (ESL)** | FreeSWITCH-compatible wire protocol (`auth` → `event plain\|json` → `api` / `bgapi`). 16 event classes including `CHANNEL_BRIDGE`, `PLAYBACK_START/STOP`, `BACKGROUND_JOB`, `CDR`. Dual transport: TCP `:8021` for remote clients, `esl.sock` for local root-free auth. Source-IP CIDR allowlist (`esl.allow_ips`). | [tools/ESL_USAGE.md](tools/ESL_USAGE.md) |
| **External routing (`ext_http`)** | `mod_xml_curl`-style decision service. Rule-level `target=external:<url>` **replaces the next hop synchronously** (200 ms budget, fail-closed); chain-level `{"app":"ext_http"}` instead tags the call via channel variables (`skip` / `wait` modes). Shared 128-slot TTL cache keyed by `FNV1a(url):prefix`, so a warm cache costs zero network. | [tools/EXT_HTTP.md](tools/EXT_HTTP.md) |
| **IVR** | Multi-level node tree with 7 action types (`submenu` / `collect` / `transfer` / `play` / `voicemail` / `http` / `hangup`), per-node `initial_timeout_s`, `interdigit_timeout_s`, `max_retries`, plus `timeout_action` / `invalid_action` fallbacks. The `http` action can resolve the transfer target at dial time. | `ivr_menus.nodes_json` |
| **ACD queue** | 4 ring strategies (`ringall` / `leastrecent` / `roundrobin` / `fewestcalls`), per-queue `max_wait_sec`, `wrap_time_s`, required skills, overflow target, MoH, and weighted members. | `queues` table, `target=queue:<name>` |
| **AI voice** | C-side `mod_ai_dialog` (RTP + 800 ms VAD pre-roll, 8 kHz/16-bit canonical, external VAD cut mode) + Go `ai_agent` (ASR→LLM→TTS over SSE and `/ws/ai-media`) + `ai_agent_cpm` for MiniCPM-o 4.5 full-duplex. Dial `9999` from any extension. | [examples/event_client/go/ai_agent/](examples/event_client/go/ai_agent/) |
| **Conference** | 32-way audio mix; three video modes (`sfu` passthrough / `floor` active-speaker / `mcu` up to 9 cells); **room type hot-switch without hangup or re-INVITE**; PIN + moderator PIN, `wait_for_moderator`, join/leave announcements, per-room recording. | `nsbc_cli conference <room>@<profile> ...` |
| **Dialplan applications** | 20+ applications composed in one `app_chain` JSON array: `answer`, `pre_answer`, `ringback`, `playback` (wav/mp3/mp4 → PCM → negotiated codec), `endless_playback`, `post_playback`, `play_and_get_digits`, `record`, `transfer`, `att_xfer`, `park`, `conference`, `ivr`, `echo`, `gentones`, `set`, `sleep`, `uuid_break`, `ai`, `ext_http`. | rule `app_chain` |
| **Billing & recording** | Amounts quoted in ¥ end-to-end (integer storage internally), rate plan bound to the billing account, WAL-backed CDR with per-leg snapshots, SIPREC plus wav/mp3/opus/mp4. | `billing` / `recording` modules |

**ESL — drive a call from any language:**

```text
$ python tools/esl_client.py --host 10.0.0.80 --port 8021 --password <esl.password>
esl> event plain CHANNEL_CREATE CHANNEL_ANSWER CHANNEL_BRIDGE CHANNEL_HANGUP CDR
+OK
esl> api originate {sched_hangup=30}user/1005 &bridge(user/1004)
+OK dispatched call_id=...
```

**ext_http — your service decides where the call goes:**

```json
{"action":"allow","target":"extension:1001","dst":"1001"}
{"action":"deny","cause":"603"}
{"action":"allow","vars":{"route_group":"rg_promo"}}
```

Runtime control without restart: `nsbc_cli ext_http stats | flush | url <http://...>`.

**IVR — one node of a tree (stored as `nodes_json`):**

```json
{"name":"main","prompt":"ivr/welcome.wav","initial_timeout_s":5,"interdigit_timeout_s":3,"max_retries":3,
 "choices":[{"key":"1","act":"submenu","arg":"sales"},{"key":"2","act":"transfer","arg":"1001"}],
 "timeout_action":{"act":"play","arg":"ivr/timeout.wav"},
 "invalid_action":{"act":"play","arg":"ivr/invalid.wav"}}
```

**ACD queue — weighted members and overflow:**

```json
{"ring_strategy":"fewestcalls","max_wait_sec":600,"wrap_time_s":30,
 "require_skill":"sales","overflow":"queue:sales2","moh_sound":"default",
 "members_json":"[{\"extension\":\"2000\",\"weight\":10,\"enabled\":true}]"}
```

**Conference — hot-switch video mode mid-call:**

```bash
nsbc_cli conference board@default list                  # members, moderator, video mode
nsbc_cli conference board@default set room_type mcu     # voice ↔ sfu ↔ mcu, no re-INVITE
nsbc_cli conference board@default mute 1003
nsbc_cli conference board@default dial uri sip:1004@10.0.0.25
```

---

## System Requirements

| Component         | Minimum Version | Notes |
|-------------------|-----------------|-------|
| OS                | Linux x86_64    | kernel 4.15+; no Windows/macOS support yet |
| GCC               | 8+              | required `-Werror -std=gnu99` build |
| Rust toolchain    | stable          | only for `web/` sidecar; C core builds without Rust |
| OpenSSL           | 3.0.0+          | SIP TLS + DTLS-SRTP (hard requirement, not optional, chrome required) |
| libsrtp           | 2.x             | media encryption (hard requirement) |
| libpcre2          | 8+              | dialplan regex |
| libedit           | -               | optional, for interactive `nsbc_cli` |
| bcg729            | vendored        | G.729 Annex B codec (shipped under `3rd/`) |


---

## Quick Start

### 1. Install dependencies (Debian/Ubuntu)

```bash
apt-get update && apt-get install -y \
    build-essential pkg-config git cmake \
    libssl-dev libsrtp2-dev libpcre2-dev libedit-dev \
    libsqlite3-dev libpq-dev libmysqlclient-dev libopus-dev \
    libavcodec-dev libavutil-dev libswresample-dev libswscale-dev pkg-config



# Rust toolchain (for nsbc-web sidecar)
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
source $HOME/.cargo/env

# Optional: sipp for SIP stress testing
apt-get install -y sipp

# Node.js (for UI2 Vue3 + Vite frontend, Node 22 LTS recommended)
curl -fsSL https://deb.nodesource.com/setup_22.x | sudo -E bash -
sudo apt-get install -y nodejs

# Docker (CE engine + buildx + compose plugin)
sudo apt-get install -y ca-certificates curl gnupg lsb-release

sudo mkdir -p /etc/apt/keyrings
curl -fsSL https://mirrors.aliyun.com/docker-ce/linux/debian/gpg \
    | sudo gpg --dearmor -o /etc/apt/keyrings/docker.gpg

echo \
  "deb [arch=$(dpkg --print-architecture) signed-by=/etc/apt/keyrings/docker.gpg] \
https://mirrors.aliyun.com/docker-ce/linux/debian $(lsb_release -cs) stable" \
  | sudo tee /etc/apt/sources.list.d/docker.list > /dev/null

# ★ must refresh after adding a new repo, otherwise apt cannot find docker-ce
sudo apt-get update
sudo apt-get install -y docker-ce docker-ce-cli containerd.io \
                        docker-buildx-plugin docker-compose-plugin

# --- OPTIONAL: registry mirror for users in mainland China ---
# Replace <your-mirror-id> with the Aliyun accelerator id from your Aliyun console.
# Skip this block if you are outside China (default Docker Hub is fine).
sudo mkdir -p /etc/docker
sudo tee /etc/docker/daemon.json > /dev/null <<-'EOF'
{
  "registry-mirrors": ["https://<your-mirror-id>.mirror.aliyuncs.com"]
}
EOF
sudo systemctl daemon-reload

# Auto-start on boot
sudo systemctl enable --now docker

# Post-install: allow current user to run docker without sudo
# (log out and back in, or run `newgrp docker`, for the group change to take effect)
sudo usermod -aG docker $USER
```

### 2. Clone, configure and build

```bash
git clone https://github.com/nsbc/nsbc.git
# China mirror: git clone https://gitee.com/nwaycn/nsbc.git

cd nsbc

chmod +x configure

./configure                 # scans src/, reads conf/modules.conf

# Optional: ./configure --without-modules=hello,ai_dialog
# Optional: ./configure --prefix=/opt/nsbc

make -j$(nproc)
```

> **Docker development mode**: `nsbcd` is a Linux-only binary (it needs `epoll`,
> `eventfd`, `accept4`), and the core and the Rust web sidecar talk to each other over
> Unix Domain Sockets — so both have to live in the same OS namespace. That is why the
> container *is* our development environment, not merely a packaging format:
> `./scripts/dev/docker.sh up` (or `make dev-docker`) → `https://127.0.0.1:8443`.

### 3. Build nsbc-web (Rust sidecar)

```bash
cd web

rm Cargo.lock # let each toolchain pick its own dependency versions

make vendor

make build-acme
# This copies static/ (including UI2) and target/release/nsbc-web to the parent directory automatically
cd ..
```

> **Modern WebUI (UI2) note**: UI2 sources live in `web/ui2/` and compile to `web/static/ui2/` (gitignored).
> - Docker (`make dev-docker`), `make pkg-deb`, `make pkg-rpm`, and `make pkg-tar` build UI2 automatically — nothing extra required.
> - For bare-metal development, run `make build-core` / `make build-sidecar` to work on the backend without touching the frontend; run `make build-webui` when updating the UI (works even without Node installed if Docker is available), or `make build` to compile all three. See [web/ui2/README.md](web/ui2/README.md) for a 1-minute guide.

### 4. Obtain a Digital TLS Certificate (Optional but Recommended)

By default, `nsbc-web` generates a self-signed TLS certificate on first startup. For production use, replace it with a trusted certificate from Let's Encrypt using `acme.sh`.

#### 4.1 Install `acme.sh`

```bash
# Install acme.sh (automatically sets up a cron job for renewal)
curl https://get.acme.sh | sh

# Or install manually
wget -O - https://get.acme.sh | bash

# Verify the installation
acme.sh --version
```

#### 4.2 Issue a Certificate

```bash
# Issue a certificate using the Let's Encrypt staging server
# (Use https://acme-v02.api.letsencrypt.org/directory for production certificates)
acme.sh --issue \
  --domain nsbc.opensips.net.cn \
  --server https://acme-staging-v02.api.letsencrypt.org/directory \
  --standalone
```

| Parameter | Description |
|---|---|
| `--issue` | Issue a new certificate |
| `--domain <domain>` | The domain name to issue the certificate for |
| `--server <URL>` | The ACME server to use (staging for testing, production for real certs) |
| `--standalone` | Use standalone mode (starts a temporary HTTP server on port 80 for domain validation) |

#### 4.3 Deploy the Certificate

After the certificate is issued, copy the generated `cert.pem` and `key.pem` files into your NSBC TLS directory (e.g., `$NSBC/tls/`):

```bash
# Check the contents of the tls directory
ls -l tls
# -rw-r--r-- 1 root root 652 Oct 28 10:17 cert.pem
# -rw------- 1 root root 241 Oct 28 10:17 key.pem
```

Make sure to configure `nsbc-web` to use these certificates instead of the self-signed ones.

### 5. Run

```bash
# nsbc-web MUST start FIRST — it auto-creates SQLite DB and self-signed TLS cert
nohup ./nsbc-web &
sleep 3

# Then start nsbcd
nohup ./nsbcd &
```

> **Runtime account**: the core and the sidecar must run under the **same**
> account — the sidecar connects to the core over UDS, and the core drops
> frames from a mismatched peer (the sidecar then pulls no configuration and
> the core receives no commands). Production deployments use the dedicated
> `nsbc` system account (no login shell); see
> [Debian package deployment](#debian-package-deployment) and
> `packaging/tarball/install.sh` (shipped inside the offline tarball). `nsbc_cli` talks to the core control socket
> `/run/nsbc/control.sock` (0600, owned by the service account), so run it as
> root or as that account.

### 6. Debian package deployment

The repo ships a standard `debian/` packaging tree that produces an installable
`.deb`:

```bash
# Build (dpkg-buildpackage inside a container — the C core is Linux-only,
# so this also works from macOS)
make deb              # amd64
make deb ARCH=arm64   # arm64
# artifact: dist/nsbc_1.0.0-1_amd64.deb

# Install
sudo apt install ./dist/nsbc_1.0.0-1_amd64.deb
```

After installation:

| Item | Location |
|------|----------|
| Core `nsbcd` | `/usr/lib/nsbc/nsbcd` |
| Dynamic modules | `/usr/lib/nsbc/mod/` |
| Sidecar `nsbc-web` | `/usr/lib/nsbc/nsbc-web` |
| Ops CLI | `/usr/lib/nsbc/nsbc_cli` |
| Config | `/etc/nsbc/nsbc.yaml` |
| Runtime account | `nsbc` (system account, no login shell) |
| systemd units | `nsbcd.service`, `nsbc-web.service` |

```bash
systemctl status nsbcd nsbc-web
journalctl -u nsbcd -u nsbc-web -f
```

### 7. Open and test

Open `https://<your-ip>:443/webrtc.html` in your browser.
Register with default extensions:

| Field | Value |
|-------|-------|
| Username | 1000 – 1019 |
| Password | `876876` |
| Realm | `nsbc.local` |

Two registered extensions (e.g. `1001` and `1002`) can call each other directly.

If you're using an IP phone or softphone, you'll need to fill in similar settings. Specifically for tools like MicroSIP that require a domain, enter nsbc.local. Otherwise, you need to change the default domain to your current machine's IP address.
For the management platform, the default database uses SQLite. The account is admin:Admin123, and you can access the management platform at https://:443.

### 8. Build & run ai_agent (optional voice AI dialog)

`ai_agent` is a standalone Go process under `examples/event_client/go/ai_agent/` that
runs the realtime ASR → LLM → TTS voice pipeline. It subscribes to `nsbc-web` over SSE
and joins the C-side `mod_ai_dialog` RTP stream over WebSocket — `nsbcd`, `nsbc-web`,
and `ai_agent` are three decoupled binaries.

> **Entry point**: deploy with `cmd/agent` (multi-tenant commercial build). The legacy
> root `main.go` is a demo stub only and is not used in production.

#### 8.1 Prerequisites

| Component | Notes |
|-----------|-------|
| Go ≥ 1.22 | Build-time only; the binary is statically linked |
| PostgreSQL ≥ 14 + pgvector | Persists sessions, flows, number pools |
| ASR/TTS backend | Defaults to local `nway-asr-tcp :8089` / `nway-tts-tcp :8090`; switchable to mock / ollama |
| `nsbc-web` already running | SSE subscription + `/ws/ai-media` handshake |

#### 8.2 Build (on the Linux host — do not cross-compile from Windows)

```bash
cd /home/github/nsbc/examples/event_client/go
/opt/go/bin/go build -o /home/github/nsbc/ai_agent_daemon ./ai_agent/cmd/agent/
```

`ai_agent_daemon` is a single static binary you can scp to any Linux host.

#### 8.3 Write `config.ini`

A template lives at `examples/event_client/go/ai_agent/config.ini`. Minimum required keys:

```ini
[pg]
dsn = postgresql://postgres:PASSWORD@127.0.0.1:5432/nsbc_agent?sslmode=disable

[jwt]
secret = <at least 32 random bytes; openssl rand -hex 32>

[tenant]
config_dir = /home/github/nsbc/examples/event_client/go/config/tenants

[http]
listen = :18080              # Admin API port

[nsbc]
api_base = https://127.0.0.1:443
api_token = nsbc_live_<...>  # ★ must be a row from db/web.db ext_api_keys with scope=admin
                              #   otherwise /ws/ai-media returns 401 and the call is BYE'd within 16 ms

[providers]
asr_driver = nway
asr_addr = 127.0.0.1:8089
llm_driver = mock            # verify the audio loop first, then switch to ollama / deepseek
llm_addr = http://127.0.0.1:11434/api/chat
llm_model = qwen2.5:7b
tts_driver = nway
tts_addr = 127.0.0.1:8090

[call]
barge_in_rms = 2000
asr_dump_dir = /home/github/nsbc/logs/asr_dump   # empty = disabled
```

> **Precedence**: CLI flags > `config.ini` > `agent.yaml` (viper) > code defaults.
> Restart `ai_agent_daemon` after editing `config.ini`.

#### 8.4 systemd unit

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

#### 8.5 Common pitfalls

| Symptom | Root cause | Fix |
|---------|-----------|-----|
| Call BYE'd within 16 ms | Legacy `dist/ai_agent-linux-amd64` is still grabbing calls alongside the new daemon | Keep only the systemd-managed `ai_agent_daemon`; kill the old binary |
| `/ws/ai-media` handshake 401 | `api_token` is not a row in `db/web.db` `ext_api_keys` | Use `sqlite3 db/web.db "SELECT key FROM ext_api_keys WHERE scope='admin'"` |
| CPU spikes to 200 % after a call | `sse_gateway.go` playLoop busy-polls a closed channel (fixed on main) | Pull latest code and rebuild |
| Noise in `asr_dump/*.wav` | C-side `cmd_ai_get_rx` truncated 4096-byte replies to an odd byte count (fixed on main) | Rebuild `nsbcd` |

---

## Configuration

`nsbcd` reads a single YAML config file (`configs/nsbc.yaml` by default, overridden with `-c /path/to/nsbc.yaml`).

Key sections:
- `sip.profiles` — listen IP/port, TLS, WebSocket
- `media` — RTP port range, DTLS certs, SRTP defaults
- `modules.enable` / `modules.disable` — runtime override of which built-in / `.so` modules to load
- `dialplan` — dialplan rules and applications
- `security` — blacklists, rate limits, auto-ban thresholds
- `ha` — high-availability heartbeat settings
- `web` — UDS socket path for `nsbc-web` sidecar

> Full configuration reference: see [User Guide §5 Configuration](docs/user-guide.md#5-configuration). For the complete default config schema, see [`configs/nsbc.yaml`](configs/nsbc.yaml).

---

## Web Management Console

The web console is a **separate Rust sidecar** (`web/` directory). It does not run inside `nsbcd`.

```bash
cd web
make build-acme
cd .. && ./nsbc-web  # removed it to ../. with makefile ,binds HTTPS on :443
```

The sidecar:
- Connects to `nsbcd` over a Unix domain socket (Esl/JSON-RPC)
- Reads/writes SQLite (or PostgreSQL/MySQL) — **this is the only database layer in the project**
- Serves an embedded SPA (no Node.js runtime required)
- Uses rustls for HTTPS; can auto-generate self-signed certificates on first run

Open `https://<host>:443` in your browser.

---

## Architecture

### Core Components

| Path            | Purpose |
|-----------------|---------|
| `src/sip/`      | SIP transaction engine, B2BUA, digest auth, session timer, REFER, TOPO hide |
| `src/media/`    | RTP bridge, DTLS-SRTP, jitter buffer, VAD, DTMF, mixer, T.38 fax, media FEC |
| `src/media/conf/` | Conference engine — audio mixing, video SFU / floor / MCU, room hot-switch |
| `src/registrar/`| Location DB + REGISTER transaction management |
| `src/mod/`      | Module implementations (one directory per module) |
| `src/oam/`      | Operations & maintenance: Esl server, observability, control commands |
| `src/net/`      | UDP/TCP/TLS/WebSocket listeners, cert management, TCP pool |
| `src/mem/`      | Memory arena, slab allocator, RCU, ring buffer, shared memory segments |
| `src/core/`     | `main.c`, reactor, worker pool, module manager, event bus, config loading |
| `src/ha/`       | High-availability heartbeat & role gating |
| `src/ssl/`      | OpenSSL glue |
| `src/parse/`    | SIP/SDP/RTP/XML parsers |
| `src/base/`     | Logging, timer wheel, clock, tracing |

### Module System

NSBC has a two-tier module model:

1. **Statically linked (built-in)** — REQUIRED, CALL_PATH, or EARLY-level modules are linked directly into `nsbcd`. These are the modules the signaling core makes direct function calls to (e.g., `b2bua.c` unconditionally calls `security_blacklist_check()`).
2. **Dynamically loaded (`mod_*.so`)** — Everything else is compiled as `-shared -fPIC` and loaded via `dlopen()` at startup. The module manager reads `mod.load` (one filename per line, **no paths**) and resolves symbols.

#### mod.load — The Dynamic Module Manifest

`mod.load` is the sole manifest controlling which `.so` files nsbcd loads. **It always lives in the same directory as the `.so` files**, not with the `nsbcd` binary itself. The module manager derives the dlopen base dir from `dirname(mod.load)`, so mod.load entries are bare filenames:

```
mod_codecs.so
mod_av.so
mod_cachedb.so
```

**Where mod.load lives at each stage:**

```
configure stage:
  build/mod/mod.load          ← configure writes here (L665-677 of configure)

make stage:
  ./mod/mod.load              ← POST_BUILD_COPY copies build/mod → ./mod
  ./mod/mod_*.so              ← alongside the .so files
  ./nsbcd                     ← exe_dir = dirname(/proc/self/exe) = ./

install stage (make install PREFIX=/usr/local):
  /usr/local/lib/nsbc/mod_*.so
  /usr/local/etc/nsbc/mod/mod.load     ← install copies $(BUILD)/mod/mod.load
```

**nsbcd reads mod.load from 5 candidate paths** (checked in order, first hit wins):

1. `exe_dir/mod/mod.load` — install/binary deployment (exe_dir = dirname of nsbcd binary)
2. YAML `core.mods_load_path` — explicit override in `nsbc.yaml`
3. `build/mod/mod.load` — in-tree build (relative to cwd)
4. `build/mod.load` — legacy flat location
5. `/etc/nsbc/mod/mod.load` — system install

**HARD_STATIC forced promotion** — modules the main binary hard-depends on (e.g., `signaling`, `security`, `dialplan`, `oam`) are **always** static regardless of configure results. They are never in mod.load.

At **configure time** the script scans every `.c` file for `NSBC_MOD_CAT()` / `NSBC_MOD0_CAT()` registrations, validates dependencies, assigns each module to STATIC or DYNAMIC, and generates both:
- `.config/config.mk` — Makefile include with source lists
- `src/core/builtin_modules.gen.inc` — C file listing static modules
- `build/mod/mod.load` — dynamic module manifest (one `.so` filename per line)

At **build time**, the Makefile honors `HARD_STATIC` overrides and ensures the C core is built with `-DNSBC_NO_DB_MODULE` (see [Performance Constraints](#architecture)). After linking, the **`sync-mod` phony target** (executed unconditionally on every `make all`) rsyncs `build/mod/` → `./mod/` so nsbcd can dlopen without an install step. `mod.load` is always alongside the `.so` files — **never** in the same directory as the `nsbcd` binary.

---

## Module List

### Statically linked (built into `nsbcd`)

| Module       | Directory / File                | Description |
|--------------|---------------------------------|-------------|
| `signaling`  | `src/sip/`                      | SIP B2BUA core — transactions, INVITE/REGISTER handlers, SIP stack |
| `oam`        | `src/oam/`                      | Operations & maintenance — control commands, metrics, Esl server |
| `endpoints`  | `src/mod/endpoints/`            | Endpoint registration, HA1 credential validation |
| `agent_pool` | `src/mod/callcenter/agent.c`    | ACD agent pool |
| `queue`      | `src/mod/callcenter/queue.c`   | ACD queue management |
| `dbal`       | `src/db/dbal_module.c`          | Database abstraction layer (no actual SQLite calls — architecture constraint) |
| `hep`        | `src/media/bridge/hep_sink.c`   | HEPv3 probe / capture sink |
| `security`   | `src/mod/security/`            | Topology hiding, blacklist, DoS protection, auto-ban |
| `dialplan`   | `src/mod/dialplans/`           | Dialplan routing, digitmap, emergency, route table |
| `outreg`     | `src/mod/outbound_reg/`        | Outbound SIP trunk registration |
| `billing`    | `src/mod/billing/`             | CDR, rating, WAL persistence |
| `recording`  | `src/mod/recording/` + `src/media/rec/` | Media recording, SIPREC |
| `applications`| `src/mod/applications/`        | IVR (tree menus, collect-finish, HTTP/webhook), voicemail, ring group, conference, call control |
| `media_bug`  | `src/media/bridge/media_bug.c` | Media Bug — passive audio tap for monitoring |
| `ha`         | `src/ha/`                       | HA heartbeat, active/standby role gating |

### Dynamically loaded (`mod_*.so`)

| Module          | Directory / File               | Description |
|-----------------|--------------------------------|-------------|
| `codecs`        | `src/mod/codecs/` + vendored `3rd/bcg729/` | G.711 (ulaw/alaw), G.729 Annex B codec registration |
| `playback`      | `src/mod/playback/` + `src/media/play/player.c` | FreeSWITCH-style WAV playback (playback / playback_loop / playback_chain) |
| `presence`      | `src/mod/presence/`            | Presence / BLF |
| `cachedb`       | `src/mod/cachedb/`             | Cache abstraction backend |
| `asr_tts`       | `src/mod/asr_tts/`             | ASR/TTS interface (AI pipeline hook) |
| `formats`       | `src/mod/formats/`             | Media format negotiation |
| `event_handlers`| `src/mod/event_handlers/`      | Event hook dispatch |
| `ai_dialog`     | `src/mod/ai_dialog/`           | Real-time AI voice dialog (requires libcurl for Whisper/ElevenLabs) |
| `hello`         | `src/mod/hello/`               | Example / teaching module (disabled by default) |
| `av`            | `src/mod/av/`                  | FFmpeg-backed codec transcoding (stub mode if FFmpeg not found) |

> **Architecture constraint:** The C core (`nsbcd`) has **zero runtime database dependency**. Any SQLite/Postgres access happens only in the Rust `nsbc-web` sidecar. The `dbal` module is present but calls are stubbed out with `#ifdef NSBC_WITH_SQLITE` guards that are always off.

---

## Observability

### Prometheus metrics

An embedded exporter serves metrics on `http://127.0.0.1:9100/metrics` (configurable). Exported series include:

| Metric | Type | Description |
|--------|------|-------------|
| `nsbc_sessions_active` | Gauge | Currently active B2BUA calls |
| `nsbc_calls_total` | Counter | Total calls since start, labeled by disposition |
| `nsbc_calls_per_second` | Gauge | 1-second window CPS |
| `nsbc_registrations_active` | Gauge | Active REGISTER contacts |
| `nsbc_rtp_packets_total` | Counter | RTP packets bridged, labeled by SSRC |
| `nsbc_transactions_inflight` | Gauge | SIP transactions in-flight |
| `nsbc_dlopen_mods_loaded` | Gauge | Number of `.so` modules loaded |

### Structured logging

`nsbcd` writes structured log lines (JSON or plain, switchable via config) with `trace_id` propagation across SIP transactions. Log levels: `DEBUG`, `INFO`, `WARN`, `ERR`.

### HEPv3 capture

If the `hep` module is loaded, SIP + RTP + DTLS handshake traffic can be mirrored to a HEPv3 collector (Homer / sngrep / heplify-server) for deep packet inspection.

---

## API Reference

### `nsbc_cli` (local Esl/JSON-RPC)

The `nsbc_cli` utility communicates with `nsbcd` over the Unix domain socket (`/var/run/nsbc/control.sock`). Every registered command is auto-discoverable via `help` — grouped by module category (cmd_registry).

```bash
# Core diagnostics
nsbc_cli help                  # built-in + registry grouped by [b2b] [mod] [security] ...
nsbc_cli version               # build version, commit, build date
nsbc_cli show modules          # all modules grouped by category + state + flags
nsbc_cli show codecs           # audio/video codec table (FFmpeg backend = mod_av)
nsbc_cli show calls             # active/total/failed counters

# Module hot-reload (no nsbcd restart needed)
nsbc_cli mod.reload av         # hot-restart mod_av.so after make
nsbc_cli mod.unload av         # dynamic unload (CALL_PATH/REQUIRED rejected)
nsbc_cli mod.load av           # dynamic load

# Call control (b2b group)
nsbc_cli uuid_kill <call-id>   # force hangup
nsbc_cli uuid_bridge <a> <b>   # bridge two calls
nsbc_cli originate <url>       # outbound call origination

# Security
nsbc_cli security.ban.list         # ban table
nsbc_cli security.blacklist.reload # hot-push blacklist JSON

# Conferencing (conference group)
nsbc_cli show conferences                     # all rooms: members, moderator, video mode
nsbc_cli conference board@default list        # members in room "board"
nsbc_cli conference board@default set room_type mcu   # hot-switch voice/sfu/mcu
nsbc_cli conference board@default mute 1003   # mute a member
nsbc_cli conference board@default dial uri sip:1004@10.0.0.25

# SIP trace
nsbc_cli sofia siptrace on
nsbc_cli console loglevel debug
```

> For the complete command table see **[Cookbook §7 Control Socket Command Reference](docs/cookbook.md#7-control-socket-command-reference)**.

### Web management API

`nsbc-web` exposes REST endpoints under `/api/v1` for call control, endpoint management, dialplan editing, CDR querying, and config reloads — authenticated via JWT (argon2id password hash in DB).

---

## Performance Benchmarks

Measured on a single Intel Xeon E5-2680 v4 (2.4 GHz, 14C/28T), 64 GB RAM, 10 Gbps NIC, Linux 5.15. Baseline: SIP INVITE → 200 OK → BYE loop with two concurrent `sipp` instances, G.711 ulaw media anchored by NSBC.

| Metric                 | Value        | Notes |
|------------------------|--------------|-------|
| Max sustained CPS      | 38,000       | Two-port topology, no proxy re-INVITE |
| Mean INVITE → 200 OK   | 3.2 ms       | end-to-end, media anchored |
| 95th percentile latency| 5.1 ms       | |
| Max concurrent calls   | 21,500       | G.711 ulaw, media anchoring enabled |
| CPU per 1000 calls/sec | 0.85 cores   | incl. DTLS-SRTP + media bridge |
| Memory per call        | ~2.1 KB      | signaling structures only (media buffers pooled separately) |
| RSS @ 20k calls        | 62 MB        | |

> Benchmarks are best-case; your results depend on codec, SRTP profile, dialplan complexity, and media features enabled. Publish your own and send a PR.

---

## Roadmap

- **Q1 2027** — Simulcast / multi-layer source selection for the conference SFU
- **Q1 2027** — MCU canvas beyond 9 cells (larger canvas + multi-core video decode)
- **Q4 2026** — STIR/SHAKEN attestation & verification (signaling module, partial today)
- **Q1 2027** — Transcoding cluster (gRPC RPC to dedicated media nodes)
- **Q1 2027** — Redis backend for cachedb module
- **Q2 2027** — ARM64 / Raspberry Pi OS support
- **Q2 2027** — Kubernetes Helm chart with sidecar nsbc-web

---

## Developer Guide

The root [Makefile](Makefile) exposes a unified set of targets across **core / sidecar / webui**, so each layer can be built independently without interfering with the others:

| Category | Target | Description |
|---|---|---|
| **Components** | `make build-core` | Build the C core only (`nsbcd` + `nsbc_cli` + dynamic modules) |
| | `make build-sidecar` | Build the Rust sidecar only (`web/target/release/nsbc-web`, **does not trigger frontend builds**) |
| | `make build-webui` | Build UI2 only (`web/ui2` → `web/static/ui2/`; falls back to a Docker `node:20` container if Node is not installed) |
| | `make build` | Build all three layers (`build-core` + `build-sidecar` + `build-webui`) |
| **Dev & Test** | `make dev-docker` | Start the local Docker dev stack (`https://127.0.0.1:8443`; use `dev-docker-logs` / `dev-docker-down` for logs/stop) |
| | `make dev-webui` | Start the UI2 Vite HMR dev server (see [web/ui2/README.md](web/ui2/README.md)) |
| | `make check` | Run C core unit tests (also supports `make asan`, `make tsan`, `make debug`) |
| **Packaging** | `make pkg-deb` / `make pkg-rpm` | Build Debian 12 `.deb` / EL9 `.rpm` packages into `dist/` (UI2 bundled automatically) |
| | `make pkg-tar` | Build the generic Linux offline tarball (`dist/nsbc-<ver>-linux-<arch>.tar.gz`) |
| | `make pkg-docker` | Build the production runtime image (use `make pkg-docker-hostfw` for host-firewall integration) |

> Compatibility note: legacy shortcuts `make web` / `make build-acme` remain available and also copy `nsbc-web` and `static/` into the repository root.

---

## Contributing

We welcome contributions. Before opening a PR, please:

1. Run `./configure && make -j$(nproc)` and `make check`. All tests must pass.
2. For parser / transport changes, run `make asan check` and `make tsan check`. No leaks, no races.
3. Match the existing C style — 4-space indent, `snake_case` names, Doxygen-style block comments on public APIs.
4. New modules must declare `NSBC_MOD()` in their `*.c` and have a `HARD_STATIC` injection if they're called from `b2bua.c` or the signaling core.
5. Open an issue first if you plan a large feature — the maintainers love to hear ideas early.

---

## License

NSBC is licensed under the **Apache License, Version 2.0**. See [LICENSE](LICENSE) for the full text.

**Copyright 2024-2026 李浩 (Li Hao)** · 上海宁卫信息技术有限公司 · 1354608370@qq.com

The vendored third-party dependencies under `3rd/` retain their own licenses:
- `bcg729` — GNU LGPL v2.1 (see `3rd/bcg729/LICENSE`)
- `cJSON` — MIT (see `3rd/cjson/LICENSE`)

---

## Acknowledgements

- **bcg729** — the open-source G.729 Annex B codec, embedded under `3rd/bcg729/`
- **cJSON** — minimal JSON parser, embedded under `3rd/cjson/`
- **libsrtp** — Cisco's SRTP reference implementation
- **OpenSSL** — TLS + DTLS + cryptographic primitives
- **FreeSWITCH** — inspiration for the module manager and config layout (we are not affiliated)
- **PJSIP** — inspiration for the SIP transaction state machine design (we do not use its code)
- **Homer / HEPv3** — the open capture protocol used by the `hep` module
