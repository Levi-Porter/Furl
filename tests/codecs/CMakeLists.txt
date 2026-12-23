add_executable(codec_test codec_test.cpp)
target_link_libraries(codec_test PRIVATE furl_codec)
add_test(NAME codecs COMMAND codec_test --quick)
