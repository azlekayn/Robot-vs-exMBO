#!/usr/bin/env python3
"""Puts the Python the Windows package ships into DEST: python.org's embeddable Python (no
installation, no registry) with the wheels run.py's scripts import (Pillow for the window icon,
iced-x86 for the ISA rewrite on CPUs without MOVBE/BMI1/LZCNT). Downloads are kept in CACHE.

Every download must match a SHA-256 approved in approved-downloads.json. That manifest is a
reviewed, owner-approved snapshot (the 2026-12-02 approval): a missing or mismatched entry
fails closed rather than trusting a live feed. A digest from the same feed is integrity only,
not authenticity.

usage: fetch_python.py [--mirror PATH] CACHE DEST

With --mirror (or EXMBO_WINDOWS_MIRROR, or the default .agent-work/windows-mirror)
the embed ZIP and wheels come from that verified local mirror; PyPI is not contacted.
Every file is still checked against approved-downloads.json.
"""
import contextlib
import hashlib
import json
import os
import re
import shutil
import stat
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from pathlib import Path

# One alias rule for every parser; scripts/ is also shipped in the port.
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
sys.path.insert(0, str(Path(__file__).resolve().parent))
from winpath import windows_alias  # noqa: E402
import windows_mirror  # noqa: E402

PYTHON = '3.12.10'
TAG = 'cp312'
WHEELS = [('pillow', None), ('iced-x86', '1.21.0')]

MANIFEST = Path(__file__).with_name('approved-downloads.json')
TRUSTED_HOSTS = {'www.python.org', 'pypi.org', 'files.pythonhosted.org'}
CHUNK = 1 << 20
SOCKET_TIMEOUT = 60
# The socket timeout bounds one blocking read; a server that drips still needs a total bound.
TOTAL_TIMEOUT = 30 * 60
MAX_DOWNLOAD_BYTES = 512 * 1024 * 1024
MAX_METADATA_BYTES = 8 * 1024 * 1024
MAX_ENTRIES = 4096
MAX_ENTRY_BYTES = 256 * 1024 * 1024
MAX_TOTAL_BYTES = 1024 * 1024 * 1024


class DownloadError(SystemExit):
    pass


class _CheckedRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        require_trusted_url(newurl)
        return super().redirect_request(req, fp, code, msg, headers, newurl)


_OPENER = urllib.request.build_opener(_CheckedRedirect)


def require_trusted_url(url):
    """HTTPS to a host that ships Python or its wheels; never a plain-HTTP or arbitrary feed."""
    parsed = urllib.parse.urlparse(url)
    if parsed.scheme != 'https' or parsed.hostname not in TRUSTED_HOSTS:
        raise DownloadError(f'refusing {url}: HTTPS to one of {sorted(TRUSTED_HOSTS)} is required')
    if parsed.port not in (None, 443):
        raise DownloadError(f'refusing {url}: only port 443 is accepted')
    if parsed.username or parsed.password:
        raise DownloadError(f'refusing {url}: embedded credentials')


def open_url(url):
    require_trusted_url(url)
    request = urllib.request.Request(url, headers={'User-Agent': 'exmbo-python-fetch'})
    return _OPENER.open(request, timeout=SOCKET_TIMEOUT)


def fetch_json(url):
    """Read one small JSON document with the same total deadline as a download."""
    deadline = time.monotonic() + TOTAL_TIMEOUT
    data = bytearray()
    with open_url(url) as response:
        while True:
            if time.monotonic() >= deadline:
                raise DownloadError(f'{url}: request took longer than the allowed time')
            chunk = response.read(CHUNK)
            if not chunk:
                break
            data.extend(chunk)
            if len(data) > MAX_METADATA_BYTES:
                raise DownloadError(f'{url}: response is larger than the allowed size')
    try:
        return json.loads(data)
    except ValueError as error:
        raise DownloadError(f'{url}: response is not JSON: {error}')


def load_approved(path=MANIFEST):
    try:
        data = json.loads(Path(path).read_text(encoding='utf-8'))
    except (OSError, ValueError) as error:
        raise DownloadError(f'cannot read the approved download manifest {path}: {error}')
    approved = data.get('approved') if isinstance(data, dict) else None
    if not isinstance(approved, dict):
        raise DownloadError(f'{path}: "approved" must be an object of URL to SHA-256')
    return approved


def approved_digest(url, approved, manifest=MANIFEST):
    digest = approved.get(url)
    if not isinstance(digest, str) or not re.fullmatch(r'[0-9a-fA-F]{64}', digest):
        raise DownloadError(
            f'refusing {url}: no approved SHA-256 in {Path(manifest).name}; '
            'add a reviewed digest before building the Windows package')
    return digest.lower()


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as source:
        for chunk in iter(lambda: source.read(CHUNK), b''):
            digest.update(chunk)
    return digest.hexdigest()


def download_verified(url, target, approved, manifest=MANIFEST):
    """Download `url` to `target` only when its bytes match the approved digest."""
    expected = approved_digest(url, approved, manifest)
    target = Path(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.exists() and sha256_file(target) == expected:
        return target
    if target.exists():
        target.unlink()
    print('fetch', url, flush=True)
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
                raise DownloadError(f'{url}: download is larger than the allowed size')
            done = 0
            while True:
                if time.monotonic() >= deadline:
                    raise DownloadError(f'{url}: download took longer than the allowed time')
                chunk = response.read(CHUNK)
                if not chunk:
                    break
                done += len(chunk)
                if done > MAX_DOWNLOAD_BYTES:
                    raise DownloadError(f'{url}: download is larger than the allowed size')
                digest.update(chunk)
                out.write(chunk)
        if digest.hexdigest() != expected:
            raise DownloadError(f'{url}: downloaded SHA-256 does not match the approved digest')
        os.replace(partial, target)
    except BaseException:
        try:
            os.unlink(partial)
        except OSError:
            pass
        raise
    return target


def safe_filename(name):
    if (not name or name != Path(name).name or '/' in name or '\\' in name
            or ':' in name or windows_alias(name)):
        raise DownloadError(f'refusing unsafe file name {name!r}')
    return name


def safe_extract(archive, dest):
    """Extract a zip under `dest`, refusing absolute/.. names, Windows aliases and symlinks.
    Entry count, per-entry size and total uncompressed bytes are capped."""
    members = archive.infolist()
    if len(members) > MAX_ENTRIES:
        raise DownloadError(f'{archive.filename}: too many zip entries')
    root = Path(dest).resolve()
    root.mkdir(parents=True, exist_ok=True)
    total = 0
    for member in members:
        name = member.filename
        if not name or '\0' in name or '\\' in name:
            raise DownloadError(f'{archive.filename}: unsafe zip member {name!r}')
        parts = []
        for part in name.split('/'):
            if part in ('', '.'):
                continue
            if part == '..' or ':' in part or windows_alias(part):
                raise DownloadError(f'{archive.filename}: unsafe zip member {name!r}')
            parts.append(part)
        if not parts:
            raise DownloadError(f'{archive.filename}: unsafe zip member {name!r}')
        target = root.joinpath(*parts)
        if not target.resolve().is_relative_to(root):
            raise DownloadError(f'{archive.filename}: {name} leaves the destination')
        if stat.S_ISLNK(member.external_attr >> 16):
            raise DownloadError(f'{archive.filename}: {name} is a symlink')
        if member.is_dir():
            target.mkdir(parents=True, exist_ok=True)
            continue
        if member.file_size > MAX_ENTRY_BYTES or total + member.file_size > MAX_TOTAL_BYTES:
            raise DownloadError(f'{archive.filename}: {name} is larger than the allowed size')
        target.parent.mkdir(parents=True, exist_ok=True)
        copied = 0
        with archive.open(member) as source, open(target, 'wb') as out:
            for chunk in iter(lambda: source.read(CHUNK), b''):
                copied += len(chunk)
                if copied > MAX_ENTRY_BYTES or total + copied > MAX_TOTAL_BYTES:
                    target.unlink(missing_ok=True)
                    raise DownloadError(f'{archive.filename}: {name} is larger than the allowed size')
                out.write(chunk)
        total += copied


def wheel_url(name, version):
    url = f'https://pypi.org/pypi/{name}/{version}/json' if version else f'https://pypi.org/pypi/{name}/json'
    files = fetch_json(url)['urls']
    for wanted in (f'-{TAG}-{TAG}-win_amd64.whl', '-abi3-win_amd64.whl'):
        for entry in files:
            if entry['filename'].endswith(wanted) and entry['filename'].split('-')[2].startswith('cp'):
                return entry['url'], entry['filename']
    raise DownloadError(f'No Windows wheel of {name} for {TAG}')


def embed_url():
    return f'https://www.python.org/ftp/python/{PYTHON}/python-{PYTHON}-embed-amd64.zip'


def required_downloads(approved, manifest=MANIFEST, mirror=None):
    """Resolve and approve every archive (embed and wheels) before any cache/output change.

    In mirror mode the file names come from the manifest keys instead of a PyPI JSON
    lookup, so checking a build needs no network at all."""
    embed = embed_url()
    approved_digest(embed, approved, manifest)
    wheels = []
    if mirror is None:
        for name, version in WHEELS:
            url, filename = wheel_url(name, version)
            filename = safe_filename(filename)
            approved_digest(url, approved, manifest)
            wheels.append((url, filename))
    else:
        for name, _version in WHEELS:
            wanted = name.replace('-', '_') + '-'
            matches = []
            for url in approved:
                filename = safe_filename(url.rsplit('/', 1)[-1])
                if (filename.startswith(wanted)
                        and filename.endswith(('-cp312-cp312-win_amd64.whl',
                                               '-cp38-abi3-win_amd64.whl'))):
                    approved_digest(url, approved, manifest)
                    windows_mirror.require(approved, url, mirror)
                    matches.append((url, filename))
            if len(matches) != 1:
                raise DownloadError(
                    f'mirror manifest must approve exactly one Windows wheel of {name}, '
                    f'found {len(matches)}')
            wheels.append(matches[0])
    return embed, wheels


def extract(embed_file, wheel_files, dest):
    """Unpack the embed ZIP and wheels into `dest`; uses only the caller's files."""
    if dest.exists():
        shutil.rmtree(dest)
    with zipfile.ZipFile(embed_file) as archive:
        safe_extract(archive, dest)
    site = dest / 'Lib' / 'site-packages'
    site.mkdir(parents=True)
    for wheel in wheel_files:
        with zipfile.ZipFile(wheel) as archive:
            safe_extract(archive, site)


def check_manifest(manifest=MANIFEST, mirror=None):
    """Fail closed before a caller creates a cache, output or staging folder."""
    embed, wheels = required_downloads(load_approved(manifest), manifest, mirror)
    print('approved', embed)
    for url, _ in wheels:
        print('approved', url)


def main(argv=None, manifest=MANIFEST):
    argv = list(sys.argv[1:] if argv is None else argv)
    if '--manifest' in argv:
        at = argv.index('--manifest')
        if at + 1 >= len(argv):
            raise DownloadError('--manifest requires a path')
        manifest = Path(argv[at + 1])
        del argv[at:at + 2]
    mirror_arg = None
    if '--mirror' in argv:
        at = argv.index('--mirror')
        if at + 1 >= len(argv):
            raise DownloadError('--mirror requires a path')
        mirror_arg = argv[at + 1]
        del argv[at:at + 2]
    mirror, _ = windows_mirror.select_mirror(mirror_arg)
    if argv[:1] == ['--check-manifest']:
        check_manifest(manifest, mirror)
        return
    if len(argv) < 2:
        raise DownloadError('usage: fetch_python.py [--manifest PATH] [--mirror PATH] CACHE DEST')
    cache, dest = Path(argv[0]), Path(argv[1])
    approved = load_approved(manifest)
    # The complete required set is approved before the cache, dest or an archive is touched.
    embed, wheels = required_downloads(approved, manifest, mirror)
    try:
        if mirror is not None:
            # Extract only private, digest-checked copies: swapping a mirror path
            # after verification cannot change what zipfile reads.
            with contextlib.ExitStack() as stack:
                embed_file = stack.enter_context(
                    windows_mirror.verified_copy(approved, embed, mirror))
                wheel_files = [stack.enter_context(
                    windows_mirror.verified_copy(approved, url, mirror))
                    for url, _filename in wheels]
                extract(embed_file, wheel_files, dest)
        else:
            cache.mkdir(parents=True, exist_ok=True)
            # Same one-open rule for the download cache: hash a private copy while
            # copying it and unpack only that copy.
            with contextlib.ExitStack() as stack:
                embed_file = download_verified(
                    embed, cache / f'python-{PYTHON}-embed-amd64.zip', approved)
                embed_verified = stack.enter_context(
                    windows_mirror.verified_copy_file(
                        embed_file, approved[embed],
                        f'python-{PYTHON}-embed-amd64.zip'))
                wheel_verified = [stack.enter_context(
                    windows_mirror.verified_copy_file(
                        download_verified(url, cache / filename, approved),
                        approved[url], filename))
                    for url, filename in wheels]
                extract(embed_verified, wheel_verified, dest)
    except BaseException:
        shutil.rmtree(dest, ignore_errors=True)
        raise
    # The embeddable Python reads its search path from python3XX._pth only, without the folder of
    # the script it runs: add site-packages, the port folder (run.py) and scripts/ (the scripts
    # import each other), relative to python/.
    pth = next(dest.glob('python3*._pth'))
    lines = [line for line in pth.read_text().splitlines() if line.strip() != '#import site']
    lines[1:1] = ['Lib\\site-packages', '..', '..\\scripts']
    lines.append('import site')
    pth.write_text('\n'.join(lines) + '\n')
    print('Python', PYTHON, 'in', dest)


if __name__ == '__main__':
    main()
