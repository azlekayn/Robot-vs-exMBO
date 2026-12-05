//! The one error type every step returns. Exit codes mirror the Python commands: a failed step
//! is exit 1 (an uncaught exception there), a bad command line is exit 2 (`argparse`).

use std::io;

use thiserror::Error;

#[derive(Debug, Error)]
pub enum Error {
    /// A message the Python implementation would raise as an exception (or print before failing).
    #[error("{0}")]
    Message(String),
    /// A wrong invocation; `port-run` prints the step's usage.
    #[error("{0}")]
    Usage(String),
    #[error(transparent)]
    Io(#[from] io::Error),
    #[error(transparent)]
    Json(#[from] serde_json::Error),
    /// A step already printed its message (an exit-code-only failure, as the Python scripts do).
    #[error("")]
    Printed,
}

pub type Result<T> = std::result::Result<T, Error>;

impl Error {
    pub fn message(text: impl Into<String>) -> Self {
        Self::Message(text.into())
    }

    pub fn usage(text: impl Into<String>) -> Self {
        Self::Usage(text.into())
    }

    pub fn exit_code(&self) -> i32 {
        match self {
            Self::Usage(_) => 2,
            _ => 1,
        }
    }
}
