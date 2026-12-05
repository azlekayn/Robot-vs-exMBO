#!/usr/bin/env bash
# Offline regression tests for the reviewed supply-chain lock and portable closure gates.
set -euo pipefail

REPO=$(cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$REPO"
TMP=$REPO/.agent-work/tmp/supply-chain-test.$$
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT
export TMPDIR=$REPO/.agent-work/tmp

. packaging/security/upstream-lock.sh
. packaging/security/fetch-verified.sh
. packaging/deck/portable-gate.sh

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
stage_probe=$stage/Robot-vs-exMBO/usr/share/exmbo/bin/exmbo

# Fake curl writes a known payload to the -o destination and records that it was called.
mkdir -p "$TMP/bin"
cat > "$TMP/bin/curl" <<'EOF'
#!/usr/bin/env bash
out=
while (( $# )); do
    case $1 in
    -o) out=$2; shift 2 ;;
    *) shift ;;
    esac
done
if [[ $out == - ]]; then
    printf 'payload'
else
    printf 'payload' > "$out"
fi
printf 'called\n' > "$FAKE_CURL_MARKER"
exit 0
EOF
chmod +x "$TMP/bin/curl"
export PATH=$TMP/bin:$PATH
export FAKE_CURL_MARKER=$TMP/curl.called

echo '== fetch-verified fail closed =='
rm -f "$FAKE_CURL_MARKER" "$TMP/missing"
if fetch_verified https://example.invalid/artifact "" "$TMP/missing" "missing" 2>"$TMP/missing.err"; then
    bad 'missing digest accepted'
else
    ok 'missing digest rejected'
fi
[[ ! -e $TMP/missing && ! -e $FAKE_CURL_MARKER ]] && ok 'missing digest rejected before fetch' || bad 'missing digest fetched bytes'
grep -q 'missing or invalid pinned SHA-256' "$TMP/missing.err" && ok 'missing digest error is explicit' || bad 'missing digest error'

rm -f "$FAKE_CURL_MARKER" "$TMP/mismatch"
zeros=0000000000000000000000000000000000000000000000000000000000000000
if fetch_verified https://example.invalid/artifact "$zeros" "$TMP/mismatch" "mismatch" 2>"$TMP/mismatch.err"; then
    bad 'mismatched digest accepted'
else
    ok 'mismatched digest rejected'
fi
[[ ! -e $TMP/mismatch ]] && ok 'mismatch destination not created' || bad 'mismatch destination created'
compgen -G "$TMP/mismatch.part.*" >/dev/null && bad 'mismatch left a partial file' || ok 'mismatch removed partial file'

rm -f "$FAKE_CURL_MARKER" "$TMP/good"
good_sha=$(printf 'payload' | sha256sum | awk '{print $1}')
if fetch_verified https://example.invalid/artifact "$good_sha" "$TMP/good" "good" >/dev/null; then
    [[ $(cat "$TMP/good") == payload ]] && ok 'matching digest accepted' || bad 'matching payload'
else
    bad 'matching digest rejected'
fi

rm -f "$FAKE_CURL_MARKER" "$TMP/http"
if fetch_verified "http://example.invalid/artifact" "$good_sha" "$TMP/http" "http" 2>/dev/null; then
    bad 'HTTP URL accepted'
else
    ok 'HTTP URL rejected'
fi
[[ ! -e $FAKE_CURL_MARKER ]] && ok 'HTTP rejected before fetch' || bad 'HTTP fetched bytes'

rm -f "$FAKE_CURL_MARKER" "$TMP/cap"
if FETCH_MAX_BYTES=4 fetch_verified https://example.invalid/artifact "$good_sha" "$TMP/cap" "cap" 2>"$TMP/cap.err"; then
    bad 'oversized stream accepted'
else
    ok 'oversized stream rejected by hard cap'
fi
[[ ! -e $TMP/cap ]] && ok 'oversized stream left no destination' || bad 'oversized stream destination'
grep -q 'stream cap' "$TMP/cap.err" && ok 'oversized stream error names the cap' || bad 'oversized stream error'

echo '== manifest integrity =='
manifest_dir=$TMP/manifest
mkdir -p "$manifest_dir"
printf 'payload' > "$manifest_dir/file"
(cd "$manifest_dir" && sha256sum file) > "$TMP/runtime.sha256"
if verify_manifest "$manifest_dir" "$TMP/runtime.sha256" runtime >/dev/null; then
    ok 'matching manifest accepted'
else
    bad 'matching manifest rejected'
fi
printf 'tampered' > "$manifest_dir/file"
if verify_manifest "$manifest_dir" "$TMP/runtime.sha256" runtime 2>"$TMP/tamper.err"; then
    bad 'tampered runtime accepted'
else
    ok 'tampered runtime rejected'
fi
grep -qE 'verification failed|FAILED' "$TMP/tamper.err" && ok 'tamper error names the failure' || bad 'tamper error'
rm -f "$manifest_dir/file"
if verify_manifest "$manifest_dir" "$TMP/runtime.sha256" runtime 2>/dev/null; then
    bad 'missing runtime file accepted'
else
    ok 'missing runtime file rejected'
fi

stage_dir=$TMP/stage
mkdir -p "$stage_dir/Robot-vs-exMBO"
printf 'staged' > "$stage_dir/Robot-vs-exMBO/file"
(cd "$stage_dir" && find . -type f -print0 | sort -z | xargs -0 sha256sum) > "$TMP/stage.sha256"
if stage_manifest_ok "$stage_dir"; then ok 'matching stage accepted'; else bad 'matching stage rejected'; fi
printf 'tampered' > "$stage_dir/Robot-vs-exMBO/file"
if stage_manifest_ok "$stage_dir" 2>/dev/null; then bad 'tampered stage accepted'; else ok 'tampered stage rejected'; fi
if git_fetch_commit https://example.invalid "$(printf 'a%.0s' {1..40})" / 2>/dev/null; then
    bad 'unsafe git fetch directory accepted'
else
    ok 'unsafe git fetch directory rejected'
fi

echo '== lock shape =='
for var in UBUNTU_24_04_DIGEST RUST_BOOKWORM_DIGEST APPIMAGETOOL_SHA256 RUSTUP_INIT_SHA256 \
           LLVM_KEY_SHA256 VMA_HEADER_SHA256; do
    val=${!var}
    [[ $val =~ ^sha256:[0-9a-f]{64}$ || $val =~ ^[0-9a-f]{64}$ ]] && ok "$var pinned" || bad "$var not pinned"
done
for var in SDL_COMMIT ROBIN_MAP_COMMIT VULKAN_HEADERS_COMMIT ZYDIS_COMMIT MINIUPNPC_COMMIT \
           VMA_COMMIT ACTION_CHECKOUT_COMMIT ACTION_UPLOAD_ARTIFACT_COMMIT ACTION_DOWNLOAD_ARTIFACT_COMMIT; do
    val=${!var}
    [[ $val =~ ^[0-9a-f]{40}$ ]] && ok "$var is a full commit" || bad "$var is not a full commit"
done
[[ $LLVM_KEY_FINGERPRINT =~ ^[0-9A-F]{40}$ ]] && ok 'LLVM key fingerprint set' || bad 'LLVM fingerprint'

echo '== reviewed values (independent fetch) =='
[[ $UBUNTU_24_04_DIGEST == sha256:562111b88caa79c71391c0c4d3c2114a7d5c35915c20561fd893cb1e07929e6b ]] && ok 'Ubuntu digest matches reviewed value' || bad 'Ubuntu digest changed'
[[ $RUST_BOOKWORM_DIGEST == sha256:49b7b30d7c9511319995d1d5f6ad7a1859588064d6d8cb67dac487c548d71d86 ]] && ok 'Rust bookworm digest matches reviewed value' || bad 'Rust bookworm digest changed'
[[ $APPIMAGETOOL_SHA256 == ed4ce84f0d9caff66f50bcca6ff6f35aae54ce8135408b3fa33abfc3cb384eb0 ]] && ok 'appimagetool hash matches reviewed value' || bad 'appimagetool hash changed'
[[ $TYPE2_RUNTIME_VERSION == 20251108 ]] && ok 'type2 runtime version matches reviewed value' || bad 'type2 runtime version changed'
[[ $TYPE2_RUNTIME_SHA256 == 2fca8b443c92510f1483a883f60061ad09b46b978b2631c807cd873a47ec260d ]] && ok 'type2 runtime hash matches reviewed value' || bad 'type2 runtime hash changed'
[[ $RUSTUP_INIT_SHA256 == b1c8cb14e30889e7e2999e6b69e62d9e9b9ffc0f4df8180564d306d9680e6c55 ]] && ok 'rustup-init hash matches reviewed value' || bad 'rustup-init hash changed'
[[ $VMA_HEADER_SHA256 == f063056705f2cd0ddd8d9da034f673b09814ca96aa45a958e9e687bf9f3fed15 ]] && ok 'VMA header hash matches reviewed value' || bad 'VMA header hash changed'
[[ $LLVM_KEY_SHA256 == 8b2a587ffd672c4687e7581dad4b2f6c1bb2ad6b480cd9771ba2ff48e0b8c75d ]] && ok 'LLVM key hash matches reviewed value' || bad 'LLVM key hash changed'
[[ $SDL_COMMIT == f00dc919ca35b9756316e86c4777392de442f9b2 ]] && ok 'SDL commit matches reviewed value' || bad 'SDL commit changed'
[[ $ZYDIS_COMMIT == a2278f1d254e492f6a6b39f6cb5d1f5d515659dc ]] && ok 'Zydis commit matches reviewed value' || bad 'Zydis commit changed'

echo '== Ubuntu snapshot pin =='
[[ $UBUNTU_SNAPSHOT == 20261202T231506Z ]] && ok 'Ubuntu snapshot matches reviewed past value' || bad 'Ubuntu snapshot changed'
if ubuntu_snapshot_validate; then ok 'Ubuntu snapshot validates'; else bad 'Ubuntu snapshot validation'; fi
if UBUNTU_SNAPSHOT=29990101T000000Z ubuntu_snapshot_validate 2>/dev/null; then
    bad 'future Ubuntu snapshot accepted'
else
    ok 'future Ubuntu snapshot rejected'
fi
for _snapkind in INRELEASE PACKAGES; do
    while IFS=' ' read -r _snapsuite _ _snapcomp _snaphash; do
        [[ $_snaphash =~ ^[0-9a-f]{64}$ ]] && ok "$_snapkind $_snapsuite ${_snapcomp:-index} hash recorded" ||
            bad "$_snapkind $_snapsuite ${_snapcomp:-index} hash missing"
    done < <(ubuntu_snapshot_index_lines "$_snapkind")
done
[[ $(ubuntu_snapshot_inrelease_digest) == 82c8f74b260e6c89c4baaf51f9ae4d0b5479cbe7feb9cc0ffa69d8533a08e92d ]] &&
    ok 'Ubuntu InRelease digest matches reviewed value' || bad 'Ubuntu InRelease digest changed'
[[ $(ubuntu_snapshot_packages_digest) == 773a3f39297049ed8f421883cb931d510f573078f82cc9930c28712612a8320f ]] &&
    ok 'Ubuntu Packages digest matches reviewed value' || bad 'Ubuntu Packages digest changed'
grep -qx "ARG UBUNTU_SNAPSHOT=$UBUNTU_SNAPSHOT" Containerfile.deck &&
    ok 'Containerfile snapshot matches the lock' || bad 'Containerfile snapshot drift'
if grep -q 'UBUNTU_SNAPSHOT="20261206T000000Z"' packaging/security/upstream-lock.sh; then
    bad 'future snapshot 20261206 remains in the lock'
else
    ok 'no future snapshot remains in the lock'
fi

echo '== source pinning =='
grep -q 'FROM docker.io/library/ubuntu:24.04@sha256:' Containerfile.deck && ok 'Containerfile.deck base digest' || bad 'base image floating'
grep -q 'upstream-lock.sh' Containerfile.deck && ok 'Containerfile.deck uses reviewed lock' || bad 'Containerfile lock'
snap_line=$(grep -n 'snapshot.ubuntu.com/ubuntu/${UBUNTU_SNAPSHOT}' Containerfile.deck | head -1 | cut -d: -f1)
reinstall_line=$(grep -n 'install --reinstall -y' Containerfile.deck | head -1 | cut -d: -f1)
[ -n "$snap_line" ] && [ -n "$reinstall_line" ] && [ "$reinstall_line" -gt "$snap_line" ] &&
grep -qF 'bootstrap package $pkg is' Containerfile.deck &&
grep -qF 'ca-certificates="${CA_CERTIFICATES_VERSION}" openssl="${OPENSSL_VERSION}" libssl3t64="${OPENSSL_VERSION}"' Containerfile.deck &&
ok 'CA bootstrap is reinstalled from the snapshot and version-asserted' || bad 'CA bootstrap is not snapshot-pinned'
grep -q 'rust:1-bookworm@\$RUST_BOOKWORM_DIGEST' packaging/deck/launcher.sh && ok 'launcher image digest-pinned' || bad 'launcher image floating'
! grep -q -- 'git clone .* -b ' Containerfile.deck packaging/linux/ci-deps.sh packaging/deck/build-portable-inner.sh packaging/deck/gpu.sh && ok 'no tag/branch clones in owned scripts' || bad 'mutable tag clone remains'
if grep -RInE --exclude=build-portable.sh --include='*.sh' --include='*.yml' 'curl[^|]*\| *sh|sh.rustup.rs|releases/download/continuous' packaging/linux packaging/deck .github/workflows Containerfile.deck 2>/dev/null | grep -v 'test-supply-chain' | grep -v 'if grep -nE' | grep -q .; then
    bad 'curl|sh or mutable appimagetool remains'
else
    ok 'no curl|sh or continuous appimagetool'
fi
grep -q 'APPIMAGETOOL_VERSION="1.9.1"' packaging/security/upstream-lock.sh && ok 'appimagetool version pinned' || bad 'appimagetool version'
grep -q -- '--runtime-file' packaging/linux/build.sh packaging/deck/build.sh && ok 'AppImage packagers pass a pinned runtime file' || bad 'AppImage runtime file'
grep -q 'fetch_verified "$TYPE2_RUNTIME_URL" "$TYPE2_RUNTIME_SHA256"' packaging/linux/build.sh && ok 'linux packager verifies the type2 runtime hash' || bad 'linux type2 runtime verification'
grep -q 'fetch_verified "$TYPE2_RUNTIME_URL" "$TYPE2_RUNTIME_SHA256"' packaging/deck/build.sh && ok 'deck packager verifies the type2 runtime hash' || bad 'deck type2 runtime verification'
if grep -RIn 'runtime-x86_64' packaging/linux/build.sh packaging/deck/build.sh packaging/security/upstream-lock.sh | grep -q 'releases/download/continuous'; then bad 'mutable type2 runtime URL remains'; else ok 'no mutable type2 runtime URL'; fi
grep -q 'https://apt.llvm.org/noble/' .github/workflows/release.yml && ok 'LLVM repo HTTPS' || bad 'LLVM repo transport'
grep -q 'rustup-init' .github/workflows/release.yml && ok 'CI rustup bootstrap pinned' || bad 'CI rustup bootstrap'
! grep -q 'actions/checkout@v' .github/workflows/release.yml && ok 'checkout action pinned by commit' || bad 'checkout floating'
! grep -q 'actions/upload-artifact@v' .github/workflows/release.yml && ok 'upload action pinned by commit' || bad 'upload floating'
! grep -q 'actions/download-artifact@v' .github/workflows/release.yml && ok 'download action pinned by commit' || bad 'download floating'
grep -q 'permissions:' .github/workflows/release.yml && grep -q 'contents: read' .github/workflows/release.yml && ok 'build permissions read' || bad 'permissions'

echo '== S8 malicious RUNPATH and closure =='
if [[ -n $stage && -x $stage_probe ]]; then
    badrpath=$TMP/abs-rpath
    mkdir -p "$badrpath"
    cp "$stage_probe" "$badrpath/"
    rpath_ready=0
    if command -v patchelf >/dev/null 2>&1; then
        patchelf --set-rpath /absolute "$badrpath/exmbo"
        rpath_ready=1
    elif podman image exists "${DECK_IMAGE:-localhost/exmbo-deck:24.04}" 2>/dev/null; then
        podman run --rm --security-opt label=disable -v "$badrpath:$badrpath"             "${DECK_IMAGE:-localhost/exmbo-deck:24.04}"             patchelf --set-rpath /absolute "$badrpath/exmbo"
        rpath_ready=1
    fi
    if (( rpath_ready )); then
        if portable_check_runpaths "$badrpath" absolute-fixture >"$TMP/rpath.txt" 2>&1; then
            bad 'absolute RUNPATH accepted'
        else
            ok 'absolute RUNPATH rejected'
        fi
    else
        skipped 'patchelf/image absent for absolute RUNPATH fixture'
    fi
else
    skipped 'portable stage absent for absolute RUNPATH fixture'
fi
closure=$TMP/closure
mkdir -p "$closure/usr/lib" "$closure/gpu"
if [[ -n $stage_probe && -f $stage_probe ]]; then
    cp "$stage_probe" "$closure/"
    if portable_check_closure "$closure" "$closure/usr/lib" "$closure/gpu" closure >"$TMP/closure.txt" 2>&1; then
        bad 'missing bundled dependency accepted'
    else
        ok 'missing bundled dependency rejected'
    fi
else
    skipped 'portable probe absent for closure fixture'
fi
closure_ok=$TMP/closure-ok
mkdir -p "$closure_ok/usr/lib" "$closure_ok/gpu"
cp /bin/true "$closure_ok/true"
if portable_check_closure "$closure_ok" "$closure_ok/usr/lib" "$closure_ok/gpu" closure-ok >"$TMP/closure-ok.txt" 2>&1; then
    ok 'system-only ELF closure accepted'
else
    bad 'system-only ELF closure rejected'
    cat "$TMP/closure-ok.txt" >&2
fi

echo '== S9 log creation policy =='
grep -q 'umask 077' tools/gvnet-start.sh && grep -q 'chmod 600' tools/gvnet-start.sh && ok 'gvnet-start log owner-only' || bad 'gvnet-start log mode'
grep -q 'umask 077' tools/gvnet-server/mbserver && grep -q 'chmod 600' tools/gvnet-server/mbserver && ok 'mbserver log owner-only' || bad 'mbserver log mode'

echo
echo "supply-chain tests: $pass passed, $fail failed, $skip skipped"
if (( release && skip > 0 )); then
    echo "release mode: $skip skipped check(s) are failures" >&2
    exit 1
fi
(( fail == 0 ))
