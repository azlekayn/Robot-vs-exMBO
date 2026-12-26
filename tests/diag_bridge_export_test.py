#!/usr/bin/env python3
"""Static Windows diag-bridge/export parity check.

The Windows network module (exmbonet.dll) may not leave a diag entry point undefined: a PE DLL
must resolve every symbol it calls, while ELF tolerates the same undefined symbol. This test
derives the symbols the module actually references, classifies the Linux-only ones explicitly,
and requires each Windows symbol to have all three halves:

  * an EXMBO_DIAG_EXPORT declaration in gpu/shim/sanctuary_net_diag.h,
  * an extern "C" definition in gpu/shim/sanctuary_net_diag.cpp,
  * an extern "C" Resolve<Fn> bridge in gpu/bbnet/shadps4/shadnet/diag_bridge_win.cpp.

The runtime_* functions of the exe (src/*.h) the module calls need the same: an EXMBO_HOST_EXPORT
declaration, a defining file that sets EXMBO_HOST_BUILD, and a bridge. The desync check had a bridge
but no export (silently off on Windows up to rc13); exact FP had neither (rc14 did not link).

It is intentionally source-static (no build, no network). A newly referenced diag symbol fails
the test until its export and Windows bridge are added, which is what the battle_active link
failure required.
"""

from __future__ import annotations

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
HEADER = ROOT / "gpu/shim/sanctuary_net_diag.h"
CORE = ROOT / "gpu/shim/sanctuary_net_diag.cpp"
BRIDGE = ROOT / "gpu/bbnet/shadps4/shadnet/diag_bridge_win.cpp"
NET_SRC = ROOT / "gpu/bbnet"

# Windows-required diag entry points referenced by the exmbonet sources. Keep this list equal to
# the actual module references (minus LINUX_ONLY below); do not add backend/server-only functions.
REQUIRED = {
    "sanctuary_net_diag_alias",
    "sanctuary_net_diag_battle_active",
    "sanctuary_net_diag_battle_frame",
    "sanctuary_net_diag_enabled",
    "sanctuary_net_diag_event",
    "sanctuary_net_diag_input_net_recv",
    "sanctuary_net_diag_input_net_send",
    "sanctuary_net_diag_local_seat",
    "sanctuary_net_diag_peer_event",
    "sanctuary_net_diag_peer_sample",
}

# The only diag call the module makes behind #ifndef _WIN32 (bbnet_glue.cpp, dladdr): it is not
# a Windows bridge requirement. If this changes, classify the new symbol deliberately.
LINUX_ONLY = {"sanctuary_net_diag_note_module"}

# runtime_* functions of the exe the module calls: name -> (declaring header, defining file).
HOST_API = ROOT / "src/runtime_host_api.h"
DESYNC = ROOT / "src/runtime_desync_check.h"
HOST = {
    "runtime_deterministic_fp": (HOST_API, ROOT / "src/probe.c"),
    "runtime_deterministic_fp_reason": (HOST_API, ROOT / "src/probe.c"),
    **{
        f"runtime_desync_{name}": (DESYNC, ROOT / "src/runtime_desync_check.c")
        for name in ("check_enabled", "tx_next", "rx", "note_drop", "note_unchecked",
                     "note_no_roster")
    },
}
# In an inline class of include/core/libraries/kernel/threads.h that the Windows DLL does not use.
HOST_LINUX_ONLY = {"runtime_thread_attach_host"}
HOST_CALL_RE = re.compile(r"(?<![\w:])runtime_[a-z0-9_]+(?=\s*\()")

TOKEN_RE = re.compile(r"\bsanctuary_net_diag_[a-z0-9_]+\b")


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    return re.sub(r"//[^\n]*", "", text)


def normalize(text: str) -> str:
    return re.sub(r"\s+", " ", text).strip()


def has_export_declaration(header: str, symbol: str) -> bool:
    pattern = r"EXMBO_DIAG_EXPORT\s+[^;]*\b" + re.escape(symbol) + r"\s*\([^;]*\)\s*;"
    return re.search(pattern, normalize(header)) is not None


def has_c_definition(text: str, symbol: str) -> bool:
    pattern = (
        r'extern\s+"C"\s+[^;{}]*\b'
        + re.escape(symbol)
        + r"\s*\([^;{}]*\)\s*\{"
    )
    return re.search(pattern, normalize(text)) is not None


def has_bridge(text: str, symbol: str) -> bool:
    if not has_c_definition(text, symbol):
        return False
    return f'Resolve<Fn>("{symbol}")' in text


def host_errors(bridge: str) -> list[str]:
    errors: list[str] = []
    called: set[str] = set()
    for path in NET_SRC.rglob("*"):
        if path.suffix in (".cpp", ".h") and path.name != BRIDGE.name and "server" not in path.parts:
            called.update(HOST_CALL_RE.findall(strip_comments(path.read_text(encoding="utf-8"))))
    if called != set(HOST) | HOST_LINUX_ONLY:
        errors.append("runtime_* calls of exmbonet differ from HOST: "
                      + ", ".join(sorted(called ^ (set(HOST) | HOST_LINUX_ONLY))))
    for symbol, (header, source) in sorted(HOST.items()):
        declaration = r"EXMBO_HOST_EXPORT\s+[^;]*\b" + symbol + r"\s*\([^;]*\)\s*;"
        if not re.search(declaration, normalize(header.read_text(encoding="utf-8"))):
            errors.append(f"{symbol}: missing EXMBO_HOST_EXPORT declaration in {header}")
        text = source.read_text(encoding="utf-8")
        build, include = text.find("#define EXMBO_HOST_BUILD"), text.find(f'#include "{header.name}"')
        if not 0 <= build < include:
            errors.append(f"{source}: EXMBO_HOST_BUILD must be defined before {header.name}")
        if not has_bridge(bridge, symbol):
            errors.append(f"{symbol}: missing extern \"C\" Resolve<Fn> bridge in {BRIDGE}")
    return errors


def main() -> int:
    header = HEADER.read_text(encoding="utf-8")
    core = CORE.read_text(encoding="utf-8")
    bridge = BRIDGE.read_text(encoding="utf-8")

    referenced: set[str] = set()
    for path in NET_SRC.rglob("*"):
        if path.suffix not in (".cpp", ".h") or path.name == BRIDGE.name:
            continue
        referenced.update(TOKEN_RE.findall(strip_comments(path.read_text(encoding="utf-8"))))

    errors = host_errors(bridge)
    unexpected = referenced - REQUIRED - LINUX_ONLY
    if unexpected:
        errors.append(
            "unclassified exmbonet diag references (add export+bridge or a reviewed LINUX_ONLY "
            "entry): " + ", ".join(sorted(unexpected))
        )
    missing_required = REQUIRED - referenced
    if missing_required:
        errors.append(
            "REQUIRED symbol is not referenced by exmbonet (stale manifest): "
            + ", ".join(sorted(missing_required))
        )

    for symbol in sorted(REQUIRED):
        if not has_export_declaration(header, symbol):
            errors.append(f"{symbol}: missing EXMBO_DIAG_EXPORT declaration in {HEADER}")
        if not has_c_definition(core, symbol):
            errors.append(f"{symbol}: missing extern \"C\" definition in {CORE}")
        if not has_bridge(bridge, symbol):
            errors.append(f"{symbol}: missing extern \"C\" Resolve<Fn> bridge in {BRIDGE}")

    # Exact signature at the point that failed the Windows link. The type is int(void); the
    # fallback in the bridge is 0 ("not active"), matching enabled/low-risk defaults.
    exact = "int sanctuary_net_diag_battle_active(void)"
    if f"EXMBO_DIAG_EXPORT {exact};" not in normalize(header):
        errors.append(f"battle_active: header is not exactly 'EXMBO_DIAG_EXPORT {exact};'")
    if f'extern "C" {exact} {{' not in normalize(core):
        errors.append(f"battle_active: core definition is not exactly 'extern \"C\" {exact} {{'")
    if f'extern "C" {exact} {{' not in normalize(bridge):
        errors.append(f"battle_active: bridge definition is not exactly 'extern \"C\" {exact} {{'")
    if 'return fn ? fn() : 0;' not in bridge:
        errors.append("battle_active: bridge fallback is not 0 (missing export means not active)")

    if errors:
        for error in errors:
            print(f"FAIL: {error}", file=sys.stderr)
        return 1

    print(
        f"diag bridge/export parity: PASS ({len(REQUIRED)} diag and {len(HOST)} runtime Windows symbols, "
        f"{len(LINUX_ONLY)} Linux-only)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
