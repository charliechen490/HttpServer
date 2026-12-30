#include "net/event_loop.h"

#include "httpserver/transport/transport.h"
#include "net/socket_ops.h"

#include <cerrno>
#include <limits>
#include <utility>

namespace httpserver::detail {

EventLoop::EventLoop(ServerConfig config, RequestHandler requestHandler)
    : config_(std::move(config)),
      requestHandler_(std::move(requestHandler)) {}

bool EventLoop::init(std::uint16_t& outBoundPort) {
    outBoundPort = 0;
    if (!poller_.valid()) {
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

    std::uint16_t boundPort = 0;
    listenFd_ = socket_ops::createListenSocket(
        config_.host, config_.port, config_.listenBacklog, boundPort, err);
    if (!listenFd_) {
        poller_.remove(wakeupFd_.get());
        wakeupFd_.reset();
        return false;
    }
    if (!poller_.add(listenFd_.get(), kListenFdSentinelId, kEventRead)) {
        listenFd_.reset();
        poller_.remove(wakeupFd_.get());
        wakeupFd_.reset();
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        acceptingTasks_ = true;
    }
    outBoundPort = boundPort;
    return true;
}

void EventLoop::run() {
    std::vector<PollerEvent> activeEvents;
    activeEvents.reserve(64);

    while (!exitLoop_) {
        const Clock::time_point now = Clock::now();
        const int timeoutMs = computePollTimeoutMs(now);
        (void)poller_.poll(timeoutMs, activeEvents);

        for (const PollerEvent& ev : activeEvents) {
            if (ev.id == kListenFdSentinelId) {
                if (!draining_) {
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
    try {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        if (!acceptingTasks_ || !wakeupFd_) {
            return;
        }
        pendingTasks_.emplace_back([this]() { beginDrain(); });
        socket_ops::notifyEventFd(wakeupFd_.get());
    } catch (...) {
        // Best-effort noexcept stop path.
    }
}

bool EventLoop::modifyPoller(int fd, ConnId id, std::uint32_t events) noexcept {
    return poller_.modify(fd, id, events);
}

void EventLoop::updateConnectionTimer(Connection& conn, Clock::time_point deadline) {
    if (conn.hasTimer()) {
        timers_.erase(conn.timerIter());
        conn.clearTimer();
    }
    const auto iter = timers_.emplace(deadline, conn.id());
    conn.setTimer(iter);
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
    activeConnections_.fetch_sub(1, std::memory_order_release);

    // 2. Remove active timer entry.
    if (conn->hasTimer()) {
        timers_.erase(conn->timerIter());
        conn->clearTimer();
    }

    // 3. EPOLL_CTL_DEL(nullptr).
    const int fd = conn->fd();
    if (fd >= 0) {
        (void)poller_.remove(fd);
    }

    // 4. Close socket file descriptor.
    conn->markClosedAndCloseFd();
}

void EventLoop::handleAccept() {
    for (std::size_t attempts = 0; attempts < config_.perRoundAcceptBudget; ++attempts) {
        int err = 0;
        UniqueFd clientFd = socket_ops::acceptNonBlocking(listenFd_.get(), err);
        if (!clientFd) {
            break;
        }

        if (draining_ || connections_.size() >= config_.maxConnections) {
            continue;
        }

        const ConnId connId = nextConnId_++;
        constexpr std::uint32_t kInitialEvents = kEventRead | kEventRdHup;
        if (!poller_.add(clientFd.get(), connId, kInitialEvents)) {
            continue;
        }

        auto transport = std::make_unique<PlainTransport>();
        auto conn = std::make_shared<Connection>(
            *this,
            connId,
            std::move(clientFd),
            std::move(transport),
            kInitialEvents,
            config_,
            requestHandler_);
        connections_.emplace(connId, conn);
        activeConnections_.fetch_add(1, std::memory_order_release);
        conn->refreshIdleTimer();
    }
}

void EventLoop::handleWakeup() {
    // Always drain eventfd counter FIRST, then swap queue under mutex,
    // and execute tasks outside the lock (zero lost-wakeup protocol).
    socket_ops::drainEventFd(wakeupFd_.get());

    std::vector<Task> tasks;
    {
        std::lock_guard<std::mutex> lock(pendingMutex_);
        tasks.swap(pendingTasks_);
    }

    for (Task& task : tasks) {
        task();
    }
}

void EventLoop::beginDrain() {
    if (draining_) {
        return;
    }
    draining_ = true;
    drainDeadline_ = Clock::now() + config_.drainTimeout;

    if (listenFd_) {
        (void)poller_.remove(listenFd_.get());
        listenFd_.reset();
    }

    checkDrainProgress(Clock::now());
}

void EventLoop::processExpiredTimers(Clock::time_point now) {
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
        closeConnection(id);
    }
}

void EventLoop::checkDrainProgress(Clock::time_point now) {
    if (now >= drainDeadline_) {
        closeAllRemainingConnections();
        exitLoop_ = true;
        return;
    }

    std::vector<ConnId> idleIds;
    for (const auto& entry : connections_) {
        if (entry.second->totalOutboundPending() == 0) {
            idleIds.push_back(entry.first);
        }
    }
    for (const ConnId id : idleIds) {
        closeConnection(id);
    }

    if (connections_.empty()) {
        exitLoop_ = true;
    }
}

int EventLoop::computePollTimeoutMs(Clock::time_point now) const noexcept {
    bool hasDeadline = false;
    Clock::time_point earliest{};

    if (!timers_.empty()) {
        earliest = timers_.begin()->first;
        hasDeadline = true;
    }
    if (draining_) {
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

    // Round up remaining nanoseconds to milliseconds to avoid busy polling.
    const auto remainingNs =
        std::chrono::duration_cast<std::chrono::nanoseconds>(earliest - now).count();
    const auto roundedMs = (remainingNs + 999'999) / 1'000'000;
    constexpr auto kMaxInt = static_cast<decltype(roundedMs)>(std::numeric_limits<int>::max());
    return static_cast<int>(roundedMs > kMaxInt ? kMaxInt : roundedMs);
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
    if (listenFd_) {
        (void)poller_.remove(listenFd_.get());
        listenFd_.reset();
    }

    std::lock_guard<std::mutex> lock(pendingMutex_);
    acceptingTasks_ = false;
    pendingTasks_.clear();
    if (wakeupFd_) {
        (void)poller_.remove(wakeupFd_.get());
        wakeupFd_.reset();
    }
}

} // namespace httpserver::detail
