# Cross-compile for Android (arm64-v8a) with the NDK in the dev container.
#
# A thin wrapper over the NDK's own toolchain file: Android 12 (API 31) and
# up, libc++ linked in statically (the game is one shared library, libmain.so,
# so there is no other C++ library in the process to share it with), and
# glslang from /opt/android-arm64, cross-built at the same version as the
# other platforms (see .devcontainer/Dockerfile). The Vulkan loader is opened
# at run time, as on Linux.
if(NOT DEFINED ENV{ANDROID_NDK_HOME})
    message(FATAL_ERROR "ANDROID_NDK_HOME is not set: build in the dev container (tools/dev.sh)")
endif()

set(ANDROID_ABI arm64-v8a)
set(ANDROID_PLATFORM 31)
set(ANDROID_STL c++_static)
# 16 KB pages: Android 15 devices may use them, and a library linked for 4 KB
# pages does not load there. The NDK's default since r28; said here anyway.
set(ANDROID_SUPPORT_FLEXIBLE_PAGE_SIZES ON)

include("$ENV{ANDROID_NDK_HOME}/build/cmake/android.toolchain.cmake")

list(APPEND CMAKE_FIND_ROOT_PATH /opt/android-arm64)
