#!/usr/bin/env bash
# Builds the pinned network dependency set from packaging/net-deps/manifest.json.
# Runs inside the dependency container; packaging/net-deps/build.sh starts that container.
#
#   build-inner.sh linux|windows
#
# Linux uses the Ubuntu 22.04 toolchain (glibc 2.35 / GCC 11) so static archives cannot raise the
# module's portable floor. Windows cross-builds the same source trees with the MSYS2 CLANG64
# sysroot and the host clang/lld. Nothing is installed outside $NETDEPS_PREFIX.
set -euo pipefail

os=${1:?usage: build-inner.sh linux|windows}
repo=$(cd -- "$(dirname -- "$0")/../.." && pwd)
prefix=${NETDEPS_PREFIX:-$repo/.agent-work/net-deps/$os}
cache=${NETDEPS_CACHE:-$repo/.agent-work/net-deps/cache}
build=${NETDEPS_BUILD:-$repo/.agent-work/net-deps/build/$os}
jobs=${NETDEPS_JOBS:-$(nproc)}

case "$prefix" in "$repo"/*|/opt/netdeps) ;; *) echo "NETDEPS_PREFIX must be under $repo or /opt/netdeps" >&2; exit 1 ;; esac
case "$cache" in "$repo"/*) ;; *) echo "NETDEPS_CACHE must be under $repo" >&2; exit 1 ;; esac
case "$build" in "$repo"/*) ;; *) echo "NETDEPS_BUILD must be under $repo" >&2; exit 1 ;; esac
mkdir -p "$prefix" "$cache" "$build"

# Build paths must not leak into the shipped binaries: map the repository, the build tree and
# the toolchain's HOME to neutral prefixes. The specific build-tree mapping comes last (the last
# matching map wins). HOME restores the map that cross-toolchain.cmake puts in CMAKE_C*_FLAGS_INIT
# but that these explicit CMAKE_C*_FLAGS assignments replace.
home_map=""
if [[ -n ${HOME:-} ]]; then
    home_map="-ffile-prefix-map=$HOME=~ -fdebug-prefix-map=$HOME=~ -fmacro-prefix-map=$HOME=~"
fi
map_flags="$home_map -ffile-prefix-map=$repo=/build -fdebug-prefix-map=$repo=/build -fmacro-prefix-map=$repo=/build"
map_flags+=" -ffile-prefix-map=$build=/nd -fdebug-prefix-map=$build=/nd -fmacro-prefix-map=$build=/nd"
# CMAKE_CXX_FLAGS replaces the toolchain's INIT value, so keep the Windows libc++ choice.
if [[ $os == windows ]]; then
    cxx_map="-stdlib=libc++ -DO_NONBLOCK=0 $map_flags"
else
    cxx_map="$map_flags"
fi
extra_cmake=(-DCMAKE_C_FLAGS="$map_flags" -DCMAKE_CXX_FLAGS="$cxx_map")
if [[ $os == windows ]]; then
    # Append: replacing the array here would drop the prefix maps above.
    extra_cmake+=(-DCMAKE_TOOLCHAIN_FILE="$repo/packaging/net-deps/windows-toolchain.cmake"
                  -DEXMBO_WIN_ROOT="$EXMBO_WIN_ROOT")
fi

verify() {
    local file=$1 hash=$2
    printf '%s  %s\n' "$hash" "$file" | sha256sum -c - >/dev/null || {
        echo "SHA-256 mismatch: $file (want $hash)" >&2
        exit 1
    }
}

fetch() {
    local name=$1 url=$2 hash=$3
    local file=$cache/$name
    if [[ ! -f $file ]]; then
        echo "fetch $name"
        curl -sSfL --proto '=https' --proto-redir '=https' -o "$file.tmp" "$url"
        mv "$file.tmp" "$file"
    fi
    verify "$file" "$hash"
}

fetch_sig() {
    # Signature files are not hash-pinned: the OpenPGP signature is the pin.
    local name=$1 url=$2
    local file=$cache/$name
    if [[ ! -f $file ]]; then
        echo "fetch $name"
        curl -sSfL --proto '=https' --proto-redir '=https' -o "$file.tmp" "$url"
        mv "$file.tmp" "$file"
    fi
}

extract() {
    local name=$1 dest=$2
    rm -rf "$dest"
    mkdir -p "$dest"
    case "$name" in
        *.zip) python3 - "$cache/$name" "$dest" <<'PY'
import sys, zipfile
zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])
PY
            ;;
        *) tar -xf "$cache/$name" -C "$dest" ;;
    esac
}

protobuf_cmake=(
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DBUILD_SHARED_LIBS=OFF
    -Dprotobuf_BUILD_SHARED_LIBS=OFF
    -Dprotobuf_BUILD_TESTS=OFF
    -Dprotobuf_BUILD_LIBPROTOC=ON
    -Dprotobuf_BUILD_LIBPROTOBUF=ON
)
if [[ $os == linux ]]; then
    protobuf_cmake+=(-Dprotobuf_BUILD_PROTOC_BINARIES=ON)
else
    # The Windows build consumes the checked-in generated pair; the host protoc comes from the
    # Linux prefix (same 36.2 source tree). Do not build libprotoc/protoc for Windows.
    protobuf_cmake+=(-Dprotobuf_BUILD_PROTOC_BINARIES=OFF -Dprotobuf_BUILD_LIBPROTOC=OFF)
fi
absl_cmake=(
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DBUILD_SHARED_LIBS=OFF
    -DABSL_PROPAGATE_CXX_STD=ON
    -DBUILD_TESTING=OFF
)
upnp_cmake=(
    -DCMAKE_BUILD_TYPE=Release
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DBUILD_SHARED_LIBS=OFF
    -DUPNPC_BUILD_SHARED=OFF
    -DUPNPC_BUILD_STATIC=ON
    -DUPNPC_BUILD_TESTS=OFF
    -DUPNPC_BUILD_SAMPLE=OFF
)

# Shared source identity. The manifest is authoritative; these are the same pins.
PROTOBUF=(protobuf-36.2.tar.gz https://github.com/protocolbuffers/protobuf/releases/download/v36.2/protobuf-36.2.tar.gz 3d9642a662d10e68ebae5e53f14dcce5105684212d5078f8e0d47d1ab3ae6b64)
ABSL=(abseil-20260817.0.tar.gz https://github.com/abseil/abseil-cpp/archive/refs/tags/20260817.0.tar.gz f7e05179df39c45434cad433f5783840bb3788ef322976f9138bc6b72b3a107d)
OPENSSL=(openssl-4.1.1.tar.gz https://github.com/openssl/openssl/releases/download/openssl-4.1.1/openssl-4.1.1.tar.gz cb6a1080edd2f71fd0cf785d57df479fe67998aa166151f407cb50e50db8fc62)
ZLIB=(zlib-1.4.tar.gz https://zlib.net/zlib-1.4.tar.gz 02dd159783677a749c04adbdd02b55b8a2bcc7e054f51b76b549199a916ad584)
MINIUPNPC=(miniupnpc-2.3.5.tar.gz https://github.com/miniupnp/miniupnp/releases/download/miniupnpc_2_3_5/miniupnpc-2.3.5.tar.gz b9a1e57233216c5f62572de6d628e73e910f50cdb71e9c0eb89b169ce154d256)
JSON=(json-3.12.0.hpp https://github.com/nlohmann/json/releases/download/v3.12.0/json.hpp aaf127c04cb31c406e5b04a63f1ae89369fccde6d8fa7cdda1ed4f32dfc5de63)
FMT=(fmt-12.2.1.zip https://github.com/fmtlib/fmt/releases/download/12.2.1/fmt-12.2.1.zip 870a49acec5bcdab236aeea834ebd7f0b8548a7d8cea33c996b6873a37f2d50c)
# Licence-only source archive: the single header carries no licence text, so the MIT file is
# checked against the release source tarball. Not compiled into any artifact.
JSON_SRC=(json-3.12.0.tar.xz https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz 42f6e95cad6ec532fd372391373363b62a14af6d771056dbfc86160e6dfff7aa)
# Perl source: not compiled here, used as the provenance source for the vendored build-tool
# modules and for the Artistic/Copying/Time::Piece licence verification. Hash-pinned (CPAN
# release tarball; no detached signature is recorded for this build-only input).
PERL_SRC=(perl-5.44.0.tar.gz https://www.cpan.org/src/5.0/perl-5.44.0.tar.gz 3b855066b92491cb40e86affb1ca57d1a388aa43e51b91c7806a32c2f65f96c3)

# OpenPGP signatures fetched next to the archives. The keyring is built from the vendored keys in
# packaging/net-deps/keys/ and each key's fingerprint is asserted before any signature is used.
OPENSSL_SIG=(openssl-4.1.1.tar.gz.asc https://github.com/openssl/openssl/releases/download/openssl-4.1.1/openssl-4.1.1.tar.gz.asc openssl openssl-4.1.1.tar.gz)
ZLIB_SIG=(zlib-1.4.tar.gz.asc https://zlib.net/zlib-1.4.tar.gz.asc zlib zlib-1.4.tar.gz)
MINIUPNPC_SIG=(miniupnpc-2.3.5.tar.gz.sig https://github.com/miniupnp/miniupnp/releases/download/miniupnpc_2_3_5/miniupnpc-2.3.5.tar.gz.sig miniupnpc miniupnpc-2.3.5.tar.gz)
JSON_SIG=(json.hpp.asc https://github.com/nlohmann/json/releases/download/v3.12.0/json.hpp.asc nlohmann json-3.12.0.hpp)
JSON_SRC_SIG=(json.tar.xz.asc https://github.com/nlohmann/json/releases/download/v3.12.0/json.tar.xz.asc nlohmann json-3.12.0.tar.xz)

for spec in PROTOBUF ABSL OPENSSL ZLIB MINIUPNPC JSON FMT JSON_SRC PERL_SRC; do
    eval "set -- \${$spec[@]}"
    fetch "$1" "$2" "$3"
done

# Upstream signature verification (fail closed). protobuf/abseil have no signed release asset and
# fmt's Sigstore attestation needs cosign plus a Fulcio trust root; those are recorded as
# review-time provenance limitations in manifest.json and reported here, not silently skipped.
key_home=$build/gnupg
keyring_dir=$build/keys
export GNUPGHOME=$key_home
mkdir -p "$key_home" "$keyring_dir"
chmod 700 "$key_home"
key_expected() {
    case $1 in
        openssl) echo B146647E45A7B33947AB226B2A2C87D161692D40 ;;
        zlib) echo 5ED46A6721D365587791E2AA783FCD8E58BCAFBA ;;
        miniupnpc) echo 751E9FF6944A3B36A5432216DB511043A31ACAAF ;;
        nlohmann) echo 797167AE41C0A6D9232E48457F3CEA63AE251B69 ;;
    esac
}
for comp in openssl zlib miniupnpc nlohmann; do
    key=$repo/packaging/net-deps/keys/$comp.asc
    [[ -f $key ]] || { echo "missing vendored OpenPGP key: $key" >&2; exit 1; }
    got=$(gpg --batch --show-keys --with-colons "$key" 2>/dev/null | awk -F: '/^fpr:/{print $10; exit}')
    [[ $got == "$(key_expected "$comp")" ]] || {
        echo "OpenPGP key fingerprint mismatch for $comp: $got" >&2
        exit 1
    }
    gpg --batch --dearmor < "$key" > "$keyring_dir/$comp.gpg"
done
verify_sig() {
    local comp=$1 sig=$2 file=$3
    fetch_sig "$sig" "$4"
    gpgv --keyring "$keyring_dir/$comp.gpg" "$cache/$sig" "$cache/$file" >/dev/null 2>&1 || {
        echo "OpenPGP signature verification failed: $file" >&2
        exit 1
    }
    echo "signature ok: $file ($comp)"
}
verify_sig openssl "${OPENSSL_SIG[0]}" "${OPENSSL_SIG[3]}" "${OPENSSL_SIG[1]}"
verify_sig zlib "${ZLIB_SIG[0]}" "${ZLIB_SIG[3]}" "${ZLIB_SIG[1]}"
verify_sig miniupnpc "${MINIUPNPC_SIG[0]}" "${MINIUPNPC_SIG[3]}" "${MINIUPNPC_SIG[1]}"
verify_sig nlohmann "${JSON_SIG[0]}" "${JSON_SIG[3]}" "${JSON_SIG[1]}"
verify_sig nlohmann "${JSON_SRC_SIG[0]}" "${JSON_SRC_SIG[3]}" "${JSON_SRC_SIG[1]}"
echo "signature limitation: protobuf/abseil release tarballs are unsigned (manifest provenance)"
echo "signature limitation: fmt Sigstore attestation is not verified in-build (no cosign/Fulcio)"

# Windows: the sysroot only carries the compiler/runtime headers and libraries.
win_root=${EXMBO_WIN_ROOT:-$repo/.agent-work/net-deps/windows-sysroot/root}
if [[ $os == windows ]]; then
    [[ -f $win_root/clang64/include/windows.h ]] || {
        echo "missing Windows sysroot at $win_root (populate packaging/windows/msys2_fetch.py)" >&2
        exit 1
    }
fi

# Header-only components are identical on both OSes.
mkdir -p "$prefix/include/nlohmann" "$prefix/include/fmt" "$prefix/share/licenses"
cp "$cache/${JSON[0]}" "$prefix/include/nlohmann/json.hpp"
rm -rf "$build/fmt"
extract "${FMT[0]}" "$build/fmt"
cp -a "$build/fmt"/fmt-12.2.1/include/fmt/. "$prefix/include/fmt/"

# abseil
rm -rf "$build/abseil-src" "$build/abseil"
extract "${ABSL[0]}" "$build/abseil-src"
absl_src=$(find "$build/abseil-src" -maxdepth 1 -mindepth 1 -type d | head -1)
cmake -S "$absl_src" -B "$build/abseil" -G Ninja \
    "${absl_cmake[@]}" -DCMAKE_INSTALL_PREFIX="$prefix" \
    "${extra_cmake[@]}"
cmake --build "$build/abseil" --target install --parallel "$jobs"

# protobuf: lite for shipping, full for the host golden tool, host protoc from the same tree
rm -rf "$build/protobuf-src" "$build/protobuf"
extract "${PROTOBUF[0]}" "$build/protobuf-src"
proto_src=$(find "$build/protobuf-src" -maxdepth 1 -mindepth 1 -type d | head -1)
cmake -S "$proto_src" -B "$build/protobuf" -G Ninja \
    "${protobuf_cmake[@]}" \
    -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_PREFIX_PATH="$prefix" \
    -Dabsl_DIR="$prefix/lib/cmake/absl" \
    "${extra_cmake[@]}"
cmake --build "$build/protobuf" --parallel "$jobs"
cmake --install "$build/protobuf"

# OpenSSL
rm -rf "$build/openssl-src" "$build/openssl"
extract "${OPENSSL[0]}" "$build/openssl-src"
openssl_src=$(find "$build/openssl-src" -maxdepth 1 -mindepth 1 -type d | head -1)
# Configure with a neutral install prefix so OPENSSLDIR/MODULESDIR do not embed the
# builder's prefix; install there, then copy into the real prefix.
ssl_install=/sanctuary-ssl
rm -rf "$ssl_install"
(
    cd "$openssl_src"
    # Use a wrapper so OpenSSL's recorded "compiler:" string names a neutral path, never the
    # scratch build tree. The wrapper still injects the prefix maps for the actual compile.
    mkdir -p /nd
    if [[ $os == linux ]]; then
        ssl_cc=/nd/cc
        ssl_cxx=/nd/cxx
        printf '#!/bin/sh\nexec cc %s "$@"\n' "$map_flags" > "$ssl_cc"
        printf '#!/bin/sh\nexec c++ %s "$@"\n' "$map_flags" > "$ssl_cxx"
    else
        sysroot=${EXMBO_WIN_ROOT:?}/clang64
        triple=x86_64-w64-windows-gnu
        ssl_cc=/nd/cc
        ssl_cxx=/nd/cxx
        printf '#!/bin/sh\nexec clang --target=%s --sysroot=%s -fuse-ld=lld -rtlib=compiler-rt -unwindlib=libunwind %s "$@"\n' \
            "$triple" "$sysroot" "$map_flags" > "$ssl_cc"
        printf '#!/bin/sh\nexec clang++ --target=%s --sysroot=%s -stdlib=libc++ -fuse-ld=lld -rtlib=compiler-rt -unwindlib=libunwind %s "$@"\n' \
            "$triple" "$sysroot" "$map_flags" > "$ssl_cxx"
    fi
    chmod +x "$ssl_cc" "$ssl_cxx"
    if [[ $os == linux ]]; then
        ./Configure linux-x86_64 --prefix="$ssl_install" --libdir=lib \
            --openssldir=/etc/ssl \
            no-shared no-module no-dso no-autoload-config \
            no-tests no-apps no-docs no-ssl3 no-comp
        make -j"$jobs" CC="$ssl_cc" CXX="$ssl_cxx"
    else
        ./Configure mingw64 --prefix="$ssl_install" --libdir=lib \
            --openssldir=/etc/ssl \
            no-shared no-module no-dso no-autoload-config \
            no-tests no-apps no-docs no-ssl3 no-comp
        make -j"$jobs" CC="$ssl_cc" CXX="$ssl_cxx" AR=llvm-ar RANLIB=llvm-ranlib \
            RC="llvm-windres -I$sysroot/include"
    fi
    make install_sw
)
cp -a "$ssl_install"/. "$prefix"/
rm -rf "$ssl_install"
# Fail closed if the no-autoload-config/no-dso policy silently disappeared from this build.
for macro in OPENSSL_NO_AUTOLOAD_CONFIG OPENSSL_NO_DSO; do
    # Match the positive definition only: a future header may spell an absent feature as
    # "/* #undef OPENSSL_NO_DSO */", which a plain substring grep would wrongly accept.
    grep -RqsE "^#[[:space:]]*define[[:space:]]+${macro}([[:space:]]|$)" \
        "$prefix/include/openssl" || {
        echo "OpenSSL build is missing $macro (config autoload/DSO must be disabled)" >&2
        exit 1
    }
done

# zlib
rm -rf "$build/zlib-src" "$build/zlib"
extract "${ZLIB[0]}" "$build/zlib-src"
zlib_src=$(find "$build/zlib-src" -maxdepth 1 -mindepth 1 -type d | head -1)
cmake -S "$zlib_src" -B "$build/zlib" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DZLIB_BUILD_SHARED=OFF -DZLIB_BUILD_STATIC=ON -DZLIB_BUILD_TESTING=OFF \
    -DCMAKE_INSTALL_PREFIX="$prefix" "${extra_cmake[@]}"
cmake --build "$build/zlib" --target install --parallel "$jobs"
# zlib 1.4 names the Windows static archive libzs.a (a debug/postfix convention). The CMake
# FindZLIB module and the port expect libz.a; keep one static archive under that name.
if [[ $os == windows && -f $prefix/lib/libzs.a && ! -f $prefix/lib/libz.a ]]; then
    cp "$prefix/lib/libzs.a" "$prefix/lib/libz.a"
fi

# miniupnpc
rm -rf "$build/miniupnpc-src" "$build/miniupnpc"
extract "${MINIUPNPC[0]}" "$build/miniupnpc-src"
upnp_src=$(dirname "$(find "$build/miniupnpc-src" -maxdepth 2 -name CMakeLists.txt | head -1)")
cmake -S "$upnp_src" -B "$build/miniupnpc" -G Ninja \
    "${upnp_cmake[@]}" -DCMAKE_INSTALL_PREFIX="$prefix" "${extra_cmake[@]}"
cmake --build "$build/miniupnpc" --target install --parallel "$jobs"

# Licences ship with the package/SBOM. The tracked texts are byte-verified with the upstream
# archives by packaging/net-deps/verify-licenses.sh.
cp "$repo"/packaging/net-deps/licenses/* "$prefix/share/licenses/"
cp "$repo/packaging/net-deps/wepoll/LICENSE" "$prefix/share/licenses/wepoll-LICENSE"

# Build-info assertions: a static library must not drift silently.
if [[ $os == linux ]]; then
    "$prefix/bin/protoc" --version | grep -q '36\.2' || {
        echo "protoc is not 36.2" >&2
        exit 1
    }
fi

# no-apps: there is no openssl binary. Both targets must carry the pinned version: the header the
# module compiles against and OPENSSL_VERSION_TEXT inside the static libcrypto.a.
grep -q 'OpenSSL 4\.1\.1' "$prefix/include/openssl/opensslv.h" || {
    echo "static OpenSSL headers are not 4.1.1" >&2
    exit 1
}
grep -aq 'OpenSSL 4\.1\.1 ' "$prefix/lib/libcrypto.a" || {
    echo "static libcrypto.a does not carry the pinned OpenSSL 4.1.1 version text" >&2
    exit 1
}

# Every archive the module is allowed to link is present and static.
for lib in libprotobuf-lite.a libprotobuf.a libssl.a libcrypto.a libz.a libminiupnpc.a; do
    [[ -f $prefix/lib/$lib ]] || { echo "missing static archive $prefix/lib/$lib" >&2; exit 1; }
done

echo "net-deps: PASS ($os -> $prefix)"
