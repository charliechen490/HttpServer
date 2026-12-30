#pragma once

#include "httpserver/net/types.h"
#include "metrics/loop_metrics.h"
#include "net/unique_fd.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

namespace httpserver::detail {

// Shared atomic state across Main Loop, Sub Loops, and external lifecycle threads.
struct SharedServerState {
    using Clock = std::chrono::steady_clock;

    explicit SharedServerState(std::size_t totalLoops)
        : loopCount(totalLoops),
          loopMetrics(std::make_unique<LoopMetrics[]>(totalLoops)) {}

    const std::size_t loopCount = 0;
    // Fixed-length cache-line-aligned per-Loop slots allocated once before Server::start().
    std::unique_ptr<LoopMetrics[]> loopMetrics;

    AlignedAtomic<std::size_t> activeConnections;
    AlignedAtomic<std::size_t> outstandingWorkerTasks;
    AlignedAtomic<std::size_t> activeSessions;
    AlignedAtomic<std::uint64_t> totalDroppedLogs;

    std::atomic<bool> draining{false};
    std::atomic<std::int64_t> drainDeadlineNs{0};
    std::atomic<std::int64_t> startedAtNs{0};

    void publishDrain(Clock::time_point deadline) noexcept {
        const auto ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(deadline.time_since_epoch())
                .count();
        drainDeadlineNs.store(ns, std::memory_order_relaxed);
        draining.store(true, std::memory_order_release);
    }

    bool isDraining() const noexcept {
        return draining.load(std::memory_order_acquire);
    }

    Clock::time_point drainDeadline() const noexcept {
        const auto ns = drainDeadlineNs.load(std::memory_order_relaxed);
        return Clock::time_point(std::chrono::nanoseconds(ns));
    }

    void markStarted(Clock::time_point now) noexcept {
        const auto ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        startedAtNs.store(ns, std::memory_order_release);
    }

    std::uint64_t uptimeMs(Clock::time_point now) const noexcept {
        const std::int64_t startNs = startedAtNs.load(std::memory_order_acquire);
        if (startNs <= 0) {
            return 0;
        }
        const auto nowNs =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        if (nowNs <= startNs) {
            return 0;
        }
        return static_cast<std::uint64_t>((nowNs - startNs) / 1'000'000);
    }

    void resetForStart() noexcept {
        activeConnections.value.store(0, std::memory_order_relaxed);
        outstandingWorkerTasks.value.store(0, std::memory_order_relaxed);
        activeSessions.value.store(0, std::memory_order_relaxed);
        totalDroppedLogs.value.store(0, std::memory_order_relaxed);
        draining.store(false, std::memory_order_relaxed);
        drainDeadlineNs.store(0, std::memory_order_relaxed);
        startedAtNs.store(0, std::memory_order_relaxed);
        for (std::size_t i = 0; i < loopCount; ++i) {
            loopMetrics[i].reset();
        }
    }
};

// Move-only RAII wrapper for an accepted connection fd in transit from Main Loop
// to a Sub Loop. Guarantees both fd closure and activeConnections_ quota release
// if dropped before adoption (e.g. during drain or teardown).
class PendingConnection {
public:
    PendingConnection() noexcept = default;

    PendingConnection(ConnId id, UniqueFd fd, std::shared_ptr<SharedServerState> state) noexcept
        : id_(id),
          fd_(std::move(fd)),
          state_(std::move(state)) {}

    ~PendingConnection() { releaseSlot(); }

    PendingConnection(const PendingConnection&) = delete;
    PendingConnection& operator=(const PendingConnection&) = delete;

    PendingConnection(PendingConnection&& other) noexcept
        : id_(std::exchange(other.id_, kInvalidConnId)),
          fd_(std::move(other.fd_)),
          state_(std::move(other.state_)) {}

    PendingConnection& operator=(PendingConnection&& other) noexcept {
        if (this != &other) {
            releaseSlot();
            id_ = std::exchange(other.id_, kInvalidConnId);
            fd_ = std::move(other.fd_);
            state_ = std::move(other.state_);
        }
        return *this;
    }

    ConnId id() const noexcept { return id_; }
    UniqueFd takeFd() noexcept { return std::move(fd_); }
    void releaseSlotOwnership() noexcept { state_.reset(); }

private:
    void releaseSlot() noexcept {
        if (state_) {
            state_->activeConnections.value.fetch_sub(1, std::memory_order_acq_rel);
            state_.reset();
        }
    }
    ConnId id_ = kInvalidConnId;
    UniqueFd fd_;
    std::shared_ptr<SharedServerState> state_;
};

} // namespace httpserver::detail
