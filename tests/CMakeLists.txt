include(FetchContent)

set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(INSTALL_GMOCK OFF CACHE BOOL "" FORCE)

if(NOT DEFINED FETCHCONTENT_SOURCE_DIR_GOOGLETEST OR FETCHCONTENT_SOURCE_DIR_GOOGLETEST STREQUAL "")
    if(DEFINED ENV{FETCHCONTENT_SOURCE_DIR_GOOGLETEST}
       AND EXISTS "$ENV{FETCHCONTENT_SOURCE_DIR_GOOGLETEST}/CMakeLists.txt")
        set(FETCHCONTENT_SOURCE_DIR_GOOGLETEST
            "$ENV{FETCHCONTENT_SOURCE_DIR_GOOGLETEST}"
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
    unit/buffer_test.cpp
    unit/http_message_test.cpp
    unit/http_compliance_test.cpp
    unit/router_test.cpp
    unit/static_file_handler_test.cpp
    unit/middleware_cors_test.cpp
    unit/async_logger_test.cpp
    unit/access_log_and_metrics_test.cpp
    unit/plain_transport_test.cpp
    unit/tls_transport_test.cpp
    unit/connection_test.cpp
    unit/event_loop_wakeup_test.cpp
    unit/socket_ops_test.cpp
    unit/worker_pool_test.cpp
    unit/signal_bridge_test.cpp
    unit/session_and_cookie_test.cpp
)

add_executable(httpserver_unit_tests ${HTTPSERVER_UNIT_TEST_SOURCES})
target_include_directories(httpserver_unit_tests
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
)
target_link_libraries(httpserver_unit_tests
    PRIVATE
        httpserver::core
        httpserver_project_warnings
        OpenSSL::SSL
        OpenSSL::Crypto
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
    integration/single_loop_http_test.cpp
    integration/multi_loop_reactor_test.cpp
    integration/https_tls_test.cpp
    integration/http11_compliance_test.cpp
    integration/router_middleware_cors_test.cpp
    integration/observability_integration_test.cpp
    integration/worker_pool_integration_test.cpp
    integration/static_file_integration_test.cpp
    integration/graceful_shutdown_test.cpp
    integration/session_integration_test.cpp
    integration/demo_server_e2e_test.cpp
)

add_executable(httpserver_integration_tests ${HTTPSERVER_INTEGRATION_TEST_SOURCES})
target_include_directories(httpserver_integration_tests
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_SOURCE_DIR}/src"
)
target_link_libraries(httpserver_integration_tests
    PRIVATE
        httpserver::core
        httpserver_project_warnings
        OpenSSL::SSL
        OpenSSL::Crypto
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
