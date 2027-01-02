#include "httpserver/http/request_context.h"
#include "httpserver/log/async_logger.h"
#include "httpserver/middleware/access_log_middleware.h"
#include "httpserver/middleware/middleware.h"
#include "httpserver/router/router.h"
#include "httpserver/transport/tls_config.h"
#include "httpserver/transport/tls_context.h"
#include "httpserver/transport/transport.h"
#include "metrics/loop_metrics.h"
#include "net/connection.h"
#include "net/epoll_poller.h"
#include "net/shared_server_state.h"
#include "tls_test_helpers.h"
#include "unit/fake_connection_host.h"

#include <gtest/gtest.h>

#include <cerrno>
#include <chrono>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>

namespace {

using httpserver::ConnId;
using httpserver::ExecMode;
using httpserver::HttpMethod;
using httpserver::HttpStatus;
using httpserver::kFirstConnId;
using httpserver::MiddlewareChain;
using httpserver::PlainTransport;
using httpserver::RequestContext;
using httpserver::Router;
using httpserver::ServerConfig;
using httpserver::TlsConfig;
using httpserver::TlsContext;
using httpserver::TlsTransportLimits;
using httpserver::TlsVersion;
using httpserver::detail::Connection;
using httpserver::detail::kEventErr;
using httpserver::detail::kEventRdHup;
using httpserver::detail::kEventRead;
using httpserver::detail::kEventWrite;
using httpserver::detail::LoopMetrics;
using httpserver::detail::OffloadQuotaLease;
using httpserver::detail::SharedServerState;
using httpserver::detail::WorkerResult;
using httpserver::test_util::FakeConnectionHost;
using httpserver::test_util::MemoryBioTlsClient;
using httpserver::test_util::TempTlsCertFiles;

constexpr std::uint32_t kInitialEvents = kEventRead | kEventRdHup;

class ConnectionHarnessBase {
public:
    explicit ConnectionHarnessBase(ServerConfig cfg = ServerConfig{})
        : config(std::move(cfg)) {}

    ServerConfig config;
    Router router;
    MiddlewareChain middleware;
    LoopMetrics metrics;
    FakeConnectionHost* host = nullptr;
    std::unique_ptr<Connection> conn;

protected:
    void initWithTransport(std::unique_ptr<httpserver::Transport> transport, ConnId id) {
        router.freeze();
        ASSERT_TRUE(middleware.freeze());
        auto hostPtr = std::make_unique<FakeConnectionHost>(kInitialEvents);
        host = hostPtr.get();
        conn = std::make_unique<Connection>(
            id,
            std::move(hostPtr),
            std::move(transport),
            kInitialEvents,
            config,
            router,
            middleware,
            metrics);
        host->bindCloseHandler([c = conn.get()]() noexcept {
            c->markClosedAndCloseWire();
        });
    }
};

class PlainConnectionHarness : public ConnectionHarnessBase {
public:
    using ConnectionHarnessBase::ConnectionHarnessBase;

    void init(ConnId id = kFirstConnId) {
        initWithTransport(std::make_unique<PlainTransport>(), id);
    }
};

class TlsConnectionHarness : public ConnectionHarnessBase {
public:
    explicit TlsConnectionHarness(ServerConfig cfg = ServerConfig{},
                                  std::optional<TlsVersion> maxVersion = std::nullopt)
        : ConnectionHarnessBase(std::move(cfg)), maxProtocolVersion(maxVersion) {}

    void init(const TempTlsCertFiles& certs,
              ConnId id = kFirstConnId,
              const TlsTransportLimits& limits = {}) {
        ASSERT_TRUE(certs.valid());
        TlsConfig tlsCfg;
        tlsCfg.certChainFile = certs.certPath();
        tlsCfg.privateKeyFile = certs.keyPath();
        tlsCfg.maxProtocolVersion = maxProtocolVersion;
        std::string err;
        tlsCtx = TlsContext::create(tlsCfg, &err);
        ASSERT_NE(tlsCtx, nullptr) << err;

        initWithTransport(tlsCtx->createTransport(limits), id);
    }

    // Drives a real OpenSSL MemoryBioTlsClient <-> Connection(TlsTransport) handshake
    // purely in memory without sockets or threads.
    void completeHandshake(MemoryBioTlsClient& client, int maxRounds = 16) {
        for (int i = 0; i < maxRounds; ++i) {
            if (!client.isHandshakeComplete()) {
                (void)client.stepHandshake();
            }
            const std::string c2s = client.drainWire();
            if (!c2s.empty()) {
                host->pushInbound(c2s);
                conn->handleEvent(kEventRead);
                ASSERT_FALSE(conn->isClosed());
            }
            while (host->consumeContinuation()) {
                conn->handleContinuation();
                ASSERT_FALSE(conn->isClosed());
            }
            if ((host->interestEvents() & kEventWrite) != 0) {
                conn->handleEvent(kEventWrite);
                ASSERT_FALSE(conn->isClosed());
            }
            const std::string s2c = host->takeOutbound();
            if (!s2c.empty()) {
                client.feedWire(s2c);
            }
            if (!client.isHandshakeComplete()) {
                (void)client.stepHandshake();
            }
            if (client.isHandshakeComplete() && c2s.empty() && s2c.empty()) {
                const std::string trailing = client.drainWire();
                if (trailing.empty()) {
                    return;
                }
                host->pushInbound(trailing);
                conn->handleEvent(kEventRead);
                ASSERT_FALSE(conn->isClosed());
            }
        }
        FAIL() << "TLS handshake did not complete within max rounds";
    }

    // Feeds any pending client->server TLS bytes into Connection and returns
    // any decrypted server->client plaintext received by the client.
    std::string exchangeAndRead(MemoryBioTlsClient& client, int maxRounds = 8) {
        std::string plain;
        for (int i = 0; i < maxRounds; ++i) {
            const std::string c2s = client.drainWire();
            if (!c2s.empty()) {
                host->pushInbound(c2s);
                conn->handleEvent(kEventRead);
            }
            while (!conn->isClosed() && host->consumeContinuation()) {
                conn->handleContinuation();
            }
            const std::string s2c = host->takeOutbound();
            if (!s2c.empty()) {
                client.feedWire(s2c);
                plain += client.readPlaintext();
            }
            if (c2s.empty() && s2c.empty()) {
                break;
            }
        }
        return plain;
    }

    std::optional<TlsVersion> maxProtocolVersion;
    std::shared_ptr<const TlsContext> tlsCtx;
};

OffloadQuotaLease acquireTestQuotaLease(const std::shared_ptr<SharedServerState>& sharedState) {
    sharedState->outstandingWorkerTasks.value.fetch_add(1, std::memory_order_acq_rel);
    return OffloadQuotaLease(sharedState);
}

void fireDueTimer(FakeConnectionHost& host, Connection& conn) {
    ASSERT_TRUE(host.popDueTimer());
    conn.onTimerExpired(host.now());
}

const TempTlsCertFiles& sharedTestCerts() {
    static const TempTlsCertFiles certs;
    return certs;
}

TEST(ConnectionUnitTest, PlainKeepAliveRoundTripAndGracefulClose) {
    PlainConnectionHarness h;
    h.config.idleTimeout = std::chrono::milliseconds(5000);
    h.config.shutdownTimeout = std::chrono::milliseconds(2000);
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/ping", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("pong");
    }));
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kPost, "/echo", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody(std::string(ctx.request.body()));
    }));
    h.init();

    const auto t0 = h.host->now();
    h.conn->start();
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.idleTimeout);
    EXPECT_EQ(h.conn->epollEvents(), kInitialEvents);

    // 1. First Keep-Alive request.
    h.host->advance(std::chrono::milliseconds(500));
    h.host->pushInbound("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);

    const std::string resp1 = h.host->takeOutbound();
    EXPECT_NE(resp1.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(resp1.find("connection: keep-alive\r\n"), std::string::npos);
    EXPECT_NE(resp1.find("\r\n\r\npong"), std::string::npos);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_FALSE(h.host->writeShutdown());
    EXPECT_FALSE(h.host->wireClosed());
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), h.host->now() + h.config.idleTimeout);

    // 2. Second request requests Connection: close -> enters kClosing after output drains.
    h.host->advance(std::chrono::milliseconds(100));
    h.host->pushInbound(
        "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n"
        "Connection: close\r\n\r\nhello");
    h.conn->handleEvent(kEventRead);

    const std::string resp2 = h.host->takeOutbound();
    EXPECT_NE(resp2.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(resp2.find("connection: close\r\n"), std::string::npos);
    EXPECT_NE(resp2.find("\r\n\r\nhello"), std::string::npos);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_TRUE(h.host->writeShutdown());
    EXPECT_EQ(h.host->interestEvents(), kEventRead | kEventRdHup);
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), h.host->now() + h.config.shutdownTimeout);

    // 3. Trailing peer bytes in kClosing take zero-copy discardWire() path until EOF.
    h.host->pushInbound("trailing-bytes");
    h.conn->handleEvent(kEventRead);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_GE(h.host->discardWireCalls(), 1U);
    EXPECT_EQ(h.host->totalDiscardedBytes(), 14U);

    h.host->pushInboundEof();
    h.conn->handleEvent(kEventRead | kEventRdHup);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_TRUE(h.host->closeRequested());
    EXPECT_TRUE(h.host->wireClosed());
    EXPECT_FALSE(h.host->activeTimer().has_value());
    EXPECT_EQ(h.metrics.status2xx.load(), 2U);
}

TEST(ConnectionUnitTest, ClosePathsReleaseWireAndAreIdempotent) {
    PlainConnectionHarness h;
    h.init();
    h.conn->start();
    ASSERT_TRUE(h.host->activeTimer().has_value());

    h.conn->handleEvent(kEventErr);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_EQ(h.host->closeRequestCalls(), 1U);
    EXPECT_EQ(h.host->closeWireCalls(), 1U);
    EXPECT_FALSE(h.host->activeTimer().has_value());

    const std::size_t setCallsAfterClose = h.host->setTimerCalls();
    const std::size_t cancelCallsAfterClose = h.host->cancelTimerCalls();

    // Subsequent events, closeNow(), and timer callbacks are strict no-ops.
    h.conn->closeNow();
    h.conn->handleEvent(kEventRead | kEventWrite);
    h.conn->onTimerExpired(h.host->now());
    EXPECT_EQ(h.host->closeRequestCalls(), 1U);
    EXPECT_EQ(h.host->closeWireCalls(), 1U);
    EXPECT_EQ(h.host->setTimerCalls(), setCallsAfterClose);
    EXPECT_EQ(h.host->cancelTimerCalls(), cancelCallsAfterClose);
}

TEST(ConnectionUnitTest, WriteBackpressureResumeAndWriteErrorClose) {
    PlainConnectionHarness h;
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/data", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("0123456789abcdef");
    }));
    h.init();
    h.conn->start();

    // Block writes so the response queues and enables kEventWrite.
    h.host->setBlockWrites(true);
    h.host->pushInbound("GET /data HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_TRUE(h.host->outboundView().empty());
    EXPECT_NE(h.host->interestEvents() & kEventWrite, 0U);
    EXPECT_GT(h.conn->totalOutboundPending(), 0U);

    // Unblock with small per-call write cap and drive kEventWrite to completion.
    h.host->setBlockWrites(false);
    h.host->setMaxBytesPerWriteCall(12);
    h.conn->handleEvent(kEventWrite);
    EXPECT_EQ(h.conn->totalOutboundPending(), 0U);
    EXPECT_EQ(h.host->interestEvents() & kEventWrite, 0U);
    const std::string resp = h.host->takeOutbound();
    EXPECT_NE(resp.find("\r\n\r\n0123456789abcdef"), std::string::npos);

    // Write error immediately closes connection and releases wire.
    h.host->setNextWriteError(EPIPE);
    h.host->pushInbound("GET /data HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_TRUE(h.host->wireClosed());
}

TEST(ConnectionUnitTest, InterestUpdateFailureClosesSynchronously) {
    PlainConnectionHarness h;
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/slow-write", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("payload");
    }));
    h.init();
    h.conn->start();

    h.host->setBlockWrites(true);
    h.host->setFailNextInterestUpdate(true);
    h.host->pushInbound("GET /slow-write HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);

    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_TRUE(h.host->closeRequested());
    EXPECT_TRUE(h.host->wireClosed());
}

TEST(ConnectionUnitTest, WorkerSubmissionSeamAndCloseCancelsInFlightTask) {
    PlainConnectionHarness h;
    ASSERT_TRUE(h.router.addRoute(
        HttpMethod::kGet,
        "/compute",
        [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("done");
        },
        ExecMode::kWorkerPool));
    h.init(42);
    h.conn->start();

    // 1. When host rejects worker submission, Connection replies 503 and closes gracefully.
    h.host->setWorkerSubmissionEnabled(false);
    h.host->pushInbound("GET /compute HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_EQ(h.host->workerSubmitAttempts(), 1U);
    EXPECT_TRUE(h.host->submittedTasks().empty());
    const std::string errResp = h.host->takeOutbound();
    EXPECT_NE(errResp.find("HTTP/1.1 503 Service Unavailable\r\n"), std::string::npos);
    EXPECT_TRUE(h.host->writeShutdown());

    // 2. When host accepts worker submission, Connection leaves originLoop null
    // and step-4 close cancels the in-flight cooperative token.
    PlainConnectionHarness h2;
    ASSERT_TRUE(h2.router.addRoute(
        HttpMethod::kGet,
        "/compute",
        [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("done");
        },
        ExecMode::kWorkerPool));
    h2.init(99);
    h2.conn->start();
    h2.host->setWorkerSubmissionEnabled(true);
    h2.host->pushInbound("GET /compute HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h2.conn->handleEvent(kEventRead);

    ASSERT_EQ(h2.host->submittedTasks().size(), 1U);
    const auto& task = h2.host->submittedTasks().front();
    EXPECT_EQ(task.originLoop, nullptr);
    EXPECT_EQ(task.connId, 99U);
    EXPECT_EQ(task.requestSeq, 1U);
    ASSERT_NE(task.cancelToken, nullptr);
    EXPECT_FALSE(task.cancelToken->load());

    h2.conn->closeNow();
    EXPECT_TRUE(h2.conn->isClosed());
    EXPECT_TRUE(h2.host->wireClosed());
    EXPECT_TRUE(task.cancelToken->load());
}

TEST(ConnectionUnitTest, SyncTimerShortCircuitsWhenDeadlineUnchanged) {
    PlainConnectionHarness h;
    h.config.idleTimeout = std::chrono::milliseconds(60000);
    h.config.headerTimeout = std::chrono::milliseconds(10000);
    h.init();

    const auto t0 = h.host->now();
    h.conn->start();
    EXPECT_EQ(h.host->setTimerCalls(), 1U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.idleTimeout);

    // First partial header chunk anchors headerDeadline at t1 + 10s.
    h.host->advance(std::chrono::milliseconds(1000));
    const auto expectedHeaderDeadline = h.host->now() + h.config.headerTimeout;
    h.host->pushInbound("GET /pi");
    h.conn->handleEvent(kEventRead);
    EXPECT_EQ(h.host->setTimerCalls(), 2U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), expectedHeaderDeadline);

    // Subsequent partial header chunks do not change the active deadline:
    // syncTimer() must short-circuit without redundant host->setTimer() calls.
    h.host->advance(std::chrono::milliseconds(1000));
    h.host->pushInbound("ng ");
    h.conn->handleEvent(kEventRead);
    EXPECT_EQ(h.host->setTimerCalls(), 2U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);

    h.host->advance(std::chrono::milliseconds(1000));
    h.host->pushInbound("HTTP/1.1\r\nHost: localhost\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_EQ(h.host->setTimerCalls(), 2U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);
}

TEST(ConnectionUnitTest, SyncTimerShortCircuitsWhenNoDeadlinesAreConfigured) {
    PlainConnectionHarness h;
    h.config.handshakeTimeout = std::chrono::milliseconds(0);
    h.config.headerTimeout = std::chrono::milliseconds(0);
    h.config.bodyTimeout = std::chrono::milliseconds(0);
    h.config.idleTimeout = std::chrono::milliseconds(0);
    h.config.writeStallTimeout = std::chrono::milliseconds(0);
    h.config.shutdownTimeout = std::chrono::milliseconds(0);
    h.config.workerTimeout = std::chrono::milliseconds(0);
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/ping", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("ok");
    }));
    h.init();

    h.conn->start();
    EXPECT_EQ(h.host->setTimerCalls(), 0U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);

    h.host->pushInbound("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_EQ(h.host->setTimerCalls(), 0U);
    EXPECT_EQ(h.host->cancelTimerCalls(), 0U);
}

TEST(ConnectionUnitTest, TimerExpiryClearsCacheSoReArmingSameDeadlineIsNotSkipped) {
    // 1. Spurious/early expiry: host popped timer, Connection must re-arm the exact same deadline.
    {
        PlainConnectionHarness h;
        h.config.idleTimeout = std::chrono::milliseconds(5000);
        h.init();

        const auto t0 = h.host->now();
        h.conn->start();
        EXPECT_EQ(h.host->setTimerCalls(), 1U);
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.idleTimeout);

        h.host->advance(std::chrono::milliseconds(2000));
        h.host->clearActiveTimerForSpuriousExpiry();
        h.conn->onTimerExpired(h.host->now());

        EXPECT_FALSE(h.conn->isClosed());
        EXPECT_EQ(h.host->setTimerCalls(), 2U);
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.idleTimeout);
    }

    // 2. Real header timeout whose anchored closeDeadline equals the expired headerDeadline.
    {
        PlainConnectionHarness h;
        h.config.headerTimeout = std::chrono::milliseconds(5000);
        h.config.shutdownTimeout = std::chrono::milliseconds(0);
        h.config.writeStallTimeout = std::chrono::milliseconds(0);
        h.init();

        h.conn->start();
        const auto headerDeadline = h.host->now() + h.config.headerTimeout;
        h.host->pushInbound("GET /incomplete");
        h.conn->handleEvent(kEventRead);
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), headerDeadline);
        const std::size_t callsBeforeExpiry = h.host->setTimerCalls();

        // Zero shutdownTimeout anchors closeDeadline to headerDeadline; block writes so 408 stays
        // in kDrainingOutput and syncTimer() computes earliest == closeDeadline == headerDeadline.
        h.host->setBlockWrites(true);
        h.host->setNow(headerDeadline);
        ASSERT_TRUE(h.host->popDueTimer());
        h.conn->onTimerExpired(h.host->now());

        EXPECT_FALSE(h.conn->isClosed());
        EXPECT_EQ(h.host->setTimerCalls(), callsBeforeExpiry + 1U);
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), headerDeadline);
    }
}

TEST(ConnectionUnitTest, PipelinedRequestsExceedingRoundCapScheduleContinuation) {
    PlainConnectionHarness h;
    std::size_t handledCount = 0;
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/step", [&](RequestContext& ctx) {
        ++handledCount;
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("ok");
    }));
    h.init();
    h.conn->start();

    std::string pipelined;
    for (int i = 0; i < 18; ++i) {
        pipelined += "GET /step HTTP/1.1\r\nHost: localhost\r\n\r\n";
    }
    h.host->pushInbound(pipelined);
    h.conn->handleEvent(kEventRead);

    EXPECT_EQ(handledCount, 16U);
    EXPECT_TRUE(h.host->continuationPending());
    EXPECT_EQ(h.host->scheduleContinuationCalls(), 1U);

    ASSERT_TRUE(h.host->consumeContinuation());
    h.conn->handleContinuation();
    EXPECT_EQ(handledCount, 18U);
    EXPECT_FALSE(h.host->continuationPending());
}

// --- Timeout Activation, Priority Merging & Expiry ---

TEST(ConnectionUnitTest, HandshakeTimeoutArmsExpiresAndClearsOnCompletion) {
    // 1. Handshake timeout fires before completion.
    {
        TlsConnectionHarness h;
        h.config.handshakeTimeout = std::chrono::milliseconds(1500);
        h.config.idleTimeout = std::chrono::milliseconds(60000);
        h.init(sharedTestCerts());

        const auto t0 = h.host->now();
        h.conn->start();
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.handshakeTimeout);

        h.host->advance(std::chrono::milliseconds(1499));
        EXPECT_FALSE(h.host->popDueTimer());
        EXPECT_FALSE(h.conn->isClosed());

        h.host->advance(std::chrono::milliseconds(1));
        fireDueTimer(*h.host, *h.conn);
        EXPECT_TRUE(h.conn->isClosed());
        EXPECT_EQ(h.metrics.handshakeTimeouts.load(), 1U);
    }

    // 2. Completing TLS handshake clears handshakeDeadline and switches to idleDeadline.
    {
        TlsConnectionHarness h;
        h.config.handshakeTimeout = std::chrono::milliseconds(1500);
        h.config.idleTimeout = std::chrono::milliseconds(30000);
        h.init(sharedTestCerts());
        h.conn->start();

        MemoryBioTlsClient client;
        ASSERT_TRUE(client.valid());
        h.host->advance(std::chrono::milliseconds(200));
        const auto completedAt = h.host->now();
        h.completeHandshake(client);

        EXPECT_FALSE(h.conn->isClosed());
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), completedAt + h.config.idleTimeout);
        EXPECT_EQ(h.metrics.handshakeTimeouts.load(), 0U);
    }
}

TEST(ConnectionUnitTest, HeaderTimeoutSends408AndClosesGracefully) {
    PlainConnectionHarness h;
    h.config.headerTimeout = std::chrono::milliseconds(2000);
    h.config.idleTimeout = std::chrono::milliseconds(60000);
    h.config.shutdownTimeout = std::chrono::milliseconds(3000);
    h.init();
    h.conn->start();

    h.host->advance(std::chrono::milliseconds(500));
    const auto expectedHeader = h.host->now() + h.config.headerTimeout;
    h.host->pushInbound("GET /slow HTTP/1.1\r\nHost: localhost\r\n");
    h.conn->handleEvent(kEventRead);
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), expectedHeader);

    h.host->setNow(expectedHeader);
    fireDueTimer(*h.host, *h.conn);
    EXPECT_EQ(h.metrics.headerTimeouts.load(), 1U);
    const std::string resp = h.host->takeOutbound();
    EXPECT_NE(resp.find("HTTP/1.1 408 Request Timeout\r\n"), std::string::npos);
    EXPECT_NE(resp.find("connection: close\r\n"), std::string::npos);
    EXPECT_TRUE(h.host->writeShutdown());
    EXPECT_FALSE(h.conn->isClosed());
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), expectedHeader + h.config.shutdownTimeout);
}

TEST(ConnectionUnitTest, BodyTimeoutTransitionsFromHeaderTimeoutAndSends408) {
    PlainConnectionHarness h;
    h.config.headerTimeout = std::chrono::milliseconds(2000);
    h.config.bodyTimeout = std::chrono::milliseconds(4000);
    h.config.idleTimeout = std::chrono::milliseconds(60000);
    h.config.shutdownTimeout = std::chrono::milliseconds(3000);
    h.init();
    h.conn->start();

    // Send complete headers with Content-Length: 10 and only 3 bytes of body.
    h.host->advance(std::chrono::milliseconds(300));
    const auto expectedBody = h.host->now() + h.config.bodyTimeout;
    h.host->pushInbound(
        "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n\r\nabc");
    h.conn->handleEvent(kEventRead);

    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), expectedBody);

    // Passing headerTimeout duration must not fire; bodyTimeout governs now.
    h.host->advance(h.config.headerTimeout);
    EXPECT_FALSE(h.host->popDueTimer());
    EXPECT_FALSE(h.conn->isClosed());

    h.host->setNow(expectedBody);
    fireDueTimer(*h.host, *h.conn);
    EXPECT_EQ(h.metrics.bodyTimeouts.load(), 1U);
    EXPECT_EQ(h.metrics.headerTimeouts.load(), 0U);
    const std::string resp = h.host->takeOutbound();
    EXPECT_NE(resp.find("HTTP/1.1 408 Request Timeout\r\n"), std::string::npos);
    EXPECT_TRUE(h.host->writeShutdown());
}

TEST(ConnectionUnitTest, IdleTimeoutExpiresAndClosesImmediately) {
    PlainConnectionHarness h;
    h.config.idleTimeout = std::chrono::milliseconds(5000);
    h.init();
    const auto t0 = h.host->now();
    h.conn->start();

    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.idleTimeout);

    h.host->setNow(t0 + h.config.idleTimeout);
    fireDueTimer(*h.host, *h.conn);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_EQ(h.metrics.idleTimeouts.load(), 1U);
    EXPECT_TRUE(h.host->outboundView().empty());
}

TEST(ConnectionUnitTest, IdleTimeoutWaitsForOutboundDrainBeforeArming) {
    PlainConnectionHarness h;
    h.config.idleTimeout = std::chrono::milliseconds(500);
    h.config.writeStallTimeout = std::chrono::milliseconds(5000);
    h.config.perRoundWriteBudget = 64;
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/blob", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody(std::string(256, 'S'));
    }));
    h.init();
    h.conn->start();

    const auto tReq = h.host->now();
    h.host->pushInbound("GET /blob HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    ASSERT_GT(h.conn->totalOutboundPending(), 0U);
    // Outbound drain suppresses idleTimeout (500ms); writeStallTimeout (5000ms) governs.
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), tReq + h.config.writeStallTimeout);

    // Advance well past idleTimeout while making slow outbound progress.
    while (h.conn->totalOutboundPending() > 0) {
        h.host->advance(std::chrono::milliseconds(600));
        EXPECT_FALSE(h.host->popDueTimer());
        EXPECT_FALSE(h.conn->isClosed());
        h.conn->handleEvent(kEventWrite);
    }

    EXPECT_EQ(h.metrics.idleTimeouts.load(), 0U);
    const std::string resp = h.host->takeOutbound();
    EXPECT_NE(resp.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(resp.find(std::string(256, 'S')), std::string::npos);

    // Once outbound reaches 0, idleTimeout arms from the drain completion timestamp.
    const auto drainedAt = h.host->now();
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), drainedAt + h.config.idleTimeout);

    h.host->setNow(drainedAt + h.config.idleTimeout);
    fireDueTimer(*h.host, *h.conn);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_EQ(h.metrics.idleTimeouts.load(), 1U);
}

TEST(ConnectionUnitTest, WriteStallTimeoutSlidesOnProgressDoesNotResetOnAppendAndExpires) {
    PlainConnectionHarness h;
    h.config.idleTimeout = std::chrono::milliseconds(60000);
    h.config.writeStallTimeout = std::chrono::milliseconds(3000);
    h.config.perRoundWriteBudget = 5;
    h.init();
    h.conn->start();

    // First send queues because writes are blocked -> arms writeStallDeadline.
    const auto t0 = h.host->now();
    h.host->setBlockWrites(true);
    ASSERT_TRUE(h.conn->send("first-chunk-0123456789"));
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.writeStallTimeout);

    // Appending while outbound queue is non-empty must NOT reset writeStallDeadline.
    h.host->advance(std::chrono::milliseconds(1000));
    ASSERT_TRUE(h.conn->send("second-chunk-0123456789"));
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), t0 + h.config.writeStallTimeout);

    // Partial write progress (capped to 5 bytes by perRoundWriteBudget) slides
    // writeStallDeadline forward to tProgress + writeStallTimeout.
    h.host->advance(std::chrono::milliseconds(1000));
    const auto tProgress = h.host->now();
    h.host->setBlockWrites(false);
    h.conn->handleEvent(kEventWrite);
    EXPECT_EQ(h.host->outboundView().size(), 5U);
    EXPECT_GT(h.conn->totalOutboundPending(), 0U);
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), tProgress + h.config.writeStallTimeout);

    // Stalling after progress expires at the slid deadline (not the original t0 deadline).
    h.host->setBlockWrites(true);
    h.host->setNow(t0 + h.config.writeStallTimeout);
    EXPECT_FALSE(h.host->popDueTimer());
    EXPECT_FALSE(h.conn->isClosed());

    h.host->setNow(tProgress + h.config.writeStallTimeout);
    fireDueTimer(*h.host, *h.conn);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_EQ(h.metrics.writeStallTimeouts.load(), 1U);
}

TEST(ConnectionUnitTest, CloseDeadlineExpiresInClosingState) {
    PlainConnectionHarness h;
    h.config.shutdownTimeout = std::chrono::milliseconds(2500);
    h.init();
    h.conn->start();

    h.host->pushInbound("GET /unknown HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_TRUE(h.host->writeShutdown());

    const auto closeAt = h.host->now() + h.config.shutdownTimeout;
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), closeAt);

    h.host->setNow(closeAt);
    fireDueTimer(*h.host, *h.conn);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_TRUE(h.host->wireClosed());
}

TEST(ConnectionUnitTest, TimerPriorityMergingAlwaysArmsEarliestDeadline) {
    PlainConnectionHarness h;
    h.config.idleTimeout = std::chrono::milliseconds(60000);
    h.config.headerTimeout = std::chrono::milliseconds(10000);
    h.config.writeStallTimeout = std::chrono::milliseconds(2000);
    h.config.bodyTimeout = std::chrono::milliseconds(500);
    h.init();
    h.conn->start();

    // Queue a blocked write -> writeStallDeadline at t0 + 2000ms.
    const auto t0 = h.host->now();
    h.host->setBlockWrites(true);
    ASSERT_TRUE(h.conn->send("blocked"));
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), t0 + std::chrono::milliseconds(2000));

    // Partial header arrives (headerTimeout = 10s > writeStall = 2s):
    // active timer must remain writeStallDeadline.
    h.host->advance(std::chrono::milliseconds(100));
    h.host->pushInbound("GET /x HTTP/1.1\r\nHost: localhost\r\n");
    h.conn->handleEvent(kEventRead);
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), t0 + std::chrono::milliseconds(2000));

    // Body phase starts (bodyTimeout = 500ms < remaining writeStall 1900ms):
    // active timer must tighten to bodyDeadline (t0 + 600ms).
    h.host->pushInbound("Content-Length: 10\r\n\r\na");
    h.conn->handleEvent(kEventRead);
    ASSERT_TRUE(h.host->activeTimer().has_value());
    EXPECT_EQ(*h.host->activeTimer(), t0 + std::chrono::milliseconds(600));
}

// --- Backpressure & Per-Round Budgets ---

TEST(ConnectionUnitTest, InboundHighLowWaterMarkHysteresisAndSoftHighWaterNoDeadlock) {
    // 1. High water pauses read when worker is in-flight (no input needed to progress),
    // and completing the worker drains buffered bytes and resumes read interest.
    {
        PlainConnectionHarness h;
        h.config.readHighWaterMark = 100;
        h.config.readLowWaterMark = 50;
        h.config.perRoundReadBudget = 4096;
        ASSERT_TRUE(h.router.addRoute(
            HttpMethod::kGet,
            "/slow",
            [](RequestContext& ctx) {
                ctx.response.setStatus(HttpStatus::kOk);
                ctx.response.setBody("slow");
            },
            ExecMode::kWorkerPool));
        ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/fast", [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("fast");
        }));
        h.init();
        h.conn->start();
        h.host->setWorkerSubmissionEnabled(true);

        std::string pipelined = "GET /slow HTTP/1.1\r\nHost: localhost\r\n\r\n";
        pipelined += "GET /fast HTTP/1.1\r\nHost: localhost\r\n\r\n";
        pipelined += "GET /fast HTTP/1.1\r\nHost: localhost\r\n\r\n";
        pipelined += "GET /fast HTTP/1.1\r\nHost: localhost\r\n\r\n";
        h.host->pushInbound(pipelined);
        h.conn->handleEvent(kEventRead);

        ASSERT_EQ(h.host->submittedTasks().size(), 1U);
        EXPECT_GT(h.conn->totalInboundPending(), h.config.readHighWaterMark);
        EXPECT_EQ(h.host->interestEvents() & (kEventRead | kEventRdHup), 0U);

        // Deliver worker result -> single-flight releases, buffered pipelined requests
        // get scheduled via continuation, and read interest resumes once below low water.
        WorkerResult res;
        res.connId = h.conn->id();
        res.requestSeq = h.host->submittedTasks().front().requestSeq;
        res.response.setStatus(HttpStatus::kOk);
        res.response.setBody("slow-ok");
        h.conn->onWorkerResult(std::move(res));

        while (h.host->consumeContinuation()) {
            h.conn->handleContinuation();
        }
        EXPECT_EQ(h.conn->totalInboundPending(), 0U);
        EXPECT_NE(h.host->interestEvents() & (kEventRead | kEventRdHup), 0U);

        const std::string out = h.host->takeOutbound();
        const auto posSlow = out.find("slow-ok");
        const auto posFast = out.find("\r\n\r\nfast");
        ASSERT_NE(posSlow, std::string::npos);
        ASSERT_NE(posFast, std::string::npos);
        EXPECT_LT(posSlow, posFast);
    }

    // 2. Soft high water mark MUST NOT pause read when parser still needs more data.
    {
        PlainConnectionHarness h;
        h.config.readHighWaterMark = 32;
        h.config.readLowWaterMark = 16;
        h.config.maxAppInputBytes = 4096;
        h.init();
        h.conn->start();

        // Incomplete request line stays buffered in appInputBuffer_ with kNeedMoreData.
        const std::string partialHeader = "GET /" + std::string(64, 'a');
        h.host->pushInbound(partialHeader);
        h.conn->handleEvent(kEventRead);

        EXPECT_FALSE(h.conn->isClosed());
        EXPECT_GT(h.conn->totalInboundPending(), h.config.readHighWaterMark);
        EXPECT_NE(h.host->interestEvents() & kEventRead, 0U);
    }

    // 3. Soft high water mark MUST NOT pause read during an incomplete TLS handshake.
    {
        TlsConnectionHarness h;
        h.config.readHighWaterMark = 32;
        h.config.readLowWaterMark = 16;
        h.init(sharedTestCerts());
        h.conn->start();

        MemoryBioTlsClient client;
        ASSERT_TRUE(client.valid());
        (void)client.stepHandshake();
        const std::string clientHello = client.drainWire();
        ASSERT_GT(clientHello.size(), 64U);

        // Feed only half of ClientHello so TLS handshake stays incomplete with
        // readHighWaterMark very low; Connection MUST keep kEventRead enabled
        // and complete the handshake without deadlocking.
        h.host->pushInbound(clientHello.substr(0, 64));
        h.conn->handleEvent(kEventRead);
        EXPECT_FALSE(h.conn->isClosed());
        EXPECT_NE(h.host->interestEvents() & kEventRead, 0U);

        h.host->pushInbound(clientHello.substr(64));
        h.conn->handleEvent(kEventRead);
        h.completeHandshake(client);
        EXPECT_FALSE(h.conn->isClosed());
        EXPECT_NE(h.host->interestEvents() & kEventRead, 0U);
    }

    // 4. Hysteresis band (readLowWaterMark < buffered < readHighWaterMark) stays paused
    // without flapping and resumes only once buffered bytes drop to <= readLowWaterMark.
    {
        PlainConnectionHarness h;
        h.config.readHighWaterMark = 100;
        h.config.readLowWaterMark = 50;
        h.config.perRoundReadBudget = 4096;
        ASSERT_TRUE(h.router.addRoute(
            HttpMethod::kGet,
            "/w",
            [](RequestContext& ctx) {
                ctx.response.setStatus(HttpStatus::kOk);
                ctx.response.setBody("w");
            },
            ExecMode::kWorkerPool));
        h.init();
        h.conn->start();
        h.host->setWorkerSubmissionEnabled(true);

        const std::string req = "GET /w HTTP/1.1\r\nHost: localhost\r\n\r\n"; // 36 B
        // After req1 is admitted to worker, 3*36 = 108 B remain (> high=100) -> paused.
        h.host->pushInbound(req + req + req + req);
        h.conn->handleEvent(kEventRead);
        ASSERT_EQ(h.host->submittedTasks().size(), 1U);
        EXPECT_EQ(h.conn->totalInboundPending(), 3U * req.size());
        EXPECT_GT(h.conn->totalInboundPending(), h.config.readHighWaterMark);
        EXPECT_EQ(h.host->interestEvents() & (kEventRead | kEventRdHup), 0U);

        auto completeNextWorker = [&]() {
            WorkerResult res;
            res.connId = h.conn->id();
            res.requestSeq = h.host->submittedTasks().back().requestSeq;
            res.response.setStatus(HttpStatus::kOk);
            res.response.setBody("w-ok");
            h.conn->onWorkerResult(std::move(res));
            while (h.host->consumeContinuation()) {
                h.conn->handleContinuation();
            }
        };

        // Complete req1 -> req2 admitted; 2*36 = 72 B remain inside (50, 100) -> MUST stay paused.
        completeNextWorker();
        ASSERT_EQ(h.host->submittedTasks().size(), 2U);
        EXPECT_EQ(h.conn->totalInboundPending(), 2U * req.size());
        EXPECT_GT(h.conn->totalInboundPending(), h.config.readLowWaterMark);
        EXPECT_LT(h.conn->totalInboundPending(), h.config.readHighWaterMark);
        EXPECT_EQ(h.host->interestEvents() & (kEventRead | kEventRdHup), 0U);

        // Complete req2 -> req3 admitted; 1*36 = 36 B <= low=50 -> MUST resume read interest.
        completeNextWorker();
        ASSERT_EQ(h.host->submittedTasks().size(), 3U);
        EXPECT_EQ(h.conn->totalInboundPending(), req.size());
        EXPECT_LE(h.conn->totalInboundPending(), h.config.readLowWaterMark);
        EXPECT_NE(h.host->interestEvents() & (kEventRead | kEventRdHup), 0U);

        // Drain req3 and req4 -> all buffered bytes consumed and read interest stays enabled.
        completeNextWorker();
        ASSERT_EQ(h.host->submittedTasks().size(), 4U);
        completeNextWorker();
        EXPECT_EQ(h.conn->totalInboundPending(), 0U);
        EXPECT_NE(h.host->interestEvents() & (kEventRead | kEventRdHup), 0U);
    }
}

TEST(ConnectionUnitTest, ProcessAppInputSchedulesContinuationOnReadAndWriteBudgets) {
    // 1. roundWriteBudgetRemaining_ == 0 triggers continuation with remaining pipelined request.
    {
        PlainConnectionHarness h;
        h.config.perRoundWriteBudget = 32;
        std::size_t handled = 0;
        ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/s", [&](RequestContext& ctx) {
            ++handled;
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("payload");
        }));
        h.init();
        h.conn->start();

        const std::string req = "GET /s HTTP/1.1\r\nHost: localhost\r\n\r\n";
        h.host->pushInbound(req + req);
        h.conn->handleEvent(kEventRead);

        EXPECT_EQ(handled, 1U);
        EXPECT_TRUE(h.host->continuationPending());
        EXPECT_GE(h.host->scheduleContinuationCalls(), 1U);

        ASSERT_TRUE(h.host->consumeContinuation());
        h.conn->handleContinuation();
        EXPECT_EQ(handled, 2U);
    }

    // 2. bytesConsumed >= perRoundReadBudget_ with leftover appInput schedules continuation
    //    even when roundWriteBudgetRemaining_ is still plentiful.
    {
        PlainConnectionHarness h;
        h.config.perRoundReadBudget = 64;
        h.config.perRoundWriteBudget = 4096;
        h.config.readHighWaterMark = 4096;
        h.config.readLowWaterMark = 2048;
        std::size_t handled = 0;
        ASSERT_TRUE(h.router.addRoute(
            HttpMethod::kGet,
            "/w",
            [](RequestContext& ctx) {
                ctx.response.setStatus(HttpStatus::kOk);
                ctx.response.setBody("w");
            },
            ExecMode::kWorkerPool));
        ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/r", [&](RequestContext& ctx) {
            ++handled;
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("ok");
        }));
        h.init();
        h.conn->start();
        h.host->setWorkerSubmissionEnabled(true);

        const std::string workerReq = "GET /w HTTP/1.1\r\nHost: localhost\r\n\r\n"; // 36 B
        const std::string localReq = "GET /r HTTP/1.1\r\nHost: localhost\r\n\r\n";  // 36 B

        // Admit /w into single-flight worker, then buffer 3 local requests (108 B > 64 B)
        // in appInputBuffer_ across bounded read rounds.
        h.host->pushInbound(workerReq + localReq + localReq + localReq);
        h.conn->handleEvent(kEventRead);
        ASSERT_EQ(h.host->submittedTasks().size(), 1U);
        h.conn->handleEvent(kEventRead);
        h.conn->handleEvent(kEventRead);
        ASSERT_EQ(h.conn->totalInboundPending(), 3U * localReq.size());

        // Complete worker -> continuation runs processAppInput: consuming req1 + req2 (72 B >= 64 B)
        // stops with req3 still buffered in appInputBuffer_ and schedules another continuation
        // even though roundWriteBudgetRemaining_ is still plentiful.
        WorkerResult res;
        res.connId = h.conn->id();
        res.requestSeq = h.host->submittedTasks().front().requestSeq;
        res.response.setStatus(HttpStatus::kOk);
        res.response.setBody("w-ok");
        h.conn->onWorkerResult(std::move(res));

        ASSERT_TRUE(h.host->consumeContinuation());
        h.conn->handleContinuation();
        EXPECT_EQ(handled, 2U);
        EXPECT_TRUE(h.host->continuationPending());
        EXPECT_GE(h.host->scheduleContinuationCalls(), 2U);

        ASSERT_TRUE(h.host->consumeContinuation());
        h.conn->handleContinuation();
        EXPECT_EQ(handled, 3U);
        EXPECT_EQ(h.conn->totalInboundPending(), 0U);
    }
}

TEST(ConnectionUnitTest, TlsCiphertextPacingSchedulesOutboundContinuation) {
    // Measure exact ciphertext length for a single 16 KiB TLS 1.3 record so the pacing
    // test below exhausts perRoundWriteBudget at the exact record boundary without hardcoding.
    std::size_t oneRecordCipherLen = 0;
    {
        TlsConnectionHarness probe;
        probe.config.perRoundWriteBudget = 64 * 1024;
        probe.init(sharedTestCerts());
        probe.conn->start();
        MemoryBioTlsClient client(TLS1_3_VERSION, TLS1_3_VERSION);
        ASSERT_TRUE(client.valid());
        probe.completeHandshake(client);

        ASSERT_TRUE(probe.conn->send(std::string(16 * 1024, 'P')));
        oneRecordCipherLen = probe.host->takeOutbound().size();
        ASSERT_GT(oneRecordCipherLen, 16 * 1024U);
    }

    // Configure low ciphertextPacingWaterMark so writePlaintext encrypts only the first 16 KiB
    // record and leaves the rest pending inside TlsTransport. Setting
    // perRoundWriteBudget == oneRecordCipherLen empties wireOutputBuffer_ right as the round
    // write budget hits 0 on the HTTP response, exercising Connection::driveOutbound()'s
    // continuation scheduling without spinning kEventWrite.
    const std::string body = std::string(16 * 1024, 'A') + std::string(16 * 1024, 'B');
    TlsConnectionHarness h;
    h.config.perRoundWriteBudget = oneRecordCipherLen;
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/big", [&](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody(body);
    }));
    TlsTransportLimits limits;
    limits.ciphertextPacingWaterMark = 1024;
    h.init(sharedTestCerts(), kFirstConnId, limits);
    h.conn->start();

    MemoryBioTlsClient client(TLS1_3_VERSION, TLS1_3_VERSION);
    ASSERT_TRUE(client.valid());
    h.completeHandshake(client);

    ASSERT_TRUE(client.writePlaintext("GET /big HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    h.host->pushInbound(client.drainWire());
    h.conn->handleEvent(kEventRead);

    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_EQ(h.host->outboundView().size(), oneRecordCipherLen);
    EXPECT_GT(h.conn->totalOutboundPending(), 0U);
    EXPECT_EQ(h.host->interestEvents() & kEventWrite, 0U);
    EXPECT_TRUE(h.host->continuationPending());
    EXPECT_GE(h.host->scheduleContinuationCalls(), 1U);

    // Feed first ciphertext record to client, then drain scheduled outbound continuations.
    client.feedWire(h.host->takeOutbound());
    std::string received = client.readPlaintext();
    EXPECT_EQ(received.size(), 16 * 1024U);

    while (!h.conn->isClosed() && h.host->consumeContinuation()) {
        h.conn->handleContinuation();
        const std::string wire = h.host->takeOutbound();
        if (!wire.empty()) {
            client.feedWire(wire);
            received += client.readPlaintext();
        }
    }

    EXPECT_EQ(h.conn->totalOutboundPending(), 0U);
    EXPECT_NE(received.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(received.find("\r\n\r\n" + body), std::string::npos);
}

TEST(ConnectionUnitTest, PerRoundReadAndWriteBudgetsAndWriteHardCap) {
    // 1. Per-round read budget stops reading at cap in a single handleEvent(kEventRead).
    {
        PlainConnectionHarness h;
        h.config.perRoundReadBudget = 64;
        h.init();
        h.conn->start();

        const std::string req =
            "POST /b HTTP/1.1\r\nHost: localhost\r\nContent-Length: 200\r\n\r\n" +
            std::string(200, 'x');
        h.host->pushInbound(req);
        h.conn->handleEvent(kEventRead);
        EXPECT_EQ(h.metrics.totalBytesIn.load(), 64U);
        EXPECT_EQ(h.host->inboundRemaining(), req.size() - 64U);
    }

    // 2. Queue-empty direct-write fast path sends synchronously without leaving kEventWrite.
    {
        PlainConnectionHarness h;
        h.config.perRoundWriteBudget = 64;
        h.init();
        h.conn->start();

        ASSERT_TRUE(h.conn->send("hello-fast-path"));
        EXPECT_EQ(h.host->takeOutbound(), "hello-fast-path");
        EXPECT_EQ(h.conn->totalOutboundPending(), 0U);
        EXPECT_EQ(h.host->interestEvents() & kEventWrite, 0U);
    }

    // 3. Per-round write budget exhaustion leaves remaining queued and enables kEventWrite.
    {
        PlainConnectionHarness h;
        h.config.perRoundWriteBudget = 16;
        h.init();
        h.conn->start();

        const std::string payload(40, 'Z');
        ASSERT_TRUE(h.conn->send(payload));
        EXPECT_EQ(h.host->outboundView().size(), 16U);
        EXPECT_EQ(h.conn->totalOutboundPending(), 24U);
        EXPECT_NE(h.host->interestEvents() & kEventWrite, 0U);

        h.conn->handleEvent(kEventWrite);
        EXPECT_EQ(h.host->outboundView().size(), 32U);
        EXPECT_EQ(h.conn->totalOutboundPending(), 8U);

        h.conn->handleEvent(kEventWrite);
        EXPECT_EQ(h.host->takeOutbound(), payload);
        EXPECT_EQ(h.conn->totalOutboundPending(), 0U);
        EXPECT_EQ(h.host->interestEvents() & kEventWrite, 0U);
    }

    // 4. Write buffer hard cap closes immediately without emitting partial bytes.
    {
        PlainConnectionHarness h;
        h.config.maxWriteBufferBytes = 64;
        h.init();
        h.conn->start();

        h.host->setBlockWrites(true);
        ASSERT_TRUE(h.conn->send(std::string(40, 'A')));
        EXPECT_FALSE(h.conn->isClosed());
        EXPECT_FALSE(h.conn->send(std::string(30, 'B')));
        EXPECT_TRUE(h.conn->isClosed());
        EXPECT_TRUE(h.host->wireClosed());
    }
}

// --- HTTP/1.1 Protocol & Worker Pool Offload ---

TEST(ConnectionUnitTest, ExpectContinueRespectsFifoOrderingWithPriorPipelinedRequest) {
    PlainConnectionHarness h;
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kPost, "/upload", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody(std::string(ctx.request.body()));
    }));
    h.init();
    h.conn->start();

    // Expect: 100-continue alone (totalInboundPending == 0) emits 100 Continue.
    h.host->pushInbound(
        "POST /upload HTTP/1.1\r\nHost: localhost\r\n"
        "Expect: 100-continue\r\nContent-Length: 5\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    EXPECT_EQ(h.host->takeOutbound(), "HTTP/1.1 100 Continue\r\n\r\n");

    // Complete the body -> 200 OK.
    h.host->pushInbound("hello");
    h.conn->handleEvent(kEventRead);
    EXPECT_NE(h.host->takeOutbound().find("HTTP/1.1 200 OK\r\n"), std::string::npos);

    // Block writes so a prior pipelined response sits ahead of Expect: 100-continue.
    h.host->setBlockWrites(true);
    h.host->pushInbound(
        "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n\r\none"
        "POST /upload HTTP/1.1\r\nHost: localhost\r\n"
        "Expect: 100-continue\r\nContent-Length: 3\r\n\r\n");
    h.conn->handleEvent(kEventRead);

    h.host->setBlockWrites(false);
    h.conn->handleEvent(kEventWrite);
    const std::string ordered = h.host->takeOutbound();
    const auto pos200 = ordered.find("HTTP/1.1 200 OK\r\n");
    const auto pos100 = ordered.find("HTTP/1.1 100 Continue\r\n");
    ASSERT_NE(pos200, std::string::npos);
    ASSERT_NE(pos100, std::string::npos);
    EXPECT_LT(pos200, pos100);
}

TEST(ConnectionUnitTest, MalformedAndOversizedRequestsCloseProperly) {
    // 1. Malformed request line -> 400 Bad Request + graceful close.
    {
        PlainConnectionHarness h;
        h.init();
        h.conn->start();
        h.host->pushInbound("BADREQUEST\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        const std::string resp = h.host->takeOutbound();
        EXPECT_NE(resp.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
        EXPECT_TRUE(h.host->writeShutdown());
    }

    // 2. Oversized app input exceeding maxAppInputBytes -> immediate close, no HTTP response.
    {
        PlainConnectionHarness h;
        h.config.maxAppInputBytes = 64;
        h.init();
        h.conn->start();
        h.host->pushInbound("GET /" + std::string(100, 'a') + " HTTP/1.1\r\n");
        h.conn->handleEvent(kEventRead);
        EXPECT_TRUE(h.conn->isClosed());
        EXPECT_TRUE(h.host->wireClosed());
        EXPECT_TRUE(h.host->outboundView().empty());
    }
}

TEST(ConnectionUnitTest, WorkerTimeoutAndStaleOrLateResultsAreHandledSafely) {
    auto sharedState = std::make_shared<SharedServerState>(1);
    auto initWorkerHarness = [](PlainConnectionHarness& h,
                                ConnId id,
                                std::chrono::milliseconds timeout) {
        h.config.workerTimeout = timeout;
        ASSERT_TRUE(h.router.addRoute(
            HttpMethod::kGet,
            "/work",
            [](RequestContext& ctx) {
                ctx.response.setStatus(HttpStatus::kOk);
                ctx.response.setBody("work");
            },
            ExecMode::kWorkerPool));
        h.init(id);
        h.conn->start();
        h.host->setWorkerSubmissionEnabled(true);
    };

    // 1. Stale sequence number is safely discarded and releases OffloadQuotaLease.
    {
        PlainConnectionHarness h;
        initWorkerHarness(h, 10, std::chrono::milliseconds(5000));
        h.host->pushInbound("GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        ASSERT_EQ(h.host->submittedTasks().size(), 1U);
        const auto activeSeq = h.host->submittedTasks().front().requestSeq;

        WorkerResult stale;
        stale.connId = h.conn->id();
        stale.requestSeq = activeSeq + 99;
        stale.response.setStatus(HttpStatus::kOk);
        stale.response.setBody("stale");
        stale.quotaLease = acquireTestQuotaLease(sharedState);
        ASSERT_EQ(sharedState->outstandingWorkerTasks.value.load(), 1U);
        h.conn->onWorkerResult(std::move(stale));

        EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(), 0U);
        EXPECT_TRUE(h.host->outboundView().empty());
        EXPECT_FALSE(h.conn->isClosed());
    }

    // 2. Late result arriving at/after workerDeadline loses to timeout (503 + cancelToken).
    {
        PlainConnectionHarness h;
        initWorkerHarness(h, 11, std::chrono::milliseconds(2000));
        const auto t0 = h.host->now();
        h.host->pushInbound("GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        ASSERT_EQ(h.host->submittedTasks().size(), 1U);
        const auto& task = h.host->submittedTasks().front();
        EXPECT_FALSE(task.cancelToken->load());

        h.host->setNow(t0 + h.config.workerTimeout);
        WorkerResult late;
        late.connId = h.conn->id();
        late.requestSeq = task.requestSeq;
        late.response.setStatus(HttpStatus::kOk);
        late.response.setBody("too-late");
        late.quotaLease = acquireTestQuotaLease(sharedState);
        ASSERT_EQ(sharedState->outstandingWorkerTasks.value.load(), 1U);
        h.conn->onWorkerResult(std::move(late));

        EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(), 0U);
        EXPECT_TRUE(task.cancelToken->load());
        EXPECT_EQ(h.metrics.workerTimeouts.load(), 1U);
        const std::string resp = h.host->takeOutbound();
        EXPECT_NE(resp.find("HTTP/1.1 503 Service Unavailable\r\n"), std::string::npos);
        EXPECT_EQ(resp.find("too-late"), std::string::npos);
        EXPECT_TRUE(h.host->writeShutdown());
    }

    // 3. Direct timer expiry on workerTimeout cancels token and responds 503.
    {
        PlainConnectionHarness h;
        initWorkerHarness(h, 12, std::chrono::milliseconds(1500));
        const auto t0 = h.host->now();
        h.host->pushInbound("GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        ASSERT_EQ(h.host->submittedTasks().size(), 1U);
        const auto& task = h.host->submittedTasks().front();

        h.host->setNow(t0 + h.config.workerTimeout);
        fireDueTimer(*h.host, *h.conn);
        EXPECT_TRUE(task.cancelToken->load());
        EXPECT_EQ(h.metrics.workerTimeouts.load(), 1U);
        EXPECT_NE(h.host->takeOutbound().find("HTTP/1.1 503 Service Unavailable\r\n"),
                  std::string::npos);
        EXPECT_TRUE(h.host->writeShutdown());
    }
}

// --- Drain Window & Plain / TLS 1.2 / TLS 1.3 Graceful Close ---

TEST(ConnectionUnitTest, IoLoopResponseHonorsDrainDeadlineAfterHandler) {
    for (const bool throws : {false, true}) {
        for (const bool elapsed : {false, true}) {
            SCOPED_TRACE(throws);
            SCOPED_TRACE(elapsed);
            PlainConnectionHarness h;
            ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/work", [&](RequestContext& ctx) {
                const auto deadline = h.host->now() + std::chrono::seconds(1);
                h.host->beginDrain(deadline);
                h.host->setNow(elapsed ? deadline : deadline - std::chrono::milliseconds(1));
                ctx.response.setStatus(HttpStatus::kOk);
                if (throws) {
                    throw std::runtime_error("failed in IoLoop");
                }
            }));
            h.init();
            h.conn->start();

            h.host->pushInbound("GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n");
            h.conn->handleEvent(kEventRead);

            if (elapsed) {
                EXPECT_TRUE(h.conn->isClosed());
                EXPECT_TRUE(h.host->outboundView().empty());
            } else {
                const auto out = h.host->outboundView();
                const auto status = throws ? "500 Internal Server Error" : "200 OK";
                EXPECT_NE(out.find(status), std::string::npos);
                EXPECT_NE(out.find("connection: close\r\n"), std::string::npos);
            }
        }
    }
}

TEST(ConnectionUnitTest, DrainWindowIdleInFlightAndCloseDeadlineTightening) {
    // 1. Idle connection closes immediately on Drain Window.
    {
        PlainConnectionHarness h;
        h.init();
        h.conn->start();
        const auto deadline = h.host->now() + std::chrono::milliseconds(500);
        h.host->beginDrain(deadline);
        h.conn->onServerDrain(deadline);
        EXPECT_TRUE(h.conn->isClosed());
        EXPECT_TRUE(h.host->wireClosed());
    }

    // 2. Partial in-flight HTTP request returns 503 and tightens closeDeadline to drainDeadline.
    {
        PlainConnectionHarness h;
        h.config.shutdownTimeout = std::chrono::milliseconds(5000);
        h.init();
        h.conn->start();

        h.host->pushInbound("GET /partial HTTP/1.1\r\nHost: localhost\r\n");
        h.conn->handleEvent(kEventRead);
        ASSERT_FALSE(h.conn->isClosed());

        const auto tightDeadline = h.host->now() + std::chrono::milliseconds(400);
        h.host->beginDrain(tightDeadline);
        h.conn->onServerDrain(tightDeadline);
        const std::string resp = h.host->takeOutbound();
        EXPECT_NE(resp.find("HTTP/1.1 503 Service Unavailable\r\n"), std::string::npos);
        EXPECT_NE(resp.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(h.host->writeShutdown());
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), tightDeadline);
    }

    // 3. In-flight worker stays open during drain, tightens closeDeadline, and closes on deadline.
    {
        PlainConnectionHarness h;
        h.config.workerTimeout = std::chrono::milliseconds(30000);
        h.config.shutdownTimeout = std::chrono::milliseconds(10000);
        ASSERT_TRUE(h.router.addRoute(
            HttpMethod::kGet,
            "/work",
            [](RequestContext& ctx) {
                ctx.response.setStatus(HttpStatus::kOk);
                ctx.response.setBody("ok");
            },
            ExecMode::kWorkerPool));
        h.init();
        h.conn->start();
        h.host->setWorkerSubmissionEnabled(true);
        h.host->pushInbound("GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        ASSERT_EQ(h.host->submittedTasks().size(), 1U);
        const auto& task = h.host->submittedTasks().front();

        const auto tightDeadline = h.host->now() + std::chrono::milliseconds(700);
        h.host->beginDrain(tightDeadline);
        h.conn->onServerDrain(tightDeadline);
        EXPECT_FALSE(h.conn->isClosed());
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), tightDeadline);

        // A looser drainDeadline does not loosen closeDeadline.
        h.conn->onServerDrain(tightDeadline + std::chrono::milliseconds(5000));
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), tightDeadline);

        h.host->setNow(tightDeadline);
        fireDueTimer(*h.host, *h.conn);
        EXPECT_TRUE(h.conn->isClosed());
        EXPECT_TRUE(task.cancelToken->load());
    }

    // 4. New request arriving after Drain Window starts is rejected without executing handler
    //    or submitting a new worker task.
    {
        PlainConnectionHarness h;
        bool localCalled = false;
        ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/local", [&](RequestContext& ctx) {
            localCalled = true;
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("should-not-run");
        }));
        ASSERT_TRUE(h.router.addRoute(
            HttpMethod::kGet,
            "/work",
            [](RequestContext& ctx) {
                ctx.response.setStatus(HttpStatus::kOk);
                ctx.response.setBody("should-not-run");
            },
            ExecMode::kWorkerPool));
        h.init();
        h.conn->start();
        h.host->setWorkerSubmissionEnabled(true);

        // Begin drain before a newly arrived request is dispatched.
        h.host->beginDrain(h.host->now() + std::chrono::milliseconds(500));
        h.host->pushInbound("GET /local HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        EXPECT_FALSE(localCalled);
        EXPECT_EQ(h.host->workerSubmitAttempts(), 0U);
        EXPECT_TRUE(h.host->outboundView().empty());
        EXPECT_FALSE(h.conn->isClosed());

        // When a partial request was already buffered before drain, the next read rejects with 503.
        PlainConnectionHarness h2;
        bool workerCalled = false;
        ASSERT_TRUE(h2.router.addRoute(
            HttpMethod::kGet,
            "/work",
            [&](RequestContext& ctx) {
                workerCalled = true;
                ctx.response.setStatus(HttpStatus::kOk);
                ctx.response.setBody("work");
            },
            ExecMode::kWorkerPool));
        h2.init();
        h2.conn->start();
        h2.host->setWorkerSubmissionEnabled(true);
        h2.host->pushInbound("GET /work HTTP/1.1\r\n");
        h2.conn->handleEvent(kEventRead);
        ASSERT_FALSE(h2.conn->isClosed());

        h2.host->beginDrain(h2.host->now() + std::chrono::milliseconds(500));
        h2.host->pushInbound("Host: localhost\r\n\r\n");
        h2.conn->handleEvent(kEventRead);
        EXPECT_FALSE(workerCalled);
        EXPECT_TRUE(h2.host->submittedTasks().empty());
        const std::string resp = h2.host->takeOutbound();
        EXPECT_NE(resp.find("HTTP/1.1 503 Service Unavailable\r\n"), std::string::npos);
        EXPECT_NE(resp.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(h2.host->writeShutdown());
    }

    // 5. In-flight worker finishing before drainDeadline sends 200 with Connection: close
    //    and completes graceful close cleanly without cancelling the worker.
    {
        PlainConnectionHarness h;
        h.config.workerTimeout = std::chrono::milliseconds(30000);
        h.config.shutdownTimeout = std::chrono::milliseconds(10000);
        ASSERT_TRUE(h.router.addRoute(
            HttpMethod::kGet,
            "/work",
            [](RequestContext& ctx) {
                ctx.response.setStatus(HttpStatus::kOk);
                ctx.response.setBody("ok");
            },
            ExecMode::kWorkerPool));
        h.init();
        h.conn->start();
        h.host->setWorkerSubmissionEnabled(true);
        h.host->pushInbound("GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        ASSERT_EQ(h.host->submittedTasks().size(), 1U);
        const auto& task = h.host->submittedTasks().front();

        const auto deadline = h.host->now() + std::chrono::milliseconds(800);
        h.host->beginDrain(deadline);
        h.conn->onServerDrain(deadline);
        ASSERT_FALSE(h.conn->isClosed());

        h.host->advance(std::chrono::milliseconds(200));
        WorkerResult res;
        res.connId = h.conn->id();
        res.requestSeq = task.requestSeq;
        res.response.setStatus(HttpStatus::kOk);
        res.response.setBody("done-in-time");
        h.conn->onWorkerResult(std::move(res));

        EXPECT_FALSE(task.cancelToken->load());
        const std::string resp = h.host->takeOutbound();
        EXPECT_NE(resp.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.find("connection: close\r\n"), std::string::npos);
        EXPECT_NE(resp.find("\r\n\r\ndone-in-time"), std::string::npos);
        EXPECT_TRUE(h.host->writeShutdown());
        EXPECT_FALSE(h.conn->isClosed());

        h.host->pushInboundEof();
        h.conn->handleEvent(kEventRead | kEventRdHup);
        EXPECT_TRUE(h.conn->isClosed());
        EXPECT_TRUE(h.host->wireClosed());
    }
}

TEST(ConnectionUnitTest, WorkerResultRespectsDrainDeadlineBoundaryWithAndWithoutLocalDrain) {
    auto sharedState = std::make_shared<SharedServerState>(1);

    auto startWorkerRequest = [](PlainConnectionHarness& h,
                                 ConnId id,
                                 std::chrono::milliseconds workerTimeout) {
        h.config.workerTimeout = workerTimeout;
        h.config.shutdownTimeout = std::chrono::milliseconds(10000);
        ASSERT_TRUE(h.router.addRoute(
            HttpMethod::kGet,
            "/work",
            [](RequestContext& ctx) {
                ctx.response.setStatus(HttpStatus::kOk);
                ctx.response.setBody("work");
            },
            ExecMode::kWorkerPool));
        h.init(id);
        h.conn->start();
        h.host->setWorkerSubmissionEnabled(true);
        h.host->pushInbound("GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        ASSERT_EQ(h.host->submittedTasks().size(), 1U);
    };

    auto makeWorkerResult = [&](const PlainConnectionHarness& h,
                                std::uint64_t seq,
                                std::string body) {
        WorkerResult res;
        res.connId = h.conn->id();
        res.requestSeq = seq;
        res.response.setStatus(HttpStatus::kOk);
        res.response.setBody(std::move(body));
        res.quotaLease = acquireTestQuotaLease(sharedState);
        return res;
    };

    auto runCompleteBeforeDrain = [&](ConnId id, bool callLocalDrain, std::string body) {
        PlainConnectionHarness h;
        startWorkerRequest(h, id, std::chrono::milliseconds(0));
        const auto& task = h.host->submittedTasks().front();
        const auto deadline = h.host->now() + std::chrono::milliseconds(500);

        OffloadQuotaLease sentinel = acquireTestQuotaLease(sharedState);
        WorkerResult res = makeWorkerResult(h, task.requestSeq, body);
        ASSERT_EQ(sharedState->outstandingWorkerTasks.value.load(), 2U);

        h.host->beginDrain(deadline);
        if (callLocalDrain) {
            h.conn->onServerDrain(deadline);
        }
        h.host->setNow(deadline - std::chrono::milliseconds(1));
        h.conn->onWorkerResult(std::move(res));

        EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(), 1U);
        EXPECT_FALSE(task.cancelToken->load());
        EXPECT_EQ(h.metrics.status2xx.load(), 1U);
        EXPECT_EQ(h.metrics.workerTimeouts.load(), 0U);
        const std::string resp = h.host->takeOutbound();
        EXPECT_NE(resp.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.find("connection: close\r\n"), std::string::npos);
        EXPECT_NE(resp.find("\r\n\r\n" + body), std::string::npos);
        EXPECT_TRUE(h.host->writeShutdown());
        EXPECT_FALSE(h.conn->isClosed());
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), deadline);
    };

    auto runDiscardAtDrain = [&](ConnId id,
                                 bool callLocalDrain,
                                 std::chrono::milliseconds workerTimeout,
                                 std::string body) {
        PlainConnectionHarness h;
        startWorkerRequest(h, id, workerTimeout);
        const auto& task = h.host->submittedTasks().front();
        const auto deadline = h.host->now() + std::chrono::milliseconds(500);

        OffloadQuotaLease sentinel = acquireTestQuotaLease(sharedState);
        WorkerResult res = makeWorkerResult(h, task.requestSeq, std::move(body));
        ASSERT_EQ(sharedState->outstandingWorkerTasks.value.load(), 2U);

        h.host->beginDrain(deadline);
        if (callLocalDrain) {
            h.conn->onServerDrain(deadline);
        }
        h.host->setNow(deadline);
        // Intentionally do NOT fire onTimerExpired: mirrors EventLoop consuming
        // pendingWorkerResults_ before processExpiredTimers().
        h.conn->onWorkerResult(std::move(res));

        EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(), 1U);
        EXPECT_TRUE(h.host->outboundView().empty());
        EXPECT_TRUE(h.conn->isClosed());
        EXPECT_TRUE(h.host->wireClosed());
        EXPECT_EQ(h.host->closeRequestCalls(), 1U);
        EXPECT_TRUE(task.cancelToken->load());
        EXPECT_EQ(h.metrics.status2xx.load(), 0U);
        EXPECT_EQ(h.metrics.status5xx.load(), 0U);
        EXPECT_EQ(h.metrics.workerTimeouts.load(), 0U);
    };

    // 1 & 2. Local onServerDrain received: complete before deadline; discard & close at deadline.
    runCompleteBeforeDrain(20, true, "before-deadline");
    EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(), 0U);
    runDiscardAtDrain(21, true, std::chrono::milliseconds(0), "at-deadline");
    EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(), 0U);

    // 3 & 4. Global drain published before Sub Loop runs onDrainRequested/onServerDrain.
    runCompleteBeforeDrain(22, false, "global-before-deadline");
    EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(), 0U);
    runDiscardAtDrain(23, false, std::chrono::milliseconds(0), "global-at-deadline");
    EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(), 0U);

    // 5. Simultaneous workerDeadline and drainDeadline expiry: drainDeadline wins (no 503).
    runDiscardAtDrain(24, false, std::chrono::milliseconds(500), "both-expired");
    EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(), 0U);

    // 6. Sibling Drain Window expiry paths (onServerDrain / onTimerExpired / processAppInput):
    //    when now >= drainDeadline, close immediately without emitting 503 or 408.
    {
        // 6a. onServerDrain called at/after drainDeadline with a partial request buffered.
        PlainConnectionHarness h;
        h.init(25);
        h.conn->start();
        h.host->pushInbound("GET /partial HTTP/1.1\r\nHost: localhost\r\n");
        h.conn->handleEvent(kEventRead);
        ASSERT_FALSE(h.conn->isClosed());

        const auto deadline = h.host->now();
        h.host->beginDrain(deadline);
        h.conn->onServerDrain(deadline);
        EXPECT_TRUE(h.conn->isClosed());
        EXPECT_TRUE(h.host->wireClosed());
        EXPECT_TRUE(h.host->outboundView().empty());
        EXPECT_EQ(h.metrics.status5xx.load(), 0U);
    }
    {
        // 6b. onTimerExpired fires at global drainDeadline before local onServerDrain.
        PlainConnectionHarness h;
        h.config.headerTimeout = std::chrono::milliseconds(500);
        h.init(26);
        h.conn->start();
        const auto deadline = h.host->now() + h.config.headerTimeout;
        h.host->pushInbound("GET /partial HTTP/1.1\r\n");
        h.conn->handleEvent(kEventRead);
        ASSERT_FALSE(h.conn->isClosed());

        h.host->beginDrain(deadline);
        h.host->setNow(deadline);
        fireDueTimer(*h.host, *h.conn);
        EXPECT_TRUE(h.conn->isClosed());
        EXPECT_TRUE(h.host->wireClosed());
        EXPECT_TRUE(h.host->outboundView().empty());
        EXPECT_EQ(h.metrics.headerTimeouts.load(), 0U);
        EXPECT_EQ(h.metrics.status4xx.load(), 0U);
    }
    {
        // 6c. processAppInput sees global drain already at drainDeadline before local onServerDrain.
        PlainConnectionHarness h;
        h.init(27);
        h.conn->start();
        h.host->pushInbound("GET /partial HTTP/1.1\r\n");
        h.conn->handleEvent(kEventRead);
        ASSERT_FALSE(h.conn->isClosed());

        const auto deadline = h.host->now();
        h.host->beginDrain(deadline);
        h.host->pushInbound("Host: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        EXPECT_TRUE(h.conn->isClosed());
        EXPECT_TRUE(h.host->wireClosed());
        EXPECT_TRUE(h.host->outboundView().empty());
        EXPECT_EQ(h.metrics.status5xx.load(), 0U);
    }
}

TEST(ConnectionUnitTest, PlainPassiveHalfCloseAllowsCompletingAdmittedWorkerResponse) {
    PlainConnectionHarness h;
    ASSERT_TRUE(h.router.addRoute(
        HttpMethod::kGet,
        "/work",
        [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("finished");
        },
        ExecMode::kWorkerPool));
    h.init();
    h.conn->start();
    h.host->setWorkerSubmissionEnabled(true);

    h.host->pushInbound("GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h.conn->handleEvent(kEventRead);
    ASSERT_EQ(h.host->submittedTasks().size(), 1U);
    const auto& task = h.host->submittedTasks().front();

    // Peer half-closes TCP while worker is in flight.
    h.host->pushInboundEof();
    h.conn->handleEvent(kEventRead | kEventRdHup);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_FALSE(task.cancelToken->load());

    // Delivering the admitted worker result sends 200 OK with Connection: close and finishes.
    WorkerResult res;
    res.connId = h.conn->id();
    res.requestSeq = task.requestSeq;
    res.response.setStatus(HttpStatus::kOk);
    res.response.setBody("finished");
    h.conn->onWorkerResult(std::move(res));

    const std::string resp = h.host->takeOutbound();
    EXPECT_NE(resp.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(resp.find("connection: close\r\n"), std::string::npos);
    EXPECT_NE(resp.find("\r\n\r\nfinished"), std::string::npos);
    EXPECT_TRUE(h.host->writeShutdown());
    EXPECT_TRUE(h.conn->isClosed()); // peerTcpEof_ was already true.
}

TEST(ConnectionUnitTest, Tls13PassiveCloseNotifyAllowsWritingAdmittedWorkerResponse) {
    TlsConnectionHarness h(ServerConfig{}, TlsVersion::kTls1_3);
    ASSERT_TRUE(h.router.addRoute(
        HttpMethod::kGet,
        "/work",
        [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("tls13-ok");
        },
        ExecMode::kWorkerPool));
    h.init(sharedTestCerts());
    h.conn->start();
    h.host->setWorkerSubmissionEnabled(true);

    MemoryBioTlsClient client(TLS1_3_VERSION, TLS1_3_VERSION);
    ASSERT_TRUE(client.valid());
    h.completeHandshake(client);
    ASSERT_EQ(client.version(), TLS1_3_VERSION);

    ASSERT_TRUE(client.writePlaintext("GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    (void)h.exchangeAndRead(client);
    ASSERT_EQ(h.host->submittedTasks().size(), 1U);
    const auto& task = h.host->submittedTasks().front();

    // Client sends TLS 1.3 close_notify while worker is still running.
    (void)client.shutdown();
    (void)h.exchangeAndRead(client);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_FALSE(task.cancelToken->load());

    // Worker completes -> TLS 1.3 allows writing the admitted response + close_notify.
    WorkerResult res;
    res.connId = h.conn->id();
    res.requestSeq = task.requestSeq;
    res.response.setStatus(HttpStatus::kOk);
    res.response.setBody("tls13-ok");
    h.conn->onWorkerResult(std::move(res));

    const std::string reply = h.exchangeAndRead(client);
    EXPECT_NE(reply.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(reply.find("connection: close\r\n"), std::string::npos);
    EXPECT_NE(reply.find("\r\n\r\ntls13-ok"), std::string::npos);
    EXPECT_TRUE(client.receivedCloseNotify());
    EXPECT_TRUE(h.host->writeShutdown());
}

TEST(ConnectionUnitTest, Tls12PassiveCloseNotifyCancelsInFlightWorkerAndForbidsWrites) {
    TlsConnectionHarness h(ServerConfig{}, TlsVersion::kTls1_2);
    ASSERT_TRUE(h.router.addRoute(
        HttpMethod::kGet,
        "/work",
        [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("tls12-should-not-send");
        },
        ExecMode::kWorkerPool));
    h.init(sharedTestCerts());
    h.conn->start();
    h.host->setWorkerSubmissionEnabled(true);

    MemoryBioTlsClient client(TLS1_2_VERSION, TLS1_2_VERSION);
    ASSERT_TRUE(client.valid());
    h.completeHandshake(client);
    ASSERT_EQ(client.version(), TLS1_2_VERSION);

    ASSERT_TRUE(client.writePlaintext("GET /work HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    (void)h.exchangeAndRead(client);
    ASSERT_EQ(h.host->submittedTasks().size(), 1U);
    const auto& task = h.host->submittedTasks().front();
    EXPECT_FALSE(task.cancelToken->load());

    // Client sends TLS 1.2 close_notify -> MUST immediately cancel worker & emit no HTTP body.
    (void)client.shutdown();
    const std::string reply = h.exchangeAndRead(client);
    EXPECT_TRUE(task.cancelToken->load());
    EXPECT_TRUE(reply.empty());
    EXPECT_TRUE(client.receivedCloseNotify());
    EXPECT_TRUE(h.host->writeShutdown());

    // Late worker result after passive close_notify is safely discarded.
    WorkerResult res;
    res.connId = h.conn->id();
    res.requestSeq = task.requestSeq;
    res.response.setStatus(HttpStatus::kOk);
    res.response.setBody("tls12-should-not-send");
    h.conn->onWorkerResult(std::move(res));
    EXPECT_TRUE(h.host->outboundView().empty());
}

class TlsIdleConnectionTest : public testing::TestWithParam<int> {
protected:
    void startAndHandshake(int maxRounds = 16) {
        ASSERT_NO_FATAL_FAILURE(harness.init(sharedTestCerts()));
        harness.conn->start();
        ASSERT_TRUE(client.valid());
        harness.completeHandshake(client, maxRounds);
    }

    void expectBidirectionalClose() {
        ASSERT_FALSE(harness.conn->isClosed());
        EXPECT_TRUE(harness.host->writeShutdown());
        client.feedWire(harness.host->takeOutbound());
        EXPECT_TRUE(client.readPlaintext().empty());
        ASSERT_TRUE(client.receivedCloseNotify());
        ASSERT_EQ(client.shutdown(), 1);
        const std::string peerAlert = client.drainWire();
        ASSERT_FALSE(peerAlert.empty());
        harness.host->pushInbound(peerAlert);
        harness.host->pushInboundEof();
        harness.conn->handleEvent(kEventRead | kEventRdHup);
        EXPECT_TRUE(harness.conn->isClosed());
        EXPECT_TRUE(harness.host->wireClosed());
    }

    TlsConnectionHarness harness;
    MemoryBioTlsClient client{GetParam(), GetParam()};
};

TEST_P(TlsIdleConnectionTest, IdleTimeoutSendsCloseNotifyBeforeClosing) {
    harness.config.idleTimeout = std::chrono::milliseconds(200);
    ASSERT_NO_FATAL_FAILURE(startAndHandshake());

    harness.host->advance(harness.config.idleTimeout);
    fireDueTimer(*harness.host, *harness.conn);

    EXPECT_EQ(harness.metrics.idleTimeouts.load(), 1U);
    expectBidirectionalClose();
}

TEST_P(TlsIdleConnectionTest, ServerDrainSendsCloseNotifyBeforeClosing) {
    ASSERT_NO_FATAL_FAILURE(startAndHandshake());

    const auto deadline = harness.host->now() + std::chrono::seconds(1);
    harness.host->beginDrain(deadline);
    harness.conn->onServerDrain(deadline);

    expectBidirectionalClose();
}

TEST_P(TlsIdleConnectionTest, CloseNotifyResumesAfterBlockedAndBudgetLimitedWrites) {
    harness.config.idleTimeout = std::chrono::milliseconds(200);
    harness.config.perRoundWriteBudget = 16;
    ASSERT_NO_FATAL_FAILURE(startAndHandshake(256));

    harness.host->setBlockWrites(true);
    harness.host->advance(harness.config.idleTimeout);
    fireDueTimer(*harness.host, *harness.conn);

    ASSERT_NE(harness.host->interestEvents() & kEventWrite, 0U);
    harness.conn->handleEvent(kEventWrite);
    EXPECT_TRUE(harness.host->outboundView().empty());
    EXPECT_FALSE(harness.host->writeShutdown());
    ASSERT_FALSE(harness.conn->isClosed());
    ASSERT_NE(harness.host->interestEvents() & kEventWrite, 0U);

    harness.host->setBlockWrites(false);
    harness.host->setMaxBytesPerWriteCall(3);
    harness.conn->handleEvent(kEventWrite);
    EXPECT_EQ(harness.host->outboundView().size(), harness.config.perRoundWriteBudget);
    EXPECT_FALSE(harness.host->writeShutdown());

    for (int round = 0; round < 8 && !harness.host->writeShutdown(); ++round) {
        ASSERT_NE(harness.host->interestEvents() & kEventWrite, 0U);
        harness.conn->handleEvent(kEventWrite);
    }
    EXPECT_EQ(harness.host->interestEvents() & kEventWrite, 0U);
    expectBidirectionalClose();
}

TEST_P(TlsIdleConnectionTest, WriteEventCannotSendBlockedCloseNotifyAtShutdownTimeout) {
    harness.config.idleTimeout = std::chrono::milliseconds(200);
    harness.config.shutdownTimeout = std::chrono::milliseconds(300);
    ASSERT_NO_FATAL_FAILURE(startAndHandshake());

    harness.host->setBlockWrites(true);
    harness.host->advance(harness.config.idleTimeout);
    fireDueTimer(*harness.host, *harness.conn);
    ASSERT_NE(harness.host->interestEvents() & kEventWrite, 0U);
    ASSERT_TRUE(harness.host->outboundView().empty());

    harness.host->advance(harness.config.shutdownTimeout);
    harness.host->setBlockWrites(false);
    harness.conn->handleEvent(kEventWrite);
    EXPECT_TRUE(harness.conn->isClosed());
    EXPECT_TRUE(harness.host->outboundView().empty());
}

TEST_P(TlsIdleConnectionTest, ContinuationCannotSendBlockedCloseNotifyAtDrainDeadline) {
    ASSERT_NO_FATAL_FAILURE(startAndHandshake());

    harness.host->setBlockWrites(true);
    const auto deadline = harness.host->now() + std::chrono::milliseconds(100);
    harness.host->beginDrain(deadline);
    harness.conn->onServerDrain(deadline);
    ASSERT_NE(harness.host->interestEvents() & kEventWrite, 0U);
    ASSERT_TRUE(harness.host->outboundView().empty());

    harness.host->setNow(deadline);
    harness.host->setBlockWrites(false);
    harness.conn->handleContinuation();
    EXPECT_TRUE(harness.conn->isClosed());
    EXPECT_TRUE(harness.host->outboundView().empty());
}

TEST_P(TlsIdleConnectionTest, ShutdownTimeoutClosesIdleConnectionWhenPeerRemainsSilent) {
    harness.config.idleTimeout = std::chrono::milliseconds(200);
    harness.config.shutdownTimeout = std::chrono::milliseconds(300);
    ASSERT_NO_FATAL_FAILURE(startAndHandshake());

    harness.host->advance(harness.config.idleTimeout);
    fireDueTimer(*harness.host, *harness.conn);
    ASSERT_TRUE(harness.host->writeShutdown());
    EXPECT_FALSE(harness.conn->isClosed());

    const auto deadline = harness.host->now() + harness.config.shutdownTimeout;
    EXPECT_EQ(harness.host->activeTimer(), deadline);
    harness.host->setNow(deadline);
    fireDueTimer(*harness.host, *harness.conn);
    EXPECT_TRUE(harness.conn->isClosed());
    EXPECT_TRUE(harness.host->wireClosed());
}

TEST_P(TlsIdleConnectionTest, DrainDeadlineClosesIdleConnectionWhenPeerRemainsSilent) {
    harness.config.shutdownTimeout = std::chrono::seconds(5);
    ASSERT_NO_FATAL_FAILURE(startAndHandshake());

    const auto deadline = harness.host->now() + std::chrono::seconds(1);
    harness.host->beginDrain(deadline);
    harness.conn->onServerDrain(deadline);
    ASSERT_TRUE(harness.host->writeShutdown());
    EXPECT_FALSE(harness.conn->isClosed());

    EXPECT_EQ(harness.host->activeTimer(), deadline);
    harness.host->setNow(deadline);
    fireDueTimer(*harness.host, *harness.conn);
    EXPECT_TRUE(harness.conn->isClosed());
    EXPECT_TRUE(harness.host->wireClosed());
}

INSTANTIATE_TEST_SUITE_P(TlsVersions,
                         TlsIdleConnectionTest,
                         testing::Values(TLS1_2_VERSION, TLS1_3_VERSION),
                         [](const testing::TestParamInfo<int>& info) {
                             return info.param == TLS1_2_VERSION ? "Tls12" : "Tls13";
                         });

TEST(ConnectionUnitTest, TlsActiveCloseDiscardsViaWireInputUntilCloseNotifyThenZeroCopy) {
    TlsConnectionHarness h(ServerConfig{}, TlsVersion::kTls1_3);
    h.config.shutdownTimeout = std::chrono::milliseconds(5000);
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/bye", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("bye");
    }));
    h.init(sharedTestCerts());
    h.conn->start();

    MemoryBioTlsClient client(TLS1_3_VERSION, TLS1_3_VERSION);
    ASSERT_TRUE(client.valid());
    h.completeHandshake(client);

    ASSERT_TRUE(client.writePlaintext(
        "GET /bye HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
    const std::string reply = h.exchangeAndRead(client);
    EXPECT_NE(reply.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(reply.find("\r\n\r\nbye"), std::string::npos);
    EXPECT_TRUE(client.receivedCloseNotify());
    EXPECT_TRUE(h.host->writeShutdown());
    EXPECT_FALSE(h.conn->isClosed());

    // Before client close_notify: incoming TLS application data is fed through
    // wireInputBuffer / TlsTransport discard (zero-copy discardWire NOT used yet).
    const std::size_t discardCallsBefore = h.host->discardWireCalls();
    ASSERT_TRUE(client.writePlaintext("trailing-encrypted-payload"));
    const std::string trailingCiphertext = client.drainWire();
    ASSERT_FALSE(trailingCiphertext.empty());
    h.host->pushInbound(trailingCiphertext);
    h.conn->handleEvent(kEventRead);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_EQ(h.host->discardWireCalls(), discardCallsBefore);

    // Send client close_notify -> TlsTransport observes peerCloseReceived().
    (void)client.shutdown();
    const std::string closeNotifyCiphertext = client.drainWire();
    ASSERT_FALSE(closeNotifyCiphertext.empty());
    h.host->pushInbound(closeNotifyCiphertext);
    h.conn->handleEvent(kEventRead);
    EXPECT_FALSE(h.conn->isClosed());

    // After peer close_notify: subsequent bytes take the zero-copy discardWire() path!
    h.host->pushInbound("raw-trailing-after-close-notify");
    h.conn->handleEvent(kEventRead);
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_GT(h.host->discardWireCalls(), discardCallsBefore);
    EXPECT_EQ(h.host->totalDiscardedBytes(), std::string_view("raw-trailing-after-close-notify").size());

    // Final TCP EOF closes the connection cleanly.
    h.host->pushInboundEof();
    h.conn->handleEvent(kEventRead | kEventRdHup);
    EXPECT_TRUE(h.conn->isClosed());
    EXPECT_TRUE(h.host->wireClosed());
}

TEST(ConnectionUnitTest, Tls12DrainingOutputDisablesReadInterestOnNormalProgressAndCompletesDrain) {
    ServerConfig cfg;
    cfg.perRoundWriteBudget = 64 * 1024;
    TlsConnectionHarness h(cfg, TlsVersion::kTls1_2);
    ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/bye", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody(std::string(4096, 'Z'));
    }));
    h.init(sharedTestCerts());
    h.conn->start();

    MemoryBioTlsClient client(TLS1_2_VERSION, TLS1_2_VERSION);
    ASSERT_TRUE(client.valid());
    h.completeHandshake(client);
    ASSERT_EQ(client.version(), TLS1_2_VERSION);

    // Block outbound socket writes so Connection stays in State::kDrainingOutput after
    // queuing the TLS 1.2 response + close_notify (while lastReadWantedMoreWire_ == true).
    h.host->setBlockWrites(true);
    ASSERT_TRUE(client.writePlaintext(
        "GET /bye HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
    h.host->pushInbound(client.drainWire());
    h.conn->handleEvent(kEventRead);

    // In kDrainingOutput without WireReadNeed::kForWrite, kEventRead MUST be disabled and
    // kEventWrite enabled so kForProgress does not keep reading while draining output.
    EXPECT_FALSE(h.conn->isClosed());
    EXPECT_EQ(h.conn->epollEvents() & (kEventRead | kEventRdHup), 0U);
    EXPECT_NE(h.conn->epollEvents() & kEventWrite, 0U);
    EXPECT_FALSE(h.host->writeShutdown());

    // Unblock writes and complete drain; client receives the full body + close_notify.
    h.host->setBlockWrites(false);
    h.conn->handleEvent(kEventWrite);
    EXPECT_TRUE(h.host->writeShutdown());

    client.feedWire(h.host->takeOutbound());
    const std::string reply = client.readPlaintext();
    EXPECT_NE(reply.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(reply.find(std::string(4096, 'Z')), std::string::npos);
    EXPECT_TRUE(client.receivedCloseNotify());
}

TEST(ConnectionUnitTest, SharedLoopScratchBufferStaysIsolatedAcrossConnectionsAndShrinksAfterLargeResponse) {
    ServerConfig cfg;
    cfg.perRoundWriteBudget = 256 * 1024;
    const std::string largeBody(80 * 1024, 'L');

    // Declare sharedScratch before harnesses to mirror EventLoop destruction order.
    httpserver::Buffer sharedScratch;

    PlainConnectionHarness h1(cfg);
    ASSERT_TRUE(h1.router.Get("/large", [&largeBody](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody(largeBody);
    }));
    ASSERT_TRUE(h1.router.Post("/echo", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody(std::string(ctx.request.body()));
    }));
    h1.init();

    PlainConnectionHarness h2(cfg);
    ASSERT_TRUE(h2.router.Get("/small", [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        ctx.response.setBody("ok");
    }));
    h2.init();

    // Both connections share one per-loop scratch buffer, matching EventLoop ownership.
    h1.host->setSharedResponseScratchBuffer(&sharedScratch);
    h2.host->setSharedResponseScratchBuffer(&sharedScratch);
    h1.conn->start();
    h2.conn->start();

    // 1. Connection 1 sends an 80 KiB response (> Buffer::kShrinkThreshold); scratch must
    // be emptied and shrunk back to kInitialSize immediately on return.
    h1.host->pushInbound("GET /large HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h1.conn->handleEvent(kEventRead);
    EXPECT_EQ(h1.host->takeOutbound(),
              "HTTP/1.1 200 OK\r\n"
              "connection: keep-alive\r\n"
              "content-length: 81920\r\n"
              "\r\n" +
                  largeBody);
    EXPECT_TRUE(sharedScratch.empty());
    EXPECT_LE(sharedScratch.capacity(), httpserver::Buffer::kShrinkThreshold);

    // 2. Connection 2 immediately reuses the same scratch buffer with zero bleed.
    h2.host->pushInbound("GET /small HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h2.conn->handleEvent(kEventRead);
    EXPECT_EQ(h2.host->takeOutbound(),
              "HTTP/1.1 200 OK\r\n"
              "connection: keep-alive\r\n"
              "content-length: 2\r\n"
              "\r\n"
              "ok");
    EXPECT_TRUE(sharedScratch.empty());

    // 3. Connection 1 handles Expect: 100-continue and then malformed 400 error.
    h1.host->pushInbound(
        "POST /echo HTTP/1.1\r\nHost: localhost\r\nExpect: 100-continue\r\nContent-Length: 5\r\n\r\n");
    h1.conn->handleEvent(kEventRead);
    EXPECT_EQ(h1.host->takeOutbound(), "HTTP/1.1 100 Continue\r\n\r\n");

    h1.host->pushInbound("hello");
    h1.conn->handleEvent(kEventRead);
    EXPECT_EQ(h1.host->takeOutbound(),
              "HTTP/1.1 200 OK\r\n"
              "connection: keep-alive\r\n"
              "content-length: 5\r\n"
              "\r\n"
              "hello");

    h1.host->pushInbound("GET /bad HTTP/1.1\r\n\r\n");
    h1.conn->handleEvent(kEventRead);
    EXPECT_EQ(h1.host->takeOutbound(),
              "HTTP/1.1 400 Bad Request\r\n"
              "connection: close\r\n"
              "content-length: 11\r\n"
              "\r\n"
              "Bad Request");
    EXPECT_TRUE(h1.host->writeShutdown());
    EXPECT_TRUE(sharedScratch.empty());

    // 4. Connection 2 still sends a clean response after Connection 1's error close.
    h2.host->pushInbound("GET /small HTTP/1.1\r\nHost: localhost\r\n\r\n");
    h2.conn->handleEvent(kEventRead);
    EXPECT_EQ(h2.host->takeOutbound(),
              "HTTP/1.1 200 OK\r\n"
              "connection: keep-alive\r\n"
              "content-length: 2\r\n"
              "\r\n"
              "ok");
}

TEST(ConnectionUnitTest, IoLoopUnhandledExceptionLogsErrorAndAccess500AndClosesConnection) {
    httpserver::AsyncLoggerConfig logCfg;
    logCfg.mode = httpserver::LogMode::kSyncStderr;
    logCfg.minLevel = httpserver::LogLevel::kInfo;
    auto logger = std::make_shared<httpserver::AsyncLogger>(logCfg);
    ASSERT_TRUE(logger->start());

    // 1. Handler throws std::runtime_error with control chars in message.
    {
        ServerConfig cfg;
        cfg.logger = logger;
        cfg.shutdownTimeout = std::chrono::milliseconds(0);
        PlainConnectionHarness h(cfg);
        ASSERT_TRUE(h.middleware.use(
            std::make_shared<httpserver::AccessLogMiddleware>(logger, httpserver::LogLevel::kInfo)));
        ASSERT_TRUE(h.router.addRoute(HttpMethod::kPost, "/boom/std", [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("secret");
            throw std::runtime_error("db failure\r\nforged");
        }));
        h.init();
        h.conn->start();

        testing::internal::CaptureStderr();
        h.host->pushInbound("POST /boom/std HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        const std::string output = testing::internal::GetCapturedStderr();

        const std::string out = h.host->takeOutbound();
        EXPECT_NE(out.find("HTTP/1.1 500 Internal Server Error\r\n"), std::string::npos) << out;
        EXPECT_NE(out.find("connection: close\r\n"), std::string::npos) << out;
        EXPECT_EQ(out.find("secret"), std::string::npos) << out;
        EXPECT_EQ(out.find("db failure"), std::string::npos) << out;
        EXPECT_TRUE(h.conn->isClosed());

        EXPECT_NE(output.find("[ERROR]"), std::string::npos) << output;
        EXPECT_NE(output.find("method=POST"), std::string::npos) << output;
        EXPECT_NE(output.find("path=/boom/std"), std::string::npos) << output;
        EXPECT_NE(output.find("db failure\\r\\nforged"), std::string::npos) << output;
        EXPECT_EQ(output.find('\r'), std::string::npos) << output;
        EXPECT_NE(output.find("access method=POST path=/boom/std status=500 "), std::string::npos)
            << output;
    }

    // 2. Middleware throws unknown non-std::exception.
    {
        ServerConfig cfg;
        cfg.logger = logger;
        cfg.shutdownTimeout = std::chrono::milliseconds(0);
        PlainConnectionHarness h(cfg);
        ASSERT_TRUE(h.middleware.use(
            std::make_shared<httpserver::AccessLogMiddleware>(logger, httpserver::LogLevel::kInfo)));
        ASSERT_TRUE(h.middleware.use([](RequestContext&, httpserver::Next&) { throw 42; }));
        ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/boom/unknown", [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
        }));
        h.init();
        h.conn->start();

        testing::internal::CaptureStderr();
        h.host->pushInbound("GET /boom/unknown HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);
        const std::string output = testing::internal::GetCapturedStderr();

        const std::string out = h.host->takeOutbound();
        EXPECT_NE(out.find("HTTP/1.1 500 Internal Server Error\r\n"), std::string::npos) << out;
        EXPECT_NE(out.find("connection: close\r\n"), std::string::npos) << out;
        EXPECT_TRUE(h.conn->isClosed());

        EXPECT_NE(output.find("[ERROR]"), std::string::npos) << output;
        EXPECT_NE(output.find("method=GET"), std::string::npos) << output;
        EXPECT_NE(output.find("path=/boom/unknown"), std::string::npos) << output;
        EXPECT_NE(output.find("unknown exception"), std::string::npos) << output;
        EXPECT_NE(output.find("access method=GET path=/boom/unknown status=500 "),
                  std::string::npos)
            << output;
    }

    // 3. Unconfigured logger still isolates exceptions cleanly without crashing.
    {
        ServerConfig cfg;
        cfg.shutdownTimeout = std::chrono::milliseconds(0);
        PlainConnectionHarness h(cfg);
        ASSERT_TRUE(h.router.addRoute(HttpMethod::kGet, "/boom/nolog", [](RequestContext&) {
            throw std::runtime_error("no logger attached");
        }));
        h.init();
        h.conn->start();

        h.host->pushInbound("GET /boom/nolog HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);

        const std::string out = h.host->takeOutbound();
        EXPECT_NE(out.find("HTTP/1.1 500 Internal Server Error\r\n"), std::string::npos) << out;
        EXPECT_NE(out.find("connection: close\r\n"), std::string::npos) << out;
        EXPECT_TRUE(h.conn->isClosed());
    }

    logger->stop();
}

TEST(ConnectionUnitTest, PlaintextDirectWriteZeroCopyAndTailQueueingPreservesContract) {
    auto isPointerInRange = [](const char* ptr, const char* begin, const char* end) noexcept {
        return std::greater_equal<const char*>{}(ptr, begin) &&
               std::less<const char*>{}(ptr, end);
    };

    // 1. Queue-empty plaintext response writes directly from responseScratchBuffer
    //    without copying through wireOutputBuffer_.
    {
        httpserver::Buffer sharedScratch(httpserver::Buffer::kInitialSize);
        const char* scratchBegin = sharedScratch.writableData();
        const char* scratchEnd = scratchBegin + sharedScratch.writableBytes();

        ServerConfig cfg;
        cfg.perRoundWriteBudget = 4096;
        cfg.writeStallTimeout = std::chrono::milliseconds(5000);
        PlainConnectionHarness h(cfg);
        ASSERT_TRUE(h.router.Get("/ping", [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("pong");
        }));
        h.init();
        h.host->setSharedResponseScratchBuffer(&sharedScratch);
        h.conn->start();

        h.host->pushInbound("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);

        EXPECT_EQ(h.host->writeWireCalls(), 1U);
        ASSERT_NE(h.host->lastWriteDataPtr(), nullptr);
        EXPECT_TRUE(isPointerInRange(h.host->lastWriteDataPtr(), scratchBegin, scratchEnd));
        EXPECT_EQ(h.conn->totalOutboundPending(), 0U);
        EXPECT_EQ(h.host->interestEvents() & kEventWrite, 0U);
        const std::string out = h.host->takeOutbound();
        EXPECT_NE(out.find("\r\n\r\npong"), std::string::npos);
        EXPECT_EQ(h.metrics.totalBytesOut.load(), out.size());
    }

    // 2. Per-round write budget caps direct write and enqueues only the tail,
    //    arming writeStallTimeout and flushing the exact remainder on kEventWrite.
    {
        httpserver::Buffer sharedScratch(httpserver::Buffer::kInitialSize);
        const char* scratchBegin = sharedScratch.writableData();
        const char* scratchEnd = scratchBegin + sharedScratch.writableBytes();

        ServerConfig cfg;
        cfg.perRoundWriteBudget = 32;
        cfg.idleTimeout = std::chrono::milliseconds(60000);
        cfg.writeStallTimeout = std::chrono::milliseconds(4000);
        PlainConnectionHarness h(cfg);
        const std::string body(100, 'Q');
        ASSERT_TRUE(h.router.Get("/chunked", [&body](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody(body);
        }));
        h.init();
        h.host->setSharedResponseScratchBuffer(&sharedScratch);
        h.conn->start();

        const auto t0 = h.host->now();
        h.host->pushInbound("GET /chunked HTTP/1.1\r\nHost: localhost\r\n\r\n");
        h.conn->handleEvent(kEventRead);

        // First write came directly from scratch and stopped at 32-byte budget.
        ASSERT_NE(h.host->lastWriteDataPtr(), nullptr);
        EXPECT_TRUE(isPointerInRange(h.host->lastWriteDataPtr(), scratchBegin, scratchEnd));
        EXPECT_EQ(h.host->outboundView().size(), 32U);
        EXPECT_GT(h.conn->totalOutboundPending(), 0U);
        EXPECT_NE(h.host->interestEvents() & kEventWrite, 0U);
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), t0 + cfg.writeStallTimeout);

        // Subsequent kEventWrite flushes queued tail from wireOutputBuffer_ (not scratch).
        h.host->resetWriteObservation();
        while (h.conn->totalOutboundPending() > 0) {
            h.conn->handleEvent(kEventWrite);
        }
        ASSERT_NE(h.host->lastWriteDataPtr(), nullptr);
        EXPECT_FALSE(isPointerInRange(h.host->lastWriteDataPtr(), scratchBegin, scratchEnd));
        EXPECT_EQ(h.host->interestEvents() & kEventWrite, 0U);
        const std::string out = h.host->takeOutbound();
        EXPECT_NE(out.find("\r\n\r\n" + body), std::string::npos);
        EXPECT_EQ(h.metrics.totalBytesOut.load(), out.size());
    }

    // 3. Direct send() on empty queue with immediate EAGAIN queues entire buffer and
    //    subsequent send() on non-empty queue never bypasses FIFO or resets writeStallTimeout.
    {
        ServerConfig cfg;
        cfg.perRoundWriteBudget = 64;
        cfg.writeStallTimeout = std::chrono::milliseconds(3000);
        cfg.idleTimeout = std::chrono::milliseconds(60000);
        PlainConnectionHarness h(cfg);
        h.init();
        h.conn->start();

        const auto t0 = h.host->now();
        h.host->setBlockWrites(true);
        ASSERT_TRUE(h.conn->send("FIRST-"));
        EXPECT_EQ(h.conn->totalOutboundPending(), 6U);
        ASSERT_TRUE(h.host->activeTimer().has_value());
        EXPECT_EQ(*h.host->activeTimer(), t0 + cfg.writeStallTimeout);

        h.host->advance(std::chrono::milliseconds(1000));
        h.host->setBlockWrites(false);
        // Queue is non-empty so direct write MUST NOT bypass queued "FIRST-".
        ASSERT_TRUE(h.conn->send("SECOND"));
        EXPECT_TRUE(h.host->outboundView().empty());
        EXPECT_EQ(h.conn->totalOutboundPending(), 12U);
        EXPECT_EQ(*h.host->activeTimer(), t0 + cfg.writeStallTimeout);

        h.conn->handleEvent(kEventWrite);
        EXPECT_EQ(h.host->takeOutbound(), "FIRST-SECOND");
        EXPECT_EQ(h.conn->totalOutboundPending(), 0U);
    }

    // 4. TLS connection never bypasses encryption via direct wire write.
    {
        httpserver::Buffer sharedScratch(httpserver::Buffer::kInitialSize);
        const char* scratchBegin = sharedScratch.writableData();
        const char* scratchEnd = scratchBegin + sharedScratch.writableBytes();

        ServerConfig cfg;
        TlsConnectionHarness h(cfg);
        ASSERT_TRUE(h.router.Get("/tls-ping", [](RequestContext& ctx) {
            ctx.response.setStatus(HttpStatus::kOk);
            ctx.response.setBody("secret-pong");
        }));
        h.init(sharedTestCerts());
        h.host->setSharedResponseScratchBuffer(&sharedScratch);
        h.conn->start();
        MemoryBioTlsClient client;
        ASSERT_TRUE(client.valid());
        h.completeHandshake(client);

        h.host->resetWriteObservation();
        ASSERT_TRUE(client.writePlaintext("GET /tls-ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        const std::string reply = h.exchangeAndRead(client);
        EXPECT_NE(reply.find("\r\n\r\nsecret-pong"), std::string::npos);
        ASSERT_NE(h.host->lastWriteDataPtr(), nullptr);
        EXPECT_FALSE(isPointerInRange(h.host->lastWriteDataPtr(), scratchBegin, scratchEnd));
    }
}

} // namespace
