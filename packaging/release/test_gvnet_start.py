#!/usr/bin/env python3
"""Behavioural tests for tools/gvnet-start.sh (rc11 security-review nits N1-N4).

Run with: python3 -m unittest discover -s packaging/release -p 'test_*.py'
The script is sourced in bash; nothing is started and no port is bound.
"""

from __future__ import annotations

import os
import shutil
import stat
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
SCRIPT = REPO / "tools" / "gvnet-start.sh"
TMP_ROOT = REPO / ".agent-work" / "tmp"


class GvnetStartTests(unittest.TestCase):
    def setUp(self):
        TMP_ROOT.mkdir(parents=True, exist_ok=True)
        self.tmp = Path(tempfile.mkdtemp(prefix="gvnet-start-test-", dir=TMP_ROOT))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def run_bash(self, body: str, env: dict[str, str] | None = None,
                 path_prepend: Path | None = None,
                 override_path: bool = False) -> subprocess.CompletedProcess:
        environment = os.environ.copy()
        for name in ("EXMBO_GVNET_NAME", "EXMBO_GVNET_STATUS_PORT", "EXMBO_DATA_DIR",
                     "EXMBO_SERVER_MANAGED", "EXMBO_GVNET_LOG"):
            environment.pop(name, None)
        if override_path:
            environment["PATH"] = ""
        if path_prepend is not None:
            environment["PATH"] = f"{path_prepend}:{environment.get('PATH', '')}"
        if env:
            environment.update(env)
        return subprocess.run(
            ["bash", "-c", f'source "{SCRIPT}"\n{body}'],
            capture_output=True, text=True, check=False, env=environment,
        )

    def test_bash_syntax(self):
        result = subprocess.run(["bash", "-n", str(SCRIPT)], capture_output=True, text=True,
                                check=False)
        self.assertEqual(0, result.returncode, result.stderr)

    # N2: the default announced name is neutral; the host name is never consulted.
    def test_default_name_never_uses_the_hostname(self):
        bin_dir = self.tmp / "bin"
        bin_dir.mkdir()
        marker = self.tmp / "hostname-was-called"
        hostname = bin_dir / "hostname"
        hostname.write_text(f'#!/bin/sh\n: > "{marker}"\nprintf "leaky-host\\n"\n')
        hostname.chmod(0o755)
        result = self.run_bash("gvnet_default_name", path_prepend=bin_dir)
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertEqual("Robot vs exMBO host\n", result.stdout)
        self.assertNotIn("leaky-host", result.stdout + result.stderr)
        self.assertFalse(marker.exists(), "the host name was consulted")

    def test_the_online_wrapper_uses_the_neutral_name(self):
        # tools/online.sh (checkout/Deck) sources this script; it must not announce the host
        # name either.
        text = (REPO / "tools" / "online.sh").read_text(encoding="utf-8")
        self.assertIn('--name "$(gvnet_default_name)"', text)
        self.assertNotIn("EXMBO_GVNET_NAME:-$(hostname", text)

    def test_an_explicit_name_is_used(self):
        result = self.run_bash('gvnet_default_name', env={"EXMBO_GVNET_NAME": "My Room"})
        self.assertEqual("My Room\n", result.stdout)

    # N1: log paths are shown relative to the data dir or in ~/ form, never in full.
    def test_display_path_is_relative(self):
        # Built at runtime so the public source export carries no absolute home literal
        # (the same rule log_bundle.rs follows for its workspace fixtures).
        home = "/" + "home/user"
        cases = [
            ({"EXMBO_DATA_DIR": "/srv/exmbo"}, "/srv/exmbo/out/gvnet-server.log",
             "data/out/gvnet-server.log\n"),
            ({"HOME": home}, f"{home}/.local/share/exmbo/out/g.log",
             "~/.local/share/exmbo/out/g.log\n"),
            ({}, "/somewhere/else/gvnet-server.log", "gvnet-server.log\n"),
        ]
        for env, path, expected in cases:
            result = self.run_bash(f'gvnet_display_path "{path}"', env=env)
            self.assertEqual(expected, result.stdout, (env, path, result.stderr))

    # N3: the status port is validated (0 or 1024..65535, no leading zeros).
    def test_status_port_validation(self):
        accepted = {"0": "0", "31336": "31336", "32336": "32336", "65535": "65535",
                    "1024": "1024"}
        rejected = ["08", "031336", "08", "1023", "65536", "99999", "abc", "31336x",
                    "-1", " 31336", "31336 "]
        for value, expected in accepted.items():
            result = self.run_bash("gvnet_status_port_base",
                                   env={"EXMBO_GVNET_STATUS_PORT": value})
            self.assertEqual(expected + "\n", result.stdout, (value, result.stderr))
            self.assertEqual("", result.stderr, (value, result.stderr))
        for value in rejected:
            result = self.run_bash("gvnet_status_port_base",
                                   env={"EXMBO_GVNET_STATUS_PORT": value})
            self.assertEqual("31336\n", result.stdout, (value, result.stderr))
            self.assertIn("invalid EXMBO_GVNET_STATUS_PORT", result.stderr, value)
        result = self.run_bash("gvnet_status_port_base")
        self.assertEqual("31336\n", result.stdout)

    def test_status_port_fallback_stays_in_range(self):
        # 65535 busy would otherwise overflow to 65536; the function returns 0 instead.
        # The port probe is stubbed, so no socket is opened by this test.
        result = self.run_bash(
            "gvnet_server_up() { return 0; }\ngvnet_status_port_for 31333",
            env={"EXMBO_GVNET_STATUS_PORT": "65535"},
        )
        self.assertEqual("0\n", result.stdout, result.stderr)
        # A free 65535 is accepted as-is.
        result = self.run_bash(
            "gvnet_server_up() { return 1; }\ngvnet_status_port_for 31333",
            env={"EXMBO_GVNET_STATUS_PORT": "65535"},
        )
        self.assertEqual("65535\n", result.stdout, result.stderr)

    # N4: log creation fails closed on a symlink, a non-regular file or chmod failure.
    def test_log_refuses_a_symlink(self):
        victim = self.tmp / "victim"
        victim.write_text("keep")
        link = self.tmp / "gvnet-server.log"
        link.symlink_to(victim)
        result = self.run_bash(f'gvnet_log_prepare "{link}"')
        self.assertEqual(1, result.returncode, result.stderr)
        self.assertIn("symlinked gvnet-server log", result.stderr)
        self.assertEqual("keep", victim.read_text())

    def test_log_refuses_a_non_regular_file(self):
        fifo = self.tmp / "gvnet-server.log"
        os.mkfifo(fifo)
        result = self.run_bash(f'gvnet_log_prepare "{fifo}"')
        self.assertEqual(1, result.returncode, result.stderr)
        self.assertIn("not a regular file", result.stderr)

    def test_log_creates_an_owner_only_file(self):
        log = self.tmp / "data" / "out" / "gvnet-server.log"
        result = self.run_bash(f'gvnet_log_prepare "{log}"')
        self.assertEqual(0, result.returncode, result.stderr)
        self.assertTrue(log.is_file())
        self.assertEqual(0o600, stat.S_IMODE(log.stat().st_mode))

    def test_log_refuses_when_chmod_fails(self):
        bin_dir = self.tmp / "bin"
        bin_dir.mkdir()
        chmod = bin_dir / "chmod"
        chmod.write_text("#!/bin/sh\nexit 1\n")
        chmod.chmod(0o755)
        log = self.tmp / "gvnet-server.log"
        result = self.run_bash(f'gvnet_log_prepare "{log}"', path_prepend=bin_dir)
        self.assertEqual(1, result.returncode, result.stderr)
        self.assertIn("owner-only", result.stderr)

    # N5: the watcher compares process identity, not just the PID number.
    def test_process_identity_helpers_work(self):
        result = self.run_bash('gvnet_proc_start $$; gvnet_proc_exe $$')
        lines = result.stdout.splitlines()
        self.assertEqual(2, len(lines), result.stdout + result.stderr)
        self.assertTrue(lines[0].isdigit(), lines)
        self.assertTrue(lines[1].startswith("/"), lines)


if __name__ == "__main__":
    unittest.main()
