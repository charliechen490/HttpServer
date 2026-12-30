#pragma once

#include "httpserver/log/async_logger.h"
#include "httpserver/middleware/middleware.h"

#include <memory>
#include <string>

namespace httpserver {

// Optional global onion middleware that measures request latency using
// steady_clock across next() and emits a sanitized access log entry.
// Decoupled from core I/O so benchmarks can disable it with zero overhead.
class AccessLogMiddleware final : public Middleware {
public:
    explicit AccessLogMiddleware(std::shared_ptr<AsyncLogger> logger,
                                 LogLevel level = LogLevel::kInfo) noexcept;

    bool validate(std::string* errorOut = nullptr) const override;
    void handle(RequestContext& ctx, Next& next) const override;

private:
    std::shared_ptr<AsyncLogger> logger_;
    LogLevel level_ = LogLevel::kInfo;
};

} // namespace httpserver
