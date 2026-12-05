#!/usr/bin/env bash
# Robot vs exMBO program icon (user's pick 2026-12-04): black rounded tile, white "Rv",
# grey "X", Rajdhani Bold. The font is tracked in launcher-rust/assets.
#
#   tools/make-icon.sh                 # write PNG + ICO under out/icon/
#   tools/make-icon.sh --install       # ... and replace the four tracked icon files
#   tools/make-icon.sh /path/to/out    # write to a chosen folder
set -euo pipefail
root=$(cd "$(dirname "$0")/.." && pwd)
font=$root/launcher-rust/assets/Rajdhani-Bold.ttf
install=0
if [[ ${1:-} == --install ]]; then
    install=1
    shift
fi
out=${1:-$root/out/icon}
mkdir -p "$out"

magick -size 512x512 xc:none -fill '#0a0a0a' -draw "roundrectangle 16,16 495,495 96,96" \
    \( -background none -font "$font" -pointsize 300 -kerning -6 -fill white label:"R" -trim +repage \) -gravity center -geometry -118+6 -composite \
    \( -background none -font "$font" -pointsize 190 -fill white label:"v" -trim +repage \) -gravity center -geometry +8+50 -composite \
    \( -background none -font "$font" -pointsize 300 -fill '#8c8c8c' label:"X" -trim +repage \) -gravity center -geometry +122+6 -composite \
    PNG32:"$out/robot-vs-exmbo.png"
magick "$out/robot-vs-exmbo.png" -define icon:auto-resize=256,128,64,48,32,24,16 "$out/robot-vs-exmbo.ico"

if ((install)); then
    install -m644 "$out/robot-vs-exmbo.png" "$root/launcher/robot-vs-exmbo.png"
    install -m644 "$out/robot-vs-exmbo.ico" "$root/launcher/robot-vs-exmbo.ico"
    install -m644 "$out/robot-vs-exmbo.png" "$root/launcher/robot-vs-exmbo-port.png"
    install -m644 "$out/robot-vs-exmbo.png" "$root/launcher-rust/assets/robot-vs-exmbo.png"
    install -m644 "$out/robot-vs-exmbo.ico" "$root/launcher-rust/assets/robot-vs-exmbo.ico"
fi
