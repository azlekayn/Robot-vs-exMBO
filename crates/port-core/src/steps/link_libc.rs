//! `scripts/link_libc.py`: link the game's libc into `boot-libc.bin` (G3PROBE4) and
//! `libc-link.json`. The library is `port_core::link_libc`.

use std::ffi::OsString;
use std::path::PathBuf;

use crate::error::{Error, Result};

pub const STEP: &str = "link-libc";

struct Args {
    game: PathBuf,
    out: PathBuf,
}

fn parse_args(args: &[OsString]) -> Result<Args> {
    let mut game = None;
    let mut out = None;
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
    })
}

pub fn run(args: &[OsString]) -> Result<()> {
    let args = parse_args(args)?;
    let summary = crate::link_libc::link(&args.game, &args.out)
        .map_err(|error| Error::message(error.to_string()))?;
    println!("{summary}");
    Ok(())
}

pub fn usage() -> &'static str {
    "link-libc <game> --out <dir>"
}
