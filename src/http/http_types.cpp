#include "httpserver/http/http_types.h"

#include <array>
#include <string>

namespace httpserver {
namespace {

struct MethodMapping {
    HttpMethod method;
    std::string_view name;
};

constexpr std::array<MethodMapping, kHttpMethodCount> kMethodTable{{
    {HttpMethod::kGet, "GET"},
    {HttpMethod::kHead, "HEAD"},
    {HttpMethod::kPost, "POST"},
    {HttpMethod::kPut, "PUT"},
    {HttpMethod::kDelete, "DELETE"},
    {HttpMethod::kOptions, "OPTIONS"},
    {HttpMethod::kPatch, "PATCH"},
}};

} // namespace

HttpMethod parseHttpMethod(std::string_view text) noexcept {
    for (const MethodMapping& entry : kMethodTable) {
        if (entry.name == text) {
            return entry.method;
        }
    }
    return HttpMethod::kUnknown;
}

std::string_view httpMethodToString(HttpMethod method) noexcept {
    for (const MethodMapping& entry : kMethodTable) {
        if (entry.method == method) {
            return entry.name;
        }
    }
    return "UNKNOWN";
}

std::optional<std::size_t> httpMethodIndex(HttpMethod method) noexcept {
    for (std::size_t i = 0; i < kMethodTable.size(); ++i) {
        if (kMethodTable[i].method == method) {
            return i;
        }
    }
    return std::nullopt;
}

HttpMethod httpMethodFromIndex(std::size_t index) noexcept {
    if (index >= kMethodTable.size()) {
        return HttpMethod::kUnknown;
    }
    return kMethodTable[index].method;
}

std::string_view allSupportedMethodsAllowHeader() noexcept {
    static const std::string kAllowHeader = []() {
        std::string out;
        for (std::size_t i = 0; i < kMethodTable.size(); ++i) {
            if (i > 0) {
                out.append(", ");
            }
            out.append(kMethodTable[i].name);
        }
        return out;
    }();
    return kAllowHeader;
}

std::string_view httpVersionToString(HttpVersion version) noexcept {
    switch (version) {
        case HttpVersion::kHttp10:
            return "HTTP/1.0";
        case HttpVersion::kHttp11:
            return "HTTP/1.1";
        case HttpVersion::kUnknown:
            return "HTTP/1.1";
    }
    return "HTTP/1.1";
}

std::string_view defaultReasonPhrase(HttpStatus status) noexcept {
    switch (status) {
        case HttpStatus::kContinue:
            return "Continue";
        case HttpStatus::kOk:
            return "OK";
        case HttpStatus::kCreated:
            return "Created";
        case HttpStatus::kAccepted:
            return "Accepted";
        case HttpStatus::kNoContent:
            return "No Content";
        case HttpStatus::kMovedPermanently:
            return "Moved Permanently";
        case HttpStatus::kFound:
            return "Found";
        case HttpStatus::kNotModified:
            return "Not Modified";
        case HttpStatus::kBadRequest:
            return "Bad Request";
        case HttpStatus::kUnauthorized:
            return "Unauthorized";
        case HttpStatus::kForbidden:
            return "Forbidden";
        case HttpStatus::kNotFound:
            return "Not Found";
        case HttpStatus::kMethodNotAllowed:
            return "Method Not Allowed";
        case HttpStatus::kRequestTimeout:
            return "Request Timeout";
        case HttpStatus::kPayloadTooLarge:
            return "Payload Too Large";
        case HttpStatus::kUriTooLong:
            return "URI Too Long";
        case HttpStatus::kExpectationFailed:
            return "Expectation Failed";
        case HttpStatus::kRequestHeaderFieldsTooLarge:
            return "Request Header Fields Too Large";
        case HttpStatus::kInternalServerError:
            return "Internal Server Error";
        case HttpStatus::kNotImplemented:
            return "Not Implemented";
        case HttpStatus::kServiceUnavailable:
            return "Service Unavailable";
        case HttpStatus::kHttpVersionNotSupported:
            return "HTTP Version Not Supported";
    }
    return "Internal Server Error";
}

bool isInformationalStatus(HttpStatus status) noexcept {
    const auto code = static_cast<std::uint16_t>(status);
    return code >= 100 && code < 200;
}

} // namespace httpserver
