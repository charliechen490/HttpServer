#pragma once

#include "httpserver/middleware/middleware.h"
#include "httpserver/net/types.h"
#include "httpserver/router/router.h"
#include "httpserver/transport/tls_context.h"
#include "net/connection.h"
#include "net/epoll_poller.h"
#include "net/shared_server_state.h"
#include "net/unique_fd.h"
#include "net/worker_pool.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace httpserver::detail {

enum class LoopRole : std::uint8_t {
    kMain,
    kSub,
};

// One-Loop-Per-Thread epoll EventLoop.
// - In multi-loop mode (ioThreads > 0), Main Loop owns listenFd and dispatches
//   accepted connections via round-robin to Sub Loops using move-only PendingConnection.
// - In single-loop mode (ioThreads == 0), Main Loop owns both listenFd and Connections.
class EventLoop {
public:
    using Clock = std::chrono::steady_clock;
    using Task = std::function<void()>;

    EventLoop(LoopRole role,
              ServerConfig config,
              const Router& router,
              const MiddlewareChain& middlewareChain,
              std::shared_ptr<SharedServerState> sharedState,
              LoopMetrics& loopMetrics,
              std::shared_ptr<const TlsContext> tlsContext = nullptr,
              WorkerPool* workerPool = nullptr,
              std::vector<EventLoop*> subLoops = {});
    ~EventLoop() = default;

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    // Initializes epoll, wakeup eventfd, and (for Main Loop) listening socket synchronously.
    [[nodiscard]] bool init(std::uint16_t& outBoundPort, std::string* errorOut = nullptr);

    // Runs the event loop until graceful stop completes.
    void run();

    // Thread-safe, idempotent, asynchronous graceful stop trigger (Main Loop).
    void requestStop() noexcept;

    // Thread-safe final exit barrier invoked by the external lifecycle thread
    // strictly after WorkerPool::join() completes.
    void requestFinalExit() noexcept;

    // Thread-safe cross-thread task, result, and connection handoff.
    // Coalesces eventfd wakeups on empty -> non-empty queue transitions (notifying after unlock).
    void postTask(Task task) noexcept;
    void postWorkerResult(WorkerResult&& result) noexcept;
    void postIncomingConnection(PendingConnection&& pending) noexcept;

    bool isDraining() const noexcept { return draining_ || sharedState_->isDraining(); }
    Clock::time_point drainDeadline() const noexcept {
        return draining_ ? drainDeadline_ : sharedState_->drainDeadline();
    }

    // Internal inspection accessor for deterministic wakeup-coalescing unit tests.
    int wakeupFdForTest() const noexcept { return wakeupFd_.get(); }

private:
    using TimerMap = std::multimap<Clock::time_point, ConnId>;
    using TimerIter = TimerMap::iterator;

    struct ConnectionSlot {
        std::shared_ptr<Connection> connection;
        int fd = -1;
        std::optional<TimerIter> timerIter;
    };

    class EventLoopConnectionHost;

    // Loop-thread-only helpers invoked exclusively via EventLoopConnectionHost.
    bool isPendingQueueEmptyLocked() const noexcept {
        return pendingTasks_.empty() && pendingWorkerResults_.empty() &&
               pendingConnections_.empty();
    }
    template <typename Queue, typename Item>
    void enqueueAndWake(Queue& queue, Item&& item) noexcept;
    void eraseSlotTimer(ConnectionSlot& slot) noexcept;
    void updateConnectionTimer(ConnId id, Clock::time_point deadline);
    void cancelConnectionTimer(ConnId id) noexcept;
    void closeConnection(ConnId id) noexcept;

    void handleAccept();
    void handleWakeup();
    void adoptConnection(PendingConnection pending);
    void beginDrain();
    void onDrainRequested();
    void drainLocalConnections();
    void removeAndCloseListenFd() noexcept;
    void processExpiredTimers(Clock::time_point now);
    void checkDrainProgress(Clock::time_point now);
    int computePollTimeoutMs(Clock::time_point now) const noexcept;
    void closeAllRemainingConnections();
    void teardownControlFds();

    LoopRole role_;
    ServerConfig config_;
    const Router& router_;
    const MiddlewareChain& middlewareChain_;
    std::shared_ptr<SharedServerState> sharedState_;
    LoopMetrics& loopMetrics_;
    std::shared_ptr<const TlsContext> tlsContext_;
    WorkerPool* workerPool_ = nullptr;
    std::vector<EventLoop*> subLoops_;

    EpollPoller poller_;
    UniqueFd listenFd_;
    UniqueFd wakeupFd_;

    // Plain non-atomic counters owned strictly by the Main Loop thread.
    ConnId nextConnId_ = kFirstConnId;
    std::size_t nextSubLoopIndex_ = 0;

    // Declared before connections_ so it outlives all Connection instances.
    Buffer responseScratchBuffer_;

    std::unordered_map<ConnId, ConnectionSlot> connections_;
    TimerMap timers_;
    std::vector<ConnId> deferredContinuations_;

    // Guarded strictly by pendingMutex_ for wakeup submission and teardown.
    std::mutex pendingMutex_;
    std::vector<Task> pendingTasks_;
    std::vector<WorkerResult> pendingWorkerResults_;
    std::vector<PendingConnection> pendingConnections_;
    bool acceptingTasks_ = false;

    bool listenPaused_ = false;
    bool hasAcceptBackoffTimer_ = false;
    Clock::time_point acceptBackoffDeadline_{};

    bool hasSessionSweepTimer_ = false;
    Clock::time_point sessionSweepDeadline_{};
    std::chrono::milliseconds sessionSweepInterval_{0};
    std::size_t sessionSweepBatch_ = 1;

    bool draining_ = false;
    bool connectionsDrained_ = false;
    bool workersJoined_ = true;
    bool exitLoop_ = false;
    Clock::time_point drainDeadline_{};
};

} // namespace httpserver::detail
