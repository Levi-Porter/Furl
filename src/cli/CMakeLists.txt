add_executable(furl main.cpp ../core/processor.cpp)
furl_checks_processor(furl)
target_link_libraries(furl PRIVATE furl_engine)

# Its own target, because furl_options carries C++ switches that the resource compiler rejects.
add_library(FurlResources OBJECT furl.rc)
target_include_directories(FurlResources PRIVATE ${CMAKE_SOURCE_DIR}/assets ${CMAKE_BINARY_DIR}/generated)
set_property(SOURCE furl.rc PROPERTY OBJECT_DEPENDS "${CMAKE_BINARY_DIR}/generated/version.h;${CMAKE_SOURCE_DIR}/assets/furl.ico")
target_sources(furl PRIVATE $<TARGET_OBJECTS:FurlResources>)
