#!/usr/bin/env bash
# Run the Linux ARM64 build on an ARM64 Linux device over SSH and fetch the
# results: stage the binary from the build volume, copy it and
# tools/arm64/drive.sh to ~/hdfury on the device, drive a race there, copy
# ~/hdfury/out back to out/<preset>-remote/. The copy sent is stripped of debug
# info; symbolize profiles against the unstripped one in the build volume.
#   tools/run-arm64.sh [seconds after InGame]   (default 60)
# The device: HDFURY_ARM64_HOST=user@host, or that string in out/arm64-host
# (git-ignored; the address stays out of the repository). The game data must
# already be in ~/hdfury/data there (elf/EBOOT.elf, extracted/disc, hdd0).
# PRESET picks the build (default linux-arm64-release). Runtime settings in
# the caller's environment with the prefixes below are passed through.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export MSYS_NO_PATHCONV=1
PRESET="${PRESET:-linux-arm64-release}"
HOST="${HDFURY_ARM64_HOST:-$(cat "$ROOT/out/arm64-host" 2>/dev/null || true)}"
[ -n "$HOST" ] || { echo "set HDFURY_ARM64_HOST=user@host (or put it in out/arm64-host)"; exit 2; }
AFTER="${1:-60}"
STAGE="$ROOT/out/$PRESET"
RES="$ROOT/out/$PRESET-remote"
HOST_STAGE="$(cd "$ROOT" && (pwd -W 2>/dev/null || pwd))/out/$PRESET"
SSH=(ssh -o BatchMode=yes -o ConnectTimeout=10)

mkdir -p "$STAGE"
docker run --rm -v hdfury-recomp-build:/b:ro -v "$HOST_STAGE:/out" --user root hdfury/dev \
    llvm-strip --strip-debug -o /out/hdfury "/b/$PRESET/game/hdfury"
# Copy only what changed (the binary is large).
local_sum=$(sha256sum "$STAGE/hdfury" | cut -d' ' -f1)
remote_sum=$("${SSH[@]}" "$HOST" 'mkdir -p ~/hdfury && sha256sum ~/hdfury/hdfury 2>/dev/null | cut -d" " -f1' || true)
if [ "$local_sum" != "$remote_sum" ]; then
    echo "[arm64] copying the binary ($(du -h "$STAGE/hdfury" | cut -f1))"
    scp -q -o BatchMode=yes "$STAGE/hdfury" "$HOST:hdfury/hdfury"
fi
scp -q -o BatchMode=yes "$ROOT/tools/arm64/drive.sh" "$HOST:hdfury/drive.sh"

# The runtime settings to pass through, quoted for the remote shell (and the
# display: WAYLAND_DISPLAY=wayland-1 XDG_RUNTIME_DIR=/run/user/1000 shows a
# window on the device's desktop session).
envs=""
while IFS='=' read -r k v; do
    case "$k" in
        PS3RECOMP_*|PS3_*|HDFURY_*|AUDIO_*|SPU_*|SPURS_*|RSX_*|VK_*|GCM_*|EDGE_*|DRIVE_*|SDL_*|WAYLAND_DISPLAY|XDG_RUNTIME_DIR)
            [ "$k" = HDFURY_ARM64_HOST ] && continue
            envs+="$k=$(printf %q "$v") " ;;
    esac
done < <(env)

"${SSH[@]}" "$HOST" "chmod +x ~/hdfury/hdfury ~/hdfury/drive.sh && $envs ~/hdfury/drive.sh $AFTER" || true
rm -rf "$RES"; mkdir -p "$RES"
scp -q -r -o BatchMode=yes "$HOST:hdfury/out/*" "$RES/" 2>/dev/null || true
echo "[arm64] results: $RES ($(ls "$RES" | wc -l) files)"
