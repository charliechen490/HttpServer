#pragma once

#include "httpserver/net/buffer.h"
#include "net/worker_pool.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace httpserver::detail {

struct WireReadResult {
    std::size_t bytesRead = 0;
    bool eof = false;
    bool wouldBlock = false;
    int err = 0;
};

struct WireWriteResult {
    std::size_t bytesWritten = 0;
    bool wouldBlock = false;
    int err = 0;
};

struct WireDiscardResult {
    std::size_t bytesDiscarded = 0;
    bool eof = false;
    bool wouldBlock = false;
    int err = 0;
};

// Internal thin-virtual seam below Connection. Each Connection exclusively owns
// one ConnectionHost instance implicitly bound to its owning loop and ConnId.
class ConnectionHost {
public:
    using Clock = std::chrono::steady_clock;

    virtual ~ConnectionHost() = default;

    // Wire byte-stream operations.
    virtual WireReadResult readWire(Buffer& dst, std::size_t maxBytes) = 0;
    virtual WireWriteResult writeWire(std::string_view data) = 0;
    virtual WireDiscardResult discardWire(std::size_t maxBytes) noexcept = 0;
    virtual void shutdownWrite() noexcept = 0;
    virtual int getWireError() noexcept = 0;
    virtual void closeWire() noexcept = 0;

    // EventLoop control plane.
    // Timer cache contract: Connection caches the active deadline to skip redundant
    // setTimer/cancelTimer calls. The host MUST pop the active timer entry before
    // dispatching Connection::onTimerExpired() and cancel it on requestClose().
    virtual bool updateInterest(std::uint32_t events) noexcept = 0;
    virtual void setTimer(Clock::time_point deadline) = 0;
    virtual void cancelTimer() noexcept = 0;
    virtual void scheduleContinuation() = 0;
    virtual void requestClose() noexcept = 0;

    // Runtime drain state and monotonic clock.
    virtual bool isDraining() const noexcept = 0;
    virtual Clock::time_point drainDeadline() const noexcept = 0;
    virtual Clock::time_point now() const noexcept = 0;

    // Async offload submission (production adapter fills task.originLoop).
    virtual bool submitWorkerTask(WorkerTask&& task) noexcept = 0;

    // Per-loop reusable response serialization scratch buffer.
    // Single-threaded and non-reentrant within the owning EventLoop; callers
    // must retrieveAll() via RAII guard before returning.
    virtual Buffer& responseScratchBuffer() noexcept = 0;
};

} // namespace httpserver::detail
