# The setup tool (docs/PLAN.md, packaging): the user's disc image and the
# game's updates to a data root, without Docker. A library (hdfury_setup,
# reused by the release front end) and a command-line front end
# (hdfury-setup). Builds without any game data.

# mbedTLS (AES, SHA) and miniz (inflate): submodules, only their libraries.
set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
set(GEN_FILES OFF CACHE BOOL "" FORCE)
set(DISABLE_PACKAGE_CONFIG_AND_INSTALL ON CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_SOURCE_DIR}/external/mbedtls" mbedtls EXCLUDE_FROM_ALL)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_FUZZERS OFF CACHE BOOL "" FORCE)
set(BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(INSTALL_PROJECT OFF CACHE BOOL "" FORCE)
set(AMALGAMATE_SOURCES OFF CACHE BOOL "" FORCE)
add_subdirectory("${CMAKE_SOURCE_DIR}/external/miniz" miniz EXCLUDE_FROM_ALL)

add_library(hdfury_setup STATIC
    src/source.cpp
    src/iso9660.cpp
    src/sfo.cpp
    src/pkg.cpp
    src/install.cpp
    src/self.cpp
    src/http.cpp
    src/updates.cpp
    src/keys.cpp)
target_include_directories(hdfury_setup PUBLIC include)
target_link_libraries(hdfury_setup PRIVATE mbedtls mbedx509 mbedcrypto miniz)

# Sony's root certificate (the update server's chain), embedded as a string.
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/certs/scei-dnas-root-05.pem" _sony_root)
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/gen/sony_root.inc.tmp" "R\"PEM(${_sony_root})PEM\"\n")
configure_file("${CMAKE_CURRENT_BINARY_DIR}/gen/sony_root.inc.tmp" "${CMAKE_CURRENT_BINARY_DIR}/gen/sony_root.inc" COPYONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/certs/scei-dnas-root-05.pem")
target_include_directories(hdfury_setup PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/gen")
target_compile_features(hdfury_setup PUBLIC cxx_std_20)

add_executable(hdfury-setup cli/main.cpp)
target_link_libraries(hdfury-setup PRIVATE hdfury_setup)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")   # needs only glibc from the host (see game/CMakeLists.txt)
    target_link_options(hdfury-setup PRIVATE -static-libstdc++ -static-libgcc)
endif()
if(WIN32)
    enable_language(RC)
    target_sources(hdfury-setup PRIVATE "${CMAKE_SOURCE_DIR}/packaging/windows/hdfury.rc")   # the icon
    set_source_files_properties("${CMAKE_SOURCE_DIR}/packaging/windows/hdfury.rc" PROPERTIES
        OBJECT_DEPENDS "${CMAKE_SOURCE_DIR}/packaging/windows/hdfury.ico")
endif()
