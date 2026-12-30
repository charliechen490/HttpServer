#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace httpserver {

enum class HttpMethod : std::uint8_t {
    kUnknown = 0,
    kGet,
    kHead,
    kPost,
    kPut,
    kDelete,
    kOptions,
    kPatch,
};

enum class HttpVersion : std::uint8_t {
    kUnknown = 0,
    kHttp10,
    kHttp11,
};

enum class HttpStatus : std::uint16_t {
    kContinue = 100,
    kOk = 200,
    kCreated = 201,
    kAccepted = 202,
    kNoContent = 204,
    kMovedPermanently = 301,
    kFound = 302,
    kNotModified = 304,
    kBadRequest = 400,
    kUnauthorized = 401,
    kForbidden = 403,
    kNotFound = 404,
    kMethodNotAllowed = 405,
    kRequestTimeout = 408,
    kPayloadTooLarge = 413,
    kUriTooLong = 414,
    kExpectationFailed = 417,
    kRequestHeaderFieldsTooLarge = 431,
    kInternalServerError = 500,
    kNotImplemented = 501,
    kServiceUnavailable = 503,
    kHttpVersionNotSupported = 505,
};

inline constexpr std::size_t kHttpMethodCount = 7;

HttpMethod parseHttpMethod(std::string_view text) noexcept;
std::string_view httpMethodToString(HttpMethod method) noexcept;
std::optional<std::size_t> httpMethodIndex(HttpMethod method) noexcept;
HttpMethod httpMethodFromIndex(std::size_t index) noexcept;
std::string_view allSupportedMethodsAllowHeader() noexcept;
std::string_view httpVersionToString(HttpVersion version) noexcept;
std::string_view defaultReasonPhrase(HttpStatus status) noexcept;
bool isInformationalStatus(HttpStatus status) noexcept;

} // namespace httpserver
