#pragma once

#include "net/connection_host.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace httpserver::test_util {

// Deterministic, in-memory, virtual-clock ConnectionHost test adapter.
// Simulates a non-blocking bidirectional byte channel, poller interest mask,
// single active timer, deferred continuations, drain state, and WorkerTask
// submission without real sockets, epoll, or background threads.
class FakeConnectionHost final : public detail::ConnectionHost {
public:
    using Clock = detail::ConnectionHost::Clock;

    explicit FakeConnectionHost(
        std::uint32_t initialEvents,
        Clock::time_point initialNow = Clock::time_point(std::chrono::hours(1))) noexcept
        : interestEvents_(initialEvents), now_(initialNow) {}

    void bindCloseHandler(std::function<void()> handler) {
        closeHandler_ = std::move(handler);
    }

    // --- Inbound / outbound wire controls ---

    void pushInbound(std::string_view data) {
        inboundWire_.append(data.data(), data.size());
    }

    void pushInboundEof() noexcept {
        peerEof_ = true;
    }

    void setMaxBytesPerReadCall(std::size_t limit) noexcept {
        maxBytesPerReadCall_ = limit;
    }

    void setNextReadError(int err) noexcept {
        nextReadError_ = err;
    }

    void setMaxBytesPerWriteCall(std::size_t limit) noexcept {
        maxBytesPerWriteCall_ = limit;
    }

    void setBlockWrites(bool block) noexcept {
        blockWrites_ = block;
    }

    void setNextWriteError(int err) noexcept {
        nextWriteError_ = err;
    }

    void setSocketError(int err) noexcept {
        socketError_ = err;
    }

    void setFailNextInterestUpdate(bool fail) noexcept {
        failNextInterestUpdate_ = fail;
    }

    std::string_view outboundView() const noexcept {
        return outboundWire_;
    }

    std::string takeOutbound() {
        std::string out;
        out.swap(outboundWire_);
        return out;
    }

    std::size_t inboundRemaining() const noexcept {
        return inboundWire_.size();
    }

    // --- Virtual clock & drain controls ---

    void advance(Clock::duration delta) noexcept {
        now_ += delta;
    }

    void setNow(Clock::time_point tp) noexcept {
        now_ = tp;
    }

    void beginDrain(Clock::time_point deadline) noexcept {
        draining_ = true;
        drainDeadline_ = deadline;
    }

    // --- Worker submission controls ---

    void setWorkerSubmissionEnabled(bool enabled) noexcept {
        workerSubmissionEnabled_ = enabled;
    }

    std::vector<detail::WorkerTask>& submittedTasks() noexcept {
        return submittedTasks_;
    }

    const std::vector<detail::WorkerTask>& submittedTasks() const noexcept {
        return submittedTasks_;
    }

    std::size_t workerSubmitAttempts() const noexcept {
        return workerSubmitAttempts_;
    }

    // --- Observability ---

    std::uint32_t interestEvents() const noexcept { return interestEvents_; }
    std::size_t interestUpdateCalls() const noexcept { return interestUpdateCalls_; }

    const std::optional<Clock::time_point>& activeTimer() const noexcept {
        return activeTimer_;
    }
    std::size_t setTimerCalls() const noexcept { return setTimerCalls_; }
    std::size_t cancelTimerCalls() const noexcept { return cancelTimerCalls_; }

    // Mirrors EventLoop::processExpiredTimers: pops the active timer before
    // the caller dispatches Connection::onTimerExpired(now()).
    bool popDueTimer() noexcept {
        if (activeTimer_.has_value() && now_ >= *activeTimer_) {
            activeTimer_.reset();
            return true;
        }
        return false;
    }

    void clearActiveTimerForSpuriousExpiry() noexcept {
        activeTimer_.reset();
    }

    bool continuationPending() const noexcept { return continuationPending_; }
    std::size_t scheduleContinuationCalls() const noexcept {
        return scheduleContinuationCalls_;
    }

    bool consumeContinuation() noexcept {
        const bool wasPending = continuationPending_;
        continuationPending_ = false;
        return wasPending;
    }

    bool writeShutdown() const noexcept { return writeShutdown_; }
    std::size_t shutdownWriteCalls() const noexcept { return shutdownWriteCalls_; }
    bool closeRequested() const noexcept { return closeRequested_; }
    std::size_t closeRequestCalls() const noexcept { return closeRequestCalls_; }
    bool wireClosed() const noexcept { return wireClosed_; }
    std::size_t closeWireCalls() const noexcept { return closeWireCalls_; }
    std::size_t discardWireCalls() const noexcept { return discardWireCalls_; }
    std::size_t totalDiscardedBytes() const noexcept { return totalDiscardedBytes_; }

    // --- ConnectionHost interface ---

    detail::WireReadResult readWire(Buffer& dst, std::size_t maxBytes) override {
        detail::WireReadResult out;
        if (maxBytes == 0) {
            out.budgetZero = true;
            return out;
        }
        if (wireClosed_) {
            out.err = EBADF;
            return out;
        }
        if (nextReadError_ != 0) {
            out.err = std::exchange(nextReadError_, 0);
            return out;
        }
        if (!inboundWire_.empty()) {
            const std::size_t n =
                std::min({maxBytes, inboundWire_.size(), maxBytesPerReadCall_});
            dst.append(inboundWire_.data(), n);
            inboundWire_.erase(0, n);
            out.bytesRead = n;
            return out;
        }
        if (peerEof_) {
            out.eof = true;
            return out;
        }
        out.wouldBlock = true;
        return out;
    }

    detail::WireWriteResult writeWire(std::string_view data) override {
        detail::WireWriteResult out;
        if (data.empty()) {
            return out;
        }
        if (wireClosed_) {
            out.err = EBADF;
            return out;
        }
        if (writeShutdown_) {
            out.err = EPIPE;
            return out;
        }
        if (nextWriteError_ != 0) {
            out.err = std::exchange(nextWriteError_, 0);
            return out;
        }
        if (blockWrites_ || maxBytesPerWriteCall_ == 0) {
            out.wouldBlock = true;
            return out;
        }
        const std::size_t n = std::min(data.size(), maxBytesPerWriteCall_);
        outboundWire_.append(data.data(), n);
        out.bytesWritten = n;
        return out;
    }

    detail::WireDiscardResult discardWire(std::size_t maxBytes) noexcept override {
        detail::WireDiscardResult out;
        ++discardWireCalls_;
        if (maxBytes == 0) {
            return out;
        }
        if (wireClosed_) {
            out.err = EBADF;
            return out;
        }
        if (nextReadError_ != 0) {
            out.err = std::exchange(nextReadError_, 0);
            return out;
        }
        if (!inboundWire_.empty()) {
            const std::size_t n =
                std::min({maxBytes, inboundWire_.size(), maxBytesPerReadCall_});
            inboundWire_.erase(0, n);
            totalDiscardedBytes_ += n;
            out.bytesDiscarded = n;
            return out;
        }
        if (peerEof_) {
            out.eof = true;
            return out;
        }
        out.wouldBlock = true;
        return out;
    }

    void shutdownWrite() noexcept override {
        writeShutdown_ = true;
        ++shutdownWriteCalls_;
    }

    int getWireError() noexcept override {
        if (wireClosed_) {
            return EBADF;
        }
        return socketError_;
    }

    void closeWire() noexcept override {
        wireClosed_ = true;
        ++closeWireCalls_;
    }

    bool updateInterest(std::uint32_t events) noexcept override {
        ++interestUpdateCalls_;
        if (wireClosed_) {
            return false;
        }
        if (failNextInterestUpdate_) {
            failNextInterestUpdate_ = false;
            return false;
        }
        interestEvents_ = events;
        return true;
    }

    void setTimer(Clock::time_point deadline) override {
        if (closeRequested_) {
            return;
        }
        activeTimer_ = deadline;
        ++setTimerCalls_;
    }

    void cancelTimer() noexcept override {
        if (closeRequested_) {
            return;
        }
        activeTimer_.reset();
        ++cancelTimerCalls_;
    }

    void scheduleContinuation() override {
        continuationPending_ = true;
        ++scheduleContinuationCalls_;
    }

    void requestClose() noexcept override {
        if (closeRequested_) {
            return;
        }
        closeRequested_ = true;
        ++closeRequestCalls_;
        activeTimer_.reset();
        if (closeHandler_) {
            try {
                closeHandler_();
            } catch (...) {
                // Keep test close barrier noexcept.
            }
        }
    }

    bool isDraining() const noexcept override {
        return draining_;
    }

    Clock::time_point drainDeadline() const noexcept override {
        return drainDeadline_;
    }

    Clock::time_point now() const noexcept override {
        return now_;
    }

    bool submitWorkerTask(detail::WorkerTask&& task) noexcept override {
        ++workerSubmitAttempts_;
        if (!workerSubmissionEnabled_ || draining_) {
            return false;
        }
        try {
            submittedTasks_.push_back(std::move(task));
            return true;
        } catch (...) {
            return false;
        }
    }

private:
    std::string inboundWire_;
    std::string outboundWire_;
    bool peerEof_ = false;
    std::size_t maxBytesPerReadCall_ = std::numeric_limits<std::size_t>::max();
    std::size_t maxBytesPerWriteCall_ = std::numeric_limits<std::size_t>::max();
    bool blockWrites_ = false;
    int nextReadError_ = 0;
    int nextWriteError_ = 0;
    int socketError_ = 0;
    bool failNextInterestUpdate_ = false;

    std::uint32_t interestEvents_ = 0;
    std::size_t interestUpdateCalls_ = 0;

    Clock::time_point now_{};
    std::optional<Clock::time_point> activeTimer_;
    std::size_t setTimerCalls_ = 0;
    std::size_t cancelTimerCalls_ = 0;

    bool continuationPending_ = false;
    std::size_t scheduleContinuationCalls_ = 0;

    bool writeShutdown_ = false;
    std::size_t shutdownWriteCalls_ = 0;
    bool closeRequested_ = false;
    std::size_t closeRequestCalls_ = 0;
    bool wireClosed_ = false;
    std::size_t closeWireCalls_ = 0;
    std::size_t discardWireCalls_ = 0;
    std::size_t totalDiscardedBytes_ = 0;

    bool draining_ = false;
    Clock::time_point drainDeadline_{};

    bool workerSubmissionEnabled_ = false;
    std::size_t workerSubmitAttempts_ = 0;
    std::vector<detail::WorkerTask> submittedTasks_;

    std::function<void()> closeHandler_;
};

} // namespace httpserver::test_util
