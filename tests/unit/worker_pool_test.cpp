#include "httpserver/middleware/middleware.h"
#include "net/shared_server_state.h"
#include "net/worker_pool.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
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

} // namespace
