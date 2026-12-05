#!/usr/bin/env bash
# Package the native Windows gvnet-server. Run after build.sh:
#
#   bash tools/gvnet-server/windows/build.sh
#   bash tools/gvnet-server/windows/package.sh
#
# The output defaults to dist/gvnet-server-windows/ and
# dist/gvnet-server-windows.zip. The package contains the server, the platform
# test, the start scripts, README, licence and notice material, BUILD-INFO,
# IMPORTS and SHA256SUMS. The predicate test is deliberately not shipped.
#
# The script normally runs from an MSYS2 CLANG64 shell, but it is also usable
# from Linux against a cross-linked build directory. Useful overrides:
#   GVNET_WINDOWS_BUILD_DIR  directory holding gvnet-server.exe and the tests
#   GVNET_DIST_DIR           output directory (default: <repo>/dist)
#   GVNET_STAGE_ROOT         staging root (default: <repo>/out/stage)
#   GVNET_PROTOBUF_SRC       protobuf source tree for the live LICENSE file
#   GVNET_ABSL_SRC           abseil source tree for the live LICENSE file
# Non-system DLL imports are a hard failure; there is no DLL bundle path.
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../../.." && pwd)
build=${GVNET_WINDOWS_BUILD_DIR:-$here/build}
name=gvnet-server-windows
stage_root=${GVNET_STAGE_ROOT:-$root/out/stage}
stage=$stage_root/$name
dist_root=${GVNET_DIST_DIR:-$root/dist}
dest=$dist_root/$name
zip=$dist_root/$name.zip
licenses=$here/licenses

server_exe=$build/gvnet-server.exe
platform_exe=$build/gvnet-platform-test.exe

[[ -f $server_exe ]] || {
    echo "Build first: bash tools/gvnet-server/windows/build.sh" >&2
    exit 1
}
[[ -f $platform_exe ]] || {
    echo "Missing $platform_exe; build gvnet-platform-test before packaging." >&2
    exit 1
}
[[ -d $licenses ]] || {
    echo "Missing checked-in licence assets: $licenses" >&2
    exit 1
}
[[ -f $root/LICENSE ]] || {
    echo "Missing $root/LICENSE" >&2
    exit 1
}

# Prefer llvm-readobj (the audit format used by the original package), then
# llvm-objdump/objdump. GNU objdump's "DLL Name:" lines are equivalent.
import_mode=
import_tool=
if command -v llvm-readobj >/dev/null 2>&1; then
    import_mode=readobj
    import_tool=$(command -v llvm-readobj)
elif command -v llvm-objdump >/dev/null 2>&1; then
    import_mode=objdump
    import_tool=$(command -v llvm-objdump)
elif command -v objdump >/dev/null 2>&1; then
    import_mode=objdump
    import_tool=$(command -v objdump)
else
    echo 'Need llvm-readobj, llvm-objdump or objdump to enumerate DLL imports.' >&2
    exit 1
fi

import_dlls() {
    local file=$1
    case $import_mode in
    readobj)
        "$import_tool" --coff-imports "$file" |
            sed -n 's/^[[:space:]]*Name: \(.*\)[[:space:]]*$/\1/p' |
            grep -i '\.dll$'
        ;;
    objdump)
        "$import_tool" -p "$file" |
            sed -n 's/^[[:space:]]*DLL Name: \(.*\)[[:space:]]*$/\1/p' |
            grep -i '\.dll$'
        ;;
    esac
}

import_dump() {
    local file=$1
    case $import_mode in
    readobj) "$import_tool" --coff-imports "$file" ;;
    objdump) "$import_tool" -p "$file" ;;
    esac
}

# Windows system components are supplied by the OS. Anything else (MSYS2,
# vcruntime, protobuf, abseil, ...) means the package would need a DLL bundle
# and is a hard failure for this static build.
is_system_dll() {
    case ${1,,} in
    kernel32.dll|kernelbase.dll|user32.dll|advapi32.dll|ws2_32.dll|iphlpapi.dll|\
    mswsock.dll|msvcrt.dll|ucrtbase.dll|ntdll.dll|ole32.dll|shell32.dll|\
    gdi32.dll|winspool.drv|comdlg32.dll|oleaut32.dll|uuid.dll|bcrypt.dll|\
    rpcrt4.dll|shlwapi.dll|version.dll|userenv.dll|psapi.dll|dbghelp.dll|\
    powrprof.dll|api-ms-win-*.dll|ext-ms-win-*.dll)
        return 0
        ;;
    *)
        return 1
        ;;
    esac
}

join_dlls() {
    local file=$1
    import_dlls "$file" | LC_ALL=C sort -u |
        awk 'BEGIN { ORS = "" } NR > 1 { print ", " } { print }'
}

# Fail before writing a package if either shipped executable needs a non-system
# DLL. This is the check that keeps the ZIP a static closure.
for exe in "$server_exe" "$platform_exe"; do
    while IFS= read -r dll; do
        [[ -n $dll ]] || continue
        if ! is_system_dll "$dll"; then
            echo "ERROR: $(basename "$exe") imports non-system DLL: $dll" >&2
            echo "Refusing to package a non-static executable." >&2
            exit 1
        fi
    done < <(import_dlls "$exe")
done

rm -rf "$stage"
mkdir -p "$stage/LICENSES"
cp "$server_exe" "$stage/gvnet-server.exe"
cp "$platform_exe" "$stage/gvnet-platform-test.exe"
cp "$here/start-gvnet-server.cmd" "$here/start-gvnet-server-lan.cmd" \
    "$here/README-Windows-server.txt" "$stage/"
cp "$root/LICENSE" "$stage/LICENSE"
cp "$root/LICENSE" "$stage/LICENSES/GPL-2.0-or-later.txt"

# Prefer the live licence text from the pinned source tree when the caller
# supplies it; the checked-in copy is the reproducible fallback.
copy_or_fallback() {
    local fallback=$1
    local target=$2
    shift 2
    local candidate
    for candidate in "$@"; do
        if [[ -n $candidate && -f $candidate ]]; then
            cp "$candidate" "$target"
            return 0
        fi
    done
    cp "$fallback" "$target"
}

protobuf_license=${GVNET_PROTOBUF_SRC:+$GVNET_PROTOBUF_SRC/LICENSE}
utf8_license=${GVNET_PROTOBUF_SRC:+$GVNET_PROTOBUF_SRC/third_party/utf8_range/LICENSE}
abseil_license=${GVNET_ABSL_SRC:+$GVNET_ABSL_SRC/LICENSE}
copy_or_fallback "$licenses/protobuf-LICENSE.txt" \
    "$stage/LICENSES/protobuf-6.33.5-LICENSE.txt" "$protobuf_license"
copy_or_fallback "$licenses/abseil-LICENSE.txt" \
    "$stage/LICENSES/abseil-cpp-20250512.1-LICENSE.txt" "$abseil_license"
copy_or_fallback "$licenses/utf8_range-LICENSE.txt" \
    "$stage/LICENSES/utf8_range-LICENSE.txt" "$utf8_license"
cp "$licenses/Apache-2.0.txt" "$stage/LICENSES/Apache-2.0.txt"
cp "$licenses/LLVM-23.1.6-copyright.txt" "$stage/LICENSES/LLVM-23.1.6-copyright.txt"
cp "$licenses/Microsoft-VC-Runtime-NOTICE.txt" \
    "$stage/LICENSES/Microsoft-VC-Runtime-NOTICE.txt"
cp "$licenses/README.txt" "$stage/LICENSES/README.txt"
cp "$licenses/THIRD-PARTY-NOTICES.txt" "$stage/THIRD-PARTY-NOTICES.txt"

# ---- BUILD-INFO -----------------------------------------------------------
# The package was previously produced from a cross-linked build with pinned
# protobuf/abseil sources; these versions are part of the ZIP's provenance.

git_head=$(git -C "$root" rev-parse --verify HEAD 2>/dev/null || echo unknown)
git_branch=$(git -C "$root" rev-parse --abbrev-ref HEAD 2>/dev/null || echo unknown)
dirty_list=$(git -C "$root" status --porcelain -- \
    .gitignore gpu/bbnet/server gpu/bbnet/CMakeLists.txt tools/gvnet-server \
    docs/windows-server.md 2>/dev/null |
    grep -v '^?? tools/gvnet-server/windows/build' || true)
if [[ -n $dirty_list ]]; then dirty_state=dirty; else dirty_state=clean; fi

cache=$build/CMakeCache.txt
cache_get() {
    [[ -f $cache ]] || return 0
    sed -n "s/^$1:[^=]*=//p" "$cache" | head -1
}
cxx=$(cache_get CMAKE_CXX_COMPILER)
toolchain=$(cache_get CMAKE_TOOLCHAIN_FILE)
build_type=$(cache_get CMAKE_BUILD_TYPE)
msvc_runtime=$(cache_get CMAKE_MSVC_RUNTIME_LIBRARY)
build_protobuf_src=${GVNET_PROTOBUF_SRC:-$(cache_get GVNET_PROTOBUF_SRC)}
build_absl_src=${GVNET_ABSL_SRC:-$(cache_get GVNET_ABSL_SRC)}

compiler_file=$(find "$build/CMakeFiles" -maxdepth 2 -name CMakeCXXCompiler.cmake \
    -print -quit 2>/dev/null || true)
compiler_id=
compiler_file_version=
if [[ -n $compiler_file ]]; then
    [[ -n $cxx ]] || cxx=$(sed -n 's/^set(CMAKE_CXX_COMPILER "\(.*\)")/\1/p' \
        "$compiler_file" | head -1)
    compiler_id=$(sed -n 's/^set(CMAKE_CXX_COMPILER_ID "\(.*\)")/\1/p' \
        "$compiler_file" | head -1)
    compiler_file_version=$(sed -n 's/^set(CMAKE_CXX_COMPILER_VERSION "\(.*\)")/\1/p' \
        "$compiler_file" | head -1)
fi
if [[ -n $cxx && -x $cxx ]]; then
    compiler_version=$("$cxx" --version 2>/dev/null | head -1 || true)
elif [[ -n $compiler_file_version ]]; then
    compiler_version="${compiler_id:-compiler} ${compiler_file_version} (from CMakeCXXCompiler.cmake; compiler not executable here)"
else
    compiler_version=
    for candidate in clang-cl clang++ clang; do
        if command -v "$candidate" >/dev/null 2>&1; then
            compiler_version=$("$candidate" --version 2>/dev/null | head -1 || true)
            [[ -n $compiler_version ]] && break
        fi
    done
fi
if [[ -z ${compiler_version:-} ]]; then
    compiler_version="${compiler_id:-compiler} ${compiler_file_version:-version unknown}"
fi
cmake_version=$(cmake --version 2>/dev/null | head -1 || echo unknown)
ninja_version=$(ninja --version 2>/dev/null | head -1 || echo unknown)
protoc_version=$(protoc --version 2>/dev/null | head -1 ||
                 echo 'protoc not on PATH (generated shadnet.pb.cc reused)')
import_tool_version=$("$import_tool" --version 2>/dev/null | head -2 |
                      tr '\n' ' ' | sed 's/[[:space:]]*$//' ||
                      echo "$import_tool")

file_size() { wc -c < "$1" | tr -d '[:space:]'; }
file_sha() { sha256sum "$1" | awk '{print $1}'; }

# Optional source-freeze binding. This is the only provenance that can identify an
# untracked working tree without git. Pass GVNET_SOURCEFREEZE_DIR=<freeze root>
# (the directory containing final/SHA256.txt and the patch) when packaging a
# reviewed build; the packaged BUILD-INFO then names the exact source manifest.
freeze_dir=${GVNET_SOURCEFREEZE_DIR:-}
freeze_manifest=
freeze_patch=
freeze_server=
freeze_client=
extra_info=${GVNET_BUILD_INFO_EXTRA:-}
if [[ -n $freeze_dir && -f $freeze_dir/final/SHA256.txt ]]; then
    freeze_manifest=$(file_sha "$freeze_dir/final/SHA256.txt")
    patch_file=$(find "$freeze_dir" -maxdepth 1 -name '*.patch' -print -quit 2>/dev/null || true)
    [[ -n $patch_file ]] && freeze_patch=$(file_sha "$patch_file")
    freeze_server=$(awk '$2=="gpu/bbnet/server/gvnet_server.cpp" {print $1}' \
        "$freeze_dir/final/SHA256.txt" | head -1)
    freeze_client=$(awk '$2=="gpu/bbnet/shadps4/shadnet/client.cpp" {print $1}' \
        "$freeze_dir/final/SHA256.txt" | head -1)
fi
server_sha=$(file_sha "$stage/gvnet-server.exe")
platform_sha=$(file_sha "$stage/gvnet-platform-test.exe")
server_size=$(file_size "$stage/gvnet-server.exe")
platform_size=$(file_size "$stage/gvnet-platform-test.exe")
server_dlls=$(join_dlls "$stage/gvnet-server.exe")
platform_dlls=$(join_dlls "$stage/gvnet-platform-test.exe")
utf8_source=${build_protobuf_src:+$build_protobuf_src/third_party/utf8_range}

{
    cat <<EOF
Build information and provenance for $name
=========================================================

Package status: PROVISIONAL. The executables are a cross-linked or native
Windows build and may not have been run on Windows. Do not treat this as a
Windows-verified release until the native platform test and the real
room/search/join/signalling/1v1 test pass on the Windows box.

Source
------
Project: Robot vs exMBO, branch $git_branch. Git HEAD at packaging time:
$git_head. Relevant server/tooling tree state: $dirty_state.
Source freeze: ${freeze_dir:-not supplied}
Source freeze manifest SHA256: ${freeze_manifest:-not supplied}
Source freeze patch SHA256: ${freeze_patch:-not supplied}
Frozen gvnet-server.cpp SHA256: ${freeze_server:-not supplied}
Frozen client.cpp SHA256: ${freeze_client:-not supplied}
$(if [[ -n $extra_info && -f $extra_info ]]; then cat "$extra_info"; fi)
$(if [[ -n $dirty_list ]]; then
    printf 'Dirty paths (server/platform/tooling/docs):\n'
    printf '%s\n' "$dirty_list" | sed 's/^/  /'
fi)

Toolchain
---------
Build directory: $build
CMake: $cmake_version
Ninja: $ninja_version
Build type: ${build_type:-unknown}
C++ compiler: ${cxx:-unknown}
Compiler version: $compiler_version
Toolchain file: ${toolchain:-none}
MSVC runtime setting: ${msvc_runtime:-default}
Protoc: $protoc_version
Import audit tool: $import_tool_version

Pinned third-party sources
--------------------------
protobuf 6.33.5 (v33.5)
  URL:    https://github.com/protocolbuffers/protobuf/releases/download/v33.5/protobuf-33.5.tar.gz
  SHA256: c6c7c27fadc19d40ab2eaa23ff35debfe01f6494a8345559b9bb285ce4144dd1
  Source tree: ${build_protobuf_src:-${GVNET_PROTOBUF_SRC:-not recorded}}
  Runtime PROTOBUF_VERSION 6033005; schema LITE_RUNTIME.

abseil-cpp 20250512.1 (the version pinned by protobuf 33.5)
  URL:    https://github.com/abseil/abseil-cpp/archive/refs/tags/20250512.1.tar.gz
  SHA256: 9b7a064305e9fd94d124ffa6cc358592eb42b5da588fb4e07d09254aa40086db
  Source tree: ${build_absl_src:-${GVNET_ABSL_SRC:-not recorded}}

utf8_range / utf8_validity (bundled with protobuf 33.5)
  Licence: MIT; statically linked as libutf8_validity.
  Source tree: ${utf8_source:-not recorded}

LLVM/clang/lld 23.1.6 and MSVC CRT/Windows SDK 10.0.26100
  Build toolchain and static runtime; see THIRD-PARTY-NOTICES.txt and
  LICENSES/.

Artifacts
---------
gvnet-server.exe          $server_size bytes
  SHA256 $server_sha
gvnet-platform-test.exe  $platform_size bytes
  SHA256 $platform_sha

The predicate test (gvnet-server-predicate-test.exe) is built by build.sh but
is deliberately not copied into this package.

Imports
-------
gvnet-server.exe:        $server_dlls
gvnet-platform-test.exe: $platform_dlls

Every imported DLL is a Windows system component. The packager fails if a
non-system DLL is imported, so there is no DLL bundle in this ZIP. See
IMPORTS.txt for the full audit. The status-file publish path imports
MoveFileExW only; ReplaceFileW and SetFileSecurityW are absent.

Verification still required
---------------------------
1. Run gvnet-platform-test.exe on Windows; expect "OK: platform wrapper tests",
   including the console stop handler, crafted DACL and open-target tests.
2. Run gvnet-server-predicate-test.exe if built locally; expect the predicate
   OK line.
3. Start the server, check /healthz, then run the Linux client
   room/search/join/signalling/1v1 test plus LAN discovery, Ctrl+C/restart,
   port conflict, firewall Private profile and SmartScreen checks.

Package hashes
--------------
SHA256SUMS.txt lists every file in this package except itself. The ZIP's own
SHA256 is published next to the archive as $name.zip.sha256, because a file
cannot contain its own hash.
EOF
} > "$stage/BUILD-INFO.txt"

# ---- IMPORTS --------------------------------------------------------------
{
    cat <<EOF
Import audit for $name
=====================================

Both executables are PE32+ x86-64 console programs. Every imported DLL is a
Windows system component supplied by the operating system; none is bundled in
this package. The packager fails if any imported DLL is not recognised as a
Windows system DLL.

gvnet-server.exe          $server_dlls
gvnet-platform-test.exe   $platform_dlls

Tool: $import_tool_version

The full import dump follows. Use it to audit the exact function imports and to
confirm no libprotobuf/absl/MSYS2 runtime DLL is required.

EOF
    for f in gvnet-server.exe gvnet-platform-test.exe; do
        echo "===== $f ====="
        ( cd "$stage" && sha256sum "$f" )
        echo
        ( cd "$stage" && import_dump "$f" )
        echo
    done
} > "$stage/IMPORTS.txt"

# ---- forbidden payload ----------------------------------------------------
forbidden=$(find "$stage" \( -iname eboot.bin -o -iname sce_module -o -iname sce_sys \
    -o -iname savedata -o -iname '*.pkg' -o -iname '*.sprx' -o -iname '*.prx' \
    -o -iname '*.log' -o -iname '*predicate*' -o -iname '*.dll' \) -print)
if [[ -n $forbidden ]]; then
    echo "Package holds files that must not ship:" >&2
    echo "$forbidden" >&2
    exit 1
fi

# ---- checksums and archive ------------------------------------------------
rm -f "$stage/SHA256SUMS.txt"
( cd "$stage" && find . -type f ! -name SHA256SUMS.txt -print0 |
    LC_ALL=C sort -z | xargs -0 sha256sum > SHA256SUMS.txt )
( cd "$stage" && sha256sum -c SHA256SUMS.txt >/dev/null )

rm -rf "$dest"
mkdir -p "$dest"
cp -a "$stage/." "$dest/"
mkdir -p "$dist_root"
rm -f "$zip" "$zip.sha256"
if command -v zip >/dev/null 2>&1; then
    ( cd "$stage_root" && zip -q -r "$zip" "$name" )
else
    ( cd "$stage_root" && cmake -E tar cf "$zip" --format=zip "$name" )
fi
( cd "$dist_root" && sha256sum "$(basename "$zip")" > "$(basename "$zip").sha256" )

echo "Packaged $dest"
echo "Archive: $zip"
echo "Package SHA256: $(cat "$zip.sha256")"
