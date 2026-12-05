//! `scripts/save_backup.py`: rotating copies of `<user>/savedata` under
//! `<user>/savedata_backups/<YYYYMMDD-HHMMSS>[-n]`.
//!
//! `run.py` makes one before every start; the launcher lists and restores them. A restore first
//! backs up the saves it replaces, so it can always be undone.

use std::ffi::OsString;
use std::fs;
use std::io;
use std::path::{Path, PathBuf};

use serde_json::Value;
use time::{Date, Month, OffsetDateTime, PrimitiveDateTime, Time, UtcOffset};

use crate::error::{Error, Result};
use crate::io as files;
use crate::py;

pub const STEP: &str = "save-backup";

pub const KEEP: usize = 10;
pub const STAMP: &str = "%Y%m%d-%H%M%S";

pub fn backups_dir(user_dir: &Path) -> PathBuf {
    user_dir.join("savedata_backups")
}

/// `(stamp, sequence)` of `YYYYMMDD-HHMMSS[-n]`; any other name sorts by itself, before them.
fn backup_order(name: &str) -> (String, u64) {
    let bytes = name.as_bytes();
    let digits = |part: Option<&[u8]>| part.is_some_and(|p| p.iter().all(u8::is_ascii_digit));
    let stamp_ok =
        bytes.len() >= 15 && digits(bytes.get(..8)) && bytes[8] == b'-' && digits(bytes.get(9..15));
    if stamp_ok {
        let stamp = name[..15].to_string();
        match &bytes[15..] {
            [] => return (stamp, 1),
            [b'-', rest @ ..] if !rest.is_empty() && rest.iter().all(u8::is_ascii_digit) => {
                let sequence = std::str::from_utf8(rest)
                    .ok()
                    .and_then(|text| text.parse().ok())
                    .unwrap_or(u64::MAX);
                return (stamp, sequence);
            }
            _ => {}
        }
    }
    (name.to_string(), 0)
}

/// `save_backup.list_backups(user_dir)`: backup names, newest first.
pub fn list_backups(user_dir: &Path) -> Vec<String> {
    let root = backups_dir(user_dir);
    let Ok(entries) = fs::read_dir(&root) else {
        return Vec::new();
    };
    let mut names: Vec<String> = entries
        .flatten()
        .filter(|entry| entry.path().is_dir())
        .map(|entry| entry.file_name().to_string_lossy().into_owned())
        .collect();
    names.sort_by_key(|name| std::cmp::Reverse(backup_order(name)));
    names
}

fn prune(user_dir: &Path, keep: usize) {
    for name in list_backups(user_dir).into_iter().skip(keep) {
        files::remove_tree(&backups_dir(user_dir).join(name));
    }
}

/// The local wall clock, as Python's `datetime.now()` reads it.
fn local_now() -> OffsetDateTime {
    OffsetDateTime::now_local().unwrap_or_else(|_| OffsetDateTime::now_utc())
}

fn local_offset() -> UtcOffset {
    OffsetDateTime::now_local()
        .map(|now| now.offset())
        .unwrap_or(UtcOffset::UTC)
}

/// `YYYYMMDD-HHMMSS` of a local time (`datetime.strftime('%Y%m%d-%H%M%S')`).
fn format_stamp(now: OffsetDateTime) -> String {
    format!(
        "{:04}{:02}{:02}-{:02}{:02}{:02}",
        now.year(),
        u8::from(now.month()),
        now.day(),
        now.hour(),
        now.minute(),
        now.second()
    )
}

fn copy_saves(user_dir: &Path, now: Option<OffsetDateTime>) -> io::Result<Option<PathBuf>> {
    let savedata = user_dir.join("savedata");
    if !savedata.is_dir() || !files::has_file_recursive(&savedata) {
        return Ok(None);
    }
    let root = backups_dir(user_dir);
    fs::create_dir_all(&root)?;
    let base = format_stamp(now.unwrap_or_else(local_now));
    // Pruning may have removed the unsuffixed folder or left gaps. Keep the sequence increasing
    // so a fresh backup cannot sort behind older ones.
    let mut sequence = 1u64;
    for entry in fs::read_dir(&root)?.flatten() {
        let (stamp, found) = backup_order(&entry.file_name().to_string_lossy());
        if stamp == base {
            sequence = sequence.max(found.saturating_add(1));
        }
    }
    let target = if sequence == 1 {
        root.join(&base)
    } else {
        root.join(format!("{base}-{sequence}"))
    };
    files::copy_tree(&savedata, &target)?;
    Ok(Some(target))
}

/// `save_backup.backup(user_dir, now, keep)`.
pub fn backup(
    user_dir: &Path,
    now: Option<OffsetDateTime>,
    keep: usize,
) -> io::Result<Option<PathBuf>> {
    let made = copy_saves(user_dir, now)?;
    if made.is_some() {
        prune(user_dir, keep);
    }
    Ok(made)
}

/// `save_backup.restore(user_dir, name, now, keep)`.
pub fn restore(
    user_dir: &Path,
    name: &str,
    now: Option<OffsetDateTime>,
    keep: usize,
) -> Result<Option<PathBuf>> {
    if name.is_empty() || !list_backups(user_dir).iter().any(|backup| backup == name) {
        return Err(Error::message(format!(
            "No save backup named {}",
            py::repr_str(name)
        )));
    }
    let source = backups_dir(user_dir).join(name);
    let savedata = user_dir.join("savedata");
    // Pruning waits until the copy is done: the restored backup may be the oldest one.
    let safety = copy_saves(user_dir, now)?;
    let staging = user_dir.join("savedata.restoring");
    files::remove_tree(&staging);
    files::copy_tree(&source, &staging)?;
    files::remove_tree(&savedata);
    fs::rename(&staging, &savedata)?;
    prune(user_dir, keep);
    Ok(safety)
}

/// `YYYYMMDD-HHMMSS` in local time, for `--now` in tests and the real local clock.
pub fn parse_stamp(text: &str) -> Option<OffsetDateTime> {
    let bytes = text.as_bytes();
    if bytes.len() != 15
        || bytes[8] != b'-'
        || !bytes
            .iter()
            .enumerate()
            .all(|(index, byte)| index == 8 || byte.is_ascii_digit())
    {
        return None;
    }
    let year: i32 = text[0..4].parse().ok()?;
    let month = Month::try_from(text[4..6].parse::<u8>().ok()?).ok()?;
    let day: u8 = text[6..8].parse().ok()?;
    let hour: u8 = text[9..11].parse().ok()?;
    let minute: u8 = text[11..13].parse().ok()?;
    let second: u8 = text[13..15].parse().ok()?;
    let date = Date::from_calendar_date(year, month, day).ok()?;
    let time = Time::from_hms(hour, minute, second).ok()?;
    Some(PrimitiveDateTime::new(date, time).assume_offset(local_offset()))
}

fn parse_keep(value: Option<&OsString>) -> Result<usize> {
    match value {
        None => Ok(KEEP),
        Some(text) => text
            .to_string_lossy()
            .parse()
            .map_err(|_| Error::usage("--keep needs a number")),
    }
}

pub fn run(args: &[OsString]) -> Result<()> {
    let mut parts = args.iter();
    let Some(command) = parts.next().map(|arg| arg.to_string_lossy()) else {
        return Err(Error::usage("save-backup needs a command"));
    };
    let Some(user) = parts.next().map(PathBuf::from) else {
        return Err(Error::usage("save-backup needs a user folder"));
    };
    let mut now = None;
    let mut keep = None;
    let mut json = false;
    let mut name = None;
    while let Some(arg) = parts.next() {
        match arg.to_string_lossy().as_ref() {
            "--now" => {
                let Some(value) = parts.next() else {
                    return Err(Error::usage("--now needs YYYYMMDD-HHMMSS"));
                };
                now = Some(
                    parse_stamp(&value.to_string_lossy())
                        .ok_or_else(|| Error::usage("--now needs a time as YYYYMMDD-HHMMSS"))?,
                );
            }
            "--keep" => keep = Some(parse_keep(parts.next())?),
            "--json" => json = true,
            other if other.starts_with("--") => {
                return Err(Error::usage(format!("unrecognized argument {other}")));
            }
            other => {
                if name.is_some() {
                    return Err(Error::usage("only one backup name is used"));
                }
                name = Some(other.to_string());
            }
        }
    }
    let keep = keep.unwrap_or(KEEP);
    match command.as_ref() {
        "backup" => {
            let made = backup(&user, now, keep)?;
            print_path(made.as_deref(), json);
        }
        "list" => {
            let names = list_backups(&user);
            if json {
                let values: Vec<Value> = names.into_iter().map(Value::String).collect();
                println!("{}", py::json_indent2(&Value::Array(values)));
            } else {
                for name in names {
                    println!("{name}");
                }
            }
        }
        "restore" => {
            let Some(name) = name else {
                return Err(Error::usage("save-backup restore <user> <name>"));
            };
            let safety = restore(&user, &name, now, keep)?;
            print_path(safety.as_deref(), json);
        }
        other => return Err(Error::usage(format!("unknown command {other:?}"))),
    }
    Ok(())
}

fn print_path(path: Option<&Path>, json: bool) {
    if json {
        println!(
            "{}",
            py::json_indent2(&path.map_or(Value::Null, |path| Value::String(files::show(path))))
        );
    } else if let Some(path) = path {
        println!("{}", files::show(path));
    }
}

pub fn usage() -> &'static str {
    "save-backup {backup|list|restore} <user-dir> [name] [--now YYYYMMDD-HHMMSS] [--keep N] [--json]"
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    fn at(text: &str) -> OffsetDateTime {
        parse_stamp(text).unwrap()
    }

    fn user_with_saves(dir: &Path) {
        fs::create_dir_all(dir.join("savedata/sub")).unwrap();
        fs::write(dir.join("savedata/a.bin"), b"a").unwrap();
        fs::write(dir.join("savedata/sub/b.bin"), b"b").unwrap();
    }

    #[test]
    fn backup_rotates_and_prunes() {
        let dir = tempfile::tempdir().unwrap();
        let user = dir.path();
        user_with_saves(user);
        let first = backup(user, Some(at("20260102-030405")), 2)
            .unwrap()
            .unwrap();
        assert_eq!(first.file_name().unwrap(), "20260102-030405");
        let second = backup(user, Some(at("20260102-030405")), 2)
            .unwrap()
            .unwrap();
        assert_eq!(second.file_name().unwrap(), "20260102-030405-2");
        // A third with the same second keeps increasing rather than colliding.
        let third = backup(user, Some(at("20260102-030405")), 2)
            .unwrap()
            .unwrap();
        assert_eq!(third.file_name().unwrap(), "20260102-030405-3");
        let names = list_backups(user);
        assert_eq!(names.len(), 2, "keep = 2");
        assert_eq!(names[0], "20260102-030405-3");
    }

    #[test]
    fn no_saves_makes_no_backup() {
        let dir = tempfile::tempdir().unwrap();
        assert!(backup(dir.path(), Some(at("20260102-030405")), KEEP)
            .unwrap()
            .is_none());
        assert!(fs::create_dir_all(dir.path().join("savedata")).is_ok());
        assert!(backup(dir.path(), Some(at("20260102-030405")), KEEP)
            .unwrap()
            .is_none());
    }

    #[test]
    fn restore_replaces_saves_and_keeps_the_safety_copy() {
        let dir = tempfile::tempdir().unwrap();
        let user = dir.path();
        user_with_saves(user);
        let first = backup(user, Some(at("20260102-030405")), KEEP)
            .unwrap()
            .unwrap();
        fs::write(user.join("savedata/a.bin"), b"changed").unwrap();
        let safety = restore(
            user,
            first.file_name().unwrap().to_str().unwrap(),
            Some(at("20260102-040506")),
            KEEP,
        )
        .unwrap()
        .unwrap();
        assert_eq!(std::fs::read(user.join("savedata/a.bin")).unwrap(), b"a");
        assert_eq!(
            std::fs::read(safety.join("a.bin")).unwrap(),
            b"changed",
            "the replaced saves are backed up"
        );
        let error = restore(user, "missing", None, KEEP).unwrap_err();
        assert!(error.to_string().contains("No save backup named 'missing'"));
    }
}
