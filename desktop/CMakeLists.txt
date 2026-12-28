cmake_minimum_required(VERSION 3.24)

project(NYXO_STORAGE LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(NYXO_MONOLITH       "Build one nyxo.exe containing every tool" ON)
option(NYXO_BUILD_TESTS    "Build tests"                              ON)
option(NYXO_BUILD_BENCH    "Build benchmarks"                         ON)
option(NYXO_ENABLE_WINSFSP "Enable WinFsp filesystem integration"     OFF)
option(NYXO_ENABLE_TELEGRAM "Enable TDLib Telegram backend"           ON)
option(NYXO_ENABLE_QT      "Enable Qt 6 GUI"                          ON)

set(NYXO_SDK_DIR "E:/NYXO-tools/sdk" CACHE PATH "Windows SDK root")
set(NYXO_DEPS_DIR "E:/NYXO-tools/deps" CACHE PATH "Dependency install root")

function(nyxo_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /utf-8 /permissive-)
    endif()
endfunction()

# ---- vendored SQLite amalgamation (compiled as C) ----
add_library(nyxo_sqlite STATIC ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/sqlite/sqlite3.c)
target_include_directories(nyxo_sqlite PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/../third_party/sqlite)
target_compile_definitions(nyxo_sqlite PRIVATE
    SQLITE_THREADSAFE=1
    SQLITE_DQS=0
    SQLITE_OMIT_DEPRECATED
    SQLITE_OMIT_LOAD_EXTENSION
    SQLITE_DEFAULT_MEMSTATUS=0
    SQLITE_USE_URI=0
    _CRT_SECURE_NO_WARNINGS)
if(MSVC)
    target_compile_options(nyxo_sqlite PRIVATE /W0)
endif()

# ---- core library (no heavy dependencies) ----
#
# The platform-neutral half of NYXO lives in ../shared: the storage engine,
# metadata store, chunker, TDLib client and the platform abstraction. The same
# sources are compiled for Windows here and for Android in ../android, so there
# is one implementation of the storage semantics, not two.
set(NYXO_SHARED_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../shared)

file(GLOB_RECURSE NYXO_SHARED_CORE_SRC CONFIGURE_DEPENDS
    ${NYXO_SHARED_DIR}/src/core/*.cpp
    ${NYXO_SHARED_DIR}/src/metadata/*.cpp
    ${NYXO_SHARED_DIR}/src/storage/*.cpp
    ${NYXO_SHARED_DIR}/src/security/*.cpp
    ${NYXO_SHARED_DIR}/src/vault/*.cpp)

file(GLOB_RECURSE NYXO_CORE_SRC CONFIGURE_DEPENDS
    src/core/*.cpp src/metadata/*.cpp src/cache/*.cpp
    src/storage/*.cpp src/transfer/*.cpp src/security/*.cpp
    src/performance/*.cpp src/app/settings.cpp src/app/account_scope.cpp
    src/app/prerequisites.cpp)

add_library(nyxo_core STATIC
    ${NYXO_SHARED_CORE_SRC}
    ${NYXO_CORE_SRC}
    ${NYXO_SHARED_DIR}/platform/windows/platform_windows.cpp
    ${NYXO_SHARED_DIR}/platform/windows/crypto_windows.cpp
    ${NYXO_SHARED_DIR}/platform/windows/hash_windows.cpp)
nyxo_warnings(nyxo_core)
target_include_directories(nyxo_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${NYXO_SHARED_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/../third_party)
target_link_libraries(nyxo_core PUBLIC nyxo_sqlite bcrypt crypt32 advapi32 version winhttp shell32)
target_compile_definitions(nyxo_core PUBLIC
    NYXO_VIRTUAL_CAPACITY_DEFAULT=1000000000000000ULL)

# ---- telegram backend (optional) ----
if(NYXO_ENABLE_TELEGRAM)
    file(GLOB_RECURSE NYXO_TG_SRC CONFIGURE_DEPENDS src/telegram/*.cpp)
    add_library(nyxo_telegram STATIC
        ${NYXO_SHARED_DIR}/src/telegram/tdlib_client.cpp
        ${NYXO_TG_SRC})
    nyxo_warnings(nyxo_telegram)
    target_include_directories(nyxo_telegram PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${NYXO_SHARED_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../third_party)
    # tdjson is bound at runtime with LoadLibrary, so no import library is needed.
    target_link_libraries(nyxo_telegram PUBLIC nyxo_core)

    set(NYXO_TDLIB_RUNTIME
        ${NYXO_DEPS_DIR}/bin/tdjson.dll
        ${NYXO_DEPS_DIR}/bin/libcrypto-3-x64.dll
        ${NYXO_DEPS_DIR}/bin/libssl-3-x64.dll
        ${NYXO_DEPS_DIR}/bin/libz.dll)
endif()

# ---- filesystem adapter (optional) ----
# Real WinFsp 2.x integration. Only winfsp_fs.cpp is compiled: an earlier
# winfsp_adapter.cpp targeted an API that does not exist and filesystem.cpp did
# not parse, so both were removed rather than excluded.
if(NYXO_ENABLE_WINSFSP)
    set(NYXO_WINFSP_ROOT "E:/NYXO-tools/deps/winfsp" CACHE PATH "WinFsp SDK root")
    add_library(nyxo_fs STATIC src/filesystem/winfsp_fs.cpp)
    target_include_directories(nyxo_fs PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        "${NYXO_WINFSP_ROOT}/inc")
    target_link_libraries(nyxo_fs PUBLIC nyxo_core "${NYXO_WINFSP_ROOT}/winfsp-x64.lib")
    target_compile_definitions(nyxo_fs PRIVATE _WIN32_WINNT=0x0A00)
endif()

# ---- GUI sources (compiled into whichever executable is being built) ----
if(NYXO_ENABLE_QT)
    find_package(Qt6 6.0 REQUIRED COMPONENTS Widgets Gui Core)

    file(GLOB NYXO_GUI_SRC CONFIGURE_DEPENDS src/gui/*.cpp src/gui/*.h)

    # The Qt sources are added to a real target below, and AUTOMOC needs to see
    # those headers, so the properties are set on the owning target.
    set(NYXO_GUI_LINK_LIBS Qt6::Widgets Qt6::Gui Qt6::Core dwmapi shell32 user32)
else()
    set(NYXO_GUI_SRC "")
    set(NYXO_GUI_LINK_LIBS "")
endif()

# ---- shared configuration for a target that contains the tools ----
function(nyxo_configure_tools_target target)
    nyxo_warnings(${target})
    target_include_directories(${target} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(${target} PRIVATE nyxo_core)
    if(NYXO_ENABLE_TELEGRAM)
        target_link_libraries(${target} PRIVATE nyxo_telegram)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${NYXO_TDLIB_RUNTIME} $<TARGET_FILE_DIR:${target}>)
    endif()
    if(NYXO_ENABLE_WINSFSP)
        target_link_libraries(${target} PRIVATE nyxo_fs)
    endif()
endfunction()

if(NYXO_MONOLITH)
    # ---- the single executable: GUI + CLI + login + service + tests + bench ----
    set(NYXO_APP_SRC src/app/main.cpp)
    if(NYXO_ENABLE_TELEGRAM)
        list(APPEND NYXO_APP_SRC tools/nyxo_ctl.cpp tools/nyxo_login.cpp)
    endif()
    list(APPEND NYXO_APP_SRC src/service_main.cpp src/app/mount_on_login.cpp)

    if(NYXO_BUILD_BENCH)
        list(APPEND NYXO_APP_SRC benchmarks/bench_main.cpp)
    endif()

    add_executable(nyxo ${NYXO_APP_SRC})
    target_compile_definitions(nyxo PRIVATE
        NYXO_MONOLITH
        NYXO_CTL_PROG_NAME="nyxo ctl")

    nyxo_configure_tools_target(nyxo)

    if(NYXO_ENABLE_QT)
        target_sources(nyxo PRIVATE ${NYXO_GUI_SRC})
        set_target_properties(nyxo PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON)
        target_include_directories(nyxo PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/gui)
        target_compile_definitions(nyxo PRIVATE NYXO_WITH_QT)
        target_link_libraries(nyxo PRIVATE ${NYXO_GUI_LINK_LIBS})
    endif()

    if(NYXO_BUILD_TESTS)
        enable_testing()
        include(FetchContent)
        FetchContent_Declare(googletest
            URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        FetchContent_MakeAvailable(googletest)
        file(GLOB NYXO_TEST_SRC CONFIGURE_DEPENDS tests/*.cpp)
        # GoogleTest's own main() would clash with the dispatcher, so the test
        # sources call nyxo::app::runTests and gtest_main is not linked.
        target_sources(nyxo PRIVATE ${NYXO_TEST_SRC})
        # psapi: the engine tests measure peak working set to prove that sealing
        # a file does not allocate memory proportional to the segment size.
        target_link_libraries(nyxo PRIVATE GTest::gtest psapi)
        add_test(NAME nyxo_tests COMMAND nyxo test)
    endif()
else()
    # ---- separate executables (previous layout, kept for comparison) ----
    if(NYXO_ENABLE_TELEGRAM)
        add_executable(nyxo_login tools/nyxo_login.cpp)
        nyxo_configure_tools_target(nyxo_login)

        add_executable(nyxo_ctl tools/nyxo_ctl.cpp)
        nyxo_configure_tools_target(nyxo_ctl)
    endif()

    add_executable(nyxo_service src/service_main.cpp)
    nyxo_configure_tools_target(nyxo_service)

    if(NYXO_ENABLE_QT)
        add_executable(nyxo_gui WIN32 ${NYXO_GUI_SRC})
        nyxo_configure_tools_target(nyxo_gui)
        set_target_properties(nyxo_gui PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON)
        target_include_directories(nyxo_gui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/gui)
        target_compile_definitions(nyxo_gui PRIVATE NYXO_WITH_QT)
        target_link_libraries(nyxo_gui PRIVATE ${NYXO_GUI_LINK_LIBS})
    endif()

    if(NYXO_BUILD_TESTS)
        enable_testing()
        include(FetchContent)
        FetchContent_Declare(googletest
            URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
        FetchContent_MakeAvailable(googletest)
        file(GLOB NYXO_TEST_SRC CONFIGURE_DEPENDS tests/*.cpp)
        add_executable(nyxo_tests ${NYXO_TEST_SRC})
        nyxo_warnings(nyxo_tests)
        target_link_libraries(nyxo_tests PRIVATE nyxo_core GTest::gtest GTest::gtest_main)
        add_test(NAME nyxo_tests COMMAND nyxo_tests)
    endif()

    if(NYXO_BUILD_BENCH)
        add_executable(nyxo_bench benchmarks/bench_main.cpp)
        nyxo_configure_tools_target(nyxo_bench)
    endif()
endif()
