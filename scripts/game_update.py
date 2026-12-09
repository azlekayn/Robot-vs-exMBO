"""Read-only combined view of a dumped base game and its separate update folder.

The update (eboot.bin, sce_sys, ...) is laid over the base game in a temporary folder, so
neither dump is modified. Whatever the update does not touch is linked as a whole (a symlink,
or a junction / hard link on Windows without the symlink privilege, see mods.make_link), so
a 47 GB game costs a handful of links. Names are matched without regard to case.
"""
from pathlib import Path
import shutil
import tempfile

import mods
from mods import is_link, make_link, remove_link


def overlay(source, dest):
    """Lays source over dest: its files replace dest's, folders are merged, names are
    case-insensitive. dest holds links to the base; a folder both have is made a real one."""
    entries = {entry.name.casefold(): entry for entry in dest.iterdir()}
    for item in source.iterdir():
        match = entries.get(item.name.casefold(), dest / item.name)
        if item.is_dir() and match.exists() and match.is_dir():
            if is_link(match):  # a linked folder of the base: replace the link by a merged copy
                inner = match.resolve(strict=True)
                remove(match)
                match.mkdir()
                for child in inner.iterdir():
                    make_link(match / child.name, child)
            overlay(item, match)
        else:
            if match.exists() or is_link(match):
                remove(match)
            make_link(match, item)


def remove(path):
    """Removes a file, link or folder of a view without following links into the dumps."""
    path = Path(path)
    if is_link(path):
        # remove_link also drops the entry the Windows junction/hard-link fallback recorded in
        # mods.LINKED; without it is_link() keeps reporting a recreated real folder as a link.
        remove_link(path)
    elif path.is_dir():
        for child in list(path.iterdir()):
            remove(child)
        path.rmdir()
    else:
        path.unlink()


def check_pair(base, update):
    """The resolved game and update folders, or ValueError when they do not belong together."""
    from patches import game_title_id
    base, update = Path(base).resolve(), Path(update).resolve()
    base_id, update_id = game_title_id(base), game_title_id(update)
    if not base_id or base_id != update_id:
        raise ValueError(f'Game and update are not the same title: {base_id} / {update_id}')
    if base == update or base in update.parents or update in base.parents:
        raise ValueError('Choose two separate folders for the game and its update')
    if not game_file((update, base), 'eboot.bin').is_file():
        raise ValueError('The update folder and the game folder have no eboot.bin')
    return base, update


def layered(base, update, out):
    """The update folder, read in place over the game by the runtime (EXMBO_APP0_LOWER): no
    combined folder, nothing copied or linked (GitHub #22). Views of older starts are removed."""
    base, update = check_pair(base, update)
    Path(out).mkdir(parents=True, exist_ok=True)
    remove_leftovers(out)
    return update


def game_file(layers, relative):
    """The first of `layers` (folders, the update first) that has `relative`, else the first one's."""
    for layer in layers:
        candidate = Path(layer) / relative
        if candidate.exists():
            return candidate
    return Path(layers[0]) / relative


def create_view(base, update, out):
    """The folder holding base with update over it, made in out; the caller removes it."""
    base, update = check_pair(base, update)
    Path(out).mkdir(parents=True, exist_ok=True)
    remove_leftovers(out)
    target = Path(tempfile.mkdtemp(prefix='game-update-', dir=out))
    copied_before = list(mods.COPIED)
    try:
        for entry in base.iterdir():
            make_link(target / entry.name, entry)
        overlay(update, target)
    except BaseException:
        remove_view(target)
        raise
    files, size = mods.COPIED[0] - copied_before[0], mods.COPIED[1] - copied_before[1]
    if files:
        # GitHub #22: on a drive without links (exFAT/FAT32, often a microSD card) the
        # combined view is a copy, made at every start and deleted at the end.
        print(f'Game and update: {files} files ({size / 2**30:.1f} GB) had to be copied: the drive of '
              f'{out} supports no links (exFAT or FAT32?). Put the port and the game on an NTFS '
              'drive, or install the update into the game folder, to start without copying.', flush=True)
    return target


def remove_leftovers(out):
    """Removes the views of earlier starts that were not cleaned up (the port was stopped from
    outside, e.g. Task Manager). On a drive without links each is a full copy of the game, so
    they piled up (GitHub #22). Links are removed without following them into the dumps."""
    for prefix in ('game-update-', 'mod-game-'):
        for stale in Path(out).glob(prefix + '*'):
            if stale.is_dir() and not is_link(stale):
                try:
                    remove_view(stale)
                    print(f'Removed a combined game folder left by an earlier start: {stale.name}',
                          flush=True)
                except OSError as error:
                    print(f'Could not remove {stale}: {error}', flush=True)


def remove_view(path):
    """Deletes a view made by create_view (the dumps stay untouched)."""
    if Path(path).exists():
        remove(path)
