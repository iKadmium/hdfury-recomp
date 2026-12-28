# The Android app: the game's library (libmain.so, game/CMakeLists.txt) and
# SDL's Java half packed into an APK with the SDK's own tools (aapt2, javac,
# d8, zipalign, apksigner), through SDL's CMake helpers -- no Gradle.
#
#   cmake --build --preset android-arm64-release --target hdfury-apk
#   -> build/android-arm64-release/android/hdfury.apk
#
# Signed when it is built (android/sign-apk.cmake): with the release key when
# the build's environment names one (HDFURY_ANDROID_KEYSTORE, its password in
# HDFURY_ANDROID_KEYSTORE_PASS, its alias in HDFURY_ANDROID_KEY_ALIAS; see
# tools/dev.sh and tools/build-release.sh), otherwise with a debug key kept in
# build/, so an install over an earlier build is accepted.

if(NOT TARGET hdfury)
    message(STATUS "Android:         no game target (no EBOOT), so no APK")
    return()
endif()
if(NOT TARGET SDL3::Jar)
    message(FATAL_ERROR "SDL's Java jar was not built (a JDK and the Android platform are needed)")
endif()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_SOURCE_DIR}/external/SDL/cmake/android")
find_package(Java REQUIRED COMPONENTS Development)
find_package(SdlAndroidPlatform MODULE REQUIRED)
find_package(SdlAndroid MODULE REQUIRED)
include(SdlAndroidFunctions)

set(HDFURY_ANDROID_PACKAGE "io.github.ikadmium.hdfury")
set(HDFURY_ANDROID_VERSION_CODE 1 CACHE STRING "The APK's versionCode (increases with each release)")
set(HDFURY_ANDROID_VERSION_NAME "0.0-dev" CACHE STRING "The APK's versionName")
# Debuggable: run-as reaches the app's private files (tools/android). Releases
# turn it off (tools/build-release.sh).
option(HDFURY_ANDROID_DEBUGGABLE "Mark the APK debuggable" ON)
set(_no_debug NO_DEBUG)
if(HDFURY_ANDROID_DEBUGGABLE)
    set(_no_debug "")
endif()

set(_manifest "${CMAKE_CURRENT_BINARY_DIR}/AndroidManifest.xml")
configure_file(AndroidManifest.xml.in "${_manifest}" @ONLY)

sdl_android_compile_resources(hdfury-res RESFOLDER res)
sdl_android_link_resources(hdfury-apk-linked ${_no_debug}
    MANIFEST "${_manifest}"
    PACKAGE ${HDFURY_ANDROID_PACKAGE}
    RES_TARGETS hdfury-res
    MIN_SDK_VERSION 31
    TARGET_SDK_VERSION 35)

# The activity -> a jar -> classes.dex, with SDL's jar.
set(_java "${CMAKE_CURRENT_SOURCE_DIR}/java/io/github/ikadmium/hdfury/HdfuryActivity.java")
set(_classes "${CMAKE_CURRENT_BINARY_DIR}/classes")
set(_jar "${CMAKE_CURRENT_BINARY_DIR}/hdfury-activity.jar")
add_custom_command(
    OUTPUT "${_jar}"
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${_classes}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_classes}"
    COMMAND ${Java_JAVAC_EXECUTABLE} -encoding utf-8 --release 11
        "${_java}" $<TARGET_PROPERTY:hdfury-apk-linked,JAVA_R>
        -cp "$<TARGET_PROPERTY:SDL3::Jar,JAR_FILE>:${SDL_ANDROID_PLATFORM_ANDROID_JAR}"
        -d "${_classes}"
    COMMAND ${Java_JAR_EXECUTABLE} cf "${_jar}" -C "${_classes}" .
    DEPENDS "${_java}" $<TARGET_PROPERTY:hdfury-apk-linked,OUTPUTS> "$<TARGET_PROPERTY:SDL3::Jar,JAR_FILE>"
    VERBATIM)
add_custom_target(hdfury-activity-jar DEPENDS "${_jar}")

set(_dexdir "${CMAKE_CURRENT_BINARY_DIR}/dex")
file(MAKE_DIRECTORY "${_dexdir}")
add_custom_command(
    OUTPUT "${_dexdir}/classes.dex"
    COMMAND SdlAndroid::d8 "${_jar}" "$<TARGET_PROPERTY:SDL3::Jar,JAR_FILE>"
        --lib "${SDL_ANDROID_PLATFORM_ANDROID_JAR}" --min-api 31 --output "${_dexdir}"
    DEPENDS "${_jar}" "$<TARGET_PROPERTY:SDL3::Jar,JAR_FILE>"
    VERBATIM)
add_custom_target(hdfury-dex DEPENDS "${_dexdir}/classes.dex")
set_property(TARGET hdfury-dex PROPERTY OUTPUT "${_dexdir}/classes.dex")

# One debug key for every build tree (build/ is a named volume in the dev
# container), so reinstalling over an earlier build keeps the app's data.
set(_keystore "${CMAKE_SOURCE_DIR}/build/android-debug.keystore")
add_custom_command(
    OUTPUT "${_keystore}"
    COMMAND SdlAndroid::keytool -genkey -keystore "${_keystore}" -storepass android
        -alias androiddebugkey -keypass android -keyalg RSA -keysize 2048 -validity 10000
        -dname "CN=Android Debug, O=Android, C=US"
    VERBATIM)
add_custom_target(hdfury-debug-keystore DEPENDS "${_keystore}")
set_property(TARGET hdfury-debug-keystore PROPERTY OUTPUT "${_keystore}")

# The linked resources + classes.dex + the game's library, stripped of its
# debug information (1.4 GB with it; the unstripped game/libmain.so stays in
# the build tree for symbolising crashes and profiles).
set(_work "${CMAKE_CURRENT_BINARY_DIR}/intermediates/apk")
set(_unaligned "${CMAKE_CURRENT_BINARY_DIR}/intermediates/hdfury-unaligned.apk")
file(MAKE_DIRECTORY "${_work}")
find_package(Python3 COMPONENTS Interpreter REQUIRED)
file(GLOB _licenses CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/packaging/licenses/*.txt")
add_custom_command(
    OUTPUT "${_unaligned}"
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${_work}/lib"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_work}/lib/${ANDROID_ABI}"
    COMMAND "${CMAKE_COMMAND}" -E copy "$<TARGET_PROPERTY:hdfury-apk-linked,OUTPUT>" "${_unaligned}"
    COMMAND "${CMAKE_COMMAND}" -E copy "${_dexdir}/classes.dex" "${_work}/classes.dex"
    COMMAND "${CMAKE_STRIP}" --strip-debug -o "${_work}/lib/${ANDROID_ABI}/libmain.so" "$<TARGET_FILE:hdfury>"
    COMMAND SdlAndroid::zip -q -j "${_unaligned}" "${_work}/classes.dex"
    COMMAND SdlAndroid::zip -q "${_unaligned}" "lib/${ANDROID_ABI}/libmain.so"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_work}/assets"
    COMMAND "${CMAKE_COMMAND}" -E copy "${CMAKE_SOURCE_DIR}/LICENSE" "${_work}/assets/LICENSE"
    COMMAND Python3::Interpreter "${CMAKE_SOURCE_DIR}/tools/third-party-notices.py" android "${_work}/assets/THIRD-PARTY-NOTICES.txt"
    COMMAND SdlAndroid::zip -q "${_unaligned}" "assets/LICENSE" "assets/THIRD-PARTY-NOTICES.txt"
    WORKING_DIRECTORY "${_work}"
    DEPENDS hdfury "$<TARGET_FILE:hdfury>" "${_dexdir}/classes.dex" "$<TARGET_PROPERTY:hdfury-apk-linked,OUTPUT>"
        "${CMAKE_SOURCE_DIR}/tools/third-party-notices.py" ${_licenses}
    VERBATIM)
add_custom_target(hdfury-apk-unaligned DEPENDS "${_unaligned}")
add_dependencies(hdfury-apk-unaligned hdfury-dex hdfury-apk-linked)
set_property(TARGET hdfury-apk-unaligned PROPERTY OUTPUT "${_unaligned}")
sdl_apk_align(hdfury-apk-aligned hdfury-apk-unaligned
    OUTDIR "${CMAKE_CURRENT_BINARY_DIR}/intermediates")
# Signed on every build, with the key the environment gives now: a release
# key and the debug key never leave one behind for the other.
add_custom_target(hdfury-apk
    COMMAND "${CMAKE_COMMAND}"
        "-DAPKSIGNER=$<TARGET_FILE:SdlAndroid::apksigner>"
        "-DIN=$<TARGET_PROPERTY:hdfury-apk-aligned,OUTPUT>"
        "-DOUT=${CMAKE_CURRENT_BINARY_DIR}/hdfury.apk"
        "-DDEBUG_KEYSTORE=${_keystore}"
        -P "${CMAKE_CURRENT_SOURCE_DIR}/sign-apk.cmake"
    VERBATIM)
add_dependencies(hdfury-apk hdfury-apk-aligned hdfury-debug-keystore)
