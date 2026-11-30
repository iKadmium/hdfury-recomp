# Cross-compile for Windows x64 from Linux with clang-cl + lld-link, using the
# MSVC CRT and Windows SDK laid out by `xwin splat` (see .devcontainer/Dockerfile).
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_VERSION 10.0)
set(CMAKE_SYSTEM_PROCESSOR AMD64)

if(NOT DEFINED XWIN_DIR)
    set(XWIN_DIR "$ENV{XWIN_DIR}")
endif()
if(NOT XWIN_DIR OR NOT EXISTS "${XWIN_DIR}/crt/include")
    message(FATAL_ERROR "XWIN_DIR (${XWIN_DIR}) does not hold an xwin splat; run inside the dev container")
endif()
# try_compile projects re-run this file; make sure they see the same SDK.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES XWIN_DIR)

set(CMAKE_C_COMPILER   clang-cl)
set(CMAKE_CXX_COMPILER clang-cl)
set(CMAKE_ASM_MASM_COMPILER llvm-ml)
set(CMAKE_LINKER  lld-link)
set(CMAKE_AR      llvm-lib)
set(CMAKE_RC_COMPILER llvm-rc)
set(CMAKE_MT      llvm-mt)

set(_triple "--target=x86_64-pc-windows-msvc")
set(_inc
    "/imsvc${XWIN_DIR}/crt/include"
    "/imsvc${XWIN_DIR}/sdk/include/ucrt"
    "/imsvc${XWIN_DIR}/sdk/include/um"
    "/imsvc${XWIN_DIR}/sdk/include/shared"
    "/imsvc${XWIN_DIR}/sdk/include/winrt")
list(JOIN _inc " " _inc)
set(CMAKE_C_FLAGS_INIT   "${_triple} ${_inc}")
set(CMAKE_CXX_FLAGS_INIT "${_triple} ${_inc}")
set(CMAKE_RC_FLAGS_INIT  "-I${XWIN_DIR}/sdk/include/um -I${XWIN_DIR}/sdk/include/shared")

set(_libs
    "/libpath:${XWIN_DIR}/crt/lib/x86_64"
    "/libpath:${XWIN_DIR}/sdk/lib/um/x86_64"
    "/libpath:${XWIN_DIR}/sdk/lib/ucrt/x86_64")
list(JOIN _libs " " _libs)
set(CMAKE_EXE_LINKER_FLAGS_INIT    "${_libs}")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "${_libs}")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "${_libs}")

# Never pick up Linux host libraries or headers. /opt/win64 holds Windows-target
# libraries cross-built into the dev image (glslang).
set(CMAKE_FIND_ROOT_PATH "${XWIN_DIR}" /opt/win64)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
