#!/bin/bash
# vrstart.sh [--no-load] [--continue|--vent|--vent100|--prison|--script <file>] [--nolaa] [--logfps] [--extra "K=V"]
# Backs up BOTH SaveData folders, twfcvr.ini, and twfcvr_headset.txt (first run's backup is kept as the clean one),
# launches BinariesVR\TWFC.exe (or TWFC.exe.noLAA with --nolaa) off screen on MockXR with Automation=1,
# waits for the live title menu, optionally runs a menu walk script, and returns once active stereo gameplay/HUD is up.
set -e
G="/c/Games/Transformers - War for Cybertron"
B="$G/BinariesVR"
M="$G/_vrmod/tools/mockxr"
T="$G/_vrmod/tools"
BK="$G/_vrmod/backup"
L="$B/twfcvr.log"
C="$B/twfcvr_cmd.txt"
INI="$B/twfcvr.ini"
HMD="$B/twfcvr_headset.txt"

NOLOAD=""; SCRIPT="go_vent100.txt"; EXE="TWFC.exe"; LOGFPS="1"; EXTRA=""
while [ $# -gt 0 ]; do
    case "$1" in
        --no-load) NOLOAD=1 ;;
        --continue) SCRIPT="go_continue.txt" ;;
        --vent) SCRIPT="go_vent.txt" ;;
        --vent100) SCRIPT="go_vent100.txt" ;;
        --prison) SCRIPT="go_prison.txt" ;;
        --script) SCRIPT="$2"; shift ;;
        --nolaa) EXE="TWFC.exe.noLAA" ;;
        --no-logfps) LOGFPS="0" ;;
        --logfps) LOGFPS="1" ;;
        --extra) EXTRA="$2"; shift ;;
        *) echo "unknown option: $1"; exit 2 ;;
    esac
    shift
done

if tasklist | grep -qi "^TWFC.exe"; then echo "TWFC.exe is already running"; exit 1; fi
[ -f "$B/$EXE" ] || { echo "missing $B/$EXE"; exit 1; }
mkdir -p "$BK"

# 1. Back up BOTH SaveData folders + twfcvr.ini + twfcvr_headset.txt (never overwrite the first clean backup)
TS=$(date +%Y-%m-%d_%H%M%S)
DOC_SAVE=$(cygpath -u "$(powershell -NoProfile -Command '[Environment]::GetFolderPath("MyDocuments")')")/My\ Games/Transformers/TransGame/SaveData
GAME_SAVE="$G/TransGame/SaveData"
if [ ! -s "$BK/test_saves_doc" ]; then
    DST_DOC="$BK/SaveData_test_$TS"
    mkdir -p "$DST_DOC" && cp -r "$DOC_SAVE"/. "$DST_DOC/"
    echo "$DST_DOC" > "$BK/test_saves_doc"
fi
if [ ! -s "$BK/test_saves_game" ]; then
    DST_GAME="$BK/GameDirSaveData_test_$TS"
    mkdir -p "$DST_GAME" && cp -r "$GAME_SAVE"/. "$DST_GAME/"
    echo "$DST_GAME" > "$BK/test_saves_game"
fi
[ -f "$BK/test_ini.bak" ] || cp "$INI" "$BK/test_ini.bak"
if [ -f "$HMD" ] && [ ! -f "$BK/test_headset.bak" ]; then cp "$HMD" "$BK/test_headset.bak"; fi

# 2. Patch twfcvr.ini for test run (Automation=1, LogFps, optional --extra lines under [Debug])
powershell -NoProfile -Command "
\$p = '$(cygpath -w "$INI")'
\$t = [IO.File]::ReadAllText(\$p)
\$t = [regex]::Replace(\$t, '(?s); --test--\r?\n.*?; --end test--\r?\n', '')
\$t = [regex]::Replace(\$t, '(?m)^Automation=\d+', 'Automation=1')
\$t = [regex]::Replace(\$t, '(?m)^LogFps=\d+', 'LogFps=$LOGFPS')
\$ex = '$EXTRA'
if (\$ex) {
    \$lines = (\$ex -split ';') -join \"\`r\`n\"
    \$t = \$t -replace '\[Debug\]\r?\n', \"[Debug]\`r\`n; --test--\`r\`n\$lines\`r\`n; --end test--\`r\`n\"
}
[IO.File]::WriteAllText(\$p, \$t)
"
rm -f "$C" "$L"

# 3. Launch detached with XR_RUNTIME_JSON=mockxr.json, move window off screen (no pipe inheritance; works with .noLAA)
rm -f "$BK/test_pid"
powershell -NoProfile -Command "
\$psi = New-Object System.Diagnostics.ProcessStartInfo
\$psi.FileName = '$(cygpath -w "$B/$EXE")'
\$psi.WorkingDirectory = '$(cygpath -w "$B")'
\$psi.UseShellExecute = \$false
\$psi.EnvironmentVariables['XR_RUNTIME_JSON'] = '$(cygpath -w "$M/mockxr.json")'
\$p = [System.Diagnostics.Process]::Start(\$psi)
[IO.File]::WriteAllText('$(cygpath -w "$BK/test_pid")', \"\$(\$p.Id)\`n\")
" </dev/null >/dev/null 2>&1
PID=$(tr -d '\r\n' < "$BK/test_pid" 2>/dev/null || true)
[ -n "$PID" ] || { echo "failed to start $EXE"; exit 1; }
echo "started $EXE pid $PID (clean saves: $(cat "$BK/test_saves_doc") | $(cat "$BK/test_saves_game"))"
powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w "$T/offscreen.ps1")" >/dev/null 2>&1 &

# 4. Wait for live 3D main menu (vt 1293D590 after intro movies + Press Start), pressing START to skip logos
MENU_OK=""
for i in $(seq 1 40); do
    sleep 2
    tasklist | grep -q " $PID " || { echo "game exited during boot"; tail -25 "$L" 2>/dev/null; exit 1; }
    if [ -r "$L" ] && grep -q "vt 1293D590" "$L"; then
        MENU_OK=1; break
    fi
    if [ "$i" -ge 4 ] && [ $((i % 2)) -eq 0 ]; then printf 'press START 150\n' > "$C.tmp" && mv -f "$C.tmp" "$C"; fi
done
[ -n "$MENU_OK" ] || { echo "main menu not reached after 80 s"; tail -20 "$L" 2>/dev/null; exit 1; }
echo "main menu live"
[ -n "$NOLOAD" ] && exit 0

# 5. Run menu navigation script (Accounts OK -> Campaign -> Solo -> checkpoint)
sleep 3
[ -f "$T/$SCRIPT" ] || { echo "missing script $T/$SCRIPT"; exit 1; }
{
    cat "$T/$SCRIPT"
    printf '\nwait 2000\npress START 150\nwait 500\npress A 150\n'
} > "$C.tmp" && mv -f "$C.tmp" "$C"

# 6. Wait for active HUD in stereo gameplay (gfx: HUD layers:)
for i in $(seq 1 60); do
    sleep 2
    tasklist | grep -q " $PID " || { echo "game exited during level load"; tail -25 "$L" 2>/dev/null; exit 1; }
    if grep -q "gfx: HUD layers:" "$L" 2>/dev/null; then
        echo "in game (HUD active)"
        grep -E "weapons: the wheel lists|ik: skeleton|gfx: HUD layers:" "$L" | tail -4
        exit 0
    fi
    if [ "$i" -ge 22 ] && [ $((i % 4)) -eq 0 ] && grep -q "weapons: the wheel lists" "$L" 2>/dev/null; then
        printf 'press START 150\nwait 400\npress A 150\n' > "$C.tmp" && mv -f "$C.tmp" "$C"
    fi
done
echo "no active HUD after 120 s"; tail -20 "$L" 2>/dev/null; exit 1
