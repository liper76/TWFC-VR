#!/bin/bash
# snap.sh <out.png> [width] [kind]: waits for the next MockXR dump (eye0|eye1|overlay0|overlay1|quad) and converts it to PNG.
# For an immediate dump, start snap.sh in the background, then: touch "$M/mockxr_dump.txt"
M="/c/Games/Transformers - War for Cybertron/_vrmod/tools/mockxr"
KIND="${3:-eye0}"
old=$(ls -t "$M"/*_"$KIND".bmp 2>/dev/null | head -1)
f=""
for i in $(seq 1 40); do
    f=$(ls -t "$M"/*_"$KIND".bmp 2>/dev/null | head -1)
    [ -n "$f" ] && [ "$f" != "$old" ] && break
    sleep 0.5
done
[ -n "$f" ] && [ "$f" != "$old" ] || { echo "snap: no new *_${KIND}.bmp after 20 s"; exit 1; }
sleep 0.5
w=$(cygpath -w "$f")
powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$(dirname "$0")/topng.ps1")" "$w" "$1" "${2:-800}" 2>&1 | head -2
ls -t "${M:?}"/*.bmp 2>/dev/null | tail -n +11 | while read -r g; do rm -f "$g"; done
echo "snap $f -> $1"
