#include "net/event_loop.h"

#include "httpserver/session/session_manager.h"
#include "httpserver/transport/transport.h"
#include "net/socket_ops.h"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <utility>

namespace httpserver::detail {

EventLoop::EventLoop(LoopRole role,
                     ServerConfig config,
                     const Router& router,
                     const MiddlewareChain& middlewareChain,
                     std::shared_ptr<SharedServerState> sharedState,
                     LoopMetrics& loopMetrics,
                     std::shared_ptr<const TlsContext> tlsContext,
                     WorkerPool* workerPool,
                     std::vector<EventLoop*> subLoops)
    : role_(role),
      config_(std::move(config)),
      router_(router),
      middlewareChain_(middlewareChain),
      sharedState_(std::move(sharedState)),
      loopMetrics_(loopMetrics),
      tlsContext_(std::move(tlsContext)),
      workerPool_(workerPool),
      subLoops_(std::move(subLoops)),
      workersJoined_(workerPool_ == nullptr) {}

bool EventLoop::init(std::uint16_t& outBoundPort) {
    outBoundPort = 0;
    if (!poller_.valid() || !sharedState_) {
        return false;
    }

    int err = 0;
    wakeupFd_ = socket_ops::createEventFd(err);
    if (!wakeupFd_) {
        return false;
    }
    if (!poller_.add(wakeupFd_.get(), kWakeupFdSentinelId, kEventRead)) {
        wakeupFd_.reset();
        return false;
    }

    if (role_ == LoopRole::kMain) {
        std::uint16_t boundPort = 0;
        listenFd_ = socket_ops::createListenSocket(
            config_.host, config_.port, config_.listenBacklog, boundPort, err);
        if (!listenFd_) {
            (void)poller_.remove(wakeupFd_.get());
            wakeupFd_.reset();
            return false;
        }
        if (!poller_.add(listenFd_.get(), kListenFdSentinelId, kEventRead)) {
            listenFd_.reset();
            (void)poller_.remove(wakeupFd_.get());
            wakeupFd_.reset();
            return false;
        }
        outBoundPort = boundPort;

        if (config_.sessionManager &&
            config_.sessionManager->config().sweepShardsPerSecond > 0) {
            const std::size_t rate = config_.sessionManager->config().sweepShardsPerSecond;
            if (rate <= 1000) {
                sessionSweepInterval_ = std::chrono::milliseconds(
                    std::max<std::int64_t>(1, static_cast<std::int64_t>(1000 / rate)));
                sessionSweepBatch_ = 1;
            } else {
                sessionSweepInterval_ = std::chrono::milliseconds(1);
                sessionSweepBatch_ = (rate + 999) / 1000;
            }
            hasSessionSweepTimer_ = true;
            sessionSweepDeadline_ = Clock::now() + sessionSweepInterval_;
        }
    }

    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        acceptingTasks_ = true;
    }
    return true;
}

void EventLoop::run() {
    std::vector<PollerEvent> activeEvents;
    activeEvents.reserve(64);
    std::vector<ConnId> continuations;
    continuations.reserve(16);

    while (!exitLoop_) {
        const Clock::time_point now = Clock::now();
        const int timeoutMs = computePollTimeoutMs(now);
        (void)poller_.poll(timeoutMs, activeEvents);

        continuations.clear();
        continuations.swap(deferredContinuations_);

        for (const PollerEvent& ev : activeEvents) {
            if (ev.id == kListenFdSentinelId) {
                if (!draining_ && !listenPaused_) {
                    handleAccept();
                }
                continue;
            }
            if (ev.id == kWakeupFdSentinelId) {
                handleWakeup();
                continue;
            }

            const auto it = connections_.find(ev.id);
            if (it == connections_.end()) {
                // Stale event for an already-closed ConnId; safe no-op.
                continue;
            }
            // Pin shared_ptr solely on the current callback stack frame.
            std::shared_ptr<Connection> conn = it->second;
            conn->handleEvent(ev.events);
        }

        for (const ConnId id : continuations) {
            const auto it = connections_.find(id);
            if (it == connections_.end()) {
                continue;
            }
            std::shared_ptr<Connection> conn = it->second;
            conn->handleContinuation();
        }

        const Clock::time_point afterEvents = Clock::now();
        processExpiredTimers(afterEvents);
        if (draining_) {
            checkDrainProgress(afterEvents);
        }
    }

    closeAllRemainingConnections();
    teardownControlFds();
}

void EventLoop::requestStop() noexcept {
    postTask([this]() { beginDrain(); });
}

void EventLoop::requestFinalExit() noexcept {
    postTask([this]() {
        workersJoined_ = true;
        if (draining_ && connectionsDrained_) {
            exitLoop_ = true;
        }
    });
}

void EventLoop::postTask(Task task) noexcept {
    try {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        if (!acceptingTasks_ || !wakeupFd_) {
            return;
        }
        pendingTasks_.push_back(std::move(task));
        socket_ops::notifyEventFd(wakeupFd_.get());
    } catch (...) {
        // Best-effort noexcept wakeup path.
    }
}

void EventLoop::postWorkerResult(WorkerResult&& result) noexcept {
    try {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        if (!acceptingTasks_ || !wakeupFd_) {
            // result destructs here, releasing Offload Quota slot.
            return;
        }
        pendingWorkerResults_.push_back(std::move(result));
        socket_ops::notifyEventFd(wakeupFd_.get());
    } catch (...) {
        // result destructs here, releasing Offload Quota slot.
    }
}

void EventLoop::postIncomingConnection(PendingConnection&& pending) noexcept {
    try {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        if (!acceptingTasks_ || !wakeupFd_) {
            // pending destructs here, closing fd and releasing activeConnections slot.
            return;
        }
        pendingConnections_.push_back(std::move(pending));
        socket_ops::notifyEventFd(wakeupFd_.get());
    } catch (...) {
        // pending destructs here, closing fd and releasing activeConnections slot.
    }
}

bool EventLoop::modifyPoller(int fd, ConnId id, std::uint32_t events) noexcept {
    return poller_.modify(fd, id, events);
}

void EventLoop::scheduleContinuation(ConnId id) {
    deferredContinuations_.push_back(id);
}

void EventLoop::updateConnectionTimer(Connection& conn, Clock::time_point deadline) {
    cancelConnectionTimer(conn);
    const auto iter = timers_.emplace(deadline, conn.id());
    conn.setTimer(iter);
}

void EventLoop::cancelConnectionTimer(Connection& conn) noexcept {
    if (conn.hasTimer()) {
        timers_.erase(conn.timerIter());
        conn.clearTimer();
    }
}

void EventLoop::closeConnection(ConnId id) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return;
    }

    // Exact 4-step synchronous close sequence (ADR-0001):
    // 1. Erase ConnId from loop connection table (invalidates ID).
    std::shared_ptr<Connection> conn = std::move(it->second);
    connections_.erase(it);

    // 2. Remove active timer entry.
    cancelConnectionTimer(*conn);

    // 3. EPOLL_CTL_DEL(nullptr).
    const int fd = conn->fd();
    if (fd >= 0) {
        (void)poller_.remove(fd);
    }

    // 4. Close socket file descriptor, then release the connection quota slot
    // so Main Loop never observes a freed slot while the old fd is still open.
    conn->markClosedAndCloseFd();
    sharedState_->activeConnections.value.fetch_sub(1, std::memory_order_acq_rel);
}

void EventLoop::handleAccept() {
    for (std::size_t attempts = 0; attempts < config_.perRoundAcceptBudget; ++attempts) {
        if (draining_ || sharedState_->isDraining()) {
            break;
        }

        int err = 0;
        UniqueFd clientFd = socket_ops::acceptNonBlocking(listenFd_.get(), err);
        if (!clientFd) {
            if (err == EAGAIN || err == EWOULDBLOCK) {
                break;
            }
            if (err == ECONNABORTED || err == EPROTO) {
                continue;
            }
            if (err == EMFILE || err == ENFILE) {
                loopMetrics_.emfileBackoffs.inc();
                // Pause listenFd EPOLLIN and retry after acceptBackoff timer.
                (void)poller_.remove(listenFd_.get());
                listenPaused_ = true;
                hasAcceptBackoffTimer_ = true;
                acceptBackoffDeadline_ = Clock::now() + config_.acceptBackoff;
                break;
            }
            break;
        }

        if (draining_ || sharedState_->isDraining()) {
            break;
        }

        const std::size_t current =
            sharedState_->activeConnections.value.load(std::memory_order_acquire);
        if (current >= config_.maxConnections) {
            // clientFd closes automatically on scope exit.
            continue;
        }

        sharedState_->activeConnections.value.fetch_add(1, std::memory_order_acq_rel);
        const ConnId connId = nextConnId_++;
        PendingConnection pending(connId, std::move(clientFd), sharedState_);

        if (subLoops_.empty()) {
            adoptConnection(std::move(pending));
        } else {
            EventLoop* target = subLoops_[nextSubLoopIndex_];
            nextSubLoopIndex_ = (nextSubLoopIndex_ + 1) % subLoops_.size();
            target->postIncomingConnection(std::move(pending));
        }
    }
}

void EventLoop::adoptConnection(PendingConnection pending) {
    if (draining_ || sharedState_->isDraining()) {
        // PendingConnection destructor closes fd and releases slot quota.
        return;
    }

    const ConnId connId = pending.id();
    UniqueFd clientFd = pending.takeFd();
    if (!clientFd) {
        return;
    }

    std::unique_ptr<Transport> transport;
    if (tlsContext_) {
        TlsTransportLimits tlsLimits;
        tlsLimits.maxWriteBufferBytes = config_.maxWriteBufferBytes;
        if (config_.tls.has_value()) {
            tlsLimits.maxTlsInputBytes = config_.tls->maxTlsInputBytes;
            tlsLimits.tlsWriteHeadroom = config_.tls->tlsWriteHeadroom;
            tlsLimits.ciphertextPacingWaterMark = config_.tls->ciphertextPacingWaterMark;
        }
        transport = tlsContext_->createTransport(tlsLimits);
        if (!transport) {
            // PendingConnection destructor closes fd and releases slot quota.
            return;
        }
    } else {
        transport = std::make_unique<PlainTransport>();
    }

    constexpr std::uint32_t kInitialEvents = kEventRead | kEventRdHup;
    if (!poller_.add(clientFd.get(), connId, kInitialEvents)) {
        // PendingConnection destructor releases slot quota.
        return;
    }

    // Slot ownership transfers from PendingConnection to connections_.
    pending.releaseSlotOwnership();

    auto conn = std::make_shared<Connection>(
        *this,
        connId,
        std::move(clientFd),
        std::move(transport),
        kInitialEvents,
        config_,
        router_,
        middlewareChain_,
        loopMetrics_,
        workerPool_);
    connections_.emplace(connId, conn);
    conn->start();
}

void EventLoop::handleWakeup() {
    // Always drain eventfd counter FIRST, then swap queues under mutex,
    // and execute outside the lock (zero lost-wakeup protocol).
    socket_ops::drainEventFd(wakeupFd_.get());

    std::vector<WorkerResult> workerResults;
    std::vector<Task> tasks;
    std::vector<PendingConnection> incoming;
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        workerResults.swap(pendingWorkerResults_);
        tasks.swap(pendingTasks_);
        incoming.swap(pendingConnections_);
    }

    for (WorkerResult& result : workerResults) {
        const auto it = connections_.find(result.connId);
        if (it != connections_.end()) {
            std::shared_ptr<Connection> conn = it->second;
            conn->onWorkerResult(std::move(result));
        }
        // If connId is absent, result.quotaLease destructs and returns quota.
    }
    workerResults.clear();

    for (Task& task : tasks) {
        task();
    }
    for (PendingConnection& pending : incoming) {
        adoptConnection(std::move(pending));
    }
}

void EventLoop::beginDrain() {
    if (draining_) {
        return;
    }
    draining_ = true;
    drainDeadline_ = Clock::now() + config_.drainTimeout;
    sharedState_->publishDrain(drainDeadline_);
    removeAndCloseListenFd();
    if (workerPool_ != nullptr) {
        workerPool_->beginDrain(drainDeadline_);
    }

    if (!subLoops_.empty()) {
        for (EventLoop* sub : subLoops_) {
            sub->postTask([sub]() { sub->onDrainRequested(); });
        }
        connectionsDrained_ = true;
        if (workersJoined_) {
            exitLoop_ = true;
        }
        return;
    }

    drainLocalConnections();
}

void EventLoop::onDrainRequested() {
    if (draining_) {
        return;
    }
    draining_ = true;
    drainDeadline_ = sharedState_->drainDeadline();
    drainLocalConnections();
}

void EventLoop::drainLocalConnections() {
    std::vector<ConnId> ids;
    ids.reserve(connections_.size());
    for (const auto& entry : connections_) {
        ids.push_back(entry.first);
    }
    for (const ConnId id : ids) {
        const auto it = connections_.find(id);
        if (it != connections_.end()) {
            std::shared_ptr<Connection> conn = it->second;
            conn->onServerDrain(drainDeadline_);
        }
    }

    checkDrainProgress(Clock::now());
}

void EventLoop::removeAndCloseListenFd() noexcept {
    hasAcceptBackoffTimer_ = false;
    hasSessionSweepTimer_ = false;
    if (listenFd_) {
        if (!listenPaused_) {
            (void)poller_.remove(listenFd_.get());
        }
        listenPaused_ = false;
        listenFd_.reset();
    }
}

void EventLoop::processExpiredTimers(Clock::time_point now) {
    if (hasSessionSweepTimer_ && now >= sessionSweepDeadline_) {
        if (!draining_ && config_.sessionManager) {
            (void)config_.sessionManager->sweepNextShards(now, sessionSweepBatch_);
            sessionSweepDeadline_ = now + sessionSweepInterval_;
        } else {
            hasSessionSweepTimer_ = false;
        }
    }

    if (hasAcceptBackoffTimer_ && now >= acceptBackoffDeadline_) {
        hasAcceptBackoffTimer_ = false;
        if (!draining_ && listenFd_ && listenPaused_) {
            if (poller_.add(listenFd_.get(), kListenFdSentinelId, kEventRead)) {
                listenPaused_ = false;
            } else {
                hasAcceptBackoffTimer_ = true;
                acceptBackoffDeadline_ = now + config_.acceptBackoff;
            }
        }
    }

    while (!timers_.empty()) {
        const auto it = timers_.begin();
        if (it->first > now) {
            break;
        }
        const ConnId id = it->second;
        timers_.erase(it);

        const auto connIt = connections_.find(id);
        if (connIt == connections_.end()) {
            continue;
        }
        std::shared_ptr<Connection> conn = connIt->second;
        conn->clearTimer();
        conn->onTimerExpired(now);
    }
}

void EventLoop::checkDrainProgress(Clock::time_point now) {
    if (!connectionsDrained_) {
        if (now >= drainDeadline_) {
            closeAllRemainingConnections();
            connectionsDrained_ = true;
        } else if (connections_.empty()) {
            connectionsDrained_ = true;
        }
    }
    if (connectionsDrained_ && workersJoined_) {
        exitLoop_ = true;
    }
}

int EventLoop::computePollTimeoutMs(Clock::time_point now) const noexcept {
    if (!deferredContinuations_.empty()) {
        return 0;
    }
    bool hasDeadline = false;
    Clock::time_point earliest{};

    if (!timers_.empty()) {
        earliest = timers_.begin()->first;
        hasDeadline = true;
    }
    if (hasAcceptBackoffTimer_) {
        if (!hasDeadline || acceptBackoffDeadline_ < earliest) {
            earliest = acceptBackoffDeadline_;
            hasDeadline = true;
        }
    }
    if (hasSessionSweepTimer_ && !draining_) {
        if (!hasDeadline || sessionSweepDeadline_ < earliest) {
            earliest = sessionSweepDeadline_;
            hasDeadline = true;
        }
    }
    if (draining_ && !connectionsDrained_) {
        if (!hasDeadline || drainDeadline_ < earliest) {
            earliest = drainDeadline_;
            hasDeadline = true;
        }
    }

    if (!hasDeadline) {
        return -1;
    }
    if (earliest <= now) {
        return 0;
    }

    // Clamp before casting/adding to prevent signed integer overflow.
    const auto remaining = earliest - now;
    if (remaining >= std::chrono::milliseconds(std::numeric_limits<int>::max())) {
        return std::numeric_limits<int>::max();
    }
    // Round up remaining nanoseconds to milliseconds to avoid busy polling.
    const auto remainingNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count();
    return static_cast<int>((remainingNs + 999'999) / 1'000'000);
}

void EventLoop::closeAllRemainingConnections() {
    std::vector<ConnId> ids;
    ids.reserve(connections_.size());
    for (const auto& entry : connections_) {
        ids.push_back(entry.first);
    }
    for (const ConnId id : ids) {
        closeConnection(id);
    }
}

void EventLoop::teardownControlFds() {
    removeAndCloseListenFd();
    deferredContinuations_.clear();

    std::lock_guard<std::mutex> lock(pendingMutex_);
    acceptingTasks_ = false;
    pendingWorkerResults_.clear();
    pendingTasks_.clear();
    pendingConnections_.clear();
    if (wakeupFd_) {
        (void)poller_.remove(wakeupFd_.get());
        wakeupFd_.reset();
    }
}

} // namespace httpserver::detail
