#include "net/connection.h"

#include "httpserver/http/http_response.h"
#include "httpserver/http/request_context.h"
#include "metrics/loop_metrics.h"
#include "net/epoll_poller.h"

#include <algorithm>
#include <utility>

namespace httpserver::detail {
namespace {

void tightenDeadline(std::optional<Connection::Clock::time_point>& target,
                     Connection::Clock::time_point candidate) noexcept {
    if (!target || candidate < *target) {
        target = candidate;
    }
}

struct BufferResetGuard {
    Buffer& buffer;
    ~BufferResetGuard() noexcept { buffer.retrieveAll(); }
};

} // namespace

Connection::Connection(ConnId id,
                       std::unique_ptr<ConnectionHost> host,
                       std::unique_ptr<Transport> transport,
                       std::uint32_t initialEvents,
                       const ServerConfig& config,
                       const Router& router,
                       const MiddlewareChain& middlewareChain,
                       LoopMetrics& loopMetrics)
    : id_(id),
      host_(std::move(host)),
      transport_(std::move(transport)),
      epollEvents_(initialEvents),
      parser_(config.parserLimits),
      router_(router),
      middlewareChain_(middlewareChain),
      loopMetrics_(loopMetrics),
      logger_(config.logger),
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
    const Clock::time_point now = host_->now();
    if (transport_->state().phase == TransportPhase::kHandshaking) {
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
    if (isCloseOrDrainExpired(host_->now())) {
        closeNow();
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
        (state_ == State::kDrainingOutput && !peerHalfClosed_ &&
         transport_->state().wireReadNeed == WireReadNeed::kForWrite);
    if (canRead && (events & (kEventRead | kEventRdHup)) != 0) {
        handleRead();
        if (closed_) {
            return;
        }
    }

    if ((events & kEventHup) != 0) {
        if (host_->getWireError() != 0 || state_ != State::kClosing) {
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
    if (isCloseOrDrainExpired(host_->now())) {
        closeNow();
        return;
    }
    roundWriteBudgetRemaining_ = perRoundWriteBudget_;
    if (state_ == State::kOpen || state_ == State::kDrainingOutput) {
        driveOutbound(true);
    }
    // advanceLocalInbound() only drains already-buffered user-space/transport bytes
    // (never reads from the socket), so it does not depend on socket readPaused_.
    if (runInbound && !closed_ && state_ == State::kOpen && !inFlightWorker_.has_value() &&
        transport_->state().phase != TransportPhase::kHandshaking) {
        advanceLocalInbound();
    }
}

TransportStep Connection::pumpWireInput(bool& abortedOrClosed) {
    abortedOrClosed = false;
    const bool wasHandshaking =
        (transport_->state().phase == TransportPhase::kHandshaking);
    const bool wasOutboundEmpty = (totalOutboundPending() == 0);
    TransportStep step =
        transport_->onWireInput(wireInputBuffer_, appInputBuffer_, wireOutputBuffer_);
    if (wasHandshaking && step.phase != TransportPhase::kHandshaking) {
        handshakeDeadline_.reset();
    }
    if (step.status == TransportStatus::kError) {
        closeNow();
        abortedOrClosed = true;
        return step;
    }

    if (totalOutboundPending() > 0 || step.needsOutboundFlush) {
        driveOutbound(wasOutboundEmpty);
        if (closed_) {
            abortedOrClosed = true;
            return step;
        }
        const TransportStatus ioStatus = step.status;
        step = transport_->state();
        if (ioStatus == TransportStatus::kClosed && step.status != TransportStatus::kError) {
            step.status = TransportStatus::kClosed;
        }
    }

    return step;
}

void Connection::advanceLocalInbound() {
    if (closed_ || state_ != State::kOpen || inFlightWorker_.has_value()) {
        return;
    }

    if (!wireInputBuffer_.empty() || transport_->pendingInboundBytes() > 0) {
        bool aborted = false;
        const TransportStep step = pumpWireInput(aborted);
        if (aborted || state_ != State::kOpen) {
            return;
        }
        if (appInputBuffer_.readableBytes() > maxAppInputBytes_) {
            closeNow();
            return;
        }
        if (step.status == TransportStatus::kClosed) {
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
            updateProtocolTimers(host_->now());
        }
    }
}

void Connection::handleRead() {
    std::size_t remainingBudget = perRoundReadBudget_;
    while (!closed_ && (state_ == State::kOpen || state_ == State::kDrainingOutput) &&
           remainingBudget > 0) {
        const WireReadResult res = host_->readWire(wireInputBuffer_, remainingBudget);
        if (res.wouldBlock) {
            break;
        }
        if (res.err != 0) {
            closeNow();
            return;
        }
        if (res.eof) {
            peerTcpEof_ = true;
            const bool wasHandshaking =
                (transport_->state().phase == TransportPhase::kHandshaking);
            const bool wasOutboundEmpty = (totalOutboundPending() == 0);
            const TransportStep eofStep =
                transport_->onWireEof(wireInputBuffer_, appInputBuffer_, wireOutputBuffer_);
            if (wasHandshaking && eofStep.phase != TransportPhase::kHandshaking) {
                handshakeDeadline_.reset();
            }
            if (eofStep.status == TransportStatus::kError) {
                closeNow();
                return;
            }
            if (totalOutboundPending() > 0 || eofStep.needsOutboundFlush) {
                driveOutbound(wasOutboundEmpty);
                if (closed_) {
                    return;
                }
            }
            onPeerClose(true);
            return;
        }
        if (res.bytesRead == 0) {
            break;
        }

        remainingBudget -= std::min(res.bytesRead, remainingBudget);
        loopMetrics_.totalBytesIn.add(static_cast<std::uint64_t>(res.bytesRead));
        idleDeadline_.reset();

        bool aborted = false;
        const TransportStep step = pumpWireInput(aborted);
        if (aborted || state_ == State::kClosing) {
            return;
        }

        if (state_ == State::kDrainingOutput) {
            // Never parse new HTTP requests while draining output.
            appInputBuffer_.retrieveAll();
            if (step.status == TransportStatus::kClosed) {
                onPeerClose(false);
                return;
            }
            if (step.wireReadNeed != WireReadNeed::kForWrite) {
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

        if (step.status == TransportStatus::kClosed) {
            onPeerClose(false);
            return;
        }

        if (step.phase != TransportPhase::kHandshaking && state_ == State::kOpen) {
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
            updateProtocolTimers(host_->now());
        }
    }
}

bool Connection::serializeAndSend(const HttpResponse& response,
                                  HttpMethod requestMethod,
                                  bool keepAlive) {
    Buffer& scratch = host_->responseScratchBuffer();
    scratch.retrieveAll();
    BufferResetGuard resetGuard{scratch};
    response.serializeTo(scratch, requestMethod, keepAlive);
    return send(scratch.readableView());
}

bool Connection::finalizeAndSendResponse(HttpResponse& response,
                                         HttpMethod requestMethod,
                                         bool requestKeepAlive,
                                         bool peerClosed) {
    const bool draining = host_->isDraining();
    if (draining && host_->now() >= host_->drainDeadline()) {
        closeNow();
        return true;
    }
    if (peerClosed || draining) {
        response.setCloseConnection(true);
    }

    const HttpStatus respStatus = response.status();
    const bool shouldClose =
        peerClosed || !requestKeepAlive || response.closeConnection() || draining;

    if (serializeAndSend(response, requestMethod, !shouldClose)) {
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
        if (host_->isDraining()) {
            if (isCloseOrDrainExpired(host_->now())) {
                closeNow();
                return;
            }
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
            if (host_->isDraining()) {
                if (isCloseOrDrainExpired(host_->now())) {
                    closeNow();
                    return;
                }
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
                serializeAndSend(continueResp, parser_.request().method(), true);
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

        // Re-check shared draining state before dispatching any newly parsed request.
        if (host_->isDraining()) {
            if (isCloseOrDrainExpired(host_->now())) {
                closeNow();
                return;
            }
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
            const std::uint64_t requestSeq = ++nextWorkerRequestSeq_;
            auto cancelToken = std::make_shared<std::atomic<bool>>(false);

            RequestContext ctx(std::move(req));
            ctx.params = std::move(match.params);
            ctx.bindCancellationToken(cancelToken);

            WorkerTask task;
            task.connId = id_;
            task.requestSeq = requestSeq;
            task.middlewareChain = &middlewareChain_;
            task.handler = &match.endpoint->handler;
            task.logger = logger_;
            task.ctx = std::move(ctx);
            task.cancelToken = cancelToken;

            if (!host_->submitWorkerTask(std::move(task))) {
                sendErrorAndClose(HttpStatus::kServiceUnavailable, reqMethod);
                return;
            }

            const Clock::time_point now = host_->now();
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

        // Isolate handler/middleware exceptions from the EventLoop thread.
        executeChainIsolated(middlewareChain_, ctx, *terminalHandler, logger_.get());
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

    const Clock::time_point now = host_->now();
    // Drain Window / closeDeadline takes precedence over worker results and workerTimeout:
    // EventLoop drains worker results before firing expired timers, and a Sub Loop may see
    // a published global drain before processing its local onDrainRequested task.
    if (isCloseOrDrainExpired(now)) {
        result.quotaLease.release();
        closeNow();
        return;
    }

    // End-to-end workerTimeout check: timeout wins when now >= deadline.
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
    // schedule bounded local progression for buffered inbound data.
    updateReadBackpressure();
    if (!closed_ && hasLocalInboundToAdvance()) {
        scheduleInboundContinuation();
    }
    if (!closed_) {
        updateProtocolTimers(host_->now());
    }
}

void Connection::handleClosingDiscard() {
    // Route closing-state inbound bytes via Transport::discardWireInput while
    // needsClosingWireDiscard is true, then switch to zero-copy raw discardWire()
    // until TCP EOF.
    std::size_t remaining = perRoundReadBudget_;
    bool needsWireDiscard = transport_->state().needsClosingWireDiscard;
    while (!closed_ && remaining > 0) {
        if (needsWireDiscard) {
            const WireReadResult res = host_->readWire(wireInputBuffer_, remaining);
            if (res.wouldBlock) {
                break;
            }
            if (res.err != 0) {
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
            if (res.bytesRead == 0) {
                break;
            }
            remaining -= std::min(res.bytesRead, remaining);
            loopMetrics_.totalBytesIn.add(static_cast<std::uint64_t>(res.bytesRead));
            const TransportStep step = transport_->discardWireInput(wireInputBuffer_);
            if (step.status == TransportStatus::kError) {
                closeNow();
                return;
            }
            needsWireDiscard = step.needsClosingWireDiscard;
            continue;
        }

        const WireDiscardResult res = host_->discardWire(remaining);
        if (res.wouldBlock) {
            break;
        }
        if (res.err != 0) {
            closeNow();
            return;
        }
        if (res.eof) {
            peerTcpEof_ = true;
            peerHalfClosed_ = true;
            closeNow();
            return;
        }
        if (res.bytesDiscarded == 0) {
            break;
        }
        remaining -= std::min(res.bytesDiscarded, remaining);
        loopMetrics_.totalBytesIn.add(static_cast<std::uint64_t>(res.bytesDiscarded));
    }
}

bool Connection::send(std::string_view data) {
    if (closed_ || data.empty()) {
        return false;
    }
    if (transport_->state().phase == TransportPhase::kHandshaking) {
        closeNow();
        return false;
    }

    const std::size_t total = totalOutboundPending();
    if (total > maxWriteBufferBytes_ || data.size() > maxWriteBufferBytes_ - total) {
        closeNow();
        return false;
    }

    const bool wasEmpty = (total == 0);
    if (wasEmpty && transport_->supportsDirectWireWrite()) {
        std::size_t totalSent = 0;
        std::size_t remainingBudget = roundWriteBudgetRemaining_;
        while (!closed_ && remainingBudget > 0 && totalSent < data.size()) {
            const std::size_t toSend = std::min(data.size() - totalSent, remainingBudget);
            const WireWriteResult res = host_->writeWire(data.substr(totalSent, toSend));
            if (res.bytesWritten > 0) {
                const std::size_t sent = std::min(res.bytesWritten, toSend);
                totalSent += sent;
                remainingBudget -= sent;
                loopMetrics_.totalBytesOut.add(static_cast<std::uint64_t>(sent));
                continue;
            }
            if (res.wouldBlock) {
                break;
            }
            closeNow();
            return true;
        }

        if (closed_) {
            return true;
        }

        if (totalSent <= roundWriteBudgetRemaining_) {
            roundWriteBudgetRemaining_ -= totalSent;
        } else {
            roundWriteBudgetRemaining_ = 0;
        }

        if (totalSent == data.size()) {
            writeStallDeadline_.reset();
            disableWriting();
            if (closed_) {
                return true;
            }
            if (state_ == State::kDrainingOutput) {
                const TransportStep step = transport_->state();
                if (step.phase == TransportPhase::kLocalShutdownQueued) {
                    enterClosingAfterOutputDrained();
                } else if (step.needsOutboundFlush) {
                    scheduleContinuation();
                } else if (step.wireReadNeed == WireReadNeed::kForWrite && !peerHalfClosed_) {
                    updateEpollEvents(epollEvents_ | kEventRead | kEventRdHup);
                    if (!closed_) {
                        syncTimer();
                    }
                } else {
                    closeNow();
                }
                return true;
            }
            updateProtocolTimers(host_->now());
            return true;
        }

        const TransportStep step =
            transport_->writePlaintext(data.substr(totalSent), wireOutputBuffer_);
        if (step.status == TransportStatus::kError) {
            closeNow();
            return true;
        }
        if (step.status == TransportStatus::kClosed) {
            return false;
        }

        idleDeadline_.reset();
        if ((totalSent > 0 || !writeStallDeadline_) && writeStallTimeout_.count() > 0) {
            writeStallDeadline_ = host_->now() + writeStallTimeout_;
        }
        enableWriting();
        if (!closed_) {
            syncTimer();
        }
        return true;
    }

    const TransportStep step = transport_->writePlaintext(data, wireOutputBuffer_);
    if (step.status == TransportStatus::kError) {
        closeNow();
        return false;
    }
    if (step.status == TransportStatus::kClosed) {
        return false;
    }

    if (wasEmpty) {
        // Queue-empty direct-write Fast Path capped by per-round write budget.
        driveOutbound(true);
    } else {
        // Appending to a non-empty queue never resets writeStallDeadline_.
        idleDeadline_.reset();
        if (!wireOutputBuffer_.empty()) {
            enableWriting();
        } else if (step.needsOutboundFlush) {
            scheduleContinuation();
        }
        if (!closed_ && step.wireReadNeed == WireReadNeed::kForWrite && !peerHalfClosed_ &&
            state_ == State::kOpen) {
            updateReadBackpressure();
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

void Connection::driveOutbound(bool allowFastPath) {
    if (closed_) {
        return;
    }

    TransportStep step = transport_->state();

    while (!closed_) {
        if (wireOutputBuffer_.empty() && step.needsOutboundFlush) {
            if (roundWriteBudgetRemaining_ == 0 && allowFastPath) {
                break;
            }
            step = transport_->flushOutbound(wireOutputBuffer_);
            if (step.status == TransportStatus::kError) {
                closeNow();
                return;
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
            if (step.phase == TransportPhase::kLocalShutdownQueued) {
                enterClosingAfterOutputDrained();
            } else if (step.needsOutboundFlush) {
                scheduleContinuation();
            } else if (step.wireReadNeed == WireReadNeed::kForWrite && !peerHalfClosed_) {
                updateEpollEvents(epollEvents_ | kEventRead | kEventRdHup);
                if (!closed_) {
                    syncTimer();
                }
            } else {
                closeNow();
            }
            return;
        }
        updateProtocolTimers(host_->now());
        return;
    }

    idleDeadline_.reset();
    if (!writeStallDeadline_ && writeStallTimeout_.count() > 0) {
        writeStallDeadline_ = host_->now() + writeStallTimeout_;
    }

    if (!wireOutputBuffer_.empty()) {
        enableWriting();
    } else {
        disableWriting();
        if (!closed_ && step.needsOutboundFlush) {
            // Budget exhausted with wireOutput empty and plaintext still pending:
            // proactively schedule next-round continuation on the owning EventLoop.
            scheduleContinuation();
        }
    }

    if (!closed_ && step.wireReadNeed == WireReadNeed::kForWrite && !peerHalfClosed_) {
        if (state_ == State::kDrainingOutput) {
            updateEpollEvents(epollEvents_ | kEventRead | kEventRdHup);
        } else if (state_ == State::kOpen) {
            updateReadBackpressure();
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
        const WireWriteResult res = host_->writeWire(view.substr(0, toSend));
        if (res.bytesWritten > 0) {
            const std::size_t sent = std::min(res.bytesWritten, toSend);
            wireOutputBuffer_.retrieve(sent);
            remaining -= sent;
            totalSent += sent;
            loopMetrics_.totalBytesOut.add(static_cast<std::uint64_t>(sent));
            continue;
        }
        if (res.wouldBlock) {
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
        // Slide writeStallTimeout only when wire write actually wrote > 0 bytes.
        writeStallDeadline_ = host_->now() + writeStallTimeout_;
    }

    return totalSent;
}

void Connection::onPeerClose(bool isTcpEof) {
    peerHalfClosed_ = true;
    if (isTcpEof) {
        peerTcpEof_ = true;
    }
    clearRequestDeadlines();
    anchorCloseDeadline(host_->now());
    updateEpollEvents(epollEvents_ & ~(kEventRead | kEventRdHup));
    if (closed_) {
        return;
    }

    const TransportPhase phase = transport_->state().phase;
    if (phase == TransportPhase::kHandshaking) {
        closeNow();
        return;
    }

    if (state_ == State::kOpen && phase == TransportPhase::kPeerClosedWritable) {
        // Protocol permits finishing already-admitted worker or complete requests
        // before sending local shutdown.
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

    // Read-only peer close or already draining/local shutdown queued:
    // cancel any in-flight worker, discard buffered input, and finish shutdown drain.
    cancelAndClearInFlightWorker();
    appInputBuffer_.retrieveAll();
    if (state_ == State::kOpen) {
        beginGracefulClose();
    } else if (state_ == State::kDrainingOutput && totalOutboundPending() == 0 &&
               phase == TransportPhase::kLocalShutdownQueued) {
        enterClosingAfterOutputDrained();
    }
}

void Connection::sendErrorAndClose(HttpStatus status, HttpMethod requestMethod) {
    HttpResponse resp;
    resp.setStatus(status);
    resp.setCloseConnection(true);
    resp.setBody(std::string(defaultReasonPhrase(status)));
    if (serializeAndSend(resp, requestMethod, false)) {
        loopMetrics_.recordResponse(status);
    }
    if (!closed_) {
        beginGracefulClose();
    }
}

void Connection::anchorCloseDeadline(Clock::time_point now) noexcept {
    Clock::time_point deadline = now + shutdownTimeout_;
    if (host_->isDraining()) {
        deadline = std::min(deadline, host_->drainDeadline());
    }
    tightenDeadline(closeDeadline_, deadline);
}

void Connection::closeIdleConnection() {
    const TransportStep step = transport_->state();
    if (step.phase == TransportPhase::kOpen && step.needsClosingWireDiscard) {
        beginGracefulClose();
    } else {
        closeNow();
    }
}

void Connection::beginGracefulClose() {
    if (closed_ || state_ != State::kOpen) {
        return;
    }
    if (transport_->state().phase == TransportPhase::kHandshaking) {
        closeNow();
        return;
    }

    state_ = State::kDrainingOutput;
    clearRequestDeadlines();
    anchorCloseDeadline(host_->now());

    const bool wasEmpty = (totalOutboundPending() == 0);
    const TransportStep shutStep = transport_->initiateShutdown(wireOutputBuffer_);
    if (shutStep.status == TransportStatus::kError) {
        closeNow();
        return;
    }

    std::uint32_t nextEvents = epollEvents_;
    if (shutStep.wireReadNeed == WireReadNeed::kForWrite && !peerHalfClosed_) {
        nextEvents |= (kEventRead | kEventRdHup);
    } else {
        nextEvents &= ~(kEventRead | kEventRdHup);
    }
    updateEpollEvents(nextEvents);
    if (closed_) {
        return;
    }

    driveOutbound(wasEmpty);
}

void Connection::enterClosingAfterOutputDrained() {
    if (closed_) {
        return;
    }

    host_->shutdownWrite();
    appInputBuffer_.retrieveAll();
    const TransportStep current = transport_->state();
    if (!current.needsClosingWireDiscard) {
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

    if (current.needsClosingWireDiscard) {
        const TransportStep st = transport_->discardWireInput(wireInputBuffer_);
        if (st.status == TransportStatus::kError) {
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
        host_->scheduleContinuation();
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

bool Connection::isCloseOrDrainExpired(Clock::time_point now) const noexcept {
    return (closeDeadline_.has_value() && now >= *closeDeadline_) ||
           (host_->isDraining() && now >= host_->drainDeadline());
}

void Connection::onTimerExpired(Clock::time_point now) {
    if (closed_) {
        return;
    }
    // Host has already popped this timer entry before dispatching onTimerExpired;
    // clear local cache so subsequent syncTimer() calls never falsely short-circuit.
    cachedTimerDeadline_.reset();
    if (isCloseOrDrainExpired(now)) {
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
        closeIdleConnection();
        return;
    }
    syncTimer();
}

void Connection::onServerDrain(Clock::time_point drainDeadline) {
    if (closed_) {
        return;
    }
    if (host_->now() >= drainDeadline || isCloseOrDrainExpired(host_->now())) {
        closeNow();
        return;
    }
    if (state_ == State::kDrainingOutput || state_ == State::kClosing) {
        tightenDeadline(closeDeadline_, drainDeadline);
        syncTimer();
        return;
    }
    if (transport_->state().phase == TransportPhase::kHandshaking) {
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
        closeIdleConnection();
    }
}

void Connection::closeNow() noexcept {
    if (closed_) {
        return;
    }
    host_->requestClose();
}

bool Connection::needsMoreInputToProgress() const noexcept {
    const TransportStep step = transport_->state();
    if (inFlightWorker_.has_value()) {
        return step.wireReadNeed == WireReadNeed::kForWrite;
    }
    return state_ == State::kClosing || step.phase == TransportPhase::kHandshaking ||
           step.wireReadNeed != WireReadNeed::kNone ||
           lastParseStatus_ == ParseStatus::kNeedMoreData;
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
    if (transport_->state().phase == TransportPhase::kHandshaking) {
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

    if (earliest == cachedTimerDeadline_) {
        return;
    }
    if (!earliest) {
        cachedTimerDeadline_.reset();
        host_->cancelTimer();
        return;
    }
    cachedTimerDeadline_.reset();
    host_->setTimer(*earliest);
    cachedTimerDeadline_ = *earliest;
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
    if (host_->updateInterest(newEvents)) {
        epollEvents_ = newEvents;
    } else {
        closeNow();
    }
}

} // namespace httpserver::detail
