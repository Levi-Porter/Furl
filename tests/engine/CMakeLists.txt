add_executable(engine_test engine_test.cpp)
target_link_libraries(engine_test PRIVATE furl_engine)
add_test(NAME engine COMMAND engine_test --quick)

add_executable(fuzz_test fuzz_test.cpp)
target_link_libraries(fuzz_test PRIVATE furl_engine)
add_test(NAME fuzz COMMAND fuzz_test --quick)

add_executable(formats_test formats_test.cpp)
target_link_libraries(formats_test PRIVATE furl_engine)
add_test(NAME formats COMMAND formats_test --quick)
add_test(NAME formats_without_7zip COMMAND formats_test --quick --without-7zip)

add_executable(formats_fuzz formats_fuzz.cpp)
target_link_libraries(formats_fuzz PRIVATE furl_engine)
add_test(NAME formats_fuzz COMMAND formats_fuzz --seconds 10)
