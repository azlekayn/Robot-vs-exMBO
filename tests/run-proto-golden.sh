#!/usr/bin/env bash
# Host-side wire golden gate for shadNet.
#
#  1. The pinned 36.2 protoc emits a descriptor set.
#  2. The full-protobuf host tool builds one non-default instance of every message by reflection,
#     checks a semantic round trip and an empty UnknownFieldSet, and writes the canonical bytes.
#  3. The lite-runtime driver links the same generated types as the shipping module/server and
#     requires byte-identical decode/re-serialize for every corpus message.
#
# Both binaries link the pinned dependency prefix (packaging/net-deps), never the distro
# protoc/-lprotobuf. The shipping module/server still use libprotobuf-lite.a from that prefix.
set -euo pipefail
repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$repo"
root=${EXMBO_NET_DEPS_ROOT:-$repo/.build/net-deps/linux}
[[ -x $root/bin/protoc && -f $root/lib/libprotobuf.a && -f $root/lib/libprotobuf-lite.a ]] || {
    echo "pinned network dependencies missing at $root (run packaging/net-deps/build.sh linux)" >&2
    exit 1
}
work=${PROTO_GOLDEN_WORK:-$repo/.build/proto-golden}
case "$work" in "$repo"/*) ;; *) echo "PROTO_GOLDEN_WORK must be under $repo" >&2; exit 1 ;; esac
rm -rf "$work"
mkdir -p "$work/out" "$work/lite"
export TMPDIR=${TMPDIR:-$repo/.build/tmp}
case "$TMPDIR" in "$repo"/*) ;; *) echo "TMPDIR must be under $repo" >&2; exit 1 ;; esac
mkdir -p "$TMPDIR"

"$root/bin/protoc" -I gpu/bbnet/shadps4/shadnet \
    --descriptor_set_out="$work/shadnet.desc" --include_imports \
    gpu/bbnet/shadps4/shadnet/shadnet.proto
"$root/bin/protoc" -I gpu/bbnet/shadps4/shadnet \
    --cpp_out="$work/lite" gpu/bbnet/shadps4/shadnet/shadnet.proto
python3 tests/gen_proto_lite_registry.py gpu/bbnet/shadps4/shadnet/shadnet.proto \
    > "$work/lite/registry.inc"

# The checked-in Windows pair/descriptor must be exactly what this pinned protoc produces.
(cd gpu/bbnet/generated && sha256sum -c SHA256SUMS >/dev/null)
cmp "$work/lite/shadnet.pb.cc" gpu/bbnet/generated/shadnet.pb.cc
cmp "$work/lite/shadnet.pb.h" gpu/bbnet/generated/shadnet.pb.h
[[ $(sha256sum "$work/shadnet.desc" | awk '{print $1}') == $(cat gpu/bbnet/generated/shadnet.desc.sha256) ]]

absl=("$root"/lib/libabsl_*.a "$root/lib/libutf8_validity.a")
g++ -std=c++20 -O2 -g -I "$root/include" tests/proto_golden.cpp \
    -Wl,--start-group "$root/lib/libprotobuf.a" "${absl[@]}" -Wl,--end-group \
    -pthread -ldl -o "$work/proto-golden"
"$work/proto-golden" "$work/shadnet.desc" "$work/out" > "$work/manifest.tsv"

g++ -std=c++20 -O2 -g -I "$work/lite" -I "$root/include" \
    tests/proto_lite_roundtrip.cpp "$work/lite/shadnet.pb.cc" \
    -Wl,--start-group "$root/lib/libprotobuf-lite.a" "${absl[@]}" -Wl,--end-group \
    -pthread -ldl -o "$work/proto-lite-roundtrip"
"$work/proto-lite-roundtrip" "$work/out" "$work/manifest.tsv"

sha256sum "$work/shadnet.desc" "$work/manifest.tsv" > "$work/golden.sha256"
sha256sum "$work"/out/*.bin | sort -k2 >> "$work/golden.sha256"
tail -1 "$work/manifest.tsv"
echo "proto-golden: PASS ($(wc -l < "$work/manifest.tsv") manifest lines)"
