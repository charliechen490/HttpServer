#include "httpserver/net/server.h"
#include "http_test_helpers.h"

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <sys/socket.h>

namespace {

using httpserver::test_util::connectLoopback;
using httpserver::test_util::RawHttpResponse;
using httpserver::test_util::readHttpResponse;
using httpserver::test_util::ScopedFd;
using httpserver::test_util::sendAll;
using httpserver::test_util::waitForEof;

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
