#!/usr/bin/env python3
"""Generate a NEW Windows download candidate for review from the live feeds.

This is the only script that talks to the live MSYS2/Python/PyPI feeds. It writes a
candidate JSON next to the review material; it never edits packaging/windows/
approved-downloads.json, never approves an entry and never refreshes a mirror.

Every entry is verified upstream before it is recorded:

* MSYS2 clang64.db and each package: OpenPGP detached .sig checked against the
  MSYS2 keyring, signer fingerprint pinned below.
* Python embed ZIP: detached .asc checked against python.org's release key,
  fingerprint pinned below.
* Wheels: the bytes must match the PyPI JSON API digest for that exact file.

usage:
    refresh_candidate.py [--out PATH] [--work DIR] [--keyring PATH]

Defaults: --out <repo>/.agent-work/windows-downloads/candidate-<date>.json,
--work <out-dir>/work-<date>.  A completed run prints the candidate path; a
reviewer and the owner must approve it before anything is copied into the
tracked manifest.
"""
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import msys2_fetch  # noqa: E402

REPO = Path(__file__).resolve().parents[2]
DB_URL = 'https://repo.msys2.org/mingw/clang64/clang64.db'
DB_SIG_URL = DB_URL + '.sig'
PKG_URL = 'https://repo.msys2.org/mingw/clang64/'
KEYRING_URL = ('https://repo.msys2.org/msys/x86_64/'
               'msys2-keyring-1~20260814-1-any.pkg.tar.zst')
# The keyring itself is pinned: its bytes are the trust anchor for the DB and packages.
KEYRING_SHA256 = 'a9a02c41bc14eb0965fb23b7e7d43a1d0eb20d9e70cbfeb193fcbf68bb0dc5d0'
MSYS2_FINGERPRINT = '5F944B027F7FE2091985AA2EFA11531AA0AA7F57'

PYTHON_VERSION = '3.12.10'
EMBED_URL = f'https://www.python.org/ftp/python/{PYTHON_VERSION}/python-{PYTHON_VERSION}-embed-amd64.zip'
PYTHON_KEY_URL = ('https://keybase.io/stevedower/pgp_keys.asc'
                  '?fingerprint=7ed10b6531d7c8e1bc296021fc624643487034e5')
PYTHON_FINGERPRINT = '7ED10B6531D7C8E1BC296021FC624643487034E5'
WHEELS = [('pillow', None), ('iced-x86', '1.21.0')]
WHEEL_TAGS = ('-cp312-cp312-win_amd64.whl', '-cp38-abi3-win_amd64.whl')

PACKAGES = '''crt-git headers-git winpthreads libc++ libunwind compiler-rt
vulkan-headers vulkan-loader vulkan-memory-allocator glslang
sdl3 fmt boost robin-map xxhash ffmpeg zydis spirv-tools spirv-headers spirv-cross'''.split()

CHUNK = 1 << 20
MAX_DOWNLOAD = 512 * 1024 * 1024
TIMEOUT = 60
WORK_MARKER = '.sanctuary-candidate-work'
WORK_MARKER_TEXT = 'exmbo-refresh-candidate-work-v1'


class CandidateError(SystemExit):
    pass


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as source:
        for chunk in iter(lambda: source.read(CHUNK), b''):
            digest.update(chunk)
    return digest.hexdigest()


def download(url, target, expected_hosts, limit=MAX_DOWNLOAD):
    parsed = urllib.parse.urlparse(url)
    if parsed.scheme != 'https' or parsed.hostname not in expected_hosts:
        raise CandidateError(f'refusing {url}: HTTPS to one of {sorted(expected_hosts)}')
    request = urllib.request.Request(url, headers={'User-Agent': 'exmbo-refresh'})
    target = Path(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    digest = hashlib.sha256()
    total = 0
    with urllib.request.urlopen(request, timeout=TIMEOUT) as response, open(target, 'wb') as out:
        while True:
            chunk = response.read(CHUNK)
            if not chunk:
                break
            total += len(chunk)
            if total > limit:
                raise CandidateError(f'{url}: larger than the allowed size')
            digest.update(chunk)
            out.write(chunk)
    return target, digest.hexdigest()


def gpg_verify(gnupg, signature, data, fingerprint):
    env = dict(os.environ, GNUPGHOME=str(gnupg))
    result = subprocess.run(
        ['gpg', '--batch', '--no-tty', '--status-fd', '1', '--verify',
         str(signature), str(data)],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env)
    valid = None
    for line in result.stdout.decode(errors='replace').splitlines():
        fields = line.split()
        if len(fields) >= 5 and fields[1] == 'VALIDSIG':
            valid = fields[2].upper()
            break
    if result.returncode != 0 or valid != fingerprint.upper():
        raise CandidateError(
            f'signature check failed for {data}: '
            f'gpg exit {result.returncode}, signer {valid or "none"}'
            + (f' (wanted {fingerprint})' if valid else ''))
    return valid


def read_db_packages(db):
    pkgs, provides = msys2_fetch.read_db(db)
    order = msys2_fetch.resolve(
        pkgs, provides,
        [msys2_fetch.PREFIX + name if not name.startswith(msys2_fetch.PREFIX) else name
         for name in PACKAGES])
    return pkgs, order


def prepare_work(work, out, root=None):
    """Return a work directory that is safe to rmtree, or raise CandidateError.

    `--work` is only accepted when it is a real directory (no symlink) under
    `<repo>/.agent-work`, is not `/`, `$HOME`, the repository or `.agent-work`
    itself, does not contain `--out`, and carries the marker this tool writes.
    A directory without the marker is never deleted. Without `--work` a fresh
    mkdtemp beside the candidate is used, which is marked as well."""
    root = Path(root) if root is not None else REPO
    out = Path(out).resolve()
    agent_work = (root / '.agent-work').resolve()
    if work is None:
        out.parent.mkdir(parents=True, exist_ok=True)
        path = Path(tempfile.mkdtemp(prefix='sanctuary-candidate-work-',
                                     dir=str(out.parent)))
        (path / WORK_MARKER).write_text(WORK_MARKER_TEXT + '\n', encoding='utf-8')
        return path

    path = Path(work).expanduser()
    if path.is_symlink():
        raise CandidateError(f'refusing symlinked --work {path}')
    resolved = path.resolve()
    forbidden = {Path('/'), Path.home().resolve(), Path(root).resolve(), agent_work}
    if resolved in forbidden:
        raise CandidateError(f'refusing --work {path}: protected directory')
    if not resolved.is_relative_to(agent_work):
        raise CandidateError(
            f'refusing --work {path}: it must be inside {agent_work}')
    if out.is_relative_to(resolved):
        raise CandidateError(
            f'refusing --work {path}: the candidate output {out} is inside it')
    # Everything after the checks works on the resolved path: `X/../X` must
    # delete and recreate the same directory, not fail after the delete.
    if resolved.exists():
        if resolved.is_symlink() or not resolved.is_dir():
            raise CandidateError(f'refusing --work {path}: not a regular directory')
        marker = resolved / WORK_MARKER
        if (marker.is_symlink() or not marker.is_file()
                or marker.read_text(encoding='utf-8').strip() != WORK_MARKER_TEXT):
            raise CandidateError(
                f'refusing to delete {path}: it has no {WORK_MARKER} marker from '
                'this tool')
        shutil.rmtree(resolved)
    resolved.mkdir(parents=True)
    (resolved / WORK_MARKER).write_text(WORK_MARKER_TEXT + '\n', encoding='utf-8')
    return resolved


def pypi_wheel(name, version, work):
    url = (f'https://pypi.org/pypi/{name}/{version}/json' if version
           else f'https://pypi.org/pypi/{name}/json')
    request = urllib.request.Request(url, headers={'User-Agent': 'exmbo-refresh'})
    with urllib.request.urlopen(request, timeout=TIMEOUT) as response:
        data = json.loads(response.read())
    for entry in data['urls']:
        filename = entry['filename']
        if filename.endswith(WHEEL_TAGS) and entry['digests']['sha256']:
            target, digest = download(entry['url'], work / filename,
                                      {'files.pythonhosted.org'})
            if digest != entry['digests']['sha256']:
                raise CandidateError(
                    f'{filename}: PyPI JSON digest does not match the downloaded bytes')
            return entry['url'], filename, digest, entry['digests']['sha256'], url
    raise CandidateError(f'no Windows wheel of {name} {version or "(latest)"}')


def extract_keyring(keyring, gnupg):
    gnupg.mkdir(parents=True, exist_ok=True)
    listing = subprocess.run(['bsdtar', '-tf', str(keyring)], check=True,
                             stdout=subprocess.PIPE).stdout.decode()
    keys = [line for line in listing.splitlines()
            if 'keyring' in line and line.endswith('.gpg')]
    if not keys:
        raise CandidateError(f'{keyring}: no keyring .gpg file')
    extract = gnupg.parent / 'keyring-extract'
    shutil.rmtree(extract, ignore_errors=True)
    extract.mkdir()
    subprocess.run(['bsdtar', '-xf', str(keyring), '-C', str(extract)], check=True)
    imported = 0
    for key in keys:
        subprocess.run(['gpg', '--batch', '--no-tty', '--import',
                        str(extract / key)],
                       check=True, env=dict(os.environ, GNUPGHOME=str(gnupg)),
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        imported += 1
    return imported


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    options = {'--out': None, '--work': None, '--keyring': None}
    while argv:
        if argv[0] in options and len(argv) >= 2:
            options[argv[0]] = argv[1]
            del argv[:2]
        else:
            raise CandidateError(f'unknown option {argv[0]}')
    today = time.strftime('%Y-%m-%d')
    out = (Path(options['--out']) if options['--out']
           else REPO / '.agent-work' / 'windows-downloads' / f'candidate-{today}.json')
    if out.resolve() == (Path(__file__).with_name('approved-downloads.json')).resolve():
        raise CandidateError('refusing to write the tracked manifest; candidates are separate')
    work = prepare_work(options['--work'], out)

    gnupg = work / 'gnupg'
    keyring = Path(options['--keyring']) if options['--keyring'] else work / KEYRING_URL.rsplit('/', 1)[-1]
    if not keyring.exists():
        keyring, keyring_digest = download(KEYRING_URL, keyring, {'repo.msys2.org'})
        if keyring_digest != KEYRING_SHA256:
            raise CandidateError('the MSYS2 keyring does not match its pinned SHA-256')
    elif sha256_file(keyring) != KEYRING_SHA256:
        raise CandidateError('the supplied MSYS2 keyring does not match its pinned SHA-256')
    gnupg.mkdir(parents=True, exist_ok=True)
    imported = extract_keyring(keyring, gnupg)
    print(f'keyring: {imported} key file(s) imported')

    db = work / 'clang64.db'
    db, db_digest = download(DB_URL, db, {'repo.msys2.org'})
    _, sig_digest = download(DB_SIG_URL, work / 'clang64.db.sig', {'repo.msys2.org'})
    db_signer = gpg_verify(gnupg, work / 'clang64.db.sig', db, MSYS2_FINGERPRINT)
    print(f'clang64.db verified: {db_digest[:16]}… by {db_signer}')

    pkgs, order = read_db_packages(db)
    verified = []
    for name in order:
        filename = msys2_fetch.package_name(pkgs[name]['FILENAME'][0])
        package = work / 'packages' / filename
        package, digest = download(PKG_URL + filename, package, {'repo.msys2.org'})
        download(PKG_URL + filename + '.sig', package.with_suffix(package.suffix + '.sig'),
                 {'repo.msys2.org'})
        signer = gpg_verify(gnupg, package.with_suffix(package.suffix + '.sig'),
                            package, MSYS2_FINGERPRINT)
        verified.append((filename, digest, signer))
    print(f'packages: {len(verified)} downloaded and signature-verified')

    embed = work / f'python-{PYTHON_VERSION}-embed-amd64.zip'
    embed, embed_digest = download(EMBED_URL, embed, {'www.python.org'})
    download(EMBED_URL + '.asc', work / 'python-embed.zip.asc', {'www.python.org'})
    download(PYTHON_KEY_URL, work / 'python-signing-key.asc', {'keybase.io'})
    subprocess.run(['gpg', '--batch', '--no-tty', '--import', str(work / 'python-signing-key.asc')],
                   check=True, env=dict(os.environ, GNUPGHOME=str(gnupg)),
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    python_signer = gpg_verify(gnupg, work / 'python-embed.zip.asc', embed,
                               PYTHON_FINGERPRINT)
    print(f'python embed verified by {python_signer}')

    wheels = []
    for name, version in WHEELS:
        url, filename, digest, json_digest, json_url = pypi_wheel(name, version, work)
        wheels.append((url, filename, digest, json_digest, json_url, version))
        print(f'{filename} matches the PyPI JSON digest')

    approved = {EMBED_URL: embed_digest}
    provenance = {
        EMBED_URL: {
            'method': 'OpenPGP detached signature over the downloaded file',
            'signature_url': EMBED_URL + '.asc',
            'signer': 'Steve Dower (Python Release Signing)',
            'fingerprint': PYTHON_FINGERPRINT,
            'public_key_url': PYTHON_KEY_URL,
            'downloaded_sha256': embed_digest,
            'verified': True,
        },
    }
    for url, filename, digest, json_digest, json_url, version in wheels:
        approved[url] = digest
        provenance[url] = {
            'method': 'PyPI JSON API digest cross-checked against the downloaded bytes',
            'json_url': json_url,
            'filename': filename,
            'version': version,
            'json_sha256': json_digest,
            'downloaded_sha256': digest,
            'verified': True,
        }
    approved['clang64.db'] = db_digest
    provenance['clang64.db'] = {
        'method': 'MSYS2 OpenPGP detached .sig',
        'signature_url': DB_SIG_URL,
        'signer_fingerprint': db_signer,
        'keyring': KEYRING_URL.rsplit('/', 1)[-1],
        'keyring_sha256': KEYRING_SHA256,
        'verified': True,
    }
    for filename, digest, signer in verified:
        url = PKG_URL + filename
        approved[filename] = digest
        provenance[filename] = {
            'method': 'MSYS2 OpenPGP detached .sig',
            'url': url,
            'signature_url': url + '.sig',
            'signer_fingerprint': signer,
            'keyring': KEYRING_URL.rsplit('/', 1)[-1],
            'keyring_sha256': KEYRING_SHA256,
            'verified': True,
        }

    candidate = {
        'schema': 1,
        '_comment': (
            'CANDIDATE ONLY. Generated from live upstream feeds with signature/digest '
            'verification. Do not copy into packaging/windows/approved-downloads.json until '
            'the security reviewer and the owner approve every entry and its provenance.'),
        'generated_from': {
            'python_embed': EMBED_URL,
            'msys2_database': DB_URL,
            'msys2_keyring': KEYRING_URL,
            'msys2_keyring_sha256': KEYRING_SHA256,
            'msys2_keyring_fingerprint': MSYS2_FINGERPRINT,
            'python_embed_signer_fingerprint': PYTHON_FINGERPRINT,
        },
        'approved': dict(sorted(approved.items())),
        'provenance': dict(sorted(provenance.items())),
    }
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(candidate, indent=2) + '\n', encoding='utf-8')
    print(f'candidate: {out} ({len(approved)} entries)')
    print('NOT APPROVED: the security reviewer and the owner must approve it first.')


if __name__ == '__main__':
    main()
