#!/usr/bin/env bash
# Runs inside localhost/exmbo-deck:24.04. Builds the portable tree at out/deck/stage from
# the artifacts produced by build-portable-inner.sh, bundles the runtime libraries, applies
# the portable gate, and copies the same binaries into out/ for run.sh.
set -euo pipefail

SRC=${SRC:-/src}
cd "$SRC"
(cd packaging/certs && sha256sum -c SHA256SUMS >/dev/null) || {
    echo "CA bundle digest mismatch (packaging/certs/SHA256SUMS); refusing to stage." >&2
    exit 1
}
stage=$SRC/out/deck/stage
rm -rf "$stage"
share=$stage/Robot-vs-exMBO/usr/share/exmbo
mkdir -p "$share/bin/gpu" "$share/tools" "$share/data" "$share/assets" \
         "$stage/Robot-vs-exMBO/usr/lib"

install -m755 out/deck/exmbo out/deck/exmbo-gpu-capabilities "$share/bin/"
install -m755 out/deck/gpu-build/libexmbogpu.so out/deck/gpu-build/libexmbonet.so "$share/bin/gpu/"
install -Dm644 packaging/certs/ca-bundle.crt "$share/bin/gpu/ssl/cert.pem"
install -Dm644 packaging/windows/licenses/MPL-2.0.txt "$share/LICENSES/MPL-2.0.txt"
install -Dm644 packaging/certs/README.md "$share/LICENSES/ca-bundle-README.md"
install -m755 out/deck/gvnet-server-static "$share/bin/gvnet-server"
if [[ -x out/launcher-deck/release/exmbo-launcher ]]; then
    install -m755 out/launcher-deck/release/exmbo-launcher "$share/bin/"
else
    rm -f "$SRC/out/launcher-deck/release/exmbo-launcher"
    echo 'portable stage: launcher not present (probe/GPU/net still staged)' >&2
fi
install -Dm755 tools/gvnet-start.sh tools/online.sh "$share/tools/"
install -m755 run.sh run.py LICENSE README.md THIRD-PARTY-NOTICES.txt "$share/"
# The release the launcher's log header shows; the launcher reads it from the port folder.
install -m644 version.txt "$share/"
cp -r scripts patches "$share/"
# shellcheck source=python/stage.sh
source "$SRC/packaging/deck/python/stage.sh"
stage_python_modules "$SRC" "$share" || exit 1
cp -r assets/glyphs "$share/assets/" 2>/dev/null || true
# Trophy names/descriptions are generated from the user dump; only ship the directory if it exists.
[[ -d assets/trophies ]] && cp -r assets/trophies "$share/assets/" 2>/dev/null || true
install -Dm644 data/maxiboost_env.json data/NOTICE.txt "$share/data/"
find "$share" -name __pycache__ -prune -exec rm -r {} + 2>/dev/null || true
find "$share/scripts" -name '*.pyc' -delete 2>/dev/null || true

install -m755 packaging/deck/AppRun "$stage/Robot-vs-exMBO/AppRun"
install -m644 packaging/deck/robot-vs-exmbo.desktop "$stage/Robot-vs-exMBO/robot-vs-exmbo.desktop"
icon=launcher/robot-vs-exmbo.png
[[ -f $icon ]] || icon=assets/icon.png
install -m644 "$icon" "$stage/Robot-vs-exMBO/robot-vs-exmbo.png"
install -m755 packaging/deck/play.sh "$stage/play.sh"
install -m755 packaging/deck/open-launcher.sh "$stage/launcher.sh"

excluded='^(ld-linux.*|libc|libm|libdl|librt|libpthread|libresolv|libutil|libnsl|libanl|libvulkan|libGL|libGLX|libGLdispatch|libEGL|libOpenGL|libgbm|libdrm.*|libX11|libX11-xcb|libxcb.*|libXau|libXdmcp|libXext|libXfixes|libXrender|libXi|libXcursor|libXrandr|libwayland-.*|libasound|libudev|libpulse.*|libfontconfig|libfreetype|libexpat|libOpenCL|libva.*|libvdpau|libvpl|libnvidia-.*|libcuda|libz|libstdc\+\+|libgcc_s)\.so'
declare -A seen
bundle() {
    local elf=$1 line lib name
    while read -r line; do
        lib=$(sed -n 's/.*=> \(\/.*\) (0x.*/\1/p' <<<"$line")
        [[ -n $lib ]] || continue
        name=$(basename -- "$lib")
        [[ ${seen[$name]:-} ]] && continue
        seen[$name]=1
        [[ $name =~ $excluded ]] && continue
        [[ -f $stage/Robot-vs-exMBO/usr/lib/$name ]] ||
            install -m755 "$lib" "$stage/Robot-vs-exMBO/usr/lib/$name"
        bundle "$lib"
    done < <(ldd "$elf")
}
bundle "$share/bin/exmbo"
bundle "$share/bin/exmbo-gpu-capabilities"
bundle "$share/bin/gpu/libexmbogpu.so"
bundle "$share/bin/gpu/libexmbonet.so"
bundle "$share/bin/gvnet-server"
for name in libstdc++.so.6 libgcc_s.so.1; do
    lib=$(ldd "$share/bin/gpu/libexmbogpu.so" | awk -v n="$name" '$1==n{print $3}')
    [[ -n $lib ]] && install -m755 "$lib" "$stage/Robot-vs-exMBO/usr/lib/$name"
done
find "$stage/Robot-vs-exMBO/usr/lib" -name '*.so*' -exec strip --strip-unneeded {} + 2>/dev/null || true
# Ubuntu libraries can carry an absolute /usr/local/lib RUNPATH. Rewrite every bundled
# library to $ORIGIN so the package cannot be shadowed by a host/container prefix.
find "$stage/Robot-vs-exMBO/usr/lib" -type f -name '*.so*' -exec patchelf --set-rpath '$ORIGIN' {} +

# shellcheck source=portable-gate.sh
source "$SRC/packaging/deck/portable-gate.sh"
portable_check_caps "$stage" "${EXMBO_MAX_GLIBC:-2.38}" "${EXMBO_MAX_GLIBCXX:-3.4.32}" "staged package" || exit 1
portable_check_runpaths "$stage" "staged package" || exit 1
portable_check_closure "$stage" "$stage/Robot-vs-exMBO/usr/lib" "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gpu" "staged package" || exit 1

# The same bytes are installed into out/, where run.sh and run.py look for the runtime.
# out/usr/lib makes the $ORIGIN/../usr/lib components resolve from out/gpu.
mkdir -p "$SRC/out/usr/lib" "$SRC/out/gpu" "$SRC/out/launcher-deck/release"
cp -a "$stage/Robot-vs-exMBO/usr/lib/." "$SRC/out/usr/lib/"
install -m755 "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo" "$SRC/out/"
install -m755 "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-gpu-capabilities" "$SRC/out/"
install -m755 "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gpu/libexmbogpu.so" "$SRC/out/gpu/"
install -m755 "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gpu/libexmbonet.so" "$SRC/out/gpu/"
install -m755 "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gvnet-server" "$SRC/out/gpu/"
if [[ -x $stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher ]]; then
    install -m755 "$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher" \
        "$SRC/out/launcher-deck/release/"
fi

# Verify the runtime copy is byte-identical to the package copy before writing manifests.
# build-portable.sh repeats the closure check on the isolated install tree before swapping it
# into the live out/ directory.
for pair in \
    "out/exmbo|$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo" \
    "out/exmbo-gpu-capabilities|$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-gpu-capabilities" \
    "out/gpu/libexmbogpu.so|$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gpu/libexmbogpu.so" \
    "out/gpu/libexmbonet.so|$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gpu/libexmbonet.so" \
    "out/gpu/gvnet-server|$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gvnet-server"; do
    a=${pair%%|*} b=${pair#*|}
    cmp -s "$a" "$b" || { echo "portable stage: $a != $b" >&2; exit 1; }
done

(
    cd "$stage"
    find . -type f -print0 | sort -z | xargs -0 sha256sum
) > "$SRC/out/deck/stage.sha256"
(
    cd "$SRC/out"
    find exmbo exmbo-gpu-capabilities gpu usr/lib launcher-deck \
        -type f -print0 2>/dev/null | sort -z | xargs -0 sha256sum
) > "$SRC/out/portable.sha256"

du -sh "$stage"
find "$stage" -type f -printf '%P\n' | sort > "$SRC/out/deck/stage-files.txt"
