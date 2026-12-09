#!/usr/bin/env bash
# Make a test install where every weapon pickup is one weapon, to reproduce
# weapon effects on demand:
#   tools/weapon-test-hdd0.sh [weapon]
# weapon: Quake (default), Autopilot, Bomb, Cannon, Mine, Missile, Plasma,
# Rocket, Shield or Turbo. You and the AI both get only that weapon.
# Quake: the game withholds it while another quake is in progress, so you
# rarely get one yourself -- but the AI fire them nearly nonstop, so the
# track lifts again and again through the race.
#   HDFURY_HDD0=hdd0-<weapon> DRIVE_FIRE=3 PRESET=windows-x64-release tools/drive-to-race.sh 90
# data/hdd0-<weapon> is data/hdd0 with the archives hard-linked (no copy),
# the saves copied (so a test race cannot write through to your real save),
# and data00.psarc (770 MB) copied with its weaponstats_*.xml pickup odds
# rewritten. data02 and data05 hold copies of those files too, but the game
# reads all three from data00 (a read log at the files' offsets showed it).
# Everything stays under data/.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
W="${1:-Quake}"
SRC="$ROOT/data/hdd0"; DST="$ROOT/data/hdd0-$W"
[ -d "$SRC" ] || { echo "no $SRC (run tools/prepare-game.sh first)"; exit 1; }
rm -rf "$DST"
(cd "$SRC" && find . -type d) | while read -r d; do mkdir -p "$DST/$d"; done
(cd "$SRC" && find . -type f) | while read -r f; do
    case "$f" in
        */BCES00664DATA/USRDIR/data00.psarc) cp "$SRC/$f" "$DST/$f" ;;
        *.psarc) ln "$SRC/$f" "$DST/$f" ;;
        *) cp -p "$SRC/$f" "$DST/$f" ;;
    esac
done
bash "$ROOT/tools/dev.sh" python3 /workspace/tools/weapon-odds.py \
    "/workspace/data/hdd0-$W/game/BCES00664DATA/USRDIR/data00.psarc" "$W"
echo "made data/hdd0-$W"
