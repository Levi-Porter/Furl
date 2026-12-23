cmake_minimum_required(VERSION 3.30)
project(Furl LANGUAGES CXX RC)

# C++26. CMake does not know MSVC's switch for it yet, so that one is added by hand below.
if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    set(CMAKE_CXX_STANDARD 26)
    set(CMAKE_CXX_STANDARD_REQUIRED ON)
    set(CMAKE_CXX_EXTENSIONS OFF)
endif()
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")  # static CRT: one self-contained exe
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
# The version stands in furl.hpp and nowhere else.
file(STRINGS include/furl/furl.hpp version_line REGEX "kVersion = ")
string(REGEX MATCH "[0-9]+\\.[0-9]+\\.[0-9]+" FURL_VERSION "${version_line}")
string(REPLACE "." "," FURL_VERSION_NUMBERS "${FURL_VERSION}")
configure_file(src/version.h.in ${CMAKE_BINARY_DIR}/generated/version.h @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS include/furl/furl.hpp)
# opens archives of other kinds; programs that lie beside it find it
configure_file(third_party/7-Zip/7z.dll ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}/7z.dll COPYONLY)

option(FURL_MOCK_ENGINE "Link the app against a fake engine (UI development)" OFF)

option(FURL_TRACE "Record what every thread does (developer builds)" OFF)

add_library(furl_options INTERFACE)
target_include_directories(furl_options INTERFACE ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
target_compile_definitions(furl_options INTERFACE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN
    _WIN32_WINNT=0x0A00 WINVER=0x0A00 _CRT_SECURE_NO_WARNINGS)
if(FURL_TRACE)
    target_compile_definitions(furl_options INTERFACE FURL_TRACE)
endif()
if(CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    target_compile_options(furl_options INTERFACE /utf-8 /W4 /wd4324 /arch:AVX2 /permissive- /Zc:__cplusplus /EHsc)
    if(CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
        target_compile_options(furl_options INTERFACE /std:c++latest $<$<CONFIG:Release>:/O2;/Ob3;/GS->)
    endif()
else()
    target_compile_options(furl_options INTERFACE -Wall -Wextra -Wno-missing-field-initializers -ffp-contract=off -march=x86-64-v3 $<$<CONFIG:Release>:-O3>)
endif()

# The programs look at the processor before they do anything else (src/core/processor.cpp), in code for all of them.
function(furl_checks_processor target)
    set_source_files_properties(${CMAKE_SOURCE_DIR}/src/core/processor.cpp TARGET_DIRECTORY ${target} PROPERTIES
        SKIP_PRECOMPILE_HEADERS ON
        COMPILE_OPTIONS "$<$<STREQUAL:${CMAKE_CXX_COMPILER_FRONTEND_VARIANT},GNU>:-march=x86-64>")
endfunction()

add_subdirectory(src)
if(EXISTS ${CMAKE_SOURCE_DIR}/tests/CMakeLists.txt)
    enable_testing()
    add_subdirectory(tests)
endif()
