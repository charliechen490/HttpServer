#pragma once

#include "httpserver/http/header_map.h"
#include "httpserver/http/http_types.h"

#include <string>
#include <string_view>

namespace httpserver {

class Buffer;

class HttpResponse {
public:
    HttpVersion version() const noexcept { return version_; }
    void setVersion(HttpVersion version) noexcept { version_ = version; }

    HttpStatus status() const noexcept { return status_; }
    void setStatus(HttpStatus status) noexcept { status_ = status; }

    const HeaderMap& headers() const noexcept { return headers_; }
    [[nodiscard]] bool setHeader(std::string_view name, std::string_view value);
    [[nodiscard]] bool addHeader(std::string_view name, std::string_view value);

    std::string_view body() const noexcept { return body_; }
    void setBody(std::string body) { body_ = std::move(body); }

    // One-way downgrade to close the connection after this response is sent.
    bool closeConnection() const noexcept { return closeConnection_; }
    void setCloseConnection(bool close) noexcept {
        if (close) {
            closeConnection_ = true;
        }
    }

    // Serializes status line, headers, and body applying four-tier
    // Content-Length precedence and framework-managed Connection/TE rules.
    void serializeTo(Buffer& out, HttpMethod requestMethod, bool keepAlive) const;

private:
    HttpVersion version_ = HttpVersion::kHttp11;
    HttpStatus status_ = HttpStatus::kOk;
    HeaderMap headers_;
    std::string body_;
    bool closeConnection_ = false;
};

} // namespace httpserver
