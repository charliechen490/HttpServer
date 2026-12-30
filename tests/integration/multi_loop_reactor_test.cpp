#include "httpserver/net/server.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int f = -1) : fd(f) {}
    ~ScopedFd() { reset(); }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
    ScopedFd(ScopedFd&& other) noexcept : fd(other.fd) { other.fd = -1; }
    ScopedFd& operator=(ScopedFd&& other) noexcept {
        if (this != &other) {
            reset();
            fd = other.fd;
            other.fd = -1;
        }
        return *this;
    }
    void reset(int next = -1) noexcept {
        if (fd >= 0) {
            ::close(fd);
        }
        fd = next;
    }
};

struct NofileRestoreGuard {
    struct rlimit original{};
    bool active = false;

    NofileRestoreGuard() {
        if (::getrlimit(RLIMIT_NOFILE, &original) == 0) {
            active = true;
        }
    }

    ~NofileRestoreGuard() {
        if (active) {
            (void)::setrlimit(RLIMIT_NOFILE, &original);
        }
    }

    NofileRestoreGuard(const NofileRestoreGuard&) = delete;
    NofileRestoreGuard& operator=(const NofileRestoreGuard&) = delete;
};

int connectLoopback(std::uint16_t port, int rcvBufBytes = 0, int timeoutSec = 5) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }

    struct timeval tv{};
    tv.tv_sec = timeoutSec;
    tv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (rcvBufBytes > 0) {
        ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBufBytes, sizeof(rcvBufBytes));
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(fd, reinterpret_cast<const struct sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return -1;
    }
    return fd;
}

bool sendAll(int fd, std::string_view data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t n =
            ::send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return true;
}

struct RawHttpResponse {
    std::string headerBlock;
    std::string body;
};

bool readHttpResponse(int fd, std::string& carry, bool expectBody, RawHttpResponse& out) {
    out = RawHttpResponse{};
    std::size_t headerEnd = std::string::npos;
    char buf[8192];

    while ((headerEnd = carry.find("\r\n\r\n")) == std::string::npos) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            carry.append(buf, static_cast<std::size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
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
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            carry.append(buf, static_cast<std::size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }

    out.body = carry.substr(0, contentLength);
    carry.erase(0, contentLength);
    return true;
}

bool waitForEof(int fd) {
    char buf[256];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n == 0) {
            return true;
        }
        if (n > 0) {
            continue;
        }
        if (errno == EINTR) {
            continue;
        }
        return false;
    }
}

bool waitUntilActiveConnectionsZero(const httpserver::Server& server,
                                    std::chrono::milliseconds timeout) {
    const auto deadline = Clock::now() + timeout;
    while (Clock::now() < deadline) {
        if (server.activeConnections() == 0) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return server.activeConnections() == 0;
}

void testHandler(const httpserver::HttpRequest& req, httpserver::HttpResponse& resp) {
    if ((req.method() == httpserver::HttpMethod::kGet ||
         req.method() == httpserver::HttpMethod::kHead) &&
        req.rawPath() == "/ping") {
        resp.setStatus(httpserver::HttpStatus::kOk);
        (void)resp.setHeader("Content-Type", "text/plain");
        resp.setBody("pong");
        return;
    }
    if (req.method() == httpserver::HttpMethod::kPost && req.rawPath() == "/echo") {
        resp.setStatus(httpserver::HttpStatus::kOk);
        (void)resp.setHeader("Content-Type", "application/octet-stream");
        resp.setBody(std::string(req.body()));
        return;
    }
    if (req.method() == httpserver::HttpMethod::kGet && req.rawPath() == "/large256k") {
        resp.setStatus(httpserver::HttpStatus::kOk);
        (void)resp.setHeader("Content-Type", "application/octet-stream");
        resp.setBody(std::string(256 * 1024, 'L'));
        return;
    }
    if (req.method() == httpserver::HttpMethod::kGet && req.rawPath() == "/blob1m") {
        resp.setStatus(httpserver::HttpStatus::kOk);
        (void)resp.setHeader("Content-Type", "application/octet-stream");
        resp.setBody(std::string(1024 * 1024, 'B'));
        return;
    }
    if (req.method() == httpserver::HttpMethod::kGet && req.rawPath() == "/blob2m") {
        resp.setStatus(httpserver::HttpStatus::kOk);
        (void)resp.setHeader("Content-Type", "application/octet-stream");
        resp.setBody(std::string(2 * 1024 * 1024, 'W'));
        return;
    }
    if (req.method() == httpserver::HttpMethod::kGet && req.rawPath() == "/blob3m") {
        resp.setStatus(httpserver::HttpStatus::kOk);
        (void)resp.setHeader("Content-Type", "application/octet-stream");
        resp.setBody(std::string(3 * 1024 * 1024, 'S'));
        return;
    }
    resp.setStatus(httpserver::HttpStatus::kNotFound);
    resp.setBody("not found");
}

httpserver::ServerConfig makeMultiLoopConfig(std::size_t ioThreads = 2) {
    httpserver::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.ioThreads = ioThreads;
    cfg.drainTimeout = std::chrono::milliseconds(500);
    return cfg;
}

TEST(MultiLoopReactorTest, HandlesHighConcurrencyAcrossFourSubLoops) {
    httpserver::Server server(makeMultiLoopConfig(4));
    server.setRequestHandler(testHandler);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();
    ASSERT_GT(port, 0);

    constexpr int kClients = 32;
    constexpr int kRequestsPerClient = 10;
    std::atomic<int> failures{0};
    std::vector<std::thread> clients;
    clients.reserve(kClients);

    for (int i = 0; i < kClients; ++i) {
        clients.emplace_back([port, i, &failures]() {
            ScopedFd client(connectLoopback(port));
            if (client.fd < 0) {
                failures.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            std::string carry;
            const std::string payload = "client-" + std::to_string(i) + "-" + std::string(128, 'X');

            for (int r = 0; r < kRequestsPerClient; ++r) {
                const bool isLast = (r == kRequestsPerClient - 1);
                if (r % 3 == 0) {
                    std::string req = "GET /ping HTTP/1.1\r\nHost: localhost\r\n";
                    if (isLast) {
                        req += "Connection: close\r\n";
                    }
                    req += "\r\n";
                    RawHttpResponse resp;
                    if (!sendAll(client.fd, req) || !readHttpResponse(client.fd, carry, true, resp) ||
                        resp.headerBlock.find("HTTP/1.1 200 OK\r\n") == std::string::npos ||
                        resp.body != "pong") {
                        failures.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                } else if (r % 3 == 1) {
                    std::string req = "HEAD /ping HTTP/1.1\r\nHost: localhost\r\n";
                    if (isLast) {
                        req += "Connection: close\r\n";
                    }
                    req += "\r\n";
                    RawHttpResponse resp;
                    if (!sendAll(client.fd, req) || !readHttpResponse(client.fd, carry, false, resp) ||
                        resp.headerBlock.find("HTTP/1.1 200 OK\r\n") == std::string::npos ||
                        resp.headerBlock.find("content-length: 4\r\n") == std::string::npos) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                } else {
                    std::string req = "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
                                      std::to_string(payload.size()) + "\r\n";
                    if (isLast) {
                        req += "Connection: close\r\n";
                    }
                    req += "\r\n" + payload;
                    RawHttpResponse resp;
                    if (!sendAll(client.fd, req) || !readHttpResponse(client.fd, carry, true, resp) ||
                        resp.headerBlock.find("HTTP/1.1 200 OK\r\n") == std::string::npos ||
                        resp.body != payload) {
                        failures.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                }
            }
            if (!waitForEof(client.fd)) {
                failures.fetch_add(1, std::memory_order_relaxed);
            }
        });
    }

    for (std::thread& t : clients) {
        t.join();
    }

    EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);
    EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));

    server.stop();
    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(MultiLoopReactorTest, FailsFastOnNofileAndThresholdInvariants) {
    struct rlimit rl{};
    ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &rl), 0);
    if (rl.rlim_cur != RLIM_INFINITY) {
        httpserver::ServerConfig cfg = makeMultiLoopConfig(1);
        cfg.maxConnections = static_cast<std::size_t>(rl.rlim_cur);
        cfg.reservedFds = 64;
        httpserver::Server server(cfg);
        EXPECT_FALSE(server.start());
    }

    {
        httpserver::ServerConfig cfg = makeMultiLoopConfig(1);
        cfg.parserLimits.maxRequestLineBytes = 8192;
        cfg.parserLimits.maxHeaderBytes = 8192;
        httpserver::Server server(cfg);
        EXPECT_FALSE(server.start());
    }

    {
        httpserver::ServerConfig cfg = makeMultiLoopConfig(1);
        cfg.parserLimits.maxHeaderBytes = 65536;
        cfg.readHighWaterMark = 32768;
        httpserver::Server server(cfg);
        EXPECT_FALSE(server.start());
    }

    {
        httpserver::ServerConfig cfg = makeMultiLoopConfig(1);
        cfg.readHighWaterMark = 256 * 1024;
        cfg.readLowWaterMark = 256 * 1024 + 1;
        httpserver::Server server(cfg);
        EXPECT_FALSE(server.start());
    }

    {
        httpserver::ServerConfig cfg = makeMultiLoopConfig(1);
        cfg.readHighWaterMark = 256 * 1024;
        cfg.maxAppInputBytes = 128 * 1024;
        httpserver::Server server(cfg);
        EXPECT_FALSE(server.start());
    }
}

TEST(MultiLoopReactorTest, RecoversFromRealEmfileExhaustionViaAcceptBackoff) {
    NofileRestoreGuard restore;
    ASSERT_TRUE(restore.active);
    if (restore.original.rlim_cur == RLIM_INFINITY) {
        GTEST_SKIP() << "RLIMIT_NOFILE is unlimited";
    }

    // Reserve plenty of headroom above currently open descriptors (including sanitizer fds).
    std::vector<ScopedFd> probe;
    for (int i = 0; i < 64; ++i) {
        const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        ASSERT_GE(fd, 0);
        probe.emplace_back(fd);
    }
    const rlim_t targetSoft = static_cast<rlim_t>(probe.back().fd + 24);
    probe.clear();

    if (targetSoft >= restore.original.rlim_max) {
        GTEST_SKIP() << "RLIMIT_NOFILE hard limit too low for isolated EMFILE test";
    }

    struct rlimit lowered = restore.original;
    lowered.rlim_cur = targetSoft;
    ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &lowered), 0);

    httpserver::ServerConfig cfg = makeMultiLoopConfig(2);
    cfg.maxConnections = 4;
    cfg.reservedFds = 8;
    cfg.acceptBackoff = std::chrono::milliseconds(50);

    httpserver::Server server(cfg);
    server.setRequestHandler(testHandler);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    // Confirm Main Loop and Sub Loops have fully entered their event loops
    // (and initialized any lazy sanitizer runtime metadata) before exhausting fds.
    {
        ScopedFd warmup(connectLoopback(port));
        ASSERT_GE(warmup.fd, 0);
        ASSERT_TRUE(sendAll(
            warmup.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(warmup.fd, carry, true, resp));
        EXPECT_EQ(resp.body, "pong");
        EXPECT_TRUE(waitForEof(warmup.fd));
        warmup.reset();
        ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
    }

    // Exhaust all remaining process fds so accept4() hits real kernel EMFILE.
    std::vector<ScopedFd> fillers;
    for (;;) {
        const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            ASSERT_EQ(errno, EMFILE);
            break;
        }
        fillers.emplace_back(fd);
    }
    ASSERT_GE(fillers.size(), 2U);

    // Release 1 fd solely for the client socket; server accept4() then hits EMFILE.
    fillers.pop_back();
    ScopedFd client(connectLoopback(port));
    ASSERT_GE(client.fd, 0);

    // Let Main Loop observe EMFILE and enter the 50ms backoff window.
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    // Free dummy fds so the pending listen backlog connection is accepted after backoff.
    fillers.clear();

    ASSERT_TRUE(sendAll(client.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
    std::string carry;
    RawHttpResponse resp;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
    EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_EQ(resp.body, "pong");
    EXPECT_TRUE(waitForEof(client.fd));

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(MultiLoopReactorTest, EnforcesHeaderBodyAndIdleTimeouts) {
    httpserver::ServerConfig cfg = makeMultiLoopConfig(2);
    cfg.headerTimeout = std::chrono::milliseconds(150);
    cfg.bodyTimeout = std::chrono::milliseconds(150);
    cfg.idleTimeout = std::chrono::milliseconds(150);
    cfg.shutdownTimeout = std::chrono::milliseconds(200);

    httpserver::Server server(cfg);
    server.setRequestHandler(testHandler);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    // 1. headerTimeout -> 408 + close + EOF
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(client.fd, "GET /ping HTTP/1.1\r\nHost: local"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 408 Request Timeout\r\n"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 2. bodyTimeout -> 408 + close + EOF
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(client.fd,
                            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 100\r\n\r\npart"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 408 Request Timeout\r\n"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 3. idleTimeout -> EOF with zero HTTP bytes
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(MultiLoopReactorTest, WriteStallTimeoutFiresWithoutProgressAndSlidesOnRealSends) {
    httpserver::ServerConfig cfg = makeMultiLoopConfig(2);
    cfg.writeStallTimeout = std::chrono::milliseconds(200);
    cfg.idleTimeout = std::chrono::milliseconds(5000);
    cfg.headerTimeout = std::chrono::milliseconds(5000);
    cfg.bodyTimeout = std::chrono::milliseconds(5000);

    httpserver::Server server(cfg);
    server.setRequestHandler(testHandler);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    // 1. Stalled client: appends a second pipelined request mid-stall, which must NOT reset timer.
    {
        ScopedFd client(connectLoopback(port, 4096));
        ASSERT_GE(client.fd, 0);
        const auto start = Clock::now();
        ASSERT_TRUE(sendAll(client.fd, "GET /blob2m HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        // Appending more outbound data must NOT slide writeStallTimeout.
        (void)sendAll(client.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n");

        ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        EXPECT_LT(elapsedMs, 900);
    }

    // 2. Slowly reading client: real socket progress slides writeStallTimeout until full 3 MiB arrives.
    {
        ScopedFd client(connectLoopback(port, 4096));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(client.fd,
                            "GET /blob3m HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));

        const std::size_t expectedBody = 3 * 1024 * 1024;
        std::string received;
        received.reserve(expectedBody + 256);
        char buf[32 * 1024];
        const auto start = Clock::now();

        for (;;) {
            const ssize_t n = ::recv(client.fd, buf, sizeof(buf), 0);
            if (n > 0) {
                received.append(buf, static_cast<std::size_t>(n));
                if (received.size() < expectedBody) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(3));
                }
            } else if (n == 0) {
                break;
            } else if (errno == EINTR) {
                continue;
            } else {
                FAIL() << "recv failed prematurely with errno=" << errno;
            }
        }

        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        EXPECT_GT(elapsedMs, 200);
        const std::size_t hdrEnd = received.find("\r\n\r\n");
        ASSERT_NE(hdrEnd, std::string::npos);
        EXPECT_NE(received.substr(0, hdrEnd + 4).find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(received.size() - (hdrEnd + 4), expectedBody);
    }

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(MultiLoopReactorTest, DisconnectsSlowClientExceedingFourMiBOutboundHardCap) {
    httpserver::ServerConfig cfg = makeMultiLoopConfig(2);
    cfg.maxWriteBufferBytes = 4 * 1024 * 1024;
    cfg.writeStallTimeout = std::chrono::milliseconds(5000);
    cfg.idleTimeout = std::chrono::milliseconds(5000);

    httpserver::Server server(cfg);
    server.setRequestHandler(testHandler);
    ASSERT_TRUE(server.start());

    ScopedFd client(connectLoopback(server.boundPort(), 4096));
    ASSERT_GE(client.fd, 0);

    std::string pipelined;
    for (int i = 0; i < 6; ++i) {
        pipelined += "GET /blob1m HTTP/1.1\r\nHost: localhost\r\n\r\n";
    }
    const auto start = Clock::now();
    ASSERT_TRUE(sendAll(client.fd, pipelined));

    ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1500)));
    const auto elapsedMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
    EXPECT_LT(elapsedMs, 1500);

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(MultiLoopReactorTest, AllowsProgressPastReadHighWaterMarkAndEnforcesAppInputHardCap) {
    // 1. Body larger than 256 KiB readHighWaterMark must never deadlock.
    {
        httpserver::Server server(makeMultiLoopConfig(2));
        server.setRequestHandler(testHandler);
        ASSERT_TRUE(server.start());

        ScopedFd client(connectLoopback(server.boundPort()));
        ASSERT_GE(client.fd, 0);
        const std::string body(512 * 1024, 'I');
        const std::string headers =
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
            std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n";
        ASSERT_TRUE(sendAll(client.fd, headers));
        for (std::size_t off = 0; off < body.size(); off += 16384) {
            ASSERT_TRUE(sendAll(client.fd, std::string_view(body).substr(off, 16384)));
        }

        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body.size(), body.size());
        EXPECT_EQ(resp.body, body);
        EXPECT_TRUE(waitForEof(client.fd));

        server.stop();
        server.wait();
    }

    // 2. Exceeding independent maxAppInputBytes triggers abnormal close (no 431 response).
    {
        httpserver::ServerConfig cfg = makeMultiLoopConfig(2);
        cfg.parserLimits.maxRequestLineBytes = 4096;
        cfg.parserLimits.maxHeaderBytes = 16384;
        cfg.readLowWaterMark = 8192;
        cfg.readHighWaterMark = 16384;
        cfg.maxAppInputBytes = 16384;
        cfg.perRoundReadBudget = 65536;

        httpserver::Server server(cfg);
        server.setRequestHandler(testHandler);
        ASSERT_TRUE(server.start());

        ScopedFd client(connectLoopback(server.boundPort()));
        ASSERT_GE(client.fd, 0);
        const std::string burst(32 * 1024, 'A');
        (void)sendAll(client.fd, burst);

        char buf[256];
        const ssize_t n = ::recv(client.fd, buf, sizeof(buf), 0);
        if (n == 0) {
            // Clean abnormal close without HTTP response.
            SUCCEED();
        } else if (n < 0) {
            EXPECT_EQ(errno, ECONNRESET);
        } else {
            const std::string data(buf, static_cast<std::size_t>(n));
            EXPECT_EQ(data.find("431"), std::string::npos);
            FAIL() << "Expected abnormal close without HTTP response, got: " << data.substr(0, 64);
        }

        EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
        server.stop();
        server.wait();
        EXPECT_EQ(server.activeConnections(), 0U);
    }
}

TEST(MultiLoopReactorTest, HandlesHalfCloseFatalRstAndRfc9112GracefulCloseDiscard) {
    httpserver::ServerConfig cfg = makeMultiLoopConfig(2);
    cfg.shutdownTimeout = std::chrono::milliseconds(150);
    cfg.idleTimeout = std::chrono::milliseconds(5000);

    httpserver::Server server(cfg);
    server.setRequestHandler(testHandler);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    // 1. Peer half-close after sending GET /large256k still receives full 256 KiB response + EOF.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(client.fd, "GET /large256k HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ::shutdown(client.fd, SHUT_WR);

        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body.size(), 256U * 1024U);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 2. Fatal RST (SO_LINGER {1, 0}) reclaims connection cleanly.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        struct linger lg{};
        lg.l_onoff = 1;
        lg.l_linger = 0;
        ASSERT_EQ(::setsockopt(client.fd, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg)), 0);
        ASSERT_TRUE(sendAll(client.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_EQ(resp.body, "pong");
        client.reset();
        EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
    }

    // 3. RFC 9112 graceful close with trailing unread pipelined bytes delivers intact response + FIN.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(client.fd,
                            "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
                            "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "pong");
        EXPECT_TRUE(waitForEof(client.fd));
        client.reset();
        EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
    }

    // 4. Client keeps socket open after server FIN -> shutdownTimeout reclaims connection.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(client.fd,
                            "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_EQ(resp.body, "pong");
        EXPECT_TRUE(waitForEof(client.fd));
        EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
    }

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

} // namespace
