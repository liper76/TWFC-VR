#!/bin/bash
# vrpose.sh "<line>; <line>" [ms] [vrcmd cmds]: feeds VR player input through MockXR (mockxr_pose.txt) for <ms>,
# restores the previous pose file, then optionally runs vrcmd.sh commands and prints their log lines.
T="$(dirname "$0")"
G="/c/Games/Transformers - War for Cybertron"
L="$G/BinariesVR/twfcvr.log"
P="$G/_vrmod/tools/mockxr/mockxr_pose.txt"
[ -n "$1" ] || { echo "usage: vrpose.sh \"<line>; <line>\" [ms] [vrcmd cmds]"; exit 1; }
MS=${2:-400}
n0=$([ -r "$L" ] && wc -l < "$L" || echo 0)
old=$(cat "$P" 2>/dev/null)
[ -n "$old" ] || old='head 0 0 0 0 0'
{ printf '%s\n' "$old"; printf '%s\n' "$1" | tr ';' '\n' | sed 's/^ *//; /^$/d'; } > "$P"
sleep "$(awk -v m="$MS" 'BEGIN { printf "%.3f", m / 1000 }')"
printf '%s\n' "$old" > "$P"
echo "input: $1 ($MS ms)"
sleep 0.2
if [ -r "$L" ]; then
    tail -n +$((n0 + 1)) "$L" | grep -vE "\] (fps: |vr: eye queue at present|game: [0-9]+ viewport draws|camera: [0-9.]+ view updates|timing: [0-9]+ stereo ticks|ik: [0-9]+ skeleton updates)"
fi
[ -n "$3" ] && bash "$T/vrcmd.sh" "$3" 60
exit 0
