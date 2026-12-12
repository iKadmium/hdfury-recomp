# RmlUi's find_package(Freetype) resolves to the FreeType built from
# external/freetype (cmake/UiDeps.cmake), not a system copy.
if(TARGET freetype AND NOT TARGET Freetype::Freetype)
    add_library(Freetype::Freetype ALIAS freetype)
endif()
set(Freetype_FOUND TRUE)
set(FREETYPE_FOUND TRUE)
set(FREETYPE_VERSION_STRING "2.15.0")
