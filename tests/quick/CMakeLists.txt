add_executable(quick_test quick_test.cpp)
target_link_libraries(quick_test PRIVATE furl_codec)
add_test(NAME quick COMMAND quick_test --quick)
