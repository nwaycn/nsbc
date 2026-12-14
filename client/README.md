# nsip — NSBC 配套音视频软电话（使用说明）

> **简体中文** · [English](README_EN.md) · 版本：v0.5.2

nsip 是 **NSBC** 开源 SIP 全栈平台的配套软电话客户端，使用 Rust 原生栈构建，
覆盖 **Android / Windows / macOS / Linux** 四大平台，支持音视频呼叫、SRTP 加密、
TLS 信令、ICE 穿透、多账号管理，并具备通话质量 MOS 实时评估。

> 本目录仅分发 **已签名的预编译二进制**，**源码不开源**。
> 如需向 NSBC 开源仓库报告 bug 或建议新特性，请在该仓库提交 Issue。

---

## 下载与版本

最新版 v0.5.2 二进制存放于本仓库 `client/0.5.2/`：

| 平台 | 文件 | 大小 | 备注 |
|------|------|------|------|
| Windows x64 | `0.5.2/windows/nsip-desktop.exe` | ~81 MB | 单文件绿色版，双击运行 |
| Android | `0.5.2/android/nsip.apk` | ~28 MB | 直接安装包 |
| macOS | 待发布 | — | 将提供 `.dmg`（Intel + Apple Silicon） |
| Linux | 待发布 | — | 将提供 `.AppImage` / `.deb` |

> **Gitee 下载镜像（推荐）**：<https://gitee.com/nwaycn/nsip-bin/tree/master/v0.1.0>
> 微信公众号：**宁卫智能** 搜索「nsip」获取最新版本与图文教程。

---

## 快速上手（3 步）

### 1. 安装

- **Windows**：`nsip-desktop.exe` 双击即可运行（绿色版，首次运行会弹出 Windows Defender SmartScreen 提示，点「更多信息」→「仍要运行」）。
- **Android**：下载 `nsip.apk`，在「安全设置」允许未知来源后安装。首次启动需授予麦克风、摄像头、通知权限。
- **macOS / Linux**：待发布。

### 2. 添加 SIP 账号

设置 → 账号 → 「+ 添加」：

| 字段 | 示例 |
|------|------|
| 服务器 | `sip.nsbc.local` 或公网 IP |
| 传输 | UDP / TCP / TLS |
| 端口 | `5060`（TLS 用 `5061`） |
| 用户名 / 认证名 | `1001` |
| 密码 | 对应分机密码 |
| 显示名 | `张三` |
| 域 | 通常与服务器相同，留空则自动填充 |

密码在 Windows 上走 **DPAPI / Credential Manager**、macOS 走 **Keychain**，不明文落盘。

### 3. 拨打

主界面拨号盘输入号码，点击绿色接听按钮即可发起呼叫。通话中可：

- 🎙 **静音 / 取消静音**
- 🔔 **DTMF**（RFC 2833/4733，SIP INFO 可选）
- 🎥 **视频开关 / 前后镜头切换**（Android）
- ⏸ **保持 / 恢复**
- 📳 **蓝牙 / 有线耳机路由**

---

## 功能矩阵

### SIP 账号与注册

- ✅ UDP / TCP / TLS 三种传输
- ✅ Digest 认证（401 / 407 挑战）
- ✅ 注册自动刷新与过期恢复
- ✅ NAT 穿透（rport + STUN）
- ✅ **多账号独立注册**（≥ 2）
- ✅ 凭据安全存储（DPAPI / Keychain，不明文）

### 呼叫控制

- ✅ 发起 / 接听 / 拒接（200 / 486 / 603）
- ✅ 挂断：CANCEL（主叫振铃期）/ BYE（通话中）
- ✅ 通话中：静音、DTMF、保持 / 恢复
- ✅ 通话计时与状态（呼出 / 振铃 / 接通 / 结束）
- ✅ 早期媒体 / 回铃音（180 / 183）
- ✅ 盲转 / 咨询转（REFER）
- ✅ 呼叫等待与两路切换

### 音视频媒体

- 音频编码：**G.711 A/U / G.729 / G.722 / AMR-NB / AMR-WB**
- 视频编码：**H.264 / H.265 / VP8 / VP9**（严格 `m=video`，绝不混在 `m=audio`）
- ✅ RTP / RTCP，实时码率、丢包、抖动、RTT 统计
- ✅ **SRTP 加密媒体**（SDES + DTLS-SRTP）
- ✅ ICE / STUN / TURN 弱网穿透
- ✅ 回声消除 / 噪声抑制 / 自动增益
- ✅ 设备切换：麦克风 / 扬声器 / 摄像头（Windows 还支持独立振铃设备）
- ✅ 视频预览、前后镜头切换（移动端）

### 界面与诊断

- ✅ 拨号盘、通话历史（呼入 / 呼出 / 未接，可回拨）
- ✅ 账号状态（注册中 / 在线 / 失败 / 过期）
- ✅ 通话中操作面板
- ✅ 设置页：账号、音频、视频、网络、日志
- ✅ **通话质量 MOS 实时评估**（音频 MOS / 视频 MOS）
- ✅ SIP 消息日志导出（密码、Authorization 头等敏感字段自动脱敏）
- ✅ 移动端系统托盘常驻（呼出 / 快捷接听）
- ✅ **多语言**：中文 / 英文

---

## 日志与排障

### 导出日志

**设置 → 日志 → 导出**。日志文件为纯文本，SIP 报文已脱敏：

- Authorization / Proxy-Authorization 头
- WWW-Authenticate / Proxy-Authenticate 挑战
- Via / From / To 的敏感 URI 字段

### 常见问题

| 现象 | 原因 / 排查 |
|------|------------|
| 注册一直「失败」 | 1) 服务器地址 / 端口是否可达（telnet 5060 测试）<br>2) 传输协议选错：TLS 需 5061 且服务器开 TLS 监听<br>3) 账号密码是否与 PBX 分机密码一致 |
| 注册成功但呼叫无振铃 | PBX 是否把 nsip 注册的 Contact 作为被叫；抓 SIP 日志看 INVITE 是否到达 |
| 对方听不到我声音 | 1) 麦克风权限未授予（Windows → 设置 → 隐私 → 麦克风）<br>2) 通话中点一下「静音」再取消 |
| 视频黑屏 | 摄像头权限；Windows 多摄像头场景需在设置里显式选择 |
| TLS / SRTP 协商失败 | 服务器必须开启对应监听；证书问题看 SIP 日志是否有 `untrusted` |

### 上报 Bug

nsip 源码闭源，但请将问题报告提交到本仓库的 Issues：
- 请附带：**导出的日志**、**客户端版本号**、**PBX 类型 / 版本**、**现象复现步骤**

---

## 目录结构

```
client/
├── README.md            ← 本文件（简体中文）
├── README_EN.md         ← 英文使用说明
└── 0.5.2/
    ├── android/
    │   └── nsip.apk
    └── windows/
        └── nsip-desktop.exe
```

---

## 许可证声明

nsip 客户端 **闭源分发**。二进制不可二次打包、不可反编译用于商业产品集成。
NSBC 开源部分（SIP 服务器、Web 控制台、CLI）遵循本仓库根目录 [LICENSE](../LICENSE)。

© 2026 上海宁卫信息技术有限公司（Nway Communication）
