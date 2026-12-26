#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
# --test builds into its own out-test/ tree so the host toolchain cannot overwrite the portable
# runtime or its manifest. Explicit legacy/host builds invalidate the portable provenance so the
# up-to-date shortcut cannot reuse host bytes.
OUT=out
if [[ ${1:-} == --test ]]; then
    OUT=out-test
elif [[ -n ${EXMBO_HOST_TOOLCHAIN:-} || -n ${EXMBO_NO_CONTAINER:-} || ${EXMBO_PORTABLE:-1} == 0 ]]; then
    rm -f out/portable.sha256 .agent-work/deck-deploy/portable-stage-current.txt
fi
mkdir -p "$OUT"
# Windows: MSYS2 CLANG64 (packages in packaging/windows/README.md). The GPU library is static
# there and CMake links exmbo.exe as well; no PGO (GCC-only flags), LTO off by default.
case $(uname -s) in
MINGW*|MSYS*)
    # shellcheck source=msys2-env.sh
    source ./msys2-env.sh
    for tool in clang cmake ninja pkg-config; do
        command -v "$tool" >/dev/null || { echo "Need $tool from MSYS2 CLANG64 (packaging/windows/README.md)." >&2; exit 1; }
    done
    cmake -S gpu -B $OUT/gpu -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DEXMBO_PGO=off \
        -DEXMBO_LTO="${EXMBO_LTO:-OFF}" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ >/dev/null
    echo "GPU library and loader: LTO ${EXMBO_LTO:-OFF}"
    if ! ninja -C $OUT/gpu exmbo exmbo-gpu-capabilities > $OUT/gpu-build.log 2>&1; then
        grep -v '^\[' $OUT/gpu-build.log | tail -40 >&2
        echo "Build failed (full log: $OUT/gpu-build.log)" >&2; exit 1
    fi
    cp $OUT/gpu/exmbo.exe $OUT/gpu/exmbo-gpu-capabilities.exe $OUT/
    echo "Built $PWD/$OUT/exmbo.exe"
    exit 0
    ;;
esac
# Portable default: normal runtime builds go through the Deck image, so desktop and Deck
# share one toolchain and the GLIBC 2.38 / GLIBCXX 3.4.32 ceilings. Host-native development
# builds (and the existing --test suite) remain available with EXMBO_HOST_TOOLCHAIN=1.
# build-portable.sh snapshots/builds under .agent-work and installs the same bytes into out/.
[[ ${1:-} == --test ]] && export EXMBO_HOST_TOOLCHAIN=1
if [[ ${1:-} != --test && -z ${EXMBO_HOST_TOOLCHAIN:-} && -z ${EXMBO_NO_CONTAINER:-} && ${EXMBO_PORTABLE:-1} != 0 ]] &&
   [[ -f Containerfile.deck ]]; then
    command -v podman >/dev/null || {
        echo 'Portable build needs podman; set EXMBO_HOST_TOOLCHAIN=1 for the legacy host build.' >&2
        exit 1
    }
    exec bash "$PWD/build-portable.sh" "$@"
fi
if [[ -z ${CC:-} ]]; then
    CC=$(command -v cc || command -v gcc || true)
    if [[ -z $CC ]]; then
        for candidate in /nix/store/*-gcc-wrapper-*/bin/gcc; do
            if [[ -x $candidate ]]; then CC=$candidate; break; fi
        done
    fi
fi
if [[ -z ${CC:-} ]]; then echo 'Install GCC/Clang or set CC.' >&2; exit 1; fi
# A host without the GPU library's development packages (fmt, Boost, ...) builds in the
# local container image instead (build-container.sh, Containerfile.build), when podman is there:
# run.sh calls this at every start, and a host CMake run on the container's $OUT/gpu fails.
# EXMBO_NO_CONTAINER=1 keeps the host build.
if [[ ! -f /run/.containerenv && -z ${EXMBO_NO_CONTAINER:-} && -f Containerfile.build ]] &&
    command -v podman >/dev/null && ! pkg-config --exists fmt 2>/dev/null; then
    # Starting the container takes a minute or two: skipped when nothing changed since the last build.
    if [[ -x $OUT/exmbo && -f $OUT/gpu/libexmbogpu.so ]] && [[ -z $(find src gpu/shim gpu/shadps4 gpu/bbnet \
        gpu/third_party/httplib \
        gpu/CMakeLists.txt build.sh container-build-inner.sh Containerfile.build -newer $OUT/exmbo -print -quit 2>/dev/null) ]] &&
        # ...and the host still has its libraries (a distribution upgrade replaces FFmpeg's sonames).
        ! ldd $OUT/exmbo $OUT/gpu/libexmbogpu.so 2>/dev/null | grep -q 'not found'; then
        echo 'Build: up to date'
        exit 0
    fi
    exec bash build-container.sh "$@"
fi
# Dependencies come from pkg-config (Vulkan loader/headers, SDL3). On NixOS the
# environment is provided by shell.nix; re-enter it automatically if needed.
if ! { command -v pkg-config >/dev/null && pkg-config --exists vulkan sdl3 && command -v cmake >/dev/null && command -v ninja >/dev/null; }; then
    if [[ -z ${EXMBO_IN_NIX_SHELL:-} ]] && command -v nix-shell >/dev/null; then
        exec env EXMBO_IN_NIX_SHELL=1 nix-shell shell.nix --run "bash build.sh $*"
    fi
    echo 'Need pkg-config with vulkan and sdl3, cmake and ninja (see shell.nix).' >&2; exit 1
fi
read -r -a includes <<< "$(pkg-config --cflags vulkan sdl3 libavcodec libavutil libswscale)"
read -r -a libraries <<< "$(pkg-config --libs vulkan sdl3 libavcodec libavutil libswscale)"
# GPU library (shadPS4 video core + drivers), built by CMake into $OUT/gpu/libexmbogpu.so.
# EXMBO_PGO: generate (instrumented build that writes pgo/ while the game runs), use, off.
# Default: use the profile in pgo/ when there is one. EXMBO_LTO=OFF disables link-time optimization.
pgo=${EXMBO_PGO:-}
if [[ -z $pgo ]]; then
    if [[ -n $(find pgo -name '*.gcda' -print -quit 2>/dev/null) ]]; then pgo=use; else pgo=off; fi
fi
mkdir -p pgo
# Third-party trees (gpu/third_party, third_party/LibAtrac9) are committed, with this port's
# FSR-Vulkan changes already in place; gpu/patches/fsr-vulkan keeps the diff for review.
net_args=()
requested_net=0
if [[ ${EXMBO_NET:-ON} != OFF ]]; then
    requested_net=1
fi
# Owned online artifacts are invalidated before every early exit (net-deps, CMake, GPU), not
# only in the module branch: a failed ON build or an OFF build must not leave old evidence or a
# loadable stale module/server behind. Preserve the GPU library and the core binary.
rm -f "$OUT/gpu/online-module.evidence" "$OUT/gpu/libexmbonet.so" "$OUT/gpu/gvnet-server"
if (( requested_net )); then
    net_deps=${EXMBO_NET_DEPS_ROOT:-$PWD/.agent-work/net-deps/linux}
    if [[ ! -x $net_deps/bin/protoc ]]; then
        echo "Network dependencies missing at $net_deps." >&2
        echo "Run packaging/net-deps/build.sh linux, or set EXMBO_NET=OFF for an offline build." >&2
        exit 1
    fi
    net_args=(-DEXMBO_NET=ON -DEXMBO_NET_DEPS_ROOT="$net_deps")
else
    net_args=(-DEXMBO_NET=OFF)
fi
cmake -S gpu -B $OUT/gpu -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DEXMBO_PGO="$pgo" \
    -DEXMBO_LTO="${EXMBO_LTO:-ON}" -DEXMBO_PGO_DIR="$PWD/pgo" \
    -DEXMBO_TEST_NET="${EXMBO_TEST_NET:-OFF}" "${net_args[@]}" > $OUT/gpu-configure.log 2>&1 || {
    tail -40 $OUT/gpu-configure.log >&2
    echo "CMake configure failed (full log: $OUT/gpu-configure.log)" >&2; exit 1
}
online_configure=$(grep -m1 'Online module:' $OUT/gpu-configure.log || true)
echo "GPU library: PGO $pgo, LTO ${EXMBO_LTO:-ON}"
# A failed GPU build must stop here: an older libexmbogpu.so would otherwise be used silently.
if ! ninja -C $OUT/gpu exmbogpu > $OUT/gpu-build.log 2>&1; then
    grep -v '^\[' $OUT/gpu-build.log | tail -40 >&2
    echo "GPU library build failed (full log: $OUT/gpu-build.log)" >&2; exit 1
fi
# Online module (libexmbonet.so) and its matching server (gvnet-server). When EXMBO_NET=ON
# (the default, and the gate's mode) both targets and fresh artifacts are required: a configured
# online build may not pass as a core-only/offline build. EXMBO_NET=OFF is a legitimate explicit
# offline build and prints a named skip. The owned artifacts were already removed above, before
# any early exit; never touch the GPU library, the core binary, saves or any unknown file.
if (( ! requested_net )); then
    echo "Online module skipped: EXMBO_NET=OFF; offline build (online acceptance not claimed)" >&2
else
    gpu_targets=$(ninja -C "$OUT/gpu" -t targets all 2>/dev/null || true)
    if ! grep -q '^exmbonet:' <<<"$gpu_targets"; then
        echo "Online module required (EXMBO_NET=ON) but target 'exmbonet' is absent (configure: ${online_configure:-unknown}); online build cannot be accepted." >&2
        tail -40 "$OUT/gpu-configure.log" >&2
        exit 1
    fi
    module_start=$(date +%s)
    for target in exmbonet gvnet-server; do
        if ! ninja -C "$OUT/gpu" "$target" >> "$OUT/gpu-build.log" 2>&1; then
            grep -v '^\[' "$OUT/gpu-build.log" | tail -40 >&2
            echo "Online module build failed: $target (full log: $OUT/gpu-build.log)" >&2
            exit 1
        fi
    done
    for artifact in "$OUT/gpu/libexmbonet.so" "$OUT/gpu/gvnet-server"; do
        if [[ ! -f $artifact ]]; then
            echo "Online module build did not produce $artifact; online build cannot be accepted." >&2
            exit 1
        fi
        if [[ $(stat -c %Y "$artifact") -lt $module_start ]]; then
            echo "Online module artifact is not fresh: $artifact" >&2
            exit 1
        fi
    done
    if [[ ! -x $OUT/gpu/gvnet-server ]]; then
        echo "Online server is not executable: $OUT/gpu/gvnet-server" >&2
        exit 1
    fi
    # Fail closed if the module was not linked against the pinned OpenSSL (patch 0).
    EXMBO_NET_DEPS_ROOT=${net_deps:-} tests/net-deps-version-assert.sh "$OUT/gpu/libexmbonet.so"
    # The runtime calls exactly these four entry points. The module is built with
    # -fvisibility=hidden, so the version script alone is not enough: a definition without
    # the visibility attribute keeps the name out of the dynamic table while the map and the
    # .def still list it. Both halves are checked here (nm is Linux/host-toolchain only, the
    # .def check is portable, which is the Windows export list).
    for sym in exmbonet_init exmbonet_resolve exmbonet_user_authenticated \
               exmbonet_connection_class_v3; do
        if command -v nm >/dev/null; then
            nm -D --defined-only "$OUT/gpu/libexmbonet.so" | grep -qw "$sym" || {
                echo "Online module does not export $sym" >&2; exit 1; }
        fi
        grep -qE "^[[:space:]]*$sym[[:space:]]*$" gpu/bbnet/exmbonet.def || {
            echo "exmbonet.def does not list $sym" >&2; exit 1; }
    done
    # The pre-ABI-3 entry point must not exist: a new runtime must not call the old layout.
    if command -v nm >/dev/null && nm -D --defined-only "$OUT/gpu/libexmbonet.so" |
            grep -qw exmbonet_connection_class; then
        echo "Online module still exports the old exmbonet_connection_class" >&2; exit 1
    fi
    if grep -qE "^[[:space:]]*exmbonet_connection_class[[:space:]]*$" gpu/bbnet/exmbonet.def; then
        echo "exmbonet.def still lists the old exmbonet_connection_class" >&2; exit 1
    fi
    # Mandatory provenance: exact source SHA, declared clean scope, build flags, artifact hashes
    # and mtimes. In a real git worktree derive HEAD and the worktree status directly (including
    # untracked files) and compare any supplied SHA. Without .git (the gate container, a git
    # archive) trust only an explicitly declared gate-pinned export: EXMBO_SOURCE_SHA plus
    # EXMBO_SOURCE_CLEAN=gate-tracked-only. That records the gate's tracked-only clean scope and
    # never claims the whole worktree (including untracked files) is clean. No evidence is
    # written otherwise.
    source_sha=${EXMBO_SOURCE_SHA:-}
    head_sha=$(git -C "$PWD" rev-parse HEAD 2>/dev/null || true)
    if [[ -n $head_sha ]]; then
        source_origin=git
        source_clean_scope=worktree
        if [[ -n $source_sha && $source_sha != "$head_sha" ]]; then
            echo "Online source SHA $source_sha does not match HEAD $head_sha" >&2; exit 1
        fi
        source_sha=$head_sha
        if [[ -z $(git -C "$PWD" status --porcelain 2>/dev/null) ]]; then
            source_clean=1
        else
            source_clean=0
        fi
    else
        source_origin=gate-env
        source_clean_scope=tracked-only
        if [[ -z $source_sha ]]; then
            echo "Online build provenance requires EXMBO_SOURCE_SHA from the gate or a git worktree." >&2
            exit 1
        fi
        source_clean=${EXMBO_SOURCE_CLEAN:-}
        if [[ $source_clean != gate-tracked-only ]]; then
            echo "Online build provenance without .git requires EXMBO_SOURCE_CLEAN=gate-tracked-only (no whole-worktree clean claim)." >&2
            exit 1
        fi
    fi
    if [[ $source_clean == 0 ]]; then
        echo "Online build provenance rejects a dirty git worktree." >&2
        exit 1
    fi
    module_sha=$(sha256sum "$OUT/gpu/libexmbonet.so" | awk '{print $1}')
    server_sha=$(sha256sum "$OUT/gpu/gvnet-server" | awk '{print $1}')
    module_mtime=$(stat -c %Y "$OUT/gpu/libexmbonet.so")
    server_mtime=$(stat -c %Y "$OUT/gpu/gvnet-server")
    evidence=$OUT/gpu/online-module.evidence
    {
        printf 'source_sha=%s\n' "$source_sha"
        printf 'source_clean=%s\n' "$source_clean"
        printf 'source_origin=%s\n' "$source_origin"
        printf 'source_clean_scope=%s\n' "$source_clean_scope"
        printf 'net=ON\n'
        printf 'build_type=RelWithDebInfo\n'
        printf 'lto=%s\n' "${EXMBO_LTO:-ON}"
        printf 'pgo=%s\n' "$pgo"
        printf 'test_net=%s\n' "${EXMBO_TEST_NET:-OFF}"
        printf 'net_deps=%s\n' "${net_deps:-default}"
        printf 'module_start=%s\n' "$module_start"
        printf 'exmbonet_sha256=%s\n' "$module_sha"
        printf 'gvnet_server_sha256=%s\n' "$server_sha"
        printf 'exmbonet_mtime=%s\n' "$module_mtime"
        printf 'gvnet_server_mtime=%s\n' "$server_mtime"
    } > "$evidence"
    cat "$evidence"
fi
# $ORIGIN/gpu: packaged copies keep the library next to the binary without patching it.
gpu=(-L$OUT/gpu -lexmbogpu -Wl,-rpath,'$ORIGIN/gpu' -Wl,-rpath,"$PWD/$OUT/gpu" -rdynamic)
runtime=(src/runtime*.c)
# Third-party decoders: compiled once, without this project's -Werror policy.
atrac9=(third_party/LibAtrac9/C/src/*.c)
if [[ ! -f $OUT/libatrac9.a || -n $(find third_party/LibAtrac9/C/src -newer $OUT/libatrac9.a -name '*.c') ]]; then
    rm -rf $OUT/atrac9 && mkdir -p $OUT/atrac9
    for source in "${atrac9[@]}"; do "$CC" -std=c99 -O2 -g -w -c "$source" -o "$OUT/atrac9/$(basename "${source%.c}").o"; done
    ar rcs $OUT/libatrac9.a $OUT/atrac9/*.o
fi
# NGS2 (C++, src/ngs2; CMake builds it on Windows): the probe links libstdc++ for it.
CXX=${CXX:-$(command -v c++ || command -v g++ || true)}
mkdir -p $OUT/ngs2
ngs2=()
for source in src/ngs2/*.cpp; do
    ngs2+=("$OUT/ngs2/$(basename "${source%.cpp}").o")
    "$CXX" -std=c++20 -O2 -g -Ithird_party/LibAtrac9/C/src -c "$source" -o "${ngs2[-1]}"
done
# std::terminate reports (crash_handler_cpp.cpp): compiled separately, linked only with the probe
# (the runtime tests below link "${ngs2[@]}" and do not need the crash handler).
"$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -c src/crash_handler_cpp.cpp -o $OUT/crash_handler_cpp.o
# isa_emulate runs inside guest code: no XMM/YMM.
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mgeneral-regs-only -c src/isa_emulate.c -o $OUT/isa_emulate.o
# Log-only desync check (runtime_desync_check.c): off in a public release build, on in the
# tester/private builds. EXMBO_DESYNC_CHECK=0/1 overrides it at run time. A build that does not
# name its flavour is a public build.
desync_default=${EXMBO_DESYNC_DEFAULT_ON:-}
if [[ -z $desync_default ]]; then
    desync_default=0
    case ${EXMBO_BUILD_FLAVOUR:-public} in
        private|tester) desync_default=1 ;;
    esac
fi
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -no-pie -DEXMBO_DESYNC_DEFAULT_ON=$desync_default "${includes[@]}" -I. -Isrc src/probe.c src/crash_handler.c "${runtime[@]}" src/cpu_check.c src/env_compat.c src/vulkan_smoke.c $OUT/isa_emulate.o src/isa_rewrite.c "${ngs2[@]}" $OUT/crash_handler_cpp.o $OUT/libatrac9.a -lstdc++ -lm "${gpu[@]}" "${libraries[@]}" -o $OUT/exmbo
echo "Built $PWD/$OUT/exmbo"
# GPU check for run.sh (live_resolution=auto): links only the Vulkan loader.
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -Igpu/shadps4 -Isrc tools/gpu_capabilities.c src/env_compat.c "${libraries[@]}" -o $OUT/exmbo-gpu-capabilities
if [[ ${1:-} == --test ]]; then
    # Packaging checks that need no build: the AppImage entry script's environment (host tools must
    # not load the bundled libs) and the plugin staging pins (allow-list, stale, OS filter).
    mkdir -p "$OUT/tmp"
    TMPDIR=${TMPDIR:-$OUT/tmp} python3 packaging/linux/test_apprun.py
    TMPDIR=${TMPDIR:-$OUT/tmp} bash packaging/release/test_stage-plugins.sh
    echo "== test: diag-bridge-export"
    python3 -I tests/diag_bridge_export_test.py
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_pad.c "${libraries[@]}" -o $OUT/pad-test
    $OUT/pad-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_pad_coop.c "${libraries[@]}" -o $OUT/pad-coop-test
    $OUT/pad-coop-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_pad_index.c "${libraries[@]}" -o $OUT/pad-index-test
    $OUT/pad-index-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -Igpu/shim tests/test_window_title.cpp -o $OUT/window-title-test
    $OUT/window-title-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_pad_map.c "${libraries[@]}" -lm -o $OUT/pad-map-test
    $OUT/pad-map-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_title_quit.c "${libraries[@]}" -o $OUT/title-quit-test
    $OUT/title-quit-test
    # Online-path regression tests: keep these before the video/audio decoder tests, which abort
    # the suite on this host (tests/test_videodec.c's H.264 fixture); a decoder failure must not
    # hide whether the NP/auth and sign-in-dialog contracts still link and pass.
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_services.c -o $OUT/services-test
    EXMBO_TEST_OUT=$OUT $OUT/services-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_np_auth.c -o $OUT/np-auth-test
    $OUT/np-auth-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_matching2_pending.cpp -o $OUT/matching2-pending-test
    $OUT/matching2-pending-test
    # Peer-handshake starts are queued from the ShadNet reader thread and resolved on the worker
    # (K17: an inline start waited its whole 1 s budget on every join).
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc \
        tests/test_matching2_restart_queue.cpp -o $OUT/matching2-restart-queue-test
    $OUT/matching2-restart-queue-test
    # ... and the call sites are held to that shape: the queue test cannot see a revert to an
    # inline start in the reply/member-joined callbacks.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Isrc \
        tests/test_matching2_notify_path.cpp -o $OUT/matching2-notify-path-test
    $OUT/matching2-notify-path-test
    # The gvnet-server predicate suite (security filters, one room list, STUN binding rules;
    # tests/gvnet_server_test.cpp is included by gvnet_server.cpp under GVNET_TEST). The target
    # exists only when the online module was configured, so an offline build skips it with a note
    # exactly like the module itself — never silently passes.
    gpu_test_targets=$(ninja -C $OUT/gpu -t targets all 2>/dev/null || true)
    if grep -q '^gvnet-server-predicate-test:' <<<"$gpu_test_targets"; then
        ninja -C $OUT/gpu gvnet-server-predicate-test >> $OUT/gpu-build.log 2>&1
        $OUT/gpu/gvnet-server-predicate-test
    else
        echo "gvnet-server predicate suite skipped: online module not built" >&2
    fi
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/include -Igpu/bbnet/shadps4 -Igpu/shim -Igpu/shadps4 -Isrc \
        tests/test_matching2_peer_scan.cpp -o $OUT/matching2-peer-scan-test
    $OUT/matching2-peer-scan-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/include -Igpu/bbnet/shadps4 -Igpu/shim -Igpu/shadps4 -Isrc \
        tests/test_matching2_relay_view.cpp -o $OUT/matching2-relay-view-test
    $OUT/matching2-relay-view-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/include -Igpu/bbnet/shadps4 -Igpu/shim -Igpu/shadps4 -Isrc \
        tests/test_matching2_relay_dispatch.cpp -o $OUT/matching2-relay-dispatch-test
    $OUT/matching2-relay-dispatch-test
    # Review R2 item 1: the internal plane (vport 0xFFFF) is reachable by any sender. These are
    # the source rules for the STUN echo, the echo ping/pong, 0x07/0x10, the mapped_addr field and
    # the per-source receive cap, forged case and legitimate path each.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/include -Igpu/bbnet/shadps4 -Igpu/shim -Igpu/shadps4 -Isrc \
        tests/test_internal_plane_policy.cpp -o $OUT/internal-plane-policy-test
    $OUT/internal-plane-policy-test
    # Four-member room through the production relay core with per-link loss/duplication/
    # reordering, a port-0 destination, a mid-session endpoint change and host departure.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_relay_faults.cpp -o $OUT/p2p-relay-faults-test
    $OUT/p2p-relay-faults-test
    # Per-peer input-stream coverage (the redundant window arithmetic behind net-diag's
    # "highest input frame / missed frames" fields).
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_input_window_test.cpp -o $OUT/p2p-input-window-test
    $OUT/p2p-input-window-test
    # Bounded relay-health table: eviction order and when a peer's stats are reported.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_peer_health_test.cpp -o $OUT/p2p-peer-health-test
    $OUT/p2p-peer-health-test
    # Ordered input channel state machine (p2p_input_channel.h): ordinal wrap, exactly-once,
    # in-order delivery, NACK cadence, bounded window and history, stall/fatal deadlines, and the
    # compat predicate. Header-only, no sockets.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_input_channel_test.cpp -o $OUT/p2p-input-channel-test
    echo "== test: p2p-input-channel-test"
    $OUT/p2p-input-channel-test
    # Queue admission for the ordered plane (DEDUPE-BOUNDARY-AUDIT T1/T3): the shared product
    # transaction TU (p2p_input_delivery.cpp) against the real P2PBoundedQueue and
    # P2PByteBudget. A commit may only cover the prefix the socket accepted, with no eviction.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_input_delivery_test.cpp \
        gpu/bbnet/shadps4/core/libraries/network/p2p_input_delivery.cpp \
        -o $OUT/p2p-input-delivery-test
    echo "== test: p2p-input-delivery-test"
    $OUT/p2p-input-delivery-test
    # The 4-seat gated-input harness: the product receive FIFO (p2p_queue.h) plus the guest
    # gate/ring/consumer model, driven through one lost datagram on the single-copy legs,
    # duplicates, a reorder, a hotspot-like loss pattern and a permanent cut. `legacy` asserts
    # the current wire behaviour (the defect, as a negative control) and `fixed` asserts the
    # ordered channel's behaviour. Deterministic: fixed latency, virtual clock, no sockets.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_input_split_test.cpp -o $OUT/p2p-input-split-test
    echo "== test: p2p-input-split-test (legacy, fixed, content, slim, onloss, relay, relay_raw)"
    $OUT/p2p-input-split-test legacy
    $OUT/p2p-input-split-test fixed
    $OUT/p2p-input-split-test content
    # The two alternative send strategies, measured against `fixed`: `slim` carries only the new
    # key and leans on the NACK, `onloss` adds one previous key only while a gap is open. Both
    # must be as correct as `fixed`; the runs print datagrams and bytes so the cost is comparable.
    $OUT/p2p-input-split-test slim
    $OUT/p2p-input-split-test onloss
    # The 12-09 topology: D reaches C only through A. `relay` is the fix (ordinal carried through
    # the relay member), `relay_raw` is the transport before it (raw bytes, no ordinal).
    $OUT/p2p-input-split-test relay
    $OUT/p2p-input-split-test relay_raw
    # WAN latency (60 ms round trip): the same drop, so the hold cost of each strategy is visible.
    $OUT/p2p-input-split-test fixed 30
    $OUT/p2p-input-split-test slim 30
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_connection_class_test.cpp -o $OUT/p2p-connection-class-test
    echo "== test: p2p-connection-class-test"
    $OUT/p2p-connection-class-test
    # Pre-battle RTT probe: 50 ms cadence, freshness, reset/identity, nonce replay and wrong
    # source, unknown/overflow peers, relay, multi-peer worst leg, LAN/jitter/loss.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_probe_test.cpp -o $OUT/p2p-probe-test
    echo "== test: p2p-probe-test"
    $OUT/p2p-probe-test
    # Transport wiring: the same p2p_probe_wiring.cpp p2p_sockets.cpp calls (Tick plan/send/
    # confirm outside the lock, Handle echo, AddMember rekey, FillClass, overflow recovery,
    # pre-reset loss epoch). Deleting the wiring body leaves this red.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_probe_wiring_test.cpp \
        gpu/bbnet/shadps4/core/libraries/network/p2p_probe_wiring.cpp \
        -o $OUT/p2p-probe-wiring-test
    echo "== test: p2p-probe-wiring-test"
    $OUT/p2p-probe-wiring-test
    # Last-mile glue: MakeOps<T> is the same callback table p2p_sockets.cpp builds; a fake
    # transport executes SendProbeForOps/known/observed/refresh plus Reset/SetRtt/NoteRelay.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_probe_glue_test.cpp \
        gpu/bbnet/shadps4/core/libraries/network/p2p_probe_wiring.cpp \
        -o $OUT/p2p-probe-glue-test
    echo "== test: p2p-probe-glue-test"
    $OUT/p2p-probe-glue-test
    # ABI write/no-write contract: short buffers and an old ABI-2 caller are refused with the
    # buffer untouched; a matching full buffer is filled.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_class_abi_test.cpp -o $OUT/p2p-class-abi-test
    echo "== test: p2p-class-abi-test"
    $OUT/p2p-class-abi-test
    # Runtime-side call: a module without the versioned symbol is never called; a short buffer is
    # refused; named refusals and the no-loss cap still hold.
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc \
        tests/runtime_net_class_test.c -o $OUT/runtime-net-class-test
    echo "== test: runtime-net-class-test"
    $OUT/runtime-net-class-test
    # The product's delegates to the tested wiring must remain present. The behavioural tests
    # above compile the wiring/glue TUs; these checks catch a deleted call site that would
    # otherwise leave them green.
    for call in \
        "P2PProbeWiring::AddMember(probe, probe_mutex" \
        "P2PProbeWiring::RemoveMember(probe, probe_mutex" \
        "P2PProbeWiring::Tick(probe, probe_mutex" \
        "P2PProbeWiring::Handle(probe, probe_mutex" \
        "P2PProbeWiring::FillClass(probe, probe_mutex" \
        "P2PProbeWiring::Reset(probe, probe_mutex" \
        "P2PProbeWiring::SetRtt(probe, probe_mutex" \
        "P2PProbeWiring::NoteRelay(probe, probe_mutex" \
        "P2PProbeWiring::MakeOps(this)"; do
        grep -qF "$call" gpu/bbnet/shadps4/core/libraries/network/p2p_sockets.cpp || {
            echo "p2p_sockets.cpp lost the wiring call: $call" >&2; exit 1; }
    done
    # Split / route episodes for a tester's log: a blackout that opens at one second and closes
    # with its length and battle frame, a seat's ordered-stream hole, a fatal channel once, route
    # changes (direct <-> relay, a different relay), non-members, the match end and an unknown
    # frame. Each case fails if the state machine does nothing or fires without a reason.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_split_log_test.cpp -o $OUT/p2p-split-log-test
    echo "== test: p2p-split-log-test"
    $OUT/p2p-split-log-test
    # The product's split/route and desync call sites must stay wired: the tested state machine
    # and the sampled hash are useless if the transport stops calling them.
    # Comment-insensitive: a commented-out call does not count, so `//` and `/* */` comments are
    # removed (R3 C5; an `#if 0` around the call is still invisible to this check, see
    # SPLITLOG-STATUS.md §7).
    perl -0777 -pe 's{/\*.*?\*/|//[^\n]*}{}gs' \
        gpu/bbnet/shadps4/core/libraries/network/p2p_sockets.cpp \
        > "$OUT/p2p_sockets_nocomment.cpp"
    for call in \
        "P2PSplitLog::Observe(" \
        "P2PSplitLog::EmitTickRows(" \
        "P2PSplitLog::ObserveSample(" \
        "SplitStateEmit(samples, now)" \
        "CloseSplitEpisodes();" \
        "DrainStateHashSends();" \
        "runtime_desync_rx(" \
        "sanctuary_net_diag_battle_frame()" \
        "SendInputNackFor(" \
        "SendRelayInputNack(" \
        "HandleRelayInputNack(" \
        "P2PInputWire::IsNackBody(" \
        "relay_core.PrepareControlSend(" \
        "EmitRelayControl();"; do
        grep -qF "$call" "$OUT/p2p_sockets_nocomment.cpp" || {
            echo "p2p_sockets.cpp lost the split/desync call: $call" >&2; exit 1; }
    done
    # The disband crash (2026-12-16): a present sample can have no roster entry, so the member
    # alias must go through the null-safe per-sample function. Strip every whitespace character,
    # newlines included, so a line break, spacing or a parenthesised member cannot hide the old
    # store; #if 0 is deliberately not stripped, so a disabled unsafe path is still caught. The
    # positive check above pins the production call.
    tr -d '[:space:]' < "$OUT/p2p_sockets_nocomment.cpp" > "$OUT/p2p_sockets_normalized.cpp"
    if grep -Eq 'state\.member=\(?member\)?->id' "$OUT/p2p_sockets_normalized.cpp"; then
        echo "p2p_sockets.cpp updates the split alias from a member that may be null" >&2
        exit 1
    fi
    sed -e 's|//.*$||' gpu/bbnet/shadps4/core/libraries/np/np_matching2/np_matching2_signaling.cpp \
        > "$OUT/matching2_signaling_nocomment.cpp"
    for call in "P2PSplitLog::FormatRelayExpired(" "P2PSetRoomSeatOrder(" \
                "\"relay_expired\""; do
        grep -qF "$call" "$OUT/matching2_signaling_nocomment.cpp" || {
            echo "np_matching2_signaling.cpp lost the route-logging call: $call" >&2; exit 1; }
    done
    # Per-seat wait attribution (net-diag): episodes, closed and open time, per-report deltas.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_input_wait_test.cpp -o $OUT/p2p-input-wait-test
    echo "== test: p2p-input-wait-test"
    $OUT/p2p-input-wait-test
    # H1 admission rules: 128 distinct vports from one peer fill the table, the 129th is dropped,
    # an existing channel still works at the cap, and a framed payload has no legacy fallback.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_input_table_test.cpp -o $OUT/p2p-input-table-test
    echo "== test: p2p-input-table-test"
    $OUT/p2p-input-table-test
    # The product's gated wire format (p2p_input_wire.h): the same PrepareFrames() that
    # p2p_sockets.cpp calls. 87/88 B are ordered, only the 0x144 mirror is unordered, one send
    # carries the current and two previous messages, and the NACK/retransmit frames are exact.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_input_wire_test.cpp -o $OUT/p2p-input-wire-test
    echo "== test: p2p-input-wire-test"
    $OUT/p2p-input-wire-test
    # The relay-only reverse channel (rc14): a relay-carried 4-byte NACK and its relayed answer,
    # through the production relay core, the real ordered channel and the real wire builders. The
    # 2 s blackout case must recover exactly once and in order, the rc13 reverse path (direct NACK)
    # must stay stuck at the gap and go fatal, and every malformed control body, unknown channel,
    # wrong relay, expired ordinal and budget case must be refused by name.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_relay_nack_test.cpp -o $OUT/p2p-relay-nack-test
    echo "== test: p2p-relay-nack-test"
    $OUT/p2p-relay-nack-test
    # Mixed-version refusal (compat_gate.h): the rc12-style peer (0 bits) that joins an rc13 room
    # must be refused with a readable message, and nothing may be appended to any seat.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/shadnet -Igpu/bbnet/shadps4/core/libraries/network \
        tests/compat_gate_test.cpp -o $OUT/compat-gate-test
    echo "== test: compat-gate-test"
    $OUT/compat-gate-test
    # Matching2 ownership and empty-world payload predicates, the ShadNet SocketHandle helper
    # and the HE-VAG decoder: small header-only checks that had no build/test entry.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/include -Igpu/bbnet/shadps4 -Igpu/shim -Igpu/shadps4 -Isrc \
        tests/test_matching2_ownership.cpp -o $OUT/matching2-ownership-test
    $OUT/matching2-ownership-test
    # Reconnect gate and refusal-report rate limit (a teardown reconnect and the 83-lines-per-second
    # storm of 2026-12-09).
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4/core/libraries/np \
        tests/test_np_retry_policy.cpp -o $OUT/np-retry-policy-test
    $OUT/np-retry-policy-test
    # The resume-token store a reconnect presents to keep its room seat. The server tests call the
    # login handler directly, so this is what pins the client-side capture (net-3 S3-1/S3-7).
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet/shadps4 -Igpu/shadps4 \
        tests/test_np_resume_token.cpp -o $OUT/np-resume-token-test
    $OUT/np-resume-token-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/include -Igpu/bbnet/shadps4 -Igpu/shim -Igpu/shadps4 -Isrc \
        tests/test_matching2_world_error.cpp -o $OUT/matching2-world-error-test
    $OUT/matching2-world-error-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/include -Igpu/bbnet/shadps4 -Igpu/shim -Igpu/shadps4 -Isrc \
        tests/test_shadnet_socket_handle.cpp -o $OUT/shadnet-socket-handle-test
    $OUT/shadnet-socket-handle-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -Isrc tests/test_vag.cpp -o $OUT/vag-test
    $OUT/vag-test
    # rc14 readback decisions: the stale serve order, the drop-before-free write-back, first-copy
    # priming (every first copy, the =0 toggle) and the battle-start diagnostics cooldown
    # (header-only, no device).
    for policy_test in readback-queue readback-policy diag-policy; do
        "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -Igpu/shadps4 \
            tests/test_${policy_test//-/_}.cpp -o $OUT/$policy_test-test
        $OUT/$policy_test-test
    done
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_runtime.c src/crash_handler.c "${runtime[@]}" "${ngs2[@]}" $OUT/libatrac9.a -lstdc++ -lm "${gpu[@]}" "${libraries[@]}" -o $OUT/runtime-test
    $OUT/runtime-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_file_mods.c -o $OUT/file-mods-test
    $OUT/file-mods-test
    # Crash reports for non-fault exits: std::terminate, abort and the frame formatting.
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_crash_handler.c src/crash_handler.c -o $OUT/crash-handler-test
    $OUT/crash-handler-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_crash_terminate.cpp src/crash_handler_cpp.cpp src/crash_handler.c -o $OUT/crash-terminate-test
    $OUT/crash-terminate-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_app0_layers.c -o $OUT/app0-layers-test
    $OUT/app0-layers-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_sema.c src/crash_handler.c "${runtime[@]}" "${ngs2[@]}" $OUT/libatrac9.a -lstdc++ -lm "${gpu[@]}" "${libraries[@]}" -o $OUT/sema-test
    $OUT/sema-test
    "$CC" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_content.c src/runtime_content.c -o $OUT/content-test
    $OUT/content-test
    # The save hooks a recomp plugin gets (SaveServ): loading once per start, released when save
    # data is terminated or the game quits (not on an unmount) (DECK-CONFLICT-20261214.md).
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_savedata_plugins.c src/runtime_savedata.c -o $OUT/savedata-plugins-test
    $OUT/savedata-plugins-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -DDLC_PROBE_TESTING -I. -Isrc tests/test_dlc_probe.c src/runtime_dlc_probe.c src/runtime_memory.c -o $OUT/dlc-probe-test
    $OUT/dlc-probe-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_mp3.c src/runtime_mp3.c $OUT/libatrac9.a -lm "${libraries[@]}" -o $OUT/mp3-test
    $OUT/mp3-test tests/data/sine.mp3
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_videodec.c "${libraries[@]}" -o $OUT/videodec-test
    $OUT/videodec-test tests/data/tiny.h264
    "$CC" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_json.c src/runtime_json.c -o $OUT/json-test
    $OUT/json-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_rtc_filetime.c -o $OUT/rtc-filetime-test
    $OUT/rtc-filetime-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_net.c -o $OUT/net-test
    $OUT/net-test
    # Opt-in online diagnostics: writer syntax/ABI, off-path guard, privacy (independent
    # salt/id, non-reproducible aliases), file modes and bounded-queue saturation.
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc -c src/runtime_rollback_diag.c \
        -o $OUT/runtime_rollback_diag.o
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -DRD_TESTING -I. -Isrc \
        -c src/runtime_rollback_diag.c -o $OUT/runtime_rollback_diag_test.o
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -DRD_TESTING -I. -Isrc \
        -c src/runtime_smart_delay.c -o $OUT/runtime_smart_delay_test.o
    # Log-only desync check: pointer normalisation (incl. the interior +4 case), the linear
    # consumed-frame keying across a wrap and a held frame, the forced-mismatch seam and the
    # receive-side rules
    # (match/mismatch/config/late/replay/wrong size/non-member/tail). The diag hook module calls
    # into it, so the object is linked into the net-diag test too.
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc -DDESYNC_TESTING \
        -c src/runtime_desync_check.c -o $OUT/runtime_desync_check_test.o
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -DRD_TESTING -DDESYNC_TESTING \
        -Igpu/shim -Isrc -Igpu/bbnet/shadps4/core/libraries/network \
        tests/net_diag_test.cpp gpu/shim/sanctuary_net_diag.cpp \
        $OUT/runtime_rollback_diag_test.o $OUT/runtime_smart_delay_test.o \
        $OUT/runtime_desync_check_test.o -o $OUT/net-diag-test
    tests/run-net-diag-test.sh $OUT/net-diag-test
    # The window-close exit ends a stuck process with the code it was given, running no handler.
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        tests/test_exit_deadline.cpp gpu/shim/sanctuary_exit.cpp -o $OUT/exit-deadline-test
    exit_rc=0; exit_out=$(timeout 10 $OUT/exit-deadline-test --now) || exit_rc=$?
    [ "$exit_rc" = 7 ]
    [ -z "$exit_out" ]
    exit_rc=0; exit_out=$(timeout 10 $OUT/exit-deadline-test --deadline) || exit_rc=$?
    [ "$exit_rc" = 9 ]
    [ -z "$exit_out" ]
    # The smart-delay store's page write-permission parser, on real host pages.
    [ "$($OUT/net-diag-test --guest-writable)" = "guest-writable-ok" ]
    # Connection-aware input delay: back-pointer verification, raise-only bounds and refusals.
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -DRD_TESTING -I. -Isrc \
        tests/test_smart_delay.c src/runtime_smart_delay.c -o $OUT/smart-delay-test
    $OUT/smart-delay-test
    # The knob is read once per process. rc13: unset/empty is `auto` (on, the shipped default),
    # explicit off/0/false is OFF, `on`/`forced` is forced (never a default), and an unknown value
    # must be OFF, never a silent enable.
    [ "$(env -u EXMBO_SMART_DELAY $OUT/smart-delay-test --knob)" = "1" ]
    [ "$(EXMBO_SMART_DELAY= $OUT/smart-delay-test --knob)" = "1" ]
    [ "$(EXMBO_SMART_DELAY=bogus $OUT/smart-delay-test --knob)" = "0" ]
    [ "$(EXMBO_SMART_DELAY=off $OUT/smart-delay-test --knob)" = "0" ]
    [ "$(EXMBO_SMART_DELAY=0 $OUT/smart-delay-test --knob)" = "0" ]
    [ "$(EXMBO_SMART_DELAY=false $OUT/smart-delay-test --knob)" = "0" ]
    [ "$(EXMBO_SMART_DELAY=auto $OUT/smart-delay-test --knob)" = "1" ]
    [ "$(EXMBO_SMART_DELAY=on $OUT/smart-delay-test --knob)" = "2" ]
    [ "$(EXMBO_SMART_DELAY=forced $OUT/smart-delay-test --knob)" = "2" ]
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc -DDESYNC_TESTING \
        tests/test_desync_check.c $OUT/runtime_desync_check_test.o -o $OUT/desync-check-test
    $OUT/desync-check-test
    # The check's own queue: a 0x25 flood evicts only itself, and a handshake pushed after it
    # still lands (design §7 check 10a, queue-isolation half).
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -Isrc \
        -Igpu/bbnet/shadps4/core/libraries/network \
        tests/p2p_state_hash_test.cpp -o $OUT/p2p-state-hash-test
    $OUT/p2p-state-hash-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_profiles.c -o $OUT/profiles-test
    EXMBO_TEST_OUT=$OUT $OUT/profiles-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mbmi -mlzcnt -mmovbe -I. -Isrc tests/test_isa_emulate.c $OUT/isa_emulate.o -o $OUT/isa-emulate-test
    $OUT/isa-emulate-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -c src/isa_rewrite.c -I. -Isrc -o $OUT/isa_rewrite.o
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mbmi -mlzcnt -I. -Isrc tests/test_isa_stub.c $OUT/isa_rewrite.o $OUT/isa_emulate.o -o $OUT/isa-stub-test
    # The fixture covers every record shape the scanners emit (including the widened short branch
    # and the chained pair whose STUB_ONLY partner carries no relocation). The table for the real
    # image is never committed -- it is the game's own instructions, and CONTRIBUTING says anything
    # that reads game data does it at run time from the player's dump -- so it is generated by
    # tests/test_isa_rewrite.py from out/boot-linked.bin and also loaded here when it is present.
    $OUT/isa-stub-test tests/data/isa_fixture.bin
    if [ -f $OUT/isa-rewrite.bin ]; then
        $OUT/isa-stub-test --loads $OUT/isa-rewrite.bin
    else
        echo "ISA: SKIP: the real table was not loaded: no $OUT/isa-rewrite.bin (the player's own" \
             "dump; python3 -m unittest discover -s tests -p test_isa_rewrite.py generates and loads it)"
    fi
    ninja -C $OUT/gpu settings-keep-test >> $OUT/gpu-build.log 2>&1 && (cd "$OUT" && gpu/settings-keep-test)
    ninja -C $OUT/gpu no-msaa-test >> $OUT/gpu-build.log 2>&1 && $OUT/gpu/no-msaa-test
fi
