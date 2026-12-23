add_library(furl_engine STATIC
    classify.cpp
    container.cpp
    contents.cpp
    create.cpp
    crypto.cpp
    direct_encoder.cpp
    formats.cpp
    group_decoder.cpp
    group_encoder.cpp
    index.cpp
    io.cpp
    other/library.cpp
    other/open.cpp
    other/pack.cpp
    other/reader.cpp
    other/seven_zip.cpp
    other/seven_zip_writer.cpp
    other/write.cpp
    other/zip.cpp
    pieces.cpp
    read.cpp
    repeats.cpp
    thorough_encoder.cpp)
target_link_libraries(furl_engine PUBLIC furl_options furl_codec bcrypt oleaut32 delayimp)
# only needed for encrypted archives and those that 7-Zip opens, and loading them takes a while
target_link_options(furl_engine INTERFACE LINKER:/DELAYLOAD:bcrypt.dll LINKER:/DELAYLOAD:oleaut32.dll)
