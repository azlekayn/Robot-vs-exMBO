"""The runner switch: ported steps run in Rust when the runner is installed, and
EXMBO_PYTHON_RUNNER=1 forces the Python fallback.

Skipped unless EXMBO_PORT_RUNNER points at a built `exmbo-run`, so ordinary CI stays
green without one.
"""
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

import paths  # noqa: F401 (puts scripts/ on sys.path)
REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO))
import port_api

RUNNER = os.environ.get(port_api.PORT_RUNNER_ENV)


def sfo(title='CUSA18758', param=7):
    keys = b'TITLE_ID\0USER_DEFINED_PARAM_1\0'
    text = title.encode() + b'\0'
    key_start = 20 + 2 * 16
    value_start = key_start + len(keys)
    entries = [
        struct.pack('<HHIII', 0, 0x204, len(text), len(text), 0),
        struct.pack('<HHIII', 9, 0x404, 4, 4, len(text)),
    ]
    return (b'\0PSF' + struct.pack('<IIII', 0x101, key_start, value_start, 2)
            + b''.join(entries) + keys + text + struct.pack('<I', param))


def make_game(root):
    game = Path(root) / 'CUSA18758'
    (game / 'sce_sys').mkdir(parents=True)
    (game / 'sce_module').mkdir()
    (game / 'sce_sys' / 'param.sfo').write_bytes(sfo())
    (game / 'eboot.bin').write_bytes(b'eboot')
    (game / 'sce_module' / 'libc.prx').write_bytes(b'libc')
    return game


@unittest.skipUnless(RUNNER and Path(RUNNER).is_file(), 'no exmbo-run binary')
class PortSwitchTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.game = make_game(self.temp.name)
        os.environ[port_api.PORT_RUNNER_ENV] = RUNNER
        os.environ.pop(port_api.PYTHON_RUNNER_ENV, None)

    def tearDown(self):
        os.environ.pop(port_api.PYTHON_RUNNER_ENV, None)
        self.temp.cleanup()

    def test_content_profile_runs_in_rust_and_matches_python(self):
        import run

        rust_out = Path(self.temp.name) / 'rust'
        python_out = Path(self.temp.name) / 'python'
        rust_text = run.run_script('content_profile.py', self.game, '--out', rust_out,
                                   '--sku', 'full', capture=True)
        with mock.patch.dict(os.environ, {port_api.PYTHON_RUNNER_ENV: '1'}):
            python_text = run.run_script('content_profile.py', self.game, '--out', python_out,
                                         '--sku', 'full', capture=True)
        self.assertEqual(rust_text, python_text)
        self.assertEqual((rust_out / 'content.bin').read_bytes(),
                         (python_out / 'content.bin').read_bytes())
        self.assertEqual((rust_out / 'content-profile.json').read_bytes(),
                         (python_out / 'content-profile.json').read_bytes())

    def test_wrappers_match_the_python_modules(self):
        import game_profiles
        import graphics_options

        self.assertEqual(port_api.game_profile(self.game), game_profiles.profile(self.game))
        self.assertEqual(port_api.title_id(self.game), game_profiles.title_id(self.game))
        self.assertEqual(port_api.module_path(self.game, 'libc.prx'),
                         game_profiles.module_path(self.game, 'libc.prx'))
        ini = Path(self.temp.name) / 'sanctuary.ini'
        ini.write_text('render_resolution=1440p\nengine_fps=240\n', encoding='utf-8')
        self.assertEqual(port_api.read_ini(ini), graphics_options.read_ini(ini))

    def test_restrict_accepts_the_set_patches_returns(self):
        import graphics_options

        names = ['LAN Battle in ONLINE BATTLE', 'Resolution Patch - 1440p']
        available = {'LAN Battle in ONLINE BATTLE'}
        self.assertEqual(port_api.restrict_to_available(names, available),
                         graphics_options.restrict_to_available(names, available))

    def test_a_relative_runner_override_is_refused(self):
        # execvp would search PATH for a bare name; only an absolute path is accepted.
        with mock.patch.dict(os.environ, {port_api.PORT_RUNNER_ENV: 'exmbo-run'}):
            self.assertIsNone(port_api.binary())
            self.assertFalse(port_api.enabled('content-profile'))

    def test_patches_script_maps_to_the_patches_step(self):
        self.assertEqual(port_api.RUST_SCRIPT_STEPS.get('patches.py'), 'patches')

    def test_phase5_scripts_map_to_their_steps(self):
        for script, step in (('isa_rewrite.py', 'isa-rewrite'),
                             ('function_starts.py', 'function-starts'),
                             ('mods.py', 'mods')):
            self.assertEqual(port_api.RUST_SCRIPT_STEPS.get(script), step)
            self.assertEqual(port_api.rust_script_step(script), step)

    def test_python_runner_switch_forces_the_fallback(self):
        self.assertTrue(port_api.enabled('content-profile'))
        with mock.patch.dict(os.environ, {port_api.PYTHON_RUNNER_ENV: '1'}):
            self.assertFalse(port_api.enabled('content-profile'))
            self.assertIsNone(port_api.rust_script_step('content_profile.py'))


@unittest.skipIf(os.name == 'nt', 'the stub runner is a POSIX script')
class ProgressPassthroughTest(unittest.TestCase):
    """run.py and port_api must not swallow the runner's progress lines.

    The launcher parses `{"type":"progress",...}` from run.py's stdout. A Rust runner runs a
    stage's work, so its stdout has to reach run.py's stdout too; `port_api._run(result_json=True)`
    explicitly forwards the runner's stdout after reading its JSON result.
    """

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.runner = Path(self.temp.name) / 'fake-exmbo-run'
        self.runner.write_text(
            '#!' + sys.executable + '\n'
            'import json, sys\n'
            'line = json.dumps({"type": "progress", "step": 1, "steps": 6,\n'
            '                   "name": "Reading the game image", "pct": 0})\n'
            'if "--list" in sys.argv:\n'
            '    print("prepare")\n'
            '    print("graphics-options")\n'
            '    raise SystemExit(0)\n'
            'if sys.argv[1] == "prepare":\n'
            '    print(line, flush=True)\n'
            '    print(json.dumps({"type": "progress", "step": 1, "steps": 6,\n'
            '                      "name": "Reading the game image", "pct": 100}), flush=True)\n'
            '    raise SystemExit(0)\n'
            'if sys.argv[1] == "graphics-options":\n'
            '    target = sys.argv[sys.argv.index("--result-json") + 1]\n'
            '    print(line, flush=True)\n'
            '    open(target, "w", encoding="utf-8").write(json.dumps(["LAN Battle"]))\n'
            '    raise SystemExit(0)\n'
            'raise SystemExit(2)\n',
            encoding='utf-8',
        )
        self.runner.chmod(0o755)
        self.env = mock.patch.dict(os.environ, {
            port_api.PORT_RUNNER_ENV: str(self.runner),
            port_api.PYTHON_RUNNER_ENV: '',
        })
        self.env.start()

    def tearDown(self):
        self.env.stop()
        self.temp.cleanup()

    def test_run_script_leaves_the_runner_progress_on_stdout(self):
        code = (
            'import run\n'
            'run.run_script("prepare.py", "game", "--out", "out")\n'
        )
        result = subprocess.run(
            [sys.executable, '-c', code], cwd=REPO, env=os.environ.copy(),
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            text=True, encoding='utf-8',
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('"type": "progress"', result.stdout)
        self.assertIn('"pct": 100', result.stdout)

    def test_result_json_forwards_progress_while_returning_the_json(self):
        import contextlib
        import io
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            names = port_api.restrict_to_available(['LAN Battle'], {'LAN Battle'})
        self.assertEqual(names, ['LAN Battle'])
        self.assertIn('"type": "progress"', out.getvalue())


class AliasTests(unittest.TestCase):
    def clean(self):
        for key in (port_api.PYTHON_RUNNER_ENV, 'SANCTUARY_PYTHON_RUNNER'):
            os.environ.pop(key, None)

    def test_an_empty_new_runner_switch_falls_back_to_the_legacy_one(self):
        self.clean()
        try:
            with mock.patch.dict(os.environ, {
                port_api.PYTHON_RUNNER_ENV: '',
                'SANCTUARY_PYTHON_RUNNER': '1',
            }):
                self.assertEqual(port_api._configured(port_api.PYTHON_RUNNER_ENV), '1')
        finally:
            self.clean()

    def test_a_security_path_conflict_is_refused(self):
        self.clean()
        try:
            with mock.patch.dict(os.environ, {
                'EXMBO_MODS_DIR': '/one', 'SANCTUARY_MODS_DIR': '/two',
            }):
                with self.assertRaises(SystemExit):
                    port_api._with_aliases(os.environ)
        finally:
            self.clean()


if __name__ == '__main__':
    unittest.main()
