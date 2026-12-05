#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Runner switch: call the Rust port of a step when it is installed, else the Python one.

`EXMBO_PORT_RUNNER` points at a development `exmbo-run`; by default
`bin/exmbo-run` (packaged) and `out/exmbo-run` (built) are tried.
`EXMBO_PYTHON_RUNNER=1` forces the Python path for A/B testing, and a binary that does not
list a step (an older runner) falls back for that step only.

The wrappers keep the Python call sites' signatures, so `run.py` reads the same with either
implementation. They are thin: each call runs `exmbo-run <step>` and converts its JSON.
"""
import json
import os
import subprocess
import sys
import tempfile
from functools import lru_cache
from pathlib import Path

PORT = Path(__file__).resolve().parent.parent
WINDOWS = sys.platform == 'win32'
SUFFIX = '.exe' if WINDOWS else ''
# The runner switch's env names (the Rust side's single source is port-core/src/env.rs).
# The pre-rename SANCTUARY_* names are still accepted through the same rules as every other
# entry point: an empty EXMBO_* is unset, and a disagreement about a security path is refused.
try:  # `port_api` is imported both as `scripts.port_api` and as a top-level module.
    from . import env_compat
except ImportError:  # pragma: no cover - the scripts folder is on sys.path at runtime
    import env_compat

PORT_RUNNER_ENV = 'EXMBO_PORT_RUNNER'
PYTHON_RUNNER_ENV = 'EXMBO_PYTHON_RUNNER'
LEGACY = env_compat.LEGACY
NEW = env_compat.NEW


def _configured(name):
    if not name.startswith(NEW):
        return os.environ.get(name)
    try:
        return env_compat.resolve(name[len(NEW):], os.environ)
    except env_compat.EnvConflict as error:
        raise SystemExit(f'error: {error}') from error


def _with_aliases(environ):
    try:
        return env_compat.resolve_all(environ)[0]
    except env_compat.EnvConflict as error:
        raise SystemExit(f'error: {error}') from error


def _binary():
    override = _configured(PORT_RUNNER_ENV)
    if override:
        # An absolute path only: a bare name would be resolved through PATH by execvp, so a
        # relative override is refused instead of running whatever the caller's PATH finds.
        candidate = Path(override)
        return candidate if candidate.is_absolute() and candidate.is_file() else None
    for base in (PORT / 'bin', PORT / 'out'):
        candidate = base / f'exmbo-run{SUFFIX}'
        if candidate.is_file():
            return candidate
    return None


def binary():
    """The installed runner (`run.py` uses this for `run_script`), or None."""
    return _binary()


@lru_cache(maxsize=4)
def _steps(binary):
    try:
        result = subprocess.run([str(binary), '--list'], stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True,
                                encoding='utf-8', timeout=10, creationflags=_no_console())
    except (OSError, subprocess.SubprocessError):
        return frozenset()
    if result.returncode:
        return frozenset()
    return frozenset(line.strip() for line in result.stdout.splitlines() if line.strip())


def enabled(step):
    """Whether this step runs in Rust: the switch is on, a binary exists, and it has the step."""
    if _configured(PYTHON_RUNNER_ENV) == '1':
        return False
    binary = _binary()
    return binary is not None and step in _steps(binary)


def _no_console():
    # A windowed launcher child must not open a console (run.py's no_console()).
    return getattr(subprocess, 'CREATE_NO_WINDOW', 0) if WINDOWS else 0


def _run(step, args, result_json=False):
    """Run `exmbo-run <step> <args>`; returns the JSON it wrote or printed.

    `result_json`: messages go to stdout and are forwarded; the JSON goes to a temp file (used by
    steps that print progress, like the update view and the patch restriction).
    """
    binary = _binary()
    if binary is None:
        raise RuntimeError(f'exmbo-run not found for {step}')
    result_path = None
    command = [str(binary), step, *map(str, args)]
    if result_json:
        handle, result_path = tempfile.mkstemp(prefix='port-run-', suffix='.json')
        os.close(handle)
        command += ['--result-json', result_path]
    result = subprocess.run(
        command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
        text=True, encoding='utf-8', timeout=3600,
        env={**_with_aliases(os.environ), 'PYTHONIOENCODING': 'utf-8'}, creationflags=_no_console())
    if result.returncode:
        message = (result.stderr or result.stdout).strip() or f'{step} failed'
        # Rust prints `error: <message>`; `run.py`'s clean failures print the message alone.
        if message.startswith('error: '):
            message = message[len('error: '):]
        raise RuntimeError(message)
    if result_json:
        try:
            text = Path(result_path).read_text(encoding='utf-8')
        finally:
            Path(result_path).unlink(missing_ok=True)
        if result.stdout:
            sys.stdout.write(result.stdout)
            sys.stdout.flush()
    else:
        text = result.stdout
    return json.loads(text) if text.strip() else None


# --- graphics_options -------------------------------------------------------------------------

def read_ini(path):
    if enabled('graphics-options'):
        return _run('graphics-options', ['read-ini', path])
    import graphics_options
    return graphics_options.read_ini(path)


def graphics_prepare(config, state_path, extra=()):
    if enabled('graphics-options'):
        args = ['prepare', config, state_path]
        for name in extra:
            args += ['--extra', name]
        result = _run('graphics-options', args)
        return result['options'], result['reverted']
    import graphics_options
    return graphics_options.prepare(config, state_path, extra)


def patch_names(names, options):
    if enabled('graphics-options'):
        return _run('graphics-options', ['patch-names', '--names-json', json.dumps(names),
                                         '--options-json', json.dumps(options)])
    import graphics_options
    return graphics_options.patch_names(names, options)


def restrict_to_available(names, available):
    if enabled('graphics-options'):
        # `patches.available_patches` returns a set, which `json` does not encode.
        return _run('graphics-options', ['restrict', '--names-json', json.dumps(names),
                                         '--available-json', json.dumps(sorted(available))],
                    result_json=True)
    import graphics_options
    return graphics_options.restrict_to_available(names, available)


def applied_engine_fps(names):
    if enabled('graphics-options'):
        return _run('graphics-options', ['applied-engine-fps', '--names-json', json.dumps(names)])
    import graphics_options
    return graphics_options.applied_engine_fps(names)


def graphics_environment(options):
    if enabled('graphics-options'):
        return _run('graphics-options', ['environment', '--options-json', json.dumps(options)])
    import graphics_options
    return graphics_options.environment(options)


# --- game_profiles ----------------------------------------------------------------------------

def game_profile(game):
    if enabled('game-profiles'):
        profile = _run('game-profiles', ['profile', game])
        # The Python profile's `modules` is a tuple; keep the same type for callers that compare.
        if 'modules' in profile:
            profile['modules'] = tuple(profile['modules'])
        return profile
    import game_profiles
    return game_profiles.profile(game)


def title_id(game):
    if enabled('game-profiles'):
        return _run('game-profiles', ['title-id', game])
    import game_profiles
    return game_profiles.title_id(game)


def module_path(game, name):
    if enabled('game-profiles'):
        path = _run('game-profiles', ['module-path', game, name])
        return Path(path) if path else None
    import game_profiles
    return game_profiles.module_path(game, name)


# --- gamepad ----------------------------------------------------------------------------------

def gamepad_resolve(choice, probe_output=''):
    if enabled('gamepad'):
        style, faces, name = _run('gamepad', ['resolve', choice, '--probe-output', probe_output])
        return style, faces, name
    import gamepad
    return gamepad.resolve(choice, probe_output)


# --- guest_memory -----------------------------------------------------------------------------

def physical_memory_mb():
    if enabled('guest-memory'):
        return _run('guest-memory', ['physical-memory-mb'])
    import guest_memory
    return guest_memory.physical_memory_mb()


def memory_warning(dmem_mb, physical_mb, stream_memory='cached'):
    if enabled('guest-memory'):
        args = ['warning', '--stream-memory', stream_memory]
        if dmem_mb is not None:
            args += ['--dmem-mb', dmem_mb]
        if physical_mb is not None:
            args += ['--physical-mb', str(physical_mb)]
        return _run('guest-memory', args)
    import guest_memory
    return guest_memory.memory_warning(dmem_mb, physical_mb, stream_memory)


# --- save_backup ------------------------------------------------------------------------------

def save_backup(user_dir):
    if enabled('save-backup'):
        path = _run('save-backup', ['backup', user_dir, '--json'])
        return Path(path) if path else None
    from save_backup import backup
    return backup(user_dir)


# --- game_update ------------------------------------------------------------------------------

def game_update_layered(base, update, out):
    if enabled('game-update'):
        return Path(_run('game-update', ['layered', base, update, out]))
    import game_update
    return game_update.layered(base, update, out)


def game_update_create_view(base, update, out):
    if enabled('game-update'):
        return Path(_run('game-update', ['create-view', base, update, out], result_json=True))
    import game_update
    return game_update.create_view(base, update, out)


def game_update_remove_view(path):
    if enabled('game-update'):
        _run('game-update', ['remove-view', path])
        return
    import game_update
    return game_update.remove_view(path)


# --- subprocess-style scripts -----------------------------------------------------------------

# Scripts `run_script` may hand to the Rust runner. A step the binary does not list falls back
# to Python, so this map can lead the runner's build.
RUST_SCRIPT_STEPS = {
    'content_profile.py': 'content-profile',
    'function_starts.py': 'function-starts',
    'isa_rewrite.py': 'isa-rewrite',
    'mods.py': 'mods',
    'patches.py': 'patches',
    'prepare.py': 'prepare',
}


def rust_script_step(name):
    """The Rust subcommand for a `scripts/<name>` call, or None to run the Python script."""
    step = RUST_SCRIPT_STEPS.get(name)
    return step if step and enabled(step) else None
