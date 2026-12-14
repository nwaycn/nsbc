# nsip — NSBC Companion SIP Softphone (User Guide)

> **English** · [简体中文](README.md) · Version: v0.5.2

**nsip** is a cross-platform SIP softphone companion app for the
[NSBC](https://github.com/nwaycn/nsbc) open-source all-in-one SIP
platform. Built as a pure-Rust stack with zero C FFI, nsip covers
**Android / Windows / macOS / Linux** with audio + video calling,
SRTP encryption, TLS signaling, ICE connectivity establishment,
multi-account management, and live MOS call-quality assessment.

> This directory ships **signed prebuilt binaries only — the source
> code is not open-sourced**. To report bugs or request new features
> please file an Issue against the NSBC open-source repository.

---

## Downloads and version

Latest release v0.5.2 binaries are staged under `client/0.5.2/`:

| Platform | File | Size | Notes |
|----------|------|------|-------|
| Windows x64 | `0.5.2/windows/nsip-desktop.exe` | ~81 MB | Portable — double-click to run |
| Android | `0.5.2/android/nsip.apk` | ~28 MB | Direct install package |
| macOS | Coming soon | — | `.dmg` (Intel + Apple Silicon) |
| Linux | Coming soon | — | `.AppImage` / `.deb` |

> **Gitee mirror (recommended)** —
> <https://gitee.com/nwaycn/nsip-bin/tree/master/v0.1.0>
> WeChat official account: *宁卫智能* — search "nsip" for latest
> release announcements and walkthrough articles.

---

## Quick Start (3 steps)

### 1. Install

- **Windows**: `nsip-desktop.exe` is self-contained. First launch may
  trigger a Windows Defender SmartScreen warning — click **More info →
  Run anyway**.
- **Android**: download `nsip.apk`, enable "install from unknown
  sources" in Security settings, then install. On first launch grant
  microphone, camera and notification permissions.
- **macOS / Linux**: coming soon.

### 2. Add a SIP account

Settings → Accounts → **+ Add**:

| Field | Example |
|-------|---------|
| Server | `sip.nsbc.local` or public IP |
| Transport | UDP / TCP / TLS |
| Port | `5060` (TLS uses `5061`) |
| Username / Auth ID | `1001` |
| Password | Extension password |
| Display name | `Zhang San` |
| Domain | usually same as server; auto-filled if left blank |

Password storage is platform-native: **DPAPI / Credential Manager**
on Windows and **Keychain** on macOS — never written in plain text.

### 3. Make a call

Dial on the home screen and tap the green handset button. During an
active call you can:

- 🎙 Mute / unmute
- 🔔 Send DTMF (RFC 2833/4733, SIP INFO optional)
- 🎥 Toggle video / switch cameras (Android)
- ⏸ Hold / retrieve
- 📳 Route audio to Bluetooth or wired headset

---

## Feature matrix

### SIP account and registration

- ✅ UDP / TCP / TLS transport
- ✅ Digest authentication (401 / 407 challenges)
- ✅ Register refresh + auto-recovery on expiration
- ✅ NAT traversal (rport + STUN)
- ✅ **Independent multi-account registration** (≥ 2)
- ✅ Secure credential storage (DPAPI / Keychain, never plaintext)

### Call control

- ✅ Originate / answer / reject (200 / 486 / 603)
- ✅ Hangup: CANCEL during ringing, BYE when confirmed
- ✅ In-call: mute, DTMF, hold / retrieve
- ✅ Call timer + state display (dialing / ringing / connected / ended)
- ✅ Early media / ringback tone (180 / 183)
- ✅ Blind / attended transfer (REFER)
- ✅ Call waiting + two-call switching

### Audio + video media

- Audio codecs: **G.711 A/U · G.729 · G.722 · AMR-NB · AMR-WB**
- Video codecs: **H.264 · H.265 · VP8 · VP9** — strictly `m=video`,
  never mixed inside `m=audio`
- ✅ RTP / RTCP with real-time bitrate, packet loss, jitter, RTT stats
- ✅ **SRTP encrypted media** (SDES + DTLS-SRTP)
- ✅ ICE / STUN / TURN for weak-network connectivity
- ✅ AEC / NS / AGC (echo cancellation / noise suppression / auto gain)
- ✅ Device switching: mic / speaker / camera (Windows also supports a
  dedicated ring device)
- ✅ Video preview, front / rear camera switch (mobile)

### UI + diagnostics

- ✅ Dial pad, call history (inbound / outbound / missed, one-tap redial)
- ✅ Account status (registering / online / failed / expired)
- ✅ In-call control panel
- ✅ Settings: accounts · audio · video · network · logging
- ✅ **Live MOS assessment** — audio MOS + video MOS
- ✅ Exportable SIP trace log (credentials-sensitive fields such as
  `Authorization`, `Proxy-Authorization`, `WWW-Authenticate` and
  `Proxy-Authenticate` are automatically redacted)
- ✅ Mobile system tray / status bar integration for quick answer
- ✅ **Localized**: Chinese + English

---

## Logs and troubleshooting

### Export logs

**Settings → Logs → Export**. SIP trace is automatically scrubbed for
plain-text secrets.

### Common symptoms

| Symptom | Diagnosis |
|---------|-----------|
| Registration stuck at "failed" | 1) Server host + port reachable? (`telnet` 5060 as a quick check)<br>2) Transport mismatch — TLS uses port 5061 and requires a TLS listener<br>3) Username / password match the PBX extension? |
| Registered but called party never rings | Does your PBX treat the registered Contact as a valid destination? Capture a SIP trace to see whether INVITE is reaching nsip. |
| Remote party cannot hear me | 1) Microphone permission denied (Windows: Settings → Privacy → Microphone)<br>2) Tap mute once to recover from a stuck mute state |
| Black video window | Camera permission missing. On multi-camera Windows devices select the right one in Settings → Video. |
| TLS / SRTP negotiation fails | Server must enable the matching listener; cert problems show up in SIP trace as `untrusted`. |

### Reporting a bug

The nsip client source is closed, but please open an Issue on this
repository with:
- **Exported trace log**
- **Client version number**
- **PBX type + version** (Asterisk / FreeSWITCH / Kamailio / ...)
- **Reproduction steps**

---

## Repository layout

```
client/
├── README.md            ← this file (Chinese)
├── README_EN.md         ← this file (English)
└── 0.5.2/
    ├── android/
    │   └── nsip.apk
    └── windows/
        └── nsip-desktop.exe
```

---

## Licensing notice

The nsip client is **distributed under a closed-source license**.
Prebuilt binaries may not be repackaged, decompiled or used as a
component of a commercial product without written consent.

The open-source NSBC SIP server, web console and CLI fall under the
Apache 2.0 license in the repository root — see [LICENSE](../LICENSE).

© 2026 Nway Communication (Shanghai Ningwei Information Technology Co., Ltd.)
