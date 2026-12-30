#pragma once

#include "httpserver/http/header_map.h"
#include "httpserver/http/http_types.h"
#include "httpserver/http/url_codec.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace httpserver {

// Self-owning HTTP request materialized from parser scanning. Zero lifetime
// coupling to the connection's input Buffer.
class HttpRequest {
public:
    HttpMethod method() const noexcept { return method_; }
    void setMethod(HttpMethod method) noexcept { method_ = method; }

    HttpVersion version() const noexcept { return version_; }
    void setVersion(HttpVersion version) noexcept { version_ = version; }

    std::string_view rawTarget() const noexcept { return rawTarget_; }
    void setRawTarget(std::string target) { rawTarget_ = std::move(target); }

    std::string_view rawPath() const noexcept { return rawPath_; }
    void setRawPath(std::string path) { rawPath_ = std::move(path); }

    std::string_view rawQuery() const noexcept { return rawQuery_; }
    void setRawQuery(std::string query);

    // Lazily parsed application/x-www-form-urlencoded query parameters.
    // Not synchronized for concurrent reads across multiple threads.
    const QueryParamList& queryParams() const;
    std::optional<std::string_view> queryParam(std::string_view key) const;
    std::vector<std::string_view> queryParamsAll(std::string_view key) const;
    bool hasQueryParam(std::string_view key) const;

    const HeaderMap& headers() const noexcept { return headers_; }
    HeaderMap& headers() noexcept { return headers_; }

    std::string_view body() const noexcept { return body_; }
    std::string& mutableBody() noexcept { return body_; }
    void setBody(std::string body) { body_ = std::move(body); }

    bool keepAlive() const noexcept { return keepAlive_; }
    void setKeepAlive(bool keepAlive) noexcept { keepAlive_ = keepAlive; }

private:
    void ensureQueryParsed() const;

    HttpMethod method_ = HttpMethod::kUnknown;
    HttpVersion version_ = HttpVersion::kUnknown;
    std::string rawTarget_;
    std::string rawPath_;
    std::string rawQuery_;
    mutable bool queryParsed_ = false;
    mutable QueryParamList queryParams_;
    HeaderMap headers_;
    std::string body_;
    bool keepAlive_ = false;
};

} // namespace httpserver
