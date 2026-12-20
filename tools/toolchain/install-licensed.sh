#!/usr/bin/env bash
# The toolchain parts whose licences do not let us redistribute them, installed
# on the machine that uses them (.devcontainer/Dockerfile; tools/runner/README.md):
#
#   /opt/licensed/current/xwin           the MSVC CRT and Windows SDK (xwin)
#   /opt/licensed/current/win64          glslang and SPIRV-Tools built against
#                                        them, and the Vulkan headers
#   /opt/licensed/current/android-sdk    the Android SDK: platform, build tools, NDK
#   /opt/licensed/current/android-arm64  glslang and SPIRV-Tools built with the NDK
#
# The toolchain image points /opt/xwin, /opt/win64, /opt/android-sdk and
# /opt/android-arm64 there, so the builds see the usual paths. The dev image
# runs this while it is built; the release runner image does not contain
# these files (it is published) and runs this at start into a volume.
#
# Running it accepts, for this machine, Microsoft's licence for the MSVC CRT
# and Windows SDK (https://go.microsoft.com/fwlink/?LinkId=2086102) and the
# Android SDK licence (https://developer.android.com/studio/terms); the
# project owner accepted both for this project (2026-11-29).
#
# Idempotent: it installs into a folder named after this script's checksum,
# then points current at it and removes older ones, so editing a pin below
# installs again, and an interrupted install is never the one in use.
#   install-licensed.sh [root]    (default /opt/licensed; run as root)
set -euo pipefail

XWIN_VER=0.10.0
XWIN_SHA256=d870eb4b2f390878af6da1ccd3cf321d22fcb72720984853b4be732ae597fc88
# Keep these three in step with the Dockerfile (the image builds them for Linux ARM64).
GLSLANG_VER=15.2.0
SPIRV_TOOLS_VER=v2025.1
SPIRV_HEADERS_VER=vulkan-sdk-1.4.309.0
ANDROID_CMDLINE_TOOLS=17093898
ANDROID_CMDLINE_TOOLS_SHA256=c71a5ad028f8cd0ed744b0876beb0007f93d082a7ba3e215685bb2b6420da9d3
ANDROID_PLATFORM=android-36
ANDROID_BUILD_TOOLS=36.1.0
ANDROID_NDK=29.0.14206865

ROOT="${1:-/opt/licensed}"
STAMP="$(sha256sum "$0" | cut -c1-16)"
DEST="$ROOT/$STAMP"
if [ -L "$ROOT/current" ] && [ "$(readlink "$ROOT/current")" = "$STAMP" ] && [ -f "$DEST/.complete" ]; then
    echo "[licensed] up to date ($STAMP)"
    exit 0
fi
echo "[licensed] installing into $DEST (MSVC CRT + Windows SDK, Android SDK/NDK; 15-30 min)"
rm -rf "$DEST" "$ROOT"/.tmp.*   # an interrupted install's leftovers
mkdir -p "$DEST"
# Scratch space on the same filesystem as the install: xwin moves its unpacked
# files into place, which fails across filesystems (a volume is one of its own).
TMP="$(mktemp -d "$ROOT/.tmp.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT

# The MSVC CRT and Windows SDK.
curl -fsSL -o "$TMP/xwin.tgz" \
    "https://github.com/Jake-Shadle/xwin/releases/download/$XWIN_VER/xwin-$XWIN_VER-x86_64-unknown-linux-musl.tar.gz"
echo "$XWIN_SHA256  $TMP/xwin.tgz" | sha256sum -c -
tar -xzf "$TMP/xwin.tgz" -C "$TMP"
"$TMP/xwin-$XWIN_VER-x86_64-unknown-linux-musl/xwin" --accept-license --arch x86_64 \
    --cache-dir "$TMP/xwin-cache" splat --include-debug-libs --output "$DEST/xwin"
rm -rf "$TMP/xwin-cache" "$TMP"/xwin-*

# The Android SDK: one platform, build tools (aapt2, d8, zipalign, apksigner)
# and the NDK. ndk/current names the pinned NDK (ANDROID_NDK_HOME in the image).
SDK="$DEST/android-sdk"
curl -fsSL -o "$TMP/cmdline-tools.zip" \
    "https://dl.google.com/android/repository/commandlinetools-linux-${ANDROID_CMDLINE_TOOLS}_latest.zip"
echo "$ANDROID_CMDLINE_TOOLS_SHA256  $TMP/cmdline-tools.zip" | sha256sum -c -
mkdir -p "$SDK/cmdline-tools"
unzip -q "$TMP/cmdline-tools.zip" -d "$SDK/cmdline-tools"
mv "$SDK/cmdline-tools/cmdline-tools" "$SDK/cmdline-tools/latest"
# (yes ends on SIGPIPE when sdkmanager stops reading -- at once, in tools that
# say --licenses is no longer needed -- which pipefail would count as a
# failure; the --install below fails anyway if a licence were not accepted.)
yes | "$SDK/cmdline-tools/latest/bin/sdkmanager" --sdk_root="$SDK" --licenses >/dev/null || true
"$SDK/cmdline-tools/latest/bin/sdkmanager" --sdk_root="$SDK" --install \
    "platforms;$ANDROID_PLATFORM" "build-tools;$ANDROID_BUILD_TOOLS" "ndk;$ANDROID_NDK" >/dev/null
ln -s "$ANDROID_NDK" "$SDK/ndk/current"
NDK_TOOLCHAIN="$SDK/ndk/$ANDROID_NDK/build/cmake/android.toolchain.cmake"

# glslang (HLSL -> SPIR-V) for Windows and Android, at the version the Linux
# packages have, so every platform translates shaders identically.
git clone -q --depth 1 --branch "$GLSLANG_VER" https://github.com/KhronosGroup/glslang.git "$TMP/glslang"
build_glslang() {   # <prefix> <binaries ON|OFF> <cmake args...>
    local prefix=$1 bins=$2; shift 2
    cmake -S "$TMP/glslang" -B "$TMP/glslang/build" -G Ninja "$@" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DENABLE_OPT=OFF -DGLSLANG_TESTS=OFF -DGLSLANG_ENABLE_INSTALL=ON \
        -DENABLE_GLSLANG_BINARIES="$bins" -DBUILD_SHARED_LIBS=OFF
    cmake --build "$TMP/glslang/build"
    cmake --install "$TMP/glslang/build"
    rm -rf "$TMP/glslang/build"
}
build_glslang "$DEST/win64" ON \
    -DCMAKE_TOOLCHAIN_FILE=/opt/toolchains/windows-x64-clang-cl.cmake -DXWIN_DIR="$DEST/xwin" \
    -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL
build_glslang "$DEST/android-arm64" OFF \
    -DCMAKE_TOOLCHAIN_FILE="$NDK_TOOLCHAIN" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=31
# The Vulkan headers for Windows builds, on their own so they never see /usr/include.
cp -r /usr/include/vulkan /usr/include/vk_video "$DEST/win64/include/"

# SPIRV-Tools (the game's SPIR-V optimiser) for both, with the SPIRV-Headers it pins.
git clone -q --depth 1 --branch "$SPIRV_HEADERS_VER" https://github.com/KhronosGroup/SPIRV-Headers.git "$TMP/spirv-headers"
git clone -q --depth 1 --branch "$SPIRV_TOOLS_VER" https://github.com/KhronosGroup/SPIRV-Tools.git "$TMP/spirv-tools"
build_spirv_tools() {   # <prefix> <cmake args...>
    local prefix=$1; shift
    cmake -S "$TMP/spirv-headers" -B "$TMP/spirv-headers/build" -G Ninja -DCMAKE_INSTALL_PREFIX="$prefix"
    cmake --install "$TMP/spirv-headers/build"
    rm -rf "$TMP/spirv-headers/build"
    cmake -S "$TMP/spirv-tools" -B "$TMP/spirv-tools/build" -G Ninja "$@" \
        -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DSPIRV-Headers_SOURCE_DIR="$TMP/spirv-headers" \
        -DSPIRV_SKIP_TESTS=ON -DSPIRV_SKIP_EXECUTABLES=ON -DSPIRV_WERROR=OFF -DBUILD_SHARED_LIBS=OFF
    cmake --build "$TMP/spirv-tools/build"
    cmake --install "$TMP/spirv-tools/build"
    rm -rf "$TMP/spirv-tools/build"
}
build_spirv_tools "$DEST/android-arm64" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK_TOOLCHAIN" -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=31 -DANDROID_STL=c++_static
build_spirv_tools "$DEST/win64" \
    -DCMAKE_TOOLCHAIN_FILE=/opt/toolchains/windows-x64-clang-cl.cmake -DXWIN_DIR="$DEST/xwin" \
    -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreadedDLL

chmod -R a+rX "$DEST"
touch "$DEST/.complete"
ln -sfn "$STAMP" "$ROOT/current.new" && mv -T "$ROOT/current.new" "$ROOT/current"
for old in "$ROOT"/*/; do
    old="${old%/}"
    [ -L "$old" ] && continue   # current itself
    [ "$(basename "$old")" = "$STAMP" ] || rm -rf "$old"
done
echo "[licensed] installed ($STAMP)"
