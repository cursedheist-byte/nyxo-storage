cmake_minimum_required(VERSION 3.22)

project(nyxo_android LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Every file this build needs is supplied by the repository:
#   ../../../../../shared   the real storage engine, metadata store, TDLib client
#   nyxo_jni.cpp            the JNI bridge that exposes them to Kotlin
#
# The five parent hops go cpp -> main -> src -> app -> android -> repository.
#
# The master key is wrapped by the Android Keystore in Kotlin
# (MasterKeyStore.kt); no native keystore code is needed on this platform.
#
# TDLib is a prebuilt shared library (libtdjson.so) produced by
# android/tdlib/build-tdlib.bat and committed to the release assets, because
# compiling it takes well over an hour and needs a host-native generation pass.
set(NYXO_SHARED_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../shared)
set(NYXO_TDLIB_DIR  ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../prebuilt/tdlib/${ANDROID_ABI})

if(NOT EXISTS ${NYXO_TDLIB_DIR}/libtdjson.so)
    message(FATAL_ERROR
        "libtdjson.so for ${ANDROID_ABI} is missing.\n"
        "Build it first with android/tdlib/build-tdlib.bat, which places the\n"
        "library (and its OpenSSL dependencies) in prebuilt/tdlib/${ANDROID_ABI}/.")
endif()

# ---- vendored SQLite amalgamation, compiled as C ----------------------------
add_library(nyxo_sqlite STATIC ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../third_party/sqlite/sqlite3.c)
target_include_directories(nyxo_sqlite PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../third_party/sqlite)
target_compile_definitions(nyxo_sqlite PRIVATE
    SQLITE_THREADSAFE=1
    SQLITE_DQS=0
    SQLITE_OMIT_DEPRECATED
    SQLITE_OMIT_LOAD_EXTENSION
    SQLITE_DEFAULT_MEMSTATUS=0
    SQLITE_USE_URI=0)

# ---- the shared core, unchanged --------------------------------------------
file(GLOB_RECURSE NYXO_SHARED_SRC CONFIGURE_DEPENDS
    ${NYXO_SHARED_DIR}/src/core/*.cpp
    ${NYXO_SHARED_DIR}/src/metadata/*.cpp
    ${NYXO_SHARED_DIR}/src/storage/*.cpp
    ${NYXO_SHARED_DIR}/src/telegram/*.cpp
    ${NYXO_SHARED_DIR}/src/vault/*.cpp)

# The Android platform seam: library loading, environment, threads, plus the
# AES-256-GCM and SHA-256 implementations behind the shared security headers.
add_library(nyxo_core STATIC
    ${NYXO_SHARED_SRC}
    ${NYXO_SHARED_DIR}/platform/android/platform_android.cpp
    ${NYXO_SHARED_DIR}/platform/android/crypto_android.cpp
    ${NYXO_SHARED_DIR}/platform/android/hash_android.cpp)

target_include_directories(nyxo_core PUBLIC
    ${NYXO_SHARED_DIR}/include
    ${NYXO_TDLIB_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../third_party)

# OpenSSL 3 for Android. Both the shared security layer (crypto_android.cpp and
# hash_android.cpp use EVP for AES-256-GCM and SHA-256) and the prebuilt TDLib
# need it. The prebuilt tree ships static archives per ABI, so linking them
# keeps the APK free of an extra libcrypto.so.
set(NYXO_OSSL_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../prebuilt/openssl/${ANDROID_ABI})

if(NOT EXISTS ${NYXO_OSSL_DIR}/libcrypto.a)
    message(FATAL_ERROR
        "OpenSSL for ${ANDROID_ABI} is missing. Copy libcrypto.a, libssl.a and "
        "include/ from the KDAB android_openssl prebuilts into "
        "prebuilt/openssl/${ANDROID_ABI}/.")
endif()

add_library(nyxo_openssl_crypto STATIC IMPORTED)
set_target_properties(nyxo_openssl_crypto PROPERTIES
    IMPORTED_LOCATION ${NYXO_OSSL_DIR}/libcrypto.a)

add_library(nyxo_openssl_ssl STATIC IMPORTED)
set_target_properties(nyxo_openssl_ssl PROPERTIES
    IMPORTED_LOCATION ${NYXO_OSSL_DIR}/libssl.a)


target_link_libraries(nyxo_core PUBLIC nyxo_sqlite ${CMAKE_DL_LIBS})

target_compile_definitions(nyxo_core PUBLIC
    NYXO_VIRTUAL_CAPACITY_DEFAULT=1000000000000000ULL
    NYXO_ANDROID=1)

target_include_directories(nyxo_core PUBLIC ${NYXO_OSSL_DIR}/include)

# libssl must come before libcrypto on the link line: it calls into it.
target_link_libraries(nyxo_core PUBLIC
    nyxo_openssl_ssl
    nyxo_openssl_crypto
    z)

# The shared sources are written for MSVC at /W4 with /permissive-; clang needs
# the equivalent but must not fail on TDLib's own headers.
target_compile_options(nyxo_core PRIVATE
    -Wall -Wextra -Wno-unused-parameter -Wno-sign-conversion
    -fexceptions -frtti)

# ---- the JNI bridge --------------------------------------------------------
add_library(nyxo SHARED
    nyxo_jni.cpp)

target_include_directories(nyxo PRIVATE
    ${NYXO_SHARED_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(nyxo PRIVATE nyxo_core)

# libtdjson.so is loaded at run time by the shared TDLib client through
# dlopen("libtdjson.so"). Linking it as an imported target is what makes the
# Android Gradle plugin package the file into the APK; no symbol is referenced
# at link time, which is deliberate, because TDLib is resolved dynamically.
add_library(tdjson_prebuilt SHARED IMPORTED)
set_target_properties(tdjson_prebuilt PROPERTIES
    IMPORTED_LOCATION ${NYXO_TDLIB_DIR}/libtdjson.so)
add_dependencies(nyxo tdjson_prebuilt)
target_link_libraries(nyxo PRIVATE tdjson_prebuilt)

target_link_libraries(nyxo PRIVATE log android)

# Keep debug symbols out of the release APK; the .so is large already.
target_compile_options(nyxo PRIVATE -O2 -fvisibility=hidden -fexceptions -frtti)
