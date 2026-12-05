#!/usr/bin/env python3
"""Fail-closed host-path check for a built launcher.

Usage: launcher-path-check.py <launcher> <host-root>...

Rejects a missing, unreadable or empty launcher. Scans the raw bytes case-insensitively for the
fixed roots below plus every supplied host root (normally $PWD, $cargo_home, $LAUNCHER_OUT and
$HOME). A UTF-16LE pass covers Windows-style tool output.

Percent-encoded and newline-split forms are out of scope: compilers emit raw UTF-8 paths.
"""

from __future__ import annotations

import os
import sys

FIXED = ("/mnt/", "/home/", "/users/", ".agent-work")


def main(argv: list[str]) -> int:
    if len(argv) < 2:
        print("usage: launcher-path-check.py <launcher> <host-root>...", file=sys.stderr)
        return 2
    path = argv[1]
    roots = []
    for root in argv[2:]:
        root = root.rstrip("/")
        if len(root) > 1 and root != "/" and root not in roots:
            roots.append(root)
    try:
        if not os.path.isfile(path) or not os.access(path, os.R_OK):
            raise OSError("missing or unreadable")
        if os.path.getsize(path) == 0:
            raise OSError("empty file")
        with open(path, "rb") as handle:
            data = handle.read()
    except OSError as exc:
        print(f"launcher path check failed: {exc}: {path}", file=sys.stderr)
        return 2

    needles = [item for item in (*FIXED, *roots) if item]
    lowered = data.lower()
    for needle in needles:
        encoded = needle.encode("utf-8", "surrogateescape").lower()
        if encoded in lowered:
            print(f"launcher embeds host path {needle!r}: {path}", file=sys.stderr)
            return 1

    # A Windows toolchain can emit UTF-16LE paths. Decode with errors ignored and repeat the
    # same ASCII-insensitive search; this is a backstop, not a general encoding decoder.
    utf16 = data.decode("utf-16-le", "ignore").lower()
    for needle in needles:
        if needle.lower() in utf16:
            print(f"launcher embeds host path {needle!r} (UTF-16LE): {path}", file=sys.stderr)
            return 1

    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
