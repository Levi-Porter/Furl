# Each layer registers its own targets when present, so parts can be built on their own.
foreach(part core codec archive cli app)
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/${part}/CMakeLists.txt)
        add_subdirectory(${part})
    endif()
endforeach()
