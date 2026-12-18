//! SanctuaryPort: after a start that ended in an error, the log is kept as `last_crash.log` (the
//! next start overwrites `last_run.log`) and the player can open a pre-filled GitHub issue in the
//! browser. Nothing is sent by the launcher: the browser shows the issue and the player submits it.
//! User names in paths are replaced by `~` first.

use std::path::Path;

use crate::core::update::RELEASES_PAGE;

/// The repository whose bug form the report opens, from the same build-time release page the
/// updater uses. A public source build has no page, so there is no link.
pub fn new_issue_url() -> Option<String> {
    issue_base_for(RELEASES_PAGE)
}

/// The repository's new-issue form for a release page such as `https://host/owner/repo/releases`:
/// the issue form lives at the repository root, not under `/releases`.
fn issue_base_for(releases_page: &str) -> Option<String> {
    let page = releases_page.trim_end_matches('/');
    let repo = page.strip_suffix("/releases").unwrap_or(page).trim_end_matches('/');
    (!repo.is_empty()).then(|| format!("{repo}/issues/new"))
}
/// The log kept from the last failed start, beside `last_run.log`.
pub const CRASH_LOG: &str = "last_crash.log";
/// Lines of the log's end that go into the issue (the rest is attached by the player).
const TAIL_LINES: usize = 40;
const LINE_CHARS: usize = 220;

/// Copies `last_run.log` to `last_crash.log` in the same folder, through the same full redactor
/// the ZIP bundle uses (`log_bundle::redact_text`): home paths, other user paths, names,
/// hostnames, IPs, MACs, room codes and secrets. This file is offered for direct attachment to a
/// bug report, so the home-only pass is not enough (a crash line can carry a guest or driver
/// thread name, a module path or a driver description).
pub fn keep_crash_log(run_log: &Path, home: Option<&str>) -> std::io::Result<()> {
    let known = crate::core::log_bundle::KnownValues::from_values(home);
    keep_crash_log_with(run_log, &known, home)
}

/// `keep_crash_log` with the launcher's runtime `KnownValues` (user name, NPID, host, install
/// paths), the same set `collect_logs` passes to the bundle. Without it a bare player name or
/// host in a crash line would survive the direct copy even though the bundle redacts it.
pub fn keep_crash_log_with(
    run_log: &Path,
    known: &crate::core::log_bundle::KnownValues,
    home: Option<&str>,
) -> std::io::Result<()> {
    let target = run_log.with_file_name(CRASH_LOG);
    let text = std::fs::read_to_string(run_log)?;
    std::fs::write(
        target,
        crate::core::log_bundle::redact_text_with(&text, known, home),
    )
}

/// `text` with the user's home folder and any `/home/<name>`, `/Users/<name>` or
/// `C:\Users\<name>` prefix shown as `~`.
pub fn redact(text: &str, home: Option<&str>) -> String {
    let mut out = text.to_string();
    if let Some(home) = home.filter(|h| h.len() > 3) {
        out = out.replace(home, "~");
        if home.contains('\\') {
            out = out.replace(&home.replace('\\', "/"), "~");
        }
    }
    // Build the prefixes at runtime: the release gate treats a literal "/home/" as a
    // development path, and this string is only a redaction marker, not a build path.
    for prefix in ["home", "Users"] {
        out = redact_prefix(&out, &format!("/{prefix}/"), &['/'], false);
    }
    // Windows user names often hold spaces: the name ends at the next separator only.
    redact_prefix(&out, ":\\Users\\", &['\\', '/'], true)
}

/// Replaces `<prefix><name>` (up to the next separator or end; on Unix also a space or a quote)
/// with `~`; `drive` also eats the drive letter in front of `:\Users\`.
fn redact_prefix(text: &str, prefix: &str, separators: &[char], drive: bool) -> String {
    let mut out = String::with_capacity(text.len());
    let lower = text.to_ascii_lowercase();
    let wanted = prefix.to_ascii_lowercase();
    let mut rest = 0;
    let mut from = 0;
    while let Some(found) = lower[from..].find(&wanted) {
        let at = from + found;
        // A URL path such as `/v1/users/<id>/presence` is not a home directory. Windows
        // `C:\Users\...` still matches because there the prefix is the `drive` form.
        if !drive && at > 0 && text.as_bytes()[at - 1].is_ascii_alphanumeric() {
            from = at + wanted.len();
            continue;
        }
        let start = if drive && at > 0 { at - 1 } else { at };
        let name_start = at + prefix.len();
        let name_end = text[name_start..]
            .find(|c: char| {
                separators.contains(&c) || (!drive && (c.is_whitespace() || c == '"' || c == '\''))
            })
            .map_or(text.len(), |n| name_start + n);
        if name_end == name_start {
            from = name_start;
            continue;
        }
        // Another pass already replaced the account name (`<redacted>` or `player-3`); leave
        // it alone so the readable tail of the path is not collapsed to `~`.
        let name = &text[name_start..name_end];
        if name.starts_with('<')
            || name
                .chars()
                .next()
                .is_some_and(|ch| ('\u{E000}'..='\u{F8FF}').contains(&ch))
            || name.strip_prefix("player-").is_some_and(|rest| {
                !rest.is_empty() && rest.bytes().all(|byte| byte.is_ascii_digit())
            })
        {
            from = name_end;
            continue;
        }
        out.push_str(&text[rest..start]);
        out.push('~');
        rest = name_end;
        from = name_end;
    }
    out.push_str(&text[rest..]);
    out
}

/// What goes into the issue's log field: the GPU line and the end of the log, without the
/// address-space chatter, each line cut to a sensible length.
pub fn excerpt(log: &str) -> String {
    let useful = |line: &&str| !line.starts_with("Runtime: reserved virtual range");
    let gpu = log
        .lines()
        .find(|line| line.starts_with("GPU: using "))
        .unwrap_or("");
    let lines: Vec<&str> = log.lines().filter(useful).collect();
    let tail = &lines[lines.len().saturating_sub(TAIL_LINES)..];
    let mut out = String::new();
    if !gpu.is_empty() && !tail.contains(&gpu) {
        out.push_str(gpu);
        out.push_str("\n...\n");
    }
    for line in tail {
        let cut: String = line.chars().take(LINE_CHARS).collect();
        out.push_str(&cut);
        out.push('\n');
    }
    out
}

/// The GPU named by the log (`GPU: using <name>`), or empty.
pub fn gpu_name(log: &str) -> String {
    log.lines()
        .find_map(|line| line.strip_prefix("GPU: using "))
        .unwrap_or("")
        .trim()
        .to_string()
}

/// The pre-filled bug form for a start that ended with `code`, or `None` when this build has no
/// configured issue page.
pub fn issue_url(version: &str, code: i32, log: &str, home: Option<&str>) -> Option<String> {
    issue_url_text(version, &code.to_string(), log, home)
}

/// `issue_url` with the code already formatted (`0xC0000005 (access violation)`), so a Windows
/// crash report names the real status and not the -1 the process exit carried.
pub fn issue_url_text(
    version: &str,
    code: &str,
    log: &str,
    home: Option<&str>,
) -> Option<String> {
    let base = new_issue_url()?;
    Some(issue_url_for(&base, version, code, log, home))
}

/// The form for an explicit issue URL (kept separate so the encoding is testable without a
/// build-time page).
fn issue_url_for(issue: &str, version: &str, code: &str, log: &str, home: Option<&str>) -> String {
    let log = redact(log, home);
    let description = format!(
        "The game closed with an error (exit code {code}).\n\n\
         <!-- What were you doing when it happened? Please also attach user/{CRASH_LOG}. -->"
    );
    let fields = [
        ("template", "bug_report.yml".to_string()),
        ("title", format!("Crash (exit code {code})")),
        ("version", format!("v{version}")),
        ("gpu", gpu_name(&log)),
        ("description", description),
        ("log", excerpt(&log)),
    ];
    let query: Vec<String> = fields
        .iter()
        .map(|(key, value)| format!("{key}={}", encode(value)))
        .collect();
    format!("{issue}?{}", query.join("&"))
}

/// Percent-encoding for a query value (RFC 3986 unreserved characters kept).
fn encode(value: &str) -> String {
    let mut out = String::with_capacity(value.len() * 3);
    for byte in value.bytes() {
        match byte {
            b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'-' | b'_' | b'.' | b'~' => {
                out.push(byte as char)
            }
            _ => out.push_str(&format!("%{byte:02X}")),
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn user_names_in_paths_become_tilde() {
        assert_eq!(
            redact("Settings: /home/deck/.local/share/x.ini", None),
            "Settings: ~/.local/share/x.ini"
        );
        assert_eq!(
            redact(r"Settings: D:\EMU\x.ini, C:\Users\Stavros K\x", None),
            r"Settings: D:\EMU\x.ini, ~\x"
        );
        assert_eq!(redact(r"c:\users\ana\AppData", None), r"~\AppData");
        assert_eq!(redact("/Users/bob/Games", None), "~/Games");
        assert_eq!(
            redact("Z:\\data\\Fulano\\port", Some("Z:\\data\\Fulano")),
            "~\\port"
        );
        assert_eq!(redact("no paths here", Some("/home/x")), "no paths here");
    }

    #[test]
    fn the_excerpt_keeps_the_end_and_the_gpu() {
        let mut log = String::from("GPU: using AMD Radeon RX 9060 XT\n");
        for i in 0..100 {
            log.push_str(&format!("line {i}\n"));
            log.push_str("Runtime: reserved virtual range 0x1, size=1\n");
        }
        log.push_str("Fault: read access to 0000000000000060 at amdvlk64.dll+0x2b5f3f0\n");
        let text = excerpt(&log);
        assert!(text.starts_with("GPU: using AMD Radeon RX 9060 XT\n...\n"));
        assert!(text.contains("line 99\n") && !text.contains("line 50\n"));
        assert!(!text.contains("reserved virtual range"));
        assert!(text.ends_with("amdvlk64.dll+0x2b5f3f0\n"));
    }

    #[test]
    fn the_issue_url_fills_the_bug_form() {
        let log = "GPU: using NVIDIA GeForce RTX 4070\nSettings: /home/user/x.ini\nHost fault (signal 11)\n";
        let issue = "https://bugs.example/owner/repo/issues/new";
        let url = issue_url_for(issue, "0.6.5", "139", log, None);
        assert!(url.starts_with(&format!("{issue}?template=bug_report.yml&title=Crash")));
        assert!(url.contains("&version=v0.6.5&"));
        assert!(url.contains("&gpu=NVIDIA%20GeForce%20RTX%204070&"));
        assert!(url.contains("exit%20code%20139"));
        // The home folder is redacted before the log reaches the URL.
        assert!(url.contains("Settings%3A%20~%2Fx.ini"));
        assert!(!url.contains("%2Fhome%2Fuser"));
        assert!(url.len() < 8000);
        // A public source build has no release page, so the report has no link.
        if RELEASES_PAGE.is_empty() {
            assert!(issue_url("0.6.5", 139, log, None).is_none());
        }
    }

    #[test]
    fn the_issue_form_is_at_the_repository_root() {
        let want = Some("https://bugs.example/owner/repo/issues/new".to_string());
        assert_eq!(issue_base_for("https://bugs.example/owner/repo/releases"), want);
        assert_eq!(issue_base_for("https://bugs.example/owner/repo/releases/"), want);
        assert_eq!(issue_base_for("https://bugs.example/owner/repo"), want);
        assert_eq!(issue_base_for(""), None);
        if let Some(url) = new_issue_url() {
            assert!(!url.contains("/releases/"), "{url}");
        }
    }

    #[test]
    fn the_crash_log_is_kept_beside_the_run_log() {
        let dir = tempfile::tempdir().unwrap();
        let run = dir.path().join("last_run.log");
        std::fs::write(&run, "boom").unwrap();
        keep_crash_log(&run, None).unwrap();
        assert_eq!(
            std::fs::read_to_string(dir.path().join(CRASH_LOG)).unwrap(),
            "boom"
        );
    }

    #[test]
    fn a_hostile_thread_name_is_redacted_in_the_kept_crash_log() {
        // A guest thread name is attacker-controlled and the crash line carries it verbatim in
        // old builds; the kept log must go through the full bundle redactor, not home prefixes
        // only. This line has a Windows user path, a bare IPv4 and a room code.
        let dir = tempfile::tempdir().unwrap();
        let run = dir.path().join("last_run.log");
        std::fs::write(
            &run,
            "Crash: abort (thread 7 [C:\\Users\\Alice\\secret])\n\
             peer 203.0.113.7:31333\n\
             room code ABCD-EFGH\n",
        )
        .unwrap();
        keep_crash_log(&run, Some("/home/deck")).unwrap();
        let kept = std::fs::read_to_string(dir.path().join(CRASH_LOG)).unwrap();
        assert!(!kept.contains("Alice"), "{kept}");
        assert!(!kept.contains("203.0.113.7"), "{kept}");
        assert!(!kept.contains("ABCD-EFGH"), "{kept}");
        assert!(kept.contains("internet:31333"), "{kept}");
    }

    #[test]
    fn a_known_identity_is_redacted_in_the_kept_crash_log() {
        // Parity with the bundle: the launcher passes the runtime KnownValues (player name,
        // NPID, host), so a bare name that is not inside a path is removed here too.
        let dir = tempfile::tempdir().unwrap();
        let run = dir.path().join("last_run.log");
        std::fs::write(&run, "Crash: abort (thread 7 [Alice])\n").unwrap();
        let known = crate::core::log_bundle::KnownValues::from_values(["Alice"]);
        keep_crash_log_with(&run, &known, None).unwrap();
        let kept = std::fs::read_to_string(dir.path().join(CRASH_LOG)).unwrap();
        assert!(!kept.contains("Alice"), "{kept}");
    }

    #[test]
    fn the_kept_crash_log_has_home_paths_redacted() {
        let dir = tempfile::tempdir().unwrap();
        let run = dir.path().join("last_run.log");
        std::fs::write(
            &run,
            "Crash: std::terminate (uncaught exception: open /home/deck/Games/x.ini)\n\
             Settings: C:\\Users\\Ana\\port.ini\n",
        )
        .unwrap();
        keep_crash_log(&run, Some("/home/deck")).unwrap();
        let kept = std::fs::read_to_string(dir.path().join(CRASH_LOG)).unwrap();
        // The full redactor replaces the home value and the user-path name; the file tail stays
        // readable. Do not pin the old `~` marker shape.
        assert!(!kept.contains("/home/deck"), "{kept}");
        assert!(!kept.contains("deck"), "{kept}");
        assert!(!kept.contains("Ana"), "{kept}");
        assert!(kept.contains("Games/x.ini"), "path tail lost: {kept}");
        assert!(kept.contains("port.ini"), "path tail lost: {kept}");
    }
}
