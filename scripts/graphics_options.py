#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Startup graphics options of exmbo.ini (gpu/shim/sanctuary_graphics.h) for run.py.

The in-game menu and the launcher write them; run.py turns them into game patches and
environment variables at every start, so "Apply and restart" uses the new values. After a
restart the game confirms them (restart_unconfirmed=0) once it shows frames; when a launch
never did, the next start goes back to the last confirmed values.
"""
import json
import math
import os
import stat
import tempfile
from pathlib import Path

RESOLUTIONS = ('native', '480p', '720p', '900p', '1440p', '1800p', '4K',
               '2560x1080', '3440x1440', '3840x1600', '5120x1440', '1920x1200', '2560x1600', '1280x800',
               '1440x900', '1360x768',
               '1280x960', '1440x1080', '1920x1440', '2048x1536', '2560x1920',
               '5120x2160')
# The ultrawide, 16:10 and 4:3 sizes of the Ultrawide mod (#202), built in: beta until more players confirm
# them, except the ones tested in game.
TESTED_RESOLUTIONS = ('1280x800', '1440x900', '1360x768', '1280x960')
BETA_RESOLUTIONS = tuple(r for r in RESOLUTIONS[7:] if r not in TESTED_RESOLUTIONS)
SIZES = {'native': (1920, 1080), '480p': (854, 480), '720p': (1280, 720), '900p': (1600, 900),
         '1440p': (2560, 1440), '1800p': (3200, 1800), '4K': (3840, 2160)}
ASPECTS = (('16:9', 16 / 9), ('16:10', 16 / 10), ('21:9', 2.37), ('32:9', 32 / 9), ('4:3', 4 / 3))
ENGINE_FPS = (60, 100, 120, 240)
DEFAULTS = {'render_resolution': 'native', 'engine_fps': '120', 'deferred_readback': '1',
            'stale_readback': '1', 'async_shaders': '1'}
RESOLUTION_PREFIX = 'Resolution Patch'
FPS_PREFIX = 'Frame Rate Patch'
TEXTURE_FIX = 'Bug Fix - Texture Corruption Fix'


def read_ini(path):
    values = {}
    try:
        lines = Path(path).read_text(encoding='utf-8').splitlines()
    except OSError:
        return values
    for line in lines:
        if '=' in line and not line.lstrip().startswith('#'):
            key, value = line.split('=', 1)
            values[key.strip()] = value.strip()
    return values


def write_keys(path, updates):
    """Rewrites `updates` in place and appends missing keys, keeping every other line.

    The write is atomic (temp + rename) and refuses a symlinked settings file: the launcher
    and run.py never follow a link planted in the user's data folder.
    """
    path = Path(path)
    if path.is_symlink():
        raise OSError(f'{path}: refusing to write through a symlink')
    try:
        lines = path.read_text(encoding='utf-8').splitlines()
    except OSError:
        lines = ['# exmbo settings (in-game menu: Insert / R3+L2)']
    done, out = set(), []
    for line in lines:
        key = line.split('=', 1)[0].strip() if '=' in line and not line.lstrip().startswith('#') else None
        if key in updates:
            out.append(f'{key}={updates[key]}')
            done.add(key)
        else:
            out.append(line)
    out += [f'{k}={v}' for k, v in updates.items() if k not in done]
    text = '\n'.join(out) + '\n'
    parent = path.parent if path.parent != Path('') else Path('.')
    parent.mkdir(parents=True, exist_ok=True)
    try:
        mode = stat.S_IMODE(path.stat().st_mode)
    except OSError:
        mode = 0o644
    fd, temporary = tempfile.mkstemp(prefix=f'.{path.name}.write-', dir=parent)
    try:
        with os.fdopen(fd, 'w', encoding='utf-8') as handle:
            handle.write(text)
            handle.flush()
            os.fsync(handle.fileno())
        os.chmod(temporary, mode)
        os.replace(temporary, path)
    except BaseException:
        try:
            os.unlink(temporary)
        except OSError:
            pass
        raise


def resolutions(extra=()):
    """The render resolutions: the built-in ones and those the enabled mods' patch files add."""
    return RESOLUTIONS + tuple(e for e in extra if e not in RESOLUTIONS)


def aspect_name(width, height):
    """The marketing name of the aspect ratio ("21:9" covers 2560x1080 to 3840x1600), else the reduced ratio."""
    ratio = width / height
    for name, value in ASPECTS:
        if abs(ratio - value) < 0.05:
            return name
    divisor = math.gcd(width, height)
    return f'{width // divisor}:{height // divisor}'



def resolution_size(name):
    """(width, height) of a built-in name or a mod's "<width>x<height>"; None for anything else."""
    try:
        width, height = SIZES.get(name) or map(int, name.split('x'))
    except ValueError:
        return None
    return width, height


def aspect_of(name):
    """The aspect ratio a render resolution belongs to ('16:9', '21:9', a mod's '5:4'), None if unknown."""
    size = resolution_size(name)
    return aspect_name(*size) if size else None


def aspects(names):
    """The aspect ratios of these resolutions: the named ones in ASPECTS order, then the others."""
    present = {aspect_of(n) for n in names} - {None}
    order = [a for a, _r in ASPECTS]
    return [a for a in order if a in present] + sorted(present - set(order))


def resolutions_for(aspect, names):
    """The resolutions of one aspect ratio, smallest first, with native on top of its list."""
    chosen = [n for n in names if aspect_of(n) == aspect]
    pixels = lambda n: (n != 'native', resolution_size(n)[0] * resolution_size(n)[1])
    return sorted(chosen, key=pixels)


def closest_resolution(aspect, current, names):
    """The resolution of `aspect` nearest to `current` in pixels (`current` itself when it is of it)."""
    chosen = resolutions_for(aspect, names)
    if current in chosen or not chosen:
        return current if current in chosen else None
    size = resolution_size(current) or SIZES['native']
    return min(chosen, key=lambda n: abs(resolution_size(n)[0] * resolution_size(n)[1] - size[0] * size[1]))


def resolution_label(name, aspect=True):
    """What the lists show for a render resolution: '1440p · 2560 × 1440 · 16:9', '3440 × 1440 · 21:9 (beta)'.
    `name` is a built-in name or a mod's "<width>x<height>"; anything else is shown as it is. Without
    `aspect` the ratio is left out (the launcher's list beside the Aspect ratio filter)."""
    try:
        width, height = SIZES.get(name) or map(int, name.split('x'))
    except ValueError:
        return name
    title = 'Native' if name == 'native' else name if name in SIZES else None
    label = ' · '.join(p for p in (title, f'{width} × {height}', aspect and aspect_name(width, height)) if p)
    return label + (' (beta)' if name in BETA_RESOLUTIONS else '')


def startup_options(ini, extra=()):
    """The startup options, normalized; unknown values fall back to the defaults. `extra`: the
    resolutions of the enabled mods (a mod that is off leaves its resolution out: native)."""
    options = {key: ini.get(key, value) for key, value in DEFAULTS.items()}
    if options['render_resolution'] not in resolutions(extra):
        options['render_resolution'] = 'native'
    if options['engine_fps'] not in {str(f) for f in ENGINE_FPS}:
        options['engine_fps'] = '120'
    for key in ('deferred_readback', 'stale_readback', 'async_shaders'):
        options[key] = '0' if options[key] == '0' else '1'
    return options


def prepare(config, state_path, extra=()):
    """(options, reverted): the startup options of this launch, restoring the last confirmed
    ones when the previous launch after a restart never confirmed its own."""
    ini = read_ini(config)
    state = {}
    try:
        state = json.loads(Path(state_path).read_text(encoding='utf-8'))
    except (OSError, ValueError):
        pass
    options = startup_options(ini, extra)
    reverted = False
    if ini.get('restart_unconfirmed') == '1':
        if state.get('attempt') and state.get('last_good'):
            options = startup_options(state['last_good'], extra)
            write_keys(config, {**options, 'restart_unconfirmed': '0'})
            state['attempt'] = False
            reverted = True
        else:
            state['attempt'] = True
    else:
        state = {'last_good': options, 'attempt': False}
    Path(state_path).write_text(json.dumps(state, indent=2), encoding='utf-8')
    return options, reverted


def patch_names(names, options, texture_fix_available=True):
    """The launcher's patch list with the resolution and frame rate patches of `options`."""
    names = [n for n in names if not n.startswith(RESOLUTION_PREFIX) and not n.startswith(FPS_PREFIX)]
    resolution = options['render_resolution']
    if resolution != 'native':
        names = [n for n in names if n != TEXTURE_FIX] + [f'{RESOLUTION_PREFIX} - {resolution}']
    if options['engine_fps'] != '60':
        names.append(f'{FPS_PREFIX} - {options["engine_fps"]} FPS')
    return names


def restrict_to_available(names, available):
    """names without the patches this XML lacks. A missing frame rate patch is replaced by the
    highest one it has below the requested rate; an XML without any drops the request silently."""
    kept = [n for n in names if n in available]
    has_rates = any(n.startswith(f'{FPS_PREFIX} - ') for n in available)
    for name in names:
        if name in available:
            continue
        if name.startswith(f'{FPS_PREFIX} - ') and not has_rates:
            continue  # a game without frame rate patches: nothing to report
        print(f'Patches: {name} is not available for this game build: skipped', flush=True)
        if name.startswith(f'{FPS_PREFIX} - '):
            wanted = int(name.split(' - ')[1].split()[0])
            lower = [int(n.split(' - ')[1].split()[0]) for n in available if n.startswith(f'{FPS_PREFIX} - ')
                     and int(n.split(' - ')[1].split()[0]) <= wanted]
            if lower:
                kept.append(f'{FPS_PREFIX} - {max(lower)} FPS')
                print(f'Patches: using {kept[-1]} instead', flush=True)
    return kept


def applied_engine_fps(names):
    """The engine rate the applied patch list gives: 60 without a frame rate patch."""
    return max((int(n.split(' - ')[1].split()[0]) for n in names if n.startswith(f'{FPS_PREFIX} - ')), default=60)


def environment(options):
    return {'EXMBO_DEFERRED_READBACK': options['deferred_readback'],
            'EXMBO_STALE_READBACK': options['stale_readback'],
            'EXMBO_ASYNC_SHADERS': options['async_shaders']}


def drop_derived(environ):
    """Forget the EXMBO_* names the previous start derived from exmbo.ini.

    "Apply and restart" execs this script from the game process, so the new launch inherits the
    old launch's environment. run.py lists what it derived in EXMBO_DERIVED; dropping those
    names here (before the caller's environment is recorded) makes the new launch derive them
    again from the ini instead of silently keeping the old values (#2: the readback toggles and
    V-Sync looked saved but the renderer kept the previous choice)."""
    for name in environ.pop('EXMBO_DERIVED', '').split(','):
        environ.pop(name, None)


def menu_confirm_swapped(ini):
    """Whether exmbo.ini asks circle to confirm (Controls, "Menu confirmation").

    The launcher writes "0"/"1", but a hand-edited ini or `--set menu_confirm_swap=circle` can
    hold any spelling the launcher's own ini reader accepts (launcher-rust/src/core/ini.rs), and
    the older `menu_confirm` alias counts when the primary key is absent: the same file must mean
    the same thing to the launcher and to the game."""
    text = ini.get('menu_confirm_swap')
    if text is None:
        text = ini.get('menu_confirm')
    return str(text if text is not None else '').strip().lower() in ('1', 'circle', 'swapped', 'true', 'yes', 'on')


def startup_environment(ini, caller_env=()):
    """The EXMBO_* values run.py exports from exmbo.ini at this start, minus the ones the caller
    set (an explicit EXMBO_* in the environment is an A/B test and wins; the launcher itself sends
    none of these, so its saved ini choice is what applies). run.py puts these names in
    EXMBO_DERIVED, so "Apply and restart" derives them again from the ini instead of keeping the
    previous launch's values; the in-game menu writes `vertical_sync` beside `vsync` for the same
    reason."""
    values = {'EXMBO_VSYNC': '1' if ini.get('vertical_sync') == '1' else '0'}
    # Empty is the driver default ("Automatic" in the launcher): never export it.
    if ini.get('no_msaa') in ('0', '1'):
        values['EXMBO_NO_MSAA'] = ini['no_msaa']
    # Menu confirmation (Controls, "Circle confirms, Cross cancels"): the runtime answers the
    # game's sceSystemServiceParamGetInt(1000) with it, and the game draws its menus the way a
    # real console of that region does (an Asia PS4 reports circle). Unset is cross, the answer
    # before the option was wired, so only the swapped choice is exported.
    if menu_confirm_swapped(ini):
        values['EXMBO_MENU_CONFIRM_SWAP'] = '1'
    return {name: value for name, value in values.items() if name not in caller_env}
