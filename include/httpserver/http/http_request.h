#pragma once

#include "httpserver/http/header_map.h"
#include "httpserver/http/http_types.h"
#include "httpserver/http/url_codec.h"

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httpserver {

class HttpParser;

// Self-owning HTTP request materialized from parser scanning. Zero lifetime
// coupling to the connection's input Buffer.
class HttpRequest {
public:
    HttpRequest() = default;
    HttpRequest(const HttpRequest&) = default;
    HttpRequest& operator=(const HttpRequest&) = default;
    HttpRequest(HttpRequest&& other) noexcept;
    HttpRequest& operator=(HttpRequest&& other) noexcept;

    HttpMethod method() const noexcept { return method_; }
    void setMethod(HttpMethod method) noexcept { method_ = method; }

    HttpVersion version() const noexcept { return version_; }
    void setVersion(HttpVersion version) noexcept { version_ = version; }

    std::string_view rawTarget() const noexcept { return rawTarget_; }
    void setRawTarget(std::string target);

    std::string_view rawPath() const noexcept {
        if (hasCustomPath_) {
            return customPath_;
        }
        if (pathLength_ == 0 || pathLength_ > rawTarget_.size()) {
            return {};
        }
        return std::string_view(rawTarget_.data(), pathLength_);
    }
    void setRawPath(std::string path);

    std::string_view rawQuery() const noexcept {
        if (hasCustomQuery_) {
            return customQuery_;
        }
        if (queryLength_ == 0 || queryOffset_ > rawTarget_.size() ||
            queryLength_ > rawTarget_.size() - queryOffset_) {
            return {};
        }
        return std::string_view(rawTarget_.data() + queryOffset_, queryLength_);
    }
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
    friend class HttpParser;

    void setParsedTarget(std::string target,
                         std::size_t pathLength,
                         std::size_t queryOffset,
                         std::size_t queryLength) noexcept;
    void ensureQueryParsed() const;

    HttpMethod method_ = HttpMethod::kUnknown;
    HttpVersion version_ = HttpVersion::kUnknown;
    std::string rawTarget_;
    std::size_t pathLength_ = 0;
    std::size_t queryOffset_ = 0;
    std::size_t queryLength_ = 0;
    std::string customPath_;
    std::string customQuery_;
    bool hasCustomPath_ = false;
    bool hasCustomQuery_ = false;
    mutable bool queryParsed_ = false;
    mutable QueryParamList queryParams_;
    HeaderMap headers_;
    std::string body_;
    bool keepAlive_ = false;
};

} // namespace httpserver
