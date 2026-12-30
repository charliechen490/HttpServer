#include "httpserver/net/server.h"
#include "http_test_helpers.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;
using httpserver::test_util::connectLoopback;
using httpserver::test_util::RawHttpResponse;
using httpserver::test_util::readHttpResponse;
using httpserver::test_util::ScopedFd;
using httpserver::test_util::sendAll;
using httpserver::test_util::waitForEof;
using httpserver::test_util::waitUntilActiveConnectionsZero;

httpserver::ServerConfig makeComplianceConfig(std::size_t ioThreads = 2) {
    httpserver::ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.ioThreads = ioThreads;
    cfg.drainTimeout = std::chrono::milliseconds(500);
    return cfg;
}

void registerComplianceRoutes(httpserver::Server& server) {
    ASSERT_TRUE(server.Post("/echo", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        (void)ctx.response.setHeader("Content-Type", "application/octet-stream");
        ctx.response.setBody(std::string(ctx.request.body()));
    }));
    ASSERT_TRUE(server.Post("/echo-meta", [](httpserver::RequestContext& ctx) {
        std::string out = "body_len=" + std::to_string(ctx.request.body().size());
        out += ";has_trailer=" +
               std::string(ctx.request.headers().has("x-trailer") ? "1" : "0");
        out += ";method=" + std::string(httpserver::httpMethodToString(ctx.request.method()));
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        ctx.response.setBody(std::move(out));
    }));
    ASSERT_TRUE(server.Get("/a+b", [](httpserver::RequestContext& ctx) {
        std::string out = "rawPath=" + std::string(ctx.request.rawPath());
        out += ";q=" + std::string(ctx.request.queryParam("q").value_or(""));
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        ctx.response.setBody(std::move(out));
    }));
    ASSERT_TRUE(server.Get("/204", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kNoContent);
        (void)ctx.response.setHeader("Content-Length", "50");
        ctx.response.setBody("ignored");
    }));
    ASSERT_TRUE(server.Get("/304", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kNotModified);
    }));
    ASSERT_TRUE(server.Get("/304-len", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kNotModified);
        (void)ctx.response.setHeader("Content-Length", "1234");
    }));
    ASSERT_TRUE(server.Get("/force-close", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        ctx.response.setCloseConnection(true);
        ctx.response.setCloseConnection(false);
        ctx.response.setBody("closing");
    }));
    ASSERT_TRUE(server.Get("/blob1m", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        ctx.response.setBody(std::string(1024 * 1024, 'B'));
    }));
    ASSERT_TRUE(server.Get("/blob3m", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        ctx.response.setBody(std::string(3 * 1024 * 1024, 'S'));
    }));
    ASSERT_TRUE(server.Get("/ping", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(httpserver::HttpStatus::kOk);
        ctx.response.setBody("pong");
    }));
}

bool readExact(int fd, std::string& carry, std::string_view expectedPrefix) {
    char buf[4096];
    while (carry.size() < expectedPrefix.size()) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            carry.append(buf, static_cast<std::size_t>(n));
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    const bool ok = carry.compare(0, expectedPrefix.size(), expectedPrefix) == 0;
    carry.erase(0, expectedPrefix.size());
    return ok;
}

TEST(Http11ComplianceIntegrationTest, StreamsLargeBodiesBeyondMaxAppInputBytesViaContentLengthAndChunked) {
    httpserver::ServerConfig cfg = makeComplianceConfig(2);
    ASSERT_EQ(cfg.maxAppInputBytes, 1024U * 1024U);
    httpserver::Server server(cfg);
    registerComplianceRoutes(server);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    const std::size_t bodySize = 1536 * 1024; // 1.5 MiB > maxAppInputBytes (1 MiB)
    std::string largeBody;
    largeBody.resize(bodySize);
    for (std::size_t i = 0; i < bodySize; ++i) {
        largeBody[i] = static_cast<char>('a' + (i % 26));
    }

    // 1. Large Content-Length upload succeeds via incremental consumption.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        const std::string headers =
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
            std::to_string(bodySize) + "\r\nConnection: close\r\n\r\n";
        ASSERT_TRUE(sendAll(client.fd, headers));
        for (std::size_t off = 0; off < bodySize; off += 32768) {
            const std::size_t n = std::min<std::size_t>(32768, bodySize - off);
            ASSERT_TRUE(sendAll(client.fd, std::string_view(largeBody).substr(off, n)));
        }

        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body.size(), bodySize);
        EXPECT_EQ(resp.body, largeBody);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 2. Large fragmented chunked upload succeeds via incremental consumption.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n"
            "Connection: close\r\n\r\n"));
        for (std::size_t off = 0; off < bodySize; off += 24576) {
            const std::size_t n = std::min<std::size_t>(24576, bodySize - off);
            char hexBuf[32];
            const int len = std::snprintf(hexBuf, sizeof(hexBuf), "%zx;part=1\r\n", n);
            ASSERT_GT(len, 0);
            ASSERT_TRUE(sendAll(client.fd, std::string_view(hexBuf, static_cast<std::size_t>(len))));
            ASSERT_TRUE(sendAll(client.fd, std::string_view(largeBody).substr(off, n)));
            ASSERT_TRUE(sendAll(client.fd, "\r\n"));
        }
        ASSERT_TRUE(sendAll(client.fd, "0\r\nX-Trailer: dropme\r\n\r\n"));

        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body.size(), bodySize);
        EXPECT_EQ(resp.body, largeBody);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(Http11ComplianceIntegrationTest, HandlesFragmentedChunkedTrailersLimitsAndKeepAlive) {
    httpserver::ServerConfig cfg = makeComplianceConfig(2);
    cfg.parserLimits.maxRequestLineBytes = 128;
    cfg.parserLimits.maxHeaderCount = 3;
    cfg.parserLimits.maxHeaderBytes = 256;
    cfg.parserLimits.maxBodyBytes = 64;
    httpserver::Server server(cfg);
    registerComplianceRoutes(server);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    // 1. Valid fragmented chunked with trailer discarded + Keep-Alive follow-up.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        const std::string req1 =
            "POST /echo-meta HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n"
            "5;ext=abc\r\n"
            "hello\r\n"
            "6\r\n"
            " world\r\n"
            "0\r\n"
            "X-Trailer: discarded\r\n"
            "\r\n";
        for (std::size_t off = 0; off < req1.size(); off += 3) {
            const std::size_t n = std::min<std::size_t>(3, req1.size() - off);
            ASSERT_TRUE(sendAll(client.fd, std::string_view(req1).substr(off, n)));
        }

        std::string carry;
        RawHttpResponse r1;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r1));
        EXPECT_NE(r1.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(r1.body, "body_len=11;has_trailer=0;method=POST");

        ASSERT_TRUE(sendAll(
            client.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"));
        RawHttpResponse r2;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r2));
        EXPECT_EQ(r2.body, "pong");
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 2. Trailer exceeding maxHeaderCount -> 431 + close.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo-meta HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n"
            "0\r\n"
            "X-Trailer: 1\r\n"
            "X-Extra: 2\r\n"
            "\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 431 "), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 3. Cumulative chunked body exceeding maxBodyBytes -> 413 + close.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo HTTP/1.1\r\n"
            "Host: localhost\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n"
            "28\r\n" + std::string(40, 'A') + "\r\n"
            "20\r\n" + std::string(32, 'B') + "\r\n"
            "0\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 413 "), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(Http11ComplianceIntegrationTest, EnforcesAntiSmugglingResponsesAndConnectionConflictClose) {
    httpserver::Server server(makeComplianceConfig(2));
    registerComplianceRoutes(server);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    for (const std::string_view payload : {
             "POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nContent-Length: 0\r\n\r\n",
             "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\nContent-Length: 4\r\n\r\ntest",
             "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4, 4\r\n\r\ntest",
             "GET /ping HTTP/1.1\r\nHost: localhost\r\nX-Space : 1\r\n\r\n",
             "GET /ping HTTP/1.1\r\nHost: localhost\n\r\n",
             "GET /ping HTTP/1.1\r\nHost: localhost\r\n folded\r\n\r\n",
         }) {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(client.fd, payload));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp)) << payload;
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos) << payload;
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos) << payload;
        EXPECT_TRUE(waitForEof(client.fd)) << payload;
    }

    for (const std::string_view payload : {
             "POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: gzip, chunked\r\n\r\n",
             "POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked, chunked\r\n\r\n",
         }) {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(client.fd, payload));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp)) << payload;
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 501 Not Implemented\r\n"), std::string::npos) << payload;
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos) << payload;
        EXPECT_TRUE(waitForEof(client.fd)) << payload;
    }

    // Connection: keep-alive, close -> conservative close.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd, "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive, close\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(Http11ComplianceIntegrationTest, HandlesExpect100ContinueFifoOrderingAndBodyTimeout) {
    httpserver::ServerConfig cfg = makeComplianceConfig(1);
    cfg.bodyTimeout = std::chrono::milliseconds(200);
    cfg.headerTimeout = std::chrono::milliseconds(500);
    cfg.idleTimeout = std::chrono::milliseconds(5000);
    cfg.parserLimits.maxBodyBytes = 1024;
    httpserver::Server server(cfg);
    registerComplianceRoutes(server);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    // 1. Content-Length Expect: 100-continue -> receives interim 100 then sends body.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n"
            "Expect: 100-continue\r\nConnection: close\r\n\r\n"));
        std::string carry;
        ASSERT_TRUE(readExact(client.fd, carry, "HTTP/1.1 100 Continue\r\n\r\n"));
        ASSERT_TRUE(sendAll(client.fd, "hello"));
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "hello");
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 2. Chunked Expect: 100-continue.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n"
            "Expect: 100-CONTINUE\r\nConnection: close\r\n\r\n"));
        std::string carry;
        ASSERT_TRUE(readExact(client.fd, carry, "HTTP/1.1 100 Continue\r\n\r\n"));
        ASSERT_TRUE(sendAll(client.fd, "5\r\nworld\r\n0\r\n\r\n"));
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "world");
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 3. Pipelined large response + Expect: 100-continue preserves FIFO ordering.
    {
        ScopedFd client(connectLoopback(port, 4096));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "GET /blob1m HTTP/1.1\r\nHost: localhost\r\n\r\n"
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 4\r\n"
            "Expect: 100-continue\r\nConnection: close\r\n\r\n"));
        std::string carry;
        RawHttpResponse first;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, first));
        EXPECT_EQ(first.body.size(), 1024U * 1024U);
        ASSERT_TRUE(readExact(client.fd, carry, "HTTP/1.1 100 Continue\r\n\r\n"));
        ASSERT_TRUE(sendAll(client.fd, "done"));
        RawHttpResponse second;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, second));
        EXPECT_EQ(second.body, "done");
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 4. Body sent together with headers -> omits 100 Continue.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n"
            "Expect: 100-continue\r\nConnection: close\r\n\r\nabc"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_EQ(resp.headerBlock.find("100 Continue"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "abc");
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 5. HTTP/1.0 ignores Expect: 100-continue.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo HTTP/1.0\r\nContent-Length: 3\r\nExpect: 100-continue\r\n\r\nxyz"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_EQ(resp.headerBlock.find("100 Continue"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
        EXPECT_EQ(resp.body, "xyz");
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 6. Unknown / multi-value Expect -> 417 + close.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 3\r\n"
            "Expect: unknown\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 417 "), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 7. Content-Length > maxBodyBytes -> 413 + close without 100 Continue.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2048\r\n"
            "Expect: 100-continue\r\n\r\n"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_EQ(resp.headerBlock.find("100 Continue"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 413 "), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 8. Stall after 100 Continue -> bodyTimeout fires 408 + close.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n"
            "Expect: 100-continue\r\n\r\n"));
        std::string carry;
        ASSERT_TRUE(readExact(client.fd, carry, "HTTP/1.1 100 Continue\r\n\r\n"));
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 408 Request Timeout\r\n"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    // 9. Stall inside chunked trailer -> bodyTimeout fires 408 + close.
    {
        ScopedFd client(connectLoopback(port));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(
            client.fd,
            "POST /echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
            "0\r\nX-Tr: incomplete"));
        std::string carry;
        RawHttpResponse resp;
        ASSERT_TRUE(readHttpResponse(client.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("HTTP/1.1 408 Request Timeout\r\n"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("connection: close\r\n"), std::string::npos);
        EXPECT_TRUE(waitForEof(client.fd));
    }

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

TEST(Http11ComplianceIntegrationTest, IdleTimeoutWaitsForOutboundDrainAndHardCapBeatsErrorResponse) {
    // 1. idleTimeout must NOT fire while a slow large outbound response is draining.
    {
        httpserver::ServerConfig cfg = makeComplianceConfig(1);
        cfg.idleTimeout = std::chrono::milliseconds(150);
        cfg.writeStallTimeout = std::chrono::milliseconds(5000);
        httpserver::Server server(cfg);
        registerComplianceRoutes(server);
        ASSERT_TRUE(server.start());

        ScopedFd client(connectLoopback(server.boundPort(), 4096));
        ASSERT_GE(client.fd, 0);
        ASSERT_TRUE(sendAll(client.fd, "GET /blob3m HTTP/1.1\r\nHost: localhost\r\n\r\n"));

        const std::size_t expectedBody = 3 * 1024 * 1024;
        std::string received;
        received.reserve(expectedBody + 256);
        char buf[32 * 1024];
        const auto start = Clock::now();
        while (received.size() < expectedBody) {
            const ssize_t n = ::recv(client.fd, buf, sizeof(buf), 0);
            if (n > 0) {
                received.append(buf, static_cast<std::size_t>(n));
                if (received.size() < expectedBody) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(3));
                }
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                FAIL() << "connection closed prematurely while draining outbound response";
            }
        }
        const auto elapsedMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start).count();
        EXPECT_GT(elapsedMs, 180);
        const std::size_t hdrEnd = received.find("\r\n\r\n");
        ASSERT_NE(hdrEnd, std::string::npos);
        EXPECT_NE(received.substr(0, hdrEnd + 4).find("HTTP/1.1 200 OK\r\n"), std::string::npos);

        // Once outbound has drained to 0, idleTimeout closes the idle keep-alive socket.
        EXPECT_TRUE(waitForEof(client.fd));
        server.stop();
        server.wait();
        EXPECT_EQ(server.activeConnections(), 0U);
    }

    // 2. Tight cap strictly smaller than 400 and 408 error responses guarantees
    // outbound hard cap takes precedence (zero error bytes emitted, immediate close).
    {
        httpserver::ServerConfig cfg = makeComplianceConfig(1);
        cfg.maxWriteBufferBytes = 32;
        cfg.headerTimeout = std::chrono::milliseconds(120);
        cfg.bodyTimeout = std::chrono::milliseconds(120);
        cfg.writeStallTimeout = std::chrono::milliseconds(5000);
        cfg.idleTimeout = std::chrono::milliseconds(5000);
        httpserver::Server server(cfg);
        registerComplianceRoutes(server);
        ASSERT_TRUE(server.start());

        // Malformed request -> 400 exceeds maxWriteBufferBytes -> immediate close.
        {
            ScopedFd client(connectLoopback(server.boundPort()));
            ASSERT_GE(client.fd, 0);
            ASSERT_TRUE(sendAll(client.fd, "BAD\r\n\r\n"));
            char buf[256];
            const ssize_t n = ::recv(client.fd, buf, sizeof(buf), 0);
            EXPECT_LE(n, 0);
            EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
        }

        // Header timeout -> 408 exceeds maxWriteBufferBytes -> immediate close.
        {
            ScopedFd client(connectLoopback(server.boundPort()));
            ASSERT_GE(client.fd, 0);
            ASSERT_TRUE(sendAll(client.fd, "GET /ping HTTP/1.1\r\nHost: loc"));
            char buf[256];
            const ssize_t n = ::recv(client.fd, buf, sizeof(buf), 0);
            EXPECT_LE(n, 0);
            EXPECT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::milliseconds(1000)));
        }

        server.stop();
        server.wait();
        EXPECT_EQ(server.activeConnections(), 0U);
    }
}

TEST(Http11ComplianceIntegrationTest, FailsFastOnInvalidCrossLayerThresholdsAndServesWireFeatures) {
    // Cross-layer startup validation.
    {
        httpserver::ServerConfig cfg = makeComplianceConfig(1);
        cfg.parserLimits.maxHeaderCount = 0;
        httpserver::Server server(cfg);
        EXPECT_FALSE(server.start());
    }
    {
        httpserver::ServerConfig cfg = makeComplianceConfig(1);
        cfg.parserLimits.maxRequestLineBytes = 65536;
        cfg.parserLimits.maxHeaderBytes = 65536;
        httpserver::Server server(cfg);
        EXPECT_FALSE(server.start());
    }
    {
        httpserver::ServerConfig cfg = makeComplianceConfig(1);
        httpserver::TlsConfig tls;
        tls.certChainFile = "dummy.pem";
        tls.privateKeyFile = "dummy.key";
        cfg.tls = tls;
        cfg.parserLimits.maxHeaderBytes = 65536;
        cfg.readHighWaterMark = 65536 + httpserver::kTlsRecordHeadroom - 1;
        httpserver::Server server(cfg);
        EXPECT_FALSE(server.start());
    }

    // Wire-level OPTIONS *, rawPath '+' vs query '+' -> ' ', and 4-tier responses.
    httpserver::Server server(makeComplianceConfig(2));
    registerComplianceRoutes(server);
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    ScopedFd client(connectLoopback(port));
    ASSERT_GE(client.fd, 0);
    std::string carry;

    ASSERT_TRUE(sendAll(client.fd, "OPTIONS * HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    RawHttpResponse rOpt;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, false, rOpt));
    EXPECT_NE(rOpt.headerBlock.find("HTTP/1.1 204 No Content\r\n"), std::string::npos);
    EXPECT_EQ(rOpt.headerBlock.find("content-length:"), std::string::npos);
    EXPECT_NE(rOpt.headerBlock.find("allow: GET, HEAD, POST, PUT, DELETE, OPTIONS, PATCH\r\n"),
              std::string::npos);

    ASSERT_TRUE(sendAll(client.fd, "GET /a+b?q=one+two%2Bthree HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    RawHttpResponse rPath;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, rPath));
    EXPECT_EQ(rPath.body, "rawPath=/a+b;q=one two+three");

    ASSERT_TRUE(sendAll(client.fd, "GET /204 HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    RawHttpResponse r204;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, false, r204));
    EXPECT_NE(r204.headerBlock.find("HTTP/1.1 204 No Content\r\n"), std::string::npos);
    EXPECT_EQ(r204.headerBlock.find("content-length:"), std::string::npos);

    ASSERT_TRUE(sendAll(client.fd, "GET /304 HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    RawHttpResponse r304;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, false, r304));
    EXPECT_NE(r304.headerBlock.find("HTTP/1.1 304 Not Modified\r\n"), std::string::npos);
    EXPECT_EQ(r304.headerBlock.find("content-length:"), std::string::npos);

    ASSERT_TRUE(sendAll(client.fd, "GET /304-len HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    RawHttpResponse r304Len;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, false, r304Len));
    EXPECT_NE(r304Len.headerBlock.find("HTTP/1.1 304 Not Modified\r\n"), std::string::npos);
    EXPECT_NE(r304Len.headerBlock.find("content-length: 1234\r\n"), std::string::npos);

    ASSERT_TRUE(sendAll(client.fd, "GET /force-close HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    RawHttpResponse rClose;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, rClose));
    EXPECT_NE(rClose.headerBlock.find("connection: close\r\n"), std::string::npos);
    EXPECT_EQ(rClose.body, "closing");
    EXPECT_TRUE(waitForEof(client.fd));

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

} // namespace
