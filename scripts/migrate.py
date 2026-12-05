# SPDX-License-Identifier: GPL-2.0-or-later
"""Atomic, no-follow migrations from the pre-rename names.

Every migration here is:

* atomic: the copy is made in a temporary directory/file beside the destination, fsynced and
  renamed into place, so an interrupted start never leaves a partial destination that a later
  run trusts;
* no-follow: a symlinked legacy file or directory is refused (or, inside a data folder,
  skipped), so a symlink can never become a settings, save or code-loading path;
* idempotent: an existing destination is never overwritten; missing files are merged once;
* never destructive: the old file/folder is copied, not moved, and stays as a backup.

A migrated secret is written owner-only (0600). If its source is group/world-writable it is not
migrated at all (the same rule as patch 12's owner-only secrets).
"""
import json
import os
import shutil
import stat
import tempfile
from pathlib import Path

MARKER = '.exmbo-migration-complete'
OWNER_ONLY = 0o600


class MigrationError(RuntimeError):
    """A legacy path is unsafe or a copy failed; the destination was not replaced."""


def _is_symlink(path):
    return os.path.islink(path)


def _lexists(path):
    return os.path.lexists(path)


def _fsync_file(handle):
    try:
        os.fsync(handle.fileno())
    except OSError:
        pass


def _fsync_dir(path):
    try:
        fd = os.open(path, os.O_RDONLY)
    except OSError:
        return
    try:
        os.fsync(fd)
    except OSError:
        pass
    finally:
        os.close(fd)


def _write_marker(directory):
    """Create the completion marker without following a symlink planted at its name."""
    marker = Path(directory) / MARKER
    if _lexists(marker):
        return
    flags = os.O_CREAT | os.O_EXCL | os.O_WRONLY
    if hasattr(os, 'O_NOFOLLOW'):
        flags |= os.O_NOFOLLOW
    try:
        fd = os.open(marker, flags, 0o600)
    except OSError:
        return
    os.close(fd)


def _secret_policy(rel, mode):
    """(reject, final mode, tightened) for a secret; `tightened` drops settings commands."""
    name = Path(rel).name
    if name == 'room-codes' and Path(rel).parent.name == 'gvnet':
        # Patch 12: group-read may be tightened; world access or group/world write is refused.
        if mode & 0o007 or mode & 0o022:
            return True, None, False
        return False, OWNER_ONLY, mode != 0o600
    if name == 'settings.json':
        # A migrated settings file may hold a room code, password, token or commands.
        if mode & 0o007 or mode & 0o022:
            return True, None, False
        return False, OWNER_ONLY, mode != 0o600
    return False, None, False


def _strip_settings_commands(data):
    """A 0640 settings file may have been written by another account: drop its commands.

    Returns None when the file is not a JSON object, so a tightened migration fails closed
    instead of carrying unknown command bytes into the trusted copy.
    """
    try:
        value = json.loads(data)
    except (TypeError, ValueError):
        return None
    if not isinstance(value, dict):
        return None
    for key in ('server_start_command', 'server_stop_command'):
        value.pop(key, None)
    return json.dumps(value, indent=2).encode('utf-8')


def copy_file_atomic(source, dest):
    """Copy one regular file into `dest`; skip when it exists. Returns True when copied."""
    source = Path(source)
    dest = Path(dest)
    if _lexists(dest):
        if _is_symlink(dest):
            raise MigrationError(f'{dest}: refusing a symlinked destination')
        return False
    source_stat = os.lstat(source)
    if stat.S_ISLNK(source_stat.st_mode):
        raise MigrationError(f'{source}: refusing a symlinked legacy file')
    if not stat.S_ISREG(source_stat.st_mode):
        raise MigrationError(f'{source}: not a regular file')
    mode = stat.S_IMODE(source_stat.st_mode)
    reject, final_mode, _ = _secret_policy(source.name, mode)
    if reject:
        raise MigrationError(
            f'{source}: refusing to migrate a group/world-writable secret (mode {mode:04o})'
        )
    if final_mode is None:
        final_mode = mode
    dest.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary = tempfile.mkstemp(prefix=f'.{dest.name}.migrate-', dir=dest.parent)
    try:
        with os.fdopen(fd, 'wb') as out, open(source, 'rb') as inp:
            shutil.copyfileobj(inp, out)
            out.flush()
            _fsync_file(out)
        os.chmod(temporary, final_mode)
        os.replace(temporary, dest)
        _fsync_dir(dest.parent)
    except BaseException:
        try:
            os.unlink(temporary)
        except OSError:
            pass
        raise
    return True


def _copy_tree(source, dest, kind):
    """Copy `source` into the (empty) `dest`; no symlink is followed."""
    for root, dirs, files in os.walk(source, followlinks=False):
        rel_root = Path(root).relative_to(source)
        target_root = dest / rel_root
        target_root.mkdir(parents=True, exist_ok=True)
        for name in list(dirs):
            entry = Path(root) / name
            if _is_symlink(entry):
                if kind in ('plugin', 'root'):
                    raise MigrationError(f'{entry}: refusing a symlinked {kind} entry')
                print(f'Note: skipping symlinked {entry} (not followed).', flush=True)
                dirs.remove(name)
        for name in files:
            entry = Path(root) / name
            rel = entry.relative_to(source)
            if _is_symlink(entry):
                if kind in ('plugin', 'root'):
                    raise MigrationError(f'{entry}: refusing a symlinked {kind} entry')
                print(f'Note: skipping symlinked {entry} (not followed).', flush=True)
                continue
            target = dest / rel
            target.parent.mkdir(parents=True, exist_ok=True)
            source_stat = os.lstat(entry)
            if not stat.S_ISREG(source_stat.st_mode):
                continue
            mode = stat.S_IMODE(source_stat.st_mode)
            reject, final_mode, tightened = _secret_policy(str(rel), mode)
            if reject:
                print(
                    f'Note: not migrating {entry}: group/world-readable or -writable '
                    f'secret (mode {mode:04o}); it was left behind. Rotate the room code '
                    'if it was shared.',
                    flush=True,
                )
                continue
            shutil.copyfile(entry, target)
            if os.stat(target).st_size != source_stat.st_size:
                raise MigrationError(f'{target}: copied size does not match {entry}')
            if tightened and Path(rel).name == 'settings.json':
                stripped = _strip_settings_commands(target.read_bytes())
                if stripped is None:
                    target.unlink()
                    print(
                        f'Note: not migrating {entry}: it is not a JSON object, so its server '
                        'commands cannot be removed; the settings were left behind.',
                        flush=True,
                    )
                    continue
                target.write_bytes(stripped)
            os.chmod(target, final_mode if final_mode is not None else mode)
            with open(target, 'rb') as handle:
                _fsync_file(handle)
        _fsync_dir(target_root)


def _merge_missing(source, dest, kind):
    """Copy entries missing from an existing `dest`; never overwrite and never follow links."""
    for root, dirs, files in os.walk(source, followlinks=False):
        rel_root = Path(root).relative_to(source)
        target_root = dest / rel_root
        target_root.mkdir(parents=True, exist_ok=True)
        for name in list(dirs):
            entry = Path(root) / name
            if _is_symlink(entry):
                if kind in ('plugin', 'root'):
                    raise MigrationError(f'{entry}: refusing a symlinked {kind} entry')
                dirs.remove(name)
                continue
            (target_root / name).mkdir(exist_ok=True)
        for name in files:
            entry = Path(root) / name
            rel = entry.relative_to(source)
            target = dest / rel
            if _lexists(target):
                continue
            if _is_symlink(entry):
                if kind in ('plugin', 'root'):
                    raise MigrationError(f'{entry}: refusing a symlinked {kind} entry')
                continue
            source_stat = os.lstat(entry)
            if not stat.S_ISREG(source_stat.st_mode):
                continue
            mode = stat.S_IMODE(source_stat.st_mode)
            reject, final_mode, tightened = _secret_policy(str(rel), mode)
            if reject:
                print(
                    f'Note: not migrating {entry}: group/world-readable or -writable '
                    f'secret (mode {mode:04o}); it was left behind. Rotate the room code '
                    'if it was shared.',
                    flush=True,
                )
                continue
            shutil.copyfile(entry, target)
            if os.stat(target).st_size != source_stat.st_size:
                raise MigrationError(f'{target}: copied size does not match {entry}')
            if tightened and Path(rel).name == 'settings.json':
                stripped = _strip_settings_commands(target.read_bytes())
                if stripped is None:
                    target.unlink()
                    print(
                        f'Note: not migrating {entry}: it is not a JSON object, so its server '
                        'commands cannot be removed; the settings were left behind.',
                        flush=True,
                    )
                    continue
                target.write_bytes(stripped)
            os.chmod(target, final_mode if final_mode is not None else mode)
            with open(target, 'rb') as handle:
                _fsync_file(handle)
        _fsync_dir(target_root)


def migrate_directory(source, dest, kind='data'):
    """Atomically copy `source` to `dest` (merge missing files if `dest` exists)."""
    source = Path(source)
    dest = Path(dest)
    if not _lexists(source):
        return False
    if _is_symlink(source):
        raise MigrationError(f'{source}: refusing a symlinked legacy {kind} folder')
    if not source.is_dir():
        return False
    if _lexists(dest):
        if _is_symlink(dest):
            raise MigrationError(f'{dest}: refusing a symlinked destination')
        if not dest.is_dir():
            raise MigrationError(f'{dest}: destination is not a folder')
        _merge_missing(source, dest, kind)
        _write_marker(dest)
        return False
    dest.parent.mkdir(parents=True, exist_ok=True)
    temporary = Path(tempfile.mkdtemp(prefix=f'.{dest.name}.migrate-', dir=dest.parent))
    try:
        _copy_tree(source, temporary, kind)
        _write_marker(temporary)
        _fsync_dir(temporary)
        os.replace(temporary, dest)
        _fsync_dir(dest.parent)
    except BaseException:
        shutil.rmtree(temporary, ignore_errors=True)
        raise
    print(f'Note: copied {source} to {dest}; the old folder is kept.', flush=True)
    return True


def migrate_settings_file(data_dir):
    """Copy the pre-rename ini to exmbo.ini (atomically, never following a symlink)."""
    data_dir = Path(data_dir)
    new = data_dir / 'exmbo.ini'
    if _lexists(new):
        if _is_symlink(new):
            raise MigrationError(f'{new}: refusing a symlinked settings file')
        return False
    for name in ('sanctuary.ini', 'gow3.ini'):
        old = data_dir / name
        if not _lexists(old):
            continue
        if _is_symlink(old):
            raise MigrationError(f'{old}: refusing a symlinked legacy settings file')
        copy_file_atomic(old, new)
        print(f'Note: copied {old} to {new}; the old file is kept.', flush=True)
        return True
    return False


LEGACY_DATA_ROOTS = (
    'Robot-vs-exMBO-data',
    'SanctuaryPort-data',
    'sanctuaryport',
    'sanctuary',
)


def rehome_legacy_user_dir(path, data_dir):
    """Move a user folder saved inside a pre-rename data root under today's data folder.

    The old data folder is copied, not moved, so a saved absolute path such as
    `<pkg>/Robot-vs-exMBO-data/user` keeps working as a path but would send net-diag,
    last_run and the GPU caches back to the old tree. The suffix the player chose is kept.
    """
    path = Path(path)
    legacy = {name.casefold() for name in LEGACY_DATA_ROOTS}
    for index, part in enumerate(path.parts):
        if part.casefold() in legacy:
            return Path(data_dir).joinpath(*path.parts[index + 1:])
    return path


def local_data_dir(environ=None):
    """RecompLauncher's `{local}`: %LOCALAPPDATA%, or XDG_DATA_HOME/~/.local/share."""
    environ = os.environ if environ is None else environ
    if os.name == 'nt' or environ.get('LOCALAPPDATA'):
        local = environ.get('LOCALAPPDATA')
        if local:
            return Path(local)
    share = environ.get('XDG_DATA_HOME')
    if share:
        return Path(share)
    home = environ.get('HOME')
    return Path(home) / '.local' / 'share' if home else None


def migrate_local_data(environ=None):
    """Copy a RecompLauncher install's `{local}/sanctuaryport` data to `{local}/exmbo`."""
    local = local_data_dir(environ)
    if local is None:
        return []
    copied = []
    for name in ('sanctuaryport', 'sanctuary'):
        old = local / name
        if old.is_symlink():
            raise MigrationError(f'{old}: refusing a symlinked legacy data folder')
        if old.is_dir() and migrate_directory(old, local / 'exmbo', kind='data'):
            copied.append(old)
    # The old folder's sanctuary.ini becomes exmbo.ini (the RecompLauncher config path).
    dest = local / 'exmbo'
    if dest.is_dir():
        migrate_settings_file(dest)
    return copied
