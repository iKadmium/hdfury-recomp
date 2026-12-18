# hdfury_ui: the player-facing menus (docs/MENUS.md). RmlUi documents drawn
# with Vulkan into the game's window; SDL3 for the window and input.

find_program(GLSLANG_VALIDATOR glslangValidator REQUIRED)
set(_gen "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY "${_gen}")

# Shaders -> SPIR-V as C arrays (ui_vert_spv, ui_frag_spv).
set(_spv_headers "")
foreach(_s vert frag)
    set(_src "${CMAKE_CURRENT_SOURCE_DIR}/src/shaders/ui.${_s}")
    set(_out "${_gen}/ui_${_s}_spv.h")
    add_custom_command(
        OUTPUT "${_out}"
        COMMAND "${GLSLANG_VALIDATOR}" -V --quiet --vn ui_${_s}_spv -o "${_out}" "${_src}"
        DEPENDS "${_src}"
        COMMENT "SPIR-V for ui.${_s}")
    list(APPEND _spv_headers "${_out}")
endforeach()

# ui/assets -> a table in the executable.
file(GLOB_RECURSE _assets CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/assets/*")
add_custom_command(
    OUTPUT "${_gen}/ui_assets.cpp"
    COMMAND "${CMAKE_COMMAND}" -DDIR=${CMAKE_CURRENT_SOURCE_DIR}/assets -DOUT=${_gen}/ui_assets.cpp
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedAssets.cmake"
    DEPENDS ${_assets} "${CMAKE_CURRENT_SOURCE_DIR}/cmake/EmbedAssets.cmake"
    COMMENT "Embedding the menus' assets")

add_library(hdfury_ui STATIC
    src/shell.cpp
    src/game_menu.cpp
    src/rml_host.cpp
    src/settings.cpp
    src/settings_screen.cpp
    src/first_run.cpp
    src/folder_pick.cpp
    src/vk.cpp
    src/vk_host.cpp
    src/render_vk.cpp
    src/ui_smoke.cpp
    "${_gen}/ui_assets.cpp"
    ${_spv_headers}
)
target_include_directories(hdfury_ui PUBLIC include PRIVATE src "${_gen}")
# The Vulkan headers the runtime found (the loader itself comes through SDL).
if(PS3RECOMP_VULKAN_INCLUDE_DIR)
    target_include_directories(hdfury_ui SYSTEM PRIVATE "${PS3RECOMP_VULKAN_INCLUDE_DIR}")
endif()
# rsx_vk_overlay.h: the runtime's hook for drawing over the game (patch 0053).
target_include_directories(hdfury_ui PRIVATE "${PS3RECOMP_DIR}/libs/video")
# hdfury_setup: first run installs the game data (setup/).
target_link_libraries(hdfury_ui PUBLIC SDL3::SDL3-static rmlui hdfury_setup)
target_compile_features(hdfury_ui PUBLIC cxx_std_20)
if(MSVC OR CMAKE_CXX_SIMULATE_ID STREQUAL "MSVC")
    target_compile_options(hdfury_ui PRIVATE /utf-8)
endif()

# A link check for the libraries on every preset: opens nothing.
add_executable(hdfury-ui-smoke src/ui_smoke_main.cpp)
target_link_libraries(hdfury-ui-smoke PRIVATE hdfury_ui)

# The launcher on its own, for working on the menus without the game:
# hdfury-menus (prints the choice).
add_executable(hdfury-menus src/menus_main.cpp)
target_link_libraries(hdfury-menus PRIVATE hdfury_ui)
