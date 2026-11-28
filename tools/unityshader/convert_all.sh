#!/bin/bash
# Convert every shader in the game's data folder to Metal, then summarise.
# Low-power by default: one data file at a time, 2 compiles at once, lowest CPU priority.
# Files that already have a report.json are skipped, so an interrupted run just resumes.
# usage: tools/unityshader/convert_all.sh <game _Data folder> <out dir> [parallel files] [workers per file]
set -u
DATA="$1"; OUT="$2"; PFILES="${3:-1}"; WORKERS="${4:-2}"
HERE="$(cd "$(dirname "$0")" && pwd)"
mkdir -p "$OUT"
LIST="$OUT/files.txt"
if [ ! -s "$LIST" ]; then
  for f in "$DATA"/*; do
    [ -f "$f" ] || continue
    case "$f" in *.resS) continue ;; esac
    LC_ALL=C grep -q -a DXBC "$f" && echo "$f" >> "$LIST"
  done
fi
echo "$(wc -l < "$LIST" | tr -d ' ') files contain shaders"
convert_one() {
  local f="$1" name; name="$(basename "$f")"
  [ -f "$OUT/$name/report.json" ] && return 0
  nice -n 19 python3 "$HERE/convert.py" "$f" "$OUT/$name" --workers "$WORKERS" > "$OUT/$name.log" 2>&1 \
    || echo "CRASH $name"
}
export -f convert_one; export OUT HERE WORKERS
tr '\n' '\0' < "$LIST" | xargs -0 -n 1 -P "$PFILES" bash -c 'convert_one "$0"'
python3 "$HERE/summarise.py" "$OUT"
