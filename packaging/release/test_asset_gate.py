#!/usr/bin/env python3
"""Tests for packaging/release/asset-gate.py.

Run with: python3 -m unittest discover -s packaging/release -p 'test_*.py'
The fixtures are synthetic; no game data is read or written.
"""

from __future__ import annotations

import contextlib
import hashlib
import importlib.util
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
TMP_ROOT = REPO / ".agent-work" / "tmp"


def load_gate():
    spec = importlib.util.spec_from_file_location("asset_gate", HERE / "asset-gate.py")
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    # @dataclass resolves the defining module through sys.modules.
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


gate = load_gate()


class AssetGateTests(unittest.TestCase):
    def setUp(self):
        TMP_ROOT.mkdir(parents=True, exist_ok=True)
        self.tmp = Path(tempfile.mkdtemp(prefix="asset-gate-test-", dir=TMP_ROOT))
        self.addCleanup(shutil.rmtree, self.tmp, ignore_errors=True)
        self.blob = b"GAME-BLOB-" * 200
        self.text = b"FORBIDDEN TROPHY TEXT"
        blob_fp = gate.fingerprint_blob(self.blob)
        blob_fp.update(label="test game blob", reason="synthetic test")
        text_fp = gate.fingerprint_text(self.text)
        text_fp.update(label="test game text", reason="synthetic test")
        self.manifest = {
            "schema": 1,
            "description": "synthetic test manifest",
            "deny_paths": [
                {"pattern": r"(^|/)assets/trophies/", "reason": "trophy JSON"},
                {"pattern": r"(^|/)patches/MBON\.xml$", "reason": "patch XML"},
                {"pattern": r"(^|/)tools/denied\.py$", "reason": "denied generator"},
            ],
            "allow_files": [
                {
                    "suffix": "assets/glyphs/tiny.spg",
                    "sha256": hashlib.sha256(b"GLYPH").hexdigest(),
                    "reason": "generated glyph test",
                },
                {
                    "suffix": "launcher/art.png",
                    "sha256": hashlib.sha256(b"ART").hexdigest(),
                    "reason": "owner art test",
                },
            ],
            "denied_blobs": [blob_fp],
            "denied_text": [text_fp],
            "dev_path_markers": ["/mnt/", "/home/", ".agent-work"],
            "content_dev_markers": ["/mnt/", "/home/"],
            "allow_symlinks": {"allowed.link": "target.txt"},
            "release_name_rules": [
                {
                    "pattern": "sanctuary",
                    "reason": "old product name",
                    "allow": [],
                }
            ],
            "release_user_strings": [
                {
                    "pattern": "SanctuaryPort",
                    "files": r"(^|/)(?:[^/]+\.(?:exe|dll|desktop)|i18n\.json)$",
                    "reason": "old product name",
                    "allow_suffixes": [".exe", ".desktop", ".lnk", ".AppImage", ".zip"],
                }
            ],
            "source_export": {
                "deny_paths": [
                    {"pattern": r"(^|/)\.git(/|$)", "reason": "git metadata"},
                    {"pattern": r"(^|/)\.env$", "reason": "dotenv"},
                    {"pattern": r"^(out|dist|user)(/|$)", "reason": "generated output"},
                    {"pattern": r"^launcher-rust/target(/|$)", "reason": "build output"},
                    {"pattern": r"(^|/)known_hosts$", "reason": "host keys"},
                ],
                "secret_paths": [r"(^|/)id_rsa$", r"\.(pem|key)$"],
                "forbidden_patterns": [
                    {"pattern": r"-----BEGIN (?:OPENSSH |RSA )?PRIVATE KEY-----", "reason": "private key"},
                    {"pattern": r"\bghp_[A-Za-z0-9]{36,}\b", "reason": "GitHub token"},
                ],
                "doc_forbidden_patterns": [
                    {"pattern": r"build\.example\.lan", "reason": "example hostname"},
                    {"pattern": r"(^|[^A-Za-z0-9-])([A-Za-z0-9][A-Za-z0-9-]*\.)+lan([^A-Za-z0-9-]|$)", "reason": ".lan hostname"},
                    {"pattern": r"\b192\.168\.[0-9]{1,3}\.[0-9]{1,3}\b", "reason": "LAN IP"},
                ],
            },
        }
        self.manifest_path = self.tmp / "manifest.json"
        self.write_manifest()

    def write_manifest(self):
        self.manifest_path.write_text(json.dumps(self.manifest), encoding="utf-8")

    def stage(self, name="stage"):
        root = self.tmp / name
        root.mkdir()
        return root

    def put(self, root: Path, name: str, data: bytes) -> Path:
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def gate_report(self, target: Path, mode="release"):
        return gate.run_gate(target, self.manifest_path, mode)

    def reasons(self, report):
        return "\n".join(v.reason for v in report.violations)

    def test_clean_release_stage_passes(self):
        root = self.stage()
        self.put(root, "README.md", b"hello\n")
        self.put(root, "usr/share/exmbo/bin/run.sh", b"#!/bin/sh\necho ok\n")
        self.put(root, "assets/glyphs/tiny.spg", b"GLYPH")
        self.put(root, "launcher/art.png", b"ART")
        report = self.gate_report(root)
        self.assertEqual([], report.violations)

    def test_denied_path_fails(self):
        root = self.stage()
        self.put(root, "usr/share/exmbo/assets/trophies/CUSA18683.json", b"{}")
        report = self.gate_report(root)
        self.assertTrue(any("denied path" in v.reason for v in report.violations))

    def test_embedded_blob_in_binary_fails(self):
        root = self.stage()
        self.put(root, "bin/exmbo-launcher", b"\x7fELF" + b"\x00" * 4096 + self.blob + b"\x00" * 32)
        report = self.gate_report(root)
        self.assertTrue(any("embeds denied test game blob" in v.reason for v in report.violations))
        self.assertTrue(any("offset" in v.reason for v in report.violations))

    def test_embedded_text_in_binary_fails(self):
        root = self.stage()
        self.put(root, "bin/Robot-vs-exMBO.exe", b"MZ" + b"\x00" * 128 + self.text + b"\x00" * 32)
        report = self.gate_report(root)
        self.assertTrue(any("embeds denied test game text" in v.reason for v in report.violations))

    def test_short_window_false_positive_is_rejected(self):
        # A window-sized fragment of the denied text is not the full text and must not fail.
        root = self.stage()
        fragment = self.text[: len(self.text) // 2]
        # Put the fragment on a window boundary so its hash really is in the manifest;
        # the full-text SHA-256 check is what rejects it.
        self.put(root, "bin/unrelated.dll", b"\x00" * 55 + fragment + b"\x00" * 64)
        report = self.gate_report(root)
        self.assertEqual([], report.violations)

    def test_allow_file_requires_pinned_hash(self):
        root = self.stage()
        self.put(root, "assets/glyphs/tiny.spg", b"NOT-GLYPH")
        report = self.gate_report(root)
        self.assertTrue(any("unexpected hash" in v.reason for v in report.violations))

    def test_owner_art_passes_only_at_its_hash(self):
        root = self.stage()
        self.put(root, "launcher/art.png", b"ART")
        self.assertEqual([], self.gate_report(root).violations)
        self.put(root, "launcher/art.png", b"OTHER-ART")
        self.assertTrue(any("unexpected hash" in v.reason for v in self.gate_report(root).violations))

    def test_dev_path_in_name_fails(self):
        for name in ("home/Example/run.sh", "mnt/Example/Game/eboot.bin", ".agent-work/tmp/x"):
            with self.subTest(name=name):
                root = self.stage("stage-" + name.replace("/", "-"))
                self.put(root, name, b"x")
                self.assertTrue(any("development path" in v.reason for v in self.gate_report(root).violations))

    def test_release_name_rule_fails_a_user_visible_sanctuary_name(self):
        root = self.stage()
        self.put(root, "Robot-vs-exMBO/Play SanctuaryPort.exe", b"MZ")
        report = self.gate_report(root)
        self.assertTrue(any("old product name" in v.reason for v in report.violations), self.reasons(report))

    def test_release_name_rule_rejects_every_old_name(self):
        root = self.stage()
        for name in (
            "bin/gpu/exmbonet.dll",
            "bin/gpu/libexmbogpu.so",
            "bin/gpu/libexmbonet.so",
            "bin/exmbo",
            "bin/exmbo-gpu-capabilities",
            "exmbo.ini",
            "usr/share/exmbo/bin/exmbo",
            "exmbo-data/save.dat",
        ):
            self.put(root, name, b"x")
        self.assertEqual([], self.gate_report(root).violations)
        for old in (
            "bin/gpu/sanctuarynet.dll",
            "bin/gpu/libsanctuarygpu.so",
            "bin/sanctuary-probe",
        ):
            self.put(root, old, b"x")
        reasons = [v.reason for v in self.gate_report(root).violations]
        self.assertGreaterEqual(
            sum("old product name" in reason for reason in reasons), 3
        )

    def test_release_user_strings_reject_a_desktop_title(self):
        root = self.stage()
        self.put(root, "applications/robot-vs-exmbo.desktop",
                  b"[Desktop Entry]\nName=SanctuaryPort\nExec=robot-vs-exmbo\n")
        report = self.gate_report(root)
        self.assertTrue(any("user-visible string" in v.reason for v in report.violations), self.reasons(report))

    def test_release_user_strings_reject_a_pe_version_info(self):
        root = self.stage()
        version = "VS_VERSION_INFO ProductName SanctuaryPort".encode("utf-16-le")
        self.put(root, "Robot-vs-exMBO.exe", version)
        report = self.gate_report(root)
        self.assertTrue(any("user-visible string" in v.reason for v in report.violations), self.reasons(report))

    def test_release_user_strings_allow_a_legacy_file_name(self):
        root = self.stage()
        self.put(root, "Robot-vs-exMBO.exe",
                  "update SanctuaryPort.exe and SanctuaryPort.desktop".encode("utf-16-le"))
        self.assertEqual([], self.gate_report(root).violations)

    def test_release_user_strings_allow_the_new_name(self):
        root = self.stage()
        self.put(root, "Robot-vs-exMBO.exe", "Robot vs exMBO".encode("utf-16-le"))
        self.put(root, "applications/robot-vs-exmbo.desktop",
                  b"[Desktop Entry]\nName=Robot vs exMBO\n")
        self.assertEqual([], self.gate_report(root).violations)

    def test_release_name_rule_does_not_apply_to_source_exports(self):
        root = self.stage()
        self.put(root, "SanctuaryPort.exe", b"MZ")
        self.assertEqual([], self.gate_report(root, "source").violations)

    def test_dev_path_in_content_fails(self):
        root = self.stage()
        self.put(root, "run.sh", b"exec /mnt/Example/Game/eboot.bin\n")
        report = self.gate_report(root)
        self.assertTrue(any("development path marker" in v.reason for v in report.violations))

    def test_zip_target_is_scanned(self):
        archive = self.tmp / "pkg.zip"
        with zipfile.ZipFile(archive, "w") as z:
            z.writestr("pkg/bin/launcher", b"\x00" * 256 + self.blob + b"\x00" * 16)
        report = self.gate_report(archive)
        self.assertTrue(any("embeds denied test game blob" in v.reason for v in report.violations))

    def test_tar_target_is_scanned(self):
        archive = self.tmp / "export.tar.gz"
        data = b"\x00" * 256 + self.blob + b"\x00" * 16
        with tarfile.open(archive, "w:gz") as tar:
            info = tarfile.TarInfo("export/bin/launcher")
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        report = self.gate_report(archive)
        self.assertTrue(any("embeds denied test game blob" in v.reason for v in report.violations))

    def test_missing_manifest_fails_closed(self):
        root = self.stage()
        with self.assertRaises(gate.ManifestError):
            gate.run_gate(root, self.tmp / "missing.json", "release")

    def test_authored_mbon_xml_is_allowed(self):
        root = self.stage()
        clean = (
            b'<Patch><Line Type="bytes" Address="0x1000" Value="00" '
            b'OrigLen="6" OrigHash="sha256:' + b"0" * 64 + b'" At="0"/></Patch>\n'
            b"<!-- TXT_CONTENT_LANBATTLE is an authored text id, not game text -->\n"
        )
        self.put(root, "patches/MBON.xml", clean)
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertEqual([], report.violations)

    def test_mbon_xml_with_game_pattern_fails(self):
        root = self.stage()
        old = b'<Line Pattern="' + b"0123456789abcdef" * 3 + b'" Value="00"/>\n'
        self.put(root, "patches/MBON.xml", old)
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertTrue(any("Pattern game bytes" in v.reason for v in report.violations))

    def test_mbon_xml_without_anchor_fails(self):
        root = self.stage()
        self.put(root, "patches/MBON.xml", b'<Line Address="0x1000" Value="00"/>\n')
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertTrue(any("OrigLen/OrigHash" in v.reason for v in report.violations))

    def test_cleaned_generator_is_allowed(self):
        root = self.stage()
        clean = (
            b"#!/usr/bin/env python3\n"
            b"# Reads the user's eboot and writes Address/Value + OrigLen/OrigHash lines.\n"
        )
        self.put(root, "tools/mbon_resolution_patches.py", clean)
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertEqual([], report.violations)

    def test_old_generator_is_still_fingerprinted(self):
        root = self.stage()
        old = subprocess.check_output(
            ["git", "show", "5005d88:tools/mbon_resolution_patches.py"], cwd=REPO
        )
        self.put(root, "tools/mbon_resolution_patches.py", old)
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertTrue(any("resolution generator" in v.reason for v in report.violations))

    def test_unreadable_directory_fails_closed(self):
        root = self.stage()
        locked = root / "locked"
        locked.mkdir()
        (locked / "x.md").write_text("x")
        os.chmod(locked, 0o000)
        self.addCleanup(os.chmod, locked, 0o700)
        report = self.gate_report(root)
        self.assertTrue(any("cannot read directory" in v.reason for v in report.violations))

    def test_unreadable_file_fails_closed(self):
        root = self.stage()
        path = self.put(root, "locked.txt", b"x")
        os.chmod(path, 0o000)
        self.addCleanup(os.chmod, path, 0o600)
        report = self.gate_report(root)
        self.assertTrue(any("cannot read" in v.reason for v in report.violations))

    def test_unreadable_archive_exits_two(self):
        archive = self.tmp / "locked.zip"
        with zipfile.ZipFile(archive, "w") as z:
            z.writestr("x", b"x")
        os.chmod(archive, 0o000)
        self.addCleanup(os.chmod, archive, 0o600)
        err = io.StringIO()
        with contextlib.redirect_stderr(err):
            rc = gate.main([str(archive)])
        self.assertEqual(2, rc)
        self.assertIn("cannot read target", err.getvalue())

    def test_directory_symlink_escape_fails(self):
        root = self.stage()
        outside = self.tmp / "outside.txt"
        outside.write_text("outside")
        (root / "link").symlink_to("../outside.txt")
        report = self.gate_report(root)
        self.assertTrue(any("symlink not allowed" in v.reason for v in report.violations))

    def test_allowlisted_internal_symlink_passes(self):
        root = self.stage()
        self.put(root, "target.txt", b"clean")
        (root / "allowed.link").symlink_to("target.txt")
        self.assertEqual([], self.gate_report(root).violations)

    def test_allowlisted_symlink_with_wrong_target_fails(self):
        root = self.stage()
        outside = self.tmp / "outside.txt"
        outside.write_text("outside")
        (root / "allowed.link").symlink_to("../outside.txt")
        report = self.gate_report(root)
        self.assertTrue(any("not the pinned" in v.reason for v in report.violations))

    def test_allow_symlinks_must_be_pinned_targets(self):
        self.manifest["allow_symlinks"] = ["allowed.link"]
        self.write_manifest()
        with self.assertRaises(gate.ManifestError):
            gate.run_gate(self.stage("list-symlinks"), self.manifest_path, "release")
        self.manifest["allow_symlinks"] = {"allowed.link": "../outside.txt"}
        self.write_manifest()
        with self.assertRaises(gate.ManifestError):
            gate.run_gate(self.stage("escape-symlinks"), self.manifest_path, "release")

    def test_real_appdir_symlinks_pass(self):
        root = self.stage("appdir")
        icon = (REPO / "launcher" / "robot-vs-exmbo.png").read_bytes()
        self.put(root, "AppRun", b"#!/bin/sh\nexec ./run.sh\n")
        self.put(root, "robot-vs-exmbo.png", icon)
        (root / ".DirIcon").symlink_to("robot-vs-exmbo.png")
        (root / "Robot-vs-exMBO").symlink_to("AppRun")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertEqual([], report.violations)

    def test_real_appdir_wrong_symlink_target_fails(self):
        root = self.stage("appdir-wrong")
        self.put(root, "AppRun", b"#!/bin/sh\nexec ./run.sh\n")
        self.put(root, "robot-vs-exmbo.png", b"PNG")
        self.put(root, "other.png", b"PNG")
        (root / ".DirIcon").symlink_to("other.png")
        (root / "Robot-vs-exMBO").symlink_to("AppRun")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertTrue(any("not the pinned" in v.reason for v in report.violations))

    def test_real_appdir_tar_symlinks_pass(self):
        archive = self.tmp / "appdir.tar.gz"
        icon = (REPO / "launcher" / "robot-vs-exmbo.png").read_bytes()
        prefix = "Robot-vs-exMBO-linux-x86_64"
        with tarfile.open(archive, "w:gz") as tar:
            for name, data in (
                (f"{prefix}/AppRun", b"#!/bin/sh\nexec ./run.sh\n"),
                (f"{prefix}/robot-vs-exmbo.png", icon),
            ):
                info = tarfile.TarInfo(name)
                info.size = len(data)
                tar.addfile(info, io.BytesIO(data))
            for name, target in (
                (f"{prefix}/.DirIcon", "robot-vs-exmbo.png"),
                (f"{prefix}/Robot-vs-exMBO", "AppRun"),
            ):
                info = tarfile.TarInfo(name)
                info.type = tarfile.SYMTYPE
                info.linkname = target
                tar.addfile(info)
        report = gate.run_gate(archive, HERE / "game-asset-manifest.json", "release")
        self.assertEqual([], report.violations)

    def test_zip_symlink_escape_fails(self):
        archive = self.tmp / "link.zip"
        with zipfile.ZipFile(archive, "w") as z:
            info = zipfile.ZipInfo("link")
            info.external_attr = 0o120000 << 16
            z.writestr(info, "../outside.txt")
        report = self.gate_report(archive)
        self.assertTrue(any("symlink" in v.reason for v in report.violations))

    def test_tar_symlink_escape_fails(self):
        archive = self.tmp / "link.tar"
        with tarfile.open(archive, "w") as tar:
            info = tarfile.TarInfo("link")
            info.type = tarfile.SYMTYPE
            info.linkname = "../outside.txt"
            tar.addfile(info)
        report = self.gate_report(archive)
        self.assertTrue(any("symlink" in v.reason for v in report.violations))

    def test_stale_diablo_i18n_is_denied(self):
        root = self.stage()
        self.put(root, "launcher-rust/assets/i18n.json", b'{"x": "CUSA00243"}\n')
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertTrue(any("CUSA00243" in v.reason for v in report.violations))

    def test_clean_i18n_passes(self):
        root = self.stage()
        self.put(root, "launcher-rust/assets/i18n.json", b'{"x": "CUSA18683"}\n')
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertEqual([], report.violations)

    def test_mbon_origlen_zero_fails(self):
        root = self.stage()
        line = b'<Line Address="0x1" Value="00" OrigLen="0" OrigHash="sha256:' + b"0" * 64 + b'"/>\n'
        self.put(root, "patches/MBON.xml", line)
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertTrue(any("OrigLen/OrigHash" in v.reason for v in report.violations))

    def test_source_mode_percent_and_line_split_evasions(self):
        root = self.stage()
        self.put(root, "docs/percent.md", b"server build%2Eexample%2Elan\n")
        self.put(root, "docs/percent-ip.md", b"host 192.168%2E0%2E10\n")
        self.put(root, "docs/split-ip.md", b"host 192.168.\n0.10\n")
        self.put(root, "docs/split-lan.md", b"server build.\nexample.lan\n")
        self.put(root, "scripts/percent-dev.sh", b"exec %2Fmnt%2FExample%2FGame\n")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source")
        reasons = self.reasons(report)
        self.assertIn(".lan homelab hostname", reasons)
        self.assertIn("private/LAN IP", reasons)
        self.assertIn("development path marker", reasons)

    def test_private_overlay_gate_files_have_no_hits(self):
        # Reads the owner's untracked overlay when present; public CI skips it. No private
        # detail is written into this tracked file.
        overlay = REPO / ".agent-work" / "private-export-patterns.json"
        if not overlay.exists():
            self.skipTest("private overlay manifest not present")
        root = self.stage("private-overlay-gate-files")
        for name in (
            "asset-gate.py",
            "game-asset-manifest.json",
            "README.md",
            "test_asset_gate.py",
        ):
            self.put(root, f"packaging/release/{name}", (HERE / name).read_bytes())
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source", overlay)
        self.assertEqual([], report.violations)

    def test_glued_words_do_not_trip_a_marker(self):
        # The whitespace-stripped variant joins two adjacent words, and a marker that only
        # appears across that join is not a leak. The marker used here is assembled at run
        # time so the gate's own files stay free of it.
        marker = "wing" + "repo"
        overlay = self.tmp / "overlay.json"
        overlay.write_text(
            json.dumps(
                {
                    "schema": 1,
                    "content_dev_markers": [marker],
                    "source_export": {
                        "forbidden_patterns": [
                            {"pattern": f"(?i){marker}", "reason": "owner identity / private repo"}
                        ]
                    },
                }
            ),
            encoding="utf-8",
        )
        root = self.stage("glued")
        name = "gpu/third_party/imgui/backends/imgui_impl_opengl3.cpp"
        self.put(root, name, b"// following reports of memory leaks\n")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source", overlay)
        self.assertEqual([], report.violations)
        # A marker split across two lines (a real leak shape) is still found.
        self.put(root, name, ("wing\n" + "repo\n").encode())
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source", overlay)
        self.assertTrue(any(marker in v.reason for v in report.violations))

    def test_glued_marker_at_nonzero_offset_is_found(self):
        # `_two_words_glued` must test the character after `start + len(needle)`. With the old
        # end index (len(needle)) a real marker at a non-zero offset is mistaken for two glued
        # words and missed. Both fixtures are assembled so this file stays clean itself.
        marker = "knight" + "wing"
        overlay = self.tmp / "overlay-offset.json"
        overlay.write_text(
            json.dumps(
                {
                    "schema": 1,
                    "content_dev_markers": [marker],
                    "source_export": {
                        "forbidden_patterns": [
                            {"pattern": f"(?i){marker}", "reason": "owner identity / private repo"}
                        ]
                    },
                }
            ),
            encoding="utf-8",
        )
        root = self.stage("glued-offset")
        self.put(root, "docs/note.md", b"x" + b"knight" + b" wing/\n")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source", overlay)
        self.assertTrue(any(marker in v.reason for v in report.violations), self.reasons(report))
        # Same boundary with a tracked marker: "ab/ho me//x" strips to "ab/home//x".
        root = self.stage("glued-offset-home")
        self.put(root, "scripts/dev.sh", b"ab/ho" + b" me//x\n")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source")
        self.assertTrue(any("/home/" in v.reason for v in report.violations), self.reasons(report))

    def test_absolute_agent_work_forms_fail(self):
        dot = b"." + b"agent-work"
        # The path is joined at run time; the checker still sees the absolute form in the file.
        prefixes = (
            b"/mnt/" + b"Example",
            b"C:" + b"/repo",
            b"\\\\" + b"server/share",
            b"/var/tmp/" + b"x",
            b"$HOME",
            b"%LOCALAPPDATA%/x",
            b"~",
        )
        for index, prefix in enumerate(prefixes):
            with self.subTest(prefix=prefix):
                root = self.stage(f"agent-work-absolute-{index}")
                self.put(root, "build.sh", b"exec " + prefix + b"/" + dot + b"/tmp\n")
                report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source")
                self.assertTrue(
                    any("absolute .agent-work" in v.reason for v in report.violations),
                    self.reasons(report),
                )

    def test_relative_agent_work_forms_pass(self):
        dot = b"." + b"agent-work"
        for index, prefix in enumerate((b"", b"$PWD/", b"${REPO}/", b"foo/")):
            with self.subTest(prefix=prefix):
                root = self.stage(f"agent-work-relative-ok-{index}")
                self.put(root, "build.sh", b"scratch=" + prefix + dot + b"/tmp\n")
                report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source")
                self.assertEqual([], report.violations, self.reasons(report))

    def test_scoped_exemptions_cover_only_their_marker(self):
        manifest = json.loads(
            (HERE / "game-asset-manifest.json").read_text(encoding="utf-8")
        )
        todo = "gpu/third_party/imgui/docs/TODO.txt"
        self.assertTrue(
            any(re.search(item["path"], todo) for item in manifest["content_dev_exemptions"])
        )
        root = self.stage("scoped-exempt")
        # The vendored TODO may say "pagedown/home/end"; it is exempt from "/home/" only.
        self.put(root, todo, b"pagedown/home/end\n")
        self.assertEqual(
            [], gate.run_gate(root, HERE / "game-asset-manifest.json", "source").violations
        )
        # Exemption is source-only: a shipped stage is still checked.
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertTrue(any("/home/" in v.reason for v in report.violations), self.reasons(report))
        # Another generic marker is not covered by the "/home/" exemption.
        root = self.stage("scoped-exempt-mnt")
        self.put(root, todo, b"exec /mnt/" + b"Example/Game\n")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source")
        self.assertTrue(any("/mnt/" in v.reason for v in report.violations), self.reasons(report))
        # The private overlay's markers are never covered by a tracked exemption.
        marker = "owner" + "ident"
        overlay = self.tmp / "overlay-exempt.json"
        overlay.write_text(
            json.dumps({"schema": 1, "content_dev_markers": [marker]}), encoding="utf-8"
        )
        root = self.stage("scoped-exempt-overlay")
        self.put(root, todo, b"pagedown/home/end " + marker.encode() + b"\n")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source", overlay)
        self.assertTrue(any(marker in v.reason for v in report.violations), self.reasons(report))

    def test_exemptions_cannot_name_overlay_markers(self):
        overlay = self.tmp / "overlay-names.json"
        overlay.write_text(
            json.dumps({"schema": 1, "content_dev_markers": ["privatehost"]}), encoding="utf-8"
        )
        self.manifest["content_dev_exemptions"] = [
            {"path": r"(^|/)docs/", "markers": ["privatehost"]}
        ]
        self.write_manifest()
        root = self.stage("exemption-overlay-name")
        self.put(root, "docs/x.md", b"clean\n")
        with self.assertRaises(gate.ManifestError):
            gate.run_gate(root, self.manifest_path, "source", overlay)
        self.manifest["content_dev_exemptions"] = [
            {"path": r"(^|/)docs/", "markers": ["/mnt/"]}
        ]
        self.write_manifest()
        self.assertEqual([], gate.run_gate(root, self.manifest_path, "source", overlay).violations)

    def test_source_export_exclude_paths_are_enforced(self):
        root = self.stage("source-exclude")
        self.put(root, "tools/launcher-shot.sh", b"#!/bin/sh\n")
        source = gate.run_gate(root, HERE / "game-asset-manifest.json", "source")
        self.assertTrue(any("source-export excluded path" in v.reason for v in source.violations))
        release = gate.run_gate(root, HERE / "game-asset-manifest.json", "release")
        self.assertEqual([], release.violations)

    def test_tracked_manifest_lists_export_exclusions(self):
        manifest = json.loads((HERE / "game-asset-manifest.json").read_text(encoding="utf-8"))
        patterns = {
            item["pattern"] for item in manifest["source_export"]["exclude_paths"]
        }
        for name in ("launcher-shot.sh", "overlay-cycle-shot.sh", "overlay-shot.sh"):
            self.assertIn(rf"^tools/{name.replace('.', r'\.')}$", patterns)

    def test_source_export_script_is_runnable(self):
        script = REPO / "packaging/release/export-source.sh"
        self.assertTrue(script.is_file())
        self.assertTrue(os.access(script, os.X_OK))
        subprocess.run(["bash", "-n", str(script)], check=True)
        text = script.read_text(encoding="utf-8")
        self.assertIn(".build/source-export", text)
        self.assertIn("SOURCE_EXPORT_DIR", text)
        self.assertNotIn(".agent-work/source-export", text)

    def test_self_exemptions_are_narrow(self):
        manifest = json.loads((HERE / "game-asset-manifest.json").read_text(encoding="utf-8"))
        tracked = set(manifest["content_dev_markers"])
        for pattern in manifest.get("content_dev_exempt_paths", []):
            self.assertNotEqual(r"(^|/)packaging/release/", pattern)
            self.assertTrue(pattern.endswith("$"), pattern)
        for item in manifest.get("content_dev_exemptions", []):
            pattern = item["path"]
            self.assertTrue(pattern.endswith("$"), pattern)
            self.assertNotIn(".*", pattern)
            self.assertTrue(set(item["markers"]) <= tracked, item)
            self.assertTrue(item["markers"], item)
        for pattern in manifest.get("source_exempt_paths", []):
            self.assertTrue(pattern.endswith("$"), pattern)

    def test_extra_manifest_missing_fails_closed(self):
        root = self.stage()
        self.put(root, "README.md", b"clean\n")
        with self.assertRaises(gate.ManifestError):
            gate.run_gate(
                root, HERE / "game-asset-manifest.json", "source",
                self.tmp / "missing-extra.json",
            )

    def test_extra_manifest_patterns_scan_exempt_gate_files(self):
        extra = self.tmp / "private-extra.json"
        extra.write_text(json.dumps({
            "schema": 1,
            "source_export": {
                "doc_forbidden_patterns": [
                    {"pattern": r"private-host\.example", "reason": "private host detail"}
                ]
            },
        }), encoding="utf-8")
        root = self.stage("extra-exempt")
        self.put(root, "packaging/release/test_asset_gate.py", b"private-host.example\n")
        self.put(root, "packaging/release/game-asset-manifest.json", b"private-host.example\n")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source", extra)
        self.assertEqual(2, sum(1 for v in report.violations if "private host detail" in v.reason))

    def test_extra_manifest_content_marker_scans_exempt_gate_file(self):
        extra = self.tmp / "private-marker.json"
        extra.write_text(json.dumps({
            "schema": 1,
            "content_dev_markers": ["private-marker"],
        }), encoding="utf-8")
        root = self.stage("extra-marker")
        self.put(root, "packaging/release/game-asset-manifest.json", b"private-marker\n")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source", extra)
        self.assertTrue(any("private-marker" in v.reason for v in report.violations))

    def test_extra_manifest_source_deny_path_is_additive(self):
        extra = self.tmp / "private-path.json"
        extra.write_text(json.dumps({
            "schema": 1,
            "source_export": {
                "deny_paths": [
                    {"pattern": r"(^|/)private-area(/|$)", "reason": "private area"}
                ]
            },
        }), encoding="utf-8")
        root = self.stage("extra-path")
        self.put(root, "private-area/file.txt", b"x")
        report = gate.run_gate(root, HERE / "game-asset-manifest.json", "source", extra)
        self.assertTrue(any("private area" in v.reason for v in report.violations))

    def test_cli_extra_manifest(self):
        extra = self.tmp / "private-cli.json"
        extra.write_text(json.dumps({
            "schema": 1,
            "source_export": {
                "doc_forbidden_patterns": [
                    {"pattern": r"cli-private\.example", "reason": "cli private detail"}
                ]
            },
        }), encoding="utf-8")
        root = self.stage("extra-cli")
        self.put(root, "docs/notes.md", b"cli-private.example\n")
        out = io.StringIO()
        err = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            rc = gate.main([
                "--mode", "source", "--extra-manifest", str(extra), str(root),
            ])
        self.assertEqual(1, rc)
        self.assertIn("cli private detail", out.getvalue())

        linux = (REPO / "packaging/linux/build.sh").read_text(encoding="utf-8")
        self.assertEqual(2, linux.count("packaging/release/asset-gate.py"))
        self.assertLess(linux.index('ln -sfn AppRun "$appdir/Robot-vs-exMBO"'),
                        linux.rindex("packaging/release/asset-gate.py"))

        portable = (REPO / "packaging/deck/build-portable.sh").read_text(encoding="utf-8")
        windows = (REPO / "packaging/windows/package.sh").read_text(encoding="utf-8")
        self.assertIn("packaging/release/asset-gate.py", portable)
        self.assertIn("packaging/release/asset-gate.py", windows)
        self.assertLess(portable.index("asset_gate \"$stage\""), portable.index("install_runtime \"$SNAP/src/out\""))

    def test_missing_target_fails_closed(self):
        with self.assertRaises(gate.ManifestError):
            gate.run_gate(self.tmp / "does-not-exist", self.manifest_path, "release")

    def test_source_mode_passes_clean_export(self):
        root = self.stage()
        self.put(root, "README.md", b"Clean source tree.\n")
        self.put(root, "src/main.c", b"int main(void) { return 0; }\n")
        self.put(root, "assets/glyphs/tiny.spg", b"GLYPH")
        self.assertEqual([], self.gate_report(root, "source").violations)

    def test_source_mode_denies_homelab_and_lan_ip(self):
        for text in (b"see build.example.lan\n", b"host 192.168.0.10\n", b"server boxes.example.lan\n"):
            with self.subTest(text=text):
                root = self.stage("src-" + str(abs(hash(text))))
                self.put(root, "docs/notes.md", text)
                self.assertTrue(self.gate_report(root, "source").violations)

    def test_source_mode_denies_secrets(self):
        root = self.stage()
        self.put(root, "docs/key.pem", b"not-a-real-key")
        self.assertTrue(any("secret path" in v.reason for v in self.gate_report(root, "source").violations))
        root = self.stage("src-secret-text")
        self.put(root, "src/config.py", b'TOKEN = "ghp_' + b"A" * 36 + b'"\n')
        self.assertTrue(any("GitHub token" in v.reason for v in self.gate_report(root, "source").violations))
        root = self.stage("src-private-key")
        self.put(root, "src/key.txt", b"-----BEGIN OPENSSH PRIVATE KEY-----\n")
        self.assertTrue(any("private key" in v.reason for v in self.gate_report(root, "source").violations))

    def test_source_mode_denies_private_paths(self):
        for name in (".git/HEAD", "out/build/thing", "launcher-rust/target/release/x", "known_hosts"):
            with self.subTest(name=name):
                root = self.stage("src-path-" + name.replace("/", "-").replace(".", "dot"))
                self.put(root, name, b"x")
                self.assertTrue(any("denied path" in v.reason for v in self.gate_report(root, "source").violations))

    def test_tracked_manifest_is_valid(self):
        manifest = gate.Manifest.load(HERE / "game-asset-manifest.json")
        self.assertTrue(manifest.deny_paths)
        self.assertTrue(manifest.denied)
        self.assertTrue(manifest.allow_files)

    def test_tracked_manifest_pins_generator_glyph(self):
        manifest = gate.Manifest.load(HERE / "game-asset-manifest.json")
        glyph = REPO / "assets/glyphs/mbon_xbox.spg"
        entry = next(
            e for e in manifest.allow_files if e["suffix"] == "assets/glyphs/mbon_xbox.spg"
        )
        self.assertEqual(hashlib.sha256(glyph.read_bytes()).hexdigest(), entry["sha256"])

    def test_tracked_manifest_owner_art_hashes(self):
        manifest = gate.Manifest.load(HERE / "game-asset-manifest.json")
        for suffix in (
            "launcher-rust/assets/background.png",
            "launcher-rust/assets/robot-vs-exmbo.png",
            "launcher/robot-vs-exmbo.png",
            "launcher/robot-vs-exmbo-port.png",
        ):
            path = REPO / suffix
            entry = next(e for e in manifest.allow_files if e["suffix"] == suffix)
            self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), entry["sha256"])

    def test_denied_path_does_not_need_to_be_rooted(self):
        root = self.stage()
        self.put(root, "Robot-vs-exMBO/usr/share/exmbo/patches/MBON.xml", b"<xml/>")
        self.assertTrue(any("denied path" in v.reason for v in self.gate_report(root).violations))


if __name__ == "__main__":
    unittest.main()
