# Sign the APK (android/CMakeLists.txt, the hdfury-apk target), with the key
# the environment gives when it runs:
#   HDFURY_ANDROID_KEYSTORE        the release keystore (tools/dev.sh mounts it)
#   HDFURY_ANDROID_KEYSTORE_PASS   its password (read by apksigner from the
#                                  environment, never on a command line)
#   HDFURY_ANDROID_KEY_ALIAS       the key in it
# none of them: the debug key. -D APKSIGNER, IN, OUT, DEBUG_KEYSTORE.
if(NOT "$ENV{HDFURY_ANDROID_KEYSTORE}" STREQUAL "")
    if("$ENV{HDFURY_ANDROID_KEYSTORE_PASS}" STREQUAL "" OR "$ENV{HDFURY_ANDROID_KEY_ALIAS}" STREQUAL "")
        message(FATAL_ERROR "HDFURY_ANDROID_KEYSTORE is set, but not HDFURY_ANDROID_KEYSTORE_PASS and HDFURY_ANDROID_KEY_ALIAS")
    endif()
    set(_args --ks "$ENV{HDFURY_ANDROID_KEYSTORE}" --ks-pass env:HDFURY_ANDROID_KEYSTORE_PASS
              --ks-key-alias "$ENV{HDFURY_ANDROID_KEY_ALIAS}")
    set(_which "the release key ($ENV{HDFURY_ANDROID_KEY_ALIAS})")
else()
    set(_args --ks "${DEBUG_KEYSTORE}" --ks-pass pass:android --ks-key-alias androiddebugkey)
    set(_which "the debug key")
endif()
file(REMOVE "${OUT}")
execute_process(COMMAND "${APKSIGNER}" sign ${_args} --in "${IN}" --out "${OUT}" RESULT_VARIABLE _rc)
if(NOT _rc EQUAL 0)
    message(FATAL_ERROR "apksigner failed (${_rc})")
endif()
message(STATUS "hdfury.apk signed with ${_which}")
