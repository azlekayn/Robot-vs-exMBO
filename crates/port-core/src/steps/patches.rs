//! `scripts/patches.py`: compile the selected shadPS4/GoldHEN XML patches into `patches.bin` and
//! `patch_status.json` (the library is `port_core::patches`).
//!
//! Two entry points:
//! - the run.py-compatible form: `patches --out <dir> [--game-dir <dir>] [--patches-dir ...]`;
//! - `patches compile --xml <file> --elf <eboot.elf> --out <dir> --names "A;B"` for the
//!   equivalence harness (the same direct compile the Python tests use).

use std::ffi::OsString;
use std::path::PathBuf;

use serde_json::{Map, Value};

use crate::env;
use crate::error::{Error, Result};

pub const STEP: &str = "patches";

fn map_error(error: crate::patches::PatchError) -> Error {
    Error::message(error.to_string())
}

struct RuntimeArgs {
    out: PathBuf,
    game: PathBuf,
    port: PathBuf,
    patches_dir: Option<PathBuf>,
    patches_config: Option<PathBuf>,
    mod_patches: Vec<PathBuf>,
    extra: String,
    patches_only: bool,
}

fn take(iter: &mut std::slice::Iter<'_, OsString>, flag: &str) -> Result<PathBuf> {
    let Some(value) = iter.next() else {
        return Err(Error::usage(format!("{flag} needs a value")));
    };
    Ok(PathBuf::from(value))
}

fn runtime_args(args: &[OsString]) -> Result<RuntimeArgs> {
    let mut out = None;
    let mut game = None;
    let mut port = None;
    let mut patches_dir = None;
    let mut patches_config = None;
    let mut mod_patches = Vec::new();
    let mut extra = String::new();
    let mut patches_only = env::get(env::PATCHES_ONLY).as_deref() == Some("1");
    let mut iter = args.iter();
    while let Some(arg) = iter.next() {
        let text = arg.to_string_lossy();
        match text.as_ref() {
            "--out" => out = Some(take(&mut iter, "--out")?),
            "--game-dir" => game = Some(take(&mut iter, "--game-dir")?),
            "--port-dir" => port = Some(take(&mut iter, "--port-dir")?),
            "--patches-dir" => patches_dir = Some(take(&mut iter, "--patches-dir")?),
            "--patches-config" => patches_config = Some(take(&mut iter, "--patches-config")?),
            "--mod-patches" => mod_patches.push(take(&mut iter, "--mod-patches")?),
            "--extra" => {
                let Some(value) = iter.next() else {
                    return Err(Error::usage("--extra needs a value"));
                };
                extra = value.to_string_lossy().into_owned();
            }
            "--patches-only" => patches_only = true,
            other if other.starts_with("--") => {
                return Err(Error::usage(format!("unrecognized argument {other}")));
            }
            other => return Err(Error::usage(format!("unexpected argument {other}"))),
        }
    }
    let Some(out) = out else {
        return Err(Error::usage(
            "--out is required (the port never writes the repository's out/)",
        ));
    };
    let game = game.unwrap_or_else(|| {
        env::get(env::GAME_DIR)
            .map(PathBuf::from)
            .unwrap_or_else(|| PathBuf::from("../CUSA18683"))
    });
    let port = match port {
        Some(port) => port,
        None => std::env::current_dir()?,
    };
    Ok(RuntimeArgs {
        out,
        game,
        port,
        patches_dir,
        patches_config,
        mod_patches,
        extra,
        patches_only,
    })
}

struct CompileArgs {
    xml: PathBuf,
    elf: PathBuf,
    out: PathBuf,
    names: Vec<String>,
    app_version: Option<String>,
}

fn compile_args(args: &[OsString]) -> Result<CompileArgs> {
    let mut xml = None;
    let mut elf = None;
    let mut out = None;
    let mut names = None;
    let mut app_version = None;
    let mut iter = args.iter();
    while let Some(arg) = iter.next() {
        let text = arg.to_string_lossy();
        match text.as_ref() {
            "--xml" => xml = Some(take(&mut iter, "--xml")?),
            "--elf" => elf = Some(take(&mut iter, "--elf")?),
            "--out" => out = Some(take(&mut iter, "--out")?),
            "--names" => {
                let value = take(&mut iter, "--names")?;
                names = Some(
                    value
                        .to_string_lossy()
                        .split(';')
                        .filter(|name| !name.is_empty())
                        .map(str::to_string)
                        .collect(),
                );
            }
            "--app-version" => {
                let value = take(&mut iter, "--app-version")?;
                app_version = Some(value.to_string_lossy().into_owned());
            }
            other => return Err(Error::usage(format!("unrecognized argument {other}"))),
        }
    }
    Ok(CompileArgs {
        xml: xml.ok_or_else(|| Error::usage("--xml is required"))?,
        elf: elf.ok_or_else(|| Error::usage("--elf is required"))?,
        out: out.ok_or_else(|| Error::usage("--out is required"))?,
        names: names.ok_or_else(|| Error::usage("--names is required"))?,
        app_version,
    })
}

fn compile(args: &CompileArgs) -> Result<()> {
    let elf = std::fs::read(&args.elf)?;
    let parsed = crate::patches::parse_eboot_elf(&elf).map_err(map_error)?;
    let mut skipped = Vec::new();
    let writes = crate::patches::compile_patches(
        &args.xml,
        &args.names,
        args.app_version.as_deref(),
        &parsed.segments,
        Some(&parsed.image),
        Some(&mut skipped),
    )
    .map_err(map_error)?;
    crate::patches::write_patches(&args.out, &writes).map_err(map_error)?;
    let mut patched = parsed.image;
    for (offset, data) in &writes {
        if let Some(target) = patched.get_mut(*offset..*offset + data.len()) {
            target.copy_from_slice(data);
        }
    }
    std::fs::write(args.out.join("patched.bin"), &patched)?;
    let mut object = Map::new();
    for (name, reason) in skipped {
        object.insert(name, Value::String(reason));
    }
    let mut text = serde_json::to_string_pretty(&Value::Object(object))?;
    text.push('\n');
    crate::io::write_text(&args.out.join("skipped.json"), &text)?;
    Ok(())
}

fn runtime(args: RuntimeArgs) -> Result<()> {
    let report = crate::patches::run(&crate::patches::RunRequest {
        out_dir: &args.out,
        game_dir: &args.game,
        port_dir: &args.port,
        patches_dir: args.patches_dir.as_deref(),
        patches_config: args.patches_config.as_deref(),
        mod_patches: &args.mod_patches,
        extra: &args.extra,
        patches_only: args.patches_only,
    })
    .map_err(map_error)?;
    for line in report.log {
        println!("{line}");
    }
    Ok(())
}

pub fn run(args: &[OsString]) -> Result<()> {
    if args.first().and_then(|arg| arg.to_str()) == Some("compile") {
        return compile(&compile_args(&args[1..])?);
    }
    runtime(runtime_args(args)?)
}

pub fn usage() -> &'static str {
    "patches --out <dir> [--game-dir <dir>] [--patches-dir <dir>] [--patches-config <json>] [--mod-patches <xml>]... [--extra <names>] [--patches-only] [--port-dir <dir>]\n       patches compile --xml <file> --elf <eboot.elf> --out <dir> --names <A;B> [--app-version <ver>]"
}

#[cfg(test)]
#[allow(clippy::unwrap_used, clippy::expect_used)]
mod tests {
    use super::*;

    #[test]
    fn compile_writes_patches_and_the_skip_report() {
        let dir = tempfile::tempdir().unwrap();
        let xml = dir.path().join("patch.xml");
        let elf = dir.path().join("eboot.elf");
        let out = dir.path().join("out");
        let image: Vec<u8> = (0..0x2000u32)
            .map(|index| ((index * 37 + 11) & 0xff) as u8)
            .collect();
        let digest = {
            use sha2::{Digest, Sha256};
            Sha256::digest(&image[0x1000..0x1008])
                .iter()
                .map(|byte| format!("{byte:02x}"))
                .collect::<String>()
        };
        std::fs::write(
            &xml,
            format!(
                "<Patch><Metadata Name=\"A\" AppVer=\"01.15\"><PatchList><Line Type=\"bytes\" \
                 Address=\"0x401004\" Value=\"9090\" At=\"4\" OrigLen=\"8\" \
                 OrigHash=\"sha256:{digest}\"/></PatchList></Metadata></Patch>"
            ),
        )
        .unwrap();
        let mut header = vec![0u8; 120];
        header[..4].copy_from_slice(b"\x7fELF");
        header[4] = 2;
        header[5] = 1;
        header[6] = 1;
        header[16..18].copy_from_slice(&2u16.to_le_bytes());
        header[18..20].copy_from_slice(&62u16.to_le_bytes());
        header[20..24].copy_from_slice(&1u32.to_le_bytes());
        header[32..40].copy_from_slice(&64u64.to_le_bytes());
        header[52..54].copy_from_slice(&64u16.to_le_bytes());
        header[54..56].copy_from_slice(&56u16.to_le_bytes());
        header[56..58].copy_from_slice(&1u16.to_le_bytes());
        header[64..68].copy_from_slice(&1u32.to_le_bytes());
        header[68..72].copy_from_slice(&5u32.to_le_bytes());
        header[72..80].copy_from_slice(&120u64.to_le_bytes());
        header[96..104].copy_from_slice(&(image.len() as u64).to_le_bytes());
        header[104..112].copy_from_slice(&(image.len() as u64).to_le_bytes());
        header.extend_from_slice(&image);
        std::fs::write(&elf, &header).unwrap();
        let args = vec![
            OsString::from("compile"),
            OsString::from("--xml"),
            xml.clone().into_os_string(),
            OsString::from("--elf"),
            elf.clone().into_os_string(),
            OsString::from("--out"),
            out.clone().into_os_string(),
            OsString::from("--names"),
            OsString::from("A"),
        ];
        run(&args).unwrap();
        assert_eq!(
            std::fs::read(out.join("patches.bin")).unwrap()[..8],
            *b"G3PATCH2"
        );
        assert_eq!(
            std::fs::read_to_string(out.join("skipped.json"))
                .unwrap()
                .replace("\r\n", "\n"),
            "{}\n"
        );
    }
}
