#include "httpserver/metrics/metrics_handler.h"

#include "httpserver/http/http_types.h"
#include "httpserver/net/server.h"

#include <utility>

namespace httpserver {

MetricsHandler::MetricsHandler(const Server& server)
    : provider_([&server]() { return server.metricsSnapshot(); }) {}

MetricsHandler::MetricsHandler(SnapshotProvider provider)
    : provider_(std::move(provider)) {}

void MetricsHandler::operator()(RequestContext& ctx) const {
    if (!provider_) {
        ctx.response.setStatus(HttpStatus::kInternalServerError);
        ctx.response.setBody("Metrics provider unavailable");
        return;
    }

    const MetricsSnapshot snapshot = provider_();
    ctx.response.setStatus(HttpStatus::kOk);
    (void)ctx.response.setHeader("Content-Type", kPrometheusContentType);
    (void)ctx.response.setHeader("Cache-Control", "no-store");
    ctx.response.setBody(formatPrometheusMetrics(snapshot));
}

} // namespace httpserver
