#!/usr/bin/env bash
# Build the release packages here, in the dev container (Git Bash + Docker
# Desktop on Windows, or Linux): the game and hdfury-setup for every release
# target, stripped, packaged (Windows: a zip; Linux: an AppImage, made by
# tools/make-appimage.sh), with SHA256SUMS. tools/release.sh runs this on
# the build machine over SSH; it also works on its own.
#
#   tools/build-release.sh <name> [preset...]
#     name     the release's name (its tag), used in the package names
#     preset   default: windows-x64-release linux-x64-release linux-arm64-release,
#              and android-arm64-release when the release key is here
#   HDFURY_RELEASE_JOBS=<n>   parallel compiles (default: the machine's choice;
#                             each lifted file is ~45 MB of C++, a few GB to compile)
#   HDFURY_ANDROID_SIGNING=<prefix>   the Android release key: <prefix>.jks and
#                             <prefix>.env (default ~/.hdfury/android-release;
#                             tools/android/make-release-key.sh makes them)
#
# The game's code is recompiled from its 02.51 executable, which comes from
# Sony's update server (hdfury-setup eboot: downloaded, decrypted, checked);
# no disc is needed. Output: out/release/<name>/. Only the packages leave the
# container; the executable, the update package and the lifted source stay in
# data/ and the build volume.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
cd "$ROOT"
NAME="${1:?usage: tools/build-release.sh <name> [preset...]}"
shift
PRESETS=("$@")
# The Android release key (tools/android/make-release-key.sh). tools/dev.sh
# mounts the keystore into the container and passes the password and alias.
SIGNING="${HDFURY_ANDROID_SIGNING:-$HOME/.hdfury/android-release}"
HAVE_KEY=0
[ -f "$SIGNING.jks" ] && [ -f "$SIGNING.env" ] && HAVE_KEY=1
if [ ${#PRESETS[@]} -eq 0 ]; then
    PRESETS=(windows-x64-release linux-x64-release linux-arm64-release)
    if [ "$HAVE_KEY" = 1 ]; then PRESETS+=(android-arm64-release)
    else echo "[release] no Android release key ($SIGNING.jks/.env): no APK"; fi
fi
for p in "${PRESETS[@]}"; do
    if [[ $p == android-* ]] && [ "$HAVE_KEY" = 0 ]; then
        echo "[release] $p needs the Android release key: $SIGNING.jks and $SIGNING.env (tools/android/make-release-key.sh)" >&2
        exit 1
    fi
done
if [ "$HAVE_KEY" = 1 ]; then
    set -a; . "$SIGNING.env"; set +a
    export HDFURY_ANDROID_KEYSTORE="$SIGNING.jks"
fi
JOBS=()
[ -n "${HDFURY_RELEASE_JOBS:-}" ] && JOBS=(-j "$HDFURY_RELEASE_JOBS")
SHA="$(git rev-parse HEAD)"
echo "[release] $NAME at $SHA: ${PRESETS[*]}"

# The executable the build needs, from Sony's 02.51 update.
tools/dev.sh cmake --preset linux-x64-release >/dev/null
tools/dev.sh cmake --build --preset linux-x64-release --target hdfury-setup
tools/dev.sh build/linux-x64-release/setup/hdfury-setup eboot --out data/elf/EBOOT.elf --dir data/updates

for p in "${PRESETS[@]}"; do
    echo "[release] building $p"
    case $p in
        android-*)
            # A release APK: not debuggable, the release's name, and a version
            # code that only grows (the commits on its branch), which Android
            # needs to take it as an update.
            tools/dev.sh cmake --preset "$p" -DHDFURY_ANDROID_DEBUGGABLE=OFF                 -DHDFURY_ANDROID_VERSION_NAME="$NAME"                 -DHDFURY_ANDROID_VERSION_CODE="$(git rev-list --count HEAD)" >/dev/null
            tools/dev.sh cmake --build --preset "$p" --target hdfury-apk "${JOBS[@]}" ;;
        *)
            tools/dev.sh cmake --preset "$p" >/dev/null   # lifts the executable when it changed (minutes)
            tools/dev.sh cmake --build --preset "$p" --target hdfury hdfury-setup "${JOBS[@]}" ;;
    esac
done

OUT="out/release/$NAME"
rm -rf "$OUT"
mkdir -p "$OUT"
# Packaged inside the container: the build trees are on its volume, and it
# has llvm-strip and Python (zipfile) on every host.
tools/dev.sh bash -c '
set -euo pipefail
name=$1; out=$2; sha=$3; shift 3
root=$PWD   # the repository: /workspace in the dev container, the checkout on the runner
for p in "$@"; do
    stage=$(mktemp -d)
    cp LICENSE README.md "$stage/"
    python3 tools/third-party-notices.py "${p%%-*}" "$stage/THIRD-PARTY-NOTICES.txt"
    printf "hdfury-recomp %s\ncommit %s\ntarget %s\n" "$name" "$sha" "$p" > "$stage/BUILD.txt"
    pkg=hdfury-recomp-$name-${p%-release}
    case $p in
        windows-*)
            cp build/$p/game/hdfury.exe build/$p/setup/hdfury-setup.exe "$stage/"
            (cd "$stage" && python3 -m zipfile -c "$root/$out/$pkg.zip" *) ;;
        linux-x64-*)
            tools/make-appimage.sh build/$p x86_64 "$out/$pkg.AppImage" "$stage"/* ;;
        linux-arm64-*)
            tools/make-appimage.sh build/$p aarch64 "$out/$pkg.AppImage" "$stage"/* ;;
        android-*)
            cp build/$p/android/hdfury.apk "$out/$pkg.apk" ;;
    esac
    rm -rf "$stage"
done
cd "$out" && sha256sum hdfury-recomp-* > SHA256SUMS
' _ "$NAME" "$OUT" "$SHA" "${PRESETS[@]}"
echo "[release] packages in $OUT:"
ls -la "$OUT"
