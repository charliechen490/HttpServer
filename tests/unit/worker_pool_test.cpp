#include "httpserver/log/async_logger.h"
#include "httpserver/middleware/access_log_middleware.h"
#include "httpserver/middleware/middleware.h"
#include "net/shared_server_state.h"
#include "net/worker_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

using httpserver::Handler;
using httpserver::HttpStatus;
using httpserver::MiddlewareChain;
using httpserver::RequestContext;
using httpserver::detail::OffloadQuotaLease;
using httpserver::detail::SharedServerState;
using httpserver::detail::WorkerPool;
using httpserver::detail::WorkerTask;

TEST(WorkerPoolUnitTest, OffloadQuotaLeaseReleasesExactlyOnce) {
    auto state = std::make_shared<SharedServerState>(1);
    state->outstandingWorkerTasks.value.store(1, std::memory_order_relaxed);

    {
        OffloadQuotaLease lease(state);
        OffloadQuotaLease moved = std::move(lease);
        EXPECT_TRUE(moved.active());
        EXPECT_FALSE(lease.active());
        moved.release();
        EXPECT_EQ(state->outstandingWorkerTasks.value.load(std::memory_order_acquire), 0U);
        moved.release();
        EXPECT_EQ(state->outstandingWorkerTasks.value.load(std::memory_order_acquire), 0U);
    }

    EXPECT_EQ(state->outstandingWorkerTasks.value.load(std::memory_order_acquire), 0U);
}

TEST(WorkerPoolUnitTest, EnforcesGlobalOutstandingTaskCapAndRejectsWhenFull) {
    auto state = std::make_shared<SharedServerState>(1);
    MiddlewareChain chain;
    ASSERT_TRUE(chain.freeze());

    WorkerPool pool(1, 2, state);
    pool.start();

    std::promise<void> firstStarted;
    std::future<void> firstStartedFut = firstStarted.get_future();
    std::promise<void> releaseFirst;
    std::shared_future<void> releaseFirstFut = releaseFirst.get_future().share();
    std::atomic<int> executed{0};

    Handler blockingHandler = [&](RequestContext& ctx) {
        if (executed.fetch_add(1, std::memory_order_acq_rel) == 0) {
            firstStarted.set_value();
            releaseFirstFut.wait();
        }
        ctx.response.setStatus(HttpStatus::kOk);
    };

    auto makeTask = [&](std::uint64_t seq) {
        WorkerTask task;
        task.originLoop = nullptr;
        task.connId = seq;
        task.requestSeq = seq;
        task.middlewareChain = &chain;
        task.handler = &blockingHandler;
        task.cancelToken = std::make_shared<std::atomic<bool>>(false);
        task.ctx.bindCancellationToken(task.cancelToken);
        return task;
    };

    ASSERT_TRUE(pool.trySubmit(makeTask(1)));
    firstStartedFut.wait();
    ASSERT_TRUE(pool.trySubmit(makeTask(2)));
    EXPECT_EQ(state->outstandingWorkerTasks.value.load(std::memory_order_acquire), 2U);

    // 3rd task must fail immediately without incrementing quota.
    EXPECT_FALSE(pool.trySubmit(makeTask(3)));
    EXPECT_EQ(state->outstandingWorkerTasks.value.load(std::memory_order_acquire), 2U);

    // Drain immediately at now: unstarted queued task 2 is dropped and releases its slot.
    pool.beginDrain(WorkerPool::Clock::now());
    EXPECT_EQ(state->outstandingWorkerTasks.value.load(std::memory_order_acquire), 1U);

    // New submissions rejected once draining.
    EXPECT_FALSE(pool.trySubmit(makeTask(4)));

    // Unblock running task 1 and join pool; quota returns to 0.
    releaseFirst.set_value();
    pool.join();
    EXPECT_EQ(executed.load(std::memory_order_acquire), 1);
    EXPECT_EQ(state->outstandingWorkerTasks.value.load(std::memory_order_acquire), 0U);
}

TEST(WorkerPoolUnitTest, SkipsPreCancelledQueuedTaskWithoutRunningHandler) {
    auto state = std::make_shared<SharedServerState>(1);
    MiddlewareChain chain;
    ASSERT_TRUE(chain.freeze());

    WorkerPool pool(1, 2, state);
    pool.start();

    std::promise<void> firstStarted;
    std::future<void> firstStartedFut = firstStarted.get_future();
    std::promise<void> releaseFirst;
    std::shared_future<void> releaseFirstFut = releaseFirst.get_future().share();
    std::atomic<bool> secondRan{false};

    Handler firstHandler = [&](RequestContext& ctx) {
        firstStarted.set_value();
        releaseFirstFut.wait();
        ctx.response.setStatus(HttpStatus::kOk);
    };
    Handler secondHandler = [&](RequestContext& ctx) {
        secondRan.store(true, std::memory_order_release);
        ctx.response.setStatus(HttpStatus::kOk);
    };

    auto cancel2 = std::make_shared<std::atomic<bool>>(false);

    WorkerTask t1;
    t1.middlewareChain = &chain;
    t1.handler = &firstHandler;
    t1.cancelToken = std::make_shared<std::atomic<bool>>(false);
    t1.ctx.bindCancellationToken(t1.cancelToken);

    WorkerTask t2;
    t2.middlewareChain = &chain;
    t2.handler = &secondHandler;
    t2.cancelToken = cancel2;
    t2.ctx.bindCancellationToken(cancel2);

    ASSERT_TRUE(pool.trySubmit(std::move(t1)));
    firstStartedFut.wait();
    ASSERT_TRUE(pool.trySubmit(std::move(t2)));

    cancel2->store(true, std::memory_order_release);
    releaseFirst.set_value();
    pool.beginDrain(WorkerPool::Clock::now() + std::chrono::seconds(5));
    pool.join();

    EXPECT_FALSE(secondRan.load(std::memory_order_acquire));
    EXPECT_EQ(state->outstandingWorkerTasks.value.load(std::memory_order_acquire), 0U);
}

TEST(WorkerPoolUnitTest, ConcurrentSubmissionsNeverExceedCap) {
    constexpr std::size_t kCap = 4;
    auto state = std::make_shared<SharedServerState>(1);
    MiddlewareChain chain;
    ASSERT_TRUE(chain.freeze());

    WorkerPool pool(2, kCap, state);
    pool.start();

    std::atomic<std::size_t> maxObserved{0};
    std::atomic<std::size_t> accepted{0};
    std::atomic<std::size_t> rejected{0};

    Handler handler = [&](RequestContext& ctx) {
        const std::size_t cur = state->outstandingWorkerTasks.value.load(std::memory_order_acquire);
        std::size_t prev = maxObserved.load(std::memory_order_relaxed);
        while (cur > prev && !maxObserved.compare_exchange_weak(prev, cur)) {
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        ctx.response.setStatus(HttpStatus::kOk);
    };

    std::vector<std::thread> submitters;
    submitters.reserve(4);
    for (int t = 0; t < 4; ++t) {
        submitters.emplace_back([&, t]() {
            for (int i = 0; i < 25; ++i) {
                WorkerTask task;
                task.connId = static_cast<std::uint64_t>(t * 100 + i + 1);
                task.requestSeq = 1;
                task.middlewareChain = &chain;
                task.handler = &handler;
                task.cancelToken = std::make_shared<std::atomic<bool>>(false);
                task.ctx.bindCancellationToken(task.cancelToken);
                if (pool.trySubmit(std::move(task))) {
                    accepted.fetch_add(1, std::memory_order_relaxed);
                } else {
                    rejected.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (auto& s : submitters) {
        s.join();
    }

    pool.beginDrain(WorkerPool::Clock::now() + std::chrono::seconds(5));
    pool.join();

    EXPECT_GT(accepted.load(std::memory_order_relaxed), 0U);
    EXPECT_EQ(accepted.load(std::memory_order_relaxed) + rejected.load(std::memory_order_relaxed),
              100U);
    EXPECT_LE(maxObserved.load(std::memory_order_relaxed), kCap);
    EXPECT_EQ(state->outstandingWorkerTasks.value.load(std::memory_order_acquire), 0U);
}

TEST(WorkerPoolUnitTest, LogsErrorWithSanitizedPathAndAccess500OnUnhandledExceptions) {
    httpserver::AsyncLoggerConfig logCfg;
    logCfg.mode = httpserver::LogMode::kSyncStderr;
    logCfg.minLevel = httpserver::LogLevel::kInfo;
    auto logger = std::make_shared<httpserver::AsyncLogger>(logCfg);
    ASSERT_TRUE(logger->start());

    auto state = std::make_shared<SharedServerState>(1);
    MiddlewareChain chain;
    ASSERT_TRUE(chain.use(
        std::make_shared<httpserver::AccessLogMiddleware>(logger, httpserver::LogLevel::kInfo)));
    ASSERT_TRUE(chain.freeze());

    WorkerPool pool(1, 4, state);
    pool.start();

    Handler throwStd = [](RequestContext& ctx) {
        ctx.response.setStatus(HttpStatus::kOk);
        throw std::runtime_error("worker\nbroke");
    };
    Handler throwUnknown = [](RequestContext&) { throw 99; };

    testing::internal::CaptureStderr();
    {
        httpserver::HttpRequest req1;
        req1.setMethod(httpserver::HttpMethod::kPost);
        req1.setRawPath("/worker/crash\r\nINJECT");

        WorkerTask t1;
        t1.connId = 1;
        t1.requestSeq = 1;
        t1.middlewareChain = &chain;
        t1.handler = &throwStd;
        t1.logger = logger;
        t1.ctx = RequestContext(std::move(req1));
        t1.cancelToken = std::make_shared<std::atomic<bool>>(false);
        t1.ctx.bindCancellationToken(t1.cancelToken);
        ASSERT_TRUE(pool.trySubmit(std::move(t1)));

        httpserver::HttpRequest req2;
        req2.setMethod(httpserver::HttpMethod::kDelete);
        req2.setRawPath("/worker/unknown");

        WorkerTask t2;
        t2.connId = 2;
        t2.requestSeq = 1;
        t2.middlewareChain = &chain;
        t2.handler = &throwUnknown;
        t2.logger = logger;
        t2.ctx = RequestContext(std::move(req2));
        t2.cancelToken = std::make_shared<std::atomic<bool>>(false);
        t2.ctx.bindCancellationToken(t2.cancelToken);
        ASSERT_TRUE(pool.trySubmit(std::move(t2)));

        pool.beginDrain(WorkerPool::Clock::now() + std::chrono::seconds(5));
        pool.join();
    }
    const std::string output = testing::internal::GetCapturedStderr();

    EXPECT_NE(
        output.find("[ERROR]"), std::string::npos) << output;
    EXPECT_NE(
        output.find("unhandled exception method=POST path=/worker/crash\\r\\nINJECT error=worker\\nbroke"),
        std::string::npos)
        << output;
    EXPECT_NE(
        output.find("unhandled exception method=DELETE path=/worker/unknown error=unknown exception"),
        std::string::npos)
        << output;
    EXPECT_NE(
        output.find("access method=POST path=/worker/crash\\r\\nINJECT status=500 "),
        std::string::npos)
        << output;
    EXPECT_NE(
        output.find("access method=DELETE path=/worker/unknown status=500 "),
        std::string::npos)
        << output;
    EXPECT_EQ(output.find('\r'), std::string::npos) << output;
    EXPECT_EQ(state->outstandingWorkerTasks.value.load(std::memory_order_acquire), 0U);

    // Direct executeChainIsolated sanity check for clean 500 + closeConnection without logger.
    {
        MiddlewareChain emptyChain;
        ASSERT_TRUE(emptyChain.freeze());
        httpserver::HttpRequest req;
        req.setMethod(httpserver::HttpMethod::kGet);
        req.setRawPath("/direct");
        RequestContext ctx(std::move(req));
        ctx.response.setBody("sensitive");
        httpserver::detail::executeChainIsolated(emptyChain, ctx, throwStd, nullptr);
        EXPECT_EQ(ctx.response.status(), HttpStatus::kInternalServerError);
        EXPECT_TRUE(ctx.response.closeConnection());
        EXPECT_EQ(ctx.response.body(), "Internal Server Error");
    }

    logger->stop();
}

} // namespace
