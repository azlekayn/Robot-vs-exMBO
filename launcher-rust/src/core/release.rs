//! Which release is which: the tag's identity, the list GitHub returns, the version floor and the newer rules.

use std::cmp::Ordering;

use serde_json::Value;

use crate::core::i18n::tr;
use crate::core::update::{UpdateError, RELEASES_PAGE};

/// SanctuaryPort: the first release whose launcher reads this project's tags (`v0.6.7`); older
/// ones never see a newer release, so they are not offered as a version to go back to.
pub const FIRST_RUST_VERSION: &str = "0.6.7";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Channel {
    Release,
    PreRelease,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ReleaseId {
    pub channel: Channel,
    pub version: String,
    pub build: Option<String>,
}

impl ReleaseId {
    /// `v<version>[-<build>]` (SanctuaryPort's tags) or `<system>-v<version>[-<build>]`; the
    /// channel is the API's `prerelease`. None for a tag without `v<digit>` at its start or after
    /// a `-`, or with text after the version that does not start with `-`.
    pub fn parse(tag: &str, prerelease: bool) -> Option<ReleaseId> {
        let digit_at = |at: usize| tag[at..].starts_with(|c: char| c.is_ascii_digit());
        let start = if tag.starts_with('v') && digit_at(1) {
            1
        } else {
            tag.match_indices("-v")
                .map(|(at, _)| at + 2)
                .find(|&at| digit_at(at))?
        };
        let rest = &tag[start..];
        let end = rest
            .find(|c: char| !(c.is_ascii_digit() || c == '.'))
            .unwrap_or(rest.len());
        let version = &rest[..end];
        let build = match &rest[end..] {
            "" => None,
            tail => Some(
                tail.strip_prefix('-')
                    .filter(|b| !b.is_empty())?
                    .to_string(),
            ),
        };
        Some(ReleaseId {
            channel: if prerelease {
                Channel::PreRelease
            } else {
                Channel::Release
            },
            version: version.to_string(),
            build,
        })
    }

    /// "Release · 2.6.0", "Pre-release · 2.6.0 · issue209-test1" (channel names through `tr`).
    pub fn label(&self, lang: &str) -> String {
        let channel = match self.channel {
            Channel::Release => tr(lang, "Release"),
            Channel::PreRelease => tr(lang, "Pre-release"),
        };
        format!("{channel} · {}", self.short())
    }

    /// The label without the channel: "2.6.0", "2.6.0 · issue209-test1".
    pub fn short(&self) -> String {
        match &self.build {
            Some(build) => format!("{} · {build}", self.version),
            None => self.version.clone(),
        }
    }

    /// Whether `other` is the same package: same version and build, whatever the channel. The
    /// channel compiled into the binary is frozen when it is built, while the list's follows the
    /// API's `prerelease`, which changes when a release is promoted or demoted.
    pub fn same_build(&self, other: &ReleaseId) -> bool {
        self.version == other.version && self.build == other.build
    }

    /// The identity of `tag`; None, empty or invalid is `fallback()`.
    pub fn from_tag(tag: Option<&str>) -> ReleaseId {
        match tag.and_then(|t| ReleaseId::parse(t, false)) {
            Some(mut id) => {
                if id.build.is_some() {
                    id.channel = Channel::PreRelease;
                }
                id
            }
            None => ReleaseId::fallback(),
        }
    }

    /// The release this binary is: the tag it was built with, else `fallback()`.
    pub fn this() -> ReleaseId {
        Self::from_tag(option_env!("EXMBO_RELEASE_TAG"))
    }

    /// `2.8.0`, `2.8.0-beta2`: the tag without its system prefix.
    pub fn plain(&self) -> String {
        match &self.build {
            Some(build) => format!("{}-{build}", self.version),
            None => self.version.clone(),
        }
    }

    /// The signed channel word used in the trusted comment.
    pub fn channel_name(&self) -> &'static str {
        match self.channel {
            Channel::Release => "stable",
            Channel::PreRelease => "beta",
        }
    }

    /// Semver-style precedence between two full release identities (numeric version, then the
    /// build as a prerelease). None when either numeric version is empty or malformed.
    ///
    /// `2.9.0-beta1 < 2.9.0-beta2 < 2.9.0`; a stable outranks every prerelease of the same
    /// numeric version. Both `newer()` and signature verification use this comparison.
    pub fn compare_precedence(&self, other: &ReleaseId) -> Option<Ordering> {
        let left = semver_parts(&self.version)?;
        let right = semver_parts(&other.version)?;
        for index in 0..left.len().max(right.len()) {
            let ordering = left
                .get(index)
                .copied()
                .unwrap_or(0)
                .cmp(&right.get(index).copied().unwrap_or(0));
            if ordering != Ordering::Equal {
                return Some(ordering);
            }
        }
        match (&self.build, &other.build) {
            (None, None) => Some(Ordering::Equal),
            (None, Some(_)) => Some(Ordering::Greater),
            (Some(_), None) => Some(Ordering::Less),
            (Some(left), Some(right)) => Some(compare_builds(left, right)),
        }
    }

    /// The series and number of a build: `issue1-test2` is `("issue1-test", 2)`,
    /// `hotfix` is `("hotfix", 0)`. None for a stable.
    pub fn series(&self) -> Option<(&str, u64)> {
        let build = self.build.as_deref()?;
        let name = build.trim_end_matches(|c: char| c.is_ascii_digit());
        let digits = &build[name.len()..];
        let number = if digits.is_empty() {
            0
        } else {
            digits.parse().unwrap_or(u64::MAX)
        };
        Some((name, number))
    }

    /// `Release · VERSION`, no build.
    pub fn fallback() -> ReleaseId {
        ReleaseId {
            channel: Channel::Release,
            version: crate::VERSION.to_string(),
            build: None,
        }
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Release {
    pub id: ReleaseId,
    pub published: String,
    pub url: String,
    pub page: String,
}

/// The first asset of `assets` whose name satisfies `wanted`: its download URL.
fn asset_url(assets: &[Value], wanted: impl Fn(&str) -> bool) -> Option<String> {
    assets.iter().find_map(|asset| {
        let name = asset.get("name")?.as_str()?;
        if !wanted(name) {
            return None;
        }
        Some(asset.get("browser_download_url")?.as_str()?.to_string())
    })
}

fn parse_entry(entry: &Value, windows: bool) -> Option<Release> {
    if entry.get("draft").and_then(Value::as_bool) == Some(true) {
        return None;
    }
    let prerelease = entry
        .get("prerelease")
        .and_then(Value::as_bool)
        .unwrap_or(false);
    let id = ReleaseId::parse(entry.get("tag_name")?.as_str()?, prerelease)?;
    if semver_parts(&id.version).is_none()
        || version_tuple(&id.version) < version_tuple(FIRST_RUST_VERSION)
    {
        return None;
    }
    let published = entry.get("published_at")?.as_str()?.to_string();
    let assets = entry.get("assets")?.as_array()?;
    let suffix = if windows { ".zip" } else { ".appimage" };
    let url = asset_url(assets, |name| name.to_lowercase().ends_with(suffix))?;
    // A feed controls both fields: never list an asset or page the updater's URL policy would
    // refuse (plain HTTP, another host, a custom scheme) and never open an unvetted page.
    if !crate::core::update::trusted_update_url(&url) {
        return None;
    }
    let page = entry
        .get("html_url")
        .and_then(Value::as_str)
        .filter(|page| crate::core::update::trusted_update_url(page))
        .unwrap_or(RELEASES_PAGE)
        .to_string();
    Some(Release {
        id,
        published,
        url,
        page,
    })
}

/// The releases of this system, newest first. Err(UpdateError::Json) when `json` is not an array.
pub fn parse_releases(json: &Value, windows: bool) -> Result<Vec<Release>, UpdateError> {
    let entries = json
        .as_array()
        .ok_or_else(|| UpdateError::Json("the release list is not a JSON array".into()))?;
    let mut releases: Vec<Release> = entries
        .iter()
        .filter_map(|entry| parse_entry(entry, windows))
        .collect();
    releases.sort_by(|a, b| b.published.cmp(&a.published));
    Ok(releases)
}

/// The three newest stables, in list order.
pub fn stables(releases: &[Release]) -> Vec<&Release> {
    releases
        .iter()
        .filter(|r| r.id.channel == Channel::Release)
        .take(3)
        .collect()
}

/// Every pre-release, in list order.
pub fn prereleases(releases: &[Release]) -> Vec<&Release> {
    releases
        .iter()
        .filter(|r| r.id.channel == Channel::PreRelease)
        .collect()
}

/// The first stable above the installed identity.
pub fn newer_stable<'a>(releases: &'a [Release], installed: &ReleaseId) -> Option<&'a Release> {
    releases.iter().find(|r| {
        r.id.channel == Channel::Release
            && r.id.compare_precedence(installed) == Some(Ordering::Greater)
    })
}

/// The stable above the installed one; else a build of the installed series above it. Both
/// branches use [`ReleaseId::compare_precedence`], so the offered release is the one signature
/// verification will accept.
pub fn newer<'a>(releases: &'a [Release], installed: &ReleaseId) -> Option<&'a Release> {
    if let Some(stable) = newer_stable(releases, installed) {
        return Some(stable);
    }
    let (series, _) = installed.series()?;
    releases.iter().find(|r| {
        r.id.series().is_some_and(|(s, _)| s == series)
            && r.id.compare_precedence(installed) == Some(Ordering::Greater)
    })
}

/// Numeric components of a release version (`2.9.0` is `[2, 9, 0]`). None for empty or
/// malformed text, so callers cannot compare an empty tuple and fail open.
fn semver_parts(text: &str) -> Option<Vec<u64>> {
    if text.is_empty() {
        return None;
    }
    text.split('.')
        .map(|part| {
            if part.is_empty() || !part.bytes().all(|b| b.is_ascii_digit()) {
                None
            } else {
                part.parse().ok()
            }
        })
        .collect()
}

/// Split a build into identifiers. Hyphens are separators too: tags use
/// `issue1-test2` and `apple-silicon-test3` as build names.
fn build_parts(build: &str) -> Vec<&str> {
    build
        .split(['.', '-', '_'])
        .filter(|part| !part.is_empty())
        .collect()
}

fn split_build_identifier(text: &str) -> (&str, Option<u64>) {
    let end = text.trim_end_matches(|c: char| c.is_ascii_digit()).len();
    let number = &text[end..];
    (
        &text[..end],
        (!number.is_empty()).then(|| number.parse().unwrap_or(u64::MAX)),
    )
}

fn compare_build_identifier(left: &str, right: &str) -> Ordering {
    let (left_text, left_number) = split_build_identifier(left);
    let (right_text, right_number) = split_build_identifier(right);
    match (left_text.is_empty(), right_text.is_empty()) {
        // Semver: numeric identifiers sort before alphanumeric ones.
        (true, false) => Ordering::Less,
        (false, true) => Ordering::Greater,
        _ => left_text
            .cmp(right_text)
            .then_with(|| match (left_number, right_number) {
                (None, None) => Ordering::Equal,
                (None, Some(_)) => Ordering::Less,
                (Some(_), None) => Ordering::Greater,
                (Some(left), Some(right)) => left.cmp(&right),
            }),
    }
}

fn compare_builds(left: &str, right: &str) -> Ordering {
    let left = build_parts(left);
    let right = build_parts(right);
    for (left, right) in left.iter().zip(&right) {
        let ordering = compare_build_identifier(left, right);
        if ordering != Ordering::Equal {
            return ordering;
        }
    }
    left.len().cmp(&right.len())
}

/// Every run of digits in `text`, as numbers.
pub fn version_tuple(text: &str) -> Vec<u64> {
    digit_runs(text)
        .into_iter()
        .map(|run| run.parse().unwrap_or(u64::MAX))
        .collect()
}

pub(crate) fn digit_runs(text: &str) -> Vec<&str> {
    text.split(|c: char| !c.is_ascii_digit())
        .filter(|run| !run.is_empty())
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::{json, Value};

    fn asset(name: &str) -> Value {
        json!({"name": name, "browser_download_url": format!("https://github.com/project/{name}")})
    }
    fn entry(tag: &str, prerelease: bool, published: &str, assets: &[&str]) -> Value {
        json!({"tag_name": tag, "prerelease": prerelease, "draft": false, "published_at": published,
               "html_url": format!("https://github.com/project/{tag}"),
               "assets": assets.iter().map(|a| asset(a)).collect::<Vec<_>>()})
    }
    const WIN: [&str; 1] = ["spartanport-windows.zip"];

    fn id(channel: Channel, version: &str, build: Option<&str>) -> ReleaseId {
        ReleaseId {
            channel,
            version: version.into(),
            build: build.map(String::from),
        }
    }

    fn rel(tag: &str, prerelease: bool, published: &str) -> Release {
        Release {
            id: ReleaseId::parse(tag, prerelease).unwrap(),
            published: published.into(),
            url: String::new(),
            page: String::new(),
        }
    }

    #[test]
    fn a_stable_tag_has_no_build() {
        assert_eq!(
            ReleaseId::parse("windows-v2.7.0", false),
            Some(id(Channel::Release, "2.7.0", None))
        );
    }

    #[test]
    fn a_test_build_tag_keeps_its_build() {
        assert_eq!(
            ReleaseId::parse("windows-v2.6.0-issue209-test1", true),
            Some(id(Channel::PreRelease, "2.6.0", Some("issue209-test1")))
        );
    }

    #[test]
    fn a_linux_tag_and_an_old_tag_parse() {
        assert_eq!(
            ReleaseId::parse("linux-v2.2.1-test1", true),
            Some(id(Channel::PreRelease, "2.2.1", Some("test1")))
        );
        assert_eq!(
            ReleaseId::parse("windows-v2.1.7-teste3", true),
            Some(id(Channel::PreRelease, "2.1.7", Some("teste3")))
        );
        assert_eq!(
            ReleaseId::parse("windows-v2.1", false),
            Some(id(Channel::Release, "2.1", None))
        );
    }

    #[test]
    fn exmbo_tags_parse() {
        assert_eq!(
            ReleaseId::parse("v0.6.7", false),
            Some(id(Channel::Release, "0.6.7", None))
        );
        assert_eq!(
            ReleaseId::parse("v0.7.0-test1", true),
            Some(id(Channel::PreRelease, "0.7.0", Some("test1")))
        );
    }

    #[test]
    fn the_published_list_shape_is_read() {
        // The assets of a release (v0.6.6, with the checksums added in 0.6.7).
        let assets = [
            "Robot-vs-exMBO-linux-x86_64.AppImage",
            "Robot-vs-exMBO-linux-x86_64.AppImage.sha256",
            "Robot-vs-exMBO-windows.zip",
            "Robot-vs-exMBO-windows.zip.sha256",
        ];
        let body = json!([
            entry("v0.6.8", false, "2026-11-20T00:00:00Z", &assets),
            entry("v0.6.6", false, "2026-11-17T00:00:00Z", &assets),
        ]);
        let windows = parse_releases(&body, true).unwrap();
        assert_eq!(windows.len(), 1, "0.6.6 is below the floor");
        assert_eq!(
            windows[0].url,
            "https://github.com/project/Robot-vs-exMBO-windows.zip"
        );
        let linux = parse_releases(&body, false).unwrap();
        assert_eq!(
            linux[0].url,
            "https://github.com/project/Robot-vs-exMBO-linux-x86_64.AppImage"
        );
        let installed = ReleaseId::parse("v0.6.7", false).unwrap();
        assert_eq!(newer(&linux, &installed).unwrap().id.version, "0.6.8");
    }

    #[test]
    fn the_renamed_appimage_is_still_found() {
        // rc13 names it Robot-vs-exMBO-x86_64.AppImage (no "-linux-"); the rule is the suffix, so
        // an installed old name updates to it.
        let body = json!([entry(
            "v0.8.0-rc13",
            true,
            "2026-12-14T00:00:00Z",
            &[
                "Robot-vs-exMBO-x86_64.AppImage",
                "Robot-vs-exMBO-x86_64.AppImage.sha256",
            ]
        )]);
        let list = parse_releases(&body, false).unwrap();
        assert_eq!(
            list[0].url,
            "https://github.com/project/Robot-vs-exMBO-x86_64.AppImage"
        );
    }

    #[test]
    fn a_stable_under_a_build_tag_follows_the_api() {
        let parsed = ReleaseId::parse("windows-v2.6.0-hotfix1", false).unwrap();
        assert_eq!(parsed.channel, Channel::Release);
        assert_eq!(parsed.build.as_deref(), Some("hotfix1"));
        assert_eq!(parsed.label("en"), "Release · 2.6.0 · hotfix1");
    }

    #[test]
    fn bad_tags_are_none() {
        for tag in [
            "2.7.0",
            "va2.7.0",
            "windows-2.7.0",
            "windows-v",
            "windows-v2.6.0rc",
            "",
        ] {
            assert_eq!(ReleaseId::parse(tag, false), None, "{tag}");
        }
    }

    #[test]
    fn labels_name_the_channel() {
        let stable = id(Channel::Release, "2.6.0", None);
        let test = id(Channel::PreRelease, "2.6.0", Some("issue209-test1"));
        assert_eq!(stable.label("en"), "Release · 2.6.0");
        assert_eq!(test.label("en"), "Pre-release · 2.6.0 · issue209-test1");
        assert!(test.label("pt").starts_with("Pré-lançamento · "));
        assert_eq!(stable.short(), "2.6.0");
        assert_eq!(test.short(), "2.6.0 · issue209-test1");
    }

    #[test]
    fn same_build_ignores_the_channel() {
        let parse = |tag: &str, prerelease: bool| ReleaseId::parse(tag, prerelease).unwrap();
        assert!(parse("windows-v2.7.0", true).same_build(&parse("windows-v2.7.0", false)));
        assert!(!parse("windows-v2.7.0", false).same_build(&parse("windows-v2.7.1", false)));
        let test = parse("windows-v2.6.0-issue209-test1", true);
        assert!(!test.same_build(&parse("windows-v2.6.0", true)));
        assert!(test.same_build(&parse("windows-v2.6.0-issue209-test1", true)));
    }

    #[test]
    fn the_fallback_is_this_version() {
        assert_eq!(
            ReleaseId::fallback(),
            id(Channel::Release, crate::VERSION, None)
        );
    }

    #[test]
    fn the_identity_comes_from_the_tag() {
        for tag in [
            None,
            Some(""),
            Some("   "),
            Some("nonsense"),
            Some("windows-2.8.0"),
        ] {
            assert_eq!(ReleaseId::from_tag(tag), ReleaseId::fallback(), "{tag:?}");
        }
        assert_eq!(
            ReleaseId::from_tag(Some("windows-v2.8.0")),
            id(Channel::Release, "2.8.0", None)
        );
        assert_eq!(
            ReleaseId::from_tag(Some("windows-v2.8.0-beta2")),
            id(Channel::PreRelease, "2.8.0", Some("beta2"))
        );
        assert_eq!(
            ReleaseId::from_tag(Some("linux-v2.8.1-issue1-test2")),
            id(Channel::PreRelease, "2.8.1", Some("issue1-test2"))
        );
        assert_eq!(
            ReleaseId::from_tag(Some("macos-v2.8.0-apple-silicon-test2")),
            id(Channel::PreRelease, "2.8.0", Some("apple-silicon-test2"))
        );
    }

    #[test]
    fn this_binary_is_the_tag_it_was_built_with() {
        assert_eq!(
            ReleaseId::this(),
            ReleaseId::from_tag(option_env!("EXMBO_RELEASE_TAG"))
        );
    }

    #[test]
    fn plain_is_the_tag_without_its_system() {
        assert_eq!(id(Channel::Release, "2.8.0", None).plain(), "2.8.0");
        assert_eq!(
            id(Channel::PreRelease, "2.8.0", Some("beta2")).plain(),
            "2.8.0-beta2"
        );
    }

    #[test]
    fn a_release_with_an_untrusted_asset_is_not_listed() {
        let mut entry = entry("windows-v2.8.0", false, "2026-05-01T00:00:00Z", &WIN);
        entry["assets"][0]["browser_download_url"] = json!("http://github.com/project/x.zip");
        assert!(parse_releases(&json!([entry]), true).unwrap().is_empty());
    }

    #[test]
    fn an_untrusted_page_falls_back_to_the_project_page() {
        let mut entry = entry("windows-v2.8.0", false, "2026-05-01T00:00:00Z", &WIN);
        entry["html_url"] = json!("javascript:alert(1)");
        let list = parse_releases(&json!([entry]), true).unwrap();
        assert_eq!(list[0].page, RELEASES_PAGE);
    }

    fn mixed(extra_linux_asset: bool) -> Value {
        let mut stable = vec!["spartanport-windows.zip", "spartanport-x86_64.AppImage"];
        if extra_linux_asset {
            stable.push("spartanport-x86_64.AppImage.sha256");
        }
        let python_era = entry(
            "v0.6.6",
            false,
            "2026-01-01T00:00:00Z",
            &["spartanport-windows.zip"],
        );
        let mut draft = entry("windows-v2.8.0-test1", true, "2026-02-01T00:00:00Z", &WIN);
        draft["draft"] = json!(true);
        let mut no_date = entry("windows-v2.8.0", false, "x", &WIN);
        no_date.as_object_mut().unwrap().remove("published_at");
        json!([
            entry("windows-v2.9.0", false, "2026-05-01T00:00:00Z", &stable),
            entry(
                "windows-v2.8.0-issue209-test1",
                true,
                "2026-04-01T00:00:00Z",
                &WIN
            ),
            draft,
            python_era,
            entry(
                "linux-v2.8.1-test1",
                true,
                "2026-03-01T00:00:00Z",
                &["spartanport-x86_64.AppImage"]
            ),
            entry("nonsense", false, "2026-03-02T00:00:00Z", &WIN),
            no_date,
        ])
    }

    #[test]
    fn windows_takes_the_zip() {
        let list = parse_releases(&mixed(false), true).unwrap();
        assert_eq!(list.len(), 2);
        assert_eq!(list[0].id.version, "2.9.0");
        assert_eq!(
            list[0].url,
            "https://github.com/project/spartanport-windows.zip"
        );
        assert_eq!(list[0].page, "https://github.com/project/windows-v2.9.0");
        assert_eq!(
            list[1].id,
            id(Channel::PreRelease, "2.8.0", Some("issue209-test1"))
        );
    }

    #[test]
    fn linux_takes_the_appimage_not_its_checksum() {
        let list = parse_releases(&mixed(true), false).unwrap();
        assert_eq!(list.len(), 2);
        assert_eq!(list[0].id.version, "2.9.0");
        assert_eq!(
            list[0].url,
            "https://github.com/project/spartanport-x86_64.AppImage"
        );
        assert_eq!(list[1].id, id(Channel::PreRelease, "2.8.1", Some("test1")));
    }

    #[test]
    fn linux_has_no_package_while_the_release_has_no_appimage() {
        let body = json!([entry(
            "windows-v2.8.0",
            false,
            "2026-05-01T00:00:00Z",
            &["spartanport-windows.zip"]
        )]);
        assert!(parse_releases(&body, false).unwrap().is_empty());
        assert_eq!(parse_releases(&body, true).unwrap().len(), 1);
    }

    #[test]
    fn the_list_is_newest_first() {
        let body = json!([
            entry("windows-v2.8.0", false, "2026-01-01T00:00:00Z", &WIN),
            entry("windows-v2.10.0", false, "2026-03-01T00:00:00Z", &WIN),
            entry("windows-v2.9.0", false, "2026-02-01T00:00:00Z", &WIN),
        ]);
        let versions: Vec<_> = parse_releases(&body, true)
            .unwrap()
            .into_iter()
            .map(|r| r.id.version)
            .collect();
        assert_eq!(versions, ["2.10.0", "2.9.0", "2.8.0"]);
    }

    #[test]
    fn releases_below_the_first_rust_one_are_not_listed() {
        let body = json!([
            entry("windows-v2.8.0", false, "2026-10-25T00:00:00Z", &WIN),
            entry(
                "v0.6.6-rust-launcher-test1",
                true,
                "2026-10-24T00:00:00Z",
                &["spartanport-windows.zip", "release-windows.json"]
            ),
            entry("v0.6.5", false, "2026-10-22T00:00:00Z", &WIN),
        ]);
        let versions: Vec<_> = parse_releases(&body, true)
            .unwrap()
            .into_iter()
            .map(|r| r.id.version)
            .collect();
        assert_eq!(versions, ["2.8.0"]);
        let below = json!([entry("v0.6.6", false, "2026-11-17T00:00:00Z", &WIN)]);
        assert!(parse_releases(&below, true).unwrap().is_empty());
        assert_eq!(FIRST_RUST_VERSION, "0.6.7");
    }

    #[test]
    fn a_non_array_body_is_an_error() {
        let err = parse_releases(&json!({"message": "API rate limit exceeded"}), true).unwrap_err();
        assert!(err.to_string().contains("array"));
    }

    #[test]
    fn stables_stop_at_three_and_prereleases_do_not() {
        let mut list = Vec::new();
        for n in 0..5 {
            list.push(rel(&format!("windows-v2.{n}.0"), false, "d"));
        }
        for n in 0..10 {
            list.push(rel(&format!("windows-v3.0.0-t{n}"), true, "d"));
        }
        let stable: Vec<_> = stables(&list)
            .iter()
            .map(|r| r.id.version.clone())
            .collect();
        assert_eq!(stable, ["2.0.0", "2.1.0", "2.2.0"]);
        let pre = prereleases(&list);
        assert_eq!(pre.len(), 10);
        assert_eq!(pre[0].id.build.as_deref(), Some("t0"));
        assert_eq!(pre[9].id.build.as_deref(), Some("t9"));
    }

    #[test]
    fn the_newer_stable_beats_the_installed_version() {
        let list = vec![
            rel("windows-v2.8.0", false, "d"),
            rel("windows-v2.7.0", false, "d"),
            rel("windows-v2.6.0", false, "d"),
            rel("windows-v2.6.0-x", true, "d"),
        ];
        let stable = id(Channel::Release, "2.6.0", None);
        assert_eq!(newer_stable(&list, &stable).unwrap().id.version, "2.8.0");
        assert!(newer_stable(&list, &id(Channel::Release, "2.8.0", None)).is_none());
        let test = id(Channel::PreRelease, "2.6.0", Some("issue209-test1"));
        assert_eq!(newer_stable(&list, &test).unwrap().id.version, "2.8.0");
        assert!(newer_stable(&list[3..], &stable).is_none());
        assert!(newer_stable(&[], &stable).is_none());
    }

    #[test]
    fn a_build_has_a_series_and_a_number() {
        let pre = |build| id(Channel::PreRelease, "2.8.0", Some(build));
        assert_eq!(pre("issue1-test2").series(), Some(("issue1-test", 2)));
        assert_eq!(pre("hotfix").series(), Some(("hotfix", 0)));
        assert_eq!(pre("teste3").series(), Some(("teste", 3)));
        assert_eq!(pre("t99999999999999999999").series(), Some(("t", u64::MAX)));
        assert_eq!(id(Channel::Release, "2.8.0", None).series(), None);
    }

    #[test]
    fn the_next_build_of_the_installed_series_is_newer() {
        let builds = vec![
            rel("windows-v2.8.0-issue2-test5", true, "d"),
            rel("windows-v2.8.0-issue1-test2", true, "d"),
            rel("windows-v2.8.0-issue1-test1", true, "d"),
        ];
        let test = |n: u64| {
            let build = format!("issue1-test{n}");
            id(Channel::PreRelease, "2.8.0", Some(build.as_str()))
        };
        assert_eq!(
            newer(&builds, &test(1)).unwrap().id.build.as_deref(),
            Some("issue1-test2")
        );
        assert!(newer(&builds, &test(2)).is_none());
        assert!(newer(&builds, &test(3)).is_none());
        assert!(newer(&[], &test(1)).is_none());

        // The stable of the same base outranks every prerelease build.
        let mut with_stable = builds;
        with_stable.push(rel("windows-v2.8.0", false, "d"));
        for installed in [test(1), test(2), test(3)] {
            assert_eq!(
                newer(&with_stable, &installed).unwrap().id,
                id(Channel::Release, "2.8.0", None)
            );
        }
        assert!(newer(&with_stable, &id(Channel::Release, "2.8.0", None)).is_none());

        let ten = vec![rel("windows-v2.8.0-issue1-test10", true, "d")];
        assert_eq!(
            newer(&ten, &test(9)).unwrap().id.build.as_deref(),
            Some("issue1-test10")
        );
    }

    #[test]
    fn prereleases_order_by_number_and_before_the_stable() {
        let beta1 = id(Channel::PreRelease, "2.9.0", Some("beta1"));
        let beta2 = id(Channel::PreRelease, "2.9.0", Some("beta2"));
        let beta10 = id(Channel::PreRelease, "2.9.0", Some("beta10"));
        let stable = id(Channel::Release, "2.9.0", None);
        assert_eq!(
            beta1.compare_precedence(&beta2),
            Some(std::cmp::Ordering::Less)
        );
        assert_eq!(
            beta2.compare_precedence(&beta10),
            Some(std::cmp::Ordering::Less)
        );
        assert_eq!(
            beta10.compare_precedence(&stable),
            Some(std::cmp::Ordering::Less)
        );
        assert_eq!(
            stable.compare_precedence(&stable),
            Some(std::cmp::Ordering::Equal)
        );

        // Only the build of the installed series is offered when no stable is above it.
        let beta2_only = vec![rel("windows-v2.9.0-beta2", true, "d")];
        assert_eq!(newer(&beta2_only, &beta1).unwrap().id, beta2);
        assert!(newer(&beta2_only, &beta2).is_none());

        // beta -> stable of the same version is offered, and equal is not.
        let stable_only = vec![rel("windows-v2.9.0", false, "d")];
        assert_eq!(newer(&stable_only, &beta2).unwrap().id, stable);
        assert!(newer(&stable_only, &stable).is_none());

        // A stable installation is never offered an older prerelease.
        let older = vec![rel("windows-v2.9.0-beta2", true, "d")];
        assert!(newer(&older, &stable).is_none());
    }

    #[test]
    fn a_malformed_release_version_is_not_listed() {
        let body = json!([entry("windows-v2..1", false, "2026-05-01T00:00:00Z", &WIN)]);
        assert!(parse_releases(&body, true).unwrap().is_empty());
        let list = vec![rel("windows-v2.9.0", false, "d")];
        assert!(newer(&list, &id(Channel::Release, "not-a-version", None)).is_none());
    }

    #[test]
    fn a_newer_stable_beats_the_next_build() {
        let list = vec![
            rel("windows-v2.9.0", false, "d"),
            rel("windows-v2.8.0-issue1-test2", true, "d"),
        ];
        let test1 = id(Channel::PreRelease, "2.8.0", Some("issue1-test1"));
        assert_eq!(newer(&list, &test1).unwrap().id.version, "2.9.0");
    }

    #[test]
    fn the_series_goes_on_to_a_higher_version_and_never_back() {
        let test1 = id(Channel::PreRelease, "2.8.0", Some("issue1-test1"));
        let up = vec![rel("windows-v2.9.0-issue1-test2", true, "d")];
        assert_eq!(newer(&up, &test1).unwrap().id.version, "2.9.0");
        let back = vec![rel("windows-v2.7.0-issue1-test9", true, "d")];
        assert!(newer(&back, &test1).is_none());
    }
}
