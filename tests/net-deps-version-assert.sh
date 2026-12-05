#!/usr/bin/env bash
# Asserts that a built online module carries the pinned shared-dependency build info.
#
#   tests/net-deps-version-assert.sh out/gpu/libexmbonet.so
#   tests/net-deps-version-assert.sh dist/Robot-vs-exMBO-windows/bin/exmbonet.dll
#
# The module links gpu/bbnet/net_deps_build_info.cpp, which returns libcrypto's
# OPENSSL_VERSION_TEXT and is kept by the linker (--undefined). A module linked against a different
# OpenSSL therefore fails here even if the headers looked right at configure time.
set -euo pipefail
artifact=${1:?usage: net-deps-version-assert.sh <exmbonet module>}
[[ -f $artifact ]] || { echo "module not found: $artifact" >&2; exit 1; }

grep -aq 'OpenSSL 4\.1\.1 ' "$artifact" || {
    echo "module does not carry the pinned OpenSSL 4.1.1 version text: $artifact" >&2
    exit 1
}

prefix=${EXMBO_NET_DEPS_ROOT:-}
if [[ -n $prefix && -x $prefix/bin/protoc ]]; then
    version=$("$prefix/bin/protoc" --version)
    [[ $version == "libprotoc 36.2" ]] || {
        echo "pinned protoc is $version, expected libprotoc 36.2" >&2
        exit 1
    }
fi

echo "net-deps version assert: PASS ($artifact)"
