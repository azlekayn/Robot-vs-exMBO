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
. packaging/security/deb-store.sh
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

echo '== verified local .deb store =='
# Synthetic indices/debs; gpgv and podman are stubbed, nothing touches the network or podman.
export SOURCE=$TMP/deb-store-source
rm -rf "$SOURCE" "$TMP/deb-cache" "$TMP/deb-store-base" "$TMP/deb-fixture" "$TMP/linkbase"
mkdir -p "$SOURCE" "$TMP/deb-cache" "$TMP/deb-fixture/archives"
cat > "$SOURCE/Containerfile.deck" <<'CF'
FROM scratch
ARG OPENSSL_VERSION=3.0.13-0ubuntu3.18
RUN apt-get install -y --no-install-recommends \
    alpha=1.0 beta=2.1 gamma=3.0 libssl-dev=${OPENSSL_VERSION} \
 && true
CF
export EXMBO_SNAPSHOT_CACHE_DIR=$TMP/deb-cache
export EXMBO_DEB_STORE_DIR=$TMP/deb-store-base
export EXMBO_UBUNTU_KEYRING=$TMP/deb-keyring.gpg
: > "$EXMBO_UBUNTU_KEYRING"
export GPGV_LOG=$TMP/deb-gpgv.log GPGV_FAIL=$TMP/deb-gpgv.fail
unset EXMBO_SNAPSHOT_VERIFY EXMBO_RELEASE_TAG EXMBO_DEB_STORE_DISABLE EXMBO_VERIFY_SNAPSHOT_PACKAGES
cat > "$TMP/bin/gpgv" <<'GPGV'
#!/usr/bin/env bash
printf '%s\n' "$*" >> "$GPGV_LOG"
[[ -e $GPGV_FAIL ]] && exit 1
exit 0
GPGV
chmod +x "$TMP/bin/gpgv"
export PODMAN_ARCHIVES=$TMP/deb-fixture/archives
cat > "$TMP/bin/podman" <<'PODMAN'
#!/usr/bin/env bash
case ${1:-} in
image) exit 0 ;;
create) printf 'fakecid\n'; exit 0 ;;
cp) cp -a "$PODMAN_ARCHIVES/." "$3" 2>/dev/null || exit 1; exit 0 ;;
rm) exit 0 ;;
esac
exit 1
PODMAN
chmod +x "$TMP/bin/podman"

deb_cache=$EXMBO_SNAPSHOT_CACHE_DIR/$UBUNTU_SNAPSHOT
mkdir -p "$deb_cache"
chmod 700 "$deb_cache"
fixture_debs='alpha_1.0_amd64.deb beta_2.1_amd64.deb gamma_3.0_amd64.deb libssl-dev_3.0.13-0ubuntu3.18_amd64.deb'
i=0
for f in $fixture_debs; do
    i=$((i + 1))
    printf 'fake-deb-bytes-%s-%s' "$i" "$f" > "$TMP/deb-fixture/archives/$f"
done
for _suite in $UBUNTU_SNAPSHOT_SUITES; do
    for _comp in $UBUNTU_SNAPSHOT_COMPONENTS; do
        _pkgfile=$deb_cache/$_suite.$_comp.Packages
        : > "$_pkgfile"
        i=0
        for f in $fixture_debs; do
            i=$((i + 1))
            case $f in
            alpha_*) p=alpha; v=1.0 ;;
            beta_*) p=beta; v=2.1 ;;
            gamma_*) p=gamma; v=3.0 ;;
            libssl-dev_*) p=libssl-dev; v=3.0.13-0ubuntu3.18 ;;
            esac
            sha=$(sha256sum "$TMP/deb-fixture/archives/$f" | awk '{print $1}')
            size=$(stat -c %s "$TMP/deb-fixture/archives/$f")
            printf 'Package: %s\nVersion: %s\nArchitecture: amd64\nFilename: pool/%s\nSize: %s\nSHA256: %s\n\n' \
                "$p" "$v" "$f" "$size" "$sha" >> "$_pkgfile"
        done
        xz -c "$_pkgfile" > "$deb_cache/$_suite.$_comp.Packages.xz"
        rm -f "$_pkgfile"
        chmod 600 "$deb_cache/$_suite.$_comp.Packages.xz"
        _key=$(ubuntu_snapshot_key PACKAGES "$_suite" "$_comp")
        printf -v "$_key" '%s' "$(sha256sum "$deb_cache/$_suite.$_comp.Packages.xz" | awk '{print $1}')"
    done
    printf 'synthetic-%s' "$_suite" > "$TMP/deb-inrelease-$_suite"
    cp "$TMP/deb-inrelease-$_suite" "$deb_cache/$_suite.InRelease"
    chmod 600 "$deb_cache/$_suite.InRelease"
    _key=$(ubuntu_snapshot_key INRELEASE "$_suite")
    printf -v "$_key" '%s' "$(sha256sum "$TMP/deb-inrelease-$_suite" | awk '{print $1}')"
done

# Capture from a stubbed image: manifest and files come from the verified indices.
store=$EXMBO_DEB_STORE_DIR/$UBUNTU_SNAPSHOT
rm -rf "$EXMBO_DEB_STORE_DIR"
if deb_store_capture stub-image >"$TMP/deb-capture.log" 2>&1; then
    ok 'deb store capture from a built image'
else
    bad "deb capture failed: $(cat "$TMP/deb-capture.log")"
fi
if [[ -f $store/manifest.tsv && $(stat -c %a "$store/manifest.tsv") == 600 &&
      $(stat -c %a "$store") == 700 && $(stat -c %a "$store/pool") == 700 ]]; then
    ok 'captured deb store is owner-only'
else
    bad 'captured deb store modes'
fi
[[ $(wc -l < "$store/manifest.tsv") == 4 ]] && ok 'captured all downloaded debs' || bad 'captured deb count'
if awk -F'\t' -v want="$(sha256sum "$PODMAN_ARCHIVES/alpha_1.0_amd64.deb" | awk '{print $1}')" \
        '$1 == want && $2 == "alpha" && $3 == "1.0" && $4 == "amd64" { found = 1 } END { exit !found }' \
        "$store/manifest.tsv"; then
    ok 'manifest identity comes from the verified index stanza'
else
    bad 'manifest index provenance'
fi

# Ready: verified cache + matching store + satisfying Containerfile, with no curl call.
curl() { : > "$TMP/deb-curl.mark"; return 1; }
if deb_store_ready >"$TMP/deb-ready.log" 2>&1; then
    ok 'deb store is used when the cache and store verify'
else
    bad "deb store not ready: $(cat "$TMP/deb-ready.log")"
fi
unset -f curl
[[ ! -e $TMP/deb-curl.mark ]] && ok 'verified store hit needs no network' || bad 'store hit used curl'
[[ ${DEB_STORE_DIR:-} == "$store" ]] && ok 'deb_store_ready reports the store path' || bad 'deb store path'
grep -q "$(sha256sum "$PODMAN_ARCHIVES/alpha_1.0_amd64.deb" | awk '{print $1}')" "$store/manifest.tsv" &&
    ok 'store prefixes the manifest with verified SHA-256 values' || bad 'manifest sha'

# A store that does not satisfy the current Containerfile is refused.
cat > "$SOURCE/Containerfile.deck" <<'CF'
FROM scratch
RUN apt-get install -y --no-install-recommends alpha=1.0 delta=9.9
CF
if deb_store_ready 2>/dev/null; then
    bad 'store missing a Containerfile package was accepted'
else
    ok 'store must satisfy the Containerfile pins'
fi
cat > "$SOURCE/Containerfile.deck" <<'CF'
FROM scratch
ARG OPENSSL_VERSION=3.0.13-0ubuntu3.18
RUN apt-get install -y --no-install-recommends \
    alpha=1.0 beta=2.1 gamma=3.0 libssl-dev=${OPENSSL_VERSION} \
 && true
CF

validate_store() { deb_store_validate "$store" "$deb_cache" "$SOURCE/Containerfile.deck" >/dev/null 2>&1; }

# R2 N1: an extra unpinned index file must never authorize a .deb, even when the store has a
# matching manifest entry. cache_verify still passes (the pinned files are intact), so this is
# exactly the load_indices gap.
printf 'evil-bytes' > "$TMP/evil.deb"
evil_sha=$(sha256sum "$TMP/evil.deb" | awk '{print $1}')
cp "$TMP/evil.deb" "$store/pool/evil_9.9_amd64.deb"
chmod 600 "$store/pool/evil_9.9_amd64.deb"
cp "$store/manifest.tsv" "$TMP/manifest.n1.bak"
printf '%s\tevil\t9.9\tamd64\tnoble\tmain\tevil_9.9_amd64.deb\n' "$evil_sha" >> "$store/manifest.tsv"
printf 'Package: evil\nVersion: 9.9\nArchitecture: amd64\nFilename: pool/evil.deb\nSize: 10\nSHA256: %s\n\n' "$evil_sha" > "$deb_cache/noble.main.Packages"
chmod 600 "$deb_cache/noble.main.Packages"
if EXMBO_VERIFY_SNAPSHOT_PACKAGES=1 ubuntu_snapshot_cache_verify 2>/dev/null; then
    bad 'cache_verify accepted an extra unpinned index file'
else
    ok 'cache_verify refuses an extra unpinned index file'
fi
if deb_store_ready 2>/dev/null; then
    bad 'extra unpinned noble.main.Packages authorized a deb'
else
    ok 'extra unpinned index file is refused (R2 N1)'
fi
validate_store && bad 'extra unpinned index accepted by validate' || ok 'extra index refused even with a matching store entry'
cp "$deb_cache/noble.main.Packages" "$deb_cache/noble.extra.Packages.xz"
validate_store && bad 'unknown .Packages.xz name accepted' || ok 'unknown .Packages.xz name refused'
rm -f "$deb_cache/noble.extra.Packages.xz" "$deb_cache/noble.main.Packages"
rm -f "$store/pool/evil_9.9_amd64.deb"
cp "$TMP/manifest.n1.bak" "$store/manifest.tsv"
chmod 600 "$store/manifest.tsv"

# A missing expected index file is refused as well.
mv "$deb_cache/noble.main.Packages.xz" "$TMP/noble.main.Packages.xz.bak"
validate_store && bad 'missing verified index accepted' || ok 'missing verified index refused'
mv "$TMP/noble.main.Packages.xz.bak" "$deb_cache/noble.main.Packages.xz"

cp "$store/pool/alpha_1.0_amd64.deb" "$TMP/alpha.bak"
printf 'tampered' >> "$store/pool/alpha_1.0_amd64.deb"
validate_store && bad 'tampered .deb accepted' || ok 'tampered .deb refused'
cp "$TMP/alpha.bak" "$store/pool/alpha_1.0_amd64.deb"
chmod 600 "$store/pool/alpha_1.0_amd64.deb"
printf 'tampered' >> "$store/pool/alpha_1.0_amd64.deb"
if deb_store_ready 2>/dev/null; then
    bad 'tampered store still selected for the build'
else
    ok 'tampered store makes the build fall back'
fi
cp "$TMP/alpha.bak" "$store/pool/alpha_1.0_amd64.deb"
chmod 600 "$store/pool/alpha_1.0_amd64.deb"

mv "$store/pool/beta_2.1_amd64.deb" "$TMP/beta.bak"
validate_store && bad 'missing .deb accepted' || ok 'missing .deb refused'
mv "$TMP/beta.bak" "$store/pool/beta_2.1_amd64.deb"

: > "$store/pool/extra_9.9_amd64.deb"
chmod 600 "$store/pool/extra_9.9_amd64.deb"
validate_store && bad 'extra .deb accepted' || ok 'extra .deb refused'
rm -f "$store/pool/extra_9.9_amd64.deb"

cp "$store/manifest.tsv" "$TMP/manifest.bak"
awk -F'\t' 'BEGIN{OFS="\t"} $2=="alpha"{$1=sprintf("%064d",0)} {print}' "$TMP/manifest.bak" > "$store/manifest.tsv"
validate_store && bad 'manifest SHA not in indices accepted' || ok 'manifest SHA must match the indices'
awk -F'\t' 'BEGIN{OFS="\t"} $2=="alpha"{$3="9.9"} {print}' "$TMP/manifest.bak" > "$store/manifest.tsv"
validate_store && bad 'manifest version mismatch accepted' || ok 'manifest version must match the indices'
awk -F'\t' 'BEGIN{OFS="\t"} $2=="alpha"{$2="not-alpha"} {print}' "$TMP/manifest.bak" > "$store/manifest.tsv"
validate_store && bad 'manifest name mismatch accepted' || ok 'manifest name must match the indices'
# Provenance (suite/component) may legitimately differ from the first-seen index row, but it
# must still be a pinned suite/component.
awk -F'\t' 'BEGIN{OFS="\t"} $2=="alpha"{$5="noble-security"; $6="universe"} {print}' "$TMP/manifest.bak" > "$store/manifest.tsv"
validate_store && ok 'manifest provenance may name another pinned suite/component' || bad 'pinned suite/component provenance rejected'
awk -F'\t' 'BEGIN{OFS="\t"} $2=="alpha"{$5="bogus"} {print}' "$TMP/manifest.bak" > "$store/manifest.tsv"
validate_store && bad 'non-pinned suite accepted' || ok 'non-pinned suite/component refused'
cp "$TMP/manifest.bak" "$store/manifest.tsv"
chmod 600 "$store/manifest.tsv"

chmod 755 "$store"
validate_store && bad '0755 store accepted' || ok 'store directory must be 0700'
chmod 700 "$store"
chmod 644 "$store/pool/gamma_3.0_amd64.deb"
validate_store && bad '0644 .deb accepted' || ok 'stored .deb must be 0600'
chmod 600 "$store/pool/gamma_3.0_amd64.deb"

ln -s "$EXMBO_DEB_STORE_DIR" "$TMP/linkbase"
if EXMBO_DEB_STORE_DIR=$TMP/linkbase deb_store_ready 2>/dev/null; then
    bad 'symlinked store parent accepted'
else
    ok 'symlinked store parent refused'
fi
rm -f "$TMP/linkbase"

# Cache Packages must verify before the store can be used.
mv "$deb_cache/noble.main.Packages.xz" "$TMP/pkg.bak"
if deb_store_ready 2>/dev/null; then
    bad 'store used without verified Packages indices'
else
    ok 'store requires the signature-verified indices'
fi
mv "$TMP/pkg.bak" "$deb_cache/noble.main.Packages.xz"

# Release builds and forced-online mode never use the local store.
EXMBO_RELEASE_TAG=v9.9.9 deb_store_ready 2>/dev/null && bad 'release build used the deb store' || ok 'release build refuses the deb store'
EXMBO_SNAPSHOT_VERIFY=online deb_store_ready 2>/dev/null && bad 'forced online used the deb store' || ok 'forced online refuses the deb store'
EXMBO_DEB_STORE_DISABLE=1 deb_store_ready 2>/dev/null && bad 'store disable ignored' || ok 'EXMBO_DEB_STORE_DISABLE refuses the deb store'

# Capture refuses a downloaded deb the indices do not explain, and leaves the old store alone.
before_manifest=$(sha256sum "$store/manifest.tsv" | awk '{print $1}')
printf 'rogue' > "$PODMAN_ARCHIVES/rogue_1.0_amd64.deb"
if deb_store_capture stub-image 2>"$TMP/deb-rogue.err"; then
    bad 'rogue downloaded deb was captured'
else
    ok 'capture refuses a deb outside the verified indices'
fi
[[ $(sha256sum "$store/manifest.tsv" | awk '{print $1}') == "$before_manifest" ]] &&
    ok 'failed capture leaves the previous store intact' || bad 'failed capture replaced the store'
rm -f "$PODMAN_ARCHIVES/rogue_1.0_amd64.deb"

# N4: the CA stack is bootstrapped from the signed live archive; if it differs from the
# snapshot pin, its .deb is not index-listed and must be excluded, not fail capture forever.
printf 'live-ca-bytes' > "$PODMAN_ARCHIVES/ca-certificates_20261209ubuntu0.24.04.99_all.deb"
if deb_store_capture stub-image 2>"$TMP/deb-bootstrap.err"; then
    ok 'capture tolerates a differing live-bootstrap CA deb'
else
    bad "capture failed on a live-bootstrap CA deb: $(cat "$TMP/deb-bootstrap.err")"
fi
grep -q 'excluding live-bootstrap ca-certificates' "$TMP/deb-bootstrap.err" &&
    ok 'live-bootstrap exclusion is logged' || bad 'live-bootstrap exclusion message'
[[ $(wc -l < "$store/manifest.tsv") == 4 ]] &&
    ok 'excluded bootstrap deb is not in the manifest' || bad 'bootstrap deb entered the manifest'
[[ ! -e $store/pool/ca-certificates_20261209ubuntu0.24.04.99_all.deb ]] &&
    ok 'excluded bootstrap deb is not stored' || bad 'bootstrap deb was stored'
rm -f "$PODMAN_ARCHIVES/ca-certificates_20261209ubuntu0.24.04.99_all.deb"

# N3: an explicit capture request must honour the store disable switch.
if EXMBO_DEB_STORE_DISABLE=1 timeout 60 bash build-portable.sh --fetch-packages \
        >"$TMP/fetch-disabled.log" 2>&1; then
    bad '--fetch-packages ignored EXMBO_DEB_STORE_DISABLE'
else
    ok '--fetch-packages honours EXMBO_DEB_STORE_DISABLE'
fi
grep -q 'not capturing packages' "$TMP/fetch-disabled.log" &&
    ok 'disabled capture message is explicit' || bad 'disabled capture message'

# Seed path: resolve from the verified indices, fetch from mirrors, accept only by SHA-256.
seed_uris=$TMP/seed-uris.txt
: > "$seed_uris"
for _f in $fixture_debs; do
    printf "'file:/work/repo/pool/%s' x 1 SHA256:0\n" "$_f" >> "$seed_uris"
done
seed_plan=$TMP/seed-plan.tsv
if python3 -I packaging/security/deb-store-index.py plan --indices "$deb_cache" \
        --suites "$UBUNTU_SNAPSHOT_SUITES" --components "$UBUNTU_SNAPSHOT_COMPONENTS" \
        --uris "$seed_uris" --out "$seed_plan" >/dev/null 2>&1; then
    ok 'seed plan maps resolved files to verified index identities'
else
    bad 'seed plan failed'
fi
[[ $(wc -l < "$seed_plan") == 4 ]] && ok 'seed plan covers the resolved set' || bad 'seed plan size'
# The host-side plan write must not follow a path the resolver container could have planted.
printf 'keep' > "$TMP/plan-victim"
ln -s "$TMP/plan-victim" "$TMP/seed-plan-link"
if python3 -I packaging/security/deb-store-index.py plan --indices "$deb_cache" \
        --suites "$UBUNTU_SNAPSHOT_SUITES" --components "$UBUNTU_SNAPSHOT_COMPONENTS" \
        --uris "$seed_uris" --out "$TMP/seed-plan-link" >/dev/null 2>&1; then
    bad 'plan writer followed a planted symlink'
else
    ok 'plan writer refuses a pre-existing symlink'
fi
[[ $(cat "$TMP/plan-victim") == keep ]] &&
    ok 'planted symlink target was not overwritten' || bad 'planted symlink target changed'
SEED_FIXTURES=$TMP/deb-fixture/archives
SEED_MODE=ok
curl() {
    local out= url= writeout=
    while (( $# )); do
        case $1 in
        -o) out=$2; shift 2 ;;
        -w|--write-out) writeout=$2; shift 2 ;;
        --*) shift ;;
        *) url=$1; shift ;;
        esac
    done
    printf '%s\n' "$url" >> "$TMP/seed-curl.log"
    emit() { [[ $writeout == '%{http_code}' ]] && printf '%s' "$1"; }
    case $SEED_MODE in
    badhash)
        cp "$SEED_FIXTURES/${url##*/}" "$out"
        printf 'X' | dd of="$out" bs=1 seek=0 conv=notrunc 2>/dev/null
        emit 200; return 0
        ;;
    oversize) emit 000; return 63 ;;
    redirect) emit 302; return 0 ;;
    404) emit 404; return 0 ;;
    fallback)
        if [[ $url == *security.ubuntu.com* ]]; then
            cp "$SEED_FIXTURES/${url##*/}" "$out"; emit 200; return 0
        fi
        emit 404; return 0
        ;;
    esac
    cp "$SEED_FIXTURES/${url##*/}" "$out" || { emit 000; return 18; }
    emit 200
    return 0
}
seed_base=$TMP/seed-store-base
seed_dest=$seed_base/$UBUNTU_SNAPSHOT
rm -rf "$seed_base"
if deb_store_seed_fetch "$seed_plan" "$deb_cache" "$seed_dest" >"$TMP/seed-ok.log" 2>&1; then
    ok 'seed fetches verified mirror bytes into a store'
else
    bad "seed fetch failed: $(cat "$TMP/seed-ok.log")"
fi
if EXMBO_DEB_STORE_DIR=$seed_base deb_store_ready >/dev/null 2>&1; then
    ok 'seeded store passes deb_store_ready'
else
    bad 'seeded store rejected by deb_store_ready'
fi
[[ $(stat -c %a "$seed_dest") == 700 && $(stat -c %a "$seed_dest/manifest.tsv") == 600 ]] &&
    ok 'seeded store uses the store modes' || bad 'seeded store modes'

SEED_MODE=badhash
rm -rf "$seed_base"
if deb_store_seed_fetch "$seed_plan" "$deb_cache" "$seed_dest" 2>"$TMP/seed-badhash.err"; then
    bad 'seed accepted a mirror byte with a wrong SHA-256'
else
    ok 'mirror byte with a wrong SHA-256 is refused'
fi
[[ ! -e $seed_dest ]] && ok 'refused mirror bytes never enter the store' || bad 'bad-hash store exists'
grep -q 'wrong SHA-256' "$TMP/seed-badhash.err" && ok 'hash refusal is explicit' || bad 'hash refusal message'

SEED_MODE=oversize
if deb_store_seed_fetch "$seed_plan" "$deb_cache" "$seed_dest" 2>"$TMP/seed-size.err"; then
    bad 'seed accepted an oversize mirror response'
else
    ok 'oversize mirror response is refused'
fi
[[ ! -e $seed_dest ]] && ok 'oversize bytes never enter the store' || bad 'oversize store exists'
grep -q 'exceeds the .*index size' "$TMP/seed-size.err" && ok 'size refusal is explicit' || bad 'size refusal message'

SEED_MODE=redirect
if deb_store_seed_fetch "$seed_plan" "$deb_cache" "$seed_dest" 2>"$TMP/seed-redir.err"; then
    bad 'seed followed a redirect'
else
    ok 'mirror redirect is refused'
fi
grep -q 'redirect refused' "$TMP/seed-redir.err" && ok 'redirect refusal is explicit' || bad 'redirect refusal message'

SEED_MODE=404
if deb_store_seed_fetch "$seed_plan" "$deb_cache" "$seed_dest" 2>"$TMP/seed-404.err"; then
    bad 'seed succeeded with no mirror package'
else
    ok 'missing mirror package is reported'
fi
grep -q 'no mirror could supply' "$TMP/seed-404.err" && ok 'missing-package report is explicit' || bad 'missing-package report'
grep -q 'alpha=1.0' "$TMP/seed-404.err" && ok 'missing-package report names the package' || bad 'missing package name'

SEED_MODE=fallback
if deb_store_seed_fetch "$seed_plan" "$deb_cache" "$seed_dest" >"$TMP/seed-fallback.log" 2>&1; then
    ok 'seed falls back to the next mirror without redirects'
else
    bad "mirror fallback failed: $(cat "$TMP/seed-fallback.log")"
fi
SEED_MODE=ok
unset -f curl
rm -rf "$seed_base"

# Seed mode is never used by releases and honours the disable switch.
if EXMBO_DEB_STORE_DISABLE=1 timeout 60 bash build-portable.sh --seed-packages \
        >"$TMP/seed-disabled.log" 2>&1; then
    bad '--seed-packages ignored EXMBO_DEB_STORE_DISABLE'
else
    ok '--seed-packages honours EXMBO_DEB_STORE_DISABLE'
fi
grep -q 'not seeding packages' "$TMP/seed-disabled.log" && ok 'disabled seed message is explicit' || bad 'disabled seed message'
if EXMBO_RELEASE_TAG=v9.9.9 timeout 60 bash build-portable.sh --seed-packages \
        >"$TMP/seed-release.log" 2>&1; then
    bad '--seed-packages ran in a release build'
else
    ok '--seed-packages refuses release builds'
fi
grep -q 'not used by release builds' "$TMP/seed-release.log" && ok 'release seed refusal is explicit' || bad 'release seed refusal message'

# Real-container regression: apt must order Pre-Depends across local .debs. zz-a Pre-Depends
# on zz-z, and the manifest lists zz-a first alphabetically, so a dpkg --unpack in manifest order
# would fail. Skipped when podman or the pinned base image is unavailable.
base_image="docker.io/library/ubuntu:24.04@$UBUNTU_24_04_DIGEST"
# The deb-store tests put a podman stub earlier in PATH; use the real binary for this probe.
real_podman=$(PATH=${PATH#"$TMP/bin:"} type -P podman || true)
if [[ -z $real_podman ]] || ! "$real_podman" image exists "$base_image" 2>/dev/null; then
    skipped 'podman/base image absent for the offline RUN Pre-Depends test'
else
    # Join Dockerfile continuations exactly as the builder does (backslash-newline removed).
    offline_body=$(awk '
      /^# Offline image rebuild/ { want = 1; next }
      want && /^RUN / { grab = 1; want = 0 }
      grab {
        line = $0
        sub(/^RUN /, "", line)
        if (line ~ /\\$/) {
          sub(/\\$/, "", line)
          printf "%s", line
        } else {
          print line
          exit
        }
      }' Containerfile.deck)
    if [[ -z $offline_body ]]; then
        bad 'could not extract the offline RUN body'
    else
        dep_fixture=$TMP/pre-depends
        rm -rf "$dep_fixture"
        mkdir -p "$dep_fixture"
        printf '%s\n' "$offline_body" > "$dep_fixture/offline.sh"
        cat > "$dep_fixture/fixture.sh" <<'FIXTURE'
set -e
mkdir -p /opt/exmbo-debs/pool
for p in zz-a zz-z; do
  mkdir -p /tmp/pkg-$p/DEBIAN
  printf "Package: %s
Version: 1.0
Architecture: all
Maintainer: t <t@example.invalid>
Description: order probe
" "$p" > /tmp/pkg-$p/DEBIAN/control
  if [ "$p" = zz-a ]; then printf "Pre-Depends: zz-z (= 1.0)
" >> /tmp/pkg-$p/DEBIAN/control; fi
  dpkg-deb -b /tmp/pkg-$p /opt/exmbo-debs/pool/${p}_1.0_all.deb >/dev/null
done
sha_a=$(sha256sum /opt/exmbo-debs/pool/zz-a_1.0_all.deb | cut -d" " -f1)
sha_z=$(sha256sum /opt/exmbo-debs/pool/zz-z_1.0_all.deb | cut -d" " -f1)
printf "%s	zz-a	1.0	all	noble	main	zz-a_1.0_all.deb
%s	zz-z	1.0	all	noble	main	zz-z_1.0_all.deb
" "$sha_a" "$sha_z" > /opt/exmbo-debs/manifest.tsv
sha256sum /opt/exmbo-debs/manifest.tsv | cut -d" " -f1 > /opt/exmbo-debs/mhash
FIXTURE
        if "$real_podman" run --rm --network=none --security-opt no-new-privileges \
                --security-opt label=disable -v "$dep_fixture:/opt/exmbo-debs:rw" \
                "$base_image" bash -c '
set -e
bash /opt/exmbo-debs/fixture.sh
export EXMBO_OFFLINE_DEBS=1
export EXMBO_DEB_MANIFEST_SHA256=$(cat /opt/exmbo-debs/mhash)
bash /opt/exmbo-debs/offline.sh
dpkg-query -W zz-a zz-z
' >"$TMP/pre-depends.log" 2>&1; then
            if grep -qE "^zz-a\s+1\.0$" "$TMP/pre-depends.log" && grep -qE "^zz-z\s+1\.0$" "$TMP/pre-depends.log"; then
                ok 'offline RUN installs Pre-Depends in reverse-alphabetical order'
            else
                bad 'offline RUN did not install both Pre-Depends packages'
            fi
        else
            bad "offline RUN failed the Pre-Depends order test: $(tail -3 "$TMP/pre-depends.log")"
        fi
        rm -rf "$dep_fixture"
    fi
fi

# Wiring: build-portable passes the offline build arg and the store mount; the Containerfile
# has a dpkg-only offline branch gated by that arg.
grep -q 'EXMBO_OFFLINE_DEBS=1' packaging/deck/build-portable.sh && ok 'build-portable requests offline debs' || bad 'offline deb arg'
grep -q 'DEB_STORE_DIR:/opt/exmbo-debs:ro' packaging/deck/build-portable.sh && ok 'build mounts the deb store read-only' || bad 'deb store mount'
grep -q -- '--fetch-packages' packaging/deck/build-portable.sh && ok 'build-portable has a package capture step' || bad 'fetch-packages flag'
grep -q 'EXMBO_OFFLINE_DEBS' Containerfile.deck && ok 'Containerfile has the offline deb switch' || bad 'offline Containerfile switch'
grep -q 'tmp:/work:ro' packaging/security/deb-store.sh && ok 'resolver mounts the seed scratch read-only' || bad 'resolver mount mode'
grep -q -- '--cap-drop=ALL' packaging/security/deb-store.sh && ok 'resolver drops capabilities' || bad 'resolver capabilities'
grep -q -- '--security-opt no-new-privileges' packaging/security/deb-store.sh && ok 'resolver blocks privilege escalation' || bad 'resolver no-new-privileges'
grep -q 'rm -rf /var/lib/apt/lists/\*' packaging/security/deb-store.sh && ok 'resolver starts with clean apt lists' || bad 'resolver apt lists'
grep -qF "printf '\\n\\n'" packaging/security/deb-store.sh && ok 'index files are separated by a blank line' || bad 'index concatenation separator'
grep -q 'EXMBO_DEB_MANIFEST_SHA256=' packaging/deck/build-portable.sh &&
    ok 'build-portable passes the validated manifest hash' || bad 'manifest hash build arg'
grep -q 'EXMBO_DEB_MANIFEST_SHA256' Containerfile.deck &&
    ok 'offline RUN checks the manifest hash' || bad 'manifest hash check'
grep -q 'sha256sum -c --quiet check.sha256' Containerfile.deck &&
    ok 'offline RUN re-hashes every .deb against the manifest' || bad 'in-RUN re-hash'
grep -q 'files+=("$work/$file")' Containerfile.deck &&
    ok 'offline RUN unpacks exact manifest-listed files' || bad 'exact-name unpack'
grep -q 'dpkg --unpack /opt/exmbo-debs/pool/\*.deb' Containerfile.deck &&
    bad 'offline RUN still globs the mounted pool' || ok 'offline RUN does not glob the mounted pool'

unset EXMBO_SNAPSHOT_CACHE_DIR EXMBO_DEB_STORE_DIR EXMBO_UBUNTU_KEYRING EXMBO_VERIFY_SNAPSHOT_PACKAGES
unset EXMBO_SNAPSHOT_VERIFY EXMBO_RELEASE_TAG EXMBO_DEB_STORE_DISABLE SOURCE
rm -f "$TMP/bin/gpgv" "$TMP/bin/podman"
rm -rf "$TMP/deb-store-source" "$TMP/deb-fixture" "$TMP/deb-cache" "$TMP/deb-store-base"

echo '== Ubuntu snapshot transport-outage fallback cache =='
# This section runs last and overrides the InRelease/Packages pins with synthetic test values.
# curl, gpgv and podman are stubbed, so nothing touches the network or podman storage. The
# rules under test: online first, no redirects/size caps, and the cache only after a transport
# failure while the exact current image (full label set + image ID) will be reused.
export EXMBO_SNAPSHOT_CACHE_DIR=$TMP/snapshot-cache
export EXMBO_UBUNTU_KEYRING=$TMP/keyring.gpg
: > "$EXMBO_UBUNTU_KEYRING"
unset EXMBO_SNAPSHOT_VERIFY EXMBO_VERIFY_SNAPSHOT_PACKAGES EXMBO_REBUILD_IMAGE EXMBO_SNAPSHOT_IMAGE_ID
export IMAGE=stub-exmbo-image
export SOURCE=$REPO
export GPGV_LOG=$TMP/gpgv.log GPGV_FAIL=$TMP/gpgv.fail
export PODMAN_IMAGE=$TMP/podman-image PODMAN_LABELS=$TMP/podman-labels
export PODMAN_ID=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa
export CURL_LOG=$TMP/curl.log CURL_ARGS=$TMP/curl.args CURL_MODE=ok
cat > "$TMP/bin/gpgv" <<'GPGV'
#!/usr/bin/env bash
printf '%s\n' "$*" >> "$GPGV_LOG"
[[ -e $GPGV_FAIL ]] && exit 1
exit 0
GPGV
cat > "$TMP/bin/podman" <<'PODMAN'
#!/usr/bin/env bash
if [[ ${1:-} == image && ${2:-} == exists ]]; then
    [[ -e $PODMAN_IMAGE ]] && exit 0
    exit 1
fi
if [[ ${1:-} == image && ${2:-} == inspect ]]; then
    [[ -e $PODMAN_IMAGE && -e $PODMAN_LABELS && -n ${PODMAN_ID:-} ]] || exit 125
    printf '%s|%s\n' "$PODMAN_ID" "$(cat "$PODMAN_LABELS")"
    exit 0
fi
exit 125
PODMAN
cat > "$TMP/bin/curl" <<'CURL'
#!/usr/bin/env bash
orig=$* out= writeout= url= mode=${CURL_MODE:-ok}
while (( $# )); do
    case $1 in
    -o) out=$2; shift 2 ;;
    -w|--write-out) writeout=$2; shift 2 ;;
    --*) shift ;;
    *) url=$1; shift ;;
    esac
done
printf '%s\n' "$url" >> "$CURL_LOG"
printf '%s\n' "$orig" >> "$CURL_ARGS"
emit() { [[ $writeout == '%{http_code}' ]] && printf '%s' "$1"; }
case $mode in
503) emit 503; exit 0 ;;
500) emit 500; exit 0 ;;
429) emit 429; exit 0 ;;
404) emit 404; exit 0 ;;
302) emit 302; exit 0 ;;
oversize) emit 000; exit 63 ;;
dns) emit 000; exit 6 ;;
timeout) emit 000; exit 28 ;;
badbytes) printf 'tampered' > "$out"; emit 200; exit 0 ;;
esac
suite= comp=
if [[ $url == */InRelease ]]; then
    suite=${url#*/dists/}; suite=${suite%%/*}
    printf 'synthetic-%s' "$suite" > "$out" || exit 1
elif [[ $url == */Packages.xz ]]; then
    rest=${url#*/dists/}; suite=${rest%%/*}; rest=${rest#*/}; comp=${rest%%/*}
    printf 'synthetic-%s-%s' "$suite" "$comp" > "$out" || exit 1
else
    printf 'synthetic' > "$out" || exit 1
fi
emit 200
exit 0
CURL
chmod +x "$TMP/bin/gpgv" "$TMP/bin/podman" "$TMP/bin/curl"

for _suite in $UBUNTU_SNAPSHOT_SUITES; do
    printf 'synthetic-%s' "$_suite" > "$TMP/inrelease-$_suite"
    _key=$(ubuntu_snapshot_key INRELEASE "$_suite")
    printf -v "$_key" '%s' "$(sha256sum "$TMP/inrelease-$_suite" | awk '{print $1}')"
    for _comp in $UBUNTU_SNAPSHOT_COMPONENTS; do
        printf 'synthetic-%s-%s' "$_suite" "$_comp" > "$TMP/packages-$_suite-$_comp"
        _key=$(ubuntu_snapshot_key PACKAGES "$_suite" "$_comp")
        printf -v "$_key" '%s' "$(sha256sum "$TMP/packages-$_suite-$_comp" | awk '{print $1}')"
    done
done
cache_dir=$EXMBO_SNAPSHOT_CACHE_DIR/$UBUNTU_SNAPSHOT

image_present() { [[ ${1:-yes} == yes ]] && : > "$PODMAN_IMAGE" || rm -f "$PODMAN_IMAGE"; }
labels_match() {
    case ${1:-yes} in
    yes) ubuntu_snapshot_expected_image_labels > "$PODMAN_LABELS" ;;
    stale)
        # Correct snapshot/index labels but a stale containerfile label.
        { printf '%064d|' 0; ubuntu_snapshot_expected_image_labels | cut -d'|' -f2-; } > "$PODMAN_LABELS"
        ;;
    *) printf 'other-snapshot|deadbeef\n' > "$PODMAN_LABELS" ;;
    esac
}
fallback_on() { export EXMBO_SNAPSHOT_IMAGE_ID=$PODMAN_ID; }
fallback_off() { unset EXMBO_SNAPSHOT_IMAGE_ID; }
build_snapshot_cache() {
    rm -rf -- "$EXMBO_SNAPSHOT_CACHE_DIR"
    mkdir -p -- "$cache_dir"
    chmod 700 "$cache_dir"
    local suite comp
    for suite in $UBUNTU_SNAPSHOT_SUITES; do
        cp "$TMP/inrelease-$suite" "$cache_dir/$suite.InRelease"
        chmod 600 "$cache_dir/$suite.InRelease"
    done
    if [[ ${EXMBO_VERIFY_SNAPSHOT_PACKAGES:-0} == 1 ]]; then
        for suite in $UBUNTU_SNAPSHOT_SUITES; do
            for comp in $UBUNTU_SNAPSHOT_COMPONENTS; do
                cp "$TMP/packages-$suite-$comp" "$cache_dir/$suite.$comp.Packages.xz"
                chmod 600 "$cache_dir/$suite.$comp.Packages.xz"
            done
        done
    fi
}

# Online success stores the verified indices; no image or fallback involvement.
rm -rf -- "$EXMBO_SNAPSHOT_CACHE_DIR"
image_present no
fallback_off
CURL_MODE=ok
rm -f "$CURL_LOG" "$CURL_ARGS"
if out=$(ubuntu_snapshot_verify 2>"$TMP/v2-online.err"); then
    grep -q 'verified online' <<<"$out" && ok 'online verification reports the network path' || bad 'online path not reported'
else
    bad "online verification failed: $(cat "$TMP/v2-online.err")"
fi
[[ -s $CURL_LOG ]] && ok 'online path used the network' || bad 'online path skipped the network'
grep -q -- '--max-redirs 0' "$CURL_ARGS" && ok 'curl refuses redirects' || bad 'curl redirect setting'
grep -q -- '--max-filesize 16777216' "$CURL_ARGS" && ok 'InRelease download has a 16 MiB cap' || bad 'InRelease size cap'
grep -q -- '--location' "$CURL_ARGS" && bad 'curl still follows redirects' || ok 'curl does not follow redirects'
[[ -f $cache_dir/noble.InRelease && $(stat -c %a "$cache_dir/noble.InRelease") == 600 ]] &&
    ok 'online success stored 0600 InRelease files' || bad 'online success did not store 0600 files'
[[ $(stat -c %a "$cache_dir") == 700 ]] && ok 'stored cache directory is 0700' || bad 'stored cache directory mode'

# Transport failure (HTTP 503) with a current local image: verified cache is used.
build_snapshot_cache
image_present yes
labels_match yes
fallback_on
CURL_MODE=503
rm -f "$CURL_LOG"
if out=$(ubuntu_snapshot_verify 2>"$TMP/v2-503.err"); then
    grep -q 'snapshot.ubuntu.com unavailable (HTTP 503); verified from cache' <<<"$out" &&
        ok 'HTTP 503 falls back to the verified cache' || bad '503 fallback message not explicit'
else
    bad "503 fallback failed: $(cat "$TMP/v2-503.err")"
fi
[[ -s $CURL_LOG ]] && ok 'fallback still tried the network first' || bad 'fallback skipped the live check'

# DNS failure is a transport failure too.
CURL_MODE=dns
if out=$(ubuntu_snapshot_verify 2>"$TMP/v2-dns.err"); then
    grep -q 'unavailable (curl exit 6, DNS/connect/timeout); verified from cache' <<<"$out" &&
        ok 'DNS failure falls back to the verified cache' || bad 'DNS fallback message not explicit'
else
    bad "DNS fallback failed: $(cat "$TMP/v2-dns.err")"
fi

# Transport failure without a local image: refuse; the container would fetch from the same host.
image_present no
CURL_MODE=503
if out=$(ubuntu_snapshot_verify 2>"$TMP/v2-noimage.err"); then
    bad 'transport failure with no cached image was accepted'
else
    ok 'transport failure without a cached image refuses'
fi
grep -q 'build image is not cached and current' "$TMP/v2-noimage.err" &&
    ok 'no-image refusal explains the missing image' || bad 'no-image refusal message'
grep -q 'verified from cache' <<<"$out" && bad 'no-image path used the cache' || ok 'no-image path never used the cache'

# Present but stale/foreign labels are not enough.
image_present yes
labels_match no
if ubuntu_snapshot_verify 2>"$TMP/v2-stale.err"; then
    bad 'transport failure with mismatched image labels was accepted'
else
    ok 'transport failure with mismatched image labels refuses'
fi

# An image ID alone cannot vouch for the image: another ID is refused.
fallback_on
if EXMBO_SNAPSHOT_IMAGE_ID=bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb \
        ubuntu_snapshot_verify 2>/dev/null; then
    bad 'mismatched image ID was accepted'
else
    ok 'image ID must match the inspected image'
fi

# A user-set ID cannot enable the fallback with a stale other label.
labels_match stale
if ubuntu_snapshot_verify 2>/dev/null; then
    bad 'stale-other-label image enabled the fallback'
else
    ok 'stale other image label refuses the fallback'
fi
labels_match yes

# A bogus EXMBO_SNAPSHOT_IMAGE_ID value alone cannot enable the fallback.
fallback_off
if ubuntu_snapshot_verify 2>/dev/null; then
    bad 'fallback enabled without the build-portable image decision'
else
    ok 'fallback requires the build-portable image-reuse decision'
fi
fallback_on

# 429 and 500 are transport outages and may use the cache.
CURL_MODE=429
if out=$(ubuntu_snapshot_verify 2>"$TMP/v3-429.err"); then
    grep -q 'unavailable (HTTP 429); verified from cache' <<<"$out" &&
        ok 'HTTP 429 falls back to the verified cache' || bad '429 fallback message'
else
    bad "429 fallback failed: $(cat "$TMP/v3-429.err")"
fi
CURL_MODE=500
if out=$(ubuntu_snapshot_verify 2>"$TMP/v3-500.err"); then
    grep -q 'unavailable (HTTP 500); verified from cache' <<<"$out" &&
        ok 'HTTP 500 falls back to the verified cache' || bad '500 fallback message'
else
    bad "500 fallback failed: $(cat "$TMP/v3-500.err")"
fi
CURL_MODE=503

# A redirect is not an outage: refuse without consulting the cache.
CURL_MODE=302
if out=$(ubuntu_snapshot_verify 2>"$TMP/v3-302.err"); then
    bad 'HTTP 302 was accepted'
else
    ok 'HTTP redirect refuses'
fi
grep -q 'HTTP 302 redirect refused' "$TMP/v3-302.err" &&
    ok 'redirect refusal is explicit' || bad 'redirect refusal message'
grep -q 'verified from cache' <<<"$out" && bad 'redirect fell back to the cache' || ok 'redirect never consulted the cache'

# curl exit 63 (size cap) is a hard failure.
CURL_MODE=oversize
if out=$(ubuntu_snapshot_verify 2>"$TMP/v3-size.err"); then
    bad 'oversize response was accepted'
else
    ok 'oversize response refuses'
fi
grep -q 'size cap exceeded' "$TMP/v3-size.err" && ok 'size-cap refusal is explicit' || bad 'size-cap refusal message'
grep -q 'verified from cache' <<<"$out" && bad 'size-cap failure fell back to the cache' || ok 'size-cap failure never consulted the cache'
CURL_MODE=503

# Transport failure, current image, but the cache is absent.
rm -rf -- "$EXMBO_SNAPSHOT_CACHE_DIR"
if ubuntu_snapshot_verify 2>"$TMP/v2-nocache.err"; then
    bad 'transport failure with no cache was accepted'
else
    ok 'transport failure with no cache refuses'
fi
grep -q 'verified cache did not verify' "$TMP/v2-nocache.err" &&
    ok 'missing-cache refusal is explicit' || bad 'missing-cache refusal message'

# Forced online: transport failure is fatal even with a good cache and image.
build_snapshot_cache
export EXMBO_SNAPSHOT_VERIFY=online
if out=$(ubuntu_snapshot_verify 2>"$TMP/v2-forced.err"); then
    bad 'forced online accepted the cache fallback'
else
    ok 'forced online refuses on a transport failure'
fi
grep -q 'EXMBO_SNAPSHOT_VERIFY=online forbids the cache fallback' "$TMP/v2-forced.err" &&
    ok 'forced-online refusal is explicit' || bad 'forced-online refusal message'
unset EXMBO_SNAPSHOT_VERIFY

# A hash mismatch from the live snapshot refuses immediately, even with a good cache.
before_hash=$(sha256sum "$cache_dir/noble.InRelease" | awk '{print $1}')
CURL_MODE=badbytes
if out=$(ubuntu_snapshot_verify 2>"$TMP/v2-drift.err"); then
    bad 'live hash mismatch was accepted'
else
    ok 'live hash mismatch refuses'
fi
grep -q 'live snapshot did not match the pinned indices' "$TMP/v2-drift.err" &&
    ok 'live drift refusal says no cache fallback' || bad 'live drift refusal message'
grep -q 'verified from cache' <<<"$out" && bad 'live hash mismatch consulted the cache' || ok 'live hash mismatch never consulted the cache'
[[ $(sha256sum "$cache_dir/noble.InRelease" | awk '{print $1}') == "$before_hash" ]] &&
    ok 'failed online verification did not overwrite the cache' || bad 'failed online verification rewrote the cache'

# A bad OpenPGP signature on the live fetch refuses immediately, with a good cache present.
CURL_MODE=ok
: > "$GPGV_FAIL"
if out=$(ubuntu_snapshot_verify 2>"$TMP/v2-sig.err"); then
    bad 'live signature failure was accepted'
else
    ok 'live signature failure refuses'
fi
grep -q 'OpenPGP signature failed' "$TMP/v2-sig.err" && ok 'live signature refusal is explicit' || bad 'live signature refusal message'
grep -q 'verified from cache' <<<"$out" && bad 'signature failure consulted the cache' || ok 'signature failure never consulted the cache'
rm -f "$GPGV_FAIL"

# A bad signature on the cached copy refuses the fallback.
CURL_MODE=503
: > "$GPGV_FAIL"
if ubuntu_snapshot_verify 2>"$TMP/v2-cache-sig.err"; then
    bad 'cached signature failure was accepted'
else
    ok 'cached signature failure refuses'
fi
rm -f "$GPGV_FAIL"

# HTTP 404 is an error, not an outage: no fallback.
CURL_MODE=404
if out=$(ubuntu_snapshot_verify 2>/dev/null); then
    bad 'HTTP 404 fell back to the cache'
else
    ok 'non-outage HTTP error refuses without fallback'
fi

# Symlinked cache parent is refused.
rm -rf "$TMP/link-real" "$TMP/link-root"
build_snapshot_cache
mv "$EXMBO_SNAPSHOT_CACHE_DIR" "$TMP/link-real"
ln -s "$TMP/link-real" "$TMP/link-root"
CURL_MODE=503
if EXMBO_SNAPSHOT_CACHE_DIR=$TMP/link-root ubuntu_snapshot_verify 2>"$TMP/v2-link.err"; then
    bad 'symlinked cache parent was accepted'
else
    ok 'symlinked cache parent is refused'
fi
grep -q 'symlinked snapshot cache path' "$TMP/v2-link.err" &&
    ok 'symlink refusal is explicit' || bad 'symlink refusal message'
rm -rf "$TMP/link-real" "$TMP/link-root"

# Read-side modes are enforced.
build_snapshot_cache
chmod 755 "$cache_dir"
if ubuntu_snapshot_verify 2>"$TMP/v2-dirmode.err"; then
    bad '0755 cache directory was accepted'
else
    ok 'cache directory must be 0700'
fi
chmod 700 "$cache_dir"
chmod 644 "$cache_dir/noble.InRelease"
if ubuntu_snapshot_verify 2>"$TMP/v2-filemode.err"; then
    bad '0644 cache file was accepted'
else
    ok 'cache file must be 0600'
fi
chmod 600 "$cache_dir/noble.InRelease"

# Unsafe cache bases are refused.
for bad_base in relative/cache "$TMP/a/../snapshot-cache" "$TMP/bad"$'\n'"name"; do
    if EXMBO_SNAPSHOT_CACHE_DIR=$bad_base ubuntu_snapshot_verify 2>"$TMP/v2-base.err"; then
        bad "unsafe cache base accepted: $bad_base"
    else
        ok 'unsafe cache base refused'
    fi
done
grep -q 'unsafe snapshot cache path' "$TMP/v2-base.err" && ok 'unsafe-base refusal is explicit' || bad 'unsafe-base refusal message'

# A forced rebuild never uses the fallback.
build_snapshot_cache
EXMBO_REBUILD_IMAGE=1
if ubuntu_snapshot_verify 2>/dev/null; then
    bad 'forced rebuild used the cache fallback'
else
    ok 'forced rebuild refuses without the live snapshot'
fi
unset EXMBO_REBUILD_IMAGE

# Optional Packages.xz cache: stored online, used on an outage, mode-enforced.
export EXMBO_VERIFY_SNAPSHOT_PACKAGES=1
rm -rf -- "$EXMBO_SNAPSHOT_CACHE_DIR"
CURL_MODE=ok
if ubuntu_snapshot_verify 2>"$TMP/v2-pkg-online.err"; then
    ok 'Packages.xz set verifies online'
else
    bad "Packages.xz online failed: $(cat "$TMP/v2-pkg-online.err")"
fi
grep -q -- '--max-filesize 536870912' "$CURL_ARGS" && ok 'Packages.xz download has a 512 MiB cap' || bad 'Packages.xz size cap'
[[ -f $cache_dir/noble.main.Packages.xz && $(stat -c %a "$cache_dir/noble.main.Packages.xz") == 600 ]] &&
    ok 'verified Packages.xz files are cached 0600' || bad 'Packages.xz not stored 0600'
CURL_MODE=503
if out=$(ubuntu_snapshot_verify 2>"$TMP/v2-pkg-503.err"); then
    grep -q 'verified from cache' <<<"$out" && ok 'Packages.xz cache used on an outage' || bad 'Packages fallback not reported'
else
    bad "Packages.xz fallback failed: $(cat "$TMP/v2-pkg-503.err")"
fi
chmod 644 "$cache_dir/noble-security.multiverse.Packages.xz"
if ubuntu_snapshot_verify 2>/dev/null; then
    bad '0644 Packages.xz was accepted'
else
    ok 'cached Packages.xz must be 0600'
fi

# Invalid mode value.
if EXMBO_SNAPSHOT_VERIFY=bogus ubuntu_snapshot_verify 2>"$TMP/v2-mode.err"; then
    bad 'invalid EXMBO_SNAPSHOT_VERIFY accepted'
else
    ok 'invalid EXMBO_SNAPSHOT_VERIFY refused'
fi
grep -q 'invalid EXMBO_SNAPSHOT_VERIFY' "$TMP/v2-mode.err" && ok 'invalid mode message is explicit' || bad 'invalid mode message'

unset EXMBO_SNAPSHOT_CACHE_DIR EXMBO_UBUNTU_KEYRING EXMBO_VERIFY_SNAPSHOT_PACKAGES
unset EXMBO_SNAPSHOT_VERIFY EXMBO_SNAPSHOT_IMAGE_ID EXMBO_REBUILD_IMAGE SOURCE
unset -f curl
rm -f "$TMP/bin/gpgv" "$TMP/bin/podman" "$TMP/bin/curl"

echo
echo "supply-chain tests: $pass passed, $fail failed, $skip skipped"
if (( release && skip > 0 )); then
    echo "release mode: $skip skipped check(s) are failures" >&2
    exit 1
fi
(( fail == 0 ))
