#pragma once

#include <string>
#include <string_view>

namespace httpserver {

struct BuildInfo {
    std::string_view projectName;
    std::string_view projectVersion;
    std::string_view buildType;
    std::string_view compilerId;
    std::string_view compilerVersion;
    std::string_view sanitizers;
};

BuildInfo buildInfo() noexcept;
std::string formatBuildInfo();

namespace detail {

std::string_view opensslVersionText() noexcept;

} // namespace detail

} // namespace httpserver
