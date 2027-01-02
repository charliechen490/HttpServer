#include "http/static_file_internal.h"
#include "httpserver/http/static_file_handler.h"
#include "httpserver/net/server.h"
#include "http_test_helpers.h"
#include "temp_dir_helper.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

using httpserver::ExecMode;
using httpserver::Server;
using httpserver::ServerConfig;
using httpserver::StaticFileConfig;
using httpserver::StaticFileHandler;
using httpserver::test_util::connectLoopback;
using httpserver::test_util::RawHttpResponse;
using httpserver::test_util::readHttpResponse;
using httpserver::test_util::ScopedFd;
using httpserver::test_util::sendAll;
using httpserver::test_util::TempDir;
using httpserver::test_util::waitUntilActiveConnectionsZero;

TEST(StaticFileIntegrationTest, ServesStaticFilesOnWorkerPoolConcurrentlyAndSafely) {
    TempDir root;
    TempDir outside;
    ASSERT_TRUE(root.valid());
    ASSERT_TRUE(outside.valid());

    ASSERT_TRUE(root.writeFile("index.html", "<!doctype html><h1>ok</h1>"));
    ASSERT_TRUE(root.writeFile("assets/app.js", "console.log('hi');"));
    ASSERT_TRUE(root.writeFile("assets/a+b c.txt", "plus-space-ok"));
    ASSERT_TRUE(root.writeFile("assets/large.bin", std::string(32 * 1024, 'X')));
    ASSERT_TRUE(outside.writeFile("secret.txt", "no-leak"));

    std::error_code ec;
    fs::create_directory_symlink(outside.path(), root.path() / "escape_dir", ec);
    ASSERT_FALSE(ec) << ec.message();
    fs::create_symlink(outside.path() / "secret.txt", root.path() / "escape_file", ec);
    ASSERT_FALSE(ec) << ec.message();
    ASSERT_EQ(::mkfifo((root.path() / "pipe").c_str(), 0600), 0) << std::strerror(errno);

    StaticFileConfig staticCfg;
    staticCfg.rootDir = root.path().string();
    staticCfg.maxStaticFileBytes = 64 * 1024;
    std::string staticErr;
    auto staticHandler = StaticFileHandler::create(staticCfg, &staticErr);
    ASSERT_NE(staticHandler, nullptr) << staticErr;

    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.ioThreads = 2;
    cfg.workerThreads = 2;
    cfg.maxOutstandingTasks = 64;
    cfg.drainTimeout = std::chrono::milliseconds(500);
    cfg.shutdownTimeout = std::chrono::milliseconds(500);

    Server server(cfg);
    ASSERT_TRUE(server.Get("/", staticHandler->makeFixedFileHandler("index.html"),
                           ExecMode::kWorkerPool));
    ASSERT_TRUE(server.Get("/static/*filepath", staticHandler->makeHandler(),
                           ExecMode::kWorkerPool));
    staticHandler.reset();

    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    // Sequential functional and security checks over loopback TCP.
    {
        ScopedFd fd(connectLoopback(port));
        ASSERT_GE(fd.fd, 0);
        std::string carry;
        RawHttpResponse resp;

        // Fixed file GET /
        ASSERT_TRUE(sendAll(fd.fd, "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("content-type: text/html; charset=utf-8"),
                  std::string::npos);
        EXPECT_EQ(resp.body, "<!doctype html><h1>ok</h1>");

        // HEAD /static/assets/app.js (implicit HEAD fallback to GET route)
        ASSERT_TRUE(sendAll(fd.fd, "HEAD /static/assets/app.js HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, false, resp));
        EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("content-type: text/javascript; charset=utf-8"),
                  std::string::npos);
        EXPECT_NE(resp.headerBlock.find("content-length: 18\r\n"), std::string::npos);
        EXPECT_TRUE(carry.empty());

        // Literal '+' and percent-encoded space '%20'
        ASSERT_TRUE(sendAll(fd.fd, "GET /static/assets/a+b%20c.txt HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
        EXPECT_EQ(resp.body, "plus-space-ok");

        // Traversal and encoded slash rejected with 400
        ASSERT_TRUE(sendAll(fd.fd, "GET /static/assets%2fapp.js HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("400 Bad Request"), std::string::npos);

        // Wait — check raw traversal segment (e.g. '..' inside wildcard)
        ASSERT_TRUE(sendAll(fd.fd, "GET /static/assets/.. HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("400 Bad Request"), std::string::npos);

        // Symlinks and FIFO return uniform 404 without blocking
        for (const std::string_view p :
             {"/static/escape_dir/secret.txt", "/static/escape_file", "/static/pipe"}) {
            const std::string req =
                "GET " + std::string(p) + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
            ASSERT_TRUE(sendAll(fd.fd, req));
            ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, resp));
            EXPECT_NE(resp.headerBlock.find("404 Not Found"), std::string::npos) << p;
        }
    }

    // Concurrent GET + HEAD + FIFO + traversal storm on WorkerPool.
    std::atomic<bool> allOk{true};
    std::vector<std::thread> clients;
    clients.reserve(8);
    for (int t = 0; t < 8; ++t) {
        clients.emplace_back([&, t]() {
            ScopedFd fd(connectLoopback(port));
            if (fd.fd < 0) {
                allOk.store(false, std::memory_order_release);
                return;
            }
            std::string carry;
            RawHttpResponse resp;
            for (int i = 0; i < 10; ++i) {
                const int kind = (t + i) % 4;
                if (kind == 0) {
                    if (!sendAll(fd.fd, "GET /static/assets/large.bin HTTP/1.1\r\nHost: localhost\r\n\r\n") ||
                        !readHttpResponse(fd.fd, carry, true, resp) ||
                        resp.headerBlock.find("200 OK") == std::string::npos ||
                        resp.body.size() != 32U * 1024U) {
                        allOk.store(false, std::memory_order_release);
                        return;
                    }
                } else if (kind == 1) {
                    if (!sendAll(fd.fd, "HEAD / HTTP/1.1\r\nHost: localhost\r\n\r\n") ||
                        !readHttpResponse(fd.fd, carry, false, resp) ||
                        resp.headerBlock.find("200 OK") == std::string::npos ||
                        resp.headerBlock.find("content-length: 26\r\n") == std::string::npos ||
                        !carry.empty()) {
                        allOk.store(false, std::memory_order_release);
                        return;
                    }
                } else if (kind == 2) {
                    if (!sendAll(fd.fd, "GET /static/pipe HTTP/1.1\r\nHost: localhost\r\n\r\n") ||
                        !readHttpResponse(fd.fd, carry, true, resp) ||
                        resp.headerBlock.find("404 Not Found") == std::string::npos) {
                        allOk.store(false, std::memory_order_release);
                        return;
                    }
                } else {
                    if (!sendAll(fd.fd, "GET /static/assets%5capp.js HTTP/1.1\r\nHost: localhost\r\n\r\n") ||
                        !readHttpResponse(fd.fd, carry, true, resp) ||
                        resp.headerBlock.find("400 Bad Request") == std::string::npos) {
                        allOk.store(false, std::memory_order_release);
                        return;
                    }
                }
            }
        });
    }
    for (std::thread& th : clients) {
        th.join();
    }
    EXPECT_TRUE(allOk.load(std::memory_order_acquire));

    ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::seconds(2)));
    server.stop();
    server.wait();
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 0U);
}

int integrationEpermOpenAtHook(int dirFd, const char* name, int flags) noexcept {
    if (name != nullptr &&
        (std::strcmp(name, "acl_dir") == 0 || std::strcmp(name, "acl_file.txt") == 0)) {
        errno = EPERM;
        return -1;
    }
    return ::openat(dirFd, name, flags);
}

std::string extractHeaderValue(const std::string& headerBlock, std::string_view lowerName) {
    const std::string needle = std::string(lowerName) + ": ";
    const std::size_t pos = headerBlock.find(needle);
    if (pos == std::string::npos) {
        return {};
    }
    const std::size_t valStart = pos + needle.size();
    const std::size_t valEnd = headerBlock.find("\r\n", valStart);
    if (valEnd == std::string::npos) {
        return {};
    }
    return headerBlock.substr(valStart, valEnd - valStart);
}

TEST(StaticFileIntegrationTest, SupportsWeakEtag304ConditionalCachingAndEpermUniform404) {
    TempDir root;
    ASSERT_TRUE(root.valid());
    ASSERT_TRUE(root.writeFile("assets/doc.txt", "version-1-body"));
    ASSERT_TRUE(root.writeFile("acl_dir/secret.txt", "restricted-dir"));
    ASSERT_TRUE(root.writeFile("acl_file.txt", "restricted-file"));

    const fs::path docPath = root.path() / "assets/doc.txt";
    struct timespec ts[2] = {};
    ts[0].tv_sec = 1700010000;
    ts[1].tv_sec = 1700010000;
    ts[1].tv_nsec = 250000000;
    ASSERT_EQ(::utimensat(AT_FDCWD, docPath.c_str(), ts, 0), 0) << std::strerror(errno);

    StaticFileConfig staticCfg;
    staticCfg.rootDir = root.path().string();
    std::string staticErr;
    auto staticHandler = StaticFileHandler::create(staticCfg, &staticErr);
    ASSERT_NE(staticHandler, nullptr) << staticErr;

    ServerConfig cfg;
    cfg.host = "127.0.0.1";
    cfg.port = 0;
    cfg.ioThreads = 1;
    cfg.workerThreads = 2;
    cfg.maxOutstandingTasks = 32;
    cfg.drainTimeout = std::chrono::milliseconds(500);
    cfg.shutdownTimeout = std::chrono::milliseconds(500);

    Server server(cfg);
    ASSERT_TRUE(server.Get("/static/*filepath", staticHandler->makeHandler(),
                           ExecMode::kWorkerPool));
    staticHandler.reset();

    httpserver::detail::ScopedStaticFileSyscallHooks epermHook(&integrationEpermOpenAtHook);

    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    {
        ScopedFd fd(connectLoopback(port));
        ASSERT_GE(fd.fd, 0);
        std::string carry;
        RawHttpResponse resp;

        // 1. Initial GET returns 200 OK with weak ETag.
        ASSERT_TRUE(sendAll(fd.fd, "GET /static/assets/doc.txt HTTP/1.1\r\nHost: localhost\r\n\r\n"));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
        EXPECT_EQ(resp.body, "version-1-body");
        const std::string etag = extractHeaderValue(resp.headerBlock, "etag");
        EXPECT_EQ(etag, "W/\"1700010000.250000000-14\"");

        // 2. Conditional GET with matching comma-separated If-None-Match returns 304 without body.
        ASSERT_TRUE(sendAll(
            fd.fd,
            "GET /static/assets/doc.txt HTTP/1.1\r\nHost: localhost\r\n"
            "If-None-Match: \"stale\", " +
                etag + "\r\n\r\n"));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, false, resp));
        EXPECT_NE(resp.headerBlock.find("304 Not Modified"), std::string::npos);
        EXPECT_EQ(extractHeaderValue(resp.headerBlock, "etag"), etag);
        EXPECT_EQ(resp.headerBlock.find("content-length:"), std::string::npos);
        EXPECT_TRUE(carry.empty());

        // 3. Conditional HEAD with wildcard '*' returns 304 without body on same keep-alive socket.
        ASSERT_TRUE(sendAll(
            fd.fd,
            "HEAD /static/assets/doc.txt HTTP/1.1\r\nHost: localhost\r\n"
            "If-None-Match: *\r\n\r\n"));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, false, resp));
        EXPECT_NE(resp.headerBlock.find("304 Not Modified"), std::string::npos);
        EXPECT_EQ(extractHeaderValue(resp.headerBlock, "etag"), etag);
        EXPECT_EQ(resp.headerBlock.find("content-length:"), std::string::npos);
        EXPECT_TRUE(carry.empty());

        // 4. Conditional GET with mismatched ETag returns 200 OK with full body (proves clean framing).
        ASSERT_TRUE(sendAll(
            fd.fd,
            "GET /static/assets/doc.txt HTTP/1.1\r\nHost: localhost\r\n"
            "If-None-Match: W/\"other-tag\"\r\n\r\n"));
        ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
        EXPECT_EQ(extractHeaderValue(resp.headerBlock, "etag"), etag);
        EXPECT_EQ(resp.body, "version-1-body");

        // 5. EPERM on directory traversal and leaf file both map to uniform 404 without 5xx metrics.
        for (const std::string_view p : {"/static/acl_dir/secret.txt", "/static/acl_file.txt"}) {
            const std::string req =
                "GET " + std::string(p) + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
            ASSERT_TRUE(sendAll(fd.fd, req));
            ASSERT_TRUE(readHttpResponse(fd.fd, carry, true, resp));
            EXPECT_NE(resp.headerBlock.find("404 Not Found"), std::string::npos) << p;
            EXPECT_EQ(resp.body, "404 Not Found\n") << p;
        }
    }

    ASSERT_TRUE(waitUntilActiveConnectionsZero(server, std::chrono::seconds(2)));
    const auto snap = server.metricsSnapshot();
    EXPECT_EQ(snap.status2xx, 2U);
    EXPECT_EQ(snap.status3xx, 2U);
    EXPECT_EQ(snap.status4xx, 2U);
    EXPECT_EQ(snap.status5xx, 0U);

    server.stop();
    server.wait();
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 0U);
}

} // namespace
