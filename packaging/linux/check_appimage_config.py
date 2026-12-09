#!/usr/bin/env python3
"""Fail closed when a packaged Linux port tree omits the title-service configuration or the
online hoster script.

The AppImage builder assembles its own tree from the portable runtime instead of copying the
staged one, so a file the stage ships does not automatically reach the image: rc11 shipped
without `data/maxiboost_env.json` and the online module answered the game's `get_env` with a
404. This check compares the packaged files with the repository copies, so the omission cannot
come back unnoticed.

Usage: check_appimage_config.py [--repo DIR] <appdir-tree-or-AppImage>

`<appdir>` is the AppDir being packaged (what packaging/linux/build.sh passes); an AppImage file
is extracted with `--appimage-extract` into a temporary folder. Exit 0 only when every file is
present and byte-identical to the repository copy.
"""

from __future__ import annotations

import argparse
import hashlib
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
DEFAULT_REPO = HERE.parents[1]
SHARE = Path("usr/share/exmbo")
# The title-service reply the runtime answers get_env from, the attribution that ships with it,
# and the hoster run.sh sources to start the packaged server. All are installed together by
# packaging/linux/build.sh; the deck builder ships the same files.
FILES = ("data/maxiboost_env.json", "data/NOTICE.txt", "tools/gvnet-start.sh")


def sha256(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def tree_root(target: Path) -> tuple[Path, tempfile.TemporaryDirectory | None]:
    """Return (tree root, temporary directory to clean up) for a tree or an AppImage."""
    # Absolute before the AppImage branch changes the working directory for --appimage-extract.
    target = target.resolve()
    if target.is_dir():
        return target, None
    if not target.is_file():
        raise SystemExit(f"check_appimage_config: no such file or directory: {target}")
    tmp = tempfile.TemporaryDirectory(prefix="appimage-config-")
    subprocess.run(
        [str(target), "--appimage-extract"],
        cwd=tmp.name,
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    return Path(tmp.name) / "squashfs-root", tmp


def check(root: Path, repo: Path) -> list[str]:
    """Return the failures for one packaged tree; an empty list means the files are correct."""
    failures = []
    for relative in FILES:
        packaged = root / SHARE / relative
        source = repo / relative
        if not packaged.is_file():
            failures.append(f"{SHARE / relative} is missing")
            continue
        if not source.is_file():
            failures.append(f"repository {relative} is missing; cannot verify the package")
            continue
        if packaged.stat().st_size == 0:
            failures.append(f"{SHARE / relative} is empty")
            continue
        if sha256(packaged) != sha256(source):
            failures.append(f"{SHARE / relative} does not match the repository {relative}")
    return failures


def main(argv: list[str]) -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo", type=Path, default=DEFAULT_REPO, help="repository root")
    parser.add_argument("target", type=Path, help="AppDir tree or .AppImage to inspect")
    args = parser.parse_args(argv)
    root, tmp = tree_root(args.target)
    try:
        failures = check(root, args.repo)
    finally:
        if tmp is not None:
            tmp.cleanup()
    if failures:
        print("appimage config checks FAILED:", file=sys.stderr)
        for failure in failures:
            print(f"  - {failure}", file=sys.stderr)
        return 1
    digests = ", ".join(f"{relative} {sha256(args.repo / relative)[:12]}" for relative in FILES)
    print(f"appimage config: OK ({digests})")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
