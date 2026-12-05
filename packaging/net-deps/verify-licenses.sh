#!/usr/bin/env bash
# Re-verifies the tracked licence texts against the upstream archives named in manifest.json.
# Run inside the Linux dependency container (or any host with sha256sum + tar + python3).
set -euo pipefail
repo=$(cd -- "$(dirname -- "$0")/../.." && pwd)
cache=${NETDEPS_CACHE:-$repo/.agent-work/net-deps/cache}
tmp=${NETDEPS_LICENSE_WORK:-$repo/.agent-work/net-deps/license-check}
case "$tmp" in "$repo"/*) ;; *) echo "license work must be under $repo" >&2; exit 1 ;; esac
rm -rf "$tmp"; mkdir -p "$tmp"

check() {
    local archive=$1 member=$2 tracked=$3
    tar -xOf "$cache/$archive" "$member" | cmp -s - "$repo/packaging/net-deps/licenses/$tracked" || {
        echo "licence mismatch: $member" >&2
        exit 1
    }
}
check protobuf-36.2.tar.gz protobuf-36.2/LICENSE protobuf-LICENSE
check openssl-4.1.1.tar.gz openssl-4.1.1/LICENSE.txt openssl-LICENSE.txt
check zlib-1.4.tar.gz zlib-1.4/LICENSE zlib-LICENSE
check abseil-20260817.0.tar.gz abseil-cpp-20260817.0/LICENSE abseil-LICENSE
check miniupnpc-2.3.5.tar.gz miniupnpc-2.3.5/LICENSE miniupnpc-LICENSE
check json-3.12.0.tar.xz json/LICENSE.MIT nlohmann-json-LICENSE.MIT
# Perl is not compiled into the artifacts, but the vendored build-tool modules carry Perl's
# licence, so the full upstream texts are tracked and checked against the pinned source tarball.
check perl-5.44.0.tar.gz perl-5.44.0/Artistic perl-Artistic.txt
check perl-5.44.0.tar.gz perl-5.44.0/Copying perl-Copying-GPL-1.0.txt

# Time::Piece (XS, from the Fedora RPM) carries the Powerdog BSD-2-Clause notice embedded in
# cpan/Time-Piece/Piece.xs. Compare the normalised comment block with the tracked text.
python3 - "$cache/perl-5.44.0.tar.gz" \
    "$repo/packaging/net-deps/licenses/perl-Time-Piece-BSD-2-Clause.txt" <<'PY'
import sys
import tarfile

with tarfile.open(sys.argv[1], "r:gz") as tar:
    src = tar.extractfile("perl-5.44.0/cpan/Time-Piece/Piece.xs").read().decode()
tracked = open(sys.argv[2], encoding="utf-8").read()
start = src.index(" * Copyright (c) 1994 Powerdog Industries.")
end = src.index(" * EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.")
end += len(" * EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.")
lines = []
for line in src[start:end].splitlines():
    line = line.lstrip()
    if line.startswith("*"):
        line = line[1:]
        if line.startswith(" "):
            line = line[1:]
    lines.append(line)
if "\n".join(lines).rstrip() + "\n" != tracked:
    print("licence mismatch: Time::Piece BSD notice", file=sys.stderr)
    sys.exit(1)
PY

python3 - "$cache/fmt-12.2.1.zip" "$repo/packaging/net-deps/licenses/fmt-LICENSE" "$tmp" <<'PY'
import sys, zipfile
z = zipfile.ZipFile(sys.argv[1])
open(sys.argv[3] + "/fmt-LICENSE", "wb").write(z.read("fmt-12.2.1/LICENSE"))
PY
cmp -s "$tmp/fmt-LICENSE" "$repo/packaging/net-deps/licenses/fmt-LICENSE" || {
    echo "licence mismatch: fmt" >&2; exit 1; }
echo "net-deps licenses: PASS"
