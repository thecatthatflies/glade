#!/bin/bash
# Add Metal programs to every shader-carrying data file of the game, into build/metal-data/.
# Low priority, one file at a time, resumable (skips files already done).
# usage: tools/unityshader/addmetal_all.sh [game _Data dir] [workers]
set -u
cd "$(dirname "$0")/../.."
DATA="${1:-${WISPS_GAME_DIR:-$HOME/Games/Ori-WotW-PC}/oriandthewillofthewisps-pc_Data}"; W="${2:-2}"
python3 tools/check_game.py "$(dirname "$DATA")" || exit 1
OUT=build/metal-data; mkdir -p "$OUT"
for f in "$DATA"/*; do
  [ -f "$f" ] || continue
  case "$f" in *.resS|*.resource) continue ;; esac
  name=$(basename "$f")
  [ -f "$OUT/$name" ] && continue
  LC_ALL=C grep -q -a DXBC "$f" || continue
  nice -n 19 python3 tools/unityshader/addmetal.py "$f" "$OUT/$name.tmp" --workers "$W" >> "$OUT/log.txt" 2>&1 \
    && mv "$OUT/$name.tmp" "$OUT/$name" || echo "FAILED $name" >> "$OUT/log.txt"
done
echo "done: $(ls "$OUT" | grep -vc -E 'log.txt|\.tmp$') files"; grep -c FAILED "$OUT/log.txt"
