"""Update-first file resolution: the base game under its update (`EXMBO_APP0_LOWER`).

A PS4 update is a partial replacement set. The runtime reads `/app0` as the update's files over
the base game's, and every tool that reads the game before the runtime starts (prepare, the
linkers, patches) must apply the same rule: an update file wins, a path the update does not have
comes from the base. This module is that one rule; it never writes either folder.
"""
import os
from pathlib import Path

import env_compat

ENV = 'EXMBO_APP0_LOWER'


def configured_base():
    """The base folder named by the environment, or None (an empty value is unset).

    The name and its legacy spelling are resolved by env_compat.py, like every other EXMBO_*
    variable: a non-empty EXMBO_APP0_LOWER wins, an empty one is unset.
    """
    return env_compat.resolve('APP0_LOWER', os.environ)


def layers(game, *, lower=None):
    """The folders read, in order: the game (the update), then its base when there is one."""
    game = Path(game)
    lower = Path(lower) if lower is not None else configured_base()
    if lower is None or same(game, lower):
        return [game]
    return [game, Path(lower)]


def same(first, second):
    """Whether two paths name the same folder (a resolved comparison, when possible)."""
    try:
        return Path(first).resolve() == Path(second).resolve()
    except OSError:
        return Path(first) == Path(second)


def files(game, relative, *, lower=None):
    """Every layer's existing file at `relative`, the update's first."""
    return [path for layer in layers(game, lower=lower)
            if (path := layer / relative).is_file()]


def find(game, relative, *, lower=None):
    """The update's file at `relative`, else the base's, else None."""
    found = files(game, relative, lower=lower)
    return found[0] if found else None


def file(game, relative, *, lower=None):
    """The first existing `relative`; when neither layer has it, the game's path (for the error)."""
    found = files(game, relative, lower=lower)
    return found[0] if found else layers(game, lower=lower)[0] / relative


def iterdir(game, relative='.', *, lower=None):
    """The merged names of a folder: the update's spelling first, base-only names after."""
    found, seen = [], set()
    for layer in layers(game, lower=lower):
        try:
            entries = list((layer / relative).iterdir())
        except OSError:
            continue
        for entry in sorted(entries, key=lambda path: (path.name.casefold(), path.name)):
            key = entry.name.casefold()
            if key not in seen:
                seen.add(key)
                found.append(entry)
    return found


def rglob(game, relative, *, lower=None):
    """`(path below relative, path)` for the merged tree, update files first.

    A folder name both layers have is listed once; files under it are still taken from both, so
    a partial update directory merges with the base's files. Names are compared casefolded, as
    on the PS4's case-insensitive filesystem.
    """
    found, seen = [], set()
    for layer in layers(game, lower=lower):
        root = layer / relative
        if not root.is_dir():
            continue
        try:
            paths = sorted(root.rglob('*'),
                           key=lambda path: path.relative_to(root).as_posix().casefold())
        except OSError:
            continue
        for path in paths:
            below = path.relative_to(root)
            key = below.as_posix().casefold()
            if key not in seen:
                seen.add(key)
                found.append((below, path))
    return found
