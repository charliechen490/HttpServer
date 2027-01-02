#include "httpserver/net/server.h"
#include "httpserver/session/session_manager.h"
#include "httpserver/session/session_middleware.h"
#include "integration/http_test_helpers.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::string extractCookieValue(const std::string& headerBlock, std::string_view name) {
    const std::string needle = "set-cookie: " + std::string(name) + "=";
    const std::size_t pos = headerBlock.find(needle);
    if (pos == std::string::npos) {
        return {};
    }
    const std::size_t start = pos + needle.size();
    const std::size_t end = headerBlock.find(';', start);
    if (end == std::string::npos) {
        return {};
    }
    return headerBlock.substr(start, end - start);
}

TEST(SessionIntegrationTest, FailFastOnSameSiteNoneWithoutSecure) {
    httpserver::SessionConfig scfg;
    scfg.cookie.sameSite = httpserver::CookieSameSite::kNone;
    scfg.cookie.secure = false;

    httpserver::ServerConfig config;
    config.sessionManager = std::make_shared<httpserver::SessionManager>(scfg);

    httpserver::Server server(config);
    EXPECT_FALSE(server.start());
}

TEST(SessionIntegrationTest, FailFastOnZeroMaxSessionDataBytes) {
    httpserver::SessionConfig scfg;
    scfg.maxSessionDataBytes = 0;

    httpserver::ServerConfig config;
    config.sessionManager = std::make_shared<httpserver::SessionManager>(scfg);

    httpserver::Server server(config);
    EXPECT_FALSE(server.start());
}

TEST(SessionIntegrationTest, ConcurrentSameUserOpsSweepCapAndCleanShutdown) {
    httpserver::SessionConfig scfg;
    scfg.ttl = std::chrono::seconds{30};
    scfg.maxLifetime = std::chrono::minutes{5};
    scfg.maxSessions = 64;
    scfg.sweepShardsPerSecond = 200;
    scfg.maxEvictPerShard = 16;
    auto manager = std::make_shared<httpserver::SessionManager>(scfg);

    httpserver::ServerConfig config;
    config.ioThreads = 2;
    config.workerThreads = 4;
    config.drainTimeout = std::chrono::milliseconds{1000};
    config.sessionManager = manager;

    httpserver::Server server(config);
    ASSERT_TRUE(server.use(std::make_shared<httpserver::SessionMiddleware>(manager)));

    ASSERT_TRUE(server.Post(
        "/login",
        [](httpserver::RequestContext& ctx) {
            auto s = ctx.createSession();
            if (!s) {
                ctx.response.setStatus(httpserver::HttpStatus::kServiceUnavailable);
                ctx.response.setBody("full");
                return;
            }
            (void)s->set("user", "alice");
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            ctx.response.setBody(s->id());
        },
        httpserver::ExecMode::kWorkerPool));

    ASSERT_TRUE(server.Post(
        "/set/:k",
        [](httpserver::RequestContext& ctx) {
            auto s = ctx.session();
            if (!s) {
                ctx.response.setStatus(httpserver::HttpStatus::kUnauthorized);
                ctx.response.setBody("no session");
                return;
            }
            const auto k = ctx.params.get("k").value_or("x");
            (void)s->set(std::string(k), std::string(ctx.request.body()));
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            ctx.response.setBody("ok");
        },
        httpserver::ExecMode::kWorkerPool));

    ASSERT_TRUE(server.Get(
        "/get/:k",
        [](httpserver::RequestContext& ctx) {
            auto s = ctx.session();
            if (!s) {
                ctx.response.setStatus(httpserver::HttpStatus::kUnauthorized);
                ctx.response.setBody("no session");
                return;
            }
            const auto k = ctx.params.get("k").value_or("x");
            const auto v = s->get(std::string(k));
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            ctx.response.setBody(v.value_or(""));
        },
        httpserver::ExecMode::kWorkerPool));

    ASSERT_TRUE(server.Post(
        "/remove/:k",
        [](httpserver::RequestContext& ctx) {
            auto s = ctx.session();
            if (!s) {
                ctx.response.setStatus(httpserver::HttpStatus::kUnauthorized);
                ctx.response.setBody("no session");
                return;
            }
            const auto k = ctx.params.get("k").value_or("x");
            (void)s->remove(std::string(k));
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            ctx.response.setBody("ok");
        },
        httpserver::ExecMode::kWorkerPool));

    ASSERT_TRUE(server.Post(
        "/rotate",
        [](httpserver::RequestContext& ctx) {
            auto rotated = ctx.regenerateSession();
            if (!rotated) {
                ctx.response.setStatus(httpserver::HttpStatus::kUnauthorized);
                ctx.response.setBody("rotate failed");
                return;
            }
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            ctx.response.setBody(rotated->id());
        },
        httpserver::ExecMode::kWorkerPool));

    ASSERT_TRUE(server.Post(
        "/logout",
        [](httpserver::RequestContext& ctx) {
            (void)ctx.destroySession();
            ctx.response.setStatus(httpserver::HttpStatus::kOk);
            ctx.response.setBody("bye");
        },
        httpserver::ExecMode::kWorkerPool));

    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();
    ASSERT_GT(port, 0U);

    // 1. Login to obtain initial session cookie.
    std::string sid;
    {
        httpserver::test_util::ScopedFd fd(httpserver::test_util::connectLoopback(port));
        ASSERT_GE(fd.fd, 0);
        const std::string req =
            "POST /login HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        ASSERT_TRUE(httpserver::test_util::sendAll(fd.fd, req));
        std::string carry;
        httpserver::test_util::RawHttpResponse resp;
        ASSERT_TRUE(httpserver::test_util::readHttpResponse(fd.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
        sid = extractCookieValue(resp.headerBlock, "SID");
        ASSERT_EQ(sid.size(), 64U);
    }

    EXPECT_EQ(server.metricsSnapshot().activeSessions, 1U);

    // 2. High-concurrency mixed set/get/remove on the SAME session across threads + MainLoop sweeps.
    std::atomic<bool> stopSweep{false};
    std::thread sweeper([&]() {
        while (!stopSweep.load(std::memory_order_relaxed)) {
            (void)manager->sweepNextShards(httpserver::Session::Clock::now(), 4);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    std::vector<std::thread> clients;
    for (int t = 0; t < 4; ++t) {
        clients.emplace_back([port, sid, t]() {
            httpserver::test_util::ScopedFd fd(httpserver::test_util::connectLoopback(port));
            ASSERT_GE(fd.fd, 0);
            std::string carry;
            for (int i = 0; i < 15; ++i) {
                const std::string key = "k" + std::to_string(t);
                const std::string val = "v" + std::to_string(i);
                const std::string setReq = "POST /set/" + key + " HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" +
                                           sid + "\r\nContent-Length: " + std::to_string(val.size()) +
                                           "\r\n\r\n" + val;
                ASSERT_TRUE(httpserver::test_util::sendAll(fd.fd, setReq));
                httpserver::test_util::RawHttpResponse resp;
                ASSERT_TRUE(httpserver::test_util::readHttpResponse(fd.fd, carry, true, resp));
                EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);

                const std::string getReq =
                    "GET /get/" + key + " HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + sid + "\r\n\r\n";
                ASSERT_TRUE(httpserver::test_util::sendAll(fd.fd, getReq));
                ASSERT_TRUE(httpserver::test_util::readHttpResponse(fd.fd, carry, true, resp));
                EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);

                const std::string remReq =
                    "POST /remove/" + key + " HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + sid +
                    "\r\nContent-Length: 0\r\n\r\n";
                ASSERT_TRUE(httpserver::test_util::sendAll(fd.fd, remReq));
                ASSERT_TRUE(httpserver::test_util::readHttpResponse(fd.fd, carry, true, resp));
                EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
            }
        });
    }
    for (std::thread& c : clients) {
        c.join();
    }

    // 3. Concurrent regenerateId / destroy contention on the same session.
    std::atomic<int> rotateWins{0};
    std::vector<std::thread> rotators;
    std::string survivingSid;
    std::mutex sidMu;
    for (int t = 0; t < 4; ++t) {
        rotators.emplace_back([&]() {
            httpserver::test_util::ScopedFd fd(httpserver::test_util::connectLoopback(port));
            ASSERT_GE(fd.fd, 0);
            const std::string req =
                "POST /rotate HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + sid +
                "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            ASSERT_TRUE(httpserver::test_util::sendAll(fd.fd, req));
            std::string carry;
            httpserver::test_util::RawHttpResponse resp;
            ASSERT_TRUE(httpserver::test_util::readHttpResponse(fd.fd, carry, true, resp));
            if (resp.headerBlock.find("200 OK") != std::string::npos) {
                ++rotateWins;
                std::lock_guard<std::mutex> lock(sidMu);
                survivingSid = extractCookieValue(resp.headerBlock, "SID");
            }
        });
    }
    for (std::thread& r : rotators) {
        r.join();
    }
    stopSweep.store(true, std::memory_order_relaxed);
    sweeper.join();

    EXPECT_EQ(rotateWins.load(), 1);
    ASSERT_EQ(survivingSid.size(), 64U);
    EXPECT_EQ(server.metricsSnapshot().activeSessions, 1U);

    // 4. Logout surviving session.
    {
        httpserver::test_util::ScopedFd fd(httpserver::test_util::connectLoopback(port));
        ASSERT_GE(fd.fd, 0);
        const std::string req =
            "POST /logout HTTP/1.1\r\nHost: localhost\r\nCookie: SID=" + survivingSid +
            "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        ASSERT_TRUE(httpserver::test_util::sendAll(fd.fd, req));
        std::string carry;
        httpserver::test_util::RawHttpResponse resp;
        ASSERT_TRUE(httpserver::test_util::readHttpResponse(fd.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
        EXPECT_NE(resp.headerBlock.find("Max-Age=0"), std::string::npos);
    }

    EXPECT_EQ(server.metricsSnapshot().activeSessions, 0U);

    // 5. Verify maxSessions contention (64 cap).
    std::atomic<int> createdCount{0};
    std::atomic<int> rejectedCount{0};
    std::vector<std::thread> flooders;
    for (int t = 0; t < 4; ++t) {
        flooders.emplace_back([&]() {
            httpserver::test_util::ScopedFd fd(httpserver::test_util::connectLoopback(port));
            ASSERT_GE(fd.fd, 0);
            std::string carry;
            for (int i = 0; i < 20; ++i) {
                const std::string req =
                    "POST /login HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n";
                ASSERT_TRUE(httpserver::test_util::sendAll(fd.fd, req));
                httpserver::test_util::RawHttpResponse resp;
                ASSERT_TRUE(httpserver::test_util::readHttpResponse(fd.fd, carry, true, resp));
                if (resp.headerBlock.find("200 OK") != std::string::npos) {
                    ++createdCount;
                } else if (resp.headerBlock.find("503 Service Unavailable") != std::string::npos) {
                    ++rejectedCount;
                }
            }
        });
    }
    for (std::thread& f : flooders) {
        f.join();
    }
    EXPECT_EQ(createdCount.load(), 64);
    EXPECT_EQ(rejectedCount.load(), 16);
    EXPECT_EQ(server.metricsSnapshot().activeSessions, 64U);

    // 6. Clean shutdown destruction barrier.
    server.stop();
    server.wait();
    const httpserver::MetricsSnapshot snap = server.metricsSnapshot();
    EXPECT_EQ(snap.activeConnections, 0U);
    EXPECT_EQ(snap.outstandingWorkerTasks, 0U);
    EXPECT_EQ(snap.activeSessions, 64U);
}

TEST(SessionIntegrationTest, SubSecondSessionCookiesAndServerExpiry) {
    std::atomic<std::chrono::milliseconds::rep> elapsedMs{0};
    httpserver::SessionConfig scfg;
    scfg.ttl = std::chrono::milliseconds{80};
    scfg.sweepShardsPerSecond = 0;
    scfg.clock = [&elapsedMs]() {
        return httpserver::Session::Clock::time_point{std::chrono::milliseconds{elapsedMs.load()}};
    };
    auto manager = std::make_shared<httpserver::SessionManager>(scfg);

    httpserver::ServerConfig config;
    config.ioThreads = 0;
    config.sessionManager = manager;
    httpserver::Server server(config);
    ASSERT_TRUE(server.use(std::make_shared<httpserver::SessionMiddleware>(manager)));
    ASSERT_TRUE(server.Post("/login", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(ctx.createSession() ? httpserver::HttpStatus::kOk
                                                  : httpserver::HttpStatus::kServiceUnavailable);
    }));
    ASSERT_TRUE(server.Post("/rotate", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(ctx.regenerateSession() ? httpserver::HttpStatus::kOk
                                                      : httpserver::HttpStatus::kUnauthorized);
    }));
    ASSERT_TRUE(server.Post("/current", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(ctx.session() ? httpserver::HttpStatus::kOk
                                             : httpserver::HttpStatus::kUnauthorized);
    }));
    ASSERT_TRUE(server.Post("/logout", [](httpserver::RequestContext& ctx) {
        ctx.response.setStatus(ctx.destroySession() ? httpserver::HttpStatus::kOk
                                                   : httpserver::HttpStatus::kUnauthorized);
    }));
    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();

    httpserver::test_util::RawHttpResponse resp;
    const auto post = [port, &resp](std::string_view path, std::string_view sid = {}) {
        httpserver::test_util::ScopedFd fd(httpserver::test_util::connectLoopback(port));
        std::string req = "POST " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\n";
        if (!sid.empty()) {
            req.append("Cookie: SID=").append(sid).append("\r\n");
        }
        req.append("Content-Length: 0\r\nConnection: close\r\n\r\n");
        std::string carry;
        return fd.fd >= 0 && httpserver::test_util::sendAll(fd.fd, req) &&
               httpserver::test_util::readHttpResponse(fd.fd, carry, true, resp);
    };

    ASSERT_TRUE(post("/login"));
    EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
    const std::string sid = extractCookieValue(resp.headerBlock, "SID");
    ASSERT_EQ(sid.size(), 64U);
    EXPECT_NE(resp.headerBlock.find("set-cookie: SID=" + sid + "; Path=/; Max-Age=1;"),
              std::string::npos);

    elapsedMs.store(40);
    ASSERT_TRUE(post("/rotate", sid));
    EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
    const std::string rotatedSid = extractCookieValue(resp.headerBlock, "SID");
    ASSERT_EQ(rotatedSid.size(), 64U);
    EXPECT_NE(rotatedSid, sid);
    EXPECT_NE(resp.headerBlock.find("set-cookie: SID=" + rotatedSid + "; Path=/; Max-Age=1;"),
              std::string::npos);

    // The rotated session is valid at 79 ms and expires at 80 ms.
    elapsedMs.store(119);
    ASSERT_TRUE(post("/current", rotatedSid));
    EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
    EXPECT_EQ(resp.headerBlock.find("set-cookie:"), std::string::npos);
    elapsedMs.store(120);
    ASSERT_TRUE(post("/current", rotatedSid));
    EXPECT_NE(resp.headerBlock.find("401 Unauthorized"), std::string::npos);

    ASSERT_TRUE(post("/login"));
    const std::string logoutSid = extractCookieValue(resp.headerBlock, "SID");
    ASSERT_EQ(logoutSid.size(), 64U);
    ASSERT_TRUE(post("/logout", logoutSid));
    EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
    EXPECT_NE(resp.headerBlock.find("set-cookie: SID=; Path=/; Max-Age=0;"), std::string::npos);

    server.stop();
    server.wait();
}

TEST(SessionIntegrationTest, MainLoopTimerSweepsExpiredSessionsWithoutExtraThread) {
    auto manager = std::make_shared<httpserver::SessionManager>([]() {
        httpserver::SessionConfig scfg;
        scfg.ttl = std::chrono::milliseconds{80};
        scfg.maxLifetime = std::chrono::seconds{5};
        scfg.sweepShardsPerSecond = 2000;
        scfg.maxEvictPerShard = 64;
        return scfg;
    }());

    httpserver::ServerConfig config;
    config.ioThreads = 0;
    config.sessionManager = manager;

    httpserver::Server server(config);
    ASSERT_TRUE(server.use(std::make_shared<httpserver::SessionMiddleware>(manager)));
    ASSERT_TRUE(server.Post("/login", [](httpserver::RequestContext& ctx) {
        auto s = ctx.createSession();
        ctx.response.setStatus(s ? httpserver::HttpStatus::kOk
                                 : httpserver::HttpStatus::kServiceUnavailable);
        ctx.response.setBody("ok");
    }));

    ASSERT_TRUE(server.start());
    const std::uint16_t port = server.boundPort();
    {
        httpserver::test_util::ScopedFd fd(httpserver::test_util::connectLoopback(port));
        ASSERT_GE(fd.fd, 0);
        const std::string req =
            "POST /login HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        ASSERT_TRUE(httpserver::test_util::sendAll(fd.fd, req));
        std::string carry;
        httpserver::test_util::RawHttpResponse resp;
        ASSERT_TRUE(httpserver::test_util::readHttpResponse(fd.fd, carry, true, resp));
        EXPECT_NE(resp.headerBlock.find("200 OK"), std::string::npos);
    }

    EXPECT_EQ(server.metricsSnapshot().activeSessions, 1U);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    while (std::chrono::steady_clock::now() < deadline &&
           server.metricsSnapshot().activeSessions > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    EXPECT_EQ(server.metricsSnapshot().activeSessions, 0U);

    server.stop();
    server.wait();
    EXPECT_EQ(server.metricsSnapshot().activeConnections, 0U);
    EXPECT_EQ(server.metricsSnapshot().outstandingWorkerTasks, 0U);
}

TEST(SessionIntegrationTest, MainLoopSweepsUseSessionClockForExpiry) {
    using Clock = httpserver::Session::Clock;
    const auto fakeEpoch = Clock::now() - std::chrono::hours{1};
    std::atomic<std::chrono::milliseconds::rep> elapsedMs{0};
    std::atomic<unsigned> clockReads{0};
    httpserver::SessionConfig scfg;
    scfg.ttl = std::chrono::milliseconds{80};
    // Cover every shard on each 1 ms sweep tick.
    scfg.sweepShardsPerSecond = 1000 * httpserver::MemorySessionStorage::kShardCount;
    scfg.clock = [fakeEpoch, &elapsedMs, &clockReads]() noexcept {
        ++clockReads;
        return fakeEpoch + std::chrono::milliseconds{elapsedMs.load()};
    };
    auto manager = std::make_shared<httpserver::SessionManager>(scfg);

    httpserver::ServerConfig config;
    config.ioThreads = 0;
    config.sessionManager = manager;
    httpserver::Server server(config);
    ASSERT_NE(manager->createSession(), nullptr);
    ASSERT_EQ(server.metricsSnapshot().activeSessions, 1U);
    ASSERT_TRUE(server.start());

    const auto waitFor = [](auto ready) {
        const auto deadline = Clock::now() + std::chrono::seconds{3};
        while (!ready() && Clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return ready();
    };

    // With no requests or manager operations, only the Main Loop reads this clock.
    // The third read confirms two earlier sweeps completed with the clock frozen.
    const unsigned readsAfterStart = clockReads.load();
    const bool sweepsObserved = waitFor([&]() {
        return clockReads.load() >= readsAfterStart + 3 ||
               server.metricsSnapshot().activeSessions == 0U;
    });
    ASSERT_EQ(server.metricsSnapshot().activeSessions, 1U);
    ASSERT_TRUE(sweepsObserved) << "Main Loop did not complete two sweeps with the clock frozen";

    elapsedMs.store(scfg.ttl.count() + 1);
    EXPECT_TRUE(waitFor([&]() { return server.metricsSnapshot().activeSessions == 0U; }));
}

TEST(SessionIntegrationTest, MainLoopSweepRecoversFromThrowingSessionClock) {
    using Clock = httpserver::Session::Clock;
    std::atomic<bool> failNextRead{false};
    std::atomic<bool> readFailed{false};
    std::atomic<std::chrono::milliseconds::rep> elapsedMs{0};
    httpserver::SessionConfig scfg;
    scfg.ttl = std::chrono::milliseconds{80};
    scfg.sweepShardsPerSecond = 1000 * httpserver::MemorySessionStorage::kShardCount;
    scfg.clock = [&]() {
        if (failNextRead.exchange(false)) {
            readFailed.store(true);
            throw std::runtime_error("injected session clock failure");
        }
        return Clock::time_point{std::chrono::milliseconds{elapsedMs.load()}};
    };
    auto manager = std::make_shared<httpserver::SessionManager>(scfg);
    httpserver::ServerConfig config;
    config.sessionManager = manager;
    httpserver::Server server(config);
    ASSERT_NE(manager->createSession(), nullptr);

    elapsedMs.store(scfg.ttl.count());
    failNextRead.store(true);
    ASSERT_TRUE(server.start());

    const auto deadline = Clock::now() + std::chrono::seconds{3};
    while (server.metricsSnapshot().activeSessions != 0U && Clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{5});
    }
    EXPECT_TRUE(readFailed.load());
    EXPECT_EQ(server.metricsSnapshot().activeSessions, 0U);
}

TEST(SessionIntegrationTest, MainLoopSweepEvictsMaxLifetimeExpiredSessionBeforeIdleExpiry) {
    using Clock = httpserver::Session::Clock;
    const auto fakeEpoch = Clock::now() - std::chrono::hours{1};
    std::atomic<std::chrono::milliseconds::rep> elapsedMs{0};
    auto storage = std::make_shared<httpserver::MemorySessionStorage>();

    httpserver::SessionConfig scfg;
    scfg.ttl = std::chrono::milliseconds{80};
    scfg.maxLifetime = std::chrono::milliseconds{100};
    scfg.sweepShardsPerSecond = 1000 * httpserver::MemorySessionStorage::kShardCount;
    scfg.clock = [fakeEpoch, &elapsedMs]() noexcept {
        return fakeEpoch + std::chrono::milliseconds{elapsedMs.load()};
    };

    // Pre-populate a session whose idle expiresAt is far in the future,
    // so only absolute maxLifetime triggers eviction.
    const std::string sid(64, 'c');
    auto session = std::make_shared<httpserver::Session>(
        sid, fakeEpoch, fakeEpoch + std::chrono::hours{1});
    ASSERT_TRUE(storage->put(session));

    auto manager = std::make_shared<httpserver::SessionManager>(scfg, storage);
    httpserver::ServerConfig config;
    config.ioThreads = 0;
    config.sessionManager = manager;
    httpserver::Server server(config);
    ASSERT_TRUE(server.start());

    const auto waitFor = [](auto ready) {
        const auto deadline = Clock::now() + std::chrono::seconds{3};
        while (!ready() && Clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{5});
        }
        return ready();
    };

    elapsedMs.store(scfg.maxLifetime.count());
    EXPECT_TRUE(waitFor([&]() { return server.metricsSnapshot().activeSessions == 0U; }));
    EXPECT_EQ(storage->activeSessions(), 0U);
    EXPECT_EQ(storage->get(sid), nullptr);

    server.stop();
    server.wait();
}

} // namespace
