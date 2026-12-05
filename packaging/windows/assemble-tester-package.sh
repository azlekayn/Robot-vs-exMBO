#!/usr/bin/env bash
# Assembles the external-tester ZIP from package.sh's staging tree. package.sh builds the game
# payload; this script adds the tester scripts/docs, the full licence bundle, the written source
# offer and BUILD-INFO, runs the package gate again, and writes SHA256SUMS + the ZIP.
#
#   bash packaging/windows/package.sh
#   bash packaging/windows/assemble-tester-package.sh
#
# Environment: STAGE (default out/stage/Robot-vs-exMBO-windows), OUT (default dist/tester),
# BUILD_LABEL (default rc5), BUILD_VARIANT (default release; private/public are internal),
# EXMBO_WINDOWS_MIRROR (default .agent-work/windows-mirror).
set -euo pipefail
repo=$(cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$repo"
stage=${STAGE:-out/stage/Robot-vs-exMBO-windows}
out=${OUT:-dist/tester}
label=${BUILD_LABEL:-rc5}
variant=${BUILD_VARIANT:-release}
mirror=${EXMBO_WINDOWS_MIRROR:-$repo/.agent-work/windows-mirror}
commit=${BUILD_COMMIT:-}
if [[ -z $commit ]]; then
    commit=$(git -C "$repo" rev-parse HEAD 2>/dev/null) || {
        echo "BUILD_COMMIT is unknown and git rev-parse failed; refusing to write a source offer" >&2
        exit 1
    }
fi
[[ $commit =~ ^[0-9a-f]{40}(-dirty)?$ ]] || {
    echo "BUILD_COMMIT must be a 40-hex commit (optionally -dirty), got '$commit'" >&2
    exit 1
}
dirty=${BUILD_DIRTY:-}
if [[ -z $dirty ]]; then
    if git -C "$repo" status --porcelain --untracked-files=no >/dev/null 2>&1; then
        if [[ -n $(git -C "$repo" status --porcelain --untracked-files=no) ]]; then
            dirty=1
        else
            dirty=0
        fi
    else
        echo "cannot determine whether the build tree is dirty; set BUILD_DIRTY=0 or 1" >&2
        exit 1
    fi
fi
if [[ $dirty == 1 && $commit != *-dirty ]]; then
    commit="$commit-dirty"
fi
name=Robot-vs-exMBO-windows
[[ -d $stage ]] || { echo "missing staging tree: $stage" >&2; exit 1; }
[[ -d $mirror ]] || { echo "missing approved mirror: $mirror" >&2; exit 1; }

rm -rf "$out/$name" "$out/$name-$label.zip" "$out/$name-$label.zip.sha256"
mkdir -p "$out"
cp -a "$stage" "$out/$name"
rc=$out/$name

# Tester-only entry points.
cp packaging/windows/firewall.ps1 packaging/windows/smoke-test.ps1 "$rc/"
mkdir -p "$rc/docs"
cp docs/online.md docs/shadnet.md docs/parallel_gpu.md docs/motion_vectors.md \
    docs/net-diagnostics.md docs/windows-online.md "$rc/docs/"
if [[ $variant != release ]]; then
    # Internal notes that name Wine/Proton stay out of the public ZIP; a release ships fewer
    # docs rather than a version with those mentions stripped.
    cp docs/upscaler.md docs/online-server.md docs/network-module.md docs/windows-server.md \
        "$rc/docs/"
else
    # package.sh's staging tree already copied them; a release removes them here.
    rm -f "$rc/docs/upscaler.md" "$rc/docs/online-server.md" \
        "$rc/docs/network-module.md" "$rc/docs/windows-server.md"
fi
case $variant in
    private) variant_notice='PRIVATE TEST BUILD - do not share until the user publishes the
public source repository. For the owner'"'"'s private cabinets.' ;;
    public) variant_notice='PUBLIC GATE-CHECK BUILD - do not distribute. This copy exists for
the release gate only.' ;;
    release) variant_notice='' ;;
    *) echo "BUILD_VARIANT must be private, public or release, got '$variant'" >&2; exit 1 ;;
esac
if [[ $variant == release ]]; then
    # The public package gets the native-only checklist; the repo keeps the full doc (including
    # the Proton/Wine notes) under docs/.
    cp packaging/windows/TESTER-CHECKLIST-public.md "$rc/TESTER-CHECKLIST.md"
    cp packaging/windows/TESTER-CHECKLIST-public.md "$rc/docs/windows-online.md"
    # An internal status/dev log is not player documentation.
    rm -f "$rc/PORT-STATUS.md"
else
    cp docs/windows-online.md "$rc/TESTER-CHECKLIST.md"
    cmp docs/windows-online.md "$rc/docs/windows-online.md"
fi
if [[ $variant != release ]]; then
    # The README is the public text; a private/gate package gets its notice prepended.
    python3 - "$rc/README-Windows.txt" "$variant_notice" <<'PY'
import sys
from pathlib import Path
path = Path(sys.argv[1])
notice = sys.argv[2].strip()
if not notice:
    raise SystemExit(f"{path}: an empty notice is only valid for the release variant")
path.write_text(notice + "\n\n" + path.read_text())
PY
fi
if [[ $variant == release ]]; then
cat > "$rc/README-FIRST.txt" <<EOF
Robot vs exMBO for Windows - $label (LAN + 16-character room codes)

This is a portable release: extract it to a normal folder and run
exMBO-Launcher.exe. Verify the SHA-256 from the release page or SHA256SUMS; the
hash catches a corrupted or mixed download, not a local change to the folder.
Read TESTER-CHECKLIST.md before testing online play.

No game-derived assets are included: trophy data is generated at runtime from
the user's own dump. The package is GPL-2.0-or-later; the bundled FFmpeg DLLs are
GPL-3.0-or-later. Both licence texts and a written offer for the corresponding
source are included.

Windows may show SmartScreen ("More info -> Run anyway"); the build is not
code-signed. Allow Private networks only when the firewall asks.

Cleanup: run .\firewall.ps1 -Action Remove as Administrator, delete the
extracted folder, then confirm .\firewall.ps1 -Action Status reports no rules.
Nothing is installed elsewhere.

Logs: Advanced -> Troubleshooting -> Collect logs writes one redacted ZIP. Review
it before sharing it; never add a room code, password or bearer token.
EOF
else
cat > "$rc/README-FIRST.txt" <<EOF
Robot vs exMBO for Windows - $label online test build (LAN + 16-character room codes)

This is a portable test build. The SHA-256 in the message you received identifies
this ZIP for corruption/mixing checks; it does not make the extracted folder
tamper-proof (you can write to it). Read TESTER-CHECKLIST.md before running an
online test.

$variant_notice

No game-derived assets are included: trophy data is generated at runtime from
the user's own dump. The package is GPL-2.0-or-later; the bundled FFmpeg DLLs are
GPL-3.0-or-later. Both licence texts and a written offer for the corresponding
source are included.

Cleanup: run .\firewall.ps1 -Action Remove as Administrator, delete the
extracted folder, then confirm .\firewall.ps1 -Action Status reports no rules.
Nothing is installed elsewhere.

Reports: review the client/server log before sharing it. It can contain your
NPID, token length and network addresses; redact those, and never send a room
code, password or bearer token.
EOF
fi

# Licence bundle: pinned net-deps, the added GPL/LGPL/python texts, and the
# MSYS2 texts extracted from the approved mirror packages.
mkdir -p "$rc/LICENSES/net-deps"
cp packaging/net-deps/licenses/* "$rc/LICENSES/net-deps/"
cp -a packaging/windows/licenses/. "$rc/LICENSES/"
cp packaging/windows/licenses/GPL-3.0.txt "$rc/COPYING.GPLv3"
cp packaging/certs/README.md "$rc/LICENSES/ca-bundle-README.md"
sed "s/@BUILD_COMMIT@/$commit/g" packaging/windows/SOURCE-OFFER.txt > "$rc/SOURCE-OFFER.txt"
cp packaging/windows/source-manifest.json "$rc/"

python3 - "$rc" "$mirror" "$commit" "$label" <<'PY'
import datetime
import hashlib
import json
import shutil
import subprocess
import sys
from pathlib import Path

rc = Path(sys.argv[1])
mirror = Path(sys.argv[2])
commit = sys.argv[3]
label = sys.argv[4]
bindir = rc / 'bin'


def imports(path):
    out = subprocess.check_output(['llvm-objdump', '-p', str(path)], text=True)
    return sorted({line.split()[-1] for line in out.splitlines() if 'DLL Name:' in line})


staged = {p.name.lower(): p for p in bindir.rglob('*') if p.is_file() and p.suffix.lower() == '.dll'}
archives = sorted((mirror / 'files').glob('*.pkg.tar.zst'))
index = {}
for archive in archives:
    names = subprocess.check_output(['bsdtar', '-tf', str(archive)], text=True,
                                    errors='replace').splitlines()
    for member in names:
        base = member.rsplit('/', 1)[-1].lower()
        if base in staged and '/bin/' in member:
            index.setdefault(base, []).append((archive, member))

provenance = {}
for name, path in sorted(staged.items()):
    if name == 'exmbonet.dll':
        continue  # our own module: covered by the pin/exports checks
    digest = hashlib.sha256(path.read_bytes()).hexdigest()
    for archive, member in index.get(name, []):
        data = subprocess.check_output(['bsdtar', '-xOf', str(archive), member])
        if hashlib.sha256(data).hexdigest() == digest:
            provenance[path.name] = archive.name
            break
    else:
        raise SystemExit(f'{path.name}: no approved-package match')

# Extract each provider package's licence material once. Relative paths are kept,
# so two packages that ship the same licence text share one file.
licroot = rc / 'LICENSES' / 'msys2'
extract = rc.parent / '.licence-work'
shutil.rmtree(extract, ignore_errors=True)
extract.mkdir()
providers = sorted(set(provenance.values()))
for archive in providers:
    stem = archive.replace('.pkg.tar.zst', '')
    listing = subprocess.check_output(['bsdtar', '-tf', str(mirror / 'files' / archive)],
                                      text=True, errors='replace').splitlines()
    if not any('/share/licenses/' in item for item in listing):
        continue
    subprocess.run(['bsdtar', '-xf', str(mirror / 'files' / archive), '-C', str(extract),
                    '--include', 'clang64/share/licenses/*'], check=True)
    source = extract / 'clang64' / 'share' / 'licenses'
    if source.is_dir():
        for path in source.rglob('*'):
            if not path.is_file():
                continue
            target = licroot / path.relative_to(source)
            if not target.exists():
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(path, target)
    shutil.rmtree(extract)
    extract.mkdir()
shutil.rmtree(extract)

media = {
    'ffmpeg-9.1-2': ('GPL-3.0-or-later', 'LICENSES/ffmpeg/COPYING.GPLv3'),
    'libx264-0.165.r3222.b35605a-3': ('GPL-2.0-or-later', 'LICENSES/x264/COPYING'),
    'x265-4.3-1': ('GPL-2.0-or-later', 'LICENSES/x265/COPYING'),
    'xvidcore-1.3.7-5': ('GPL-2.0-or-later', 'LICENSES/xvidcore/LICENSE'),
    'rtmpdump-2.6-2': ('GPL-2.0-or-later', 'LICENSES/rtmpdump/COPYING'),
    'lame-4.0-1': ('LGPL-2.0', 'LICENSES/lame/COPYING'),
    'gmp-6.3.0-2': ('LGPL-3.0-or-later / GPL-2.0-or-later', 'LICENSES/gmp/COPYING'),
    'gnutls-3.8.14-1': ('LGPL-2.1-or-later', 'LICENSES/gnutls/COPYING'),
    'nettle-4.0-1': ('LGPL-3.0-or-later / GPL-2.0-or-later', 'LICENSES/nettle/COPYINGv2'),
    'libidn2-2.3.8-5': ('LGPL-3.0-or-later / GPL-2.0-or-later', 'LICENSES/libidn2/COPYING'),
    'libssh-0.12.2-2': ('LGPL-2.1-or-later', 'LICENSES/libssh/COPYING'),
    'libtheora-1.2.0-2': ('BSD-3-Clause', 'LICENSES/libtheora/COPYING'),
    'libvorbis-1.3.7-3': ('BSD-3-Clause', 'LICENSES/libvorbis/COPYING'),
    'libvpx-1.17.0-1': ('BSD-3-Clause', 'LICENSES/libvpx/LICENSE'),
    'opencore-amr-0.1.6-1': ('Apache-2.0', 'LICENSES/opencore-amr/LICENSE'),
    'p11-kit-0.26.6-1': ('BSD-3-Clause', 'LICENSES/p11-kit/COPYING'),
}
def package_stem(archive):
    stem = archive.replace('.pkg.tar.zst', '')
    return stem.removeprefix('mingw-w64-clang-x86_64-').rsplit('-any', 1)[0]

lines = [
    f'Robot vs exMBO for Windows - third-party components ({label})',
    '==========================================================',
    '',
    'Robot vs exMBO: GPL-2.0-or-later (LICENSE). The launcher is the same licence; its',
    'Alegreya/Cinzel/JetBrains Mono fonts are OFL (launcher/OFL-*.txt).',
    'The bundled FFmpeg libraries are GPL-3.0-or-later, so this combined distribution is',
    'GPL-3.0-or-later. The GPLv3 text is COPYING.GPLv3; every component text is under LICENSES/.',
    'The complete corresponding source is offered in SOURCE-OFFER.txt (three years).',
    '',
    'Python 3.12.10 embeddable: PSF-2.0 (LICENSES/python-3.12.10-LICENSE.txt).',
    'Pillow 13.0.0: MIT-CMU; iced-x86 1.21.0: MIT (inside python/Lib/site-packages).',
    'Python OpenSSL 3.0.16: Apache-2.0 (LICENSES/python-openssl/LICENSE.txt).',
    '',
    'Media and network components (see the named licence files):',
]
for archive in providers:
    stem = package_stem(archive)
    for key, (licence, path) in media.items():
        if stem == key or key in stem:
            dlls = sorted(d for d, a in provenance.items() if a == archive)
            lines.append(f'  {key}: {licence} - {path}')
            lines.append(f'    DLLs: {", ".join(dlls)}')
            break
lines += [
    '',
    'curl CA bundle (MPL-2.0): bin/gpu/ssl/cert.pem is the verbatim curl extract of the Mozilla',
    '  root store (https://curl.se/ca/cacert.pem, mk-ca-bundle.pl 1.35, 113 certificates).',
    '  The file header states MPL-2.0 (https://mozilla.org/MPL/2.0/); full text in',
    '  LICENSES/MPL-2.0.txt. Provenance: LICENSES/ca-bundle-README.md.',
    '',
    'All other bundled MSYS2 DLLs come from approved mirror packages; their licence texts are',
    'under LICENSES/msys2/<package>/. SOURCE-OFFER.txt lists the GPL/LGPL source packages and',
    'hashes; the remaining packages follow the same repo.msys2.org sources URL pattern and are',
    'available on the same written-offer terms on request.',
    '',
    "Launcher artwork is the owner's original artwork (user-confirmed 2026-12-03, icon 2026-12-04):",
    '  launcher/robot-vs-exmbo.png, launcher/robot-vs-exmbo-port.png (the same icon as the port',
    '  marker), launcher/robot-vs-exmbo.ico, launcher-rust/assets/background.png and',
    '  launcher-rust/assets/robot-vs-exmbo-logo.png (embedded in exMBO-Launcher.exe).',
    '  All are ours; these files are allowed in releases.',
    'assets/glyphs/mbon_xbox.spg is clean-room generated by tools/brand/make_mbon_glyphs.py',
    '(ours; reproducible hash in the build notes), not a copied game asset.',
    'data/maxiboost_env.json is from MaxiboostPort (GPL-2.0):',
    '  https://github.com/johnnygentoo/MaxiboostPort',
    'Trophy data is generated at runtime from the user\'s own dump; no trophy JSON ships.',
]
(rc / 'THIRD-PARTY-NOTICES.txt').write_text('\n'.join(lines) + '\n')

# Build information for reproducibility/audit.
build = [
    f'Robot vs exMBO for Windows - build information ({label})',
    '===================================================',
    '',
    f'Source commit: {commit} (online-lan)',
    f'Build date: {datetime.date.today().isoformat()}',
    ('Working tree: dirty (fix series applied)' if commit.endswith('-dirty') else
     'Working tree: clean'),
    'Toolchain: clang 23.1.6 (MSYS2 CLANG64 sysroot), lld, cmake 4.3.0, ninja 1.13.2,',
    '  Rust 1.99.1 (x86_64-pc-windows-gnu), x86_64-w64-mingw32-gcc 16.2.1.',
    'Approved mirror: clang64.db SHA-256',
    '  94c608eb75716b600c57453cf894b86b0a085581c8a789aa79d363e32bafcbf7',
    'Download manifest: SHA-256',
    '  b8508532e80e7e8d61febbe7368b93edc6a117cd4e1eb2860e1000935aedc561',
    'Pinned net-deps: protobuf 36.2, abseil 20260817.0, OpenSSL 4.1.1, zlib 1.4,',
    '  miniupnpc 2.3.5, fmt 12.2.1, nlohmann/json 3.12.0.',
    'FFmpeg: MSYS2 mingw-w64-clang-x86_64-ffmpeg-9.1-2, GPL-3.0-or-later build',
    '  (--enable-gpl --enable-version3; x264/x265/xvid/rtmp/GnuTLS/OpenSSL enabled).',
    '',
    'Bundled DLLs and their approved packages:',
]
for dll in sorted(provenance):
    build.append(f'  {dll}: {provenance[dll]}')
(rc / 'BUILD-INFO.txt').write_text('\n'.join(build) + '\n')
print(f'provenance: {len(provenance)} DLLs; MSYS2 licence files: '
      f'{sum(1 for _ in licroot.rglob("*") if _.is_file())}')
PY

# The final gate: no shared pinned network DLL, no import outside the allow-list, no dev paths.
python3 -I packaging/windows/check_package.py "$rc"

(cd "$rc" && find . -type f ! -name SHA256SUMS -print0 | LC_ALL=C sort -z |
    xargs -0 sha256sum > SHA256SUMS)
(cd "$rc" && sha256sum -c SHA256SUMS >/dev/null)

python3 - "$out" "$name" "$label" <<'PY'
import sys, zipfile
from pathlib import Path
out, name, label = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
archive = out / f'{name}-{label}.zip'
with zipfile.ZipFile(archive, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for path in sorted((out / name).rglob('*')):
        if path.is_file():
            z.write(path, path.relative_to(out))
print(archive)
PY
(cd "$out" && sha256sum "$name-$label.zip" > "$name-$label.zip.sha256")
echo "assembled $rc ($(du -sh "$rc" | cut -f1))"
echo "ZIP: $out/$name-$label.zip"
(cat "$out/$name-$label.zip.sha256")
