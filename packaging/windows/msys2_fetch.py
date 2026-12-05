#!/usr/bin/env python3
"""Downloads MSYS2 CLANG64 packages with their dependencies and unpacks them into a sysroot, for
cross-compiling the Windows build from Linux (packaging/windows/cross-build.sh).

Every package archive and the clang64.db snapshot must match a SHA-256 approved in
approved-downloads.json, keyed by file name. That manifest is a reviewed, owner-approved
snapshot (the 2026-12-02 approval): a missing or mismatched entry fails closed before the
database is read or anything is downloaded. A digest from the same live repository is
integrity only, not authenticity.

usage: msys2_fetch.py [--mirror PATH] DB_FILE CACHE_DIR SYSROOT pkg [pkg ...]

With --mirror (or EXMBO_WINDOWS_MIRROR, or the default .agent-work/windows-mirror),
the database and every package come from that verified local mirror and the network is
never used. The mirror only supplies approved bytes: the digest checks below still run.
"""
import hashlib
import io
import json
import os
import re
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

# One alias rule for every parser; scripts/ is also shipped in the port.
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
sys.path.insert(0, str(Path(__file__).resolve().parent))
from winpath import windows_alias  # noqa: E402
import windows_mirror  # noqa: E402

REPO = 'https://repo.msys2.org/mingw/clang64/'
PREFIX = 'mingw-w64-clang-x86_64-'
MANIFEST = Path(__file__).with_name('approved-downloads.json')
TRUSTED_HOST = 'repo.msys2.org'
PACKAGE_NAME = re.compile(r'[A-Za-z0-9][A-Za-z0-9._+~-]*\.pkg\.tar\.(?:zst|xz)')
CHUNK = 1 << 20
MAX_DOWNLOAD_BYTES = 512 * 1024 * 1024
SOCKET_TIMEOUT = 60
# The socket timeout bounds one blocking read; a server that drips still needs a total bound.
TOTAL_TIMEOUT = 30 * 60
# Decompressed caps: the compressed download cap alone does not bound zstd/tar expansion.
MAX_DB_ENTRY_BYTES = 16 * 1024 * 1024
MAX_DB_TOTAL_BYTES = 256 * 1024 * 1024
MAX_PACKAGE_ENTRY_BYTES = 2 * 1024 * 1024 * 1024
MAX_PACKAGE_TOTAL_BYTES = 8 * 1024 * 1024 * 1024


class DownloadError(SystemExit):
    pass


class _CheckedRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        require_trusted_url(newurl)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


_OPENER = urllib.request.build_opener(_CheckedRedirect)
# Set while reading a mirror: any attempted request is a bug, not a fallback.
_MIRROR_MODE = False


def require_trusted_url(url):
    parsed = urllib.parse.urlparse(url)
    if (parsed.scheme != 'https' or parsed.hostname != TRUSTED_HOST
            or parsed.port not in (None, 443)
            or not parsed.path.startswith('/mingw/clang64/')):
        raise DownloadError(f'refusing {url}: HTTPS to {TRUSTED_HOST}:443 is required')
    if parsed.username or parsed.password:
        raise DownloadError(f'refusing {url}: embedded credentials')


def open_url(url):
    if _MIRROR_MODE:
        raise DownloadError(f'refusing network access in mirror mode: {url}')
    require_trusted_url(url)
    request = urllib.request.Request(url, headers={'User-Agent': 'exmbo-msys2-fetch'})
    return _OPENER.open(request, timeout=SOCKET_TIMEOUT)


def load_approved(path=MANIFEST):
    try:
        data = json.loads(Path(path).read_text(encoding='utf-8'))
    except (OSError, ValueError) as error:
        raise DownloadError(f'cannot read the approved download manifest {path}: {error}')
    approved = data.get('approved') if isinstance(data, dict) else None
    if not isinstance(approved, dict):
        raise DownloadError(f'{path}: "approved" must be an object of file name to SHA-256')
    return approved


def approved_digest(name, approved, manifest=MANIFEST):
    digest = approved.get(name)
    if not isinstance(digest, str) or not re.fullmatch(r'[0-9a-fA-F]{64}', digest):
        raise DownloadError(
            f'refusing {name}: no approved SHA-256 in {Path(manifest).name}; '
            'add a reviewed digest before building the Windows sysroot')
    return digest.lower()


def package_name(name):
    """A bare package file name from the database; never let the DB choose a path."""
    if (not isinstance(name, str) or not PACKAGE_NAME.fullmatch(name)
            or '/' in name or '\\' in name or windows_alias(name)):
        raise DownloadError(f'refusing unsafe package name {name!r}')
    return name


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as source:
        for chunk in iter(lambda: source.read(CHUNK), b''):
            digest.update(chunk)
    return digest.hexdigest()


def download_verified(filename, target, approved, manifest=MANIFEST):
    """Download one approved package; verify both a cached file and a fresh download."""
    expected = approved_digest(filename, approved, manifest)
    target = Path(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists():
        if sha256_file(target) == expected:
            return target
        target.unlink()
    url = REPO + filename
    print('fetch', filename, flush=True)
    fd, partial = tempfile.mkstemp(prefix=target.name + '.', suffix='.part', dir=target.parent)
    digest = hashlib.sha256()
    deadline = time.monotonic() + TOTAL_TIMEOUT
    try:
        with open_url(url) as response, os.fdopen(fd, 'wb') as out:
            length = getattr(response, 'headers', {}).get('Content-Length')
            try:
                claimed = int(length) if length else 0
            except (TypeError, ValueError):
                claimed = 0
            if claimed > MAX_DOWNLOAD_BYTES:
                raise DownloadError(f'{filename}: download is larger than the allowed size')
            done = 0
            while True:
                if time.monotonic() >= deadline:
                    raise DownloadError(f'{filename}: download took longer than the allowed time')
                chunk = response.read(CHUNK)
                if not chunk:
                    break
                done += len(chunk)
                if done > MAX_DOWNLOAD_BYTES:
                    raise DownloadError(f'{filename}: download is larger than the allowed size')
                digest.update(chunk)
                out.write(chunk)
        if digest.hexdigest() != expected:
            raise DownloadError(f'{filename}: downloaded SHA-256 does not match the approved digest')
        os.replace(partial, target)
    except BaseException:
        try:
            os.unlink(partial)
        except OSError:
            pass
        raise
    return target


def check_tar_limits(stream, entry_limit, total_limit, label):
    """Charge decompressed tar bytes against per-entry and total caps.

    The declared size is checked first; regular-entry data is then read and charged again, so a
    lying header cannot exceed the cap. Other entry types carry no file data.
    """
    seen = 0
    with tarfile.open(fileobj=stream, mode='r|') as tar:
        for member in tar:
            declared = member.size
            if declared < 0 or declared > entry_limit or seen + declared > total_limit:
                raise DownloadError(f'{label}: {member.name} exceeds the decompressed size cap')
            if member.isfile():
                source = tar.extractfile(member)
                remaining = declared
                while remaining:
                    chunk = source.read(min(CHUNK, remaining))
                    if not chunk:
                        break
                    remaining -= len(chunk)
                    seen += len(chunk)
                    if seen > total_limit:
                        raise DownloadError(
                            f'{label}: decompressed data exceeds the total size cap')
    return seen


def check_tar_zst(path, entry_limit, total_limit, label):
    """Check a zstd-compressed tar without extracting it or holding it all in memory."""
    process = subprocess.Popen(
        ['zstd', '-dc', str(path)],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
    )
    try:
        check_tar_limits(process.stdout, entry_limit, total_limit, label)
        if process.wait() != 0:
            raise DownloadError(f'{label}: zstd could not decompress the archive')
    finally:
        if process.poll() is None:
            process.kill()
            process.wait()


def read_db(path):
    check_tar_zst(path, MAX_DB_ENTRY_BYTES, MAX_DB_TOTAL_BYTES, Path(path).name)
    raw = subprocess.run(['zstd', '-dc', path], check=True, stdout=subprocess.PIPE).stdout
    pkgs, provides = {}, {}
    with tarfile.open(fileobj=io.BytesIO(raw)) as tar:
        for member in tar.getmembers():
            if not member.name.endswith('/desc'):
                continue
            text = tar.extractfile(member).read().decode()
            fields, key = {}, None
            for line in text.splitlines():
                if line.startswith('%') and line.endswith('%'):
                    key = line.strip('%')
                    fields[key] = []
                elif line and key:
                    fields[key].append(line)
            name = fields['NAME'][0]
            pkgs[name] = fields
            for p in fields.get('PROVIDES', []):
                provides.setdefault(re.split(r'[<>=]', p)[0], name)
    return pkgs, provides


def resolve(pkgs, provides, wanted):
    order, seen = [], set()
    stack = list(wanted)
    while stack:
        dep = re.split(r'[<>=]', stack.pop())[0]
        name = dep if dep in pkgs else provides.get(dep)
        if name is None:
            print(f'warning: {dep} not found', file=sys.stderr)
            continue
        if name in seen:
            continue
        seen.add(name)
        order.append(name)
        stack.extend(pkgs[name].get('DEPENDS', []))
    return order


def package_downloads(pkgs, provides, wanted, approved, manifest=MANIFEST):
    """Resolve and approve every package before the cache or sysroot is created."""
    downloads = []
    for name in sorted(resolve(pkgs, provides, wanted)):
        filename = package_name(pkgs[name]['FILENAME'][0])
        approved_digest(filename, approved, manifest)
        downloads.append(filename)
    return downloads


def main(argv=None, manifest=MANIFEST):
    argv = list(sys.argv[1:] if argv is None else argv)
    if '--manifest' in argv:
        at = argv.index('--manifest')
        if at + 1 >= len(argv):
            raise DownloadError('--manifest requires a path')
        manifest = Path(argv[at + 1])
        del argv[at:at + 2]
    if argv[:1] == ['--check-manifest']:
        approved = load_approved(manifest)
        name = Path(argv[1]).name if len(argv) > 1 else 'clang64.db'
        approved_digest(name, approved, manifest)
        print('approved', name)
        return
    mirror_arg = None
    if '--mirror' in argv:
        at = argv.index('--mirror')
        if at + 1 >= len(argv):
            raise DownloadError('--mirror requires a path')
        mirror_arg = argv[at + 1]
        del argv[at:at + 2]
    if len(argv) < 3:
        raise DownloadError('usage: msys2_fetch.py [--manifest PATH] [--mirror PATH] '
                            'DB CACHE SYSROOT pkg...')
    db, cache, root = Path(argv[0]), Path(argv[1]), Path(argv[2])
    approved = load_approved(manifest)
    # The database decides which package file names are fetched; pin the snapshot too.
    # Read from one verified private copy, never from the path that was hashed: a
    # writer that swaps the file after the check cannot change what is parsed.
    expected = approved_digest(db.name, approved, manifest)
    try:
        with windows_mirror.verified_copy_file(
                db, expected, Path(db).name) as verified_db:
            pkgs, provides = read_db(verified_db)
    except windows_mirror.MirrorError as error:
        raise DownloadError(str(error))
    wanted = [PREFIX + n if not n.startswith(PREFIX) else n for n in argv[3:]]
    downloads = package_downloads(pkgs, provides, wanted, approved, manifest)
    root.mkdir(parents=True, exist_ok=True)
    mirror, _ = windows_mirror.select_mirror(mirror_arg)
    if mirror is not None:
        global _MIRROR_MODE
        _MIRROR_MODE = True
        if Path(db).resolve() != windows_mirror.mirror_path(mirror, 'clang64.db').resolve():
            raise DownloadError(
                f'mirror mode: the database must be {mirror}/clang64.db, not {db}')
        print(f'mirror {mirror}: {len(downloads)} approved packages', flush=True)
        try:
            for filename in downloads:
                # Extract only the private, digest-checked copy.
                with windows_mirror.verified_copy(approved, filename, mirror) as target:
                    check_tar_zst(
                        target, MAX_PACKAGE_ENTRY_BYTES, MAX_PACKAGE_TOTAL_BYTES, filename)
                    subprocess.run(['bsdtar', '-xf', str(target), '-C', str(root),
                                    '--exclude', '.*'], check=True)
        except windows_mirror.MirrorError as error:
            raise DownloadError(str(error))
    else:
        cache.mkdir(parents=True, exist_ok=True)
        try:
            for filename in downloads:
                target = download_verified(filename, cache / filename, approved)
                with windows_mirror.verified_copy_file(
                        target, approved[filename], filename) as verified:
                    check_tar_zst(
                        verified, MAX_PACKAGE_ENTRY_BYTES, MAX_PACKAGE_TOTAL_BYTES, filename)
                    subprocess.run(['bsdtar', '-xf', str(verified), '-C', str(root),
                                    '--exclude', '.*'], check=True)
        except windows_mirror.MirrorError as error:
            raise DownloadError(str(error))
    print(len(downloads), 'packages in', root)


if __name__ == '__main__':
    main()
