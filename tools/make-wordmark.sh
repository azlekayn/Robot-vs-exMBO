#!/usr/bin/env bash
# Development: makes the launcher's wordmark (ROBOT vs exMBO) from Rajdhani Bold, as a PNG with a
# transparent background and a soft shadow so it reads over the key art.
set -euo pipefail
cd "$(dirname "$0")"
root=$(cd .. && pwd)
font="${1:-$root/launcher-rust/assets/Rajdhani-Bold.ttf}"
scratch_root=${TMPDIR:-$root/.agent-work/tmp}
mkdir -p -- "$scratch_root"
scratch=$(mktemp -d "$scratch_root/wordmark.XXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
out="${2:-$scratch_root/logo.png}"
mkdir -p -- "$(dirname -- "$out")"

magick -background none -font "$font" -pointsize 200 -kerning 9 -fill white label:"ROBOT vs" -trim +repage "$scratch/part1.png"
magick -background none -font "$font" -pointsize 200 -kerning 9 -fill "#8ce4ff" label:"exMBO" -trim +repage "$scratch/part2.png"
height=$(magick identify -format '%h' "$scratch/part1.png")
magick "$scratch/part1.png" -size 44x"$height" xc:none "$scratch/part2.png" +append -trim +repage -bordercolor none -border 30 "$scratch/wordmark.png"

# Shadow: the wordmark's silhouette, blurred wide and at 65 % so it grounds the text without an outline.
magick "$scratch/wordmark.png" -alpha extract -blur 0x22 "$scratch/shadow_mask.png"
magick -size "$(magick identify -format '%wx%h' "$scratch/wordmark.png")" 'xc:#040810' "$scratch/shadow_mask.png" -alpha off \
    -compose CopyOpacity -composite -channel A -evaluate multiply 0.65 +channel "$scratch/shadow.png"
magick "$scratch/shadow.png" "$scratch/wordmark.png" -compose over -composite -trim +repage -strip "$out"
magick identify "$out"
