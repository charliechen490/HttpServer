#pragma once

#include "httpserver/http/header_map.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace httpserver {

enum class CookieSameSite : std::uint8_t {
    kLax,
    kStrict,
    kNone,
};

struct CookieConfig {
    std::string name = "SID";
    std::string path = "/";
    bool httpOnly = true;
    CookieSameSite sameSite = CookieSameSite::kLax;
    // Callers/demos serving TLS should set secure = true.
    bool secure = false;
};

enum class CookieParseStatus : std::uint8_t {
    kAbsent,
    kFound,
    kInvalid,
};

struct CookieParseResult {
    CookieParseStatus status = CookieParseStatus::kAbsent;
    std::string value;
};

// Validates CookieConfig attributes. Fails fast if SameSite=None without Secure,
// or if name/path contain invalid characters.
bool validateCookieConfig(const CookieConfig& config, std::string* errorOut = nullptr);

// Strictly validates a 64-character lowercase hexadecimal session ID.
bool isValidSessionIdFormat(std::string_view id) noexcept;

// RFC 6265 strict Cookie header parser:
// - Iterates ALL "cookie" header lines via HeaderMap::getAll("cookie").
// - Splits on ';' and first '=', trims OWS (' ' / '\t').
// - Requires exact cookie name match (no substring matching).
// - Rejects duplicate cookies with the same name as kInvalid.
// - Rejects values failing 64-char lowercase hex validation as kInvalid.
CookieParseResult parseSessionCookie(const HeaderMap& headers, std::string_view cookieName);

// Formats a Set-Cookie header value with configured attributes and Max-Age.
std::string formatSetCookie(const CookieConfig& config,
                            std::string_view sessionId,
                            std::int64_t maxAgeSeconds);

// Formats a Set-Cookie clearing header (empty value, Max-Age=0) reusing identical attributes.
std::string formatClearCookie(const CookieConfig& config);

} // namespace httpserver
