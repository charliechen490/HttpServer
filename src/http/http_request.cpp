#include "httpserver/http/http_request.h"

namespace httpserver {

void HttpRequest::setRawQuery(std::string query) {
    rawQuery_ = std::move(query);
    queryParsed_ = false;
    queryParams_.clear();
}

void HttpRequest::ensureQueryParsed() const {
    if (!queryParsed_) {
        queryParams_ = parseQueryString(rawQuery_);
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
