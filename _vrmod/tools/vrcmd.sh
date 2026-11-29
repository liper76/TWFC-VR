#!/bin/bash
# vrcmd.sh "<cmd>; <cmd>; ..." [timeout s] [all]: sends debug commands (debug.cpp) to BinariesVR/twfcvr_cmd.txt
# and prints the log lines written meanwhile (filtering periodic 5 s stats unless "all").
G="/c/Games/Transformers - War for Cybertron"
L="$G/BinariesVR/twfcvr.log"
C="$G/BinariesVR/twfcvr_cmd.txt"
TO=${2:-60}
[ -r "$L" ] || { echo "no readable game log ($L); command not sent"; exit 2; }
n=$(wc -l < "$L")
if ! { printf '%s\n' "$1" | tr ';' '\n' | sed 's/^ *//; /^$/d' > "$C.tmp" && mv -f "$C.tmp" "$C"; }; then
    echo "could not write game command; stopped"
    exit 2
fi
for i in $(seq 1 $((TO * 4))); do
    sleep 0.25
    tail -n +$((n + 1)) "$L" | grep -q "debug: script done" && break
done
if [ "$3" = "all" ]; then
    tail -n +$((n + 1)) "$L"
else
    tail -n +$((n + 1)) "$L" | grep -vE "\] (fps: |vr: eye queue at present|game: [0-9]+ viewport draws|camera: [0-9.]+ view updates|timing: [0-9]+ stereo ticks|ik: [0-9]+ skeleton updates)"
fi
if ! tail -n +$((n + 1)) "$L" | grep -q "debug: script done"; then
    echo "(timeout after ${TO}s: debug script not done)"
    exit 124
fi
exit 0
