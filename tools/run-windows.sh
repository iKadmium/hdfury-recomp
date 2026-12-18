#!/usr/bin/env bash
# Copy the Windows build out of the Docker build volume and run it on the host.
#   tools/run-windows.sh [preset]
# Default preset: windows-x64-release. The game data is the data root in data/
# (hdfury-setup install --out data; README, "Getting started"). Output goes to out/<preset>/.
#
# Useful environment (prefix the command, e.g. HDFURY_WATCHDOG=60 tools/run-windows.sh):
#   HDFURY_WATCHDOG=<s>[,<s>...]    report where every guest thread is parked
#   PS3RECOMP_VK_DUMP=<file.ppm>     write presented frames (with ..._DUMP_EVERY=<n>)
#   HDFURY_LOG=<file>|-              where the log goes (default out/<preset>/hdfury.log)
#   HDFURY_HDD0=<dir under data/>    another hdd0 root (e.g. a copy with a separate test save)
#   HDFURY_SKIP_INTRO=0              play the intro (PSN check, logo movie); skipped by default
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
PRESET="${1:-windows-x64-release}"
export MSYS_NO_PATHCONV=1
HOST_ROOT="$(cd "$ROOT" && (pwd -W 2>/dev/null || pwd))"

mkdir -p "$ROOT/out/$PRESET"
# HDFURY_EXE=<name> runs another executable from the same build directory
# (e.g. a copy kept for an A/B comparison); it is staged as hdfury.exe.
docker run --rm -v hdfury-recomp-build:/b:ro -v "$HOST_ROOT/out/$PRESET:/out" --user root hdfury/dev \
    cp "/b/$PRESET/game/${HDFURY_EXE:-hdfury.exe}" /out/hdfury.exe

DATA="$HOST_ROOT/data"
cd "$ROOT/out/$PRESET"
# The runtime logs every HLE call it finds interesting -- thousands of lines a
# second -- so it goes to a file. HDFURY_LOG=- keeps it on the terminal.
LOG="${HDFURY_LOG:-$ROOT/out/$PRESET/hdfury.log}"
if [ "$LOG" = "-" ]; then
    exec ./hdfury.exe "$DATA/elf/EBOOT.elf" "$DATA/extracted/disc" "$DATA/${HDFURY_HDD0:-hdd0}"
fi
echo "Running $PRESET; log: $LOG"
exec ./hdfury.exe "$DATA/elf/EBOOT.elf" "$DATA/extracted/disc" "$DATA/${HDFURY_HDD0:-hdd0}" > "$LOG" 2>&1
