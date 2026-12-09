//! The Rust port of the Robot vs exMBO runtime Python steps.
//!
//! `steps/` holds one module per ported `scripts/*.py` piece; `harness` runs the Python and Rust
//! implementations on the same inputs and compares them. Nothing here depends on the GUI crate.
//!
//! Adding a step:
//! 1. `src/steps/<name>.rs` with `pub const STEP`, `pub fn run(&[OsString])`, `pub fn usage()`.
//! 2. register the module and its `STEP` in `src/steps/mod.rs`.
//! 3. add an equivalence case under `crates/port-run/tests/` (see `tests/equivalence_*.rs`).

pub mod boot_linked;
pub mod discord_presence;
pub mod env;
pub mod error;
pub mod game_files;
pub mod harness;
pub mod io;
pub mod link;
pub mod link_boot;
pub mod link_libc;
pub mod link_module;
pub mod link_modules;
pub mod patches;
pub mod py;
pub mod self_format;
pub mod sfo;
pub mod steps;

pub use error::{Error, Result};
