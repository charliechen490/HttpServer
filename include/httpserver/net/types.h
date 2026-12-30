#pragma once

#include "httpserver/http/http_parser.h"
#include "httpserver/http/http_request.h"
#include "httpserver/http/http_response.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace httpserver {

using ConnId = std::uint64_t;

inline constexpr ConnId kInvalidConnId = 0;
inline constexpr ConnId kListenFdSentinelId = 1;
inline constexpr ConnId kWakeupFdSentinelId = 2;
inline constexpr ConnId kSignalFdSentinelId = 3;
inline constexpr ConnId kFirstConnId = 1024;

struct ServerConfig {
    std::string host = "127.0.0.1";
    std::uint16_t port = 0;
    std::size_t ioThreads = 0;
    int listenBacklog = 1024;
    std::size_t maxConnections = 10000;
    std::size_t perRoundAcceptBudget = 64;
    std::size_t perRoundReadBudget = 65536;
    std::size_t perRoundWriteBudget = 65536;
    std::size_t maxWriteBufferBytes = 4 * 1024 * 1024;
    std::chrono::milliseconds drainTimeout{5000};
    std::chrono::milliseconds idleTimeout{60000};
    HttpParserLimits parserLimits{};
};

using RequestHandler = std::function<void(const HttpRequest&, HttpResponse&)>;

} // namespace httpserver
