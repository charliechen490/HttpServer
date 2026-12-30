add_library(httpserver_project_warnings INTERFACE)

target_compile_options(httpserver_project_warnings INTERFACE
    -Wall
    -Wextra
    -Wpedantic
    -Wshadow
    -Wconversion
    -Wnon-virtual-dtor
)

if(HTTPSERVER_WARNINGS_AS_ERRORS)
    target_compile_options(httpserver_project_warnings INTERFACE -Werror)
endif()

if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    find_program(HTTPSERVER_LLD ld.lld)
    if(HTTPSERVER_LLD)
        add_link_options(-fuse-ld=lld)
    endif()
endif()
