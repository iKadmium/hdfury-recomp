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
    src/keys.cpp)
target_include_directories(hdfury_setup PUBLIC include)
target_link_libraries(hdfury_setup PRIVATE mbedcrypto miniz)
target_compile_features(hdfury_setup PUBLIC cxx_std_20)

add_executable(hdfury-setup cli/main.cpp)
target_link_libraries(hdfury-setup PRIVATE hdfury_setup)
