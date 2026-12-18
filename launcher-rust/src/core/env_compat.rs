//! The EXMBO_* names replaced SANCTUARY_*.
//!
//! One call at start-up applies the rename rules and prints a single deprecation note. The legacy
//! entries stay in the environment: a wrapper or plugin that still reads them keeps working. The
//! rules match `port-core/src/env.rs`, `scripts/env_compat.py`, `scripts/env_compat.sh` and
//! `src/env_compat.c` (see `docs/env-compat.md`):
//!
//! * an empty `EXMBO_*` value is unset, so a non-empty legacy value still applies;
//! * `LAN` is off when either spelling says `0`;
//! * `UPNP` is on unless the setting or either spelling says `0` (an unset pair has no opinion);
//! * a security path (secret folder, room code, mods/plugins folder) must come from one spelling
//!   only; two different non-empty values are refused.
use std::ffi::{OsStr, OsString};

/// Security paths: both spellings may not disagree.
pub const EXCLUSIVE: [&str; 5] = [
    "EXMBO_SECRET_DIR",
    "EXMBO_ROOM_CODE",
    "EXMBO_ROOM_CODES_FILE",
    "EXMBO_MODS_DIR",
    "EXMBO_PLUGINS_DIR",
];

fn present(value: Option<&OsStr>) -> Option<&OsStr> {
    value.filter(|value| !value.is_empty())
}

fn is_off(value: &OsStr) -> bool {
    value.to_str().is_some_and(|value| value.trim() == "0")
}

fn legacy_name(name: &str) -> Option<String> {
    name.strip_prefix("EXMBO_")
        .map(|suffix| format!("SANCTUARY_{suffix}"))
}

/// The effective value of one new name given both spellings. `Err` is a security-path conflict.
pub fn resolved(
    name: &str,
    new: Option<&OsStr>,
    old: Option<&OsStr>,
) -> Result<Option<OsString>, String> {
    let new = present(new);
    let old = present(old);
    let suffix = name.strip_prefix("EXMBO_").unwrap_or(name);
    if EXCLUSIVE.contains(&name) {
        return match (new, old) {
            (Some(new), Some(old)) if new != old => Err(format!(
                "{name} and {} are both set to different values; \
                 refusing to choose one. Unset one of them.",
                legacy_name(name).unwrap_or_default()
            )),
            (Some(new), _) => Ok(Some(new.to_os_string())),
            (None, Some(old)) => Ok(Some(old.to_os_string())),
            (None, None) => Ok(None),
        };
    }
    if suffix == "LAN" {
        if new.is_some_and(is_off) || old.is_some_and(is_off) {
            return Ok(Some(OsString::from("0")));
        }
        return Ok(new.or(old).map(OsStr::to_os_string));
    }
    if suffix == "UPNP" {
        if new.is_some_and(is_off) || old.is_some_and(is_off) {
            return Ok(Some(OsString::from("0")));
        }
        // Any non-zero spelling enables it; an unset pair leaves the caller's default (on).
        if new.or(old).is_some() {
            return Ok(Some(OsString::from("1")));
        }
        return Ok(None);
    }
    Ok(new.or(old).map(OsStr::to_os_string))
}

/// The host UPnP toggle: the saved setting decides, and either environment spelling set to `0`
/// always wins (the rename's restrictive rule). An unset pair leaves the setting in charge.
pub fn upnp_enabled(setting_on: bool, new: Option<&str>, old: Option<&str>) -> bool {
    let off = |value: Option<&str>| value.is_some_and(|value| value.trim() == "0");
    setting_on && !off(new) && !off(old)
}

/// Apply the rules to `vars` (a collected snapshot); returns the effective `(new, value)` pairs.
pub fn resolved_values<I>(vars: I) -> Result<Vec<(String, Option<OsString>)>, String>
where
    I: IntoIterator<Item = (OsString, OsString)>,
{
    let vars: Vec<(OsString, OsString)> = vars.into_iter().collect();
    let lookup = |name: &str| {
        vars.iter()
            .find(|(key, _)| key == OsStr::new(name))
            .map(|(_, value)| value.as_os_str())
    };
    let mut names: Vec<String> = vars
        .iter()
        .filter_map(|(key, _)| key.to_str()?.strip_prefix("SANCTUARY_"))
        .map(|suffix| format!("EXMBO_{suffix}"))
        .collect();
    names.extend(["EXMBO_LAN".to_string(), "EXMBO_UPNP".to_string()]);
    names.extend(vars.iter().filter_map(|(key, value)| {
        let key = key.to_str()?;
        (key.starts_with("EXMBO_") && value.is_empty()).then(|| key.to_string())
    }));
    names.sort();
    names.dedup();
    names
        .into_iter()
        .map(|name| {
            let old = legacy_name(&name);
            let value = resolved(&name, lookup(&name), old.as_deref().and_then(lookup))?;
            Ok((name, value))
        })
        .collect()
}

/// Apply the rules to this process's environment. A security-path conflict is fatal: the
/// launcher must not silently pick one of two secret or code folders.
pub fn apply() {
    let legacy: Vec<(OsString, OsString)> = std::env::vars_os()
        .filter(|(key, _)| {
            key.to_str()
                .is_some_and(|key| key.starts_with("SANCTUARY_"))
        })
        .collect();
    let noted = !legacy.is_empty();
    let values = match resolved_values(std::env::vars_os()) {
        Ok(values) => values,
        Err(error) => {
            eprintln!("error: {error}");
            std::process::exit(2);
        }
    };
    for (name, value) in values {
        match value {
            Some(value) => {
                if std::env::var_os(&name).as_deref() != Some(value.as_os_str()) {
                    std::env::set_var(&name, value);
                }
            }
            None => std::env::remove_var(&name),
        }
    }
    if noted {
        eprintln!(
            "Note: SANCTUARY_* environment variables are deprecated; use EXMBO_* \
             (old names still work)."
        );
    }
}

/// The same rules for an injected map (a test or embedder), keyed by the new names.
pub fn resolve_map(env: &mut indexmap::IndexMap<String, String>) -> Result<(), String> {
    let mut names: Vec<String> = env
        .keys()
        .filter_map(|key| key.strip_prefix("SANCTUARY_"))
        .map(|suffix| format!("EXMBO_{suffix}"))
        .collect();
    names.extend(["EXMBO_LAN".to_string(), "EXMBO_UPNP".to_string()]);
    names.extend(env.iter().filter_map(|(key, value)| {
        (key.starts_with("EXMBO_") && value.is_empty()).then(|| key.clone())
    }));
    names.sort();
    names.dedup();
    for name in names {
        let old = legacy_name(&name);
        let value = resolved(
            &name,
            env.get(&name).map(String::as_str).map(OsStr::new),
            old.as_deref()
                .and_then(|old| env.get(old))
                .map(String::as_str)
                .map(OsStr::new),
        )?;
        match value {
            Some(value) => {
                env.insert(name, value.to_string_lossy().into_owned());
            }
            None => {
                env.shift_remove(&name);
            }
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_legacy_value_applies_when_the_new_one_is_unset_or_empty() {
        assert_eq!(
            resolved("EXMBO_GAME_DIR", None, Some(OsStr::new("/games"))).unwrap(),
            Some(OsString::from("/games"))
        );
        assert_eq!(
            resolved(
                "EXMBO_GAME_DIR",
                Some(OsStr::new("")),
                Some(OsStr::new("/games"))
            )
            .unwrap(),
            Some(OsString::from("/games"))
        );
        assert_eq!(
            resolved(
                "EXMBO_GAME_DIR",
                Some(OsStr::new("/new")),
                Some(OsStr::new("/games"))
            )
            .unwrap(),
            Some(OsString::from("/new"))
        );
    }

    #[test]
    fn lan_and_upnp_keep_the_restrictive_value() {
        assert_eq!(
            resolved("EXMBO_LAN", Some(OsStr::new("1")), Some(OsStr::new("0"))).unwrap(),
            Some(OsString::from("0"))
        );
        assert_eq!(
            resolved("EXMBO_LAN", Some(OsStr::new("0")), Some(OsStr::new("1"))).unwrap(),
            Some(OsString::from("0"))
        );
        assert_eq!(
            resolved("EXMBO_UPNP", Some(OsStr::new("1")), Some(OsStr::new("0"))).unwrap(),
            Some(OsString::from("0"))
        );
        assert_eq!(
            resolved("EXMBO_UPNP", None, Some(OsStr::new("1"))).unwrap(),
            Some(OsString::from("1"))
        );
        assert_eq!(resolved("EXMBO_UPNP", None, None).unwrap(), None);
        // Any non-zero value counts as on; only `0` turns it off.
        assert_eq!(
            resolved("EXMBO_UPNP", Some(OsStr::new("true")), None).unwrap(),
            Some(OsString::from("1"))
        );
        assert_eq!(
            resolved("EXMBO_UPNP", None, Some(OsStr::new("maybe"))).unwrap(),
            Some(OsString::from("1"))
        );
        assert_eq!(
            resolved("EXMBO_UPNP", Some(OsStr::new("1")), Some(OsStr::new("0"))).unwrap(),
            Some(OsString::from("0"))
        );
    }

    #[test]
    fn the_upnp_toggle_loses_to_an_explicit_zero() {
        assert!(upnp_enabled(true, None, None));
        assert!(upnp_enabled(true, Some("1"), None));
        assert!(upnp_enabled(true, None, Some("maybe")));
        assert!(!upnp_enabled(false, None, None));
        assert!(!upnp_enabled(true, Some("0"), None));
        assert!(!upnp_enabled(true, None, Some("0")));
        assert!(!upnp_enabled(true, Some("1"), Some("0")));
    }

    #[test]
    fn two_different_security_paths_are_refused() {
        let error = resolved(
            "EXMBO_SECRET_DIR",
            Some(OsStr::new("s3cr3t-new")),
            Some(OsStr::new("s3cr3t-old")),
        )
        .unwrap_err();
        let legacy = legacy_name("EXMBO_SECRET_DIR").unwrap();
        assert!(error.contains("EXMBO_SECRET_DIR") && error.contains(&legacy));
        assert!(!error.contains("s3cr3t"), "{error}");
        assert_eq!(
            resolved(
                "EXMBO_SECRET_DIR",
                Some(OsStr::new("s3cr3t-new")),
                Some(OsStr::new("s3cr3t-new"))
            )
            .unwrap(),
            Some(OsString::from("s3cr3t-new"))
        );
    }

    #[test]
    fn an_injected_map_gets_the_same_rules() {
        let mut env = indexmap::IndexMap::from([
            ("SANCTUARY_GAME_DIR".to_string(), "/games".to_string()),
            ("SANCTUARY_LAN".to_string(), "0".to_string()),
            ("EXMBO_LAN".to_string(), "1".to_string()),
            ("EXMBO_EMPTY".to_string(), String::new()),
        ]);
        resolve_map(&mut env).unwrap();
        assert_eq!(env["EXMBO_GAME_DIR"], "/games");
        assert_eq!(env["EXMBO_LAN"], "0");
        assert!(!env.contains_key("EXMBO_EMPTY"));
    }
}
