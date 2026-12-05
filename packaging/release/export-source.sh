#!/usr/bin/env bash
# Build a clean public source export from a git ref:
#   1. git archive the ref into private scratch under .build/source-export/;
#   2. delete every path matched by source_export.exclude_paths in the manifest;
#   3. run the asset gate in source mode on the tree and on the resulting tarball.
#
# Usage: packaging/release/export-source.sh [REF] [OUT.tar.gz]
#   REF defaults to HEAD; OUT defaults under .build/source-export/.
#   MANIFEST=...         alternate tracked manifest
#   SOURCE_EXPORT_DIR=...  scratch/output root (default: .build/source-export)
#   EXTRA_MANIFEST=...   optional private overlay (e.g. .agent-work/private-export-patterns.json)
#
# The export is not published by this script; it only produces and verifies the tarball.
set -euo pipefail

here=$(cd -- "$(dirname -- "$0")" && pwd -P)
repo=$(cd -- "$here/../.." && pwd -P)
manifest=${MANIFEST:-$repo/packaging/release/game-asset-manifest.json}
ref=${1:-HEAD}
ref_safe=${ref//\//-}
export_root=${SOURCE_EXPORT_DIR:-$repo/.build/source-export}
out=${2:-$export_root/Robot-vs-exMBO-$ref_safe.tar.gz}
extra=${EXTRA_MANIFEST:-}
work=$export_root/work-$$
trap 'rm -rf -- "$work"' EXIT

[[ -f $manifest ]] || { echo "manifest not found: $manifest" >&2; exit 2; }
mkdir -p -- "$work" "$(dirname -- "$out")"

git -C "$repo" archive --format=tar "$ref" | tar -x -C "$work"

python3 - "$manifest" "$work" <<'PY'
import json
import re
import shutil
import sys
from pathlib import Path

manifest = json.loads(Path(sys.argv[1]).read_text(encoding="utf-8"))
root = Path(sys.argv[2])
patterns = [
    (re.compile(item["pattern"], re.IGNORECASE), item.get("reason", "excluded"))
    for item in manifest.get("source_export", {}).get("exclude_paths", [])
]
matches = []
for path in root.rglob("*"):
    rel = path.relative_to(root).as_posix()
    if any(pattern.search(rel) for pattern, _ in patterns):
        matches.append(path)

removed = []
for path in sorted(matches, key=lambda item: len(item.parts), reverse=True):
    if not path.exists() and not path.is_symlink():
        continue
    rel = path.relative_to(root).as_posix()
    if path.is_dir() and not path.is_symlink():
        shutil.rmtree(path)
    else:
        path.unlink()
    removed.append(rel)

for rel in sorted(removed):
    print(f"excluded: {rel}")
PY

gate=(python3 -I "$repo/packaging/release/asset-gate.py" --manifest "$manifest" --mode source)
if [[ -n $extra ]]; then
    gate+=(--extra-manifest "$extra")
fi
"${gate[@]}" "$work"

tar -C "$work" -czf "$out" .
"${gate[@]}" "$out"
echo "source export: $out"
