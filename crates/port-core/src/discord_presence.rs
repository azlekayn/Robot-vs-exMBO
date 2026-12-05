//! `scripts/discord_presence.py`: Discord Rich Presence over Discord's local IPC endpoint.
//!
//! This adds no network surface: it only ever connects to the same local Discord IPC paths the
//! Python implementation probes (`$XDG_RUNTIME_DIR`, `$TMPDIR`, `$TMP`, `$TEMP`, `/tmp` and the
//! Flatpak/Snap subfolders on Unix; `\\.\pipe\discord-ipc-N` on Windows), sends the same
//! handshake and `SET_ACTIVITY` frames, and answers `PING` with `PONG`. Nothing is published
//! unless `EXMBO_DISCORD_ID` (or an explicit client id) is set and `EXMBO_DISCORD` is not
//! `"0"`. Failures are silent, exactly like the Python client.

use std::io::{self, Read, Write};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::thread::JoinHandle;
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use serde_json::{Map, Value};

pub const CLIENT_ID: &str = "";
pub const RETRY_SECONDS: u64 = 15;
pub const JOIN_SECONDS: u64 = 3;
const POLL_MILLIS: u64 = 100;
const READ_MILLIS: u64 = 5000;
const MAX_FRAME: u32 = 1024 * 1024;

const HANDSHAKE: u32 = 0;
const FRAME: u32 = 1;
const CLOSE: u32 = 2;
const PING: u32 = 3;
const PONG: u32 = 4;

/// One Discord IPC endpoint. Reads may time out (the callers poll `stop` between attempts).
trait Transport {
    fn write_all(&mut self, data: &[u8]) -> io::Result<()>;
    /// Returns what is available; an empty read means the peer closed the connection.
    fn read(&mut self, size: usize) -> io::Result<Vec<u8>>;
    fn close(&mut self);
}

fn frame_body(payload: &Value) -> io::Result<Vec<u8>> {
    Ok(serde_json::to_vec(payload)?)
}

/// `pack(opcode, payload)`: an 8-byte header and compact JSON.
pub fn pack(opcode: u32, payload: &Value) -> Vec<u8> {
    let body = frame_body(payload).unwrap_or_default();
    let mut frame = Vec::with_capacity(8 + body.len());
    frame.extend_from_slice(&opcode.to_le_bytes());
    frame.extend_from_slice(&(body.len() as u32).to_le_bytes());
    frame.extend_from_slice(&body);
    frame
}

/// `activity(started)`: the only presence field the Python client publishes.
pub fn activity(started: i64) -> Value {
    let mut timestamps = Map::new();
    timestamps.insert("start".to_string(), Value::from(started));
    let mut activity = Map::new();
    activity.insert("timestamps".to_string(), Value::Object(timestamps));
    Value::Object(activity)
}

fn uuid4() -> String {
    let mut bytes = [0u8; 16];
    if getrandom::fill(&mut bytes).is_err() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|duration| duration.as_nanos() as u64)
            .unwrap_or(0);
        bytes[..8].copy_from_slice(&nanos.to_le_bytes());
        bytes[8..].copy_from_slice(&u64::from(std::process::id()).to_le_bytes());
    }
    bytes[6] = (bytes[6] & 0x0f) | 0x40;
    bytes[8] = (bytes[8] & 0x3f) | 0x80;
    let mut text = String::with_capacity(36);
    for (index, byte) in bytes.iter().enumerate() {
        if index == 4 || index == 6 || index == 8 || index == 10 {
            text.push('-');
        }
        text.push_str(&format!("{byte:02x}"));
    }
    text
}

/// `set_activity(pid, value)`: the `SET_ACTIVITY` frame (a random nonce, as Python's `uuid4`).
pub fn set_activity(pid: u32, value: Option<&Value>) -> Vec<u8> {
    let mut args = Map::new();
    args.insert("pid".to_string(), Value::from(pid));
    if let Some(value) = value {
        args.insert("activity".to_string(), value.clone());
    }
    let mut payload = Map::new();
    payload.insert("cmd".to_string(), Value::from("SET_ACTIVITY"));
    payload.insert("args".to_string(), Value::Object(args));
    payload.insert("nonce".to_string(), Value::from(uuid4()));
    pack(FRAME, &Value::Object(payload))
}

/// True when the stop flag asks the client to finish.
fn stopped(stop: &Arc<AtomicBool>) -> bool {
    stop.load(Ordering::Relaxed)
}

/// `read_exact`: fill `size` bytes, polling the stop flag and the deadline while the transport
/// has nothing yet.
fn read_exact(
    transport: &mut dyn Transport,
    size: usize,
    stop: Option<&Arc<AtomicBool>>,
    timeout: Option<Duration>,
) -> io::Result<Vec<u8>> {
    let deadline = timeout.map(|timeout| Instant::now() + timeout);
    let mut data = Vec::with_capacity(size);
    while data.len() < size {
        if stop.is_some_and(stopped) {
            return Err(io::Error::new(
                io::ErrorKind::ConnectionAborted,
                "Discord presence stopped",
            ));
        }
        if deadline.is_some_and(|deadline| Instant::now() >= deadline) {
            return Err(io::Error::new(
                io::ErrorKind::TimedOut,
                "Discord response timed out",
            ));
        }
        match transport.read(size - data.len()) {
            Ok(chunk) if !chunk.is_empty() => data.extend_from_slice(&chunk),
            Ok(_) => {
                return Err(io::Error::new(
                    io::ErrorKind::ConnectionAborted,
                    "Discord closed the connection",
                ))
            }
            Err(error)
                if error.kind() == io::ErrorKind::WouldBlock
                    || error.kind() == io::ErrorKind::TimedOut =>
            {
                continue;
            }
            Err(error) => return Err(error),
        }
    }
    Ok(data)
}

fn rejected(message: &str) -> io::Error {
    io::Error::new(io::ErrorKind::InvalidData, message.to_string())
}

/// `read_frame`: one `FRAME` payload as an object, answering pings and skipping pongs.
fn read_frame(
    transport: &mut dyn Transport,
    stop: Option<&Arc<AtomicBool>>,
    timeout: Option<Duration>,
) -> io::Result<Value> {
    loop {
        let header = read_exact(transport, 8, stop, timeout)?;
        let mut raw = [0u8; 4];
        raw.copy_from_slice(&header[..4]);
        let opcode = u32::from_le_bytes(raw);
        raw.copy_from_slice(&header[4..]);
        let length = u32::from_le_bytes(raw);
        if length > MAX_FRAME {
            return Err(rejected("Discord frame is too large"));
        }
        let body = if length == 0 {
            Vec::new()
        } else {
            read_exact(transport, length as usize, stop, timeout)?
        };
        match opcode {
            PING => {
                // The payload is echoed verbatim with the PONG opcode.
                let mut answered = Vec::with_capacity(8 + body.len());
                answered.extend_from_slice(&PONG.to_le_bytes());
                answered.extend_from_slice(&(body.len() as u32).to_le_bytes());
                answered.extend_from_slice(&body);
                transport.write_all(&answered)?;
                continue;
            }
            PONG => continue,
            CLOSE => {
                return Err(io::Error::new(
                    io::ErrorKind::ConnectionAborted,
                    "Discord closed the connection",
                ))
            }
            FRAME => {
                let data = if body.is_empty() {
                    Value::Object(Map::new())
                } else {
                    serde_json::from_slice(&body)
                        .map_err(|error| rejected(&format!("bad Discord frame: {error}")))?
                };
                if !data.is_object() {
                    return Err(rejected("Discord frame must contain an object"));
                }
                return Ok(data);
            }
            _ => return Err(rejected("Unexpected Discord opcode")),
        }
    }
}

#[cfg(unix)]
struct SocketTransport {
    stream: std::os::unix::net::UnixStream,
}

#[cfg(unix)]
impl SocketTransport {
    fn connect(path: &PathBuf) -> io::Result<Self> {
        let stream = std::os::unix::net::UnixStream::connect(path)?;
        let poll = Duration::from_millis(POLL_MILLIS);
        stream.set_read_timeout(Some(poll))?;
        stream.set_write_timeout(Some(poll))?;
        Ok(Self { stream })
    }
}

#[cfg(unix)]
impl Transport for SocketTransport {
    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        Write::write_all(&mut self.stream, data)
    }

    fn read(&mut self, size: usize) -> io::Result<Vec<u8>> {
        let mut buffer = vec![0u8; size];
        match Read::read(&mut self.stream, &mut buffer) {
            Ok(count) => {
                buffer.truncate(count);
                Ok(buffer)
            }
            Err(error) => Err(error),
        }
    }

    fn close(&mut self) {
        let _ = self.stream.shutdown(std::net::Shutdown::Both);
    }
}

#[cfg(windows)]
struct PipeTransport {
    file: std::fs::File,
    pipe: windows_sys::Win32::Foundation::HANDLE,
}

#[cfg(windows)]
impl PipeTransport {
    fn connect(path: &PathBuf) -> io::Result<Self> {
        use std::os::windows::io::AsRawHandle;
        use windows_sys::Win32::System::Pipes::{
            PeekNamedPipe, SetNamedPipeHandleState, PIPE_NOWAIT, PIPE_READMODE_BYTE,
        };
        let file = std::fs::OpenOptions::new()
            .read(true)
            .write(true)
            .open(path)?;
        let pipe = file.as_raw_handle() as windows_sys::Win32::Foundation::HANDLE;
        let mode = PIPE_NOWAIT | PIPE_READMODE_BYTE;
        // Nonblocking writes also prevent a stalled Discord client from holding up shutdown.
        let ok =
            unsafe { SetNamedPipeHandleState(pipe, &mode, std::ptr::null(), std::ptr::null()) };
        let _ = PeekNamedPipe;
        if ok == 0 {
            return Err(io::Error::last_os_error());
        }
        Ok(Self { file, pipe })
    }
}

#[cfg(windows)]
impl Transport for PipeTransport {
    fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
        self.file.write_all(data)
    }

    fn read(&mut self, size: usize) -> io::Result<Vec<u8>> {
        use windows_sys::Win32::System::Pipes::PeekNamedPipe;
        let mut available = 0u32;
        let ok = unsafe {
            PeekNamedPipe(
                self.pipe,
                std::ptr::null_mut(),
                0,
                std::ptr::null_mut(),
                &mut available,
                std::ptr::null_mut(),
            )
        };
        if ok == 0 {
            return Err(io::Error::last_os_error());
        }
        if available == 0 {
            std::thread::sleep(Duration::from_millis(10));
            return Err(io::ErrorKind::WouldBlock.into());
        }
        let mut buffer = vec![0u8; size.min(available as usize)];
        let count = self.file.read(&mut buffer)?;
        buffer.truncate(count);
        Ok(buffer)
    }

    fn close(&mut self) {
        let _ = self.file.flush();
    }
}

fn connect(path: &PathBuf) -> io::Result<Box<dyn Transport>> {
    #[cfg(unix)]
    {
        Ok(Box::new(SocketTransport::connect(path)?))
    }
    #[cfg(windows)]
    {
        Ok(Box::new(PipeTransport::connect(path)?))
    }
}

/// The IPC endpoints Python probes, in the same order.
pub fn candidates() -> Vec<PathBuf> {
    candidates_from(|name| std::env::var_os(name))
}

fn candidates_from<F>(variable: F) -> Vec<PathBuf>
where
    F: Fn(&str) -> Option<std::ffi::OsString>,
{
    #[cfg(windows)]
    {
        let _ = variable;
        return (0..10)
            .map(|index| PathBuf::from(format!(r"\\?\pipe\discord-ipc-{index}")))
            .collect();
    }
    #[cfg(not(windows))]
    {
        let mut bases: Vec<PathBuf> = Vec::new();
        for name in ["XDG_RUNTIME_DIR", "TMPDIR", "TMP", "TEMP"] {
            if let Some(value) = variable(name) {
                if !value.is_empty() {
                    let path = PathBuf::from(value);
                    if !bases.contains(&path) {
                        bases.push(path);
                    }
                }
            }
        }
        let default = PathBuf::from("/tmp");
        if !bases.contains(&default) {
            bases.push(default);
        }
        let mut paths = Vec::with_capacity(bases.len() * 3 * 10);
        for base in bases {
            for sub in ["", "app/com.discordapp.Discord", "snap.discord"] {
                for index in 0..10 {
                    paths.push(base.join(sub).join(format!("discord-ipc-{index}")));
                }
            }
        }
        paths
    }
}

fn handshake(
    transport: &mut dyn Transport,
    client_id: &str,
    stop: &Arc<AtomicBool>,
) -> io::Result<()> {
    let mut payload = Map::new();
    payload.insert("v".to_string(), Value::from(1));
    payload.insert("client_id".to_string(), Value::from(client_id));
    transport.write_all(&pack(HANDSHAKE, &Value::Object(payload)))?;
    let data = read_frame(
        transport,
        Some(stop),
        Some(Duration::from_millis(READ_MILLIS)),
    )?;
    if data.get("evt").and_then(Value::as_str) != Some("READY") {
        return Err(rejected("Discord rejected the handshake"));
    }
    Ok(())
}

fn send_activity(
    transport: &mut dyn Transport,
    value: &Value,
    pid: u32,
    stop: &Arc<AtomicBool>,
) -> io::Result<()> {
    transport.write_all(&set_activity(pid, Some(value)))?;
    let data = read_frame(
        transport,
        Some(stop),
        Some(Duration::from_millis(READ_MILLIS)),
    )?;
    if data.get("evt").and_then(Value::as_str) == Some("ERROR") {
        return Err(rejected("Discord rejected the activity"));
    }
    Ok(())
}

/// The presence client. `new` starts the background thread exactly when the Python class does.
pub struct Presence {
    stop: Arc<AtomicBool>,
    thread: Option<JoinHandle<()>>,
}

impl Presence {
    pub fn new(client_id: Option<String>, pid: Option<u32>) -> Self {
        Self::start(
            candidates(),
            client_id,
            pid,
            crate::env::get(crate::env::DISCORD_ID),
            crate::env::get(crate::env::DISCORD),
        )
    }

    /// The same client with explicit IPC paths, for the equivalence test and a host that
    /// resolves its own candidates.
    pub fn with_candidates(
        candidates: Vec<PathBuf>,
        client_id: Option<String>,
        pid: Option<u32>,
    ) -> Self {
        Self::start(candidates, client_id, pid, None, None)
    }

    fn start(
        candidates: Vec<PathBuf>,
        client_id: Option<String>,
        pid: Option<u32>,
        environment_client_id: Option<String>,
        environment_switch: Option<String>,
    ) -> Self {
        let stop = Arc::new(AtomicBool::new(false));
        let client_id = client_id
            .filter(|value| !value.is_empty())
            .or(environment_client_id)
            .unwrap_or_else(|| CLIENT_ID.to_string());
        if client_id.is_empty() || environment_switch.as_deref() == Some("0") {
            return Self { stop, thread: None };
        }
        let pid = pid.unwrap_or_else(std::process::id);
        let started = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|duration| duration.as_secs() as i64)
            .unwrap_or(0);
        let thread_stop = Arc::clone(&stop);
        let thread = std::thread::Builder::new()
            .name("discord-presence".to_string())
            .spawn(move || {
                while !stopped(&thread_stop) {
                    publish_with(&thread_stop, &candidates, &client_id, pid, started);
                    wait(&thread_stop, Duration::from_secs(RETRY_SECONDS));
                }
            })
            .ok();
        Self { stop, thread }
    }

    pub fn close(&mut self) {
        self.stop.store(true, Ordering::Relaxed);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
    }
}

impl Drop for Presence {
    fn drop(&mut self) {
        self.close();
    }
}

fn wait(stop: &Arc<AtomicBool>, duration: Duration) {
    let deadline = Instant::now() + duration;
    while !stopped(stop) && Instant::now() < deadline {
        std::thread::sleep(Duration::from_millis(POLL_MILLIS));
    }
}

fn publish_with(
    stop: &Arc<AtomicBool>,
    candidates: &[PathBuf],
    client_id: &str,
    pid: u32,
    started: i64,
) {
    let mut transport = None;
    for path in candidates {
        if stopped(stop) {
            break;
        }
        if let Ok(opened) = connect(path) {
            transport = Some(opened);
            break;
        }
    }
    let Some(mut transport) = transport else {
        return;
    };
    let mut published = false;
    let result = (|| -> io::Result<()> {
        handshake(&mut *transport, client_id, stop)?;
        send_activity(&mut *transport, &activity(started), pid, stop)?;
        published = true;
        while !stopped(stop) {
            let data = read_frame(&mut *transport, Some(stop), None)?;
            if data.get("evt").and_then(Value::as_str) == Some("ERROR") {
                return Err(rejected("Discord rejected the activity"));
            }
        }
        Ok(())
    })();
    let _ = result;
    if published && stopped(stop) {
        let _ = transport.write_all(&set_activity(pid, None));
        let _ = transport.write_all(&pack(CLOSE, &Value::Object(Map::new())));
    }
    transport.close();
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;
    use std::path::Path;

    struct Scripted {
        incoming: std::collections::VecDeque<u8>,
        written: Vec<u8>,
    }

    impl Transport for Scripted {
        fn write_all(&mut self, data: &[u8]) -> io::Result<()> {
            self.written.extend_from_slice(data);
            Ok(())
        }

        fn read(&mut self, size: usize) -> io::Result<Vec<u8>> {
            let mut chunk = Vec::new();
            for _ in 0..size {
                match self.incoming.pop_front() {
                    Some(byte) => chunk.push(byte),
                    None => break,
                }
            }
            Ok(chunk)
        }

        fn close(&mut self) {}
    }

    fn frame(opcode: u32, body: &str) -> Vec<u8> {
        let mut out = Vec::new();
        out.extend_from_slice(&opcode.to_le_bytes());
        out.extend_from_slice(&(body.len() as u32).to_le_bytes());
        out.extend_from_slice(body.as_bytes());
        out
    }

    #[test]
    fn set_activity_is_the_python_json_shape() {
        let start = activity(1_234);
        let frame = set_activity(42, Some(&start));
        let mut header = [0u8; 8];
        header.copy_from_slice(&frame[..8]);
        assert_eq!(
            u32::from_le_bytes([header[0], header[1], header[2], header[3]]),
            FRAME
        );
        let text = std::str::from_utf8(&frame[8..]).unwrap();
        assert!(text.starts_with(r#"{"cmd":"SET_ACTIVITY","args":{"pid":42,"activity":{"timestamps":{"start":1234}}},"nonce":""#));
        let value: Value = serde_json::from_str(text).unwrap();
        let nonce = value.get("nonce").and_then(Value::as_str).unwrap();
        assert_eq!(nonce.len(), 36);
        assert_eq!(nonce.as_bytes()[14], b'4');
        let close = set_activity(42, None);
        let text = std::str::from_utf8(&close[8..]).unwrap();
        assert!(text.contains(r#""args":{"pid":42},"#));
    }

    #[test]
    fn read_frame_answers_ping_and_skips_pong() {
        let mut incoming = frame(PING, r#"{"x":1}"#);
        incoming.extend(frame(PONG, "{}"));
        incoming.extend(frame(FRAME, r#"{"evt":"READY"}"#));
        let mut transport = Scripted {
            incoming: incoming.into(),
            written: Vec::new(),
        };
        let data = read_frame(&mut transport, None, None).unwrap();
        assert_eq!(data.get("evt").and_then(Value::as_str), Some("READY"));
        assert_eq!(&transport.written[..8], &frame(PONG, r#"{"x":1}"#)[..8]);
        assert_eq!(&transport.written[8..], br#"{"x":1}"#);
    }

    #[test]
    fn read_frame_rejects_oversized_bodies_and_foreign_opcodes() {
        for incoming in [
            {
                let mut out = Vec::new();
                out.extend_from_slice(&FRAME.to_le_bytes());
                out.extend_from_slice(&(MAX_FRAME + 1).to_le_bytes());
                out
            },
            frame(9, "{}"),
            frame(FRAME, "[]"),
            frame(CLOSE, "{}"),
        ] {
            let mut transport = Scripted {
                incoming: incoming.into(),
                written: Vec::new(),
            };
            assert!(read_frame(&mut transport, None, None).is_err());
        }
    }

    #[test]
    fn candidates_keep_the_python_order_and_drop_duplicates() {
        let mut variables = std::collections::HashMap::new();
        variables.insert("XDG_RUNTIME_DIR", "/run/user/1");
        variables.insert("TMPDIR", "/run/user/1");
        variables.insert("TMP", "");
        let paths = candidates_from(|name| {
            variables
                .get(name)
                .map(|value| std::ffi::OsString::from(*value))
        });
        assert_eq!(paths.len(), 60);
        assert_eq!(paths[0], Path::new("/run/user/1/discord-ipc-0"));
        assert_eq!(
            paths[10],
            Path::new("/run/user/1/app/com.discordapp.Discord/discord-ipc-0")
        );
        assert_eq!(paths[30], Path::new("/tmp/discord-ipc-0"));
        let last = paths.len() - 1;
        assert_eq!(paths[last], Path::new("/tmp/snap.discord/discord-ipc-9"));
    }

    #[cfg(unix)]
    #[test]
    fn publishes_and_clears_the_presence_over_a_local_socket() {
        let dir = tempfile::tempdir().unwrap();
        let socket = dir.path().join("discord-ipc-0");
        let listener = std::os::unix::net::UnixListener::bind(&socket).unwrap();
        let server = std::thread::spawn(move || {
            let (mut stream, _) = listener.accept().unwrap();
            stream
                .set_read_timeout(Some(Duration::from_secs(5)))
                .unwrap();
            let mut handshake = Vec::new();
            read_message(&mut stream, &mut handshake);
            let text = String::from_utf8(handshake[8..].to_vec()).unwrap();
            assert!(text.contains(r#""client_id":"123""#));
            stream
                .write_all(&frame(FRAME, r#"{"evt":"READY"}"#))
                .unwrap();
            let mut activity = Vec::new();
            read_message(&mut stream, &mut activity);
            let text = String::from_utf8(activity[8..].to_vec()).unwrap();
            assert!(text.contains(r#""cmd":"SET_ACTIVITY""#));
            assert!(text.contains(r#""activity":{"timestamps":{"start":"#));
            // Discord acknowledges the frame; without this the client waits for its reply.
            stream.write_all(&frame(FRAME, "{}")).unwrap();
            let mut cleared = Vec::new();
            read_message(&mut stream, &mut cleared);
            let text = String::from_utf8(cleared[8..].to_vec()).unwrap();
            assert_eq!(
                &cleared[..4],
                &FRAME.to_le_bytes(),
                "the first shutdown frame clears the activity"
            );
            assert!(text.contains(r#""args":{"pid":42}"#));
            let mut close = Vec::new();
            read_message(&mut stream, &mut close);
            assert_eq!(&close[..4], &CLOSE.to_le_bytes());
        });
        let mut presence =
            Presence::start(vec![socket], Some("123".to_string()), Some(42), None, None);
        std::thread::sleep(Duration::from_millis(400));
        presence.close();
        server.join().unwrap();
    }

    #[cfg(unix)]
    fn read_message(stream: &mut std::os::unix::net::UnixStream, out: &mut Vec<u8>) {
        let mut header = [0u8; 8];
        stream.read_exact(&mut header).unwrap();
        let length = u32::from_le_bytes([header[4], header[5], header[6], header[7]]) as usize;
        let mut body = vec![0u8; length];
        stream.read_exact(&mut body).unwrap();
        out.extend_from_slice(&header);
        out.extend_from_slice(&body);
    }
}
