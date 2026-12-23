add_executable(exe_test exe_test.cpp)
target_link_libraries(exe_test PRIVATE furl_exe)
add_test(NAME exe COMMAND exe_test --quick)
