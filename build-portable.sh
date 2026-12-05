#!/usr/bin/env bash
# Default portable release/runtime build. See packaging/deck/PORTABLE.md.
set -euo pipefail
here=$(cd -- "$(dirname -- "$0")" && pwd)
exec bash "$here/packaging/deck/build-portable.sh" "$@"
