# hdfury_ui: the player-facing menus (docs/MENUS.md). RmlUi documents drawn
# with Vulkan into the game's window; SDL3 for the window and input.
add_library(hdfury_ui STATIC
    src/ui_smoke.cpp
)
target_include_directories(hdfury_ui PUBLIC include)
target_link_libraries(hdfury_ui PUBLIC SDL3::SDL3-static rmlui)
target_compile_features(hdfury_ui PUBLIC cxx_std_20)

# A link check for the libraries on every preset: opens nothing.
add_executable(hdfury-ui-smoke src/ui_smoke_main.cpp)
target_link_libraries(hdfury-ui-smoke PRIVATE hdfury_ui)
