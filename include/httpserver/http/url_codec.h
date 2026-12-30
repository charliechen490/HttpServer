#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httpserver {

using QueryParam = std::pair<std::string, std::string>;
using QueryParamList = std::vector<QueryParam>;

// Decodes a single application/x-www-form-urlencoded query component:
// converts '+' to ' ' and decodes valid %XX hex sequences, leaving malformed
// or truncated '%' sequences verbatim. Kept strictly separate from path decoding.
std::string decodeQueryComponent(std::string_view encoded);

// Parses a raw query string (without leading '?') into ordered key/value pairs,
// skipping empty segments and preserving repeated keys.
QueryParamList parseQueryString(std::string_view rawQuery);

// Pure RFC 3986 percent-decoding for URL paths: preserves '+' verbatim and
// rejects raw NUL, truncated/non-hex %XX sequences, and %00.
std::optional<std::string> decodePathPercent(std::string_view encoded);

} // namespace httpserver
