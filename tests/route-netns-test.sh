#!/usr/bin/env bash
# Reviewer repro for mixed-interface route trust: create one dummy NIC with a public
# 203.0.113.1/24 and a private 192.168.50.1/24, then query the real route lookup. The public
# on-link neighbour must stay INTERNET; the private one stays LOCAL.
#
# Needs a fresh user+network namespace (CAP_NET_ADMIN inside it). Skips cleanly when the kernel
# or container policy does not allow that.
set -euo pipefail

repo=$(cd -- "$(dirname -- "$0")/.." && pwd)
work=${ROUTE_NETNS_WORK:-$repo/.build/route-netns}
case "$work" in
    "$repo"/*) ;;
    *) echo "ROUTE_NETNS_WORK must be under $repo" >&2; exit 1 ;;
esac
mkdir -p "$work"

if ! command -v unshare >/dev/null 2>&1; then
    echo "route-netns-test: skip (no unshare)"
    exit 0
fi
if ! unshare -rn true >/dev/null 2>&1; then
    echo "route-netns-test: skip (user+network namespace not permitted)"
    exit 0
fi

"${CXX:-g++}" -std=c++20 -O2 -I "$repo/gpu/bbnet/server" \
    "$repo/tests/route-netns-test.cpp" "$repo/gpu/bbnet/server/platform.cpp" \
    -o "$work/route-netns-test"
if ! unshare -rn "$work/route-netns-test"; then
    echo "route-netns-test: FAIL" >&2
    exit 1
fi
echo "route-netns-test: PASS"
