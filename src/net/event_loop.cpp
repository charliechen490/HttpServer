#include "net/event_loop.h"

#include "httpserver/session/session_manager.h"
#include "httpserver/transport/transport.h"
#include "net/connection_host.h"
#include "net/socket_ops.h"

#include <algorithm>
#include <cerrno>
#include <limits>
#include <utility>

namespace httpserver::detail {

// Production ConnectionHost exclusively owned by one Connection on its owning EventLoop.
// Owns the connection's UniqueFd and stamps originLoop when submitting WorkerTasks.
class EventLoop::EventLoopConnectionHost final : public ConnectionHost {
public:
    EventLoopConnectionHost(EventLoop& loop, ConnId id, UniqueFd fd) noexcept
        : loop_(loop), id_(id), fd_(std::move(fd)) {}

    WireReadResult readWire(Buffer& dst, std::size_t maxBytes) override {
        WireReadResult out;
        if (maxBytes == 0) {
            out.wouldBlock = true;
            return out;
        }
        if (!fd_) {
            out.err = EBADF;
            return out;
        }
        const ReadFdResult res = dst.readFd(fd_.get(), maxBytes);
        out.bytesRead = res.bytesRead;
        out.eof = res.eof;
        if (res.budgetZero || res.err == EAGAIN || res.err == EWOULDBLOCK) {
            out.wouldBlock = true;
        } else {
            out.err = res.err;
        }
        return out;
    }

    WireWriteResult writeWire(std::string_view data) override {
        WireWriteResult out;
        if (data.empty()) {
            return out;
        }
        if (!fd_) {
            out.err = EBADF;
            return out;
        }
        int err = 0;
        const ssize_t n = socket_ops::sendNoSignal(fd_.get(), data.data(), data.size(), err);
        if (n > 0) {
            out.bytesWritten = static_cast<std::size_t>(n);
        } else if (n < 0 && (err == EAGAIN || err == EWOULDBLOCK)) {
            out.wouldBlock = true;
        } else {
            out.err = (err != 0) ? err : EPIPE;
        }
        return out;
    }

    WireDiscardResult discardWire(std::size_t maxBytes) noexcept override {
        WireDiscardResult out;
        if (maxBytes == 0) {
            return out;
        }
        if (!fd_) {
            out.err = EBADF;
            return out;
        }
        char discardBuf[8192];
        const std::size_t toRead = std::min(maxBytes, sizeof(discardBuf));
        int err = 0;
        const ssize_t n = socket_ops::recvDiscard(fd_.get(), discardBuf, toRead, err);
        if (n > 0) {
            out.bytesDiscarded = static_cast<std::size_t>(n);
        } else if (n == 0) {
            out.eof = true;
        } else if (err == EAGAIN || err == EWOULDBLOCK) {
            out.wouldBlock = true;
        } else {
            out.err = err;
        }
        return out;
    }

    void shutdownWrite() noexcept override {
        if (fd_) {
            socket_ops::shutdownWrite(fd_.get());
        }
    }

    int getWireError() noexcept override {
        if (!fd_) {
            return EBADF;
        }
        return socket_ops::getSocketError(fd_.get());
    }

    void closeWire() noexcept override {
        fd_.reset();
    }

    bool updateInterest(std::uint32_t events) noexcept override {
        if (!fd_) {
            return false;
        }
        return loop_.poller_.modify(fd_.get(), id_, events);
    }

    void setTimer(Clock::time_point deadline) override {
        loop_.updateConnectionTimer(id_, deadline);
    }

    void cancelTimer() noexcept override {
        loop_.cancelConnectionTimer(id_);
    }

    void scheduleContinuation() override {
        loop_.deferredContinuations_.push_back(id_);
    }

    void requestClose() noexcept override {
        loop_.closeConnection(id_);
    }

    bool isDraining() const noexcept override {
        return loop_.isDraining();
    }

    Clock::time_point drainDeadline() const noexcept override {
        return loop_.drainDeadline();
    }

    Clock::time_point now() const noexcept override {
        return Clock::now();
    }

    bool submitWorkerTask(WorkerTask&& task) noexcept override {
        if (loop_.workerPool_ == nullptr || loop_.isDraining()) {
            return false;
        }
        task.originLoop = &loop_;
        return loop_.workerPool_->trySubmit(std::move(task));
    }

    Buffer& responseScratchBuffer() noexcept override {
        return loop_.responseScratchBuffer_;
    }

private:
    EventLoop& loop_;
    ConnId id_;
    UniqueFd fd_;
};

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

bool EventLoop::init(std::uint16_t& outBoundPort, std::string* errorOut) {
    auto setError = [errorOut](std::string msg) {
        if (errorOut != nullptr) {
            *errorOut = std::move(msg);
        }
    };

    outBoundPort = 0;
    if (!poller_.valid() || !sharedState_) {
        setError("failed to initialize epoll instance");
        return false;
    }

    int err = 0;
    wakeupFd_ = socket_ops::createEventFd(err);
    if (!wakeupFd_) {
        setError("failed to create wakeup eventfd: " + socket_ops::errnoToString(err));
        return false;
    }
    if (!poller_.add(wakeupFd_.get(), kWakeupFdSentinelId, kEventRead)) {
        wakeupFd_.reset();
        setError("failed to register wakeup eventfd with epoll");
        return false;
    }

    if (role_ == LoopRole::kMain) {
        std::uint16_t boundPort = 0;
        listenFd_ = socket_ops::createListenSocket(
            config_.host, config_.port, config_.listenBacklog, boundPort, err);
        if (!listenFd_) {
            (void)poller_.remove(wakeupFd_.get());
            wakeupFd_.reset();
            setError("failed to bind listen socket on " + config_.host + ":" +
                     std::to_string(config_.port) + ": " + socket_ops::errnoToString(err));
            return false;
        }
        if (!poller_.add(listenFd_.get(), kListenFdSentinelId, kEventRead)) {
            listenFd_.reset();
            (void)poller_.remove(wakeupFd_.get());
            wakeupFd_.reset();
            setError("failed to register listen socket with epoll");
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
            std::shared_ptr<Connection> conn = it->second.connection;
            conn->handleEvent(ev.events);
        }

        for (const ConnId id : continuations) {
            const auto it = connections_.find(id);
            if (it == connections_.end()) {
                continue;
            }
            std::shared_ptr<Connection> conn = it->second.connection;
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
    int wakeFd = -1;
    try {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        if (!acceptingTasks_ || !wakeupFd_) {
            return;
        }
        const bool wasEmpty = isPendingQueueEmptyLocked();
        pendingTasks_.push_back(std::move(task));
        if (wasEmpty) {
            wakeFd = wakeupFd_.get();
        }
    } catch (...) {
        // Best-effort noexcept wakeup path.
        return;
    }
    if (wakeFd >= 0) {
        socket_ops::notifyEventFd(wakeFd);
    }
}

void EventLoop::postWorkerResult(WorkerResult&& result) noexcept {
    int wakeFd = -1;
    try {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        if (!acceptingTasks_ || !wakeupFd_) {
            // result destructs here, releasing Offload Quota slot.
            return;
        }
        const bool wasEmpty = isPendingQueueEmptyLocked();
        pendingWorkerResults_.push_back(std::move(result));
        if (wasEmpty) {
            wakeFd = wakeupFd_.get();
        }
    } catch (...) {
        // result destructs here, releasing Offload Quota slot.
        return;
    }
    if (wakeFd >= 0) {
        socket_ops::notifyEventFd(wakeFd);
    }
}

void EventLoop::postIncomingConnection(PendingConnection&& pending) noexcept {
    int wakeFd = -1;
    try {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        if (!acceptingTasks_ || !wakeupFd_) {
            // pending destructs here, closing fd and releasing activeConnections slot.
            return;
        }
        const bool wasEmpty = isPendingQueueEmptyLocked();
        pendingConnections_.push_back(std::move(pending));
        if (wasEmpty) {
            wakeFd = wakeupFd_.get();
        }
    } catch (...) {
        // pending destructs here, closing fd and releasing activeConnections slot.
        return;
    }
    if (wakeFd >= 0) {
        socket_ops::notifyEventFd(wakeFd);
    }
}

void EventLoop::eraseSlotTimer(ConnectionSlot& slot) noexcept {
    if (slot.timerIter.has_value()) {
        // Extract and clear slot iterator BEFORE erasing from timers_.
        const TimerIter existing = *slot.timerIter;
        slot.timerIter.reset();
        timers_.erase(existing);
    }
}

void EventLoop::updateConnectionTimer(ConnId id, Clock::time_point deadline) {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return;
    }
    ConnectionSlot& slot = it->second;
    eraseSlotTimer(slot);
    slot.timerIter = timers_.emplace(deadline, id);
}

void EventLoop::cancelConnectionTimer(ConnId id) noexcept {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return;
    }
    eraseSlotTimer(it->second);
}

void EventLoop::closeConnection(ConnId id) noexcept {
    const auto it = connections_.find(id);
    if (it == connections_.end()) {
        return;
    }

    // Exact 4-step synchronous close sequence (ADR-0001 & ADR-0003):
    // 1. Erase ConnId from loop connection table (invalidates ID).
    ConnectionSlot slot = std::move(it->second);
    connections_.erase(it);

    // 2. Extract and clear slot timer iterator, then remove active timer entry.
    eraseSlotTimer(slot);

    // 3. EPOLL_CTL_DEL(nullptr) while the socket fd is still open.
    if (slot.fd >= 0) {
        (void)poller_.remove(slot.fd);
    }

    // 4. Mark connection closed, cancel in-flight worker, and close fd via ConnectionHost,
    // then release the connection quota slot so Main Loop never observes a freed slot
    // while the old fd is still open.
    slot.connection->markClosedAndCloseWire();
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
            loopMetrics_.rejectedMaxConnections.inc();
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
    const int rawFd = clientFd.get();
    auto host = std::make_unique<EventLoopConnectionHost>(*this, connId, std::move(clientFd));
    auto conn = std::make_shared<Connection>(
        connId,
        std::move(host),
        std::move(transport),
        kInitialEvents,
        config_,
        router_,
        middlewareChain_,
        loopMetrics_);

    if (!poller_.add(rawFd, connId, kInitialEvents)) {
        // PendingConnection destructor releases slot quota; conn/host closes fd.
        return;
    }

    try {
        ConnectionSlot slot;
        slot.connection = conn;
        slot.fd = rawFd;
        connections_.emplace(connId, std::move(slot));
    } catch (...) {
        (void)poller_.remove(rawFd);
        throw;
    }

    // Slot ownership transfers from PendingConnection to connections_ after emplace succeeds.
    pending.releaseSlotOwnership();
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
            std::shared_ptr<Connection> conn = it->second.connection;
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
            std::shared_ptr<Connection> conn = it->second.connection;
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
            sessionSweepDeadline_ = now + sessionSweepInterval_;
            std::optional<Session::Clock::time_point> sweepNow;
            try {
                sweepNow = config_.sessionManager->now();
            } catch (...) {
                // Skip this sweep when the user-supplied clock fails.
            }
            if (sweepNow) {
                (void)config_.sessionManager->sweepNextShards(*sweepNow, sessionSweepBatch_);
            }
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

        const auto connIt = connections_.find(id);
        if (connIt == connections_.end()) {
            timers_.erase(it);
            continue;
        }
        ConnectionSlot& slot = connIt->second;
        std::shared_ptr<Connection> conn = slot.connection;
        // Extract and clear slot timerIter BEFORE erasing from timers_ or dispatching callback.
        if (slot.timerIter.has_value() && *slot.timerIter == it) {
            const TimerIter expired = *slot.timerIter;
            slot.timerIter.reset();
            timers_.erase(expired);
        } else {
            timers_.erase(it);
            continue;
        }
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
        // Keep wakeupFd_ open until ~EventLoop() so a producer that captured the fd
        // before unlocking pendingMutex_ cannot write to a closed or reused fd.
    }
}

} // namespace httpserver::detail
