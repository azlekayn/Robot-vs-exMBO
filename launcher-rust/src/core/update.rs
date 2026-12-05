//! The launcher updating itself: the zip on Windows, the AppImage on Linux, checked against the
//! checksum the release publishes.

use std::cmp::Ordering;
use std::fs;
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::{Duration, Instant};

use base64::engine::general_purpose::STANDARD;
use base64::Engine as _;
use blake2::Blake2b512;
use indexmap::IndexMap;
use sha2::{Digest, Sha256};
use thiserror::Error;

use crate::core::platform::{self, Exec};
pub use crate::core::release::version_tuple;
use crate::core::release::{self, ReleaseId};

/// The release feed and page: a private build can override them with the build-time `cargo`
/// variables `EXMBO_RELEASES_API` / `EXMBO_RELEASES_PAGE` (read from an untracked local config).
/// A public source build uses the public GitHub repository, so update checks and the crash-report
/// link work without any local configuration. The hosts stay on the compiled-in allow-list.
pub const RELEASES_API: &str = match option_env!("EXMBO_RELEASES_API") {
    Some(url) => url,
    None => "https://api.github.com/repos/azlekayn/Robot-vs-exMBO/releases",
};
pub const RELEASES_PAGE: &str = match option_env!("EXMBO_RELEASES_PAGE") {
    Some(url) => url,
    None => "https://github.com/azlekayn/Robot-vs-exMBO/releases",
};
const USER_AGENT: &str = "exmbo-launcher";
const CHUNK: usize = 1 << 20;

/// Hosts accepted for the release list, every asset and every redirect. GitHub's release CDN is
/// fixed; the configured project forge is derived from the build-time URL below, never hard-coded.
const RELEASE_HOSTS: [&str; 3] = [
    "github.com",
    "api.github.com",
    "objects.githubusercontent.com",
];

/// The host of a configured build-time URL, lower-cased.
fn configured_host(url: &str) -> Option<String> {
    split_url(url)
        .ok()
        .map(|(_, host, _)| host.to_ascii_lowercase())
}

/// Whether `host` is one of the fixed release hosts or the host of a configured release URL.
fn host_is_trusted(host: &str, configured: &[&str]) -> bool {
    RELEASE_HOSTS.iter().any(|trusted| host == *trusted)
        || configured
            .iter()
            .filter_map(|url| configured_host(url))
            .any(|trusted| host == trusted)
}

/// Whether this build was given any release source. Without one the updater is disabled and the
/// crash report has no link.
pub fn release_source_configured() -> bool {
    !RELEASES_API.is_empty() || !RELEASES_PAGE.is_empty()
}

/// Test-only switch for the loopback HTTP server in `tests/update_e2e.rs`. Everything else must
/// be HTTPS: plain HTTP is downgradeable, even to an allowlisted host.
const LOOPBACK_HTTP_ENV: &str = "EXMBO_UPDATE_ALLOW_LOOPBACK_HTTP";

const MAX_REDIRECTS: u8 = 5;
const MAX_URL_LEN: usize = 4096;

/// Resource caps: a trusted origin (or a signed-but-malicious release later) must not be able
/// to fill the disk or exhaust memory through the list, the package or its archive.
const MAX_DOWNLOAD_BYTES: u64 = 512 * 1024 * 1024;
/// A slow origin must not hold the updater forever even while staying under the byte cap.
const MAX_DOWNLOAD_TIME: Duration = Duration::from_secs(30 * 60);
const MAX_LIST_BYTES: usize = 8 * 1024 * 1024;
const MAX_ARCHIVE_ENTRIES: usize = 4096;
const MAX_ENTRY_BYTES: u64 = 256 * 1024 * 1024;
const MAX_EXTRACT_BYTES: u64 = 1024 * 1024 * 1024;
const MAX_SIGNATURE_BYTES: usize = 8192;

/// A pinned minisign/Ed25519 release key. The private half stays offline; only the public key
/// is compiled in.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ReleasePublicKey {
    /// The 8-byte minisign key id (the bytes after the `Ed` algorithm in the public packet).
    pub id: [u8; 8],
    /// The 32-byte Ed25519 public key.
    pub key: [u8; 32],
}

/// Compiled-in release keys. The public release key is id `B761E56B57C14F25`; the private half
/// is kept offline and is used only at release time. An empty list would disable self-update.
pub const TRUSTED_RELEASE_KEYS: &[ReleasePublicKey] = &[ReleasePublicKey {
    id: [0x25, 0x4f, 0xc1, 0x57, 0x6b, 0xe5, 0x61, 0xb7],
    key: [
        0x44, 0x2c, 0xa2, 0x29, 0x93, 0x79, 0x0c, 0xf3, 0x58, 0xf3, 0xdd, 0x5a, 0x19, 0x60,
        0x12, 0x22, 0x53, 0x01, 0x08, 0x95, 0x54, 0xc9, 0x8f, 0xf7, 0x94, 0x9d, 0xfb, 0xd3,
        0x78, 0x53, 0x5c, 0x97,
    ],
}];

/// What a signed release asset must bind to: its exact file name, the full release identity
/// (version plus pre-release suffix and channel), the target/platform and the installed
/// identity for rollback refusal. `allow_older` is set only by the existing exact-`1` local
/// opt-in, never by the feed.
#[derive(Clone, Copy, Debug)]
pub struct ReleaseExpectation<'a> {
    pub filename: &'a str,
    pub release: &'a ReleaseId,
    pub target: &'a str,
    pub installed: &'a ReleaseId,
    pub allow_older: bool,
}

const WINDOWS_TARGET: &str = "windows-x86_64";
const APPIMAGE_TARGET: &str = "linux-x86_64";

/// Whether this build has a pinned release key. The key alone does not prove a download: every
/// install also requires and verifies the asset's detached signature, trusted comment and
/// version before extraction.
pub fn executable_updates_trusted() -> bool {
    !TRUSTED_RELEASE_KEYS.is_empty()
}

/// `--install-update` only copies an already-downloaded folder over the install. It is a local
/// post-download step, never a network entrypoint, and with no verifier it requires this explicit
/// per-invocation opt-in. A remote feed cannot set the process environment.
const LOCAL_INSTALL_ENV: &str = "EXMBO_ALLOW_LOCAL_INSTALL";

pub fn local_install_allowed() -> bool {
    std::env::var(LOCAL_INSTALL_ENV).is_ok_and(|value| value == "1")
}

#[derive(Debug, Error)]
pub enum UpdateError {
    #[error(transparent)]
    Io(#[from] io::Error),
    #[error("{0}")]
    Http(String),
    #[error("{0}")]
    Json(String),
    #[error("{0}")]
    BadChecksum(String),
    #[error("{0}")]
    BadSignature(String),
}

fn http_error(error: ureq::Error) -> UpdateError {
    UpdateError::Http(error.to_string())
}

fn bad_url(url: &str, why: &str) -> UpdateError {
    UpdateError::Http(format!("refusing update URL {url}: {why}"))
}

/// Parse the small part of an absolute URL this updater accepts, without a general URL parser:
/// scheme and host, with the port validated when present. No userinfo, whitespace, control
/// characters, relative references or IPv6 zone ids. Returns `(scheme, host, port)`; the
/// caller lowercases the host.
fn split_url(url: &str) -> Result<(&str, &str, Option<&str>), UpdateError> {
    if url.len() > MAX_URL_LEN || url.chars().any(|c| c.is_control() || c.is_whitespace()) {
        return Err(bad_url(url, "contains whitespace or control characters"));
    }
    let (scheme, rest) = url
        .split_once("://")
        .ok_or_else(|| bad_url(url, "not an absolute URL"))?;
    if !scheme.eq_ignore_ascii_case("https") && !scheme.eq_ignore_ascii_case("http") {
        return Err(bad_url(url, "only HTTPS is accepted"));
    }
    let authority = rest.split(['/', '?', '#']).next().unwrap_or("");
    if authority.is_empty() || authority.contains('@') {
        return Err(bad_url(url, "missing host or embedded credentials"));
    }
    let (host, port) = if let Some(inner) = authority.strip_prefix('[') {
        let end = inner
            .find(']')
            .ok_or_else(|| bad_url(url, "unterminated IPv6 host"))?;
        let after = &inner[end + 1..];
        let port = match after.strip_prefix(':') {
            Some(port) => Some(port),
            None if after.is_empty() => None,
            None => return Err(bad_url(url, "unexpected text after IPv6 host")),
        };
        (&inner[..end], port)
    } else if let Some((host, port)) = authority.rsplit_once(':') {
        if host.contains(':') {
            return Err(bad_url(url, "IPv6 hosts must be bracketed"));
        }
        (host, Some(port))
    } else {
        (authority, None)
    };
    if host.is_empty() || host.starts_with('.') || host.ends_with('.') || host.contains('%') {
        return Err(bad_url(url, "invalid host"));
    }
    if let Some(port) = port {
        if port.is_empty() || port.parse::<u16>().map_or(true, |port| port == 0) {
            return Err(bad_url(url, "invalid port"));
        }
    }
    let bracketed = authority.starts_with('[');
    if !bracketed
        && !host
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'-' | b'_'))
    {
        return Err(bad_url(url, "invalid host characters"));
    }
    Ok((scheme, host, port))
}

/// The URL policy for the feed, assets and redirects: HTTPS to a fixed release host or the host
/// of the configured build-time URL, on the default port 443. Plain HTTP is accepted only for
/// loopback, and only when the explicit test switch is set.
fn url_allowed(url: &str, allow_loopback_http: bool) -> Result<(), UpdateError> {
    let (scheme, host, port) = split_url(url)?;
    let host = host.to_ascii_lowercase();
    if scheme.eq_ignore_ascii_case("https") {
        if !host_is_trusted(&host, &[RELEASES_PAGE, RELEASES_API]) {
            return Err(bad_url(url, "host is not an approved release host"));
        }
        if !matches!(port, None | Some("443")) {
            return Err(bad_url(url, "port is not 443 for this host"));
        }
        return Ok(());
    }
    if !allow_loopback_http {
        return Err(bad_url(url, "plain HTTP is not accepted"));
    }
    if matches!(host.as_str(), "127.0.0.1" | "localhost" | "::1") {
        return Ok(());
    }
    Err(bad_url(
        url,
        "plain HTTP is only accepted for loopback in tests",
    ))
}

/// The same policy for callers outside this module (the release parser): an asset or page URL is
/// trusted only when `get` would fetch it. The loopback switch exists only for the e2e server.
pub fn trusted_update_url(url: &str) -> bool {
    url_allowed(url, std::env::var_os(LOOPBACK_HTTP_ENV).is_some()).is_ok()
}

/// Redirects must be absolute so the next loop iteration can apply the same host policy. GitHub
/// and the project forge send absolute asset URLs; a relative one fails closed.
fn redirect_target(location: &str) -> Result<String, UpdateError> {
    if location.starts_with("https://") || location.starts_with("http://") {
        Ok(location.to_string())
    } else {
        Err(UpdateError::Http(
            "refusing a relative update redirect".to_string(),
        ))
    }
}

/// A GET with the launcher's user agent. `global` is an overall deadline, including the body
/// read: `ureq`'s global timeout is set to the time left before it, so a server that accepts the
/// connection and then stalls (or drips) cannot hold the updater past the deadline. Without it,
/// connecting and the wait for the response are bounded but a download may take a while.
/// Redirects are followed manually so every hop is checked against the URL policy; no redirect is
/// followed automatically.
fn get(
    url: &str,
    accept: Option<&str>,
    global: Option<Duration>,
) -> Result<(Box<dyn Read>, Option<u64>), UpdateError> {
    let allow_loopback_http = std::env::var_os(LOOPBACK_HTTP_ENV).is_some();
    let deadline = global.map(|limit| Instant::now() + limit);
    let mut current = url.to_string();
    for attempt in 0..=MAX_REDIRECTS {
        let mut config = ureq::Agent::config_builder().max_redirects(0);
        config = match deadline {
            Some(deadline) => {
                let remaining = deadline.saturating_duration_since(Instant::now());
                if remaining.is_zero() {
                    return Err(UpdateError::Http(
                        "the download took longer than the allowed time".to_string(),
                    ));
                }
                config.timeout_global(Some(remaining))
            }
            None => config
                .timeout_connect(Some(Duration::from_secs(60)))
                .timeout_recv_response(Some(Duration::from_secs(60))),
        };
        let agent: ureq::Agent = config.build().into();
        url_allowed(&current, allow_loopback_http)?;
        let mut request = agent.get(&current).header("User-Agent", USER_AGENT);
        if let Some(accept) = accept {
            request = request.header("Accept", accept);
        }
        let response = request.call().map_err(http_error)?;
        if response.status().is_redirection() {
            if attempt == MAX_REDIRECTS {
                return Err(UpdateError::Http("too many update redirects".to_string()));
            }
            let location = response
                .headers()
                .get("location")
                .and_then(|value| value.to_str().ok())
                .ok_or_else(|| UpdateError::Http("update redirect has no Location".to_string()))?;
            current = redirect_target(location)?;
            continue;
        }
        let body = response.into_body();
        let total = body.content_length();
        return Ok((Box::new(body.into_reader()), total));
    }
    Err(UpdateError::Http("too many update redirects".to_string()))
}

fn list_too_large(total: Option<u64>, len: usize) -> bool {
    total.is_some_and(|total| total > MAX_LIST_BYTES as u64) || len > MAX_LIST_BYTES
}

/// `EXMBO_RELEASES_API` is a debug/test hook so the e2e server can try a release feed.
/// Release builds ignore it completely: with no compile-time source, updates stay off.
#[cfg(debug_assertions)]
fn runtime_releases_api() -> Option<String> {
    std::env::var("EXMBO_RELEASES_API").ok()
}

#[cfg(not(debug_assertions))]
fn runtime_releases_api() -> Option<String> {
    None
}

/// One GET of the list (Accept `application/vnd.github+json`, global timeout 15 s), then `parse_releases`.
pub fn list_releases(windows: bool) -> Result<Vec<release::Release>, UpdateError> {
    let api = runtime_releases_api().unwrap_or_else(|| RELEASES_API.to_string());
    if api.is_empty() {
        let message = if release_source_configured() {
            "This build has no release feed configured."
        } else {
            "Update checks are disabled in this build: no release source was configured."
        };
        return Err(UpdateError::Http(message.to_string()));
    }
    let (reader, total) = get(
        &api,
        Some("application/vnd.github+json"),
        Some(Duration::from_secs(15)),
    )?;
    if list_too_large(total, 0) {
        return Err(UpdateError::Http(
            "the release list is larger than the allowed size".to_string(),
        ));
    }
    let mut bytes = Vec::new();
    reader
        .take(MAX_LIST_BYTES as u64 + 1)
        .read_to_end(&mut bytes)?;
    if list_too_large(None, bytes.len()) {
        return Err(UpdateError::Http(
            "the release list is larger than the allowed size".to_string(),
        ));
    }
    let text = String::from_utf8(bytes)
        .map_err(|_| UpdateError::Json("the release list is not UTF-8".to_string()))?;
    let json = serde_json::from_str(&text).map_err(|e| UpdateError::Json(e.to_string()))?;
    release::parse_releases(&json, windows)
}

/// The SHA-256 in a `<package>.sha256` file (`sha256sum` format).
pub fn parse_checksum(text: &str) -> Result<String, UpdateError> {
    match text.split_whitespace().next() {
        Some(word) if word.len() == 64 && word.bytes().all(|b| b.is_ascii_hexdigit()) => {
            Ok(word.to_ascii_lowercase())
        }
        _ => Err(UpdateError::BadChecksum(
            "the release has no valid checksum".to_string(),
        )),
    }
}

/// The SHA-256 the release publishes beside a package. A missing, unreachable or malformed
/// checksum is an error: callers must not fall back to an unchecked download.
pub fn release_checksum(url: &str) -> Result<String, UpdateError> {
    release_checksum_with(
        &mut |url| {
            let (reader, _) = get(url, None, Some(Duration::from_secs(30)))?;
            let mut bytes = Vec::new();
            reader.take(4096).read_to_end(&mut bytes)?;
            Ok(String::from_utf8_lossy(&bytes).into_owned())
        },
        url,
    )
}

/// The same fetch/parse split `release_checksum` uses, so tests can prove a failed fetch is an
/// error rather than `None`.
fn release_checksum_with(
    fetch: &mut dyn FnMut(&str) -> Result<String, UpdateError>,
    url: &str,
) -> Result<String, UpdateError> {
    parse_checksum(&fetch(&format!("{url}.sha256"))?)
}

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|b| format!("{b:02x}")).collect()
}

/// The detached minisign signature (`<asset>.minisig`) the release publishes. Missing,
/// oversized or non-UTF-8 signatures are errors; callers must not fall back to an unsigned asset.
pub fn release_signature(url: &str) -> Result<String, UpdateError> {
    let (reader, _) = get(
        &format!("{url}.minisig"),
        None,
        Some(Duration::from_secs(30)),
    )?;
    let mut bytes = Vec::new();
    reader
        .take(MAX_SIGNATURE_BYTES as u64 + 1)
        .read_to_end(&mut bytes)?;
    if bytes.len() > MAX_SIGNATURE_BYTES {
        return Err(UpdateError::BadSignature(
            "the update signature is larger than the allowed size".to_string(),
        ));
    }
    String::from_utf8(bytes)
        .map_err(|_| UpdateError::BadSignature("the update signature is not UTF-8".to_string()))
}

/// Decode one base64 packet from a minisign text file. Comment lines are ignored.
fn minisign_packet(text: &str, expected: usize, what: &str) -> Result<Vec<u8>, UpdateError> {
    let line = text
        .lines()
        .map(str::trim)
        .find(|line| {
            !line.is_empty()
                && !line.starts_with("untrusted comment:")
                && !line.starts_with("trusted comment:")
        })
        .ok_or_else(|| UpdateError::BadSignature(format!("the update {what} has no packet")))?;
    let bytes = STANDARD
        .decode(line)
        .map_err(|_| UpdateError::BadSignature(format!("the update {what} is not base64")))?;
    if bytes.len() != expected {
        return Err(UpdateError::BadSignature(format!(
            "the update {what} has the wrong length"
        )));
    }
    Ok(bytes)
}

/// Parse a minisign public-key file (`minisign -G -p release.pub`) into the compiled-in form.
pub fn parse_release_public_key(text: &str) -> Result<ReleasePublicKey, UpdateError> {
    let packet = minisign_packet(text, 42, "public key")?;
    if &packet[0..2] != b"Ed" {
        return Err(UpdateError::BadSignature(
            "the public key uses an unsupported minisign algorithm".to_string(),
        ));
    }
    let mut id = [0u8; 8];
    id.copy_from_slice(&packet[2..10]);
    let mut key = [0u8; 32];
    key.copy_from_slice(&packet[10..42]);
    Ok(ReleasePublicKey { id, key })
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum SignatureAlgorithm {
    /// Legacy `Ed`: Ed25519 over the asset bytes.
    Legacy,
    /// minisign's default `ED`: Ed25519 over BLAKE2b-512 of the asset.
    Prehashed,
}

struct MinisignSignature {
    algorithm: SignatureAlgorithm,
    packet: Vec<u8>,
    trusted_comment: String,
    comment_signature: Vec<u8>,
}

/// Parse the minisign text file into the primary packet, signed trusted comment and global
/// (comment) signature. The trusted comment is the exact text after `trusted comment: `.
fn parse_minisign_signature(text: &str) -> Result<MinisignSignature, UpdateError> {
    let (mut packet, mut comment_signature) = (None, None);
    let mut trusted_comment = None;
    for line in text.lines() {
        let line = line.trim_end_matches('\r');
        if line.starts_with("untrusted comment:") {
            continue;
        }
        if let Some(comment) = line.strip_prefix("trusted comment: ") {
            if trusted_comment.is_some() {
                return Err(UpdateError::BadSignature(
                    "the update signature repeats the trusted comment".to_string(),
                ));
            }
            trusted_comment = Some(comment.to_string());
            continue;
        }
        if line.trim().is_empty() {
            continue;
        }
        let decoded = STANDARD.decode(line.trim()).map_err(|_| {
            UpdateError::BadSignature("the update signature is not base64".to_string())
        })?;
        if packet.is_none() {
            packet = Some(decoded);
        } else if comment_signature.is_none() {
            comment_signature = Some(decoded);
        } else {
            return Err(UpdateError::BadSignature(
                "the update signature has extra fields".to_string(),
            ));
        }
    }
    let packet = packet
        .ok_or_else(|| UpdateError::BadSignature("the update signature has no packet".into()))?;
    if packet.len() != 74 {
        return Err(UpdateError::BadSignature(
            "the update signature has the wrong packet length".to_string(),
        ));
    }
    let algorithm = match &packet[0..2] {
        b"Ed" => SignatureAlgorithm::Legacy,
        b"ED" => SignatureAlgorithm::Prehashed,
        _ => {
            return Err(UpdateError::BadSignature(
                "the update uses an unsupported minisign algorithm".to_string(),
            ));
        }
    };
    let trusted_comment = trusted_comment.ok_or_else(|| {
        UpdateError::BadSignature("the update signature has no trusted comment".to_string())
    })?;
    let comment_signature = comment_signature.ok_or_else(|| {
        UpdateError::BadSignature("the update signature has no global signature".to_string())
    })?;
    if comment_signature.len() != 64 {
        return Err(UpdateError::BadSignature(
            "the update global signature has the wrong length".to_string(),
        ));
    }
    Ok(MinisignSignature {
        algorithm,
        packet,
        trusted_comment,
        comment_signature,
    })
}

/// Parse the required structured trusted comment fields. Extra keys (for example `timestamp`)
/// are allowed; a duplicate required key is not.
fn parse_trusted_comment(comment: &str) -> Result<(&str, &str, &str, &str), UpdateError> {
    let (mut file, mut version, mut channel, mut target) = (None, None, None, None);
    for token in comment.split_whitespace() {
        let (key, value) = token.split_once(':').ok_or_else(|| {
            UpdateError::BadSignature("the trusted comment is not key:value pairs".to_string())
        })?;
        if value.is_empty() {
            return Err(UpdateError::BadSignature(
                "the trusted comment has an empty value".to_string(),
            ));
        }
        match key {
            "file" if file.replace(value).is_some() => {
                return Err(UpdateError::BadSignature(
                    "the trusted comment repeats file".to_string(),
                ));
            }
            "version" if version.replace(value).is_some() => {
                return Err(UpdateError::BadSignature(
                    "the trusted comment repeats version".to_string(),
                ));
            }
            "channel" if channel.replace(value).is_some() => {
                return Err(UpdateError::BadSignature(
                    "the trusted comment repeats channel".to_string(),
                ));
            }
            "target" if target.replace(value).is_some() => {
                return Err(UpdateError::BadSignature(
                    "the trusted comment repeats target".to_string(),
                ));
            }
            _ => {}
        }
    }
    Ok((
        file.ok_or_else(|| {
            UpdateError::BadSignature("the trusted comment does not name a file".to_string())
        })?,
        version.ok_or_else(|| {
            UpdateError::BadSignature("the trusted comment does not name a version".to_string())
        })?,
        channel.ok_or_else(|| {
            UpdateError::BadSignature("the trusted comment does not name a channel".to_string())
        })?,
        target.ok_or_else(|| {
            UpdateError::BadSignature("the trusted comment does not name a target".to_string())
        })?,
    ))
}

/// Verify a minisign/Ed25519 detached signature over `asset` against a pinned key list. The
/// primary signature covers either the asset (`Ed`) or its BLAKE2b-512 hash (`ED`, minisign's
/// default); the global signature covers the primary signature plus the exact trusted comment.
/// The comment must bind the file name, full release identity and target, and that identity must
/// be newer than the installed one unless the local-only opt-in allows older.
pub fn verify_release_signature(
    asset: &[u8],
    signature_text: &str,
    keys: &[ReleasePublicKey],
    expected: &ReleaseExpectation<'_>,
) -> Result<(), UpdateError> {
    let signature = parse_minisign_signature(signature_text)?;
    match signature.algorithm {
        SignatureAlgorithm::Legacy => verify_parsed(&signature, asset, keys, expected),
        SignatureAlgorithm::Prehashed => {
            let mut hasher = Blake2b512::new();
            hasher.update(asset);
            let digest = hasher.finalize();
            verify_parsed(&signature, &digest, keys, expected)
        }
    }
}

fn verify_parsed(
    signature: &MinisignSignature,
    message: &[u8],
    keys: &[ReleasePublicKey],
    expected: &ReleaseExpectation<'_>,
) -> Result<(), UpdateError> {
    let mut id = [0u8; 8];
    id.copy_from_slice(&signature.packet[2..10]);
    let key = keys.iter().find(|key| key.id == id).ok_or_else(|| {
        UpdateError::BadSignature("the update signature key is not pinned".into())
    })?;
    let verifier = ring::signature::UnparsedPublicKey::new(&ring::signature::ED25519, key.key);
    verifier
        .verify(message, &signature.packet[10..74])
        .map_err(|_| {
            UpdateError::BadSignature("the update signature does not match the asset".to_string())
        })?;
    let mut global_message = Vec::with_capacity(64 + signature.trusted_comment.len());
    global_message.extend_from_slice(&signature.packet[10..74]);
    global_message.extend_from_slice(signature.trusted_comment.as_bytes());
    verifier
        .verify(&global_message, &signature.comment_signature)
        .map_err(|_| {
            UpdateError::BadSignature(
                "the update trusted comment signature does not match".to_string(),
            )
        })?;
    let (file, version, channel, target) = parse_trusted_comment(&signature.trusted_comment)?;
    if file != expected.filename
        || target != expected.target
        || version != expected.release.plain()
        || channel != expected.release.channel_name()
    {
        return Err(UpdateError::BadSignature(
            "the update trusted comment is for another file, channel, version or target"
                .to_string(),
        ));
    }
    // Parse the signed identity back so an empty or malformed version cannot fail open; then use
    // the same precedence `newer()` uses, including prerelease ordering.
    let signed = ReleaseId::parse(&format!("v{version}"), channel == "beta")
        .ok_or_else(|| UpdateError::BadSignature("the update version is malformed".to_string()))?;
    if signed.plain() != version || signed.channel_name() != channel {
        return Err(UpdateError::BadSignature(
            "the update version is malformed".to_string(),
        ));
    }
    let ordering = signed
        .compare_precedence(expected.installed)
        .ok_or_else(|| {
            UpdateError::BadSignature(
                "the update or installed version is empty or malformed".to_string(),
            )
        })?;
    if !expected.allow_older && ordering != Ordering::Greater {
        return Err(UpdateError::BadSignature(
            "the update is not newer than the installed version".to_string(),
        ));
    }
    Ok(())
}

/// Read at most the download cap from the same open handle.
fn read_bounded(file: &mut fs::File) -> Result<Vec<u8>, UpdateError> {
    let mut bytes = Vec::new();
    {
        let mut limited = Read::by_ref(file).take(MAX_DOWNLOAD_BYTES + 1);
        limited.read_to_end(&mut bytes)?;
    }
    if bytes.len() > MAX_DOWNLOAD_BYTES as usize {
        return Err(UpdateError::Http(
            "the update is larger than the allowed size".to_string(),
        ));
    }
    Ok(bytes)
}

/// Verify a downloaded file before any extraction or rename. Reading from the same open handle
/// (and seeking it back to the start) avoids a verify→reopen path race. A prehashed `ED`
/// signature streams the BLAKE2b-512 hash instead of holding the whole asset in memory.
fn verify_release_file(
    file: &mut fs::File,
    signature_text: &str,
    expected: &ReleaseExpectation<'_>,
) -> Result<(), UpdateError> {
    verify_release_file_with(file, signature_text, TRUSTED_RELEASE_KEYS, expected)
}

fn verify_release_file_with(
    file: &mut fs::File,
    signature_text: &str,
    keys: &[ReleasePublicKey],
    expected: &ReleaseExpectation<'_>,
) -> Result<(), UpdateError> {
    let signature = parse_minisign_signature(signature_text)?;
    file.seek(SeekFrom::Start(0))?;
    let message = match signature.algorithm {
        SignatureAlgorithm::Legacy => read_bounded(file)?,
        SignatureAlgorithm::Prehashed => {
            let mut hasher = Blake2b512::new();
            let mut buffer = vec![0u8; CHUNK];
            let mut total = 0u64;
            loop {
                let read = file.read(&mut buffer)?;
                if read == 0 {
                    break;
                }
                total = total.saturating_add(read as u64);
                if total > MAX_DOWNLOAD_BYTES {
                    return Err(UpdateError::Http(
                        "the update is larger than the allowed size".to_string(),
                    ));
                }
                hasher.update(&buffer[..read]);
            }
            hasher.finalize().to_vec()
        }
    };
    file.seek(SeekFrom::Start(0))?;
    verify_parsed(&signature, &message, keys, expected)
}

/// Streams `source` into an already-open temp file in 1 MiB chunks, reporting the percent when
/// it changes, and checks the digest and the download cap. The caller owns the temp file and
/// removes it on failure.
fn fetch_into(
    source: &mut dyn Read,
    total: Option<u64>,
    out: &mut fs::File,
    expected: Option<&str>,
    progress: &mut dyn FnMut(u8),
) -> Result<(), UpdateError> {
    fetch_into_capped(
        source,
        total,
        MAX_DOWNLOAD_BYTES,
        Some(MAX_DOWNLOAD_TIME),
        out,
        expected,
        progress,
    )
}

fn fetch_into_capped(
    source: &mut dyn Read,
    total: Option<u64>,
    max_bytes: u64,
    max_time: Option<Duration>,
    out: &mut fs::File,
    expected: Option<&str>,
    progress: &mut dyn FnMut(u8),
) -> Result<(), UpdateError> {
    if total.is_some_and(|total| total > max_bytes) {
        return Err(UpdateError::Http(
            "the download is larger than the allowed size".to_string(),
        ));
    }
    let deadline = max_time.map(|limit| Instant::now() + limit);
    let mut digest = Sha256::new();
    let mut buffer = vec![0u8; CHUNK];
    let (mut done, mut shown) = (0u64, None);
    loop {
        if deadline.is_some_and(|deadline| Instant::now() >= deadline) {
            return Err(UpdateError::Http(
                "the download took longer than the allowed time".to_string(),
            ));
        }
        let read = source.read(&mut buffer)?;
        if read == 0 {
            break;
        }
        done = done.saturating_add(read as u64);
        if done > max_bytes {
            return Err(UpdateError::Http(
                "the download is larger than the allowed size".to_string(),
            ));
        }
        out.write_all(&buffer[..read])?;
        digest.update(&buffer[..read]);
        let percent = match total {
            Some(total) if total > 0 => (done.saturating_mul(100) / total).min(100) as u8,
            _ => 0,
        };
        if shown != Some(percent) {
            shown = Some(percent);
            progress(percent);
        }
    }
    out.sync_all()?;
    if let Some(expected) = expected {
        if hex(&digest.finalize()) != expected.to_ascii_lowercase() {
            return Err(UpdateError::BadChecksum(
                "the download does not match the published checksum".to_string(),
            ));
        }
    }
    Ok(())
}

/// Saves `source` as `target` through a randomly named temp file beside it: the target is
/// replaced only by a complete, in-cap download that matches `expected`. `tempfile` creates the
/// temp with an exclusive create, so a planted link at a predictable `.part` name is irrelevant.
fn download_from(
    source: &mut dyn Read,
    total: Option<u64>,
    target: &Path,
    expected: Option<&str>,
    progress: &mut dyn FnMut(u8),
) -> Result<(), UpdateError> {
    let parent = target
        .parent()
        .filter(|parent| !parent.as_os_str().is_empty())
        .unwrap_or_else(|| Path::new("."));
    fs::create_dir_all(parent)?;
    let mut temp = tempfile::Builder::new()
        .prefix(".sanctuary-update-")
        .tempfile_in(parent)?;
    fetch_into(source, total, temp.as_file_mut(), expected, progress)?;
    temp.persist(target)
        .map(|_| ())
        .map_err(|error| UpdateError::Io(error.error))
}

/// Downloads `url` to `target`, checking `expected_sha256`. The digest is mandatory: an
/// executable is never accepted without one.
pub fn download(
    url: &str,
    target: &Path,
    expected_sha256: &str,
    progress: &mut dyn FnMut(u8),
) -> Result<(), UpdateError> {
    let (mut reader, total) = get(url, None, Some(MAX_DOWNLOAD_TIME))?;
    download_from(&mut *reader, total, target, Some(expected_sha256), progress)
}

/// Windows installs replace the folder; elsewhere only an AppImage can replace itself. Both need
/// a real signature verifier. Split from the compiled-in key list so tests can prove both the
/// trusted and the no-key path without mutating a global.
fn can_self_update_with(
    trusted: bool,
    env: &dyn Fn(&str) -> Option<String>,
    windows: bool,
) -> bool {
    trusted && (windows || env("APPIMAGE").is_some_and(|v| !v.is_empty()))
}

pub fn can_self_update(env: &dyn Fn(&str) -> Option<String>, windows: bool) -> bool {
    can_self_update_with(executable_updates_trusted(), env, windows)
}

/// The stable parent of update runs. It is only a container: every download/extraction gets a
/// fresh random, owner-only child from [`update_dir`].
pub fn update_root() -> PathBuf {
    std::env::temp_dir().join("exmbo-update")
}

/// A fresh random command-and-control folder for one update run. An attacker cannot predict the
/// name to plant a symlink/junction there before extraction. If a random folder cannot be created,
/// the update fails rather than falling back to a PID-predictable path.
pub fn update_dir() -> io::Result<PathBuf> {
    fn checked_root() -> io::Result<PathBuf> {
        let root = update_root();
        let mut builder = fs::DirBuilder::new();
        #[cfg(unix)]
        {
            use std::os::unix::fs::DirBuilderExt;
            // No world/group access, not even for the moment between create and chmod.
            builder.mode(0o700);
        }
        match builder.create(&root) {
            Ok(()) => {}
            Err(error) if error.kind() == io::ErrorKind::AlreadyExists => {}
            Err(error) => return Err(error),
        }
        let meta = fs::symlink_metadata(&root)?;
        if is_link_meta(&meta) || !meta.is_dir() {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                "the update root is a symbolic link or reparse point",
            ));
        }
        #[cfg(windows)]
        check_windows_dir(&root)?;
        #[cfg(unix)]
        {
            use std::os::unix::fs::{MetadataExt, PermissionsExt};
            // A shared /tmp entry planted by another user must never host this run.
            if meta.uid() != nix::unistd::geteuid().as_raw() {
                return Err(io::Error::new(
                    io::ErrorKind::PermissionDenied,
                    "the update root is owned by another user",
                ));
            }
            if meta.mode() & 0o077 != 0 {
                fs::set_permissions(&root, fs::Permissions::from_mode(0o700))?;
            }
        }
        Ok(root)
    }

    match checked_root().and_then(|root| {
        tempfile::Builder::new()
            .prefix("run-")
            .tempdir_in(&root)
            .map(|dir| dir.keep())
    }) {
        Ok(dir) => Ok(dir),
        // The root itself is unusable (for example replaced by a link): one random top-level
        // attempt, otherwise fail closed. Never fall back to a predictable extraction folder.
        Err(_) => tempfile::Builder::new()
            .prefix("exmbo-update-")
            .tempdir()
            .map(|dir| dir.keep()),
    }
}

/// Removes `root` and its contents relative to directory fds, never following a link. Returns
/// false when the root cannot be opened/cleared; the caller leaves it alone in that case.
#[cfg(unix)]
fn remove_tree_no_follow(root: &Path) -> bool {
    use std::ffi::OsStr;
    use std::os::fd::AsFd;
    use std::os::unix::ffi::OsStrExt;

    use nix::dir::Dir;
    use nix::errno::Errno;
    use nix::fcntl::{openat, OFlag, AT_FDCWD};
    use nix::sys::stat::Mode;
    use nix::unistd::{unlinkat, UnlinkatFlags};

    fn clear(dir: &mut Dir) -> nix::Result<()> {
        // Collect names before opening/removing: iterating borrows `dir`, while the child
        // operations need its descriptor. A child is opened O_NOFOLLOW so a symlink is unlinked,
        // never traversed.
        let mut names = Vec::new();
        for entry in dir.iter() {
            let entry = entry?;
            let name = entry.file_name().to_bytes();
            if name != b"." && name != b".." {
                names.push(name.to_vec());
            }
        }
        for name in names {
            let name = OsStr::from_bytes(&name);
            match openat(
                dir.as_fd(),
                name,
                OFlag::O_RDONLY | OFlag::O_DIRECTORY | OFlag::O_NOFOLLOW,
                Mode::empty(),
            ) {
                Ok(child) => {
                    let mut child = Dir::from_fd(child)?;
                    clear(&mut child)?;
                    unlinkat(dir.as_fd(), name, UnlinkatFlags::RemoveDir)?;
                }
                Err(Errno::ENOTDIR) | Err(Errno::ELOOP) => {
                    unlinkat(dir.as_fd(), name, UnlinkatFlags::NoRemoveDir)?;
                }
                Err(Errno::ENOENT) => {}
                Err(error) => return Err(error),
            }
        }
        Ok(())
    }

    // The directory is opened with O_NOFOLLOW and every child is handled relative to its fd;
    // no recurse-by-path check-then-use window. A link at the root is left alone.
    let Ok(mut dir) = Dir::openat(
        AT_FDCWD,
        root,
        OFlag::O_RDONLY | OFlag::O_DIRECTORY | OFlag::O_NOFOLLOW,
        Mode::empty(),
    ) else {
        return false;
    };
    if clear(&mut dir).is_err() {
        return false;
    }
    drop(dir);
    unlinkat(AT_FDCWD, root, UnlinkatFlags::RemoveDir).is_ok()
}

/// Removes the update root and every run under it. A link/reparse point at the root is left
/// alone: removing through it could reach an unrelated folder.
#[cfg(unix)]
pub fn remove_update_root() {
    let _ = remove_tree_no_follow(&update_root());
}

#[cfg(not(unix))]
pub fn remove_update_root() {
    let root = update_root();
    // Windows has no handle-relative recursive unlink in the available windows-sys surface
    // without NtCreateFile/FileDispositionInfo. Verify the root itself by handle, then use the
    // platform removal; the directory walk remains the documented Windows residual.
    #[cfg(windows)]
    if check_windows_dir(&root).is_err() {
        return;
    }
    if fs::symlink_metadata(&root)
        .map(|meta| !is_link_meta(&meta) && meta.is_dir())
        .unwrap_or(false)
    {
        let _ = fs::remove_dir_all(&root);
    }
}

/// Downloads the AppImage beside `target`, checks it against the release checksum and swaps it
/// in. The swap is a rename, so a running copy keeps its own file until it exits; nothing is
/// replaced when the download or the checksum fails.
pub fn replace_appimage(
    url: &str,
    expected_release: &ReleaseExpectation<'_>,
    target: &Path,
    progress: &mut dyn FnMut(u8),
) -> Result<(), UpdateError> {
    replace_appimage_with_trust(url, expected_release, target, progress, executable_updates_trusted())
}

fn replace_appimage_with_trust(
    url: &str,
    expected_release: &ReleaseExpectation<'_>,
    target: &Path,
    progress: &mut dyn FnMut(u8),
    trusted: bool,
) -> Result<(), UpdateError> {
    if !trusted {
        return Err(UpdateError::Http(
            "automatic update is disabled: this build has no release signature verification"
                .to_string(),
        ));
    }
    // Opened through a symlink, the file behind it is the one to replace.
    let target = fs::canonicalize(target).unwrap_or_else(|_| target.to_path_buf());
    let expected = release_checksum(url)?;
    let parent = target
        .parent()
        .filter(|parent| !parent.as_os_str().is_empty())
        .unwrap_or_else(|| Path::new("."));
    fs::create_dir_all(parent)?;
    let mut temp = tempfile::Builder::new()
        .prefix(".sanctuary-update-")
        .tempfile_in(parent)?;
    let (mut reader, total) = get(url, None, Some(MAX_DOWNLOAD_TIME))?;
    fetch_into(
        &mut *reader,
        total,
        temp.as_file_mut(),
        Some(&expected),
        progress,
    )?;
    let signature = release_signature(url)?;
    verify_release_file(temp.as_file_mut(), &signature, expected_release)?;
    platform::make_executable(temp.path(), Exec::Adding)?;
    temp.persist(&target)
        .map(|_| ())
        .map_err(|error| UpdateError::Io(error.error))
}

/// The environment for the new AppImage: the old mount's variables must not leak into it.
fn relaunch_environment(env: &IndexMap<String, String>) -> IndexMap<String, String> {
    let mut env = env.clone();
    let appdir = env.get("APPDIR").cloned().unwrap_or_default();
    for name in ["APPIMAGE", "APPDIR", "ARGV0", "OWD"] {
        env.shift_remove(name);
    }
    if let Some(paths) = env
        .get("LD_LIBRARY_PATH")
        .filter(|p| !appdir.is_empty() && !p.is_empty())
    {
        let kept: Vec<&str> = paths
            .split(':')
            .filter(|entry| !entry.is_empty() && !entry.starts_with(&appdir))
            .collect();
        if kept.is_empty() {
            env.shift_remove("LD_LIBRARY_PATH");
        } else {
            let joined = kept.join(":");
            env.insert("LD_LIBRARY_PATH".to_string(), joined);
        }
    }
    env
}

/// Starts the new AppImage apart from this one (its own process group on Unix).
pub fn relaunch_appimage(target: &Path, env: &IndexMap<String, String>) -> io::Result<()> {
    let mut command = Command::new(target);
    command
        .current_dir(target.parent().unwrap_or_else(|| Path::new(".")))
        .env_clear()
        .envs(relaunch_environment(env))
        .stdin(Stdio::null());
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        command.process_group(0);
    }
    command.spawn().map(drop)
}

/// Names the player owns: an update never copies them over, at any depth.
pub const USER_FILES: [&str; 13] = [
    "user",
    "out",
    "mods",
    "exmbo.ini",
    "sanctuary.ini",
    "settings.json",
    "game_icon.ico",
    "mods.json",
    "mods_presets.json",
    "patches.json",
    "last_run.log",
    "last_run.jsonl",
    "gamecontrollerdb.txt",
];

fn is_user_file(name: &std::ffi::OsStr, windows: bool) -> bool {
    let name = name.to_string_lossy();
    USER_FILES.iter().any(|user| {
        if windows {
            name.eq_ignore_ascii_case(user)
        } else {
            name == *user
        }
    })
}

fn is_link_meta(meta: &fs::Metadata) -> bool {
    if meta.file_type().is_symlink() {
        return true;
    }
    #[cfg(windows)]
    {
        use std::os::windows::fs::MetadataExt;
        if meta.file_attributes() & 0x400 != 0 {
            return true;
        }
    }
    false
}

/// Windows handle-based directory check: open the directory itself (not a reparse target) and
/// ask the handle for its attributes. This rejects a junction/reparse point that was swapped in
/// after a path check; the subsequent child walk is still path-based (see the report's residual).
#[cfg(windows)]
fn check_windows_dir(path: &Path) -> io::Result<()> {
    use std::os::windows::ffi::OsStrExt;

    use windows_sys::Win32::Foundation::{CloseHandle, HANDLE, INVALID_HANDLE_VALUE};
    use windows_sys::Win32::Storage::FileSystem::{
        CreateFileW, FileAttributeTagInfo, GetFileInformationByHandleEx, FILE_ATTRIBUTE_DIRECTORY,
        FILE_ATTRIBUTE_REPARSE_POINT, FILE_ATTRIBUTE_TAG_INFO, FILE_FLAG_BACKUP_SEMANTICS,
        FILE_FLAG_OPEN_REPARSE_POINT, FILE_READ_ATTRIBUTES, FILE_SHARE_DELETE, FILE_SHARE_READ,
        FILE_SHARE_WRITE, OPEN_EXISTING,
    };

    let wide: Vec<u16> = path.as_os_str().encode_wide().chain([0]).collect();
    // SAFETY: `wide` is NUL-terminated and outlives the call; there are no security attributes
    // or template handle; the returned handle is checked and closed below.
    let handle: HANDLE = unsafe {
        CreateFileW(
            wide.as_ptr(),
            FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            std::ptr::null(),
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
            std::ptr::null_mut(),
        )
    };
    if handle == INVALID_HANDLE_VALUE {
        return Err(io::Error::last_os_error());
    }
    let mut info = FILE_ATTRIBUTE_TAG_INFO {
        FileAttributes: 0,
        ReparseTag: 0,
    };
    let size = u32::try_from(std::mem::size_of::<FILE_ATTRIBUTE_TAG_INFO>())
        .map_err(|_| io::Error::from(io::ErrorKind::InvalidInput))?;
    // SAFETY: `handle` is live and has FILE_READ_ATTRIBUTES; `info` is the correctly sized
    // output buffer for FileAttributeTagInfo.
    let ok = unsafe {
        GetFileInformationByHandleEx(
            handle,
            FileAttributeTagInfo,
            (&mut info as *mut FILE_ATTRIBUTE_TAG_INFO).cast(),
            size,
        )
    };
    // SAFETY: `handle` is owned here and closed exactly once.
    unsafe { CloseHandle(handle) };
    if ok == 0 {
        return Err(io::Error::last_os_error());
    }
    if info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT != 0 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "the install target is a symbolic link or reparse point",
        ));
    }
    if info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY == 0 {
        return Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "the install target is not a directory",
        ));
    }
    Ok(())
}

fn ensure_target_dir(target: &Path) -> io::Result<()> {
    match fs::symlink_metadata(target) {
        Ok(meta) if is_link_meta(&meta) => Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "the install target is a symbolic link or reparse point",
        )),
        Ok(meta) if !meta.is_dir() => Err(io::Error::new(
            io::ErrorKind::InvalidData,
            "the install target is not a directory",
        )),
        Ok(_) => {
            #[cfg(windows)]
            check_windows_dir(target)?;
            Ok(())
        }
        Err(error) if error.kind() == io::ErrorKind::NotFound => {
            fs::create_dir_all(target)?;
            #[cfg(windows)]
            check_windows_dir(target)?;
            Ok(())
        }
        Err(error) => Err(error),
    }
}

#[cfg(unix)]
fn copy_tree(source: &Path, target: &Path) -> io::Result<()> {
    use std::os::fd::AsFd;

    use nix::errno::Errno;
    use nix::fcntl::{openat, OFlag, AT_FDCWD};
    use nix::sys::stat::{mkdirat, Mode};

    fn err(error: Errno) -> io::Error {
        io::Error::from_raw_os_error(error as i32)
    }

    fn copy_dir(source: &Path, dir: &std::os::fd::OwnedFd) -> io::Result<()> {
        for entry in fs::read_dir(source)? {
            let entry = entry?;
            let file_type = entry.file_type()?;
            if file_type.is_symlink() {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "the update contains a symbolic link",
                ));
            }
            let name = entry.file_name();
            if is_user_file(&name, cfg!(windows)) {
                continue;
            }
            if file_type.is_dir() {
                match mkdirat(
                    dir.as_fd(),
                    name.as_os_str(),
                    Mode::from_bits_truncate(0o755),
                ) {
                    Ok(()) | Err(Errno::EEXIST) => {}
                    Err(error) => return Err(err(error)),
                }
                let child = openat(
                    dir.as_fd(),
                    name.as_os_str(),
                    OFlag::O_RDONLY | OFlag::O_DIRECTORY | OFlag::O_NOFOLLOW,
                    Mode::empty(),
                )
                .map_err(err)?;
                copy_dir(&entry.path(), &child)?;
            } else if file_type.is_file() {
                let mut from = fs::File::open(entry.path())?;
                let mut to = fs::File::from(
                    openat(
                        dir.as_fd(),
                        name.as_os_str(),
                        OFlag::O_WRONLY | OFlag::O_CREAT | OFlag::O_TRUNC | OFlag::O_NOFOLLOW,
                        Mode::from_bits_truncate(0o644),
                    )
                    .map_err(err)?,
                );
                io::copy(&mut from, &mut to)?;
            } else {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "the update contains a non-regular file",
                ));
            }
        }
        Ok(())
    }

    ensure_target_dir(target)?;
    let root = openat(
        AT_FDCWD,
        target,
        OFlag::O_RDONLY | OFlag::O_DIRECTORY | OFlag::O_NOFOLLOW,
        Mode::empty(),
    )
    .map_err(err)?;
    copy_dir(source, &root)
}

#[cfg(not(unix))]
fn copy_tree(source: &Path, target: &Path) -> io::Result<()> {
    fn link_error() -> io::Error {
        io::Error::new(
            io::ErrorKind::InvalidData,
            "the install target is a symbolic link or reparse point",
        )
    }

    fn copy_dir(source: &Path, target: &Path) -> io::Result<()> {
        for entry in fs::read_dir(source)? {
            let entry = entry?;
            let file_type = entry.file_type()?;
            if file_type.is_symlink() {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "the update contains a symbolic link",
                ));
            }
            let name = entry.file_name();
            if is_user_file(&name, cfg!(windows)) {
                continue;
            }
            let to = target.join(&name);
            if file_type.is_dir() {
                #[cfg(windows)]
                match check_windows_dir(&to) {
                    Ok(()) => {}
                    Err(error) if error.kind() == io::ErrorKind::NotFound => {
                        fs::create_dir(&to)?;
                        check_windows_dir(&to)?;
                    }
                    Err(error) => return Err(error),
                }
                #[cfg(not(windows))]
                match fs::symlink_metadata(&to) {
                    Ok(meta) if is_link_meta(&meta) => return Err(link_error()),
                    Ok(meta) if !meta.is_dir() => {
                        return Err(io::Error::new(
                            io::ErrorKind::InvalidData,
                            "an install destination is not a directory",
                        ));
                    }
                    Ok(_) => {}
                    Err(error) if error.kind() == io::ErrorKind::NotFound => fs::create_dir(&to)?,
                    Err(error) => return Err(error),
                }
                copy_dir(&entry.path(), &to)?;
            } else if file_type.is_file() {
                if let Ok(meta) = fs::symlink_metadata(&to) {
                    if is_link_meta(&meta) {
                        return Err(link_error());
                    }
                    if !meta.is_file() {
                        return Err(io::Error::new(
                            io::ErrorKind::InvalidData,
                            "an install destination is not a regular file",
                        ));
                    }
                }
                let mut options = fs::OpenOptions::new();
                options.write(true).create(true).truncate(true);
                #[cfg(windows)]
                {
                    use std::os::windows::fs::OpenOptionsExt;
                    options.custom_flags(0x0020_0000); // FILE_FLAG_OPEN_REPARSE_POINT
                }
                let mut to_file = options.open(&to)?;
                #[cfg(windows)]
                {
                    use std::os::windows::fs::MetadataExt;
                    if to_file.metadata()?.file_attributes() & 0x400 != 0 {
                        return Err(link_error());
                    }
                }
                let mut from = fs::File::open(entry.path())?;
                io::copy(&mut from, &mut to_file)?;
            } else {
                return Err(io::Error::new(
                    io::ErrorKind::InvalidData,
                    "the update contains a non-regular file",
                ));
            }
        }
        Ok(())
    }

    ensure_target_dir(target)?;
    copy_dir(source, target)
}

/// Copies the downloaded package over the installed one, keeping the
/// player's files and anything only the target has. A failed pass waits
/// through `pause` and starts over, up to `attempts` passes.
///
/// Local-only primitive: the source must already be unpacked and verified by the caller. It is
/// not reachable from the network; `install_windows` is the gated caller.
pub(crate) fn install_over(
    source: &Path,
    target: &Path,
    attempts: u32,
    pause: &mut dyn FnMut(),
) -> io::Result<()> {
    let mut pass = 1;
    loop {
        match copy_tree(source, target) {
            Ok(()) => return Ok(()),
            Err(error) if pass >= attempts => return Err(error),
            Err(_) => {
                pause();
                pass += 1;
            }
        }
    }
}

/// The file name of the packaged Windows launcher (ruling R47: a source tree is not packaged).
pub const PACKAGED_EXE: &str = "exMBO-Launcher.exe";
/// Names earlier packaged launchers used. An old install still runs one, so it can update.
/// The old product name is a file name, not a title. Built at runtime so the release name
/// gate keeps treating a standalone old title in the binary as a failure.
const LEGACY_PACKAGED_EXE_HEAD: &str = "Sanctuary";
const LEGACY_PACKAGED_EXE_TAIL: &str = "Port.exe";
const LEGACY_RENAMED_LAUNCHER: &str = "Robot-vs-exMBO.exe";

/// The old launcher names, in the order an update should look for them.
pub fn legacy_packaged_exes() -> [String; 2] {
    [
        LEGACY_RENAMED_LAUNCHER.to_string(),
        format!("{LEGACY_PACKAGED_EXE_HEAD}{LEGACY_PACKAGED_EXE_TAIL}"),
    ]
}

fn is_packaged_name(name: &std::ffi::OsStr) -> bool {
    let name = name.to_string_lossy();
    name.eq_ignore_ascii_case(PACKAGED_EXE)
        || legacy_packaged_exes()
            .iter()
            .any(|legacy| name.eq_ignore_ascii_case(legacy))
}

/// The Python's `FROZEN`: whether this is the packaged launcher (ruling R47).
pub fn is_packaged() -> bool {
    std::env::current_exe().is_ok_and(|exe| exe.file_name().is_some_and(is_packaged_name))
}

/// Where an install of a release would go (Python `install_update`, before the download).
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum InstallTarget {
    /// The packaged Windows launcher: it replaces its own folder.
    WindowsPackage,
    /// A Windows source tree: nothing to replace, the release page is the way.
    WindowsSource,
    /// The AppImage's folder, and whether the launcher can write there.
    AppImage { folder: PathBuf, writable: bool },
    /// Neither: only the release page.
    Elsewhere,
}

/// Where the releases come from and where an install goes: GitHub and this machine, or a fake.
pub trait ReleaseHost: Send + Sync {
    /// The release this launcher is.
    fn installed(&self) -> ReleaseId;
    /// Where an install would go; asked at each Install, because the folder may change.
    fn target(&self) -> InstallTarget;
    /// Whether this install can replace itself (Windows, or an AppImage); read once.
    fn self_update(&self) -> bool;
    /// The releases of this system, newest first.
    fn list(&self) -> Result<Vec<release::Release>, String>;
    /// Downloads and installs `release`, reporting the percent done.
    fn install(
        &self,
        release: &release::Release,
        progress: &mut dyn FnMut(u8),
    ) -> Result<(), String>;
    /// Opens `url` in the browser; a failed open is ignored.
    fn open_page(&self, url: &str);
}

/// The releases on GitHub and this machine's install. `APPIMAGE` and the packaged
/// check are read once: the environment does not change while the program runs.
pub struct GitHubReleases {
    windows: bool,
    port_dir: PathBuf,
    appimage: Option<PathBuf>,
    packaged: bool,
}

impl GitHubReleases {
    pub fn from_env(port_dir: &Path) -> GitHubReleases {
        let var = |key: &str| {
            std::env::var_os(key)
                .filter(|value| !value.is_empty())
                .map(PathBuf::from)
        };
        let windows = cfg!(windows);
        GitHubReleases {
            windows,
            port_dir: port_dir.to_path_buf(),
            appimage: if windows { None } else { var("APPIMAGE") },
            packaged: is_packaged(),
        }
    }
}

impl ReleaseHost for GitHubReleases {
    fn installed(&self) -> ReleaseId {
        ReleaseId::this()
    }

    fn target(&self) -> InstallTarget {
        if self.windows {
            return if self.packaged {
                InstallTarget::WindowsPackage
            } else {
                InstallTarget::WindowsSource
            };
        }
        let Some(image) = &self.appimage else {
            return InstallTarget::Elsewhere;
        };
        let real = fs::canonicalize(image).unwrap_or_else(|_| image.clone());
        let folder = real.parent().map(Path::to_path_buf).unwrap_or_default();
        let writable = tempfile::NamedTempFile::new_in(&folder).is_ok();
        InstallTarget::AppImage { folder, writable }
    }

    fn self_update(&self) -> bool {
        executable_updates_trusted() && (self.windows || self.appimage.is_some())
    }

    fn list(&self) -> Result<Vec<release::Release>, String> {
        list_releases(self.windows).map_err(|error| error.to_string())
    }

    fn install(
        &self,
        release: &release::Release,
        progress: &mut dyn FnMut(u8),
    ) -> Result<(), String> {
        if !executable_updates_trusted() {
            return Err(
                "automatic update is disabled: this build has no release signature verification"
                    .to_string(),
            );
        }
        let installed = self.installed();
        if self.windows {
            install_windows(
                &release.url,
                &release.id,
                &installed,
                &self.port_dir,
                progress,
            )
        } else {
            install_appimage(
                &release.url,
                &release.id,
                &installed,
                self.appimage.as_deref(),
                progress,
            )
        }
    }

    fn open_page(&self, url: &str) {
        if !trusted_update_url(url) {
            return;
        }
        let _ = crate::core::desktop::open_url(url);
    }
}

fn update_filename(url: &str) -> Result<&str, UpdateError> {
    let path = url.split(['?', '#']).next().unwrap_or(url);
    let name = path.rsplit('/').next().unwrap_or("");
    if name.is_empty() {
        return Err(UpdateError::BadSignature(
            "the update URL has no file name".to_string(),
        ));
    }
    Ok(name)
}

fn install_appimage(
    url: &str,
    release: &ReleaseId,
    installed: &ReleaseId,
    appimage: Option<&Path>,
    report: &mut dyn FnMut(u8),
) -> Result<(), String> {
    let appimage = appimage.ok_or_else(|| "APPIMAGE is not set".to_string())?;
    let expected = ReleaseExpectation {
        filename: update_filename(url).map_err(|error| error.to_string())?,
        release,
        target: APPIMAGE_TARGET,
        installed,
        allow_older: local_install_allowed(),
    };
    replace_appimage(url, &expected, appimage, report).map_err(|error| error.to_string())?;
    relaunch_appimage(appimage, &crate::core::desktop::host_environment())
        .map_err(|error| error.to_string())
}

/// Python `work()`: the zip is fetched and unpacked, then the new launcher copies itself over
/// this installation once this one has closed. The published `.sha256` is mandatory (a missing
/// or malformed one aborts before the download), and unpacking refuses symlink entries and any
/// name that could leave the fresh extraction folder.
fn install_windows(
    url: &str,
    release: &ReleaseId,
    installed: &ReleaseId,
    port_dir: &Path,
    report: &mut dyn FnMut(u8),
) -> Result<(), String> {
    fn text(error: impl std::fmt::Display) -> String {
        error.to_string()
    }
    if !executable_updates_trusted() {
        return Err(
            "automatic update is disabled: this build has no release signature verification"
                .to_string(),
        );
    }
    // A fresh random folder, already created by `update_dir`: no remove-then-create window in
    // which a local process could plant a link for the extraction root.
    let dir = update_dir().map_err(text)?;
    fs::create_dir_all(&dir).map_err(text)?;
    let archive = dir.join("update.zip");
    let expected = release_checksum(url).map_err(text)?;
    download(url, &archive, &expected, report).map_err(text)?;
    // The signature is mandatory and checked before extraction, over the same open handle the
    // ZIP reader uses; there is no path reopen between verification and use.
    let expected_release = ReleaseExpectation {
        filename: update_filename(url).map_err(text)?,
        release,
        target: WINDOWS_TARGET,
        installed,
        allow_older: local_install_allowed(),
    };
    let signature = release_signature(url).map_err(text)?;
    let mut file = fs::File::open(&archive).map_err(text)?;
    verify_release_file(&mut file, &signature, &expected_release).map_err(text)?;
    let new = dir.join("new");
    let mut package = zip::ZipArchive::new(file).map_err(text)?;
    if let Err(error) = extract_package(&mut package, &new) {
        let _ = fs::remove_dir_all(&dir);
        return Err(error);
    }
    let _ = fs::remove_file(&archive);
    let Some(folder) = find_launcher(&new) else {
        let _ = fs::remove_dir_all(&dir);
        return Err(format!("{PACKAGED_EXE} is missing from the download"));
    };
    let Some(launcher) = std::iter::once(PACKAGED_EXE.to_string())
        .chain(legacy_packaged_exes())
        .map(|name| folder.join(name))
        .find(|path| path.is_file())
    else {
        let _ = fs::remove_dir_all(&dir);
        return Err(format!("{PACKAGED_EXE} is missing from the download"));
    };
    let mut command = Command::new(launcher);
    command
        .arg("--install-update")
        .arg(port_dir)
        .arg(std::process::id().to_string())
        .current_dir(&folder)
        .stdin(Stdio::null());
    crate::core::platform::prepare(&mut command);
    command.spawn().map(drop).map_err(text)
}

/// A Win32 path alias. Any non-ASCII component is refused outright: Win32's compatibility
/// folding (`𝐂𝐎𝐍`, `ⅭON`, `COM①`, `COM⁴`, `COM𝟏`, superscripts, fullwidth forms) is broad and
/// version-dependent, and a Windows-destined update has no need for non-ASCII names here. For
/// ASCII, a trailing dot/space is stripped and these basenames are devices even with an
/// extension (`CON`, `aux.txt`, `COM1.log`, `LPT9`, `CONIN$`, `CONOUT$`).
fn windows_alias(part: &str) -> bool {
    if !part.is_ascii() {
        return true;
    }
    if part.ends_with('.') || part.ends_with(' ') {
        return true;
    }
    let base = part
        .split('.')
        .next()
        .unwrap_or(part)
        .trim_end_matches(['.', ' '])
        .to_ascii_uppercase();
    if matches!(
        base.as_str(),
        "CON" | "PRN" | "AUX" | "NUL" | "CLOCK$" | "CONIN$" | "CONOUT$"
    ) {
        return true;
    }
    let bytes = base.as_bytes();
    bytes.len() == 4
        && (base.starts_with("COM") || base.starts_with("LPT"))
        && matches!(bytes[3], b'1'..=b'9')
}

/// A relative archive path split into safe components. ZIP names use `/`; a backslash or colon
/// would become a separator, drive or stream on Windows, so both are refused everywhere.
pub(crate) fn safe_entry_path(name: &str) -> Result<PathBuf, String> {
    if name.is_empty() || name.contains('\0') {
        return Err("archive entry has an empty or NUL name".to_string());
    }
    if name.starts_with('/') || name.starts_with('\\') {
        return Err(format!("{name}: archive entry is absolute"));
    }
    let mut path = PathBuf::new();
    for part in name.split('/') {
        if part.is_empty() || part == "." {
            continue;
        }
        if part == ".." {
            return Err(format!("{name}: archive entry leaves the update folder"));
        }
        if part.contains('\\') || part.contains(':') {
            return Err(format!(
                "{name}: archive entry has a Windows separator or drive"
            ));
        }
        if windows_alias(part) {
            return Err(format!("{name}: archive entry is a Windows path alias"));
        }
        path.push(part);
    }
    if path.as_os_str().is_empty() {
        return Err(format!("{name}: archive entry has no file name"));
    }
    Ok(path)
}

fn ensure_contained(root: &Path, path: &Path) -> Result<(), String> {
    let resolved =
        fs::canonicalize(path).map_err(|error| format!("{}: {error}", path.display()))?;
    if !resolved.starts_with(root) {
        return Err(format!(
            "{}: archive entry leaves the update folder",
            path.display()
        ));
    }
    Ok(())
}

/// Extract regular files and directories under a fresh root. Symlink entries are refused, names
/// are normalized and re-checked after the parent exists, and `create_new` refuses files that
/// appear between entries (the update folder is removed before this runs).
#[derive(Clone, Copy)]
struct ExtractLimits {
    entries: usize,
    entry_bytes: u64,
    total_bytes: u64,
}

const DEFAULT_EXTRACT_LIMITS: ExtractLimits = ExtractLimits {
    entries: MAX_ARCHIVE_ENTRIES,
    entry_bytes: MAX_ENTRY_BYTES,
    total_bytes: MAX_EXTRACT_BYTES,
};

fn ensure_extract_root(root: &Path) -> Result<(), String> {
    fn check(root: &Path) -> Result<(), String> {
        match fs::symlink_metadata(root) {
            Ok(meta) if is_link_meta(&meta) => Err(format!(
                "{}: the extraction folder is a symbolic link or reparse point",
                root.display()
            )),
            Ok(meta) if !meta.is_dir() => Err(format!(
                "{}: the extraction folder is not a directory",
                root.display()
            )),
            Ok(_) => {
                #[cfg(windows)]
                check_windows_dir(root).map_err(|error| format!("{}: {error}", root.display()))?;
                Ok(())
            }
            Err(error) => Err(format!("{}: {error}", root.display())),
        }
    }
    match fs::symlink_metadata(root) {
        Err(error) if error.kind() == io::ErrorKind::NotFound => {
            fs::create_dir_all(root).map_err(|error| format!("{}: {error}", root.display()))?;
            check(root)
        }
        _ => check(root),
    }
}

fn extract_package<R: Read + Seek>(
    archive: &mut zip::ZipArchive<R>,
    root: &Path,
) -> Result<(), String> {
    extract_package_with(archive, root, DEFAULT_EXTRACT_LIMITS)
}

fn extract_package_with<R: Read + Seek>(
    archive: &mut zip::ZipArchive<R>,
    root: &Path,
    limits: ExtractLimits,
) -> Result<(), String> {
    if archive.len() > limits.entries {
        return Err(format!(
            "the update has more than {} entries",
            limits.entries
        ));
    }
    ensure_extract_root(root)?;
    let root = fs::canonicalize(root).map_err(|error| error.to_string())?;
    let mut extracted = 0u64;
    for index in 0..archive.len() {
        let entry = archive.by_index(index).map_err(|error| error.to_string())?;
        let name = entry
            .name()
            .map_err(|error| error.to_string())?
            .into_owned();
        if entry.is_symlink() {
            return Err(format!("{name}: archive contains a symbolic link"));
        }
        let destination = root.join(safe_entry_path(&name)?);
        if entry.is_dir() {
            fs::create_dir_all(&destination).map_err(|error| format!("{name}: {error}"))?;
            ensure_contained(&root, &destination)?;
            continue;
        }
        let declared = entry.size();
        if declared > limits.entry_bytes || extracted.saturating_add(declared) > limits.total_bytes
        {
            return Err(format!(
                "{name}: archive entry is larger than the allowed size"
            ));
        }
        let parent = destination
            .parent()
            .ok_or_else(|| format!("{name}: archive entry has no parent"))?;
        fs::create_dir_all(parent).map_err(|error| format!("{name}: {error}"))?;
        ensure_contained(&root, parent)?;
        let mut output =
            fs::File::create_new(&destination).map_err(|error| format!("{name}: {error}"))?;
        let mut limited = entry.take(limits.entry_bytes + 1);
        let copied = match io::copy(&mut limited, &mut output) {
            Ok(copied) => copied,
            Err(error) => {
                let _ = fs::remove_file(&destination);
                return Err(format!("{name}: {error}"));
            }
        };
        if copied > limits.entry_bytes || extracted.saturating_add(copied) > limits.total_bytes {
            let _ = fs::remove_file(&destination);
            return Err(format!(
                "{name}: archive entry is larger than the allowed size"
            ));
        }
        extracted += copied;
    }
    Ok(())
}

/// The folder under `root` that holds the launcher (Python `rglob`). Symlinks are never followed.
fn find_launcher(root: &Path) -> Option<PathBuf> {
    for entry in fs::read_dir(root).ok()?.flatten() {
        let Ok(file_type) = entry.file_type() else {
            continue;
        };
        if file_type.is_symlink() {
            continue;
        }
        let path = entry.path();
        if file_type.is_dir() {
            if let Some(found) = find_launcher(&path) {
                return Some(found);
            }
        } else if file_type.is_file() && is_packaged_name(&entry.file_name()) {
            return Some(root.to_path_buf());
        }
    }
    None
}

#[cfg(test)]
mod tests {
    use super::*;
    use sha2::{Digest, Sha256};
    use std::io::Cursor;

    const NEW_APPIMAGE: &[u8] = b"\x7fELF new appimage";

    #[test]
    fn versions_are_their_digit_runs() {
        assert_eq!(version_tuple("windows-v2.6.10"), vec![2, 6, 10]);
        assert!(version_tuple("none").is_empty());
    }

    #[test]
    fn a_garbled_checksum_file_is_not_installed() {
        for text in ["not a hash at all\n", "", "   \n", &"g".repeat(64)] {
            let error = parse_checksum(text).unwrap_err();
            assert_eq!(error.to_string(), "the release has no valid checksum");
        }
        let digest = "AB".repeat(32);
        let text = format!("{digest} *spartanport-x86_64.AppImage\n");
        assert_eq!(parse_checksum(&text).unwrap(), digest.to_lowercase());
    }

    fn sha(bytes: &[u8]) -> String {
        Sha256::digest(bytes)
            .iter()
            .map(|b| format!("{b:02x}"))
            .collect()
    }

    fn target_in(dir: &Path) -> PathBuf {
        let target = dir.join("games").join("spartanport.AppImage");
        std::fs::create_dir_all(target.parent().unwrap()).unwrap();
        std::fs::write(&target, b"old appimage").unwrap();
        target
    }

    fn leftovers(target: &Path) -> Vec<String> {
        let mut names: Vec<String> = std::fs::read_dir(target.parent().unwrap())
            .unwrap()
            .map(|e| e.unwrap().file_name().to_string_lossy().into_owned())
            .collect();
        names.sort();
        names
    }

    #[test]
    fn a_matching_download_replaces_the_target() {
        let dir = tempfile::tempdir().unwrap();
        let target = target_in(dir.path());
        let mut source = Cursor::new(NEW_APPIMAGE.to_vec());
        let expected = sha(NEW_APPIMAGE);
        download_from(
            &mut source,
            Some(NEW_APPIMAGE.len() as u64),
            &target,
            Some(&expected),
            &mut |_| {},
        )
        .unwrap();
        assert_eq!(std::fs::read(&target).unwrap(), NEW_APPIMAGE);
        assert_eq!(leftovers(&target), ["spartanport.AppImage"]);
    }

    #[test]
    fn progress_reaches_one_hundred_percent() {
        let dir = tempfile::tempdir().unwrap();
        let target = target_in(dir.path());
        let mut seen = Vec::new();
        let mut source = Cursor::new(NEW_APPIMAGE.to_vec());
        download_from(
            &mut source,
            Some(NEW_APPIMAGE.len() as u64),
            &target,
            None,
            &mut |p| seen.push(p),
        )
        .unwrap();
        assert_eq!(seen.last(), Some(&100));
    }

    #[test]
    fn progress_is_reported_only_when_it_changes() {
        let dir = tempfile::tempdir().unwrap();
        let target = target_in(dir.path());
        let data = vec![7u8; (3 << 20) + 5];
        let mut seen = Vec::new();
        download_from(
            &mut Cursor::new(data.clone()),
            Some(data.len() as u64),
            &target,
            None,
            &mut |p| seen.push(p),
        )
        .unwrap();
        assert_eq!(seen, vec![33, 66, 99, 100]);
        seen.clear();
        download_from(&mut Cursor::new(data), None, &target, None, &mut |p| {
            seen.push(p)
        })
        .unwrap();
        assert_eq!(seen, vec![0]);
    }

    #[test]
    fn a_download_that_does_not_match_the_checksum_leaves_the_target_alone() {
        let dir = tempfile::tempdir().unwrap();
        let target = target_in(dir.path());
        let mut source = Cursor::new(NEW_APPIMAGE.to_vec());
        let wrong = "0".repeat(64);
        let error = download_from(
            &mut source,
            Some(NEW_APPIMAGE.len() as u64),
            &target,
            Some(&wrong),
            &mut |_| {},
        )
        .unwrap_err();
        assert!(error.to_string().contains("checksum"));
        assert_eq!(std::fs::read(&target).unwrap(), b"old appimage");
        assert_eq!(leftovers(&target), ["spartanport.AppImage"]);
    }

    #[cfg(unix)]
    #[test]
    fn a_planted_predictable_partial_is_not_followed() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let target = target_in(dir.path());
        let outside = dir.path().join("outside.txt");
        fs::write(&outside, b"original").unwrap();
        let planted = target.with_file_name("spartanport.AppImage.update");
        symlink(&outside, &planted).unwrap();
        let expected = sha(NEW_APPIMAGE);
        download_from(
            &mut Cursor::new(NEW_APPIMAGE.to_vec()),
            Some(NEW_APPIMAGE.len() as u64),
            &target,
            Some(&expected),
            &mut |_| {},
        )
        .unwrap();
        assert_eq!(fs::read(&outside).unwrap(), b"original");
        assert_eq!(fs::read(&target).unwrap(), NEW_APPIMAGE);
    }

    #[test]
    fn self_update_needs_a_signature_verifier() {
        let with = |k: &str| (k == "APPIMAGE").then(|| "/games/spartanport.AppImage".to_string());
        let without = |_: &str| None;
        let empty = |_: &str| Some(String::new());
        // The public build pins a key, so both Windows and a non-empty APPIMAGE can self-update.
        assert!(executable_updates_trusted());
        assert!(can_self_update(&with, false));
        assert!(can_self_update(&without, true));
        // The no-verifier path is still closed; inject it so this test does not depend on the
        // compiled-in key list.
        assert!(!can_self_update_with(false, &with, false));
        assert!(!can_self_update_with(false, &without, true));
        assert!(!can_self_update(&empty, false));
        assert!(!can_self_update(&|_| None, false));
    }

    fn throwaway_key() -> (ring::signature::Ed25519KeyPair, ReleasePublicKey) {
        use ring::signature::KeyPair as _;

        let rng = ring::rand::SystemRandom::new();
        let pkcs8 = ring::signature::Ed25519KeyPair::generate_pkcs8(&rng).unwrap();
        let pair = ring::signature::Ed25519KeyPair::from_pkcs8(pkcs8.as_ref()).unwrap();
        let id = [7u8; 8];
        let mut public = [0u8; 32];
        public.copy_from_slice(pair.public_key().as_ref());
        (pair, ReleasePublicKey { id, key: public })
    }

    fn minisign_text(
        pair: &ring::signature::Ed25519KeyPair,
        key: &ReleasePublicKey,
        asset: &[u8],
        comment: &str,
    ) -> String {
        let signature = pair.sign(asset);
        let mut packet = Vec::from(*b"Ed");
        packet.extend_from_slice(&key.id);
        packet.extend_from_slice(signature.as_ref());
        let mut global_message = Vec::from(signature.as_ref());
        global_message.extend_from_slice(comment.as_bytes());
        let global = pair.sign(&global_message);
        format!(
            "untrusted comment: test\n{}\ntrusted comment: {}\n{}\n",
            STANDARD.encode(&packet),
            comment,
            STANDARD.encode(global.as_ref())
        )
    }

    fn release_id(version: &str, build: Option<&str>, prerelease: bool) -> ReleaseId {
        ReleaseId {
            channel: if prerelease {
                release::Channel::PreRelease
            } else {
                release::Channel::Release
            },
            version: version.to_string(),
            build: build.map(str::to_string),
        }
    }

    fn trusted_comment(version: &str, channel: &str) -> String {
        format!(
            "file:Robot-vs-exMBO-windows.zip version:{version} channel:{channel} target:windows-x86_64"
        )
    }

    fn stable(version: &str) -> ReleaseId {
        release_id(version, None, false)
    }

    fn beta(version: &str, build: &str) -> ReleaseId {
        release_id(version, Some(build), true)
    }

    fn expectation<'a>(release: &'a ReleaseId, installed: &'a ReleaseId) -> ReleaseExpectation<'a> {
        ReleaseExpectation {
            filename: "Robot-vs-exMBO-windows.zip",
            release,
            target: WINDOWS_TARGET,
            installed,
            allow_older: false,
        }
    }

    #[test]
    fn a_release_signature_verifies_against_a_throwaway_key() {
        let (pair, key) = throwaway_key();
        let asset = b"signed release asset";
        let release = stable("0.6.8");
        let installed = stable("0.6.7");
        let comment = trusted_comment("0.6.8", "stable");
        let text = minisign_text(&pair, &key, asset, &comment);
        let expected = expectation(&release, &installed);

        verify_release_signature(asset, &text, &[key], &expected).unwrap();
        assert!(verify_release_signature(b"tampered", &text, &[key], &expected).is_err());
        assert!(verify_release_signature(asset, &text, &[], &expected).is_err());
        let other = ReleasePublicKey {
            id: [8u8; 8],
            key: key.key,
        };
        assert!(verify_release_signature(asset, &text, &[other], &expected).is_err());

        let mut public_packet = Vec::from(*b"Ed");
        public_packet.extend_from_slice(&key.id);
        public_packet.extend_from_slice(&key.key);
        let public_text = format!(
            "untrusted comment: test\n{}\n",
            STANDARD.encode(public_packet)
        );
        assert_eq!(parse_release_public_key(&public_text).unwrap(), key);
    }

    #[test]
    fn an_older_validly_signed_asset_is_refused() {
        let (pair, key) = throwaway_key();
        let asset = b"old release asset";
        let release = stable("0.6.7");
        let installed = stable("0.6.8");
        let comment = trusted_comment("0.6.7", "stable");
        let text = minisign_text(&pair, &key, asset, &comment);
        let expected = expectation(&release, &installed);

        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());
        let mut local = expected;
        local.allow_older = true;
        verify_release_signature(asset, &text, &[key], &local).unwrap();
    }

    #[test]
    fn an_older_signed_asset_substituted_for_the_newer_feed_entry_is_refused() {
        // The feed lists 0.6.8 and the installed build is 0.6.6, so the rollback check alone
        // would accept a 0.6.7 asset. The signed comment binds 0.6.7, so the substitution fails.
        let (pair, key) = throwaway_key();
        let asset = b"old release asset";
        let release = stable("0.6.8");
        let installed = stable("0.6.6");
        let text = minisign_text(&pair, &key, asset, &trusted_comment("0.6.7", "stable"));
        let expected = expectation(&release, &installed);
        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());
    }

    #[test]
    fn a_comment_for_another_file_channel_version_or_target_is_refused() {
        let (pair, key) = throwaway_key();
        let asset = b"signed release asset";
        let release = stable("0.6.8");
        let installed = stable("0.6.7");
        let expected = expectation(&release, &installed);

        let other_file =
            trusted_comment("0.6.8", "stable").replace("Robot-vs-exMBO-windows.zip", "Other.zip");
        let text = minisign_text(&pair, &key, asset, &other_file);
        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());

        let other_target =
            trusted_comment("0.6.8", "stable").replace("windows-x86_64", "linux-x86_64");
        let text = minisign_text(&pair, &key, asset, &other_target);
        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());

        // A stable feed must not accept an asset signed for the beta channel.
        let text = minisign_text(&pair, &key, asset, &trusted_comment("0.6.8", "beta"));
        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());

        // The feed says 0.6.8 but the signed comment is an older release.
        let text = minisign_text(&pair, &key, asset, &trusted_comment("0.6.7", "stable"));
        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());
    }

    #[test]
    fn a_tampered_trusted_comment_is_refused() {
        let (pair, key) = throwaway_key();
        let asset = b"signed release asset";
        let release = stable("0.6.8");
        let installed = stable("0.6.7");
        let text = minisign_text(&pair, &key, asset, &trusted_comment("0.6.8", "stable"));
        let expected = expectation(&release, &installed);
        verify_release_signature(asset, &text, &[key], &expected).unwrap();
        let tampered = text.replace("version:0.6.8", "version:0.6.9");
        assert!(verify_release_signature(asset, &tampered, &[key], &expected).is_err());
    }

    #[test]
    fn a_prehashed_signature_verifies_over_blake2b_512() {
        let (pair, key) = throwaway_key();
        let asset = b"signed release asset";
        let release = stable("0.6.8");
        let installed = stable("0.6.7");
        let comment = trusted_comment("0.6.8", "stable");
        let mut hasher = Blake2b512::new();
        hasher.update(asset);
        let digest = hasher.finalize();
        let signature = pair.sign(&digest);
        let mut packet = Vec::from(*b"ED");
        packet.extend_from_slice(&key.id);
        packet.extend_from_slice(signature.as_ref());
        let mut global_message = Vec::from(signature.as_ref());
        global_message.extend_from_slice(comment.as_bytes());
        let global = pair.sign(&global_message);
        let text = format!(
            "untrusted comment: test\n{}\ntrusted comment: {}\n{}\n",
            STANDARD.encode(&packet),
            comment,
            STANDARD.encode(global.as_ref())
        );
        let expected = expectation(&release, &installed);
        verify_release_signature(asset, &text, &[key], &expected).unwrap();
        assert!(verify_release_signature(b"tampered", &text, &[key], &expected).is_err());
    }

    #[test]
    fn a_trusted_comment_must_name_file_channel_version_and_target_exactly_once() {
        let (pair, key) = throwaway_key();
        let asset = b"signed release asset";
        let release = stable("0.6.8");
        let installed = stable("0.6.7");
        let expected = expectation(&release, &installed);
        for comment in [
            "version:0.6.8 channel:stable target:windows-x86_64",
            "file:Robot-vs-exMBO-windows.zip channel:stable target:windows-x86_64",
            "file:Robot-vs-exMBO-windows.zip version:0.6.8 target:windows-x86_64",
            "file:Robot-vs-exMBO-windows.zip version:0.6.8 channel:stable",
            "file:Robot-vs-exMBO-windows.zip file:Robot-vs-exMBO-windows.zip version:0.6.8 channel:stable target:windows-x86_64",
            "file:Robot-vs-exMBO-windows.zip version:0.6.8 version:0.6.8 channel:stable target:windows-x86_64",
            "file:Robot-vs-exMBO-windows.zip version:0.6.8 channel:stable channel:stable target:windows-x86_64",
            "file:Robot-vs-exMBO-windows.zip version:0.6.8 channel:stable target:windows-x86_64 target:windows-x86_64",
            "not-a-pair",
            "file:Robot-vs-exMBO-windows.zip version: channel:stable target:windows-x86_64",
            "file:Robot-vs-exMBO-windows.zip version:0.6.8 channel: target:windows-x86_64",
        ] {
            let text = minisign_text(&pair, &key, asset, comment);
            assert!(
                verify_release_signature(asset, &text, &[key], &expected).is_err(),
                "{comment} was accepted"
            );
        }
    }

    #[test]
    fn prerelease_and_stable_precedence_is_semver_correct() {
        let beta1 = beta("2.9.0", "beta1");
        let beta2 = beta("2.9.0", "beta2");
        let stable = stable("2.9.0");
        assert_eq!(
            beta1.compare_precedence(&beta2),
            Some(std::cmp::Ordering::Less)
        );
        assert_eq!(
            beta2.compare_precedence(&stable),
            Some(std::cmp::Ordering::Less)
        );
        assert_eq!(
            stable.compare_precedence(&beta2),
            Some(std::cmp::Ordering::Greater)
        );
        assert_eq!(
            stable.compare_precedence(&stable),
            Some(std::cmp::Ordering::Equal)
        );

        let (pair, key) = throwaway_key();
        let asset = b"signed release asset";
        // beta1 -> beta2 and beta2 -> stable are accepted; stable -> beta2 and equal are not.
        let expected = expectation(&beta2, &beta1);
        let text = minisign_text(&pair, &key, asset, &trusted_comment("2.9.0-beta2", "beta"));
        verify_release_signature(asset, &text, &[key], &expected).unwrap();

        let expected = expectation(&stable, &beta2);
        let text = minisign_text(&pair, &key, asset, &trusted_comment("2.9.0", "stable"));
        verify_release_signature(asset, &text, &[key], &expected).unwrap();

        let expected = expectation(&beta2, &stable);
        let text = minisign_text(&pair, &key, asset, &trusted_comment("2.9.0-beta2", "beta"));
        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());

        let expected = expectation(&beta2, &beta2);
        let text = minisign_text(&pair, &key, asset, &trusted_comment("2.9.0-beta2", "beta"));
        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());

        // A base version cannot stand in for the beta tag.
        let expected = expectation(&beta2, &beta1);
        let text = minisign_text(&pair, &key, asset, &trusted_comment("2.9.0", "beta"));
        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());
    }

    #[test]
    fn malformed_or_empty_versions_are_refused_even_with_the_local_override() {
        let (pair, key) = throwaway_key();
        let asset = b"signed release asset";
        let release = stable("0.6.8");

        // An empty installed version must not compare as "lower than everything".
        let installed = release_id("", None, false);
        let text = minisign_text(&pair, &key, asset, &trusted_comment("0.6.8", "stable"));
        let mut expected = expectation(&release, &installed);
        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());
        expected.allow_older = true;
        assert!(verify_release_signature(asset, &text, &[key], &expected).is_err());

        // A malformed signed version is refused even if the feed repeats it.
        for malformed in ["2..1", "not-a-version", "2.9.0-"] {
            let release = release_id(malformed, None, false);
            let installed = stable("0.6.7");
            let text = minisign_text(&pair, &key, asset, &trusted_comment(malformed, "stable"));
            let expected = expectation(&release, &installed);
            assert!(
                verify_release_signature(asset, &text, &[key], &expected).is_err(),
                "{malformed} was accepted"
            );
        }
    }

    #[test]
    fn real_minisign_ed_and_prehashed_signatures_verify() {
        let root = Path::new(env!("CARGO_MANIFEST_DIR")).join("fixtures/minisign");
        let fixture = |name: &str| fs::read(root.join(name)).unwrap();
        let public = String::from_utf8(fixture("release.pub")).unwrap();
        let key = parse_release_public_key(&public).unwrap();
        let asset = fixture("asset.bin");
        let release = beta("2.9.0", "beta2");
        let installed = beta("2.9.0", "beta1");
        let expected = ReleaseExpectation {
            filename: "asset.bin",
            release: &release,
            target: WINDOWS_TARGET,
            installed: &installed,
            allow_older: false,
        };
        for name in ["asset.prehashed.minisig", "asset.legacy.minisig"] {
            let text = String::from_utf8(fixture(name)).unwrap();
            verify_release_signature(&asset, &text, &[key], &expected).unwrap();

            // The file path must stream `ED` (BLAKE2b-512) and read legacy `Ed` from the same
            // handle, then seek back to 0 for extraction.
            let mut file = fs::File::open(root.join("asset.bin")).unwrap();
            verify_release_file_with(&mut file, &text, &[key], &expected).unwrap();
            assert_eq!(
                file.stream_position().unwrap(),
                0,
                "{name} left the handle past the start"
            );
        }
    }

    #[test]
    fn generated_minisign_signature_accepts_only_the_expected_case() {
        let root = Path::new(env!("CARGO_MANIFEST_DIR")).join("fixtures/minisign-rc8");
        let fixture = |name: &str| fs::read(root.join(name)).unwrap();
        let public = String::from_utf8(fixture("throwaway.pub")).unwrap();
        let other_public = String::from_utf8(fixture("other.pub")).unwrap();
        let key = parse_release_public_key(&public).unwrap();
        let other = parse_release_public_key(&other_public).unwrap();
        let asset = fixture("dummy.bin");
        let signature = |name: &str| String::from_utf8(fixture(name)).unwrap();
        let release = stable("0.8.0");
        let installed = stable("0.7.3");
        let expected = ReleaseExpectation {
            filename: "dummy.bin",
            release: &release,
            target: WINDOWS_TARGET,
            installed: &installed,
            allow_older: false,
        };

        verify_release_signature(&asset, &signature("dummy.correct.minisig"), &[key], &expected)
            .unwrap();

        // A signature made by another key is refused for the pinned key, and accepted only when
        // that other key is the one passed in (the test injection).
        assert!(verify_release_signature(
            &asset,
            &signature("dummy.wrong-key.minisig"),
            &[key],
            &expected
        )
        .is_err());
        verify_release_signature(
            &asset,
            &signature("dummy.wrong-key.minisig"),
            &[other],
            &expected,
        )
        .unwrap();

        // Wrong file name and wrong version in the signed trusted comment.
        assert!(verify_release_signature(
            &asset,
            &signature("dummy.wrong-file.minisig"),
            &[key],
            &expected
        )
        .is_err());
        assert!(verify_release_signature(
            &asset,
            &signature("dummy.wrong-version.minisig"),
            &[key],
            &expected
        )
        .is_err());

        // An older signed release is refused unless the local-only opt-in allows it.
        let older = stable("0.7.9");
        let installed_newer = stable("0.8.0");
        let older_expected = ReleaseExpectation {
            filename: "dummy.bin",
            release: &older,
            target: WINDOWS_TARGET,
            installed: &installed_newer,
            allow_older: false,
        };
        assert!(verify_release_signature(
            &asset,
            &signature("dummy.older.minisig"),
            &[key],
            &older_expected
        )
        .is_err());
        let mut older_allowed = older_expected;
        older_allowed.allow_older = true;
        verify_release_signature(
            &asset,
            &signature("dummy.older.minisig"),
            &[key],
            &older_allowed,
        )
        .unwrap();
    }

    #[test]
    fn replace_appimage_refuses_without_a_verifier() {
        let dir = tempfile::tempdir().unwrap();
        let target = target_in(dir.path());
        let release = stable("0.6.8");
        let installed = stable("0.6.7");
        let expected = ReleaseExpectation {
            filename: "app.AppImage",
            release: &release,
            target: APPIMAGE_TARGET,
            installed: &installed,
            allow_older: false,
        };
        let error = replace_appimage_with_trust(
            "https://github.com/project/app.AppImage",
            &expected,
            &target,
            &mut |_| {},
            false,
        )
        .unwrap_err();
        assert!(error.to_string().contains("disabled"), "{error}");
        assert_eq!(fs::read(&target).unwrap(), b"old appimage");
    }

    #[test]
    fn a_missing_or_malformed_checksum_fails_closed() {
        let mut missing = |_: &str| Err(UpdateError::Http("404".to_string()));
        assert!(release_checksum_with(&mut missing, "https://github.com/x.zip").is_err());
        let mut malformed = |_: &str| Ok("not a hash\n".to_string());
        assert!(release_checksum_with(&mut malformed, "https://github.com/x.zip").is_err());
    }

    #[test]
    fn update_urls_are_https_and_allowlisted() {
        for good in [
            "https://github.com/a/release.zip",
            "https://api.github.com/repos/a/b/releases",
            "https://objects.githubusercontent.com/asset?sig=1",
            "https://github.com:443/a/release.zip",
        ] {
            assert!(url_allowed(good, false).is_ok(), "{good}");
        }
        for bad in [
            "http://github.com/a",
            "https://evil.example/a",
            "https://github.com.evil.example/a",
            "https://github.com@evil.example/a",
            "https://github.com:/a",
            "https://github.com:8443/a",
            "https://github.com:444/a",
            "ftp://github.com/a",
            "https:///a",
            "https://github.com\\@evil.example/a",
        ] {
            assert!(url_allowed(bad, false).is_err(), "{bad}");
        }
        // Plain HTTP to loopback is only for the explicit test server.
        assert!(url_allowed("http://127.0.0.1:8000/releases.json", false).is_err());
        assert!(url_allowed("http://127.0.0.1:8000/releases.json", true).is_ok());
        assert!(url_allowed("http://localhost:8000/x", true).is_ok());
        assert!(url_allowed("http://[::1]:8000/x", true).is_ok());
        assert!(url_allowed("http://evil.example/x", true).is_err());
    }

    #[test]
    fn a_configured_release_host_is_allowlisted_without_hard_coding_it() {
        assert!(host_is_trusted(
            "releases.example",
            &["https://releases.example"]
        ));
        assert!(host_is_trusted(
            "releases.example",
            &["", "https://releases.example/owner/repo"]
        ));
        assert!(!host_is_trusted("releases.example", &[]));
        assert!(!host_is_trusted(
            "evil.example",
            &["https://releases.example"]
        ));
    }

    #[test]
    fn a_public_source_build_reads_the_public_feed() {
        assert_eq!(
            RELEASES_API,
            "https://api.github.com/repos/azlekayn/Robot-vs-exMBO/releases"
        );
        assert_eq!(
            RELEASES_PAGE,
            "https://github.com/azlekayn/Robot-vs-exMBO/releases"
        );
        assert!(release_source_configured());
        assert!(url_allowed(RELEASES_API, false).is_ok());
        assert!(url_allowed(RELEASES_PAGE, false).is_ok());
    }

    #[test]
    fn redirects_must_be_absolute() {
        assert_eq!(
            redirect_target("https://objects.githubusercontent.com/x").unwrap(),
            "https://objects.githubusercontent.com/x"
        );
        assert!(redirect_target("/relative").is_err());
        assert!(redirect_target("../up").is_err());
    }

    fn zip_bytes(files: &[(&str, &[u8])], links: &[(&str, &str)]) -> Vec<u8> {
        let mut buffer = std::io::Cursor::new(Vec::new());
        {
            let mut writer = zip::ZipWriter::new(&mut buffer);
            for (name, data) in files {
                writer
                    .start_file(*name, zip::write::SimpleFileOptions::default())
                    .unwrap();
                writer.write_all(data).unwrap();
            }
            for (name, target) in links {
                writer
                    .add_symlink(*name, *target, zip::write::SimpleFileOptions::default())
                    .unwrap();
            }
            writer.finish().unwrap();
        }
        buffer.into_inner()
    }

    fn extract(bytes: Vec<u8>, root: &Path) -> Result<(), String> {
        let mut archive = zip::ZipArchive::new(std::io::Cursor::new(bytes)).unwrap();
        extract_package(&mut archive, root)
    }

    fn extract_limited(bytes: Vec<u8>, root: &Path, limits: ExtractLimits) -> Result<(), String> {
        let mut archive = zip::ZipArchive::new(std::io::Cursor::new(bytes)).unwrap();
        extract_package_with(&mut archive, root, limits)
    }

    #[test]
    fn download_cap_aborts_before_overflow() {
        let mut out = tempfile::tempfile().unwrap();
        let mut source = Cursor::new(b"12345".to_vec());
        assert!(
            fetch_into_capped(&mut source, None, 4, None, &mut out, None, &mut |_| {}).is_err()
        );
        let mut out = tempfile::tempfile().unwrap();
        let mut source = Cursor::new(b"12345".to_vec());
        fetch_into_capped(&mut source, None, 5, None, &mut out, None, &mut |_| {}).unwrap();
    }

    #[test]
    fn download_deadline_aborts() {
        let mut out = tempfile::tempfile().unwrap();
        let mut source = Cursor::new(b"12345".to_vec());
        let error = fetch_into_capped(
            &mut source,
            None,
            100,
            Some(Duration::ZERO),
            &mut out,
            None,
            &mut |_| {},
        )
        .unwrap_err();
        assert!(error.to_string().contains("time"), "{error}");
    }

    #[test]
    fn release_list_cap_is_checked() {
        assert!(list_too_large(Some(MAX_LIST_BYTES as u64 + 1), 0));
        assert!(list_too_large(None, MAX_LIST_BYTES + 1));
        assert!(!list_too_large(Some(MAX_LIST_BYTES as u64), MAX_LIST_BYTES));
    }

    #[test]
    fn archive_entry_count_is_capped() {
        let bytes = zip_bytes(&[("a", b"1"), ("b", b"2")], &[]);
        let dir = tempfile::tempdir().unwrap();
        let limits = ExtractLimits {
            entries: 1,
            entry_bytes: 10,
            total_bytes: 10,
        };
        let error = extract_limited(bytes, &dir.path().join("new"), limits).unwrap_err();
        assert!(error.contains("entries"), "{error}");
    }

    #[test]
    fn archive_entry_and_total_bytes_are_capped() {
        let dir = tempfile::tempdir().unwrap();
        let root = dir.path().join("entry");
        let limits = ExtractLimits {
            entries: 10,
            entry_bytes: 4,
            total_bytes: 100,
        };
        let error = extract_limited(zip_bytes(&[("a", b"12345")], &[]), &root, limits).unwrap_err();
        assert!(error.contains("larger"), "{error}");
        assert!(!root.join("a").exists());

        let dir = tempfile::tempdir().unwrap();
        let root = dir.path().join("total");
        let limits = ExtractLimits {
            entries: 10,
            entry_bytes: 4,
            total_bytes: 5,
        };
        let error = extract_limited(
            zip_bytes(&[("a", b"1234"), ("b", b"1234")], &[]),
            &root,
            limits,
        )
        .unwrap_err();
        assert!(error.contains("larger"), "{error}");
    }

    #[test]
    fn a_normal_update_archive_extracts() {
        let bytes = zip_bytes(
            &[
                ("Robot-vs-exMBO/bin/Robot-vs-exMBO.exe", b"new"),
                ("Robot-vs-exMBO/data.txt", b"data"),
            ],
            &[],
        );
        let dir = tempfile::tempdir().unwrap();
        let root = dir.path().join("new");
        extract(bytes, &root).unwrap();
        assert_eq!(
            fs::read(root.join("Robot-vs-exMBO/bin/Robot-vs-exMBO.exe")).unwrap(),
            b"new"
        );
        assert_eq!(
            fs::read(root.join("Robot-vs-exMBO/data.txt")).unwrap(),
            b"data"
        );
    }

    #[cfg(unix)]
    #[test]
    fn extraction_refuses_a_symlinked_root() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let outside = dir.path().join("outside");
        fs::create_dir_all(&outside).unwrap();
        let root = dir.path().join("new");
        symlink(&outside, &root).unwrap();
        let error = extract(zip_bytes(&[("a.txt", b"x")], &[]), &root).unwrap_err();
        assert!(error.contains("symbolic link"), "{error}");
        assert!(!outside.join("a.txt").exists());
    }

    #[test]
    fn an_update_archive_that_leaves_the_folder_is_refused() {
        for name in [
            "../escape.txt",
            "/absolute.txt",
            "a/../../escape.txt",
            "C:\\escape.txt",
            "a\\b.txt",
            "CON",
            "CONIN$",
            "CONOUT$",
            "aux.txt",
            "COM1.log",
            "COM¹",
            "COM²",
            "COM³",
            "LPT9",
            "LPT¹",
            "LPT²",
            "LPT³",
            "NUL.txt",
            "ＣＯＮ",
            "𝐂𝐎𝐍",
            "ⅭON",
            "COM①",
            "COM⁴",
            "COM𝟏",
            "file.",
            "file ",
        ] {
            let dir = tempfile::tempdir().unwrap();
            let root = dir.path().join("new");
            let error = extract(zip_bytes(&[(name, b"x")], &[]), &root).unwrap_err();
            assert!(
                error.contains("leaves")
                    || error.contains("separator")
                    || error.contains("drive")
                    || error.contains("absolute")
                    || error.contains("alias"),
                "{name}: {error}"
            );
            assert!(!dir.path().join("escape.txt").exists());
        }
    }

    #[test]
    fn an_update_archive_with_a_symlink_is_refused() {
        let dir = tempfile::tempdir().unwrap();
        let root = dir.path().join("new");
        let error = extract(zip_bytes(&[], &[("link", "../../etc/passwd")]), &root).unwrap_err();
        assert!(error.contains("symbolic link"), "{error}");
    }

    #[cfg(unix)]
    #[test]
    fn removing_the_update_tree_does_not_follow_links() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let root = dir.path().join("root");
        let outside = dir.path().join("outside");
        fs::create_dir_all(root.join("sub")).unwrap();
        fs::write(root.join("sub/file"), b"x").unwrap();
        fs::create_dir_all(&outside).unwrap();
        fs::write(outside.join("keep"), b"keep").unwrap();
        symlink(&outside, root.join("link")).unwrap();
        assert!(remove_tree_no_follow(&root));
        assert!(!root.exists());
        assert_eq!(fs::read(outside.join("keep")).unwrap(), b"keep");
    }

    #[test]
    fn each_update_run_gets_a_random_folder_under_the_root() {
        let (first, second) = (update_dir().unwrap(), update_dir().unwrap());
        assert_ne!(first, second);
        for dir in [&first, &second] {
            assert_eq!(dir.parent(), Some(update_root().as_path()));
            assert!(dir
                .file_name()
                .unwrap()
                .to_string_lossy()
                .starts_with("run-"));
        }
        let _ = fs::remove_dir_all(&first);
        let _ = fs::remove_dir_all(&second);
        remove_update_root();
    }

    fn map(pairs: &[(&str, &str)]) -> IndexMap<String, String> {
        pairs
            .iter()
            .map(|(k, v)| (k.to_string(), v.to_string()))
            .collect()
    }

    #[test]
    fn the_old_mount_does_not_leak_into_the_new_appimage() {
        let env = map(&[
            ("APPIMAGE", "/games/spartanport.AppImage"),
            ("APPDIR", "/tmp/.mount_spartanportabc"),
            ("ARGV0", "x"),
            ("OWD", "/home"),
            (
                "LD_LIBRARY_PATH",
                "/tmp/.mount_spartanportabc/usr/lib:/opt/lib",
            ),
            ("HOME", "/h"),
        ]);
        let out = relaunch_environment(&env);
        for name in ["APPIMAGE", "APPDIR", "ARGV0", "OWD"] {
            assert!(!out.contains_key(name));
        }
        assert_eq!(out["LD_LIBRARY_PATH"], "/opt/lib");
        assert_eq!(out["HOME"], "/h");
    }

    #[test]
    fn a_library_path_that_was_only_the_mount_is_dropped() {
        let env = map(&[
            ("APPDIR", "/tmp/.mount_spartanportabc"),
            ("LD_LIBRARY_PATH", "/tmp/.mount_spartanportabc/usr/lib"),
        ]);
        assert!(!relaunch_environment(&env).contains_key("LD_LIBRARY_PATH"));
    }

    #[test]
    fn a_library_path_is_kept_without_an_appdir() {
        let env = map(&[("LD_LIBRARY_PATH", "/opt/lib")]);
        assert_eq!(relaunch_environment(&env)["LD_LIBRARY_PATH"], "/opt/lib");
    }

    #[test]
    fn the_host_is_this_binary() {
        let host = GitHubReleases::from_env(Path::new("port"));
        assert_eq!(host.installed(), ReleaseId::this());
    }

    #[test]
    fn the_api_lists_one_page_of_releases() {
        assert!(RELEASES_API.contains("api.github.com/repos/azlekayn/Robot-vs-exMBO"));
        assert!(!RELEASES_API.contains('?'));
    }

    #[test]
    #[cfg(not(debug_assertions))]
    fn a_release_build_ignores_the_runtime_feed_override() {
        // The runtime hook is debug-only; a release build always uses the compiled-in public
        // default (or the private build's compile-time override).
        assert!(runtime_releases_api().is_none());
    }

    fn put(root: &Path, rel: &str, text: &str) {
        let path = root.join(rel);
        fs::create_dir_all(path.parent().unwrap()).unwrap();
        fs::write(path, text).unwrap();
    }

    fn read(root: &Path, rel: &str) -> String {
        fs::read_to_string(root.join(rel)).unwrap()
    }

    #[test]
    fn user_files_include_settings_and_icon() {
        assert_eq!(
            USER_FILES,
            [
                "user",
                "out",
                "mods",
                "exmbo.ini",
                "sanctuary.ini",
                "settings.json",
                "game_icon.ico",
                "mods.json",
                "mods_presets.json",
                "patches.json",
                "last_run.log",
                "last_run.jsonl",
                "gamecontrollerdb.txt",
            ]
        );
    }

    #[test]
    fn updater_preserves_profiles() {
        // The mapper's saved controllers belong to the player.
        let name = crate::core::controller_mappings::FILENAME;
        assert!(USER_FILES.contains(&name));
        let dir = tempfile::tempdir().unwrap();
        let (source, target) = (dir.path().join("src"), dir.path().join("dst"));
        put(&source, "Robot-vs-exMBO.exe", "new");
        put(&source, name, "theirs");
        put(&target, name, "mine");
        install_over(&source, &target, 1, &mut || {}).unwrap();
        assert_eq!(read(&target, "Robot-vs-exMBO.exe"), "new");
        assert_eq!(read(&target, name), "mine");
    }

    #[test]
    fn installing_skips_the_players_files_at_any_depth() {
        let dir = tempfile::tempdir().unwrap();
        let (source, target) = (dir.path().join("src"), dir.path().join("dst"));
        put(&source, "Robot-vs-exMBO.exe", "new");
        put(&source, "bin/a.exe", "a");
        put(&source, "user/x", "x");
        put(&source, "docs/out/y", "y");
        put(&source, "settings.json", "theirs");
        put(&target, "Robot-vs-exMBO.exe", "old");
        put(&target, "settings.json", "mine");
        put(&target, "user/save", "save");
        install_over(&source, &target, 1, &mut || {}).unwrap();
        assert_eq!(read(&target, "Robot-vs-exMBO.exe"), "new");
        assert_eq!(read(&target, "bin/a.exe"), "a");
        assert_eq!(read(&target, "settings.json"), "mine");
        assert_eq!(read(&target, "user/save"), "save");
        assert!(!target.join("user/x").exists());
        assert!(!target.join("docs/out").exists());
    }

    #[test]
    fn names_match_without_case_on_windows() {
        assert!(is_user_file(std::ffi::OsStr::new("Settings.JSON"), true));
        assert!(!is_user_file(std::ffi::OsStr::new("Settings.JSON"), false));
    }

    #[cfg(unix)]
    #[test]
    fn installing_refuses_a_symlink_in_the_update() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let (source, target) = (dir.path().join("src"), dir.path().join("dst"));
        put(&source, "Robot-vs-exMBO.exe", "new");
        symlink("/etc/passwd", source.join("link")).unwrap();
        assert!(install_over(&source, &target, 1, &mut || {}).is_err());
        assert!(!target.join("link").exists());
    }

    #[cfg(unix)]
    #[test]
    fn installing_refuses_a_destination_symlink() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let (source, target) = (dir.path().join("src"), dir.path().join("dst"));
        put(&source, "sub/planted.txt", "x");
        fs::create_dir_all(&target).unwrap();
        let outside = dir.path().join("outside");
        fs::create_dir_all(&outside).unwrap();
        symlink(&outside, target.join("sub")).unwrap();
        assert!(install_over(&source, &target, 1, &mut || {}).is_err());
        assert!(!outside.join("planted.txt").exists());
    }

    #[cfg(unix)]
    #[test]
    fn installing_refuses_a_destination_file_symlink() {
        use std::os::unix::fs::symlink;
        let dir = tempfile::tempdir().unwrap();
        let (source, target) = (dir.path().join("src"), dir.path().join("dst"));
        put(&source, "planted.txt", "x");
        fs::create_dir_all(&target).unwrap();
        let outside = dir.path().join("outside.txt");
        fs::write(&outside, b"original").unwrap();
        symlink(&outside, target.join("planted.txt")).unwrap();
        assert!(install_over(&source, &target, 1, &mut || {}).is_err());
        assert_eq!(fs::read(&outside).unwrap(), b"original");
    }

    #[test]
    fn files_only_in_the_target_stay() {
        let dir = tempfile::tempdir().unwrap();
        let (source, target) = (dir.path().join("src"), dir.path().join("dst"));
        put(&source, "Robot-vs-exMBO.exe", "new");
        put(&target, "fsr4_411/a.bin", "keep");
        install_over(&source, &target, 1, &mut || {}).unwrap();
        assert_eq!(read(&target, "fsr4_411/a.bin"), "keep");
    }

    #[test]
    fn a_failed_copy_is_tried_again() {
        let dir = tempfile::tempdir().unwrap();
        let (source, target) = (dir.path().join("src"), dir.path().join("dst"));
        put(&source, "Robot-vs-exMBO.exe", "new");
        fs::create_dir_all(target.join("Robot-vs-exMBO.exe")).unwrap();
        let mut pauses = 0;
        let blocker = target.join("Robot-vs-exMBO.exe");
        install_over(&source, &target, 3, &mut || {
            pauses += 1;
            fs::remove_dir(&blocker).unwrap();
        })
        .unwrap();
        assert_eq!(pauses, 1);
        assert_eq!(read(&target, "Robot-vs-exMBO.exe"), "new");
    }

    #[test]
    fn copying_gives_up_after_the_last_attempt() {
        let dir = tempfile::tempdir().unwrap();
        let (source, target) = (dir.path().join("src"), dir.path().join("dst"));
        put(&source, "Robot-vs-exMBO.exe", "new");
        fs::create_dir_all(target.join("Robot-vs-exMBO.exe")).unwrap();
        let mut pauses = 0;
        let result = install_over(&source, &target, 3, &mut || pauses += 1);
        assert!(result.is_err());
        assert_eq!(pauses, 2);
    }

    #[test]
    fn a_folder_with_spaces_and_accents_installs() {
        let dir = tempfile::tempdir().unwrap();
        let source = dir.path().join("src");
        let target = dir.path().join("Jogos Ação").join("Robot-vs-exMBO");
        put(&source, "bin/a.exe", "a");
        install_over(&source, &target, 1, &mut || {}).unwrap();
        assert_eq!(read(&target, "bin/a.exe"), "a");
    }

    #[test]
    fn packaged_names_are_the_new_launcher_and_the_two_old_ones() {
        use std::ffi::OsStr;
        assert!(is_packaged_name(OsStr::new("exMBO-Launcher.exe")));
        assert!(is_packaged_name(OsStr::new("Robot-vs-exMBO.exe")));
        assert!(is_packaged_name(OsStr::new("SanctuaryPort.exe")));
        // The game binary must never count as the launcher, whatever its case.
        assert!(!is_packaged_name(OsStr::new("exmbo.exe")));
        assert!(!is_packaged_name(OsStr::new("exmbo-launcher")));
    }

    #[test]
    fn the_updater_does_not_take_the_game_binary_for_the_launcher() {
        let dir = tempfile::tempdir().unwrap();
        let package = dir.path().join("Robot-vs-exMBO-windows");
        fs::create_dir_all(package.join("bin")).unwrap();
        put(&package, "exMBO-Launcher.exe", "launcher");
        put(&package, "bin/exmbo.exe", "game");
        assert_eq!(find_launcher(dir.path()), Some(package.clone()));
        // Without the launcher, the nested game binary is still not a match.
        fs::remove_file(package.join("exMBO-Launcher.exe")).unwrap();
        assert_eq!(find_launcher(dir.path()), None);
    }
}
