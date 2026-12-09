#!/usr/bin/env python3
"""Tests for packaging/linux/check_appimage_config.py.

Run with: python3 -m unittest discover -s packaging/release -p 'test_*.py'
The fixtures are synthetic; no game data is read or written.
"""

from __future__ import annotations

import importlib.util
import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
TMP_ROOT = REPO / ".agent-work" / "tmp"


def load_checker():
    spec = importlib.util.spec_from_file_location(
        "check_appimage_config", HERE.parent / "linux" / "check_appimage_config.py"
    )
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


checker = load_checker()

CONFIG = b'{"title_service": "maxiboost"}\n'
NOTICE = b"MaxiboostPort, GPL-2.0\n"
HOSTER = b"#!/usr/bin/env bash\n# fixture hoster\n"


class CheckAppImageConfigTests(unittest.TestCase):
    def setUp(self):
        TMP_ROOT.mkdir(parents=True, exist_ok=True)
        self.tmp = Path(tempfile.mkdtemp(prefix="appimage-config-test-", dir=TMP_ROOT))
        self.repo = self.tmp / "repo"
        (self.repo / "data").mkdir(parents=True)
        (self.repo / "data" / "maxiboost_env.json").write_bytes(CONFIG)
        (self.repo / "data" / "NOTICE.txt").write_bytes(NOTICE)
        (self.repo / "tools").mkdir(parents=True)
        (self.repo / "tools" / "gvnet-start.sh").write_bytes(HOSTER)
        self.tree = self.tmp / "tree"
        self.data = self.tree / "usr" / "share" / "exmbo" / "data"
        self.tools = self.tree / "usr" / "share" / "exmbo" / "tools"

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def stage(self, config=CONFIG, notice=NOTICE, hoster=HOSTER):
        self.data.mkdir(parents=True, exist_ok=True)
        if config is not None:
            (self.data / "maxiboost_env.json").write_bytes(config)
        if notice is not None:
            (self.data / "NOTICE.txt").write_bytes(notice)
        self.tools.mkdir(parents=True, exist_ok=True)
        if hoster is not None:
            (self.tools / "gvnet-start.sh").write_bytes(hoster)

    def test_a_complete_tree_passes(self):
        self.stage()
        self.assertEqual([], checker.check(self.tree, self.repo))

    def test_the_title_service_config_must_ship(self):
        # The rc11 regression: the AppImage builder assembled its own tree and dropped data/.
        self.stage(config=None)
        failures = checker.check(self.tree, self.repo)
        self.assertTrue(any("maxiboost_env.json is missing" in f for f in failures), failures)

    def test_the_attribution_must_ship(self):
        self.stage(notice=None)
        failures = checker.check(self.tree, self.repo)
        self.assertTrue(any("NOTICE.txt is missing" in f for f in failures), failures)

    def test_the_online_hoster_must_ship(self):
        # rc11 shipped with bin/gvnet-server but no tools/gvnet-start.sh, so it could join but
        # not host. The AppImage builder assembles its own tree; this must not regress.
        self.stage(hoster=None)
        failures = checker.check(self.tree, self.repo)
        self.assertTrue(any("tools/gvnet-start.sh is missing" in f for f in failures), failures)

    def test_the_online_hoster_must_match(self):
        self.stage(hoster=b"#!/usr/bin/env bash\n# tampered\n")
        failures = checker.check(self.tree, self.repo)
        self.assertTrue(
            any("does not match the repository tools/gvnet-start.sh" in f for f in failures),
            failures,
        )

    def test_a_different_file_fails(self):
        self.stage(config=b'{"title_service": "other"}\n')
        failures = checker.check(self.tree, self.repo)
        self.assertTrue(
            any("does not match the repository data/maxiboost_env.json" in f for f in failures),
            failures,
        )

    def test_an_empty_file_fails(self):
        self.stage(config=b"")
        failures = checker.check(self.tree, self.repo)
        self.assertTrue(any("is empty" in f for f in failures), failures)

    def test_the_command_line_fails_closed(self):
        script = HERE.parent / "linux" / "check_appimage_config.py"
        self.stage()
        good = subprocess.run(
            ["python3", "-I", str(script), "--repo", str(self.repo), str(self.tree)],
            capture_output=True, text=True, check=False)
        self.assertEqual(0, good.returncode, good.stderr)
        self.assertIn("appimage config: OK", good.stdout)

        (self.data / "maxiboost_env.json").write_bytes(b"tampered")
        bad = subprocess.run(
            ["python3", "-I", str(script), "--repo", str(self.repo), str(self.tree)],
            capture_output=True, text=True, check=False)
        self.assertEqual(1, bad.returncode)
        self.assertIn("appimage config checks FAILED:", bad.stderr)

    def test_an_appimage_file_is_extracted(self):
        # A stand-in AppImage: it only has to create squashfs-root/ like --appimage-extract.
        self.stage()
        appimage = self.tmp / "fake.AppImage"
        share = self.tree / "usr" / "share" / "exmbo" / "data"
        config = share / "maxiboost_env.json"
        appimage.write_text(
            "#!/bin/sh\n"
            "set -e\n"
            "mkdir -p squashfs-root/usr/share/exmbo/data\n"
            f'cp "{config}" squashfs-root/usr/share/exmbo/data/\n'
        )
        appimage.chmod(0o755)
        role = subprocess.run(
            ["python3", "-I", str(HERE.parent / "linux" / "check_appimage_config.py"),
             "--repo", str(self.repo), str(appimage)],
            capture_output=True, text=True, check=False)
        # The stand-in copies only one of the two files, so it must fail on NOTICE.txt.
        self.assertEqual(1, role.returncode)
        self.assertIn("NOTICE.txt is missing", role.stderr)


    def test_a_relative_appimage_path_is_resolved(self):
        # --appimage-extract runs in a temporary folder, so a relative target must be made
        # absolute first; a relative path used to raise FileNotFoundError.
        self.stage()
        share = self.tree / "usr" / "share" / "exmbo" / "data"
        appimage = self.tmp / "fake.AppImage"
        appimage.write_text(
            "#!/bin/sh\n"
            "set -e\n"
            "mkdir -p squashfs-root/usr/share/exmbo/data squashfs-root/usr/share/exmbo/tools\n"
            f'cp "{share}/maxiboost_env.json" "{share}/NOTICE.txt" '
            "squashfs-root/usr/share/exmbo/data/\n"
            f'cp "{self.tree}/usr/share/exmbo/tools/gvnet-start.sh" '
            "squashfs-root/usr/share/exmbo/tools/\n"
        )
        appimage.chmod(0o755)
        here = os.getcwd()
        os.chdir(self.tmp)
        tmp = None
        try:
            root, tmp = checker.tree_root(Path("fake.AppImage"))
            self.assertEqual([], checker.check(root, self.repo))
        finally:
            os.chdir(here)
            if tmp is not None:
                tmp.cleanup()


if __name__ == "__main__":
    unittest.main()
