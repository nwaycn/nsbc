//! Persistent snapshot for nsbcd's dynamic ban table (fail2ban).
//!
//! Background: nsbcd's `g_ban_tab` is a pure in-memory hash table. On process
//! restart every auto-ban entry (IPs banned by authfail / reg_req / inv_count
//! thresholds) is lost, so an attacker whose ban window had hours left gets a
//! clean slate the moment the daemon restarts.
//!
//! nsbc-web already persists **manual permanent bans** in Postgres
//! (`security_blacklist`). What this module adds is a lightweight on-disk
//! snapshot of the **dynamic** ban table, owned by nsbc-web:
//!
//!   - On nsbc-web startup: read `security_bans.json`, for each still-active
//!     entry (remaining_s > 0) call `security.ban.add <ip> <remaining_s>` via
//!     UDS so nsbcd re-populates the in-memory table. Entries already expired
//!     in the snapshot are skipped.
//!   - On a 60s background tick: pull `security.ban.list ""`, keep only
//!     `state == "ban"` rows, atomically rewrite the snapshot file. This is
//!     the steady-state save path — cheap (one UDS round-trip per minute),
//!     keeps the file fresh without racing the hot path.
//!   - On demand (manual_ban / unban): call [`request_save`] to schedule a
//!     save 5s later (throttled, so a burst of ops doesn't rewrite 20x).
//!
//! File layout: JSON document
//! ```json
//! { "version": 1, "saved_at": 1735000000,
//!   "entries": [ { "ip": "1.2.3.4", "remaining_s": 1720, "fails": 5 } ] }
//! ```
//! Written to `<data_dir>/security_bans.json`. Atomic: write
//! `security_bans.json.tmp` then `rename(2)` over the real path, so a crash
//! mid-write never leaves a truncated file.

use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use serde::{Deserialize, Serialize};
use tracing::{debug, info, warn};

use crate::coreclient::{CoreApi, CoreError};

/// Default snapshot file name inside the data dir.
pub const SNAPSHOT_FILENAME: &str = "security_bans.json";

/// How often the background tick pulls the ban table from core and rewrites
/// the snapshot. 60s aligns with the nftables sync cadence in `fw::spawn`.
const TICK_PERIOD: Duration = Duration::from_secs(60);

/// Snapshot entry — only the fields needed to re-arm a ban on restart.
/// `remaining_s` is the TTL remaining at snapshot time; we re-add the IP with
/// exactly that duration (capped by nsbcd's own `ban_duration_max_s`).
#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SnapshotEntry {
    pub ip: String,
    pub remaining_s: u64,
    #[serde(default)]
    pub fails: u32,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct SnapshotFile {
    pub version: u32,
    pub saved_at: u64,
    pub entries: Vec<SnapshotEntry>,
}

impl Default for SnapshotFile {
    fn default() -> Self {
        Self {
            version: 1,
            saved_at: 0,
            entries: Vec::new(),
        }
    }
}

/// Shared handle passed around. Cheap to clone (Arc inside).
#[derive(Clone)]
pub struct SnapshotState {
    inner: Arc<SnapshotStateInner>,
}

struct SnapshotStateInner {
    path: PathBuf,
}

impl SnapshotState {
    pub fn path(&self) -> &Path { &self.inner.path }
}

/// Resolve the snapshot path from a data directory. Public so tests / setup
/// can point it anywhere.
pub fn snapshot_path(data_dir: &Path) -> PathBuf {
    data_dir.join(SNAPSHOT_FILENAME)
}

/// Build a [`SnapshotState`] for the given data dir. Creates the dir if missing.
pub fn new_state(data_dir: &Path) -> std::io::Result<SnapshotState> {
    std::fs::create_dir_all(data_dir)?;
    Ok(SnapshotState {
        inner: Arc::new(SnapshotStateInner {
            path: snapshot_path(data_dir),
        }),
    })
}

/// Read the snapshot file. Missing file / parse error → empty (clean start).
fn read_snapshot(path: &Path) -> SnapshotFile {
    let raw = match std::fs::read_to_string(path) {
        Ok(s) => s,
        Err(_) => return SnapshotFile::default(),
    };
    match serde_json::from_str::<SnapshotFile>(&raw) {
        Ok(mut f) => {
            // Drop obviously dead entries (already expired at snapshot time).
            f.entries.retain(|e| e.remaining_s > 0);
            f
        }
        Err(e) => {
            warn!(path = %path.display(), error = %e,
                  "ban snapshot parse failed — treating as empty (old file will be overwritten)");
            SnapshotFile::default()
        }
    }
}

/// Atomic write: `<path>.tmp` → rename → `<path>`.
fn write_snapshot(path: &Path, snap: &SnapshotFile) -> std::io::Result<()> {
    let tmp = path.with_extension("json.tmp");
    let body = serde_json::to_vec_pretty(snap)
        .map_err(|e| std::io::Error::new(std::io::ErrorKind::Other, e))?;
    std::fs::write(&tmp, &body)?;
    std::fs::rename(&tmp, path)?;
    Ok(())
}

/// Startup restore: for each still-active entry in the snapshot, tell nsbcd
/// to re-arm the ban. Failures per-IP are non-fatal (private IP / core
/// offline) — we log and move on.
pub async fn restore<C: CoreApi + Clone + 'static>(st: &SnapshotState, core: &C) {
    let snap = read_snapshot(st.path());
    if snap.entries.is_empty() {
        info!(path = %st.path().display(), "ban snapshot: no active entries to restore");
        return;
    }
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    // Snapshot was written at `saved_at`; elapsed since then must be subtracted
    // from remaining_s so we don't extend a ban past its intended expiry.
    let elapsed = if snap.saved_at > 0 && now > snap.saved_at {
        now - snap.saved_at
    } else {
        0
    };

    let mut rearmed = 0u32;
    let mut skipped_expired = 0u32;
    let mut failed = 0u32;
    for entry in &snap.entries {
        let remaining = entry.remaining_s.saturating_sub(elapsed);
        if remaining == 0 {
            skipped_expired += 1;
            continue;
        }
        // Floor at 60s — nsbcd clamps by its own ban_duration_s anyway, but
        // a tiny 1s ban is useless and just creates churn.
        let dur = remaining.max(60);
        match core.security_ban_add(&entry.ip, dur).await {
            Ok(_) => rearmed += 1,
            Err(CoreError::CoreRejected(msg)) => {
                // Private IP / already-unbanned by ops → skip, not fatal.
                debug!(ip = %entry.ip, reason = %msg, "ban snapshot restore: core rejected (private/unbanned)");
                failed += 1;
            }
            Err(err) => {
                warn!(ip = %entry.ip, error = %err, "ban snapshot restore: core unreachable");
                failed += 1;
            }
        }
    }
    info!(
        path = %st.path().display(),
        rearmed, skipped_expired, failed, elapsed_since_snapshot = elapsed,
        "ban snapshot restored from disk"
    );
}

/// Pull current ban list from core, keep `state=ban` rows, write snapshot.
/// Used both by the 60s tick and by [`request_save`].
pub async fn save_now<C: CoreApi + 'static>(st: &SnapshotState, core: &C) {
    let entries = match core.security_ban_list("").await {
        Ok(list) => list,
        Err(e) => {
            warn!(error = %e, "ban snapshot save: security.ban.list failed — keeping previous snapshot");
            return;
        }
    };
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let snap = SnapshotFile {
        version: 1,
        saved_at: now,
        entries: entries
            .into_iter()
            .filter(|b| b.state == "ban" && b.remaining_s > 0)
            .map(|b| SnapshotEntry {
                ip: b.ip,
                remaining_s: b.remaining_s,
                fails: b.fails,
            })
            .collect(),
    };
    if let Err(e) = write_snapshot(st.path(), &snap) {
        warn!(path = %st.path().display(), error = %e, "ban snapshot write failed");
        return;
    }
    debug!(
        path = %st.path().display(),
        entries = snap.entries.len(),
        "ban snapshot saved"
    );
}

/// Ask the background task to save now (fire-and-forget from handler side).
/// The caller passes a clone of `core`; we spawn a detached task so the HTTP
/// request isn't blocked on a UDS round-trip. Atomic rename makes even
/// concurrent invocations safe (last-writer-wins; the file is small).
pub fn request_save<C: CoreApi + 'static>(st: SnapshotState, core: C) {
    tokio::spawn(async move {
        save_now(&st, &core).await;
    });
}

/// Background loop: every 60s, pull ban list from core and rewrite snapshot.
/// Spawned once from main. We also run one immediate save at startup so the
/// file exists even if no ban happens for a while (lets ops see the path).
pub fn spawn<C: CoreApi + Clone + 'static>(st: SnapshotState, core: C) {
    tokio::spawn(async move {
        // Immediate first save at startup: creates the file with the current
        // core state, so the path is visible even if nothing changes.
        save_now(&st, &core).await;

        let mut tick = tokio::time::interval(TICK_PERIOD);
        tick.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);
        loop {
            tick.tick().await;
            save_now(&st, &core).await;
        }
    });
}
