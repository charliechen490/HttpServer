#include "httpserver/transport/transport.h"

#include "httpserver/net/buffer.h"

namespace httpserver {

TransportStep PlainTransport::makeStep(TransportStatus status) const noexcept {
    TransportStep step;
    step.status = status;
    if (localShutdownQueued_) {
        step.phase = TransportPhase::kLocalShutdownQueued;
    } else if (peerClosed_) {
        step.phase = TransportPhase::kPeerClosedWritable;
    } else {
        step.phase = TransportPhase::kOpen;
    }
    step.wireReadNeed = WireReadNeed::kNone;
    step.needsClosingWireDiscard = false;
    step.needsOutboundFlush = false;
    return step;
}

TransportStep PlainTransport::state() const noexcept {
    return makeStep(TransportStatus::kOk);
}

TransportStep PlainTransport::onWireInput(Buffer& wireInput,
                                          Buffer& appInput,
                                          Buffer& /*wireOutput*/) {
    if (wireInput.empty()) {
        return makeStep(TransportStatus::kOk);
    }
    if (appInput.empty()) {
        appInput.swap(wireInput);
    } else {
        appInput.append(wireInput.readableView());
        wireInput.retrieveAll();
    }
    return makeStep(TransportStatus::kOk);
}

TransportStep PlainTransport::onWireEof(Buffer& wireInput,
                                        Buffer& appInput,
                                        Buffer& wireOutput) {
    (void)onWireInput(wireInput, appInput, wireOutput);
    peerClosed_ = true;
    return makeStep(TransportStatus::kClosed);
}

TransportStep PlainTransport::discardWireInput(Buffer& wireInput) {
    wireInput.retrieveAll();
    return makeStep(TransportStatus::kOk);
}

TransportStep PlainTransport::discardWireEof(Buffer& wireInput) {
    wireInput.retrieveAll();
    peerClosed_ = true;
    return makeStep(TransportStatus::kClosed);
}

TransportStep PlainTransport::writePlaintext(std::string_view plaintext, Buffer& wireOutput) {
    if (localShutdownQueued_) {
        return makeStep(TransportStatus::kClosed);
    }
    wireOutput.append(plaintext);
    return makeStep(TransportStatus::kOk);
}

TransportStep PlainTransport::flushOutbound(Buffer& /*wireOutput*/) {
    return makeStep(TransportStatus::kOk);
}

TransportStep PlainTransport::initiateShutdown(Buffer& /*wireOutput*/) {
    localShutdownQueued_ = true;
    return makeStep(TransportStatus::kClosed);
}

} // namespace httpserver
