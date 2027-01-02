#include "httpserver/middleware/access_log_middleware.h"

#include "httpserver/http/http_types.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>

namespace httpserver {
namespace {

std::string escapeQuotedLogField(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (const char ch : input) {
        const auto uch = static_cast<unsigned char>(ch);
        if (ch == '\r') {
            out.append("\\r");
        } else if (ch == '\n') {
            out.append("\\n");
        } else if (ch == '\\') {
            out.append("\\\\");
        } else if (ch == '"') {
            out.append("\\\"");
        } else if (uch < 0x20U || uch == 0x7FU) {
            out.push_back(' ');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

void emitAccessLog(AsyncLogger& logger,
                   LogLevel level,
                   const RequestContext& ctx,
                   std::chrono::steady_clock::time_point start,
                   HttpStatus status) {
    const auto elapsedUs =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start)
            .count();

    const std::string_view method = httpMethodToString(ctx.request.method());
    const std::string sanitizedPath = sanitizeLogField(ctx.request.rawPath());
    const auto statusCode = static_cast<unsigned>(status);

    const auto uaOpt = ctx.request.headers().get("user-agent");
    const std::string sanitizedUa = uaOpt.has_value() ? escapeQuotedLogField(*uaOpt) : "-";

    const auto safeUs = elapsedUs >= 0 ? elapsedUs : 0;
    const auto wholeMs = safeUs / 1000;
    const auto fracUs = safeUs % 1000;

    char latencyBuf[32]{};
    const int latencyLen = std::snprintf(
        latencyBuf,
        sizeof(latencyBuf),
        "%lld.%03lld",
        static_cast<long long>(wholeMs),
        static_cast<long long>(fracUs));

    std::string line;
    line.reserve(64 + sanitizedPath.size() + sanitizedUa.size());
    line.append("access method=");
    line.append(method);
    line.append(" path=");
    line.append(sanitizedPath);
    line.append(" status=");
    line.append(std::to_string(statusCode));
    line.append(" latency_ms=");
    if (latencyLen > 0) {
        line.append(latencyBuf, static_cast<std::size_t>(latencyLen));
    } else {
        line.push_back('0');
    }
    line.append(" ua=\"");
    line.append(sanitizedUa);
    line.push_back('"');

    logger.log(level, line);
}

} // namespace

AccessLogMiddleware::AccessLogMiddleware(std::shared_ptr<AsyncLogger> logger,
                                         LogLevel level) noexcept
    : logger_(std::move(logger)),
      level_(level) {}

bool AccessLogMiddleware::validate(std::string* errorOut) const {
    if (!logger_) {
        if (errorOut != nullptr) {
            *errorOut = "AccessLogMiddleware requires a non-null AsyncLogger";
        }
        return false;
    }
    return true;
}

void AccessLogMiddleware::handle(RequestContext& ctx, Next& next) const {
    if (!logger_ || !logger_->shouldLog(level_)) {
        next();
        return;
    }

    const auto start = std::chrono::steady_clock::now();
    try {
        next();
    } catch (...) {
        try {
            emitAccessLog(*logger_, level_, ctx, start, HttpStatus::kInternalServerError);
        } catch (...) {
        }
        throw;
    }
    emitAccessLog(*logger_, level_, ctx, start, ctx.response.status());
}

} // namespace httpserver
