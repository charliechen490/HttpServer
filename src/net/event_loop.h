#pragma once

#include "httpserver/net/types.h"
#include "net/connection.h"
#include "net/epoll_poller.h"
#include "net/unique_fd.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace httpserver::detail {

// Single-Loop Main Loop (ioThreads == 0). Owns listenFd, wakeupFd, the
// ConnId -> shared_ptr<Connection> table, and the single multimap timer set.
class EventLoop {
public:
    using Clock = std::chrono::steady_clock;
    using Task = std::function<void()>;

    EventLoop(ServerConfig config, RequestHandler requestHandler);
    ~EventLoop() = default;

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    // Initializes epoll, wakeup eventfd, and listening socket synchronously.
    [[nodiscard]] bool init(std::uint16_t& outBoundPort);

    // Runs the event loop until graceful stop completes.
    void run();

    // Thread-safe, idempotent, asynchronous graceful stop trigger.
    void requestStop() noexcept;

    bool isDraining() const noexcept { return draining_; }
    std::size_t activeConnections() const noexcept {
        return activeConnections_.load(std::memory_order_acquire);
    }

    // Loop-thread-only helpers invoked by Connection.
    bool modifyPoller(int fd, ConnId id, std::uint32_t events) noexcept;
    void updateConnectionTimer(Connection& conn, Clock::time_point deadline);
    void closeConnection(ConnId id);

private:
    void handleAccept();
    void handleWakeup();
    void beginDrain();
    void processExpiredTimers(Clock::time_point now);
    void checkDrainProgress(Clock::time_point now);
    int computePollTimeoutMs(Clock::time_point now) const noexcept;
    void closeAllRemainingConnections();
    void teardownControlFds();

    ServerConfig config_;
    RequestHandler requestHandler_;

    EpollPoller poller_;
    UniqueFd listenFd_;
    UniqueFd wakeupFd_;

    // Plain non-atomic monotonic counter owned strictly by the Main Loop.
    ConnId nextConnId_ = kFirstConnId;
    std::unordered_map<ConnId, std::shared_ptr<Connection>> connections_;
    Connection::TimerMap timers_;

    std::atomic<std::size_t> activeConnections_{0};

    // Guarded strictly by pendingMutex_ for wakeup submission and teardown.
    std::mutex pendingMutex_;
    std::vector<Task> pendingTasks_;
    bool acceptingTasks_ = false;

    bool draining_ = false;
    bool exitLoop_ = false;
    Clock::time_point drainDeadline_{};
};

} // namespace httpserver::detail
