add_executable(lz_test lz_test.cpp)
target_link_libraries(lz_test PRIVATE furl_codec)
add_test(NAME lz COMMAND lz_test --quick)
