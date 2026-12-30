#include "httpserver/middleware/access_log_middleware.h"

#include "httpserver/http/http_types.h"

#include <chrono>
#include <cstdio>
#include <string>
#include <string_view>

namespace httpserver {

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
    next();
    const auto elapsedUs =
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - start)
            .count();

    const std::string_view method = httpMethodToString(ctx.request.method());
    const std::string sanitizedPath = sanitizeLogField(ctx.request.rawPath());
    const auto status = static_cast<unsigned>(ctx.response.status());

    const auto uaOpt = ctx.request.headers().get("user-agent");
    const std::string sanitizedUa = uaOpt.has_value() ? sanitizeLogField(*uaOpt) : "-";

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
    line.append(std::to_string(status));
    line.append(" latency_ms=");
    if (latencyLen > 0) {
        line.append(latencyBuf, static_cast<std::size_t>(latencyLen));
    } else {
        line.push_back('0');
    }
    line.append(" ua=\"");
    line.append(sanitizedUa);
    line.push_back('"');

    logger_->log(level_, line);
}

} // namespace httpserver
