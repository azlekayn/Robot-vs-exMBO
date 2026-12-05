#!/usr/bin/env python3
"""Fail the package build on a broken import closure or a leaked development path.

Rules (packaging/windows/README.md, DESIGN §9):
  * No shipped PE may import a shared copy of the pinned network libraries
    (protobuf, abseil, miniupnpc, fmt). Those are linked statically into exmbonet.dll.
  * exmbonet.dll and gvnet-server.exe import nothing beyond Windows system DLLs,
    libc++.dll and libwinpthread-1.dll.
  * Every other import must be a staged DLL or a Windows system DLL. The approved MSYS2
    network-capable media DLLs (libcurl, GnuTLS, libssh, SRT, RTMP, zlib, OpenSSL) are
    explicitly allowed by name; they are network-capable, but they come from the approved
    mirror packages and are outside the pinned online stack.
  * No shipped file may contain /mnt/, .agent-work, or a /home/ path. The one exception is
    the launcher's crash-log redaction template, the literal pair /home/ + /Users/.

  * No test tooling (Wine harness, UPnP driver, fake IGD, golden driver, captures or result
    JSON) may ship. The Wine package gate calls the same check with --test-assets-only.

Usage: python3 -I packaging/windows/check_package.py [--test-assets-only] <staged-tree>
"""

import re
import subprocess
import sys
from pathlib import Path

SYSTEM = re.compile(
    r"^(kernel32|user32|gdi32|advapi32|shell32|shlwapi|ole32|oleaut32|combase|comctl32|"
    r"ws2_32|wsock32|bcrypt|bcryptprimitives|ntdll|crypt32|secur32|iphlpapi|dnsapi|mswsock|"
    r"version|setupapi|cfgmgr32|powrprof|winmm|dsound|d3d9|d3d11|d3d12|dxgi|dwmapi|uxtheme|"
    r"imm32|hid|winhttp|wininet|rpcrt4|msvcrt|ucrtbase|vcruntime140|vcruntime140_1|concrt140|"
    r"msvcp140|opengl32|glu32|dbghelp|psapi|pdh|synchronization|onecore|wldap32|gdiplus|"
    r"ncrypt|usp10|dwrite|urlmon|winspool|comdlg32|oleacc|avrt|dxva2|mf|mfplat|mfuuid|"
    r"d3dcompiler_47|msimg32|uiautomationcore|shcore|d2d1|propsys|userenv|api-ms-win-[a-z0-9-]+|"
    r"ext-ms-[a-z0-9-]+)\.dll$",
    re.I,
)
PINNED = re.compile(r"^(lib)?(protobuf|abseil|absl|utf8_range|miniupnpc|fmt)([-_.0-9].*)?\.dll$", re.I)
# Approved MSYS2 packages that the media stack links dynamically. Network-capable by design.
NETWORK_MEDIA = {
    "libcurl-4.dll", "libgnutls-30.dll", "libssh.dll", "libsrt.dll", "librtmp-1.dll",
    "libngtcp2-16.dll", "libngtcp2_crypto_ossl-0.dll", "libnghttp2-14.dll",
    "libnghttp3-9.dll", "libssl-4-x64.dll", "libcrypto-4-x64.dll", "libz-1.dll",
    "zlib1.dll",
}
STRICT = {"exmbonet.dll", "gvnet-server.exe"}
ALLOWED_IMPORTS = {"libc++.dll", "libwinpthread-1.dll"}
HOME_EXCEPTION = b"/home//Users/"  # crash-log redaction templates, not a build path
# Build-root patterns: /mnt, the scratch tree, the rc2 container build root, and both slash forms.
BUILD_ROOT_NEEDLES = (b"/mnt/", b".agent-work", b"/w/nd", b"\\w\\nd", b"/w\\nd", b"\\w/nd",
                       b"/src/nd=", b"/src/nd/", b"\\src\\nd\\", b"/ndp/", b"\\ndp\\")
BUILD_ROOT_WORD = re.compile(rb"nd[-_]build", re.I)


def is_pe(path: Path) -> bool:
    try:
        with path.open("rb") as handle:
            return handle.read(2) == b"MZ"
    except OSError:
        return False


def imports(path: Path):
    out = subprocess.check_output(["llvm-objdump", "-p", str(path)], text=True)
    return sorted({line.split()[-1] for line in out.splitlines() if "DLL Name:" in line})


def test_tooling_violations(files: list[Path], root: Path) -> list[str]:
    """Names that only the Wine/signoff test tree produces; none may enter a package."""
    failures = []
    for path in files:
        rel = path.relative_to(root)
        name = rel.name.lower()
        if (name.startswith(("win-net-", "win_net_"))
                or name == "fake_igd.py"
                or name.startswith(("proto-lite-roundtrip", "proto_lite_roundtrip"))
                or name == "result.json"
                or name.startswith("w5-")
                or path.suffix.lower() == ".cap"):
            failures.append(f"{rel}: test tooling must not ship")
    return failures


def main(root: Path, test_assets_only: bool = False) -> int:
    files = [p for p in root.rglob("*") if p.is_file()]
    staged = {p.name.lower() for p in files if p.suffix.lower() == ".dll"}
    binaries = [p for p in files if is_pe(p)]
    failures = test_tooling_violations(files, root)
    summary = []
    if test_assets_only:
        summary.append(f"files checked for test tooling: {len(files)}")
        for line in summary:
            print(line)
        if failures:
            print("package checks FAILED:", file=sys.stderr)
            for failure in failures:
                print(f"  - {failure}", file=sys.stderr)
            return 1
        print("test-asset check: OK")
        return 0

    for path in binaries:
        rel = path.relative_to(root)
        # Python's own extension modules may import any Windows system library (msi, cabinet,
        # ...). They are still checked for the pinned network libraries, but their full closure
        # belongs to python.org's embeddable distribution, not to this package.
        python_tree = rel.parts[0] == "python"
        for dll in imports(path):
            key = dll.lower()
            if PINNED.match(key):
                failures.append(f"{rel}: imports shared pinned network DLL {dll}")
            elif python_tree:
                continue
            elif path.name.lower() in STRICT:
                if key not in ALLOWED_IMPORTS and not SYSTEM.match(key):
                    failures.append(
                        f"{rel}: imports {dll} beyond system + libc++/winpthread")
            elif key not in staged and not SYSTEM.match(key) and key not in NETWORK_MEDIA:
                failures.append(f"{rel}: unresolved import {dll}")
    summary.append(f"PE binaries checked: {len(binaries)}")

    for path in files:
        rel = path.relative_to(root)
        data = path.read_bytes()
        for needle in BUILD_ROOT_NEEDLES:
            if needle in data:
                failures.append(f"{rel}: contains build-root path {needle.decode(errors='replace')}")
        match = BUILD_ROOT_WORD.search(data)
        if match:
            failures.append(f"{rel}: contains build-root path {match.group(0).decode(errors='replace')}")
        start = 0
        while True:
            index = data.find(b"/home/", start)
            if index < 0:
                break
            if data[index:index + len(HOME_EXCEPTION)] != HOME_EXCEPTION:
                failures.append(f"{rel}: contains a /home/ path")
                break
            start = index + len(HOME_EXCEPTION)
    summary.append(f"files checked for development paths: {len(files)}")

    for line in summary:
        print(line)
    if failures:
        print("package checks FAILED:", file=sys.stderr)
        for failure in failures:
            print(f"  - {failure}", file=sys.stderr)
        return 1
    print("package checks: OK")
    return 0


if __name__ == "__main__":
    args = sys.argv[1:]
    test_assets_only = False
    if args and args[0] == "--test-assets-only":
        test_assets_only = True
        args = args[1:]
    if len(args) != 1:
        print("usage: check_package.py [--test-assets-only] <staged-tree>", file=sys.stderr)
        sys.exit(2)
    sys.exit(main(Path(args[0]), test_assets_only))
