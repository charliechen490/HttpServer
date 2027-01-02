#include "net/worker_pool.h"

#include "httpserver/http/http_types.h"
#include "httpserver/log/async_logger.h"
#include "net/event_loop.h"

#include <exception>
#include <string>
#include <string_view>
#include <utility>

namespace httpserver::detail {
namespace {

void setGenericInternalServerError(RequestContext& ctx) {
    ctx.response = HttpResponse{};
    ctx.response.setStatus(HttpStatus::kInternalServerError);
    ctx.response.setCloseConnection(true);
    ctx.response.setBody(std::string(defaultReasonPhrase(HttpStatus::kInternalServerError)));
}

void logUnhandledException(AsyncLogger* logger,
                           const RequestContext& ctx,
                           std::string_view summary) noexcept {
    if (logger == nullptr || !logger->shouldLog(LogLevel::kError)) {
        return;
    }
    try {
        const std::string_view method = httpMethodToString(ctx.request.method());
        const std::string sanitizedPath = sanitizeLogField(ctx.request.rawPath());
        const std::string sanitizedError = sanitizeLogField(
            summary.empty() ? std::string_view("std::exception") : summary);

        std::string msg;
        msg.reserve(48 + method.size() + sanitizedPath.size() + sanitizedError.size());
        msg.append("unhandled exception method=");
        msg.append(method);
        msg.append(" path=");
        msg.append(sanitizedPath);
        msg.append(" error=");
        msg.append(sanitizedError);
        logger->error(msg);
    } catch (...) {
    }
}

} // namespace

WorkerPool::WorkerPool(std::size_t threadCount,
                       std::size_t maxOutstandingTasks,
                       std::shared_ptr<SharedServerState> sharedState)
    : threadCount_(threadCount),
      maxOutstandingTasks_(maxOutstandingTasks),
      sharedState_(std::move(sharedState)) {}

WorkerPool::~WorkerPool() {
    beginDrain(Clock::now());
    join();
}

void WorkerPool::start() {
    std::lock_guard<std::mutex> lifeLock(lifecycleMutex_);
    if (!workers_.empty() || threadCount_ == 0) {
        return;
    }

    {
        std::lock_guard<std::mutex> qLock(queueMutex_);
        accepting_ = true;
        draining_ = false;
    }

    workers_.reserve(threadCount_);
    for (std::size_t i = 0; i < threadCount_; ++i) {
        workers_.emplace_back([this]() { workerMain(); });
    }
}

bool WorkerPool::tryAcquireQuota() noexcept {
    if (!sharedState_ || maxOutstandingTasks_ == 0) {
        return false;
    }
    auto& counter = sharedState_->outstandingWorkerTasks.value;
    std::size_t current = counter.load(std::memory_order_acquire);
    while (current < maxOutstandingTasks_) {
        if (counter.compare_exchange_weak(
                current, current + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

bool WorkerPool::trySubmit(WorkerTask&& task) noexcept {
    if (!tryAcquireQuota()) {
        return false;
    }

    OffloadQuotaLease lease(sharedState_);
    try {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (!accepting_) {
            // lease destructor releases quota slot immediately.
            return false;
        }
        queue_.push_back(std::move(task));
        queue_.back().quotaLease = std::move(lease);
    } catch (...) {
        return false;
    }

    cv_.notify_one();
    return true;
}

void WorkerPool::beginDrain(Clock::time_point drainDeadline) noexcept {
    std::deque<WorkerTask> toDrop;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        if (!draining_) {
            accepting_ = false;
            draining_ = true;
            drainDeadline_ = drainDeadline;
        }
        if (Clock::now() >= drainDeadline_) {
            toDrop.swap(queue_);
        }
    }
    cv_.notify_all();
    // toDrop destructs outside lock, returning Offload Quota for unstarted tasks.
}

void WorkerPool::join() {
    std::vector<std::thread> toJoin;
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        toJoin = std::move(workers_);
    }
    for (std::thread& t : toJoin) {
        if (t.joinable()) {
            t.join();
        }
    }
}

void WorkerPool::workerMain() {
    for (;;) {
        WorkerTask task;
        std::deque<WorkerTask> toDrop;
        {
            std::unique_lock<std::mutex> lock(queueMutex_);
            cv_.wait(lock, [this]() { return !queue_.empty() || draining_; });

            if (draining_) {
                if (Clock::now() >= drainDeadline_) {
                    toDrop.swap(queue_);
                    lock.unlock();
                    break;
                }
                if (queue_.empty()) {
                    break;
                }
            }

            task = std::move(queue_.front());
            queue_.pop_front();
        }

        // Drop cancelled tasks prior to execution and return quota immediately.
        if (task.cancelToken && task.cancelToken->load(std::memory_order_acquire)) {
            continue;
        }

        if (task.middlewareChain != nullptr && task.handler != nullptr) {
            executeChainIsolated(
                *task.middlewareChain, task.ctx, *task.handler, task.logger.get());
        }

        if (task.originLoop != nullptr) {
            WorkerResult result;
            result.connId = task.connId;
            result.requestSeq = task.requestSeq;
            result.response = std::move(task.ctx.response);
            result.quotaLease = std::move(task.quotaLease);
            task.originLoop->postWorkerResult(std::move(result));
        }
        // If originLoop is null (unit tests), task.quotaLease releases quota here.
    }
}

void executeChainIsolated(const MiddlewareChain& chain,
                          RequestContext& ctx,
                          const Handler& handler,
                          AsyncLogger* logger) {
    try {
        chain.execute(ctx, handler);
    } catch (const std::exception& ex) {
        const char* what = ex.what();
        logUnhandledException(
            logger, ctx, what != nullptr ? std::string_view(what) : std::string_view{});
        setGenericInternalServerError(ctx);
    } catch (...) {
        logUnhandledException(logger, ctx, "unknown exception");
        setGenericInternalServerError(ctx);
    }
}

} // namespace httpserver::detail
