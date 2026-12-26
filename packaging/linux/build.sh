#!/usr/bin/env bash
# Builds dist/Robot-vs-exMBO-x86_64.AppImage from the portable runtime produced by
# build-portable.sh (default) or, for legacy host debugging, from a host build. Libraries are
# bundled except the ones that must come from the host (glibc, Vulkan loader and drivers,
# X11/Wayland, GL). The game starts from run.sh like a source checkout, with
# EXMBO_PREBUILT=1: players need Linux x86-64, Vulkan 1.3 and Python 3.10+ on PATH (the
# AppImage does not bundle Python; AppRun prints a clear error when it is missing or too old).
#
# The release path is the portable 2.38 / GLIBCXX 3.4.32 set, the same bytes the Deck package
# uses. Run `bash build-portable.sh --release --require-launcher` first (`--release` keeps the
# Ubuntu snapshot check online-only for a release). Set
# EXMBO_APPIMAGE_PORTABLE=0 only for a non-release host build.
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."
# The CA bundle is a vendored dependency with a recorded digest.
(cd packaging/certs && sha256sum -c SHA256SUMS >/dev/null) || {
    echo "CA bundle digest mismatch (packaging/certs/SHA256SUMS); refusing to package." >&2
    exit 1
}
# shellcheck source=../security/upstream-lock.sh
source packaging/security/upstream-lock.sh
# shellcheck source=../security/fetch-verified.sh
source packaging/security/fetch-verified.sh
# shellcheck source=../deck/portable-gate.sh
source packaging/deck/portable-gate.sh
# shellcheck source=../release/stage-plugins.sh
source packaging/release/stage-plugins.sh
# shellcheck source=../deck/python/stage.sh
source packaging/deck/python/stage.sh
# shellcheck source=runpath-check.sh
source packaging/linux/runpath-check.sh

portable=${EXMBO_APPIMAGE_PORTABLE:-1}
max_glibc=2.38
# Packaging scratch never lives in the production out/ tree.
package_dir=${EXMBO_PACKAGE_DIR:-$PWD/.agent-work/package}
mkdir -p "$package_dir"
runtime_out=out
if [[ $portable == 1 ]]; then
    portable_out=${EXMBO_PORTABLE_OUT:-}
    if [[ -z $portable_out ]]; then
        stage_ptr=$(cat .agent-work/deck-deploy/portable-stage-current.txt 2>/dev/null || true)
        if [[ -n $stage_ptr && -d $stage_ptr ]]; then
            portable_out=$(cd -- "$stage_ptr/../.." && pwd)
        fi
    fi
    [[ -n $portable_out && -f $portable_out/portable.sha256 ]] || {
        echo 'Portable AppImage needs the staged runtime under .agent-work: run bash build-portable.sh --release --require-launcher first' >&2
        exit 1
    }
    verify_manifest "$portable_out" "$portable_out/portable.sha256" "portable runtime" || exit 1
    [[ -x $portable_out/launcher-deck/release/exmbo-launcher ]] || {
        echo 'Portable AppImage is missing the staged exmbo-launcher' >&2
        exit 1
    }
    runtime_out=$portable_out
else
    max_glibc=${EXMBO_MAX_GLIBC:-2.39}
    [[ -f out/exmbo && -f out/gpu/libexmbogpu.so ]] || { echo 'Build first: bash build.sh' >&2; exit 1; }
    # From launcher-rust/, so rustup uses the version its rust-toolchain.toml pins.
    (cd launcher-rust && cargo build --release)
fi

appdir=$package_dir/AppDir
rm -rf "$appdir"
share=$appdir/usr/share/exmbo
mkdir -p "$share/bin/gpu" "$appdir/usr/lib" "$share/launcher" "$share/assets"

if [[ $portable == 1 ]]; then
    install -m755 "$portable_out/exmbo" "$portable_out/exmbo-gpu-capabilities" "$share/bin/"
    install -m755 "$portable_out/gpu/libexmbogpu.so" "$share/bin/gpu/"
    install -m755 "$portable_out/launcher-deck/release/exmbo-launcher" "$share/exmbo-launcher"
    cp -a "$portable_out/usr/lib/." "$appdir/usr/lib/"
else
    install -m755 out/exmbo out/exmbo-gpu-capabilities "$share/bin/"
    install -m755 out/gpu/libexmbogpu.so "$share/bin/gpu/"
    install -m755 launcher-rust/target/release/exmbo-launcher "$share/exmbo-launcher"
    strip "$share/exmbo-launcher"
fi
if [[ -f $runtime_out/gpu/libexmbonet.so && -f $runtime_out/gpu/gvnet-server ]]; then
    install -m755 "$runtime_out/gpu/libexmbonet.so" "$share/bin/gpu/" 2>/dev/null || true
    install -Dm644 packaging/certs/ca-bundle.crt "$share/bin/gpu/ssl/cert.pem"
    install -Dm644 packaging/windows/licenses/MPL-2.0.txt "$share/LICENSES/MPL-2.0.txt"
    install -Dm644 packaging/certs/README.md "$share/LICENSES/ca-bundle-README.md"
    install -m755 "$runtime_out/gpu/gvnet-server" "$share/bin/" 2>/dev/null || true
fi
install -m755 run.sh "$share/run.sh"
cp run.py LICENSE README.md COMO_JOGAR.md THIRD-PARTY-NOTICES.txt "$share/"
# The release the launcher's log header shows, read from the port folder (the Windows package
# ships the same file beside its launcher).
install -m644 version.txt "$share/"
cp -r scripts patches "$share/"
# iced-x86 for the exact FP step; without it every room with Windows players refuses this package.
stage_python_modules "$PWD" "$share" || exit 1
cp -r assets/glyphs "$share/assets/"
# Trophy data is extracted from the user dump; ship the directory only when it exists.
[[ -d assets/trophies ]] && cp -r assets/trophies "$share/assets/" || true
# The game's title-service get_env reply (from MaxiboostPort, GPL-2.0). The runtime looks for
# <port>/data/maxiboost_env.json and the launcher points EXMBO_GAME_ENV at that path; without
# the file the module answers get_env with a 404. The portable stage
# (packaging/deck/stage-portable-inner.sh) and packaging/deck/build.sh ship it; this builder
# assembles its own tree from the runtime, so it must copy it too.
install -d "$share/data"
install -m644 data/maxiboost_env.json data/NOTICE.txt "$share/data/"
# Online hosting: run.sh sources tools/gvnet-start.sh, which launches the packaged
# bin/gvnet-server (already in bin/). The portable stage and packaging/deck/build.sh ship
# tools/; this builder assembles its own tree, so without this the AppImage prints
# "tools/gvnet-start.sh is missing; online play unavailable" and cannot host.
install -d "$share/tools"
install -m755 tools/gvnet-start.sh "$share/tools/"
# Recomp plugins (SaveServ): plugins/ next to run.py is where the menu looks. The AppImage and
# tar used to ship without it even when the checkout had one (rc12). stage_plugins also checks the
# library against the plugin's published SHA256SUMS, so a stale build cannot ship.
stage_plugins plugins "$share/plugins" linux || exit 1
# K11: rc13 ships SaveServ. CI and a source checkout have no plugin (it is built in the sibling
# saveserv-plugin checkout); the manual release build must stage one. Say so instead of shipping
# a package whose SaveServ tab is silently missing (rc12's AppImage/tar had no plugins/ at all).
# A release build (EXMBO_RELEASE=1, the manual path; the tag workflow is disabled) refuses.
if ! compgen -G "$share/plugins/*.so" >/dev/null; then
    if [[ ${EXMBO_RELEASE:-0} == 1 ]]; then
        echo 'EXMBO_RELEASE=1 but plugins/ has no SaveServ library: stage the saveserv-plugin dist/ (library + SHA256SUMS) before packaging.' >&2
        exit 1
    fi
    echo 'note: plugins/ has no SaveServ library; this package ships without the SaveServ tab.' >&2
fi
# launcher/robot-vs-exmbo-port.png marks the port folder for the launcher (paths::default_port_dir).
for file in robot-vs-exmbo-port.png robot-vs-exmbo.png Cinzel-Black.ttf OFL-Cinzel.txt; do
    install -m644 "launcher/$file" "$share/launcher/$file"
done
# The launcher's embedded Alegreya and JetBrains Mono fonts (OFL): their licences go with them.
install -m644 launcher-rust/assets/OFL-AlegreyaSC.txt launcher-rust/assets/OFL-AlegreyaSans.txt launcher-rust/assets/OFL-JetBrainsMono.txt "$share/launcher/"
icon=launcher/robot-vs-exmbo.png
find "$share" -name __pycache__ -prune -exec rm -r {} +
install -m755 packaging/linux/AppRun "$appdir/AppRun"
install -m644 packaging/linux/robot-vs-exmbo.desktop "$appdir/robot-vs-exmbo.desktop"
# RecompLauncher reads this at the root of the AppImage.
install -m644 recomplauncher.json "$appdir/recomplauncher.json"
install -m644 "$icon" "$appdir/robot-vs-exmbo.png"

# Host-provided libraries: bundling any of these breaks drivers or the display connection.
excluded='^(ld-linux.*|libc|libm|libdl|librt|libpthread|libresolv|libutil|libnsl|libanl|libvulkan|libGL|libGLX|libGLdispatch|libEGL|libOpenGL|libgbm|libdrm.*|libX11|libX11-xcb|libxcb.*|libXau|libXdmcp|libXext|libXfixes|libXrender|libXi|libXcursor|libXrandr|libwayland-.*|libasound|libudev|libpulse.*|libfontconfig|libfreetype|libexpat|libOpenCL|libva.*|libvdpau|libvpl|libnvidia-.*|libcuda|libz|libstdc\+\+|libgcc_s)\.so'
if [[ $portable == 0 ]]; then
    declare -A seen
    bundle() {
        local elf=$1 line lib name
        while read -r line; do
            lib=$(awk '/=> \//{print $3}' <<<"$line")
            [[ -n $lib ]] || continue
            name=$(basename -- "$lib")
            [[ ${seen[$name]:-} ]] && continue
            seen[$name]=1
            [[ $name =~ $excluded ]] && continue
            install -m755 "$lib" "$appdir/usr/lib/$name"
            bundle "$lib"
        done < <(ldd "$elf")
    }
    bundle out/gpu/libexmbogpu.so
    bundle out/exmbo
    bundle "$share/exmbo-launcher"
    # libstdc++/libgcc/libz come from the build host in the legacy path.
    for name in libstdc++.so.6 libgcc_s.so.1; do
        install -m755 "$(ldd out/gpu/libexmbogpu.so | awk -v n="$name" '$1==n{print $3}')" "$appdir/usr/lib/$name"
    done
fi
# The launcher loads the keyboard libraries at run time (dlopen), so ldd does not list them: bundle
# them, as minimal desktops and containers can lack libxkbcommon-x11.
for name in libxkbcommon.so.0 libxkbcommon-x11.so.0; do
    lib=$(ldconfig -p | awk -v n="$name" '$1 == n && /x86-64/ && !found {print $NF; found = 1}')
    [[ -n $lib ]] || { echo "Need $name (libxkbcommon-x11-dev)" >&2; exit 1; }
    install -m755 "$lib" "$appdir/usr/lib/$name"
done
find "$appdir/usr/lib" -name '*.so*' -exec strip --strip-unneeded {} + 2>/dev/null || true
command -v patchelf >/dev/null 2>&1 || { echo 'patchelf is required for the portable RUNPATH policy' >&2; exit 1; }
# The AppDir layout puts the runtime in usr/share/exmbo and the bundled libraries in usr/lib, so
# every one of our binaries points at it with an $ORIGIN-relative RUNPATH. AppRun must not export
# LD_LIBRARY_PATH: the host's tools would load these libraries too (bundled libselinux against an
# older glibc; AppImage catalog PR #13567).
patchelf --set-rpath '$ORIGIN/gpu:$ORIGIN/../../../lib' "$share/bin/exmbo"
patchelf --set-rpath '$ORIGIN/../../../lib' "$share/bin/exmbo-gpu-capabilities"
patchelf --set-rpath '$ORIGIN/../../lib' "$share/exmbo-launcher"
for f in "$share/bin/gpu/"*.so*; do
    [[ -f $f ]] && patchelf --set-rpath '$ORIGIN/../../../../lib:$ORIGIN' "$f"
done
[[ -f $share/bin/gvnet-server ]] && patchelf --set-rpath '$ORIGIN/../../../lib' "$share/bin/gvnet-server"
find "$appdir/usr/lib" -type f -name '*.so*' -exec patchelf --set-rpath '$ORIGIN' {} +
# The RUNPATH just pinned must actually resolve: no host variable may stand in for it, no library
# may be missing, and anything found inside the AppDir must come from usr/lib (or the GPU dir).
# A wrong "../" count otherwise passes the string-only gate and only fails for players (R3).
for elf in "$share/bin/exmbo" "$share/bin/exmbo-gpu-capabilities" "$share/exmbo-launcher" \
           "$share/bin/gvnet-server" "$share/bin/gpu/"*.so*; do
    [[ -f $elf ]] || continue
    ldd_out=$(env -u LD_LIBRARY_PATH ldd "$elf") || {
        echo "RUNPATH check: ldd failed for $elf" >&2
        exit 1
    }
    if grep -q 'not found' <<<"$ldd_out"; then
        echo "RUNPATH check: $elf misses a library:" >&2
        grep 'not found' <<<"$ldd_out" >&2
        exit 1
    fi
    if ! runpath_check "$appdir" "$appdir/usr/lib" "$share/bin/gpu" <<<"$ldd_out"; then
        echo "RUNPATH check: $elf has a bundled library outside the allowed AppDir roots" >&2
        exit 1
    fi
done
portable_check_caps "$appdir" "$max_glibc" "${EXMBO_MAX_GLIBCXX:-3.4.32}" "AppImage" || exit 1
portable_check_runpaths "$appdir" "AppImage" || exit 1
portable_check_closure "$appdir" "$appdir/usr/lib" "$appdir/usr/share/exmbo/bin/gpu" "AppImage" || exit 1

# The newest glibc symbol in the bundle is the oldest glibc players can have. The portable path
# is capped at 2.38 so the desktop AppImage and the Deck package are the same generation.
need=$(find "$appdir" -type f \( -name '*.so*' -o -perm -u+x \) -exec objdump -T {} + 2>/dev/null |
       grep -o 'GLIBC_2\.[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1 || true)  # objdump fails on scripts
if [[ $(printf '%s\n' "$need" "$max_glibc" | sort -V | tail -1) != "$max_glibc" ]]; then
    echo "The bundle needs glibc $need, newer than $max_glibc: use build-portable.sh (2.38) or set EXMBO_MAX_GLIBC" >&2
    exit 1
fi
echo "Minimum glibc: $need"

forbidden=$(find "$appdir" \( -iname eboot.bin -o -iname sce_module -o -iname sce_sys -o -iname savedata \
    -o -iname '*.pkg' -o -iname '*.sprx' -o -iname '*.prx' -o -iname exmbo.ini -o -iname settings.json \) -print)
if [[ -n $forbidden ]]; then
    echo "Package holds files that must not ship:" >&2
    echo "$forbidden" >&2
    exit 1
fi
# Fail closed on game-derived paths/blobs and development paths before the AppImage is built.
# This covers the legacy host path too; the portable runtime is already gated by build-portable.sh.
python3 -I packaging/release/asset-gate.py --mode release \
    --manifest packaging/release/game-asset-manifest.json "$appdir" || {
    echo 'AppImage failed the game-asset gate; not packaging' >&2
    exit 1
}
# Final AppDir entry points. They are pinned relative symlinks in the asset-gate manifest.
ln -sfn robot-vs-exmbo.png "$appdir/.DirIcon"
ln -sfn AppRun "$appdir/Robot-vs-exMBO"
# Second pass: check the exact final AppDir, including those links, before either artifact is
# made. The first pass above catches problems before appimagetool/tar work is spent.
python3 -I packaging/release/asset-gate.py --mode release \
    --manifest packaging/release/game-asset-manifest.json "$appdir" || {
    echo 'Final AppDir failed the game-asset gate; not packaging' >&2
    exit 1
}
# The AppImage assembles its own tree from the runtime, so a file the portable stage ships can
# still be missing here: rc11 shipped without data/maxiboost_env.json and the online module
# answered the game's get_env with a 404. Fail closed on the configuration and its attribution.
python3 -I packaging/linux/check_appimage_config.py --repo . "$appdir" || {
    echo 'AppImage is missing the title-service configuration; not packaging' >&2
    exit 1
}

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
# Written aside and moved over: replacing a running AppImage in place fails ("Text file busy").
# The asset name carries no "-linux-": every AppImage is Linux (AppImage catalog PR #13567). The
# updater matches the ".appimage" suffix, so the old name keeps updating (docs/updater-signing.md).
ARCH=x86_64 "$tool" --appimage-extract-and-run --runtime-file "$runtime" "$appdir" dist/Robot-vs-exMBO-x86_64.AppImage.new
mv -f dist/Robot-vs-exMBO-x86_64.AppImage.new dist/Robot-vs-exMBO-x86_64.AppImage
ls -lh dist/Robot-vs-exMBO-x86_64.AppImage
# The same folder as a tarball (RecompLauncher and Flatpak sandboxes install it without extracting
# an AppImage). It is portable: AppRun keeps the data in exmbo-data beside itself.
# The Robot-vs-exMBO -> AppRun entry point was created and gated above, before the AppImage.
tar -C "$(dirname -- "$appdir")" --transform "s,^$(basename -- "$appdir"),Robot-vs-exMBO-linux-x86_64," \
    -czf dist/Robot-vs-exMBO-linux-x86_64.tar.gz "$(basename -- "$appdir")"
ls -lh dist/Robot-vs-exMBO-linux-x86_64.tar.gz
