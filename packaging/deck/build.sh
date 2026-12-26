#!/usr/bin/env bash
# Builds dist/Robot-vs-exMBO.AppImage: the port (probe + GPU library + scripts), the libraries it
# needs, and a small AppRun that starts run.py on the game folder next to the image. The launcher
# goes in when packaging/deck/launcher.sh has built it (the tarball's launcher.sh opens it).
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
# The CA bundle is a vendored dependency with a recorded digest.
(cd packaging/certs && sha256sum -c SHA256SUMS >/dev/null) || {
    echo "CA bundle digest mismatch (packaging/certs/SHA256SUMS); refusing to package." >&2
    exit 1
}
# shellcheck source=portable-gate.sh
source packaging/deck/portable-gate.sh
# shellcheck source=../release/stage-plugins.sh
source packaging/release/stage-plugins.sh
# shellcheck source=../security/upstream-lock.sh
source packaging/security/upstream-lock.sh
# shellcheck source=../security/fetch-verified.sh
source packaging/security/fetch-verified.sh
portable=0
runtime_out=out
package_dir=${EXMBO_PACKAGE_DIR:-$PWD/.agent-work/package}
mkdir -p "$package_dir"
stage_ptr=$(cat .agent-work/deck-deploy/portable-stage-current.txt 2>/dev/null || true)
if [[ -n ${EXMBO_PORTABLE_OUT:-} && -f $EXMBO_PORTABLE_OUT/portable.sha256 ]]; then
    runtime_out=$(cd -- "$EXMBO_PORTABLE_OUT" && pwd)
    portable=1
elif [[ -n $stage_ptr && -d $stage_ptr ]]; then
    runtime_out=$(cd -- "$stage_ptr/../.." && pwd)
    portable=1
elif [[ -f out/portable.sha256 ]]; then
    portable=1
fi
[[ -f $runtime_out/exmbo && -f $runtime_out/gpu/libexmbogpu.so ]] || {
    echo 'Build the portable stage first: bash build-portable.sh (or an explicit host build for debugging)' >&2
    exit 1
}
if (( portable )); then
    verify_manifest "$runtime_out" "$runtime_out/portable.sha256" "portable runtime" || exit 1
fi
appdir=$package_dir/AppDirDeck
rm -rf "$appdir"
share=$appdir/usr/share/exmbo
mkdir -p "$share/bin/gpu" "$share/tools" "$appdir/usr/lib"
install -m755 "$runtime_out/exmbo" "$runtime_out/exmbo-gpu-capabilities" "$share/bin/"
install -m755 "$runtime_out/gpu/libexmbogpu.so" "$share/bin/gpu/"
# Online module (libexmbonet.so) and matching server, when the build has them. The runtime
# loads the module from <probe dir>/gpu; gvnet-start.sh starts the server from bin/.
if [[ -f $runtime_out/gpu/libexmbonet.so ]]; then
    install -m755 "$runtime_out/gpu/libexmbonet.so" "$share/bin/gpu/"
    install -Dm644 packaging/certs/ca-bundle.crt "$share/bin/gpu/ssl/cert.pem"
    install -Dm644 packaging/windows/licenses/MPL-2.0.txt "$share/LICENSES/MPL-2.0.txt"
    install -Dm644 packaging/certs/README.md "$share/LICENSES/ca-bundle-README.md"
fi
if [[ -x $runtime_out/gpu/gvnet-server ]]; then
    install -m755 "$runtime_out/gpu/gvnet-server" "$share/bin/"
fi
install -d "$share/tools"
install -m755 tools/gvnet-start.sh tools/online.sh "$share/tools/"
install -m755 run.sh run.py LICENSE README.md THIRD-PARTY-NOTICES.txt "$share/"
cp -r scripts patches "$share/"
# shellcheck source=python/stage.sh
source packaging/deck/python/stage.sh
stage_python_modules "$PWD" "$share" || exit 1
cp -r assets/glyphs "$share/assets/" 2>/dev/null || true
# Trophy names/descriptions are generated from the user dump; only ship the directory if it exists.
[[ -d assets/trophies ]] && cp -r assets/trophies "$share/assets/" 2>/dev/null || true
# The game's title-service get_env reply (from MaxiboostPort, GPL-2.0): run.py finds it in data/.
install -d "$share/data"
install -m644 data/maxiboost_env.json data/NOTICE.txt "$share/data/"
# Recomp plugins (SaveServ): plugins/ next to run.py, where the menu looks. The digest check
# keeps a stale or hand-edited library out of the package.
stage_plugins plugins "$share/plugins" linux || exit 1
find "$share" -name __pycache__ -prune -exec rm -r {} + 2>/dev/null || true
if [[ -x $runtime_out/launcher-deck/release/exmbo-launcher ]]; then
    install -m755 "$runtime_out/launcher-deck/release/exmbo-launcher" "$share/bin/"
fi
install -m755 packaging/deck/AppRun "$appdir/AppRun"
install -m644 packaging/deck/robot-vs-exmbo.desktop "$appdir/robot-vs-exmbo.desktop"
icon=launcher/robot-vs-exmbo.png
[[ -f $icon ]] || icon=assets/icon.png
install -m644 "$icon" "$appdir/robot-vs-exmbo.png"

if (( portable )); then
    # The portable runtime already carries its full closure; copying it keeps the Deck
    # package byte-identical to the desktop set instead of reintroducing host libraries.
    cp -a "$runtime_out/usr/lib/." "$appdir/usr/lib/"
else
    excluded='^(ld-linux.*|libc|libm|libdl|librt|libpthread|libresolv|libutil|libnsl|libanl|libvulkan|libGL|libGLX|libGLdispatch|libEGL|libOpenGL|libgbm|libdrm.*|libX11|libX11-xcb|libxcb.*|libXau|libXdmcp|libXext|libXfixes|libXrender|libXi|libXcursor|libXrandr|libwayland-.*|libasound|libudev|libpulse.*|libfontconfig|libfreetype|libexpat|libOpenCL|libva.*|libvdpau|libvpl|libnvidia-.*|libcuda|libz|libstdc\+\+|libgcc_s)\.so'
    declare -A seen
    bundle() {
        local elf=$1 line lib name
        while read -r line; do
            # ldd prints "name => /path (0x...)"; the path may contain spaces (this workspace does).
            lib=$(sed -n 's/.*=> \(\/.*\) (0x.*/\1/p' <<<"$line")
            [[ -n $lib ]] || continue
            name=$(basename -- "$lib")
            [[ ${seen[$name]:-} ]] && continue
            seen[$name]=1
            [[ $name =~ $excluded ]] && continue
            install -m755 "$lib" "$appdir/usr/lib/$name"
            bundle "$lib"
        done < <(ldd "$elf")
    }
    bundle out/exmbo
    bundle out/gpu/libexmbogpu.so
    if [[ -f out/gpu/libexmbonet.so ]]; then bundle out/gpu/libexmbonet.so; fi
    if [[ -x out/gpu/gvnet-server ]]; then bundle out/gpu/gvnet-server; fi
    for name in libstdc++.so.6 libgcc_s.so.1; do
        lib=$(ldd out/gpu/libexmbogpu.so | awk -v n="$name" '$1==n{print $3}')
        [[ -n $lib ]] && install -m755 "$lib" "$appdir/usr/lib/$name"
    done
fi
find "$appdir/usr/lib" -name '*.so*' -exec strip --strip-unneeded {} + 2>/dev/null || true
if command -v patchelf >/dev/null 2>&1; then
    patchelf --set-rpath '$ORIGIN/gpu:$ORIGIN/usr/lib:$ORIGIN/../usr/lib' "$share/bin/exmbo"
    patchelf --set-rpath '$ORIGIN' "$share/bin/exmbo-gpu-capabilities"
    for f in "$share/bin/gpu/"*.so* "$share/bin/gvnet-server"; do
        [[ -f $f ]] && patchelf --set-rpath '$ORIGIN' "$f"
    done
    find "$appdir/usr/lib" -type f -name '*.so*' -exec patchelf --set-rpath '$ORIGIN' {} +
fi
portable_check_caps "$appdir" "${EXMBO_MAX_GLIBC:-2.38}" "${EXMBO_MAX_GLIBCXX:-3.4.32}" "AppDir" || exit 1
portable_check_runpaths "$appdir" "AppDir" || exit 1
portable_check_closure "$appdir" "$appdir/usr/lib" "$appdir/usr/share/exmbo/bin/gpu" "AppDir" || exit 1
if [[ -n ${APPIMAGETOOL:-} ]]; then
    tool=$APPIMAGETOOL
    got=$(sha256sum -- "$tool" 2>/dev/null | awk '{print $1}')
    [[ $got == "$APPIMAGETOOL_SHA256" ]] || {
        echo "appimagetool digest is not the reviewed $APPIMAGETOOL_VERSION digest" >&2
        exit 1
    }
else
    tool=$package_dir/appimagetool-x86_64.AppImage
    if [[ -f $tool ]]; then
        got=$(sha256sum -- "$tool" | awk '{print $1}')
        [[ $got == "$APPIMAGETOOL_SHA256" ]] || rm -f -- "$tool"
    fi
    [[ -f $tool ]] || fetch_verified "$APPIMAGETOOL_URL" "$APPIMAGETOOL_SHA256" "$tool" "appimagetool"
    chmod 0755 -- "$tool"
fi
mkdir -p dist
# Never let appimagetool fetch its mutable "continuous" type-2 runtime. Embed the reviewed file.
runtime=$package_dir/type2-runtime-x86_64
if [[ -f $runtime ]]; then
    got=$(sha256sum -- "$runtime" | awk '{print $1}')
    [[ $got == "$TYPE2_RUNTIME_SHA256" ]] || rm -f -- "$runtime"
fi
[[ -f $runtime ]] || fetch_verified "$TYPE2_RUNTIME_URL" "$TYPE2_RUNTIME_SHA256" \
    "$runtime" "type2 runtime $TYPE2_RUNTIME_VERSION"
chmod 0755 -- "$runtime"
ARCH=x86_64 "$tool" --appimage-extract-and-run --runtime-file "$runtime" "$appdir" dist/Robot-vs-exMBO.AppImage.new
mv -f dist/Robot-vs-exMBO.AppImage.new dist/Robot-vs-exMBO.AppImage
ls -lh dist/Robot-vs-exMBO.AppImage
