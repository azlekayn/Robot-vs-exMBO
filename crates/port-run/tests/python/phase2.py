#!/usr/bin/env python3
"""Equivalence-test driver for the phase-2 Python implementations (`boot_linked`, `patches`).

Test-only, never shipped. Prints the same JSON/files the Rust step does and lets the original
exception escape so the harness can compare the failure class.

Usage: phase2.py <repo> <module> <command> [args...]
"""
import hashlib
import json
import struct
import sys
from pathlib import Path

repo = Path(sys.argv[1]).resolve()
sys.path.insert(0, str(repo / "scripts"))
module, command, *args = sys.argv[2:]


def emit(value):
    print(json.dumps(value, indent=2))


def flag(args, name, default=None):
    if name in args:
        index = args.index(name)
        return args[index + 1]
    return default


def positional(args):
    out, index = [], 0
    while index < len(args):
        if args[index].startswith("--"):
            index += 2
        else:
            out.append(args[index])
            index += 1
    return out


if module == "boot_linked":
    import boot_linked

    if command == "summary":
        linked = boot_linked.read_file(Path(positional(args)[0]))
        layout = linked.layout
        bindings = b"".join(struct.pack("<3Q", *row) for row in linked.bindings)
        names = "\0".join(linked.names).encode()
        emit({
            "version": layout.version,
            "magic": linked.magic.decode("ascii").rstrip("\0"),
            "size": layout.size,
            "entry": layout.entry,
            "nsegments": layout.nsegments,
            "nrelocs": layout.nrelocs,
            "nimports": layout.nimports,
            "flags": layout.flags,
            "procparam": layout.procparam,
            "tls": list(layout.tls),
            "unwind": None if layout.unwind is None else list(layout.unwind),
            "modules": [list(row) for row in linked.modules],
            "nbindings": layout.nbindings,
            "bindings_sha256": hashlib.sha256(bindings).hexdigest(),
            "segments": [list(row) for row in linked.segments],
            "names_sha256": hashlib.sha256(names).hexdigest(),
            "image_sha256": hashlib.sha256(linked.image).hexdigest(),
            "image_size": len(linked.image),
        })
    else:
        raise SystemExit(f"unknown boot_linked command {command}")

elif module == "patches":
    import patches

    if command == "compile":
        xml = Path(flag(args, "--xml"))
        elf = Path(flag(args, "--elf"))
        out = Path(flag(args, "--out"))
        names = flag(args, "--names").split(";")
        app_version = flag(args, "--app-version")
        source = elf.read_bytes()
        image = patches.eboot_image(source)
        segments = patches.eboot_segments(source)
        skipped = {}
        writes = patches.compile_patches(xml, names, app_version, segments, image, skipped)
        out.mkdir(parents=True, exist_ok=True)
        patches.write_patches(out, writes)
        patched = bytearray(image)
        for offset, data in writes:
            patched[offset:offset + len(data)] = data
        (out / "patched.bin").write_bytes(bytes(patched))
        (out / "skipped.json").write_text(json.dumps(skipped, indent=2) + "\n", encoding="utf-8")
    else:
        raise SystemExit(f"unknown patches command {command}")

else:
    raise SystemExit(f"unknown module {module}")
