#!/bin/bash
# Add Metal programs to every shader-carrying data file of the game (and Unity's built-in shaders
# in Resources/), then Metal kernels to its compute shaders, into build/metal-data/.
# Low priority, one file at a time, resumable (skips files already done).
# usage: tools/unityshader/addmetal_all.sh [game _Data dir] [workers]
set -u
cd "$(dirname "$0")/../.."
DATA="${1:-${WISPS_GAME_DIR:-$HOME/Games/Ori-WotW-PC}/oriandthewillofthewisps-pc_Data}"; W="${2:-2}"
python3 tools/check_game.py "$(dirname "$DATA")" || exit 1
OUT=build/metal-data; mkdir -p "$OUT"
mkdir -p "$OUT/Resources"
for f in "$DATA"/* "$DATA"/Resources/*; do       # Resources/: Unity's built-in shaders
  [ -f "$f" ] || continue
  case "$f" in *.resS|*.resource) continue ;; esac
  name=${f#"$DATA"/}
  [ -f "$OUT/$name" ] && continue
  LC_ALL=C grep -q -a DXBC "$f" || continue
  nice -n 19 python3 tools/unityshader/addmetal.py "$f" "$OUT/$name.tmp" --workers "$W" >> "$OUT/log.txt" 2>&1 \
    && mv "$OUT/$name.tmp" "$OUT/$name" || echo "FAILED $name" >> "$OUT/log.txt"
done
# Compute shaders: Metal kernels next to the D3D11 ones (reads and updates the files above).
nice -n 19 python3 tools/unityshader/addmetal_compute.py --data "$DATA" "$OUT" >> "$OUT/log.txt" 2>&1 \
  || echo "FAILED compute shaders" >> "$OUT/log.txt"
echo "done: $(find "$OUT" -type f ! -name log.txt ! -name '*.tmp' | wc -l | tr -d ' ') files"; grep -c FAILED "$OUT/log.txt"
