//! NSBC UDS Data Service — C core→Web direction UDS Server (REQ-DATA-SVC-002 P0, unified
//! frame protocol).
//!
//! NOTE: This module is a **reserved framework** — all frame constants, FragState,
//! build/decode helpers, and dispatch stubs are prepared for P0 but not yet wired
//! into production. `#[allow(dead_code)]` is intentional; the code IS compiled and
//! type-checked, just not invoked yet.
#![allow(dead_code)]
#![allow(unused_imports)]
//!
//!   data_push.sock — C→Rust only, carries FT_DATA_PUSH (CDR/register/runtime/audit/
//!                    session/vad/billing_settle). Fire-and-forget — NO ACK back.
//!                    C-side ring buffer self-heals on overflow.
//!   data_cmd.sock  — bidirectional, carries FT_HELLO / FT_HELLO_ACK / FT_CMD_REQ /
//!                    FT_CMD_RSP. C-side blocks on cond_wait for matching ticket.
//!
//! Frame format (fully aligned with src/include/uds_client.h):
//!   Offset  Length  Field
//!     0       1    magic         fixed 0x01
//!     1       1    frame_type    0x1=HELLO  0x2=HELLO_ACK  0x3=CMD_REQ  0x4=CMD_RSP
//!                                0x5=PUSH    0x6=ACK         0x7=HB        0xF=ERR
//!     2       4    total_len     big-endian NBO, whole-frame byte count (incl. 12B fixed hdr)
//!     6       4    ticket        big-endian NBO, REQ→RSP pairing; 0 for PUSH/HELLO/HB
//!    10       1    flags         bit0=more_fragment  bit1=compressed  bit2-7=0
//!    11       1    rsvd          set to 0
//!    12       N    payload       NBO JSON
//!
//! Fixed header = 12 bytes. payload_len = total_len - 12.
//! One recv_from = one complete datagram = one complete frame.
//!
//! Peer cred: Rust server binds, C core connect()s. AF_UNIX datagram 本就限制同机；
//! ★ P0-10 FIX: peer cred 硬校验 —— chmod 0600 挡非属主，SCM_CREDENTIALS 挡
//! 伪造 uid 的 datagram。C 侧用 SO_PASSCRED + recvmsg + uds_peer_uid_trusted()；
//! Rust 侧对称：socket 开 SO_PASSCRED，recvmsg 取 SCM_CREDENTIALS 的发送方 uid。
//! ★ 注意：绝不能用 recv_from 之后 getsockopt(SO_PEERCRED) —— 未 connect() 的
//! AF_UNIX DGRAM server socket 上该选项返回 uid=(uid_t)-1（不是发送方凭据），
//! 旧实现据此把所有 C→Web 帧判为 untrusted 丢弃 → HELLO 永不完成、同步全熔断。

use std::sync::Arc;
use std::sync::atomic::{AtomicU32, Ordering};
use std::sync::Mutex;
use std::collections::HashMap;
use tokio::sync::oneshot;

use crate::AppState;

pub const FRAME_MAGIC: u8 = 0x01;
pub const FRAME_HDR_LEN: usize = 12;

pub const FT_HELLO:       u8 = 0x01;
pub const FT_HELLO_ACK:   u8 = 0x02;
pub const FT_CMD_REQ:     u8 = 0x03;
pub const FT_CMD_RSP:     u8 = 0x04;
pub const FT_DATA_PUSH:   u8 = 0x05;
pub const FT_ACK:         u8 = 0x06;
pub const FT_HEARTBEAT:   u8 = 0x07;
pub const FT_ERROR:       u8 = 0x0F;

/* 256KB datagram-safe payload upper bound (matches C-side NSBC_MAX_PAYLOAD exactly). */
const MAX_PAYLOAD: usize = 256 * 1024;
const MAX_FRAME:  usize = FRAME_HDR_LEN + MAX_PAYLOAD;

/* ---- flags 位定义 (与 C 端 uDS_client.h 对齐) ---- */
const UDS_FLG_MORE_FRAG:   u8 = 0x01;  /* bit0: 还有后续分片 */
const UDS_FLG_COMPRESSED:  u8 = 0x02;  /* bit1: payload 已压缩（预留） */
const UDS_FRAG_TIMEOUT_MS: u64 = 3000;  /* 分片重组超时阈值 */
const UDS_FRAG_MAX_TOTAL:  usize = 64 * 1024 * 1024;  /* 重组 buffer 上限 64MB */

/* ---- Rust→C CMD_REQ 状态 (Web 发命令给 C core, 等 RSP) ----
 * ticket 生成用高位 0x80000000 区分方向（C→Rust ticket 高位为 0）。 */
static CORE_CMD_TICKET: AtomicU32 = AtomicU32::new(0x80000000);
static CORE_CMD_WAITERS: Mutex<Option<HashMap<u32, oneshot::Sender<Vec<u8>>>>> = Mutex::new(None);
/* cmd channel 持有的 UnixDatagram（Arc 共享所有权，send_core_cmd_via_uds 也用它发） */
#[cfg(unix)]
static CORE_CMD_SOCK: Mutex<Option<Arc<tokio::net::UnixDatagram>>> = Mutex::new(None);
/* C 侧 peer 的 bind 路径（与 data_cmd.sock 同目录的 nsbc_client_PID_cmd.sock），sendto 目标 */
static CORE_PEER_CMD_PATH: Mutex<Option<std::path::PathBuf>> = Mutex::new(None);

/* "核心尚未握手"错误的固定前缀 —— coreclient 用它把该错误分类成
 * CoreError::NotHandshaked（软故障：等 HELLO 即可）而不是 CoreError::Io
 * （硬故障：触发全局熔断）。见 coreclient.rs reload_via_uds。 */
pub const CORE_NOT_HANDSHAKED_ERR: &str = "CORE_PEER_CMD_PATH not known";

/* C 侧是否已经完成握手（cmd 通道上已收到过 C 侧的一帧 ⇒ peer 路径已知）。
 *
 * false ⇒ 核心还没 connect（或连了但还没发帧）⇒ 现在往核心下发命令必然失败。
 * 这是**前置状态未就绪**，不是链路故障 —— 边车启动竞态靠它区分二者：
 *   周期推送在核心 HELLO 之前跑 ⇒ 拿到 NotHandshaked ⇒ 跳过这一轮，
 *   等 on_hello → push_all 补一次全量；真断链仍然是硬故障 ⇒ 熔断。
 *
 * 非 unix 平台没有 UDS 控制通道（走 control.sock），没有握手概念 ⇒ 恒 true。 */
#[cfg(unix)]
pub fn core_peer_cmd_path_known() -> bool {
    CORE_PEER_CMD_PATH.lock().map(|pp| pp.is_some()).unwrap_or(false)
}

#[cfg(not(unix))]
pub fn core_peer_cmd_path_known() -> bool {
    true
}
/* 分片重组状态（cmd_recv_loop 内部持有，每次 loop 重置） */
struct FragState {
    ticket: u32,
    buf: Vec<u8>,
    last_ms: u64,
}
impl FragState {
    fn new() -> Self { Self { ticket: 0, buf: Vec::new(), last_ms: 0 } }
    fn reset(&mut self) { self.ticket = 0; self.buf.clear(); self.last_ms = 0; }
}

pub fn default_sock_base_path() -> std::path::PathBuf {
    std::path::PathBuf::from(std::env::var_os("NSBC_DATA_SOCK")
        .unwrap_or_else(|| "/var/run/nsbc/data.sock".into()))
}

/* Derive push / cmd socket paths from base path (mirrors C-side uds_derive_paths). */
fn derive_paths(base: &std::path::Path) -> (std::path::PathBuf, std::path::PathBuf) {
    let base_str = base.to_string_lossy();
    if let Some(dot) = base_str.rfind('.') {
        let prefix = &base_str[..dot];
        (
            std::path::PathBuf::from(format!("{prefix}_push.sock")),
            std::path::PathBuf::from(format!("{prefix}_cmd.sock")),
        )
    } else {
        (
            std::path::PathBuf::from(format!("{base_str}_push.sock")),
            std::path::PathBuf::from(format!("{base_str}_cmd.sock")),
        )
    }
}

/* -------------------------------------------------------------------------- */
/* Platform selection                                                         */
/* -------------------------------------------------------------------------- */

#[cfg(unix)]
pub fn start<C: crate::coreclient::CoreApi + Clone + Send + Sync + 'static>(
    state: Arc<AppState<C>>,
    sock_path: std::path::PathBuf,
) -> std::io::Result<tokio::task::JoinHandle<()>> {
    if let Some(parent) = sock_path.parent() {
        if !parent.as_os_str().is_empty() {
            if let Err(e) = std::fs::create_dir_all(parent) {
                eprintln!("warning: create_dir_all {}: {e}", parent.display());
            }
        }
    }

    let (push_path, cmd_path) = derive_paths(&sock_path);
    /* Clean stale socket paths from previous runs */
    for p in [&push_path, &cmd_path] {
        if p.exists() { let _ = std::fs::remove_file(p); }
    }

    let push_sock = tokio::net::UnixDatagram::bind(&push_path)?;
    let cmd_sock  = tokio::net::UnixDatagram::bind(&cmd_path)?;
    /* ★ SO_PASSCRED（Linux）：后续 recvmsg 才能取到 SCM_CREDENTIALS 的发送方 uid */
    enable_passcred(&push_sock);
    enable_passcred(&cmd_sock);

    // 安全加固（P0-10）：严格收紧两条 UDS 通道权限为 0600，失败直接返回错误（fail-closed）
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        for p in [&push_path, &cmd_path] {
            std::fs::set_permissions(p, std::fs::Permissions::from_mode(0o600))?;
            tracing::debug!(path = %p.display(), "UDS socket chmod 0600");
        }
    }
    tracing::info!(
        push = %push_path.display(),
        cmd  = %cmd_path.display(),
        "UDS Data Service bound (dual AF_UNIX DGRAM)"
    );

    /* 把 cmd_sock 存入 CORE_CMD_SOCK，send_core_cmd_via_uds 用它直接 sendto C 侧 */
    let cmd_sock_arc = Arc::new(cmd_sock);
    {
        let mut w = CORE_CMD_SOCK.lock().unwrap();
        *w = Some(cmd_sock_arc.clone());
    }

    Ok(tokio::spawn(async move {
        let push_state = state.clone();
        let cmd_state  = state.clone();

        let push_join = tokio::spawn(async move {
            if let Err(e) = push_recv_loop(push_sock, &push_state).await {
                tracing::warn!(error = %e, "UDS push loop exited");
            }
        });

        let cmd_join = tokio::spawn(async move {
            if let Err(e) = cmd_recv_loop(cmd_sock_arc, &cmd_state).await {
                tracing::warn!(error = %e, "UDS cmd loop exited");
            }
        });

        let _ = tokio::join!(push_join, cmd_join);
    }))
}

#[cfg(not(unix))]
pub fn start<C: crate::coreclient::CoreApi + Clone + Send + Sync + 'static>(
    _state: Arc<AppState<C>>,
    _sock_path: std::path::PathBuf,
) -> std::io::Result<tokio::task::JoinHandle<()>> {
    Ok(tokio::spawn(async {
        tracing::info!("UDS Data Service: not available on this platform (cfg(not(unix)))");
    }))
}

/* -------------------------------------------------------------------------- */
/* Frame decode helpers — one datagram = one frame, no reassembly              */
/* -------------------------------------------------------------------------- */

/// Decode one frame from a raw datagram buffer. Returns parsed fields on success,
/// or None on malformed magic/len. payload bytes reference `buf`.
fn decode_frame(buf: &[u8]) -> Option<(u8, u32, u32, u8, &[u8])> {
    if buf.len() < FRAME_HDR_LEN { return None; }
    if buf[0] != FRAME_MAGIC { return None; }
    let total_len = u32::from_be_bytes([buf[2], buf[3], buf[4], buf[5]]) as usize;
    if total_len < FRAME_HDR_LEN || total_len > MAX_FRAME { return None; }
    let ticket    = u32::from_be_bytes([buf[6], buf[7], buf[8], buf[9]]);
    let frame_type = buf[1];
    let flags = buf[10];
    let payload = &buf[FRAME_HDR_LEN..total_len.min(buf.len())];
    Some((frame_type, total_len as u32, ticket, flags, payload))
}

fn build_frame(frame_type: u8, ticket: u32, flags: u8, payload: &[u8]) -> Vec<u8> {
    let total_len = (FRAME_HDR_LEN + payload.len()) as u32;
    let mut out = Vec::with_capacity(total_len as usize);
    out.push(FRAME_MAGIC);
    out.push(frame_type);
    out.extend_from_slice(&total_len.to_be_bytes());
    out.extend_from_slice(&ticket.to_be_bytes());
    out.push(flags);   /* flags: bit0=more_fragment, bit1=compressed */
    out.push(0);       /* rsvd */
    out.extend_from_slice(payload);
    out
}

/// Build one or more frames: if payload fits in MAX_PAYLOAD → single frame.
/// Otherwise split into ceil(len/MAX_PAYLOAD) fragments, all sharing the same
/// ticket; first N-1 frames have flags|=UDS_FLG_MORE_FRAG.
fn build_fragmented_frames(frame_type: u8, ticket: u32, payload: &[u8]) -> Vec<Vec<u8>> {
    let chunk = MAX_PAYLOAD;
    if payload.len() <= chunk {
        return vec![build_frame(frame_type, ticket, 0, payload)];
    }
    let mut out = Vec::new();
    let mut sent = 0;
    while sent < payload.len() {
        let remaining = payload.len() - sent;
        let this_chunk = remaining.min(chunk);
        let is_last = sent + this_chunk >= payload.len();
        let flags = if is_last { 0 } else { UDS_FLG_MORE_FRAG };
        out.push(build_frame(frame_type, ticket, flags, &payload[sent..sent+this_chunk]));
        sent += this_chunk;
    }
    out
}

fn build_bad_frame_ack(ticket: u32, msg: &[u8]) -> Vec<u8> {
    let total_len = (FRAME_HDR_LEN + msg.len()) as u32;
    let mut out = Vec::with_capacity(total_len as usize);
    out.push(FRAME_MAGIC);
    out.push(FT_ACK);
    out.extend_from_slice(&total_len.to_be_bytes());
    out.extend_from_slice(&ticket.to_be_bytes());
    out.push(0);
    out.push(0);
    out.extend_from_slice(msg);
    out
}

/* 回包统一出口。以前所有回包都是 `let _ = sock.send_to(...)` —— 失败被完全
 * 吞掉，导致"C 侧 connect 成功、HELLO 发出，但永远收不到任何回包"这类故障
 * 在日志里零痕迹（典型原因：Web 与 Core 不在同一 mount namespace，
 * /tmp/nsbc_client_*.sock 在 Web 侧不存在 → ENOENT）。
 * 首 5 次 + 每 100 次打一条 WARN，正常链路零额外开销。 */
#[cfg(unix)]
async fn send_frame_to(sock: &tokio::net::UnixDatagram, path: &std::path::Path,
                       frame: &[u8], what: &str) {
    if let Err(e) = sock.send_to(frame, path).await {
        static N: AtomicU32 = AtomicU32::new(0);
        let n = N.fetch_add(1, Ordering::Relaxed);
        if n < 5 || n % 100 == 0 {
            tracing::warn!(peer = %path.display(), error = %e, frame = what,
                "UDS 回包 send_to 失败 —— C 侧收不到（检查 Web/Core 是否同一 mount namespace）");
        }
    }
}

/* -------------------------------------------------------------------------- */
/* ★ P0-10 FIX: peer cred 硬校验 helper                                      */
/* -------------------------------------------------------------------------- */

/// 一次 datagram 接收结果：字节数 + 对端 bind 路径 + 发送方 uid。
#[cfg(unix)]
struct UdsDatagram {
    n: usize,
    peer: Option<std::path::PathBuf>,
    uid: Option<u32>,
}

/// 开 SO_PASSCRED（仅 Linux 支持）：此后每次 recvmsg 都会附带 SCM_CREDENTIALS（发送方真实 uid/gid/pid）。
/// 失败只告警不阻断 —— 拿不到凭据时 uds_peer_uid_trusted 走 fail-open（chmod 0600 兜底）。
#[cfg(target_os = "linux")]
#[allow(unsafe_code)]
fn enable_passcred(sock: &tokio::net::UnixDatagram) {
    use std::os::unix::io::AsRawFd;
    let one: libc::c_int = 1;
    let rc = unsafe {
        libc::setsockopt(
            sock.as_raw_fd(),
            libc::SOL_SOCKET,
            libc::SO_PASSCRED,
            &one as *const _ as *const libc::c_void,
            std::mem::size_of_val(&one) as libc::socklen_t,
        )
    };
    if rc != 0 {
        tracing::warn!(
            error = %std::io::Error::last_os_error(),
            "UDS: setsockopt(SO_PASSCRED) failed — peer cred 只能靠 chmod 0600 兜底"
        );
    }
}

#[cfg(all(unix, not(target_os = "linux")))]
fn enable_passcred(_sock: &tokio::net::UnixDatagram) {}

/// recvmsg + SCM_CREDENTIALS（Linux）：取发送方 uid 与对端 bind 路径。
/// tokio UnixDatagram 只暴露 recv_from（拿不到 SCM_CREDENTIALS）；
/// SO_PEERCRED 在未 connect() 的 DGRAM server socket 上返回 uid=-1，不可用。
#[cfg(target_os = "linux")]
#[allow(unsafe_code)]
fn recvmsg_with_cred(
    fd: std::os::unix::io::RawFd,
    buf: &mut [u8],
) -> std::io::Result<UdsDatagram> {
    let mut sa: libc::sockaddr_un = unsafe { std::mem::zeroed() };
    let mut iov = libc::iovec {
        iov_base: buf.as_mut_ptr() as *mut libc::c_void,
        iov_len: buf.len(),
    };
    /* SCM_CREDENTIALS 只有一条 cmsghdr + ucred，按 8 字节对齐避免 Rust 未对齐引用 UB */
    #[repr(C, align(8))]
    struct CmsgBuf([u8; 128]);
    let mut ctrl = CmsgBuf([0u8; 128]);
    let mut msg: libc::msghdr = unsafe { std::mem::zeroed() };
    msg.msg_name = &mut sa as *mut _ as *mut libc::c_void;
    msg.msg_namelen = std::mem::size_of::<libc::sockaddr_un>() as libc::socklen_t;
    msg.msg_iov = &mut iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl.0.as_mut_ptr() as *mut libc::c_void;
    msg.msg_controllen = ctrl.0.len() as _;

    let n = unsafe { libc::recvmsg(fd, &mut msg, libc::MSG_DONTWAIT) };
    if n < 0 {
        return Err(std::io::Error::last_os_error());
    }

    /* 对端 bind 路径（C 侧 socket 源地址，回包 sendto 目标） */
    let peer = {
        const SA_FAMILY_LEN: usize = std::mem::size_of::<libc::sa_family_t>();
        let namelen = msg.msg_namelen as usize;
        if namelen > SA_FAMILY_LEN && sa.sun_family as i32 == libc::AF_UNIX {
            let plen = (namelen - SA_FAMILY_LEN).min(sa.sun_path.len());
            let bytes = unsafe {
                std::slice::from_raw_parts(sa.sun_path.as_ptr() as *const u8, plen)
            };
            let end = bytes.iter().position(|&b| b == 0).unwrap_or(bytes.len());
            if end > 0 {
                use std::os::unix::ffi::OsStrExt;
                Some(std::path::PathBuf::from(std::ffi::OsStr::from_bytes(
                    &bytes[..end],
                )))
            } else {
                None
            }
        } else {
            None
        }
    };

    /* 发送方 uid —— SO_PASSCRED 打开时由内核填充 SCM_CREDENTIALS */
    let mut uid = None;
    if (msg.msg_flags & libc::MSG_CTRUNC) == 0 {
        let mut cmsg = unsafe { libc::CMSG_FIRSTHDR(&msg) };
        while !cmsg.is_null() {
            let hdr = unsafe { &*cmsg };
            if hdr.cmsg_level == libc::SOL_SOCKET
                && hdr.cmsg_type == libc::SCM_CREDENTIALS
                && (hdr.cmsg_len as usize)
                    >= (unsafe { libc::CMSG_LEN(std::mem::size_of::<libc::ucred>() as u32) } as usize)
            {
                let cred = unsafe {
                    std::ptr::read_unaligned(libc::CMSG_DATA(cmsg) as *const libc::ucred)
                };
                uid = Some(cred.uid);
                break;
            }
            cmsg = unsafe { libc::CMSG_NXTHDR(&msg, cmsg) };
        }
    }

    Ok(UdsDatagram { n: n as usize, peer, uid })
}

/// 收发一体：Linux 走 recvmsg + SCM_CREDENTIALS；非 Linux Unix（如 macOS）退回 recv_from + chmod 0600。
#[cfg(target_os = "linux")]
async fn recv_uds_datagram(
    sock: &tokio::net::UnixDatagram,
    buf: &mut [u8],
) -> std::io::Result<UdsDatagram> {
    use std::os::unix::io::AsRawFd;
    let fd = sock.as_raw_fd();
    sock.async_io(tokio::io::Interest::READABLE, || {
        recvmsg_with_cred(fd, &mut *buf)
    })
    .await
}

#[cfg(all(unix, not(target_os = "linux")))]
async fn recv_uds_datagram(
    sock: &tokio::net::UnixDatagram,
    buf: &mut [u8],
) -> std::io::Result<UdsDatagram> {
    let (n, addr) = sock.recv_from(buf).await?;
    let peer = addr.as_pathname().map(|p| p.to_path_buf());
    Ok(UdsDatagram { n, peer, uid: None })
}

/// 校验发送方 uid：同 uid 或 root 可信。拿不到凭据（None）时 fail-open ——
/// chmod 0600 的 socket 文件仍是访问边界（与旧 rc!=0 分支语义一致）。
#[cfg(unix)]
#[allow(unsafe_code)]
fn uds_peer_uid_trusted(uid: Option<u32>) -> bool {
    let Some(uid) = uid else {
        static WARNED: std::sync::atomic::AtomicBool =
            std::sync::atomic::AtomicBool::new(false);
        if !WARNED.swap(true, std::sync::atomic::Ordering::Relaxed) {
            tracing::warn!(
                "UDS: SCM_CREDENTIALS absent — peer cred not enforced (chmod 0600 remains)"
            );
        }
        return true;
    };
    let self_uid = unsafe { libc::geteuid() };
    if uid == self_uid || uid == 0 {
        true
    } else {
        static DROPPED: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(0);
        let n = DROPPED.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
        if n % 100 == 0 {
            tracing::warn!(peer_uid = uid, self_uid,
                "UDS: dropped datagram from untrusted uid");
        }
        false
    }
}

/* -------------------------------------------------------------------------- */
/* Push recv loop — fire-and-forget, NO ACK back                              */
/* -------------------------------------------------------------------------- */

#[cfg(unix)]
async fn push_recv_loop<C: crate::coreclient::CoreApi + Clone + Send + Sync + 'static>(
    sock: tokio::net::UnixDatagram,
    state: &Arc<AppState<C>>,
) -> std::io::Result<()> {
    let mut buf = vec![0u8; MAX_FRAME];
    loop {
        let dgram = match recv_uds_datagram(&sock, &mut buf).await {
            Ok(v) => v,
            Err(e) => {
                /* ★ 以前 recv_from 出错直接 `?` 返回 → push 通道永久死掉，
                 * 而 socket 仍 bound，C 侧继续"连接成功"往里灌事件，全部丢失。
                 * 改成不退出：打日志 + 200ms 退避继续收。 */
                static ERR_N: AtomicU32 = AtomicU32::new(0);
                let en = ERR_N.fetch_add(1, Ordering::Relaxed);
                if en < 5 || en % 100 == 0 {
                    tracing::warn!(error = %e, "UDS push recvmsg 错误 —— 不退出，200ms 后继续");
                }
                tokio::time::sleep(std::time::Duration::from_millis(200)).await;
                continue;
            }
        };
        /* ★ P0-10 FIX: 硬校验 peer uid —— 同用户或 root 才放行（uid 来自 SCM_CREDENTIALS） */
        if !uds_peer_uid_trusted(dgram.uid) { continue; }
        let n = dgram.n;
        let frame = match decode_frame(&buf[..n]) {
            Some(f) => f,
            None => {
                tracing::debug!("push: malformed frame, dropped");
                continue;
            }
        };
        let (frame_type, _total, _ticket, _flags, payload) = frame;
        let payload_str = String::from_utf8_lossy(payload).to_string();

        match frame_type {
            FT_DATA_PUSH => {
                /* ★ P1-34 FIX: dispatch_push 内部有多次 DB round-trip（billing_settle 2 次 + insert_audit 1 次），
                 * 之前 await 会阻塞 recv_from 循环 → C 侧 datagram 堆在内核 ring → 溢出丢事件。
                 * 改成 spawn 独立 task —— 接收循环立即返回接下一个 datagram。
                 * billing_settle 扣余额：按 account 独立 key，不同 account 互不影响；
                 * 同一 call 只推一次 settle（C 侧 call 结束事件源唯一），无并发扣余额风险。
                 *
                 * 同时 spawn 可能瞬间堆积大量 dispatch_push task —— P1-35 fallback 已加
                 * Semaphore(16) 限流 spawn 兜底；spawn 的 task 内部 DB 写走 DbBatch channel。 */
                let state_clone = state.clone();
                tokio::spawn(async move {
                    if let Err(e) = dispatch_push(&payload_str, &state_clone).await {
                        /* 带上 kind —— 只看 "missing call_id" 无法定位是哪类推送。
                         * kind 从 payload 里取（解析失败时为空）。 */
                        let kind = serde_json::from_str::<serde_json::Value>(&payload_str)
                            .ok()
                            .and_then(|v| v.get("kind").and_then(|x| x.as_str()).map(str::to_string))
                            .unwrap_or_default();
                        tracing::warn!(kind, error = %e, "push dispatch failed (spawned)");
                    }
                });
            }
            FT_HELLO => {
                /* Hello sometimes arrives on wrong channel if C-side misconfig.
                 * Forward to sync module (no need to reply here). */
                crate::sync::on_hello(state.clone());
            }
            other => {
                tracing::debug!(frame_type = other, "push channel: unexpected frame type");
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Cmd recv loop — bidirectional REQ/RSP + HELLO + fragment reassembly        */
/* -------------------------------------------------------------------------- */

#[cfg(unix)]
async fn cmd_recv_loop<C: crate::coreclient::CoreApi + Clone + Send + Sync + 'static>(
    sock: Arc<tokio::net::UnixDatagram>,
    state: &Arc<AppState<C>>,
) -> std::io::Result<()> {
    /* 初始化 CORE_CMD_WAITERS（send_core_cmd_via_uds 暴露给 coreclient.rs 用） */
    {
        let mut w = CORE_CMD_WAITERS.lock().unwrap();
        if w.is_none() {
            *w = Some(HashMap::new());
        }
    }

    let mut buf = vec![0u8; MAX_FRAME];
    let mut frag = FragState::new();

    loop {
        let dgram = match recv_uds_datagram(sock.as_ref(), &mut buf).await {
            Ok(v) => v,
            Err(e) => {
                /* ★ 以前 recv_from 出错直接 `?` 返回 → cmd 通道永久死掉，
                 * 而 socket 仍 bound，于是 C 侧 connect() 永远成功、HELLO 永远
                 * 没人读，表现为"连上了但一个回包都没有"，只能重启 Web 才恢复。
                 * 改成不退出：打日志 + 200ms 退避继续收（保持同一 inode，
                 * C 侧现有连接无需重建）。 */
                static ERR_N: AtomicU32 = AtomicU32::new(0);
                let en = ERR_N.fetch_add(1, Ordering::Relaxed);
                if en < 5 || en % 100 == 0 {
                    tracing::warn!(error = %e, "UDS cmd recvmsg 错误 —— 不退出，200ms 后继续");
                }
                tokio::time::sleep(std::time::Duration::from_millis(200)).await;
                continue;
            }
        };
        /* ★ P0-10 FIX: 硬校验 peer uid —— 同用户或 root 才放行（uid 来自 SCM_CREDENTIALS） */
        if !uds_peer_uid_trusted(dgram.uid) { continue; }
        let n = dgram.n;
        let peer = dgram.peer;
        /* 每次收到 C 侧消息，记录 peer 路径 —— 这就是 send_core_cmd_via_uds 要 sendto 的目标 */
        if let Some(p) = peer.as_deref() {
            let is_first_connect = {
                let mut pp = CORE_PEER_CMD_PATH.lock().unwrap();
                // 先判断旧值再写回：原实现写完 `*pp = Some(p)` 之后才比较，恒为 false。
                let first = pp.as_deref() != Some(p);
                if first {
                    tracing::info!(peer = %p.display(), "C side connected (cmd peer path recorded)");
                    *pp = Some(p.to_path_buf());
                }
                first
            };
            /* 第一次连接 / peer 变化 → 立即 push_all 绕过 cooldown */
            if is_first_connect {
                /* 先清除所有 kind cooldown —— Web 启动后周期性同步可能先跑失败，
                 * 已经把所有 kind 标记为 cooldown 了 */
                crate::sync::clear_all_cooldowns();
                let state_clone = state.clone();
                tokio::spawn(async move {
                    tracing::info!("C 侧刚连上 —— 立即 push_all");
                    crate::sync::push_all(state_clone).await;
                });
            }
        }
        let frame = match decode_frame(&buf[..n]) {
            Some(f) => f,
            None => {
                if let Some(p) = peer.as_deref() {
                    let ack = build_bad_frame_ack(0, b"invalid frame");
                    send_frame_to(sock.as_ref(), p, &ack, "bad_frame_ack").await;
                }
                continue;
            }
        };
        let (frame_type, _total, ticket, flags, payload) = frame;

        /* ---- 分片重组 ---- */
        let is_last = (flags & UDS_FLG_MORE_FRAG) == 0;
        if !is_last {
            /* 中间分片：累积 */
            if frag.ticket != ticket { frag.reset(); }
            let new_len = frag.buf.len() + payload.len();
            if new_len > UDS_FRAG_MAX_TOTAL {
                tracing::warn!(ticket, "fragment too large, dropping");
                frag.reset();
                continue;
            }
            frag.buf.extend_from_slice(payload);
            frag.ticket = ticket;
            frag.last_ms = now_ms();
            continue;
        }

        /* 最后一片：拼完整 payload */
        let full_payload: Vec<u8> = if frag.ticket == ticket && !frag.buf.is_empty() {
            let mut complete = std::mem::take(&mut frag.buf);
            complete.extend_from_slice(payload);
            frag.reset();
            complete
        } else {
            payload.to_vec()
        };

        let is_rust_originated = (ticket & 0x80000000) != 0;

        /* ---- Rust→C CMD_RSP 匹配（Web 发的命令回来了） ---- */
        if frame_type == FT_CMD_RSP && is_rust_originated {
            let mut w = CORE_CMD_WAITERS.lock().unwrap();
            if let Some(map) = w.as_mut() {
                if let Some(tx) = map.remove(&ticket) {
                    let _ = tx.send(full_payload);
                    continue;  /* 成功匹配，跳过下面的 CMD_REQ 分发 */
                }
            }
        }

        /* ---- C→Rust CMD_REQ（cmd_recv_loop 原生处理的请求） ---- */
        if frame_type == FT_CMD_REQ && !is_rust_originated {
            let payload_str = String::from_utf8_lossy(&full_payload).to_string();
            /* dispatch_cmd_req 内部可能阻塞数秒（core 命令 / DB）——放到独立 task，
             * 否则会卡住同一循环里的 HELLO / CMD_RSP 处理。
             * 响应通过 ticket 回写，C 侧按 ticket 匹配，因此乱序完成是安全的；
             * 同一 socket 的 send_to 由内核按 datagram 原子投递，不会串包。 */
            let sock = sock.clone();
            let state = state.clone();
            let peer_path = peer.clone();
            tokio::spawn(async move {
                let (ft, body) = match dispatch_cmd_req(&payload_str, &state).await {
                    Ok(body) => (FT_CMD_RSP, body.into_bytes()),
                    Err(e) => (FT_CMD_RSP, serde_json::json!({
                        "ok": false, "reason": "bad_request", "error": e
                    }).to_string().into_bytes()),
                };
                let frames = build_fragmented_frames(ft, ticket, &body);
                if let Some(p) = peer_path {
                    for f in frames {
                        send_frame_to(sock.as_ref(), &p, &f, "cmd_rsp").await;
                    }
                }
            });
            continue;
        }

        /* ---- 其他帧类型 ---- */
        let payload_str = String::from_utf8_lossy(&full_payload).to_string();
        let resp: Option<(u8, Vec<u8>)> = match frame_type {
            FT_HELLO => {
                crate::sync::on_hello(state.clone());
                Some((FT_HELLO_ACK, serde_json::json!({"ok": true}).to_string().into_bytes()))
            }
            FT_HEARTBEAT => Some((FT_ACK, serde_json::json!({"ok": true}).to_string().into_bytes())),
            FT_DATA_PUSH => {
                if let Err(e) = dispatch_push(&payload_str, state).await {
                    tracing::warn!(error = %e, "cmd channel push fallback failed");
                }
                None
            }
            FT_ERROR => {
                tracing::warn!(payload = %payload_str, "C side UDS error frame");
                None
            }
            FT_HELLO_ACK | FT_CMD_RSP | FT_ACK => None, /* 静默 */
            other => {
                tracing::debug!(frame_type = other, "unknown UDS frame type");
                None
            }
        };

        if let Some((ft, body)) = resp {
            let frames = build_fragmented_frames(ft, ticket, &body);
            if let Some(p) = peer.as_deref() {
                for f in frames {
                    send_frame_to(sock.as_ref(), p, &f, "resp").await;
                }
            } else {
                /* C 侧 socket 没 bind 源路径 → 收不到任何回包，必须留痕 */
                static NONAME_N: AtomicU32 = AtomicU32::new(0);
                if NONAME_N.fetch_add(1, Ordering::Relaxed) < 3 {
                    tracing::warn!(frame_type = ft,
                        "UDS 回包无对端路径（C 侧未 bind 源路径）—— 回包丢弃");
                }
            }
        }
    }
}

/// 当前时间戳（ms，供分片超时用）
fn now_ms() -> u64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

/* -------------------------------------------------------------------------- */
/* send_core_cmd_via_uds —— Web→C 命令发送 + 分片 + 等待 RSP                  */
/* -------------------------------------------------------------------------- */

/// Send a command to C core via data_cmd.sock UDS frame protocol.
/// Handles fragmentation automatically if payload exceeds MAX_PAYLOAD.
/// Returns the raw RSP bytes from C core (may also be fragmented on C→Rust path,
/// reassembled by cmd_recv_loop before being delivered here).
///
/// 方式 D 实现：从 cmd_recv_loop 持有的 Arc<UnixDatagram> 直接 sendto C 侧的 peer
/// 路径（与 data_cmd.sock 同目录的 nsbc_client_PID_cmd.sock），绕过临时 client 的 loopback bug。
///
/// The actual RSP delivery is routed through cmd_recv_loop + CORE_CMD_WAITERS map,
/// so this function blocks on oneshot::Receiver until timeout.
#[cfg(unix)]
pub async fn send_core_cmd_via_uds(
    _sock_path: &std::path::Path,
    cmd_text: &str,
    timeout_ms: u64,
) -> Result<Vec<u8>, String> {
    let cmd_payload = cmd_text.as_bytes();
    let ticket = CORE_CMD_TICKET.fetch_add(1, Ordering::Relaxed);

    /* 注册等待者 */
    let (tx, rx) = oneshot::channel();
    {
        let mut w = CORE_CMD_WAITERS.lock().map_err(|e| e.to_string())?;
        if let Some(map) = w.as_mut() {
            map.insert(ticket, tx);
        } else {
            return Err("CORE_CMD_WAITERS not initialized".into());
        }
    }

    /* 构造分片帧 */
    let frames = build_fragmented_frames(FT_CMD_REQ, ticket, cmd_payload);

    /* 从 CORE_CMD_SOCK 拿 cmd_recv_loop 持有的 socket
     * 从 CORE_PEER_CMD_PATH 拿 C 侧 bind 的 peer 路径 */
    let (sock_arc, peer_path) = {
        let s = CORE_CMD_SOCK.lock().unwrap().clone()
            .ok_or_else(|| "CORE_CMD_SOCK not initialized (UDS service not started?)".to_string())?;
        let p = CORE_PEER_CMD_PATH.lock().unwrap().clone()
            .ok_or_else(|| "CORE_PEER_CMD_PATH not known — C side hasn't sent any frame yet".to_string())?;
        (s, p)
    };

    tracing::debug!(
        ticket,
        frame_count = frames.len(),
        payload_bytes = cmd_payload.len(),
        peer = %peer_path.display(),
        "Web→C CMD_REQ sendto"
    );

    /* 直接 sendto C 侧 peer，绕过临时 client loopback bug */
    for frame in &frames {
        sock_arc.send_to(frame, &peer_path).await
            .map_err(|e| format!("sendto CMD_REQ fragment to {}: {e}", peer_path.display()))?;
    }

    /* 等 RSP —— 来自 cmd_recv_loop 通过 oneshot 唤醒 */
    let timeout = std::time::Duration::from_millis(timeout_ms);
    match tokio::time::timeout(timeout, rx).await {
        Ok(Ok(data)) => Ok(data),
        Ok(Err(_)) => Err(format!("CMD_REQ ticket={ticket} dropped (cmd_recv_loop exited)")),
        Err(_) => {
            /* 超时 —— 清理等待者 */
            let mut w = CORE_CMD_WAITERS.lock().map_err(|e| e.to_string())?;
            if let Some(map) = w.as_mut() { map.remove(&ticket); }
            Err(format!("CMD_REQ ticket={ticket} timed out after {timeout_ms}ms"))
        }
    }
}

/* ========================================================================
 *  PUSH / CMD dispatch handlers (kept verbatim from stream era — logic
 *  is identical, only transport framing changed above).
 * ======================================================================*/

/// DATA_PUSH payload dispatch. payload = {"kind":"...", "payload":...}
async fn dispatch_push<C: crate::coreclient::CoreApi + Clone + Send + Sync + 'static>(
    payload: &str,
    state: &Arc<AppState<C>>,
) -> Result<String, String> {
    let root: serde_json::Value = serde_json::from_str(payload)
        .map_err(|e| format!("invalid frame JSON: {e}"))?;
    let kind = root.get("kind").and_then(|x| x.as_str()).unwrap_or("");
    let body = root.get("payload").cloned().unwrap_or(serde_json::Value::Null);

    if !state.db.is_available() {
        return Err("DB not configured".into());
    }
    tracing::debug!(kind, "UDS frame received, payload_len={}", payload.len());

    let ok = match kind {
        "cdr" => submit_cdr(&state.db, &body),
        "register" => submit_register(&state.db, &body),
        /* C 侧 ACTIVE 冷启动：清掉重启前遗留的注册快照（loc_db 为空 = DB 是唯一真相）。
         * HA 场景由 C 侧 role 守卫保证只有 ACTIVE 才会发。 */
        "register_clear" => clear_registrations_before(&state.db, &body).await,
        "runtime" => submit_runtime(&state.db, &body),
        "audit" => insert_audit(&state.db, &body).await,
        "session" => {
            let r = submit_session(&state.db, &body);
            if r.is_ok() {
                // nsbc-esl-web §8#1: SESSION event fan-out to /calls/stream (SSE)
                let evt = serde_json::json!({"kind": "session", "payload": body}).to_string();
                let _ = state.calls_tx.send(evt);
            }
            r
        }
        "vad_event" => {
            let evt = serde_json::json!({"kind": "vad_event", "payload": body}).to_string();
            let _ = state.vad_tx.send(evt);
            Ok(())
        },
        // G1: C 侧 billing.c END settle 成功后推 billing_settle
        // payload: {"account_key":"tenant:1:extension:1000","call_id":"xxx","charge_uc":-150000,"billsec":185}
        "billing_settle" => {
            let ak = body.get("account_key").and_then(|x| x.as_str()).unwrap_or("");
            let call_id = body.get("call_id").and_then(|x| x.as_str()).unwrap_or("");
            let charge_uc = body.get("charge_uc").and_then(|x| x.as_i64()).unwrap_or(0);
            /* 幂等键：account_id + call_id + call_start_ms（Call-ID 复用不再漏扣） */
            let start_ms = body.get("start_ms").and_then(|x| x.as_i64());
            let billsec = body.get("billsec").and_then(|x| x.as_i64());
            if ak.is_empty() || call_id.is_empty() {
                return Err("billing_settle missing account_key or call_id".into());
            }
            // account_key 查 account_id — 账户不存在可能是中继付费场景，跳过不写流水
            let acct = state.db.get_account_by_key(ak).await
                .map_err(|e| format!("billing_settle db err: {e}"))?;
            if let Some(acct) = acct {
                let remark = billsec.map(|s| format!("billsec={s}"));
                state.db.settle_billing(acct.id, call_id, start_ms, -charge_uc,
                                        remark.as_deref(), None).await
                    .map_err(|e| format!("billing_settle settle_billing err: {e}"))?;
                tracing::info!(account_key = ak, call_id, charge_uc,
                    start_ms = start_ms.unwrap_or(0), acct.id,
                    "billing_settle: call_charge written to billing_transactions");
            } else {
                tracing::debug!(account_key = ak, call_id, "billing_settle: account not found in DB — skipping");
            }
            Ok(())
        },
        "" => return Err("missing kind".into()),
        _ => return Err(format!("unknown kind={kind}")),
    };

    match ok {
        Ok(()) => Ok(serde_json::json!({"ok": true, "kind": kind}).to_string()),
        Err(e) => Err(e),
    }
}

/// CMD_REQ payload dispatch: C core real-time query (REQ-DATA-SVC-003 hybrid fallback).
///
/// payload = {"cmd":"ext.ha1","user":"1000","realm":"nsbc.local"},
/// used when REGISTER auth misses in C-side in-memory table → query Web DB via UDS.
/// Reply is always Ok(body) (errors encoded in reason); Err only for JSON parse failure.
/// Reason semantics (agreed with C-side negative-cache TTL):
///   not_found / disabled → negative cache 30s; db_error → negative cache 3s
async fn dispatch_cmd_req<C: crate::coreclient::CoreApi + Clone + Send + Sync + 'static>(
    payload: &str,
    state: &Arc<AppState<C>>,
) -> Result<String, String> {
    let root: serde_json::Value = serde_json::from_str(payload)
        .map_err(|e| format!("invalid frame JSON: {e}"))?;
    let cmd   = root.get("cmd").and_then(|x| x.as_str()).unwrap_or("");
    let user  = root.get("user").and_then(|x| x.as_str()).unwrap_or("");
    let realm = root.get("realm").and_then(|x| x.as_str()).unwrap_or("");

    match cmd {
        "ext.ha1" => {
            if user.is_empty() {
                return Ok(serde_json::json!({"ok": false, "reason": "bad_request"}).to_string());
            }
            if !state.db.is_available() {
                return Ok(serde_json::json!({"ok": false, "reason": "db_error"}).to_string());
            }
            let row = match state.db.get_extension_by_eaor(user, realm).await {
                Ok(v) => v,
                Err(e) => {
                    tracing::warn!(user, realm, error = %e, "ext.ha1 db query failed");
                    return Ok(serde_json::json!({"ok": false, "reason": "db_error"}).to_string());
                }
            };
            let Some(x) = row else {
                return Ok(serde_json::json!({"ok": false, "reason": "not_found"}).to_string());
            };
            if x.enabled == 0 {
                return Ok(serde_json::json!({"ok": false, "reason": "disabled"}).to_string());
            }
            Ok(serde_json::json!({
                "ok": true,
                "ha1": x.ha1,
                "clip": x.clip,
                "clir": x.clir != 0,
                "max_contacts": x.max_contacts,
            }).to_string())
        }
        /* ---- cfg.pull_all：C core 启动/reload 时拉全量 enabled 配置表 ----
         * C 侧发 {"cmd":"cfg.pull_all"}，返回小表的 enabled 行 JSON。
         *
         * 大表（extensions）不分发在此通道：
         *   90000 extensions × ~140B = 12.6MB → 超过 NSBC_MAX_FRAME → 无限
         *   frame-len-invalid loop。extensions 走独立的 extensions.reload 推送。
         *
         * C 侧 cfg_sync.c accept_missing=1 已容忍 extensions key 缺失。
         * 其他 7 张小表（gateways/trunks/dprules/profiles/queues/ivr_menus/
         * security_blacklist）加起来 < 100KB，UDS 单帧完全装得下。 */
        "cfg.pull_all" => {
            if !state.db.is_available() {
                return Ok(serde_json::json!({"ok": false, "reason": "db_not_ready"}).to_string());
            }
            // 大表 extensions 不分发（走独立 extensions.reload）
            let ext_count = state.db.count_enabled_extensions().await.unwrap_or(0);
            let large_ext = ext_count > 5000;

            // --- gateways ---
            let gateways = state.db.list_enabled_gateways().await.unwrap_or_default();

            // --- trunks ---
            let trunks = state.db.list_enabled_trunks().await.unwrap_or_default();

            // --- dialplan_rules ---
            let dprules = state.db.list_enabled_dialplan_rules(None).await.unwrap_or_default();

            // --- sip_profiles ---
            let profiles = state.db.list_enabled_sip_profiles().await.unwrap_or_default();

            // --- queues: list_enabled_queues 返回 (Queue, tenant_name) tuple，展开 members_json ---
            let q_rows = state.db.list_enabled_queues().await.unwrap_or_default();
            let queues: Vec<crate::sync::QueueSyncDto> = q_rows.into_iter().map(|(q, tenant_name)| {
                let members = crate::sync::normalize_queue_members(&q.members_json);
                crate::sync::QueueSyncDto {
                    tenant: tenant_name,
                    name: q.name.clone(),
                    enabled: q.enabled != 0,
                    strategy: q.ring_strategy.clone(),
                    max_wait_s: q.max_wait_sec,
                    wrap_time_s: q.wrap_time_s,
                    require_skill: q.require_skill.clone(),
                    overflow: q.overflow.clone(),
                    moh_sound: q.moh_sound.clone(),
                    members,
                }
            }).collect();

            // --- ivr_menus ---
            let ivr_menus = state.db.list_enabled_ivr_menus().await.unwrap_or_default();

            // --- security_blacklist: 含 fence_mode + method_blocked + auto_ban 等 ---
            let bl_rows = state.db.list_enabled_security_blacklist().await.unwrap_or_default();
            let bl_dtos: Vec<_> = bl_rows.iter().map(crate::sync::BlacklistSyncDto::from).collect();
            let sec_cfg = state.db.get_security_config().await.unwrap_or_default();
            let security_blacklist = serde_json::json!({
                "fence_mode":               sec_cfg.fence_mode,
                "method_blocked":           sec_cfg.method_blocked,
                "auto_ban":                 sec_cfg.auto_ban,
                "authfail_threshold":       sec_cfg.authfail_threshold,
                "authfail_window_s":        sec_cfg.authfail_window_s,
                "ban_duration_s":           sec_cfg.ban_duration_s,
                "ratelimit_regs":           sec_cfg.ratelimit_regs,
                "ratelimit_window_s":       sec_cfg.ratelimit_window_s,
                "ratelimit_invites":        sec_cfg.ratelimit_invites,
                "ratelimit_invites_active": sec_cfg.ratelimit_invites_active,
                "rules":                    bl_dtos,
            });

            tracing::info!(
                ext_total = ext_count,
                ext_in_response = if large_ext { "skipped(large)" } else { "included" },
                gateways = gateways.len(),
                trunks = trunks.len(),
                dprules = dprules.len(),
                profiles = profiles.len(),
                queues = queues.len(),
                ivr_menus = ivr_menus.len(),
                security_rules = bl_dtos.len(),
                "cfg.pull_all requested by C core"
            );

            // 大表 extensions 从拉取通道剥离，走独立 extensions.reload
            let extensions_payload: Option<Vec<_>> = if large_ext {
                None
            } else {
                let ext_rows = state.db.list_enabled_extensions().await.unwrap_or_default();
                Some(ext_rows.iter().map(crate::sync::ExtSyncDto::from).collect())
            };

            let mut resp = serde_json::json!({
                "ok": true,
                "gateways": gateways,
                "trunks": trunks,
                "dialplan_rules": dprules,
                "sip_profiles": profiles,
                "queues": queues,
                "ivr_menus": ivr_menus,
                "security_blacklist": security_blacklist,
            });
            if let Some(ext) = extensions_payload {
                resp["extensions"] = serde_json::json!(ext);
            } else {
                resp["extensions_large_skipped"] = serde_json::json!(true);
            }
            Ok(resp.to_string())
        }
        "" => Ok(serde_json::json!({"ok": false, "reason": "bad_request"}).to_string()),
        _ => {
            tracing::warn!(cmd, "unknown CMD_REQ");
            Ok(serde_json::json!({"ok": false, "reason": "unknown_cmd"}).to_string())
        }
    }
}

/* -------------------------------------------------------------------------- */
/* DB helpers (kept verbatim from stream era)                                  */
/* -------------------------------------------------------------------------- */

fn submit_cdr(db: &crate::db::Db, v: &serde_json::Value) -> Result<(), String> {
    let call_id = v.get("call_id").and_then(|x| x.as_str()).unwrap_or("");
    if call_id.is_empty() {
        return Err("missing call_id".into());
    }
    let req = |k: &str| v.get(k).and_then(|x| x.as_str()).unwrap_or("").to_string();
    let ms = |k: &str| v.get(k).and_then(|x| x.as_u64()).unwrap_or(0);
    let num = |k: &str| v.get(k).and_then(|x| x.as_i64()).unwrap_or(0) as u32;
    let from_ip   = opt_str(v, "from_ip");
    let codec_a   = opt_str(v, "codec_a");
    let codec_b   = opt_str(v, "codec_b");
    let a_peer_ip = opt_str(v, "a_peer_ip");
    let b_peer_ip = opt_str(v, "b_peer_ip");
    let is_malicious = v.get("is_malicious").and_then(|x| x.as_u64()).unwrap_or(0) as u8;
    let threat_reason = opt_str(v, "threat_reason");
    db.submit_cdr(
        call_id.to_string(),
        opt_str(v, "tenant"),
        req("from"),
        req("to"),
        opt_str(v, "trunk"),
        opt_str(v, "rec_path"),
        req("dir"),
        req("phase"),
        req("disposition"),
        ms("start_ms"),
        ms("answer_ms"),
        ms("end_ms"),
        num("billsec"),
        num("duration_s"),
        v.get("cause").and_then(|x| x.as_i64()).unwrap_or(0) as i32,
        v.get("emergency").and_then(|x| x.as_bool()).unwrap_or(false),
        from_ip,
        codec_a,
        codec_b,
        a_peer_ip,
        b_peer_ip,
        is_malicious,
        threat_reason,
        /* 需求 V1.2：中继分列 + 命中规则 + 计费归属腿 */
        v.get("rule_id").and_then(|x| x.as_i64()),
        opt_str(v, "trunk_in"),
        opt_str(v, "trunk_out"),
        v.get("bill_inbound").and_then(|x| x.as_i64()),
        opt_str(v, "account_key"),
        opt_str(v, "matched_prefix"),
        v.get("rate_plan_id").and_then(|x| x.as_i64()),
        v.get("billing_unit").and_then(|x| x.as_i64()),
        v.get("unit_price_uc").and_then(|x| x.as_i64()),
        v.get("cycles").and_then(|x| x.as_i64()),
        v.get("charge_uc").and_then(|x| x.as_i64()),
        /* 双腿号码（桥接场景 A/B 腿对端号码） */
        opt_str(v, "a_leg_number"),
        opt_str(v, "b_leg_number"),
    );
    Ok(())
}

fn submit_register(db: &crate::db::Db, v: &serde_json::Value) -> Result<(), String> {
    let user = v.get("user").and_then(|x| x.as_str()).unwrap_or("");
    if user.is_empty() {
        return Err("missing user".into());
    }
    let contact = opt_str(v, "contact");
    let instance_id = v.get("instance_id").and_then(|x| x.as_str()).unwrap_or("").to_string();
    let agent = opt_str(v, "agent");
    let expires_sec = v.get("expires_sec").and_then(|x| x.as_u64()).unwrap_or(0) as u32;
    let received_ip    = opt_str(v, "received_ip");
    let received_port  = v.get("received_port").and_then(|x| x.as_i64());
    let nat_detected   = v.get("nat_detected").and_then(|x| x.as_i64());
    let public_contact = opt_str(v, "public_contact");
    let transport      = opt_str(v, "transport");
    db.submit_register(
        user.to_string(),
        contact,
        instance_id,
        agent,
        expires_sec,
        received_ip,
        received_port,
        nat_detected,
        public_contact,
        transport,
    );
    Ok(())
}

/// C 侧 ACTIVE 冷启动兜底：清掉本进程启动前写入的注册快照（幽灵在线行）。
/// payload: {"clear_before":"2026-12-19T03:04:05.123Z"}
/// 只删 updated_at < clear_before 的行 —— 启动后新注册/刷新过的行不受影响。
async fn clear_registrations_before(
    db: &crate::db::Db,
    v: &serde_json::Value,
) -> Result<(), String> {
    let before = v.get("clear_before").and_then(|x| x.as_str()).unwrap_or("");
    if before.len() < 19 {
        return Err("register_clear missing/invalid clear_before".into());
    }
    match db.delete_registrations_before(before).await {
        Ok(n) => {
            tracing::info!(rows = n, before, "register_clear: boot-time stale rows removed");
            Ok(())
        }
        Err(e) => Err(format!("register_clear db err: {e}")),
    }
}

fn submit_runtime(db: &crate::db::Db, v: &serde_json::Value) -> Result<(), String> {
    let call_id = v.get("call_id").and_then(|x| x.as_str()).unwrap_or("");
    let state_name = v.get("state").and_then(|x| x.as_str()).unwrap_or("");
    if call_id.is_empty() || state_name.is_empty() {
        return Err("missing call_id/state".into());
    }
    let detail = opt_str(v, "detail");
    db.submit_runtime(call_id.to_string(), state_name.to_string(), detail);
    Ok(())
}

fn submit_session(db: &crate::db::Db, v: &serde_json::Value) -> Result<(), String> {
    let call_id = v.get("call_id").and_then(|x| x.as_str()).unwrap_or("");
    if call_id.is_empty() {
        return Err("missing call_id".into());
    }
    let event = opt_str(v, "event").unwrap_or_default();
    let state = opt_str(v, "state").unwrap_or_default();
    let from  = opt_str(v, "from").unwrap_or_default();
    let to    = opt_str(v, "to").unwrap_or_default();
    let cause = v.get("cause").and_then(|x| x.as_i64()).unwrap_or(0) as i32;
    let dir   = opt_str(v, "dir").unwrap_or_else(|| "inbound".to_string());
    let from_ip   = opt_str(v, "from_ip").unwrap_or_default();
    let codec_a   = opt_str(v, "codec_a").unwrap_or_default();
    let codec_b   = opt_str(v, "codec_b").unwrap_or_default();
    let a_peer_ip = opt_str(v, "a_peer_ip").unwrap_or_default();
    let b_peer_ip = opt_str(v, "b_peer_ip").unwrap_or_default();
    db.submit_session(
        call_id.to_string(), from, to, dir, state, event, cause,
        from_ip, codec_a, codec_b, a_peer_ip, b_peer_ip,
    );
    Ok(())
}

async fn insert_audit(db: &crate::db::Db, v: &serde_json::Value) -> Result<(), String> {
    let event = v.get("event").and_then(|x| x.as_str()).unwrap_or("");
    if event.is_empty() {
        return Err("missing event".into());
    }
    let actor = opt_str(v, "actor");
    let ip = opt_str(v, "ip");
    let target = opt_str(v, "target");
    let status = opt_str(v, "status");
    let detail = opt_str(v, "detail");
    db.insert_audit_event(event, actor.as_deref(), ip.as_deref(), target.as_deref(), status.as_deref(), detail.as_deref())
        .await
        .map_err(|e| e.to_string())
}

fn opt_str(v: &serde_json::Value, key: &str) -> Option<String> {
    v.get(key)
        .and_then(|x| x.as_str())
        .filter(|s| !s.is_empty())
        .map(|s| s.to_string())
}
