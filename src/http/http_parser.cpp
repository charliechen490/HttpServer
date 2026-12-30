#include "httpserver/http/http_parser.h"

#include "httpserver/net/buffer.h"

#include <algorithm>
#include <charconv>
#include <string>
#include <string_view>

namespace httpserver {
namespace {

constexpr std::size_t kMaxInitialBodyReserve = 65536;

bool isOws(char ch) noexcept {
    return ch == ' ' || ch == '\t';
}

std::string_view trimOws(std::string_view sv) noexcept {
    while (!sv.empty() && isOws(sv.front())) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && isOws(sv.back())) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::string toAsciiLower(std::string_view sv) {
    std::string out;
    out.resize(sv.size());
    for (std::size_t i = 0; i < sv.size(); ++i) {
        const unsigned char u = static_cast<unsigned char>(sv[i]);
        if (u >= 'A' && u <= 'Z') {
            out[i] = static_cast<char>(u + ('a' - 'A'));
        } else {
            out[i] = sv[i];
        }
    }
    return out;
}

bool equalsAsciiIgnoreCase(std::string_view a, std::string_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        const unsigned char ua = static_cast<unsigned char>(a[i]);
        const unsigned char ub = static_cast<unsigned char>(b[i]);
        const unsigned char la = (ua >= 'A' && ua <= 'Z') ? static_cast<unsigned char>(ua + ('a' - 'A')) : ua;
        const unsigned char lb = (ub >= 'A' && ub <= 'Z') ? static_cast<unsigned char>(ub + ('a' - 'A')) : ub;
        if (la != lb) {
            return false;
        }
    }
    return true;
}

bool isValidOriginFormTarget(std::string_view target) noexcept {
    if (target.empty() || target.front() != '/') {
        return false;
    }
    for (const char ch : target) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u <= 0x20 || u == 0x7F || ch == '#') {
            return false;
        }
    }
    return true;
}

bool isHttpVersionLike(std::string_view text) noexcept {
    return text.size() == 8 && text.substr(0, 5) == "HTTP/" &&
           text[5] >= '0' && text[5] <= '9' && text[6] == '.' &&
           text[7] >= '0' && text[7] <= '9';
}

bool parseNonNegativeSize(std::string_view text, std::size_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
    }
    std::size_t value = 0;
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value, 10);
    if (ec != std::errc{} || ptr != end) {
        return false;
    }
    out = value;
    return true;
}

} // namespace

HttpParser::HttpParser(HttpParserLimits limits) : limits_(limits) {}

ParseOutcome HttpParser::parse(Buffer& input) {
    for (;;) {
        switch (state_.phase) {
            case Phase::kRequestLine: {
                const ParseOutcome outcome = parseRequestLine(input);
                if (outcome.status != ParseStatus::kComplete) {
                    return outcome;
                }
                break;
            }
            case Phase::kHeaders: {
                const ParseOutcome outcome = parseHeaders(input);
                if (outcome.status != ParseStatus::kComplete) {
                    return outcome;
                }
                break;
            }
            case Phase::kBodyContentLength:
                return parseBodyContentLength(input);
            case Phase::kComplete:
                return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
            case Phase::kError:
                return ParseOutcome{ParseStatus::kError, state_.errorStatus};
        }
    }
}

HttpRequest HttpParser::takeRequest() noexcept {
    HttpRequest req = std::move(request_);
    request_ = HttpRequest{};
    return req;
}

ParseOutcome HttpParser::parseRequestLine(Buffer& input) {
    const std::string_view view = input.readableView();
    const std::size_t lfPos = view.find('\n');
    if (lfPos == std::string_view::npos) {
        if (view.size() > limits_.maxRequestLineBytes) {
            return fail(HttpStatus::kUriTooLong);
        }
        return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
    }

    if (lfPos == 0 || view[lfPos - 1] != '\r') {
        return fail(HttpStatus::kBadRequest);
    }

    const std::size_t lineWithCrlf = lfPos + 1;
    const std::string_view line = view.substr(0, lfPos - 1);
    if (line.empty()) {
        // Reject leading empty lines (0 CRLF tolerance).
        return fail(HttpStatus::kBadRequest);
    }
    if (lineWithCrlf > limits_.maxRequestLineBytes) {
        return fail(HttpStatus::kUriTooLong);
    }
    if (lineWithCrlf > limits_.maxHeaderBytes) {
        return fail(HttpStatus::kRequestHeaderFieldsTooLarge);
    }

    const std::size_t sp1 = line.find(' ');
    if (sp1 == std::string_view::npos) {
        return fail(HttpStatus::kBadRequest);
    }
    const std::size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) {
        return fail(HttpStatus::kBadRequest);
    }
    if (line.find(' ', sp2 + 1) != std::string_view::npos) {
        return fail(HttpStatus::kBadRequest);
    }

    const std::string_view methodStr = line.substr(0, sp1);
    const std::string_view targetStr = line.substr(sp1 + 1, sp2 - sp1 - 1);
    const std::string_view versionStr = line.substr(sp2 + 1);

    if (!HeaderMap::isValidHeaderName(methodStr)) {
        return fail(HttpStatus::kBadRequest);
    }
    const HttpMethod method = parseHttpMethod(methodStr);
    if (method == HttpMethod::kUnknown) {
        return fail(HttpStatus::kNotImplemented);
    }

    std::string_view rawPath;
    std::string_view rawQuery;
    if (targetStr == "*") {
        if (method != HttpMethod::kOptions) {
            return fail(HttpStatus::kBadRequest);
        }
        rawPath = "*";
    } else {
        if (!isValidOriginFormTarget(targetStr)) {
            return fail(HttpStatus::kBadRequest);
        }
        const std::size_t qPos = targetStr.find('?');
        if (qPos == std::string_view::npos) {
            rawPath = targetStr;
        } else {
            rawPath = targetStr.substr(0, qPos);
            rawQuery = targetStr.substr(qPos + 1);
        }
    }

    HttpVersion version = HttpVersion::kUnknown;
    if (versionStr == "HTTP/1.1") {
        version = HttpVersion::kHttp11;
    } else if (versionStr == "HTTP/1.0") {
        version = HttpVersion::kHttp10;
    } else if (isHttpVersionLike(versionStr)) {
        return fail(HttpStatus::kHttpVersionNotSupported);
    } else {
        return fail(HttpStatus::kBadRequest);
    }

    request_.setMethod(method);
    request_.setVersion(version);
    request_.setRawTarget(std::string(targetStr));
    request_.setRawPath(std::string(rawPath));
    request_.setRawQuery(std::string(rawQuery));

    state_.headerBytes += lineWithCrlf;
    state_.phase = Phase::kHeaders;
    input.retrieve(lineWithCrlf);
    return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
}

ParseOutcome HttpParser::parseHeaders(Buffer& input) {
    for (;;) {
        const std::string_view view = input.readableView();
        const std::size_t lfPos = view.find('\n');
        if (lfPos == std::string_view::npos) {
            if (view.size() > limits_.maxHeaderBytes - state_.headerBytes) {
                return fail(HttpStatus::kRequestHeaderFieldsTooLarge);
            }
            return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
        }

        if (lfPos == 0 || view[lfPos - 1] != '\r') {
            return fail(HttpStatus::kBadRequest);
        }

        const std::size_t lineWithCrlf = lfPos + 1;
        if (lineWithCrlf > limits_.maxHeaderBytes - state_.headerBytes) {
            return fail(HttpStatus::kRequestHeaderFieldsTooLarge);
        }
        state_.headerBytes += lineWithCrlf;

        const std::string_view line = view.substr(0, lfPos - 1);
        input.retrieve(lineWithCrlf);

        if (line.empty()) {
            return finalizeHeaders();
        }

        // Reject obsolete line folding (obs-fold).
        if (isOws(line.front())) {
            return fail(HttpStatus::kBadRequest);
        }

        const std::size_t colonPos = line.find(':');
        if (colonPos == std::string_view::npos) {
            return fail(HttpStatus::kBadRequest);
        }

        const std::string_view rawName = line.substr(0, colonPos);
        // HeaderMap::isValidHeaderName enforces non-empty RFC 9110 tchar,
        // rejecting any whitespace before ':'.
        if (!HeaderMap::isValidHeaderName(rawName)) {
            return fail(HttpStatus::kBadRequest);
        }

        const std::string_view rawValue = trimOws(line.substr(colonPos + 1));
        if (!HeaderMap::isValidHeaderValue(rawValue)) {
            return fail(HttpStatus::kBadRequest);
        }

        ++state_.headerCount;
        if (state_.headerCount > limits_.maxHeaderCount) {
            return fail(HttpStatus::kRequestHeaderFieldsTooLarge);
        }

        request_.headers().addNormalizedUnchecked(toAsciiLower(rawName), std::string(rawValue));
    }
}

ParseOutcome HttpParser::finalizeHeaders() {
    const HeaderMap& headers = request_.headers();

    if (request_.version() == HttpVersion::kHttp11) {
        const auto hosts = headers.getAll("host");
        if (hosts.size() != 1 || hosts[0].empty()) {
            return fail(HttpStatus::kBadRequest);
        }
    }

    // Parse Connection tokens case-insensitively; "close" overrides "keep-alive".
    bool sawClose = false;
    bool sawKeepAlive = false;
    for (std::string_view connHeader : headers.getAll("connection")) {
        std::size_t start = 0;
        while (start <= connHeader.size()) {
            const std::size_t comma = connHeader.find(',', start);
            const std::string_view token = trimOws(
                comma == std::string_view::npos
                    ? connHeader.substr(start)
                    : connHeader.substr(start, comma - start));
            if (equalsAsciiIgnoreCase(token, "close")) {
                sawClose = true;
            } else if (equalsAsciiIgnoreCase(token, "keep-alive")) {
                sawKeepAlive = true;
            }
            if (comma == std::string_view::npos) {
                break;
            }
            start = comma + 1;
        }
    }
    const bool keepAlive =
        sawClose ? false : (sawKeepAlive ? true : (request_.version() == HttpVersion::kHttp11));
    request_.setKeepAlive(keepAlive);

    const bool hasTe = headers.has("transfer-encoding");
    const auto clValues = headers.getAll("content-length");
    if (hasTe && !clValues.empty()) {
        return fail(HttpStatus::kBadRequest);
    }
    if (hasTe) {
        // Full incremental chunked Transfer-Encoding is implemented in Issue 15.
        return fail(HttpStatus::kNotImplemented);
    }

    if (!clValues.empty()) {
        if (clValues.size() > 1) {
            return fail(HttpStatus::kBadRequest);
        }
        std::size_t contentLength = 0;
        if (!parseNonNegativeSize(clValues[0], contentLength)) {
            return fail(HttpStatus::kBadRequest);
        }
        if (contentLength > limits_.maxBodyBytes) {
            return fail(HttpStatus::kPayloadTooLarge);
        }
        state_.contentLength = contentLength;
        if (contentLength > 0) {
            request_.mutableBody().reserve(std::min(contentLength, kMaxInitialBodyReserve));
            state_.phase = Phase::kBodyContentLength;
            return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
        }
    }

    state_.phase = Phase::kComplete;
    return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
}

ParseOutcome HttpParser::parseBodyContentLength(Buffer& input) {
    const std::size_t remaining = state_.contentLength - state_.bodyBytesRead;
    if (remaining == 0) {
        state_.phase = Phase::kComplete;
        return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
    }

    const std::size_t available = input.readableBytes();
    if (available == 0) {
        return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
    }

    const std::size_t toTake = std::min(remaining, available);
    const std::string_view chunk = input.readableView().substr(0, toTake);
    request_.mutableBody().append(chunk.data(), chunk.size());
    input.retrieve(toTake);
    state_.bodyBytesRead += toTake;

    if (state_.bodyBytesRead == state_.contentLength) {
        state_.phase = Phase::kComplete;
        return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
    }
    return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
}

ParseOutcome HttpParser::fail(HttpStatus status) noexcept {
    state_.phase = Phase::kError;
    state_.errorStatus = status;
    return ParseOutcome{ParseStatus::kError, status};
}

} // namespace httpserver
