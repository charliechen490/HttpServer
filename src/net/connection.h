#pragma once

#include "httpserver/http/http_parser.h"
#include "httpserver/middleware/middleware.h"
#include "httpserver/net/buffer.h"
#include "httpserver/net/types.h"
#include "httpserver/router/router.h"
#include "httpserver/transport/transport.h"
#include "net/unique_fd.h"
#include "net/worker_pool.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <string_view>

namespace httpserver::detail {

class EventLoop;
struct LoopMetrics;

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
               const Router& router,
               const MiddlewareChain& middlewareChain,
               LoopMetrics& loopMetrics,
               WorkerPool* workerPool = nullptr);

    ~Connection() = default;

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    ConnId id() const noexcept { return id_; }
    int fd() const noexcept { return fd_.get(); }
    bool isClosed() const noexcept { return closed_; }
    std::uint32_t epollEvents() const noexcept { return epollEvents_; }

    std::size_t totalOutboundPending() const noexcept {
        const std::size_t wire = wireOutputBuffer_.readableBytes();
        const std::size_t pending = transport_->pendingOutboundBytes();
        return wire > std::numeric_limits<std::size_t>::max() - pending
                   ? std::numeric_limits<std::size_t>::max()
                   : wire + pending;
    }

    std::size_t totalInboundPending() const noexcept {
        return appInputBuffer_.readableBytes() + wireInputBuffer_.readableBytes() +
               transport_->pendingInboundBytes();
    }

    void start();
    void handleEvent(std::uint32_t events);
    void handleContinuation();
    void onWorkerResult(WorkerResult&& result);
    bool send(std::string_view data);
    void closeNow();
    void onTimerExpired(Clock::time_point now);
    void onServerDrain(Clock::time_point drainDeadline);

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
        cancelAndClearInFlightWorker();
        fd_.reset();
    }

private:
    struct OffloadSerializationContext {
        HttpMethod requestMethod = HttpMethod::kGet;
        HttpVersion requestVersion = HttpVersion::kHttp11;
        bool requestKeepAlive = false;
        bool admittedWithPeerClosed = false;
    };

    struct InFlightWorkerRequest {
        std::uint64_t requestSeq = 0;
        OffloadSerializationContext serializeCtx{};
        std::shared_ptr<std::atomic<bool>> cancelToken;
        std::optional<Clock::time_point> workerDeadline;
    };

    enum class State : std::uint8_t {
        kOpen,
        kDrainingOutput,
        kClosing,
    };

    void handleRead();
    void handleClosingDiscard();
    void handleWrite();
    TransportStatus pumpWireInput(bool& abortedOrClosed);
    void driveOutbound(bool allowFastPath, bool waitForWireRead = false);
    std::size_t flushWireOutput(std::size_t budget);
    void processAppInput(bool peerClosed);
    bool finalizeAndSendResponse(HttpResponse& response,
                                 HttpMethod requestMethod,
                                 bool requestKeepAlive,
                                 bool peerClosed);
    void advanceLocalInbound();
    void onPeerClose(bool isTcpEof);
    void sendErrorAndClose(HttpStatus status, HttpMethod requestMethod = HttpMethod::kGet);
    void beginGracefulClose();
    void enterClosingAfterOutputDrained();
    void anchorCloseDeadline(Clock::time_point now) noexcept;
    void scheduleContinuation();
    void scheduleInboundContinuation();
    bool hasLocalInboundToAdvance() const noexcept;
    void cancelAndClearInFlightWorker() noexcept;
    void expireInFlightWorker();

    bool needsMoreInputToProgress() const noexcept;
    void clearRequestDeadlines() noexcept;
    void updateReadBackpressure();
    void updateProtocolTimers(Clock::time_point now);
    void syncTimer();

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
    const Router& router_;
    const MiddlewareChain& middlewareChain_;
    LoopMetrics& loopMetrics_;
    WorkerPool* workerPool_ = nullptr;

    std::size_t perRoundReadBudget_ = 65536;
    std::size_t perRoundWriteBudget_ = 65536;
    std::size_t roundWriteBudgetRemaining_ = 65536;
    std::size_t readHighWaterMark_ = 256 * 1024;
    std::size_t readLowWaterMark_ = 128 * 1024;
    std::size_t maxAppInputBytes_ = 1024 * 1024;
    std::size_t maxWriteBufferBytes_ = 4 * 1024 * 1024;

    std::chrono::milliseconds handshakeTimeout_{10000};
    std::chrono::milliseconds headerTimeout_{10000};
    std::chrono::milliseconds bodyTimeout_{30000};
    std::chrono::milliseconds idleTimeout_{60000};
    std::chrono::milliseconds shutdownTimeout_{5000};
    std::chrono::milliseconds writeStallTimeout_{15000};
    std::chrono::milliseconds workerTimeout_{30000};

    std::optional<Clock::time_point> handshakeDeadline_;
    std::optional<Clock::time_point> headerDeadline_;
    std::optional<Clock::time_point> bodyDeadline_;
    std::optional<Clock::time_point> idleDeadline_;
    std::optional<Clock::time_point> writeStallDeadline_;
    std::optional<Clock::time_point> closeDeadline_;

    std::uint64_t nextWorkerRequestSeq_ = 0;
    std::optional<InFlightWorkerRequest> inFlightWorker_;

    TimerIter timerIter_{};
    bool hasTimer_ = false;
    State state_ = State::kOpen;
    bool closed_ = false;
    bool peerHalfClosed_ = false;
    bool peerTcpEof_ = false;
    bool readPaused_ = false;
    bool requestInProgress_ = false;
    bool continuationScheduled_ = false;
    bool inboundContinuationPending_ = false;
    ParseStatus lastParseStatus_ = ParseStatus::kNeedMoreData;
};

} // namespace httpserver::detail
