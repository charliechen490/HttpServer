#pragma once

#include "httpserver/http/http_types.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace httpserver::detail {

// Single-writer monotonic counter updated strictly on its owning EventLoop thread
// via store(load(relaxed) + delta, relaxed), avoiding LOCK XADD bus contention
// while remaining completely race-free under C++17 atomics and TSan.
class SingleWriterCounter {
public:
    void inc() noexcept { add(1); }

    void add(std::uint64_t delta) noexcept {
        const std::uint64_t current = value_.load(std::memory_order_relaxed);
        value_.store(current + delta, std::memory_order_relaxed);
    }

    std::uint64_t load() const noexcept {
        return value_.load(std::memory_order_relaxed);
    }

    void reset() noexcept {
        value_.store(0, std::memory_order_relaxed);
    }

private:
    std::atomic<std::uint64_t> value_{0};
};

// Cache-line-isolated per-Loop metrics slot allocated once before Server::start()
// with fixed length (ioThreads + 1) and never resized during execution.
struct alignas(64) LoopMetrics {
    SingleWriterCounter totalRequests;
    SingleWriterCounter totalBytesIn;
    SingleWriterCounter totalBytesOut;
    SingleWriterCounter status2xx;
    SingleWriterCounter status3xx;
    SingleWriterCounter status4xx;
    SingleWriterCounter status5xx;
    SingleWriterCounter handshakeTimeouts;
    SingleWriterCounter headerTimeouts;
    SingleWriterCounter bodyTimeouts;
    SingleWriterCounter idleTimeouts;
    SingleWriterCounter writeStallTimeouts;
    SingleWriterCounter workerTimeouts;
    SingleWriterCounter rejected503;
    SingleWriterCounter rejectedMaxConnections;
    SingleWriterCounter emfileBackoffs;

    void recordResponse(HttpStatus status) noexcept {
        const auto code = static_cast<std::uint16_t>(status);
        if (code >= 100 && code < 200) {
            return;
        }
        totalRequests.inc();
        if (code >= 200 && code < 300) {
            status2xx.inc();
        } else if (code >= 300 && code < 400) {
            status3xx.inc();
        } else if (code >= 400 && code < 500) {
            status4xx.inc();
        } else if (code >= 500 && code < 600) {
            status5xx.inc();
            if (status == HttpStatus::kServiceUnavailable) {
                rejected503.inc();
            }
        }
    }

    void reset() noexcept {
        totalRequests.reset();
        totalBytesIn.reset();
        totalBytesOut.reset();
        status2xx.reset();
        status3xx.reset();
        status4xx.reset();
        status5xx.reset();
        handshakeTimeouts.reset();
        headerTimeouts.reset();
        bodyTimeouts.reset();
        idleTimeouts.reset();
        writeStallTimeouts.reset();
        workerTimeouts.reset();
        rejected503.reset();
        rejectedMaxConnections.reset();
        emfileBackoffs.reset();
    }
};

static_assert(alignof(LoopMetrics) >= 64, "LoopMetrics must be cache-line aligned");
static_assert(sizeof(LoopMetrics) % 64 == 0, "LoopMetrics size must be a multiple of 64 bytes");

// Independent cache-line-aligned atomic slot to eliminate false sharing between
// global real-time gauges and hot per-loop counters.
template <typename T>
struct alignas(64) AlignedAtomic {
    std::atomic<T> value{0};
};

static_assert(alignof(AlignedAtomic<std::size_t>) >= 64,
              "AlignedAtomic must be cache-line aligned");
static_assert(sizeof(AlignedAtomic<std::size_t>) % 64 == 0,
              "AlignedAtomic size must be a multiple of 64 bytes");
static_assert(alignof(AlignedAtomic<std::uint64_t>) >= 64,
              "AlignedAtomic must be cache-line aligned");
static_assert(sizeof(AlignedAtomic<std::uint64_t>) % 64 == 0,
              "AlignedAtomic size must be a multiple of 64 bytes");

} // namespace httpserver::detail
