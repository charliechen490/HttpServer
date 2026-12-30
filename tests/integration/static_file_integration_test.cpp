#include "httpserver/http/static_file_handler.h"
#include "httpserver/net/server.h"
#include "http_test_helpers.h"

#include <gtest/gtest.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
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
using httpserver::test_util::waitUntilActiveConnectionsZero;

class TempStaticDir {
public:
    TempStaticDir() {
        std::string pattern = (fs::temp_directory_path() / "httpserver_static_it_XXXXXX").string();
        char* created = ::mkdtemp(pattern.data());
        if (created != nullptr) {
            path_ = created;
        }
    }

    ~TempStaticDir() {
        if (!path_.empty()) {
            std::error_code ec;
            fs::remove_all(path_, ec);
        }
    }

    TempStaticDir(const TempStaticDir&) = delete;
    TempStaticDir& operator=(const TempStaticDir&) = delete;

    bool valid() const noexcept { return !path_.empty(); }
    const fs::path& path() const noexcept { return path_; }

    void writeFile(const fs::path& relative, std::string_view content) const {
        const fs::path full = path_ / relative;
        fs::create_directories(full.parent_path());
        std::ofstream ofs(full, std::ios::binary | std::ios::trunc);
        ASSERT_TRUE(ofs.is_open());
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ASSERT_TRUE(ofs.good());
    }

private:
    fs::path path_;
};

TEST(StaticFileIntegrationTest, ServesStaticFilesOnWorkerPoolConcurrentlyAndSafely) {
    TempStaticDir root;
    TempStaticDir outside;
    ASSERT_TRUE(root.valid());
    ASSERT_TRUE(outside.valid());

    root.writeFile("index.html", "<!doctype html><h1>ok</h1>");
    root.writeFile("assets/app.js", "console.log('hi');");
    root.writeFile("assets/a+b c.txt", "plus-space-ok");
    root.writeFile("assets/large.bin", std::string(32 * 1024, 'X'));
    outside.writeFile("secret.txt", "no-leak");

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

} // namespace
