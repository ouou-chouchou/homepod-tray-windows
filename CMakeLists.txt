cmake_minimum_required(VERSION 3.20)
project(HomePodTray VERSION 0.2.2 LANGUAGES C CXX RC)

set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Offline build: use the bundled Mbed TLS (same pinned v3.6.0 commit the
# vendored sender asks FetchContent for) when it is present.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/CMakeLists.txt")
    set(FETCHCONTENT_SOURCE_DIR_MBEDTLS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls" CACHE PATH "" FORCE)
endif()

set(AIRPLAY_BUILD_EXAMPLE OFF CACHE BOOL "" FORCE)
set(AIRPLAY_BUILD_TESTS ON CACHE BOOL "" FORCE)
add_subdirectory(vendor/airplay2-sender-cpp)
if(MSVC)
    target_compile_options(raop_sender PRIVATE /utf-8)
    target_compile_options(airplay_crypto PRIVATE /utf-8)
endif()

add_executable(HomePodTray WIN32
    app/main.cpp
    app/common.cpp
    app/config.cpp
    app/devices.cpp
    app/discovery.cpp
    app/capture.cpp
    app/local_output.cpp
    app/engine.cpp
    app/selftest.cpp
    app/resources.rc
    app/app.manifest)
target_link_libraries(HomePodTray PRIVATE raop_sender ole32 uuid mmdevapi avrt winmm shell32 advapi32 comctl32 iphlpapi ws2_32)
target_compile_definitions(HomePodTray PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
target_compile_options(HomePodTray PRIVATE /utf-8 /W4 /permissive- /wd4324)

enable_testing()
add_executable(homepodtray_tests tests/tests.cpp app/config.cpp app/common.cpp)
target_include_directories(homepodtray_tests PRIVATE app vendor/airplay2-sender-cpp/src)
target_compile_definitions(homepodtray_tests PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
target_compile_options(homepodtray_tests PRIVATE /utf-8 /W4 /wd4324)
add_test(NAME homepodtray_tests COMMAND homepodtray_tests)
