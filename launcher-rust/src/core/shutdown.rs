//! A request to close the launcher from outside the window: SIGTERM, SIGINT, SIGHUP on Unix; a
//! console Ctrl+C/Ctrl+Break on Windows.
//!
//! The default action for those signals ends the process at once, so no destructor runs and the
//! [`ServerProcess`](super::server::ServerProcess) child this run started is left behind with its
//! ports (31333/31350) and its UPnP mapping open (2026-12-14, the 738397 orphan). The handler only
//! records the request; the window's own close path (settings saved, then this run's server
//! stopped) runs it, exactly as the close button does.

use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::OnceLock;
use std::time::Instant;

static REQUESTED: AtomicBool = AtomicBool::new(false);
/// When the request was first observed by [`request_age_seconds`] (monotonic milliseconds);
/// `UNSET` until then (0 is a valid instant, so it cannot be the sentinel).
static REQUEST_AT: AtomicU64 = AtomicU64::new(UNSET);
const UNSET: u64 = u64::MAX;
/// The process's monotonic origin. A wall clock step must not postpone the forced exit (R3).
static CLOCK: OnceLock<Instant> = OnceLock::new();

fn monotonic_ms() -> u64 {
    // The origin is only a reference for differences; starting it an hour back keeps a
    // "request was seen N seconds ago" stamp positive in tests that run right after start-up.
    CLOCK
        .get_or_init(|| Instant::now() - std::time::Duration::from_secs(3600))
        .elapsed()
        .as_millis() as u64
}

/// Whether a shutdown signal came since [`install`].
pub fn requested() -> bool {
    if REQUESTED.load(Ordering::Relaxed) {
        return true;
    }
    #[cfg(windows)]
    {
        // The console handler the launcher installs for Ctrl+C/Ctrl+Break sets this one.
        super::platform::interrupted()
    }
    #[cfg(not(windows))]
    {
        false
    }
}

/// Records a request (the signal handlers call this; tests too).
pub fn request() {
    REQUESTED.store(true, Ordering::Relaxed);
}

/// Seconds since the request was first observed (`Some(0)` on the first call), or `None` without a
/// request. The close path saves the settings first and may refuse; a signal must not be ignored
/// forever, so the launcher forces its exit once this passes a short grace period.
pub fn request_age_seconds() -> Option<u64> {
    if !requested() {
        return None;
    }
    let now = monotonic_ms();
    let at = REQUEST_AT.load(Ordering::Relaxed);
    if at == UNSET {
        // First observation starts the grace period; a racing reader keeps the first stamp.
        let _ = REQUEST_AT.compare_exchange(UNSET, now, Ordering::Relaxed, Ordering::Relaxed);
        return Some(0);
    }
    Some(now.saturating_sub(at) / 1000)
}

/// `now - at` in whole seconds, saturating; kept separate so the grace period is testable
/// without waiting.
fn age_seconds(now: u64, at: u64) -> u64 {
    now.saturating_sub(at) / 1000
}

/// Clears the request so another test starts from a known state (also the UI test's setup).
#[doc(hidden)]
pub fn clear() {
    REQUESTED.store(false, Ordering::Relaxed);
    REQUEST_AT.store(UNSET, Ordering::Relaxed);
}

/// Pretends the request was first seen `seconds` ago, for the launcher's forced-exit test; never
/// called by the launcher itself.
#[doc(hidden)]
pub fn set_request_age(seconds: u64) {
    REQUESTED.store(true, Ordering::Relaxed);
    let at = monotonic_ms().saturating_sub(seconds.saturating_mul(1000));
    REQUEST_AT.store(at, Ordering::Relaxed);
}

#[cfg(test)]
/// The signal tests share one process-wide flag: they take turns.
pub(crate) static TEST_LOCK: std::sync::Mutex<()> = std::sync::Mutex::new(());

#[cfg(unix)]
pub fn install() -> Result<(), String> {
    use nix::sys::signal::{sigaction, SaFlags, SigAction, SigHandler, SigSet, Signal};

    // The handler runs on the signal's thread and may interrupt anything: an atomic store is
    // async-signal-safe, closing the window is not.
    extern "C" fn on_signal(_signal: i32) {
        REQUESTED.store(true, Ordering::Relaxed);
    }

    let action = SigAction::new(
        SigHandler::Handler(on_signal),
        SaFlags::empty(),
        SigSet::empty(),
    );
    for signal in [Signal::SIGTERM, Signal::SIGINT, Signal::SIGHUP] {
        // SAFETY: the handler is a plain function valid for the life of the process and only
        // stores to an atomic.
        unsafe { sigaction(signal, &action) }
            .map_err(|error| format!("could not handle {signal}: {error}"))?;
    }
    Ok(())
}

/// The console handler the launcher already installs for Ctrl+C/Ctrl+Break (`platform`); it sets
/// the same kind of flag. A `TerminateProcess` (Task Manager, `taskkill /F`) cannot be caught, and
/// Windows gives no orderly shutdown for it.
#[cfg(windows)]
pub fn install() -> Result<(), String> {
    super::platform::catch_interrupt();
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn lock() -> std::sync::MutexGuard<'static, ()> {
        TEST_LOCK
            .lock()
            .unwrap_or_else(|poisoned| poisoned.into_inner())
    }

    #[test]
    fn a_request_is_recorded_once() {
        let _guard = lock();
        clear();
        assert!(!requested());
        assert_eq!(request_age_seconds(), None);
        request();
        assert!(requested());
        assert_eq!(request_age_seconds(), Some(0));
        clear();
        assert_eq!(request_age_seconds(), None);
    }

    #[test]
    fn the_grace_period_is_three_seconds() {
        assert_eq!(age_seconds(0, 0), 0);
        assert_eq!(age_seconds(2_999, 0), 2);
        assert_eq!(age_seconds(3_000, 0), 3);
        assert_eq!(age_seconds(10, 20), 0);
    }

    #[cfg(unix)]
    #[test]
    fn a_delivered_sigterm_is_a_request_not_an_exit() {
        // The whole point: SIGTERM must not end this process. Installed here, raised here, and
        // the test keeps running to read the flag.
        let _guard = lock();
        install().expect("install the signal handlers");
        clear();
        nix::sys::signal::raise(nix::sys::signal::Signal::SIGTERM).expect("raise SIGTERM");
        assert!(requested(), "SIGTERM did not record a shutdown request");
        clear();
    }
}
