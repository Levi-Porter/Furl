# The graphical app. With FURL_MOCK_ENGINE it links a fake engine, otherwise the real one, once that exists.
if(NOT FURL_MOCK_ENGINE AND NOT TARGET furl_engine)
    message(STATUS "FurlApp skipped: no furl_engine target (configure with FURL_MOCK_ENGINE=ON to build it alone)")
    return()
endif()
option(FURL_DEV_TOOLS "Build --shot, --selftest and --write-icons into the app" ${FURL_MOCK_ENGINE})

file(GLOB_RECURSE app_sources CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp ${CMAKE_CURRENT_SOURCE_DIR}/*.hpp)
list(FILTER app_sources EXCLUDE REGEX "/(mock_engine\\.cpp|pch\\.hpp)$")
if(NOT FURL_DEV_TOOLS)
    list(FILTER app_sources EXCLUDE REGEX "/dev/")
endif()

# Apart from the rest, so that tests/update can use it.
add_library(furl_update STATIC base/json.cpp update/installer.cpp update/release.cpp update/trust.cpp update/updates.cpp
    update/web.cpp)
target_link_libraries(furl_update PUBLIC furl_options winhttp crypt32 bcrypt shell32 ole32 advapi32 delayimp)
# only needed when somebody looks for updates
target_link_options(furl_update INTERFACE LINKER:/DELAYLOAD:winhttp.dll LINKER:/DELAYLOAD:crypt32.dll
    LINKER:/DELAYLOAD:bcrypt.dll)
list(FILTER app_sources EXCLUDE REGEX "/(base/json|update/[a-z]+)\\.cpp$")

add_executable(FurlApp WIN32 ${app_sources} ../core/processor.cpp res/app.manifest)  # CMake hands the manifest to the linker
furl_checks_processor(FurlApp)
target_precompile_headers(FurlApp PRIVATE pch.hpp)
target_compile_definitions(FurlApp PRIVATE $<$<BOOL:${FURL_DEV_TOOLS}>:FURL_DEV_TOOLS=1>)
target_link_libraries(FurlApp PRIVATE furl_update furl_options
    d3d11 dxgi dxguid d2d1 dwrite dcomp dwmapi windowscodecs uiautomationcore
    comctl32 imm32 shlwapi shell32 ole32 oleaut32 uuid advapi32 user32 gdi32)

if(FURL_MOCK_ENGINE)
    target_sources(FurlApp PRIVATE mock_engine.cpp ../archive/formats.cpp)
    target_compile_definitions(FurlApp PRIVATE FURL_MOCK_ENGINE=1)
else()
    target_link_libraries(FurlApp PRIVATE furl_engine)
endif()

# Its own target, because furl_options carries C++ switches that the resource compiler rejects.
add_library(FurlAppResources OBJECT res/app.rc)
target_include_directories(FurlAppResources PRIVATE res ${CMAKE_SOURCE_DIR}/assets ${CMAKE_BINARY_DIR}/generated)
set_property(SOURCE res/app.rc PROPERTY OBJECT_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/res/resource.h;${CMAKE_BINARY_DIR}/generated/version.h;${CMAKE_SOURCE_DIR}/assets/furl.ico;${CMAKE_SOURCE_DIR}/assets/furl-file.ico")
target_sources(FurlApp PRIVATE $<TARGET_OBJECTS:FurlAppResources>)
