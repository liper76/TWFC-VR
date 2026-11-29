#!/bin/bash
# vrstop.sh [--keep-saves]: stops only the test TWFC PID, restores BOTH SaveData folders + twfcvr.ini +
# twfcvr_headset.txt from the clean backup (verifying with diff -r), deletes MockXR BMPs, resets mockxr_pose.txt.
G="/c/Games/Transformers - War for Cybertron"
B="$G/BinariesVR"
M="$G/_vrmod/tools/mockxr"
BK="$G/_vrmod/backup"

PID=$(cat "$BK/test_pid" 2>/dev/null | tr -d '\r\n')
if [ -n "$PID" ] && tasklist | grep -q " $PID "; then
    taskkill //PID "$PID" //F > /dev/null && echo "killed TWFC pid $PID"
    sleep 2
fi
rm -f "$BK/test_pid" "$B/twfcvr_cmd.txt"

if [ -f "$BK/test_ini.bak" ]; then
    mv -f "$BK/test_ini.bak" "$B/twfcvr.ini"
    echo "restored twfcvr.ini"
fi
if [ -f "$BK/test_headset.bak" ]; then
    mv -f "$BK/test_headset.bak" "$B/twfcvr_headset.txt"
    echo "restored twfcvr_headset.txt"
fi

if [ "$1" != "--keep-saves" ]; then
    DOC_SAVE=$(cygpath -u "$(powershell -NoProfile -Command '[Environment]::GetFolderPath("MyDocuments")')")/My\ Games/Transformers/TransGame/SaveData
    GAME_SAVE="$G/TransGame/SaveData"
    BD=$(cat "$BK/test_saves_doc" 2>/dev/null | tr -d '\r\n')
    BG=$(cat "$BK/test_saves_game" 2>/dev/null | tr -d '\r\n')
    if [ -n "$BD" ] && [ -d "$BD" ]; then
        cp -r "${BD:?}"/. "$DOC_SAVE/" && diff -r "$BD" "$DOC_SAVE" && echo "Documents SaveData restored and verified"
        rm -rf "$BD" "$BK/test_saves_doc"
    fi
    if [ -n "$BG" ] && [ -d "$BG" ]; then
        cp -r "${BG:?}"/. "$GAME_SAVE/" && diff -r "$BG" "$GAME_SAVE" && echo "GameDir SaveData restored and verified"
        rm -rf "$BG" "$BK/test_saves_game"
    fi
fi

rm -f "${M:?}"/*.bmp "$M/mockxr_dump.txt"
git -C "$G" checkout -- _vrmod/tools/mockxr/mockxr_pose.txt 2>/dev/null || printf 'head 0 0 0 0 0\n' > "$M/mockxr_pose.txt"
echo "done"
