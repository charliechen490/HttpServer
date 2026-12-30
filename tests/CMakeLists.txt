include(FetchContent)

set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(INSTALL_GMOCK OFF CACHE BOOL "" FORCE)

if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_GOOGLETEST OR FETCHCONTENT_SOURCE_DIR_GOOGLETEST STREQUAL "")
    if(DEFINED ENV{FETCHCONTENT_SOURCE_DIR_GOOGLETEST}
       AND EXISTS "$ENV{FETCHCONTENT_SOURCE_DIR_GOOGLETEST}/CMakeLists.txt")
        set(FETCHCONTENT_SOURCE_DIR_GOOGLETEST
            "$ENV{FETCHCONTENT_SOURCE_DIR_GOOGLETEST}"
            CACHE PATH "Path to pre-cached GoogleTest source tree" FORCE)
    elseif(EXISTS "/opt/third_party/googletest/CMakeLists.txt")
        set(FETCHCONTENT_SOURCE_DIR_GOOGLETEST
            "/opt/third_party/googletest"
            CACHE PATH "Path to pre-cached GoogleTest source tree" FORCE)
    endif()
endif()

FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG v1.15.2
    GIT_SHALLOW TRUE
    SYSTEM
)
FetchContent_MakeAvailable(googletest)

include(GoogleTest)

# Explicit source lists (no file(GLOB) / file(GLOB_RECURSE)).
set(HTTPSERVER_UNIT_TEST_SOURCES
    unit/build_info_test.cpp
)

add_executable(httpserver_unit_tests ${HTTPSERVER_UNIT_TEST_SOURCES})
target_link_libraries(httpserver_unit_tests
    PRIVATE
        httpserver::core
        httpserver_project_warnings
        GTest::gtest_main
)

# Use PRE_TEST discovery so POST_BUILD never runs a TSan binary directly
# outside setarch -R on high-ASLR kernels.
gtest_discover_tests(httpserver_unit_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "unit"
)

set(HTTPSERVER_INTEGRATION_TEST_SOURCES
    integration/smoke_integration_test.cpp
)

add_executable(httpserver_integration_tests ${HTTPSERVER_INTEGRATION_TEST_SOURCES})
target_link_libraries(httpserver_integration_tests
    PRIVATE
        httpserver::core
        httpserver_project_warnings
        GTest::gtest_main
)

if(HTTPSERVER_BUILD_EXAMPLES)
    add_dependencies(httpserver_integration_tests httpserver_demo)
    target_compile_definitions(httpserver_integration_tests
        PRIVATE
            HTTPSERVER_DEMO_BIN="$<TARGET_FILE:httpserver_demo>"
    )
endif()

gtest_discover_tests(httpserver_integration_tests
    DISCOVERY_MODE PRE_TEST
    PROPERTIES LABELS "integration"
)
