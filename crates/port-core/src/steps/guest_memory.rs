//! `scripts/guest_memory.py`: the warning when the guest memory pool plus the probe's headroom
//! need more than the installed RAM. The pool is committed in full at start on Windows.

use std::ffi::OsString;

use serde_json::Value;

use crate::error::{Error, Result};
use crate::py;

pub const STEP: &str = "guest-memory";

/// `runtime_memory.c` pool_size_bytes default.
pub const DMEM_RETAIL_MB: i64 = 5056;
/// `runtime_memory.c` FLEX_SPAN.
pub const FLEX_SPAN_MB: i64 = 1024;
/// The texture fix and the 480p/720p patches ask for DMEM + 2048 MB; only resolutions above
/// 1080p are warned about.
pub const DMEM_DEFAULT_MB: i64 = DMEM_RETAIL_MB + 2048;
/// The probe's own memory besides the pool, by stream-buffer placement.
pub const HEADROOM_MB: &[(&str, i64)] = &[("device", 2048), ("cached", 4096), ("host", 4096)];

/// `guest_memory.pool_mb(dmem_mb)`: the section committed for `EXMBO_DMEM_MB`; an out-of-range
/// or non-numeric value is the retail size.
pub fn pool_mb(dmem_mb: Option<&str>) -> i64 {
    let mut mb = dmem_mb.and_then(py::int).unwrap_or(0);
    if !(DMEM_RETAIL_MB..=16384).contains(&mb) {
        mb = DMEM_RETAIL_MB;
    }
    mb + FLEX_SPAN_MB
}

/// `guest_memory.memory_warning(dmem_mb, physical_mb, stream_memory)`.
pub fn memory_warning(
    dmem_mb: Option<&str>,
    physical_mb: Option<u64>,
    stream_memory: &str,
) -> Option<String> {
    let pool = pool_mb(dmem_mb);
    let physical_mb = physical_mb?;
    if pool <= DMEM_DEFAULT_MB + FLEX_SPAN_MB {
        return None;
    }
    let headroom = HEADROOM_MB
        .iter()
        .find(|(name, _)| *name == stream_memory)
        .map(|(_, value)| *value)
        .unwrap_or_else(|| HEADROOM_MB[1].1);
    let needed = pool + headroom;
    if needed as u64 <= physical_mb {
        return None;
    }
    let advice = if stream_memory != "device" {
        "set Performance -> Stream buffer memory to GPU memory, "
    } else {
        ""
    };
    Some(format!(
        "Memory: the guest memory pool commits {pool} MiB and the game needs about {needed} MiB \
         in all, more than the {physical_mb} MiB of RAM. The game may close at start (error 1450): \
         {advice}make sure the Windows page file can grow, or choose a lower render resolution."
    ))
}

/// `guest_memory.physical_memory_mb()`: installed RAM through `GlobalMemoryStatusEx`, `None` off
/// Windows.
#[cfg(windows)]
pub fn physical_memory_mb() -> Option<u64> {
    use std::mem::size_of;

    use windows_sys::Win32::System::SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX};

    // SAFETY: the structure is zeroed and its length filled in as the API requires; the call only
    // writes into it.
    let mut status: MEMORYSTATUSEX = unsafe { std::mem::zeroed() };
    status.dwLength = size_of::<MEMORYSTATUSEX>() as u32;
    let ok = unsafe { GlobalMemoryStatusEx(&mut status) };
    (ok != 0).then_some(status.ullTotalPhys >> 20)
}

#[cfg(not(windows))]
pub fn physical_memory_mb() -> Option<u64> {
    None
}

pub fn run(args: &[OsString]) -> Result<()> {
    let mut parts = args.iter();
    let Some(command) = parts.next().map(|arg| arg.to_string_lossy()) else {
        return Err(Error::usage("guest-memory needs a command"));
    };
    let mut dmem = None;
    let mut physical = None;
    let mut stream = "cached".to_string();
    while let Some(arg) = parts.next() {
        let text = arg.to_string_lossy().into_owned();
        match text.as_str() {
            "--dmem-mb" => {
                let Some(value) = parts.next() else {
                    return Err(Error::usage("--dmem-mb needs a value"));
                };
                dmem = Some(value.to_string_lossy().into_owned());
            }
            "--physical-mb" => {
                let Some(value) = parts.next() else {
                    return Err(Error::usage("--physical-mb needs a value"));
                };
                physical = Some(
                    value
                        .to_string_lossy()
                        .parse::<u64>()
                        .map_err(|_| Error::usage("--physical-mb needs a number"))?,
                );
            }
            "--stream-memory" => {
                let Some(value) = parts.next() else {
                    return Err(Error::usage("--stream-memory needs a value"));
                };
                stream = value.to_string_lossy().into_owned();
            }
            other => return Err(Error::usage(format!("unrecognized argument {other}"))),
        }
    }
    match command.as_ref() {
        "pool-mb" => println!("{}", pool_mb(dmem.as_deref())),
        "physical-memory-mb" => println!(
            "{}",
            py::json_indent2(&physical_memory_mb().map_or(Value::Null, Value::from))
        ),
        "warning" => println!(
            "{}",
            py::json_indent2(
                &memory_warning(dmem.as_deref(), physical, &stream)
                    .map_or(Value::Null, Value::String)
            )
        ),
        other => return Err(Error::usage(format!("unknown command {other:?}"))),
    }
    Ok(())
}

pub fn usage() -> &'static str {
    "guest-memory {pool-mb|warning|physical-memory-mb} ..."
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    #[test]
    fn pool_defaults_and_range() {
        assert_eq!(pool_mb(None), 6080);
        assert_eq!(pool_mb(Some("")), 6080);
        assert_eq!(pool_mb(Some("junk")), 6080);
        assert_eq!(pool_mb(Some("4096")), 6080);
        assert_eq!(pool_mb(Some("6000")), 7024);
        assert_eq!(pool_mb(Some("20000")), 6080);
    }

    #[test]
    fn warns_only_above_1080p_and_below_ram() {
        assert_eq!(memory_warning(Some("4096"), Some(16384), "cached"), None);
        // 4K asks for 11 GiB of direct memory: 5056 + 1024, plus 4096 headroom.
        let warning = memory_warning(Some("12000"), Some(16384), "cached").unwrap();
        assert!(warning.contains("commits 13024 MiB"));
        assert!(warning.contains("about 17120 MiB"));
        assert!(warning.contains("Stream buffer memory"));
        assert_eq!(memory_warning(Some("12000"), Some(32768), "cached"), None);
        assert!(!memory_warning(Some("12000"), Some(14000), "device")
            .unwrap()
            .contains("Stream buffer memory"));
    }
}
