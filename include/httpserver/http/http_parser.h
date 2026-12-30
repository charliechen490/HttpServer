#pragma once

#include "httpserver/http/http_request.h"
#include "httpserver/http/http_types.h"

#include <cstddef>

namespace httpserver {

class Buffer;

struct HttpParserLimits {
    std::size_t maxRequestLineBytes = 8192;
    std::size_t maxHeaderCount = 100;
    std::size_t maxHeaderBytes = 65536;
    std::size_t maxBodyBytes = 10 * 1024 * 1024;
};

enum class ParseStatus {
    kNeedMoreData,
    kComplete,
    kError,
};

struct ParseOutcome {
    ParseStatus status = ParseStatus::kNeedMoreData;
    HttpStatus errorStatus = HttpStatus::kBadRequest;
};

class HttpParser {
public:
    explicit HttpParser(HttpParserLimits limits = {});

    ParseOutcome parse(Buffer& input);

    const HttpRequest& request() const noexcept { return request_; }
    HttpRequest takeRequest() noexcept;

    bool inBodyPhase() const noexcept {
        return state_.phase == Phase::kBodyContentLength ||
               state_.phase == Phase::kChunkSize ||
               state_.phase == Phase::kChunkData ||
               state_.phase == Phase::kChunkDataCrlf ||
               state_.phase == Phase::kChunkTrailers;
    }
    bool hasParsedRequestLine() const noexcept {
        return state_.phase != Phase::kRequestLine && state_.phase != Phase::kError;
    }

    bool expectContinueNeeded() const noexcept { return state_.expectContinueNeeded; }
    bool consumeExpectContinueNeeded() noexcept {
        const bool needed = state_.expectContinueNeeded;
        state_.expectContinueNeeded = false;
        return needed;
    }

    // Value-semantics full reset to prevent stale fields on Keep-Alive reuse.
    void reset() noexcept {
        state_ = ParseState{};
        request_ = HttpRequest{};
    }

private:
    enum class Phase : std::uint8_t {
        kRequestLine,
        kHeaders,
        kBodyContentLength,
        kChunkSize,
        kChunkData,
        kChunkDataCrlf,
        kChunkTrailers,
        kComplete,
        kError,
    };

    struct ParseState {
        Phase phase = Phase::kRequestLine;
        std::size_t headerBytes = 0;
        std::size_t headerCount = 0;
        std::size_t contentLength = 0;
        std::size_t bodyBytesRead = 0;
        std::size_t currentChunkRemaining = 0;
        bool expectContinueNeeded = false;
        HttpStatus errorStatus = HttpStatus::kBadRequest;
    };

    ParseOutcome parseRequestLine(Buffer& input);
    ParseOutcome parseHeaders(Buffer& input);
    ParseOutcome finalizeHeaders(const Buffer& input);
    ParseOutcome parseBodyContentLength(Buffer& input);
    ParseOutcome parseChunkSize(Buffer& input);
    ParseOutcome parseChunkData(Buffer& input);
    ParseOutcome parseChunkDataCrlf(Buffer& input);
    ParseOutcome parseChunkTrailers(Buffer& input);
    ParseOutcome fail(HttpStatus status) noexcept;

    HttpParserLimits limits_;
    ParseState state_{};
    HttpRequest request_{};
};

} // namespace httpserver
