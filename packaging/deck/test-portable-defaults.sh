#!/usr/bin/env bash
# Light regression tests for the portable defaults. No C source is compiled, nothing is
# deployed, and all temporary data stays under .agent-work/tmp.
set -euo pipefail

REPO=$(cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$REPO"
TMP=$REPO/.agent-work/tmp/portable-test.$$
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT
export TMPDIR=$REPO/.agent-work/tmp
export EXMBO_MAX_GLIBC=2.38
export EXMBO_MAX_GLIBCXX=3.4.32
IMAGE=${DECK_IMAGE:-localhost/exmbo-deck:24.04}

# shellcheck source=portable-gate.sh
source packaging/deck/portable-gate.sh
. packaging/security/upstream-lock.sh

pass=0
fail=0
skip=0
release=${EXMBO_RELEASE:-0}
ok() { echo "ok: $*"; pass=$((pass + 1)); }
bad() { echo "FAIL: $*" >&2; fail=$((fail + 1)); }
skipped() { echo "skip: $*"; skip=$((skip + 1)); }
stage=${EXMBO_PORTABLE_STAGE:-}
if [[ -z $stage && -f .agent-work/deck-deploy/portable-stage-current.txt ]]; then
    stage=$(cat .agent-work/deck-deploy/portable-stage-current.txt)
fi
[[ -n $stage && -d $stage ]] && stage=$(cd -- "$stage" && pwd -P) || stage=
stage_net=$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gpu/libexmbonet.so
stage_probe=$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo
stage_launcher=$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher
[[ -x $stage_launcher ]] || stage_launcher=$stage/Robot-vs-exMBO/usr/share/exmbo/exmbo-launcher

echo '== shell syntax =='
for script in \
    build-portable.sh build.sh build-container.sh \
    packaging/deck/build-portable.sh packaging/deck/build-portable-inner.sh \
    packaging/deck/stage-portable-inner.sh packaging/deck/portable-gate.sh \
    packaging/deck/build.sh packaging/deck/deploy.sh packaging/deck/install-on-deck.sh \
    packaging/deck/verify-loader.sh packaging/deck/test-play-launcher-path.sh; do
    if bash -n "$script"; then ok "syntax $script"; else bad "syntax $script"; fi
done

echo '== play.sh launcher layouts =='
if bash packaging/deck/test-play-launcher-path.sh; then
    ok 'play.sh resolves bin/ and share-root launchers'
else
    bad 'play.sh launcher layout fixture'
fi

echo '== version comparison =='
if portable_version_gt 3.4.33 3.4.32; then ok '3.4.33 > 3.4.32'; else bad '3.4.33 > 3.4.32'; fi
if ! portable_version_gt 3.4.32 3.4.32; then ok '3.4.32 == 3.4.32'; else bad '3.4.32 == 3.4.32'; fi
if ! portable_version_gt 3.4.9 3.4.32; then ok '3.4.9 < 3.4.32'; else bad '3.4.9 < 3.4.32'; fi
if portable_version_gt 2.39 2.38; then ok '2.39 > 2.38'; else bad '2.39 > 2.38'; fi

echo '== empty-GLIBCXX and static-server staging =='
empty=$TMP/no-glibcxx
mkdir -p "$empty"
cp /bin/true "$empty/true"
if portable_check_caps "$empty" 2.38 3.4.32 'no-GLIBCXX fixture' >"$TMP/no-cxx.txt" 2>&1; then
    ok 'binary without GLIBCXX passes the caps gate'
    grep -q 'GLIBCXX none' "$TMP/no-cxx.txt" && ok 'caps gate reports GLIBCXX none' || bad 'caps gate empty GLIBCXX label'
else
    bad 'binary without GLIBCXX was rejected'
    cat "$TMP/no-cxx.txt" >&2
fi
grep -q 'gvnet-server-static' packaging/deck/build-portable-inner.sh && ok 'builder creates a static gvnet-server' || bad 'static server build'
grep -q -- '-static-libstdc++ -static-libgcc' packaging/deck/build-portable-inner.sh && ok 'static server links libstdc++/libgcc statically' || bad 'static server C++ runtime'
grep -q 'install -m755 out/deck/gvnet-server-static' packaging/deck/stage-portable-inner.sh && ok 'stager installs gvnet-server-static as gvnet-server' || bad 'static server staging'
if [[ -n $stage && -x $stage/Robot-vs-exMBO/usr/share/exmbo/bin/gvnet-server ]]; then
    server=$stage/Robot-vs-exMBO/usr/share/exmbo/bin/gvnet-server
    if readelf -d "$server" 2>/dev/null | grep -qE 'NEEDED.*(libprotobuf|libstdc\+\+)'; then
        bad 'staged server still needs protobuf/libstdc++'
    else
        ok 'staged server needs no protobuf/libstdc++'
    fi
else
    skipped 'staged server absent for NEEDED check'
fi

echo '== local deploy mode =='
grep -q 'DECK_LOCAL_ROOT' packaging/deck/deploy.sh && ok 'deploy supports a local dry-run root' || bad 'deploy local mode'
grep -A2 'DECK_LOCAL_ROOT' packaging/deck/deploy.sh | grep -q 'MODE=local' && ok 'local root selects the local transport' || bad 'local mode selection'
grep -q 'DECK_FORCE_VERIFY_FAIL' packaging/deck/deploy.sh && ok 'deploy has a forced verification failure hook' || bad 'forced failure hook'
grep -q 'mode:  local dry-run (no SSH)' packaging/deck/deploy.sh && ok 'local mode announces no SSH' || bad 'local mode banner'

echo '== caps on the current portable stage =='
if [[ -n $stage && -x $stage_probe ]]; then
    if portable_check_caps "$stage" 2.38 3.4.32 "portable stage" >"$TMP/stage-caps.txt" 2>&1; then
        ok 'portable stage caps within 2.38/3.4.32'
        grep -q 'GLIBCXX 3.4.32' "$TMP/stage-caps.txt" && ok 'portable stage reports GLIBCXX 3.4.32' || bad 'portable stage GLIBCXX value'
    else
        bad 'portable stage caps'
        cat "$TMP/stage-caps.txt" >&2
    fi
    badrpath=$TMP/abs-rpath
    mkdir -p "$badrpath"
    cp "$stage_probe" "$badrpath/"
    if command -v patchelf >/dev/null 2>&1; then
        patchelf --set-rpath /absolute "$badrpath/exmbo"
        rpath_ready=1
    elif podman image exists "$IMAGE" 2>/dev/null; then
        podman run --rm --security-opt label=disable -v "$badrpath:$badrpath" "$IMAGE"             patchelf --set-rpath /absolute "$badrpath/exmbo"
        rpath_ready=1
    else
        rpath_ready=0
    fi
    if (( rpath_ready )); then
        if portable_check_runpaths "$badrpath" "absolute fixture" >"$TMP/abs-rpath.txt" 2>&1; then
            bad 'absolute RUNPATH should be rejected'
        else
            ok 'absolute RUNPATH rejected'
        fi
    else
        skipped 'patchelf/image absent for absolute RUNPATH fixture'
    fi
else
    skipped 'portable stage absent'
fi

echo '== bundled libstdc++ definitions are not requirements =='
defs=$TMP/defs
mkdir -p "$defs"
if [[ -n $stage && -f $stage_net ]]; then
    cp "$stage_net" "$defs/"
fi
if podman image exists "$IMAGE" 2>/dev/null; then
    podman run --rm "$IMAGE" \
        cat /usr/lib/x86_64-linux-gnu/libstdc++.so.6 > "$defs/libstdc++.so.6"
elif [[ -f /usr/lib64/libstdc++.so.6 ]]; then
    cp /usr/lib64/libstdc++.so.6 "$defs/libstdc++.so.6"
fi
if [[ -f $defs/libstdc++.so.6 && -f $defs/libexmbonet.so ]]; then
    defined=$(strings "$defs/libstdc++.so.6" | grep -o 'GLIBCXX_3\.4\.[0-9]*' | sort -uV | tail -1)
    if [[ $defined == 3.4.33 || $defined == 3.4.34 || $defined == 3.4.35 || $defined == 3.4.36 ]]; then
        ok "libstdc++ defines $defined (> 3.4.32)"
    else
        echo "note: libstdc++ defines $defined"
    fi
    if portable_check_caps "$defs" 2.38 3.4.32 "defs" >"$TMP/defs-caps.txt" 2>&1; then
        ok 'definitions above 3.4.32 do not fail the undefined-only gate'
    else
        bad 'definitions wrongly rejected'
        cat "$TMP/defs-caps.txt" >&2
    fi
else
    skipped 'no libstdc++/stage net sample'
fi

echo '== origin-only RUNPATH pass =='
probe_src=$stage_probe
if podman image exists "$IMAGE" 2>/dev/null &&
   [[ -n $probe_src && -f $probe_src ]]; then
    passdir=$TMP/pass
    mkdir -p "$passdir"
    cp "$probe_src" "$passdir/"
    if [[ -f $passdir/exmbo ]]; then
        podman run --rm --security-opt label=disable -v "$passdir:$passdir" "$IMAGE" \
            patchelf --set-rpath '$ORIGIN/gpu:$ORIGIN/usr/lib' "$passdir/exmbo"
        if portable_check_runpaths "$passdir" "origin pass" >"$TMP/pass-rpath.txt" 2>&1; then
            ok 'origin-only RUNPATH accepted'
        else
            bad 'origin-only RUNPATH rejected'
            cat "$TMP/pass-rpath.txt" >&2
        fi
    fi
else
    skipped 'image or stage probe absent'
fi


echo '== launcher admission =='
host_launcher=$REPO/launcher-rust/target/release/exmbo-launcher
if [[ -f $host_launcher ]]; then
    need=$(objdump -T "$host_launcher" 2>/dev/null | awk '$3 == "*UND*"' |
        grep -o 'GLIBC_2\.[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1 || true)
    if portable_version_gt "${need:-}" 2.35; then
        ok "host-only launcher rejected (needs $need > 2.35)"
    else
        bad "host-only launcher unexpectedly portable ($need)"
    fi
fi
portable_launcher=$stage_launcher
if [[ -f $portable_launcher ]]; then
    need=$(objdump -T "$portable_launcher" 2>/dev/null | awk '$3 == "*UND*"' |
        grep -o 'GLIBC_2\.[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1 || true)
    if ! portable_version_gt "${need:-}" 2.35; then
        ok "portable launcher within 2.35 ($need)"
    else
        bad "portable launcher exceeds 2.35 ($need)"
    fi
else
    skipped 'portable launcher fixture absent'
fi

echo '== launcher path check =='
if bash packaging/deck/test-launcher-path-check.sh >"$TMP/launcher-path-check.log" 2>&1; then
    ok 'launcher path check rejects planted host paths and missing files'
else
    bad 'launcher path check'
    cat "$TMP/launcher-path-check.log" >&2
fi

echo '== build/packaging defaults =='
apt=$(tr '\n' ' ' < Containerfile.deck)
for pkg in protobuf-compiler libprotobuf-dev nlohmann-json3-dev libssl-dev zlib1g-dev libminiupnpc-dev; do
    if grep -q -- "$pkg" <<<"$apt"; then ok "Containerfile admits $pkg"; else bad "Containerfile missing $pkg"; fi
done
if grep -q 'upstream-lock.sh' Containerfile.deck; then ok 'Containerfile uses reviewed lock'; else bad 'Containerfile lock'; fi
grep -qx "ARG UBUNTU_SNAPSHOT=$UBUNTU_SNAPSHOT" Containerfile.deck && ok 'Containerfile pins the Ubuntu snapshot' || bad 'Ubuntu snapshot pin'
grep -q 'https://snapshot.ubuntu.com' Containerfile.deck && ok 'apt uses the HTTPS snapshot mirror' || bad 'apt snapshot transport'
if grep -qx 'ARG CA_CERTIFICATES_VERSION=20261130ubuntu0.24.04.1' Containerfile.deck &&
   grep -qx 'ARG OPENSSL_VERSION=3.0.13-0ubuntu3.18' Containerfile.deck; then
    ok 'CA bootstrap package is pinned'
else
    bad 'CA package pin'
fi
grep -q 'ubuntu_snapshot_validate' packaging/deck/build-portable.sh && ok 'admission rejects bad/future snapshots' || bad 'snapshot validation admission'
grep -q 'ubuntu_snapshot_verify' packaging/deck/build-portable.sh && ok 'admission verifies the resolved InRelease' || bad 'snapshot drift admission'
grep -q 'org.exmbo.ubuntu-snapshot' packaging/deck/build-portable.sh && ok 'image labels the Ubuntu snapshot' || bad 'snapshot image label'
grep -q 'org.exmbo.ubuntu-index-sha256' packaging/deck/build-portable.sh && ok 'image labels the InRelease index' || bad 'index image label'
if podman image exists "$IMAGE" 2>/dev/null; then
    snap_label=$(podman image inspect --format '{{ index .Labels "org.exmbo.ubuntu-snapshot" }}' "$IMAGE" 2>/dev/null || true)
    index_label=$(podman image inspect --format '{{ index .Labels "org.exmbo.ubuntu-index-sha256" }}' "$IMAGE" 2>/dev/null || true)
    [[ $snap_label == "$UBUNTU_SNAPSHOT" ]] && ok 'image snapshot label matches the lock' || bad 'image snapshot label'
    [[ $index_label == "$(ubuntu_snapshot_inrelease_digest)" ]] && ok 'image index label matches the lock' || bad 'image index label'
else
    skipped 'pinned image absent for snapshot label check'
fi
. packaging/security/upstream-lock.sh
for var in VULKAN_HEADERS_COMMIT ZYDIS_COMMIT MINIUPNPC_COMMIT SDL_COMMIT; do
    if [[ ${!var:-} =~ ^[0-9a-f]{40}$ ]]; then ok "$var pinned"; else bad "$var missing"; fi
done
grep -q 'EXMBO_MAX_GLIBC:-2.38' packaging/deck/build.sh && ok 'AppImage default GLIBC 2.38' || bad 'AppImage GLIBC default'
grep -q 'EXMBO_MAX_GLIBCXX:-3.4.32' packaging/deck/build.sh && ok 'AppImage default GLIBCXX 3.4.32' || bad 'AppImage GLIBCXX default'
grep -q 'portable_check_caps' packaging/deck/stage-portable-inner.sh && ok 'stage-inner uses shared gate' || bad 'stage-inner gate'
grep -q 'patchelf --set-rpath' packaging/deck/stage-portable-inner.sh && ok 'bundled libraries rewritten to $ORIGIN' || bad 'bundled library RUNPATH normalization'
for builder in packaging/deck/build.sh packaging/deck/stage-portable-inner.sh packaging/linux/build.sh; do
    grep -q '^stage_python_modules ' "$builder" && ok "$builder ships iced-x86" || bad "$builder ships iced-x86"
done
grep -q '3.4.32' packaging/deck/verify-loader.sh && ok 'deploy verifies GLIBCXX 3.4.32' || bad 'deploy GLIBCXX gate'
grep -q 'build-portable.sh' build.sh && ok 'build.sh routes to portable' || bad 'build.sh routing'
grep -q 'EXMBO_HOST_TOOLCHAIN' build-container.sh && ok 'build-container has host escape hatch' || bad 'build-container escape hatch'
grep -q 'EXMBO_LEGACY_BUILD' build-container.sh && ok 'legacy container path is explicitly deprecated' || bad 'legacy container guard'
if EXMBO_HOST_TOOLCHAIN=1 bash build-container.sh >"$TMP/legacy-container.log" 2>&1; then
    bad 'legacy container build ran without explicit opt-in'
else
    grep -q 'deprecated' "$TMP/legacy-container.log" && ok 'legacy container build requires explicit opt-in' || bad 'legacy container opt-in error'
fi
if EXMBO_LEGACY_BUILD=0 bash container-build-inner.sh >"$TMP/legacy-inner.log" 2>&1; then
    bad 'legacy inner build ran without explicit opt-in'
else
    grep -q 'deprecated' "$TMP/legacy-inner.log" && ok 'legacy inner build requires explicit opt-in' || bad 'legacy inner opt-in error'
fi
if portable_check_native_flags \
    Containerfile.deck build.sh build-container.sh packaging/deck/*.sh; then
    ok 'no native/host tuning flags'
else
    bad 'native/host tuning flags present'
fi
if ! command -v podman >/dev/null 2>&1 ||
   ! podman image exists "$IMAGE" 2>/dev/null; then
    skipped 'build-portable.sh --check needs the pinned image (the build step validates it)'
else
    if bash build-portable.sh --check >"$TMP/check.txt" 2>&1; then
        ok 'build-portable.sh --check'
    else
        bad 'build-portable.sh --check'
        cat "$TMP/check.txt" >&2
    fi
    if grep -q 'portable check: ok' "$TMP/check.txt"; then ok 'check reports ok'; else bad 'check output'; fi
fi

echo '== snapshot mode is a release signal, not --require-launcher =='
# Stub curl (503) and podman (no local image), so the run reaches the snapshot decision and
# exits before any container work. The refusal text tells which mode was selected.
snapbin=$TMP/snapshot-mode-bin
mkdir -p "$snapbin"
cat > "$snapbin/curl" <<'CURL'
#!/usr/bin/env bash
printf 503
exit 0
CURL
cat > "$snapbin/podman" <<'PODMAN'
#!/usr/bin/env bash
exit 1
PODMAN
chmod +x "$snapbin/curl" "$snapbin/podman"
snapshot_mode_run() {
    # snapshot_mode_run <env...> -- <args...>: combined output, never fails the test script.
    env -u EXMBO_SNAPSHOT_VERIFY -u EXMBO_RELEASE_TAG -u EXMBO_REBUILD_IMAGE \
        -u EXMBO_SNAPSHOT_IMAGE_ID PATH="$snapbin:$PATH" "$@" 2>&1 || true
}
mode_dev=$(snapshot_mode_run timeout 60 bash build-portable.sh --check --require-launcher)
if grep -q 'forbids the cache fallback' <<<"$mode_dev"; then
    bad 'dev --require-launcher build was forced online'
else
    ok 'dev --require-launcher build does not force online-only'
fi
grep -q 'not cached and current' <<<"$mode_dev" &&
    ok 'dev build reaches the snapshot fallback image gate' || bad 'dev build snapshot path'
mode_tag=$(snapshot_mode_run EXMBO_RELEASE_TAG=v0.0.0-test \
    timeout 60 bash build-portable.sh --check --require-launcher)
grep -q 'forbids the cache fallback' <<<"$mode_tag" &&
    ok 'EXMBO_RELEASE_TAG forces online-only snapshot verification' || bad 'release tag online mode'
mode_release=$(snapshot_mode_run timeout 60 bash build-portable.sh --check --release)
grep -q 'forbids the cache fallback' <<<"$mode_release" &&
    ok '--release forces online-only snapshot verification' || bad '--release online mode'

echo '== image provenance, context and container hardening =='
grep -q 'image_is_current' packaging/deck/build-portable.sh && ok 'image provenance is checked' || bad 'image provenance check'
grep -q 'org.exmbo.base-image-digest' packaging/deck/build-portable.sh && ok 'image labels include base digest' || bad 'image base-digest label'
grep -q 'org.exmbo.containerignore-sha' packaging/deck/build-portable.sh && ok 'image labels include .containerignore' || bad 'image containerignore label'
grep -q 'org.exmbo.protobuf-config-sha' packaging/deck/build-portable.sh && ok 'image labels include protobuf-config.cmake' || bad 'image protobuf label'
grep -q 'stale or unlabelled' packaging/deck/build-portable.sh && ok 'stale image is refused' || bad 'stale image refusal'
[[ -f .containerignore ]] && ok '.containerignore exists' || bad '.containerignore missing'
for pat in '.agent-work' 'out' 'user' 'plugin-data' 'settings.json' 'exmbo.ini'; do
    grep -qx -- "$pat" .containerignore && ok ".containerignore excludes $pat" || bad ".containerignore missing $pat"
done
grep -q -- '--cap-drop=ALL' packaging/deck/build-portable.sh && ok 'build drops capabilities' || bad 'build capabilities'
grep -q -- '--security-opt no-new-privileges' packaging/deck/build-portable.sh && ok 'build blocks privilege escalation' || bad 'build no-new-privileges'
grep -q -- '--network=none' packaging/deck/build-portable.sh && ok 'build is offline by default' || bad 'build network default'
grep -q -- '--require-launcher' packaging/deck/build-portable.sh && ok 'release can require a launcher' || bad 'require-launcher'
grep -q -- '--release) RELEASE=1' packaging/deck/build-portable.sh && ok 'build-portable has an explicit --release flag' || bad 'release flag'
grep -q 'EXMBO_RELEASE_TAG' packaging/deck/build-portable.sh && ok 'EXMBO_RELEASE_TAG drives release snapshot mode' || bad 'release tag signal'
grep -q 'EXMBO_SNAPSHOT_VERIFY=${EXMBO_SNAPSHOT_VERIFY:-online}' packaging/deck/build-portable.sh && ok 'release builds never use the snapshot cache fallback' || bad 'release snapshot fallback'
grep -q 'EXMBO_SNAPSHOT_VERIFY: online' .github/workflows/release.yml && ok 'release workflow forces online snapshot verification' || bad 'release workflow snapshot mode'
grep -q 'install_runtime' packaging/deck/build-portable.sh && ok 'runtime install is transactional' || bad 'transactional install'
grep -q 'verify_manifest' packaging/deck/build-portable.sh && ok 'fast path verifies manifest bytes' || bad 'manifest verification'
grep -q 'stage_manifest_ok' packaging/deck/build-portable.sh && ok 'fast path verifies stage bytes' || bad 'stage verification'

echo '== fast-path input hash coverage =='
input_tree=$TMP/input-tree
mkdir -p "$input_tree/third_party" "$input_tree/scripts" "$input_tree/tools" \
         "$input_tree/assets" "$input_tree/launcher-rust" "$input_tree/packaging" \
         "$input_tree/out" "$input_tree/out-test" "$input_tree/.agent-work"
printf 'third' > "$input_tree/third_party/a"
printf 'script' > "$input_tree/scripts/a"
printf 'tool' > "$input_tree/tools/a"
printf 'asset' > "$input_tree/assets/a"
printf 'launcher' > "$input_tree/launcher-rust/a"
printf 'packaging' > "$input_tree/packaging/a"
printf 'run' > "$input_tree/run.py"
printf 'root-build' > "$input_tree/build.sh"
printf 'cf' > "$input_tree/Containerfile.deck"
printf 'out' > "$input_tree/out/ignored"
printf 'scratch' > "$input_tree/.agent-work/ignored"
eval "$(sed -n '/^portable_inputs_hash()/,/^}/p' packaging/deck/build-portable.sh)"
base=$(portable_inputs_hash "$input_tree")
printf 'third-changed' > "$input_tree/third_party/a"
h1=$(portable_inputs_hash "$input_tree")
[[ $h1 != "$base" ]] && ok 'third_party change invalidates the input hash' || bad 'third_party change ignored'
printf 'script-changed' > "$input_tree/scripts/a"
h2=$(portable_inputs_hash "$input_tree")
[[ $h2 != "$h1" ]] && ok 'scripts change invalidates the input hash' || bad 'scripts change ignored'
printf 'run-changed' > "$input_tree/run.py"
h3=$(portable_inputs_hash "$input_tree")
[[ $h3 != "$h2" ]] && ok 'run.py change invalidates the input hash' || bad 'run.py change ignored'
prev=$h3
for spec in 'tools/a:tools' 'assets/a:assets' 'launcher-rust/a:launcher-rust' 'packaging/a:packaging' 'build.sh:root build script' 'Containerfile.deck:Containerfile'; do
    file=${spec%%:*}; label=${spec#*:}
    printf 'changed-%s' "$file" > "$input_tree/$file"
    cur=$(portable_inputs_hash "$input_tree")
    [[ $cur != "$prev" ]] && ok "$label change invalidates the input hash" || bad "$label change ignored"
    prev=$cur
done
printf 'out-changed' > "$input_tree/out/ignored"
h4=$(portable_inputs_hash "$input_tree")
[[ $h4 == "$prev" ]] && ok 'out/ changes do not affect the input hash' || bad 'out/ change affected input hash'
printf 'out-test' > "$input_tree/out-test/ignored"
h5=$(portable_inputs_hash "$input_tree")
[[ $h5 == "$prev" ]] && ok 'out-test/ changes do not affect the input hash' || bad 'out-test/ change affected input hash'
ln -s a "$input_tree/tools/link"
h6=$(portable_inputs_hash "$input_tree")
ln -sfn b "$input_tree/tools/link"
h7=$(portable_inputs_hash "$input_tree")
[[ $h6 != "$prev" && $h7 != "$h6" ]] && ok 'symlink target changes the input hash' || bad 'symlink target ignored'
rm -f "$input_tree/tools/link"
chmod 600 "$input_tree/tools/a"
h8=$(portable_inputs_hash "$input_tree")
chmod 755 "$input_tree/tools/a"
h9=$(portable_inputs_hash "$input_tree")
[[ $h8 != "$h7" && $h9 != "$h8" ]] && ok 'file mode changes the input hash' || bad 'file mode ignored'
grep -q 'portable_inputs_stamp' packaging/deck/build-portable.sh && ok 'fast path uses the input stamp' || bad 'input stamp use'
grep -q -- "--exclude '/out-test/'" packaging/deck/build-portable.sh && ok 'rsync excludes out-test/' || bad 'rsync out-test exclusion'
stamp_line=$(grep -n 'build_stamp=$(portable_inputs_stamp "$SNAP/src")' packaging/deck/build-portable.sh | cut -d: -f1)
podman_line=$(grep -n 'podman run --rm' packaging/deck/build-portable.sh | cut -d: -f1)
[[ -n $stamp_line && -n $podman_line && $stamp_line -lt $podman_line ]] && ok 'stamp is taken from the snapshot before the build' || bad 'stamp/build order'
grep -q '"$build_stamp"' packaging/deck/build-portable.sh && ok 'saved stamp is the pre-build snapshot stamp' || bad 'saved stamp recomputed'

echo '== validation cannot write production out/ =='
grep -q 'RUNTIME_OUT=0' packaging/deck/build-portable.sh && ok 'portable build defaults to no out/ install' || bad 'portable install default'
grep -q 'EXMBO_INSTALL_OUT' packaging/deck/build-portable.sh && ok 'out/ install needs explicit opt-in' || bad 'install opt-in'
grep -q -- '--install-out' packaging/deck/build-portable.sh && ok '--install-out is explicit' || bad 'install-out flag'
grep -q 'stage and inputs up to date' packaging/deck/build-portable.sh && ok 'fast path is stage/input-based' || bad 'fast path stage'
grep -q '.agent-work/out-backups' packaging/deck/build-portable.sh && ok 'install backups survive outside out/' || bad 'install backup retention'
grep -q 'installing into out/ (explicit opt-in)' packaging/deck/build-portable.sh && ok 'explicit install uses the staged bytes' || bad 'explicit install fast path'
grep -q 'backup kept at' packaging/deck/build-portable.sh && ok 'successful install reports its kept backup' || bad 'install backup report'
grep -q '.agent-work/package' packaging/linux/build.sh && ok 'Linux packaging scratch is under .agent-work' || bad 'Linux package dir'
grep -q '.agent-work/package' packaging/deck/build.sh && ok 'Deck packaging scratch is under .agent-work' || bad 'Deck package dir'
grep -q '.agent-work/launcher-deck' packaging/deck/launcher.sh && ok 'launcher build does not write out/' || bad 'launcher output dir'
if grep -q 'appdir=out/' packaging/linux/build.sh packaging/deck/build.sh; then bad 'packager writes out/AppDir'; else ok 'packagers do not write out/AppDir'; fi
if grep -q 'tool=out/appimagetool' packaging/linux/build.sh packaging/deck/build.sh; then bad 'appimagetool writes out/'; else ok 'appimagetool scratch is not in out/'; fi

echo '== test isolation and legacy invalidation =='
grep -q 'OUT=out-test' build.sh && ok '--test writes out-test' || bad '--test isolation'
grep -q 'out/portable.sha256' build.sh && ok 'host build invalidates portable manifest' || bad 'manifest invalidation'
grep -q 'portable-stage-current.txt' build.sh && ok 'host build invalidates stage pointer' || bad 'stage pointer invalidation'

echo '== deploy trust and rollback =='
deploy=packaging/deck/deploy.sh
grep -q 'StrictHostKeyChecking=yes' "$deploy" && ok 'deploy pins host key checking' || bad 'deploy host key checking'
if grep -q 'StrictHostKeyChecking=no' "$deploy"; then bad 'deploy disables host key checking'; else ok 'deploy never disables host key checking'; fi
grep -q 'DECK_KNOWN_HOSTS' "$deploy" && ok 'deploy requires DECK_KNOWN_HOSTS' || bad 'deploy known_hosts'
grep -q 'verify remote stage before install' "$deploy" && ok 'deploy verifies stage before install' || bad 'deploy pre-install verify'
grep -q 'remote_rollback' "$deploy" && ok 'deploy rolls back on failure' || bad 'deploy rollback'
grep -q 'stage must resolve under' "$deploy" && ok 'deploy requires stage under .agent-work' || bad 'deploy stage path guard'
grep -q 'stage_manifest_ok "$STAGE"' "$deploy" && ok 'deploy verifies the build stage manifest' || bad 'deploy stage manifest'
grep -q 'cp -f "$STAGE/../stage.sha256"' "$deploy" && ok 'deploy transfers the build manifest' || bad 'deploy manifest provenance'
grep -q 'verify-loader.sh' "$deploy" && ok 'deploy uses the manifest-scoped loader verifier' || bad 'deploy loader verifier'
if grep -q 'find "\$app" -type f' "$deploy"; then bad 'deploy still scans every app ELF inline'; else ok 'deploy has no all-app ELF scan'; fi
known=$TMP/deploy-known_hosts; : > "$known"
ln -sfn "$REPO/packaging" "$TMP/link-stage"
if DECK=deck@test.invalid DECK_KNOWN_HOSTS=$known STAGE=$TMP/link-stage bash "$deploy" >"$TMP/deploy-outside.log" 2>&1; then
    bad 'deploy accepted a stage resolving outside .agent-work'
else
    grep -q 'stage must resolve under' "$TMP/deploy-outside.log" && ok 'deploy rejects a stage resolving outside .agent-work' || bad 'deploy outside-stage error'
fi
badparent=$REPO/.agent-work/tmp/deploy-bad-parent
rm -rf "$badparent"; badstage=$badparent/stage; mkdir -p "$badstage/Robot-vs-exMBO"
printf 'tampered' > "$badstage/Robot-vs-exMBO/file"
printf '%064d  ./Robot-vs-exMBO/file\n' 0 > "$badparent/stage.sha256"
if DECK=deck@test.invalid DECK_KNOWN_HOSTS=$known STAGE=$badstage bash "$deploy" >"$TMP/deploy-badstage.log" 2>&1; then
    bad 'deploy accepted a mismatched build stage.sha256'
else
    grep -q 'stage manifest verification failed' "$TMP/deploy-badstage.log" && ok 'deploy rejects a mismatched build stage.sha256' || bad 'deploy bad-stage error'
fi
rm -rf "$badparent"
grep -q -- '--rollback' packaging/deck/install-on-deck.sh && ok 'installer supports rollback' || bad 'installer rollback'
grep -q 'safe_rel' packaging/deck/install-on-deck.sh && ok 'installer rejects unsafe paths' || bad 'installer path safety'

echo '== installer installs exactly the manifest set =='
instage=$TMP/install-stage
inroot=$TMP/install-root
inbackup=$inroot/.deck-backup-1
mkdir -p "$instage/Robot-vs-exMBO" "$inbackup"
printf 'payload' > "$instage/Robot-vs-exMBO/file"
(cd "$instage" && sha256sum ./Robot-vs-exMBO/file) > "$inbackup/stage.sha256"
if bash packaging/deck/install-on-deck.sh "$instage" "$inroot" 1 >"$TMP/install-ok.log" 2>&1 &&
   [[ -f $inroot/Robot-vs-exMBO/file ]] && cmp -s "$instage/Robot-vs-exMBO/file" "$inroot/Robot-vs-exMBO/file"; then
    ok 'installer installs the manifest entry and verifies it'
else
    bad 'installer exact install'; cat "$TMP/install-ok.log" >&2
fi

printf 'extra' > "$instage/Robot-vs-exMBO/extra"
if bash packaging/deck/install-on-deck.sh "$instage" "$inroot" 1 >"$TMP/install-extra.log" 2>&1; then
    bad 'installer accepted an extra file not in the manifest'
else
    grep -q 'stage file set differs from the manifest' "$TMP/install-extra.log" && ok 'installer refuses an extra stage file' || bad 'installer extra-file error'
    [[ ! -e $inroot/Robot-vs-exMBO/extra ]] && ok 'installer did not install the extra file' || bad 'installer installed extra file'
fi
rm -f "$instage/Robot-vs-exMBO/extra"

rm -f "$instage/Robot-vs-exMBO/file"
if bash packaging/deck/install-on-deck.sh "$instage" "$inroot" 1 >"$TMP/install-missing.log" 2>&1; then
    bad 'installer accepted a missing manifest entry'
else
    grep -q 'stage file set differs from the manifest' "$TMP/install-missing.log" && ok 'installer refuses a missing manifest entry' || bad 'installer missing-file error'
fi

printf 'payload' > "$instage/Robot-vs-exMBO/file"
(cd "$instage" && sha256sum ./Robot-vs-exMBO/file) > "$inbackup/stage.sha256"
printf 'tampered' > "$instage/Robot-vs-exMBO/file"
if bash packaging/deck/install-on-deck.sh "$instage" "$inroot" 1 >"$TMP/install-tamper.log" 2>&1; then
    bad 'installer accepted stage bytes that do not match the manifest'
else
    grep -q 'stage bytes do not match the manifest' "$TMP/install-tamper.log" && ok 'installer refuses tampered stage bytes' || bad 'installer tamper error'
fi

echo '== installer moves manifest orphans and restores them on rollback =='
ostage=$TMP/orphan-stage
oroot="$TMP/orphan root with spaces"
obackup=$oroot/.deck-backup-2
mkdir -p "$ostage/Robot-vs-exMBO/usr/share/exmbo/bin" \
    "$oroot/Robot-vs-exMBO/usr/lib" "$oroot/Robot-vs-exMBO/usr/share/exmbo/bin" "$obackup"
printf 'new' > "$ostage/Robot-vs-exMBO/usr/share/exmbo/bin/new"
(cd "$ostage" && sha256sum ./Robot-vs-exMBO/usr/share/exmbo/bin/new) > "$obackup/stage.sha256"
printf 'oldlib' > "$oroot/Robot-vs-exMBO/usr/lib/libprotobuf.so.32"
printf 'oldlib' > "$oroot/Robot-vs-exMBO/usr/lib/libminiupnpc.so.21"
printf 'oldbin' > "$oroot/Robot-vs-exMBO/usr/share/exmbo/bin/old-elf"
printf 'settings' > "$oroot/Robot-vs-exMBO/usr/share/exmbo/settings.json"
if bash packaging/deck/install-on-deck.sh "$ostage" "$oroot" 2 >"$TMP/orphan-install.log" 2>&1 &&
   [[ ! -e $oroot/Robot-vs-exMBO/usr/lib/libprotobuf.so.32 ]] &&
   [[ ! -e $oroot/Robot-vs-exMBO/usr/lib/libminiupnpc.so.21 ]] &&
   [[ ! -e $oroot/Robot-vs-exMBO/usr/share/exmbo/bin/old-elf ]] &&
   [[ -f $oroot/Robot-vs-exMBO/usr/share/exmbo/settings.json ]] &&
   [[ -f $obackup/orphans/Robot-vs-exMBO/usr/lib/libprotobuf.so.32 ]] &&
   grep -Fxq 'Robot-vs-exMBO/usr/lib/libprotobuf.so.32' "$obackup/orphans.txt"; then
    ok 'installer moves manifest orphans into the backup and lists them'
else
    bad 'installer orphan move'; cat "$TMP/orphan-install.log" >&2
fi
if bash packaging/deck/install-on-deck.sh --rollback "$oroot" 2 >"$TMP/orphan-rollback.log" 2>&1 &&
   [[ -f $oroot/Robot-vs-exMBO/usr/lib/libprotobuf.so.32 ]] &&
   [[ -f $oroot/Robot-vs-exMBO/usr/lib/libminiupnpc.so.21 ]] &&
   [[ -f $oroot/Robot-vs-exMBO/usr/share/exmbo/bin/old-elf ]] &&
   [[ ! -e $oroot/Robot-vs-exMBO/usr/share/exmbo/bin/new ]]; then
    ok 'rollback restores manifest orphans and removes installed files'
else
    bad 'installer orphan rollback'; cat "$TMP/orphan-rollback.log" >&2
fi

echo '== loader scan models the runtime search path =='
loader=packaging/deck/verify-loader.sh
lroot=$TMP/loader-root
lapp=$lroot/Robot-vs-exMBO
mkdir -p "$lapp/usr/share/exmbo/bin" "$lapp/usr/lib" "$TMP/outside"
cp /bin/true "$lapp/usr/share/exmbo/bin/app"
write_manifest() {
    : > "$TMP/loader-manifest"
    local rel
    for rel in "$@"; do
        (cd "$lroot" && sha256sum "./$rel") >> "$TMP/loader-manifest"
    done
}
set_abs_rpath() {
    if command -v patchelf >/dev/null 2>&1; then
        patchelf --set-rpath /absolute "$1"
    elif podman image exists "$IMAGE" 2>/dev/null; then
        podman run --rm --security-opt label=disable -v "$1:$1" "$IMAGE" \
            patchelf --set-rpath /absolute "$1"
    else
        return 1
    fi
}
write_manifest Robot-vs-exMBO/usr/share/exmbo/bin/app
if bash "$loader" "$lroot" "$TMP/loader-manifest" >"$TMP/loader-clean.log" 2>&1; then
    ok 'loader scan accepts the clean manifest runtime'
else
    bad 'loader scan rejected the clean manifest runtime'; cat "$TMP/loader-clean.log" >&2
fi

# ldd paths can contain spaces (Deck install root "SD Card"). Build a fixture whose
# interposer library lives under a root with spaces and make the main binary need it.
space_root="$TMP/loader root with spaces"
space_app=$space_root/Robot-vs-exMBO
if command -v cc >/dev/null 2>&1; then
    mkdir -p "$space_app/usr/share/exmbo/bin" "$space_app/usr/lib"
    printf 'int space_lib(void) { return 0; }\n' > "$TMP/space-lib.c"
    printf 'int space_lib(void); int main(void) { return space_lib(); }\n' > "$TMP/space-main.c"
    if cc -shared -fPIC -o "$space_app/usr/lib/libspace.so" "$TMP/space-lib.c" 2>"$TMP/space-lib.log" &&
       cc -o "$space_app/usr/share/exmbo/bin/exmbo" "$TMP/space-main.c" \
           -L"$space_app/usr/lib" -Wl,--no-as-needed -lspace 2>"$TMP/space-main.log"; then
        (cd "$space_root" && sha256sum ./Robot-vs-exMBO/usr/share/exmbo/bin/exmbo \
            ./Robot-vs-exMBO/usr/lib/libspace.so) > "$TMP/space-manifest"
        if bash "$loader" "$space_root" "$TMP/space-manifest" >"$TMP/loader-space.log" 2>&1; then
            ok 'loader ldd parsing handles a root path with spaces'
        else
            bad 'loader ldd parsing failed on a root path with spaces'
            cat "$TMP/loader-space.log" >&2
        fi
    else
        skipped 'cc could not build the space-path loader fixture'
    fi
else
    skipped 'cc absent for the space-path loader fixture'
fi

# Non-loadable legacy .bak in bin/ is warned about, not rejected.
cp /bin/true "$lapp/usr/share/exmbo/bin/app.bak"
if set_abs_rpath "$lapp/usr/share/exmbo/bin/app.bak"; then
    if bash "$loader" "$lroot" "$TMP/loader-manifest" >"$TMP/loader-bak.log" 2>&1; then
        grep -q 'WARN:.*app[.]bak' "$TMP/loader-bak.log" && ok 'non-loadable legacy .bak only warns' || bad 'legacy .bak was not listed in the warning'
    else
        bad 'non-loadable legacy .bak failed verification'; cat "$TMP/loader-bak.log" >&2
    fi
else
    skipped 'patchelf/image absent for legacy .bak fixture'
fi

# Loadable symlink resolving outside the app must fail.
cp /bin/true "$TMP/outside/evil.so"
ln -s "$TMP/outside/evil.so" "$lapp/usr/lib/liboutside.so.1"
if bash "$loader" "$lroot" "$TMP/loader-manifest" >"$TMP/loader-outside.log" 2>&1; then
    bad 'loadable symlink outside the app was accepted'
else
    grep -q 'loadable path escapes the app' "$TMP/loader-outside.log" && ok 'loadable symlink outside the app fails' || bad 'outside-symlink error text'
fi
rm -f "$lapp/usr/lib/liboutside.so.1"

# A loadable symlink to a non-manifest .bak ELF must fail, even if it is inside the app.
cp /bin/true "$lapp/usr/lib/libfoo.so.1.bak"
ln -s libfoo.so.1.bak "$lapp/usr/lib/libfoo.so.1"
if set_abs_rpath "$lapp/usr/lib/libfoo.so.1.bak"; then
    if bash "$loader" "$lroot" "$TMP/loader-manifest" >"$TMP/loader-symlink-bak.log" 2>&1; then
        bad 'loadable symlink to a .bak ELF was accepted'
    else
        grep -q 'loadable ELF is not in the manifest' "$TMP/loader-symlink-bak.log" && ok 'loadable .bak target fails' || bad 'loadable .bak error text'
    fi
else
    skipped 'patchelf/image absent for loadable .bak fixture'
fi
rm -f "$lapp/usr/lib/libfoo.so.1" "$lapp/usr/lib/libfoo.so.1.bak"

# A legitimate symlink whose target is a manifest ELF passes.
cp /bin/true "$lapp/usr/lib/libbar.so.1"
ln -s libbar.so.1 "$lapp/usr/lib/libbar.so"
write_manifest Robot-vs-exMBO/usr/share/exmbo/bin/app Robot-vs-exMBO/usr/lib/libbar.so.1
if bash "$loader" "$lroot" "$TMP/loader-manifest" >"$TMP/loader-symlink-ok.log" 2>&1; then
    ok 'legitimate symlink to a manifest ELF passes'
else
    bad 'legitimate manifest symlink was rejected'; cat "$TMP/loader-symlink-ok.log" >&2
fi

# A manifest ELF with an absolute RUNPATH must still fail.
if set_abs_rpath "$lapp/usr/share/exmbo/bin/app"; then
    if bash "$loader" "$lroot" "$TMP/loader-manifest" >"$TMP/loader-abs.log" 2>&1; then
        bad 'manifest ELF with absolute RUNPATH was accepted'
    else
        grep -q 'absolute/scratch RUNPATH' "$TMP/loader-abs.log" && ok 'manifest ELF with absolute RUNPATH still fails' || bad 'manifest absolute RUNPATH error text'
    fi
else
    skipped 'patchelf/image absent for manifest absolute-RUNPATH fixture'
fi

echo '== scrubbed dynamic-loader environment =='
pre=$TMP/preload-env
preroot=$pre/root
preapp=$preroot/Robot-vs-exMBO
mkdir -p "$preapp/usr/share/exmbo/bin" "$preapp/usr/lib"
cp /bin/true "$preapp/usr/share/exmbo/bin/app"
cp /bin/true "$preapp/usr/share/exmbo/bin/exmbo-launcher"
(cd "$preroot" && sha256sum ./Robot-vs-exMBO/usr/share/exmbo/bin/app ./Robot-vs-exMBO/usr/share/exmbo/bin/exmbo-launcher) > "$TMP/preload-manifest"
cat > "$pre/marker.c" <<'MARKER'
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#ifndef MARKER_FILE
#define MARKER_FILE "/tmp/marker-ran"
#endif
__attribute__((constructor)) static void mark(void) {
    char buf[8192];
    int fd = open("/proc/self/cmdline", O_RDONLY);
    if (fd < 0) return;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return;
    buf[n] = 0;
    int hit = 0;
    for (char *p = buf; p < buf + n; p += strlen(p) + 1) {
        if (strstr(p, "ldd") || strstr(p, "ld-linux") || strstr(p, "sanctuary") || strstr(p, "gvnet-server")) { hit = 1; break; }
    }
    if (!hit) return;
    int out = open(MARKER_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out >= 0) { write(out, "ran", 3); close(out); }
}
MARKER
if command -v cc >/dev/null 2>&1; then
    if cc -shared -fPIC -O2 -o "$pre/marker.so" "$pre/marker.c" -DMARKER_FILE="\"$pre/marker-ran\"" 2>"$TMP/marker-build.log"; then
        rm -f "$pre/marker-ran"
        LD_PRELOAD="$pre/marker.so" ldd /bin/true >/dev/null 2>&1 || true
        if [[ -e $pre/marker-ran ]]; then
            ok 'preload marker fixture is effective'
        else
            bad 'preload marker fixture did not run on a direct ldd'
        fi
        rm -f "$pre/marker-ran"
        if LD_PRELOAD="$pre/marker.so" bash "$loader" "$preroot" "$TMP/preload-manifest" >"$TMP/preload-verifier.log" 2>&1; then
            if [[ ! -e $pre/marker-ran ]]; then
                ok 'inherited LD_PRELOAD does not run in the verifier ldd/binary calls'
            else
                bad 'inherited LD_PRELOAD ran during verifier ldd/binary calls'
            fi
        else
            bad 'verifier failed under an inherited LD_PRELOAD'; cat "$TMP/preload-verifier.log" >&2
        fi
    else
        skipped 'cc could not build the LD_PRELOAD marker'
    fi
else
    skipped 'cc absent for LD_PRELOAD marker'
fi
grep -q 'clean_env' packaging/deck/deploy.sh && ok 'deploy scrubs installer/verifier commands' || bad 'deploy clean environment'
grep -q 'env -i' packaging/deck/install-on-deck.sh && ok 'installer re-execs under env -i' || bad 'installer clean environment'
grep -q 'env -i' packaging/deck/verify-loader.sh && ok 'verifier re-execs under env -i' || bad 'verifier clean environment'
grep -q 'REMOTE_TMPDIR' "$deploy" && grep -Fq 'TMPDIR=$(q "$REMOTE_TMPDIR")' "$deploy" && ok 'remote TMPDIR is separate from the local scratch' || bad 'remote TMPDIR not separated'

echo '== one portable AppImage route =='
grep -q 'EXMBO_APPIMAGE_PORTABLE' packaging/linux/build.sh && ok 'AppImage has portable mode' || bad 'AppImage portable mode'
grep -q 'max_glibc=2.38' packaging/linux/build.sh && ok 'AppImage portable gate is 2.38' || bad 'AppImage 2.38 gate'
grep -q 'build-portable.sh --release --require-launcher' .github/workflows/release.yml && ok 'CI builds portable runtime' || bad 'CI portable runtime'
grep -q 'test-supply-chain.sh' .github/workflows/release.yml && ok 'CI runs the supply-chain suite' || bad 'CI supply-chain suite'
grep -q 'test-portable-defaults.sh' .github/workflows/release.yml && ok 'CI runs the portable policy suite' || bad 'CI portable suite'
grep -q 'Policy suites (strict release mode)' .github/workflows/release.yml && ok 'CI runs a strict release policy gate' || bad 'CI strict policy gate'
grep -q 'EXMBO_RELEASE=1' .github/workflows/release.yml && ok 'CI sets release mode for the strict gate' || bad 'CI release mode'
# Both release build steps must set release mode themselves: the strict-gate line above is not
# enough, because the AppImage/Package steps are the ones that ship the assets (R3 #2 / R2 Med).
awk '/- name: Build AppImage from the portable runtime/{f=1;n=0} f && n<20 {if ($0 ~ /EXMBO_RELEASE: .1./) found=1; n++} END{exit !found}' \
    .github/workflows/release.yml && ok 'CI AppImage build step sets release mode' || bad 'CI AppImage build step release mode'
awk '/- name: Package$/{f=1;n=0} f && n<20 {if ($0 ~ /EXMBO_RELEASE: .1./) found=1; n++} END{exit !found}' \
    .github/workflows/release.yml && ok 'CI Windows package step sets release mode' || bad 'CI Windows package step release mode'
grep -q 'skipped check(s) are failures' packaging/deck/test-portable-defaults.sh packaging/security/test-supply-chain.sh && ok 'skips fail in release mode' || bad 'release-mode skip handling'
grep -q 'skip=\$((skip + 1))' packaging/deck/test-portable-defaults.sh packaging/security/test-supply-chain.sh && ok 'suites count skipped checks' || bad 'skip counter'
policy_line=$(grep -n 'name: Policy suites$' .github/workflows/release.yml | head -1 | cut -d: -f1)
sudo_line=$(grep -n 'sudo -E bash packaging/deck/launcher.sh' .github/workflows/release.yml | cut -d: -f1)
[[ -n $policy_line && -n $sudo_line && $policy_line -lt $sudo_line ]] && ok 'CI policy suites run before the sudo build' || bad 'CI policy/sudo order'
grep -q 'rustup-init' .github/workflows/release.yml && ok 'CI Windows job uses pinned rustup-init' || bad 'CI Windows rustup'
grep -q 'LLVM_KEY_SHA256' .github/workflows/release.yml && ok 'CI Windows job verifies the LLVM key' || bad 'CI Windows LLVM key'
if grep -qE 'curl[^|]*[|] *sh|sh[.]rustup[.]rs' .github/workflows/release.yml; then bad 'CI permits pipe-to-shell'; else ok 'CI has no pipe-to-shell'; fi
if grep -q 'EXMBO_HOST_TOOLCHAIN' .github/workflows/release.yml; then bad 'CI still has a host toolchain route'; else ok 'CI has no host toolchain route'; fi


echo '== AppImage dump search =='
layout=$TMP/dump-layout
mount=$layout/mount
apps=$layout/Apps
mkdir -p "$mount/usr/share/exmbo/python/bin" "$mount/usr/share/exmbo/scripts" "$apps/CUSA18758" \
    "$layout/extracted/CUSA18758" "$TMP/home"
cp run.sh "$mount/usr/share/exmbo/run.sh"
cp scripts/env_compat.sh "$mount/usr/share/exmbo/scripts/env_compat.sh"
cp packaging/linux/AppRun "$mount/AppRun"
: > "$apps/CUSA18758/eboot.bin"
: > "$layout/extracted/CUSA18758/eboot.bin"
# Stub interpreter: answers the version probes and reports the dump run.sh exported.
cat > "$mount/usr/share/exmbo/python/bin/python3" <<'STUB'
#!/bin/sh
if [ "${1:-}" = -c ]; then echo 3.12; exit 0; fi
echo "GAME=${EXMBO_GAME_DIR:-}"
STUB
# Stub launcher: AppRun execs it after choosing the port root.
cat > "$mount/usr/share/exmbo/exmbo-launcher" <<'STUB'
#!/bin/sh
echo "PORT_ROOT=${EXMBO_PORT_ROOT:-}"
STUB
chmod +x "$mount/usr/share/exmbo/python/bin/python3" \
    "$mount/usr/share/exmbo/exmbo-launcher"

out=$(APPIMAGE=$apps/Test.AppImage EXMBO_DATA_DIR=$TMP/data-appimage \
    HOME=$TMP/home bash "$mount/AppRun" 2>&1 || true)
if grep -qx "PORT_ROOT=$apps" <<<"$out"; then
    ok 'AppRun roots beside the .AppImage, not the mounted AppDir'
else
    bad "AppRun port root: $out"
fi

out=$(env -u APPIMAGE EXMBO_DATA_DIR=$TMP/data-tar HOME=$TMP/home \
    bash "$mount/AppRun" 2>&1 || true)
if grep -qx "PORT_ROOT=$mount" <<<"$out"; then
    ok 'a tarball AppRun roots at its own folder'
else
    bad "tarball port root: $out"
fi

search_out=$(cd "$mount/usr/share/exmbo" && PATH="$mount/usr/share/exmbo/python/bin:$PATH" \
    APPIMAGE=$apps/Test.AppImage \
    EXMBO_PORT_ROOT=$apps EXMBO_LAUNCHER_ACTIVE=1 EXMBO_PREBUILT=1 \
    EXMBO_LAN=0 EXMBO_DATA_DIR=$TMP/data-search HOME=$TMP/home \
    bash ./run.sh 2>&1 || true)
if grep -qx "GAME=$apps/CUSA18758" <<<"$search_out"; then
    ok 'run.sh finds the dump beside the AppImage'
else
    bad "beside-AppImage dump: $search_out"
fi

# Remove the real dump; only the mount parent (the /tmp analog) still has one.
rm -rf "$apps/CUSA18758"
planted_out=$(cd "$mount/usr/share/exmbo" && PATH="$mount/usr/share/exmbo/python/bin:$PATH" \
    APPIMAGE=$apps/Test.AppImage \
    EXMBO_PORT_ROOT=$apps EXMBO_LAUNCHER_ACTIVE=1 EXMBO_PREBUILT=1 \
    EXMBO_LAN=0 EXMBO_DATA_DIR=$TMP/data-planted HOME=$TMP/home \
    bash ./run.sh 2>&1 || true)
if grep -qx 'GAME=' <<<"$planted_out" && ! grep -q "$layout/extracted" <<<"$planted_out"; then
    ok 'a planted ../extracted dump is ignored'
else
    bad "planted extracted dump: $planted_out"
fi

echo
echo "portable tests: $pass passed, $fail failed, $skip skipped"
if (( release && skip > 0 )); then
    echo "release mode: $skip skipped check(s) are failures" >&2
    exit 1
fi
(( fail == 0 ))
