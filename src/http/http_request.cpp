#include "httpserver/http/http_request.h"

#include <algorithm>

namespace httpserver {

HttpRequest::HttpRequest(HttpRequest&& other) noexcept
    : method_(other.method_),
      version_(other.version_),
      rawTarget_(std::move(other.rawTarget_)),
      pathLength_(other.pathLength_),
      queryOffset_(other.queryOffset_),
      queryLength_(other.queryLength_),
      customPath_(std::move(other.customPath_)),
      customQuery_(std::move(other.customQuery_)),
      hasCustomPath_(other.hasCustomPath_),
      hasCustomQuery_(other.hasCustomQuery_),
      queryParsed_(other.queryParsed_),
      queryParams_(std::move(other.queryParams_)),
      headers_(std::move(other.headers_)),
      body_(std::move(other.body_)),
      keepAlive_(other.keepAlive_) {
    other.pathLength_ = 0;
    other.queryOffset_ = 0;
    other.queryLength_ = 0;
    other.hasCustomPath_ = false;
    other.hasCustomQuery_ = false;
    other.queryParsed_ = false;
}

HttpRequest& HttpRequest::operator=(HttpRequest&& other) noexcept {
    if (this != &other) {
        method_ = other.method_;
        version_ = other.version_;
        rawTarget_ = std::move(other.rawTarget_);
        pathLength_ = other.pathLength_;
        queryOffset_ = other.queryOffset_;
        queryLength_ = other.queryLength_;
        customPath_ = std::move(other.customPath_);
        customQuery_ = std::move(other.customQuery_);
        hasCustomPath_ = other.hasCustomPath_;
        hasCustomQuery_ = other.hasCustomQuery_;
        queryParsed_ = other.queryParsed_;
        queryParams_ = std::move(other.queryParams_);
        headers_ = std::move(other.headers_);
        body_ = std::move(other.body_);
        keepAlive_ = other.keepAlive_;

        other.pathLength_ = 0;
        other.queryOffset_ = 0;
        other.queryLength_ = 0;
        other.hasCustomPath_ = false;
        other.hasCustomQuery_ = false;
        other.queryParsed_ = false;
    }
    return *this;
}

void HttpRequest::setRawTarget(std::string target) {
    if (!hasCustomPath_ && pathLength_ > 0) {
        const std::string_view currentPath = rawPath();
        customPath_.assign(currentPath.data(), currentPath.size());
        hasCustomPath_ = true;
    }
    if (!hasCustomQuery_ && queryLength_ > 0) {
        const std::string_view currentQuery = rawQuery();
        customQuery_.assign(currentQuery.data(), currentQuery.size());
        hasCustomQuery_ = true;
    }
    rawTarget_ = std::move(target);
    pathLength_ = 0;
    queryOffset_ = 0;
    queryLength_ = 0;
}

void HttpRequest::setRawPath(std::string path) {
    customPath_ = std::move(path);
    hasCustomPath_ = true;
}

void HttpRequest::setRawQuery(std::string query) {
    customQuery_ = std::move(query);
    hasCustomQuery_ = true;
    queryParsed_ = false;
    queryParams_.clear();
}

void HttpRequest::setParsedTarget(std::string target,
                                  std::size_t pathLength,
                                  std::size_t queryOffset,
                                  std::size_t queryLength) noexcept {
    rawTarget_ = std::move(target);
    const std::size_t total = rawTarget_.size();
    pathLength_ = std::min(pathLength, total);
    queryOffset_ = std::min(queryOffset, total);
    queryLength_ = std::min(queryLength, total - queryOffset_);
    hasCustomPath_ = false;
    hasCustomQuery_ = false;
    customPath_.clear();
    customQuery_.clear();
    queryParsed_ = false;
    queryParams_.clear();
}

void HttpRequest::ensureQueryParsed() const {
    if (!queryParsed_) {
        queryParams_ = parseQueryString(rawQuery());
        queryParsed_ = true;
    }
}

const QueryParamList& HttpRequest::queryParams() const {
    ensureQueryParsed();
    return queryParams_;
}

std::optional<std::string_view> HttpRequest::queryParam(std::string_view key) const {
    ensureQueryParsed();
    for (const auto& entry : queryParams_) {
        if (entry.first == key) {
            return std::string_view(entry.second);
        }
    }
    return std::nullopt;
}

std::vector<std::string_view> HttpRequest::queryParamsAll(std::string_view key) const {
    ensureQueryParsed();
    std::vector<std::string_view> values;
    for (const auto& entry : queryParams_) {
        if (entry.first == key) {
            values.emplace_back(entry.second);
        }
    }
    return values;
}

bool HttpRequest::hasQueryParam(std::string_view key) const {
    return queryParam(key).has_value();
}

} // namespace httpserver
