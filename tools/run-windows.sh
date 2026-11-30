#!/usr/bin/env bash
# Copy the Windows build out of the Docker build volume and run it on the host.
#   tools/run-windows.sh [preset] [-- extra environment as VAR=value ...]
# Default preset: windows-x64-debug. Game data paths are the ones
# tools/prepare-game.sh lays out under data/. Output goes to out/<preset>/.
#
# Useful environment (prefix the command, e.g. HDFURY_WATCHDOG=60 tools/run-windows.sh):
#   HDFURY_WATCHDOG=<s>[,<s>...]    report where every guest thread is parked
#   PS3RECOMP_VK_DUMP=<file.ppm>     write presented frames (with ..._DUMP_EVERY=<n>)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PRESET="${1:-windows-x64-debug}"
export MSYS_NO_PATHCONV=1
HOST_ROOT="$(cd "$ROOT" && (pwd -W 2>/dev/null || pwd))"

mkdir -p "$ROOT/out/$PRESET"
docker run --rm -v hdfury-recomp-build:/b:ro -v "$HOST_ROOT/out/$PRESET:/out" --user root hdfury/dev \
    cp "/b/$PRESET/game/hdfury.exe" /out/

DATA="$HOST_ROOT/data"
cd "$ROOT/out/$PRESET"
exec ./hdfury.exe "$DATA/elf/EBOOT.elf" "$DATA/extracted/disc" "$DATA/hdd0"
