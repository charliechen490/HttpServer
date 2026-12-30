#include "net/connection.h"

#include "httpserver/http/http_response.h"
#include "net/epoll_poller.h"
#include "net/event_loop.h"
#include "net/socket_ops.h"

#include <algorithm>
#include <cerrno>

namespace httpserver::detail {
namespace {

void tightenDeadline(std::optional<Connection::Clock::time_point>& target,
                     Connection::Clock::time_point candidate) noexcept {
    if (!target || candidate < *target) {
        target = candidate;
    }
}

} // namespace

Connection::Connection(EventLoop& loop,
                       ConnId id,
                       UniqueFd fd,
                       std::unique_ptr<Transport> transport,
                       std::uint32_t initialEvents,
                       const ServerConfig& config,
                       const RequestHandler& requestHandler)
    : loop_(loop),
      id_(id),
      fd_(std::move(fd)),
      transport_(std::move(transport)),
      epollEvents_(initialEvents),
      parser_(config.parserLimits),
      requestHandler_(requestHandler),
      perRoundReadBudget_(config.perRoundReadBudget),
      perRoundWriteBudget_(config.perRoundWriteBudget),
      roundWriteBudgetRemaining_(config.perRoundWriteBudget),
      readHighWaterMark_(config.readHighWaterMark),
      readLowWaterMark_(config.readLowWaterMark),
      maxAppInputBytes_(config.maxAppInputBytes),
      maxWriteBufferBytes_(config.maxWriteBufferBytes),
      handshakeTimeout_(config.handshakeTimeout),
      headerTimeout_(config.headerTimeout),
      bodyTimeout_(config.bodyTimeout),
      idleTimeout_(config.idleTimeout),
      shutdownTimeout_(config.shutdownTimeout),
      writeStallTimeout_(config.writeStallTimeout) {}

void Connection::start() {
    if (closed_) {
        return;
    }
    const Clock::time_point now = Clock::now();
    if (!transport_->isHandshakeComplete()) {
        if (handshakeTimeout_.count() > 0) {
            handshakeDeadline_ = now + handshakeTimeout_;
        }
    } else if (idleTimeout_.count() > 0) {
        idleDeadline_ = now + idleTimeout_;
    }
    syncTimer();
}

void Connection::handleEvent(std::uint32_t events) {
    if (closed_) {
        return;
    }

    roundWriteBudgetRemaining_ = perRoundWriteBudget_;

    if ((events & kEventErr) != 0) {
        closeNow();
        return;
    }

    if ((events & kEventHup) != 0 && (events & kEventRead) == 0) {
        closeNow();
        return;
    }

    if (state_ == State::kClosing) {
        if ((events & (kEventRead | kEventRdHup | kEventHup)) != 0) {
            handleClosingDiscard();
        }
        return;
    }

    if (state_ == State::kOpen && !peerHalfClosed_ && !readPaused_ &&
        (events & (kEventRead | kEventRdHup)) != 0) {
        handleRead();
        if (closed_) {
            return;
        }
    }

    if ((events & kEventHup) != 0) {
        if (socket_ops::getSocketError(fd_.get()) != 0 || state_ != State::kClosing) {
            closeNow();
            return;
        }
    }

    if ((events & kEventWrite) != 0 && !closed_) {
        handleWrite();
    }
}

void Connection::handleRead() {
    std::size_t remainingBudget = perRoundReadBudget_;
    while (!closed_ && state_ == State::kOpen && remainingBudget > 0) {
        const ReadFdResult res = wireInputBuffer_.readFd(fd_.get(), remainingBudget);
        if (res.budgetZero) {
            break;
        }
        if (res.err != 0) {
            if (res.err == EAGAIN || res.err == EWOULDBLOCK) {
                break;
            }
            closeNow();
            return;
        }
        if (res.eof) {
            transport_->onWireEof(appInputBuffer_);
            onPeerHalfClose();
            return;
        }

        remainingBudget -= res.bytesRead;
        idleDeadline_.reset();

        if (transport_->onWireInput(wireInputBuffer_, appInputBuffer_) == TransportStatus::kError) {
            closeNow();
            return;
        }

        // Independent application-layer hard cap (abnormal close, no HTTP response).
        if (appInputBuffer_.readableBytes() > maxAppInputBytes_) {
            closeNow();
            return;
        }

        while (!closed_ && state_ == State::kOpen && !parsingPaused_) {
            if (loop_.isDraining()) {
                if (parser_.hasParsedRequestLine()) {
                    sendErrorAndClose(HttpStatus::kServiceUnavailable);
                    return;
                }
                break;
            }

            const ParseOutcome outcome = parser_.parse(appInputBuffer_);
            lastParseStatus_ = outcome.status;
            if (outcome.status == ParseStatus::kNeedMoreData) {
                if (appInputBuffer_.readableBytes() >= maxAppInputBytes_) {
                    closeNow();
                    return;
                }
                break;
            }
            if (outcome.status == ParseStatus::kError) {
                sendErrorAndClose(outcome.errorStatus);
                return;
            }

            headerDeadline_.reset();
            bodyDeadline_.reset();

            HttpRequest req = parser_.takeRequest();
            const HttpMethod reqMethod = req.method();
            const bool reqKeepAlive = req.keepAlive();
            parser_.reset();
            lastParseStatus_ = ParseStatus::kNeedMoreData;

            HttpResponse resp;
            if (requestHandler_) {
                requestHandler_(req, resp);
            } else {
                resp.setStatus(HttpStatus::kNotFound);
                resp.setBody("Not Found");
            }

            if (loop_.isDraining()) {
                resp.setCloseConnection(true);
            }

            const bool shouldClose = !reqKeepAlive || resp.closeConnection() || loop_.isDraining();

            Buffer serialized;
            resp.serializeTo(serialized, reqMethod, !shouldClose);
            send(serialized.readableView());
            if (closed_) {
                return;
            }
            if (shouldClose) {
                beginGracefulClose();
                return;
            }
        }
    }

    if (!closed_ && state_ == State::kOpen) {
        updateReadBackpressure();
        if (!closed_) {
            updateProtocolTimers(Clock::now());
        }
    }
}

void Connection::handleClosingDiscard() {
    char discardBuf[8192];
    std::size_t remaining = perRoundReadBudget_;
    while (!closed_ && remaining > 0) {
        const std::size_t toRead = std::min(remaining, sizeof(discardBuf));
        int err = 0;
        const ssize_t n = socket_ops::recvDiscard(fd_.get(), discardBuf, toRead, err);
        if (n == 0) {
            peerHalfClosed_ = true;
            closeNow();
            return;
        }
        if (n < 0) {
            if (err == EAGAIN || err == EWOULDBLOCK) {
                break;
            }
            closeNow();
            return;
        }
        remaining -= static_cast<std::size_t>(n);
    }
}

void Connection::send(std::string_view data) {
    if (closed_ || data.empty()) {
        return;
    }

    const std::size_t total = totalOutboundPending();
    if (total > maxWriteBufferBytes_ || data.size() > maxWriteBufferBytes_ - total) {
        closeNow();
        return;
    }

    const bool wasEmpty = (total == 0);
    if (transport_->writePlaintext(data, wireOutputBuffer_) == TransportStatus::kError) {
        closeNow();
        return;
    }

    if (wasEmpty) {
        // Queue-empty direct-write Fast Path capped by per-round write budget.
        (void)flushWireOutput(roundWriteBudgetRemaining_);
        if (closed_) {
            return;
        }
        if (totalOutboundPending() > 0) {
            idleDeadline_.reset();
            if (!writeStallDeadline_ && writeStallTimeout_.count() > 0) {
                writeStallDeadline_ = Clock::now() + writeStallTimeout_;
            }
            enableWriting();
        } else {
            writeStallDeadline_.reset();
            disableWriting();
        }
    } else {
        // Appending to a non-empty queue never resets writeStallDeadline_.
        idleDeadline_.reset();
        enableWriting();
    }

    if (!closed_) {
        syncTimer();
    }
}

void Connection::handleWrite() {
    (void)flushWireOutput(roundWriteBudgetRemaining_);
    if (closed_) {
        return;
    }

    if (transport_->flushOutbound(wireOutputBuffer_) == TransportStatus::kError) {
        closeNow();
        return;
    }

    if (totalOutboundPending() == 0) {
        writeStallDeadline_.reset();
        disableWriting();
        if (closed_) {
            return;
        }
        if (state_ == State::kDrainingOutput) {
            enterClosingAfterOutputDrained();
            return;
        }
        if (peerHalfClosed_) {
            (void)transport_->initiateShutdown(wireOutputBuffer_);
            socket_ops::shutdownWrite(fd_.get());
            closeNow();
            return;
        }
        updateProtocolTimers(Clock::now());
    } else {
        syncTimer();
    }
}

std::size_t Connection::flushWireOutput(std::size_t budget) {
    std::size_t totalSent = 0;
    std::size_t remaining = budget;
    while (!closed_ && remaining > 0 && !wireOutputBuffer_.empty()) {
        const std::string_view view = wireOutputBuffer_.readableView();
        const std::size_t toSend = std::min(view.size(), remaining);
        int err = 0;
        const ssize_t n = socket_ops::sendNoSignal(fd_.get(), view.data(), toSend, err);
        if (n > 0) {
            const std::size_t sent = static_cast<std::size_t>(n);
            wireOutputBuffer_.retrieve(sent);
            remaining -= sent;
            totalSent += sent;
            continue;
        }
        if (n < 0 && (err == EAGAIN || err == EWOULDBLOCK)) {
            break;
        }
        closeNow();
        return totalSent;
    }

    if (totalSent <= roundWriteBudgetRemaining_) {
        roundWriteBudgetRemaining_ -= totalSent;
    } else {
        roundWriteBudgetRemaining_ = 0;
    }

    if (totalOutboundPending() == 0) {
        writeStallDeadline_.reset();
    } else if (totalSent > 0 && writeStallTimeout_.count() > 0) {
        // Slide writeStallTimeout only when socket send() actually wrote > 0 bytes.
        writeStallDeadline_ = Clock::now() + writeStallTimeout_;
    }

    return totalSent;
}

void Connection::onPeerHalfClose() {
    peerHalfClosed_ = true;
    headerDeadline_.reset();
    bodyDeadline_.reset();
    idleDeadline_.reset();
    updateEpollEvents(epollEvents_ & ~(kEventRead | kEventRdHup));
    if (closed_) {
        return;
    }
    if (totalOutboundPending() > 0) {
        beginGracefulClose();
    } else {
        (void)transport_->initiateShutdown(wireOutputBuffer_);
        socket_ops::shutdownWrite(fd_.get());
        closeNow();
    }
}

void Connection::sendErrorAndClose(HttpStatus status) {
    HttpResponse resp;
    resp.setStatus(status);
    resp.setCloseConnection(true);
    resp.setBody(std::string(defaultReasonPhrase(status)));
    Buffer serialized;
    resp.serializeTo(serialized, HttpMethod::kGet, false);
    send(serialized.readableView());
    if (!closed_) {
        beginGracefulClose();
    }
}

void Connection::beginGracefulClose() {
    if (closed_ || state_ != State::kOpen) {
        return;
    }

    state_ = State::kDrainingOutput;
    headerDeadline_.reset();
    bodyDeadline_.reset();
    idleDeadline_.reset();

    const Clock::time_point now = Clock::now();
    Clock::time_point deadline = now + shutdownTimeout_;
    if (loop_.isDraining()) {
        deadline = std::min(deadline, loop_.drainDeadline());
    }
    tightenDeadline(closeDeadline_, deadline);

    updateEpollEvents(epollEvents_ & ~(kEventRead | kEventRdHup));
    if (closed_) {
        return;
    }

    if (totalOutboundPending() == 0) {
        enterClosingAfterOutputDrained();
        return;
    }

    if (!writeStallDeadline_ && writeStallTimeout_.count() > 0) {
        writeStallDeadline_ = now + writeStallTimeout_;
    }
    enableWriting();
    if (!closed_) {
        syncTimer();
    }
}

void Connection::enterClosingAfterOutputDrained() {
    if (closed_) {
        return;
    }

    (void)transport_->initiateShutdown(wireOutputBuffer_);
    socket_ops::shutdownWrite(fd_.get());
    appInputBuffer_.retrieveAll();
    wireInputBuffer_.retrieveAll();
    writeStallDeadline_.reset();
    disableWriting();
    if (closed_) {
        return;
    }

    if (peerHalfClosed_ || shutdownTimeout_.count() <= 0) {
        closeNow();
        return;
    }

    state_ = State::kClosing;
    readPaused_ = false;
    updateEpollEvents((epollEvents_ | kEventRead | kEventRdHup) & ~kEventWrite);
    if (!closed_) {
        syncTimer();
    }
}

void Connection::onTimerExpired(Clock::time_point now) {
    if (closed_) {
        return;
    }
    if (closeDeadline_ && now >= *closeDeadline_) {
        closeNow();
        return;
    }
    if (handshakeDeadline_ && now >= *handshakeDeadline_) {
        closeNow();
        return;
    }
    if (writeStallDeadline_ && now >= *writeStallDeadline_) {
        closeNow();
        return;
    }
    if (headerDeadline_ && now >= *headerDeadline_) {
        headerDeadline_.reset();
        bodyDeadline_.reset();
        idleDeadline_.reset();
        sendErrorAndClose(HttpStatus::kRequestTimeout);
        return;
    }
    if (bodyDeadline_ && now >= *bodyDeadline_) {
        headerDeadline_.reset();
        bodyDeadline_.reset();
        idleDeadline_.reset();
        sendErrorAndClose(HttpStatus::kRequestTimeout);
        return;
    }
    if (idleDeadline_ && now >= *idleDeadline_) {
        closeNow();
        return;
    }
    syncTimer();
}

void Connection::onServerDrain(Clock::time_point drainDeadline) {
    if (closed_) {
        return;
    }
    if (state_ == State::kDrainingOutput || state_ == State::kClosing) {
        tightenDeadline(closeDeadline_, drainDeadline);
        syncTimer();
        return;
    }
    if (totalOutboundPending() > 0) {
        beginGracefulClose();
    } else if (parser_.hasParsedRequestLine() || !appInputBuffer_.empty()) {
        sendErrorAndClose(HttpStatus::kServiceUnavailable);
    } else {
        closeNow();
    }
}

void Connection::closeNow() {
    if (closed_) {
        return;
    }
    loop_.closeConnection(id_);
}

bool Connection::needsMoreInputToProgress() const noexcept {
    return state_ == State::kClosing || !transport_->isHandshakeComplete() ||
           (!parsingPaused_ && lastParseStatus_ == ParseStatus::kNeedMoreData);
}

void Connection::updateReadBackpressure() {
    if (closed_ || peerHalfClosed_ || state_ != State::kOpen) {
        return;
    }
    const std::size_t inbound = totalInboundPending();
    if (!readPaused_ && inbound >= readHighWaterMark_ && !needsMoreInputToProgress()) {
        readPaused_ = true;
        updateEpollEvents(epollEvents_ & ~(kEventRead | kEventRdHup));
    } else if (readPaused_ && (inbound <= readLowWaterMark_ || needsMoreInputToProgress())) {
        readPaused_ = false;
        updateEpollEvents(epollEvents_ | kEventRead | kEventRdHup);
    }
}

void Connection::updateProtocolTimers(Clock::time_point now) {
    if (closed_ || state_ != State::kOpen) {
        return;
    }
    if (parser_.inBodyPhase()) {
        idleDeadline_.reset();
        headerDeadline_.reset();
        if (!bodyDeadline_ && bodyTimeout_.count() > 0) {
            bodyDeadline_ = now + bodyTimeout_;
        }
    } else if (parser_.hasParsedRequestLine() || !appInputBuffer_.empty()) {
        idleDeadline_.reset();
        bodyDeadline_.reset();
        if (!headerDeadline_ && headerTimeout_.count() > 0) {
            headerDeadline_ = now + headerTimeout_;
        }
    } else {
        headerDeadline_.reset();
        bodyDeadline_.reset();
        if (totalOutboundPending() == 0 && !peerHalfClosed_) {
            if (!idleDeadline_ && idleTimeout_.count() > 0) {
                idleDeadline_ = now + idleTimeout_;
            }
        } else {
            idleDeadline_.reset();
        }
    }
    syncTimer();
}

void Connection::syncTimer() {
    if (closed_) {
        return;
    }
    std::optional<Clock::time_point> earliest;
    auto consider = [&earliest](const std::optional<Clock::time_point>& d) {
        if (d && (!earliest || *d < *earliest)) {
            earliest = *d;
        }
    };
    consider(handshakeDeadline_);
    consider(headerDeadline_);
    consider(bodyDeadline_);
    consider(idleDeadline_);
    consider(writeStallDeadline_);
    consider(closeDeadline_);

    if (!earliest) {
        loop_.cancelConnectionTimer(*this);
        return;
    }
    if (hasTimer_ && timerIter_->first == *earliest) {
        return;
    }
    loop_.updateConnectionTimer(*this, *earliest);
}

void Connection::enableWriting() {
    updateEpollEvents(epollEvents_ | kEventWrite);
}

void Connection::disableWriting() {
    updateEpollEvents(epollEvents_ & ~kEventWrite);
}

void Connection::updateEpollEvents(std::uint32_t newEvents) {
    if (closed_ || newEvents == epollEvents_) {
        return;
    }
    if (loop_.modifyPoller(fd_.get(), id_, newEvents)) {
        epollEvents_ = newEvents;
    } else {
        closeNow();
    }
}

} // namespace httpserver::detail
