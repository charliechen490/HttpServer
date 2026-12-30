#include "httpserver/middleware/cors_middleware.h"

#include "http/ascii_utils.h"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace httpserver {
namespace {

using detail::forEachCommaToken;
using detail::trimOws;

void setError(std::string* errorOut, std::string message) {
    if (errorOut != nullptr) {
        *errorOut = std::move(message);
    }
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
        if (item.find(',') != std::string_view::npos) {
            setError(errorOut, std::string(listName) + " entries must not contain ','");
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

void pushUniqueIgnoreCase(std::vector<std::string>& tokens, std::string_view tok) {
    if (tok.empty()) {
        return;
    }
    const bool alreadyPresent =
        std::any_of(tokens.begin(), tokens.end(), [tok](const std::string& cur) {
            return detail::equalsAsciiIgnoreCase(cur, tok);
        });
    if (!alreadyPresent) {
        tokens.emplace_back(tok);
    }
}

void ingestList(const std::vector<std::string>& raw,
                std::vector<std::string>& out,
                bool& outWildcard,
                bool lowerCase = false) {
    for (const std::string& entry : raw) {
        const std::string_view trimmed = trimOws(entry);
        if (trimmed == "*") {
            outWildcard = true;
        }
        if (!trimmed.empty()) {
            out.push_back(lowerCase ? detail::toAsciiLower(trimmed) : std::string(trimmed));
        }
    }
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
    forEachCommaToken(existing, [&tokens](std::string_view tok) {
        pushUniqueIgnoreCase(tokens, tok);
    });
    for (std::string_view name : toAdd) {
        pushUniqueIgnoreCase(tokens, name);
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
    ingestList(config_.allowedOrigins, allowedOrigins_, allowAllOrigins_, false);
    ingestList(config_.allowedMethods, allowedMethods_, allowAllMethods_, false);
    ingestList(config_.allowedHeaders, allowedHeadersLower_, allowAllHeaders_, true);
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
    if (reqHeaderValues.empty() || allowAllHeaders_) {
        return true;
    }
    bool allAllowed = true;
    forEachCommaToken(reqHeaderValues, [this, &allAllowed](std::string_view tok) {
        if (!allAllowed || tok.empty()) {
            return;
        }
        const bool ok = std::any_of(
            allowedHeadersLower_.begin(),
            allowedHeadersLower_.end(),
            [tok](const std::string& allowedLower) {
                return detail::equalsAsciiIgnoreCase(allowedLower, tok);
            });
        if (!ok) {
            allAllowed = false;
        }
    });
    return allAllowed;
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

    appendVaryTokens(ctx.response, {"Origin"});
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
}

} // namespace httpserver
