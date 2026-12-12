//! TLS certificate management: self-signed / ACME + hot-swap + background auto-renew.
//!
//! Three certificate sources (mutually exclusive, priority order):
//!   1. **Public ACME**   — tls.public=true + acme feature enabled → rustls-acme TLS-ALPN-01
//!                         rustls-acme manages ServerConfig resolver (ResolvesServerCertAcme)
//!                         event-driven PEM sync writes cert.pem + key.pem → kill nsbcd SIGHUP
//!   2. **Explicit PEM**  — both cert_path + key_path files exist → use directly (no renew)
//!   3. **LAN self-signed** — auto_generate=true → rcgen generates + hourly background
//!                         expiry check and auto-renew
//!
//! Hot-swap mechanism:
//!   - **Internal mode**: RwLock<Arc<TlsAcceptor>> atomic replace
//!   - **Public mode**: certon ServerConfig has built-in ResolvesServerCert, each TLS
//!     handshake automatically gets the latest from cache

use std::net::SocketAddr;
use std::path::{Path, PathBuf};
use std::sync::{Arc, RwLock};

use rcgen::{BasicConstraints, CertificateParams, DnType, Ia5String, IsCa, KeyPair, SanType};
use rustls::{ServerConfig, pki_types::{CertificateDer, PrivateKeyDer}};
use tokio_rustls::TlsAcceptor;

use crate::config::TlsSection;

/// (cert_pem_bytes, key_pem_bytes)
pub type CertPair = (Vec<u8>, Vec<u8>);

/// Hot-swappable acceptor container
pub type AcceptorHolder = Arc<RwLock<Arc<TlsAcceptor>>>;

/// TLS source enum — main.rs builds the accept loop based on this
pub enum TlsSource {
    /// Internal self-signed or explicit PEM — use RwLock for hot-swap
    Internal {
        holder: AcceptorHolder,
        renew_task: Option<tokio::task::JoinHandle<()>>,
    },
    /// Public ACME — certon TLS-ALPN-01 manages ServerConfig itself (dynamic ResolvesServerCert)
    #[cfg(feature = "acme")]
    Public {
        rustls_config: Arc<ServerConfig>,
    },
    /// TLS disabled — plain HTTP
    PlainHttp,
}

// =====================================================================
// Entry point: load at startup
// =====================================================================

pub async fn init(
    tls: &TlsSection,
    bind: SocketAddr,
) -> Result<TlsSource, String> {

    if !tls.enabled {
        return Ok(TlsSource::PlainHttp);
    }

    // ---- Public ACME mode ----
    #[cfg(feature = "acme")]
    if tls.public {
        return init_public_acme(tls, bind).await;
    }

    #[cfg(not(feature = "acme"))]
    if tls.public {
        tracing::warn!(
            "tls.public=true but the current build was compiled without the acme feature → \
             fallback to LAN self-signed; for real ACME: cargo build --features acme"
        );
        // Fallback: force auto_generate=true to ensure cert/key get self-generated if missing
        let mut fallback = tls.clone();
        fallback.auto_generate = true;
        return init_internal(&fallback, bind).await;
    }

    // ---- Default: internal self-signed or explicit PEM ----
    init_internal(tls, bind).await
}

// =====================================================================
// Internal mode (self-signed / explicit PEM)
// =====================================================================

async fn init_internal(
    tls: &TlsSection,
    bind: SocketAddr,
) -> Result<TlsSource, String> {
    let (cert_pair, self_generated) = load_or_generate_certs(tls, bind)?;
    let acceptor = build_acceptor(&cert_pair.0, &cert_pair.1)?;
    let holder: AcceptorHolder = Arc::new(RwLock::new(Arc::new(acceptor)));

    // 仅对「本进程生成的自签证书」启用自动续期。
    // 运维提供的正式 cert/key 不写 meta.json，若仍启动续期任务，
    // 启动即检查会因 meta 缺失走 regenerate 分支，原地覆盖正式证书。
    let renew_task = if tls.auto_generate && self_generated {
        Some(tokio::spawn(cert_renew_loop(
            tls.clone(),
            bind,
            holder.clone(),
        )))
    } else {
        None
    };

    Ok(TlsSource::Internal { holder, renew_task })
}

/// 返回 `(cert_pair, self_generated)`：`self_generated=true` 表示本次启动
/// 自行生成了自签证书（带 meta.json）；若直接加载已有 PEM 则为 false，
/// 调用方据此决定是否启用自动续期，防止覆盖运维提供的正式证书。
pub fn load_or_generate_certs(
    tls: &TlsSection,
    bind: SocketAddr,
) -> Result<(CertPair, bool), String> {
    let cert_exists = tls.cert_path.exists();
    let key_exists  = tls.key_path.exists();

    if cert_exists && key_exists {
        tracing::info!(
            cert = %tls.cert_path.display(),
            key  = %tls.key_path.display(),
            "using existing TLS cert/key"
        );
        // 已有 PEM 可能是运维提供的正式证书 — 本进程未生成，标记 false
        return Ok((load_pems(&tls.cert_path, &tls.key_path)?, false));
    }

    if tls.auto_generate {
        tracing::warn!(
            cert = %tls.cert_path.display(),
            key  = %tls.key_path.display(),
            "cert/key missing — generating self-signed TLS cert"
        );
        let (cert, key) = generate_self_signed(tls, bind)?;
        let not_after_unix = time::OffsetDateTime::now_utc().unix_timestamp()
            + tls.validity_days.max(1) as i64 * 86400;
        write_pems(&tls.cert_path, &tls.key_path, &cert, &key, not_after_unix)?;
        Ok(((cert, key), true))
    } else {
        Err(format!(
            "TLS enabled but cert/key not found at {} / {} (auto_generate=false)",
            tls.cert_path.display(), tls.key_path.display()
        ))
    }
}

fn load_pems(cert_path: &Path, key_path: &Path) -> Result<CertPair, String> {
    let cert = std::fs::read(cert_path)
        .map_err(|e| format!("read cert {}: {e}", cert_path.display()))?;
    let key = std::fs::read(key_path)
        .map_err(|e| format!("read key {}: {e}", key_path.display()))?;
    Ok((cert, key))
}

fn write_pems(
    cert_path: &Path, key_path: &Path, cert: &[u8], key: &[u8],
    not_after_unix: i64,
) -> Result<(), String> {
    if let Some(dir) = cert_path.parent() {
        if !dir.as_os_str().is_empty() {
            std::fs::create_dir_all(dir)
                .map_err(|e| format!("create cert dir {}: {e}", dir.display()))?;
        }
    }

    std::fs::write(cert_path, cert)
        .map_err(|e| format!("write cert {}: {e}", cert_path.display()))?;
    // 安全修复：私钥直接以 0600 原子创建并 rename，消除 0644 -> 0600 权限竞态窗口
    {
        use std::io::Write;
        let tmp_key = key_path.with_extension("pem.tmp");
        let mut opts = std::fs::OpenOptions::new();
        opts.write(true).create(true).truncate(true);
        #[cfg(unix)]
        {
            use std::os::unix::fs::OpenOptionsExt;
            opts.mode(0o600);
        }
        let mut f = opts
            .open(&tmp_key)
            .map_err(|e| format!("create temp key {}: {e}", tmp_key.display()))?;
        f.write_all(key)
            .map_err(|e| format!("write temp key {}: {e}", tmp_key.display()))?;
        f.sync_all()
            .map_err(|e| format!("sync temp key {}: {e}", tmp_key.display()))?;
        drop(f);
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            std::fs::set_permissions(&tmp_key, std::fs::Permissions::from_mode(0o600))
                .map_err(|e| format!("chmod key {}: {e}", tmp_key.display()))?;
        }
        std::fs::rename(&tmp_key, key_path)
            .map_err(|e| format!("rename key {}: {e}", key_path.display()))?;
    }

    let meta_path = cert_path.with_extension("meta.json");
    let meta = format!(
        "{{\"not_after_unix\":{not_after_unix},\"generated_at_unix\":{}}}",
        time::OffsetDateTime::now_utc().unix_timestamp()
    );
    std::fs::write(&meta_path, meta.as_bytes())
        .map_err(|e| format!("write cert meta {}: {e}", meta_path.display()))?;

    Ok(())
}

fn build_acceptor(cert_pem: &[u8], key_pem: &[u8]) -> Result<TlsAcceptor, String> {
    let cert_chain: Vec<CertificateDer<'static>> = rustls_pemfile::certs(&mut &cert_pem[..])
        .collect::<Result<Vec<_>, _>>()
        .map_err(|e| format!("parse cert pem: {e}"))?;
    let Some(key): Option<PrivateKeyDer<'static>> = rustls_pemfile::private_key(&mut &key_pem[..])
        .map_err(|e| format!("parse key pem: {e}"))?
    else {
        return Err("no private key in key pem".into());
    };
    let rustls_config = ServerConfig::builder()
        .with_no_client_auth()
        .with_single_cert(cert_chain, key)
        .map_err(|e| format!("rustls config: {e}"))?;
    Ok(TlsAcceptor::from(Arc::new(rustls_config)))
}

// =====================================================================
// Self-signed certificate generation (rcgen)
// =====================================================================

fn generate_self_signed(tls: &TlsSection, bind: SocketAddr) -> Result<CertPair, String> {
    let mut params = CertificateParams::new(vec![])
        .map_err(|e| format!("cert params: {e}"))?;

    params.distinguished_name.push(DnType::CommonName, "nsbc-web");
    params.distinguished_name.push(DnType::OrganizationName,  "NSBC");
    params.distinguished_name.push(DnType::OrganizationalUnitName, "self-signed");

    let days = tls.validity_days.max(1) as i64;
    params.not_after = time::OffsetDateTime::now_utc() + time::Duration::days(days);
    params.not_before = time::OffsetDateTime::now_utc() - time::Duration::hours(1);
    params.is_ca = IsCa::Ca(BasicConstraints::Unconstrained);

    let san_strs = collect_sans(tls, bind);
    for s in &san_strs {
        params.subject_alt_names.push(
            if s.parse::<std::net::IpAddr>().is_ok() {
                SanType::IpAddress(s.parse().unwrap())
            } else {
                SanType::DnsName(Ia5String::try_from(s.as_str())
                    .map_err(|e| format!("invalid SAN '{s}': {e}"))?)
            }
        );
    }

    let key = KeyPair::generate()
        .map_err(|e| format!("keypair generate: {e}"))?;
    let cert = params.self_signed(&key)
        .map_err(|e| format!("self-sign: {e}"))?;

    let cert_pem = cert.pem();
    let key_pem  = key.serialize_pem();

    tracing::info!(
        sans = ?san_strs,
        validity_days = days,
        "self-signed TLS cert generated"
    );

    Ok((cert_pem.into_bytes(), key_pem.into_bytes()))
}

fn collect_sans(tls: &TlsSection, bind: SocketAddr) -> Vec<String> {
    if !tls.san.trim().is_empty() {
        return tls.san.split(',').map(|s| s.trim().to_string()).collect();
    }
    let mut v = Vec::new();
    let host = bind.ip().to_string();
    v.push(host.clone());
    if bind.ip().is_unspecified() {
        v.push("127.0.0.1".into());
        v.push("localhost".into());
    }
    if tls.public && !tls.domain.is_empty() {
        v.push(tls.domain.clone());
    }
    v
}

// =====================================================================
// Background renewal loop (internal self-signed mode)
// =====================================================================

pub async fn cert_renew_loop(
    tls: TlsSection,
    bind: SocketAddr,
    holder: AcceptorHolder,
) {
    let interval_secs = tls.check_interval_secs.max(60);
    let threshold_hours = tls.renew_threshold_hours.max(1);

    tracing::info!(
        interval = interval_secs,
        threshold_hours,
        "cert auto-renew loop started (self-signed)"
    );

    if let Err(e) = try_renew_if_expiring(&tls, bind, &holder, threshold_hours).await {
        tracing::error!(error = %e, "initial expiry check failed");
    }

    let mut ticker = tokio::time::interval(
        tokio::time::Duration::from_secs(interval_secs)
    );
    ticker.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Delay);

    loop {
        ticker.tick().await;
        if let Err(e) = try_renew_if_expiring(&tls, bind, &holder, threshold_hours).await {
            tracing::error!(error = %e, "cert renew cycle failed (will retry next interval)");
        }
    }
}

async fn try_renew_if_expiring(
    tls: &TlsSection,
    bind: SocketAddr,
    holder: &AcceptorHolder,
    threshold_hours: u64,
) -> Result<(), String> {
    match read_cert_meta(&tls.cert_path) {
        Ok(Some(hours_left)) => {
            if hours_left <= threshold_hours as f64 {
                tracing::warn!(
                    hours_left = format!("{:.1}", hours_left),
                    threshold_hours,
                    "cert expiring in {hours_left:.1}h ≤ threshold {threshold_hours}h — renewing"
                );
                do_renew(tls, bind, holder).await?;
            } else {
                tracing::debug!(hours_left = format!("{:.1}", hours_left), "cert OK");
            }
        }
        _ => {
            // meta 缺失/不可读通常意味着这不是本进程生成的自签证书
            // （例如运维提供的正式证书）→ 不做任何覆盖，交由运维续期。
            tracing::warn!(
                cert = %tls.cert_path.display(),
                "cert meta missing/unreadable — skip renewal to avoid overwriting external cert"
            );
        }
    }
    Ok(())
}

async fn do_renew(
    tls: &TlsSection,
    bind: SocketAddr,
    holder: &AcceptorHolder,
) -> Result<(), String> {
    let (cert, key) = generate_self_signed(tls, bind)?;
    let not_after_unix = time::OffsetDateTime::now_utc().unix_timestamp()
        + tls.validity_days.max(1) as i64 * 86400;
    write_pems(&tls.cert_path, &tls.key_path, &cert, &key, not_after_unix)?;

    let new_acceptor = build_acceptor(&cert, &key)?;
    {
        let mut guard = holder.write().map_err(|e| format!("holder lock poisoned: {e}"))?;
        *guard = Arc::new(new_acceptor);
    }
    tracing::info!("✅ TLS cert renewed + hot-swapped (self-signed)");
    notify_nsbcd_reload();
    Ok(())
}

fn read_cert_meta(cert_path: &Path) -> Result<Option<f64>, String> {
    let meta_path = cert_path.with_extension("meta.json");
    let data = std::fs::read_to_string(&meta_path)
        .map_err(|e| format!("read meta {}: {e}", meta_path.display()))?;

    let needle = "\"not_after_unix\":";
    let Some(pos) = data.find(needle) else {
        return Err("no not_after_unix in meta".into());
    };
    let rest = &data[pos + needle.len()..];
    let end = rest.find(|c: char| !c.is_ascii_digit() && c != '-')
        .unwrap_or(rest.len());
    let not_after_unix: i64 = rest[..end].trim().parse()
        .map_err(|e| format!("parse not_after_unix: {e}"))?;

    let now = time::OffsetDateTime::now_utc().unix_timestamp();
    let diff_secs = not_after_unix - now;
    Ok(Some(diff_secs as f64 / 3600.0))
}

// =====================================================================
// Public ACME (certon TLS-ALPN-01)
// =====================================================================

/// certon public mode: TLS-ALPN-01 + dynamic ResolvesServerCert + PEM bridge to nsbcd.
///
/// certon (Rust port of Caddy certmagic) handles automatically:
///   - Requesting certs from Let's Encrypt/ZeroSSL (TLS-ALPN-01 challenge, only uses
///     port 443/8443)
///   - Background auto-renewal (default: renew at 1/3 of remaining validity)
///   - File persistence (FileStorage)
///   - ServerConfig built-in ResolvesServerCert, each TLS handshake auto-fetches latest
///     from cache
///
/// Public ACME (TLS-ALPN-01 via rustls-acme + ring):
/// - 复用现有 ring + rustls 0.23 + rcgen 0.13，不引入 aws-lc-sys / CMake
/// - 后台驱动 AcmeState 事件循环，签发/续期成功后立即把组合 PEM 拆成 cert.pem + key.pem
///   落盘并向 nsbcd 发 SIGHUP 热重载（无需 60s 文件轮询）
#[cfg(feature = "acme")]
async fn init_public_acme(
    tls: &TlsSection,
    _bind: SocketAddr,
) -> Result<TlsSource, String> {
    if tls.domain.is_empty() {
        return Err("tls.domain must be set when public=true".into());
    }

    let cache_dir = resolve_cert_path(Path::new(
        if tls.acme_cache_dir.is_empty() { "../acme-cache" } else { &tls.acme_cache_dir }
    ));
    std::fs::create_dir_all(&cache_dir)
        .map_err(|e| format!("create acme cache dir {}: {e}", cache_dir.display()))?;

    let is_prod = !tls.acme_staging;
    let directory_url = if is_prod {
        rustls_acme::acme::LETS_ENCRYPT_PRODUCTION_DIRECTORY
    } else {
        rustls_acme::acme::LETS_ENCRYPT_STAGING_DIRECTORY
    };

    tracing::info!(
        domain = %tls.domain,
        staging = tls.acme_staging,
        email = %tls.acme_email,
        cache = %cache_dir.display(),
        "🚀 launching rustls-acme TLS-ALPN-01 (ring backend)"
    );
    if !is_prod {
        tracing::warn!("⚠️  Using Let's Encrypt staging CA (for testing; turn off acme_staging in production)");
    }

    use rustls_acme::caches::DirCache;
    use rustls_acme::{AcmeConfig, CertCache, EventOk};
    use tokio_stream::StreamExt;

    let domains = vec![tls.domain.clone()];
    let mut cfg = AcmeConfig::new(domains.clone())
        .cache(DirCache::new(cache_dir.clone()))
        .directory_lets_encrypt(is_prod);

    if !tls.acme_email.is_empty() {
        let contact = if tls.acme_email.starts_with("mailto:") {
            tls.acme_email.clone()
        } else {
            format!("mailto:{}", tls.acme_email)
        };
        cfg = cfg.contact([contact]);
    }

    let mut state = cfg.state();
    // 同一份 ServerConfig 同时支持普通 HTTPS (http/1.1) 与 Let's Encrypt TLS-ALPN-01 挑战握手
    let mut rustls_config = Arc::unwrap_or_clone(state.default_rustls_config());
    rustls_config.alpn_protocols = vec![
        b"http/1.1".to_vec(),
        rustls_acme::acme::ACME_TLS_ALPN_NAME.to_vec(),
    ];

    let sync_paths = if !tls.cert_path.as_os_str().is_empty() && !tls.key_path.as_os_str().is_empty() {
        Some((
            resolve_cert_path(&tls.cert_path),
            resolve_cert_path(&tls.key_path),
        ))
    } else {
        None
    };
    let sync_cache = DirCache::new(cache_dir);
    let dir_url_owned = directory_url.to_string();

    // 后台持续驱动 ACME 状态机：加载缓存、首次签发、提前 1/3 有效期自动续期
    tokio::spawn(async move {
        let mut last_hash: u64 = 0;
        while let Some(ev) = state.next().await {
            match ev {
                Ok(ok) => {
                    tracing::info!(event = ?ok, "rustls-acme event");
                    // 缓存加载或新证书落盘后，立即原子同步到 cert.pem + key.pem 并 SIGHUP nsbcd
                    if matches!(ok, EventOk::DeployedCachedCert | EventOk::CertCacheStore) {
                        let Some((ref cert_path, ref key_path)) = sync_paths else {
                            continue;
                        };
                        match sync_cache.load_cert(&domains, &dir_url_owned).await {
                            Ok(Some(combined_pem)) => {
                                let h = fnv1a(&combined_pem);
                                if h != last_hash {
                                    if let Some((key_pem, cert_pem)) = split_combined_pem(&combined_pem) {
                                        // 重启时若磁盘已有完全相同的证书与私钥，跳过重复写盘与 SIGHUP
                                        let same_on_disk = std::fs::read_to_string(cert_path).ok().as_deref() == Some(cert_pem.as_str())
                                            && std::fs::read_to_string(key_path).ok().as_deref() == Some(key_pem.as_str());
                                        if same_on_disk {
                                            last_hash = h;
                                            tracing::debug!("synced ACME PEM already up to date on disk");
                                            continue;
                                        }
                                        // 原子写盘：私钥临时文件创建即 0600，杜绝权限窗口与并发半写读
                                        let w_cert = write_file_atomic(cert_path, cert_pem.as_bytes(), 0o644);
                                        let w_key  = write_file_atomic(key_path, key_pem.as_bytes(), 0o600);
                                        match (w_cert, w_key) {
                                            (Ok(()), Ok(())) => {
                                                last_hash = h;
                                                tracing::info!(
                                                    cert = %cert_path.display(),
                                                    key = %key_path.display(),
                                                    "🔄 synced ACME PEM atomically — notifying nsbcd"
                                                );
                                                notify_nsbcd_reload();
                                            }
                                            (c, k) => {
                                                tracing::warn!(cert_res = ?c, key_res = ?k, "failed to write synced ACME PEM");
                                            }
                                        }
                                    } else {
                                        tracing::warn!("rustls-acme cached PEM missing PRIVATE KEY or CERTIFICATE block");
                                    }
                                }
                            }
                            Ok(None) => tracing::debug!("rustls-acme cache empty during sync"),
                            Err(e) => tracing::warn!(error = %e, "rustls-acme load_cert failed"),
                        }
                    }
                }
                Err(err) => {
                    tracing::error!(error = %err, "rustls-acme error (will retry automatically)");
                }
            }
        }
    });

    Ok(TlsSource::Public { rustls_config: Arc::new(rustls_config) })
}

/// 原子写文件（同目录 .tmp 创建时直接设置 mode，写完 rename 替换，避免半写读与权限窗口）
#[cfg(feature = "acme")]
fn write_file_atomic(path: &Path, data: &[u8], mode: u32) -> std::io::Result<()> {
    use std::io::Write;
    if let Some(parent) = path.parent() {
        std::fs::create_dir_all(parent)?;
    }
    let tmp_name = format!(
        ".{}.tmp.{}",
        path.file_name().and_then(|n| n.to_str()).unwrap_or("nsbc"),
        std::process::id()
    );
    let tmp_path = path.with_file_name(tmp_name);

    let mut opts = std::fs::OpenOptions::new();
    opts.write(true).create(true).truncate(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        opts.mode(mode);
    }
    let mut f = opts.open(&tmp_path)?;
    f.write_all(data)?;
    f.sync_all()?;
    drop(f);

    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        std::fs::set_permissions(&tmp_path, std::fs::Permissions::from_mode(mode))?;
    }
    std::fs::rename(&tmp_path, path)
}

/// 将 rustls-acme 缓存中的组合 PEM（私钥块 + 完整证书链块）拆成独立的 key.pem 与 cert.pem
#[cfg(feature = "acme")]
fn split_combined_pem(combined: &[u8]) -> Option<(String, String)> {
    let text = std::str::from_utf8(combined).ok()?;
    let mut key_blocks = String::new();
    let mut cert_blocks = String::new();
    let mut current = String::new();
    let mut kind: Option<&str> = None;

    for line in text.lines() {
        if line.starts_with("-----BEGIN ") {
            current.clear();
            current.push_str(line);
            current.push('\n');
            if line.contains("PRIVATE KEY") {
                kind = Some("key");
            } else if line.contains("CERTIFICATE") {
                kind = Some("cert");
            } else {
                kind = None;
            }
        } else if let Some(k) = kind {
            current.push_str(line);
            current.push('\n');
            if line.starts_with("-----END ") {
                match k {
                    "key" => key_blocks.push_str(&current),
                    "cert" => cert_blocks.push_str(&current),
                    _ => {}
                }
                current.clear();
                kind = None;
            }
        }
    }

    if key_blocks.is_empty() || cert_blocks.is_empty() {
        None
    } else {
        Some((key_blocks, cert_blocks))
    }
}

#[allow(dead_code)]
fn fnv1a(data: &[u8]) -> u64 {
    let mut h: u64 = 0xcbf29ce484222325;
    for &b in data {
        h ^= b as u64;
        h = h.wrapping_mul(0x100000001b3);
    }
    h
}

// =====================================================================
// util
// =====================================================================

/// Cert path resolver (absolute/relative) for CLI subcommand `generate-cert`
#[allow(dead_code)]
pub fn resolve_cert_path(p: &Path) -> PathBuf {
    if p.is_absolute() { p.to_path_buf() }
    else {
        std::env::current_dir()
            .unwrap_or_else(|_| PathBuf::from("."))
            .join(p)
    }
}

/// After cert renewal succeeds, notify nsbcd to refresh its TLS context (SIP TLS + WebRTC
/// WSS). Implementation: read /var/run/nsbc/nsbcd.pid → `kill -HUP <pid>`
fn notify_nsbcd_reload()
{
    let pid_path = "/var/run/nsbc/nsbcd.pid";
    let pid_str = match std::fs::read_to_string(pid_path) {
        Ok(s) => s.trim().to_string(),
        Err(e) => {
            tracing::warn!(pid_path, error = %e, "cannot read nsbcd pid — TLS reload in nsbcd skipped");
            return;
        }
    };
    let pid_num: u32 = match pid_str.parse::<u32>() {
        Ok(p) if p > 1 => p,
        _ => {
            tracing::warn!(pid_path, raw = %pid_str, "invalid nsbcd pid — refusing to send SIGHUP");
            return;
        }
    };
    let pid_arg = pid_num.to_string();
    match std::process::Command::new("kill").args(["-HUP", &pid_arg]).status() {
        Ok(st) if st.success() => {
            tracing::info!(pid = pid_num, "nsbcd SIGHUP sent — nsbcd will reload TLS certs");
        }
        Ok(st) => {
            tracing::warn!(pid = pid_num, ?st, "kill -HUP failed (non-zero exit)");
        }
        Err(e) => {
            tracing::warn!(pid = pid_num, error = %e, "kill -HUP failed (no kill binary?)");
        }
    }
}
