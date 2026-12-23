# bwt_test checks the library as it ships, bwt_test_checked a build that verifies itself on the way.
foreach(kind "" _checked)
    add_executable(bwt_test${kind} bwt_test.cpp suffix_array.cpp)
    target_link_libraries(bwt_test${kind} PRIVATE furl_bwt${kind})
    add_test(NAME bwt${kind} COMMAND bwt_test${kind} --quick)
endforeach()
