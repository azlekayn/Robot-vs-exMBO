//! Supervising the standalone gvnet-server and probing its ports.
//!
//! The launcher never embeds the server: it runs the bundled binary with argv (never a shell) or
//! a user-configured start/stop shell command, appends the output to `out/gvnet-server.log`, and
//! reads `/status` and the LAN discovery replies. Background threads keep the window loop free of
//! network waits; the page only reads snapshots and asks for a refresh.
//!
//! Pid-file adoption is Linux-only (`/proc` identity checks). On Windows and macOS a server left by
//! a previous launcher run is never adopted; it is treated as managed externally.

use std::collections::HashMap;
use std::io::{Read, Seek, SeekFrom, Write};
use std::net::{IpAddr, Ipv4Addr, SocketAddr, TcpStream, ToSocketAddrs, UdpSocket};
#[cfg(target_os = "linux")]
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, AtomicU16, Ordering};
use std::sync::{Arc, Condvar, Mutex};
use std::time::{Duration, Instant};

use serde::{Deserialize, Serialize};
use serde_json::Value;

use crate::core::i18n::{tr, tr_fmt};
use crate::core::invite::{
    encode_address, encode_invite_code, format_code, is_public_ipv4, normalize_code,
    INVITE_DEFAULT_PORT,
};
use crate::core::paths::Paths;
use crate::core::store::Store;

/// One readiness row. `ok` is `None` for a check that cannot be made (UDP without a status).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Check {
    pub label: String,
    pub ok: Option<bool>,
    pub detail: String,
}

impl Check {
    fn up(label: &str, detail: impl Into<String>) -> Self {
        Self {
            label: label.into(),
            ok: Some(true),
            detail: detail.into(),
        }
    }
    fn down(label: &str, detail: impl Into<String>) -> Self {
        Self {
            label: label.into(),
            ok: Some(false),
            detail: detail.into(),
        }
    }
    fn unknown(label: &str, detail: impl Into<String>) -> Self {
        Self {
            label: label.into(),
            ok: None,
            detail: detail.into(),
        }
    }
}

#[derive(Debug, Clone, Default, Deserialize)]
#[serde(default)]
pub struct Totals {
    pub players: u64,
    pub rooms: u64,
}

#[derive(Debug, Clone, Default, Deserialize)]
#[serde(default)]
pub struct Player {
    pub npid: String,
    pub title: String,
    pub room_id: Value,
    pub lobby_set: Value,
}

#[derive(Debug, Clone, Default, Deserialize)]
#[serde(default)]
pub struct Room {
    pub room_id: Value,
    pub title: String,
    pub world: Value,
    pub owner: String,
    pub cur: u64,
    pub max: u64,
    pub lobby_set: Value,
}

/// The `/status` document, tolerant of a server that does not implement every field yet.
#[derive(Debug, Clone, Default, Deserialize)]
#[serde(default)]
pub struct ServerStatus {
    pub name: String,
    pub protocol: Value,
    pub version: String,
    pub started_unix: u64,
    pub bind: String,
    pub tcp_port: u16,
    pub udp_port: u16,
    pub udp_bound: bool,
    /// "off", "searching", "mapped", "no_router" or "refused"; empty for an older server.
    pub upnp: String,
    /// Seconds until the mapper retries after a failure (0 when it is mapping or idle).
    pub upnp_retry_in: u64,
    /// "public", "private", "cgnat" or "unknown": the class of the router's WAN address.
    pub wan: String,
    /// "argument" for --public-ip, "upnp" for the IGD, empty when unknown.
    pub public_ip_source: String,
    pub totals: Totals,
    pub players: Vec<Player>,
    pub rooms: Vec<Room>,
    /// This host's advertised public IPv4, when `/status` detail is available (empty if the
    /// server has no public address yet).
    pub public_ip: String,
}

/// Why hosting may not work, as the Network page and the invite-code toast explain it.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HostState {
    /// The bundled server is not running, so there is nothing to map yet.
    ServerNotRunning,
    /// The Open ports automatically (UPnP) switch is off.
    UpnpOff,
    /// The mapper is looking for the router.
    Searching,
    /// The ports are open and the public address is known.
    PortsOpen,
    /// The ports are open, but the router did not report a public address.
    NoPublicAddress,
    /// The WAN address is private or 100.64/10: internet hosting cannot work.
    Cgnat,
    /// No UPnP router answered; the user has to forward the ports.
    UpnpUnavailable,
    /// The router answered but refused the mapping.
    UpnpRefused,
    /// /status has no UPnP field yet (an older server, or it is still starting).
    Unknown,
}

/// 100.64.0.0/10, the shared address space of carrier-grade NAT.
pub fn is_cgnat_ipv4(ip: Ipv4Addr) -> bool {
    let [a, b, _, _] = ip.octets();
    a == 100 && (64..=127).contains(&b)
}

/// The hosting state from what `/status` reports. `configured` is the public IP the player typed
/// (empty when they rely on the server's detection) and is checked first: a private or CGNAT
/// address there cannot be used for an invite code, whatever the router says.
pub fn classify_host(
    running: bool,
    upnp_enabled: bool,
    status: Option<&ServerStatus>,
    configured: Option<Ipv4Addr>,
) -> HostState {
    if !running {
        return HostState::ServerNotRunning;
    }
    if let Some(ip) = configured {
        if is_cgnat_ipv4(ip) || !is_public_ipv4(ip) {
            return HostState::Cgnat;
        }
    }
    let configured_public = configured.is_some();
    if !upnp_enabled {
        return HostState::UpnpOff;
    }
    let Some(status) = status else {
        return HostState::Unknown;
    };
    let detected = status.public_ip.trim().parse::<Ipv4Addr>().ok();
    if detected.is_some_and(|ip| is_cgnat_ipv4(ip) || !is_public_ipv4(ip)) {
        return HostState::Cgnat;
    }
    match status.upnp.as_str() {
        "mapped" => match status.wan.as_str() {
            "cgnat" | "private" => HostState::Cgnat,
            "public" => HostState::PortsOpen,
            _ if configured_public || !status.public_ip.trim().is_empty() => HostState::PortsOpen,
            _ => HostState::NoPublicAddress,
        },
        "searching" => HostState::Searching,
        "no_router" => HostState::UpnpUnavailable,
        "refused" => HostState::UpnpRefused,
        _ => HostState::Unknown,
    }
}

/// The user-facing text for a hosting state, in `lang`, naming the actual ports in use.
pub fn host_status_message(lang: &str, state: HostState, tcp: u16, udp: u16, p2p: u16) -> String {
    let ports = [
        tcp.to_string(),
        udp.to_string(),
        p2p.to_string(),
    ];
    match state {
        HostState::ServerNotRunning => {
            tr(lang, "The server is not running. Start hosting first.").to_string()
        }
        HostState::UpnpOff => tr_fmt(
            lang,
            "Automatic port opening is off. Forward TCP {} and UDP {} (plus the P2P port {}) to this PC, or turn on UPnP.",
            &[&ports[0], &ports[1], &ports[2]],
        ),
        HostState::Searching => {
            tr(lang, "Asking your router to open the ports…").to_string()
        }
        HostState::PortsOpen => tr(
            lang,
            "Ports opened on your router. Your invite code works for internet friends.",
        )
        .to_string(),
        HostState::NoPublicAddress => tr(
            lang,
            "The router opened the ports but did not report a public IPv4 address. Set your public IP above or check the router's WAN status.",
        )
        .to_string(),
        HostState::Cgnat => tr(
            lang,
            "Your connection is behind carrier-grade NAT: the router's WAN address is private, so hosting over the internet won't work. Let someone else host, or use a VPN such as Tailscale.",
        )
        .to_string(),
        HostState::UpnpUnavailable => tr_fmt(
            lang,
            "Your router didn't open the port: UPnP is unavailable. Enable UPnP on the router or forward TCP {} and UDP {} (plus the P2P port {}) to this PC.",
            &[&ports[0], &ports[1], &ports[2]],
        ),
        HostState::UpnpRefused => tr_fmt(
            lang,
            "Your router refused to open the port. Enable UPnP on the router or forward TCP {} and UDP {} (plus the P2P port {}) to this PC.",
            &[&ports[0], &ports[1], &ports[2]],
        ),
        HostState::Unknown => {
            tr(lang, "Port status appears while the server is running.").to_string()
        }
    }
}

#[derive(Debug, Clone, Default)]
pub struct ProbeSnapshot {
    pub checks: Vec<Check>,
    pub ready: bool,
    pub tcp_ok: bool,
    pub status_ok: Option<bool>,
    pub udp_ok: Option<bool>,
    pub updated: Option<Instant>,
    pub status: Option<ServerStatus>,
    pub last_error: String,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ProbeConfig {
    pub host: String,
    pub tcp_port: u16,
    pub status_port: u16,
    pub status_token: String,
    pub udp_port: u16,
    /// Local/host readiness needs the status endpoint (or UDP when status is disabled).
    pub require_status: bool,
    /// Real shadNet has a different STUN header; do not send the gvnet echo to it.
    pub probe_udp: bool,
}

impl Default for ProbeConfig {
    fn default() -> Self {
        Self {
            host: "127.0.0.1".into(),
            tcp_port: 31333,
            status_port: 31336,
            status_token: String::new(),
            udp_port: 31334,
            require_status: true,
            probe_udp: true,
        }
    }
}

/// The worker probes, then waits this long. A probe that takes longer only delays the next run,
/// so two probes never overlap even with the mobile-data timeouts below.
const PROBE_INTERVAL: Duration = Duration::from_millis(1500);
/// A check that was up is shown down only after this many consecutive failed probes; one
/// success shows it up again at once.
const PROBE_DOWN_AFTER: u8 = 3;

/// Per-check failure streaks carried between probes by the worker thread.
#[derive(Default)]
struct Hysteresis {
    failures: HashMap<String, u8>,
    /// The last successful detail per label, so repeated failures do not stack "last error" text.
    good: HashMap<String, String>,
    ready_failures: u8,
}

impl Hysteresis {
    fn clear(&mut self) {
        self.failures.clear();
        self.good.clear();
        self.ready_failures = 0;
    }

    /// Keeps a previously-up check up through short failures, with the latest error in its
    /// detail so the tooltip explains the transient. One success shows it up again at once.
    fn settle(&mut self, previous: &ProbeSnapshot, next: &mut ProbeSnapshot) {
        for check in &mut next.checks {
            let old = previous.checks.iter().find(|old| old.label == check.label);
            let was_up = old.is_some_and(|old| old.ok == Some(true));
            match check.ok {
                Some(true) => {
                    self.failures.remove(&check.label);
                    self.good.insert(check.label.clone(), check.detail.clone());
                }
                Some(false) if was_up => {
                    let failures = self.failures.entry(check.label.clone()).or_default();
                    *failures = failures.saturating_add(1);
                    if *failures < PROBE_DOWN_AFTER {
                        let good = self
                            .good
                            .get(&check.label)
                            .cloned()
                            .or_else(|| old.map(|old| old.detail.clone()))
                            .unwrap_or_default();
                        check.ok = Some(true);
                        check.detail = format!("{good} · last error: {}", check.detail);
                    }
                }
                _ => {}
            }
        }
        // The page's Reachable/Unreachable text follows `ready`, so it needs the same hold.
        if next.ready {
            self.ready_failures = 0;
        } else if previous.ready {
            self.ready_failures = self.ready_failures.saturating_add(1);
            if self.ready_failures < PROBE_DOWN_AFTER {
                next.ready = true;
            }
        }
    }
}

struct WorkerState {
    config: ProbeConfig,
    generation: u64,
    /// A worker with nothing to watch (the local probe while automatic discovery is off) sleeps
    /// without connecting anywhere.
    paused: bool,
    /// Failure streaks between probes; cleared when the watched endpoint changes.
    hysteresis: Hysteresis,
}

/// A background prober: one thread updates a snapshot every 1.5 s or when asked to refresh.
pub struct ProbeWorker {
    snapshot: Arc<Mutex<ProbeSnapshot>>,
    shared: Arc<(Mutex<WorkerState>, Condvar)>,
}

impl ProbeWorker {
    pub fn new(config: ProbeConfig) -> Self {
        let snapshot = Arc::new(Mutex::new(ProbeSnapshot {
            updated: Some(Instant::now()),
            ..Default::default()
        }));
        let shared = Arc::new((
            Mutex::new(WorkerState {
                config,
                generation: 0,
                paused: false,
                hysteresis: Hysteresis::default(),
            }),
            Condvar::new(),
        ));
        let s = Arc::clone(&snapshot);
        let w = Arc::clone(&shared);
        std::thread::Builder::new()
            .name("exmbo-server".into())
            .spawn(move || loop {
                let (lock, cvar) = &*w;
                let guard = match lock.lock() {
                    Ok(guard) => guard,
                    Err(_) => continue,
                };
                let (guard, _) = match cvar.wait_timeout(guard, PROBE_INTERVAL) {
                    Ok(pair) => pair,
                    Err(_) => continue,
                };
                // A refresh during the wait wakes us early; a config change is the snapshot's
                // next probe anyway. A paused worker connects nowhere.
                let config = guard.config.clone();
                let generation = guard.generation;
                let paused = guard.paused;
                drop(guard);
                if !paused {
                    let mut snap = probe_once(&config);
                    // Publish only if the config did not change while probing. The config lock is
                    // held across the snapshot write so a late old-config result cannot overwrite
                    // the cleared state a new endpoint/mode installed.
                    if let Ok(mut shared_state) = lock.lock() {
                        if shared_state.generation == generation && !shared_state.paused {
                            if let Ok(mut shared_snap) = s.lock() {
                                shared_state.hysteresis.settle(&shared_snap, &mut snap);
                                *shared_snap = snap;
                            }
                        }
                    }
                }
            })
            .ok();
        Self { snapshot, shared }
    }

    fn clear_snapshot(&self) {
        if let Ok(mut shared) = self.snapshot.lock() {
            *shared = ProbeSnapshot {
                updated: Some(Instant::now()),
                ..Default::default()
            };
        }
    }

    /// Change what is watched. Returns true when the endpoint/mode changed: the old snapshot
    /// belongs to the old target and is cleared, so PLAY cannot reuse it.
    pub fn set_config(&self, config: ProbeConfig) -> bool {
        let (lock, cvar) = &*self.shared;
        if let Ok(mut shared) = lock.lock() {
            if shared.config == config {
                return false;
            }
            shared.config = config;
            shared.generation = shared.generation.wrapping_add(1);
            shared.hysteresis.clear();
            self.clear_snapshot();
            drop(shared);
            cvar.notify_all();
            return true;
        }
        false
    }

    /// Stop or resume probing. Resuming wakes the worker so the first probe is immediate.
    pub fn set_paused(&self, paused: bool) {
        let (lock, cvar) = &*self.shared;
        if let Ok(mut shared) = lock.lock() {
            if shared.paused == paused {
                return;
            }
            shared.paused = paused;
            shared.generation = shared.generation.wrapping_add(1);
            if !paused {
                shared.hysteresis.clear();
            }
            drop(shared);
            if !paused {
                // The last answer may be from before the pause; wait for a fresh one.
                self.clear_snapshot();
            }
            cvar.notify_all();
        }
    }

    /// Probe now (off the UI thread), e.g. after Start/Stop.
    pub fn refresh(&self) {
        let (lock, cvar) = &*self.shared;
        if let Ok(mut shared) = lock.lock() {
            shared.generation = shared.generation.wrapping_add(1);
            cvar.notify_all();
        }
    }

    pub fn config(&self) -> ProbeConfig {
        let (lock, _) = &*self.shared;
        lock.lock()
            .map(|shared| shared.config.clone())
            .unwrap_or_default()
    }

    pub fn snapshot(&self) -> ProbeSnapshot {
        self.snapshot.lock().map(|s| s.clone()).unwrap_or_default()
    }

    /// One probe now (tests and the manual screenshot harness only; the window never calls this).
    pub fn probe_now(&self) -> ProbeSnapshot {
        let snap = probe_once(&self.config());
        if let Ok(mut shared) = self.snapshot.lock() {
            *shared = snap.clone();
        }
        snap
    }
}

fn normalize_host(host: &str) -> String {
    let host = host.trim();
    if host.is_empty()
        || host == "0.0.0.0"
        || host == "::"
        || host.eq_ignore_ascii_case("localhost")
    {
        "127.0.0.1".into()
    } else {
        host.to_string()
    }
}

/// Mobile data needs more than a LAN's few milliseconds: phone hotspots were flapping the
/// readiness rows while the game connection itself stayed up.
const TCP_CONNECT_TIMEOUT: Duration = Duration::from_millis(2500);
const UDP_REPLY_TIMEOUT: Duration = Duration::from_millis(1500);
const STATUS_TIMEOUT: Duration = Duration::from_millis(2500);

fn tcp_probe(host: &str, port: u16) -> Result<(), String> {
    let host = normalize_host(host);
    let addrs: Vec<SocketAddr> = (host.as_str(), port)
        .to_socket_addrs()
        .map_err(|e| format!("resolve: {e}"))?
        .collect();
    let mut last = "no address".to_string();
    for addr in addrs {
        match TcpStream::connect_timeout(&addr, TCP_CONNECT_TIMEOUT) {
            Ok(_) => return Ok(()),
            Err(e) => last = e.to_string(),
        }
    }
    Err(last)
}

/// `GET /status`, with the optional bearer token.
pub fn fetch_status(host: &str, port: u16, token: &str) -> Result<ServerStatus, String> {
    if port == 0 {
        return Err("status port disabled".into());
    }
    let host = normalize_host(host);
    let authority = if host.contains(':') {
        format!("[{host}]:{port}")
    } else {
        format!("{host}:{port}")
    };
    let url = format!("http://{authority}/status");
    let mut config = ureq::Agent::config_builder();
    config = config.timeout_global(Some(STATUS_TIMEOUT));
    let agent: ureq::Agent = config.build().into();
    let mut request = agent.get(&url).header("User-Agent", "exmbo-launcher");
    if !token.trim().is_empty() {
        request = request.header("Authorization", &format!("Bearer {}", token.trim()));
    }
    let response = request.call().map_err(|e| e.to_string())?;
    let body = response.into_body();
    let mut text = String::new();
    body.into_reader()
        .take(1 << 20)
        .read_to_string(&mut text)
        .map_err(|e| e.to_string())?;
    serde_json::from_str(&text).map_err(|e| e.to_string())
}

/// The gvnet STUN echo: `FF FF FF FF 01 <16-byte probe npid> <4 zero bytes>`; the reply is
/// `FF FF FF FF <4-byte ip> <2-byte port>` within 1.5 s.
pub fn udp_echo_probe(host: &str, port: u16) -> Result<(Ipv4Addr, u16), String> {
    if port == 0 {
        return Err("UDP port disabled".into());
    }
    let socket = UdpSocket::bind("0.0.0.0:0").map_err(|e| e.to_string())?;
    socket
        .set_read_timeout(Some(UDP_REPLY_TIMEOUT))
        .map_err(|e| e.to_string())?;
    let mut packet = Vec::with_capacity(25);
    packet.extend_from_slice(&[0xFF, 0xFF, 0xFF, 0xFF, 0x01]);
    let mut npid = [0u8; 16];
    let probe = b"__exmbo_probe__";
    npid[..probe.len()].copy_from_slice(probe);
    packet.extend_from_slice(&npid);
    packet.extend_from_slice(&[0, 0, 0, 0]);
    let host = normalize_host(host);
    let addr: SocketAddr = (host.as_str(), port)
        .to_socket_addrs()
        .map_err(|e| e.to_string())?
        .next()
        .ok_or("no address")?;
    // A connected socket makes the kernel report an ICMP port-unreachable at once instead of
    // waiting out the reply timeout, and only accepts replies from the probed peer.
    socket.connect(addr).map_err(|e| e.to_string())?;
    socket.send(&packet).map_err(|e| e.to_string())?;
    let mut buf = [0u8; 64];
    let (n, from) = socket.recv_from(&mut buf).map_err(|e| e.to_string())?;
    // Only the host we probed may answer.
    if from.ip() != addr.ip() {
        return Err("UDP reply from another host".into());
    }
    if n < 10 || buf[..4] != [0xFF, 0xFF, 0xFF, 0xFF] {
        return Err("unexpected UDP probe reply".into());
    }
    let ip = Ipv4Addr::new(buf[4], buf[5], buf[6], buf[7]);
    let port = u16::from_be_bytes([buf[8], buf[9]]);
    Ok((ip, port))
}

/// One probe of the configured host.
pub fn probe_once(config: &ProbeConfig) -> ProbeSnapshot {
    let host = normalize_host(&config.host);
    let mut checks = Vec::new();
    let tcp = tcp_probe(&host, config.tcp_port);
    checks.push(match &tcp {
        Ok(()) => Check::up("TCP", format!("{host}:{} reachable", config.tcp_port)),
        Err(e) => Check::down("TCP", format!("{host}:{}: {e}", config.tcp_port)),
    });
    let mut last_error = String::new();
    let status = if config.status_port == 0 {
        None
    } else {
        Some(fetch_status(
            &host,
            config.status_port,
            &config.status_token,
        ))
    };
    let status_ok = status.as_ref().map(Result::is_ok);
    match &status {
        Some(Ok(s)) => checks.push(Check::up(
            "Status",
            format!(
                "{host}:{} · {} players · {} rooms",
                config.status_port, s.totals.players, s.totals.rooms
            ),
        )),
        Some(Err(e)) => {
            last_error = e.clone();
            checks.push(Check::down(
                "Status",
                format!("{host}:{}: {e}", config.status_port),
            ));
        }
        None => checks.push(Check::unknown("Status", "disabled")),
    }
    let udp_ok = if !config.probe_udp {
        None
    } else if let Some(Ok(s)) = &status {
        if s.udp_bound {
            Some(true)
        } else {
            udp_echo_probe(&host, config.udp_port).ok().map(|_| true)
        }
    } else {
        match udp_echo_probe(&host, config.udp_port) {
            Ok(_) => Some(true),
            Err(e) => {
                if last_error.is_empty() && status.is_none() {
                    last_error = e;
                }
                Some(false)
            }
        }
    };
    checks.push(match udp_ok {
        Some(true) => Check::up(
            "UDP",
            match &status {
                Some(Ok(s)) if s.udp_bound => format!("bound (UDP {})", s.udp_port),
                _ => format!("echo on UDP {}", config.udp_port),
            },
        ),
        Some(false) => Check::down("UDP", format!("{} no reply", config.udp_port)),
        None if !config.probe_udp => Check::unknown("UDP", "not probed for this mode"),
        None => Check::unknown("UDP", "unknown (no UDP status)"),
    });
    let ready = if config.require_status {
        tcp.is_ok()
            && match config.status_port {
                0 => udp_ok == Some(true),
                _ => status_ok == Some(true),
            }
    } else {
        tcp.is_ok()
    };
    ProbeSnapshot {
        checks,
        ready,
        tcp_ok: tcp.is_ok(),
        status_ok,
        udp_ok,
        updated: Some(Instant::now()),
        status: status.and_then(Result::ok),
        last_error,
    }
}

/// A random launcher-generated status token (hex).
pub fn random_token() -> String {
    let mut bytes = [0u8; 16];
    if let Ok(mut file) = std::fs::File::open("/dev/urandom") {
        let _ = file.read_exact(&mut bytes);
    } else {
        let now = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_nanos())
            .unwrap_or(0)
            ^ (std::process::id() as u128) << 64;
        for (i, b) in bytes.iter_mut().enumerate() {
            *b = (now >> ((i % 16) * 8)) as u8;
        }
    }
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

/// How the server is started: the bundled binary with argv, or the user's shell command.
#[derive(Debug, Clone)]
pub enum StartCommand {
    Bundled {
        program: PathBuf,
        args: Vec<String>,
        token: String,
        nonce: String,
    },
    Custom(String),
}

/// The start command plus the environment secrets (never argv, never the log).
#[derive(Debug, Clone)]
pub struct StartSpec {
    pub command: StartCommand,
    pub env: Vec<(String, String)>,
    /// The command shown in the log and the page. A custom command is not echoed.
    pub display: String,
}

fn parse_port(store: &Store, key: &str, default: u16) -> Result<u16, String> {
    let text = store.text(key);
    if text.trim().is_empty() {
        return Ok(default);
    }
    text.trim()
        .parse::<u16>()
        .map_err(|_| format!("{key}: not a port: {}", text.trim()))
}

/// A token that is safe to persist and send as one value: trimmed, with no control characters.
fn clean_token(text: &str) -> String {
    crate::core::store::clean_secret(text).unwrap_or_default()
}

/// The launcher's own token per launch so `/status` shows players and rooms.
fn launch_token(store: &Store, mode: &str) -> String {
    if matches!(mode, "local" | "host") {
        random_token()
    } else {
        clean_token(&store.text("server_status_token"))
    }
}

/// The bundled binary for this platform (`gvnet-server.exe` on Windows).
pub fn bundled_program(paths: &Paths) -> Option<PathBuf> {
    let names: &[&str] = if cfg!(windows) {
        &["out/gpu/gvnet-server.exe", "bin/gvnet-server.exe"]
    } else {
        &["out/gpu/gvnet-server", "bin/gvnet-server"]
    };
    names
        .iter()
        .map(|name| paths.port_dir.join(name))
        .find(|path| path.is_file())
}

/// The configured start command. Empty settings mean the bundled server.
pub fn start_spec(store: &Store, paths: &Paths) -> Result<StartSpec, String> {
    let mode = store.text("online_mode");
    let configured = store.text("server_start_command");
    let password = store.text("server_password");
    let mut env = Vec::new();
    if !password.is_empty() {
        env.push(("GVNET_PASSWORD".to_string(), password));
    }
    // Host mode is the only mode that opens ports. The saved toggle is the default, and an
    // explicit 0 under either spelling wins. Local mode binds loopback and the server skips
    // mapping there too; a joiner never runs a server.
    let upnp = mode == "host"
        && crate::core::env_compat::upnp_enabled(
            store.flag("upnp"),
            std::env::var("EXMBO_UPNP").ok().as_deref(),
            std::env::var("SANCTUARY_UPNP").ok().as_deref(),
        );
    env.push((
        "EXMBO_UPNP".to_string(),
        if upnp { "1" } else { "0" }.to_string(),
    ));
    if !configured.trim().is_empty() {
        let command = configured.trim().to_string();
        let token = launch_token(store, &mode);
        if !token.is_empty() {
            env.push(("GVNET_STATUS_TOKEN".to_string(), token));
        }
        return Ok(StartSpec {
            // A shell command cannot be redacted safely; never copy it into the log/page.
            display: "custom server command".to_string(),
            command: StartCommand::Custom(command),
            env,
        });
    }
    let program = bundled_program(paths).ok_or_else(|| {
        "no server binary found (out/gpu/gvnet-server or bin/gvnet-server)".to_string()
    })?;
    let port = parse_port(store, "server_port", 31333)?;
    if port == 0 {
        return Err("server_port: port 0 is not allowed".into());
    }
    let status_port = parse_port(store, "server_status_port", 31336)?;
    let discovery_port = parse_port(store, "server_discovery_port", 31337)?;
    let mut args = vec![
        "--port".to_string(),
        port.to_string(),
        "--status-port".to_string(),
        status_port.to_string(),
        "--status-bind".to_string(),
        "127.0.0.1".to_string(),
        "--discovery-port".to_string(),
        discovery_port.to_string(),
    ];
    let name = store.text("server_name").trim().to_string();
    if !name.is_empty() {
        args.extend(["--name".to_string(), name]);
    }
    if mode == "host" {
        // The launcher owns the host code: a 0600 codes file under the data dir, never argv.
        // Registering at startup makes internet entry work before (or without) a game sign-in.
        crate::core::room_code::ensure_host_code(paths)
            .map_err(|error| format!("host room code: {error}"))?;
        let path = crate::core::room_code::host_codes_path(paths);
        let path = std::fs::canonicalize(&path)
            .unwrap_or_else(|_| path.clone())
            .to_string_lossy()
            .into_owned();
        args.extend(["--bind".into(), "0.0.0.0".into(), "--announce".into()]);
        args.extend(["--room-codes-file".into(), path]);
        // A typo must not stop hosting: only a public IPv4 is handed to the server.
        let public_ip = store
            .text("public_ip")
            .trim()
            .parse::<std::net::Ipv4Addr>()
            .ok()
            .filter(|ip| crate::core::invite::is_public_ipv4(*ip));
        if let Some(public_ip) = public_ip {
            args.extend(["--public-ip".into(), public_ip.to_string()]);
        }
    } else {
        args.extend(["--bind".into(), "127.0.0.1".into()]);
    }
    let token = launch_token(store, &mode);
    if !token.is_empty() {
        env.push(("GVNET_STATUS_TOKEN".to_string(), token.clone()));
    }
    let nonce = random_token();
    env.push(("GVNET_LAUNCH_NONCE".to_string(), nonce.clone()));
    let mut display = program.to_string_lossy().into_owned();
    for arg in &args {
        display.push(' ');
        display.push_str(arg);
    }
    Ok(StartSpec {
        display,
        command: StartCommand::Bundled {
            program,
            args,
            token,
            nonce,
        },
        env,
    })
}

#[cfg(target_os = "linux")]
#[derive(Debug, Clone)]
struct AdoptedServer {
    pid: u32,
    nonce: String,
    exe: PathBuf,
    start_time: u64,
}

/// A started server command and the log it writes to.
pub struct ServerProcess {
    child: Option<Child>,
    /// A bundled server left by an earlier launcher run, with the identity that proves it.
    #[cfg(target_os = "linux")]
    adopted: Option<AdoptedServer>,
    pid_path: PathBuf,
    /// The launcher ran the start command; stays true after a short systemctl/podman shell exits.
    pub started_by_us: bool,
    stop_on_drop: bool,
    /// Windows: a job that ends this run's server when the launcher dies, however it dies.
    #[cfg(windows)]
    job: Option<crate::core::platform::Job>,
    /// Windows: whether that job currently carries the kill-on-close rule.
    #[cfg(windows)]
    job_armed: bool,
    stop_pending: Arc<AtomicBool>,
    stop_started: bool,
    launch_token: String,
    /// Status port of a bundled server, used for the graceful `/shutdown` before a force kill.
    status_port: Option<u16>,
    pub log_path: PathBuf,
    pub last_message: String,
    pub start_command: String,
}

impl ServerProcess {
    pub fn new(log_path: PathBuf) -> Self {
        Self {
            child: None,
            #[cfg(target_os = "linux")]
            adopted: None,
            pid_path: log_path.with_file_name("gvnet-server.pid"),
            started_by_us: false,
            stop_on_drop: false,
            #[cfg(windows)]
            job: None,
            #[cfg(windows)]
            job_armed: false,
            stop_pending: Arc::new(AtomicBool::new(false)),
            stop_started: false,
            launch_token: String::new(),
            status_port: None,
            log_path,
            last_message: String::new(),
            start_command: String::new(),
        }
    }

    /// Linux only. Recognises a bundled server this launcher left behind, only when the pid file
    /// proves its exact binary, uid, launch nonce and start time. Any mismatch deletes the pid file.
    /// Windows/macOS never adopt: a previous server is left as managed externally.
    pub fn adopt(&mut self, expected: &Path) {
        #[cfg(target_os = "linux")]
        {
            let Ok(text) = std::fs::read_to_string(&self.pid_path) else {
                return;
            };
            let lines: Vec<&str> = text.lines().collect();
            if lines.len() < 5 {
                let _ = std::fs::remove_file(&self.pid_path);
                return;
            }
            let pid = lines[0].trim().parse::<u32>().ok();
            let nonce = lines[1].trim().to_string();
            let exe = PathBuf::from(lines[2].trim());
            let start_time = lines[3].trim().parse::<u64>().ok();
            let token = clean_token(lines[4]);
            let expected = std::fs::canonicalize(expected).unwrap_or_else(|_| expected.into());
            if let (Some(pid), Some(start_time)) = (pid, start_time) {
                let adopted = AdoptedServer {
                    pid,
                    nonce,
                    exe,
                    start_time,
                };
                if verify_adopted(&adopted)
                    && std::fs::canonicalize(&adopted.exe).ok().as_deref()
                        == Some(expected.as_path())
                {
                    self.adopted = Some(adopted);
                    self.started_by_us = true;
                    self.launch_token = token;
                    self.last_message = "adopted a server from a previous launcher run".into();
                    return;
                }
            }
            let _ = std::fs::remove_file(&self.pid_path);
        }
        #[cfg(not(target_os = "linux"))]
        {
            let _ = expected;
        }
    }

    /// Writes pid + nonce + canonical exe + start time + token atomically with mode 0600. The
    /// error is reported to the player and the just-started process is not left unmanaged.
    #[cfg(target_os = "linux")]
    fn write_pidfile(
        &self,
        pid: u32,
        nonce: &str,
        program: &Path,
        token: &str,
    ) -> Result<(), String> {
        let start_time = proc_start_time(pid)
            .ok_or_else(|| "could not read the process start time".to_string())?;
        let exe = std::fs::canonicalize(program).unwrap_or_else(|_| program.to_path_buf());
        let parent = self
            .pid_path
            .parent()
            .ok_or_else(|| "pid file has no parent folder".to_string())?;
        std::fs::create_dir_all(parent)
            .map_err(|error| format!("create {}: {error}", parent.display()))?;
        let text = format!(
            "{pid}\n{nonce}\n{}\n{start_time}\n{}\n",
            exe.display(),
            clean_token(token)
        );
        use std::io::Write as _;
        let mut temp = tempfile::Builder::new()
            .prefix(".gvnet-server.pid-")
            .tempfile_in(parent)
            .map_err(|error| format!("create pid temp file: {error}"))?;
        use std::os::unix::fs::PermissionsExt;
        std::fs::set_permissions(temp.path(), std::fs::Permissions::from_mode(0o600))
            .map_err(|error| format!("set pid file mode: {error}"))?;
        temp.write_all(text.as_bytes())
            .map_err(|error| format!("write pid file: {error}"))?;
        temp.as_file()
            .sync_all()
            .map_err(|error| format!("sync pid file: {error}"))?;
        temp.persist(&self.pid_path)
            .map_err(|error| format!("rename pid file: {}", error.error))?;
        Ok(())
    }

    #[cfg(not(target_os = "linux"))]
    fn write_pidfile(
        &self,
        _pid: u32,
        _nonce: &str,
        _program: &Path,
        _token: &str,
    ) -> Result<(), String> {
        // Pid-file adoption is Linux-only; Windows/macOS treat a previous server as external.
        Ok(())
    }

    fn remove_pidfile(&self) {
        let _ = std::fs::remove_file(&self.pid_path);
    }

    pub fn is_running(&self) -> bool {
        #[cfg(target_os = "linux")]
        if self.adopted.as_ref().is_some_and(|a| process_alive(a.pid)) {
            return true;
        }
        self.child.is_some()
    }

    pub fn launch_token(&self) -> &str {
        &self.launch_token
    }

    pub fn is_stopping(&self) -> bool {
        self.stop_pending.load(Ordering::Relaxed)
    }

    pub fn is_adopted(&self) -> bool {
        #[cfg(target_os = "linux")]
        {
            self.adopted.is_some()
        }
        #[cfg(not(target_os = "linux"))]
        {
            false
        }
    }

    pub fn set_stop_on_drop(&mut self, stop: bool) {
        self.stop_on_drop = stop;
        #[cfg(windows)]
        if let Some(job) = self.job.as_mut() {
            // A live game keeps the server after the launcher closes: an orderly exit disarms the
            // close rule, so only a crash/TerminateProcess ends the server then. Only a change is
            // sent (this runs on UI ticks, and an arm-then-disarm pair could race the exit).
            if self.job_armed != stop {
                // Keep the old state when Windows refused: the next tick retries, and the cache
                // never says "disarmed" for a job that is still armed.
                if job.set_kill_on_close(stop) {
                    self.job_armed = stop;
                }
            }
        }
    }

    /// Starts the command from the settings (or the bundled server). Refuses when this launcher
    /// already issued a start (`Restart` stops first).
    pub fn start(&mut self, store: &Store, paths: &Paths) -> Result<(), String> {
        self.poll();
        if self.child.is_some() {
            return Err("a server command is already running".into());
        }
        if self.stop_pending.load(Ordering::Relaxed) {
            return Err("the previous server is still stopping".into());
        }
        if self.started_by_us {
            return Err("the launcher already started this server; use Restart".into());
        }
        let spec = start_spec(store, paths)?;
        let workdir = workdir(store, paths);
        let keep_running = store.flag("server_keep_running");
        let child = match &spec.command {
            StartCommand::Bundled { program, args, .. } => spawn_argv(
                program,
                args,
                &spec.env,
                Some(&workdir),
                &self.log_path,
                &spec.display,
            )?,
            StartCommand::Custom(command) => spawn_shell(
                command,
                &spec.env,
                Some(&workdir),
                &self.log_path,
                &spec.display,
            )?,
        };
        let mut child = child;
        let child_pid = child.id();
        // Windows: an abnormal end (TerminateProcess, Task Manager) must not leave this run's
        // server behind. `server_keep_running` asks the opposite, so the child stays outside the
        // job then; set_stop_on_drop disarms it when an orderly exit keeps the server.
        #[cfg(windows)]
        {
            self.job = if keep_running {
                None
            } else {
                crate::core::platform::Job::attach_kill_on_close(&child)
            };
            self.job_armed = self.job.is_some();
        }
        let launch_token = match &spec.command {
            StartCommand::Bundled {
                program,
                token,
                nonce,
                ..
            } => {
                if let Err(error) = self.write_pidfile(child_pid, nonce, program, token) {
                    let _ = kill_tree(&mut child);
                    return Err(format!("could not write the server pid file: {error}"));
                }
                token.clone()
            }
            StartCommand::Custom(_) => spec
                .env
                .iter()
                .find(|(key, _)| key == "GVNET_STATUS_TOKEN")
                .map(|(_, value)| value.clone())
                .unwrap_or_default(),
        };
        self.status_port = match &spec.command {
            StartCommand::Bundled { .. } => parse_port(store, "server_status_port", 31336).ok(),
            StartCommand::Custom(_) => None,
        };
        self.child = Some(child);
        self.started_by_us = true;
        self.stop_started = false;
        self.stop_on_drop = !keep_running;
        self.launch_token = launch_token;
        self.start_command = spec.display.clone();
        self.last_message = format!("started: {}", spec.display);
        Ok(())
    }

    /// Stops a server this launcher started (or whose start command it ran). The slow stop
    /// command and process-tree wait run on a thread; the window only sees `stop_pending`.
    pub fn stop(&mut self, store: &Store, paths: &Paths) -> Result<(), String> {
        if !self.started_by_us {
            return Err("managed externally".into());
        }
        let stop_command = store.text("server_stop_command");
        let workdir = workdir(store, paths);
        let log = self.log_path.clone();
        // Open and verify the pidfd before moving any handle. Without pidfd support the adopted
        // server is left alone; there is no numeric-signal fallback.
        #[cfg(target_os = "linux")]
        let adopted = match self.adopted.take() {
            Some(adopted) => match adopted_stop_start(&adopted) {
                Ok(Some(fd)) => Some((adopted, fd)),
                Ok(None) => None,
                Err(error) => {
                    self.adopted = Some(adopted);
                    return Err(error);
                }
            },
            None => None,
        };
        let child_slot = Arc::new(Mutex::new(self.child.take()));
        #[cfg(target_os = "linux")]
        let adopted_slot = Arc::new(Mutex::new(adopted));
        let pid_path = self.pid_path.clone();
        let pending = Arc::clone(&self.stop_pending);
        let pending_thread = Arc::clone(&pending);
        pending.store(true, Ordering::Relaxed);
        let display = "stop server".to_string();
        let thread_child = Arc::clone(&child_slot);
        #[cfg(windows)]
        let graceful_port = self.status_port;
        #[cfg(windows)]
        let graceful_token = self.launch_token.clone();
        #[cfg(target_os = "linux")]
        let thread_adopted = Arc::clone(&adopted_slot);
        let spawn = std::thread::Builder::new()
            .name("sanctuary-stop-server".into())
            .spawn(move || {
                let child = thread_child.lock().ok().and_then(|mut slot| slot.take());
                #[cfg(target_os = "linux")]
                let adopted = thread_adopted.lock().ok().and_then(|mut slot| slot.take());
                if !stop_command.trim().is_empty() {
                    // The command itself is never copied into the log.
                    let _ = spawn_shell(stop_command.trim(), &[], Some(&workdir), &log, &display)
                        .and_then(|mut child| {
                            child.wait().map(|_| child).map_err(|e| e.to_string())
                        });
                }
                if let Some(mut child) = child {
                    #[cfg(windows)]
                    stop_child(&mut child, graceful_port, &graceful_token);
                    #[cfg(not(windows))]
                    let _ = kill_tree(&mut child);
                }
                let mut remove_pidfile = true;
                #[cfg(target_os = "linux")]
                if let Some((adopted, fd)) = adopted {
                    // The pidfd pins this exact process; no group kill and no numeric fallback.
                    if finish_adopted(&adopted, fd).is_err() {
                        remove_pidfile = false;
                    }
                }
                if remove_pidfile {
                    let _ = std::fs::remove_file(&pid_path);
                }
                pending_thread.store(false, Ordering::Relaxed);
            });
        if spawn.is_err() {
            // Thread creation failed: keep the handles so the player can try again.
            self.child = child_slot.lock().ok().and_then(|mut slot| slot.take());
            #[cfg(target_os = "linux")]
            {
                self.adopted = adopted_slot
                    .lock()
                    .ok()
                    .and_then(|mut slot| slot.take())
                    .map(|(adopted, _)| adopted);
            }
            pending.store(false, Ordering::Relaxed);
            return Err("could not start the stop thread".into());
        }
        self.stop_started = true;
        self.started_by_us = false;
        self.launch_token.clear();
        self.last_message = "stopping: stop server".to_string();
        Ok(())
    }

    /// Stops now, for the window closing (the UI is going away). An adopted server is never
    /// stopped implicitly; explicit Stop/Restart or the opted game-exit stop handles it.
    pub fn stop_now(&mut self, store: &Store, paths: &Paths) -> Result<(), String> {
        if self.is_adopted() {
            return Err("the adopted server must be stopped explicitly with Stop".into());
        }
        if !self.started_by_us && !self.stop_pending.load(Ordering::Relaxed) {
            return Err("managed externally".into());
        }
        let deadline = Instant::now() + Duration::from_secs(4);
        while self.stop_pending.load(Ordering::Relaxed) && Instant::now() < deadline {
            std::thread::sleep(Duration::from_millis(25));
        }
        if !self.started_by_us {
            self.remove_pidfile();
            return Ok(());
        }
        let stop_command = store.text("server_stop_command");
        if !stop_command.trim().is_empty() {
            // The command itself is never copied into the log.
            let _ = spawn_shell(
                stop_command.trim(),
                &[],
                Some(&workdir(store, paths)),
                &self.log_path,
                "stop server",
            )
            .and_then(|mut child| child.wait().map(|_| child).map_err(|e| e.to_string()));
        }
        if let Some(mut child) = self.child.take() {
            #[cfg(windows)]
            stop_child(&mut child, self.status_port, &self.launch_token);
            #[cfg(not(windows))]
            let _ = kill_tree(&mut child);
        }
        self.remove_pidfile();
        self.started_by_us = false;
        self.launch_token.clear();
        self.last_message = "server stopped".to_string();
        Ok(())
    }

    /// Reaps an exited command. `started_by_us` stays true until Stop/Restart: a systemctl start
    /// exits at once while the service keeps running.
    pub fn poll(&mut self) {
        if let Some(child) = self.child.as_mut() {
            match child.try_wait() {
                Ok(Some(status)) => {
                    self.last_message = format!("server command exited ({status})");
                    self.child = None;
                    // The bundled process writes the pid file; a custom command never does.
                    self.remove_pidfile();
                }
                Ok(None) => {}
                Err(e) => {
                    self.last_message = format!("server command status error: {e}");
                    self.child = None;
                }
            }
        }
        #[cfg(target_os = "linux")]
        if let Some(adopted) = self.adopted.as_ref() {
            if !process_alive(adopted.pid) {
                self.adopted = None;
                self.started_by_us = false;
                self.launch_token.clear();
                self.remove_pidfile();
                self.last_message = "server stopped".to_string();
            }
        }
        if self.stop_started && !self.stop_pending.load(Ordering::Relaxed) {
            self.stop_started = false;
            self.last_message = "server stopped".to_string();
        }
    }
}

impl Drop for ServerProcess {
    fn drop(&mut self) {
        // An adopted server is never killed implicitly; only explicit Stop or the game-exit stop
        // may do that. A child this run started is cleaned up per the stop rules.
        if self.stop_on_drop {
            if let Some(mut child) = self.child.take() {
                #[cfg(windows)]
                stop_child(&mut child, self.status_port, &self.launch_token);
                #[cfg(not(windows))]
                let _ = kill_tree(&mut child);
                self.remove_pidfile();
            }
            // An adopted server keeps its pid file so the next launcher run can adopt it again.
        }
    }
}

fn workdir(store: &Store, paths: &Paths) -> PathBuf {
    let raw = store.text("server_workdir");
    if raw.trim().is_empty() {
        paths.port_dir.clone()
    } else {
        let p = PathBuf::from(raw);
        if p.is_absolute() {
            p
        } else {
            paths.port_dir.join(p)
        }
    }
}

fn open_log(log: &Path, display: &str) -> Result<std::fs::File, String> {
    if let Some(parent) = log.parent() {
        std::fs::create_dir_all(parent).map_err(|e| format!("{}: {e}", parent.display()))?;
    }
    let mut options = std::fs::OpenOptions::new();
    options.create(true).append(true);
    #[cfg(unix)]
    {
        use std::os::unix::fs::OpenOptionsExt;
        options.mode(0o600);
    }
    let mut file = options
        .open(log)
        .map_err(|e| format!("{}: {e}", log.display()))?;
    let _ = writeln!(file, "\n=== {} ===", now_label());
    let _ = writeln!(file, "$ {display}");
    Ok(file)
}

/// Runs the bundled server with argv: no shell, no quoting, no secrets in argv.
fn spawn_argv(
    program: &Path,
    args: &[String],
    env: &[(String, String)],
    cwd: Option<&Path>,
    log: &Path,
    display: &str,
) -> Result<Child, String> {
    let file = open_log(log, display)?;
    let mut cmd = Command::new(program);
    cmd.args(args)
        // The launcher's fresh values win; an inherited secret must not reach the bundled server.
        .env_remove("GVNET_PASSWORD")
        .env_remove("GVNET_STATUS_TOKEN")
        .envs(env.iter().map(|(k, v)| (k, v)))
        .stdin(Stdio::null())
        .stdout(Stdio::from(file.try_clone().map_err(|e| e.to_string())?))
        .stderr(Stdio::from(file));
    if let Some(dir) = cwd {
        cmd.current_dir(dir);
    }
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        cmd.process_group(0);
    }
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    cmd.spawn()
        .map_err(|e| format!("spawn '{}': {e}", display.split(' ').next().unwrap_or("")))
}

/// Runs a user-configured command through `sh -c` (or `cmd /C`). Only these commands are shell
/// commands; the bundled server never is.
fn spawn_shell(
    command: &str,
    env: &[(String, String)],
    cwd: Option<&Path>,
    log: &Path,
    display: &str,
) -> Result<Child, String> {
    let file = open_log(log, display)?;
    let mut cmd = if cfg!(windows) {
        let mut c = Command::new("cmd");
        c.arg("/C").arg(command);
        c
    } else {
        let mut c = Command::new("sh");
        c.arg("-c").arg(command);
        c
    };
    cmd.envs(env.iter().map(|(k, v)| (k, v)))
        .stdin(Stdio::null())
        .stdout(Stdio::from(file.try_clone().map_err(|e| e.to_string())?))
        .stderr(Stdio::from(file));
    if let Some(dir) = cwd {
        cmd.current_dir(dir);
    }
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        cmd.process_group(0);
    }
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    cmd.spawn().map_err(|e| format!("spawn '{display}': {e}"))
}

/// Ask a Windows launcher-started server to stop through its loopback status port, then wait a
/// short time for UpnpMap::Stop() to delete the mappings. `kill_tree` is still the fallback.
#[cfg(windows)]
fn stop_child(child: &mut Child, status_port: Option<u16>, token: &str) {
    if let Some(port) = status_port {
        if request_shutdown(port, token) {
            let deadline = Instant::now() + Duration::from_secs(3);
            while Instant::now() < deadline {
                if child.try_wait().is_ok_and(|status| status.is_some()) {
                    return;
                }
                std::thread::sleep(Duration::from_millis(25));
            }
        }
    }
    let _ = kill_tree(child);
}

/// `POST /shutdown` with the per-launch bearer token. Only loopback; the server closes the
/// connection without requiring a readable response.
fn request_shutdown(port: u16, token: &str) -> bool {
    if port == 0 || token.trim().is_empty() {
        return false;
    }
    let addr = SocketAddr::from(([127, 0, 0, 1], port));
    let Ok(mut stream) = TcpStream::connect_timeout(&addr, Duration::from_millis(500)) else {
        return false;
    };
    let _ = stream.set_read_timeout(Some(Duration::from_millis(500)));
    let _ = stream.set_write_timeout(Some(Duration::from_millis(500)));
    let request = format!(
        "POST /shutdown HTTP/1.1\r\nHost: 127.0.0.1:{port}\r\nAuthorization: Bearer {}\r\nContent-Length: 0\r\nConnection: close\r\n\r\n",
        token.trim()
    );
    if stream.write_all(request.as_bytes()).is_err() {
        return false;
    }
    let mut response = [0u8; 64];
    let _ = stream.read(&mut response);
    true
}

fn kill_tree(child: &mut Child) -> Result<(), String> {
    #[cfg(windows)]
    {
        let pid = child.id().to_string();
        let status = Command::new("taskkill")
            .args(["/PID", &pid, "/T", "/F"])
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .status();
        if !matches!(status, Ok(s) if s.success()) {
            let _ = child.kill();
        }
        let _ = child.wait();
        Ok(())
    }
    #[cfg(unix)]
    {
        use nix::sys::signal::{killpg, Signal};
        use nix::unistd::Pid;
        let pgid = Pid::from_raw(child.id() as i32);
        let _ = killpg(pgid, Signal::SIGTERM);
        let deadline = Instant::now() + Duration::from_secs(3);
        loop {
            let _ = child.try_wait();
            if child.try_wait().is_ok_and(|status| status.is_some()) {
                break;
            }
            // The group can outlive the shell that led it; signal 0 checks it.
            if killpg(pgid, None).is_err() {
                break;
            }
            if Instant::now() >= deadline {
                let _ = killpg(pgid, Signal::SIGKILL);
                break;
            }
            std::thread::sleep(Duration::from_millis(50));
        }
        let _ = child.wait();
        Ok(())
    }
}

fn process_alive(pid: u32) -> bool {
    #[cfg(unix)]
    {
        nix::sys::signal::kill(nix::unistd::Pid::from_raw(pid as i32), None).is_ok()
    }
    #[cfg(windows)]
    {
        let output = Command::new("tasklist")
            .args(["/FI", &format!("PID eq {pid}"), "/NH"])
            .output();
        output.is_ok_and(|out| String::from_utf8_lossy(&out.stdout).contains(&pid.to_string()))
    }
}

#[cfg(target_os = "linux")]
fn proc_start_time(pid: u32) -> Option<u64> {
    let stat = std::fs::read_to_string(format!("/proc/{pid}/stat")).ok()?;
    let rest = &stat[stat.rfind(')')? + 1..];
    rest.split_whitespace().nth(19)?.parse().ok()
}

#[cfg(target_os = "linux")]
fn proc_uid(pid: u32) -> Option<u32> {
    use std::os::unix::fs::MetadataExt;
    std::fs::metadata(format!("/proc/{pid}"))
        .ok()
        .map(|meta| meta.uid())
}

#[cfg(target_os = "linux")]
fn proc_exe(pid: u32) -> Option<PathBuf> {
    std::fs::canonicalize(format!("/proc/{pid}/exe")).ok()
}

#[cfg(target_os = "linux")]
fn has_launch_nonce(pid: u32, nonce: &str) -> bool {
    let Ok(environ) = std::fs::read(format!("/proc/{pid}/environ")) else {
        return false;
    };
    let expected = format!("GVNET_LAUNCH_NONCE={nonce}");
    environ
        .split(|byte| *byte == 0)
        .any(|entry| entry == expected.as_bytes())
}

/// The exact process we launched: same uid, canonical exe, start time and launch nonce.
#[cfg(target_os = "linux")]
fn verify_adopted(adopted: &AdoptedServer) -> bool {
    process_alive(adopted.pid)
        && proc_uid(adopted.pid) == Some(nix::unistd::getuid().as_raw())
        && proc_exe(adopted.pid).as_deref() == Some(adopted.exe.as_path())
        && proc_start_time(adopted.pid) == Some(adopted.start_time)
        && has_launch_nonce(adopted.pid, &adopted.nonce)
}

/// Opens a pidfd for `pid`; on failure the error is returned and no numeric signal is attempted.
#[cfg(target_os = "linux")]
fn pidfd_open(pid: u32) -> std::io::Result<OwnedFd> {
    let fd = unsafe { nix::libc::syscall(nix::libc::SYS_pidfd_open, pid as nix::libc::pid_t, 0) };
    if fd < 0 {
        Err(std::io::Error::last_os_error())
    } else {
        Ok(unsafe { OwnedFd::from_raw_fd(fd as i32) })
    }
}

#[cfg(target_os = "linux")]
fn pidfd_signal(fd: &OwnedFd, signal: i32) -> std::io::Result<()> {
    let result = unsafe {
        nix::libc::syscall(
            nix::libc::SYS_pidfd_send_signal,
            fd.as_raw_fd(),
            signal,
            std::ptr::null::<nix::libc::siginfo_t>(),
            0,
        )
    };
    if result < 0 {
        Err(std::io::Error::last_os_error())
    } else {
        Ok(())
    }
}

/// Waits for the process behind `fd` to exit; `true` when it did.
#[cfg(target_os = "linux")]
fn wait_pidfd(fd: &OwnedFd, timeout_ms: i32) -> bool {
    let mut poll = nix::libc::pollfd {
        fd: fd.as_raw_fd(),
        events: nix::libc::POLLIN,
        revents: 0,
    };
    unsafe { nix::libc::poll(&mut poll, 1, timeout_ms) > 0 }
}

/// Opens the pidfd **first**, then verifies the adopted identity while the descriptor pins the
/// process, then sends SIGTERM through that same descriptor. This closes the verify→signal race:
/// the signal can only reach the exact process the checks applied to. `Ok(None)` means it already
/// exited; an error means it must be stopped manually (for example because the kernel or sandbox
/// has no pidfd support).
#[cfg(target_os = "linux")]
fn adopted_stop_start(adopted: &AdoptedServer) -> Result<Option<OwnedFd>, String> {
    use nix::sys::signal::Signal;
    let fd = match pidfd_open(adopted.pid) {
        Ok(fd) => fd,
        Err(error) if error.raw_os_error() == Some(nix::libc::ESRCH) => return Ok(None),
        Err(error) => {
            return Err(format!(
                "cannot open a pidfd for the adopted server ({error}); stop it manually"
            ))
        }
    };
    if !verify_adopted(adopted) {
        return if process_alive(adopted.pid) {
            Err("the adopted server no longer matches its pid file; stop it manually".into())
        } else {
            Ok(None)
        };
    }
    match pidfd_signal(&fd, Signal::SIGTERM as i32) {
        Ok(()) => Ok(Some(fd)),
        Err(error) if error.raw_os_error() == Some(nix::libc::ESRCH) => Ok(None),
        Err(error) => Err(format!(
            "cannot signal the adopted server through its pidfd ({error}); stop it manually"
        )),
    }
}

/// Finishes the stop started by `adopted_stop_start`: waits 3 s, then sends SIGKILL through the
/// same pidfd. Only pidfd signals are used, never `kill(pid)` or `killpg`.
#[cfg(target_os = "linux")]
fn finish_adopted(adopted: &AdoptedServer, fd: OwnedFd) -> Result<(), String> {
    use nix::sys::signal::Signal;
    if wait_pidfd(&fd, 3_000) {
        return Ok(());
    }
    if !verify_adopted(adopted) {
        return Ok(());
    }
    match pidfd_signal(&fd, Signal::SIGKILL as i32) {
        Ok(()) => {}
        Err(error) if error.raw_os_error() == Some(nix::libc::ESRCH) => return Ok(()),
        Err(error) => return Err(format!("pidfd SIGKILL: {error}")),
    }
    let _ = wait_pidfd(&fd, 1_000);
    Ok(())
}

fn now_label() -> String {
    let secs = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    format!("unix {secs}")
}

/// Last `n` lines of the server log. Only the final 64 KiB is read, so a long-running server log
/// costs the same as a short one.
pub fn read_log_tail(path: &Path, n: usize) -> String {
    const TAIL: u64 = 64 * 1024;
    let Ok(mut file) = std::fs::File::open(path) else {
        return String::new();
    };
    let len = file.metadata().map(|meta| meta.len()).unwrap_or(0);
    let start = len.saturating_sub(TAIL);
    if file.seek(SeekFrom::Start(start)).is_err() {
        return String::new();
    }
    let mut bytes = Vec::new();
    if file.read_to_end(&mut bytes).is_err() {
        return String::new();
    }
    let text = String::from_utf8_lossy(&bytes);
    let mut lines: Vec<&str> = text.lines().collect();
    // When the read starts mid-file the first line may be cut in half.
    if start > 0 && !lines.is_empty() {
        lines.remove(0);
    }
    if lines.len() > n {
        lines = lines.split_off(lines.len() - n);
    }
    lines.join("\n")
}

/// A host that answered the LAN discovery query.
#[derive(Debug, Clone, Default, PartialEq, Eq, Deserialize, Serialize)]
#[serde(default)]
pub struct DiscoveredHost {
    pub name: String,
    pub addr: String,
    pub tcp: u16,
    pub udp: u16,
    pub players: u64,
    pub rooms: u64,
    pub protocol: u64,
    pub password: bool,
    /// The host's launcher-registered lobby code, sent only to LOCAL discovery requesters.
    /// Omitted by servers without a launcher code; the launcher never logs or displays it
    /// unmasked.
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub room_code: Option<String>,
    /// Set by the launcher's view only: the user's selected host stopped answering. Never sent
    /// by a server and never persisted.
    #[serde(skip)]
    pub stale: bool,
}

impl DiscoveredHost {
    pub fn server(&self) -> String {
        format!("{}:{}", self.addr, self.tcp)
    }
}

/// Private, loopback and CGNAT (100.64/10) addresses, the ranges the server answers.
fn lan_source(ip: Ipv4Addr) -> bool {
    let octets = ip.octets();
    ip.is_private() || ip.is_loopback() || (octets[0] == 100 && (64..=127).contains(&octets[1]))
}

/// Validates a discovery line and its source. Only private/CGNAT/loopback sources are accepted,
/// and the advertised address must be the reply's own source address. The server builds the
/// advertised address with the same route lookup the kernel uses for the reply, so a multi-homed
/// host still advertises the interface it answers from; a different address means a forged or
/// redirected reply, not another interface.
fn accept_host(mut host: DiscoveredHost, source: SocketAddr) -> Option<DiscoveredHost> {
    if host.protocol != 1
        || host.tcp == 0
        || host.name.len() > 64
        || host.addr.len() > 64
        || host.name.chars().any(char::is_control)
    {
        return None;
    }
    let ip: Ipv4Addr = host.addr.parse().ok()?;
    if !lan_source(ip) {
        return None;
    }
    let source_ip = match source.ip() {
        IpAddr::V4(ip) => ip,
        IpAddr::V6(_) => return None,
    };
    if !lan_source(source_ip) || ip != source_ip {
        return None;
    }
    // A present but malformed code must reject the host, not silently join its public lobby.
    if let Some(raw) = host.room_code.as_deref() {
        if raw.trim().is_empty() {
            host.room_code = None;
        } else {
            let code = crate::core::room_code::normalize(raw)?;
            if !crate::core::room_code::is_strong(&code) {
                return None;
            }
            host.room_code = Some(code);
        }
    }
    Some(host)
}

/// Whether a manual Join to `host:port` needs the room code. Only a host that is not local by
/// address range does: private and loopback IPv4, link-local, CGNAT (100.64/10), IPv6
/// loopback/ULA/link-local (including Tailscale's `fd7a:115c:a1e0::/48`) and
/// `localhost`/`.local` are left to the server's route/VPN classifier. Hostnames, public
/// addresses and anything else need the code.
///
/// The launcher deliberately does not reject CGNAT/VPN peers without a code: the server classifies
/// a source as Local only when a VPN route matches it, so it either accepts the sign-in or refuses
/// it as an internet client. Keeping the decision there avoids blocking a working VPN path.
pub fn join_code_required(value: &str) -> bool {
    !is_local_address(value)
}

fn is_local_address(value: &str) -> bool {
    let value = value.trim();
    if value.is_empty() {
        return false;
    }
    let host = if let Some(rest) = value.strip_prefix('[') {
        rest.split_once(']').map_or(rest, |(host, _)| host)
    } else {
        value.rsplit_once(':').map_or(value, |(host, _)| host)
    };
    let host = host.trim();
    if host.eq_ignore_ascii_case("localhost") || host.to_ascii_lowercase().ends_with(".local") {
        return true;
    }
    if let Ok(ip) = host.parse::<Ipv4Addr>() {
        let octets = ip.octets();
        return ip.is_private()
            || ip.is_loopback()
            || ip.is_link_local()
            || (octets[0] == 100 && (64..=127).contains(&octets[1]));
    }
    if let Ok(ip) = host.parse::<std::net::Ipv6Addr>() {
        let first = ip.segments()[0];
        return ip.is_loopback() || (first & 0xfe00) == 0xfc00 || (first & 0xffc0) == 0xfe80;
    }
    false
}

/// How long a manual "Find hosts" listens for replies after its last explicit query.
const MANUAL_DISCOVERY_WINDOW: Duration = Duration::from_secs(30);
/// Re-query interval for an active discovery session. The server answers at most one query per
/// source every 2 s (`kDiscoveryPerSourceUsec`), so 4 s is safely above it.
const DISCOVERY_QUERY_INTERVAL: Duration = Duration::from_secs(4);
/// Never send two queries closer than this, even when an explicit Find races the periodic one.
const DISCOVERY_MIN_QUERY_GAP: Duration = Duration::from_secs(2);
/// How long a discovered host stays in the list after its last query reply. At 4 s between
/// queries this survives two missed replies.
const DISCOVERY_EXPIRY: Duration = Duration::from_secs(15);
/// The most hosts kept, as the server's own discovery answer cap.
const DISCOVERY_MAX_HOSTS: usize = 32;

/// One listening session. Automatic discovery keeps one for as long as the setting is on;
/// a manual "Find hosts" with the setting off opens one for a bounded window and closes it.
struct DiscoverySession {
    socket: Arc<UdpSocket>,
    stop: Arc<AtomicBool>,
    manual_until: Option<Instant>,
    /// Last query sent, shared with the receive thread so the periodic re-query never lands
    /// inside the server's per-source 2 s window; an explicit Find updates it too.
    last_query: Arc<Mutex<Instant>>,
}

impl Drop for DiscoverySession {
    fn drop(&mut self) {
        // The thread has a 250 ms receive timeout; it exits on its own without blocking the UI.
        self.stop.store(true, Ordering::Relaxed);
    }
}

/// Background LAN discovery. It only listens on an ephemeral port, so it hears the unicast
/// replies to its own queries, not the server's `--announce` broadcasts on the discovery port.
/// Queries are explicit (`query_now`): once at startup, once at an explicit PLAY with an empty
/// list, and on "Find hosts". A healthy local server causes no broadcast. The session is closed
/// when automatic discovery is turned off.
pub struct Discovery {
    hosts: Arc<Mutex<HashMap<(String, u16), (DiscoveredHost, Instant)>>>,
    port: Arc<AtomicU16>,
    session: Mutex<Option<DiscoverySession>>,
    auto: AtomicBool,
    /// The Join page is visible. A manual session stays open and keeps refreshing while true.
    watching: Arc<AtomicBool>,
    /// Periodic queries are allowed (no healthy local server, or the Join page is visible).
    query_allowed: Arc<AtomicBool>,
    /// An explicit Find hosts is inside its manual window, even when a local server is healthy.
    manual: Arc<AtomicBool>,
}

impl Discovery {
    pub fn start(port: u16) -> Self {
        Self {
            hosts: Arc::new(Mutex::new(HashMap::new())),
            port: Arc::new(AtomicU16::new(port)),
            session: Mutex::new(None),
            auto: AtomicBool::new(false),
            watching: Arc::new(AtomicBool::new(false)),
            query_allowed: Arc::new(AtomicBool::new(true)),
            manual: Arc::new(AtomicBool::new(false)),
        }
    }

    pub fn set_port(&self, port: u16) {
        self.port.store(port, Ordering::Relaxed);
    }

    /// Automatic discovery on opens the reply listener; off closes it, so no socket stays
    /// open (manual Find hosts opens its own bounded session).
    pub fn set_auto(&self, enabled: bool) {
        if self.auto.swap(enabled, Ordering::Relaxed) == enabled {
            return;
        }
        if enabled {
            self.ensure_session(None);
        } else {
            self.stop_session();
        }
    }

    fn ensure_session(&self, manual_until: Option<Instant>) {
        let Ok(mut guard) = self.session.lock() else {
            return;
        };
        if let Some(session) = guard.as_mut() {
            if manual_until.is_some() {
                session.manual_until = manual_until;
            }
            return;
        }
        if let Some(session) = self.spawn_session(manual_until) {
            guard.replace(session);
        }
    }

    fn spawn_session(&self, manual_until: Option<Instant>) -> Option<DiscoverySession> {
        let stop = Arc::new(AtomicBool::new(false));
        let socket = UdpSocket::bind("0.0.0.0:0").ok()?;
        let socket = Arc::new(socket);
        let _ = socket.set_broadcast(true);
        let _ = socket.set_read_timeout(Some(Duration::from_millis(250)));
        let h = Arc::clone(&self.hosts);
        let s = Arc::clone(&stop);
        let shared = Arc::clone(&socket);
        let port = Arc::clone(&self.port);
        let allowed = Arc::clone(&self.query_allowed);
        let watching = Arc::clone(&self.watching);
        let manual = Arc::clone(&self.manual);
        let last_query = Arc::new(Mutex::new(
            Instant::now()
                .checked_sub(DISCOVERY_MIN_QUERY_GAP)
                .unwrap_or_else(Instant::now),
        ));
        let lq = Arc::clone(&last_query);
        std::thread::Builder::new()
            .name("sanctuary-discovery".into())
            .spawn(move || {
                let mut next_query = Instant::now() + DISCOVERY_QUERY_INTERVAL;
                while !s.load(Ordering::Relaxed) {
                    let now = Instant::now();
                    if now >= next_query {
                        if allowed.load(Ordering::Relaxed)
                            || watching.load(Ordering::Relaxed)
                            || manual.load(Ordering::Relaxed)
                        {
                            send_query_throttled(&shared, port.load(Ordering::Relaxed), &lq);
                        }
                        next_query = now + DISCOVERY_QUERY_INTERVAL;
                    }
                    let mut buf = [0u8; 2048];
                    if let Ok((n, from)) = shared.recv_from(&mut buf) {
                        let text = String::from_utf8_lossy(&buf[..n]);
                        let Some(json) = text.trim().strip_prefix("GVNET1 ") else {
                            continue;
                        };
                        let Ok(host) = serde_json::from_str::<DiscoveredHost>(json) else {
                            continue;
                        };
                        let Some(host) = accept_host(host, from) else {
                            continue;
                        };
                        if let Ok(mut list) = h.lock() {
                            list.retain(|_, (_, seen)| seen.elapsed() < DISCOVERY_EXPIRY);
                            list.insert((host.addr.clone(), host.tcp), (host, Instant::now()));
                            while list.len() > DISCOVERY_MAX_HOSTS {
                                let oldest = list
                                    .iter()
                                    .min_by_key(|(_, (_, seen))| *seen)
                                    .map(|(key, _)| key.clone());
                                if let Some(key) = oldest {
                                    list.remove(&key);
                                } else {
                                    break;
                                }
                            }
                        }
                    }
                }
            })
            .ok();
        Some(DiscoverySession {
            socket,
            stop,
            manual_until,
            last_query,
        })
    }

    fn stop_session(&self) {
        self.manual.store(false, Ordering::Relaxed);
        if let Ok(mut guard) = self.session.lock() {
            guard.take();
        }
    }

    /// Stops a manual session when its bounded listening window ends. Automatic sessions and a
    /// session kept alive by the visible Join page stay.
    pub fn tick(&self, now: Instant) {
        let auto = self.auto.load(Ordering::Relaxed);
        let watching = self.watching.load(Ordering::Relaxed);
        let mut manual_ended = false;
        let expired = self.session.lock().ok().is_some_and(|guard| {
            guard.as_ref().is_some_and(|session| {
                let ended = session.manual_until.is_some_and(|until| now >= until);
                manual_ended = ended;
                !auto && !watching && ended
            })
        });
        if manual_ended {
            self.manual.store(false, Ordering::Relaxed);
        }
        if expired {
            self.stop_session();
        }
    }

    /// Whether the periodic thread may query. A healthy local server suppresses automatic
    /// queries; the visible Join page overrides that, and an explicit/manual session is always
    /// allowed (the launcher only opens one because the user asked).
    pub fn set_query_allowed(&self, allowed: bool) {
        self.query_allowed.store(allowed, Ordering::Relaxed);
    }

    /// The Join page is visible: keep an already active manual session refreshing. With automatic
    /// discovery on the session is permanent anyway; this never starts discovery on its own.
    pub fn set_watching(&self, enabled: bool) {
        let was = self.watching.swap(enabled, Ordering::Relaxed);
        if enabled
            && !was
            && (self.has_session() || self.auto.load(Ordering::Relaxed) || !self.hosts().is_empty())
        {
            self.query_now();
        } else if !enabled && !self.auto.load(Ordering::Relaxed) {
            self.stop_session();
        }
    }

    pub fn hosts(&self) -> Vec<DiscoveredHost> {
        let Ok(mut list) = self.hosts.lock() else {
            return Vec::new();
        };
        list.retain(|_, (_, seen)| seen.elapsed() < DISCOVERY_EXPIRY);
        let mut hosts: Vec<_> = list.values().map(|(host, _)| host.clone()).collect();
        hosts.sort_by(|a, b| a.name.cmp(&b.name).then(a.addr.cmp(&b.addr)));
        hosts
    }

    /// Sends one query (automatic startup sweep or explicit "Find hosts"). With automatic
    /// discovery off, this opens a bounded listening session for the replies.
    pub fn query_now(&self) {
        let manual_until = if self.auto.load(Ordering::Relaxed) {
            None
        } else {
            Some(Instant::now() + MANUAL_DISCOVERY_WINDOW)
        };
        self.ensure_session(manual_until);
        self.send_current();
    }

    /// An explicit Find hosts: send now and keep refreshing for the manual window even when a
    /// healthy local server suppresses automatic queries.
    pub fn find_now(&self) {
        self.manual.store(true, Ordering::Relaxed);
        self.ensure_session(Some(Instant::now() + MANUAL_DISCOVERY_WINDOW));
        self.send_current();
    }

    fn send_current(&self) {
        if let Ok(guard) = self.session.lock() {
            if let Some(session) = guard.as_ref() {
                // An explicit Find/PLAY is a user action, not a periodic re-query; send it even
                // if the server may drop it inside its 2 s window. The periodic thread still
                // honours the window through `last_query`.
                send_query(&session.socket, self.port.load(Ordering::Relaxed));
                if let Ok(mut last) = session.last_query.lock() {
                    *last = Instant::now();
                }
            }
        }
    }

    fn has_session(&self) -> bool {
        self.session
            .lock()
            .map(|guard| guard.is_some())
            .unwrap_or(false)
    }
}

/// Sends a periodic query unless the last one is inside the server's per-source rate window. An
/// explicit Find sends immediately but still updates the timestamp, so the next periodic query is
/// measured from it.
fn send_query_throttled(socket: &UdpSocket, port: u16, last: &Mutex<Instant>) -> bool {
    let now = Instant::now();
    let Ok(mut last) = last.lock() else {
        return false;
    };
    if now.saturating_duration_since(*last) < DISCOVERY_MIN_QUERY_GAP {
        return false;
    }
    *last = now;
    drop(last);
    send_query(socket, port);
    true
}

fn send_query(socket: &UdpSocket, port: u16) {
    for target in [
        SocketAddr::from(([255, 255, 255, 255], port)),
        SocketAddr::from(([127, 0, 0, 1], port)),
    ] {
        let _ = socket.send_to(b"GVNET1 ?", target);
    }
}

impl Drop for Discovery {
    fn drop(&mut self) {
        self.set_auto(false);
        self.stop_session();
    }
}

/// The IPv4 addresses to show as "your address": the route address and loopback.
pub fn local_ipv4() -> Vec<String> {
    let mut out = Vec::new();
    if let Ok(socket) = UdpSocket::bind("0.0.0.0:0") {
        let _ = socket.connect("1.1.1.1:80");
        if let Ok(addr) = socket.local_addr() {
            if let IpAddr::V4(ip) = addr.ip() {
                if !ip.is_unspecified() && !ip.is_loopback() && !ip.is_link_local() {
                    out.push(ip.to_string());
                }
            }
        }
    }
    out.push("127.0.0.1".into());
    out
}

/// How long the launcher keeps listening for discovery replies after its one startup query.
const STARTUP_SEARCH_WINDOW: Duration = Duration::from_millis(1500);
/// The local probe runs every 1.5 s; after this long with no result, it is treated as unknown.
const LOCAL_DETECT_TIMEOUT: Duration = Duration::from_secs(3);

/// The one-shot startup sweep. It waits for the first local probe, skips the query when a local
/// server is healthy, sends exactly one when it is absent, and ends after a bounded listen.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StartupDiscovery {
    Disabled,
    WaitingForLocal { since: Instant },
    Healthy,
    Searching { until: Instant },
    Done,
    Unknown,
}

/// What automatic discovery can offer PLAY from the current list.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum AutoHosts {
    None,
    One(DiscoveredHost),
    Choose(Vec<DiscoveredHost>),
}

/// Picks a host for PLAY without guessing. An explicit user choice wins while it is still
/// answering; otherwise a single open host is used, and several (or password-only) hosts ask.
/// A non-empty room code is never paired with an arbitrary discovered host.
pub fn select_auto_host(
    hosts: &[DiscoveredHost],
    choice: Option<&str>,
    room_code: &str,
) -> AutoHosts {
    // A room code is a deliberate lobby choice. Check it before the remembered host: a code
    // must never be paired with a discovered server, including one chosen earlier.
    if room_code_blocks_auto(room_code) {
        return AutoHosts::None;
    }
    let eligible: Vec<DiscoveredHost> = hosts
        .iter()
        .filter(|host| !host.password)
        .cloned()
        .collect();
    if let Some(choice) = choice {
        if let Some(host) = eligible.iter().find(|host| host.server() == choice) {
            return AutoHosts::One(host.clone());
        }
    }
    if hosts.is_empty() || eligible.is_empty() {
        return AutoHosts::None;
    }
    if eligible.len() == 1 && hosts.len() == 1 {
        return AutoHosts::One(eligible.into_iter().next().unwrap_or_default());
    }
    AutoHosts::Choose(hosts.to_vec())
}

/// Any non-empty room code keeps PLAY on its intended server. A valid code becomes
/// `EXMBO_SHADNET_TOKEN`, so a discovered host must never receive one by accident.
pub fn room_code_blocks_auto(room_code: &str) -> bool {
    !room_code.trim().is_empty()
}

/// The launcher's live view of the server: the child process, the prober and LAN discovery.
pub struct ServerState {
    /// The launcher's paths, kept so the Host card can load its own codes file without view I/O.
    paths: Paths,
    pub process: ServerProcess,
    /// The configured server endpoint of the current online mode (status/UI).
    pub probe: ProbeWorker,
    /// Loopback at the configured server port, whatever the online mode: the startup sweep and
    /// PLAY use it to decide whether a local matching server is actually running.
    pub local_probe: ProbeWorker,
    pub discovery: Discovery,
    pub startup: StartupDiscovery,
    /// The discovered server PLAY will use, if one was selected. Ephemeral: never saved.
    pub auto_join: Option<DiscoveredHost>,
    /// The Join-mode host the player picked on Home. Its advertised code stays in memory.
    pub join_choice: Option<DiscoveredHost>,
    /// The host key the player chose in the PLAY chooser; not persisted.
    pub auto_choice: Option<String>,
    /// PLAY is waiting for the bounded startup sweep before deciding its local fallback.
    pub discovery_wait: Option<Instant>,
    /// PLAY is waiting for the configured endpoint's probe to answer before warning about a
    /// remote server. Cleared when the endpoint/mode changes.
    pub probe_wait: Option<Instant>,
    /// The Host mode code, loaded from the 0600 codes file and never persisted in settings.
    pub host_code: Option<crate::core::room_code::RoomCode>,
    /// Why the Host card has no code (the path/ACL error, never a code).
    pub host_code_error: Option<String>,
    /// Whether the Host card currently shows the code instead of the mask.
    pub host_code_revealed: bool,
    pub log_tail: String,
    pub log_read: Instant,
    pub join_input: String,
    /// The Join page's complete room code is shown instead of its mask while this is true.
    pub room_code_focused: bool,
    /// PLAY is waiting for the server to come up (local/host).
    pub play_wait: Option<Instant>,
    /// A Restart stopped the server and will start it again after this instant.
    pub restart_at: Option<Instant>,
}

impl ServerState {
    pub fn new(paths: &Paths, store: &Store) -> Self {
        let log_path = paths.data_dir.join("out").join("gvnet-server.log");
        let config = probe_config(store, "", None);
        let discovery_port = setting_port(store, "server_discovery_port", 31337);
        let mut process = ServerProcess::new(log_path);
        if let Some(program) = bundled_program(paths) {
            process.adopt(&program);
        }
        let auto = store.flag("server_auto_discovery");
        let discovery = Discovery::start(discovery_port);
        discovery.set_auto(auto);
        let local_probe = ProbeWorker::new(local_probe_config(store));
        local_probe.set_paused(!auto);
        let mut state = Self {
            paths: paths.clone(),
            process,
            probe: ProbeWorker::new(config),
            local_probe,
            discovery,
            startup: if auto {
                StartupDiscovery::WaitingForLocal {
                    since: Instant::now(),
                }
            } else {
                StartupDiscovery::Disabled
            },
            auto_join: None,
            join_choice: None,
            auto_choice: None,
            discovery_wait: None,
            probe_wait: None,
            host_code: None,
            host_code_error: None,
            host_code_revealed: false,
            log_tail: String::new(),
            log_read: Instant::now(),
            join_input: saved_join_input(store),
            room_code_focused: false,
            play_wait: None,
            restart_at: None,
        };
        state.refresh_host_code(store);
        state
    }

    /// Loads the Host mode code from the launcher's codes file (or clears the card in another
    /// mode). The code stays in memory; it is never written to `settings.json` or a log.
    pub fn refresh_host_code(&mut self, store: &Store) {
        if store.text("online_mode") != "host" {
            self.host_code = None;
            self.host_code_error = None;
            self.host_code_revealed = false;
            return;
        }
        match crate::core::room_code::ensure_host_code(&self.paths) {
            Ok(code) => {
                self.host_code = Some(code);
                self.host_code_error = None;
            }
            Err(error) => {
                self.host_code = None;
                self.host_code_error = Some(error);
            }
        }
    }

    /// The settings that decide what to probe and what is running (called on every tick;
    /// cheap; network work stays in the worker).
    pub fn sync(&mut self, store: &Store) {
        self.sync_at(store, Instant::now());
    }

    /// `sync` at the tick's clock: the startup sweep's windows are driven by the same time the
    /// UI uses, so tests and the window agree.
    pub fn sync_at(&mut self, store: &Store, now: Instant) {
        self.sync_with_game(store, now, false);
    }

    /// `sync_at` with the launcher's live-game state folded into the one stop-on-drop
    /// decision. The UI calls this every tick: asking for `true` and then `false` in the same
    /// tick would arm and disarm the Windows job twice per tick during a live game (R2 pass 2,
    /// Low 1). One call per tick also removes the brief armed window in which a launcher crash
    /// could kill a server the live game should keep.
    pub fn sync_with_game(&mut self, store: &Store, now: Instant, game_live: bool) {
        self.process.poll();
        self.process.set_stop_on_drop(
            self.process.started_by_us && !store.flag("server_keep_running") && !game_live,
        );
        if self.probe.set_config(probe_config(
            store,
            self.process.launch_token(),
            self.auto_join.as_ref().map(|host| host.server()).as_deref(),
        )) {
            // A pending remote-reachability check belongs to the old endpoint/mode.
            self.probe_wait = None;
        }
        if store.text("online_mode") == "host" {
            if self.host_code.is_none() && self.host_code_error.is_none() {
                self.refresh_host_code(store);
            }
        } else if self.host_code.is_some()
            || self.host_code_error.is_some()
            || self.host_code_revealed
        {
            self.refresh_host_code(store);
        }
        // A Join selection is for this session only. It survives only while the typed address and
        // room code still describe the selected discovered host; a typed code always wins.
        let mode = store.text("online_mode");
        if mode != "join" {
            self.join_choice = None;
        } else if let Some(choice) = self.join_choice.as_ref() {
            let typed = store.text("online_server");
            let typed = typed.trim();
            if (!typed.is_empty() && typed != choice.server())
                || !store.text("room_code").trim().is_empty()
            {
                self.join_choice = None;
            }
        }
        let auto = store.flag("server_auto_discovery");
        // A room code makes the intended server explicit. Forget any earlier discovered choice
        // before it can be reused, so the code is never forwarded to that host.
        if room_code_blocks_auto(&store.text("room_code")) {
            self.auto_choice = None;
            self.auto_join = None;
        }
        // The local endpoint is only watched while automatic discovery can use it; off means no
        // extra connections from the launcher.
        self.local_probe.set_paused(!auto);
        self.local_probe.set_config(local_probe_config(store));
        self.discovery
            .set_port(setting_port(store, "server_discovery_port", 31337));
        self.discovery.set_auto(auto);
        if !auto {
            self.startup = StartupDiscovery::Disabled;
            if mode != "join" {
                self.auto_join = None;
                self.auto_choice = None;
            }
            self.discovery_wait = None;
        } else {
            match self.startup {
                StartupDiscovery::Disabled => {
                    self.startup = StartupDiscovery::WaitingForLocal { since: now };
                }
                StartupDiscovery::WaitingForLocal { since } => {
                    let local = self.local_probe.snapshot();
                    if local.checks.is_empty() {
                        if now.saturating_duration_since(since) >= LOCAL_DETECT_TIMEOUT {
                            self.startup = StartupDiscovery::Unknown;
                        }
                    } else if local.tcp_ok {
                        self.startup = StartupDiscovery::Healthy;
                    } else {
                        self.discovery.query_now();
                        self.startup = StartupDiscovery::Searching {
                            until: now + STARTUP_SEARCH_WINDOW,
                        };
                    }
                }
                StartupDiscovery::Searching { until } => {
                    if self.local_probe.snapshot().tcp_ok {
                        self.startup = StartupDiscovery::Healthy;
                    } else if now >= until {
                        self.startup = StartupDiscovery::Done;
                    }
                }
                StartupDiscovery::Healthy | StartupDiscovery::Done | StartupDiscovery::Unknown => {}
            }
        }
        // A healthy local server suppresses automatic broadcasts; a manual Find or the visible
        // Join page is still allowed to query.
        let auto = store.flag("server_auto_discovery");
        self.discovery
            .set_query_allowed(!auto || !self.local_healthy());
        self.discovery.tick(now);
        // The log view is a courtesy, not a live trace: read the last 64 KiB every few seconds
        // (and on the page's Refresh button), never on every UI tick.
        if self.log_read.elapsed() >= Duration::from_secs(3) {
            self.log_tail = read_log_tail(&self.process.log_path, 200);
            self.log_read = Instant::now();
        }
    }

    /// The loopback snapshot at the configured server port.
    pub fn local_snapshot(&self) -> ProbeSnapshot {
        self.local_probe.snapshot()
    }

    /// A local matching server is running at the configured endpoint.
    pub fn local_healthy(&self) -> bool {
        self.local_probe.snapshot().tcp_ok
    }

    /// Local mode's supervised server is up. The main probe watches `127.0.0.1:<server_port>` in
    /// Local mode, so its ready snapshot is authoritative even when the separate local probe has
    /// not refreshed since the server started. Only use this for Local mode.
    pub fn local_ready(&self) -> bool {
        self.probe.snapshot().ready || self.local_healthy()
    }

    /// The hosts the UI and PLAY may show: live replies plus the selected host, kept as stale
    /// instead of vanishing when it stops answering.
    pub fn discovered_hosts(&self) -> Vec<DiscoveredHost> {
        let mut hosts = self.discovery.hosts();
        if let Some(selected) = self.auto_join.as_ref() {
            if !hosts.iter().any(|host| host.server() == selected.server()) {
                let mut stale = selected.clone();
                stale.stale = true;
                hosts.push(stale);
                hosts.sort_by(|a, b| a.name.cmp(&b.name).then(a.addr.cmp(&b.addr)));
            }
        }
        hosts
    }

    /// The local probe has an answer and no server is there.
    pub fn local_absent(&self) -> bool {
        let local = self.local_probe.snapshot();
        !local.checks.is_empty() && !local.tcp_ok
    }

    /// One bounded query for an explicit PLAY when the startup reply has expired and the list is
    /// empty. The tick drives the wait; this is never called from a tick itself.
    pub fn begin_play_scan(&mut self, now: Instant) {
        self.discovery.query_now();
        self.startup = StartupDiscovery::Searching {
            until: now + STARTUP_SEARCH_WINDOW,
        };
        self.discovery_wait = Some(now);
    }

    /// Whether PLAY should wait for the bounded startup sweep before falling back to a local
    /// server. The state machine's own windows bound this, so it cannot hang.
    pub fn should_wait_for_discovery(&self, now: Instant) -> bool {
        match self.startup {
            StartupDiscovery::WaitingForLocal { since } => {
                self.local_snapshot().checks.is_empty()
                    && now.saturating_duration_since(since) < LOCAL_DETECT_TIMEOUT
            }
            StartupDiscovery::Searching { until } => now < until,
            _ => false,
        }
    }
}

/// The Home invite field restored from saved Join settings. A saved compact invite (a short room
/// code plus a public IPv4 on the default port) is rebuilt exactly; other Join targets fall back
/// to a room code or address code the Home action can apply to the same saved server.
fn saved_join_input(store: &Store) -> String {
    if store.text("online_mode") != "join" {
        return String::new();
    }
    let code = normalize_code(&store.text("room_code")).unwrap_or_default();
    let server = store.text("online_server");
    let server = server.trim();
    if !code.is_empty() {
        if !server.is_empty() {
            let (host, port) = split_host_port(server, INVITE_DEFAULT_PORT);
            if port == INVITE_DEFAULT_PORT {
                if let Ok(invite) = encode_invite_code(&code, &host) {
                    return invite;
                }
            }
        }
        return format_code(&code);
    }
    if server.is_empty() {
        return String::new();
    }
    let (host, port) = split_host_port(server, INVITE_DEFAULT_PORT);
    encode_address(&host, port).unwrap_or_default()
}

/// A typed endpoint as `(host, port)` with IPv6 literals parsed and host names lower-cased.
/// Comparing these keys keeps `[::1]:46633` equal to the probe's unbracketed `::1:46633`.
pub(crate) fn endpoint_key(value: &str) -> Option<(String, u16)> {
    let value = value.trim();
    if value.is_empty() {
        return None;
    }
    let (host, port) = split_host_port(value, 31333);
    let host = host.trim();
    let host = match host.parse::<std::net::IpAddr>() {
        Ok(ip) => ip.to_string(),
        Err(_) => host.to_ascii_lowercase(),
    };
    Some((host, port))
}

/// Splits `host:port`, `[v6]:port` or a bare host (default port 31333).
fn split_host_port(value: &str, default_port: u16) -> (String, u16) {
    let value = value.trim();
    if value.is_empty() {
        return ("127.0.0.1".into(), default_port);
    }
    if let Some(rest) = value.strip_prefix('[') {
        if let Some((host, rest)) = rest.split_once(']') {
            let port = rest
                .strip_prefix(':')
                .and_then(|p| p.parse().ok())
                .unwrap_or(default_port);
            return (host.to_string(), port);
        }
    }
    match value.rsplit_once(':') {
        Some((host, port)) if !port.is_empty() && port.bytes().all(|c| c.is_ascii_digit()) => {
            (host.to_string(), port.parse().unwrap_or(default_port))
        }
        _ => (value.to_string(), default_port),
    }
}

fn setting_port(store: &Store, key: &str, default: u16) -> u16 {
    store.text(key).trim().parse().unwrap_or(default)
}

/// The local endpoint only: loopback at the configured TCP port, no status token and no UDP
/// probe. It answers "is a matching server running on this machine?" regardless of online mode.
fn local_probe_config(store: &Store) -> ProbeConfig {
    let port = setting_port(store, "server_port", 31333);
    ProbeConfig {
        host: "127.0.0.1".into(),
        tcp_port: port,
        status_port: 0,
        status_token: String::new(),
        udp_port: port.saturating_add(1),
        require_status: false,
        probe_udp: false,
    }
}

/// What the probe should watch for the current online mode. Only local/host (loopback) carry the
/// status token; a remote Join/Room-code/shadNet host never receives it. `auto_join` is the LAN
/// host PLAY selected for an empty Join address; it is used for this run only.
pub fn probe_config(store: &Store, launch_token: &str, auto_join: Option<&str>) -> ProbeConfig {
    let server_port = setting_port(store, "server_port", 31333);
    let status_port = setting_port(store, "server_status_port", 31336);
    let mode = store.text("online_mode");
    match mode.as_str() {
        "local" | "host" => ProbeConfig {
            host: "127.0.0.1".into(),
            tcp_port: server_port,
            status_port,
            status_token: if launch_token.is_empty() {
                clean_token(&store.text("server_status_token"))
            } else {
                launch_token.to_string()
            },
            udp_port: server_port.saturating_add(1),
            require_status: true,
            probe_udp: true,
        },
        "join" => {
            let address = auto_join
                .filter(|address| !address.trim().is_empty())
                .map(str::to_string)
                .unwrap_or_else(|| store.text("online_server"));
            let (host, port) = split_host_port(&address, 31333);
            ProbeConfig {
                host,
                tcp_port: port,
                status_port,
                status_token: String::new(),
                udp_port: port.saturating_add(1),
                require_status: false,
                probe_udp: true,
            }
        }
        "code" => {
            let (host, port) = split_host_port(&store.text("web_server"), 31333);
            ProbeConfig {
                host,
                tcp_port: port,
                status_port,
                status_token: String::new(),
                udp_port: port.saturating_add(1),
                require_status: false,
                probe_udp: true,
            }
        }
        "shadnet" => {
            let (host, port) = split_host_port(&store.text("shadnet_server"), 31313);
            ProbeConfig {
                host,
                tcp_port: port,
                status_port: 0,
                status_token: String::new(),
                udp_port: port.saturating_add(1),
                require_status: false,
                probe_udp: false,
            }
        }
        _ => ProbeConfig {
            host: "127.0.0.1".into(),
            tcp_port: server_port,
            status_port,
            status_token: String::new(),
            udp_port: server_port.saturating_add(1),
            require_status: false,
            probe_udp: false,
        },
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;
    use std::net::TcpListener;

    #[test]
    fn shutdown_request_is_a_post_with_the_launch_bearer() {
        let listener = TcpListener::bind(("127.0.0.1", 0)).expect("listener");
        let port = listener.local_addr().expect("addr").port();
        let worker = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().expect("accept");
            let mut buffer = [0u8; 2048];
            let n = stream.read(&mut buffer).expect("read");
            let request = String::from_utf8_lossy(&buffer[..n]).into_owned();
            stream
                .write_all(b"HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n")
                .expect("write");
            request
        });
        assert!(request_shutdown(port, "launch-token"));
        let request = worker.join().expect("worker");
        assert!(request.starts_with("POST /shutdown HTTP/1.1\r\n"), "{request}");
        assert!(request.contains(&format!("Host: 127.0.0.1:{port}\r\n")), "{request}");
        assert!(request.contains("Authorization: Bearer launch-token\r\n"), "{request}");
    }

    fn store_at(dir: &Path) -> Store {
        Store::load(&Paths::from_env(dir, &|_| None)).0
    }

    #[test]
    fn host_normalization_keeps_loopback_local() {
        assert_eq!(normalize_host(""), "127.0.0.1");
        assert_eq!(normalize_host("0.0.0.0"), "127.0.0.1");
        assert_eq!(normalize_host("localhost"), "127.0.0.1");
        assert_eq!(normalize_host("192.168.1.5"), "192.168.1.5");
    }

    fn probe_snapshot(checks: Vec<Check>, ready: bool) -> ProbeSnapshot {
        ProbeSnapshot {
            checks,
            ready,
            ..Default::default()
        }
    }

    fn probe_check(label: &str, ok: bool, detail: &str) -> Check {
        Check {
            label: label.into(),
            ok: Some(ok),
            detail: detail.into(),
        }
    }

    #[test]
    fn a_transient_failure_keeps_the_up_row_and_the_error_text() {
        let mut hysteresis = Hysteresis::default();
        let up = probe_snapshot(vec![probe_check("TCP", true, "host:31333 reachable")], true);
        let mut first = probe_snapshot(
            vec![probe_check("TCP", false, "host:31333: timed out")],
            false,
        );
        hysteresis.settle(&up, &mut first);
        assert_eq!(first.checks[0].ok, Some(true));
        assert!(first.checks[0].detail.contains("reachable"));
        assert!(first.checks[0].detail.contains("timed out"));
        assert!(
            first.ready,
            "the page stays Reachable through the first miss"
        );
    }

    #[test]
    fn three_failures_show_down_and_one_success_shows_up_again() {
        let mut hysteresis = Hysteresis::default();
        let mut shown = probe_snapshot(vec![probe_check("TCP", true, "host reachable")], true);
        for n in 1..=2 {
            let mut next = probe_snapshot(
                vec![probe_check("TCP", false, &format!("attempt {n} timed out"))],
                false,
            );
            hysteresis.settle(&shown, &mut next);
            assert_eq!(next.checks[0].ok, Some(true), "failure {n} is held up");
            assert!(next.checks[0].detail.contains(&format!("attempt {n}")));
            assert!(next.ready, "readiness is held through failure {n}");
            shown = next;
        }
        let mut third = probe_snapshot(
            vec![probe_check("TCP", false, "attempt 3 timed out")],
            false,
        );
        hysteresis.settle(&shown, &mut third);
        assert_eq!(third.checks[0].ok, Some(false));
        assert!(third.checks[0].detail.contains("attempt 3"));
        assert!(!third.ready);

        let mut recovered =
            probe_snapshot(vec![probe_check("TCP", true, "host reachable again")], true);
        hysteresis.settle(&third, &mut recovered);
        assert_eq!(recovered.checks[0].ok, Some(true));
        assert!(recovered.ready);
    }

    #[test]
    fn one_success_resets_the_failure_streak() {
        let mut hysteresis = Hysteresis::default();
        let up = probe_snapshot(vec![probe_check("TCP", true, "reachable")], true);
        let fail =
            |n: u8| probe_snapshot(vec![probe_check("TCP", false, &format!("miss {n}"))], false);
        let mut first = fail(1);
        hysteresis.settle(&up, &mut first);
        let mut second = fail(2);
        hysteresis.settle(&first, &mut second);
        let mut back = probe_snapshot(vec![probe_check("TCP", true, "reachable")], true);
        hysteresis.settle(&second, &mut back);
        let mut third = fail(3);
        hysteresis.settle(&back, &mut third);
        let mut fourth = fail(4);
        hysteresis.settle(&third, &mut fourth);
        // Two misses after the success are not yet three in a row.
        assert_eq!(fourth.checks[0].ok, Some(true));
        assert!(fourth.ready);
        let mut fifth = fail(5);
        hysteresis.settle(&fourth, &mut fifth);
        assert_eq!(fifth.checks[0].ok, Some(false));
        assert!(!fifth.ready);
    }

    #[test]
    fn tcp_probe_finds_a_listener() {
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        assert!(tcp_probe("127.0.0.1", port).is_ok());
        // Port 0 is never a listener, so this exercises the failure path without racing another
        // test for the just-released ephemeral port.
        assert!(tcp_probe("127.0.0.1", 0).is_err());
        drop(listener);
    }

    #[test]
    fn saved_join_input_rebuilds_the_home_invite() {
        let dir = tempfile::tempdir().unwrap();
        let paths = Paths::from_env(dir.path(), &|_| None);
        let mut store = Store::load(&paths).0;
        let invite = encode_invite_code("0BCDEFGHJKMN", "93.184.216.34").unwrap();

        store.set("online_mode", json!("join"));
        store.set("room_code", json!("0BCDEFGHJKMN"));
        store.set("online_server", json!("93.184.216.34:31333"));
        assert_eq!(saved_join_input(&store), invite);

        // A custom port or a host name cannot fit in the compact code: the bare room code remains
        // usable against the saved server.
        store.set("online_server", json!("93.184.216.34:32000"));
        assert_eq!(saved_join_input(&store), "0BCD-EFGH-JKMN");
        store.set("online_server", json!("match.example:31333"));
        assert_eq!(saved_join_input(&store), "0BCD-EFGH-JKMN");

        // A saved address-only join restores its A- address code.
        store.set("room_code", json!(""));
        store.set("online_server", json!("93.184.216.34:31333"));
        assert_eq!(
            saved_join_input(&store),
            encode_address("93.184.216.34", 31333).unwrap()
        );

        // Other modes do not show a Home invite field value.
        store.set("online_mode", json!("host"));
        assert!(saved_join_input(&store).is_empty());
    }

    #[test]
    fn endpoint_keys_normalise_ipv6_and_host_names() {
        assert_eq!(
            endpoint_key("[::1]:46633"),
            Some(("::1".to_string(), 46633))
        );
        assert_eq!(
            endpoint_key("0:0:0:0:0:0:0:1:46633"),
            Some(("::1".to_string(), 46633))
        );
        assert_eq!(
            endpoint_key("127.0.0.1:31333"),
            Some(("127.0.0.1".to_string(), 31333))
        );
        assert_eq!(
            endpoint_key("Host.Example"),
            Some(("host.example".to_string(), 31333))
        );
        assert_eq!(endpoint_key("  "), None);
    }

    #[test]
    fn status_http_is_parsed() {
        use std::io::Write as _;
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let body = r#"{"name":"Host","protocol":1,"version":"gvnet","started_unix":1,"bind":"127.0.0.1","tcp_port":31333,"udp_port":31334,"udp_bound":true,"totals":{"players":2,"rooms":1},"players":[],"rooms":[]}"#;
        let response = format!(
            "HTTP/1.1 200 OK\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
            body.len(),
            body
        );
        std::thread::spawn(move || {
            if let Ok((mut stream, _)) = listener.accept() {
                let mut buf = [0u8; 1024];
                let _ = stream.read(&mut buf);
                let _ = stream.write_all(response.as_bytes());
            }
        });
        let status = fetch_status("127.0.0.1", port, "").unwrap();
        assert_eq!(status.totals.players, 2);
        assert!(status.udp_bound);
    }

    #[test]
    fn log_tail_keeps_the_last_lines() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("server.log");
        std::fs::write(&path, "one\ntwo\nthree\n").unwrap();
        assert_eq!(read_log_tail(&path, 2), "two\nthree");
        assert_eq!(read_log_tail(&dir.path().join("none"), 2), "");
        // A log larger than 64 KiB is read from its end; the cut first line is dropped.
        let mut large = "old\n".repeat(20_000);
        large.push_str("newest\n");
        std::fs::write(&path, large).unwrap();
        assert!(std::fs::metadata(&path).unwrap().len() > 64 * 1024);
        assert_eq!(read_log_tail(&path, 1), "newest");
    }

    #[test]
    fn discovery_payload_is_parsed_and_validated() {
        let host: DiscoveredHost = serde_json::from_str(
            r#"{"name":"Host","addr":"192.168.1.10","tcp":31333,"udp":31334,"players":2,"rooms":1,"protocol":1,"password":false,"room_code":"ABCD-EFGH-JKLM-NPQR"}"#,
        )
        .unwrap();
        assert_eq!(host.server(), "192.168.1.10:31333");
        let host = accept_host(host, "192.168.1.10:31337".parse().unwrap()).unwrap();
        assert_eq!(host.room_code.as_deref(), Some("ABCDEFGHJKLMNPQR"));
        let legacy: DiscoveredHost = serde_json::from_str(
            r#"{"name":"Host","addr":"192.168.1.10","tcp":31333,"udp":31334,"players":2,"rooms":1,"protocol":1,"password":false}"#,
        )
        .unwrap();
        assert!(accept_host(legacy.clone(), "192.168.1.10:31337".parse().unwrap()).is_some());
        // A reply can only name the address it actually came from; another LAN address is a
        // forged or redirected answer, even when both ends are private.
        let mut redirected = legacy.clone();
        redirected.addr = "192.168.1.11".into();
        assert!(accept_host(redirected, "192.168.1.10:31337".parse().unwrap()).is_none());
        let mut public = legacy.clone();
        public.addr = "203.0.113.5".into();
        assert!(accept_host(public, "203.0.113.5:31337".parse().unwrap()).is_none());
        let mut wrong_protocol = legacy.clone();
        wrong_protocol.protocol = 2;
        assert!(accept_host(wrong_protocol, "192.168.1.10:31337".parse().unwrap()).is_none());
        let mut cgnat = legacy.clone();
        cgnat.addr = "100.64.1.5".into();
        assert!(accept_host(cgnat, "100.64.1.5:31337".parse().unwrap()).is_some());
        // A name is shown in the window: control characters would break the rows.
        let mut control = legacy.clone();
        control.name = "bad\nname".into();
        assert!(accept_host(control, "192.168.1.10:31337".parse().unwrap()).is_none());
        // A code that cannot be the server's strong code rejects the reply.
        let mut weak = legacy.clone();
        weak.room_code = Some("ABCD-EFGH".into());
        assert!(accept_host(weak, "192.168.1.10:31337".parse().unwrap()).is_none());
        let mut bad = legacy;
        bad.room_code = Some("ABCD!".into());
        assert!(accept_host(bad, "192.168.1.10:31337".parse().unwrap()).is_none());
    }

    #[test]
    fn join_code_is_required_only_for_addresses_that_are_not_local() {
        for local in [
            "192.168.1.10:31333",
            "10.0.0.5:31333",
            "172.16.4.5:31333",
            "127.0.0.1:31333",
            "169.254.1.2:31333",
            "100.64.1.5:31333", // CGNAT/Tailscale: the server decides through the VPN route
            "localhost:31333",
            "cabinet.local:31333",
            "[::1]:31333",
            "[fd00::1]:31333",
            "[fd7a:115c:a1e0::1]:31333", // Tailscale IPv6: route-classified by the server
            "[fe80::1]:31333",
        ] {
            assert!(!join_code_required(local), "{local}");
        }
        for internet in [
            "203.0.113.5:31333",
            "8.8.8.8:31333",
            "match.example:31333",
            "[2001:db8::1]:31333",
            "",
        ] {
            assert!(join_code_required(internet), "{internet}");
        }
    }

    #[test]
    fn a_watched_join_page_keeps_the_manual_session_open() {
        let socket = UdpSocket::bind("127.0.0.1:0").unwrap();
        let port = socket.local_addr().unwrap().port();
        drop(socket);
        let discovery = Discovery::start(port);
        discovery.query_now();
        assert!(discovery.has_session());
        discovery.tick(Instant::now() + MANUAL_DISCOVERY_WINDOW + Duration::from_secs(1));
        assert!(!discovery.has_session(), "the one-shot Find window ended");

        discovery.query_now();
        discovery.set_watching(true);
        discovery.tick(Instant::now() + MANUAL_DISCOVERY_WINDOW + Duration::from_secs(1));
        assert!(
            discovery.has_session(),
            "the visible Join page kept the session open"
        );
        discovery.set_watching(false);
        assert!(
            !discovery.has_session(),
            "leaving the Join page stopped the manual session"
        );
    }

    #[test]
    fn periodic_queries_keep_a_host_beyond_the_old_expiry_and_respect_the_rate_limit() {
        let dir = tempfile::tempdir().unwrap();
        let host = discovered("Cabinet", "127.0.0.2", 31333);
        let responder = Responder::start(vec![host]);
        let (_store, server) = configured(dir.path(), false, 0, responder.port);
        server.discovery.set_auto(true);
        server.discovery.query_now();
        wait_for_hosts(&server, 1);

        // The old one-shot/10 s behavior dropped the host here; the periodic 4 s query does not.
        std::thread::sleep(DISCOVERY_EXPIRY - Duration::from_secs(4));
        assert_eq!(
            server.discovery.hosts().len(),
            1,
            "the host disappeared before the expiry: {:?}",
            responder.times()
        );
        let times = responder.times();
        assert!(times.len() >= 3, "queries: {times:?}");
        for pair in times.windows(2) {
            assert!(
                pair[1].saturating_duration_since(pair[0]) >= DISCOVERY_MIN_QUERY_GAP,
                "queries inside the server's per-source window: {times:?}"
            );
        }

        // Once the host stops answering, the same session expires it.
        drop(responder);
        std::thread::sleep(DISCOVERY_EXPIRY + Duration::from_secs(1));
        assert!(
            server.discovery.hosts().is_empty(),
            "a host that stopped answering did not expire"
        );
    }

    #[test]
    fn a_selected_host_stays_listed_as_stale_after_it_stops_answering() {
        let dir = tempfile::tempdir().unwrap();
        let host = discovered("Cabinet", "127.0.0.2", 31333);
        let responder = Responder::start(vec![host.clone()]);
        let (_store, mut server) = configured(dir.path(), false, 0, responder.port);
        server.discovery.query_now();
        wait_for_hosts(&server, 1);
        server.auto_join = Some(host.clone());

        // Age the reply past the expiry without a 15 s sleep; the entry is gone from the live
        // list, but the user's selection is still shown, marked stale.
        {
            let mut list = server.discovery.hosts.lock().unwrap();
            for (_, seen) in list.values_mut() {
                *seen = Instant::now()
                    .checked_sub(DISCOVERY_EXPIRY + Duration::from_secs(1))
                    .unwrap_or_else(Instant::now);
            }
        }
        assert!(server.discovery.hosts().is_empty());
        let visible = server.discovered_hosts();
        assert_eq!(visible.len(), 1, "{visible:?}");
        assert!(visible[0].stale, "{visible:?}");
        assert_eq!(visible[0].server(), host.server());
    }

    #[test]
    fn discovery_accepts_a_reply_from_an_ephemeral_announce_port() {
        let listener = UdpSocket::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let reply = UdpSocket::bind("127.0.0.1:0").unwrap();
        let reply_port = reply.local_addr().unwrap().port();
        assert_ne!(reply_port, port);
        std::thread::spawn(move || {
            let mut buf = [0u8; 64];
            if let Ok((_, from)) = listener.recv_from(&mut buf) {
                let _ = reply.send_to(
                    br#"GVNET1 {"name":"Host","addr":"127.0.0.1","tcp":31333,"udp":31334,"players":1,"rooms":0,"protocol":1,"password":false}"#,
                    from,
                );
            }
        });
        let discovery = Discovery::start(port);
        discovery.query_now();
        let start = Instant::now();
        while start.elapsed() < Duration::from_secs(2) && discovery.hosts().is_empty() {
            std::thread::sleep(Duration::from_millis(20));
        }
        let hosts = discovery.hosts();
        assert_eq!(hosts.len(), 1, "{hosts:?}");
        assert_eq!(hosts[0].server(), "127.0.0.1:31333");
    }

    #[test]
    fn discovery_find_hosts_keeps_the_socket_open_for_the_reply() {
        let responder = UdpSocket::bind("127.0.0.1:0").unwrap();
        let port = responder.local_addr().unwrap().port();
        std::thread::spawn(move || {
            let mut buf = [0u8; 64];
            if let Ok((n, from)) = responder.recv_from(&mut buf) {
                if &buf[..n] == b"GVNET1 ?" {
                    let _ = responder.send_to(
                        br#"GVNET1 {"name":"Host","addr":"127.0.0.1","tcp":31333,"udp":31334,"players":1,"rooms":0,"protocol":1,"password":false,"room_code":"ABCDEFGHJKLMNPQR"}"#,
                        from,
                    );
                }
            }
        });
        let discovery = Discovery::start(port);
        discovery.query_now();
        let start = Instant::now();
        while start.elapsed() < Duration::from_secs(2) {
            if !discovery.hosts().is_empty() {
                break;
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        let hosts = discovery.hosts();
        assert_eq!(hosts.len(), 1, "{hosts:?}");
        assert_eq!(hosts[0].server(), "127.0.0.1:31333");
        assert_eq!(hosts[0].room_code.as_deref(), Some("ABCDEFGHJKLMNPQR"));
    }

    #[test]
    fn the_launch_token_is_random_and_remote_probes_never_receive_it() {
        assert_ne!(random_token(), random_token());
        let dir = tempfile::tempdir().unwrap();
        let mut store = store_at(dir.path());
        store.set("online_mode", json!("local"));
        store.set("server_status_token", json!("saved-secret"));
        let config = probe_config(&store, "launch-secret", None);
        assert_eq!(config.status_token, "launch-secret");
        assert!(config.require_status);
        for (mode, address) in [
            ("join", json!({"online_server": "203.0.113.5:31333"})),
            ("code", json!({"web_server": "203.0.113.5:31333"})),
            ("shadnet", json!({"shadnet_server": "203.0.113.5:31313"})),
        ] {
            let mut store = store_at(dir.path());
            store.set("online_mode", json!(mode));
            for (key, value) in address.as_object().unwrap() {
                store.set(key, value.clone());
            }
            let config = probe_config(&store, "launch-secret", None);
            assert_eq!(config.status_token, "", "{mode}");
            assert!(!config.require_status, "{mode}");
        }
        let mut shad = store_at(dir.path());
        shad.set("online_mode", json!("shadnet"));
        assert!(!probe_config(&shad, "launch-secret", None).probe_udp);
    }

    #[test]
    fn the_bundled_server_is_argv_with_secrets_in_the_environment() {
        let dir = tempfile::tempdir().unwrap();
        let binary = dir.path().join("out/gpu/gvnet-server");
        std::fs::create_dir_all(binary.parent().unwrap()).unwrap();
        std::fs::write(&binary, b"#!/bin/sh\n").unwrap();
        let paths = Paths::from_env(dir.path(), &|_| None);
        let mut store = store_at(dir.path());
        store.set("online_mode", json!("host"));
        store.set("server_name", json!("Gundam & | host"));
        store.set("server_password", json!("p&|w"));
        store.set("server_status_token", json!("saved-token"));
        store.set("server_port", json!(40000));
        let spec = start_spec(&store, &paths).unwrap();
        let StartCommand::Bundled {
            program,
            args,
            token,
            nonce,
        } = &spec.command
        else {
            panic!("bundled");
        };
        assert_eq!(program, &binary);
        assert!(args.contains(&"--bind".to_string()));
        assert!(args.contains(&"0.0.0.0".to_string()));
        assert!(!args.contains(&"--status-trust-loopback".to_string()));
        assert!(args.windows(2).any(|w| w == ["--name", "Gundam & | host"]));
        assert!(args.windows(2).any(|w| w == ["--port", "40000"]));
        assert!(args
            .windows(2)
            .any(|w| w[0] == "--room-codes-file" && Path::new(&w[1]).is_file()));
        assert!(!args.iter().any(|arg| arg == "--room-code"));
        let code = match crate::core::room_code::read_host_code(&paths) {
            Ok(Some(code)) => code,
            _ => panic!("host code"),
        };
        assert_eq!(
            code.canonical().len(),
            crate::core::room_code::SHORT_CODE_CHARS
        );
        assert!(!args.iter().any(|arg| arg.contains(code.canonical())));
        assert!(!spec.display.contains(code.canonical()));
        assert!(!spec
            .env
            .iter()
            .any(|(_, value)| value.contains(code.canonical())));
        assert!(!args.iter().any(|arg| arg.contains("p&|w")));
        assert!(!args.iter().any(|arg| arg.contains("saved-token")));
        #[cfg(unix)]
        {
            use std::os::unix::fs::PermissionsExt;
            let path = crate::core::room_code::host_codes_path(&paths);
            let mode = std::fs::metadata(path).unwrap().permissions().mode();
            assert_eq!(mode & 0o777, 0o600);
        }
        assert_eq!(token.len(), 32);
        let env: std::collections::HashMap<_, _> = spec.env.iter().cloned().collect();
        assert_eq!(env["GVNET_PASSWORD"], "p&|w");
        assert_eq!(env["GVNET_STATUS_TOKEN"], *token);
        assert_eq!(env["GVNET_LAUNCH_NONCE"], *nonce);
        assert!(!spec.display.contains("p&|w"));
    }

    #[test]
    fn local_mode_does_not_create_or_pass_a_codes_file() {
        let dir = tempfile::tempdir().unwrap();
        let binary = dir.path().join("out/gpu/gvnet-server");
        std::fs::create_dir_all(binary.parent().unwrap()).unwrap();
        std::fs::write(&binary, b"#!/bin/sh\n").unwrap();
        let paths = Paths::from_env(dir.path(), &|_| None);
        let mut store = store_at(dir.path());
        store.set("online_mode", json!("local"));
        let spec = start_spec(&store, &paths).unwrap();
        let StartCommand::Bundled { args, .. } = &spec.command else {
            panic!("bundled");
        };
        assert!(!args.iter().any(|arg| arg == "--room-codes-file"));
        assert!(!crate::core::room_code::host_codes_path(&paths).exists());
    }

    #[test]
    fn the_upnp_toggle_reaches_the_bundled_server_only_in_host_mode() {
        let dir = tempfile::tempdir().unwrap();
        let binary = dir.path().join("out/gpu/gvnet-server");
        std::fs::create_dir_all(binary.parent().unwrap()).unwrap();
        std::fs::write(&binary, b"#!/bin/sh\n").unwrap();
        let paths = Paths::from_env(dir.path(), &|_| None);
        let mut store = store_at(dir.path());

        store.set("online_mode", json!("host"));
        store.set("upnp", json!(false));
        let spec = start_spec(&store, &paths).unwrap();
        let env: std::collections::HashMap<_, _> = spec.env.iter().cloned().collect();
        assert_eq!(env["EXMBO_UPNP"], "0");

        store.set("online_mode", json!("local"));
        store.set("upnp", json!(true));
        let spec = start_spec(&store, &paths).unwrap();
        let env: std::collections::HashMap<_, _> = spec.env.iter().cloned().collect();
        assert_eq!(env["EXMBO_UPNP"], "0");
    }

    #[test]
    fn rotation_is_picked_up_by_the_next_server_start() {
        let dir = tempfile::tempdir().unwrap();
        let binary = dir.path().join("out/gpu/gvnet-server");
        std::fs::create_dir_all(binary.parent().unwrap()).unwrap();
        std::fs::write(&binary, b"#!/bin/sh\n").unwrap();
        let paths = Paths::from_env(dir.path(), &|_| None);
        let mut store = store_at(dir.path());
        store.set("online_mode", json!("host"));
        let first = start_spec(&store, &paths).unwrap();
        let StartCommand::Bundled { args, .. } = &first.command else {
            panic!("bundled");
        };
        let file = crate::core::room_code::host_codes_path(&paths);
        let old = crate::core::room_code::read_host_code(&paths)
            .unwrap()
            .unwrap();
        assert!(args.windows(2).any(|w| w[0] == "--room-codes-file"));
        let new = crate::core::room_code::regenerate_host_code(&paths).unwrap();
        assert_ne!(old, new);
        let second = start_spec(&store, &paths).unwrap();
        let StartCommand::Bundled { args, .. } = &second.command else {
            panic!("bundled");
        };
        assert!(args.windows(2).any(|w| w[0] == "--room-codes-file"));
        assert_eq!(
            crate::core::room_code::read_host_code(&paths).unwrap(),
            Some(new.clone())
        );
        assert_eq!(
            std::fs::read_to_string(file).unwrap().trim(),
            new.canonical()
        );
    }

    #[cfg(windows)]
    #[test]
    fn the_bundled_server_uses_the_exe_name_on_windows() {
        let dir = tempfile::tempdir().unwrap();
        let binary = dir.path().join("out/gpu/gvnet-server.exe");
        std::fs::create_dir_all(binary.parent().unwrap()).unwrap();
        std::fs::write(&binary, b"").unwrap();
        let paths = Paths::from_env(dir.path(), &|_| None);
        assert_eq!(bundled_program(&paths), Some(binary));
    }

    /// A stand-in for the bundled server at `path`: a copy of `sleep` with a launch nonce in its
    /// environment, so `/proc/<pid>/{exe,environ,stat}` look exactly like the real thing.
    #[cfg(target_os = "linux")]
    fn fake_server(path: &Path, nonce: &str) -> std::process::Child {
        use std::os::unix::fs::PermissionsExt;
        use std::os::unix::process::CommandExt;
        std::fs::create_dir_all(path.parent().unwrap()).unwrap();
        std::fs::copy("/bin/sleep", path).unwrap();
        std::fs::set_permissions(path, std::fs::Permissions::from_mode(0o700)).unwrap();
        let mut command = Command::new(path);
        command
            .arg("30")
            .env("GVNET_LAUNCH_NONCE", nonce)
            .process_group(0);
        // A loaded host can transiently refuse a fork; retry briefly instead of failing the test.
        let mut attempts = 0;
        loop {
            match command.spawn() {
                Ok(child) => return child,
                Err(_) if attempts < 20 => {
                    attempts += 1;
                    std::thread::sleep(Duration::from_millis(50));
                }
                Err(error) => panic!("spawn {}: {error}", path.display()),
            }
        }
    }

    #[cfg(target_os = "linux")]
    fn pidfile(log: &Path, pid: u32, nonce: &str, exe: &Path, start_time: u64) {
        std::fs::create_dir_all(log.parent().unwrap()).unwrap();
        std::fs::write(
            log.with_file_name("gvnet-server.pid"),
            format!("{pid}\n{nonce}\n{}\n{start_time}\ntoken\n", exe.display()),
        )
        .unwrap();
    }

    #[cfg(target_os = "linux")]
    fn kill_and_reap(mut child: std::process::Child) {
        let _ = child.kill();
        let _ = child.wait();
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn a_same_named_foreign_binary_is_not_adopted() {
        let dir = tempfile::tempdir().unwrap();
        let expected = dir.path().join("bundled/gvnet-server");
        std::fs::create_dir_all(expected.parent().unwrap()).unwrap();
        std::fs::copy("/bin/sleep", &expected).unwrap();
        let foreign = dir.path().join("foreign/gvnet-server");
        let child = fake_server(&foreign, "nonce");
        let log = dir.path().join("out/gvnet-server.log");
        pidfile(
            &log,
            child.id(),
            "nonce",
            &foreign,
            proc_start_time(child.id()).unwrap(),
        );
        let mut process = ServerProcess::new(log.clone());
        process.adopt(&expected);
        assert!(!process.started_by_us);
        assert!(!process.is_running());
        assert!(!log.with_file_name("gvnet-server.pid").exists());
        kill_and_reap(child);
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn a_wrong_launch_nonce_is_not_adopted() {
        let dir = tempfile::tempdir().unwrap();
        let expected = dir.path().join("gvnet-server");
        let child = fake_server(&expected, "right-nonce");
        let log = dir.path().join("out/gvnet-server.log");
        pidfile(
            &log,
            child.id(),
            "wrong-nonce",
            &expected,
            proc_start_time(child.id()).unwrap(),
        );
        let mut process = ServerProcess::new(log);
        process.adopt(&expected);
        assert!(!process.started_by_us);
        assert!(!process.is_running());
        kill_and_reap(child);
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn a_reused_pid_with_a_different_start_time_is_not_adopted() {
        let dir = tempfile::tempdir().unwrap();
        let expected = dir.path().join("gvnet-server");
        let child = fake_server(&expected, "nonce");
        let log = dir.path().join("out/gvnet-server.log");
        let start_time = proc_start_time(child.id()).unwrap();
        pidfile(&log, child.id(), "nonce", &expected, start_time + 1);
        let mut process = ServerProcess::new(log);
        process.adopt(&expected);
        assert!(!process.started_by_us);
        assert!(!process.is_running());
        kill_and_reap(child);
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn our_server_is_adopted_and_only_stopped_explicitly() {
        let dir = tempfile::tempdir().unwrap();
        let expected = dir.path().join("gvnet-server");
        let child = fake_server(&expected, "nonce");
        let log = dir.path().join("out/gvnet-server.log");
        pidfile(
            &log,
            child.id(),
            "nonce",
            &expected,
            proc_start_time(child.id()).unwrap(),
        );
        let mut process = ServerProcess::new(log.clone());
        process.adopt(&expected);
        assert!(process.started_by_us);
        assert!(process.is_adopted());
        assert!(process.is_running());
        assert_eq!(process.launch_token(), "token");
        // Dropping the launcher state must not kill an adopted server or forget its pid file.
        let pid = child.id();
        process.set_stop_on_drop(true);
        drop(process);
        assert!(process_alive(pid));
        assert!(log.with_file_name("gvnet-server.pid").exists());
        let paths = Paths::from_env(dir.path(), &|_| None);
        let store = Store::load(&paths).0;
        let mut process = ServerProcess::new(dir.path().join("out/gvnet-server.log"));
        process.adopt(&expected);
        // The implicit close path must refuse an adopted server and keep its handle.
        assert!(process.stop_now(&store, &paths).is_err());
        assert!(process.is_adopted());
        assert!(process_alive(pid));
        process.stop(&store, &paths).unwrap();
        let start = Instant::now();
        while start.elapsed() < Duration::from_secs(5)
            && process.stop_pending.load(Ordering::Relaxed)
        {
            std::thread::sleep(Duration::from_millis(20));
        }
        let mut child = child;
        let _ = child.wait();
        assert!(!process_alive(pid));
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn stop_refuses_an_adopted_process_that_no_longer_matches_and_keeps_it() {
        let dir = tempfile::tempdir().unwrap();
        let expected = dir.path().join("gvnet-server");
        let child = fake_server(&expected, "right-nonce");
        let log = dir.path().join("out/gvnet-server.log");
        let mut process = ServerProcess::new(log);
        process.adopted = Some(AdoptedServer {
            pid: child.id(),
            nonce: "wrong-nonce".into(),
            exe: std::fs::canonicalize(&expected).unwrap(),
            start_time: proc_start_time(child.id()).unwrap(),
        });
        process.started_by_us = true;
        let paths = Paths::from_env(dir.path(), &|_| None);
        let store = Store::load(&paths).0;
        let error = process.stop(&store, &paths).unwrap_err();
        assert!(error.contains("no longer matches"), "{error}");
        assert!(process.is_adopted());
        assert!(process_alive(child.id()));
        kill_and_reap(child);
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn a_pidfile_persist_failure_is_reported_and_the_server_is_not_left_running() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let binary = dir.path().join("out/gpu/gvnet-server");
        std::fs::create_dir_all(binary.parent().unwrap()).unwrap();
        std::fs::write(&binary, "#!/bin/sh\nexec sleep 30\n").unwrap();
        std::fs::set_permissions(&binary, std::fs::Permissions::from_mode(0o700)).unwrap();
        // Renaming the pid file over a directory cannot succeed.
        std::fs::create_dir_all(dir.path().join("out/gvnet-server.pid")).unwrap();
        let paths = Paths::from_env(dir.path(), &|_| None);
        let store = Store::load(&paths).0;
        let mut process = ServerProcess::new(dir.path().join("out/gvnet-server.log"));
        let error = process.start(&store, &paths).unwrap_err();
        assert!(error.contains("pid file"), "{error}");
        assert!(!process.started_by_us);
        assert!(!process.is_running());
    }

    #[cfg(target_os = "linux")]
    #[test]
    fn a_shutdown_request_stops_the_server_this_run_started() {
        use std::os::unix::fs::PermissionsExt;
        // The 2026-12-14 orphan: SIGTERM ended the launcher without its destructors, and the
        // gvnet-server it started kept its ports and its UPnP mapping. The handler only records
        // the request; the window's close path stops the server, which is what this repeats.
        let dir = tempfile::tempdir().unwrap();
        let binary = dir.path().join("out/gpu/gvnet-server");
        std::fs::create_dir_all(binary.parent().unwrap()).unwrap();
        std::fs::write(&binary, "#!/bin/sh\nexec sleep 30\n").unwrap();
        std::fs::set_permissions(&binary, std::fs::Permissions::from_mode(0o700)).unwrap();
        let paths = Paths::from_env(dir.path(), &|_| None);
        let store = Store::load(&paths).0;
        let log = dir.path().join("out/gvnet-server.log");
        let mut process = ServerProcess::new(log.clone());
        process.start(&store, &paths).unwrap();
        let pid = process.child.as_ref().unwrap().id();
        let guard = crate::core::shutdown::TEST_LOCK
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner());
        crate::core::shutdown::clear();
        crate::core::shutdown::install().unwrap();
        nix::sys::signal::raise(nix::sys::signal::Signal::SIGTERM).unwrap();
        assert!(crate::core::shutdown::requested());
        // A request alone kills nothing: the child is still up until the window closes.
        assert!(process_alive(pid));
        process.stop_now(&store, &paths).unwrap();
        assert!(!process_alive(pid), "the server outlived the shutdown");
        assert!(!log.with_file_name("gvnet-server.pid").exists());
        crate::core::shutdown::clear();
        drop(guard);
    }

    #[test]
    fn custom_commands_are_shell_commands_but_not_logged() {
        let dir = tempfile::tempdir().unwrap();
        let paths = Paths::from_env(dir.path(), &|_| None);
        let mut store = store_at(dir.path());
        store.set(
            "server_start_command",
            json!("systemctl --user start x --password secret"),
        );
        let spec = start_spec(&store, &paths).unwrap();
        assert!(matches!(spec.command, StartCommand::Custom(_)));
        assert_eq!(spec.display, "custom server command");
        assert!(!spec.display.contains("secret"));
        assert!(!spec.display.contains("systemctl"));
    }

    #[test]
    fn a_custom_start_stays_ours_after_the_shell_exits() {
        let dir = tempfile::tempdir().unwrap();
        let mut process = ServerProcess::new(dir.path().join("server.log"));
        let paths = Paths::from_env(dir.path(), &|_| None);
        let mut store = Store::load(&paths).0;
        store.set("server_start_command", json!("sleep 0.1"));
        process.start(&store, &paths).unwrap();
        assert!(process.started_by_us);
        std::thread::sleep(Duration::from_millis(300));
        process.poll();
        assert!(!process.is_running());
        assert!(process.started_by_us, "the launcher issued the start");
        // The stop command still runs for a daemonizing start command.
        let marker = dir.path().join("stopped");
        store.set(
            "server_stop_command",
            json!(format!("touch {}", marker.display())),
        );
        process.stop(&store, &paths).unwrap();
        assert!(!process.started_by_us);
        let start = Instant::now();
        while start.elapsed() < Duration::from_secs(2) && !marker.is_file() {
            std::thread::sleep(Duration::from_millis(20));
        }
        assert!(marker.is_file());
    }

    // --- Automatic LAN discovery ---

    use std::sync::atomic::AtomicUsize;

    /// A loopback UDP responder that counts queries and answers with `replies`, as a GVNET host.
    struct Responder {
        port: u16,
        queries: Arc<AtomicUsize>,
        times: Arc<Mutex<Vec<Instant>>>,
        stop: Arc<AtomicBool>,
        handle: Option<std::thread::JoinHandle<()>>,
    }

    impl Responder {
        fn start(replies: Vec<DiscoveredHost>) -> Responder {
            let socket = UdpSocket::bind("127.0.0.1:0").unwrap();
            socket
                .set_read_timeout(Some(Duration::from_millis(100)))
                .unwrap();
            // Replies come from the address the payload advertises, as a real host's would.
            let reply = UdpSocket::bind("127.0.0.2:0").unwrap();
            let port = socket.local_addr().unwrap().port();
            let queries = Arc::new(AtomicUsize::new(0));
            let times = Arc::new(Mutex::new(Vec::new()));
            let stop = Arc::new(AtomicBool::new(false));
            let q = Arc::clone(&queries);
            let t = Arc::clone(&times);
            let s = Arc::clone(&stop);
            let handle = std::thread::spawn(move || {
                let mut buf = [0u8; 64];
                while !s.load(Ordering::Relaxed) {
                    if let Ok((n, from)) = socket.recv_from(&mut buf) {
                        if &buf[..n] != b"GVNET1 ?" {
                            continue;
                        }
                        q.fetch_add(1, Ordering::Relaxed);
                        if let Ok(mut times) = t.lock() {
                            times.push(Instant::now());
                        }
                        for host in &replies {
                            let line = format!(
                                "GVNET1 {}",
                                serde_json::to_string(host).unwrap_or_default()
                            );
                            let _ = reply.send_to(line.as_bytes(), from);
                        }
                    }
                }
            });
            Responder {
                port,
                queries,
                times,
                stop,
                handle: Some(handle),
            }
        }

        fn count(&self) -> usize {
            self.queries.load(Ordering::Relaxed)
        }

        fn times(&self) -> Vec<Instant> {
            self.times
                .lock()
                .map(|times| times.clone())
                .unwrap_or_default()
        }
    }

    impl Drop for Responder {
        fn drop(&mut self) {
            self.stop.store(true, Ordering::Relaxed);
            if let Some(handle) = self.handle.take() {
                let _ = handle.join();
            }
        }
    }

    fn discovered(name: &str, addr: &str, tcp: u16) -> DiscoveredHost {
        DiscoveredHost {
            name: name.into(),
            addr: addr.into(),
            tcp,
            udp: tcp.saturating_add(1),
            protocol: 1,
            ..DiscoveredHost::default()
        }
    }

    fn configured(dir: &Path, auto: bool, tcp: u16, discovery: u16) -> (Store, ServerState) {
        let mut store = store_at(dir);
        store.set("online_mode", json!("local"));
        store.set("server_port", json!(tcp));
        store.set("server_discovery_port", json!(discovery));
        store.set("server_auto_discovery", json!(auto));
        let paths = Paths::from_env(dir, &|_| None);
        let server = ServerState::new(&paths, &store);
        (store, server)
    }

    fn wait_for_hosts(server: &ServerState, count: usize) {
        let start = Instant::now();
        while start.elapsed() < Duration::from_secs(2) {
            if server.discovery.hosts().len() == count {
                return;
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        panic!("discovery hosts: {:?}", server.discovery.hosts());
    }

    #[test]
    fn a_live_game_decides_stop_on_drop_once_per_tick() {
        // A live game keeps the server even if the launcher exits. The decision is folded into
        // the one sync call (R2 pass 2, Low 1): asking for true and then false per tick would
        // arm and disarm the Windows job twice every tick.
        let dir = tempfile::tempdir().unwrap();
        let (store, mut server) = configured(dir.path(), false, 0, 0);
        server.process.started_by_us = true;
        let now = Instant::now();
        server.sync_with_game(&store, now, true);
        assert!(!server.process.stop_on_drop, "a live game must keep the server");
        server.sync_with_game(&store, now, false);
        assert!(
            server.process.stop_on_drop,
            "with the game gone the same decision arms the stop-on-drop rule again"
        );
    }

    #[test]
    fn auto_discovery_skips_the_query_when_a_local_server_is_up() {
        let dir = tempfile::tempdir().unwrap();
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let tcp = listener.local_addr().unwrap().port();
        let responder = Responder::start(Vec::new());
        let (store, mut server) = configured(dir.path(), true, tcp, responder.port);
        let now = Instant::now();
        server.sync_at(&store, now);
        server.local_probe.probe_now();
        server.sync_at(&store, now);
        assert_eq!(server.startup, StartupDiscovery::Healthy);
        assert!(server.local_healthy());
        std::thread::sleep(DISCOVERY_QUERY_INTERVAL + Duration::from_millis(500));
        assert_eq!(
            responder.count(),
            0,
            "a healthy local server must not broadcast"
        );
        assert!(
            server.discovery.has_session(),
            "automatic discovery keeps a reply listener"
        );
        drop(listener);
    }

    #[test]
    fn auto_discovery_queries_when_the_local_server_is_absent() {
        let dir = tempfile::tempdir().unwrap();
        let host = discovered("Cabinet", "127.0.0.2", 31333);
        let responder = Responder::start(vec![host.clone()]);
        let (store, mut server) = configured(dir.path(), true, 0, responder.port);
        let now = Instant::now();
        server.sync_at(&store, now);
        server.local_probe.probe_now();
        server.sync_at(&store, now);
        assert!(matches!(server.startup, StartupDiscovery::Searching { .. }));
        wait_for_hosts(&server, 1);
        let hosts = server.discovery.hosts();
        assert_eq!(hosts[0].name, "Cabinet");
        assert_eq!(hosts[0].server(), "127.0.0.2:31333");
        // Repeated ticks do not add their own query; the background session refreshes on its
        // own interval.
        for tick in 0..40 {
            server.sync_at(&store, now + Duration::from_millis(60 * tick));
        }
        server.sync_at(&store, now + STARTUP_SEARCH_WINDOW + Duration::from_secs(1));
        assert_eq!(server.startup, StartupDiscovery::Done);
        assert_eq!(responder.count(), 1);
    }

    #[test]
    fn discovered_hosts_expire_after_the_window() {
        let discovery = Discovery::start(31337);
        {
            let mut list = discovery.hosts.lock().unwrap();
            let old = Instant::now() - DISCOVERY_EXPIRY - Duration::from_secs(1);
            list.insert(
                ("127.0.0.2".into(), 31333),
                (discovered("Old", "127.0.0.2", 31333), old),
            );
        }
        assert!(discovery.hosts().is_empty());
    }

    #[test]
    fn auto_discovery_off_is_silent_and_manual_find_still_queries() {
        let dir = tempfile::tempdir().unwrap();
        let host = discovered("Cabinet", "127.0.0.2", 31333);
        let responder = Responder::start(vec![host]);
        let (mut store, mut server) = configured(dir.path(), false, 0, responder.port);
        let now = Instant::now();
        server.sync_at(&store, now);
        server.local_probe.probe_now();
        server.sync_at(&store, now);
        assert_eq!(server.startup, StartupDiscovery::Disabled);
        assert!(!server.discovery.has_session());
        std::thread::sleep(Duration::from_millis(300));
        assert_eq!(
            responder.count(),
            0,
            "automatic discovery off sends nothing"
        );
        // An explicit Find hosts is still allowed, with a bounded listening session.
        server.discovery.query_now();
        wait_for_hosts(&server, 1);
        assert_eq!(responder.count(), 1);
        assert!(server.discovery.has_session());
        // Turning automatic discovery on schedules exactly one startup sweep.
        store.set("server_auto_discovery", json!(true));
        server.sync_at(&store, now + Duration::from_secs(1));
        server.local_probe.probe_now();
        server.sync_at(&store, now + Duration::from_secs(1));
        assert!(matches!(server.startup, StartupDiscovery::Searching { .. }));
        std::thread::sleep(Duration::from_millis(200));
        assert_eq!(responder.count(), 2);
    }

    #[test]
    fn turning_automatic_discovery_off_stops_the_listening_session() {
        let dir = tempfile::tempdir().unwrap();
        let responder = Responder::start(Vec::new());
        let (mut store, mut server) = configured(dir.path(), true, 0, responder.port);
        let now = Instant::now();
        server.sync_at(&store, now);
        server.local_probe.probe_now();
        server.sync_at(&store, now);
        assert!(server.discovery.has_session());
        let start = Instant::now();
        while start.elapsed() < Duration::from_secs(1) && responder.count() == 0 {
            std::thread::sleep(Duration::from_millis(10));
        }
        assert!(responder.count() >= 1);
        store.set("server_auto_discovery", json!(false));
        server.sync_at(&store, now + Duration::from_secs(1));
        assert_eq!(server.startup, StartupDiscovery::Disabled);
        assert!(!server.discovery.has_session(), "off closes the listener");
        let count = responder.count();
        for tick in 0..10 {
            server.sync_at(&store, now + Duration::from_secs(2 + tick));
        }
        assert_eq!(responder.count(), count, "off never queries again");
    }

    #[test]
    fn sanctuary_lan_zero_does_not_gate_launcher_auto_discovery() {
        struct EnvGuard(Option<std::ffi::OsString>);
        impl Drop for EnvGuard {
            fn drop(&mut self) {
                match &self.0 {
                    Some(value) => std::env::set_var("EXMBO_LAN", value),
                    None => std::env::remove_var("EXMBO_LAN"),
                }
            }
        }
        let _guard = EnvGuard(std::env::var_os("EXMBO_LAN"));
        std::env::set_var("EXMBO_LAN", "0");

        let on_dir = tempfile::tempdir().unwrap();
        let on_responder = Responder::start(Vec::new());
        let (on_store, mut on) = configured(on_dir.path(), true, 0, on_responder.port);
        let now = Instant::now();
        on.sync_at(&on_store, now);
        on.local_probe.probe_now();
        on.sync_at(&on_store, now);
        std::thread::sleep(Duration::from_millis(200));
        assert_eq!(
            on_responder.count(),
            1,
            "EXMBO_LAN=0 must not stop the sweep"
        );

        let off_dir = tempfile::tempdir().unwrap();
        let off_responder = Responder::start(Vec::new());
        let (off_store, mut off) = configured(off_dir.path(), false, 0, off_responder.port);
        off.sync_at(&off_store, now);
        off.local_probe.probe_now();
        off.sync_at(&off_store, now);
        std::thread::sleep(Duration::from_millis(200));
        assert_eq!(
            off_responder.count(),
            0,
            "the launcher switch is independent"
        );
    }

    #[test]
    fn automatic_selection_prefers_the_user_choice_and_never_guesses() {
        let a = discovered("A", "127.0.0.2", 31333);
        let b = discovered("B", "127.0.0.2", 31334);
        assert_eq!(select_auto_host(&[], None, ""), AutoHosts::None);
        assert_eq!(
            select_auto_host(std::slice::from_ref(&a), None, ""),
            AutoHosts::One(a.clone())
        );
        // A room code is never paired with an arbitrary host.
        assert_eq!(
            select_auto_host(std::slice::from_ref(&a), None, "ABCD"),
            AutoHosts::None
        );
        assert_eq!(
            select_auto_host(&[a.clone(), b.clone()], None, ""),
            AutoHosts::Choose(vec![a.clone(), b.clone()])
        );
        assert_eq!(
            select_auto_host(&[a.clone(), b.clone()], Some(&b.server()), ""),
            AutoHosts::One(b.clone())
        );
        // A remembered choice loses to a room code: the code must never reach that host.
        assert_eq!(
            select_auto_host(&[a.clone(), b.clone()], Some(&b.server()), "ABCD"),
            AutoHosts::None
        );
        assert_eq!(
            select_auto_host(&[a.clone(), b.clone()], Some(&b.server()), "abcd-efgh"),
            AutoHosts::None
        );
        assert_eq!(
            select_auto_host(&[a.clone(), b.clone()], Some("192.168.1.99:31333"), ""),
            AutoHosts::Choose(vec![a.clone(), b.clone()])
        );
        let mut locked = a.clone();
        locked.password = true;
        // A password-only list never traps PLAY in the chooser; the Network page still lists it.
        assert_eq!(
            select_auto_host(std::slice::from_ref(&locked), None, ""),
            AutoHosts::None
        );
        // One open and one password host still asks, and the password host stays visible.
        let mut locked_b = b.clone();
        locked_b.password = true;
        assert_eq!(
            select_auto_host(&[a.clone(), locked_b.clone()], None, ""),
            AutoHosts::Choose(vec![a, locked_b])
        );
    }

    #[test]
    fn readiness_uses_status_for_local_and_tcp_for_remote() {
        // A remote probe needs only TCP; avoid a status/UDP wait.
        let listener = TcpListener::bind("127.0.0.1:0").unwrap();
        let port = listener.local_addr().unwrap().port();
        let mut config = ProbeConfig {
            host: "127.0.0.1".into(),
            tcp_port: port,
            status_port: 0,
            status_token: String::new(),
            udp_port: 0,
            require_status: false,
            probe_udp: false,
        };
        assert!(probe_once(&config).ready);
        // Local wants the status endpoint when one is configured.
        config.require_status = true;
        config.status_port = 1; // nothing there
        assert!(!probe_once(&config).ready);
        drop(listener);
    }
}

#[cfg(test)]
mod hosting_tests {
    use super::*;

    fn status(upnp: &str, public_ip: &str, wan: &str) -> ServerStatus {
        ServerStatus {
            upnp: upnp.to_string(),
            public_ip: public_ip.to_string(),
            wan: wan.to_string(),
            ..ServerStatus::default()
        }
    }

    #[test]
    fn hosting_states_name_the_failure() {
        assert_eq!(
            classify_host(false, true, None, None),
            HostState::ServerNotRunning
        );
        assert_eq!(
            classify_host(true, false, None, None),
            HostState::UpnpOff
        );
        assert_eq!(
            classify_host(true, true, Some(&status("searching", "", "")), None),
            HostState::Searching
        );
        assert_eq!(
            classify_host(true, true, Some(&status("no_router", "", "")), None),
            HostState::UpnpUnavailable
        );
        assert_eq!(
            classify_host(true, true, Some(&status("refused", "", "")), None),
            HostState::UpnpRefused
        );
        assert_eq!(
            classify_host(
                true,
                true,
                Some(&status("mapped", "93.184.216.34", "public")),
                None
            ),
            HostState::PortsOpen
        );
        assert_eq!(
            classify_host(true, true, Some(&status("mapped", "", "cgnat")), None),
            HostState::Cgnat
        );
        assert_eq!(
            classify_host(true, true, Some(&status("mapped", "", "private")), None),
            HostState::Cgnat
        );
        assert_eq!(
            classify_host(true, true, Some(&status("mapped", "", "unknown")), None),
            HostState::NoPublicAddress
        );
        // A public IP typed by the player is enough even before the router reports one.
        assert_eq!(
            classify_host(
                true,
                true,
                Some(&status("mapped", "", "unknown")),
                Some("93.184.216.34".parse().unwrap())
            ),
            HostState::PortsOpen
        );
        // A private or 100.64/10 address typed by the player is the CGNAT case.
        for ip in ["192.168.1.10", "100.64.1.2", "10.0.0.1"] {
            assert_eq!(
                classify_host(true, true, None, Some(ip.parse().unwrap())),
                HostState::Cgnat,
                "{ip}"
            );
        }
        assert!(is_cgnat_ipv4("100.127.255.255".parse().unwrap()));
        assert!(!is_cgnat_ipv4("100.128.0.0".parse().unwrap()));
    }

    #[test]
    fn the_messages_name_the_ports_and_the_router() {
        let msg = host_status_message("en", HostState::UpnpUnavailable, 31333, 31334, 3658);
        assert!(msg.contains("Enable UPnP"), "{msg}");
        assert!(msg.contains("31333"), "{msg}");
        assert!(msg.contains("31334"), "{msg}");
        assert!(msg.contains("3658"), "{msg}");
        let msg = host_status_message("en", HostState::Cgnat, 31333, 31334, 3658);
        assert!(msg.contains("carrier-grade NAT"), "{msg}");
        assert!(msg.contains("Tailscale"), "{msg}");
        assert!(!msg.contains("31333"), "{msg}");
        let msg = host_status_message("en", HostState::PortsOpen, 31333, 31334, 3658);
        assert!(msg.contains("Ports opened"), "{msg}");
    }
}
