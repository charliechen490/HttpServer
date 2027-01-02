#pragma once

#include "httpserver/http/http_parser.h"
#include "httpserver/http/http_request.h"
#include "httpserver/http/http_response.h"
#include "httpserver/transport/tls_config.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace httpserver {

class AsyncLogger;
class SessionManager;

using ConnId = std::uint64_t;

inline constexpr ConnId kInvalidConnId = 0;
inline constexpr ConnId kListenFdSentinelId = 1;
inline constexpr ConnId kWakeupFdSentinelId = 2;
inline constexpr ConnId kFirstConnId = 1024;

struct ServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;
    std::size_t ioThreads = 0;
    std::size_t workerThreads = 0;
    std::size_t maxOutstandingTasks = 1024;
    int listenBacklog = 1024;
    std::size_t maxConnections = 10000;
    std::size_t reservedFds = 64;
    std::size_t perRoundAcceptBudget = 64;
    std::size_t perRoundReadBudget = 65536;
    std::size_t perRoundWriteBudget = 65536;
    std::size_t readHighWaterMark = 256 * 1024;
    std::size_t readLowWaterMark = 128 * 1024;
    std::size_t maxAppInputBytes = 1024 * 1024;
    std::size_t maxWriteBufferBytes = 4 * 1024 * 1024;
    std::chrono::milliseconds acceptBackoff{50};
    std::chrono::milliseconds drainTimeout{5000};
    std::chrono::milliseconds handshakeTimeout{10000};
    std::chrono::milliseconds headerTimeout{10000};
    std::chrono::milliseconds bodyTimeout{30000};
    std::chrono::milliseconds idleTimeout{60000};
    std::chrono::milliseconds shutdownTimeout{5000};
    std::chrono::milliseconds writeStallTimeout{15000};
    // End-to-end offload timeout from TrySubmit success until owning loop accepts result.
    // 0 disables worker timeout.
    std::chrono::milliseconds workerTimeout{30000};
    HttpParserLimits parserLimits{};
    std::optional<TlsConfig> tls;
    // Optional outermost RAII logger; metricsSnapshot().totalDroppedLogs reads from it,
    // and unhandled middleware/route exceptions returning 500 emit ERROR diagnostics to it.
    std::shared_ptr<AsyncLogger> logger;
    // Optional thread-safe session manager; Main Loop drives periodic incremental sweeps
    // and Server holds it alive until after all loops and WorkerPool have joined.
    std::shared_ptr<SessionManager> sessionManager;
};

} // namespace httpserver
