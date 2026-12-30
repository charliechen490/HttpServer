#include "httpserver/net/server.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <netinet/in.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

namespace {

struct ScopedFd {
    int fd = -1;
    explicit ScopedFd(int f = -1) : fd(f) {}
    ~ScopedFd() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
    ScopedFd(const ScopedFd&) = delete;
    ScopedFd& operator=(const ScopedFd&) = delete;
};

int connectLoopback(std::uint16_t port) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return -1;
    }
    struct timeval tv{};
    tv.tv_sec = 5;
    tv.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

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
    char buf[4096];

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
    char buf[64];
    for (;;) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n == 0) {
            return true;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
}

void pingHandler(const httpserver::HttpRequest& req, httpserver::HttpResponse& resp) {
    if ((req.method() == httpserver::HttpMethod::kGet ||
         req.method() == httpserver::HttpMethod::kHead) &&
        req.rawPath() == "/ping") {
        resp.setStatus(httpserver::HttpStatus::kOk);
        (void)resp.setHeader("Content-Type", "text/plain");
        resp.setBody("pong");
        return;
    }
    if (req.method() == httpserver::HttpMethod::kGet && req.rawPath() == "/large") {
        resp.setStatus(httpserver::HttpStatus::kOk);
        (void)resp.setHeader("Content-Type", "application/octet-stream");
        resp.setBody(std::string(256 * 1024, 'L'));
        return;
    }
    resp.setStatus(httpserver::HttpStatus::kNotFound);
    resp.setBody("not found");
}

httpserver::ServerConfig makeTestConfig() {
    httpserver::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.ioThreads = 0;
    cfg.drainTimeout = std::chrono::milliseconds(300);
    return cfg;
}

TEST(SingleLoopHttpTest, ServesKeepAliveGetAndHeadPingOnEphemeralPort) {
    httpserver::Server server(makeTestConfig());
    server.setRequestHandler(pingHandler);
    ASSERT_TRUE(server.start());
    ASSERT_GT(server.boundPort(), 0);

    ScopedFd client(connectLoopback(server.boundPort()));
    ASSERT_GE(client.fd, 0);
    std::string carry;

    // 1. GET /ping Keep-Alive
    ASSERT_TRUE(sendAll(client.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    RawHttpResponse r1;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r1));
    EXPECT_NE(r1.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(r1.headerBlock.find("content-length: 4\r\n"), std::string::npos);
    EXPECT_NE(r1.headerBlock.find("connection: keep-alive\r\n"), std::string::npos);
    EXPECT_EQ(r1.body, "pong");

    // 2. HEAD /ping Keep-Alive (must emit zero body bytes)
    ASSERT_TRUE(sendAll(client.fd, "HEAD /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    RawHttpResponse r2;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, false, r2));
    EXPECT_NE(r2.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(r2.headerBlock.find("content-length: 4\r\n"), std::string::npos);
    EXPECT_NE(r2.headerBlock.find("connection: keep-alive\r\n"), std::string::npos);
    EXPECT_TRUE(carry.empty());

    // 3. Subsequent GET /ping proves Keep-Alive framing remained synchronized.
    ASSERT_TRUE(sendAll(client.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    RawHttpResponse r3;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r3));
    EXPECT_NE(r3.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_EQ(r3.body, "pong");

    // 4. Connection: close cleanly closes socket after final response.
    ASSERT_TRUE(sendAll(
        client.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
    RawHttpResponse r4;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r4));
    EXPECT_NE(r4.headerBlock.find("connection: close\r\n"), std::string::npos);
    EXPECT_EQ(r4.body, "pong");
    EXPECT_TRUE(waitForEof(client.fd));

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(SingleLoopHttpTest, ServesPipelinedGetHeadAndLargeResponseOnOneConnection) {
    httpserver::Server server(makeTestConfig());
    server.setRequestHandler(pingHandler);
    ASSERT_TRUE(server.start());

    ScopedFd client(connectLoopback(server.boundPort()));
    ASSERT_GE(client.fd, 0);
    std::string carry;

    ASSERT_TRUE(sendAll(
        client.fd,
        "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"
        "HEAD /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"
        "GET /large HTTP/1.1\r\nHost: localhost\r\n\r\n"
        "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));

    RawHttpResponse r1;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r1));
    EXPECT_EQ(r1.body, "pong");

    RawHttpResponse r2;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, false, r2));
    EXPECT_NE(r2.headerBlock.find("content-length: 4\r\n"), std::string::npos);

    RawHttpResponse r3;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r3));
    EXPECT_EQ(r3.body.size(), 256U * 1024U);
    EXPECT_EQ(r3.body, std::string(256 * 1024, 'L'));

    RawHttpResponse r4;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r4));
    EXPECT_EQ(r4.body, "pong");

    server.stop();
    server.stop(); // idempotent double stop
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(SingleLoopHttpTest, RejectsMalformedHeaderAndCompletesPeerHalfClose) {
    httpserver::Server server(makeTestConfig());
    server.setRequestHandler(pingHandler);
    ASSERT_TRUE(server.start());

    // Malformed header (whitespace before colon) -> 400 + close.
    {
        ScopedFd client(connectLoopback(server.boundPort()));
        ASSERT_GE(client.fd, 0);
        std::string carry;
        ASSERT_TRUE(sendAll(client.fd, "GET /ping HTTP/1.1\r\nHost : localhost\r\n\r\n"));
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // Peer half-close after sending GET /ping still receives full response.
    {
        ScopedFd client(connectLoopback(server.boundPort()));
        ASSERT_GE(client.fd, 0);
        std::string carry;
        ASSERT_TRUE(sendAll(client.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ::shutdown(client.fd, SHUT_WR);
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "pong");
        EXPECT_TRUE(waitForEof(client.fd));
    }

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

} // namespace
