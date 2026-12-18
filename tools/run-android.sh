#!/usr/bin/env bash
# Install and run the Android build on a device over adb (USB or wireless),
# from the host (Git Bash or Linux): adb runs on the host, the build in the dev
# container.
#   tools/run-android.sh            install the APK, start the game, follow its log
#   tools/run-android.sh --data     also push a data root first (see below)
#   tools/run-android.sh --log      only follow the log of the running game
#   tools/run-android.sh --stop     stop the game
# Build first:
#   tools/dev.sh cmake --build --preset android-arm64-release --target hdfury-apk
# The APK is staged from the build volume to out/<preset>/hdfury.apk.
# PRESET picks the build (default android-arm64-release); ANDROID_SERIAL picks
# the device when more than one is connected (adb's own variable).
#
# --data pushes HDFURY_DATA (default data/) -- elf/EBOOT.elf, extracted/disc,
# hdd0/game/BCES00664 -- to the app's external files folder, where the game
# looks for its data root (game/android_host.cpp):
#   /sdcard/Android/data/io.github.ikadmium.hdfury/files/hdfury-recomp
# It is ~4 GB; adb push skips nothing, so only use it when the data changed.
# The game's log is logcat's "hdfury" tag, and also hdfury.log in the files
# folder (fetched to out/<preset>/hdfury.log by --log after the game ends).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export MSYS_NO_PATHCONV=1
PRESET="${PRESET:-android-arm64-release}"
PKG=io.github.ikadmium.hdfury
FILES="/sdcard/Android/data/$PKG/files"
STAGE="$ROOT/out/$PRESET"
HOST_STAGE="$(cd "$ROOT" && (pwd -W 2>/dev/null || pwd))/out/$PRESET"

if [ -z "${ANDROID_SERIAL:-}" ]; then
    mapfile -t devs < <(adb devices | awk 'NR > 1 && $2 == "device" { print $1 }')
    if [ "${#devs[@]}" -eq 0 ]; then
        echo "[android] no device ready (adb devices):"; adb devices | tail -n +2
        echo "[android] an 'unauthorized' device is waiting for you to allow USB debugging on it"
        exit 2
    fi
    if [ "${#devs[@]}" -gt 1 ]; then
        echo "[android] more than one device; set ANDROID_SERIAL to one of: ${devs[*]}"; exit 2
    fi
    export ANDROID_SERIAL="${devs[0]}"
fi

follow_log() {
    local pid
    for _ in $(seq 1 50); do
        pid=$(adb shell pidof "$PKG" 2>/dev/null | tr -d '\r' || true)
        [ -n "$pid" ] && break
        sleep 0.2
    done
    if [ -z "$pid" ]; then echo "[android] the game is not running"; return 1; fi
    echo "[android] following pid $pid (Ctrl+C stops following, not the game)"
    adb logcat -v brief --pid="$pid" '*:I' || true
}

case "${1:-}" in
    --stop) adb shell am force-stop "$PKG"; exit 0 ;;
    --log)
        follow_log || true
        mkdir -p "$STAGE"
        adb pull "$FILES/hdfury.log" "$STAGE/hdfury.log" >/dev/null 2>&1 && echo "[android] log: $STAGE/hdfury.log"
        exit 0 ;;
esac

mkdir -p "$STAGE"
docker run --rm -v hdfury-recomp-build:/b:ro -v "$HOST_STAGE:/out" --user root hdfury/dev \
    cp "/b/$PRESET/android/hdfury.apk" /out/hdfury.apk
echo "[android] installing $(du -h "$STAGE/hdfury.apk" | cut -f1) on $ANDROID_SERIAL ($(adb shell getprop ro.product.model | tr -d '\r'))"
adb install -r "$HOST_STAGE/hdfury.apk"

if [ "${1:-}" = "--data" ]; then
    DATA="${HDFURY_DATA:-$ROOT/data}"
    DST="$FILES/hdfury-recomp"
    adb shell mkdir -p "$DST/elf" "$DST/extracted" "$DST/hdd0/game"
    echo "[android] pushing the data root from $DATA (~4 GB)"
    adb push "$DATA/elf/EBOOT.elf" "$DST/elf/EBOOT.elf"
    adb push "$DATA/extracted/disc" "$DST/extracted/"
    adb push "$DATA/hdd0/game/BCES00664" "$DST/hdd0/game/"
    # adb's files belong to its own user, which the app is not: open them up.
    adb shell chmod -R a+rwX "$DST"
fi
# A sleeping or locked device gives the game no window: wake it (a swipe-only
# lock screen is dismissed; a PIN still needs you).
adb shell input keyevent KEYCODE_WAKEUP
adb shell wm dismiss-keyguard

adb shell am force-stop "$PKG"
adb logcat -c
adb shell am start -n "$PKG/.HdfuryActivity" >/dev/null
follow_log || true
adb pull "$FILES/hdfury.log" "$STAGE/hdfury.log" >/dev/null 2>&1 && echo "[android] log: $STAGE/hdfury.log"
