#pragma once

#include "httpserver/http/http_parser.h"
#include "httpserver/net/buffer.h"
#include "httpserver/net/types.h"
#include "httpserver/transport/transport.h"
#include "net/unique_fd.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string_view>

namespace httpserver::detail {

class EventLoop;

// Exclusively owned by a single EventLoop. std::shared_ptr<Connection> lives
// strictly inside EventLoop::connections_ and the active callback stack frame.
class Connection {
public:
    using Clock = std::chrono::steady_clock;
    using TimerMap = std::multimap<Clock::time_point, ConnId>;
    using TimerIter = TimerMap::iterator;

    Connection(EventLoop& loop,
               ConnId id,
               UniqueFd fd,
               std::unique_ptr<Transport> transport,
               std::uint32_t initialEvents,
               const ServerConfig& config,
               const RequestHandler& requestHandler);

    ~Connection() = default;

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    ConnId id() const noexcept { return id_; }
    int fd() const noexcept { return fd_.get(); }
    bool isClosed() const noexcept { return closed_; }
    std::uint32_t epollEvents() const noexcept { return epollEvents_; }

    std::size_t totalOutboundPending() const noexcept {
        return wireOutputBuffer_.readableBytes() + transport_->pendingOutboundBytes();
    }

    void handleEvent(std::uint32_t events);
    void send(std::string_view data);
    void closeNow();
    void refreshIdleTimer();

    // Timer bookkeeping managed exclusively by the owning EventLoop.
    bool hasTimer() const noexcept { return hasTimer_; }
    TimerIter timerIter() const noexcept { return timerIter_; }
    void setTimer(TimerIter iter) noexcept {
        timerIter_ = iter;
        hasTimer_ = true;
    }
    void clearTimer() noexcept { hasTimer_ = false; }

    // Final step of the 4-step synchronous close sequence.
    void markClosedAndCloseFd() noexcept {
        closed_ = true;
        fd_.reset();
    }

private:
    void handleRead();
    void handleWrite();
    void flushWireOutput(std::size_t budget);
    void onPeerHalfClose();
    void sendErrorAndClose(HttpStatus status);
    void gracefulCloseAfterDrain();

    void enableWriting();
    void disableWriting();
    void updateEpollEvents(std::uint32_t newEvents);

    EventLoop& loop_;
    ConnId id_;
    UniqueFd fd_;
    std::unique_ptr<Transport> transport_;
    std::uint32_t epollEvents_ = 0;

    Buffer wireInputBuffer_;
    Buffer appInputBuffer_;
    Buffer wireOutputBuffer_;
    HttpParser parser_;
    const RequestHandler& requestHandler_;

    std::size_t perRoundReadBudget_ = 65536;
    std::size_t perRoundWriteBudget_ = 65536;
    std::size_t maxWriteBufferBytes_ = 4 * 1024 * 1024;
    std::chrono::milliseconds idleTimeout_{60000};

    TimerIter timerIter_{};
    bool hasTimer_ = false;
    bool closed_ = false;
    bool peerHalfClosed_ = false;
    bool closeAfterWrite_ = false;
};

} // namespace httpserver::detail
