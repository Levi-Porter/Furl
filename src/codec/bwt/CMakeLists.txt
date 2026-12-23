# Burrows-Wheeler transform.
set(sources compact_sort.cpp forward.cpp inverse.cpp two_stage.cpp workspace.cpp)
add_library(furl_bwt STATIC ${sources})
target_link_libraries(furl_bwt PUBLIC furl_options furl_core)

# The same code, but it checks its own results and aborts when one is wrong, and its internal limits are so low
# that the paths for rare situations are taken all the time. For tests; much slower.
add_library(furl_bwt_checked STATIC EXCLUDE_FROM_ALL ${sources})
target_link_libraries(furl_bwt_checked PUBLIC furl_options furl_core)
target_compile_definitions(furl_bwt_checked PRIVATE FURL_BWT_CHECKS)
