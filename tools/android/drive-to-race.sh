#!/usr/bin/env bash
# Start the installed Android build and drive it into a race, as
# tools/drive-to-race.sh does on Windows: CROSS through the menus (the
# runtime's closed-loop pad input, PAD_FILE, written over adb), then CROSS
# held to race, for AFTER seconds; the game is then stopped and its log
# fetched to out/<preset>/race.log.
#   tools/android/drive-to-race.sh [AFTER]      (default 60)
# EXTRA_ENV: more KEY=VALUE lines for the run's env.txt (newline separated).
# The env.txt the run replaces is put back afterwards. ANDROID_SERIAL picks
# the device. The device must be awake and unlocked.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
export MSYS_NO_PATHCONV=1
AFTER="${1:-60}"
PRESET="${PRESET:-android-arm64-release}"
PKG=io.github.ikadmium.hdfury
FILES="/sdcard/Android/data/$PKG/files"
PAD="$FILES/pad.txt"
OUT="$ROOT/out/$PRESET"
mkdir -p "$OUT"
ADB=(adb ${ANDROID_SERIAL:+-s "$ANDROID_SERIAL"})

# the run's environment (the old env.txt kept, and put back at the end)
"${ADB[@]}" shell "[ -f $FILES/env.txt ] && cp $FILES/env.txt $FILES/env.txt.drive-saved || rm -f $FILES/env.txt.drive-saved"
{
    echo "PAD_FILE=$PAD"
    echo "HDFURY_LAUNCHER=0"
    if [ -n "${EXTRA_ENV:-}" ]; then printf '%s\n' "$EXTRA_ENV"; fi   # (an && here ended the script under set -e)
} | "${ADB[@]}" shell "cat > $FILES/env.txt && chmod 666 $FILES/env.txt"   # adb's file is group-only: the app cannot read it
restore() {
    "${ADB[@]}" shell "if [ -f $FILES/env.txt.drive-saved ]; then mv $FILES/env.txt.drive-saved $FILES/env.txt; else rm -f $FILES/env.txt; fi; rm -f $PAD" || true
}
trap restore EXIT
pad() { "${ADB[@]}" shell "echo '$1' > $PAD"; }
pad_empty() { [ -z "$("${ADB[@]}" shell "cat $PAD 2>/dev/null" | tr -d '\r\n')" ]; }

"${ADB[@]}" shell am force-stop "$PKG"
"${ADB[@]}" logcat -c
"${ADB[@]}" shell : > /dev/null
"${ADB[@]}" shell "rm -f $PAD; touch $PAD; chmod 666 $PAD"
"${ADB[@]}" shell monkey -p "$PKG" -c android.intent.category.LAUNCHER 1 > /dev/null 2>&1
echo "[drive] started $PKG"

last=""
deadline=$((SECONDS + 900))
while [ $SECONDS -lt $deadline ]; do
    sleep 2
    screen=$("${ADB[@]}" logcat -d -s hdfury 2>/dev/null | grep -oE 'Switching Screen "[^"]*" to "[^"]*"' | tail -1 | sed -E 's/.* to "([^"]*)"/\1/') || true
    [ "$screen" != "$last" ] && { echo "[drive] screen: $screen"; last="$screen"; }
    case "$screen" in
        InGame|HUD) break ;;
        ""|"Studio Logo"|EpilepsyWarning|"Save Warning"|EULA|"Update Announcement") ;;
        *) pad_empty && pad 0x4000 || true ;;   # CROSS through every menu
    esac
done
echo "[drive] in game; running ${AFTER}s more"
end=$((SECONDS + AFTER))
sleep 5
for _ in 1 2 3; do pad 0x4000; sleep 2; done
echo "[drive] race started (CROSS); holding CROSS to accelerate"
while [ $SECONDS -lt $end ]; do
    pad_empty && pad "0x4000 600" || true
    sleep 1
done
"${ADB[@]}" logcat -d -s hdfury > "$OUT/race.log" 2>/dev/null || true
"${ADB[@]}" shell am force-stop "$PKG"
sleep 1
"${ADB[@]}" pull "$FILES/hdfury.log" "$(cd "$OUT" && (pwd -W 2>/dev/null || pwd))/hdfury.log" > /dev/null 2>&1 || true
echo "[drive] log: $OUT/race.log (logcat), $OUT/hdfury.log (the game's)"
