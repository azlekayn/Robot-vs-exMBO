//! `scripts/content_profile.py`: explicit offline AppContent metadata from `param.sfo`.
//!
//! SKU is a probe setting, not a licence check. Outputs `content.bin` (`G3CONT01`) and
//! `content-profile.json` byte for byte as the Python script writes them.

use std::ffi::OsString;
use std::path::{Path, PathBuf};

use serde_json::json;

use crate::error::{Error, Result};
use crate::py;
use crate::sfo;

pub const STEP: &str = "content-profile";

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Sku {
    Full,
    Trial,
}

impl Sku {
    fn code(self) -> u32 {
        match self {
            Self::Full => 3,
            Self::Trial => 1,
        }
    }

    fn name(self) -> &'static str {
        match self {
            Self::Full => "full",
            Self::Trial => "trial",
        }
    }
}

/// `content_profile.prepare(game, out, sku)`.
pub fn prepare(game: &Path, out: &Path, sku: Sku) -> Result<()> {
    let values = match sfo::load(&crate::game_files::file(game, "sce_sys/param.sfo")) {
        Ok(Ok(values)) => values,
        Ok(Err(error)) => return Err(Error::message(error.python_message())),
        Err(error) => return Err(error.into()),
    };
    let mut params = Vec::with_capacity(4);
    for index in 1..=4 {
        let value = match values.get(&format!("USER_DEFINED_PARAM_{index}")) {
            None => 0,
            Some(sfo::SfoValue::Int(value)) => *value,
            Some(sfo::SfoValue::Text(_)) => {
                return Err(Error::message("invalid user-defined parameter"));
            }
        };
        params.push(value);
    }
    let title_id = values.text("TITLE_ID");
    let profile = json!({
        "title_id": title_id,
        "sku": sku.name(),
        "sku_source": "explicit probe setting",
        "user_params": params,
        "mounted_addons": [],
        "boot_attr": 0,
    });
    std::fs::create_dir_all(out)?;
    let mut content = Vec::with_capacity(28);
    content.extend_from_slice(b"G3CONT01");
    content.extend_from_slice(&sku.code().to_le_bytes());
    for value in &params {
        content.extend_from_slice(&value.to_le_bytes());
    }
    std::fs::write(out.join("content.bin"), &content)?;
    let mut text = py::json_indent2(&profile);
    text.push('\n');
    crate::io::write_text(&out.join("content-profile.json"), &text)?;
    println!(
        "AppContent profile: SKU={} (probe setting), user params={}, mounted add-ons=0",
        sku.name(),
        py::repr_list(&params)
    );
    Ok(())
}

struct Args {
    game: PathBuf,
    out: PathBuf,
    sku: Sku,
}

fn parse_args(args: &[OsString]) -> Result<Args> {
    let mut game = None;
    let mut out = None;
    let mut sku = Sku::Full;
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
            "--sku" => {
                let Some(value) = iter.next() else {
                    return Err(Error::usage("--sku needs full or trial"));
                };
                sku = match value.to_string_lossy().as_ref() {
                    "full" => Sku::Full,
                    "trial" => Sku::Trial,
                    other => return Err(Error::usage(format!("invalid choice: {other:?}"))),
                };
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
    let Some(game) = game else {
        return Err(Error::usage("the game folder is required"));
    };
    // The Python default is the repository's `out/`, which the port must never write during
    // validation; the caller always passes `--out` (run.py does).
    let Some(out) = out else {
        return Err(Error::usage(
            "--out is required (the port never writes the repository's out/)",
        ));
    };
    Ok(Args { game, out, sku })
}

pub fn run(args: &[OsString]) -> Result<()> {
    let args = parse_args(args)?;
    prepare(&args.game, &args.out, args.sku)
}

pub fn usage() -> &'static str {
    "content-profile <game> --out <dir> [--sku full|trial]"
}

#[cfg(test)]
#[allow(clippy::unwrap_used)]
mod tests {
    use super::*;

    #[test]
    fn writes_the_28_byte_table_and_json() {
        let dir = tempfile::tempdir().unwrap();
        let game = dir.path().join("game");
        std::fs::create_dir_all(game.join("sce_sys")).unwrap();
        std::fs::write(game.join("sce_sys/param.sfo"), crate::sfo::sample_sfo()).unwrap();
        let out = dir.path().join("out");
        prepare(&game, &out, Sku::Full).unwrap();
        let content = std::fs::read(out.join("content.bin")).unwrap();
        assert_eq!(&content[..8], b"G3CONT01");
        assert_eq!(u32::from_le_bytes(content[8..12].try_into().unwrap()), 3);
        assert_eq!(u32::from_le_bytes(content[12..16].try_into().unwrap()), 7);
        let json = std::fs::read_to_string(out.join("content-profile.json"))
            .unwrap()
            .replace("\r\n", "\n");
        assert!(json.ends_with('\n'));
        assert!(json.contains("\"title_id\": \"CUSA18758\""));
        assert!(json.contains("\"user_params\": [\n    7,\n    0,\n    0,\n    0\n  ]"));
    }

    #[test]
    fn a_missing_sfo_fails_like_python() {
        let dir = tempfile::tempdir().unwrap();
        let error =
            prepare(&dir.path().join("game"), &dir.path().join("out"), Sku::Full).unwrap_err();
        assert_eq!(error.exit_code(), 1);
    }
}
