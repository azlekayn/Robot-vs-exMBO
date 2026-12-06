#!/usr/bin/env bash
# Rebuilds only exmbo for the Steam Deck (glibc <= 2.39) in the exmbo-deck image
# (Ubuntu 24.04, gcc-14, the SDL3/FFmpeg the Deck bundle ships), into out/deck/. Host objects in
# out/ are left alone. It links against the Deck GPU library already in the bundle, so use it when
# only the runtime (src/*.c) changed:
#   bash packaging/deck/probe.sh [path to the bundle's usr/share/exmbo]
# then copy out/deck/exmbo into that bundle's bin/ (and scripts/ if they changed).
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")/../.." && pwd)
share=${1:-$here/out/AppDirDeck/usr/share/exmbo}
image=${DECK_IMAGE:-localhost/exmbo-deck:24.04}
[[ -f $share/bin/gpu/libexmbogpu.so ]] || { echo "no Deck GPU library in $share/bin/gpu" >&2; exit 1; }
mkdir -p "$here/out/deck/gpu" "$here/out/deck/ngs2" "$here/out/deck/atrac9"
cp "$share/bin/gpu/libexmbogpu.so" "$here/out/deck/gpu/"
podman run --rm --security-opt label=disable -v "$here:$here" -w "$here" "$image" bash -euo pipefail -c '
o=out/deck
for s in third_party/LibAtrac9/C/src/*.c; do $CC -std=c99 -O2 -g -w -c "$s" -o "$o/atrac9/$(basename "${s%.c}").o"; done
rm -f $o/libatrac9.a; ar rcs $o/libatrac9.a $o/atrac9/*.o
for s in src/ngs2/*.cpp; do $CXX -std=c++20 -O2 -g -Ithird_party/LibAtrac9/C/src -c "$s" -o "$o/ngs2/$(basename "${s%.cpp}").o"; done
$CXX -std=c++20 -O2 -g -Wall -Wextra -Werror -c src/crash_handler_cpp.cpp -o "$o/ngs2/crash_handler_cpp.o"
$CC -std=c11 -O2 -g -Wall -Wextra -Werror -mgeneral-regs-only -c src/isa_emulate.c -o $o/isa_emulate.o
libs="vulkan sdl3 libavcodec libavutil libswscale"
$CC -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -no-pie $(pkg-config --cflags $libs) -I. -Isrc \
    src/probe.c src/crash_handler.c src/runtime*.c src/cpu_check.c src/env_compat.c src/vulkan_smoke.c $o/isa_emulate.o src/isa_rewrite.c \
    $o/ngs2/*.o $o/libatrac9.a -lstdc++ -lm -L$o/gpu -lexmbogpu -Wl,-rpath,"\$ORIGIN/gpu" \
    -rdynamic $(pkg-config --libs $libs) -o $o/exmbo
'
need=$(objdump -T "$here/out/deck/exmbo" | grep -o 'GLIBC_2\.[0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -1)
echo "Built out/deck/exmbo (needs glibc $need)"
