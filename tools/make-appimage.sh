#!/usr/bin/env bash
# Package a Linux build as an AppImage (inside the dev container: it has
# mksquashfs and the pinned AppImage runtimes under /opt/appimage).
#
#   tools/make-appimage.sh <build dir> <x86_64|aarch64> <out.AppImage> [extra file...]
#
# <build dir> holds game/hdfury and setup/hdfury-setup. The AppImage is the
# type 2 runtime with a squashfs of the AppDir appended (what appimagetool
# makes): AppRun (packaging/linux), the desktop entry and icon, usr/bin/ with
# both programs stripped of debug info, and the extra files (LICENSE ...) in
# usr/share/doc/hdfury-recomp. It needs only glibc from the host (both
# programs link libstdc++ statically); everything else -- the graphics
# drivers, Wayland/X11, PipeWire -- is the host's, which on a handheld is
# what the device's drivers want.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="${1:?usage: make-appimage.sh <build dir> <x86_64|aarch64> <out.AppImage> [extra...]}"
ARCH="${2:?arch}"
OUT="${3:?out}"
shift 3
RUNTIME="/opt/appimage/runtime-$ARCH"
[ -f "$RUNTIME" ] || { echo "no AppImage runtime for $ARCH ($RUNTIME): rebuild the dev container" >&2; exit 1; }

app=$(mktemp -d)
trap 'rm -rf "$app"' EXIT
mkdir -p "$app/usr/bin" "$app/usr/share/applications" "$app/usr/share/icons/hicolor/scalable/apps" \
         "$app/usr/share/doc/hdfury-recomp"
cp "$BUILD/game/hdfury" "$BUILD/setup/hdfury-setup" "$app/usr/bin/"
llvm-strip --strip-debug "$app/usr/bin/hdfury" "$app/usr/bin/hdfury-setup"
install -m 755 "$ROOT/packaging/linux/AppRun" "$app/AppRun"
cp "$ROOT/packaging/linux/hdfury-recomp.desktop" "$app/"
cp "$ROOT/packaging/linux/hdfury-recomp.desktop" "$app/usr/share/applications/"
cp "$ROOT/packaging/linux/hdfury-recomp.svg" "$app/"
cp "$ROOT/packaging/linux/hdfury-recomp.svg" "$app/usr/share/icons/hicolor/scalable/apps/"
ln -s hdfury-recomp.svg "$app/.DirIcon"
for f in "$@"; do cp "$f" "$app/usr/share/doc/hdfury-recomp/"; done

fs=$(mktemp)
mksquashfs "$app" "$fs" -root-owned -noappend -comp zstd -quiet >/dev/null
cat "$RUNTIME" "$fs" > "$OUT"
rm -f "$fs"
chmod 755 "$OUT"
echo "$OUT ($(du -h "$OUT" | cut -f1))"
