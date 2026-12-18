#!/usr/bin/env python3
"""AppRun's environment: the bundle's libraries reach our binaries, never the host's tools.

The AppImage used to export LD_LIBRARY_PATH=$APPDIR/usr/lib for everything it ran. On a host
older than the build (glibc 2.35 vs 2.38) the bundled libselinux then loaded into coreutils and
`mkdir` died with "GLIBC_2.38 not found" (AppImage catalog PR #13567). The binaries now carry an
$ORIGIN RUNPATH (packaging/linux/build.sh), so the entry script must not export the folder at all.

This test builds a fake AppDir whose usr/lib holds a deliberately broken libselinux.so.1. With the
old AppRun the `mkdir -p` of the entry script fails to start; with the fix it uses the host's.
"""
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
APPRUN = REPO / "packaging/linux/AppRun"
ENV_COMPAT = REPO / "scripts/env_compat.sh"


def build_appdir(root: Path) -> Path:
    appdir = root / "AppDir"
    share = appdir / "usr/share/exmbo"
    (share / "scripts").mkdir(parents=True)
    (appdir / "usr/lib").mkdir(parents=True)
    shutil.copy(ENV_COMPAT, share / "scripts/env_compat.sh")
    # A file, not a library: the loader refuses it with "invalid ELF header" when it is searched.
    (appdir / "usr/lib/libselinux.so.1").write_text("not an ELF file\n")
    # Stands in for exmbo-launcher: reports what it inherited. No LD_LIBRARY_PATH is the point.
    launcher = share / "exmbo-launcher"
    launcher.write_text(
        "#!/bin/sh\n"
        'printf "launcher-ld=%s\\n" "${LD_LIBRARY_PATH-<unset>}"\n'
        'printf "launcher-args=%s\\n" "$*"\n'
        'printf "data-dir=%s\\n" "${EXMBO_DATA_DIR-}"\n'
    )
    launcher.chmod(0o755)
    shutil.copy(APPRUN, appdir / "AppRun")
    (appdir / "AppRun").chmod(0o755)
    return appdir


def run(appdir: Path, root: Path, *args: str) -> subprocess.CompletedProcess:
    env = {
        "PATH": "/usr/bin:/bin",
        "HOME": str(root / "home"),
        "XDG_DATA_HOME": str(root / "xdg"),
        # A real host's value must survive untouched (players set Mesa this way).
        "LD_LIBRARY_PATH": "/opt/mesa",
    }
    (root / "home").mkdir(exist_ok=True)
    return subprocess.run(
        [str(appdir / "AppRun"), *args],
        capture_output=True,
        text=True,
        env=env,
        timeout=30,
    )


def main() -> int:
    failures = []
    with tempfile.TemporaryDirectory(prefix="apprun-test-") as tmp:
        root = Path(tmp)
        appdir = build_appdir(root)
        done = run(appdir, root)
        out = done.stdout + done.stderr
        if done.returncode != 0:
            failures.append(f"AppRun exited {done.returncode}: {out.strip()}")
        if "GLIBC_" in out or "invalid ELF" in out:
            failures.append(f"a host tool loaded the bundled libraries: {out.strip()}")
        # The port's own data folder is still made (the mkdir that used to break).
        if not (appdir / "exmbo-data").is_dir():
            failures.append("AppRun did not create exmbo-data")
        # Our binary still gets the host's value and nothing from the bundle.
        if "launcher-ld=/opt/mesa" not in out:
            failures.append(f"the launcher did not inherit the host LD_LIBRARY_PATH: {out.strip()}")
        if f"launcher-ld=/opt/mesa:{appdir}/usr/lib" in out:
            failures.append("AppRun exported the bundled library folder")
        # A custom data folder on the command line is passed through, made absolute.
        custom = root / "custom-data"
        done = run(appdir, root, "--data-dir", str(custom))
        if done.returncode != 0:
            failures.append(f"AppRun --data-dir exited {done.returncode}")
        if f"launcher-args=--data-dir {custom}" not in done.stdout:
            failures.append("--data-dir did not reach the launcher (made absolute)")
        # --data-dir is the launcher's to make (it reads the folder before using it): the entry
        # script only makes the default one above.
    if failures:
        for failure in failures:
            print(f"FAIL: {failure}", file=sys.stderr)
        return 1
    print("PASS: AppRun keeps the bundle's libraries out of the host tools")
    return 0


if __name__ == "__main__":
    sys.exit(main())
