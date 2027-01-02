#include "httpserver/metrics/metrics.h"

#include <string>
#include <string_view>

namespace httpserver {
namespace {

void appendMetricSample(std::string& out,
                        std::string_view name,
                        std::uint64_t value,
                        std::string_view labelKey = {},
                        std::string_view labelVal = {}) {
    out.append(name);
    if (!labelKey.empty()) {
        out.push_back('{');
        out.append(labelKey);
        out.append("=\"");
        out.append(labelVal);
        out.append("\"}");
    }
    out.push_back(' ');
    out.append(std::to_string(value));
    out.push_back('\n');
}

void appendMetricHeader(std::string& out,
                        std::string_view name,
                        std::string_view help,
                        std::string_view type) {
    out.append("# HELP ");
    out.append(name);
    out.push_back(' ');
    out.append(help);
    out.push_back('\n');
    out.append("# TYPE ");
    out.append(name);
    out.push_back(' ');
    out.append(type);
    out.push_back('\n');
}

} // namespace

std::string formatPrometheusMetrics(const MetricsSnapshot& snapshot) {
    std::string out;
    out.reserve(1536);

    appendMetricHeader(
        out, "httpserver_requests_total", "Total completed HTTP responses.", "counter");
    appendMetricSample(out, "httpserver_requests_total", snapshot.totalRequests);

    appendMetricHeader(
        out, "httpserver_bytes_in_total", "Total bytes read from client sockets.", "counter");
    appendMetricSample(out, "httpserver_bytes_in_total", snapshot.totalBytesIn);

    appendMetricHeader(
        out, "httpserver_bytes_out_total", "Total bytes written to client sockets.", "counter");
    appendMetricSample(out, "httpserver_bytes_out_total", snapshot.totalBytesOut);

    appendMetricHeader(
        out, "httpserver_responses_total", "Total HTTP responses by status class.", "counter");
    appendMetricSample(out, "httpserver_responses_total", snapshot.status2xx, "status_class", "2xx");
    appendMetricSample(out, "httpserver_responses_total", snapshot.status3xx, "status_class", "3xx");
    appendMetricSample(out, "httpserver_responses_total", snapshot.status4xx, "status_class", "4xx");
    appendMetricSample(out, "httpserver_responses_total", snapshot.status5xx, "status_class", "5xx");

    appendMetricHeader(
        out, "httpserver_timeouts_total", "Total timeouts by phase.", "counter");
    appendMetricSample(out, "httpserver_timeouts_total", snapshot.handshakeTimeouts, "kind", "handshake");
    appendMetricSample(out, "httpserver_timeouts_total", snapshot.headerTimeouts, "kind", "header");
    appendMetricSample(out, "httpserver_timeouts_total", snapshot.bodyTimeouts, "kind", "body");
    appendMetricSample(out, "httpserver_timeouts_total", snapshot.idleTimeouts, "kind", "idle");
    appendMetricSample(out, "httpserver_timeouts_total", snapshot.writeStallTimeouts, "kind", "write_stall");
    appendMetricSample(out, "httpserver_timeouts_total", snapshot.workerTimeouts, "kind", "worker");

    appendMetricHeader(
        out, "httpserver_rejected_503_total", "Total 503 Service Unavailable responses.", "counter");
    appendMetricSample(out, "httpserver_rejected_503_total", snapshot.rejected503);

    appendMetricHeader(
        out,
        "httpserver_rejected_max_connections_total",
        "Total connections rejected due to maxConnections limit.",
        "counter");
    appendMetricSample(
        out, "httpserver_rejected_max_connections_total", snapshot.rejectedMaxConnections);

    appendMetricHeader(
        out, "httpserver_emfile_backoffs_total", "Total EMFILE/ENFILE accept backoff events.", "counter");
    appendMetricSample(out, "httpserver_emfile_backoffs_total", snapshot.emfileBackoffs);

    appendMetricHeader(
        out, "httpserver_active_connections", "Current active connections.", "gauge");
    appendMetricSample(out, "httpserver_active_connections", snapshot.activeConnections);

    appendMetricHeader(
        out, "httpserver_outstanding_worker_tasks", "Current in-flight worker pool offload quota.", "gauge");
    appendMetricSample(out, "httpserver_outstanding_worker_tasks", snapshot.outstandingWorkerTasks);

    appendMetricHeader(
        out, "httpserver_active_sessions", "Current active server-side sessions.", "gauge");
    appendMetricSample(out, "httpserver_active_sessions", snapshot.activeSessions);

    appendMetricHeader(
        out, "httpserver_dropped_logs_total", "Total dropped log lines.", "counter");
    appendMetricSample(out, "httpserver_dropped_logs_total", snapshot.totalDroppedLogs);

    appendMetricHeader(
        out, "httpserver_uptime_ms", "Server uptime in milliseconds.", "gauge");
    appendMetricSample(out, "httpserver_uptime_ms", snapshot.uptimeMs);

    return out;
}

} // namespace httpserver
