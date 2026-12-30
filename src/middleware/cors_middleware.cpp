#include "httpserver/middleware/cors_middleware.h"

#include "http/ascii_utils.h"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace httpserver {
namespace {

void setError(std::string* errorOut, std::string message) {
    if (errorOut != nullptr) {
        *errorOut = std::move(message);
    }
}

bool isOws(char ch) noexcept {
    return ch == ' ' || ch == '\t';
}

std::string_view trimOws(std::string_view sv) noexcept {
    while (!sv.empty() && isOws(sv.front())) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && isOws(sv.back())) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool validateList(const std::vector<std::string>& items,
                  std::string_view listName,
                  bool allowCredentials,
                  std::string* errorOut) {
    for (const std::string& rawItem : items) {
        const std::string_view item = trimOws(rawItem);
        if (item.empty()) {
            setError(errorOut, std::string(listName) + " must not contain empty entries");
            return false;
        }
        if (!HeaderMap::isValidHeaderValue(item)) {
            setError(errorOut, std::string(listName) + " contains invalid header value");
            return false;
        }
        if (allowCredentials && item == "*") {
            setError(errorOut, std::string(listName) +
                                   " must not contain '*' when allowCredentials is true");
            return false;
        }
    }
    return true;
}

std::string joinList(const std::vector<std::string>& items) {
    std::string out;
    for (const std::string& rawItem : items) {
        const std::string_view item = trimOws(rawItem);
        if (item.empty()) {
            continue;
        }
        if (!out.empty()) {
            out.append(", ");
        }
        out.append(item);
    }
    return out;
}

void appendVaryTokens(HttpResponse& resp, std::initializer_list<std::string_view> toAdd) {
    std::vector<std::string> tokens;
    const auto existing = resp.headers().getAll("vary");
    for (std::string_view headerVal : existing) {
        std::size_t pos = 0;
        while (pos <= headerVal.size()) {
            const std::size_t comma = headerVal.find(',', pos);
            const std::string_view rawTok =
                comma == std::string_view::npos ? headerVal.substr(pos)
                                                : headerVal.substr(pos, comma - pos);
            const std::string_view tok = trimOws(rawTok);
            if (!tok.empty()) {
                const bool alreadyPresent = std::any_of(
                    tokens.begin(), tokens.end(), [tok](const std::string& cur) {
                        return detail::equalsAsciiIgnoreCase(cur, tok);
                    });
                if (!alreadyPresent) {
                    tokens.emplace_back(tok);
                }
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
    }

    for (std::string_view name : toAdd) {
        const bool alreadyPresent = std::any_of(
            tokens.begin(), tokens.end(), [name](const std::string& cur) {
                return detail::equalsAsciiIgnoreCase(cur, name);
            });
        if (!alreadyPresent) {
            tokens.emplace_back(name);
        }
    }

    if (tokens.empty()) {
        return;
    }
    std::string combined;
    for (std::size_t i = 0; i < tokens.size(); ++i) {
        if (i > 0) {
            combined.append(", ");
        }
        combined.append(tokens[i]);
    }
    (void)resp.setHeader("Vary", combined);
}

constexpr std::array<std::string_view, 3> kPreflightVaryTokens{{
    "Origin",
    "Access-Control-Request-Method",
    "Access-Control-Request-Headers",
}};

} // namespace

bool CorsMiddleware::validateConfig(const CorsConfig& config, std::string* errorOut) {
    if (!validateList(config.allowedOrigins, "allowedOrigins", config.allowCredentials, errorOut)) {
        return false;
    }
    if (!validateList(config.allowedMethods, "allowedMethods", config.allowCredentials, errorOut)) {
        return false;
    }
    if (!validateList(config.allowedHeaders, "allowedHeaders", config.allowCredentials, errorOut)) {
        return false;
    }
    if (!validateList(config.exposeHeaders, "exposeHeaders", config.allowCredentials, errorOut)) {
        return false;
    }
    return true;
}

std::shared_ptr<CorsMiddleware> CorsMiddleware::create(CorsConfig config, std::string* errorOut) {
    if (!validateConfig(config, errorOut)) {
        return nullptr;
    }
    return std::make_shared<CorsMiddleware>(std::move(config));
}

CorsMiddleware::CorsMiddleware(CorsConfig config) : config_(std::move(config)) {
    for (const std::string& raw : config_.allowedOrigins) {
        const std::string_view trimmed = trimOws(raw);
        if (trimmed == "*") {
            allowAllOrigins_ = true;
        }
        if (!trimmed.empty()) {
            allowedOrigins_.emplace_back(trimmed);
        }
    }
    for (const std::string& raw : config_.allowedMethods) {
        const std::string_view trimmed = trimOws(raw);
        if (trimmed == "*") {
            allowAllMethods_ = true;
        }
        if (!trimmed.empty()) {
            allowedMethods_.emplace_back(trimmed);
        }
    }
    for (const std::string& raw : config_.allowedHeaders) {
        const std::string_view trimmed = trimOws(raw);
        if (trimmed == "*") {
            allowAllHeaders_ = true;
        }
        if (!trimmed.empty()) {
            allowedHeadersLower_.push_back(detail::toAsciiLower(trimmed));
        }
    }
    joinedAllowedMethods_ = joinList(config_.allowedMethods);
    joinedAllowedHeaders_ = joinList(config_.allowedHeaders);
    joinedExposeHeaders_ = joinList(config_.exposeHeaders);
    if (config_.maxAgeSeconds.has_value()) {
        maxAgeStr_ = std::to_string(*config_.maxAgeSeconds);
    }
}

bool CorsMiddleware::validate(std::string* errorOut) const {
    return validateConfig(config_, errorOut);
}

bool CorsMiddleware::isOriginAllowed(std::string_view origin) const noexcept {
    if (origin.empty()) {
        return false;
    }
    if (allowAllOrigins_) {
        return true;
    }
    return std::any_of(allowedOrigins_.begin(),
                       allowedOrigins_.end(),
                       [origin](const std::string& allowed) { return allowed == origin; });
}

bool CorsMiddleware::isMethodAllowed(std::string_view method) const noexcept {
    if (method.empty()) {
        return false;
    }
    if (allowAllMethods_) {
        return true;
    }
    return std::any_of(allowedMethods_.begin(),
                       allowedMethods_.end(),
                       [method](const std::string& allowed) { return allowed == method; });
}

bool CorsMiddleware::areHeadersAllowed(const HeaderMap& headers) const {
    const auto reqHeaderValues = headers.getAll("access-control-request-headers");
    if (reqHeaderValues.empty()) {
        return true;
    }
    if (allowAllHeaders_) {
        return true;
    }
    for (std::string_view headerVal : reqHeaderValues) {
        std::size_t pos = 0;
        while (pos <= headerVal.size()) {
            const std::size_t comma = headerVal.find(',', pos);
            const std::string_view rawTok =
                comma == std::string_view::npos ? headerVal.substr(pos)
                                                : headerVal.substr(pos, comma - pos);
            const std::string_view tok = trimOws(rawTok);
            if (!tok.empty()) {
                const bool ok = std::any_of(
                    allowedHeadersLower_.begin(),
                    allowedHeadersLower_.end(),
                    [tok](const std::string& allowedLower) {
                        return detail::equalsAsciiIgnoreCase(allowedLower, tok);
                    });
                if (!ok) {
                    return false;
                }
            }
            if (comma == std::string_view::npos) {
                break;
            }
            pos = comma + 1;
        }
    }
    return true;
}

void CorsMiddleware::handle(RequestContext& ctx, Next& next) const {
    const HeaderMap& reqHeaders = ctx.request.headers();
    if (!reqHeaders.has("origin")) {
        next();
        return;
    }

    const auto origins = reqHeaders.getAll("origin");
    const bool validSingleOrigin = (origins.size() == 1 && !trimOws(origins[0]).empty());
    const std::string_view origin = validSingleOrigin ? trimOws(origins[0]) : std::string_view{};
    const bool originAllowed = validSingleOrigin && isOriginAllowed(origin);

    const bool isPreflight = (ctx.request.method() == HttpMethod::kOptions &&
                              reqHeaders.has("access-control-request-method"));

    if (isPreflight) {
        const auto acrmValues = reqHeaders.getAll("access-control-request-method");
        const bool validSingleMethod =
            (acrmValues.size() == 1 && !trimOws(acrmValues[0]).empty());
        const std::string_view reqMethod =
            validSingleMethod ? trimOws(acrmValues[0]) : std::string_view{};

        const bool allowed =
            originAllowed && validSingleMethod && isMethodAllowed(reqMethod) &&
            areHeadersAllowed(reqHeaders);

        appendVaryTokens(ctx.response, {kPreflightVaryTokens[0],
                                        kPreflightVaryTokens[1],
                                        kPreflightVaryTokens[2]});
        if (!allowed) {
            ctx.response.setStatus(HttpStatus::kForbidden);
            return;
        }

        ctx.response.setStatus(HttpStatus::kNoContent);
        (void)ctx.response.setHeader("Access-Control-Allow-Origin",
                                     allowAllOrigins_ ? std::string_view("*") : origin);
        if (config_.allowCredentials) {
            (void)ctx.response.setHeader("Access-Control-Allow-Credentials", "true");
        }
        if (!joinedAllowedMethods_.empty()) {
            (void)ctx.response.setHeader("Access-Control-Allow-Methods", joinedAllowedMethods_);
        }
        if (!joinedAllowedHeaders_.empty()) {
            (void)ctx.response.setHeader("Access-Control-Allow-Headers", joinedAllowedHeaders_);
        }
        if (!maxAgeStr_.empty()) {
            (void)ctx.response.setHeader("Access-Control-Max-Age", maxAgeStr_);
        }
        return;
    }

    // Non-preflight CORS request.
    next();

    if (!originAllowed) {
        return;
    }

    (void)ctx.response.setHeader("Access-Control-Allow-Origin",
                                 allowAllOrigins_ ? std::string_view("*") : origin);
    if (config_.allowCredentials) {
        (void)ctx.response.setHeader("Access-Control-Allow-Credentials", "true");
    }
    if (!joinedExposeHeaders_.empty()) {
        (void)ctx.response.setHeader("Access-Control-Expose-Headers", joinedExposeHeaders_);
    }
    appendVaryTokens(ctx.response, {"Origin"});
}

} // namespace httpserver
