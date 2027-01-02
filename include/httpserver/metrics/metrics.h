#pragma once

#include <cstdint>
#include <string>

namespace httpserver {

// Pure value snapshot of runtime server metrics (safe to copy across threads).
struct MetricsSnapshot {
    // Aggregated per-loop monotonic counters.
    std::uint64_t totalRequests = 0;
    std::uint64_t totalBytesIn = 0;
    std::uint64_t totalBytesOut = 0;
    std::uint64_t status2xx = 0;
    std::uint64_t status3xx = 0;
    std::uint64_t status4xx = 0;
    std::uint64_t status5xx = 0;
    std::uint64_t handshakeTimeouts = 0;
    std::uint64_t headerTimeouts = 0;
    std::uint64_t bodyTimeouts = 0;
    std::uint64_t idleTimeouts = 0;
    std::uint64_t writeStallTimeouts = 0;
    std::uint64_t workerTimeouts = 0;
    std::uint64_t rejected503 = 0;
    std::uint64_t rejectedMaxConnections = 0;
    std::uint64_t emfileBackoffs = 0;

    // Cache-line-isolated global real-time gauges / monotonic counters.
    std::uint64_t activeConnections = 0;
    std::uint64_t outstandingWorkerTasks = 0;
    std::uint64_t activeSessions = 0;
    std::uint64_t totalDroppedLogs = 0;

    std::uint64_t uptimeMs = 0;
};

// Formats a MetricsSnapshot in Prometheus plain-text exposition format 0.0.4.
// Strictly zero JSON dependency.
std::string formatPrometheusMetrics(const MetricsSnapshot& snapshot);

} // namespace httpserver
