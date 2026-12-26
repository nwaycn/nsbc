# NSBC Cookbook — v0.7.2

> **Version**: `v0.7.2` (tag `v0.7.2`)
> **Scope**: End-to-end operation manual from `nsbc-web` (Rust sidecar) to `nsbcd` (C daemon)
> **Audience**: SREs, SIP developers, secondary developers
> **Prerequisites**: [architecture.md](architecture.md) · [user-guide.md](user-guide.md) · [README.md](../README.md)
> **Changelog**: v0.5.0 → v0.7.2 diff in [Appendix C](#appendix-c-v072-release-notes)

---

## Table of Contents

1. [Architecture at a Glance](#1-architecture-at-a-glance)
2. [Prerequisites & Build](#2-prerequisites--build)
3. [First Run — 10 Minutes to a Working Call](#3-first-run--10-minutes-to-a-working-call)
4. [Web ↔ Core Communication Deep Dive](#4-web--core-communication-deep-dive)
   - [4.1 Two Unix Domain Sockets](#41-two-unix-domain-sockets)
   - [4.2 UDS Frame Protocol](#42-uds-frame-protocol)
   - [4.3 Config Sync: pull_all + cfg_sync](#43-config-sync-pull_all--cfg_sync)
5. [Dialplan Cookbook](#5-dialplan-cookbook)
   - [5.1 Syntax & Rule Format](#51-syntax--rule-format)
   - [5.2 Literal `sip:host:port` Target (v0.5.0)](#52-literal-siphostport-target-v050)
   - [5.3 Trunk Routing](#53-trunk-routing)
   - [5.4 Route: Dial-Office Hours / After Hours](#54-route-dial-office-hours--after-hours)
   - [5.5 Emergency 911 Bypass](#55-emergency-911-bypass)
   - [5.6 Strip & Add Prefix](#56-strip--add-prefix)
   - [5.7 Ring Groups](#57-ring-groups)
6. [Outbound Trunk Registration](#6-outbound-trunk-registration)
   - [6.1 Via YAML (`outbound.register_trunks`)](#61-via-yaml-outboundregister_trunks)
   - [6.2 Via nsbc-web DB (Recommended)](#62-via-nsbc-web-db-recommended)
   - [6.3 Monitoring Trunk Status](#63-monitoring-trunk-status)
7. [Control Socket Command Reference](#7-control-socket-command-reference)
   - [7.1 Connecting](#71-connecting)
   - [7.2 All Commands](#72-all-commands)
   - [7.3 New in v0.5.0: Diagnostic Commands](#73-new-in-v050-diagnostic-commands)
8. [Module System](#8-module-system)
9. [Observability](#9-observability)
   - [9.1 Prometheus Metrics](#91-prometheus-metrics)
   - [9.2 Structured Logging](#92-structured-logging)
   - [9.3 HEPv3 Mirroring](#93-hepv3-mirroring)
10. [ai_agent (Go voice AI) Deployment Recipe](#10-ai_agent-go-voice-ai-deployment-recipe)
    - [10.1 Build](#101-build)
    - [10.2 Config (`config.ini`)](#102-config-configini)
    - [10.3 systemd unit](#103-systemd-unit)
    - [10.4 Smoke check](#104-smoke-check)
    - [10.5 Troubleshooting matrix](#105-troubleshooting-matrix)
11. [Troubleshooting](#11-troubleshooting)
    - [11.1 nsbcd Starts but No Invite Routes](#111-nsbcd-starts-but-no-invite-routes)
    - [11.2 REGISTER Returns 403](#112-register-returns-403)
    - [11.3 trunk Sinks Are Empty After Reload](#113-trunk-sinks-are-empty-after-reload)
    - [11.4 Media One-Way Audio](#114-media-one-way-audio)
    - [11.5 control.sock `cfg.pull_all` Timeouts](#115-controlsock-cfgpull_all-timeouts)
    - [11.6 WebRTC Leg Answers Then Hangs Up (DTLS)](#116-webrtc-leg-answers-then-hangs-up-dtls)
    - [11.7 Conference Video Black But Audio OK](#117-conference-video-black-but-audio-ok)
    - [11.8 MCU Requested But Room Runs SFU](#118-mcu-requested-but-room-runs-sfu)
    - [11.9 Ghost Registrations After nsbcd Restart](#119-ghost-registrations-after-nsbcd-restart)

---

## 1. Architecture at a Glance

```
┌─────────────────────────────────────────────────────────────────────┐
│                         Browser SPA (Vue 3)                         │
│                       https://host:443                              │
└────────────────────────┬────────────────────────────────────────────┘
                         │ HTTPS / JWT
┌────────────────────────▼────────────────────────────────────────────┐
│                   nsbc-web (Rust sidecar)                           │
│  Tokio + Axum · SQLite/Postgres · UDS client · SPA embed            │
│                                                                     │
│   ┌──────────────┐   ┌───────────────┐   ┌────────────────────┐    │
│   │ SQLite / PG  │   │ control.sock  │   │ data_push.sock     │    │
│   │ trunks table │   │ CMD_REQ →     │   │ ← PUSH events     │    │
│   │ dialplan     │   │ nsbcd CMD_RSP │   │ CDR · REGISTER    │    │
│   └──────┬───────┘   └───────┬───────┘   └──────────▲─────────┘    │
│          │                   │                       │              │
│          └───────────────────┼───────────────────────┘              │
│                              │ UDS (AF_UNIX, /var/run/nsbc/)        │
└──────────────────────────────┼──────────────────────────────────────┘
                               │
┌──────────────────────────────▼──────────────────────────────────────┐
│                        nsbcd (C daemon)                             │
│  Built on FreeSWITCH-inspired module manager · reactor thread pool │
│                                                                     │
│  ┌─ cfg.c (YAML) ───────────────────────────────────────────────┐  │
│  │  cfg.pull_all ← pulls all DB config tables from web at startup/reload │
│  │  cfg_sync_after_reload() → calls per-module _reload_json()              │  │
│  └──────────────────────────────────────────────────────────────┘  │
│                                                                     │
│  ┌─ SIP Signaling ──┐  ┌─ Registrar ──┐  ┌─ Media Bridge ──┐      │
│  │  B2BUA core      │  │ location_db  │  │ DTLS-SRTP       │      │
│  │  dialplan route  │  │ HA1 auth     │  │ ICE candidates  │      │
│  │  txn state mach  │  │ rate limit   │  │ SDP rewrite     │      │
│  └───────────────────┘  └──────────────┘  └─────────────────┘      │
│                                                                     │
│  ┌─ Conference Engine (v0.7.x) ─────────────────────────────────┐   │
│  │  conf_engine  音频混音 20ms tick · video SFU / floor / MCU   │   │
│  │  conf_room    房间/成员/角色/DTMF/热切换 voice·sfu·mcu        │   │
│  │  video_mixer  MCU 合屏（仅 mod_av + FFmpeg 可用时）           │   │
│  └──────────────────────────────────────────────────────────────┘   │
│                                                                     │
│  ┌─ Applications ───────────────────────────────────────────────┐   │
│  │  IVR 树形多级菜单 · collect-finish · HTTP/webhook · ACD      │   │
│  └──────────────────────────────────────────────────────────────┘   │
│                                                                     │
│  ┌─ Route Table (RCU) ──────────────────────────────────────────┐   │
│  │  trunk_table → rt_trunk_list[] · RTU atomic swap on reload   │   │
│  │  v0.5.0: started via cfg_sync_on_startup + cfg_sync_after_   │   │
│  │          reload from both control.sock "reload" and SIGHUP   │   │
│  └─────────────────────────────────────────────────────────────┘   │
└─────────────────────────────────────────────────────────────────────┘
```

**Critical rule**: `nsbc-web` must start FIRST. It creates:
- `/var/run/nsbc/control.sock`, `/var/run/nsbc/data_push.sock` and `/var/run/nsbc/data_cmd.sock`
- SQLite DB with default tables (`trunks`, `dialplan_rules`, `sip_profiles`, `endpoints`, ...)
- Self-signed TLS certificate for the web console

Then `nsbcd` connects to both UDS sockets and pulls all config tables via `cfg.pull_all`.

**Media ingress paths (v0.7.x)**:

| Client | Signaling | Media |
|--------|-----------|-------|
| SIP endpoint (UDP/TCP/TLS) | SIP directly to nsbcd | RTP / SRTP terminated by media_bridge |
| WebRTC browser | WSS → nsbc-web signaling, bridged to nsbcd | DTLS-SRTP **terminated** by media_bridge (incl. conference `local_media` legs) |
| Conference room | `dialplan target=conference:<room>@<profile>` | one local RTP leg per member, mixed by conf_engine |

---

## 2. Prerequisites & Build

### Dependencies (Debian 12 / Ubuntu 24.04)

```bash
sudo apt-get update && sudo apt-get install -y \
    build-essential pkg-config git cmake \
    libssl-dev libsrtp2-dev libpcre2-dev libedit-dev \
    libsqlite3-dev libpq-dev libcurl4-openssl-dev libopus-dev \
    sipp

# FFmpeg 6.x dev headers — REQUIRED for the MCU conference path (mod_av +
# video_mixer). Without them ./configure sets HAVE_FFMPEG=0, mod_av builds
# without video transcoding and MCU (layout) rooms cannot be switched on.
sudo apt-get install -y \
    libavcodec-dev libavutil-dev libswresample-dev libswscale-dev

# Rust toolchain (nsbc-web only)
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh
source $HOME/.cargo/env
```

### Clone & Build

```bash
git clone https://github.com/nsbc/nsbc.git && cd nsbc
# China mirror: git clone https://gitee.com/nwaycn/nsbc.git

chmod +x configure
./configure                           # auto-scans src/, reads conf/modules.conf
make -j$(nproc)                      # ~3-5 min on 4 cores

# Verify FFmpeg was detected — MCU (layout) conference needs it:
./configure 2>&1 | grep -i ffmpeg
# Expect: "↑ FFmpeg detected (avcodec+avutil+swresample+swscale)"
# If it says "NOT compatible", install libavcodec-dev >= 59 (FFmpeg 6.x).

# Optional: ./configure --prefix=/opt/nsbc --without-modules=ai_dialog,hello
# Optional: ./configure --reactor N   # force N reactor threads (default=1)
```

### Build nsbc-web

```bash
cd web
make build-acme                      # builds release binary + copies static/ SPA
cd ..
# Result: ./nsbc-web binary + ./tls/ self-signed cert
```

### Layout After Build

```
nsbc/
├── nsbcd                      # C daemon (single binary)
├── nsbc-web                   # Rust sidecar
├── conf/nsbc.yaml             # active YAML config
├── configs/nsbc.yaml          # built-in default (template)
├── tls/                       # nsbc-web TLS certs (auto-generated)
├── mod/                       # sync-mod copies build/mod/ → ./mod/ (phony target, every make)
│   ├── mod.load               # ← dynamic module manifest (one bare .so filename per line)
│   ├── mod_codecs.so          # G.711 + G.729 (built-in + bcg729)
│   ├── mod_av.so              # FFmpeg codec bridge (G722/Opus/H264/VP8/VP9)
│   ├── mod_cachedb.so
│   └── ...
├── build/
│   ├── mod/
│   │   ├── mod.load           # configure raw output (L665-677)
│   │   └── mod_*.so           # Makefile build output
│   └── nsbcd
├── .config/config.mk          # configure-generated Makefile include
├── src/core/builtin_modules.gen.inc  # configure-generated static module array
└── logs/nsbcd.log             # default log file
```

**mod.load key points:**
- It lives **alongside** the `.so` files (in `mod/` or `build/mod/`), never with the `nsbcd` binary
- Entries are bare filenames only (`mod_codecs.so`), **no paths** — module manager derives dlopen base dir from `dirname(mod.load)`
- nsbcd searches 5 candidate paths in order: `exe_dir/mod/mod.load` → YAML override → `build/mod/mod.load` → `build/mod.load` → `/etc/nsbc/mod/mod.load`
- **HARD_STATIC** modules (signaling, security, dialplan, oam, ...) are always statically linked — never in mod.load

---

## 3. First Run — 10 Minutes to a Working Call

```bash
# Step 1: nsbc-web FIRST (auto-creates DB + TLS + UDS sockets)
sudo mkdir -p /var/run/nsbc
sudo nohup ./nsbc-web > logs/web.log 2>&1 &
sleep 3

# Step 2: nsbcd SECOND (connects to UDS, pulls config via cfg.pull_all)
sudo nohup ./nsbcd -c conf/nsbc.yaml > logs/nsbcd.log 2>&1 &
sleep 3

# Step 3: Verify both running
ps aux | grep -E 'nsbc-web|nsbcd' | grep -v grep
ss -x | grep nsbc     # should show control.sock + data_push.sock + data_cmd.sock

# Step 4: Open web console
# Browser → https://<your-ip>:443
# Default login: admin / Admin123

# Step 5: Register two extensions
# Default extensions exist: 1000-1019, password 876876, realm nsbc.local
# Register 1001 from MicroSIP and 1002 from a second device

# Step 6: Make a call — that's it!
```

### Verify nsbcd Pulled Config from nsbc-web

```bash
# New in v0.5.0 — diagnostic command
echo "trunks.list" | nc -U /var/run/nsbc/control.sock
echo "dialplan.show" | nc -U /var/run/nsbc/control.sock

# Or grep startup log:
grep 'cfg-sync' logs/nsbcd.log
# Expect: cfg-sync: pull_all: trunks=N, dialplan_rules=N, sip_profiles=N
```

### Verify control.sock is Working

```bash
echo "help" | nc -U /var/run/nsbc/control.sock
echo "status" | nc -U /var/run/nsbc/control.sock
echo "version" | nc -U /var/run/nsbc/control.sock
```

---

## 4. Web ↔ Core Communication Deep Dive

### 4.1 Three Unix Domain Sockets

| Socket | Path | Direction | Owner (listener) | Purpose |
|--------|------|-----------|-------------------|---------|
| `control.sock` | `/var/run/nsbc/control.sock` | **Web / nsbc_cli → Core** (req/rsp) | nsbcd (listener) | OAM commands: `show calls`, `config.patch`, `trunks.reload <json>`, `reload`, `trunks.list`, ... |
| `data_push.sock` | `/var/run/nsbc/data_push.sock` | **Core → Web** (push, one-way) | nsbc-web (listener) | Event push: CDR, REGISTER_OK/FAIL, SESSION_CREATE/ANSWER/BYE, runtime stats, audit logs |
| `data_cmd.sock` | `/var/run/nsbc/data_cmd.sock` | **Core ↔ Web** (bidirectional) | nsbc-web (listener) | Handshake + control: `cfg.pull_all` config fetch, reload dispatch, HA1 queries |

**Why three separate sockets?**
- `control.sock` is a command channel (Web/nsbc_cli asks, Core answers)
- `data_push.sock` is an event push channel (Core publishes, Web receives) — one-way by design
- `data_cmd.sock` is a bidirectional command channel (Core asks Web for config, Web pushes reloads)
- Different back-pressure and permission models; the push channel stays unidirectional so a
  slow Web consumer can never stall Core's event publication

> The push/cmd paths are derived from the configured base path
> (`/var/run/nsbc/data.sock` → `data_push.sock` / `data_cmd.sock`), see
> `uds_derive_paths()` in [src/include/uDS_client.h](../src/include/uDS_client.h).

### 4.2 UDS Frame Protocol

`data_push.sock` and `data_cmd.sock` use a unified 12-byte frame header
(`AF_UNIX SOCK_DGRAM`, one frame per datagram, payload is JSON):

```
Offset  Length  Field
  0        1     magic         fixed 0x01
  1        1     frame_type    0x1=HELLO  0x2=HELLO_ACK
                               0x3=CMD_REQ  0x4=CMD_RSP
                               0x5=PUSH  0x6=ACK  0x7=HB  0xF=ERR
  2        4     total_len     big-endian, whole frame incl header
  6        4     ticket        big-endian, REQ→RSP pairing (0 for PUSH/HB)
 10        1     flags        bit0=more_fragment  bit1=compressed
 11        1     rsvd         =0
 12+       N     payload      JSON

HELLO payload:      {"version":"0.5.0"}
CMD_REQ payload:    {"cmd":"cfg.pull_all"}
CMD_RSP payload:    {"ok":true,"trunks":[...],
                       "dialplan_rules":[...],
                       "sip_profiles":[...]}
DATA_PUSH payload:  {"kind":"cdr","payload":{...}}
```

`control.sock` is **not** framed — it is a plain-text line protocol:
the peer writes one command terminated by `\n`, the core replies with
line-oriented text. See the `memchr(c->buf, '\n', ...)` split in
[src/oam/obs_control.c](../src/oam/obs_control.c).

```
$ echo "show calls" | nc -U /var/run/nsbc/control.sock
calls=0 shown=0 truncated=0
```

### 4.3 Config Sync: pull_all + cfg_sync

**v0.5.0 unified reload entry — both control.sock `reload` and `kill -HUP` now trigger:**

```
nsbcd reload entry
    │
    ├─ cfg_reload_file()           ← YAML reload (log.level, security.*, ...)
    │
    └─ cfg_sync_after_reload()     ← NEW in v0.5.0
         │
         └─ uds_request("cfg.pull_all")  → nsbc-web
              │
              ├─ Rust side: list_enabled_trunks()      → JSON array
              ├─ Rust side: list_enabled_dialplan_rules() → JSON array
              └─ Rust side: list_enabled_sip_profiles()  → JSON array
              │
              └─ nsbcd cfg_sync.c receives CMD_RSP
                   │
                   ├─ trunk_table_reload_json()     → RTU atomic swap
                   │     └─ outreg_reload_from_route_table() (incremental)
                   ├─ dp_rules_reload_json()        → RCU atomic swap
                   └─ sip_profiles_reload_json()    → RCU + sip_tr_sync_from_profiles()
```

**Startup path:**
```
oam_module start (MOD_L_FINAL)
    └─ uds_client_start()          ← connect to data_push.sock + data_cmd.sock, HELLO
         └─ cfg_sync_on_startup()  ← NEW in v0.5.0
              └─ retry 10×500ms cfg.pull_all  → wait for nsbc-web to come up
```

**How to test this:**

```bash
# Simulate a "DB change + reload"
# 1. In nsbc-web UI, edit a trunk (change IP)
# 2. Run reload (works via control.sock or SIGHUP):
echo "reload" | nc -U /var/run/nsbc/control.sock
kill -HUP $(pidof nsbcd)

# 3. Verify nsbcd picked it up:
echo "trunks.list" | nc -U /var/run/nsbc/control.sock
grep 'cfg-sync.*trunks OK' logs/nsbcd.log
```

---

## 5. Dialplan Cookbook

### 5.1 Syntax & Rule Format

Two ways to define rules — YAML (startup + reload) or DB (Web UI + JSON reload):

**YAML**:
```yaml
dialplan:
  rules:
    - profile: external           # SIP profile this rule applies to
      match: "^1[0-9]{3,}$"        # PCRE2 regex on Destination Number
      target: "sip:10.0.0.25:5080" # Literal or "trunk:name" / "extension:"
      strip: 0                    # digits to strip from callee
      add_prefix: ""               # prefix to add after strip
      priority: 10                # lower = higher priority
      enabled: true
```

**DB** (nsbc-web UI): same fields, one row per rule in `dialplan_rules` table.

Rule evaluation order: sorted by `(profile ASC, priority ASC, id ASC)` → first match wins.

### 5.2 Literal `sip:host:port` Target (v0.5.0)

**NEW in v0.5.0** — skip route_table entirely, dial directly to a URI. No trunk needed!

```yaml
dialplan:
  rules:
    # Simple literal: bypass route_table, direct INVITE to 10.0.0.25:5080
    - profile: external
      match: "_010"
      target: "sip:10.0.0.25:5080"

    # DNS hostname (nsbcd resolves per INVITE via nsbc_sa_from)
    - profile: external
      match: "^8[0-9]+$"
      target: "sip:sip.example.com:5060"

    # TLS — sips: prefix defaults to port 5061
    - profile: external
      match: "^911$"
      target: "sips:sip.example.com:5061"

    # IPv6
    - profile: external
      match: "^2[0-9]{3}$"
      target: "sip:[::1]:5080"
```

**When to use literal vs trunk:**

| Use literal `sip:host:port` | Use `trunk:name` |
|---------------------------|------------------|
| Quick test call, zero config | Long-term stable relay |
| Temp failover (trunk down → cutover) | Need route_table open/close tracking |
| Simple deployments | Need SIP profile binding / rate limits |
| No HA/failover needed | Integration with outreg registration |

### 5.3 Trunk Routing

```yaml
dialplan:
  rules:
    # Route 010 numbers through trunk named "sip_terminator"
    - profile: external
      match: "_010"
      target: "trunk:sip_terminator"
      strip: 0
      add_prefix: ""
      priority: 10

    # Route international numbers (00+) through international trunk
    - profile: external
      match: "^00"
      target: "trunk:intl_trunk"
      strip: 2             # strip "00"
      add_prefix: "+"      # E.164 format
      priority: 20
```

### 5.4 Route: Dial-Office Hours / After Hours

Dialplan time conditions are evaluated at runtime (UTC):

```yaml
dialplan:
  rules:
    # Office hours (Mon-Fri 09:00-18:00) → ring group
    - profile: external
      match: "^1[0-9]{3}$"
      target: "group:support_desk"
      when:
        days: "Mon,Tue,Wed,Thu,Fri"
        time: "09:00-18:00"
      priority: 10

    # After hours → voicemail
    - profile: external
      match: "^1[0-9]{3}$"
      target: "voicemail:general"
      priority: 20         # lower priority, catches everything else
```

### 5.5 Emergency 911 Bypass

911 should always route to PSTN, bypass all other rules, no stripping:

```yaml
dialplan:
  rules:
    - profile: external
      match: "^911$"
      target: "trunk:pstn_emergency"
      strip: 0
      add_prefix: ""
      priority: 1          # highest priority — always first
      enabled: true
```

### 5.6 Strip & Add Prefix

```yaml
dialplan:
  rules:
    # User dials 01012345678 → strip 3 ("010") → 12345678 → add "86" → 8612345678
    - profile: external
      match: "^010[0-9]{8}$"
      target: "trunk:china_mobile"
      strip: 3
      add_prefix: "86"
```

### 5.7 Ring Groups

```yaml
dialplan:
  rules:
    - profile: external
      match: "^100$"
      target: "group:sales_desk"
      # Ring group defined in YAML modules.applications.ring_groups or DB
```

---

## 6. Outbound Trunk Registration

### 6.1 Via YAML (`outbound.register_trunks`)

Used as startup fallback when nsbc-web DB is empty:

```yaml
outbound:
  register_trunks: "sip_terminator,backup_trunk"

  trunk:
    sip_terminator:
      host: "10.0.0.25"
      port: 5080
      transport: udp
      expires: 3600
      sip_username: "sip_terminator"
      sip_password: "secret123"
      from_user: "sip_terminator"
      from_host: "nsbc.local"

    backup_trunk:
      host: "10.0.0.99"
      port: 5080
      transport: tcp
      expires: 3600
```

### 6.2 Via nsbc-web DB (Recommended)

```bash
# Option A: Web UI → Routing → Trunks → Add Trunk
# Option B: REST API
curl -X POST https://localhost/api/v1/trunks \
  -H "Authorization: Bearer $JWT" \
  -H "Content-Type: application/json" \
  -d '{
    "name": "sip_terminator",
    "host": "10.0.0.25",
    "port": 5080,
    "transport": "udp",
    "enabled": 1,
    "register": 1,
    "sip_username": "sip_terminator",
    "sip_password": "secret123",
    "expires": 3600,
    "profile": "external"
  }'

# Option C: direct sqlite3
sqlite3 data/nsbc.db "INSERT INTO trunks (name,host,port,enabled,register)
  VALUES ('sip_terminator','10.0.0.25',5080,1,1);"

# After any method → reload pulls DB (v0.5.0 unified entry)
echo "reload" | nc -U /var/run/nsbc/control.sock
```

### 6.3 Monitoring Trunk Status

**New in v0.5.0**:

```bash
echo "trunks.list" | nc -U /var/run/nsbc/control.sock

# Output:
# NAME                    KIND         HOST:PORT         ENABLED OPEN   IN_USE   PROFILE
# sip_terminator          register     10.0.0.25:5080    1       open  0        external
# backup_trunk            register     10.0.0.99:5080    1       open  0        external
# -- 2 trunks
```

| Field | Meaning |
|-------|---------|
| `KIND` | `register` = active SIP registration; `static` = static route |
| `OPEN` | trunk's socket state (`open` / `closed`) |
| `IN_USE` | number of active B2BUA calls routed through this trunk |

---

## 7. Control Socket Command Reference

### 7.1 Connecting

```bash
# Method A: netcat
echo "help" | nc -U /var/run/nsbc/control.sock

# Method B: nsbcli (bundled utility)
nsbcli help

# Method C: socat
socat - UNIX-CONNECT:/var/run/nsbc/control.sock
```

### 7.2 All Commands (by group)

Commands split into two families: **built-in** (hardcoded if-chain in obs_control.c) and **registry** (module self-registering via `cmd_registry.h` — every module adds its own group). Run `help` in nsbc_cli or `echo "help" | nc -U /var/run/nsbc/control.sock` for the live auto-generated list.

#### Built-in (always present)

| Command | Level | Description |
|---------|-------|-------------|
| `help` / `?` | L0 | Show all commands (built-in + registry auto-grouped) |
| `version` | L0 | Build version, commit, build date |
| `status` | L0 | Uptime, active calls, reactor count, memory |
| `stats` | L0 | Detailed counters (txn in-flight, CPS, registrations) |
| `events [N]` | L0 | Last N events from ring buffer (default=20) |
| `show calls` | L0 | Active/total/failed call counters |
| `show channels` | L0 | Per-call A/B leg Call-ID + state |
| `show registrations` | L0 | Current binding count |
| `show apps` | L0 | Registered dialplan applications (answer/ai/bridge/...) |
| `show codecs` | L0 | Audio + video codec table (name/PT/rate/ch/ptime/dec/enc/source) |
| `show modules` | L0 | List all modules **grouped by category** with state + flags |
| `show event_bus` | L0 | Per-core ring buffer write/read/drop counters |
| `show rates` | L0 | Billing rate table |
| `show balances` | L0 | Account balances |
| `show transcode` | L0 | Transcoding session table |
| `show cdr` | L0 | Recent CDR records |
| `show conferences` | L0 | All conference rooms: name, members, moderator, floor, record, video mode (v0.7.x) |
| `log dump [N]` | L0 | Last N log lines (default=100) |
| `hangup <call-id>` | L1 | Force-terminate a call |
| `reload` | L1 | **v0.5.0**: reload YAML + pull all DB tables via cfg.pull_all |
| `config.reload` | L1 | Alias for `reload` |
| `config.get <key>` | L0 | Read YAML key (e.g. `sip.profiles.external.port`) |
| `config.set <key> <val>` | L1 | Runtime set YAML key (hot-only keys) |
| `metrics` | L0 | Dump internal metric registry |
| `sub <topics>` | L1 | Subscribe real-time push (events/cdr/log/metrics, comma-sep) |
| `unsub [topics]` | L1 | Unsubscribe (no args = all) |
| `sub.stat` | L0 | This connection's subscription state |

#### Registry: [b2b] Call-level control

| Command | Level | Description |
|---------|-------|-------------|
| `uuid_kill <call-id> [cause]` | L2 | Force hangup (audit logged) |
| `uuid_cancel <call-id> [leg]` | L2 | CANCEL early INVITE, leg=-1/0/1 (audit) |
| `uuid_hold <call-id> on\|off` | L2 | Hold/resume (audit) |
| `uuid_mute <call-id> on\|off [leg]` | L2 | Mute/resume (audit) |
| `uuid_transfer <call-id> <dest>` | L2 | Blind REFER transfer (audit) |
| `uuid_displace <call-id>` | L2 | B-leg answer + A-leg unhold takeover (audit) |
| `uuid_park <call-id>` | L2 | Hold both legs, pause media (audit) |
| `uuid_unpark <call-id>` | L2 | Unhold both legs, resume media (audit) |
| `uuid_bridge <a-call-id> <b-call-id>` | L2 | Bridge two calls (audit) |
| `uuid_broadcast <call-id> <audio>` | L2 | Inject audio into call |
| `uuid_record <call-id> start\|stop` | L2 | Media recording |
| `uuid_send_dtmf <call-id> <seq>` | L2 | Send DTMF digits |
| `uuid_setvar <call-id> <k> <v>` | L2 | Set channel variable (audit) |
| `uuid_getvar <call-id> <k>` | L1 | Read channel variable (read-only) |
| `uuid_wait_for_answer <call-id> [timeout_ms]` | L2 | Block until B-leg 200 OK |
| `originate <call-url> [&app]` | L2 | Outbound call origination (audit) |
| `send_msg <call-id> <body>` | L2 | In-dialog MESSAGE (audit) |

#### Registry: [infra] Infrastructure

| Command | Level | Description |
|---------|-------|-------------|
| `sofia siptrace on\|off` | L2 | Global SIP trace on/off (audit) |
| `sofia profile <name> rescan` | L2 | Rescan a SIP profile (audit) |
| `console loglevel <0-7\|name>` | L2 | Runtime log level (audit) |
| `console siptrace on\|off` | L2 | Shorthand for `sofia siptrace` (audit) |

#### Registry: [media_bug] Passive audio tap

| Command | Level | Description |
|---------|-------|-------------|
| `uuid_media_bug <call-id> start\|stop\|list` | L2 | Per-call audio tap lifecycle (audit) |
| `media_bug purge_all` | L2 | Force-cleanup all media_bugs |
| `bug.add <call-id>` | L2 | Attach RTP payload listener |
| `bug.del <call-id>` | L2 | Detach listener |
| `bug.list` | L1 | Active bugs with counters |

#### Registry: [hep] HEPv3 mirroring

| Command | Level | Description |
|---------|-------|-------------|
| `hep status` | L1 | Collector table + last send time |
| `hep flush` | L2 | Flush buffered mirror packets (audit) |
| `hep reload` | L2 | Reload HEP config from YAML (audit) |

#### Registry: [mod] Dynamic module management

| Command | Level | Description |
|---------|-------|-------------|
| `mod.load <name>` | L2 | dlopen `mod_<name>.so` → register → init → start (audit) |
| `mod.unload <name>` | L2 | stop → fini → dlclose; CALL_PATH/REQUIRED rejected (audit) |
| `mod.reload <name>` | L2 | unload + load + init + start — **hot-restart a .so without restarting nsbcd** (audit) |

#### Registry: [reload] Web → Core config sync

| Command | Level | Description |
|---------|-------|-------------|
| `profiles.reload <json>` | L2 | Atomic RCU swap of sip_profiles |
| `gateways.reload <json>` | L2 | RCU swap of gateway table |
| `trunks.reload <json>` | L2 | Direct RTU swap (bypasses DB — prefer `reload` for normal use) |
| `dialplan-rules.reload <json>` | L2 | Direct RCU swap of dp_rules |
| `extensions.reload <json>` | L2 | RCU swap of endpoints table |
| `ivr.reload <json>` | L2 | RCU swap of IVR menus |
| `conference.reload <json>` | L2 | RCU swap of conference rooms (conf_mgr). Web pushes it on every room save |
| `queues.reload <json>` | L2 | RCU swap of ACD queues |
| `ha.reload <json>` | L2 | HA groups (no-op — Web DB authoritative) |
| `route_groups.reload <json>` | L2 | Route groups (no-op) |

#### Registry: [show] Read-only queries

| Command | Level | Description |
|---------|-------|-------------|
| `profiles.list` | L1 | Loaded SIP profiles (port, transport, auth_calls) |
| `trunks.list` | L1 | route_table trunks with name/host/port/enabled/open/in_use |
| `dialplan.show` | L1 | dp_ctx.active rules sorted by priority |

#### Registry: [conference] Conference room control (v0.7.x)

Unified syntax shared by OAM CLI and REST:

```
conference <room[@profile][:pin]> <verb> [args...]
```

| Verb | Description |
|------|-------------|
| `list [pretty\|summary\|json]` | All members with role / muted / video / floor / duration |
| `show member` | Alias of `list` |
| `count` | Member count |
| `get <key>` | Read a room param: `count` `locked` `pin` `mod_pin` `room_type` `video_caps` `video` `mix` `max_members` `layout` `video_codec` `enabled` `record` `codecs` |
| `set <key> <value>` | Write a room param; `set room_type <voice\|sfu\|mcu>` hot-switches **without hanging up or re-INVITE** |
| `kick <member>` / `hup <member>` / `kick all` | Hang up and remove member(s) |
| `mute` / `unmute <member>` | Audio mute (stops feeding the mixer) |
| `vmute` / `unvmute <member>` | Video mute (stops forwarding the video) |
| `deaf` / `undeaf <member>` | Stop/restore sending the mix to that member |
| `set_moderator` / `unset_moderator <member>` | Change/clear floor moderator |
| `lock` / `unlock` | Reject / accept new joins |
| `record start [path]` / `record stop` | Conference recording |
| `floor <member>` / `floor none` | Pin / release the video floor holder |
| `dial <uri> [role=moderator]` / `dial uri <uri>` | Outbound-dial a SIP URI into the room (async, max 8 concurrent per room) |
| `transfer <member> <room>` | Move a member to another room without re-negotiating |
| `destroy` | Clear the room (config stays in DB) |

`show conference <room>` is equivalent to `conference <room> list`.

> `set room_type mcu` returns `NSBC_NOTSUP` when FFmpeg / encoder is missing.
> When the room's video member count exceeds the MCU cell budget the engine
> auto-downgrades to `sfu` and reports the effective type — see [10.8](#108-mcu-requested-but-room-runs-sfu).

#### Registry: [security] Topology hiding & ban

| Command | Level | Description |
|---------|-------|-------------|
| `security.ban.list [ip-substr]` | L1 | Current ban/watch entries |
| `security.ban.unban <ip>` | L2 | Clear a ban entry (audit) |
| `security.ban.clear` | L2 | Clear entire ban table (audit) |
| `security.blacklist.list` | L1 | Static CIDR + UA blacklist |
| `security.blacklist.reload <json>` | L2 | Push blacklist from JSON (audit) |
| `security.cfg.reload` | L2 | Reload fail2ban YAML config (audit) |

#### Registry: [misc] Test

| Command | Level | Description |
|---------|-------|-------------|
| `test_push_cdr` | L2 | Simulated CDR → data_push.sock (verify write-through) |

### 7.3 Diagnostic Recipes

```bash
# --- Verify all core subsystems up after restart ---
echo "=== MODULES ==="; echo "show modules"
echo "=== CALLS ===";    echo "show calls"
echo "=== CODECS ===";   echo "show codecs"
echo "=== REGIST ===";   echo "show registrations"
echo "=== TRUNKS ===";   echo "trunks.list"
echo "=== DIALPLAN ==="; echo "dialplan.show"
echo "=== PROFILES ==="; echo "profiles.list"
| nc -U /var/run/nsbc/control.sock

# --- Remote nsbcd build-out: verify what's actually loaded ---
echo "show modules" | nc -U /var/run/nsbc/control.sock
# Expect: 20+ modules grouped by category, all STARTED or INITED
# Flags: [CALL_PATH] = never dlclose, [REQUIRED] = fatal if fails

# --- codec sanity (FFmpeg backend = mod_av) ---
echo "show codecs" | nc -U /var/run/nsbc/control.sock
# Expect: 13 codecs — 10 audio (PCMU/PCMA/G722/G726×4/G723.1/Opus/G729) + 3 video (H.264/VP8/VP9)
# "dyn" PT = dynamic payload (RFC 3551), FFmpeg source labeled "FFmpeg (mod_av)"

# --- Hot-reload mod_av after changing av_codec.c ---
# (no nsbcd restart required)
make -j$(nproc)
echo "mod.reload av" | nc -U /var/run/nsbc/control.sock
# Expect: OK mod.reload 'av' success

# --- Discover all commands on a running server ---
echo "help" | nc -U /var/run/nsbc/control.sock
# Output auto-groups: [b2b] [infra] [media_bug] [hep] [mod] [reload] [show] [security] [misc]
# "registry commands:" section is built from cmd_registry at runtime
```

---

## 8. Module System

### Built-in (statically linked into nsbcd)

| Module | Description |
|--------|-------------|
| `signaling` | SIP B2BUA core — transactions, INVITE/REGISTER handlers |
| `registrar` | REGISTER transaction + location DB |
| `media_bridge` | RTP relay, DTLS-SRTP, SDP rewrite |
| `dialplan` | Dialplan routing, route table (RCU) |
| `outreg` | Outbound SIP trunk registration |
| `endpoints` | Endpoint auth (HA1) |
| `security` | Topology hiding, blacklist, rate limit, auto-ban |
| `applications` | IVR (tree menus, collect-finish, HTTP/webhook), voicemail, ring group, conference |
| `billing` | CDR, rating, WAL persistence |
| `recording` | Media recording |
| `agent_pool` / `queue` | ACD call center |
| `hep` | HEPv3 capture sink |
| `oam` | Operations & maintenance (control socket, metrics) |
| `ha` | High-availability heartbeat |
| `dbal` | DB abstraction (stubbed — core has **zero** SQLite dependency) |

**Conference subsystem (v0.7.x)** — not a loadable module; lives under
`src/media/conf/` and is compiled into `media_bridge`/`applications`:

| File | Responsibility |
|------|----------------|
| `conf_engine.c` | Per-leg PCM ring, 20ms mixer tick, video SFU/floor/MCU dispatch, room hot-switch, SSRC |
| `conf_room.c` | Room/member/role model, DTMF verbs, `conference` command implementation, `conference.reload` |
| `video_mixer.c` | MCU canvas composition (`VIDEO_MIX_MAX` = 9 cells); only active when `mod_av` + FFmpeg are present |

> The C core never links FFmpeg directly. `video_mixer` calls into `mod_av`
> through `video_mix_registry_*`; if FFmpeg is absent, MCU rooms are rejected
> with `NSBC_NOTSUP` and only SFU works.

### Dynamically Loaded (`mod_*.so`)

| Module | Description |
|--------|-------------|
| `codecs` | G.711 ulaw/alaw + G.729 Annex B |
| `playback` | WAV playback (FreeSWITCH-style) |
| `presence` | Presence / BLF |
| `cachedb` | Cache backend |
| `formats` | Media format negotiation |
| `asr_tts` | ASR/TTS interface |
| `ai_dialog` | Real-time AI voice dialog (Whisper + ElevenLabs) |
| `event_handlers` | Event hook dispatch |
| `media_bug` | Passive audio tap |
| `av` | FFmpeg transcoding (stub mode if FFmpeg not found) |

### Disable at Build / Runtime

```bash
# Configure time:
./configure --without-modules=ai_dialog,hello

# Runtime YAML:
modules:
  disable:
    - media_bug
    - presence
```

### Dynamic Module Hot-Reload (mod.load / mod.reload)

All `mod_*.so` modules can be loaded, unloaded, or **hot-restarted at runtime** — no nsbcd restart required. This is the primary dev/debug loop when iterating on a .so module.

```bash
# After editing av_codec.c:
make -j$(nproc)                          # rebuild mod_av.so
echo "mod.reload av" | nc -U /var/run/nsbc/control.sock
# Expect: OK mod.reload 'av' success

# Verify new build took effect:
echo "show codecs" | nc -U /var/run/nsbc/control.sock
# If you added/removed a codec, it reflects immediately
```

**Lifecycle of `mod.reload av`**:

```
modmgr_reload("av")
  │
  ├─ modmgr_unload("av")
  │    ├─ stop()        ← optional
  │    ├─ fini()       ← module unregisters its cmd_registry commands
  │    └─ dlclose()     ← unmaps mod_av.so
  │
  └─ modmgr_load_by_name("av")
       ├─ find_so_for_name() → builds exe_dir/mod/mod_av.so, ./mod/mod_av.so, ...
       ├─ dlopen() + dlsym("nsbcm_av")   ← NSBC_MOD_CAT macro exported symbol
       ├─ init(ctx)                      ← module re-registers cmd_registry commands
       └─ start(ctx)
```

**Safety**: `mod.unload` rejects CALL_PATH modules (`MOD_F_CALL_PATH` — signaling, hep) and REQUIRED modules (`MOD_F_REQUIRED` — security, endpoints, agent_pool, queue). Load failures (ABI mismatch, dlsym miss, missing deps) roll back automatically — module stays at previous RUNNING state.

### cmd_registry — Self-Registering Commands

Every module that has OAM CLI commands registers them itself via `cmd_registry.h`. This is why `help` auto-groups commands by module category — no central if-chain to edit.

**Pattern for adding new commands to a .so module**:

```c
// src/mod/foo/foo.c — in foo_init()
#include "cmd_registry.h"
#include "obs.h"  // obs_control_get_cmd_reg()

int foo_init(nsbc_ctx_t *ctx) {
    cmd_reg_t *reg = obs_control_get_cmd_reg();
    if (reg) {
        cmd_desc_t descs[] = {
            { "foo.status",     "Show foo runtime state",      "foo",
              CMD_L1_MONITOR, cmd_foo_status, NULL },
            { "foo.reload",     "Hot-reload foo config JSON",  "foo",
              CMD_L2_ADMIN,   cmd_foo_reload, ctx },
        };
        for (int i = 0; i < 2; ++i)
            cmd_register(reg, &descs[i]);
    }
    return NSBC_OK;
}
```

That's it. `help` will immediately show `[foo] foo.status foo.reload`, auto-classified by level (L1=read-only / L2=write+audit). The `group` field (`"foo"`) matches the module's `NSBC_MOD_CAT` category — convention, not enforced.

### Category → show modules grouping

Every module declares a `mod_category_t` at link time via `NSBC_MOD_CAT` / `NSBC_MOD0_CAT` macro. `show modules` groups by this:

| Category | Examples |
|----------|----------|
| `core` | signaling, oam, dbal, ha |
| `codec` | av, codecs |
| `media_bug` | media_bug, hep, recording |
| `endpoint` | endpoints |
| `application` | applications, dialplan, playback |
| `billing` | billing |
| `security` | security |
| `observability` | event_handlers |
| `call_center` | agent_pool, queue |
| `ai` | ai_dialog, asr_tts |
| `outbound` | outreg |
| `utility` | cachedb, formats, presence, hello |

```bash
# Always verify what category your new module landed in:
echo "show modules" | nc -U /var/run/nsbc/control.sock
```

---

## 9. Observability

### 9.1 Prometheus Metrics

Embedded exporter: `http://127.0.0.1:9100/metrics`

| Metric | Type | Description |
|--------|------|-------------|
| `nsbc_sessions_active` | Gauge | Current B2BUA calls |
| `nsbc_calls_total` | Counter | Calls since start (labeled by disposition: `answered`, `busy`, `no_route`, ...) |
| `nsbc_calls_per_second` | Gauge | 1-second window CPS |
| `nsbc_registrations_active` | Gauge | Active REGISTER contacts |
| `nsbc_rtp_packets_total` | Counter | RTP bridged packets |
| `nsbc_transactions_inflight` | Gauge | SIP transactions in-flight |
| `nsbc_dlopen_mods_loaded` | Gauge | `.so` modules loaded |

### 9.2 Structured Logging

JSON or plain (configurable via `log.format` in YAML). Key fields:

```json
{
  "ts": "2026-10-31T18:42:12.117Z",
  "level": "INFO",
  "module": "sig",
  "trace_id": "call-0xA1B2C3",
  "msg": "INVITE → sip:10.0.0.25:5080 via sip: literal",
  "call_id": "...",
  "from": "sip:1001@nsbc.local",
  "to": "sip:1002@nsbc.local"
}
```

### 9.3 HEPv3 Mirroring

With `hep` module loaded, SIP + RTP traffic mirrors to a HEPv3 collector (Homer / heplify-server / sngrep):

```yaml
hep:
  enabled: true
  collectors:
    - host: "127.0.0.1"
      port: 9060
      capture: all        # sip_only | rtp_only | all
```

---

## 10. ai_agent (Go voice AI) Deployment Recipe

`ai_agent` is the commercial voice-AI companion (ASR → LLM → TTS) that rides on top of
`nsbcd` + `nsbc-web`. It is **not** part of the C core — it is a standalone Go process
that subscribes to `nsbc-web` over SSE and joins the C-side `mod_ai_dialog` RTP stream
over WebSocket.

> Entry point: **`examples/event_client/go/ai_agent/cmd/agent`**. The legacy root
> `main.go` under `ai_agent/` is a demo stub and must not be deployed in production.

### 10.1 Build

```bash
# On the Linux target (Go >= 1.22). Do NOT cross-compile from Windows.
cd /home/github/nsbc/examples/event_client/go
/opt/go/bin/go build -o /home/github/nsbc/ai_agent_daemon ./ai_agent/cmd/agent/
```

### 10.2 Config (`config.ini`)

Template: `examples/event_client/go/ai_agent/config.ini`. Precedence is
CLI flags > `config.ini` > `agent.yaml` (viper) > code defaults.

| Section | Key | What it does |
|---------|-----|--------------|
| `[pg]` | `dsn` | PostgreSQL DSN — agent auto-runs DDL + pgvector on boot |
| `[jwt]` | `secret` | Admin API signing key (≥ 32 random bytes) |
| `[tenant]` | `config_dir` | Absolute path to tenant YAML directory |
| `[http]` | `listen` | Admin API listen address (`:18080`) |
| `[nsbc]` | `api_base` | `https://<nsbc-web>` — SSE + WS endpoint |
| `[nsbc]` | `api_token` | **Must** match a row in `db/web.db` `ext_api_keys` with `scope=admin`, otherwise `/ws/ai-media` returns 401 |
| `[providers]` | `asr_*` / `llm_*` / `tts_*` | Driver selection: `nway` (local TCP), `mock`, `ollama`, `deepseek` |
| `[call]` | `barge_in_rms` | VAD threshold for barge-in (2000 for typical line) |
| `[call]` | `asr_dump_dir` | Optional debug dump of per-sentence WAV + TXT |

### 10.3 systemd unit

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

### 10.4 Smoke check

1. `journalctl -u nsbc-agent` should show `SSE subscribed` and `Admin API listening on :18080`.
2. Place a call to a tenant extension routed into the AI flow. You should see
   `ws/ai-media` handshake succeed (no 401), then `session started` in the agent log.
3. CPU should stay under 1 % idle; after a 1-minute call it must not climb (the
   `sse_gateway.go` playLoop previously busy-polled a closed channel and leaked a
   goroutine pinned at 100 % — fixed on `main`).

### 10.5 Troubleshooting matrix

| Symptom | Root cause | Fix |
|---------|-----------|-----|
| Call BYE'd within ~16 ms | Both the legacy `dist/ai_agent-linux-amd64` and the new daemon are grabbing the same SSE stream | `pkill -f ai_agent-linux-amd64`; keep only the systemd-managed `ai_agent_daemon` |
| `/ws/ai-media` handshake 401 | `api_token` is not a row in `db/web.db.ext_api_keys` | `sqlite3 db/web.db "SELECT key FROM ext_api_keys WHERE scope='admin'"`; paste the raw key into `config.ini` |
| CPU pinned at 200 % after each call | `sse_gateway.go` playLoop busy-polls a closed channel | Pull latest `main`, rebuild |
| Noise in `asr_dump/*.wav` | C-side `cmd_ai_get_rx` truncated 4096-byte OAM replies to an odd byte count | Rebuild `nsbcd` (obs_control.c / call_commands.c / ai_dialog.c already on `main`) |

---

## 11. Troubleshooting

### 11.1 nsbcd Starts but No Invite Routes

**Symptom**: INVITE → 404 or rings forever, `trunks.list` shows empty.

**Checklist**:
```bash
# 1. Did nsbc-web start FIRST?
ls -la /var/run/nsbc/control.sock /var/run/nsbc/data_push.sock /var/run/nsbc/data_cmd.sock

# 2. Did nsbcd pull DB config at startup?
grep 'cfg-sync' logs/nsbcd.log
# Expect: "cfg-sync: pull_all: trunks=N, dialplan_rules=N, sip_profiles=N"

# 3. Route table empty?
echo "trunks.list" | nc -U /var/run/nsbc/control.sock

# 4. Dialplan empty?
echo "dialplan.show" | nc -U /var/run/nsbc/control.sock

# 5. Try manual reload
echo "reload" | nc -U /var/run/nsbc/control.sock
kill -HUP $(pidof nsbcd)
```

### 11.2 REGISTER Returns 403

**NEW in v0.5.0**: If your SIP profile has `auth_calls: 0`, REGISTER gets **403 Forbidden** instead of silent timeout. This is **expected behavior**:

```bash
# Check the offending profile
echo "profiles.list" | nc -U /var/run/nsbc/control.sock
# Look for auth_calls=0

# Fix: either enable registrations
#   (nsbc-web UI → SIP Profiles → check "Accept registrations")
# Or route REGISTER to a profile that accepts them
```

### 11.3 trunk Sinks Are Empty After Reload

**Checklist**:
```bash
# Is there an outbound.register_trunks YAML key?
grep register_trunks conf/nsbc.yaml

# Does DB have trunks?
sqlite3 data/nsbc.db "SELECT name,host,port,enabled,register FROM trunks;"

# After reload, did cfg_sync report pulling trunks?
grep 'cfg-sync.*trunks OK' logs/nsbcd.log

# Final check — what's in route_table NOW?
echo "trunks.list" | nc -U /var/run/nsbc/control.sock
```

### 11.4 Media One-Way Audio

```bash
# Check media bridge mode
grep 'bridge_confirm' logs/nsbcd.log | head -5
# Expect: MB_BYPASS (pass-through) or MB_RELAY (anchored) or MB_SRTP_RELAY

# Check nsbcd can reach RTP peer
# From nsbcd host:
sudo tcpdump -ni any udp port range 16384-32768

# Check firewall
sudo iptables -L -n | grep -E 'REJECT|DROP'
```

### 11.5 control.sock `cfg.pull_all` Timeouts

**Symptom**: `cfg_sync` startup retry runs out (10×500ms = 5s).

**Cause**: nsbc-web hasn't come up yet when nsbcd starts.

**Fix**:
```bash
# Ensure nsbc-web starts before nsbcd (systemd ordering below)
# Check nsbc-web logs for errors
tail -f logs/web.log

# Verify DB file exists
ls -la data/nsbc.db
sqlite3 data/nsbc.db ".tables"   # should show trunks, dialplan_rules, ...

# systemd ordering fix:
# [Unit]
# Wants=nsbc-web.service
# After=network.target nsbc-web.service
```

### 11.6 WebRTC Leg Answers Then Hangs Up (DTLS)

**Symptom**: a browser (WSS) call receives 200 OK with SDP, then BYE within a
few milliseconds and no media flows.

**What to verify**: the answer SDP must carry DTLS attributes (`a=fingerprint`,
`a=setup`) and an `a=ssrc` line per media section, and the ICE section must
advertise every reachable candidate. A leg counts as WebRTC when its SDP uses
`UDP/TLS` plus a fingerprint and `ice-ufrag`.

```bash
grep -E 'conference webrtc sdp|a=ssrc|a=fingerprint' logs/nsbcd.log | tail -20
grep -E 'candidate' logs/nsbcd.log | tail -20
grep 'is_webrtc_sdp' logs/nsbcd.log
```

**Correct configuration**: a DTLS certificate must be configured for the SIP
profile (`sip.profiles.*.media`), and `media.external_rtp_ip` must be the
address the browser can reach. nsbcd then terminates DTLS-SRTP for WebRTC legs
— including conference `local_media` legs — and bridges them to plain RTP.

### 11.7 Conference Video Black But Audio OK

**Symptom**: members hear each other, but the video window stays black.

**What to verify**: the SSRC in the outgoing RTP stream must match the `a=ssrc`
declared in the answer SDP. Browsers silently drop RTP whose SSRC was not
signalled.

```bash
grep -E 'mcu fwd slot=.*ssrc=' logs/nsbcd.log | tail -10
```

Each conference leg derives its SSRC deterministically, and the answer SDP is
built from the same values, so the two always agree:

```
audio  l->ssrc  = 0x434F4E46 ^ call_key
video  l->vssrc = l->ssrc ^ 0x56564F31
```

### 11.8 MCU Requested But Room Runs SFU

**Symptom**: a room is configured `video_mode = mcu`, but no composite canvas
appears; members only see the active speaker.

**Why**: MCU composes a fixed number of cells per layout — speaker = 1,
1+5 = 6, grid-2x2 = 4, grid-3x3 = 9 (`VIDEO_MIX_MAX`). A room with more video
members than the current layout has cells is served as SFU instead, so no
participant is silently dropped from the canvas. The engine logs a WARN and the
room reports its effective type.

**What to verify**:
```bash
grep -E 'auto downgrade mcu|config synced' logs/nsbcd.log

echo "conference board@default get room_type"  | nc -U /var/run/nsbc/control.sock
echo "conference board@default get video_caps"  | nc -U /var/run/nsbc/control.sock
# video_caps: sfu=1 mcu=1  (mcu=0 means FFmpeg / mod_av is unavailable)
```

The Web API room header also exposes `layout=<..> mcu_cap=<..>`.

**Options**: switch the layout to `speaker` (1 cell, always fits), reduce the
number of members sending video, or keep SFU. MCU for more than 9 concurrent
video sources needs a larger canvas, which is on the roadmap.

### 11.9 Ghost Registrations After nsbcd Restart

**Symptom**: after restarting nsbcd, `show registrations` or the Web UI still
lists contacts that have already expired.

**What to verify**:
```bash
grep -iE 'ghost|stale|registrar' logs/nsbcd.log | tail -20
echo "show registrations" | nc -U /var/run/nsbc/control.sock
```

The registrar reconciles the location DB against live bindings on startup, so
expired rows are removed automatically. If stale entries persist, confirm that
nsbc-web is running and reachable over UDS — the location DB is owned by the
sidecar.

---

## Appendix A: v0.5.0-beta Feature Matrix

> Historical snapshot of what v0.5.0 introduced. For the current release see
> [Appendix C](#appendix-c-v072-release-notes).

| Feature | Description | Key Command / Code Path |
|---------|-------------|------------------------|
| **Unified reload** | Both control.sock "reload" AND `kill -HUP` pull all DB tables via `cfg.pull_all` | `cfg_sync_after_reload()` |
| **Startup DB pull** | nsbc-web not up at nsbcd start? Retry 10×500ms | `cfg_sync_on_startup()` |
| **sip: literal** | Dialplan `sip:host:port` skips route_table | `dp_infer_layer_from_target()` + signaling literal branch |
| **sips: literal** | sips: prefix → default port 5061 + TLS | Same code path |
| **IPv6 literal** | `sip:[::1]:5080` supported | uri_hostport() native |
| **trunks.list** | New control.sock diagnostic command | `rt_trunk_count()` + `rt_trunk_at()` |
| **dialplan.show** | New control.sock diagnostic command | RCU atomic read of `dp_ctx.active` |
| **REGISTER 403** | external profile REGISTER → 403 Forbidden, no 32s timeout | registrar.c silent-drop → respond() |
| **cfg.pull_all** | New Rust UDS CMD_REQ: dump trunks + dialplan_rules + sip_profiles | `uds_server.rs` CMD_REQ handler |

## Appendix B: Open Issues (v0.5.0-beta)

> Historical list as of v0.5.0-beta. Items already resolved are struck through;
> unchecked items may or may not still apply — verify against current code.

| Priority | Issue | Description |
|----------|-------|-------------|
| ~~P2~~ | ~~`cfg.pull_all` only pulls 3 tables~~ | ✅ **Done**: extended to 8 — extensions, gateways, trunks, dialplan_rules, sip_profiles, queues, ivr_menus, security_blacklist (incl. fence_mode / ratelimit / auto_ban config blob) |
| P2 | `resolve <user> <ip> <profile>` command | Simulate a number resolution, output matched rule + final target |
| ~~P2~~ | ~~`help` command should categorize~~ | ✅ **Done**: cmd_registry `group` field + `cmd_help()` grouped output |
| ~~P2~~ | ~~max_calls default too high (100000)~~ | ✅ **Done**: `DEFAULT_MAX_CALLS` reduced to 4096 in `src/sip/call_session.c` |
| P2 | Silent-drop sites return 403/404 | CIDR blacklist, PERM_DENIED, `no_rule_matched` currently drop silently (anti-fingerprinting). Consider returning specific codes in DEBUG build |
| P3 | `config_change_hook` bus | Long-term architecture — replace scatter calls after reload with a hook registry |
| P2 | Test infrastructure | Official sipp XML scenarios + parameterized stress scripts (currently only ad-hoc Python scripts in `testing/`) |

---

## Appendix C: v0.7.2 Release Notes

> Capability summary for the v0.7.2 release. This is a feature overview, not a
> change history; operational detail lives in the chapters above.

### C.1 Conferencing

- Audio mixing for up to 32 members per room on a single 20 ms engine tick;
  the media fast path performs no malloc/free.
- Three video modes — SFU passthrough, active-speaker floor, and MCU
  multi-party layout (max 9 cells, `VIDEO_MIX_MAX`).
- Room type (`voice` / `sfu` / `mcu`) switches at runtime with no hangup and no
  re-INVITE. MCU requires `mod_av` + FFmpeg.
- MCU capacity is bounded by the layout's cell count (speaker = 1, 1+5 = 6,
  grid-2x2 = 4, grid-3x3 = 9). Rooms that exceed it run as SFU so the active
  speaker is never dropped.
- Speaker layout follows the active floor: the current speaker occupies the
  first cell and is never cut by the cell limit.
- The web console shows each room's `layout` and `mcu_cap`, and disables the
  MCU option when the room has more video members than cells.

Key APIs: `conf_engine_attach` / `conf_engine_detach`,
`conf_engine_video_in`, `conf_engine_set_video_ex` (returns the effective
type), `conf_engine_mcu_capacity`.

### C.2 WebRTC ↔ SIP

- DTLS-SRTP is terminated inside nsbcd for all WebRTC legs, including
  conference `local_media` legs; they bridge to plain RTP like SIP legs.
- ICE answers advertise both the host `local_ip` and `external_rtp_ip`
  candidates so browsers behind NAT can connect.
- Per-leg SSRC is deterministic and shared between the answer SDP and the
  outgoing RTP, so browsers accept conference video:

```
audio  l->ssrc  = 0x434F4E46 ^ call_key
video  l->vssrc = l->ssrc ^ 0x56564F31
```

A leg is treated as WebRTC when its SDP uses `UDP/TLS` plus a fingerprint and
`ice-ufrag`.

### C.3 IVR

- Tree-based multi-level menus with extension digit collection.
- Full collect-finish pipeline: prompts, ringback, HTTP lookup (HTTP and
  HTTPS), and failover.
- Webhook notification after digit collection.
- Visual editor: flow canvas with auto layout, search, subtree copy, JSON
  import/export, inline prompt preview, undo/redo, and unsaved-change guards.
- Field lengths (node name, clips, URL) enforced to match the core limits.

### C.4 Limits

| Constant | Value | Location |
|----------|-------|----------|
| `CE_LEG_PER_ROOM` | `MIX_MAX_MEMBERS` = 32 | `conf_engine.c` |
| `CE_MCU_W` / `H` / `FPS` | 640 / 360 / 30 | `conf_engine.c` |
| `VIDEO_MIX_MAX` | 9 (MCU cells per frame) | `video_mixer.h` |
| `MIX_MAX_MEMBERS` | 32 | `mixer.h` |

### C.5 Verification checklist

```bash
./configure 2>&1 | grep -i ffmpeg     # MCU needs FFmpeg 6.x
make -j$(nproc)

grep -E "auto downgrade mcu|config synced" logs/nsbcd.log
grep -E "mcu fwd slot=.*ssrc=" logs/nsbcd.log
```

1. A grid-2x2 room with more video members than cells runs as SFU and logs a
   downgrade warning.
2. Switching to the speaker layout keeps MCU active and follows the speaker.
3. A WebRTC browser joins over WSS with two-way audio and video.

---

**NSBC is Apache 2.0 licensed.** Copyright © 2024-2026 李浩 (Li Hao), 上海宁卫信息技术有限公司.

Cite this cookbook as: `NSBC Cookbook — v0.7.2`, 2026-12-22, `docs/cookbook.md`.
