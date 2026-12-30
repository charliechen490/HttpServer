#include "net/connection.h"

#include "httpserver/http/http_response.h"
#include "net/epoll_poller.h"
#include "net/event_loop.h"
#include "net/socket_ops.h"

#include <algorithm>
#include <cerrno>

namespace httpserver::detail {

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
      maxWriteBufferBytes_(config.maxWriteBufferBytes),
      idleTimeout_(config.idleTimeout) {}

void Connection::handleEvent(std::uint32_t events) {
    if (closed_) {
        return;
    }

    if ((events & kEventErr) != 0) {
        closeNow();
        return;
    }

    if ((events & (kEventRead | kEventRdHup)) != 0 && !peerHalfClosed_) {
        handleRead();
        if (closed_) {
            return;
        }
    }

    if ((events & kEventHup) != 0 && !peerHalfClosed_ && (events & kEventRead) == 0) {
        closeNow();
        return;
    }

    if ((events & kEventWrite) != 0 && !closed_) {
        handleWrite();
    }
}

void Connection::handleRead() {
    std::size_t remainingBudget = perRoundReadBudget_;
    while (!closed_ && !closeAfterWrite_ && remainingBudget > 0) {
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
        if (transport_->onWireInput(wireInputBuffer_, appInputBuffer_) == TransportStatus::kError) {
            closeNow();
            return;
        }

        while (!closed_ && !closeAfterWrite_) {
            const ParseOutcome outcome = parser_.parse(appInputBuffer_);
            if (outcome.status == ParseStatus::kNeedMoreData) {
                break;
            }
            if (outcome.status == ParseStatus::kError) {
                sendErrorAndClose(outcome.errorStatus);
                return;
            }

            HttpRequest req = parser_.takeRequest();
            const HttpMethod reqMethod = req.method();
            const bool reqKeepAlive = req.keepAlive();
            parser_.reset();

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
            if (shouldClose) {
                closeAfterWrite_ = true;
            }

            Buffer serialized;
            resp.serializeTo(serialized, reqMethod, !shouldClose);
            send(serialized.readableView());
            if (closed_) {
                return;
            }
            if (closeAfterWrite_) {
                if (totalOutboundPending() == 0) {
                    gracefulCloseAfterDrain();
                }
                return;
            }
        }
    }

    if (!closed_ && totalOutboundPending() == 0 && appInputBuffer_.empty()) {
        refreshIdleTimer();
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
        flushWireOutput(perRoundWriteBudget_);
        if (closed_) {
            return;
        }
        if (totalOutboundPending() > 0) {
            enableWriting();
        } else {
            disableWriting();
        }
    } else {
        enableWriting();
    }
}

void Connection::handleWrite() {
    flushWireOutput(perRoundWriteBudget_);
    if (closed_) {
        return;
    }

    if (transport_->flushOutbound(wireOutputBuffer_) == TransportStatus::kError) {
        closeNow();
        return;
    }

    if (totalOutboundPending() == 0) {
        disableWriting();
        if (closeAfterWrite_ || peerHalfClosed_) {
            gracefulCloseAfterDrain();
            return;
        }
        refreshIdleTimer();
    }
}

void Connection::flushWireOutput(std::size_t budget) {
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
            continue;
        }
        if (n < 0 && (err == EAGAIN || err == EWOULDBLOCK)) {
            break;
        }
        closeNow();
        return;
    }
}

void Connection::onPeerHalfClose() {
    peerHalfClosed_ = true;
    const std::uint32_t newEvents = epollEvents_ & ~(kEventRead | kEventRdHup);
    updateEpollEvents(newEvents);
    if (totalOutboundPending() == 0) {
        gracefulCloseAfterDrain();
    }
}

void Connection::sendErrorAndClose(HttpStatus status) {
    HttpResponse resp;
    resp.setStatus(status);
    resp.setCloseConnection(true);
    resp.setBody(std::string(defaultReasonPhrase(status)));
    Buffer serialized;
    resp.serializeTo(serialized, HttpMethod::kGet, false);
    closeAfterWrite_ = true;
    send(serialized.readableView());
    if (!closed_ && totalOutboundPending() == 0) {
        gracefulCloseAfterDrain();
    }
}

void Connection::gracefulCloseAfterDrain() {
    if (closed_) {
        return;
    }
    (void)transport_->initiateShutdown(wireOutputBuffer_);
    socket_ops::shutdownWrite(fd_.get());
    closeNow();
}

void Connection::closeNow() {
    if (closed_) {
        return;
    }
    loop_.closeConnection(id_);
}

void Connection::refreshIdleTimer() {
    if (closed_ || idleTimeout_.count() <= 0) {
        return;
    }
    loop_.updateConnectionTimer(*this, Clock::now() + idleTimeout_);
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
