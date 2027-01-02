#include "httpserver/session/cookie.h"

#include "http/ascii_utils.h"

#include <string>
#include <string_view>

namespace httpserver {
namespace {

const char* sameSiteToString(CookieSameSite sameSite) noexcept {
    switch (sameSite) {
        case CookieSameSite::kLax:
            return "Lax";
        case CookieSameSite::kStrict:
            return "Strict";
        case CookieSameSite::kNone:
            return "None";
    }
    return "Lax";
}

bool isValidCookiePath(std::string_view path) noexcept {
    if (path.empty() || path.front() != '/') {
        return false;
    }
    for (const char ch : path) {
        const unsigned char u = detail::toUnsigned(ch);
        if (u < 0x20 || u == 0x7F || ch == ';') {
            return false;
        }
    }
    return true;
}

std::string formatCookieHeader(const CookieConfig& config,
                               std::string_view value,
                               std::int64_t maxAgeSeconds) {
    const std::int64_t clampedMaxAge = maxAgeSeconds > 0 ? maxAgeSeconds : 0;
    std::string out;
    out.reserve(config.name.size() + 1 + value.size() + config.path.size() + 64);
    out.append(config.name);
    out.push_back('=');
    out.append(value);
    out.append("; Path=");
    out.append(config.path);
    out.append("; Max-Age=");
    out.append(std::to_string(clampedMaxAge));
    out.append("; SameSite=");
    out.append(sameSiteToString(config.sameSite));
    if (config.secure) {
        out.append("; Secure");
    }
    if (config.httpOnly) {
        out.append("; HttpOnly");
    }
    return out;
}

} // namespace

bool validateCookieConfig(const CookieConfig& config, std::string* errorOut) {
    if (!detail::isToken(config.name)) {
        if (errorOut != nullptr) {
            *errorOut = "cookie name must be a valid non-empty HTTP token";
        }
        return false;
    }
    if (!isValidCookiePath(config.path)) {
        if (errorOut != nullptr) {
            *errorOut = "cookie path must start with '/' and contain no ';' or control chars";
        }
        return false;
    }
    if (config.sameSite == CookieSameSite::kNone && !config.secure) {
        if (errorOut != nullptr) {
            *errorOut = "cookie SameSite=None requires Secure=true";
        }
        return false;
    }
    return true;
}

bool isValidSessionIdFormat(std::string_view id) noexcept {
    if (id.size() != 64) {
        return false;
    }
    for (const char ch : id) {
        const bool isDigit = ch >= '0' && ch <= '9';
        const bool isLowerHex = ch >= 'a' && ch <= 'f';
        if (!isDigit && !isLowerHex) {
            return false;
        }
    }
    return true;
}

CookieParseResult parseSessionCookie(const HeaderMap& headers, std::string_view cookieName) {
    CookieParseResult result;
    if (cookieName.empty() || !headers.has("cookie")) {
        return result;
    }

    bool matched = false;
    std::string_view matchedValue;

    for (const auto& entry : headers.entries()) {
        if (entry.first != "cookie") {
            continue;
        }
        const std::string_view line(entry.second);
        std::size_t start = 0;
        while (start <= line.size()) {
            const std::size_t semi = line.find(';', start);
            const std::string_view pair = detail::trimOws(
                semi == std::string_view::npos ? line.substr(start)
                                               : line.substr(start, semi - start));
            if (!pair.empty()) {
                const std::size_t eq = pair.find('=');
                if (eq != std::string_view::npos) {
                    const std::string_view name = detail::trimOws(pair.substr(0, eq));
                    if (name == cookieName) {
                        if (matched) {
                            result.status = CookieParseStatus::kInvalid;
                            result.value.clear();
                            return result;
                        }
                        matched = true;
                        matchedValue = detail::trimOws(pair.substr(eq + 1));
                    }
                }
            }
            if (semi == std::string_view::npos) {
                break;
            }
            start = semi + 1;
        }
    }

    if (!matched) {
        result.status = CookieParseStatus::kAbsent;
        return result;
    }

    if (!isValidSessionIdFormat(matchedValue)) {
        result.status = CookieParseStatus::kInvalid;
        return result;
    }

    result.status = CookieParseStatus::kFound;
    result.value.assign(matchedValue.data(), matchedValue.size());
    return result;
}

std::string formatSetCookie(const CookieConfig& config,
                            std::string_view sessionId,
                            std::int64_t maxAgeSeconds) {
    return formatCookieHeader(config, sessionId, maxAgeSeconds);
}

std::string formatClearCookie(const CookieConfig& config) {
    return formatCookieHeader(config, "", 0);
}

} // namespace httpserver
