#!/usr/bin/env bash
# Build tools/android/pipeline_probe.cpp in the dev container and run it on the
# connected Android device over adb: one graphics pipeline from a vertex and a
# fragment shader, outside the game (see the .cpp for what it builds).
#   tools/android/probe.sh <vs.hlsl|vs.spv> <fs.hlsl|fs.spv>
# Prints the probe's output and its exit status: 0 built, 1 refused by the
# driver, 139 the driver crashed. ANDROID_SERIAL picks the device.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
export MSYS_NO_PATHCONV=1
[ $# -eq 2 ] || { echo "usage: $0 <vs> <fs>"; exit 64; }
OUT="$ROOT/out/android-probe"
HOST_OUT="$(cd "$ROOT" && (pwd -W 2>/dev/null || pwd))/out/android-probe"
mkdir -p "$OUT"
SRC="$ROOT/tools/android/pipeline_probe.cpp"
if [ ! -f "$OUT/pipeline_probe" ] || [ "$SRC" -nt "$OUT/pipeline_probe" ]; then
    HDFURY_SKIP_IMAGE_BUILD=1 "$ROOT/tools/dev.sh" bash -c '
        set -e
        CXX=$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang++
        $CXX -std=c++20 -O1 -I/opt/android-arm64/include tools/android/pipeline_probe.cpp \
            -L/opt/android-arm64/lib -Wl,--start-group -lglslang -lSPIRV -lMachineIndependent \
            -lGenericCodeGen -lOSDependent -lglslang-default-resource-limits -Wl,--end-group \
            -lvulkan -static-libstdc++ -o out/android-probe/pipeline_probe'
fi
D=/data/local/tmp/hdfury-probe
adb shell mkdir -p "$D" >/dev/null
adb push -q "$HOST_OUT/pipeline_probe" "$D/pipeline_probe" >/dev/null 2>&1 || adb push "$HOST_OUT/pipeline_probe" "$D/pipeline_probe" >/dev/null
adb push "$1" "$D/vs.${1##*.}" >/dev/null
adb push "$2" "$D/fs.${2##*.}" >/dev/null
set +e
adb shell "cd $D && chmod +x pipeline_probe && ./pipeline_probe vs.${1##*.} fs.${2##*.}; echo exit=\$?"
