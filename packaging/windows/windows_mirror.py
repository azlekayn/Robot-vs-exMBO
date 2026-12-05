#!/usr/bin/env python3
"""Project-local mirror of the approved Windows download bytes.

``packaging/windows/approved-downloads.json`` stays the only authority: every file
this module hands out is verified against its approved SHA-256 first. A mirror is
a reviewed-bytes cache so builds do not depend on the rolling MSYS2 database or
on live python.org/PyPI metadata. It never approves anything and it is not part
of the repository.

Layout (all under one directory)::

    clang64.db                  the approved MSYS2 database snapshot
    files/<file name>           the 140 MSYS2 packages, the Python embed ZIP and
                                the two wheels, keyed by the manifest/URL basename
    MIRROR.json                 provenance: manifest digest, creation time, hashes
    SHA256SUMS                  the same hashes in sha256sum format

Selection:

* ``--mirror PATH`` or ``EXMBO_WINDOWS_MIRROR`` asks for that mirror and
  fails closed if it is missing or incomplete;
* otherwise ``<repo>/.agent-work/windows-mirror`` is used when it exists;
* otherwise the caller may fall back to the live feeds with the same digest
  checks (the pre-mirror behaviour).

usage:
    windows_mirror.py path [--mirror PATH]
    windows_mirror.py verify [--mirror PATH] [--manifest PATH]
    windows_mirror.py populate --mirror PATH --msys2-cache DIR --python-cache DIR
                               [--manifest PATH]
"""
import contextlib
import hashlib
import json
import os
import shutil
import stat
import sys
import tempfile
import time
from pathlib import Path

try:  # POSIX only; the MSYS2 host has no fcntl module.
    import fcntl
except ImportError:  # pragma: no cover
    fcntl = None

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
from winpath import windows_alias  # noqa: E402

SCHEMA = 1
DEFAULT_DIR = Path('.agent-work') / 'windows-mirror'
MANIFEST = Path(__file__).with_name('approved-downloads.json')
CHUNK = 1 << 20


class MirrorError(SystemExit):
    pass


def repo_root():
    return Path(__file__).resolve().parents[2]


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as source:
        for chunk in iter(lambda: source.read(CHUNK), b''):
            digest.update(chunk)
    return digest.hexdigest()


def load_approved(manifest=MANIFEST):
    try:
        data = json.loads(Path(manifest).read_text(encoding='utf-8'))
    except (OSError, ValueError) as error:
        raise MirrorError(f'cannot read the approved download manifest {manifest}: {error}')
    approved = data.get('approved') if isinstance(data, dict) else None
    if not isinstance(approved, dict):
        raise MirrorError(f'{manifest}: "approved" must be an object')
    return approved


def select_mirror(explicit=None):
    """Return (path, required) or (None, False) when the live feeds may be used.

    ``required`` is True when the caller named a mirror (flag or environment);
    a named-but-missing mirror is an error, never a silent live download.
    """
    named = explicit or os.environ.get('EXMBO_WINDOWS_MIRROR')
    if named:
        path = Path(named).expanduser().resolve()
        if not path.is_dir():
            raise MirrorError(
                f'mirror {path} does not exist; populate it with '
                'packaging/windows/windows_mirror.py populate')
        return path, True
    default = (repo_root() / DEFAULT_DIR).resolve()
    if default.is_dir():
        return default, False
    return None, False


def mirror_name(key):
    """The mirror file name for a manifest key (package name or URL)."""
    if key == 'clang64.db':
        return key
    name = key.rsplit('/', 1)[-1]
    if (not name or name != Path(name).name or '/' in name or '\\' in name
            or ':' in name or windows_alias(name)):
        raise MirrorError(f'refusing unsafe mirror file name {key!r}')
    return name


def mirror_path(mirror, key):
    name = mirror_name(key)
    return Path(mirror) / name if name == 'clang64.db' else Path(mirror) / 'files' / name


def _expected_error(label, path, error):
    return MirrorError(f'cannot open approved file {label} at {path}: {error.strerror}')


def _open_regular(path, label):
    """Open `path` for reading and require a regular file.

    O_NOFOLLOW refuses a symlink; O_NONBLOCK makes a FIFO fail instead of
    blocking the build on open. The non-blocking flag (only needed for the
    open) is cleared afterwards. Returns the descriptor."""
    flags = (os.O_RDONLY | getattr(os, 'O_NOFOLLOW', 0)
             | getattr(os, 'O_NONBLOCK', 0))
    try:
        fd = os.open(path, flags)
    except OSError as error:
        raise _expected_error(label, path, error)
    try:
        info = os.fstat(fd)
        if not stat.S_ISREG(info.st_mode):
            raise MirrorError(
                f'refusing approved file {label} at {path}: not a regular file')
        if fcntl is not None and getattr(os, 'O_NONBLOCK', 0):
            current = fcntl.fcntl(fd, fcntl.F_GETFL)
            fcntl.fcntl(fd, fcntl.F_SETFL, current & ~os.O_NONBLOCK)
    except BaseException:
        os.close(fd)
        raise
    return fd


def _hash_fd(source):
    digest = hashlib.sha256()
    for chunk in iter(lambda: source.read(CHUNK), b''):
        digest.update(chunk)
    return digest.hexdigest()


def require(approved, key, mirror):
    """Path of an approved entry inside `mirror`, verified; raises MirrorError.

    Verification only: no bytes are handed to a caller. Use `verified_copy` when
    the caller is going to extract or otherwise consume the file."""
    path = mirror_path(mirror, key)
    label = mirror_name(key)
    with os.fdopen(_open_regular(path, label), 'rb') as source:
        actual = _hash_fd(source)
    if actual != approved[key].lower():
        raise MirrorError(
            f'mirror file {label} does not match the approved SHA-256 '
            f'(expected {approved[key].lower()}, got {actual}); remove it and '
            're-populate the mirror from reviewed bytes')
    return path


@contextlib.contextmanager
def verified_copy_file(path, expected, label):
    """Copy `path` once into a private O_EXCL|O_NOFOLLOW temp file, hashing while
    copying, and yield only that verified copy.

    The source is opened once with O_NOFOLLOW. A later write, rename or symlink
    swap of the source cannot change what the caller reads: extraction and
    `zipfile`/`bsdtar` use the private copy, never the source path again."""
    path = Path(path)
    source_fd = None
    tmpdir = None
    try:
        source_fd = _open_regular(path, label)
        tmpdir = Path(tempfile.mkdtemp(prefix='sanctuary-verified-'))
        copy = tmpdir / 'blob'
        flags = (os.O_WRONLY | os.O_CREAT | os.O_EXCL
                 | getattr(os, 'O_NOFOLLOW', 0))
        dest_fd = os.open(copy, flags, 0o600)
        digest = hashlib.sha256()
        with os.fdopen(source_fd, 'rb') as source, os.fdopen(dest_fd, 'wb') as out:
            source_fd = None
            for chunk in iter(lambda: source.read(CHUNK), b''):
                digest.update(chunk)
                out.write(chunk)
            out.flush()
            os.fsync(out.fileno())
        actual = digest.hexdigest()
        if actual != expected.lower():
            raise MirrorError(
                f'file {label} does not match the approved SHA-256 '
                f'(expected {expected.lower()}, got {actual}); refusing to use it')
        yield copy
    finally:
        if source_fd is not None:
            os.close(source_fd)
        if tmpdir is not None:
            shutil.rmtree(tmpdir, ignore_errors=True)


@contextlib.contextmanager
def verified_copy(approved, key, mirror):
    """Private verified copy of an approved entry from `mirror`; yields its path."""
    label = mirror_name(key)
    with verified_copy_file(mirror_path(mirror, key), approved[key], label) as copy:
        yield copy


def missing(approved, mirror):
    out = []
    for key, digest in approved.items():
        path = mirror_path(mirror, key)
        if not path.is_file():
            out.append((mirror_name(key), 'missing'))
        elif sha256_file(path) != digest.lower():
            out.append((mirror_name(key), 'digest mismatch'))
    return out


def source_for(key, msys2_cache, python_cache):
    name = mirror_name(key)
    if name == 'clang64.db' or name.endswith(('.pkg.tar.zst', '.pkg.tar.xz')):
        # Accept both a flat cache and a refresh-candidate work directory, which
        # keeps the database at its root and the packages under packages/.
        for base in (Path(msys2_cache), Path(msys2_cache) / 'packages'):
            candidate = base / name
            if candidate.is_file():
                return candidate
        return Path(msys2_cache) / name
    return Path(python_cache) / name


def populate(mirror, msys2_cache, python_cache, manifest=MANIFEST):
    """Copy approved bytes from local caches into `mirror`; never downloads.

    Aborts, writing nothing, if a cached file is missing or its digest differs.
    """
    approved = load_approved(manifest)
    mirror = Path(mirror).resolve()
    missing_sources = []
    bad = []
    for key, digest in sorted(approved.items()):
        source = source_for(key, msys2_cache, python_cache)
        if not source.is_file():
            missing_sources.append((mirror_name(key), str(source)))
        elif sha256_file(source) != digest.lower():
            bad.append((mirror_name(key), str(source)))
    if missing_sources or bad:
        for name, source in missing_sources:
            print(f'missing source for {name}: {source}', file=sys.stderr)
        for name, source in bad:
            print(f'source for {name} does not match the approved digest: {source}',
                  file=sys.stderr)
        raise MirrorError(
            f'{len(missing_sources) + len(bad)} approved file(s) unavailable; '
            'the mirror was not written. Supply the reviewed cache or generate a '
            'new candidate for review.')

    (mirror / 'files').mkdir(parents=True, exist_ok=True)
    written = []
    for key, digest in sorted(approved.items()):
        target = mirror_path(mirror, key)
        source = source_for(key, msys2_cache, python_cache)
        target.parent.mkdir(parents=True, exist_ok=True)
        fd, partial = tempfile.mkstemp(prefix=target.name + '.', suffix='.part',
                                       dir=str(target.parent))
        try:
            with os.fdopen(fd, 'wb') as out, open(source, 'rb') as src:
                digest_check = hashlib.sha256()
                for chunk in iter(lambda: src.read(CHUNK), b''):
                    digest_check.update(chunk)
                    out.write(chunk)
            if digest_check.hexdigest() != digest.lower():
                raise MirrorError(f'{source} changed while copying')
            os.replace(partial, target)
            os.chmod(target, 0o644)  # readable by the build user/group, not a secret
        except BaseException:
            try:
                os.unlink(partial)
            except OSError:
                pass
            raise
        written.append((mirror_name(key), digest.lower()))

    manifest_digest = sha256_file(manifest)
    metadata = {
        'schema': SCHEMA,
        '_comment': (
            'Local mirror of the bytes approved in packaging/windows/approved-downloads.json. '
            'Not authoritative: builds re-verify every file against the manifest. The manifest '
            'is never edited by this tool.'),
        'created': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
        'manifest': str(Path(manifest).resolve().relative_to(repo_root()))
        if Path(manifest).resolve().is_relative_to(repo_root()) else str(manifest),
        'manifest_sha256': manifest_digest,
        'files': dict(sorted(written)),
    }
    (mirror / 'MIRROR.json').write_text(
        json.dumps(metadata, indent=2) + '\n', encoding='utf-8')
    with open(mirror / 'SHA256SUMS', 'w', encoding='utf-8') as out:
        for name, digest in written:
            rel = name if name == 'clang64.db' else f'files/{name}'
            out.write(f'{digest}  {rel}\n')
    print(f'mirror {mirror}: {len(written)} approved files')
    return written


def verify(mirror, manifest=MANIFEST, quiet=False):
    approved = load_approved(manifest)
    problems = missing(approved, mirror)
    if problems:
        for name, problem in problems:
            print(f'{name}: {problem}', file=sys.stderr)
        raise MirrorError(f'{len(problems)} mirror file(s) are not usable')
    files_dir = Path(mirror) / 'files'
    extras = []
    if files_dir.is_dir():
        approved_names = {mirror_name(key) for key in approved}
        for entry in files_dir.iterdir():
            if entry.is_file() and entry.name not in approved_names:
                extras.append(entry.name)
    if extras:
        print('warning: mirror holds files that are not approved (ignored): '
              + ', '.join(sorted(extras)), file=sys.stderr)
    if not quiet:
        print(f'mirror {Path(mirror).resolve()}: {len(approved)} approved files verified')
    return True


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    if not argv:
        print(__doc__, file=sys.stderr)
        raise MirrorError('choose a command')
    command = argv[0]
    options = {'--mirror': None, '--manifest': None,
               '--msys2-cache': None, '--python-cache': None}
    rest = argv[1:]
    while rest:
        if rest[0] in options and len(rest) >= 2:
            options[rest[0]] = rest[1]
            del rest[:2]
        else:
            raise MirrorError(f'unknown option {rest[0]}')
    explicit = options['--mirror']
    manifest = Path(options['--manifest']) if options['--manifest'] else MANIFEST

    if command == 'path':
        mirror, _ = select_mirror(explicit)
        if mirror is None:
            print('no mirror (live feeds with approved digests)')
            return
        print(mirror)
    elif command == 'verify':
        mirror, _ = select_mirror(explicit)
        if mirror is None:
            raise MirrorError('no mirror selected')
        verify(mirror, manifest)
    elif command == 'populate':
        if not explicit:
            raise MirrorError('populate needs --mirror PATH')
        if not options['--msys2-cache'] or not options['--python-cache']:
            raise MirrorError('populate needs --msys2-cache and --python-cache')
        populate(Path(explicit), options['--msys2-cache'], options['--python-cache'],
                 manifest)
    else:
        raise MirrorError(f'unknown command {command}')


if __name__ == '__main__':
    main()
