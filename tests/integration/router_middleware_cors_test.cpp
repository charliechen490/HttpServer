#include "httpserver/middleware/cors_middleware.h"
#include "httpserver/net/server.h"
#include "http_test_helpers.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace {

using httpserver::CorsConfig;
using httpserver::CorsMiddleware;
using httpserver::ExecMode;
using httpserver::HttpStatus;
using httpserver::Next;
using httpserver::RequestContext;
using httpserver::Server;
using httpserver::ServerConfig;
using httpserver::test_util::connectLoopback;
using httpserver::test_util::RawHttpResponse;
using httpserver::test_util::readHttpResponse;
using httpserver::test_util::ScopedFd;
using httpserver::test_util::sendAll;

ServerConfig makeConfig(std::size_t ioThreads = 4) {
    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.ioThreads = ioThreads;
    cfg.drainTimeout = std::chrono::milliseconds(500);
    return cfg;
}

TEST(RouterMiddlewareCorsIntegrationTest, FailsFastOnWorkerRouteWithZeroWorkersAndInvalidCors) {
    {
        ServerConfig cfg = makeConfig(1);
        cfg.workerThreads = 0;
        Server server(cfg);
        ASSERT_TRUE(server.Get(
            "/slow", [](RequestContext& ctx) { ctx.response.setBody("slow"); }, ExecMode::kWorkerPool));
        EXPECT_FALSE(server.start());
    }

    {
        Server server(makeConfig(1));
        CorsConfig badCors;
        badCors.allowCredentials = true;
        badCors.allowedOrigins = {"*"};
        ASSERT_TRUE(server.use(std::make_shared<CorsMiddleware>(badCors)));
        EXPECT_FALSE(server.start());
    }
}

TEST(RouterMiddlewareCorsIntegrationTest, ServesRoutingMiddlewareCorsEndToEndAndRejectsPostStartMutation) {
    Server server(makeConfig(4));

    CorsConfig corsCfg;
    corsCfg.allowedOrigins = {"https://app.example.com"};
    corsCfg.allowedMethods = {"GET", "POST"};
    corsCfg.allowedHeaders = {"X-Api-Key", "Content-Type"};
    corsCfg.exposeHeaders = {"X-Trace"};
    corsCfg.allowCredentials = true;
    corsCfg.maxAgeSeconds = 300;
    auto cors = CorsMiddleware::create(corsCfg);
    ASSERT_NE(cors, nullptr);
    ASSERT_TRUE(server.use(cors));

    // Global middleware attaches a marker header even for 400/404/405 responses.
    ASSERT_TRUE(server.use([](RequestContext& ctx, Next& next) {
        if (ctx.request.rawPath() == "/short") {
            ctx.response.setStatus(HttpStatus::kForbidden);
            ctx.response.setBody("stopped");
            (void)ctx.response.setHeader("X-Trace", "mw-short");
            return;
        }
        next();
        (void)ctx.response.setHeader("X-Trace", "mw-passed");
    }));

    // Routes exercising backtracking, 405, trailing slash, :param, *filepath, HEAD fallback/override.
    ASSERT_TRUE(server.Get("/users", [](RequestContext& ctx) {
        ctx.response.setBody("users-no-slash");
    }));
    ASSERT_TRUE(server.Get("/users/", [](RequestContext& ctx) {
        ctx.response.setBody("users-with-slash");
    }));
    ASSERT_TRUE(server.Get("/users/me/settings", [](RequestContext& ctx) {
        ctx.response.setBody("me-settings");
    }));
    ASSERT_TRUE(server.Get("/users/:id/profile", [](RequestContext& ctx) {
        ctx.response.setBody("profile:" + std::string(ctx.params.get("id").value_or("")));
    }));
    ASSERT_TRUE(server.Get("/users/admin", [](RequestContext& ctx) {
        ctx.response.setBody("admin");
    }));
    ASSERT_TRUE(server.Post("/users/:id", [](RequestContext& ctx) {
        ctx.response.setBody("post-id:" + std::string(ctx.params.get("id").value_or("")));
    }));
    ASSERT_TRUE(server.Get("/files/*filepath", [](RequestContext& ctx) {
        ctx.response.setBody("raw:" + std::string(ctx.params.get("filepath").value_or("")));
    }));
    ASSERT_TRUE(server.Get("/head-auto", [](RequestContext& ctx) {
        (void)ctx.response.setHeader("Vary", "Accept-Encoding");
        ctx.response.setBody("123456");
    }));
    ASSERT_TRUE(server.Get("/head-override", [](RequestContext& ctx) {
        ctx.response.setBody("get-body");
    }));
    ASSERT_TRUE(server.Head("/head-override", [](RequestContext& ctx) {
        (void)ctx.response.setHeader("Content-Length", "42");
    }));

    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();
    ASSERT_GT(port, 0);

    // Post-start registration must fail cleanly without racing live traffic.
    std::string regErr;
    EXPECT_FALSE(server.Get("/late", [](RequestContext&) {}, ExecMode::kIoLoop, &regErr));
    EXPECT_FALSE(server.use([](RequestContext&, Next& next) { next(); }));

    ScopedFd client(connectLoopback(port));
    ASSERT_GE(client.fd, 0);
    std::string carry;

    // 1. DFS backtracking: GET /users/me/profile -> :id = "me".
    ASSERT_TRUE(sendAll(client.fd, "GET /users/me/profile HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    RawHttpResponse r;
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_NE(r.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_EQ(r.body, "profile:me");
    EXPECT_NE(r.headerBlock.find("x-trace: mw-passed\r\n"), std::string::npos);

    // 2. Pure intermediate node backtracks: POST /users/me -> :id = "me".
    ASSERT_TRUE(sendAll(client.fd, "POST /users/me HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_EQ(r.body, "post-id:me");

    // 3. Terminal node stops at 405 + Allow: GET, HEAD.
    ASSERT_TRUE(sendAll(client.fd, "POST /users/admin HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_NE(r.headerBlock.find("HTTP/1.1 405 Method Not Allowed\r\n"), std::string::npos);
    EXPECT_NE(r.headerBlock.find("allow: GET, HEAD\r\n"), std::string::npos);

    // 4. Invalid :param percent-encoding returns 400 through global middleware chain.
    ASSERT_TRUE(sendAll(client.fd, "GET /users/%ZZ/profile HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_NE(r.headerBlock.find("HTTP/1.1 400 Bad Request\r\n"), std::string::npos);
    EXPECT_NE(r.headerBlock.find("x-trace: mw-passed\r\n"), std::string::npos);

    // 5. Exact trailing slash distinction and wildcard *filepath non-empty / raw pass-through.
    ASSERT_TRUE(sendAll(client.fd, "GET /users HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_EQ(r.body, "users-no-slash");

    ASSERT_TRUE(sendAll(client.fd, "GET /users/ HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_EQ(r.body, "users-with-slash");

    ASSERT_TRUE(sendAll(client.fd, "GET /files/ HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_NE(r.headerBlock.find("HTTP/1.1 404 Not Found\r\n"), std::string::npos);

    ASSERT_TRUE(sendAll(client.fd, "GET /files/a+b%20c.txt HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_EQ(r.body, "raw:a+b%20c.txt");

    // 6. HEAD fallback preserves Content-Length and sends zero body bytes.
    ASSERT_TRUE(sendAll(client.fd, "HEAD /head-auto HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, false, r));
    EXPECT_NE(r.headerBlock.find("HTTP/1.1 200 OK\r\n"), std::string::npos);
    EXPECT_NE(r.headerBlock.find("content-length: 6\r\n"), std::string::npos);

    // 7. Explicit HEAD override.
    ASSERT_TRUE(sendAll(client.fd, "HEAD /head-override HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, false, r));
    EXPECT_NE(r.headerBlock.find("content-length: 42\r\n"), std::string::npos);

    // 8. OPTIONS * returns 204 + all methods Allow.
    ASSERT_TRUE(sendAll(client.fd, "OPTIONS * HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, false, r));
    EXPECT_NE(r.headerBlock.find("HTTP/1.1 204 No Content\r\n"), std::string::npos);
    EXPECT_NE(r.headerBlock.find("allow: GET, HEAD, POST, PUT, DELETE, OPTIONS, PATCH\r\n"),
              std::string::npos);

    // 9. Middleware short-circuit without exceptions.
    ASSERT_TRUE(sendAll(client.fd, "GET /short HTTP/1.1\r\nHost: localhost\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_NE(r.headerBlock.find("HTTP/1.1 403 Forbidden\r\n"), std::string::npos);
    EXPECT_NE(r.headerBlock.find("x-trace: mw-short\r\n"), std::string::npos);
    EXPECT_EQ(r.body, "stopped");

    // 10. CORS GET request echoes Origin and appends Vary without clobbering Accept-Encoding.
    ASSERT_TRUE(sendAll(client.fd,
                        "GET /head-auto HTTP/1.1\r\nHost: localhost\r\n"
                        "Origin: https://app.example.com\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_NE(r.headerBlock.find("access-control-allow-origin: https://app.example.com\r\n"),
              std::string::npos);
    EXPECT_NE(r.headerBlock.find("access-control-allow-credentials: true\r\n"), std::string::npos);
    EXPECT_NE(r.headerBlock.find("vary: Accept-Encoding, Origin\r\n"), std::string::npos);

    // 11. CORS preflight on GET-only route short-circuits with 204 (never 405).
    ASSERT_TRUE(sendAll(client.fd,
                        "OPTIONS /users/admin HTTP/1.1\r\nHost: localhost\r\n"
                        "Origin: https://app.example.com\r\n"
                        "Access-Control-Request-Method: POST\r\n"
                        "Access-Control-Request-Headers: x-api-key, CONTENT-TYPE\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, false, r));
    EXPECT_NE(r.headerBlock.find("HTTP/1.1 204 No Content\r\n"), std::string::npos);
    EXPECT_NE(r.headerBlock.find("access-control-allow-origin: https://app.example.com\r\n"),
              std::string::npos);
    EXPECT_NE(r.headerBlock.find("access-control-allow-methods: GET, POST\r\n"),
              std::string::npos);
    EXPECT_NE(r.headerBlock.find("access-control-allow-headers: X-Api-Key, Content-Type\r\n"),
              std::string::npos);
    EXPECT_NE(r.headerBlock.find("access-control-max-age: 300\r\n"), std::string::npos);
    EXPECT_NE(r.headerBlock.find(
                  "vary: Origin, Access-Control-Request-Method, Access-Control-Request-Headers\r\n"),
              std::string::npos);

    // 12. Disallowed CORS preflight short-circuits with 403.
    ASSERT_TRUE(sendAll(client.fd,
                        "OPTIONS /users/admin HTTP/1.1\r\nHost: localhost\r\n"
                        "Origin: https://app.example.com\r\n"
                        "Access-Control-Request-Method: POST\r\n"
                        "Access-Control-Request-Headers: X-Denied\r\n\r\n"));
    ASSERT_TRUE(readHttpResponse(client.fd, carry, true, r));
    EXPECT_NE(r.headerBlock.find("HTTP/1.1 403 Forbidden\r\n"), std::string::npos);
    EXPECT_EQ(r.headerBlock.find("access-control-allow-origin:"), std::string::npos);

    // 13. Concurrent multi-client lock-free routing & middleware stress (TSan check).
    std::atomic<int> failures{0};
    std::vector<std::thread> clients;
    for (int i = 0; i < 16; ++i) {
        clients.emplace_back([port, i, &failures]() {
            ScopedFd c(connectLoopback(port));
            if (c.fd < 0) {
                failures.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            std::string buf;
            for (int j = 0; j < 20; ++j) {
                const std::string id = "u" + std::to_string(i) + "_" + std::to_string(j);
                const std::string req =
                    "GET /users/" + id + "/profile HTTP/1.1\r\nHost: localhost\r\n"
                    "Origin: https://app.example.com\r\n\r\n";
                RawHttpResponse resp;
                if (!sendAll(c.fd, req) || !readHttpResponse(c.fd, buf, true, resp) ||
                    resp.body != "profile:" + id) {
                    failures.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        });
    }
    for (std::thread& t : clients) {
        t.join();
    }
    EXPECT_EQ(failures.load(std::memory_order_relaxed), 0);

    server.stop();
    server.wait();
    EXPECT_EQ(server.activeConnections(), 0U);
}

} // namespace
