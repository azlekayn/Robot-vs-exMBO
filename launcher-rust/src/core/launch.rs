//! Starting the game, reading its merged output and stopping it.

use super::i18n::tr;
use super::log::{
    exit_hint, is_shutdown_summary, parse_exit_status, ExitHint, RealExitCode, RunLog,
};
use super::platform;
use indexmap::IndexMap;
use std::io::{BufRead, BufReader, Read};
use std::path::Path;
use std::process::{Command, ExitStatus, Stdio};
use std::sync::mpsc::{channel, Receiver};

/// The longest piece of output delivered at once. A line longer than this is split into chunks
/// of at most this many bytes, so a huge line without a newline never grows the buffer unbounded.
const MAX_CHUNK: u64 = 64 * 1024;

/// What the reader thread reports.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum GameEvent {
    /// A piece of output: normally one whole line including its `\n`.
    Output(String),
    /// The process ended.
    Exited(Exit),
}

/// How the game ended.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Exit {
    /// The `returncode`: on Linux one killed by a signal N gives `-N`, as Python's.
    pub code: i32,
    /// The advice of the last output line that asked for one.
    pub hint: Option<ExitHint>,
    /// The real Windows code run.py logged when the process status could not carry it
    /// (`exit code 0xC0000005 (access violation)`).
    pub status: Option<RealExitCode>,
    /// The runtime printed its complete shutdown summary: a non-zero code is then a status, not
    /// a crash (`is_shutdown_summary`, src/runtime.c).
    pub shutdown_complete: bool,
}

/// Whether the game gets a process group of its own.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Group {
    /// PLAY: its own group (a job on Windows); STOP ends it with everything it started.
    Own,
    /// `--play`: the caller's group, no job; Ctrl+C reaches the game.
    Caller,
}

/// What `spawn_game` starts and how.
pub struct Launch<'a> {
    pub command: &'a [String],
    pub cwd: &'a Path,
    /// Exactly the environment of the game.
    pub env: &'a IndexMap<String, String>,
    pub run_log: RunLog,
    /// The language of the exit advice written to the run log.
    pub lang: &'a str,
    pub group: Group,
}

#[derive(Debug, thiserror::Error)]
pub enum LaunchError {
    #[error("the command is empty")]
    EmptyCommand,
    #[error("could not start the game: {0}")]
    Spawn(#[from] std::io::Error),
}

/// The exit code of a process; on Linux one ended by a signal N gives `-N`, as Python's
/// `Popen.returncode`.
pub fn returncode(status: ExitStatus) -> i32 {
    #[cfg(unix)]
    {
        use std::os::unix::process::ExitStatusExt;
        status
            .code()
            .unwrap_or_else(|| -status.signal().unwrap_or(1))
    }
    #[cfg(not(unix))]
    {
        status.code().unwrap_or(-1)
    }
}

/// A running game: its events and the means to stop it.
pub struct GameHandle {
    pub pid: u32,
    pub events: Receiver<GameEvent>,
    job: platform::Job,
    /// STOP was pressed: its non-zero exit is not a crash.
    pub stop_requested: bool,
}

impl GameHandle {
    /// Stops the game and everything it started.
    pub fn terminate(&mut self) {
        self.job.terminate();
    }

    /// Releases the job control resources; the game keeps running if it was not terminated.
    pub fn close(&mut self) {
        self.job.close();
    }
}

/// The file in the port folder that prepares and starts the game: `run.sh` on Linux and macOS,
/// `run.py` on Windows (no bash there).
pub fn runner_file(windows: bool) -> &'static str {
    if windows {
        "run.py"
    } else {
        "run.sh"
    }
}

/// The command PLAY runs from the port folder, or `None` without its runner. Linux and macOS:
/// `bash run.sh`. Windows: `run.py` with the Python the package ships (`python/python.exe`), or
/// in a source checkout the `python` found on PATH; `-u` so the log shows each line at once.
pub fn port_command(port_dir: &Path, windows: bool) -> Option<Vec<String>> {
    let runner = port_dir.join(runner_file(windows));
    if !runner.is_file() {
        return None;
    }
    let runner = runner.to_string_lossy().into_owned();
    if !windows {
        return Some(vec!["bash".to_string(), runner]);
    }
    let shipped = port_dir.join("python").join("python.exe");
    let python = if shipped.is_file() {
        shipped.to_string_lossy().into_owned()
    } else {
        "python".to_string()
    };
    Some(vec![python, "-u".to_string(), runner])
}

/// Starts the game with stdin closed and stdout and stderr merged into one pipe. A thread reads
/// that pipe and sends the events; it writes the run log, and when the game fails after printing
/// a line with a known cause it adds the advice for it to the log. The run log is finished on
/// every way out, so its journal always ends with the exit.
pub fn spawn_game(launch: Launch<'_>) -> Result<GameHandle, LaunchError> {
    let Launch {
        command,
        cwd,
        env,
        run_log,
        lang,
        group,
    } = launch;
    let lang = lang.to_string();
    let (program, args) = command.split_first().ok_or(LaunchError::EmptyCommand)?;
    let (reader, writer) = std::io::pipe()?;
    let mut cmd = Command::new(program);
    cmd.args(args)
        .current_dir(cwd)
        .env_clear()
        .envs(env)
        .stdin(Stdio::null())
        .stdout(Stdio::from(writer.try_clone()?))
        .stderr(Stdio::from(writer));
    match group {
        Group::Own => platform::prepare(&mut cmd),
        Group::Caller => platform::hide_window(&mut cmd),
    }
    // `cmd` owns the writer ends; dropping it after the spawn closes them in this process, so the
    // reader sees EOF once the child and any descendant holding the pipe are gone.
    let child = cmd.spawn();
    drop(cmd);
    let mut child = child?;
    let pid = child.id();
    let job = match group {
        Group::Own => platform::Job::attach(&child),
        Group::Caller => platform::Job::none(),
    };
    let (tx, events) = channel();
    std::thread::spawn(move || {
        let mut run_log = run_log;
        let mut reader = BufReader::new(reader);
        let mut buf = Vec::new();
        let mut hint = None;
        let mut status = None;
        let mut shutdown_complete = false;
        loop {
            buf.clear();
            match reader.by_ref().take(MAX_CHUNK).read_until(b'\n', &mut buf) {
                Ok(0) | Err(_) => break,
                Ok(_) => {}
            }
            let text = String::from_utf8_lossy(&buf).into_owned();
            run_log.write(&text);
            hint = exit_hint(&text).or(hint);
            status = parse_exit_status(&text).or(status);
            shutdown_complete = is_shutdown_summary(&text) || shutdown_complete;
            let _ = tx.send(GameEvent::Output(text));
        }
        let status_code = child.wait().map(returncode).ok();
        let code = status_code.unwrap_or(-1);
        let advice = hint
            .filter(|_| code != 0)
            .map(|hint| tr(&lang, hint.text_en()));
        run_log.finish_with_status(status_code, advice.as_deref(), status.as_ref());
        let _ = tx.send(GameEvent::Exited(Exit {
            code,
            hint,
            status,
            shutdown_complete,
        }));
    });
    Ok(GameHandle {
        pid,
        events,
        job,
        stop_requested: false,
    })
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod port_command_tests {
    use super::*;

    #[test]
    fn linux_runs_run_sh_and_windows_run_py() {
        let dir = tempfile::tempdir().unwrap();
        let port = dir.path();
        assert_eq!(port_command(port, false), None);
        assert_eq!(port_command(port, true), None);
        std::fs::write(port.join("run.sh"), b"").unwrap();
        let sh = port.join("run.sh").to_string_lossy().into_owned();
        assert_eq!(
            port_command(port, false),
            Some(vec!["bash".to_string(), sh])
        );
        assert_eq!(port_command(port, true), None); // Windows needs run.py
        std::fs::write(port.join("run.py"), b"").unwrap();
        let py = port.join("run.py").to_string_lossy().into_owned();
        assert_eq!(
            port_command(port, true),
            Some(vec!["python".to_string(), "-u".to_string(), py.clone()])
        );
        std::fs::create_dir_all(port.join("python")).unwrap();
        std::fs::write(port.join("python").join("python.exe"), b"").unwrap();
        let shipped = port
            .join("python")
            .join("python.exe")
            .to_string_lossy()
            .into_owned();
        assert_eq!(
            port_command(port, true),
            Some(vec![shipped, "-u".to_string(), py])
        );
        assert_eq!(runner_file(false), "run.sh");
        assert_eq!(runner_file(true), "run.py");
    }
}
