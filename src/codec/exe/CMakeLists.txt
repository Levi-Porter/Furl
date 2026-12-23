# Filter for executable code. Needs only furl_options from the root project.
add_library(furl_exe STATIC codec.cpp coder.cpp detect.cpp start.cpp x86_code.cpp)
target_link_libraries(furl_exe PUBLIC furl_options)
