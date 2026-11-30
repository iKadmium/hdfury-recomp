#!/usr/bin/env bash
# Boot the Windows build and press CROSS through the front end until a race
# loads, using the runtime's closed-loop pad input (PAD_FILE). Needs an existing
# save (data/hdd0), so the boot goes straight to the main menu; the default
# selections take Main Menu -> Campaign -> ... -> InGame.
#   tools/drive-to-race.sh [seconds to keep running after InGame]  (default 60)
# PRESET=<preset> picks the build (default windows-x64-debug).
# Extra runtime diagnostics can be passed in the environment. Log:
# out/<preset>/race.log
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PRESET="${PRESET:-windows-x64-debug}"
OUT="$ROOT/out/$PRESET"
HOST_OUT="$(cd "$ROOT" && (pwd -W 2>/dev/null || pwd))/out/$PRESET"
LOG="$OUT/race.log"
PAD="$OUT/pad.txt"
AFTER="${1:-60}"

mkdir -p "$OUT"; : > "$PAD"; rm -f "$LOG"
PAD_FILE="$HOST_OUT/pad.txt" HDFURY_LOG="$HOST_OUT/race.log" PS3RECOMP_VK_WINDOW="${PS3RECOMP_VK_WINDOW:-0}" \
    bash "$ROOT/tools/run-windows.sh" "$PRESET" >/dev/null 2>&1 &
PID=$!

last=""
deadline=$((SECONDS + 600))
while kill -0 "$PID" 2>/dev/null && [ $SECONDS -lt $deadline ]; do
    sleep 2
    [ -f "$LOG" ] || continue
    screen=$(grep -oE 'Switching Screen "[^"]*" to "[^"]*"' "$LOG" | tail -1 | sed -E 's/.* to "([^"]*)"/\1/')
    [ "$screen" != "$last" ] && { echo "[drive] screen: $screen"; last="$screen"; }
    case "$screen" in
        InGame|HUD) break ;;
        *) [ -s "$PAD" ] || echo 0x4000 > "$PAD" ;;   # CROSS through every menu
    esac
done
echo "[drive] in game; running ${AFTER}s more"
sleep "$AFTER"
kill "$PID" 2>/dev/null; taskkill //F //IM hdfury.exe >/dev/null 2>&1
echo "[drive] log: $LOG"
