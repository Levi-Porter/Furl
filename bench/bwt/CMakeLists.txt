# Stand-alone project for working on the BWT alone: library, benchmark and tests.
#   cmake -S bench/bwt -B build/bwt -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=clang++ ^
#         -DCMAKE_CXX_COMPILER_TARGET=x86_64-pc-windows-msvc -DCMAKE_LINKER_TYPE=MSVC
cmake_minimum_required(VERSION 3.30)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(FurlBwt LANGUAGES CXX)
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        set(CMAKE_CXX_STANDARD 26)
        set(CMAKE_CXX_STANDARD_REQUIRED ON)
        set(CMAKE_CXX_EXTENSIONS OFF)
    endif()
    set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
    cmake_path(SET FURL_ROOT NORMALIZE ${CMAKE_CURRENT_SOURCE_DIR}/../..)

    # Same flags as the root project.
    add_library(furl_options INTERFACE)
    target_include_directories(furl_options INTERFACE ${FURL_ROOT}/include ${FURL_ROOT}/src)
    target_compile_definitions(furl_options INTERFACE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
        _WIN32_WINNT=0x0A00 WINVER=0x0A00 _CRT_SECURE_NO_WARNINGS)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(furl_options INTERFACE /utf-8 /W4 /arch:AVX2 /permissive- /Zc:__cplusplus /EHsc
            /std:c++latest $<$<CONFIG:Release>:/O2;/Ob3;/GS->)
    else()
        target_compile_options(furl_options INTERFACE -Wall -Wextra -march=x86-64-v3 $<$<CONFIG:Release>:-O3>)
    endif()

    add_library(furl_core STATIC ${FURL_ROOT}/src/core/memory.cpp)
    target_link_libraries(furl_core PUBLIC furl_options)

    enable_testing()
    add_subdirectory(${FURL_ROOT}/src/codec/bwt codec_bwt)
    add_subdirectory(${FURL_ROOT}/tests/bwt tests_bwt)
endif()

add_executable(bwt_bench bwt_bench.cpp)
target_link_libraries(bwt_bench PRIVATE furl_bwt)
