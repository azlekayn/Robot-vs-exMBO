//! The equivalence harness: run the Python step and the Rust step on the same inputs, then
//! compare exit status, (normalised) output text, the exact set of files, their SHA-256 and their
//! permission bits.
//!
//! Both commands run in the same working directory with the same arguments, one after the other,
//! after `restore` puts the mutable fixture back. That keeps absolute paths in messages identical.
//! Every case runs against a private fixture under `.agent-work/tmp`; the user's dump is only
//! ever read.

use std::collections::BTreeMap;
use std::ffi::OsString;
use std::fs;
use std::io::{self, Read};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};

/// How to compare one of the child's text streams.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Compare {
    /// Byte for byte after newline normalisation (the normal case).
    Exact,
    /// The final non-empty line only, after stripping the Python/Rust exception prefixes: a
    /// failure must fail for the same reason, not print the same traceback.
    FailureClass,
    /// Not compared (a Python driver's own `repr` of a returned object, for example).
    Ignore,
}

/// A command and its arguments. The program is separate so the Python and Rust invocations can
/// share every argument.
#[derive(Debug, Clone)]
pub struct CommandSpec {
    pub program: PathBuf,
    pub args: Vec<OsString>,
}

impl CommandSpec {
    pub fn new(program: impl Into<PathBuf>) -> Self {
        Self {
            program: program.into(),
            args: Vec::new(),
        }
    }

    pub fn args<I, S>(mut self, args: I) -> Self
    where
        I: IntoIterator<Item = S>,
        S: Into<OsString>,
    {
        self.args.extend(args.into_iter().map(Into::into));
        self
    }
}

/// One pair of runs. `roots` are the folders (or files) whose contents are compared; `restore`
/// are `(target, template)` pairs put back before each run, so a step that mutates its input does
/// not see the other implementation's changes.
pub struct Case {
    pub name: String,
    pub cwd: PathBuf,
    pub env: Vec<(OsString, OsString)>,
    pub python: CommandSpec,
    pub rust: CommandSpec,
    pub restore: Vec<(PathBuf, PathBuf)>,
    pub roots: Vec<PathBuf>,
    pub stdout: Compare,
    pub stderr: Compare,
    pub modes: bool,
}

impl Case {
    pub fn new(name: impl Into<String>, cwd: impl Into<PathBuf>) -> Self {
        Self {
            name: name.into(),
            cwd: cwd.into(),
            env: Vec::new(),
            python: CommandSpec::new("python3"),
            rust: CommandSpec::new("exmbo-run"),
            restore: Vec::new(),
            roots: Vec::new(),
            stdout: Compare::Exact,
            stderr: Compare::Exact,
            modes: true,
        }
    }

    pub fn env(mut self, key: impl Into<OsString>, value: impl Into<OsString>) -> Self {
        self.env.push((key.into(), value.into()));
        self
    }

    pub fn root(mut self, path: impl Into<PathBuf>) -> Self {
        self.roots.push(path.into());
        self
    }

    pub fn restore(mut self, target: impl Into<PathBuf>, template: impl Into<PathBuf>) -> Self {
        self.restore.push((target.into(), template.into()));
        self
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Kind {
    File,
    Dir,
    Symlink,
    Missing,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FileSig {
    pub path: String,
    pub kind: Kind,
    pub mode: Option<u32>,
    pub size: u64,
    pub sha256: Option<String>,
    pub target: Option<String>,
}

#[derive(Debug)]
pub struct Outcome {
    pub status: Option<i32>,
    pub stdout: String,
    pub stderr: String,
    pub files: Vec<FileSig>,
}

/// Why a case is not equivalent; one line per difference, ready for a panic message.
#[derive(Debug)]
pub struct Mismatch {
    pub case: String,
    pub differences: Vec<String>,
}

impl std::fmt::Display for Mismatch {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        writeln!(f, "equivalence case {} is not equivalent:", self.case)?;
        for difference in &self.differences {
            writeln!(f, "  - {difference}")?;
        }
        Ok(())
    }
}

impl std::error::Error for Mismatch {}

/// Run the Python command then the Rust command, restoring the fixture in between.
pub fn run_case(case: &Case) -> io::Result<(Outcome, Outcome)> {
    let python = capture(
        &case.python,
        &case.cwd,
        &case.env,
        &case.restore,
        &case.roots,
        case.modes,
    )?;
    let rust = capture(
        &case.rust,
        &case.cwd,
        &case.env,
        &case.restore,
        &case.roots,
        case.modes,
    )?;
    Ok((python, rust))
}

/// Assert equivalence, panicking with the differences (the form integration tests use).
pub fn assert_equivalent(case: &Case) -> (Outcome, Outcome) {
    let (python, rust) = run_case(case)
        .unwrap_or_else(|error| panic!("equivalence case {} could not run: {error}", case.name));
    let differences = compare(case, &python, &rust);
    if !differences.is_empty() {
        panic!(
            "{}",
            Mismatch {
                case: case.name.clone(),
                differences
            }
        );
    }
    (python, rust)
}

fn restore_all(pairs: &[(PathBuf, PathBuf)]) -> io::Result<()> {
    for (target, template) in pairs {
        super::io::remove_tree(target);
        if template.is_dir() {
            super::io::copy_tree(template, target)?;
        } else {
            fs::copy(template, target)?;
        }
    }
    Ok(())
}

/// One child process plus a snapshot of the compared roots.
pub fn capture(
    spec: &CommandSpec,
    cwd: &Path,
    overrides: &[(OsString, OsString)],
    restore: &[(PathBuf, PathBuf)],
    roots: &[PathBuf],
    modes: bool,
) -> io::Result<Outcome> {
    restore_all(restore)?;
    let mut command = Command::new(&spec.program);
    command
        .args(&spec.args)
        .current_dir(cwd)
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        // Deterministic text output, and no `__pycache__` in the source tree.
        .env("PYTHONIOENCODING", "utf-8")
        .env("PYTHONDONTWRITEBYTECODE", "1")
        .env("LC_ALL", "C")
        .env("LANG", "C")
        .env("TZ", "UTC");
    for (key, value) in overrides {
        command.env(key, value);
    }
    let mut child = command.spawn()?;
    let mut stdout = Vec::new();
    let mut stderr = Vec::new();
    if let Some(mut pipe) = child.stdout.take() {
        pipe.read_to_end(&mut stdout)?;
    }
    if let Some(mut pipe) = child.stderr.take() {
        pipe.read_to_end(&mut stderr)?;
    }
    let status = child.wait()?;
    let mut files = Vec::new();
    for (index, root) in roots.iter().enumerate() {
        snapshot(root, index, modes, &mut files)?;
    }
    files.sort_by(|a, b| {
        a.path
            .cmp(&b.path)
            .then(kind_rank(a.kind).cmp(&kind_rank(b.kind)))
    });
    Ok(Outcome {
        status: status.code(),
        stdout: String::from_utf8_lossy(&stdout).replace("\r\n", "\n"),
        stderr: String::from_utf8_lossy(&stderr).replace("\r\n", "\n"),
        files,
    })
}

fn kind_rank(kind: Kind) -> u8 {
    match kind {
        Kind::Missing => 0,
        Kind::Dir => 1,
        Kind::File => 2,
        Kind::Symlink => 3,
    }
}

/// Snapshot compared roots without running a child (for tests that need to find a random view
/// folder first). Paths are root-indexed as in [`capture`].
pub fn snapshot_roots(roots: &[PathBuf], modes: bool) -> io::Result<Vec<FileSig>> {
    let mut files = Vec::new();
    for (index, root) in roots.iter().enumerate() {
        snapshot(root, index, modes, &mut files)?;
    }
    files.sort_by(|a, b| {
        a.path
            .cmp(&b.path)
            .then(kind_rank(a.kind).cmp(&kind_rank(b.kind)))
    });
    Ok(files)
}

/// Manifests use `/` on every platform so a Windows run can be compared with the recorded
/// Linux goldens instead of failing on the separator alone.
fn stable_path(path: &Path) -> String {
    path.to_string_lossy().replace('\\', "/")
}

fn snapshot(root: &Path, index: usize, modes: bool, out: &mut Vec<FileSig>) -> io::Result<()> {
    // Paths are relative to the compared root, with the root's index as the first component, so
    // recorded manifests do not depend on the temp folder the case ran in.
    let shown_root = PathBuf::from(index.to_string());
    match fs::symlink_metadata(root) {
        Ok(_) => snapshot_entry(root, &shown_root, modes, out),
        Err(error) if error.kind() == io::ErrorKind::NotFound => {
            out.push(FileSig {
                path: stable_path(&shown_root),
                kind: Kind::Missing,
                mode: None,
                size: 0,
                sha256: None,
                target: None,
            });
            Ok(())
        }
        Err(error) => Err(error),
    }
}

fn snapshot_entry(
    path: &Path,
    shown: &Path,
    modes: bool,
    out: &mut Vec<FileSig>,
) -> io::Result<()> {
    let metadata = fs::symlink_metadata(path)?;
    let file_type = metadata.file_type();
    let mode = if modes { mode_of(&metadata) } else { None };
    if file_type.is_symlink() {
        out.push(FileSig {
            path: stable_path(shown),
            kind: Kind::Symlink,
            mode,
            size: 0,
            sha256: None,
            target: fs::read_link(path)
                .ok()
                .map(|target| target.to_string_lossy().into_owned()),
        });
        return Ok(());
    }
    if file_type.is_dir() {
        out.push(FileSig {
            path: stable_path(shown),
            kind: Kind::Dir,
            mode,
            size: 0,
            sha256: None,
            target: None,
        });
        for entry in fs::read_dir(path)? {
            let entry = entry?;
            snapshot_entry(&entry.path(), &shown.join(entry.file_name()), modes, out)?;
        }
        return Ok(());
    }
    out.push(FileSig {
        path: stable_path(shown),
        kind: Kind::File,
        mode,
        size: metadata.len(),
        sha256: Some(sha256_file(path)?),
        target: None,
    });
    Ok(())
}

#[cfg(unix)]
fn mode_of(metadata: &fs::Metadata) -> Option<u32> {
    use std::os::unix::fs::PermissionsExt;
    Some(metadata.permissions().mode() & 0o777)
}

#[cfg(not(unix))]
fn mode_of(_metadata: &fs::Metadata) -> Option<u32> {
    None
}

pub fn sha256_file(path: &Path) -> io::Result<String> {
    let mut file = fs::File::open(path)?;
    let mut hasher = Sha256::new();
    let mut buffer = [0u8; 1 << 20];
    loop {
        let read = file.read(&mut buffer)?;
        if read == 0 {
            break;
        }
        hasher.update(&buffer[..read]);
    }
    Ok(format!("{:x}", hasher.finalize()))
}

pub fn compare(case: &Case, python: &Outcome, rust: &Outcome) -> Vec<String> {
    let mut differences = Vec::new();
    if python.status != rust.status {
        differences.push(format!(
            "exit status: python {:?}, rust {:?}",
            python.status, rust.status
        ));
    }
    compare_text(
        "stdout",
        case.stdout,
        &python.stdout,
        &rust.stdout,
        &mut differences,
    );
    compare_text(
        "stderr",
        case.stderr,
        &python.stderr,
        &rust.stderr,
        &mut differences,
    );
    if python.files != rust.files {
        differences.extend(compare_files(&python.files, &rust.files));
    }
    differences
}

fn compare_text(label: &str, how: Compare, python: &str, rust: &str, out: &mut Vec<String>) {
    match how {
        Compare::Ignore => {}
        Compare::Exact => {
            if python != rust {
                out.push(format!(
                    "{label} differs:\n    python: {}\n    rust:   {}",
                    escaped(python),
                    escaped(rust)
                ));
            }
        }
        Compare::FailureClass => {
            let python = failure_class(python);
            let rust = failure_class(rust);
            if python != rust {
                out.push(format!(
                    "{label} failure class differs: python {python:?}, rust {rust:?}"
                ));
            }
        }
    }
}

/// The final non-empty line, with the exception class / `error:` prefix removed.
pub fn failure_class(text: &str) -> Option<String> {
    let line = text.lines().rev().find(|line| !line.trim().is_empty())?;
    let line = line.trim();
    for prefix in [
        "ValueError: ",
        "OSError: ",
        "RuntimeError: ",
        "TypeError: ",
        "KeyError: ",
        "FileNotFoundError: ",
        "IsADirectoryError: ",
        "NotADirectoryError: ",
        "error: ",
        "Error: ",
    ] {
        if let Some(rest) = line.strip_prefix(prefix) {
            return Some(rest.to_string());
        }
    }
    Some(line.to_string())
}

fn escaped(text: &str) -> String {
    if text.chars().count() > 400 {
        let head: String = text.chars().take(400).collect();
        format!("{head:?}…")
    } else {
        format!("{text:?}")
    }
}

fn compare_files(python: &[FileSig], rust: &[FileSig]) -> Vec<String> {
    let mut differences = Vec::new();
    let python: BTreeMap<&str, &FileSig> = python
        .iter()
        .map(|file| (file.path.as_str(), file))
        .collect();
    let rust: BTreeMap<&str, &FileSig> =
        rust.iter().map(|file| (file.path.as_str(), file)).collect();
    for path in python.keys() {
        if !rust.contains_key(path) {
            differences.push(format!("output missing from rust: {path}"));
        }
    }
    for path in rust.keys() {
        if !python.contains_key(path) {
            differences.push(format!("extra output from rust: {path}"));
        }
    }
    for (path, left) in &python {
        let Some(right) = rust.get(path) else {
            continue;
        };
        if left.kind != right.kind {
            differences.push(format!(
                "{path}: python kind {:?}, rust kind {:?}",
                left.kind, right.kind
            ));
        }
        if left.mode != right.mode {
            differences.push(format!(
                "{path}: python mode {:?}, rust mode {:?}",
                left.mode, right.mode
            ));
        }
        if left.size != right.size {
            differences.push(format!(
                "{path}: python size {}, rust size {}",
                left.size, right.size
            ));
        }
        if left.sha256 != right.sha256 {
            differences.push(format!(
                "{path}: python sha256 {:?}, rust sha256 {:?}",
                left.sha256, right.sha256
            ));
        }
        if left.target != right.target {
            differences.push(format!(
                "{path}: python link target {:?}, rust link target {:?}",
                left.target, right.target
            ));
        }
    }
    differences
}

/// A recorded manifest: the Python run must match it, and the Rust run must match Python. The
/// hashes are never edited to make a port pass.
#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct Golden {
    pub step: String,
    pub fixture: String,
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub note: String,
    pub outputs: BTreeMap<String, GoldenFile>,
}

#[derive(Debug, Clone, PartialEq, Eq, Serialize, Deserialize)]
pub struct GoldenFile {
    pub kind: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub mode: Option<u32>,
    pub size: u64,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub sha256: Option<String>,
}

impl Golden {
    pub fn from_outcome(step: &str, fixture: &str, outcome: &Outcome) -> Self {
        let outputs = outcome
            .files
            .iter()
            .map(|file| {
                (
                    file.path.clone(),
                    GoldenFile {
                        kind: match file.kind {
                            Kind::File => "file",
                            Kind::Dir => "dir",
                            Kind::Symlink => "symlink",
                            Kind::Missing => "missing",
                        }
                        .to_string(),
                        mode: file.mode,
                        size: file.size,
                        sha256: file.sha256.clone(),
                    },
                )
            })
            .collect();
        Self {
            step: step.to_string(),
            fixture: fixture.to_string(),
            note: String::new(),
            outputs,
        }
    }

    pub fn load(path: &Path) -> io::Result<Self> {
        let text = fs::read_to_string(path)?;
        serde_json::from_str(&text)
            .map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))
    }

    pub fn save(&self, path: &Path) -> io::Result<()> {
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent)?;
        }
        let mut text = serde_json::to_string_pretty(self)
            .map_err(|error| io::Error::new(io::ErrorKind::InvalidData, error))?;
        text.push('\n');
        fs::write(path, text)
    }

    pub fn compare(&self, outcome: &Outcome) -> Vec<String> {
        let mut differences = Vec::new();
        for (path, expected) in &self.outputs {
            let Some(found) = outcome.files.iter().find(|file| &file.path == path) else {
                differences.push(format!("golden output missing: {path}"));
                continue;
            };
            if expected.sha256 != found.sha256 {
                differences.push(format!(
                    "{path}: golden sha256 {:?}, run sha256 {:?}",
                    expected.sha256, found.sha256
                ));
            }
            if expected.size != found.size {
                differences.push(format!(
                    "{path}: golden size {}, run size {}",
                    expected.size, found.size
                ));
            }
            if expected.mode.is_some() && found.mode.is_some() && expected.mode != found.mode {
                differences.push(format!(
                    "{path}: golden mode {:?}, run mode {:?}",
                    expected.mode, found.mode
                ));
            }
        }
        for file in &outcome.files {
            if !self.outputs.contains_key(&file.path) {
                differences.push(format!("output not in golden: {}", file.path));
            }
        }
        differences
    }
}

/// The user's real dump, only ever read. Found from the environment, `settings.json`, or the
/// `extracted/` folder beside the checkout; `None` means the real-dump suite is skipped.
#[derive(Debug, Clone)]
pub struct Dump {
    pub game: PathBuf,
    pub update: Option<PathBuf>,
}

pub fn real_dump(repo: &Path) -> Option<Dump> {
    let settings = fs::read_to_string(repo.join("settings.json"))
        .ok()
        .and_then(|text| serde_json::from_str::<serde_json::Value>(&text).ok());
    let setting = |key: &str| {
        settings
            .as_ref()
            .and_then(|value| value.get(key))
            .and_then(|value| value.as_str())
            .filter(|value| !value.is_empty())
            .map(PathBuf::from)
    };
    let env = |key: &str| crate::env::get_os(key).map(PathBuf::from);
    let mut games = Vec::new();
    if let Some(path) = env(super::env::GAME_DIR) {
        games.push(path);
    }
    if let Some(path) = setting("game_dir") {
        games.push(path);
    }
    let parent = repo.parent().unwrap_or(repo);
    for base in [
        parent.join("extracted"),
        repo.join("extracted"),
        parent.to_path_buf(),
    ] {
        for title in ["CUSA18758", "CUSA18683", "CUSA15006"] {
            games.push(base.join(title));
        }
    }
    let game = games
        .into_iter()
        .find(|game| game.join("eboot.bin").is_file())?;
    let mut updates = Vec::new();
    if let Some(path) = env(super::env::PATCH_DIR) {
        updates.push(path);
    }
    if let Some(path) = setting("update_dir") {
        updates.push(path);
    }
    updates.push(PathBuf::from(format!("{}-UPDATE", game.display())));
    let update = updates
        .into_iter()
        .find(|update| update.join("eboot.bin").is_file());
    Some(Dump { game, update })
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    #[cfg(unix)]
    fn sh(script: &str) -> CommandSpec {
        CommandSpec::new("sh").args(["-c", script])
    }

    #[cfg(unix)]
    #[test]
    fn identical_runs_are_equivalent() {
        let dir = tempfile::tempdir().unwrap();
        let out = dir.path().join("out");
        let script = format!(
            "mkdir -p {0} && printf 'hello\\n' > {0}/a.txt",
            out.display()
        );
        let mut case = Case::new("same", dir.path()).root(&out);
        case.python = sh(&script);
        case.rust = sh(&script);
        assert_equivalent(&case);
    }

    #[cfg(unix)]
    #[test]
    fn a_different_byte_is_reported() {
        let dir = tempfile::tempdir().unwrap();
        let out = dir.path().join("out");
        let mut case = Case::new("different", dir.path()).root(&out);
        case.python = sh(&format!("mkdir -p {0} && printf a > {0}/a", out.display()));
        case.rust = sh(&format!("mkdir -p {0} && printf b > {0}/a", out.display()));
        let (python, rust) = run_case(&case).unwrap();
        let differences = compare(&case, &python, &rust);
        assert!(
            differences.iter().any(|line| line.contains("sha256")),
            "{differences:?}"
        );
    }

    #[test]
    fn failure_class_ignores_the_traceback() {
        assert_eq!(
            failure_class("Traceback...\n  File x\nValueError: bad input\n"),
            Some("bad input".to_string())
        );
        assert_eq!(
            failure_class("error: bad input\n"),
            Some("bad input".to_string())
        );
    }

    #[cfg(unix)]
    #[test]
    fn restore_puts_the_template_back() {
        let dir = tempfile::tempdir().unwrap();
        let template = dir.path().join("template");
        fs::create_dir(&template).unwrap();
        fs::write(template.join("a"), b"a").unwrap();
        let target = dir.path().join("target");
        let spec = sh(&format!("printf changed > {}", target.join("a").display()));
        let outcome = capture(
            &spec,
            dir.path(),
            &[],
            &[(target.clone(), template.clone())],
            std::slice::from_ref(&target),
            true,
        )
        .unwrap();
        assert_eq!(outcome.status, Some(0));
        assert_eq!(fs::read(target.join("a")).unwrap(), b"changed");
        fs::write(target.join("a"), b"x").unwrap();
        super::super::io::remove_tree(&target);
        super::super::io::copy_tree(&template, &target).unwrap();
        assert_eq!(fs::read(target.join("a")).unwrap(), b"a");
    }
}
