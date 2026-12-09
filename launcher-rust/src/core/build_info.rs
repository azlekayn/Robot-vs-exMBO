//! The release and source commit of this build, for the run log's header and the journal.
//!
//! The launcher's Cargo version is the crate's own version and lags the release that is being
//! packaged (it said 0.7.3 for an 0.8.0-rc10 package). The release is the tag the release build
//! passed as `EXMBO_RELEASE_TAG`, or a `version.txt` shipped beside the launcher; the commit is
//! `EXMBO_BUILD_COMMIT` at build time or the `Source commit:` line of the packaged
//! `BUILD-INFO.txt`. A source build with none of them keeps the Cargo version and no commit.

use std::path::Path;

use crate::core::release::ReleaseId;

/// The release and commit, as the log header shows them.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct BuildInfo {
    pub release: String,
    pub commit: Option<String>,
}

impl BuildInfo {
    /// `Robot vs exMBO 0.8.0-rc10 (commit 939b4d8)`, or without the commit in a source build.
    pub fn header(&self) -> String {
        match &self.commit {
            Some(commit) => format!(
                "Robot vs exMBO {} (commit {})",
                self.release,
                short_commit(commit)
            ),
            None => format!("Robot vs exMBO {}", self.release),
        }
    }

    /// The build the launcher is running. `port_dir` holds the packaged `version.txt` and
    /// `BUILD-INFO.txt`, when the launcher is installed in a package.
    pub fn current(port_dir: Option<&Path>) -> BuildInfo {
        let version = port_dir
            .and_then(|dir| read_text(&dir.join("version.txt")))
            .unwrap_or_default();
        let build_info = port_dir
            .and_then(|dir| read_text(&dir.join("BUILD-INFO.txt")))
            .unwrap_or_default();
        from_sources(
            option_env!("EXMBO_RELEASE_TAG"),
            option_env!("EXMBO_BUILD_COMMIT"),
            Some(&version),
            Some(&build_info),
        )
    }

    /// The release and commit of the running build, ignoring a packaged `BUILD-INFO.txt`.
    ///
    /// A new package extracted over an old install can leave the old file in place, so its
    /// `Source commit:` line is not evidence of this build. The log bundle regenerates the
    /// identity from these sources instead of copying the stale file.
    pub fn live(port_dir: Option<&Path>) -> BuildInfo {
        let version = port_dir
            .and_then(|dir| read_text(&dir.join("version.txt")))
            .unwrap_or_default();
        from_sources(
            option_env!("EXMBO_RELEASE_TAG"),
            option_env!("EXMBO_BUILD_COMMIT"),
            Some(&version),
            None,
        )
    }
}

fn read_text(path: &Path) -> Option<String> {
    std::fs::read_to_string(path).ok()
}

/// The precedence rules, with every source given, so they are testable without a build.
pub fn from_sources(
    tag: Option<&str>,
    build_commit: Option<&str>,
    version_file: Option<&str>,
    build_info: Option<&str>,
) -> BuildInfo {
    let release = tag
        .and_then(release_from_tag)
        .or_else(|| version_file.and_then(release_from_version_file))
        .unwrap_or_else(|| crate::VERSION.to_string());
    let commit = build_commit
        .map(str::trim)
        .filter(|commit| !commit.is_empty())
        .map(str::to_string)
        .or_else(|| build_info.and_then(commit_from_build_info));
    BuildInfo { release, commit }
}

/// A release tag (`v0.8.0-rc10`, `linux-v0.8.0`) without its system prefix.
pub fn release_from_tag(tag: &str) -> Option<String> {
    let id = ReleaseId::parse(tag.trim(), false)?;
    Some(id.plain())
}

/// The first line of `version.txt`, with an optional leading `v` removed. Only a
/// version-shaped value is accepted, so a stray line never becomes the release.
fn release_from_version_file(text: &str) -> Option<String> {
    let line = text.lines().map(str::trim).find(|line| !line.is_empty())?;
    let line = line.strip_prefix('v').unwrap_or(line);
    let version = line.split([' ', '\t']).next()?;
    let valid = version.starts_with(|c: char| c.is_ascii_digit())
        && version
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || matches!(c, '.' | '-' | '+'));
    valid.then(|| version.to_string())
}

/// `Source commit: <hash>` (the packaged Windows BUILD-INFO.txt) or `commit <hash>`.
pub fn commit_from_build_info(text: &str) -> Option<String> {
    for line in text.lines() {
        let Some(value) = line
            .trim()
            .strip_prefix("Source commit:")
            .or_else(|| line.trim().strip_prefix("commit "))
        else {
            continue;
        };
        let Some(commit) = value.split_whitespace().next() else {
            continue;
        };
        let dirty = commit.strip_suffix("-dirty").unwrap_or(commit);
        if (7..=64).contains(&dirty.len()) && dirty.chars().all(|c| c.is_ascii_hexdigit()) {
            return Some(commit.to_string());
        }
    }
    None
}

/// Seven characters for the header: enough to find the commit, short enough for one line.
pub fn short_commit(commit: &str) -> &str {
    &commit[..commit.len().min(7)]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_release_tag_wins_and_loses_its_system_prefix() {
        assert_eq!(release_from_tag("v0.8.0-rc10").as_deref(), Some("0.8.0-rc10"));
        assert_eq!(
            release_from_tag("windows-v0.8.0-rc10").as_deref(),
            Some("0.8.0-rc10")
        );
        assert_eq!(release_from_tag("not-a-version"), None);
    }

    #[test]
    fn the_version_file_is_the_packaged_fallback() {
        let info = from_sources(None, None, Some("\n  v0.8.0-rc10  \n"), None);
        assert_eq!(info.release, "0.8.0-rc10");
        assert_eq!(info.commit, None);
        // A line that is not a version is ignored and the Cargo version stays.
        let info = from_sources(None, None, Some("hello\n"), None);
        assert_eq!(info.release, crate::VERSION);
    }

    #[test]
    fn the_build_commit_is_read_from_build_info() {
        let text = "Robot vs exMBO for Windows\n\nSource commit: 939b4d895b34bcffd7c6e56e63905176a96b8804\n";
        assert_eq!(
            commit_from_build_info(text).as_deref(),
            Some("939b4d895b34bcffd7c6e56e63905176a96b8804")
        );
        assert_eq!(
            commit_from_build_info("Source commit: 939b4d8-dirty (online-lan)\n").as_deref(),
            Some("939b4d8-dirty")
        );
        assert_eq!(commit_from_build_info("no commit here\n"), None);
    }

    #[test]
    fn the_build_time_commit_wins_over_build_info() {
        let info = from_sources(
            Some("v0.8.0-rc10"),
            Some("abcdef1234567890"),
            Some("v0.7.3"),
            Some("Source commit: 1111111111111111"),
        );
        assert_eq!(info.release, "0.8.0-rc10");
        assert_eq!(info.commit.as_deref(), Some("abcdef1234567890"));
        assert_eq!(info.header(), "Robot vs exMBO 0.8.0-rc10 (commit abcdef1)");
    }

    #[test]
    fn the_packaged_files_are_read_from_the_port_folder() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(dir.path().join("version.txt"), "v0.8.0-rc10\n").unwrap();
        std::fs::write(
            dir.path().join("BUILD-INFO.txt"),
            "Robot vs exMBO for Windows\nSource commit: 939b4d895b34bcffd7c6e56e63905176a96b8804 (main)\n",
        )
        .unwrap();
        let info = BuildInfo::current(Some(dir.path()));
        assert_eq!(info.release, "0.8.0-rc10");
        assert_eq!(
            info.commit.as_deref(),
            Some("939b4d895b34bcffd7c6e56e63905176a96b8804")
        );
        assert_eq!(info.header(), "Robot vs exMBO 0.8.0-rc10 (commit 939b4d8)");
    }

    #[test]
    fn the_live_build_ignores_a_stale_packaged_build_info() {
        let dir = tempfile::tempdir().unwrap();
        std::fs::write(dir.path().join("version.txt"), "v0.8.0-rc10\n").unwrap();
        std::fs::write(
            dir.path().join("BUILD-INFO.txt"),
            "Robot vs exMBO for Windows - build information (rc9)\n\
             Source commit: a2947c9544708993178aa67ebce9a6438430a457\n",
        )
        .unwrap();
        let info = BuildInfo::live(Some(dir.path()));
        assert_eq!(info.release, "0.8.0-rc10");
        // Without EXMBO_BUILD_COMMIT at build time the stale packaged commit is not adopted.
        assert_eq!(
            info.commit,
            option_env!("EXMBO_BUILD_COMMIT").map(str::to_string)
        );
    }

    #[test]
    fn a_source_build_keeps_the_cargo_version_without_a_commit() {
        let info = from_sources(None, None, Some(""), Some(""));
        assert_eq!(info.release, crate::VERSION);
        assert_eq!(info.header(), format!("Robot vs exMBO {}", crate::VERSION));
    }
}
