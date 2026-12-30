#pragma once

#include "httpserver/middleware/middleware.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace httpserver {

struct CorsConfig {
    std::vector<std::string> allowedOrigins;
    std::vector<std::string> allowedMethods{"GET", "HEAD", "POST", "PUT", "DELETE", "PATCH"};
    std::vector<std::string> allowedHeaders;
    std::vector<std::string> exposeHeaders;
    bool allowCredentials = false;
    std::optional<std::uint32_t> maxAgeSeconds;
};

// Fetch-compliant CORS middleware.
// - Rejects wildcard '*' in all allow/expose lists when allowCredentials == true.
// - Dynamically echoes allowed Origin and appends Vary without clobbering existing values.
// - Short-circuits only 3-factor preflight requests (OPTIONS + Origin + ACRM).
class CorsMiddleware final : public Middleware {
public:
    static bool validateConfig(const CorsConfig& config, std::string* errorOut = nullptr);
    static std::shared_ptr<CorsMiddleware> create(CorsConfig config,
                                                  std::string* errorOut = nullptr);

    explicit CorsMiddleware(CorsConfig config);

    bool validate(std::string* errorOut = nullptr) const override;
    void handle(RequestContext& ctx, Next& next) const override;

private:
    bool isOriginAllowed(std::string_view origin) const noexcept;
    bool isMethodAllowed(std::string_view method) const noexcept;
    bool areHeadersAllowed(const HeaderMap& headers) const;

    CorsConfig config_;
    bool allowAllOrigins_ = false;
    bool allowAllMethods_ = false;
    bool allowAllHeaders_ = false;
    std::vector<std::string> allowedOrigins_;
    std::vector<std::string> allowedMethods_;
    std::vector<std::string> allowedHeadersLower_;
    std::string joinedAllowedMethods_;
    std::string joinedAllowedHeaders_;
    std::string joinedExposeHeaders_;
    std::string maxAgeStr_;
};

} // namespace httpserver
