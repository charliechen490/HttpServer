#include "httpserver/middleware/middleware.h"
#include "httpserver/net/types.h"
#include "httpserver/router/router.h"
#include "metrics/loop_metrics.h"
#include "net/event_loop.h"
#include "net/shared_server_state.h"
#include "net/socket_ops.h"
#include "net/unique_fd.h"

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <memory>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

using httpserver::MiddlewareChain;
using httpserver::Router;
using httpserver::ServerConfig;
using httpserver::detail::EventLoop;
using httpserver::detail::LoopMetrics;
using httpserver::detail::LoopRole;
using httpserver::detail::OffloadQuotaLease;
using httpserver::detail::PendingConnection;
using httpserver::detail::SharedServerState;
using httpserver::detail::UniqueFd;
using httpserver::detail::WorkerResult;

OffloadQuotaLease makeQuotaLease(const std::shared_ptr<SharedServerState>& state) {
    state->outstandingWorkerTasks.value.fetch_add(1, std::memory_order_acq_rel);
    return OffloadQuotaLease(state);
}

TEST(EventLoopWakeupTest, CoalescesMixedQueueEnqueuesIntoSingleEventFdNotification) {
    ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.drainTimeout = std::chrono::milliseconds(500);
    config.shutdownTimeout = std::chrono::milliseconds(0);

    Router router;
    MiddlewareChain middleware;
    ASSERT_TRUE(middleware.freeze());
    ASSERT_TRUE(router.freeze(0));

    auto sharedState = std::make_shared<SharedServerState>(1);
    LoopMetrics metrics;

    EventLoop loop(LoopRole::kSub, config, router, middleware, sharedState, metrics);
    std::uint16_t ignoredPort = 0;
    std::string err;
    ASSERT_TRUE(loop.init(ignoredPort, &err)) << err;
    ASSERT_GE(loop.wakeupFdForTest(), 0);

    // Enqueue across all three cross-thread queues while the loop is not yet running.
    // All 30 submissions must coalesce into a single empty -> non-empty eventfd write.
    constexpr int kTasksPerKind = 10;
    std::atomic<int> tasksExecuted{0};
    for (int i = 0; i < kTasksPerKind; ++i) {
        loop.postTask([&tasksExecuted]() {
            tasksExecuted.fetch_add(1, std::memory_order_acq_rel);
        });
    }
    for (int i = 0; i < kTasksPerKind; ++i) {
        WorkerResult res;
        res.connId = httpserver::kFirstConnId + static_cast<httpserver::ConnId>(i);
        res.requestSeq = 1;
        res.quotaLease = makeQuotaLease(sharedState);
        loop.postWorkerResult(std::move(res));
    }

    std::vector<UniqueFd> peerFds;
    peerFds.reserve(kTasksPerKind);
    for (int i = 0; i < kTasksPerKind; ++i) {
        int pair[2]{-1, -1};
        ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, pair), 0);
        UniqueFd serverFd(pair[0]);
        peerFds.emplace_back(pair[1]);
        sharedState->activeConnections.value.fetch_add(1, std::memory_order_acq_rel);
        PendingConnection pending(
            httpserver::kFirstConnId + static_cast<httpserver::ConnId>(100 + i),
            std::move(serverFd),
            sharedState);
        loop.postIncomingConnection(std::move(pending));
    }

    std::uint64_t eventCounter = 0;
    const ssize_t n = ::read(loop.wakeupFdForTest(), &eventCounter, sizeof(eventCounter));
    ASSERT_EQ(n, static_cast<ssize_t>(sizeof(eventCounter)));
    EXPECT_EQ(eventCounter, 1U);

    // Re-signal eventfd so run() wakes immediately and drains every queued item.
    httpserver::detail::socket_ops::notifyEventFd(loop.wakeupFdForTest());

    std::promise<void> allTasksDone;
    auto allTasksFuture = allTasksDone.get_future();
    loop.postTask([&allTasksDone]() { allTasksDone.set_value(); });

    std::thread loopThread([&loop]() { loop.run(); });

    ASSERT_EQ(allTasksFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(tasksExecuted.load(std::memory_order_acquire), kTasksPerKind);
    EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(std::memory_order_acquire), 0U);

    // Close peer ends and shut down cleanly.
    peerFds.clear();
    loop.requestStop();
    loop.requestFinalExit();
    loopThread.join();

    EXPECT_EQ(sharedState->activeConnections.value.load(std::memory_order_acquire), 0U);
}

TEST(EventLoopWakeupTest, ConcurrentMultiProducerBurstsHaveZeroLostWakeupsAndCleanTeardown) {
    ServerConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.drainTimeout = std::chrono::milliseconds(500);
    config.shutdownTimeout = std::chrono::milliseconds(0);

    Router router;
    MiddlewareChain middleware;
    ASSERT_TRUE(middleware.freeze());
    ASSERT_TRUE(router.freeze(0));

    auto sharedState = std::make_shared<SharedServerState>(1);
    LoopMetrics metrics;

    EventLoop loop(LoopRole::kSub, config, router, middleware, sharedState, metrics);
    std::uint16_t ignoredPort = 0;
    std::string err;
    ASSERT_TRUE(loop.init(ignoredPort, &err)) << err;

    std::thread loopThread([&loop]() { loop.run(); });

    // Sequential empty -> non-empty -> empty -> non-empty transitions must never miss a wakeup.
    for (int round = 0; round < 20; ++round) {
        std::promise<void> done;
        auto fut = done.get_future();
        loop.postTask([&done]() { done.set_value(); });
        ASSERT_EQ(fut.wait_for(std::chrono::seconds(5)), std::future_status::ready)
            << "lost wakeup on sequential round " << round;
    }

    // Multi-threaded burst across postTask and postWorkerResult.
    constexpr int kProducers = 4;
    constexpr int kTasksPerProducer = 500;
    constexpr int kResultsPerProducer = 200;
    std::atomic<int> completedTasks{0};
    std::promise<void> burstComplete;
    auto burstFuture = burstComplete.get_future();

    std::vector<std::thread> producers;
    producers.reserve(kProducers);
    for (int p = 0; p < kProducers; ++p) {
        producers.emplace_back([&, p]() {
            for (int i = 0; i < kTasksPerProducer; ++i) {
                loop.postTask([&]() {
                    if (completedTasks.fetch_add(1, std::memory_order_acq_rel) + 1 ==
                        kProducers * kTasksPerProducer) {
                        burstComplete.set_value();
                    }
                });
                if (i < kResultsPerProducer) {
                    WorkerResult res;
                    res.connId = httpserver::kFirstConnId +
                                 static_cast<httpserver::ConnId>(p * 1000 + i);
                    res.requestSeq = 1;
                    res.quotaLease = makeQuotaLease(sharedState);
                    loop.postWorkerResult(std::move(res));
                }
            }
        });
    }

    for (std::thread& t : producers) {
        t.join();
    }

    ASSERT_EQ(burstFuture.wait_for(std::chrono::seconds(10)), std::future_status::ready);
    EXPECT_EQ(completedTasks.load(std::memory_order_acquire), kProducers * kTasksPerProducer);

    // Flush any remaining worker results queued after the last task.
    std::promise<void> drainFence;
    auto drainFenceFuture = drainFence.get_future();
    loop.postTask([&drainFence]() { drainFence.set_value(); });
    ASSERT_EQ(drainFenceFuture.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    EXPECT_EQ(sharedState->outstandingWorkerTasks.value.load(std::memory_order_acquire), 0U);

    // Exercise concurrent postTask racing with loop teardown (must never touch closed fd).
    std::atomic<bool> stopPosting{false};
    std::thread latePoster([&]() {
        while (!stopPosting.load(std::memory_order_acquire)) {
            loop.postTask([]() {});
        }
    });

    loop.requestStop();
    loop.requestFinalExit();
    loopThread.join();

    stopPosting.store(true, std::memory_order_release);
    latePoster.join();
}

} // namespace
