//! Every environment variable name the ported steps read or write, in one place.
//!
//! The internal rename (`SANCTUARY_*` → `EXMBO_*`) lives here: the constants are the new names,
//! and [`get`]/[`get_os`]/[`is_set`] apply the same precedence rules as every other layer
//! (see `docs/env-compat.md`):
//!
//! * an empty `EXMBO_*` value is unset, so a non-empty legacy value still applies;
//! * `LAN` is off when either spelling says `0`;
//! * `UPNP` is on unless the setting or either spelling says `0` (an unset pair has no opinion);
//! * a security path (secret folder, room code, mods/plugins folder) must come from one
//!   spelling only. [`get_exclusive`] refuses two different non-empty values.

use std::ffi::OsString;

/// Layout/env contract shared with `run.py` and the launcher.
pub const CONFIG: &str = "EXMBO_CONFIG";
pub const GAME_DIR: &str = "EXMBO_GAME_DIR";
pub const PATCH_DIR: &str = "EXMBO_PATCH_DIR";
pub const APP0_LOWER: &str = "EXMBO_APP0_LOWER";
pub const DATA_DIR: &str = "EXMBO_DATA_DIR";
pub const USER_DIR: &str = "EXMBO_USER_DIR";
pub const MODS_DIR: &str = "EXMBO_MODS_DIR";
pub const MODS_CONFIG: &str = "EXMBO_MODS_CONFIG";
pub const SECRET_DIR: &str = "EXMBO_SECRET_DIR";
pub const PLUGINS_DIR: &str = "EXMBO_PLUGINS_DIR";
pub const ROOM_CODE: &str = "EXMBO_ROOM_CODE";
pub const ROOM_CODES_FILE: &str = "EXMBO_ROOM_CODES_FILE";

/// `patches.py`: the launcher's selection is the whole selection (`EXMBO_PATCHES_ONLY=1`).
pub const PATCHES_ONLY: &str = "EXMBO_PATCHES_ONLY";

/// Graphics options (`graphics_options.py`).
pub const DEFERRED_READBACK: &str = "EXMBO_DEFERRED_READBACK";
pub const STALE_READBACK: &str = "EXMBO_STALE_READBACK";
pub const ASYNC_SHADERS: &str = "EXMBO_ASYNC_SHADERS";

/// The game profile's defaults (`game_profiles.py`).
pub const VSYNC: &str = "EXMBO_VSYNC";
pub const SUBMITDONE_IDLE: &str = "EXMBO_SUBMITDONE_IDLE";
pub const MOUSE_FREE: &str = "EXMBO_MOUSE_FREE";
pub const ALLOWED_RESOLUTIONS: &str = "EXMBO_ALLOWED_RESOLUTIONS";

/// Guest memory (`guest_memory.py`, `run.py`).
pub const DMEM_MB: &str = "EXMBO_DMEM_MB";
pub const STREAM_MEMORY: &str = "EXMBO_STREAM_MEMORY";

/// Discord Rich Presence (`discord_presence.py`): the application id and the off switch.
pub const DISCORD_ID: &str = "EXMBO_DISCORD_ID";
pub const DISCORD: &str = "EXMBO_DISCORD";

/// Safety switches: the restrictive value wins whichever spelling is set.
pub const LAN: &str = "EXMBO_LAN";
pub const UPNP: &str = "EXMBO_UPNP";

/// The runner switch. `EXMBO_PYTHON_RUNNER=1` forces `run.py`'s Python implementations even
/// when the Rust runner is installed; `EXMBO_PORT_RUNNER` points at a development binary.
pub const PYTHON_RUNNER: &str = "EXMBO_PYTHON_RUNNER";
pub const PORT_RUNNER: &str = "EXMBO_PORT_RUNNER";

/// The pre-rename spelling of an `EXMBO_*` name; `None` for a variable this port does not own.
pub fn legacy_name(name: &str) -> Option<String> {
    name.strip_prefix("EXMBO_")
        .map(|suffix| format!("SANCTUARY_{suffix}"))
}

/// The variable's suffix, e.g. `LAN` for `EXMBO_LAN`.
fn suffix(name: &str) -> Option<&str> {
    name.strip_prefix("EXMBO_")
}

fn present(value: Option<String>) -> Option<String> {
    value.filter(|value| !value.is_empty())
}

fn is_off(value: &str) -> bool {
    value.trim() == "0"
}

/// The restrictive LAN value: `0` when either spelling says 0, else the new value, then legacy.
fn resolve_lan(new: Option<&str>, old: Option<&str>) -> Option<String> {
    let new = new.filter(|value| !value.is_empty());
    let old = old.filter(|value| !value.is_empty());
    if new.is_some_and(is_off) || old.is_some_and(is_off) {
        return Some("0".to_string());
    }
    new.or(old).map(ToOwned::to_owned)
}

/// UPnP is on unless either spelling says 0; an unset pair has no opinion (the caller's default,
/// normally on, applies).
fn resolve_upnp(new: Option<&str>, old: Option<&str>) -> Option<String> {
    let new = new.filter(|value| !value.is_empty());
    let old = old.filter(|value| !value.is_empty());
    if new.is_some_and(is_off) || old.is_some_and(is_off) {
        return Some("0".to_string());
    }
    new.or(old).map(|_| "1".to_string())
}

/// The one environment read: an unset variable is `None`; an empty value is unset (so a
/// non-empty legacy value applies). The safety switches apply their restrictive rule here.
pub fn get(name: &str) -> Option<String> {
    let old = legacy_name(name).and_then(|old| std::env::var(old).ok());
    match suffix(name) {
        Some("LAN") => resolve_lan(std::env::var(name).ok().as_deref(), old.as_deref()),
        Some("UPNP") => resolve_upnp(
            std::env::var(name).ok().as_deref(),
            old.as_deref(),
        ),
        _ => present(std::env::var(name).ok()).or_else(|| present(old)),
    }
}

pub fn get_os(name: &str) -> Option<OsString> {
    std::env::var_os(name)
        .filter(|value| !value.is_empty())
        .or_else(|| legacy_name(name).and_then(|old| std::env::var_os(old)))
}

pub fn is_set(name: &str) -> bool {
    get_os(name).is_some()
}

/// The value, or `default` when unset.
pub fn get_or(name: &str, default: &str) -> String {
    get(name).unwrap_or_else(|| default.to_string())
}

/// A security path: the two spellings may not disagree. An empty value is unset; a same-value
/// pair is accepted; two different non-empty values are refused instead of silently picking one.
pub fn get_exclusive(name: &str) -> Result<Option<String>, String> {
    let new = present(std::env::var(name).ok());
    let old = legacy_name(name).and_then(|old| present(std::env::var(old).ok()));
    match (new, old) {
        (Some(new), Some(old)) if new != old => Err(format!(
            "{name} and {} are both set to different values; \
             refusing to choose one. Unset one of them.",
            legacy_name(name).unwrap_or_default()
        )),
        (Some(new), _) => Ok(Some(new)),
        (None, Some(old)) => Ok(Some(old)),
        (None, None) => Ok(None),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_legacy_name_is_the_new_one_with_the_old_prefix() {
        assert_eq!(
            legacy_name("EXMBO_GAME_DIR").as_deref(),
            Some("SANCTUARY_GAME_DIR")
        );
        assert_eq!(legacy_name("PATH"), None);
    }

    #[test]
    fn a_legacy_value_is_read_only_when_the_new_name_is_unset() {
        // Unique to this test: the crate's other tests may touch the same process environment.
        let new = "EXMBO_TEST_LEGACY_6f2c";
        let old = "SANCTUARY_TEST_LEGACY_6f2c";
        std::env::remove_var(new);
        std::env::remove_var(old);
        std::env::set_var(old, "old");
        assert_eq!(get(new).as_deref(), Some("old"));
        assert_eq!(get_os(new).as_deref(), Some(std::ffi::OsStr::new("old")));
        assert!(is_set(new));
        // An empty new value is unset, so the legacy value still applies.
        std::env::set_var(new, "");
        assert_eq!(get(new).as_deref(), Some("old"));
        std::env::set_var(new, "new");
        assert_eq!(get(new).as_deref(), Some("new"));
        std::env::remove_var(new);
        std::env::remove_var(old);
    }

    #[test]
    fn an_empty_value_is_unset_for_is_set_and_get_os() {
        let new = "EXMBO_TEST_EMPTY_9d71";
        std::env::set_var(new, "");
        assert!(!is_set(new));
        assert_eq!(get_os(new), None);
        std::env::remove_var(new);
    }

    #[test]
    fn lan_is_off_when_either_spelling_says_zero() {
        assert_eq!(resolve_lan(Some("1"), Some("0")).as_deref(), Some("0"));
        assert_eq!(resolve_lan(Some("0"), Some("1")).as_deref(), Some("0"));
        assert_eq!(resolve_lan(Some(""), Some("0")).as_deref(), Some("0"));
        assert_eq!(resolve_lan(None, Some("0")).as_deref(), Some("0"));
        assert_eq!(resolve_lan(Some("1"), None).as_deref(), Some("1"));
        assert_eq!(resolve_lan(Some(""), Some("1")).as_deref(), Some("1"));
        assert_eq!(resolve_lan(None, None), None);
    }

    #[test]
    fn upnp_is_on_unless_a_name_says_zero() {
        assert_eq!(resolve_upnp(Some("1"), None).as_deref(), Some("1"));
        assert_eq!(resolve_upnp(None, Some("1")).as_deref(), Some("1"));
        assert_eq!(resolve_upnp(Some("true"), None).as_deref(), Some("1"));
        assert_eq!(resolve_upnp(Some("maybe"), Some("")).as_deref(), Some("1"));
        assert_eq!(resolve_upnp(Some("1"), Some("0")).as_deref(), Some("0"));
        assert_eq!(resolve_upnp(Some("0"), Some("1")).as_deref(), Some("0"));
        assert_eq!(resolve_upnp(None, None), None);
    }

    #[test]
    fn exclusive_paths_refuse_two_different_values() {
        let new = "EXMBO_TEST_EXCLUSIVE_a1b2";
        let old = "SANCTUARY_TEST_EXCLUSIVE_a1b2";
        std::env::remove_var(new);
        std::env::remove_var(old);
        std::env::set_var(new, "s3cr3t-new");
        std::env::set_var(old, "s3cr3t-old");
        let error = get_exclusive(new).unwrap_err();
        assert!(error.contains("EXMBO_TEST_EXCLUSIVE_a1b2"));
        assert!(error.contains("SANCTUARY_TEST_EXCLUSIVE_a1b2"));
        assert!(!error.contains("s3cr3t"), "{error}");
        std::env::set_var(old, "s3cr3t-new");
        assert_eq!(get_exclusive(new).unwrap().as_deref(), Some("s3cr3t-new"));
        std::env::set_var(new, "");
        assert_eq!(get_exclusive(new).unwrap().as_deref(), Some("s3cr3t-new"));
        std::env::remove_var(old);
        assert_eq!(get_exclusive(new).unwrap(), None);
        std::env::remove_var(new);
    }
}
