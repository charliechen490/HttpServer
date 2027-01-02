#pragma once

#include "httpserver/http/http_response.h"
#include "httpserver/http/request_context.h"
#include "httpserver/middleware/middleware.h"
#include "httpserver/net/types.h"
#include "net/shared_server_state.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace httpserver::detail {

class EventLoop;

// Move-only RAII lease covering one slot of global Offload Quota
// (outstandingWorkerTasks = queued + running + pending results).
// Releases the slot exactly once when destroyed or explicitly released.
class OffloadQuotaLease {
public:
    OffloadQuotaLease() noexcept = default;
    explicit OffloadQuotaLease(std::shared_ptr<SharedServerState> state) noexcept
        : state_(std::move(state)) {}
    ~OffloadQuotaLease() { release(); }

    OffloadQuotaLease(const OffloadQuotaLease&) = delete;
    OffloadQuotaLease& operator=(const OffloadQuotaLease&) = delete;

    OffloadQuotaLease(OffloadQuotaLease&& other) noexcept
        : state_(std::move(other.state_)) {}

    OffloadQuotaLease& operator=(OffloadQuotaLease&& other) noexcept {
        if (this != &other) {
            release();
            state_ = std::move(other.state_);
        }
        return *this;
    }

    bool active() const noexcept { return state_ != nullptr; }

    void release() noexcept {
        if (state_ != nullptr) {
            state_->outstandingWorkerTasks.value.fetch_sub(1, std::memory_order_acq_rel);
            state_.reset();
        }
    }

private:
    std::shared_ptr<SharedServerState> state_;
};

// Explicit move-only offload payload from owning Sub Loop to Worker Pool.
// Never carries a raw Connection pointer or shared_ptr<Connection>.
struct WorkerTask {
    EventLoop* originLoop = nullptr;
    ConnId connId = kInvalidConnId;
    std::uint64_t requestSeq = 0;
    const MiddlewareChain* middlewareChain = nullptr;
    const Handler* handler = nullptr;
    std::shared_ptr<AsyncLogger> logger;
    RequestContext ctx;
    std::shared_ptr<std::atomic<bool>> cancelToken;
    OffloadQuotaLease quotaLease;
};

// Explicit move-only result posted back from Worker Pool to owning Sub Loop.
struct WorkerResult {
    ConnId connId = kInvalidConnId;
    std::uint64_t requestSeq = 0;
    HttpResponse response;
    OffloadQuotaLease quotaLease;
};

// Optional bounded compute pool executing WorkerPool-mode routes together with
// the full global onion middleware chain on the same worker stack.
class WorkerPool {
public:
    using Clock = std::chrono::steady_clock;

    WorkerPool(std::size_t threadCount,
               std::size_t maxOutstandingTasks,
               std::shared_ptr<SharedServerState> sharedState);
    ~WorkerPool();

    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    void start();

    // Acquires global Offload Quota and enqueues task. Returns false without
    // modifying quota if the pool is full or already draining.
    [[nodiscard]] bool trySubmit(WorkerTask&& task) noexcept;

    // Closes new submissions under queueMutex_ and records the single global
    // drainDeadline. Drops any queued unstarted tasks immediately if deadline
    // has already passed.
    void beginDrain(Clock::time_point drainDeadline) noexcept;

    // Joins all worker threads. Idempotent; never detaches. Must be called by
    // an external lifecycle thread while EventLoops remain alive.
    void join();

private:
    bool tryAcquireQuota() noexcept;
    void workerMain();

    std::size_t threadCount_ = 0;
    std::size_t maxOutstandingTasks_ = 0;
    std::shared_ptr<SharedServerState> sharedState_;

    std::mutex queueMutex_;
    std::condition_variable cv_;
    std::deque<WorkerTask> queue_;
    bool accepting_ = false;
    bool draining_ = false;
    Clock::time_point drainDeadline_{};

    std::mutex lifecycleMutex_;
    std::vector<std::thread> workers_;
};

// Runs the onion chain + terminal handler; any escaping exception is isolated by
// replacing ctx.response with a clean generic 500 that closes the connection, and
// emitting an ERROR diagnostic log when logger is configured.
// Shared by the IoLoop (Connection) and WorkerPool execution paths.
void executeChainIsolated(const MiddlewareChain& chain,
                          RequestContext& ctx,
                          const Handler& handler,
                          AsyncLogger* logger = nullptr);

} // namespace httpserver::detail
