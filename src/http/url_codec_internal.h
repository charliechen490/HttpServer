#pragma once

#include <optional>
#include <string>
#include <string_view>

namespace httpserver::detail {

// Decodes one filesystem path segment, rejecting separators even when escaped.
std::optional<std::string> decodePathSegment(std::string_view encoded);

} // namespace httpserver::detail
