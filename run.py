#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Prepares the game image and starts exmbo (Windows and Linux; run.sh wraps it on Linux).

Environment variables (EXMBO_GAME_DIR, EXMBO_DATA_DIR, EXMBO_PATCHES, EXMBO_MODS_*,
EXMBO_USER_DIR, ...). Extra arguments go to exmbo.
The in-game "Apply and restart" runs this script again through EXMBO_RESTART_COMMAND;
`--after PID` waits for the previous game process to end first (its GPU device and memory).
"""
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import time

from scripts.env_compat import EnvConflict
from scripts.env_compat import normalize as normalize_legacy_environment
from scripts import migrate

try:
    normalize_legacy_environment()
except EnvConflict as error:
    print(f'error: {error}', file=sys.stderr)
    sys.exit(2)

WINDOWS = sys.platform == 'win32'
EXE_SUFFIX = '.exe' if WINDOWS else ''
if WINDOWS:
    import ctypes

PORT = Path(__file__).resolve().parent
sys.path.insert(0, str(PORT / 'scripts'))
# The runner switch: ported steps run in Rust when the runner is installed; EXMBO_PYTHON_RUNNER=1
# forces Python. The fallback implementations stay below until the port is complete.
import addons
import game_files
import port_api
# The only title-id shape the cache may use; the same rule as trophies::cache_path.
TITLE_ID_RE = re.compile(r'^[A-Z]{4}[0-9]{5}$')

# Windows NTSTATUS exit codes are crashes, not exit statuses: Python reports them signed (an
# access violation is -1073741819 for 0xC0000005) and `sys.exit()` ends up as a bare 1/-1 under
# Wine. Naming them here gives a tester a code that can be searched for, and the launcher reads
# the same line back for its crash message. Only the common ones: an unknown code keeps its hex.
NTSTATUS_NAMES = {
    # The port's own runtime exit codes (src/probe.c, vk_device_lost.cpp), which are ordinary
    # process statuses rather than NTSTATUS values but are just as opaque in a tester's log.
    20: 'game initialization stopped',
    21: 'runtime import/TLS error',
    22: 'guest memory setup failed',
    23: 'GPU library assertion',
    24: 'GPU device lost',
    124: 'watchdog timeout',
    0x80000003: 'breakpoint',
    0xC0000005: 'access violation',
    0xC0000006: 'in-page error',
    0xC0000017: 'out of memory',
    0xC000001D: 'illegal instruction',
    0xC0000025: 'noncontinuable exception',
    0xC000008C: 'array bounds exceeded',
    0xC0000094: 'integer division by zero',
    0xC00000FD: 'stack overflow',
    0xC0000135: 'DLL not found',
    0xC0000139: 'entry point not found',
    0xC0000142: 'DLL initialization failed',
    0xC0000374: 'heap corruption',
    0xC0000409: 'stack buffer overrun (fast fail)',
    0xC000041D: 'unhandled exception in callback',
    0xC0000602: 'fail-fast exception',
    0xE06D7363: 'C++ exception',
}


def exit_code_label(code, windows=WINDOWS):
    """The line for a process return code: `exit code 0xC0000005 (access violation)`."""
    value = code & 0xFFFFFFFF
    if not windows:
        return f'exit code {code}'
    label = f'exit code 0x{value:08X}'
    name = NTSTATUS_NAMES.get(value)
    if name:
        return f'{label} ({name})'
    if value > 0xFF:  # a status-looking value with no name: keep both readings
        return f'{label} ({code})'
    return label


def reported_exit_status(code, windows=WINDOWS):
    """The script's own exit status: the real crash code is logged, not passed on as a status.

    Windows truncates a negative or 32-bit status in the process exit path, so returning it would
    lose it again. A deliberate small exit code (1, 2, 20, ...) is kept as it is.
    """
    value = code & 0xFFFFFFFF
    if windows and (code < 0 or value > 0xFF):
        return 1
    return code


def report_exit_code(code, windows=WINDOWS):
    """Writes the real code to the log (stderr is merged into last_run.log by the launcher)."""
    if windows and code:
        print(exit_code_label(code), file=sys.stderr, flush=True)


def fail(message):
    print(message, file=sys.stderr)
    sys.exit(1)


def wait_for(pid):
    if not WINDOWS:
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            try:
                os.kill(pid, 0)
            except ProcessLookupError:
                return
            except PermissionError:
                pass
            time.sleep(0.1)
        return
    kernel32 = ctypes.windll.kernel32
    SYNCHRONIZE = 0x00100000
    handle = kernel32.OpenProcess(SYNCHRONIZE, False, pid)
    if handle:
        kernel32.WaitForSingleObject(handle, 30000)
        kernel32.CloseHandle(handle)


def no_console():
    """Started without a console (the launcher): console programs must not open their own."""
    if not WINDOWS:
        return 0
    return 0 if ctypes.windll.kernel32.GetConsoleWindow() else subprocess.CREATE_NO_WINDOW


def parse_cpu_features(output):
    """Instruction sets `exmbo --cpu-features` reports missing ([] when complete)."""
    for line in output.splitlines():
        if line.startswith('CPU: missing '):
            return [name.strip() for name in line[len('CPU: missing '):].split(',') if name.strip()]
    return []


def deterministic_fp_wanted(env):
    """EXMBO_DETERMINISTIC_FP: exact 1/x and 1/sqrt(x) for the console's RCP/RSQRT sites (#9).

    Mirrors `cpu_deterministic_fp_policy`: unset, empty, 1, on, true and auto mean on; every other
    value means off, so a typo never silently turns the rewrite on. The exact sites are not a CPU
    feature the host can lack: Intel and AMD both have RCP/RSQRT but compute different bits."""
    value = env.get('EXMBO_DETERMINISTIC_FP')
    if not value:
        return True
    return value in ('1', 'on', 'true', 'auto')


def isa_rewrite_wanted(missing, env):
    """EXMBO_ISA_REWRITE=1 forces the ISA rewrite table, 0 disables it; otherwise the CPU decides
    (a missing instruction set, or the exact RCP/RSQRT sites every host must rewrite alike)."""
    policy = env.get('EXMBO_ISA_REWRITE')
    if policy == '0':
        return False
    if policy == '1':
        return True
    return bool(missing) or deterministic_fp_wanted(env)


def run_script(name, *args, capture=False, check=True):
    # Inside the packaged launcher executable (PyInstaller) the executable runs scripts itself.
    if rust_step := port_api.rust_script_step(name):
        command = [str(port_api.binary()), rust_step, *map(str, args)]
    else:
        script = ['--script'] if getattr(sys, 'frozen', False) else []
        command = [sys.executable, *script, str(PORT / 'scripts' / name), *map(str, args)]
    env = {**os.environ, 'PYTHONIOENCODING': 'utf-8'}
    if capture:
        result = subprocess.run(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True,
                                encoding='utf-8', env=env, creationflags=no_console())
        if not check:
            return result.returncode, result.stdout
        if result.returncode:
            report_exit_code(result.returncode)
            sys.exit(reported_exit_status(result.returncode))
        return result.stdout
    # stdin given: the output handles are passed explicitly (a windowed launcher child would
    # get none otherwise).
    result = subprocess.run(command, stdin=subprocess.DEVNULL, env=env, creationflags=no_console())
    if result.returncode:
        report_exit_code(result.returncode)
        sys.exit(reported_exit_status(result.returncode))
    return None


def launch_prefix(env):
    """Linux integrations chosen in the launcher: MangoHud is its Vulkan layer (an environment
    variable), GameMode a command that starts the game."""
    if WINDOWS:
        return []
    if env.get('EXMBO_LAUNCH_PREFIX'):  # development: e.g. "gdb -q -batch -x script --args"
        import shlex
        return shlex.split(env['EXMBO_LAUNCH_PREFIX'])
    if env.get('EXMBO_MANGOHUD') == '1':
        env.setdefault('MANGOHUD', '1')
    if env.get('EXMBO_GAMEMODE') == '1':
        if gamemode := shutil.which('gamemoderun'):
            return [gamemode]
        print('GameMode: gamemoderun not found, starting without it', flush=True)
    return []


def find_executable(name):
    """bin/ (packaged), else out/ (built with build.sh)."""
    for candidate in (PORT / 'bin' / name, PORT / 'out' / name):
        if candidate.is_file():
            return candidate
    return None


def trophies(env, out, title):
    """The trophy names for the on-screen notices, as out/trophies.tsv, which the runtime reads
    (EXMBO_TROPHY_LIST): "id<TAB>tier<TAB>group<TAB>name" per trophy.

    The launcher extracts the list from the user's own TROPHY.TRP on first run, decrypts its ESFM
    texts with the trophy key the user entered in Advanced (or one already in shadPS4's config),
    and caches the names in the data dir (`trophies/<title>.json`). Without a working key the names
    are the neutral "Trophy <id>" fallback (or absent, and the runtime uses the id)."""
    if not title or not TITLE_ID_RE.fullmatch(title):
        return
    source = Path(env.get('EXMBO_DATA_DIR', PORT)) / 'trophies' / f'{title}.json'
    try:
        trophies = json.loads(source.read_text(encoding='utf-8'))['trophies']
        lines = [f"{t['id']}\t{t.get('tier', '')}\t{t.get('group', 0)}\t{' '.join(str(t.get('name', '')).split())}\n"
                 for t in trophies]
        if not lines:
            return
        target = Path(out) / 'trophies.tsv'
        target.write_text(''.join(lines), encoding='utf-8')
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f'Trophies: no cached list ({error})', flush=True)
        return
    env.setdefault('EXMBO_TROPHY_LIST', str(target))


def graphics_ini(env):
    """exmbo.ini's values (the launcher's and the in-game menu's choices)."""
    return port_api.read_ini(env.get('EXMBO_CONFIG', ''))


# Glyph files the port draws itself (tools/brand/make_mbon_glyphs.py), by title id: MBON's button
# font atlas, laid over the game's PlayStation icons.
GLYPH_FILES = {'CUSA18683': ['mbon_xbox.spg'], 'CUSA18758': ['mbon_xbox.spg'],
               'CUSA15006': ['mbon_xbox.spg']}


def glyph_atlas(env, probe, title=None):
    """The port's optional Xbox button icons for a title in GLYPH_FILES. With an Xbox style the GPU
    core lays them over the game's PlayStation textures (EXMBO_GLYPH_ATLAS); a game with no
    GLYPH_FILES entry keeps its own icons. The style follows EXMBO_GLYPH_STYLE (off, auto,
    xbox); auto picks xbox for an Xbox-style gamepad. Returns the style."""
    own = [PORT / 'assets' / 'glyphs' / name for name in GLYPH_FILES.get(title or '', [])]
    if not own:
        return None
    # The launcher keeps its choice in exmbo.ini (glyph_style); a style set by the caller wins.
    # Unset, the icons match the controller (Xbox icons for an Xbox-style pad or a Steam Deck).
    choice = env.get('EXMBO_GLYPH_STYLE') or graphics_ini(env).get('glyph_style') or 'auto'
    if choice not in ('auto', 'xbox'):
        return None
    try:
        pad = ''
        if choice == 'auto':
            pad = subprocess.run([str(probe), '--gamepad'], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                 text=True, timeout=15, creationflags=no_console()).stdout
        style, _faces, name = port_api.gamepad_resolve(choice, pad)
    except Exception as error:  # noqa: BLE001  (icons only)
        print(f'Glyphs: {error}; the game keeps its own button icons', flush=True)
        return None
    if style != 'xbox':
        print('Glyphs: the game keeps its own (PlayStation) button icons', flush=True)
        return None
    files = [p for p in own if p.is_file()]
    if not files:
        print('Glyphs: the game keeps its own (PlayStation) button icons', flush=True)
        return None
    env['EXMBO_GLYPH_ATLAS'] = ';'.join(str(p) for p in files)
    print(f'Glyphs: xbox{f" ({name})" if name else ""}, the port\'s Xbox icons over the game\'s PlayStation ones',
          flush=True)
    return 'xbox'


PREPARE_CACHE_SCHEMA = 1
PREPARE_SCRIPTS = ('prepare.py', 'link_libc.py', 'link_modules.py', 'function_starts.py',
                   'isa_rewrite.py', 'content_profile.py', 'game_profiles.py', 'boot_linked.py',
                   'game_files.py')
PREPARE_OUTPUTS = ('analysis.json', 'boot.bin', 'eboot.elf', 'entry.bin', 'boot-libc.bin',
                   'libc-link.json', 'boot-linked.bin', 'link.json')


def file_sha(path):
    try:
        digest = hashlib.sha256()
        with Path(path).open('rb') as stream:
            for block in iter(lambda: stream.read(1 << 20), b''):
                digest.update(block)
        return digest.hexdigest()
    except OSError:
        return ''


def script_hashes():
    return {name: file_sha(PORT / 'scripts' / name) for name in PREPARE_SCRIPTS}


def prepare_key(game, profile, env, missing):
    """What the linked image and its metadata depend on; a changed input reruns the stages."""
    modules = []
    for name in profile['modules']:
        path = port_api.module_path(game, name) or game_files.file(game, f'sce_module/{name}')
        modules.append([name, file_sha(path)])
    return {
        'schema': PREPARE_CACHE_SCHEMA,
        'platform': sys.platform,
        'scripts': script_hashes(),
        'game_eboot': file_sha(game_files.file(game, 'eboot.bin')),
        'modules': modules,
        'profile': profile['name'],
        'profile_modules': list(profile['modules']),
        'sku': env.get('EXMBO_CONTENT_SKU', 'full'),
        'functions': WINDOWS,
        'isa': isa_rewrite_wanted(missing, env),
    }


def cache_outputs(out):
    names = list(PREPARE_OUTPUTS)
    names += ['content.bin', 'content-profile.json']
    if WINDOWS:
        names.append('functions.bin')
    return [out / name for name in names]


def read_json(path):
    try:
        return json.loads(Path(path).read_text(encoding='utf-8'))
    except (OSError, ValueError):
        return None


def write_json(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + '.tmp')
    temporary.write_text(json.dumps(value, indent=2, sort_keys=True) + '\n', encoding='utf-8')
    os.replace(temporary, path)


# The table's own header magic (scripts/isa_rewrite.py); the loader understands only this one, so a
# table left by an older build must be rewritten rather than handed to it.
ISA_TABLE_MAGIC = b'G3ISA4\0\0'


def isa_table_is_current(path):
    """True when `path` starts with the table magic this build's loader reads."""
    try:
        with open(path, 'rb') as table:
            return table.read(len(ISA_TABLE_MAGIC)) == ISA_TABLE_MAGIC
    except OSError:
        return False


def prepare_is_current(out, key, isa_wanted):
    if read_json(out / 'prepare-cache.json') != key:
        return False
    if not all(path.is_file() and path.stat().st_size for path in cache_outputs(out)):
        return False
    if isa_wanted and not isa_table_is_current(out / 'isa-rewrite.bin'):
        return False
    return True


def tree_hashes(root):
    root = Path(root)
    if not root.is_dir():
        return []
    return [[str(path.relative_to(root)), file_sha(path)]
            for path in sorted(root.rglob('*')) if path.is_file()]


def patch_key(game, names, patch_xml, mod_patch_files, patches_dir, patches_config):
    """What patches.bin depends on, so a second launch does not rebuild the same table."""
    return {
        'schema': PREPARE_CACHE_SCHEMA,
        'script': file_sha(PORT / 'scripts' / 'patches.py'),
        'game_eboot': file_sha(game_files.file(Path(game), 'eboot.bin')),
        'names': list(names),
        'xml': file_sha(patch_xml) if patch_xml else '',
        'mod_patches': [[str(path), file_sha(path)] for path in mod_patch_files],
        'patches_dir': tree_hashes(patches_dir),
        'patches_config': file_sha(patches_config) if patches_config else '',
    }


def progress_step(step, steps, name, pct):
    print(json.dumps({'type': 'progress', 'step': step, 'steps': steps, 'name': name,
                      'pct': max(0, min(100, int(pct)))}, separators=(',', ':')), flush=True)


def dump_without_toolkit(profile):
    """True when the dump is a game this port knows but does not ship the PSN toolkit module.

    The profile lists only the modules the dump actually ships. Without the toolkit the port runs
    until the first toolkit call (the DLC entitlement query at the end of the opening) and stops
    with "unsupported PS4 import ... libSceNpToolkit2" (GitHub #4), so refuse before launching.
    """
    return bool(profile.get('name')) and 'libSceNpToolkit2.prx' not in profile.get('modules', ())


def main():
    # The game module's own UPnP client is disabled by design. Every launch path (launcher,
    # AppRun, Deck play.sh, run.sh and a direct `python3 run.py`) ends here, so this cannot be
    # opted in by an inherited EXMBO_GAME_UPNP=1 or SANCTUARY_GAME_UPNP=1.
    os.environ['EXMBO_GAME_UPNP'] = '0'
    os.environ.pop('SANCTUARY_GAME_UPNP', None)
    args = sys.argv[1:]
    if len(args) >= 2 and args[0] == '--after':
        wait_for(int(args[1]))
        args = args[2:]
    # As run.sh: relative paths (EXMBO_GAME_DIR, EXMBO_DATA_DIR, fsr4_shaders/) are from the port.
    os.chdir(PORT)
    env = os.environ
    # Connection diagnostics are on by default. The launcher's Network toggle and an explicit
    # EXMBO_NET_DIAGNOSTICS=0 both arrive as an environment value and win here.
    env.setdefault('EXMBO_NET_DIAGNOSTICS', '1')
    sys.path.insert(0, str(PORT / 'scripts'))
    import graphics_options
    # Values this script derived on the previous start ("Apply and restart" inherits them) are
    # dropped before the caller's environment is recorded: the new options derive them again
    # from exmbo.ini, and a value the caller really set is not mistaken for one of ours.
    graphics_options.drop_derived(env)
    caller_env = set(os.environ)  # what the caller set, before exmbo.ini and profiles add theirs
    # RecompLauncher's {local} was %LOCALAPPDATA%\sanctuaryport (the launcher and AppRun handle
    # the POSIX ~/.local/share copy); copy it once before the settings and saves are looked for.
    if WINDOWS:
        try:
            migrate.migrate_local_data()
        except migrate.MigrationError as error:
            print(f'warning: {error}', file=sys.stderr)
    data = Path(env.get('EXMBO_DATA_DIR', PORT))
    out = data / 'out'
    if WINDOWS and len(str(out)) >= 240:
        fail(f'The data folder path is too long for Windows without long-path support:\n'
             f'  {out} ({len(str(out))} characters)\n'
             'Choose a shorter data folder, for example C:\\exmbo, and start again.')
    try:
        out.mkdir(parents=True, exist_ok=True)
    except OSError as error:
        if WINDOWS and len(str(out)) >= 240:
            fail(f'The data folder path is too long for Windows without long-path support:\n'
                 f'  {out} ({len(str(out))} characters)\n'
                 'Choose a shorter data folder, for example C:\\exmbo, and start again.\n'
                 f'Windows error: {error}')
        raise
    # Settings from before the rename: sanctuary.ini is copied atomically (and gow3.ini, older
    # still); neither old file is deleted.
    try:
        migrate.migrate_settings_file(data)
    except migrate.MigrationError as error:
        fail(f'{error}\nMove the old settings file aside or make it a regular file, then start again.')
    env.setdefault('EXMBO_CONFIG', str(data / 'exmbo.ini'))
    derived = []
    try:
        import discord_presence
    except Exception:
        discord_presence = None
    import mods
    import patches
    # The enabled mods' patch files: their "Resolution Patch - <size>" entries are render resolutions too
    # (the launcher and the in-game menu list them; EXMBO_EXTRA_RESOLUTIONS tells the game).
    mod_patch_files = mods.enabled_patch_files(env.get('EXMBO_MODS_DIR', data / 'mods'),
                                               env.get('EXMBO_MODS_CONFIG', data / 'mods.json'),
                                               env.get('EXMBO_MODS_ENABLED', '1') != '0',
                                               env.get('EXMBO_GAME_DIR', PORT.parent / 'CUSA18683'))
    extra_resolutions = [s for s in patches.resolution_names(mod_patch_files) if s not in graphics_options.RESOLUTIONS]
    env['EXMBO_EXTRA_RESOLUTIONS'] = ';'.join(extra_resolutions)
    derived.append('EXMBO_EXTRA_RESOLUTIONS')
    graphics, reverted = port_api.graphics_prepare(env['EXMBO_CONFIG'], out / 'graphics_state.json', extra_resolutions)
    if reverted:
        print('Graphics: the last restart never reached the game; previous options restored', flush=True)
    for key, value in port_api.graphics_environment(graphics).items():  # the environment wins (A/B tests)
        if key not in caller_env:
            env[key] = value
            derived.append(key)
    if not env.get('EXMBO_FSR411_DIR') and not (PORT / 'fsr4_411').is_dir() and (data / 'fsr4_411').is_dir():
        env['EXMBO_FSR411_DIR'] = str(data / 'fsr4_411')

    probe = Path(env['EXMBO_PROBE']) if env.get('EXMBO_PROBE') else find_executable('exmbo' + EXE_SUFFIX)
    if not probe or not probe.is_file():
        fail(f'exmbo{EXE_SUFFIX} not found: build it with build.sh or use a packaged build.')
    # Development builds run from the MSYS2 tree: its CLANG64 DLLs (SDL3, FFmpeg, ...).
    if WINDOWS and not (probe.parent / 'SDL3.dll').is_file():
        clang64 = Path(env.get('MSYS2_ROOT', r'C:\msys64')) / 'clang64' / 'bin'
        if clang64.is_dir():
            env['PATH'] = f'{clang64}{os.pathsep}{env.get("PATH", "")}'
    # Instruction sets this CPU lacks (MOVBE, BMI1, LZCNT): the ISA rewrite covers them; exit 20
    # is a set nothing covers.
    features = subprocess.run([str(probe), '--cpu-features'], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              text=True, creationflags=no_console())
    if features.returncode == 20:
        print(features.stdout, end='', flush=True)
        sys.exit(20)
    missing = parse_cpu_features(features.stdout)

    game = Path(env.get('EXMBO_GAME_DIR', PORT.parent / 'CUSA18683'))
    if not (game / 'eboot.bin').is_file():
        fail(f'No eboot.bin in {game} (set EXMBO_GAME_DIR).')
    base_game = game  # the dump itself, also when an update is laid over it below
    update_view = None

    def run_mods(folder):
        return Path(run_script('mods.py', folder, '--out', out,
                               '--mods-dir', env.get('EXMBO_MODS_DIR', data / 'mods'),
                               '--config', env.get('EXMBO_MODS_CONFIG', data / 'mods.json'),
                               '--enabled', env.get('EXMBO_MODS_ENABLED', '1'), capture=True).strip())

    def combined_view():
        nonlocal game, update_view
        try:
            update_view = port_api.game_update_create_view(base_game, env['EXMBO_PATCH_DIR'], out)
        except (ValueError, OSError, RuntimeError) as error:
            fail(str(error))
        game = update_view
        env.pop('EXMBO_APP0_LOWER', None)
        print(f'Game and update combined from {env["EXMBO_PATCH_DIR"]}', flush=True)

    if env.get('EXMBO_PATCH_DIR'):
        if env.get('EXMBO_UPDATE_VIEW') == '1':
            combined_view()
        else:
            # GitHub #22: the runtime reads the update over the game, so nothing is copied, on any
            # drive (exFAT/FAT32 copied ~27 GB per start) or across drives.
            try:
                game = port_api.game_update_layered(base_game, env['EXMBO_PATCH_DIR'], out)
            except (ValueError, OSError, RuntimeError) as error:
                fail(str(error))
            env['EXMBO_APP0_LOWER'] = str(Path(base_game).resolve())
            print(f'Game and update read in place from {env["EXMBO_PATCH_DIR"]}', flush=True)
    original_game = game.resolve()
    game = run_mods(game)
    mod_view = game if game.resolve() != original_game else None
    if mod_view and update_view is None and env.get('EXMBO_APP0_LOWER'):
        # Mods build one folder from one source: they get the combined game and update.
        shutil.rmtree(mod_view, ignore_errors=True)
        combined_view()
        original_game = game.resolve()
        game = run_mods(game)
        mod_view = game if game.resolve() != original_game else None
    profile = port_api.game_profile(game)
    if profile['name']:
        print(f'Game profile: {profile["name"]} ({", ".join(profile["modules"])})', flush=True)
        if dump_without_toolkit(profile):
            fail('The game dump is incomplete: sce_module/libSceNpToolkit2.prx is missing from the '
                 'game and update folders. Dump the game again, or copy this file from a complete '
                 'dump of the same game.')
    for name, value in profile.get('env', {}).items():
        # The profile overrides exmbo.ini's graphics options; the caller's environment wins.
        if name not in caller_env:
            env[name] = value
    plan = ['Reading the game image', 'Linking the C runtime', 'Linking game modules']
    if WINDOWS:  # function starts for the loader's red-zone protection (src/redzone.cpp)
        plan.append('Protecting function starts')
    isa_wanted = isa_rewrite_wanted(missing, env)
    if isa_wanted:
        plan.append('Preparing CPU compatibility')
    plan += ['Reading the content profile', 'Applying patches', 'Starting the game']
    steps = len(plan)
    positions = {name: i + 1 for i, name in enumerate(plan)}
    key = prepare_key(game, profile, env, missing)
    cached = prepare_is_current(out, key, isa_wanted)
    isa_args = []
    timings = {}

    def stage(index, name, function):
        start = time.monotonic()
        progress_step(index, steps, name, 0)
        function()
        timings[name] = round(time.monotonic() - start, 3)
        progress_step(index, steps, name, 100)

    try:
        if cached:
            print('Preparation: reusing the linked image from the last start', flush=True)
            for name in plan[:-2]:
                progress_step(positions[name], steps, name, 100)
            if isa_wanted and (out / 'isa-rewrite.bin').is_file():
                isa_args = ['--isa-rewrite', str(out / 'isa-rewrite.bin')]
        else:
            (out / 'prepare-cache.json').unlink(missing_ok=True)
            stage(positions['Reading the game image'], 'Reading the game image',
                  lambda: run_script('prepare.py', game, '--out', out))
            stage(positions['Linking the C runtime'], 'Linking the C runtime',
                  lambda: run_script('link_libc.py', game, '--out', out))
            stage(positions['Linking game modules'], 'Linking game modules',
                  lambda: run_script('link_modules.py', game, '--out', out,
                                     '--modules', *profile['modules']))
            if WINDOWS:
                stage(positions['Protecting function starts'], 'Protecting function starts',
                      lambda: run_script('function_starts.py', game, '--out', out,
                                         '--modules', *profile['modules']))
            if isa_wanted:
                def isa_stage():
                    nonlocal isa_args
                    # A failed rewrite prints its reason and the game starts without the table.
                    code, output = run_script('isa_rewrite.py', out / 'boot-linked.bin', '--out', out,
                                              capture=True, check=False)
                    print(output, end='', flush=True)
                    if code == 0:
                        isa_args = ['--isa-rewrite', str(out / 'isa-rewrite.bin')]
                    elif deterministic_fp_wanted(env):
                        print('WARNING: the exact math step failed, so online rooms will refuse this '
                              'player ("cannot join room"). Please report this log.', flush=True)
                stage(positions['Preparing CPU compatibility'], 'Preparing CPU compatibility', isa_stage)
            stage(positions['Reading the content profile'], 'Reading the content profile',
                  lambda: run_script('content_profile.py', game, '--out', out,
                                     '--sku', env.get('EXMBO_CONTENT_SKU', 'full')))
            write_json(out / 'prepare-cache.json', key)
            write_json(out / 'prepare-timings.json', timings)
        # Add-ons (DLC) installed as <addcont>/<TITLE_ID>/<label>: beside the game folder, in the
        # launcher's configured install folder (from settings.json; the launcher also passes
        # EXMBO_ADDCONT_DIR), and in the launcher's default games folder (Games/PS4/addcont in the
        # home and port folders; on Windows older launchers resolved it against their own folder,
        # GitHub #13). Every installed title id is passed, the game's own first: an add-on installed
        # for the other region's release (or a linked service's title id) belongs to the same game.
        # A start with none installed says where they go, so a log shows why the game lists no
        # add-ons.
        title = port_api.title_id(game)
        if not env.get('EXMBO_ADDCONT_DIR'):
            configured = addons.settings_root(data)
            found = addons.discover(base_game, title, PORT,
                                    extra=[configured] if configured else [])
            if found:
                env['EXMBO_ADDCONT_DIR'] = os.pathsep.join(str(path) for path in found)
                for path in found:
                    print(f'Add-ons: {path}', flush=True)
            else:
                print(f'Add-ons: none installed (expected {addons.expected(base_game, title)})',
                      flush=True)

        from patches import game_profile_for, patch_requirements, patch_status, selected_patches
        profile = game_profile_for(game)
        if profile is None:
            print(f'Game profile: no built-in profile for {title or "this title"}; '
                  'starting with the default runtime and no patches', flush=True)
        engine_fps, frame_rates = 60, False
        trophies(env, out, title)
        # The window shows the game's icon (BMP: the format SDL loads without extra libraries); on
        # Linux the launcher's own icon (the AppImage ships the one chosen when it was built) and
        # an application id the desktop entry matches, so the shell shows the same icon.
        icon_file = game_files.file(game, 'sce_sys/icon0.png')
        if not WINDOWS:
            env.setdefault('SDL_APP_ID', 'robot-vs-exmbo')
            if (PORT / 'launcher' / 'robot-vs-exmbo.png').is_file():
                icon_file = PORT / 'launcher' / 'robot-vs-exmbo.png'
        try:
            from PIL import Image
            with Image.open(icon_file) as icon:
                icon.convert('RGBA').resize((64, 64), Image.LANCZOS).save(out / 'window_icon.bmp')
            env.setdefault('EXMBO_WINDOW_ICON', str(out / 'window_icon.bmp'))
        except (ImportError, OSError):
            pass
        # FSR 3 (experimental, exmbo.ini upscaler=fsr3) runs at the render size as temporal
        # anti-aliasing: the game's post passes have fixed sizes, so no reduced-size preset.
        # Linear image readbacks fix its corrupted textures.
        env.setdefault('EXMBO_UPSCALE_PRESET', '0')
        env.setdefault('EXMBO_READBACK_LINEAR', '1')
        patch_xml = profile[1] if profile else None
        if profile and mod_patch_files:
            # The built-in patches plus the enabled mods' (the same file for the selection and the notes).
            patch_xml = patches.merge_patch_files(profile[1], mod_patch_files, out / 'patches-merged.xml')
        if profile:
            names = selected_patches(patch_xml, profile[2], env.get('EXMBO_PATCHES', ''), env.get('EXMBO_PATCHES_ONLY') == '1')
            # A mod's patches that are on by default (isEnabled) stay on when the launcher chose the list.
            names += [n for n in patches.default_enabled(mod_patch_files, profile[2]) if n not in names]
            # exmbo.ini decides the resolution and frame rate patches (in-game menu, launcher).
            names = port_api.patch_names(names, graphics)
            available = patches.available_patches(patch_xml, profile[2])
            frame_rates = any(n.startswith(graphics_options.FPS_PREFIX) for n in available)
            names = port_api.restrict_to_available(names, available)
            env['EXMBO_PATCHES'] = ';'.join(names)
            env['EXMBO_PATCHES_ONLY'] = '1'
        patches_dir = env.get('EXMBO_PATCHES_DIR', data / 'patches')
        patches_config = env.get('EXMBO_PATCHES_CONFIG', data / 'patches.json')
        key = patch_key(game, names if profile else [], patch_xml, mod_patch_files,
                        patches_dir, patches_config)
        patches_cached = (read_json(out / 'patch-cache.json') == key
                          and (out / 'patches.bin').is_file()
                          and (out / 'patch_status.json').is_file())
        if patches_cached:
            progress_step(positions['Applying patches'], steps, 'Applying patches', 100)
        else:
            (out / 'patch_status.json').unlink(missing_ok=True)
            stage(positions['Applying patches'], 'Applying patches',
                  lambda: run_script('patches.py', '--out', out, '--extra', env.get('EXMBO_PATCHES', ''),
                                     '--game-dir', game, '--patches-dir', patches_dir,
                                     '--patches-config', patches_config,
                                     *[arg for f in mod_patch_files for arg in ('--mod-patches', f)]))
            write_json(out / 'patch-cache.json', key)
            if timings:
                write_json(out / 'prepare-timings.json', timings)
        if profile:
            # Only the patches found in this eboot.bin count: a frame rate patch that was skipped
            # leaves the engine at 60 FPS, and the notes' memory and VBlank needs follow the same list.
            status = patch_status(out) or {}
            applied = status.get('applied', [])
            engine_fps = port_api.applied_engine_fps(applied)
            dmem, vblank = patch_requirements(patch_xml, applied, profile[2])
            for key, value in (('EXMBO_DMEM_MB', dmem), ('EXMBO_VBLANK_HZ', vblank)):
                if value and key not in env:
                    env[key] = str(value)
                    derived.append(key)
        if 'EXMBO_VBLANK_HZ' not in env:
            env['EXMBO_VBLANK_HZ'] = '60'
            derived.append('EXMBO_VBLANK_HZ')
        # Startup switches the launcher keeps in exmbo.ini as well, so a direct run.sh start
        # follows them: V-Sync (vertical_sync, which the in-game menu writes too), Game MSAA
        # (no_msaa; vk_instance.cpp reads EXMBO_NO_MSAA, the driver's default when it is unset)
        # and Menu confirmation (menu_confirm_swap; runtime_services.c answers the game's
        # sceSystemServiceParamGetInt(1000) with it). The shim reads EXMBO_VSYNC. An explicit one
        # in the caller's environment still wins.
        for key, value in graphics_options.startup_environment(port_api.read_ini(env['EXMBO_CONFIG']),
                                                               caller_env).items():
            env[key] = value
            derived.append(key)
        # Without the frame rate patch the engine steps 1/60 s per frame: the present thread must
        # not flip faster (sanctuary_graphics.h PresentLimit), or the game speeds up. A game whose
        # engine steps by the real time (its profile sets the rate) keeps the profile's.
        if 'EXMBO_ENGINE_FPS' not in env:
            env['EXMBO_ENGINE_FPS'] = str(engine_fps)
            derived.append('EXMBO_ENGINE_FPS')
        engine_fps = int(env['EXMBO_ENGINE_FPS'])
        print(f'Engine frame rate: {engine_fps} FPS'
              + ('' if engine_fps > 60 or graphics['engine_fps'] == '60' or not frame_rates else
                 ' (the frame rate patch was not found in this eboot.bin)'), flush=True)
        glyph_style = glyph_atlas(env, probe, title)
        if glyph_style:  # the in-game menu names the buttons the same way
            env['EXMBO_GLYPHS'] = glyph_style
            derived.append('EXMBO_GLYPHS')
        env['EXMBO_DERIVED'] = ','.join(derived)
        # The guest memory pool is committed in full at start: a resolution patch above 1080p
        # can need more than 16 GB of RAM, and the game then closes when the page file cannot grow.
        if warning := port_api.memory_warning(env.get('EXMBO_DMEM_MB'), port_api.physical_memory_mb(),
                                              env.get('EXMBO_STREAM_MEMORY', 'cached')):
            print(warning, flush=True)

        # The in-game restart starts this script again once this process is gone.
        # GPU caches (shaders, pipelines) beside the saves; read before main(), so set here.
        user_dir = migrate.rehome_legacy_user_dir(
            Path(env.get('EXMBO_USER_DIR', data / 'user')), data
        ).resolve()
        user_dir.mkdir(parents=True, exist_ok=True)
        # The old package could leave EXMBO_USER_DIR/EXMBO_GPU_USER_DIR pointing into
        # Robot-vs-exMBO-data (net-diag and caches then stayed there). Hand the re-homed
        # folder to the probe and the GPU library; a deliberate non-legacy GPU folder stays.
        env['EXMBO_USER_DIR'] = str(user_dir)
        # The MP3s for the game's own BGM import; no such folder means no import device.
        env.setdefault('EXMBO_MUSIC_DIR', str(Path(data / 'music').resolve()))
        gpu_dir = migrate.rehome_legacy_user_dir(
            Path(env.get('EXMBO_GPU_USER_DIR', user_dir)), data
        ).resolve()
        env['EXMBO_GPU_USER_DIR'] = str(gpu_dir)
        try:
            if made := port_api.save_backup(user_dir):
                print(f'Saves backed up to {made}', flush=True)
        except (OSError, RuntimeError) as error:
            print(f'Save backup failed, starting anyway: {error}', flush=True)
        this = ['--run'] if getattr(sys, 'frozen', False) else [str(Path(__file__).resolve())]
        # Windows: the probe starts the new launch and ends, so it waits for this process. Linux:
        # the probe replaces itself with the new launch while this process still waits for it.
        after = ['--after', str(os.getpid())] if WINDOWS else []
        restart = [sys.executable, *this, *after, *args]
        env['EXMBO_RESTART_COMMAND'] = subprocess.list2cmdline(restart) if WINDOWS else shlex.join(restart)
        command = [*launch_prefix(env), str(probe), str(out / 'boot-linked.bin'), '--content-profile', str(out / 'content.bin'),
                   '--patches', str(out / 'patches.bin'), '--app0', str(game),
                   '--user', str(user_dir),
                   '--timeout', env.get('EXMBO_TIMEOUT', '0'), *isa_args, *args]
        # No stdin: an inherited pipe (shells such as Git Bash) cost the game its console output.
        progress_step(positions['Starting the game'], steps, 'Starting the game', 0)
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, creationflags=no_console())
        progress_step(positions['Starting the game'], steps, 'Starting the game', 100)
        presence = None
        try:
            try:
                presence = discord_presence.Presence(pid=process.pid) if discord_presence else None
            except (OSError, RuntimeError):
                print('Discord presence unavailable; the game will continue', flush=True)
            code = process.wait()
            # Windows reports a crash as a signed NTSTATUS (0xC0000005 is -1073741819). Log the
            # real code for last_run.log/last_run.jsonl and return a status the OS keeps.
            report_exit_code(code)
            return reported_exit_status(code)
        finally:
            if presence:
                presence.close()
    finally:
        if mod_view:
            shutil.rmtree(mod_view, ignore_errors=True)
        if update_view:
            port_api.game_update_remove_view(update_view)


if __name__ == '__main__':
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        sys.exit(130)
