add_library(furl_core STATIC agenda.cpp hash.cpp memory.cpp pool.cpp topology.cpp trace.cpp)
target_link_libraries(furl_core PUBLIC furl_options)
