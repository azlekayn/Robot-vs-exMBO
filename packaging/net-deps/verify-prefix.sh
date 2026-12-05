#!/usr/bin/env bash
# Verifies an already-built dependency prefix (used when a full rebuild is resumed from cache).
set -euo pipefail
prefix=${1:?usage: verify-prefix.sh <prefix> [linux|windows]}
os=${2:-linux}
for lib in libprotobuf-lite.a libprotobuf.a libssl.a libcrypto.a libz.a libminiupnpc.a; do
    [[ -f $prefix/lib/$lib ]] || { echo "missing $prefix/lib/$lib" >&2; exit 1; }
done
for header in include/openssl/ssl.h include/nlohmann/json.hpp include/fmt/format.h \
              include/miniupnpc/miniupnpc.h include/zlib.h; do
    [[ -f $prefix/$header ]] || { echo "missing $prefix/$header" >&2; exit 1; }
done
grep -q 'OpenSSL 4\.1\.1' "$prefix/include/openssl/opensslv.h"
if [[ $os == linux ]]; then
    "$prefix/bin/protoc" --version | grep -q '36\.2'
fi
echo "net-deps prefix: PASS ($os -> $prefix)"
