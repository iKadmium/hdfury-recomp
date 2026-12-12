#!/usr/bin/env bash
# Boot the Windows build and press CROSS through the front end until a race
# loads, using the runtime's closed-loop pad input (PAD_FILE). Needs an existing
# save (data/hdd0), so the boot goes straight to the main menu; the default
# selections take Main Menu -> Campaign -> ... -> InGame.
#   tools/drive-to-race.sh [seconds to keep running after InGame]  (default 60)
# In the race it taps CROSS to start and then holds it (accelerate);
# DRIVE_RACE_INPUT=0 leaves the pad alone; DRIVE_FIRE=<s> also fires the held
# weapon (SQUARE) every <s> seconds; with HDFURY_FORCE_WEAPON=quake that is a
# quake from your own ship at every pad.
# PRESET=<preset> picks the build (default windows-x64-release).
# Extra runtime diagnostics can be passed in the environment. Log:
# out/<preset>/race.log
set -uo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PRESET="${PRESET:-windows-x64-release}"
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
        # No input from the studio logo to the main menu: those screens move on
        # by themselves (the autosave warning after 5 s), and CROSS held on
        # the frame the autosave warning redirects to the main menu sends the
        # game back to the warning for good (docs/PLAN.md). The log trails
        # the game, so stop well before the warning shows.
        "Studio Logo"|EpilepsyWarning|"Save Warning"|EULA|"Update Announcement") ;;
        *) [ -s "$PAD" ] || echo 0x4000 > "$PAD" ;;   # CROSS through every menu
    esac
done
echo "[drive] in game; running ${AFTER}s more"
# The race waits for CROSS once the track has loaded, and CROSS is also the
# accelerator: tap it to start, then keep it held. DRIVE_RACE_INPUT=0 leaves
# the pad alone (the race then sits at its start screen).
end=$((SECONDS + AFTER))
if [ "${DRIVE_RACE_INPUT:-1}" != 0 ]; then
    sleep 5
    for _ in 1 2 3; do
        echo 0x4000 > "$PAD"; sleep 2
    done
    echo "[drive] race started (CROSS); holding CROSS to accelerate"
    # DRIVE_FIRE=<s>: every <s> seconds also press SQUARE (fire the weapon held).
    next_fire=$((SECONDS + ${DRIVE_FIRE:-0}))
    while [ $SECONDS -lt $end ] && kill -0 "$PID" 2>/dev/null; do
        if [ "${DRIVE_FIRE:-0}" != 0 ] && [ $SECONDS -ge $next_fire ]; then
            echo "0xC000 400" > "$PAD"; next_fire=$((SECONDS + DRIVE_FIRE))
        fi
        [ -s "$PAD" ] || echo "0x4000 600" > "$PAD"
        sleep 1
    done
fi
[ $SECONDS -lt $end ] && sleep $((end - SECONDS))
kill "$PID" 2>/dev/null; taskkill //F //IM hdfury.exe >/dev/null 2>&1
echo "[drive] log: $LOG"
