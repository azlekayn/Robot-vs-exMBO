//! `scripts/link_modules.py`: link the eboot with the game's bundled modules into
//! `boot-linked.bin` (G3PROBE6) and `link.json`. The library is `port_core::link_modules`.

use std::ffi::OsString;
use std::path::PathBuf;

use crate::error::{Error, Result};

pub const STEP: &str = "link-modules";

struct Args {
    game: PathBuf,
    out: PathBuf,
    /// `None`: the Python CLI's default list. `Some([])`: `--modules` with no values.
    modules: Option<Vec<String>>,
}

fn parse_args(args: &[OsString]) -> Result<Args> {
    let mut game = None;
    let mut out = None;
    let mut modules = None;
    let mut iter = args.iter();
    while let Some(arg) = iter.next() {
        let text = arg.to_string_lossy();
        match text.as_ref() {
            "--out" => {
                let Some(value) = iter.next() else {
                    return Err(Error::usage("--out needs a directory"));
                };
                out = Some(PathBuf::from(value));
            }
            "--modules" => {
                let mut list = Vec::new();
                while let Some(value) = iter.clone().next() {
                    if value.to_string_lossy().starts_with("--") {
                        break;
                    }
                    list.push(value.to_string_lossy().into_owned());
                    iter.next();
                }
                modules = Some(list);
            }
            other if other.starts_with("--") => {
                return Err(Error::usage(format!("unrecognized argument {other}")));
            }
            _ => {
                if game.is_some() {
                    return Err(Error::usage("only one game folder is read"));
                }
                game = Some(PathBuf::from(arg));
            }
        }
    }
    Ok(Args {
        game: game.ok_or_else(|| Error::usage("the game folder is required"))?,
        out: out.ok_or_else(|| {
            Error::usage("--out is required (the port never writes the repository's out/)")
        })?,
        modules,
    })
}

pub fn run(args: &[OsString]) -> Result<()> {
    let args = parse_args(args)?;
    let modules = args
        .modules
        .unwrap_or_else(crate::link_modules::default_modules);
    let summary = crate::link_modules::link(&args.game, &args.out, &modules)
        .map_err(|error| Error::message(error.to_string()))?;
    println!("{summary}");
    Ok(())
}

pub fn usage() -> &'static str {
    "link-modules <game> --out <dir> [--modules <name>...]"
}
