# Cross-compile for Linux ARM64 (aarch64) with clang + lld in the dev container.
#
# The C runtime and libstdc++ come from Debian's cross packages
# (libc6-dev-arm64-cross, libstdc++-14-dev-arm64-cross: /usr/aarch64-linux-gnu
# and /usr/lib/gcc-cross/aarch64-linux-gnu), which clang finds by itself for
# --target=aarch64-linux-gnu. SDL2 is Debian's arm64 multiarch package
# (/usr/lib/aarch64-linux-gnu), and glslang is cross-built into /opt/arm64
# (see .devcontainer/Dockerfile). The binary needs only glibc, libstdc++ and
# SDL2 on the device; the Vulkan loader is opened at run time.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_LIBRARY_ARCHITECTURE aarch64-linux-gnu)

set(_triple aarch64-linux-gnu)
set(CMAKE_C_COMPILER clang)
set(CMAKE_CXX_COMPILER clang++)
set(CMAKE_ASM_COMPILER clang)
set(CMAKE_C_COMPILER_TARGET ${_triple})
set(CMAKE_CXX_COMPILER_TARGET ${_triple})
set(CMAKE_ASM_COMPILER_TARGET ${_triple})

set(CMAKE_EXE_LINKER_FLAGS_INIT    "-fuse-ld=lld")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-fuse-ld=lld")

# Libraries and packages only from the target's directories; programs (python,
# the lifting tools) from the host.
set(CMAKE_FIND_ROOT_PATH /opt/arm64 /usr/${_triple} /usr)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
