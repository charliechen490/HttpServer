#include "httpserver/net/server.h"
#include "http_test_helpers.h"
#include "tls_test_helpers.h"

#include <gtest/gtest.h>

#include <openssl/ssl.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using httpserver::ExecMode;
using httpserver::HttpStatus;
using httpserver::MetricsSnapshot;
using httpserver::Next;
using httpserver::RequestContext;
using httpserver::Server;
using httpserver::ServerConfig;
using httpserver::TlsConfig;
using httpserver::TlsVersion;
using httpserver::test_util::connectLoopback;
using httpserver::test_util::RawHttpResponse;
using httpserver::test_util::readHttpResponse;
using httpserver::test_util::ScopedFd;
using httpserver::test_util::sendAll;
using httpserver::test_util::TempTlsCertFiles;
using httpserver::test_util::waitForEof;
using httpserver::test_util::waitUntilActiveConnectionsZero;

class TlsClientSocket {
public:
    TlsClientSocket(std::uint16_t port,
                    int minVersion = TLS1_2_VERSION,
                    int maxVersion = TLS1_3_VERSION,
                    int timeoutSec = 5)
        : fd_(connectLoopback(port, 0, timeoutSec)) {
        if (fd_.fd < 0) {
            return;
        }
        ctx_ = SSL_CTX_new(TLS_client_method());
        if (ctx_ == nullptr) {
            return;
        }
        SSL_CTX_set_verify(ctx_, SSL_VERIFY_NONE, nullptr);
        if (SSL_CTX_set_min_proto_version(ctx_, minVersion) != 1 ||
            SSL_CTX_set_max_proto_version(ctx_, maxVersion) != 1) {
            return;
        }
        ssl_ = SSL_new(ctx_);
        if (ssl_ == nullptr || SSL_set_fd(ssl_, fd_.fd) != 1) {
            return;
        }
        initialized_ = true;
    }

    ~TlsClientSocket() {
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
        }
        if (ctx_ != nullptr) {
            SSL_CTX_free(ctx_);
        }
    }

    TlsClientSocket(const TlsClientSocket&) = delete;
    TlsClientSocket& operator=(const TlsClientSocket&) = delete;

    bool valid() const noexcept { return initialized_; }
    bool connectTls() { return initialized_ && SSL_connect(ssl_) == 1; }
    int version() const noexcept { return ssl_ != nullptr ? SSL_version(ssl_) : 0; }

    bool sendAll(std::string_view data) {
        std::size_t off = 0;
        while (off < data.size()) {
            std::size_t written = 0;
            const int r = SSL_write_ex(ssl_, data.data() + off, data.size() - off, &written);
            if (r != 1) {
                return false;
            }
            off += written;
        }
        return true;
    }

    bool readHttpResponse(std::string& carry, bool expectBody, RawHttpResponse& out) {
        out = RawHttpResponse{};
        std::size_t headerEnd = std::string::npos;
        char buf[16384];

        while ((headerEnd = carry.find("\r\n\r\n")) == std::string::npos) {
            std::size_t n = 0;
            const int r = SSL_read_ex(ssl_, buf, sizeof(buf), &n);
            if (r == 1) {
                carry.append(buf, n);
                continue;
            }
            return false;
        }

        out.headerBlock = carry.substr(0, headerEnd + 4);
        carry.erase(0, headerEnd + 4);
        if (!expectBody) {
            return true;
        }

        std::size_t contentLength = 0;
        const std::string key = "content-length: ";
        const std::size_t clPos = out.headerBlock.find(key);
        if (clPos != std::string::npos) {
            const std::size_t valStart = clPos + key.size();
            const std::size_t valEnd = out.headerBlock.find("\r\n", valStart);
            if (valEnd == std::string::npos) {
                return false;
            }
            contentLength = static_cast<std::size_t>(
                std::stoull(out.headerBlock.substr(valStart, valEnd - valStart)));
        }

        while (carry.size() < contentLength) {
            std::size_t n = 0;
            const int r = SSL_read_ex(ssl_, buf, sizeof(buf), &n);
            if (r == 1) {
                carry.append(buf, n);
                continue;
            }
            return false;
        }

        out.body = carry.substr(0, contentLength);
        carry.erase(0, contentLength);
        return true;
    }

private:
    ScopedFd fd_;
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
    bool initialized_ = false;
};

bool waitUntilOutstandingZero(const Server& server, std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (server.metricsSnapshot().outstandingWorkerTasks == 0) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return server.metricsSnapshot().outstandingWorkerTasks == 0;
}

bool waitUntil(const std::atomic<bool>& flag, std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (flag.load(std::memory_order_acquire)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return flag.load(std::memory_order_acquire);
}

void resetWithRst(ScopedFd& fd) {
    if (fd.fd >= 0) {
        struct linger lg{};
        lg.l_onoff = 1;
        lg.l_linger = 0;
        ::setsockopt(fd.fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
        fd.reset();
    }
}

ServerConfig makeWorkerConfig(std::size_t ioThreads,
                              std::size_t workerThreads,
                              std::size_t maxOutstandingTasks = 64) {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.ioThreads = ioThreads;
    cfg.workerThreads = workerThreads;
    cfg.maxOutstandingTasks = maxOutstandingTasks;
    cfg.drainTimeout = std::chrono::milliseconds(500);
    cfg.shutdownTimeout = std::chrono::milliseconds(500);
    return cfg;
}

TEST(WorkerPoolIntegrationTest, FailsFastOnInvalidWorkerConfig) {
    {
        ServerConfig cfg = makeWorkerConfig(1, 0, 16);
        Server server(cfg);
        ASSERT_TRUE(server.Get(
            "/work",
            [](RequestContext& ctx) { ctx.response.setBody("work"); },
            ExecMode::kWorkerPool));
        EXPECT_FALSE(server.start());
    }
    {
        ServerConfig cfg = makeWorkerConfig(1, 2, 0);
        Server server(cfg);
        EXPECT_FALSE(server.start());
    }
    {
        ServerConfig cfg = makeWorkerConfig(1, 2, 8);
        cfg.workerTimeout = std::chrono::milliseconds(-1);
        Server server(cfg);
        EXPECT_FALSE(server.start());
    }
}

TEST(WorkerPoolIntegrationTest, OffloadsFullOnionChainAndKeepsIoLoopUnblocked) {
    Server server(makeWorkerConfig(1, 2, 16));

    std::atomic<std::size_t> ioTid{0};
    std::atomic<std::size_t> workerBeforeTid{0};
    std::atomic<std::size_t> workerHandlerTid{0};
    std::atomic<std::size_t> workerAfterTid{0};

    std::promise<void> workerStarted;
    std::future<void> workerStartedFut = workerStarted.get_future();
    std::promise<void> releaseWorker;
    std::shared_future<void> releaseWorkerFut = releaseWorker.get_future().share();

    ASSERT_TRUE(server.use([&](RequestContext& ctx, Next& next) {
        const std::size_t tid = std::hash<std::thread::id>{}(std::this_thread::get_id());
        if (ctx.request.rawPath().rfind("/work/", 0) == 0) {
            workerBeforeTid.store(tid, std::memory_order_release);
            ctx.attributes.set("mw", "before");
        }
        next();
        if (ctx.request.rawPath().rfind("/work/", 0) == 0) {
            const std::size_t afterTid = std::hash<std::thread::id>{}(std::this_thread::get_id());
            workerAfterTid.store(afterTid, std::memory_order_release);
            (void)ctx.response.setHeader("X-Onion", "complete");
        }
    }));

    ASSERT_TRUE(server.Get("/ping", [&](RequestContext& ctx) {
        ioTid.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
                    std::memory_order_release);
        ctx.response.setBody("pong");
    }));

    ASSERT_TRUE(server.Get(
        "/work/:id",
        [&](RequestContext& ctx) {
            workerHandlerTid.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
                                   std::memory_order_release);
            workerStarted.set_value();
            releaseWorkerFut.wait();
            const std::string id(ctx.params.get("id").value_or(""));
            const std::string mw(ctx.attributes.get("mw").value_or(""));
            ctx.response.setBody(mw + ":" + id);
        },
        ExecMode::kWorkerPool));

    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    ScopedFd slowFd(connectLoopback(port));
    ASSERT_GE(slowFd.fd, 0);
    ASSERT_TRUE(sendAll(slowFd.fd, "GET /work/hello%20world HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_EQ(workerStartedFut.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    // While worker thread is blocked, IoLoop /ping must still respond immediately.
    ScopedFd fastFd(connectLoopback(port));
    ASSERT_GE(fastFd.fd, 0);
    ASSERT_TRUE(sendAll(fastFd.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    std::string fastCarry;
    RawHttpResponse fastResp;
    ASSERT_TRUE(readHttpResponse(fastFd.fd, fastCarry, true, fastResp));
    EXPECT_NE(fastResp.headerBlock.find("200 OK"), std::string::npos);
    EXPECT_EQ(fastResp.body, "pong");

    releaseWorker.set_value();

    std::string slowCarry;
    RawHttpResponse slowResp;
    ASSERT_TRUE(readHttpResponse(slowFd.fd, slowCarry, true, slowResp));
    EXPECT_NE(slowResp.headerBlock.find("200 OK"), std::string::npos);
    EXPECT_NE(slowResp.headerBlock.find("x-onion: complete"), std::string::npos);
    EXPECT_EQ(slowResp.body, "before:hello world");

    const std::size_t before = workerBeforeTid.load(std::memory_order_acquire);
    const std::size_t handler = workerHandlerTid.load(std::memory_order_acquire);
    const std::size_t after = workerAfterTid.load(std::memory_order_acquire);
    EXPECT_NE(before, 0U);
    EXPECT_EQ(before, handler);
    EXPECT_EQ(handler, after);
    EXPECT_NE(before, ioTid.load(std::memory_order_acquire));

    slowFd.reset();
    fastFd.reset();
    ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::seconds(2)));
    ASSERT_TRUE(waitUntilOutstandingZero(server, std::chrono::seconds(2)));

    const MetricsSnapshot snap = server.metricsSnapshot();
    EXPECT_EQ(snap.totalRequests, 2U);
    EXPECT_EQ(snap.status2xx, 2U);
    EXPECT_EQ(snap.outstandingWorkerTasks, 0U);
    EXPECT_EQ(snap.activeConnections, 0U);

    server.stop();
    server.wait();
}

TEST(WorkerPoolIntegrationTest, RejectsWith503WhenOffloadQuotaIsFull) {
    ServerConfig cfg = makeWorkerConfig(2, 2, 2);
    Server server(cfg);

    std::atomic<int> startedCount{0};
    std::promise<void> bothStarted;
    std::future<void> bothStartedFut = bothStarted.get_future();
    std::promise<void> releaseWorkers;
    std::shared_future<void> releaseWorkersFut = releaseWorkers.get_future().share();

    ASSERT_TRUE(server.Get(
        "/block",
        [&](RequestContext& ctx) {
            if (startedCount.fetch_add(1, std::memory_order_acq_rel) == 1) {
                bothStarted.set_value();
            }
            releaseWorkersFut.wait();
            ctx.response.setBody("done");
        },
        ExecMode::kWorkerPool));

    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    ScopedFd fd1(connectLoopback(port));
    ScopedFd fd2(connectLoopback(port));
    ASSERT_GE(fd1.fd, 0);
    ASSERT_GE(fd2.fd, 0);
    ASSERT_TRUE(sendAll(fd1.fd, "GET /block HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_TRUE(sendAll(fd2.fd, "GET /block HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_EQ(bothStartedFut.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 2U);

    // 3rd request hits maxOutstandingTasks=2 and receives 503 Service Unavailable.
    ScopedFd fd3(connectLoopback(port));
    ASSERT_GE(fd3.fd, 0);
    ASSERT_TRUE(sendAll(fd3.fd, "GET /block HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    std::string carry3;
    RawHttpResponse resp3;
    ASSERT_TRUE(readHttpResponse(fd3.fd, carry3, true, resp3));
    EXPECT_NE(resp3.headerBlock.find("503 Service Unavailable"), std::string::npos);
    EXPECT_NE(resp3.headerBlock.find("connection: close"), std::string::npos);
    EXPECT_TRUE(waitForEof(fd3.fd));

    // HEAD request hitting quota exhaustion suppresses body.
    ScopedFd fdHead(connectLoopback(port));
    ASSERT_GE(fdHead.fd, 0);
    ASSERT_TRUE(sendAll(fdHead.fd, "HEAD /block HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    std::string carryHead;
    RawHttpResponse respHead;
    ASSERT_TRUE(readHttpResponse(fdHead.fd, carryHead, false, respHead));
    EXPECT_NE(respHead.headerBlock.find("503 Service Unavailable"), std::string::npos);
    EXPECT_TRUE(waitForEof(fdHead.fd));

    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 2U);

    releaseWorkers.set_value();
    std::string carry1;
    std::string carry2;
    RawHttpResponse resp1;
    RawHttpResponse resp2;
    ASSERT_TRUE(readHttpResponse(fd1.fd, carry1, true, resp1));
    ASSERT_TRUE(readHttpResponse(fd2.fd, carry2, true, resp2));
    EXPECT_NE(resp1.headerBlock.find("200 OK"), std::string::npos);
    EXPECT_NE(resp2.headerBlock.find("200 OK"), std::string::npos);

    fd1.reset();
    fd2.reset();
    fd3.reset();
    fdHead.reset();
    ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::seconds(2)));
    ASSERT_TRUE(waitUntilOutstandingZero(server, std::chrono::seconds(2)));

    const MetricsSnapshot snap = server.metricsSnapshot();
    EXPECT_EQ(snap.status2xx, 2U);
    EXPECT_EQ(snap.status5xx, 2U);
    EXPECT_EQ(snap.rejected503, 2U);
    EXPECT_EQ(snap.workerTimeouts, 0U);
    EXPECT_EQ(snap.outstandingWorkerTasks, 0U);

    server.stop();
    server.wait();
}

TEST(WorkerPoolIntegrationTest, WorkerTimeoutReturns503CancelsCooperativelyAndDiscardsLateResult) {
    ServerConfig cfg = makeWorkerConfig(2, 1, 1);
    cfg.workerTimeout = std::chrono::milliseconds(150);
    Server server(cfg);

    std::promise<void> started;
    std::future<void> startedFut = started.get_future();
    std::promise<void> release;
    std::shared_future<void> releaseFut = release.get_future().share();
    std::atomic<bool> observedCancel{false};

    ASSERT_TRUE(server.Get(
        "/timeout",
        [&](RequestContext& ctx) {
            started.set_value();
            while (!ctx.isCancelled()) {
                if (releaseFut.wait_for(std::chrono::milliseconds(5)) ==
                    std::future_status::ready) {
                    break;
                }
            }
            observedCancel.store(ctx.isCancelled(), std::memory_order_release);
            // Deliberately keep running until test releases us so we verify quota stays occupied.
            releaseFut.wait();
            ctx.response.setBody("late-response");
        },
        ExecMode::kWorkerPool));

    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    ScopedFd fd(connectLoopback(port));
    ASSERT_GE(fd.fd, 0);
    ASSERT_TRUE(sendAll(fd.fd, "GET /timeout HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_EQ(startedFut.wait_for(std::chrono::seconds(5)), std::future_status::ready);

    std::string carry;
    RawHttpResponse resp;
    ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, resp));
    EXPECT_NE(resp.headerBlock.find("503 Service Unavailable"), std::string::npos);
    EXPECT_NE(resp.headerBlock.find("connection: close"), std::string::npos);
    EXPECT_TRUE(waitForEof(fd.fd));

    // Cooperative cancellation must be visible, while quota MUST remain occupied.
    EXPECT_TRUE(waitUntil(observedCancel, std::chrono::seconds(2)));
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 1U);

    // Release late worker; owning loop must discard late result and return quota to 0.
    release.set_value();
    fd.reset();
    ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::seconds(2)));
    ASSERT_TRUE(waitUntilOutstandingZero(server, std::chrono::seconds(2)));

    const MetricsSnapshot snap = server.metricsSnapshot();
    EXPECT_EQ(snap.workerTimeouts, 1U);
    EXPECT_EQ(snap.rejected503, 1U);
    EXPECT_EQ(snap.status5xx, 1U);
    EXPECT_EQ(snap.status2xx, 0U);
    EXPECT_EQ(snap.outstandingWorkerTasks, 0U);

    server.stop();
    server.wait();
}

TEST(WorkerPoolIntegrationTest, EarlyDisconnectSetsCancelAndRetainsQuotaUntilLateDiscard) {
    ServerConfig cfg = makeWorkerConfig(2, 1, 2);
    cfg.workerTimeout = std::chrono::milliseconds(0); // Disabled
    Server server(cfg);

    std::promise<void> started;
    std::future<void> startedFut = started.get_future();
    std::promise<void> release;
    std::shared_future<void> releaseFut = release.get_future().share();
    std::atomic<bool> observedCancel{false};

    ASSERT_TRUE(server.Get(
        "/cancel-on-rst",
        [&](RequestContext& ctx) {
            started.set_value();
            while (!ctx.isCancelled()) {
                if (releaseFut.wait_for(std::chrono::milliseconds(5)) ==
                    std::future_status::ready) {
                    break;
                }
            }
            observedCancel.store(ctx.isCancelled(), std::memory_order_release);
            releaseFut.wait();
            ctx.response.setBody("should-be-discarded");
        },
        ExecMode::kWorkerPool));

    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    ScopedFd fd(connectLoopback(port));
    ASSERT_GE(fd.fd, 0);
    ASSERT_TRUE(sendAll(fd.fd, "GET /cancel-on-rst HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_EQ(startedFut.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 1U);

    resetWithRst(fd);
    ASSERT_TRUE(waitUntil(observedCancel, std::chrono::seconds(2)));
    ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::seconds(2)));
    // Worker is still running: quota MUST remain 1.
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 1U);

    release.set_value();
    ASSERT_TRUE(waitUntilOutstandingZero(server, std::chrono::seconds(2)));
    EXPECT_EQ(server.metricsSnapshot().workerTimeouts, 0U);
    EXPECT_EQ(server.metricsSnapshot().status2xx, 0U);

    server.stop();
    server.wait();
}

TEST(WorkerPoolIntegrationTest, SingleFlightPipeliningPlaintextSingleAndMultiLoop) {
    for (const std::size_t ioThreads : {std::size_t{0}, std::size_t{2}}) {
        SCOPED_TRACE("ioThreads=" + std::to_string(ioThreads));
        Server server(makeWorkerConfig(ioThreads, 1, 1));

        std::atomic<int> orderSeq{0};
        std::atomic<int> aFinishedAt{0};
        std::atomic<int> bRanAt{0};
        std::atomic<int> cFinishedAt{0};
        std::promise<void> aStarted;
        std::future<void> aStartedFut = aStarted.get_future();
        std::promise<void> releaseA;
        std::shared_future<void> releaseAFut = releaseA.get_future().share();

        ASSERT_TRUE(server.Get(
            "/a",
            [&](RequestContext& ctx) {
                aStarted.set_value();
                releaseAFut.wait();
                aFinishedAt.store(++orderSeq, std::memory_order_release);
                ctx.response.setBody("resp-A");
            },
            ExecMode::kWorkerPool));

        ASSERT_TRUE(server.Get(
            "/b",
            [&](RequestContext& ctx) {
                bRanAt.store(++orderSeq, std::memory_order_release);
                ctx.response.setBody("resp-B");
            },
            ExecMode::kIoLoop));

        ASSERT_TRUE(server.Get(
            "/c",
            [&](RequestContext& ctx) {
                cFinishedAt.store(++orderSeq, std::memory_order_release);
                ctx.response.setBody("resp-C");
            },
            ExecMode::kWorkerPool));

        ASSERT_TRUE(server.start());
        ScopedFd fd(connectLoopback(server.boundPort()));
        ASSERT_GE(fd.fd, 0);

        // Send slow worker A + fast IoLoop B + second worker C in one write, then stay silent.
        const std::string pipelined =
            "GET /a HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "GET /b HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "GET /c HTTP/1.1\r\nHost: localhost\r\n\r\n";
        ASSERT_TRUE(sendAll(fd.fd, pipelined));
        ASSERT_EQ(aStartedFut.wait_for(std::chrono::seconds(5)), std::future_status::ready);

        // Give loop a chance; B must NOT run while A is in flight.
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        EXPECT_EQ(bRanAt.load(std::memory_order_acquire), 0);

        releaseA.set_value();

        std::string carry;
        RawHttpResponse respA;
        RawHttpResponse respB;
        RawHttpResponse respC;
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, respA));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, respB));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, respC));
        EXPECT_EQ(respA.body, "resp-A");
        EXPECT_EQ(respB.body, "resp-B");
        EXPECT_EQ(respC.body, "resp-C");
        EXPECT_EQ(aFinishedAt.load(std::memory_order_acquire), 1);
        EXPECT_EQ(bRanAt.load(std::memory_order_acquire), 2);
        EXPECT_EQ(cFinishedAt.load(std::memory_order_acquire), 3);

        fd.reset();
        ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::seconds(2)));
        ASSERT_TRUE(waitUntilOutstandingZero(server, std::chrono::seconds(2)));
        EXPECT_EQ(server.metricsSnapshot().totalRequests, 3U);

        server.stop();
        server.wait();
    }
}

TEST(WorkerPoolIntegrationTest, SingleFlightPipeliningTls12AndTls13) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    for (const auto maxVer : {TlsVersion::kTls1_2, TlsVersion::kTls1_3}) {
        for (const bool separateRecords : {false, true}) {
            SCOPED_TRACE(std::string(maxVer == TlsVersion::kTls1_2 ? "TLS1.2" : "TLS1.3") +
                         (separateRecords ? " two-records" : " single-record"));
            ServerConfig cfg = makeWorkerConfig(2, 1, 2);
            TlsConfig tls;
            tls.certChainFile = certs.certPath();
            tls.privateKeyFile = certs.keyPath();
            tls.maxProtocolVersion = maxVer;
            cfg.tls = tls;

            Server server(cfg);
            std::atomic<bool> bRan{false};
            std::promise<void> aStarted;
            std::future<void> aStartedFut = aStarted.get_future();
            std::promise<void> releaseA;
            std::shared_future<void> releaseAFut = releaseA.get_future().share();

            ASSERT_TRUE(server.Get(
                "/a",
                [&](RequestContext& ctx) {
                    aStarted.set_value();
                    releaseAFut.wait();
                    ctx.response.setBody("tls-A");
                },
                ExecMode::kWorkerPool));

            ASSERT_TRUE(server.Get(
                "/b",
                [&](RequestContext& ctx) {
                    bRan.store(true, std::memory_order_release);
                    ctx.response.setBody("tls-B");
                },
                ExecMode::kIoLoop));

            ASSERT_TRUE(server.start());
            const int proto = maxVer == TlsVersion::kTls1_2 ? TLS1_2_VERSION : TLS1_3_VERSION;
            TlsClientSocket client(server.boundPort(), proto, proto);
            ASSERT_TRUE(client.valid());
            ASSERT_TRUE(client.connectTls());
            EXPECT_EQ(client.version(), proto);

            const std::string reqA = "GET /a HTTP/1.1\r\nHost: localhost\r\n\r\n";
            const std::string reqB = "GET /b HTTP/1.1\r\nHost: localhost\r\n\r\n";
            if (separateRecords) {
                ASSERT_TRUE(client.sendAll(reqA));
                ASSERT_TRUE(client.sendAll(reqB));
            } else {
                ASSERT_TRUE(client.sendAll(reqA + reqB));
            }

            ASSERT_EQ(aStartedFut.wait_for(std::chrono::seconds(5)), std::future_status::ready);
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            EXPECT_FALSE(bRan.load(std::memory_order_acquire));

            releaseA.set_value();

            std::string carry;
            RawHttpResponse respA;
            RawHttpResponse respB;
            ASSERT_TRUE(client.readHttpResponse(carry, true, respA));
            ASSERT_TRUE(client.readHttpResponse(carry, true, respB));
            EXPECT_EQ(respA.body, "tls-A");
            EXPECT_EQ(respB.body, "tls-B");
            EXPECT_TRUE(bRan.load(std::memory_order_acquire));

            server.stop();
            server.wait();
            EXPECT_EQ(server.activeConnections(), 0U);
            EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 0U);
        }
    }
}

} // namespace
