#include "httpserver/net/server.h"
#include "http_test_helpers.h"
#include "tls_test_helpers.h"

#include <gtest/gtest.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using httpserver::Server;
using httpserver::ServerConfig;
using httpserver::TlsConfig;
using httpserver::TlsVersion;
using httpserver::test_util::connectLoopback;
using httpserver::test_util::RawHttpResponse;
using httpserver::test_util::ScopedFd;
using httpserver::test_util::TempTlsCertFiles;
using httpserver::test_util::waitForEof;
using httpserver::test_util::waitUntilActiveConnectionsZero;

class TlsClientSocket {
public:
    TlsClientSocket(std::uint16_t port,
                    int minVersion = TLS1_2_VERSION,
                    int maxVersion = TLS1_3_VERSION,
                    int rcvBufBytes = 0,
                    int timeoutSec = 5)
        : fd_(connectLoopback(port, rcvBufBytes, timeoutSec)) {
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
        if (ssl_ == nullptr) {
            return;
        }
        if (SSL_set_fd(ssl_, fd_.fd) != 1) {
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
    int fd() const noexcept { return fd_.fd; }
    bool receivedCloseNotify() const noexcept { return peerCloseNotify_; }
    int version() const noexcept { return ssl_ != nullptr ? SSL_version(ssl_) : 0; }

    bool connectTls() {
        if (!initialized_) {
            return false;
        }
        return SSL_connect(ssl_) == 1;
    }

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
            const int err = SSL_get_error(ssl_, r);
            if (err == SSL_ERROR_ZERO_RETURN) {
                peerCloseNotify_ = true;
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
            const int err = SSL_get_error(ssl_, r);
            if (err == SSL_ERROR_ZERO_RETURN) {
                peerCloseNotify_ = true;
            }
            return false;
        }

        out.body = carry.substr(0, contentLength);
        carry.erase(0, contentLength);
        return true;
    }

    bool waitForCloseNotify() {
        if (peerCloseNotify_) {
            return true;
        }
        char buf[1024];
        for (;;) {
            std::size_t n = 0;
            const int r = SSL_read_ex(ssl_, buf, sizeof(buf), &n);
            if (r == 1) {
                continue;
            }
            const int err = SSL_get_error(ssl_, r);
            if (err == SSL_ERROR_ZERO_RETURN) {
                peerCloseNotify_ = true;
                return true;
            }
            return false;
        }
    }

    int shutdown() {
        return SSL_shutdown(ssl_);
    }

    bool waitForTcpEof() {
        return waitForEof(fd_.fd);
    }

    void closeRawWithoutShutdown() {
        // Free SSL* without sending close_notify so server observes bare TCP EOF.
        if (ssl_ != nullptr) {
            SSL_free(ssl_);
            ssl_ = nullptr;
        }
        fd_.reset();
    }

private:
    ScopedFd fd_;
    SSL_CTX* ctx_ = nullptr;
    SSL* ssl_ = nullptr;
    bool initialized_ = false;
    bool peerCloseNotify_ = false;
};

void registerHttpsTestRoutes(Server& server) {
    ASSERT_TRUE(server.Get("/ping", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        (void)ctx.response.setHeader("Content-Type", "text/plain");
        ctx.response.setBody("pong");
    }));
    ASSERT_TRUE(server.Post("/echo", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        (void)ctx.response.setHeader("Content-Type", "application/octet-stream");
        ctx.response.setBody(std::string(ctx.request.body()));
    }));
    ASSERT_TRUE(server.Get("/large256k", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        (void)ctx.response.setHeader("Content-Type", "application/octet-stream");
        ctx.response.setBody(std::string(256 * 1024, 'T'));
    }));
    ASSERT_TRUE(server.Get("/blob2m", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        (void)ctx.response.setHeader("Content-Type", "application/octet-stream");
        ctx.response.setBody(std::string(2 * 1024 * 1024, 'S'));
    }));
}

ServerConfig makeTlsServerConfig(const TempTlsCertFiles& certs,
                                 std::optional<TlsVersion> maxVersion,
                                 std::size_t ioThreads = 2) {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.ioThreads = ioThreads;
    cfg.drainTimeout = std::chrono::milliseconds(500);
    cfg.shutdownTimeout = std::chrono::milliseconds(500);

    TlsConfig tls;
    tls.certChainFile = certs.certPath();
    tls.privateKeyFile = certs.keyPath();
    tls.maxProtocolVersion = maxVersion;
    cfg.tls = std::move(tls);
    return cfg;
}

void runConcurrentTlsClients(std::uint16_t port, int tlsVersion, int clientCount) {
    std::atomic<int> failures{0};
    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(clientCount));
    for (int i = 0; i < clientCount; ++i) {
        threads.emplace_back([port, tlsVersion, &failures]() {
            TlsClientSocket client(port, tlsVersion, tlsVersion);
            if (!client.valid() || !client.connectTls() || client.version() != tlsVersion) {
                failures.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            std::string carry;
            RawHttpResponse resp;
            if (!client.sendAll(
                    "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n") ||
                !client.readHttpResponse(carry, true, resp) ||
                resp.body != "pong" ||
                !client.waitForCloseNotify()) {
                failures.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            (void)client.shutdown();
            if (!client.waitForTcpEof()) {
                failures.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }
    for (std::thread& t : threads) {
        t.join();
    }
    EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
}

TEST(HttpsTlsTest, FailsFastOnInvalidTlsConfigAndRecordHeadroom) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    // Missing cert/key.
    {
        ServerConfig cfg = makeTlsServerConfig(certs, TlsVersion::kTls1_3, 1);
        cfg.tls->certChainFile = "/nonexistent/cert.pem";
        Server server(cfg);
        EXPECT_FALSE(server.start());
    }

    // Mismatched cert/key.
    {
        ServerConfig cfg = makeTlsServerConfig(certs, TlsVersion::kTls1_3, 1);
        cfg.tls->privateKeyFile = certs.otherKeyPath();
        Server server(cfg);
        EXPECT_FALSE(server.start());
    }

    // Encrypted PEM private key must fail immediately without prompting /dev/tty.
    {
        ServerConfig cfg = makeTlsServerConfig(certs, TlsVersion::kTls1_3, 1);
        cfg.tls->privateKeyFile = certs.encryptedKeyPath();
        Server server(cfg);
        std::string err;
        EXPECT_FALSE(server.start(&err));
        EXPECT_FALSE(err.empty());
        EXPECT_NE(err.find("SSL_CTX_use_PrivateKey_file"), std::string::npos) << err;
        EXPECT_NE(err.find("passphrase"), std::string::npos) << err;
    }

    // readHighWaterMark < maxHeaderBytes + kTlsRecordHeadroom.
    {
        ServerConfig cfg = makeTlsServerConfig(certs, TlsVersion::kTls1_3, 1);
        cfg.parserLimits.maxHeaderBytes = 64 * 1024;
        cfg.readHighWaterMark = 64 * 1024;
        Server server(cfg);
        EXPECT_FALSE(server.start());
    }
}

TEST(HttpsTlsTest, Tls12EndToEndKeepAliveLargeResponseAndGracefulClose) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    ServerConfig cfg = makeTlsServerConfig(certs, TlsVersion::kTls1_2, 2);
    // Force multiple continuation rounds for the 256 KiB response.
    cfg.perRoundWriteBudget = 16384;
    Server server(cfg);
    registerHttpsTestRoutes(server);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();
    ASSERT_GT(port, 0);

    // TLS 1.1 client MUST be rejected by server minimum TLS 1.2 policy.
    {
        TlsClientSocket oldClient(port, TLS1_1_VERSION, TLS1_1_VERSION);
        ASSERT_TRUE(oldClient.valid());
        EXPECT_FALSE(oldClient.connectTls());
    }

    // Single TLS 1.2 Keep-Alive connection: GET + POST + 256 KiB GET + Connection: close.
    {
        TlsClientSocket client(port, TLS1_2_VERSION, TLS1_3_VERSION);
        ASSERT_TRUE(client.valid());
        ASSERT_TRUE(client.connectTls());
        EXPECT_EQ(client.version(), TLS1_2_VERSION);

        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(client.sendAll("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ASSERT_TRUE(client.readHttpResponse(carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "pong");

        const std::string payload(32 * 1024, 'E');
        const std::string postReq =
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
            std::to_string(payload.size()) + "\r\n\r\n" + payload;
        ASSERT_TRUE(client.sendAll(postReq));
        ASSERT_TRUE(client.readHttpResponse(carry, true, resp));
        EXPECT_EQ(resp.body, payload);

        ASSERT_TRUE(client.sendAll(
            "GET /large256k HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
        ASSERT_TRUE(client.readHttpResponse(carry, true, resp));
        EXPECT_EQ(resp.body.size(), 256U * 1024U);
        EXPECT_EQ(resp.body, std::string(256 * 1024, 'T'));

        EXPECT_TRUE(client.waitForCloseNotify());
        (void)client.shutdown();
        EXPECT_TRUE(client.waitForTcpEof());
    }

    // Concurrent multi-Sub-Loop TLS 1.2 clients.
    runConcurrentTlsClients(port, TLS1_2_VERSION, 8);

    EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1500)));
    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(HttpsTlsTest, Tls13EndToEndKeepAliveHalfCloseAndMultiLoopDrain) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    ServerConfig cfg = makeTlsServerConfig(certs, TlsVersion::kTls1_3, 2);
    cfg.perRoundWriteBudget = 16384;
    Server server(cfg);
    registerHttpsTestRoutes(server);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();
    ASSERT_GT(port, 0);

    // 1. TLS 1.3 Keep-Alive + 256 KiB continuation response + graceful close.
    {
        TlsClientSocket client(port, TLS1_3_VERSION, TLS1_3_VERSION);
        ASSERT_TRUE(client.valid());
        ASSERT_TRUE(client.connectTls());
        EXPECT_EQ(client.version(), TLS1_3_VERSION);

        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(client.sendAll("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ASSERT_TRUE(client.readHttpResponse(carry, true, resp));
        EXPECT_EQ(resp.body, "pong");

        ASSERT_TRUE(client.sendAll(
            "GET /large256k HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
        ASSERT_TRUE(client.readHttpResponse(carry, true, resp));
        EXPECT_EQ(resp.body.size(), 256U * 1024U);
        EXPECT_EQ(resp.body, std::string(256 * 1024, 'T'));

        EXPECT_TRUE(client.waitForCloseNotify());
        (void)client.shutdown();
        EXPECT_TRUE(client.waitForTcpEof());
    }

    // 2. TLS 1.3 client half-close (close_notify right after request) still receives full response.
    {
        TlsClientSocket client(port, TLS1_3_VERSION, TLS1_3_VERSION);
        ASSERT_TRUE(client.valid());
        ASSERT_TRUE(client.connectTls());
        EXPECT_EQ(client.version(), TLS1_3_VERSION);

        ASSERT_TRUE(client.sendAll("GET /large256k HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ASSERT_EQ(client.shutdown(), 0);

        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(client.readHttpResponse(carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body.size(), 256U * 1024U);
        EXPECT_TRUE(client.waitForCloseNotify());
        EXPECT_TRUE(client.waitForTcpEof());
    }

    // 3. Concurrent multi-Sub-Loop TLS 1.3 clients + graceful stop drain.
    runConcurrentTlsClients(port, TLS1_3_VERSION, 8);

    EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1500)));
    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(HttpsTlsTest, ServerStopSendsCloseNotifyToIdleKeepAliveClient) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    ServerConfig cfg = makeTlsServerConfig(certs, TlsVersion::kTls1_3, 2);
    cfg.drainTimeout = std::chrono::seconds(3);
    cfg.shutdownTimeout = std::chrono::seconds(5);
    Server server(cfg);
    registerHttpsTestRoutes(server);
    ASSERT_TRUE(server.start());

    TlsClientSocket client(server.boundPort(), TLS1_3_VERSION, TLS1_3_VERSION);
    ASSERT_TRUE(client.valid());
    ASSERT_TRUE(client.connectTls());
    ASSERT_TRUE(client.sendAll("GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    std::string carry;
    RawHttpResponse resp;
    ASSERT_TRUE(client.readHttpResponse(carry, true, resp));
    EXPECT_EQ(resp.body, "pong");
    EXPECT_EQ(server.activeConnections(), 1U);

    const auto start = Clock::now();
    server.stop();
    ASSERT_TRUE(client.waitForCloseNotify()) << ERR_reason_error_string(ERR_peek_last_error());
    ASSERT_EQ(client.shutdown(), 1);
    ASSERT_EQ(::shutdown(client.fd(), SHUT_WR), 0);
    server.wait();

    EXPECT_LT(Clock::now() - start, cfg.drainTimeout);
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(HttpsTlsTest, EnforcesHandshakeTimeoutWriteStallTimeoutAndUnexpectedEof) {
    TempTlsCertFiles certs;
    ASSERT_TRUE(certs.valid());

    ServerConfig cfg = makeTlsServerConfig(certs, TlsVersion::kTls1_3, 2);
    cfg.handshakeTimeout = std::chrono::milliseconds(200);
    cfg.writeStallTimeout = std::chrono::milliseconds(200);
    cfg.idleTimeout = std::chrono::milliseconds(5000);
    cfg.headerTimeout = std::chrono::milliseconds(5000);
    cfg.bodyTimeout = std::chrono::milliseconds(5000);

    Server server(cfg);
    registerHttpsTestRoutes(server);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    // 1. Raw TCP client never sends ClientHello -> handshakeTimeout closes it.
    {
        ScopedFd raw(connectLoopback(port));
        ASSERT_GE(raw.fd, 0);
        const auto start = Clock::now();
        EXPECT_TRUE(waitForEof(raw.fd));
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        EXPECT_LT(elapsedMs, 1500);
        EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
    }

    // 2. Slow TLS client stops reading 2 MiB response -> writeStallTimeout closes it.
    {
        TlsClientSocket client(port, TLS1_3_VERSION, TLS1_3_VERSION, 4096);
        ASSERT_TRUE(client.valid());
        ASSERT_TRUE(client.connectTls());
        const auto start = Clock::now();
        ASSERT_TRUE(client.sendAll("GET /blob2m HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1500)));
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        EXPECT_LT(elapsedMs, 1500);
    }

    // 3. Bare TCP EOF without close_notify -> unexpected EOF cleaned up cleanly.
    {
        TlsClientSocket client(port, TLS1_3_VERSION, TLS1_3_VERSION);
        ASSERT_TRUE(client.valid());
        ASSERT_TRUE(client.connectTls());
        client.closeRawWithoutShutdown();
        EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
    }

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

} // namespace
