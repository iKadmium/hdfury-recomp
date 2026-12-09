#!/usr/bin/env bash
# Make a test install where every weapon pickup (yours and the AI's) is one
# weapon, to reproduce weapon effects on demand:
#   tools/weapon-test-hdd0.sh [weapon]      (default Quake; Autopilot, Bomb,
#                                            Cannon, Mine, Missile, Plasma,
#                                            Rocket, Shield, Turbo)
#   HDFURY_HDD0=hdd0-<weapon> DRIVE_FIRE=3 PRESET=windows-x64-release tools/drive-to-race.sh 90
# data/hdd0-<weapon> is data/hdd0 with the archives hard-linked (no copy),
# the saves copied (so a test race cannot write through to your real save),
# and data05.psarc copied with its weaponstats_*.xml pickup odds rewritten.
# data05 is the archive the game takes the odds from; patching data00/data02
# as well left races with no pickups at all. Everything stays under data/.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
W="${1:-Quake}"
SRC="$ROOT/data/hdd0"; DST="$ROOT/data/hdd0-$W"
[ -d "$SRC" ] || { echo "no $SRC (run tools/prepare-game.sh first)"; exit 1; }
rm -rf "$DST"
(cd "$SRC" && find . -type d) | while read -r d; do mkdir -p "$DST/$d"; done
(cd "$SRC" && find . -type f) | while read -r f; do
    case "$f" in
        */BCES00664DATA/USRDIR/data05.psarc) cp "$SRC/$f" "$DST/$f" ;;
        *.psarc) ln "$SRC/$f" "$DST/$f" ;;
        *) cp -p "$SRC/$f" "$DST/$f" ;;
    esac
done
bash "$ROOT/tools/dev.sh" python3 /workspace/tools/weapon-odds.py \
    "/workspace/data/hdd0-$W/game/BCES00664DATA/USRDIR/data05.psarc" "$W"
echo "made data/hdd0-$W"
