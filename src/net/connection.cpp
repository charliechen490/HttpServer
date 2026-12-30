#include "net/connection.h"

#include "httpserver/http/http_response.h"
#include "httpserver/http/request_context.h"
#include "metrics/loop_metrics.h"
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
                       const Router& router,
                       const MiddlewareChain& middlewareChain,
                       LoopMetrics& loopMetrics,
                       WorkerPool* workerPool)
    : loop_(loop),
      id_(id),
      fd_(std::move(fd)),
      transport_(std::move(transport)),
      epollEvents_(initialEvents),
      parser_(config.parserLimits),
      router_(router),
      middlewareChain_(middlewareChain),
      loopMetrics_(loopMetrics),
      workerPool_(workerPool),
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
      writeStallTimeout_(config.writeStallTimeout),
      workerTimeout_(config.workerTimeout) {}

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

    const bool canRead =
        (state_ == State::kOpen && !peerHalfClosed_ && !readPaused_) ||
        (state_ == State::kDrainingOutput && !peerHalfClosed_ && transport_->needsWireInput());
    if (canRead && (events & (kEventRead | kEventRdHup)) != 0) {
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

void Connection::handleContinuation() {
    const bool runInbound = inboundContinuationPending_;
    inboundContinuationPending_ = false;
    continuationScheduled_ = false;
    if (closed_) {
        return;
    }
    roundWriteBudgetRemaining_ = perRoundWriteBudget_;
    if (state_ == State::kOpen || state_ == State::kDrainingOutput) {
        driveOutbound(true);
    }
    // advanceLocalInbound() only drains already-buffered user-space/TLS bytes
    // (never reads from the socket), so it does not depend on socket readPaused_.
    if (runInbound && !closed_ && state_ == State::kOpen && !inFlightWorker_.has_value() &&
        transport_->isHandshakeComplete()) {
        advanceLocalInbound();
    }
}

TransportStatus Connection::pumpWireInput(bool& abortedOrClosed) {
    abortedOrClosed = false;
    const bool wasHandshakeDone = transport_->isHandshakeComplete();
    const bool wasOutboundEmpty = (totalOutboundPending() == 0);
    const TransportStatus ioStatus =
        transport_->onWireInput(wireInputBuffer_, appInputBuffer_, wireOutputBuffer_);
    if (!wasHandshakeDone && transport_->isHandshakeComplete()) {
        handshakeDeadline_.reset();
    }
    if (ioStatus == TransportStatus::kError) {
        closeNow();
        abortedOrClosed = true;
        return ioStatus;
    }

    if (totalOutboundPending() > 0) {
        driveOutbound(wasOutboundEmpty, ioStatus == TransportStatus::kWantRead);
        if (closed_) {
            abortedOrClosed = true;
            return ioStatus;
        }
    }

    return ioStatus;
}

void Connection::advanceLocalInbound() {
    if (closed_ || state_ != State::kOpen || inFlightWorker_.has_value()) {
        return;
    }

    if (!wireInputBuffer_.empty() || transport_->pendingInboundBytes() > 0) {
        bool aborted = false;
        const TransportStatus ioStatus = pumpWireInput(aborted);
        if (aborted) {
            return;
        }
        if (appInputBuffer_.readableBytes() > maxAppInputBytes_) {
            closeNow();
            return;
        }
        if (ioStatus == TransportStatus::kClosed) {
            onPeerClose(false);
            return;
        }
    }

    if (!closed_ && state_ == State::kOpen && !inFlightWorker_.has_value() &&
        !appInputBuffer_.empty()) {
        processAppInput(false);
        if (closed_) {
            return;
        }
    }

    if (!closed_ && state_ == State::kOpen) {
        updateReadBackpressure();
        if (!closed_) {
            updateProtocolTimers(Clock::now());
        }
    }
}

void Connection::handleRead() {
    std::size_t remainingBudget = perRoundReadBudget_;
    while (!closed_ && (state_ == State::kOpen || state_ == State::kDrainingOutput) &&
           remainingBudget > 0) {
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
            peerTcpEof_ = true;
            const bool wasHandshakeDone = transport_->isHandshakeComplete();
            const bool wasOutboundEmpty = (totalOutboundPending() == 0);
            const TransportStatus eofStatus =
                transport_->onWireEof(wireInputBuffer_, appInputBuffer_, wireOutputBuffer_);
            if (!wasHandshakeDone && transport_->isHandshakeComplete()) {
                handshakeDeadline_.reset();
            }
            if (eofStatus == TransportStatus::kError) {
                closeNow();
                return;
            }
            if (totalOutboundPending() > 0) {
                driveOutbound(wasOutboundEmpty, eofStatus == TransportStatus::kWantRead);
                if (closed_) {
                    return;
                }
            }
            onPeerClose(true);
            return;
        }

        remainingBudget -= res.bytesRead;
        loopMetrics_.totalBytesIn.add(static_cast<std::uint64_t>(res.bytesRead));
        idleDeadline_.reset();

        bool aborted = false;
        const TransportStatus ioStatus = pumpWireInput(aborted);
        if (aborted) {
            return;
        }

        if (state_ == State::kDrainingOutput) {
            // Never parse new HTTP requests while draining output.
            appInputBuffer_.retrieveAll();
            if (ioStatus == TransportStatus::kClosed) {
                onPeerClose(false);
                return;
            }
            if (!transport_->needsWireInput()) {
                updateEpollEvents(epollEvents_ & ~(kEventRead | kEventRdHup));
                break;
            }
            continue;
        }

        // Independent application-layer hard cap (abnormal close, no HTTP response).
        if (appInputBuffer_.readableBytes() > maxAppInputBytes_) {
            closeNow();
            return;
        }

        if (ioStatus == TransportStatus::kClosed) {
            onPeerClose(false);
            return;
        }

        if (transport_->isHandshakeComplete() && state_ == State::kOpen) {
            if (!inFlightWorker_.has_value()) {
                processAppInput(false);
                if (closed_) {
                    return;
                }
            } else if (totalInboundPending() >= readHighWaterMark_ &&
                       !needsMoreInputToProgress()) {
                break;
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

bool Connection::finalizeAndSendResponse(HttpResponse& response,
                                         HttpMethod requestMethod,
                                         bool requestKeepAlive,
                                         bool peerClosed) {
    if (peerClosed || loop_.isDraining()) {
        response.setCloseConnection(true);
    }

    const HttpStatus respStatus = response.status();
    const bool shouldClose =
        peerClosed || !requestKeepAlive || response.closeConnection() || loop_.isDraining();

    Buffer serialized;
    response.serializeTo(serialized, requestMethod, !shouldClose);
    if (send(serialized.readableView())) {
        loopMetrics_.recordResponse(respStatus);
    }
    if (closed_) {
        return true;
    }
    if (shouldClose) {
        if (peerClosed) {
            // Discard any further pipelined bytes after the single admitted request.
            appInputBuffer_.retrieveAll();
        }
        beginGracefulClose();
        return true;
    }
    return false;
}

void Connection::processAppInput(bool peerClosed) {
    constexpr std::size_t kMaxLocalRequestsPerRound = 16;
    std::size_t requestsDispatched = 0;
    std::size_t bytesConsumed = 0;

    while (!closed_ && state_ == State::kOpen && !inFlightWorker_.has_value()) {
        if (loop_.isDraining()) {
            if (!peerClosed && (requestInProgress_ || parser_.hasParsedRequestLine())) {
                sendErrorAndClose(HttpStatus::kServiceUnavailable);
                return;
            }
            break;
        }

        const std::size_t beforeBytes = appInputBuffer_.readableBytes();
        const ParseOutcome outcome = parser_.parse(appInputBuffer_);
        const std::size_t afterBytes = appInputBuffer_.readableBytes();
        if (beforeBytes >= afterBytes) {
            bytesConsumed += (beforeBytes - afterBytes);
        }
        lastParseStatus_ = outcome.status;
        if (outcome.status == ParseStatus::kNeedMoreData) {
            if (peerClosed) {
                // Reject any incomplete request after peer close.
                requestInProgress_ = false;
                appInputBuffer_.retrieveAll();
                break;
            }
            requestInProgress_ =
                parser_.hasParsedRequestLine() || !appInputBuffer_.empty();
            if (loop_.isDraining()) {
                if (requestInProgress_) {
                    sendErrorAndClose(HttpStatus::kServiceUnavailable);
                    return;
                }
                break;
            }
            if (parser_.consumeExpectContinueNeeded() && totalInboundPending() == 0) {
                // Serialize 100 Continue via HttpResponse and enqueue into the unified
                // FIFO outbound queue so it never jumps ahead of a prior pipelined response.
                HttpResponse continueResp;
                continueResp.setStatus(HttpStatus::kContinue);
                Buffer continueBuf;
                continueResp.serializeTo(continueBuf, parser_.request().method(), true);
                send(continueBuf.readableView());
                if (closed_) {
                    return;
                }
            }
            if (appInputBuffer_.readableBytes() >= maxAppInputBytes_) {
                closeNow();
                return;
            }
            break;
        }
        if (outcome.status == ParseStatus::kError) {
            if (peerClosed) {
                requestInProgress_ = false;
                appInputBuffer_.retrieveAll();
                break;
            }
            sendErrorAndClose(outcome.errorStatus);
            return;
        }

        headerDeadline_.reset();
        bodyDeadline_.reset();
        requestInProgress_ = false;

        HttpRequest req = parser_.takeRequest();
        const HttpMethod reqMethod = req.method();
        const HttpVersion reqVersion = req.version();
        const bool reqKeepAlive = req.keepAlive();
        parser_.reset();
        lastParseStatus_ = ParseStatus::kNeedMoreData;

        // Re-check shared draining state before dispatching any newly parsed request.
        if (loop_.isDraining()) {
            if (peerClosed) {
                appInputBuffer_.retrieveAll();
                break;
            }
            sendErrorAndClose(HttpStatus::kServiceUnavailable, reqMethod);
            return;
        }

        RouteMatch match = router_.match(reqMethod, req.rawPath());
        if (match.kind == MatchKind::kMatched && match.endpoint != nullptr &&
            match.endpoint->execMode == ExecMode::kWorkerPool) {
            if (workerPool_ == nullptr) {
                sendErrorAndClose(HttpStatus::kServiceUnavailable, reqMethod);
                return;
            }

            const std::uint64_t requestSeq = ++nextWorkerRequestSeq_;
            auto cancelToken = std::make_shared<std::atomic<bool>>(false);

            RequestContext ctx(std::move(req));
            ctx.params = std::move(match.params);
            ctx.bindCancellationToken(cancelToken);

            WorkerTask task;
            task.originLoop = &loop_;
            task.connId = id_;
            task.requestSeq = requestSeq;
            task.middlewareChain = &middlewareChain_;
            task.handler = &match.endpoint->handler;
            task.ctx = std::move(ctx);
            task.cancelToken = cancelToken;

            if (!workerPool_->trySubmit(std::move(task))) {
                sendErrorAndClose(HttpStatus::kServiceUnavailable, reqMethod);
                return;
            }

            const Clock::time_point now = Clock::now();
            InFlightWorkerRequest inFlight;
            inFlight.requestSeq = requestSeq;
            inFlight.serializeCtx.requestMethod = reqMethod;
            inFlight.serializeCtx.requestVersion = reqVersion;
            inFlight.serializeCtx.requestKeepAlive = reqKeepAlive;
            inFlight.serializeCtx.admittedWithPeerClosed = peerClosed;
            inFlight.cancelToken = std::move(cancelToken);
            if (workerTimeout_.count() > 0) {
                inFlight.workerDeadline = now + workerTimeout_;
            }
            inFlightWorker_ = std::move(inFlight);

            // Pause further HTTP parsing/dispatch while single-flight request is offloaded.
            idleDeadline_.reset();
            updateReadBackpressure();
            if (!closed_) {
                updateProtocolTimers(now);
            }
            return;
        }

        RequestContext ctx(std::move(req));
        ctx.bindCancellationFlag(&closed_);

        Handler fallbackHandler;
        const Handler* terminalHandler = nullptr;

        switch (match.kind) {
            case MatchKind::kMatched:
                ctx.params = std::move(match.params);
                terminalHandler = &match.endpoint->handler;
                break;
            case MatchKind::kOptionsAsterisk:
                fallbackHandler = [allow = std::move(match.allowHeader)](RequestContext& c) {
                    c.response.setStatus(HttpStatus::kNoContent);
                    (void)c.response.setHeader("Allow", allow);
                };
                terminalHandler = &fallbackHandler;
                break;
            case MatchKind::kMethodNotAllowed:
                fallbackHandler = [allow = std::move(match.allowHeader)](RequestContext& c) {
                    c.response.setStatus(HttpStatus::kMethodNotAllowed);
                    (void)c.response.setHeader("Allow", allow);
                    c.response.setBody(std::string(defaultReasonPhrase(HttpStatus::kMethodNotAllowed)));
                };
                terminalHandler = &fallbackHandler;
                break;
            case MatchKind::kBadRequest:
                fallbackHandler = [](RequestContext& c) {
                    c.response.setStatus(HttpStatus::kBadRequest);
                    c.response.setBody(std::string(defaultReasonPhrase(HttpStatus::kBadRequest)));
                };
                terminalHandler = &fallbackHandler;
                break;
            case MatchKind::kNotFound:
                fallbackHandler = [](RequestContext& c) {
                    c.response.setStatus(HttpStatus::kNotFound);
                    c.response.setBody(std::string(defaultReasonPhrase(HttpStatus::kNotFound)));
                };
                terminalHandler = &fallbackHandler;
                break;
        }

        middlewareChain_.execute(ctx, *terminalHandler);
        if (finalizeAndSendResponse(ctx.response, reqMethod, reqKeepAlive, peerClosed)) {
            return;
        }

        ++requestsDispatched;
        if (!peerClosed && !appInputBuffer_.empty() &&
            (requestsDispatched >= kMaxLocalRequestsPerRound ||
             bytesConsumed >= perRoundReadBudget_ || roundWriteBudgetRemaining_ == 0)) {
            scheduleInboundContinuation();
            break;
        }
    }
}

void Connection::onWorkerResult(WorkerResult&& result) {
    if (closed_ || !inFlightWorker_.has_value() ||
        inFlightWorker_->requestSeq != result.requestSeq) {
        // Stale or late result: discard safely; quotaLease returns slot here.
        result.quotaLease.release();
        return;
    }

    // End-to-end workerTimeout check: timeout wins when now >= deadline.
    const Clock::time_point now = Clock::now();
    if (inFlightWorker_->workerDeadline.has_value() &&
        now >= *inFlightWorker_->workerDeadline) {
        result.quotaLease.release();
        expireInFlightWorker();
        return;
    }

    if (state_ != State::kOpen) {
        result.quotaLease.release();
        return;
    }

    const OffloadSerializationContext serializeCtx = inFlightWorker_->serializeCtx;
    inFlightWorker_.reset();
    // Release Offload Quota immediately upon acceptance by the owning loop
    // (before scheduling any continuation or next offloaded request).
    result.quotaLease.release();
    roundWriteBudgetRemaining_ = perRoundWriteBudget_;

    if (result.response.version() == HttpVersion::kUnknown) {
        result.response.setVersion(serializeCtx.requestVersion);
    }

    const bool peerClosedNow = peerHalfClosed_ || serializeCtx.admittedWithPeerClosed;
    if (finalizeAndSendResponse(result.response,
                                serializeCtx.requestMethod,
                                serializeCtx.requestKeepAlive,
                                peerClosedNow)) {
        return;
    }

    // Single-flight released: resume backpressure evaluation and proactively
    // schedule bounded local progression for buffered plaintext / TLS data.
    updateReadBackpressure();
    if (!closed_ && hasLocalInboundToAdvance()) {
        scheduleInboundContinuation();
    }
    if (!closed_) {
        updateProtocolTimers(Clock::now());
    }
}

void Connection::handleClosingDiscard() {
    // Plaintext discards directly from the socket until TCP EOF.
    // TLS first feeds rbio and loops SSL_read_ex() discard until peer close_notify,
    // then continues bounded raw recvDiscard() until real TCP EOF.
    std::size_t remaining = perRoundReadBudget_;
    char discardBuf[8192];
    while (!closed_ && remaining > 0) {
        if (transport_->isEncrypted() && !transport_->peerCloseReceived()) {
            const ReadFdResult res = wireInputBuffer_.readFd(fd_.get(), remaining);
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
                peerTcpEof_ = true;
                peerHalfClosed_ = true;
                (void)transport_->discardWireEof(wireInputBuffer_);
                closeNow();
                return;
            }
            remaining -= res.bytesRead;
            loopMetrics_.totalBytesIn.add(static_cast<std::uint64_t>(res.bytesRead));
            if (transport_->discardWireInput(wireInputBuffer_) == TransportStatus::kError) {
                closeNow();
                return;
            }
            continue;
        }

        const std::size_t toRead = std::min(remaining, sizeof(discardBuf));
        int err = 0;
        const ssize_t n = socket_ops::recvDiscard(fd_.get(), discardBuf, toRead, err);
        if (n == 0) {
            peerTcpEof_ = true;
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
        loopMetrics_.totalBytesIn.add(static_cast<std::uint64_t>(n));
    }
}

bool Connection::send(std::string_view data) {
    if (closed_ || data.empty()) {
        return false;
    }
    if (!transport_->isHandshakeComplete()) {
        closeNow();
        return false;
    }

    const std::size_t total = totalOutboundPending();
    if (total > maxWriteBufferBytes_ || data.size() > maxWriteBufferBytes_ - total) {
        closeNow();
        return false;
    }

    const bool wasEmpty = (total == 0);
    const TransportStatus ws = transport_->writePlaintext(data, wireOutputBuffer_);
    if (ws == TransportStatus::kError) {
        closeNow();
        return false;
    }
    if (ws == TransportStatus::kClosed) {
        return false;
    }

    if (wasEmpty) {
        // Queue-empty direct-write Fast Path capped by per-round write budget.
        driveOutbound(true, ws == TransportStatus::kWantRead);
    } else {
        // Appending to a non-empty queue never resets writeStallDeadline_.
        idleDeadline_.reset();
        if (!wireOutputBuffer_.empty()) {
            enableWriting();
        } else if (ws != TransportStatus::kWantRead &&
                   transport_->needsOutboundContinuation()) {
            scheduleContinuation();
        }
        if (!closed_) {
            syncTimer();
        }
    }
    return true;
}

void Connection::handleWrite() {
    driveOutbound(true);
}

void Connection::driveOutbound(bool allowFastPath, bool waitForWireRead) {
    if (closed_) {
        return;
    }

    bool flushWaitingForRead = waitForWireRead;

    while (!closed_) {
        if (wireOutputBuffer_.empty() && transport_->needsOutboundContinuation() &&
            !flushWaitingForRead) {
            if (roundWriteBudgetRemaining_ == 0 && allowFastPath) {
                break;
            }
            const TransportStatus fl = transport_->flushOutbound(wireOutputBuffer_);
            if (fl == TransportStatus::kError) {
                closeNow();
                return;
            }
            if (fl == TransportStatus::kWantRead) {
                flushWaitingForRead = true;
            }
        }

        if (!allowFastPath || wireOutputBuffer_.empty() || roundWriteBudgetRemaining_ == 0) {
            break;
        }

        const std::size_t before = wireOutputBuffer_.readableBytes();
        (void)flushWireOutput(roundWriteBudgetRemaining_);
        if (closed_) {
            return;
        }
        if (wireOutputBuffer_.readableBytes() == before) {
            // Kernel returned EAGAIN/EWOULDBLOCK.
            break;
        }
    }

    if (closed_) {
        return;
    }

    const std::size_t remainingTotal = totalOutboundPending();
    if (remainingTotal == 0) {
        writeStallDeadline_.reset();
        disableWriting();
        if (closed_) {
            return;
        }
        if (state_ == State::kDrainingOutput) {
            if (transport_->isLocalShutdownQueued()) {
                enterClosingAfterOutputDrained();
            } else if (!flushWaitingForRead && transport_->needsOutboundContinuation()) {
                scheduleContinuation();
            } else if (!transport_->needsWireInput()) {
                closeNow();
            }
            return;
        }
        updateProtocolTimers(Clock::now());
        return;
    }

    idleDeadline_.reset();
    if (!writeStallDeadline_ && writeStallTimeout_.count() > 0) {
        writeStallDeadline_ = Clock::now() + writeStallTimeout_;
    }

    if (!wireOutputBuffer_.empty()) {
        enableWriting();
    } else {
        disableWriting();
        if (!closed_ && !flushWaitingForRead && transport_->needsOutboundContinuation()) {
            // Budget exhausted with wireOutput empty and plaintext still pending:
            // proactively schedule next-round continuation on the owning EventLoop.
            scheduleContinuation();
        }
    }

    if (!closed_) {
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
            loopMetrics_.totalBytesOut.add(static_cast<std::uint64_t>(sent));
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

void Connection::onPeerClose(bool isTcpEof) {
    peerHalfClosed_ = true;
    if (isTcpEof) {
        peerTcpEof_ = true;
    }
    clearRequestDeadlines();
    anchorCloseDeadline(Clock::now());
    updateEpollEvents(epollEvents_ & ~(kEventRead | kEventRdHup));
    if (closed_) {
        return;
    }

    if (!transport_->isHandshakeComplete()) {
        closeNow();
        return;
    }

    if (state_ == State::kOpen && transport_->allowsWriteAfterPeerClose()) {
        // Plaintext or TLS 1.3: finish any already-admitted worker or complete request,
        // reject incomplete requests, then emit close_notify and drain.
        if (inFlightWorker_.has_value()) {
            appInputBuffer_.retrieveAll();
            syncTimer();
            return;
        }
        if (!appInputBuffer_.empty()) {
            processAppInput(true);
            if (closed_) {
                return;
            }
        }
        appInputBuffer_.retrieveAll();
        if (inFlightWorker_.has_value()) {
            syncTimer();
            return;
        }
        if (state_ == State::kOpen) {
            beginGracefulClose();
        }
        return;
    }

    // TLS 1.2 passive close (or already draining): cancel any in-flight worker,
    // discard unencrypted plaintext, and finish draining any already-queued close_notify.
    cancelAndClearInFlightWorker();
    appInputBuffer_.retrieveAll();
    if (state_ == State::kOpen) {
        beginGracefulClose();
    } else if (state_ == State::kDrainingOutput && totalOutboundPending() == 0 &&
               transport_->isLocalShutdownQueued()) {
        enterClosingAfterOutputDrained();
    }
}

void Connection::sendErrorAndClose(HttpStatus status, HttpMethod requestMethod) {
    HttpResponse resp;
    resp.setStatus(status);
    resp.setCloseConnection(true);
    resp.setBody(std::string(defaultReasonPhrase(status)));
    Buffer serialized;
    resp.serializeTo(serialized, requestMethod, false);
    if (send(serialized.readableView())) {
        loopMetrics_.recordResponse(status);
    }
    if (!closed_) {
        beginGracefulClose();
    }
}

void Connection::anchorCloseDeadline(Clock::time_point now) noexcept {
    Clock::time_point deadline = now + shutdownTimeout_;
    if (loop_.isDraining()) {
        deadline = std::min(deadline, loop_.drainDeadline());
    }
    tightenDeadline(closeDeadline_, deadline);
}

void Connection::beginGracefulClose() {
    if (closed_ || state_ != State::kOpen) {
        return;
    }
    if (!transport_->isHandshakeComplete()) {
        closeNow();
        return;
    }

    state_ = State::kDrainingOutput;
    clearRequestDeadlines();
    anchorCloseDeadline(Clock::now());

    const bool wasEmpty = (totalOutboundPending() == 0);
    const TransportStatus shutStatus = transport_->initiateShutdown(wireOutputBuffer_);
    if (shutStatus == TransportStatus::kError) {
        closeNow();
        return;
    }

    std::uint32_t nextEvents = epollEvents_;
    if (!transport_->needsWireInput() || peerHalfClosed_) {
        nextEvents &= ~(kEventRead | kEventRdHup);
    }
    updateEpollEvents(nextEvents);
    if (closed_) {
        return;
    }

    driveOutbound(wasEmpty, shutStatus == TransportStatus::kWantRead);
}

void Connection::enterClosingAfterOutputDrained() {
    if (closed_) {
        return;
    }

    socket_ops::shutdownWrite(fd_.get());
    appInputBuffer_.retrieveAll();
    if (!transport_->isEncrypted()) {
        wireInputBuffer_.retrieveAll();
    }
    writeStallDeadline_.reset();
    disableWriting();
    if (closed_) {
        return;
    }

    if (peerTcpEof_ || shutdownTimeout_.count() <= 0) {
        closeNow();
        return;
    }

    state_ = State::kClosing;
    readPaused_ = false;

    if (transport_->isEncrypted() && !transport_->peerCloseReceived()) {
        const TransportStatus st = transport_->discardWireInput(wireInputBuffer_);
        if (st == TransportStatus::kError) {
            closeNow();
            return;
        }
    }

    updateEpollEvents((epollEvents_ | kEventRead | kEventRdHup) & ~kEventWrite);
    if (!closed_) {
        syncTimer();
    }
}

void Connection::scheduleContinuation() {
    if (!closed_ && !continuationScheduled_) {
        continuationScheduled_ = true;
        loop_.scheduleContinuation(id_);
    }
}

void Connection::scheduleInboundContinuation() {
    if (!closed_) {
        inboundContinuationPending_ = true;
        scheduleContinuation();
    }
}

bool Connection::hasLocalInboundToAdvance() const noexcept {
    return !appInputBuffer_.empty() || !wireInputBuffer_.empty() ||
           transport_->pendingInboundBytes() > 0;
}

void Connection::cancelAndClearInFlightWorker() noexcept {
    if (inFlightWorker_.has_value()) {
        if (inFlightWorker_->cancelToken) {
            inFlightWorker_->cancelToken->store(true, std::memory_order_release);
        }
        inFlightWorker_.reset();
    }
}

void Connection::expireInFlightWorker() {
    if (!inFlightWorker_.has_value()) {
        return;
    }
    const HttpMethod reqMethod = inFlightWorker_->serializeCtx.requestMethod;
    cancelAndClearInFlightWorker();
    loopMetrics_.workerTimeouts.inc();
    if (state_ == State::kOpen) {
        sendErrorAndClose(HttpStatus::kServiceUnavailable, reqMethod);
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
        loopMetrics_.handshakeTimeouts.inc();
        closeNow();
        return;
    }
    if (writeStallDeadline_ && now >= *writeStallDeadline_) {
        loopMetrics_.writeStallTimeouts.inc();
        closeNow();
        return;
    }
    if (inFlightWorker_.has_value() && inFlightWorker_->workerDeadline.has_value() &&
        now >= *inFlightWorker_->workerDeadline) {
        expireInFlightWorker();
        return;
    }
    if (headerDeadline_ && now >= *headerDeadline_) {
        loopMetrics_.headerTimeouts.inc();
        clearRequestDeadlines();
        sendErrorAndClose(HttpStatus::kRequestTimeout);
        return;
    }
    if (bodyDeadline_ && now >= *bodyDeadline_) {
        loopMetrics_.bodyTimeouts.inc();
        clearRequestDeadlines();
        sendErrorAndClose(HttpStatus::kRequestTimeout);
        return;
    }
    if (idleDeadline_ && now >= *idleDeadline_) {
        loopMetrics_.idleTimeouts.inc();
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
    if (!transport_->isHandshakeComplete()) {
        closeNow();
        return;
    }
    if (inFlightWorker_.has_value()) {
        tightenDeadline(closeDeadline_, drainDeadline);
        syncTimer();
        return;
    }
    if (requestInProgress_ || parser_.hasParsedRequestLine()) {
        sendErrorAndClose(HttpStatus::kServiceUnavailable);
    } else if (totalOutboundPending() > 0 || !appInputBuffer_.empty() ||
               !wireInputBuffer_.empty()) {
        beginGracefulClose();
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
    if (inFlightWorker_.has_value()) {
        return transport_->needsWireInputForWrite();
    }
    return state_ == State::kClosing || !transport_->isHandshakeComplete() ||
           transport_->needsWireInput() || lastParseStatus_ == ParseStatus::kNeedMoreData;
}

void Connection::clearRequestDeadlines() noexcept {
    headerDeadline_.reset();
    bodyDeadline_.reset();
    idleDeadline_.reset();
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
        if (!closed_ && !inFlightWorker_.has_value() && hasLocalInboundToAdvance()) {
            scheduleInboundContinuation();
        }
    }
}

void Connection::updateProtocolTimers(Clock::time_point now) {
    if (closed_ || state_ != State::kOpen) {
        return;
    }
    if (!transport_->isHandshakeComplete()) {
        syncTimer();
        return;
    }
    if (inFlightWorker_.has_value()) {
        clearRequestDeadlines();
        syncTimer();
        return;
    }
    if (parser_.inBodyPhase()) {
        idleDeadline_.reset();
        headerDeadline_.reset();
        if (!bodyDeadline_ && bodyTimeout_.count() > 0) {
            bodyDeadline_ = now + bodyTimeout_;
        }
    } else if (parser_.hasParsedRequestLine() || totalInboundPending() > 0) {
        idleDeadline_.reset();
        bodyDeadline_.reset();
        if (!headerDeadline_ && headerTimeout_.count() > 0) {
            headerDeadline_ = now + headerTimeout_;
        }
    } else {
        headerDeadline_.reset();
        bodyDeadline_.reset();
        if (totalOutboundPending() == 0 && totalInboundPending() == 0 && !peerHalfClosed_) {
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
        if (d) {
            tightenDeadline(earliest, *d);
        }
    };
    consider(handshakeDeadline_);
    consider(headerDeadline_);
    consider(bodyDeadline_);
    consider(idleDeadline_);
    consider(writeStallDeadline_);
    if (inFlightWorker_.has_value()) {
        consider(inFlightWorker_->workerDeadline);
    }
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
