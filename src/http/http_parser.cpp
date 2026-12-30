#include "httpserver/http/http_parser.h"

#include "http/ascii_utils.h"
#include "httpserver/net/buffer.h"

#include <algorithm>
#include <charconv>
#include <string>
#include <string_view>

namespace httpserver {
namespace {

constexpr std::size_t kMaxInitialBodyReserve = 65536;
constexpr std::size_t kMaxReasonableMethodBytes = 16;

bool isOws(char ch) noexcept {
    return ch == ' ' || ch == '\t';
}

bool isAsciiHexDigit(char ch) noexcept {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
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

std::string_view trimTrailingOws(std::string_view sv) noexcept {
    while (!sv.empty() && isOws(sv.back())) {
        sv.remove_suffix(1);
    }
    return sv;
}

bool isValidOriginFormTarget(std::string_view target) noexcept {
    if (target.empty() || target.front() != '/') {
        return false;
    }
    for (const char ch : target) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u <= 0x20 || u >= 0x7F || ch == '#') {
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

bool isHttpVersionPrefix(std::string_view text) noexcept {
    constexpr std::string_view kPrefix = "HTTP/";
    if (text.size() > 8) {
        return false;
    }
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i < kPrefix.size()) {
            if (text[i] != kPrefix[i]) {
                return false;
            }
        } else if (i == 5 || i == 7) {
            if (text[i] < '0' || text[i] > '9') {
                return false;
            }
        } else if (i == 6) {
            if (text[i] != '.') {
                return false;
            }
        }
    }
    return true;
}

HttpStatus classifyOversizedRequestLine(std::string_view line, bool hasCrlf) noexcept {
    if (!hasCrlf && !line.empty() && line.back() == '\r') {
        line.remove_suffix(1);
    }
    const std::size_t sp1 = line.find(' ');
    if (sp1 == std::string_view::npos) {
        return HttpStatus::kBadRequest;
    }
    const std::string_view methodStr = line.substr(0, sp1);
    if (!detail::isToken(methodStr) || methodStr.size() > kMaxReasonableMethodBytes) {
        return HttpStatus::kBadRequest;
    }
    const std::size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) {
        return hasCrlf ? HttpStatus::kBadRequest : HttpStatus::kUriTooLong;
    }
    if (sp2 == sp1 + 1) {
        return HttpStatus::kBadRequest;
    }
    if (line.find(' ', sp2 + 1) != std::string_view::npos) {
        return HttpStatus::kBadRequest;
    }
    const std::string_view versionStr = line.substr(sp2 + 1);
    if (hasCrlf) {
        return isHttpVersionLike(versionStr) ? HttpStatus::kUriTooLong : HttpStatus::kBadRequest;
    }
    return isHttpVersionPrefix(versionStr) ? HttpStatus::kUriTooLong : HttpStatus::kBadRequest;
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

bool parseHexSize(std::string_view text, std::size_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char ch : text) {
        if (!isAsciiHexDigit(ch)) {
            return false;
        }
    }
    std::size_t value = 0;
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value, 16);
    if (ec != std::errc{} || ptr != end) {
        return false;
    }
    out = value;
    return true;
}

bool validateHeaderFieldLine(std::string_view line,
                             std::string_view& outName,
                             std::string_view& outValue) noexcept {
    // Reject obsolete line folding (obs-fold).
    if (line.empty() || isOws(line.front())) {
        return false;
    }

    const std::size_t colonPos = line.find(':');
    if (colonPos == std::string_view::npos) {
        return false;
    }

    const std::string_view rawName = line.substr(0, colonPos);
    // HeaderMap::isValidHeaderName enforces non-empty RFC 9110 tchar,
    // rejecting any whitespace before ':'.
    if (!HeaderMap::isValidHeaderName(rawName)) {
        return false;
    }

    const std::string_view rawValue = trimOws(line.substr(colonPos + 1));
    if (!HeaderMap::isValidHeaderValue(rawValue)) {
        return false;
    }

    outName = rawName;
    outValue = rawValue;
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
            case Phase::kChunkSize: {
                const ParseOutcome outcome = parseChunkSize(input);
                if (outcome.status != ParseStatus::kComplete) {
                    return outcome;
                }
                break;
            }
            case Phase::kChunkData: {
                const ParseOutcome outcome = parseChunkData(input);
                if (outcome.status != ParseStatus::kComplete) {
                    return outcome;
                }
                break;
            }
            case Phase::kChunkDataCrlf: {
                const ParseOutcome outcome = parseChunkDataCrlf(input);
                if (outcome.status != ParseStatus::kComplete) {
                    return outcome;
                }
                break;
            }
            case Phase::kChunkTrailers:
                return parseChunkTrailers(input);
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
            return fail(classifyOversizedRequestLine(view, false));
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
        return fail(classifyOversizedRequestLine(line, true));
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

    if (!detail::isToken(methodStr)) {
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
            return finalizeHeaders(input);
        }

        std::string_view rawName;
        std::string_view rawValue;
        if (!validateHeaderFieldLine(line, rawName, rawValue)) {
            return fail(HttpStatus::kBadRequest);
        }

        ++state_.headerCount;
        if (state_.headerCount > limits_.maxHeaderCount) {
            return fail(HttpStatus::kRequestHeaderFieldsTooLarge);
        }

        request_.headers().addNormalizedUnchecked(detail::toAsciiLower(rawName), std::string(rawValue));
    }
}

ParseOutcome HttpParser::finalizeHeaders(const Buffer& input) {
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
            if (detail::equalsAsciiIgnoreCase(token, "close")) {
                sawClose = true;
            } else if (detail::equalsAsciiIgnoreCase(token, "keep-alive")) {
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

    const auto teValues = headers.getAll("transfer-encoding");
    const auto clValues = headers.getAll("content-length");
    if (!teValues.empty() && !clValues.empty()) {
        return fail(HttpStatus::kBadRequest);
    }

    bool isChunked = false;
    if (!teValues.empty()) {
        std::size_t tokenCount = 0;
        bool singleTokenIsChunked = false;
        for (std::string_view teHeader : teValues) {
            std::size_t start = 0;
            while (start <= teHeader.size()) {
                const std::size_t comma = teHeader.find(',', start);
                const std::string_view token = trimOws(
                    comma == std::string_view::npos
                        ? teHeader.substr(start)
                        : teHeader.substr(start, comma - start));
                if (!token.empty()) {
                    ++tokenCount;
                    singleTokenIsChunked =
                        (tokenCount == 1) && detail::equalsAsciiIgnoreCase(token, "chunked");
                }
                if (comma == std::string_view::npos) {
                    break;
                }
                start = comma + 1;
            }
        }
        if (tokenCount != 1 || !singleTokenIsChunked) {
            return fail(HttpStatus::kNotImplemented);
        }
        isChunked = true;
    }

    std::size_t contentLength = 0;
    if (!clValues.empty()) {
        if (clValues.size() > 1) {
            return fail(HttpStatus::kBadRequest);
        }
        if (!parseNonNegativeSize(clValues[0], contentLength)) {
            return fail(HttpStatus::kBadRequest);
        }
        if (contentLength > limits_.maxBodyBytes) {
            return fail(HttpStatus::kPayloadTooLarge);
        }
        state_.contentLength = contentLength;
    }

    // Expect: 100-continue (HTTP/1.1 single-value case-insensitive match; HTTP/1.0 ignored).
    bool hasExpect100Continue = false;
    if (request_.version() == HttpVersion::kHttp11) {
        const auto expectValues = headers.getAll("expect");
        if (!expectValues.empty()) {
            if (expectValues.size() != 1 ||
                !detail::equalsAsciiIgnoreCase(expectValues[0], "100-continue")) {
                return fail(HttpStatus::kExpectationFailed);
            }
            hasExpect100Continue = true;
        }
    }

    if (isChunked) {
        if (hasExpect100Continue && input.empty()) {
            state_.expectContinueNeeded = true;
        }
        state_.phase = Phase::kChunkSize;
        return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
    }

    if (contentLength > 0) {
        request_.mutableBody().reserve(std::min(contentLength, kMaxInitialBodyReserve));
        if (hasExpect100Continue && input.empty()) {
            state_.expectContinueNeeded = true;
        }
        state_.phase = Phase::kBodyContentLength;
        return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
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

ParseOutcome HttpParser::parseChunkSize(Buffer& input) {
    const std::string_view view = input.readableView();
    const std::size_t lfPos = view.find('\n');
    if (lfPos == std::string_view::npos) {
        if (view.size() > limits_.maxRequestLineBytes) {
            return fail(HttpStatus::kBadRequest);
        }
        return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
    }

    if (lfPos == 0 || view[lfPos - 1] != '\r') {
        return fail(HttpStatus::kBadRequest);
    }

    const std::size_t lineWithCrlf = lfPos + 1;
    if (lineWithCrlf > limits_.maxRequestLineBytes) {
        return fail(HttpStatus::kBadRequest);
    }

    const std::string_view line = view.substr(0, lfPos - 1);
    const std::size_t semiPos = line.find(';');
    std::string_view sizePart;
    if (semiPos != std::string_view::npos) {
        const std::string_view extPart = line.substr(semiPos + 1);
        if (!HeaderMap::isValidHeaderValue(extPart)) {
            return fail(HttpStatus::kBadRequest);
        }
        sizePart = trimTrailingOws(line.substr(0, semiPos));
    } else {
        sizePart = line;
    }

    std::size_t chunkSize = 0;
    if (!parseHexSize(sizePart, chunkSize)) {
        return fail(HttpStatus::kBadRequest);
    }

    if (chunkSize > limits_.maxBodyBytes - state_.bodyBytesRead) {
        return fail(HttpStatus::kPayloadTooLarge);
    }

    input.retrieve(lineWithCrlf);
    if (chunkSize == 0) {
        state_.phase = Phase::kChunkTrailers;
        return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
    }

    state_.currentChunkRemaining = chunkSize;
    if (request_.body().empty()) {
        request_.mutableBody().reserve(std::min(chunkSize, kMaxInitialBodyReserve));
    }
    state_.phase = Phase::kChunkData;
    return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
}

ParseOutcome HttpParser::parseChunkData(Buffer& input) {
    if (state_.currentChunkRemaining == 0) {
        state_.phase = Phase::kChunkDataCrlf;
        return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
    }

    const std::size_t available = input.readableBytes();
    if (available == 0) {
        return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
    }

    const std::size_t toTake = std::min(state_.currentChunkRemaining, available);
    const std::string_view data = input.readableView().substr(0, toTake);
    request_.mutableBody().append(data.data(), data.size());
    input.retrieve(toTake);
    state_.currentChunkRemaining -= toTake;
    state_.bodyBytesRead += toTake;

    if (state_.currentChunkRemaining == 0) {
        state_.phase = Phase::kChunkDataCrlf;
        return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
    }
    return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
}

ParseOutcome HttpParser::parseChunkDataCrlf(Buffer& input) {
    const std::string_view view = input.readableView();
    if (view.empty()) {
        return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
    }
    if (view[0] != '\r') {
        return fail(HttpStatus::kBadRequest);
    }
    if (view.size() < 2) {
        return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
    }
    if (view[1] != '\n') {
        return fail(HttpStatus::kBadRequest);
    }
    input.retrieve(2);
    state_.phase = Phase::kChunkSize;
    return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
}

ParseOutcome HttpParser::parseChunkTrailers(Buffer& input) {
    for (;;) {
        const std::string_view view = input.readableView();
        const std::size_t lfPos = view.find('\n');
        if (lfPos == std::string_view::npos) {
            if (view == "\r") {
                // Might be the first byte of the empty terminating CRLF even if
                // headers exactly filled maxHeaderBytes.
                return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
            }
            if (view.size() > limits_.maxHeaderBytes - state_.headerBytes) {
                return fail(HttpStatus::kRequestHeaderFieldsTooLarge);
            }
            return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
        }

        if (lfPos == 0 || view[lfPos - 1] != '\r') {
            return fail(HttpStatus::kBadRequest);
        }

        const std::string_view line = view.substr(0, lfPos - 1);
        const std::size_t lineWithCrlf = lfPos + 1;
        if (line.empty()) {
            input.retrieve(lineWithCrlf);
            state_.phase = Phase::kComplete;
            return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
        }

        if (lineWithCrlf > limits_.maxHeaderBytes - state_.headerBytes) {
            return fail(HttpStatus::kRequestHeaderFieldsTooLarge);
        }
        state_.headerBytes += lineWithCrlf;
        input.retrieve(lineWithCrlf);

        std::string_view rawName;
        std::string_view rawValue;
        if (!validateHeaderFieldLine(line, rawName, rawValue)) {
            return fail(HttpStatus::kBadRequest);
        }

        ++state_.headerCount;
        if (state_.headerCount > limits_.maxHeaderCount) {
            return fail(HttpStatus::kRequestHeaderFieldsTooLarge);
        }

        // Trailers are validated and counted against header limits, then discarded.
    }
}

ParseOutcome HttpParser::fail(HttpStatus status) noexcept {
    state_.phase = Phase::kError;
    state_.errorStatus = status;
    return ParseOutcome{ParseStatus::kError, status};
}

} // namespace httpserver
