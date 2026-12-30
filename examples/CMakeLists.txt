find_package(nlohmann_json 3.11 QUIET)

if(NOT nlohmann_json_FOUND)
    include(FetchContent)
    set(JSON_BuildTests OFF CACHE BOOL "" FORCE)
    set(JSON_Install OFF CACHE BOOL "" FORCE)
    FetchContent_Declare(
        nlohmann_json
        GIT_REPOSITORY https://github.com/nlohmann/json.git
        GIT_TAG v3.11.3
        GIT_SHALLOW TRUE
        SYSTEM
    )
    FetchContent_MakeAvailable(nlohmann_json)
endif()

# Explicit source list (no file(GLOB) / file(GLOB_RECURSE)).
set(HTTPSERVER_DEMO_SOURCES
    demo_server/main.cpp
)

add_executable(httpserver_demo ${HTTPSERVER_DEMO_SOURCES})

target_link_libraries(httpserver_demo
    PRIVATE
        httpserver::core
        httpserver_project_warnings
        nlohmann_json::nlohmann_json
)
