//! `scripts/boot_linked.py`: the shared G3PROBE5/G3PROBE6/G3PROBE7 reader, exposed as a step so the
//! equivalence harness can compare its parse of the real linked image with Python's.
//!
//! The library is `port_core::boot_linked`; this file only turns it into a deterministic JSON
//! summary (`--emit-json`, the default) for the harness.

use std::ffi::OsString;
use std::path::{Path, PathBuf};

use serde_json::json;
use sha2::{Digest, Sha256};

use crate::error::{Error, Result};

pub const STEP: &str = "boot-linked";

fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|byte| format!("{byte:02x}")).collect()
}

fn summary(path: &Path) -> Result<serde_json::Value> {
    let linked =
        crate::boot_linked::read_file(path).map_err(|error| Error::message(error.to_string()))?;
    let layout = &linked.layout;
    let mut bindings = Vec::new();
    for row in &linked.bindings {
        for value in row {
            bindings.extend_from_slice(&value.to_le_bytes());
        }
    }
    let names = linked.names.join("\0");
    Ok(json!({
        "version": layout.version(),
        "magic": String::from_utf8_lossy(&layout.magic).trim_end_matches('\0'),
        "size": layout.size,
        "entry": layout.entry,
        "nsegments": layout.nsegments,
        "nrelocs": layout.nrelocs,
        "nimports": layout.nimports,
        "flags": layout.flags,
        "procparam": layout.procparam,
        "tls": layout.tls,
        "unwind": layout.unwind,
        "dt_fini": layout.dt_fini,
        "modules": layout.modules,
        "nbindings": layout.nbindings,
        "bindings_sha256": hex(&Sha256::digest(&bindings)),
        "segments": linked.segments,
        "names_sha256": hex(&Sha256::digest(names.as_bytes())),
        "image_sha256": hex(&Sha256::digest(&linked.image)),
        "image_size": linked.image.len(),
    }))
}

fn parse_args(args: &[OsString]) -> Result<PathBuf> {
    let mut file = None;
    for arg in args {
        let text = arg.to_string_lossy();
        if text == "--json" || text == "--emit-json" {
            continue;
        }
        if text.starts_with("--") {
            return Err(Error::usage(format!("unrecognized argument {text}")));
        }
        if file.is_some() {
            return Err(Error::usage("only one linked image is read"));
        }
        file = Some(PathBuf::from(arg));
    }
    file.ok_or_else(|| Error::usage("the linked image is required"))
}

pub fn run(args: &[OsString]) -> Result<()> {
    let file = parse_args(args)?;
    let value = summary(&file)?;
    let text = serde_json::to_string_pretty(&value)?;
    println!("{text}");
    Ok(())
}

pub fn usage() -> &'static str {
    "boot-linked <file>"
}
