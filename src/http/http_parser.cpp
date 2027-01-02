#include "httpserver/http/http_parser.h"

#include "http/ascii_utils.h"
#include "httpserver/net/buffer.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <string>
#include <string_view>
#include <vector>

namespace httpserver {
namespace {

constexpr std::size_t kMaxInitialBodyReserve = 65536;
// Heuristic cutoff to classify an oversized request line with an abnormally
// long method token as 400 Bad Request rather than 414 URI Too Long.
constexpr std::size_t kMaxMethodBytesForUriTooLong = 16;

using detail::forEachCommaToken;
using detail::isOws;
using detail::trimOws;
using detail::trimTrailingOws;

bool isValidTargetBytes(std::string_view target) noexcept {
    for (const char ch : target) {
        const unsigned char u = static_cast<unsigned char>(ch);
        if (u <= 0x20 || u >= 0x7F || ch == '#') {
            return false;
        }
    }
    return true;
}

bool isValidOriginFormTarget(std::string_view target) noexcept {
    return !target.empty() && target.front() == '/' && isValidTargetBytes(target);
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
            if (!detail::isAsciiDigit(text[i])) {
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

bool isHttpVersionLike(std::string_view text) noexcept {
    return text.size() == 8 && isHttpVersionPrefix(text);
}

bool splitRequestLine(std::string_view line,
                      std::string_view& outMethod,
                      std::string_view& outTarget,
                      std::string_view& outVersion) noexcept {
    const std::size_t sp1 = line.find(' ');
    if (sp1 == std::string_view::npos) {
        return false;
    }
    const std::size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) {
        return false;
    }
    if (line.find(' ', sp2 + 1) != std::string_view::npos) {
        return false;
    }
    outMethod = line.substr(0, sp1);
    outTarget = line.substr(sp1 + 1, sp2 - sp1 - 1);
    outVersion = line.substr(sp2 + 1);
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
    if (!detail::isToken(methodStr) || methodStr.size() > kMaxMethodBytesForUriTooLong) {
        return HttpStatus::kBadRequest;
    }
    const std::size_t sp2 = line.find(' ', sp1 + 1);
    if (sp2 == std::string_view::npos) {
        if (hasCrlf) {
            return HttpStatus::kBadRequest;
        }
        const std::string_view partialTarget = line.substr(sp1 + 1);
        return isValidTargetBytes(partialTarget) ? HttpStatus::kUriTooLong
                                                 : HttpStatus::kBadRequest;
    }
    if (line.find(' ', sp2 + 1) != std::string_view::npos) {
        return HttpStatus::kBadRequest;
    }
    const std::string_view targetStr = line.substr(sp1 + 1, sp2 - sp1 - 1);
    if (targetStr.empty() || !isValidTargetBytes(targetStr)) {
        return HttpStatus::kBadRequest;
    }
    const std::string_view versionStr = line.substr(sp2 + 1);
    if (hasCrlf) {
        return isHttpVersionLike(versionStr) ? HttpStatus::kUriTooLong : HttpStatus::kBadRequest;
    }
    return isHttpVersionPrefix(versionStr) ? HttpStatus::kUriTooLong : HttpStatus::kBadRequest;
}

template <typename DigitPred>
bool parseUnsignedSize(std::string_view text,
                       int base,
                       DigitPred isDigit,
                       std::size_t& out) noexcept {
    if (text.empty()) {
        return false;
    }
    for (const char ch : text) {
        if (!isDigit(ch)) {
            return false;
        }
    }
    std::size_t value = 0;
    const char* begin = text.data();
    const char* end = text.data() + text.size();
    const auto [ptr, ec] = std::from_chars(begin, end, value, base);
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

std::size_t consumeBodyBytes(Buffer& input,
                             std::size_t remaining,
                             std::string& body,
                             std::size_t& totalRead) {
    const std::size_t available = input.readableBytes();
    if (available == 0 || remaining == 0) {
        return 0;
    }
    const std::size_t toTake = std::min(remaining, available);
    const std::string_view data = input.readableView().substr(0, toTake);
    body.append(data.data(), data.size());
    input.retrieve(toTake);
    totalRead += toTake;
    return toTake;
}

} // namespace

HttpParser::HttpParser(HttpParserLimits limits) : limits_(limits) {}

ParseOutcome HttpParser::parse(Buffer& input) {
    for (;;) {
        ParseOutcome outcome;
        switch (state_.phase) {
            case Phase::kRequestLine:
                outcome = parseRequestLine(input);
                break;
            case Phase::kHeaders:
                outcome = parseHeaders(input);
                break;
            case Phase::kBodyContentLength:
                return parseBodyContentLength(input);
            case Phase::kChunkSize:
                outcome = parseChunkSize(input);
                break;
            case Phase::kChunkData:
                outcome = parseChunkData(input);
                break;
            case Phase::kChunkDataCrlf:
                outcome = parseChunkDataCrlf(input);
                break;
            case Phase::kChunkTrailers:
                return parseChunkTrailers(input);
            case Phase::kComplete:
                return ParseOutcome{ParseStatus::kComplete, HttpStatus::kOk};
            case Phase::kError:
                return ParseOutcome{ParseStatus::kError, state_.errorStatus};
        }
        if (outcome.status != ParseStatus::kComplete) {
            return outcome;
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

    std::string_view methodStr;
    std::string_view targetStr;
    std::string_view versionStr;
    if (!splitRequestLine(line, methodStr, targetStr, versionStr)) {
        return fail(HttpStatus::kBadRequest);
    }

    if (!detail::isToken(methodStr)) {
        return fail(HttpStatus::kBadRequest);
    }
    const HttpMethod method = parseHttpMethod(methodStr);
    if (method == HttpMethod::kUnknown) {
        return fail(HttpStatus::kNotImplemented);
    }

    std::size_t pathLen = 0;
    std::size_t queryOffset = 0;
    std::size_t queryLen = 0;
    if (targetStr == "*") {
        if (method != HttpMethod::kOptions) {
            return fail(HttpStatus::kBadRequest);
        }
        pathLen = 1;
        queryOffset = 1;
        queryLen = 0;
    } else {
        if (!isValidOriginFormTarget(targetStr)) {
            return fail(HttpStatus::kBadRequest);
        }
        const std::size_t qPos = targetStr.find('?');
        if (qPos == std::string_view::npos) {
            pathLen = targetStr.size();
            queryOffset = targetStr.size();
            queryLen = 0;
        } else {
            pathLen = qPos;
            queryOffset = qPos + 1;
            queryLen = targetStr.size() - queryOffset;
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
    request_.setParsedTarget(std::string(targetStr), pathLen, queryOffset, queryLen);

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
        if (!headers.has("host")) {
            return fail(HttpStatus::kBadRequest);
        }
        std::size_t hostCount = 0;
        bool hostNonEmpty = false;
        for (const auto& entry : headers.entries()) {
            if (entry.first == "host") {
                ++hostCount;
                hostNonEmpty = !entry.second.empty();
            }
        }
        if (hostCount != 1 || !hostNonEmpty) {
            return fail(HttpStatus::kBadRequest);
        }
    }

    // Parse Connection tokens case-insensitively; "close" overrides "keep-alive".
    bool sawClose = false;
    bool sawKeepAlive = false;
    if (headers.has("connection")) {
        for (const auto& entry : headers.entries()) {
            if (entry.first != "connection") {
                continue;
            }
            const std::array<std::string_view, 1> single{entry.second};
            forEachCommaToken(single, [&](std::string_view token) {
                if (detail::equalsAsciiIgnoreCase(token, "close")) {
                    sawClose = true;
                } else if (detail::equalsAsciiIgnoreCase(token, "keep-alive")) {
                    sawKeepAlive = true;
                }
            });
        }
    }
    const bool keepAlive =
        sawClose ? false : (sawKeepAlive ? true : (request_.version() == HttpVersion::kHttp11));
    request_.setKeepAlive(keepAlive);

    const bool hasTe = headers.has("transfer-encoding");
    const bool hasCl = headers.has("content-length");
    if (hasTe && hasCl) {
        return fail(HttpStatus::kBadRequest);
    }

    bool isChunked = false;
    if (hasTe) {
        std::size_t tokenCount = 0;
        bool singleTokenIsChunked = false;
        for (const auto& entry : headers.entries()) {
            if (entry.first != "transfer-encoding") {
                continue;
            }
            const std::array<std::string_view, 1> single{entry.second};
            forEachCommaToken(single, [&](std::string_view token) {
                if (!token.empty()) {
                    ++tokenCount;
                    singleTokenIsChunked =
                        (tokenCount == 1) && detail::equalsAsciiIgnoreCase(token, "chunked");
                }
            });
        }
        if (tokenCount != 1 || !singleTokenIsChunked) {
            return fail(HttpStatus::kNotImplemented);
        }
        isChunked = true;
    }

    std::size_t contentLength = 0;
    if (hasCl) {
        std::size_t clCount = 0;
        std::string_view clValue;
        for (const auto& entry : headers.entries()) {
            if (entry.first == "content-length") {
                ++clCount;
                clValue = entry.second;
            }
        }
        if (clCount > 1) {
            return fail(HttpStatus::kBadRequest);
        }
        if (!parseUnsignedSize(clValue, 10, detail::isAsciiDigit, contentLength)) {
            return fail(HttpStatus::kBadRequest);
        }
        if (contentLength > limits_.maxBodyBytes) {
            return fail(HttpStatus::kPayloadTooLarge);
        }
        state_.contentLength = contentLength;
    }

    // Expect: 100-continue (HTTP/1.1 single-value case-insensitive match; HTTP/1.0 ignored).
    bool hasExpect100Continue = false;
    if (request_.version() == HttpVersion::kHttp11 && headers.has("expect")) {
        std::size_t expectCount = 0;
        std::string_view expectValue;
        for (const auto& entry : headers.entries()) {
            if (entry.first == "expect") {
                ++expectCount;
                expectValue = entry.second;
            }
        }
        if (expectCount != 1 || !detail::equalsAsciiIgnoreCase(expectValue, "100-continue")) {
            return fail(HttpStatus::kExpectationFailed);
        }
        hasExpect100Continue = true;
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

    if (consumeBodyBytes(input, remaining, request_.mutableBody(), state_.bodyBytesRead) == 0) {
        return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
    }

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
    if (!parseUnsignedSize(sizePart, 16, detail::isAsciiHexDigit, chunkSize)) {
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

    const std::size_t taken = consumeBodyBytes(
        input, state_.currentChunkRemaining, request_.mutableBody(), state_.bodyBytesRead);
    if (taken == 0) {
        return ParseOutcome{ParseStatus::kNeedMoreData, HttpStatus::kOk};
    }
    state_.currentChunkRemaining -= taken;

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
