//! Room codes, address codes and invite links for online play.
//!
//! A room code is the game's shadNet login token (a lobby), normalized to uppercase letters and
//! digits (`A-Z`, `0-9`) with no dashes or spaces. The launcher generates the 12-character
//! Crockford short code and still accepts the old 16-character `A-Z2-7` code. Compact invite codes
//! add the host address to that room secret; an address code is `A-` plus Crockford base32 of the
//! host's IPv4 address and TCP port, so a code alone can point at a host.
//! Invite links are `exmbo://join/<CODE>?server=host:port` or the server's web form
//! `https://host/join/<CODE>`.

use std::net::{Ipv4Addr, Ipv6Addr};

/// Crockford base32: no I, L, O or U.
const ALPHABET: &[u8; 32] = b"0123456789ABCDEFGHJKMNPQRSTVWXYZ";
/// The launcher's invite range. The server itself accepts 1–64 lobby-code characters.
const CODE_MIN: usize = 4;
const CODE_INVITE_MAX: usize = 16;
const CODE_MAX: usize = 64;
const INVITE_MAX: usize = 4096;

/// A parsed invite. `code` is a normalized room code, `server` a validated `host:port`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Invite {
    /// The text as it was received (for forwarding to a running launcher).
    pub raw: String,
    /// The normalized room code, when the invite carries one.
    pub code: Option<String>,
    /// The host to join, when the invite names one.
    pub server: Option<String>,
    /// An `A-` address code means "join this host with no lobby token"; a discovered host with
    /// no advertised code also joins with no token.
    pub address_code: bool,
    /// True when `server` is a private or reserved address: the invite only works on the host's
    /// own network. The UI warns before applying it.
    pub lan_only: bool,
}

/// The Crockford value of `c`, with the usual substitutions (I/L → 1, O → 0, U → V).
fn value(c: u8) -> Option<u8> {
    let c = c.to_ascii_uppercase();
    let c = match c {
        b'I' | b'L' => b'1',
        b'O' => b'0',
        b'U' => b'V',
        c => c,
    };
    ALPHABET.iter().position(|x| *x == c).map(|x| x as u8)
}

/// Uppercases `text`, drops dashes and spaces, and checks every character is ASCII `[A-Z0-9]`.
/// Room codes are the server's lobby token: it normalizes case and dashes but does not map
/// Crockford look-alikes (O/I/L/U stay as typed). The result is capped at 64 characters.
pub fn normalize_code(text: &str) -> Option<String> {
    let mut out = String::new();
    for c in text.chars() {
        if c == '-' || c == ' ' {
            continue;
        }
        if !c.is_ascii() || !c.is_ascii_alphanumeric() {
            return None;
        }
        out.push(c.to_ascii_uppercase());
        if out.len() > CODE_MAX {
            return None;
        }
    }
    (!out.is_empty()).then_some(out)
}

/// A room code from an invite path or a bare code: the legacy 4–16 `[A-Z0-9]` range (the server
/// itself accepts 1–64). A code typed into an invite is strict about whitespace (dashes stay
/// allowed).
fn exact_code(text: &str) -> Option<String> {
    if text.chars().any(char::is_whitespace) {
        return None;
    }
    let code = normalize_code(text)?;
    (CODE_MIN..=CODE_INVITE_MAX)
        .contains(&code.len())
        .then_some(code)
}

/// A code typed by the player (not a URL segment): the room-code normalizer removes dashes,
/// spaces, tabs and line endings, as the server does. Kept within the launcher's invite range.
fn entered_code(text: &str) -> Option<String> {
    let code = crate::core::room_code::normalize(text)?;
    // A 12-character short code gets the same O→0, I/L→1, U→V input mapping as the modal;
    // shorter legacy LAN labels and the old 16-character code stay as typed.
    let code = if code.len() == crate::core::room_code::SHORT_CODE_CHARS {
        crate::core::room_code::map_short_lookalikes(&code)
    } else {
        code
    };
    (CODE_MIN..=CODE_INVITE_MAX)
        .contains(&code.len())
        .then_some(code)
}

/// `XXXX-XXXX` (or in groups of four) for display.
pub fn format_code(code: &str) -> String {
    let mut out = String::new();
    for (i, c) in code.chars().enumerate() {
        if i > 0 && i % 4 == 0 {
            out.push('-');
        }
        out.push(c);
    }
    out
}

/// `A-` plus Crockford base32 of 4 IPv4 bytes and the 2-byte big-endian port.
pub fn encode_address(host: &str, port: u16) -> Option<String> {
    let ip: Ipv4Addr = host.trim().parse().ok()?;
    if port == 0 {
        return None;
    }
    let mut bits = Vec::new();
    for byte in ip.octets() {
        for i in (0..8).rev() {
            bits.push((byte >> i) & 1);
        }
    }
    for byte in port.to_be_bytes() {
        for i in (0..8).rev() {
            bits.push((byte >> i) & 1);
        }
    }
    let mut out = String::from("A-");
    for chunk in bits.chunks(5) {
        let mut v = 0u8;
        for (i, bit) in chunk.iter().enumerate() {
            v |= bit << (4 - i);
        }
        out.push(ALPHABET[v as usize] as char);
    }
    Some(out)
}

/// Decodes a canonical `A-` address code into `host:port`; exactly 48 bits, ASCII only.
pub fn decode_address(code: &str) -> Option<String> {
    let text = code
        .trim()
        .strip_prefix("A-")
        .or_else(|| code.trim().strip_prefix("a-"))?;
    let chars: Vec<char> = text.chars().collect();
    // 48 bits in 10 five-bit characters; the last two bits are padding and must be zero.
    if chars.len() != 10 || chars.iter().any(|c| !c.is_ascii()) {
        return None;
    }
    let mut bits = Vec::with_capacity(50);
    for c in chars {
        let v = value(c as u8)?;
        for i in (0..5).rev() {
            bits.push((v >> i) & 1);
        }
    }
    if bits[48..].iter().any(|bit| *bit != 0) {
        return None;
    }
    let byte = |at: usize| {
        let mut v = 0u8;
        for i in 0..8 {
            v = (v << 1) | bits[at + i];
        }
        v
    };
    let ip = Ipv4Addr::new(byte(0), byte(8), byte(16), byte(24));
    let port = u16::from_be_bytes([byte(32), byte(40)]);
    (port != 0).then(|| format!("{ip}:{port}"))
}

/// Whether `value` is a strict `host:port` (IPv4, hostname or `[IPv6]`), returned normalized
/// with IPv6 in brackets.
pub fn valid_host_port(value: &str) -> Option<String> {
    let value = value.trim();
    if value.is_empty()
        || value.len() > 255
        || value.chars().any(|c| c.is_whitespace() || c.is_control())
    {
        return None;
    }
    let (host, port, v6) = if let Some(rest) = value.strip_prefix('[') {
        let (host, rest) = rest.split_once(']')?;
        let port = rest.strip_prefix(':')?;
        (host, port, true)
    } else {
        let (host, port) = value.rsplit_once(':')?;
        (host, port, false)
    };
    if host.is_empty()
        || port.is_empty()
        || !port.bytes().all(|b| b.is_ascii_digit())
        || port.len() > 5
    {
        return None;
    }
    let port: u16 = port.parse().ok()?;
    if port == 0 {
        return None;
    }
    if v6 {
        host.parse::<Ipv6Addr>().ok()?;
        Some(format!("[{host}]:{port}"))
    } else if let Ok(ip) = host.parse::<Ipv4Addr>() {
        Some(format!("{ip}:{port}"))
    } else {
        let ok = host
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || c == '.' || c == '-' || c == '_');
        ok.then(|| format!("{host}:{port}"))
    }
}

/// Decodes `%XX` escapes (as UTF-8); `None` for a malformed escape or invalid UTF-8.
fn percent_decode(text: &str) -> Option<String> {
    let bytes = text.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        match bytes[i] {
            b'%' => {
                let hex = bytes.get(i + 1..i + 3)?;
                let text = std::str::from_utf8(hex).ok()?;
                out.push(u8::from_str_radix(text, 16).ok()?);
                i += 3;
            }
            b => {
                out.push(b);
                i += 1;
            }
        }
    }
    String::from_utf8(out).ok()
}

/// The value of `key` in a query, decoded; other pairs (with or without `=`) are skipped.
fn query_value(query: &str, key: &str) -> Option<Result<String, String>> {
    for pair in query.split('&') {
        let Some((name, value)) = pair.split_once('=') else {
            continue;
        };
        if name != key {
            continue;
        }
        return Some(percent_decode(value).ok_or_else(|| "invalid URL encoding".to_string()));
    }
    None
}

/// The path segment after `join`, case-insensitively; the rest must be one segment.
fn join_code(path: &str) -> Option<&str> {
    let mut parts = path.split('/');
    let first = parts.next()?;
    if !first.eq_ignore_ascii_case("join") {
        return None;
    }
    let code = parts.next()?;
    if parts.next().is_some() {
        return None;
    }
    Some(code)
}

/// Parses a room code, address code, `exmbo://` link or web `/join/` link. Nothing is applied to
/// the settings here; the caller asks first.
pub fn parse_invite(raw: &str) -> Result<Invite, String> {
    let raw = raw.trim();
    if raw.is_empty() {
        return Err("empty invite".into());
    }
    if raw.len() > INVITE_MAX {
        return Err("invite is too long".into());
    }
    let lower = raw.to_ascii_lowercase();
    if lower.starts_with("exmbo://") {
        let rest = &raw["exmbo://".len()..];
        let (path, query) = match rest.split_once('?') {
            Some((p, q)) => (p, Some(q)),
            None => (rest, None),
        };
        let encoded = join_code(path).ok_or_else(|| "invite has no room code".to_string())?;
        let text = percent_decode(encoded).ok_or_else(|| "invalid room code".to_string())?;
        if text.to_ascii_lowercase().starts_with("a-") {
            return Err("an address code cannot be used in a join link".into());
        }
        let code = exact_code(&text).ok_or_else(|| "invalid room code".to_string())?;
        let server = match query.and_then(|q| query_value(q, "server")) {
            Some(Ok(value)) => {
                Some(valid_host_port(&value).ok_or_else(|| "invalid server address".to_string())?)
            }
            Some(Err(error)) => return Err(error),
            None => None,
        };
        let lan_only = server.as_deref().is_some_and(server_is_local);
        return Ok(Invite {
            raw: raw.to_string(),
            code: Some(code),
            server,
            address_code: false,
            lan_only,
        });
    }
    if lower.starts_with("http://") || lower.starts_with("https://") {
        let after = raw.split_once("://").map(|(_, r)| r).unwrap_or("");
        let (authority, rest) = after.split_once('/').unwrap_or((after, ""));
        let authority = authority
            .rsplit_once('@')
            .map(|(_, host)| host)
            .unwrap_or(authority);
        if authority.is_empty() || authority.chars().any(|c| c.is_whitespace()) {
            return Err("web link has no host".into());
        }
        let (path, query) = rest.split_once('?').unwrap_or((rest, ""));
        let encoded = join_code(path).ok_or_else(|| "web link is not a join link".to_string())?;
        let text = percent_decode(encoded).ok_or_else(|| "invalid room code".to_string())?;
        if text.to_ascii_lowercase().starts_with("a-") {
            return Err("an address code cannot be used in a join link".into());
        }
        let code = exact_code(&text).ok_or_else(|| "invalid room code".to_string())?;
        let server = match query_value(query, "server") {
            Some(Ok(value)) => {
                Some(valid_host_port(&value).ok_or_else(|| "invalid server address".to_string())?)
            }
            Some(Err(error)) => return Err(error),
            // The link's own host is not a server address: a game port may differ and a proxy
            // may serve the page. Never fall back to the recipient's configured web server.
            None => return Err("This link doesn't say which server to join".into()),
        };
        let lan_only = server.as_deref().is_some_and(server_is_local);
        return Ok(Invite {
            raw: raw.to_string(),
            code: Some(code),
            server,
            address_code: false,
            lan_only,
        });
    }
    if lower.starts_with("a-") {
        let server = decode_address(raw).ok_or_else(|| "invalid address code".to_string())?;
        let lan_only = server_is_local(&server);
        return Ok(Invite {
            raw: raw.to_string(),
            code: None,
            server: Some(server),
            address_code: true,
            lan_only,
        });
    }
    let code = entered_code(raw).ok_or_else(|| "invalid room code".to_string())?;
    Ok(Invite {
        raw: raw.to_string(),
        code: Some(code),
        server: None,
        address_code: false,
        lan_only: false,
    })
}

/// The invite link to show and copy: the web form when configured, else the scheme link. The base
/// may be a site root or already end in `/join`; exactly one `/join/<CODE>` is built.
pub fn invite_link(web_join_url: &str, server: &str, code: &str) -> String {
    let code = format_code(code);
    let server = server.trim();
    // Every generated link names the server explicitly. Without one there is no link to copy;
    // a code-only link would silently join whatever host the recipient has configured.
    if code.is_empty() || server.is_empty() {
        return String::new();
    }
    let web = web_join_url.trim().trim_end_matches('/');
    if !web.is_empty() {
        let base = if web.to_ascii_lowercase().ends_with("/join") {
            &web[..web.len() - 5]
        } else {
            web
        };
        return format!("{base}/join/{code}?server={server}");
    }
    format!("exmbo://join/{code}?server={server}")
}

/// A discovered LAN host with the player's current room code, if any, as an invite to confirm.
pub fn discovered_invite(server: &str, code: Option<&str>) -> Invite {
    let code = code.and_then(entered_code);
    Invite {
        raw: server.to_string(),
        code,
        server: Some(server.to_string()),
        address_code: false,
        // A discovered host was chosen from this network, not pasted as an invite; the LAN
        // warning is for text invites that name a private address.
        lan_only: false,
    }
}

// ---------------------------------------------------------------------------------------------
// Compact invite codes: a 57-bit room secret + public IPv4 + a reserved zero + RS checksum.
//
// The code is Crockford base32 and always exactly 20 characters, 5 groups of 4. "RVX" is a
// display label only; input accepts it or not, with or without dashes. Data bits: room 57 +
// IPv4 32 + reserved 1 = 90 = 18 symbols; two GF(32) parity symbols make 20. The parity code has
// distance 3, so every one-symbol typo and every adjacent transposition is caught. The TCP port
// is never in the code: the Join pop-up supplies the default 31333 or a custom port separately.
// ---------------------------------------------------------------------------------------------

/// The display label. It is not part of the code and input accepts it optionally.
pub const INVITE_LABEL: &str = "RVX";
/// The masked placeholder shared by the room-code pop-up and the Home invite field. One constant
/// keeps the two boxes showing the same 5 x 4 group shape.
pub const INVITE_PLACEHOLDER: &str = "____-____-____-____-____";
/// The default server port; the 20-character invite never carries a port.
pub const INVITE_DEFAULT_PORT: u16 = 31333;
/// Characters in every compact invite: 5 groups of 4.
pub const INVITE_DEFAULT_CHARS: usize = 20;
/// Input is normalized before parsing; the displayed code is at most 24 characters with dashes.
const INVITE_INPUT_MAX: usize = 256;

/// A decoded compact invite. The port is not in the code: the UI supplies the default or the
/// custom port the player asks for.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct InviteCode {
    /// The canonical 12-character Crockford short room code (no I, L, O or U).
    pub room: String,
    /// The host's IPv4 address.
    pub ip: Ipv4Addr,
    /// True when the decoded address is private or reserved: accepted for LAN testing only.
    pub lan_only: bool,
}

/// Encode a short room code and a public IPv4 address. Old 16-character room codes cannot be
/// embedded; the caller offers to make a new short code. IPv6 is refused with a clear message.
/// The result is always 20 characters; a custom port is shown and copied beside it.
pub fn encode_invite_code(room: &str, host: &str) -> Result<String, String> {
    let room = crate::core::room_code::RoomCode::parse(room)
        .map_err(|error| format!("room code: {error}"))?;
    let host = host.trim();
    let bare = host
        .strip_prefix('[')
        .and_then(|value| value.strip_suffix(']'))
        .unwrap_or(host);
    let ip = match bare.parse::<Ipv4Addr>() {
        Ok(ip) => ip,
        Err(_) if bare.parse::<Ipv6Addr>().is_ok() => {
            return Err("invite codes support IPv4 only; IPv6 is not supported yet".into())
        }
        Err(_) => return Err("an invite code needs an IPv4 address".into()),
    };
    encode_invite_parts(&room, ip, true)
}

/// Format one typed/pasted code for a text field: upper-case ASCII letters/digits, no spaces or
/// dashes, an optional leading `RVX` label removed, at most 20 characters, then dashes every four.
/// This accepts the 12/16-character room codes and the 20-character invite code.
pub fn format_code_entry(input: &str) -> String {
    let mut text: String = input
        .chars()
        .filter(|character| character.is_ascii_alphanumeric())
        .map(|character| character.to_ascii_uppercase())
        .collect();
    if let Some(rest) = text.strip_prefix(INVITE_LABEL) {
        if rest.len() == INVITE_DEFAULT_CHARS {
            text = rest.to_string();
        }
    }
    text.truncate(INVITE_DEFAULT_CHARS);
    display_invite_code(&text)
}

/// Format an edited code field and return the code, a split port and the cursor position.
///
/// The displayed dashes are not real characters: after grouping, the cursor must stay after the
/// same number of real (non-dash) characters, or the next keystroke lands before the digit it
/// followed. A backspace over a dash removes the character before the dash too, and a
/// `code:port` paste puts the cursor at the end of the code.
pub fn format_code_entry_edit(previous: &str, edited: &str) -> (String, Option<String>, usize) {
    let effective = dash_backspace_edit(previous, edited);
    let (formatted, port) = split_code_port(&effective);
    if port.is_some() {
        let cursor = formatted.len();
        return (formatted, port, cursor);
    }
    let cursor = code_cursor(previous, &effective, &formatted);
    (formatted, port, cursor)
}

/// If the edit deleted only a display dash, delete the real character before it too. Returns the
/// text to format (the original edit otherwise).
fn dash_backspace_edit(previous: &str, edited: &str) -> String {
    let (prefix, old_end, new_end) = common_edit(previous, edited);
    let deleted = previous.get(prefix..old_end).unwrap_or("");
    let inserted = edited.get(prefix..new_end).unwrap_or("");
    if deleted != "-" || !inserted.is_empty() {
        return edited.to_string();
    }
    let Some(remove) = previous[..prefix].rfind(|character: char| character != '-') else {
        return edited.to_string();
    };
    let mut fixed = String::with_capacity(previous.len());
    fixed.push_str(&previous[..remove]);
    fixed.push_str(previous.get(prefix + 1..).unwrap_or(""));
    fixed
}

/// The cursor position after reformatting, measured in bytes into `formatted`.
fn code_cursor(previous: &str, edited: &str, formatted: &str) -> usize {
    let (prefix, _, new_end) = common_edit(previous, edited);
    let inserted = edited.get(prefix..new_end).unwrap_or("");
    let raw_cursor = prefix + inserted.len();
    let real = edited
        .get(..raw_cursor)
        .unwrap_or(edited)
        .chars()
        .filter(|character| *character != '-')
        .count();
    cursor_after_real(formatted, real)
}

/// The common prefix and the ends of the changed middle in `previous` and `edited`.
fn common_edit(previous: &str, edited: &str) -> (usize, usize, usize) {
    let prefix = previous
        .bytes()
        .zip(edited.bytes())
        .take_while(|(left, right)| left == right)
        .count();
    let max_suffix = previous.len().min(edited.len()).saturating_sub(prefix);
    let mut suffix = 0;
    while suffix < max_suffix {
        if previous.as_bytes()[previous.len() - 1 - suffix]
            != edited.as_bytes()[edited.len() - 1 - suffix]
        {
            break;
        }
        suffix += 1;
    }
    (prefix, previous.len() - suffix, edited.len() - suffix)
}

/// The byte position after `real` non-dash characters (or the end when there are fewer).
fn cursor_after_real(formatted: &str, real: usize) -> usize {
    if real == 0 {
        return 0;
    }
    let mut seen = 0;
    for (index, character) in formatted.char_indices() {
        if character != '-' {
            seen += 1;
            if seen == real {
                return index + character.len_utf8();
            }
        }
    }
    formatted.len()
}

/// Whether a formatted entry is a complete code (room 12/16, invite 20) and may be masked
/// when the field no longer has focus.
pub fn code_entry_complete(input: &str) -> bool {
    let characters = input.chars().filter(|character| *character != '-').count();
    matches!(characters, 12 | 16 | INVITE_DEFAULT_CHARS)
}

/// Split a pasted `CODE:PORT` form. The code part must be a complete 12/16/20-character code and
/// the port must be 1-5 digits; anything else is left for the normal code parser.
pub fn split_code_port(input: &str) -> (String, Option<String>) {
    let trimmed = input.trim();
    if let Some((left, right)) = trimmed.rsplit_once(':') {
        let code = format_code_entry(left);
        let port = right.trim();
        if code_entry_complete(&code)
            && !port.is_empty()
            && port.len() <= 5
            && port.chars().all(|character| character.is_ascii_digit())
        {
            return (code, Some(port.to_string()));
        }
    }
    (format_code_entry(trimmed), None)
}

/// Parse a port field: digits only, 1-65535. Empty, zero, out of range and letters are refused.
pub fn parse_port(text: &str) -> Option<u16> {
    let text = text.trim();
    if text.is_empty() || text.len() > 5 || !text.chars().all(|c| c.is_ascii_digit()) {
        return None;
    }
    text.parse::<u16>().ok().filter(|port| *port >= 1)
}

/// Rebuild `host:port` with a new port, whether the host has a port already or not.
pub fn server_with_port(server: &str, port: u16) -> String {
    let host = server.rsplit_once(':').map_or(server, |(host, _)| host);
    format!("{host}:{port}")
}

/// Whether `input` looks like a compact invite code (optional `RVX` label and 20 payload
/// characters). A 12- or 16-character room code cannot be mistaken for one.
pub fn looks_like_invite_code(input: &str) -> bool {
    normalized_payload(input).is_ok_and(|payload| payload.len() == INVITE_DEFAULT_CHARS)
}

/// Decode a compact invite. A private/reserved IPv4 address is accepted for LAN testing and
/// reported with `lan_only`; every checksum and length failure is an error.
pub fn decode_invite_code(input: &str) -> Result<InviteCode, String> {
    let payload = normalized_payload(input)?;
    let mut symbols = Vec::with_capacity(payload.len());
    for byte in payload.bytes() {
        symbols.push(
            value(byte).ok_or_else(|| {
                "an invite code uses only Crockford letters and digits".to_string()
            })?,
        );
    }
    if symbols.len() != INVITE_DEFAULT_CHARS {
        return Err("an invite code has 20 characters".into());
    }
    let data_len = symbols.len() - 2;
    let (data, parity) = symbols.split_at(data_len);
    let expected = rs_parity(data);
    if parity != expected.as_slice() {
        return Err(
            "That code doesn't check out. Look again at similar-looking characters (5/S, 2/Z, 8/B)."
                .into(),
        );
    }
    let bits = unpack_symbols(data);
    // The 90th data bit is reserved and stays zero. It used to mean "an explicit port follows";
    // the port is now separate, so a non-zero bit is a forged or stale code.
    if bits[89] != 0 {
        return Err("invalid invite code (reserved bit)".into());
    }
    let room_bits = read_bits(&bits, 0, 57);
    let room = crate::core::room_code::RoomCode::from_short_bits(room_bits)
        .ok_or_else(|| "invalid invite code (room code)".to_string())?;
    let ip = Ipv4Addr::new(
        read_bits(&bits, 57, 8) as u8,
        read_bits(&bits, 65, 8) as u8,
        read_bits(&bits, 73, 8) as u8,
        read_bits(&bits, 81, 8) as u8,
    );
    Ok(InviteCode {
        room: room.canonical().to_string(),
        ip,
        lan_only: !is_public_ipv4(ip),
    })
}

/// Whether an IPv4 address is publicly routable. Encode refuses the rest; decode accepts them
/// with `lan_only` for LAN testing.
pub fn is_public_ipv4(ip: Ipv4Addr) -> bool {
    let [a, b, c, _] = ip.octets();
    !(a == 0
        || a >= 240
        || ip.is_private()
        || ip.is_loopback()
        || ip.is_link_local()
        || ip.is_broadcast()
        || ip.is_multicast()
        || ip.is_documentation()
        || ip.is_unspecified()
        || (a == 100 && (64..=127).contains(&b))
        || (a == 192 && b == 0 && c == 0)
        || (a == 192 && b == 88 && c == 99)
        || (a == 198 && (b == 18 || b == 19)))
}

/// The host part of a validated `host:port`; IPv6 keeps its brackets. Used for display and for
/// deciding whether the server is on a local network.
pub fn server_host(server: &str) -> &str {
    let server = server.trim();
    if server.starts_with('[') {
        if let Some(end) = server.find(']') {
            return &server[..=end];
        }
    }
    server
        .rsplit_once(':')
        .map(|(host, _)| host)
        .unwrap_or(server)
}

/// True when `server` names a private, reserved or loopback address. A domain name is not
/// considered local.
pub fn server_is_local(server: &str) -> bool {
    let host = server_host(server);
    if host.eq_ignore_ascii_case("localhost") {
        return true;
    }
    if let Ok(ip) = host.parse::<Ipv4Addr>() {
        return !is_public_ipv4(ip);
    }
    let bare = host
        .strip_prefix('[')
        .and_then(|host| host.strip_suffix(']'))
        .unwrap_or(host);
    if let Ok(ip) = bare.parse::<Ipv6Addr>() {
        if let Some(ip) = ip.to_ipv4_mapped() {
            return !is_public_ipv4(ip);
        }
        return ip.is_loopback()
            || ip.is_unspecified()
            || ip.is_unique_local()
            || ip.is_unicast_link_local();
    }
    false
}

fn encode_invite_parts(
    room: &crate::core::room_code::RoomCode,
    ip: Ipv4Addr,
    require_public: bool,
) -> Result<String, String> {
    if require_public && !is_public_ipv4(ip) {
        return Err(
            "invite codes need a public IPv4 address (this one is private or reserved)".into(),
        );
    }
    let secret = room.short_bits().ok_or_else(|| {
        "this room code cannot be used in an invite; make a new short room code (everyone must use the new code)"
            .to_string()
    })?;
    let mut bits = Vec::with_capacity(90);
    push_bits(&mut bits, secret, 57);
    for byte in ip.octets() {
        push_bits(&mut bits, u64::from(byte), 8);
    }
    push_bits(&mut bits, 0, 1);
    debug_assert_eq!(bits.len(), 90);
    let data = pack_symbols(&bits);
    let parity = rs_parity(&data);
    let mut payload = String::with_capacity(data.len() + 2);
    for symbol in data.into_iter().chain(parity) {
        payload.push(ALPHABET[symbol as usize] as char);
    }
    Ok(display_invite_code(&payload))
}

fn display_invite_code(payload: &str) -> String {
    let mut out = String::with_capacity(payload.len() + payload.len() / 4);
    for (index, character) in payload.chars().enumerate() {
        if index > 0 && index % 4 == 0 {
            out.push('-');
        }
        out.push(character);
    }
    out
}

/// Strip spaces/dashes and the optional `RVX` label, upper-case, and bound the input. The label
/// is stripped only when what follows is the whole 20-character payload, so a raw payload that
/// happens to start with the label's letters is not misread.
fn normalized_payload(input: &str) -> Result<String, String> {
    let trimmed = input.trim();
    if trimmed.is_empty() {
        return Err("empty invite code".into());
    }
    if trimmed.len() > INVITE_INPUT_MAX {
        return Err("invite code is too long".into());
    }
    let mut text = String::with_capacity(trimmed.len());
    for character in trimmed.chars() {
        if character == ' ' || character == '-' {
            continue;
        }
        if !character.is_ascii() {
            return Err("an invite code is ASCII only".into());
        }
        text.push(character.to_ascii_uppercase());
    }
    if let Some(rest) = text.strip_prefix(INVITE_LABEL) {
        if rest.len() == INVITE_DEFAULT_CHARS {
            return Ok(rest.to_string());
        }
    }
    Ok(text)
}

fn push_bits(bits: &mut Vec<u8>, value: u64, count: usize) {
    for shift in (0..count).rev() {
        bits.push(((value >> shift) & 1) as u8);
    }
}

fn pack_symbols(bits: &[u8]) -> Vec<u8> {
    bits.chunks(5)
        .map(|chunk| {
            let mut value = 0u8;
            for (index, bit) in chunk.iter().enumerate() {
                value |= bit << (4 - index);
            }
            value
        })
        .collect()
}

fn unpack_symbols(symbols: &[u8]) -> Vec<u8> {
    let mut bits = Vec::with_capacity(symbols.len() * 5);
    for symbol in symbols {
        for shift in (0..5).rev() {
            bits.push((symbol >> shift) & 1);
        }
    }
    bits
}

fn read_bits(bits: &[u8], start: usize, count: usize) -> u64 {
    let mut value = 0u64;
    for bit in &bits[start..start + count] {
        value = (value << 1) | u64::from(*bit);
    }
    value
}

/// Multiplication in GF(32) with the primitive polynomial x^5 + x^2 + 1.
fn gf_mul(mut a: u8, mut b: u8) -> u8 {
    let mut product = 0u8;
    for _ in 0..5 {
        if b & 1 != 0 {
            product ^= a;
        }
        b >>= 1;
        let high = a & 0x10;
        a = (a << 1) & 0x1f;
        if high != 0 {
            a ^= 0x05;
        }
    }
    product
}

/// Two parity symbols from the code with generator (x + 2)(x + 4) = x^2 + 6x + 8.
fn rs_parity(data: &[u8]) -> [u8; 2] {
    let mut poly = Vec::with_capacity(data.len() + 2);
    poly.extend_from_slice(data);
    poly.push(0);
    poly.push(0);
    for index in 0..data.len() {
        let coefficient = poly[index];
        if coefficient != 0 {
            poly[index + 1] ^= gf_mul(coefficient, 6);
            poly[index + 2] ^= gf_mul(coefficient, 8);
        }
    }
    [poly[data.len()], poly[data.len() + 1]]
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    #[test]
    fn codes_normalize_and_format() {
        assert_eq!(normalize_code(" abcd-efgh "), Some("ABCDEFGH".into()));
        assert_eq!(normalize_code("abcd efgh"), Some("ABCDEFGH".into()));
        assert_eq!(normalize_code("ABCDEFG0"), Some("ABCDEFG0".into()));
        assert_eq!(normalize_code("OIL"), Some("OIL".into()));
        assert_eq!(normalize_code("ABC!"), None);
        assert_eq!(normalize_code("AB\nCD"), None);
        assert_eq!(normalize_code(&"A".repeat(65)), None);
        assert_eq!(format_code("ABCDEFGH"), "ABCD-EFGH");
    }

    #[test]
    fn address_codes_round_trip() {
        for (host, port) in [
            ("192.168.1.10", 31333),
            ("10.0.0.1", 65535),
            ("127.0.0.1", 1),
        ] {
            let code = encode_address(host, port).unwrap();
            assert_eq!(code.len(), 12);
            assert!(code.starts_with("A-"));
            assert_eq!(
                decode_address(&code).as_deref(),
                Some(format!("{host}:{port}").as_str())
            );
        }
        assert!(decode_address("A-!!!!").is_none());
        assert!(encode_address("not-an-ip", 1).is_none());
        assert!(encode_address("127.0.0.1", 0).is_none());
        // Trailing characters and non-ASCII are rejected.
        let code = encode_address("192.168.1.10", 31333).unwrap();
        assert!(decode_address(&format!("{code}Z")).is_none());
        assert!(decode_address("A-ŁŁŁŁŁŁŁŁŁŁ").is_none());
    }

    #[test]
    fn parses_room_and_address_codes() {
        assert_eq!(
            parse_invite("abcd-efgh").unwrap().code.as_deref(),
            Some("ABCDEFGH")
        );
        assert_eq!(
            parse_invite(" abcd efgh ").unwrap().code.as_deref(),
            Some("ABCDEFGH")
        );
        assert_eq!(
            parse_invite("abcd-efgh ijkl-mnop").unwrap().code.as_deref(),
            Some("ABCDEFGHIJKLMNOP")
        );
        let invite = parse_invite("exmbo://join/ABCD-EFGH?server=192.168.1.10:31333").unwrap();
        assert_eq!(invite.code.as_deref(), Some("ABCDEFGH"));
        assert_eq!(invite.server.as_deref(), Some("192.168.1.10:31333"));
        // The legacy LAN/lobby range is 4–16; a 12-character short code maps O/I/L/U.
        assert_eq!(parse_invite("ABCD").unwrap().code.as_deref(), Some("ABCD"));
        assert_eq!(
            parse_invite("ABCDEFGHIJKLMNOP").unwrap().code.as_deref(),
            Some("ABCDEFGHIJKLMNOP")
        );
        assert_eq!(
            parse_invite("o1lu-abcd-efgh").unwrap().code.as_deref(),
            Some("011VABCDEFGH")
        );
        // A web link must name the server; the authority is not the game address.
        let error = parse_invite("https://example.test/join/ABCD-EFGH").unwrap_err();
        assert_eq!(error, "This link doesn't say which server to join");
        let web =
            parse_invite("https://example.test/join/ABCD-EFGH?server=example.test:31333").unwrap();
        assert_eq!(web.code.as_deref(), Some("ABCDEFGH"));
        assert_eq!(web.server.as_deref(), Some("example.test:31333"));
        assert!(!web.lan_only);
        let code = encode_address("192.168.1.10", 31333).unwrap();
        let invite = parse_invite(&code).unwrap();
        assert_eq!(invite.server.as_deref(), Some("192.168.1.10:31333"));
        assert!(invite.address_code);
        assert!(invite.lan_only, "a private A- code is LAN-only");
        let public = encode_address("93.184.216.34", 31333).unwrap();
        assert!(!parse_invite(&public).unwrap().lan_only);
        let link = parse_invite("exmbo://join/ABCD-EFGH?server=192.168.1.10:31333").unwrap();
        assert!(link.lan_only, "a private server= is LAN-only");
        let link = parse_invite("exmbo://join/ABCD-EFGH?server=93.184.216.34:31333").unwrap();
        assert!(!link.lan_only);
        // An address code in a join path is ambiguous; it is not silently a lobby code.
        assert!(parse_invite(&format!("exmbo://join/{code}")).is_err());
        assert!(parse_invite(&format!("https://example.test/join/{code}")).is_err());
    }

    #[test]
    fn server_host_and_local_predicate() {
        assert_eq!(server_host("192.168.1.10:31333"), "192.168.1.10");
        assert_eq!(server_host("example.test:31333"), "example.test");
        assert_eq!(server_host("[::1]:31333"), "[::1]");
        assert_eq!(server_host("example.test"), "example.test");
        for local in [
            "192.168.1.10:31333",
            "10.0.0.1:31333",
            "127.0.0.1:31333",
            "169.254.1.1:31333",
            "100.64.0.1:31333",
            "192.0.2.10:31333",
            "localhost:31333",
            "[::1]:31333",
            "[fe80::1]:31333",
            "[fd00::1]:31333",
            "[::ffff:192.168.1.10]:31333",
        ] {
            assert!(server_is_local(local), "{local} should be local");
        }
        for public in [
            "93.184.216.34:31333",
            "1.1.1.1:31333",
            "example.test:31333",
            "[2001:db8::1]:31333",
        ] {
            assert!(!server_is_local(public), "{public} should not be local");
        }
    }

    #[test]
    fn query_order_ipv6_and_percent_encoding() {
        let invite = parse_invite("exmbo://join/ABCD-EFGH?x&server=[::1]:31333&y=2").unwrap();
        assert_eq!(invite.server.as_deref(), Some("[::1]:31333"));
        let invite = parse_invite("exmbo://join/ABCD-EFGH?server=%5B::1%5D:31333").unwrap();
        assert_eq!(invite.server.as_deref(), Some("[::1]:31333"));
        let web = parse_invite("https://example.test/Join/ABCD-EFGH?server=host%3A40000").unwrap();
        assert_eq!(web.code.as_deref(), Some("ABCDEFGH"));
        assert_eq!(web.server.as_deref(), Some("host:40000"));
    }

    #[test]
    fn rejects_malicious_or_invalid_invites() {
        let address = encode_address("127.0.0.1", 31333).unwrap();
        for bad in [
            "",
            "exmbo://join/",
            "ABC",
            "exmbo://join/ABCDEFGHIJKLMNOPQ",
            "exmbo://join/ABCD-EFGH?server=host:99999",
            "exmbo://join/ABCD-EFGH?server=host:0",
            "exmbo://join/ABCD-EFGH?server=host:+31333",
            "exmbo://join/ABCD-EFGH?server=bad host:31333",
            "exmbo://join/ABCD-EFGH?server=%GG",
            "exmbo://other/ABCD-EFGH",
            "https://example.test/not-a-join/ABCD",
            "https:///join/ABCD",
            "https://example.test/join/ABCD-EFGH",
            "https://[zz]/join/ABCD-EFGH",
            "https://example.test/join/ABCD-EFGH?server=",
            "ABCD!",
            "A-!!!!",
            address.as_str(),
            "javascript:alert(1)",
            "A-ABCDEFGHIJ",
        ] {
            if bad == address.as_str() {
                // A valid address code on its own is accepted; the loop's other case must not be.
                assert!(parse_invite(bad).is_ok());
                continue;
            }
            assert!(parse_invite(bad).is_err(), "{bad}");
        }
        assert!(parse_invite(&"A".repeat(5000)).is_err());
    }

    #[test]
    fn links_follow_the_web_or_scheme() {
        for base in [
            "https://example.test",
            "https://example.test/",
            "https://example.test/join",
        ] {
            assert_eq!(
                invite_link(base, "1.2.3.4:31333", "ABCDEFGH"),
                "https://example.test/join/ABCD-EFGH?server=1.2.3.4:31333"
            );
        }
        let scheme = invite_link("", "1.2.3.4:31333", "ABCDEFGH");
        assert_eq!(scheme, "exmbo://join/ABCD-EFGH?server=1.2.3.4:31333");
        // Every generated link carries the server; without one there is no link.
        assert!(scheme.contains("?server="));
        assert_eq!(invite_link("", "", "ABCDEFGH"), "");
        assert_eq!(invite_link("https://example.test", "", "ABCDEFGH"), "");
        assert_eq!(invite_link("", "", ""), "");
    }

    #[test]
    fn a_discovered_host_uses_the_current_room_code() {
        let invite = discovered_invite("192.168.1.10:31333", Some("abcd-efgh"));
        assert_eq!(invite.server.as_deref(), Some("192.168.1.10:31333"));
        assert_eq!(invite.code.as_deref(), Some("ABCDEFGH"));
        assert!(!invite.address_code);
    }
    fn invite_payload(code: &str) -> String {
        code.chars().filter(|character| *character != '-').collect()
    }

    fn invite_room() -> crate::core::room_code::RoomCode {
        crate::core::room_code::RoomCode::parse("0BCD-EFGH-JKMN").unwrap()
    }

    fn invite_example(host: &str) -> String {
        encode_invite_code(invite_room().canonical(), host).unwrap()
    }

    #[test]
    fn invite_codes_round_trip_at_twenty_characters() {
        for host in ["93.184.216.34", "1.1.1.1", "8.8.8.8"] {
            let code = invite_example(host);
            assert_eq!(invite_payload(&code).len(), INVITE_DEFAULT_CHARS);
            assert_eq!(code.len(), 24);
            let decoded = decode_invite_code(&code).unwrap();
            assert_eq!(decoded.room, "0BCDEFGHJKMN");
            assert_eq!(decoded.ip, host.parse::<Ipv4Addr>().unwrap());
            assert!(!decoded.lan_only);
        }
    }

    #[test]
    fn invite_code_golden_example() {
        assert_eq!(invite_example("93.184.216.34"), "2V3B-KW4C-MX5A-XQ3C-24X7");
        let error = decode_invite_code("2V3B-KW4C-MX5A-XQ3C-24X8").unwrap_err();
        assert_eq!(
            error,
            "That code doesn't check out. Look again at similar-looking characters (5/S, 2/Z, 8/B)."
        );
    }

    #[test]
    fn every_single_symbol_typo_and_adjacent_transposition_is_caught() {
        let code = invite_example("93.184.216.34");
        let payload = invite_payload(&code);
        let symbols: Vec<char> = payload.chars().collect();
        for position in 0..symbols.len() {
            for replacement in ALPHABET {
                let replacement = *replacement as char;
                if replacement == symbols[position] {
                    continue;
                }
                let mut changed = symbols.clone();
                changed[position] = replacement;
                let changed: String = changed.into_iter().collect();
                assert!(
                    decode_invite_code(&display_invite_code(&changed)).is_err(),
                    "single typo at {position} to {replacement} was accepted"
                );
            }
        }
        for position in 0..symbols.len() - 1 {
            if symbols[position] == symbols[position + 1] {
                continue;
            }
            let mut changed = symbols.clone();
            changed.swap(position, position + 1);
            let changed: String = changed.into_iter().collect();
            assert!(
                decode_invite_code(&display_invite_code(&changed)).is_err(),
                "transposition at {position} was accepted"
            );
        }
    }

    #[test]
    fn case_separators_label_and_lookalikes_are_tolerated() {
        let code = invite_example("1.0.0.1");
        let decoded = decode_invite_code(&code).unwrap();
        assert_eq!(
            decode_invite_code(&code.to_ascii_lowercase()).unwrap(),
            decoded
        );
        assert_eq!(
            decode_invite_code(&format!("  {}  ", code.replace('-', " "))).unwrap(),
            decoded
        );
        assert_eq!(
            decode_invite_code(&format!("{INVITE_LABEL}-{code}")).unwrap(),
            decoded
        );
        assert_eq!(
            decode_invite_code(&format!("{} {code}", INVITE_LABEL.to_ascii_lowercase())).unwrap(),
            decoded
        );
        assert_eq!(
            decode_invite_code(&code.replace('0', "O").replace('1', "I")).unwrap(),
            decoded
        );
        assert_eq!(
            decode_invite_code(&code.replace('0', "O").replace('1', "L")).unwrap(),
            decoded
        );
        assert_eq!(value(b'U'), value(b'V'));
        assert_eq!(value(b'O'), value(b'0'));
        assert_eq!(value(b'I'), value(b'1'));
        assert_eq!(value(b'L'), value(b'1'));
        assert!(looks_like_invite_code(&code));
        assert!(looks_like_invite_code(&format!("{INVITE_LABEL}-{code}")));
        assert!(!looks_like_invite_code("0BCD-EFGH-JKMN"));
        assert!(!looks_like_invite_code("0BCDEFGHJKMN"));
    }

    #[test]
    fn old_sixteen_character_codes_cannot_be_embedded() {
        let error = encode_invite_code("ABCD-EFGH-JKLM-NPQR", "93.184.216.34").unwrap_err();
        assert!(error.contains("make a new short room code"), "{error}");
        assert!(error.contains("everyone must use the new code"), "{error}");
    }

    #[test]
    fn ipv6_and_non_public_addresses_are_refused_on_encode() {
        for host in ["::1", "[2001:db8::1]"] {
            let error = encode_invite_code(invite_room().canonical(), host).unwrap_err();
            assert!(error.contains("IPv6"), "{error}");
            assert!(error.contains("not supported yet"), "{error}");
        }
        for host in [
            "10.0.0.1",
            "127.0.0.1",
            "169.254.1.1",
            "172.16.0.1",
            "192.168.1.10",
            "100.64.0.1",
            "192.0.0.1",
            "192.0.2.1",
            "198.18.0.1",
            "198.51.100.1",
            "203.0.113.1",
            "224.0.0.1",
            "240.0.0.1",
            "255.255.255.255",
        ] {
            assert!(
                encode_invite_code(invite_room().canonical(), host).is_err(),
                "{host} was accepted"
            );
        }
        let lan = encode_invite_parts(
            &invite_room(),
            "192.168.1.10".parse::<Ipv4Addr>().unwrap(),
            false,
        )
        .unwrap();
        let decoded = decode_invite_code(&lan).unwrap();
        assert!(decoded.lan_only);
        assert_eq!(decoded.ip, "192.168.1.10".parse::<Ipv4Addr>().unwrap());
    }

    #[test]
    fn entry_formatting_splits_a_combined_code_and_port() {
        let code = invite_example("93.184.216.34");
        assert_eq!(format_code_entry(&code), code);
        assert_eq!(
            format_code_entry(&format!("  rvx {}  ", code.replace('-', " "))),
            code
        );
        assert_eq!(format_code_entry("0bcdefghjkmn"), "0BCD-EFGH-JKMN");
        assert_eq!(format_code_entry("abcdefghjklmnpqr"), "ABCD-EFGH-JKLM-NPQR");
        // The optional label is stripped only when what follows is a whole payload.
        assert_eq!(format_code_entry("RVXABCDEFGHJKL"), "RVXA-BCDE-FGHJ-KL");
        assert!(!code_entry_complete("ABCD-EFGH"));
        assert!(code_entry_complete("0BCD-EFGH-JKMN"));
        assert!(code_entry_complete("ABCD-EFGH-JKLM-NPQR"));
        assert!(code_entry_complete(&code));
        assert!(!code_entry_complete("2V3B-KW4C-MX5A-XQ3C-24X")); // 19

        assert_eq!(
            split_code_port(&format!("{code}:31334")),
            (code.clone(), Some("31334".to_string()))
        );
        assert_eq!(split_code_port(&code), (code.clone(), None));
        assert_eq!(
            split_code_port(&format!("{code}:abc")),
            (format_code_entry(&format!("{code}:abc")), None)
        );
        assert_eq!(parse_port("31334"), Some(31334));
        assert_eq!(parse_port("1"), Some(1));
        assert_eq!(parse_port("65535"), Some(65535));
        assert_eq!(parse_port("0"), None);
        assert_eq!(parse_port("65536"), None);
        assert_eq!(parse_port("abc"), None);
        assert_eq!(parse_port(""), None);
        assert_eq!(
            server_with_port("93.184.216.34:31333", 32000),
            "93.184.216.34:32000"
        );
        assert_eq!(server_with_port("[::1]:31333", 32000), "[::1]:32000");
        assert_eq!(server_with_port("host", 32000), "host:32000");
    }

    #[test]
    fn code_entry_cursor_stays_after_the_same_real_characters() {
        // Typing at the end: 1234 then 5 groups as 1234-5 with the cursor after the 5.
        assert_eq!(
            format_code_entry_edit("1234", "12345"),
            ("1234-5".to_string(), None, 6)
        );
        // Typing in the middle: the cursor follows the inserted real character.
        assert_eq!(
            format_code_entry_edit("1234-5678", "1234-5X678"),
            ("1234-5X67-8".to_string(), None, 7)
        );
        // Backspace across a dash deletes the character before the dash, not just the dash.
        assert_eq!(
            format_code_entry_edit("1234-5", "12345"),
            ("1235".to_string(), None, 3)
        );
        // Backspace of a real character keeps the cursor before the following dash.
        assert_eq!(
            format_code_entry_edit("1234-5", "123-5"),
            ("1235".to_string(), None, 3)
        );
        // Paste puts the cursor at the end of the formatted code.
        assert_eq!(
            format_code_entry_edit("", "12345678901234567890"),
            ("1234-5678-9012-3456-7890".to_string(), None, 24)
        );
        assert_eq!(
            format_code_entry_edit("", "  rvx 12345678901234567890  "),
            ("1234-5678-9012-3456-7890".to_string(), None, 24)
        );
        // A code:port paste splits the port and puts the code cursor at its end.
        assert_eq!(
            format_code_entry_edit("", "123456789012:32000"),
            ("1234-5678-9012".to_string(), Some("32000".to_string()), 14)
        );
    }

    #[test]
    fn invite_input_is_bounded_and_garbage_is_rejected() {
        for bad in [
            "",
            " ",
            "RVX",
            "RVX-",
            "RVX-!!!!",
            "NOTRVX-ABCD",
            "RVX-AAAAAAAAAAAAAAAAAAA",
            "RVX-UUUUUUUUUUUUUUUUUUUUU",
            "RVX-ŁŁŁŁŁŁŁŁŁŁŁŁŁŁŁŁŁŁŁŁ",
        ] {
            assert!(decode_invite_code(bad).is_err(), "{bad:?} was accepted");
        }
        let too_long = format!("RVX-{}", "A".repeat(5000));
        let error = decode_invite_code(&too_long).unwrap_err();
        assert!(error.contains("too long"), "{error}");
    }
}
