#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Print the T2 Proton metadata to paste next to the manual rows (DESIGN §9.3).
set -euo pipefail
echo "date=$(date -u +%Y-%m-%dT%H:%M:%SZ)"
echo "host=$(uname -srm)"
if command -v vulkaninfo >/dev/null 2>&1; then
    vulkaninfo --summary 2>/dev/null | sed -n 's/^[[:space:]]*\(deviceName\|driverName\|driverInfo\)[[:space:]]*=[[:space:]]*/\1=/p' | head -8
fi
for root in "$HOME/.steam/steam/steamapps/common" "$HOME/.local/share/Steam/steamapps/common"; do
    [[ -d $root ]] || continue
    for proton in "$root"/Proton*; do
        [[ -x $proton/proton ]] || continue
        echo "proton_path=$proton"
        "$proton/proton" --version 2>/dev/null | head -1 || true
        for f in version dist-version; do
            [[ -f $proton/$f ]] && echo "$f=$(cat "$proton/$f")"
        done
    done
done
echo "PROTON_LOG file: ${PROTON_LOG_DIR:-$HOME}/steam-*.log"
