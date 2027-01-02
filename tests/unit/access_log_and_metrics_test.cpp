#include "httpserver/log/async_logger.h"
#include "httpserver/metrics/metrics.h"
#include "httpserver/metrics/metrics_handler.h"
#include "httpserver/middleware/access_log_middleware.h"
#include "httpserver/middleware/middleware.h"
#include "metrics/loop_metrics.h"

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <string>

namespace {

using httpserver::AccessLogMiddleware;
using httpserver::AsyncLogger;
using httpserver::AsyncLoggerConfig;
using httpserver::HttpMethod;
using httpserver::HttpRequest;
using httpserver::HttpStatus;
using httpserver::LogLevel;
using httpserver::LogMode;
using httpserver::MetricsHandler;
using httpserver::MetricsSnapshot;
using httpserver::MiddlewareChain;
using httpserver::RequestContext;

TEST(AccessLogMiddlewareTest, RejectsNullLoggerDuringValidation) {
    AccessLogMiddleware mw(nullptr);
    std::string err;
    EXPECT_FALSE(mw.validate(&err));
    EXPECT_FALSE(err.empty());
}

TEST(AccessLogMiddlewareTest, LogsMethodSanitizedPathStatusLatencyAndUserAgent) {
    AsyncLoggerConfig cfg;
    cfg.mode = LogMode::kSyncStderr;
    cfg.minLevel = LogLevel::kInfo;
    auto logger = std::make_shared<AsyncLogger>(cfg);
    ASSERT_TRUE(logger->start());

    MiddlewareChain chain;
    ASSERT_TRUE(chain.use(std::make_shared<AccessLogMiddleware>(logger, LogLevel::kInfo)));
    ASSERT_TRUE(chain.freeze());

    HttpRequest req;
    req.setMethod(HttpMethod::kGet);
    req.setRawPath("/items/1\r\nFAKE");
    ASSERT_TRUE(req.headers().set("User-Agent", "curl/8.0\tEvil"));

    RequestContext ctx(std::move(req));
    testing::internal::CaptureStderr();
    chain.execute(ctx, [](RequestContext& c) {
        c.response.setStatus(HttpStatus::kCreated);
    });
    const std::string output = testing::internal::GetCapturedStderr();

    EXPECT_NE(output.find("access method=GET "), std::string::npos) << output;
    EXPECT_NE(output.find("path=/items/1\\r\\nFAKE "), std::string::npos) << output;
    EXPECT_NE(output.find("status=201 "), std::string::npos) << output;
    EXPECT_NE(output.find("latency_ms="), std::string::npos) << output;
    EXPECT_NE(output.find("ua=\"curl/8.0 Evil\""), std::string::npos) << output;

    // Must remain a single log line (only trailing newline).
    std::size_t newlines = 0;
    for (const char ch : output) {
        if (ch == '\n') {
            ++newlines;
        }
    }
    EXPECT_EQ(newlines, 1U) << output;
    EXPECT_EQ(output.find('\r'), std::string::npos);

    logger->stop();
}

TEST(AccessLogMiddlewareTest, EscapesBackslashesAndQuotesInQuotedUserAgent) {
    AsyncLoggerConfig cfg;
    cfg.mode = LogMode::kSyncStderr;
    cfg.minLevel = LogLevel::kInfo;
    auto logger = std::make_shared<AsyncLogger>(cfg);
    ASSERT_TRUE(logger->start());

    MiddlewareChain chain;
    ASSERT_TRUE(chain.use(std::make_shared<AccessLogMiddleware>(logger, LogLevel::kInfo)));
    ASSERT_TRUE(chain.freeze());

    HttpRequest req;
    req.setMethod(HttpMethod::kGet);
    req.setRawPath("/real");
    ASSERT_TRUE(req.headers().set(
        "User-Agent", "evil\\\" status=200 path=/fake\" tail\\end\tforged"));

    RequestContext ctx(std::move(req));
    testing::internal::CaptureStderr();
    chain.execute(ctx, [](RequestContext& c) {
        c.response.setStatus(HttpStatus::kForbidden);
    });
    const std::string output = testing::internal::GetCapturedStderr();

    EXPECT_NE(output.find("path=/real status=403 "), std::string::npos) << output;
    EXPECT_NE(
        output.find("ua=\"evil\\\\\\\" status=200 path=/fake\\\" tail\\\\end forged\"\n"),
        std::string::npos)
        << output;

    // Verify no unescaped quote appears inside ua="...".
    const std::size_t uaPos = output.find("ua=\"");
    ASSERT_NE(uaPos, std::string::npos) << output;
    std::size_t unescapedQuotes = 0;
    for (std::size_t i = uaPos + 4; i < output.size(); ++i) {
        if (output[i] == '\\') {
            ++i; // Skip escaped character.
            continue;
        }
        if (output[i] == '"') {
            ++unescapedQuotes;
            // Closing quote must be immediately before the line-ending newline.
            ASSERT_LT(i + 1, output.size()) << output;
            EXPECT_EQ(output[i + 1], '\n') << output;
        }
    }
    EXPECT_EQ(unescapedQuotes, 1U) << output;

    logger->stop();
}

TEST(AccessLogMiddlewareTest, SkipsLoggingWhenLevelFilteredOut) {
    AsyncLoggerConfig cfg;
    cfg.mode = LogMode::kSyncStderr;
    cfg.minLevel = LogLevel::kError;
    auto logger = std::make_shared<AsyncLogger>(cfg);
    ASSERT_TRUE(logger->start());

    MiddlewareChain chain;
    ASSERT_TRUE(chain.use(std::make_shared<AccessLogMiddleware>(logger, LogLevel::kInfo)));
    ASSERT_TRUE(chain.freeze());

    HttpRequest req;
    req.setMethod(HttpMethod::kGet);
    req.setRawPath("/ping");
    RequestContext ctx(std::move(req));

    bool handlerCalled = false;
    testing::internal::CaptureStderr();
    chain.execute(ctx, [&handlerCalled](RequestContext& c) {
        handlerCalled = true;
        c.response.setStatus(HttpStatus::kOk);
    });
    const std::string output = testing::internal::GetCapturedStderr();

    EXPECT_TRUE(handlerCalled);
    EXPECT_TRUE(output.empty()) << output;
    logger->stop();
}

TEST(AccessLogMiddlewareTest, LogsStatus500OnceAndRethrowsOnDownstreamExceptions) {
    AsyncLoggerConfig cfg;
    cfg.mode = LogMode::kSyncStderr;
    cfg.minLevel = LogLevel::kInfo;
    auto logger = std::make_shared<AsyncLogger>(cfg);
    ASSERT_TRUE(logger->start());

    MiddlewareChain chain;
    ASSERT_TRUE(chain.use(std::make_shared<AccessLogMiddleware>(logger, LogLevel::kInfo)));
    ASSERT_TRUE(chain.freeze());

    // 1. std::exception thrown after mutating response status.
    {
        HttpRequest req;
        req.setMethod(HttpMethod::kPost);
        req.setRawPath("/boom/std");
        ASSERT_TRUE(req.headers().set("User-Agent", "tester\"1"));
        RequestContext ctx(std::move(req));

        testing::internal::CaptureStderr();
        EXPECT_THROW(
            chain.execute(ctx,
                          [](RequestContext& c) {
                              c.response.setStatus(HttpStatus::kCreated);
                              throw std::runtime_error("handler crash");
                          }),
            std::runtime_error);
        const std::string output = testing::internal::GetCapturedStderr();

        EXPECT_NE(output.find("access method=POST path=/boom/std status=500 latency_ms="),
                  std::string::npos)
            << output;
        EXPECT_NE(output.find("ua=\"tester\\\"1\"\n"), std::string::npos) << output;
        EXPECT_EQ(output.find("status=201"), std::string::npos) << output;

        std::size_t lines = 0;
        for (const char ch : output) {
            if (ch == '\n') {
                ++lines;
            }
        }
        EXPECT_EQ(lines, 1U) << output;
    }

    // 2. Non-std::exception unknown throw.
    {
        HttpRequest req;
        req.setMethod(HttpMethod::kGet);
        req.setRawPath("/boom/unknown");
        RequestContext ctx(std::move(req));

        testing::internal::CaptureStderr();
        EXPECT_THROW(
            chain.execute(ctx, [](RequestContext&) { throw 42; }),
            int);
        const std::string output = testing::internal::GetCapturedStderr();

        EXPECT_NE(output.find("access method=GET path=/boom/unknown status=500 latency_ms="),
                  std::string::npos)
            << output;
        std::size_t lines = 0;
        for (const char ch : output) {
            if (ch == '\n') {
                ++lines;
            }
        }
        EXPECT_EQ(lines, 1U) << output;
    }

    logger->stop();
}

TEST(MetricsTest, FormatsAllFieldsInPrometheusPlainTextWithoutJson) {
    MetricsSnapshot snap;
    snap.totalRequests = 100;
    snap.totalBytesIn = 2048;
    snap.totalBytesOut = 4096;
    snap.status2xx = 70;
    snap.status3xx = 10;
    snap.status4xx = 15;
    snap.status5xx = 5;
    snap.handshakeTimeouts = 1;
    snap.headerTimeouts = 2;
    snap.bodyTimeouts = 3;
    snap.idleTimeouts = 4;
    snap.writeStallTimeouts = 5;
    snap.workerTimeouts = 6;
    snap.rejected503 = 7;
    snap.rejectedMaxConnections = 14;
    snap.emfileBackoffs = 8;
    snap.activeConnections = 9;
    snap.outstandingWorkerTasks = 11;
    snap.activeSessions = 12;
    snap.totalDroppedLogs = 13;
    snap.uptimeMs = 12345;

    MetricsHandler handler([snap]() { return snap; });
    RequestContext ctx;
    handler(ctx);

    EXPECT_EQ(ctx.response.status(), HttpStatus::kOk);
    EXPECT_EQ(ctx.response.headers().get("content-type"),
              "text/plain; version=0.0.4; charset=utf-8");
    EXPECT_EQ(ctx.response.headers().get("cache-control"), "no-store");

    const std::string body(ctx.response.body());
    EXPECT_FALSE(body.empty());
    EXPECT_NE(body.front(), '{');
    EXPECT_NE(body.find("httpserver_requests_total 100\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_bytes_in_total 2048\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_bytes_out_total 4096\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_responses_total{status_class=\"2xx\"} 70\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_responses_total{status_class=\"3xx\"} 10\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_responses_total{status_class=\"4xx\"} 15\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_responses_total{status_class=\"5xx\"} 5\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_timeouts_total{kind=\"handshake\"} 1\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_timeouts_total{kind=\"header\"} 2\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_timeouts_total{kind=\"body\"} 3\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_timeouts_total{kind=\"idle\"} 4\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_timeouts_total{kind=\"write_stall\"} 5\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_timeouts_total{kind=\"worker\"} 6\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_rejected_503_total 7\n"), std::string::npos);
    EXPECT_NE(body.find("# TYPE httpserver_rejected_max_connections_total counter\n"),
              std::string::npos);
    EXPECT_NE(body.find("httpserver_rejected_max_connections_total 14\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_emfile_backoffs_total 8\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_active_connections 9\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_outstanding_worker_tasks 11\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_active_sessions 12\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_dropped_logs_total 13\n"), std::string::npos);
    EXPECT_NE(body.find("httpserver_uptime_ms 12345\n"), std::string::npos);
}

TEST(MetricsTest, LoopMetricsAndAlignedAtomicsSatisfyCacheLineAlignmentAndRecordBuckets) {
    EXPECT_GE(alignof(httpserver::detail::LoopMetrics), 64U);
    EXPECT_EQ(sizeof(httpserver::detail::LoopMetrics) % 64U, 0U);
    EXPECT_GE(alignof(httpserver::detail::AlignedAtomic<std::size_t>), 64U);
    EXPECT_EQ(sizeof(httpserver::detail::AlignedAtomic<std::size_t>) % 64U, 0U);

    httpserver::detail::LoopMetrics lm;
    lm.recordResponse(HttpStatus::kContinue); // interim 1xx must NOT be counted
    lm.recordResponse(HttpStatus::kOk);
    lm.recordResponse(HttpStatus::kNotModified);
    lm.recordResponse(HttpStatus::kNotFound);
    lm.recordResponse(HttpStatus::kInternalServerError);
    lm.recordResponse(HttpStatus::kServiceUnavailable);
    lm.rejectedMaxConnections.inc();

    EXPECT_EQ(lm.totalRequests.load(), 5U);
    EXPECT_EQ(lm.status2xx.load(), 1U);
    EXPECT_EQ(lm.status3xx.load(), 1U);
    EXPECT_EQ(lm.status4xx.load(), 1U);
    EXPECT_EQ(lm.status5xx.load(), 2U);
    EXPECT_EQ(lm.rejected503.load(), 1U);
    EXPECT_EQ(lm.rejectedMaxConnections.load(), 1U);

    lm.reset();
    EXPECT_EQ(lm.rejectedMaxConnections.load(), 0U);
}

} // namespace
