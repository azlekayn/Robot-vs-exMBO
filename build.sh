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
    if [[ ! -f gpu/third_party/fsr-vulkan/CMakeLists.txt || ! -f gpu/third_party/imgui/imgui.h ||
          ! -f gpu/third_party/xbyak/xbyak/xbyak.h ]]; then
        git submodule update --init --recursive
    fi
    for patch in gpu/patches/fsr-vulkan/*.patch; do
        if ! git -C gpu/third_party/fsr-vulkan apply --reverse --check "$PWD/$patch" 2>/dev/null; then
            git -C gpu/third_party/fsr-vulkan apply "$PWD/$patch"
        fi
    done
    cmake -S gpu -B $OUT/gpu -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo -DEXMBO_PGO=off \
        -DEXMBO_LTO="${EXMBO_LTO:-OFF}" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ >/dev/null
    echo "GPU library and loader: LTO ${EXMBO_LTO:-OFF}"
    if ! ninja -C $OUT/gpu exmbo exmbo-gpu-capabilities > $OUT/gpu-build.log 2>&1; then
        grep -v '^\[' $OUT/gpu-build.log | tail -40 >&2
        echo 'Build failed (full log: $OUT/gpu-build.log)' >&2; exit 1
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
# Submodules (git clone --recursive, or: git submodule update --init) and this port's changes
# to FSR-Vulkan (gpu/patches/fsr-vulkan), applied to its working tree once.
if [[ ! -f gpu/third_party/fsr-vulkan/CMakeLists.txt || ! -f gpu/third_party/imgui/imgui.h ]]; then
    git submodule update --init --recursive
fi
for patch in gpu/patches/fsr-vulkan/*.patch; do
    if ! git -C gpu/third_party/fsr-vulkan apply --reverse --check "$PWD/$patch" 2>/dev/null; then
        git -C gpu/third_party/fsr-vulkan apply "$PWD/$patch"
    fi
done
net_args=()
if [[ ${EXMBO_NET:-ON} != OFF ]]; then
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
    echo 'CMake configure failed (full log: $OUT/gpu-configure.log)' >&2; exit 1
}
online_configure=$(grep -m1 'Online module:' $OUT/gpu-configure.log || true)
echo "GPU library: PGO $pgo, LTO ${EXMBO_LTO:-ON}"
# A failed GPU build must stop here: an older libexmbogpu.so would otherwise be used silently.
if ! ninja -C $OUT/gpu exmbogpu > $OUT/gpu-build.log 2>&1; then
    grep -v '^\[' $OUT/gpu-build.log | tail -40 >&2
    echo 'GPU library build failed (full log: $OUT/gpu-build.log)' >&2; exit 1
fi
# Online module (libexmbonet.so) and its matching server (gvnet-server): optional. They are
# configured only when their libraries (protobuf, nlohmann_json, OpenSSL, zlib, miniupnpc) are
# present, and a failure here must not stop the offline port from building. Say once, clearly,
# why online play is unavailable instead of leaving a silent gap.
# Not `ninja ... | grep -q`: grep exits after the first match, ninja gets SIGPIPE, and with
# pipefail above the successful match would look like a failure (the online targets were then
# silently skipped).
gpu_targets=$(ninja -C $OUT/gpu -t targets all 2>/dev/null || true)
if ! grep -q '^exmbonet:' <<<"$gpu_targets"; then
    case $online_configure in
    *'off ('*)
        reason=${online_configure#*off (}
        reason=${reason%)}
        ;;
    *'off'*) reason='disabled (EXMBO_NET=OFF)' ;;
    *)
        if grep -q '^EXMBO_NET:BOOL=OFF' $OUT/gpu/CMakeCache.txt 2>/dev/null; then
            reason='disabled (EXMBO_NET=OFF)'
        else
            reason='protobuf, nlohmann_json, OpenSSL, zlib or miniupnpc missing'
        fi
        ;;
    esac
    echo "Online module not built: $reason; online play unavailable" >&2
else
    for target in exmbonet gvnet-server; do
        if ! ninja -C $OUT/gpu "$target" >> $OUT/gpu-build.log 2>&1; then
            echo "Online module not built: $target failed; online play unavailable" >&2
            break
        fi
    done
    # Fail closed if the module was not linked against the pinned OpenSSL (patch 0).
    if [[ -f $OUT/gpu/libexmbonet.so ]]; then
        EXMBO_NET_DEPS_ROOT=${net_deps:-} tests/net-deps-version-assert.sh $OUT/gpu/libexmbonet.so
    fi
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
"$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -no-pie "${includes[@]}" -I. -Isrc src/probe.c src/crash_handler.c "${runtime[@]}" src/cpu_check.c src/env_compat.c src/vulkan_smoke.c $OUT/isa_emulate.o src/isa_rewrite.c "${ngs2[@]}" $OUT/crash_handler_cpp.o $OUT/libatrac9.a -lstdc++ -lm "${gpu[@]}" "${libraries[@]}" -o $OUT/exmbo
echo "Built $PWD/$OUT/exmbo"
# GPU check for run.sh (live_resolution=auto): links only the Vulkan loader.
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -Igpu/shadps4 -Isrc tools/gpu_capabilities.c src/env_compat.c "${libraries[@]}" -o $OUT/exmbo-gpu-capabilities
if [[ ${1:-} == --test ]]; then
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
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/include -Igpu/bbnet/shadps4 -Igpu/shim -Igpu/shadps4 \
        tests/test_matching2_peer_scan.cpp -o $OUT/matching2-peer-scan-test
    $OUT/matching2-peer-scan-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/include -Igpu/bbnet/shadps4 -Igpu/shim -Igpu/shadps4 \
        tests/test_matching2_relay_view.cpp -o $OUT/matching2-relay-view-test
    $OUT/matching2-relay-view-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread \
        -Igpu/bbnet -Igpu/bbnet/include -Igpu/bbnet/shadps4 -Igpu/shim -Igpu/shadps4 \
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
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_runtime.c "${runtime[@]}" "${ngs2[@]}" $OUT/libatrac9.a -lstdc++ -lm "${gpu[@]}" "${libraries[@]}" -o $OUT/runtime-test
    $OUT/runtime-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -Isrc tests/test_file_mods.c -o $OUT/file-mods-test
    $OUT/file-mods-test
    # Crash reports for non-fault exits: std::terminate, abort and the frame formatting.
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_crash_handler.c src/crash_handler.c -o $OUT/crash-handler-test
    $OUT/crash-handler-test
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_crash_terminate.cpp src/crash_handler_cpp.cpp src/crash_handler.c -o $OUT/crash-terminate-test
    $OUT/crash-terminate-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -Isrc tests/test_app0_layers.c -o $OUT/app0-layers-test
    $OUT/app0-layers-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_sema.c "${runtime[@]}" "${ngs2[@]}" $OUT/libatrac9.a -lstdc++ -lm "${gpu[@]}" "${libraries[@]}" -o $OUT/sema-test
    $OUT/sema-test
    "$CC" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -I. -Isrc tests/test_content.c src/runtime_content.c -o $OUT/content-test
    $OUT/content-test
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
    "$CXX" -std=c++20 -O2 -g -Wall -Wextra -Werror -pthread -DRD_TESTING -Igpu/shim \
        tests/net_diag_test.cpp gpu/shim/sanctuary_net_diag.cpp $OUT/runtime_rollback_diag_test.o \
        -o $OUT/net-diag-test
    tests/run-net-diag-test.sh $OUT/net-diag-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_profiles.c -o $OUT/profiles-test
    EXMBO_TEST_OUT=$OUT $OUT/profiles-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mbmi -mlzcnt -mmovbe -I. -Isrc tests/test_isa_emulate.c $OUT/isa_emulate.o -o $OUT/isa-emulate-test
    $OUT/isa-emulate-test
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -c src/isa_rewrite.c -I. -Isrc -o $OUT/isa_rewrite.o
    "$CC" -std=c11 -O2 -g -Wall -Wextra -Werror -mbmi -mlzcnt -I. -Isrc tests/test_isa_stub.c $OUT/isa_rewrite.o $OUT/isa_emulate.o -o $OUT/isa-stub-test
    $OUT/isa-stub-test tests/data/isa_fixture.bin
    ninja -C $OUT/gpu settings-keep-test >> $OUT/gpu-build.log 2>&1 && (cd "$OUT" && gpu/settings-keep-test)
    ninja -C $OUT/gpu no-msaa-test >> $OUT/gpu-build.log 2>&1 && $OUT/gpu/no-msaa-test
fi
