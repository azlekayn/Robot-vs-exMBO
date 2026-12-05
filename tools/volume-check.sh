#!/usr/bin/env bash
# Development: check that the menu's master volume reaches the audio runtime. Runs the packaged port
# headless with EXMBO_VOLUME=$1, dumps port 0's converted PCM and reports its peak: 0 should be
# silent, 100 should not.   volume-check.sh <percent>
set -uo pipefail
port=${EXMBO_PORT_DIR:?set EXMBO_PORT_DIR to the port folder}
percent=${1:-100}
display=:96
scratch=${TMPDIR:-$PWD/.agent-work/tmp}
mkdir -p -- "$scratch"
dump=$scratch/vol-$percent

export DISPLAY=$display
export VK_DRIVER_FILES=/usr/share/vulkan/icd.d/lvp_icd.x86_64.json
export VK_LOADER_LAYERS_DISABLE='~implicit~'
export SDL_AUDIODRIVER=dummy SDL_VIDEODRIVER=x11
export EXMBO_GAME_DIR=${EXMBO_GAME_DIR:?set EXMBO_GAME_DIR to CUSA18683}
export EXMBO_PATCH_DIR=${EXMBO_PATCH_DIR:-}
export EXMBO_UPDATE_VIEW=1
export EXMBO_DATA_DIR=$port
export EXMBO_VOLUME=$percent
export EXMBO_AUDIO_DUMP=$dump

rm -f "$dump".port0.*
Xvfb "$display" -screen 0 640x360x24 >"$scratch/xvfb.log" 2>&1 &
xvfb_pid=$!
sleep 2
"$port/out/AppDirDeck/AppRun" --timeout 900 >"$port/out/volume-$percent.log" 2>&1 &
game_pid=$!
sleep 80
kill $game_pid 2>/dev/null
sleep 2
kill $xvfb_pid 2>/dev/null
python3 - "$dump" "$percent" <<'EOF'
import glob, struct, sys
files = sorted(glob.glob(sys.argv[1] + '.port0.*'))
if not files:
    print(f'volume {sys.argv[2]}%: no dump written')
    raise SystemExit(1)
data = open(files[0], 'rb').read()
peak = 0
if files[0].endswith('.s16'):
    for (sample,) in struct.iter_unpack('<h', data[:len(data) // 2 * 2]):
        peak = max(peak, abs(sample))
    print(f'volume {sys.argv[2]}%: {files[0].split("/")[-1]}, {len(data)} bytes, peak {peak / 32768:.4f}')
else:
    import array
    values = array.array('f', data[:len(data) // 4 * 4])
    print(f'volume {sys.argv[2]}%: {files[0].split("/")[-1]}, {len(data)} bytes, peak {max(abs(v) for v in values):.4f}')
EOF
