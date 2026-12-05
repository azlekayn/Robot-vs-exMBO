//! One launcher per data folder: an invite URL opened while the launcher runs is forwarded to it.
//!
//! The primary launcher listens on a Unix socket in a private runtime directory. A second start
//! that was handed an `exmbo://` link connects, writes the link and exits, so the room dialog
//! appears in the window that is already open. Windows has no Unix socket here: a second start
//! opens its own window (noted in the report); the link still works, it is only not forwarded.

use std::path::{Path, PathBuf};
use std::sync::mpsc::{self, Receiver};

/// The private runtime folder for a data folder: `$XDG_RUNTIME_DIR/exmbo-<uid>-<hash>` or, when
/// there is no runtime folder, `<data>/runtime`. The hash keeps two data folders (and the tests)
/// from sharing a socket.
pub fn runtime_dir(data_dir: &Path) -> PathBuf {
    use std::hash::{Hash, Hasher};
    let mut hasher = std::collections::hash_map::DefaultHasher::new();
    data_dir.hash(&mut hasher);
    let hash = hasher.finish();
    #[cfg(unix)]
    let uid = nix::unistd::getuid().as_raw();
    #[cfg(not(unix))]
    let uid = 0;
    match std::env::var_os("XDG_RUNTIME_DIR") {
        Some(dir) if !dir.is_empty() => PathBuf::from(dir).join(format!("exmbo-{uid}-{hash:016x}")),
        _ => data_dir.join("runtime"),
    }
}

/// The socket file for a data folder.
pub fn socket_path(data_dir: &Path) -> PathBuf {
    runtime_dir(data_dir).join("launcher-invite.sock")
}

fn lock_path(data_dir: &Path) -> PathBuf {
    runtime_dir(data_dir).join("launcher-invite.lock")
}

/// The receiving end the window polls for forwarded invites.
pub struct InviteListener {
    rx: Receiver<String>,
    #[cfg(unix)]
    path: PathBuf,
    #[cfg(unix)]
    stop: std::sync::Arc<std::sync::atomic::AtomicBool>,
    #[cfg(unix)]
    thread: Option<std::thread::JoinHandle<()>>,
    #[cfg(unix)]
    identity: (u64, u64),
    #[cfg(unix)]
    _lock: nix::fcntl::Flock<std::fs::File>,
}

impl InviteListener {
    /// Takes a forwarded invite, if one arrived since the last poll.
    pub fn try_recv(&self) -> Option<String> {
        self.rx.try_recv().ok()
    }
}

#[cfg(unix)]
impl Drop for InviteListener {
    fn drop(&mut self) {
        use std::os::unix::fs::MetadataExt;
        self.stop.store(true, std::sync::atomic::Ordering::Relaxed);
        if let Some(thread) = self.thread.take() {
            let _ = thread.join();
        }
        // Remove the socket only when it is still the inode this listener created.
        if let Ok(meta) = std::fs::symlink_metadata(&self.path) {
            if (meta.dev(), meta.ino()) == self.identity {
                let _ = std::fs::remove_file(&self.path);
            }
        }
    }
}

/// Sends `invite` to a launcher already listening on `data_dir`'s socket. Returns whether one
/// answered.
pub fn forward(data_dir: &Path, invite: &str) -> bool {
    #[cfg(unix)]
    {
        use std::io::Write;
        use std::os::unix::net::UnixStream;
        let Ok(mut stream) = UnixStream::connect(socket_path(data_dir)) else {
            return false;
        };
        let mut text = invite.trim().to_string();
        text.push('\n');
        stream.write_all(text.as_bytes()).is_ok()
    }
    #[cfg(not(unix))]
    {
        let _ = (data_dir, invite);
        false
    }
}

#[cfg(any(
    target_os = "macos",
    target_os = "freebsd",
    target_os = "openbsd",
    target_os = "netbsd",
    target_os = "dragonfly"
))]
fn peer_uid(stream: &std::os::unix::net::UnixStream) -> Option<u32> {
    use std::os::fd::AsRawFd;
    let mut uid: nix::libc::uid_t = 0;
    let mut gid: nix::libc::gid_t = 0;
    let result = unsafe { nix::libc::getpeereid(stream.as_raw_fd(), &mut uid, &mut gid) };
    (result == 0).then_some(uid)
}

#[cfg(unix)]
fn private_dir(dir: &Path) -> std::io::Result<()> {
    use std::os::unix::fs::PermissionsExt;
    std::fs::create_dir_all(dir)?;
    std::fs::set_permissions(dir, std::fs::Permissions::from_mode(0o700))
}

/// Starts the listener for `data_dir`. `None` when another launcher owns the socket or it cannot
/// be bound; the window then runs without forwarded invites.
pub fn listen(data_dir: &Path) -> Option<InviteListener> {
    #[cfg(unix)]
    {
        use std::io::Read;
        use std::os::unix::fs::{FileTypeExt, MetadataExt, PermissionsExt};
        use std::os::unix::net::{UnixListener, UnixStream};
        use std::sync::atomic::{AtomicBool, Ordering};
        use std::sync::Arc;
        use std::time::Duration;

        let dir = runtime_dir(data_dir);
        private_dir(&dir).ok()?;
        // One listener per folder: a lock file held for the listener's lifetime.
        let lock = std::fs::OpenOptions::new()
            .create(true)
            .truncate(false)
            .read(true)
            .write(true)
            .open(lock_path(data_dir))
            .ok()?;
        let _ =
            std::fs::set_permissions(lock_path(data_dir), std::fs::Permissions::from_mode(0o600));
        let lock = match nix::fcntl::Flock::lock(lock, nix::fcntl::FlockArg::LockExclusiveNonblock)
        {
            Ok(lock) => lock,
            Err(_) => return None,
        };
        let path = socket_path(data_dir);
        // A live listener keeps its socket: try to connect before unlinking a stale file.
        if UnixStream::connect(&path).is_ok() {
            return None;
        }
        if let Ok(meta) = std::fs::symlink_metadata(&path) {
            if !meta.file_type().is_socket() {
                return None;
            }
            let _ = std::fs::remove_file(&path);
        }
        let listener = UnixListener::bind(&path).ok()?;
        let _ = std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600));
        let meta = std::fs::symlink_metadata(&path).ok()?;
        let identity = (meta.dev(), meta.ino());
        let our_uid = nix::unistd::getuid();
        let (tx, rx) = mpsc::channel::<String>();
        let stop = Arc::new(AtomicBool::new(false));
        let thread_stop = Arc::clone(&stop);
        let _ = listener.set_nonblocking(true);
        let thread = std::thread::Builder::new()
            .name("sanctuary-invite-listener".into())
            .spawn(move || {
                while !thread_stop.load(Ordering::Relaxed) {
                    let (mut stream, _) = match listener.accept() {
                        Ok(accepted) => accepted,
                        Err(error) if error.kind() == std::io::ErrorKind::WouldBlock => {
                            std::thread::sleep(Duration::from_millis(50));
                            continue;
                        }
                        Err(_) => break,
                    };
                    // Only the same user may inject an invite.
                    #[cfg(target_os = "linux")]
                    {
                        let creds = nix::sys::socket::getsockopt(
                            &stream,
                            nix::sys::socket::sockopt::PeerCredentials,
                        );
                        if !matches!(creds, Ok(creds) if creds.uid() == our_uid.as_raw()) {
                            continue;
                        }
                    }
                    #[cfg(any(
                        target_os = "macos",
                        target_os = "freebsd",
                        target_os = "openbsd",
                        target_os = "netbsd",
                        target_os = "dragonfly"
                    ))]
                    {
                        let Some(uid) = peer_uid(&stream) else {
                            continue;
                        };
                        if uid != our_uid.as_raw() {
                            continue;
                        }
                    }
                    #[cfg(not(any(
                        target_os = "linux",
                        target_os = "macos",
                        target_os = "freebsd",
                        target_os = "openbsd",
                        target_os = "netbsd",
                        target_os = "dragonfly"
                    )))]
                    {
                        // No portable peer-credential call here; the socket folder is 0700 and
                        // the socket 0600, so only this user can connect.
                    }
                    let _ = stream.set_read_timeout(Some(Duration::from_millis(500)));
                    let mut text = String::new();
                    let mut buf = [0u8; 1024];
                    while text.len() < 8192 {
                        match stream.read(&mut buf) {
                            Ok(0) => break,
                            Ok(n) => {
                                text.push_str(&String::from_utf8_lossy(&buf[..n]));
                                if text.contains('\n') {
                                    break;
                                }
                            }
                            Err(_) => break,
                        }
                    }
                    let line = text.lines().next().unwrap_or("").trim();
                    if !line.is_empty() && tx.send(line.to_string()).is_err() {
                        break;
                    }
                }
            })
            .ok()?;
        Some(InviteListener {
            rx,
            path,
            stop,
            thread: Some(thread),
            identity,
            _lock: lock,
        })
    }
    #[cfg(not(unix))]
    {
        let _ = data_dir;
        let (_tx, rx) = mpsc::channel::<String>();
        Some(InviteListener { rx })
    }
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use std::time::{Duration, Instant};

    #[test]
    fn a_forwarded_invite_reaches_the_listener() {
        let dir = tempfile::tempdir().unwrap();
        let listener = listen(dir.path()).expect("the first listener takes the socket");
        assert!(forward(
            dir.path(),
            "exmbo://join/ABCD-EFGH?server=192.168.1.10:31333"
        ));
        let start = Instant::now();
        let mut got = None;
        while start.elapsed() < Duration::from_secs(2) {
            if let Some(text) = listener.try_recv() {
                got = Some(text);
                break;
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        assert_eq!(
            got.as_deref(),
            Some("exmbo://join/ABCD-EFGH?server=192.168.1.10:31333")
        );
        // Dropping the listener lets a new one take the socket.
        drop(listener);
        assert!(listen(dir.path()).is_some());
    }

    #[test]
    fn a_second_listener_does_not_displace_the_first() {
        let dir = tempfile::tempdir().unwrap();
        let first = listen(dir.path()).expect("the first listener takes the socket");
        assert!(
            listen(dir.path()).is_none(),
            "a live listener keeps its socket"
        );
        assert!(forward(dir.path(), "exmbo://join/ABCD-EFGH"));
        let start = Instant::now();
        let mut got = None;
        while start.elapsed() < Duration::from_secs(2) {
            if let Some(text) = first.try_recv() {
                got = Some(text);
                break;
            }
            std::thread::sleep(Duration::from_millis(20));
        }
        assert!(got.is_some());
    }

    #[test]
    fn the_socket_folder_and_file_are_private() {
        use std::os::unix::fs::PermissionsExt;
        let dir = tempfile::tempdir().unwrap();
        let _listener = listen(dir.path()).expect("listener");
        let folder = runtime_dir(dir.path());
        let socket = socket_path(dir.path());
        let folder_mode = std::fs::metadata(&folder).unwrap().permissions().mode() & 0o777;
        let socket_mode = std::fs::metadata(&socket).unwrap().permissions().mode() & 0o777;
        assert_eq!(folder_mode, 0o700);
        assert_eq!(socket_mode, 0o600);
    }

    #[test]
    fn forwarding_without_a_listener_reports_nobody_home() {
        let dir = tempfile::tempdir().unwrap();
        assert!(!forward(dir.path(), "exmbo://join/ABCD-EFGH"));
    }
}
