#!/usr/bin/env bash
# Builds dist/Robot-vs-exMBO-windows/ and dist/Robot-vs-exMBO-windows.zip: exMBO-Launcher.exe
# (the Rust launcher), bin/ (exmbo.exe and the DLLs it loads),
# python/ (python.org's embeddable Python with Pillow and iced-x86, which runs run.py: players
# install nothing), run.py, scripts/, patches/, assets/ and launcher/.
#
# From Linux: cross-compiles first (packaging/windows/cross-build.sh) and needs the Rust target
# x86_64-pc-windows-gnu (rustup target add x86_64-pc-windows-gnu) and x86_64-w64-mingw32-gcc.
# From an MSYS2 CLANG64 shell: after `bash build.sh`, with cargo on PATH.
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
# A private build may point at an untrusted release-source file. Parse it as allow-listed
# KEY=VALUE data; never execute it.
# shellcheck source=../release/private-release-env.sh
source packaging/release/private-release-env.sh
# shellcheck source=../release/stage-plugins.sh
source packaging/release/stage-plugins.sh
private_config=${EXMBO_PRIVATE_RELEASE_CONFIG:-$PWD/.agent-work/private-release.env}
read_private_release_config "$private_config" || exit 1
# The download manifest gate must pass before any build or staging folder is touched: with the
# checked-in empty manifest this exits here, with no output.
python3 -I packaging/windows/fetch_python.py --check-manifest || {
    echo "Windows package downloads are not approved in packaging/windows/approved-downloads.json; not packaging the Windows client." >&2
    exit 1
}
name=Robot-vs-exMBO-windows

# The CA bundle is a vendored dependency with a recorded digest (packaging/certs/README.md).
(cd packaging/certs && sha256sum -c SHA256SUMS >/dev/null) || {
    echo "CA bundle digest mismatch (packaging/certs/SHA256SUMS); refusing to package." >&2
    exit 1
}

case $(uname -s) in
MINGW*|MSYS*)
    source ./msys2-env.sh
    [[ -f out/exmbo.exe && -f out/exmbo-gpu-capabilities.exe ]] ||
        { echo 'Build first: bash build.sh' >&2; exit 1; }
    exes=out
    dlls=${MSYS2_ROOT:-/c/msys64}/clang64/bin
    (cd launcher-rust && cargo build --release)
    launcher=launcher-rust/target/release/exmbo-launcher.exe
    ;;
*)
    bash packaging/windows/cross-build.sh
    exes=out/win/build
    dlls=out/win/root/clang64/bin
    # The builder's home folder and the workspace path stay out of the launcher's panic paths:
    # the checkout's absolute path is otherwise embedded by
    # `file!()`/panic paths and check_package.py rejects the exe.
    launcher_rustflags=${CARGO_TARGET_X86_64_PC_WINDOWS_GNU_RUSTFLAGS:-}
    launcher_rustflags="${RUSTFLAGS:-}${RUSTFLAGS:+ }${launcher_rustflags}"
    launcher_rustflags="${launcher_rustflags:+$launcher_rustflags }--remap-path-prefix=$PWD=/src --remap-path-prefix=$HOME=~"
    if [[ -n ${CARGO_HOME:-} ]]; then
        launcher_rustflags+=" --remap-path-prefix=$CARGO_HOME=/cargo"
    fi
    CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER=${CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER:-x86_64-w64-mingw32-gcc} \
    CARGO_TARGET_X86_64_PC_WINDOWS_GNU_RUSTFLAGS="$launcher_rustflags" \
        bash -c "cd launcher-rust && cargo build --release --target x86_64-pc-windows-gnu"
    launcher=launcher-rust/target/x86_64-pc-windows-gnu/release/exmbo-launcher.exe
    ;;
esac

# The package is assembled in a fresh staging folder and zipped from there; dist/$name (a
# playable copy that may hold saves and settings) is only refreshed afterwards.
dest=out/stage/$name
rm -rf -- out/stage
mkdir -p "$dest/bin"
llvm-strip -o "$dest/exMBO-Launcher.exe" "$launcher"
# The executables without debug information (the build folder keeps the symbols).
for exe in exmbo.exe exmbo-gpu-capabilities.exe; do
    llvm-strip --strip-debug -o "$dest/bin/$exe" "$exes/$exe"
done
# Online module + matching server, when the Windows build was configured with the pinned
# network dependency prefix. The DLL carries protobuf/OpenSSL/zlib/miniupnpc statically.
# A requested online build (the gate's winpack mode sets EXMBO_NET_DEPS_ROOT) must produce both;
# a ZIP without them is not an online package and must not be accepted as one.
net_required=0
if [[ -n ${EXMBO_NET_DEPS_ROOT:-} ]]; then net_required=1; fi
if [[ ${EXMBO_NET:-OFF} == ON ]]; then net_required=1; fi
net_dll=
for candidate in "$exes/gpu/exmbonet.dll" "$exes/exmbonet.dll"; do
    [[ -f $candidate ]] && { net_dll=$candidate; break; }
done
net_server=
for candidate in "$exes/gpu/gvnet-server.exe" "$exes/gvnet-server.exe"; do
    [[ -f $candidate ]] && { net_server=$candidate; break; }
done
if (( net_required )); then
    [[ -n $net_dll ]] || {
        echo "Online module required (EXMBO_NET_DEPS_ROOT/EXMBO_NET=ON) but no exmbonet.dll under $exes/gpu or $exes" >&2
        exit 1; }
    [[ -n $net_server ]] || {
        echo "Online server required (EXMBO_NET_DEPS_ROOT/EXMBO_NET=ON) but no gvnet-server.exe under $exes/gpu or $exes" >&2
        exit 1; }
fi
if [[ -n $net_dll ]]; then
    # Ship the exact bytes the loader's SHA-256 pin was generated from. Any strip/sign step must
    # run before the CMake exmbonet-hash target, never after packaging.
    # The loader opens "<exe dir>/gpu/exmbonet.dll"; its dependencies (libc++.dll,
    # libwinpthread-1.dll) resolve from the application directory bin/. The CA bundle sits
    # beside it and is resolved from the module path, not OPENSSLDIR.
    mkdir -p "$dest/bin/gpu/ssl" "$dest/bin/ssl"
    cp "$net_dll" "$dest/bin/gpu/exmbonet.dll"
    cp packaging/certs/ca-bundle.crt "$dest/bin/gpu/ssl/cert.pem"
    # Legacy loader layout: ModuleDirectory() then looks for bin/ssl/cert.pem.
    cp packaging/certs/ca-bundle.crt "$dest/bin/ssl/cert.pem"
fi
if [[ -n $net_server ]]; then
    llvm-strip --strip-debug -o "$dest/bin/gvnet-server.exe" "$net_server"
fi
# Every DLL the executables load from the CLANG64 tree (SDL3, FFmpeg, Vulkan loader...), found
# through their import tables, recursively.
declare -A seen
queue=("$dest/bin/exmbo.exe" "$dest/bin/exmbo-gpu-capabilities.exe")
[[ -n $net_dll ]] && queue+=("$dest/bin/gpu/exmbonet.dll")
[[ -n $net_server ]] && queue+=("$dest/bin/gvnet-server.exe")
while ((${#queue[@]})); do
    file=${queue[0]}
    queue=("${queue[@]:1}")
    while read -r dll; do
        key=${dll,,}
        [[ -n ${seen[$key]:-} ]] && continue
        seen[$key]=1
        found=$(find "$dlls" -maxdepth 1 -iname "$dll" -print -quit)
        if [[ -n $found ]]; then
            cp "$found" "$dest/bin/"
            queue+=("$found")
        fi
    done < <(llvm-objdump -p "$file" | awk '/DLL Name:/ {print $3}')
done
# Import closure and development-path gate. The pinned network libraries are static in
# exmbonet.dll; the approved MSYS2 media DLLs may keep their own network-capable imports.
python3 -I packaging/windows/check_package.py "$dest"

# Recompute the DLL pin from the final stripped bytes (the loader embeds the link-time hash; the
# package must not ship a DLL that no longer matches it).
if [[ -n $net_dll ]]; then
    header=$exes/generated/net_module_hash.h
    if [[ ! -f $header ]]; then
        echo "missing $header: the final-byte exmbonet.dll pin was not generated; rebuild the exe" >&2
        exit 1
    fi
    pinned=$(sed -n 's/.*EXMBO_NET_MODULE_SHA256 "\([0-9a-f]*\)".*/\1/p' "$header")
    if [[ ! $pinned =~ ^[0-9a-f]{64}$ ]]; then
        echo "invalid exmbonet.dll pin in $header (want 64 hex chars, got '${pinned}'): rebuild the exe" >&2
        exit 1
    fi
    staged=$(sha256sum "$dest/bin/gpu/exmbonet.dll" | awk '{print $1}')
    if [[ $pinned != "$staged" ]]; then
        echo "exmbonet.dll hash pin is stale: pin $pinned, staged $staged; rebuild the exe" >&2
        exit 1
    fi
fi

python3 -I packaging/windows/fetch_python.py out/win/cache "$dest/python"
mkdir -p "$dest/launcher" "$dest/assets"
cp launcher/robot-vs-exmbo-port.png launcher/robot-vs-exmbo.png launcher/robot-vs-exmbo.ico launcher/Cinzel-Black.ttf \
    launcher/OFL-Cinzel.txt "$dest/launcher/"
# The launcher's embedded Alegreya and JetBrains Mono fonts (OFL): their licences go with them.
cp launcher-rust/assets/OFL-AlegreyaSC.txt launcher-rust/assets/OFL-AlegreyaSans.txt launcher-rust/assets/OFL-JetBrainsMono.txt "$dest/launcher/"
cp -r assets/glyphs "$dest/assets/"
# Trophy names/descriptions are generated from the user dump; only ship the directory if it exists.
[[ -d assets/trophies ]] && cp -r assets/trophies "$dest/assets/" || true
# The title-service configuration the launcher/runtime point at (<port>/data/maxiboost_env.json).
cp -r data "$dest/"
cp -r scripts patches "$dest/"
# Recomp plugins (SaveServ): plugins/ next to run.py is where the menu looks. A native Windows
# build stages plugins/saveserv.dll; the digest check keeps a stale library out of the zip.
stage_plugins plugins "$dest/plugins" windows || exit 1
if ! compgen -G "$dest/plugins/*.dll" >/dev/null; then
    if [[ ${EXMBO_RELEASE:-0} == 1 ]]; then
        echo 'EXMBO_RELEASE=1 but plugins/ has no SaveServ.dll: stage the saveserv-plugin dist/ (library + SHA256SUMS) before packaging.' >&2
        exit 1
    fi
    echo 'note: plugins/ has no SaveServ.dll; this zip ships without the SaveServ tab.' >&2
fi
cp run.py LICENSE README.md COMO_JOGAR.md PORT-STATUS.md THIRD-PARTY-NOTICES.txt packaging/windows/README-Windows.txt "$dest/"
# The release the log header shows (the launcher reads it when it was built without a tag).
cp version.txt "$dest/"
# The CA bundle is MPL-2.0; ship the licence text and provenance with the package.
mkdir -p "$dest/LICENSES"
cp packaging/windows/licenses/MPL-2.0.txt "$dest/LICENSES/MPL-2.0.txt"
cp packaging/certs/README.md "$dest/LICENSES/ca-bundle-README.md"
# The README/COMO links point at these; keep them next to the package so no link is dead.
mkdir -p "$dest/docs"
cp docs/online.md docs/shadnet.md docs/parallel_gpu.md docs/motion_vectors.md \
    docs/upscaler.md docs/online-server.md docs/network-module.md docs/net-diagnostics.md \
    docs/windows-online.md docs/windows-server.md "$dest/docs/"
# RecompLauncher reads this next to the executable.
cp recomplauncher.json "$dest/"
find "$dest" -name __pycache__ -prune -exec rm -r {} +
# No game files and nothing a player made (saves, shader caches built from the game's shaders,
# settings, logs) may ship: stop when one is found.
forbidden=$(find "$dest" \( -iname eboot.bin -o -iname sce_module -o -iname sce_sys -o -iname savedata \
    -o -iname user -o -iname cache -o -iname '*.log' -o -iname exmbo.ini -o -iname settings.json \
    -o -iname mods.json -o -iname patches.json -o -iname fsr4_shaders -o -iname 'nvngx_dlss*.dll' \
    -o -iname '*.spv' -o -iname '*.pkg' -o -iname '*.sprx' -o -iname '*.prx' \) -print)
if [[ -n $forbidden ]]; then
    echo "Package holds files that must not ship:" >&2
    echo "$forbidden" >&2
    exit 1
fi
# Game-asset gate: game-derived paths/blobs and the generic dev-path markers. The
# Windows-specific build-root/import checks stay in check_package.py above; this is separate.
python3 -I packaging/release/asset-gate.py --mode release \
    --manifest packaging/release/game-asset-manifest.json "$dest" || {
    echo "Windows package failed the game-asset gate; not packaging the Windows client." >&2
    exit 1
}
mkdir -p dist
rm -f "dist/$name.zip"
python3 -I - "out/stage" "$name" "dist/$name.zip" <<'EOF'
import sys, zipfile
from pathlib import Path
stage, name, out = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
    for path in sorted((stage / name).rglob('*')):
        archive.write(path, path.relative_to(stage))
EOF

# A requested online build is only accepted when the shipped ZIP actually contains the module
# and server, and the DLL bytes still match the loader's link-time pin.
if (( net_required )); then
    net_pin=${pinned:-}
    if [[ ! $net_pin =~ ^[0-9a-f]{64}$ ]]; then
        echo "Online ZIP validation needs the 64-hex exmbonet.dll pin; got '${net_pin}'" >&2
        exit 1
    fi
    python3 -I - "dist/$name.zip" "$name" "$net_pin" <<'PY'
import hashlib, sys, zipfile

zip_path, prefix, pin = sys.argv[1], sys.argv[2], sys.argv[3]
dll = f"{prefix}/bin/gpu/exmbonet.dll"
server = f"{prefix}/bin/gvnet-server.exe"
with zipfile.ZipFile(zip_path) as archive:
    names = set(archive.namelist())
    missing = [member for member in (dll, server) if member not in names]
    if missing:
        raise SystemExit("ZIP is missing required online members: " + ", ".join(missing))
    empty = [member for member in (dll, server) if archive.getinfo(member).file_size == 0]
    if empty:
        raise SystemExit("ZIP has empty required online members: " + ", ".join(empty))
    dll_sha = hashlib.sha256(archive.read(dll)).hexdigest()
    if dll_sha != pin:
        raise SystemExit(f"ZIP exmbonet.dll sha256 {dll_sha} does not match loader pin {pin}")
    server_sha = hashlib.sha256(archive.read(server)).hexdigest()
print(f"windows-online-zip: {dll} sha256={dll_sha}")
print(f"windows-online-zip: {server} sha256={server_sha}")
PY
fi

# Refresh dist/$name, keeping what players create there (saves, settings, mods).
play=dist/$name
mkdir -p "$play"
find "$play" -mindepth 1 -maxdepth 1 ! -name user ! -name mods ! -name exmbo.ini \
    ! -name settings.json ! -name mods.json ! -name patches.json \
    ! -name 'Robot-vs-exMBO.exe' ! -name 'Play Robot vs exMBO.exe' \
    ! -name 'SanctuaryPort.exe' -exec rm -rf {} +
cp -r "$dest/." "$play/"
du -sh "$dest" "dist/$name.zip"
