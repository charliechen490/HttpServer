cmake_minimum_required(VERSION 3.25)

project(httpserver VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(HTTPSERVER_BUILD_TESTS "Build unit and integration tests" ON)
option(HTTPSERVER_BUILD_EXAMPLES "Build example binaries" ON)
option(HTTPSERVER_WARNINGS_AS_ERRORS "Treat warnings as errors on project targets" OFF)
option(HTTPSERVER_USE_CCACHE "Use ccache as compiler launcher when available" ON)

if(HTTPSERVER_USE_CCACHE AND NOT CMAKE_C_COMPILER_LAUNCHER AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    find_program(HTTPSERVER_CCACHE_PROGRAM ccache)
    if(HTTPSERVER_CCACHE_PROGRAM)
        set(CMAKE_C_COMPILER_LAUNCHER "${HTTPSERVER_CCACHE_PROGRAM}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${HTTPSERVER_CCACHE_PROGRAM}")
    endif()
endif()

# Include sanitizer options before subdirectories so from-source GoogleTest
# automatically inherits the exact sanitizer instrumentation flags.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/Sanitizers.cmake")
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/CompilerOptions.cmake")

find_package(OpenSSL 3.0 REQUIRED)
find_package(Threads REQUIRED)

if(CMAKE_BUILD_TYPE)
    set(HTTPSERVER_EFFECTIVE_BUILD_TYPE "${CMAKE_BUILD_TYPE}")
else()
    set(HTTPSERVER_EFFECTIVE_BUILD_TYPE "Unspecified")
endif()

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_config.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/httpserver/detail/build_config.h"
    @ONLY
)

# Explicit module source list (no file(GLOB) / file(GLOB_RECURSE)).
set(HTTPSERVER_CORE_SOURCES
    src/build_info.cpp
    src/net/buffer.cpp
    src/net/socket_ops.cpp
    src/net/epoll_poller.cpp
    src/net/connection.cpp
    src/net/event_loop.cpp
    src/net/worker_pool.cpp
    src/net/signal_bridge.cpp
    src/net/server.cpp
    src/http/header_map.cpp
    src/http/http_request.cpp
    src/http/http_types.cpp
    src/http/http_response.cpp
    src/http/http_parser.cpp
    src/http/request_context.cpp
    src/http/static_file_handler.cpp
    src/http/url_codec.cpp
    src/router/router.cpp
    src/middleware/middleware_chain.cpp
    src/middleware/cors_middleware.cpp
    src/middleware/access_log_middleware.cpp
    src/log/async_logger.cpp
    src/metrics/metrics.cpp
    src/metrics/metrics_handler.cpp
    src/transport/plain_transport.cpp
    src/transport/tls_context.cpp
    src/transport/tls_transport.cpp
    src/session/cookie.cpp
    src/session/session.cpp
    src/session/memory_session_storage.cpp
    src/session/session_manager.cpp
    src/session/session_middleware.cpp
)

add_library(httpserver_core STATIC ${HTTPSERVER_CORE_SOURCES})
add_library(httpserver::core ALIAS httpserver_core)

target_include_directories(httpserver_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
        "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

target_link_libraries(httpserver_core
    PRIVATE
        httpserver_project_warnings
        OpenSSL::SSL
        OpenSSL::Crypto
        Threads::Threads
)

if(HTTPSERVER_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif()

if(HTTPSERVER_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
