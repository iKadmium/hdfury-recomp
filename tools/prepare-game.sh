#!/usr/bin/env bash
# Prepare game files for recompilation. Everything is written under data/ (git-ignored).
#
# Inputs (supplied by you, never committed):
#   data/<name>.iso                      WipEout HD Fury (Europe) disc image, BCES00664 (already decrypted)
#   data/updates/*.pkg                   official patches 02.10, 02.30, 02.50, 02.51 (see below)
#
# Outputs:
#   data/extracted/disc/                 disc contents (PS3_GAME/...)
#   data/rpcs3-config/.../game/BCES00664 installed 02.51 patch (USRDIR overlays the disc's)
#   data/elf/EBOOT.elf                   decrypted 02.51 executable — the recompiler's input
#   data/hdd0/game/BCES00664             the patch, as the recomp's /dev_hdd0 sees it
#
# Patches are incremental (02.51 requires 02.50, etc.), so all four are installed in order.
# They come from Sony's update server: https://a0.ww.np.dl.playstation.net/tpl/np/BCES00664/BCES00664-ver.xml
#
# DFEngine.sprx (DoubleFusion in-game ads) is not decrypted: the 02.51 EBOOT no longer loads it.
#
# Runs on Linux or Git Bash on Windows; needs only Docker.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DATA="$ROOT/data"
IMAGE=hdfury/rpcs3-cli
export MSYS_NO_PATHCONV=1  # stop Git Bash rewriting container paths

host_path() { (cd "$1" && (pwd -W 2>/dev/null || pwd)); }

iso=$(ls "$DATA"/*.iso | head -1)
[ -f "$iso" ] || { echo "No ISO in $DATA" >&2; exit 1; }
patches=(
  EP9000-BCES00664_00-WHDPATCH21000000-A0210-V0100-PE.pkg
  EP9000-BCES00664_00-WHDPATCH23000000-A0230-V0101-PE.pkg
  EP9000-BCES00664_00-WHDPATCH25000000-A0250-V0101-PE.pkg
  EP9000-BCES00664_00-WHDPATCH25100000-A0251-V0100-PE.pkg
)
for p in "${patches[@]}"; do [ -f "$DATA/updates/$p" ] || { echo "Missing patch $p" >&2; exit 1; }; done

echo "== Building $IMAGE"
docker build -q -t "$IMAGE" "$(host_path "$ROOT/tools/rpcs3-cli")" >/dev/null

mkdir -p "$DATA/extracted/disc" "$DATA/rpcs3-config" "$DATA/elf"
D=$(host_path "$DATA")
CFG=$(host_path "$DATA/rpcs3-config")

# rpcs3 runs headless under Xvfb; it aborts during teardown (exit 134) even on success,
# so success is judged from its log and output files instead of the exit code.
rpcs3() {
  docker run --rm -i -v "$D:/data" -v "$CFG:/rpcs3-config" --entrypoint sh "$IMAGE" -c \
    "timeout 120 xvfb-run -a /opt/rpcs3/AppRun $* </dev/null >/dev/null 2>&1; grep -hE '·S|·E' /rpcs3-config/rpcs3/RPCS3.log | grep -v 'Missing Firmware' || true"
}

echo "== Extracting disc"
docker run --rm -v "$D:/data" --entrypoint 7z "$IMAGE" x -y -bso0 -bsp0 \
  -o/data/extracted/disc "/data/$(basename "$iso")" || true   # 7z flags the PS3 UDF trailer as a header error
[ -f "$DATA/extracted/disc/PS3_GAME/USRDIR/EBOOT.BIN" ] || { echo "Disc extraction failed" >&2; exit 1; }

echo "== Installing patches"
# Start from a clean install: RPCS3 refuses a patch older than what is there.
rm -rf "$DATA/rpcs3-config/rpcs3/dev_hdd0/game/BCES00664"
for p in "${patches[@]}"; do
  out=$(rpcs3 --headless --installpkg "/data/updates/$p")
  echo "$out" | grep -q "Successfully installed" || { echo "$out" >&2; echo "Failed to install $p" >&2; exit 1; }
  echo "   $p"
done

echo "== Decrypting EBOOT"
cp "$DATA/rpcs3-config/rpcs3/dev_hdd0/game/BCES00664/USRDIR/EBOOT.BIN" "$DATA/elf/EBOOT.BIN"
rpcs3 --decrypt /data/elf/EBOOT.BIN >/dev/null
[ "$(head -c 4 "$DATA/elf/EBOOT.elf" | od -An -tx1 | tr -d ' ')" = 7f454c46 ] || { echo "EBOOT decryption failed" >&2; exit 1; }

echo "== Laying out /dev_hdd0"
# The recomp's /dev_hdd0 (PS3_HDD0_ROOT): the installed patch under game/<id>,
# beside which the game writes its saves and caches. Kept out of RPCS3's tree.
rm -rf "$DATA/hdd0/game/BCES00664"
mkdir -p "$DATA/hdd0/game"
cp -r "$DATA/rpcs3-config/rpcs3/dev_hdd0/game/BCES00664" "$DATA/hdd0/game/BCES00664"

echo "== Done"
echo "   executable: $DATA/elf/EBOOT.elf"
echo "   disc root:  $DATA/extracted/disc"
echo "   hdd0 root:  $DATA/hdd0"
