//! One ZIP for a bug report: net-diag sessions, the last run/crash log and BUILD-INFO.
//!
//! The net-diag JSONL already carries only salted aliases and counters. The run/crash logs do
//! not: before they enter the ZIP their home path, other private paths, hostnames,
//! NPID/account, tokens/passwords, room codes, URL userinfo and IP addresses are replaced. An
//! IP keeps its network class (`LAN`, `internet`, `local`) so the report still says which kind
//! of peer was involved. Inputs are opened without following links, only regular files are read,
//! and every read has a byte cap.

#[cfg(not(unix))]
use std::fs::OpenOptions;
use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};

use chrono::Local;
use sha2::{Digest, Sha256};
use zip::write::SimpleFileOptions;
use zip::{CompressionMethod, ZipWriter};

use crate::core::build_info::BuildInfo;
use crate::core::paths::{legacy_root_name, legacy_user_dirs, Paths};
use crate::core::platform;
use crate::core::store::Store;

/// Newest net-diag sessions in one bundle.
const MAX_NET_FILES: usize = 4;
/// The whole net-diag part of the bundle.
const MAX_NET_BYTES: u64 = 24 * 1024 * 1024;
/// One net-diag session is kept whole up to this size. It covers the runtime's 20 MiB session
/// cap plus the final `capped`/`session_end` records. A larger session contributes a bounded
/// tail with a JSONL truncation marker, so the end of the match is never lost.
const MAX_NET_FILE_BYTES: u64 = 21 * 1024 * 1024;
/// One run/crash log contributes at most this much: its tail.
const MAX_LOG_BYTES: u64 = 8 * 1024 * 1024;
const MAX_BUILD_BYTES: u64 = 1024 * 1024;
const MAX_ENTRIES: usize = 32;

/// Values that must never leave the machine, collected before the generic patterns run.
///
/// The launcher knows the install paths, the OS identity and the player's own settings; replacing
/// those exact strings first is stronger than guessing at log formats. Variants cover `/` and
/// `\`, JSON-escaped `\\`, and case differences.
#[derive(Debug, Clone, Default)]
pub struct KnownValues {
    values: Vec<String>,
    /// The player's own names and online ids. They become stable `player-N` pseudonyms instead
    /// of a bare `<redacted>`, so two lines about the same player stay recognisably linked.
    identities: Vec<String>,
}

impl KnownValues {
    pub fn from_values<I, S>(values: I) -> Self
    where
        I: IntoIterator<Item = S>,
        S: AsRef<str>,
    {
        Self::from_values_and_identities(values, std::iter::empty::<&str>())
    }

    pub fn from_values_and_identities<I, S, J, T>(values: I, identities: J) -> Self
    where
        I: IntoIterator<Item = S>,
        S: AsRef<str>,
        J: IntoIterator<Item = T>,
        T: AsRef<str>,
    {
        let mut out: Vec<String> = Vec::new();
        for value in values {
            let value = value.as_ref().trim();
            if value.len() < 3 || is_placeholder(value) {
                continue;
            }
            for variant in value_variants(value) {
                if !out.iter().any(|seen| seen.eq_ignore_ascii_case(&variant)) {
                    out.push(variant);
                }
            }
        }
        let identities = identity_variants(identities);
        // A player name that is also an OS user name must go through the pseudonym pass, not
        // be swallowed as a generic private value.
        out.retain(|value| !identities.iter().any(|id| value.eq_ignore_ascii_case(id)));
        // Longest first: a full path is replaced before a shorter part of it.
        out.sort_by_key(|value| std::cmp::Reverse(value.len()));
        Self {
            values: out,
            identities,
        }
    }

    /// The player names and online ids the launcher knows, for pseudonymisation.
    pub fn identity_values(&self) -> &[String] {
        &self.identities
    }

    /// The values a normal Collect logs run can know from the launcher's own state.
    pub fn from_runtime(paths: &Paths, store: &Store, user_dir: &Path) -> Self {
        let mut values: Vec<String> = Vec::new();
        let mut identities: Vec<String> = Vec::new();
        if let Some(home) = platform::home(&|key| std::env::var(key).ok()) {
            push_runtime_path(&mut values, &home);
        }
        for path in [
            &paths.port_dir,
            &paths.data_dir,
            user_dir,
            paths.secret_dir(),
        ] {
            push_runtime_path(&mut values, path);
        }
        // Pre-migration logs may name the old folder; redact it too.
        for old in legacy_user_dirs(user_dir) {
            push_runtime_path(&mut values, &old);
        }
        // Player names and online ids are pseudonymised, not replaced wholesale: a player keeps
        // the same `player-N` label across every file in one bundle.
        for key in ["player_name", "npid", "shadnet_npid", "np_account"] {
            identities.push(store.text(key));
        }
        for key in [
            "room_code",
            "trophy_key",
            "online_server",
            "web_server",
            "shadnet_server",
        ] {
            values.push(store.text(key));
        }
        for key in ["USER", "USERNAME", "LOGNAME", "NAME"] {
            if let Ok(value) = std::env::var(key) {
                push_name_parts(&mut values, &value);
            }
        }
        for key in ["EXMBO_PLAYER_NAME", "SANCTUARY_PLAYER_NAME"] {
            if let Ok(value) = std::env::var(key) {
                identities.push(value);
            }
        }
        for key in ["EXMBO_NP_ACCOUNT", "SANCTUARY_NP_ACCOUNT"] {
            if let Ok(value) = std::env::var(key) {
                identities.push(value);
            }
        }
        if let Ok(host) = std::env::var("HOSTNAME") {
            values.push(host);
        }
        #[cfg(unix)]
        {
            if let Ok(host) = fs::read_to_string("/etc/hostname") {
                values.push(host.trim().to_string());
            }
            if let Ok(Some(user)) = nix::unistd::User::from_uid(nix::unistd::getuid()) {
                push_name_parts(&mut values, &user.name);
                push_name_parts(&mut values, &user.gecos.to_string_lossy());
            }
        }
        #[cfg(windows)]
        if let Ok(host) = std::env::var("COMPUTERNAME") {
            values.push(host);
        }
        for host in saveserv_hosts(&paths.data_dir) {
            values.push(host);
        }
        Self::from_values_and_identities(values, identities)
    }

    /// Replace every known value, case-insensitively for ASCII, wherever it appears.
    ///
    /// Values are matched as whole words, so a short player name cannot redact the inside of
    /// `space`/`maximum`. A configured value under four characters is replaced only next to a
    /// `name=`, `player=` or `npid=` key, never in free text.
    pub fn apply(&self, text: &str) -> String {
        let mut out = text.to_string();
        for value in &self.values {
            out = if value.chars().count() < 4 {
                replace_after_short_key(&out, value, "<redacted>")
            } else {
                replace_word(&out, value, "<redacted>")
            };
        }
        out
    }

    /// Is `token` exactly one of the known values? A bare ungrouped room code is otherwise
    /// indistinguishable from an ordinary 12-letter word.
    pub fn covers_token(&self, token: &str) -> bool {
        self.values
            .iter()
            .any(|value| value.eq_ignore_ascii_case(token))
    }
}

fn push_name_parts(values: &mut Vec<String>, name: &str) {
    let name = name.trim();
    if !name.is_empty() {
        values.push(name.to_string());
    }
    for part in name.split_whitespace().chain(
        name.split(['\\', '/'])
            .filter(|part| !part.trim().is_empty()),
    ) {
        values.push(part.trim().to_string());
    }
}

/// A path under a user profile keeps its readable tail: `redact_users_paths` replaces only the
/// account name, so adding the whole path here would hide the folders the report is about. A
/// path outside a profile is still replaced as one private value.
fn push_runtime_path(values: &mut Vec<String>, path: &Path) {
    let Some(text) = path.to_str() else {
        return;
    };
    if is_user_profile_path(text) {
        return;
    }
    values.push(text.to_string());
}

fn is_user_profile_path(text: &str) -> bool {
    let lower = text.to_ascii_lowercase();
    // A `users` folder between two separators (`C:\Users\x`, `/Users/x`). Matched by component
    // rather than a "/users/" literal, so the release binary carries no string that the
    // build's host-path check (packaging/deck/launcher-path-check.py) would flag.
    let parts: Vec<&str> = lower.split(['/', '\\']).collect();
    if parts.len() > 2 && parts[1..parts.len() - 1].contains(&"users") {
        return true;
    }
    [
        "%userprofile%",
        "%appdata%",
        "%localappdata%",
    ]
    .iter()
    .any(|marker| lower.contains(marker))
}

fn identity_variants<I, S>(identities: I) -> Vec<String>
where
    I: IntoIterator<Item = S>,
    S: AsRef<str>,
{
    let mut out = Vec::new();
    for value in identities {
        let value = value.as_ref().trim();
        if value.len() < 2 || is_placeholder(value) {
            continue;
        }
        if !out
            .iter()
            .any(|seen: &String| seen.eq_ignore_ascii_case(value))
        {
            out.push(value.to_string());
        }
    }
    out
}

fn is_placeholder(value: &str) -> bool {
    matches!(
        value.to_ascii_lowercase().as_str(),
        "" | "auto" | "true" | "false" | "off" | "on" | "none" | "localhost" | "0.0.0.0"
    ) || (value.chars().all(|ch| ch.is_ascii_digit()) && value.len() < 4)
}

/// One identity label per distinct player name/online id, stable for a whole bundle.
///
/// The launcher's own names are seeded first (all of them as one player), then friend/peer names
/// and ids found in the logs. Two values joined by `link` (a name and the account id printed with
/// it) share one label. Values are matched case-insensitively and as whole words.
#[derive(Debug, Default)]
struct Pseudonyms {
    entries: Vec<IdentityEntry>,
    parent: Vec<usize>,
}

#[derive(Debug)]
struct IdentityEntry {
    key: String,
    group: usize,
    /// Found in a name/ID context, so a short value may be replaced as a whole word too.
    confident: bool,
}

impl Pseudonyms {
    fn from_seeds(seeds: &[String]) -> Self {
        let mut map = Self::default();
        let mut first = None;
        for seed in seeds {
            let Some(group) = map.see(seed, false) else {
                continue;
            };
            match first {
                Some(first) => map.union(first, group),
                None => first = Some(group),
            }
        }
        map
    }

    fn see(&mut self, value: &str, confident: bool) -> Option<usize> {
        let value = value.trim();
        if value.len() < 2 || is_placeholder(value) {
            return None;
        }
        let key = value.to_ascii_lowercase();
        if let Some(entry) = self.entries.iter_mut().find(|entry| entry.key == key) {
            entry.confident |= confident;
            return Some(entry.group);
        }
        let group = self.parent.len();
        self.parent.push(group);
        self.entries.push(IdentityEntry {
            key,
            group,
            confident,
        });
        Some(group)
    }

    fn link(&mut self, left: &str, right: &str) {
        let (Some(left), Some(right)) = (self.see(left, true), self.see(right, true)) else {
            return;
        };
        self.union(left, right);
    }

    fn union(&mut self, left: usize, right: usize) {
        let left = self.root(left);
        let right = self.root(right);
        if left != right {
            self.parent[right] = left;
        }
    }

    fn root(&self, group: usize) -> usize {
        let mut group = group;
        while self.parent.get(group).copied().unwrap_or(group) != group {
            group = self.parent[group];
        }
        group
    }

    fn labels(&self) -> Vec<(String, String, bool)> {
        let mut labels: Vec<(String, String, bool)> = self
            .entries
            .iter()
            .map(|entry| {
                (
                    entry.key.clone(),
                    format!("player-{}", self.root(entry.group) + 1),
                    entry.confident,
                )
            })
            .collect();
        labels.sort_by_key(|(value, _, _)| std::cmp::Reverse(value.len()));
        labels
    }

    /// Replace every identity with a private-use marker. The marker is resolved to `player-N`
    /// only after the path/secret passes, so a known value or a short name cannot match inside
    /// the label, and the path passes can recognise the marker as already redacted.
    fn apply(&self, text: &str) -> String {
        let labels = self.labels();
        let mut out = text.to_string();
        for (index, (value, _, confident)) in labels.iter().enumerate() {
            let marker = identity_marker(index).to_string();
            out = if *confident || value.chars().count() >= 4 {
                replace_word(&out, value, &marker)
            } else {
                replace_after_short_key(&out, value, &marker)
            };
        }
        out
    }

    fn resolve(&self, text: &str) -> String {
        let mut out = text.to_string();
        for (index, (_, label, _)) in self.labels().iter().enumerate() {
            out = out.replace(&identity_marker(index).to_string(), label);
        }
        out
    }
}

fn identity_marker(index: usize) -> char {
    char::from_u32(0xE000 + index as u32).unwrap_or('\u{FFFD}')
}

fn harvest_identities(text: &str, pseudonyms: &mut Pseudonyms) {
    for raw in text.split_inclusive('\n') {
        let (body, _) = split_line_ending(raw);
        let line = normalise_line(body);
        harvest_line(&line, pseudonyms);
    }
}

fn harvest_line(line: &str, pseudonyms: &mut Pseudonyms) {
    for key in [
        "FriendNew",
        "FriendLost",
        "FriendStatus",
        "AddFriend",
        "RemoveFriend",
        "AddBlock",
        "RemoveBlock",
        "npid",
        "online id",
        "online_id",
        "player_id",
        "player id",
    ] {
        if let Some(value) = value_after_key(line, key) {
            pseudonyms.see(value, true);
        }
    }
    if let Some((_, tail)) = line.split_once("timed out for ") {
        if let Some(value) = quoted_value(tail) {
            pseudonyms.see(value, true);
        }
    }
    if let Some((_, tail)) = line.split_once("Online: Friend: ") {
        let name = tail
            .split_once(" is now your friend")
            .map_or(tail, |(name, _)| name)
            .trim();
        pseudonyms.see(name, true);
    }
    if let Some(rest) = line.strip_prefix("gvnet: ") {
        harvest_gvnet(rest, pseudonyms);
    }
}

/// The value after `key`, quoted or as one token.
fn value_after_key<'a>(line: &'a str, key: &str) -> Option<&'a str> {
    let lower = line.to_ascii_lowercase();
    let wanted = key.to_ascii_lowercase();
    let bytes = line.as_bytes();
    let mut search = 0;
    while let Some(relative) = lower[search..].find(&wanted) {
        let at = search + relative;
        let end = at + key.len();
        let before_ok = at == 0 || !is_word_byte(bytes[at - 1]);
        let after_ok = end >= bytes.len() || !is_word_byte(bytes[end]);
        if before_ok && after_ok {
            let mut value = end;
            while value < bytes.len() && matches!(bytes[value], b' ' | b'\t') {
                value += 1;
            }
            if value < bytes.len() && matches!(bytes[value], b'=' | b':') {
                value += 1;
                while value < bytes.len() && matches!(bytes[value], b' ' | b'\t') {
                    value += 1;
                }
            }
            if let Some(quoted) = quoted_value(&line[value..]) {
                return Some(quoted);
            }
            let start = value;
            while value < bytes.len()
                && !matches!(
                    bytes[value],
                    b' ' | b'\t' | b',' | b')' | b'(' | b';' | b'"' | b'\''
                )
            {
                value += 1;
            }
            if value > start {
                return Some(&line[start..value]);
            }
        }
        search = end.max(at + 1);
    }
    None
}

fn quoted_value(text: &str) -> Option<&str> {
    let quote = text.chars().next().filter(|ch| matches!(ch, '\'' | '"'))?;
    let rest = &text[quote.len_utf8()..];
    let end = rest.find(quote)?;
    (end > 0).then_some(&rest[..end])
}

fn harvest_gvnet(rest: &str, pseudonyms: &mut Pseudonyms) {
    if let Some(name) = rest.strip_prefix("name: ") {
        pseudonyms.see(name.trim(), true);
        return;
    }
    for (marker, with_user) in [
        (" signed in", true),
        (" signed out", false),
        (" signs in again", false),
        ("'s address:", false),
        (" started matching", false),
        (" asked for", false),
        (" left room", false),
        (" created room", false),
        (" joined room", false),
        (" disconnected", false),
    ] {
        if let Some((name, _)) = rest.split_once(marker) {
            let name = name.trim();
            if plausible_name(name) {
                pseudonyms.see(name, true);
                if with_user {
                    if let Some(id) = user_id_after(rest) {
                        pseudonyms.link(name, id);
                    }
                }
            }
            return;
        }
    }
    if let Some((name, _)) = rest.split_once(": ") {
        let name = name.trim();
        if plausible_name(name) && !is_gvnet_keyword(name) {
            pseudonyms.see(name, true);
        }
    }
}

fn plausible_name(name: &str) -> bool {
    !name.is_empty()
        && name.len() <= 64
        && !name
            .chars()
            .any(|ch| matches!(ch, '\\' | '/' | '<' | '>' | '=' | ':' | '\u{0}'))
        && !name.chars().all(|ch| ch.is_ascii_digit())
}

fn is_gvnet_keyword(name: &str) -> bool {
    matches!(
        name.to_ascii_lowercase().as_str(),
        "client"
            | "server"
            | "room"
            | "warning"
            | "error"
            | "failed"
            | "invalid"
            | "unknown"
            | "upnp"
            | "stun"
            | "public"
            | "no"
            | "too"
            | "output"
            | "signed"
            | "internet"
            | "discovery"
            | "listening"
            | "status"
            | "announcing"
            | "shutting"
    )
}

fn user_id_after(line: &str) -> Option<&str> {
    let at = line.find("user ")? + "user ".len();
    let rest = &line[at..];
    let len = rest
        .find(|ch: char| !ch.is_ascii_digit())
        .unwrap_or(rest.len());
    (len >= 4).then_some(&rest[..len])
}

fn is_word_byte(byte: u8) -> bool {
    byte.is_ascii_alphanumeric() || byte == b'_'
}

/// A value this pass has already replaced (`<redacted>`, `<path>`, a player marker/label).
fn is_redacted_name(name: &str) -> bool {
    name.starts_with('<')
        || name
            .chars()
            .next()
            .is_some_and(|ch| ('\u{E000}'..='\u{F8FF}').contains(&ch))
        || name
            .strip_prefix("player-")
            .is_some_and(|rest| !rest.is_empty() && rest.bytes().all(|byte| byte.is_ascii_digit()))
}

/// Whether the value starting at `start` (quoted or bare) is already a redaction marker.
fn value_is_redacted(line: &str, start: usize) -> bool {
    let rest = &line[start..];
    let rest = rest
        .strip_prefix('"')
        .or_else(|| rest.strip_prefix('\''))
        .unwrap_or(rest);
    let name = rest
        .find(['"', '\'', ' ', '\t', ',', ')'])
        .map_or(rest, |end| &rest[..end]);
    is_redacted_name(name)
}

/// Replace a known value only where it stands as a whole word.
fn replace_word(text: &str, needle: &str, replacement: &str) -> String {
    if needle.is_empty() {
        return text.to_string();
    }
    let hay = text.as_bytes();
    let pat = needle.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    while i + pat.len() <= hay.len() {
        if hay[i..i + pat.len()].eq_ignore_ascii_case(pat) {
            let before_ok = i == 0 || !is_word_byte(hay[i - 1]);
            let after_ok = i + pat.len() == hay.len() || !is_word_byte(hay[i + pat.len()]);
            if before_ok && after_ok {
                out.push_str(replacement);
                i += pat.len();
                continue;
            }
        }
        let ch = text[i..].chars().next().unwrap_or('?');
        out.push(ch);
        i += ch.len_utf8();
    }
    out.push_str(&text[i..]);
    out
}

/// Replace a value under four characters only after `name=`, `player=` or `npid=`.
fn replace_after_short_key(text: &str, needle: &str, replacement: &str) -> String {
    let mut out = text.to_string();
    for key in ["name", "player", "npid"] {
        out = replace_after_key(&out, key, needle, replacement);
    }
    out
}

fn replace_after_key(text: &str, key: &str, needle: &str, replacement: &str) -> String {
    if needle.is_empty() {
        return text.to_string();
    }
    let lower = text.to_ascii_lowercase();
    let hay = text.as_bytes();
    let pat = needle.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut last = 0;
    let mut search = 0;
    while let Some(rel) = lower[search..].find(key) {
        let at = search + rel;
        let key_end = at + key.len();
        // A whole-word key, then optional spaces, `=` or `:`, optional spaces.
        if at > 0 && is_word_byte(hay[at - 1]) {
            search = key_end;
            continue;
        }
        if key_end < hay.len() && is_word_byte(hay[key_end]) {
            search = key_end;
            continue;
        }
        let mut value = key_end;
        while value < hay.len() && matches!(hay[value], b' ' | b'\t') {
            value += 1;
        }
        if value >= hay.len() || !matches!(hay[value], b'=' | b':') {
            search = key_end;
            continue;
        }
        value += 1;
        while value < hay.len() && matches!(hay[value], b' ' | b'\t') {
            value += 1;
        }
        if value + pat.len() <= hay.len()
            && hay[value..value + pat.len()].eq_ignore_ascii_case(pat)
            && (value == 0 || !is_word_byte(hay[value - 1]))
            && (value + pat.len() == hay.len() || !is_word_byte(hay[value + pat.len()]))
        {
            out.push_str(&text[last..value]);
            out.push_str(replacement);
            last = value + pat.len();
            search = last;
        } else {
            search = key_end;
        }
    }
    out.push_str(&text[last..]);
    out
}

fn value_variants(value: &str) -> Vec<String> {
    let mut variants = vec![value.to_string()];
    if value.contains('/') {
        variants.push(value.replace('/', "\\"));
    }
    if value.contains('\\') {
        variants.push(value.replace('\\', "/"));
        variants.push(value.replace('\\', "\\\\"));
    }
    variants
}

/// `saveserv`'s configured server URL, when the plugin has written one.
fn saveserv_hosts(data_dir: &Path) -> Vec<String> {
    let path = data_dir.join("plugin-data/saveserv/sync-context.json");
    let Ok(text) = fs::read_to_string(path) else {
        return Vec::new();
    };
    let Ok(value) = serde_json::from_str::<serde_json::Value>(&text) else {
        return Vec::new();
    };
    let mut out = Vec::new();
    if let Some(items) = value.as_array() {
        for item in items {
            if let Some(url) = item.as_str() {
                out.push(url.to_string());
                if let Some(host) = url.split("://").nth(1) {
                    out.push(host.split('/').next().unwrap_or(host).to_string());
                }
            }
        }
    }
    out
}

/// What the window knows about the run being collected.
#[derive(Debug, Clone, Copy, Default)]
pub struct CollectOptions<'a> {
    /// The game process (or its loader) was live when the player pressed Collect logs.
    pub game_running: bool,
    /// The applied invite/lobby code. Only a yes/no and a 4-hex hash reach the bundle.
    pub lobby_code: Option<&'a str>,
}

/// The applied invite/lobby key for this run, if the launcher can name one without changing it.
///
/// A join/code run uses the saved room code; a host run uses its own lobby key when one exists.
/// Reading the host key is best-effort: a permission problem only means `applied=no`.
pub fn applied_lobby_code(paths: &Paths, store: &Store) -> Option<String> {
    let mode = store.text("online_mode");
    if mode == "host" {
        return crate::core::room_code::read_host_code(paths)
            .ok()
            .flatten()
            .map(|code| code.canonical().to_string());
    }
    if matches!(mode.as_str(), "join" | "code") {
        let code = crate::core::room_code::normalize(&store.text("room_code"))?;
        return (!code.is_empty()).then_some(code);
    }
    None
}

/// Collect into the desktop (or Downloads) folder.
pub fn collect(
    paths: &Paths,
    user_dir: &Path,
    known: &KnownValues,
    options: &CollectOptions,
) -> Result<PathBuf, String> {
    collect_to_full(
        &paths.port_dir,
        &paths.data_dir,
        user_dir,
        &default_output_dir(),
        known,
        options,
    )
}

/// Collect into `out_dir`; split from [`collect`] so the tests do not touch the real desktop.
/// The port folder is also the data folder for this test-only entry point.
pub fn collect_to(port_dir: &Path, user_dir: &Path, out_dir: &Path) -> Result<PathBuf, String> {
    collect_to_with(
        port_dir,
        user_dir,
        out_dir,
        &KnownValues::default(),
        &CollectOptions::default(),
    )
}

pub fn collect_to_with(
    port_dir: &Path,
    user_dir: &Path,
    out_dir: &Path,
    known: &KnownValues,
    options: &CollectOptions,
) -> Result<PathBuf, String> {
    collect_to_full(port_dir, port_dir, user_dir, out_dir, known, options)
}

fn collect_to_full(
    port_dir: &Path,
    data_dir: &Path,
    user_dir: &Path,
    out_dir: &Path,
    known: &KnownValues,
    options: &CollectOptions,
) -> Result<PathBuf, String> {
    fs::create_dir_all(out_dir).map_err(|error| format!("{}: {error}", out_dir.display()))?;
    let stamp = Local::now().format("%Y%m%d-%H%M%S").to_string();
    let path = out_dir.join(format!("Robot-vs-exMBO-logs-{stamp}.zip"));
    // Build beside the destination and rename after `finish()`: a failed collection must not
    // leave a partial ZIP with a valid-looking name.
    let partial = out_dir.join(format!(".Robot-vs-exMBO-logs-{stamp}.zip.partial"));
    let result = write_bundle(&partial, port_dir, data_dir, user_dir, known, options);
    if let Err(error) = result {
        let _ = fs::remove_file(&partial);
        return Err(error);
    }
    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let _ = fs::set_permissions(&partial, fs::Permissions::from_mode(0o600));
    }
    fs::rename(&partial, &path).map_err(|error| {
        let _ = fs::remove_file(&partial);
        format!("{}: {error}", path.display())
    })?;
    Ok(path)
}

fn write_bundle(
    path: &Path,
    port_dir: &Path,
    data_dir: &Path,
    user_dir: &Path,
    known: &KnownValues,
    collect: &CollectOptions,
) -> Result<(), String> {
    let file = File::create(path).map_err(|error| format!("{}: {error}", path.display()))?;
    let mut zip = ZipWriter::new(file);
    let options = SimpleFileOptions::default().compression_method(CompressionMethod::Deflated);
    let home = platform::home(&|key| std::env::var(key).ok());
    let home_text = home.as_deref().and_then(Path::to_str);
    let mut notes = Vec::new();
    let mut entries = 0usize;

    // Newest first, across the current folder and the pre-migration one. The timestamped names
    // sort chronologically; the session that just ended is the one a tester usually wants.
    let primary_net = user_dir.join("net-diag");
    let legacy_dirs: Vec<PathBuf> = legacy_user_dirs(user_dir)
        .into_iter()
        .filter(|old| old.as_path() != user_dir && is_real_dir(old))
        .collect();
    let mut sources = vec![(primary_net, String::new())];
    for old in &legacy_dirs {
        let prefix = legacy_log_prefix(old);
        sources.push((old.join("net-diag"), prefix));
    }
    let mut sessions = Vec::new();
    let mut saw_session = false;
    for (dir, prefix) in sources {
        let listed = list_net_sessions(&dir, &mut notes);
        saw_session |= !listed.is_empty();
        sessions.extend(listed.into_iter().map(|session| (session, prefix.clone())));
    }
    sessions.sort_by(|(left, _), (right, _)| right.file_name().cmp(&left.file_name()));
    let mut net_bytes = 0u64;
    let mut seen = std::collections::HashSet::new();
    for (session, prefix) in sessions {
        let name = session
            .file_name()
            .and_then(|name| name.to_str())
            .unwrap_or("session.jsonl");
        // The migration copied old sessions into the new folder; the old folder may also hold
        // sessions written after it (the bug this fixes). Include each name once, preferring
        // the live copy because it is listed first.
        if !seen.insert(name.to_string()) {
            continue;
        }
        if entries >= MAX_NET_FILES {
            notes.push(format!("{prefix}net-diag: file limit reached"));
            break;
        }
        let entry = format!("{prefix}net-diag/{name}");
        let file = match open_regular(&session) {
            Ok(Some(file)) => file,
            Ok(None) => continue,
            Err(error) => {
                notes.push(format!("{entry}: skipped ({error})"));
                continue;
            }
        };
        let mut file = file;
        let size = file.metadata().map_err(|error| error.to_string())?.len();
        let keep = size.min(MAX_NET_FILE_BYTES);
        if net_bytes.saturating_add(keep) > MAX_NET_BYTES {
            notes.push(format!("{entry}: skipped (bundle budget reached)"));
            continue;
        }
        let mut data = Vec::new();
        if size <= MAX_NET_FILE_BYTES {
            if let Err(error) = file.take(size).read_to_end(&mut data) {
                notes.push(format!("{entry}: skipped ({error})"));
                continue;
            }
        } else {
            // The runtime keeps the head and drops the tail at its 20 MiB cap. If a session is
            // ever larger than the bundle limit, keep the end (where a late blackout and the
            // final session_end are) instead of skipping the whole file.
            let omitted = size - MAX_NET_FILE_BYTES;
            if let Err(error) = file.seek(SeekFrom::Start(omitted)) {
                notes.push(format!("{entry}: skipped ({error})"));
                continue;
            }
            let mut tail = Vec::with_capacity(MAX_NET_FILE_BYTES as usize);
            if let Err(error) = file.take(MAX_NET_FILE_BYTES).read_to_end(&mut tail) {
                notes.push(format!("{entry}: skipped ({error})"));
                continue;
            }
            let start = tail
                .iter()
                .position(|byte| *byte == b'\n')
                .map_or(0, |at| at + 1);
            let marker = format!(
                "{{\"schema\":1,\"type\":\"bundle\",\"truncated\":true,\"kept_bytes\":{},\"omitted_bytes\":{},\"reason\":\"net_file_cap\"}}\n",
                tail.len() - start,
                omitted
            );
            data.extend_from_slice(marker.as_bytes());
            data.extend_from_slice(&tail[start..]);
            notes.push(format!(
                "{entry}: kept last {} bytes; {} older bytes omitted",
                data.len(),
                omitted
            ));
        }
        zip.start_file(entry.clone(), options)
            .map_err(|error| error.to_string())?;
        zip.write_all(&data).map_err(|error| error.to_string())?;
        net_bytes += data.len() as u64;
        entries += 1;
        if size <= MAX_NET_FILE_BYTES {
            notes.push(format!("{entry}: {} bytes", data.len()));
        }
    }
    if !saw_session {
        notes.push("net-diag: no session files found".to_string());
    }

    // The run/crash logs are the ones that need redaction. The old folder is included once
    // under pre-migration/ so logs written before the rename are not lost. Read every text log
    // first: a friend name found in one file must get the same label in all the others.
    let mut text_entries: Vec<(String, String)> = Vec::new();
    gather_run_logs(user_dir, "", &mut entries, &mut notes, &mut text_entries);
    for old in &legacy_dirs {
        let prefix = legacy_log_prefix(old);
        gather_run_logs(old, &prefix, &mut entries, &mut notes, &mut text_entries);
    }
    gather_named_log(
        &data_dir.join("out/gvnet-server.log"),
        "gvnet-server.log",
        &mut entries,
        &mut notes,
        &mut text_entries,
    );
    gather_named_log(
        &data_dir.join("launcher_error.log"),
        "launcher_error.log",
        &mut entries,
        &mut notes,
        &mut text_entries,
    );

    let mut pseudonyms = Pseudonyms::from_seeds(known.identity_values());
    for (_, text) in &text_entries {
        harvest_identities(text, &mut pseudonyms);
    }
    for (entry, text) in &text_entries {
        let redacted = if entry.ends_with(".jsonl") {
            redact_jsonl(text, known, &pseudonyms, home_text)
        } else {
            redact_text_with_map(text, known, &pseudonyms, home_text)
        };
        zip.start_file(entry.clone(), options)
            .map_err(|error| error.to_string())?;
        zip.write_all(redacted.as_bytes())
            .map_err(|error| error.to_string())?;
        notes.push(format!(
            "{entry}: redacted ({} bytes in the bundle)",
            redacted.len()
        ));
    }

    // BUILD-INFO names the source commit, toolchain and approved packages; no player data.
    // A package extracted over an older install leaves the old BUILD-INFO behind, so the
    // identity lines are regenerated from the running build instead of copying a stale file.
    if entries < MAX_ENTRIES {
        let path = port_dir.join("BUILD-INFO.txt");
        match read_limit(&path, MAX_BUILD_BYTES) {
            Ok(Some(data)) => {
                let packaged = String::from_utf8_lossy(&data);
                let info = BuildInfo::live(Some(port_dir));
                let refreshed = regenerated_build_info(&packaged, &info);
                zip.start_file("BUILD-INFO.txt", options)
                    .map_err(|error| error.to_string())?;
                zip.write_all(refreshed.as_bytes())
                    .map_err(|error| error.to_string())?;
                notes.push(format!(
                    "BUILD-INFO.txt: regenerated ({} bytes)",
                    refreshed.len()
                ));
            }
            Ok(None) => notes.push("BUILD-INFO.txt: not present".to_string()),
            Err(error) => notes.push(format!("BUILD-INFO.txt: skipped ({error})")),
        }
    }

    // The lobby/invite fingerprint lets a report be matched to a room without carrying the
    // secret. It is always present so a reader can tell "no code applied" from "not recorded".
    let lobby = lobby_text(collect.lobby_code);
    zip.start_file("LOBBY.txt", options)
        .map_err(|error| error.to_string())?;
    zip.write_all(lobby.as_bytes())
        .map_err(|error| error.to_string())?;

    let note = included_text(&notes, collect.game_running);
    zip.start_file("INCLUDED.txt", options)
        .map_err(|error| error.to_string())?;
    zip.write_all(note.as_bytes())
        .map_err(|error| error.to_string())?;
    zip.finish().map_err(|error| error.to_string())?;
    Ok(())
}

/// A 4-hex fingerprint of the applied invite/lobby code plus whether one was applied.
fn lobby_text(code: Option<&str>) -> String {
    let code = code
        .map(str::trim)
        .filter(|code| !code.is_empty())
        .map(|code| crate::core::room_code::normalize(code).unwrap_or_else(|| code.to_string()))
        .filter(|code| !code.is_empty());
    let Some(code) = code else {
        return "lobby/invite fingerprint\napplied=no\n".to_string();
    };
    let digest = Sha256::digest(code.as_bytes());
    let fingerprint: String = digest
        .iter()
        .take(2)
        .map(|byte| format!("{byte:02x}"))
        .collect();
    format!("lobby/invite fingerprint\napplied=yes\nfingerprint={fingerprint}\n")
}

/// The ZIP prefix for one pre-rename root. Each root gets its own folder, so two legacy
/// folders may both carry `last_run.log` without producing duplicate ZIP entries.
fn legacy_log_prefix(path: &Path) -> String {
    format!(
        "pre-migration/{}/",
        legacy_root_name(path).unwrap_or_else(|| "legacy".to_string())
    )
}

/// A real directory, not a symlink: the pre-migration folder is looked at once, but never
/// followed through a link.
fn is_real_dir(path: &Path) -> bool {
    fs::symlink_metadata(path)
        .map(|meta| meta.is_dir() && !meta.file_type().is_symlink())
        .unwrap_or(false)
}

/// Read `last_run.log`, `last_run.jsonl` and `last_crash.log` from `dir` into `out`. `prefix` is
/// empty for the live folder and `pre-migration/` for the old one, so both can coexist in the ZIP.
fn gather_run_logs(
    dir: &Path,
    prefix: &str,
    entries: &mut usize,
    notes: &mut Vec<String>,
    out: &mut Vec<(String, String)>,
) {
    for name in ["last_run.log", "last_run.jsonl", "last_crash.log"] {
        let entry = format!("{prefix}{name}");
        gather_text_log(&dir.join(name), &entry, entries, notes, out);
    }
}

/// Add one named text log (the server's and the launcher's own logs).
fn gather_named_log(
    path: &Path,
    entry: &str,
    entries: &mut usize,
    notes: &mut Vec<String>,
    out: &mut Vec<(String, String)>,
) {
    gather_text_log(path, entry, entries, notes, out);
}

fn gather_text_log(
    path: &Path,
    entry: &str,
    entries: &mut usize,
    notes: &mut Vec<String>,
    out: &mut Vec<(String, String)>,
) {
    if *entries >= MAX_ENTRIES {
        notes.push(format!("{entry}: entry limit reached"));
        return;
    }
    match read_tail(path, MAX_LOG_BYTES) {
        Ok(Some(data)) => {
            *entries += 1;
            out.push((
                entry.to_string(),
                String::from_utf8_lossy(&data).into_owned(),
            ));
        }
        Ok(None) => notes.push(format!("{entry}: not present")),
        Err(error) => notes.push(format!("{entry}: skipped ({error})")),
    }
}

/// The desktop when it exists, else Downloads, else the home folder.
pub fn default_output_dir() -> PathBuf {
    if let Some(dir) = std::env::var_os("EXMBO_LOG_BUNDLE_DIR").filter(|value| !value.is_empty()) {
        return PathBuf::from(dir);
    }
    let home = platform::home(&|key| std::env::var(key).ok()).unwrap_or_default();
    let desktop = xdg_desktop().unwrap_or_else(|| home.join("Desktop"));
    if desktop.is_dir() {
        return desktop;
    }
    let downloads = home.join("Downloads");
    if downloads.is_dir() {
        return downloads;
    }
    home
}

#[cfg(not(windows))]
fn xdg_desktop() -> Option<PathBuf> {
    let output = std::process::Command::new("xdg-user-dir")
        .arg("DESKTOP")
        .output()
        .ok()?;
    if !output.status.success() {
        return None;
    }
    let path = String::from_utf8_lossy(&output.stdout).trim().to_string();
    (!path.is_empty()).then(|| PathBuf::from(path))
}

#[cfg(windows)]
fn xdg_desktop() -> Option<PathBuf> {
    None
}

/// Enumerate `net-diag/*.jsonl` from the opened directory, never from a path that could be
/// swapped for a symlink between the check and the listing.
#[cfg(unix)]
fn list_net_sessions(net_dir: &Path, notes: &mut Vec<String>) -> Vec<PathBuf> {
    use nix::errno::Errno;
    use nix::fcntl::{open, OFlag};
    use nix::sys::stat::Mode;
    use std::os::unix::ffi::OsStrExt;

    // `O_NOFOLLOW` refuses a symlinked directory at open time; `O_DIRECTORY` refuses a file.
    let fd = match open(
        net_dir,
        OFlag::O_RDONLY | OFlag::O_DIRECTORY | OFlag::O_NOFOLLOW | OFlag::O_CLOEXEC,
        Mode::empty(),
    ) {
        Ok(fd) => fd,
        Err(Errno::ENOENT) => return Vec::new(),
        Err(Errno::ELOOP) | Err(Errno::ENOTDIR) => {
            notes.push("net-diag: skipped (symbolic link or not a directory)".to_string());
            return Vec::new();
        }
        Err(error) => {
            notes.push(format!("net-diag: skipped ({error})"));
            return Vec::new();
        }
    };
    let Ok(mut dir) = nix::dir::Dir::from_fd(fd) else {
        notes.push("net-diag: skipped (cannot enumerate)".to_string());
        return Vec::new();
    };
    let mut sessions = Vec::new();
    for entry in dir.iter() {
        let Ok(entry) = entry else {
            notes.push("net-diag: skipped (unreadable entry)".to_string());
            continue;
        };
        let name = std::ffi::OsStr::from_bytes(entry.file_name().to_bytes());
        if name == "." || name == ".." {
            continue;
        }
        if Path::new(name).extension().and_then(|ext| ext.to_str()) != Some("jsonl") {
            continue;
        }
        match entry.file_type() {
            // An unknown type is still opened with `O_NOFOLLOW` and judged on the handle later.
            Some(nix::dir::Type::File) | None => sessions.push(net_dir.join(name)),
            _ => notes.push(format!(
                "net-diag/{}: skipped (not a regular file)",
                name.to_string_lossy()
            )),
        }
    }
    sessions
}

/// Windows keeps a check-then-enumerate path for the directory. The files inside are opened
/// reparse-safe; a same-user swap of the directory itself between the check and `read_dir` is a
/// documented residual (the bundle is a local user action, not a service).
#[cfg(not(unix))]
fn list_net_sessions(net_dir: &Path, notes: &mut Vec<String>) -> Vec<PathBuf> {
    let mut sessions = Vec::new();
    match fs::symlink_metadata(net_dir) {
        Ok(meta) if meta.file_type().is_symlink() => {
            notes.push("net-diag: skipped (symbolic link)".to_string());
        }
        Ok(meta) if meta.is_dir() => {
            if let Ok(read_dir) = fs::read_dir(net_dir) {
                for entry in read_dir.flatten() {
                    let path = entry.path();
                    if path.extension().and_then(|ext| ext.to_str()) != Some("jsonl") {
                        continue;
                    }
                    if entry.file_type().is_ok_and(|kind| kind.is_file()) {
                        sessions.push(path);
                    } else {
                        notes.push(format!(
                            "net-diag/{}: skipped (not a regular file)",
                            path.file_name()
                                .and_then(|name| name.to_str())
                                .unwrap_or("session.jsonl")
                        ));
                    }
                }
            }
        }
        Ok(_) => notes.push("net-diag: skipped (not a directory)".to_string()),
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => {}
        Err(error) => notes.push(format!("net-diag: skipped ({error})")),
    }
    sessions
}

/// Rewrite the identity lines of a packaged `BUILD-INFO.txt` from the running build.
///
/// Unzipping a new release over an old folder leaves the old file behind, so a copied file named
/// the previous release and commit in every log bundle. The title's release label and the
/// `Source commit:` line are authoritative from the running launcher; the remaining provenance
/// (toolchain, package hashes) is kept from the packaged file.
fn regenerated_build_info(packaged: &str, info: &BuildInfo) -> String {
    let mut lines: Vec<String> = packaged.lines().map(str::to_string).collect();
    if let Some(index) = lines.iter().position(|line| !line.trim().is_empty()) {
        if lines[index].to_ascii_lowercase().contains("build information") {
            let base = match lines[index].rfind(" (") {
                Some(start) if lines[index].ends_with(')') => &lines[index][..start],
                _ => lines[index].as_str(),
            };
            lines[index] = format!("{} ({})", base.trim_end(), info.release);
        }
    }
    let commit = info
        .commit
        .as_deref()
        .map(str::trim)
        .filter(|commit| !commit.is_empty())
        .unwrap_or("unknown");
    if let Some(line) = lines
        .iter_mut()
        .find(|line| line.trim_start().starts_with("Source commit:"))
    {
        *line = format!("Source commit: {commit}");
    }
    let mut out = lines.join("\n");
    out.push('\n');
    out
}

fn included_text(notes: &[String], game_running: bool) -> String {
    let mut text = String::from(
        "Robot vs exMBO log bundle\n\
         =========================\n\n\
         This ZIP is for a bug report. Review it before sharing it.\n\n",
    );
    if game_running {
        text.push_str(
            "game was running when collected\n\
             The last line of a live log may be incomplete.\n\n",
        );
    }
    text.push_str(
        "net-diag/*.jsonl: connection and input-timing stats (peer counts, ping/jitter,\n\
         frame pacing, rollback input-timing counters). Input contents and button presses\n\
         are never recorded. The writer uses salted aliases; it does not record names,\n\
         IP addresses or room codes.\n\n\
         last_run.log / last_run.jsonl / last_crash.log, gvnet-server.log and\n\
         launcher_error.log: line breaks are kept. Player names and online ids (the saved\n\
         player name/NPID and friend/peer names and ids found in the logs) become stable\n\
         per-bundle labels such as player-1 / player-2, so the same player can be followed\n\
         across files without being named. Other recognised private values are replaced:\n\
         known install/data/SaveServ paths; private system roots; drive, UNC and\n\
         %USERPROFILE%/$HOME paths; the OS user name and hostname; room/invite codes (an\n\
         ungrouped 12-character code only next to a room/code key or when known), and the\n\
         trophy key; tokens, passwords (including PASSWD), API keys, Cookie/Set-Cookie/\n\
         Authorization values; URL user:pass; private hostnames (including .corp,\n\
         .localdomain and .lan suffixes, and a trailing-dot name when it is alone or next\n\
         to a host key); IPv4 and IPv6 addresses (the network class is kept: LAN, local,\n\
         CGNAT or internet); and MAC addresses (`mac`). In a Windows user-profile path\n\
         (C:\\Users\\...) only the account name is replaced, so the rest of the path stays\n\
         readable; a path segment like `\\user\\cache` is never treated as an escape.\n\
         Short configured names are replaced only next to name=/player=/npid=. Non-dotted-\n\
         decimal IPv4 forms (0xC0A80105, the decimal integer 3232235781) are not recognised.\n\
         Matching is byte- and pattern-based, not a guarantee that every possible private\n\
         string is found.\n\n\
         pre-migration/<root>/: sessions and logs found in each pre-rename data folder are\n\
         included once, under that folder's name.\n\n\
         BUILD-INFO.txt: regenerated from the running build. The release and source commit come\n\
         from the launcher; toolchain and package lines come from the package's file.\n\n\
         LOBBY.txt: whether an invite/lobby code was applied and the first 4 hex characters\n\
         of a SHA-256 hash of the normalized code. The code itself is not included.\n\n\
         Inputs are opened without following links; only regular files are read, each with a\n\
         byte cap. A tail starts on a whole line when the file is larger than the cap.\n\
         Anything else is skipped and listed below.\n\n\
         Not included: settings.json, exmbo.ini, saves, the game dump and the room-code file.\n\n\
         Contents and notes:\n",
    );
    for note in notes {
        text.push_str("- ");
        text.push_str(note);
        text.push('\n');
    }
    text
}

/// Open an input without following a symlink and require a regular file.
///
/// `Ok(None)` means the path does not exist. Everything else that is not a regular file is an
/// error the caller records in the manifest instead of reading it.
fn open_regular(path: &Path) -> Result<Option<File>, String> {
    #[cfg(windows)]
    {
        return open_regular_windows(path);
    }
    #[cfg(not(windows))]
    {
        let meta = match fs::symlink_metadata(path) {
            Ok(meta) => meta,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(None),
            Err(error) => return Err(error.to_string()),
        };
        if meta.file_type().is_symlink() {
            return Err("refusing a symbolic link".to_string());
        }
        if !meta.is_file() {
            return Err("refusing a non-regular file".to_string());
        }
        let file = {
            use nix::fcntl::{open, OFlag};
            use nix::sys::stat::Mode;
            let fd = open(
                path,
                OFlag::O_RDONLY | OFlag::O_NOFOLLOW | OFlag::O_CLOEXEC,
                Mode::empty(),
            )
            .map_err(|error| error.to_string())?;
            File::from(fd)
        };
        let opened = file.metadata().map_err(|error| error.to_string())?;
        if !opened.is_file() {
            return Err("refusing a non-regular file".to_string());
        }
        Ok(Some(file))
    }
}

/// Windows: one CreateFile open with `FILE_FLAG_OPEN_REPARSE_POINT`, then judge the handle.
/// There is no check-then-open window: a reparse point (symlink or junction) is refused from the
/// attributes of the file that was actually opened.
#[cfg(windows)]
fn open_regular_windows(path: &Path) -> Result<Option<File>, String> {
    use std::os::windows::fs::OpenOptionsExt;
    use std::os::windows::io::AsRawHandle;
    use windows_sys::Win32::Storage::FileSystem::{
        GetFileInformationByHandle, BY_HANDLE_FILE_INFORMATION, FILE_ATTRIBUTE_DIRECTORY,
        FILE_ATTRIBUTE_REPARSE_POINT, FILE_FLAG_BACKUP_SEMANTICS, FILE_FLAG_OPEN_REPARSE_POINT,
    };
    let file = match OpenOptions::new()
        .read(true)
        .custom_flags(FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS)
        .open(path)
    {
        Ok(file) => file,
        Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(None),
        Err(error) => return Err(error.to_string()),
    };
    let mut info = unsafe { std::mem::zeroed::<BY_HANDLE_FILE_INFORMATION>() };
    let ok = unsafe { GetFileInformationByHandle(file.as_raw_handle() as _, &mut info) };
    if ok == 0 {
        return Err(std::io::Error::last_os_error().to_string());
    }
    if info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT != 0 {
        return Err("refusing a reparse point".to_string());
    }
    if info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY != 0 {
        return Err("refusing a non-regular file".to_string());
    }
    Ok(Some(file))
}

/// Read at most `limit` bytes; a larger file contributes its tail with a marker. The tail
/// starts on a whole line when one is available, so the byte cap never cuts a log line in half.
fn read_tail(path: &Path, limit: u64) -> Result<Option<Vec<u8>>, String> {
    const MARKER: &[u8] = b"[... older lines omitted ...]\n";
    let Some(mut file) = open_regular(path)? else {
        return Ok(None);
    };
    let size = file.metadata().map_err(|error| error.to_string())?.len();
    if size <= limit {
        let mut data = Vec::with_capacity(size as usize);
        file.take(limit)
            .read_to_end(&mut data)
            .map_err(|error| error.to_string())?;
        return Ok(Some(data));
    }
    file.seek(SeekFrom::End(-(limit as i64)))
        .map_err(|error| error.to_string())?;
    let mut tail = Vec::with_capacity(limit as usize);
    file.take(limit)
        .read_to_end(&mut tail)
        .map_err(|error| error.to_string())?;
    let start = tail
        .iter()
        .position(|byte| *byte == b'\n')
        .map_or(0, |at| at + 1);
    let mut data = Vec::with_capacity(MARKER.len() + tail.len() - start);
    data.extend_from_slice(MARKER);
    data.extend_from_slice(&tail[start..]);
    Ok(Some(data))
}

/// Read a whole small file; a larger one is ignored rather than cut.
fn read_limit(path: &Path, limit: u64) -> Result<Option<Vec<u8>>, String> {
    let Some(file) = open_regular(path)? else {
        return Ok(None);
    };
    let size = file.metadata().map_err(|error| error.to_string())?.len();
    if size > limit {
        return Err(format!("larger than {} KB", limit / 1024));
    }
    let mut data = Vec::with_capacity(size as usize);
    file.take(limit)
        .read_to_end(&mut data)
        .map_err(|error| error.to_string())?;
    Ok(Some(data))
}

/// Redact a text log: known private values first, then the generic patterns (paths, hostnames,
/// secret values, room codes, URL userinfo and IP addresses). An IP keeps its network class.
pub fn redact_text(text: &str, home: Option<&str>) -> String {
    let known = KnownValues::from_values(home);
    redact_text_with(text, &known, home)
}

pub fn redact_text_with(text: &str, known: &KnownValues, home: Option<&str>) -> String {
    let mut pseudonyms = Pseudonyms::from_seeds(known.identity_values());
    harvest_identities(text, &mut pseudonyms);
    redact_text_with_map(text, known, &pseudonyms, home)
}

fn redact_text_with_map(
    text: &str,
    known: &KnownValues,
    pseudonyms: &Pseudonyms,
    home: Option<&str>,
) -> String {
    redact_text_with_map_mode(text, known, pseudonyms, home, true)
}

/// `redact_text_with_map` with the JSON-escape decoding switch. A JSONL `text` value is already
/// decoded by the parser, so its nested JSON (a progress record) is data, not an escape layer:
/// decoding it again would strip the quoting and turn a valid record into an unescaped one.
fn redact_text_with_map_mode(
    text: &str,
    known: &KnownValues,
    pseudonyms: &Pseudonyms,
    home: Option<&str>,
    decode_json: bool,
) -> String {
    // Detection looks at a line plus a small window of following lines, but the emitted text
    // keeps the original line breaks: a 10,000-line log must not become one line.
    let raw_lines: Vec<&str> = text.split_inclusive('\n').collect();
    let mut out = String::with_capacity(text.len());
    let mut secret_cont = 0u8;
    let mut path_cont = 0u8;
    for (index, raw) in raw_lines.iter().enumerate() {
        let (body, ending) = split_line_ending(raw);
        let normalised = normalise_line_mode(body, decode_json);
        let mut line = normalised.clone();

        if secret_cont > 0 || path_cont > 0 {
            let (redacted, consumed_line) = redact_leading_token(&line);
            line = redacted;
            secret_cont = if secret_cont > 0 {
                if consumed_line {
                    secret_cont - 1
                } else {
                    0
                }
            } else {
                0
            };
            path_cont = path_cont.saturating_sub(1);
        }

        // Names first: a known player name must become player-N, not a generic marker, and a
        // pseudonym must not be re-redacted by the path/secret passes.
        line = pseudonyms.apply(&line);
        line = known.apply(&line);
        line = redact_unc_paths(&line);
        line = redact_users_paths(&line);
        line = redact_env_homes(&line);
        line = redact_private_paths(&line);
        line = crate::core::crash_report::redact(&line, home);
        line = redact_userinfo(&line);
        line = redact_macs(&line);
        line = redact_hosts(&line);
        let secret = redact_first_secret(&line);
        line = secret.text;
        if secret.continuation > 0 {
            secret_cont = secret.continuation;
        }
        line = redact_invite_codes(&line);
        line = redact_ungrouped_codes(&line, known);
        line = redact_room_codes(&line);
        line = redact_keyed_hex(&line);
        line = redact_bare_ids(&line);
        line = redact_ips(&line);
        line = pseudonyms.resolve(&line);

        out.push_str(&line);
        out.push_str(ending);

        let next_body = raw_lines
            .get(index + 1)
            .map(|next| split_line_ending(next).0);
        path_cont = path_cont.max(unterminated_path(&normalised, next_body));
    }
    out
}

fn split_line_ending(line: &str) -> (&str, &str) {
    if let Some(body) = line.strip_suffix("\r\n") {
        (body, "\r\n")
    } else if let Some(body) = line.strip_suffix('\n') {
        (body, "\n")
    } else {
        (line, "")
    }
}

/// Redact a JSONL file without breaking its records: every well-formed line is parsed, every
/// string key and value is redacted as one string and the record is written back through
/// serde_json, so quotes in a `text` field that holds nested JSON
/// (`{"type":"progress",...}`) stay escaped. A line that is not valid JSON (a cut tail) goes
/// through the text pass; `\uXXXX` is still decoded there as the text pass always did, but the
/// line's JSON quoting is left untouched.
fn redact_jsonl(
    text: &str,
    known: &KnownValues,
    pseudonyms: &Pseudonyms,
    home: Option<&str>,
) -> String {
    let mut out = String::with_capacity(text.len());
    for raw in text.split_inclusive('\n') {
        let (body, ending) = split_line_ending(raw);
        if body.trim().is_empty() {
            out.push_str(raw);
            continue;
        }
        match serde_json::from_str::<serde_json::Value>(body) {
            Ok(value) => {
                let mut value = value;
                redact_json_value(&mut value, known, pseudonyms, home);
                match serde_json::to_string(&value) {
                    Ok(line) => out.push_str(&line),
                    // Unreachable for a valid Value; fail closed through the text redactor.
                    Err(_) => out.push_str(&redact_text_with_map_mode(
                        body, known, pseudonyms, home, false,
                    )),
                }
            }
            Err(_) => {
                out.push_str(&redact_text_with_map_mode(body, known, pseudonyms, home, false));
            }
        }
        out.push_str(ending);
    }
    out
}

/// Redacts every string key and value in a parsed JSON value, in place. Arrays and objects are
/// walked; numbers, booleans and null are left alone (the bundled schemas keep ids/counters
/// there). The redaction runs on the already-decoded string, so a quote inside it is data and
/// serde_json escapes it again on the way out. Redacted keys that collide keep the last value.
fn redact_json_value(
    value: &mut serde_json::Value,
    known: &KnownValues,
    pseudonyms: &Pseudonyms,
    home: Option<&str>,
) {
    match value {
        serde_json::Value::String(text) => {
            *text = redact_text_with_map_mode(text, known, pseudonyms, home, false);
        }
        serde_json::Value::Array(items) => {
            for item in items {
                redact_json_value(item, known, pseudonyms, home);
            }
        }
        serde_json::Value::Object(fields) => {
            let mut redacted = serde_json::Map::with_capacity(fields.len());
            for (key, mut item) in std::mem::take(fields) {
                redact_json_value(&mut item, known, pseudonyms, home);
                let key = redact_text_with_map_mode(&key, known, pseudonyms, home, false);
                redacted.insert(key, item);
            }
            *fields = redacted;
        }
        _ => {}
    }
}

/// NFKC-ish, percent, JSON, HTML and backslash forms for one physical line.
fn normalise_line(text: &str) -> String {
    normalise_line_mode(text, true)
}

fn normalise_line_mode(text: &str, decode_json: bool) -> String {
    // JSON escapes are decoded only on a JSON object/array line. A raw Windows path contains
    // `\bin`, `\user`, `\temp` and `\root`; decoding those as JSON escapes swallowed `\u` into a
    // NUL and turned a path like `<redacted>\user\cache` into `<redacted> er\cache`.
    let json = decode_json && looks_like_json(text);
    let mut current = text.to_string();
    for _ in 0..3 {
        let next = normalise_once(&current, json);
        if next == current {
            break;
        }
        current = next;
    }
    // A decoded `\n`/`%0A` is data, not a new physical line.
    current
        .chars()
        .map(|ch| match ch {
            '\n' | '\r' | '\u{2028}' | '\u{2029}' => ' ',
            _ => ch,
        })
        .collect()
}

fn redact_leading_token(line: &str) -> (String, bool) {
    let start = line.len() - line.trim_start_matches([' ', '\t']).len();
    if start == line.len() {
        return (line.to_string(), false);
    }
    let rest = &line[start..];
    let len = rest
        .find(|ch: char| ch.is_whitespace())
        .unwrap_or(rest.len());
    let end = start + len;
    let mut out = String::with_capacity(line.len());
    out.push_str(&line[..start]);
    out.push_str("<redacted>");
    out.push_str(&line[end..]);
    (out, line[end..].trim().is_empty())
}

/// Does this line end inside a private path that continues at the next line break?
fn unterminated_path(body: &str, next: Option<&str>) -> u8 {
    if !contains_private_root(body) {
        return 0;
    }
    let trimmed = body.trim_end_matches([' ', '\t']);
    if trimmed.ends_with('-') {
        return 2;
    }
    if trimmed.ends_with('/')
        || trimmed.ends_with('\\')
        || trimmed.ends_with("%2F")
        || trimmed.ends_with("%2f")
        || trimmed.ends_with("%5C")
        || trimmed.ends_with("%5c")
    {
        return 1;
    }
    if let Some(next) = next {
        let token = next
            .trim_start_matches([' ', '\t'])
            .split_whitespace()
            .next()
            .unwrap_or("");
        if token.contains('/') || token.contains('\\') {
            return 1;
        }
    }
    0
}

fn contains_private_root(body: &str) -> bool {
    let bytes = body.as_bytes();
    (0..bytes.len()).any(|i| private_root_len(bytes, i).is_some() || is_drive_root(bytes, i))
}

fn looks_like_json(text: &str) -> bool {
    let trimmed = text.trim();
    (trimmed.starts_with('{') && trimmed.ends_with('}'))
        || (trimmed.starts_with('[') && trimmed.ends_with(']'))
}

fn normalise_once(text: &str, json: bool) -> String {
    let text = nfkc_chars(text);
    let text = percent_decode(&text);
    let text = json_unescape(&text, json);
    html_unescape(&text)
}

fn nfkc_chars(text: &str) -> String {
    text.chars()
        .map(|ch| match ch {
            '\u{2215}' | '\u{2044}' => '/',
            '\u{FE68}' => '\\',
            '\u{3000}' => ' ',
            '\u{2028}' | '\u{2029}' => ' ',
            '\u{FF01}'..='\u{FF5E}' => char::from_u32(ch as u32 - 0xFEE0).unwrap_or(ch),
            _ => ch,
        })
        .collect()
}

fn percent_decode(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'%' && i + 2 < bytes.len() {
            if let (Some(hi), Some(lo)) = (hex_value(bytes[i + 1]), hex_value(bytes[i + 2])) {
                out.push(hi * 16 + lo);
                i += 3;
                continue;
            }
        }
        out.push(bytes[i]);
        i += 1;
    }
    String::from_utf8_lossy(&out).into_owned()
}

fn hex_value(byte: u8) -> Option<u8> {
    match byte {
        b'0'..=b'9' => Some(byte - b'0'),
        b'a'..=b'f' => Some(byte - b'a' + 10),
        b'A'..=b'F' => Some(byte - b'A' + 10),
        _ => None,
    }
}

fn json_unescape(text: &str, json: bool) -> String {
    let mut out = String::with_capacity(text.len());
    let mut chars = text.chars().peekable();
    while let Some(ch) = chars.next() {
        if ch != '\\' {
            out.push(ch);
            continue;
        }
        match chars.next() {
            Some('/') => out.push('/'),
            // Keep doubled backslashes: a UNC path must still look like one.
            Some('\\') => {
                out.push('\\');
                out.push('\\');
            }
            Some('"') => out.push('"'),
            Some(ch @ ('n' | 'r' | 't' | 'b' | 'f')) => {
                if json {
                    out.push(' ');
                } else {
                    // A raw Windows path: `\bin`, `\temp`, `\net`, `\root` are folders.
                    out.push('\\');
                    out.push(ch);
                }
            }
            Some('u') => {
                // `\u` is only an escape when exactly four hex digits follow. A Windows path
                // segment (`\user`, `\Users` in a raw log, `\update`) must survive untouched.
                let mut save = chars.clone();
                let mut code = 0u32;
                let mut valid = true;
                for _ in 0..4 {
                    match save.next().and_then(|c| c.to_digit(16)) {
                        Some(digit) => code = code * 16 + digit,
                        None => {
                            valid = false;
                            break;
                        }
                    }
                }
                if !valid {
                    out.push('\\');
                    out.push('u');
                    continue;
                }
                if (0xD800..=0xDBFF).contains(&code) && save.peek() == Some(&'\\') {
                    let mut low_save = save.clone();
                    low_save.next();
                    if low_save.next() == Some('u') {
                        let mut low = 0u32;
                        let mut low_valid = true;
                        for _ in 0..4 {
                            match low_save.next().and_then(|c| c.to_digit(16)) {
                                Some(digit) => low = low * 16 + digit,
                                None => {
                                    low_valid = false;
                                    break;
                                }
                            }
                        }
                        if low_valid && (0xDC00..=0xDFFF).contains(&low) {
                            save = low_save;
                            code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                        }
                    }
                }
                chars = save;
                out.push(char::from_u32(code).unwrap_or('\u{FFFD}'));
            }
            Some(other) => {
                out.push('\\');
                out.push(other);
            }
            None => out.push('\\'),
        }
    }
    out
}

fn html_unescape(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    let mut rest = text;
    while let Some(at) = rest.find('&') {
        out.push_str(&rest[..at]);
        let tail = &rest[at..];
        let Some(end) = tail[..tail.len().min(12)].find(';') else {
            out.push('&');
            rest = &tail[1..];
            continue;
        };
        let entity = &tail[1..end];
        let decoded = if let Some(hex) = entity
            .strip_prefix("#x")
            .or_else(|| entity.strip_prefix("#X"))
        {
            u32::from_str_radix(hex, 16).ok().and_then(char::from_u32)
        } else if let Some(dec) = entity.strip_prefix('#') {
            dec.parse::<u32>().ok().and_then(char::from_u32)
        } else {
            Some(match entity {
                "amp" => '&',
                "lt" => '<',
                "gt" => '>',
                "quot" => '"',
                "apos" => '\'',
                "sol" => '/',
                "bsol" => '\\',
                "nbsp" => ' ',
                _ => {
                    out.push_str(&tail[..=end]);
                    rest = &tail[end + 1..];
                    continue;
                }
            })
        };
        match decoded {
            Some(ch) => {
                out.push(ch);
                rest = &tail[end + 1..];
            }
            None => {
                out.push_str(&tail[..=end]);
                rest = &tail[end + 1..];
            }
        }
    }
    out.push_str(rest);
    out
}

/// `Users\<name>` and legacy `Documents and Settings\<name>`, including the JSON double-escaped
/// and UNC forms.
fn redact_users_paths(text: &str) -> String {
    let text = redact_after_prefix(text, "users");
    redact_after_prefix(&text, "documents and settings")
}

fn redact_after_prefix(text: &str, prefix: &str) -> String {
    let lower = text.to_ascii_lowercase();
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut last = 0;
    let mut search = 0;
    while let Some(rel) = lower[search..].find(prefix) {
        let at = search + rel;
        if at > 0 && bytes[at - 1].is_ascii_alphanumeric() {
            search = at + prefix.len();
            continue;
        }
        let after = at + prefix.len();
        let tail = &text[after..];
        let down = &lower[after..];
        let separator = if down.starts_with("%5c") {
            3
        } else if tail.starts_with("\\\\") {
            2
        } else if tail.starts_with('\\') || tail.starts_with('/') {
            1
        } else {
            search = after;
            continue;
        };
        let name_start = after + separator;
        // A Windows account name can hold spaces (`Alice Smith`); only a path separator ends it.
        let name_len = text[name_start..]
            .find(['\\', '/', '"', '\'', ',', ')', '%'])
            .unwrap_or(text.len() - name_start);
        if name_len == 0 {
            search = name_start;
            continue;
        }
        let name = &text[name_start..name_start + name_len];
        if is_redacted_name(name) {
            search = name_start + name_len;
            continue;
        }
        out.push_str(&text[last..name_start]);
        out.push_str("<redacted>");
        last = name_start + name_len;
        search = last;
    }
    out.push_str(&text[last..]);
    out
}

/// Windows/Unix environment-variable home forms: `%USERPROFILE%\Alice`, `$HOME/Alice`,
/// `${HOME}/Alice`. Only the user name after the separator is replaced.
fn redact_env_homes(text: &str) -> String {
    let lower = text.to_ascii_lowercase();
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut last = 0;
    let mut search = 0;
    while search < bytes.len() {
        let hit = [
            "%userprofile%",
            "%appdata%",
            "%localappdata%",
            "${home}",
            "$home",
        ]
        .iter()
        .filter_map(|marker| {
            lower[search..]
                .find(marker)
                .map(|at| (search + at, *marker))
        })
        .min_by_key(|(at, _)| *at);
        let Some((at, marker)) = hit else {
            break;
        };
        let after = at + marker.len();
        if after >= bytes.len() || !matches!(bytes[after], b'\\' | b'/') {
            search = after;
            continue;
        }
        let mut name_start = after + 1;
        while name_start < bytes.len() && matches!(bytes[name_start], b'\\' | b'/') {
            name_start += 1;
        }
        let name_end = text[name_start..]
            .find(|ch: char| {
                matches!(
                    ch,
                    '\\' | '/' | '"' | '\'' | ',' | ')' | '%' | ';' | '?' | '#'
                )
            })
            .map_or(text.len(), |n| name_start + n);
        if name_end == name_start || is_redacted_name(&text[name_start..name_end]) {
            search = after + 1;
            continue;
        }
        out.push_str(&text[last..name_start]);
        out.push_str("<redacted>");
        last = name_end;
        search = name_end;
    }
    out.push_str(&text[last..]);
    out
}

/// Absolute private paths anywhere, including after `=`, `(`, a quote or `file://`.
fn redact_private_paths(text: &str) -> String {
    // The leading separator is matched separately from the name: no shipped data may contain the
    // contiguous absolute-root marker the PE development-path scan looks for.
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    while i < bytes.len() {
        if let Some(root) = private_root_len(bytes, i) {
            out.push_str("<path>");
            i += root;
        } else if is_drive_root(bytes, i) && !is_drive_user_path(bytes, i) {
            out.push_str("<path>");
            i += 3;
        } else {
            let ch = text[i..].chars().next().unwrap_or('?');
            out.push(ch);
            i += ch.len_utf8();
            continue;
        }
        while i < bytes.len()
            && !matches!(
                bytes[i],
                b'"' | b'\''
                    | b')'
                    | b']'
                    | b'}'
                    | b','
                    | b';'
                    | b'<'
                    | b'>'
                    | b' '
                    | b'\t'
                    | b'\r'
                    | b'\n'
            )
        {
            i += 1;
        }
    }
    out
}

fn is_drive_root(bytes: &[u8], i: usize) -> bool {
    i + 2 < bytes.len()
        && bytes[i].is_ascii_alphabetic()
        && bytes[i + 1] == b':'
        && matches!(bytes[i + 2], b'\\' | b'/')
        // A drive letter stands at a token boundary; without this `https:`/`file:` would look
        // like drive `s:`/`e:` and the URL scheme would be eaten.
        && (i == 0 || !bytes[i - 1].is_ascii_alphanumeric())
}

/// A Windows path under a user profile keeps its folders readable; only the account name was
/// replaced by the user-path pass. JSON double escaping may leave extra separators here.
fn is_drive_user_path(bytes: &[u8], i: usize) -> bool {
    if !is_drive_root(bytes, i) {
        return false;
    }
    let mut at = i + 3;
    while at < bytes.len() && bytes[at] == b'\\' {
        at += 1;
    }
    for prefix in [&b"users"[..], &b"documents and settings"[..]] {
        if bytes.len() >= at + prefix.len()
            && bytes[at..at + prefix.len()].eq_ignore_ascii_case(prefix)
            && matches!(bytes.get(at + prefix.len()), Some(b'\\') | Some(b'/'))
        {
            return true;
        }
    }
    false
}

/// Length of a private POSIX/backslash root at `i`, including its leading separator.
fn private_root_len(bytes: &[u8], i: usize) -> Option<usize> {
    let separator = match bytes.get(i) {
        Some(b'/') => b'/',
        Some(b'\\') => b'\\',
        Some(b'~') if bytes.get(i + 1) == Some(&b'/') => return Some(2),
        _ => return None,
    };
    let tail = &bytes[i + 1..];
    for name in [
        &b"mnt"[..],
        &b"media"[..],
        &b"run/media"[..],
        &b"srv"[..],
        &b"root"[..],
        &b"opt"[..],
        &b"home"[..],
        &b"var/lib"[..],
    ] {
        if tail.starts_with(name) && tail.get(name.len()) == Some(&separator) {
            return Some(1 + name.len() + 1);
        }
    }
    None
}

/// A UNC path (`\\server\share\file`) is private end to end, including the file name.
fn redact_unc_paths(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'\\'
            && bytes.get(i + 1) == Some(&b'\\')
            && (i == 0 || bytes[i - 1] != b'\\')
            // `C:\\Users` is a drive path, not a UNC share.
            && (i == 0 || bytes[i - 1] != b':')
        {
            let mut server = i + 2;
            while server < bytes.len()
                && !matches!(
                    bytes[server],
                    b'\\' | b'/' | b' ' | b'\t' | b'"' | b'\'' | b',' | b')' | b']' | b'}'
                )
            {
                server += 1;
            }
            if server > i + 2 && server < bytes.len() && matches!(bytes[server], b'\\' | b'/') {
                let mut end = server;
                while end < bytes.len()
                    && !matches!(
                        bytes[end],
                        b' ' | b'\t' | b'"' | b'\'' | b',' | b')' | b']' | b'}' | b'<' | b'>'
                    )
                {
                    end += 1;
                }
                out.push_str("\\\\<redacted>");
                i = end;
                continue;
            }
        }
        let ch = text[i..].chars().next().unwrap_or('?');
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

fn is_host_char(byte: u8) -> bool {
    byte.is_ascii_alphanumeric() || matches!(byte, b'.' | b'-' | b'_')
}

fn is_private_host(host: &str) -> bool {
    let decoded = host
        .replace("%2E", ".")
        .replace("%2e", ".")
        .replace("%2D", "-")
        .replace("%2d", "-");
    let host = decoded.trim_end_matches('.').to_ascii_lowercase();
    [
        ".lan",
        ".local",
        ".home",
        ".internal",
        ".home.arpa",
        ".corp",
        ".localdomain",
    ]
    .iter()
    .any(|suffix| host.ends_with(suffix))
}

/// A bare hostname token that must not leave the machine.
///
/// IP literals are left to the IP pass. A three-or-more-label name is private only when it has a
/// letter in a label and a plausible alphabetic TLD, so versions (`1.2.3`, `v0.1.0`,
/// `10.0.19045`) and file names (`BUILD-INFO.txt`) survive.
fn is_private_host_token(host: &str) -> bool {
    let bare = host.trim_matches(['[', ']']).trim_end_matches('.');
    if bare.parse::<std::net::IpAddr>().is_ok() {
        return false;
    }
    if is_private_host(bare) {
        return true;
    }
    let labels: Vec<&str> = bare.split('.').collect();
    if labels.len() < 3 {
        return false;
    }
    let has_letter_label = labels
        .iter()
        .any(|label| label.chars().any(|ch| ch.is_ascii_alphabetic()));
    let tld = labels[labels.len() - 1];
    has_letter_label && tld.len() >= 2 && tld.chars().all(|ch| ch.is_ascii_alphabetic())
}

/// A one-label name with a root dot (`myhost.`). A sentence-ending word (`failed.`, `VS.`) looks
/// the same, so it only counts as a host when it stands alone or follows a host key.
fn dotted_single_label(token: &str) -> bool {
    let bare = token.trim_matches(['[', ']']);
    if !bare.ends_with('.') {
        return false;
    }
    let name = bare.trim_end_matches('.');
    !name.is_empty() && !name.contains('.') && name.chars().any(|ch| ch.is_ascii_alphabetic())
}

fn host_context_before(text: &str, start: usize) -> bool {
    let trimmed = text[..start].trim_end();
    if trimmed.ends_with("://") || trimmed.ends_with("\\\\") || trimmed.ends_with('@') {
        return true;
    }
    let trimmed = trimmed.trim_end_matches(['=', ':', '(', '"', '\'', ' ']);
    let word_start = trimmed
        .rfind(|ch: char| !ch.is_ascii_alphanumeric() && ch != '_' && ch != '-')
        .map_or(0, |at| at + 1);
    matches!(
        trimmed[word_start..].to_ascii_lowercase().as_str(),
        "host"
            | "hostname"
            | "server"
            | "addr"
            | "address"
            | "peer"
            | "dns"
            | "domain"
            | "url"
            | "uri"
            | "name"
    )
}

fn split_host_port(authority: &str) -> (&str, Option<&str>) {
    if let Some(end) = authority.find(']') {
        if authority.starts_with('[') {
            let host = &authority[..=end];
            let port = authority[end + 1..].strip_prefix(':');
            return (host, port);
        }
    }
    if let Some((host, port)) = authority.rsplit_once(':') {
        if !host.contains(':') && !port.is_empty() && port.chars().all(|ch| ch.is_ascii_digit()) {
            return (host, Some(port));
        }
    }
    (authority, None)
}

fn redact_authority(authority: &str) -> String {
    let (userinfo, hostport) = match authority.rsplit_once('@') {
        Some((userinfo, hostport)) => (Some(userinfo), hostport),
        None => (None, authority),
    };
    let (host, port) = split_host_port(hostport);
    let bare = host.trim_matches(['[', ']']);
    // An IP literal stays (the IP pass classifies it); a private or multi-label name is replaced.
    let keep_host = bare.parse::<std::net::IpAddr>().is_ok()
        || (bare.contains('.') && !is_private_host_token(bare) && !dotted_single_label(host));
    let mut out = String::new();
    if userinfo.is_some() {
        out.push_str("<redacted>@");
    }
    if keep_host {
        out.push_str(host);
    } else {
        out.push_str("<host>");
    }
    if let Some(port) = port {
        out.push(':');
        out.push_str(port);
    }
    out
}

/// `user:pass@host` without a scheme.
fn redact_userinfo(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut last = 0;
    for (i, byte) in bytes.iter().enumerate() {
        if *byte != b'@' {
            continue;
        }
        let start = (0..i)
            .rev()
            .find(|&j| {
                matches!(
                    bytes[j],
                    b' ' | b'\t'
                        | b'\r'
                        | b'\n'
                        | b'"'
                        | b'\''
                        | b'('
                        | b')'
                        | b'<'
                        | b'>'
                        | b','
                        | b';'
                )
            })
            .map_or(0, |j| j + 1);
        let authority = text[start..i]
            .rfind("://")
            .map_or(start, |at| start + at + 3);
        if text[authority..i].contains(':') && !text[authority..i].contains('@') {
            out.push_str(&text[last..authority]);
            out.push_str("<redacted>");
            last = i;
        }
    }
    out.push_str(&text[last..]);
    out
}

/// Private hostnames anywhere and single-label hosts in URLs.
fn redact_hosts(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i..].starts_with(b"://") {
            out.push_str("://");
            i += 3;
            let start = i;
            while i < bytes.len()
                && !matches!(
                    bytes[i],
                    b'/' | b'?' | b'#' | b'"' | b'\'' | b' ' | b'\t' | b'\r' | b'\n' | b')'
                )
            {
                i += 1;
            }
            out.push_str(&redact_authority(&text[start..i]));
            continue;
        }
        if is_host_char(bytes[i]) {
            let start = i;
            while i < bytes.len() && is_host_char(bytes[i]) {
                i += 1;
            }
            let token = &text[start..i];
            let private = is_private_host_token(token)
                || (dotted_single_label(token)
                    && (text.trim() == token || host_context_before(text, start)));
            if private {
                out.push_str("<host>");
            } else {
                out.push_str(token);
            }
            continue;
        }
        let ch = text[i..].chars().next().unwrap_or('?');
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

/// Room codes in `/join/<code>` and `/room/<code>` paths, plus 4-4 and 4-4-4 invite codes.
fn redact_room_codes(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    let mut rest = text;
    loop {
        let Some((at, marker)) = ["/join/", "/room/"]
            .iter()
            .filter_map(|marker| rest.find(marker).map(|at| (at, *marker)))
            .min_by_key(|(at, _)| *at)
        else {
            out.push_str(rest);
            break;
        };
        let start = at + marker.len();
        out.push_str(&rest[..start]);
        let tail = &rest[start..];
        let len = tail
            .find(|ch: char| !(ch.is_ascii_alphanumeric() || ch == '-' || ch == '_'))
            .unwrap_or(tail.len());
        let code = &tail[..len];
        if code.len() >= 4 {
            out.push_str("<redacted>");
        } else {
            out.push_str(code);
        }
        rest = &tail[len..];
    }
    redact_invite_codes(&out)
}

/// Legacy `XXXX-XXXX` and the 12-character `XXXX-XXXX-XXXX` invite code.
///
/// A three-group code is always a code. A two-group lowercase token (`read-only`) could be an
/// ordinary hyphenated word, so only the uppercase/digit legacy form is redacted bare; labelled
/// lowercase codes are handled by the `room:`/`code=` value rule.
fn redact_invite_codes(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    while i < bytes.len() {
        if let Some((len, groups)) = invite_code_len(bytes, i) {
            let end = i + len;
            let before_ok =
                i == 0 || !(bytes[i - 1].is_ascii_alphanumeric() || bytes[i - 1] == b'-');
            let after_ok =
                end == bytes.len() || !(bytes[end].is_ascii_alphanumeric() || bytes[end] == b'-');
            let legacy_upper = groups == 3
                || bytes[i..end].iter().all(|byte| {
                    byte.is_ascii_uppercase() || byte.is_ascii_digit() || *byte == b'-'
                });
            if before_ok && after_ok && legacy_upper {
                out.push_str("<redacted>");
                i = end;
                continue;
            }
        }
        let ch = text[i..].chars().next().unwrap_or('?');
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

const CROCKFORD: &[u8] = b"0123456789ABCDEFGHJKMNPQRSTVWXYZ";

fn is_crockford(byte: u8) -> bool {
    CROCKFORD.contains(&byte.to_ascii_uppercase())
}

/// A bare 12-character Crockford room code as a whole token.
///
/// Only a token with both letters and digits is considered, and only after a room/code key or
/// when it is a known value: a 12-letter word is left alone, so ordinary text survives.
fn redact_ungrouped_codes(text: &str, known: &KnownValues) -> String {
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    while i < bytes.len() {
        if i + 12 <= bytes.len()
            && bytes[i..i + 12].iter().all(|byte| is_crockford(*byte))
            && (i == 0 || (!is_word_byte(bytes[i - 1]) && bytes[i - 1] != b'-'))
            && (i + 12 == bytes.len() || (!is_word_byte(bytes[i + 12]) && bytes[i + 12] != b'-'))
        {
            let token = &text[i..i + 12];
            let has_digit = token.bytes().any(|byte| byte.is_ascii_digit());
            let has_letter = token.bytes().any(|byte| byte.is_ascii_alphabetic());
            if has_digit && has_letter && (known.covers_token(token) || code_key_before(text, i)) {
                out.push_str("<redacted>");
                i += 12;
                continue;
            }
        }
        let ch = text[i..].chars().next().unwrap_or('?');
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

fn code_key_before(text: &str, start: usize) -> bool {
    let trimmed = text[..start].trim_end();
    let trimmed = trimmed.trim_end_matches(['=', ':', '(', '"', '\'', ' ']);
    let word_start = trimmed
        .rfind(|ch: char| !ch.is_ascii_alphanumeric() && ch != '_' && ch != '-')
        .map_or(0, |at| at + 1);
    matches!(
        trimmed[word_start..].to_ascii_lowercase().as_str(),
        "room"
            | "code"
            | "roomcode"
            | "room-code"
            | "room_code"
            | "join"
            | "invite"
            | "key"
            | "passcode"
    )
}

fn invite_code_len(bytes: &[u8], i: usize) -> Option<(usize, u8)> {
    let mut at = i;
    for _ in 0..4 {
        if at < bytes.len() && bytes[at].is_ascii_alphanumeric() {
            at += 1;
        } else {
            return None;
        }
    }
    if at >= bytes.len() || bytes[at] != b'-' {
        return None;
    }
    at += 1;
    for _ in 0..4 {
        if at < bytes.len() && bytes[at].is_ascii_alphanumeric() {
            at += 1;
        } else {
            return None;
        }
    }
    if at + 5 <= bytes.len()
        && bytes[at] == b'-'
        && bytes[at + 1..at + 5].iter().all(u8::is_ascii_alphanumeric)
    {
        return Some((at + 5 - i, 3));
    }
    Some((at - i, 2))
}

/// MAC addresses in colon, hyphen, dotted and plain forms. They are their own class (`mac`), not
/// an IPv6 `internet` address, so a report still says what kind of identifier was involved.
fn redact_macs(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    while i < bytes.len() {
        if let Some(len) = mac_len(bytes, i) {
            let end = i + len;
            let before_ok = i == 0
                || !(bytes[i - 1].is_ascii_alphanumeric()
                    || matches!(bytes[i - 1], b':' | b'-' | b'.'));
            let after_ok = end == bytes.len()
                || !(bytes[end].is_ascii_alphanumeric()
                    || matches!(bytes[end], b':' | b'-' | b'.'));
            if before_ok && after_ok {
                out.push_str("mac");
                i = end;
                continue;
            }
        }
        let ch = text[i..].chars().next().unwrap_or('?');
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

fn is_hex_byte(byte: u8) -> bool {
    byte.is_ascii_hexdigit()
}

/// Length of a MAC at `i`, if one starts there.
fn mac_len(bytes: &[u8], i: usize) -> Option<usize> {
    // 00:1A:2B:3C:4D:5E or 00-1A-2B-3C-4D-5E.
    if i + 17 <= bytes.len() && is_hex_byte(bytes[i]) && is_hex_byte(bytes[i + 1]) {
        let separator = bytes[i + 2];
        if matches!(separator, b':' | b'-') {
            let mut ok = true;
            for group in 0..6 {
                let at = i + group * 3;
                if !is_hex_byte(bytes[at]) || !is_hex_byte(bytes[at + 1]) {
                    ok = false;
                    break;
                }
                if group < 5 && bytes[at + 2] != separator {
                    ok = false;
                    break;
                }
            }
            if ok {
                return Some(17);
            }
        }
    }
    // 001a.2b3c.4d5e.
    if i + 14 <= bytes.len()
        && bytes[i + 4] == b'.'
        && bytes[i + 9] == b'.'
        && (0..4).all(|at| is_hex_byte(bytes[i + at]))
        && (5..9).all(|at| is_hex_byte(bytes[i + at]))
        && (10..14).all(|at| is_hex_byte(bytes[i + at]))
    {
        return Some(14);
    }
    // 001A2B3C4D5E.
    if i + 12 <= bytes.len() && (0..12).all(|at| is_hex_byte(bytes[i + at])) {
        return Some(12);
    }
    None
}

/// The words whose value must not leave the machine. `authorization`/`cookie` redact the rest
/// of the line; the others redact the value token.
const SECRET_WORDS: &[&str] = &[
    "npid",
    "player_id",
    "player id",
    "friendnew",
    "online id",
    "online_id",
    "account",
    "token",
    "password",
    "passwd",
    "secret",
    "api_key",
    "api key",
    "api-key",
    "apikey",
    "room code",
    "room_code",
    "room-code",
    "roomcode",
    "room:",
    "room=",
    "code=",
    "code:",
    "cookie",
    "set-cookie",
    "authorization",
    "pass",
    "pwd",
    "bearer",
];

fn find_secret(lower: &str, from: usize) -> Option<(usize, &'static str)> {
    SECRET_WORDS
        .iter()
        .filter_map(|word| lower[from..].find(word).map(|at| (from + at, *word)))
        .min_by_key(|(at, _)| *at)
}

fn is_rest_of_line_secret(word: &str) -> bool {
    matches!(word, "cookie" | "set-cookie" | "authorization")
}

fn continues_after_value(word: &str) -> bool {
    matches!(
        word,
        "token"
            | "password"
            | "passwd"
            | "secret"
            | "api_key"
            | "api key"
            | "api-key"
            | "apikey"
            | "bearer"
            | "pass"
            | "pwd"
    )
}

struct SecretOutcome {
    text: String,
    continuation: u8,
}

/// Redact the first secret value on one line. A split value sets `continuation` for the next
/// line(s); the caller redacts their leading tokens.
fn redact_first_secret(line: &str) -> SecretOutcome {
    let lower = line.to_ascii_lowercase();
    let bytes = line.as_bytes();
    let mut search = 0;
    while let Some((at, word)) = find_secret(&lower, search) {
        let key_end = at + word.len();
        let before_ok = at == 0 || !bytes[at - 1].is_ascii_alphanumeric();
        let after_ok = word.ends_with(':')
            || word.ends_with('=')
            || key_end >= bytes.len()
            || !is_word_byte(bytes[key_end]);
        if !before_ok || !after_ok {
            search = key_end.max(at + 1);
            continue;
        }
        let rest_of_line = is_rest_of_line_secret(word);
        let mut start = key_end;
        // `PASSWD = value` / `passwd : value`: spaces on both sides of the separator.
        while start < bytes.len() && matches!(bytes[start], b' ' | b'\t') {
            start += 1;
        }
        if start < bytes.len() && matches!(bytes[start], b'=' | b':') {
            start += 1;
        }
        while start < bytes.len() && matches!(bytes[start], b' ' | b'\t' | b'\r') {
            start += 1;
        }
        if start < bytes.len() && value_is_redacted(line, start) {
            // Already replaced by an earlier pass (a player label is not a secret to erase).
            let after = start + line[start..].chars().next().map_or(1, char::len_utf8);
            search = key_end.max(after);
            continue;
        }
        let mut end = start;
        if rest_of_line {
            end = bytes.len();
        } else if start < bytes.len() && matches!(bytes[start], b'"' | b'\'') {
            // `password: "correct horse"`: the spaces inside the quotes are part of the value.
            let quote = bytes[start];
            end = start + 1;
            while end < bytes.len() {
                if bytes[end] == b'\\' && end + 1 < bytes.len() {
                    end += 2;
                    continue;
                }
                if bytes[end] == quote {
                    end += 1;
                    break;
                }
                end += 1;
            }
        } else {
            while end < bytes.len() && !is_secret_value_end(bytes[end]) {
                end += 1;
            }
        }
        if end == start {
            return SecretOutcome {
                text: line.to_string(),
                continuation: 1,
            };
        }
        let mut out = String::with_capacity(line.len());
        out.push_str(&line[..start]);
        out.push_str("<redacted>");
        out.push_str(&line[end..]);
        let mut continuation = 0;
        if rest_of_line {
            let value = line[start..end].trim();
            if value.eq_ignore_ascii_case("bearer") || value.eq_ignore_ascii_case("basic") {
                continuation = 2;
            }
        } else if end == bytes.len() && continues_after_value(word) {
            let value = line[start..end].trim_end();
            continuation = if value.ends_with('"') || value.ends_with('\'') {
                1
            } else {
                2
            };
        }
        return SecretOutcome {
            text: out,
            continuation,
        };
    }
    SecretOutcome {
        text: line.to_string(),
        continuation: 0,
    }
}

fn is_secret_value_end(byte: u8) -> bool {
    matches!(
        byte,
        b' ' | b'\t' | b'\r' | b'\n' | b'&' | b',' | b';' | b')' | b']' | b'}'
    )
}

/// `account`/`npid`/`id` followed by `0x<hex>`: the NP account id and similar.
///
/// `account "name" (0x<16 hex>)` keeps arbitrary text between the key and the id; the shorter
/// keys (`npid`, `id`) require the hex value to follow directly. `id` is only replaced for a
/// full 16-hex account id, so `error id 0x80070005` keeps its Windows error code.
fn redact_keyed_hex(text: &str) -> String {
    let lower = text.to_ascii_lowercase();
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut last = 0;
    let mut search = 0;
    while search < bytes.len() {
        let hit = ["account", "npid", "id"]
            .iter()
            .filter_map(|key| lower[search..].find(key).map(|rel| (search + rel, *key)))
            .filter(|(at, key)| {
                let before_ok =
                    *at == 0 || !(bytes[*at - 1].is_ascii_alphanumeric() || bytes[*at - 1] == b'_');
                let end = *at + key.len();
                let after_ok = end >= bytes.len()
                    || !(bytes[end].is_ascii_alphanumeric() || bytes[end] == b'_');
                before_ok && after_ok
            })
            .min_by_key(|(at, _)| *at);
        let Some((at, key)) = hit else {
            break;
        };
        let key_end = at + key.len();
        let window_end = if key == "account" {
            (key_end + 64).min(bytes.len())
        } else {
            bytes.len()
        };
        let mut start_at = key_end;
        if key != "account" {
            while start_at < window_end && matches!(bytes[start_at], b' ' | b'\t') {
                start_at += 1;
            }
            if start_at < window_end && matches!(bytes[start_at], b'=' | b':') {
                start_at += 1;
            }
            while start_at < window_end && matches!(bytes[start_at], b' ' | b'\t') {
                start_at += 1;
            }
        }
        let Some(rel) = lower[start_at..window_end].find("0x") else {
            search = key_end.max(at + 1);
            continue;
        };
        let start = start_at + rel;
        if start > 0 && bytes[start - 1].is_ascii_alphanumeric() {
            search = start + 2;
            continue;
        }
        let mut end = start + 2;
        while end < bytes.len() && bytes[end].is_ascii_hexdigit() {
            end += 1;
        }
        let digits = end - start - 2;
        let redact = if key == "id" {
            digits == 16
        } else {
            digits >= 4
        };
        if redact {
            out.push_str(&text[last..start]);
            out.push_str("<redacted>");
            last = end;
            search = end;
        } else {
            search = key_end.max(at + 1);
        }
    }
    out.push_str(&text[last..]);
    out
}

/// A bare 9+ digit account id after `user`, `player` or `id`.
fn redact_bare_ids(text: &str) -> String {
    let lower = text.to_ascii_lowercase();
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut last = 0;
    let mut search = 0;
    while let Some((at, key_len)) = find_bare_id_key(&lower, search) {
        let mut i = at + key_len;
        while i < bytes.len() && matches!(bytes[i], b' ' | b'\t') {
            i += 1;
        }
        if i < bytes.len() && matches!(bytes[i], b'=' | b':') {
            i += 1;
            while i < bytes.len() && matches!(bytes[i], b' ' | b'\t') {
                i += 1;
            }
        }
        let start = i;
        while i < bytes.len() && bytes[i].is_ascii_digit() {
            i += 1;
        }
        if i - start >= 9 {
            out.push_str(&text[last..start]);
            out.push_str("<redacted>");
            last = i;
            search = i;
        } else {
            search = at + key_len;
        }
    }
    out.push_str(&text[last..]);
    out
}

fn find_bare_id_key(lower: &str, from: usize) -> Option<(usize, usize)> {
    ["user", "player", "id"]
        .iter()
        .filter_map(|key| {
            lower[from..]
                .find(key)
                .map(|at| (from + at, key.len()))
                .filter(|(at, _len)| *at == 0 || !lower.as_bytes()[*at - 1].is_ascii_alphanumeric())
        })
        .min_by_key(|(at, _)| *at)
}

fn is_ip_token_byte(byte: u8) -> bool {
    byte.is_ascii_alphanumeric() || matches!(byte, b':' | b'.' | b'[' | b']' | b'%' | b'-' | b'_')
}

fn redact_ips(text: &str) -> String {
    let text = redact_ipv4_anywhere(text);
    redact_ip_tokens(&text)
}

/// Any IPv4 literal, with or without brackets/port and with any punctuation around it.
fn redact_ipv4_anywhere(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    while i < bytes.len() {
        if let Some((end, parts, port)) = ipv4_at(bytes, i) {
            let class = classify_ipv4(&parts);
            out.push_str(class);
            if let Some(port) = port {
                out.push(':');
                out.push_str(port);
            }
            i = end;
            continue;
        }
        let ch = text[i..].chars().next().unwrap_or('?');
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

/// Match `[?]d{1,3}.d{1,3}.d{1,3}.d{1,3}[]?(:port)?` at `i`.
fn ipv4_at(bytes: &[u8], i: usize) -> Option<(usize, [u16; 4], Option<&str>)> {
    let bracketed = bytes.get(i) == Some(&b'[');
    let mut at = if bracketed { i + 1 } else { i };
    if at > 0 {
        let before = bytes[at - 1];
        if before.is_ascii_digit() || before == b'.' {
            return None;
        }
    }
    let mut parts = [0u16; 4];
    for (index, part) in parts.iter_mut().enumerate() {
        let start = at;
        while at < bytes.len() && at - start < 3 && bytes[at].is_ascii_digit() {
            at += 1;
        }
        if at == start || (at < bytes.len() && bytes[at].is_ascii_digit()) {
            return None;
        }
        *part = std::str::from_utf8(&bytes[start..at]).ok()?.parse().ok()?;
        // An octet is 0-255. Without this a driver version such as 32.0.15.6614 matched as an
        // IPv4 address and the GPU line became "internet" (issue #9).
        if *part > 255 {
            return None;
        }
        if index < 3 {
            if at >= bytes.len() || bytes[at] != b'.' {
                return None;
            }
            at += 1;
        }
    }
    if at < bytes.len() {
        if bytes[at].is_ascii_digit() {
            return None;
        }
        if bytes[at] == b'.' && at + 1 < bytes.len() && bytes[at + 1].is_ascii_digit() {
            return None;
        }
    }
    if bracketed {
        if at >= bytes.len() || bytes[at] != b']' {
            return None;
        }
        at += 1;
    }
    let mut port = None;
    if at < bytes.len() && bytes[at] == b':' && at + 1 < bytes.len() {
        let start = at + 1;
        let mut end = start;
        while end < bytes.len() && bytes[end].is_ascii_alphanumeric() {
            end += 1;
        }
        if end > start {
            port = std::str::from_utf8(&bytes[start..end]).ok();
            at = end;
        }
    }
    Some((at, parts, port))
}

fn classify_ipv4(parts: &[u16; 4]) -> &'static str {
    match parts {
        [127, ..] => "local",
        [10, ..] | [192, 168, ..] | [169, 254, ..] => "LAN",
        [172, second, ..] if (16..=31).contains(second) => "LAN",
        // RFC 6598 shared address space: a carrier NAT, not a public address and not a home LAN.
        [100, second, ..] if (64..=127).contains(second) => "CGNAT",
        _ => "internet",
    }
}

fn redact_ip_tokens(text: &str) -> String {
    let bytes = text.as_bytes();
    let mut out = String::with_capacity(text.len());
    let mut i = 0;
    while i < bytes.len() {
        if is_ip_token_byte(bytes[i]) {
            let start = i;
            while i < bytes.len() && is_ip_token_byte(bytes[i]) {
                i += 1;
            }
            out.push_str(&redact_ip_token(&text[start..i]));
            continue;
        }
        let ch = text[i..].chars().next().unwrap_or('?');
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

fn redact_ip_token(token: &str) -> String {
    // Trailing sentence punctuation belongs to the line, not the address.
    let core = token.trim_end_matches('.');
    let dots = &token[core.len()..];
    if core.is_empty() {
        return token.to_string();
    }
    let redacted = redact_ip_core(core);
    format!("{redacted}{dots}")
}

fn redact_ip_core(token: &str) -> String {
    // Bracketed IPv6 with a port: [::1]:31333.
    if let Some((host, port)) = token.rsplit_once("]:") {
        if !host.is_empty() && port.chars().all(|ch| ch.is_ascii_digit()) {
            if let Some(class) = ipv6_class(host.trim_start_matches('[')) {
                return format!("{class}:{port}");
            }
        }
    }
    // IPv4 with an optional port: 192.168.1.5:31333 or 192.168.1.5:http.
    if let Some((host, port)) = token.split_once(':') {
        if !host.contains(':') {
            if let Some(class) = ipv4_class(host) {
                return if port.is_empty() {
                    class.to_string()
                } else {
                    format!("{class}:{port}")
                };
            }
        }
    }
    if let Some(class) = ipv4_class(token.trim_matches(['[', ']'])) {
        return class.to_string();
    }
    if let Some(class) = ipv6_class(token.trim_matches(['[', ']'])) {
        return class.to_string();
    }
    token.to_string()
}

fn ipv4_class(token: &str) -> Option<&'static str> {
    let parts: Vec<&str> = token.split('.').collect();
    if parts.len() != 4
        || parts
            .iter()
            .any(|part| part.is_empty() || !part.chars().all(|ch| ch.is_ascii_digit()))
    {
        return None;
    }
    let octets: Vec<u8> = parts.iter().filter_map(|part| part.parse().ok()).collect();
    if octets.len() != 4 {
        return None;
    }
    Some(match octets.as_slice() {
        [127, ..] => "local",
        [10, ..] | [192, 168, ..] | [169, 254, ..] => "LAN",
        [172, second, ..] if (16..=31).contains(second) => "LAN",
        [100, second, ..] if (64..=127).contains(second) => "CGNAT",
        _ => "internet",
    })
}

fn ipv6_class(token: &str) -> Option<&'static str> {
    let token = token.trim_end_matches('.');
    // An IPv6 zone id (`fe80::1%eth0`) is part of the address for privacy purposes. It is a
    // plain interface name, never arbitrary text.
    let (address, zone) = match token.split_once('%') {
        Some((address, zone)) => (address, Some(zone)),
        None => (token, None),
    };
    if let Some(zone) = zone {
        if zone.is_empty()
            || !zone
                .chars()
                .all(|ch| ch.is_ascii_alphanumeric() || matches!(ch, '_' | '-' | '.'))
        {
            return None;
        }
    }
    // Proper IPv6 syntax only: 2+ colons, segments of 1-4 hex digits, at most one `::`, and an
    // optional trailing dotted IPv4. This keeps C++ qualified names such as `nu::Network` and
    // `Toolkit::NP::Main` and clock times such as `12:34:56` away from the IP pass.
    if address.matches(':').count() < 2 || address.parse::<std::net::Ipv6Addr>().is_err() {
        return None;
    }
    if address == "::1"
        || address.starts_with("fe80")
        || address.starts_with("fc")
        || address.starts_with("fd")
    {
        Some("LAN")
    } else {
        Some("internet")
    }
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    #[test]
    fn driver_versions_are_not_ipv4_addresses() {
        // The GPU line carries the driver version; 32.0.15.6614 is not an address (octet 6614),
        // and 31.0.12029.10015 / 20.19.15.5123 are not either. Before #9 the first became
        // "internet" and the line read "NVIDIA internet".
        for line in [
            "GPU: NVIDIA GeForce RTX 4090 | NVIDIA 32.0.15.6614 | Vulkan 1.3.280 | 24564 MiB usable",
            "GPU: AMD Radeon RX 6800 | AMD 31.0.12029.10015 | Vulkan 1.3.280 | 16368 MiB usable",
            "GPU: Intel(R) Arc(TM) A770 | Intel 20.19.15.5123 | Vulkan 1.3.280 | 8192 MiB usable",
        ] {
            assert_eq!(redact_text(line, None), line, "driver version rewritten");
        }
        // A real address is still redacted, and keeps its network class and port.
        assert_eq!(
            redact_text("peer 203.0.113.7:31333", None),
            "peer internet:31333"
        );
        assert_eq!(redact_text("peer 8.8.8.8", None), "peer internet");
        let gpu = "GPU: Quadro M5000 | NVIDIA 580.65.06 | Vulkan 1.3.280";
        assert_eq!(redact_text(gpu, None), gpu);
    }

    #[test]
    fn jsonl_redaction_keeps_each_record_valid_and_escaped() {
        let input = concat!(
            r#"{"type":"line","n":4,"text":"{\"type\":\"progress\",\"step\":1,\"name\":\"Reading the game image\",\"pct\":100}"}"#,
            "\n",
            r#"{"type":"line","n":5,"text":"peer 203.0.113.7 and \"quoted\" at /opt/My Port/user"}"#,
            "\n",
            r#"{"type":"exit","code":0,"advice":null}"#,
            "\n",
            // A dynamic key is redacted too, not only a value.
            r#"{"C:\\Users\\Alice\\key":1,"text":"ok"}"#,
            "\n",
            // A cut tail is not valid JSON; it must survive without panicking.
            r#"{"type":"line","text":"truncated"#,
        );
        let known = KnownValues::from_values(["/opt/My Port"]);
        let mut pseudonyms = Pseudonyms::from_seeds(known.identity_values());
        harvest_identities(input, &mut pseudonyms);
        let out = redact_jsonl(input, &known, &pseudonyms, None);
        let lines: Vec<&str> = out.split_inclusive('\n').collect();
        assert_eq!(lines.len(), 5);
        for line in lines.iter().take(4) {
            serde_json::from_str::<serde_json::Value>(line.trim_end())
                .unwrap_or_else(|error| panic!("invalid JSONL after redaction: {error}: {line}"));
        }
        let first: serde_json::Value = serde_json::from_str(lines[0].trim_end()).unwrap();
        let text = first["text"].as_str().unwrap();
        let nested: serde_json::Value = serde_json::from_str(text).unwrap();
        assert_eq!(nested["type"], "progress");
        assert_eq!(nested["pct"], 100);
        // The nested quotes are escaped once, by serde, not left raw.
        assert!(lines[0].contains(r#"\"type\":\"progress\""#), "{}", lines[0]);
        assert!(!lines[0].contains(r#""text":"{"type""#), "{}", lines[0]);
        assert!(!out.contains("203.0.113.7"), "{out}");
        assert!(!out.contains("/opt/My Port"), "{out}");
        assert!(out.contains(r#"\"quoted\""#), "{out}");
        assert!(!out.contains("Alice"), "key not redacted: {out}");
        assert!(lines[4].starts_with(r#"{"type":"line","text":"truncated"#));
    }

    #[test]
    fn redacts_home_secrets_codes_and_ips_but_keeps_the_network_class() {
        // Build the home prefix at runtime: the source-export gate rejects a literal POSIX
        // home path in shipped text.
        let home = format!("/{}/{}", "home", "deck");
        let text = format!(
            "Settings: {home}/game\n\
             NPID: 12345\n\
             EXMBO_SHADNET_TOKEN=abcdef\n\
             room code: ABCD-EFGH\n\
             peer 192.168.1.5:31333 and 8.8.8.8\n\
             v6 fe80::1 and 2001:db8::2 and ::1\n\
             time 12:34:56\n"
        );
        let out = redact_text(&text, Some(&home));
        assert!(out.contains("Settings: <redacted>/game"), "{out}");
        assert!(!out.contains("12345"));
        assert!(!out.contains("abcdef"));
        assert!(!out.contains("ABCD-EFGH"));
        assert!(!out.contains("192.168.1.5"));
        assert!(out.contains("LAN:31333"));
        assert!(out.contains("internet"));
        assert!(out.contains("LAN"));
        assert!(out.contains("12:34:56"));
    }

    #[test]
    fn known_values_are_replaced_first() {
        let known = KnownValues::from_values([
            "/opt/My Port",
            "Alice",
            "Smith",
            "DESKTOP-ABC",
            "ROOM-CODE-1234",
            "saves.example.lan",
        ]);
        let text = "dir /opt/My Port/user; user Alice Smith on DESKTOP-ABC; \
                    room ROOM-CODE-1234; host https://saves.example.lan/x";
        let out = known.apply(text);
        for leaked in [
            "/opt/My Port",
            "Alice",
            "Smith",
            "DESKTOP-ABC",
            "ROOM-CODE-1234",
            "saves.example.lan",
        ] {
            assert!(!out.contains(leaked), "{leaked} survived: {out}");
        }
    }

    #[test]
    fn hostile_hosts_paths_codes_and_urls_are_redacted() {
        for (input, leaked) in [
            ("peer 192.168.1.5.", "192.168.1.5"),
            ("peer 192.168.1.5:31333.", "192.168.1.5"),
            ("https://example.invalid/room/ABCD-EFGH", "ABCD-EFGH"),
            ("https://example.invalid/?room=ABCD-EFGH", "ABCD-EFGH"),
            ("room: ABCD-EFGH", "ABCD-EFGH"),
            ("https://user:pass@192.168.1.5/x", "pass"),
            (r"C:\\Users\\Alice\\game", "Alice"),
            (r"\\server\share\Users\Alice\game", "Alice"),
            ("https://saves.example.lan/x", "example"),
            ("saveserv: loaded for mbon (saves.example.lan)", "example"),
            ("saves.example.lan", "example"),
            ("saves%2Eexample%2Elan", "example"),
            ("http://nas:5000/admin", "nas"),
            ("user:pass@example.com", "pass"),
            ("api-key=abcdef", "abcdef"),
            ("apikey=abcdef", "abcdef"),
            ("user 4353405877", "4353405877"),
            (r"C:\\Users\\Alice Smith\\game", "Smith"),
            ("C:/Users/Alice Smith/game", "Smith"),
        ] {
            let out = redact_text(input, None);
            assert!(
                !out.contains(leaked),
                "{input:?} leaked {leaked:?}: {out:?}"
            );
        }
        // Workspace paths after `=`, `(`, JSON quotes or `file://`, built at runtime so the
        // source export has no absolute workspace literal.
        let workspace = format!("/{}/GameDrive/Games/x/CUSA18758-UPDATE", "mnt");
        for prefix in ["Output=", "(", "\"path\":\"", "file://"] {
            let input = format!("{prefix}{workspace}");
            let out = redact_text(&input, None);
            assert!(!out.contains(&workspace), "{input:?} -> {out:?}");
        }
        for input in ["/srv/private/game", "D:\\Games\\private\\game"] {
            let out = redact_text(input, None);
            assert!(!out.contains("private"), "{input:?} -> {out:?}");
        }
        // A value split at a line break is followed through a quote and three lines.
        for text in ["token=abc\ndef", "token=abc\"\ndef", "token=abc\ndef\nghi"] {
            let out = redact_text(text, None);
            assert!(
                !out.contains("def") && !out.contains("ghi"),
                "{text:?} -> {out:?}"
            );
        }
    }

    #[test]
    fn a_stale_packaged_build_info_is_regenerated_from_the_running_build() {
        let stale = "Robot vs exMBO for Windows - build information (rc9)\n\
                     ===================================================\n\n\
                     Source commit: a2947c9544708993178aa67ebce9a6438430a457 (online-lan)\n\
                     Build date: 2026-12-05\n\
                     Toolchain: clang 23.1.6\n";
        let info = BuildInfo {
            release: "0.8.0-rc10".to_string(),
            commit: Some("22dd50623d9582ccac7a11d137cd385aacb81ce2".to_string()),
        };
        let out = regenerated_build_info(stale, &info);
        assert!(
            out.starts_with("Robot vs exMBO for Windows - build information (0.8.0-rc10)"),
            "{out}"
        );
        assert!(
            out.contains("Source commit: 22dd50623d9582ccac7a11d137cd385aacb81ce2"),
            "{out}"
        );
        assert!(out.contains("Toolchain: clang 23.1.6"), "{out}");
        assert!(!out.contains("rc9") && !out.contains("a2947c9"), "{out}");
    }

    #[test]
    fn a_bundle_reports_the_running_release_not_a_stale_packaged_one() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        let user = dir.path().join("user");
        let out = dir.path().join("out");
        fs::create_dir_all(&port).unwrap();
        fs::create_dir_all(&user).unwrap();
        fs::write(port.join("version.txt"), "v0.8.0-rc10\n").unwrap();
        fs::write(
            port.join("BUILD-INFO.txt"),
            "Robot vs exMBO for Windows - build information (rc9)\n\
             ===================================================\n\n\
             Source commit: a2947c9544708993178aa67ebce9a6438430a457\n",
        )
        .unwrap();

        let path = collect_to(&port, &user, &out).unwrap();
        let text = zip_text(&path, "BUILD-INFO.txt");
        assert!(text.contains("(0.8.0-rc10)"), "{text}");
        assert!(!text.contains("rc9") && !text.contains("a2947c9"), "{text}");
        assert!(text.contains("Source commit:"), "{text}");
    }

    #[test]
    fn a_bundle_contains_the_expected_entries_and_a_note() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        let user = dir.path().join("user");
        let out = dir.path().join("out");
        fs::create_dir_all(port.join("net-diag")).unwrap();
        fs::create_dir_all(user.join("net-diag")).unwrap();
        fs::write(port.join("BUILD-INFO.txt"), "commit abc\n").unwrap();
        fs::write(
            user.join("net-diag/20260101-000000.jsonl"),
            "{\"type\":\"session\"}\n",
        )
        .unwrap();
        fs::write(user.join("last_run.log"), "NPID: 7\npeer 192.168.1.5\n").unwrap();
        fs::write(
            user.join("last_run.jsonl"),
            "{\"n\":1,\"text\":\"peer 192.168.1.5\"}\n",
        )
        .unwrap();
        fs::write(user.join("last_crash.log"), "token=secret\n").unwrap();

        let path = collect_to(&port, &user, &out).unwrap();
        let mut zip = zip::ZipArchive::new(File::open(&path).unwrap()).unwrap();
        let names: Vec<String> = (0..zip.len())
            .map(|index| zip.by_index(index).unwrap().name().unwrap().to_string())
            .collect();
        assert!(names.contains(&"net-diag/20260101-000000.jsonl".to_string()));
        assert!(names.contains(&"last_run.log".to_string()));
        assert!(names.contains(&"last_run.jsonl".to_string()));
        assert!(names.contains(&"last_crash.log".to_string()));
        assert!(names.contains(&"BUILD-INFO.txt".to_string()));
        assert!(names.contains(&"INCLUDED.txt".to_string()));

        let mut run = String::new();
        zip.by_name("last_run.log")
            .unwrap()
            .read_to_string(&mut run)
            .unwrap();
        assert!(run.contains("<redacted>"));
        assert!(run.contains("LAN"));
        assert!(!run.contains("192.168.1.5"));
        let mut note = String::new();
        zip.by_name("INCLUDED.txt")
            .unwrap()
            .read_to_string(&mut note)
            .unwrap();
        assert!(note.contains("Review it before sharing"));
        assert!(note.contains("Not included"));
        assert!(note.contains("without following links"));
    }

    #[test]
    fn a_bundle_finds_logs_in_both_legacy_user_folders_once() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        let user = dir.path().join("exmbo-data").join("user");
        let robot = dir.path().join("Robot-vs-exMBO-data").join("user");
        let sanctuary = dir.path().join("SanctuaryPort-data").join("user");
        let out = dir.path().join("out");
        fs::create_dir_all(&port).unwrap();
        for folder in [&user, &robot, &sanctuary] {
            fs::create_dir_all(folder.join("net-diag")).unwrap();
        }
        fs::write(
            user.join("net-diag/20260102-000000.jsonl"),
            "{\"type\":\"new\"}\n",
        )
        .unwrap();
        fs::write(
            robot.join("net-diag/20260101-000000.jsonl"),
            "{\"type\":\"robot\"}\n",
        )
        .unwrap();
        // A migrated duplicate of a session that is already in the live folder is not repeated.
        fs::write(
            robot.join("net-diag/20260102-000000.jsonl"),
            "{\"type\":\"copy\"}\n",
        )
        .unwrap();
        fs::write(
            sanctuary.join("net-diag/20260100-000000.jsonl"),
            "{\"type\":\"sanctuary\"}\n",
        )
        .unwrap();
        fs::write(user.join("last_run.log"), "new run\n").unwrap();
        fs::write(robot.join("last_run.log"), "robot run\n").unwrap();
        fs::write(robot.join("last_run.jsonl"), "{\"n\":1}\n").unwrap();
        fs::write(robot.join("last_crash.log"), "robot crash\n").unwrap();
        fs::write(sanctuary.join("last_run.log"), "sanctuary run\n").unwrap();
        fs::write(sanctuary.join("last_run.jsonl"), "{\"n\":2}\n").unwrap();

        let path = collect_to(&port, &user, &out).unwrap();
        let mut zip = zip::ZipArchive::new(File::open(&path).unwrap()).unwrap();
        let names: Vec<String> = (0..zip.len())
            .map(|index| zip.by_index(index).unwrap().name().unwrap().to_string())
            .collect();
        assert!(names.contains(&"net-diag/20260102-000000.jsonl".to_string()));
        assert!(!names.contains(
            &"pre-migration/Robot-vs-exMBO-data/net-diag/20260102-000000.jsonl".to_string()
        ));
        assert!(names.contains(
            &"pre-migration/Robot-vs-exMBO-data/net-diag/20260101-000000.jsonl".to_string()
        ));
        assert!(names.contains(
            &"pre-migration/SanctuaryPort-data/net-diag/20260100-000000.jsonl".to_string()
        ));
        assert!(names.contains(&"last_run.log".to_string()));
        for root in ["Robot-vs-exMBO-data", "SanctuaryPort-data"] {
            assert!(names.contains(&format!("pre-migration/{root}/last_run.log")));
            assert!(names.contains(&format!("pre-migration/{root}/last_run.jsonl")));
        }
        assert!(names.contains(&"pre-migration/Robot-vs-exMBO-data/last_crash.log".to_string()));
        let mut old_run = String::new();
        zip.by_name("pre-migration/Robot-vs-exMBO-data/last_run.log")
            .unwrap()
            .read_to_string(&mut old_run)
            .unwrap();
        assert_eq!(old_run, "robot run\n");
    }

    #[test]
    fn a_huge_session_keeps_its_tail_with_a_marker_and_a_huge_log_keeps_its_tail() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        let user = dir.path().join("user");
        let out = dir.path().join("out");
        fs::create_dir_all(port.join("net-diag")).unwrap();
        fs::create_dir_all(user.join("net-diag")).unwrap();
        let session = user.join("net-diag/20260101-000000.jsonl");
        let mut session_file = File::create(&session).unwrap();
        let line = vec![b'x'; 4095];
        for _ in 0..((MAX_NET_FILE_BYTES / 4096) + 2) {
            session_file.write_all(&line).unwrap();
            session_file.write_all(b"\n").unwrap();
        }
        session_file
            .write_all(b"{\"type\":\"session_end\",\"reason\":\"test\"}\n")
            .unwrap();
        let log = user.join("last_run.log");
        let mut file = File::create(&log).unwrap();
        file.set_len(MAX_LOG_BYTES + 10).unwrap();
        file.seek(SeekFrom::End(-4)).unwrap();
        file.write_all(b"TAIL").unwrap();

        let path = collect_to(&port, &user, &out).unwrap();
        let mut zip = zip::ZipArchive::new(File::open(&path).unwrap()).unwrap();
        let mut net = String::new();
        zip.by_name("net-diag/20260101-000000.jsonl")
            .unwrap()
            .read_to_string(&mut net)
            .unwrap();
        assert!(net.starts_with(r#"{"schema":1,"type":"bundle","truncated":true"#));
        assert!(net.contains(r#""reason":"net_file_cap""#));
        assert!(net.ends_with("{\"type\":\"session_end\",\"reason\":\"test\"}\n"));
        let mut run = String::new();
        zip.by_name("last_run.log")
            .unwrap()
            .read_to_string(&mut run)
            .unwrap();
        assert!(run.starts_with("[... older lines omitted ...]"));
        assert!(run.ends_with("TAIL"));
    }

    #[test]
    fn the_net_file_limit_covers_the_runtime_cap() {
        assert!(MAX_NET_FILE_BYTES > 20 * 1024 * 1024);
    }

    #[test]
    fn the_524287_byte_session_is_included_whole() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        let user = dir.path().join("user");
        let out = dir.path().join("out");
        fs::create_dir_all(port.join("net-diag")).unwrap();
        fs::create_dir_all(user.join("net-diag")).unwrap();
        let session = user.join("net-diag/20260101-000000.jsonl");
        File::create(&session)
            .unwrap()
            .set_len(524_287)
            .unwrap();

        let path = collect_to(&port, &user, &out).unwrap();
        let mut zip = zip::ZipArchive::new(File::open(&path).unwrap()).unwrap();
        let mut net = Vec::new();
        zip.by_name("net-diag/20260101-000000.jsonl")
            .unwrap()
            .read_to_end(&mut net)
            .unwrap();
        assert_eq!(net.len(), 524_287);
        let marker: &[u8] = b"\"truncated\":true";
        assert!(!net.windows(marker.len()).any(|window| window == marker));
    }

    #[cfg(unix)]
    #[test]
    fn symlinked_and_non_regular_inputs_are_skipped() {
        use std::ffi::CString;
        use std::os::unix::ffi::OsStrExt;
        use std::os::unix::fs::symlink;

        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        let user = dir.path().join("user");
        let out = dir.path().join("out");
        fs::create_dir_all(&port).unwrap();
        fs::create_dir_all(&user).unwrap();
        let secret = dir.path().join("secret.txt");
        fs::write(&secret, "TOPSECRET").unwrap();
        symlink(&secret, user.join("last_run.log")).unwrap();
        fs::create_dir(user.join("last_crash.log")).unwrap();
        let fifo = CString::new(port.join("BUILD-INFO.txt").as_os_str().as_bytes()).unwrap();
        let rc = unsafe { libc_mkfifo(fifo.as_ptr(), 0o600) };
        assert_eq!(rc, 0);

        let path = collect_to(&port, &user, &out).unwrap();
        let mut zip = zip::ZipArchive::new(File::open(&path).unwrap()).unwrap();
        assert!(zip.by_name("last_run.log").is_err());
        assert!(zip.by_name("last_crash.log").is_err());
        assert!(zip.by_name("BUILD-INFO.txt").is_err());
        let mut note = String::new();
        zip.by_name("INCLUDED.txt")
            .unwrap()
            .read_to_string(&mut note)
            .unwrap();
        assert!(note.contains("symbolic link"), "{note}");
        assert!(note.contains("non-regular"), "{note}");
    }

    #[cfg(unix)]
    unsafe fn libc_mkfifo(path: *const std::ffi::c_char, mode: u32) -> i32 {
        // Keep the test free of another crate: this is libc's `mkfifo(3)`.
        extern "C" {
            fn mkfifo(path: *const std::ffi::c_char, mode: u32) -> i32;
        }
        unsafe { mkfifo(path, mode) }
    }

    /// Fail-closed corpus: every case names a private substring that must be gone.
    ///
    /// Paths are built at runtime so the shipped source never contains the literal workspace
    /// marker the source-export gate looks for.
    #[test]
    fn every_known_bypass_is_redacted() {
        let mnt = "mnt";
        let raw: Vec<(String, Vec<&'static str>)> = vec![
            ("peer 192.168.1.5:31333".into(), vec!["192.168.1.5"]),
            ("peer 192.168.1.5.".into(), vec!["192.168.1.5"]),
            ("peer 192.168.1.5:31333.".into(), vec!["192.168.1.5"]),
            ("peer [2001:db8::2]:31333".into(), vec!["2001:db8::2"]),
            (
                "https://user:pass@192.168.1.5/x".into(),
                vec!["user:pass", "192.168.1.5"],
            ),
            (
                "https://example.invalid/join/ABCD-EFGH".into(),
                vec!["ABCD-EFGH"],
            ),
            (
                "https://example.invalid/room/ABCDEFGH".into(),
                vec!["ABCDEFGH"],
            ),
            ("room: ABCD-EFGH".into(), vec!["ABCD-EFGH"]),
            ("{\"room_code\":\"ABCD-EFGH\"}".into(), vec!["ABCD-EFGH"]),
            ("token=abc\ndef".into(), vec!["abc", "def"]),
            (r"C:\\Users\\Alice\\game".into(), vec!["Alice"]),
            (r"\\server\share\Users\Alice\game".into(), vec!["Alice"]),
            ("C:%5CUsers%5CAlice".into(), vec!["Alice"]),
            (
                "saveserv: loaded for mbon (saves.example.lan)".into(),
                vec!["saves.example.lan"],
            ),
            ("SAVES.EXAMPLE.LAN".into(), vec!["SAVES.EXAMPLE.LAN"]),
            (
                "http://saves.example.lan:8080/x".into(),
                vec!["saves.example.lan"],
            ),
            ("NPID 12345".into(), vec!["12345"]),
            ("Authorization: Bearer abc".into(), vec!["abc"]),
            ("api_key=abcdef".into(), vec!["abcdef"]),
            (
                format!("Output=/{mnt}/GameDrive/Games/x"),
                vec!["GameDrive"],
            ),
            (
                format!("\"path\":\"/{mnt}/GameDrive/Games/x\""),
                vec!["GameDrive"],
            ),
            (format!("(/{mnt}/GameDrive/Games/x)"), vec!["GameDrive"]),
            (
                format!("file:///{mnt}/GameDrive/Games/x"),
                vec!["GameDrive"],
            ),
            (
                format!("%2F{mnt}%2FGameDrive%2FGames%2Fx"),
                vec!["GameDrive"],
            ),
            (
                format!("file%3A%2F%2F%2F{mnt}%2FGameDrive"),
                vec!["GameDrive"],
            ),
            (
                format!("&#47;{mnt}&#47;GameDrive&#47;Games"),
                vec!["GameDrive"],
            ),
            (
                format!("\\/{mnt}\\/GameDrive\\/Games"),
                vec!["GameDrive"],
            ),
            (
                format!("\\u002F{mnt}\\u002FGameDrive"),
                vec!["GameDrive"],
            ),
            (format!("C:%5C{mnt}%5CGameDrive"), vec!["GameDrive"]),
            (format!("／{mnt}／GameDrive／Games"), vec!["GameDrive"]),
            (format!("∕{mnt}∕GameDrive"), vec!["GameDrive"]),
            (format!("/{mnt}/\nGameDrive/Games/x"), vec!["GameDrive"]),
            (format!("/{mnt}/HDD-\nStorage/Games/x"), vec!["GameDrive"]),
            (
                "C:%5CUsers%5CAlice%20Smith%5Cgame".into(),
                vec!["Alice", "Smith"],
            ),
            (
                r"C:\\Users\\Alice%20Smith\\game".into(),
                vec!["Alice", "Smith"],
            ),
            ("saves%2Eexample%2Elan".into(), vec!["example", "lan"]),
            ("myhost%2Elan".into(), vec!["myhost", "lan"]),
            ("myhost.example.com".into(), vec!["myhost"]),
            ("fe80::1%eth0".into(), vec!["eth0"]),
            ("[fe80::1%25eth0]:31333".into(), vec!["eth0"]),
            ("00:1A:2B:3C:4D:5E".into(), vec!["00:1A:2B:3C:4D:5E"]),
            ("00-1A-2B-3C-4D-5E".into(), vec!["00-1A-2B-3C-4D-5E"]),
            ("001a.2b3c.4d5e".into(), vec!["001a.2b3c.4d5e"]),
            ("001A2B3C4D5E".into(), vec!["001A2B3C4D5E"]),
            ("FriendNew '1234' (online)".into(), vec!["1234"]),
            ("player_id=1234".into(), vec!["1234"]),
            ("token=\nabcdef".into(), vec!["abcdef"]),
            ("Authorization: Bearer\nabcdef".into(), vec!["abcdef"]),
            ("token=abc\"\ndef".into(), vec!["abc", "def"]),
            ("token=abc\ndef\nghi".into(), vec!["abc", "def", "ghi"]),
            ("api-key=abcdef".into(), vec!["abcdef"]),
            ("apikey=abcdef".into(), vec!["abcdef"]),
            ("room: abcd-efgh".into(), vec!["abcd-efgh"]),
            ("room=ABCD-EFGH".into(), vec!["ABCD-EFGH"]),
            ("peer 192.168.1.5:http".into(), vec!["192.168.1.5"]),
            ("peer 192.168.1.5; next".into(), vec!["192.168.1.5"]),
            ("ip:192.168.1.5".into(), vec!["192.168.1.5"]),
            ("addr:10.1.2.3".into(), vec!["10.1.2.3"]),
            ("[192.168.1.5]:8080".into(), vec!["192.168.1.5"]),
            ("peer-192.168.1.5".into(), vec!["192.168.1.5"]),
            ("from_192.168.1.5".into(), vec!["192.168.1.5"]),
            ("peer=192.168.1.5".into(), vec!["192.168.1.5"]),
            ("192.168.001.005".into(), vec!["192.168.001.005"]),
            ("192.168.1.005".into(), vec!["192.168.1.005"]),
            ("::ffff:192.168.1.5".into(), vec!["192.168.1.5"]),
            (
                "NP: LAN account \"Alice\" (0x0123456789abcdef)".into(),
                vec!["Alice", "0x0123456789abcdef"],
            ),
            ("ABCD-EFGH-JKMN".into(), vec!["ABCD-EFGH-JKMN"]),
            ("abcd-efgh-jkmn".into(), vec!["abcd-efgh-jkmn"]),
            ("room:abcd-efgh".into(), vec!["abcd-efgh"]),
            ("room=abcd-efgh-jkmn".into(), vec!["abcd-efgh-jkmn"]),
            ("room:ABCD-EFGH-JKMN".into(), vec!["ABCD-EFGH-JKMN"]),
            ("code=abcd-efgh-jkmn".into(), vec!["abcd-efgh-jkmn"]),
            ("room code: abcd-efgh".into(), vec!["abcd-efgh"]),
            ("room_code=abcd-efgh-jkmn".into(), vec!["abcd-efgh-jkmn"]),
            ("Cookie: session=abcdef".into(), vec!["abcdef", "session"]),
            (
                "Set-Cookie: SESSIONID=abcdef; Path=/".into(),
                vec!["abcdef", "SESSIONID"],
            ),
            (
                "Authorization: Basic YWxpY2U6cGFzcw==".into(),
                vec!["YWxpY2U6cGFzcw=="],
            ),
            ("PASS=abcdef".into(), vec!["abcdef"]),
            ("PWD=abcdef".into(), vec!["abcdef"]),
            ("password=abcdef".into(), vec!["abcdef"]),
            ("player 4353405877".into(), vec!["4353405877"]),
            ("id 4353405877".into(), vec!["4353405877"]),
            (
                r"C:\Documents and Settings\Alice\game".into(),
                vec!["Alice"],
            ),
            (
                r"\\fileserver\share\secret.txt".into(),
                vec!["fileserver", "secret"],
            ),
            (format!("\\{mnt}\\GameDrive"), vec!["GameDrive"]),
            (
                format!("\u{2044}{mnt}\u{2044}GameDrive"),
                vec!["GameDrive"],
            ),
            (
                format!("\u{FE68}{mnt}\u{FE68}GameDrive"),
                vec!["GameDrive"],
            ),
            (
                format!("/{}/deck/secret/game", "opt"),
                vec!["deck", "secret"],
            ),
            (format!("/{}/.ssh/id_ed25519", "root"), vec!["root"]),
            (
                format!("/{}/{}/private/game", "var", "lib"),
                vec!["private"],
            ),
            (format!("~/{}/secret", "Games"), vec!["Games"]),
            ("/srv/private/game".to_string(), vec!["private"]),
            (r"D:\Games\Robot-vs-exMBO".into(), vec!["Games"]),
            ("PASSWD=abcdef".into(), vec!["abcdef"]),
            ("passwd: abcdef".into(), vec!["abcdef"]),
            ("PASSWD = abcdef".into(), vec!["abcdef"]),
            ("passwd : abcdef".into(), vec!["abcdef"]),
            ("token = abcdef".into(), vec!["abcdef"]),
            ("api_key = abcdef".into(), vec!["abcdef"]),
            ("pwd = abcdef".into(), vec!["abcdef"]),
            (
                "password: \"correct horse\"".into(),
                vec!["correct", "horse"],
            ),
            (
                "password = \"correct horse\"".into(),
                vec!["correct", "horse"],
            ),
            ("token = \"abc def\"".into(), vec!["abc", "def"]),
            ("account 0x80070005".into(), vec!["0x80070005"]),
            ("npid 0x80070005".into(), vec!["0x80070005"]),
            (format!("%USERPROFILE%\\{}", "Alice"), vec!["Alice"]),
            (format!("%APPDATA%\\{}", "Alice"), vec!["Alice"]),
            (format!("%LOCALAPPDATA%\\{}", "Alice"), vec!["Alice"]),
            (format!("$HOME/{}", "Alice"), vec!["Alice"]),
            (format!("${{HOME}}/{}", "Alice"), vec!["Alice"]),
            ("myhost.corp".into(), vec!["myhost"]),
            ("myhost.localdomain".into(), vec!["myhost"]),
            ("myhost.lan.".into(), vec!["myhost"]),
            ("myhost.example.com.".into(), vec!["myhost"]),
            ("myhost.".into(), vec!["myhost"]),
            ("host myhost.".into(), vec!["myhost"]),
            ("http://myhost./x".into(), vec!["myhost"]),
            ("http://myhost.corp./x".into(), vec!["myhost"]),
            ("room: ABCD1234JKMN".into(), vec!["ABCD1234JKMN"]),
            ("code: ABCD1234JKMN".into(), vec!["ABCD1234JKMN"]),
            ("invite ABCD1234JKMN".into(), vec!["ABCD1234JKMN"]),
            ("join ABCD1234JKMN".into(), vec!["ABCD1234JKMN"]),
            ("id 0xde95af42223e7def".into(), vec!["0xde95af42223e7def"]),
            ("npid 0xde95af42223e7def".into(), vec!["0xde95af42223e7def"]),
            (
                "account 0xde95af42223e7def".into(),
                vec!["0xde95af42223e7def"],
            ),
            (
                "http://127.0.0.1:31315/v1/users/4372081101/presence".into(),
                vec!["4372081101"],
            ),
        ];
        for (input, needles) in raw {
            let out = redact_text(&input, None);
            let left: Vec<&str> = needles
                .iter()
                .copied()
                .filter(|needle| out.contains(needle))
                .collect();
            assert!(left.is_empty(), "leak {left:?} from {input:?}: {out:?}");
        }
        // MACs must be their own class, never folded into IPv6 `internet`.
        let colon = redact_text("00:1A:2B:3C:4D:5E", None);
        assert_eq!(colon, "mac", "{colon}");
    }

    #[test]
    fn short_configured_numbers_are_replaced_as_whole_tokens() {
        let known = KnownValues::from_values(["1234", "12345"]);
        let out = known.apply("id 1234 code 12345 note 912345");
        assert_eq!(out, "id <redacted> code <redacted> note 912345");
    }

    #[test]
    fn useful_content_survives_and_line_structure_is_kept() {
        let home = format!("/{}/{}", "home", "player");
        for input in [
            "LLVM 23.1.5",
            "version 1.2.3",
            "launcher v0.1.0",
            "rustc 1.99.1 (58cf8f9c6 2026-10-13)",
            "wine-10.0",
            "Windows 10.0.19045",
            "frame 16.7 ms, 60.0 fps",
            "frame=16.7ms budget=16.7",
            "port 31333 and :8080 and 3658",
            "error 0x80070005 errno 111 HTTP 403 EACCES",
            "error id 0x80070005",
            "id 0x80070005",
            "password_policy=strong",
            "2026-12-04 16:05:00.123 INFO start",
            "2026-12-04T16:05:00Z",
            "time 12:34:56.789",
            "BUILD-INFO.txt last_run.log Robot-vs-exMBO-logs-20261204-204007.zip",
            "CUSA18758 NPXS40001 serial",
            "commit 966d2f6 and 053d127",
            "check maximum 64 connections and minimum latency",
            "black knight in a space race",
            "GPU: using AMD Radeon RX 6700 XT (RADV NAVI22)",
            "peer LAN:31333 internet:443 local:8080",
            "saveserv: uploaded the save",
            "nu::Network",
            "Toolkit::NP::Main",
            "Toolkit::NP::Notifications",
            "NU::System::VSync",
            "DrawContext::FlipThread",
            "DrawContext::VSyncThread",
            "Geometry::RequestManager",
            "NU::Draw::RequestManager",
            "sce::toolkit::np",
            "Game profile: Mobile Suit Gundam Extreme VS. Maxi Boost ON",
            "which is not fully GPU mapped.",
        ] {
            let out = redact_text(input, Some(&home));
            assert_eq!(out, input, "useful text changed: {input:?} -> {out:?}");
        }

        let url = "PUT http://127.0.0.1:31315/v1/users/4372081101/presence/inGamePresence?notificationWithData=false";
        let out = redact_text(url, None);
        assert!(
            out.contains("http://local:31315/v1/users/<redacted>/presence/inGamePresence"),
            "{out}"
        );
        assert!(!out.contains("4372081101"), "{out}");

        for input in [
            "fe80::1",
            "2001:db8::1",
            "::1",
            "[::1]:31333",
            "::ffff:192.168.1.5",
        ] {
            let out = redact_text(input, None);
            assert_ne!(out, input, "IPv6 survived: {input:?} -> {out:?}");
        }

        // A bare 12-character code is not guessed from shape alone: only a key or a known value
        // makes it a code, so ordinary words and mixed build tokens survive.
        for input in ["ABCDEFGHJKMN", "ABCD1234JKMN", "ordinaryword"] {
            let out = redact_text(input, None);
            assert_eq!(out, input, "bare word over-redacted: {input:?} -> {out:?}");
        }

        // A known install path is replaced by its exact value, so the module line keeps the
        // shipped basename (`Online: module .../libexmbonet.so`).
        let install = format!("/{}/GameDrive/Games/x", "mnt");
        let known = KnownValues::from_values([install.as_str()]);
        let line = format!("Online: module {install}/out/gpu/libexmbonet.so");
        let out = redact_text_with(&line, &known, None);
        assert!(
            out.ends_with("/out/gpu/libexmbonet.so"),
            "module basename lost: {out:?}"
        );
        assert!(!out.contains("GameDrive"), "{out}");

        let mixed = "room code ABCD-EFGH and build 20261204-204007";
        let out = redact_text(mixed, None);
        assert!(!out.contains("ABCD-EFGH"), "{out}");
        assert!(out.contains("20261204-204007"), "{out}");

        // The emitted log keeps every physical line.
        let multi = "line one\nline two\nline three\n";
        let out = redact_text(multi, None);
        assert_eq!(out.lines().count(), multi.lines().count(), "{out:?}");
        assert_eq!(out, multi);

        let wrapped = format!("/{}/\nGameDrive/Games/x\nordinary line\n", "mnt");
        let out = redact_text(&wrapped, None);
        assert_eq!(out.lines().count(), wrapped.lines().count(), "{out:?}");
        assert!(!out.contains("GameDrive"), "{out:?}");
        assert!(out.contains("ordinary line"), "{out:?}");

        // A short player name only matches next to name=/player=/npid=.
        let known = KnownValues::from_values(["Max", "Ace", "Bob"]);
        for input in [
            "maximum 64 connections, minimum 2",
            "the space race is over",
            "interface up",
            "Bob is the host",
        ] {
            assert_eq!(known.apply(input), input, "{input:?}");
        }
        assert_eq!(known.apply("name=Max"), "name=<redacted>");
        assert_eq!(known.apply("player=Ace"), "player=<redacted>");
        assert_eq!(known.apply("npid=Bob"), "npid=<redacted>");

        let known = KnownValues::from_values(["Alice"]);
        let out = redact_text_with(
            "NP: LAN account \"Alice\" (0x0123456789abcdef)",
            &known,
            None,
        );
        assert!(!out.contains("Alice"), "{out}");
        assert!(!out.contains("0x0123456789abcdef"), "{out}");
    }

    fn zip_names(path: &Path) -> Vec<String> {
        let mut zip = zip::ZipArchive::new(File::open(path).unwrap()).unwrap();
        (0..zip.len())
            .map(|index| zip.by_index(index).unwrap().name().unwrap().to_string())
            .collect()
    }

    fn zip_text(path: &Path, name: &str) -> String {
        let mut zip = zip::ZipArchive::new(File::open(path).unwrap()).unwrap();
        let mut text = String::new();
        zip.by_name(name)
            .unwrap()
            .read_to_string(&mut text)
            .unwrap();
        text
    }

    #[test]
    fn player_and_friend_names_become_stable_labels() {
        let known = KnownValues::from_values_and_identities(Vec::<String>::new(), ["Alice"]);
        let text = "NP: LAN account \"Alice\" (0x0123456789abcdef)\n\
                    Online: Friend: Bob is now your friend\n\
                    FriendNew 'Carol' (online)\n\
                    RequestSignalingInfos: timed out for 'Dave'\n\
                    npid='Erin'\n\
                    gvnet: Frank signed in (CUSA18758, user 4353405877)\n";
        let out = redact_text_with(text, &known, None);
        for leaked in ["Alice", "Bob", "Carol", "Dave", "Erin", "Frank"] {
            assert!(!out.contains(leaked), "{leaked} leaked: {out}");
        }
        for label in [
            "player-1", "player-2", "player-3", "player-4", "player-5", "player-6",
        ] {
            assert!(out.contains(label), "{label} missing: {out}");
        }
        // The account id printed with Frank is linked to the same player label.
        assert!(out.contains("user player-6"), "{out}");
        assert_eq!(
            out,
            redact_text_with(text, &known, None),
            "labels are stable"
        );
    }

    #[test]
    fn a_windows_user_path_keeps_its_tail_and_does_not_swallow_user() {
        let input = r"C:\Users\Alice\user\cache\CUSA18758\profile.bin";
        let out = redact_text(input, None);
        assert!(!out.contains("Alice"), "{out}");
        assert!(
            out.contains(r"\user\cache\CUSA18758\profile.bin"),
            "path tail was corrupted: {out:?}"
        );
        assert!(!out.contains('\0'), "NUL from a \\u escape: {out:?}");
        assert!(!out.contains(" er\\cache"), "{out:?}");

        // The old bundle showed `<redacted> er\cache` for this shape.
        let known = KnownValues::from_values([r"C:\Users\Alice\Desktop\Robot-vs-exMBO"]);
        let input = r"C:\Users\Alice\Desktop\Robot-vs-exMBO\user\cache\CUSA18758\profile.bin";
        let out = redact_text_with(input, &known, None);
        assert!(
            out.contains(r"<redacted>\user\cache\CUSA18758\profile.bin"),
            "{out:?}"
        );
    }

    #[test]
    fn runtime_paths_under_a_user_profile_are_left_to_the_username_pass() {
        let mut values = Vec::new();
        push_runtime_path(
            &mut values,
            Path::new(r"C:\Users\Alice\Desktop\Robot-vs-exMBO"),
        );
        assert!(values.is_empty(), "{values:?}");
        push_runtime_path(&mut values, Path::new(r"D:\Games\Robot-vs-exMBO"));
        assert_eq!(values, [r"D:\Games\Robot-vs-exMBO"]);
    }

    #[test]
    fn cgnat_addresses_are_their_own_class() {
        for (input, class) in [
            ("100.64.0.1", "CGNAT"),
            ("100.127.255.254", "CGNAT"),
            ("100.63.255.255", "internet"),
            ("100.128.0.1", "internet"),
            ("203.0.113.5", "internet"),
            ("192.168.1.5", "LAN"),
        ] {
            assert_eq!(redact_text(input, None), class, "{input}");
        }
    }

    #[test]
    fn a_capped_log_tail_starts_on_a_whole_line() {
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("last_run.log");
        fs::write(&path, "one\ntwo\nthree\n").unwrap();
        let tail = read_tail(&path, 8).unwrap().unwrap();
        assert_eq!(
            String::from_utf8_lossy(&tail),
            "[... older lines omitted ...]\nthree\n"
        );
    }

    #[test]
    fn server_and_launcher_logs_are_included_and_share_the_player_labels() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        let user = dir.path().join("user");
        let out = dir.path().join("out");
        fs::create_dir_all(port.join("out")).unwrap();
        fs::create_dir_all(&user).unwrap();
        fs::write(
            port.join("out/gvnet-server.log"),
            "gvnet: name: Alice\n\
             gvnet: Bob signed in (CUSA18758, user 4353405877)\n\
             gvnet: Bob's address: 203.0.113.5:3658\n\
             gvnet: public IP 100.64.1.2\n",
        )
        .unwrap();
        fs::write(
            port.join("launcher_error.log"),
            "Settings: C:\\Users\\Alice\\user\\cache\\profile.bin\n",
        )
        .unwrap();
        fs::write(
            user.join("last_run.log"),
            "Online: Friend: Alice is now your friend\n",
        )
        .unwrap();

        let path = collect_to(&port, &user, &out).unwrap();
        let names = zip_names(&path);
        assert!(names.contains(&"gvnet-server.log".to_string()), "{names:?}");
        assert!(
            names.contains(&"launcher_error.log".to_string()),
            "{names:?}"
        );

        let server = zip_text(&path, "gvnet-server.log");
        assert!(
            !server.contains("Alice") && !server.contains("Bob"),
            "{server}"
        );
        assert!(
            server.contains("player-1") && server.contains("player-2"),
            "{server}"
        );
        assert!(server.contains("CGNAT"), "{server}");
        assert!(server.contains("internet:3658"), "{server}");
        assert!(server.contains("user player-2"), "{server}");

        let launcher = zip_text(&path, "launcher_error.log");
        assert!(!launcher.contains("Alice"), "{launcher}");
        assert!(
            launcher.contains(r"\user\cache\profile.bin"),
            "path tail was corrupted: {launcher:?}"
        );
        let last_run = zip_text(&path, "last_run.log");
        assert!(last_run.contains("player-1"), "{last_run}");
    }

    #[test]
    fn a_hostile_crash_thread_name_is_redacted_in_the_bundle() {
        // The crash line prints a guest/driver thread name. A crafted name can carry a user path,
        // an address or a room code; the bundle's last_run.log must lose all of them.
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        let user = dir.path().join("user");
        let out = dir.path().join("out");
        fs::create_dir_all(port.join("out")).unwrap();
        fs::create_dir_all(&user).unwrap();
        fs::write(
            user.join("last_run.log"),
            "Crash: abort (thread 7 [C:\\Users\\Alice\\secret])\n\
             peer 203.0.113.7:31333\n\
             room code ABCD-EFGH\n",
        )
        .unwrap();
        let path = collect_to(&port, &user, &out).unwrap();
        let last_run = zip_text(&path, "last_run.log");
        assert!(!last_run.contains("Alice"), "{last_run}");
        assert!(!last_run.contains("203.0.113.7"), "{last_run}");
        assert!(!last_run.contains("ABCD-EFGH"), "{last_run}");
        assert!(last_run.contains("internet:31333"), "{last_run}");
    }

    #[test]
    fn the_bundle_records_the_lobby_fingerprint_and_a_live_game() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path().join("port");
        let user = dir.path().join("user");
        fs::create_dir_all(&port).unwrap();
        fs::create_dir_all(&user).unwrap();

        let options = CollectOptions {
            game_running: true,
            lobby_code: Some("ABCD-EFGH-JKMN"),
        };
        let path = collect_to_with(
            &port,
            &user,
            &dir.path().join("out-yes"),
            &KnownValues::default(),
            &options,
        )
        .unwrap();
        let included = zip_text(&path, "INCLUDED.txt");
        assert!(
            included.contains("game was running when collected"),
            "{included}"
        );
        let lobby = zip_text(&path, "LOBBY.txt");
        assert!(lobby.contains("applied=yes"), "{lobby}");
        let digest = Sha256::digest(b"ABCDEFGHJKMN");
        let expected: String = digest
            .iter()
            .take(2)
            .map(|byte| format!("{byte:02x}"))
            .collect();
        assert!(
            lobby.contains(&format!("fingerprint={expected}")),
            "{lobby}"
        );

        let path = collect_to_with(
            &port,
            &user,
            &dir.path().join("out-no"),
            &KnownValues::default(),
            &CollectOptions::default(),
        )
        .unwrap();
        let included = zip_text(&path, "INCLUDED.txt");
        assert!(
            !included.contains("game was running when collected"),
            "{included}"
        );
        let lobby = zip_text(&path, "LOBBY.txt");
        assert!(lobby.contains("applied=no"), "{lobby}");
        assert!(!lobby.contains("fingerprint="), "{lobby}");
    }
}
