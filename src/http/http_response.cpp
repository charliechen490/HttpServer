#include "httpserver/http/http_response.h"

#include "httpserver/net/buffer.h"

#include <string>

namespace httpserver {

bool HttpResponse::setHeader(std::string_view name, std::string_view value) {
    return headers_.set(name, value);
}

bool HttpResponse::addHeader(std::string_view name, std::string_view value) {
    return headers_.add(name, value);
}

void HttpResponse::serializeTo(Buffer& out, HttpMethod requestMethod, bool keepAlive) const {
    const HttpVersion effectiveVersion =
        version_ == HttpVersion::kUnknown ? HttpVersion::kHttp11 : version_;
    const bool isInformational = isInformationalStatus(status_);
    const bool forbidBodyAndLength =
        isInformational || status_ == HttpStatus::kNoContent;
    const bool isNotModified = (status_ == HttpStatus::kNotModified);
    const bool isHead = (requestMethod == HttpMethod::kHead);
    const bool suppressBody = forbidBodyAndLength || isNotModified || isHead;

    const std::string statusCode = std::to_string(static_cast<std::uint16_t>(status_));
    out.append(httpVersionToString(effectiveVersion));
    out.append(" ");
    out.append(statusCode);
    out.append(" ");
    out.append(defaultReasonPhrase(status_));
    out.append("\r\n");

    bool hasExplicitContentLength = false;
    for (const auto& entry : headers_.entries()) {
        if (entry.first == "transfer-encoding" || entry.first == "connection") {
            continue;
        }
        if (entry.first == "content-length") {
            if (forbidBodyAndLength) {
                continue;
            }
            if ((isNotModified || isHead) && !hasExplicitContentLength) {
                hasExplicitContentLength = true;
            } else {
                // Non-HEAD normal responses always overwrite Content-Length with body_.size(),
                // and HEAD/304 emit at most one explicit Content-Length header.
                continue;
            }
        }
        out.append(entry.first);
        out.append(": ");
        out.append(entry.second);
        out.append("\r\n");
    }

    if (!isInformational) {
        const bool finalKeepAlive = keepAlive && !closeConnection_;
        out.append(finalKeepAlive ? "connection: keep-alive\r\n" : "connection: close\r\n");
    }

    if (!forbidBodyAndLength && !isNotModified && !(isHead && hasExplicitContentLength)) {
        const std::string contentLength = std::to_string(body_.size());
        out.append("content-length: ");
        out.append(contentLength);
        out.append("\r\n");
    }

    out.append("\r\n");
    if (!suppressBody && !body_.empty()) {
        out.append(body_.data(), body_.size());
    }
}

} // namespace httpserver
