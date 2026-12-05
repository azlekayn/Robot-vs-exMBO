//! The step registry: one module per ported Python piece, dispatched by `exmbo-run`.
//!
//! Keep phase 1 modules and phase 2 (`boot_linked`, `patches`) in separate blocks so the patches
//! stay independent; the harness calls each step's CLI, never the module directly.

use std::ffi::OsString;

use crate::error::{Error, Result};

pub mod content_profile;
pub mod function_starts;
pub mod game_profiles;
pub mod game_update;
pub mod gamepad;
pub mod graphics_options;
pub mod guest_memory;
pub mod isa_rewrite;
pub mod mods;
pub mod prepare;
pub mod save_backup;

// Phase 2 (worker P2) and phase 4 link steps.
pub mod boot_linked;
pub mod link_libc;
pub mod link_modules;
pub mod patches;

/// The step names `exmbo-run --list` prints, in a stable order.
pub const STEPS: &[&str] = &[
    content_profile::STEP,
    function_starts::STEP,
    game_profiles::STEP,
    game_update::STEP,
    gamepad::STEP,
    graphics_options::STEP,
    guest_memory::STEP,
    isa_rewrite::STEP,
    mods::STEP,
    prepare::STEP,
    save_backup::STEP,
    boot_linked::STEP,
    link_libc::STEP,
    link_modules::STEP,
    patches::STEP,
];

pub fn run(step: &str, args: &[OsString]) -> Result<()> {
    match step {
        content_profile::STEP => content_profile::run(args),
        function_starts::STEP => function_starts::run(args),
        game_profiles::STEP => game_profiles::run(args),
        game_update::STEP => game_update::run(args),
        gamepad::STEP => gamepad::run(args),
        graphics_options::STEP => graphics_options::run(args),
        guest_memory::STEP => guest_memory::run(args),
        isa_rewrite::STEP => isa_rewrite::run(args),
        mods::STEP => mods::run(args),
        prepare::STEP => prepare::run(args),
        save_backup::STEP => save_backup::run(args),
        boot_linked::STEP => boot_linked::run(args),
        link_libc::STEP => link_libc::run(args),
        link_modules::STEP => link_modules::run(args),
        patches::STEP => patches::run(args),
        _ => Err(Error::usage(format!("unknown step {step:?}"))),
    }
}

pub fn usage(step: &str) -> Option<&'static str> {
    match step {
        content_profile::STEP => Some(content_profile::usage()),
        function_starts::STEP => Some(function_starts::usage()),
        game_profiles::STEP => Some(game_profiles::usage()),
        game_update::STEP => Some(game_update::usage()),
        gamepad::STEP => Some(gamepad::usage()),
        graphics_options::STEP => Some(graphics_options::usage()),
        guest_memory::STEP => Some(guest_memory::usage()),
        isa_rewrite::STEP => Some(isa_rewrite::usage()),
        mods::STEP => Some(mods::usage()),
        prepare::STEP => Some(prepare::usage()),
        save_backup::STEP => Some(save_backup::usage()),
        boot_linked::STEP => Some(boot_linked::usage()),
        link_libc::STEP => Some(link_libc::usage()),
        link_modules::STEP => Some(link_modules::usage()),
        patches::STEP => Some(patches::usage()),
        _ => None,
    }
}

/// `--help` for the whole runner.
pub fn help() -> String {
    let mut out = String::from("usage: exmbo-run <step> [options]\n\nsteps:\n");
    for step in STEPS {
        out.push_str(&format!("  {step}\n"));
    }
    out.push_str("\nRun `exmbo-run <step> --help` for a step's arguments.\n");
    out
}
