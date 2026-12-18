# The menus' libraries, built from source for every preset and linked
# statically: SDL3 (window, input, file dialogs), FreeType (fonts) and RmlUi
# (the menus themselves). See docs/MENUS.md.
include_guard(GLOBAL)

set(_ext "${CMAKE_SOURCE_DIR}/external")
foreach(_d SDL RmlUi freetype)
    if(NOT EXISTS "${_ext}/${_d}/CMakeLists.txt")
        message(FATAL_ERROR "external/${_d} is missing: run `git submodule update --init`")
    endif()
endforeach()

set(_saved_shared ${BUILD_SHARED_LIBS})
set(BUILD_SHARED_LIBS OFF)

# SDL3
set(SDL_SHARED OFF CACHE BOOL "" FORCE)
set(SDL_STATIC ON CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_TESTS OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
set(SDL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
set(SDL_VULKAN ON CACHE BOOL "" FORCE)
set(SDL_OPENGL OFF CACHE BOOL "" FORCE)
set(SDL_OPENGLES OFF CACHE BOOL "" FORCE)
set(SDL_GPU OFF CACHE BOOL "" FORCE)
set(SDL_RENDER_GPU OFF CACHE BOOL "" FORCE)
set(SDL_CAMERA OFF CACHE BOOL "" FORCE)
set(SDL_X11_XTEST OFF CACHE BOOL "" FORCE)   # synthetic input: unused
if(ANDROID)
    # SDL's Java half (SDLActivity and friends) as a jar, for the APK
    # (android/CMakeLists.txt).
    set(SDL_ANDROID_JAR ON CACHE BOOL "" FORCE)
endif()
add_subdirectory("${_ext}/SDL" SDL3 EXCLUDE_FROM_ALL SYSTEM)

# FreeType: no optional codecs (the menus ship plain .ttf/.otf fonts)
set(FT_DISABLE_ZLIB ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BZIP2 ON CACHE BOOL "" FORCE)
set(FT_DISABLE_PNG ON CACHE BOOL "" FORCE)
set(FT_DISABLE_HARFBUZZ ON CACHE BOOL "" FORCE)
set(FT_DISABLE_BROTLI ON CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
add_subdirectory("${_ext}/freetype" freetype EXCLUDE_FROM_ALL SYSTEM)

# RmlUi, finding the FreeType above (cmake/find/FindFreetype.cmake)
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/cmake/find")
set(RMLUI_SAMPLES OFF CACHE BOOL "" FORCE)
set(RMLUI_FONT_ENGINE "freetype" CACHE STRING "" FORCE)
set(RMLUI_PRECOMPILED_HEADERS OFF CACHE BOOL "" FORCE)
set(RMLUI_COMPILER_OPTIONS OFF CACHE BOOL "" FORCE)
set(RMLUI_INSTALL_RUNTIME_DEPENDENCIES OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING OFF)
add_subdirectory("${_ext}/RmlUi" RmlUi EXCLUDE_FROM_ALL SYSTEM)

set(BUILD_SHARED_LIBS ${_saved_shared})
