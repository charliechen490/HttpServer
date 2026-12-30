#pragma once

#include "httpserver/http/request_context.h"
#include "httpserver/metrics/metrics.h"

#include <functional>
#include <string_view>

namespace httpserver {

class Server;

inline constexpr std::string_view kPrometheusContentType =
    "text/plain; version=0.0.4; charset=utf-8";

// Optional zero-JSON-dependency handler exposing Prometheus plain-text metrics.
class MetricsHandler {
public:
    using SnapshotProvider = std::function<MetricsSnapshot()>;

    explicit MetricsHandler(const Server& server);
    explicit MetricsHandler(SnapshotProvider provider);

    void operator()(RequestContext& ctx) const;

private:
    SnapshotProvider provider_;
};

} // namespace httpserver
