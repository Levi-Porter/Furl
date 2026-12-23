add_subdirectory(bwt)
add_subdirectory(exe)

add_library(furl_codec STATIC
    deflate/inflate.cpp
    lz/coder.cpp
    lz/far.cpp
    lz/optimal.cpp
    lz/parse.cpp
    quick/decode.cpp quick/encode.cpp quick/lists.cpp
    runs/run_coder.cpp
    samples/guess.cpp
    samples/samples.cpp
    text/lzp.cpp
    text/wide.cpp
    text/words.cpp)
target_link_libraries(furl_codec PUBLIC furl_options furl_core furl_bwt furl_exe)
