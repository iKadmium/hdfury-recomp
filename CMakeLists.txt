cmake_minimum_required(VERSION 3.25)
project(hdfury_recomp LANGUAGES C CXX)

# Stage 0: the toolkit itself. Builds the ps3recomp runtime (with the Vulkan RSX
# backend, our only graphics target) and its tests, for whichever platform the
# preset selects. The game target joins once the lifting pipeline is wired up.
set(PS3RECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/external/ps3recomp")
if(NOT EXISTS "${PS3RECOMP_DIR}/CMakeLists.txt")
    message(FATAL_ERROR "external/ps3recomp is missing: run `git submodule update --init`")
endif()

# Local fixes not yet upstream (patches/ps3recomp/). Idempotent.
execute_process(
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/tools/apply-patches.sh"
    RESULT_VARIABLE _patch_rc)
if(NOT _patch_rc EQUAL 0)
    message(FATAL_ERROR "Applying patches/ps3recomp failed")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/tools/apply-patches.sh)

# The menus' libraries first: the runtime takes its SDL3 from them.
include(cmake/UiDeps.cmake)

add_subdirectory("${PS3RECOMP_DIR}" ps3recomp)

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The menus (SDL3, FreeType and RmlUi come from cmake/UiDeps.cmake above).
add_subdirectory(ui)

# The setup tool: the user's disc and the game's updates to a data root
# (needs no game data to build).
add_subdirectory(setup)

# The game itself; skipped when data/elf/EBOOT.elf is absent (e.g. in CI).
add_subdirectory(game)

# Android: the game's library packed into an APK.
if(ANDROID)
    add_subdirectory(android)
endif()
